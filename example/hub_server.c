/*
 * Example: a chat server on several threads, see nw_hub.h.
 *
 *   hub_server 4 'tcp@127.0.0.1:1234'
 *   nc 127.0.0.1 1234          (in a few terminals)
 *
 * every line a client sends goes to all clients, whichever thread they
 * are on. "who" tells a client where it is, "quit" says goodbye.
 *
 * with a command line for the one who runs it (see nw_cli.h), given as a
 * last argument:
 *
 *   hub_server 4 'tcp@127.0.0.1:1234' 'cli=tcp@127.0.0.1:1235'
 *   telnet 127.0.0.1 1235      (or nc)
 *
 *   stat          what every thread has and has done
 *   list          the connections, with their ids
 *   kick <id>     close a connection
 *
 * the command line lives on the hub thread and the connections on the
 * workers: stat and list show how the hub thread asks them (nw_hub_run),
 * stat with an answer of a fixed size, list with one that is not.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "nw_hub.h"
# include "nw_cli.h"

static nw_hub *hub;
static nw_cli *cli;

/* one per worker thread, no lock needed: only that thread touches it */
static __thread uint64_t lines_handled;

static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    char *s = data;
    for (size_t i = 0; i < max; ++i) {
        if (s[i] == '\n')
            return i + 1;
    }
    return 0;
}

static void on_open(nw_ses *ses)
{
    printf("thread %d: new connection %s\n", nw_hub_index(hub), nw_sock_human_addr(&ses->peer_addr));
}

static void on_close(nw_ses *ses)
{
    printf("thread %d: connection %s closed\n", nw_hub_index(hub), nw_sock_human_addr(&ses->peer_addr));
}

static void say(nw_ses *ses, const char *text)
{
    nw_ses_send(ses, text, strlen(text));
}

/* the line is the word cmd, and nothing more than its line end */
static bool is_cmd(const void *data, size_t size, const char *cmd)
{
    const char *line = data;
    while (size > 0 && (line[size - 1] == '\n' || line[size - 1] == '\r'))
        size--;
    size_t len = strlen(cmd);
    return size == len && memcmp(line, cmd, len) == 0;
}

/* runs on the thread of this connection, at the same time as the same
 * function for connections of the other threads */
static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    char line[1200];
    int len;
    lines_handled++;

    if (is_cmd(data, size, "who")) {
        /* ses->svr is the nw_svr of this thread */
        nw_svr *svr = ses->svr;
        len = snprintf(line, sizeof(line), "you are %llu on thread %d, which has %u connections and handled %llu lines\n",
                (unsigned long long)ses->id, nw_hub_index(hub), svr->ses_count, (unsigned long long)lines_handled);
        nw_ses_send(ses, line, len);
    } else if (is_cmd(data, size, "quit")) {
        say(ses, "bye\n");
        nw_svr_shutdown(ses->svr, ses);
    } else {
        /* to everybody on every thread */
        len = snprintf(line, sizeof(line), "[%llu] %.*s", (unsigned long long)ses->id, (int)size, (char *)data);
        nw_hub_broadcast(hub, line, len);
    }
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    printf("error: %s, peer: %s\n", msg, nw_sock_human_addr(&ses->peer_addr));
}

static int on_thread_start(nw_hub *h, uint32_t index)
{
    printf("thread %u started\n", index);
    return 0;
}

/*
 * the command line. its commands run on the hub thread
 */

struct stat_req {
    /* who waits for the answer */
    uint64_t cli_id;
    /* the answer: a place for every worker, each written by its own */
    struct {
        uint32_t connections;
        uint64_t lines;
    } threads[];
};

/* on every worker: its own numbers, which only it may read */
static void on_stat_job(nw_hub *h, void *privdata)
{
    struct stat_req *req = privdata;
    int index = nw_hub_index(h);
    req->threads[index].connections = nw_hub_svr(h)->ses_count;
    req->threads[index].lines = lines_handled;
}

/* back on the hub thread, once, when every worker has written */
static void on_stat_finish(nw_hub *h, void *privdata)
{
    struct stat_req *req = privdata;
    /* the one who asked may have left meanwhile */
    nw_ses *ses = nw_svr_get(cli->raw_svr, req->cli_id);
    if (ses == NULL)
        return;
    for (uint32_t i = 0; i < h->thread_count; ++i)
        nw_cli_printf(ses, "thread %u: %u connections, %llu lines\n", i, req->threads[i].connections, (unsigned long long)req->threads[i].lines);
}

/* after on_stat_finish, or without it if the hub is released first */
static void on_stat_cleanup(nw_hub *h, void *privdata)
{
    free(privdata);
}

static void on_stat(nw_ses *ses, int argc, char *argv[])
{
    /* nothing is copied: the workers write into this block, and
     * on_stat_cleanup frees it */
    struct stat_req *req = calloc(1, sizeof(struct stat_req) + sizeof(req->threads[0]) * hub->thread_count);
    if (req == NULL)
        return;
    req->cli_id = ses->id;
    if (nw_hub_run(hub, on_stat_job, on_stat_finish, on_stat_cleanup, req) < 0) {
        nw_cli_printf(ses, "can't ask the threads\n");
        free(req);
    }
}

struct list_conn {
    uint64_t id;
    nw_addr peer;
};

struct list_req {
    uint64_t cli_id;
    /* every worker brings as many as it has */
    struct {
        uint32_t count;
        struct list_conn *conns;
    } threads[];
};

