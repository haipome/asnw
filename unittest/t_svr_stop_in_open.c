/*
 * nw_svr_stop called from on_open, with more connections waiting in the
 * backlog: they stay there, not opened.
 *
 * Regression (fixed): the accept loop went on until the backlog was empty,
 * so a stopped server still opened every connection that was waiting.
 */
# include <sys/socket.h>
# include <netinet/in.h>
# include "common.h"

static nw_svr *svr;
static int open_count;
static bool stop_in_open;

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

static void on_open(nw_ses *ses)
{
    open_count++;
    if (stop_in_open) {
        stop_in_open = false;
        CHECK_EQ(nw_svr_stop(svr), 0);
    }
}

static int dial(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_port = htons(port);
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK_EQ(connect(fd, (struct sockaddr *)&in, sizeof(in)), 0);
    return fd;
}

int main(void)
{
    nw_svr_type st;
    memset(&st, 0, sizeof(st));
    st.decode_pkg = ut_line_decode;
    st.on_recv_pkg = on_recv_pkg;
    st.on_open = on_open;
    svr = ut_svr("tcp@127.0.0.1:0", &st, 1024, NULL);
    int port = ut_svr_port(svr, 0);

    /* three in the backlog before the loop gets to them */
    int fds[3];
    for (int i = 0; i < 3; ++i)
        fds[i] = dial(port);
    stop_in_open = true;
    ut_run_for(0.2);
    CHECK_EQ(open_count, 1);
    CHECK_EQ(svr->ses_count, 1);

    for (int i = 0; i < 3; ++i)
        close(fds[i]);
    nw_svr_release(svr);
    nw_loop_release();
    return 0;
}
