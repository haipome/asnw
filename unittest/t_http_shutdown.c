/*
 * nw_http_svr_shutdown, without threads and with: a request that is being
 * handled gets its answer, which says that the connection ends; a connection
 * without one is closed at once, as is one whose request has not come in
 * whole; a request that is not answered is closed after
 * NW_HTTP_SHUTDOWN_TIMEOUT; and nothing new is taken. Run under
 * ThreadSanitizer.
 */
# include <sys/socket.h>
# include "common.h"
# include "nw_http_svr.h"

# define BIG_SIZE (4 * 1024 * 1024)

# include "http_client.h"

# define ADD(var) __atomic_fetch_add(&(var), 1, __ATOMIC_SEQ_CST)
# define GET(var) __atomic_load_n(&(var), __ATOMIC_SEQ_CST)

static int requests, opens, closes;
/* the requests that wait for an answer: /0 .. /9 */
static uint64_t ids[10];
static char *big;

static void on_request(nw_ses *ses, nw_http_request *req)
{
    ADD(requests);
    if (strcmp(req->path, "/now") == 0)
        nw_http_reply_body(ses, 200, "text/plain", "now", 3);
    else if (strcmp(req->path, "/big") == 0)
        nw_http_reply_body(ses, 200, "text/plain", big, BIG_SIZE);
    else
        __atomic_store_n(&ids[req->path[1] - '0'], ses->id, __ATOMIC_SEQ_CST);
}

static void on_open(nw_ses *ses)
{
    ADD(opens);
}

static void on_close(nw_ses *ses)
{
    ADD(closes);
}

static nw_http_svr *server(uint32_t threads, nw_addr *addr)
{
    requests = opens = closes = 0;
    memset(ids, 0, sizeof(ids));
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_http_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.thread_count = threads;
    nw_http_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_request = on_request;
    type.on_open = on_open;
    type.on_close = on_close;
    nw_http_svr *svr = nw_http_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_http_svr_start(svr), 0);
    *addr = bind.addr;
    addr->in.sin_port = htons(ut_svr_port(threads ? svr->hub->acceptor : svr->raw_svr, 0));
    return svr;
}

/* a client whose request /n waits for its answer */
static struct client *waiting(nw_addr *addr, int n)
{
    struct client *c = client_new(addr);
    char line[64];
    snprintf(line, sizeof(line), "GET /%d HTTP/1.1\r\nHost: a\r\n\r\n", n);
    client_puts(c, line);
    for (int i = 0; i < 500 && GET(ids[n]) == 0; ++i)
        ut_run_for(0.01);
    CHECK(GET(ids[n]) != 0);
    return c;
}

static int answer(nw_http_svr *svr, int n, const char *text)
{
    nw_http_response rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.status = 200;
    rsp.body = text;
    rsp.body_size = strlen(text);
    return nw_http_reply_id(svr, ids[n], &rsp);
}

