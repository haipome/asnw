/*
 * WebSocket client on the loop, see nw_ws_clt.h.
 */

# include <errno.h>
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <strings.h>
# include <sys/random.h>
# include <zlib.h>

# include "nw_clt.h"
# include "nw_timer.h"
# include "nw_ws_clt.h"

# define DEFAULT_MESSAGE_SIZE   (1024 * 1024)
# define DEFAULT_PING_INTERVAL  30.0
# define DEFAULT_TIMEOUT        10.0
# define DEFAULT_RECONNECT      1.0
/* the answer to the handshake, at most */
# define HANDSHAKE_MAX_SIZE     16384
/* a smaller message is not worth compressing */
# define DEFLATE_MIN_SIZE       64
/* a frame header: 2 bytes, 8 more for the length, 4 for the mask */
# define FRAME_HEADER_MAX       14

# define OP_CONTINUATION 0x0
# define OP_TEXT         0x1
# define OP_BINARY       0x2
# define OP_CLOSE        0x8
# define OP_PING         0x9
# define OP_PONG         0xA
# define FIN             0x80
# define RSV1            0x40
# define CLOSE_NONE      1005
# define CLOSE_ABNORMAL  1006
# define CLOSE_PROTOCOL  1002
# define CLOSE_TOO_BIG   1009

enum { CLOSED, HANDSHAKE, OPEN, CLOSING };


/*
 * the handshake needs base64(sha1(key + guid)), as nw_ws_svr.c does
 */

static uint32_t rol32(uint32_t value, int bits)
{
    return (value << bits) | (value >> (32 - bits));
}

static void sha1_block(uint32_t state[5], const uint8_t block[64])
{
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
            ((uint32_t)block[i * 4 + 2] << 8) | block[i * 4 + 3];
    }
    for (int i = 16; i < 80; ++i)
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | (~b & d);
            k = 0x5A827999;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDC;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6;
        }
        uint32_t temp = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = temp;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

static void sha1(const void *data, size_t size, uint8_t digest[20])
{
    uint32_t state[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    const uint8_t *p = data;
    size_t left = size;
    for (; left >= 64; left -= 64, p += 64)
        sha1_block(state, p);
    uint8_t tail[128];
    size_t tail_size = left < 56 ? 64 : 128;
    memset(tail, 0, sizeof(tail));
    memcpy(tail, p, left);
    tail[left] = 0x80;
    uint64_t bits = (uint64_t)size * 8;
    for (int i = 0; i < 8; ++i)
        tail[tail_size - 1 - i] = (uint8_t)(bits >> (i * 8));
    sha1_block(state, tail);
    if (tail_size == 128)
        sha1_block(state, tail + 64);
    for (int i = 0; i < 5; ++i) {
        digest[i * 4] = (uint8_t)(state[i] >> 24);
        digest[i * 4 + 1] = (uint8_t)(state[i] >> 16);
        digest[i * 4 + 2] = (uint8_t)(state[i] >> 8);
        digest[i * 4 + 3] = (uint8_t)state[i];
    }
}

static void base64_encode(const uint8_t *data, size_t size, char *out)
{
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t pos = 0;
    for (size_t i = 0; i < size; i += 3) {
        uint32_t n = (uint32_t)data[i] << 16;
        if (i + 1 < size)
            n |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < size)
            n |= data[i + 2];
        out[pos++] = table[(n >> 18) & 63];
        out[pos++] = table[(n >> 12) & 63];
        out[pos++] = i + 1 < size ? table[(n >> 6) & 63] : '=';
        out[pos++] = i + 2 < size ? table[n & 63] : '=';
    }
    out[pos] = '\0';
}

/*
 * buffers and randomness
 */

static bool reserve(uint8_t **buf, size_t *cap, size_t size)
{
    if (*cap >= size)
        return true;
    size_t want = *cap ? *cap : 4096;
    while (want < size)
        want *= 2;
    uint8_t *p = realloc(*buf, want);
    if (p == NULL)
        return false;
    *buf = p;
    *cap = want;
    return true;
}

