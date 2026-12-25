/*
 * nw_clt with a server given by name: lookup before connecting, the
 * addresses of a name tried one after the other within its turn, a new
 * lookup after a lost connection, names that fail, names and addresses
 * in one list, and closing or releasing the client while a lookup is
 * running.
 *
 * The system resolver is replaced by the getaddrinfo below, so that the
 * test decides what each name means: 127.0.0.1, .2, .3 ... are all the
 * local machine, but only the ones a server listens on answer.
 */
# include <netdb.h>
# include <sys/socket.h>
# include "common.h"
# include "nw_dns.h"

UT_FIXED_ORDER

# define IP(n) (0x7f000000u + (n))

/* what the names mean. read on the resolver threads */
static int lookups;                     /* all names together */
static uint32_t moving_ip = IP(1);

# define ADD(var) __atomic_fetch_add(&(var), 1, __ATOMIC_SEQ_CST)
# define GET(var) __atomic_load_n(&(var), __ATOMIC_SEQ_CST)

int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res)
{
    uint32_t ips[8];
    int count = 0;
    ADD(lookups);
    if (strcmp(node, "one.test") == 0) {
        ips[count++] = IP(1);
    } else if (strcmp(node, "two.test") == 0) {
        ips[count++] = IP(2);           /* nobody there */
        ips[count++] = IP(1);
    } else if (strcmp(node, "dead.test") == 0) {
        ips[count++] = IP(2);
        ips[count++] = IP(4);
        ips[count++] = IP(5);
    } else if (strcmp(node, "hang.test") == 0) {
        ips[count++] = IP(6);           /* takes no connection, and does not say so */
        ips[count++] = IP(1);
    } else if (strcmp(node, "moving.test") == 0) {
        ips[count++] = __atomic_load_n(&moving_ip, __ATOMIC_SEQ_CST);
    } else if (strcmp(node, "slow.test") == 0) {
        usleep(300 * 1000);
        ips[count++] = IP(1);
    } else {
        return EAI_NONAME;
    }

    struct addrinfo *head = NULL, **link = &head;
    for (int i = 0; i < count; ++i) {
        struct addrinfo *ai = calloc(1, sizeof(struct addrinfo) + sizeof(struct sockaddr_in));
        struct sockaddr_in *in = (struct sockaddr_in *)(ai + 1);
        in->sin_family = AF_INET;
        in->sin_addr.s_addr = htonl(ips[i]);
        in->sin_port = htons(atoi(service));
        ai->ai_family = AF_INET;
        ai->ai_socktype = SOCK_STREAM;
        ai->ai_addrlen = sizeof(struct sockaddr_in);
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

/* the servers: an echo on 127.0.0.1 and one on 127.0.0.3, same port */
static nw_svr *svr1, *svr3;
static int port;

static void svr_on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    nw_ses_send(ses, data, size);
}

static void drop_clients(nw_svr *svr)
{
    nw_svr_iterator iter;
    nw_ses *ses;
    nw_svr_iter_init(&iter, svr);
    while ((ses = nw_svr_next(&iter)) != NULL)
        nw_svr_close(svr, ses);
}

/* a client and what happened to it */
struct client {
    nw_clt *clt;
    int connected, failed, closed, errors, received;
    bool stop_on_error;
    uint32_t peer_ip;
    char last_error[256];
};

static void on_connect(nw_ses *ses, bool result)
{
    struct client *c = ses->privdata;
    if (result) {
        c->connected++;
        if (c->clt->ses.sock_type == SOCK_STREAM)
            ut_clt_lasted(c->clt);
        c->peer_ip = ntohl(ses->peer_addr.in.sin_addr.s_addr);
        CHECK_EQ(ntohs(ses->peer_addr.in.sin_port), port);
    } else {
        c->failed++;
    }
}

static void on_close(nw_ses *ses)
{
    struct client *c = ses->privdata;
    c->closed++;
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    struct client *c = ses->privdata;
    c->errors++;
    snprintf(c->last_error, sizeof(c->last_error), "%s", msg);
    if (c->stop_on_error)
        CHECK_EQ(nw_clt_stop(c->clt), 0);
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    struct client *c = ses->privdata;
    c->received++;
}

/* a client with these servers, all on the port of the test */
static void client_start_list(struct client *c, const char *proto, const char **hosts, int count, double reconnect)
{
    char cfgs[8][128];
    const char *list[8];
    for (int i = 0; i < count; ++i) {
        snprintf(cfgs[i], sizeof(cfgs[i]), "%s@%s:%d", proto, hosts[i], port);
        list[i] = cfgs[i];
    }
    nw_clt_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = ut_line_decode;
    type.on_recv_pkg = on_recv_pkg;
    type.on_connect = on_connect;
    type.on_close = on_close;
    type.on_error_msg = on_error_msg;
    memset(c, 0, sizeof(*c));
    c->clt = ut_clt_list(list, count, &type, 1024, reconnect, c);
    CHECK_EQ(nw_clt_start(c->clt), 0);
}

static void client_start(struct client *c, const char *proto, const char *host, double reconnect)
{
    client_start_list(c, proto, &host, 1, reconnect);
}

# define WAIT(cond) do { \
    for (int _i = 0; _i < 1000 && !(cond); ++_i) \
        ut_run_for(0.01); \
    CHECK(cond); \
} while (0)

