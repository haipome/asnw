/*
 * nw_dns and nw_req in the child of a fork, when the thread that forked
 * had used them (a program that calls daemon() after a first lookup): their
 * threads did not come along. a lookup and a request in the child are
 * answered, by threads of its own, and nw_loop_release returns.
 *
 * Regression (fixed): the child kept the pools of the parent, nothing it
 * asked was ever answered, and nw_loop_release waited for threads that
 * were not there.
 */
# include <sys/wait.h>
# include "common.h"
# include "nw_dns.h"
# include "nw_req.h"

static int dns_answers, req_answers;

static void on_resolved(int error, nw_addr *addrs, uint32_t count, void *privdata)
{
    dns_answers++;
}

static void on_response(int error, nw_req_response *rsp, void *privdata)
{
    /* nobody listens there: an error, but an answer */
    req_answers++;
}

static void ask(void)
{
    CHECK(nw_dns_resolve("localhost", 80, on_resolved, NULL) != NULL);
    CHECK(nw_req_get("http://127.0.0.1:1/", 2.0, on_response, NULL) != NULL);
    for (int i = 0; i < 300 && (dns_answers == 0 || req_answers == 0); ++i)
        ut_run_for(0.01);
}

int main(void)
{
    /* the parent has its threads */
    ask();
    CHECK_EQ(dns_answers, 1);
    CHECK_EQ(req_answers, 1);

# ifdef __SANITIZE_THREAD__
    /* TSan does not support new threads after a fork of a process that
     * has threads: the child would be ended by it */
    fprintf(stderr, "skipped under TSan\n");
    nw_loop_release();
    return 0;
# endif
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        /* a test that hangs here fails at the alarm */
        alarm(10);
        dns_answers = req_answers = 0;
        ask();
        if (dns_answers != 1 || req_answers != 1)
            _exit(1);
        nw_loop_release();
        _exit(0);
    }
    int status;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status));
    CHECK_EQ(WEXITSTATUS(status), 0);

    nw_loop_release();
    return 0;
}
