/*
 * Description: example: ut_rpc echo server on any number of addresses
 *     History: yang@haipo.me, 2016/03/30, create
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <assert.h>
# include <error.h>
# include <errno.h>

# include "ut_rpc_svr.h"

void on_open(nw_ses *ses)
{
    printf("new connection from: %s\n", nw_sock_human_addr(&ses->peer_addr));
}

void on_close(nw_ses *ses)
{
    printf("connection: %s close\n", nw_sock_human_addr(&ses->peer_addr));
}

void on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    rpc_send(ses, pkg);
}

/* what went wrong, and why a connection was closed */
void on_error_msg(nw_ses *ses, const char *msg)
{
    printf("error: %s, peer: %s\n", msg, nw_sock_human_addr(&ses->peer_addr));
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        printf("usage: %s bind...\n", argv[0]);
        exit(0);
    }

    int bind_count = argc - 1;
    nw_svr_bind *binds = malloc(sizeof(nw_svr_bind) * bind_count);
    assert(binds != NULL);
    memset(binds, 0, sizeof(nw_svr_bind) * bind_count);
    for (int i = 0; i < bind_count; ++i) {
        int ret = nw_sock_addr_parse(argv[i + 1], &binds[i].addr, &binds[i].sock_type);
        if (ret < 0) {
            printf("parse bind: %s fail: %d\n", argv[i + 1], ret);
            exit(0);
        }
    }

    rpc_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_pkg_size = 1024 * 1024;
    cfg.bind_count = bind_count;
    cfg.binds = binds;

    rpc_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_recv_pkg = on_recv_pkg;
    type.on_open = on_open;
    type.on_close = on_close;
    type.on_error_msg = on_error_msg;

    rpc_svr *svr = rpc_svr_create(&cfg, &type, NULL);
    if (svr == NULL)
        error(1, errno, "rpc_svr_create fail");
    if (rpc_svr_start(svr) < 0)
        error(1, errno, "rpc_svr_start fail");

    nw_loop_run();

    return 0;
}
