/*
 * Timer, call a function after an interval, once or repeatedly.
 */

# ifndef _NW_TIMER_H_
# define _NW_TIMER_H_

# include <stdbool.h>

# include "nw_loop.h"

/*
 * a nw_timer is owned by the caller (on the stack, in a struct ...) and must
 * stay valid, at the same address, for as long as it is started.
 */

struct nw_timer;
/* called on the loop thread. the callback may stop the timer, or stop, set
 * and start it again, or call nw_timer_once on it */
typedef void (*nw_timer_callback)(struct nw_timer *timer, void *privdata);

typedef struct nw_timer {
    ev_timer ev;
    struct ev_loop *loop;
    double interval;
    nw_timer_callback callback;
    void *privdata;
} nw_timer;

/*
 * prepare a timer: callback(timer, privdata) is called interval seconds
 * after nw_timer_start. with repeated, it is called every interval seconds
 * until nw_timer_stop; without, once. a repeated timer of interval 0 is
 * called once, as libev has nothing to repeat it by.
 *
 * this only fills in the timer, nw_timer_start arms it. the timer must not
 * be started at this point: stop it before setting it again.
 */
void nw_timer_set(nw_timer *timer, double interval, bool repeated, nw_timer_callback callback, void *privdata);
/* arm the timer. no-op if it is already started.
 *
 * it goes on with the time that was left: after nw_timer_stop, what was
 * left of the interval; after a one shot timer fired, nothing, so it fires
 * again at once. to count a whole interval again, set it first, or use
 * nw_timer_once */
void nw_timer_start(nw_timer *timer);
/* call callback(timer, privdata) once, `after` seconds from now. a timer
 * that is counting already is stopped first and counts from now: the way to
 * arm a one shot timer again (a retry, from its own callback too), or to put
 * a timeout off. 0: in the next turn of the loop, never inside this call.
 * a timer that was never set must be all zero (static, calloc, memset): it
 * is looked at to tell whether it counts */
void nw_timer_once(nw_timer *timer, double after, nw_timer_callback callback, void *privdata);
/* disarm the timer. no-op if it is not started. a one shot timer stops by
 * itself after it fired */
void nw_timer_stop(nw_timer *timer);
/* is the timer started and still going to fire? */
bool nw_timer_active(nw_timer *timer);
/* seconds until a started timer fires next */
double nw_timer_remaining(nw_timer *timer);

# endif
