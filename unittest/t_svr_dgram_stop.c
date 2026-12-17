/*
 * nw_svr_stop from on_recv_pkg of a udp server, with more datagrams
 * waiting in the kernel: the one being handled is the last delivered, the
 * others stay there, as connections stay in the backlog when the server is
 * stopped from on_open.
 *
 * Regression (fixed): the read loop went on to EAGAIN, and every datagram
 * still in the kernel was delivered after the stop.
 */
# include <netinet/in.h>
# include "common.h"

# define SENT 5

static nw_svr *svr;
static int delivered;

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    delivered++;
    if (delivered == 1)
        CHECK_EQ(nw_svr_stop(svr), 0);
}

static int whole_datagram(nw_ses *ses, void *data, size_t max)
{
    return max;
}

int main(void)
{
    nw_svr_type st;
    memset(&st, 0, sizeof(st));
    st.decode_pkg = whole_datagram;
    st.on_recv_pkg = on_recv_pkg;
    svr = ut_svr("udp@127.0.0.1:0", &st, 1024, NULL);

    nw_addr addr;
    CHECK_EQ(nw_sock_local_addr(svr->binds[0].sockfd, &addr), 0);
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(sock >= 0);
    /* all of them in the kernel before the loop looks */
    for (int i = 0; i < SENT; ++i)
        CHECK_EQ(sendto(sock, "x", 1, 0, NW_SOCKADDR(&addr), addr.addrlen), 1);

    ut_run_for(0.2);
    CHECK_EQ(delivered, 1);
    ut_run_for(0.2);
    CHECK_EQ(delivered, 1);

    close(sock);
    nw_svr_release(svr);
    nw_loop_release();
    return 0;
}
