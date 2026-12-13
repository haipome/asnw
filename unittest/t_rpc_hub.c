/*
 * rpc/ut_rpc on threads: a rpc_svr with thread_count in its cfg.
 *
 * - the callbacks run on the worker threads, with the rpc_svr at hand as
 *   before, and rpc_send answers from there
 * - rpc_svr_send answers by id from another thread: here a nw_exe that
 *   the workers hand requests to, and the thread that created the server.
 *   small packets and one that does not fit on the stack
 * - an id that no connection has: nothing happens
 * - heartbeats keep the connections, each on its worker
 * - rpc_svr_close from a callback
 */
# include <pthread.h>
# include "common.h"
# include "ut_rpc_svr.h"
# include "ut_rpc_clt.h"
# include "nw_exe.h"

# define THREADS 3
# define CLIENTS 6
# define BIG     100000

# define ADD(var) __atomic_fetch_add(&(var), 1, __ATOMIC_SEQ_CST)
# define GET(var) __atomic_load_n(&(var), __ATOMIC_SEQ_CST)

enum {
    CMD_DIRECT = 1,     /* answered by the worker */
    CMD_LATER,          /* answered by the exe, with as many bytes as asked for */
    CMD_CLOSE,          /* not answered: closed */
    CMD_PUSH,           /* from the server, unasked */
};

static rpc_svr *svr;
static nw_exe *exe;
static pthread_t main_thread;
/* written on the threads of the server and of the exe */
static int wrong, svr_closes;

/* what a worker hands to the exe */
struct later {
    uint64_t id;
    uint32_t sequence;
    uint32_t size;
};

static unsigned char filler(uint32_t sequence, uint32_t i)
{
    return (unsigned char)(sequence * 31 + i * 7);
}

static void svr_on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    /* on the worker of this connection, and the rpc_svr is where it was */
    if (pthread_equal(pthread_self(), main_thread) || ((nw_svr *)ses->svr)->privdata != svr ||
            nw_hub_index(svr->hub) != (int)nw_hub_index_of(ses->id))
        ADD(wrong);

    if (pkg->command == CMD_DIRECT) {
        rpc_pkg reply;
        memcpy(&reply, pkg, sizeof(reply));
        reply.pkg_type = RPC_PKG_TYPE_REPLY;
        reply.req_id = ses->id;
        reply.ext_size = 0;
        reply.body = "direct";
        reply.body_size = 6;
        if (rpc_send(ses, &reply) != 0)
            ADD(wrong);
    } else if (pkg->command == CMD_LATER) {
        struct later later;
        later.id = ses->id;
        later.sequence = pkg->sequence;
        if (pkg->body_size != sizeof(later.size)) {
            ADD(wrong);
            return;
        }
        memcpy(&later.size, pkg->body, sizeof(later.size));
        if (nw_exe_add(exe, &later, sizeof(later)) != 0)
            ADD(wrong);
    } else if (pkg->command == CMD_CLOSE) {
        if (rpc_svr_close(svr, ses->id) != 0)
            ADD(wrong);
    } else {
        ADD(wrong);
    }
}

static void svr_on_close(nw_ses *ses)
{
    ADD(svr_closes);
}

/* on every worker, before it has a connection and after its last one */
static int thread_starts;
static int thread_stops;
static bool fail_start;

static int svr_on_thread_start(rpc_svr *s, uint32_t index)
{
    if (index >= THREADS || s->privdata != &thread_starts)
        ADD(wrong);
    ADD(thread_starts);
    return fail_start && index == THREADS - 1 ? -1 : 0;
}

/* what nw_hub_post brings, once on every worker, with the server */
static int posts;

static void svr_on_hub_post(rpc_svr *s, uint32_t index, const void *data, size_t size)
{
    if (s != svr || s->privdata != &thread_starts || nw_hub_index(s->hub) != (int)index)
        ADD(wrong);
    if (size != 7 || memcmp(data, "posted", 7) != 0)
        ADD(wrong);
    ADD(posts);
}

static void svr_on_thread_stop(rpc_svr *s, uint32_t index)
{
    if (index >= THREADS)
        ADD(wrong);
    ADD(thread_stops);
}

