/*
 * A log for programs of many threads: a line costs the thread that logs it
 * no lock and no system call, and a thread of its own writes the files.
 */

# ifndef _NW_LOG_H_
# define _NW_LOG_H_

# include <stdint.h>
# include <stddef.h>
# include <stdarg.h>
# include <stdbool.h>

# ifdef __cplusplus
extern "C" {
# endif

/*
 * a thread that logs formats the line on its own stack and copies it into
 * the buffer of the log, a place taken with one compare and swap, as
 * nw_exe takes a task: no lock, nothing that waits for the disk. one
 * thread for the process, started by the first nw_log_create, writes the
 * buffers of all the logs to their files every 10 ms, sooner when one is
 * half full, and rotates and expires the files there.
 *
 *   nw_log_create        a log, and the thread of the writes the first time
 *   log_error ...        a line to nw_log_default, of the levels in nw_log_levels
 *   nw_log_write         a line to a log of yours
 *   nw_log_flush         wait until what was logged is written, in all the logs
 *   nw_log_release       write what is left, and free the log
 *
 * a buffer that is full drops the line, counted and told in the file once
 * there is room again: a thread that logs never waits. the buffer is 8 MB
 * by default, allocated by nw_log_create for each log, in two halves: one
 * is filled while the other is written, a half the lines of 10 ms.
 *
 * a line takes 1 KB of the stack of the thread that logs it, a longer one
 * is formatted again on the heap: mind it on a small stack (a coroutine).
 *
 * not in a signal handler, a short line neither: a line is formatted with
 * vsnprintf, which may allocate, and the time of the line takes the lock
 * of localtime_r once a second. there, only the levels may be changed, and
 * the functions that end in _signal are for a handler of a crash. for a
 * signal to log on, watch it with nw_loop_signal: its callback runs in the
 * loop, not in the handler, and may log as any other:
 *
 *   static void on_sigusr1(int signum, void *privdata)
 *   {
 *       nw_log_level_up();
 *       log_info("levels now %#x", nw_log_levels);
 *   }
 *
 *   nw_loop_signal(SIGUSR1, on_sigusr1, NULL);
 *
 * create the logs after any fork: the thread does not go on in a child,
 * so a child of a process with logs is not to use them, nor to create
 * one. that is not checked: its lines would wait for a write that never
 * comes. it may exit, and exec.
 *
 * the files: a line is "[2026-12-19 12:34:56.789012] [error]main.c:42(f): msg",
 * with the thread id after the time if asked for. by size: app.log,
 * app.log.1 ...; by time: app.20261219.log (day), app.2026121912.log
 * (hour), app.202612191234.log (minute), and app.20261219.log.1 ... once
 * one is over max_file_size. several logs, of one process or of several, may
 * write one file: every write is one write(2) in append mode, and a
 * rotation by size takes a flock. a line logged within a few milliseconds
 * of a new minute, hour or day may be in the file of the other.
 *
 * on a crash, what the buffers hold is written out, and the stack after
 * it: call nw_log_catch_crashes once the logs are created, see below.
 */

enum {
    NW_LOG_ROTATE_BY_SIZE = 1,
    NW_LOG_ROTATE_BY_MINUTE,
    NW_LOG_ROTATE_BY_HOUR,
    NW_LOG_ROTATE_BY_DAY,
};

typedef struct nw_log_cfg {
    /* must: the start of the name of the files, "logs/app" */
    const char *path;
    /* must: when a new file starts, NW_LOG_ROTATE_BY_... */
    int rotate;
    /* a file that reaches it in bytes goes on in a new one, 0 for no limit.
     * must with NW_LOG_ROTATE_BY_SIZE */
    size_t max_file_size;
    /* the files of a rotation by size that are kept, 0 for all; with a
     * rotation by time, in each minute, hour or day: app.20261219.log is
     * the newest, then .1, .2 ... */
    int max_file_count;
    /* the minutes, hours or days of files that are kept, by calendar, 0
     * for all of them; the file of now is never removed */
    int keep;
    /* bytes of the buffer, 0 for 8 MB; at least 64 KB */
    size_t buffer_size;
    /* the lines as they are, no time in front */
    bool no_timestamp;
    /* the id of the thread (gettid) after the time */
    bool thread_id;
} nw_log_cfg;

typedef struct nw_log nw_log;

/* create a log, and start the thread of the writes the first time. cfg is
 * copied. the file is opened once here, to know that it can be. return
 * NULL with a bad cfg, a file that can't be opened, or if memory runs out */
nw_log *nw_log_create(nw_log_cfg *cfg);

/* a line, '\n' added; errno is left as it was, and %m is the errno of the
 * caller. any thread. return 0, or -1 if the line was dropped. a line is
 * cut at 64 KB (or at the half of a smaller buffer), and ends with "..." */
int nw_log_write(nw_log *log, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int nw_log_writev(nw_log *log, const char *fmt, va_list ap) __attribute__((format(printf, 2, 0)));

/* wait until the lines logged before it, to any log, are written (handed
 * to the kernel) */
void nw_log_flush(void);

/* write what is left and free the log; nw_log_default becomes NULL if it
 * was this one. no thread may log to it any more: release nw_log_default
 * once the threads that use the macros are done, as one of them may have
 * read it just before */
void nw_log_release(nw_log *log);

/* a thread that crashes while another is in the handler waits this many
 * seconds at most for that one to end the process (nw_log_catch_crashes) */
# define NW_LOG_CRASH_WAIT_TIMEOUT  5

/*
 * catch the signals of a crash: SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT,
 * SIGTRAP and SIGSYS, which the threads of the library keep open so that
 * the handler runs on the thread that crashed. call it once, after the
 * logs are created. the handler writes what the buffers of all the logs
 * hold (nw_log_flush_all_signal), a line "crash: SIGSEGV (11)" to stderr
 * and the stack of the thread to log (to stderr if log is NULL), then
 * raises the signal again with its default action: the process ends as it
 * would have, with a core dump if the system makes one and the signal as
 * its cause, a signal sent with kill as well as a fault.
 *
 * when several threads crash at once (shared data gone bad), the first
 * writes and ends the process; the others wait for it in the handler, so
 * as not to end it before the first has written, at most
 * NW_LOG_CRASH_WAIT_TIMEOUT seconds in case the first is stuck. not
 * SA_RESETHAND, which gives the default action back to the whole process
 * at once. a fault inside the handler ends the process at once. a stack
 * overflow is not caught: the handler would need a stack of its own
 * (sigaltstack) on every thread.
 *
 * a thread that blocks the signals of a fault is not caught either: the
 * kernel ends the process at once when such a thread faults, and nothing
 * is written. the threads of the library keep them open, but librdkafka
 * (as_kafka) blocks all signals in its threads.
 *
 * not under a sanitizer: the handler takes the place of the one of ASan,
 * whose report of the fault is then lost.
 *
 * SIGPIPE is not blocked in the handler: with stderr a pipe whose reader is
 * gone, the line to stderr raises it, and it ends the process there, before
 * the stack is written and with SIGPIPE as its cause. a server whose stderr
 * goes to a pipe ignores SIGPIPE (signal(SIGPIPE, SIG_IGN) at the start):
 * the write then fails, and the handler goes on.
 *
 * on_crash (NULL for none) is called first, by the first thread, in the
 * handler: only what is safe there (write, not printf nor malloc).
 * return 0, or -1 if a handler can't be set
 */
int nw_log_catch_crashes(nw_log *log, void (*on_crash)(int signum));

/*
 * in a signal handler of a crash: write what is in the buffers of all the
 * logs, with open, write and close only, no lock. nw_log_catch_crashes
 * calls it; for a handler of one's own. best effort: a line that
 * another thread is copying at that moment may be cut, and lines that the
 * thread of the writes is writing may be written twice.
 */
void nw_log_flush_all_signal(void);

/* the stack of the calling thread, a line a frame */
void nw_log_backtrace(nw_log *log);

/* in a signal handler of a crash, after nw_log_flush_all_signal: the stack
 * to the file of log, or to stderr if log is NULL. best effort, as
 * backtrace is not async-signal-safe by the standard (libgcc is loaded in
 * advance, so nothing is allocated) */
void nw_log_backtrace_signal(nw_log *log);

/*
 * the macros
 */

enum {
    NW_LOG_FATAL  = 0x1,
    NW_LOG_ERROR  = 0x2,
    NW_LOG_WARN   = 0x4,
    NW_LOG_INFO   = 0x8,
    NW_LOG_NOTICE = 0x10,
    NW_LOG_DEBUG  = 0x20,
    NW_LOG_TRACE  = 0x40,
    NW_LOG_USER1  = 0x80,
    NW_LOG_USER2  = 0x100,
};

/* the log of the macros; NULL: they write to stderr, a line cut at 1 KB */
extern nw_log *nw_log_default;
/* the levels of the macros, NW_LOG_FATAL | NW_LOG_ERROR ...; fatal,
 * error, warn and info by default. it may be changed at any time, by any
 * thread, a signal handler too (nw_log_level_up, say; see above for one
 * that logs) */
extern int nw_log_levels;

/* "fatal, error, info": the levels named, any case, by commas or spaces */
int nw_log_parse_levels(const char *str);
/* one level more (the next one off) or one less (the last one on) */
void nw_log_level_up(void);
void nw_log_level_down(void);

/* called by log_fatal after the line is logged, as on_fatal("%s", message),
 * the message cut at 4 KB; on the thread that logged it, so an alert is to
 * be sent without waiting for it */
typedef int (*nw_log_on_fatal_cb)(const char *fmt, ...);
extern nw_log_on_fatal_cb nw_log_on_fatal;

/* what the macros call */
void nw_log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void nw_log_fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

# define nw_log_on(level) (__atomic_load_n(&nw_log_levels, __ATOMIC_RELAXED) & (level))

/* names that another header may have too: these are the ones, whatever
 * came before */
# undef loga
# define loga(fmt, args...) nw_log_line(fmt, ##args)

# undef log_vip
# define log_vip(fmt, args...) do { \
    loga("[vip]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
} while (0)

# undef log_fatal
# define log_fatal(fmt, args...) do { \
    if (nw_log_on(NW_LOG_FATAL)) \
        nw_log_fatal("[fatal]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
} while (0)

# undef log_error
# define log_error(fmt, args...) do { \
    if (nw_log_on(NW_LOG_ERROR)) \
        loga("[error]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
} while (0)

# undef log_warn
# define log_warn(fmt, args...) do { \
    if (nw_log_on(NW_LOG_WARN)) \
        loga("[warn]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
} while (0)

# undef log_info
# define log_info(fmt, args...) do { \
    if (nw_log_on(NW_LOG_INFO)) \
        loga("[info]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
} while (0)

# undef log_notice
# define log_notice(fmt, args...) do { \
    if (nw_log_on(NW_LOG_NOTICE)) \
        loga("[notice]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
} while (0)

# undef log_debug
# define log_debug(fmt, args...) do { \
    if (nw_log_on(NW_LOG_DEBUG)) \
        loga("[debug]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
} while (0)

# undef log_trace
# define log_trace(fmt, args...) do { \
    if (nw_log_on(NW_LOG_TRACE)) \
        loga("[trace]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
} while (0)

# undef log_user1
# define log_user1(fmt, args...) do { \
    if (nw_log_on(NW_LOG_USER1)) \
        loga("[user1]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
} while (0)

# undef log_user2
# define log_user2(fmt, args...) do { \
    if (nw_log_on(NW_LOG_USER2)) \
        loga("[user2]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
} while (0)

/* a fatal line (on_fatal too), and the stack after it */
# undef log_exception
# define log_exception(fmt, args...) do { \
    if (nw_log_on(NW_LOG_FATAL)) { \
        nw_log_fatal("[fatal]%s:%i(%s): " fmt, __FILE__, __LINE__, __func__, ##args); \
        if (nw_log_default) \
            nw_log_backtrace(nw_log_default); \
    } \
} while (0)

# ifdef __cplusplus
}
# endif

# endif
