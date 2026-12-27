/*
 * Example: PostgreSQL behind an HTTP server, with clients/as_pgsql: the queries
 * on the loop, with the asynchronous interface of libpq, no threads.
 *
 *   pgsql_async 'tcp@127.0.0.1:8080' 'host=127.0.0.1 user=asnw password=asnw dbname=asnw' [connections, default 4]
 *   curl http://127.0.0.1:8080/accounts/7
 *   curl -X POST 'http://127.0.0.1:8080/accounts/7/deposit?amount=100'
 *   curl -X POST 'http://127.0.0.1:8080/transfer?from=7&to=8&amount=50'
 *   curl 'http://127.0.0.1:8080/sleep?ms=200'          a slow query
 *
 * at start, before the loop runs, it creates the table accounts with 1000
 * rows if there is none, the one place where it waits for the database.
 *
 * a query is one call, as_pgsql_query, and its callback answers the request by
 * the id of the connection (nw_http_reply_id, which does nothing if the
 * client has left meanwhile). a transfer is a transaction, several queries
 * on one connection: as_pgsql_acquire gets one, then a function for each
 * step, BEGIN, a lock of both rows in the order of their ids, the two
 * updates and COMMIT, where the callback of one query
 * sends the next. a step that fails gives the connection back as it is,
 * and the pool, which sees it inside the transaction, closes it: the
 * server rolls the transaction back.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <signal.h>

# include "nw_http_svr.h"
# include "as_pgsql.h"

# define MAX_SLEEP_MS   10000

static nw_http_svr *svr;
static as_pgsql_pool *pool;

static void reply(uint64_t id, int status, const char *type, const char *body)
{
    nw_http_response rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.status = status;
    nw_http_add_header(&rsp, "Content-Type", type);
    rsp.body = body;
    rsp.body_size = strlen(body);
    nw_http_reply_id(svr, id, &rsp);
}

/* what went wrong, as an http status */
static void reply_error(uint64_t id, as_pgsql_reply *r)
{
    char body[600];
    snprintf(body, sizeof(body), "%s\n", r->message);
    /* a statement refused: the request asked for something wrong, but for
     * a deadlock or a serialization failure (40P01, 40001), which says try
     * again. the rest: the database is not there for it now */
    bool wrong = r->status == AS_PGSQL_SQL_ERROR && strncmp(r->sqlstate, "40", 2) != 0;
    reply(id, wrong ? 400 : 503, "text/plain", body);
}

/* the id of the connection rides in privdata */
static void on_account(as_pgsql_reply *r, void *privdata)
{
    uint64_t id = (uintptr_t)privdata;
    if (r->status != AS_PGSQL_OK) {
        reply_error(id, r);
        return;
    }
    if (PQntuples(r->res) == 0) {
        reply(id, 404, "text/plain", "no such account\n");
        return;
    }
    /* a name is ours, letters and digits: no need to escape it */
    char body[256];
    snprintf(body, sizeof(body), "{\"id\":%s,\"name\":\"%s\",\"balance\":%s}\n",
            PQgetvalue(r->res, 0, 0), PQgetvalue(r->res, 0, 1), PQgetvalue(r->res, 0, 2));
    reply(id, 200, "application/json", body);
}

static void on_sleep(as_pgsql_reply *r, void *privdata)
{
    if (r->status != AS_PGSQL_OK)
        reply_error((uintptr_t)privdata, r);
    else
        reply((uintptr_t)privdata, 200, "text/plain", "slept\n");
}

/*
 * a transfer: BEGIN, lock both accounts, take from one, give to the other,
 * COMMIT
 */

typedef struct transfer {
    uint64_t id;
    char from[20];
    char to[20];
    char amount[20];
    as_pgsql_conn *conn;
} transfer;

/* the one way out, done or not: after COMMIT the connection is out of its
 * transaction and goes back to the pool; after a failure it is not, and is
 * closed, so the server rolls the transaction back */
static void transfer_end(transfer *t)
{
    if (t->conn)
        as_pgsql_conn_release(t->conn);
    free(t);
}

/* the next query of the transfer, with next as its callback. -1: the
 * connection broke, and no callback comes */
static void transfer_query(transfer *t, const char *sql, int nparams, const char *const *params,
        as_pgsql_callback next)
{
    if (as_pgsql_conn_query(t->conn, sql, nparams, params, next, t) < 0) {
        reply(t->id, 503, "text/plain", "connection lost\n");
        transfer_end(t);
    }
}

