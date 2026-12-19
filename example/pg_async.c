/*
 * Example: PostgreSQL queries on the loop, with the asynchronous interface of
 * libpq: no threads, no nw_job, a query never blocks the loop.
 *
 *   pg_async 'tcp@127.0.0.1:8080' 'host=127.0.0.1 user=asnw password=asnw dbname=asnw' [connections, default 4]
 *   curl http://127.0.0.1:8080/accounts/7
 *   curl -X POST 'http://127.0.0.1:8080/accounts/7/deposit?amount=100'
 *   curl 'http://127.0.0.1:8080/sleep?ms=200'          a slow query
 *
 * at start, before the loop runs, it creates the table accounts with 1000
 * rows if there is none, the one place where it waits for the database.
 *
 * the pool: a few connections, each with an ev_io watcher on the default
 * loop of the thread (nw_default_loop), and a state:
 *
 *   CONNECTING   PQconnectStart, then PQconnectPoll whenever the socket is
 *                ready the way the last call asked for
 *   IDLE         nothing to do; the socket is still watched, so that a
 *                server that goes away is noticed
 *   BUSY         one query: PQsendQueryParams, PQflush until all of it is
 *                out, then PQconsumeInput and PQgetResult as the answer comes
 *   DOWN         broken; a timer connects again a second later
 *
 * pg_query takes an idle connection, or queues the query until one is free.
 * the callback runs on the loop thread with the result, or with an error.
 * the queue has a limit, and pg_query says no beyond it. a query that was
 * sent on a connection that broke is reported failed, and not sent again: it
 * may have been done or not, and an update done twice is worse than one
 * reported failed. a query that runs too long is ended by the server
 * (statement_timeout, set at connect).
 *
 * give the server by its address (host=127.0.0.1, or hostaddr=): a name
 * would be looked up by PQconnectStart itself, and that waits. the conninfo
 * is of the key=value form, as the pool adds statement_timeout to it.
 *
 * all of it runs on one thread, as the rest of a program on asnw: the
 * callbacks may send, reply and query again. the price of no threads is the
 * pool: queries run at most as many at a time as there are connections.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <signal.h>
# include <libpq-fe.h>

# include "nw_http.h"
# include "nw_timer.h"

# define MAX_WAITING        10000
# define RETRY_INTERVAL     1.0
/* the server ends a query that runs longer, in ms */
# define STATEMENT_TIMEOUT  "10000"
# define MAX_SLEEP_MS       10000

/*
 * the pool
 */

/* res is NULL when error is set: the result is the pool's, only valid
 * during the call */
typedef void (*pg_callback)(PGresult *res, const char *error, void *privdata);

typedef struct pg_request {
    struct pg_request *next;
    char *sql;
    int nparams;
    char **params;
    pg_callback callback;
    void *privdata;
} pg_request;

enum { CONNECTING, IDLE, BUSY, DOWN };

struct pg_pool;

typedef struct pg_conn {
    ev_io io;
    struct pg_pool *pool;
    PGconn *conn;
    int state;
    pg_request *query;
    /* the first result of the query: a query string may give several */
    PGresult *result;
    nw_timer retry;
} pg_conn;

typedef struct pg_pool {
    char *conninfo;
    int size;
    pg_conn *conns;
    pg_request *head;
    pg_request *tail;
    uint32_t waiting;
} pg_pool;

static void conn_connect(pg_conn *c);
static void on_retry(nw_timer *timer, void *privdata);

static void request_free(pg_request *q)
{
    for (int i = 0; i < q->nparams; ++i)
        free(q->params[i]);
    free(q->params);
    free(q->sql);
    free(q);
}

/* the events to wait for on the socket, which may change from one call of
 * PQconnectPoll to the next */
static void watch(pg_conn *c, int events)
{
    ev_io_stop(nw_default_loop, &c->io);
    ev_io_set(&c->io, PQsocket(c->conn), events);
    ev_io_start(nw_default_loop, &c->io);
}

static void conn_send(pg_conn *c, pg_request *q);

/* a connection is free: the next query that waits, if any */
static void conn_next(pg_conn *c)
{
    pg_pool *pool = c->pool;
    if (c->state != IDLE || pool->head == NULL)
        return;
    pg_request *q = pool->head;
    pool->head = q->next;
    if (pool->head == NULL)
        pool->tail = NULL;
    pool->waiting--;
    conn_send(c, q);
}

static bool pool_up(pg_pool *pool)
{
    for (int i = 0; i < pool->size; ++i) {
        if (pool->conns[i].state != DOWN)
            return true;
    }
    return false;
}

/* the queries that wait are told, when no connection is left to do them */
static void fail_waiting(pg_pool *pool, const char *error)
{
    while (pool->head) {
        pg_request *q = pool->head;
        pool->head = q->next;
        pool->waiting--;
        q->callback(NULL, error, q->privdata);
        request_free(q);
    }
    pool->tail = NULL;
}

