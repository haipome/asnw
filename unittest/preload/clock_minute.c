/*
 * A preload library for t_log_rotate: the time of day of the one process
 * it is loaded into starts at the 58th second of a minute, and goes on
 * from there, so that a test sees a new minute within two seconds. the
 * monotonic clock is left alone. the clock of the machine is not touched.
 */
# define _GNU_SOURCE
# include <dlfcn.h>
# include <time.h>
# include <sys/time.h>
# include <sys/syscall.h>
# include <unistd.h>

static long offset(void)
{
    /* set once, on the first look, before the test starts any thread */
    static long shift = -1000;
    if (shift == -1000) {
        struct timespec ts;
        syscall(SYS_clock_gettime, CLOCK_REALTIME, &ts);
        shift = 58 - ts.tv_sec % 60;
    }
    return shift;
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
