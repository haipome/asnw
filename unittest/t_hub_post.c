/*
 * nw_hub_post: data for every worker, given to on_post once on each, which
 * picks the connections that want it. here, as a push service would: each
 * worker keeps the ids of its connections that subscribed, in a table only
 * it touches, and sends to those.
 *
 * - from the hub thread: on_post once on every worker, with a copy aligned
 *   to 8 bytes; subscribers get the message, the others don't
 * - in order with a nw_hub_send made after it from the same thread
 * - from a thread of its own, many in a row: each worker gets them all, in
 *   order
 * - from a worker: its own on_post is called before nw_hub_post returns
 * - queue_limit: a worker stuck in on_post refuses what is over the limit,
 *   the others still get it (-1)
 * - what is queued when the hub is released is still handed to on_post,
 *   before on_thread_stop
 * - a hub without on_post: -1
 */
# include <pthread.h>
# include "common.h"
# include "nw_hub.h"

# define THREADS 3
# define CLIENTS 9
# define SUBSCRIBERS 5
# define SEQS 1000

# define ADD(var) __atomic_fetch_add(&(var), 1, __ATOMIC_SEQ_CST)
# define GET(var) __atomic_load_n(&(var), __ATOMIC_SEQ_CST)
# define SET(var, value) __atomic_store_n(&(var), value, __ATOMIC_SEQ_CST)

static nw_hub *hub, *small;
static int wrong;
/* by worker index; a row is written by its worker only */
static int posts[THREADS];
static int last_seq[THREADS];
static uint64_t subs[THREADS][CLIENTS];
static int sub_count[THREADS];
/* on the worker that calls nw_hub_post itself */
static __thread bool posting_here;
static __thread int posts_here;

/* the small hub: worker 0 is held in on_post until let go */
static int small_posts[2];
static int held, let_go;
static int stopped[2];

static void push(nw_hub *hub, uint32_t index, const char *text, size_t len)
{
    char line[64];
    int n = snprintf(line, sizeof(line), "got %.*s\n", (int)len, text);
    for (int i = 0; i < sub_count[index]; ++i) {
        nw_ses *ses = nw_svr_get(nw_hub_svr(hub), subs[index][i]);
        if (ses == NULL || nw_ses_send(ses, line, n) != 0)
            ADD(wrong);
    }
}

static void on_post(nw_hub *one, uint32_t index, const void *data, size_t size)
{
    /* on the worker it names, which has its nw_svr */
    if (nw_hub_index(one) != (int)index || nw_hub_svr(one) == NULL)
        ADD(wrong);
    /* a copy unless it was made by this thread itself */
    if (!posting_here && ((uintptr_t)data & 7) != 0)
        ADD(wrong);

    if (one == small) {
        if (GET(stopped[index]))
            ADD(wrong);
        ADD(small_posts[index]);
        if (index == 0 && size == 4 && memcmp(data, "hold", 4) == 0) {
            SET(held, 1);
            while (!GET(let_go))
                usleep(1000);
        }
        return;
    }
    if (one != hub)
        ADD(wrong);
    posts_here++;
    ADD(posts[index]);
    const char *text = data;
    int seq;
    if (size > 4 && memcmp(text, "say ", 4) == 0) {
        push(one, index, text + 4, size - 4);
    } else if (size < 16 && sscanf(text, "seq %d", &seq) == 1) {
        /* one after the other, none lost */
        if (seq != GET(last_seq[index]) + 1)
            ADD(wrong);
        SET(last_seq[index], seq);
    } else {
        ADD(wrong);
    }
}

static void on_thread_stop(nw_hub *one, uint32_t index)
{
    if (one == small)
        SET(stopped[index], 1);
}

