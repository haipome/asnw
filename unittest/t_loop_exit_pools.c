/*
 * nw_loop_run returns when nothing is left to wait for, also on a thread
 * that has used nw_dns and nw_req: a lookup or a request on its way keeps
 * it running until its answer has come, the threads that do them do not.
 * the same after a fork, for the child: what the parent was waiting for
 * does not keep it running.
 *
 * Regression (fixed): once a thread had made a lookup or a request, its
 * nw_loop_run never returned by itself.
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
    /* a loop that hangs fails at the alarm */
    alarm(20);

    /* the run lasts until the answer, and no longer */
    CHECK(nw_dns_resolve("localhost", 80, on_resolved, NULL) != NULL);
    nw_loop_run();
    CHECK_EQ(dns_answers, 1);
    CHECK(nw_req_get("http://127.0.0.1:1/", 2.0, on_response, NULL) != NULL);
    nw_loop_run();
    CHECK_EQ(req_answers, 1);
    /* both pools are there, idle: nothing to wait for */
    nw_loop_run();

    /* a cancelled lookup is not answered; the run ends all the same */
    nw_dns_query *query = nw_dns_resolve("localhost", 80, on_resolved, NULL);
    CHECK(query != NULL);
    nw_dns_cancel(query);
    nw_loop_run();
    CHECK_EQ(dns_answers, 1);

    /* a fork with both on their way: the parent waits for its answers, the
     * child for nothing. not under valgrind: the resolver of the C library
     * keeps memory with the threads that did lookups, which are not in the
     * child, and valgrind reports it there */
    if (getenv("ASNW_UT_VALGRIND")) {
        nw_loop_release();
        return 0;
    }
    CHECK(nw_dns_resolve("localhost", 80, on_resolved, NULL) != NULL);
    CHECK(nw_req_get("http://127.0.0.1:1/", 2.0, on_response, NULL) != NULL);
    /* done by the threads, not yet delivered: still on their way for the
     * loop */
    usleep(300 * 1000);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        alarm(10);
        nw_loop_run();
        if (dns_answers != 1 || req_answers != 1)
            _exit(1);
        /* its own lookup, on threads of its own, is waited for. TSan does
         * not support new threads after a fork of a process that has
         * threads */
# ifndef __SANITIZE_THREAD__
        CHECK(nw_dns_resolve("localhost", 80, on_resolved, NULL) != NULL);
        nw_loop_run();
        if (dns_answers != 2)
            _exit(2);
# endif
        nw_loop_release();
        _exit(0);
    }
    while (dns_answers < 2 || req_answers < 2)
        nw_loop_run();
    int status;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status));
    CHECK_EQ(WEXITSTATUS(status), 0);

    nw_loop_release();
    return 0;
}
