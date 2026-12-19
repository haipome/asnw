/*
 * Example: an http server.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <signal.h>

# include "nw_http.h"

/*
 * try it with:
 *   ./http_server 'tcp@127.0.0.1:8080'
 *   curl -i http://127.0.0.1:8080/
 *   curl -i -d 'some data' 'http://127.0.0.1:8080/echo?a=1'
 *
 * with a number in front of the addresses it runs on that many threads:
 *   ./http_server 4 'tcp@127.0.0.1:8080'
 * the handler is the same either way, it uses nothing but the request.
 */

static void reply_text(nw_ses *ses, int status, const char *text)
{
    nw_http_reply_body(ses, status, "text/plain", text, strlen(text));
}

/* one line for the request, then a line for each header */
static void log_request(nw_ses *ses, nw_http_request *req)
{
    printf("%s %s %s%s (%zu bytes) from %s\n", req->method, req->path,
            req->query[0] ? "?" : "", req->query, req->body_size, nw_sock_human_addr(&ses->peer_addr));
    for (uint32_t i = 0; i < req->header_count; ++i) {
        printf("    %s: %s\n", req->headers[i].name, req->headers[i].value);
    }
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
    printf("error: %s, peer: %s\n", msg, nw_sock_human_addr(&ses->peer_addr));
}

int main(int argc, char *argv[])
{
    uint32_t thread_count = 0;
    if (argc >= 2 && strspn(argv[1], "0123456789") == strlen(argv[1])) {
        thread_count = atoi(argv[1]);
        argc--;
        argv++;
    }
    if (argc < 2) {
        printf("usage: %s [threads] bind...\n", argv[0]);
        exit(0);
    }

    int bind_count = argc - 1;
    nw_svr_bind *binds = calloc(bind_count, sizeof(nw_svr_bind));
    if (binds == NULL) {
        printf("malloc fail\n");
        exit(1);
    }
    for (int i = 0; i < bind_count; ++i) {
        int ret = nw_sock_addr_parse(argv[i + 1], &binds[i].addr, &binds[i].sock_type);
        if (ret < 0) {
            printf("parse bind: %s fail: %d\n", argv[i + 1], ret);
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

    nw_http_svr *svr = nw_http_svr_create(&cfg, &type, NULL);
    if (svr == NULL) {
        printf("nw_http_svr_create fail\n");
        exit(1);
    }
    if (nw_http_svr_start(svr) < 0) {
        printf("nw_http_svr_start fail\n");
        exit(1);
    }

    printf("http server start\n");
    nw_loop_run();
    printf("http server stop\n");

    return 0;
}
