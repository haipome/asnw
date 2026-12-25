/*
 * MySQL / MariaDB client on the loop, see as_mysql.h.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <strings.h>
# include <ctype.h>
# include <stdbool.h>
# include <arpa/inet.h>
# include <sys/socket.h>
# include <errmsg.h>

# include "nw_loop.h"
# include "nw_timer.h"
# include "nw_dns.h"
# include "as_mysql.h"

# define DEFAULT_SIZE        4
# define DEFAULT_MAX_WAITING 10000
# define DEFAULT_TIMEOUT     10.0
# define DEFAULT_RETRY       1.0
# define DEFAULT_PORT        3306

/* DOWN: broken, tried again later. START: closed on purpose, connected again
 * in the next turn of the loop, so up as far as the pool goes */
enum { DOWN, START, RESOLVING, CONNECTING, IDLE, BUSY };
/* what the client library is in the middle of, to be continued with _cont */
enum { OP_NONE, OP_CONNECT, OP_QUERY, OP_STORE, OP_NEXT, OP_STORE_MORE };
enum { QUERY, ACQUIRE };

typedef struct as_mysql_request {
    struct as_mysql_request *next;
    int kind;
    char *sql;
    int nparams;
    char **params;
    as_mysql_callback callback;
    as_mysql_acquire_callback acquire;
    void *privdata;
    /* nw_loop_monotonic() when it was asked for, by when it times out */
    double start;
    double deadline;
} request;



static void conn_connect(as_mysql_conn *c);
static void conn_next(as_mysql_conn *c);

/*
 * the ? of a query
 */

/* what the server sees of a comment like "!40001 SQL_NO_CACHE" (MariaDB has
 * M! too) depends on its version: code, or a comment. with a quote in it or a
 * comment even where it ends does: a parameter could be put where it is not
 * quoted. and a ? in it could not be replaced: in a comment, a parameter
 * that holds the end of one would end it */
static bool is_plain_comment(const char *p, const char *end)
{
    if (p[2] != '!' && !(p[2] == 'M' && p[3] == '!'))
        return true;
    for (p += 3; p < end; ++p) {
        if (strchr("'\"`?#", *p) || (p[0] == '-' && p[1] == '-') || (p[0] == '/' && p[1] == '*'))
            return false;
    }
    return true;
}

/* the next ? of sql that is not inside quotes or a comment, NULL if none; or
 * a comment (its '/') that leaves open what is quoted, see above */
static const char *next_mark(const char *p)
{
    while (*p) {
        char ch = *p;
        if (ch == '\'' || ch == '"' || ch == '`') {
            /* a quote doubled inside ends the string and starts the next one,
             * which reads the same */
            for (++p; *p && *p != ch; ++p) {
                if (*p == '\\' && ch != '`' && p[1])
                    ++p;
            }
            if (*p)
                ++p;
        } else if (ch == '#' || (ch == '-' && p[1] == '-' && ((unsigned char)p[2] <= ' ' || p[2] == 127))) {
            /* after the --, a blank, a control character or the end */
            p = strchr(p, '\n');
            if (p == NULL)
                return NULL;
        } else if (ch == '/' && p[1] == '*') {
            const char *end = strstr(p + 2, "*/");
            if (end == NULL)
                return NULL;
            if (!is_plain_comment(p, end))
                return p;
            p = end + 2;
        } else if (ch == '?') {
            return p;
        } else {
            ++p;
        }
    }
    return NULL;
}

/* has sql one ? for each parameter. where that is open, only a query without
 * parameters is taken: it is sent as it is */
static bool marks_fit(const char *sql, int nparams)
{
    int count = 0;
    for (const char *p = next_mark(sql); p; p = next_mark(p + 1)) {
        if (*p != '?')
            return nparams == 0 && count == 0;
        count++;
    }
    return count == nparams;
}

/* the query with its parameters escaped for this connection, NULL if out of
 * memory */
