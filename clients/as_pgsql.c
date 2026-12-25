/*
 * PostgreSQL client on the loop, see as_pgsql.h.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <stdbool.h>
# include <arpa/inet.h>

# include "nw_loop.h"
# include "nw_timer.h"
# include "nw_dns.h"
# include "as_pgsql.h"

# define DEFAULT_SIZE        4
# define DEFAULT_MAX_WAITING 10000
# define DEFAULT_TIMEOUT     10.0
# define DEFAULT_RETRY       1.0
/* the protocol counts them in 16 bits. libpq refuses more, which would look
 * like a connection that broke */
# define MAX_PARAMS          65535

/* DOWN: broken, tried again later. START: closed on purpose, connected again
 * in the next turn of the loop, so up as far as the pool goes */
enum { DOWN, START, RESOLVING, CONNECTING, IDLE, BUSY };
enum { QUERY, ACQUIRE };

/* a query, or an acquire, that waits or is on a connection */
typedef struct as_pgsql_request {
    struct as_pgsql_request *next;
    int kind;
    char *sql;
    int nparams;
    char **params;
    as_pgsql_callback callback;
    as_pgsql_acquire_callback acquire;
    void *privdata;
    /* nw_loop_monotonic() when it was asked for, by when it times out */
    double start;
    double deadline;
} request;



static void conn_connect(as_pgsql_conn *c);
static void conn_next(as_pgsql_conn *c);

/*
 * requests
 */

static void request_free(request *q)
{
    for (int i = 0; i < q->nparams; ++i)
        free(q->params[i]);
    free(q->params);
    free(q->sql);
    free(q);
}

static request *request_new(as_pgsql_pool *pool, const char *sql, int nparams, const char *const *params)
{
    request *q = calloc(1, sizeof(request));
    if (q == NULL)
        return NULL;
    q->kind = QUERY;
    q->start = nw_loop_monotonic();
    q->deadline = q->start + pool->cfg.timeout;
    if (sql == NULL)
        return q;
    q->sql = strdup(sql);
    q->params = calloc(nparams > 0 ? nparams : 1, sizeof(char *));
    bool ok = q->sql && q->params;
    for (int i = 0; ok && i < nparams; ++i) {
        q->nparams = i + 1;
        if (params[i]) {
            q->params[i] = strdup(params[i]);
            ok = q->params[i] != NULL;
        }
    }
    if (!ok) {
        request_free(q);
        return NULL;
    }
    return q;
}

/* the callback of a request, and the request is gone */
static void request_answer(as_pgsql_pool *pool, request *q, as_pgsql_status status, PGresult *res,
        const char *sqlstate, const char *message)
{
    if (q->kind == QUERY && pool->cfg.on_done)
        pool->cfg.on_done(status, nw_loop_monotonic() - q->start, q->sql, message ? message : "");
    if (q->kind == ACQUIRE) {
        q->acquire(NULL, message, q->privdata);
    } else {
        as_pgsql_reply reply = { status, res, sqlstate ? sqlstate : "", message ? message : "" };
        q->callback(&reply, q->privdata);
    }
    request_free(q);
}

static void queue_push(as_pgsql_pool *pool, request *q)
{
    q->next = NULL;
    if (pool->queue.tail)
        pool->queue.tail->next = q;
    else
        pool->queue.head = q;
    pool->queue.tail = q;
    pool->queue.waiting++;
}

static request *queue_pop(as_pgsql_pool *pool)
{
    request *q = pool->queue.head;
    if (q) {
        pool->queue.head = q->next;
        if (pool->queue.head == NULL)
            pool->queue.tail = NULL;
        pool->queue.waiting--;
    }
    return q;
}

/* all that waits, told: taken off first, as the callbacks may queue again */
static void fail_waiting(as_pgsql_pool *pool, as_pgsql_status status, const char *message)
{
    request *q = pool->queue.head;
    pool->queue.head = pool->queue.tail = NULL;
    pool->queue.waiting = 0;
    while (q) {
        request *next = q->next;
        request_answer(pool, q, status, NULL, NULL, message);
        q = next;
    }
}

