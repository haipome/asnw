/*
 * WebSocket server (RFC 6455) on top of nw_svr.
 */

# ifndef _NW_WS_SVR_H_
# define _NW_WS_SVR_H_

# include <stdint.h>
# include <stddef.h>
# include <stdbool.h>

# include "nw_buf.h"
# include "nw_svr.h"
# include "nw_hub.h"
# include "nw_timer.h"
# include "nw_http.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * nw_ws_svr is a websocket server: clients connect to its tcp or unix
 * stream binds, upgrade with the usual http handshake, and from then on
 * both sides exchange messages.
 *
 * usage:
 *   fill a nw_ws_svr_cfg and a nw_ws_svr_type (memset them to 0 first),
 *   nw_ws_svr_create -> nw_ws_svr_start -> nw_loop_run
 *   messages arrive in on_message, send with nw_ws_send_text and friends
 *
 * see example/ws_server.c.
 *
 * the life of a connection
 *
 *   connect      nothing is called yet
 *   handshake    on_upgrade (optional): look at the request, accept or refuse
 *                on_open (optional): the connection is a websocket now
 *   messages     on_message, any number of times
 *   close        on_close (optional), only after on_open: the two come in pairs
 *
 * a port serves websocket only. a request that is not a valid upgrade gets
 * an http error (400, 403, 426) and the connection is closed.
 *
 * reading is zero copy
 *
 * a message that arrives in one frame - nearly all of them - is handed to
 * on_message where it lies in the read buffer, unmasked in place. only a
 * message split into several frames is put together in a buffer of its
 * own. either way the data is '\0' terminated and only valid during
 * on_message.
 *
 * sending later
 *
 * to push to a client outside of a callback for that client, keep ses->id
 * and use the _id functions; they do nothing if the client is gone. see the
 * session lifetime note in nw_svr.h.
 *
 * several threads
 *
 * with thread_count in the cfg the server runs on a nw_hub: the thread
 * that creates it only accepts, and every connection lives on one of
 * thread_count worker threads, where all its callbacks are called. see
 * nw_hub.h for what that means for your own data.
 *
 * each worker has a nw_ws_svr of its own, which is what nw_ws_svr_of
 * returns in a callback; its raw_svr holds the connections of that thread
 * and its privdata is the one given to nw_ws_svr_create. everything that
 * takes a nw_ses is used as before, on the thread of that connection. the
 * functions that take a server and an id (the _id functions, the
 * broadcasts) may be called from any thread, with the server returned by
 * nw_ws_svr_create or with the one of any worker: they act at once for a
 * connection of the calling thread and are queued for the others.
 *
 * the thread that created the server has none of the connections. to
 * learn something about them it asks the workers with nw_hub_run, on the
 * hub field of the server, see nw_hub.h. in its on_job, on a worker,
 * nw_hub_svr(hub) is the raw_svr of that worker and
 * nw_hub_svr(hub)->privdata its nw_ws_svr. (the privdata of the hub
 * itself is the server nw_ws_svr_create returned, not yours.)
 *
 * to push a message to some of the connections only, those that
 * subscribed to it, call nw_hub_post on the hub field from any thread:
 * on_hub_post is then called once on every worker, which sends it to the
 * connections of its own thread that want it. see nw_hub_post in
 * nw_hub.h.
 *
 * these two are all the hub field is for. never call nw_hub_send or
 * nw_hub_broadcast on it: they carry the frames of this module between the
 * threads, and what they bring is taken for one without a check. bytes of
 * your own would be read as a frame, past their end too, and can overwrite
 * the stack. the _raw forms send them without a frame around, which no
 * client understands. to send there are the _id functions and the
 * broadcasts below.
 *
 * compression
 *
 * with deflate set in the cfg, a client that offers permessage-deflate
 * (RFC 7692; browsers do) gets it, the others go on as before. whether a
 * message is compressed is decided for each message: a bit in its first
 * frame says so. the server answers that neither side builds a message on
 * the ones before it (no context takeover, in both directions): so a
 * connection keeps no compression state, and a broadcast is compressed
 * once for all. compressed messages are decompressed before on_message,
 * which never sees the difference; max_message_size holds for the result.
 *
 * what is sent is compressed by the library when it is deflate_min_size
 * bytes or more and gets smaller by it. with deflate_min_size 0 the
 * library never compresses on its own: the application compresses what it
 * wants, where it wants (in a nw_job, in a service of its own), with
 * nw_ws_deflate or the same zlib settings, and sends that with
 * nw_ws_send_deflated and friends.
 *
 * what is the application's part
 *
 *   - checking that a text message is valid UTF-8, as RFC 6455 asks: the
 *     library passes text on as it is, the application checks it as it
 *     reads it anyway (a JSON parser does) and fails the connection with
 *     NW_WS_CLOSE_INVALID_DATA (1007) when it is not. the two together
 *     are the endpoint the RFC speaks of
 *
 * what is not supported
 *
 *   - TLS (wss): put a reverse proxy in front
 *   - compression that takes over the context of the messages before:
 *     the server always answers that neither side does
 *   - messages bigger than max_message_size: the connection is closed with
 *     code 1009
 *   - plain http requests on the same port
 */

