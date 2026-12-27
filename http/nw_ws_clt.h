/*
 * WebSocket client on the loop, on a nw_clt: connected again by itself, a
 * new handshake each time.
 */

# ifndef _NW_WS_CLT_H_
# define _NW_WS_CLT_H_

# include <stdint.h>
# include <stddef.h>
# include <stdbool.h>
# include <zlib.h>

# include "nw_clt.h"
# include "nw_timer.h"
# include "nw_http.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * a client keeps one connection to the server of its url, on the loop of the
 * thread that created it, where all of it happens. nw_clt makes the
 * connection, looks the host up with nw_dns, and connects again whenever it
 * is lost; on each connection the client does the opening handshake (RFC
 * 6455), then the messages go both ways.
 *
 *   on_open       the handshake is done: messages may be sent
 *   on_message    a message came, whole, the frames of a fragmented one
 *                 put together
 *   on_close      the connection is over, with the code and reason of the
 *                 server's close frame, or 1006 when none came. the client
 *                 connects again later, unless nw_ws_clt_stop was called
 *
 * on_open and on_close come in pairs: a connection whose handshake failed
 * has neither, only on_error.
 *
 * the client masks what it sends, with keys from getrandom, as the RFC
 * asks of a client. it pings the server every ping_interval; a connection
 * that has said nothing at all for ping_interval + timeout is taken as lost,
 * but not while a ping waits behind a big message that the server goes on
 * taking.
 * with deflate, it offers permessage-deflate, each message compressed on its
 * own (client_no_context_takeover; it asks the server for the same, and
 * copes if the server does not agree).
 *
 * a connection the server breaks the protocol on (a masked frame, a reserved
 * bit, a message over max_message_size, a refused handshake) is dropped, said
 * through on_error, and tried again reconnect seconds later. once it is open
 * the server is told why, with a close frame of 1002, 1007 or 1009.
 *
 * what is not supported:
 *   - TLS itself. a wss:// url goes through a proxy that does it (stunnel
 *     or socat in client mode, listening for plain tcp and connecting to
 *     the server with TLS), given as proxy: the connection goes to the
 *     proxy, the handshake still names the host of the url, as the server
 *     wants. a wss:// url without a proxy is refused by nw_ws_clt_create,
 *     rather than sent in the clear
 *   - the checking of the UTF-8 of text messages, as with nw_ws_svr: the
 *     application does it as it reads them
 *   - an IPv6 address in the url: give a name
 */

typedef struct nw_ws_clt nw_ws_clt;

typedef struct nw_ws_clt_cfg {
    /* must: ws://host[:port][/path][?query], or wss:// with proxy */
    const char *url;
    /* optional: where to connect in place of the host of the url, as
     * nw_sock_addr_parse takes it ("tcp@127.0.0.1:9000", "stream@/run/tls.sock"):
     * a proxy that passes the bytes on, and does the TLS of a wss:// url. the
     * Host of the handshake stays the one of the url */
    const char *proxy;
    /* optional: more lines of the handshake request, "Name: value", NULL at
     * the end (Authorization, Origin, Cookie ...). copied */
    const char *const *headers;
    /* optional: the subprotocol to ask for. the server answers with it, or
     * with none (then on_open gets NULL); with another one the handshake
     * fails */
    const char *protocol;
    /* offer permessage-deflate */
    bool deflate;
    /* bytes of a message, sent or received, 0 for 1 MB, at most 1 GB. it is
     * the size of the read buffer as well */
    uint32_t max_message_size;
    /* seconds between pings, 0 for 30 */
    double ping_interval;
    /* seconds for the connect, for the handshake, for a close to be answered,
     * and beyond the ping interval for the server to say anything at all. 0
     * for 10 */
    double timeout;
    /* seconds before connecting again, however the connection ended or the
     * attempt failed, 0 for 1 */
    double reconnect;
} nw_ws_clt_cfg;

