/* http/nw_ws_clt against a nw_ws_svr server on the same loop */
# include "common.h"
# include <time.h>
# include <unistd.h>
# include "nw_ws_svr.h"
# include "nw_ws_clt.h"

static int port;
static int mute_port;
static nw_ws_svr *server;
static nw_svr *mute;
static int server_closed;
/* takes connections and closes them at once */
static nw_svr *slam;
static int slam_port;
static int slam_opened;
/* a connection the server stops reading from, and drops a little later */
static uint64_t drop_id;
static nw_timer drop_timer;
static nw_timer beat;

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void on_beat(nw_timer *timer, void *privdata)
{
}

static void wait_for(int *count, int want, double max)
{
    double end = now() + max;
    while (*count < want && now() < end)
        ev_run(nw_default_loop, EVRUN_ONCE);
}

static void run_for(double seconds)
{
    int never = 0;
    wait_for(&never, 1, seconds);
}

/*
 * the server: echoes, and does what some messages ask
 */

static void on_drop(nw_timer *timer, void *privdata)
{
    nw_svr *raw = privdata;
    nw_ses *ses = nw_svr_get(raw, drop_id);
    if (ses)
        nw_svr_close(raw, ses);
}

static void on_server_message(nw_ses *ses, bool binary, void *data, size_t size)
{
    const char *text = data;
    if (!binary && strcmp(text, "pause-and-drop") == 0) {
        /* what comes next is not read, a close frame neither: it is not
         * answered, and the connection is dropped 0.3 s later */
        nw_ses_pause_read(ses);
        drop_id = ses->id;
        nw_timer_set(&drop_timer, 0.3, false, on_drop, ses->svr);
        nw_timer_start(&drop_timer);
    } else if (!binary && strncmp(text, "close:", 6) == 0) {
        nw_ws_close(ses, atoi(text + 6), "bye");
    } else if (!binary && strncmp(text, "big:", 4) == 0) {
        size_t n = atoi(text + 4);
        char *big = malloc(n);
        memset(big, 'b', n);
        nw_ws_send_binary(ses, big, n);
        free(big);
    } else if (!binary && strcmp(text, "deflated?") == 0) {
        nw_ws_send_text(ses, nw_ws_deflated(ses) ? "yes" : "no");
    } else if (binary) {
        nw_ws_send_binary(ses, data, size);
    } else {
        nw_ws_send_text(ses, text);
    }
}

static void on_server_close(nw_ses *ses)
{
    server_closed++;
}

/* the Host of the last handshake the server saw */
static char last_host[256];

static int on_server_upgrade(nw_ses *ses, nw_http_request *req)
{
    const char *host = nw_http_get_header(req, "Host");
    snprintf(last_host, sizeof(last_host), "%s", host ? host : "");
    return 0;
}

static void server_start(void)
{
    char where[64];
    snprintf(where, sizeof(where), "tcp@127.0.0.1:%d", port);
    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    CHECK_EQ(nw_sock_addr_parse(where, &bind.addr, &bind.sock_type), 0);
    nw_ws_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_message_size = 2 * 1024 * 1024;
    cfg.protocol = "chat";
    cfg.deflate = true;
    /* the server compresses too, so that the client inflates */
    cfg.deflate_min_size = 64;
    nw_ws_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_message = on_server_message;
    type.on_close = on_server_close;
    type.on_upgrade = on_server_upgrade;
    server = nw_ws_svr_create(&cfg, &type, NULL);
    CHECK(server != NULL);
    CHECK_EQ(nw_ws_svr_start(server), 0);
    /* port 0 the first time: the kernel picks one that is free. started
     * again later on that same port, which the clients know */
    if (port == 0)
        port = ut_svr_port(server->raw_svr, 0);
}

/* takes connections and never answers */
static int mute_decode(nw_ses *ses, void *data, size_t max)
{
    return max;
}

static void mute_recv(nw_ses *ses, void *data, size_t size)
{
}

static void slam_open(nw_ses *ses)
{
    slam_opened++;
    nw_svr_close(ses->svr, ses);
}

