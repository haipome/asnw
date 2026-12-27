/*
 * HTTP server: HTTP/1.0 and HTTP/1.1 on top of nw_svr.
 */

# include <pthread.h>
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <strings.h>
# include <time.h>

# include "nw_http_svr.h"

# define NW_HTTP_DEFAULT_MAX_REQUEST    (64 * 1024)
# define NW_HTTP_MAX_REQUEST_LIMIT      (1024 * 1024 * 1024)
# define NW_HTTP_DEFAULT_KEEP_ALIVE     60.0
# define NW_HTTP_DEFAULT_REQUEST_TIME   10.0
/* a response whose head and body fit in this many bytes goes out in one
 * write, bigger bodies are written separately and never copied */
# define NW_HTTP_SEND_BUF_SIZE          (16 * 1024)

/* a line break in a header would let its content pose as further headers
 * or as a second response */
static bool has_line_break(const char *s, size_t len)
{
    return memchr(s, '\r', len) != NULL || memchr(s, '\n', len) != NULL;
}

/*
 * server
 */

/* what the server keeps per connection, it is the privdata of the session */
typedef struct nw_http_conn {
    nw_http_frame frame;
    /* status to refuse the request with, found while framing */
    int error;
    /* a request was handed to on_request and is not answered yet */
    bool pending;
    /* that request: was it a HEAD, does the client want keep-alive */
    bool head_request;
    bool keep_alive;
    /* a request arrived while one was pending: close after the answer */
    bool close_after_reply;
    bool continue_sent;
    /* a request is arriving and has until its deadline to be complete */
    bool receiving;
    /* how much of the last response was still to be written, when it was
     * sent and each time the keep-alive timeout passed since */
    size_t unsent;
} nw_http_conn;

nw_http_svr *nw_http_svr_of(nw_ses *ses)
{
    return ((nw_svr *)ses->svr)->privdata;
}

static const char *http_date(nw_http_svr *svr)
{
    time_t t = (time_t)nw_loop_now();
    if (t != svr->date_time) {
        struct tm tm;
        gmtime_r(&t, &tm);
        strftime(svr->date, sizeof(svr->date), "%a, %d %b %Y %H:%M:%S GMT", &tm);
        svr->date_time = t;
    }
    return svr->date;
}

static bool is_auto_header(nw_http_header *header)
{
    return nw_http_header_is(header, "Content-Length") || nw_http_header_is(header, "Connection") ||
        nw_http_header_is(header, "Transfer-Encoding");
}

/* can it be sent: a status of three digits, and no line break that would
 * let what follows it pose as a further header, or as another response */
static bool is_valid(nw_http_response *rsp)
{
    if (rsp->status < 100 || rsp->status > 999 || rsp->header_count > NW_HTTP_MAX_HEADERS)
        return false;
    if (rsp->reason && has_line_break(rsp->reason, strlen(rsp->reason)))
        return false;
    for (uint32_t i = 0; i < rsp->header_count; ++i) {
        nw_http_header *header = &rsp->headers[i];
        size_t name_len = strlen(header->name);
        if (name_len == 0 || has_line_break(header->name, name_len) ||
                has_line_break(header->value, strlen(header->value)))
            return false;
    }
    return true;
}

/* send a response on a connection and decide what becomes of it. the
 * session is not closed in here: that comes later, from the loop */
