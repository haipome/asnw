/* http/nw_http_clt against a nw_http_svr server on the same loop. with
 * ASNW_HTTPS_URL (and ASNW_HTTPS_CA, a CA file, if the system ones won't
 * do), one https request too */
# include "common.h"
# include <dlfcn.h>
# include <netdb.h>
# include <time.h>
# include <unistd.h>
# include "nw_http_svr.h"
# include "nw_http_clt.h"
# include <curl/curl.h>

static nw_http_svr *svr;
static char base[64];
static int opened;
/* the requests to /slow, answered a second later */
static uint64_t slow_ids[64];
static int slow_count;
static nw_timer slow_timer;

/* what on_done was told */
static int told[8];
static int done_404;
static double done_longest;

static void done_reset(void)
{
    memset(told, 0, sizeof(told));
    done_404 = 0;
    done_longest = 0;
}

static void on_done(nw_http_clt_status status, int code, double seconds, const char *url, const char *message)
{
    CHECK(url != NULL && message != NULL && seconds >= 0);
    CHECK((status == NW_HTTP_CLT_OK) == (message[0] == 0));
    CHECK((status == NW_HTTP_CLT_OK) == (code != 0));
    told[status]++;
    done_404 += code == 404;
    if (seconds > done_longest)
        done_longest = seconds;
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* the loop wakes up at least this often, so that a wait ends in time even
 * with nothing else going on */
static nw_timer beat;

static void on_beat(nw_timer *timer, void *privdata);

static void wait_for(int *count, int want, double max)
{
    double end = now() + max;
    while (*count < want && now() < end)
        ev_run(nw_default_loop, EVRUN_ONCE);
}

/* a name server that takes its time for one name, on a thread of libcurl */
static int slow_lookups, slow_lookups_done;

int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res)
{
    if (node && strcmp(node, "slow.test") == 0) {
        __atomic_fetch_add(&slow_lookups, 1, __ATOMIC_SEQ_CST);
        usleep(1500 * 1000);
        __atomic_fetch_add(&slow_lookups_done, 1, __ATOMIC_SEQ_CST);
        return EAI_AGAIN;
    }
    int (*real)(const char *, const char *, const struct addrinfo *, struct addrinfo **) =
        dlsym(RTLD_NEXT, "getaddrinfo");
    return real(node, service, hints, res);
}

/* the longest the loop stood still, by the beat of 10 ms */
static double last_beat, longest_gap;

static void on_slow(nw_timer *timer, void *privdata)
{
    for (int i = 0; i < slow_count; ++i) {
        nw_http_response rsp;
        memset(&rsp, 0, sizeof(rsp));
        rsp.status = 200;
        rsp.body = "late";
        rsp.body_size = 4;
        nw_http_reply_id(svr, slow_ids[i], &rsp);
    }
    slow_count = 0;
}

static void on_request(nw_ses *ses, nw_http_request *req)
{
    if (strcmp(req->path, "/hello") == 0) {
        nw_http_response rsp;
        memset(&rsp, 0, sizeof(rsp));
        rsp.status = 200;
        nw_http_add_header(&rsp, "Content-Type", "text/plain");
        nw_http_add_header(&rsp, "X-Test", "yes");
        rsp.body = "hello";
        rsp.body_size = 5;
        nw_http_reply(ses, &rsp);
    } else if (strcmp(req->path, "/echo") == 0) {
        /* the method, a header, the body */
        char body[4096];
        const char *x = nw_http_get_header(req, "X-Echo");
        int len = snprintf(body, sizeof(body), "%s\n%s\n%.*s", req->method, x ? x : "",
                (int)req->body_size, (const char *)req->body);
        nw_http_reply_body(ses, 200, "text/plain", body, len);
    } else if (strcmp(req->path, "/length") == 0) {
        /* the method, and the Content-Length it came with */
        char body[256];
        const char *cl = nw_http_get_header(req, "Content-Length");
        int len = snprintf(body, sizeof(body), "%s\n%s", req->method, cl ? cl : "-");
        nw_http_reply_body(ses, 200, "text/plain", body, len);
    } else if (strcmp(req->path, "/missing") == 0) {
        nw_http_reply_body(ses, 404, "text/plain", "no\n", 3);
    } else if (strcmp(req->path, "/slow") == 0) {
        slow_ids[slow_count++] = ses->id;
        if (!nw_timer_active(&slow_timer)) {
            nw_timer_set(&slow_timer, 1.0, false, on_slow, NULL);
            nw_timer_start(&slow_timer);
        }
    } else if (strcmp(req->path, "/big") == 0) {
        static char big[100000];
        memset(big, 'x', sizeof(big));
        nw_http_reply_body(ses, 200, "text/plain", big, sizeof(big));
    } else {
        nw_http_reply_body(ses, 404, "text/plain", "?\n", 2);
    }
}

