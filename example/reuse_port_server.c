/*
 * Description: example: a server that is several processes on one port.
 *              reuse_port_server 4 'tcp@127.0.0.1:1234'
 *              nc 127.0.0.1 1234          (in a few terminals)
 *
 * every worker is a process with a nw_svr of its own, listening on the same
 * address with reuse_port set, and the kernel gives each new connection to
 * one of them. a line a client sends comes back with the name of the worker
 * that has it.
 *
 * what it is here to show: the workers share nothing, not even the
 * listening socket, so one of them can fail without the others noticing.
 * kill a worker (its pid is printed) and only its own clients lose their
 * connection; the parent starts another one, which takes its place on the
 * port.
 *
 * the three ways to have several workers, see "Several workers" in the
 * README: threads (hub_server.c), processes that each listen (this one),
 * and processes that are handed their connections (listener_worker.c).
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <signal.h>
# include <unistd.h>
# include <sys/prctl.h>
# include <sys/wait.h>

# include "nw_svr.h"

/* exit code of a worker that could not start: starting it again is no use */
# define EXIT_CANNOT_START 2

static int worker_index;

static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    char *end = memchr(data, '\n', max);
    return end ? end - (char *)data + 1 : 0;
}

static void on_open(nw_ses *ses)
{
    nw_svr *svr = ses->svr;
    printf("worker %d: new connection %s, %u now\n", worker_index, nw_sock_human_addr(&ses->peer_addr), svr->ses_count);
}

static void on_close(nw_ses *ses)
{
    printf("worker %d: connection %s closed\n", worker_index, nw_sock_human_addr(&ses->peer_addr));
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    char line[1200];
    int len = snprintf(line, sizeof(line), "worker %d (pid %d): %.*s", worker_index, (int)getpid(), (int)size, (char *)data);
    nw_ses_send(ses, line, len);
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    printf("worker %d: error: %s, peer: %s\n", worker_index, msg, nw_sock_human_addr(&ses->peer_addr));
}

/* a worker: an ordinary server, which does not know that there are others */
static void worker(int index, int bind_count, nw_svr_bind *binds, pid_t parent)
{
    worker_index = index;
    /* go when the parent goes, however it went */
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() != parent)
        exit(0);

    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = bind_count;
    cfg.binds = binds;
    cfg.max_pkg_size = 1024;
    cfg.buf_limit = 1024;
    /* the one line that makes it work: without it the second worker could
     * not bind */
    cfg.reuse_port = true;

    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = decode_pkg;
    type.on_open = on_open;
    type.on_close = on_close;
    type.on_recv_pkg = on_recv_pkg;
    type.on_error_msg = on_error_msg;

    nw_svr *svr = nw_svr_create(&cfg, &type, NULL);
    if (svr == NULL) {
        printf("worker %d: nw_svr_create fail\n", index);
        exit(EXIT_CANNOT_START);
    }
    if (nw_svr_start(svr) < 0) {
        printf("worker %d: nw_svr_start fail: %m\n", index);
        exit(EXIT_CANNOT_START);
    }

    printf("worker %d start, pid %d\n", index, (int)getpid());
    nw_loop_run();
    exit(0);
}

/* fork before anything of asnw is used: a child takes neither the threads
 * nor a usable loop of its parent with it. here the parent uses none */
static pid_t start_worker(int index, int bind_count, nw_svr_bind *binds)
{
    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        printf("fork fail: %m\n");
        exit(1);
    }
    if (pid == 0)
        worker(index, bind_count, binds, parent);
    return pid;
}

int main(int argc, char *argv[])
{
    if (argc < 3) {
        printf("usage: %s workers bind...\n", argv[0]);
        exit(0);
    }
    int worker_count = atoi(argv[1]);
    if (worker_count <= 0 || worker_count > 1024) {
        printf("invalid workers: %s\n", argv[1]);
        exit(0);
    }

    int bind_count = argc - 2;
    nw_svr_bind *binds = calloc(bind_count, sizeof(nw_svr_bind));
    for (int i = 0; i < bind_count; ++i) {
        if (nw_sock_addr_parse(argv[i + 2], &binds[i].addr, &binds[i].sock_type) < 0) {
            printf("parse bind: %s fail\n", argv[i + 2]);
            exit(0);
        }
        /* reuse_port is for tcp and udp: two processes can't listen on one
         * unix address */
        if (binds[i].addr.family != AF_INET && binds[i].addr.family != AF_INET6) {
            printf("not a tcp or udp address: %s\n", argv[i + 2]);
            exit(0);
        }
    }

    /* line by line, so that what the processes print does not get mixed up
     * or printed twice */
    setlinebuf(stdout);

    pid_t *pids = calloc(worker_count, sizeof(pid_t));
    for (int i = 0; i < worker_count; ++i)
        pids[i] = start_worker(i, bind_count, binds);

    /* the parent only watches: a worker that dies is replaced */
    for (;;) {
        int status;
        pid_t pid = wait(&status);
        if (pid < 0)
            break;
        int index = -1;
        for (int i = 0; i < worker_count; ++i) {
            if (pids[i] == pid)
                index = i;
        }
        if (index < 0)
            continue;
        if (WIFEXITED(status) && WEXITSTATUS(status) == EXIT_CANNOT_START) {
            printf("worker %d can't start, giving up\n", index);
            exit(1);
        }
        printf("worker %d (pid %d) is gone, starting another\n", index, (int)pid);
        sleep(1);
        pids[index] = start_worker(index, bind_count, binds);
    }

    return 0;
}
