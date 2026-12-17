/*
 * WebSocket server (RFC 6455) on top of nw_svr.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <strings.h>
# include <pthread.h>
# include <sys/types.h>
# include <zlib.h>

# include "nw_ws.h"

# define NW_WS_DEFAULT_MAX_MESSAGE  (64 * 1024)
# define NW_WS_MAX_MESSAGE_LIMIT    (1024 * 1024 * 1024)
# define NW_WS_DEFAULT_KEEP_ALIVE   60.0
/* a client gets this long to send its upgrade request */
# define NW_WS_HANDSHAKE_TIMEOUT    10.0
/* an upgrade request is not bigger than this */
# define NW_WS_HANDSHAKE_MAX_SIZE   8192
/* a frame header: 2 bytes, up to 8 bytes of length, 4 bytes of mask */
# define NW_WS_MAX_HEADER_SIZE      14
/* a frame up to this size is put together and sent in one write, bigger
 * payloads are written separately and never copied */
# define NW_WS_SMALL_FRAME_SIZE     4096
/* the most payload a control frame (close, ping, pong) may have */
# define NW_WS_MAX_CONTROL_SIZE     125

# define NW_WS_OP_CONTINUATION      0x0
# define NW_WS_OP_TEXT              0x1
# define NW_WS_OP_BINARY            0x2
# define NW_WS_OP_CLOSE             0x8
# define NW_WS_OP_PING              0x9
# define NW_WS_OP_PONG              0xa
/* the first byte of a frame of a compressed message (permessage-deflate) */
# define NW_WS_RSV1                 0x40
/* what on_hub_send gets in place of a frame when it is a message in two
 * forms, see make_forms. no frame starts with it: a frame we build always
 * has FIN set */
# define NW_WS_FORMS                0x00
/* the window of a compressed message, in bits, unless the client asks for
 * a smaller one */
# define NW_WS_DEFLATE_BITS         15

/*
 * the handshake needs base64(sha1(key + guid)). both are small and fixed,
 * so they live here, and no crypto library is needed for them.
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

    /* the rest, a 0x80 byte, zeros, and the length in bits in the last 8 bytes */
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

/* out needs (size + 2) / 3 * 4 + 1 bytes */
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

/* Sec-WebSocket-Accept for a Sec-WebSocket-Key. accept needs 29 bytes */
static void accept_key(const char *key, char *accept)
{
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    char input[128];
    uint8_t digest[20];
    int len = snprintf(input, sizeof(input), "%s%s", key, guid);
    sha1(input, len, digest);
    base64_encode(digest, sizeof(digest), accept);
}

/*
 * what the server keeps per connection, it is the privdata of the session
 */

/* the codes a close frame may carry (RFC 6455 7.4): 1005, 1006 and 1015
 * are for reporting only and never sent, 3000..4999 are for libraries
 * and applications */
static bool close_code_valid(uint16_t code)
{
    return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) || (code >= 3000 && code <= 4999);
}

typedef struct nw_ws_conn {
    /* the handshake is done, frames from here on */
    bool upgraded;
    /* the 101 went out and on_open was called (or would have been): only
     * such a connection gets on_close, so that the two come in pairs */
    bool opened;
    /* handshake: bytes already searched for the end of the request */
    uint32_t scanned;
    /* permessage-deflate was agreed on, and the window our compressed
     * messages may use */
    bool deflate;
    uint8_t deflate_bits;
    /* the frame decode_pkg just measured, for on_recv_pkg */
    uint8_t opcode;
    bool fin;
    bool rsv1;
    uint32_t header_size;
    uint32_t payload_size;
    /* why the connection has to be failed, found by decode_pkg: a http
     * status before the upgrade, a close code after it. 0 if all is well */
    int error;
    /* a message that comes in several frames is collected here */
    bool in_message;
    uint8_t message_opcode;
    bool message_deflated;
    char *message;
    size_t message_size;
    size_t message_total;
    void *privdata;
} nw_ws_conn;

nw_ws_svr *nw_ws_svr_of(nw_ses *ses)
{
    return ((nw_svr *)ses->svr)->privdata;
}

void *nw_ws_privdata(nw_ses *ses)
{
    nw_ws_conn *conn = ses->privdata;
    return conn->privdata;
}

static void report(nw_ws_svr *svr, nw_ses *ses, const char *msg)
{
    if (svr->type.on_error_msg)
        svr->type.on_error_msg(ses, msg);
}

/*
 * permessage-deflate (RFC 7692). the handshake has both sides agree that no
 * message builds on the ones before it (no context takeover), so a
 * connection keeps no compression state: a thread has one compressor for
 * each window size and level in use and one decompressor, reset for every
 * message, and the buffers they write to. they are made when first needed
 * and freed when the thread ends; the buffers only grow.
 */
struct zlib_ctx {
    z_stream deflaters[NW_WS_DEFLATE_BITS + 1][10];
    bool deflater_ready[NW_WS_DEFLATE_BITS + 1][10];
    z_stream inflater;
    bool inflater_ready;
    uint8_t *deflate_buf;
    size_t deflate_buf_size;
    uint8_t *inflate_buf;
    size_t inflate_buf_size;
};

static __thread struct zlib_ctx *thread_zlib;
static pthread_key_t zlib_key;
static bool zlib_key_ok;
static pthread_once_t zlib_once = PTHREAD_ONCE_INIT;

static void zlib_ctx_free(void *data)
{
    struct zlib_ctx *ctx = data;
    for (int bits = 0; bits <= NW_WS_DEFLATE_BITS; ++bits) {
        for (int level = 0; level < 10; ++level) {
            if (ctx->deflater_ready[bits][level])
                deflateEnd(&ctx->deflaters[bits][level]);
        }
    }
    if (ctx->inflater_ready)
        inflateEnd(&ctx->inflater);
    free(ctx->deflate_buf);
    free(ctx->inflate_buf);
    free(ctx);
}

static void create_zlib_key(void)
{
    zlib_key_ok = pthread_key_create(&zlib_key, zlib_ctx_free) == 0;
}

static struct zlib_ctx *get_zlib_ctx(void)
{
    if (thread_zlib)
        return thread_zlib;
    pthread_once(&zlib_once, create_zlib_key);
    if (!zlib_key_ok)
        return NULL;
    struct zlib_ctx *ctx = calloc(1, sizeof(struct zlib_ctx));
    if (ctx == NULL)
        return NULL;
    /* the key is what frees it when the thread ends */
    if (pthread_setspecific(zlib_key, ctx) != 0) {
        free(ctx);
        return NULL;
    }
    thread_zlib = ctx;
    return ctx;
}

static bool reserve(uint8_t **buf, size_t *buf_size, size_t size)
{
    if (*buf_size >= size)
        return true;
    size_t new_size = *buf_size ? *buf_size : 4096;
    while (new_size < size)
        new_size *= 2;
    uint8_t *new_buf = realloc(*buf, new_size);
    if (new_buf == NULL)
        return false;
    *buf = new_buf;
    *buf_size = new_size;
    return true;
}

/* 1 .. 9, anything else is the default of zlib */
static int deflate_level(int level)
{
    return level >= 1 && level <= 9 ? level : 6;
}

/*
 * compress one message with a window of 2^bits bytes. the result is in the
 * buffer of the thread: *out is valid until the next message is compressed
 * on this thread. return its size, -1 if that fails
 */