static char *build_text(MYSQL *mysql, request *q)
{
    size_t size = strlen(q->sql) + 1;
    for (int i = 0; i < q->nparams; ++i)
        size += q->params[i] ? strlen(q->params[i]) * 2 + 2 : 4;
    char *text = malloc(size);
    if (text == NULL)
        return NULL;
    char *out = text;
    const char *p = q->sql;
    for (int i = 0; i < q->nparams; ++i) {
        const char *mark = next_mark(p);
        memcpy(out, p, mark - p);
        out += mark - p;
        if (q->params[i] == NULL) {
            memcpy(out, "NULL", 4);
            out += 4;
        } else {
            *out++ = '\'';
            out += mysql_real_escape_string(mysql, out, q->params[i], strlen(q->params[i]));
            *out++ = '\'';
        }
        p = mark + 1;
    }
    strcpy(out, p);
    return text;
}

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

static request *request_new(as_mysql_pool *pool, const char *sql, int nparams, const char *const *params)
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

static void request_answer(as_mysql_pool *pool, request *q, as_mysql_reply *reply)
{
    if (q->kind == QUERY && pool->cfg.on_done)
        pool->cfg.on_done(reply->status, nw_loop_monotonic() - q->start, q->sql, reply->message);
    if (q->kind == ACQUIRE)
        q->acquire(NULL, reply->message, q->privdata);
    else
        q->callback(reply, q->privdata);
    request_free(q);
}

static void request_fail(as_mysql_pool *pool, request *q, as_mysql_status status, const char *message)
{
    as_mysql_reply reply = { status, NULL, 0, 0, 0, "", message ? message : "" };
    request_answer(pool, q, &reply);
}

static void queue_push(as_mysql_pool *pool, request *q)
{
    q->next = NULL;
    if (pool->queue.tail)
        pool->queue.tail->next = q;
    else
        pool->queue.head = q;
    pool->queue.tail = q;
    pool->queue.waiting++;
}

static request *queue_pop(as_mysql_pool *pool)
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

static void fail_waiting(as_mysql_pool *pool, as_mysql_status status, const char *message)
{
    request *q = pool->queue.head;
    pool->queue.head = pool->queue.tail = NULL;
    pool->queue.waiting = 0;
    while (q) {
        request *next = q->next;
        request_fail(pool, q, status, message);
        q = next;
    }
}

static bool pool_up(as_mysql_pool *pool)
{
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        if (pool->conns[i].state != DOWN)
            return true;
    }
    return false;
}

static void on_tick(nw_timer *timer, void *privdata)
{
    as_mysql_pool *pool = privdata;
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
        request_fail(pool, expired, AS_MYSQL_TIMEOUT, "waited too long for a connection");
        expired = next;
    }
}

/*
 * connections
 */

/* wait for what the client library asked for */
static void watch(as_mysql_conn *c, int wait)
{
    int events = 0;
    if (wait & (MYSQL_WAIT_READ | MYSQL_WAIT_EXCEPT))
        events |= EV_READ;
    if (wait & MYSQL_WAIT_WRITE)
        events |= EV_WRITE;
    ev_io_stop(c->pool->loop, &c->io);
    /* MYSQL_WAIT_TIMEOUT alone: the library has timeouts of its own only if
     * asked for; ours, on c->timer, ends it anyway */
    if (events == 0)
        return;
    ev_io_set(&c->io, mysql_get_socket(c->mysql), events);
    ev_io_start(c->pool->loop, &c->io);
}

static void on_retry(nw_timer *timer, void *privdata);

/* the client library in the middle of a query is a call of it that waits:
 * what it has read so far is in there, and mysql_close does not free it. so
 * the call goes on, on a socket that is shut down, and ends with an error
 * and nothing left behind */
