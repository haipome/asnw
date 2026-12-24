/*
 * Shared helpers for asnw unit tests. Every test is one executable:
 * exit 0 = pass, anything else (assert, crash, sanitizer report) = fail.
 */
# ifndef _UT_COMMON_H_
# define _UT_COMMON_H_

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <unistd.h>
# include <errno.h>
# include <fcntl.h>
# include <signal.h>
# include <dirent.h>
# include <sys/prctl.h>
# include <sys/wait.h>
# include <netinet/in.h>

# include "nw_svr.h"
# include "nw_clt.h"
# include "nw_timer.h"
# include "nw_state.h"
# include "nw_job.h"

/* "make check-shrink" builds the library so that a server gives its free
 * bufs and sessions back every millisecond, all of them. the few tests
 * that look at what a pool keeps, or at where a session is in memory,
 * leave those looks out in that build */
# ifdef NW_SVR_SHRINK_INTERVAL
# define UT_SHRINK_ALWAYS 1
# else
# define UT_SHRINK_ALWAYS 0
# endif

# define UT_UNUSED __attribute__((unused))

# define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

# define CHECK_EQ(a, b) do { \
    long long _a = (long long)(a), _b = (long long)(b); \
    if (_a != _b) { \
        fprintf(stderr, "%s:%d: CHECK_EQ failed: %s = %lld, %s = %lld\n", \
                __FILE__, __LINE__, #a, _a, #b, _b); \
        exit(1); \
    } \
} while (0)

/* '\n' terminated messages */
UT_UNUSED static int ut_line_decode(nw_ses *ses, void *data, size_t max)
{
    char *s = data;
    for (size_t i = 0; i < max; ++i) {
        if (s[i] == '\n')
            return i + 1;
    }
    return 0;
}

static nw_timer ut_stop_timer;

static void ut_on_stop(nw_timer *timer, void *privdata)
{
    nw_loop_break();
}

/* run the loop for at most `sec` seconds; nw_loop_break() ends it earlier */
UT_UNUSED static void ut_run_for(double sec)
{
    nw_timer_set(&ut_stop_timer, sec, false, ut_on_stop, NULL);
    nw_timer_start(&ut_stop_timer);
    nw_loop_run();
    nw_timer_stop(&ut_stop_timer);
}

static char ut_dir[64];

static void ut_rm_tmpdir(void)
{
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", ut_dir);
    if (system(cmd) != 0) {
        /* best effort */
    }
}

/* a private directory for unix socket paths, removed at exit */
UT_UNUSED static const char *ut_tmpdir(void)
{
    if (ut_dir[0] == 0) {
        strcpy(ut_dir, "/tmp/asnw-ut-XXXXXX");
        CHECK(mkdtemp(ut_dir) != NULL);
        atexit(ut_rm_tmpdir);
    }
    return ut_dir;
}

/* "stream@/tmp/asnw-ut-xxxx/name" */
UT_UNUSED static void ut_unix_cfg(char *out, size_t size, const char *proto, const char *name)
{
    snprintf(out, size, "%s@%s/%s", proto, ut_tmpdir(), name);
}

UT_UNUSED static nw_svr *ut_svr(const char *cfg_str, nw_svr_type *type, uint32_t max_pkg_size, void *privdata)
{
    static nw_svr_bind bind;
    CHECK(nw_sock_addr_parse(cfg_str, &bind.addr, &bind.sock_type) == 0);
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = max_pkg_size;
    nw_svr *svr = nw_svr_create(&cfg, type, privdata);
    CHECK(svr != NULL);
    CHECK(nw_svr_start(svr) == 0);
    return svr;
}

/* nw_clt puts its servers in a random order. a test that is about what
 * follows from an order has this once, outside any function: the library
 * then gets no random bytes, and the servers stay in the order given.
 * t_clt_shuffle is the test of the random one */
# define UT_FIXED_ORDER \
ssize_t getrandom(void *buf, size_t size, unsigned int flags) \
{ \
    errno = EAGAIN; \
    return -1; \
}

/* a client with several servers */
UT_UNUSED static nw_clt *ut_clt_list(const char **cfg_strs, int count, nw_clt_type *type, uint32_t max_pkg_size, double reconnect, void *privdata)
{
    nw_addr addrs[16];
    CHECK(count >= 1 && count <= 16);
    nw_clt_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    for (int i = 0; i < count; ++i) {
        int sock_type;
        CHECK(nw_sock_addr_parse(cfg_strs[i], &addrs[i], &sock_type) == 0);
        CHECK(i == 0 || sock_type == cfg.sock_type);
        cfg.sock_type = sock_type;
    }
    cfg.addr_count = count;
    cfg.addrs = addrs;
    cfg.max_pkg_size = max_pkg_size;
    cfg.reconnect_timeout = reconnect;
    nw_clt *clt = nw_clt_create(&cfg, type, privdata);
    CHECK(clt != NULL);
    return clt;
}