static int http_send(nw_http_svr *svr, nw_ses *ses, nw_http_conn *conn, nw_http_response *rsp, bool keep_alive)
{
    const char *reason = rsp->reason ? rsp->reason : nw_http_status_text(rsp->status);
    /* these never have a body, and say nothing about its length */
    bool bodyless = rsp->status < 200 || rsp->status == 204 || rsp->status == 304;
    size_t body_size = bodyless ? 0 : rsp->body_size;
    bool has_date = false;

    if (!is_valid(rsp))
        return -1;
    size_t need = 160 + strlen(reason);
    for (uint32_t i = 0; i < rsp->header_count; ++i)
        need += strlen(rsp->headers[i].name) + strlen(rsp->headers[i].value) + 4;
    if (need > svr->send_buf_size) {
        size_t new_size = svr->send_buf_size;
        while (new_size < need)
            new_size *= 2;
        char *new_buf = realloc(svr->send_buf, new_size);
        if (new_buf == NULL)
            return -1;
        svr->send_buf = new_buf;
        svr->send_buf_size = new_size;
    }

    char *buf = svr->send_buf;
    size_t len = sprintf(buf, "HTTP/1.1 %d %s\r\n", rsp->status, reason);
    for (uint32_t i = 0; i < rsp->header_count; ++i) {
        nw_http_header *header = &rsp->headers[i];
        if (is_auto_header(header))
            continue;
        if (nw_http_header_is(header, "Date"))
            has_date = true;
        len += sprintf(buf + len, "%s: %s\r\n", header->name, header->value);
    }
    if (!has_date)
        len += sprintf(buf + len, "Date: %s\r\n", http_date(svr));
    if (!bodyless)
        len += sprintf(buf + len, "Content-Length: %zu\r\n", rsp->body_size);
    len += sprintf(buf + len, "Connection: %s\r\n\r\n", keep_alive ? "keep-alive" : "close");

    /* a HEAD gets the head it would get for a GET, and no body */
    if (conn->head_request)
        body_size = 0;

    conn->pending = false;

    int ret;
    if (body_size > 0 && len + body_size <= svr->send_buf_size) {
        memcpy(buf + len, rsp->body, body_size);
        ret = nw_ses_send(ses, buf, len + body_size);
    } else {
        ret = nw_ses_send(ses, buf, len);
        if (ret == 0 && body_size > 0)
            ret = nw_ses_send(ses, rsp->body, body_size);
    }
    if (ret < 0)
        return -1;

    if (keep_alive) {
        /* idle again: the keep-alive timeout applies from here */
        conn->unsent = nw_ses_pending(ses);
        nw_svr_set_idle_timeout(svr->raw_svr, ses, svr->keep_alive_timeout);
    } else {
        /* an orderly close, so that the response is not lost to a reset if
         * the client is still sending */
        nw_svr_shutdown(svr->raw_svr, ses);
    }

    return 0;
}

/* refuse a request: a short text response, then the connection is closed */
static void http_refuse(nw_http_svr *svr, nw_ses *ses, nw_http_conn *conn, int status)
{
    char body[64];
    nw_http_response rsp;
    rsp.status = status;
    rsp.reason = NULL;
    rsp.close = true;
    rsp.header_count = 0;
    nw_http_add_header(&rsp, "Content-Type", "text/plain");
    rsp.body = body;
    rsp.body_size = snprintf(body, sizeof(body), "%d %s\n", status, nw_http_status_text(status));

    if (svr->type.on_error_msg) {
        char msg[100];
        snprintf(msg, sizeof(msg), "request refused: %d %s", status, nw_http_status_text(status));
        svr->type.on_error_msg(ses, msg);
    }
    conn->head_request = false;
    http_send(svr, ses, conn, &rsp, false);
}

int nw_http_reply(nw_ses *ses, nw_http_response *rsp)
{
    if (ses->ses_type != NW_SES_TYPE_COMMON || ses->id == 0)
        return -1;
    nw_http_svr *svr = nw_http_svr_of(ses);
    nw_http_conn *conn = ses->privdata;
    if (!conn->pending || ses->closing)
        return -1;
    bool keep_alive = conn->keep_alive && !rsp->close && !conn->close_after_reply && !svr->shutting_down;
    return http_send(svr, ses, conn, rsp, keep_alive);
}

/*
 * with threads a response for a connection of another thread travels
 * there as one block, sent through the hub (nw_hub_send): this header,
 * then all the strings and the body.
 */
struct reply_request {
    int status;
    bool close;
    uint32_t reason_len;
    uint32_t header_count;
    size_t body_size;
    /* the reason, the header names and values, each with its '\0', then
     * the body */
    char data[];
};

/* on the worker of the connection, called by the hub with what was sent
 * to it: put the response together again */
