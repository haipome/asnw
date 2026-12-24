/*
 * Redis client on the loop, see as_redis.h.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <strings.h>
# include <stdarg.h>
# include <ctype.h>
# include <arpa/inet.h>
# include <hiredis/adapters/libev.h>

# include "nw_loop.h"
# include "nw_timer.h"
# include "nw_dns.h"
# include "as_redis.h"

# define DEFAULT_PORT        6379
# define DEFAULT_SIZE        2
# define DEFAULT_MAX_PENDING 100000
# define DEFAULT_TIMEOUT     5.0
# define DEFAULT_RETRY       1.0
/* the command in words, for on_done */
# define TEXT_MAX            256
# define TEXT_ARG_MAX        64

/* DOWN: broken, tried again later. START: closed on purpose, connected again
 * in the next turn of the loop, so up as far as the pool goes. HELLO: AUTH
 * and SELECT are on their way */
enum { DOWN, START, RESOLVING, CONNECTING, HELLO, UP };

/* a command or a batch, that waits or is on a connection */
typedef struct as_redis_request {
    struct as_redis_request *next;
    char **cmds;
    size_t *lens;
    uint32_t count;
    /* answers come one per command: an answer, or NULL when the connection
     * went away */
    uint32_t got;
    redisReply **replies;
    bool lost;
    as_redis_callback callback;
    void *privdata;
    /* nw_loop_monotonic() when it was asked for, by when it times out */
    double start;
    double deadline;
} request;

static void conn_connect(as_redis_conn *c);
static void on_kick(nw_timer *timer, void *privdata);

/*
 * commands, in the form of the protocol: *<argc>\r\n, then $<len>\r\n<arg>\r\n
 * for each argument. made by hiredis, so well formed
 */

/* the next argument, from *p on: false at the end */
static bool next_arg(const char **p, const char *end, const char **arg, size_t *len)
{
    const char *s = *p;
    if (s >= end || *s != '$')
        return false;
    char *after;
    unsigned long n = strtoul(s + 1, &after, 10);
    if (after + 2 > end || (size_t)(end - after - 2) < n + 2)
        return false;
    *arg = after + 2;
    *len = n;
    *p = after + 2 + n + 2;
    return true;
}

/* the start of the first argument, and how many there are */
static const char *first_arg(const char *cmd, size_t len, long *argc)
{
    if (len < 4 || cmd[0] != '*')
        return NULL;
    char *after;
    *argc = strtol(cmd + 1, &after, 10);
    if (*argc <= 0 || after + 2 > cmd + len)
        return NULL;
    return after + 2;
}

/* an argument of the command, upper case, cut to size: 0 its name, 1 the
 * first after it ... "" if there is none */
static void cmd_word(const char *cmd, size_t len, int index, char *word, size_t size)
{
    word[0] = 0;
    long argc;
    const char *p = first_arg(cmd, len, &argc);
    const char *arg;
    size_t n;
    if (p == NULL)
        return;
    for (int i = 0; i <= index; ++i) {
        if (!next_arg(&p, cmd + len, &arg, &n))
            return;
    }
    if (n >= size)
        n = size - 1;
    for (size_t i = 0; i < n; ++i)
        word[i] = toupper((unsigned char)arg[i]);
    word[n] = 0;
}

static bool word_in(const char *word, const char *const *list, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(word, list[i]) == 0)
            return true;
    }
    return false;
}

