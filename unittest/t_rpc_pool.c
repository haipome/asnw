/*
 * rpc_pool: every request is told its reply, or that none came, once. Replies
 * in any order, a timeout and the late reply after it, a connection that
 * breaks with requests on it and beside it, the same key on the same
 * connection, no connection at all, too many requests, calls from inside a
 * callback, and a release with requests on their way. And every connection is
 * told when it is up and when it is over, idle or not.
 */
# include "common.h"
# include "ut_rpc_svr.h"
# include "ut_rpc_pool.h"

/* what the server does with a request */
enum {
    ECHO = 1,       /* a push, then the reply */
    HOLD,           /* kept until a FLUSH */
    FLUSH,          /* reply to what is kept, the last one first, then to this */
    CROSS,          /* reply on another connection than it came on */
    HANG_UP,        /* close the connection */
};

typedef struct held {
    uint64_t id;
    rpc_pkg pkg;
    char body[32];
} held;

static rpc_svr *svr;
static char svr_addr[64];
static held kept[16];
static int kept_count;
/* the connections, and the one of each ECHO in the order they came */
static uint64_t conn_ids[16];
static int conn_count;
static uint64_t echo_from[256];
static uint64_t echo_req[256];
static int echo_count;

static void reply_to(uint64_t id, rpc_pkg *pkg, const char *body, uint32_t size)
{
    rpc_pkg reply = *pkg;
    reply.pkg_type = RPC_PKG_TYPE_REPLY;
    reply.result = pkg->command * 10;
    reply.ext_size = 0;
    reply.body = (void *)body;
    reply.body_size = size;
    CHECK_EQ(rpc_svr_send(svr, id, &reply), 0);
}

static void svr_on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    CHECK_EQ(pkg->pkg_type, RPC_PKG_TYPE_REQUEST);
    CHECK(pkg->sequence != 0);
    switch (pkg->command) {
    case ECHO: {
        echo_from[echo_count] = ses->id;
        echo_req[echo_count++] = pkg->req_id;
        rpc_pkg push = *pkg;
        push.pkg_type = RPC_PKG_TYPE_PUSH;
        CHECK_EQ(rpc_send(ses, &push), 0);
        reply_to(ses->id, pkg, pkg->body, pkg->body_size);
        break;
    }
    case HOLD: {
        held *h = &kept[kept_count++];
        h->id = ses->id;
        h->pkg = *pkg;
        CHECK(pkg->body_size < sizeof(h->body));
        memcpy(h->body, pkg->body, pkg->body_size);
        break;
    }
    case FLUSH:
        while (kept_count > 0) {
            held *h = &kept[--kept_count];
            reply_to(h->id, &h->pkg, h->body, h->pkg.body_size);
        }
        reply_to(ses->id, pkg, NULL, 0);
        break;
    case CROSS:
        reply_to(ses->id == conn_ids[0] ? conn_ids[1] : conn_ids[0], pkg, NULL, 0);
        break;
    case HANG_UP:
        nw_svr_close(ses->svr, ses);
        break;
    }
}

static void svr_on_open(nw_ses *ses)
{
    conn_ids[conn_count++] = ses->id;
}

/* what was kept of it can't be answered any more */
static void svr_on_close(nw_ses *ses)
{
    int left = 0;
    for (int i = 0; i < kept_count; ++i) {
        if (kept[i].id != ses->id)
            kept[left++] = kept[i];
    }
    kept_count = left;
}

static void server_start(void)
{
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    rpc_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 4096;
    rpc_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_recv_pkg = svr_on_recv_pkg;
    type.on_open = svr_on_open;
    type.on_close = svr_on_close;
    svr = rpc_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(rpc_svr_start(svr), 0);
    snprintf(svr_addr, sizeof(svr_addr), "tcp@127.0.0.1:%d", ut_svr_port(svr->raw_svr, 0));
    conn_count = kept_count = echo_count = 0;
}

/* what on_done and on_error were told */
static int done[4];
static int errors;
static double done_longest;

