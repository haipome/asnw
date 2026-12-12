/* rpc/ut_rpc: request/reply round trip plus heartbeat keep-alive, with
 * a checksum and without */
# include "common.h"
# include "ut_rpc_svr.h"
# include "ut_rpc_clt.h"

/* the biggest packet either end takes */
# define MAX_PKG 4096

static int svr_recv;
static int svr_big;
static int svr_opens;
static int svr_chatter;
static int svr_errors;
static char svr_error[128];
/* what is given to the two as their privdata */
static int marker;
static int clt_recv;
static int connected;
static rpc_clt *clt;
static rpc_svr *the_svr;
/* the connection of the client, as the server knows it */
static uint64_t svr_ses_id;
static int pushes;
/* whether what arrives is to have a checksum */
static bool with_checksum = true;

static void svr_on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    if (pkg->command == 400) {
        svr_chatter++;
        return;
    }
    if (pkg->command == 300) {
        svr_big++;
        CHECK_EQ(pkg->body_size, MAX_PKG - RPC_PKG_HEAD_SIZE);
        return;
    }
    svr_recv++;
    svr_ses_id = ses->id;
    CHECK(rpc_svr_of(ses) == the_svr);
    CHECK(rpc_svr_of(ses)->privdata == &marker);
    CHECK((pkg->crc32 != 0) == with_checksum);
    CHECK_EQ(pkg->command, 100);
    CHECK_EQ(pkg->pkg_type, RPC_PKG_TYPE_REQUEST);
    CHECK_EQ(pkg->sequence, 7);
    CHECK_EQ(pkg->req_id, 0x1122334455667788ULL);
    CHECK_EQ(pkg->ext_size, 3);
    CHECK(memcmp(pkg->ext, "ext", 3) == 0);
    CHECK_EQ(pkg->body_size, 5);
    CHECK(memcmp(pkg->body, "hello", 5) == 0);

    rpc_pkg reply;
    memcpy(&reply, pkg, sizeof(reply));
    reply.pkg_type = RPC_PKG_TYPE_REPLY;
    reply.result = 42;
    reply.ext_size = 0;
    reply.body = "world!";
    reply.body_size = 6;
    CHECK_EQ(rpc_send(ses, &reply), 0);
}

static void clt_on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    if (pkg->pkg_type == RPC_PKG_TYPE_PUSH) {
        CHECK_EQ(pkg->command, 200);
        CHECK_EQ(pkg->body_size, 4);
        CHECK(memcmp(pkg->body, "push", 4) == 0);
        pushes++;
        return;
    }
    clt_recv++;
    CHECK(rpc_clt_of(ses) == clt);
    CHECK(clt->privdata == &marker);
    CHECK((pkg->crc32 != 0) == with_checksum);
    CHECK_EQ(pkg->command, 100);
    CHECK_EQ(pkg->pkg_type, RPC_PKG_TYPE_REPLY);
    CHECK_EQ(pkg->result, 42);
    CHECK_EQ(pkg->sequence, 7);
    CHECK_EQ(pkg->body_size, 6);
    CHECK(memcmp(pkg->body, "world!", 6) == 0);
}

static void svr_on_open(nw_ses *ses)
{
    svr_opens++;
}

static void svr_on_error_msg(nw_ses *ses, const char *msg)
{
    svr_errors++;
    snprintf(svr_error, sizeof(svr_error), "%s", msg);
}

static void send_request(void)
{
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = 100;
    pkg.pkg_type = RPC_PKG_TYPE_REQUEST;
    pkg.sequence = 7;
    pkg.req_id = 0x1122334455667788ULL;
    pkg.ext = "ext";
    pkg.ext_size = 3;
    pkg.body = "hello";
    pkg.body_size = 5;
    CHECK_EQ(rpc_clt_send(clt, &pkg), 0);
}

static void clt_on_connect(nw_ses *ses, bool result)
{
    CHECK(result);
    connected++;
    send_request();
}