/* bytes for masks and keys, from getrandom, a pool at a time */
static bool random_bytes(nw_ws_clt *ws, uint8_t *out, size_t size)
{
    if (ws->send.random_left < size) {
        if (getrandom(ws->send.random, sizeof(ws->send.random), 0) != (ssize_t)sizeof(ws->send.random))
            return false;
        ws->send.random_left = sizeof(ws->send.random);
    }
    memcpy(out, ws->send.random + sizeof(ws->send.random) - ws->send.random_left, size);
    ws->send.random_left -= size;
    return true;
}

static void report(nw_ws_clt *ws, const char *fmt, const char *detail)
{
    if (ws->type.on_error) {
        char message[256];
        snprintf(message, sizeof(message), fmt, detail);
        ws->type.on_error(ws, message);
    }
}

/*
 * sending
 */

/* one frame, final, masked. first is FIN, RSV1 and the opcode */
static int send_frame(nw_ws_clt *ws, uint8_t first, const void *data, size_t size)
{
    if (!reserve(&ws->send.out, &ws->send.out_cap, FRAME_HEADER_MAX + size))
        return -1;
    uint8_t *p = ws->send.out;
    size_t n = 0;
    p[n++] = first;
    if (size < 126) {
        p[n++] = 0x80 | (uint8_t)size;
    } else if (size <= 0xffff) {
        p[n++] = 0x80 | 126;
        p[n++] = (uint8_t)(size >> 8);
        p[n++] = (uint8_t)size;
    } else {
        p[n++] = 0x80 | 127;
        for (int i = 7; i >= 0; --i)
            p[n++] = (uint8_t)((uint64_t)size >> (i * 8));
    }
    uint8_t *mask = p + n;
    if (!random_bytes(ws, mask, 4))
        return -1;
    n += 4;
    const uint8_t *in = data;
    for (size_t i = 0; i < size; ++i)
        p[n + i] = in[i] ^ mask[i & 3];
    return nw_ses_send(&ws->clt->ses, p, n + size);
}

