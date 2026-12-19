/*
 * WebSocket client on the loop, see ut_ws.h.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <strings.h>
# include <sys/random.h>
# include <zlib.h>

# include "nw_clt.h"
# include "nw_timer.h"
# include "ut_ws.h"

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

struct ut_ws {
    nw_clt *clt;
    ut_ws_cfg cfg;
    ut_ws_type type;
    void *privdata;
    /* what the url gave */
    char *host;
    char *path;
    int port;
    char *protocol;
    char **headers;
    int state;
    /* ut_ws_stop: stay closed */
    bool stopped;
    /* the connection is dropped on purpose: connect again after reconnect */
    bool restart;
    /* on_open was called for this connection */
    bool opened;
    char accept[32];
    char *chosen;
    /* permessage-deflate agreed on; the server compresses each message on
     * its own */
    bool deflate;
    bool server_no_takeover;
    z_stream inflater;
    bool inflater_ready;
    z_stream deflater;
    bool deflater_ready;
    /* what decode_pkg found wrong, for on_recv_pkg to act on */
    char error[96];
    /* the frame decode_pkg found */
    uint32_t header_size;
    uint32_t payload_size;
    /* the message being put together */
    uint8_t *msg;
    size_t msg_size;
    size_t msg_cap;
    uint8_t msg_opcode;
    bool msg_deflated;
    bool in_message;
    uint8_t *inflated;
    size_t inflated_cap;
    /* where frames are put together to be sent */
    uint8_t *out;
    size_t out_cap;
    uint8_t *deflated;
    size_t deflated_cap;
    uint8_t random[256];
    size_t random_left;
    nw_timer ping_timer;
    /* the handshake, a close to be answered, or when to connect again */
    nw_timer timer;
    double last_heard;
    int close_code;
    char close_reason[128];
};

/*
 * the handshake needs base64(sha1(key + guid)), as nw_ws.c does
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
static bool random_bytes(ut_ws *ws, uint8_t *out, size_t size)
{
    if (ws->random_left < size) {
        if (getrandom(ws->random, sizeof(ws->random), 0) != (ssize_t)sizeof(ws->random))
            return false;
        ws->random_left = sizeof(ws->random);
    }
    memcpy(out, ws->random + sizeof(ws->random) - ws->random_left, size);
    ws->random_left -= size;
    return true;
}

static void report(ut_ws *ws, const char *fmt, const char *detail)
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
static int send_frame(ut_ws *ws, uint8_t first, const void *data, size_t size)
{
    if (!reserve(&ws->out, &ws->out_cap, FRAME_HEADER_MAX + size))
        return -1;
    uint8_t *p = ws->out;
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
static ssize_t deflate_message(ut_ws *ws, const void *data, size_t size)
{
    z_stream *zs = &ws->deflater;
    if (ws->deflater_ready) {
        deflateReset(zs);
    } else {
        memset(zs, 0, sizeof(*zs));
        if (deflateInit2(zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK)
            return -1;
        ws->deflater_ready = true;
    }
    if (!reserve(&ws->deflated, &ws->deflated_cap, deflateBound(zs, size) + 16))
        return -1;
    zs->next_in = (Bytef *)data;
    zs->avail_in = (uInt)size;
    zs->next_out = ws->deflated;
    zs->avail_out = (uInt)ws->deflated_cap;
    if (deflate(zs, Z_SYNC_FLUSH) != Z_OK || zs->avail_in != 0 || zs->avail_out == 0)
        return -1;
    size_t n = ws->deflated_cap - zs->avail_out;
    /* the 00 00 ff ff of the sync flush is left out */
    if (n < 4 || memcmp(ws->deflated + n - 4, "\x00\x00\xff\xff", 4) != 0)
        return -1;
    return n - 4;
}

static int send_message(ut_ws *ws, uint8_t opcode, const void *data, size_t size)
{
    if (ws->state != OPEN || size > ws->cfg.max_message_size)
        return -1;
    if (ws->deflate && size >= DEFLATE_MIN_SIZE) {
        ssize_t n = deflate_message(ws, data, size);
        if (n >= 0 && (size_t)n < size)
            return send_frame(ws, FIN | RSV1 | opcode, ws->deflated, n);
    }
    return send_frame(ws, FIN | opcode, data, size);
}

