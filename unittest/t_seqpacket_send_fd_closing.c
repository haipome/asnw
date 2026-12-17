/*
 * nw_ses_send_fd on a connection that is shutting down: after
 * nw_svr_shutdown with packets still queued (the socket is shut for
 * writing only once they are out), and in on_close, it returns -1 and
 * sends nothing, as nw_ses_send does. the peer gets the packets, the end
 * of the connection, and no file descriptor.
 *
 * Regression (fixed): it looked at the socket only, still open then, and
 * sent the descriptor: a caller that closed its own after the 0 lost it.
 */
# define _GNU_SOURCE     /* pipe2 */
# include "common.h"

static int pipe_fds[2];
/* the peer, a raw socket */
static int sock = -1;
static int opens, closes;
static int shutdown_ret = 99, on_close_ret = 99;

static void on_open(nw_ses *ses)
{
    opens++;
    if (opens == 1) {
        /* the first connection: packets wait in the queue, so the socket
         * stays open for writing after the shutdown, until they are out.
         * the peer reads some, there is room again, and a fd is tried */
        int count = 0;
        while (nw_ses_pending(ses) == 0) {
            CHECK_EQ(nw_ses_send(ses, "x\n", 2), 0);
            CHECK(++count < 100000);
        }
        nw_svr_shutdown(ses->svr, ses);
        char data[64];
        for (int i = 0; i < 16; ++i)
            CHECK(recv(sock, data, sizeof(data), 0) > 0);
        shutdown_ret = nw_ses_send_fd(ses, pipe_fds[1]);
    }
}

static void on_close(nw_ses *ses)
{
    closes++;
    /* the second connection, closed by its peer */
    if (opens == 2)
        on_close_ret = nw_ses_send_fd(ses, pipe_fds[1]);
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

/* read the peer's side to its end: return the number of descriptors that
 * came, closing them */
static int fds_until_end(int sock)
{
    int count = 0;
    for (int waits = 0; waits < 300; ) {
        char data[64];
        union {
            char buf[CMSG_SPACE(sizeof(int))];
            struct cmsghdr align;
        } u;
        struct iovec io = { data, sizeof(data) };
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &io;
        msg.msg_iovlen = 1;
        msg.msg_control = u.buf;
        msg.msg_controllen = sizeof(u.buf);
        ssize_t n = recvmsg(sock, &msg, MSG_DONTWAIT);
        if (n < 0) {
            CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
            ut_run_for(0.01);
            waits++;
            continue;
        }
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        if (cmsg && cmsg->cmsg_type == SCM_RIGHTS) {
            int fd;
            memcpy(&fd, CMSG_DATA(cmsg), sizeof(fd));
            close(fd);
            count++;
            continue;
        }
        if (n == 0)
            return count;
    }
    CHECK(!"the connection did not end");
    return -1;
}

int main(void)
{
    CHECK_EQ(pipe2(pipe_fds, O_CLOEXEC), 0);
    char cfg[256];
    ut_unix_cfg(cfg, sizeof(cfg), "seqpacket", "send_fd_closing.sock");
    nw_svr_type st;
    memset(&st, 0, sizeof(st));
    st.decode_pkg = ut_line_decode;
    st.on_recv_pkg = on_recv_pkg;
    st.on_open = on_open;
    st.on_close = on_close;
    nw_svr *svr = ut_svr(cfg, &st, 1024, NULL);

    nw_addr addr;
    int sock_type;
    CHECK_EQ(nw_sock_addr_parse(cfg, &addr, &sock_type), 0);

    /* after nw_svr_shutdown */
    sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    CHECK(sock >= 0);
    CHECK_EQ(connect(sock, NW_SOCKADDR(&addr), addr.addrlen), 0);
    for (int i = 0; i < 100 && opens < 1; ++i)
        ut_run_for(0.01);
    CHECK_EQ(opens, 1);
    CHECK_EQ(shutdown_ret, -1);
    CHECK_EQ(fds_until_end(sock), 0);
    close(sock);
    for (int i = 0; i < 100 && closes < 1; ++i)
        ut_run_for(0.01);
    CHECK_EQ(closes, 1);

    /* in on_close */
    sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    CHECK(sock >= 0);
    CHECK_EQ(connect(sock, NW_SOCKADDR(&addr), addr.addrlen), 0);
    for (int i = 0; i < 100 && opens < 2; ++i)
        ut_run_for(0.01);
    CHECK_EQ(opens, 2);
    shutdown(sock, SHUT_WR);
    for (int i = 0; i < 100 && closes < 2; ++i)
        ut_run_for(0.01);
    CHECK_EQ(closes, 2);
    CHECK_EQ(on_close_ret, -1);
    CHECK_EQ(fds_until_end(sock), 0);
    close(sock);

    close(pipe_fds[0]);
    close(pipe_fds[1]);
    nw_svr_release(svr);
    nw_loop_release();
    return 0;
}
