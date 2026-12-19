/*
 * The log, see nw_log.h. The rotation and the expiry of the files are
 * those of dlog.
 */

# define _GNU_SOURCE
# undef  _FILE_OFFSET_BITS
# define _FILE_OFFSET_BITS 64

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <strings.h>
# include <stdint.h>
# include <inttypes.h>
# include <stdbool.h>
# include <stdarg.h>
# include <ctype.h>
# include <errno.h>
# include <fcntl.h>
# include <limits.h>
# include <time.h>
# include <poll.h>
# include <signal.h>
# include <unistd.h>
# include <dirent.h>
# include <pthread.h>
# include <sched.h>
# include <execinfo.h>
# include <sys/eventfd.h>
# include <sys/file.h>
# include <sys/stat.h>
# include <sys/syscall.h>
# include <sys/types.h>

# include "nw_log.h"
# include "nw_loop.h"

# define DEFAULT_BUFFER     (8 * 1024 * 1024)
# define MIN_BUFFER         (64 * 1024)
/* a line is cut here, '\n' included, or at the size of a half of the buffer */
# define LINE_MAX_SIZE      (64 * 1024)
/* a line that fits is formatted on the stack of the thread that logs it */
# define STACK_LINE         4096
/* the thread of the writes wakes up this often, and at a new minute */
# define WRITE_INTERVAL_MS  10
/* enough for the longest suffix: .YYYYMMDDHHMM.log */
# define SUFFIX_MAX_LEN     32
# define FATAL_MSG_MAX_LEN  4096
/* the bytes of a block fit in 32 bits */
# define MAX_BUFFER         (1024 * 1024 * 1024)

/* what a block holds, in one word: the bytes taken, and the lines above
 * them, so that a place is taken and a line counted by one compare and
 * swap */
# define USED_BYTES(used)   ((uint32_t)(used))
# define USED_LINES(used)   ((used) >> 32)
# define ONE_LINE           (1ULL << 32)

nw_log *nw_log_default;
int nw_log_flag = 0x1ff;
nw_log_on_fatal_cb nw_log_on_fatal;

/* a half of the buffer: threads copy lines into the active one, the thread
 * of the writes takes the other */
struct block {
    char *data;
    /* the lines taken above, their bytes below, see USED_BYTES */
    uint64_t used;
    /* threads that took a place and are copying into it */
    uint32_t writers;
};

struct nw_log {
    char *base_name;
    int shift;
    size_t max_file_size;
    int max_file_count;
    int keep;
    bool no_timestamp;
    bool thread_id;
    size_t block_size;
    size_t line_max;

    struct block blocks[2];
    struct block *active;

    /* the stats, atomic */
    uint64_t lines;
    uint64_t bytes;
    uint64_t dropped;
    uint64_t write_fails;
    uint64_t shift_fails;

    /* the thread of the writes', under list_lock */
    /* the file of now */
    char *name;
    time_t name_sec;
    uint64_t dropped_told;
    time_t last_unlink;
    char last_expire[16];

    nw_log *next;
};

/* the logs, and their files: held by the thread of the writes while it
 * writes, and by create and release */
static pthread_mutex_t list_lock = PTHREAD_MUTEX_INITIALIZER;
static nw_log *log_list;

static struct {
    pthread_once_t once;
    pthread_t thread;
    /* atomic: the thread runs. when not (it could not start, or it ended
     * at exit), a line is written by the thread that logs it */
    bool running;
    bool stopping;
    int efd;
    /* the passes over the logs, for nw_log_flush */
    pthread_mutex_t lock;
    pthread_cond_t cond;
    uint64_t started;
    uint64_t done;
} writer = {
    .once = PTHREAD_ONCE_INIT,
    .efd = -1,
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .cond = PTHREAD_COND_INITIALIZER,
};

/* atomic: this process is a child that forked from one with logs, whose
 * thread of the writes did not come along, and whose locks may be held */
static bool forked_child;

/*
 * file names, rotation and expiry
 */

