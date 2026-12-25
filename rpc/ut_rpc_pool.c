/*
 * ut_rpc pool, see ut_rpc_pool.h.
 */

# include <stdlib.h>
# include <string.h>

# include "ut_rpc_pool.h"

# define DEFAULT_SIZE        1
# define DEFAULT_MAX_PENDING 100000
# define DEFAULT_TIMEOUT     5.0

/* a request without a reply, the data of an entry of pool->pending */
typedef struct request {
    /* the others on its connection, oldest first */
    struct request *prev;
    struct request *next;
    struct rpc_pool_conn *conn;
    /* its id is the sequence */
    nw_state_entry *entry;
    uint32_t command;
    /* nw_loop_monotonic() when it was sent */
    double start;
    rpc_pool_callback callback;
    void *privdata;
} request;

typedef struct rpc_pool_conn {
    rpc_pool *pool;
    rpc_clt *clt;
    /* what was sent on it and has no reply */
    request *head;
    request *tail;
    /* in its on_close, where rpc_clt_connected still says yes */
    bool closing;
} conn;


static void request_link(conn *c, request *r)
{
    r->conn = c;
    r->prev = c->tail;
    if (c->tail)
        c->tail->next = r;
    else
        c->head = r;
    c->tail = r;
}

static void request_unlink(request *r)
{
    conn *c = r->conn;
    if (r->prev)
        r->prev->next = r->next;
    else
        c->head = r->next;
    if (r->next)
        r->next->prev = r->prev;
    else
        c->tail = r->prev;
}

/* taken off first: the callback may send another request. in_table: false
 * from the timeout, when nw_state has taken the entry out already and its id
 * may be in use again */
static void request_end(request *r, rpc_pool_status status, rpc_pkg *pkg, const char *message, bool in_table)
{
    rpc_pool *pool = r->conn->pool;
    request done = *r;
    request_unlink(r);
    if (in_table)
        nw_state_del(pool->pending, done.entry->id);

    if (pool->cfg.on_done)
        pool->cfg.on_done(pool, done.command, status, nw_loop_monotonic() - done.start);
    rpc_pool_reply reply = { .status = status, .pkg = pkg, .message = message };
    done.callback(&reply, done.privdata);
}

static void on_request_timeout(nw_state_entry *entry)
{
    request_end(entry->data, RPC_POOL_TIMEOUT, NULL, "no reply in time", false);
}

/* all that was sent on a connection */
static void conn_end_requests(conn *c, rpc_pool_status status, const char *message)
{
    while (c->head)
        request_end(c->head, status, NULL, message, true);
}

/*
 * what the rpc_clt of a connection says
 */

static void on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    conn *c = rpc_clt_of(ses)->privdata;
    if (pkg->pkg_type != RPC_PKG_TYPE_REPLY)
        return;
    /* none: it came after the timeout */
    nw_state_entry *entry = nw_state_get(c->pool->pending, pkg->sequence);
    if (entry == NULL)
        return;
    request *r = entry->data;
    if (r->conn != c)
        return;
    request_end(r, RPC_POOL_OK, pkg, "", true);
}

static void on_connect(nw_ses *ses, bool result)
{
    conn *c = rpc_clt_of(ses)->privdata;
    if (result && c->pool->cfg.on_connect && ses->sock_type != SOCK_DGRAM)
        c->pool->cfg.on_connect(c->pool, ses);
}

static void on_close(nw_ses *ses)
{
    conn *c = rpc_clt_of(ses)->privdata;
    c->closing = true;
    if (c->pool->cfg.on_close && ses->sock_type != SOCK_DGRAM)
        c->pool->cfg.on_close(c->pool, ses);
    conn_end_requests(c, RPC_POOL_CONN_LOST, "connection lost");
    c->closing = false;
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    conn *c = rpc_clt_of(ses)->privdata;
    if (c->pool->cfg.on_error)
        c->pool->cfg.on_error(c->pool, msg);
}

static bool conn_up(conn *c)
{
    return !c->closing && rpc_clt_connected(c->clt);
}

/* the connection for key, or the next one that is up; NULL if none is */
static conn *conn_pick(rpc_pool *pool, uint64_t key)
{
    uint32_t size = pool->cfg.size;
    uint32_t first = key ? key % size : pool->next;
    for (uint32_t i = 0; i < size; ++i) {
        uint32_t at = ((uint64_t)first + i) % size;
        if (!conn_up(&pool->conns[at]))
            continue;
        if (key == 0)
            pool->next = (at + 1) % size;
        return &pool->conns[at];
    }
    return NULL;
}

