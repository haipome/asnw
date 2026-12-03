/*
 * Description: the event loop, a thin layer over libev
 *     History: yang@haipo.me, 2016/03/19, create
 */

# include <syslog.h>
# include <unistd.h>
# include <limits.h>
# include <libgen.h>
# include <pthread.h>
# include <stdbool.h>
# include <time.h>

# include "nw_loop.h"

/* one loop per thread */
__thread struct ev_loop *nw_default_loop;
static __thread int initialized;
static __thread int running;
static __thread int breaking;
static __thread ev_timer break_timer;
static pthread_once_t once = PTHREAD_ONCE_INIT;

/* nw_loop_now and nw_loop_time: their values in this turn of the loop, and
 * whether they have been read since the loop last waited */
static __thread ev_prepare now_prepare;
static __thread bool now_fresh;
static __thread double now_value;
static __thread bool time_fresh;
static __thread double time_value;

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

static void stale(void)
{
    now_fresh = false;
    time_fresh = false;
}

/* the loop is about to wait: what is asked after it belongs to the next turn */
static void on_now_prepare(struct ev_loop *loop, ev_prepare *w, int events)
{
    stale();
}

static double read_clock(clockid_t id)
{
    struct timespec ts;
    clock_gettime(id, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* a value is kept only while the loop runs, which marks it stale before it
 * waits: before nw_loop_run and between two of them nothing would */
double nw_loop_now(void)
{
    if (!now_fresh) {
        now_value = read_clock(CLOCK_MONOTONIC);
        now_fresh = running;
    }
    return now_value;
}

double nw_loop_time(void)
{
    if (!time_fresh) {
        time_value = read_clock(CLOCK_REALTIME);
        time_fresh = running;
    }
    return time_value;
}

/* process wide */
static void init_once(void)
{
    ev_set_syserr_cb(fatal_error);
}

void nw_loop_init(void)
{
    if (initialized)
        return;

    unsigned int flag = 0;
    flag |= EVFLAG_AUTO;
    flag |= EVFLAG_NOENV;
    flag |= EVFLAG_FORKCHECK;
    pthread_once(&once, init_once);
    nw_default_loop = ev_loop_new(flag);
    ev_prepare_init(&now_prepare, on_now_prepare);
    ev_prepare_start(nw_default_loop, &now_prepare);
    /* it does not keep nw_loop_run from returning */
    ev_unref(nw_default_loop);
    stale();
    initialized = 1;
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
    ev_ref(nw_default_loop);
    ev_prepare_stop(nw_default_loop, &now_prepare);
    ev_loop_destroy(nw_default_loop);
    nw_default_loop = NULL;
    initialized = 0;
    stale();
}

void nw_loop_run(void)
{
    if (!initialized)
        return;

    running = 1;
    breaking = 0;
    stale();
    ev_run(nw_default_loop, 0);
    running = 0;
    breaking = 0;
    stale();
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
