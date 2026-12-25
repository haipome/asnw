/*
 * A thread with a loop of its own that takes tasks from any thread.
 */

# include <stdlib.h>
# include <string.h>
# include <signal.h>
# include <sched.h>
# include <time.h>

# include "nw_exe.h"

/*
 * how a task gets across.
 *
 * the queue is two blocks of memory. tasks are written one behind the
 * other into the block that is active; the thread of the exe takes them
 * by making the other block the active one, and then has the first all
 * to itself: every task that was added, in one piece, to be read from
 * where it lies. when it is through, that block is the spare one.
 *
 * a thread that adds claims its bytes in the active block with a compare
 * and swap, writes them, and is counted as a writer of the block while it
 * does. the thread of the exe, after it has switched, waits until the
 * block it took has no writer left. the two look at each other like
 * this:
 *
 *   to add:   writers++, then is the block still the active one?
 *   to take:  switch the active block, then is writers 0?
 *
 * one of the two sees the other, whatever the timing, so a task is never
 * written into a block that is being read. no lock, nothing allocated,
 * and nobody waits longer than another thread takes to copy its bytes.
 *
 * the thread is woken with an ev_async, which writes to the eventfd of the
 * loop only when that loop is about to sleep or asleep: a thread at work
 * is told for free. looking at the queue for a while before sleeping
 * (spin_timeout) is done in an ev_prepare, which libev calls right before
 * it would wait; what is added meanwhile makes libev not wait at all. so
 * whether a wake-up is needed is libev's to know, and there is no state
 * of our own to get wrong.
 */

/* in front of the bytes of every task. 8 bytes, so that they are aligned */
struct record {
    uint32_t size;
    uint32_t unused;
};

# define RECORD_HEAD   sizeof(struct record)
# define ROUND_UP(n)   (((n) + 7) & ~(size_t)7)
/* one more task, in the high half of nw_exe_buf.used */
# define ONE_TASK      ((uint64_t)1 << 32)

enum {
    EXE_STARTING,
    EXE_RUNNING,
    EXE_FAILED,
    EXE_STOPPED,
};

/* the exe whose thread this is */
static __thread nw_exe *current;

/* looks at the queue this often between two looks at the clock */
# define SPIN_CHECKS 16

# if defined(__x86_64__) || defined(__i386__)
# define cpu_relax() __builtin_ia32_pause()
# elif defined(__aarch64__)
# define cpu_relax() __asm__ __volatile__("yield")
# else
# define cpu_relax() ((void)0)
# endif

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* tell the thread that waits in nw_exe_create or nw_exe_stop */
static void report(nw_exe *exe, int state)
{
    pthread_mutex_lock(&exe->lock);
    exe->state = state;
    pthread_cond_broadcast(&exe->cond);
    pthread_mutex_unlock(&exe->lock);
}

/* on the thread of the exe: take the block that tasks were added to, with
 * all of them complete, and have the other one take its place. with last
 * nothing takes its place: what was added before is in the block, and
 * nothing gets in after it. NULL if there is nothing to take */
static struct nw_exe_buf *take(nw_exe *exe, bool last)
{
    /* only this thread changes it */
    struct nw_exe_buf *buf = exe->active;
    if (!last && __atomic_load_n(&buf->used, __ATOMIC_RELAXED) == 0)
        return NULL;
    struct nw_exe_buf *next = buf == &exe->bufs[0] ? &exe->bufs[1] : &exe->bufs[0];
    __atomic_store_n(&exe->active, last ? NULL : next, __ATOMIC_SEQ_CST);

    /* those who were writing when it was switched: a moment each, unless
     * one of them is not on a cpu right now */
    for (int i = 0; __atomic_load_n(&buf->writers, __ATOMIC_SEQ_CST) != 0; ++i) {
        if (i < 64) {
            cpu_relax();
        } else {
            sched_yield();
        }
    }
    return buf;
}

static void run(nw_exe *exe, struct nw_exe_buf *buf)
{
    if (buf == NULL)
        return;
    uint64_t used = __atomic_load_n(&buf->used, __ATOMIC_ACQUIRE);
    /* for nw_exe_pending, which relies on the order of these: they wait
     * here now, and then no more in the block */
    __atomic_store_n(&exe->taken, exe->taken + (used >> 32), __ATOMIC_RELEASE);
    __atomic_store_n(&buf->used, 0, __ATOMIC_RELEASE);

    char *at = buf->data;
    char *end = at + (uint32_t)used;
    while (at < end) {
        struct record *record = (struct record *)at;
        at += RECORD_HEAD + ROUND_UP(record->size);
        __atomic_store_n(&exe->done, exe->done + 1, __ATOMIC_RELEASE);
        exe->type.on_task(exe, record + 1, record->size);
    }
}

