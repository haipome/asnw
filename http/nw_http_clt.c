/*
 * HTTP client on the loop, see nw_http_clt.h.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <ctype.h>
# include <strings.h>
# include <pthread.h>
# include <curl/curl.h>

# include "nw_loop.h"
# include "nw_timer.h"
# include "nw_http_clt.h"

# define DEFAULT_CONNECTIONS      64
# define DEFAULT_HOST_CONNECTIONS 8
# define DEFAULT_REQUESTS         10000
# define DEFAULT_TIMEOUT          10.0
# define DEFAULT_BODY_SIZE        (16 * 1024 * 1024)
/* our own timer of a request is this much later than the timeout libcurl
 * has: where libcurl ends the request itself, it knows better why */
# define DEADLINE_DELAY           0.05

/* a socket of libcurl, watched on the loop */
typedef struct nw_http_clt_sock {
    /* first: the watcher leads back to the socket */
    ev_io io;
    nw_http_clt *h;
    curl_socket_t fd;
    struct nw_http_clt_sock *prev;
    struct nw_http_clt_sock *next;
} sock;

typedef struct nw_http_clt_request {
    struct nw_http_clt_request *prev;
    struct nw_http_clt_request *next;
    nw_http_clt *h;
    CURL *easy;
    struct curl_slist *headers;
    nw_http_clt_callback callback;
    void *privdata;
    /* nw_loop_monotonic() when it was asked for */
    double start;
    /* ends it when libcurl does not */
    nw_timer deadline;
    double timeout;
    /* the response */
    char *body;
    size_t body_size;
    size_t body_cap;
    bool too_big;
    char **lines;
    uint32_t line_count;
    uint32_t line_cap;
    char error[CURL_ERROR_SIZE];
} request;


static pthread_once_t global_once = PTHREAD_ONCE_INIT;
static CURLcode global_result;

static void global_init(void)
{
    global_result = curl_global_init(CURL_GLOBAL_DEFAULT);
}

/*
 * what libcurl calls: data of the response, the sockets, the timer
 */

static size_t on_body(char *data, size_t size, size_t n, void *userp)
{
    request *r = userp;
    size_t len = size * n;
    if (r->body_size + len > r->h->cfg.max_body_size) {
        /* an error for libcurl, which ends the transfer */
        r->too_big = true;
        return 0;
    }
    if (r->body_size + len > r->body_cap) {
        size_t want = (r->body_size + len) * 2;
        if (want > r->h->cfg.max_body_size)
            want = r->h->cfg.max_body_size;
        char *body = realloc(r->body, want);
        if (body == NULL)
            return 0;
        r->body = body;
        r->body_cap = want;
    }
    memcpy(r->body + r->body_size, data, len);
    r->body_size += len;
    return len;
}

static void lines_clear(request *r)
{
    for (uint32_t i = 0; i < r->line_count; ++i)
        free(r->lines[i]);
    r->line_count = 0;
}

/* the lines of the head one by one: a status line starts a new response
 * (after a 100 Continue ...), the empty line ends one */
static size_t on_header(char *data, size_t size, size_t n, void *userp)
{
    request *r = userp;
    size_t len = size * n, total = len;
    if (len >= 5 && strncmp(data, "HTTP/", 5) == 0) {
        lines_clear(r);
        return total;
    }
    while (len > 0 && (data[len - 1] == '\n' || data[len - 1] == '\r'))
        len--;
    if (len == 0)
        return total;
    /* one more for the NULL at the end */
    if (r->line_count + 2 > r->line_cap) {
        uint32_t cap = r->line_cap ? r->line_cap * 2 : 16;
        char **lines = realloc(r->lines, cap * sizeof(char *));
        if (lines == NULL)
            return 0;
        r->lines = lines;
        r->line_cap = cap;
    }
    char *line = malloc(len + 1);
    if (line == NULL)
        return 0;
    memcpy(line, data, len);
    line[len] = 0;
    r->lines[r->line_count++] = line;
    return total;
}

static void check_done(nw_http_clt *h);

static void report(nw_http_clt *h, const char *what, const char *detail)
{
    if (h->cfg.on_error) {
        char message[256];
        snprintf(message, sizeof(message), "%s: %s", what, detail);
        h->cfg.on_error(message);
    }
}

static void socket_action(nw_http_clt *h, curl_socket_t fd, int flags)
{
    int running;
    CURLMcode ret = curl_multi_socket_action(h->multi, fd, flags, &running);
    if (ret != CURLM_OK)
        report(h, "curl_multi_socket_action", curl_multi_strerror(ret));
    check_done(h);
}

