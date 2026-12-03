/*
 * nw_loop_now: a monotonic clock, read once per turn of the loop. inside
 * a callback it gives the same value however long the callback takes; the
 * next turn gives a later one, close to what ev_now tells while the time
 * of day is not set. outside nw_loop_run, and on a thread without a loop,
 * every call reads the clock. Regression: a loop that was created but did
 * not run yet kept the first value for good.
 */
# include <pthread.h>
# include "common.h"

static int ticks;
static double first_now, first_ev;
static double last_now;

static void on_tick(nw_timer *timer, void *privdata)
{
    double a = nw_loop_now();
    usleep(20000);
    double b = nw_loop_now();
    /* the same turn: the same time */
    CHECK(a == b);
    if (ticks == 0) {
        first_now = a;
        first_ev = ev_now(nw_default_loop);
    } else {
        /* a later turn: later by about the interval of the timer */
        CHECK(a - last_now > 0.08 && a - last_now < 0.5);
        /* and along with ev_now */
        double drift = (a - first_now) - (ev_now(nw_default_loop) - first_ev);
        CHECK(drift > -0.05 && drift < 0.05);
    }
    last_now = a;
    if (++ticks == 5)
        nw_loop_break();
}

static void *no_loop(void *arg)
{
    double a = nw_loop_now();
    usleep(20000);
    double b = nw_loop_now();
    CHECK(b - a > 0.015);
    return NULL;
}

int main(void)
{
    /* not a thread of a loop: read each time */
    pthread_t thread;
    CHECK_EQ(pthread_create(&thread, NULL, no_loop, NULL), 0);
    CHECK_EQ(pthread_join(thread, NULL), 0);

    /* a loop that is there but does not run yet: read each time */
    nw_timer timer;
    nw_timer_set(&timer, 0.1, true, on_tick, NULL);
    double a = nw_loop_now();
    usleep(20000);
    CHECK(nw_loop_now() - a > 0.015);

    nw_timer_start(&timer);
    nw_loop_run();
    CHECK_EQ(ticks, 5);
    nw_timer_stop(&timer);

    /* between two runs: read each time again */
    a = nw_loop_now();
    usleep(20000);
    CHECK(nw_loop_now() - a > 0.015);

    /* only the timers keep the loop running, not what nw_loop_now needs:
     * with nothing left it returns at once */
    double begin = nw_loop_now();
    nw_loop_run();
    CHECK(nw_loop_now() >= begin);
    nw_loop_release();
    return 0;
}
