/*
 * rpc_hub_send and on_hub_send: an engine (an exe) hands its results over
 * as they are, of two kinds, and the replies are put together on the
 * worker of each connection. packets sent the usual way from other
 * threads (rpc_svr_send, rpc_svr_send_raw, rpc_svr_broadcast) still go
 * out as they are next to them. without threads, on_hub_send is called at
 * once; a server without on_hub_send refuses rpc_hub_send.
 */
# include <pthread.h>
# include "common.h"
# include "ut_rpc_svr.h"
# include "ut_rpc_clt.h"
# include "nw_exe.h"

# define THREADS 2
# define CLIENTS 4

# define ADD(var) __atomic_fetch_add(&(var), 1, __ATOMIC_SEQ_CST)
# define GET(var) __atomic_load_n(&(var), __ATOMIC_SEQ_CST)

enum {
    CMD_ORDER = 1,      /* answered through on_hub_send, kind KIND_ORDER */
    CMD_BALANCE,        /* the same, kind KIND_BALANCE */
    CMD_PLAIN,          /* answered by the exe with rpc_svr_send */
    CMD_PUSH,           /* from the main thread: send_raw and broadcast */
};

enum { KIND_ORDER = 1, KIND_BALANCE };

static rpc_svr *svr;
static nw_exe *exe;
static pthread_t main_thread, exe_thread;
static int wrong, hub_sends;

/* from a worker to the engine */
struct request {
    uint64_t id;
    uint32_t command;
    uint32_t sequence;
    uint32_t value;
};

/* from the engine back: the result as it is, no packet */
struct result {
    uint32_t kind;
    uint32_t sequence;
    uint32_t value;
};

static void svr_on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    struct request req;
    req.id = ses->id;
    req.command = pkg->command;
    req.sequence = pkg->sequence;
    if (pkg->body_size != sizeof(req.value)) {
        ADD(wrong);
        return;
    }
    memcpy(&req.value, pkg->body, sizeof(req.value));
    if (nw_exe_add(exe, &req, sizeof(req)) != 0)
        ADD(wrong);
}

/* the engine: no packet is made here but for CMD_PLAIN */
static void on_task(nw_exe *e, void *data, size_t size)
{
    __atomic_store_n(&exe_thread, pthread_self(), __ATOMIC_SEQ_CST);
    struct request *req = data;
    if (req->command == CMD_PLAIN) {
        rpc_pkg reply;
        memset(&reply, 0, sizeof(reply));
        reply.command = CMD_PLAIN;
        reply.pkg_type = RPC_PKG_TYPE_REPLY;
        reply.sequence = req->sequence;
        reply.body = "plain";
        reply.body_size = 5;
        if (rpc_svr_send(svr, req->id, &reply) != 0)
            ADD(wrong);
        return;
    }
    struct result result;
    result.kind = req->command == CMD_ORDER ? KIND_ORDER : KIND_BALANCE;
    result.sequence = req->sequence;
    result.value = req->value * 2;
    if (rpc_hub_send(svr, req->id, &result, sizeof(result)) != 0)
        ADD(wrong);
}

/* on the worker of the connection: the reply is made here */
static void svr_on_hub_send(nw_ses *ses, const void *data, size_t size)
{
    ADD(hub_sends);
    if (svr->hub && (pthread_equal(pthread_self(), main_thread) ||
                pthread_equal(pthread_self(), __atomic_load_n(&exe_thread, __ATOMIC_SEQ_CST)) ||
                nw_hub_index(svr->hub) != (int)nw_hub_index_of(ses->id)))
        ADD(wrong);
    if (size != sizeof(struct result)) {
        ADD(wrong);
        return;
    }
    const struct result *result = data;
    char body[32];
    int n = snprintf(body, sizeof(body), "%s %u",
            result->kind == KIND_ORDER ? "order" : "balance", result->value);
    rpc_pkg reply;
    memset(&reply, 0, sizeof(reply));
    reply.command = result->kind == KIND_ORDER ? CMD_ORDER : CMD_BALANCE;
    reply.pkg_type = RPC_PKG_TYPE_REPLY;
    reply.sequence = result->sequence;
    reply.body = body;
    reply.body_size = n;
    if (rpc_send(ses, &reply) != 0)
        ADD(wrong);
}

/* the clients, on the main thread */
struct client {
    rpc_clt *clt;
    int connects, orders, balances, plains, pushes;
};
static struct client clients[CLIENTS];

static struct client *client_of(nw_ses *ses)
{
    for (int i = 0; i < CLIENTS; ++i) {
        if (clients[i].clt == ses->privdata)
            return &clients[i];
    }
    CHECK(false);
    return NULL;
}

static void request(struct client *c, uint32_t command, uint32_t sequence, uint32_t value)
{
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = command;
    pkg.pkg_type = RPC_PKG_TYPE_REQUEST;
    pkg.sequence = sequence;
    pkg.body = &value;
    pkg.body_size = sizeof(value);
    CHECK_EQ(rpc_clt_send(c->clt, &pkg), 0);
}

static void clt_on_connect(nw_ses *ses, bool result)
{
    CHECK(result);
    struct client *c = client_of(ses);
    if (c->connects++ > 0)
        return;
    request(c, CMD_ORDER, 1, 21);
    request(c, CMD_BALANCE, 2, 50);
    request(c, CMD_PLAIN, 3, 0);
}