/* time part of a file name: YYYYMMDD[HH[MM]], return its length */
static size_t tm_stamp(char *str, size_t size, int type, const struct tm *t)
{
    int n = 0;
    switch (type) {
    case NW_LOG_SHIFT_BY_MIN:
        n = snprintf(str, size, "%04d%02d%02d%02d%02d",
                t->tm_year + 1900, t->tm_mon + 1, t->tm_mday, t->tm_hour, t->tm_min);
        break;
    case NW_LOG_SHIFT_BY_HOUR:
        n = snprintf(str, size, "%04d%02d%02d%02d", t->tm_year + 1900, t->tm_mon + 1, t->tm_mday, t->tm_hour);
        break;
    case NW_LOG_SHIFT_BY_DAY:
        n = snprintf(str, size, "%04d%02d%02d", t->tm_year + 1900, t->tm_mon + 1, t->tm_mday);
        break;
    default:
        str[0] = 0;
        break;
    }
    return n;
}

/* .YYYYMMDD.log, or .log by size */
static void log_suffix(char *str, size_t size, int type, time_t sec)
{
    size_t n = 0;
    if (type != NW_LOG_SHIFT_BY_SIZE) {
        struct tm t;
        localtime_r(&sec, &t);
        str[0] = '.';
        n = 1 + tm_stamp(str + 1, size - 1, type, &t);
    }
    snprintf(str + n, size - n, ".log");
}

/* the file of a rotation: name, name.1, name.2 ... */
static void shift_path(const char *name, char *path, size_t size, int index)
{
    if (index)
        snprintf(path, size, "%s.%d", name, index);
    else
        snprintf(path, size, "%s", name);
}

static int inner_shift_log(nw_log *log)
{
    if (log->max_file_count == 1)
        return unlink(log->name);

    char path[PATH_MAX];
    char new_path[PATH_MAX];
    int num = 0;
    if (log->max_file_count == 0) {
        for (int i = 0; ; ++i) {
            shift_path(log->name, path, sizeof(path), i);
            if (access(path, F_OK) != 0)
                break;
            ++num;
        }
    } else {
        num = log->max_file_count - 1;
    }
    /* stop at the first failure: if file i is not moved away, moving file
     * i - 1 would replace it */
    for (int i = num - 1; i >= 0; --i) {
        shift_path(log->name, path, sizeof(path), i);
        if (access(path, F_OK) == 0) {
            shift_path(log->name, new_path, sizeof(new_path), i + 1);
            if (rename(path, new_path) < 0)
                return -1;
        }
    }
    return 0;
}

/* a file that is full goes on in a new one. another log, maybe of another
 * process, may write the same file and rotate it at the same time: lock
 * it, and rotate only if it is still the file at this path, still full */
static void shift_log(nw_log *log)
{
    if (log->max_file_size == 0)
        return;
    struct stat fs;
    if (stat(log->name, &fs) < 0 || fs.st_size <= 0 || (uint64_t)fs.st_size < log->max_file_size)
        return;

    int fd = open(log->name, O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd < 0) {
        if (errno != ENOENT)
            __atomic_add_fetch(&log->shift_fails, 1, __ATOMIC_RELAXED);
        return;
    }
    int ret;
    do {
        ret = flock(fd, LOCK_EX);
    } while (ret < 0 && errno == EINTR);
    if (ret < 0) {
        __atomic_add_fetch(&log->shift_fails, 1, __ATOMIC_RELAXED);
        close(fd);
        return;
    }
    struct stat fs_fd;
    if (fstat(fd, &fs_fd) == 0 && stat(log->name, &fs) == 0 && fs_fd.st_dev == fs.st_dev &&
            fs_fd.st_ino == fs.st_ino && (uint64_t)fs.st_size >= log->max_file_size) {
        if (inner_shift_log(log) < 0)
            __atomic_add_fetch(&log->shift_fails, 1, __ATOMIC_RELAXED);
    }
    close(fd);
}

/* remove every file of this log whose time is not later than expire:
 * prefix.YYYYMMDD[HH[MM]].log[.index], in the directory of the log */