static void on_hub_send(nw_ses *ses, const void *data, size_t size)
{
    const struct reply_request *request = data;
    nw_http_response rsp;
    const char *p = request->data;
    rsp.status = request->status;
    rsp.close = request->close;
    rsp.reason = NULL;
    if (request->reason_len > 0) {
        /* sent along with its '\0' */
        rsp.reason = p;
        p += request->reason_len;
    }
    rsp.header_count = request->header_count;
    for (uint32_t i = 0; i < rsp.header_count; ++i) {
        /* a header is not const in its type, as a request is parsed in
         * place. a response is only read */
        rsp.headers[i].name = (char *)p;
        p += strlen(p) + 1;
        rsp.headers[i].value = (char *)p;
        p += strlen(p) + 1;
    }
    rsp.body = p;
    rsp.body_size = request->body_size;
    nw_http_reply(ses, &rsp);
}

/* the buffer a reply for another thread is put together in, as rpc_pack
 * does. nw_hub_send copies it before it returns, so every thread that
 * replies has one: it grows to the biggest reply the thread has sent, and
 * is freed when the thread ends */
# define POST_BUF_MIN_SIZE (64 * 1024)

static __thread void *post_buf;
static __thread size_t post_buf_size;
static pthread_key_t post_buf_key;
static bool post_buf_key_ok;
static pthread_once_t post_buf_once = PTHREAD_ONCE_INIT;

static void create_post_buf_key(void)
{
    post_buf_key_ok = pthread_key_create(&post_buf_key, free) == 0;
}

static void *get_post_buf(size_t size)
{
    if (size <= post_buf_size)
        return post_buf;

    /* twice what is asked for, not to grow again for every reply that is
     * a little bigger than the last */
    size_t want = size <= SIZE_MAX / 2 ? size * 2 : size;
    if (want < POST_BUF_MIN_SIZE)
        want = POST_BUF_MIN_SIZE;
    pthread_once(&post_buf_once, create_post_buf_key);
    if (!post_buf_key_ok)
        return NULL;
    void *buf = malloc(want);
    if (buf == NULL)
        return NULL;
    /* the key is what frees it at the end of the thread */
    if (pthread_setspecific(post_buf_key, buf) != 0) {
        free(buf);
        return NULL;
    }
    free(post_buf);
    post_buf = buf;
    post_buf_size = want;
    return buf;
}

static int post_reply(nw_http_svr *svr, uint64_t id, nw_http_response *rsp)
{
    /* told here: on the thread of the connection nobody could be, and the
     * request would never be answered */
    if (id == 0 || !is_valid(rsp))
        return -1;
    size_t reason_len = rsp->reason ? strlen(rsp->reason) + 1 : 0;
    size_t size = sizeof(struct reply_request) + reason_len + rsp->body_size;
    for (uint32_t i = 0; i < rsp->header_count; ++i)
        size += strlen(rsp->headers[i].name) + strlen(rsp->headers[i].value) + 2;

    struct reply_request *request = get_post_buf(size);
    if (request == NULL)
        return -1;
    memset(request, 0, sizeof(struct reply_request));
    request->status = rsp->status;
    request->close = rsp->close;
    request->reason_len = reason_len;
    request->header_count = rsp->header_count;
    request->body_size = rsp->body_size;
    char *p = request->data;
    if (reason_len > 0) {
        memcpy(p, rsp->reason, reason_len);
        p += reason_len;
    }
    for (uint32_t i = 0; i < rsp->header_count; ++i) {
        nw_http_header *header = &rsp->headers[i];
        size_t name_size = strlen(header->name) + 1;
        size_t value_size = strlen(header->value) + 1;
        memcpy(p, header->name, name_size);
        p += name_size;
        memcpy(p, header->value, value_size);
        p += value_size;
    }
    if (rsp->body_size > 0)
        memcpy(p, rsp->body, rsp->body_size);

    return nw_hub_send(svr->hub, id, request, size);
}

int nw_http_reply_id(nw_http_svr *svr, uint64_t id, nw_http_response *rsp)
{
    if (svr->hub) {
        /* svr may be the server of any thread, or the front one: the id
         * tells which worker the connection is on */
        if (nw_hub_index(svr->hub) != (int)nw_hub_index_of(id))
            return post_reply(svr, id, rsp);
        svr = nw_hub_svr(svr->hub)->privdata;
    }
    nw_ses *ses = nw_svr_get(svr->raw_svr, id);
    if (ses == NULL)
        return -1;
    return nw_http_reply(ses, rsp);
}