static void on_io(struct ev_loop *loop, ev_io *io, int events)
{
    sock *s = (sock *)io;
    int flags = (events & EV_READ ? CURL_CSELECT_IN : 0) | (events & EV_WRITE ? CURL_CSELECT_OUT : 0);
    socket_action(s->h, s->fd, flags);
}

static void sock_free(nw_http_clt *h, sock *s)
{
    ev_io_stop(h->loop, &s->io);
    if (s->prev)
        s->prev->next = s->next;
    else
        h->socks = s->next;
    if (s->next)
        s->next->prev = s->prev;
    free(s);
}

/* what to wait for on a socket, or nothing more */
static int on_socket(CURL *easy, curl_socket_t fd, int what, void *userp, void *socketp)
{
    nw_http_clt *h = userp;
    sock *s = socketp;
    if (what == CURL_POLL_REMOVE) {
        if (s) {
            curl_multi_assign(h->multi, fd, NULL);
            sock_free(h, s);
        }
        return 0;
    }
    if (s == NULL) {
        s = calloc(1, sizeof(sock));
        if (s == NULL) {
            report(h, "socket", "out of memory");
            return -1;
        }
        s->h = h;
        s->fd = fd;
        s->next = h->socks;
        if (h->socks)
            h->socks->prev = s;
        h->socks = s;
        ev_io_init(&s->io, on_io, fd, EV_READ);
        curl_multi_assign(h->multi, fd, s);
    }
    int events = (what & CURL_POLL_IN ? EV_READ : 0) | (what & CURL_POLL_OUT ? EV_WRITE : 0);
    ev_io_stop(h->loop, &s->io);
    ev_io_set(&s->io, fd, events);
    ev_io_start(h->loop, &s->io);
    return 0;
}

static void on_timer(nw_timer *timer, void *privdata)
{
    socket_action(privdata, CURL_SOCKET_TIMEOUT, 0);
}

/* libcurl wants to be called after timeout_ms; -1: not. never from in
 * here: libcurl must not be called back from its own callback, a timer of
 * 0 does it in the next turn of the loop */
static int on_timeout_change(CURLM *multi, long timeout_ms, void *userp)
{
    nw_http_clt *h = userp;
    nw_timer_stop(&h->timer);
    /* removing the transfers at the end asks for one too: not any more */
    if (timeout_ms >= 0 && !h->releasing) {
        nw_timer_set(&h->timer, timeout_ms / 1000.0, false, on_timer, h);
        nw_timer_start(&h->timer);
    }
    return 0;
}

/*
 * requests
 */

static void request_unlink(nw_http_clt *h, request *r)
{
    if (r->prev)
        r->prev->next = r->next;
    else
        h->requests = r->next;
    if (r->next)
        r->next->prev = r->prev;
    h->in_flight--;
}

static void request_free(request *r)
{
    nw_timer_stop(&r->deadline);
    if (r->easy)
        curl_easy_cleanup(r->easy);
    curl_slist_free_all(r->headers);
    lines_clear(r);
    free(r->lines);
    free(r->body);
    free(r);
}

static void request_answer(nw_http_clt *h, request *r, nw_http_clt_status status, const char *message)
{
    long code = 0;
    if (status == NW_HTTP_CLT_OK)
        curl_easy_getinfo(r->easy, CURLINFO_RESPONSE_CODE, &code);
    if (r->lines)
        r->lines[r->line_count] = NULL;
    static const char *const no_lines[] = { NULL };
    nw_http_clt_reply reply = {
        .status = status,
        .code = (int)code,
        .headers = status == NW_HTTP_CLT_OK && r->lines ? (const char *const *)r->lines : no_lines,
        .body = status == NW_HTTP_CLT_OK && r->body ? r->body : "",
        .body_size = status == NW_HTTP_CLT_OK ? r->body_size : 0,
        .message = message ? message : "",
    };
    if (h->cfg.on_done) {
        char *url = NULL;
        curl_easy_getinfo(r->easy, CURLINFO_EFFECTIVE_URL, &url);
        h->cfg.on_done(status, reply.code, nw_loop_monotonic() - r->start, url ? url : "", reply.message);
    }
    r->callback(&reply, r->privdata);
}

/* libcurl does not look at the timeout of a request that waits for a
 * connection until it gets one, which may be much later */
static void on_deadline(nw_timer *timer, void *privdata)
{
    request *r = privdata;
    nw_http_clt *h = r->h;
    curl_multi_remove_handle(h->multi, r->easy);
    request_unlink(h, r);
    char message[128];
    snprintf(message, sizeof(message), "no answer in %g seconds, most of them waiting for a connection", r->timeout);
    request_answer(h, r, NW_HTTP_CLT_TIMEOUT, message);
    request_free(r);
}