static void inner_unlink_expire(nw_log *log, const char *expire, size_t stamp_len)
{
    char dir[PATH_MAX];
    const char *prefix = strrchr(log->base_name, '/');
    if (prefix) {
        size_t dir_len = prefix - log->base_name + 1;
        if (dir_len >= sizeof(dir))
            return;
        memcpy(dir, log->base_name, dir_len);
        dir[dir_len] = 0;
        prefix += 1;
    } else {
        strcpy(dir, "./");
        prefix = log->base_name;
    }
    size_t prefix_len = strlen(prefix);

    DIR *dp = opendir(dir);
    if (dp == NULL)
        return;
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        const char *s = ent->d_name;
        if (strncmp(s, prefix, prefix_len) != 0 || s[prefix_len] != '.')
            continue;
        const char *stamp = s + prefix_len + 1;
        size_t i = 0;
        while (i < stamp_len && isdigit((unsigned char)stamp[i]))
            ++i;
        if (i != stamp_len)
            continue;
        const char *tail = stamp + stamp_len;
        if (strncmp(tail, ".log", 4) != 0)
            continue;
        tail += 4;
        if (*tail) {
            if (*tail != '.' || !isdigit((unsigned char)tail[1]))
                continue;
            for (tail += 1; isdigit((unsigned char)*tail); ++tail)
                ;
            if (*tail)
                continue;
        }
        if (strncmp(stamp, expire, stamp_len) > 0)
            continue;
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s%s", dir, s) < (int)sizeof(path))
            unlink(path);
    }
    closedir(dp);
}

/* keep minutes, hours or days ago by calendar, not by seconds: a day of
 * daylight saving time has 23 or 25 hours. at most once a second, and the
 * directory only when the time of expiry moves on */
static void unlink_expire(nw_log *log, time_t now)
{
    if (log->shift == NW_LOG_SHIFT_BY_SIZE || log->keep <= 0 || now == log->last_unlink)
        return;
    log->last_unlink = now;

    struct tm t;
    localtime_r(&now, &t);
    char current[sizeof(log->last_expire)];
    tm_stamp(current, sizeof(current), log->shift, &t);
    switch (log->shift) {
    case NW_LOG_SHIFT_BY_MIN:
        t.tm_min -= log->keep;
        break;
    case NW_LOG_SHIFT_BY_HOUR:
        t.tm_hour -= log->keep;
        break;
    default:
        t.tm_mday -= log->keep;
        break;
    }
    /* only the fields normalized: still a local calendar time */
    time_t expire_time = timegm(&t);
    gmtime_r(&expire_time, &t);
    char expire[sizeof(log->last_expire)];
    size_t stamp_len = tm_stamp(expire, sizeof(expire), log->shift, &t);

    /* never the file of now */
    if (strcmp(expire, current) >= 0 || strcmp(expire, log->last_expire) == 0)
        return;
    strcpy(log->last_expire, expire);
    inner_unlink_expire(log, expire, stamp_len);
}

static ssize_t write_in_full(int fd, const void *buf, size_t size)
{
    const char *p = buf;
    size_t left = size;
    while (left > 0) {
        ssize_t n = write(fd, p, left);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n < 0)
            return -1;
        if (n == 0) {
            errno = ENOSPC;
            return -1;
        }
        left -= n;
        p += n;
    }
    return size;
}

/* to the end of the file of now: one write in append mode, so that the
 * lines of other writers of the file are not mixed in */
static void append(nw_log *log, const char *data, size_t len)
{
    if (len == 0)
        return;
    shift_log(log);
    int fd = open(log->name, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0664);
    ssize_t n = -1;
    if (fd >= 0) {
        n = write_in_full(fd, data, len);
        if (close(fd) < 0)
            n = -1;
    }
    if (n < 0)
        __atomic_add_fetch(&log->write_fails, 1, __ATOMIC_RELAXED);
}

/* "2026-12-19 12:34:56" */
static void time_str(char *str, size_t size, time_t sec)
{
    struct tm t;
    localtime_r(&sec, &t);
    strftime(str, size, "%Y-%m-%d %H:%M:%S", &t);
}

