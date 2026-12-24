/*
 * nw_clt_start when no socket can be had (out of fds): a failed attempt
 * like any other, told from the loop and tried again, so the client
 * connects once fds are free again.
 *
 * Regression (fixed): nw_clt_start returned -1 and nothing was retried; a
 * rpc client that reconnected after a heartbeat timeout at such a moment
 * stayed disconnected for good, without a word.
 *
 * And nw_clt_start after a while of other work, before the loop runs: the
 * server has the whole of reconnect_timeout to answer. Regression (fixed):
 * the time of the loop had stood still meanwhile, so the connect was given
 * up at once, with "no answer in ..." about a server that was fine.
 */
# include <sys/resource.h>
# include "common.h"

static int connect_ok, connect_fail, close_count, error_count;
static char last_error[256];

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

static void on_connect(nw_ses *ses, bool result)
{
    if (result)
        connect_ok++;
    else
        connect_fail++;
}

static void on_close(nw_ses *ses)
{
    close_count++;
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    error_count++;
    snprintf(last_error, sizeof(last_error), "%s", msg);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    nw_svr_type st;
    memset(&st, 0, sizeof(st));
    st.decode_pkg = ut_line_decode;
    st.on_recv_pkg = on_recv_pkg;
    nw_svr *svr = ut_svr("tcp@127.0.0.1:0", &st, 1024, NULL);
    char cfg[64];
    snprintf(cfg, sizeof(cfg), "tcp@127.0.0.1:%d", ut_svr_port(svr, 0));

    nw_clt_type ct;
    memset(&ct, 0, sizeof(ct));
    ct.decode_pkg = ut_line_decode;
    ct.on_recv_pkg = on_recv_pkg;
    ct.on_connect = on_connect;
    ct.on_close = on_close;
    ct.on_error_msg = on_error_msg;
    nw_clt *clt = ut_clt(cfg, &ct, 1024, 0.2, NULL);

    /* no fd left: the socket of the client can't be created */
    struct rlimit old, low;
    CHECK_EQ(getrlimit(RLIMIT_NOFILE, &old), 0);
    low = old;
    low.rlim_cur = 0;
    CHECK_EQ(setrlimit(RLIMIT_NOFILE, &low), 0);
    CHECK_EQ(nw_clt_start(clt), 0);
    CHECK_EQ(error_count, 0);                   /* nothing from inside start */
    ut_run_for(0.05);
    CHECK_EQ(setrlimit(RLIMIT_NOFILE, &old), 0);
    CHECK_EQ(error_count, 1);
    CHECK(strstr(last_error, "Too many open files") != NULL);
    CHECK(strstr(last_error, cfg + 4) != NULL);         /* it says which server */
    CHECK_EQ(connect_fail, 1);                  /* its only server failed */
    CHECK_EQ(close_count, 1);
    CHECK(nw_timer_active(&clt->timer));        /* and it tries again */

    /* fds again: it connects after reconnect_timeout, on its own */
    ut_run_for(0.4);
    CHECK_EQ(connect_ok, 1);
    CHECK(nw_clt_connected(clt));

    nw_clt_release(clt);
    ut_run_for(0.05);

    /* 0.5 s of loading, with a timeout of 0.2 */
    connect_ok = connect_fail = close_count = error_count = 0;
    clt = ut_clt(cfg, &ct, 1024, 0.2, NULL);
    usleep(500 * 1000);
    CHECK_EQ(nw_clt_start(clt), 0);
    ut_run_for(0.1);
    CHECK_EQ(error_count, 0);
    CHECK_EQ(connect_fail, 0);
    CHECK_EQ(connect_ok, 1);
    nw_clt_release(clt);
    ut_run_for(0.05);
    nw_svr_release(svr);
    nw_loop_release();
    return 0;
}