static void conn_fail(pg_conn *c, const char *what)
{
    char error[256];
    snprintf(error, sizeof(error), "%s: %s", what, c->conn ? PQerrorMessage(c->conn) : "out of memory");
    /* libpq ends its messages with a line break */
    size_t len = strlen(error);
    while (len > 0 && error[len - 1] == '\n')
        error[--len] = 0;

    ev_io_stop(nw_default_loop, &c->io);
    PQclear(c->result);
    c->result = NULL;
    PQfinish(c->conn);
    c->conn = NULL;
    c->state = DOWN;
    /* set again before each start: a one shot timer that has fired, started
     * as it is, fires at once */
    nw_timer_set(&c->retry, RETRY_INTERVAL, false, on_retry, c);
    nw_timer_start(&c->retry);
    fprintf(stderr, "pg: %s\n", error);

    pg_request *q = c->query;
    c->query = NULL;
    if (q) {
        /* it may have been done or not: not sent again */
        q->callback(NULL, error, q->privdata);
        request_free(q);
    }
    if (!pool_up(c->pool))
        fail_waiting(c->pool, error);
}

static void conn_flush(pg_conn *c)
{
    int ret = PQflush(c->conn);
    if (ret < 0) {
        conn_fail(c, "send");
        return;
    }
    /* 1: the rest goes out when the socket can take it. read as well, as
     * the server may answer, or fail, before it has all of it */
    watch(c, ret ? EV_READ | EV_WRITE : EV_READ);
}

static void conn_send(pg_conn *c, pg_request *q)
{
    c->query = q;
    c->state = BUSY;
    if (!PQsendQueryParams(c->conn, q->sql, q->nparams, NULL, (const char *const *)q->params, NULL, NULL, 0)) {
        conn_fail(c, "query");
        return;
    }
    conn_flush(c);
}

/* the answer has come in full */
static void conn_done(pg_conn *c)
{
    pg_request *q = c->query;
    PGresult *res = c->result;
    c->query = NULL;
    c->result = NULL;
    c->state = IDLE;
    watch(c, EV_READ);

    ExecStatusType status = PQresultStatus(res);
    if (res == NULL || (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK)) {
        char error[256];
        snprintf(error, sizeof(error), "%s", res ? PQresultErrorMessage(res) : "no result");
        size_t len = strlen(error);
        while (len > 0 && error[len - 1] == '\n')
            error[--len] = 0;
        q->callback(NULL, error, q->privdata);
    } else {
        q->callback(res, NULL, q->privdata);
    }
    PQclear(res);
    request_free(q);
    /* the callback may have given this connection a query already */
    conn_next(c);
}

static void conn_read(pg_conn *c)
{
    if (!PQconsumeInput(c->conn)) {
        conn_fail(c, "read");
        return;
    }
    if (c->state == IDLE) {
        /* a notice, or the server going away: nothing is waited for */
        if (PQstatus(c->conn) == CONNECTION_BAD)
            conn_fail(c, "connection");
        return;
    }
    while (!PQisBusy(c->conn)) {
        PGresult *res = PQgetResult(c->conn);
        if (res == NULL) {
            conn_done(c);
            return;
        }
        if (c->result)
            PQclear(res);
        else
            c->result = res;
    }
}

static void conn_poll(pg_conn *c)
{
    switch (PQconnectPoll(c->conn)) {
    case PGRES_POLLING_READING:
        watch(c, EV_READ);
        break;
    case PGRES_POLLING_WRITING:
        watch(c, EV_WRITE);
        break;
    case PGRES_POLLING_OK:
        if (PQsetnonblocking(c->conn, 1) != 0) {
            conn_fail(c, "nonblocking");
            return;
        }
        c->state = IDLE;
        watch(c, EV_READ);
        conn_next(c);
        break;
    default:
        conn_fail(c, "connect");
        break;
    }
}

