/*
 * Example: a cache that speaks the text protocol of memcached, on several
 * threads, see nw_hub.h.
 *
 *   memcached 4 'tcp@127.0.0.1:11211' [memory_mb, default 64]
 *   printf 'set a 0 0 5\r\nhello\r\nget a\r\n' | nc -q1 127.0.0.1 11211
 *
 * commands: get gets set add replace append prepend cas delete incr decr
 * touch flush_all stats version verbosity quit, with noreply where
 * memcached takes it. a value is at most 1 MB and a key 250 bytes; a
 * longer command line or a bigger value closes the connection.
 *
 * threads: the connections are dealt out to the workers of a nw_hub, and
 * the items are shared by all of them, in SHARD_COUNT shards with a lock
 * each, the shard chosen by the hash of the key. a request is carried out
 * on the thread of its connection, under the lock of the shard of its key:
 * the answers of a connection go out in the order of its requests, which
 * the protocol needs (a client sends many before it reads), and a request
 * that waits for a lock waits for a lookup and a copy, never for another
 * request to be read or sent.
 *
 * memory: an item counts with its key, its value and its header against
 * the limit (the hash tables and what malloc adds do not). a store that
 * goes over it evicts the least recently used items of its own shard. a
 * shard that has nothing more to evict lets the store be: the others give
 * back what they hold beyond the limit at their next store, so the limit
 * may be passed by up to one item per shard.
 *
 * expiry: an expired item goes when it is looked up, and a timer of the
 * hub thread sweeps every shard a piece at a time, so that the ones that
 * are never looked up again go too.
 *
 * malloc: it is linked with jemalloc. with the malloc of glibc, a cache
 * whose item sizes change over time ends up holding far more memory than
 * its limit: freed items stay between live ones and the pages are not
 * given back. jemalloc, with its background thread, gives them back.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <stdarg.h>
# include <signal.h>
# include <time.h>
# include <unistd.h>
# include <pthread.h>

# include "nw_hub.h"
# include "nw_timer.h"

# define MAX_KEY_SIZE       250
# define MAX_LINE_SIZE      2048
# define MAX_VALUE_SIZE     (1024 * 1024)
/* get takes as many keys as fit in a line */
# define MAX_TOKENS         (MAX_LINE_SIZE / 2 + 1)
# define SHARD_BITS         6
# define SHARD_COUNT        (1 << SHARD_BITS)
/* buckets of each shard the sweep looks at every second */
# define SWEEP_BUCKETS      1024
/* an exptime up to this is seconds from now, a bigger one a unix time */
# define MAX_RELATIVE_TIME  (60 * 60 * 24 * 30)
/* the answer buffer of a thread that grew beyond this is given back */
# define OUT_KEEP_SIZE      (1024 * 1024)

/* read by jemalloc at start, MALLOC_CONF overrides it; a thread that gives
 * back unused pages on its own, so memory goes down while the workers are
 * idle too. not used when not linked with jemalloc */
const char *malloc_conf = "background_thread:true";

typedef struct item {
    /* the next one in its bucket */
    struct item *hnext;
    /* the lru list of its shard, most recently used first */
    struct item *prev;
    struct item *next;
    uint64_t hash;
    uint64_t cas;
    /* unix times: when it expires (0: never), when it was stored */
    uint32_t exptime;
    uint32_t stored;
    uint32_t flags;
    uint32_t key_size;
    uint32_t value_size;
    /* the key, then the value */
    char data[];
} item;

typedef struct shard {
    pthread_mutex_t lock;
    item **buckets;
    /* a power of two */
    uint32_t bucket_count;
    uint32_t count;
    item *head;
    item *tail;
    size_t bytes;
    /* where the sweep goes on */
    uint32_t sweep_next;
    uint64_t hits;
    uint64_t misses;
    uint64_t sets;
    uint64_t evictions;
} shard;

static shard shards[SHARD_COUNT];
static size_t mem_limit;
/* the next four are shared by every thread, read and written atomically */
static size_t mem_used;
static uint64_t last_cas;
/* flush_all with a delay: what was stored up to this time is gone once it
 * has come. 0: none */
static uint32_t flush_at;
/* the time of the last delayed flush that came: what was stored up to it
 * stays gone, also once a later flush_all has replaced flush_at */