typedef struct nw_ws_svr nw_ws_svr;

/* seconds that nw_ws_svr_shutdown leaves for the last messages, and for the
 * clients to answer its close frame */
# define NW_WS_SHUTDOWN_TIMEOUT 1.0

typedef struct nw_ws_svr_cfg {
    /* number of entries in binds, at least 1 */
    uint32_t bind_count;
    /* the addresses to listen on, all SOCK_STREAM (tcp or unix stream) */
    nw_svr_bind *binds;
    /* max size of a message in bytes, whether it comes in one frame or in
     * several. it is also the size of the read buffer of a connection.
     * 0 for the default, 64K. at most 1G */
    uint32_t max_message_size;
    /* max number of bufs (of about max_message_size bytes) of outgoing data
     * waiting on a connection, 0 for no limit. a client that reads too
     * slowly to stay under the limit is disconnected. see nw_svr_cfg */
    uint32_t buf_limit;
    /* kernel receive and send buffer size of each connection (SO_RCVBUF,
     * SO_SNDBUF), 0 to keep the system default. see nw_svr_cfg */
    uint32_t read_mem;
    uint32_t write_mem;
    /* several servers, e.g. one per process, may listen on the same port
     * if all of them set this (SO_REUSEPORT). see nw_svr_cfg */
    bool reuse_port;
    /* behind a load balancer that speaks the PROXY protocol: a connection
     * opens once its header has come, with the address of the client in
     * ses->peer_addr. see "behind a load balancer" in nw_svr.h */
    bool proxy_protocol;
    /* seconds a connection may stay silent before it is closed. anything
     * the client sends counts, including the pong to our ping.
     * 0 for the default, 60 */
    double idle_timeout;
    /* send a ping to a connection that has been silent for this many
     * seconds, so that a live client answers and is not timed out. use a
     * value well below idle_timeout. 0 to send no pings: clients
     * then have to send something by themselves often enough */
    double ping_interval;
    /* optional
     *
     * the subprotocol this server speaks. a client that offers a list of
     * subprotocols is accepted only if this one is in it, and gets it
     * confirmed. a client that offers none is accepted as it is. copied */
    const char *protocol;
    /* optional
     *
     * the origin to accept, to keep pages of other sites from connecting
     * with a user's cookies. give a host name: "example.com" accepts the
     * origins example.com and anything ending in .example.com, on any
     * scheme and port. or give a full origin ("https://app.example.com"),
     * which has to match exactly. clients that send no Origin header are
     * refused. NULL accepts everybody. copied */
    const char *origin;
    /* optional
     *
     * 0: no threads, everything runs on the thread that calls nw_loop_run.
     * 1 and more: that many worker threads, see "several threads" above */
    uint32_t thread_count;
    /* with threads: max bytes that may wait for one worker thread, see
     * nw_hub_cfg. 0 means no limit */
    size_t queue_limit;
    /* optional, see "compression" above
     *
     * accept permessage-deflate from the clients that offer it. false, the
     * default: the offer is declined, and clients send and get everything
     * plain */
    bool deflate;
    /* the zlib level of what the library compresses, 1 (fastest) .. 9
     * (smallest), 0 for the default of zlib (6) */
    int deflate_level;
    /* messages of this many bytes or more are compressed when sent to a
     * client that agreed to it. 0: the library compresses nothing by
     * itself, only nw_ws_send_deflated and friends send compressed
     * messages. small messages hardly get smaller: some hundred bytes is a
     * reasonable value */
    uint32_t deflate_min_size;
} nw_ws_svr_cfg;