static void send_close(ut_ws *ws, int code, const char *reason)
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
 * reconnect, unless ut_ws_stop */
static void drop(ut_ws *ws)
{
    ws->restart = true;
    nw_clt_stop(ws->clt);
}

static void fail(ut_ws *ws, const char *fmt, const char *detail)
{
    report(ws, fmt, detail);
    drop(ws);
}

static void on_timeout(nw_timer *timer, void *privdata)
{
    ut_ws *ws = privdata;
    if (ws->state == HANDSHAKE)
        fail(ws, "handshake: %s", "no answer in time");
    else if (ws->state == CLOSING)
        /* the close was not answered: closed all the same */
        nw_clt_stop(ws->clt);
}

static void on_restart(nw_timer *timer, void *privdata)
{
    ut_ws *ws = privdata;
    if (!ws->stopped)
        nw_clt_start(ws->clt);
}

static void on_ping(nw_timer *timer, void *privdata)
{
    ut_ws *ws = privdata;
    if (ws->state != OPEN)
        return;
    if (nw_loop_monotonic() - ws->last_heard > ws->cfg.ping_interval + ws->cfg.timeout) {
        fail(ws, "%s", "the server said nothing in time");
        return;
    }
    send_frame(ws, FIN | OP_PING, NULL, 0);
}

static void timer_start(ut_ws *ws, double seconds, nw_timer_callback callback)
{
    nw_timer_stop(&ws->timer);
    nw_timer_set(&ws->timer, seconds, false, callback, ws);
    nw_timer_start(&ws->timer);
}

static void on_connect(nw_ses *ses, bool result)
{
    ut_ws *ws = ses->privdata;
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
    base64_encode(digest, sizeof(digest), ws->accept);

    char head[8192];
    size_t n = 0;
    char host[300];
    if (ws->port == 80)
        snprintf(host, sizeof(host), "%s", ws->host);
    else
        snprintf(host, sizeof(host), "%s:%d", ws->host, ws->port);
    n += snprintf(head + n, sizeof(head) - n,
            "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n", ws->path, host, key);
    if (ws->protocol && n < sizeof(head))
        n += snprintf(head + n, sizeof(head) - n, "Sec-WebSocket-Protocol: %s\r\n", ws->protocol);
    if (ws->cfg.deflate && n < sizeof(head))
        n += snprintf(head + n, sizeof(head) - n,
                "Sec-WebSocket-Extensions: permessage-deflate; client_no_context_takeover; server_no_context_takeover\r\n");
    for (char **h = ws->headers; h && *h && n < sizeof(head); ++h)
        n += snprintf(head + n, sizeof(head) - n, "%s\r\n", *h);
    if (n + 2 >= sizeof(head)) {
        fail(ws, "handshake: %s", "the request is too long");
        return;
    }
    n += snprintf(head + n, sizeof(head) - n, "\r\n");
    ws->state = HANDSHAKE;
    timer_start(ws, ws->cfg.timeout, on_timeout);
    if (nw_ses_send(ses, head, n) < 0)
        fail(ws, "handshake: %s", "can't send");
}

