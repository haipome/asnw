/* nw_timer: one-shot, repeat, stop, remaining, a start before the loop runs,
 * and a whole interval with every start */
# include "common.h"
# include "nw_state.h"

static int once_count;
static int repeat_count;

static void on_once(nw_timer *timer, void *privdata)
{
    once_count++;
    CHECK(privdata == &once_count);
}

static void on_repeat(nw_timer *timer, void *privdata)
{
    repeat_count++;
    if (repeat_count == 5)
        nw_timer_stop(timer);
}

static double fired_at, expired_at;

static void on_late(nw_timer *timer, void *privdata)
{
    fired_at = ev_time();
}

static void on_expired(nw_state_entry *entry)
{
    expired_at = ev_time();
}

/* a timer, and a state, started after a while of other work before the
 * loop runs: they take their whole time, counted from the start.
 * regression (fixed): they counted from when the loop had last looked at the
 * clock, and were over at once */
static void test_late_start(void)
{
    nw_loop_init();
    nw_state_type type;
    memset(&type, 0, sizeof(type));
    type.on_timeout = on_expired;
    nw_state *state = nw_state_create(&type, 0);
    CHECK(state != NULL);
    usleep(300 * 1000);
    nw_timer late;
    nw_timer_set(&late, 0.2, false, on_late, NULL);
    double begin = ev_time();
    nw_timer_start(&late);
    CHECK(nw_state_add(state, 0.2, 0) != NULL);
    nw_loop_run();
    CHECK(fired_at - begin >= 0.19 && fired_at - begin < 0.4);
    CHECK(expired_at - begin >= 0.19 && expired_at - begin < 0.4);
    nw_state_release(state);
}

static int retries, zeros, repeats;
static double again_at[8], stopped_at, whole_at, repeat_at[2];
static nw_timer whole, again_repeat;

/* a retry: set once, started again from its own callback */
static void on_retry(nw_timer *timer, void *privdata)
{
    again_at[++retries] = ev_time();
    if (retries < 4)
        nw_timer_start(timer);
}

static void on_zero(nw_timer *timer, void *privdata)
{
    if (++zeros < 3)
        nw_timer_start(timer);
}

static void on_whole(nw_timer *timer, void *privdata)
{
    whole_at = ev_time();
}

static void on_again_repeat(nw_timer *timer, void *privdata)
{
    repeat_at[repeats++] = ev_time();
    if (repeats == 2)
        nw_timer_stop(timer);
}

static void on_restart(nw_timer *timer, void *privdata)
{
    stopped_at = ev_time();
    nw_timer_stop(&whole);
    nw_timer_start(&whole);
    nw_timer_stop(&again_repeat);
    nw_timer_start(&again_repeat);
    CHECK(nw_timer_remaining(&whole) > 0.19);
}

/* every start counts the whole interval, without another set. regression
 * (fixed): a timer went on with the time that was left, which was nothing for
 * one that had fired, so a retry came at once, again and again */
static void test_start_again(void)
{
    nw_timer retry, zero, restart;
    nw_timer_set(&retry, 0.05, false, on_retry, NULL);
    nw_timer_set(&zero, 0, false, on_zero, NULL);
    nw_timer_set(&whole, 0.2, false, on_whole, NULL);
    nw_timer_set(&again_repeat, 0.2, true, on_again_repeat, NULL);
    nw_timer_set(&restart, 0.15, false, on_restart, NULL);
    again_at[0] = ev_time();
    nw_timer_start(&retry);
    nw_timer_start(&zero);
    nw_timer_start(&whole);
    nw_timer_start(&again_repeat);
    nw_timer_start(&restart);
    nw_loop_run();

    CHECK_EQ(retries, 4);
    for (int i = 1; i <= 4; ++i)
        CHECK(again_at[i] - again_at[i - 1] >= 0.045);
    /* of interval 0: in the next turn of the loop, as before */
    CHECK_EQ(zeros, 3);
    CHECK(whole_at - stopped_at >= 0.19);
    CHECK_EQ(repeats, 2);
    CHECK(repeat_at[0] - stopped_at >= 0.19);
    CHECK(repeat_at[1] - repeat_at[0] >= 0.15);
}

int main(void)
{
    nw_timer once, repeat, never;
    nw_timer_set(&once, 0.02, false, on_once, &once_count);
    nw_timer_set(&repeat, 0.01, true, on_repeat, NULL);
    nw_timer_set(&never, 0.03, false, on_once, &once_count);

    CHECK(!nw_timer_active(&once));
    nw_timer_start(&once);
    nw_timer_start(&once);              /* double start is a no-op */
    nw_timer_start(&repeat);
    nw_timer_start(&never);
    CHECK(nw_timer_active(&once));
    CHECK(nw_timer_remaining(&once) > 0.0 && nw_timer_remaining(&once) < 0.021);
    nw_timer_stop(&never);
    nw_timer_stop(&never);              /* double stop is a no-op */

    nw_loop_run();                      /* returns once no watcher is left */

    CHECK_EQ(once_count, 1);
    CHECK_EQ(repeat_count, 5);
    CHECK(!nw_timer_active(&once));
    CHECK(!nw_timer_active(&repeat));

    test_late_start();
    test_start_again();
    return 0;
}
