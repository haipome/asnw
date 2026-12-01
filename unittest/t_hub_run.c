/*
 * nw_hub_run: the hub thread has every worker do a job, and is told once
 * when all of them are done.
 *
 * - on_job on every worker and on none twice, on_finish once, on the hub
 *   thread, after the last job, and on_cleanup right after it; privdata
 *   as it was given, not a copy
 * - many of them: each finished once, in the order they were asked
 * - without an on_finish or an on_cleanup, and one asked from an on_finish
 * - only the hub thread may ask: not a worker, not a thread of our own
 * - a worker that is stuck holds the answer back, queue_limit does not
 *   hold the job back
 * - nw_hub_release: for what is still on the way the jobs are done, no
 *   on_finish is called any more, and every on_cleanup is, once, before
 *   it returns; nothing new is taken from then on
 * - the queue of the hub thread does not keep its loop running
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
static int wrong;

static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    return max;
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

/* ---- the usual way: a place for every worker in one block ---- */

struct tally {
    int seq;
    /* each written by its own worker, and by no other */
    int value[THREADS];
    int jobs[THREADS];
};

static int finished, cleaned, last_seq;

static void on_job(nw_hub *h, void *privdata)
{
    struct tally *tally = privdata;
    int index = nw_hub_index(h);
    if (h != hub || index < 0 || index >= THREADS || nw_hub_svr(h) == NULL || pthread_equal(pthread_self(), main_thread)) {
        ADD(wrong);
        return;
    }
    tally->value[index] = tally->seq * 10 + index;
    tally->jobs[index]++;
}

static void on_finish(nw_hub *h, void *privdata)
{
    struct tally *tally = privdata;
    CHECK(h == hub);
    CHECK(pthread_equal(pthread_self(), main_thread));
    CHECK_EQ(nw_hub_index(h), -1);
    /* every worker has done it, once */
    for (int i = 0; i < THREADS; ++i) {
        CHECK_EQ(tally->jobs[i], 1);
        CHECK_EQ(tally->value[i], tally->seq * 10 + i);
    }
    /* in the order they were asked */
    CHECK_EQ(tally->seq, last_seq + 1);
    last_seq = tally->seq;
    finished++;
}

/* right after its on_finish, and before the next one */
static void on_cleanup(nw_hub *h, void *privdata)
{
    struct tally *tally = privdata;
    CHECK(h == hub);
    CHECK(pthread_equal(pthread_self(), main_thread));
    CHECK_EQ(tally->seq, last_seq);
    CHECK_EQ(cleaned, finished - 1);
    cleaned++;
    free(tally);
}

static struct tally *tally_new(int seq)
{
    struct tally *tally = calloc(1, sizeof(struct tally));
    CHECK(tally != NULL);
    tally->seq = seq;
    return tally;
}

/* ---- no on_finish, and no privdata ---- */

static int plain_jobs, plain_cleaned;

static void on_plain_job(nw_hub *h, void *privdata)
{
    if (privdata != NULL)
        ADD(wrong);
    ADD(plain_jobs);
}

static void on_plain_cleanup(nw_hub *h, void *privdata)
{
    CHECK_EQ(GET(plain_jobs), 2 * THREADS);
    plain_cleaned++;
}

/* ---- asked again from an on_finish ---- */

static int chain_jobs, chain_finished;

static void on_chain_job(nw_hub *h, void *privdata)
{
    ADD(chain_jobs);
}

static void on_chain_finish(nw_hub *h, void *privdata)
{
    int *left = privdata;
    chain_finished++;
    if (--*left > 0)
        CHECK_EQ(nw_hub_run(h, on_chain_job, on_chain_finish, NULL, left), 0);
}

/* ---- only the hub thread may ask ---- */

static int never;

static void on_never(nw_hub *h, void *privdata)
{
    ADD(never);
}

/* on a worker */
static void on_ask_from_worker(nw_hub *h, void *privdata)
{
    if (nw_hub_run(h, on_never, on_never, on_never, NULL) != -1)
        ADD(wrong);
}

static void *stranger(void *arg)
{
    if (nw_hub_run(hub, on_never, on_never, on_never, NULL) != -1)
        ADD(wrong);
    return NULL;
}

/* ---- a worker that is stuck ---- */

static int stuck, let_go, slow_jobs, slow_finished;

static void on_slow_job(nw_hub *h, void *privdata)
{
    if (nw_hub_index(h) == 1) {
        ADD(stuck);
        while (GET(let_go) == 0)
            usleep(1000);
    }
    ADD(slow_jobs);
}

static void on_slow_finish(nw_hub *h, void *privdata)
{
    slow_finished++;
}

/* ---- release ---- */

static int late_jobs, late_finished, late_cleaned, refused_in_release;

