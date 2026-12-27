/*
 * HTTP and WebSocket without the network, see nw_http.h.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <strings.h>

# include "nw_http.h"

# define NW_HTTP_CHUNK_LINE_MAX 64

/*
 * reading, step 1: framing
 *
 * find out where a request ends without looking at anything else. this runs
 * every time more data arrives (it is the decode_pkg of the connection), so
 * it keeps its progress in nw_http_frame and never looks at a byte twice.
 * it does not modify the data.
 */

/* token characters of RFC 9110: what methods and header names are made of */
static bool is_tchar(unsigned char c)
{
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
        return true;
    return c != 0 && strchr("!#$%&'*+-.^_`|~", c) != NULL;
}

static bool is_ows(char c)
{
    return c == ' ' || c == '\t';
}

/* strip optional white space on both sides of [*start, *end) */
static void trim_ows(const char **start, const char **end)
{
    while (*start < *end && is_ows(**start))
        (*start)++;
    while (*end > *start && is_ows((*end)[-1]))
        (*end)--;
}

static bool equal_nocase(const char *s, size_t len, const char *name)
{
    return strlen(name) == len && strncasecmp(s, name, len) == 0;
}

/* the request line ends in "HTTP/1.0". nw_http_frame_parse checks it fully
 * later */
static bool is_http10(const char *data, size_t head_size)
{
    const char *nl = memchr(data, '\n', head_size);
    return nl - data >= 9 && memcmp(nl - 9, "HTTP/1.0\r", 9) == 0;
}

/* the headers that decide where the request ends. return 0 or -status */
static int frame_headers(nw_http_frame *f, const char *data, size_t limit)
{
    bool has_length = false;
    const char *end = data + f->head_size - 2;
    const char *pos = memchr(data, '\n', f->head_size) + 1;

    while (pos < end) {
        const char *line_end = (const char *)memchr(pos, '\n', end - pos) - 1;
        const char *colon = memchr(pos, ':', line_end - pos);
        if (colon == NULL)
            return -400;
        size_t name_len = colon - pos;
        const char *value = colon + 1;
        const char *value_end = line_end;
        trim_ows(&value, &value_end);
        size_t value_len = value_end - value;

        if (equal_nocase(pos, name_len, "Content-Length")) {
            /* one, made of digits only. two of them, or one a proxy in front
             * might read differently, is how requests get smuggled */
            if (has_length || value_len == 0 || value_len > 18)
                return -400;
            uint64_t length = 0;
            for (size_t i = 0; i < value_len; ++i) {
                if (value[i] < '0' || value[i] > '9')
                    return -400;
                length = length * 10 + (value[i] - '0');
            }
            has_length = true;
            f->body_size = length;
        } else if (equal_nocase(pos, name_len, "Transfer-Encoding")) {
            if (f->chunked)
                return -400;
            if (!equal_nocase(value, value_len, "chunked"))
                return -501;
            f->chunked = true;
        } else if (equal_nocase(pos, name_len, "Expect")) {
            /* ignored in an HTTP/1.0 request (RFC 9110 10.1.1): a 1.0
             * client knows no interim response */
            if (equal_nocase(value, value_len, "100-continue") && !is_http10(data, f->head_size))
                f->expect_continue = true;
        }
        pos = line_end + 2;
    }

    if (f->chunked && has_length)
        return -400;
    if (f->chunked)
        f->body_size = 0;
    else if (f->head_size + f->body_size > limit)
        return -413;

    return 0;
}

/* chunk extensions and trailer lines are skipped, not trusted: a bare CR
 * or a NUL in them may end a line for the proxy in front, which would then
 * see other chunks than we do */
static bool has_control(const char *data, size_t from, size_t to)
{
    for (size_t i = from; i < to; ++i) {
        unsigned char c = data[i];
        if ((c < 0x20 && c != '\t') || c == 0x7f)
            return true;
    }
    return false;
}

/* the trailer lines after the last chunk, up to the empty one. it goes on
 * where the previous call stopped: a trailer that trickles in is not read
 * again from its start for every byte */