/* a connection is up, or on its way up */
static bool pool_up(as_pgsql_pool *pool)
{
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        if (pool->conns[i].state != DOWN)
            return true;
    }
    return false;
}

/* the requests that waited too long, every tick */
static void on_tick(nw_timer *timer, void *privdata)
{
    as_pgsql_pool *pool = privdata;
    double now = nw_loop_monotonic();
    request *expired = NULL, **tail = &expired;
    request **slot = &pool->queue.head;
    pool->queue.tail = NULL;
    while (*slot) {
        request *q = *slot;
        if (q->deadline <= now) {
            *slot = q->next;
            pool->queue.waiting--;
            q->next = NULL;
            *tail = q;
            tail = &q->next;
        } else {
            pool->queue.tail = q;
            slot = &q->next;
        }
    }
    while (expired) {
        request *next = expired->next;
        request_answer(pool, expired, AS_PGSQL_TIMEOUT, NULL, NULL, "waited too long for a connection");
        expired = next;
    }
}

/*
 * connections
 */

static void watch(as_pgsql_conn *c, int events)
{
    ev_io_stop(c->pool->loop, &c->io);
    ev_io_set(&c->io, PQsocket(c->conn), events);
    ev_io_start(c->pool->loop, &c->io);
}

/* what libpq says, without its line breaks */
static void conn_message(as_pgsql_conn *c, const char *what, const char *detail, char *message, size_t size)
{
    if (detail == NULL)
        detail = c->conn ? PQerrorMessage(c->conn) : "out of memory";
    snprintf(message, size, "%s: %s", what, detail);
    size_t len = strlen(message);
    while (len > 0 && (message[len - 1] == '\n' || message[len - 1] == ' '))
        message[--len] = 0;
    for (size_t i = 0; i < len; ++i) {
        if (message[i] == '\n')
            message[i] = ' ';
    }
}

static void on_retry(nw_timer *timer, void *privdata);

/* closed: the query on it, if any, is told with status. connected again
 * after reconnect seconds; 0: in the next turn of the loop, still up */
static void conn_close(as_pgsql_conn *c, as_pgsql_status status, const char *message, double reconnect)
{
    as_pgsql_pool *pool = c->pool;
    ev_io_stop(pool->loop, &c->io);
    nw_timer_stop(&c->timer);
    if (c->addr.dns) {
        nw_dns_cancel(c->addr.dns);
        c->addr.dns = NULL;
    }
    PQclear(c->query.result);
    c->query.result = NULL;
    PQfinish(c->conn);
    c->conn = NULL;
    c->state = reconnect > 0 ? DOWN : START;
    if (c->held)
        c->lost = true;
    request *q = c->query.request;
    c->query.request = NULL;
    nw_timer_set(&c->timer, reconnect, false, on_retry, c);
    nw_timer_start(&c->timer);
    if (q)
        request_answer(pool, q, status, NULL, NULL, message);
}

/* something went wrong: told, closed, tried again later */
static void conn_fail(as_pgsql_conn *c, as_pgsql_status status, const char *what, const char *detail)
{
    as_pgsql_pool *pool = c->pool;
    char message[512];
    conn_message(c, what, detail, message, sizeof(message));
    if ((c->state == RESOLVING || c->state == CONNECTING) && c->addr.next < c->addr.count) {
        /* the next address of the lookup, in the next turn of the loop */
        conn_close(c, status, message, 0);
        return;
    }
    if (pool->cfg.on_error)
        pool->cfg.on_error(message);
    conn_close(c, status, message, pool->cfg.retry);
    if (!pool_up(pool))
        fail_waiting(pool, AS_PGSQL_CONN_LOST, message);
}

static void on_retry(nw_timer *timer, void *privdata)
{
    conn_connect(privdata);
}