/* compressed on its own, as client_no_context_takeover says. -1 if not */
static ssize_t deflate_message(nw_ws_clt *ws, const void *data, size_t size)
{
    z_stream *zs = &ws->deflate.deflater;
    if (ws->deflate.deflater_ready) {
        deflateReset(zs);
    } else {
        memset(zs, 0, sizeof(*zs));
        if (deflateInit2(zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK)
            return -1;
        ws->deflate.deflater_ready = true;
    }
    if (!reserve(&ws->send.deflated, &ws->send.deflated_cap, deflateBound(zs, size) + 16))
        return -1;
    zs->next_in = (Bytef *)data;
    zs->avail_in = (uInt)size;
    zs->next_out = ws->send.deflated;
    zs->avail_out = (uInt)ws->send.deflated_cap;
    if (deflate(zs, Z_SYNC_FLUSH) != Z_OK || zs->avail_in != 0 || zs->avail_out == 0)
        return -1;
    size_t n = ws->send.deflated_cap - zs->avail_out;
    /* the 00 00 ff ff of the sync flush is left out */
    if (n < 4 || memcmp(ws->send.deflated + n - 4, "\x00\x00\xff\xff", 4) != 0)
        return -1;
    return n - 4;
}

static int send_message(nw_ws_clt *ws, uint8_t opcode, const void *data, size_t size)
{
    if (ws->state != OPEN || size > ws->cfg.max_message_size)
        return -1;
    if (ws->deflate.agreed && size >= DEFLATE_MIN_SIZE) {
        ssize_t n = deflate_message(ws, data, size);
        if (n >= 0 && (size_t)n < size)
            return send_frame(ws, FIN | RSV1 | opcode, ws->send.deflated, n);
    }
    return send_frame(ws, FIN | opcode, data, size);
}

static void send_close(nw_ws_clt *ws, int code, const char *reason)
{
    uint8_t payload[125];
    size_t n = 0;
    if (code != CLOSE_NONE) {
        payload[n++] = (uint8_t)(code >> 8);
        payload[n++] = (uint8_t)code;
        size_t len = reason ? strlen(reason) : 0;
        if (len > sizeof(payload) - 2)
            len = sizeof(payload) - 2;
        if (len > 0)
            memcpy(payload + n, reason, len);
        n += len;
    }
    send_frame(ws, FIN | OP_CLOSE, payload, n);
}

/*
 * the connection
 */

/* drop it: on_close follows, through nw_clt, and a connect again after
 * reconnect, unless nw_ws_clt_stop */
static void drop(nw_ws_clt *ws)
{
    nw_clt_stop(ws->clt);
}

static void fail(nw_ws_clt *ws, const char *fmt, const char *detail)
{
    report(ws, fmt, detail);
    drop(ws);
}

static void on_timeout(nw_timer *timer, void *privdata)
{
    nw_ws_clt *ws = privdata;
    if (ws->state == HANDSHAKE)
        fail(ws, "handshake: %s", "no answer in time");
    else if (ws->state == CLOSING)
        /* the close was not answered: closed all the same */
        nw_clt_stop(ws->clt);
}

static void on_restart(nw_timer *timer, void *privdata)
{
    nw_ws_clt *ws = privdata;
    if (!ws->life.stopped)
        nw_clt_start(ws->clt);
}

static void on_ping(nw_timer *timer, void *privdata)
{
    nw_ws_clt *ws = privdata;
    if (ws->state != OPEN)
        return;
    if (nw_loop_monotonic() - ws->life.last_heard > ws->cfg.ping_interval + ws->cfg.timeout) {
        fail(ws, "%s", "the server said nothing in time");
        return;
    }
    send_frame(ws, FIN | OP_PING, NULL, 0);
}

static void timer_start(nw_ws_clt *ws, double seconds, nw_timer_callback callback)
{
    nw_timer_stop(&ws->life.timer);
    nw_timer_set(&ws->life.timer, seconds, false, callback, ws);
    nw_timer_start(&ws->life.timer);
}

static void on_connect(nw_ses *ses, bool result)
{
    nw_ws_clt *ws = ses->privdata;
    if (!result)
        return;
    uint8_t raw[16];
    char key[32];
    if (!random_bytes(ws, raw, sizeof(raw))) {
        fail(ws, "handshake: %s", "no random bytes");
        return;
    }
    base64_encode(raw, sizeof(raw), key);
    char input[96];
    uint8_t digest[20];
    int len = snprintf(input, sizeof(input), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    sha1(input, len, digest);
    base64_encode(digest, sizeof(digest), ws->handshake.accept);

    char head[8192];
    size_t n = 0;
    char host[300];
    /* the port only if it is not the one of the scheme, as browsers do */
    if (ws->url.port == (ws->url.tls ? 443 : 80))
        snprintf(host, sizeof(host), "%s", ws->url.host);
    else
        snprintf(host, sizeof(host), "%s:%d", ws->url.host, ws->url.port);
    n += snprintf(head + n, sizeof(head) - n,
            "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n", ws->url.path, host, key);
    if (ws->handshake.protocol && n < sizeof(head))
        n += snprintf(head + n, sizeof(head) - n, "Sec-WebSocket-Protocol: %s\r\n", ws->handshake.protocol);
    if (ws->cfg.deflate && n < sizeof(head))
        n += snprintf(head + n, sizeof(head) - n,
                "Sec-WebSocket-Extensions: permessage-deflate; client_no_context_takeover; server_no_context_takeover\r\n");
    for (char **h = ws->handshake.headers; h && *h && n < sizeof(head); ++h)
        n += snprintf(head + n, sizeof(head) - n, "%s\r\n", *h);
    if (n + 2 >= sizeof(head)) {
        fail(ws, "handshake: %s", "the request is too long");
        return;
    }
    n += snprintf(head + n, sizeof(head) - n, "\r\n");
    ws->state = HANDSHAKE;
    timer_start(ws, ws->cfg.timeout, on_timeout);
    if (nw_ses_send(ses, head, n) < 0)
        fail(ws, "handshake: can't send: %s", strerror(errno));
}

/* the end of a connection, from nw_clt: lost, failed, or stopped */
static void on_close(nw_ses *ses)
{
    nw_ws_clt *ws = ses->privdata;
    nw_timer_stop(&ws->life.ping_timer);
    nw_timer_stop(&ws->life.timer);
    bool was_open = ws->life.opened;
    int code = ws->close.code ? ws->close.code : CLOSE_ABNORMAL;
    char reason[sizeof(ws->close.reason)];
    snprintf(reason, sizeof(reason), "%s", ws->close.reason);
    ws->life.opened = false;
    ws->state = CLOSED;
    ws->recv.in_message = false;
    ws->recv.msg_size = 0;
    ws->recv.error[0] = 0;
    ws->close.code = 0;
    ws->close.reason[0] = 0;
    ws->deflate.agreed = false;
    free(ws->chosen);
    ws->chosen = NULL;
    if (ws->deflate.inflater_ready) {
        inflateEnd(&ws->deflate.inflater);
        ws->deflate.inflater_ready = false;
    }
    if (was_open && ws->type.on_close) {
        ws->life.in_close = true;
        ws->type.on_close(ws, code, reason);
        ws->life.in_close = false;
        /* started again from the callback: that start stands */
        if (ws->life.started_in_close) {
            ws->life.started_in_close = false;
            return;
        }
    }
    /* however it ended, nw_clt would connect again at once after a loss:
     * stopped here, and started again after reconnect, unless nw_ws_clt_stop */
    nw_clt_stop(ws->clt);
    if (!ws->life.stopped)
        timer_start(ws, ws->cfg.reconnect, on_restart);
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    report(ses->privdata, "%s", msg);
}

/* is token in a list of them, "a, b, c", case aside */
static bool has_token(const char *value, const char *token)
{
    size_t len = strlen(token);
    for (const char *p = value; *p; ) {
        while (*p == ' ' || *p == '\t' || *p == ',')
            ++p;
        const char *end = p;
        while (*end && *end != ',')
            ++end;
        const char *last = end;
        while (last > p && (last[-1] == ' ' || last[-1] == '\t'))
            --last;
        if ((size_t)(last - p) == len && strncasecmp(p, token, len) == 0)
            return true;
        p = end;
    }
    return false;
}

/* the parameters of permessage-deflate in the answer */
static bool deflate_answer_ok(nw_ws_clt *ws, const char *value)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", value);
    char *save = NULL;
    char *first = strtok_r(buf, ";", &save);
    if (first == NULL)
        return false;
    while (*first == ' ')
        ++first;
    if (strncasecmp(first, "permessage-deflate", 18) != 0 || (first[18] && first[18] != ' '))
        return false;
    for (char *p = strtok_r(NULL, ";", &save); p; p = strtok_r(NULL, ";", &save)) {
        while (*p == ' ')
            ++p;
        size_t len = strcspn(p, " =");
        if (len == 26 && strncasecmp(p, "server_no_context_takeover", 26) == 0)
            ws->deflate.server_no_takeover = true;
        else if (len == 26 && strncasecmp(p, "client_no_context_takeover", 26) == 0)
            ;
        else if (len == 22 && strncasecmp(p, "server_max_window_bits", 22) == 0)
            ;
        else
            /* client_max_window_bits was not offered; nothing else exists */
            return false;
    }
    return true;
}

/* the answer to the handshake, head is '\0' terminated */
static void on_handshake(nw_ws_clt *ws, char *head)
{
    char *save = NULL;
    char *line = strtok_r(head, "\r\n", &save);
    if (line == NULL || strncmp(line, "HTTP/1.1 101", 12) != 0) {
        fail(ws, "handshake refused: %s", line ? line : "");
        return;
    }
    bool upgrade = false, connection = false, accept = false, deflate = false;
    const char *protocol = NULL;
    ws->deflate.server_no_takeover = false;
    while ((line = strtok_r(NULL, "\r\n", &save)) != NULL) {
        char *colon = strchr(line, ':');
        if (colon == NULL)
            continue;
        *colon = 0;
        char *value = colon + 1;
        while (*value == ' ' || *value == '\t')
            ++value;
        size_t vlen = strlen(value);
        while (vlen > 0 && (value[vlen - 1] == ' ' || value[vlen - 1] == '\t'))
            value[--vlen] = 0;
        if (strcasecmp(line, "Upgrade") == 0)
            upgrade |= has_token(value, "websocket");
        else if (strcasecmp(line, "Connection") == 0)
            connection |= has_token(value, "upgrade");
        else if (strcasecmp(line, "Sec-WebSocket-Accept") == 0)
            accept = strcmp(value, ws->handshake.accept) == 0;
        else if (strcasecmp(line, "Sec-WebSocket-Protocol") == 0)
            protocol = value;
        else if (strcasecmp(line, "Sec-WebSocket-Extensions") == 0) {
            if (!ws->cfg.deflate || deflate || !deflate_answer_ok(ws, value)) {
                fail(ws, "handshake: an extension not asked for: %s", value);
                return;
            }
            deflate = true;
        }
    }
    if (!upgrade || !connection || !accept) {
        fail(ws, "handshake: %s", !accept ? "Sec-WebSocket-Accept is wrong" : "not an upgrade to websocket");
        return;
    }
    if (protocol && (ws->handshake.protocol == NULL || strcmp(protocol, ws->handshake.protocol) != 0)) {
        fail(ws, "handshake: a subprotocol not asked for: %s", protocol);
        return;
    }
    if (protocol) {
        ws->chosen = strdup(protocol);
        if (ws->chosen == NULL) {
            fail(ws, "handshake: %s", "out of memory");
            return;
        }
    }
    ws->deflate.agreed = deflate;
    ws->state = OPEN;
    ws->life.opened = true;
    ws->life.last_heard = nw_loop_monotonic();
    nw_timer_stop(&ws->life.timer);
    nw_timer_set(&ws->life.ping_timer, ws->cfg.ping_interval, true, on_ping, ws);
    nw_timer_start(&ws->life.ping_timer);
    if (ws->type.on_open)
        ws->type.on_open(ws, ws->chosen);
}

static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    nw_ws_clt *ws = ses->privdata;
    uint8_t *p = data;
    if (ws->recv.error[0])
        return max;

    if (ws->state == HANDSHAKE) {
        size_t limit = max < HANDSHAKE_MAX_SIZE ? max : HANDSHAKE_MAX_SIZE;
        for (size_t i = 0; i + 4 <= limit; ++i) {
            if (p[i] == '\r' && memcmp(p + i, "\r\n\r\n", 4) == 0)
                return i + 4;
        }
        if (max >= HANDSHAKE_MAX_SIZE) {
            /* decode_pkg must not close: on_recv_pkg does */
            snprintf(ws->recv.error, sizeof(ws->recv.error), "the answer to the handshake is too big");
            return max;
        }
        return 0;
    }

    if (max < 2)
        return 0;
    uint8_t opcode = p[0] & 0x0f;
    bool fin = (p[0] & FIN) != 0;
    bool control = opcode >= OP_CLOSE;
    uint64_t size = p[1] & 0x7f;
    uint32_t header = 2;
    /* a server never masks; RSV1 only on the first frame of a compressed
     * message; the other reserved bits never; a control frame is short and
     * whole */
    if ((p[1] & 0x80) || (p[0] & 0x30) || ((p[0] & RSV1) && (!ws->deflate.agreed || control || opcode == OP_CONTINUATION)) ||
            (opcode > OP_BINARY && opcode < OP_CLOSE) || opcode > OP_PONG || (control && (!fin || size > 125))) {
        snprintf(ws->recv.error, sizeof(ws->recv.error), "protocol error in a frame");
        return max;
    }
    if (size == 126) {
        if (max < 4)
            return 0;
        size = ((uint64_t)p[2] << 8) | p[3];
        header = 4;
    } else if (size == 127) {
        if (max < 10)
            return 0;
        size = 0;
        for (int i = 0; i < 8; ++i)
            size = (size << 8) | p[2 + i];
        header = 10;
    }
    /* the length is checked before it is added to: it can be anything */
    if (size > ws->cfg.max_message_size) {
        snprintf(ws->recv.error, sizeof(ws->recv.error), "a message over %u bytes", ws->cfg.max_message_size);
        return max;
    }
    ws->recv.header_size = header;
    ws->recv.payload_size = (uint32_t)size;
    size_t total = header + (size_t)size;
    return max >= total ? (int)total : 0;
}