static int frame_trailer(nw_http_frame *f, const char *data, size_t max)
{
    for (;;) {
        size_t cur = f->chunk_pos;
        const char *nl = memchr(data + f->trailer_scanned, '\n', max - f->trailer_scanned);
        if (nl == NULL) {
            f->trailer_scanned = max;
            return 0;
        }
        size_t trailer_end = nl - data;
        if (trailer_end == cur || data[trailer_end - 1] != '\r')
            return -400;
        if (has_control(data, cur, trailer_end - 1))
            return -400;
        if (trailer_end == cur + 1)
            return (int)(trailer_end + 1);
        f->chunk_pos = f->trailer_scanned = trailer_end + 1;
    }
}

int nw_http_frame_request(nw_http_frame *f, const char *data, size_t max, size_t limit)
{
    if (f->head_size == 0) {
        /* not text at all (a TLS handshake ...): no point in waiting */
        if (f->scanned == 0 && max > 0 && !is_tchar(data[0]))
            return -400;
        size_t pos = f->scanned;
        while (pos < max) {
            const char *nl = memchr(data + pos, '\n', max - pos);
            if (nl == NULL) {
                pos = max;
                break;
            }
            pos = nl - data;
            /* every line ends with CR LF, a bare LF is refused */
            if (pos == 0 || data[pos - 1] != '\r')
                return -400;
            if (pos >= 3 && data[pos - 3] == '\r' && data[pos - 2] == '\n') {
                f->head_size = pos + 1;
                break;
            }
            pos += 1;
        }
        if (f->head_size == 0) {
            f->scanned = pos;
            return 0;
        }
        int ret = frame_headers(f, data, limit);
        if (ret < 0)
            return ret;
        f->chunk_pos = f->head_size;
    }

    if (!f->chunked) {
        size_t total = f->head_size + f->body_size;
        return max >= total ? (int)total : 0;
    }

    /* chunked: <hex size>[;extension] CR LF <data> CR LF ..., ended by a
     * chunk of size 0, optional trailer lines and an empty line */
    if (f->trailer_scanned)
        return frame_trailer(f, data, max);
    for (;;) {
        size_t pos = f->chunk_pos;
        const char *nl = memchr(data + pos, '\n', max - pos);
        if (nl == NULL)
            return max - pos > NW_HTTP_CHUNK_LINE_MAX ? -400 : 0;
        size_t line_end = nl - data;
        if (line_end == pos || data[line_end - 1] != '\r' || line_end - pos > NW_HTTP_CHUNK_LINE_MAX)
            return -400;

        uint64_t size = 0;
        size_t digits = 0;
        for (; pos + digits < line_end - 1; ++digits) {
            char c = data[pos + digits];
            int value;
            if (c >= '0' && c <= '9')
                value = c - '0';
            else if (c >= 'a' && c <= 'f')
                value = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F')
                value = c - 'A' + 10;
            else if (c == ';' && digits > 0)
                break;
            else
                return -400;
            if (digits >= 8)
                return -400;
            size = size * 16 + value;
        }
        if (digits == 0)
            return -400;
        if (has_control(data, pos + digits, line_end - 1))
            return -400;

        if (size == 0) {
            f->chunk_pos = f->trailer_scanned = line_end + 1;
            return frame_trailer(f, data, max);
        }

        size_t chunk_end = line_end + 1 + size + 2;
        if (chunk_end > limit)
            return -413;
        if (max < chunk_end)
            return 0;
        if (data[chunk_end - 2] != '\r' || data[chunk_end - 1] != '\n')
            return -400;
        f->body_size += size;
        f->chunk_pos = chunk_end;
    }
}

/*
 * reading, step 2: parsing
 *
 * runs once, when the whole request is in one piece of memory. cuts it into
 * the strings of a nw_http_request, in place.
 */

static int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

int nw_http_url_decode(char *data, size_t size, bool plus_as_space)
{
    size_t out = 0;
    for (size_t in = 0; in < size; ++in) {
        char c = data[in];
        if (c == '%') {
            if (in + 2 >= size)
                return -1;
            int high = hex_value(data[in + 1]);
            int low = hex_value(data[in + 2]);
            if (high < 0 || low < 0)
                return -1;
            c = (char)(high * 16 + low);
            in += 2;
        } else if (c == '+' && plus_as_space) {
            c = ' ';
        }
        data[out++] = c;
    }
    if (out < size)
        data[out] = '\0';
    return (int)out;
}