static void end_step(as_mysql_conn *c)
{
    int ready = MYSQL_WAIT_READ | MYSQL_WAIT_WRITE, wait, ret;
    MYSQL_RES *res = NULL;
    do {
        switch (c->query.op) {
        case OP_QUERY:
            wait = mysql_real_query_cont(&ret, c->mysql, ready);
            break;
        case OP_STORE:
        case OP_STORE_MORE:
            wait = mysql_store_result_cont(&res, c->mysql, ready);
            break;
        case OP_NEXT:
            wait = mysql_next_result_cont(&ret, c->mysql, ready);
            break;
        default:
            wait = 0;
            break;
        }
    } while (wait);
    if (res)
        mysql_free_result(res);
}

/* the socket is shut down first: in the middle of a query the protocol is
 * out of step, and mysql_close would say goodbye on it (COM_QUIT) and could
 * wait. gracefully only an idle connection, at the end of the pool */
static void conn_drop(as_mysql_conn *c, bool graceful)
{
    if (!graceful) {
        int fd = mysql_get_socket(c->mysql);
        if (fd >= 0)
            shutdown(fd, SHUT_RDWR);
        end_step(c);
    }
    mysql_close(c->mysql);
    c->mysql = NULL;
    c->query.op = OP_NONE;
}

/* closed: the query on it, if any, is told with status. connected again
 * after reconnect seconds; 0: in the next turn of the loop, still up */
static void conn_close(as_mysql_conn *c, as_mysql_status status, const char *message, double reconnect)
{
    as_mysql_pool *pool = c->pool;
    ev_io_stop(pool->loop, &c->io);
    nw_timer_stop(&c->timer);
    if (c->addr.dns) {
        nw_dns_cancel(c->addr.dns);
        c->addr.dns = NULL;
    }
    if (c->query.res) {
        mysql_free_result(c->query.res);
        c->query.res = NULL;
    }
    if (c->mysql)
        conn_drop(c, false);
    /* not before: the library may still have been sending it */
    free(c->query.text);
    c->query.text = NULL;
    c->unsure = false;
    c->state = reconnect > 0 ? DOWN : START;
    if (c->held)
        c->lost = true;
    request *q = c->query.request;
    c->query.request = NULL;
    nw_timer_set(&c->timer, reconnect, false, on_retry, c);
    nw_timer_start(&c->timer);
    if (q)
        request_fail(pool, q, status, message);
}

static void conn_fail(as_mysql_conn *c, as_mysql_status status, const char *what, const char *detail)
{
    as_mysql_pool *pool = c->pool;
    char message[512];
    snprintf(message, sizeof(message), "%s: %s", what, detail ? detail : c->mysql ? mysql_error(c->mysql) : "out of memory");
    if ((c->state == RESOLVING || c->state == CONNECTING) && c->addr.next < c->addr.count) {
        /* the next address of the lookup, in the next turn of the loop */
        conn_close(c, status, message, 0);
        return;
    }
    if (pool->cfg.on_error)
        pool->cfg.on_error(message);
    conn_close(c, status, message, pool->cfg.retry);
    if (!pool_up(pool))
        fail_waiting(pool, AS_MYSQL_CONN_LOST, message);
}

static void on_retry(nw_timer *timer, void *privdata)
{
    conn_connect(privdata);
}

static void on_timeout(nw_timer *timer, void *privdata)
{
    as_mysql_conn *c = privdata;
    if (c->state == CONNECTING) {
        conn_fail(c, AS_MYSQL_CONN_LOST, "connect", "no answer in time");
        return;
    }
    /* closing it is the one way to stop it that does not block */
    conn_close(c, AS_MYSQL_TIMEOUT, "no answer in time", 0);
}

/* one statement and no more, by its first word: if it fails, it leaves no
 * transaction open that it began. others may, as they run several: a CALL
 * whose procedure fails after its START TRANSACTION, EXECUTE, BEGIN NOT
 * ATOMIC */
static bool is_single(const char *sql)
{
    static const char *const words[] = { "SELECT", "INSERT", "UPDATE", "DELETE", "REPLACE" };
    sql += strspn(sql, " \t\r\n(");
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
        size_t len = strlen(words[i]);
        if (strncasecmp(sql, words[i], len) == 0 && !isalnum((unsigned char)sql[len]) && sql[len] != '_')
            return true;
    }
    return false;
}

