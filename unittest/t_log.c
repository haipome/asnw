/* asnw/nw_log: lines, levels, many threads at once, a buffer that is full,
 * long lines, rotation and expiry, release, exit, a crash, a child's exit */
# include <pthread.h>
# include <sys/stat.h>
# include <time.h>
# include "common.h"
/* a header before it with macros of the same names: nw_log.h takes them over */
# define log_error(fmt, args...) this_is_not_it
# define loga(fmt, args...) this_is_not_it
# include "nw_log.h"

static char dir[64];

/* the whole file, '\0' at its end; NULL if it is not there */
static char *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *data = malloc(n + 1);
    CHECK(data != NULL);
    CHECK_EQ(fread(data, 1, n, f), n);
    data[n] = 0;
    fclose(f);
    if (size)
        *size = n;
    return data;
}

static bool exists(const char *path)
{
    return access(path, F_OK) == 0;
}

static int count_lines(const char *data)
{
    int n = 0;
    for (const char *p = data; *p; ++p)
        n += *p == '\n';
    return n;
}

/* dir/name.YYYYMMDD.log of now */
static void day_file(char *path, size_t size, const char *name, time_t sec)
{
    struct tm t;
    localtime_r(&sec, &t);
    snprintf(path, size, "%s/%s.%04d%02d%02d.log", dir, name, t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
}

static nw_log *create(const char *name, int rotate, size_t buffer_size)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    nw_log_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.path = path;
    cfg.rotate = rotate;
    cfg.buffer_size = buffer_size;
    nw_log *log = nw_log_create(&cfg);
    CHECK(log != NULL);
    return log;
}

/*
 * in children, before this process has a log of its own
 */

static void crash_handler(int signo)
{
    nw_log_flush_all_signal();
    nw_log_backtrace_signal(nw_log_default);
    /* a fault would come again when the handler returns; a raise does not */
    raise(signo);
}

static void test_exit_and_crash(void)
{
    /* exit: what is in the buffer is written by the atexit handler */
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        nw_log_default = create("exit", NW_LOG_ROTATE_BY_DAY, 0);
        log_info("before exit");
        exit(0);
    }
    int status;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    char path[128];
    day_file(path, sizeof(path), "exit", time(NULL));
    char *data = read_file(path, NULL);
    CHECK(data != NULL && strstr(data, "before exit") != NULL);
    free(data);

    /* a crash: the buffer, and the stack after it, by the signal handler */
    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        nw_log_default = create("crash", NW_LOG_ROTATE_BY_DAY, 0);
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = crash_handler;
        sa.sa_flags = SA_RESETHAND;
        sigaction(SIGSEGV, &sa, NULL);
        log_info("before the crash");
        raise(SIGSEGV);
        _exit(3);
    }
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    day_file(path, sizeof(path), "crash", time(NULL));
    data = read_file(path, NULL);
    CHECK(data != NULL);
    CHECK(strstr(data, "before the crash") != NULL);
    CHECK(strstr(data, "crash backtrace") != NULL);
    free(data);
}

/*
 * in this process
 */

static void test_lines(void)
{
    nw_log *log = create("lines", NW_LOG_ROTATE_BY_DAY, 0);
    nw_log_default = log;
    nw_log_levels = NW_LOG_ERROR | NW_LOG_INFO;
    log_error("error %d", 1);
    log_debug("not this one");
    log_info("info %s", "two");
    errno = EAGAIN;
    log_info("errno: %m");
    CHECK_EQ(errno, EAGAIN);
    nw_log_flush();

    char path[128];
    day_file(path, sizeof(path), "lines", time(NULL));
    char *data = read_file(path, NULL);
    CHECK(data != NULL);
    CHECK_EQ(count_lines(data), 3);
    /* [2026-12-19 12:34:56.789012] [error]unittest/t_log.c:NN(test_lines): error 1 */
    int year, mon, day, hour, min, sec, usec, line;
    char func[32];
    CHECK_EQ(sscanf(data, "[%4d-%2d-%2d %2d:%2d:%2d.%6d] [error]unittest/t_log.c:%d(%31[^)]): error 1", &year, &mon, &day,
                &hour, &min, &sec, &usec, &line, func), 9);
    CHECK(strcmp(func, "test_lines") == 0);
    CHECK(data[28] == ' ' && data[29] == '[');
    CHECK(strstr(data, "info two\n") != NULL);
    CHECK(strstr(data, "not this one") == NULL);
    CHECK(strstr(data, strerror(EAGAIN)) != NULL);
    free(data);

    /* the thread, no time */
    snprintf(path, sizeof(path), "%s/bare", dir);
    nw_log_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.path = path;
    cfg.rotate = NW_LOG_ROTATE_BY_DAY;
    cfg.no_timestamp = true;
    cfg.thread_id = true;
    nw_log *bare = nw_log_create(&cfg);
    CHECK(bare != NULL);
    CHECK_EQ(nw_log_write(bare, "hello %d", 3), 0);
    nw_log_flush();
    day_file(path, sizeof(path), "bare", time(NULL));
    data = read_file(path, NULL);
    char expect[64];
    snprintf(expect, sizeof(expect), "[%d] hello 3\n", (int)getpid());
    CHECK(data != NULL && strcmp(data, expect) == 0);
    free(data);
    nw_log_release(bare);

    /* release: what is left is written, and the macros go to stderr */
    nw_log_levels = 0x1ff;
    log_notice("the last one");
    nw_log_release(log);
    CHECK(nw_log_default == NULL);
    day_file(path, sizeof(path), "lines", time(NULL));
    data = read_file(path, NULL);
    CHECK(strstr(data, "the last one") != NULL);
    free(data);

    /* a bad cfg */
    memset(&cfg, 0, sizeof(cfg));
    cfg.path = path;
    cfg.rotate = NW_LOG_ROTATE_BY_SIZE;
    CHECK(nw_log_create(&cfg) == NULL);
    cfg.rotate = 9;
    CHECK(nw_log_create(&cfg) == NULL);
    cfg.rotate = NW_LOG_ROTATE_BY_DAY;
    cfg.path = "/nonexistent-dir/app";
    CHECK(nw_log_create(&cfg) == NULL);
}