bool nw_http_has_token(const char *value, const char *token)
{
    const char *pos = value;
    const char *end = value + strlen(value);
    while (pos < end) {
        const char *comma = memchr(pos, ',', end - pos);
        const char *item_end = comma ? comma : end;
        const char *item = pos;
        trim_ows(&item, &item_end);
        if (equal_nocase(item, item_end - item, token))
            return true;
        pos = comma ? comma + 1 : end;
    }
    return false;
}

/* METHOD SP target SP HTTP/1.x, line is [line, line_end) */
static int parse_request_line(char *line, char *line_end, nw_http_request *req)
{
    char *sp1 = memchr(line, ' ', line_end - line);
    if (sp1 == NULL || sp1 == line)
        return 400;
    for (char *p = line; p < sp1; ++p) {
        if (!is_tchar(*p))
            return 400;
    }
    char *target = sp1 + 1;
    char *sp2 = memchr(target, ' ', line_end - target);
    if (sp2 == NULL || sp2 == target)
        return 400;
    /* the target: origin form (/path?query), or "*" for OPTIONS */
    if (target[0] != '/' && !(target[0] == '*' && sp2 == target + 1))
        return 400;
    for (char *p = target; p < sp2; ++p) {
        if ((unsigned char)*p <= 0x20 || *p == 0x7f)
            return 400;
    }

    char *version = sp2 + 1;
    if (line_end - version != 8 || memcmp(version, "HTTP/", 5) != 0)
        return 400;
    if (memcmp(version, "HTTP/1.1", 8) == 0)
        req->version_minor = 1;
    else if (memcmp(version, "HTTP/1.0", 8) == 0)
        req->version_minor = 0;
    else
        return 505;

    *sp1 = '\0';
    req->method = line;

    *sp2 = '\0';
    char *question = memchr(target, '?', sp2 - target);
    char *path_end = question ? question : sp2;
    if (question) {
        *question = '\0';
        req->query = question + 1;
    } else {
        req->query = sp2;
    }
    int path_len = nw_http_url_decode(target, path_end - target, false);
    if (path_len < 0 || memchr(target, '\0', path_len) != NULL)
        return 400;
    req->path = target;

    return 0;
}

/* name ":" OWS value OWS, line is [line, line_end) and line_end[0] is CR */
static int parse_header_line(char *line, char *line_end, nw_http_header *header)
{
    char *colon = memchr(line, ':', line_end - line);
    /* no name, or white space in front of the colon, or a folded line (it
     * starts with white space): all of them fail the token check */
    if (colon == NULL || colon == line)
        return 400;
    for (char *p = line; p < colon; ++p) {
        if (!is_tchar(*p))
            return 400;
    }
    const char *value = colon + 1;
    const char *value_end = line_end;
    trim_ows(&value, &value_end);
    for (const char *p = value; p < value_end; ++p) {
        unsigned char c = *p;
        if ((c < 0x20 && c != '\t') || c == 0x7f)
            return 400;
    }

    *colon = '\0';
    header->name = line;
    /* value_end is at trailing white space or at the CR: free to overwrite */
    *(char *)value_end = '\0';
    header->value = (char *)value;

    return 0;
}

/* move the data of every chunk together, right behind the head */
static void dechunk(nw_http_frame *f, char *data, nw_http_request *req)
{
    char *out = data + f->head_size;
    char *pos = out;
    req->body = out;
    for (;;) {
        char *line_end = memchr(pos, '\n', NW_HTTP_CHUNK_LINE_MAX + 2);
        size_t size = strtoul(pos, NULL, 16);
        if (size == 0)
            break;
        memmove(out, line_end + 1, size);
        out += size;
        pos = line_end + 1 + size + 2;
    }
    req->body_size = out - (char *)req->body;
}