static void conn_step(as_mysql_conn *c, int ready);

static void on_check(nw_timer *timer, void *privdata)
{
    as_mysql_conn *c = privdata;
    nw_timer_set(&c->timer, c->pool->cfg.timeout, false, on_timeout, c);
    nw_timer_start(&c->timer);
    c->query.text = strdup("DO 0");
    if (c->query.text == NULL) {
        conn_fail(c, AS_MYSQL_CONN_LOST, "query", "out of memory");
        return;
    }
    c->query.op = OP_QUERY;
    conn_step(c, -1);
}

/* is it inside a transaction? the server says so with every OK, but not
 * with an error. after one that leaves it open, a statement that does
 * nothing, of nobody: conn_done looks at what comes back. from the loop, as
 * this may be inside a call of the caller (as_mysql_conn_release) */
static void conn_check(as_mysql_conn *c)
{
    c->state = BUSY;
    nw_timer_stop(&c->timer);
    nw_timer_set(&c->timer, 0, false, on_check, c);
    nw_timer_start(&c->timer);
}

/* an error of the client library (2000 to 2999: the connection) or of the
 * server (the statement, the connection is fine) */
static void conn_error(as_mysql_conn *c, const char *what)
{
    unsigned int error = mysql_errno(c->mysql);
    request *q = c->query.request;
    if ((error >= CR_MIN_ERROR && error <= CR_MAX_ERROR) || q == NULL) {
        conn_fail(c, AS_MYSQL_CONN_LOST, what, NULL);
        return;
    }
    if (!is_single(q->sql))
        c->unsure = true;
    char message[512];
    snprintf(message, sizeof(message), "%s", mysql_error(c->mysql));
    char sqlstate[8];
    snprintf(sqlstate, sizeof(sqlstate), "%s", mysql_sqlstate(c->mysql));
    c->query.request = NULL;
    c->query.op = OP_NONE;
    c->state = IDLE;
    nw_timer_stop(&c->timer);
    watch(c, MYSQL_WAIT_READ);
    free(c->query.text);
    c->query.text = NULL;
    if (c->query.res) {
        mysql_free_result(c->query.res);
        c->query.res = NULL;
    }
    as_mysql_reply reply = { AS_MYSQL_SQL_ERROR, NULL, 0, 0, error, sqlstate, message };
    request_answer(c->pool, q, &reply);
    if (!c->held && c->state == IDLE && c->unsure) {
        conn_check(c);
        return;
    }
    conn_next(c);
}

/* inside a transaction, or with autocommit off, so that the next statement
 * opens one: not for the next user as it is */
static bool in_transaction(as_mysql_conn *c)
{
    unsigned int status = 0;
    if (mariadb_get_infov(c->mysql, MARIADB_CONNECTION_SERVER_STATUS, &status) != 0)
        return true;
    return (status & SERVER_STATUS_IN_TRANS) != 0 || (status & SERVER_STATUS_AUTOCOMMIT) == 0;
}

/* the answer is all there */
static void conn_done(as_mysql_conn *c)
{
    request *q = c->query.request;
    MYSQL_RES *res = c->query.res;
    c->query.request = NULL;
    c->query.res = NULL;
    c->query.op = OP_NONE;
    c->state = IDLE;
    nw_timer_stop(&c->timer);
    watch(c, MYSQL_WAIT_READ);
    free(c->query.text);
    c->query.text = NULL;
    c->unsure = false;
    if (q) {
        as_mysql_reply reply = { AS_MYSQL_OK, res, c->query.affected_rows, c->query.insert_id, 0, "", "" };
        request_answer(c->pool, q, &reply);
    }
    if (res)
        mysql_free_result(res);
    if (!c->held && c->state == IDLE && in_transaction(c)) {
        /* a BEGIN on the pool, not on an acquired connection: what comes
         * next on it, from anyone, would be inside that transaction */
        char message[] = "query: left its connection inside a transaction (BEGIN goes on an "
            "acquired connection), closed";
        if (c->pool->cfg.on_error)
            c->pool->cfg.on_error(message);
        conn_close(c, AS_MYSQL_CONN_LOST, message, 0);
        return;
    }
    /* the callback may have put a query on it already */
    conn_next(c);
}

