/*
 * Example: a server that speaks a part of the protocol of redis, lists only,
 * with all of its data on one thread of its own, see nw_exe.h.
 *
 *   redis_list 4 'tcp@127.0.0.1:6379'      4 network threads
 *   redis-cli -p 6379 rpush q a b c
 *   printf 'LPUSH q hello\r\nLRANGE q 0 -1\r\n' | nc -q1 127.0.0.1 6379
 *
 * commands: lpush rpush lpop rpop llen lrange lindex blpop brpop, del exists
 * dbsize flushall, ping quit. a command is at most 1 MB, in the protocol of
 * redis (RESP), or as a line of words for nc and the like (inline).
 *
 * threads: the network threads of a nw_hub read the commands and hand each of
 * them to one exe, which holds all of the data and does them one after the
 * other, as redis does on its one thread: a command needs no lock and is never
 * seen half done. the exe answers by the id of the connection. every command
 * goes through the exe, even a ping or an unknown one: a network thread that
 * answered by itself could answer before the exe has answered the commands
 * that came before, and a client that sends many before it reads
 * (pipelining) needs the answers in order.
 *
 * blpop and brpop: a client that finds every one of its lists empty waits on
 * each of them, behind those that came before; a push to one of them hands
 * an element to the first that waits there. what such a client sends while it
 * waits is kept and done once it has its answer, as redis does. its timeout
 * is a timer of the exe thread, which is a loop thread like any other. a
 * network thread tells the exe when a connection closes, so that a client that
 * waits is forgotten and takes nothing.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <strings.h>
# include <signal.h>
# include <errno.h>

# include "nw_hub.h"
# include "nw_exe.h"
# include "nw_timer.h"
# include "nw_dict.h"

# define MAX_REQUEST_SIZE   (1024 * 1024)
# define MAX_INLINE_SIZE    (64 * 1024)
# define MAX_ARGS           (64 * 1024)
/* the line of a number in RESP: "*" or "$", digits, "\r\n" */
# define MAX_NUMBER_LINE    24
/* room for at least a few of the biggest commands */
# define EXE_QUEUE_SIZE     (8 * 1024 * 1024)
/* what a client that waits may send before it is closed */
# define MAX_DEFERRED_SIZE  (4 * 1024 * 1024)
/* the answer buffer of the exe that grew beyond this is given back */
# define OUT_KEEP_SIZE      (1024 * 1024)

/* read by jemalloc at start, MALLOC_CONF overrides it: see the README, the
 * allocator. not used when not linked with jemalloc */
const char *malloc_conf = "background_thread:true";

static nw_hub *hub;
static nw_exe *exe;

/* what a network thread hands to the exe, copied into its queue: the
 * lengths of the arguments, then the arguments one after the other */
enum {
    TASK_COMMAND,
    /* the connection is closed */
    TASK_CLOSE,
};

typedef struct task {
    uint64_t id;
    uint32_t kind;
    uint32_t argc;
    uint32_t lens[];
} task;

/* ---- on the thread of the exe: the data, nobody else touches it ---- */

typedef struct node {
    struct node *prev;
    struct node *next;
    uint32_t len;
    char data[];
} node;

struct client;
struct entry;

/* one client waiting on one key */
typedef struct waiter {
    struct waiter *prev;
    struct waiter *next;
    struct client *client;
    struct entry *entry;
} waiter;

/* a key, with its list and the clients that wait on it. it is kept while
 * either is not empty, or while it is in the ready list */
typedef struct entry {
    struct entry *hnext;
    uint64_t hash;
    node *head;
    node *tail;
    size_t count;
    waiter *first;
    waiter *last;
    /* pushed to while clients wait on it: in the ready list */
    bool ready;
    struct entry *rnext;
    uint32_t key_len;
    char key[];
} entry;

/* a task kept for later */
typedef struct deferred {
    struct deferred *next;
    size_t size;
    /* the task, aligned as in the queue of the exe */
    uint64_t data[];
} deferred;

/* a client that waits in a blpop or brpop, by the id of its connection */
typedef struct client {
    uint64_t id;
    /* brpop */
    bool right;
    nw_timer timer;
    /* what it sent since, in order */
    deferred *deferred;
    deferred **deferred_tail;
    size_t deferred_size;
    uint32_t waiter_count;
    waiter waiters[];
} client;

typedef struct arg {
    const char *s;
    uint32_t len;
} arg;