/* the privdata given to nw_ws_clt_create is ws->privdata in the callbacks */
typedef struct nw_ws_clt_type {
    /* optional: the handshake is done, messages may be sent. protocol is the
     * subprotocol the server chose, or NULL */
    void (*on_open)(nw_ws_clt *ws, const char *protocol);
    /* must: data is only valid during the call; a text message is '\0'
     * terminated too */
    void (*on_message)(nw_ws_clt *ws, bool binary, const void *data, size_t size);
    /* optional: the connection that on_open told of is over: messages can't
     * be sent until the next on_open */
    void (*on_close)(nw_ws_clt *ws, int code, const char *reason);
    /* optional: what went wrong, for the log: a server that can't be reached,
     * a handshake refused, the protocol broken, no answer in time */
    void (*on_error)(nw_ws_clt *ws, const char *message);
} nw_ws_clt_type;

/* the fields are for reading only */
struct nw_ws_clt {
    /* for the user */

    /* the one given to nw_ws_clt_create */
    void *privdata;
    nw_ws_clt_cfg cfg;
    nw_ws_clt_type type;
    /* what the url gave */
    struct {
        char *host;
        char *path;
        int port;
        /* wss://: the TLS is the proxy's */
        bool tls;
    } url;
    int state;
    /* the subprotocol the server chose, or NULL */
    char *chosen;

    /* the rest is internal, grouped by what it is for */

    nw_clt *clt;
    /* what the opening handshake asks for and waits for */
    struct {
        char *protocol;
        char **headers;
        char accept[32];
    } handshake;
    /* starting, stopping, and how each connection is going */
    struct {
        /* nw_ws_clt_stop: stay closed */
        bool stopped;
        /* on_close is running; and nw_ws_clt_start was called from it */
        bool in_close;
        bool started_in_close;
        /* on_open was called for this connection */
        bool opened;
        /* the handshake, a close to be answered, or when to connect again */
        nw_timer timer;
        nw_timer ping_timer;
        nw_ws_ping ping;
    } life;
    /* permessage-deflate */
    struct {
        /* agreed on in the handshake */
        bool agreed;
        /* the server compresses each message on its own */
        bool server_no_takeover;
        bool inflater_ready;
        bool deflater_ready;
        z_stream inflater;
        z_stream deflater;
    } deflate;
    /* what comes from the server */
    struct {
        /* what decode_pkg found wrong, for on_recv_pkg to act on */
        char error[96];
        /* and the code of the close frame that tells the server */
        int error_code;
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
    } recv;
    /* where frames are put together to be sent */
    struct {
        uint8_t *out;
        size_t out_cap;
        uint8_t *deflated;
        size_t deflated_cap;
        /* bytes for masks and keys, from getrandom, a pool at a time */
        uint8_t random[256];
        size_t random_left;
    } send;
    /* the close frame of the server */
    struct {
        int code;
        char reason[128];
    } close;
};

/* return NULL if the url is not ws://, a must callback is missing, or memory
 * runs out. cfg, its strings and type are copied. nothing is connected yet */
nw_ws_clt *nw_ws_clt_create(nw_ws_clt_cfg *cfg, nw_ws_clt_type *type, void *privdata);

/* start connecting, or start again after nw_ws_clt_stop. return 0, or -1.
 * no callback is called from inside it, but for one: a connection that is
 * open ends first, and on_close is called for it */
int nw_ws_clt_start(nw_ws_clt *ws);

/* close and stay closed: a close frame (1000) to an open connection, which is
 * then closed when the server answers, or after timeout; on_close comes
 * then. may be called from a callback */
void nw_ws_clt_stop(nw_ws_clt *ws);

/* send a message, compressed if deflate was agreed on and it is worth it.
 * return 0 if it was sent or queued. return -1 if the connection is not
 * open (between on_open and on_close), the message is bigger than
 * max_message_size, memory ran out, or sending failed (the socket broke):
 * the connection is over in the last case, and on_close is called once the
 * running callback has returned, see nw_ses_send */
int nw_ws_clt_send_text(nw_ws_clt *ws, const char *text);
int nw_ws_clt_send_binary(nw_ws_clt *ws, const void *data, size_t size);

/* close at once, without on_close, and free the client. not from a callback
 * of it */
void nw_ws_clt_release(nw_ws_clt *ws);

# ifdef __cplusplus
}
# endif

# endif
