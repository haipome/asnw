/*
 * a client of a unix stream or seqpacket server, whose connect is done on
 * the spot: on_connect comes from the loop, never from inside
 * nw_clt_start. and a client started again from on_close, then stopped
 * from on_connect of the new connection: that connection ends with an
 * on_close too.
 *
 * Regression (fixed): on_connect(true) was called from inside
 * nw_clt_start. started from on_close, the new connection was told while
 * on_close still ran, and nw_clt_stop from its on_connect took it for a
 * stop from that on_close: the new connection never got its on_close.
 */
# include "common.h"

static nw_clt *clt;
static int connects, closes;
static bool in_start;
static bool connect_in_start;
/* the server closes the next connection it gets */
static bool svr_close_next;
/* part 2: start again from the first on_close, stop from the second
 * on_connect */
static bool restart;

static void on_connect(nw_ses *ses, bool result)
{
    CHECK(result);
    connects++;
    if (in_start)
        connect_in_start = true;
    if (restart && connects == 2)
        CHECK_EQ(nw_clt_stop(clt), 0);
}

static void on_close(nw_ses *ses)
{
    closes++;
    if (restart && closes == 1) {
        in_start = true;
        CHECK_EQ(nw_clt_start(clt), 0);
        in_start = false;
    }
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

static void svr_on_open(nw_ses *ses)
{
    if (svr_close_next) {
        svr_close_next = false;
        nw_svr_close(ses->svr, ses);
    }
}

static void run(const char *proto)
{
    char cfg[256];
    ut_unix_cfg(cfg, sizeof(cfg), proto, "connect.sock");
    nw_svr_type st;
    memset(&st, 0, sizeof(st));
    st.decode_pkg = ut_line_decode;
    st.on_recv_pkg = on_recv_pkg;
    st.on_open = svr_on_open;
    nw_svr *svr = ut_svr(cfg, &st, 1024, NULL);

    nw_clt_type ct;
    memset(&ct, 0, sizeof(ct));
    ct.decode_pkg = ut_line_decode;
    ct.on_recv_pkg = on_recv_pkg;
    ct.on_connect = on_connect;
    ct.on_close = on_close;
    clt = ut_clt(cfg, &ct, 1024, 1.0, NULL);

    /* the connect is done on the spot, and told by the loop */
    connects = closes = 0;
    connect_in_start = false;
    in_start = true;
    CHECK_EQ(nw_clt_start(clt), 0);
    in_start = false;
    CHECK(!connect_in_start);
    CHECK_EQ(connects, 0);
    CHECK(!nw_clt_connected(clt));
    for (int i = 0; i < 100 && connects == 0; ++i)
        ut_run_for(0.01);
    CHECK_EQ(connects, 1);
    CHECK(nw_clt_connected(clt));
    CHECK_EQ(nw_clt_stop(clt), 0);
    CHECK_EQ(closes, 1);

    /* started again from on_close, stopped from the new on_connect: two
     * connections, two on_close */
    connects = closes = 0;
    connect_in_start = false;
    restart = true;
    svr_close_next = true;
    CHECK_EQ(nw_clt_start(clt), 0);
    for (int i = 0; i < 100 && closes < 2; ++i)
        ut_run_for(0.01);
    ut_run_for(0.05);
    CHECK(!connect_in_start);
    CHECK_EQ(connects, 2);
    CHECK_EQ(closes, 2);
    CHECK(!nw_clt_connected(clt));
    restart = false;

    nw_clt_release(clt);
    nw_svr_release(svr);
}

int main(void)
{
    run("stream");
    run("seqpacket");
    nw_loop_release();
    return 0;
}
