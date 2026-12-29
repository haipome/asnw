/*
 * Example: a link shortener on SQLite, its queries on threads of their own
 * (nw_job), so that the loop never waits for the disk, see nw_job.h.
 *
 *   shortlink 'tcp@127.0.0.1:8080' links.db [readers, default 4]
 *   curl -d 'https://example.com/a/long/path' http://127.0.0.1:8080/links
 *   curl -i http://127.0.0.1:8080/Ab3xYz          302 to the url
 *   curl http://127.0.0.1:8080/Ab3xYz/stats
 *   curl 'http://127.0.0.1:8080/top?n=10'
 *
 * threads: the http server runs on the main thread, and a query goes to a
 * pool. reads go to the readers, each with a read only connection of its own;
 * the database is in WAL mode, so they read at the same time, and while a
 * write goes on. writes go to a pool of one writer, which holds the only
 * connection that writes: sqlite takes one write at a time anyway, and on
 * one thread the writes never wait for each other (SQLITE_BUSY). a worker
 * does the query and puts the response together; on_finish, back on the main
 * thread, sends it by the id of the connection (nw_http_reply_id), which does
 * nothing if the client has left meanwhile.
 *
 * hits: a redirect is a read, but to count it is a write. a write for every
 * redirect would make the one writer the limit of all of them. the counts
 * are added up in memory on the main thread instead, and a timer hands them
 * to the writer once a second, all in one transaction: the hits shown lag by
 * up to a second. a stop writes what was not written yet before the program
 * ends.
 *
 * load: a pool has no limit of its own. a request that finds too many
 * queries waiting is answered 503 at once, rather than after seconds.
 *
 * /top sorts all the links by their hits, with no index (one would cost every
 * update of the hits): a slow query on purpose. it shows what the readers are
 * for: the redirects go on meanwhile, on the other readers.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <stdarg.h>
# include <signal.h>
# include <time.h>
# include <sys/random.h>
# include <sqlite3.h>

# include "nw_http_svr.h"
# include "nw_job.h"
# include "nw_timer.h"
# include "nw_dict.h"

# define CODE_LEN           6
/* 62 ^ CODE_LEN, the number of codes */
# define CODE_SPACE         56800235584ULL
# define MAX_URL            2048
# define DEFAULT_TOP        10
# define MAX_TOP            100
/* queries that may wait in a pool before a request is answered 503 */
# define MAX_WAITING        10000
# define FLUSH_INTERVAL     1.0
/* how long a connection waits for the lock of the database */
# define BUSY_TIMEOUT_MS    5000
/* tries to find a code that is not taken */
# define CODE_TRIES         5