static void on_open(nw_ses *ses)
{
    opened++;
}

typedef struct seen {
    int count;
    nw_http_clt_status status;
    int code;
    char body[256];
    size_t body_size;
    char header[64];
    char message[256];
} seen;

static void on_reply(nw_http_clt_reply *r, void *privdata)
{
    seen *s = privdata;
    s->count++;
    s->status = r->status;
    s->code = r->code;
    s->body_size = r->body_size;
    snprintf(s->body, sizeof(s->body), "%.*s", (int)(r->body_size < 255 ? r->body_size : 255), r->body);
    const char *x = nw_http_clt_get_header(r, "x-test");
    snprintf(s->header, sizeof(s->header), "%s", x ? x : "");
    snprintf(s->message, sizeof(s->message), "%s", r->message);
}

static int get(nw_http_clt *h, const char *path, double timeout, seen *s)
{
    char url[128];
    snprintf(url, sizeof(url), "%s%s", base, path);
    nw_http_clt_req req;
    memset(&req, 0, sizeof(req));
    req.url = url;
    req.timeout = timeout;
    memset(s, 0, sizeof(*s));
    return nw_http_clt_request(h, &req, on_reply, s);
}

static nw_http_clt *client(size_t max_body, uint32_t max_requests, uint32_t host_connections)
{
    nw_http_clt_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_body_size = max_body;
    cfg.max_requests = max_requests;
    cfg.max_host_connections = host_connections;
    cfg.on_done = on_done;
    nw_http_clt *h = nw_http_clt_create(&cfg);
    CHECK(h != NULL);
    return h;
}