/*
 * the thread of the writes
 */

/* take the active block, and write what is in it. under list_lock, by the
 * thread of the writes (or by the one that logs, when it does not run) */
static void write_log(nw_log *log, const struct timespec *now)
{
    struct block *b = __atomic_load_n(&log->active, __ATOMIC_SEQ_CST);
    struct block *other = b == &log->blocks[0] ? &log->blocks[1] : &log->blocks[0];
    /* the other way round from nw_log_writev: switch, then wait for the
     * threads that took a place before the switch. one of the two sees the
     * other, so nothing is copied into a block that is being written */
    __atomic_store_n(&log->active, other, __ATOMIC_SEQ_CST);
    for (int i = 0; __atomic_load_n(&b->writers, __ATOMIC_SEQ_CST) != 0; ++i) {
        if (i > 100)
            sched_yield();
    }
    uint64_t used = __atomic_load_n(&b->used, __ATOMIC_ACQUIRE);
    size_t len = USED_BYTES(used);
    __atomic_add_fetch(&log->lines, USED_LINES(used), __ATOMIC_RELAXED);
    __atomic_add_fetch(&log->bytes, len, __ATOMIC_RELAXED);

    /* a new minute, hour or day: what was taken before it to the old file */
    if (log->shift != NW_LOG_SHIFT_BY_SIZE && now->tv_sec != log->name_sec) {
        log->name_sec = now->tv_sec;
        char suffix[SUFFIX_MAX_LEN];
        log_suffix(suffix, sizeof(suffix), log->shift, now->tv_sec);
        char *old_suffix = log->name + strlen(log->base_name);
        if (strcmp(old_suffix, suffix) != 0) {
            append(log, b->data, len);
            len = 0;
            strcpy(old_suffix, suffix);
        }
    }
    append(log, b->data, len);
    __atomic_store_n(&b->used, 0, __ATOMIC_RELEASE);

    /* lines were dropped since the last time: say so, now that there is room */
    uint64_t dropped = __atomic_load_n(&log->dropped, __ATOMIC_RELAXED);
    if (dropped != log->dropped_told) {
        char t[32], line[160];
        time_str(t, sizeof(t), now->tv_sec);
        int n = snprintf(line, sizeof(line), "[%s.%06ld] [nw_log] %" PRIu64 " lines dropped: the buffer was full\n",
                t, now->tv_nsec / 1000, dropped - log->dropped_told);
        if (n > 0 && (size_t)n < sizeof(line))
            append(log, line, n);
        log->dropped_told = dropped;
    }
    unlink_expire(log, now->tv_sec);
}

/* all the logs, once; and nw_log_flush told when done */
static void pass(void)
{
    pthread_mutex_lock(&writer.lock);
    uint64_t pass_no = ++writer.started;
    pthread_mutex_unlock(&writer.lock);

    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    pthread_mutex_lock(&list_lock);
    for (nw_log *log = log_list; log; log = log->next)
        write_log(log, &now);
    pthread_mutex_unlock(&list_lock);

    pthread_mutex_lock(&writer.lock);
    writer.done = pass_no;
    pthread_cond_broadcast(&writer.cond);
    pthread_mutex_unlock(&writer.lock);
}

/* every 10 ms, and at the start of a minute (that of an hour or a day too),
 * so that the lines before it go to the file of the time before */
static int next_wait_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t to_minute_us = 60 * 1000000LL - ((int64_t)(now.tv_sec % 60) * 1000000 + now.tv_nsec / 1000);
    int64_t ms = (to_minute_us + 999) / 1000;
    return ms < WRITE_INTERVAL_MS ? (int)ms : WRITE_INTERVAL_MS;
}