/* a compressed message, its 00 00 ff ff put back, inflated. -1 if broken,
 * -2 if too big */
static ssize_t inflate_message(nw_ws_clt *ws)
{
    z_stream *zs = &ws->deflate.inflater;
    if (!ws->deflate.inflater_ready) {
        memset(zs, 0, sizeof(*zs));
        if (inflateInit2(zs, -15) != Z_OK)
            return -1;
        ws->deflate.inflater_ready = true;
    } else if (ws->deflate.server_no_takeover) {
        inflateReset(zs);
    }
    if (!reserve(&ws->recv.msg, &ws->recv.msg_cap, ws->recv.msg_size + 4))
        return -1;
    memcpy(ws->recv.msg + ws->recv.msg_size, "\x00\x00\xff\xff", 4);
    zs->next_in = ws->recv.msg;
    zs->avail_in = (uInt)(ws->recv.msg_size + 4);
    size_t have = 0;
    for (;;) {
        if (!reserve(&ws->recv.inflated, &ws->recv.inflated_cap, have + 4096 + 1))
            return -1;
        zs->next_out = ws->recv.inflated + have;
        zs->avail_out = (uInt)(ws->recv.inflated_cap - have - 1);
        int ret = inflate(zs, Z_SYNC_FLUSH);
        have = zs->next_out - ws->recv.inflated;
        if (have > ws->cfg.max_message_size)
            return -2;
        if (ret == Z_STREAM_END) {
            /* a last block: what comes next starts over */
            inflateReset(zs);
            break;
        }
        if (ret != Z_OK && ret != Z_BUF_ERROR)
            return -1;
        if (zs->avail_in == 0 && zs->avail_out != 0)
            break;
    }
    ws->recv.inflated[have] = 0;
    return have;
}

