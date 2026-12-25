/* nw_timer: one-shot, repeat, stop, remaining, and a start before the loop
 * runs */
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
    return 0;
}
