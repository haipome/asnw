/*
 * nw_log_catch_crashes, each case in a child that logs a line, which stays
 * in the buffer, then crashes:
 *
 * - a fault on the main thread and on a thread of nw_exe: the process
 *   ends by the signal, the line and the stack are in the log;
 * - a signal sent with kill, no fault to come again: the process ends by
 *   it all the same, it does not go on;
 * - two threads: the first, in its handler (on_crash), wakes the second,
 *   which faults too, or aborts, and waits a little. the second waits for
 *   the first: the process ends by the signal of the first, with its line
 *   and stack;
 * - the first stuck in its handler: the second ends the process, by its
 *   own signal, after NW_LOG_CRASH_WAIT_TIMEOUT seconds;
 * - a fault after the log was released: the stack goes to stderr, and to
 *   no file. regression (fixed): it went to the file whose name was in the
 *   memory of the log, which may have been given to somebody else by then.
 *
 * Regression (fixed): with SA_RESETHAND, the default action of SIGSEGV
 * came back to the whole process as the first thread came into the
 * handler, and the same fault on the second ended the process at once,
 * before the first had written; a handler that raised at once on the
 * second thread did so for any signal (the abort case).
 *
 * skipped under ASan, TSan and valgrind, which take the faults themselves.
 */
# include <sys/wait.h>
# include <sys/resource.h>
# include <time.h>
# include "common.h"
# include "nw_exe.h"
# include "nw_log.h"

/* how the child crashes */
enum {
    FAULT_MAIN = 1,
    FAULT_EXE,
    SENT_BY_KILL,
    TWO_FAULTS,
    TWO_ABORT,
    TWO_STUCK,
    AFTER_RELEASE,
};

/* not known to be NULL, so the store is made */
static int *volatile nowhere;
static char dir[] = "/tmp/t_log_crash_XXXXXX";
/* the second thread waits on it, the first wakes it from its handler */
static int wake_fds[2];
static int stuck;

static void fault(void)
{
    *nowhere = 1;
}

/* 'f': a fault now; 'w' or 'a': once woken, a fault or an abort */
static void on_task(nw_exe *exe, void *data, size_t size)
{
    char what = *(char *)data;
    if (what != 'f') {
        char c;
        ssize_t r = read(wake_fds[0], &c, 1);
        (void)r;
    }
    if (what == 'a')
        abort();
    fault();
}

/* in the handler of the first: wake the second, give it time to crash too */
static void on_crash(int signum)
{
    ssize_t r = write(wake_fds[1], "x", 1);
    (void)r;
    if (stuck) {
        for (;;)
            pause();
    }
    struct timespec left = { 0, 300 * 1000000L };
    while (nanosleep(&left, &left) < 0)
        ;
}

static nw_exe *exe_with(char what)
{
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_task = on_task;
    nw_exe *exe = nw_exe_create(NULL, &type, NULL);
    if (exe == NULL || nw_exe_add(exe, &what, 1) != 0)
        _exit(2);
    return exe;
}

static void child(int how, const char *name)
{
    nw_log_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    char path[128];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    cfg.path = path;
    /* by size, far more than it writes: one file, <path>.log */
    cfg.rotate = NW_LOG_ROTATE_BY_SIZE;
    cfg.max_file_size = 1 << 30;
    nw_log_default = nw_log_create(&cfg);
    if (nw_log_default == NULL)
        _exit(2);
    if (nw_log_catch_crashes(nw_log_default, on_crash) < 0)
        _exit(2);
    /* a pipe of its own: what the handler of an earlier child wrote stays
     * in the one of the parent */
    if (pipe(wake_fds) < 0)
        _exit(2);
    log_error("the line before the crash");
    switch (how) {
    case FAULT_MAIN:
        fault();
        break;
    case FAULT_EXE:
        exe_with('f');
        break;
    case SENT_BY_KILL:
        kill(getpid(), SIGSEGV);
        /* the handler returned: no fault comes again, the raise ends it */
        break;
    case TWO_FAULTS:
        exe_with('w');          /* waits to be woken */
        exe_with('f');
        break;
    case TWO_ABORT:
    case TWO_STUCK:
        stuck = how == TWO_STUCK;
        exe_with('a');
        exe_with('f');
        break;
    case AFTER_RELEASE:
        nw_log_release(nw_log_default);
        /* the memory of the log, for others */
        for (int i = 0; i < 8; ++i) {
            char *reused = malloc(strlen(path) + 32);
            snprintf(reused, strlen(path) + 32, "%s/somebody_else", dir);
        }
        fault();
        break;
    default:
        break;
    }
    /* the crash ends the process; this is only a bound */
    sleep(20);
    _exit(3);
}

static char *log_of(const char *name)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/%s.log", dir, name);
    int fd = open(path, O_RDONLY);
    static char text[1 << 16];
    text[0] = '\0';
    if (fd < 0)
        return text;
    ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    text[n > 0 ? n : 0] = '\0';
    return text;
}

/* the child ends by signal end, after about seconds, with the stack in the
 * log or not */
static void check(int how, const char *name, int end, int stack, int seconds)
{
    time_t start = time(NULL);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0)
        child(how, name);
    int status;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    long took = (long)(time(NULL) - start);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != end)
        fprintf(stderr, "%s: status %#x, signal %d expected\n", name, status, end);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == end);
    const char *text = log_of(name);
    CHECK(strstr(text, "the line before the crash") != NULL);
    CHECK((strstr(text, "crash backtrace") != NULL) == stack);
    CHECK(took >= seconds - 1 && took <= seconds + 3);
}

int main(void)
{
# if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    fprintf(stderr, "skipped under a sanitizer\n");
    return 0;
# endif
    const char *preload = getenv("LD_PRELOAD");
    if (preload && strstr(preload, "vgpreload")) {
        fprintf(stderr, "skipped under valgrind\n");
        return 0;
    }
    /* no core files of the crashes of the test */
    struct rlimit no_core = { 0, 0 };
    setrlimit(RLIMIT_CORE, &no_core);
    CHECK(mkdtemp(dir) != NULL);
    check(FAULT_MAIN, "fault_main", SIGSEGV, 1, 0);
    check(FAULT_EXE, "fault_exe", SIGSEGV, 1, 0);
    check(SENT_BY_KILL, "sent_by_kill", SIGSEGV, 1, 0);
    check(TWO_FAULTS, "two_faults", SIGSEGV, 1, 0);
    check(TWO_ABORT, "two_abort", SIGSEGV, 1, 0);
    check(TWO_STUCK, "two_stuck", SIGABRT, 0, NW_LOG_CRASH_WAIT_TIMEOUT);
    check(AFTER_RELEASE, "after_release", SIGSEGV, 0, 0);
    char other[128];
    snprintf(other, sizeof(other), "%s/somebody_else", dir);
    CHECK_EQ(access(other, F_OK), -1);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    CHECK_EQ(system(cmd), 0);
    return 0;
}