/* takes its time on one worker, so that the hub is released meanwhile */
static void on_late_job(nw_hub *h, void *privdata)
{
    if (nw_hub_index(h) == 2)
        usleep(100 * 1000);
    ADD(late_jobs);
}

/* nobody is told once the hub is released */
static void on_late_finish(nw_hub *h, void *privdata)
{
    late_finished++;
}

/* but what was given is still to be freed */
static void on_late_cleanup(nw_hub *h, void *privdata)
{
    CHECK(pthread_equal(pthread_self(), main_thread));
    /* every job was done before: the workers have ended by now */
    CHECK_EQ(GET(late_jobs), 3 * THREADS);
    late_cleaned++;
    /* the hub is on its way out: it takes nothing new, and the workers
     * are gone */
    if (nw_hub_run(h, on_never, on_never, on_never, NULL) == -1)
        refused_in_release++;
    CHECK_EQ(nw_hub_send(h, ((uint64_t)1 << 48) + 1, "x", 1), -1);
    free(privdata);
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

    /* one: the block that was given is the block that comes back */
    struct tally *first = tally_new(1);
    CHECK_EQ(nw_hub_run(hub, on_job, on_finish, on_cleanup, first), 0);
    CHECK_EQ(finished, 0);          /* never before the loop runs */
    WAIT(finished == 1);
    CHECK_EQ(cleaned, 1);

    /* many, each with a block of its own */
    for (int seq = 2; seq <= ROUNDS; ++seq)
        CHECK_EQ(nw_hub_run(hub, on_job, on_finish, on_cleanup, tally_new(seq)), 0);
    WAIT(finished == ROUNDS);
    CHECK_EQ(last_seq, ROUNDS);
    CHECK_EQ(cleaned, ROUNDS);

    /* nothing to hear back, and nothing to pass on */
    CHECK_EQ(nw_hub_run(hub, on_plain_job, NULL, NULL, NULL), 0);
    /* an on_cleanup without an on_finish */
    CHECK_EQ(nw_hub_run(hub, on_plain_job, NULL, on_plain_cleanup, NULL), 0);
    WAIT(plain_cleaned == 1);
    CHECK_EQ(GET(plain_jobs), 2 * THREADS);

    /* an on_finish that asks again */
    int left = 5;
    CHECK_EQ(nw_hub_run(hub, on_chain_job, on_chain_finish, NULL, &left), 0);
    WAIT(chain_finished == 5);
    CHECK_EQ(GET(chain_jobs), 5 * THREADS);

    /* a worker can't ask, and a thread of our own can't */
    CHECK_EQ(nw_hub_run(hub, on_ask_from_worker, NULL, NULL, NULL), 0);
    pthread_t thread;
    CHECK_EQ(pthread_create(&thread, NULL, stranger, NULL), 0);
    pthread_join(thread, NULL);
    ut_run_for(0.1);
    CHECK_EQ(GET(never), 0);
    CHECK_EQ(GET(wrong), 0);
    nw_hub_release(hub);

    /* a worker that is stuck: the others are done, and the answer waits
     * for the one that is not. a queue_limit of one byte holds nothing
     * back, as a job is no data */
    hub = create(1);
    CHECK(hub != NULL);
    CHECK_EQ(nw_hub_run(hub, on_slow_job, on_slow_finish, NULL, NULL), 0);
    for (int i = 0; i < 5000 && (GET(stuck) == 0 || GET(slow_jobs) < THREADS - 1); ++i)
        usleep(1000);
    CHECK_EQ(GET(slow_jobs), THREADS - 1);
    /* more of them wait behind it, however many */
    for (int i = 0; i < 50; ++i)
        CHECK_EQ(nw_hub_run(hub, on_slow_job, on_slow_finish, NULL, NULL), 0);
    ut_run_for(0.1);
    CHECK_EQ(slow_finished, 0);
    ADD(let_go);
    WAIT(slow_finished == 51);
    CHECK_EQ(GET(slow_jobs), 51 * THREADS);

    /* released with three on the way: on one worker the first job takes
     * its time, so the others are not even begun there. the jobs are all
     * done before nw_hub_release returns, nobody is told, and each block
     * is given back to be freed, on this thread */
    for (int i = 0; i < 3; ++i)
        CHECK_EQ(nw_hub_run(hub, on_late_job, on_late_finish, on_late_cleanup, malloc(16)), 0);
    nw_hub_release(hub);
    CHECK_EQ(GET(late_jobs), 3 * THREADS);
    CHECK_EQ(late_finished, 0);
    CHECK_EQ(late_cleaned, 3);
    CHECK_EQ(refused_in_release, 3);
    CHECK_EQ(GET(never), 0);
    CHECK_EQ(GET(wrong), 0);

    nw_loop_release();
    return 0;
}
