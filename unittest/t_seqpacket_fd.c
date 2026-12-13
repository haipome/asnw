/* passing a file descriptor over a unix seqpacket connection */
/* for pipe2 */
# define _GNU_SOURCE
# include "common.h"

static char got[64];
static int got_fd_count, closed_count;
/* from a raw peer: only count what comes */
static bool raw_peer;

static void svr_on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

static void svr_on_close(nw_ses *ses)
{
    closed_count++;
}

/* one packet from a raw seqpacket socket: payload bytes, and fds in one
 * SCM_RIGHTS message */
static void send_fds(int sock, const int *fds, int n, size_t payload)
{
    char data[1] = { 'x' };
    struct iovec io = { data, payload };
    union {
        char buf[CMSG_SPACE(sizeof(int) * 2)];
        struct cmsghdr align;
    } u;
    memset(&u, 0, sizeof(u));
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = u.buf;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * n);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * n);
    memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * n);
    CHECK_EQ(sendmsg(sock, &msg, 0), (ssize_t)payload);
}

static void svr_on_recv_fd(nw_ses *ses, int fd)
{
    got_fd_count++;
    if (raw_peer) {
        close(fd);
        return;
    }
    ssize_t n = read(fd, got, sizeof(got) - 1);
    CHECK(n > 0);
    got[n] = 0;
    close(fd);
    nw_loop_break();
}

static void clt_on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

static void clt_on_connect(nw_ses *ses, bool result)
{
    CHECK(result);
    char path[128];
    snprintf(path, sizeof(path), "%s/payload", ut_tmpdir());
    int fd = open(path, O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK_EQ(write(fd, "hello fd", 8), 8);
    CHECK_EQ(lseek(fd, 0, SEEK_SET), 0);
    CHECK_EQ(nw_ses_send_fd(ses, fd), 0);
    close(fd);
}

int main(void)
{
    char cfg[256];
    ut_unix_cfg(cfg, sizeof(cfg), "seqpacket", "fd.sock");

    nw_svr_type st;
    memset(&st, 0, sizeof(st));
    st.decode_pkg = ut_line_decode;
    st.on_recv_pkg = svr_on_recv_pkg;
    st.on_recv_fd = svr_on_recv_fd;
    st.on_close = svr_on_close;
    ut_svr(cfg, &st, 1024, NULL);

    nw_clt_type ct;
    memset(&ct, 0, sizeof(ct));
    ct.decode_pkg = ut_line_decode;
    ct.on_connect = clt_on_connect;
    ct.on_recv_pkg = clt_on_recv_pkg;
    nw_clt *clt = ut_clt(cfg, &ct, 1024, 1.0, NULL);
    CHECK_EQ(nw_clt_start(clt), 0);

    /* nw_ses_send_fd is seqpacket only */
    nw_ses fake;
    memset(&fake, 0, sizeof(fake));
    fake.sockfd = 0;
    fake.sock_type = SOCK_STREAM;
    CHECK_EQ(nw_ses_send_fd(&fake, 0), -1);

    ut_run_for(5.0);
    CHECK_EQ(got_fd_count, 1);
    CHECK(strcmp(got, "hello fd") == 0);

    /* a peer that puts two descriptors in one packet: the first is passed
     * on, the second closed (regression: it stayed open in the server).
     * then an empty packet with one: a descriptor, not the end of the
     * connection (regression: taken for the end, and the fd left open) */
    raw_peer = true;
    got_fd_count = closed_count = 0;
    nw_addr addr;
    int sock_type;
    CHECK(nw_sock_addr_parse(cfg, &addr, &sock_type) == 0);
    int sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    CHECK(sock >= 0);
    CHECK_EQ(connect(sock, NW_SOCKADDR(&addr), addr.addrlen), 0);
    int a[2], b[2], c[2];
    CHECK_EQ(pipe2(a, O_NONBLOCK), 0);
    CHECK_EQ(pipe2(b, O_NONBLOCK), 0);
    CHECK_EQ(pipe2(c, O_NONBLOCK), 0);
    char ch;

    int two[2] = { a[1], b[1] };
    send_fds(sock, two, 2, 1);
    close(a[1]);
    close(b[1]);
    ut_run_for(0.2);
    CHECK_EQ(got_fd_count, 1);
    CHECK_EQ(read(a[0], &ch, 1), 0);        /* no write end open any more */
    CHECK_EQ(read(b[0], &ch, 1), 0);

    send_fds(sock, &c[1], 1, 0);
    close(c[1]);
    ut_run_for(0.2);
    CHECK_EQ(got_fd_count, 2);
    CHECK_EQ(read(c[0], &ch, 1), 0);
    CHECK_EQ(closed_count, 0);              /* still connected */

    close(sock);
    ut_run_for(0.2);
    CHECK_EQ(closed_count, 1);
    close(a[0]);
    close(b[0]);
    close(c[0]);
    return 0;
}
