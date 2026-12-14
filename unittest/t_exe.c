/*
 * nw_exe: a thread with a loop of its own that takes tasks from any thread.
 *
 * - create: on_task is a must, a failing on_thread_start fails it
 * - the three callbacks run on one thread, which is not ours, with the
 *   loop of that thread: a timer set in on_thread_start fires there
 * - every task is done once and arrives as it was added, whatever its
 *   size, at an aligned address; those of one thread in the order it
 *   added them, with several threads adding at once. a thread that sleeps
 *   between tasks is woken for each (a wake-up that is lost hangs the
 *   test), with spin_timeout and without
 * - an exe may add to itself, and two may add to each other
 * - spin_timeout: tasks that keep coming don't keep the timers of the
 *   thread waiting
 * - queue_size: what fits and what does not, room again once tasks are
 *   done, and nw_exe_pending all along, tasks and bytes: queue_size minus
 *   the bytes is the room left. read from another thread while tasks go
 *   round, the tasks are never below what waits
 * - nw_exe_stop: what was taken before is done before it returns, also
 *   with other threads adding all the while; nw_exe_add returns -1 from
 *   then on; a second stop does nothing. nw_exe_release without a stop
 *   does the same. neither does anything from a callback of the exe
 *
 * Says most under ThreadSanitizer (make check-tsan).
 */
# include <pthread.h>
# include <sched.h>
# include <stdint.h>
# include "common.h"
# include "nw_exe.h"

/* the two numbers of nw_exe_pending, one at a time */
static uint32_t pending_tasks(nw_exe *exe)
{
    uint32_t tasks;
    nw_exe_pending(exe, &tasks, NULL);
    return tasks;
}

static size_t pending_size(nw_exe *exe)
{
    size_t size;
    nw_exe_pending(exe, NULL, &size);
    return size;
}

# define ADD(var) __atomic_fetch_add(&(var), 1, __ATOMIC_SEQ_CST)
# define GET(var) __atomic_load_n(&(var), __ATOMIC_SEQ_CST)
# define SET(var, value) __atomic_store_n(&(var), value, __ATOMIC_SEQ_CST)

# define PRODUCERS 3
# define TASKS     3000

/* wait until cond holds, 20 seconds at most */
# define WAIT(cond) do { \
    for (int _i = 0; _i < 20000 && !(cond); ++_i) \
        usleep(1000); \
    CHECK(cond); \
} while (0)

static pthread_t main_thread;
/* written on the threads of the exes */
static int wrong;

/* ---- the usual one: counts, and checks the order of every producer ---- */

struct counter {
    pthread_t thread;
    int started, stopped, entered, done, ticks;
    /* the last task of each producer */
    uint32_t last[PRODUCERS];
    nw_timer timer;
    /* on_task waits while this is set */
    int hold;
};

/* a task: who added it, the how manyth of his it is, and some bytes that
 * follow from the two */
struct task {
    uint32_t who;
    uint32_t seq;
    unsigned char more[];
};

# define MAX_MORE 256

static int add_task(nw_exe *exe, uint32_t who, uint32_t seq, size_t more)
{
    union {
        struct task task;
        unsigned char room[sizeof(struct task) + MAX_MORE];
    } block;
    block.task.who = who;
    block.task.seq = seq;
    for (size_t i = 0; i < more; ++i)
        block.task.more[i] = (unsigned char)(seq + who + i);
    return nw_exe_add(exe, &block, sizeof(struct task) + more);
}

static void on_tick(nw_timer *timer, void *privdata)
{
    struct counter *c = privdata;
    if (!pthread_equal(pthread_self(), c->thread))
        ADD(wrong);
    ADD(c->ticks);
}

static int on_thread_start(nw_exe *exe)
{
    struct counter *c = exe->privdata;
    c->thread = pthread_self();
    if (pthread_equal(pthread_self(), main_thread))
        ADD(wrong);
    /* the loop of this thread is there */
    nw_timer_set(&c->timer, 0.005, true, on_tick, c);
    nw_timer_start(&c->timer);
    ADD(c->started);
    return 0;
}