static const char digits[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

static nw_http_svr *svr;
static nw_job *readers;
static nw_job *writer;
static const char *db_path;
/* on the main thread: id of a link -> hits not written yet */
static nw_dict *hits;
static nw_timer flush_timer;

/*
 * the links
 */

static void code_of(uint64_t id, char *code)
{
    for (int i = CODE_LEN - 1; i >= 0; --i) {
        code[i] = digits[id % 62];
        id /= 62;
    }
    code[CODE_LEN] = 0;
}

static bool id_of(const char *code, size_t len, uint64_t *id)
{
    if (len != CODE_LEN)
        return false;
    uint64_t value = 0;
    for (size_t i = 0; i < len; ++i) {
        const char *p = code[i] ? memchr(digits, code[i], 62) : NULL;
        if (p == NULL)
            return false;
        value = value * 62 + (p - digits);
    }
    *id = value;
    return true;
}

typedef struct hit {
    uint64_t id;
    uint64_t count;
} hit;

enum kind {
    GET,
    STATS,
    TOP,
    CREATE,
    FLUSH,
};

/* a query and, once it is done, its response: made on the main thread, done
 * on a worker, answered on the main thread */
typedef struct query {
    enum kind kind;
    /* GET, STATS */
    uint64_t link;
    /* TOP */
    int n;
    /* CREATE */
    char *url;
    /* FLUSH */
    hit *hits;
    uint32_t hit_count;

    /* set by the worker */
    int status;
    const char *type;
    char *body;
    size_t body_size;
    /* GET: where to */
    char *location;
} query;

static void query_free(query *q)
{
    free(q->url);
    free(q->hits);
    free(q->body);
    free(q->location);
    free(q);
}

/*
 * on the workers: a connection each, a response put together in memory
 */

typedef struct db {
    sqlite3 *conn;
    sqlite3_stmt *get;
    sqlite3_stmt *stats;
    sqlite3_stmt *top;
    sqlite3_stmt *insert;
    sqlite3_stmt *hit;
} db;

static void db_close(void *privdata)
{
    db *d = privdata;
    sqlite3_finalize(d->get);
    sqlite3_finalize(d->stats);
    sqlite3_finalize(d->top);
    sqlite3_finalize(d->insert);
    sqlite3_finalize(d->hit);
    sqlite3_close(d->conn);
    free(d);
}

static bool prepare(db *d, sqlite3_stmt **stmt, const char *sql)
{
    if (sqlite3_prepare_v2(d->conn, sql, -1, stmt, NULL) == SQLITE_OK)
        return true;
    fprintf(stderr, "prepare %s: %s\n", sql, sqlite3_errmsg(d->conn));
    return false;
}

/* NOMUTEX: a connection is used by one thread only, never at the same time
 * by two, so sqlite need not lock it. a reader is opened for writing too,
 * and told to take only queries: a connection opened read only can't read a
 * WAL database before another has made its -shm file */
static db *db_open(bool write)
{
    db *d = calloc(1, sizeof(db));
    if (d == NULL)
        return NULL;
    if (sqlite3_open_v2(db_path, &d->conn, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, NULL) != SQLITE_OK) {
        fprintf(stderr, "open %s: %s\n", db_path, sqlite3_errmsg(d->conn));
        db_close(d);
        return NULL;
    }
    sqlite3_busy_timeout(d->conn, BUSY_TIMEOUT_MS);
    bool ok;
    if (write) {
        ok = prepare(d, &d->insert, "INSERT INTO links (id, url, created_at) VALUES (?, ?, ?)") &&
            prepare(d, &d->hit, "UPDATE links SET hits = hits + ? WHERE id = ?");
    } else {
        ok = sqlite3_exec(d->conn, "PRAGMA query_only = ON", NULL, NULL, NULL) == SQLITE_OK &&
            prepare(d, &d->get, "SELECT url FROM links WHERE id = ?") &&
            prepare(d, &d->stats, "SELECT url, created_at, hits FROM links WHERE id = ?") &&
            prepare(d, &d->top, "SELECT id, url, hits FROM links ORDER BY hits DESC, id LIMIT ?");
    }
    if (!ok) {
        db_close(d);
        return NULL;
    }
    return d;
}

/* on the main thread, inside nw_job_create: one for each worker */
static void *reader_init(nw_job *job)
{
    return db_open(false);
}

static void *writer_init(nw_job *job)
{
    return db_open(true);
}

typedef struct text {
    char *data;
    size_t len;
    size_t size;
    bool failed;
} text;

static void text_add(text *t, const char *s, size_t len)
{
    if (t->failed)
        return;
    if (t->len + len + 1 > t->size) {
        size_t want = (t->len + len + 1) * 2;
        char *data = realloc(t->data, want);
        if (data == NULL) {
            t->failed = true;
            return;
        }
        t->data = data;
        t->size = want;
    }
    memcpy(t->data + t->len, s, len);
    t->len += len;
}

static void text_str(text *t, const char *s)
{
    text_add(t, s, strlen(s));
}

static void text_printf(text *t, const char *fmt, ...)
{
    char buf[128];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (len > 0)
        text_add(t, buf, (size_t)len < sizeof(buf) ? (size_t)len : sizeof(buf) - 1);
}

/* a json string. a url holds no control characters (see url_ok), but a quote
 * or a backslash it may */
static void text_json(text *t, const char *s)
{
    text_str(t, "\"");
    for (; *s; ++s) {
        if (*s == '"' || *s == '\\')
            text_str(t, "\\");
        text_add(t, s, 1);
    }
    text_str(t, "\"");
}

static void set_body(query *q, text *t, const char *type)
{
    if (t->failed) {
        free(t->data);
        q->status = 500;
        return;
    }
    q->body = t->data;
    q->body_size = t->len;
    q->type = type;
}

static void link_json(text *t, uint64_t id, const char *url)
{
    char code[CODE_LEN + 1];
    code_of(id, code);
    text_str(t, "{\"code\":\"");
    text_str(t, code);
    text_str(t, "\",\"url\":");
    text_json(t, url);
}

static void do_get(db *d, query *q)
{
    sqlite3_bind_int64(d->get, 1, q->link);
    int rc = sqlite3_step(d->get);
    if (rc == SQLITE_ROW) {
        q->location = strdup((const char *)sqlite3_column_text(d->get, 0));
        q->status = q->location ? 302 : 500;
    } else {
        q->status = rc == SQLITE_DONE ? 404 : 500;
    }
    sqlite3_reset(d->get);
}

static void do_stats(db *d, query *q)
{
    sqlite3_bind_int64(d->stats, 1, q->link);
    int rc = sqlite3_step(d->stats);
    if (rc == SQLITE_ROW) {
        text t = {0};
        link_json(&t, q->link, (const char *)sqlite3_column_text(d->stats, 0));
        text_printf(&t, ",\"created_at\":%lld,\"hits\":%lld}\n",
                (long long)sqlite3_column_int64(d->stats, 1), (long long)sqlite3_column_int64(d->stats, 2));
        q->status = 200;
        set_body(q, &t, "application/json");
    } else {
        q->status = rc == SQLITE_DONE ? 404 : 500;
    }
    sqlite3_reset(d->stats);
}

static void do_top(db *d, query *q)
{
    sqlite3_bind_int(d->top, 1, q->n);
    text t = {0};
    text_str(&t, "[");
    int rc, count = 0;
    while ((rc = sqlite3_step(d->top)) == SQLITE_ROW) {
        if (count++)
            text_str(&t, ",\n");
        link_json(&t, sqlite3_column_int64(d->top, 0), (const char *)sqlite3_column_text(d->top, 1));
        text_printf(&t, ",\"hits\":%lld}", (long long)sqlite3_column_int64(d->top, 2));
    }
    text_str(&t, "]\n");
    sqlite3_reset(d->top);
    if (rc != SQLITE_DONE) {
        free(t.data);
        q->status = 500;
        return;
    }
    q->status = 200;
    set_body(q, &t, "application/json");
}

static void do_create(db *d, query *q)
{
    q->status = 500;
    for (int i = 0; i < CODE_TRIES; ++i) {
        uint64_t r;
        if (getrandom(&r, sizeof(r), 0) != sizeof(r))
            return;
        uint64_t id = r % CODE_SPACE;
        sqlite3_bind_int64(d->insert, 1, id);
        sqlite3_bind_text(d->insert, 2, q->url, -1, SQLITE_STATIC);
        sqlite3_bind_int64(d->insert, 3, time(NULL));
        int rc = sqlite3_step(d->insert);
        sqlite3_reset(d->insert);
        if (rc == SQLITE_DONE) {
            text t = {0};
            char code[CODE_LEN + 1];
            code_of(id, code);
            text_printf(&t, "%s\n", code);
            q->status = 201;
            set_body(q, &t, "text/plain");
            return;
        }
        /* the code is taken: another one */
        if (rc != SQLITE_CONSTRAINT)
            return;
    }
}

/* all of them or none: what failed is counted again */
static bool write_hits(db *d, hit *h, uint32_t count)
{
    if (sqlite3_exec(d->conn, "BEGIN", NULL, NULL, NULL) != SQLITE_OK)
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        sqlite3_bind_int64(d->hit, 1, h[i].count);
        sqlite3_bind_int64(d->hit, 2, h[i].id);
        int rc = sqlite3_step(d->hit);
        sqlite3_reset(d->hit);
        if (rc != SQLITE_DONE) {
            sqlite3_exec(d->conn, "ROLLBACK", NULL, NULL, NULL);
            return false;
        }
    }
    if (sqlite3_exec(d->conn, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(d->conn, "ROLLBACK", NULL, NULL, NULL);
        return false;
    }
    return true;
}

/* on a worker thread: nothing of asnw here, only the query */
static void on_job(nw_job_entry *entry, void *privdata)
{
    db *d = privdata;
    query *q = entry->request;
    switch (q->kind) {
    case GET:
        do_get(d, q);
        break;
    case STATS:
        do_stats(d, q);
        break;
    case TOP:
        do_top(d, q);
        break;
    case CREATE:
        do_create(d, q);
        break;
    case FLUSH:
        q->status = write_hits(d, q->hits, q->hit_count) ? 200 : 500;
        break;
    }
    entry->result = q;
}

/*
 * on the main thread
 */

static void reply(uint64_t id, int status, const char *type, const char *body, size_t size, const char *location)
{
    char line[64];
    if (body == NULL) {
        snprintf(line, sizeof(line), "%s\n", nw_http_status_text(status));
        body = line;
        size = strlen(line);
        type = "text/plain";
    }
    nw_http_response rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.status = status;
    nw_http_add_header(&rsp, "Content-Type", type);
    if (location)
        nw_http_add_header(&rsp, "Location", location);
    rsp.body = body;
    rsp.body_size = size;
    /* -1: the client has left, nobody to tell */
    nw_http_reply_id(svr, id, &rsp);
}

/* the status and its text, nothing more */
static void reply_status(uint64_t id, int status)
{
    reply(id, status, NULL, NULL, 0, NULL);
}

/* a link not counted yet is added: without the memory for it, these hits
 * are not counted */
static void count_hits(uint64_t id, uint64_t count)
{
    nw_dict_entry *e = nw_dict_find(hits, id);
    if (e)
        e->val = (void *)((uintptr_t)e->val + count);
    else
        nw_dict_add(hits, id, (void *)(uintptr_t)count);
}

/* hits that were not written: counted again, for the next flush */
static void count_again(const hit *h, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
        count_hits(h[i].id, h[i].count);
}

/* the hits counted in memory, into h, which has room for all of them */
static uint32_t copy_hits(hit *h)
{
    nw_dict_iterator iter;
    nw_dict_entry *e;
    uint32_t n = 0;
    nw_dict_iter_init(&iter, hits);
    while ((e = nw_dict_next(&iter)) != NULL) {
        h[n].id = e->key;
        h[n].count = (uintptr_t)e->val;
        n++;
    }
    return n;
}

static void on_finish(nw_job_entry *entry)
{
    query *q = entry->result;
    if (q->kind == FLUSH)
        return;
    if (q->kind == GET && q->status == 302)
        count_hits(q->link, 1);
    reply(entry->id, q->status, q->type, q->body, q->body_size, q->location);
}

/* also for a query that was never done (nw_job_release drops what waits):
 * hits that were not written are counted again */
static void on_cleanup(nw_job_entry *entry)
{
    query *q = entry->request;
    if (q->kind == FLUSH && q->status != 200)
        count_again(q->hits, q->hit_count);
    query_free(q);
}

/* the hits counted since the last time, to the writer */
static void on_flush(nw_timer *timer, void *privdata)
{
    uint32_t count = nw_dict_count(hits);
    if (count == 0)
        return;
    query *q = calloc(1, sizeof(query));
    hit *h = malloc(count * sizeof(hit));
    if (q == NULL || h == NULL) {
        /* again next time */
        free(q);
        free(h);
        return;
    }
    q->kind = FLUSH;
    q->hits = h;
    q->hit_count = copy_hits(h);
    nw_dict_clear(hits);
    if (nw_job_add(writer, 0, q) < 0) {
        count_again(q->hits, q->hit_count);
        query_free(q);
    }
}

/* http or https, printable ascii only: no space, no line break that could
 * get into the Location header */
static bool url_ok(const char *url, size_t len)
{
    if (len == 0 || len > MAX_URL)
        return false;
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)
        return false;
    for (size_t i = 0; i < len; ++i) {
        if (url[i] <= 32 || url[i] >= 127)
            return false;
    }
    return true;
}

