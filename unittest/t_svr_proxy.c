/*
 * The PROXY protocol (proxy_protocol in the cfg): a connection opens once
 * its header has come, version 1 or 2, with the address of the client in
 * ses->peer_addr, and what came behind the header in the same read is
 * decoded as usual. Until then nothing sees it: not counted, not walked,
 * no broadcast. A header in pieces; LOCAL and UNKNOWN, which keep the
 * address of the socket; headers that are not valid, a client that sends
 * nothing or hangs up, a server released while connections wait: closed
 * with on_error_msg or silently, never with on_open or on_close, their
 * privdata freed. on_open may refuse by the address. With proxy_trusted,
 * one port takes both: the connections of a trusted proxy (127.0.0.2 here)
 * need a header, the others came straight and open at once, a header they
 * send being only data. ses->proxied tells which. Then nw_http_svr on threads
 * and nw_ws_svr, which pass the switch and the callback on.
 */
# include "common.h"
# include "nw_http_svr.h"
# include "nw_ws_svr.h"
# include "ut_rpc_svr.h"

static nw_svr *svr;
static int port;
static int open_count, close_count, alloc_count, free_count;
static char last_peer[NW_SOCK_HUMAN_ADDR_SIZE];
static char last_error[256];
static bool last_proxied;
static int error_count;

/* atomic: on the worker of a hub too, read on the main thread */
static void *on_privdata_alloc(void *s)
{
    __atomic_add_fetch(&alloc_count, 1, __ATOMIC_SEQ_CST);
    return malloc(8);
}

static void on_privdata_free(void *s, void *privdata)
{
    __atomic_add_fetch(&free_count, 1, __ATOMIC_SEQ_CST);
    free(privdata);
}

/* how many privdata were freed when the worker ended */
static int free_at_stop = -1;
static void on_hub_thread_stop(nw_hub *hub, uint32_t index)
{
    free_at_stop = __atomic_load_n(&free_count, __ATOMIC_SEQ_CST);
}

static void on_open(nw_ses *ses)
{
    open_count++;
    last_proxied = ses->proxied;
    nw_sock_human_addr_s(&ses->peer_addr, last_peer);
    /* refuse a client by its address */
    if (strcmp(nw_sock_ip(&ses->peer_addr), "198.51.100.66") == 0)
        nw_svr_close(ses->svr, ses);
}

static void on_close(nw_ses *ses)
{
    close_count++;
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    error_count++;
    snprintf(last_error, sizeof(last_error), "%s", msg);
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    nw_ses_send(ses, data, size);
}

/* the proxy to be believed, on the workers too */
static bool trust_local2(nw_ses *ses)
{
    char ip[NW_SOCK_IP_SIZE];
    return strcmp(nw_sock_ip_s(&ses->peer_addr, ip), "127.0.0.2") == 0;
}

/* from 127.0.0.2, which is local too */
static int dial_from(const char *src, int p)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    CHECK(inet_pton(AF_INET, src, &in.sin_addr) == 1);
    CHECK(bind(fd, (struct sockaddr *)&in, sizeof(in)) == 0);
    in.sin_port = htons(p);
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(connect(fd, (struct sockaddr *)&in, sizeof(in)) == 0);
    ut_run_for(0.02);
    return fd;
}

static int dial(int p)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_port = htons(p);
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(connect(fd, (struct sockaddr *)&in, sizeof(in)) == 0);
    ut_run_for(0.02);
    return fd;
}

static void put(int fd, const void *data, size_t size)
{
    CHECK_EQ(send(fd, data, size, MSG_NOSIGNAL), (ssize_t)size);
    ut_run_for(0.02);
}

/* what came back, at most size - 1 bytes, '\0' terminated */
static size_t take(int fd, char *buf, size_t size)
{
    size_t got = 0;
    for (int i = 0; i < 100 && got + 1 < size; ++i) {
        ssize_t n = recv(fd, buf + got, size - 1 - got, MSG_DONTWAIT);
        if (n > 0)
            got += n;
        else if (n == 0)
            break;
        ut_run_for(0.01);
        if (n < 0 && got > 0)
            break;
    }
    buf[got] = '\0';
    return got;
}