static void on_query_timeout(nw_timer *timer, void *privdata)
{
    as_pgsql_conn *c = privdata;
    /* closing it is the one way to stop it that does not block */
    conn_close(c, AS_PGSQL_TIMEOUT, "no answer in time", 0);
}

static void conn_flush(as_pgsql_conn *c)
{
    int ret = PQflush(c->conn);
    if (ret < 0) {
        conn_fail(c, AS_PGSQL_CONN_LOST, "send", NULL);
        return;
    }
    /* 1: the rest goes out when the socket can take it; meanwhile the
     * server may answer, or fail */
    watch(c, ret ? EV_READ | EV_WRITE : EV_READ);
}

static void on_send_failed(nw_timer *timer, void *privdata)
{
    conn_fail(privdata, AS_PGSQL_CONN_LOST, "query", NULL);
}

/* a failure here is told from the loop, by the timer: this may be inside a
 * call of the caller (as_pgsql_conn_query) */
static void conn_send(as_pgsql_conn *c, request *q)
{
    c->query.request = q;
    c->state = BUSY;
    double left = q->deadline - nw_loop_monotonic();
    nw_timer_stop(&c->timer);
    if (!PQsendQueryParams(c->conn, q->sql, q->nparams, NULL, (const char *const *)q->params, NULL, NULL, 0) ||
            PQflush(c->conn) < 0) {
        nw_timer_set(&c->timer, 0, false, on_send_failed, c);
        nw_timer_start(&c->timer);
        return;
    }
    nw_timer_set(&c->timer, left > 0 ? left : 0, false, on_query_timeout, c);
    nw_timer_start(&c->timer);
    conn_flush(c);
}

/* the answer is all there */
static void conn_done(as_pgsql_conn *c)
{
    as_pgsql_pool *pool = c->pool;
    request *q = c->query.request;
    PGresult *res = c->query.result;
    c->query.request = NULL;
    c->query.result = NULL;
    c->state = IDLE;
    nw_timer_stop(&c->timer);
    watch(c, EV_READ);

    ExecStatusType status = PQresultStatus(res);
    if (status == PGRES_TUPLES_OK || status == PGRES_COMMAND_OK || status == PGRES_EMPTY_QUERY) {
        request_answer(pool, q, AS_PGSQL_OK, res, NULL, NULL);
    } else {
        char message[512];
        conn_message(c, "query", res ? PQresultErrorMessage(res) : "no result", message, sizeof(message));
        const char *sqlstate = res ? PQresultErrorField(res, PG_DIAG_SQLSTATE) : NULL;
        request_answer(pool, q, AS_PGSQL_SQL_ERROR, NULL, sqlstate, message);
    }
    PQclear(res);
    if (!c->held && c->state == IDLE && PQtransactionStatus(c->conn) != PQTRANS_IDLE) {
        /* a BEGIN on the pool, not on an acquired connection: what comes
         * next on it, from anyone, would be inside that transaction */
        char message[] = "query: left its connection inside a transaction (BEGIN goes on an "
            "acquired connection), closed";
        if (pool->cfg.on_error)
            pool->cfg.on_error(message);
        conn_close(c, AS_PGSQL_CONN_LOST, message, 0);
        return;
    }
    /* the callback may have put a query on it already */
    conn_next(c);
}