/* n=<number> or nothing */
static bool parse_top(const char *query_string, int *n)
{
    *n = DEFAULT_TOP;
    if (query_string[0] == 0)
        return true;
    if (strncmp(query_string, "n=", 2) != 0 || query_string[2] == 0)
        return false;
    int value = 0;
    for (const char *p = query_string + 2; *p; ++p) {
        if (*p < '0' || *p > '9' || value > MAX_TOP)
            return false;
        value = value * 10 + (*p - '0');
    }
    if (value < 1 || value > MAX_TOP)
        return false;
    *n = value;
    return true;
}

/* a query to a pool, or 503 at once: too many wait already, or no memory.
 * q->url is taken either way */
static void submit(nw_job *pool, nw_ses *ses, query *q)
{
    query *job = NULL;
    if (nw_job_pending(pool) < MAX_WAITING)
        job = malloc(sizeof(query));
    if (job) {
        *job = *q;
        if (nw_job_add(pool, ses->id, job) == 0)
            return;
        free(job);
    }
    free(q->url);
    reply_status(ses->id, 503);
}

/* /<code>, then what follows, in *rest: "" or "/stats" ... */
static bool match_code(const char *path, uint64_t *link, const char **rest)
{
    if (path[0] != '/')
        return false;
    const char *code = path + 1;
    size_t len = strcspn(code, "/");
    if (!id_of(code, len, link))
        return false;
    *rest = code + len;
    return true;
}

