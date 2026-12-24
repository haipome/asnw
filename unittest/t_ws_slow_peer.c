/*
 * WebSocket, a big message to a peer that reads it slowly: longer than the
 * peer may be silent, which says nothing meanwhile, and can't answer the
 * ping that waits behind the message. As long as it takes more of the
 * message it is alive. nw_ws_svr and nw_ws_clt, the message waiting in the
 * library or already in the socket. A peer that takes nothing is still
 * noticed, also when it is sent more all the time.
 *
 * Regression (fixed): only what the peer said counted, and a peer that was
 * reading was given up.
 */
# include "common.h"
# include "nw_ws_svr.h"
# include "nw_ws_clt.h"

# define BIG_SIZE (2 * 1024 * 1024)

static nw_addr addr;
# include "ws_client.h"

static nw_ws_svr *svr;
static char *big;
static int idle_told, closes;

static void svr_on_message(nw_ses *ses, bool binary, void *data, size_t size)
{
    if (strcmp(data, "big") == 0)
        CHECK_EQ(nw_ws_send_binary(ses, big, BIG_SIZE), 0);
    else
        CHECK_EQ(nw_ws_send_text(ses, data), 0);
}

static void svr_on_close(nw_ses *ses)
{
    closes++;
}

static void svr_on_error_msg(nw_ses *ses, const char *msg)
{
    if (strcmp(msg, "idle too long") == 0)
        idle_told++;
}

static void server_start(uint32_t write_mem)
{
    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_ws_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.write_mem = write_mem;
    cfg.idle_timeout = 1.0;
    cfg.ping_interval = 0.3;
    nw_ws_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_message = svr_on_message;
    type.on_close = svr_on_close;
    type.on_error_msg = svr_on_error_msg;
    svr = nw_ws_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_ws_svr_start(svr), 0);
    CHECK_EQ(nw_sock_local_addr(svr->raw_svr->binds[0].sockfd, &addr), 0);
    idle_told = closes = 0;
}