static ssize_t deflate_message(const void *data, size_t size, int level, int bits, uint8_t **out)
{
    struct zlib_ctx *ctx = get_zlib_ctx();
    if (ctx == NULL)
        return -1;
    level = deflate_level(level);
    z_stream *zs = &ctx->deflaters[bits][level];
    if (ctx->deflater_ready[bits][level]) {
        deflateReset(zs);
    } else {
        memset(zs, 0, sizeof(z_stream));
        if (deflateInit2(zs, level, Z_DEFLATED, -bits, 8, Z_DEFAULT_STRATEGY) != Z_OK)
            return -1;
        ctx->deflater_ready[bits][level] = true;
    }
    /* deflateBound is for Z_FINISH: a sync flush adds an empty block */
    if (!reserve(&ctx->deflate_buf, &ctx->deflate_buf_size, deflateBound(zs, size) + 16))
        return -1;
    zs->next_in = (Bytef *)data;
    zs->avail_in = (uInt)size;
    zs->next_out = ctx->deflate_buf;
    zs->avail_out = (uInt)ctx->deflate_buf_size;
    if (deflate(zs, Z_SYNC_FLUSH) != Z_OK || zs->avail_in != 0 || zs->avail_out == 0)
        return -1;
    size_t n = ctx->deflate_buf_size - zs->avail_out;
    /* a sync flush ends with 00 00 ff ff, which the extension leaves out */
    if (n < 4 || memcmp(ctx->deflate_buf + n - 4, "\x00\x00\xff\xff", 4) != 0)
        return -1;
    *out = ctx->deflate_buf;
    return n - 4;
}

/*
 * decompress one message. the result is in the buffer of the thread, '\0'
 * terminated: *out is valid until the next message is decompressed on
 * this thread. return its size; -1 if data is not valid (a message cut
 * short included), -2 if the result is bigger than limit, -3 if memory
 * ran out
 */
static ssize_t inflate_message(uint8_t *data, size_t size, size_t limit, uint8_t **out)
{
    struct zlib_ctx *ctx = get_zlib_ctx();
    if (ctx == NULL)
        return -3;
    z_stream *zs = &ctx->inflater;
    if (ctx->inflater_ready) {
        inflateReset(zs);
    } else {
        memset(zs, 0, sizeof(z_stream));
        if (inflateInit2(zs, -NW_WS_DEFLATE_BITS) != Z_OK)
            return -3;
        ctx->inflater_ready = true;
    }
    zs->next_in = data;
    zs->avail_in = (uInt)size;

    size_t have = 0;
    int ret;
    do {
        /* room for more output and for the '\0'. the buffer is let grow
         * past the limit a little, which is how a result that is too big
         * is told */
        if (ctx->inflate_buf_size < have + 2) {
            size_t want = have * 2 > 4096 ? have * 2 : 4096;
            if (want < have + 2)
                want = have + 2;
            if (want > limit + 2)
                want = limit + 2;
            if (want < have + 2 || !reserve(&ctx->inflate_buf, &ctx->inflate_buf_size, want))
                return want < have + 2 ? -2 : -3;
        }
        zs->next_out = ctx->inflate_buf + have;
        zs->avail_out = (uInt)(ctx->inflate_buf_size - have - 1);
        ret = inflate(zs, Z_SYNC_FLUSH);
        have = zs->next_out - ctx->inflate_buf;
        if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR)
            return -1;
        if (have > limit)
            return -2;
    } while (ret != Z_STREAM_END && zs->avail_out == 0);

    /* the data has to end where the sync flush did, right before the
     * 00 00 ff ff the extension leaves out: inflate then waits for the
     * length of that empty stored block (what inflateSyncPoint tells). a
     * message cut short, or with bytes of more blocks, ends elsewhere */
    if (size > 0 && ret != Z_STREAM_END && (zs->avail_in != 0 || inflateSyncPoint(zs) != 1))
        return -1;

    ctx->inflate_buf[have] = '\0';
    *out = ctx->inflate_buf;
    return have;
}

/*
 * writing
 */

/* fill in the header of an unmasked, final frame. opcode may carry
 * NW_WS_RSV1. return its size */
static size_t frame_header(uint8_t *header, uint8_t opcode, size_t size)
{
    header[0] = 0x80 | opcode;
    if (size < 126) {
        header[1] = (uint8_t)size;
        return 2;
    } else if (size <= 0xffff) {
        header[1] = 126;
        header[2] = (uint8_t)(size >> 8);
        header[3] = (uint8_t)size;
        return 4;
    }
    header[1] = 127;
    for (int i = 0; i < 8; ++i)
        header[2 + i] = (uint8_t)((uint64_t)size >> ((7 - i) * 8));
    return 10;
}

/* send one frame. return 0, or -1 if sending failed, in which case the
 * session is closed and must not be touched */
static int send_frame(nw_ses *ses, uint8_t opcode, const void *data, size_t size)
{
    uint8_t buf[NW_WS_MAX_HEADER_SIZE + NW_WS_SMALL_FRAME_SIZE];
    size_t header_size = frame_header(buf, opcode, size);
    if (size <= NW_WS_SMALL_FRAME_SIZE) {
        if (size > 0)
            memcpy(buf + header_size, data, size);
        return nw_ses_send(ses, buf, header_size + size);
    }

    nw_svr *raw_svr = ses->svr;
    uint64_t id = ses->id;
    if (nw_ses_send(ses, buf, header_size) < 0)
        return -1;
    /* go by the id: after a failed send the memory of ses may be reused */
    if (nw_svr_get(raw_svr, id) != ses)
        return -1;
    return nw_ses_send(ses, data, size);
}

static bool can_send(nw_ses *ses)
{
    if (ses->ses_type != NW_SES_TYPE_COMMON || ses->id == 0)
        return false;
    nw_ws_conn *conn = ses->privdata;
    return conn->upgraded && !ses->closing;
}

/* is this message to be compressed for this connection */
static bool should_deflate(nw_ses *ses, size_t size)
{
    nw_ws_conn *conn = ses->privdata;
    nw_ws_svr *svr = nw_ws_svr_of(ses);
    return conn->deflate && svr->deflate_min_size > 0 && size >= svr->deflate_min_size;
}

/* send a message to a connection of this thread, compressed if the
 * connection agreed to it and it is big enough. return as send_frame */
static int send_message(nw_ses *ses, uint8_t opcode, const void *data, size_t size)
{
    if (should_deflate(ses, size)) {
        nw_ws_conn *conn = ses->privdata;
        uint8_t *deflated;
        ssize_t deflated_size = deflate_message(data, size, nw_ws_svr_of(ses)->deflate_level, conn->deflate_bits, &deflated);
        /* what does not get smaller goes as it is */
        if (deflated_size >= 0 && (size_t)deflated_size < size)
            return send_frame(ses, opcode | NW_WS_RSV1, deflated, deflated_size);
    }
    return send_frame(ses, opcode, data, size);
}

int nw_ws_send_text(nw_ses *ses, const char *message)
{
    if (!can_send(ses))
        return -1;
    return send_message(ses, NW_WS_OP_TEXT, message, strlen(message));
}

int nw_ws_send_binary(nw_ses *ses, const void *data, size_t size)
{
    if (!can_send(ses))
        return -1;
    return send_message(ses, NW_WS_OP_BINARY, data, size);
}

bool nw_ws_deflated(nw_ses *ses)
{
    if (ses->ses_type != NW_SES_TYPE_COMMON || ses->id == 0)
        return false;
    nw_ws_conn *conn = ses->privdata;
    return conn->deflate;
}

void *nw_ws_deflate(const void *data, size_t size, int level, size_t *deflated_size)
{
    uint8_t *deflated;
    ssize_t n = deflate_message(data, size, level, NW_WS_DEFLATE_BITS, &deflated);
    if (n < 0)
        return NULL;
    void *copy = malloc(n > 0 ? n : 1);
    if (copy == NULL)
        return NULL;
    memcpy(copy, deflated, n);
    *deflated_size = n;
    return copy;
}