static void on_close(nw_ses *ses)
{
    int index = nw_hub_index(hub);
    for (int i = 0; i < sub_count[index]; ++i) {
        if (subs[index][i] == ses->id) {
            subs[index][i] = subs[index][--sub_count[index]];
            break;
        }
    }
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    char line[64];
    char *text = data;
    text[size - 1] = 0;
    int index = nw_hub_index(hub);

    if (strcmp(text, "id") == 0) {
        int len = snprintf(line, sizeof(line), "id %llu\n", (unsigned long long)ses->id);
        CHECK_EQ(nw_ses_send(ses, line, len), 0);
    } else if (strcmp(text, "sub") == 0) {
        subs[index][sub_count[index]++] = ses->id;
        CHECK_EQ(nw_ses_send(ses, "subbed\n", 7), 0);
    } else if (strcmp(text, "post") == 0) {
        /* the own worker first, at once, with the data as it is */
        int before = posts_here;
        posting_here = true;
        CHECK_EQ(nw_hub_post(hub, "say local", 9), 0);
        posting_here = false;
        if (posts_here != before + 1)
            ADD(wrong);
    } else {
        ADD(wrong);
    }
}

/* the clients, all on the main thread */
struct client {
    nw_clt *clt;
    uint64_t id;
    int subbed, hub, first, after, after_in_order, local;
};

static struct client clients[CLIENTS];

static void clt_on_connect(nw_ses *ses, bool result)
{
    CHECK(result);
    CHECK_EQ(nw_ses_send(ses, "id\n", 3), 0);
}

static void clt_on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    struct client *c = ses->privdata;
    char *text = data;
    text[size - 1] = 0;
    unsigned long long id;
    if (sscanf(text, "id %llu", &id) == 1) {
        c->id = id;
    } else if (strcmp(text, "subbed") == 0) {
        c->subbed++;
    } else if (strcmp(text, "got hub") == 0) {
        c->hub++;
    } else if (strcmp(text, "got first") == 0) {
        c->first++;
    } else if (strcmp(text, "after") == 0) {
        c->after++;
        c->after_in_order = c->first == 1;
    } else if (strcmp(text, "got local") == 0) {
        c->local++;
    } else {
        fprintf(stderr, "unexpected: %s\n", text);
        exit(1);
    }
}

static int sum(int offset)
{
    int total = 0;
    for (int i = 0; i < CLIENTS; ++i)
        total += *(int *)((char *)&clients[i] + offset);
    return total;
}
# define SUM(field) sum(offsetof(struct client, field))

static int have_id(void)
{
    int count = 0;
    for (int i = 0; i < CLIENTS; ++i)
        count += clients[i].id != 0;
    return count;
}

static bool all_seqs(void)
{
    for (int i = 0; i < THREADS; ++i) {
        if (GET(last_seq[i]) != SEQS)
            return false;
    }
    return true;
}

/* run the loop until cond holds, 20 seconds at most */
# define WAIT(cond) do { \
    for (int _i = 0; _i < 1000 && !(cond); ++_i) \
        ut_run_for(0.02); \
    CHECK(cond); \
} while (0)

/* a thread of its own, as one reading from a queue */
static void *poster(void *arg)
{
    char text[16];
    for (int seq = 1; seq <= SEQS; ++seq) {
        int len = snprintf(text, sizeof(text), "seq %d", seq);
        CHECK_EQ(nw_hub_post(hub, text, len + 1), 0);
    }
    return NULL;
}

static void *letter_go(void *arg)
{
    usleep(50000);
    SET(let_go, 1);
    return NULL;
}