static void test_shutdown(uint32_t threads)
{
    static struct response rsp;
    nw_addr addr;
    nw_http_svr *svr = server(threads, &addr);

    struct client *idle = client_new(&addr);
    client_puts(idle, "GET /now HTTP/1.1\r\nHost: a\r\n\r\n");
    CHECK(client_read(idle, &rsp, false, 3.0));
    CHECK(strstr(rsp.head, "Connection: keep-alive") != NULL);
    struct client *half = client_new(&addr);
    client_puts(half, "POST /now HTTP/1.1\r\nHost: a\r\nContent-Length: 10\r\n\r\nhalf");
    struct client *silent = client_new(&addr);
    struct client *slow = client_new(&addr);
    client_puts(slow, "GET /big HTTP/1.1\r\nHost: a\r\n\r\n");
    struct client *first = waiting(&addr, 1), *second = waiting(&addr, 2), *never = waiting(&addr, 3);
    for (int i = 0; i < 500 && GET(opens) < 7; ++i)
        ut_run_for(0.01);
    CHECK_EQ(GET(opens), 7);
    CHECK_EQ(GET(requests), 5);

    CHECK_EQ(nw_http_svr_shutdown(svr), 0);
    double begin = nw_loop_monotonic();
    CHECK_EQ(nw_http_svr_shutdown(svr), 0);     /* again: nothing more */

    /* those without a request that is being handled */
    CHECK(client_closed(idle, 0.5));
    CHECK(client_closed(half, 0.5));
    CHECK(client_closed(silent, 0.5));
    /* a new one is refused, and does not wait for nobody */
    int late = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(late >= 0);
    CHECK(connect(late, NW_SOCKADDR(&addr), addr.addrlen) < 0 && errno == ECONNREFUSED);
    close(late);

    /* the answers, and that they are the last ones */
    CHECK_EQ(answer(svr, 1, "one"), 0);
    CHECK(client_read(first, &rsp, false, 0.5));
    CHECK(rsp.status == 200 && strcmp(rsp.body, "one") == 0);
    CHECK(strstr(rsp.head, "Connection: close") != NULL);
    CHECK(client_closed(first, 0.5));
    ut_run_for(0.2);
    CHECK_EQ(answer(svr, 2, "two"), 0);
    CHECK(client_read(second, &rsp, false, 0.5));
    CHECK(rsp.status == 200 && strcmp(rsp.body, "two") == 0);
    CHECK(client_closed(second, 0.5));
    /* all of a response that was on its way, to a client that reads late */
    CHECK(client_read(slow, &rsp, false, 0.5));
    CHECK_EQ(rsp.body_size, BIG_SIZE);
    CHECK(memcmp(rsp.body, big, BIG_SIZE) == 0);
    CHECK(client_closed(slow, 0.5));
    CHECK(nw_loop_monotonic() - begin < NW_HTTP_SHUTDOWN_TIMEOUT);

    /* the one without an answer: open until the time is over */
    CHECK(!never->eof);
    CHECK(client_closed(never, 3.0));
    double took = nw_loop_monotonic() - begin;
    CHECK(took > NW_HTTP_SHUTDOWN_TIMEOUT - 0.05 && took < NW_HTTP_SHUTDOWN_TIMEOUT + 0.5);
    for (int i = 0; i < 100 && GET(closes) < 7; ++i)
        ut_run_for(0.01);
    CHECK_EQ(GET(closes), 7);
    CHECK_EQ(GET(requests), 5);
    int ret = answer(svr, 3, "late");
    CHECK(threads ? ret == 0 : ret == -1);      /* with threads: queued, and dropped there */

    nw_http_svr_release(svr);
    struct client *all[] = { idle, half, silent, slow, first, second, never };
    for (int i = 0; i < 7; ++i)
        client_free(all[i]);
}

/* released before the time is over, with a request that is being handled:
 * as without a shutdown. and a server that never got a connection */
static void test_release(uint32_t threads)
{
    nw_addr addr;
    nw_http_svr *svr = server(threads, &addr);
    struct client *c = waiting(&addr, 4);
    CHECK_EQ(nw_http_svr_shutdown(svr), 0);
    ut_run_for(0.05);
    CHECK_EQ(GET(closes), 0);
    nw_http_svr_release(svr);
    CHECK_EQ(GET(closes), 1);
    CHECK(client_closed(c, 0.5));
    client_free(c);

    svr = server(threads, &addr);
    CHECK_EQ(nw_http_svr_shutdown(svr), 0);
    nw_http_svr_release(svr);
}

/* as a program does it, asked to exit under load: every request that was
 * handled is answered, and the client told */
struct load {
    struct client *c;
    int sent;
};

static nw_http_svr *load_svr;
static nw_timer load_timers[64];
static uint64_t load_ids[64];
static int load_next, load_answers;

static void on_load_answer(nw_timer *timer, void *privdata)
{
    nw_http_response rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.status = 200;
    load_answers += nw_http_reply_id(load_svr, *(uint64_t *)privdata, &rsp) == 0;
}

static void on_load_request(nw_ses *ses, nw_http_request *req)
{
    ADD(requests);
    int i = load_next++ % 64;
    load_ids[i] = ses->id;
    nw_timer_set(&load_timers[i], 0.05, false, on_load_answer, &load_ids[i]);
    nw_timer_start(&load_timers[i]);
}