static void *writer_main(void *arg)
{
    pthread_setname_np(pthread_self(), "nw_log");
    struct pollfd pfd = { .fd = writer.efd, .events = POLLIN };
    while (!__atomic_load_n(&writer.stopping, __ATOMIC_ACQUIRE)) {
        if (poll(&pfd, 1, next_wait_ms()) > 0) {
            uint64_t count;
            if (read(writer.efd, &count, sizeof(count)) < 0)
                count = 0;
        }
        pass();
    }
    /* what was logged before the stop */
    pass();
    return NULL;
}

static void wake_writer(void)
{
    if (writer.efd >= 0) {
        uint64_t one = 1;
        if (write(writer.efd, &one, sizeof(one)) < 0)
            one = 0;
    }
}

/* at exit: the last lines written, the thread ended. lines logged later
 * (other atexit handlers, threads still running) are written at once */
static void on_exit_writer(void)
{
    if (__atomic_load_n(&forked_child, __ATOMIC_ACQUIRE) || !__atomic_load_n(&writer.running, __ATOMIC_ACQUIRE))
        return;
    __atomic_store_n(&writer.stopping, true, __ATOMIC_RELEASE);
    wake_writer();
    pthread_join(writer.thread, NULL);
    __atomic_store_n(&writer.running, false, __ATOMIC_RELEASE);
    pthread_mutex_lock(&writer.lock);
    pthread_cond_broadcast(&writer.cond);
    pthread_mutex_unlock(&writer.lock);
}

static void on_fork_child(void)
{
    __atomic_store_n(&forked_child, true, __ATOMIC_RELEASE);
}

/* once, at the first nw_log_create. without the thread (no eventfd, no
 * thread), the logs still work, written by the thread that logs */
static void start_writer(void)
{
    /* backtrace is in libgcc, which is loaded (with malloc) when first used:
     * now, and not in a signal handler */
    void *stack[1];
    backtrace(stack, 1);

    pthread_atfork(NULL, NULL, on_fork_child);
    atexit(on_exit_writer);

    writer.efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (writer.efd < 0)
        return;
    /* the signals are for the threads of the program, but those of a fault,
     * which go to a handler of a crash on this one if it faults */
    sigset_t old;
    nw_loop_block_signals(&old);
    int ret = pthread_create(&writer.thread, NULL, writer_main, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (ret == 0)
        __atomic_store_n(&writer.running, true, __ATOMIC_RELEASE);
}

/*
 * the threads that log
 */

/* "[2026-12-19 12:34:56.789012] [12345] ": the seconds are made once a
 * second, for each thread */
static int line_head(nw_log *log, char *buf, size_t size)
{
    static __thread time_t head_sec = -1;
    static __thread char head_time[32];
    static __thread pid_t tid;

    int n = 0;
    if (log == NULL || !log->no_timestamp) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        if (ts.tv_sec != head_sec) {
            time_str(head_time, sizeof(head_time), ts.tv_sec);
            head_sec = ts.tv_sec;
        }
        n = snprintf(buf, size, "[%s.%06ld] ", head_time, ts.tv_nsec / 1000);
    }
    if (log && log->thread_id) {
        if (tid == 0)
            tid = (pid_t)syscall(SYS_gettid);
        n += snprintf(buf + n, (size_t)n < size ? size - n : 0, "[%d] ", (int)tid);
    }
    return n;
}

/* the line without its '\n' into buf, as snprintf: the length it has, which
 * is all in buf only if less than size */
static int format_line(nw_log *log, char *buf, size_t size, int err, const char *fmt, va_list ap)
{
    int head = line_head(log, buf, size);
    /* %m: the errno of the caller */
    errno = err;
    va_list cap;
    va_copy(cap, ap);
    int n = vsnprintf((size_t)head < size ? buf + head : NULL, (size_t)head < size ? size - head : 0, fmt, cap);
    va_end(cap);
    return n < 0 ? -1 : head + n;
}

