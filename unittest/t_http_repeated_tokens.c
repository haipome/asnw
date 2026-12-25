/*
 * a list header sent on several lines is one list (RFC 9110 5.3): the
 * tokens of every Connection line decide keep-alive, and every Connection,
 * Upgrade and Sec-WebSocket-Protocol line counts in a websocket handshake.
 *
 * Regression (fixed): nw_http_svr looked at the last Connection line only, so
 * "close" on an earlier one was missed. nw_ws_svr looked at the first line of
 * each, so "Connection: keep-alive" then "Connection: Upgrade" was refused.
 */
# include "common.h"
# include "nw_http_svr.h"
# include "nw_ws_svr.h"

# define BIG_SIZE 4096
# include "http_client.h"

static void on_request(nw_ses *ses, nw_http_request *req)
{
    CHECK_EQ(nw_http_reply_body(ses, 200, "text/plain", "ok", 2), 0);
}

static void on_message(nw_ses *ses, bool binary, void *data, size_t size)
{
}

static void local_addr(nw_svr *raw_svr, nw_addr *addr)
{
    CHECK_EQ(nw_sock_local_addr(raw_svr->binds[0].sockfd, addr), 0);
}

/* send a request, read the answer. return the connection */
static struct client *ask(nw_addr *addr, const char *request, struct response *rsp)
{
    struct client *c = client_new(addr);
    client_puts(c, request);
    CHECK(client_read(c, rsp, false, 3.0));
    return c;
}

# define WS_HEAD "GET / HTTP/1.1\r\nHost: t\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n" \
                 "Sec-WebSocket-Version: 13\r\nUpgrade: websocket\r\n"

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
    nw_http_svr *svr = nw_http_svr_create(&cfg, &st, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_http_svr_start(svr), 0);
    nw_addr addr;
    local_addr(svr->raw_svr, &addr);

    nw_ws_svr_cfg ws_cfg;
    memset(&ws_cfg, 0, sizeof(ws_cfg));
    ws_cfg.bind_count = 1;
    ws_cfg.binds = &bind;
    ws_cfg.protocol = "chat.v1";
    nw_ws_svr_type ws_type;
    memset(&ws_type, 0, sizeof(ws_type));
    ws_type.on_message = on_message;
    nw_ws_svr *ws = nw_ws_svr_create(&ws_cfg, &ws_type, NULL);
    CHECK(ws != NULL);
    CHECK_EQ(nw_ws_svr_start(ws), 0);
    nw_addr ws_addr;
    local_addr(ws->raw_svr, &ws_addr);

    struct response rsp;

    /* HTTP/1.1, "close" on the first of two lines: the connection ends */
    struct client *c = ask(&addr, "GET / HTTP/1.1\r\nHost: t\r\nConnection: close\r\nConnection: x-foo\r\n\r\n", &rsp);
    CHECK_EQ(rsp.status, 200);
    CHECK(strstr(rsp.head, "\r\nConnection: close\r\n") != NULL);
    CHECK(client_closed(c, 3.0));
    client_free(c);

    /* HTTP/1.0, "keep-alive" on the second line: the connection stays */
    c = ask(&addr, "GET / HTTP/1.0\r\nConnection: x-foo\r\nConnection: keep-alive\r\n\r\n", &rsp);
    CHECK_EQ(rsp.status, 200);
    CHECK(strstr(rsp.head, "\r\nConnection: keep-alive\r\n") != NULL);
    CHECK(!client_closed(c, 0.1));
    client_free(c);

    /* the upgrade token on the second Connection line */
    c = ask(&ws_addr, WS_HEAD "Connection: keep-alive\r\nConnection: Upgrade\r\n\r\n", &rsp);
    CHECK_EQ(rsp.status, 101);
    client_free(c);

    /* websocket on the second Upgrade line */
    c = ask(&ws_addr, WS_HEAD "Upgrade: x-foo\r\nConnection: Upgrade\r\n\r\n", &rsp);
    CHECK_EQ(rsp.status, 101);
    client_free(c);

    /* the subprotocol on the second line of the offer */
    c = ask(&ws_addr, WS_HEAD "Connection: Upgrade\r\nSec-WebSocket-Protocol: other\r\n"
            "Sec-WebSocket-Protocol: chat.v1\r\n\r\n", &rsp);
    CHECK_EQ(rsp.status, 101);
    CHECK(strstr(rsp.head, "\r\nSec-WebSocket-Protocol: chat.v1\r\n") != NULL);
    client_free(c);

    /* none of the lines has it: still refused */
    c = ask(&ws_addr, WS_HEAD "Connection: Upgrade\r\nSec-WebSocket-Protocol: other\r\n"
            "Sec-WebSocket-Protocol: x-bar\r\n\r\n", &rsp);
    CHECK_EQ(rsp.status, 400);
    client_free(c);

    ut_run_for(0.05);
    nw_ws_svr_release(ws);
    nw_http_svr_release(svr);
    nw_loop_release();
    return 0;
}