/* POST /links, the url in the body */
static void link_create(nw_ses *ses, nw_http_request *req)
{
    /* what echo and curl --data-binary leave at the end */
    size_t len = req->body_size;
    const char *body = req->body;
    while (len > 0 && (body[len - 1] == '\n' || body[len - 1] == '\r'))
        len--;
    if (!url_ok(body, len)) {
        reply_status(ses->id, 400);
        return;
    }
    query q = { .kind = CREATE, .url = strndup(body, len) };
    if (q.url == NULL) {
        reply_status(ses->id, 500);
        return;
    }
    submit(writer, ses, &q);
}

/* GET /top?n=10 */
static void top_start(nw_ses *ses, nw_http_request *req)
{
    query q = { .kind = TOP };
    if (!parse_top(req->query, &q.n)) {
        reply_status(ses->id, 400);
        return;
    }
    submit(readers, ses, &q);
}

/* GET /Ab3xYz: a redirect */
static void link_get(nw_ses *ses, uint64_t link)
{
    query q = { .kind = GET, .link = link };
    submit(readers, ses, &q);
}

/* GET /Ab3xYz/stats */
static void link_stats(nw_ses *ses, uint64_t link)
{
    query q = { .kind = STATS, .link = link };
    submit(readers, ses, &q);
}