static void on_wakeup(struct ev_loop *loop, ev_async *watcher, int events)
{
    nw_exe *exe = watcher->data;
    if (__atomic_load_n(&exe->exiting, __ATOMIC_ACQUIRE)) {
        nw_loop_break();
        return;
    }
    if (exe->stopped)
        return;
    if (!__atomic_load_n(&exe->stopping, __ATOMIC_ACQUIRE)) {
        run(exe, take(exe, false));
        return;
    }

    /* the last ones. the thread goes on after them, with nothing to do:
     * one that had its task taken a moment ago may only now get to wake
     * us, and has to find the loop in place. it ends in nw_exe_release */
    run(exe, take(exe, true));
    exe->stopped = true;
    if (exe->spin_timeout > 0)
        ev_prepare_stop(loop, &exe->prepare);
    if (exe->type.on_thread_stop)
        exe->type.on_thread_stop(exe);
    report(exe, EXE_STOPPED);
}

/* the loop is about to wait: look at the queue for a while first */
static void on_prepare(struct ev_loop *loop, ev_prepare *watcher, int events)
{
    nw_exe *exe = watcher->data;
    double start = now();
    double idle_since = start;
    while (!__atomic_load_n(&exe->stopping, __ATOMIC_RELAXED)) {
        struct nw_exe_buf *buf = NULL;
        for (int i = 0; i < SPIN_CHECKS && buf == NULL; ++i) {
            buf = take(exe, false);
            if (buf == NULL)
                cpu_relax();
        }
        run(exe, buf);
        double at = now();
        if (buf) {
            /* tasks that keep coming must not keep the timers and the
             * connections of this thread waiting for ever: back to the
             * loop now and then. it does not sleep, as what was added has
             * told it so, and comes back here */
            if (at - start >= exe->spin_timeout)
                return;
            idle_since = at;
        } else if (at - idle_since >= exe->spin_timeout) {
            return;
        }
    }
}

static void *thread_main(void *arg)
{
    nw_exe *exe = arg;
    current = exe;
    nw_loop_init();
    if (!nw_loop_can_wake()) {
        nw_loop_release();
        report(exe, EXE_FAILED);
        return NULL;
    }
    exe->loop = nw_default_loop;
    ev_async_init(&exe->wakeup, on_wakeup);
    exe->wakeup.data = exe;
    ev_async_start(exe->loop, &exe->wakeup);
    if (exe->spin_timeout > 0) {
        ev_prepare_init(&exe->prepare, on_prepare);
        exe->prepare.data = exe;
        ev_prepare_start(exe->loop, &exe->prepare);
    }

    if (exe->type.on_thread_start && exe->type.on_thread_start(exe) < 0) {
        if (exe->spin_timeout > 0)
            ev_prepare_stop(exe->loop, &exe->prepare);
        ev_async_stop(exe->loop, &exe->wakeup);
        nw_loop_release();
        report(exe, EXE_FAILED);
        return NULL;
    }
    report(exe, EXE_RUNNING);

    /* a callback that calls nw_loop_break by mistake does not end the thread */
    while (!__atomic_load_n(&exe->exiting, __ATOMIC_ACQUIRE))
        nw_loop_run();

    ev_async_stop(exe->loop, &exe->wakeup);
    nw_loop_release();
    return NULL;
}

static void exe_free(nw_exe *exe)
{
    pthread_mutex_destroy(&exe->lock);
    pthread_cond_destroy(&exe->cond);
    free(exe->bufs[0].data);
    free(exe->bufs[1].data);
    free(exe);
}

