/*
 * The event loop, a thin layer over libev.
 */

# ifndef _NW_LOOP_H_
# define _NW_LOOP_H_

# include <signal.h>
# include <stdbool.h>

# include "ev.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * asnw runs on one libev loop per thread. everything created on a thread -
 * servers, clients, timers, states, job results - is driven by the loop of
 * that thread and runs on it, inside nw_loop_run.
 *
 * a program that never starts a thread has one loop and need not care.
 *
 * several threads can each run a loop of their own, side by side: nothing
 * in the library is shared between them. but an object belongs to the
 * thread that created it, and so do its connections: only that thread may
 * call a function on them (send, close, release ...), and its callbacks
 * run there. no function may be called on another thread's object, there
 * is no locking. to hand work to a thread of its own, use a nw_exe; to
 * hand something to a loop thread that is there already, a queue of your
 * own with an ev_async watcher on the loop of the receiver. the one
 * exception is the on_job callback of nw_job, see there.
 */

/* the loop of the calling thread, valid after nw_loop_init. use it to add
 * your own libev watchers to the same loop */
extern __thread struct ev_loop *nw_default_loop;

/* create the loop of the calling thread. calling it again is a no-op.
 * nw_svr_create, nw_clt_create, nw_timer_set, nw_state_create and
 * nw_job_create call it for you */
void nw_loop_init(void);

/* destroy the loop of the calling thread. a thread other than the main one
 * calls this before it exits, after it has released everything it created,
 * or the loop is leaked. afterwards the thread can start over */
void nw_loop_release(void);

/* run the loop. returns after nw_loop_break, or when nothing is left to
 * wait for (no listening server, connection or active timer, no lookup of
 * nw_dns or request of nw_req on its way) */
void nw_loop_run(void);

/* make nw_loop_run return once the current callback is done. like the
 * other functions here it acts on the loop of the calling thread: to stop
 * another thread, tell that thread */
void nw_loop_break(void);

/* internal: before a thread of the library is made, block the signals that
 * are for the threads of the application, which the new thread inherits.
 * the signals of a fault (SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP,
 * SIGSYS) stay open, even if the calling thread blocks them: they go to the
 * thread that faults, and one that is blocked there ends the process at
 * once, past any handler of a crash. give *old to
 * pthread_sigmask(SIG_SETMASK, old, NULL) after */
void nw_loop_block_signals(sigset_t *old);

/* internal: to be asked before an ev_async is started, on the loop of the
 * calling thread: can it be woken up at all? that takes an fd, which every
 * loop is given when it is made. false if there was none to be had then, and
 * is none now */
bool nw_loop_can_wake(void);

/* internal: to be called before an ev_timer is started. a timer counts from
 * the time the loop knows, which nothing keeps up to date outside
 * nw_loop_run: one started after two seconds of loading would fire two
 * seconds early */
void nw_loop_update_now(struct ev_loop *loop);

/* internal: have fn called when the loop of the calling thread is
 * released, before it is destroyed. for what a module keeps per thread
 * (nw_dns: its resolver threads). return 0, or -1 if there is no room */
int nw_loop_at_release(void (*fn)(void));

/* the time of day of the calling thread's loop, in seconds since 1970: for
 * what is a date, the Date of a response, a time in a log or a record.
 * inside nw_loop_run it is ev_now, the time of this turn of the loop, which
 * libev reads when the loop wakes up anyway; outside nw_loop_run (before
 * the loop runs, between two runs) and on a thread without a loop the clock
 * is read at every call. it moves when the time of day is set (by ntp, by
 * hand): measure intervals with nw_loop_monotonic, not with it */
double nw_loop_now(void);

/* the time of the calling thread's loop on a monotonic clock, in seconds:
 * what to measure intervals and timeouts with. it does not move when the
 * time of day is set, and it means nothing as a date. inside nw_loop_run
 * it is, like nw_loop_now, the time of this turn of the loop: the clock is
 * read when it is first asked for after the loop has waited, and that value
 * is given for the rest of the turn, so a busy loop reads it once per turn
 * at most and an idle one not at all. outside nw_loop_run and on a thread
 * without a loop it is read at every call */
double nw_loop_monotonic(void);

/* make nw_loop_run return after waittime seconds, e.g. to let pending data
 * go out before exit. only has an effect while the loop is running, i.e.
 * when called from a callback */
void nw_loop_break_later(double waittime);

/* have fn called when the signal signum arrives, on the loop of the
 * calling thread, in a turn of it like any other callback: so it may call
 * any function (nw_svr_stop, nw_loop_break ...), not only those a signal
 * handler may. the same signal arriving again before fn has run is told
 * once. calling it again on the same thread replaces fn and privdata.
 *
 * a signal is watched by one thread at a time: -1 if another thread
 * watches it, if it cannot be caught (SIGKILL, SIGSTOP), or if the process
 * was out of fds when the loop was made and still is. an ev_signal
 * of your own for the same signal on another loop makes libev abort.
 *
 * the threads of nw_hub, nw_exe and nw_job block the signals, they come
 * to the threads of the application; but not those of a fault (SIGSEGV
 * and the like, see nw_loop_block_signals), which go to the thread that
 * faults and must reach a handler of a crash there. while a signal is
 * watched, the loop has something to wait for: nw_loop_run does not
 * return by itself, so a main thread that only waits for SIGTERM can just
 * run its loop. nw_loop_release stops what the thread watches */
int nw_loop_signal(int signum, void (*fn)(int signum, void *privdata), void *privdata);

/* stop watching signum, which has its default action again. on a thread
 * that does not watch it, nothing happens */
void nw_loop_signal_stop(int signum);

# ifdef __cplusplus
}
# endif

# endif