# define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* the connection is the pool's, so what changes it is refused */
static bool cmd_refused(const char *cmd, size_t len, const char *name)
{
    static const char *const refused[] = {
        "SUBSCRIBE", "PSUBSCRIBE", "SSUBSCRIBE", "UNSUBSCRIBE", "PUNSUBSCRIBE", "SUNSUBSCRIBE",
        "MONITOR", "SELECT", "AUTH", "HELLO", "WATCH", "UNWATCH", "QUIT", "RESET", "SYNC", "PSYNC",
        "READONLY", "READWRITE", "ASKING",
    };
    /* CLIENT: only what looks and does not change the connection it is
     * on. CLIENT REPLY OFF or SKIP would leave a command without an answer,
     * and every answer after it would go to the one before */
    static const char *const client_ok[] = {
        "ID", "INFO", "LIST", "KILL", "GETNAME", "PAUSE", "UNPAUSE", "UNBLOCK", "GETREDIR",
        "TRACKINGINFO", "HELP",
    };
    if (word_in(name, refused, COUNT(refused)))
        return true;
    if (strcmp(name, "CLIENT") == 0) {
        char sub[16];
        cmd_word(cmd, len, 1, sub, sizeof(sub));
        return !word_in(sub, client_ok, COUNT(client_ok));
    }
    return false;
}

/* refused ones out; MULTI ends in the same batch, by EXEC or DISCARD */
static bool cmds_allowed(char **cmds, size_t *lens, uint32_t count)
{
    bool in_multi = false;
    for (uint32_t i = 0; i < count; ++i) {
        char name[16];
        cmd_word(cmds[i], lens[i], 0, name, sizeof(name));
        if (name[0] == 0 || cmd_refused(cmds[i], lens[i], name))
            return false;
        if (strcmp(name, "MULTI") == 0) {
            if (in_multi)
                return false;
            in_multi = true;
        } else if (strcmp(name, "EXEC") == 0 || strcmp(name, "DISCARD") == 0) {
            if (!in_multi)
                return false;
            in_multi = false;
        }
    }
    return !in_multi;
}

/* the commands in words: the arguments with a space between, cut short */
static void request_text(request *q, char *text, size_t size)
{
    size_t used = 0;
    text[0] = 0;
    for (uint32_t i = 0; i < q->count && used + 4 < size; ++i) {
        if (i > 0)
            used += snprintf(text + used, size - used, "; ");
        long argc;
        const char *end = q->cmds[i] + q->lens[i];
        const char *p = first_arg(q->cmds[i], q->lens[i], &argc);
        const char *arg;
        size_t n;
        bool first = true;
        while (p && used + 4 < size && next_arg(&p, end, &arg, &n)) {
            if (!first)
                text[used++] = ' ';
            first = false;
            for (size_t k = 0; k < n && k < TEXT_ARG_MAX && used + 4 < size; ++k)
                text[used++] = isprint((unsigned char)arg[k]) ? arg[k] : '.';
            if (n > TEXT_ARG_MAX && used + 4 < size)
                used += snprintf(text + used, size - used, "...");
        }
        text[used] = 0;
    }
}

/*
 * requests
 */

static void request_free(request *q)
{
    for (uint32_t i = 0; i < q->count; ++i) {
        redisFreeCommand(q->cmds[i]);
        if (q->replies[i])
            freeReplyObject(q->replies[i]);
    }
    free(q->cmds);
    free(q->lens);
    free(q->replies);
    free(q);
}

/* the error among the answer of a command, NULL if there is none: the answer
 * itself; or, for an EXEC, that of a command of the transaction, which went
 * on after it */
static const char *reply_error(redisReply *r, const char *cmd, size_t len)
{
    if (r->type == REDIS_REPLY_ERROR)
        return r->str;
    if (r->type != REDIS_REPLY_ARRAY)
        return NULL;
    char name[16];
    cmd_word(cmd, len, 0, name, sizeof(name));
    if (strcmp(name, "EXEC") != 0)
        return NULL;
    for (size_t i = 0; i < r->elements; ++i) {
        if (r->element[i]->type == REDIS_REPLY_ERROR)
            return r->element[i]->str;
    }
    return NULL;
}