static void deliver(nw_ws_clt *ws)
{
    bool binary = ws->recv.msg_opcode == OP_BINARY;
    ws->recv.in_message = false;
    if (ws->recv.msg_deflated) {
        ssize_t n = inflate_message(ws);
        ws->recv.msg_size = 0;
        if (n < 0) {
            fail(ws, "%s", n == -2 ? "a message too big when inflated" : "a compressed message that is broken");
            return;
        }
        ws->type.on_message(ws, binary, ws->recv.inflated, n);
        return;
    }
    if (!reserve(&ws->recv.msg, &ws->recv.msg_cap, ws->recv.msg_size + 1)) {
        fail(ws, "%s", "out of memory");
        return;
    }
    ws->recv.msg[ws->recv.msg_size] = 0;
    size_t size = ws->recv.msg_size;
    ws->recv.msg_size = 0;
    ws->type.on_message(ws, binary, ws->recv.msg, size);
}

static void on_frame(nw_ws_clt *ws, uint8_t *frame)
{
    uint8_t opcode = frame[0] & 0x0f;
    bool fin = (frame[0] & FIN) != 0;
    uint8_t *payload = frame + ws->recv.header_size;
    uint32_t size = ws->recv.payload_size;
    ws->life.last_heard = nw_loop_monotonic();

    switch (opcode) {
    case OP_PING:
        if (ws->state == OPEN)
            send_frame(ws, FIN | OP_PONG, payload, size);
        return;
    case OP_PONG:
        return;
    case OP_CLOSE: {
        int code = CLOSE_NONE;
        if (size >= 2) {
            code = (payload[0] << 8) | payload[1];
            size_t len = size - 2 < sizeof(ws->close.reason) - 1 ? size - 2 : sizeof(ws->close.reason) - 1;
            memcpy(ws->close.reason, payload + 2, len);
            ws->close.reason[len] = 0;
        }
        ws->close.code = code;
        if (ws->state == OPEN) {
            /* the server's close, answered, then connect again later */
            send_close(ws, code, NULL);
            drop(ws);
        } else {
            /* the answer to ours */
            nw_clt_stop(ws->clt);
        }
        return;
    }
    case OP_TEXT:
    case OP_BINARY:
        if (ws->recv.in_message) {
            fail(ws, "%s", "a message began inside another");
            return;
        }
        ws->recv.in_message = true;
        ws->recv.msg_opcode = opcode;
        ws->recv.msg_deflated = (frame[0] & RSV1) != 0;
        ws->recv.msg_size = 0;
        break;
    default:
        if (!ws->recv.in_message) {
            fail(ws, "%s", "a continuation of no message");
            return;
        }
        break;
    }
    if (ws->recv.msg_size + size > ws->cfg.max_message_size) {
        fail(ws, "a message over %s bytes", "max_message_size");
        return;
    }
    if (!reserve(&ws->recv.msg, &ws->recv.msg_cap, ws->recv.msg_size + size + 4)) {
        fail(ws, "%s", "out of memory");
        return;
    }
    memcpy(ws->recv.msg + ws->recv.msg_size, payload, size);
    ws->recv.msg_size += size;
    if (fin)
        deliver(ws);
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    nw_ws_clt *ws = ses->privdata;
    if (ws->recv.error[0]) {
        char error[sizeof(ws->recv.error)];
        snprintf(error, sizeof(error), "%s", ws->recv.error);
        ws->recv.error[0] = 0;
        fail(ws, "%s", error);
        return;
    }
    if (ws->state == HANDSHAKE) {
        /* "\r\n\r\n" ends it: a '\0' in place of the last '\n' */
        ((char *)data)[size - 1] = 0;
        on_handshake(ws, data);
        return;
    }
    if (ws->state == OPEN || ws->state == CLOSING)
        on_frame(ws, data);
}