typedef struct nw_ws_svr_type {
    /* optional
     *
     * called when a valid upgrade request arrives, before it is answered.
     * look at req (path, query, headers: a token, a cookie, the address a
     * proxy forwarded ...) and return 0 to accept the client, < 0 to
     * refuse it with 403.
     *
     * req is only valid during the call: copy what you need later into
     * your privdata (nw_ws_privdata works here). don't send from here, the
     * handshake is not answered yet; use on_open */
    int (*on_upgrade)(nw_ses *ses, nw_http_request *req);
    /* optional
     *
     * called when the handshake is done. the place to send a first message */
    void (*on_open)(nw_ses *ses);
    /* must
     *
     * called for every message. binary tells a binary message from a text
     * one. text is passed on as it is: checking that it is UTF-8 is the
     * application's part (see the top of this file). data[size] is '\0',
     * so a text message is a C string. data is only valid during the
     * call. the callback may send, and may close the connection */
    void (*on_message)(nw_ses *ses, bool binary, void *data, size_t size);
    /* optional
     *
     * called once when a connection is closed, whatever the reason, if
     * on_open was called for it (or would have been, when it is not set):
     * a connection whose 101 could not be sent gets neither.
     * nw_ws_privdata is still valid, and nw_ws_close_code says why. the
     * connection itself is already out of the server: sending to it
     * returns -1 and a broadcast does not include it, so "tell the others
     * that this one left" is simply a broadcast from here */
    void (*on_close)(nw_ses *ses);
    /* optional
     *
     * called when something goes wrong, msg says what, for your log */
    void (*on_error_msg)(nw_ses *ses, const char *msg);
    /* optional, if set on_privdata_free must be set too
     *
     * called during the handshake, before on_upgrade. the return value is
     * the per connection data of the application, see nw_ws_privdata. svr
     * is the nw_ws_svr. returning NULL refuses the client */
    void *(*on_privdata_alloc)(void *svr);
    /* optional
     *
     * called to free what on_privdata_alloc returned: after on_close, or
     * right away if on_upgrade refused the client */
    void (*on_privdata_free)(void *svr, void *privdata);
    /* optional, see nw_svr_type: the messages queued for a connection
     * have all been written to its socket. only called once the handshake
     * is done. nw_ses_pending, nw_ses_pause_read and nw_ses_resume_read
     * can be used on the connections of a websocket server as on any
     * other */
    void (*on_drain)(nw_ses *ses);
    /* optional, with threads only
     *
     * called on every worker thread before it gets any connection, to set
     * up what that thread needs (timers, a nw_job, clients ...). svr is
     * the server of that thread, index is 0 .. thread_count - 1.
     * return < 0 if that fails: nw_ws_svr_create then fails */
    int (*on_thread_start)(nw_ws_svr *svr, uint32_t index);
    /* optional, with threads only
     *
     * called on every worker thread before it ends, after its connections
     * were closed */
    void (*on_thread_stop)(nw_ws_svr *svr, uint32_t index);
    /* optional, with threads only
     *
     * called once on every worker thread for what nw_hub_post (on the hub
     * field of the server) brings, see on_post in nw_hub_type. svr is the
     * server of that thread, index as in on_thread_start. a message
     * compressed once beforehand (nw_ws_deflate) goes to each connection
     * with nw_ws_send_deflated */
    void (*on_hub_post)(nw_ws_svr *svr, uint32_t index, const void *data, size_t size);
    /* optional, with proxy_protocol in the cfg: is the peer of a new
     * connection (ses->peer_addr, the address of the socket) a proxy to be
     * believed. see proxy_trusted in nw_svr_type */
    bool (*proxy_trusted)(nw_ses *ses);
} nw_ws_svr_type;