/* the server closed it */
static bool closed(int fd)
{
    char c;
    for (int i = 0; i < 100; ++i) {
        ssize_t n = recv(fd, &c, 1, MSG_DONTWAIT);
        if (n == 0 || (n < 0 && errno == ECONNRESET))
            return true;
        ut_run_for(0.01);
    }
    return false;
}

static size_t v2_header(uint8_t *h, uint8_t cmd, uint8_t fam, const void *addrs, size_t addrs_size, size_t extra)
{
    memcpy(h, "\r\n\r\n\0\r\nQUIT\n", 12);
    h[12] = 0x20 | cmd;
    h[13] = fam;
    size_t len = addrs_size + extra;
    h[14] = len >> 8;
    h[15] = len & 0xff;
    if (addrs_size > 0)
        memcpy(h + 16, addrs, addrs_size);
    memset(h + 16 + addrs_size, 0x20, extra);           /* a TLV, ignored */
    return 16 + len;
}

/* it is open and answers; peer NULL: the address of the socket */
static void expect_open(int fd, const char *peer)
{
    char buf[64];
    put(fd, "ping\n", 5);
    take(fd, buf, sizeof(buf));
    CHECK(strcmp(buf, "ping\n") == 0);
    if (peer == NULL)
        peer = "127.0.0.1:";
    if (strncmp(last_peer, peer, strlen(peer)) != 0) {
        fprintf(stderr, "peer %s, expected %s\n", last_peer, peer);
        exit(1);
    }
}

static void expect_refused(int fd, const char *why)
{
    int opens = open_count, closes = close_count;
    CHECK(closed(fd));
    close(fd);
    CHECK_EQ(open_count, opens);
    CHECK_EQ(close_count, closes);
    CHECK(strstr(last_error, "proxy protocol") != NULL);
    if (strstr(last_error, why) == NULL) {
        fprintf(stderr, "error %s, expected %s\n", last_error, why);
        exit(1);
    }
    CHECK_EQ(free_count, alloc_count - (int)svr->ses_count);
}

/* nw_http_svr on threads: the address the worker sees */
static void on_request(nw_ses *ses, nw_http_request *req)
{
    char *peer = nw_sock_human_addr(&ses->peer_addr);
    nw_http_reply_body(ses, 200, "text/plain", peer, strlen(peer));
}

/* nw_ws_svr: on_upgrade sees the client */
static char ws_peer[NW_SOCK_HUMAN_ADDR_SIZE];
static int on_upgrade(nw_ses *ses, nw_http_request *req)
{
    nw_sock_human_addr_s(&ses->peer_addr, ws_peer);
    return 0;
}

static void on_ws_message(nw_ses *ses, bool binary, void *data, size_t size)
{
}

/* rpc_svr: on_open sees what nw_svr says */
static int rpc_opens;
static bool rpc_proxied;
static void on_rpc_open(nw_ses *ses)
{
    rpc_opens++;
    rpc_proxied = ses->proxied;
}

static void on_rpc_pkg(nw_ses *ses, rpc_pkg *pkg)
{
}

