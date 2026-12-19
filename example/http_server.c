/*
 * Example: an http server, and its log.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <signal.h>

# include "nw_http.h"
# include "nw_log.h"

/*
 * try it with:
 *   ./http_server 'tcp@127.0.0.1:8080'
 *   curl -i http://127.0.0.1:8080/
 *   curl -i -d 'some data' 'http://127.0.0.1:8080/echo?a=1'
 *
 * with a number in front of the addresses it runs on that many threads:
 *   ./http_server 4 'tcp@127.0.0.1:8080'
 * the handler is the same either way, it uses nothing but the request.
 *
 * the log: a line for each request, on the thread that has it, at no cost
 * to it but a copy. to stderr; with 'log=logs/http', to a file of each day,
 * logs/http.20261219.log, kept 7 days:
 *   ./http_server 4 'tcp@127.0.0.1:8080' 'log=logs/http'
 *   tail -f logs/http.*.log
 * the headers of a request are logged at debug, which is off: one level
 * more, and one less, while it runs:
 *   kill -USR1 <pid>      notice, then debug: the headers too
 *   kill -USR2 <pid>      back
 */

static nw_http_svr *svr;

static void reply_text(nw_ses *ses, int status, const char *text)
{
    nw_http_reply_body(ses, status, "text/plain", text, strlen(text));
}

/* a line for the request, and one for each header at debug */
static void log_request(nw_ses *ses, nw_http_request *req)
{
    log_info("%s %s%s%s (%zu bytes) from %s", req->method, req->path, req->query[0] ? "?" : "", req->query,
            req->body_size, nw_sock_human_addr(&ses->peer_addr));
    for (uint32_t i = 0; i < req->header_count; ++i)
        log_debug("    %s: %s", req->headers[i].name, req->headers[i].value);
}

/* /: a greeting */
static void page_hello(nw_ses *ses)
{
    reply_text(ses, 200, "hello, this is asnw\n");
}

/* /echo: send the request body back, with its content type */
static void page_echo(nw_ses *ses, nw_http_request *req)
{
    const char *type = nw_http_get_header(req, "Content-Type");
    nw_http_response rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.status = 200;
    nw_http_add_header(&rsp, "Content-Type", type ? type : "application/octet-stream");
    rsp.body = req->body;
    rsp.body_size = req->body_size;
    nw_http_reply(ses, &rsp);
}

/* the routes, and nothing else: each page answers by itself */
static void on_request(nw_ses *ses, nw_http_request *req)
{
    log_request(ses, req);

    if (strcmp(req->path, "/") == 0)
        page_hello(ses);
    else if (strcmp(req->path, "/echo") == 0)
        page_echo(ses, req);
    else
        reply_text(ses, 404, "no such page\n");
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    log_error("%s, peer: %s", msg, nw_sock_human_addr(&ses->peer_addr));
}

/*
 * signals
 */

/* in the loop, not in a handler: it may log */
static void on_level(int signum, void *privdata)
{
    if (signum == SIGUSR1)
        nw_log_level_up();
    else
        nw_log_level_down();
    log_info("levels now %#x", nw_log_levels);
}

static void on_stop(int signum, void *privdata)
{
    log_info("signal %d, stopping", signum);
    nw_http_svr_stop(svr);
    nw_loop_break();
}

/* a crash: in the handler itself, the lines in the buffers, then the stack.
 * SA_RESETHAND: the fault comes again when it returns, and ends the process */
static void on_crash(int signum)
{
    nw_log_flush_all_signal();
    nw_log_backtrace_signal(nw_log_default);
}

static void catch_crashes(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_crash;
    sa.sa_flags = SA_RESETHAND;
    int signals[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT };
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i)
        sigaction(signals[i], &sa, NULL);
}

/* a file of each day, kept 7 days; the id of the thread on each line, as
 * the requests are on several */
static nw_log *open_log(const char *path)
{
    nw_log_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.path = path;
    cfg.rotate = NW_LOG_ROTATE_BY_DAY;
    cfg.keep = 7;
    cfg.thread_id = true;
    return nw_log_create(&cfg);
}

int main(int argc, char *argv[])
{
    uint32_t thread_count = 0;
    if (argc >= 2 && strspn(argv[1], "0123456789") == strlen(argv[1])) {
        thread_count = atoi(argv[1]);
        argc--;
        argv++;
    }
    /* log=path, wherever it is */
    const char *log_path = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strncmp(argv[i], "log=", 4) == 0) {
            log_path = argv[i] + 4;
            argv[i--] = argv[--argc];
        }
    }
    if (argc < 2) {
        printf("usage: %s [threads] bind... ['log=path']\n", argv[0]);
        exit(0);
    }

    /* before the threads of the server, which log at once */
    if (log_path) {
        nw_log_default = open_log(log_path);
        if (nw_log_default == NULL) {
            printf("log: can't open %s\n", log_path);
            exit(1);
        }
    }
    catch_crashes();

    int bind_count = argc - 1;
    nw_svr_bind *binds = calloc(bind_count, sizeof(nw_svr_bind));
    if (binds == NULL) {
        log_fatal("malloc fail");
        exit(1);
    }
    for (int i = 0; i < bind_count; ++i) {
        int ret = nw_sock_addr_parse(argv[i + 1], &binds[i].addr, &binds[i].sock_type);
        if (ret < 0) {
            log_fatal("parse bind: %s fail: %d", argv[i + 1], ret);
            exit(1);
        }
    }

    nw_http_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.thread_count = thread_count;
    cfg.bind_count = bind_count;
    cfg.binds = binds;

    nw_http_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_request = on_request;
    type.on_error_msg = on_error_msg;

    svr = nw_http_svr_create(&cfg, &type, NULL);
    if (svr == NULL) {
        log_fatal("nw_http_svr_create fail");
        exit(1);
    }
    if (nw_http_svr_start(svr) < 0) {
        log_fatal("nw_http_svr_start fail");
        exit(1);
    }

    nw_loop_signal(SIGUSR1, on_level, NULL);
    nw_loop_signal(SIGUSR2, on_level, NULL);
    nw_loop_signal(SIGINT, on_stop, NULL);
    nw_loop_signal(SIGTERM, on_stop, NULL);

    log_info("http server start, %u threads", thread_count);
    nw_loop_run();
    log_info("http server stop");

    /* the server first: its threads log; then the log */
    nw_http_svr_release(svr);
    free(binds);
    nw_log_release(nw_log_default);
    nw_loop_release();
    return 0;
}