/* the steps of a query, each started or continued: wait is what the
 * library still waits for, 0 when the step is done */
static void conn_step(as_mysql_conn *c, int ready)
{
    for (;;) {
        int wait = 0, ret = 0;
        MYSQL_RES *res = NULL;
        switch (c->query.op) {
        case OP_QUERY:
            wait = ready < 0 ? mysql_real_query_start(&ret, c->mysql, c->query.text, strlen(c->query.text))
                : mysql_real_query_cont(&ret, c->mysql, ready);
            if (wait)
                break;
            if (ret) {
                conn_error(c, "query");
                return;
            }
            c->query.op = OP_STORE;
            ready = -1;
            continue;
        case OP_STORE:
        case OP_STORE_MORE:
            wait = ready < 0 ? mysql_store_result_start(&res, c->mysql) : mysql_store_result_cont(&res, c->mysql, ready);
            if (wait)
                break;
            /* the connection may break while the rows come: the library has
             * forgotten then that there were to be any */
            if (res == NULL && (mysql_errno(c->mysql) != 0 || mysql_field_count(c->mysql) != 0)) {
                conn_error(c, "result");
                return;
            }
            if (c->query.op == OP_STORE) {
                c->query.res = res;
                c->query.affected_rows = mysql_affected_rows(c->mysql);
                c->query.insert_id = mysql_insert_id(c->mysql);
            } else if (res) {
                /* the further results of a CALL: read, and dropped */
                mysql_free_result(res);
            }
            if (!mysql_more_results(c->mysql)) {
                conn_done(c);
                return;
            }
            c->query.op = OP_NEXT;
            ready = -1;
            continue;
        case OP_NEXT:
            wait = ready < 0 ? mysql_next_result_start(&ret, c->mysql) : mysql_next_result_cont(&ret, c->mysql, ready);
            if (wait)
                break;
            /* -1: there is none; or it broke off, with an error set */
            if (ret > 0 || (ret < 0 && mysql_errno(c->mysql) != 0)) {
                conn_error(c, "result");
                return;
            }
            if (ret < 0) {
                conn_done(c);
                return;
            }
            c->query.op = OP_STORE_MORE;
            ready = -1;
            continue;
        default:
            return;
        }
        watch(c, wait);
        return;
    }
}

/* the query is put together and started; from the loop */
static void conn_begin(as_mysql_conn *c)
{
    request *q = c->query.request;
    double left = q->deadline - nw_loop_monotonic();
    nw_timer_stop(&c->timer);
    nw_timer_set(&c->timer, left > 0 ? left : 0, false, on_timeout, c);
    nw_timer_start(&c->timer);
    c->query.text = build_text(c->mysql, q);
    if (c->query.text == NULL) {
        conn_fail(c, AS_MYSQL_CONN_LOST, "query", "out of memory");
        return;
    }
    c->query.op = OP_QUERY;
    conn_step(c, -1);
}

static void on_begin(nw_timer *timer, void *privdata)
{
    conn_begin(privdata);
}

/* now, from the loop; later, in the next turn of it, from a call of the
 * caller (as_mysql_conn_query), whose callback must not be called inside it */
static void conn_send(as_mysql_conn *c, request *q, bool now)
{
    c->query.request = q;
    c->state = BUSY;
    c->query.affected_rows = c->query.insert_id = 0;
    if (now) {
        conn_begin(c);
        return;
    }
    nw_timer_stop(&c->timer);
    nw_timer_set(&c->timer, 0, false, on_begin, c);
    nw_timer_start(&c->timer);
}