static entry **buckets;
/* a power of two */
static uint32_t bucket_count;
static uint32_t entry_count;
/* the keys with a list that is not empty */
static size_t key_count;
/* the keys pushed to while clients wait on them, served after the command */
static entry *ready_first;
static entry *ready_last;
/* the tasks of clients that got their answer, to be done in order */
static deferred *later_first;
static deferred **later_tail = &later_first;
/* id -> client, the clients that wait */
static nw_dict *clients;
static arg *args;
static uint32_t args_cap;
static bool quitting;

/*
 * the keys
 */

static uint64_t hash_key(const char *key, size_t size)
{
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < size; ++i) {
        h ^= (uint8_t)key[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static entry **find_slot(const char *key, uint32_t len, uint64_t hash)
{
    entry **slot = &buckets[hash & (bucket_count - 1)];
    while (*slot) {
        entry *e = *slot;
        if (e->hash == hash && e->key_len == len && memcmp(e->key, key, len) == 0)
            break;
        slot = &e->hnext;
    }
    return slot;
}

static entry *find(const arg *key)
{
    return *find_slot(key->s, key->len, hash_key(key->s, key->len));
}

/* at once, where redis moves its keys a few at a time: with millions of
 * keys every command waits for that one */
static void grow(void)
{
    uint32_t count = bucket_count * 2;
    entry **table = calloc(count, sizeof(entry *));
    /* longer chains, still right */
    if (table == NULL)
        return;
    for (uint32_t i = 0; i < bucket_count; ++i) {
        entry *e = buckets[i];
        while (e) {
            entry *next = e->hnext;
            entry **slot = &table[e->hash & (count - 1)];
            e->hnext = *slot;
            *slot = e;
            e = next;
        }
    }
    free(buckets);
    buckets = table;
    bucket_count = count;
}

/* NULL if out of memory */
static entry *find_or_add(const arg *key)
{
    uint64_t hash = hash_key(key->s, key->len);
    entry **slot = find_slot(key->s, key->len, hash);
    if (*slot)
        return *slot;
    entry *e = calloc(1, sizeof(entry) + key->len);
    if (e == NULL)
        return NULL;
    e->hash = hash;
    e->key_len = key->len;
    memcpy(e->key, key->s, key->len);
    *slot = e;
    if (++entry_count > bucket_count)
        grow();
    return e;
}

/* a key with nothing left goes */
static void release_if_unused(entry *e)
{
    if (e->count || e->first || e->ready)
        return;
    entry **slot = find_slot(e->key, e->key_len, e->hash);
    *slot = e->hnext;
    entry_count--;
    free(e);
}

/*
 * the lists
 */

static bool push(entry *e, const arg *value, bool left)
{
    node *n = malloc(sizeof(node) + value->len);
    if (n == NULL)
        return false;
    n->len = value->len;
    memcpy(n->data, value->s, value->len);
    if (left) {
        n->prev = NULL;
        n->next = e->head;
        if (e->head)
            e->head->prev = n;
        else
            e->tail = n;
        e->head = n;
    } else {
        n->next = NULL;
        n->prev = e->tail;
        if (e->tail)
            e->tail->next = n;
        else
            e->head = n;
        e->tail = n;
    }
    if (e->count++ == 0)
        key_count++;
    return true;
}

/* of a list that is not empty. the node is the caller's to free */
static node *pop(entry *e, bool left)
{
    node *n;
    if (left) {
        n = e->head;
        e->head = n->next;
        if (e->head)
            e->head->prev = NULL;
        else
            e->tail = NULL;
    } else {
        n = e->tail;
        e->tail = n->prev;
        if (e->tail)
            e->tail->next = NULL;
        else
            e->head = NULL;
    }
    if (--e->count == 0)
        key_count--;
    return n;
}

static void clear_list(entry *e)
{
    node *n = e->head;
    while (n) {
        node *next = n->next;
        free(n);
        n = next;
    }
    if (e->count)
        key_count--;
    e->head = NULL;
    e->tail = NULL;
    e->count = 0;
}

/* index is 0 .. count - 1; walked to from the nearer end */
static node *node_at(entry *e, size_t index)
{
    node *n;
    if (index < e->count / 2) {
        n = e->head;
        while (index--)
            n = n->next;
    } else {
        n = e->tail;
        for (size_t i = e->count - 1; i > index; --i)
            n = n->prev;
    }
    return n;
}

/*
 * the answers, put together for one command and sent at once
 */

static char *out;
static size_t out_size;
static size_t out_len;
static bool out_failed;

static void out_add(const void *data, size_t size)
{
    if (out_failed)
        return;
    if (out_len + size > out_size) {
        size_t want = (out_len + size) * 2;
        char *buf = realloc(out, want);
        if (buf == NULL) {
            out_failed = true;
            return;
        }
        out = buf;
        out_size = want;
    }
    memcpy(out + out_len, data, size);
    out_len += size;
}

static void reply_str(const char *s)
{
    out_add(s, strlen(s));
}

static void reply_number(char type, long long value)
{
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%c%lld\r\n", type, value);
    out_add(buf, len);
}

static void reply_int(long long value)
{
    reply_number(':', value);
}

static void reply_array(long long count)
{
    reply_number('*', count);
}

static void reply_bulk(const char *s, size_t len)
{
    reply_number('$', (long long)len);
    out_add(s, len);
    out_add("\r\n", 2);
}

static void reply_nil(void)
{
    reply_str("$-1\r\n");
}

static void reply_oom(void)
{
    reply_str("-ERR out of memory\r\n");
}

/* what was put together goes to the connection */
static void flush(uint64_t id)
{
    if (out_failed) {
        /* one answer for one command still: the client stays in step */
        out_failed = false;
        out_len = 0;
        reply_oom();
    }
    /* not queued: what comes later must not arrive without it */
    if (out_len > 0 && nw_hub_send(hub, id, out, out_len) < 0)
        nw_hub_close(hub, id);
    out_len = 0;
    /* an lrange of a long list made it grow: don't keep that */
    if (out_size > OUT_KEEP_SIZE) {
        free(out);
        out = NULL;
        out_size = 0;
    }
}

/*
 * the clients that wait
 */

static void mark_ready(entry *e)
{
    if (e->ready)
        return;
    e->ready = true;
    e->rnext = NULL;
    if (ready_last)
        ready_last->rnext = e;
    else
        ready_first = e;
    ready_last = e;
}

/* take it off its keys and its timer */
static void end_wait(client *c)
{
    nw_timer_stop(&c->timer);
    nw_dict_del(clients, c->id);
    for (uint32_t i = 0; i < c->waiter_count; ++i) {
        waiter *w = &c->waiters[i];
        entry *e = w->entry;
        if (w->prev)
            w->prev->next = w->next;
        else
            e->first = w->next;
        if (w->next)
            w->next->prev = w->prev;
        else
            e->last = w->prev;
        release_if_unused(e);
    }
}

/* it has its answer: what it sent since is done next */
static void resume(client *c)
{
    end_wait(c);
    if (c->deferred) {
        *later_tail = c->deferred;
        later_tail = c->deferred_tail;
    }
    free(c);
}

/* its connection is gone, or it went too far */
static void drop(client *c)
{
    end_wait(c);
    while (c->deferred) {
        deferred *next = c->deferred->next;
        free(c->deferred);
        c->deferred = next;
    }
    free(c);
}

static void on_timeout(nw_timer *timer, void *privdata);
static void settle(void);

static void block(uint64_t id, arg *keys, uint32_t count, bool right, double timeout)
{
    client *c = calloc(1, sizeof(client) + count * sizeof(waiter));
    if (c == NULL) {
        reply_oom();
        return;
    }
    c->id = id;
    c->right = right;
    c->deferred_tail = &c->deferred;
    nw_timer_set(&c->timer, timeout, false, on_timeout, c);
    if (nw_dict_add(clients, id, c) < 0) {
        free(c);
        reply_oom();
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        entry *e = find_or_add(&keys[i]);
        if (e == NULL) {
            drop(c);
            reply_oom();
            return;
        }
        waiter *w = &c->waiters[c->waiter_count++];
        w->client = c;
        w->entry = e;
        w->next = NULL;
        w->prev = e->last;
        if (e->last)
            e->last->next = w;
        else
            e->first = w;
        e->last = w;
    }
    /* 0: for as long as it takes */
    if (timeout > 0)
        nw_timer_start(&c->timer);
}

static void defer(client *c, task *t, size_t size)
{
    deferred *d = NULL;
    if (c->deferred_size + size <= MAX_DEFERRED_SIZE)
        d = malloc(sizeof(deferred) + size);
    if (d == NULL) {
        nw_hub_close(hub, c->id);
        drop(c);
        return;
    }
    d->next = NULL;
    d->size = size;
    memcpy(d->data, t, size);
    *c->deferred_tail = d;
    c->deferred_tail = &d->next;
    c->deferred_size += size;
}

/* hand out what was pushed to the keys that clients wait on, first come
 * first served */
static void serve(entry *e)
{
    /* e stays while it is served: it is still marked ready */
    while (e->count && e->first) {
        client *c = e->first->client;
        node *n = pop(e, !c->right);
        reply_array(2);
        reply_bulk(e->key, e->key_len);
        reply_bulk(n->data, n->len);
        flush(c->id);
        free(n);
        resume(c);
    }
    e->ready = false;
    release_if_unused(e);
}

static void on_timeout(nw_timer *timer, void *privdata)
{
    client *c = privdata;
    reply_str("*-1\r\n");
    flush(c->id);
    resume(c);
    settle();
}

/*
 * the commands, each answers into out
 */

/* a whole number the way redis takes it: digits, a "-" before them */
static bool parse_ll(const arg *a, long long *value)
{
    char buf[32];
    if (a->len == 0 || a->len >= sizeof(buf))
        return false;
    memcpy(buf, a->s, a->len);
    buf[a->len] = 0;
    if (buf[0] != '-' && (buf[0] < '0' || buf[0] > '9'))
        return false;
    char *end;
    errno = 0;
    *value = strtoll(buf, &end, 10);
    return errno == 0 && *end == 0;
}

static bool parse_timeout(const arg *a, double *value)
{
    char buf[64];
    if (a->len == 0 || a->len >= sizeof(buf))
        return false;
    memcpy(buf, a->s, a->len);
    buf[a->len] = 0;
    char *end;
    errno = 0;
    *value = strtod(buf, &end);
    /* nan and inf are no timeout */
    return errno == 0 && *end == 0 && *value == *value && *value < 1e15 && *value > -1e15;
}

static void do_ping(uint64_t id, arg *argv, uint32_t argc)
{
    if (argc == 2)
        reply_bulk(argv[1].s, argv[1].len);
    else
        reply_str("+PONG\r\n");
}

static void do_quit(uint64_t id, arg *argv, uint32_t argc)
{
    reply_str("+OK\r\n");
    quitting = true;
}

static void do_push(arg *argv, uint32_t argc, bool left)
{
    entry *e = find_or_add(&argv[1]);
    if (e == NULL) {
        reply_oom();
        return;
    }
    uint32_t i = 2;
    while (i < argc && push(e, &argv[i], left))
        ++i;
    if (i < argc)
        reply_oom();
    else
        reply_int(e->count);
    if (e->count && e->first)
        mark_ready(e);
    release_if_unused(e);
}

static void do_lpush(uint64_t id, arg *argv, uint32_t argc)
{
    do_push(argv, argc, true);
}

static void do_rpush(uint64_t id, arg *argv, uint32_t argc)
{
    do_push(argv, argc, false);
}

static void do_pop(arg *argv, bool left)
{
    entry *e = find(&argv[1]);
    if (e == NULL || e->count == 0) {
        reply_nil();
        return;
    }
    node *n = pop(e, left);
    reply_bulk(n->data, n->len);
    free(n);
    release_if_unused(e);
}

static void do_lpop(uint64_t id, arg *argv, uint32_t argc)
{
    do_pop(argv, true);
}

static void do_rpop(uint64_t id, arg *argv, uint32_t argc)
{
    do_pop(argv, false);
}

static void do_llen(uint64_t id, arg *argv, uint32_t argc)
{
    entry *e = find(&argv[1]);
    reply_int(e ? e->count : 0);
}

static void do_lrange(uint64_t id, arg *argv, uint32_t argc)
{
    long long start, stop;
    if (!parse_ll(&argv[2], &start) || !parse_ll(&argv[3], &stop)) {
        reply_str("-ERR value is not an integer or out of range\r\n");
        return;
    }
    entry *e = find(&argv[1]);
    long long count = e ? (long long)e->count : 0;
    /* from the end when below 0, and cut to the list */
    if (start < 0)
        start += count;
    if (stop < 0)
        stop += count;
    if (start < 0)
        start = 0;
    if (stop >= count)
        stop = count - 1;
    if (start > stop) {
        reply_str("*0\r\n");
        return;
    }
    reply_array(stop - start + 1);
    node *n = node_at(e, start);
    for (long long i = start; i <= stop; ++i, n = n->next)
        reply_bulk(n->data, n->len);
}

static void do_lindex(uint64_t id, arg *argv, uint32_t argc)
{
    long long index;
    if (!parse_ll(&argv[2], &index)) {
        reply_str("-ERR value is not an integer or out of range\r\n");
        return;
    }
    entry *e = find(&argv[1]);
    long long count = e ? (long long)e->count : 0;
    if (index < 0)
        index += count;
    if (index < 0 || index >= count) {
        reply_nil();
        return;
    }
    node *n = node_at(e, index);
    reply_bulk(n->data, n->len);
}

/* the first list of the keys that is not empty gives at once; when all are
 * empty, the client waits */
static void do_bpop(uint64_t id, arg *argv, uint32_t argc, bool left)
{
    double timeout;
    if (!parse_timeout(&argv[argc - 1], &timeout)) {
        reply_str("-ERR timeout is not a float or out of range\r\n");
        return;
    }
    if (timeout < 0) {
        reply_str("-ERR timeout is negative\r\n");
        return;
    }
    for (uint32_t i = 1; i < argc - 1; ++i) {
        entry *e = find(&argv[i]);
        if (e && e->count) {
            node *n = pop(e, left);
            reply_array(2);
            reply_bulk(e->key, e->key_len);
            reply_bulk(n->data, n->len);
            free(n);
            release_if_unused(e);
            return;
        }
    }
    block(id, argv + 1, argc - 2, !left, timeout);
}

static void do_blpop(uint64_t id, arg *argv, uint32_t argc)
{
    do_bpop(id, argv, argc, true);
}

static void do_brpop(uint64_t id, arg *argv, uint32_t argc)
{
    do_bpop(id, argv, argc, false);
}

static void do_del(uint64_t id, arg *argv, uint32_t argc)
{
    long long deleted = 0;
    for (uint32_t i = 1; i < argc; ++i) {
        entry *e = find(&argv[i]);
        if (e && e->count) {
            clear_list(e);
            deleted++;
            release_if_unused(e);
        }
    }
    reply_int(deleted);
}

static void do_exists(uint64_t id, arg *argv, uint32_t argc)
{
    long long found = 0;
    for (uint32_t i = 1; i < argc; ++i) {
        entry *e = find(&argv[i]);
        if (e && e->count)
            found++;
    }
    reply_int(found);
}

static void do_dbsize(uint64_t id, arg *argv, uint32_t argc)
{
    reply_int(key_count);
}

/* the clients that wait keep waiting */
static void do_flushall(uint64_t id, arg *argv, uint32_t argc)
{
    for (uint32_t i = 0; i < bucket_count; ++i) {
        entry **slot = &buckets[i];
        while (*slot) {
            entry *e = *slot;
            clear_list(e);
            if (e->first == NULL && !e->ready) {
                *slot = e->hnext;
                entry_count--;
                free(e);
            } else {
                slot = &e->hnext;
            }
        }
    }
    reply_str("+OK\r\n");
}

typedef struct command {
    const char *name;
    /* the number of arguments, the name with them: at least, at most (-1: no
     * limit) */
    int min;
    int max;
    void (*fn)(uint64_t id, arg *argv, uint32_t argc);
} command;

static const command commands[] = {
    { "lpush",    3, -1, do_lpush },
    { "rpush",    3, -1, do_rpush },
    { "lpop",     2,  2, do_lpop },
    { "rpop",     2,  2, do_rpop },
    { "llen",     2,  2, do_llen },
    { "lrange",   4,  4, do_lrange },
    { "lindex",   3,  3, do_lindex },
    { "blpop",    3, -1, do_blpop },
    { "brpop",    3, -1, do_brpop },
    { "del",      2, -1, do_del },
    { "exists",   2, -1, do_exists },
    { "dbsize",   1,  1, do_dbsize },
    { "flushall", 1,  1, do_flushall },
    { "ping",     1,  2, do_ping },
    { "quit",     1,  1, do_quit },
};

static void reply_unknown(const arg *name)
{
    /* the name as the client sent it, but nothing in it that breaks the line */
    char buf[64];
    size_t len = name->len < 32 ? name->len : 32;
    for (size_t i = 0; i < len; ++i) {
        char ch = name->s[i];
        buf[i] = (ch < 32 || ch > 126) ? '?' : ch;
    }
    buf[len] = 0;
    reply_str("-ERR unknown command '");
    reply_str(buf);
    reply_str("'\r\n");
}

static void run_command(task *t)
{
    if (t->argc > args_cap) {
        arg *a = realloc(args, t->argc * sizeof(arg));
        if (a == NULL) {
            reply_oom();
            return;
        }
        args = a;
        args_cap = t->argc;
    }
    const char *p = (const char *)&t->lens[t->argc];
    for (uint32_t i = 0; i < t->argc; ++i) {
        args[i].s = p;
        args[i].len = t->lens[i];
        p += t->lens[i];
    }

    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        const command *cmd = &commands[i];
        if (strlen(cmd->name) != args[0].len || strncasecmp(cmd->name, args[0].s, args[0].len) != 0)
            continue;
        if ((int)t->argc < cmd->min || (cmd->max >= 0 && (int)t->argc > cmd->max)) {
            reply_str("-ERR wrong number of arguments for '");
            reply_str(cmd->name);
            reply_str("' command\r\n");
        } else {
            cmd->fn(t->id, args, t->argc);
        }
        return;
    }
    reply_unknown(&args[0]);
}

/* one task: a command of a client that waits is kept for later */
static void run(task *t, size_t size)
{
    client *c = nw_dict_get(clients, t->id);
    if (t->kind == TASK_CLOSE) {
        if (c)
            drop(c);
        return;
    }
    if (c) {
        defer(c, t, size);
        return;
    }
    run_command(t);
    flush(t->id);
    if (quitting) {
        quitting = false;
        /* the +OK still arrives */
        nw_hub_shutdown(hub, t->id);
    }
}

/* after a task or a timeout: the keys that got elements for those who wait,
 * then what the clients that got theirs sent since, one command at a time,
 * as each of them may push or wait again */
static void settle(void)
{
    for (;;) {
        if (ready_first) {
            entry *e = ready_first;
            ready_first = e->rnext;
            if (ready_first == NULL)
                ready_last = NULL;
            serve(e);
        } else if (later_first) {
            deferred *d = later_first;
            later_first = d->next;
            if (later_first == NULL)
                later_tail = &later_first;
            run((task *)d->data, d->size);
            free(d);
        } else {
            break;
        }
    }
}

static int on_exe_start(nw_exe *x)
{
    bucket_count = 1024;
    buckets = calloc(bucket_count, sizeof(entry *));
    clients = nw_dict_create(0);
    return buckets && clients ? 0 : -1;
}

static void on_task(nw_exe *x, void *data, size_t size)
{
    run(data, size);
    settle();
}

static void free_deferred(deferred *d)
{
    while (d) {
        deferred *next = d->next;
        free(d);
        d = next;
    }
}

static void on_exe_stop(nw_exe *x)
{
    if (clients) {
        nw_dict_iterator iter;
        nw_dict_entry *de;
        nw_dict_iter_init(&iter, clients);
        while ((de = nw_dict_next(&iter)) != NULL) {
            client *c = de->val;
            nw_timer_stop(&c->timer);
            free_deferred(c->deferred);
            free(c);
        }
        nw_dict_release(clients);
    }
    free_deferred(later_first);
    for (uint32_t i = 0; buckets && i < bucket_count; ++i) {
        entry *e = buckets[i];
        while (e) {
            entry *next = e->hnext;
            clear_list(e);
            free(e);
            e = next;
        }
    }
    free(buckets);
    free(args);
    free(out);
}

/* ---- on the network threads ---- */

/* how far decode_pkg got in the command at the start of the data, so that a
 * big one that comes in many pieces is not read again from its start for
 * every piece */
typedef struct conn {
    size_t pos;
    uint32_t args_left;
} conn;

/* a line of RESP with a number, after its "*" or "$": its size with the
 * "\r\n", 0 if it is not all there, -1 if it is not a number */
static int read_number(const char *s, size_t max, long long *value)
{
    const char *nl = memchr(s, '\n', max < MAX_NUMBER_LINE ? max : MAX_NUMBER_LINE);
    if (nl == NULL)
        return max >= MAX_NUMBER_LINE ? -1 : 0;
    size_t cr = nl - s - 1;
    if (cr < 2 || s[cr] != '\r')
        return -1;
    long long v = 0;
    for (size_t i = 1; i < cr; ++i) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        v = v * 10 + (s[i] - '0');
        /* none that we take is bigger */
        if (v > MAX_REQUEST_SIZE)
            return -1;
    }
    *value = v;
    return (int)(cr + 2);
}

