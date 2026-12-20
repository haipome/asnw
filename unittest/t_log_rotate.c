/*
 * nw_log: a new file each minute, hour or day, by itself and with a
 * rotation by size and a count of files kept. The time of day starts 2
 * seconds before a new minute, hour or day of local time (the preload
 * library unittest/preload/clock_boundary.c, in a process of its own for
 * each), so that one goes by at once.
 *
 * The sanitizers want to be loaded first and refuse a preload library:
 * under them the test is skipped. Under valgrind it runs, unchecked, in the
 * processes it starts.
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
/* the time part of the names of the files: YYYYMMDD[HH[MM]] */
static const char *stamp_format;

static void stamp(char *str, size_t size, time_t sec)
{
    struct tm t;
    localtime_r(&sec, &t);
    strftime(str, size, stamp_format, &t);
}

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

/* dir/name.<stamp>.log, .index after it if not 0 */
static void file_name(char *path, size_t size, const char *name, const char *time_part, int index)
{
    int n = snprintf(path, size, "%s/%s.%s.log", dir, name, time_part);
    if (index)
        snprintf(path + n, size - n, ".%d", index);
}

static nw_log *create(const char *name, int rotate, size_t max_file_size, int max_file_count)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    nw_log_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.path = path;
    cfg.rotate = rotate;
    cfg.max_file_size = max_file_size;
    cfg.max_file_count = max_file_count;
    cfg.no_timestamp = true;
    nw_log *log = nw_log_create(&cfg);
    CHECK(log != NULL);
    return log;
}

/* the lines "a <n>" of a file are first to last, in order */
static void expect_lines(const char *path, int first, int last)
{
    char *data = read_file(path);
    CHECK(data != NULL);
    int expect = first;
    for (char *p = data; *p; ) {
        char *end = strchr(p, '\n');
        CHECK(end != NULL);
        int got;
        CHECK_EQ(sscanf(p, "a %d", &got), 1);
        CHECK_EQ(got, expect);
        expect++;
        p = end + 1;
    }
    CHECK_EQ(expect, last + 1);
    free(data);
}

/* by size, within a period: rounds of lines, each round written at once,
 * so that the files fill one after the other */
enum { ROUNDS = 10, ROUND_LINES = 20, MAX_FILE_SIZE = 2000, MAX_FILE_COUNT = 3 };

static void log_rounds(nw_log *log, int from)
{
    for (int r = from; r < from + ROUNDS; ++r) {
        for (int i = 0; i < ROUND_LINES; ++i)
            nw_log_write(log, "m %d %s", r * ROUND_LINES + i, "and words to make the line about a hundred bytes long,"
                    " so that a round is two thousand");
        nw_log_flush();
    }
}

/* the files of a period by size, the newest first: MAX_FILE_COUNT of them,
 * the older ones full, and between them the last lines of the period, in
 * order and none twice */
static void check_by_size(const char *time_part, int last)
{
    char path[160];
    file_name(path, sizeof(path), "mix", time_part, MAX_FILE_COUNT);
    CHECK(file_size(path) < 0);
    int expect = last;
    for (int i = 0; i < MAX_FILE_COUNT; ++i) {
        file_name(path, sizeof(path), "mix", time_part, i);
        long size = file_size(path);
        CHECK(size > 0);
        if (i > 0)
            CHECK(size >= MAX_FILE_SIZE);
        char *data = read_file(path);
        int lines = 0;
        for (char *p = data; *p; ++p)
            lines += *p == '\n';
        int first = expect - lines + 1;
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

/* in the process of one boundary */
static void check_boundary(const char *boundary)
{
    int rotate;
    if (strcmp(boundary, "minute") == 0) {
        rotate = NW_LOG_ROTATE_BY_MINUTE;
        stamp_format = "%Y%m%d%H%M";
    } else if (strcmp(boundary, "hour") == 0) {
        rotate = NW_LOG_ROTATE_BY_HOUR;
        stamp_format = "%Y%m%d%H";
    } else {
        CHECK(strcmp(boundary, "day") == 0);
        rotate = NW_LOG_ROTATE_BY_DAY;
        stamp_format = "%Y%m%d";
    }
    char before[16], after[16], now[16];
    time_t start = time(NULL);
    stamp(before, sizeof(before), start);
    /* the preload library did its part: a new one within 2 seconds */
    stamp(now, sizeof(now), start + 3);
    CHECK(strcmp(before, now) != 0);

    snprintf(dir, sizeof(dir), "/tmp/t_log_rotate_XXXXXX");
    CHECK(mkdtemp(dir) != NULL);
    nw_log *one = create("one", rotate, 0, 0);
    nw_log *mix = create("mix", rotate, MAX_FILE_SIZE, MAX_FILE_COUNT);

    /* this period */
    for (int i = 0; i < 10; ++i)
        nw_log_write(one, "a %d", i);
    log_rounds(mix, 0);
    nw_log_flush();
    stamp(now, sizeof(now), time(NULL));
    CHECK(strcmp(now, before) == 0);

    /* the next one */
    do {
        usleep(10 * 1000);
        stamp(after, sizeof(after), time(NULL));
    } while (strcmp(after, before) == 0);
    usleep(50 * 1000);
    for (int i = 10; i < 20; ++i)
        nw_log_write(one, "a %d", i);
    log_rounds(mix, ROUNDS);
    nw_log_flush();
    stamp(now, sizeof(now), time(NULL));
    CHECK(strcmp(now, after) == 0);

    /* each line in the file of its period */
    char path[160];
    file_name(path, sizeof(path), "one", before, 0);
    expect_lines(path, 0, 9);
    file_name(path, sizeof(path), "one", after, 0);
    expect_lines(path, 10, 19);
    file_name(path, sizeof(path), "one", before, 1);
    CHECK(file_size(path) < 0);

    /* with size and count: each period its files */
    check_by_size(before, ROUNDS * ROUND_LINES - 1);
    check_by_size(after, 2 * ROUNDS * ROUND_LINES - 1);

    nw_log_release(one);
    nw_log_release(mix);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    CHECK_EQ(system(cmd), 0);
    fprintf(stderr, "%s: %s.log, then %s.log\n", boundary, before, after);
}

int main(int argc, char *argv[])
{
    const char *boundary = getenv("ASNW_CLOCK_BOUNDARY");
    if (boundary) {
        check_boundary(boundary);
        return 0;
    }
    /* again for each, with the time of day 2 seconds before it */
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s", argv[0]);
    char lib[PATH_MAX + 32];
    snprintf(lib, sizeof(lib), "%s/clock_boundary.so", dirname(path));
    CHECK(access(lib, R_OK) == 0);
    const char *boundaries[] = { "minute", "hour", "day" };
    for (int i = 0; i < 3; ++i) {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            setenv("LD_PRELOAD", lib, 1);
            setenv("ASNW_CLOCK_BOUNDARY", boundaries[i], 1);
            execv(argv[0], argv);
            perror("execv");
            _exit(1);
        }
        int status;
        CHECK_EQ(waitpid(pid, &status, 0), pid);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    return 0;
}

# endif