int main(void)
{
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    rpc_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_pkg_size = MAX_PKG;
    cfg.bind_count = 1;
    cfg.binds = &bind;

    rpc_svr_type st;
    memset(&st, 0, sizeof(st));
    CHECK(rpc_svr_create(&cfg, &st, NULL) == NULL);
    st.on_recv_pkg = svr_on_recv_pkg;
    /* a heartbeat has to fit */
    cfg.max_pkg_size = RPC_PKG_HEAD_SIZE - 1;
    CHECK(rpc_svr_create(&cfg, &st, NULL) == NULL);
    cfg.max_pkg_size = MAX_PKG;
    /* a heartbeat goes every second: the timeout has to leave room */
    cfg.heartbeat_timeout = 1.9;
    CHECK(rpc_svr_create(&cfg, &st, NULL) == NULL);
    cfg.heartbeat_timeout = RPC_HEARTBEAT_MIN_TIMEOUT;
    st.on_open = svr_on_open;
    st.on_error_msg = svr_on_error_msg;
    rpc_svr *svr = rpc_svr_create(&cfg, &st, &marker);
    CHECK(svr != NULL);
    CHECK(svr->raw_svr != NULL && svr->hub == NULL);
    the_svr = svr;
    CHECK_EQ(rpc_svr_start(svr), 0);

    char addr_str[64];
    snprintf(addr_str, sizeof(addr_str), "tcp@127.0.0.1:%d", ut_svr_port(svr->raw_svr, 0));
    rpc_clt_cfg ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.max_pkg_size = MAX_PKG;
    nw_addr addr;
    CHECK_EQ(nw_sock_addr_parse(addr_str, &addr, &ccfg.sock_type), 0);
    ccfg.name = "test";
    ccfg.addr_count = 1;
    ccfg.addrs = &addr;

    rpc_clt_type ct;
    memset(&ct, 0, sizeof(ct));
    ct.on_recv_pkg = clt_on_recv_pkg;
    ct.on_connect = clt_on_connect;
    /* a heartbeat has to fit */
    ccfg.max_pkg_size = RPC_PKG_HEAD_SIZE - 1;
    CHECK(rpc_clt_create(&ccfg, &ct, NULL) == NULL);
    ccfg.max_pkg_size = MAX_PKG;
    ccfg.heartbeat_timeout = 1.0;
    CHECK(rpc_clt_create(&ccfg, &ct, NULL) == NULL);
    ccfg.heartbeat_timeout = 0;
    /* passed on to the nw_clt, as the limit of what may wait to be sent */
    ccfg.buf_limit = 16;
    clt = rpc_clt_create(&ccfg, &ct, &marker);
    CHECK(clt != NULL);
    CHECK_EQ(clt->raw_clt->ses.write_buf->limit, 16);
    CHECK_EQ(rpc_clt_start(clt), 0);

    /* a connection that sends no heartbeat, next to the real client */
    int mute = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(mute >= 0);
    CHECK_EQ(connect(mute, NW_SOCKADDR(&addr), sizeof(addr.in)), 0);

    /* longer than RPC_HEARTBEAT_TIMEOUT: heartbeats must keep the link up */
    ut_run_for(RPC_HEARTBEAT_TIMEOUT + 1.5);
    CHECK_EQ(connected, 1);
    CHECK_EQ(svr_recv, 1);
    CHECK_EQ(clt_recv, 1);
    CHECK(rpc_clt_connected(clt));
    /* the mute one was dropped after RPC_HEARTBEAT_TIMEOUT, the client that
     * sends heartbeats is still there */
    char c;
    CHECK_EQ(recv(mute, &c, 1, MSG_DONTWAIT), 0);
    close(mute);
    CHECK_EQ(svr->raw_svr->ses_count, 1);
    /* on_open for each of the two */
    CHECK_EQ(svr_opens, 2);

    /* by id, without threads: from the thread of the server */
    rpc_pkg push;
    memset(&push, 0, sizeof(push));
    push.command = 200;
    push.pkg_type = RPC_PKG_TYPE_PUSH;
    push.body = "push";
    push.body_size = 4;
    CHECK_EQ(rpc_svr_send(the_svr, svr_ses_id, &push), 0);
    CHECK_EQ(rpc_svr_send(the_svr, svr_ses_id + 1000, &push), -1);
    ut_run_for(0.1);
    CHECK_EQ(pushes, 1);

    /* the same with a packet put together in a buffer of the sender: the
     * header in front of a body that is there already */
    char wire[RPC_PKG_HEAD_SIZE + 4];
    memcpy(wire + RPC_PKG_HEAD_SIZE, "push", 4);
    push.body = wire + RPC_PKG_HEAD_SIZE;
    CHECK_EQ(rpc_pack_head(&push, wire), 0);
    CHECK_EQ(rpc_svr_send_raw(the_svr, svr_ses_id, wire, sizeof(wire)), 0);
    CHECK_EQ(rpc_svr_send_raw(the_svr, svr_ses_id + 1000, wire, sizeof(wire)), -1);
    ut_run_for(0.1);
    CHECK_EQ(pushes, 2);

    /* and from the client: three packets put together in one buffer, sent
     * with one call, taken one by one by the server */
    char three[3 * (RPC_PKG_HEAD_SIZE + 1)];
    rpc_pkg one;
    memset(&one, 0, sizeof(one));
    one.command = 400;
    one.pkg_type = RPC_PKG_TYPE_REQUEST;
    one.body_size = 1;
    for (int i = 0; i < 3; ++i) {
        char *at = three + i * (RPC_PKG_HEAD_SIZE + 1);
        at[RPC_PKG_HEAD_SIZE] = 'a' + i;
        one.body = at + RPC_PKG_HEAD_SIZE;
        one.sequence = i;
        CHECK_EQ(rpc_pack_head(&one, at), 0);
    }
    int chatter = svr_chatter, errors = svr_errors;
    CHECK_EQ(rpc_clt_send_raw(clt, three, sizeof(three)), 0);
    ut_run_for(0.1);
    CHECK_EQ(svr_chatter, chatter + 3);
    CHECK_EQ(svr_errors, errors);

    /* without a checksum: request, reply and the heartbeats in between
     * are sent with a crc32 of 0 and taken as they are */
    rpc_set_checksum(false);
    with_checksum = false;
    send_request();
    ut_run_for(RPC_HEARTBEAT_INTERVAL + 0.3);
    CHECK_EQ(svr_recv, 2);
    CHECK_EQ(clt_recv, 2);
    CHECK(rpc_clt_connected(clt));
    /* and with one again */
    rpc_set_checksum(true);
    with_checksum = true;
    send_request();
    ut_run_for(0.1);
    CHECK_EQ(svr_recv, 3);
    CHECK_EQ(clt_recv, 3);

    /* what a heartbeat is answered with: a reply with its sequence, and
     * without what the client put into ext and body */
    int raw = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(raw >= 0);
    CHECK_EQ(connect(raw, NW_SOCKADDR(&addr), sizeof(addr.in)), 0);
    rpc_pkg beat;
    memset(&beat, 0, sizeof(beat));
    beat.command = RPC_CMD_HEARTBEAT;
    beat.pkg_type = RPC_PKG_TYPE_REQUEST;
    beat.sequence = 99;
    beat.ext = "ex";
    beat.ext_size = 2;
    beat.body = "body";
    beat.body_size = 4;
    uint32_t beat_size = 0;
    void *beat_data = rpc_pack(&beat, &beat_size);
    CHECK(beat_data != NULL);
    CHECK_EQ(send(raw, beat_data, beat_size, 0), (ssize_t)beat_size);
    ut_run_for(0.1);
    char answer[128];
    ssize_t got = recv(raw, answer, sizeof(answer), MSG_DONTWAIT);
    CHECK_EQ(got, (ssize_t)RPC_PKG_HEAD_SIZE);
    CHECK_EQ(rpc_decode(NULL, answer, RPC_PKG_HEAD_SIZE), (int)RPC_PKG_HEAD_SIZE);
    rpc_pkg back;
    memcpy(&back, answer, RPC_PKG_HEAD_SIZE);
    CHECK_EQ(back.command, RPC_CMD_HEARTBEAT);
    CHECK_EQ(back.pkg_type, RPC_PKG_TYPE_REPLY);
    CHECK_EQ(back.sequence, 99);
    CHECK_EQ(back.ext_size, 0);
    CHECK_EQ(back.body_size, 0);
    CHECK(back.crc32 != 0);
    close(raw);
    ut_run_for(0.05);
    CHECK_EQ(svr->raw_svr->ses_count, 1);

    /* how big a packet may be is in the cfg of the one that receives it.
     * a packet of exactly that size goes through */
    static char most[MAX_PKG];
    rpc_pkg big;
    memset(&big, 0, sizeof(big));
    big.command = 300;
    big.pkg_type = RPC_PKG_TYPE_REQUEST;
    big.body = most;
    big.body_size = MAX_PKG - RPC_PKG_HEAD_SIZE;
    CHECK_EQ(rpc_clt_send(clt, &big), 0);
    ut_run_for(0.1);
    CHECK_EQ(svr_big, 1);
    CHECK_EQ(connected, 1);
    /* one byte more: nothing stops the sender, the server closes the
     * connection, and the client connects again and sends its request */
    big.body_size += 1;
    int errors_before = svr_errors;
    CHECK_EQ(rpc_clt_send(clt, &big), 0);
    ut_run_for(0.3);
    /* and the server is told why, which is all there is to tell that
     * max_pkg_size is too small */
    CHECK_EQ(svr_errors, errors_before + 1);
    CHECK(strstr(svr_error, "decode msg error: -2") != NULL);
    CHECK_EQ(svr_opens, 4);
    CHECK_EQ(svr_big, 1);
    CHECK_EQ(connected, 2);
    CHECK_EQ(svr_recv, 4);
    CHECK_EQ(clt_recv, 4);
    CHECK_EQ(svr->raw_svr->ses_count, 1);

    /* only heartbeats keep a connection: one that sends packets all the
     * time, but no heartbeat, is closed after the heartbeat_timeout of
     * the server, while the client that sends heartbeats stays */
    int chatty = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(chatty >= 0);
    CHECK_EQ(connect(chatty, NW_SOCKADDR(&addr), sizeof(addr.in)), 0);
    rpc_pkg talk;
    memset(&talk, 0, sizeof(talk));
    talk.command = 400;
    talk.pkg_type = RPC_PKG_TYPE_REQUEST;
    talk.body = "chatter";
    talk.body_size = 7;
    uint32_t talk_size = 0;
    void *talk_data = rpc_pack(&talk, &talk_size);
    CHECK(talk_data != NULL);
    char talk_copy[64];
    memcpy(talk_copy, talk_data, talk_size);
    double begin = ev_time();
    bool closed = false;
    while (!closed && ev_time() - begin < RPC_HEARTBEAT_MIN_TIMEOUT + 2.5) {
        send(chatty, talk_copy, talk_size, MSG_NOSIGNAL);
        ut_run_for(0.3);
        char c2;
        closed = recv(chatty, &c2, 1, MSG_DONTWAIT) == 0;
    }
    double lived = ev_time() - begin;
    fprintf(stderr, "a connection without heartbeat lived %.1fs, %d packets\n", lived, svr_chatter);
    CHECK(closed);
    CHECK(lived >= RPC_HEARTBEAT_MIN_TIMEOUT - 0.3);
    CHECK(svr_chatter >= 5);
    CHECK(strcmp(svr_error, "heartbeat timeout") == 0);
    close(chatty);
    CHECK_EQ(connected, 2);
    CHECK(rpc_clt_connected(clt));
    CHECK_EQ(svr->raw_svr->ses_count, 1);

    /* closed by id; then it is gone. the client connects again */
    CHECK_EQ(rpc_svr_close(svr, svr_ses_id), 0);
    CHECK_EQ(rpc_svr_close(svr, svr_ses_id), -1);
    ut_run_for(0.3);
    CHECK_EQ(connected, 3);
    CHECK_EQ(svr->raw_svr->ses_count, 1);

    rpc_clt_release(clt);
    ut_run_for(0.05);
    CHECK_EQ(svr->raw_svr->ses_count, 0);
    rpc_svr_release(svr);
    return 0;
}
