/*
 * permessage-deflate in nw_ws_svr, with plain sockets and zlib on the client
 * side: what is offered and what is answered; compressed messages in one
 * frame and in several, and every way they can be wrong (RSV1 where it
 * does not belong, data that is not DEFLATE, a message that grows past
 * max_message_size); what the server compresses, what it leaves plain,
 * and the window a client asked for; messages compressed by the
 * application, to one connection, by id and to all; with threads, where
 * a message from another thread is compressed on the thread of its
 * connection and a broadcast once for all.
 */
# include <zlib.h>
# include "common.h"
# include "nw_ws_svr.h"

# define BIG_SIZE (300 * 1024)

static nw_ws_svr *svr;
static nw_addr addr;
static int last_ret;
static bool last_deflated;
static uint64_t saved_id;

# include "ws_client.h"

/*
 * the client side of the extension: raw DEFLATE with a window of 2^bits,
 * sync flushed, the final 00 00 ff ff left out; and back
 */
static size_t client_deflate(const void *data, size_t size, uint8_t *out, size_t out_size, int bits)
{
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    CHECK_EQ(deflateInit2(&zs, 6, Z_DEFLATED, -bits, 8, Z_DEFAULT_STRATEGY), Z_OK);
    zs.next_in = (Bytef *)data;
    zs.avail_in = size;
    zs.next_out = out;
    zs.avail_out = out_size;
    CHECK_EQ(deflate(&zs, Z_SYNC_FLUSH), Z_OK);
    size_t n = out_size - zs.avail_out;
    deflateEnd(&zs);
    CHECK(n >= 4 && memcmp(out + n - 4, "\x00\x00\xff\xff", 4) == 0);
    return n - 4;
}

/* -1 if it is not valid with this window. the output goes 16 bytes at a
 * time: zlib then keeps what is further back in its window only, and a
 * distance longer than the window is an error, as for a client that has
 * just that window */
static ssize_t client_inflate(const void *data, size_t size, uint8_t *out, size_t out_size, int bits)
{
    uint8_t *in = malloc(size + 4);
    memcpy(in, data, size);
    memcpy(in + size, "\x00\x00\xff\xff", 4);
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    CHECK_EQ(inflateInit2(&zs, -bits), Z_OK);
    zs.next_in = in;
    zs.avail_in = size + 4;
    zs.next_out = out;
    int ret;
    do {
        uint8_t chunk[16];
        zs.next_out = chunk;
        zs.avail_out = sizeof(chunk);
        ret = inflate(&zs, Z_SYNC_FLUSH);
        size_t got = sizeof(chunk) - zs.avail_out;
        CHECK(zs.total_out <= out_size);
        memcpy(out + zs.total_out - got, chunk, got);
    } while ((ret == Z_OK || ret == Z_BUF_ERROR) && zs.avail_out == 0);
    ssize_t n = zs.total_out;
    inflateEnd(&zs);
    free(in);
    if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR)
        return -1;
    return n;
}

static void send_deflated(struct client *c, bool fin, int opcode, const void *data, size_t size)
{
    static uint8_t z[BIG_SIZE];
    size_t n = client_deflate(data, size, z, sizeof(z), 15);
    uint8_t *frame = malloc(n + 16);
    size_t frame_size = make_frame(frame, fin, opcode, true, z, n);
    frame[0] |= 0x40;
    client_send(c, frame, frame_size);
    free(frame);
}

/* read a text message, compressed (rsv1) or not, and compare it */
static void expect_message(struct client *c, bool rsv1, const void *data, size_t size, int bits)
{
    static uint8_t out[BIG_SIZE];
    struct frame f;
    CHECK(ws_read(c, &f, 3.0));
    CHECK(f.fin);
    CHECK_EQ(f.opcode, 1);
    if (f.rsv1 != rsv1) {
        fprintf(stderr, "expected rsv1 %d, got %d (size %zu)\n", rsv1, f.rsv1, size);
        exit(1);
    }
    if (!rsv1) {
        CHECK_EQ(f.size, size);
        CHECK(memcmp(f.data, data, size) == 0);
        return;
    }
    CHECK(f.size < size);
    ssize_t n = client_inflate(f.data, f.size, out, sizeof(out), bits);
    CHECK_EQ(n, (ssize_t)size);
    CHECK(memcmp(out, data, size) == 0);
}