/* the callback of a request, and the request is gone */
static void request_answer(as_redis_pool *pool, request *q, as_redis_status status, const char *message)
{
    pool->queue.pending--;
    if (status == AS_REDIS_OK) {
        for (uint32_t i = 0; i < q->count; ++i) {
            const char *error = reply_error(q->replies[i], q->cmds[i], q->lens[i]);
            if (error) {
                status = AS_REDIS_ERROR;
                message = error;
                break;
            }
        }
    }
    bool answered = status == AS_REDIS_OK || status == AS_REDIS_ERROR;
    if (message == NULL)
        message = "";
    if (pool->cfg.on_done) {
        char text[TEXT_MAX];
        request_text(q, text, sizeof(text));
        pool->cfg.on_done(status, nw_loop_monotonic() - q->start, text, message);
    }
    as_redis_reply reply = {
        status,
        answered ? q->replies[q->count - 1] : NULL,
        answered ? q->replies : NULL,
        answered ? q->count : 0,
        message,
    };
    q->callback(&reply, q->privdata);
    request_free(q);
}

static void queue_push(as_redis_pool *pool, request *q)
{
    q->next = NULL;
    if (pool->queue.tail)
        pool->queue.tail->next = q;
    else
        pool->queue.head = q;
    pool->queue.tail = q;
    pool->queue.waiting++;
}

static request *queue_pop(as_redis_pool *pool)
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
static void fail_waiting(as_redis_pool *pool, as_redis_status status, const char *message)
{
    request *q = pool->queue.head;
    pool->queue.head = pool->queue.tail = NULL;
    pool->queue.waiting = 0;
    while (q) {
        request *next = q->next;
        request_answer(pool, q, status, message);
        q = next;
    }
}

/* a connection is up, or on its way up */
static bool pool_up(as_redis_pool *pool)
{
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        if (pool->conns[i].state != DOWN)
            return true;
    }
    return false;
}

/*
 * connections
 */

static void on_retry(nw_timer *timer, void *privdata)
{
    conn_connect(privdata);
}

/* closed: what was on it is told, by the callbacks of hiredis, inside this
 * call. connected again after reconnect seconds; 0: in the next turn of the
 * loop, still up */
static void conn_close(as_redis_conn *c, const char *why, double reconnect)
{
    nw_timer_stop(&c->timer);
    if (c->addr.dns) {
        nw_dns_cancel(c->addr.dns);
        c->addr.dns = NULL;
    }
    snprintf(c->life.why, sizeof(c->life.why), "%s", why);
    redisAsyncContext *ac = c->ac;
    if (ac) {
        /* first: so on_disconnect sees that it is ours */
        c->ac = NULL;
        redisAsyncFree(ac);
    }
    c->state = reconnect > 0 ? DOWN : START;
    nw_timer_set(&c->timer, reconnect, false, on_retry, c);
    nw_timer_start(&c->timer);
}

/* something went wrong: told, closed, tried again later */
static void conn_fail(as_redis_conn *c, const char *what, const char *detail)
{
    as_redis_pool *pool = c->pool;
    char message[512];
    snprintf(message, sizeof(message), "%s: %s", what, detail ? detail : "out of memory");
    if ((c->state == RESOLVING || c->state == CONNECTING) && c->addr.next < c->addr.count) {
        /* the next address of the lookup, in the next turn of the loop */
        conn_close(c, message, 0);
        return;
    }
    if (pool->cfg.on_error)
        pool->cfg.on_error(message);
    conn_close(c, message, pool->cfg.retry);
    if (!pool_up(pool))
        fail_waiting(pool, AS_REDIS_CONN_LOST, message);
}

static void kick(as_redis_pool *pool)
{
    if (nw_timer_active(&pool->timer.kick))
        return;
    /* not active, it may have fired and wait to be called in this turn */
    nw_timer_stop(&pool->timer.kick);
    nw_timer_set(&pool->timer.kick, 0, false, on_kick, pool);
    nw_timer_start(&pool->timer.kick);
}

static void conn_up(as_redis_conn *c)
{
    nw_timer_stop(&c->timer);
    c->state = UP;
    c->life.up_since = nw_loop_monotonic();
    c->life.why[0] = 0;
    kick(c->pool);
}