/* a place in the active block, and the line copied there; or dropped */
static int put(nw_log *log, const char *line, size_t len)
{
    struct block *b;
    for (;;) {
        b = __atomic_load_n(&log->active, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&b->writers, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&log->active, __ATOMIC_SEQ_CST) == b)
            break;
        /* switched in between: that one is being written */
        __atomic_fetch_sub(&b->writers, 1, __ATOMIC_SEQ_CST);
    }
    uint64_t used = __atomic_load_n(&b->used, __ATOMIC_RELAXED);
    do {
        if (USED_BYTES(used) + len > log->block_size) {
            __atomic_fetch_sub(&b->writers, 1, __ATOMIC_SEQ_CST);
            __atomic_add_fetch(&log->dropped, 1, __ATOMIC_RELAXED);
            return -1;
        }
    } while (!__atomic_compare_exchange_n(&b->used, &used, used + ONE_LINE + len, true, __ATOMIC_RELAXED,
                __ATOMIC_RELAXED));
    size_t at = USED_BYTES(used);
    memcpy(b->data + at, line, len);
    __atomic_fetch_sub(&b->writers, 1, __ATOMIC_SEQ_CST);

    if (!__atomic_load_n(&writer.running, __ATOMIC_ACQUIRE)) {
        /* no thread of the writes: at once, by this thread */
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        pthread_mutex_lock(&list_lock);
        write_log(log, &now);
        pthread_mutex_unlock(&list_lock);
    } else if (at < log->block_size / 2 && at + len >= log->block_size / 2) {
        /* the one that fills the first half says so, once a block */
        wake_writer();
    }
    return 0;
}

/* a line to stderr, in one write: no log yet, or a child after a fork */
static void to_stderr(int err, const char *fmt, va_list ap)
{
    char line[STACK_LINE];
    int n = format_line(NULL, line, sizeof(line) - 1, err, fmt, ap);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(line) - 1)
        n = sizeof(line) - 2;
    line[n] = '\n';
    if (write(STDERR_FILENO, line, n + 1) < 0)
        n = 0;
}

int nw_log_writev(nw_log *log, const char *fmt, va_list ap)
{
    int err = errno;
    if (log == NULL || fmt == NULL)
        return -1;
    if (__atomic_load_n(&forked_child, __ATOMIC_ACQUIRE)) {
        to_stderr(err, fmt, ap);
        errno = err;
        return 0;
    }

    char stack[STACK_LINE];
    char *line = stack;
    int len = format_line(log, stack, sizeof(stack), err, fmt, ap);
    if (len < 0) {
        errno = err;
        return -1;
    }
    /* the most a line may have, its '\n' left out */
    size_t max = log->line_max - 1;
    size_t n = (size_t)len;
    if (n >= sizeof(stack)) {
        /* too big for the stack: on the heap, cut at max */
        if (n > max)
            n = max;
        line = malloc(n + 2);
        if (line == NULL) {
            __atomic_add_fetch(&log->dropped, 1, __ATOMIC_RELAXED);
            errno = err;
            return -1;
        }
        format_line(log, line, n + 1, err, fmt, ap);
        if ((size_t)len > max)
            memcpy(line + n - 3, "...", 3);
    }
    line[n] = '\n';
    int ret = put(log, line, n + 1);
    if (line != stack)
        free(line);
    errno = err;
    return ret;
}

int nw_log_write(nw_log *log, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int ret = nw_log_writev(log, fmt, ap);
    va_end(ap);
    return ret;
}

static void line_v(const char *fmt, va_list ap)
{
    nw_log *log = __atomic_load_n(&nw_log_default, __ATOMIC_ACQUIRE);
    if (log && !__atomic_load_n(&forked_child, __ATOMIC_ACQUIRE)) {
        nw_log_writev(log, fmt, ap);
    } else {
        int err = errno;
        to_stderr(err, fmt, ap);
        errno = err;
    }
}

void nw_log_line(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    line_v(fmt, ap);
    va_end(ap);
}

void nw_log_fatal(const char *fmt, ...)
{
    int err = errno;
    va_list ap;
    va_start(ap, fmt);
    line_v(fmt, ap);
    va_end(ap);
    if (nw_log_on_fatal) {
        char msg[FATAL_MSG_MAX_LEN];
        errno = err;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        nw_log_on_fatal("%s", msg);
    }
    errno = err;
}

/*
 * create, flush, release
 */