static struct client *connect_with(const char *extensions, char *head, size_t head_size)
{
    char headers[512];
    snprintf(headers, sizeof(headers), "%s", extensions);
    struct client *c = client_new();
    CHECK_EQ(client_handshake(c, "/", headers, head, head_size), 101);
    ut_run_for(0.01);
    return c;
}

# define OFFER "Sec-WebSocket-Extensions: permessage-deflate\r\n"
# define AGREED "Sec-WebSocket-Extensions: permessage-deflate; server_no_context_takeover; client_no_context_takeover\r\n"

static void on_open(nw_ses *ses)
{
    last_deflated = nw_ws_deflated(ses);
    saved_id = ses->id;
}

static void on_message(nw_ses *ses, bool binary, void *data, size_t size)
{
    char *s = data;
    size_t z_size = 0;
    void *z = NULL;
    if (!binary && (strncmp(s, "pre:", 4) == 0 || strncmp(s, "only:", 5) == 0 || strncmp(s, "bpre:", 5) == 0)) {
        char *text = strchr(s, ':') + 1;
        z = nw_ws_deflate(text, strlen(text), 0, &z_size);
        CHECK(z != NULL);
        if (s[0] == 'p')
            last_ret = nw_ws_send_deflated(ses, false, text, strlen(text), z, z_size);
        else if (s[0] == 'o')
            last_ret = nw_ws_send_deflated(ses, false, NULL, 0, z, z_size);
        else
            last_ret = nw_ws_broadcast_deflated(svr, false, text, strlen(text), z, z_size);
        free(z);
    } else if (!binary && strncmp(s, "bcast:", 6) == 0) {
        last_ret = nw_ws_broadcast_text(svr, s + 6);
    } else if (binary) {
        nw_ws_send_binary(ses, data, size);
    } else {
        nw_ws_send_text(ses, s);
    }
}

static nw_ws_svr *start(nw_ws_svr_cfg *cfg, nw_ws_svr_type *type)
{
    nw_ws_svr *s = nw_ws_svr_create(cfg, type, NULL);
    CHECK(s != NULL);
    CHECK_EQ(nw_ws_svr_start(s), 0);
    CHECK_EQ(nw_sock_local_addr(s->raw_svr->binds[0].sockfd, &addr), 0);
    return s;
}

/* with threads: the callbacks run on the workers */
static uint64_t hub_ids[4];
static int hub_open_count;

static void on_hub_open(nw_ses *ses)
{
    int i = __atomic_fetch_add(&hub_open_count, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&hub_ids[i], ses->id, __ATOMIC_RELEASE);
}

static void on_hub_message(nw_ses *ses, bool binary, void *data, size_t size)
{
    nw_ws_send_text(ses, data);
}

