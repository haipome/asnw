/*
 * nw_ws_svr_shutdown, without threads and with: every client gets what was
 * sent to it before, then a close frame with 1001; one that has not finished
 * the handshake is closed; nothing new is taken; and a client that does not
 * hang up is closed after NW_WS_SHUTDOWN_TIMEOUT. Run under ThreadSanitizer.
 */
# include <sys/socket.h>
# include "common.h"
# include "nw_ws_svr.h"

# define BIG_SIZE (4 * 1024 * 1024)

static nw_addr addr;

# include "ws_client.h"

# define ADD(var) __atomic_fetch_add(&(var), 1, __ATOMIC_SEQ_CST)
# define GET(var) __atomic_load_n(&(var), __ATOMIC_SEQ_CST)

static nw_ws_svr *svr;
static int raw_opens, opens, closes, messages, frees;
static char *big;
/* the callback of the server that shuts it down itself */
static enum { NOWHERE, IN_UPGRADE, IN_OPEN, IN_MESSAGE } where;

static void *on_privdata_alloc(void *s)
{
    ADD(raw_opens);
    return malloc(16);
}

static void on_privdata_free(void *s, void *privdata)
{
    ADD(frees);
    free(privdata);
}

static int on_upgrade(nw_ses *ses, nw_http_request *req)
{
    if (where == IN_UPGRADE)
        CHECK_EQ(nw_ws_svr_shutdown(svr), 0);
    return 0;
}

static void on_open(nw_ses *ses)
{
    ADD(opens);
    if (where == IN_OPEN)
        CHECK_EQ(nw_ws_svr_shutdown(svr), 0);
}

static void on_close(nw_ses *ses)
{
    ADD(closes);
}

static void on_message(nw_ses *ses, bool binary, void *data, size_t size)
{
    ADD(messages);
    if (strcmp(data, "big") == 0)
        nw_ws_send_binary(ses, big, BIG_SIZE);
    if (where == IN_MESSAGE) {
        CHECK_EQ(nw_ws_send_text(ses, "before"), 0);
        CHECK_EQ(nw_ws_svr_shutdown(svr), 0);
        CHECK_EQ(nw_ws_send_text(ses, "after"), -1);
    }
}

static void server(uint32_t threads)
{
    raw_opens = opens = closes = messages = frees = 0;
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_ws_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.thread_count = threads;
    nw_ws_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_message = on_message;
    type.on_upgrade = on_upgrade;
    type.on_open = on_open;
    type.on_close = on_close;
    type.on_privdata_alloc = on_privdata_alloc;
    type.on_privdata_free = on_privdata_free;
    svr = nw_ws_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_ws_svr_start(svr), 0);
    addr = bind.addr;
    addr.in.sin_port = htons(ut_svr_port(threads ? svr->hub->acceptor : svr->raw_svr, 0));
}

static void wait_for(int *var, int value, double timeout)
{
    for (double waited = 0; GET(*var) != value && waited < timeout; waited += 0.005)
        ut_run_for(0.005);
    CHECK_EQ(GET(*var), value);
}