static void slam_start(void)
{
    char where[64];
    snprintf(where, sizeof(where), "tcp@127.0.0.1:%d", slam_port);
    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    CHECK_EQ(nw_sock_addr_parse(where, &bind.addr, &bind.sock_type), 0);
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 4096;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = mute_decode;
    type.on_recv_pkg = mute_recv;
    type.on_open = slam_open;
    slam = nw_svr_create(&cfg, &type, NULL);
    CHECK(slam != NULL);
    CHECK_EQ(nw_svr_start(slam), 0);
    slam_port = ut_svr_port(slam, 0);
}

static void mute_start(void)
{
    char where[64];
    snprintf(where, sizeof(where), "tcp@127.0.0.1:%d", mute_port);
    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    CHECK_EQ(nw_sock_addr_parse(where, &bind.addr, &bind.sock_type), 0);
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 4096;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = mute_decode;
    type.on_recv_pkg = mute_recv;
    mute = nw_svr_create(&cfg, &type, NULL);
    CHECK(mute != NULL);
    CHECK_EQ(nw_svr_start(mute), 0);
    mute_port = ut_svr_port(mute, 0);
}

/*
 * the client side
 */

typedef struct seen {
    int opened;
    int closed;
    int messages;
    int errors;
    char protocol[32];
    int code;
    char reason[64];
    bool binary;
    char *last;
    size_t last_size;
    char error[256];
} seen;

static void on_open(nw_ws_clt *ws, const char *protocol)
{
    seen *s = ws->privdata;
    s->opened++;
    snprintf(s->protocol, sizeof(s->protocol), "%s", protocol ? protocol : "(none)");
}

static void on_message(nw_ws_clt *ws, bool binary, const void *data, size_t size)
{
    seen *s = ws->privdata;
    s->messages++;
    s->binary = binary;
    free(s->last);
    s->last = malloc(size + 1);
    memcpy(s->last, data, size);
    s->last[size] = 0;
    s->last_size = size;
    /* a text message is '\0' terminated */
    if (!binary)
        CHECK(((const char *)data)[size] == 0);
}

static void on_close(nw_ws_clt *ws, int code, const char *reason)
{
    seen *s = ws->privdata;
    s->closed++;
    s->code = code;
    snprintf(s->reason, sizeof(s->reason), "%s", reason);
}

/* what a program that gives up at the first error does */
static bool stop_on_error;

static void on_error(nw_ws_clt *ws, const char *message)
{
    seen *s = ws->privdata;
    s->errors++;
    snprintf(s->error, sizeof(s->error), "%s", message);
    if (stop_on_error)
        nw_ws_clt_stop(ws);
}

static nw_ws_clt *client(seen *s, int to, const char *protocol, bool deflate, uint32_t max)
{
    char url[128];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%d/path?x=1", to);
    nw_ws_clt_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = url;
    cfg.protocol = protocol;
    cfg.deflate = deflate;
    cfg.max_message_size = max;
    cfg.reconnect = 0.2;
    cfg.timeout = 0.5;
    nw_ws_clt_type type;
    memset(&type, 0, sizeof(type));
    type.on_open = on_open;
    type.on_message = on_message;
    type.on_close = on_close;
    type.on_error = on_error;
    memset(s, 0, sizeof(*s));
    nw_ws_clt *ws = nw_ws_clt_create(&cfg, &type, s);
    CHECK(ws != NULL);
    CHECK_EQ(nw_ws_clt_start(ws), 0);
    /* nothing from inside the call */
    CHECK_EQ(s->opened + s->errors, 0);
    return ws;
}

static void send_and_wait(nw_ws_clt *ws, seen *s, const char *text)
{
    int before = s->messages;
    CHECK_EQ(nw_ws_clt_send_text(ws, text), 0);
    wait_for(&s->messages, before + 1, 5);
    CHECK_EQ(s->messages, before + 1);
}

/* a message the server does not answer */
static void send_and_wait_none(nw_ws_clt *ws, const char *text)
{
    CHECK_EQ(nw_ws_clt_send_text(ws, text), 0);
    run_for(0.05);
}