int nw_http_reply_body(nw_ses *ses, int status, const char *content_type, const void *body, size_t size)
{
    nw_http_response rsp;
    rsp.status = status;
    rsp.reason = NULL;
    rsp.close = false;
    rsp.header_count = 0;
    if (content_type)
        nw_http_add_header(&rsp, "Content-Type", content_type);
    rsp.body = body;
    rsp.body_size = size;
    return nw_http_reply(ses, &rsp);
}

/* "100 Continue" can't be sent from decode_pkg, which must not send. the
 * connection is noted here and served by a zero delay timer */
static void on_continue_timer(nw_timer *timer, void *privdata)
{
    static const char msg[] = "HTTP/1.1 100 Continue\r\n\r\n";
    nw_http_svr *svr = privdata;
    for (uint32_t i = 0; i < svr->continue_count; ++i) {
        nw_ses *ses = nw_svr_get(svr->raw_svr, svr->continue_ids[i]);
        if (ses == NULL)
            continue;
        nw_http_conn *conn = ses->privdata;
        /* the request noted may be done, and the one now coming did not
         * ask, or comes while the one before is unanswered */
        if (conn->receiving && conn->frame.expect_continue && !conn->pending)
            nw_ses_send(ses, msg, sizeof(msg) - 1);
    }
    svr->continue_count = 0;
}

static void want_continue(nw_http_svr *svr, nw_ses *ses)
{
    if (svr->continue_count == svr->continue_total) {
        uint32_t new_total = svr->continue_total ? svr->continue_total * 2 : 16;
        uint64_t *new_ids = realloc(svr->continue_ids, new_total * sizeof(uint64_t));
        if (new_ids == NULL)
            return;
        svr->continue_ids = new_ids;
        svr->continue_total = new_total;
    }
    svr->continue_ids[svr->continue_count++] = ses->id;
    /* set once at the create, of interval 0: started again it fires at
     * once. not set again: it may have fired in this turn of the loop and
     * wait to be called, which a set would make libev forget */
    nw_timer_start(&svr->continue_timer);
}

static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    nw_http_svr *svr = nw_http_svr_of(ses);
    nw_http_conn *conn = ses->privdata;
    char *s = data;

    if (conn->error)
        return max;

    if (conn->frame.scanned == 0 && conn->frame.head_size == 0) {
        /* empty lines between requests are tolerated, on_recv_pkg drops them */
        if (s[0] == '\r') {
            if (max < 2)
                return 0;
            if (s[1] == '\n')
                return 2;
        }
        if (!conn->receiving) {
            /* the first bytes of a request: all of it has to be here in
             * time, however slowly the rest trickles in. it is not idle any
             * more: a pause in it is no end of a keep-alive */
            conn->receiving = true;
            nw_svr_set_idle_timeout(svr->raw_svr, ses, 0);
            nw_svr_set_deadline(svr->raw_svr, ses, svr->request_timeout);
        }
    }

    int ret = nw_http_frame_request(&conn->frame, s, max, svr->max_request_size);
    if (ret == 0 && max >= svr->max_request_size) {
        /* the buffer is full and the request is not: it will never fit */
        ret = conn->frame.head_size ? -413 : -431;
    }
    if (ret < 0) {
        /* decode_pkg must not send: hand what is there to on_recv_pkg as a
         * message, it sends the refusal */
        conn->error = -ret;
        return max;
    }
    /* not while the request before is unanswered: the client would take
     * it for an answer to that one, and this request is dropped if it is
     * complete before that answer (no pipelining) */
    if (ret == 0 && conn->frame.head_size && conn->frame.expect_continue &&
            !conn->continue_sent && !conn->pending) {
        conn->continue_sent = true;
        want_continue(svr, ses);
    }

    return ret;
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    nw_http_svr *svr = nw_http_svr_of(ses);
    nw_http_conn *conn = ses->privdata;
    char *s = data;

    if (!conn->error && size == 2 && s[0] == '\r' && s[1] == '\n')
        return;

    nw_http_frame frame = conn->frame;
    int error = conn->error;
    memset(&conn->frame, 0, sizeof(conn->frame));
    conn->continue_sent = false;
    conn->receiving = false;
    nw_svr_set_deadline(svr->raw_svr, ses, 0);

    if (conn->pending) {
        /* pipelining is not supported: this request is dropped and the
         * connection ends with the answer to the one before */
        conn->error = 0;
        conn->close_after_reply = true;
        return;
    }
    if (error) {
        http_refuse(svr, ses, conn, error);
        return;
    }

    nw_http_request req;
    int status = nw_http_frame_parse(&frame, s, &req);
    if (status != 0) {
        http_refuse(svr, ses, conn, status);
        return;
    }

    /* the handler may take as long as it needs: no idle timeout while a
     * request is waiting for its answer */
    nw_svr_set_idle_timeout(svr->raw_svr, ses, 0);
    conn->pending = true;
    conn->keep_alive = req.keep_alive;
    conn->head_request = strcmp(req.method, "HEAD") == 0;
    svr->type.on_request(ses, &req);
}