/* a message of the application in its two forms: the compressed one for a
 * connection that agreed to compression with the full window, the plain
 * one for the others. either may be missing (NULL) */
static int send_forms_here(nw_ses *ses, uint8_t opcode, const void *plain, size_t plain_size,
        const void *deflated, size_t deflated_size)
{
    nw_ws_conn *conn = ses->privdata;
    if (deflated && conn->deflate && conn->deflate_bits == NW_WS_DEFLATE_BITS)
        return send_frame(ses, opcode | NW_WS_RSV1, deflated, deflated_size);
    if (plain)
        return send_frame(ses, opcode, plain, plain_size);
    return -1;
}

int nw_ws_send_deflated(nw_ses *ses, bool binary, const void *plain, size_t plain_size,
        const void *deflated, size_t deflated_size)
{
    if (!can_send(ses))
        return -1;
    return send_forms_here(ses, binary ? NW_WS_OP_BINARY : NW_WS_OP_TEXT, plain, plain_size, deflated, deflated_size);
}

/*
 * with threads (svr->hub is set) a connection belongs to one worker, which
 * is told by its id. svr may be the server of any thread, or the front
 * one. return the server of the calling thread if that is the worker of
 * id, NULL if the request has to travel.
 */
static nw_ws_svr *server_here(nw_ws_svr *svr, uint64_t id)
{
    if (svr->hub == NULL)
        return svr;
    if (nw_hub_index(svr->hub) != (int)nw_hub_index_of(id))
        return NULL;
    return nw_hub_svr(svr->hub)->privdata;
}

/* put a frame together, in `small` if it fits there, else in a block that
 * the caller frees. NULL if there is no memory */
static uint8_t *make_frame(uint8_t *small, uint8_t opcode, const void *data, size_t size, size_t *frame_size)
{
    uint8_t *frame = small;
    if (size > NW_WS_SMALL_FRAME_SIZE) {
        frame = malloc(NW_WS_MAX_HEADER_SIZE + size);
        if (frame == NULL)
            return NULL;
    }
    size_t header_size = frame_header(frame, opcode, size);
    if (size > 0)
        memcpy(frame + header_size, data, size);
    *frame_size = header_size + size;
    return frame;
}

/*
 * a message in two forms, for the connections of other threads, which pick
 * one in on_hub_send: NW_WS_FORMS, the size of the plain frame (4 bytes,
 * 0 if there is none), the plain frame, the compressed frame (or nothing).
 * NULL if there is no memory, else a block the caller frees
 */
static uint8_t *make_forms(uint8_t opcode, const void *plain, size_t plain_size,
        const void *deflated, size_t deflated_size, size_t *forms_size)
{
    size_t total = 5;
    if (plain)
        total += NW_WS_MAX_HEADER_SIZE + plain_size;
    if (deflated)
        total += NW_WS_MAX_HEADER_SIZE + deflated_size;
    uint8_t *forms = malloc(total);
    if (forms == NULL)
        return NULL;
    uint8_t *pos = forms + 5;
    uint32_t plain_frame_size = 0;
    if (plain) {
        size_t header_size = frame_header(pos, opcode, plain_size);
        if (plain_size > 0)
            memcpy(pos + header_size, plain, plain_size);
        plain_frame_size = (uint32_t)(header_size + plain_size);
        pos += plain_frame_size;
    }
    if (deflated) {
        size_t header_size = frame_header(pos, opcode | NW_WS_RSV1, deflated_size);
        if (deflated_size > 0)
            memcpy(pos + header_size, deflated, deflated_size);
        pos += header_size + deflated_size;
    }
    forms[0] = NW_WS_FORMS;
    memcpy(forms + 1, &plain_frame_size, 4);
    *forms_size = pos - forms;
    return forms;
}

/* send the form of a message in two forms that this connection takes */
static int send_forms(nw_ses *ses, const uint8_t *forms, size_t forms_size)
{
    nw_ws_conn *conn = ses->privdata;
    uint32_t plain_frame_size;
    memcpy(&plain_frame_size, forms + 1, 4);
    const uint8_t *plain = forms + 5;
    const uint8_t *deflated = plain + plain_frame_size;
    size_t deflated_frame_size = forms_size - 5 - plain_frame_size;
    if (deflated_frame_size > 0 && conn->deflate && conn->deflate_bits == NW_WS_DEFLATE_BITS)
        return nw_ses_send(ses, deflated, deflated_frame_size);
    if (plain_frame_size > 0)
        return nw_ses_send(ses, plain, plain_frame_size);
    return -1;
}

/* where the payload of a frame we built starts */
static const uint8_t *frame_payload(const uint8_t *frame, size_t frame_size, size_t *payload_size)
{
    size_t header_size = 2;
    if ((frame[1] & 0x7f) == 126)
        header_size = 4;
    else if ((frame[1] & 0x7f) == 127)
        header_size = 10;
    *payload_size = frame_size - header_size;
    return frame + header_size;
}

/* the payload of a close frame: the code, then the reason as far as it
 * fits. return its size */
static size_t close_payload(uint8_t *payload, uint16_t code, const char *reason)
{
    size_t reason_size = reason ? strlen(reason) : 0;
    if (reason_size > NW_WS_MAX_CONTROL_SIZE - 2)
        reason_size = NW_WS_MAX_CONTROL_SIZE - 2;
    payload[0] = (uint8_t)(code >> 8);
    payload[1] = (uint8_t)code;
    if (reason_size > 0)
        memcpy(payload + 2, reason, reason_size);
    return 2 + reason_size;
}

/*
 * what goes to a connection of another thread, or to all of them, goes
 * through the hub (nw_hub_send, nw_hub_broadcast) as a frame that is ready
 * to be sent. the hub calls this with it on the worker of the connection,
 * the one thread that may look at the state of the connection, in place
 * of sending it.
 */
static void on_hub_send(nw_ses *ses, const void *data, size_t size)
{
    const uint8_t *frame = data;
    if (frame[0] == NW_WS_FORMS) {
        if (can_send(ses))
            send_forms(ses, frame, size);
        return;
    }
    if ((frame[0] & 0x0f) != NW_WS_OP_CLOSE) {
        if (!can_send(ses))
            return;
        /* a message sent to this connection from another thread comes
         * plain: it is compressed here, where it is known whether the
         * connection takes it */
        size_t payload_size;
        const uint8_t *payload = frame_payload(frame, size, &payload_size);
        uint8_t opcode = frame[0] & 0x0f;
        if ((frame[0] & NW_WS_RSV1) == 0 && opcode <= NW_WS_OP_BINARY && should_deflate(ses, payload_size)) {
            send_message(ses, opcode, payload, payload_size);
            return;
        }
        nw_ses_send(ses, frame, size);
        return;
    }
    /* a close is more than its frame: taken apart again, 2 bytes of
     * header, the code and the reason, it goes the way of every close */
    char reason[NW_WS_MAX_CONTROL_SIZE];
    size_t reason_size = size - 4;
    memcpy(reason, frame + 4, reason_size);
    reason[reason_size] = '\0';
    nw_ws_close(ses, (uint16_t)(frame[2] << 8 | frame[3]), reason_size > 0 ? reason : NULL);
}

/* send a frame to a connection of another thread */
static int post_frame(nw_ws_svr *svr, uint64_t id, uint8_t opcode, const void *data, size_t size)
{
    uint8_t small[NW_WS_MAX_HEADER_SIZE + NW_WS_SMALL_FRAME_SIZE];
    size_t frame_size;
    uint8_t *frame = make_frame(small, opcode, data, size, &frame_size);
    if (frame == NULL)
        return -1;
    int ret = nw_hub_send(svr->hub, id, frame, frame_size);
    if (frame != small)
        free(frame);
    return ret;
}

