/*
 * several messages in one datagram or seqpacket packet (statsd sends
 * several lines in one): each is passed on. what is left at the end of a
 * packet, not a full message, is dropped and said so: on a udp server the
 * server goes on, a seqpacket connection is closed as for broken data.
 *
 * Regression (fixed): only the first message of a packet was passed on
 * and the rest dropped, and a packet that was not a full message went
 * without a word.
 */
# include <sys/socket.h>
# include "common.h"

static char got[16][16];
static int recv_count, error_count, close_count;
static char last_error[256];

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    CHECK(recv_count < 16 && size < sizeof(got[0]));
    memcpy(got[recv_count], data, size);
    got[recv_count][size] = '\0';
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

static int dial(const char *cfg)
{
    nw_addr addr;
    int sock_type;
    CHECK(nw_sock_addr_parse(cfg, &addr, &sock_type) == 0);
    int fd = socket(addr.family, sock_type | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0);
    CHECK_EQ(connect(fd, NW_SOCKADDR(&addr), addr.addrlen), 0);
    return fd;
}

static void check(const char *cfg, bool udp)
{
    nw_svr_type st;
    memset(&st, 0, sizeof(st));
    st.decode_pkg = ut_line_decode;
    st.on_recv_pkg = on_recv_pkg;
    st.on_error_msg = on_error_msg;
    st.on_close = on_close;
    nw_svr *svr = ut_svr(cfg, &st, 1024, NULL);
    char real[256];
    if (udp)
        snprintf(real, sizeof(real), "udp@127.0.0.1:%d", ut_svr_port(svr, 0));
    else
        snprintf(real, sizeof(real), "%s", cfg);

    recv_count = error_count = close_count = 0;
    int fd = dial(real);
    CHECK_EQ(send(fd, "a\nbb\nccc\n", 9, 0), 9);
    ut_run_for(0.1);
    CHECK_EQ(recv_count, 3);
    CHECK(strcmp(got[0], "a\n") == 0);
    CHECK(strcmp(got[1], "bb\n") == 0);
    CHECK(strcmp(got[2], "ccc\n") == 0);
    CHECK_EQ(error_count, 0);

    /* a full message, then a part of one */
    CHECK_EQ(send(fd, "dd\nee", 5, 0), 5);
    ut_run_for(0.1);
    CHECK_EQ(recv_count, 4);
    CHECK(strcmp(got[3], "dd\n") == 0);
    CHECK_EQ(error_count, 1);
    CHECK(strstr(last_error, "2 bytes at the end of a packet dropped") != NULL);
    if (udp) {
        /* the server goes on */
        CHECK_EQ(send(fd, "ff\n", 3, 0), 3);
        ut_run_for(0.1);
        CHECK_EQ(recv_count, 5);
        CHECK_EQ(close_count, 0);
    } else {
        CHECK_EQ(close_count, 1);
    }
    close(fd);
    nw_svr_release(svr);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    check("udp@127.0.0.1:0", true);
    char cfg[256];
    ut_unix_cfg(cfg, sizeof(cfg), "seqpacket", "messages.sock");
    check(cfg, false);
    nw_loop_release();
    return 0;
}