static void conn_connected(as_mysql_conn *c)
{
    /* up: the next connect looks the name up again */
    c->addr.next = c->addr.count;
    c->query.op = OP_NONE;
    c->state = IDLE;
    c->up_since = nw_loop_monotonic();
    nw_timer_stop(&c->timer);
    watch(c, MYSQL_WAIT_READ);
    conn_next(c);
}

static void conn_connect_step(as_mysql_conn *c, int ready)
{
    as_mysql_cfg *cfg = &c->pool->cfg;
    MYSQL *ret = NULL;
    int wait;
    if (ready < 0) {
        const char *host = c->pool->connect.lookup ? c->addr.hostaddr : cfg->host;
        wait = mysql_real_connect_start(&ret, c->mysql, host, cfg->user, cfg->password, cfg->database,
                cfg->port, cfg->unix_socket, 0);
    } else {
        wait = mysql_real_connect_cont(&ret, c->mysql, ready);
    }
    if (wait) {
        watch(c, wait);
        return;
    }
    if (ret == NULL) {
        conn_fail(c, AS_MYSQL_CONN_LOST, "connect", NULL);
        return;
    }
    conn_connected(c);
}

static void on_io(struct ev_loop *loop, ev_io *io, int events)
{
    as_mysql_conn *c = (as_mysql_conn *)io;
    int ready = (events & EV_READ ? MYSQL_WAIT_READ : 0) | (events & EV_WRITE ? MYSQL_WAIT_WRITE : 0);
    switch (c->state) {
    case CONNECTING:
        conn_connect_step(c, ready);
        break;
    case BUSY:
        conn_step(c, ready);
        break;
    case IDLE:
        /* nothing is waited for: the server closed it (wait_timeout), or
         * broke it. connected again at once; but not if it came up just now,
         * or a server that takes logins and hangs up (a proxy with nothing
         * behind it) would see nothing else */
        if (nw_loop_monotonic() - c->up_since < c->pool->cfg.retry)
            conn_fail(c, AS_MYSQL_CONN_LOST, "connection", "closed by the server");
        else
            conn_close(c, AS_MYSQL_CONN_LOST, "closed by the server", 0);
        break;
    }
}

static void conn_start(as_mysql_conn *c)
{
    as_mysql_pool *pool = c->pool;
    c->mysql = mysql_init(NULL);
    if (c->mysql == NULL) {
        conn_fail(c, AS_MYSQL_CONN_LOST, "connect", "out of memory");
        return;
    }
    mysql_options(c->mysql, MYSQL_OPT_NONBLOCK, 0);
    mysql_options(c->mysql, MYSQL_SET_CHARSET_NAME, pool->cfg.charset);
    c->state = CONNECTING;
    nw_timer_stop(&c->timer);
    nw_timer_set(&c->timer, pool->cfg.timeout, false, on_timeout, c);
    nw_timer_start(&c->timer);
    conn_connect_step(c, -1);
}

/* the addresses of a lookup, kept, to try one after the other */
static bool keep_addrs(as_mysql_conn *c, nw_addr *addrs, uint32_t count)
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
static void next_addr(as_mysql_conn *c)
{
    nw_addr *a = &c->addr.list[c->addr.next++];
    const void *ip = a->family == AF_INET6 ? (const void *)&a->in6.sin6_addr : (const void *)&a->in.sin_addr;
    inet_ntop(a->family == AF_INET6 ? AF_INET6 : AF_INET, ip, c->addr.hostaddr, sizeof(c->addr.hostaddr));
}

static void on_resolved(int error, nw_addr *addrs, uint32_t count, void *privdata)
{
    as_mysql_conn *c = privdata;
    c->addr.dns = NULL;
    if (error) {
        conn_fail(c, AS_MYSQL_CONN_LOST, "lookup", nw_dns_strerror(error));
        return;
    }
    if (!keep_addrs(c, addrs, count)) {
        conn_fail(c, AS_MYSQL_CONN_LOST, "lookup", "out of memory");
        return;
    }
    next_addr(c);
    conn_start(c);
}