static int send_id(nw_ws_svr *svr, uint64_t id, uint8_t opcode, const void *data, size_t size)
{
    nw_ws_svr *here = server_here(svr, id);
    if (here == NULL)
        return post_frame(svr, id, opcode, data, size);
    nw_ses *ses = nw_svr_get(here->raw_svr, id);
    if (ses == NULL || !can_send(ses))
        return -1;
    return send_message(ses, opcode, data, size);
}

int nw_ws_send_deflated_id(nw_ws_svr *svr, uint64_t id, bool binary, const void *plain, size_t plain_size,
        const void *deflated, size_t deflated_size)
{
    uint8_t opcode = binary ? NW_WS_OP_BINARY : NW_WS_OP_TEXT;
    nw_ws_svr *here = server_here(svr, id);
    if (here == NULL) {
        size_t forms_size;
        uint8_t *forms = make_forms(opcode, plain, plain_size, deflated, deflated_size, &forms_size);
        if (forms == NULL)
            return -1;
        int ret = nw_hub_send(svr->hub, id, forms, forms_size);
        free(forms);
        return ret;
    }
    nw_ses *ses = nw_svr_get(here->raw_svr, id);
    if (ses == NULL || !can_send(ses))
        return -1;
    return send_forms_here(ses, opcode, plain, plain_size, deflated, deflated_size);
}

int nw_ws_send_text_id(nw_ws_svr *svr, uint64_t id, const char *message)
{
    return send_id(svr, id, NW_WS_OP_TEXT, message, strlen(message));
}

int nw_ws_send_binary_id(nw_ws_svr *svr, uint64_t id, const void *data, size_t size)
{
    return send_id(svr, id, NW_WS_OP_BINARY, data, size);
}

/* send a finished frame to every connection of one nw_svr that can take it */
static void broadcast_frame(nw_svr *raw_svr, const void *frame, size_t frame_size)
{
    nw_svr_iterator iter;
    nw_ses *ses;
    nw_svr_iter_init(&iter, raw_svr);
    /* a send that fails closes that connection, which the iterator allows,
     * and the others still get their copy */
    while ((ses = nw_svr_next(&iter)) != NULL) {
        if (can_send(ses))
            nw_ses_send(ses, frame, frame_size);
    }
}

/* a message in two forms to every connection, each getting the one it
 * takes. the forms are put together once, in memory of their own: a send
 * that fails closes its connection, and what on_close does may compress
 * other messages into the buffer of the thread */
static int broadcast_forms(nw_ws_svr *svr, uint8_t opcode, const void *plain, size_t plain_size,
        const void *deflated, size_t deflated_size)
{
    size_t forms_size;
    uint8_t *forms = make_forms(opcode, plain, plain_size, deflated, deflated_size, &forms_size);
    if (forms == NULL)
        return -1;
    int ret = 0;
    if (svr->hub) {
        ret = nw_hub_broadcast(svr->hub, forms, forms_size);
    } else {
        nw_svr_iterator iter;
        nw_ses *ses;
        nw_svr_iter_init(&iter, svr->raw_svr);
        while ((ses = nw_svr_next(&iter)) != NULL) {
            if (can_send(ses))
                send_forms(ses, forms, forms_size);
        }
    }
    free(forms);
    return ret;
}

static int broadcast(nw_ws_svr *svr, uint8_t opcode, const void *data, size_t size)
{
    /* big enough to be compressed: once, here, for all the connections
     * that take it (with the full window; the others get it plain) */
    if (svr->deflate && svr->deflate_min_size > 0 && size >= svr->deflate_min_size) {
        uint8_t *deflated;
        ssize_t deflated_size = deflate_message(data, size, svr->deflate_level, NW_WS_DEFLATE_BITS, &deflated);
        if (deflated_size < 0 || (size_t)deflated_size >= size)
            return broadcast_forms(svr, opcode, data, size, NULL, 0);
        return broadcast_forms(svr, opcode, data, size, deflated, deflated_size);
    }

    /* the frame is the same for everybody: it is put together once, here,
     * and the same bytes go to every connection, on every thread */
    uint8_t small[NW_WS_MAX_HEADER_SIZE + NW_WS_SMALL_FRAME_SIZE];
    size_t frame_size;
    uint8_t *frame = make_frame(small, opcode, data, size, &frame_size);
    if (frame == NULL)
        return -1;

    int ret = 0;
    if (svr->hub) {
        ret = nw_hub_broadcast(svr->hub, frame, frame_size);
    } else {
        broadcast_frame(svr->raw_svr, frame, frame_size);
    }
    if (frame != small)
        free(frame);
    return ret;
}

int nw_ws_broadcast_text(nw_ws_svr *svr, const char *message)
{
    return broadcast(svr, NW_WS_OP_TEXT, message, strlen(message));
}

int nw_ws_broadcast_binary(nw_ws_svr *svr, const void *data, size_t size)
{
    return broadcast(svr, NW_WS_OP_BINARY, data, size);
}

int nw_ws_broadcast_deflated(nw_ws_svr *svr, bool binary, const void *plain, size_t plain_size,
        const void *deflated, size_t deflated_size)
{
    return broadcast_forms(svr, binary ? NW_WS_OP_BINARY : NW_WS_OP_TEXT, plain, plain_size, deflated, deflated_size);
}

/* send a close frame, then wait for the client to hang up */
static void ws_close(nw_ses *ses, nw_ws_conn *conn, uint16_t code, const char *reason)
{
    uint8_t payload[NW_WS_MAX_CONTROL_SIZE];
    size_t payload_size = close_payload(payload, code, reason);

    nw_svr *raw_svr = ses->svr;
    uint64_t id = ses->id;
    if (send_frame(ses, NW_WS_OP_CLOSE, payload, payload_size) < 0)
        return;
    if (nw_svr_get(raw_svr, id) != ses)
        return;
    /* nothing is sent after the close frame, what the client still sends
     * is ignored, and the connection ends when it hangs up */
    nw_svr_shutdown(raw_svr, ses);
}

void nw_ws_close(nw_ses *ses, uint16_t code, const char *reason)
{
    if (ses->ses_type != NW_SES_TYPE_COMMON || ses->id == 0)
        return;
    nw_ws_conn *conn = ses->privdata;
    if (ses->closing)
        return;
    if (!conn->upgraded) {
        nw_svr_close(ses->svr, ses);
        return;
    }
    ws_close(ses, conn, code, reason);
}

/* the client broke the protocol: tell it why, then close */
static void ws_fail(nw_ws_svr *svr, nw_ses *ses, nw_ws_conn *conn, int code)
{
    char msg[64];
    snprintf(msg, sizeof(msg), "connection failed with close code %d", code);
    report(svr, ses, msg);
    ws_close(ses, conn, (uint16_t)code, NULL);
}

/*
 * handshake
 */

/* answer an upgrade request that is not accepted with a plain http error */
static void refuse_upgrade(nw_ws_svr *svr, nw_ses *ses, nw_ws_conn *conn, int status)
{
    char body[64];
    char response[256];
    int body_size = snprintf(body, sizeof(body), "%d %s\n", status, nw_http_status_text(status));
    int size = snprintf(response, sizeof(response),
            "HTTP/1.1 %d %s\r\n"
            "%s"
            "Content-Type: text/plain\r\n"
            "Content-Length: %d\r\n"
            "Connection: close\r\n"
            "\r\n"
            "%s",
            status, nw_http_status_text(status),
            status == 426 ? "Upgrade: websocket\r\nSec-WebSocket-Version: 13\r\n" : "",
            body_size, body);

    char msg[100];
    snprintf(msg, sizeof(msg), "upgrade refused: %d %s", status, nw_http_status_text(status));
    report(svr, ses, msg);

    nw_svr *raw_svr = ses->svr;
    uint64_t id = ses->id;
    if (nw_ses_send(ses, response, size) < 0 || nw_svr_get(raw_svr, id) != ses)
        return;
    nw_svr_shutdown(raw_svr, ses);
}

