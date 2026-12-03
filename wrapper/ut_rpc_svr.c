/*
 * Description: ut_rpc server, a nw_svr speaking rpc_pkg
 *     History: yang@haipo.me, 2016/03/29, create
 */

# include <stdlib.h>
# include <string.h>
# include <assert.h>

# include "ut_rpc_svr.h"
# include "ut_crc32.h"
# include "nw_sock.h"

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    struct rpc_pkg pkg;
    memcpy(&pkg, data, RPC_PKG_HEAD_SIZE);
    pkg.ext = data + RPC_PKG_HEAD_SIZE;
    pkg.body = pkg.ext + pkg.ext_size;

    if (pkg.command == RPC_CMD_HEARTBEAT) {
        /* send it back. that it arrived is what keeps the connection alive:
         * the idle timeout of the nw_svr underneath counts silence */
        if (ses->ses_type != NW_SES_TYPE_COMMON)
            return;
        rpc_send(ses, &pkg);
        return;
    }

    rpc_svr *svr = ((nw_svr *)ses->svr)->privdata;
    svr->on_recv_pkg(ses, &pkg);
}

static void on_open(nw_ses *ses)
{
    rpc_svr *svr = ((nw_svr *)ses->svr)->privdata;
    if (svr->on_open)
        svr->on_open(ses);
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
}

rpc_svr *rpc_svr_create(rpc_svr_cfg *cfg, rpc_svr_type *type)
{
    if (type->on_recv_pkg == NULL)
        return NULL;

    rpc_svr *svr = malloc(sizeof(rpc_svr));
    assert(svr != NULL);
    memset(svr, 0, sizeof(rpc_svr));
    /* before any thread is started that reads them */
    svr->on_recv_pkg = type->on_recv_pkg;
    svr->on_open = type->on_open;

    nw_svr_type raw_type;
    memset(&raw_type, 0, sizeof(raw_type));
    raw_type.decode_pkg = rpc_decode;
    raw_type.on_close = type->on_close;
    raw_type.on_open = on_open;
    raw_type.on_error_msg = on_error_msg;
    raw_type.on_recv_pkg = on_recv_pkg;

    nw_svr_cfg raw_cfg;
    memset(&raw_cfg, 0, sizeof(raw_cfg));
    raw_cfg.bind_count = cfg->bind_count;
    raw_cfg.binds = cfg->binds;
    raw_cfg.max_pkg_size = RPC_MAX_PKG_SIZE;
    raw_cfg.buf_limit = cfg->buf_limit;
    raw_cfg.read_mem = cfg->read_mem;
    raw_cfg.write_mem = cfg->write_mem;
    raw_cfg.reuse_port = cfg->reuse_port;
    /* a client sends a heartbeat every RPC_HEARTBEAT_INTERVAL: one that is
     * silent for RPC_HEARTBEAT_TIMEOUT is gone */
    raw_cfg.idle_timeout = RPC_HEARTBEAT_TIMEOUT;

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

void rpc_svr_close(rpc_svr *svr, nw_ses *ses)
{
    nw_svr_close(ses->svr, ses);
}

int rpc_svr_send(rpc_svr *svr, uint64_t id, rpc_pkg *pkg)
{
    char small[65536];
    uint32_t size;
    void *data = rpc_pack(pkg, small, sizeof(small), &size);
    if (data == NULL)
        return -1;
    int ret = rpc_svr_send_raw(svr, id, data, size);
    if (data != small)
        free(data);
    return ret;
}

int rpc_svr_send_raw(rpc_svr *svr, uint64_t id, const void *data, size_t size)
{
    if (svr->hub)
        return nw_hub_send(svr->hub, id, data, size);
    return nw_svr_send(svr->raw_svr, id, data, size);
}