static void test_levels(void)
{
    CHECK_EQ(nw_log_parse_levels("fatal, ERROR  info,user2"), NW_LOG_FATAL | NW_LOG_ERROR | NW_LOG_INFO | NW_LOG_USER2);
    CHECK_EQ(nw_log_parse_levels("nothing"), 0);
    nw_log_levels = NW_LOG_FATAL;
    nw_log_level_up();
    CHECK_EQ(nw_log_levels, NW_LOG_FATAL | NW_LOG_ERROR);
    nw_log_level_down();
    nw_log_level_down();
    CHECK_EQ(nw_log_levels, 0);
    nw_log_level_down();
    CHECK_EQ(nw_log_levels, 0);
    nw_log_levels = 0x1ff;
    nw_log_level_up();
    CHECK_EQ(nw_log_levels, 0x1ff);
}

static int fatal_count;
static char fatal_message[256];

static int on_fatal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(fatal_message, sizeof(fatal_message), fmt, ap);
    va_end(ap);
    fatal_count++;
    return 0;
}

static void test_fatal(void)
{
    nw_log *log = create("fatal", NW_LOG_ROTATE_BY_DAY, 0);
    nw_log_default = log;
    nw_log_on_fatal = on_fatal;
    log_fatal("down %d", 5);
    CHECK_EQ(fatal_count, 1);
    CHECK(strstr(fatal_message, "[fatal]") != NULL && strstr(fatal_message, "down 5") != NULL);
    log_exception("broken");
    CHECK_EQ(fatal_count, 2);
    nw_log_flush();
    char path[128];
    day_file(path, sizeof(path), "fatal", time(NULL));
    char *data = read_file(path, NULL);
    CHECK(strstr(data, "down 5") != NULL && strstr(data, "broken") != NULL);
    CHECK(strstr(data, "backtrace=start") != NULL && strstr(data, "backtrace=end") != NULL);
    free(data);
    nw_log_on_fatal = NULL;
    nw_log_release(log);
}

/* many threads at once: every line whole, those of a thread in order, and
 * each line either in the file or counted as dropped */
enum { THREADS = 8, LINES = 50000 };
static nw_log *busy;
static int refused_by[THREADS];

static void *log_lines(void *arg)
{
    int t = (int)(intptr_t)arg;
    for (int i = 0; i < LINES; ++i)
        refused_by[t] += nw_log_write(busy, "t%d n%d %s", t, i, "some words to make the line of a usual length") < 0;
    return NULL;
}