nw_exe *nw_exe_create(nw_exe_cfg *cfg, nw_exe_type *type, void *privdata)
{
    if (type == NULL || type->on_task == NULL)
        return NULL;

    nw_exe *exe = calloc(1, sizeof(nw_exe));
    if (exe == NULL)
        return NULL;
    exe->type = *type;
    exe->privdata = privdata;
    if (cfg) {
        exe->queue_size = cfg->queue_size;
        exe->spin_timeout = cfg->spin_timeout;
    }
    if (exe->queue_size == 0)
        exe->queue_size = NW_EXE_DEFAULT_QUEUE_SIZE;
    exe->state = EXE_STARTING;
    pthread_mutex_init(&exe->lock, NULL);
    pthread_cond_init(&exe->cond, NULL);
    exe->bufs[0].data = malloc(exe->queue_size);
    exe->bufs[1].data = malloc(exe->queue_size);
    if (exe->bufs[0].data == NULL || exe->bufs[1].data == NULL) {
        exe_free(exe);
        return NULL;
    }
    exe->active = &exe->bufs[0];

    /* signals are for the threads of the application */
    sigset_t old;
    nw_loop_block_signals(&old);
    int ret = pthread_create(&exe->thread, NULL, thread_main, exe);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (ret != 0) {
        exe_free(exe);
        return NULL;
    }

    pthread_mutex_lock(&exe->lock);
    while (exe->state == EXE_STARTING)
        pthread_cond_wait(&exe->cond, &exe->lock);
    int state = exe->state;
    pthread_mutex_unlock(&exe->lock);
    if (state != EXE_RUNNING) {
        pthread_join(exe->thread, NULL);
        exe_free(exe);
        return NULL;
    }
    return exe;
}

int nw_exe_add(nw_exe *exe, const void *data, size_t size)
{
    if (size > exe->queue_size)
        return -1;
    size_t need = RECORD_HEAD + ROUND_UP(size);

    struct nw_exe_buf *buf;
    for (;;) {
        buf = __atomic_load_n(&exe->active, __ATOMIC_SEQ_CST);
        if (buf == NULL)
            return -1;
        __atomic_fetch_add(&buf->writers, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&exe->active, __ATOMIC_SEQ_CST) == buf)
            break;
        /* it was switched in between: this one is being read */
        __atomic_fetch_sub(&buf->writers, 1, __ATOMIC_SEQ_CST);
    }

    uint64_t used = __atomic_load_n(&buf->used, __ATOMIC_RELAXED);
    do {
        if ((uint32_t)used + need > exe->queue_size) {
            __atomic_fetch_sub(&buf->writers, 1, __ATOMIC_SEQ_CST);
            return -1;
        }
    } while (!__atomic_compare_exchange_n(&buf->used, &used, used + ONE_TASK + need, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED));

    struct record *record = (struct record *)(buf->data + (uint32_t)used);
    record->size = size;
    if (size)
        memcpy(record + 1, data, size);
    __atomic_fetch_sub(&buf->writers, 1, __ATOMIC_SEQ_CST);

    ev_async_send(exe->loop, &exe->wakeup);
    return 0;
}

void nw_exe_pending(nw_exe *exe, uint32_t *tasks, size_t *size)
{
    /* tasks move one way: from a block to taken, a lot at a time, and one
     * by one to done. the three can't be read at one instant, and a
     * thread that is held up between two of them would add up numbers of
     * different times: to none of the tasks, when a lot has gone all the
     * way meanwhile. so they are read between two looks at taken, which
     * changes with every lot that moves, and read again if it has.
     * without such a move the sum can only be too high: done is read
     * first, and what is done or added after that is still counted. the
     * bytes are those of the blocks, which leave with their lot */
    uint64_t taken, done, used0, used1;
    do {
        taken = __atomic_load_n(&exe->taken, __ATOMIC_ACQUIRE);
        done = __atomic_load_n(&exe->done, __ATOMIC_ACQUIRE);
        used0 = __atomic_load_n(&exe->bufs[0].used, __ATOMIC_ACQUIRE);
        used1 = __atomic_load_n(&exe->bufs[1].used, __ATOMIC_ACQUIRE);
    } while (__atomic_load_n(&exe->taken, __ATOMIC_ACQUIRE) != taken);
    if (tasks)
        *tasks = (used0 >> 32) + (used1 >> 32) + (taken - done);
    if (size)
        *size = (size_t)(uint32_t)used0 + (uint32_t)used1;
}

void nw_exe_stop(nw_exe *exe)
{
    /* its own thread would wait for itself */
    if (current == exe)
        return;
    pthread_mutex_lock(&exe->lock);
    if (exe->state == EXE_RUNNING) {
        __atomic_store_n(&exe->stopping, true, __ATOMIC_RELEASE);
        ev_async_send(exe->loop, &exe->wakeup);
        while (exe->state != EXE_STOPPED)
            pthread_cond_wait(&exe->cond, &exe->lock);
    }
    pthread_mutex_unlock(&exe->lock);
}

void nw_exe_release(nw_exe *exe)
{
    if (current == exe)
        return;
    nw_exe_stop(exe);
    __atomic_store_n(&exe->exiting, true, __ATOMIC_RELEASE);
    ev_async_send(exe->loop, &exe->wakeup);
    pthread_join(exe->thread, NULL);
    exe_free(exe);
}