/* the routes, and nothing else: each handler answers by itself. /links
 * takes POST only, every other path GET only */
static void on_request(nw_ses *ses, nw_http_request *req)
{
    bool get = strcmp(req->method, "GET") == 0;
    bool post = strcmp(req->method, "POST") == 0;
    uint64_t link;
    const char *rest;

    if (strcmp(req->path, "/links") == 0) {
        if (post)
            link_create(ses, req);
        else
            reply_status(ses->id, 405);
    } else if (!get) {
        reply_status(ses->id, 405);
    } else if (strcmp(req->path, "/top") == 0) {
        top_start(ses, req);
    } else if (match_code(req->path, &link, &rest)) {
        if (rest[0] == 0)
            link_get(ses, link);
        else if (strcmp(rest, "/stats") == 0)
            link_stats(ses, link);
        else
            reply_status(ses->id, 404);
    } else {
        reply_status(ses->id, 404);
    }
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    fprintf(stderr, "error: %s, peer: %s\n", msg, nw_sock_human_addr(&ses->peer_addr));
}

static void on_signal(int signum, void *privdata)
{
    /* the requests that are being handled get their answers first */
    nw_http_svr_shutdown(svr);
    nw_loop_break_later(NW_HTTP_SHUTDOWN_TIMEOUT);
}