static void on_done(rpc_pool *pool, uint32_t command, rpc_pool_status status, double seconds)
{
    CHECK(strcmp(pool->name, "service") == 0);
    CHECK(command >= ECHO && command <= HANG_UP);
    done[status]++;
    if (seconds > done_longest)
        done_longest = seconds;
}

static void on_error(rpc_pool *pool, const char *message)
{
    CHECK(strcmp(pool->name, "service") == 0 && message[0] != 0);
    errors++;
}

/* what on_connect and on_close were told */
static int connects, closes, close_turn;
static int turns;
static uint32_t up(rpc_pool *pool);

static void on_connect(rpc_pool *pool, nw_ses *ses)
{
    CHECK(strcmp(pool->name, "service") == 0);
    CHECK(strcmp(nw_sock_human_addr(&ses->peer_addr), strchr(svr_addr, '@') + 1) == 0);
    connects++;
    /* it is one of those that are up */
    CHECK_EQ(up(pool), (uint32_t)(connects - closes));
}

static void on_close(rpc_pool *pool, nw_ses *ses)
{
    CHECK(strcmp(nw_sock_human_addr(&ses->peer_addr), strchr(svr_addr, '@') + 1) == 0);
    closes++;
    close_turn = ++turns;
    CHECK_EQ(up(pool), (uint32_t)(connects - closes));
}

static rpc_pool *pool_new(uint32_t size, double timeout, uint32_t max_pending)
{
    nw_addr addr;
    char name[] = "service";
    rpc_pool_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.clt.name = name;
    cfg.clt.addr_count = 1;
    cfg.clt.addrs = &addr;
    cfg.clt.max_pkg_size = 4096;
    CHECK_EQ(nw_sock_addr_parse(svr_addr, &addr, &cfg.clt.sock_type), 0);
    cfg.size = size;
    cfg.timeout = timeout;
    cfg.max_pending = max_pending;
    cfg.on_done = on_done;
    cfg.on_error = on_error;
    cfg.on_connect = on_connect;
    cfg.on_close = on_close;
    connects = closes = 0;
    memset(done, 0, sizeof(done));
    errors = 0;
    done_longest = 0;
    rpc_pool *pool = rpc_pool_create(&cfg);
    CHECK(pool != NULL);
    /* all of it is copied */
    memset(name, 0, sizeof(name));
    memset(&addr, 0, sizeof(addr));
    memset(&cfg, 0, sizeof(cfg));
    return pool;
}

static uint32_t up(rpc_pool *pool)
{
    rpc_pool_stats stats;
    rpc_pool_get_stats(pool, &stats);
    return stats.up;
}

static uint32_t pending(rpc_pool *pool)
{
    rpc_pool_stats stats;
    rpc_pool_get_stats(pool, &stats);
    return stats.pending;
}

# define WAIT(cond) do { \
    for (int _i = 0; _i < 500 && !(cond); ++_i) \
        ut_run_for(0.01); \
    CHECK(cond); \
} while (0)

/* what a callback saw */
typedef struct seen {
    int count;
    rpc_pool_status status;
    uint32_t result;
    char body[32];
    /* its place among the callbacks */
    int turn;
    /* call this from inside the callback, for `again` */
    rpc_pool *pool;
    uint32_t command;
    int ret;
    struct seen *again;
} seen;

static bool in_call;

static int call(rpc_pool *pool, uint64_t key, uint32_t command, const char *body, seen *s);

static void on_reply(rpc_pool_reply *reply, void *privdata)
{
    seen *s = privdata;
    CHECK(!in_call);
    s->count++;
    s->status = reply->status;
    s->turn = ++turns;
    CHECK((reply->status == RPC_POOL_OK) == (reply->pkg != NULL));
    CHECK((reply->status == RPC_POOL_OK) == (reply->message[0] == 0));
    if (reply->pkg) {
        CHECK_EQ(reply->pkg->pkg_type, RPC_PKG_TYPE_REPLY);
        s->result = reply->pkg->result;
        snprintf(s->body, sizeof(s->body), "%.*s", (int)reply->pkg->body_size, (char *)reply->pkg->body);
    }
    if (s->again)
        s->ret = call(s->pool, 0, s->command, "again", s->again);
}