/* an answer, or NULL when the connection goes away: then all that is on
 * it gets one, in order, before on_disconnect */
static void on_reply(redisAsyncContext *ac, void *r, void *privdata)
{
    as_redis_conn *c = ac->data;
    as_redis_pool *pool = c->pool;
    request *q = privdata;
    if (r == NULL)
        q->lost = true;
    if (q->lost) {
        if (r)
            freeReplyObject(r);
    } else {
        q->replies[q->got] = r;
    }
    if (++q->got < q->count)
        return;

    /* the oldest on the connection, as answers come in order; but for one
     * that could not be given to hiredis */
    request **slot = &c->sent.head, *prev = NULL;
    while (*slot != q) {
        prev = *slot;
        slot = &(*slot)->next;
    }
    *slot = q->next;
    if (c->sent.tail == q)
        c->sent.tail = prev;
    c->sent.count--;
    if (!q->lost) {
        request_answer(pool, q, AS_REDIS_OK, NULL);
        return;
    }
    /* the ones that came, if some did, are of no use alone */
    for (uint32_t i = 0; i < q->count; ++i) {
        if (q->replies[i]) {
            freeReplyObject(q->replies[i]);
            q->replies[i] = NULL;
        }
    }
    if (pool->releasing)
        request_answer(pool, q, AS_REDIS_SHUTDOWN, "shutting down");
    else if (q->deadline <= nw_loop_monotonic())
        request_answer(pool, q, AS_REDIS_TIMEOUT, "no answer in time");
    else
        request_answer(pool, q, AS_REDIS_CONN_LOST, c->life.why[0] ? c->life.why : ac->errstr);
}

static void on_hello_failed(nw_timer *timer, void *privdata)
{
    as_redis_conn *c = privdata;
    conn_fail(c, "hello", c->life.why);
}

/* the answer of AUTH or SELECT */
static void on_hello(redisAsyncContext *ac, void *r, void *privdata)
{
    as_redis_conn *c = privdata;
    redisReply *reply = r;
    if (reply == NULL || c->life.hello < 0) {
        /* going away, or failed already */
        if (reply)
            freeReplyObject(reply);
        return;
    }
    if (reply->type == REDIS_REPLY_ERROR) {
        /* closed from the loop: this is inside hiredis */
        snprintf(c->life.why, sizeof(c->life.why), "%s", reply->str);
        c->life.hello = -1;
        nw_timer_stop(&c->timer);
        nw_timer_set(&c->timer, 0, false, on_hello_failed, c);
        nw_timer_start(&c->timer);
    } else if (--c->life.hello == 0) {
        conn_up(c);
    }
    freeReplyObject(reply);
}

static void on_connect(const redisAsyncContext *ac, int status)
{
    as_redis_conn *c = ac->data;
    as_redis_pool *pool = c->pool;
    if (status != REDIS_OK) {
        /* hiredis frees it, after this */
        c->ac = NULL;
        conn_fail(c, "connect", ac->errstr);
        return;
    }
    /* up: the next connect looks the name up again */
    c->addr.next = c->addr.count;
    c->state = HELLO;
    c->life.hello = 0;
    redisAsyncContext *nac = c->ac;
    int ret = REDIS_OK;
    if (pool->connect.password) {
        if (pool->connect.user)
            ret = redisAsyncCommand(nac, on_hello, c, "AUTH %s %s", pool->connect.user, pool->connect.password);
        else
            ret = redisAsyncCommand(nac, on_hello, c, "AUTH %s", pool->connect.password);
        c->life.hello += ret == REDIS_OK;
    }
    if (ret == REDIS_OK && pool->cfg.db) {
        ret = redisAsyncCommand(nac, on_hello, c, "SELECT %d", pool->cfg.db);
        c->life.hello += ret == REDIS_OK;
    }
    if (ret != REDIS_OK) {
        snprintf(c->life.why, sizeof(c->life.why), "out of memory");
        c->life.hello = -1;
        nw_timer_stop(&c->timer);
        nw_timer_set(&c->timer, 0, false, on_hello_failed, c);
        nw_timer_start(&c->timer);
        return;
    }
    if (c->life.hello == 0)
        conn_up(c);
}