/* does a comma separated header value hold this token, case insensitive */
static bool has_token(const char *value, const char *token)
{
    size_t token_size = strlen(token);
    const char *pos = value;
    const char *end = value + strlen(value);
    while (pos < end) {
        const char *comma = memchr(pos, ',', end - pos);
        const char *item = pos;
        const char *item_end = comma ? comma : end;
        while (item < item_end && (*item == ' ' || *item == '\t'))
            item++;
        while (item_end > item && (item_end[-1] == ' ' || item_end[-1] == '\t'))
            item_end--;
        if ((size_t)(item_end - item) == token_size && strncasecmp(item, token, token_size) == 0)
            return true;
        pos = comma ? comma + 1 : end;
    }
    return false;
}

/* does any line of this header hold the token: a header sent on several
 * lines is one list (RFC 9110 5.3) */
static bool header_has_token(nw_http_request *req, const char *name, const char *token)
{
    for (uint32_t i = 0; i < req->header_count; ++i) {
        if (nw_http_header_is(&req->headers[i], name) && has_token(req->headers[i].value, token))
            return true;
    }
    return false;
}

/*
 * is this Origin header acceptable. allowed is a host name ("example.com":
 * that host and its subdomains, any scheme and port) or a full origin with
 * a scheme, which has to match exactly.
 */
static bool origin_allowed(const char *origin, const char *allowed)
{
    if (strstr(allowed, "://") != NULL)
        return strcasecmp(origin, allowed) == 0;

    const char *host = strstr(origin, "://");
    if (host == NULL)
        return false;
    host += 3;
    size_t host_size = strcspn(host, ":/");
    size_t allowed_size = strlen(allowed);
    if (host_size == allowed_size)
        return strncasecmp(host, allowed, allowed_size) == 0;
    /* a subdomain: the character in front of the suffix has to be the dot,
     * or "evilexample.com" would pass for "example.com" */
    if (host_size > allowed_size && host[host_size - allowed_size - 1] == '.')
        return strncasecmp(host + host_size - allowed_size, allowed, allowed_size) == 0;
    return false;
}

/* the next item of a list separated by sep, without the blanks around it.
 * false at the end of the list */
static bool next_item(const char **pos, const char *end, char sep, const char **item, size_t *item_size)
{
    if (*pos >= end)
        return false;
    const char *stop = memchr(*pos, sep, end - *pos);
    const char *start = *pos;
    const char *finish = stop ? stop : end;
    *pos = stop ? stop + 1 : end;
    while (start < finish && (*start == ' ' || *start == '\t'))
        start++;
    while (finish > start && (finish[-1] == ' ' || finish[-1] == '\t'))
        finish--;
    *item = start;
    *item_size = finish - start;
    return true;
}

static bool item_is(const char *item, size_t item_size, const char *word)
{
    return strlen(word) == item_size && strncasecmp(item, word, item_size) == 0;
}

/* a window size of a parameter, 8 .. 15, possibly quoted. -1 if it is not */
static int window_bits(const char *value, size_t value_size)
{
    if (value_size >= 2 && value[0] == '"' && value[value_size - 1] == '"') {
        value++;
        value_size -= 2;
    }
    if (value_size == 1 && value[0] >= '8' && value[0] <= '9')
        return value[0] - '0';
    if (value_size == 2 && value[0] == '1' && value[1] >= '0' && value[1] <= '5')
        return 10 + value[1] - '0';
    return -1;
}

/*
 * is this offer of an extension (one item of Sec-WebSocket-Extensions) a
 * permessage-deflate this server can accept. *bits is the window the
 * client allows our messages, 0 if it says nothing about it. an offer with
 * a parameter that is unknown, repeated or out of range is declined, as
 * is a window of 8 bits, which zlib can't compress into
 */
static bool deflate_offer_ok(const char *offer, size_t offer_size, int *bits)
{
    const char *pos = offer;
    const char *end = offer + offer_size;
    const char *item;
    size_t item_size;
    if (!next_item(&pos, end, ';', &item, &item_size) || !item_is(item, item_size, "permessage-deflate"))
        return false;
    bool seen[4] = { false, false, false, false };
    *bits = 0;
    while (next_item(&pos, end, ';', &item, &item_size)) {
        const char *eq = memchr(item, '=', item_size);
        size_t name_size = eq ? (size_t)(eq - item) : item_size;
        while (name_size > 0 && (item[name_size - 1] == ' ' || item[name_size - 1] == '\t'))
            name_size--;
        const char *value = NULL;
        size_t value_size = 0;
        if (eq) {
            value = eq + 1;
            value_size = item + item_size - value;
            while (value_size > 0 && (*value == ' ' || *value == '\t')) {
                value++;
                value_size--;
            }
        }
        int which;
        if (item_is(item, name_size, "server_no_context_takeover")) {
            which = 0;
            if (eq)
                return false;
        } else if (item_is(item, name_size, "client_no_context_takeover")) {
            which = 1;
            if (eq)
                return false;
        } else if (item_is(item, name_size, "server_max_window_bits")) {
            which = 2;
            if (!eq || (*bits = window_bits(value, value_size)) < 9)
                return false;
        } else if (item_is(item, name_size, "client_max_window_bits")) {
            /* the client can be told a smaller window; it need not be */
            which = 3;
            if (eq && window_bits(value, value_size) < 0)
                return false;
        } else {
            return false;
        }
        if (seen[which])
            return false;
        seen[which] = true;
    }
    return true;
}

/* the first offer of permessage-deflate this server can accept, in all the
 * Sec-WebSocket-Extensions headers of the request. see deflate_offer_ok */
static bool find_deflate_offer(nw_http_request *req, int *bits)
{
    for (uint32_t i = 0; i < req->header_count; ++i) {
        if (!nw_http_header_is(&req->headers[i], "Sec-WebSocket-Extensions"))
            continue;
        const char *pos = req->headers[i].value;
        const char *end = pos + strlen(pos);
        const char *offer;
        size_t offer_size;
        while (next_item(&pos, end, ',', &offer, &offer_size)) {
            if (deflate_offer_ok(offer, offer_size, bits))
                return true;
        }
    }
    return false;
}

/* the status an upgrade request has to be refused with, 0 if it is fine */
static int check_upgrade(nw_ws_svr *svr, nw_http_request *req, bool *offered_protocol)
{
    if (strcmp(req->method, "GET") != 0 || req->version_minor < 1 || req->body_size != 0)
        return 400;
    if (!header_has_token(req, "Upgrade", "websocket") || !header_has_token(req, "Connection", "upgrade"))
        return 426;
    const char *version = nw_http_get_header(req, "Sec-WebSocket-Version");
    if (version == NULL || strcmp(version, "13") != 0)
        return 426;
    /* 16 random bytes in base64 */
    const char *key = nw_http_get_header(req, "Sec-WebSocket-Key");
    if (key == NULL || strlen(key) != 24)
        return 400;

    *offered_protocol = false;
    if (nw_http_get_header(req, "Sec-WebSocket-Protocol") != NULL && svr->protocol != NULL) {
        if (!header_has_token(req, "Sec-WebSocket-Protocol", svr->protocol))
            return 400;
        *offered_protocol = true;
    }
    if (svr->origin != NULL) {
        const char *origin = nw_http_get_header(req, "Origin");
        if (origin == NULL || !origin_allowed(origin, svr->origin))
            return 403;
    }
    return 0;
}

