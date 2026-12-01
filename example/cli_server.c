/*
 * Description: example: an echo server with a command line for the one
 *              who runs it.
 *              cli_server 'tcp@127.0.0.1:1234' 'tcp@127.0.0.1:1235'
 *              nc 127.0.0.1 1234            the service, in a few terminals
 *              telnet 127.0.0.1 1235        the command line (or nc)
 *
 * the second address is the command line. type help there, then:
 *
 *   stat          how many connections, how many lines so far
 *   list          every connection with its id and where it comes from
 *   kick <id>     close one of them
 *   say <text>    send a line to all of them
 *
 * the commands run on the same thread as the server, so they look at its
 * connections and change them directly.
 *
 * the command line has no password: it listens on 127.0.0.1 here, and
 * 'stream@/tmp/echo.cli' (nc -U /tmp/echo.cli) is better still.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <inttypes.h>

# include "nw_svr.h"
# include "nw_cli.h"

static nw_svr *svr;
static uint64_t line_count;

/* ---- the service: an echo ---- */

static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    char *end = memchr(data, '\n', max);
    return end ? end - (char *)data + 1 : 0;
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    line_count++;
    nw_ses_send(ses, data, size);
}

/* ---- the commands ---- */

static void on_stat(nw_ses *ses, int argc, char *argv[])
{
    nw_cli_printf(ses, "connections: %u, lines: %" PRIu64 "\n", svr->ses_count, line_count);
}

static void on_list(nw_ses *ses, int argc, char *argv[])
{
    /* put together first and sent once: after a send that fails the
     * session of the command line must not be used again */
    char *text = NULL;
    size_t size = 0;
    FILE *out = open_memstream(&text, &size);
    if (out == NULL)
        return;
    nw_svr_iterator iter;
    nw_svr_iter_init(&iter, svr);
    nw_ses *conn;
    while ((conn = nw_svr_next(&iter)) != NULL)
        fprintf(out, "%" PRIu64 "  %s\n", conn->id, nw_sock_human_addr(&conn->peer_addr));
    fclose(out);
    if (size > 0)
        nw_ses_send(ses, text, size);
    free(text);
}

static void on_kick(nw_ses *ses, int argc, char *argv[])
{
    if (argc != 2) {
        nw_cli_printf(ses, "usage: kick <id>\n");
        return;
    }
    nw_ses *conn = nw_svr_get(svr, strtoull(argv[1], NULL, 10));
    if (conn == NULL) {
        nw_cli_printf(ses, "no such connection\n");
        return;
    }
    nw_svr_close(svr, conn);
    nw_cli_printf(ses, "closed\n");
}

static void on_say(nw_ses *ses, int argc, char *argv[])
{
    if (argc != 2) {
        nw_cli_printf(ses, "usage: say <text>   (in quotes if it has blanks)\n");
        return;
    }
    char line[1100];
    int len = snprintf(line, sizeof(line), "%.1000s\n", argv[1]);
    uint32_t count = 0;
    nw_svr_iterator iter;
    nw_svr_iter_init(&iter, svr);
    nw_ses *conn;
    while ((conn = nw_svr_next(&iter)) != NULL) {
        if (nw_ses_send(conn, line, len) == 0)
            count++;
    }
    nw_cli_printf(ses, "sent to %u\n", count);
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    printf("error: %s, peer: %s\n", msg, nw_sock_human_addr(&ses->peer_addr));
}

int main(int argc, char *argv[])
{
    if (argc != 3) {
        printf("usage: %s bind cli-bind\n", argv[0]);
        exit(0);
    }

    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    if (nw_sock_addr_parse(argv[1], &bind.addr, &bind.sock_type) < 0) {
        printf("parse bind: %s fail\n", argv[1]);
        exit(0);
    }
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 1024;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = decode_pkg;
    type.on_recv_pkg = on_recv_pkg;
    type.on_error_msg = on_error_msg;
    svr = nw_svr_create(&cfg, &type, NULL);
    if (svr == NULL || nw_svr_start(svr) < 0) {
        printf("server start fail: %m\n");
        exit(1);
    }

    nw_svr_bind cli_bind;
    memset(&cli_bind, 0, sizeof(cli_bind));
    if (nw_sock_addr_parse(argv[2], &cli_bind.addr, &cli_bind.sock_type) < 0) {
        printf("parse cli-bind: %s fail\n", argv[2]);
        exit(0);
    }
    nw_cli_cfg cli_cfg;
    memset(&cli_cfg, 0, sizeof(cli_cfg));
    cli_cfg.bind_count = 1;
    cli_cfg.binds = &cli_bind;
    nw_cli_type cli_type;
    memset(&cli_type, 0, sizeof(cli_type));
    cli_type.on_error_msg = on_error_msg;
    nw_cli *cli = nw_cli_create(&cli_cfg, &cli_type, NULL);
    if (cli == NULL) {
        printf("nw_cli_create fail\n");
        exit(1);
    }
    nw_cli_add_cmd(cli, "stat", "connections and lines so far", on_stat);
    nw_cli_add_cmd(cli, "list", "the connections", on_list);
    nw_cli_add_cmd(cli, "kick", "close a connection: kick <id>", on_kick);
    nw_cli_add_cmd(cli, "say", "send a line to every connection: say <text>", on_say);
    if (nw_cli_start(cli) < 0) {
        printf("nw_cli_start fail: %m\n");
        exit(1);
    }

    printf("server start\n");
    nw_loop_run();
    printf("server stop\n");

    nw_cli_release(cli);
    nw_svr_release(svr);
    nw_loop_release();

    return 0;
}