static int decode_inline(conn *c, const char *s, size_t max)
{
    size_t limit = max < MAX_INLINE_SIZE ? max : MAX_INLINE_SIZE;
    const char *nl = memchr(s + c->pos, '\n', limit - c->pos);
    if (nl == NULL) {
        if (max >= MAX_INLINE_SIZE)
            return -1;
        c->pos = max;
        return 0;
    }
    c->pos = 0;
    return nl - s + 1;
}

/* RESP, "*2\r\n$4\r\nllen\r\n$1\r\nq\r\n", or else a line of words */
static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    conn *c = ses->privdata;
    const char *s = data;
    if (s[0] != '*')
        return decode_inline(c, s, max);

    if (c->pos == 0) {
        long long argc;
        int n = read_number(s, max, &argc);
        if (n <= 0)
            return n;
        if (argc < 1 || argc > MAX_ARGS)
            return -1;
        c->pos = n;
        c->args_left = argc;
    }
    while (c->args_left > 0) {
        if (c->pos >= max)
            return 0;
        if (s[c->pos] != '$')
            return -1;
        long long len;
        int n = read_number(s + c->pos, max - c->pos, &len);
        if (n <= 0)
            return n;
        size_t end = c->pos + n + len + 2;
        if (end > MAX_REQUEST_SIZE)
            return -1;
        /* the next call looks at this header again, and only at it */
        if (end > max)
            return 0;
        if (s[end - 2] != '\r' || s[end - 1] != '\n')
            return -1;
        c->pos = end;
        c->args_left--;
    }
    int size = c->pos;
    c->pos = 0;
    return size;
}

