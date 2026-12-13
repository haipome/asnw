/*
 * ut_rpc server, a nw_svr speaking rpc_pkg.
 */

# ifndef _UT_RPC_SVR_H_
# define _UT_RPC_SVR_H_

# include "ut_rpc.h"
# include "nw_svr.h"
# include "nw_hub.h"

/*
 * rpc_svr is a nw_svr that receives and sends rpc_pkg. it answers the
 * heartbeats of its clients and closes a connection that sent no
 * heartbeat for heartbeat_timeout seconds (see ut_rpc.h): other packets
 * don't count. it uses the deadline of nw_svr for that, so don't set a
 * deadline, an idle timeout or on_timeout of your own on its connections.
 *
 * in the callbacks, reach the rpc_svr with rpc_svr_of(ses), and what you
 * gave to rpc_svr_create with rpc_svr_of(ses)->privdata. reply with
 * rpc_send(ses, &pkg). ses->privdata is not used by rpc_svr and starts as
 * NULL. the session lifetime rules of nw_svr.h apply.
 *
 * with thread_count in the cfg the server runs on a nw_hub (see nw_hub.h): the
 * thread that created it accepts, every connection lives on one of
 * thread_count worker threads, and the callbacks run there, for different
 * connections at the same time. what they share is yours to lock, or to
 * hand to one thread (a nw_exe). rpc_send is as before, on the thread of
 * the connection; from any other thread, answer by id with rpc_svr_send.
 * stream and seqpacket binds only.
 */

typedef struct rpc_svr rpc_svr;

typedef struct rpc_svr_cfg {
    /* number of entries in binds, at least 1 */
    uint32_t bind_count;
    /* the addresses to listen on */
    nw_svr_bind *binds;
    /* must
     *
     * the biggest packet a connection may send, header and ext included:
     * one that announces more closes its connection. it is also the size
     * of the bufs of the server, of which a connection with unfinished
     * input holds one, so don't make it bigger than a packet has reason
     * to be. at least RPC_PKG_HEAD_SIZE. see nw_svr_cfg */
    uint32_t max_pkg_size;
    /* max number of bufs (of max_pkg_size bytes) of data waiting to
     * be sent on a connection, 0 for no limit. see nw_svr_cfg */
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
    /* optional
     *
     * seconds without a heartbeat after which a connection is closed: 0
     * for RPC_HEARTBEAT_TIMEOUT, else at least RPC_HEARTBEAT_MIN_TIMEOUT.
     * only heartbeats count, see ut_rpc.h. set on its own, it need not be
     * the one of the clients */
    double heartbeat_timeout;
    /* optional
     *
     * 0: no threads, everything runs on the thread that calls nw_loop_run.
     * 1 and more: that many worker threads, see above */
    uint32_t thread_count;
    /* with threads: max bytes that may wait for one worker thread, see
     * nw_hub_cfg. 0 means no limit */
    size_t queue_limit;
} rpc_svr_cfg;

typedef struct rpc_svr_type {
    /* must
     *
     * called for every packet received, except heartbeats. the header is
     * in host byte order; pkg, pkg->ext and pkg->body are only valid
     * during the call */
    void (*on_recv_pkg)(nw_ses *ses, rpc_pkg *pkg);
    /* optional, see nw_svr_type.on_open */
    void (*on_open)(nw_ses *ses);
    /* optional, see nw_svr_type.on_close */
    void (*on_close)(nw_ses *ses);
    /* optional, see nw_svr_type.on_error_msg
     *
     * called with what went wrong, on a connection or with the server
     * itself: the place to write your log, as nothing is reported
     * without it. a packet that is refused comes as "decode msg error: "
     * and what rpc_decode returned (-1 bad magic, -2 bigger than
     * max_pkg_size, -3 wrong checksum), a connection without heartbeat
     * as "heartbeat timeout". the connection is closed after it */
    void (*on_error_msg)(nw_ses *ses, const char *msg);
    /* optional, with threads only
     *
     * called on every worker thread before it gets any connection, to set
     * up what that thread needs (a rpc_clt, a nw_job, timers ...). index
     * is 0 .. thread_count - 1. it runs inside rpc_svr_create: svr->hub is
     * not set yet, and nothing can be sent. return < 0 if that fails:
     * rpc_svr_create then fails */
    int (*on_thread_start)(rpc_svr *svr, uint32_t index);
    /* optional, with threads only
     *
     * called on every worker thread before it ends, after its connections
     * were closed */
    void (*on_thread_stop)(rpc_svr *svr, uint32_t index);
    /* optional, with proxy_protocol in the cfg: is the peer of a new
     * connection (ses->peer_addr, the address of the socket) a proxy to be
     * believed. see proxy_trusted in nw_svr_type */
    bool (*proxy_trusted)(nw_ses *ses);
    /* optional: what rpc_hub_send brings for a connection, on the thread
     * of that connection, to be made into replies there (rpc_send). with
     * threads, the work of putting replies together is then done on the
     * workers and not on the thread that sends: a matching engine behind
     * the hub hands over its results as they are, the workers make the
     * packets. data is yours, of one kind or several told apart as you
     * like; it is only valid during the call. ses may be closed in it */
    void (*on_hub_send)(nw_ses *ses, const void *data, size_t size);
    /* optional, with threads only
     *
     * called once on every worker thread for what nw_hub_post (on
     * svr->hub) brings, see on_post in nw_hub_type: data for some of the
     * connections of that thread, which the worker finds in state of its
     * own and makes the packets for. svr is the server, index as in
     * on_thread_start */
    void (*on_hub_post)(rpc_svr *svr, uint32_t index, const void *data, size_t size);
} rpc_svr_type;

