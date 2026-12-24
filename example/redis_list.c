/*
 * Example: a server that speaks a part of the protocol of redis, lists only,
 * with all of its data on one thread of its own, see nw_exe.h.
 *
 *   redis_list 4 'tcp@127.0.0.1:6379'      4 network threads
 *   redis-cli -p 6379 rpush q a b c
 *   redis-cli -p 6379 lrange q 0 -1
 *
 * commands: lpush rpush lpop rpop llen lrange lindex blpop brpop, del exists
 * dbsize flushall, ping quit. a command is at most 1 MB, in the protocol of
 * redis (RESP) that clients speak. a broken command, or one that does not
 * start with "*" (a line typed with nc, a request that a web page has a
 * browser post to this port), is answered with "-ERR Protocol error: ..." and
 * the connection is closed, as redis does.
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
 * batches: what a client sends at once goes to the exe as one task, the
 * commands that have come in full, and their answers come back as one: a
 * pipeline of 16 commands crosses between the threads twice and is written
 * to the socket once, not 16 times.
 *
 * blpop and brpop: a client that finds every one of its lists empty waits on
 * each of them, behind those that came before; a push to one of them hands
 * an element to the first that waits there. what such a client sends while it
 * waits is kept and done once it has its answer, as redis does.
 *
 * what it shows of asnw beyond the other examples:
 *
 * - decode_pkg decides what a message is: here a batch of commands, not one.
 *   the library only asks that it return no more than max.
 * - decode_pkg keeps state, in ses->privdata: how far it got in a command
 *   that is still coming in, so that a big one is not read again from its
 *   start for every piece that arrives.
 * - a broken command is a message too. decode_pkg must not send, so it hands
 *   the broken bytes on, and on_recv_pkg answers and shuts down, as nw_http_svr
 *   does with a bad request.
 * - one thread keeps the answers in order: a network thread answers nothing
 *   itself, and when the queue of the exe is full the connection is closed
 *   rather than told that the server is busy.
 * - on_close tells the exe that a connection is gone. what one thread adds to
 *   an exe is done in that order, so the close comes after every command of
 *   the connection, and a client that waits is forgotten and takes nothing.
 * - an answer may come much later, by id: a client in blpop is answered when
 *   an element comes or its timer fires. ids are never reused, and what is
 *   sent to one that is gone is dropped, so the exe never needs to know
 *   whether a connection is still there.
 * - the exe keeps an order of its own inside: the commands of a client that
 *   waits are kept and done once it has its answer, one at a time in a loop
 *   (settle), never in a call inside a call.
 * - the exe thread is a loop thread like any other: the timer of a blpop
 *   runs there, and is freed in its own callback, which a one shot nw_timer
 *   allows.
 * - answers are put together and sent at the end of a batch, before a client
 *   starts to wait, at quit, and whenever they reach 1 MB: in order, and
 *   without holding a long lrange in memory.
 * - what only the exe touches needs no lock, a nw_dict from the id of a
 *   connection to the client that waits included.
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
# define MAX_ARGS           (64 * 1024)
/* a batch takes no more commands once it has this much; a single command
 * may be bigger. it bounds what one task holds and how long it keeps the
 * exe busy */
# define MAX_BATCH_SIZE     (64 * 1024)
/* the line of a number in RESP: "*" or "$", digits, "\r\n" */
# define MAX_NUMBER_LINE    24
/* room for at least a few of the biggest commands */
# define EXE_QUEUE_SIZE     (8 * 1024 * 1024)
/* what a client that waits may send before it is closed */
# define MAX_DEFERRED_SIZE  (4 * 1024 * 1024)
/* the answer buffer of the exe that grew beyond this is given back */
# define OUT_KEEP_SIZE      (1024 * 1024)
/* a close the exe could not take (its queue was full) is tried again after
 * this many seconds */
# define CLOSE_RETRY        0.01

/* read by jemalloc at start, MALLOC_CONF overrides it: see the README, the
 * allocator. not used when not linked with jemalloc */
const char *malloc_conf = "background_thread:true";

static nw_hub *hub;
static nw_exe *exe;

/* what a network thread hands to the exe, copied into its queue. after the
 * head come the commands, each the number of its arguments, then every
 * argument as its length and its bytes. the numbers are not aligned: they
 * are read and written with memcpy */
enum {
    TASK_COMMANDS,
    /* the connection is closed */
    TASK_CLOSE,
};