/* on the thread of the exe, which has none of the connections */
static void on_task(nw_exe *e, void *data, size_t size)
{
    static unsigned char body[BIG];
    struct later *later = data;
    if (size != sizeof(struct later) || later->size > BIG) {
        ADD(wrong);
        return;
    }
    for (uint32_t i = 0; i < later->size; ++i)
        body[i] = filler(later->sequence, i);
    rpc_pkg reply;
    memset(&reply, 0, sizeof(reply));
    reply.command = CMD_LATER;
    reply.pkg_type = RPC_PKG_TYPE_REPLY;
    reply.sequence = later->sequence;
    reply.body = body;
    reply.body_size = later->size;
    if (rpc_svr_send(svr, later->id, &reply) != 0)
        ADD(wrong);
}

/* the clients, all on the main thread */
struct client {
    rpc_clt *clt;
    uint64_t id;
    int connects, closes, direct, small, big, pushes;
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

static void request(struct client *c, uint32_t command, uint32_t sequence, uint32_t size)
{
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = command;
    pkg.pkg_type = RPC_PKG_TYPE_REQUEST;
    pkg.sequence = sequence;
    pkg.body = &size;
    pkg.body_size = sizeof(size);
    CHECK_EQ(rpc_clt_send(c->clt, &pkg), 0);
}

static void clt_on_connect(nw_ses *ses, bool result)
{
    CHECK(result);
    struct client *c = client_of(ses);
    if (c->connects++ > 0)
        return;
    request(c, CMD_DIRECT, 1, 0);
    request(c, CMD_LATER, 2, 10);
    request(c, CMD_LATER, 3, BIG);
}

static void clt_on_close(nw_ses *ses)
{
    client_of(ses)->closes++;
}

static void clt_on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    struct client *c = client_of(ses);
    if (pkg->command == CMD_PUSH) {
        CHECK_EQ(pkg->pkg_type, RPC_PKG_TYPE_PUSH);
        CHECK_EQ(pkg->body_size, 4);
        CHECK(memcmp(pkg->body, "push", 4) == 0);
        c->pushes++;
        return;
    }
    CHECK_EQ(pkg->pkg_type, RPC_PKG_TYPE_REPLY);
    if (pkg->command == CMD_DIRECT) {
        CHECK_EQ(pkg->sequence, 1);
        CHECK_EQ(pkg->body_size, 6);
        CHECK(memcmp(pkg->body, "direct", 6) == 0);
        c->id = pkg->req_id;
        c->direct++;
        return;
    }
    CHECK_EQ(pkg->command, CMD_LATER);
    CHECK_EQ(pkg->body_size, pkg->sequence == 2 ? 10 : BIG);
    for (uint32_t i = 0; i < pkg->body_size; ++i)
        CHECK_EQ(((unsigned char *)pkg->body)[i], filler(pkg->sequence, i));
    if (pkg->sequence == 2) {
        c->small++;
    } else {
        c->big++;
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

/* run the loop until cond holds, 20 seconds at most */
# define WAIT(cond) do { \
    for (int _i = 0; _i < 1000 && !(cond); ++_i) \
        ut_run_for(0.02); \
    CHECK(cond); \
} while (0)

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    main_thread = pthread_self();

    nw_exe_type et;
    memset(&et, 0, sizeof(et));
    et.on_task = on_task;
    exe = nw_exe_create(NULL, &et, NULL);
    CHECK(exe != NULL);

    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    rpc_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_pkg_size = 4096;
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.thread_count = THREADS;
    rpc_svr_type st;
    memset(&st, 0, sizeof(st));
    st.on_recv_pkg = svr_on_recv_pkg;
    st.on_close = svr_on_close;
    st.on_thread_start = svr_on_thread_start;
    st.on_thread_stop = svr_on_thread_stop;
    st.on_hub_post = svr_on_hub_post;
    /* a worker that can't start: no server */
    fail_start = true;
    CHECK(rpc_svr_create(&cfg, &st, &thread_starts) == NULL);
    fail_start = false;
    __atomic_store_n(&thread_starts, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&thread_stops, 0, __ATOMIC_SEQ_CST);
    svr = rpc_svr_create(&cfg, &st, &thread_starts);
    CHECK(svr != NULL);
    CHECK_EQ(GET(thread_starts), THREADS);
    CHECK(svr->hub != NULL && svr->raw_svr == NULL);
    CHECK_EQ(rpc_svr_start(svr), 0);

