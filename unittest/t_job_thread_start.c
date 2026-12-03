/*
 * nw_job: on_thread_start, on_thread_stop and nw_job_pending.
 *
 * - on_thread_start is called once on every worker thread, inside
 *   nw_job_create and before the first job of that thread, with the
 *   private data of the worker; on_thread_stop on the same thread, inside
 *   nw_job_release, before on_release
 * - an on_thread_start that returns -1 fails nw_job_create: the workers
 *   that had started are stopped, and every on_init gets its on_release.
 *   the same when on_init fails for a later worker
 * - without on_init the two are given NULL
 * - nw_job_pending: the jobs that wait for a worker, not the one it has
 */
# include <pthread.h>
# include "common.h"

# define WORKERS 3

# define ADD(var) __atomic_fetch_add(&(var), 1, __ATOMIC_SEQ_CST)
# define GET(var) __atomic_load_n(&(var), __ATOMIC_SEQ_CST)
# define SET(var, value) __atomic_store_n(&(var), value, __ATOMIC_SEQ_CST)

struct worker {
    pthread_t thread;
    int started, stopped, released, jobs;
};

static pthread_t main_thread;
static struct worker workers[WORKERS];
static int inited, fail_at = -1, init_fail_at = -1;
/* written on the workers */
static int wrong, started, stopped, entered, finished, hold, plain;

static void *on_init(nw_job *job)
{
    CHECK(pthread_equal(pthread_self(), main_thread));
    if (inited == init_fail_at)
        return NULL;
    return &workers[inited++];
}

static int on_thread_start(void *privdata)
{
    struct worker *worker = privdata;
    if (pthread_equal(pthread_self(), main_thread) || worker->started || worker->jobs)
        ADD(wrong);
    worker->thread = pthread_self();
    worker->started = 1;
    ADD(started);
    return worker - workers == fail_at ? -1 : 0;
}

static void on_job(nw_job_entry *entry, void *privdata)
{
    struct worker *worker = privdata;
    /* the thread that was started with this data, and after it was */
    if (!worker->started || worker->stopped || !pthread_equal(pthread_self(), worker->thread))
        ADD(wrong);
    worker->jobs++;
    ADD(entered);
    while (GET(hold))
        usleep(200);
}

static void on_finish(nw_job_entry *entry)
{
    finished++;
}

static void on_thread_stop(void *privdata)
{
    struct worker *worker = privdata;
    if (!worker->started || worker->stopped || worker->released || !pthread_equal(pthread_self(), worker->thread))
        ADD(wrong);
    worker->stopped = 1;
    ADD(stopped);
}

static void on_release(void *privdata)
{
    struct worker *worker = privdata;
    CHECK(pthread_equal(pthread_self(), main_thread));
    /* its thread has ended, and has said so if it had started well */
    CHECK_EQ(worker->stopped, worker - workers == fail_at ? 0 : 1);
    worker->released++;
}

static int on_plain_start(void *privdata)
{
    if (privdata != NULL)
        ADD(wrong);
    ADD(plain);
    return 0;
}

static void on_plain_stop(void *privdata)
{
    if (privdata != NULL)
        ADD(wrong);
    ADD(plain);
}

static void on_plain_job(nw_job_entry *entry, void *privdata)
{
}

static void reset(void)
{
    memset(workers, 0, sizeof(workers));
    inited = 0;
    SET(started, 0);
    SET(stopped, 0);
    SET(entered, 0);
    finished = 0;
}

int main(void)
{
    main_thread = pthread_self();
    nw_job_type type;
    memset(&type, 0, sizeof(type));
    type.on_init = on_init;
    type.on_thread_start = on_thread_start;
    type.on_job = on_job;
    type.on_finish = on_finish;
    type.on_thread_stop = on_thread_stop;
    type.on_release = on_release;

    /* every worker has started when nw_job_create returns */
    nw_job *job = nw_job_create(WORKERS, &type, NULL);
    CHECK(job != NULL);
    CHECK_EQ(GET(started), WORKERS);
    CHECK_EQ(nw_job_pending(job), 0);
    for (int i = 0; i < 300; ++i)
        CHECK_EQ(nw_job_add(job, i, NULL), 0);
    for (int i = 0; i < 500 && finished < 300; ++i)
        ut_run_for(0.01);
    CHECK_EQ(finished, 300);
    CHECK_EQ(nw_job_pending(job), 0);
    CHECK_EQ(GET(stopped), 0);
    nw_job_release(job);
    CHECK_EQ(GET(stopped), WORKERS);
    for (int i = 0; i < WORKERS; ++i) {
        CHECK_EQ(workers[i].released, 1);
        CHECK(!pthread_equal(workers[i].thread, main_thread));
    }
    CHECK_EQ(workers[0].jobs + workers[1].jobs + workers[2].jobs, 300);

    /* one worker, kept busy: what waits behind its job is counted */
    reset();
    job = nw_job_create(1, &type, NULL);
    CHECK(job != NULL);
    SET(hold, 1);
    for (int i = 0; i < 5; ++i) {
        CHECK_EQ(nw_job_add(job, i, NULL), 0);
        if (i == 0) {
            for (int n = 0; n < 5000 && GET(entered) == 0; ++n)
                usleep(1000);
            CHECK_EQ(GET(entered), 1);
        }
        CHECK_EQ(nw_job_pending(job), i);
    }
    SET(hold, 0);
    for (int i = 0; i < 500 && finished < 5; ++i)
        ut_run_for(0.01);
    CHECK_EQ(finished, 5);
    CHECK_EQ(nw_job_pending(job), 0);
    nw_job_release(job);

    /* the second worker can't start: no pool, and nothing left behind */
    reset();
    fail_at = 1;
    CHECK(nw_job_create(WORKERS, &type, NULL) == NULL);
    CHECK_EQ(inited, WORKERS);
    CHECK_EQ(GET(started), WORKERS);
    CHECK_EQ(GET(stopped), WORKERS - 1);
    for (int i = 0; i < WORKERS; ++i)
        CHECK_EQ(workers[i].released, 1);
    fail_at = -1;

    /* the third worker gets no private data: the two that are running by
     * then are waited for, stopped and released */
    reset();
    init_fail_at = 2;
    CHECK(nw_job_create(WORKERS, &type, NULL) == NULL);
    CHECK_EQ(inited, 2);
    CHECK_EQ(GET(started), 2);
    CHECK_EQ(GET(stopped), 2);
    CHECK_EQ(workers[0].released, 1);
    CHECK_EQ(workers[1].released, 1);
    CHECK_EQ(workers[2].started + workers[2].released, 0);
    init_fail_at = -1;

    /* without on_init there is no private data to give */
    nw_job_type plain_type;
    memset(&plain_type, 0, sizeof(plain_type));
    plain_type.on_thread_start = on_plain_start;
    plain_type.on_job = on_plain_job;
    plain_type.on_thread_stop = on_plain_stop;
    job = nw_job_create(2, &plain_type, NULL);
    CHECK(job != NULL);
    CHECK_EQ(GET(plain), 2);
    nw_job_release(job);
    CHECK_EQ(GET(plain), 4);

    CHECK_EQ(GET(wrong), 0);
    nw_loop_release();
    return 0;
}