static void conn_connect(as_mysql_conn *c)
{
    as_mysql_pool *pool = c->pool;
    if (!pool->connect.lookup) {
        conn_start(c);
        return;
    }
    if (c->addr.next < c->addr.count) {
        /* the one before failed */
        next_addr(c);
        conn_start(c);
        return;
    }
    c->addr.count = c->addr.next = 0;
    c->state = RESOLVING;
    c->addr.dns = nw_dns_resolve(pool->cfg.host, 0, on_resolved, c);
    if (c->addr.dns == NULL)
        conn_fail(c, AS_MYSQL_CONN_LOST, "lookup", pool->cfg.host);
}

static void conn_next(as_mysql_conn *c)
{
    as_mysql_pool *pool = c->pool;
    while (c->state == IDLE && !c->held && pool->queue.head) {
        request *q = queue_pop(pool);
        if (q->deadline <= nw_loop_monotonic()) {
            request_fail(pool, q, AS_MYSQL_TIMEOUT, "waited too long for a connection");
            continue;
        }
        if (q->kind == QUERY) {
            conn_send(c, q, true);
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
    as_mysql_pool *pool = privdata;
    for (uint32_t i = 0; i < pool->cfg.size && pool->queue.head; ++i)
        conn_next(&pool->conns[i]);
}

static void kick(as_mysql_pool *pool)
{
    if (nw_timer_active(&pool->timer.kick))
        return;
    /* not active, it may have fired and wait to be called in this turn */
    nw_timer_stop(&pool->timer.kick);
    nw_timer_set(&pool->timer.kick, 0, false, on_kick, pool);
    nw_timer_start(&pool->timer.kick);
}

/* a name to look up: not an address, not localhost (the socket) */
static bool is_name(const char *host)
{
    if (host == NULL || host[0] == 0 || strcmp(host, "localhost") == 0)
        return false;
    unsigned char buf[sizeof(struct in6_addr)];
    return inet_pton(AF_INET, host, buf) != 1 && inet_pton(AF_INET6, host, buf) != 1;
}

static char *copy(const char *s)
{
    return s ? strdup(s) : NULL;
}

static void cfg_free(as_mysql_cfg *cfg)
{
    free((char *)cfg->host);
    free((char *)cfg->user);
    free((char *)cfg->password);
    free((char *)cfg->database);
    free((char *)cfg->unix_socket);
    free((char *)cfg->charset);
}

as_mysql_pool *as_mysql_create(as_mysql_cfg *cfg)
{
    if (cfg->host == NULL || cfg->user == NULL)
        return NULL;
    nw_loop_init();
    as_mysql_pool *pool = calloc(1, sizeof(as_mysql_pool));
    if (pool == NULL)
        return NULL;
    pool->loop = nw_default_loop;
    pool->cfg = *cfg;
    as_mysql_cfg *c = &pool->cfg;
    c->host = copy(cfg->host);
    c->user = copy(cfg->user);
    c->password = copy(cfg->password);
    c->database = copy(cfg->database);
    c->unix_socket = copy(cfg->unix_socket);
    c->charset = copy(cfg->charset ? cfg->charset : "utf8mb4");
    if (c->size == 0)
        c->size = DEFAULT_SIZE;
    if (c->max_waiting == 0)
        c->max_waiting = DEFAULT_MAX_WAITING;
    if (c->timeout <= 0)
        c->timeout = DEFAULT_TIMEOUT;
    if (c->retry <= 0)
        c->retry = DEFAULT_RETRY;
    if (c->port == 0)
        c->port = DEFAULT_PORT;
    pool->conns = calloc(c->size, sizeof(as_mysql_conn));
    if (pool->conns == NULL || c->host == NULL || c->user == NULL || c->charset == NULL ||
            (cfg->password && c->password == NULL) || (cfg->database && c->database == NULL) ||
            (cfg->unix_socket && c->unix_socket == NULL)) {
        cfg_free(c);
        free(pool->conns);
        free(pool);
        return NULL;
    }
    pool->connect.lookup = is_name(c->host);

    nw_timer_set(&pool->timer.tick, c->timeout / 10 < 1 ? c->timeout / 10 : 1, true, on_tick, pool);
    nw_timer_start(&pool->timer.tick);
    nw_timer_set(&pool->timer.kick, 0, false, on_kick, pool);
    for (uint32_t i = 0; i < c->size; ++i) {
        as_mysql_conn *conn = &pool->conns[i];
        conn->pool = pool;
        conn->state = DOWN;
        ev_io_init(&conn->io, on_io, -1, EV_READ);
        nw_timer_set(&conn->timer, c->retry, false, on_retry, conn);
    }
    for (uint32_t i = 0; i < c->size; ++i)
        conn_connect(&pool->conns[i]);
    return pool;
}

int as_mysql_query(as_mysql_pool *pool, const char *sql, int nparams, const char *const *params,
        as_mysql_callback callback, void *privdata)
{
    if (pool->releasing || sql == NULL || nparams < 0 || !marks_fit(sql, nparams) ||
            pool->queue.waiting >= pool->cfg.max_waiting || !pool_up(pool))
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

int as_mysql_acquire(as_mysql_pool *pool, as_mysql_acquire_callback callback, void *privdata)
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

int as_mysql_conn_query(as_mysql_conn *c, const char *sql, int nparams, const char *const *params,
        as_mysql_callback callback, void *privdata)
{
    if (!c->held || c->lost || c->state != IDLE || c->pool->releasing || sql == NULL || nparams < 0 ||
            !marks_fit(sql, nparams))
        return -1;
    request *q = request_new(c->pool, sql, nparams, params);
    if (q == NULL)
        return -1;
    q->callback = callback;
    q->privdata = privdata;
    conn_send(c, q, false);
    return 0;
}

void as_mysql_conn_release(as_mysql_conn *c)
{
    if (!c->held || c->pool->releasing)
        return;
    c->held = false;
    if (c->lost) {
        c->lost = false;
        kick(c->pool);
        return;
    }
    if (c->state == BUSY) {
        conn_close(c, AS_MYSQL_CONN_LOST, "given back with a query on it", 0);
        return;
    }
    if (c->state == IDLE && c->unsure) {
        conn_check(c);
        return;
    }
    if (c->state == IDLE && in_transaction(c)) {
        conn_close(c, AS_MYSQL_CONN_LOST, "given back inside a transaction", 0);
        return;
    }
    kick(c->pool);
}

void as_mysql_get_stats(as_mysql_pool *pool, as_mysql_stats *stats)
{
    memset(stats, 0, sizeof(*stats));
    stats->size = pool->cfg.size;
    stats->up = stats->busy = stats->held = 0;
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        as_mysql_conn *c = &pool->conns[i];
        stats->up += c->state == IDLE || c->state == BUSY;
        stats->busy += c->state == BUSY;
        stats->held += c->held;
    }
    stats->waiting = pool->queue.waiting;
}

void as_mysql_release(as_mysql_pool *pool)
{
    pool->releasing = true;
    nw_timer_stop(&pool->timer.tick);
    nw_timer_stop(&pool->timer.kick);
    request *inflight = NULL;
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        as_mysql_conn *c = &pool->conns[i];
        ev_io_stop(pool->loop, &c->io);
        nw_timer_stop(&c->timer);
        if (c->addr.dns)
            nw_dns_cancel(c->addr.dns);
        if (c->query.res)
            mysql_free_result(c->query.res);
        if (c->mysql)
            conn_drop(c, c->state == IDLE);
        free(c->query.text);
        /* cleared before any callback: one may give its connection back */
        c->query.res = NULL;
        c->query.text = NULL;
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
        request_fail(pool, inflight, AS_MYSQL_SHUTDOWN, "shutting down");
        inflight = next;
    }
    fail_waiting(pool, AS_MYSQL_SHUTDOWN, "shutting down");
    cfg_free(&pool->cfg);
    free(pool->conns);
    free(pool);
}