static void on_open(nw_ses *ses)
{
    nw_http_svr *svr = nw_http_svr_of(ses);
    if (svr->type.on_open)
        svr->type.on_open(ses);
    /* accepted just before, it was on its way to this thread */
    if (svr->shutting_down)
        nw_svr_shutdown(svr->raw_svr, ses);
}

static void on_close(nw_ses *ses)
{
    nw_http_svr *svr = nw_http_svr_of(ses);
    if (svr->type.on_close)
        svr->type.on_close(ses);
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    nw_http_svr *svr = nw_http_svr_of(ses);
    if (svr->type.on_error_msg)
        svr->type.on_error_msg(ses, msg);
}

static void *on_privdata_alloc(void *raw_svr)
{
    nw_http_svr *svr = ((nw_svr *)raw_svr)->privdata;
    nw_http_conn *conn = nw_cache_alloc(svr->conn_cache);
    if (conn)
        memset(conn, 0, sizeof(nw_http_conn));
    return conn;
}

static void on_privdata_free(void *raw_svr, void *privdata)
{
    nw_http_svr *svr = ((nw_svr *)raw_svr)->privdata;
    nw_cache_free(svr->conn_cache, privdata);
}

/* the idle timeout or the request deadline of a connection has passed */
static void on_timeout(nw_ses *ses)
{
    nw_http_svr *svr = nw_http_svr_of(ses);
    nw_http_conn *conn = ses->privdata;
    if (conn->pending) {
        /* waiting for the handler, which is not the client's fault */
        return;
    }
    if (conn->receiving) {
        /* a request that was started and not finished in time */
        http_refuse(svr, ses, conn, 408);
    } else if (nw_ses_pending(ses) != conn->unsent) {
        /* not idle: it was busy with the response, some more of which went
         * out. it times out again one period later */
        conn->unsent = nw_ses_pending(ses);
    } else {
        /* a keep-alive connection nobody uses any more */
        nw_svr_close(svr->raw_svr, ses);
    }
}

/* the time for the last answers is over */
static void on_shutdown_timer(nw_timer *timer, void *privdata)
{
    nw_http_svr *svr = privdata;
    nw_svr_iterator iter;
    nw_ses *ses;
    nw_svr_iter_init(&iter, svr->raw_svr);
    while ((ses = nw_svr_next(&iter)) != NULL)
        nw_svr_close(svr->raw_svr, ses);
}

static void http_svr_free(nw_http_svr *svr)
{
    nw_timer_stop(&svr->continue_timer);
    nw_timer_stop(&svr->shutdown_timer);
    if (svr->raw_svr)
        nw_svr_release(svr->raw_svr);
    if (svr->conn_cache)
        nw_cache_release(svr->conn_cache);
    free(svr->continue_ids);
    free(svr->send_buf);
    free(svr);
}

/*
 * the settings, and what the nw_svr underneath is made from. with threads
 * this runs once for the front server (with_svr false: its nw_svr is the
 * accepting one of the hub) and once on every worker thread.
 */