static void test_requests(void)
{
    done_reset();
    nw_http_clt *h = client(0, 0, 0);
    seen a, b, c;

    /* never from inside the call */
    CHECK_EQ(get(h, "/hello", 0, &a), 0);
    CHECK_EQ(a.count, 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, NW_HTTP_CLT_OK);
    CHECK_EQ(a.code, 200);
    CHECK(strcmp(a.body, "hello") == 0);
    CHECK(strcmp(a.header, "yes") == 0);

    /* a method, a header and a body of ours, all copied */
    char url[128], header[64], body[32];
    snprintf(url, sizeof(url), "%s/echo", base);
    snprintf(header, sizeof(header), "X-Echo: %s", "abc");
    snprintf(body, sizeof(body), "%s", "the body");
    const char *headers[] = { header, NULL };
    nw_http_clt_req req;
    memset(&req, 0, sizeof(req));
    req.method = "PUT";
    req.url = url;
    req.headers = headers;
    req.body = body;
    req.body_size = strlen(body);
    memset(&b, 0, sizeof(b));
    CHECK_EQ(nw_http_clt_request(h, &req, on_reply, &b), 0);
    memset(url, 0, sizeof(url));
    memset(header, 0, sizeof(header));
    memset(body, 0, sizeof(body));
    wait_for(&b.count, 1, 5);
    CHECK_EQ(b.code, 200);
    CHECK(strcmp(b.body, "PUT\nabc\nthe body") == 0);

    /* a POST with no body of its own: the method, and an empty body */
    snprintf(url, sizeof(url), "%s/echo", base);
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.url = url;
    req.body = "";
    req.body_size = 0;
    CHECK_EQ(nw_http_clt_request(h, &req, on_reply, &b), 0);
    memset(&b, 0, sizeof(b));
    wait_for(&b.count, 1, 5);
    CHECK(strcmp(b.body, "POST\n\n") == 0);

    /* a 404 is a response */
    CHECK_EQ(get(h, "/missing", 0, &c), 0);
    wait_for(&c.count, 1, 5);
    CHECK_EQ(c.status, NW_HTTP_CLT_OK);
    CHECK_EQ(c.code, 404);

    /* none came in time */
    double t0 = now();
    CHECK_EQ(get(h, "/slow", 0.3, &c), 0);
    wait_for(&c.count, 1, 5);
    CHECK_EQ(c.status, NW_HTTP_CLT_TIMEOUT);
    CHECK(now() - t0 < 0.9);

    /* no server there */
    memset(&req, 0, sizeof(req));
    req.url = "http://127.0.0.1:1/";
    memset(&c, 0, sizeof(c));
    CHECK_EQ(nw_http_clt_request(h, &req, on_reply, &c), 0);
    wait_for(&c.count, 1, 5);
    CHECK_EQ(c.status, NW_HTTP_CLT_ERROR);
    CHECK(c.message[0] != 0);

    /* not http */
    req.url = "file:///etc/passwd";
    memset(&c, 0, sizeof(c));
    CHECK_EQ(nw_http_clt_request(h, &req, on_reply, &c), 0);
    wait_for(&c.count, 1, 5);
    CHECK_EQ(c.status, NW_HTTP_CLT_ERROR);
    req.url = NULL;
    CHECK_EQ(nw_http_clt_request(h, &req, on_reply, &c), -1);

    nw_http_clt_stats st;
    nw_http_clt_get_stats(h, &st);
    CHECK_EQ(st.in_flight, 0u);
    /* each told once; the one refused by the call (no url) never */
    CHECK_EQ(told[NW_HTTP_CLT_OK], 4);
    CHECK_EQ(done_404, 1);
    CHECK_EQ(told[NW_HTTP_CLT_TIMEOUT], 1);
    CHECK_EQ(told[NW_HTTP_CLT_ERROR], 2);
    CHECK(done_longest >= 0.25);
    nw_http_clt_release(h);
}

static void on_beat(nw_timer *timer, void *privdata)
{
    double t = now();
    if (t - last_beat > longest_gap)
        longest_gap = t - last_beat;
    last_beat = t;
}

/* a request that times out, and a client released, while a name is still
 * looked up. regression (fixed): libcurl waited for the lookup to end, on the
 * loop, which stood still for as long */
static void test_slow_lookup(void)
{
    nw_http_clt *h = client(0, 0, 0);
    nw_http_clt_req req;
    memset(&req, 0, sizeof(req));
    req.url = "http://slow.test/";
    req.timeout = 0.3;
    seen a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    CHECK_EQ(nw_http_clt_request(h, &req, on_reply, &a), 0);
    double t0 = now();
    last_beat = t0;
    longest_gap = 0;
    wait_for(&a.count, 1, 5);
    double took = now() - t0;
    CHECK_EQ(a.count, 1);
    CHECK_EQ(a.status, NW_HTTP_CLT_TIMEOUT);
    int never = 0;
    wait_for(&never, 1, 0.1);
    fprintf(stderr, "a lookup of 1.5 s, timeout 0.3 s: told after %.2f s, the loop stood still for %.2f s at most\n",
            took, longest_gap);
# if LIBCURL_VERSION_NUM >= 0x075700
    CHECK(took >= 0.25 && took < 0.8);
    CHECK(longest_gap < 0.3);
# endif
    req.timeout = 5;
    CHECK_EQ(nw_http_clt_request(h, &req, on_reply, &b), 0);
    wait_for(&never, 1, 0.1);
    t0 = now();
    nw_http_clt_release(h);
    CHECK_EQ(b.status, NW_HTTP_CLT_SHUTDOWN);
# if LIBCURL_VERSION_NUM >= 0x075700
    CHECK(now() - t0 < 0.3);
# endif
    /* the threads of the lookups end by themselves */
    for (int i = 0; i < 400 && __atomic_load_n(&slow_lookups_done, __ATOMIC_SEQ_CST) < 2; ++i)
        usleep(10 * 1000);
    CHECK_EQ(slow_lookups, 2);
    CHECK_EQ(slow_lookups_done, 2);
    usleep(50 * 1000);
}

