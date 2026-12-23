/*
 * a send that fails on a connection calls nothing from inside: it returns
 * -1, the session and its privdata stay good until the running callback
 * has returned, and then on_error_msg and on_close are called, once each
 * (regression: the connection was closed inside nw_ses_send, so the caller
 * was left with a session that was gone, and a walk through a list that
 * on_close changes skipped some of it).
 */
# include <sys/socket.h>
# include <sys/un.h>
# include "common.h"

# define PIECE  1000
# define N      8

static nw_svr *svr;
static char proto[16];
static nw_addr addr;
static int sock_type;

static nw_ses *list[N + 1];             /* on_close takes them out of it */
static int list_count;
static int open_count, recv_count, close_count, error_count, drain_count;
static char last_error[128];
static bool fail_on_open, fail_on_drain, close_on_fail;
static nw_ses *last_ses;

/* send until the queue is full. nothing may be called from in here */
static void fill(nw_ses *ses)
{
    static char data[PIECE];
    int closes = close_count, errors = error_count;
    int count = 0;
    while (nw_ses_send(ses, data, sizeof(data)) == 0)
        CHECK(++count < 100000);
    CHECK_EQ(close_count, closes);
    CHECK_EQ(error_count, errors);
    CHECK_EQ(errno, ENOBUFS);
}

/* what can be done with a session that a send has just failed on */
static void check_failed(nw_ses *ses)
{
    int closes = close_count, errors = error_count;
    CHECK_EQ(*(uint64_t *)ses->privdata, ses->id);
    CHECK(nw_svr_get(svr, ses->id) == ses);
    CHECK_EQ(nw_ses_send(ses, "x\n", 2), -1);
    CHECK_EQ(nw_svr_send(svr, ses->id, "x\n", 2), -1);
    CHECK_EQ(nw_ses_send_fd(ses, 0), -1);
    /* none of these brings it back, or puts its end off */
    nw_ses_pause_read(ses);
    nw_ses_resume_read(ses);
    nw_svr_shutdown(svr, ses);
    CHECK_EQ(nw_ses_send(ses, "x\n", 2), -1);
    CHECK_EQ(close_count, closes);
    CHECK_EQ(error_count, errors);
}

static void on_open(nw_ses *ses)
{
    uint64_t *id = malloc(sizeof(uint64_t));
    CHECK(id != NULL);
    *id = ses->id;
    ses->privdata = id;
    open_count++;
    last_ses = ses;
    CHECK(list_count < N + 1);
    list[list_count++] = ses;
    if (fail_on_open) {
        fill(ses);
        check_failed(ses);
    }
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    recv_count++;
    if (memcmp(data, "fill\n", size) == 0) {
        fill(ses);
        check_failed(ses);
    } else if (memcmp(data, "gone\n", size) == 0) {
        CHECK_EQ(nw_ses_send(ses, "hello\n", 6), -1);
        CHECK_EQ(errno, EPIPE);
        check_failed(ses);
    } else {
        CHECK_EQ(nw_ses_send(ses, data, size), 0);
        return;
    }
    if (close_on_fail) {
        int closes = close_count;
        nw_svr_close(svr, ses);
        CHECK_EQ(close_count, closes + 1);
    }
}

static void on_drain(nw_ses *ses)
{
    drain_count++;
    if (fail_on_drain) {
        fill(ses);
        check_failed(ses);
    }
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    error_count++;
    CHECK_EQ(*(uint64_t *)ses->privdata, ses->id);
    snprintf(last_error, sizeof(last_error), "%s", msg);
}

static void on_close(nw_ses *ses)
{
    close_count++;
    CHECK_EQ(*(uint64_t *)ses->privdata, ses->id);
    free(ses->privdata);
    ses->privdata = NULL;
    for (int i = 0; i < list_count; ++i) {
        if (list[i] == ses) {
            list[i] = list[--list_count];
            return;
        }
    }
    CHECK(!"in the list");
}