static __thread char *task_buf;
static __thread size_t task_buf_size;

static task *task_room(size_t size)
{
    if (size > task_buf_size) {
        char *buf = realloc(task_buf, size);
        if (buf == NULL)
            return NULL;
        task_buf = buf;
        task_buf_size = size;
    }
    return (task *)task_buf;
}

static void hand_over(nw_ses *ses, task *t, size_t size)
{
    /* -1: the queue of the exe is full. an answer from here would arrive
     * before those of the commands that wait in the queue, so the connection
     * is closed instead. it happens only under more load than the exe can
     * take, see EXE_QUEUE_SIZE */
    if (nw_exe_add(exe, t, size) < 0)
        nw_svr_close(ses->svr, ses);
}

/* decode_pkg checked it */
static void recv_resp(nw_ses *ses, const char *s, size_t size)
{
    long long argc;
    size_t pos = read_number(s, size, &argc);
    task *t = task_room(sizeof(task) + argc * sizeof(uint32_t) + size);
    if (t == NULL) {
        nw_svr_close(ses->svr, ses);
        return;
    }
    t->id = ses->id;
    t->kind = TASK_COMMAND;
    t->argc = argc;
    char *p = (char *)&t->lens[argc];
    for (long long i = 0; i < argc; ++i) {
        long long len;
        pos += read_number(s + pos, size - pos, &len);
        t->lens[i] = len;
        memcpy(p, s + pos, len);
        p += len;
        pos += len + 2;
    }
    hand_over(ses, t, p - (char *)t);
}