static bool create_schema(void)
{
    sqlite3 *conn;
    if (sqlite3_open(db_path, &conn) != SQLITE_OK) {
        printf("open %s: %s\n", db_path, sqlite3_errmsg(conn));
        sqlite3_close(conn);
        return false;
    }
    char *err = NULL;
    int rc = sqlite3_exec(conn,
            "PRAGMA journal_mode = WAL;"
            "CREATE TABLE IF NOT EXISTS links ("
            "    id INTEGER PRIMARY KEY,"
            "    url TEXT NOT NULL,"
            "    created_at INTEGER NOT NULL,"
            "    hits INTEGER NOT NULL DEFAULT 0)", NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        printf("schema: %s\n", err);
        sqlite3_free(err);
    }
    sqlite3_close(conn);
    return rc == SQLITE_OK;
}

/* at the end: what the pools did not write */
static void write_rest(void)
{
    uint32_t count = nw_dict_count(hits);
    if (count == 0)
        return;
    db *d = db_open(true);
    hit *h = malloc(count * sizeof(hit));
    if (d && h) {
        uint32_t n = copy_hits(h);
        printf("hits of %u links written at the end: %s\n", n, write_hits(d, h, n) ? "ok" : "failed");
    } else {
        printf("hits of %u links lost: out of memory\n", count);
    }
    free(h);
    if (d)
        db_close(d);
}

int main(int argc, char *argv[])
{
    if (argc < 3 || argc > 4) {
        printf("usage: %s bind database [readers]\n", argv[0]);
        exit(0);
    }
    db_path = argv[2];
    int reader_count = argc == 4 ? atoi(argv[3]) : 4;
    if (reader_count < 1)
        reader_count = 1;
    if (!create_schema())
        exit(1);

    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    if (nw_sock_addr_parse(argv[1], &bind.addr, &bind.sock_type) < 0 || bind.sock_type != SOCK_STREAM) {
        printf("bind: %s is not a stream address\n", argv[1]);
        exit(1);
    }

    hits = nw_dict_create(0);
    nw_job_type type;
    memset(&type, 0, sizeof(type));
    type.on_job = on_job;
    type.on_finish = on_finish;
    type.on_cleanup = on_cleanup;
    type.on_release = db_close;
    type.on_init = reader_init;
    readers = nw_job_create(reader_count, &type, NULL);
    type.on_init = writer_init;
    writer = nw_job_create(1, &type, NULL);
    if (hits == NULL || readers == NULL || writer == NULL) {
        printf("nw_job_create fail\n");
        exit(1);
    }

    nw_http_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    nw_http_svr_type svr_type;
    memset(&svr_type, 0, sizeof(svr_type));
    svr_type.on_request = on_request;
    svr_type.on_error_msg = on_error_msg;
    svr = nw_http_svr_create(&cfg, &svr_type, NULL);
    if (svr == NULL || nw_http_svr_start(svr) < 0) {
        printf("nw_http_svr_create or nw_http_svr_start fail\n");
        exit(1);
    }

    nw_timer_set(&flush_timer, FLUSH_INTERVAL, true, on_flush, NULL);
    nw_timer_start(&flush_timer);
    nw_loop_signal(SIGINT, on_signal, NULL);
    nw_loop_signal(SIGTERM, on_signal, NULL);

    printf("shortlink start, %d readers, %s\n", reader_count, db_path);
    nw_loop_run();
    printf("shortlink stop\n");

    /* no more requests, then no more queries: what a pool drops goes to
     * on_cleanup, which counts the hits of a flush that waited again. those
     * are written last, on this thread */
    nw_timer_stop(&flush_timer);
    nw_http_svr_release(svr);
    nw_job_release(readers);
    nw_job_release(writer);
    write_rest();
    nw_dict_release(hits);
    nw_loop_release();
    return 0;
}