static void on_io(struct ev_loop *loop, ev_io *io, int events)
{
    pg_conn *c = (pg_conn *)io;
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

static void on_retry(nw_timer *timer, void *privdata)
{
    conn_connect(privdata);
}

static void conn_connect(pg_conn *c)
{
    c->conn = PQconnectStart(c->pool->conninfo);
    if (c->conn == NULL || PQstatus(c->conn) == CONNECTION_BAD) {
        conn_fail(c, "connect");
        return;
    }
    c->state = CONNECTING;
    /* as if PQconnectPoll had said PGRES_POLLING_WRITING, see the libpq
     * manual */
    watch(c, EV_WRITE);
}

/* conninfo gets " options='-c statement_timeout=...'" */
pg_pool *pg_pool_create(const char *conninfo, int size)
{
    pg_pool *pool = calloc(1, sizeof(pg_pool));
    if (pool == NULL)
        return NULL;
    pool->size = size;
    pool->conns = calloc(size, sizeof(pg_conn));
    size_t len = strlen(conninfo) + 64;
    pool->conninfo = malloc(len);
    if (pool->conns == NULL || pool->conninfo == NULL) {
        free(pool->conns);
        free(pool->conninfo);
        free(pool);
        return NULL;
    }
    snprintf(pool->conninfo, len, "%s options='-c statement_timeout=%s'", conninfo, STATEMENT_TIMEOUT);
    for (int i = 0; i < size; ++i) {
        pg_conn *c = &pool->conns[i];
        c->pool = pool;
        c->state = DOWN;
        ev_io_init(&c->io, on_io, -1, EV_READ);
        nw_timer_set(&c->retry, RETRY_INTERVAL, false, on_retry, c);
        conn_connect(c);
    }
    return pool;
}

/* return 0, or -1 if too many wait or no connection is left; callback is
 * then not called */
int pg_query(pg_pool *pool, const char *sql, int nparams, const char *const *params,
        pg_callback callback, void *privdata)
{
    if (pool->waiting >= MAX_WAITING || !pool_up(pool))
        return -1;
    pg_request *q = calloc(1, sizeof(pg_request));
    if (q == NULL)
        return -1;
    q->sql = strdup(sql);
    q->params = calloc(nparams > 0 ? nparams : 1, sizeof(char *));
    bool ok = q->sql && q->params;
    for (int i = 0; ok && i < nparams; ++i) {
        q->params[i] = strdup(params[i]);
        ok = q->params[i] != NULL;
        q->nparams = i + 1;
    }
    if (!ok) {
        request_free(q);
        return -1;
    }
    q->callback = callback;
    q->privdata = privdata;

    for (int i = 0; i < pool->size; ++i) {
        if (pool->conns[i].state == IDLE) {
            conn_send(&pool->conns[i], q);
            return 0;
        }
    }
    if (pool->tail)
        pool->tail->next = q;
    else
        pool->head = q;
    pool->tail = q;
    pool->waiting++;
    return 0;
}

/* the queries in flight and those waiting are told that it is over */
void pg_pool_release(pg_pool *pool)
{
    for (int i = 0; i < pool->size; ++i) {
        pg_conn *c = &pool->conns[i];
        nw_timer_stop(&c->retry);
        ev_io_stop(nw_default_loop, &c->io);
        if (c->query) {
            c->query->callback(NULL, "shutting down", c->query->privdata);
            request_free(c->query);
        }
        PQclear(c->result);
        PQfinish(c->conn);
    }
    fail_waiting(pool, "shutting down");
    free(pool->conns);
    free(pool->conninfo);
    free(pool);
}

/*
 * the http server
 */

static nw_http_svr *svr;
static pg_pool *pool;

static void reply_text(uint64_t id, int status, const char *text)
{
    nw_http_response rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.status = status;
    nw_http_add_header(&rsp, "Content-Type", "text/plain");
    rsp.body = text;
    rsp.body_size = strlen(text);
    nw_http_reply_id(svr, id, &rsp);
}

/* the id of the connection rides in privdata: nw_http_reply_id does nothing
 * if the client has left meanwhile */
static void on_account(PGresult *res, const char *error, void *privdata)
{
    uint64_t id = (uintptr_t)privdata;
    if (error) {
        reply_text(id, 503, error);
        return;
    }
    if (PQntuples(res) == 0) {
        reply_text(id, 404, "no such account\n");
        return;
    }
    /* a name is ours, letters and digits: no need to escape it */
    char body[256];
    snprintf(body, sizeof(body), "{\"id\":%s,\"name\":\"%s\",\"balance\":%s}\n",
            PQgetvalue(res, 0, 0), PQgetvalue(res, 0, 1), PQgetvalue(res, 0, 2));
    nw_http_response rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.status = 200;
    nw_http_add_header(&rsp, "Content-Type", "application/json");
    rsp.body = body;
    rsp.body_size = strlen(body);
    nw_http_reply_id(svr, id, &rsp);
}

static void on_sleep(PGresult *res, const char *error, void *privdata)
{
    reply_text((uintptr_t)privdata, error ? 503 : 200, error ? error : "slept\n");
}

/* digits, at most 18 of them */
static bool is_number(const char *s, size_t len)
{
    if (len == 0 || len > 18)
        return false;
    for (size_t i = 0; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9')
            return false;
    }
    return true;
}

static void on_request(nw_ses *ses, nw_http_request *req)
{
    void *privdata = (void *)(uintptr_t)ses->id;
    const char *path = req->path;
    int ret;

    if (strncmp(path, "/accounts/", 10) == 0) {
        const char *num = path + 10;
        const char *slash = strchr(num, '/');
        size_t len = slash ? (size_t)(slash - num) : strlen(num);
        char account[20];
        if (!is_number(num, len)) {
            nw_http_reply_body(ses, 400, "text/plain", "bad account\n", 12);
            return;
        }
        memcpy(account, num, len);
        account[len] = 0;
        if (slash == NULL && strcmp(req->method, "GET") == 0) {
            const char *params[] = { account };
            ret = pg_query(pool, "SELECT id, name, balance FROM accounts WHERE id = $1", 1, params, on_account, privdata);
        } else if (slash && strcmp(slash, "/deposit") == 0 && strcmp(req->method, "POST") == 0) {
            /* amount=N, a number that may be below 0 */
            const char *amount = strncmp(req->query, "amount=", 7) == 0 ? req->query + 7 : "";
            const char *digits = amount[0] == '-' ? amount + 1 : amount;
            if (!is_number(digits, strlen(digits))) {
                nw_http_reply_body(ses, 400, "text/plain", "bad amount\n", 11);
                return;
            }
            const char *params[] = { account, amount };
            ret = pg_query(pool, "UPDATE accounts SET balance = balance + $2 WHERE id = $1 RETURNING id, name, balance",
                    2, params, on_account, privdata);
        } else {
            nw_http_reply_body(ses, 404, "text/plain", "not found\n", 10);
            return;
        }
    } else if (strcmp(path, "/sleep") == 0) {
        const char *ms = strncmp(req->query, "ms=", 3) == 0 ? req->query + 3 : "";
        if (!is_number(ms, strlen(ms)) || atoi(ms) > MAX_SLEEP_MS) {
            nw_http_reply_body(ses, 400, "text/plain", "bad ms\n", 7);
            return;
        }
        const char *params[] = { ms };
        ret = pg_query(pool, "SELECT pg_sleep($1::float8 / 1000)", 1, params, on_sleep, privdata);
    } else {
        nw_http_reply_body(ses, 404, "text/plain", "not found\n", 10);
        return;
    }
    if (ret < 0)
        nw_http_reply_body(ses, 503, "text/plain", "busy\n", 5);
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    fprintf(stderr, "error: %s, peer: %s\n", msg, nw_sock_human_addr(&ses->peer_addr));
}

static void on_signal(int signum, void *privdata)
{
    nw_http_svr_stop(svr);
    nw_loop_break();
}

/* before the loop runs: here waiting for the database blocks nothing */
static bool create_table(const char *conninfo)
{
    PGconn *conn = PQconnectdb(conninfo);
    if (PQstatus(conn) != CONNECTION_OK) {
        printf("connect: %s", PQerrorMessage(conn));
        PQfinish(conn);
        return false;
    }
    PGresult *res = PQexec(conn,
            "SET client_min_messages = warning;"
            "CREATE TABLE IF NOT EXISTS accounts ("
            "    id bigint PRIMARY KEY,"
            "    name text NOT NULL,"
            "    balance bigint NOT NULL DEFAULT 0);"
            "INSERT INTO accounts (id, name) SELECT g, 'user' || g FROM generate_series(1, 1000) g "
            "ON CONFLICT DO NOTHING");
    bool ok = PQresultStatus(res) == PGRES_COMMAND_OK;
    if (!ok)
        printf("create table: %s", PQresultErrorMessage(res));
    PQclear(res);
    PQfinish(conn);
    return ok;
}

int main(int argc, char *argv[])
{
    if (argc < 3 || argc > 4) {
        printf("usage: %s bind conninfo [connections]\n", argv[0]);
        exit(0);
    }
    int size = argc == 4 ? atoi(argv[3]) : 4;
    if (size < 1)
        size = 1;
    if (!create_table(argv[2]))
        exit(1);

    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    if (nw_sock_addr_parse(argv[1], &bind.addr, &bind.sock_type) < 0 || bind.sock_type != SOCK_STREAM) {
        printf("bind: %s is not a stream address\n", argv[1]);
        exit(1);
    }
    nw_http_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    nw_http_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_request = on_request;
    type.on_error_msg = on_error_msg;
    svr = nw_http_svr_create(&cfg, &type, NULL);
    if (svr == NULL || nw_http_svr_start(svr) < 0) {
        printf("nw_http_svr_create or nw_http_svr_start fail\n");
        exit(1);
    }
    pool = pg_pool_create(argv[2], size);
    if (pool == NULL) {
        printf("pg_pool_create fail\n");
        exit(1);
    }

    nw_loop_signal(SIGINT, on_signal, NULL);
    nw_loop_signal(SIGTERM, on_signal, NULL);
    printf("pg_async start, %d connections\n", size);
    nw_loop_run();
    printf("pg_async stop\n");

    /* the pool first: its callbacks still answer, through the server */
    pg_pool_release(pool);
    nw_http_svr_release(svr);
    nw_loop_release();
    return 0;
}