/*
 * the client
 */

/* ws://host[:port][/path][?query], or wss:// */
static bool parse_url(nw_ws_clt *ws, const char *url)
{
    const char *p;
    if (strncasecmp(url, "ws://", 5) == 0) {
        p = url + 5;
    } else if (strncasecmp(url, "wss://", 6) == 0) {
        p = url + 6;
        ws->url.tls = true;
    } else {
        return false;
    }
    size_t host_len = strcspn(p, ":/?");
    if (host_len == 0 || host_len > 255 || p[0] == '[')
        return false;
    ws->url.host = strndup(p, host_len);
    p += host_len;
    ws->url.port = ws->url.tls ? 443 : 80;
    if (*p == ':') {
        char *end;
        long port = strtol(p + 1, &end, 10);
        if (end == p + 1 || port < 1 || port > 65535 || (*end && *end != '/' && *end != '?'))
            return false;
        ws->url.port = (int)port;
        p = end;
    }
    if (*p == '?') {
        ws->url.path = malloc(strlen(p) + 2);
        if (ws->url.path)
            sprintf(ws->url.path, "/%s", p);
    } else {
        ws->url.path = strdup(*p ? p : "/");
    }
    if (ws->url.host == NULL || ws->url.path == NULL)
        return false;
    /* no line break may get into the request */
    return strpbrk(ws->url.path, "\r\n ") == NULL && strpbrk(ws->url.host, "\r\n @") == NULL;
}