static void on_thread_stop(nw_exe *exe)
{
    struct counter *c = exe->privdata;
    if (!pthread_equal(pthread_self(), c->thread))
        ADD(wrong);
    nw_timer_stop(&c->timer);
    /* stopped: nothing more is taken, from this thread either */
    if (nw_exe_add(exe, NULL, 0) != -1)
        ADD(wrong);
    ADD(c->stopped);
}

static void on_task(nw_exe *exe, void *data, size_t size)
{
    struct counter *c = exe->privdata;
    struct task *task = data;
    if ((uintptr_t)data % 8 != 0 || size < sizeof(struct task) || size > sizeof(struct task) + MAX_MORE) {
        ADD(wrong);
        return;
    }
    if (!pthread_equal(pthread_self(), c->thread) || task->who >= PRODUCERS || task->seq != c->last[task->who] + 1)
        ADD(wrong);
    for (size_t i = 0; i < size - sizeof(struct task); ++i) {
        if (task->more[i] != (unsigned char)(task->seq + task->who + i))
            ADD(wrong);
    }
    c->last[task->who] = task->seq;
    /* ours to write to */
    memset(data, 0xee, size);
    ADD(c->entered);
    while (GET(c->hold))
        usleep(200);
    /* not from here: it would wait for itself */
    if (c->last[0] + c->last[1] + c->last[2] == 1) {
        nw_exe_stop(exe);
        nw_exe_release(exe);
    }
    ADD(c->done);
}

static nw_exe *counter_new(struct counter *c, double spin_timeout, uint32_t queue_size)
{
    memset(c, 0, sizeof(struct counter));
    nw_exe_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.spin_timeout = spin_timeout;
    cfg.queue_size = queue_size;
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_thread_start = on_thread_start;
    type.on_task = on_task;
    type.on_thread_stop = on_thread_stop;
    nw_exe *exe = nw_exe_create(&cfg, &type, c);
    CHECK(exe != NULL);
    CHECK_EQ(GET(c->started), 1);
    CHECK_EQ(pending_tasks(exe), 0);
    return exe;
}

struct producer {
    nw_exe *exe;
    uint32_t who;
    int count;
    /* how many were taken */
    uint32_t added;
    /* go on until told, whatever nw_exe_add says */
    int *stop;
    /* and without a pause */
    bool flood;
    pthread_t thread;
};

static void *produce(void *arg)
{
    struct producer *p = arg;
    for (int seq = 1; p->stop ? !GET(*p->stop) : seq <= p->count; ++seq) {
        if (add_task(p->exe, p->who, p->added + 1, (p->added + 1) % 97) == 0) {
            p->added++;
        } else if (p->stop == NULL) {
            /* the queue is big enough, but not while the thread is kept
             * off its cpu: wait for room */
            usleep(100);
            seq--;
        } else if (p->flood) {
            sched_yield();
        } else {
            usleep(100);
        }
        if (p->stop == NULL && seq % 512 == 0)
            usleep(300);        /* let it fall asleep now and then */
        if (p->stop && !p->flood && seq % 64 == 0)
            sched_yield();      /* and the others have their turn (valgrind runs one thread at a time) */
    }
    return NULL;
}

static void test_tasks(double spin_timeout)
{
    struct counter c;
    nw_exe *exe = counter_new(&c, spin_timeout, 0);

    /* one at a time, each after the thread has gone to sleep, of every
     * size from none to some */
    for (int seq = 1; seq <= 20; ++seq) {
        CHECK_EQ(add_task(exe, 0, seq, seq * 13 - 13), 0);
        WAIT(GET(c.done) == seq);
        CHECK_EQ(pending_tasks(exe), 0);
        usleep(2000);
    }
    CHECK_EQ(GET(c.stopped), 0);    /* the stop in on_task was not one */

    /* several threads at once */
    struct producer producers[PRODUCERS];
    memset(producers, 0, sizeof(producers));
    for (int i = 0; i < PRODUCERS; ++i) {
        producers[i].exe = exe;
        producers[i].who = i;
        producers[i].count = TASKS;
        producers[i].added = i == 0 ? 20 : 0;
        CHECK_EQ(pthread_create(&producers[i].thread, NULL, produce, &producers[i]), 0);
    }
    for (int i = 0; i < PRODUCERS; ++i)
        pthread_join(producers[i].thread, NULL);
    WAIT(GET(c.done) == 20 + PRODUCERS * TASKS);
    CHECK_EQ(pending_tasks(exe), 0);
    for (int i = 0; i < PRODUCERS; ++i)
        CHECK_EQ(c.last[i], producers[i].added);
    /* the timer of the thread went on all the while */
    WAIT(GET(c.ticks) >= 3);

    nw_exe_release(exe);
    CHECK_EQ(GET(c.stopped), 1);
    CHECK_EQ(GET(c.done), 20 + PRODUCERS * TASKS);
}