/* host: the name it is expected to hold, "" for an address */
static void check_parse(const char *str, int ret, const char *host, int name_port)
{
    nw_addr addr;
    int sock_type;
    memset(&addr, 0xff, sizeof(addr));
    int got = nw_sock_addr_parse(str, &addr, &sock_type);
    if (got != ret) {
        fprintf(stderr, "nw_sock_addr_parse(\"%s\") = %d, expected %d\n", str, got, ret);
        exit(1);
    }
    if (ret != 0)
        return;
    if (host[0]) {
        CHECK_EQ(addr.family, NW_SOCK_AF_NAME);
        CHECK(strcmp(addr.host.name, host) == 0);
        CHECK_EQ(addr.host.port, name_port);
        char expected[NW_SOCK_HUMAN_ADDR_SIZE];
        snprintf(expected, sizeof(expected), "%s:%d", host, name_port);
        CHECK(strcmp(nw_sock_human_addr(&addr), expected) == 0);
        CHECK(strcmp(nw_sock_ip(&addr), "") == 0);
    } else {
        CHECK(addr.family != NW_SOCK_AF_NAME);
    }
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    struct client c;

    /* what is a name and what is not */
    check_parse("tcp@db.local:5432", 0, "db.local", 5432);
    check_parse("udp@stats-1.internal:8125", 0, "stats-1.internal", 8125);
    check_parse("TCP@localhost:80", 0, "localhost", 80);
    check_parse("tcp@a_b.c:1", 0, "a_b.c", 1);
    check_parse("tcp@10.0.0.1:5432", 0, "", 0);                 /* an address: no name */
    check_parse("tcp@[::1]:5432", 0, "", 0);
    check_parse("stream@/tmp/db.sock", 0, "", 0);
    check_parse("tcp@db.local", -3, NULL, 0);                   /* no port */
    check_parse("tcp@db.local:port", -4, NULL, 0);
    check_parse("tcp@db.local:70000", -4, NULL, 0);
    check_parse("tcp@300.1.1.1:80", -4, NULL, 0);               /* a bad ip stays a bad ip */
    check_parse("tcp@1.2.3:80", -4, NULL, 0);
    check_parse("tcp@fe80::zz:80", -4, NULL, 0);
    check_parse("tcp@db local:80", -6, NULL, 0);
    check_parse("tcp@db/local:80", -6, NULL, 0);
    check_parse("tcp@:80", -6, NULL, 0);
    check_parse("http@db.local:80", -2, NULL, 0);
    /* a name has the room of a unix path, and no more */
    char longest[NW_SOCK_MAX_NAME], str[NW_SOCK_MAX_NAME + 32];
    memset(longest, 'a', NW_SOCK_MAX_NAME - 1);
    longest[NW_SOCK_MAX_NAME - 1] = '\0';
    snprintf(str, sizeof(str), "tcp@%s:80", longest);
    check_parse(str, 0, longest, 80);
    snprintf(str, sizeof(str), "tcp@%sa:80", longest);
    check_parse(str, -6, NULL, 0);
    CHECK_EQ(sizeof(((nw_addr *)0)->host), sizeof(struct sockaddr_un));

    /* names are for tcp and udp, and for clients */
    nw_addr name_addr;
    nw_clt_cfg bad;
    memset(&bad, 0, sizeof(bad));
    CHECK_EQ(nw_sock_addr_parse("tcp@one.test:80", &name_addr, &bad.sock_type), 0);
    bad.addr_count = 1;
    bad.addrs = &name_addr;
    bad.max_pkg_size = 1024;
    nw_clt_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = ut_line_decode;
    type.on_recv_pkg = on_recv_pkg;
    nw_clt *named = nw_clt_create(&bad, &type, NULL);
    CHECK(named != NULL);
    nw_clt_release(named);
    bad.sock_type = SOCK_SEQPACKET;
    CHECK(nw_clt_create(&bad, &type, NULL) == NULL);
    bad.sock_type = SOCK_STREAM;
    bad.addr_count = 0;
    CHECK(nw_clt_create(&bad, &type, NULL) == NULL);
    nw_svr_bind name_bind;
    memset(&name_bind, 0, sizeof(name_bind));
    name_bind.addr = name_addr;
    name_bind.sock_type = SOCK_STREAM;
    nw_svr_cfg name_cfg;
    memset(&name_cfg, 0, sizeof(name_cfg));
    name_cfg.bind_count = 1;
    name_cfg.binds = &name_bind;
    name_cfg.max_pkg_size = 1024;
    nw_svr_type name_type;
    memset(&name_type, 0, sizeof(name_type));
    name_type.decode_pkg = ut_line_decode;
    name_type.on_recv_pkg = svr_on_recv_pkg;
    CHECK(nw_svr_create(&name_cfg, &name_type, NULL) == NULL);

    nw_svr_type st;
    memset(&st, 0, sizeof(st));
    st.decode_pkg = ut_line_decode;
    st.on_recv_pkg = svr_on_recv_pkg;
    svr1 = ut_svr("tcp@127.0.0.1:0", &st, 1024, NULL);
    port = ut_svr_port(svr1, 0);
    char cfg3[64];
    snprintf(cfg3, sizeof(cfg3), "tcp@127.0.0.3:%d", port);
    svr3 = ut_svr(cfg3, &st, 1024, NULL);

    /* an address needs no lookup */
    client_start(&c, "tcp", "127.0.0.1", 1.0);
    WAIT(c.connected == 1);
    CHECK_EQ(GET(lookups), 0);
    nw_clt_release(c.clt);

    /*
     * a name with two addresses, the first one dead. the client gets to
     * the second long before a reconnect_timeout has passed: the first is
     * reported by on_error_msg, and that is all
     */
    client_start(&c, "tcp", "two.test", 5.0);
    CHECK(!nw_clt_connected(c.clt));                    /* looking the name up */
    double begin = ev_time();
    WAIT(c.connected == 1);
    CHECK(ev_time() - begin < 2.0);
    CHECK_EQ(c.peer_ip, IP(1));
    CHECK_EQ(c.failed, 0);
    CHECK_EQ(c.closed, 0);
    CHECK_EQ(c.errors, 1);
    CHECK(strncmp(c.last_error, "connect 127.0.0.2:", 18) == 0);
    CHECK(strstr(c.last_error, "Connection refused") != NULL);
    CHECK_EQ(GET(lookups), 1);
    CHECK_EQ(nw_ses_send(&c.clt->ses, "hello\n", 6), 0);
    WAIT(c.received == 1);
    nw_clt_release(c.clt);

    /* the connection is lost: the name is looked up again, and the client
     * goes where it points now */
    lookups = 0;
    client_start(&c, "tcp", "moving.test", 0.1);
    WAIT(c.connected == 1);
    CHECK_EQ(c.peer_ip, IP(1));
    CHECK_EQ(svr1->ses_count, 1);
    CHECK_EQ(GET(lookups), 1);
    __atomic_store_n(&moving_ip, IP(3), __ATOMIC_SEQ_CST);
    drop_clients(svr1);
    WAIT(c.connected == 2);
    CHECK_EQ(c.closed, 1);
    CHECK_EQ(c.peer_ip, IP(3));
    CHECK_EQ(svr3->ses_count, 1);
    CHECK_EQ(svr1->ses_count, 0);
    CHECK_EQ(GET(lookups), 2);
    CHECK_EQ(nw_ses_send(&c.clt->ses, "there\n", 6), 0);
    WAIT(c.received == 1);
    /* closed by the application and started again: looked up again too */
    __atomic_store_n(&moving_ip, IP(1), __ATOMIC_SEQ_CST);
    CHECK_EQ(nw_clt_stop(c.clt), 0);
    CHECK_EQ(c.closed, 2);
    CHECK_EQ(nw_clt_start(c.clt), 0);
    WAIT(c.connected == 3);
    CHECK_EQ(c.peer_ip, IP(1));
    CHECK_EQ(GET(lookups), 3);
    nw_clt_release(c.clt);

    /* every address dead: on_error_msg for each of them, one failed
     * attempt per round, and a new lookup for each round */
    lookups = 0;
    client_start(&c, "tcp", "dead.test", 0.1);
    WAIT(c.failed >= 3);
    int rounds = c.failed;
    CHECK(c.closed == rounds || c.closed == rounds - 1);
    CHECK(GET(lookups) >= rounds && GET(lookups) <= rounds + 1);
    CHECK_EQ(c.connected, 0);
    CHECK(c.errors >= 3 * rounds && c.errors <= 3 * rounds + 3);
    CHECK(!nw_clt_connected(c.clt));
    nw_clt_release(c.clt);

    /* a name that does not resolve: reported, and tried again */
    client_start(&c, "tcp", "nowhere.test", 0.1);
    WAIT(c.closed >= 3);
    CHECK(c.errors >= 3);
    CHECK(strncmp(c.last_error, "resolve nowhere.test: ", 22) == 0);
    fprintf(stderr, "a name that does not resolve: %s\n", c.last_error);
    CHECK_EQ(c.connected, 0);
    /* the only server has failed, like one that refuses */
    CHECK(c.failed >= 3);
    CHECK(!nw_clt_connected(c.clt));
    nw_clt_release(c.clt);

    /* stopped from on_error_msg: on_close once, no other lookup */
    lookups = 0;
    client_start(&c, "tcp", "nowhere.test", 0.05);
    c.stop_on_error = true;
    WAIT(c.errors == 1);
    ut_run_for(0.3);
    CHECK_EQ(c.errors, 1);
    CHECK_EQ(c.closed, 1);
    CHECK_EQ(GET(lookups), 1);
    CHECK(!nw_timer_active(&c.clt->timer));
    nw_clt_release(c.clt);
    lookups = 0;
    client_start(&c, "udp", "nowhere.test", 0.05);
    c.stop_on_error = true;
    WAIT(c.errors == 1);
    ut_run_for(0.3);
    CHECK_EQ(c.errors, 1);
    CHECK_EQ(GET(lookups), 1);
    CHECK(!nw_timer_active(&c.clt->timer));
    nw_clt_release(c.clt);

    /*
     * an address that does not answer at all. a listener with a full
     * backlog ignores further connection requests, so the attempt hangs;
     * after reconnect_timeout the client moves on to the next address,
     * as it does from one that refuses
     */
    int hang = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(hang >= 0);
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(IP(6));
    in.sin_port = htons(port);
    CHECK_EQ(bind(hang, (struct sockaddr *)&in, sizeof(in)), 0);
    CHECK_EQ(listen(hang, 0), 0);
    int fillers[8];
    for (int i = 0; i < 8; ++i) {
        fillers[i] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        connect(fillers[i], (struct sockaddr *)&in, sizeof(in));
    }
    usleep(50 * 1000);
    lookups = 0;
    begin = ev_time();
    client_start(&c, "tcp", "hang.test", 0.3);
    WAIT(c.connected == 1);
    if (c.peer_ip == IP(1)) {
        CHECK(ev_time() - begin >= 0.25);       /* it waited for the first address */
        CHECK(ev_time() - begin < 2.0);
        CHECK_EQ(c.failed, 0);
        CHECK_EQ(c.closed, 0);
        CHECK_EQ(c.errors, 1);
        CHECK(strncmp(c.last_error, "connect 127.0.0.6:", 18) == 0);
        CHECK(strstr(c.last_error, "no answer in 0.3 seconds") != NULL);
        CHECK_EQ(GET(lookups), 1);
    } else {
        /* this kernel let the connection through anyway: nothing to check */
        fprintf(stderr, "the backlog did not fill up here, failover after a connect timeout not exercised\n");
    }
    nw_clt_release(c.clt);
    for (int i = 0; i < 8; ++i)
        close(fillers[i]);
    close(hang);

    /*
     * names and addresses in one list. each has its turn: an address is
     * tried, a name is looked up and has all its addresses tried, and the
     * first one that answers ends it
     */
    lookups = 0;
    const char *mixed[] = { "127.0.0.2", "dead.test", "nowhere.test", "two.test", "127.0.0.3" };
    client_start_list(&c, "tcp", mixed, 5, 5.0);
    begin = ev_time();
    WAIT(c.connected == 1);
    CHECK(ev_time() - begin < 2.0);
    CHECK_EQ(c.peer_ip, IP(1));                 /* the second address of two.test */
    CHECK_EQ(c.errors, 1 + 3 + 1 + 1);
    CHECK_EQ(c.failed, 0);
    CHECK_EQ(c.closed, 0);
    CHECK_EQ(GET(lookups), 3);
    /* lost: on with the next entry, the address behind it */
    drop_clients(svr1);
    WAIT(c.connected == 2);
    CHECK_EQ(c.peer_ip, IP(3));
    CHECK_EQ(c.closed, 1);
    CHECK_EQ(c.errors, 6);
    CHECK_EQ(GET(lookups), 3);
    /* lost again: round to the beginning, and each name is looked up anew */
    drop_clients(svr3);
    WAIT(c.connected == 3);
    CHECK_EQ(c.peer_ip, IP(1));
    CHECK_EQ(c.closed, 2);
    CHECK_EQ(c.errors, 12);
    CHECK_EQ(c.failed, 0);
    CHECK_EQ(GET(lookups), 6);
    nw_clt_release(c.clt);

    /* closed while the lookup is running: its answer changes nothing */
    client_start(&c, "tcp", "slow.test", 0.1);
    ut_run_for(0.05);
    CHECK(c.clt->dns_query != NULL);
    CHECK_EQ(nw_clt_stop(c.clt), 0);
    CHECK(c.clt->dns_query == NULL);
    ut_run_for(0.5);
    CHECK_EQ(c.connected, 0);
    CHECK(!nw_clt_connected(c.clt));
    /* started twice in a row: one connection */
    CHECK_EQ(nw_clt_start(c.clt), 0);
    CHECK_EQ(nw_clt_start(c.clt), 0);
    WAIT(c.connected == 1);
    ut_run_for(0.4);
    CHECK_EQ(c.connected, 1);
    nw_clt_release(c.clt);
    /* released while the lookup is running */
    client_start(&c, "tcp", "slow.test", 0.1);
    ut_run_for(0.05);
    nw_clt_release(c.clt);
    ut_run_for(0.5);

    /* udp by name: on_connect tells when the client can send */
    nw_svr *udp = NULL;
    char udp_cfg[64];
    snprintf(udp_cfg, sizeof(udp_cfg), "udp@127.0.0.1:%d", port);
    udp = ut_svr(udp_cfg, &st, 1024, NULL);
    client_start(&c, "udp", "one.test", 0.1);
    CHECK(!nw_clt_connected(c.clt));
    WAIT(c.connected == 1);
    CHECK(nw_clt_connected(c.clt));
    CHECK_EQ(c.peer_ip, IP(1));
    CHECK_EQ(nw_ses_send(&c.clt->ses, "datagram\n", 9), 0);
    WAIT(c.received == 1);
    nw_clt_release(c.clt);
    /* and a udp name that does not resolve is tried again as well */
    client_start(&c, "udp", "nowhere.test", 0.1);
    WAIT(c.errors >= 3);
    CHECK_EQ(c.connected, 0);
    nw_clt_release(c.clt);

    nw_svr_release(udp);
    nw_svr_release(svr1);
    nw_svr_release(svr3);
    nw_loop_release();
    return 0;
}
