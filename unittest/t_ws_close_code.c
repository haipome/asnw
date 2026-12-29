/*
 * nw_ws_close_code: in on_close, the code of the close frame that came
 * first, whoever sent it; 1005 for one without a code, 1006 when the
 * connection ended without any. Without threads and with. Run under
 * ThreadSanitizer.
 */
# include <sys/socket.h>
# include "common.h"
# include "nw_ws_svr.h"

# define BIG_SIZE 65536

static nw_addr addr;

# include "ws_client.h"

# define GET(var) __atomic_load_n(&(var), __ATOMIC_SEQ_CST)
# define SET(var, value) __atomic_store_n(&(var), value, __ATOMIC_SEQ_CST)

static nw_ws_svr *svr;
static uint64_t last_id;
static int last_code, before, closes;
static char big[BIG_SIZE];

static void on_open(nw_ses *ses)
{
    SET(before, nw_ws_close_code(ses));
    SET(last_id, ses->id);
}

static void on_close(nw_ses *ses)
{
    SET(last_code, nw_ws_close_code(ses));
    __atomic_fetch_add(&closes, 1, __ATOMIC_SEQ_CST);
}

static void on_message(nw_ses *ses, bool binary, void *data, size_t size)
{
    if (strcmp(data, "close") == 0) {
        nw_ws_close(ses, NW_WS_CLOSE_POLICY, "go");
        SET(before, nw_ws_close_code(ses));
        nw_ws_close(ses, NW_WS_CLOSE_NORMAL, NULL);     /* nothing any more */
    } else if (strcmp(data, "flood") == 0) {
        /* until it takes too little: the send that is over buf_limit fails */
        while (nw_ws_send_binary(ses, big, sizeof(big)) == 0)
            ;
    } else if (strcmp(data, "cut") == 0) {
        nw_svr_close(ses->svr, ses);
    }
}

static void server(uint32_t threads, double idle_timeout)
{
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_ws_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.thread_count = threads;
    cfg.max_message_size = 1024;
    cfg.buf_limit = 1024;
    cfg.idle_timeout = idle_timeout;
    nw_ws_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_message = on_message;
    type.on_open = on_open;
    type.on_close = on_close;
    svr = nw_ws_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_ws_svr_start(svr), 0);
    addr = bind.addr;
    addr.in.sin_port = htons(ut_svr_port(threads ? svr->hub->acceptor : svr->raw_svr, 0));
}

static struct client *join(void)
{
    SET(last_id, 0);
    SET(before, -1);
    SET(last_code, -1);
    struct client *c = ws_connect("/");
    for (int i = 0; i < 500 && GET(last_id) == 0; ++i)
        ut_run_for(0.005);
    CHECK(GET(last_id) != 0);
    CHECK_EQ(GET(before), 0);
    return c;
}

/* the client is done, and the server says why */
static void expect_code(struct client *c, int code)
{
    int had = GET(closes);
    if (c)
        client_free(c);
    for (int i = 0; i < 1000 && GET(last_code) == -1; ++i)
        ut_run_for(0.005);
    CHECK_EQ(GET(last_code), code);
    CHECK(GET(closes) - had <= 1);
}

static void send_close(struct client *c, int code)
{
    uint8_t data[5] = { code >> 8, code & 0xff, 'b', 'y', 'e' };
    ws_send(c, true, 8, data, code ? 5 : 0);
}

static void test_codes(uint32_t threads)
{
    server(threads, 60);

    /* the client goes first */
    struct client *c = join();
    send_close(c, 1000);
    expect_close(c, 1000);
    expect_code(c, NW_WS_CLOSE_NORMAL);
    c = join();
    send_close(c, 1001);
    expect_code(c, NW_WS_CLOSE_GOING_AWAY);
    c = join();
    send_close(c, 4321);            /* one of its own */
    expect_code(c, 4321);
    c = join();
    send_close(c, 0);
    expect_close(c, 1000);
    expect_code(c, NW_WS_CLOSE_NO_STATUS);

    /* it is gone without a word, or cut here without one */
    expect_code(join(), NW_WS_CLOSE_ABNORMAL);
    c = join();
    ws_send_text(c, "cut");
    CHECK(client_closed(c, 3.0));
    expect_code(c, NW_WS_CLOSE_ABNORMAL);

    /* the program goes first. what the client says to it is an answer */
    c = join();
    ws_send_text(c, "close");
    send_close(c, 1000);
    expect_close(c, NW_WS_CLOSE_POLICY);
    CHECK_EQ(GET(before), NW_WS_CLOSE_POLICY);
    expect_code(c, NW_WS_CLOSE_POLICY);
    c = join();
    CHECK_EQ(nw_ws_close_id(svr, GET(last_id), 4000, "by id"), 0);
    expect_close(c, 4000);
    expect_code(c, 4000);

    /* the library does: a reserved bit, a close frame with a wrong code, a
     * message that is too big */
    c = join();
    client_send(c, "\xf1\x80\0\0\0\0", 6);
    expect_close(c, NW_WS_CLOSE_PROTOCOL_ERROR);
    expect_code(c, NW_WS_CLOSE_PROTOCOL_ERROR);
    c = join();
    send_close(c, 1006);
    expect_close(c, NW_WS_CLOSE_PROTOCOL_ERROR);
    expect_code(c, NW_WS_CLOSE_PROTOCOL_ERROR);
    c = join();
    ws_send(c, true, 2, big, 2000);
    expect_close(c, NW_WS_CLOSE_TOO_BIG);
    expect_code(c, NW_WS_CLOSE_TOO_BIG);

    /* a client that does not read */
    c = join();
    ws_send_text(c, "flood");
    expect_code(NULL, NW_WS_CLOSE_ABNORMAL);
    client_free(c);

    /* the end */
    c = join();
    CHECK_EQ(nw_ws_svr_shutdown(svr), 0);
    expect_close(c, NW_WS_CLOSE_GOING_AWAY);
    expect_code(c, NW_WS_CLOSE_GOING_AWAY);
    nw_ws_svr_release(svr);

    /* released without one */
    server(threads, 60);
    c = join();
    nw_ws_svr_release(svr);
    expect_code(c, NW_WS_CLOSE_ABNORMAL);
}

static void test_idle(void)
{
    server(0, 0.5);
    struct client *c = join();
    expect_close(c, NW_WS_CLOSE_GOING_AWAY);
    expect_code(c, NW_WS_CLOSE_GOING_AWAY);
    nw_ws_svr_release(svr);
}

int main(void)
{
    test_codes(0);
    test_codes(3);
    test_idle();
    nw_loop_release();
    return 0;
}