static void test_messages(void)
{
    seen s;
    nw_ws_clt *ws = client(&s, port, NULL, false, 0);
    /* not open before on_open */
    CHECK_EQ(nw_ws_clt_send_text(ws, "early"), -1);
    wait_for(&s.opened, 1, 5);
    CHECK(strcmp(s.protocol, "(none)") == 0);

    send_and_wait(ws, &s, "hello");
    CHECK(!s.binary && strcmp(s.last, "hello") == 0);

    /* every byte, binary */
    uint8_t bytes[256];
    for (int i = 0; i < 256; ++i)
        bytes[i] = (uint8_t)i;
    int before = s.messages;
    CHECK_EQ(nw_ws_clt_send_binary(ws, bytes, sizeof(bytes)), 0);
    wait_for(&s.messages, before + 1, 5);
    CHECK(s.binary && s.last_size == 256 && memcmp(s.last, bytes, 256) == 0);

    /* big, with a 64 bit length */
    size_t n = 300 * 1024;
    char *big = malloc(n + 1);
    for (size_t i = 0; i < n; ++i)
        big[i] = 'a' + i % 26;
    big[n] = 0;
    send_and_wait(ws, &s, big);
    CHECK(s.last_size == n && memcmp(s.last, big, n) == 0);
    send_and_wait(ws, &s, "deflated?");
    CHECK(strcmp(s.last, "no") == 0);

    /* bigger than max_message_size: refused */
    char *huge = malloc(1024 * 1024 + 2);
    memset(huge, 'h', 1024 * 1024 + 1);
    huge[1024 * 1024 + 1] = 0;
    CHECK_EQ(nw_ws_clt_send_text(ws, huge), -1);
    free(huge);
    free(big);
    CHECK_EQ(s.closed, 0);
    nw_ws_clt_release(ws);
    free(s.last);
    /* released at once, without on_close */
    CHECK_EQ(s.closed, 0);
    run_for(0.1);
}

static void test_deflate_and_protocol(void)
{
    seen s;
    nw_ws_clt *ws = client(&s, port, "chat", true, 0);
    wait_for(&s.opened, 1, 5);
    CHECK(strcmp(s.protocol, "chat") == 0);
    send_and_wait(ws, &s, "deflated?");
    CHECK(strcmp(s.last, "yes") == 0);
    /* compressed both ways */
    size_t n = 200 * 1024;
    char *text = malloc(n + 1);
    for (size_t i = 0; i < n; ++i)
        text[i] = "the quick brown fox "[i % 20];
    text[n] = 0;
    for (int i = 0; i < 3; ++i) {
        send_and_wait(ws, &s, text);
        CHECK(s.last_size == n && strcmp(s.last, text) == 0);
        send_and_wait(ws, &s, "short one");
        CHECK(strcmp(s.last, "short one") == 0);
    }
    free(text);
    nw_ws_clt_release(ws);
    free(s.last);

    /* a subprotocol the server does not speak: refused, never open */
    ws = client(&s, port, "other", false, 0);
    wait_for(&s.errors, 1, 5);
    run_for(0.3);
    CHECK_EQ(s.opened, 0);
    CHECK(strstr(s.error, "handshake") != NULL);
    nw_ws_clt_release(ws);
    run_for(0.1);
}

static void test_close_and_reconnect(void)
{
    seen s;
    nw_ws_clt *ws = client(&s, port, NULL, false, 0);
    wait_for(&s.opened, 1, 5);

    /* the server closes: told, connected again */
    CHECK_EQ(nw_ws_clt_send_text(ws, "close:4001"), 0);
    wait_for(&s.closed, 1, 5);
    CHECK_EQ(s.code, 4001);
    CHECK(strcmp(s.reason, "bye") == 0);
    /* not open after on_close */
    CHECK_EQ(nw_ws_clt_send_text(ws, "late"), -1);
    wait_for(&s.opened, 2, 5);
    send_and_wait(ws, &s, "again");

    /* the server goes away: 1006, and back when it is */
    nw_ws_svr_release(server);
    server = NULL;
    wait_for(&s.closed, 2, 5);
    CHECK_EQ(s.code, 1006);
    run_for(0.5);
    CHECK_EQ(s.opened, 2);
    server_start();
    wait_for(&s.opened, 3, 5);
    send_and_wait(ws, &s, "back");

    /* a message over our max: dropped, said why, connected again */
    nw_ws_clt_release(ws);
    free(s.last);
    ws = client(&s, port, NULL, false, 64 * 1024);
    wait_for(&s.opened, 1, 5);
    CHECK_EQ(nw_ws_clt_send_text(ws, "big:100000"), 0);
    wait_for(&s.closed, 1, 5);
    CHECK(s.errors >= 1);
    CHECK(strstr(s.error, "over") != NULL);
    wait_for(&s.opened, 2, 5);

    /* we close: the server is told, we stay closed */
    int before = server_closed;
    nw_ws_clt_stop(ws);
    wait_for(&s.closed, 2, 5);
    CHECK_EQ(s.code, 1000);
    wait_for(&server_closed, before + 1, 5);
    run_for(0.5);
    CHECK_EQ(s.opened, 2);
    /* and start again */
    CHECK_EQ(nw_ws_clt_start(ws), 0);
    wait_for(&s.opened, 3, 5);
    nw_ws_clt_release(ws);
    free(s.last);
    run_for(0.1);
}