typedef struct task {
    uint64_t id;
    uint32_t kind;
    /* of commands */
    uint32_t count;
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
    /* blpop */
    bool left;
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
/* set by the command that was just done */
static bool quitting;
static bool blocked;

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

/* back to mark, as if what failed after it was never added */
static void out_undo(size_t mark)
{
    out_failed = false;
    out_len = mark;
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

/* the answer of blpop and brpop, [key, element], from a list that is not
 * empty */
static void reply_pop(entry *e, bool left)
{
    node *n = pop(e, left);
    reply_array(2);
    reply_bulk(e->key, e->key_len);
    reply_bulk(n->data, n->len);
    free(n);
}

/* what was put together goes to the connection */
static void flush(uint64_t id)
{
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

/* at the end of the clients that wait on its key */
static void wait_on(client *c, entry *e)
{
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

/* off its key, and the key goes if nothing is left on it */
static void stop_waiting(waiter *w)
{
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

/* take it off its keys and its timer */
static void end_wait(client *c)
{
    nw_timer_stop(&c->timer);
    nw_dict_del(clients, c->id);
    for (uint32_t i = 0; i < c->waiter_count; ++i)
        stop_waiting(&c->waiters[i]);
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

static void free_deferred(deferred *d)
{
    while (d) {
        deferred *next = d->next;
        free(d);
        d = next;
    }
}

/* its connection is gone, or it went too far */
static void drop(client *c)
{
    end_wait(c);
    free_deferred(c->deferred);
    free(c);
}

/* settle does tasks, a task may start a timer, and the timer ends here in
 * settle: the one cycle */
static void settle(void);

static void on_timeout(nw_timer *timer, void *privdata)
{
    client *c = privdata;
    reply_str("*-1\r\n");
    flush(c->id);
    resume(c);
    settle();
}

/* a client for key_count keys, its timer set but not started */
static client *new_client(uint64_t id, uint32_t key_count, bool left, double timeout)
{
    client *c = calloc(1, sizeof(client) + key_count * sizeof(waiter));
    if (c == NULL)
        return NULL;
    c->id = id;
    c->left = left;
    c->deferred_tail = &c->deferred;
    nw_timer_set(&c->timer, timeout, false, on_timeout, c);
    return c;
}

static void block(uint64_t id, arg *keys, uint32_t count, bool left, double timeout)
{
    client *c = new_client(id, count, left, timeout);
    if (c == NULL) {
        reply_oom();
        return;
    }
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
        wait_on(c, e);
    }
    /* 0: for as long as it takes */
    if (timeout > 0)
        nw_timer_start(&c->timer);
    blocked = true;
}

/* count commands of a client that waits, body their bytes as in a task:
 * kept as a task of their own */
static void defer(client *c, uint32_t count, const void *body, size_t body_size)
{
    size_t size = sizeof(task) + body_size;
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
    task *t = (task *)d->data;
    t->id = c->id;
    t->kind = TASK_COMMANDS;
    t->count = count;
    memcpy(t + 1, body, body_size);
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
        reply_pop(e, c->left);
        flush(c->id);
        resume(c);
    }
    e->ready = false;
    release_if_unused(e);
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
            reply_pop(e, left);
            release_if_unused(e);
            return;
        }
    }
    block(id, argv + 1, argc - 2, left, timeout);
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

static void run_command(uint64_t id, arg *argv, uint32_t argc)
{
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        const command *cmd = &commands[i];
        if (strlen(cmd->name) != argv[0].len || strncasecmp(cmd->name, argv[0].s, argv[0].len) != 0)
            continue;
        if ((int)argc < cmd->min || (cmd->max >= 0 && (int)argc > cmd->max)) {
            reply_str("-ERR wrong number of arguments for '");
            reply_str(cmd->name);
            reply_str("' command\r\n");
        } else {
            cmd->fn(id, argv, argc);
        }
        return;
    }
    reply_unknown(&argv[0]);
}

/* every command gets one answer, out of memory as the last resort, so that
 * the client stays in step. false: not even that fitted */
static bool run_answered(uint64_t id, arg *argv, uint32_t argc)
{
    size_t mark = out_len;
    run_command(id, argv, argc);
    if (!out_failed)
        return true;
    out_undo(mark);
    reply_oom();
    if (!out_failed)
        return true;
    out_undo(mark);
    return false;
}

static uint32_t read_u32(const char **p)
{
    uint32_t value;
    memcpy(&value, *p, sizeof(value));
    *p += sizeof(value);
    return value;
}

/* the arguments of the command at *p, into args, which grows for them.
 * NULL: no memory */
static arg *read_args(const char **p, uint32_t *argc)
{
    *argc = read_u32(p);
    if (*argc > args_cap) {
        arg *a = realloc(args, *argc * sizeof(arg));
        if (a == NULL)
            return NULL;
        args = a;
        args_cap = *argc;
    }
    for (uint32_t i = 0; i < *argc; ++i) {
        args[i].len = read_u32(p);
        args[i].s = *p;
        *p += args[i].len;
    }
    return args;
}

/* the commands of a batch one after the other, their answers put together
 * and sent at once. a command that makes the client wait ends the batch
 * here: what was answered goes out, what is left waits with the client */
static void run_batch(task *t, const char *p, const char *end)
{
    uint32_t left = t->count;
    while (left > 0) {
        uint32_t argc;
        arg *argv = read_args(&p, &argc);
        left--;
        if (argv == NULL || !run_answered(t->id, argv, argc)) {
            /* the answers would be out of step from here on. a QUIT or a
             * wait it got to is over with the connection, not left for the
             * next batch */
            quitting = blocked = false;
            flush(t->id);
            nw_hub_close(hub, t->id);
            return;
        }
        if (quitting) {
            quitting = false;
            flush(t->id);
            /* the +OK still arrives, what came after it is not done */
            nw_hub_shutdown(hub, t->id);
            return;
        }
        if (blocked) {
            blocked = false;
            flush(t->id);
            if (left > 0)
                defer(nw_dict_get(clients, t->id), left, p, end - p);
            return;
        }
        /* the answers of a long batch don't all have to wait in memory */
        if (out_len >= OUT_KEEP_SIZE)
            flush(t->id);
    }
    flush(t->id);
}

/* one task: the commands of a client that waits are kept for later */
static void run_task(task *t, size_t size)
{
    client *c = nw_dict_get(clients, t->id);
    if (t->kind == TASK_CLOSE) {
        if (c)
            drop(c);
        return;
    }
    if (c) {
        defer(c, t->count, t + 1, size - sizeof(task));
        return;
    }
    run_batch(t, (const char *)(t + 1), (const char *)t + size);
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
            run_task((task *)d->data, d->size);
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
    run_task(data, size);
    settle();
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

/* how far decode_pkg got: the complete commands at the start of the data
 * end at done, and the command after them was read up to pos, with
 * args_left arguments still to come. so a big command that comes in many
 * pieces is not read again from its start for every piece */
typedef struct conn {
    size_t done;
    size_t pos;
    uint32_t args_left;
    /* what is wrong with the command after done, as redis words it; empty
     * while nothing is. it is found while those before it are still to be
     * handed on: failed says that the message is the broken command */
    char error[64];
    bool failed;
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

static long broken(conn *c, const char *what, char got)
{
    /* the byte as it came, unless it would break the line of the answer */
    if (got < 32 || got > 126)
        got = '?';
    snprintf(c->error, sizeof(c->error), what, got);
    return -1;
}

/* the command that starts at c->done, "*2\r\n$4\r\nllen\r\n$1\r\nq\r\n": where it
 * ends, 0 if it is not all there, -1 if it is broken (c->error says how) */
static long scan_command(conn *c, const char *s, size_t max)
{
    size_t start = c->done;
    if (s[start] != '*')
        return broken(c, "expected '*', got '%c'", s[start]);
    if (c->pos <= start) {
        long long argc;
        int n = read_number(s + start, max - start, &argc);
        if (n == 0)
            return 0;
        if (n < 0 || argc < 1 || argc > MAX_ARGS)
            return broken(c, "invalid multibulk length", 0);
        c->pos = start + n;
        c->args_left = argc;
    }
    while (c->args_left > 0) {
        if (c->pos >= max)
            return 0;
        if (s[c->pos] != '$')
            return broken(c, "expected '$', got '%c'", s[c->pos]);
        long long len;
        int n = read_number(s + c->pos, max - c->pos, &len);
        if (n == 0)
            return 0;
        size_t end = c->pos + n + len + 2;
        if (n < 0 || end - start > MAX_REQUEST_SIZE)
            return broken(c, "invalid bulk length", 0);
        /* the next call looks at this header again, and only at it */
        if (end > max)
            return 0;
        if (s[end - 2] != '\r' || s[end - 1] != '\n')
            return broken(c, "invalid bulk end", 0);
        c->pos = end;
        c->args_left--;
    }
    return c->pos;
}

/* a message is all the complete commands at the start of the data, up to
 * MAX_BATCH_SIZE. a broken command, with all that comes after it, is a
 * message of its own once those before it are on their way: on_recv_pkg
 * answers it, as decode_pkg must not send */
static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    conn *c = ses->privdata;
    const char *s = data;
    if (c->error[0]) {
        c->failed = true;
        return max;
    }
    while (c->done < max && c->done < MAX_BATCH_SIZE) {
        long end = scan_command(c, s, max);
        if (end < 0 && c->done == 0) {
            c->failed = true;
            return max;
        }
        if (end <= 0)
            break;
        c->done = end;
        c->pos = end;
    }
    int size = c->done;
    /* the next call sees the data from here on */
    c->pos -= size;
    c->done = 0;
    return size;
}

/* the task of a batch, put together here and copied into the queue of the
 * exe */
static __thread char *task_buf;
static __thread size_t task_buf_size;
static __thread size_t task_len;
static __thread bool task_failed;

static void task_add(const void *data, size_t size)
{
    if (task_failed)
        return;
    if (task_len + size > task_buf_size) {
        size_t want = (task_len + size) * 2;
        char *buf = realloc(task_buf, want);
        if (buf == NULL) {
            task_failed = true;
            return;
        }
        task_buf = buf;
        task_buf_size = want;
    }
    memcpy(task_buf + task_len, data, size);
    task_len += size;
}

static void task_add_u32(uint32_t value)
{
    task_add(&value, sizeof(value));
}

/* a command, checked by decode_pkg: its size */
static size_t add_command(const char *s, size_t max)
{
    long long argc;
    size_t pos = read_number(s, max, &argc);
    task_add_u32(argc);
    for (long long i = 0; i < argc; ++i) {
        long long len;
        pos += read_number(s + pos, max - pos, &len);
        task_add_u32(len);
        task_add(s + pos, len);
        pos += len + 2;
    }
    return pos;
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    conn *c = ses->privdata;
    if (c->failed) {
        /* answered here, not by the exe: the answers of the commands before
         * it that the exe has not sent yet come too late, and are dropped,
         * where redis would send them first */
        char line[128];
        int len = snprintf(line, sizeof(line), "-ERR Protocol error: %s\r\n", c->error);
        nw_ses_send(ses, line, len);
        nw_svr_shutdown(ses->svr, ses);
        return;
    }

    const char *s = data;
    task head;
    memset(&head, 0, sizeof(head));
    head.id = ses->id;
    head.kind = TASK_COMMANDS;
    task_len = 0;
    task_failed = false;
    task_add(&head, sizeof(head));

    uint32_t count = 0;
    size_t pos = 0;
    while (pos < size) {
        pos += add_command(s + pos, size - pos);
        count++;
    }
    if (task_failed) {
        nw_svr_close(ses->svr, ses);
        return;
    }
    task *t = (task *)task_buf;
    t->count = count;
    /* -1: the queue of the exe is full. an answer from here would arrive
     * before those of the commands that wait in the queue, so the connection
     * is closed instead. it happens only under more load than the exe can
     * take, see EXE_QUEUE_SIZE */
    if (nw_exe_add(exe, t, task_len) < 0)
        nw_svr_close(ses->svr, ses);
}

/* the closes the exe could not take yet, on this thread: tried again until
 * it does. one that was lost would leave a client that waits for good, which
 * takes every element pushed to its key for a connection that is gone */
static __thread uint64_t *closes;
static __thread uint32_t close_count;
static __thread uint32_t close_cap;
static __thread nw_timer close_timer;

/* false: the queue of the exe is full, or the exe has stopped (at the end) */
static bool add_close(uint64_t id)
{
    task t;
    memset(&t, 0, sizeof(t));
    t.id = id;
    t.kind = TASK_CLOSE;
    return nw_exe_add(exe, &t, sizeof(t)) == 0;
}

static void on_close_retry(nw_timer *timer, void *privdata)
{
    uint32_t left = 0;
    for (uint32_t i = 0; i < close_count; ++i) {
        if (!add_close(closes[i]))
            closes[left++] = closes[i];
    }
    close_count = left;
    if (close_count == 0)
        nw_timer_stop(&close_timer);
}

/* kept to be tried again; without the memory for it, lost after all */
static void keep_close(uint64_t id)
{
    if (close_count == close_cap) {
        uint32_t cap = close_cap ? close_cap * 2 : 64;
        uint64_t *bigger = realloc(closes, cap * sizeof(uint64_t));
        if (bigger == NULL) {
            fprintf(stderr, "close of %llu lost: out of memory\n", (unsigned long long)id);
            return;
        }
        closes = bigger;
        close_cap = cap;
    }
    closes[close_count++] = id;
    if (!nw_timer_active(&close_timer)) {
        nw_timer_set(&close_timer, CLOSE_RETRY, true, on_close_retry, NULL);
        nw_timer_start(&close_timer);
    }
}

/* a client that waits must not take an element for a connection that is
 * gone. the close comes after every command of the connection: they were
 * added by this same thread, before it, and one tried again later comes
 * later still */
static void on_close(nw_ses *ses)
{
    if (!add_close(ses->id))
        keep_close(ses->id);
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
    /* the exe has stopped by now: what is left would never be taken */
    nw_timer_stop(&close_timer);
    free(closes);
    closes = NULL;
    close_count = close_cap = 0;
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