/* ---- two that add to each other, and one that adds to itself ---- */

static nw_exe *ping, *pong;
static int rounds, self_left, self_done;

static void on_ping(nw_exe *exe, void *data, size_t size)
{
    /* each has a thread of its own */
    static __thread nw_exe *mine;
    if (mine == NULL)
        mine = exe;
    if (mine != exe || size != sizeof(uint32_t))
        ADD(wrong);
    uint32_t left = *(uint32_t *)data;
    if (left == 0) {
        ADD(rounds);
        return;
    }
    left--;
    if (nw_exe_add(exe == ping ? pong : ping, &left, sizeof(left)) != 0)
        ADD(wrong);
}

/* a task of no bytes */
static void on_self(nw_exe *exe, void *data, size_t size)
{
    if (size != 0)
        ADD(wrong);
    self_done++;
    if (--self_left > 0 && nw_exe_add(exe, NULL, 0) != 0)
        ADD(wrong);
    if (self_left == 0)
        ADD(rounds);
}

static int on_self_start(nw_exe *exe)
{
    /* the first one, before the thread has taken anything */
    self_left = 2000;
    return nw_exe_add(exe, NULL, 0);
}

static void test_each_other(double spin_timeout)
{
    nw_exe_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.spin_timeout = spin_timeout;
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_task = on_ping;
    SET(rounds, 0);
    ping = nw_exe_create(&cfg, &type, NULL);
    pong = nw_exe_create(&cfg, &type, NULL);
    CHECK(ping != NULL && pong != NULL);
    /* back and forth: every step finds the other one idle */
    uint32_t left = 4000;
    CHECK_EQ(nw_exe_add(ping, &left, sizeof(left)), 0);
    WAIT(GET(rounds) == 1);
    /* each may still be on its way out of an nw_exe_add to the other:
     * stop both, then release both */
    nw_exe_stop(ping);
    nw_exe_stop(pong);
    nw_exe_release(ping);
    nw_exe_release(pong);

    type.on_task = on_self;
    type.on_thread_start = on_self_start;
    self_done = 0;
    nw_exe *self = nw_exe_create(&cfg, &type, NULL);
    CHECK(self != NULL);
    WAIT(GET(rounds) == 2);
    nw_exe_release(self);
    CHECK_EQ(self_done, 2000);
}

/* ---- create ---- */

static int fail_stopped;

static int on_fail_start(nw_exe *exe)
{
    if (nw_exe_add(exe, NULL, 0) != 0)
        ADD(wrong);
    return -1;
}

static void on_fail_stop(nw_exe *exe)
{
    ADD(fail_stopped);
}

static void on_never(nw_exe *exe, void *data, size_t size)
{
    ADD(wrong);
}

static void test_create(void)
{
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    CHECK(nw_exe_create(NULL, &type, NULL) == NULL);
    CHECK(nw_exe_create(NULL, NULL, NULL) == NULL);
    type.on_task = on_never;
    type.on_thread_start = on_fail_start;
    type.on_thread_stop = on_fail_stop;
    CHECK(nw_exe_create(NULL, &type, NULL) == NULL);
    CHECK_EQ(GET(fail_stopped), 0);

    /* without a cfg and without the optional callbacks, and released at once */
    type.on_thread_start = NULL;
    type.on_thread_stop = NULL;
    nw_exe *exe = nw_exe_create(NULL, &type, &type);
    CHECK(exe != NULL);
    CHECK(exe->privdata == &type);
    nw_exe_release(exe);
}

/* ---- queue_size, and nw_exe_pending ---- */

