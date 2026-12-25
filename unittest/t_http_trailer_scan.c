/*
 * a chunked request whose trailer trickles in, one byte at a time, after a
 * big part of it came at once. framing goes on where it stopped: the bytes
 * of the trailer cost the server what the bytes of a chunk cost it, not
 * more for every byte that came before them. the request is still framed
 * and answered as it was.
 *
 * Regression (fixed): every call of decode_pkg read the trailer again from
 * its start, so a client that sent a long trailer slowly kept the loop
 * thread busy, its cost growing with the square of the trailer.
 */
# include <time.h>
# include "common.h"
# include "nw_http_svr.h"

# define BIG_SIZE 4096
# include "http_client.h"

/* what comes at once, and what comes one byte at a time */
# define PRELOAD_SIZE   128000
# define SLOW_SIZE      2000
/* a trailer line: "X-T: aaa...a\r\n". the sizes above are a number of them */
# define LINE_SIZE      100

static nw_http_svr *svr;
static int request_count;

static void on_request(nw_ses *ses, nw_http_request *req)
{
    request_count++;
    char size[32];
    int n = snprintf(size, sizeof(size), "%zu", req->body_size);
    CHECK_EQ(nw_http_reply_body(ses, 200, "text/plain", size, n), 0);
}

static double cpu_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* send it all, letting the server read while the socket is full */
static void send_all(struct client *c, const char *data, size_t size)
{
    while (size > 0) {
        ssize_t n = send(c->fd, data, size, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
            ut_run_for(0.001);
            continue;
        }
        data += n;
        size -= n;
    }
    ut_run_for(0.05);
}

/* one byte, then one turn of the loop for it. return the cpu it took */
static double send_slowly(struct client *c, const char *data, size_t size)
{
    double start = cpu_now();
    for (size_t i = 0; i < size; ++i) {
        client_send(c, data + i, 1);
        ev_run(nw_default_loop, EVRUN_NOWAIT);
    }
    return cpu_now() - start;
}

static void fill_lines(char *data, size_t size)
{
    for (size_t i = 0; i < size; i += LINE_SIZE) {
        memset(data + i, 'a', LINE_SIZE);
        memcpy(data + i, "X-T: ", 5);
        memcpy(data + i + LINE_SIZE - 2, "\r\n", 2);
    }
}

static void expect_answer(struct client *c, const char *body)
{
    struct response rsp;
    CHECK(client_read(c, &rsp, false, 5.0));
    CHECK_EQ(rsp.status, 200);
    CHECK(strcmp(rsp.body, body) == 0);
}

int main(void)
{
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_http_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_request_size = 1024 * 1024;
    /* valgrind is slow, and a request may take that long */
    cfg.request_timeout = 120;
    nw_http_svr_type st;
    memset(&st, 0, sizeof(st));
    st.on_request = on_request;
    svr = nw_http_svr_create(&cfg, &st, NULL);
    CHECK(svr != NULL);
    CHECK_EQ(nw_http_svr_start(svr), 0);
    nw_addr addr;
    CHECK_EQ(nw_sock_local_addr(svr->raw_svr->binds[0].sockfd, &addr), 0);

    const char *head = "POST /x HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n";
    char *data = malloc(PRELOAD_SIZE + SLOW_SIZE);
    char line[64];

    /* for comparison: one chunk, of which the last bytes trickle in */
    memset(data, 'b', PRELOAD_SIZE + SLOW_SIZE);
    struct client *c = client_new(&addr);
    client_puts(c, head);
    snprintf(line, sizeof(line), "%x\r\n", PRELOAD_SIZE + SLOW_SIZE);
    client_puts(c, line);
    send_all(c, data, PRELOAD_SIZE);
    double chunk_cpu = send_slowly(c, data + PRELOAD_SIZE, SLOW_SIZE);
    client_puts(c, "\r\n0\r\n\r\n");
    snprintf(line, sizeof(line), "%d", PRELOAD_SIZE + SLOW_SIZE);
    expect_answer(c, line);
    client_free(c);

    /* a trailer as long, the end of it trickling in */
    fill_lines(data, PRELOAD_SIZE + SLOW_SIZE);
    c = client_new(&addr);
    client_puts(c, head);
    client_puts(c, "5\r\nhello\r\n0\r\n");
    send_all(c, data, PRELOAD_SIZE);
    double trailer_cpu = send_slowly(c, data + PRELOAD_SIZE, SLOW_SIZE);
    client_puts(c, "\r\n");
    expect_answer(c, "5");
    client_free(c);
    CHECK_EQ(request_count, 2);

    fprintf(stderr, "cpu for %d bytes one by one: in a chunk %.3fs, in the trailer %.3fs\n",
            SLOW_SIZE, chunk_cpu, trailer_cpu);
    /* read again from its start, the trailer costs some ten times more */
    CHECK(trailer_cpu < 3 * chunk_cpu + 0.05);

    free(data);
    nw_http_svr_release(svr);
    nw_loop_release();
    return 0;
}