/* a server that answers the handshake, then sends one message of 30000
 * bytes over 1.5 s, and nothing more */
static nw_timer drip_timer;
static uint64_t drip_id;
static int drip_left;

static void on_drip(nw_timer *timer, void *privdata)
{
    char part[1000];
    memset(part, 'd', sizeof(part));
    if (drip_left > 0) {
        drip_left--;
        nw_svr_send(privdata, drip_id, part, sizeof(part));
    }
}

static void drip_recv(nw_ses *ses, void *data, size_t size)
{
    char text[1024], head[256], accept[32];
    const char *name = "Sec-WebSocket-Key: ";
    snprintf(text, sizeof(text), "%.*s", (int)size, (char *)data);
    const char *key = strstr(text, name);
    if (key == NULL)
        return;     /* a ping, not answered */
    nw_ws_accept_key(key + strlen(name), accept);
    int n = snprintf(head, sizeof(head), "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", accept);
    CHECK_EQ(nw_ses_send(ses, head, n), 0);
    uint8_t frame[4] = { NW_WS_FIN | NW_WS_OP_BINARY, 126, 30000 >> 8, 30000 & 0xff };
    CHECK_EQ(nw_ses_send(ses, frame, 4), 0);
    drip_id = ses->id;
    drip_left = 30;
    nw_timer_set(&drip_timer, 0.05, true, on_drip, ses->svr);
    nw_timer_start(&drip_timer);
}

/*
 * a server that answers the handshake, sends some bytes, and keeps what the
 * client says to them
 */
static const char *raw_bytes;
static size_t raw_size;
static bool raw_deflate;
static uint8_t raw_got[256];
static size_t raw_got_size;

static void raw_recv(nw_ses *ses, void *data, size_t size)
{
    char text[1024], head[512], accept[32];
    const char *name = "Sec-WebSocket-Key: ";
    snprintf(text, sizeof(text), "%.*s", (int)size, (char *)data);
    const char *key = strstr(text, name);
    if (key == NULL) {
        CHECK(raw_got_size + size <= sizeof(raw_got));
        memcpy(raw_got + raw_got_size, data, size);
        raw_got_size += size;
        return;
    }
    nw_ws_accept_key(key + strlen(name), accept);
    int n = snprintf(head, sizeof(head), "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\n%sSec-WebSocket-Accept: %s\r\n\r\n",
            raw_deflate ? "Sec-WebSocket-Extensions: permessage-deflate\r\n" : "", accept);
    CHECK_EQ(nw_ses_send(ses, head, n), 0);
    CHECK_EQ(nw_ses_send(ses, raw_bytes, raw_size), 0);
}

/* the close frame of a client has to answer these bytes, and nothing else:
 * with this code, 0 for none. on_close is told `told`, on_error `error` */
static void check_answer(int to, const char *bytes, size_t size, int code, int told, const char *error)
{
    raw_bytes = bytes;
    raw_size = size;
    raw_got_size = 0;
    seen s;
    nw_ws_clt *ws = client(&s, to, NULL, raw_deflate, 1000);
    wait_for(&s.closed, 1, 5);
    CHECK_EQ(s.closed, 1);
    run_for(0.02);
    CHECK_EQ(s.code, told);
    CHECK_EQ(s.errors, error ? 1 : 0);
    if (error)
        CHECK(strstr(s.error, error) != NULL);
    CHECK_EQ(raw_got_size, code ? 8 : 6);
    CHECK_EQ(raw_got[0], NW_WS_FIN | NW_WS_OP_CLOSE);
    CHECK_EQ(raw_got[1], code ? 0x82 : 0x80);
    if (code)
        CHECK_EQ(((raw_got[6] ^ raw_got[2]) << 8) | (raw_got[7] ^ raw_got[3]), code);
    nw_ws_clt_release(ws);
    free(s.last);
}

