/* nw_timer_stop on a one shot timer that fired in this turn of the loop and
 * waits to be called: it is not called. libev keeps such a timer in its
 * pending list, no longer active; a stop that looked only at active left it
 * there, and it was called even after its memory was freed */
# include "common.h"

static nw_timer *timers[2];
static int called;

static void on_fire(nw_timer *timer, void *privdata)
{
    called++;
    /* the other one fired in the same turn: stopped and freed here */
    int other = (timer == timers[0]) ? 1 : 0;
    nw_timer_stop(timers[other]);
    free(timers[other]);
    timers[other] = NULL;
}

int main(void)
{
    for (int i = 0; i < 2; ++i) {
        timers[i] = calloc(1, sizeof(nw_timer));
        nw_timer_set(timers[i], 0, false, on_fire, NULL);
        nw_timer_start(timers[i]);
    }

    nw_loop_run();                      /* returns once no watcher is left */

    CHECK_EQ(called, 1);
    for (int i = 0; i < 2; ++i)
        free(timers[i]);
    return 0;
}