static void on_disconnect(const redisAsyncContext *ac, int status)
{
    as_redis_conn *c = ac->data;
    if (c->ac != ac)
        /* closed by conn_close, which goes on from there */
        return;
    /* hiredis frees it, after this */
    c->ac = NULL;
    as_redis_pool *pool = c->pool;
    if (c->state == UP && nw_loop_monotonic() - c->life.up_since >= pool->cfg.retry) {
        /* the server closed it (a timeout, a restart, CLIENT KILL): told,
         * and connected again at once. if the server is down, that connect
         * fails, and the next waits retry */
        char message[512];
        snprintf(message, sizeof(message), "connection: %s", ac->errstr[0] ? ac->errstr : "closed");
        if (pool->cfg.on_error)
            pool->cfg.on_error(message);
        conn_close(c, message, 0);
        return;
    }
    /* soon after it came up, or before: not at once again, or a server that
     * takes connections and closes them would see nothing else */
    conn_fail(c, "connection", ac->errstr[0] ? ac->errstr : "closed");
}

static void on_connect_timeout(nw_timer *timer, void *privdata)
{
    as_redis_conn *c = privdata;
    if (c->state == CONNECTING || c->state == HELLO)
        conn_fail(c, "connect", "no answer in time");
}

static void conn_start(as_redis_conn *c, const char *addr)
{
    as_redis_pool *pool = c->pool;
    redisOptions options;
    memset(&options, 0, sizeof(options));
    if (addr[0] == '/')
        REDIS_OPTIONS_SET_UNIX(&options, addr);
    else
        REDIS_OPTIONS_SET_TCP(&options, addr, pool->cfg.port);
    /* the answers of a batch are kept until all are there */
    options.options |= REDIS_OPT_NOAUTOFREEREPLIES;
    /* before the call: an address may fail in it, and the next is tried */
    c->state = CONNECTING;
    redisAsyncContext *ac = redisAsyncConnectWithOptions(&options);
    if (ac == NULL || ac->err) {
        char detail[256];
        snprintf(detail, sizeof(detail), "%s", ac ? ac->errstr : "out of memory");
        redisAsyncFree(ac);
        conn_fail(c, "connect", detail);
        return;
    }
    ac->data = c;
    if (redisLibevAttach(pool->loop, ac) != REDIS_OK) {
        redisAsyncFree(ac);
        conn_fail(c, "connect", NULL);
        return;
    }
    redisAsyncSetConnectCallback(ac, on_connect);
    redisAsyncSetDisconnectCallback(ac, on_disconnect);
    c->ac = ac;
    c->life.why[0] = 0;
    nw_timer_stop(&c->timer);
    nw_timer_set(&c->timer, pool->cfg.timeout, false, on_connect_timeout, c);
    nw_timer_start(&c->timer);
}

/* the addresses of a lookup, kept, to try one after the other */
static bool keep_addrs(as_redis_conn *c, nw_addr *addrs, uint32_t count)
{
    free(c->addr.list);
    c->addr.list = malloc(count * sizeof(nw_addr));
    c->addr.count = c->addr.list ? count : 0;
    c->addr.next = 0;
    if (c->addr.list)
        memcpy(c->addr.list, addrs, count * sizeof(nw_addr));
    return c->addr.list != NULL;
}

/* the next address to try, into addr */
static void next_addr(as_redis_conn *c)
{
    nw_addr *a = &c->addr.list[c->addr.next++];
    const void *ip = a->family == AF_INET6 ? (const void *)&a->in6.sin6_addr : (const void *)&a->in.sin_addr;
    inet_ntop(a->family == AF_INET6 ? AF_INET6 : AF_INET, ip, c->addr.hostaddr, sizeof(c->addr.hostaddr));
}

