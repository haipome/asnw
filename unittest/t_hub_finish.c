/*
 * nw_hub_run with on_finish: on_job runs on a worker, then on_finish runs
 * with its result on the thread that asked.
 *
 * - from the hub thread to every worker: the right threads, the result,
 *   the order
 * - a result that is bigger than the request, and one with no data at all
 * - a worker that asks another worker, and one that asks itself
 * - nw_hub_run_all: a result from every worker, to the hub thread and to
 *   a worker that asked
 * - a thread that is none of the hub can't ask for a result
 * - queue_limit: what is asked of a worker that is stuck is refused beyond
 *   it, by nw_hub_run, nw_hub_run_all and nw_hub_send, and the others go
 *   on; what comes back is never held up by it
 * - the queue of the hub thread does not keep its loop running
 * - a hub released while results wait for the hub thread, which are then
 *   dropped
 * - nothing to send, with no pointer to it
 *
 * Says most under ThreadSanitizer (make check-tsan).
 */
# include <pthread.h>
# include "common.h"
# include "nw_hub.h"

# define THREADS 4
# define ROUNDS  200

# define ADD(var) __atomic_fetch_add(&(var), 1, __ATOMIC_SEQ_CST)
# define GET(var) __atomic_load_n(&(var), __ATOMIC_SEQ_CST)

static nw_hub *hub;
static pthread_t main_thread;
/* written by the workers */
static int wrong, jobs_done;
/* only used on the main thread */
static int finished, last_seq[THREADS], big_finished, empty_finished;
/* written by worker 0 */
static int relay_finished, self_finished;
/* only used on the main thread */
static int all_finished, all_seen[THREADS];
/* written by worker 3 */
static int all_finished_on_worker, all_seen_on_worker[THREADS];

struct req {
    int index;
    int seq;
    int result;
    char pad[100];
};

static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    return max;
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

/* ---- from the hub thread ---- */

static void on_job(nw_hub *h, void *data, size_t size)
{
    struct req *req = data;
    if (h != hub || size != sizeof(*req) || nw_hub_index(h) != req->index || pthread_equal(pthread_self(), main_thread))
        ADD(wrong);
    req->result = req->seq * 2 + req->index;
    ADD(jobs_done);
}

static void on_finish(nw_hub *h, void *data, size_t size)
{
    struct req *req = data;
    CHECK(h == hub);
    CHECK_EQ(size, sizeof(*req));
    CHECK(pthread_equal(pthread_self(), main_thread));
    CHECK_EQ(nw_hub_index(h), -1);
    CHECK_EQ(req->result, req->seq * 2 + req->index);
    /* what one thread asked one worker comes back in that order */
    CHECK_EQ(req->seq, last_seq[req->index] + 1);
    last_seq[req->index] = req->seq;
    finished++;
}

/* ---- a result that does not fit in the request ---- */

struct big_req {
    char *text;
    size_t size;
};

static void on_big_job(nw_hub *h, void *data, size_t size)
{
    struct big_req *req = data;
    req->size = 100000;
    req->text = malloc(req->size);
    memset(req->text, 'a' + nw_hub_index(h), req->size);
}

static void on_big_finish(nw_hub *h, void *data, size_t size)
{
    struct big_req *req = data;
    CHECK_EQ(req->size, 100000);
    CHECK(req->text[0] == 'a' + 2 && req->text[req->size - 1] == 'a' + 2);
    free(req->text);
    big_finished++;
}

static void on_empty_job(nw_hub *h, void *data, size_t size)
{
    if (size != 0)
        ADD(wrong);
}

static void on_empty_finish(nw_hub *h, void *data, size_t size)
{
    CHECK_EQ(size, 0);
    CHECK(pthread_equal(pthread_self(), main_thread));
    empty_finished++;
}

/* ---- a worker asks ---- */

static void on_relay_job(nw_hub *h, void *data, size_t size)
{
    int *value = data;
    if (nw_hub_index(h) != 1)
        ADD(wrong);
    *value += 1;
}

/* back on worker 0, which asked */
static void on_relay_finish(nw_hub *h, void *data, size_t size)
{
    int *value = data;
    if (nw_hub_index(h) != 0 || *value != 42)
        ADD(wrong);
    ADD(relay_finished);
}

