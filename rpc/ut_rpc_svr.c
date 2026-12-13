/*
 * ut_rpc server, a nw_svr speaking rpc_pkg.
 */

# include <stdlib.h>
# include <string.h>

# include "ut_rpc_svr.h"

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    struct rpc_pkg pkg;
    memcpy(&pkg, data, RPC_PKG_HEAD_SIZE);
    pkg.ext = data + RPC_PKG_HEAD_SIZE;
    pkg.body = pkg.ext + pkg.ext_size;

    if (pkg.command == RPC_CMD_HEARTBEAT) {
        /* a datagram has no connection to keep */
        if (ses->ses_type != NW_SES_TYPE_COMMON)
            return;
        /* the connection lives on for another heartbeat_timeout: only a
         * heartbeat pushes the deadline back, other packets don't */
        nw_svr_set_deadline(ses->svr, ses, rpc_svr_of(ses)->heartbeat_timeout);
        /* answer it: a reply with the same sequence and nothing else, so
         * what the client put into ext and body is not sent back */
        pkg.pkg_type = RPC_PKG_TYPE_REPLY;
        pkg.ext_size = 0;
        pkg.body_size = 0;
        rpc_send(ses, &pkg);
        return;
    }

    rpc_svr_of(ses)->on_recv_pkg(ses, &pkg);
}

static void on_open(nw_ses *ses)
{
    rpc_svr *svr = rpc_svr_of(ses);
    /* the first heartbeat has to come within heartbeat_timeout */
    nw_svr_set_deadline(ses->svr, ses, svr->heartbeat_timeout);
    if (svr->on_open)
        svr->on_open(ses);
}

/* no heartbeat for heartbeat_timeout: the deadline set above passed */
static void on_timeout(nw_ses *ses)
{
    rpc_svr *svr = rpc_svr_of(ses);
    if (svr->on_error_msg)
        svr->on_error_msg(ses, "heartbeat timeout");
    nw_svr_close(ses->svr, ses);
}

static int on_thread_start(nw_hub *hub, uint32_t index)
{
    rpc_svr *svr = hub->privdata;
    return svr->on_thread_start(svr, index);
}

static void on_thread_stop(nw_hub *hub, uint32_t index)
{
    rpc_svr *svr = hub->privdata;
    svr->on_thread_stop(svr, index);
}

static void on_hub_post(nw_hub *hub, uint32_t index, const void *data, size_t size)
{
    rpc_svr *svr = hub->privdata;
    svr->on_hub_post(svr, index, data, size);
}

rpc_svr *rpc_svr_of(nw_ses *ses)
{
    /* the nw_svr of every thread has the rpc_svr as its privdata */
    return ((nw_svr *)ses->svr)->privdata;
}

rpc_svr *rpc_svr_create(rpc_svr_cfg *cfg, rpc_svr_type *type, void *privdata)
{
    if (type->on_recv_pkg == NULL)
        return NULL;
    /* a heartbeat is a header */
    if (cfg->max_pkg_size < RPC_PKG_HEAD_SIZE)
        return NULL;
    if (cfg->heartbeat_timeout != 0 && !(cfg->heartbeat_timeout >= RPC_HEARTBEAT_MIN_TIMEOUT))
        return NULL;

    rpc_svr *svr = malloc(sizeof(rpc_svr));
    if (svr == NULL)
        return NULL;
    memset(svr, 0, sizeof(rpc_svr));
    /* before any thread is started that reads them */
    svr->privdata = privdata;
    svr->heartbeat_timeout = cfg->heartbeat_timeout ? cfg->heartbeat_timeout : RPC_HEARTBEAT_TIMEOUT;
    svr->on_error_msg = type->on_error_msg;
    svr->on_recv_pkg = type->on_recv_pkg;
    svr->on_open = type->on_open;
    svr->on_thread_start = type->on_thread_start;
    svr->on_thread_stop = type->on_thread_stop;
    svr->on_hub_send = type->on_hub_send;
    svr->on_hub_post = type->on_hub_post;

    nw_svr_type raw_type;
    memset(&raw_type, 0, sizeof(raw_type));
    raw_type.decode_pkg = rpc_decode;
    raw_type.on_close = type->on_close;
    raw_type.on_open = on_open;
    raw_type.proxy_trusted = type->proxy_trusted;
    raw_type.on_error_msg = type->on_error_msg;
    raw_type.on_timeout = on_timeout;
    raw_type.on_recv_pkg = on_recv_pkg;

    nw_svr_cfg raw_cfg;
    memset(&raw_cfg, 0, sizeof(raw_cfg));
    raw_cfg.bind_count = cfg->bind_count;
    raw_cfg.binds = cfg->binds;
    raw_cfg.max_pkg_size = cfg->max_pkg_size;
    raw_cfg.buf_limit = cfg->buf_limit;
    raw_cfg.read_mem = cfg->read_mem;
    raw_cfg.write_mem = cfg->write_mem;
    raw_cfg.reuse_port = cfg->reuse_port;
    raw_cfg.proxy_protocol = cfg->proxy_protocol;

    if (cfg->thread_count == 0) {
        svr->raw_svr = nw_svr_create(&raw_cfg, &raw_type, svr);
    } else {
        /* the nw_svr of every worker gets svr as its privdata, so the
         * callbacks above are the same on a worker thread */
        nw_hub_cfg hub_cfg;
        memset(&hub_cfg, 0, sizeof(hub_cfg));
        hub_cfg.svr = raw_cfg;
        hub_cfg.thread_count = cfg->thread_count;
        hub_cfg.queue_limit = cfg->queue_limit;
        nw_hub_type hub_type;
        memset(&hub_type, 0, sizeof(hub_type));
        hub_type.svr = raw_type;
        if (type->on_thread_start)
            hub_type.on_thread_start = on_thread_start;
        if (type->on_thread_stop)
            hub_type.on_thread_stop = on_thread_stop;
        if (type->on_hub_post)
            hub_type.on_post = on_hub_post;
        /* what rpc_hub_send brings: rpc's own packets go raw */
        hub_type.on_send = type->on_hub_send;
        svr->hub = nw_hub_create(&hub_cfg, &hub_type, svr);
    }
    if (svr->raw_svr == NULL && svr->hub == NULL) {
        free(svr);
        return NULL;
    }

    return svr;
}