UT_UNUSED static nw_clt *ut_clt(const char *cfg_str, nw_clt_type *type, uint32_t max_pkg_size, double reconnect, void *privdata)
{
    return ut_clt_list(&cfg_str, 1, type, max_pkg_size, reconnect, privdata);
}

/* have the connection of a client pass for one that has lasted a while: when
 * it ends, its server does not count as one that failed */
UT_UNUSED static void ut_clt_lasted(nw_clt *clt)
{
    clt->connect_time -= 10;
}

/* port actually bound by the i-th listener (bind to port 0, then ask) */
UT_UNUSED static int ut_svr_port(nw_svr *svr, int i)
{
    nw_addr addr;
    CHECK(nw_sock_local_addr(svr->binds[i].sockfd, &addr) == 0);
    return ntohs(addr.in.sin_port);
}

/* the threads of the process, as the kernel lists them */
UT_UNUSED static int ut_thread_count(void)
{
    DIR *dir = opendir("/proc/self/task");
    CHECK(dir != NULL);
    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] != '.')
            count++;
    }
    closedir(dir);
    return count;
}

/* the threads of the process with this name (pthread_setname_np) */
UT_UNUSED static int ut_named_thread_count(const char *name)
{
    DIR *dir = opendir("/proc/self/task");
    CHECK(dir != NULL);
    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.')
            continue;
        char path[300], comm[32] = "";
        snprintf(path, sizeof(path), "/proc/self/task/%s/comm", entry->d_name);
        FILE *fp = fopen(path, "r");
        if (fp == NULL)
            continue;       /* it ended meanwhile */
        if (fgets(comm, sizeof(comm), fp)) {
            comm[strcspn(comm, "\n")] = '\0';
            if (strcmp(comm, name) == 0)
                count++;
        }
        fclose(fp);
    }
    closedir(dir);
    return count;
}

/* a thread that was joined may still be listed for a moment */
UT_UNUSED static void ut_wait_thread_count(int want)
{
    for (int i = 0; i < 2000 && ut_thread_count() != want; ++i)
        usleep(1000);
    CHECK_EQ(ut_thread_count(), want);
}

/* the server a test forked, killed when the test ends however it ends: a
 * CHECK that fails (exit runs atexit), "timeout" of run.sh (SIGTERM), and,
 * where the kernel does it, a parent killed outright (PR_SET_PDEATHSIG) */
static pid_t ut_child;

UT_UNUSED static void ut_kill_child(void)
{
    if (ut_child > 0) {
        kill(ut_child, SIGKILL);
        waitpid(ut_child, NULL, 0);
        ut_child = 0;
    }
}

static void ut_on_term(int signum)
{
    /* both are async-signal-safe */
    if (ut_child > 0)
        kill(ut_child, SIGKILL);
    _exit(128 + signum);
}

/* fork a server: 0 in the child, which is to run it and never return; the
 * pid in the parent, which ends it with ut_kill_child */
UT_UNUSED static pid_t ut_fork_child(void)
{
    pid_t parent = getpid();
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        /* the parent may have gone before the line above */
        if (getppid() != parent)
            _exit(1);
        return 0;
    }
    ut_child = pid;
    atexit(ut_kill_child);
    signal(SIGTERM, ut_on_term);
    return pid;
}

/* wait until something accepts on 127.0.0.1:port, at most max seconds: a
 * forked server is up then, however slow the build (valgrind) */
UT_UNUSED static void ut_wait_listen(int port, double max)
{
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    in.sin_port = htons(port);
    for (int waited = 0; waited < max * 1000; waited += 10) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(fd >= 0);
        int ret = connect(fd, (struct sockaddr *)&in, sizeof(in));
        close(fd);
        if (ret == 0)
            return;
        usleep(10 * 1000);
    }
    fprintf(stderr, "nothing listens on port %d after %.1f seconds\n", port, max);
    exit(1);
}

/* a local tcp/udp port that nobody listens on */
UT_UNUSED static int ut_free_port(int sock_type)
{
    int fd = socket(AF_INET, sock_type, 0);
    CHECK(fd >= 0);
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(in);
    CHECK(bind(fd, (struct sockaddr *)&in, len) == 0);
    CHECK(getsockname(fd, (struct sockaddr *)&in, &len) == 0);
    close(fd);
    return ntohs(in.sin_port);
}

# endif