static nw_http_svr *http_svr_new(nw_http_svr_cfg *cfg, nw_http_svr_type *type, void *privdata, bool with_svr,
        nw_svr_cfg *raw_cfg_out, nw_svr_type *raw_type_out)
{
    nw_http_svr *svr = malloc(sizeof(nw_http_svr));
    if (svr == NULL)
        return NULL;
    memset(svr, 0, sizeof(nw_http_svr));
    svr->type = *type;
    svr->privdata = privdata;
    svr->max_request_size = cfg->max_request_size ? cfg->max_request_size : NW_HTTP_DEFAULT_MAX_REQUEST;
    if (svr->max_request_size > NW_HTTP_MAX_REQUEST_LIMIT)
        svr->max_request_size = NW_HTTP_MAX_REQUEST_LIMIT;
    svr->keep_alive_timeout = cfg->keep_alive_timeout > 0 ? cfg->keep_alive_timeout : NW_HTTP_DEFAULT_KEEP_ALIVE;
    svr->request_timeout = cfg->request_timeout > 0 ? cfg->request_timeout : NW_HTTP_DEFAULT_REQUEST_TIME;
    svr->send_buf_size = NW_HTTP_SEND_BUF_SIZE;
    svr->send_buf = malloc(svr->send_buf_size);
    svr->conn_cache = nw_cache_create(sizeof(nw_http_conn));
    if (svr->send_buf == NULL || svr->conn_cache == NULL) {
        http_svr_free(svr);
        return NULL;
    }

    nw_svr_cfg raw_cfg;
    memset(&raw_cfg, 0, sizeof(raw_cfg));
    raw_cfg.bind_count = cfg->bind_count;
    raw_cfg.binds = cfg->binds;
    raw_cfg.max_pkg_size = svr->max_request_size;
    raw_cfg.buf_limit = cfg->buf_limit;
    raw_cfg.read_mem = cfg->read_mem;
    raw_cfg.write_mem = cfg->write_mem;
    raw_cfg.reuse_port = cfg->reuse_port;
    raw_cfg.proxy_protocol = cfg->proxy_protocol;
    raw_cfg.idle_timeout = svr->keep_alive_timeout;

    nw_svr_type raw_type;
    memset(&raw_type, 0, sizeof(raw_type));
    raw_type.decode_pkg = decode_pkg;
    raw_type.on_recv_pkg = on_recv_pkg;
    raw_type.on_open = on_open;
    raw_type.proxy_trusted = type->proxy_trusted;
    raw_type.on_close = on_close;
    raw_type.on_error_msg = on_error_msg;
    raw_type.on_timeout = on_timeout;
    raw_type.on_drain = type->on_drain;
    raw_type.on_privdata_alloc = on_privdata_alloc;
    raw_type.on_privdata_free = on_privdata_free;

    if (with_svr) {
        svr->raw_svr = nw_svr_create(&raw_cfg, &raw_type, svr);
        if (svr->raw_svr == NULL) {
            http_svr_free(svr);
            return NULL;
        }
        nw_timer_set(&svr->continue_timer, 0, false, on_continue_timer, svr);
        nw_timer_set(&svr->shutdown_timer, NW_HTTP_SHUTDOWN_TIMEOUT, false, on_shutdown_timer, svr);
    }
    if (raw_cfg_out)
        *raw_cfg_out = raw_cfg;
    if (raw_type_out)
        *raw_type_out = raw_type;
    return svr;
}

/*
 * with threads. the hub calls these on each worker thread.
 */

/* a complete nw_http_svr for this thread; the hub puts the connections
 * into its nw_svr */
static nw_svr *worker_svr_create(nw_hub *hub, uint32_t index)
{
    nw_http_svr *front = hub->privdata;
    nw_http_svr *svr = http_svr_new(front->creating_cfg, &front->type, front->privdata, true, NULL, NULL);
    if (svr == NULL)
        return NULL;
    svr->hub = hub;
    svr->front = front;
    return svr->raw_svr;
}

static void worker_svr_release(nw_hub *hub, uint32_t index, nw_svr *raw_svr)
{
    http_svr_free(raw_svr->privdata);
}

static int on_thread_start(nw_hub *hub, uint32_t index)
{
    nw_http_svr *svr = nw_hub_svr(hub)->privdata;
    return svr->type.on_thread_start(svr, index);
}

static void on_thread_stop(nw_hub *hub, uint32_t index)
{
    nw_http_svr *svr = nw_hub_svr(hub)->privdata;
    svr->type.on_thread_stop(svr, index);
}

