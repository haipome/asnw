/*
 * A preload library for t_clock_jump: the time of day of the one process
 * it is loaded into is set forward an hour one second after the process
 * started, and back two hours (an hour before the true time) a second
 * later, as ntp or a hand on the clock would. the monotonic clock is left
 * alone. the clock of the machine is not touched.
 */
# define _GNU_SOURCE
# include <dlfcn.h>
# include <time.h>
# include <sys/time.h>
# include <sys/syscall.h>
# include <unistd.h>

static double started = -1;

static double monotonic(void)
{
    struct timespec ts;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static long offset(void)
{
    double now = monotonic();
    if (started < 0)
        started = now;
    if (now - started < 1.0)
        return 0;
    if (now - started < 2.0)
        return 3600;
    return -3600;
}

int clock_gettime(clockid_t id, struct timespec *ts)
{
    static int (*real)(clockid_t, struct timespec *);
    if (real == NULL)
        real = (int (*)(clockid_t, struct timespec *))dlsym(RTLD_NEXT, "clock_gettime");
    int ret = real(id, ts);
    if (ret == 0 && (id == CLOCK_REALTIME || id == CLOCK_REALTIME_COARSE))
        ts->tv_sec += offset();
    return ret;
}

int gettimeofday(struct timeval *tv, void *tz)
{
    static int (*real)(struct timeval *, void *);
    if (real == NULL)
        real = (int (*)(struct timeval *, void *))dlsym(RTLD_NEXT, "gettimeofday");
    int ret = real(tv, tz);
    if (ret == 0 && tv != NULL)
        tv->tv_sec += offset();
    return ret;
}

time_t time(time_t *t)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if (t != NULL)
        *t = tv.tv_sec;
    return tv.tv_sec;
}
