/*
 * rpc client, a nw_clt speaking rpc_pkg.
 */

# ifndef _RPC_CLT_H_
# define _RPC_CLT_H_

# include "rpc_pkg.h"
# include "nw_clt.h"
# include "nw_timer.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * rpc_clt keeps a connection to one of several equivalent servers, the
 * way a nw_clt does (see nw_clt.h): they have their turn one after the
 * other, in a random order, each may be an address or the name of a host,
 * and the client waits reconnect_timeout only when all of them have failed.
 * many clients with the same list thus spread over the servers. heartbeats
 * are sent automatically (see rpc_pkg.h), and a server that does not
 * answer them within heartbeat_timeout is left for the next one: other
 * packets from it don't count.
 *
 * in the callbacks rpc_clt_of(ses) is the rpc_clt, and what you gave to
 * rpc_clt_create is its privdata: rpc_clt_of(ses)->privdata.
 */

typedef struct rpc_clt_cfg {
    /* must: a name for the peer, for your logs. copied */
    const char *name;
    /* number of entries in addrs, at least 1 */
    uint32_t addr_count;
    /* the servers, addresses or names, as nw_sock_addr_parse gives them,
     * all of the same sock_type. copied */
    nw_addr *addrs;
    /* SOCK_STREAM, SOCK_DGRAM or SOCK_SEQPACKET */
    int sock_type;
    /* must
     *
     * the biggest packet the server may send, header and ext included:
     * one that announces more ends the connection. at least
     * RPC_PKG_HEAD_SIZE. see nw_clt_cfg */
    uint32_t max_pkg_size;
    /* max number of bufs (of max_pkg_size bytes) of data waiting to be
     * sent to the server, 0 for no limit. a send that goes beyond it
     * fails and the connection is given up, as one that was lost: the
     * server does not keep up. see nw_clt_cfg */
    uint32_t buf_limit;
    /* see nw_clt_cfg */
    uint32_t read_mem;
    uint32_t write_mem;
    double reconnect_timeout;
    /* optional
     *
     * seconds without an answer to a heartbeat after which the client
     * gives up a connection and goes on to its next server: 0 for
     * RPC_HEARTBEAT_TIMEOUT, else at least RPC_HEARTBEAT_MIN_TIMEOUT.
     * only answers to heartbeats count, see rpc_pkg.h. set on its own, it
     * need not be the one of the server */
    double heartbeat_timeout;
} rpc_clt_cfg;

typedef struct rpc_clt_type {
    /* must
     *
     * called for every packet received, except heartbeats. the header is
     * in host byte order; pkg, pkg->ext and pkg->body are only valid
     * during the call */
    void (*on_recv_pkg)(nw_ses *ses, rpc_pkg *pkg);
    /* optional
     *
     * called when an attempt to connect ends, see nw_clt_type.on_connect:
     * with true when connected, with false when none of the servers could
     * be reached */
    void (*on_connect)(nw_ses *ses, bool result);
    /* optional
     *
     * called when a connection that was established is over: lost, given
     * up after a heartbeat timeout, or closed by rpc_clt_stop (not by
     * rpc_clt_release, which calls nothing). every on_connect(true) is
     * followed by one on_close. ses->peer_addr is
     * still the server it was connected to, and rpc_clt_send returns -1:
     * the place to deal with the requests that were waiting for a reply */
    void (*on_close)(nw_ses *ses);
    /* optional, see nw_clt_type.on_error_msg
     *
     * called with what went wrong: a server that can't be reached or
     * whose name is not found, an error of the socket, a packet that is
     * refused ("decode msg error: " and what rpc_decode returned), a
     * server that does not answer heartbeats ("heartbeat timeout"). the
     * place to write your log, with clt->name to tell the clients apart:
     * nothing is reported without it */
    void (*on_error_msg)(nw_ses *ses, const char *msg);
} rpc_clt_type;

/* the fields are for reading only */
typedef struct rpc_clt {
    char *name;
    nw_clt *raw_clt;
    /* the privdata given to rpc_clt_create */
    void *privdata;
    nw_timer timer;
    double heartbeat_timeout;
    double last_heartbeat;
    /* between rpc_clt_start and rpc_clt_stop */
    bool started;
    rpc_clt_type type;
} rpc_clt;

/* create a client. privdata is yours and is kept in clt->privdata. return
 * NULL if name or on_recv_pkg is missing, addr_count is 0, max_pkg_size
 * is less than RPC_PKG_HEAD_SIZE, heartbeat_timeout is not 0 and less
 * than RPC_HEARTBEAT_MIN_TIMEOUT, or memory ran out */
rpc_clt *rpc_clt_create(rpc_clt_cfg *cfg, rpc_clt_type *type, void *privdata);
/* begin to connect and start the heartbeat. returns 0: an attempt that
 * fails is told later, as for nw_clt_start. as there too, on a client that
 * is started already it drops the connection without a call to on_close,
 * and starts over */
int rpc_clt_start(rpc_clt *clt);
/* close the connection and stay closed until rpc_clt_start. it may be
 * called from the callbacks, on_close among them */
int rpc_clt_stop(rpc_clt *clt);
/* send a packet, see rpc_send. check rpc_clt_connected first */
int rpc_clt_send(rpc_clt *clt, rpc_pkg *pkg);
/* the same for packets put together already: data is size bytes as they
 * go over the wire, one whole packet or several, made with rpc_pack or
 * with rpc_pack_head in front of ext and body (no copy of the body, one
 * write for many packets). nothing is checked: bytes that are not whole
 * packets break the connection for the server. check rpc_clt_connected
 * first. return as nw_ses_send */
int rpc_clt_send_raw(rpc_clt *clt, const void *data, size_t size);
/* close and free the client. don't call it from one of its callbacks */
void rpc_clt_release(rpc_clt *clt);
/* is the connection established? */
bool rpc_clt_connected(rpc_clt *clt);
/* the rpc_clt of a connection, in any of its callbacks */
rpc_clt *rpc_clt_of(nw_ses *ses);

# ifdef __cplusplus
}
# endif

# endif