static void on_handshake(nw_ws_svr *svr, nw_ses *ses, nw_ws_conn *conn, char *data, size_t size)
{
    nw_http_request req;
    int status = nw_http_parse_request(data, size, &req);
    bool offered_protocol = false;
    if (status == 0)
        status = check_upgrade(svr, &req, &offered_protocol);
    if (status != 0) {
        refuse_upgrade(svr, ses, conn, status);
        return;
    }

    if (svr->type.on_privdata_alloc) {
        conn->privdata = svr->type.on_privdata_alloc(svr);
        if (conn->privdata == NULL) {
            refuse_upgrade(svr, ses, conn, 500);
            return;
        }
    }
    if (svr->type.on_upgrade && svr->type.on_upgrade(ses, &req) < 0) {
        if (conn->privdata) {
            svr->type.on_privdata_free(svr, conn->privdata);
            conn->privdata = NULL;
        }
        refuse_upgrade(svr, ses, conn, 403);
        return;
    }

    char accept[32];
    char response[512];
    accept_key(nw_http_get_header(&req, "Sec-WebSocket-Key"), accept);
    int len = snprintf(response, sizeof(response),
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: %s\r\n",
            accept);
    if (offered_protocol)
        len += snprintf(response + len, sizeof(response) - len, "Sec-WebSocket-Protocol: %.128s\r\n", svr->protocol);
    int bits;
    if (svr->deflate && find_deflate_offer(&req, &bits)) {
        /* no context takeover either way, whatever the client offered: the
         * server may ask it of the client too (RFC 7692 7.1.1.2), and then
         * no connection keeps compression state */
        conn->deflate = true;
        conn->deflate_bits = bits ? bits : NW_WS_DEFLATE_BITS;
        len += snprintf(response + len, sizeof(response) - len,
                "Sec-WebSocket-Extensions: permessage-deflate; server_no_context_takeover; client_no_context_takeover");
        if (bits)
            len += snprintf(response + len, sizeof(response) - len, "; server_max_window_bits=%d", bits);
        len += snprintf(response + len, sizeof(response) - len, "\r\n");
    }
    len += snprintf(response + len, sizeof(response) - len, "\r\n");

    /* upgraded before sending: if the send fails the connection is closed
     * right there, as one that has privdata to free but was never opened */
    nw_svr *raw_svr = ses->svr;
    uint64_t id = ses->id;
    conn->upgraded = true;
    /* the handshake made its deadline. from here on the idle timeout paces
     * the pings, or is the keep-alive timeout itself */
    nw_svr_set_deadline(raw_svr, ses, 0);
    nw_svr_set_idle_timeout(raw_svr, ses, svr->ping_interval > 0 ? svr->ping_interval : svr->idle_timeout);
    if (nw_ses_send(ses, response, len) < 0 || nw_svr_get(raw_svr, id) != ses)
        return;
    conn->opened = true;
    if (svr->type.on_open)
        svr->type.on_open(ses);
}

/*
 * reading
 */

static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    nw_ws_svr *svr = nw_ws_svr_of(ses);
    nw_ws_conn *conn = ses->privdata;
    uint8_t *p = data;

    if (conn->error)
        return max;

    if (!conn->upgraded) {
        /* the upgrade request ends with an empty line. resume the search
         * where the last call stopped */
        size_t pos = conn->scanned > 3 ? conn->scanned - 3 : 0;
        for (; pos + 4 <= max; ++pos) {
            uint8_t *cr = memchr(p + pos, '\r', max - pos - 3);
            if (cr == NULL)
                break;
            pos = cr - p;
            if (p[pos + 1] == '\n' && p[pos + 2] == '\r' && p[pos + 3] == '\n') {
                if (pos + 4 > NW_WS_HANDSHAKE_MAX_SIZE)
                    break;
                return pos + 4;
            }
        }
        if (max >= NW_WS_HANDSHAKE_MAX_SIZE || max >= ses->read_buf->size) {
            /* decode_pkg must not send: on_recv_pkg does the refusing */
            conn->error = 431;
            return max;
        }
        conn->scanned = max;
        return 0;
    }

    if (max < 2)
        return 0;
    conn->fin = (p[0] & 0x80) != 0;
    conn->opcode = p[0] & 0x0f;
    conn->rsv1 = (p[0] & NW_WS_RSV1) != 0;
    bool control = conn->opcode >= NW_WS_OP_CLOSE;
    uint64_t payload_size = p[1] & 0x7f;
    uint32_t header_size = 2;

    /* the reserved bits are for extensions: RSV1 marks the first frame of
     * a compressed message, if compression was agreed on, the others are
     * never used. a client always masks; a control frame is short and
     * never split */
    if ((p[0] & 0x30) != 0 || (p[1] & 0x80) == 0)
        goto protocol_error;
    if (conn->rsv1 && (!conn->deflate || conn->opcode == NW_WS_OP_CONTINUATION || control))
        goto protocol_error;
    if (conn->opcode > NW_WS_OP_BINARY && conn->opcode < NW_WS_OP_CLOSE)
        goto protocol_error;
    if (conn->opcode > NW_WS_OP_PONG)
        goto protocol_error;
    if (control && (!conn->fin || payload_size > NW_WS_MAX_CONTROL_SIZE))
        goto protocol_error;

    if (payload_size == 126) {
        if (max < 4)
            return 0;
        payload_size = ((uint64_t)p[2] << 8) | p[3];
        header_size = 4;
    } else if (payload_size == 127) {
        if (max < 10)
            return 0;
        payload_size = 0;
        for (int i = 0; i < 8; ++i)
            payload_size = (payload_size << 8) | p[2 + i];
        header_size = 10;
    }
    /* check the length the client claims before doing arithmetic with it:
     * it can be anything up to 2^64 */
    if (payload_size > svr->max_message_size) {
        conn->error = NW_WS_CLOSE_TOO_BIG;
        return max;
    }
    header_size += 4;
    conn->header_size = header_size;
    conn->payload_size = (uint32_t)payload_size;
    size_t total = header_size + (size_t)payload_size;
    return max >= total ? (int)total : 0;

protocol_error:
    conn->error = NW_WS_CLOSE_PROTOCOL_ERROR;
    return max;
}

/* hand a complete message to the application. the connection may be gone
 * when this returns */
static void deliver(nw_ws_svr *svr, nw_ses *ses, uint8_t opcode, char *data, size_t size)
{
    svr->type.on_message(ses, opcode == NW_WS_OP_BINARY, data, size);
}

/* the same for a compressed message, which has 4 bytes of room behind it */
static void deliver_deflated(nw_ws_svr *svr, nw_ses *ses, nw_ws_conn *conn, uint8_t opcode, uint8_t *data, size_t size)
{
    uint8_t *message;
    ssize_t message_size = inflate_message(data, size, svr->max_message_size, &message);
    if (message_size == -1) {
        ws_fail(svr, ses, conn, NW_WS_CLOSE_INVALID_DATA);
        return;
    }
    if (message_size == -2) {
        ws_fail(svr, ses, conn, NW_WS_CLOSE_TOO_BIG);
        return;
    }
    if (message_size < 0) {
        ws_fail(svr, ses, conn, NW_WS_CLOSE_SERVER_ERROR);
        return;
    }
    deliver(svr, ses, opcode, (char *)message, message_size);
}