static void conn_read(as_pgsql_conn *c)
{
    int ok = PQconsumeInput(c->conn);
    if (c->state == IDLE) {
        /* a notice, or the end of the connection: nothing is waited for */
        if (!ok || PQstatus(c->conn) == CONNECTION_BAD) {
            if (nw_loop_monotonic() - c->up_since < c->pool->cfg.retry) {
                /* soon after it came up: not at once again, or a server
                 * that takes logins and hangs up (a proxy with nothing
                 * behind it) would see nothing else */
                conn_fail(c, AS_PGSQL_CONN_LOST, "connection", NULL);
                return;
            }
            /* the server closed it while nothing was on it (an idle
             * timeout, a restart, pg_terminate_backend): told, and
             * connected again at once. if the server is down, that connect
             * fails, and the next waits retry */
            char message[512];
            conn_message(c, "connection", NULL, message, sizeof(message));
            if (c->pool->cfg.on_error)
                c->pool->cfg.on_error(message);
            conn_close(c, AS_PGSQL_CONN_LOST, message, 0);
        }
        return;
    }
    if (!ok) {
        conn_fail(c, AS_PGSQL_CONN_LOST, "read", NULL);
        return;
    }
    while (!PQisBusy(c->conn)) {
        PGresult *res = PQgetResult(c->conn);
        if (res == NULL) {
            /* libpq gave the connection up while it read: what came is no
             * answer of a server, or there is no memory for it */
            if (PQstatus(c->conn) == CONNECTION_BAD)
                conn_fail(c, AS_PGSQL_CONN_LOST, "read", NULL);
            else
                conn_done(c);
            return;
        }
        ExecStatusType status = PQresultStatus(res);
        if (status == PGRES_COPY_IN || status == PGRES_COPY_OUT || status == PGRES_COPY_BOTH) {
            /* the connection would wait for data that never comes */
            PQclear(res);
            conn_close(c, AS_PGSQL_SQL_ERROR, "COPY is not supported", 0);
            return;
        }
        /* the last one counts, as for PQexecParams: the server says that a
         * statement is done before it commits it, and if that fails (a
         * deferred constraint, a serialization failure) an error follows */
        PQclear(c->query.result);
        c->query.result = res;
    }
}

static void conn_poll(as_pgsql_conn *c)
{
    switch (PQconnectPoll(c->conn)) {
    case PGRES_POLLING_READING:
        watch(c, EV_READ);
        break;
    case PGRES_POLLING_WRITING:
        watch(c, EV_WRITE);
        break;
    case PGRES_POLLING_OK:
        nw_timer_stop(&c->timer);
        /* up: the next connect looks the name up again */
        c->addr.next = c->addr.count;
        if (PQsetnonblocking(c->conn, 1) != 0) {
            conn_fail(c, AS_PGSQL_CONN_LOST, "nonblocking", NULL);
            return;
        }
        c->state = IDLE;
        c->up_since = nw_loop_monotonic();
        watch(c, EV_READ);
        conn_next(c);
        break;
    default:
        conn_fail(c, AS_PGSQL_CONN_LOST, "connect", NULL);
        break;
    }
}

static void on_io(struct ev_loop *loop, ev_io *io, int events)
{
    as_pgsql_conn *c = (as_pgsql_conn *)io;
    switch (c->state) {
    case CONNECTING:
        conn_poll(c);
        break;
    case IDLE:
        conn_read(c);
        break;
    case BUSY:
        if (events & EV_WRITE) {
            conn_flush(c);
            if (c->state != BUSY)
                return;
        }
        if (events & EV_READ)
            conn_read(c);
        break;
    }
}

static void on_connect_timeout(nw_timer *timer, void *privdata)
{
    as_pgsql_conn *c = privdata;
    if (c->state == CONNECTING)
        conn_fail(c, AS_PGSQL_CONN_LOST, "connect", "no answer in time");
}

static void conn_start(as_pgsql_conn *c, const char *hostaddr)
{
    as_pgsql_pool *pool = c->pool;
    int n = pool->connect.count;
    if (hostaddr) {
        pool->connect.keywords[n] = "hostaddr";
        pool->connect.values[n] = hostaddr;
        n++;
    }
    pool->connect.keywords[n] = NULL;
    pool->connect.values[n] = NULL;
    /* before the call: an address may fail in it, and the next is tried */
    c->state = CONNECTING;
    c->conn = PQconnectStartParams(pool->connect.keywords, pool->connect.values, 0);
    if (c->conn == NULL || PQstatus(c->conn) == CONNECTION_BAD) {
        conn_fail(c, AS_PGSQL_CONN_LOST, "connect", NULL);
        return;
    }
    /* libpq's connect_timeout is for PQconnectdb alone: a server that
     * takes the connection and says nothing would hold it for ever */
    nw_timer_stop(&c->timer);
    nw_timer_set(&c->timer, pool->cfg.timeout, false, on_connect_timeout, c);
    nw_timer_start(&c->timer);
    /* as if PQconnectPoll had said PGRES_POLLING_WRITING, see the libpq
     * manual */
    watch(c, EV_WRITE);
}

