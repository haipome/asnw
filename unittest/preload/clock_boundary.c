/*
 * A preload library for t_log_rotate: the time of day of the one process
 * it is loaded into starts 2 seconds before a new minute, hour or day of
 * local time (ASNW_CLOCK_BOUNDARY: minute, hour or day), and goes on from
 * there, so that a test sees one go by at once. the monotonic clock is
 * left alone. the clock of the machine is not touched.
 */
# define _GNU_SOURCE
# include <dlfcn.h>
# include <stdlib.h>
# include <string.h>
# include <time.h>
# include <sys/time.h>
# include <sys/syscall.h>
# include <unistd.h>

static long offset(void)
{
    /* set once, on the first look, before the test starts any thread */
    static long shift = -1;
    static int set;
    if (!set) {
        struct timespec ts;
        syscall(SYS_clock_gettime, CLOCK_REALTIME, &ts);
        time_t now = ts.tv_sec;
        struct tm t;
        localtime_r(&now, &t);
        const char *boundary = getenv("ASNW_CLOCK_BOUNDARY");
        t.tm_sec = 0;
        if (boundary && strcmp(boundary, "day") == 0) {
            t.tm_min = 0;
            t.tm_hour = 0;
            t.tm_mday += 1;
        } else if (boundary && strcmp(boundary, "hour") == 0) {
            t.tm_min = 0;
            t.tm_hour += 1;
        } else {
            t.tm_min += 1;
        }
        t.tm_isdst = -1;
        shift = (long)(mktime(&t) - 2 - now);
        set = 1;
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