static void test_threads(void)
{
    busy = create("threads", NW_LOG_ROTATE_BY_DAY, 0);
    pthread_t threads[THREADS];
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int t = 0; t < THREADS; ++t)
        CHECK_EQ(pthread_create(&threads[t], NULL, log_lines, (void *)(intptr_t)t), 0);
    for (int t = 0; t < THREADS; ++t)
        pthread_join(threads[t], NULL);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    nw_log_flush();
    uint64_t refused = 0;
    for (int t = 0; t < THREADS; ++t)
        refused += refused_by[t];

    char path[128];
    day_file(path, sizeof(path), "threads", time(NULL));
    char *data = read_file(path, NULL);
    CHECK(data != NULL);
    int last[THREADS];
    for (int t = 0; t < THREADS; ++t)
        last[t] = -1;
    uint64_t lines = 0, told = 0;
    for (char *p = data; *p; ) {
        char *end = strchr(p, '\n');
        CHECK(end != NULL);
        *end = 0;
        unsigned long long n;
        int t, i;
        if (sscanf(p, "[%*[^]]] [nw_log] %llu lines dropped", &n) == 1) {
            told += n;
        } else {
            CHECK_EQ(sscanf(p, "[%*[^]]] t%d n%d some words", &t, &i), 2);
            CHECK(t >= 0 && t < THREADS && i > last[t]);
            last[t] = i;
            lines++;
        }
        p = end + 1;
    }
    CHECK_EQ(told, refused);
    CHECK_EQ(lines + told, THREADS * LINES);
    double sec = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
    fprintf(stderr, "%d threads, %d lines: %.3fs, %.0f ns a line, %llu dropped\n", THREADS, THREADS * LINES, sec,
            sec * 1e9 / (THREADS * LINES), (unsigned long long)refused);
    free(data);
    nw_log_release(busy);
}

static void test_one_thread(void)
{
    /* the cost of a line to the one that logs it */
    nw_log *log = create("one", NW_LOG_ROTATE_BY_DAY, 0);
    enum { N = 200000 };
    struct timespec t0, t1;
    int refused = 0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < N; ++i)
        refused += nw_log_write(log, "n%d %s", i, "some words to make the line of a usual length") < 0;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double sec = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
    fprintf(stderr, "one thread, %d lines: %.0f ns a line, %d dropped\n", N, sec * 1e9 / N, refused);
    nw_log_release(log);
}

static void test_full(void)
{
    /* a buffer of 64 KB, two halves of 32: a burst over it is dropped,
     * counted, told in the file, and the one that logs does not wait */
    nw_log *log = create("full", NW_LOG_ROTATE_BY_DAY, 1);
    /* lines of 8 KB, four a half: the thread of the writes, woken at each
     * half, falls behind sooner or later */
    static char words[8 * 1024];
    memset(words, 'w', sizeof(words) - 1);
    int refused = 0, total = 0;
    while (refused < 10 && total < 1000000) {
        refused += nw_log_write(log, "line %d %s", total, words) < 0;
        total++;
    }
    CHECK(refused > 0);
    nw_log_flush();
    CHECK_EQ(nw_log_write(log, "and then a line"), 0);
    nw_log_flush();

    char path[128];
    day_file(path, sizeof(path), "full", time(NULL));
    char *data = read_file(path, NULL);
    /* told after each write that had some, all of them in the end */
    unsigned long long told = 0;
    int notes = 0;
    for (char *p = strstr(data, "[nw_log] "); p; p = strstr(p + 1, "[nw_log] ")) {
        unsigned long long n;
        CHECK_EQ(sscanf(p, "[nw_log] %llu lines dropped", &n), 1);
        told += n;
        notes++;
    }
    CHECK(notes > 0);
    CHECK_EQ(told, refused);
    /* the lines taken, a note for each write with drops, and the last one */
    CHECK_EQ(count_lines(data), total - refused + notes + 1);
    CHECK(strstr(data, "and then a line\n") != NULL);
    free(data);
    nw_log_release(log);
}

static void test_long_line(void)
{
    /* over the 1 KB on the stack: formatted again on the heap, whole */
    {
        static char mid[2000];
        memset(mid, 'm', sizeof(mid) - 1);
        nw_log *log = create("mid", NW_LOG_ROTATE_BY_DAY, 0);
        CHECK_EQ(nw_log_write(log, "%s", mid), 0);
        nw_log_flush();
        char path[128];
        day_file(path, sizeof(path), "mid", time(NULL));
        char *data = read_file(path, NULL);
        CHECK(data != NULL && strstr(data, mid) != NULL && strstr(data, "...") == NULL);
        CHECK_EQ(count_lines(data), 1);
        free(data);
        nw_log_release(log);
    }
    /* cut at 64 KB with its '\n', and at 32 KB with a buffer of 64 */
    static char big[100 * 1024];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = 0;
    size_t sizes[2] = { 0, 1 };
    size_t limits[2] = { 64 * 1024, 32 * 1024 };
    const char *names[2] = { "long", "long_small" };
    for (int k = 0; k < 2; ++k) {
        nw_log *log = create(names[k], NW_LOG_ROTATE_BY_DAY, sizes[k]);
        CHECK_EQ(nw_log_write(log, "%s", big), 0);
        nw_log_flush();
        char path[128];
        day_file(path, sizeof(path), names[k], time(NULL));
        size_t size;
        char *data = read_file(path, &size);
        CHECK_EQ(size, limits[k]);
        CHECK(memcmp(data + size - 4, "...\n", 4) == 0);
        CHECK_EQ(count_lines(data), 1);
        free(data);
        nw_log_release(log);
    }
}

