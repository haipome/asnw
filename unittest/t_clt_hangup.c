/*
 * nw_clt and a server that takes the connection and hangs up: a balancer
 * without anything behind it, a server that refuses the client in on_open,
 * two ends that don't speak the same protocol.
 *
 * Regression (fixed): a client went on to the next server at once whenever
 * a connection ended, so with such servers only it connected over and over
 * without a pause, 57000 times a second on one machine. A connection that
 * ends right after the connect counts as a server that failed now: the
 * others have their turn at once, and when all of them did that the client
 * waits reconnect_timeout.
 */
# include <netdb.h>
# include <sys/socket.h>
# include "common.h"

# define SERVERS 3

/* 127.0.0.1, .2 and .3 on one port */
static nw_svr *svrs[SERVERS];
static bool hangs_up[SERVERS];
static int opened[SERVERS];
static int port;
static int lookups;
static int connects, fails, closes, errors;

/* a name that is all three servers */
int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res)
{
    __atomic_fetch_add(&lookups, 1, __ATOMIC_SEQ_CST);
    struct addrinfo *head = NULL, **link = &head;
    for (int i = 1; i <= SERVERS; ++i) {
        struct addrinfo *ai = calloc(1, sizeof(struct addrinfo) + sizeof(struct sockaddr_in));
        struct sockaddr_in *in = (struct sockaddr_in *)(ai + 1);
        in->sin_family = ai->ai_family = AF_INET;
        in->sin_addr.s_addr = htonl(0x7f000000u + i);
        in->sin_port = htons(atoi(service));
        ai->ai_socktype = SOCK_STREAM;
        ai->ai_addrlen = sizeof(*in);
        ai->ai_addr = (struct sockaddr *)in;
        *link = ai;
        link = &ai->ai_next;
    }
    *res = head;
    return 0;
}

void freeaddrinfo(struct addrinfo *res)
{
    while (res) {
        struct addrinfo *next = res->ai_next;
        free(res);
        res = next;
    }
}

static void svr_on_open(nw_ses *ses)
{
    nw_svr *svr = ses->svr;
    int i = (int)(intptr_t)svr->privdata;
    opened[i]++;
    if (hangs_up[i])
        nw_svr_close(svr, ses);
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

static void on_connect(nw_ses *ses, bool result)
{
    if (result)
        connects++;
    else
        fails++;
}

static void on_close(nw_ses *ses)
{
    closes++;
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    errors++;
}

/* a client of the first count servers, or of the name if count is 0 */
static nw_clt *start(int count, double reconnect)
{
    char cfgs[SERVERS][64];
    const char *list[SERVERS];
    for (int i = 0; i < count; ++i) {
        snprintf(cfgs[i], sizeof(cfgs[i]), "tcp@127.0.0.%d:%d", i + 1, port);
        list[i] = cfgs[i];
    }
    if (count == 0) {
        snprintf(cfgs[0], sizeof(cfgs[0]), "tcp@all.test:%d", port);
        list[0] = cfgs[0];
        count = 1;
    }
    nw_clt_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = ut_line_decode;
    type.on_recv_pkg = on_recv_pkg;
    type.on_connect = on_connect;
    type.on_close = on_close;
    type.on_error_msg = on_error_msg;
    connects = fails = closes = errors = 0;
    memset(opened, 0, sizeof(opened));
    nw_clt *clt = ut_clt_list(list, count, &type, 1024, reconnect, NULL);
    CHECK_EQ(nw_clt_start(clt), 0);
    return clt;
}

static void set(bool a, bool b, bool c)
{
    hangs_up[0] = a;
    hangs_up[1] = b;
    hangs_up[2] = c;
}

int main(void)
{
    nw_svr_type st;
    memset(&st, 0, sizeof(st));
    st.decode_pkg = ut_line_decode;
    st.on_recv_pkg = on_recv_pkg;
    st.on_open = svr_on_open;
    for (int i = 0; i < SERVERS; ++i) {
        char cfg[64];
        snprintf(cfg, sizeof(cfg), "tcp@127.0.0.%d:%d", i + 1, port);
        svrs[i] = ut_svr(cfg, &st, 1024, (void *)(intptr_t)i);
        if (i == 0)
            port = ut_svr_port(svrs[0], 0);
    }

    /* one server: once every reconnect_timeout. the application is told
     * of each connection, and of no attempt that failed */
    set(true, false, false);
    nw_clt *clt = start(1, 0.2);
    ut_run_for(0.9);
    fprintf(stderr, "one server that hangs up, 0.9 s: connected %d times\n", connects);
    CHECK(connects >= 3 && connects <= 5);
    CHECK_EQ(closes, connects);
    CHECK_EQ(fails, 0);
    /* it behaves again: found by the next attempt, and kept */
    set(false, false, false);
    ut_run_for(0.3);
    CHECK(nw_clt_connected(clt));
    /* a connection that lasted is replaced at once */
    int before = connects;
    ut_clt_lasted(clt);
    nw_svr_iterator iter;
    nw_svr_iter_init(&iter, svrs[0]);
    nw_svr_close(svrs[0], nw_svr_next(&iter));
    ut_run_for(0.1);
    CHECK_EQ(connects, before + 1);
    CHECK(nw_clt_connected(clt));
    nw_clt_release(clt);

    /* three of them: all three at once, then the wait */
    set(true, true, true);
    clt = start(3, 0.4);
    ut_run_for(0.2);
    CHECK_EQ(connects, 3);
    for (int i = 0; i < SERVERS; ++i)
        CHECK_EQ(opened[i], 1);
    ut_run_for(0.4);
    CHECK_EQ(connects, 6);
    for (int i = 0; i < SERVERS; ++i)
        CHECK_EQ(opened[i], 2);
    nw_clt_release(clt);

    /* two that hang up and one that does not: there without a wait,
     * whatever the order */
    set(true, true, false);
    for (int n = 0; n < 10; ++n) {
        clt = start(3, 30.0);
        ut_run_for(0.05);
        CHECK(nw_clt_connected(clt));
        CHECK_EQ(opened[2], 1);
        CHECK(opened[0] <= 1 && opened[1] <= 1);
        nw_clt_release(clt);
    }

    /* the same with the addresses of one name: the others are tried at
     * once, without another lookup */
    for (int n = 0; n < 10; ++n) {
        lookups = 0;
        clt = start(0, 30.0);
        ut_run_for(0.05);
        CHECK(nw_clt_connected(clt));
        CHECK_EQ(opened[2], 1);
        CHECK(opened[0] <= 1 && opened[1] <= 1);
        CHECK_EQ(__atomic_load_n(&lookups, __ATOMIC_SEQ_CST), 1);
        nw_clt_release(clt);
    }
    CHECK_EQ(errors, 0);

    ut_run_for(0.05);
    for (int i = 0; i < SERVERS; ++i)
        nw_svr_release(svrs[i]);
    nw_loop_release();
    return 0;
}
