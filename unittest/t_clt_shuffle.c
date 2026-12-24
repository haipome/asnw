/*
 * nw_clt with several servers: every client has them in an order of its
 * own, random, so that many clients with one list spread over the servers,
 * and those of a server that goes away spread over the others. The same for
 * the addresses of a name, but ipv4 and ipv6 stay in the order of the
 * system. t_clt_list and t_clt_dns are about what follows from an order.
 */
# include <netdb.h>
# include <sys/socket.h>
# include "common.h"

# define SERVERS 3
# define CLIENTS 90

static nw_svr *svrs[SERVERS];
static int port;
static nw_clt *clts[CLIENTS];
static int connected, errors;

/* what the names mean: the servers are 127.0.0.1, .2 and .3 on one port,
 * nobody listens on ::1 */
int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res)
{
    bool both = strcmp(node, "both.test") == 0;
    struct addrinfo *head = NULL, **link = &head;
    for (int i = both ? 0 : 1; i <= SERVERS; ++i) {
        struct addrinfo *ai = calloc(1, sizeof(struct addrinfo) + sizeof(struct sockaddr_in6));
        ai->ai_addr = (struct sockaddr *)(ai + 1);
        ai->ai_socktype = hints->ai_socktype;
        if (i == 0) {
            struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)(ai + 1);
            in6->sin6_family = ai->ai_family = AF_INET6;
            in6->sin6_addr = in6addr_loopback;
            in6->sin6_port = htons(atoi(service));
            ai->ai_addrlen = sizeof(*in6);
        } else {
            struct sockaddr_in *in = (struct sockaddr_in *)(ai + 1);
            in->sin_family = ai->ai_family = AF_INET;
            in->sin_addr.s_addr = htonl(0x7f000000u + i);
            in->sin_port = htons(atoi(service));
            ai->ai_addrlen = sizeof(*in);
        }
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

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

static void on_connect(nw_ses *ses, bool result)
{
    CHECK(result);
    connected++;
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    errors++;
}

# define WAIT(cond) do { \
    for (int _i = 0; _i < 1000 && !(cond); ++_i) \
        ut_run_for(0.01); \
    CHECK(cond); \
} while (0)

/* the server whose address this is, 0 to 2 */
static int server_of(nw_addr *addr)
{
    return (int)(ntohl(addr->in.sin_addr.s_addr) & 0xff) - 1;
}

static nw_clt *client(const char *proto, const char **hosts, int count)
{
    char cfgs[SERVERS][64];
    const char *list[SERVERS];
    for (int i = 0; i < count; ++i) {
        snprintf(cfgs[i], sizeof(cfgs[i]), "%s@%s:%d", proto, hosts[i], port);
        list[i] = cfgs[i];
    }
    nw_clt_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = ut_line_decode;
    type.on_recv_pkg = on_recv_pkg;
    type.on_connect = on_connect;
    type.on_error_msg = on_error_msg;
    return ut_clt_list(list, count, &type, 1024, 5.0, NULL);
}

static void start_all(const char *proto, const char **hosts, int count)
{
    connected = errors = 0;
    for (int i = 0; i < CLIENTS; ++i) {
        clts[i] = client(proto, hosts, count);
        CHECK_EQ(nw_clt_start(clts[i]), 0);
    }
}

static void release_all(void)
{
    for (int i = 0; i < CLIENTS; ++i)
        nw_clt_release(clts[i]);
    ut_run_for(0.05);
}

/* 90 clients on 3 servers are 30 each, give or take 4.5: none of them has
 * less than 6 but once in a hundred million runs */
static void check_spread(const char *what)
{
    fprintf(stderr, "%s: %u, %u and %u clients\n", what, svrs[0]->ses_count, svrs[1]->ses_count, svrs[2]->ses_count);
    CHECK_EQ(svrs[0]->ses_count + svrs[1]->ses_count + svrs[2]->ses_count, CLIENTS);
    for (int i = 0; i < SERVERS; ++i)
        CHECK(svrs[i]->ses_count >= 6);
}