    char addr_str[64];
    snprintf(addr_str, sizeof(addr_str), "tcp@127.0.0.1:%d", ut_svr_port(svr->hub->acceptor, 0));
    rpc_clt_cfg ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    /* the answers are bigger than the requests */
    ccfg.max_pkg_size = RPC_PKG_HEAD_SIZE + BIG;
    nw_addr addr;
    CHECK_EQ(nw_sock_addr_parse(addr_str, &addr, &ccfg.sock_type), 0);
    ccfg.name = "test";
    ccfg.addr_count = 1;
    ccfg.addrs = &addr;
    rpc_clt_type ct;
    memset(&ct, 0, sizeof(ct));
    ct.on_recv_pkg = clt_on_recv_pkg;
    ct.on_connect = clt_on_connect;
    ct.on_close = clt_on_close;
    for (int i = 0; i < CLIENTS; ++i) {
        clients[i].clt = rpc_clt_create(&ccfg, &ct, NULL);
        CHECK(clients[i].clt != NULL);
        CHECK_EQ(rpc_clt_start(clients[i].clt), 0);
    }

    /* one answer from the worker, two from the exe, for each */
    WAIT(SUM(direct) == CLIENTS && SUM(small) == CLIENTS && SUM(big) == CLIENTS);

    /* from the thread that created the server, to each by its id */
    rpc_pkg push;
    memset(&push, 0, sizeof(push));
    push.command = CMD_PUSH;
    push.pkg_type = RPC_PKG_TYPE_PUSH;
    push.body = "push";
    push.body_size = 4;
    for (int i = 0; i < CLIENTS; ++i) {
        CHECK(clients[i].id != 0);
        CHECK_EQ(rpc_svr_send(svr, clients[i].id, &push), 0);
    }
    /* nobody has this one: it is queued for its worker, and dropped there */
    CHECK_EQ(rpc_svr_send(svr, clients[0].id + 1000000, &push), 0);
    /* too big to be a packet */
    rpc_pkg huge = push;
    huge.body_size = 0xFFFFFFF0u;
    CHECK_EQ(rpc_svr_send(svr, clients[0].id, &huge), -1);
    WAIT(SUM(pushes) == CLIENTS);
    for (int i = 0; i < CLIENTS; ++i)
        CHECK_EQ(clients[i].pushes, 1);

    /* the same with a packet put together in a buffer of the sender */
    char wire[RPC_PKG_HEAD_SIZE + 4];
    memcpy(wire + RPC_PKG_HEAD_SIZE, "push", 4);
    push.body = wire + RPC_PKG_HEAD_SIZE;
    CHECK_EQ(rpc_pack_head(&push, wire), 0);
    for (int i = 0; i < CLIENTS; ++i)
        CHECK_EQ(rpc_svr_send_raw(svr, clients[i].id, wire, sizeof(wire)), 0);
    WAIT(SUM(pushes) == 2 * CLIENTS);
    for (int i = 0; i < CLIENTS; ++i)
        CHECK_EQ(clients[i].pushes, 2);

    /* longer than RPC_HEARTBEAT_TIMEOUT: the workers answer the heartbeats */
    ut_run_for(RPC_HEARTBEAT_TIMEOUT + 1.0);
    CHECK_EQ(SUM(closes), 0);
    CHECK_EQ(GET(svr_closes), 0);
    CHECK_EQ(SUM(pushes), 2 * CLIENTS);
    for (int i = 0; i < CLIENTS; ++i)
        CHECK(rpc_clt_connected(clients[i].clt));

    /* closed by the server, from the callback of its worker */
    request(&clients[0], CMD_CLOSE, 9, 0);
    WAIT(clients[0].closes == 1 && GET(svr_closes) == 1);
    CHECK_EQ(SUM(closes), 1);
    /* and by id from a thread that has none of the connections: the
     * close goes to the worker of the connection */
    CHECK_EQ(rpc_svr_close(svr, clients[1].id), 0);
    WAIT(clients[1].closes == 1 && GET(svr_closes) == 2);
    CHECK_EQ(SUM(closes), 2);

    /* a post reaches svr_on_hub_post once on every worker */
    CHECK_EQ(nw_hub_post(svr->hub, "posted", 7), 0);
    WAIT(GET(posts) == THREADS);

    /* the exe answers through the server and the server adds to the exe:
     * stop the exe, release the server, release the exe */
    nw_exe_stop(exe);
    for (int i = 0; i < CLIENTS; ++i)
        rpc_clt_release(clients[i].clt);
    rpc_svr_release(svr);
    CHECK_EQ(GET(thread_stops), THREADS);
    nw_exe_release(exe);
    CHECK_EQ(GET(wrong), 0);
    nw_loop_release();
    return 0;
}