static uint32_t flushed_up_to;

static nw_hub *hub;
static time_t start_time;
static uint32_t thread_count;

/*
 * the items
 */

static uint64_t hash_key(const char *key, size_t size)
{
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < size; ++i) {
        h ^= (uint8_t)key[i];
        h *= 1099511628211ULL;
    }
    /* fnv-1a mixes its high bits, which pick the shard, less than its low
     * ones: mix them once more */
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

static shard *shard_of(uint64_t hash)
{
    return &shards[hash >> (64 - SHARD_BITS)];
}

static size_t item_size(item *it)
{
    return sizeof(item) + it->key_size + it->value_size;
}

static char *item_value(item *it)
{
    return it->data + it->key_size;
}

/* the time of the loop of this thread, in seconds */
static uint32_t now(void)
{
    return (uint32_t)nw_loop_now();
}

/* memcached's exptime: 0 is never, up to 30 days is seconds from now,
 * beyond that a unix time, below 0 already gone. flush_all takes the same */
static uint32_t absolute_time(long long exptime, uint32_t t)
{
    if (exptime == 0)
        return 0;
    if (exptime < 0)
        return 1;
    if (exptime <= MAX_RELATIVE_TIME)
        return t + (uint32_t)exptime;
    return exptime > UINT32_MAX ? UINT32_MAX : (uint32_t)exptime;
}

/* expired, or stored before a flush_all with a delay that has come. one
 * stored in the very second of that flush counts as before it */
static bool is_dead(item *it, uint32_t t)
{
    if (it->exptime && it->exptime <= t)
        return true;
    if (it->stored <= __atomic_load_n(&flushed_up_to, __ATOMIC_RELAXED))
        return true;
    uint32_t flush = __atomic_load_n(&flush_at, __ATOMIC_RELAXED);
    return flush && flush <= t && it->stored <= flush;
}

/* a delayed flush that has come is kept in flushed_up_to before flush_at
 * is replaced, so that what it flushed does not come back */
