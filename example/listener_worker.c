/*
 * Example: one listener process passes connections to worker processes.
 */

# include <stdio.h>
# include <stdlib.h>
# include <stdint.h>
# include <string.h>
# include <errno.h>
# include <error.h>
# include <unistd.h>

# include "nw_svr.h"
# include "nw_clt.h"

static uint32_t max_pkg_size = 10240;
static const char *inner_sock_cfg = "seqpacket@/tmp/test_worker.sock";

/* ---- both: the outer server, where the clients connect ---- */

static int outer_decode_pkg(nw_ses *ses, void *data, size_t max)
{
    char *s = data;
    for (size_t i = 0; i < max; ++i) {
        if (s[i] == '\n')
            return i + 1;
    }
    return 0;
}

/* the listener/worker channel is seqpacket: every packet is a full message */
static int inner_decode_pkg(nw_ses *ses, void *data, size_t max)
{
    return max;
}

/* the same bind in every process, each with callbacks of its own */
static nw_svr *outer_svr_create(nw_svr_bind *bind, nw_svr_type *type)
{
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.binds = bind;
    cfg.bind_count = 1;
    cfg.max_pkg_size = max_pkg_size;

    type->decode_pkg = outer_decode_pkg;
    return nw_svr_create(&cfg, type, NULL);
}

/* ---- the listener: accepts, and hands every connection to a worker ---- */

/* the workers that are connected to the listener */
static nw_svr *inner_svr;

/* one of the workers, at random; NULL if none is connected */
static nw_ses *pick_worker(void)
{
    if (inner_svr->ses_count == 0)
        return NULL;
    int n = rand() % inner_svr->ses_count;
    nw_svr_iterator iter;
    nw_svr_iter_init(&iter, inner_svr);
    nw_ses *curr = nw_svr_next(&iter);
    for (int i = 0; i < n && curr != NULL; ++i) {
        curr = nw_svr_next(&iter);
    }
    return curr;
}

static int listener_on_accept(nw_ses *ses, int sockfd, nw_addr *peer_addr)
{
    nw_ses *worker = pick_worker();
    if (worker == NULL) {
        printf("listener: no available worker\n");
        return -1;
    }
    if (nw_ses_send_fd(worker, sockfd) < 0) {
        return -1;
    }

    // close it after success send
    close(sockfd);

    return 0;
}

/* a server must have one, but here it is never called: every connection
 * goes to a worker before it can send anything */
static void listener_on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    return;
}

static void listener_on_error_msg(nw_ses *ses, const char *msg)
{
    printf("listener: outer error: %s\n", msg);
}

static void inner_svr_on_open(nw_ses *ses)
{
    printf("new worker connection\n");
}

static void inner_svr_on_close(nw_ses *ses)
{
    printf("worker connection close\n");
}

static void inner_svr_on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    return;
}

static void inner_svr_on_error_msg(nw_ses *ses, const char *msg)
{
    printf("listener error: %s\n", msg);
}

static int init_inner_svr(void)
{
    nw_svr_bind bind;
    if (nw_sock_addr_parse(inner_sock_cfg, &bind.addr, &bind.sock_type) < 0) {
        return -1;
    }

    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.binds = &bind;
    cfg.bind_count = 1;
    cfg.max_pkg_size = max_pkg_size;

    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = inner_decode_pkg;
    type.on_open = inner_svr_on_open;
    type.on_close = inner_svr_on_close;
    type.on_recv_pkg = inner_svr_on_recv_pkg;
    type.on_error_msg = inner_svr_on_error_msg;

    inner_svr = nw_svr_create(&cfg, &type, NULL);
    if (inner_svr == NULL) {
        return -1;
    }

    return 0;
}

static int init_listener(nw_svr_bind *bind)
{
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_accept = listener_on_accept;
    type.on_recv_pkg = listener_on_recv_pkg;
    type.on_error_msg = listener_on_error_msg;

    nw_svr *outer_svr = outer_svr_create(bind, &type);
    if (outer_svr == NULL) {
        printf("outer_svr_create fail\n");
        return -1;
    }
    if (nw_svr_start(outer_svr) < 0) {
        printf("nw_svr_start fail\n");
        return -1;
    }
    if (init_inner_svr() < 0) {
        printf("init_inner_svr fail\n");
        return -1;
    }
    if (nw_svr_start(inner_svr) < 0) {
        printf("nw_svr_start fail\n");
        return -1;
    }

    printf("listener start\n");

    return 0;
}

static int run_listener(nw_svr_bind *bind)
{
    if (init_listener(bind) < 0) {
        error(1, errno, "init listener fail");
    }
    if (daemon(true, true) < 0) {
        error(1, errno, "daemon fail");
    }
    nw_loop_run();

    return 0;
}