static void reset(void)
{
    open_count = recv_count = close_count = error_count = drain_count = 0;
    fail_on_open = fail_on_drain = close_on_fail = false;
    last_error[0] = 0;
}

static nw_svr *start(void)
{
    char cfg_str[128], name[32];
    snprintf(name, sizeof(name), "fail-%s.sock", proto);
    ut_unix_cfg(cfg_str, sizeof(cfg_str), proto, name);
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse(cfg_str, &bind.addr, &bind.sock_type), 0);
    addr = bind.addr;
    sock_type = bind.sock_type;
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 1024;
    cfg.buf_limit = 4;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = ut_line_decode;
    type.on_recv_pkg = on_recv_pkg;
    type.on_open = on_open;
    type.on_close = on_close;
    type.on_drain = on_drain;
    type.on_error_msg = on_error_msg;
    nw_svr *s = nw_svr_create(&cfg, &type, NULL);
    CHECK(s != NULL);
    CHECK_EQ(nw_svr_start(s), 0);
    return s;
}

/* a client that is not of the library: it reads when it is told to */
static int dial(void)
{
    int fd = socket(AF_UNIX, sock_type, 0);
    CHECK(fd >= 0);
    CHECK_EQ(connect(fd, NW_SOCKADDR(&addr), addr.addrlen), 0);
    return fd;
}

static void say(int fd, const char *text)
{
    CHECK_EQ(send(fd, text, strlen(text), 0), strlen(text));
}

/* the connection works: it is not hit by what was left of another */
static void check_echo(int fd)
{
    char buf[16];
    say(fd, "echo\n");
    ut_run_for(0.05);
    CHECK_EQ(recv(fd, buf, sizeof(buf), MSG_DONTWAIT), 5);
    CHECK(memcmp(buf, "echo\n", 5) == 0);
}

static void test_queue_full(void)
{
    /* the messages behind the one whose answer failed are not delivered:
     * not of the same read, not of a later one */
    reset();
    int fd = dial();
    say(fd, "fill\nafter\n");
    say(fd, "later\n");
    ut_run_for(0.05);
    CHECK_EQ(open_count, 1);
    CHECK_EQ(recv_count, 1);
    CHECK_EQ(error_count, 1);
    CHECK(strcmp(last_error, "no send buf") == 0);
    CHECK_EQ(close_count, 1);
    CHECK_EQ(svr->ses_count, 0);
    close(fd);

    /* from on_open, before anything was read */
    reset();
    fail_on_open = true;
    fd = dial();
    say(fd, "after\n");
    ut_run_for(0.05);
    CHECK_EQ(open_count, 1);
    CHECK_EQ(recv_count, 0);
    CHECK_EQ(error_count, 1);
    CHECK_EQ(close_count, 1);
    close(fd);

    /* from on_drain */
    reset();
    fd = dial();
    ut_run_for(0.05);
    static char data[PIECE];
    while (nw_ses_pending(last_ses) == 0)
        CHECK_EQ(nw_ses_send(last_ses, data, sizeof(data)), 0);
    fail_on_drain = true;
    static char sink[1024 * 1024];
    while (recv(fd, sink, sizeof(sink), MSG_DONTWAIT) > 0) {
    }
    ut_run_for(0.05);
    CHECK_EQ(drain_count, 1);
    CHECK_EQ(error_count, 1);
    CHECK_EQ(close_count, 1);
    close(fd);
}

static void test_peer_gone(void)
{
    reset();
    int fd = dial();
    say(fd, "gone\nafter\n");
    close(fd);
    ut_run_for(0.05);
    CHECK_EQ(recv_count, 1);
    CHECK_EQ(error_count, 1);
    CHECK(strstr(last_error, strerror(EPIPE)) != NULL);
    CHECK_EQ(close_count, 1);
    CHECK_EQ(svr->ses_count, 0);
}

