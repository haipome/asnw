/*
 * reuse_port of nw_svr_cfg (SO_REUSEPORT): several servers listen on one
 * address and port, and the kernel spreads the connections over them. Each
 * would be a process of its own; for the kernel two sockets in one process
 * are the same thing, so the test needs one process only.
 *
 * Without it a second server on the same port can't bind, and it only works
 * if every server on the port has set it. A unix bind is not affected. The
 * switch is passed on by nw_http_svr and nw_ws_svr.
 */
# include <sys/socket.h>
# include "common.h"
# include "nw_http_svr.h"
# include "nw_ws_svr.h"

# define SERVERS 4

static int opens[SERVERS];

static void on_open(nw_ses *ses)
{
    nw_svr *svr = ses->svr;
    opens[(intptr_t)svr->privdata]++;
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

/* a server that is created but not started: binding is what nw_svr_start does */
static nw_svr *server(const char *proto, int port, bool reuse_port, int index)
{
    char addr[64];
    snprintf(addr, sizeof(addr), "%s@127.0.0.1:%d", proto, port);
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse(addr, &bind.addr, &bind.sock_type), 0);
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 1024;
    cfg.reuse_port = reuse_port;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = ut_line_decode;
    type.on_recv_pkg = on_recv_pkg;
    type.on_open = on_open;
    nw_svr *svr = nw_svr_create(&cfg, &type, (void *)(intptr_t)index);
    CHECK(svr != NULL);
    return svr;
}

static int connect_to(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    in.sin_port = htons(port);
    CHECK_EQ(connect(fd, (struct sockaddr *)&in, sizeof(in)), 0);
    return fd;
}

static int opened(void)
{
    int sum = 0;
    for (int i = 0; i < SERVERS; ++i)
        sum += opens[i];
    return sum;
}

/* make `count` connections, a few at a time, close them, and wait until the
 * servers have seen them all */
static void connect_many(int port, int count)
{
    int before = opened();
    int fds[20];
    for (int done = 0; done < count; ) {
        int n = 0;
        while (n < 20 && done < count) {
            fds[n++] = connect_to(port);
            done++;
        }
        ut_run_for(0.02);
        for (int i = 0; i < n; ++i)
            close(fds[i]);
    }
    for (int i = 0; i < 500 && opened() < before + count; ++i)
        ut_run_for(0.01);
}

static void on_request(nw_ses *ses, nw_http_request *req)
{
}

static nw_http_svr *http_server(int port, bool reuse_port)
{
    char addr[64];
    snprintf(addr, sizeof(addr), "tcp@127.0.0.1:%d", port);
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse(addr, &bind.addr, &bind.sock_type), 0);
    nw_http_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.reuse_port = reuse_port;
    nw_http_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_request = on_request;
    nw_http_svr *svr = nw_http_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    return svr;
}

static void on_message(nw_ses *ses, bool binary, void *data, size_t size)
{
}

