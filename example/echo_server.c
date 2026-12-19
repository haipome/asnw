/*
 * Example: an echo server on any number of addresses, of any kind: every
 * line that comes in goes back.
 *
 *   echo_server 'tcp@127.0.0.1:1234' 'udp@127.0.0.1:1234' 'stream@/tmp/echo.sock' \
 *       'dgram@/tmp/echo.dgram' 'seqpacket@/tmp/echo.seq'
 *
 * and to talk to it, one line at a time:
 *
 *   nc 127.0.0.1 1234                                tcp
 *   nc -u 127.0.0.1 1234                             udp
 *   nc -U /tmp/echo.sock                             unix stream
 *   nc -uU /tmp/echo.dgram                           unix dgram
 *   socat - UNIX-CONNECT:/tmp/echo.seq,type=5        unix seqpacket
 *
 * a datagram is answered to the address it came from: a unix dgram client
 * needs one of its own (nc -uU binds one by itself).
 */

# include <stdio.h>
# include <stdlib.h>

# include "nw_svr.h"
# include "nw_timer.h"

int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    char *s = data;
    for (size_t i = 0; i < max; ++i) {
        if (s[i] == '\n')
            return i + 1;
    }
    return 0;
}

void on_open(nw_ses *ses)
{
    printf("new connection from: %s\n", nw_sock_human_addr(&ses->peer_addr));
}

void on_close(nw_ses *ses)
{
    printf("connection: %s close\n", nw_sock_human_addr(&ses->peer_addr));
}

void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    printf("from: %s recv: %zu: %.*s", nw_sock_human_addr(&ses->peer_addr), size, (int)size, (const char *)data);
    if (nw_ses_send(ses, data, size) < 0) {
        printf("nw_ses_send fail\n");
    }
}

void on_error_msg(nw_ses *ses, const char *msg)
{
    printf("error: %s, peer: %s\n", msg, nw_sock_human_addr(&ses->peer_addr));
}

void on_timer(nw_timer *timer, void *privdata)
{
    nw_svr *svr = (nw_svr *)privdata;
    printf("clt count: %u\n", svr->ses_count);
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        printf("usage: %s bind...\n", argv[0]);
        exit(0);
    }

    int bind_count = argc - 1;
    nw_svr_bind *binds = malloc(sizeof(nw_svr_bind) * bind_count);
    if (binds == NULL) {
        printf("malloc fail\n");
        exit(0);
    }
    memset(binds, 0, sizeof(nw_svr_bind) * bind_count);
    for (int i = 0; i < bind_count; ++i) {
        int ret = nw_sock_addr_parse(argv[i + 1], &binds[i].addr, &binds[i].sock_type);
        if (ret < 0) {
            printf("parse bind: %s fail: %d\n", argv[i + 1], ret);
            exit(0);
        }
    }

    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = bind_count;
    cfg.binds = binds;
    cfg.max_pkg_size = 10240;

    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = decode_pkg;
    type.on_open = on_open;
    type.on_close = on_close;
    type.on_recv_pkg = on_recv_pkg;
    type.on_error_msg = on_error_msg;

    nw_svr *svr = nw_svr_create(&cfg, &type, NULL);
    if (svr == NULL) {
        printf("nw_svr_create fail\n");
        exit(0);
    }
    if (nw_svr_start(svr) < 0) {
        printf("nw_svr_start fail: %m\n");
        exit(1);
    }

    nw_timer timer;
    nw_timer_set(&timer, 5.0, true, on_timer, svr);
    nw_timer_start(&timer);

    printf("echo server start\n");
    nw_loop_run();
    printf("echo server stop\n");

    return 0;
}