static void test_size_rotation(void)
{
    /* full at 10 KB, 3 files kept */
    char path[128];
    snprintf(path, sizeof(path), "%s/size", dir);
    nw_log_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.path = path;
    cfg.rotate = NW_LOG_ROTATE_BY_SIZE;
    cfg.max_file_size = 10000;
    cfg.max_file_count = 3;
    nw_log *log = nw_log_create(&cfg);
    CHECK(log != NULL);
    for (int round = 0; round < 10; ++round) {
        for (int i = 0; i < 100; ++i)
            nw_log_write(log, "round %d line %d of the rotation by size", round, i);
        nw_log_flush();
    }
    /* size.log, size.log.1 and size.log.2, the older ones full; between
     * them the last lines, in order and none twice, the newest in size.log */
    char name[160];
    int expect = 10 * 100 - 1;
    for (int i = 0; i < 4; ++i) {
        if (i)
            snprintf(name, sizeof(name), "%s/size.log.%d", dir, i);
        else
            snprintf(name, sizeof(name), "%s/size.log", dir);
        CHECK(exists(name) == (i < 3));
        if (i == 3)
            break;
        size_t size;
        char *data = read_file(name, &size);
        if (i > 0)
            CHECK(size >= 10000);
        int lines = count_lines(data);
        int first = expect - lines + 1;
        char *p = data;
        for (int k = first; k <= expect; ++k) {
            int round, line;
            CHECK_EQ(sscanf(p, "[%*[^]]] round %d line %d", &round, &line), 2);
            CHECK_EQ(round * 100 + line, k);
            p = strchr(p, '\n') + 1;
        }
        expect = first - 1;
        free(data);
    }
    /* the lines before were in files removed by the count */
    CHECK(expect >= 0);
    nw_log_release(log);
}

static void touch(const char *name)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    int fd = open(path, O_WRONLY | O_CREAT, 0664);
    CHECK(fd >= 0);
    close(fd);
}

static void test_expire(void)
{
    /* by day, 2 kept: the files of long ago go, yesterday stays, and what
     * is not a file of this log stays */
    touch("exp.20000101.log");
    touch("exp.20000102.log.1");
    touch("exp.notes.log");
    touch("exp.20000101.log.bak");
    char yesterday[128];
    day_file(yesterday, sizeof(yesterday), "exp", time(NULL) - 86400);
    int fd = open(yesterday, O_WRONLY | O_CREAT, 0664);
    CHECK(fd >= 0);
    close(fd);

    char path[128];
    snprintf(path, sizeof(path), "%s/exp", dir);
    nw_log_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.path = path;
    cfg.rotate = NW_LOG_ROTATE_BY_DAY;
    cfg.keep = 2;
    nw_log *log = nw_log_create(&cfg);
    CHECK(log != NULL);
    nw_log_write(log, "a line");
    nw_log_flush();
    char name[160];
    snprintf(name, sizeof(name), "%s/exp.20000101.log", dir);
    CHECK(!exists(name));
    snprintf(name, sizeof(name), "%s/exp.20000102.log.1", dir);
    CHECK(!exists(name));
    snprintf(name, sizeof(name), "%s/exp.notes.log", dir);
    CHECK(exists(name));
    snprintf(name, sizeof(name), "%s/exp.20000101.log.bak", dir);
    CHECK(exists(name));
    CHECK(exists(yesterday));
    nw_log_release(log);
}

static void test_fork_exit(void)
{
    /* a child of a process with logs may exit: its atexit handler does not
     * wait for a thread that is not there */
    nw_log *log = create("parent", NW_LOG_ROTATE_BY_DAY, 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0)
        exit(0);
    int status;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    nw_log_release(log);
}

int main(void)
{
    snprintf(dir, sizeof(dir), "/tmp/t_log_XXXXXX");
    CHECK(mkdtemp(dir) != NULL);
    /* fatal to info, debug and the like off */
    CHECK_EQ(nw_log_levels, NW_LOG_FATAL | NW_LOG_ERROR | NW_LOG_WARN | NW_LOG_INFO);

    test_exit_and_crash();
    test_lines();
    test_levels();
    test_fatal();
    test_threads();
    test_one_thread();
    test_full();
    test_long_line();
    test_size_rotation();
    test_expire();
    test_fork_exit();

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    CHECK_EQ(system(cmd), 0);
    return 0;
}