/* the fields are for reading only */
struct rpc_svr {
    /* without threads: the server. NULL with threads, where the nw_svr of
     * a connection is ses->svr */
    nw_svr *raw_svr;
    /* with threads: the hub. NULL otherwise */
    nw_hub *hub;
    /* the privdata given to rpc_svr_create */
    void *privdata;
    double heartbeat_timeout;
    void (*on_error_msg)(nw_ses *ses, const char *msg);
    void (*on_recv_pkg)(nw_ses *ses, rpc_pkg *pkg);
    void (*on_open)(nw_ses *ses);
    int (*on_thread_start)(rpc_svr *svr, uint32_t index);
    void (*on_thread_stop)(rpc_svr *svr, uint32_t index);
    void (*on_hub_send)(nw_ses *ses, const void *data, size_t size);
    void (*on_hub_post)(rpc_svr *svr, uint32_t index, const void *data, size_t size);
};

/* create a server. privdata is yours and is kept in svr->privdata.
 * return NULL if on_recv_pkg is missing, max_pkg_size is less than
 * RPC_PKG_HEAD_SIZE, heartbeat_timeout is not 0 and less than
 * RPC_HEARTBEAT_MIN_TIMEOUT, memory ran out, or nw_svr_create /
 * nw_hub_create fails */
rpc_svr *rpc_svr_create(rpc_svr_cfg *cfg, rpc_svr_type *type, void *privdata);
/* the rpc_svr of a connection, in any of its callbacks */
rpc_svr *rpc_svr_of(nw_ses *ses);
/* bind and start accepting. return 0 or -1, see nw_svr_start */
int rpc_svr_start(rpc_svr *svr);
/* stop accepting new connections, see nw_svr_stop */
int rpc_svr_stop(rpc_svr *svr);
/* close every connection and free the server */
void rpc_svr_release(rpc_svr *svr);
/* close a connection by id. without threads it is for the thread of the
 * server; with threads it may be called from any thread, and for a
 * connection of another thread it is queued. in a callback of the
 * connection it is closed at once. return 0, or -1 if the connection is
 * gone (without threads) or the close could not be queued (with) */
int rpc_svr_close(rpc_svr *svr, uint64_t id);
/* send a packet to a connection by its id (ses->id), see rpc_send for pkg.
 * with threads it may be called from any thread: the packet is put
 * together here and handed to the thread of the connection, and 0 means
 * that it is on its way there, not that the connection still exists.
 * without threads it is for the thread of the server only. return 0, or
 * -1 if the packet is too big, the connection is gone (where that can be
 * known), or there is no room to queue it (see nw_hub_send) */
int rpc_svr_send(rpc_svr *svr, uint64_t id, rpc_pkg *pkg);
/* the same for a packet that is put together already: data is size bytes
 * as they go over the wire, one whole packet or several, made with
 * rpc_pack or with rpc_pack_head in front of ext and body. nothing is
 * checked: bytes that are not whole packets break the connection for the
 * peer. threads and return value as for rpc_svr_send */
int rpc_svr_send_raw(rpc_svr *svr, uint64_t id, const void *data, size_t size);
/* hand data of yours to a connection by id, for on_hub_send to make
 * replies of on the thread of the connection. with threads it may be
 * called from any thread: data is copied and queued for the worker of the
 * connection, and 0 means that it is on its way there, not that the
 * connection still exists. without threads it is for the thread of the
 * server, and on_hub_send is called at once. return 0, or -1 if the
 * server has no on_hub_send, the connection is gone (where that can be
 * known), or there is no room to queue it */
int rpc_hub_send(rpc_svr *svr, uint64_t id, const void *data, size_t size);
/* send a packet to every connection of the server, see rpc_send for pkg.
 * it is put together once, and the same bytes go to every connection. a
 * connection that can't take it is closed (on_error_msg and on_close are
 * called, and may send or broadcast in turn), the others still get it.
 * datagram binds have no connections and get nothing. without threads it
 * is for the thread of the server; with threads it may be called from any
 * thread and goes to the connections of all of them. return 0, or -1 if
 * memory ran out or some thread could not be reached (queue_limit): the
 * others still get it */
int rpc_svr_broadcast(rpc_svr *svr, rpc_pkg *pkg);

# endif
