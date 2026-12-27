/*
 * the headers from C++ (C++11): they are included as they are, a function of
 * each is linked, which one without extern "C" would not be, and a few are
 * used, with lambdas as callbacks: the log, a timer, a request over rpc.
 */
# include <cstdio>
# include <cstdlib>
# include <cstring>
# include <string>

# include <unistd.h>

# include "nw_buf.h"
# include "nw_cli.h"
# include "nw_clt.h"
# include "nw_dict.h"
# include "nw_dns.h"
# include "nw_exe.h"
# include "nw_hub.h"
# include "nw_job.h"
# include "nw_log.h"
# include "nw_loop.h"
# include "nw_req.h"
# include "nw_ses.h"
# include "nw_sock.h"
# include "nw_state.h"
# include "nw_svr.h"
# include "nw_timer.h"

# include "nw_http.h"
# include "nw_http_clt.h"
# include "nw_http_svr.h"
# include "nw_ws_clt.h"
# include "nw_ws_svr.h"

# include "as_kafka.h"
# include "as_mysql.h"
# include "as_pgsql.h"
# include "as_redis.h"

# include "rpc_clt.h"
# include "rpc_pkg.h"
# include "rpc_pool.h"
# include "rpc_svr.h"

/* the one of common.h, which is C */
# define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

/* one of each header */
# define LINK(function) reinterpret_cast<void (*)()>(function)
static void (*volatile linked[])() = {
    LINK(nw_buf_alloc), LINK(nw_cli_create), LINK(nw_clt_create), LINK(nw_dict_create), LINK(nw_dns_resolve),
    LINK(nw_exe_create), LINK(nw_hub_create), LINK(nw_job_create), LINK(nw_log_create), LINK(nw_loop_run),
    LINK(nw_req_get), LINK(nw_ses_send), LINK(nw_sock_addr_parse), LINK(nw_state_create), LINK(nw_svr_create),
    LINK(nw_timer_set),
    LINK(nw_http_parse_request), LINK(nw_http_clt_create), LINK(nw_http_svr_create), LINK(nw_ws_clt_create),
    LINK(nw_ws_svr_create),
    LINK(as_kafka_producer_create), LINK(as_mysql_create), LINK(as_pgsql_create), LINK(as_redis_create),
    LINK(rpc_clt_create), LINK(rpc_send), LINK(rpc_pool_create), LINK(rpc_svr_create),
};

static std::string dir;

static void test_log()
{
    std::string path = dir + "/cpp", file = path + ".log";
    nw_log_cfg cfg = {};
    cfg.path = path.c_str();
    cfg.rotate = NW_LOG_ROTATE_BY_SIZE;
    cfg.max_file_size = 1 << 20;
    nw_log_default = nw_log_create(&cfg);
    CHECK(nw_log_default != nullptr);
    nw_log_levels = NW_LOG_ERROR | NW_LOG_INFO;
    log_info("from %s", "C++");
    log_error("no arguments");
    log_debug("not on");
    nw_log_release(nw_log_default);

    FILE *f = fopen(file.c_str(), "r");
    CHECK(f != nullptr);
    std::string text;
    char line[512];
    while (fgets(line, sizeof(line), f) != nullptr)
        text += line;
    fclose(f);
    CHECK(text.find("from C++") != std::string::npos);
    CHECK(text.find("no arguments") != std::string::npos);
    CHECK(text.find("not on") == std::string::npos);
    CHECK(unlink(file.c_str()) == 0);
}

/* what a callback gets as its privdata */
struct request {
    int ticks = 0;
    std::string reply;
};

static request the_request;

static void on_reply(rpc_pool_reply *reply, void *privdata)
{
    CHECK(reply->status == RPC_POOL_OK);
    auto *r = static_cast<request *>(privdata);
    r->reply.assign(static_cast<char *>(reply->pkg->body), reply->pkg->body_size);
    nw_loop_break();
}

/* a request to a server on the same loop, and its reply */
static void test_rpc()
{
    std::string path = dir + "/rpc", url = "stream@" + path;
    nw_svr_bind bind = {};
    CHECK(nw_sock_addr_parse(url.c_str(), &bind.addr, &bind.sock_type) == 0);
    rpc_svr_cfg svr_cfg = {};
    svr_cfg.bind_count = 1;
    svr_cfg.binds = &bind;
    svr_cfg.max_pkg_size = 1024;
    rpc_svr_type type = {};
    type.on_recv_pkg = [](nw_ses *ses, rpc_pkg *pkg) {
        std::string body = "hello, " + std::string(static_cast<char *>(pkg->body), pkg->body_size);
        rpc_pkg reply = *pkg;
        reply.pkg_type = RPC_PKG_TYPE_REPLY;
        reply.body = &body[0];
        reply.body_size = body.size();
        CHECK(rpc_send(ses, &reply) == 0);
    };
    rpc_svr *svr = rpc_svr_create(&svr_cfg, &type, nullptr);
    CHECK(svr != nullptr);
    CHECK(rpc_svr_start(svr) == 0);

    std::string name = "service";
    rpc_pool_cfg cfg = {};
    cfg.clt.name = &name[0];
    cfg.clt.addr_count = 1;
    cfg.clt.addrs = &bind.addr;
    cfg.clt.sock_type = bind.sock_type;
    cfg.clt.max_pkg_size = 1024;
    cfg.on_connect = [](rpc_pool *pool, nw_ses *ses) {
        char body[] = "C++";
        rpc_pkg pkg = {};
        pkg.command = 1;
        pkg.body = body;
        pkg.body_size = strlen(body);
        CHECK(rpc_pool_call(pool, 0, &pkg, on_reply, &the_request) == 0);
    };
    rpc_pool *pool = rpc_pool_create(&cfg);
    CHECK(pool != nullptr);

    /* the test fails if there is no reply in 10 seconds */
    nw_timer timer;
    nw_timer_set(&timer, 0.01, true, [](nw_timer *, void *privdata) {
        CHECK(++static_cast<request *>(privdata)->ticks < 1000);
    }, &the_request);
    nw_timer_start(&timer);
    nw_loop_run();
    CHECK(the_request.reply == "hello, C++");

    nw_timer_stop(&timer);
    rpc_pool_release(pool);
    rpc_svr_release(svr);
    unlink(path.c_str());
}

int main()
{
    for (auto function : linked)
        CHECK(function != nullptr);
    char name[] = "/tmp/asnw-ut-XXXXXX";
    CHECK(mkdtemp(name) != nullptr);
    dir = name;
    test_log();
    test_rpc();
    CHECK(rmdir(dir.c_str()) == 0);
    return 0;
}
