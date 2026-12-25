/*
 * A peer that sends faster than its messages are dealt with: a tcp and a
 * seqpacket connection, and a udp socket. Here one more message is sent for
 * each that is handled, so there is always something left to read. Another
 * connection of the same loop has its turn all the same, soon, and nothing
 * is lost or out of order.
 *
 * Regression (fixed): a session was read until its socket was empty, so that
 * it kept the loop for itself for as long as this went on. Others were not
 * answered, their timers not called, and healthy ones timed out.
 */
# include "common.h"

# define MSG_SIZE   100
/* by then the other one was forgotten: the sender stops, so that the test
 * ends */
# define ENOUGH     20000
# define PRELOAD    100

static nw_svr *svr;
static int busy_fd, quiet_fd;
/* messages sent by the busy one, and handled */
static int sent, handled;
/* handled when the quiet one said its word, and when it was heard */
static int said_at, heard_at;

static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    return max < MSG_SIZE ? 0 : MSG_SIZE;
}

static void busy_send(void)
{
    char msg[MSG_SIZE] = "busy";
    memcpy(msg + 8, &sent, sizeof(sent));
    CHECK_EQ(send(busy_fd, msg, MSG_SIZE, MSG_NOSIGNAL), MSG_SIZE);
    sent++;
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    char *msg = data;
    if (strcmp(msg, "quiet") == 0) {
        CHECK_EQ(heard_at, 0);
        heard_at = handled;
        return;
    }
    int number;
    memcpy(&number, msg + 8, sizeof(number));
    CHECK_EQ(number, handled);
    handled++;
    if (handled == 50) {
        char word[MSG_SIZE] = "quiet";
        CHECK_EQ(send(quiet_fd, word, MSG_SIZE, MSG_NOSIGNAL), MSG_SIZE);
        said_at = handled;
    }
    if (heard_at == 0 && handled < ENOUGH)
        busy_send();
}

static int connect_to(nw_addr *addr, int type)
{
    int fd = socket(addr->family, type, 0);
    CHECK(fd >= 0);
    CHECK_EQ(connect(fd, NW_SOCKADDR(addr), addr->addrlen), 0);
    return fd;
}

/* the busy one on bind i, the quiet one on the tcp bind */
static void check(int i, const char *what)
{
    nw_addr tcp, addr;
    CHECK_EQ(nw_sock_local_addr(svr->binds[0].sockfd, &tcp), 0);
    CHECK_EQ(nw_sock_local_addr(svr->binds[i].sockfd, &addr), 0);
    quiet_fd = connect_to(&tcp, SOCK_STREAM);
    busy_fd = connect_to(&addr, svr->binds[i].sock_type);
    ut_run_for(0.05);
    sent = handled = said_at = heard_at = 0;
    for (int n = 0; n < PRELOAD; ++n)
        busy_send();
    for (int n = 0; n < 200 && (heard_at == 0 || handled < sent); ++n)
        ut_run_for(0.01);
    fprintf(stderr, "%s: the other one was heard after %d more messages, %d of %d handled\n",
            what, heard_at - said_at, handled, sent);
    CHECK(heard_at > 0);
    CHECK(heard_at - said_at < 200);
    CHECK_EQ(handled, sent);
    close(busy_fd);
    close(quiet_fd);
    ut_run_for(0.05);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    nw_svr_bind binds[3];
    memset(binds, 0, sizeof(binds));
    char packet[256];
    ut_unix_cfg(packet, sizeof(packet), "seqpacket", "fair.sock");
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &binds[0].addr, &binds[0].sock_type), 0);
    CHECK_EQ(nw_sock_addr_parse("udp@127.0.0.1:0", &binds[1].addr, &binds[1].sock_type), 0);
    CHECK_EQ(nw_sock_addr_parse(packet, &binds[2].addr, &binds[2].sock_type), 0);
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 3;
    cfg.binds = binds;
    cfg.max_pkg_size = 10 * MSG_SIZE;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = decode_pkg;
    type.on_recv_pkg = on_recv_pkg;
    svr = nw_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_svr_start(svr), 0);

    check(0, "tcp");
    check(1, "udp");
    check(2, "seqpacket");

    nw_svr_release(svr);
    nw_loop_release();
    return 0;
}
