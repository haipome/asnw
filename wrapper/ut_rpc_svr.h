/*
 * Description: ut_rpc server, a nw_svr speaking rpc_pkg
 *     History: yang@haipo.me, 2016/03/29, create
 */

# ifndef _UT_RPC_SVR_H_
# define _UT_RPC_SVR_H_

# include "ut_rpc.h"
# include "nw_svr.h"
# include "nw_hub.h"

/*
 * rpc_svr is a nw_svr that receives and sends rpc_pkg. it answers the
 * heartbeats of its clients and closes connections that stay silent for
 * RPC_HEARTBEAT_TIMEOUT seconds (see ut_rpc.h), using the idle timeout of
 * nw_svr: anything a client sends counts, not only heartbeats.
 *
 * in the callbacks, reach the rpc_svr with ((nw_svr *)ses->svr)->privdata,
 * and reply with rpc_send(ses, &pkg). ses->privdata is not used by rpc_svr
 * and starts as NULL. the session lifetime rules of nw_svr.h apply.
 *
 * with a thread_count the server runs on a nw_hub (see nw_hub.h): the
 * thread that created it accepts, every connection lives on one of
 * thread_count worker threads, and the callbacks run there, for different
 * connections at the same time. what they share is yours to lock, or to
 * hand to one thread (a nw_exe). rpc_send is as before, on the thread of
 * the connection; from any other thread, answer by id with rpc_svr_send.
 * stream and seqpacket binds only.
 */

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
} rpc_svr_type;

/* the fields are for reading only */
typedef struct rpc_svr {
    /* without threads: the server. NULL with threads, where the nw_svr of
     * a connection is ses->svr */
    nw_svr *raw_svr;
    /* with threads: the hub. NULL otherwise */
    nw_hub *hub;
    void (*on_recv_pkg)(nw_ses *ses, rpc_pkg *pkg);
    void (*on_open)(nw_ses *ses);
} rpc_svr;

/* create a server from a nw_svr_cfg. cfg->max_pkg_size is overwritten with
 * RPC_MAX_PKG_SIZE and cfg->idle_timeout with RPC_HEARTBEAT_TIMEOUT.
 * thread_count is the number of worker threads, 0 for none at all: the
 * server then runs on the thread that created it, as a plain nw_svr.
 * return NULL if on_recv_pkg is missing or nw_svr_create / nw_hub_create
 * fails */
rpc_svr *rpc_svr_create(nw_svr_cfg *cfg, rpc_svr_type *type, uint32_t thread_count);
/* bind and start accepting. return 0 or -1, see nw_svr_start */
int rpc_svr_start(rpc_svr *svr);
/* stop accepting new connections, see nw_svr_stop */
int rpc_svr_stop(rpc_svr *svr);
/* close every connection and free the server */
void rpc_svr_release(rpc_svr *svr);
/* close one connection, see nw_svr_close. on the thread of the connection */
void rpc_svr_close(rpc_svr *svr, nw_ses *ses);
/* send a packet to a connection by its id (ses->id), see rpc_send for pkg.
 * with threads it may be called from any thread: the packet is put
 * together here and handed to the thread of the connection, and 0 means
 * that it is on its way there, not that the connection still exists.
 * without threads it is for the thread of the server only. return 0, or
 * -1 if the packet is too big, the connection is gone (where that can be
 * known), or there is no room to queue it (see nw_hub_send) */
int rpc_svr_send(rpc_svr *svr, uint64_t id, rpc_pkg *pkg);

# endif