static int call(rpc_pool *pool, uint64_t key, uint32_t command, const char *body, seen *s)
{
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = command;
    pkg.req_id = key;
    pkg.body = (void *)body;
    pkg.body_size = strlen(body);
    rpc_pkg before = pkg;
    bool nested = in_call;
    in_call = true;
    int ret = rpc_pool_call(pool, key, &pkg, on_reply, s);
    in_call = nested;
    CHECK(memcmp(&before, &pkg, sizeof(pkg)) == 0);
    return ret;
}

static void test_replies(void)
{
    server_start();
    rpc_pool *pool = pool_new(1, 5, 0);
    seen a[4];
    memset(a, 0, sizeof(a));
    /* not connected yet: refused, nothing waits for it */
    CHECK_EQ(call(pool, 0, ECHO, "early", &a[0]), -1);
    WAIT(up(pool) == 1);
    CHECK_EQ(a[0].count, 0);

    CHECK_EQ(call(pool, 0, ECHO, "hello", &a[0]), 0);
    CHECK_EQ(pending(pool), 1);
    WAIT(a[0].count == 1);
    CHECK_EQ(a[0].status, RPC_POOL_OK);
    CHECK_EQ(a[0].result, ECHO * 10);
    CHECK(strcmp(a[0].body, "hello") == 0);

    /* the replies come the other way round: each to its own */
    memset(a, 0, sizeof(a));
    CHECK_EQ(call(pool, 0, HOLD, "one", &a[0]), 0);
    CHECK_EQ(call(pool, 0, HOLD, "two", &a[1]), 0);
    CHECK_EQ(call(pool, 0, HOLD, "three", &a[2]), 0);
    CHECK_EQ(call(pool, 0, FLUSH, "", &a[3]), 0);
    CHECK_EQ(pending(pool), 4);
    WAIT(a[3].count == 1);
    CHECK(strcmp(a[0].body, "one") == 0 && strcmp(a[1].body, "two") == 0 && strcmp(a[2].body, "three") == 0);
    CHECK(a[2].turn < a[1].turn && a[1].turn < a[0].turn && a[0].turn < a[3].turn);
    CHECK_EQ(a[0].count + a[1].count + a[2].count, 3);
    CHECK_EQ(pending(pool), 0);

    /* a request from inside the callback of one */
    seen again;
    memset(&again, 0, sizeof(again));
    memset(a, 0, sizeof(a));
    a[0].pool = pool;
    a[0].command = ECHO;
    a[0].again = &again;
    CHECK_EQ(call(pool, 0, ECHO, "first", &a[0]), 0);
    WAIT(again.count == 1);
    CHECK_EQ(a[0].ret, 0);
    CHECK(strcmp(again.body, "again") == 0);
    CHECK_EQ(done[RPC_POOL_OK], 7);
    CHECK_EQ(errors, 0);

    /* the command of the heartbeat is none for a request */
    CHECK_EQ(call(pool, 0, RPC_CMD_HEARTBEAT, "", &a[0]), -1);
    rpc_pool_release(pool);
    rpc_svr_release(svr);
}

static void test_timeout(void)
{
    server_start();
    rpc_pool *pool = pool_new(1, 0.3, 0);
    WAIT(up(pool) == 1);
    seen a, b, again;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    memset(&again, 0, sizeof(again));
    /* another one from inside the callback of the timeout */
    a.pool = pool;
    a.command = ECHO;
    a.again = &again;
    CHECK_EQ(call(pool, 0, HOLD, "late", &a), 0);
    ut_run_for(0.15);
    CHECK_EQ(a.count, 0);
    WAIT(a.count == 1);
    CHECK_EQ(a.status, RPC_POOL_TIMEOUT);
    WAIT(again.count == 1);
    CHECK_EQ(again.status, RPC_POOL_OK);
    /* the reply after the timeout is dropped, the connection goes on */
    CHECK_EQ(call(pool, 0, FLUSH, "", &b), 0);
    WAIT(b.count == 1);
    CHECK_EQ(b.status, RPC_POOL_OK);
    CHECK_EQ(a.count, 1);
    CHECK_EQ(conn_count, 1);
    CHECK_EQ(errors, 0);
    CHECK_EQ(done[RPC_POOL_TIMEOUT], 1);
    CHECK(done_longest > 0.25 && done_longest < 0.6);
    rpc_pool_release(pool);
    rpc_svr_release(svr);
}

