/* nw_timer_once: a full interval every time, also after the timer fired and
 * while it is still counting; and what nw_timer_start does instead */
# include "common.h"
# include <time.h>

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* fired again from its own callback, with nw_timer_once */
static int again_count;
static double again_at[2];

static void on_again(nw_timer *timer, void *privdata)
{
    again_at[again_count++] = now();
    if (again_count == 1)
        nw_timer_once(timer, 0.1, on_again, NULL);
}

/* the same with nw_timer_start alone: the time left is below 0, so it fires
 * at once. that is what nw_timer.h says, and why nw_timer_once is there */
static int start_count;
static double start_at[2];

static void on_start(nw_timer *timer, void *privdata)
{
    start_at[start_count++] = now();
    if (start_count == 1)
        nw_timer_start(timer);
}

/* set again while it counts: from then on, not from before */
static nw_timer reset;
static int reset_count;
static double reset_at;

static void on_reset(nw_timer *timer, void *privdata)
{
    reset_count++;
    reset_at = now();
}

static void on_midway(nw_timer *timer, void *privdata)
{
    CHECK(nw_timer_active(&reset));
    nw_timer_once(&reset, 0.1, on_reset, NULL);
}

static int zero_count;

static void on_zero(nw_timer *timer, void *privdata)
{
    zero_count++;
    CHECK(privdata == &zero_count);
}

int main(void)
{
    /* never set before nw_timer_once: all zero */
    nw_timer again, start, midway, zero;
    memset(&again, 0, sizeof(again));
    memset(&midway, 0, sizeof(midway));
    memset(&zero, 0, sizeof(zero));
    double t0 = now();

    nw_timer_once(&again, 0.05, on_again, NULL);
    nw_timer_set(&start, 0.05, false, on_start, NULL);
    nw_timer_start(&start);
    nw_timer_once(&reset, 0.1, on_reset, NULL);
    nw_timer_once(&midway, 0.05, on_midway, NULL);
    nw_timer_once(&zero, 0, on_zero, &zero_count);
    /* not inside the call: in a turn of the loop */
    CHECK_EQ(zero_count, 0);

    nw_loop_run();

    CHECK_EQ(again_count, 2);
    CHECK(again_at[1] - again_at[0] >= 0.095);
    CHECK_EQ(start_count, 2);
    CHECK(start_at[1] - start_at[0] < 0.05);
    CHECK_EQ(reset_count, 1);
    CHECK(reset_at - t0 >= 0.145);
    CHECK_EQ(zero_count, 1);
    CHECK(!nw_timer_active(&again));
    CHECK(!nw_timer_active(&reset));
    return 0;
}
