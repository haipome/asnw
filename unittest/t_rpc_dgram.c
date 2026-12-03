/*
 * rpc/ut_rpc over udp: a request and its reply are a datagram each. there
 * is no connection, so no heartbeat is sent and none is missed, and the
 * client can send as soon as it is started. a datagram that is no packet
 * is dropped, the server is told, and goes on serving.
 */
# include <sys/socket.h>
# include <netinet/in.h>
# include "common.h"
# include "ut_rpc_svr.h"
# include "ut_rpc_clt.h"

static int svr_recv;
static int svr_errors;
static int clt_recv;

static void svr_on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    svr_recv++;
    CHECK_EQ(pkg->command, 100);
    CHECK_EQ(pkg->pkg_type, RPC_PKG_TYPE_REQUEST);
    CHECK_EQ(pkg->ext_size, 3);
    CHECK(memcmp(pkg->ext, "ext", 3) == 0);
    CHECK_EQ(pkg->body_size, 5);
    CHECK(memcmp(pkg->body, "hello", 5) == 0);

    /* to the sender of the datagram that is being handled */
    rpc_pkg reply = *pkg;
    reply.pkg_type = RPC_PKG_TYPE_REPLY;
    reply.ext_size = 0;
    reply.body = "world!";
    reply.body_size = 6;
    CHECK_EQ(rpc_send(ses, &reply), 0);
}

static void svr_on_error_msg(nw_ses *ses, const char *msg)
{
    svr_errors++;
}

static void clt_on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    clt_recv++;
    CHECK_EQ(pkg->command, 100);
    CHECK_EQ(pkg->pkg_type, RPC_PKG_TYPE_REPLY);
    CHECK_EQ(pkg->sequence, (uint32_t)clt_recv);
    CHECK_EQ(pkg->body_size, 6);
    CHECK(memcmp(pkg->body, "world!", 6) == 0);
}

static void request(rpc_clt *clt, uint32_t sequence)
{
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = 100;
    pkg.pkg_type = RPC_PKG_TYPE_REQUEST;
    pkg.sequence = sequence;
    pkg.ext = "ext";
    pkg.ext_size = 3;
    pkg.body = "hello";
    pkg.body_size = 5;
    CHECK_EQ(rpc_clt_send(clt, &pkg), 0);
}

int main(void)
{
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("udp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    rpc_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 4096;
    rpc_svr_type st;
    memset(&st, 0, sizeof(st));
    st.on_recv_pkg = svr_on_recv_pkg;
    st.on_error_msg = svr_on_error_msg;
    rpc_svr *svr = rpc_svr_create(&cfg, &st, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(rpc_svr_start(svr), 0);

    char addr_str[64];
    snprintf(addr_str, sizeof(addr_str), "udp@127.0.0.1:%d", ut_svr_port(svr->raw_svr, 0));
    rpc_clt_cfg ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    nw_addr addr;
    CHECK_EQ(nw_sock_addr_parse(addr_str, &addr, &ccfg.sock_type), 0);
    CHECK_EQ(ccfg.sock_type, SOCK_DGRAM);
    ccfg.name = "dgram";
    ccfg.addr_count = 1;
    ccfg.addrs = &addr;
    ccfg.max_pkg_size = 4096;
    rpc_clt_type ct;
    memset(&ct, 0, sizeof(ct));
    ct.on_recv_pkg = clt_on_recv_pkg;
    rpc_clt *clt = rpc_clt_create(&ccfg, &ct, NULL);
    CHECK(clt != NULL);
    CHECK_EQ(rpc_clt_start(clt), 0);

    /* nothing to wait for */
    CHECK(rpc_clt_connected(clt));
    request(clt, 1);
    ut_run_for(0.1);
    CHECK_EQ(svr_recv, 1);
    CHECK_EQ(clt_recv, 1);

    /* longer than the heartbeat timeout: none is sent, and nothing is
     * given up for the lack of one */
    ut_run_for(RPC_HEARTBEAT_TIMEOUT + 1.2);
    CHECK(rpc_clt_connected(clt));
    CHECK_EQ(svr_recv, 1);
    request(clt, 2);
    ut_run_for(0.1);
    CHECK_EQ(svr_recv, 2);
    CHECK_EQ(clt_recv, 2);

    /* a heartbeat that comes all the same is not answered: there is no
     * connection to keep. and a datagram that is no packet is dropped */
    int raw = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(raw >= 0);
    CHECK_EQ(connect(raw, NW_SOCKADDR(&addr), sizeof(addr.in)), 0);
    rpc_pkg beat;
    memset(&beat, 0, sizeof(beat));
    beat.command = RPC_CMD_HEARTBEAT;
    uint32_t size = 0;
    void *data = rpc_pack(&beat, &size);
    CHECK(data != NULL);
    CHECK_EQ(send(raw, data, size, 0), (ssize_t)size);
    ut_run_for(0.1);
    char answer[128];
    CHECK_EQ(recv(raw, answer, sizeof(answer), MSG_DONTWAIT), -1);
    CHECK_EQ(svr_errors, 0);
    CHECK_EQ(send(raw, "this is not a packet of ut_rpc, whatever it is", 46, 0), 46);
    ut_run_for(0.1);
    CHECK_EQ(svr_errors, 1);
    CHECK_EQ(svr_recv, 2);
    close(raw);

    request(clt, 3);
    ut_run_for(0.1);
    CHECK_EQ(svr_recv, 3);
    CHECK_EQ(clt_recv, 3);

    rpc_clt_release(clt);
    rpc_svr_release(svr);
    return 0;
}