/* a list of one's own, that on_close changes */
static void test_walk(void)
{
    reset();
    int fds[N];
    for (int i = 0; i < N; ++i)
        fds[i] = dial();
    ut_run_for(0.05);
    CHECK_EQ(list_count, N);
    for (int i = 0; i < N; i += 2)
        close(fds[i]);

    int sent = 0;
    for (int i = 0; i < list_count; ++i) {
        if (nw_ses_send(list[i], "news\n", 5) == 0)
            sent++;
    }
    CHECK_EQ(sent, N / 2);
    CHECK_EQ(list_count, N);
    CHECK_EQ(close_count, 0);
    /* all of them again: the broken ones are passed over */
    CHECK_EQ(nw_svr_broadcast(svr, "news\n", 5), N / 2);
    CHECK_EQ(close_count, 0);

    ut_run_for(0.05);
    CHECK_EQ(list_count, N / 2);
    CHECK_EQ(close_count, N / 2);
    CHECK_EQ(error_count, N / 2);
    for (int i = 1; i < N; i += 2) {
        char buf[16];
        CHECK_EQ(recv(fds[i], buf, 5, MSG_DONTWAIT), 5);
        CHECK_EQ(recv(fds[i], buf, 5, MSG_DONTWAIT), 5);
        close(fds[i]);
    }
    ut_run_for(0.05);
    CHECK_EQ(close_count, N);
    CHECK_EQ(list_count, 0);
}

/* closed by the program before the loop gets to it: on_close comes at
 * once, and nothing of the failure is left for the next connection, which
 * gets the same memory */
static void test_close_first(void)
{
    reset();
    close_on_fail = true;
    int fd = dial();
    say(fd, "fill\nafter\n");
    int next = dial();
    ut_run_for(0.05);
    CHECK_EQ(recv_count, 1);
    CHECK_EQ(close_count, 1);
    CHECK_EQ(error_count, 0);
    CHECK_EQ(open_count, 2);
    check_echo(next);
    close(fd);

    /* the same outside of the loop */
    CHECK_EQ(list_count, 1);
    nw_ses *ses = list[0];
    fill(ses);
    nw_svr_close(svr, ses);
    CHECK_EQ(close_count, 2);
    close(next);
    next = dial();
    ut_run_for(0.05);
    CHECK_EQ(open_count, 3);
    check_echo(next);
    CHECK_EQ(close_count, 2);
    CHECK_EQ(error_count, 0);
    close(next);
    ut_run_for(0.05);
    CHECK_EQ(close_count, 3);
}

/* the loop does not run any more: on_close comes from the release */
static void test_release(void)
{
    reset();
    int fd = dial();
    ut_run_for(0.05);
    fill(list[0]);
    CHECK_EQ(close_count, 0);
    nw_svr_release(svr);
    CHECK_EQ(close_count, 1);
    CHECK_EQ(error_count, 0);
    ut_run_for(0.05);
    CHECK_EQ(close_count, 1);
    CHECK_EQ(error_count, 0);
    close(fd);
}

static nw_clt *clt;
static int clt_connects, clt_closes, clt_errors;
static bool clt_fail;

static void clt_on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

static void clt_send_fail(void)
{
    static char data[PIECE];
    int closes = clt_closes, errors = clt_errors;
    int count = 0;
    while (nw_ses_send(&clt->ses, data, sizeof(data)) == 0)
        CHECK(++count < 100000);
    CHECK_EQ(errno, ENOBUFS);
    CHECK_EQ(nw_ses_send(&clt->ses, data, sizeof(data)), -1);
    CHECK_EQ(clt_closes, closes);
    CHECK_EQ(clt_errors, errors);
    CHECK(nw_clt_connected(clt));
}

static void clt_on_connect(nw_ses *ses, bool result)
{
    CHECK(result);
    clt_connects++;
    if (clt_fail) {
        clt_fail = false;
        clt_send_fail();
    }
}

static void clt_on_close(nw_ses *ses)
{
    clt_closes++;
}

static void clt_on_error_msg(nw_ses *ses, const char *msg)
{
    clt_errors++;
}