static void keep_flush_that_came(uint32_t t)
{
    uint32_t flush = __atomic_load_n(&flush_at, __ATOMIC_RELAXED);
    if (flush == 0 || flush > t)
        return;
    uint32_t up_to = __atomic_load_n(&flushed_up_to, __ATOMIC_RELAXED);
    while (up_to < flush &&
            !__atomic_compare_exchange_n(&flushed_up_to, &up_to, flush, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

static item *item_new(uint64_t hash, const char *key, size_t key_size, size_t value_size,
        uint32_t flags, uint32_t exptime, uint32_t t)
{
    item *it = malloc(sizeof(item) + key_size + value_size);
    if (it == NULL)
        return NULL;
    memset(it, 0, sizeof(item));
    it->hash = hash;
    it->cas = __atomic_add_fetch(&last_cas, 1, __ATOMIC_RELAXED);
    it->exptime = exptime;
    it->stored = t;
    it->flags = flags;
    it->key_size = key_size;
    it->value_size = value_size;
    memcpy(it->data, key, key_size);
    return it;
}

/* the rest of this part is called with the lock of the shard held */

static void lru_unlink(shard *s, item *it)
{
    if (it->prev)
        it->prev->next = it->next;
    else
        s->head = it->next;
    if (it->next)
        it->next->prev = it->prev;
    else
        s->tail = it->prev;
    it->prev = it->next = NULL;
}

static void lru_push(shard *s, item *it)
{
    it->prev = NULL;
    it->next = s->head;
    if (s->head)
        s->head->prev = it;
    s->head = it;
    if (s->tail == NULL)
        s->tail = it;
}

/* just used: to the head of the lru list */
static void lru_touch(shard *s, item *it)
{
    lru_unlink(s, it);
    lru_push(s, it);
}

/* where the item of this key is in its bucket, or where it would go */
static item **find_slot(shard *s, uint64_t hash, const char *key, size_t key_size)
{
    item **slot = &s->buckets[hash & (s->bucket_count - 1)];
    for (; *slot; slot = &(*slot)->hnext) {
        item *it = *slot;
        if (it->hash == hash && it->key_size == key_size && memcmp(it->data, key, key_size) == 0)
            break;
    }
    return slot;
}

static void remove_slot(shard *s, item **slot)
{
    item *it = *slot;
    *slot = it->hnext;
    lru_unlink(s, it);
    s->count--;
    s->bytes -= item_size(it);
    __atomic_sub_fetch(&mem_used, item_size(it), __ATOMIC_RELAXED);
    free(it);
}

/* the live item of this key, NULL if there is none. a dead one goes */
static item **lookup(shard *s, uint64_t hash, const char *key, size_t key_size, uint32_t t)
{
    item **slot = find_slot(s, hash, key, key_size);
    if (*slot && is_dead(*slot, t)) {
        remove_slot(s, slot);
        return NULL;
    }
    return *slot ? slot : NULL;
}

/* twice the buckets. without the memory for it the chains get longer */
static void grow(shard *s)
{
    uint32_t count = s->bucket_count * 2;
    item **buckets = calloc(count, sizeof(item *));
    if (buckets == NULL)
        return;
    for (uint32_t i = 0; i < s->bucket_count; ++i) {
        item *it = s->buckets[i];
        while (it) {
            item *next = it->hnext;
            item **bucket = &buckets[it->hash & (count - 1)];
            it->hnext = *bucket;
            *bucket = it;
            it = next;
        }
    }
    free(s->buckets);
    s->buckets = buckets;
    s->bucket_count = count;
}

/* a new item, whose key is not in the shard */
static void insert(shard *s, item *it)
{
    if (s->count >= s->bucket_count)
        grow(s);
    item **bucket = &s->buckets[it->hash & (s->bucket_count - 1)];
    it->hnext = *bucket;
    *bucket = it;
    lru_push(s, it);
    s->count++;
    s->sets++;
    s->bytes += item_size(it);
    size_t used = __atomic_add_fetch(&mem_used, item_size(it), __ATOMIC_RELAXED);

    /* over the limit: the least recently used of this shard go, never the
     * one just stored */
    while (used > mem_limit && s->tail && s->tail != it) {
        item *victim = s->tail;
        remove_slot(s, find_slot(s, victim->hash, victim->data, victim->key_size));
        s->evictions++;
        used = __atomic_load_n(&mem_used, __ATOMIC_RELAXED);
    }
}

static void shard_clear(shard *s)
{
    while (s->head)
        remove_slot(s, find_slot(s, s->head->hash, s->head->data, s->head->key_size));
}

/*
 * the answer to a request is put together in a buffer of the thread, and
 * sent at once: one send for all the values of a get
 */

static __thread char *out;
static __thread size_t out_size;
static __thread size_t out_len;
static __thread bool out_failed;

static char *out_room(size_t size)
{
    if (out_len + size > out_size) {
        size_t want = (out_len + size) * 2;
        char *buf = realloc(out, want);
        if (buf == NULL) {
            out_failed = true;
            return NULL;
        }
        out = buf;
        out_size = want;
    }
    return out + out_len;
}

static void out_add(const void *data, size_t size)
{
    char *p = out_room(size);
    if (p == NULL)
        return;
    memcpy(p, data, size);
    out_len += size;
}

static void out_str(const char *s)
{
    out_add(s, strlen(s));
}

static void out_printf(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (len > 0)
        out_add(buf, (size_t)len < sizeof(buf) ? (size_t)len : sizeof(buf) - 1);
}

/* noreply: what was put together is not sent */
static void out_discard(void)
{
    out_len = 0;
    out_failed = false;
}

static void out_send(nw_ses *ses)
{
    const char *no_memory = "SERVER_ERROR out of memory\r\n";
    if (out_failed)
        nw_ses_send(ses, no_memory, strlen(no_memory));
    else if (out_len > 0)
        nw_ses_send(ses, out, out_len);
    out_len = 0;
    out_failed = false;
    /* a get of many big values made it grow: don't keep that */
    if (out_size > OUT_KEEP_SIZE) {
        free(out);
        out = NULL;
        out_size = 0;
    }
}

/*
 * the protocol
 */

typedef struct token {
    char *s;
    size_t len;
} token;

static bool is(token *t, const char *name)
{
    return t->len == strlen(name) && memcmp(t->s, name, t->len) == 0;
}

/* "noreply" after the argc tokens of a command, and nothing more */
static bool is_noreply(token *tokens, int n, int argc)
{
    return n == argc + 1 && is(&tokens[argc], "noreply");
}

enum { SET, ADD, REPLACE, APPEND, PREPEND, CAS };

/* which storage command, -1 if it is none */
static int storage_mode(token *cmd)
{
    static const char *names[] = { "set", "add", "replace", "append", "prepend", "cas" };
    for (int i = 0; i < (int)(sizeof(names) / sizeof(names[0])); ++i) {
        if (is(cmd, names[i]))
            return i;
    }
    return -1;
}

static bool is_storage(token *cmd)
{
    return storage_mode(cmd) >= 0;
}

static bool parse_u64(const char *s, size_t len, uint64_t *value)
{
    if (len == 0 || len > 20)
        return false;
    uint64_t v = 0;
    for (size_t i = 0; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        uint64_t next = v * 10 + (s[i] - '0');
        if (next / 10 != v)
            return false;
        v = next;
    }
    *value = v;
    return true;
}

static bool parse_u32(const char *s, size_t len, uint32_t *value)
{
    uint64_t v;
    if (!parse_u64(s, len, &v) || v > UINT32_MAX)
        return false;
    *value = (uint32_t)v;
    return true;
}

/* an exptime or a delay, which may be negative */
static bool parse_time(const char *s, size_t len, long long *value)
{
    bool negative = len > 0 && s[0] == '-';
    uint64_t v;
    if (!parse_u64(s + negative, len - negative, &v) || v > INT32_MAX)
        return false;
    *value = negative ? -(long long)v : (long long)v;
    return true;
}

/* the line without its "\r\n" (or "\n") split at spaces, read only */
static int split(char *s, size_t len, token *tokens, int max)
{
    int n = 0;
    size_t i = 0;
    while (i < len && n < max) {
        while (i < len && s[i] == ' ')
            i++;
        if (i == len)
            break;
        tokens[n].s = s + i;
        while (i < len && s[i] != ' ')
            i++;
        tokens[n].len = s + i - tokens[n].s;
        n++;
    }
    return n;
}

static size_t line_end(const char *s, size_t line_size)
{
    size_t end = line_size - 1;
    if (end > 0 && s[end - 1] == '\r')
        end--;
    return end;
}

/* a command line, or a storage command with its data */
static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    char *s = data;
    char *nl = memchr(s, '\n', max < MAX_LINE_SIZE ? max : MAX_LINE_SIZE);
    if (nl == NULL)
        return max >= MAX_LINE_SIZE ? -1 : 0;
    size_t line_size = nl - s + 1;

    token tokens[6];
    int n = split(s, line_end(s, line_size), tokens, 6);
    uint64_t bytes;
    /* not a storage command, or one without a size it can be framed with:
     * on_recv_pkg answers it */
    if (n < 5 || !is_storage(&tokens[0]) ||!parse_u64(tokens[4].s, tokens[4].len, &bytes))
        return line_size;
    if (bytes > MAX_VALUE_SIZE)
        return -1;
    size_t total = line_size + bytes + 2;
    return max >= total ? (int)total : 0;
}

static bool key_ok(token *key)
{
    return key->len > 0 && key->len <= MAX_KEY_SIZE;
}

static void do_get(token *tokens, int n, bool with_cas)
{
    for (int i = 1; i < n; ++i) {
        if (!key_ok(&tokens[i])) {
            out_str("CLIENT_ERROR bad command line format\r\n");
            return;
        }
    }
    uint32_t t = now();
    for (int i = 1; i < n; ++i) {
        token *key = &tokens[i];
        uint64_t hash = hash_key(key->s, key->len);
        shard *s = shard_of(hash);
        pthread_mutex_lock(&s->lock);
        item **slot = lookup(s, hash, key->s, key->len, t);
        if (slot) {
            item *it = *slot;
            s->hits++;
            lru_touch(s, it);
            if (with_cas)
                out_printf("VALUE %.*s %u %u %llu\r\n", (int)key->len, key->s, it->flags, it->value_size,
                        (unsigned long long)it->cas);
            else
                out_printf("VALUE %.*s %u %u\r\n", (int)key->len, key->s, it->flags, it->value_size);
            /* copied under the lock: once it is released the item may go */
            out_add(item_value(it), it->value_size);
            out_add("\r\n", 2);
        } else {
            s->misses++;
        }
        pthread_mutex_unlock(&s->lock);
    }
    out_str("END\r\n");
}

/* the old value and the new one, in that order or the other */
static item *joined(item *old, const char *value, size_t size, bool after, uint32_t t)
{
    item *it = item_new(old->hash, old->data, old->key_size, old->value_size + size, old->flags, old->exptime, t);
    if (it == NULL)
        return NULL;
    char *p = item_value(it);
    if (after) {
        memcpy(p, item_value(old), old->value_size);
        memcpy(p + old->value_size, value, size);
    } else {
        memcpy(p, value, size);
        memcpy(p + size, item_value(old), old->value_size);
    }
    return it;
}

/* with the lock of the shard held. *it is the new item, made beforehand, or
 * for append and prepend NULL: made here, of the old one and the value.
 * NULL once it is stored, else the answer why not, and *it is the caller's
 * to free */
static const char *store_locked(shard *s, uint64_t hash, token *key, uint32_t t, int mode,
        uint64_t cas_unique, const char *value, uint32_t size, item **it)
{
    item **slot = lookup(s, hash, key->s, key->len, t);
    item *old = slot ? *slot : NULL;
    switch (mode) {
    case ADD:
        if (old)
            return "NOT_STORED\r\n";
        break;
    case REPLACE:
        if (old == NULL)
            return "NOT_STORED\r\n";
        break;
    case CAS:
        if (old == NULL)
            return "NOT_FOUND\r\n";
        if (old->cas != cas_unique)
            return "EXISTS\r\n";
        break;
    case APPEND:
    case PREPEND:
        if (old == NULL)
            return "NOT_STORED\r\n";
        *it = joined(old, value, size, mode == APPEND, t);
        if (*it == NULL || item_size(*it) > mem_limit || (*it)->value_size > MAX_VALUE_SIZE)
            return "SERVER_ERROR out of memory storing object\r\n";
        break;
    }
    if (old)
        remove_slot(s, slot);
    insert(s, *it);
    return NULL;
}

static void do_store(token *tokens, int n, char *data, size_t data_size, bool *noreply)
{
    int mode = storage_mode(&tokens[0]);
    int argc = mode == CAS ? 6 : 5;
    *noreply = is_noreply(tokens, n, argc);
    uint32_t flags, size;
    long long exptime;
    uint64_t cas_unique = 0;
    if ((n != argc && !*noreply) || !key_ok(&tokens[1]) || !parse_u32(tokens[2].s, tokens[2].len, &flags) ||
            !parse_time(tokens[3].s, tokens[3].len, &exptime) || !parse_u32(tokens[4].s, tokens[4].len, &size) ||
            (mode == CAS && !parse_u64(tokens[5].s, tokens[5].len, &cas_unique)) || data_size != (size_t)size + 2) {
        out_str("CLIENT_ERROR bad command line format\r\n");
        return;
    }
    if (data[size] != '\r' || data[size + 1] != '\n') {
        out_str("CLIENT_ERROR bad data chunk\r\n");
        return;
    }

    token *key = &tokens[1];
    uint32_t t = now();
    uint64_t hash = hash_key(key->s, key->len);
    item *it = NULL;
    if (mode != APPEND && mode != PREPEND) {
        /* made before the lock is taken: the copy of the value is the
         * longest part, and it needs nothing of the shard */
        it = item_new(hash, key->s, key->len, size, flags, absolute_time(exptime, t), t);
        if (it == NULL || item_size(it) > mem_limit) {
            free(it);
            out_str("SERVER_ERROR out of memory storing object\r\n");
            return;
        }
        memcpy(item_value(it), data, size);
    }

    shard *s = shard_of(hash);
    pthread_mutex_lock(&s->lock);
    const char *error = store_locked(s, hash, key, t, mode, cas_unique, data, size, &it);
    pthread_mutex_unlock(&s->lock);
    if (error) {
        free(it);
        out_str(error);
        return;
    }
    out_str("STORED\r\n");
}

static void do_delete(token *tokens, int n, bool *noreply)
{
    *noreply = is_noreply(tokens, n, 2);
    if ((n != 2 && !*noreply) || !key_ok(&tokens[1])) {
        out_str("CLIENT_ERROR bad command line format\r\n");
        return;
    }
    token *key = &tokens[1];
    uint64_t hash = hash_key(key->s, key->len);
    shard *s = shard_of(hash);
    pthread_mutex_lock(&s->lock);
    item **slot = lookup(s, hash, key->s, key->len, now());
    if (slot)
        remove_slot(s, slot);
    pthread_mutex_unlock(&s->lock);
    out_str(slot ? "DELETED\r\n" : "NOT_FOUND\r\n");
}

/* with the lock of the shard held: the number of the item of this key, up
 * or down by delta, in *value. NULL once it is stored, else the answer why
 * not */
static const char *arith_locked(shard *s, uint64_t hash, token *key, uint32_t t, bool incr,
        uint64_t delta, uint64_t *value)
{
    item **slot = lookup(s, hash, key->s, key->len, t);
    if (slot == NULL)
        return "NOT_FOUND\r\n";
    item *old = *slot;
    if (!parse_u64(item_value(old), old->value_size, value))
        return "CLIENT_ERROR cannot increment or decrement non-numeric value\r\n";
    /* incr wraps around at 2^64, decr stops at 0 */
    *value = incr ? *value + delta : (*value > delta ? *value - delta : 0);
    char number[24];
    int len = snprintf(number, sizeof(number), "%llu", (unsigned long long)*value);

    /* as long as before: changed where it is */
    if ((uint32_t)len == old->value_size) {
        memcpy(item_value(old), number, len);
        old->cas = __atomic_add_fetch(&last_cas, 1, __ATOMIC_RELAXED);
        lru_touch(s, old);
        return NULL;
    }
    item *it = item_new(hash, key->s, key->len, len, old->flags, old->exptime, t);
    if (it == NULL)
        return "SERVER_ERROR out of memory\r\n";
    memcpy(item_value(it), number, len);
    remove_slot(s, slot);
    insert(s, it);
    return NULL;
}

static void do_arith(token *tokens, int n, bool incr, bool *noreply)
{
    *noreply = is_noreply(tokens, n, 3);
    uint64_t delta;
    if ((n != 3 && !*noreply) || !key_ok(&tokens[1])) {
        out_str("CLIENT_ERROR bad command line format\r\n");
        return;
    }
    if (!parse_u64(tokens[2].s, tokens[2].len, &delta)) {
        out_str("CLIENT_ERROR invalid numeric delta argument\r\n");
        return;
    }
    token *key = &tokens[1];
    uint32_t t = now();
    uint64_t hash = hash_key(key->s, key->len);
    shard *s = shard_of(hash);
    uint64_t value;
    pthread_mutex_lock(&s->lock);
    const char *error = arith_locked(s, hash, key, t, incr, delta, &value);
    pthread_mutex_unlock(&s->lock);
    if (error) {
        out_str(error);
        return;
    }
    out_printf("%llu\r\n", (unsigned long long)value);
}

static void do_touch(token *tokens, int n, bool *noreply)
{
    *noreply = is_noreply(tokens, n, 3);
    long long exptime;
    if ((n != 3 && !*noreply) || !key_ok(&tokens[1]) || !parse_time(tokens[2].s, tokens[2].len, &exptime)) {
        out_str("CLIENT_ERROR bad command line format\r\n");
        return;
    }
    token *key = &tokens[1];
    uint32_t t = now();
    uint64_t hash = hash_key(key->s, key->len);
    shard *s = shard_of(hash);
    pthread_mutex_lock(&s->lock);
    item **slot = lookup(s, hash, key->s, key->len, t);
    if (slot)
        (*slot)->exptime = absolute_time(exptime, t);
    pthread_mutex_unlock(&s->lock);
    out_str(slot ? "TOUCHED\r\n" : "NOT_FOUND\r\n");
}

static void do_flush_all(token *tokens, int n, bool *noreply)
{
    long long delay = 0;
    *noreply = n > 1 && is_noreply(tokens, n, n - 1);
    int argc = *noreply ? n - 1 : n;
    if (argc > 2 || (argc == 2 && !parse_time(tokens[1].s, tokens[1].len, &delay))) {
        out_str("CLIENT_ERROR bad command line format\r\n");
        return;
    }
    uint32_t t = now();
    keep_flush_that_came(t);
    if (delay > 0) {
        __atomic_store_n(&flush_at, absolute_time(delay, t), __ATOMIC_RELAXED);
    } else {
        /* at once: everything goes now, and a flush that was to come is
         * not needed any more */
        __atomic_store_n(&flush_at, 0, __ATOMIC_RELAXED);
        for (int i = 0; i < SHARD_COUNT; ++i) {
            pthread_mutex_lock(&shards[i].lock);
            shard_clear(&shards[i]);
            pthread_mutex_unlock(&shards[i].lock);
        }
    }
    out_str("OK\r\n");
}

static void do_stats(void)
{
    uint64_t items = 0, bytes = 0, hits = 0, misses = 0, sets = 0, evictions = 0;
    for (int i = 0; i < SHARD_COUNT; ++i) {
        shard *s = &shards[i];
        pthread_mutex_lock(&s->lock);
        items += s->count;
        bytes += s->bytes;
        hits += s->hits;
        misses += s->misses;
        sets += s->sets;
        evictions += s->evictions;
        pthread_mutex_unlock(&s->lock);
    }
    time_t t = time(NULL);
    out_printf("STAT pid %d\r\n", (int)getpid());
    out_printf("STAT uptime %llu\r\n", (unsigned long long)(t - start_time));
    out_printf("STAT time %llu\r\n", (unsigned long long)t);
    out_printf("STAT threads %u\r\n", thread_count);
    out_printf("STAT curr_items %llu\r\n", (unsigned long long)items);
    out_printf("STAT bytes %llu\r\n", (unsigned long long)bytes);
    out_printf("STAT limit_maxbytes %llu\r\n", (unsigned long long)mem_limit);
    out_printf("STAT cmd_get %llu\r\n", (unsigned long long)(hits + misses));
    out_printf("STAT cmd_set %llu\r\n", (unsigned long long)sets);
    out_printf("STAT get_hits %llu\r\n", (unsigned long long)hits);
    out_printf("STAT get_misses %llu\r\n", (unsigned long long)misses);
    out_printf("STAT evictions %llu\r\n", (unsigned long long)evictions);
    out_str("END\r\n");
}

/* on the worker of the connection, at the same time as other requests on
 * the other workers */
static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    char *s = data;
    size_t line_size = (char *)memchr(s, '\n', size) - s + 1;
    static __thread token tokens[MAX_TOKENS];
    int n = split(s, line_end(s, line_size), tokens, MAX_TOKENS);
    bool noreply = false;

    if (n == 0) {
        out_str("ERROR\r\n");
    } else if (is(&tokens[0], "get")) {
        if (n < 2)
            out_str("ERROR\r\n");
        else
            do_get(tokens, n, false);
    } else if (is(&tokens[0], "gets")) {
        if (n < 2)
            out_str("ERROR\r\n");
        else
            do_get(tokens, n, true);
    } else if (is_storage(&tokens[0])) {
        do_store(tokens, n, s + line_size, size - line_size, &noreply);
    } else if (is(&tokens[0], "delete")) {
        do_delete(tokens, n, &noreply);
    } else if (is(&tokens[0], "incr") || is(&tokens[0], "decr")) {
        do_arith(tokens, n, is(&tokens[0], "incr"), &noreply);
    } else if (is(&tokens[0], "touch")) {
        do_touch(tokens, n, &noreply);
    } else if (is(&tokens[0], "flush_all")) {
        do_flush_all(tokens, n, &noreply);
    } else if (is(&tokens[0], "stats") && n == 1) {
        do_stats();
    } else if (is(&tokens[0], "version")) {
        out_str("VERSION 1.6.0\r\n");
    } else if (is(&tokens[0], "verbosity")) {
        noreply = is_noreply(tokens, n, n - 1);
        out_str("OK\r\n");
    } else if (is(&tokens[0], "quit")) {
        nw_svr_close(ses->svr, ses);
        return;
    } else {
        out_str("ERROR\r\n");
    }

    if (noreply)
        out_discard();
    out_send(ses);
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    fprintf(stderr, "error: %s, peer: %s\n", msg, nw_sock_human_addr(&ses->peer_addr));
}

/* the buffer of a worker goes with it */
static void on_thread_stop(nw_hub *h, uint32_t index)
{
    free(out);
    out = NULL;
}

/*
 * the hub thread
 */

/* the expired items that nobody looks up: a piece of every shard */
static void on_sweep(nw_timer *timer, void *privdata)
{
    uint32_t t = now();
    for (int i = 0; i < SHARD_COUNT; ++i) {
        shard *s = &shards[i];
        pthread_mutex_lock(&s->lock);
        for (uint32_t n = 0; n < SWEEP_BUCKETS && n < s->bucket_count; ++n) {
            uint32_t index = s->sweep_next++ & (s->bucket_count - 1);
            item **slot = &s->buckets[index];
            while (*slot) {
                if (is_dead(*slot, t))
                    remove_slot(s, slot);
                else
                    slot = &(*slot)->hnext;
            }
        }
        pthread_mutex_unlock(&s->lock);
    }
}

static void on_signal(int signum, void *privdata)
{
    nw_loop_break();
}

static void shards_init(void)
{
    for (int i = 0; i < SHARD_COUNT; ++i) {
        shard *s = &shards[i];
        pthread_mutex_init(&s->lock, NULL);
        s->bucket_count = 1024;
        s->buckets = calloc(s->bucket_count, sizeof(item *));
        if (s->buckets == NULL) {
            printf("out of memory\n");
            exit(1);
        }
    }
}

static void shards_release(void)
{
    for (int i = 0; i < SHARD_COUNT; ++i) {
        shard_clear(&shards[i]);
        free(shards[i].buckets);
        pthread_mutex_destroy(&shards[i].lock);
    }
}

int main(int argc, char *argv[])
{
    if (argc < 3 || argc > 4) {
        printf("usage: %s threads bind [memory_mb]\n", argv[0]);
        exit(0);
    }
    mem_limit = (size_t)(argc == 4 ? atoi(argv[3]) : 64) * 1024 * 1024;
    start_time = time(NULL);
    shards_init();

    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    if (nw_sock_addr_parse(argv[2], &bind.addr, &bind.sock_type) < 0 || bind.sock_type == SOCK_DGRAM) {
        printf("bind: %s is not a stream address\n", argv[2]);
        exit(0);
    }

    nw_hub_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.svr.bind_count = 1;
    cfg.svr.binds = &bind;
    /* the biggest request: a command line and a value with its "\r\n" */
    cfg.svr.max_pkg_size = MAX_LINE_SIZE + MAX_VALUE_SIZE + 2;
    /* what a connection that does not read may hold: a get of many values
     * fills many bufs */
    cfg.svr.buf_limit = 64;
    cfg.thread_count = atoi(argv[1]);

    nw_hub_type type;
    memset(&type, 0, sizeof(type));
    type.svr.decode_pkg = decode_pkg;
    type.svr.on_recv_pkg = on_recv_pkg;
    type.svr.on_error_msg = on_error_msg;
    type.on_thread_stop = on_thread_stop;

    hub = nw_hub_create(&cfg, &type, NULL);
    if (hub == NULL) {
        printf("nw_hub_create fail\n");
        exit(0);
    }
    thread_count = hub->thread_count;
    if (nw_hub_start(hub) < 0) {
        printf("nw_hub_start fail: %m\n");
        exit(0);
    }

    nw_timer sweep;
    nw_timer_set(&sweep, 1.0, true, on_sweep, NULL);
    nw_timer_start(&sweep);
    nw_loop_signal(SIGINT, on_signal, NULL);
    nw_loop_signal(SIGTERM, on_signal, NULL);

    printf("memcached server start, %u threads, %zu MB\n", thread_count, mem_limit / 1024 / 1024);
    nw_loop_run();
    printf("memcached server stop\n");

    nw_timer_stop(&sweep);
    nw_hub_release(hub);
    shards_release();
    nw_loop_release();
    return 0;
}