/*
 * the pool
 */

/* also for one that rpc_pool_create could not finish */
static void pool_free(rpc_pool *pool)
{
    for (uint32_t i = 0; pool->conns && i < pool->cfg.size; ++i) {
        if (pool->conns[i].clt)
            rpc_clt_release(pool->conns[i].clt);
    }
    free(pool->conns);
    if (pool->pending)
        nw_state_release(pool->pending);
    free(pool->name);
    free(pool);
}

rpc_pool *rpc_pool_create(rpc_pool_cfg *cfg)
{
    if (cfg->clt.name == NULL)
        return NULL;
    rpc_pool *pool = calloc(1, sizeof(rpc_pool));
    if (pool == NULL)
        return NULL;
    pool->cfg = *cfg;
    pool->cfg.clt.name = NULL;
    pool->cfg.clt.addrs = NULL;
    if (pool->cfg.size == 0)
        pool->cfg.size = DEFAULT_SIZE;
    if (pool->cfg.max_pending == 0)
        pool->cfg.max_pending = DEFAULT_MAX_PENDING;
    if (pool->cfg.timeout <= 0)
        pool->cfg.timeout = DEFAULT_TIMEOUT;

    nw_state_type state_type;
    memset(&state_type, 0, sizeof(state_type));
    state_type.on_timeout = on_request_timeout;
    pool->name = strdup(cfg->clt.name);
    pool->conns = calloc(pool->cfg.size, sizeof(conn));
    pool->pending = nw_state_create(&state_type, sizeof(request));
    if (pool->name == NULL || pool->conns == NULL || pool->pending == NULL) {
        pool_free(pool);
        return NULL;
    }

    rpc_clt_type type;
    memset(&type, 0, sizeof(type));
    type.on_recv_pkg = on_recv_pkg;
    type.on_connect = on_connect;
    type.on_close = on_close;
    type.on_error_msg = on_error_msg;
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        conn *c = &pool->conns[i];
        c->pool = pool;
        c->clt = rpc_clt_create(&cfg->clt, &type, c);
        if (c->clt == NULL) {
            pool_free(pool);
            return NULL;
        }
    }
    /* what fails here is told from the loop, and tried again */
    for (uint32_t i = 0; i < pool->cfg.size; ++i)
        rpc_clt_start(pool->conns[i].clt);
    return pool;
}

int rpc_pool_call(rpc_pool *pool, uint64_t key, rpc_pkg *pkg, rpc_pool_callback callback, void *privdata)
{
    /* the reply of a heartbeat never comes here */
    if (pool->releasing || pkg->command == RPC_CMD_HEARTBEAT)
        return -1;
    if (nw_state_count(pool->pending) >= pool->cfg.max_pending)
        return -1;
    conn *c = conn_pick(pool, key);
    if (c == NULL)
        return -1;
    nw_state_entry *entry = nw_state_add(pool->pending, pool->cfg.timeout, 0);
    if (entry == NULL)
        return -1;

    rpc_pkg out = *pkg;
    out.pkg_type = RPC_PKG_TYPE_REQUEST;
    out.sequence = entry->id;
    if (rpc_clt_send(c->clt, &out) < 0) {
        /* no whole packet has left: the server has not got it */
        nw_state_del(pool->pending, entry->id);
        return -1;
    }

    request *r = entry->data;
    r->entry = entry;
    r->command = pkg->command;
    r->start = nw_loop_monotonic();
    r->callback = callback;
    r->privdata = privdata;
    request_link(c, r);
    return 0;
}

void rpc_pool_get_stats(rpc_pool *pool, rpc_pool_stats *stats)
{
    stats->size = pool->cfg.size;
    stats->up = 0;
    for (uint32_t i = 0; i < pool->cfg.size; ++i)
        stats->up += conn_up(&pool->conns[i]);
    stats->pending = nw_state_count(pool->pending);
}

void rpc_pool_release(rpc_pool *pool)
{
    pool->releasing = true;
    for (uint32_t i = 0; i < pool->cfg.size; ++i)
        conn_end_requests(&pool->conns[i], RPC_POOL_SHUTDOWN, "shutting down");
    pool_free(pool);
}