/* up to size bytes every 10 ms, as they come, into c */
static void read_slowly(struct client *c, size_t size)
{
    ut_run_for(0.01);
    ssize_t n = recv(c->fd, c->buf + c->len, size, MSG_DONTWAIT);
    if (n > 0)
        c->len += n;
    else
        CHECK(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
}

static void test_server(uint32_t write_mem)
{
    server_start(write_mem);
    struct client *c = client_new();
    CHECK_EQ(nw_sock_set_recv_buf(c->fd, 32 * 1024), 0);
    char head[1024];
    CHECK_EQ(client_handshake(c, "/", "", head, sizeof(head)), 101);
    ws_send_text(c, "big");
    /* a frame of 2 MB, over 2.5 s; not a word meanwhile */
    double begin = nw_loop_monotonic();
    while (c->len < BIG_SIZE + 10)
        read_slowly(c, 8 * 1024);
    double took = nw_loop_monotonic() - begin;
    fprintf(stderr, "server, send buffer %u: read in %.1f s\n", write_mem, took);
    CHECK(took > 2.0);
    struct frame f;
    CHECK(ws_read(c, &f, 1.0));
    CHECK_EQ(f.opcode, 2);
    CHECK_EQ(f.size, BIG_SIZE);
    CHECK(memcmp(f.data, big, BIG_SIZE) == 0);
    /* the ping behind it: answered, and the connection goes on */
    CHECK(ws_read(c, &f, 1.0));
    CHECK_EQ(f.opcode, 9);
    ws_send(c, true, 10, NULL, 0);
    ws_send_text(c, "still here");
    do {
        CHECK(ws_read(c, &f, 1.0));
    } while (f.opcode == 9);
    CHECK_EQ(f.opcode, 1);
    CHECK_EQ(f.size, 10);
    CHECK(memcmp(f.data, "still here", 10) == 0);
    CHECK_EQ(idle_told, 0);
    CHECK_EQ(closes, 0);

    /* now it takes nothing any more, while more and more is sent to it */
    char text[4096];
    memset(text, 't', sizeof(text) - 1);
    text[sizeof(text) - 1] = 0;
    begin = nw_loop_monotonic();
    while (idle_told == 0 && nw_loop_monotonic() - begin < 10) {
        nw_ws_broadcast_text(svr, text);
        ut_run_for(0.02);
    }
    took = nw_loop_monotonic() - begin;
    fprintf(stderr, "server, send buffer %u: a client that takes nothing given up after %.1f s\n", write_mem, took);
    CHECK_EQ(idle_told, 1);
    CHECK(took >= 0.5 && took < 4.0);
    client_free(c);
    ut_run_for(0.1);
    nw_ws_svr_release(svr);
}

/*
 * the client, against a plain socket
 */

static int opened, clt_closed;
static char clt_error[128];

static void clt_on_open(nw_ws_clt *ws, const char *protocol)
{
    opened++;
}

static void clt_on_message(nw_ws_clt *ws, bool binary, const void *data, size_t size)
{
}

static void clt_on_close(nw_ws_clt *ws, int code, const char *reason)
{
    clt_closed++;
}

static void clt_on_error(nw_ws_clt *ws, const char *message)
{
    snprintf(clt_error, sizeof(clt_error), "%s", message);
}

static void test_client(void)
{
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in in;
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(in);
    CHECK_EQ(nw_sock_set_recv_buf(lfd, 32 * 1024), 0);
    CHECK_EQ(bind(lfd, (struct sockaddr *)&in, len), 0);
    CHECK_EQ(listen(lfd, 4), 0);
    CHECK_EQ(getsockname(lfd, (struct sockaddr *)&in, &len), 0);

    char url[64];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%d/", ntohs(in.sin_port));
    nw_ws_clt_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = url;
    cfg.max_message_size = 2 * BIG_SIZE;
    cfg.ping_interval = 0.3;
    cfg.timeout = 0.5;
    cfg.reconnect = 30;
    nw_ws_clt_type type;
    memset(&type, 0, sizeof(type));
    type.on_open = clt_on_open;
    type.on_message = clt_on_message;
    type.on_close = clt_on_close;
    type.on_error = clt_on_error;
    nw_ws_clt *ws = nw_ws_clt_create(&cfg, &type, NULL);
    CHECK(ws != NULL);
    CHECK_EQ(nw_ws_clt_start(ws), 0);
    ut_run_for(0.1);

    struct client *c = calloc(1, sizeof(struct client));
    c->fd = accept(lfd, NULL, NULL);
    CHECK(c->fd >= 0);
    while (strstr((char *)c->buf, "\r\n\r\n") == NULL)
        read_slowly(c, 1024);
    char head[256], accept_key[32];
    const char *name = "Sec-WebSocket-Key: ";
    nw_ws_accept_key(strstr((char *)c->buf, name) + strlen(name), accept_key);
    int n = snprintf(head, sizeof(head), "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", accept_key);
    client_send(c, head, n);
    c->len = 0;
    for (int i = 0; i < 100 && opened == 0; ++i)
        ut_run_for(0.01);
    CHECK_EQ(opened, 1);

    /* a masked frame of 2 MB: 14 bytes of header */
    CHECK_EQ(nw_ws_clt_send_binary(ws, big, BIG_SIZE), 0);
    double begin = nw_loop_monotonic();
    while (c->len < BIG_SIZE + 14 && clt_closed == 0)
        read_slowly(c, 8 * 1024);
    fprintf(stderr, "client: read in %.1f s\n", nw_loop_monotonic() - begin);
    CHECK_EQ(clt_closed, 0);
    CHECK(nw_loop_monotonic() - begin > 2.0);
    /* a ping behind it, masked too */
    client_consume(c, BIG_SIZE + 14);
    for (int i = 0; i < 100 && c->len < 6; ++i)
        read_slowly(c, 1024);
    CHECK(c->len >= 6);
    CHECK_EQ(c->buf[0], 0x89);
    client_send(c, "\x8a\0", 2);
    ut_run_for(0.5);
    CHECK_EQ(clt_closed, 0);

    /* then nothing is read, and nothing said, while more is sent */
    begin = nw_loop_monotonic();
    while (clt_closed == 0 && nw_loop_monotonic() - begin < 10) {
        nw_ws_clt_send_text(ws, "more");
        ut_run_for(0.02);
    }
    fprintf(stderr, "client: a server that takes nothing given up after %.1f s\n", nw_loop_monotonic() - begin);
    CHECK_EQ(clt_closed, 1);
    CHECK(strstr(clt_error, "said nothing") != NULL);
    CHECK(nw_loop_monotonic() - begin < 3.0);
    nw_ws_clt_release(ws);
    client_free(c);
    close(lfd);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    big = malloc(BIG_SIZE);
    for (int i = 0; i < BIG_SIZE; ++i)
        big[i] = (char)(i * 31);
    /* most of it waits in the library; or all of it in the socket */
    test_server(32 * 1024);
    test_server(0);
    test_client();
    free(big);
    nw_loop_release();
    return 0;
}
