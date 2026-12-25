/*
 * Out of fds, and only then something that wakes the loop from another
 * thread: a pool of threads, a lookup, a request with nw_req, a signal, an
 * exe, a hub. What can't be had is refused; the rest works, as the loop was
 * given the fd it takes when it was made.
 *
 * Regression (fixed): libev made that fd when it was first needed, and
 * without one tried again for ever: the call never returned, on a busy cpu,
 * with a line to syslog and stderr each time. A server that posts an alert
 * when it runs out of fds stood still from then on.
 */
# include <fcntl.h>
# include <sys/resource.h>
# include <sys/wait.h>
# include "common.h"
# include "nw_job.h"
# include "nw_exe.h"
# include "nw_hub.h"
# include "nw_dns.h"
# include "nw_req.h"

static int answered;

static void on_job(nw_job_entry *entry, void *privdata)
{
}

static void on_finish(nw_job_entry *entry)
{
    answered++;
}

static void on_resolved(int error, nw_addr *addrs, uint32_t count, void *privdata)
{
    answered++;
}

static void on_response(int error, nw_req_response *rsp, void *privdata)
{
    CHECK(error != 0);
    CHECK(strstr(rsp->error_msg, "Too many open files") != NULL);
    answered++;
}

static void on_signal(int signum, void *privdata)
{
    answered++;
}

static void on_task(nw_exe *exe, void *data, size_t size)
{
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

static struct rlimit usual;

static void take_all_fds(void)
{
    CHECK_EQ(getrlimit(RLIMIT_NOFILE, &usual), 0);
    struct rlimit low = usual;
    low.rlim_cur = 64;
    CHECK_EQ(setrlimit(RLIMIT_NOFILE, &low), 0);
    while (open("/dev/null", O_RDONLY | O_CLOEXEC) >= 0)
        ;
    CHECK_EQ(errno, EMFILE);
}

/* the loop of a running server: made before the fds ran out */
static void with_loop(void)
{
    nw_loop_init();
    take_all_fds();
    nw_job_type type;
    memset(&type, 0, sizeof(type));
    type.on_job = on_job;
    type.on_finish = on_finish;
    nw_job *job = nw_job_create(1, &type, NULL);
    CHECK(job != NULL);
    CHECK_EQ(nw_job_add(job, 1, NULL), 0);
    CHECK(nw_dns_resolve("127.0.0.1", 80, on_resolved, NULL) != NULL);
    CHECK(nw_req_post("http://127.0.0.1:1/alert", NULL, "{}", 2, 1.0, on_response, NULL) != NULL);
    CHECK_EQ(nw_loop_signal(SIGUSR1, on_signal, NULL), 0);
    raise(SIGUSR1);
    for (int i = 0; i < 100 && answered < 4; ++i)
        ut_run_for(0.02);
    CHECK_EQ(answered, 4);
    nw_job_release(job);
    /* these need a loop of their own on a new thread, for which there is
     * no fd: refused */
    nw_exe_type exe_type;
    memset(&exe_type, 0, sizeof(exe_type));
    exe_type.on_task = on_task;
    CHECK(nw_exe_create(NULL, &exe_type, NULL) == NULL);
    /* and made once there are some */
    CHECK_EQ(setrlimit(RLIMIT_NOFILE, &usual), 0);
    nw_exe *exe = nw_exe_create(NULL, &exe_type, NULL);
    CHECK(exe != NULL);
    nw_exe_release(exe);
    nw_loop_release();
}

/* a loop made when there were none left: refused, until there are some */
static void without_loop(void)
{
    take_all_fds();
    nw_loop_init();
    nw_job_type type;
    memset(&type, 0, sizeof(type));
    type.on_job = on_job;
    type.on_finish = on_finish;
    CHECK(nw_job_create(1, &type, NULL) == NULL);
    CHECK_EQ(nw_loop_signal(SIGUSR1, on_signal, NULL), -1);
    CHECK_EQ(setrlimit(RLIMIT_NOFILE, &usual), 0);
    CHECK_EQ(nw_loop_signal(SIGUSR1, on_signal, NULL), 0);
    nw_job *job = nw_job_create(1, &type, NULL);
    CHECK(job != NULL);
    CHECK_EQ(nw_job_add(job, 1, NULL), 0);
    for (int i = 0; i < 100 && answered < 1; ++i)
        ut_run_for(0.02);
    CHECK_EQ(answered, 1);
    nw_job_release(job);
    nw_loop_release();
}

/* the workers of a hub have a loop each */
static void hub(void)
{
    nw_loop_init();
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_hub_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.svr.bind_count = 1;
    cfg.svr.binds = &bind;
    cfg.svr.max_pkg_size = 100;
    cfg.thread_count = 2;
    nw_hub_type type;
    memset(&type, 0, sizeof(type));
    type.svr.decode_pkg = ut_line_decode;
    type.svr.on_recv_pkg = on_recv_pkg;
    take_all_fds();
    /* whatever number is left: made or refused, never stuck */
    for (int left = 0; left < 16; ++left) {
        for (int fd = 63; fd > 63 - left; --fd)
            close(fd);
        nw_hub *h = nw_hub_create(&cfg, &type, NULL);
        if (left == 0)
            CHECK(h == NULL);
        if (left == 15)
            CHECK(h != NULL);
        if (h)
            nw_hub_release(h);
        while (open("/dev/null", O_RDONLY | O_CLOEXEC) >= 0)
            ;
    }
    CHECK_EQ(setrlimit(RLIMIT_NOFILE, &usual), 0);
    nw_loop_release();
}

static void run(void (*test)(void), const char *name)
{
    fflush(stderr);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        /* stuck: ended by SIGALRM */
        alarm(15);
        test();
        _exit(0);
    }
    int status;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    if (status != 0)
        fprintf(stderr, "%s: status %#x\n", name, status);
    CHECK_EQ(status, 0);
}

int main(void)
{
    const char *preload = getenv("LD_PRELOAD");
    if (preload && strstr(preload, "vgpreload")) {
        /* valgrind manages RLIMIT_NOFILE itself, see t_accept_emfile */
        fprintf(stderr, "skipped under valgrind\n");
        return 0;
    }
    run(with_loop, "with a loop");
    run(without_loop, "without a loop");
    run(hub, "a hub");
    return 0;
}
