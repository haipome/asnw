/*
 * a fork while a lookup of nw_dns and a request of nw_req are done and
 * handed back, but not yet delivered on the loop thread (a program that
 * calls daemon() with a lookup on its way). the parent gets both answers,
 * once; the child gets none, as nw_dns.h and nw_req.h say, and what it
 * asks itself afterwards is answered.
 *
 * Regression (fixed): the wakeup of the pools of the parent stayed on the
 * loop of the child, set. libev looks at every async of a forked loop, so
 * the child delivered the answers of the parent as well, under the locks
 * of the pools, which a thread left behind could hold: the child then
 * hung in its first turn of the loop.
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

int main(void)
{
    CHECK(nw_dns_resolve("localhost", 80, on_resolved, NULL) != NULL);
    CHECK(nw_req_get("http://127.0.0.1:1/", 2.0, on_response, NULL) != NULL);
    /* the threads answer while the loop does not run: both answers wait
     * for the loop thread, their wakeups set */
    usleep(300 * 1000);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        /* a child that hangs fails at the alarm */
        alarm(10);
        ut_run_for(0.3);
        if (dns_answers != 0 || req_answers != 0) {
            fprintf(stderr, "child: dns_answers=%d req_answers=%d, expected none\n", dns_answers, req_answers);
            _exit(1);
        }
        /* the pools of the child, started for it, still answer. TSan does
         * not support new threads after a fork of a process that has
         * threads: the child would be ended by it */
# ifndef __SANITIZE_THREAD__
        CHECK(nw_dns_resolve("localhost", 80, on_resolved, NULL) != NULL);
        CHECK(nw_req_get("http://127.0.0.1:1/", 2.0, on_response, NULL) != NULL);
        for (int i = 0; i < 300 && (dns_answers == 0 || req_answers == 0); ++i)
            ut_run_for(0.01);
        if (dns_answers != 1 || req_answers != 1)
            _exit(2);
# endif
        nw_loop_release();
        _exit(0);
    }

    for (int i = 0; i < 300 && (dns_answers == 0 || req_answers == 0); ++i)
        ut_run_for(0.01);
    CHECK_EQ(dns_answers, 1);
    CHECK_EQ(req_answers, 1);

    int status;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status));
    CHECK_EQ(WEXITSTATUS(status), 0);

    nw_loop_release();
    return 0;
}
