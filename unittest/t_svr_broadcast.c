/*
 * nw_svr_broadcast: the same bytes to every connection, in order. one that
 * does not read is closed when its queue is full, the others still get
 * everything; its on_close broadcasts in turn, while the first broadcast
 * is still going round, and that one goes on with the bytes it was given.
 */
# include <sys/socket.h>
# include <netinet/in.h>
# include <fcntl.h>
# include "common.h"

# define CLIENTS    3
# define NEWS       12
# define LINE_SIZE  30000

static nw_svr *svr;
static int closes;
static int overflows;
static int nested;
static bool done;

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    if (strstr(msg, "no send buf"))
        overflows++;
}

/* tell the others, from within the broadcast that closed this one */
static void on_close(nw_ses *ses)
{
    if (done)
        return;
    closes++;
    nested = nw_svr_broadcast(svr, "left\n", 5);
}

struct client {
    int fd;
    char *got;
    size_t size;
};

static void drain(struct client *c)
{
    while (true) {
        ssize_t n = recv(c->fd, c->got + c->size, NEWS * (LINE_SIZE + 1) + 64 - c->size, MSG_DONTWAIT);
        if (n <= 0)
            break;
        c->size += n;
    }
}

int main(void)
{
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 64 * 1024;
    /* a connection that does not read is full soon */
    cfg.buf_limit = 1;
    cfg.write_mem = 4096;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = ut_line_decode;
    type.on_recv_pkg = on_recv_pkg;
    type.on_error_msg = on_error_msg;
    type.on_close = on_close;
    svr = nw_svr_create(&cfg, &type, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_svr_start(svr), 0);

    /* nobody there */
    CHECK_EQ(nw_svr_broadcast(svr, "hello\n", 6), 0);

    nw_addr addr;
    CHECK_EQ(nw_sock_local_addr(svr->binds[0].sockfd, &addr), 0);
    struct client clients[CLIENTS];
    for (int i = 0; i < CLIENTS; ++i) {
        clients[i].fd = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(clients[i].fd >= 0);
        CHECK_EQ(connect(clients[i].fd, NW_SOCKADDR(&addr), sizeof(addr.in)), 0);
        clients[i].got = malloc(NEWS * (LINE_SIZE + 1) + 64);
        CHECK(clients[i].got != NULL);
        clients[i].size = 0;
    }
    /* one more that never reads, with a small window */
    int deaf = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(deaf >= 0);
    int small = 4096;
    CHECK_EQ(setsockopt(deaf, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small)), 0);
    CHECK_EQ(connect(deaf, NW_SOCKADDR(&addr), sizeof(addr.in)), 0);
    ut_run_for(0.1);
    CHECK_EQ(svr->ses_count, CLIENTS + 1);

    static char line[LINE_SIZE + 1];
    int fewer = 0;
    for (int n = 0; n < NEWS; ++n) {
        memset(line, 'a' + n, LINE_SIZE);
        line[LINE_SIZE] = '\n';
        int count = nw_svr_broadcast(svr, line, sizeof(line));
        /* everybody, or all but the deaf one once it is gone */
        CHECK(count == CLIENTS + 1 || count == CLIENTS);
        if (count == CLIENTS)
            fewer++;
        /* the line it was given is the line that went to all of them,
         * the broadcast of on_close in between or not */
        memset(line, 0, sizeof(line));
        ut_run_for(0.05);
        for (int i = 0; i < CLIENTS; ++i)
            drain(&clients[i]);
    }
    CHECK_EQ(closes, 1);
    CHECK_EQ(overflows, 1);
    CHECK_EQ(nested, CLIENTS);
    CHECK(fewer >= 1);
    CHECK_EQ(svr->ses_count, CLIENTS);

    done = true;
    /* every client: all the lines in order, and "left" once between two */
    for (int i = 0; i < CLIENTS; ++i) {
        struct client *c = &clients[i];
        ut_run_for(0.05);
        drain(c);
        CHECK_EQ(c->size, (size_t)NEWS * (LINE_SIZE + 1) + 5);
        size_t pos = 0;
        int lefts = 0;
        for (int n = 0; n < NEWS; ++n) {
            if (pos + 5 <= c->size && memcmp(c->got + pos, "left\n", 5) == 0) {
                lefts++;
                pos += 5;
            }
            CHECK(pos + LINE_SIZE + 1 <= c->size);
            for (int k = 0; k < LINE_SIZE; ++k)
                CHECK_EQ(c->got[pos + k], 'a' + n);
            CHECK_EQ(c->got[pos + LINE_SIZE], '\n');
            pos += LINE_SIZE + 1;
        }
        if (pos + 5 <= c->size && memcmp(c->got + pos, "left\n", 5) == 0) {
            lefts++;
            pos += 5;
        }
        CHECK_EQ(lefts, 1);
        CHECK_EQ(pos, c->size);
        close(c->fd);
        free(c->got);
    }
    close(deaf);
    ut_run_for(0.05);
    nw_svr_release(svr);
    return 0;
}
