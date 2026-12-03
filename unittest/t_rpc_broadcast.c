/*
 * rpc_svr_broadcast, without threads and with them: every client gets
 * every packet, whole and in order. a client that does not read is
 * closed when its queue is full, and the on_close of the server tells
 * the others with a broadcast of its own, made while the first is still
 * going round: the packet the first one sends must not be the one the
 * second puts together (it was, with the buffer of rpc_pack).
 */
# include <sys/socket.h>
# include <netinet/in.h>
# include "common.h"
# include "ut_rpc_svr.h"
# include "ut_rpc_clt.h"

# define CLIENTS    3
# define NEWS       12
# define NEWS_SIZE  30000

enum {
    CMD_NEWS = 1,
    CMD_LEFT,
};

# define ADD(var) __atomic_fetch_add(&(var), 1, __ATOMIC_SEQ_CST)
# define GET(var) __atomic_load_n(&(var), __ATOMIC_SEQ_CST)

static rpc_svr *svr;
static char news[NEWS_SIZE];

/* on the thread of the server, or on its workers */
static int opens;
static int closes;
static int overflows;
static int timeouts;
static bool releasing;

struct client {
    rpc_clt *clt;
    int news;
    int left;
    int wrong;
};
static struct client clients[CLIENTS];

static char filler(uint32_t sequence, uint32_t i)
{
    return (char)(sequence * 7 + i * 13 + 1);
}

static void svr_on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
}

static void svr_on_open(nw_ses *ses)
{
    ADD(opens);
}

static void svr_on_error_msg(nw_ses *ses, const char *msg)
{
    if (strstr(msg, "no send buf"))
        ADD(overflows);
    if (strstr(msg, "heartbeat timeout"))
        ADD(timeouts);
}

/* tell the others: a broadcast from within a broadcast */
static void svr_on_close(nw_ses *ses)
{
    ADD(closes);
    if (__atomic_load_n(&releasing, __ATOMIC_SEQ_CST))
        return;
    rpc_pkg left;
    memset(&left, 0, sizeof(left));
    left.command = CMD_LEFT;
    left.pkg_type = RPC_PKG_TYPE_PUSH;
    left.body = &ses->id;
    left.body_size = sizeof(ses->id);
    rpc_svr_broadcast(rpc_svr_of(ses), &left);
}

static void clt_on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    struct client *c = ((rpc_clt *)ses->privdata)->privdata;
    if (pkg->command == CMD_NEWS) {
        /* in order, and whole */
        if (pkg->sequence != (uint32_t)c->news || pkg->body_size != NEWS_SIZE) {
            c->wrong++;
            return;
        }
        const char *body = pkg->body;
        for (uint32_t i = 0; i < NEWS_SIZE; ++i) {
            if (body[i] != filler(pkg->sequence, i)) {
                c->wrong++;
                return;
            }
        }
        c->news++;
    } else if (pkg->command == CMD_LEFT && pkg->body_size == sizeof(uint64_t)) {
        c->left++;
    } else {
        c->wrong++;
    }
}

# define WAIT(cond) do { \
    for (int _i = 0; _i < 500 && !(cond); ++_i) \
        ut_run_for(0.02); \
    CHECK(cond); \
} while (0)

static void run(uint32_t threads)
{
    opens = closes = overflows = timeouts = 0;
    releasing = false;
    memset(clients, 0, sizeof(clients));

    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    rpc_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 64 * 1024;
    /* a connection that does not read is full soon */
    cfg.buf_limit = 1;
    cfg.write_mem = 4096;
    cfg.thread_count = threads;
    rpc_svr_type st;
    memset(&st, 0, sizeof(st));
    st.on_recv_pkg = svr_on_recv_pkg;
    st.on_open = svr_on_open;
    st.on_close = svr_on_close;
    st.on_error_msg = svr_on_error_msg;
    svr = rpc_svr_create(&cfg, &st, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(rpc_svr_start(svr), 0);
    int port = ut_svr_port(threads ? svr->hub->acceptor : svr->raw_svr, 0);

    char addr_str[64];
    snprintf(addr_str, sizeof(addr_str), "tcp@127.0.0.1:%d", port);
    nw_addr addr;
    rpc_clt_cfg ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    CHECK_EQ(nw_sock_addr_parse(addr_str, &addr, &ccfg.sock_type), 0);
    ccfg.name = "broadcast";
    ccfg.addr_count = 1;
    ccfg.addrs = &addr;
    ccfg.max_pkg_size = 64 * 1024;
    rpc_clt_type ct;
    memset(&ct, 0, sizeof(ct));
    ct.on_recv_pkg = clt_on_recv_pkg;
    for (int i = 0; i < CLIENTS; ++i) {
        clients[i].clt = rpc_clt_create(&ccfg, &ct, &clients[i]);
        CHECK(clients[i].clt != NULL);
        CHECK_EQ(rpc_clt_start(clients[i].clt), 0);
    }

    /* one more that never reads, with a small window */
    int deaf = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(deaf >= 0);
    int small = 4096;
    CHECK_EQ(setsockopt(deaf, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small)), 0);
    CHECK_EQ(connect(deaf, NW_SOCKADDR(&addr), sizeof(addr.in)), 0);
    WAIT(GET(opens) == CLIENTS + 1);
    for (int i = 0; i < CLIENTS; ++i)
        WAIT(rpc_clt_connected(clients[i].clt));

    for (uint32_t n = 0; n < NEWS; ++n) {
        for (uint32_t i = 0; i < NEWS_SIZE; ++i)
            news[i] = filler(n, i);
        rpc_pkg pkg;
        memset(&pkg, 0, sizeof(pkg));
        pkg.command = CMD_NEWS;
        pkg.pkg_type = RPC_PKG_TYPE_PUSH;
        pkg.sequence = n;
        pkg.body = news;
        pkg.body_size = NEWS_SIZE;
        int ret = rpc_svr_broadcast(svr, &pkg);
        if (threads) {
            CHECK_EQ(ret, 0);
        } else {
            /* the clients, and the deaf one until it is closed */
            CHECK(ret >= CLIENTS && ret <= CLIENTS + 1);
        }
        /* let the clients read */
        ut_run_for(0.1);
    }

    /* every client got every packet, and was told that one left: the deaf
     * one, closed because it did not read, not for a missing heartbeat */
    for (int i = 0; i < CLIENTS; ++i) {
        WAIT(clients[i].news == NEWS);
        WAIT(clients[i].left == 1);
        CHECK_EQ(clients[i].wrong, 0);
    }
    fprintf(stderr, "%u threads: %d news to each of %d clients, the deaf one closed after %s\n",
            threads, NEWS, CLIENTS, GET(overflows) ? "its queue was full" : "?");
    CHECK_EQ(GET(closes), 1);
    CHECK_EQ(GET(overflows), 1);
    CHECK_EQ(GET(timeouts), 0);

    /* sizes that do not add up to 32 bits */
    rpc_pkg huge;
    memset(&huge, 0, sizeof(huge));
    huge.body_size = 0xFFFFFFF0u;
    CHECK_EQ(rpc_svr_broadcast(svr, &huge), -1);

    __atomic_store_n(&releasing, true, __ATOMIC_SEQ_CST);
    close(deaf);
    for (int i = 0; i < CLIENTS; ++i)
        rpc_clt_release(clients[i].clt);
    ut_run_for(0.05);
    rpc_svr_release(svr);
}

int main(void)
{
    run(0);
    run(2);
    nw_loop_release();
    return 0;
}