int nw_http_frame_parse(nw_http_frame *f, char *data, nw_http_request *req)
{
    char *head_end = data + f->head_size - 2;
    char *line_end = (char *)memchr(data, '\n', f->head_size) - 1;
    int ret = parse_request_line(data, line_end, req);
    if (ret != 0)
        return ret;

    /* the tokens of every Connection line: a header sent on several lines
     * is one list (RFC 9110 5.3) */
    bool conn_close = false;
    bool conn_keep_alive = false;
    uint32_t host_count = 0;
    req->header_count = 0;
    char *pos = line_end + 2;
    while (pos < head_end) {
        line_end = (char *)memchr(pos, '\n', head_end - pos) - 1;
        if (req->header_count == NW_HTTP_MAX_HEADERS)
            return 431;
        nw_http_header *header = &req->headers[req->header_count];
        ret = parse_header_line(pos, line_end, header);
        if (ret != 0)
            return ret;
        req->header_count++;
        if (strcasecmp(header->name, "Connection") == 0) {
            conn_close |= nw_http_has_token(header->value, "close");
            conn_keep_alive |= nw_http_has_token(header->value, "keep-alive");
        } else if (strcasecmp(header->name, "Host") == 0)
            host_count++;
        pos = line_end + 2;
    }

    /* HTTP/1.1 requires exactly one Host */
    if (host_count > 1 || (host_count == 0 && req->version_minor == 1))
        return 400;
    if (req->version_minor == 1)
        req->keep_alive = !conn_close;
    else
        req->keep_alive = conn_keep_alive;

    if (f->chunked) {
        if (req->version_minor == 0)
            return 400;
        dechunk(f, data, req);
    } else {
        req->body = data + f->head_size;
        req->body_size = f->body_size;
    }

    return 0;
}

int nw_http_parse_request(char *data, size_t size, nw_http_request *req)
{
    nw_http_frame frame;
    memset(&frame, 0, sizeof(frame));
    /* no size limit here: a request that claims to be longer than what was
     * given is simply incomplete */
    int ret = nw_http_frame_request(&frame, data, size, SIZE_MAX);
    if (ret < 0)
        return -ret;
    if (ret == 0 || (size_t)ret != size)
        return 400;
    return nw_http_frame_parse(&frame, data, req);
}

bool nw_http_header_is(nw_http_header *header, const char *name)
{
    return strcasecmp(header->name, name) == 0;
}

char *nw_http_get_header(nw_http_request *req, const char *name)
{
    for (uint32_t i = 0; i < req->header_count; ++i) {
        nw_http_header *header = &req->headers[i];
        if (strcasecmp(header->name, name) == 0)
            return header->value;
    }
    return NULL;
}

/*
 * writing
 */

const char *nw_http_status_text(int status)
{
    switch (status) {
    case 100: return "Continue";
    case 101: return "Switching Protocols";
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 206: return "Partial Content";
    case 301: return "Moved Permanently";
    case 302: return "Found";
    case 303: return "See Other";
    case 304: return "Not Modified";
    case 307: return "Temporary Redirect";
    case 308: return "Permanent Redirect";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 406: return "Not Acceptable";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 410: return "Gone";
    case 411: return "Length Required";
    case 413: return "Content Too Large";
    case 414: return "URI Too Long";
    case 415: return "Unsupported Media Type";
    case 422: return "Unprocessable Content";
    case 426: return "Upgrade Required";
    case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    case 505: return "HTTP Version Not Supported";
    default:  return "Unknown";
    }
}

int nw_http_add_header(nw_http_response *rsp, const char *name, const char *value)
{
    if (rsp->header_count >= NW_HTTP_MAX_HEADERS)
        return -1;
    nw_http_header *header = &rsp->headers[rsp->header_count++];
    header->name = (char *)name;
    header->value = (char *)value;
    return 0;
}

/*
 * WebSocket: what the server and the client share
 *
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

void nw_http_base64_encode(const void *raw, size_t size, char *out)
{
    const uint8_t *data = raw;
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

void nw_ws_accept_key(const char *key, char *accept)
{
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    char input[128];
    uint8_t digest[20];
    int len = snprintf(input, sizeof(input), "%.24s%s", key, guid);
    sha1(input, len, digest);
    nw_http_base64_encode(digest, sizeof(digest), accept);
}

bool nw_ws_close_code_valid(int code)
{
    return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) || (code >= 3000 && code <= 4999);
}

bool nw_ws_ping_waits(nw_ws_ping *ping, uint64_t delivered, double now)
{
    bool waits = delivered < ping->end;
    if (waits && delivered > ping->delivered)
        ping->moved = now;
    ping->delivered = delivered;
    return waits;
}

bool nw_ws_reserve(uint8_t **buf, size_t *buf_size, size_t size)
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