static void test_shutdown(uint32_t threads)
{
    server(threads);
    struct client *quick = ws_connect("/"), *stays = ws_connect("/"), *slow = ws_connect("/");
    struct client *silent = client_new(), *half = client_new();
    client_send(half, "GET / HTTP/1.1\r\nHost: test\r\nUpgr", 32);
    wait_for(&opens, 3, 3.0);
    ws_send_text(slow, "big");
    wait_for(&messages, 1, 3.0);
    ut_run_for(0.05);
    CHECK_EQ(nw_ws_broadcast_text(svr, "last"), 0);

    CHECK_EQ(nw_ws_svr_shutdown(svr), 0);
    double begin = nw_loop_monotonic();
    CHECK_EQ(nw_ws_svr_shutdown(svr), 0);       /* again: nothing more */

    /* a new one is refused, and does not wait for nobody */
    int late = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(late >= 0);
    CHECK(connect(late, NW_SOCKADDR(&addr), sizeof(addr.in)) < 0 && errno == ECONNREFUSED);
    close(late);

    /* without a handshake: just closed */
    CHECK(client_closed(silent, 0.5));
    CHECK(client_closed(half, 0.5));
    /* what was sent before, then the close frame, then the end */
    expect_text(quick, "last");
    expect_close(quick, NW_WS_CLOSE_GOING_AWAY);
    expect_text(stays, "last");
    ws_send_text(stays, "too late");            /* ignored */
    expect_close(stays, NW_WS_CLOSE_GOING_AWAY);
    /* one that reads late gets all of it too */
    static struct frame f;
    CHECK(ws_read(slow, &f, 0.5));
    CHECK_EQ(f.size, BIG_SIZE);
    CHECK(memcmp(f.data, big, BIG_SIZE) == 0);
    expect_text(slow, "last");
    expect_close(slow, NW_WS_CLOSE_GOING_AWAY);

    /* who hangs up is gone at once, who does not when the time is over */
    client_free(quick);
    client_free(slow);
    client_free(silent);
    client_free(half);
    wait_for(&closes, 2, 0.4);
    CHECK(nw_loop_monotonic() - begin < NW_WS_SHUTDOWN_TIMEOUT);
    wait_for(&closes, 3, 3.0);
    double took = nw_loop_monotonic() - begin;
    CHECK(took > NW_WS_SHUTDOWN_TIMEOUT - 0.05 && took < NW_WS_SHUTDOWN_TIMEOUT + 0.5);
    CHECK_EQ(GET(messages), 1);
    CHECK_EQ(GET(opens), 3);
    CHECK_EQ(GET(frees), 3);

    nw_ws_svr_release(svr);
    CHECK_EQ(closes, 3);
    client_free(stays);
}

/* released before the time is over, and a server without a connection */
static void test_release(uint32_t threads)
{
    server(threads);
    struct client *c = ws_connect("/");
    wait_for(&opens, 1, 3.0);
    CHECK_EQ(nw_ws_svr_shutdown(svr), 0);
    expect_close(c, NW_WS_CLOSE_GOING_AWAY);
    CHECK_EQ(GET(closes), 0);
    nw_ws_svr_release(svr);
    CHECK_EQ(closes, 1);
    client_free(c);

    server(threads);
    CHECK_EQ(nw_ws_svr_shutdown(svr), 0);
    nw_ws_svr_release(svr);
    /* and its timer with it */
    if (threads == 0)
        ut_run_for(NW_WS_SHUTDOWN_TIMEOUT + 0.1);
}

/* from a callback of the server itself */
static void test_callback(void)
{
    static char head[1024];
    for (where = IN_UPGRADE; where <= IN_MESSAGE; ++where) {
        server(0);
        struct client *c = client_new(), *other = client_new();
        if (where == IN_UPGRADE) {
            /* closed in the middle of its handshake */
            CHECK_EQ(client_handshake(c, "/", "", head, sizeof(head)), -1);
            CHECK(client_closed(c, 0.5));
        } else {
            CHECK_EQ(client_handshake(c, "/", "", head, sizeof(head)), 101);
            if (where == IN_MESSAGE) {
                ws_send_text(c, "now");
                expect_text(c, "before");
            }
            expect_close(c, NW_WS_CLOSE_GOING_AWAY);
        }
        CHECK(client_closed(other, 0.5));
        client_free(c);
        client_free(other);
        for (int i = 0; i < 200 && svr->raw_svr->ses_count > 0; ++i)
            ut_run_for(0.005);
        CHECK_EQ(svr->raw_svr->ses_count, 0);
        CHECK_EQ(opens, where == IN_UPGRADE ? 0 : 1);
        CHECK_EQ(closes, opens);
        CHECK_EQ(frees, raw_opens);
        nw_ws_svr_release(svr);
    }
    where = NOWHERE;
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
    test_callback();
    free(big);
    nw_loop_release();
    return 0;
}