static nw_hub *make_hub(uint32_t threads, size_t queue_limit, bool with_post)
{
    static nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_hub_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.svr.bind_count = 1;
    cfg.svr.binds = &bind;
    cfg.svr.max_pkg_size = 1024;
    cfg.thread_count = threads;
    cfg.queue_limit = queue_limit;
    nw_hub_type type;
    memset(&type, 0, sizeof(type));
    type.svr.decode_pkg = ut_line_decode;
    type.svr.on_recv_pkg = on_recv_pkg;
    type.svr.on_close = on_close;
    type.on_thread_stop = on_thread_stop;
    if (with_post)
        type.on_post = on_post;
    nw_hub *one = nw_hub_create(&cfg, &type, NULL);
    CHECK(one != NULL);
    return one;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    hub = make_hub(THREADS, 0, true);
    CHECK_EQ(nw_hub_start(hub), 0);

    char addr[64];
    snprintf(addr, sizeof(addr), "tcp@127.0.0.1:%d", ut_svr_port(hub->acceptor, 0));
    nw_clt_type ct;
    memset(&ct, 0, sizeof(ct));
    ct.decode_pkg = ut_line_decode;
    ct.on_recv_pkg = clt_on_recv_pkg;
    ct.on_connect = clt_on_connect;
    for (int i = 0; i < CLIENTS; ++i) {
        clients[i].clt = ut_clt(addr, &ct, 1024, 10, &clients[i]);
        CHECK_EQ(nw_clt_start(clients[i].clt), 0);
    }
    WAIT(have_id() == CLIENTS);
    for (int i = 0; i < SUBSCRIBERS; ++i)
        CHECK_EQ(nw_ses_send(&clients[i].clt->ses, "sub\n", 4), 0);
    WAIT(SUM(subbed) == SUBSCRIBERS);

    /* from the hub thread: every worker once, only subscribers hear it */
    CHECK_EQ(nw_hub_post(hub, "say hub", 7), 0);
    WAIT(SUM(hub) == SUBSCRIBERS);
    for (int i = 0; i < THREADS; ++i)
        WAIT(GET(posts[i]) == 1);
    ut_run_for(0.05);
    for (int i = 0; i < CLIENTS; ++i)
        CHECK_EQ(clients[i].hub, i < SUBSCRIBERS ? 1 : 0);

    /* a post, then a send from the same thread: they arrive in that order */
    CHECK_EQ(nw_hub_post(hub, "say first", 9), 0);
    CHECK_EQ(nw_hub_send(hub, clients[0].id, "after\n", 6), 0);
    WAIT(SUM(first) == SUBSCRIBERS && clients[0].after == 1);
    CHECK(clients[0].after_in_order);

    /* from a thread of its own, many in a row */
    pthread_t thread;
    CHECK_EQ(pthread_create(&thread, NULL, poster, NULL), 0);
    WAIT(all_seqs());
    CHECK_EQ(pthread_join(thread, NULL), 0);

    /* from a worker */
    CHECK_EQ(nw_ses_send(&clients[SUBSCRIBERS].clt->ses, "post\n", 5), 0);
    WAIT(SUM(local) == SUBSCRIBERS);
    for (int i = 0; i < THREADS; ++i)
        WAIT(GET(posts[i]) == 3 + SEQS);
    CHECK_EQ(GET(wrong), 0);

    /* queue_limit: worker 0 is held in on_post; 60 bytes wait for it, 60
     * more would go over 100 and are refused there, worker 1 gets all */
    small = make_hub(2, 100, true);
    CHECK_EQ(nw_hub_post(small, "hold", 4), 0);
    for (int i = 0; i < 2000 && !GET(held); ++i)
        usleep(1000);
    CHECK(GET(held));
    char big[60];
    memset(big, 'x', sizeof(big));
    CHECK_EQ(nw_hub_post(small, big, sizeof(big)), 0);
    /* worker 1 has taken it, so only worker 0 is full */
    for (int i = 0; i < 2000 && GET(small_posts[1]) < 2; ++i)
        usleep(1000);
    CHECK_EQ(GET(small_posts[1]), 2);
    CHECK_EQ(nw_hub_post(small, big, sizeof(big)), -1);
    for (int i = 0; i < 2000 && GET(small_posts[1]) < 3; ++i)
        usleep(1000);
    CHECK_EQ(GET(small_posts[1]), 3);
    CHECK_EQ(GET(small_posts[0]), 1);

    /* released while one is still queued for worker 0: it is handed over
     * when the worker is let go, before on_thread_stop */
    CHECK_EQ(pthread_create(&thread, NULL, letter_go, NULL), 0);
    nw_hub_release(small);
    CHECK_EQ(pthread_join(thread, NULL), 0);
    CHECK_EQ(GET(small_posts[0]), 2);
    CHECK_EQ(GET(stopped[0]), 1);
    CHECK_EQ(GET(stopped[1]), 1);

    /* no on_post: nothing to hand it to */
    nw_hub *none = make_hub(1, 0, false);
    CHECK_EQ(nw_hub_post(none, "say none", 8), -1);
    nw_hub_release(none);

    CHECK_EQ(GET(wrong), 0);
    for (int i = 0; i < CLIENTS; ++i)
        nw_clt_release(clients[i].clt);
    nw_hub_release(hub);
    nw_loop_release();
    return 0;
}