static void test_queue_size(void)
{
    struct counter c;
    /* a task without more is 8 bytes, and 8 in front of it: room for 16 */
    nw_exe *exe = counter_new(&c, 0, 256);
    SET(c.hold, 1);
    /* the first is taken and held in on_task: it does not wait any more */
    CHECK_EQ(add_task(exe, 0, 1, 0), 0);
    WAIT(GET(c.entered) == 1);
    CHECK_EQ(pending_tasks(exe), 0);
    CHECK_EQ(pending_size(exe), 0);
    uint32_t added = 1;
    for (int i = 0; i < 40; ++i) {
        if (add_task(exe, 0, added + 1, 0) == 0)
            added++;
        CHECK_EQ(pending_tasks(exe), added - 1);
        CHECK_EQ(pending_size(exe), 16 * (added - 1));
    }
    CHECK_EQ(added, 1 + 16);
    /* no room for the smallest thing */
    CHECK_EQ(nw_exe_add(exe, NULL, 0), -1);
    uint32_t tasks = 0;
    size_t size = 0;
    nw_exe_pending(exe, &tasks, &size);
    CHECK_EQ(tasks, 16);
    CHECK_EQ(size, 256);
    SET(c.hold, 0);
    WAIT(GET(c.done) == (int)added);
    CHECK_EQ(pending_tasks(exe), 0);
    CHECK_EQ(pending_size(exe), 0);

    /* room again: one that fills the queue alone, and none beside it */
    CHECK_EQ(add_task(exe, 0, added + 1, 256 - 8 - sizeof(struct task) + 1), -1);
    SET(c.hold, 1);
    CHECK_EQ(add_task(exe, 0, ++added, 256 - 8 - sizeof(struct task)), 0);
    WAIT(GET(c.entered) == (int)added);
    /* one byte too many never fits, whatever the room */
    CHECK_EQ(add_task(exe, 0, added + 1, 256 - 8 - sizeof(struct task) + 1), -1);
    CHECK_EQ(nw_exe_add(exe, &c, 1 << 20), -1);
    for (int i = 0; i < 16; ++i)
        CHECK_EQ(add_task(exe, 0, ++added, 0), 0);
    CHECK_EQ(add_task(exe, 0, added + 1, 0), -1);
    CHECK_EQ(pending_tasks(exe), 16);
    SET(c.hold, 0);
    WAIT(GET(c.done) == (int)added);

    /* the room left is queue_size minus the bytes: a task of 9 bytes takes
     * 24; after ten of them 16 are left, too little for one more of those
     * and enough for one of 8 */
    SET(c.hold, 1);
    CHECK_EQ(add_task(exe, 0, ++added, 0), 0);
    WAIT(GET(c.entered) == (int)added);
    for (int i = 0; i < 10; ++i)
        CHECK_EQ(add_task(exe, 0, ++added, 1), 0);
    CHECK_EQ(pending_size(exe), 10 * 24);
    CHECK_EQ(add_task(exe, 0, added + 1, 1), -1);
    CHECK_EQ(add_task(exe, 0, ++added, 0), 0);
    CHECK_EQ(pending_size(exe), 256);
    CHECK_EQ(pending_tasks(exe), 11);
    SET(c.hold, 0);
    WAIT(GET(c.done) == (int)added);
    CHECK_EQ(pending_size(exe), 0);
    nw_exe_release(exe);
    CHECK_EQ(c.last[0], added);
}

/* ---- nw_exe_pending, read while the thread takes one lot after the other ---- */

# define ROUND 64

static int round_stop;

/* every task that is done adds one: ROUND of them wait, or one less */
static void on_round(nw_exe *exe, void *data, size_t size)
{
    if (!GET(round_stop) && nw_exe_add(exe, NULL, 0) != 0)
        ADD(wrong);
}

static int on_round_start(nw_exe *exe)
{
    for (int i = 0; i < ROUND; ++i) {
        if (nw_exe_add(exe, NULL, 0) != 0)
            return -1;
    }
    return 0;
}

static void test_pending_while_taken(void)
{
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_thread_start = on_round_start;
    type.on_task = on_round;
    SET(round_stop, 0);
    nw_exe *exe = nw_exe_create(NULL, &type, NULL);
    CHECK(exe != NULL);
    /* a lot that is on its way from the queue to the thread is counted
     * on one side or on both, never on neither */
    uint32_t lowest = ROUND, highest = 0;
    for (int i = 0; i < 2000000; ++i) {
        uint32_t pending = pending_tasks(exe);
        if (pending < lowest)
            lowest = pending;
        if (pending > highest)
            highest = pending;
    }
    fprintf(stderr, "pending with %d going round: %u to %u\n", ROUND, lowest, highest);
    CHECK(lowest >= ROUND - 1);
    SET(round_stop, 1);
    nw_exe_release(exe);
}