/* a step that failed: told, and the end */
static bool transfer_failed(transfer *t, as_pgsql_reply *r)
{
    if (r->status == AS_PGSQL_OK)
        return false;
    reply_error(t->id, r);
    transfer_end(t);
    return true;
}

/* each step is a function: the callback of one query sends the next */

static void on_commit(as_pgsql_reply *r, void *privdata)
{
    transfer *t = privdata;
    if (transfer_failed(t, r))
        return;
    reply(t->id, 200, "text/plain", "done\n");
    transfer_end(t);
}

static void on_given(as_pgsql_reply *r, void *privdata)
{
    transfer *t = privdata;
    if (transfer_failed(t, r))
        return;
    if (atoi(PQcmdTuples(r->res)) != 1) {
        reply(t->id, 404, "text/plain", "no such account\n");
        transfer_end(t);
        return;
    }
    transfer_query(t, "COMMIT", 0, NULL, on_commit);
}

static void on_taken(as_pgsql_reply *r, void *privdata)
{
    transfer *t = privdata;
    if (transfer_failed(t, r))
        return;
    /* no row: no such account, or not enough on it */
    if (atoi(PQcmdTuples(r->res)) != 1) {
        reply(t->id, 409, "text/plain", "not enough, or no such account\n");
        transfer_end(t);
        return;
    }
    const char *params[] = { t->to, t->amount };
    transfer_query(t, "UPDATE accounts SET balance = balance + $2 WHERE id = $1", 2, params, on_given);
}

static void on_locked(as_pgsql_reply *r, void *privdata)
{
    transfer *t = privdata;
    if (transfer_failed(t, r))
        return;
    const char *params[] = { t->from, t->amount };
    transfer_query(t, "UPDATE accounts SET balance = balance - $2 WHERE id = $1 AND balance >= $2",
            2, params, on_taken);
}

/* both rows locked first, the lower id first: two transfers between the
 * same accounts, one each way, would otherwise each lock its from and wait
 * for the other's, a deadlock the server breaks by failing one of them */
static void on_begun(as_pgsql_reply *r, void *privdata)
{
    transfer *t = privdata;
    if (transfer_failed(t, r))
        return;
    const char *params[] = { t->from, t->to };
    transfer_query(t, "SELECT id FROM accounts WHERE id IN ($1::bigint, $2::bigint) ORDER BY id FOR UPDATE",
            2, params, on_locked);
}

static void on_acquired(as_pgsql_conn *conn, const char *error, void *privdata)
{
    transfer *t = privdata;
    if (conn == NULL) {
        /* none in time, or the pool is going */
        char body[300];
        snprintf(body, sizeof(body), "%s\n", error);
        reply(t->id, 503, "text/plain", body);
        free(t);
        return;
    }
    t->conn = conn;
    transfer_query(t, "BEGIN", 0, NULL, on_begun);
}

/*
 * requests
 */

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

/* name=digits in a query string, copied to value; with sign, a "-" may
 * come first */
static bool get_value(const char *query, const char *name, bool sign, char *value)
{
    size_t name_len = strlen(name);
    for (const char *p = query; p && *p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
        if (strncmp(p, name, name_len) != 0 || p[name_len] != '=')
            continue;
        const char *v = p + name_len + 1;
        size_t len = strcspn(v, "&");
        bool minus = sign && v[0] == '-';
        if (!is_number(v + minus, len - minus))
            return false;
        memcpy(value, v, len);
        value[len] = 0;
        return true;
    }
    return false;
}

static bool get_number(const char *query, const char *name, char *value)
{
    return get_value(query, name, false, value);
}

static void reply_text(nw_ses *ses, int status, const char *text)
{
    nw_http_reply_body(ses, status, "text/plain", text, strlen(text));
}

/* the id of the connection, as privdata: the callback answers by it */
static void *id_of(nw_ses *ses)
{
    return (void *)(uintptr_t)ses->id;
}

/* /accounts/<digits>, then what follows, in *rest: "" or "/deposit" ... */
static bool match_account(const char *path, char *account, const char **rest)
{
    if (strncmp(path, "/accounts/", 10) != 0)
        return false;
    const char *num = path + 10;
    size_t len = strcspn(num, "/");
    if (!is_number(num, len))
        return false;
    memcpy(account, num, len);
    account[len] = 0;
    *rest = num + len;
    return true;
}