/* a close is answered with its code, and what the server must not do with
 * the code that says so. regression (fixed): a code that none may send was
 * sent back, and to anything else that is wrong nothing was said */
static void test_wrong_server(void)
{
    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 4096;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = mute_decode;
    type.on_recv_pkg = raw_recv;
    nw_svr *raw = nw_svr_create(&cfg, &type, NULL);
    CHECK(raw != NULL);
    CHECK_EQ(nw_svr_start(raw), 0);
    int to = ut_svr_port(raw, 0);

    static const int good[] = { 1000, 1001, 1003, 1007, 1014, 3000, 4999 };
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); ++i) {
        char frame[4] = { 0x88, 2, good[i] >> 8, good[i] };
        check_answer(to, frame, 4, good[i], good[i], NULL);
    }
    check_answer(to, "\x88\x00", 2, 0, NW_WS_CLOSE_NO_STATUS, NULL);

    for (int round = 0; round < 2; ++round) {
        /* also when the program stops the client from on_error: one close
         * frame, not another one of 1000 */
        stop_on_error = round == 1;
        static const int bad[] = { 0, 999, 1004, 1005, 1006, 1015, 2999, 5000, 65535 };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
            char frame[4] = { 0x88, 2, bad[i] >> 8, bad[i] };
            check_answer(to, frame, 4, NW_WS_CLOSE_PROTOCOL_ERROR, NW_WS_CLOSE_ABNORMAL, "a code that is none");
        }
        check_answer(to, "\x88\x01\x03", 3, NW_WS_CLOSE_PROTOCOL_ERROR, NW_WS_CLOSE_ABNORMAL, "half a code");
        check_answer(to, "\xc1\x00", 2, NW_WS_CLOSE_PROTOCOL_ERROR, NW_WS_CLOSE_ABNORMAL, "protocol error");
        check_answer(to, "\x81\x81\0\0\0\0a", 7, NW_WS_CLOSE_PROTOCOL_ERROR, NW_WS_CLOSE_ABNORMAL, "protocol error");
        check_answer(to, "\x80\x00", 2, NW_WS_CLOSE_PROTOCOL_ERROR, NW_WS_CLOSE_ABNORMAL, "a continuation");
        check_answer(to, "\x01\x01" "a\x81\x01" "b", 6, NW_WS_CLOSE_PROTOCOL_ERROR, NW_WS_CLOSE_ABNORMAL, "inside another");
        check_answer(to, "\x82\x7e\x10\x00", 4, NW_WS_CLOSE_TOO_BIG, NW_WS_CLOSE_ABNORMAL, "a message over 1000 bytes");
        /* two halves that are too big together */
        static char halves[2 * 604] = { 0x02, 0x7e, 600 >> 8, 600 & 0xff };
        memcpy(halves + 604, "\x80\x7e\x02\x58", 4);
        check_answer(to, halves, sizeof(halves), NW_WS_CLOSE_TOO_BIG, NW_WS_CLOSE_ABNORMAL, "a message over");
        raw_deflate = true;
        check_answer(to, "\xc1\x04\xff\xff\xff\xff", 6, NW_WS_CLOSE_INVALID_DATA, NW_WS_CLOSE_ABNORMAL, "broken");
        raw_deflate = false;
    }
    stop_on_error = false;
    nw_svr_release(raw);
}

/* a message that takes longer to come than a silence may last: the bytes
 * that come count, not the whole frame */