/* ---- tasks that keep coming, a thread that spins, and its timer ---- */

static void test_timer_not_starved(void)
{
    struct counter c;
    /* a thread that would look at its queue for 2 ms before it sleeps,
     * and never finds it empty for that long */
    nw_exe *exe = counter_new(&c, 0.002, 64 * 1024);
    int stop = 0;
    struct producer producers[2];
    memset(producers, 0, sizeof(producers));
    for (int i = 0; i < 2; ++i) {
        producers[i].exe = exe;
        producers[i].who = i;
        producers[i].stop = &stop;
        producers[i].flood = true;
        CHECK_EQ(pthread_create(&producers[i].thread, NULL, produce, &producers[i]), 0);
    }
    usleep(100 * 1000);
    int before = GET(c.ticks);
    usleep(400 * 1000);
    int ticks = GET(c.ticks) - before;
    SET(stop, 1);
    for (int i = 0; i < 2; ++i)
        pthread_join(producers[i].thread, NULL);
    fprintf(stderr, "ticks of a 5 ms timer in 400 ms under load: %d, tasks done: %d\n", ticks, GET(c.done));
    /* 80 if nothing is in its way */
    CHECK(ticks >= 10);
    nw_exe_release(exe);
    CHECK_EQ(GET(c.done), producers[0].added + producers[1].added);
}

/* ---- stop ---- */

static void test_stop(double spin_timeout, bool release_only)
{
    struct counter c;
    nw_exe *exe = counter_new(&c, spin_timeout, 0);
    int stop = 0;
    struct producer producers[PRODUCERS];
    memset(producers, 0, sizeof(producers));
    for (int i = 0; i < PRODUCERS; ++i) {
        producers[i].exe = exe;
        producers[i].who = i;
        producers[i].stop = &stop;
        CHECK_EQ(pthread_create(&producers[i].thread, NULL, produce, &producers[i]), 0);
    }
    usleep(3000);
    if (release_only) {
        /* nobody may add while it is released: they stop first */
        SET(stop, 1);
        for (int i = 0; i < PRODUCERS; ++i)
            pthread_join(producers[i].thread, NULL);
        uint32_t added = 0;
        for (int i = 0; i < PRODUCERS; ++i)
            added += producers[i].added;
        nw_exe_release(exe);
        CHECK_EQ(GET(c.done), added);
        CHECK_EQ(GET(c.stopped), 1);
        return;
    }

    /* stopped in the middle of it: the others go on adding and are told no */
    nw_exe_stop(exe);
    int done = GET(c.done);
    CHECK_EQ(GET(c.stopped), 1);
    CHECK_EQ(add_task(exe, 0, 1, 0), -1);
    CHECK_EQ(pending_tasks(exe), 0);
    usleep(3000);
    SET(stop, 1);
    for (int i = 0; i < PRODUCERS; ++i)
        pthread_join(producers[i].thread, NULL);
    /* every task that was taken was done, before nw_exe_stop returned,
     * and none after it */
    uint32_t added = 0;
    for (int i = 0; i < PRODUCERS; ++i) {
        added += producers[i].added;
        CHECK_EQ(c.last[i], producers[i].added);
    }
    CHECK_EQ(done, added);
    CHECK_EQ(GET(c.done), added);
    nw_exe_stop(exe);
    CHECK_EQ(GET(c.stopped), 1);
    nw_exe_release(exe);
    CHECK_EQ(GET(c.stopped), 1);
}

int main(void)
{
    main_thread = pthread_self();
    test_create();
    test_tasks(0);
    test_tasks(0.00005);
    test_each_other(0);
    test_each_other(0.00005);
    test_queue_size();
    test_pending_while_taken();
    test_timer_not_starved();
    for (int i = 0; i < 20; ++i) {
        test_stop(i % 2 ? 0.00005 : 0, false);
        test_stop(i % 2 ? 0.00005 : 0, true);
    }
    CHECK_EQ(GET(wrong), 0);
    return 0;
}
