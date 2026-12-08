/*
 * decode_pkg that says a message is longer than the data it was given (a
 * length prefix believed before the bytes were there): a decode error, on
 * a stream, a datagram and a seqpacket server alike.
 *
 * Regression (fixed): the size was taken as it was, on_recv_pkg read past
 * the end of the data, and on a stream the read position went past the
 * write position of the buffer.
 */
# include <sys/socket.h>
# include "common.h"

static int recv_count, error_count, close_count;
static char last_error[256];

/* claims four bytes more than there are */
static int overrun_decode(nw_ses *ses, void *data, size_t max)
{
    return (int)max + 4;
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    recv_count++;
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    error_count++;
    snprintf(last_error, sizeof(last_error), "%s", msg);
}

static void on_close(nw_ses *ses)
{
    close_count++;
}

/* send "hello" to the server of cfg from a plain socket of its type */
static int send_hello(const char *cfg)
{
    nw_addr addr;
    int sock_type;
    CHECK(nw_sock_addr_parse(cfg, &addr, &sock_type) == 0);
    int fd = socket(addr.family, sock_type | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0);
    CHECK_EQ(connect(fd, NW_SOCKADDR(&addr), addr.addrlen), 0);
    CHECK_EQ(send(fd, "hello", 5, 0), 5);
    return fd;
}

static void check(const char *cfg, bool closes)
{
    nw_svr_type st;
    memset(&st, 0, sizeof(st));
    st.decode_pkg = overrun_decode;
    st.on_recv_pkg = on_recv_pkg;
    st.on_error_msg = on_error_msg;
    st.on_close = on_close;
    nw_svr *svr = ut_svr(cfg, &st, 1024, NULL);
    char real[256];
    if (strncmp(cfg, "tcp", 3) == 0 || strncmp(cfg, "udp", 3) == 0)
        snprintf(real, sizeof(real), "%.3s@127.0.0.1:%d", cfg, ut_svr_port(svr, 0));
    else
        snprintf(real, sizeof(real), "%s", cfg);

    recv_count = error_count = close_count = 0;
    int fd = send_hello(real);
    ut_run_for(0.2);
    CHECK_EQ(recv_count, 0);
    CHECK_EQ(error_count, 1);
    CHECK(strstr(last_error, "9 bytes of 5") != NULL);
    CHECK_EQ(close_count, closes ? 1 : 0);
    close(fd);
    nw_svr_release(svr);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    check("tcp@127.0.0.1:0", true);
    /* a datagram is dropped, the server goes on */
    check("udp@127.0.0.1:0", false);
    char cfg[256];
    ut_unix_cfg(cfg, sizeof(cfg), "seqpacket", "overrun.sock");
    check(cfg, true);
    nw_loop_release();
    return 0;
}