/* one connection to the server, taken by a request that is not answered:
 * those that wait for it time out in their own time. regression (fixed):
 * libcurl looked at their timeouts only when the connection was free again */
static void test_timeout_while_waiting(void)
{
    done_reset();
    nw_http_clt *h = client(0, 0, 1);
    seen first, waiting[3], after;
    CHECK_EQ(get(h, "/slow", 5, &first), 0);
    double t0 = now();
    for (int i = 0; i < 3; ++i)
        CHECK_EQ(get(h, "/hello", 0.2 + i * 0.1, &waiting[i]), 0);
    for (int i = 0; i < 3; ++i) {
        wait_for(&waiting[i].count, 1, 5);
        double took = now() - t0;
        CHECK_EQ(waiting[i].status, NW_HTTP_CLT_TIMEOUT);
        CHECK(waiting[i].message[0] != 0);
        CHECK(took >= 0.15 + i * 0.1 && took < 0.4 + i * 0.1);
    }
    CHECK_EQ(first.count, 0);
    CHECK_EQ(told[NW_HTTP_CLT_TIMEOUT], 3);
    /* the first is answered, and the connection goes on */
    wait_for(&first.count, 1, 5);
    CHECK_EQ(first.status, NW_HTTP_CLT_OK);
    CHECK_EQ(get(h, "/hello", 0, &after), 0);
    wait_for(&after.count, 1, 5);
    CHECK_EQ(after.status, NW_HTTP_CLT_OK);
    for (int i = 0; i < 3; ++i)
        CHECK_EQ(waiting[i].count, 1);
    nw_http_clt_release(h);
}

static void test_limits(void)
{
    /* a body over the limit */
    nw_http_clt *h = client(1000, 2, 0);
    seen a, b, c;
    CHECK_EQ(get(h, "/big", 0, &a), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, NW_HTTP_CLT_TOO_BIG);

    /* two in flight at most */
    CHECK_EQ(get(h, "/hello", 0, &a), 0);
    CHECK_EQ(get(h, "/hello", 0, &b), 0);
    CHECK_EQ(get(h, "/hello", 0, &c), -1);
    wait_for(&b.count, 1, 5);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(c.count, 0);
    nw_http_clt_release(h);

    /* a header with a line break: refused, no callback */
    h = client(0, 0, 0);
    const char *split[][2] = { { "X-Name: a\r\nX-More: b", NULL }, { "X-Name: a\nX-More: b", NULL } };
    for (int i = 0; i < 2; ++i) {
        nw_http_clt_req req;
        memset(&req, 0, sizeof(req));
        req.url = "http://127.0.0.1:1/";
        req.headers = split[i];
        memset(&c, 0, sizeof(c));
        CHECK_EQ(nw_http_clt_request(h, &req, on_reply, &c), -1);
        CHECK_EQ(c.count, 0);
    }
    CHECK_EQ(h->in_flight, 0);
    nw_http_clt_release(h);

    /* a whole big one */
    h = client(0, 0, 0);
    CHECK_EQ(get(h, "/big", 0, &a), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, NW_HTTP_CLT_OK);
    CHECK_EQ(a.body_size, 100000u);
    nw_http_clt_release(h);
}

static void test_many(void)
{
    /* 300 at once on 4 connections: all answered, and the connections
     * reused */
    nw_http_clt *h = client(0, 0, 4);
    static seen s[300];
    int before = opened;
    for (int i = 0; i < 300; ++i)
        CHECK_EQ(get(h, "/hello", 0, &s[i]), 0);
    double end = now() + 10;
    int done = 0;
    while (done < 300 && now() < end) {
        ev_run(nw_default_loop, EVRUN_ONCE);
        done = 0;
        for (int i = 0; i < 300; ++i)
            done += s[i].count;
    }
    CHECK_EQ(done, 300);
    for (int i = 0; i < 300; ++i)
        CHECK_EQ(s[i].code, 200);
    CHECK(opened - before <= 4);
    nw_http_clt_release(h);
}

