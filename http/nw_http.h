/*
 * HTTP and WebSocket without the network: what more than one module of this
 * directory needs. it needs nothing but libc itself.
 */

# ifndef _NW_HTTP_H_
# define _NW_HTTP_H_

# include <stdint.h>
# include <stddef.h>
# include <stdbool.h>

# ifdef __cplusplus
extern "C" {
# endif

/*
 * a program does not include this header itself, those of nw_http_svr,
 * nw_ws_svr and nw_ws_clt do. from here it uses the request and the
 * response, their helpers, and the close codes of WebSocket.
 *
 * nothing here keeps a state of its own: every function may be called on any
 * thread.
 */

/* a header. in a request both are '\0' terminated strings that lie in
 * the read buffer of the connection */
typedef struct nw_http_header {
    char *name;
    char *value;
} nw_http_header;

/* a request or a response can carry this many headers */
# define NW_HTTP_MAX_HEADERS 64

typedef struct nw_http_request {
    /* as sent: GET, POST ... (case sensitive) */
    char *method;
    /* the part of the target before '?', percent decoded. it is NOT
     * normalized: check for ".." yourself before mapping it to a file */
    char *path;
    /* the part after '?', as sent (see nw_http_url_decode). empty if none */
    char *query;
    /* 1 for HTTP/1.1, 0 for HTTP/1.0 */
    int version_minor;
    /* does the client want the connection kept open after the response */
    bool keep_alive;
    /* the headers in the order they were sent, see nw_http_get_header */
    uint32_t header_count;
    nw_http_header headers[NW_HTTP_MAX_HEADERS];
    /* the body, already de-chunked. NOT '\0' terminated, use body_size.
     * body_size is 0 if there is none */
    void *body;
    size_t body_size;
} nw_http_request;

typedef struct nw_http_response {
    /* 200, 404 ... */
    int status;
    /* the text after the status code, NULL for the standard one */
    const char *reason;
    /* set to close the connection after this response even if the client
     * asked for keep-alive */
    bool close;
    /* your headers, see nw_http_add_header. Content-Length, Connection and
     * Date are added for you (a Date of your own replaces the automatic
     * one; Content-Length, Connection and Transfer-Encoding of your own
     * are ignored) */
    uint32_t header_count;
    nw_http_header headers[NW_HTTP_MAX_HEADERS];
    /* the body, may be NULL when body_size is 0 */
    const void *body;
    size_t body_size;
} nw_http_response;

/*
 * request helpers
 */

/* the value of a header, by name, case insensitive. NULL if the request
 * does not have it. if it was sent several times this is the first one,
 * walk req->headers with nw_http_header_is to get them all */
char *nw_http_get_header(nw_http_request *req, const char *name);

/* is this header called `name`, case insensitive */
bool nw_http_header_is(nw_http_header *header, const char *name);

/* is token in a header value that is a list ("keep-alive, Upgrade"), case
 * insensitive */
bool nw_http_has_token(const char *value, const char *token);

/* percent decode size bytes of data in place ("%41" -> "A"; with plus_as_space
 * also "+" -> " ", as in query strings and form bodies). the result is
 * '\0' terminated if it got shorter. return the new length, or -1 if data
 * holds a broken escape */
int nw_http_url_decode(char *data, size_t size, bool plus_as_space);

/*
 * parse one complete request (head and body) of `size` bytes, in place.
 * return 0 and fill req, whose strings point into data; or the status code
 * the request deserves: 400, 431 (more than NW_HTTP_MAX_HEADERS headers),
 * 501 (a transfer encoding other than chunked), 505 (not HTTP/1.x)
 */
int nw_http_parse_request(char *data, size_t size, nw_http_request *req);

/*
 * response helpers
 */

/* add a header to a response. name and value are NOT copied: they have to
 * stay valid until the response is sent. return 0, or -1 if the response
 * is full */
int nw_http_add_header(nw_http_response *rsp, const char *name, const char *value);

/* the standard text of a status code: 404 -> "Not Found" */
const char *nw_http_status_text(int status);

/*
 * requests from a stream
 *
 * for a server whose data comes in pieces. nw_http_frame_request finds out
 * where the request at the front ends, each time more has arrived, and
 * nw_http_frame_parse cuts it up once all of it is there.
 */

/* how far a request was looked at, so that no byte is looked at twice.
 * memset it to 0 before each request */
typedef struct nw_http_frame {
    /* bytes already searched for the end of the head */
    uint32_t scanned;
    /* size of the head including the empty line, 0 until it is complete */
    uint32_t head_size;
    /* chunked: offset of the next chunk size line; in the trailer, of the
     * trailer line being read */
    uint32_t chunk_pos;
    /* in the trailer: bytes already searched for the end of its line, 0
     * before the trailer */
    uint32_t trailer_scanned;
    /* size of the body: Content-Length, or the chunks seen so far */
    uint64_t body_size;
    bool chunked;
    bool expect_continue;
} nw_http_frame;

/*
 * data is all that has come of the request so far, max bytes; it is not
 * modified. limit is the biggest request that is acceptable.
 * return the size of the request if it is complete, 0 if more data is
 * needed, or -status if it has to be refused.
 */
int nw_http_frame_request(nw_http_frame *frame, const char *data, size_t max, size_t limit);

/* parse the complete request at data, in place. return 0 or a status, as
 * nw_http_parse_request does */
int nw_http_frame_parse(nw_http_frame *frame, char *data, nw_http_request *req);

/*
 * WebSocket (RFC 6455)
 */

/* close codes, for nw_ws_close and on_close */
# define NW_WS_CLOSE_NORMAL         1000
# define NW_WS_CLOSE_GOING_AWAY     1001
# define NW_WS_CLOSE_PROTOCOL_ERROR 1002
# define NW_WS_CLOSE_UNSUPPORTED    1003
# define NW_WS_CLOSE_INVALID_DATA   1007
# define NW_WS_CLOSE_POLICY         1008
# define NW_WS_CLOSE_TOO_BIG        1009
# define NW_WS_CLOSE_SERVER_ERROR   1011
/* these two are only told (by on_close of nw_ws_clt, and nw_ws_close_code),
 * never sent: a close frame without a code, and a connection that ended
 * without a close frame */
# define NW_WS_CLOSE_NO_STATUS      1005
# define NW_WS_CLOSE_ABNORMAL       1006

/* may a close frame carry this code (RFC 6455 7.4)? 1005, 1006 and 1015 are
 * for reporting only and never sent, 3000 .. 4999 are for libraries and
 * applications */
bool nw_ws_close_code_valid(int code);

/* the first byte of a frame: the last one of its message, and the opcode */
# define NW_WS_FIN                  0x80
# define NW_WS_OP_CONTINUATION      0x0
# define NW_WS_OP_TEXT              0x1
# define NW_WS_OP_BINARY            0x2
# define NW_WS_OP_CLOSE             0x8
# define NW_WS_OP_PING              0x9
# define NW_WS_OP_PONG              0xa
/* the first byte of a frame of a compressed message (permessage-deflate) */
# define NW_WS_RSV1                 0x40

/* the Sec-WebSocket-Accept that answers a Sec-WebSocket-Key, which has 24
 * characters. accept needs 29 bytes */
void nw_ws_accept_key(const char *key, char *accept);

/* a ping goes out behind what was sent before it. with a big message on its
 * way the peer can't answer it for as long as that takes to arrive, which is
 * no silence as long as more of it does. all 0 for a new connection */
typedef struct nw_ws_ping {
    /* the bytes of the connection up to the end of the last ping */
    uint64_t end;
    /* those the peer had got at the last look, and the time (of
     * nw_loop_monotonic) at which there were more of them than before, with
     * the ping still to come */
    uint64_t delivered;
    double moved;
} nw_ws_ping;

/* a look at it: delivered as nw_ses_delivered says. return true while the
 * peer has not got the last ping: another one is of no use */
bool nw_ws_ping_waits(nw_ws_ping *ping, uint64_t delivered, double now);

/* make *buf, of *buf_size bytes, hold size bytes or more, its content kept.
 * return false if there is no memory: it is then as it was */
bool nw_ws_reserve(uint8_t **buf, size_t *buf_size, size_t size);

/* out needs (size + 2) / 3 * 4 + 1 bytes, it is '\0' terminated */
void nw_http_base64_encode(const void *data, size_t size, char *out);

# ifdef __cplusplus
}
# endif

# endif