static void test_slow_message(void)
{
    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_svr_cfg svr_cfg;
    memset(&svr_cfg, 0, sizeof(svr_cfg));
    svr_cfg.bind_count = 1;
    svr_cfg.binds = &bind;
    svr_cfg.max_pkg_size = 4096;
    nw_svr_type svr_type;
    memset(&svr_type, 0, sizeof(svr_type));
    svr_type.decode_pkg = mute_decode;
    svr_type.on_recv_pkg = drip_recv;
    nw_svr *drip = nw_svr_create(&svr_cfg, &svr_type, NULL);
    CHECK(drip != NULL);
    CHECK_EQ(nw_svr_start(drip), 0);

    seen s;
    char url[128];
    snprintf(url, sizeof(url), "ws://127.0.0.1:%d/", ut_svr_port(drip, 0));
    nw_ws_clt_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = url;
    cfg.ping_interval = 0.2;
    cfg.timeout = 0.3;
    /* more than there can be: made the most there can */
    cfg.max_message_size = UINT32_MAX;
    nw_ws_clt_type type;
    memset(&type, 0, sizeof(type));
    type.on_open = on_open;
    type.on_message = on_message;
    type.on_close = on_close;
    type.on_error = on_error;
    memset(&s, 0, sizeof(s));
    nw_ws_clt *ws = nw_ws_clt_create(&cfg, &type, &s);
    CHECK(ws != NULL);
    CHECK_EQ(ws->cfg.max_message_size, 1024 * 1024 * 1024);
    CHECK_EQ(nw_ws_clt_start(ws), 0);
    wait_for(&s.messages, 1, 5);
    CHECK_EQ(s.messages, 1);
    CHECK_EQ(s.last_size, 30000);
    CHECK_EQ(s.closed, 0);
    /* then nothing at all: lost */
    wait_for(&s.closed, 1, 5);
    CHECK_EQ(s.closed, 1);
    CHECK(strstr(s.error, "said nothing") != NULL);
    nw_ws_clt_release(ws);
    free(s.last);
    nw_timer_stop(&drip_timer);
    nw_svr_release(drip);
}

static void test_ping_and_timeouts(void)
{
    /* pings every 0.2 s, answered: the connection stays */
    seen s;
    char url[128];
    snprintf(url, sizeof(url), "ws://localhost:%d/", port);
    nw_ws_clt_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = url;
    cfg.ping_interval = 0.2;
    cfg.timeout = 0.3;
    nw_ws_clt_type type;
    memset(&type, 0, sizeof(type));
    type.on_open = on_open;
    type.on_message = on_message;
    type.on_close = on_close;
    type.on_error = on_error;
    memset(&s, 0, sizeof(s));
    nw_ws_clt *ws = nw_ws_clt_create(&cfg, &type, &s);
    CHECK(ws != NULL);
    CHECK_EQ(nw_ws_clt_start(ws), 0);
    wait_for(&s.opened, 1, 5);
    run_for(1.5);
    CHECK_EQ(s.closed, 0);
    CHECK_EQ(s.opened, 1);
    nw_ws_clt_release(ws);

    /* a server that never answers the handshake */
    ws = client(&s, mute_port, NULL, false, 0);
    wait_for(&s.errors, 1, 5);
    CHECK(strstr(s.error, "no answer") != NULL);
    CHECK_EQ(s.opened, 0);
    /* and tries again */
    wait_for(&s.errors, 2, 5);
    nw_ws_clt_release(ws);

    /* urls it does not take */
    const char *bad[] = { "wss://127.0.0.1/", "http://127.0.0.1/", "ws://", "ws://[::1]:80/", "ws://h:0/", "ws://h:99999/",
        "ws://h/a b", NULL };
    for (const char **u = bad; *u; ++u) {
        cfg.url = *u;
        CHECK(nw_ws_clt_create(&cfg, &type, &s) == NULL);
    }
    run_for(0.1);
}

/* the life of a connection when it does not end the plain way */
static void test_lifecycle(void)
{
    seen s;

    /* stopped, then the server drops the connection instead of answering
     * the close: closed it stays */
    nw_ws_clt *ws = client(&s, port, NULL, false, 0);
    wait_for(&s.opened, 1, 5);
    send_and_wait_none(ws, "pause-and-drop");
    nw_ws_clt_stop(ws);
    wait_for(&s.closed, 1, 5);
    run_for(1.0);
    CHECK_EQ(s.closed, 1);
    CHECK_EQ(s.opened, 1);
    nw_ws_clt_release(ws);
    free(s.last);

    /* started again while open: the connection there ends as any does,
     * with on_close, before the next one has its on_open */
    ws = client(&s, port, "chat", false, 0);
    wait_for(&s.opened, 1, 5);
    CHECK_EQ(nw_ws_clt_start(ws), 0);
    CHECK_EQ(s.closed, 1);
    wait_for(&s.opened, 2, 5);
    send_and_wait(ws, &s, "after a start");
    /* stopped and started at once, the close not answered yet */
    nw_ws_clt_stop(ws);
    CHECK_EQ(nw_ws_clt_start(ws), 0);
    CHECK_EQ(s.closed, 2);
    wait_for(&s.opened, 3, 5);
    send_and_wait(ws, &s, "and again");
    nw_ws_clt_release(ws);
    free(s.last);

    /* a server that takes the connection and closes it at once: tried again
     * every reconnect seconds (0.2), not as fast as it can */
    int before = slam_opened;
    ws = client(&s, slam_port, NULL, false, 0);
    run_for(1.0);
    CHECK(slam_opened - before >= 2);
    CHECK(slam_opened - before <= 8);
    CHECK_EQ(s.opened, 0);
    nw_ws_clt_release(ws);

    /* the connect has timeout, not reconnect, to take */
    ws = client(&s, port, NULL, false, 0);
    CHECK(ws->clt->reconnect_timeout >= ws->cfg.timeout);
    nw_ws_clt_release(ws);
    run_for(0.1);
}