/* ---- a worker: gets connections from the listener and serves them ---- */

static int worker_id;
/* the connections the listener passed on end up here */
static nw_svr *outer_svr;

static void outer_on_open(nw_ses *ses)
{
    printf("worker: %d: new connection from: %s\n", worker_id, nw_sock_human_addr(&ses->peer_addr));
}

static void outer_on_close(nw_ses *ses)
{
    printf("worker: %d: connection: %s close\n", worker_id, nw_sock_human_addr(&ses->peer_addr));
}

static void outer_on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    printf("worker: %d, from: %s recv: %zu: %.*s", worker_id, nw_sock_human_addr(&ses->peer_addr),
            size, (int)size, (const char *)data);
    if (nw_ses_send(ses, data, size) < 0) {
        printf("nw_ses_send fail\n");
    }
}

static void outer_on_error_msg(nw_ses *ses, const char *msg)
{
    printf("worker: %d, outer error: %s\n", worker_id, msg);
}

static void inner_clt_on_connect(nw_ses *ses, bool result)
{
    if (result) {
        printf("worker: %d connect listener success\n", worker_id);
    } else {
        printf("worker: %d connect listener fail\n", worker_id);
    }
}

static void inner_clt_on_close(nw_ses *ses)
{
    printf("worker: %d connection with listener close\n", worker_id);
}

static void inner_clt_on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    return;
}

static void inner_clt_on_recv_fd(nw_ses *ses, int fd)
{
    if (nw_svr_add_fd(outer_svr, fd) < 0) {
        printf("worker: %d: nw_svr_add_fd fail\n", worker_id);
        close(fd);
    } else {
        printf("worker: %d recv fd success\n", worker_id);
    }
}

static void inner_clt_on_error_msg(nw_ses *ses, const char *msg)
{
    printf("worker: %d: clt error msg: %s\n", worker_id, msg);
}

static nw_clt *inner_clt_create(void)
{
    nw_addr addr;
    nw_clt_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (nw_sock_addr_parse(inner_sock_cfg, &addr, &cfg.sock_type) < 0) {
        return NULL;
    }
    cfg.addr_count = 1;
    cfg.addrs = &addr;
    cfg.max_pkg_size = max_pkg_size;

    nw_clt_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = inner_decode_pkg;
    type.on_connect = inner_clt_on_connect;
    type.on_close = inner_clt_on_close;
    type.on_recv_pkg = inner_clt_on_recv_pkg;
    type.on_recv_fd = inner_clt_on_recv_fd;
    type.on_error_msg = inner_clt_on_error_msg;

    return nw_clt_create(&cfg, &type, NULL);
}

/* the outer server is not started: it only takes the fds it is given */
static int run_worker(int id, nw_svr_bind *bind)
{
    worker_id = id;

    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_open = outer_on_open;
    type.on_close = outer_on_close;
    type.on_recv_pkg = outer_on_recv_pkg;
    type.on_error_msg = outer_on_error_msg;

    outer_svr = outer_svr_create(bind, &type);
    if (outer_svr == NULL) {
        error(1, errno, "init worker: %d fail", worker_id);
    }
    nw_clt *inner_clt = inner_clt_create();
    if (inner_clt == NULL) {
        error(1, errno, "init worker: %d fail", worker_id);
    }
    printf("worker: %d start\n", worker_id);

    if (nw_clt_start(inner_clt) < 0) {
        error(1, errno, "nw_clt_start fail");
    }
    if (daemon(true, true) < 0) {
        error(1, errno, "daemon fail");
    }
    nw_loop_run();

    return 0;
}

int main(int argc, char *argv[])
{
    if (argc != 3) {
        printf("usage: %s bind worker-num\n", argv[0]);
        return 0;
    }

    nw_svr_bind bind;
    if (nw_sock_addr_parse(argv[1], &bind.addr, &bind.sock_type) < 0) {
        printf("parse bind: %s fail\n", argv[1]);
        return 0;
    }
    if (bind.sock_type != SOCK_STREAM) {
        printf("not stream: %s\n", argv[1]);
        return 0;
    }
    size_t worker_num = atoi(argv[2]);
    if (worker_num == 0) {
        printf("invalid num: %s\n", argv[2]);
        return 1;
    }

    /* a child is a worker, and stays one; the parent goes on forking */
    for (size_t i = 0; i < worker_num; ++i) {
        int pid = fork();
        if (pid < 0) {
            error(1, errno, "fork error");
        } else if (pid == 0) {
            return run_worker(i + 1, &bind);
        }
    }

    return run_listener(&bind);
}
