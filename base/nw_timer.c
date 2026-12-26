/*
 * Timer, call a function after an interval, once or repeatedly.
 */

# include "nw_timer.h"

static void on_timer(struct ev_loop *loop, ev_timer *ev, int events)
{
    struct nw_timer *timer = (struct nw_timer *)ev;
    timer->callback(timer, timer->privdata);
}

void nw_timer_set(nw_timer *timer, double interval, bool repeated, nw_timer_callback callback, void *privdata)
{
    nw_loop_init();
    if (repeated) {
        ev_timer_init(&timer->ev, on_timer, interval, interval);
    } else {
        ev_timer_init(&timer->ev, on_timer, interval, 0);
    }
    timer->loop = nw_default_loop;
    timer->interval = interval;
    timer->callback = callback;
    timer->privdata = privdata;
}

void nw_timer_start(nw_timer *timer)
{
    if (ev_is_active(&timer->ev))
        return;
    nw_loop_update_now(timer->loop);
    /* the whole interval: libev goes on with the time that was left, which
     * is none for a one shot timer that fired. only the times are set, so one
     * that waits in this turn of the loop to be called still is */
    ev_timer_set(&timer->ev, timer->interval, timer->ev.repeat);
    ev_timer_start(timer->loop, &timer->ev);
}

void nw_timer_stop(nw_timer *timer)
{
    /* not only when active: a one shot timer that fired is no longer active,
     * but may still wait in this turn of the loop to be called, and
     * ev_timer_stop takes it out of that too. never set: nothing to stop */
    if (timer->loop == NULL)
        return;
    ev_timer_stop(timer->loop, &timer->ev);
}

bool nw_timer_active(nw_timer *timer)
{
    if (ev_is_active(&timer->ev))
        return true;
    return false;
}

double nw_timer_remaining(nw_timer *timer)
{
    return ev_timer_remaining(timer->loop, &timer->ev);
}