static void on_resolved(int error, nw_addr *addrs, uint32_t count, void *privdata)
{
    as_redis_conn *c = privdata;
    c->addr.dns = NULL;
    if (error) {
        conn_fail(c, "lookup", nw_dns_strerror(error));
        return;
    }
    if (!keep_addrs(c, addrs, count)) {
        conn_fail(c, "lookup", "out of memory");
        return;
    }
    next_addr(c);
    conn_start(c, c->addr.hostaddr);
}

static void conn_connect(as_redis_conn *c)
{
    as_redis_pool *pool = c->pool;
    if (!pool->connect.lookup) {
        conn_start(c, pool->connect.host);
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
        conn_fail(c, "lookup", pool->connect.host);
}

/* on the connection, after what is on it already */
static void conn_send(as_redis_conn *c, request *q)
{
    q->next = NULL;
    if (c->sent.tail)
        c->sent.tail->next = q;
    else
        c->sent.head = q;
    c->sent.tail = q;
    c->sent.count++;
    for (uint32_t i = 0; i < q->count; ++i) {
        if (redisAsyncFormattedCommand(c->ac, on_reply, q, q->cmds[i], q->lens[i]) != REDIS_OK) {
            /* out of memory: the ones given to hiredis are answered by it,
             * the rest here */
            q->lost = true;
            snprintf(c->life.why, sizeof(c->life.why), "out of memory");
            uint32_t sent = i;
            for (; i < q->count; ++i)
                on_reply(c->ac, NULL, q);
            if (sent > 0)
                conn_close(c, "out of memory", 0);
            return;
        }
    }
}

/* the connection with the fewest on it */
static as_redis_conn *pool_pick(as_redis_pool *pool)
{
    as_redis_conn *best = NULL;
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        as_redis_conn *c = &pool->conns[i];
        if (c->state == UP && c->ac && (best == NULL || c->sent.count < best->sent.count))
            best = c;
    }
    return best;
}

/*
 * the pool
 */

static void on_kick(nw_timer *timer, void *privdata)
{
    as_redis_pool *pool = privdata;
    while (pool->queue.head) {
        as_redis_conn *c = pool_pick(pool);
        if (c == NULL)
            return;
        request *q = queue_pop(pool);
        if (q->deadline <= nw_loop_monotonic()) {
            request_answer(pool, q, AS_REDIS_TIMEOUT, "waited too long for a connection");
            continue;
        }
        conn_send(c, q);
    }
}

/* what waited too long, and connections whose oldest command did, every
 * tick */
static void on_tick(nw_timer *timer, void *privdata)
{
    as_redis_pool *pool = privdata;
    double now = nw_loop_monotonic();
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        as_redis_conn *c = &pool->conns[i];
        if (c->state == UP && c->sent.head && c->sent.head->deadline <= now)
            /* the one way to stop waiting for it; the ones behind it are
             * lost with it */
            conn_close(c, "closed, as a command before it got no answer in time", 0);
    }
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
        request_answer(pool, expired, AS_REDIS_TIMEOUT, "waited too long for a connection");
        expired = next;
    }
}

/* a name to look up: not an address, not a unix socket */
static bool is_name(const char *host)
{
    if (host[0] == '/')
        return false;
    unsigned char buf[sizeof(struct in6_addr)];
    return inet_pton(AF_INET, host, buf) != 1 && inet_pton(AF_INET6, host, buf) != 1;
}

static char *strdup_or_null(const char *s, bool *ok)
{
    if (s == NULL)
        return NULL;
    char *copy = strdup(s);
    if (copy == NULL)
        *ok = false;
    return copy;
}

