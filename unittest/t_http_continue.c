/*
 * "100 Continue" goes only where the client can take it for what it is:
 * an HTTP/1.1 request that is the only one on its connection waiting for
 * an answer. an HTTP/1.0 request gets none (RFC 9110 10.1.1), nor does a
 * request that comes while the one before is unanswered.
 *
 * Regression (fixed): both got one. a 1.0 client knows no interim
 * response, and the client of the second request took the 100 for an
 * answer to the first.
 */
# include "common.h"
# include "nw_http_svr.h"

# define BIG_SIZE 4096
# include "http_client.h"

static nw_http_svr *svr;
static uint64_t slow_id;
static nw_timer slow_timer;

static void on_slow_timer(nw_timer *timer, void *privdata)
{
    nw_http_response rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.status = 200;
    rsp.body = "slow";
    rsp.body_size = 4;
    CHECK_EQ(nw_http_reply_id(svr, slow_id, &rsp), 0);
}

static void on_request(nw_ses *ses, nw_http_request *req)
{
    if (strcmp(req->path, "/slow") == 0) {
        slow_id = ses->id;
        nw_timer_set(&slow_timer, 0.3, false, on_slow_timer, NULL);
        nw_timer_start(&slow_timer);
        return;
    }
    CHECK_EQ(nw_http_reply_body(ses, 200, "text/plain", req->body, req->body_size), 0);
}

static void expect_answer(struct client *c, int status, const char *body)
{
    struct response rsp;
    CHECK(client_read(c, &rsp, status == 100, 3.0));
    CHECK_EQ(rsp.status, status);
    if (body)
        CHECK(strcmp(rsp.body, body) == 0);
}

/* nothing comes for a while */
static void expect_nothing(struct client *c)
{
    client_pump(c, 0.1);
    CHECK_EQ(c->len, 0);
    CHECK(!c->eof);
}

int main(void)
{
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_http_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    nw_http_svr_type st;
    memset(&st, 0, sizeof(st));
    st.on_request = on_request;
    svr = nw_http_svr_create(&cfg, &st, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_http_svr_start(svr), 0);
    nw_addr addr;
    CHECK_EQ(nw_sock_local_addr(svr->raw_svr->binds[0].sockfd, &addr), 0);

    /* HTTP/1.1, alone: the go-ahead comes before the body */
    struct client *c = client_new(&addr);
    client_puts(c, "POST /a HTTP/1.1\r\nHost: t\r\nExpect: 100-continue\r\nContent-Length: 4\r\n\r\n");
    expect_answer(c, 100, NULL);
    client_puts(c, "body");
    expect_answer(c, 200, "body");
    client_free(c);

    /* HTTP/1.0: no go-ahead, the body is taken when it comes */
    c = client_new(&addr);
    client_puts(c, "POST /a HTTP/1.0\r\nHost: t\r\nExpect: 100-continue\r\nContent-Length: 4\r\n\r\n");
    expect_nothing(c);
    client_puts(c, "body");
    expect_answer(c, 200, "body");
    client_free(c);

    /* the head of a second request while the first is unanswered: the
     * first answer is the first thing that comes */
    c = client_new(&addr);
    client_puts(c, "GET /slow HTTP/1.1\r\nHost: t\r\n\r\n");
    client_puts(c, "POST /a HTTP/1.1\r\nHost: t\r\nExpect: 100-continue\r\nContent-Length: 4\r\n\r\n");
    expect_answer(c, 200, "slow");
    expect_nothing(c);
    /* the second request is served when its body comes */
    client_puts(c, "body");
    expect_answer(c, 200, "body");
    client_free(c);

    nw_http_svr_release(svr);
    nw_loop_release();
    return 0;
}