static void ws_free(nw_ws_clt *ws)
{
    if (ws->clt)
        nw_clt_release(ws->clt);
    nw_timer_stop(&ws->life.ping_timer);
    nw_timer_stop(&ws->life.timer);
    if (ws->deflate.inflater_ready)
        inflateEnd(&ws->deflate.inflater);
    if (ws->deflate.deflater_ready)
        deflateEnd(&ws->deflate.deflater);
    for (char **h = ws->handshake.headers; h && *h; ++h)
        free(*h);
    free(ws->handshake.headers);
    free(ws->url.host);
    free(ws->url.path);
    free(ws->handshake.protocol);
    free(ws->chosen);
    free(ws->recv.msg);
    free(ws->recv.inflated);
    free(ws->send.out);
    free(ws->send.deflated);
    free(ws);
}

nw_ws_clt *nw_ws_clt_create(nw_ws_clt_cfg *cfg, nw_ws_clt_type *type, void *privdata)
{
    if (cfg->url == NULL || type->on_message == NULL)
        return NULL;
    nw_loop_init();
    nw_ws_clt *ws = calloc(1, sizeof(nw_ws_clt));
    if (ws == NULL)
        return NULL;
    ws->cfg = *cfg;
    ws->cfg.url = NULL;
    ws->cfg.headers = NULL;
    ws->cfg.protocol = NULL;
    ws->cfg.proxy = NULL;
    ws->type = *type;
    ws->privdata = privdata;
    if (ws->cfg.max_message_size == 0)
        ws->cfg.max_message_size = DEFAULT_MESSAGE_SIZE;
    if (ws->cfg.ping_interval <= 0)
        ws->cfg.ping_interval = DEFAULT_PING_INTERVAL;
    if (ws->cfg.timeout <= 0)
        ws->cfg.timeout = DEFAULT_TIMEOUT;
    if (ws->cfg.reconnect <= 0)
        ws->cfg.reconnect = DEFAULT_RECONNECT;

    bool ok = parse_url(ws, cfg->url);
    if (ok && cfg->protocol) {
        ws->handshake.protocol = strdup(cfg->protocol);
        ok = ws->handshake.protocol && strpbrk(ws->handshake.protocol, "\r\n") == NULL;
    }
    size_t count = 0;
    for (const char *const *h = cfg->headers; h && *h; ++h)
        count++;
    if (ok) {
        ws->handshake.headers = calloc(count + 1, sizeof(char *));
        ok = ws->handshake.headers != NULL;
    }
    for (size_t i = 0; ok && i < count; ++i) {
        ws->handshake.headers[i] = strdup(cfg->headers[i]);
        ok = ws->handshake.headers[i] && strpbrk(ws->handshake.headers[i], "\r\n") == NULL;
    }
    /* to the proxy if there is one; wss without one is refused: it would
     * go out in the clear */
    nw_addr addr;
    int sock_type = 0;
    char where[300];
    snprintf(where, sizeof(where), "tcp@%s:%d", ws->url.host ? ws->url.host : "", ws->url.port);
    if (ok && ws->url.tls && cfg->proxy == NULL)
        ok = false;
    if (ok)
        ok = nw_sock_addr_parse(cfg->proxy ? cfg->proxy : where, &addr, &sock_type) == 0 &&
            sock_type == SOCK_STREAM;
    if (ok) {
        nw_clt_cfg clt_cfg;
        memset(&clt_cfg, 0, sizeof(clt_cfg));
        clt_cfg.addr_count = 1;
        clt_cfg.addrs = &addr;
        clt_cfg.sock_type = SOCK_STREAM;
        clt_cfg.max_pkg_size = ws->cfg.max_message_size + FRAME_HEADER_MAX > HANDSHAKE_MAX_SIZE ?
            ws->cfg.max_message_size + FRAME_HEADER_MAX : HANDSHAKE_MAX_SIZE;
        /* what nw_clt gives a connect to answer: its own reconnect is not
         * used, on_close stops it and this client starts it again */
        clt_cfg.reconnect_timeout = ws->cfg.timeout;
        nw_clt_type clt_type;
        memset(&clt_type, 0, sizeof(clt_type));
        clt_type.decode_pkg = decode_pkg;
        clt_type.on_connect = on_connect;
        clt_type.on_close = on_close;
        clt_type.on_recv_pkg = on_recv_pkg;
        clt_type.on_error_msg = on_error_msg;
        ws->clt = nw_clt_create(&clt_cfg, &clt_type, ws);
        ok = ws->clt != NULL;
    }
    if (!ok) {
        ws_free(ws);
        return NULL;
    }
    nw_timer_set(&ws->life.ping_timer, ws->cfg.ping_interval, true, on_ping, ws);
    nw_timer_set(&ws->life.timer, ws->cfg.timeout, false, on_timeout, ws);
    return ws;
}