static void on_exit_timer(nw_timer *timer, void *privdata)
{
    CHECK_EQ(nw_http_svr_shutdown(load_svr), 0);
    nw_loop_break_later(NW_HTTP_SHUTDOWN_TIMEOUT);
}

static void on_client(nw_timer *timer, void *privdata)
{
    struct load *loads = privdata;
    static char buf[4096];
    for (int i = 0; i < 16; ++i) {
        struct client *c = loads[i].c;
        ssize_t n = c->eof ? -1 : recv(c->fd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
        if (n < 0)
            continue;
        buf[n] = 0;
        if (n > 0)
            loads[i].sent--;
        if (n == 0 || strstr(buf, "Connection: close"))
            c->eof = true;
        else
            loads[i].sent += send(c->fd, "GET / HTTP/1.1\r\nHost: a\r\n\r\n", 27, MSG_NOSIGNAL) == 27;
    }
}

static void test_exit(void)
{
    nw_addr addr;
    load_svr = server(0, &addr);
    load_svr->type.on_request = on_load_request;
    struct load loads[16];
    for (int i = 0; i < 16; ++i) {
        loads[i].c = client_new(&addr);
        client_puts(loads[i].c, "GET / HTTP/1.1\r\nHost: a\r\n\r\n");
        loads[i].sent = 1;
    }
    nw_timer clients, end;
    nw_timer_set(&clients, 0.001, true, on_client, loads);
    nw_timer_start(&clients);
    nw_timer_set(&end, 0.3, false, on_exit_timer, NULL);
    nw_timer_start(&end);
    nw_loop_run();
    nw_timer_stop(&clients);
    CHECK_EQ(load_svr->raw_svr->ses_count, 0);
    nw_http_svr_release(load_svr);
    CHECK(requests >= 32);
    CHECK_EQ(load_answers, requests);
    for (int i = 0; i < 16; ++i) {
        CHECK(loads[i].c->eof);
        CHECK_EQ(loads[i].sent, 0);
        client_free(loads[i].c);
    }
}

/* from a callback of the server itself, in the middle of an accept or of a
 * request */
static nw_http_svr *own_svr;
static bool in_open;

static void on_own_open(nw_ses *ses)
{
    ADD(opens);
    if (in_open)
        CHECK_EQ(nw_http_svr_shutdown(own_svr), 0);
}

static void on_own_request(nw_ses *ses, nw_http_request *req)
{
    ADD(requests);
    CHECK_EQ(nw_http_svr_shutdown(own_svr), 0);
    nw_http_reply_body(ses, 200, "text/plain", "last", 4);
}

static void test_callback(void)
{
    static struct response rsp;
    for (int i = 0; i < 2; ++i) {
        nw_addr addr;
        in_open = i == 0;
        own_svr = server(0, &addr);
        own_svr->type.on_open = on_own_open;
        own_svr->type.on_request = on_own_request;
        struct client *c = client_new(&addr), *next = client_new(&addr);
        client_puts(c, "GET / HTTP/1.1\r\nHost: a\r\n\r\n");
        if (in_open) {
            CHECK(client_closed(c, 0.5));
        } else {
            CHECK(client_read(c, &rsp, false, 0.5));
            CHECK(strcmp(rsp.body, "last") == 0 && strstr(rsp.head, "Connection: close") != NULL);
            CHECK(client_closed(c, 0.5));
        }
        CHECK(client_closed(next, 0.5));
        CHECK_EQ(requests, in_open ? 0 : 1);
        client_free(c);
        client_free(next);
        nw_http_svr_release(own_svr);
    }
}

int main(void)
{
    big = malloc(BIG_SIZE);
    for (int i = 0; i < BIG_SIZE; ++i)
        big[i] = 'a' + i % 23;
    test_shutdown(0);
    test_shutdown(3);
    test_release(0);
    test_release(3);
    test_exit();
    test_callback();
    free(big);
    nw_loop_release();
    return 0;
}