/* the end of a connection, from nw_clt: lost, failed, or stopped */
static void on_close(nw_ses *ses)
{
    ut_ws *ws = ses->privdata;
    nw_timer_stop(&ws->ping_timer);
    nw_timer_stop(&ws->timer);
    bool was_open = ws->opened;
    int code = ws->close_code ? ws->close_code : CLOSE_ABNORMAL;
    char reason[sizeof(ws->close_reason)];
    snprintf(reason, sizeof(reason), "%s", ws->close_reason);
    ws->opened = false;
    ws->state = CLOSED;
    ws->in_message = false;
    ws->msg_size = 0;
    ws->error[0] = 0;
    ws->close_code = 0;
    ws->close_reason[0] = 0;
    ws->deflate = false;
    free(ws->chosen);
    ws->chosen = NULL;
    if (ws->inflater_ready) {
        inflateEnd(&ws->inflater);
        ws->inflater_ready = false;
    }
    if (was_open && ws->type.on_close)
        ws->type.on_close(ws, code, reason);
    /* lost: nw_clt connects again by itself. dropped here: this does */
    if (ws->restart) {
        ws->restart = false;
        if (!ws->stopped)
            timer_start(ws, ws->cfg.reconnect, on_restart);
    }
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
static bool deflate_answer_ok(ut_ws *ws, const char *value)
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
            ws->server_no_takeover = true;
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
static void on_handshake(ut_ws *ws, char *head)
{
    char *save = NULL;
    char *line = strtok_r(head, "\r\n", &save);
    if (line == NULL || strncmp(line, "HTTP/1.1 101", 12) != 0) {
        fail(ws, "handshake refused: %s", line ? line : "");
        return;
    }
    bool upgrade = false, connection = false, accept = false, deflate = false;
    const char *protocol = NULL;
    ws->server_no_takeover = false;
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
            accept = strcmp(value, ws->accept) == 0;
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
    if (protocol && (ws->protocol == NULL || strcmp(protocol, ws->protocol) != 0)) {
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
    ws->deflate = deflate;
    ws->state = OPEN;
    ws->opened = true;
    ws->last_heard = nw_loop_monotonic();
    nw_timer_stop(&ws->timer);
    nw_timer_set(&ws->ping_timer, ws->cfg.ping_interval, true, on_ping, ws);
    nw_timer_start(&ws->ping_timer);
    if (ws->type.on_open)
        ws->type.on_open(ws, ws->chosen);
}

static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    ut_ws *ws = ses->privdata;
    uint8_t *p = data;
    if (ws->error[0])
        return max;

    if (ws->state == HANDSHAKE) {
        size_t limit = max < HANDSHAKE_MAX_SIZE ? max : HANDSHAKE_MAX_SIZE;
        for (size_t i = 0; i + 4 <= limit; ++i) {
            if (p[i] == '\r' && memcmp(p + i, "\r\n\r\n", 4) == 0)
                return i + 4;
        }
        if (max >= HANDSHAKE_MAX_SIZE) {
            /* decode_pkg must not close: on_recv_pkg does */
            snprintf(ws->error, sizeof(ws->error), "the answer to the handshake is too big");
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
    if ((p[1] & 0x80) || (p[0] & 0x30) || ((p[0] & RSV1) && (!ws->deflate || control || opcode == OP_CONTINUATION)) ||
            (opcode > OP_BINARY && opcode < OP_CLOSE) || opcode > OP_PONG || (control && (!fin || size > 125))) {
        snprintf(ws->error, sizeof(ws->error), "protocol error in a frame");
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
        snprintf(ws->error, sizeof(ws->error), "a message over %u bytes", ws->cfg.max_message_size);
        return max;
    }
    ws->header_size = header;
    ws->payload_size = (uint32_t)size;
    size_t total = header + (size_t)size;
    return max >= total ? (int)total : 0;
}

/* a compressed message, its 00 00 ff ff put back, inflated. -1 if broken,
 * -2 if too big */
static ssize_t inflate_message(ut_ws *ws)
{
    z_stream *zs = &ws->inflater;
    if (!ws->inflater_ready) {
        memset(zs, 0, sizeof(*zs));
        if (inflateInit2(zs, -15) != Z_OK)
            return -1;
        ws->inflater_ready = true;
    } else if (ws->server_no_takeover) {
        inflateReset(zs);
    }
    if (!reserve(&ws->msg, &ws->msg_cap, ws->msg_size + 4))
        return -1;
    memcpy(ws->msg + ws->msg_size, "\x00\x00\xff\xff", 4);
    zs->next_in = ws->msg;
    zs->avail_in = (uInt)(ws->msg_size + 4);
    size_t have = 0;
    for (;;) {
        if (!reserve(&ws->inflated, &ws->inflated_cap, have + 4096 + 1))
            return -1;
        zs->next_out = ws->inflated + have;
        zs->avail_out = (uInt)(ws->inflated_cap - have - 1);
        int ret = inflate(zs, Z_SYNC_FLUSH);
        have = zs->next_out - ws->inflated;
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
    ws->inflated[have] = 0;
    return have;
}

static void deliver(ut_ws *ws)
{
    bool binary = ws->msg_opcode == OP_BINARY;
    ws->in_message = false;
    if (ws->msg_deflated) {
        ssize_t n = inflate_message(ws);
        ws->msg_size = 0;
        if (n < 0) {
            fail(ws, "%s", n == -2 ? "a message too big when inflated" : "a compressed message that is broken");
            return;
        }
        ws->type.on_message(ws, binary, ws->inflated, n);
        return;
    }
    if (!reserve(&ws->msg, &ws->msg_cap, ws->msg_size + 1)) {
        fail(ws, "%s", "out of memory");
        return;
    }
    ws->msg[ws->msg_size] = 0;
    size_t size = ws->msg_size;
    ws->msg_size = 0;
    ws->type.on_message(ws, binary, ws->msg, size);
}

static void on_frame(ut_ws *ws, uint8_t *frame)
{
    uint8_t opcode = frame[0] & 0x0f;
    bool fin = (frame[0] & FIN) != 0;
    uint8_t *payload = frame + ws->header_size;
    uint32_t size = ws->payload_size;
    ws->last_heard = nw_loop_monotonic();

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
            size_t len = size - 2 < sizeof(ws->close_reason) - 1 ? size - 2 : sizeof(ws->close_reason) - 1;
            memcpy(ws->close_reason, payload + 2, len);
            ws->close_reason[len] = 0;
        }
        ws->close_code = code;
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
        if (ws->in_message) {
            fail(ws, "%s", "a message began inside another");
            return;
        }
        ws->in_message = true;
        ws->msg_opcode = opcode;
        ws->msg_deflated = (frame[0] & RSV1) != 0;
        ws->msg_size = 0;
        break;
    default:
        if (!ws->in_message) {
            fail(ws, "%s", "a continuation of no message");
            return;
        }
        break;
    }
    if (ws->msg_size + size > ws->cfg.max_message_size) {
        fail(ws, "a message over %s bytes", "max_message_size");
        return;
    }
    if (!reserve(&ws->msg, &ws->msg_cap, ws->msg_size + size + 4)) {
        fail(ws, "%s", "out of memory");
        return;
    }
    memcpy(ws->msg + ws->msg_size, payload, size);
    ws->msg_size += size;
    if (fin)
        deliver(ws);
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    ut_ws *ws = ses->privdata;
    if (ws->error[0]) {
        char error[sizeof(ws->error)];
        snprintf(error, sizeof(error), "%s", ws->error);
        ws->error[0] = 0;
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

/* ws://host[:port][/path][?query] */
static bool parse_url(ut_ws *ws, const char *url)
{
    if (strncasecmp(url, "ws://", 5) != 0)
        return false;
    const char *p = url + 5;
    size_t host_len = strcspn(p, ":/?");
    if (host_len == 0 || host_len > 255 || p[0] == '[')
        return false;
    ws->host = strndup(p, host_len);
    p += host_len;
    ws->port = 80;
    if (*p == ':') {
        char *end;
        long port = strtol(p + 1, &end, 10);
        if (end == p + 1 || port < 1 || port > 65535 || (*end && *end != '/' && *end != '?'))
            return false;
        ws->port = (int)port;
        p = end;
    }
    if (*p == '?') {
        ws->path = malloc(strlen(p) + 2);
        if (ws->path)
            sprintf(ws->path, "/%s", p);
    } else {
        ws->path = strdup(*p ? p : "/");
    }
    if (ws->host == NULL || ws->path == NULL)
        return false;
    /* no line break may get into the request */
    return strpbrk(ws->path, "\r\n ") == NULL && strpbrk(ws->host, "\r\n @") == NULL;
}

static void ws_free(ut_ws *ws)
{
    if (ws->clt)
        nw_clt_release(ws->clt);
    nw_timer_stop(&ws->ping_timer);
    nw_timer_stop(&ws->timer);
    if (ws->inflater_ready)
        inflateEnd(&ws->inflater);
    if (ws->deflater_ready)
        deflateEnd(&ws->deflater);
    for (char **h = ws->headers; h && *h; ++h)
        free(*h);
    free(ws->headers);
    free(ws->host);
    free(ws->path);
    free(ws->protocol);
    free(ws->chosen);
    free(ws->msg);
    free(ws->inflated);
    free(ws->out);
    free(ws->deflated);
    free(ws);
}

ut_ws *ut_ws_create(ut_ws_cfg *cfg, ut_ws_type *type, void *privdata)
{
    if (cfg->url == NULL || type->on_message == NULL)
        return NULL;
    nw_loop_init();
    ut_ws *ws = calloc(1, sizeof(ut_ws));
    if (ws == NULL)
        return NULL;
    ws->cfg = *cfg;
    ws->cfg.url = NULL;
    ws->cfg.headers = NULL;
    ws->cfg.protocol = NULL;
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
        ws->protocol = strdup(cfg->protocol);
        ok = ws->protocol && strpbrk(ws->protocol, "\r\n") == NULL;
    }
    size_t count = 0;
    for (const char *const *h = cfg->headers; h && *h; ++h)
        count++;
    if (ok) {
        ws->headers = calloc(count + 1, sizeof(char *));
        ok = ws->headers != NULL;
    }
    for (size_t i = 0; ok && i < count; ++i) {
        ws->headers[i] = strdup(cfg->headers[i]);
        ok = ws->headers[i] && strpbrk(ws->headers[i], "\r\n") == NULL;
    }
    nw_addr addr;
    int sock_type;
    char where[300];
    snprintf(where, sizeof(where), "tcp@%s:%d", ws->host ? ws->host : "", ws->port);
    if (ok)
        ok = nw_sock_addr_parse(where, &addr, &sock_type) == 0;
    if (ok) {
        nw_clt_cfg clt_cfg;
        memset(&clt_cfg, 0, sizeof(clt_cfg));
        clt_cfg.addr_count = 1;
        clt_cfg.addrs = &addr;
        clt_cfg.sock_type = SOCK_STREAM;
        clt_cfg.max_pkg_size = ws->cfg.max_message_size + FRAME_HEADER_MAX > HANDSHAKE_MAX_SIZE ?
            ws->cfg.max_message_size + FRAME_HEADER_MAX : HANDSHAKE_MAX_SIZE;
        clt_cfg.reconnect_timeout = ws->cfg.reconnect;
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
    nw_timer_set(&ws->ping_timer, ws->cfg.ping_interval, true, on_ping, ws);
    nw_timer_set(&ws->timer, ws->cfg.timeout, false, on_timeout, ws);
    return ws;
}

int ut_ws_start(ut_ws *ws)
{
    ws->stopped = false;
    ws->restart = false;
    nw_timer_stop(&ws->timer);
    return nw_clt_start(ws->clt);
}

void ut_ws_stop(ut_ws *ws)
{
    ws->stopped = true;
    if (ws->state == OPEN) {
        ws->state = CLOSING;
        send_close(ws, 1000, NULL);
        timer_start(ws, ws->cfg.timeout, on_timeout);
        return;
    }
    if (ws->state == CLOSING)
        return;
    nw_timer_stop(&ws->timer);
    nw_clt_stop(ws->clt);
}

bool ut_ws_is_open(ut_ws *ws)
{
    return ws->state == OPEN;
}

int ut_ws_send_text(ut_ws *ws, const char *text)
{
    return send_message(ws, OP_TEXT, text, strlen(text));
}

int ut_ws_send_binary(ut_ws *ws, const void *data, size_t size)
{
    return send_message(ws, OP_BINARY, data, size);
}

void *ut_ws_privdata(ut_ws *ws)
{
    return ws->privdata;
}

void ut_ws_release(ut_ws *ws)
{
    ws_free(ws);
}