static void test_release(void)
{
    done_reset();
    nw_http_clt *h = client(0, 0, 0);
    seen a, b;
    CHECK_EQ(get(h, "/slow", 5, &a), 0);
    CHECK_EQ(get(h, "/slow", 5, &b), 0);
    int never = 0;
    wait_for(&never, 1, 0.2);
    nw_http_clt_release(h);
    CHECK_EQ(a.count, 1);
    CHECK_EQ(a.status, NW_HTTP_CLT_SHUTDOWN);
    CHECK_EQ(b.status, NW_HTTP_CLT_SHUTDOWN);
    CHECK_EQ(told[NW_HTTP_CLT_SHUTDOWN], 2);
    /* the server answers them later, to nobody */
    wait_for(&never, 1, 1.2);
}

static void test_https(void)
{
    const char *url = getenv("ASNW_HTTPS_URL");
    if (url == NULL || url[0] == 0) {
        printf("https not checked: ASNW_HTTPS_URL is not set\n");
        return;
    }
    nw_http_clt_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.ca_file = getenv("ASNW_HTTPS_CA");
    nw_http_clt *h = nw_http_clt_create(&cfg);
    CHECK(h != NULL);
    nw_http_clt_req req;
    memset(&req, 0, sizeof(req));
    req.url = url;
    seen s;
    memset(&s, 0, sizeof(s));
    CHECK_EQ(nw_http_clt_request(h, &req, on_reply, &s), 0);
    wait_for(&s.count, 1, 20);
    if (s.status != NW_HTTP_CLT_OK)
        printf("https: %s\n", s.message);
    CHECK_EQ(s.status, NW_HTTP_CLT_OK);
    CHECK(s.code >= 200 && s.code < 400);
    nw_http_clt_release(h);
}

/* one request of a method, with a body or not: what came back */
static void method_request(nw_http_clt *h, const char *method, const char *path, const char *body, seen *s)
{
    char url[128];
    snprintf(url, sizeof(url), "%s%s", base, path);
    nw_http_clt_req req;
    memset(&req, 0, sizeof(req));
    req.method = method;
    req.url = url;
    req.body = body;
    req.body_size = body ? strlen(body) : 0;
    req.timeout = 2;
    memset(s, 0, sizeof(*s));
    CHECK_EQ(nw_http_clt_request(h, &req, on_reply, s), 0);
    wait_for(&s->count, 1, 5);
}

static void test_methods(void)
{
    nw_http_clt *h = client(0, 0, 0);
    seen s;
    /* a POST or a PUT without a body says so: some servers want a length */
    method_request(h, "POST", "/length", NULL, &s);
    CHECK_EQ(s.status, NW_HTTP_CLT_OK);
    CHECK(strcmp(s.body, "POST\n0") == 0);
    method_request(h, "PUT", "/length", NULL, &s);
    CHECK(strcmp(s.body, "PUT\n0") == 0);
    method_request(h, "GET", "/length", NULL, &s);
    CHECK(strcmp(s.body, "GET\n-") == 0);
    /* a method in any case */
    method_request(h, "post", "/length", "x", &s);
    CHECK(strcmp(s.body, "POST\n1") == 0);
    double start = now();
    method_request(h, "head", "/hello", NULL, &s);
    CHECK_EQ(s.status, NW_HTTP_CLT_OK);
    CHECK_EQ(s.code, 200);
    CHECK_EQ(s.body_size, 0);
    CHECK(now() - start < 1);
    nw_http_clt_release(h);
}

int main(void)
{
    nw_loop_init();
    /* port 0: the kernel picks one that is free, read back once bound */
    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_http_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    nw_http_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_request = on_request;
    type.on_open = on_open;
    svr = nw_http_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_http_svr_start(svr), 0);
    snprintf(base, sizeof(base), "http://127.0.0.1:%d", ut_svr_port(svr->raw_svr, 0));

    nw_timer_set(&beat, 0.01, true, on_beat, NULL);
    nw_timer_start(&beat);
    test_requests();
    test_methods();
    test_slow_lookup();
    test_timeout_while_waiting();
    test_limits();
    test_many();
    test_release();
    test_https();

    nw_timer_stop(&beat);
    nw_timer_stop(&slow_timer);
    nw_http_svr_release(svr);
    nw_loop_release();
    return 0;
}