static void on_frame(nw_ws_svr *svr, nw_ses *ses, nw_ws_conn *conn, uint8_t *frame)
{
    /*
     * unmask. the 4 mask bytes sit right in front of the payload and are
     * not needed afterwards, so the payload is moved over them while it is
     * unmasked anyway. that frees 4 bytes behind it, without touching the
     * next frame and at no extra cost: room for a '\0', or for the end of
     * a compressed message that the extension leaves out.
     */
    size_t size = conn->payload_size;
    uint8_t *in = frame + conn->header_size;
    uint8_t *out = in - 4;
    uint8_t mask[4];
    memcpy(mask, out, 4);
    for (size_t i = 0; i < size; ++i)
        out[i] = in[i] ^ mask[i & 3];
    out[size] = '\0';
    char *payload = (char *)out;

    switch (conn->opcode) {
    case NW_WS_OP_PING:
        /* the pong carries what the ping carried */
        send_frame(ses, NW_WS_OP_PONG, payload, size);
        return;
    case NW_WS_OP_PONG:
        return;
    case NW_WS_OP_CLOSE:
        {
            /* answer with the same code, then both sides are done */
            uint16_t code = NW_WS_CLOSE_NORMAL;
            if (size == 1) {
                ws_fail(svr, ses, conn, NW_WS_CLOSE_PROTOCOL_ERROR);
                return;
            }
            if (size >= 2) {
                code = (uint16_t)(((uint8_t)payload[0] << 8) | (uint8_t)payload[1]);
                if (!close_code_valid(code)) {
                    ws_fail(svr, ses, conn, NW_WS_CLOSE_PROTOCOL_ERROR);
                    return;
                }
            }
            ws_close(ses, conn, code, NULL);
        }
        return;
    case NW_WS_OP_TEXT:
    case NW_WS_OP_BINARY:
        if (conn->in_message) {
            /* a new message while one is still being put together */
            ws_fail(svr, ses, conn, NW_WS_CLOSE_PROTOCOL_ERROR);
            return;
        }
        if (conn->fin) {
            /* the usual case: one frame, delivered where it lies */
            if (conn->rsv1)
                deliver_deflated(svr, ses, conn, conn->opcode, out, size);
            else
                deliver(svr, ses, conn->opcode, payload, size);
            return;
        }
        conn->in_message = true;
        conn->message_opcode = conn->opcode;
        conn->message_deflated = conn->rsv1;
        conn->message_size = 0;
        break;
    default:
        if (!conn->in_message) {
            /* a continuation of nothing */
            ws_fail(svr, ses, conn, NW_WS_CLOSE_PROTOCOL_ERROR);
            return;
        }
        break;
    }

    /* one piece of a message that comes in several frames. a compressed
     * one is collected as it is and decompressed once complete. the
     * buffer keeps 4 bytes of room behind, for a '\0' or for the end of a
     * compressed message */
    if (conn->message_size + size > svr->max_message_size) {
        ws_fail(svr, ses, conn, NW_WS_CLOSE_TOO_BIG);
        return;
    }
    if (conn->message_size + size + 4 > conn->message_total) {
        size_t new_total = conn->message_total ? conn->message_total : 1024;
        while (new_total < conn->message_size + size + 4)
            new_total *= 2;
        char *new_message = realloc(conn->message, new_total);
        if (new_message == NULL) {
            ws_fail(svr, ses, conn, NW_WS_CLOSE_SERVER_ERROR);
            return;
        }
        conn->message = new_message;
        conn->message_total = new_total;
    }
    memcpy(conn->message + conn->message_size, payload, size);
    conn->message_size += size;
    if (!conn->fin)
        return;

    /* complete. the buffer is taken away from the connection first: the
     * callback may close it */
    char *message = conn->message;
    size_t message_size = conn->message_size;
    uint8_t message_opcode = conn->message_opcode;
    conn->message = NULL;
    conn->message_size = 0;
    conn->message_total = 0;
    conn->in_message = false;
    if (conn->message_deflated) {
        deliver_deflated(svr, ses, conn, message_opcode, (uint8_t *)message, message_size);
    } else {
        message[message_size] = '\0';
        deliver(svr, ses, message_opcode, message, message_size);
    }
    free(message);
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    nw_ws_svr *svr = nw_ws_svr_of(ses);
    nw_ws_conn *conn = ses->privdata;

    if (!conn->upgraded) {
        conn->scanned = 0;
        if (conn->error) {
            int status = conn->error;
            conn->error = 0;
            refuse_upgrade(svr, ses, conn, status);
            return;
        }
        on_handshake(svr, ses, conn, data, size);
        return;
    }

    if (conn->error) {
        int code = conn->error;
        conn->error = 0;
        ws_fail(svr, ses, conn, code);
        return;
    }
    on_frame(svr, ses, conn, data);
}

/*
 * server
 */

static void on_open(nw_ses *ses)
{
    nw_svr_set_deadline(ses->svr, ses, NW_WS_HANDSHAKE_TIMEOUT);
}

static void on_close(nw_ses *ses)
{
    nw_ws_svr *svr = nw_ws_svr_of(ses);
    nw_ws_conn *conn = ses->privdata;
    if (conn->opened && svr->type.on_close)
        svr->type.on_close(ses);
    if (conn->privdata) {
        svr->type.on_privdata_free(svr, conn->privdata);
        conn->privdata = NULL;
    }
    free(conn->message);
    conn->message = NULL;
}

int nw_ws_close_id(nw_ws_svr *svr, uint64_t id, uint16_t code, const char *reason)
{
    nw_ws_svr *here = server_here(svr, id);
    if (here == NULL) {
        uint8_t payload[NW_WS_MAX_CONTROL_SIZE];
        return post_frame(svr, id, NW_WS_OP_CLOSE, payload, close_payload(payload, code, reason));
    }
    nw_ses *ses = nw_svr_get(here->raw_svr, id);
    if (ses)
        nw_ws_close(ses, code, reason);
    return 0;
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    report(nw_ws_svr_of(ses), ses, msg);
}

static void on_drain(nw_ses *ses)
{
    nw_ws_svr *svr = nw_ws_svr_of(ses);
    nw_ws_conn *conn = ses->privdata;
    if (conn->upgraded && svr->type.on_drain)
        svr->type.on_drain(ses);
}

static void *on_privdata_alloc(void *raw_svr)
{
    nw_ws_svr *svr = ((nw_svr *)raw_svr)->privdata;
    nw_ws_conn *conn = nw_cache_alloc(svr->conn_cache);
    if (conn)
        memset(conn, 0, sizeof(nw_ws_conn));
    return conn;
}

static void on_privdata_free(void *raw_svr, void *privdata)
{
    nw_ws_svr *svr = ((nw_svr *)raw_svr)->privdata;
    nw_cache_free(svr->conn_cache, privdata);
}

/* the handshake deadline has passed, or the connection has been silent for
 * another ping interval (or, without pings, for the keep-alive timeout) */
static void on_timeout(nw_ses *ses)
{
    nw_ws_svr *svr = nw_ws_svr_of(ses);
    nw_ws_conn *conn = ses->privdata;
    if (!conn->upgraded) {
        nw_svr_close(svr->raw_svr, ses);
        return;
    }
    double silence = nw_loop_monotonic() - ses->active_time;
    if (silence >= svr->idle_timeout) {
        report(svr, ses, "idle too long");
        ws_close(ses, conn, NW_WS_CLOSE_GOING_AWAY, "idle timeout");
    } else {
        /* a live client answers with a pong, which ends the silence */
        send_frame(ses, NW_WS_OP_PING, NULL, 0);
    }
}

static void ws_svr_free(nw_ws_svr *svr)
{
    if (svr->raw_svr)
        nw_svr_release(svr->raw_svr);
    if (svr->conn_cache)
        nw_cache_release(svr->conn_cache);
    free(svr->protocol);
    free(svr->origin);
    free(svr);
}

/*
 * the settings, and what the nw_svr underneath is made from. with threads
 * this runs once for the front server (with_svr false: its nw_svr is the
 * accepting one of the hub) and once on every worker thread.
 */
