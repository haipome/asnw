/*
 * an empty packet on a seqpacket connection, which recvmsg returns as 0
 * bytes, as it does the end of the connection. it is passed over and the
 * connection goes on; the end is still the end, also when packets that
 * came before it are still to be read.
 *
 * Regression (fixed): every packet of 0 bytes was taken for the end. the
 * connection was closed, and what the peer sent after it was lost.
 */
# include "common.h"

/* what the server saw: o open, m a message, c close */
static char events[64];
static size_t event_count;

static void event(char what)
{
    CHECK(event_count < sizeof(events) - 1);
    events[event_count++] = what;
    events[event_count] = 0;
}

static void on_open(nw_ses *ses)
{
    event('o');
}

static void on_close(nw_ses *ses)
{
    event('c');
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    CHECK_EQ(size, 6);
    CHECK(memcmp(data, "hello\n", 6) == 0);
    event('m');
}

static int whole_packet(nw_ses *ses, void *data, size_t max)
{
    return max;
}

static nw_addr addr;

/* a peer that does, in this order: e an empty packet, h "hello\n", w
 * shutdown for writing, c close. it is gone afterwards, unless it stays
 * (then it is returned, still open). events are what the server saw */
static int peer(const char *steps, const char *expect, bool stays)
{
    event_count = 0;
    events[0] = 0;
    int sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    CHECK(sock >= 0);
    CHECK_EQ(connect(sock, NW_SOCKADDR(&addr), addr.addrlen), 0);
    /* all of it in the queue before the server reads */
    for (const char *s = steps; *s; ++s) {
        if (*s == 'e')
            CHECK_EQ(send(sock, "", 0, 0), 0);
        else if (*s == 'h')
            CHECK_EQ(send(sock, "hello\n", 6, 0), 6);
        else if (*s == 'w')
            CHECK_EQ(shutdown(sock, SHUT_WR), 0);
        else if (*s == 'c')
            CHECK_EQ(close(sock), 0);
    }
    for (int i = 0; i < 50 && strcmp(events, expect) != 0; ++i)
        ut_run_for(0.01);
    /* and nothing more comes */
    ut_run_for(0.05);
    if (strcmp(events, expect) != 0) {
        fprintf(stderr, "peer \"%s\": the server saw \"%s\", expected \"%s\"\n", steps, events, expect);
        exit(1);
    }
    if (stays)
        return sock;
    if (strchr(steps, 'c') == NULL)
        close(sock);
    return -1;
}

int main(void)
{
    char cfg[256];
    ut_unix_cfg(cfg, sizeof(cfg), "seqpacket", "empty.sock");
    int sock_type;
    CHECK_EQ(nw_sock_addr_parse(cfg, &addr, &sock_type), 0);
    nw_svr_type st;
    memset(&st, 0, sizeof(st));
    st.decode_pkg = whole_packet;
    st.on_recv_pkg = on_recv_pkg;
    st.on_open = on_open;
    st.on_close = on_close;
    nw_svr *svr = ut_svr(cfg, &st, 1024, NULL);

    /* empty packets, then data: the connection stays */
    int sock = peer("eh", "om", true);
    close(sock);
    ut_run_for(0.05);
    CHECK(strcmp(events, "omc") == 0);
    sock = peer("eeh", "om", true);
    close(sock);
    ut_run_for(0.05);
    CHECK(strcmp(events, "omc") == 0);
    sock = peer("e", "o", true);
    CHECK_EQ(send(sock, "hello\n", 6, 0), 6);
    ut_run_for(0.05);
    CHECK(strcmp(events, "om") == 0);
    close(sock);
    ut_run_for(0.05);

    /* the end, with data and an empty packet before it */
    peer("ehc", "omc", false);
    peer("ec", "oc", false);
    peer("c", "oc", false);
    peer("hw", "omc", false);

    nw_svr_release(svr);
    nw_loop_release();
    return 0;
}
