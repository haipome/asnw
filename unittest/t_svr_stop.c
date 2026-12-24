/*
 * nw_http_svr_stop, nw_ws_svr_stop and rpc_svr_stop, each without threads
 * and with: after it a new connection is not served any more, and one
 * that was open is.
 */
# include <sys/socket.h>
# include <netinet/in.h>
# include "common.h"
# include "nw_http_svr.h"
# include "nw_ws_svr.h"
# include "ut_rpc_svr.h"

static int connect_tcp(int port)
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

/* send, and see whether anything comes back in a while */
static bool served(int fd, const void *data, size_t size)
{
    CHECK_EQ(send(fd, data, size, 0), (ssize_t)size);
    for (int i = 0; i < 40; ++i) {
        ut_run_for(0.01);
        char buf[1024];
        ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n > 0)
            return true;
        CHECK(n < 0);       /* not closed either */
    }
    return false;
}

/* ---- http ---- */

static void on_request(nw_ses *ses, nw_http_request *req)
{
    nw_http_reply_body(ses, 200, "text/plain", "ok", 2);
}

static void test_http(uint32_t threads)
{
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_http_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.thread_count = threads;
    nw_http_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_request = on_request;
    nw_http_svr *svr = nw_http_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_http_svr_start(svr), 0);
    int port = ut_svr_port(threads ? svr->hub->acceptor : svr->raw_svr, 0);

    const char *get = "GET / HTTP/1.1\r\nHost: test\r\n\r\n";
    int fd = connect_tcp(port);
    CHECK(served(fd, get, strlen(get)));
    CHECK_EQ(nw_http_svr_stop(svr), 0);
    int late = connect_tcp(port);
    CHECK(!served(late, get, strlen(get)));
    CHECK(served(fd, get, strlen(get)));
    close(late);
    nw_http_svr_release(svr);
    close(fd);
}

/* ---- websocket ---- */

static void on_message(nw_ses *ses, bool binary, void *data, size_t size)
{
    nw_ws_send_text(ses, "pong");
}

static void test_ws(uint32_t threads)
{
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_ws_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.thread_count = threads;
    nw_ws_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_message = on_message;
    nw_ws_svr *svr = nw_ws_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_ws_svr_start(svr), 0);
    int port = ut_svr_port(threads ? svr->hub->acceptor : svr->raw_svr, 0);

    const char *upgrade = "GET /ws HTTP/1.1\r\nHost: test\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    /* a masked text frame, with a mask of zeros */
    const char ping[10] = "\x81\x84\0\0\0\0ping";
    int fd = connect_tcp(port);
    CHECK(served(fd, upgrade, strlen(upgrade)));
    CHECK(served(fd, ping, sizeof(ping)));
    CHECK_EQ(nw_ws_svr_stop(svr), 0);
    int late = connect_tcp(port);
    CHECK(!served(late, upgrade, strlen(upgrade)));
    CHECK(served(fd, ping, sizeof(ping)));
    close(late);
    nw_ws_svr_release(svr);
    close(fd);
}

/* ---- rpc ---- */

static void on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    pkg->pkg_type = RPC_PKG_TYPE_REPLY;
    rpc_send(ses, pkg);
}

static void test_rpc(uint32_t threads)
{
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    rpc_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_pkg_size = 4096;
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.thread_count = threads;
    rpc_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_recv_pkg = on_recv_pkg;
    rpc_svr *svr = rpc_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(rpc_svr_start(svr), 0);
    int port = ut_svr_port(threads ? svr->hub->acceptor : svr->raw_svr, 0);

    /* a request as it goes over the wire, put together by rpc_pack in
     * the buffer of this thread. the server sends from other threads or,
     * without threads, into this very buffer: keep a copy */
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = 1;
    pkg.pkg_type = RPC_PKG_TYPE_REQUEST;
    pkg.body = "ping";
    pkg.body_size = 4;
    char request[128];
    uint32_t size = 0;
    void *packed = rpc_pack(&pkg, &size);
    CHECK(packed != NULL);
    CHECK_EQ(size, RPC_PKG_HEAD_SIZE + 4);
    memcpy(request, packed, size);
    /* the same buffer every time */
    CHECK(rpc_pack(&pkg, &size) == packed);
    CHECK(memcmp(packed, request, size) == 0);

    int fd = connect_tcp(port);
    CHECK(served(fd, request, size));
    CHECK_EQ(rpc_svr_stop(svr), 0);
    int late = connect_tcp(port);
    CHECK(!served(late, request, size));
    CHECK(served(fd, request, size));
    close(late);
    rpc_svr_release(svr);
    close(fd);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    for (uint32_t threads = 0; threads <= 2; threads += 2) {
        test_http(threads);
        test_ws(threads);
        test_rpc(threads);
    }
    nw_loop_release();
    return 0;
}
