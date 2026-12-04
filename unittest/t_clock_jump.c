/*
 * The time of day is set forward an hour, then back two (by the preload
 * library unittest/preload/clock_jump.c, in this process only). The
 * timeouts of a server measure on nw_loop_monotonic and don't see it: an idle
 * connection and one with a deadline stay until their time is up, and an
 * rpc client and server keep their connection, heartbeats and all.
 * With ev_now, the first jump closed every idle connection at once and the
 * second kept them for an hour.
 *
 * The sanitizers want to be loaded first and refuse a preload library:
 * under them the test is skipped. Under valgrind it runs, unchecked, in the
 * process it starts again.
 */
# include <libgen.h>
# include <limits.h>
# include <sys/socket.h>
# include <netinet/in.h>
# include "common.h"
# include "ut_rpc_svr.h"
# include "ut_rpc_clt.h"

# if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)

int main(void)
{
    printf("skipped: the sanitizers don't take a preload library\n");
    return 0;
}

# else

static int dec(nw_ses *ses, void *data, size_t max)
{
    return max;
}

static void on_recv(nw_ses *ses, void *data, size_t size)
{
}

/* the second connection gets a deadline */
static int opens;
static void on_open(nw_ses *ses)
{
    if (++opens == 2)
        nw_svr_set_deadline(ses->svr, ses, 3.0);
}

static int rpc_connects;
static void rpc_on_connect(nw_ses *ses, bool result)
{
    if (result)
        rpc_connects++;
}

static int rpc_closes;
static void rpc_on_close(nw_ses *ses)
{
    rpc_closes++;
}

static void rpc_on_recv(nw_ses *ses, rpc_pkg *pkg)
{
}

static bool open_peer(int fd)
{
    char c;
    ssize_t n = recv(fd, &c, 1, MSG_DONTWAIT);
    return n < 0 && errno == EAGAIN;
}

int main(int argc, char *argv[])
{
    if (getenv("ASNW_CLOCK_JUMP") == NULL) {
        /* again, with the clock that jumps */
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s", argv[0]);
        char lib[PATH_MAX + 32];
        snprintf(lib, sizeof(lib), "%s/clock_jump.so", dirname(path));
        CHECK(access(lib, R_OK) == 0);
        setenv("LD_PRELOAD", lib, 1);
        setenv("ASNW_CLOCK_JUMP", "1", 1);
        execv(argv[0], argv);
        perror("execv");
        return 1;
    }
    double begin = nw_loop_monotonic();
    double begin_day = ev_time();
    double begin_time = nw_loop_now();

    /* a server whose connections time out after 3 silent seconds */
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 1024;
    cfg.idle_timeout = 3.0;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = dec;
    type.on_recv_pkg = on_recv;
    type.on_open = on_open;
    nw_svr *svr = nw_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_svr_start(svr), 0);
    nw_addr addr;
    CHECK_EQ(nw_sock_local_addr(svr->binds[0].sockfd, &addr), 0);
    int idle = socket(AF_INET, SOCK_STREAM, 0);
    CHECK_EQ(connect(idle, NW_SOCKADDR(&addr), sizeof(addr.in)), 0);
    ut_run_for(0.05);
    int timed = socket(AF_INET, SOCK_STREAM, 0);
    CHECK_EQ(connect(timed, NW_SOCKADDR(&addr), sizeof(addr.in)), 0);
    ut_run_for(0.05);
    CHECK_EQ(svr->ses_count, 2);

    /* an rpc server and client, with their heartbeats of 3 seconds */
    nw_svr_bind rbind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &rbind.addr, &rbind.sock_type), 0);
    rpc_svr_cfg rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.bind_count = 1;
    rcfg.binds = &rbind;
    rcfg.max_pkg_size = 1024;
    rpc_svr_type rtype;
    memset(&rtype, 0, sizeof(rtype));
    rtype.on_recv_pkg = rpc_on_recv;
    rtype.on_close = rpc_on_close;
    rpc_svr *rsvr = rpc_svr_create(&rcfg, &rtype, NULL);
    CHECK(rsvr != NULL);
    CHECK_EQ(rpc_svr_start(rsvr), 0);
    nw_addr raddr;
    CHECK_EQ(nw_sock_local_addr(rsvr->raw_svr->binds[0].sockfd, &raddr), 0);
    rpc_clt_cfg ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.name = "jump";
    ccfg.addr_count = 1;
    ccfg.addrs = &raddr;
    ccfg.sock_type = SOCK_STREAM;
    ccfg.max_pkg_size = 1024;
    rpc_clt_type ctype;
    memset(&ctype, 0, sizeof(ctype));
    ctype.on_recv_pkg = rpc_on_recv;
    ctype.on_connect = rpc_on_connect;
    rpc_clt *clt = rpc_clt_create(&ccfg, &ctype, NULL);
    CHECK(clt != NULL);
    CHECK_EQ(rpc_clt_start(clt), 0);

    /* through both jumps, and before the 3 seconds are up */
    ut_run_for(2.6 - (nw_loop_monotonic() - begin));
    double day = ev_time() - begin_day;
    double lived = nw_loop_monotonic() - begin;
    fprintf(stderr, "after %.1fs: the time of day moved %.0fs, 2 connections %s\n",
            lived, day, open_peer(idle) && open_peer(timed) ? "open" : "closed");
    /* the clock did jump, or this test would show nothing; nw_loop_now,
     * the time of day, went with it */
    CHECK(day < -3000);
    CHECK(nw_loop_now() - begin_time < -3000);
    CHECK(open_peer(idle));
    CHECK(open_peer(timed));
    CHECK_EQ(svr->ses_count, 2);

    /* their time is up now, and not in an hour */
    ut_run_for(4.6 - (nw_loop_monotonic() - begin));
    fprintf(stderr, "after %.1fs: %u connections left\n", nw_loop_monotonic() - begin, svr->ses_count);
    CHECK_EQ(svr->ses_count, 0);
    CHECK(!open_peer(idle));
    CHECK(!open_peer(timed));

    /* the rpc connection lived through it all */
    CHECK(rpc_clt_connected(clt));
    CHECK_EQ(rpc_connects, 1);
    CHECK_EQ(rpc_closes, 0);
    CHECK_EQ(rsvr->raw_svr->ses_count, 1);

    close(idle);
    close(timed);
    rpc_clt_release(clt);
    ut_run_for(0.05);
    rpc_svr_release(rsvr);
    nw_svr_release(svr);
    return 0;
}

# endif
