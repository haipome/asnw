/*
 * nw_log: a new file each minute, by itself and with a rotation by size and
 * a count of files kept. The time of day starts 2 seconds before a new
 * minute (the preload library unittest/preload/clock_minute.c, in this
 * process only), so that one goes by at once.
 *
 * The sanitizers want to be loaded first and refuse a preload library:
 * under them the test is skipped. Under valgrind it runs, unchecked, in the
 * process it starts again.
 */
# include <libgen.h>
# include <limits.h>
# include <time.h>
# include "common.h"
# include "nw_log.h"

# if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)

int main(void)
{
    printf("skipped: the sanitizers don't take a preload library\n");
    return 0;
}

# else

static char dir[64];

static char *read_file(const char *path)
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
    return data;
}

static long file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? st.st_size : -1;
}

/* dir/name.YYYYMMDDHHMM.log of the minute, .index after it if not 0 */
static void minute_file(char *path, size_t size, const char *name, time_t minute, int index)
{
    time_t sec = minute * 60;
    struct tm t;
    localtime_r(&sec, &t);
    int n = snprintf(path, size, "%s/%s.%04d%02d%02d%02d%02d.log", dir, name, t.tm_year + 1900, t.tm_mon + 1,
            t.tm_mday, t.tm_hour, t.tm_min);
    if (index)
        snprintf(path + n, size - n, ".%d", index);
}

static nw_log *create(const char *name, size_t max_file_size, int max_file_count)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    nw_log_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.path = path;
    cfg.rotate = NW_LOG_ROTATE_BY_MINUTE;
    cfg.max_file_size = max_file_size;
    cfg.max_file_count = max_file_count;
    cfg.no_timestamp = true;
    nw_log *log = nw_log_create(&cfg);
    CHECK(log != NULL);
    return log;
}

/* the lines "<tag> <n>" of a file, in order, from first to last */
static void expect_lines(const char *path, const char *tag, int first, int last)
{
    char *data = read_file(path);
    CHECK(data != NULL);
    int expect = first;
    for (char *p = data; *p; ) {
        char *end = strchr(p, '\n');
        CHECK(end != NULL);
        char want[32];
        int n = snprintf(want, sizeof(want), "%s %d", tag, expect);
        CHECK(end - p >= n && memcmp(p, want, n) == 0);
        expect++;
        p = end + 1;
    }
    CHECK_EQ(expect, last + 1);
    free(data);
}

/* by size, within a minute: rounds of lines, each round written at once,
 * so that the files fill one after the other */
enum { ROUNDS = 10, ROUND_LINES = 20 };

static void log_rounds(nw_log *log, int from)
{
    for (int r = from; r < from + ROUNDS; ++r) {
        for (int i = 0; i < ROUND_LINES; ++i)
            nw_log_write(log, "m %d %s", r * ROUND_LINES + i, "and words to make the line about a hundred bytes long,"
                    " so that a round is two thousand");
        nw_log_flush();
    }
}

/* the files of a minute by size: the newest first. at most count of them,
 * the older ones full, and between them the last lines of the minute, in
 * order and none twice */
static void check_minute_by_size(time_t minute, int count, size_t max_file_size, int last)
{
    char path[160];
    minute_file(path, sizeof(path), "mix", minute, count);
    CHECK(file_size(path) < 0);
    int expect = last;
    for (int i = 0; i < count; ++i) {
        minute_file(path, sizeof(path), "mix", minute, i);
        long size = file_size(path);
        CHECK(size > 0);
        if (i > 0)
            CHECK(size >= (long)max_file_size);
        /* backwards through the lines of the file */
        char *data = read_file(path);
        int n_lines = 0;
        for (char *p = data; *p; ++p)
            n_lines += *p == '\n';
        int first = expect - n_lines + 1;
        char *p = data;
        for (int k = first; k <= expect; ++k) {
            int got;
            CHECK_EQ(sscanf(p, "m %d ", &got), 1);
            CHECK_EQ(got, k);
            p = strchr(p, '\n') + 1;
        }
        expect = first - 1;
        free(data);
    }
    /* the lines before were in files removed by the count */
    CHECK(expect >= 0);
}

int main(int argc, char *argv[])
{
    if (getenv("ASNW_CLOCK_MINUTE") == NULL) {
        /* again, with the time of day 2 seconds before a new minute */
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s", argv[0]);
        char lib[PATH_MAX + 32];
        snprintf(lib, sizeof(lib), "%s/clock_minute.so", dirname(path));
        CHECK(access(lib, R_OK) == 0);
        setenv("LD_PRELOAD", lib, 1);
        setenv("ASNW_CLOCK_MINUTE", "1", 1);
        execv(argv[0], argv);
        perror("execv");
        return 1;
    }
    time_t start = time(NULL);
    CHECK(start % 60 >= 58);
    time_t minute = start / 60;

    snprintf(dir, sizeof(dir), "/tmp/t_log_rotate_XXXXXX");
    CHECK(mkdtemp(dir) != NULL);
    nw_log *by_minute = create("min", 0, 0);
    nw_log *mix = create("mix", 2000, 3);

    /* this minute */
    for (int i = 0; i < 10; ++i)
        nw_log_write(by_minute, "a %d", i);
    log_rounds(mix, 0);
    nw_log_flush();
    CHECK_EQ(time(NULL) / 60, minute);

    /* the next one */
    while (time(NULL) / 60 == minute)
        usleep(10 * 1000);
    usleep(50 * 1000);
    for (int i = 10; i < 20; ++i)
        nw_log_write(by_minute, "a %d", i);
    log_rounds(mix, ROUNDS);
    nw_log_flush();
    CHECK_EQ(time(NULL) / 60, minute + 1);

    /* by minute: each line in the file of its minute */
    char path[160];
    minute_file(path, sizeof(path), "min", minute, 0);
    expect_lines(path, "a", 0, 9);
    minute_file(path, sizeof(path), "min", minute + 1, 0);
    expect_lines(path, "a", 10, 19);
    minute_file(path, sizeof(path), "min", minute, 1);
    CHECK(file_size(path) < 0);

    /* by minute, size and count: each minute its files, 3 at most */
    check_minute_by_size(minute, 3, 2000, ROUNDS * ROUND_LINES - 1);
    check_minute_by_size(minute + 1, 3, 2000, 2 * ROUNDS * ROUND_LINES - 1);

    nw_log_release(by_minute);
    nw_log_release(mix);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    CHECK_EQ(system(cmd), 0);
    return 0;
}

# endif