static void clt_on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    struct client *c = client_of(ses);
    if (pkg->command == CMD_PUSH) {
        CHECK_EQ(pkg->body_size, 4);
        CHECK(memcmp(pkg->body, "push", 4) == 0);
        c->pushes++;
        return;
    }
    CHECK_EQ(pkg->pkg_type, RPC_PKG_TYPE_REPLY);
    if (pkg->command == CMD_ORDER) {
        CHECK_EQ(pkg->sequence, 1);
        CHECK(pkg->body_size == 8 && memcmp(pkg->body, "order 42", 8) == 0);
        c->orders++;
    } else if (pkg->command == CMD_BALANCE) {
        CHECK_EQ(pkg->sequence, 2);
        CHECK(pkg->body_size == 11 && memcmp(pkg->body, "balance 100", 11) == 0);
        c->balances++;
    } else {
        CHECK_EQ(pkg->command, CMD_PLAIN);
        CHECK(pkg->body_size == 5 && memcmp(pkg->body, "plain", 5) == 0);
        c->plains++;
    }
}

static int sum(size_t offset)
{
    int total = 0;
    for (int i = 0; i < CLIENTS; ++i)
        total += *(int *)((char *)&clients[i] + offset);
    return total;
}
# define SUM(field) sum(offsetof(struct client, field))

# define WAIT(cond) do { \
    for (int _i = 0; _i < 1000 && !(cond); ++_i) \
        ut_run_for(0.02); \
    CHECK(cond); \
} while (0)

/* one round of the clients against svr, threads or not */
static void round_trip(int threads)
{
    memset(clients, 0, sizeof(clients));
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    rpc_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_pkg_size = 4096;
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.thread_count = threads;
    rpc_svr_type st;
    memset(&st, 0, sizeof(st));
    st.on_recv_pkg = svr_on_recv_pkg;
    st.on_hub_send = svr_on_hub_send;
    svr = rpc_svr_create(&cfg, &st, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(rpc_svr_start(svr), 0);

    nw_svr *bound = threads ? svr->hub->acceptor : svr->raw_svr;
    char addr_str[64];
    snprintf(addr_str, sizeof(addr_str), "tcp@127.0.0.1:%d", ut_svr_port(bound, 0));
    rpc_clt_cfg ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.max_pkg_size = 4096;
    nw_addr addr;
    CHECK_EQ(nw_sock_addr_parse(addr_str, &addr, &ccfg.sock_type), 0);
    ccfg.name = "test";
    ccfg.addr_count = 1;
    ccfg.addrs = &addr;
    rpc_clt_type ct;
    memset(&ct, 0, sizeof(ct));
    ct.on_recv_pkg = clt_on_recv_pkg;
    ct.on_connect = clt_on_connect;
    for (int i = 0; i < CLIENTS; ++i) {
        clients[i].clt = rpc_clt_create(&ccfg, &ct, NULL);
        CHECK(clients[i].clt != NULL);
        CHECK_EQ(rpc_clt_start(clients[i].clt), 0);
    }
    WAIT(SUM(orders) == CLIENTS && SUM(balances) == CLIENTS && SUM(plains) == CLIENTS);

    /* packets of the usual kind next to it, from the main thread */
    rpc_pkg push;
    memset(&push, 0, sizeof(push));
    push.command = CMD_PUSH;
    push.pkg_type = RPC_PKG_TYPE_PUSH;
    push.body = "push";
    push.body_size = 4;
    CHECK_EQ(rpc_svr_broadcast(svr, &push), 0);
    WAIT(SUM(pushes) == CLIENTS);

    for (int i = 0; i < CLIENTS; ++i)
        rpc_clt_release(clients[i].clt);
    ut_run_for(0.05);
    rpc_svr_release(svr);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    main_thread = pthread_self();
    nw_exe_type et;
    memset(&et, 0, sizeof(et));
    et.on_task = on_task;
    exe = nw_exe_create(NULL, &et, NULL);
    CHECK(exe != NULL);

    round_trip(THREADS);
    CHECK_EQ(GET(hub_sends), 2 * CLIENTS);

    /* without threads the exe can't send by id: the server is the main
     * thread's. on_hub_send is called at once there */
    nw_exe_stop(exe);
    nw_exe_release(exe);

    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    rpc_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_pkg_size = 4096;
    cfg.bind_count = 1;
    cfg.binds = &bind;
    rpc_svr_type st;
    memset(&st, 0, sizeof(st));
    st.on_recv_pkg = svr_on_recv_pkg;
    st.on_hub_send = svr_on_hub_send;
    svr = rpc_svr_create(&cfg, &st, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(rpc_svr_start(svr), 0);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_port = htons(ut_svr_port(svr->raw_svr, 0));
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK_EQ(connect(fd, (struct sockaddr *)&in, sizeof(in)), 0);
    ut_run_for(0.1);
    nw_svr_iterator iter;
    nw_svr_iter_init(&iter, svr->raw_svr);
    nw_ses *ses = nw_svr_next(&iter);
    CHECK(ses != NULL);
    struct result result = { KIND_ORDER, 7, 1 };
    int before = GET(hub_sends);
    CHECK_EQ(rpc_hub_send(svr, ses->id, &result, sizeof(result)), 0);
    CHECK_EQ(GET(hub_sends), before + 1);           /* at once */
    CHECK_EQ(rpc_hub_send(svr, ses->id + 1000000, &result, sizeof(result)), -1);
    close(fd);
    ut_run_for(0.05);
    rpc_svr_release(svr);

    /* no on_hub_send: nothing to hand it to */
    st.on_hub_send = NULL;
    svr = rpc_svr_create(&cfg, &st, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(rpc_hub_send(svr, 1, &result, sizeof(result)), -1);
    rpc_svr_release(svr);

    CHECK_EQ(GET(wrong), 0);
    nw_loop_release();
    return 0;
}