static void on_self_job(nw_hub *h, void *data, size_t size)
{
    int *value = data;
    *value += 1;
}

static void on_self_finish(nw_hub *h, void *data, size_t size)
{
    int *value = data;
    if (nw_hub_index(h) != 0 || *value != 8)
        ADD(wrong);
    ADD(self_finished);
}

/* on worker 0 */
static void on_ask(nw_hub *h, void *data, size_t size)
{
    int value = 41;
    if (nw_hub_run(h, 1, on_relay_job, on_relay_finish, &value, sizeof(value)) != 0)
        ADD(wrong);
    /* a worker that asks itself has both done before the call returns */
    value = 7;
    int before = GET(self_finished);
    if (nw_hub_run(h, 0, on_self_job, on_self_finish, &value, sizeof(value)) != 0 || GET(self_finished) != before + 1)
        ADD(wrong);
    /* its own copy was changed, not what was passed in */
    if (value != 7)
        ADD(wrong);
}

/* ---- all of them ---- */

static void on_all_job(nw_hub *h, void *data, size_t size)
{
    int *value = data;
    /* the block is this worker's own: what the others write is not seen */
    if (*value != 1000)
        ADD(wrong);
    *value += nw_hub_index(h);
}

static void on_all_finish(nw_hub *h, void *data, size_t size)
{
    int *value = data;
    CHECK(pthread_equal(pthread_self(), main_thread));
    CHECK(*value >= 1000 && *value < 1000 + THREADS);
    all_seen[*value - 1000]++;
    all_finished++;
}

/* back on worker 3, which asked, its own answer among them */
static void on_all_finish_on_worker(nw_hub *h, void *data, size_t size)
{
    int *value = data;
    if (nw_hub_index(h) != 3 || *value < 1000 || *value >= 1000 + THREADS)
        ADD(wrong);
    else
        ADD(all_seen_on_worker[*value - 1000]);
    ADD(all_finished_on_worker);
}

/* on worker 3 */
static void on_ask_all(nw_hub *h, void *data, size_t size)
{
    int value = 1000;
    if (nw_hub_run_all(h, on_all_job, on_all_finish_on_worker, &value, sizeof(value)) != 0)
        ADD(wrong);
}

/* ---- a worker that is stuck ---- */

static int stuck, let_go, sized[THREADS], sized_finished;

static void on_stuck_job(nw_hub *h, void *data, size_t size)
{
    ADD(stuck);
    while (GET(let_go) == 0)
        usleep(1000);
}

/* counts what it is given on each worker */
static void on_sized_job(nw_hub *h, void *data, size_t size)
{
    __atomic_fetch_add(&sized[nw_hub_index(h)], (int)size + 1, __ATOMIC_SEQ_CST);
}

static void on_sized_finish(nw_hub *h, void *data, size_t size)
{
    sized_finished++;
}

static int sentinel;

static void on_sentinel_job(nw_hub *h, void *data, size_t size)
{
    ADD(sentinel);
}

/* ---- a thread that is none of the hub ---- */

static void *stranger(void *arg)
{
    struct req req;
    memset(&req, 0, sizeof(req));
    req.seq = -1;
    /* nowhere to bring a result back to */
    if (nw_hub_run(hub, 0, on_job, on_finish, &req, sizeof(req)) != -1)
        ADD(wrong);
    int value = 1000;
    if (nw_hub_run_all(hub, on_all_job, on_all_finish, &value, sizeof(value)) != -1)
        ADD(wrong);
    /* without one it may ask, as before */
    if (nw_hub_run(hub, 1, on_empty_job, NULL, NULL, 0) != 0)
        ADD(wrong);
    return NULL;
}

static void on_tick(nw_timer *timer, void *privdata)
{
}

static nw_hub *create(size_t queue_limit)
{
    static nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_hub_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.svr.bind_count = 1;
    cfg.svr.binds = &bind;
    cfg.svr.max_pkg_size = 1024;
    cfg.thread_count = THREADS;
    cfg.queue_limit = queue_limit;
    nw_hub_type type;
    memset(&type, 0, sizeof(type));
    type.svr.decode_pkg = decode_pkg;
    type.svr.on_recv_pkg = on_recv_pkg;
    return nw_hub_create(&cfg, &type, NULL);
}