/* the addresses of a lookup, kept, to try one after the other */
static bool keep_addrs(as_pgsql_conn *c, nw_addr *addrs, uint32_t count)
{
    free(c->addr.list);
    c->addr.list = malloc(count * sizeof(nw_addr));
    c->addr.count = c->addr.list ? count : 0;
    c->addr.next = 0;
    if (c->addr.list)
        memcpy(c->addr.list, addrs, count * sizeof(nw_addr));
    return c->addr.list != NULL;
}

/* the next address to try, into hostaddr */
static void next_addr(as_pgsql_conn *c)
{
    nw_addr *a = &c->addr.list[c->addr.next++];
    const void *ip = a->family == AF_INET6 ? (const void *)&a->in6.sin6_addr : (const void *)&a->in.sin_addr;
    inet_ntop(a->family == AF_INET6 ? AF_INET6 : AF_INET, ip, c->addr.hostaddr, sizeof(c->addr.hostaddr));
}

static void on_resolved(int error, nw_addr *addrs, uint32_t count, void *privdata)
{
    as_pgsql_conn *c = privdata;
    c->addr.dns = NULL;
    if (error) {
        conn_fail(c, AS_PGSQL_CONN_LOST, "lookup", nw_dns_strerror(error));
        return;
    }
    if (!keep_addrs(c, addrs, count)) {
        conn_fail(c, AS_PGSQL_CONN_LOST, "lookup", "out of memory");
        return;
    }
    next_addr(c);
    conn_start(c, c->addr.hostaddr);
}

static void conn_connect(as_pgsql_conn *c)
{
    as_pgsql_pool *pool = c->pool;
    if (pool->connect.host == NULL) {
        conn_start(c, NULL);
        return;
    }
    if (c->addr.next < c->addr.count) {
        /* the one before failed */
        next_addr(c);
        conn_start(c, c->addr.hostaddr);
        return;
    }
    c->addr.count = c->addr.next = 0;
    c->state = RESOLVING;
    c->addr.dns = nw_dns_resolve(pool->connect.host, 0, on_resolved, c);
    if (c->addr.dns == NULL)
        conn_fail(c, AS_PGSQL_CONN_LOST, "lookup", pool->connect.host);
}

/* a free connection takes what waits: a query, or an acquire, whose
 * callback may give it back at once */
static void conn_next(as_pgsql_conn *c)
{
    as_pgsql_pool *pool = c->pool;
    while (c->state == IDLE && !c->held && pool->queue.head) {
        request *q = queue_pop(pool);
        if (q->deadline <= nw_loop_monotonic()) {
            request_answer(pool, q, AS_PGSQL_TIMEOUT, NULL, NULL, "waited too long for a connection");
            continue;
        }
        if (q->kind == QUERY) {
            conn_send(c, q);
            return;
        }
        c->held = true;
        c->lost = false;
        q->acquire(c, NULL, q->privdata);
        request_free(q);
    }
}

/*
 * the pool
 */

static void on_kick(nw_timer *timer, void *privdata)
{
    as_pgsql_pool *pool = privdata;
    for (uint32_t i = 0; i < pool->cfg.size && pool->queue.head; ++i)
        conn_next(&pool->conns[i]);
}