static void test_keys(void)
{
    server_start();
    rpc_pool *pool = pool_new(3, 0.3, 0);
    WAIT(up(pool) == 3);
    seen a[60];
    memset(a, 0, sizeof(a));
    /* two users at a time: each on one connection, in the order sent */
    for (int i = 0; i < 40; ++i)
        CHECK_EQ(call(pool, i % 2 ? 7 : 8, ECHO, "", &a[i]), 0);
    WAIT(echo_count == 40);
    uint64_t of[2] = { 0, 0 };
    for (int i = 0; i < 40; ++i) {
        uint64_t *id = &of[echo_req[i] == 7];
        CHECK(*id == 0 || *id == echo_from[i]);
        *id = echo_from[i];
    }
    CHECK(of[0] != of[1]);
    /* without a key each has its turn */
    echo_count = 0;
    for (int i = 40; i < 55; ++i)
        CHECK_EQ(call(pool, 0, ECHO, "", &a[i]), 0);
    WAIT(echo_count == 15);
    for (int k = 0; k < 3; ++k) {
        int count = 0;
        for (int i = 0; i < 15; ++i)
            count += echo_from[i] == conn_ids[k];
        CHECK_EQ(count, 5);
    }
    WAIT(pending(pool) == 0);
    for (int i = 0; i < 55; ++i)
        CHECK(a[i].count == 1 && a[i].status == RPC_POOL_OK);
    rpc_pool_release(pool);
    rpc_svr_release(svr);

    /* a reply that comes on another connection is not one */
    server_start();
    pool = pool_new(2, 0.3, 0);
    WAIT(up(pool) == 2 && conn_count == 2);
    memset(a, 0, sizeof(a));
    CHECK_EQ(call(pool, 0, CROSS, "", &a[0]), 0);
    WAIT(a[0].count == 1);
    CHECK_EQ(a[0].status, RPC_POOL_TIMEOUT);
    rpc_pool_release(pool);
    rpc_svr_release(svr);
}

static void test_connection_lost(void)
{
    server_start();
    rpc_pool *pool = pool_new(2, 5, 0);
    WAIT(up(pool) == 2);
    seen a, b, c, other, flush, again;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    memset(&c, 0, sizeof(c));
    memset(&other, 0, sizeof(other));
    memset(&flush, 0, sizeof(flush));
    memset(&again, 0, sizeof(again));
    /* what one that is lost asks for again goes on the other connection */
    a.pool = pool;
    a.command = ECHO;
    a.again = &again;
    CHECK_EQ(call(pool, 2, HOLD, "a", &a), 0);
    CHECK_EQ(call(pool, 2, HOLD, "b", &b), 0);
    CHECK_EQ(call(pool, 1, HOLD, "other", &other), 0);
    CHECK_EQ(call(pool, 2, HANG_UP, "", &c), 0);
    WAIT(c.count == 1);
    CHECK_EQ(a.status, RPC_POOL_CONN_LOST);
    CHECK_EQ(b.status, RPC_POOL_CONN_LOST);
    CHECK_EQ(c.status, RPC_POOL_CONN_LOST);
    CHECK(a.count == 1 && b.count == 1);
    CHECK(a.turn < b.turn && b.turn < c.turn);
    /* the connection first, then what was on it */
    CHECK(connects == 2 && closes == 1);
    CHECK(close_turn < a.turn);
    CHECK_EQ(a.ret, 0);
    WAIT(again.count == 1);
    CHECK_EQ(again.status, RPC_POOL_OK);
    CHECK_EQ(other.count, 0);
    /* the key of the one that is down goes on the other as well */
    CHECK_EQ(up(pool), 1);
    CHECK_EQ(kept_count, 1);
    CHECK_EQ(call(pool, 2, FLUSH, "", &flush), 0);
    WAIT(flush.count == 1 && other.count == 1);
    CHECK_EQ(other.status, RPC_POOL_OK);
    CHECK(strcmp(other.body, "other") == 0);
    CHECK_EQ(done[RPC_POOL_CONN_LOST], 3);
    /* and it is connected again */
    WAIT(up(pool) == 2);
    CHECK(connects == 3 && closes == 1);

    /* no server any more: refused at once, and said */
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.pool = pool;
    a.command = ECHO;
    a.again = &b;
    CHECK_EQ(call(pool, 0, HOLD, "", &a), 0);
    ut_run_for(0.05);
    rpc_svr_release(svr);
    WAIT(up(pool) == 0);
    WAIT(a.count == 1);
    CHECK_EQ(a.status, RPC_POOL_CONN_LOST);
    memset(&b, 0, sizeof(b));
    CHECK_EQ(call(pool, 0, ECHO, "", &b), -1);
    CHECK_EQ(call(pool, 5, ECHO, "", &b), -1);
    WAIT(errors > 0);
    CHECK_EQ(b.count, 0);
    CHECK_EQ(pending(pool), 0);
    rpc_pool_release(pool);
}