static nw_ws_svr *ws_svr_new(nw_ws_svr_cfg *cfg, nw_ws_svr_type *type, void *privdata, bool with_svr,
        nw_svr_cfg *raw_cfg_out, nw_svr_type *raw_type_out)
{
    nw_ws_svr *svr = malloc(sizeof(nw_ws_svr));
    if (svr == NULL)
        return NULL;
    memset(svr, 0, sizeof(nw_ws_svr));
    svr->type = *type;
    svr->privdata = privdata;
    svr->max_message_size = cfg->max_message_size ? cfg->max_message_size : NW_WS_DEFAULT_MAX_MESSAGE;
    if (svr->max_message_size > NW_WS_MAX_MESSAGE_LIMIT)
        svr->max_message_size = NW_WS_MAX_MESSAGE_LIMIT;
    svr->idle_timeout = cfg->idle_timeout > 0 ? cfg->idle_timeout : NW_WS_DEFAULT_KEEP_ALIVE;
    svr->ping_interval = cfg->ping_interval > 0 ? cfg->ping_interval : 0;
    svr->deflate = cfg->deflate;
    svr->deflate_level = deflate_level(cfg->deflate_level);
    svr->deflate_min_size = cfg->deflate_min_size;
    if (cfg->protocol && cfg->protocol[0])
        svr->protocol = strdup(cfg->protocol);
    if (cfg->origin && cfg->origin[0])
        svr->origin = strdup(cfg->origin);
    svr->conn_cache = nw_cache_create(sizeof(nw_ws_conn));
    if (svr->conn_cache == NULL || (cfg->protocol && cfg->protocol[0] && svr->protocol == NULL) ||
            (cfg->origin && cfg->origin[0] && svr->origin == NULL)) {
        ws_svr_free(svr);
        return NULL;
    }

    nw_svr_cfg raw_cfg;
    memset(&raw_cfg, 0, sizeof(raw_cfg));
    raw_cfg.bind_count = cfg->bind_count;
    raw_cfg.binds = cfg->binds;
    /* room for the biggest frame, and at least for an upgrade request */
    raw_cfg.max_pkg_size = svr->max_message_size + NW_WS_MAX_HEADER_SIZE;
    if (raw_cfg.max_pkg_size < NW_WS_HANDSHAKE_MAX_SIZE)
        raw_cfg.max_pkg_size = NW_WS_HANDSHAKE_MAX_SIZE;
    raw_cfg.buf_limit = cfg->buf_limit;
    raw_cfg.read_mem = cfg->read_mem;
    raw_cfg.write_mem = cfg->write_mem;
    raw_cfg.reuse_port = cfg->reuse_port;
    raw_cfg.proxy_protocol = cfg->proxy_protocol;

    nw_svr_type raw_type;
    memset(&raw_type, 0, sizeof(raw_type));
    raw_type.decode_pkg = decode_pkg;
    raw_type.on_recv_pkg = on_recv_pkg;
    raw_type.on_open = on_open;
    raw_type.proxy_trusted = type->proxy_trusted;
    raw_type.on_close = on_close;
    raw_type.on_error_msg = on_error_msg;
    raw_type.on_timeout = on_timeout;
    raw_type.on_drain = on_drain;
    raw_type.on_privdata_alloc = on_privdata_alloc;
    raw_type.on_privdata_free = on_privdata_free;

    if (with_svr) {
        svr->raw_svr = nw_svr_create(&raw_cfg, &raw_type, svr);
        if (svr->raw_svr == NULL) {
            ws_svr_free(svr);
            return NULL;
        }
    }
    if (raw_cfg_out)
        *raw_cfg_out = raw_cfg;
    if (raw_type_out)
        *raw_type_out = raw_type;
    return svr;
}

/*
 * with threads. the hub calls these on each worker thread.
 */

/* a complete nw_ws_svr for this thread; the hub puts the connections into
 * its nw_svr */
static nw_svr *worker_svr_create(nw_hub *hub, uint32_t index)
{
    nw_ws_svr *front = hub->privdata;
    nw_ws_svr *svr = ws_svr_new(front->creating_cfg, &front->type, front->privdata, true, NULL, NULL);
    if (svr == NULL)
        return NULL;
    svr->hub = hub;
    svr->front = front;
    return svr->raw_svr;
}

static void worker_svr_release(nw_hub *hub, uint32_t index, nw_svr *raw_svr)
{
    ws_svr_free(raw_svr->privdata);
}

static int on_thread_start(nw_hub *hub, uint32_t index)
{
    nw_ws_svr *svr = nw_hub_svr(hub)->privdata;
    return svr->type.on_thread_start(svr, index);
}

static void on_thread_stop(nw_hub *hub, uint32_t index)
{
    nw_ws_svr *svr = nw_hub_svr(hub)->privdata;
    svr->type.on_thread_stop(svr, index);
}

static void on_hub_post(nw_hub *hub, uint32_t index, const void *data, size_t size)
{
    nw_ws_svr *svr = nw_hub_svr(hub)->privdata;
    svr->type.on_hub_post(svr, index, data, size);
}

nw_ws_svr *nw_ws_svr_create(nw_ws_svr_cfg *cfg, nw_ws_svr_type *type, void *privdata)
{
    if (type->on_message == NULL)
        return NULL;
    if (type->on_privdata_alloc && !type->on_privdata_free)
        return NULL;
    for (uint32_t i = 0; i < cfg->bind_count; ++i) {
        if (cfg->binds[i].sock_type != SOCK_STREAM)
            return NULL;
    }
    if (cfg->thread_count == 0)
        return ws_svr_new(cfg, type, privdata, true, NULL, NULL);

    /* the front server: it has the hub, whose accepting nw_svr stands in
     * for raw_svr. the workers each make their own from the same cfg */
    nw_hub_cfg hub_cfg;
    nw_hub_type hub_type;
    memset(&hub_cfg, 0, sizeof(hub_cfg));
    memset(&hub_type, 0, sizeof(hub_type));
    nw_ws_svr *svr = ws_svr_new(cfg, type, privdata, false, &hub_cfg.svr, &hub_type.svr);
    if (svr == NULL)
        return NULL;
    hub_cfg.thread_count = cfg->thread_count;
    hub_cfg.queue_limit = cfg->queue_limit;
    hub_type.on_svr_create = worker_svr_create;
    hub_type.on_svr_release = worker_svr_release;
    hub_type.on_send = on_hub_send;
    if (type->on_thread_start)
        hub_type.on_thread_start = on_thread_start;
    if (type->on_thread_stop)
        hub_type.on_thread_stop = on_thread_stop;
    if (type->on_hub_post)
        hub_type.on_post = on_hub_post;

    svr->creating_cfg = cfg;
    svr->hub = nw_hub_create(&hub_cfg, &hub_type, svr);
    svr->creating_cfg = NULL;
    if (svr->hub == NULL) {
        ws_svr_free(svr);
        return NULL;
    }
    svr->raw_svr = svr->hub->acceptor;
    return svr;
}

/* these three are for the server nw_ws_svr_create returned, not for the
 * one of a worker thread */
int nw_ws_svr_start(nw_ws_svr *svr)
{
    if (svr->front)
        return -1;
    return svr->hub ? nw_hub_start(svr->hub) : nw_svr_start(svr->raw_svr);
}

int nw_ws_svr_stop(nw_ws_svr *svr)
{
    if (svr->front)
        return -1;
    return svr->hub ? nw_hub_stop(svr->hub) : nw_svr_stop(svr->raw_svr);
}

void nw_ws_svr_release(nw_ws_svr *svr)
{
    if (svr->front)
        return;
    if (svr->hub) {
        /* ends the workers, each of which frees its own server */
        nw_hub_release(svr->hub);
        svr->raw_svr = NULL;
    }
    ws_svr_free(svr);
}
