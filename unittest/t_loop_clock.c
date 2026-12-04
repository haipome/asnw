/*
 * The two clocks of the loop. nw_loop_monotonic is read once per turn of
 * the loop: inside a callback it gives the same value however long the
 * callback takes, the next turn a later one, along with ev_now while the
 * time of day is not set. nw_loop_now, the time of day, is ev_now inside
 * the loop. outside nw_loop_run, and on a thread without a loop, both read
 * the clock at every call. Regression: a loop that was created but did not
 * run yet kept the first value of the monotonic clock for good.
 */
# include <pthread.h>
# include "common.h"

static int ticks;
static double first_now, first_ev;
static double last_now;

static void on_tick(nw_timer *timer, void *privdata)
{
    double a = nw_loop_monotonic();
    double day = nw_loop_now();
    usleep(20000);
    double b = nw_loop_monotonic();
    /* the same turn: the same time, on both clocks */
    CHECK(a == b);
    CHECK(nw_loop_now() == day);
    /* the time of day is the one of the loop */
    CHECK(day == ev_now(nw_default_loop));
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
    double a = nw_loop_monotonic();
    double day = nw_loop_now();
    usleep(20000);
    double b = nw_loop_monotonic();
    CHECK(b - a > 0.015);
    CHECK(nw_loop_now() - day > 0.015);
    /* the time of day, as the system says it */
    CHECK(nw_loop_now() - ev_time() > -0.05 && nw_loop_now() - ev_time() < 0.05);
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
    double a = nw_loop_monotonic();
    double day = nw_loop_now();
    usleep(20000);
    CHECK(nw_loop_monotonic() - a > 0.015);
    CHECK(nw_loop_now() - day > 0.015);

    nw_timer_start(&timer);
    nw_loop_run();
    CHECK_EQ(ticks, 5);
    nw_timer_stop(&timer);

    /* between two runs: read each time again */
    a = nw_loop_monotonic();
    day = nw_loop_now();
    usleep(20000);
    CHECK(nw_loop_monotonic() - a > 0.015);
    CHECK(nw_loop_now() - day > 0.015);

    /* only the timers keep the loop running, not what nw_loop_monotonic needs:
     * with nothing left it returns at once */
    double begin = nw_loop_monotonic();
    nw_loop_run();
    CHECK(nw_loop_monotonic() >= begin);
    nw_loop_release();
    return 0;
}