static void test_connect_and_close_told(void)
{
    server_start();
    rpc_pool *pool = pool_new(2, 5, 0);
    CHECK_EQ(connects, 0);
    WAIT(connects == 2);
    CHECK_EQ(closes, 0);
    /* closed with nothing on it: told all the same. it is no error */
    ut_run_for(1.1);
    CHECK_EQ(rpc_svr_close(svr, conn_ids[0]), 0);
    WAIT(closes == 1);
    WAIT(connects == 3);
    CHECK_EQ(errors, 0);
    CHECK_EQ(done[RPC_POOL_CONN_LOST], 0);
    /* not for a release, which the program knows of */
    rpc_pool_release(pool);
    CHECK_EQ(closes, 1);
    rpc_svr_release(svr);

    /* no server: an error, and no connection */
    pool = pool_new(1, 5, 0);
    WAIT(errors > 0);
    CHECK_EQ(connects, 0);
    CHECK_EQ(closes, 0);
    rpc_pool_release(pool);
}

static void test_limit_and_release(void)
{
    server_start();
    rpc_pool *pool = pool_new(2, 5, 3);
    WAIT(up(pool) == 2);
    seen a[4], again;
    memset(a, 0, sizeof(a));
    memset(&again, 0, sizeof(again));
    a[0].pool = pool;
    a[0].command = ECHO;
    a[0].again = &again;
    a[0].ret = 1;
    for (int i = 0; i < 3; ++i)
        CHECK_EQ(call(pool, 0, HOLD, "", &a[i]), 0);
    CHECK_EQ(call(pool, 0, HOLD, "", &a[3]), -1);
    ut_run_for(0.05);
    CHECK_EQ(kept_count, 3);
    /* released with three on their way: each told, and no new one taken */
    rpc_pool_release(pool);
    for (int i = 0; i < 3; ++i) {
        CHECK_EQ(a[i].count, 1);
        CHECK_EQ(a[i].status, RPC_POOL_SHUTDOWN);
    }
    CHECK_EQ(a[3].count, 0);
    CHECK_EQ(a[0].ret, -1);
    CHECK_EQ(again.count, 0);
    CHECK_EQ(done[RPC_POOL_SHUTDOWN], 3);
    ut_run_for(0.05);
    CHECK_EQ(svr->raw_svr->ses_count, 0);
    rpc_svr_release(svr);

    /* a cfg that rpc_clt refuses */
    rpc_pool_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    CHECK(rpc_pool_create(&cfg) == NULL);
    cfg.clt.name = "service";
    CHECK(rpc_pool_create(&cfg) == NULL);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    nw_loop_init();
    test_replies();
    test_timeout();
    test_keys();
    test_connection_lost();
    test_connect_and_close_told();
    test_limit_and_release();
    nw_loop_release();
    return 0;
}
