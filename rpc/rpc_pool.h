/*
 * rpc pool: requests to a service, each told its reply, on a few rpc_clt.
 */

# ifndef _RPC_POOL_H_
# define _RPC_POOL_H_

# include "rpc_clt.h"
# include "nw_state.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * a pool is a few connections to one service, each a rpc_clt with the same
 * list of servers. rpc_pool_call sends a request, and its callback is told
 * the reply, or that none came:
 *
 *   rpc_pool_create      connects, in the background: until a connection is
 *                        up, rpc_pool_call returns -1
 *   rpc_pool_call        a request, and a callback for its reply
 *   rpc_pool_release     the end; every request without a reply is told so
 *
 * whether a request was done:
 *
 *   rpc_pool_call returns -1    it was not, and may be sent again. nothing
 *                               waits for a connection: a request that can't
 *                               go now is refused now
 *   RPC_POOL_OK                 the server replied: pkg->result says how it
 *                               went, which is between you and the server
 *   any other status            it was sent, and nobody knows. the pool never
 *                               sends it again by itself: to place an order
 *                               twice is worse than to say that it failed
 *
 * the server replies with a packet of RPC_PKG_TYPE_REPLY and the sequence of
 * the request, on the connection the request came on, in any order. a reply
 * that comes after the timeout is dropped, and the connection goes on: one
 * whose server is gone is found by the heartbeats of rpc_clt. other packets,
 * a push among them, are dropped too: for those use a rpc_clt, as every
 * connection of a pool would get them.
 *
 * key says which connection: 0 for each in turn. requests with the same key,
 * the id of a user say, go on the same connection and so reach the server
 * in the order they were sent: an order, then its cancel. while that
 * connection is down they go on the next one, and around the change of
 * connection the order is not kept.
 *
 * a pool belongs to the thread that created it: its calls and callbacks are
 * on the loop of that thread. with a nw_hub, every worker creates a pool of
 * its own in on_thread_start. a server with threads gives its connections
 * to them in turn, so all the pools together should have as many
 * connections as the server has threads, or more.
 */

typedef struct rpc_pool rpc_pool;

typedef enum rpc_pool_status {
    /* the server replied */
    RPC_POOL_OK,
    /* no reply within timeout */
    RPC_POOL_TIMEOUT,
    /* the connection broke before the reply */
    RPC_POOL_CONN_LOST,
    /* the pool is being released */
    RPC_POOL_SHUTDOWN,
} rpc_pool_status;

typedef struct rpc_pool_reply {
    rpc_pool_status status;
    /* with RPC_POOL_OK the reply, NULL otherwise. see on_recv_pkg of
     * rpc_clt_type */
    rpc_pkg *pkg;
    /* what went wrong, "" with RPC_POOL_OK */
    const char *message;
} rpc_pool_reply;

/* the reply and all it points to are only valid during the call. it may
 * call rpc_pool_call, not rpc_pool_release */
typedef void (*rpc_pool_callback)(rpc_pool_reply *reply, void *privdata);

typedef struct rpc_pool_cfg {
    /* must: the service, as for rpc_clt_create. copied */
    rpc_clt_cfg clt;
    /* connections, 0 for 1 */
    uint32_t size;
    /* requests without a reply yet, 0 for 100000. beyond it rpc_pool_call
     * returns -1 */
    uint32_t max_pending;
    /* seconds a reply may take, 0 for 5 */
    double timeout;
    /* optional: what went wrong with a connection, see on_error_msg of
     * rpc_clt_type, for the log. nothing is reported otherwise */
    void (*on_error)(rpc_pool *pool, const char *message);
    /* optional: a connection is up, or up again; ses->peer_addr is the
     * server. for the log: one that could not be made is on_error's. it may
     * call rpc_pool_call */
    void (*on_connect)(rpc_pool *pool, nw_ses *ses);
    /* optional: a connection is over, with requests on it or not: once for
     * every on_connect, but not for what rpc_pool_release closes. it is
     * called before the callbacks of the requests that were on it. it may
     * call rpc_pool_call, for the other connections. neither is called for a
     * service on udp or unix datagrams, which has no connections */
    void (*on_close)(rpc_pool *pool, nw_ses *ses);
    /* optional: every request when it ends, with its command, how it ended
     * and the seconds it took: for the log of slow or failed requests, or for
     * counts of your own. called before the callback */
    void (*on_done)(rpc_pool *pool, uint32_t command, rpc_pool_status status, double seconds);
} rpc_pool_cfg;

/* how it stands now: counts over time are on_done's */
typedef struct rpc_pool_stats {
    uint32_t size;
    /* connected */
    uint32_t up;
    /* requests without a reply yet */
    uint32_t pending;
} rpc_pool_stats;

/* a connection, and a request that waits for its reply, inside the pool */
struct rpc_pool_conn;

/* the fields are for reading only */
struct rpc_pool {
    /* for the user */
    /* cfg.clt.name, a copy: the name of the service */
    char *name;
    /* with the defaults filled in. of cfg.clt only the numbers: its name and
     * addrs are NULL */
    rpc_pool_cfg cfg;

    /* the rest is internal */
    /* cfg.size of them */
    struct rpc_pool_conn *conns;
    /* the connection whose turn it is, for key 0 */
    uint32_t next;
    /* the requests without a reply: the id of an entry is the sequence of
     * its request */
    nw_state *pending;
    bool releasing;
};

/* create the pool and start connecting. cfg is copied. return NULL if
 * rpc_clt_create refuses cfg->clt, or memory runs out */
rpc_pool *rpc_pool_create(rpc_pool_cfg *cfg);

/* send a request. set command (not 0), req_id, ext, ext_size, body and
 * body_size of pkg as for rpc_send (memset it to 0 first): pkg_type and
 * sequence are the pool's, and pkg is not modified. callback is called once,
 * on this thread, never inside this call. return 0, or -1 if the request was
 * not sent: no connection is up, too many are pending, the send failed or
 * memory ran out. callback is then not called */
int rpc_pool_call(rpc_pool *pool, uint64_t key, rpc_pkg *pkg, rpc_pool_callback callback, void *privdata);

void rpc_pool_get_stats(rpc_pool *pool, rpc_pool_stats *stats);

/* close the connections and free the pool. every request without a reply
 * is told RPC_POOL_SHUTDOWN. not from a callback of the pool */
void rpc_pool_release(rpc_pool *pool);

# ifdef __cplusplus
}
# endif

# endif