/* a client of this url, through proxy; NULL if it is refused */
static nw_ws_clt *proxied(seen *s, const char *url, const char *proxy)
{
    nw_ws_clt_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = url;
    cfg.proxy = proxy;
    cfg.reconnect = 0.2;
    cfg.timeout = 0.5;
    nw_ws_clt_type type;
    memset(&type, 0, sizeof(type));
    type.on_open = on_open;
    type.on_message = on_message;
    type.on_close = on_close;
    type.on_error = on_error;
    memset(s, 0, sizeof(*s));
    nw_ws_clt *ws = nw_ws_clt_create(&cfg, &type, s);
    if (ws)
        CHECK_EQ(nw_ws_clt_start(ws), 0);
    return ws;
}

static void test_proxy(void)
{
    /* the test server stands for the TLS proxy: the connection goes to it,
     * and the handshake names the host of the url, its port only when it is
     * not the one of the scheme */
    char proxy[64];
    snprintf(proxy, sizeof(proxy), "tcp@127.0.0.1:%d", port);
    static const struct { const char *url; const char *host; } cases[] = {
        { "wss://example.test/path?x=1", "example.test" },
        { "wss://example.test:8443/", "example.test:8443" },
        { "WSS://example.test:443/", "example.test" },
        { "ws://example.test/", "example.test" },
        { "ws://example.test:443/", "example.test:443" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        seen s;
        last_host[0] = 0;
        nw_ws_clt *ws = proxied(&s, cases[i].url, proxy);
        CHECK(ws != NULL);
        wait_for(&s.opened, 1, 2);
        CHECK_EQ(s.opened, 1);
        if (strcmp(last_host, cases[i].host) != 0) {
            fprintf(stderr, "%s: Host %s, not %s\n", cases[i].url, last_host, cases[i].host);
            CHECK(false);
        }
        CHECK_EQ(nw_ws_clt_send_text(ws, "via the proxy"), 0);
        wait_for(&s.messages, 1, 2);
        CHECK(strcmp(s.last, "via the proxy") == 0);
        free(s.last);
        nw_ws_clt_release(ws);
    }

    /* wss without a proxy would go out in the clear: refused. so is a proxy
     * that is not a stream, or not an address */
    seen s;
    CHECK(proxied(&s, "wss://example.test/", NULL) == NULL);
    CHECK(proxied(&s, "ws://example.test/", "udp@127.0.0.1:9000") == NULL);
    CHECK(proxied(&s, "wss://example.test/", "nonsense") == NULL);
    CHECK(proxied(&s, "https://example.test/", proxy) == NULL);
    run_for(0.1);
}

int main(void)
{
    nw_loop_init();
    /* every server binds port 0, and the tests take the port it got */
    server_start();
    mute_start();
    slam_start();
    nw_timer_set(&beat, 0.01, true, on_beat, NULL);
    nw_timer_start(&beat);

    test_messages();
    test_deflate_and_protocol();
    test_close_and_reconnect();
    test_ping_and_timeouts();
    test_slow_message();
    test_wrong_server();
    test_lifecycle();
    test_proxy();

    nw_timer_stop(&beat);
    if (server)
        nw_ws_svr_release(server);
    nw_svr_release(mute);
    nw_svr_release(slam);
    nw_timer_stop(&drop_timer);
    nw_loop_release();
    return 0;
}