/* run the loop until cond holds, for a few seconds at most */
# define WAIT(cond) do { \
    for (int _i = 0; _i < 500 && !(cond); ++_i) \
        ut_run_for(0.01); \
    CHECK(cond); \
} while (0)

int main(void)
{
    main_thread = pthread_self();
    hub = create(0);
    CHECK(hub != NULL);

    /* the queue of this thread is no reason for its loop to go on: with
     * nothing else to wait for than a timer, the loop ends with it */
    nw_timer tick;
    nw_timer_set(&tick, 0.05, false, on_tick, NULL);
    nw_timer_start(&tick);
    nw_loop_run();

    /* to every worker and back */
    for (int seq = 1; seq <= ROUNDS; ++seq) {
        for (int i = 0; i < THREADS; ++i) {
            struct req req;
            memset(&req, 0, sizeof(req));
            req.index = i;
            req.seq = seq;
            CHECK_EQ(nw_hub_run(hub, i, on_job, on_finish, &req, sizeof(req)), 0);
        }
    }
    CHECK_EQ(finished, 0);      /* nothing before the loop runs */
    WAIT(finished == ROUNDS * THREADS);
    CHECK_EQ(GET(jobs_done), ROUNDS * THREADS);

    /* a big result, and no data */
    struct big_req big;
    memset(&big, 0, sizeof(big));
    CHECK_EQ(nw_hub_run(hub, 2, on_big_job, on_big_finish, &big, sizeof(big)), 0);
    CHECK_EQ(nw_hub_run(hub, 3, on_empty_job, on_empty_finish, NULL, 0), 0);
    WAIT(big_finished == 1 && empty_finished == 1);
    CHECK(big.text == NULL);

    /* a worker asks another one, and itself */
    CHECK_EQ(nw_hub_run(hub, 0, on_ask, NULL, NULL, 0), 0);
    WAIT(GET(relay_finished) == 1 && GET(self_finished) == 1);

    /* all of them at once: one answer from each, here and on a worker */
    int value = 1000;
    CHECK_EQ(nw_hub_run_all(hub, on_all_job, on_all_finish, &value, sizeof(value)), 0);
    CHECK_EQ(nw_hub_run(hub, 3, on_ask_all, NULL, NULL, 0), 0);
    WAIT(all_finished == THREADS && GET(all_finished_on_worker) == THREADS);
    for (int i = 0; i < THREADS; ++i) {
        CHECK_EQ(all_seen[i], 1);
        CHECK_EQ(GET(all_seen_on_worker[i]), 1);
    }
    CHECK_EQ(value, 1000);

    /* a thread of our own */
    pthread_t thread;
    CHECK_EQ(pthread_create(&thread, NULL, stranger, NULL), 0);
    pthread_join(thread, NULL);
    CHECK_EQ(nw_hub_run(hub, THREADS, on_job, on_finish, NULL, 0), -1);

    CHECK_EQ(GET(wrong), 0);
    nw_hub_release(hub);

    /* queue_limit holds back what is asked, never what comes back: one
     * request at a time gets through, and the results of all of them wait
     * here, far more than the limit, until the loop runs */
    hub = create(2 * sizeof(struct req));
    CHECK(hub != NULL);
    finished = 0;
    jobs_done = 0;
    memset(last_seq, 0, sizeof(last_seq));
    for (int seq = 1; seq <= ROUNDS; ++seq) {
        struct req req;
        memset(&req, 0, sizeof(req));
        req.index = 1;
        req.seq = seq;
        CHECK_EQ(nw_hub_run(hub, 1, on_job, on_finish, &req, sizeof(req)), 0);
        for (int i = 0; i < 5000 && GET(jobs_done) < seq; ++i)
            usleep(1000);
        CHECK_EQ(GET(jobs_done), seq);
    }
    CHECK_EQ(finished, 0);
    WAIT(finished == ROUNDS);
    CHECK_EQ(GET(wrong), 0);

    nw_hub_release(hub);

    /* a worker that is stuck: what is asked of it waits, up to queue_limit */
    hub = create(1000);
    CHECK(hub != NULL);
    CHECK_EQ(nw_hub_run(hub, 1, on_stuck_job, NULL, NULL, 0), 0);
    for (int i = 0; i < 5000 && GET(stuck) == 0; ++i)
        usleep(1000);
    CHECK_EQ(GET(stuck), 1);
    char block[400];
    memset(block, 'x', sizeof(block));
    CHECK_EQ(nw_hub_run(hub, 1, on_sized_job, NULL, block, 400), 0);
    CHECK_EQ(nw_hub_run(hub, 1, on_sized_job, on_sized_finish, block, 400), 0);
    /* 1200 would wait: refused, with or without a result to bring back,
     * and so is a send */
    CHECK_EQ(nw_hub_run(hub, 1, on_sized_job, NULL, block, 400), -1);
    CHECK_EQ(nw_hub_run(hub, 1, on_sized_job, on_sized_finish, block, 400), -1);
    uint64_t nobody = ((uint64_t)1 << 48) + 12345;
    CHECK_EQ(nw_hub_send(hub, nobody, block, 400), -1);
    /* all of them: not the one that is stuck, and the others still do it */
    CHECK_EQ(nw_hub_run_all(hub, on_sized_job, NULL, block, 400), -1);
    CHECK_EQ(nw_hub_run_all(hub, on_sized_job, on_sized_finish, block, 400), -1);
    /* what still fits is taken, and what has no data always is */
    CHECK_EQ(nw_hub_run(hub, 1, on_sized_job, NULL, block, 150), 0);
    CHECK_EQ(nw_hub_run(hub, 1, on_sized_job, NULL, NULL, 0), 0);
    CHECK_EQ(nw_hub_close(hub, nobody), 0);
    CHECK_EQ(nw_hub_shutdown(hub, nobody), 0);
    /* the others did it while that one was stuck: both calls for all,
     * and the result of the second came back from each of them */
    WAIT(GET(sized[0]) == 802 && GET(sized[2]) == 802 && GET(sized[3]) == 802 && sized_finished == 3);
    CHECK_EQ(GET(sized[1]), 0);
    ADD(let_go);
    /* now it does what was taken, and none of what was refused: 400, 400
     * with its result, 150 and the empty one */
    WAIT(GET(sized[1]) == 401 + 401 + 151 + 1 && sized_finished == 4);
    ut_run_for(0.05);
    CHECK_EQ(GET(sized[1]), 954);
    CHECK_EQ(sized_finished, 4);
    /* and there is room again */
    CHECK_EQ(nw_hub_run(hub, 1, on_sized_job, NULL, block, 400), 0);
    CHECK_EQ(nw_hub_send(hub, nobody, block, 400), 0);
    WAIT(GET(sized[1]) == 954 + 401);

    /* nothing to send, and no pointer to it */
    CHECK_EQ(nw_hub_send(hub, nobody, NULL, 0), 0);
    CHECK_EQ(nw_hub_broadcast(hub, NULL, 0), 0);
    CHECK_EQ(GET(wrong), 0);

    /* released while results wait here: the job after them on the same
     * worker has run, so they have all arrived. they are dropped, nothing
     * is called any more, and nothing is lost track of */
    finished = 0;
    memset(last_seq, 0, sizeof(last_seq));
    for (int seq = 1; seq <= 5; ++seq) {
        struct req req;
        memset(&req, 0, sizeof(req));
        req.index = 2;
        req.seq = seq;
        CHECK_EQ(nw_hub_run(hub, 2, on_job, on_finish, &req, sizeof(req)), 0);
    }
    CHECK_EQ(nw_hub_run(hub, 2, on_sentinel_job, NULL, NULL, 0), 0);
    for (int i = 0; i < 5000 && GET(sentinel) == 0; ++i)
        usleep(1000);
    CHECK_EQ(GET(sentinel), 1);
    nw_hub_release(hub);
    ut_run_for(0.05);
    CHECK_EQ(finished, 0);

    nw_loop_release();
    return 0;
}