int main(void)
{
    char buf[512];
    uint8_t h[256];
    int fd;

    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 1024;
    cfg.proxy_protocol = true;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = ut_line_decode;
    type.on_recv_pkg = on_recv_pkg;
    type.on_open = on_open;
    type.on_close = on_close;
    type.on_error_msg = on_error_msg;
    type.on_privdata_alloc = on_privdata_alloc;
    type.on_privdata_free = on_privdata_free;
    svr = nw_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_svr_start(svr), 0);
    port = ut_svr_port(svr, 0);

    /* version 1, with the first message in the same packet */
    fd = dial(port);
    const char *v1 = "PROXY TCP4 203.0.113.7 10.0.0.1 51234 80\r\nhello\n";
    put(fd, v1, strlen(v1));
    take(fd, buf, sizeof(buf));
    CHECK(strcmp(buf, "hello\n") == 0);
    CHECK(strcmp(last_peer, "203.0.113.7:51234") == 0);
    CHECK(last_proxied);
    CHECK_EQ(svr->ses_count, 1);
    close(fd);
    ut_run_for(0.02);
    CHECK_EQ(close_count, 1);

    fd = dial(port);
    const char *v1_6 = "PROXY TCP6 2001:db8::1 2001:db8::2 4000 443\r\n";
    put(fd, v1_6, strlen(v1_6));
    expect_open(fd, "[2001:db8::1]:4000");
    close(fd);

    /* UNKNOWN and LOCAL keep the address of the socket */
    fd = dial(port);
    put(fd, "PROXY UNKNOWN\r\n", 15);
    expect_open(fd, NULL);
    close(fd);
    fd = dial(port);
    put(fd, "PROXY UNKNOWN ff::1 ff::2 1 2\r\n", 31);
    expect_open(fd, NULL);
    close(fd);
    fd = dial(port);
    put(fd, h, v2_header(h, 0, 0, NULL, 0, 0));
    expect_open(fd, NULL);
    CHECK(last_proxied);
    close(fd);
    /* LOCAL with addresses all the same: they are not the client's */
    uint8_t local4[12] = { 192, 0, 2, 44, 10, 0, 0, 1, 0, 1, 0, 80 };
    fd = dial(port);
    put(fd, h, v2_header(h, 0, 0x11, local4, sizeof(local4), 0));
    expect_open(fd, NULL);
    close(fd);

    /* version 2, ipv4 with a TLV behind the addresses, and ipv6 */
    uint8_t a4[12] = { 192, 0, 2, 33, 10, 0, 0, 1, 0x1f, 0x90, 0, 80 };
    fd = dial(port);
    put(fd, h, v2_header(h, 1, 0x11, a4, sizeof(a4), 7));
    expect_open(fd, "192.0.2.33:8080");
    close(fd);
    uint8_t a6[36];
    memset(a6, 0, sizeof(a6));
    a6[0] = 0x20; a6[1] = 0x01; a6[2] = 0x0d; a6[3] = 0xb8; a6[15] = 0x09;
    a6[32] = 0x30; a6[33] = 0x39;
    fd = dial(port);
    put(fd, h, v2_header(h, 1, 0x21, a6, sizeof(a6), 0));
    expect_open(fd, "[2001:db8::9]:12345");
    close(fd);
    ut_run_for(0.02);

    /* in pieces: nothing sees it before the last byte */
    int opens = open_count;
    size_t size = v2_header(h, 1, 0x11, a4, sizeof(a4), 0);
    fd = dial(port);
    for (size_t i = 0; i + 1 < size; ++i) {
        CHECK_EQ(send(fd, h + i, 1, MSG_NOSIGNAL), 1);
        ut_run_for(0.005);
    }
    CHECK_EQ(open_count, opens);
    CHECK_EQ(svr->ses_count, 0);
    CHECK_EQ(nw_svr_broadcast(svr, "x\n", 2), 0);
    nw_svr_iterator iter;
    nw_svr_iter_init(&iter, svr);
    CHECK(nw_svr_next(&iter) == NULL);
    put(fd, h + size - 1, 1);
    CHECK_EQ(open_count, opens + 1);
    expect_open(fd, "192.0.2.33:8080");
    close(fd);
    fd = dial(port);
    for (size_t i = 0; i < strlen(v1); ++i) {
        CHECK_EQ(send(fd, v1 + i, 1, MSG_NOSIGNAL), 1);
        ut_run_for(0.002);
    }
    take(fd, buf, sizeof(buf));
    CHECK(strcmp(buf, "hello\n") == 0);
    close(fd);
    ut_run_for(0.02);

    /* refused in on_open by its address: it opened, so it closes */
    int closes = close_count;
    fd = dial(port);
    const char *bad_client = "PROXY TCP4 198.51.100.66 10.0.0.1 1000 80\r\n";
    put(fd, bad_client, strlen(bad_client));
    CHECK(closed(fd));
    close(fd);
    CHECK_EQ(close_count, closes + 1);

    /* headers that are not valid */
    static const char *bad[] = {
        "GET / HTTP/1.1\r\n\r\n",
        "PROXY TCP4 999.0.0.1 10.0.0.1 1000 80\r\n",
        "PROXY TCP4 1.2.3.4 10.0.0.1 1000 80 9\r\n",
        "PROXY TCP4 1.2.3.4 10.0.0.1 70000 80\r\n",
        "PROXY TCP4 1.2.3.4 10.0.0.1 01000 80\r\n",
        "PROXY TCP4 2001:db8::1 10.0.0.1 1000 80\r\n",
        "PROXY UDP4 1.2.3.4 10.0.0.1 1000 80\r\n",
        "PROXY TCP4  1.2.3.4 10.0.0.1 1000 80\r\n",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        fd = dial(port);
        put(fd, bad[i], strlen(bad[i]));
        expect_refused(fd, i == 0 ? "decode" : "bad header");
    }
    /* a line of version 1 too long to be one */
    char longer[200];
    memset(longer, 'a', sizeof(longer));
    memcpy(longer, "PROXY TCP4 ", 11);
    fd = dial(port);
    put(fd, longer, sizeof(longer));
    expect_refused(fd, "decode");
    /* version 2: another version, another command, an address too short,
     * udp */
    size = v2_header(h, 1, 0x11, a4, sizeof(a4), 0);
    h[12] = 0x31;
    fd = dial(port);
    put(fd, h, size);
    expect_refused(fd, "decode");
    size = v2_header(h, 2, 0x11, a4, sizeof(a4), 0);
    fd = dial(port);
    put(fd, h, size);
    expect_refused(fd, "decode");
    size = v2_header(h, 1, 0x11, a4, 8, 0);
    fd = dial(port);
    put(fd, h, size);
    expect_refused(fd, "bad header");
    size = v2_header(h, 1, 0x12, a4, sizeof(a4), 0);
    fd = dial(port);
    put(fd, h, size);
    expect_refused(fd, "bad header");

    /* hung up before the header: closed without a word */
    int errors = error_count;
    fd = dial(port);
    put(fd, "PROX", 4);
    close(fd);
    ut_run_for(0.05);
    CHECK_EQ(error_count, errors);
    CHECK_EQ(free_count, alloc_count);

    /* no header in time: one that sends nothing, one that sends half */
    opens = open_count;
    closes = close_count;
    int quiet = dial(port);
    int half = dial(port);
    put(half, "PROXY TCP4 1.2", 14);
    ut_run_for(NW_SVR_PROXY_TIMEOUT + 1.5);
    CHECK(closed(quiet));
    CHECK(closed(half));
    close(quiet);
    close(half);
    CHECK(strstr(last_error, "no header in time") != NULL);
    CHECK_EQ(open_count, opens);
    CHECK_EQ(close_count, closes);
    CHECK_EQ(free_count, alloc_count);

    /* released while connections wait for their header */
    fd = dial(port);
    int fd2 = dial(port);
    put(fd2, v1, strlen(v1));                           /* this one is open */
    closes = close_count;
    nw_svr_release(svr);
    CHECK_EQ(close_count, closes + 1);
    CHECK_EQ(free_count, alloc_count);
    close(fd);
    close(fd2);

    /*
     * proxy_trusted: a proxy at 127.0.0.2, clients that come straight from
     * anywhere else, on one port
     */
    type.proxy_trusted = trust_local2;
    svr = nw_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_svr_start(svr), 0);
    port = ut_svr_port(svr, 0);
    /* straight: open at once, before it sends anything */
    opens = open_count;
    fd = dial(port);
    CHECK_EQ(open_count, opens + 1);
    CHECK(!last_proxied);
    expect_open(fd, NULL);
    /* a header from it is data like any other: echoed, the address stays */
    put(fd, v1, strlen(v1));
    take(fd, buf, sizeof(buf));
    CHECK(strcmp(buf, v1) == 0);
    CHECK(strncmp(last_peer, "127.0.0.1:", 10) == 0);
    CHECK_EQ(open_count, opens + 1);
    close(fd);
    /* from the proxy: the header first */
    fd = dial_from("127.0.0.2", port);
    CHECK_EQ(open_count, opens + 1);
    put(fd, v1, strlen(v1));
    take(fd, buf, sizeof(buf));
    CHECK(strcmp(buf, "hello\n") == 0);
    CHECK(strcmp(last_peer, "203.0.113.7:51234") == 0);
    CHECK(last_proxied);
    close(fd);
    /* its health check: proxied, the address of the proxy */
    fd = dial_from("127.0.0.2", port);
    put(fd, h, v2_header(h, 0, 0, NULL, 0, 0));
    expect_open(fd, "127.0.0.2:");
    CHECK(last_proxied);
    close(fd);
    /* from the proxy without a header: refused */
    fd = dial_from("127.0.0.2", port);
    put(fd, "ping\n", 5);
    expect_refused(fd, "decode");
    nw_svr_release(svr);
    CHECK_EQ(free_count, alloc_count);

    /*
     * nw_http_svr on two threads: the worker sees the client; with
     * proxy_trusted, one that came straight too
     */
    int other_port = ut_free_port(SOCK_STREAM);
    char other[64];
    snprintf(other, sizeof(other), "tcp@127.0.0.1:%d", other_port);
    CHECK_EQ(nw_sock_addr_parse(other, &bind.addr, &bind.sock_type), 0);
    nw_http_svr_cfg hcfg;
    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.bind_count = 1;
    hcfg.binds = &bind;
    hcfg.thread_count = 2;
    hcfg.proxy_protocol = true;
    nw_http_svr_type htype;
    memset(&htype, 0, sizeof(htype));
    htype.on_request = on_request;
    htype.proxy_trusted = trust_local2;
    nw_http_svr *http = nw_http_svr_create(&hcfg, &htype, NULL);
    CHECK(http != NULL);
    CHECK_EQ(nw_http_svr_start(http), 0);
    fd = dial_from("127.0.0.2", other_port);
    buf[0] = '\0';
    const char *req = "PROXY TCP4 203.0.113.9 10.0.0.1 40000 80\r\nGET / HTTP/1.1\r\nHost: x\r\n\r\n";
    put(fd, req, strlen(req));
    for (int i = 0; i < 100 && strstr(buf, "203.0.113.9:40000") == NULL; ++i)
        take(fd, buf, sizeof(buf));
    CHECK(strstr(buf, "203.0.113.9:40000") != NULL);
    close(fd);
    fd = dial(other_port);
    buf[0] = '\0';
    put(fd, "GET / HTTP/1.1\r\nHost: x\r\n\r\n", 27);
    for (int i = 0; i < 100 && strstr(buf, "127.0.0.1:") == NULL; ++i)
        take(fd, buf, sizeof(buf));
    CHECK(strstr(buf, "127.0.0.1:") != NULL);
    close(fd);
    nw_http_svr_release(http);

    /*
     * nw_ws_svr: on_upgrade sees the client
     */
    nw_ws_svr_cfg wcfg;
    memset(&wcfg, 0, sizeof(wcfg));
    wcfg.bind_count = 1;
    wcfg.binds = &bind;
    wcfg.proxy_protocol = true;
    nw_ws_svr_type wtype;
    memset(&wtype, 0, sizeof(wtype));
    wtype.on_message = on_ws_message;
    wtype.on_upgrade = on_upgrade;
    wtype.proxy_trusted = trust_local2;
    nw_ws_svr *ws = nw_ws_svr_create(&wcfg, &wtype, NULL);
    CHECK(ws != NULL);
    CHECK_EQ(nw_ws_svr_start(ws), 0);
    fd = dial_from("127.0.0.2", other_port);
    size = v2_header(h, 1, 0x11, a4, sizeof(a4), 0);
    const char *upgrade = "GET /chat HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    memcpy(h + size, upgrade, strlen(upgrade));
    put(fd, h, size + strlen(upgrade));
    take(fd, buf, sizeof(buf));
    CHECK(strncmp(buf, "HTTP/1.1 101", 12) == 0);
    CHECK(strcmp(ws_peer, "192.0.2.33:8080") == 0);
    close(fd);
    /* straight, no header */
    fd = dial(other_port);
    put(fd, upgrade, strlen(upgrade));
    take(fd, buf, sizeof(buf));
    CHECK(strncmp(buf, "HTTP/1.1 101", 12) == 0);
    CHECK(strncmp(ws_peer, "127.0.0.1:", 10) == 0);
    close(fd);
    nw_ws_svr_release(ws);

    /*
     * rpc_svr: the switch and the callback get through
     */
    rpc_svr_cfg rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.bind_count = 1;
    rcfg.binds = &bind;
    rcfg.max_pkg_size = 1024;
    rcfg.proxy_protocol = true;
    rpc_svr_type rtype;
    memset(&rtype, 0, sizeof(rtype));
    rtype.on_recv_pkg = on_rpc_pkg;
    rtype.on_open = on_rpc_open;
    rtype.proxy_trusted = trust_local2;
    rpc_svr *rpc = rpc_svr_create(&rcfg, &rtype, NULL);
    CHECK(rpc != NULL);
    CHECK_EQ(rpc_svr_start(rpc), 0);
    fd = dial(other_port);
    CHECK_EQ(rpc_opens, 1);
    CHECK(!rpc_proxied);
    close(fd);
    fd = dial_from("127.0.0.2", other_port);
    CHECK_EQ(rpc_opens, 1);
    put(fd, v1, strlen(v1) - 6);
    CHECK_EQ(rpc_opens, 2);
    CHECK(rpc_proxied);
    close(fd);
    rpc_svr_release(rpc);

    /*
     * a hub released while a connection waits for its header: its privdata
     * is freed before on_thread_stop, which may have torn down what
     * on_privdata_free uses (regression: after it)
     */
    nw_hub_cfg hubcfg;
    memset(&hubcfg, 0, sizeof(hubcfg));
    hubcfg.svr.bind_count = 1;
    hubcfg.svr.binds = &bind;
    hubcfg.svr.max_pkg_size = 1024;
    hubcfg.svr.proxy_protocol = true;
    hubcfg.thread_count = 1;
    nw_hub_type hubtype;
    memset(&hubtype, 0, sizeof(hubtype));
    hubtype.svr.decode_pkg = ut_line_decode;
    hubtype.svr.on_recv_pkg = on_recv_pkg;
    hubtype.svr.on_privdata_alloc = on_privdata_alloc;
    hubtype.svr.on_privdata_free = on_privdata_free;
    hubtype.on_thread_stop = on_hub_thread_stop;
    nw_hub *hub = nw_hub_create(&hubcfg, &hubtype, NULL);
    CHECK(hub != NULL);
    CHECK_EQ(nw_hub_start(hub), 0);
    __atomic_store_n(&alloc_count, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&free_count, 0, __ATOMIC_SEQ_CST);
    fd = dial(other_port);
    for (int i = 0; i < 100 && __atomic_load_n(&alloc_count, __ATOMIC_SEQ_CST) == 0; ++i)
        ut_run_for(0.01);
    CHECK_EQ(__atomic_load_n(&alloc_count, __ATOMIC_SEQ_CST), 1);
    nw_hub_release(hub);
    CHECK_EQ(free_count, 1);
    CHECK_EQ(free_at_stop, 1);
    close(fd);

    nw_loop_release();
    return 0;
}