static bool is_space(char ch)
{
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

static void recv_inline(nw_ses *ses, const char *s, size_t size)
{
    uint32_t argc = 0;
    for (size_t i = 0; i < size; ) {
        while (i < size && is_space(s[i]))
            ++i;
        if (i == size)
            break;
        argc++;
        while (i < size && !is_space(s[i]))
            ++i;
    }
    /* an empty line, which redis does not answer either */
    if (argc == 0)
        return;

    task *t = task_room(sizeof(task) + argc * sizeof(uint32_t) + size);
    if (t == NULL) {
        nw_svr_close(ses->svr, ses);
        return;
    }
    t->id = ses->id;
    t->kind = TASK_COMMAND;
    t->argc = argc;
    char *p = (char *)&t->lens[argc];
    uint32_t n = 0;
    for (size_t i = 0; i < size; ) {
        while (i < size && is_space(s[i]))
            ++i;
        if (i == size)
            break;
        size_t start = i;
        while (i < size && !is_space(s[i]))
            ++i;
        t->lens[n++] = i - start;
        memcpy(p, s + start, i - start);
        p += i - start;
    }

    /* a web page can have a browser post to this port, and every line of its
     * request would be a command: close on the first one, as redis does */
    const char *first = (const char *)&t->lens[argc];
    if ((t->lens[0] == 4 && strncasecmp(first, "post", 4) == 0) ||
            (t->lens[0] == 5 && strncasecmp(first, "host:", 5) == 0)) {
        nw_svr_close(ses->svr, ses);
        return;
    }
    hand_over(ses, t, p - (char *)t);
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    const char *s = data;
    if (s[0] == '*')
        recv_resp(ses, s, size);
    else
        recv_inline(ses, s, size);
}

/* a client that waits must not take an element for a connection that is
 * gone. the close comes after every command of the connection: they were
 * added by this same thread, before it */
static void on_close(nw_ses *ses)
{
    task t;
    memset(&t, 0, sizeof(t));
    t.id = ses->id;
    t.kind = TASK_CLOSE;
    /* fails when the exe is stopped, at the end, or its queue is full */
    nw_exe_add(exe, &t, sizeof(t));
}

static void *on_privdata_alloc(void *svr)
{
    return calloc(1, sizeof(conn));
}

static void on_privdata_free(void *svr, void *privdata)
{
    free(privdata);
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    fprintf(stderr, "error: %s, peer: %s\n", msg, nw_sock_human_addr(&ses->peer_addr));
}

static void on_thread_stop(nw_hub *h, uint32_t index)
{
    free(task_buf);
    task_buf = NULL;
    task_buf_size = 0;
}

/* ---- the main thread ---- */

static void on_signal(int signum, void *privdata)
{
    nw_hub_stop(hub);
    nw_loop_break();
}

int main(int argc, char *argv[])
{
    if (argc != 3) {
        printf("usage: %s threads bind\n", argv[0]);
        exit(0);
    }
    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    if (nw_sock_addr_parse(argv[2], &bind.addr, &bind.sock_type) < 0 || bind.sock_type == SOCK_DGRAM) {
        printf("bind: %s is not a stream address\n", argv[2]);
        exit(0);
    }

    /* the exe first: the network threads hand it commands from the first
     * one on */
    nw_exe_cfg exe_cfg;
    memset(&exe_cfg, 0, sizeof(exe_cfg));
    exe_cfg.queue_size = EXE_QUEUE_SIZE;
    nw_exe_type exe_type;
    memset(&exe_type, 0, sizeof(exe_type));
    exe_type.on_thread_start = on_exe_start;
    exe_type.on_task = on_task;
    exe_type.on_thread_stop = on_exe_stop;
    exe = nw_exe_create(&exe_cfg, &exe_type, NULL);
    if (exe == NULL) {
        printf("nw_exe_create fail\n");
        exit(0);
    }

    nw_hub_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.svr.bind_count = 1;
    cfg.svr.binds = &bind;
    cfg.svr.max_pkg_size = MAX_REQUEST_SIZE;
    /* what a connection that does not read may hold: an lrange of a long
     * list fills many bufs */
    cfg.svr.buf_limit = 64;
    cfg.thread_count = atoi(argv[1]);

    nw_hub_type type;
    memset(&type, 0, sizeof(type));
    type.svr.decode_pkg = decode_pkg;
    type.svr.on_recv_pkg = on_recv_pkg;
    type.svr.on_close = on_close;
    type.svr.on_privdata_alloc = on_privdata_alloc;
    type.svr.on_privdata_free = on_privdata_free;
    type.svr.on_error_msg = on_error_msg;
    type.on_thread_stop = on_thread_stop;

    hub = nw_hub_create(&cfg, &type, NULL);
    if (hub == NULL) {
        printf("nw_hub_create fail\n");
        exit(0);
    }
    if (nw_hub_start(hub) < 0) {
        printf("nw_hub_start fail: %m\n");
        exit(0);
    }

    nw_loop_signal(SIGINT, on_signal, NULL);
    nw_loop_signal(SIGTERM, on_signal, NULL);

    printf("redis_list start, %u network threads\n", hub->thread_count);
    nw_loop_run();
    printf("redis_list stop\n");

    /* the network threads hand to the exe and the exe answers through the
     * hub, so neither can go first: stop the exe, which does what it took
     * and says no from then on, release the hub, release the exe */
    nw_exe_stop(exe);
    nw_hub_release(hub);
    nw_exe_release(exe);
    nw_loop_release();
    return 0;
}