static nw_ws_svr *ws_server(int port, bool reuse_port)
{
    char addr[64];
    snprintf(addr, sizeof(addr), "tcp@127.0.0.1:%d", port);
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse(addr, &bind.addr, &bind.sock_type), 0);
    nw_ws_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.reuse_port = reuse_port;
    nw_ws_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_message = on_message;
    nw_ws_svr *svr = nw_ws_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    return svr;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);

    /* several servers on one port, and every one of them gets its share */
    nw_svr *svrs[SERVERS];
    svrs[0] = server("tcp", 0, true, 0);
    CHECK_EQ(nw_svr_start(svrs[0]), 0);
    int port = ut_svr_port(svrs[0], 0);
    for (int i = 1; i < SERVERS; ++i) {
        svrs[i] = server("tcp", port, true, i);
        CHECK_EQ(nw_svr_start(svrs[i]), 0);
    }
    int total = 400;
    connect_many(port, total);
    CHECK_EQ(opened(), total);
    for (int i = 0; i < SERVERS; ++i) {
        printf("server %d: %d connections\n", i, opens[i]);
        /* 100 each on average. so few as 30 is out of the question for a
         * fair share, and far from what one server taking most would leave */
        CHECK(opens[i] >= 30);
    }

    /* one of them goes away: the others carry on with all of it */
    nw_svr_release(svrs[SERVERS - 1]);
    memset(opens, 0, sizeof(opens));
    connect_many(port, 150);
    CHECK_EQ(opened(), 150);
    for (int i = 0; i < SERVERS - 1; ++i)
        CHECK(opens[i] >= 10);
    CHECK_EQ(opens[SERVERS - 1], 0);

    /* a server that has not set it can't join them */
    nw_svr *plain = server("tcp", port, false, 0);
    CHECK_EQ(nw_svr_start(plain), -1);
    CHECK_EQ(errno, EADDRINUSE);
    nw_svr_release(plain);
    for (int i = 0; i < SERVERS - 1; ++i)
        nw_svr_release(svrs[i]);

    /* the default: the port belongs to the first server, whatever the
     * second one has set */
    nw_svr *first = server("tcp", 0, false, 0);
    CHECK_EQ(nw_svr_start(first), 0);
    port = ut_svr_port(first, 0);
    for (int reuse_port = 0; reuse_port <= 1; ++reuse_port) {
        nw_svr *second = server("tcp", port, reuse_port, 1);
        CHECK_EQ(nw_svr_start(second), -1);
        CHECK_EQ(errno, EADDRINUSE);
        nw_svr_release(second);
    }
    nw_svr_release(first);

    /* udp has it too */
    nw_svr *udp1 = server("udp", 0, true, 0);
    CHECK_EQ(nw_svr_start(udp1), 0);
    nw_addr local;
    CHECK_EQ(nw_sock_local_addr(udp1->binds[0].sockfd, &local), 0);
    nw_svr *udp2 = server("udp", ntohs(local.in.sin_port), true, 1);
    CHECK_EQ(nw_svr_start(udp2), 0);
    nw_svr_release(udp1);
    nw_svr_release(udp2);

    /* a unix bind works as before with the switch on */
    char path[128];
    ut_unix_cfg(path, sizeof(path), "stream", "reuse.sock");
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse(path, &bind.addr, &bind.sock_type), 0);
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 1024;
    cfg.reuse_port = true;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = ut_line_decode;
    type.on_recv_pkg = on_recv_pkg;
    nw_svr *un = nw_svr_create(&cfg, &type, NULL);
    CHECK(un != NULL);
    CHECK_EQ(nw_svr_start(un), 0);
    nw_svr_release(un);

    /* nw_http_svr passes it on */
    nw_http_svr *http1 = http_server(0, true);
    CHECK_EQ(nw_http_svr_start(http1), 0);
    port = ut_svr_port(http1->raw_svr, 0);
    nw_http_svr *http2 = http_server(port, true);
    CHECK_EQ(nw_http_svr_start(http2), 0);
    nw_http_svr *http3 = http_server(port, false);
    CHECK_EQ(nw_http_svr_start(http3), -1);
    nw_http_svr_release(http1);
    nw_http_svr_release(http2);
    nw_http_svr_release(http3);

    /* and so does nw_ws_svr */
    nw_ws_svr *ws1 = ws_server(0, true);
    CHECK_EQ(nw_ws_svr_start(ws1), 0);
    port = ut_svr_port(ws1->raw_svr, 0);
    nw_ws_svr *ws2 = ws_server(port, true);
    CHECK_EQ(nw_ws_svr_start(ws2), 0);
    nw_ws_svr *ws3 = ws_server(port, false);
    CHECK_EQ(nw_ws_svr_start(ws3), -1);
    nw_ws_svr_release(ws1);
    nw_ws_svr_release(ws2);
    nw_ws_svr_release(ws3);

    nw_loop_release();
    return 0;
}
