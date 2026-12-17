/*
 * a tcp client that sends while its connect is on its way (the server's
 * backlog is full: the SYN waits). the send returns -1 and changes
 * nothing: on_connect(true) comes when the server takes the connection,
 * a send from there goes out, and the connection stays.
 *
 * Regression (fixed): the send returned 0 and queued the data, and the
 * watcher that waited for the answer of connect became one that writes.
 * on_connect was never called, and at reconnect_timeout the connection,
 * up and working, was given up as one that did not answer.
 */
# define _GNU_SOURCE     /* accept4 */
# include <netinet/in.h>
# include "common.h"

# define RECONNECT 2.0

static int lfd;
static int fillers[3];
static int accepted[8];
static int accepted_count;
static char received[64];
static size_t received_size;
static int connects, connect_fails, closes;
static nw_timer server_timer;
static nw_clt *clt;

static void on_connect(nw_ses *ses, bool result)
{
    if (!result) {
        connect_fails++;
        return;
    }
    connects++;
    CHECK(nw_clt_connected(clt));
    CHECK_EQ(nw_ses_send(ses, "hi\n", 3), 0);
}

static void on_close(nw_ses *ses)
{
    closes++;
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

/* the server: takes the connections it has room for, reads what comes */
static void on_server_timer(nw_timer *timer, void *privdata)
{
    for (;;) {
        int fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK);
        if (fd < 0)
            break;
        CHECK(accepted_count < 8);
        accepted[accepted_count++] = fd;
    }
    for (int i = 0; i < accepted_count; ++i) {
        ssize_t n = recv(accepted[i], received + received_size, sizeof(received) - received_size - 1, 0);
        if (n > 0)
            received_size += n;
    }
}

int main(void)
{
    nw_addr addr;
    int sock_type;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &addr, &sock_type), 0);
    lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(lfd >= 0);
    CHECK_EQ(bind(lfd, NW_SOCKADDR(&addr), addr.addrlen), 0);
    CHECK_EQ(listen(lfd, 0), 0);
    CHECK_EQ(nw_sock_local_addr(lfd, &addr), 0);
    /* fill the backlog: the SYN of the client is then dropped, and sent
     * again a second later */
    for (int i = 0; i < 3; ++i) {
        fillers[i] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        CHECK(fillers[i] >= 0);
        connect(fillers[i], NW_SOCKADDR(&addr), addr.addrlen);
    }
    usleep(100 * 1000);

    char cfg_str[64];
    snprintf(cfg_str, sizeof(cfg_str), "tcp@127.0.0.1:%u", ntohs(addr.in.sin_port));
    nw_clt_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = ut_line_decode;
    type.on_recv_pkg = on_recv_pkg;
    type.on_connect = on_connect;
    type.on_close = on_close;
    clt = ut_clt(cfg_str, &type, 1024, RECONNECT, NULL);
    CHECK_EQ(nw_clt_start(clt), 0);

    /* connecting: refused, nothing queued, nothing else happens */
    ut_run_for(0.05);
    CHECK(!nw_clt_connected(clt));
    CHECK_EQ(nw_ses_send(&clt->ses, "early\n", 6), -1);
    CHECK_EQ(nw_ses_pending(&clt->ses), 0);
    CHECK_EQ(connects, 0);

    /* the server makes room: the SYN sent again gets through */
    nw_timer_set(&server_timer, 0.05, true, on_server_timer, NULL);
    nw_timer_start(&server_timer);
    for (int i = 0; i < 400 && connects == 0; ++i)
        ut_run_for(0.01);
    CHECK_EQ(connects, 1);
    CHECK_EQ(connect_fails, 0);
    CHECK(nw_clt_connected(clt));

    /* past reconnect_timeout: the connection is still there */
    ut_run_for(RECONNECT + 0.5);
    CHECK_EQ(connects, 1);
    CHECK_EQ(closes, 0);
    CHECK(nw_clt_connected(clt));
    received[received_size] = 0;
    CHECK(strcmp(received, "hi\n") == 0);

    nw_timer_stop(&server_timer);
    nw_clt_release(clt);
    for (int i = 0; i < accepted_count; ++i)
        close(accepted[i]);
    for (int i = 0; i < 3; ++i)
        close(fillers[i]);
    close(lfd);
    nw_loop_release();
    return 0;
}