static void log_free(nw_log *log)
{
    free(log->blocks[0].data);
    free(log->blocks[1].data);
    free(log->base_name);
    free(log->name);
    free(log);
}

nw_log *nw_log_create(nw_log_cfg *cfg)
{
    if (cfg->path == NULL || cfg->path[0] == 0 || cfg->shift < NW_LOG_SHIFT_BY_SIZE ||
            cfg->shift > NW_LOG_SHIFT_BY_DAY || (cfg->shift == NW_LOG_SHIFT_BY_SIZE && cfg->max_file_size == 0) ||
            cfg->max_file_count < 0 || cfg->keep < 0)
        return NULL;
    if (__atomic_load_n(&forked_child, __ATOMIC_ACQUIRE))
        return NULL;

    nw_log *log = calloc(1, sizeof(nw_log));
    if (log == NULL)
        return NULL;
    log->shift = cfg->shift;
    log->max_file_size = cfg->max_file_size;
    log->max_file_count = cfg->max_file_count;
    log->keep = cfg->keep;
    log->no_timestamp = cfg->no_timestamp;
    log->thread_id = cfg->thread_id;
    size_t buffer = cfg->buffer_size ? cfg->buffer_size : DEFAULT_BUFFER;
    if (buffer < MIN_BUFFER)
        buffer = MIN_BUFFER;
    if (buffer > MAX_BUFFER)
        buffer = MAX_BUFFER;
    log->block_size = buffer / 2;
    log->line_max = log->block_size < LINE_MAX_SIZE ? log->block_size : LINE_MAX_SIZE;
    log->base_name = strdup(cfg->path);
    log->name = malloc(strlen(cfg->path) + SUFFIX_MAX_LEN);
    log->blocks[0].data = malloc(log->block_size);
    log->blocks[1].data = malloc(log->block_size);
    if (log->base_name == NULL || log->name == NULL || log->blocks[0].data == NULL || log->blocks[1].data == NULL) {
        log_free(log);
        return NULL;
    }
    log->active = &log->blocks[0];

    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    char suffix[SUFFIX_MAX_LEN];
    log_suffix(suffix, sizeof(suffix), log->shift, now.tv_sec);
    sprintf(log->name, "%s%s", log->base_name, suffix);
    log->name_sec = now.tv_sec;
    int fd = open(log->name, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0664);
    if (fd < 0) {
        log_free(log);
        return NULL;
    }
    close(fd);

    pthread_once(&writer.once, start_writer);
    pthread_mutex_lock(&list_lock);
    log->next = log_list;
    log_list = log;
    pthread_mutex_unlock(&list_lock);
    return log;
}

void nw_log_flush(nw_log *log)
{
    if (__atomic_load_n(&forked_child, __ATOMIC_ACQUIRE))
        return;
    if (!__atomic_load_n(&writer.running, __ATOMIC_ACQUIRE)) {
        pass();
        return;
    }
    /* a pass that starts after this call: one that runs now may have taken
     * its blocks before the last lines */
    pthread_mutex_lock(&writer.lock);
    uint64_t want = writer.started + 1;
    wake_writer();
    while (writer.done < want && __atomic_load_n(&writer.running, __ATOMIC_ACQUIRE))
        pthread_cond_wait(&writer.cond, &writer.lock);
    pthread_mutex_unlock(&writer.lock);
    if (!__atomic_load_n(&writer.running, __ATOMIC_ACQUIRE))
        pass();
}

void nw_log_release(nw_log *log)
{
    if (log == NULL || __atomic_load_n(&forked_child, __ATOMIC_ACQUIRE))
        return;
    nw_log *expected = log;
    __atomic_compare_exchange_n(&nw_log_default, &expected, NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);

    pthread_mutex_lock(&list_lock);
    for (nw_log **p = &log_list; *p; p = &(*p)->next) {
        if (*p == log) {
            *p = log->next;
            break;
        }
    }
    /* out of the list, so the thread of the writes can't see it: what is
     * left, by this thread */
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    write_log(log, &now);
    pthread_mutex_unlock(&list_lock);
    log_free(log);
}

