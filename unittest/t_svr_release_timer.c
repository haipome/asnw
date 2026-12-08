/*
 * nw_svr_release, whose on_close shuts down another connection that is
 * still open (a pair, a chat): that starts the timer of the server again.
 * It must not stay in the loop after the server is freed.
 *
 * Regression (fixed): the timer was stopped before the connections were
 * closed, so the one started from on_close stayed in the timer heap of
 * libev, and fired into freed memory (ASan: heap-use-after-free).
 */
# include <sys/socket.h>
# include <netinet/in.h>
# include "common.h"

static nw_svr *svr;
static uint64_t ids[2];
static int open_count, close_count;

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

static void on_open(nw_ses *ses)
{
    ids[open_count++] = ses->id;
}

/* the partner goes too, once what it has pending is sent */
static void on_close(nw_ses *ses)
{
    close_count++;
    uint64_t other = ses->id == ids[0] ? ids[1] : ids[0];
    nw_ses *partner = nw_svr_get(svr, other);
    if (partner)
        nw_svr_shutdown(svr, partner);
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
    st.on_close = on_close;
    svr = ut_svr("tcp@127.0.0.1:0", &st, 1024, NULL);
    int port = ut_svr_port(svr, 0);

    int a = dial(port);
    int b = dial(port);
    ut_run_for(0.1);
    CHECK_EQ(open_count, 2);

    nw_svr_release(svr);
    CHECK_EQ(close_count, 2);
    /* the loop goes on, as it does for the rest of a program: a timer of
     * the freed server would fire here */
    ut_run_for(3.5);

    close(a);
    close(b);
    nw_loop_release();
    return 0;
}
