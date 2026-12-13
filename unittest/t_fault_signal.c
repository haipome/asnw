/*
 * a fault (SIGSEGV) on a thread of the library reaches the crash handler
 * of the program, which runs on that thread: the threads of nw_exe,
 * nw_job and nw_hub keep the signals of a fault open. so they do when the
 * thread that creates them blocks every signal itself (one thread in
 * sigwait, the others blocking all).
 *
 * Regression (fixed): the workers blocked every signal. a SIGSEGV that is
 * blocked on the thread that faults ends the process at once, past the
 * handler: no log, no stack.
 *
 * each case crashes in a child; the handler ends it with HANDLED.
 * skipped under ASan, TSan and valgrind, which report the bad store themselves.
 */
# include <sys/wait.h>
# include "common.h"
# include "nw_exe.h"
# include "nw_job.h"

# define HANDLED 42

/* not known to be NULL, so the store is made */
static int *volatile nowhere;

static void on_fault(int signum)
{
    _exit(signum == SIGSEGV ? HANDLED : 1);
}

static void crash(void)
{
    *nowhere = 1;
}

static void on_task(nw_exe *exe, void *data, size_t size)
{
    crash();
}

static void on_job(nw_job_entry *entry, void *privdata)
{
    crash();
}

/* in a child: the handler, maybe every signal blocked, then a crash on a
 * thread of the library */
static void run_case(bool block_all, bool use_job)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fault;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    if (block_all) {
        sigset_t all;
        sigfillset(&all);
        pthread_sigmask(SIG_BLOCK, &all, NULL);
    }
    if (use_job) {
        nw_job_type type;
        memset(&type, 0, sizeof(type));
        type.on_job = on_job;
        nw_job *job = nw_job_create(1, &type, NULL);
        if (job == NULL || nw_job_add(job, 1, NULL) != 0)
            _exit(2);
    } else {
        nw_exe_type type;
        memset(&type, 0, sizeof(type));
        type.on_task = on_task;
        nw_exe *exe = nw_exe_create(NULL, &type, NULL);
        if (exe == NULL || nw_exe_add(exe, "x", 1) != 0)
            _exit(2);
    }
    /* the crash ends the process; this is only a bound */
    sleep(10);
    _exit(3);
}

static void check(bool block_all, bool use_job)
{
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0)
        run_case(block_all, use_job);
    int status;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    if (!WIFEXITED(status))
        fprintf(stderr, "child ended by signal %d (block_all %d, job %d)\n",
                WIFSIGNALED(status) ? WTERMSIG(status) : 0, block_all, use_job);
    CHECK(WIFEXITED(status));
    CHECK_EQ(WEXITSTATUS(status), HANDLED);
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
    check(false, false);
    check(true, false);
    check(false, true);
    check(true, true);
    return 0;
}