void nw_log_get_stats(nw_log *log, nw_log_stats *stats)
{
    stats->lines = __atomic_load_n(&log->lines, __ATOMIC_RELAXED);
    stats->bytes = __atomic_load_n(&log->bytes, __ATOMIC_RELAXED);
    stats->dropped = __atomic_load_n(&log->dropped, __ATOMIC_RELAXED);
    stats->write_fails = __atomic_load_n(&log->write_fails, __ATOMIC_RELAXED);
    stats->shift_fails = __atomic_load_n(&log->shift_fails, __ATOMIC_RELAXED);
}

/*
 * crashes
 */

void nw_log_flush_all_signal(void)
{
    /* no lock, nothing changed: open, write and close only */
    for (nw_log *log = log_list; log; log = log->next) {
        for (int i = 0; i < 2; ++i) {
            struct block *b = &log->blocks[i];
            size_t len = USED_BYTES(__atomic_load_n(&b->used, __ATOMIC_ACQUIRE));
            if (len > log->block_size)
                len = log->block_size;
            if (len == 0)
                continue;
            int fd = open(log->name, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0664);
            if (fd < 0)
                continue;
            write_in_full(fd, b->data, len);
            close(fd);
        }
    }
}

void nw_log_backtrace(nw_log *log)
{
    void *stack[64];
    int size = backtrace(stack, 64);
    char **symbols = backtrace_symbols(stack, size);
    if (symbols == NULL)
        return;
    nw_log_write(log, "==========backtrace=start==========");
    for (int i = 1; i < size; ++i)
        nw_log_write(log, "%2d %s", i - 1, symbols[i]);
    nw_log_write(log, "===========backtrace=end===========");
    free(symbols);
}

void nw_log_backtrace_signal(nw_log *log)
{
    static const char head[] = "==========crash backtrace==========\n";
    void *stack[64];
    int size = backtrace(stack, 64);
    int fd = -1;
    if (log)
        fd = open(log->name, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0664);
    if (fd < 0)
        fd = STDERR_FILENO;
    write_in_full(fd, head, sizeof(head) - 1);
    backtrace_symbols_fd(stack, size, fd);
    if (fd != STDERR_FILENO)
        close(fd);
}

/*
 * levels
 */

int nw_log_read_flag(const char *str)
{
    static const char *const names[] = { "fatal", "error", "warn", "info", "notice", "debug", "trace",
        "user1", "user2" };
    if (str == NULL)
        return 0;
    int flag = 0;
    const char *p = str;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == ','))
            ++p;
        const char *start = p;
        while (*p && !isspace((unsigned char)*p) && *p != ',')
            ++p;
        size_t len = p - start;
        for (size_t i = 0; len && i < sizeof(names) / sizeof(names[0]); ++i) {
            if (strlen(names[i]) == len && strncasecmp(start, names[i], len) == 0)
                flag |= 1 << i;
        }
    }
    return flag;
}

/* compare and swap: when several threads change the level at once, each
 * call still moves it one level */
void nw_log_level_up(void)
{
    int flag = __atomic_load_n(&nw_log_flag, __ATOMIC_RELAXED);
    for (;;) {
        int i = 0;
        while (i <= 8 && (flag & (1 << i)))
            ++i;
        if (i > 8)
            return;
        if (__atomic_compare_exchange_n(&nw_log_flag, &flag, flag | (1 << i), false, __ATOMIC_RELAXED,
                    __ATOMIC_RELAXED))
            return;
    }
}

void nw_log_level_down(void)
{
    int flag = __atomic_load_n(&nw_log_flag, __ATOMIC_RELAXED);
    for (;;) {
        int i = 8;
        while (i >= 0 && !(flag & (1 << i)))
            --i;
        if (i < 0)
            return;
        if (__atomic_compare_exchange_n(&nw_log_flag, &flag, flag & ~(1 << i), false, __ATOMIC_RELAXED,
                    __ATOMIC_RELAXED))
            return;
    }
}
