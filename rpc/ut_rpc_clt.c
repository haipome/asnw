/*
 * Description: ut_rpc client, a nw_clt speaking rpc_pkg with failover
 *     History: yang@haipo.me, 2016/03/30, create
 */

# include <stdlib.h>
# include <string.h>
# include <time.h>

# include "ut_rpc_clt.h"

/* the clock of the heartbeat: one that does not jump when the time of day
 * is set, as ev_now does */
static double monotonic_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1000000000.0;
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    struct rpc_pkg pkg;
    memcpy(&pkg, data, RPC_PKG_HEAD_SIZE);
    pkg.ext = data + RPC_PKG_HEAD_SIZE;
    pkg.body = pkg.ext + pkg.ext_size;

    rpc_clt *clt= ses->privdata;
    if (pkg.command == RPC_CMD_HEARTBEAT) {
        clt->last_heartbeat = monotonic_time();
        return;
    }
    clt->on_recv_pkg(ses, &pkg);
}

static void on_connect(nw_ses *ses, bool result)
{
    rpc_clt *clt= ses->privdata;
    if (result)
        clt->last_heartbeat = monotonic_time();
    if (clt->on_connect) {
        clt->on_connect(ses, result);
    }
}

static void on_close(nw_ses *ses)
{
    rpc_clt *clt= ses->privdata;
    /* still connected here means that a connection is ending, not an
     * attempt that failed: that one was reported by on_connect */
    if (clt->on_close && nw_clt_connected(clt->raw_clt))
        clt->on_close(ses);
}

static void on_timer(nw_timer *timer, void *privdata)
{
    rpc_clt *clt = privdata;
    if (!nw_clt_connected(clt->raw_clt))
        return;
    if (clt->raw_clt->ses.sock_type == SOCK_DGRAM)
        return;

    double now = monotonic_time();
    if (now - clt->last_heartbeat > clt->heartbeat_timeout) {
        /* this server answers no more: on to the next one, unless
         * on_close, which is called from within, stopped the client */
        if (clt->on_error_msg)
            clt->on_error_msg(&clt->raw_clt->ses, "heartbeat timeout");
        nw_clt_stop(clt->raw_clt);
        if (clt->started)
            nw_clt_start(clt->raw_clt);
    } else {
        rpc_pkg pkg;
        memset(&pkg, 0, sizeof(pkg));
        pkg.pkg_type = RPC_PKG_TYPE_REQUEST;
        pkg.command = RPC_CMD_HEARTBEAT;
        rpc_send(&clt->raw_clt->ses, &pkg);
    }
}

rpc_clt *rpc_clt_create(rpc_clt_cfg *cfg, rpc_clt_type *type, void *privdata)
{
    if (cfg->name == NULL)
        return NULL;
    if (cfg->addr_count == 0)
        return NULL;
    if (type->on_recv_pkg == NULL)
        return NULL;
    /* a heartbeat is a header */
    if (cfg->max_pkg_size < RPC_PKG_HEAD_SIZE)
        return NULL;
    if (cfg->heartbeat_timeout != 0 && !(cfg->heartbeat_timeout >= RPC_HEARTBEAT_MIN_TIMEOUT))
        return NULL;

    nw_clt_cfg raw_cfg;
    memset(&raw_cfg, 0, sizeof(raw_cfg));
    raw_cfg.addr_count = cfg->addr_count;
    raw_cfg.addrs = cfg->addrs;
    raw_cfg.sock_type = cfg->sock_type;
    raw_cfg.buf_limit = cfg->buf_limit;
    raw_cfg.read_mem = cfg->read_mem;
    raw_cfg.write_mem = cfg->write_mem;
    raw_cfg.reconnect_timeout = cfg->reconnect_timeout;
    raw_cfg.max_pkg_size = cfg->max_pkg_size;

    nw_clt_type raw_type;
    memset(&raw_type, 0, sizeof(raw_type));
    raw_type.decode_pkg = rpc_decode;
    raw_type.on_connect = on_connect;
    raw_type.on_close = on_close;
    raw_type.on_recv_pkg = on_recv_pkg;
    raw_type.on_error_msg = type->on_error_msg;

    rpc_clt *clt = malloc(sizeof(rpc_clt));
    if (clt == NULL)
        return NULL;
    memset(clt, 0, sizeof(rpc_clt));
    clt->privdata = privdata;
    clt->name = strdup(cfg->name);
    if (clt->name == NULL) {
        free(clt);
        return NULL;
    }

    clt->raw_clt = nw_clt_create(&raw_cfg, &raw_type, clt);
    if (clt->raw_clt == NULL) {
        free(clt->name);
        free(clt);
        return NULL;
    }

    nw_timer_set(&clt->timer, RPC_HEARTBEAT_INTERVAL, true, on_timer, clt);
    clt->on_recv_pkg = type->on_recv_pkg;
    clt->on_connect = type->on_connect;
    clt->on_close = type->on_close;
    clt->on_error_msg = type->on_error_msg;
    clt->heartbeat_timeout = cfg->heartbeat_timeout ? cfg->heartbeat_timeout : RPC_HEARTBEAT_TIMEOUT;

    return clt;
}

int rpc_clt_start(rpc_clt *clt)
{
    int ret = nw_clt_start(clt->raw_clt);
    if (ret < 0) {
        return ret;
    }
    clt->started = true;
    nw_timer_start(&clt->timer);
    return 0;
}

int rpc_clt_stop(rpc_clt *clt)
{
    /* first: on_close is called from within nw_clt_stop */
    clt->started = false;
    nw_timer_stop(&clt->timer);
    return nw_clt_stop(clt->raw_clt);
}

int rpc_clt_send(rpc_clt *clt, rpc_pkg *pkg)
{
    return rpc_send(&clt->raw_clt->ses, pkg);
}

void rpc_clt_release(rpc_clt *clt)
{
    nw_timer_stop(&clt->timer);
    nw_clt_release(clt->raw_clt);
    free(clt->name);
    free(clt);
}

bool rpc_clt_connected(rpc_clt *clt)
{
    return nw_clt_connected(clt->raw_clt);
}

rpc_clt *rpc_clt_of(nw_ses *ses)
{
    /* the nw_clt underneath has the rpc_clt as its privdata */
    return ses->privdata;
}