static void kick(as_pgsql_pool *pool)
{
    if (nw_timer_active(&pool->timer.kick))
        return;
    /* not active, it may have fired and wait to be called in this turn */
    nw_timer_stop(&pool->timer.kick);
    nw_timer_set(&pool->timer.kick, 0, false, on_kick, pool);
    nw_timer_start(&pool->timer.kick);
}

/* a name to look up: not an address, not a unix socket, not a list */
static bool is_name(const char *host)
{
    if (host == NULL || host[0] == 0 || host[0] == '/' || host[0] == '@' || strchr(host, ','))
        return false;
    unsigned char buf[sizeof(struct in6_addr)];
    return inet_pton(AF_INET, host, buf) != 1 && inet_pton(AF_INET6, host, buf) != 1;
}

as_pgsql_pool *as_pgsql_create(as_pgsql_cfg *cfg)
{
    if (cfg->conninfo == NULL)
        return NULL;
    nw_loop_init();
    as_pgsql_pool *pool = calloc(1, sizeof(as_pgsql_pool));
    if (pool == NULL)
        return NULL;
    pool->loop = nw_default_loop;
    pool->cfg = *cfg;
    pool->cfg.conninfo = NULL;
    if (pool->cfg.size == 0)
        pool->cfg.size = DEFAULT_SIZE;
    if (pool->cfg.max_waiting == 0)
        pool->cfg.max_waiting = DEFAULT_MAX_WAITING;
    if (pool->cfg.timeout <= 0)
        pool->cfg.timeout = DEFAULT_TIMEOUT;
    if (pool->cfg.retry <= 0)
        pool->cfg.retry = DEFAULT_RETRY;

    pool->connect.options = PQconninfoParse(cfg->conninfo, NULL);
    int total = 0;
    for (PQconninfoOption *o = pool->connect.options; o && o->keyword; ++o)
        total++;
    pool->connect.keywords = calloc(total + 2, sizeof(char *));
    pool->connect.values = calloc(total + 2, sizeof(char *));
    pool->conns = calloc(pool->cfg.size, sizeof(as_pgsql_conn));
    if (pool->connect.options == NULL || pool->connect.keywords == NULL || pool->connect.values == NULL || pool->conns == NULL) {
        PQconninfoFree(pool->connect.options);
        free(pool->connect.keywords);
        free(pool->connect.values);
        free(pool->conns);
        free(pool);
        return NULL;
    }
    const char *host = NULL;
    bool has_hostaddr = false;
    for (PQconninfoOption *o = pool->connect.options; o->keyword; ++o) {
        if (o->val == NULL)
            continue;
        if (strcmp(o->keyword, "host") == 0)
            host = o->val;
        if (strcmp(o->keyword, "hostaddr") == 0 && o->val[0])
            has_hostaddr = true;
        pool->connect.keywords[pool->connect.count] = o->keyword;
        pool->connect.values[pool->connect.count] = o->val;
        pool->connect.count++;
    }
    if (!has_hostaddr && is_name(host))
        pool->connect.host = host;

    nw_timer_set(&pool->timer.tick, pool->cfg.timeout / 10 < 1 ? pool->cfg.timeout / 10 : 1, true, on_tick, pool);
    nw_timer_start(&pool->timer.tick);
    nw_timer_set(&pool->timer.kick, 0, false, on_kick, pool);
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        as_pgsql_conn *c = &pool->conns[i];
        c->pool = pool;
        c->state = DOWN;
        ev_io_init(&c->io, on_io, -1, EV_READ);
        nw_timer_set(&c->timer, pool->cfg.retry, false, on_retry, c);
    }
    for (uint32_t i = 0; i < pool->cfg.size; ++i)
        conn_connect(&pool->conns[i]);
    return pool;
}

int as_pgsql_query(as_pgsql_pool *pool, const char *sql, int nparams, const char *const *params,
        as_pgsql_callback callback, void *privdata)
{
    if (pool->releasing || sql == NULL || nparams < 0 || nparams > MAX_PARAMS || pool->queue.waiting >= pool->cfg.max_waiting || !pool_up(pool))
        return -1;
    request *q = request_new(pool, sql, nparams, params);
    if (q == NULL)
        return -1;
    q->callback = callback;
    q->privdata = privdata;
    queue_push(pool, q);
    kick(pool);
    return 0;
}