static void on_hub_post(nw_hub *hub, uint32_t index, const void *data, size_t size)
{
    nw_http_svr *svr = nw_hub_svr(hub)->privdata;
    svr->type.on_hub_post(svr, index, data, size);
}

nw_http_svr *nw_http_svr_create(nw_http_svr_cfg *cfg, nw_http_svr_type *type, void *privdata)
{
    if (type->on_request == NULL)
        return NULL;
    for (uint32_t i = 0; i < cfg->bind_count; ++i) {
        if (cfg->binds[i].sock_type != SOCK_STREAM)
            return NULL;
    }
    if (cfg->thread_count == 0)
        return http_svr_new(cfg, type, privdata, true, NULL, NULL);

    /* the front server: it has the hub, whose accepting nw_svr stands in
     * for raw_svr. the workers each make their own from the same cfg */
    nw_hub_cfg hub_cfg;
    nw_hub_type hub_type;
    memset(&hub_cfg, 0, sizeof(hub_cfg));
    memset(&hub_type, 0, sizeof(hub_type));
    nw_http_svr *svr = http_svr_new(cfg, type, privdata, false, &hub_cfg.svr, &hub_type.svr);
    if (svr == NULL)
        return NULL;
    hub_cfg.thread_count = cfg->thread_count;
    hub_cfg.queue_limit = cfg->queue_limit;
    hub_type.on_svr_create = worker_svr_create;
    hub_type.on_svr_release = worker_svr_release;
    hub_type.on_send = on_hub_send;
    if (type->on_thread_start)
        hub_type.on_thread_start = on_thread_start;
    if (type->on_thread_stop)
        hub_type.on_thread_stop = on_thread_stop;
    if (type->on_hub_post)
        hub_type.on_post = on_hub_post;

    svr->creating_cfg = cfg;
    svr->hub = nw_hub_create(&hub_cfg, &hub_type, svr);
    svr->creating_cfg = NULL;
    if (svr->hub == NULL) {
        http_svr_free(svr);
        return NULL;
    }
    svr->raw_svr = svr->hub->acceptor;
    return svr;
}

/* on the thread of the connections: those with a request that is being
 * handled are closed by its answer, see nw_http_reply */
static void shutdown_conns(nw_http_svr *svr)
{
    svr->shutting_down = true;
    nw_svr_iterator iter;
    nw_ses *ses;
    nw_svr_iter_init(&iter, svr->raw_svr);
    while ((ses = nw_svr_next(&iter)) != NULL) {
        nw_http_conn *conn = ses->privdata;
        if (!conn->pending)
            nw_svr_shutdown(svr->raw_svr, ses);
    }
    nw_timer_start(&svr->shutdown_timer);
}

static void worker_shutdown(nw_hub *hub, void *privdata)
{
    shutdown_conns(nw_hub_svr(hub)->privdata);
}

/* these four are for the server nw_http_svr_create returned, not for the
 * one of a worker thread */
int nw_http_svr_start(nw_http_svr *svr)
{
    if (svr->front)
        return -1;
    return svr->hub ? nw_hub_start(svr->hub) : nw_svr_start(svr->raw_svr);
}

int nw_http_svr_stop(nw_http_svr *svr)
{
    if (svr->front)
        return -1;
    return svr->hub ? nw_hub_stop(svr->hub) : nw_svr_stop(svr->raw_svr);
}

int nw_http_svr_shutdown(nw_http_svr *svr)
{
    if (svr->front)
        return -1;
    if (svr->shutting_down)
        return 0;
    if (svr->hub && nw_hub_run(svr->hub, worker_shutdown, NULL, NULL, NULL) < 0)
        return -1;
    /* not only stopped: the kernel would go on to take connections, which
     * nobody serves */
    for (uint32_t i = 0; i < svr->raw_svr->bind_count; ++i)
        nw_ses_close(&svr->raw_svr->binds[i]);
    if (svr->hub)
        svr->shutting_down = true;
    else
        shutdown_conns(svr);
    return 0;
}

void nw_http_svr_release(nw_http_svr *svr)
{
    if (svr->front)
        return;
    if (svr->hub) {
        /* ends the workers, each of which frees its own server */
        nw_hub_release(svr->hub);
        svr->raw_svr = NULL;
    }
    http_svr_free(svr);
}