/* the transfers that are over: answered, taken off */
static void check_done(nw_http_clt *h)
{
    CURLMsg *msg;
    int left;
    while (!h->releasing && (msg = curl_multi_info_read(h->multi, &left)) != NULL) {
        if (msg->msg != CURLMSG_DONE)
            continue;
        request *r = NULL;
        CURL *easy = msg->easy_handle;
        CURLcode result = msg->data.result;
        curl_easy_getinfo(easy, CURLINFO_PRIVATE, (char **)&r);
        curl_multi_remove_handle(h->multi, easy);
        request_unlink(h, r);

        char message[CURL_ERROR_SIZE + 64];
        nw_http_clt_status status;
        if (result == CURLE_OK) {
            status = NW_HTTP_CLT_OK;
            message[0] = 0;
        } else if (r->too_big) {
            status = NW_HTTP_CLT_TOO_BIG;
            snprintf(message, sizeof(message), "the body is bigger than %zu bytes", h->cfg.max_body_size);
        } else {
            status = result == CURLE_OPERATION_TIMEDOUT ? NW_HTTP_CLT_TIMEOUT : NW_HTTP_CLT_ERROR;
            snprintf(message, sizeof(message), "%s%s%s", curl_easy_strerror(result),
                    r->error[0] ? ": " : "", r->error);
        }
        /* the callback may make requests: this one is off the lists */
        request_answer(h, r, status, message);
        request_free(r);
    }
}

nw_http_clt *nw_http_clt_create(nw_http_clt_cfg *cfg)
{
    pthread_once(&global_once, global_init);
    if (global_result != CURLE_OK)
        return NULL;
    nw_loop_init();
    nw_http_clt *h = calloc(1, sizeof(nw_http_clt));
    if (h == NULL)
        return NULL;
    h->loop = nw_default_loop;
    h->cfg = *cfg;
    if (h->cfg.max_connections == 0)
        h->cfg.max_connections = DEFAULT_CONNECTIONS;
    if (h->cfg.max_host_connections == 0)
        h->cfg.max_host_connections = DEFAULT_HOST_CONNECTIONS;
    if (h->cfg.max_requests == 0)
        h->cfg.max_requests = DEFAULT_REQUESTS;
    if (h->cfg.timeout <= 0)
        h->cfg.timeout = DEFAULT_TIMEOUT;
    if (h->cfg.max_body_size == 0)
        h->cfg.max_body_size = DEFAULT_BODY_SIZE;
    if (cfg->ca_file) {
        h->ca_file = strdup(cfg->ca_file);
        if (h->ca_file == NULL) {
            free(h);
            return NULL;
        }
    }
    h->cfg.ca_file = h->ca_file;
    h->multi = curl_multi_init();
    if (h->multi == NULL) {
        free(h->ca_file);
        free(h);
        return NULL;
    }
    curl_multi_setopt(h->multi, CURLMOPT_SOCKETFUNCTION, on_socket);
    curl_multi_setopt(h->multi, CURLMOPT_SOCKETDATA, h);
    curl_multi_setopt(h->multi, CURLMOPT_TIMERFUNCTION, on_timeout_change);
    curl_multi_setopt(h->multi, CURLMOPT_TIMERDATA, h);
    curl_multi_setopt(h->multi, CURLMOPT_MAX_TOTAL_CONNECTIONS, (long)h->cfg.max_connections);
    curl_multi_setopt(h->multi, CURLMOPT_MAX_HOST_CONNECTIONS, (long)h->cfg.max_host_connections);
    nw_timer_set(&h->timer, 0, false, on_timer, h);
    return h;
}

int nw_http_clt_request(nw_http_clt *h, nw_http_clt_req *req, nw_http_clt_callback callback, void *privdata)
{
    if (h->releasing || req->url == NULL || h->in_flight >= h->cfg.max_requests)
        return -1;
    request *r = calloc(1, sizeof(request));
    if (r == NULL)
        return -1;
    r->h = h;
    r->callback = callback;
    r->privdata = privdata;
    r->easy = curl_easy_init();
    if (r->easy == NULL) {
        request_free(r);
        return -1;
    }
    CURL *e = r->easy;
    /* methods are upper case: "head" is a HEAD, not a method of its own
     * that waits for a body */
    char method[32];
    snprintf(method, sizeof(method), "%s", req->method ? req->method : "GET");
    for (char *m = method; *m; ++m)
        *m = toupper((unsigned char)*m);
    double timeout = req->timeout > 0 ? req->timeout : h->cfg.timeout;
    bool ok = curl_easy_setopt(e, CURLOPT_URL, req->url) == CURLE_OK;
    curl_easy_setopt(e, CURLOPT_PRIVATE, r);
    curl_easy_setopt(e, CURLOPT_ERRORBUFFER, r->error);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_TIMEOUT_MS, (long)(timeout * 1000));