static void test_clt(void)
{
    /* a server that accepts and does not read */
    char cfg_str[128];
    ut_unix_cfg(cfg_str, sizeof(cfg_str), "stream", "deaf.sock");
    nw_addr deaf;
    CHECK_EQ(nw_sock_addr_parse(cfg_str, &deaf, &sock_type), 0);
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    CHECK_EQ(bind(lfd, NW_SOCKADDR(&deaf), deaf.addrlen), 0);
    CHECK_EQ(listen(lfd, 16), 0);

    nw_clt_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = ut_line_decode;
    type.on_recv_pkg = clt_on_recv_pkg;
    type.on_connect = clt_on_connect;
    type.on_close = clt_on_close;
    type.on_error_msg = clt_on_error_msg;
    nw_clt_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.addr_count = 1;
    cfg.addrs = &deaf;
    cfg.sock_type = SOCK_STREAM;
    cfg.max_pkg_size = 1024;
    cfg.buf_limit = 4;
    cfg.reconnect_timeout = 0.05;
    clt = nw_clt_create(&cfg, &type, NULL);
    CHECK(clt != NULL);

    /* lost, told once, and connected again */
    clt_fail = true;
    CHECK_EQ(nw_clt_start(clt), 0);
    ut_run_for(0.2);
    CHECK_EQ(clt_errors, 1);
    CHECK_EQ(clt_closes, 1);
    CHECK_EQ(clt_connects, 2);
    CHECK(nw_clt_connected(clt));

    /* stopped before the loop gets to it */
    clt_send_fail();
    CHECK_EQ(nw_clt_stop(clt), 0);
    CHECK_EQ(clt_closes, 2);
    ut_run_for(0.2);
    CHECK_EQ(clt_errors, 1);
    CHECK_EQ(clt_closes, 2);
    CHECK_EQ(clt_connects, 2);

    /* started again: the old connection is dropped, the new one is not
     * hit by its failure */
    CHECK_EQ(nw_clt_start(clt), 0);
    ut_run_for(0.1);
    CHECK_EQ(clt_connects, 3);
    clt_send_fail();
    CHECK_EQ(nw_clt_start(clt), 0);
    ut_run_for(0.1);
    CHECK_EQ(clt_connects, 4);
    CHECK_EQ(clt_errors, 1);
    CHECK_EQ(clt_closes, 2);
    CHECK(nw_clt_connected(clt));

    clt_send_fail();
    nw_clt_release(clt);
    ut_run_for(0.05);
    CHECK_EQ(clt_errors, 1);
    CHECK_EQ(clt_closes, 2);
    close(lfd);
}

/* a datagram that fails is told from inside the call, and closes nothing */
static void test_dgram(void)
{
    nw_clt_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = ut_line_decode;
    type.on_recv_pkg = clt_on_recv_pkg;
    type.on_error_msg = clt_on_error_msg;
    char cfg_str[64];
    snprintf(cfg_str, sizeof(cfg_str), "udp@127.0.0.1:%d", ut_free_port(SOCK_DGRAM));
    clt = ut_clt(cfg_str, &type, 1024, 0, NULL);
    CHECK_EQ(nw_clt_start(clt), 0);
    clt_errors = 0;
    static char big[70000];
    CHECK_EQ(nw_ses_send(&clt->ses, big, sizeof(big)), -1);
    CHECK_EQ(clt_errors, 1);
    CHECK_EQ(nw_ses_send(&clt->ses, "x\n", 2), 0);
    ut_run_for(0.05);
    CHECK(nw_clt_connected(clt));
    nw_clt_release(clt);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    const char *protos[] = { "stream", "seqpacket" };
    for (int i = 0; i < 2; ++i) {
        strcpy(proto, protos[i]);
        svr = start();
        test_queue_full();
        test_peer_gone();
        test_walk();
        test_close_first();
        test_release();
    }
    test_clt();
    test_dgram();
    return 0;
}