int nw_ws_clt_start(nw_ws_clt *ws)
{
    nw_timer_stop(&ws->life.timer);
    if (ws->life.in_close) {
        /* from on_close: the connection is over already */
        ws->life.started_in_close = true;
        ws->life.stopped = false;
        return nw_clt_start(ws->clt);
    }
    /* what goes on ends first, as any connection ends: on_close if it was
     * open, all of its state let go */
    ws->life.stopped = true;
    nw_clt_stop(ws->clt);
    ws->life.stopped = false;
    return nw_clt_start(ws->clt);
}

void nw_ws_clt_stop(nw_ws_clt *ws)
{
    ws->life.stopped = true;
    if (ws->state == OPEN) {
        ws->state = CLOSING;
        send_close(ws, 1000, NULL);
        timer_start(ws, ws->cfg.timeout, on_timeout);
        return;
    }
    if (ws->state == CLOSING)
        return;
    nw_timer_stop(&ws->life.timer);
    nw_clt_stop(ws->clt);
}

int nw_ws_clt_send_text(nw_ws_clt *ws, const char *text)
{
    return send_message(ws, OP_TEXT, text, strlen(text));
}

int nw_ws_clt_send_binary(nw_ws_clt *ws, const void *data, size_t size)
{
    return send_message(ws, OP_BINARY, data, size);
}

void nw_ws_clt_release(nw_ws_clt *ws)
{
    ws_free(ws);
}