/* the fields are for reading only */
struct nw_ws_svr {
    /* the nw_svr underneath: raw_svr->ses_count, nw_svr_next ... note that
     * it also holds the connections that have not finished the handshake.
     * with threads: the connections of this thread; in the server returned
     * by nw_ws_svr_create, the one that accepts, which has none */
    nw_svr *raw_svr;
    nw_ws_svr_type type;
    /* the privdata given to nw_ws_svr_create */
    void *privdata;
    uint32_t max_message_size;
    double idle_timeout;
    double ping_interval;
    bool deflate;
    int deflate_level;
    uint32_t deflate_min_size;
    char *protocol;
    char *origin;
    nw_cache *conn_cache;
    /* see nw_ws_svr_shutdown. the timer closes what is still open */
    bool shutting_down;
    nw_timer shutdown_timer;
    /* with threads: the hub, NULL otherwise. for nw_hub_run and
     * nw_hub_post only, never to send with: see "several threads" */
    nw_hub *hub;
    /* in the server of a worker thread: the one nw_ws_svr_create returned */
    struct nw_ws_svr *front;
    /* internal, only valid during nw_ws_svr_create */
    nw_ws_svr_cfg *creating_cfg;
};

/* create a server. cfg and type are copied. with threads the worker
 * threads are started here and the calling thread becomes the one that
 * accepts: it calls the next three functions and runs nw_loop_run.
 * return NULL if on_message is missing, on_privdata_alloc is set without
 * on_privdata_free, a bind is not SOCK_STREAM, or the nw_svr (or nw_hub)
 * underneath can't be created */
nw_ws_svr *nw_ws_svr_create(nw_ws_svr_cfg *cfg, nw_ws_svr_type *type, void *privdata);

/* bind and start accepting. return 0 or -1, see nw_svr_start */
int nw_ws_svr_start(nw_ws_svr *svr);

/* stop accepting new connections. existing ones are served on */
int nw_ws_svr_stop(nw_ws_svr *svr);

/*
 * the end of the server, told to its clients: for a program that is asked to
 * exit. released without it, they see a connection that broke (1006), as
 * when the network fails.
 *
 *   - its ports are closed: who connects is refused, and a proxy goes on to
 *     another server at once
 *   - every connection gets a close frame with NW_WS_CLOSE_GOING_AWAY, after
 *     the messages that were sent to it before, and is closed once the
 *     client has answered. nothing can be sent to it any more, and what it
 *     still sends is ignored
 *   - one that has not finished the handshake is closed without a word
 *   - what is open after NW_WS_SHUTDOWN_TIMEOUT seconds is closed then
 *
 * returns at once, the rest happens in the loop: let it run for as long,
 * then release the server.
 *
 *   static void on_term(int signum, void *privdata)
 *   {
 *       nw_ws_svr_shutdown(svr);
 *       nw_loop_break_later(NW_WS_SHUTDOWN_TIMEOUT);
 *   }
 *
 * all the clients are told at the same time: tell those who write them to
 * wait for a moment, at random, before they connect again. return 0, also
 * if it was called before, or -1 if memory runs out.
 */
int nw_ws_svr_shutdown(nw_ws_svr *svr);

/* close every connection (on_close is called for each) and free the
 * server; with threads, also end the worker threads. don't call it from
 * a callback of this server */
void nw_ws_svr_release(nw_ws_svr *svr);

/* the server a session belongs to, for use in the callbacks */
nw_ws_svr *nw_ws_svr_of(nw_ses *ses);

/* what on_privdata_alloc returned for this connection, NULL if that
 * callback is not set. note: ses->privdata belongs to nw_ws_svr */
void *nw_ws_privdata(nw_ses *ses);

/*
 * send a message to a connection.
 *
 * a text message is a C string, which ends at its first '\0': text with a
 * '\0' in it (valid UTF-8, but not in JSON) goes as binary. the text is
 * sent as it is, it should be UTF-8.
 *
 * return 0 if it was sent or queued. return -1 if the connection has not
 * finished the handshake, is being closed, or sending failed (the send
 * buffer limit was reached, the socket broke): the connection is closed
 * then, once the running callback has returned, see nw_ses_send.
 */
