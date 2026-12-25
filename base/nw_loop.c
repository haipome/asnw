/*
 * The event loop, a thin layer over libev.
 */

# include <syslog.h>
# include <unistd.h>
# include <limits.h>
# include <libgen.h>
# include <pthread.h>
# include <stdbool.h>
# include <signal.h>
# include <time.h>
# include <sys/eventfd.h>

# include "nw_loop.h"

/* one loop per thread */
__thread struct ev_loop *nw_default_loop;
static __thread int initialized;
static __thread int running;
static __thread int breaking;
static __thread ev_timer break_timer;
/* libev has the fd by which other threads and signals wake the loop */
static __thread bool wakeup_made;
static pthread_once_t once = PTHREAD_ONCE_INIT;

/* nw_loop_monotonic: its value in this turn of the loop, and whether it
 * has been read since the loop last waited */
static __thread ev_prepare turn_prepare;
static __thread bool mono_fresh;
static __thread double mono_value;

static void fatal_error(const char *msg)
{
    char exe_path[PATH_MAX] = "asnw";
    ssize_t ret = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (ret > 0)
        exe_path[ret] = 0;

    openlog(basename(exe_path), LOG_PERROR | LOG_PID, LOG_DAEMON);
    syslog(LOG_ERR, "%s", msg);
    closelog();
}

/* the loop is about to wait: what is asked after it belongs to the next turn */
static void on_turn_prepare(struct ev_loop *loop, ev_prepare *w, int events)
{
    mono_fresh = false;
}