int rpc_svr_start(rpc_svr *svr)
{
    if (svr->hub)
        return nw_hub_start(svr->hub);
    return nw_svr_start(svr->raw_svr);
}

int rpc_svr_stop(rpc_svr *svr)
{
    if (svr->hub)
        return nw_hub_stop(svr->hub);
    return nw_svr_stop(svr->raw_svr);
}

void rpc_svr_release(rpc_svr *svr)
{
    if (svr->hub) {
        nw_hub_release(svr->hub);
    } else {
        nw_svr_release(svr->raw_svr);
    }
    free(svr);
}

int rpc_svr_close(rpc_svr *svr, uint64_t id)
{
    if (svr->hub)
        return nw_hub_close(svr->hub, id);
    return nw_svr_close_id(svr->raw_svr, id);
}

int rpc_svr_send(rpc_svr *svr, uint64_t id, rpc_pkg *pkg)
{
    uint32_t size;
    void *data = rpc_pack(pkg, &size);
    if (data == NULL)
        return -1;
    return rpc_svr_send_raw(svr, id, data, size);
}

int rpc_svr_send_raw(rpc_svr *svr, uint64_t id, const void *data, size_t size)
{
    if (svr->hub)
        return nw_hub_send_raw(svr->hub, id, data, size);
    return nw_svr_send(svr->raw_svr, id, data, size);
}

int rpc_hub_send(rpc_svr *svr, uint64_t id, const void *data, size_t size)
{
    if (svr->on_hub_send == NULL)
        return -1;
    if (svr->hub)
        return nw_hub_send(svr->hub, id, data, size);
    nw_ses *ses = nw_svr_get(svr->raw_svr, id);
    if (ses == NULL)
        return -1;
    svr->on_hub_send(ses, data, size);
    return 0;
}

int rpc_svr_broadcast(rpc_svr *svr, rpc_pkg *pkg)
{
    uint64_t size = (uint64_t)RPC_PKG_HEAD_SIZE + pkg->ext_size + pkg->body_size;
    if (size > UINT32_MAX)
        return -1;
    /* in memory of its own, not in the buffer of rpc_pack: a send that
     * fails closes its connection on the spot, and on_close may send or
     * broadcast before the others had their copy */
    char small[4096];
    char *data = small;
    if (size > sizeof(small)) {
        data = malloc(size);
        if (data == NULL)
            return -1;
    }
    rpc_pack_head(pkg, data);
    if (pkg->ext_size)
        memcpy(data + RPC_PKG_HEAD_SIZE, pkg->ext, pkg->ext_size);
    if (pkg->body_size)
        memcpy(data + RPC_PKG_HEAD_SIZE + pkg->ext_size, pkg->body, pkg->body_size);

    int ret = 0;
    if (svr->hub) {
        ret = nw_hub_broadcast_raw(svr->hub, data, size);
    } else {
        nw_svr_broadcast(svr->raw_svr, data, size);
    }
    if (data != small)
        free(data);
    return ret;
}