/* on every worker: a copy of what the hub thread may not look at */
static void on_list_job(nw_hub *h, void *privdata)
{
    struct list_req *req = privdata;
    nw_svr *svr = nw_hub_svr(h);
    int index = nw_hub_index(h);
    if (svr->ses_count == 0)
        return;
    struct list_conn *conns = malloc(sizeof(struct list_conn) * svr->ses_count);
    if (conns == NULL)
        return;
    uint32_t count = 0;
    nw_svr_iterator iter;
    nw_ses *ses;
    nw_svr_iter_init(&iter, svr);
    while ((ses = nw_svr_next(&iter)) != NULL && count < svr->ses_count) {
        conns[count].id = ses->id;
        conns[count].peer = ses->peer_addr;
        count++;
    }
    req->threads[index].conns = conns;
    req->threads[index].count = count;
}

static void on_list_finish(nw_hub *h, void *privdata)
{
    struct list_req *req = privdata;
    nw_ses *ses = nw_svr_get(cli->raw_svr, req->cli_id);
    if (ses == NULL)
        return;
    nw_cli_printf(ses, "%-20s %-6s %s\n", "id", "thread", "peer");
    for (uint32_t i = 0; i < h->thread_count; ++i) {
        for (uint32_t n = 0; n < req->threads[i].count; ++n) {
            struct list_conn *conn = &req->threads[i].conns[n];
            nw_cli_printf(ses, "%-20llu %-6u %s\n", (unsigned long long)conn->id, i, nw_sock_human_addr(&conn->peer));
        }
    }
}

static void on_list_cleanup(nw_hub *h, void *privdata)
{
    struct list_req *req = privdata;
    for (uint32_t i = 0; i < h->thread_count; ++i)
        free(req->threads[i].conns);
    free(req);
}

static void on_list(nw_ses *ses, int argc, char *argv[])
{
    struct list_req *req = calloc(1, sizeof(struct list_req) + sizeof(req->threads[0]) * hub->thread_count);
    if (req == NULL)
        return;
    req->cli_id = ses->id;
    if (nw_hub_run(hub, on_list_job, on_list_finish, on_list_cleanup, req) < 0) {
        nw_cli_printf(ses, "can't ask the threads\n");
        free(req);
    }
}

static void on_kick(nw_ses *ses, int argc, char *argv[])
{
    if (argc != 2) {
        nw_cli_printf(ses, "usage: kick <id>   (the id that list shows)\n");
        return;
    }
    /* by id from any thread: nothing to wait for */
    if (nw_hub_close(hub, strtoull(argv[1], NULL, 10)) < 0)
        nw_cli_printf(ses, "no such connection\n");
    else
        nw_cli_printf(ses, "asked its thread to close it\n");
}

static void cli_start(const char *addr)
{
    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    if (nw_sock_addr_parse(addr, &bind.addr, &bind.sock_type) < 0) {
        printf("parse cli bind: %s fail\n", addr);
        exit(0);
    }
    nw_cli_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cli = nw_cli_create(&cfg, NULL, NULL);
    if (cli == NULL) {
        printf("nw_cli_create fail\n");
        exit(0);
    }
    nw_cli_add_cmd(cli, "stat", "what every thread has and has done", on_stat);
    nw_cli_add_cmd(cli, "list", "the connections, with their ids", on_list);
    nw_cli_add_cmd(cli, "kick", "close a connection: kick <id>", on_kick);
    if (nw_cli_start(cli) < 0) {
        printf("nw_cli_start fail: %m\n");
        exit(0);
    }
}

int main(int argc, char *argv[])
{
    if (argc < 3) {
        printf("usage: %s threads bind... [cli=bind]\n", argv[0]);
        exit(0);
    }
    const char *cli_addr = NULL;
    if (argc > 3 && strncmp(argv[argc - 1], "cli=", 4) == 0)
        cli_addr = argv[--argc] + 4;

    int bind_count = argc - 2;
    nw_svr_bind *binds = calloc(bind_count, sizeof(nw_svr_bind));
    for (int i = 0; i < bind_count; ++i) {
        if (nw_sock_addr_parse(argv[i + 2], &binds[i].addr, &binds[i].sock_type) < 0) {
            printf("parse bind: %s fail\n", argv[i + 2]);
            exit(0);
        }
    }

    nw_hub_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.svr.bind_count = bind_count;
    cfg.svr.binds = binds;
    cfg.svr.max_pkg_size = 1024;
    cfg.svr.buf_limit = 1024;
    cfg.thread_count = atoi(argv[1]);
    cfg.queue_limit = 64 * 1024 * 1024;

    nw_hub_type type;
    memset(&type, 0, sizeof(type));
    type.svr.decode_pkg = decode_pkg;
    type.svr.on_open = on_open;
    type.svr.on_close = on_close;
    type.svr.on_recv_pkg = on_recv_pkg;
    type.svr.on_error_msg = on_error_msg;
    type.on_thread_start = on_thread_start;

    hub = nw_hub_create(&cfg, &type, NULL);
    if (hub == NULL) {
        printf("nw_hub_create fail\n");
        exit(0);
    }
    if (nw_hub_start(hub) < 0) {
        printf("nw_hub_start fail\n");
        exit(0);
    }
    free(binds);
    if (cli_addr)
        cli_start(cli_addr);

    printf("hub server start, %u threads\n", hub->thread_count);
    nw_loop_run();
    printf("hub server stop\n");

    if (cli)
        nw_cli_release(cli);
    nw_hub_release(hub);
    return 0;
}