# if LIBCURL_VERSION_NUM >= 0x075700
    /* a lookup still running when the request ends is left to its thread:
     * libcurl would wait for it else, and the loop with it */
    curl_easy_setopt(e, CURLOPT_QUICK_EXIT, 1L);
# endif
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, r);
    curl_easy_setopt(e, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(e, CURLOPT_HEADERDATA, r);
    curl_easy_setopt(e, CURLOPT_PROTOCOLS_STR, "http,https");
    if (h->ca_file)
        curl_easy_setopt(e, CURLOPT_CAINFO, h->ca_file);
    if (strcmp(method, "HEAD") == 0)
        curl_easy_setopt(e, CURLOPT_NOBODY, 1L);
    else if (strcmp(method, "GET") != 0)
        ok = ok && curl_easy_setopt(e, CURLOPT_CUSTOMREQUEST, method) == CURLE_OK;
    if (req->body) {
        /* the size first: COPYPOSTFIELDS copies that many bytes */
        curl_easy_setopt(e, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)req->body_size);
        ok = ok && curl_easy_setopt(e, CURLOPT_COPYPOSTFIELDS, req->body) == CURLE_OK;
        /* POSTFIELDS makes it a POST: the method asked for, again */
        if (strcmp(method, "POST") != 0)
            curl_easy_setopt(e, CURLOPT_CUSTOMREQUEST, method);
    } else if (strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0 || strcmp(method, "PATCH") == 0) {
        /* no body, but a method that has one: Content-Length: 0, as some
         * servers answer 411 without it */
        curl_easy_setopt(e, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)0);
        ok = ok && curl_easy_setopt(e, CURLOPT_COPYPOSTFIELDS, "") == CURLE_OK;
        if (strcmp(method, "POST") != 0)
            curl_easy_setopt(e, CURLOPT_CUSTOMREQUEST, method);
    }
    for (const char *const *p = req->headers; ok && p && *p; ++p) {
        /* libcurl sends a header as it is: a line break in it would let what
         * follows pose as further headers, or as a second request */
        struct curl_slist *list = strpbrk(*p, "\r\n") ? NULL : curl_slist_append(r->headers, *p);
        if (list == NULL)
            ok = false;
        else
            r->headers = list;
    }
    /* no "Expect: 100-continue" and its wait for a body: the server answers
     * or it does not */
    if (ok && req->body) {
        struct curl_slist *list = curl_slist_append(r->headers, "Expect:");
        if (list == NULL)
            ok = false;
        else
            r->headers = list;
    }
    if (ok && r->headers)
        curl_easy_setopt(e, CURLOPT_HTTPHEADER, r->headers);
    if (!ok || curl_multi_add_handle(h->multi, e) != CURLM_OK) {
        request_free(r);
        return -1;
    }
    r->next = h->requests;
    if (h->requests)
        h->requests->prev = r;
    h->requests = r;
    h->in_flight++;
    r->start = nw_loop_monotonic();
    r->timeout = timeout;
    nw_timer_set(&r->deadline, timeout + DEADLINE_DELAY, false, on_deadline, r);
    nw_timer_start(&r->deadline);
    return 0;
}

const char *nw_http_clt_get_header(nw_http_clt_reply *reply, const char *name)
{
    size_t len = strlen(name);
    for (const char *const *p = reply->headers; p && *p; ++p) {
        const char *line = *p;
        if (strncasecmp(line, name, len) == 0 && line[len] == ':') {
            const char *value = line + len + 1;
            while (*value == ' ' || *value == '\t')
                value++;
            return value;
        }
    }
    return NULL;
}

void nw_http_clt_get_stats(nw_http_clt *h, nw_http_clt_stats *stats)
{
    stats->in_flight = h->in_flight;
}

void nw_http_clt_release(nw_http_clt *h)
{
    h->releasing = true;
    nw_timer_stop(&h->timer);
    while (h->requests) {
        request *r = h->requests;
        curl_multi_remove_handle(h->multi, r->easy);
        request_unlink(h, r);
        request_answer(h, r, NW_HTTP_CLT_SHUTDOWN, "shutting down");
        request_free(r);
    }
    curl_multi_cleanup(h->multi);
    /* what libcurl did not say it is done with */
    while (h->socks)
        sock_free(h, h->socks);
    free(h->ca_file);
    free(h);
}