int main(void)
{
    struct client *c, *c2;
    struct frame f;
    char head[2048];
    uint8_t raw[256];
    size_t raw_size;
    static char text[BIG_SIZE];
    static uint8_t z[BIG_SIZE];

    /* compressible text, and random bytes that are not */
    for (size_t i = 0; i < 5000; ++i)
        text[i] = 'a' + (i * 7) % 26;
    text[5000] = '\0';
    char noise[201];
    uint32_t seed = 7;
    for (int i = 0; i < 200; ++i) {
        seed = seed * 1103515245 + 12345;
        noise[i] = 1 + (seed >> 16) % 255;
    }
    noise[200] = '\0';

    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_ws_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    nw_ws_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_message = on_message;
    type.on_open = on_open;

    /*
     * a server without deflate declines the offer
     */
    svr = start(&cfg, &type);
    c = connect_with(OFFER, head, sizeof(head));
    CHECK(strstr(head, "Sec-WebSocket-Extensions") == NULL);
    CHECK(!last_deflated);
    send_deflated(c, true, 1, "hello", 5);              /* RSV1 was not agreed on */
    expect_close(c, 1002);
    client_free(c);
    nw_ws_svr_release(svr);

    /*
     * what is offered, what is answered
     */
    cfg.deflate = true;
    cfg.deflate_min_size = 100;
    svr = start(&cfg, &type);
    c = connect_with("", head, sizeof(head));
    CHECK(strstr(head, "Sec-WebSocket-Extensions") == NULL);
    CHECK(!last_deflated);
    client_free(c);
    c = connect_with(OFFER, head, sizeof(head));
    CHECK(strstr(head, AGREED) != NULL);
    CHECK(last_deflated);
    client_free(c);
    /* what a browser sends */
    c = connect_with("Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n", head, sizeof(head));
    CHECK(strstr(head, AGREED) != NULL);
    client_free(c);
    c = connect_with("Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=10; client_no_context_takeover\r\n", head, sizeof(head));
    CHECK(strstr(head, "server_no_context_takeover; client_no_context_takeover; server_max_window_bits=10\r\n") != NULL);
    client_free(c);
    /* declined: a window of 8 bits, unknown, repeated or bad parameters,
     * another extension */
    static const char *declined[] = {
        "Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=8\r\n",
        "Sec-WebSocket-Extensions: permessage-deflate; foo\r\n",
        "Sec-WebSocket-Extensions: permessage-deflate; client_no_context_takeover; client_no_context_takeover\r\n",
        "Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits\r\n",
        "Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=16\r\n",
        "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits=7\r\n",
        "Sec-WebSocket-Extensions: permessage-deflate; server_no_context_takeover=1\r\n",
        "Sec-WebSocket-Extensions: x-webkit-deflate-frame\r\n",
    };
    for (size_t i = 0; i < sizeof(declined) / sizeof(declined[0]); ++i) {
        c = connect_with(declined[i], head, sizeof(head));
        CHECK(strstr(head, "Sec-WebSocket-Extensions") == NULL);
        CHECK(!last_deflated);
        client_free(c);
    }
    /* the first offer that can be taken, in a list or in a second header;
     * a quoted value */
    c = connect_with("Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=8, permessage-deflate\r\n", head, sizeof(head));
    CHECK(strstr(head, AGREED) != NULL);
    client_free(c);
    c = connect_with("Sec-WebSocket-Extensions: foo\r\nSec-WebSocket-Extensions: permessage-deflate\r\n", head, sizeof(head));
    CHECK(strstr(head, AGREED) != NULL);
    client_free(c);
    c = connect_with("Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=\"12\"\r\n", head, sizeof(head));
    CHECK(strstr(head, "server_max_window_bits=12\r\n") != NULL);
    client_free(c);

    /*
     * receiving and sending on a connection that agreed
     */
    c = connect_with(OFFER, head, sizeof(head));
    /* compressed in one frame: big enough to be compressed back */
    send_deflated(c, true, 1, text, 5000);
    expect_message(c, true, text, 5000, 15);
    /* small: plain back. compressed, in several frames */
    send_deflated(c, true, 1, "hi", 2);
    expect_message(c, false, "hi", 2, 15);
    size_t n = client_deflate(text, 5000, z, sizeof(z), 15);
    raw_size = make_frame(raw, false, 1, true, z, 10);
    raw[0] |= 0x40;
    client_send(c, raw, raw_size);
    uint8_t *frame = malloc(n + 16);
    size_t frame_size = make_frame(frame, true, 0, true, z + 10, n - 10);
    client_send(c, frame, frame_size);
    free(frame);
    expect_message(c, true, text, 5000, 15);
    /* plain on the same connection; random bytes that do not get smaller
     * go plain */
    ws_send_text(c, text);
    expect_message(c, true, text, 5000, 15);
    ws_send_text(c, noise);
    expect_message(c, false, noise, 200, 15);
    /* an empty compressed message is one byte */
    send_deflated(c, true, 1, "", 0);
    expect_message(c, false, "", 0, 15);
    /* binary */
    send_deflated(c, true, 2, text, 5000);
    CHECK(ws_read(c, &f, 3.0));
    CHECK(f.rsv1 && f.opcode == 2);
    client_free(c);

    /* what fails the connection */
    c = connect_with(OFFER, head, sizeof(head));
    raw_size = make_frame(raw, false, 1, true, "a", 1);
    raw_size += make_frame(raw + raw_size, true, 0, true, "b", 1);
    raw[raw_size - 7] |= 0x40;                          /* RSV1 on a continuation */
    client_send(c, raw, raw_size);
    expect_close(c, 1002);
    client_free(c);
    c = connect_with(OFFER, head, sizeof(head));
    raw_size = make_frame(raw, true, 9, true, "p", 1);
    raw[0] |= 0x40;                                     /* on a ping */
    client_send(c, raw, raw_size);
    expect_close(c, 1002);
    client_free(c);
    c = connect_with(OFFER, head, sizeof(head));
    raw_size = make_frame(raw, true, 1, true, "x", 1);
    raw[0] |= 0x20;                                     /* RSV2 */
    client_send(c, raw, raw_size);
    expect_close(c, 1002);
    client_free(c);
    c = connect_with(OFFER, head, sizeof(head));
    raw_size = make_frame(raw, true, 1, true, "\xff\xff\xff\xff", 4);
    raw[0] |= 0x40;                                     /* not DEFLATE */
    client_send(c, raw, raw_size);
    expect_close(c, 1007);
    client_free(c);
    /* cut short: the first part of a good message, which zlib decodes
     * without a word (regression: what it gave was passed on as the
     * message). and the whole of it, with the 00 00 ff ff left in and a
     * block begun after it that does not end */
    {
        static const char text[] = "the quick brown fox jumps over the lazy dog, "
            "the quick brown fox jumps over the lazy dog once more";
        uint8_t z[256];
        size_t n = client_deflate(text, sizeof(text) - 1, z, sizeof(z), 15);
        CHECK(n > 12);
        c = connect_with(OFFER, head, sizeof(head));
        raw_size = make_frame(raw, true, 1, true, z, n - 6);
        raw[0] |= 0x40;
        client_send(c, raw, raw_size);
        expect_close(c, 1007);
        client_free(c);
        memcpy(z + n, "\x00\x00\xff\xff\x03", 5);
        c = connect_with(OFFER, head, sizeof(head));
        raw_size = make_frame(raw, true, 1, true, z, n + 5);
        raw[0] |= 0x40;
        client_send(c, raw, raw_size);
        expect_close(c, 1007);
        client_free(c);
        /* the same, as it should be, still goes through */
        c = connect_with(OFFER, head, sizeof(head));
        raw_size = make_frame(raw, true, 1, true, z, n);
        raw[0] |= 0x40;
        client_send(c, raw, raw_size);
        expect_message(c, false, text, sizeof(text) - 1, 15);
        client_free(c);
    }
    /* a bomb: 1M of zeros in about 1K, over max_message_size (64K) */
    char *zeros = calloc(1, 1024 * 1024);
    c = connect_with(OFFER, head, sizeof(head));
    send_deflated(c, true, 2, zeros, 1024 * 1024);
    expect_close(c, 1009);
    client_free(c);
    /* just under the limit, which leaves the buffer of the thread bigger
     * than the limit; then just over it, which fits that buffer */
    c = connect_with(OFFER, head, sizeof(head));
    send_deflated(c, true, 2, zeros, 65536);
    CHECK(ws_read(c, &f, 3.0));
    CHECK(f.rsv1 && f.opcode == 2);
    send_deflated(c, true, 2, zeros, 65537);
    expect_close(c, 1009);
    client_free(c);
    free(zeros);

    /* the window the client asked for: 2000 random bytes, five times over,
     * can only be compressed with a window of more than 10 bits. sent with
     * one of 10 bits, it has to inflate with 10 */
    char *repeats = malloc(10001);
    for (int i = 0; i < 2000; ++i) {
        seed = seed * 1103515245 + 12345;
        repeats[i] = 'A' + (seed >> 16) % 60;
    }
    for (int i = 1; i < 5; ++i)
        memcpy(repeats + i * 2000, repeats, 2000);
    repeats[10000] = '\0';
    c = connect_with("Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=10\r\n", head, sizeof(head));
    ws_send_text(c, repeats);
    expect_message(c, true, repeats, 10000, 10);
    /* compressed by the application, with 15 bits: plain for this one */
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "pre:%.50s", text);
    ws_send_text(c, cmd);
    expect_message(c, false, text, 50, 15);
    client_free(c);

    /*
     * compressed by the application, to one connection and to all
     */
    c = connect_with(OFFER, head, sizeof(head));
    c2 = connect_with("", head, sizeof(head));
    snprintf(cmd, sizeof(cmd), "pre:%.50s", text);       /* small, but compressed by the application */
    ws_send_text(c, cmd);
    expect_message(c, true, text, 50, 15);
    CHECK_EQ(last_ret, 0);
    ws_send_text(c2, cmd);
    expect_message(c2, false, text, 50, 15);
    snprintf(cmd, sizeof(cmd), "only:%.50s", text);
    ws_send_text(c2, cmd);                              /* nothing it can take */
    client_pump(c2, 0.05);
    CHECK_EQ(last_ret, -1);
    CHECK_EQ(c2->len, 0);
    ws_send_text(c, cmd);
    expect_message(c, true, text, 50, 15);
    snprintf(cmd, sizeof(cmd), "bpre:%.50s", text);
    ws_send_text(c2, cmd);
    expect_message(c, true, text, 50, 15);
    expect_message(c2, false, text, 50, 15);
    /* a broadcast of the library, compressed once */
    char *bcast = malloc(5007);
    memcpy(bcast, "bcast:", 6);
    memcpy(bcast + 6, text, 5001);
    ws_send_text(c2, bcast);
    expect_message(c, true, text, 5000, 15);
    expect_message(c2, false, text, 5000, 15);
    ws_send_text(c, "bcast:short");
    expect_message(c, false, "short", 5, 15);
    expect_message(c2, false, "short", 5, 15);
    /* by id, on the same thread */
    uint64_t id = saved_id;
    {
        size_t zs;
        void *zd = nw_ws_deflate(text, 5000, 9, &zs);
        CHECK(zd != NULL);
        CHECK_EQ(nw_ws_send_deflated_id(svr, id, false, text, 5000, zd, zs), 0);
        free(zd);
        expect_message(c2, false, text, 5000, 15);
    }
    client_free(c);
    client_free(c2);
    nw_ws_svr_release(svr);

    /*
     * deflate_min_size 0: agreed on, received, but nothing compressed by
     * the library
     */
    cfg.deflate_min_size = 0;
    svr = start(&cfg, &type);
    c = connect_with(OFFER, head, sizeof(head));
    CHECK(strstr(head, AGREED) != NULL);
    send_deflated(c, true, 1, text, 5000);
    expect_message(c, false, text, 5000, 15);
    snprintf(cmd, sizeof(cmd), "pre:%.50s", text);
    ws_send_text(c, cmd);
    expect_message(c, true, text, 50, 15);
    client_free(c);
    nw_ws_svr_release(svr);

    /*
     * with threads: a message by id from this thread is compressed on the
     * worker, a broadcast and a message of the application go in both
     * forms
     */
    cfg.deflate_min_size = 100;
    cfg.thread_count = 2;
    type.on_open = on_hub_open;
    type.on_message = on_hub_message;
    svr = start(&cfg, &type);
    c = connect_with(OFFER, head, sizeof(head));
    c2 = connect_with("", head, sizeof(head));
    for (int i = 0; i < 300 && __atomic_load_n(&hub_open_count, __ATOMIC_ACQUIRE) < 2; ++i)
        ut_run_for(0.01);
    CHECK_EQ(__atomic_load_n(&hub_open_count, __ATOMIC_ACQUIRE), 2);
    uint64_t id1 = __atomic_load_n(&hub_ids[0], __ATOMIC_ACQUIRE);
    uint64_t id2 = __atomic_load_n(&hub_ids[1], __ATOMIC_ACQUIRE);
    /* a compressed message to a worker, and back */
    send_deflated(c, true, 1, text, 5000);
    expect_message(c, true, text, 5000, 15);
    for (int round = 0; round < 2; ++round) {
        uint64_t target = round == 0 ? id1 : id2;
        CHECK_EQ(nw_ws_send_text_id(svr, target, text), 0);
    }
    /* each client gets one: compressed for c, plain for c2 */
    expect_message(c, true, text, 5000, 15);
    expect_message(c2, false, text, 5000, 15);
    CHECK_EQ(nw_ws_broadcast_text(svr, text), 0);
    expect_message(c, true, text, 5000, 15);
    expect_message(c2, false, text, 5000, 15);
    size_t zs;
    void *zd = nw_ws_deflate(text, 50, 0, &zs);
    CHECK_EQ(nw_ws_send_deflated_id(svr, id1, false, text, 50, zd, zs), 0);
    CHECK_EQ(nw_ws_send_deflated_id(svr, id2, false, text, 50, zd, zs), 0);
    expect_message(c, true, text, 50, 15);
    expect_message(c2, false, text, 50, 15);
    CHECK_EQ(nw_ws_broadcast_deflated(svr, false, NULL, 0, zd, zs), 0);
    expect_message(c, true, text, 50, 15);
    client_pump(c2, 0.05);
    CHECK_EQ(c2->len, 0);                                   /* nothing it can take */
    free(zd);
    client_free(c);
    client_free(c2);
    nw_ws_svr_release(svr);

    free(bcast);
    free(repeats);
    nw_loop_release();
    return 0;
}