int nw_ws_send_text(nw_ses *ses, const char *message);
int nw_ws_send_binary(nw_ses *ses, const void *data, size_t size);

/* the same for a connection known by its id (ses->id), for sending from
 * anywhere. return -1 as well if that connection is gone.
 * with threads, for a connection of another thread: the message is copied
 * and queued; 0 then means queued (if the connection is gone when its
 * thread gets to it, the message is dropped), -1 that it could not be */
int nw_ws_send_text_id(nw_ws_svr *svr, uint64_t id, const char *message);
int nw_ws_send_binary_id(nw_ws_svr *svr, uint64_t id, const void *data, size_t size);

/* send a message to every connection that finished the handshake, the
 * frame being built once. a connection that can't take it is closed, the
 * others still get it. with threads it goes to the connections of all
 * threads, and may be called from any thread. return 0, or -1 if memory
 * ran out or some thread could not be reached (the others still get it) */
int nw_ws_broadcast_text(nw_ws_svr *svr, const char *message);
int nw_ws_broadcast_binary(nw_ws_svr *svr, const void *data, size_t size);

/*
 * compression done by the application, see "compression" above.
 *
 * nw_ws_deflated: did this connection agree to compression.
 *
 * nw_ws_deflate: compress a message as the extension wants it (raw
 * DEFLATE, a window of 15 bits, sync flushed, the final 00 00 ff ff left
 * out). level as deflate_level in the cfg. it may be called on any
 * thread, the server is not needed. return a block of *deflated_size
 * bytes that the caller frees, NULL if compressing failed.
 *
 * nw_ws_send_deflated and friends: send a message compressed beforehand,
 * with its plain form. a connection that agreed to compression gets the
 * compressed one, the others the plain one, so a sender needs not know
 * which it is. either may be NULL: a connection that can take neither is
 * skipped (-1 for one connection). a client that asked for a window under
 * 15 bits gets the plain one. plain is a message of plain_size bytes,
 * text or binary, and needs no '\0'. otherwise as nw_ws_send_text,
 * nw_ws_send_text_id and nw_ws_broadcast_text.
 */
bool nw_ws_deflated(nw_ses *ses);
void *nw_ws_deflate(const void *data, size_t size, int level, size_t *deflated_size);
int nw_ws_send_deflated(nw_ses *ses, bool binary, const void *plain, size_t plain_size,
        const void *deflated, size_t deflated_size);
int nw_ws_send_deflated_id(nw_ws_svr *svr, uint64_t id, bool binary, const void *plain, size_t plain_size,
        const void *deflated, size_t deflated_size);
int nw_ws_broadcast_deflated(nw_ws_svr *svr, bool binary, const void *plain, size_t plain_size,
        const void *deflated, size_t deflated_size);

/*
 * close a connection the websocket way: a close frame with code (one of
 * NW_WS_CLOSE_...) and an optional reason (NULL for none, at most 123
 * bytes are sent) goes out, then the connection is closed once the client
 * has answered or after a short wait. on_close is called when it is
 * actually closed, never from inside this call. a connection that has not
 * finished the handshake is closed at once.
 */
void nw_ws_close(nw_ses *ses, uint16_t code, const char *reason);

/* the same by id. nothing happens if the connection is gone. return 0, or
 * -1 if, with threads, the request could not be queued */
int nw_ws_close_id(nw_ws_svr *svr, uint64_t id, uint16_t code, const char *reason);

/*
 * why a connection is closed, for on_close: the code of the close frame that
 * came first, the client's or ours.
 *
 *   NW_WS_CLOSE_NO_STATUS   the client sent one without a code
 *   NW_WS_CLOSE_ABNORMAL    the connection ended without one: the client or
 *                           the network is gone, a proxy cut it, or it was
 *                           closed here because it takes too little of what
 *                           is sent to it
 *
 * what this end closes by itself is told to on_error_msg too, with the
 * reason. 0 before on_close, unless a close frame has gone or come.
 */
int nw_ws_close_code(nw_ses *ses);

# ifdef __cplusplus
}
# endif

# endif