/* GET /accounts/7 */
static void account_get(nw_ses *ses, const char *account)
{
    const char *params[] = { account };
    if (as_pgsql_query(pool, "SELECT id, name, balance FROM accounts WHERE id = $1",
                1, params, on_account, id_of(ses)) < 0)
        reply_text(ses, 503, "busy\n");
}

/* POST /accounts/7/deposit?amount=100, below 0: taken out */
static void account_deposit(nw_ses *ses, nw_http_request *req, const char *account)
{
    char amount[20];
    if (!get_value(req->query, "amount", true, amount)) {
        reply_text(ses, 400, "bad amount\n");
        return;
    }
    const char *params[] = { account, amount };
    if (as_pgsql_query(pool, "UPDATE accounts SET balance = balance + $2 WHERE id = $1 RETURNING id, name, balance",
                2, params, on_account, id_of(ses)) < 0)
        reply_text(ses, 503, "busy\n");
}

/* POST /transfer?from=7&to=8&amount=50: a transaction, from on_acquired on */
static void transfer_start(nw_ses *ses, nw_http_request *req)
{
    char from[20], to[20], amount[20];
    if (!get_number(req->query, "from", from) || !get_number(req->query, "to", to) ||
            !get_number(req->query, "amount", amount)) {
        reply_text(ses, 400, "from, to and amount\n");
        return;
    }
    transfer *t = calloc(1, sizeof(transfer));
    if (t == NULL) {
        reply_text(ses, 503, "busy\n");
        return;
    }
    t->id = ses->id;
    strcpy(t->from, from);
    strcpy(t->to, to);
    strcpy(t->amount, amount);
    if (as_pgsql_acquire(pool, on_acquired, t) < 0) {
        free(t);
        reply_text(ses, 503, "busy\n");
    }
}

/* GET /sleep?ms=200: a slow query */
static void sleep_start(nw_ses *ses, nw_http_request *req)
{
    char ms[20];
    if (!get_number(req->query, "ms", ms) || atoi(ms) > MAX_SLEEP_MS) {
        reply_text(ses, 400, "bad ms\n");
        return;
    }
    const char *params[] = { ms };
    if (as_pgsql_query(pool, "SELECT pg_sleep($1::float8 / 1000)", 1, params, on_sleep, id_of(ses)) < 0)
        reply_text(ses, 503, "busy\n");
}

/* the routes, and nothing else: each handler answers by itself */
static void on_request(nw_ses *ses, nw_http_request *req)
{
    bool get = strcmp(req->method, "GET") == 0;
    bool post = strcmp(req->method, "POST") == 0;
    char account[20];
    const char *rest;

    if (match_account(req->path, account, &rest)) {
        if (rest[0] == 0 && get)
            account_get(ses, account);
        else if (strcmp(rest, "/deposit") == 0 && post)
            account_deposit(ses, req, account);
        else
            reply_text(ses, 404, "not found\n");
    } else if (strcmp(req->path, "/transfer") == 0 && post) {
        transfer_start(ses, req);
    } else if (strcmp(req->path, "/sleep") == 0 && get) {
        sleep_start(ses, req);
    } else {
        reply_text(ses, 404, "not found\n");
    }
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    fprintf(stderr, "error: %s, peer: %s\n", msg, nw_sock_human_addr(&ses->peer_addr));
}

static void on_pg_error(const char *message)
{
    fprintf(stderr, "pg: %s\n", message);
}

static void on_signal(int signum, void *privdata)
{
    /* the requests that are being handled get their answers first */
    nw_http_svr_shutdown(svr);
    nw_loop_break_later(NW_HTTP_SHUTDOWN_TIMEOUT);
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

    as_pgsql_cfg pg_cfg;
    memset(&pg_cfg, 0, sizeof(pg_cfg));
    pg_cfg.conninfo = argv[2];
    pg_cfg.size = argc == 4 ? atoi(argv[3]) : 4;
    pg_cfg.on_error = on_pg_error;
    pool = as_pgsql_create(&pg_cfg);
    if (pool == NULL) {
        printf("as_pgsql_create fail\n");
        exit(1);
    }

    nw_loop_signal(SIGINT, on_signal, NULL);
    nw_loop_signal(SIGTERM, on_signal, NULL);
    printf("pgsql_async start, %u connections\n", pg_cfg.size);
    nw_loop_run();
    printf("pgsql_async stop\n");

    /* the pool first: its callbacks still answer, through the server */
    as_pgsql_release(pool);
    nw_http_svr_release(svr);
    nw_loop_release();
    return 0;
}