as_redis_pool *as_redis_create(as_redis_cfg *cfg)
{
    if (cfg->host == NULL || cfg->host[0] == 0)
        return NULL;
    nw_loop_init();
    as_redis_pool *pool = calloc(1, sizeof(as_redis_pool));
    if (pool == NULL)
        return NULL;
    pool->loop = nw_default_loop;
    pool->cfg = *cfg;
    if (pool->cfg.port <= 0)
        pool->cfg.port = DEFAULT_PORT;
    if (pool->cfg.size == 0)
        pool->cfg.size = DEFAULT_SIZE;
    if (pool->cfg.max_pending == 0)
        pool->cfg.max_pending = DEFAULT_MAX_PENDING;
    if (pool->cfg.timeout <= 0)
        pool->cfg.timeout = DEFAULT_TIMEOUT;
    if (pool->cfg.retry <= 0)
        pool->cfg.retry = DEFAULT_RETRY;
    bool ok = true;
    pool->connect.host = strdup_or_null(cfg->host, &ok);
    pool->connect.user = strdup_or_null(cfg->user, &ok);
    pool->connect.password = strdup_or_null(cfg->password, &ok);
    pool->cfg.host = pool->cfg.user = pool->cfg.password = NULL;
    pool->conns = calloc(pool->cfg.size, sizeof(as_redis_conn));
    if (!ok || pool->conns == NULL) {
        free(pool->connect.host);
        free(pool->connect.user);
        free(pool->connect.password);
        free(pool->conns);
        free(pool);
        return NULL;
    }
    pool->connect.lookup = is_name(pool->connect.host);

    double tick = pool->cfg.timeout / 10 < 1 ? pool->cfg.timeout / 10 : 1;
    nw_timer_set(&pool->timer.tick, tick, true, on_tick, pool);
    nw_timer_start(&pool->timer.tick);
    nw_timer_set(&pool->timer.kick, 0, false, on_kick, pool);
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        as_redis_conn *c = &pool->conns[i];
        c->pool = pool;
        c->state = DOWN;
        nw_timer_set(&c->timer, pool->cfg.retry, false, on_retry, c);
    }
    for (uint32_t i = 0; i < pool->cfg.size; ++i)
        conn_connect(&pool->conns[i]);
    return pool;
}

/* the commands become the request's, if it is made */
static int pool_send(as_redis_pool *pool, char **cmds, size_t *lens, uint32_t count,
        as_redis_callback callback, void *privdata)
{
    if (pool->releasing || count == 0 || pool->queue.pending >= pool->cfg.max_pending || !pool_up(pool))
        return -1;
    if (!cmds_allowed(cmds, lens, count))
        return -1;
    request *q = calloc(1, sizeof(request));
    redisReply **replies = calloc(count, sizeof(redisReply *));
    if (q == NULL || replies == NULL) {
        free(q);
        free(replies);
        return -1;
    }
    q->cmds = cmds;
    q->lens = lens;
    q->count = count;
    q->replies = replies;
    q->callback = callback;
    q->privdata = privdata;
    q->start = nw_loop_monotonic();
    q->deadline = q->start + pool->cfg.timeout;
    pool->queue.pending++;
    queue_push(pool, q);
    kick(pool);
    return 0;
}

/* one command, made: as a batch of one */
static int send_one(as_redis_pool *pool, char *cmd, long long len, as_redis_callback callback, void *privdata)
{
    if (len < 0)
        return -1;
    char **cmds = malloc(sizeof(char *));
    size_t *lens = malloc(sizeof(size_t));
    if (cmds == NULL || lens == NULL) {
        free(cmds);
        free(lens);
        redisFreeCommand(cmd);
        return -1;
    }
    cmds[0] = cmd;
    lens[0] = len;
    if (pool_send(pool, cmds, lens, 1, callback, privdata) != 0) {
        redisFreeCommand(cmd);
        free(cmds);
        free(lens);
        return -1;
    }
    return 0;
}

int as_redis_command(as_redis_pool *pool, as_redis_callback callback, void *privdata, const char *format, ...)
{
    if (pool->releasing || format == NULL)
        return -1;
    char *cmd = NULL;
    va_list ap;
    va_start(ap, format);
    int len = redisvFormatCommand(&cmd, format, ap);
    va_end(ap);
    return send_one(pool, cmd, len, callback, privdata);
}