static double read_clock(clockid_t id)
{
    struct timespec ts;
    clock_gettime(id, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

void nw_loop_block_signals(sigset_t *old)
{
    static const int faults[] = {
        SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP, SIGSYS,
    };
    sigset_t set;
    sigfillset(&set);
    for (size_t i = 0; i < sizeof(faults) / sizeof(faults[0]); ++i)
        sigdelset(&set, faults[i]);
    /* set, not added to: a caller that blocks a fault itself (all signals
     * blocked, one thread in sigwait) must not pass that on */
    pthread_sigmask(SIG_SETMASK, &set, old);
}

double nw_loop_monotonic(void)
{
    /* kept only while the loop runs, which marks it stale before it
     * waits: before nw_loop_run and between two of them nothing would */
    if (!mono_fresh) {
        mono_value = read_clock(CLOCK_MONOTONIC);
        mono_fresh = running;
    }
    return mono_value;
}

double nw_loop_now(void)
{
    /* in the loop libev has it already, of this turn; outside it would be
     * the time the loop last woke up */
    if (running)
        return ev_now(nw_default_loop);
    return read_clock(CLOCK_REALTIME);
}

/* process wide */
/* in the child of a fork, on the thread that forked, the only one there:
 * its loop gets a kernel state of its own at its next turn, instead of
 * sharing the epoll of the parent. libev asks for it before the child uses
 * the loop; EVFLAG_FORKCHECK would ask getpid at every turn instead */
static void on_fork_child(void)
{
    if (initialized)
        ev_loop_fork(nw_default_loop);
}

static void init_once(void)
{
    ev_set_syserr_cb(fatal_error);
    pthread_atfork(NULL, NULL, on_fork_child);
}

static void on_nothing(struct ev_loop *loop, ev_async *w, int events)
{
}

/* libev makes the fd of the wake-ups when the first ev_async or ev_signal
 * is started, and if there is none to be had it tries again without end, on
 * a busy cpu. so it is made here, once it is known that there is one */
static void make_wakeup(void)
{
    int fd = eventfd(0, EFD_CLOEXEC);
    if (fd < 0)
        return;
    close(fd);
    ev_async first;
    ev_async_init(&first, on_nothing);
    ev_async_start(nw_default_loop, &first);
    ev_async_stop(nw_default_loop, &first);
    wakeup_made = true;
}

bool nw_loop_can_wake(void)
{
    if (!wakeup_made)
        make_wakeup();
    return wakeup_made;
}

void nw_loop_init(void)
{
    if (initialized)
        return;

    pthread_once(&once, init_once);
    /* the best backend there is (epoll), and not one that LIBEV_FLAGS in
     * the environment asks for: select would stop at 1024 descriptors */
    nw_default_loop = ev_loop_new(EVFLAG_NOENV);
    ev_prepare_init(&turn_prepare, on_turn_prepare);
    ev_prepare_start(nw_default_loop, &turn_prepare);
    /* it does not keep nw_loop_run from returning */
    ev_unref(nw_default_loop);
    make_wakeup();
    mono_fresh = false;
    initialized = 1;
}

/* process wide: libev lets a signal be watched by one loop at a time and
 * aborts on a second, so who has which one is kept here, under the lock.
 * only the thread that has a signal touches its slot otherwise */
struct signal_slot {
    ev_signal watcher;
    struct ev_loop *loop;
    void (*fn)(int signum, void *privdata);
    void *privdata;
};
static struct signal_slot signal_slots[NSIG];
static pthread_mutex_t signal_lock = PTHREAD_MUTEX_INITIALIZER;

static void on_signal(struct ev_loop *loop, ev_signal *watcher, int events)
{
    struct signal_slot *slot = watcher->data;
    slot->fn(watcher->signum, slot->privdata);
}

int nw_loop_signal(int signum, void (*fn)(int signum, void *privdata), void *privdata)
{
    if (signum <= 0 || signum >= NSIG || signum == SIGKILL || signum == SIGSTOP)
        return -1;
    if (fn == NULL)
        return -1;
    nw_loop_init();
    if (!nw_loop_can_wake())
        return -1;

    struct signal_slot *slot = &signal_slots[signum];
    pthread_mutex_lock(&signal_lock);
    if (slot->loop != NULL && slot->loop != nw_default_loop) {
        pthread_mutex_unlock(&signal_lock);
        return -1;
    }
    slot->fn = fn;
    slot->privdata = privdata;
    if (slot->loop == NULL) {
        ev_signal_init(&slot->watcher, on_signal, signum);
        slot->watcher.data = slot;
        ev_signal_start(nw_default_loop, &slot->watcher);
        slot->loop = nw_default_loop;
    }
    pthread_mutex_unlock(&signal_lock);
    return 0;
}

/* under the lock */
static void signal_slot_stop(struct signal_slot *slot)
{
    /* libev gives the signal its default action back */
    ev_signal_stop(slot->loop, &slot->watcher);
    slot->loop = NULL;
    slot->fn = NULL;
    slot->privdata = NULL;
}

void nw_loop_signal_stop(int signum)
{
    if (!initialized || signum <= 0 || signum >= NSIG)
        return;
    pthread_mutex_lock(&signal_lock);
    if (signal_slots[signum].loop == nw_default_loop)
        signal_slot_stop(&signal_slots[signum]);
    pthread_mutex_unlock(&signal_lock);
}

# define NW_RELEASE_HOOK_MAX 8
static __thread void (*release_hooks[NW_RELEASE_HOOK_MAX])(void);
static __thread int release_hook_count;

int nw_loop_at_release(void (*fn)(void))
{
    nw_loop_init();
    if (release_hook_count == NW_RELEASE_HOOK_MAX)
        return -1;
    release_hooks[release_hook_count++] = fn;
    return 0;
}

void nw_loop_release(void)
{
    if (!initialized)
        return;
    if (running)
        return;

    /* the last one to come is the first to go */
    while (release_hook_count > 0)
        release_hooks[--release_hook_count]();

    if (ev_is_active(&break_timer))
        ev_timer_stop(nw_default_loop, &break_timer);
    /* or libev keeps them bound to a loop that is gone, and no loop could
     * watch them again */
    pthread_mutex_lock(&signal_lock);
    for (int i = 1; i < NSIG; ++i) {
        if (signal_slots[i].loop == nw_default_loop)
            signal_slot_stop(&signal_slots[i]);
    }
    pthread_mutex_unlock(&signal_lock);
    ev_ref(nw_default_loop);
    ev_prepare_stop(nw_default_loop, &turn_prepare);
    ev_loop_destroy(nw_default_loop);
    nw_default_loop = NULL;
    wakeup_made = false;
    initialized = 0;
    mono_fresh = false;
}

void nw_loop_run(void)
{
    if (!initialized)
        return;

    running = 1;
    breaking = 0;
    mono_fresh = false;
    ev_run(nw_default_loop, 0);
    running = 0;
    breaking = 0;
    mono_fresh = false;
}

void nw_loop_update_now(struct ev_loop *loop)
{
    if (ev_depth(loop) == 0)
        ev_now_update(loop);
}

void nw_loop_break(void)
{
    if (!initialized)
        return;
    if (!running || breaking)
        return;

    /* a nw_loop_break_later still waiting is for this run, not the next */
    if (ev_is_active(&break_timer))
        ev_timer_stop(nw_default_loop, &break_timer);
    ev_break(nw_default_loop, EVBREAK_ALL);
    /* running stays set until ev_run has returned: the callback that is
     * on the stack must not be able to release the loop */
    breaking = 1;
}

static void on_break_timer(struct ev_loop *loop, ev_timer *ev, int events)
{
    nw_loop_break();
}

void nw_loop_break_later(double waittime)
{
    if (!initialized)
        return;
    if (!running || breaking)
        return;

    if (!ev_is_active(&break_timer)) {
        ev_timer_init(&break_timer, on_break_timer, waittime, 0);
        ev_timer_start(nw_default_loop, &break_timer);
    }
}