int main(void)
{
    const char *hosts[SERVERS] = { "127.0.0.1", "127.0.0.2", "127.0.0.3" };
    nw_svr_type st;
    memset(&st, 0, sizeof(st));
    st.decode_pkg = ut_line_decode;
    st.on_recv_pkg = on_recv_pkg;
    for (int i = 0; i < SERVERS; ++i) {
        char cfg[64];
        snprintf(cfg, sizeof(cfg), "tcp@%s:%d", hosts[i], port);
        svrs[i] = ut_svr(cfg, &st, 1024, NULL);
        if (i == 0)
            port = ut_svr_port(svrs[0], 0);
    }

    /* the application's own random numbers are not touched */
    srand(7);
    int first = rand(), second = rand();
    srand(7);
    CHECK_EQ(rand(), first);

    /* each of the 6 orders of 3 servers comes about as often as another,
     * 100 times in 600, and no server is lost or doubled in any */
    int orders[27] = { 0 };
    for (int n = 0; n < 600; ++n) {
        nw_clt *clt = client("tcp", hosts, SERVERS);
        int a = server_of(&clt->addrs[0]), b = server_of(&clt->addrs[1]), c = server_of(&clt->addrs[2]);
        CHECK_EQ((1 << a) | (1 << b) | (1 << c), 7);
        orders[a * 9 + b * 3 + c]++;
        nw_clt_release(clt);
    }
    int seen = 0;
    for (int i = 0; i < 27; ++i) {
        if (orders[i] == 0)
            continue;
        seen++;
        CHECK(orders[i] >= 45 && orders[i] <= 165);
    }
    CHECK_EQ(seen, 6);
    CHECK_EQ(rand(), second);

    /* many clients spread over the servers */
    start_all("tcp", hosts, SERVERS);
    WAIT(connected == CLIENTS);
    ut_run_for(0.05);
    check_spread("a list");
    CHECK_EQ(errors, 0);
    /* one goes away: its clients spread over the other two */
    uint32_t left = svrs[0]->ses_count, had1 = svrs[1]->ses_count, had2 = svrs[2]->ses_count;
    nw_svr_release(svrs[0]);
    WAIT(connected == CLIENTS + (int)left);
    ut_run_for(0.05);
    fprintf(stderr, "of %u clients %u went to the second and %u to the third\n",
            left, svrs[1]->ses_count - had1, svrs[2]->ses_count - had2);
    CHECK_EQ(svrs[1]->ses_count + svrs[2]->ses_count, CLIENTS);
    if (left >= 25) {
        CHECK(svrs[1]->ses_count > had1);
        CHECK(svrs[2]->ses_count > had2);
    }
    release_all();
    char cfg[64];
    snprintf(cfg, sizeof(cfg), "tcp@127.0.0.1:%d", port);
    svrs[0] = ut_svr(cfg, &st, 1024, NULL);

    /* a name with three addresses: the same */
    const char *name[] = { "three.test" };
    start_all("tcp", name, 1);
    WAIT(connected == CLIENTS);
    ut_run_for(0.05);
    check_spread("a name");
    CHECK_EQ(errors, 0);
    release_all();

    /* one whose first address is an ipv6 one: that stays the first, every
     * client has tried it, and the ipv4 ones behind it are in any order */
    name[0] = "both.test";
    start_all("tcp", name, 1);
    WAIT(connected == CLIENTS);
    ut_run_for(0.05);
    check_spread("a name with ipv6");
    CHECK_EQ(errors, CLIENTS);
    release_all();

    /* dgram: any of the list, and it stays with it. of a name the first
     * address the system gave, as nothing would tell that another one
     * can't be reached */
    int used[SERVERS] = { 0 };
    for (int i = 0; i < CLIENTS; ++i) {
        nw_clt *clt = client("udp", hosts, SERVERS);
        CHECK_EQ(nw_clt_start(clt), 0);
        int server = server_of(&clt->ses.peer_addr);
        used[server]++;
        CHECK_EQ(nw_clt_stop(clt), 0);
        CHECK_EQ(nw_clt_start(clt), 0);
        CHECK_EQ(server_of(&clt->ses.peer_addr), server);
        nw_clt_release(clt);
    }
    for (int i = 0; i < SERVERS; ++i)
        CHECK(used[i] >= 6);
    name[0] = "three.test";
    start_all("udp", name, 1);
    WAIT(connected == CLIENTS);
    for (int i = 0; i < CLIENTS; ++i)
        CHECK_EQ(server_of(&clts[i]->ses.peer_addr), 0);
    release_all();

    for (int i = 0; i < SERVERS; ++i)
        nw_svr_release(svrs[i]);
    nw_loop_release();
    return 0;
}