int as_redis_command_argv(as_redis_pool *pool, as_redis_callback callback, void *privdata,
        int argc, const char **argv, const size_t *argvlen)
{
    if (pool->releasing || argc <= 0)
        return -1;
    char *cmd = NULL;
    long long len = redisFormatCommandArgv(&cmd, argc, argv, argvlen);
    return send_one(pool, cmd, len, callback, privdata);
}

as_redis_batch *as_redis_batch_new(void)
{
    return calloc(1, sizeof(as_redis_batch));
}

static int batch_push(as_redis_batch *b, char *cmd, long long len)
{
    if (len < 0) {
        b->bad = true;
        return -1;
    }
    if (b->count == b->cap) {
        uint32_t cap = b->cap ? b->cap * 2 : 4;
        char **cmds = realloc(b->cmds, cap * sizeof(char *));
        if (cmds)
            b->cmds = cmds;
        size_t *lens = realloc(b->lens, cap * sizeof(size_t));
        if (lens)
            b->lens = lens;
        if (cmds == NULL || lens == NULL) {
            redisFreeCommand(cmd);
            b->bad = true;
            return -1;
        }
        b->cap = cap;
    }
    b->cmds[b->count] = cmd;
    b->lens[b->count] = len;
    b->count++;
    return 0;
}

int as_redis_batch_add(as_redis_batch *b, const char *format, ...)
{
    if (format == NULL) {
        b->bad = true;
        return -1;
    }
    char *cmd = NULL;
    va_list ap;
    va_start(ap, format);
    int len = redisvFormatCommand(&cmd, format, ap);
    va_end(ap);
    return batch_push(b, cmd, len);
}

int as_redis_batch_add_argv(as_redis_batch *b, int argc, const char **argv, const size_t *argvlen)
{
    if (argc <= 0) {
        b->bad = true;
        return -1;
    }
    char *cmd = NULL;
    long long len = redisFormatCommandArgv(&cmd, argc, argv, argvlen);
    return batch_push(b, cmd, len);
}

void as_redis_batch_free(as_redis_batch *b)
{
    if (b == NULL)
        return;
    for (uint32_t i = 0; i < b->count; ++i)
        redisFreeCommand(b->cmds[i]);
    free(b->cmds);
    free(b->lens);
    free(b);
}

int as_redis_batch_send(as_redis_pool *pool, as_redis_batch *b, as_redis_callback callback, void *privdata)
{
    if (b == NULL)
        return -1;
    if (b->bad || pool_send(pool, b->cmds, b->lens, b->count, callback, privdata) != 0) {
        as_redis_batch_free(b);
        return -1;
    }
    free(b);
    return 0;
}

void as_redis_get_stats(as_redis_pool *pool, as_redis_stats *stats)
{
    memset(stats, 0, sizeof(*stats));
    stats->size = pool->cfg.size;
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        as_redis_conn *c = &pool->conns[i];
        stats->up += c->state == UP;
        stats->sent += c->sent.count;
    }
    stats->waiting = pool->queue.waiting;
}

void as_redis_release(as_redis_pool *pool)
{
    pool->releasing = true;
    nw_timer_stop(&pool->timer.tick);
    nw_timer_stop(&pool->timer.kick);
    for (uint32_t i = 0; i < pool->cfg.size; ++i) {
        as_redis_conn *c = &pool->conns[i];
        /* what is on it is told AS_REDIS_SHUTDOWN, inside this */
        conn_close(c, "shutting down", 0);
        nw_timer_stop(&c->timer);
        free(c->addr.list);
    }
    fail_waiting(pool, AS_REDIS_SHUTDOWN, "shutting down");
    free(pool->connect.host);
    free(pool->connect.user);
    free(pool->connect.password);
    free(pool->conns);
    free(pool);
}