int as_pgsql_acquire(as_pgsql_pool *pool, as_pgsql_acquire_callback callback, void *privdata)
{
    if (pool->releasing || pool->queue.waiting >= pool->cfg.max_waiting || !pool_up(pool))
        return -1;
    request *q = request_new(pool, NULL, 0, NULL);
    if (q == NULL)
        return -1;
    q->kind = ACQUIRE;
    q->acquire = callback;
    q->privdata = privdata;
    queue_push(pool, q);
    kick(pool);
    return 0;
}

int as_pgsql_conn_query(as_pgsql_conn *c, const char *sql, int nparams, const char *const *params,
        as_pgsql_callback callback, void *privdata)
{
    if (!c->held || c->lost || c->state != IDLE || c->pool->releasing || sql == NULL || nparams < 0 ||
            nparams > MAX_PARAMS)
        return -1;
    request *q = request_new(c->pool, sql, nparams, params);
    if (q == NULL)
        return -1;
    q->callback = callback;
    q->privdata = privdata;
    conn_send(c, q);
    return 0;
}

void as_pgsql_conn_release(as_pgsql_conn *c)
{
    if (!c->held || c->pool->releasing)
        return;
    c->held = false;
    if (c->lost) {
        /* broken while it was held, connected again or on its way */
        c->lost = false;
        kick(c->pool);
        return;
    }
    if (c->state == BUSY) {
        conn_close(c, AS_PGSQL_CONN_LOST, "given back with a query on it", 0);
        return;
    }
    if (c->state == IDLE && PQtransactionStatus(c->conn) != PQTRANS_IDLE) {
        /* inside a transaction: never to the next one as it is */
        conn_close(c, AS_PGSQL_CONN_LOST, "given back inside a transaction", 0);
        return;
    }
    kick(c->pool);
}

void as_pgsql_get_stats(as_pgsql_pool *pool, as_pgsql_stats *stats)
{
    memset(stats, 0, sizeof(*stats));
    stats->size = pool->cfg.size;
    stats->up = stats->busy = stats->held = 0;
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        as_pgsql_conn *c = &pool->conns[i];
        stats->up += c->state == IDLE || c->state == BUSY;
        stats->busy += c->state == BUSY;
        stats->held += c->held;
    }
    stats->waiting = pool->queue.waiting;
}

void as_pgsql_release(as_pgsql_pool *pool)
{
    pool->releasing = true;
    nw_timer_stop(&pool->timer.tick);
    nw_timer_stop(&pool->timer.kick);
    request *inflight = NULL;
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        as_pgsql_conn *c = &pool->conns[i];
        ev_io_stop(pool->loop, &c->io);
        nw_timer_stop(&c->timer);
        if (c->addr.dns)
            nw_dns_cancel(c->addr.dns);
        PQclear(c->query.result);
        PQfinish(c->conn);
        /* cleared before any callback: one may give its connection back */
        c->query.result = NULL;
        c->conn = NULL;
        c->addr.dns = NULL;
        free(c->addr.list);
        c->addr.list = NULL;
        c->state = DOWN;
        c->held = false;
        c->lost = false;
        if (c->query.request) {
            c->query.request->next = inflight;
            inflight = c->query.request;
            c->query.request = NULL;
        }
    }
    while (inflight) {
        request *next = inflight->next;
        request_answer(pool, inflight, AS_PGSQL_SHUTDOWN, NULL, NULL, "shutting down");
        inflight = next;
    }
    fail_waiting(pool, AS_PGSQL_SHUTDOWN, "shutting down");
    PQconninfoFree(pool->connect.options);
    free(pool->connect.keywords);
    free(pool->connect.values);
    free(pool->conns);
    free(pool);
}
