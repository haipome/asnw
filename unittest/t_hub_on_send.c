/*
 * on_send of a hub: what nw_hub_send and nw_hub_broadcast bring to a
 * connection is given to the hook, on the worker of that connection, in
 * place of being sent as it is. nw_ws_svr and nw_http_svr are built on it; here
 * it is looked at on its own.
 *
 * - by id from the hub thread, from another worker, and from the own
 *   worker (then at once, before nw_hub_send returns)
 * - a broadcast: once for every connection, whoever asked
 * - the bytes themselves never reach a client: only what the hook sends
 * - an id that is gone: nothing is called
 * - the hook may close the connection, in a broadcast too
 * - nw_hub_send_raw and nw_hub_broadcast_raw go past the hook: their
 *   bytes are sent as they are
 */
# include <pthread.h>
# include "common.h"
# include "nw_hub.h"

# define THREADS 3
# define CLIENTS 9

# define ADD(var) __atomic_fetch_add(&(var), 1, __ATOMIC_SEQ_CST)
# define GET(var) __atomic_load_n(&(var), __ATOMIC_SEQ_CST)

static nw_hub *hub;
/* written by the workers */
static int wrong, hooks, closes;
static int gone_checked;
/* the calls on one worker, for that worker to look at */
static __thread int hooks_here;

static void on_send(nw_ses *ses, const void *data, size_t size)
{
    /* on the worker of the connection, where its nw_svr is */
    if (nw_hub_of(ses) != hub || nw_hub_index(hub) != (int)nw_hub_index_of(ses->id) || ses->svr != nw_hub_svr(hub))
        ADD(wrong);
    ADD(hooks);
    hooks_here++;
    char line[64];
    if (size == 5 && memcmp(data, "close", 5) == 0) {
        nw_svr_close(ses->svr, ses);
    } else if (size > 4 && size < 32 && memcmp(data, "say ", 4) == 0) {
        int len = snprintf(line, sizeof(line), "said %.*s\n", (int)size - 4, (const char *)data + 4);
        if (nw_ses_send(ses, line, len) != 0)
            ADD(wrong);
    } else {
        ADD(wrong);
    }
}

static void on_close(nw_ses *ses)
{
    ADD(closes);
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    char line[64];
    char *text = data;
    text[size - 1] = 0;
    unsigned long long peer;

    if (strcmp(text, "id") == 0) {
        int len = snprintf(line, sizeof(line), "id %llu\n", (unsigned long long)ses->id);
        CHECK_EQ(nw_ses_send(ses, line, len), 0);
    } else if (strcmp(text, "self") == 0) {
        /* the own worker: the hook has been called when this returns */
        int before = hooks_here;
        CHECK_EQ(nw_hub_send(hub, ses->id, "say self", 8), 0);
        if (hooks_here != before + 1)
            ADD(wrong);
    } else if (sscanf(text, "peer %llu", &peer) == 1) {
        CHECK_EQ(nw_hub_send(hub, peer, "say peer", 8), 0);
    } else if (strcmp(text, "rawself") == 0) {
        int before = hooks_here;
        CHECK_EQ(nw_hub_send_raw(hub, ses->id, "raw self\n", 9), 0);
        if (hooks_here != before)
            ADD(wrong);
    } else if (strcmp(text, "all") == 0) {
        CHECK_EQ(nw_hub_broadcast(hub, "say all", 7), 0);
    } else if (strcmp(text, "gone") == 0) {
        /* an id of this worker that no connection has: known at once */
        int before = hooks_here;
        CHECK_EQ(nw_hub_send(hub, ses->id + 1000000, "say gone", 8), -1);
        if (hooks_here != before)
            ADD(wrong);
        ADD(gone_checked);
    } else {
        ADD(wrong);
    }
}

/* the clients, all on the main thread */
struct client {
    nw_clt *clt;
    uint64_t id;
    int hub, self, peer, all, closed, raw_one, raw_all, raw_self;
};

static struct client clients[CLIENTS];

static void clt_on_connect(nw_ses *ses, bool result)
{
    CHECK(result);
    CHECK_EQ(nw_ses_send(ses, "id\n", 3), 0);
}

static void clt_on_close(nw_ses *ses)
{
    struct client *c = ses->privdata;
    c->closed++;
    nw_clt_stop(c->clt);
}

static void clt_on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    struct client *c = ses->privdata;
    char *text = data;
    text[size - 1] = 0;
    unsigned long long id;
    if (sscanf(text, "id %llu", &id) == 1) {
        c->id = id;
    } else if (strcmp(text, "said hub") == 0) {
        c->hub++;
    } else if (strcmp(text, "said self") == 0) {
        c->self++;
    } else if (strcmp(text, "said peer") == 0) {
        c->peer++;
    } else if (strcmp(text, "said all") == 0) {
        c->all++;
    } else if (strcmp(text, "raw one") == 0) {
        c->raw_one++;
    } else if (strcmp(text, "raw all") == 0) {
        c->raw_all++;
    } else if (strcmp(text, "raw self") == 0) {
        c->raw_self++;
    } else {
        /* "say ..." as it was given to nw_hub_send would end here */
        fprintf(stderr, "unexpected: %s\n", text);
        exit(1);
    }
}

static int sum(int offset)
{
    int total = 0;
    for (int i = 0; i < CLIENTS; ++i)
        total += *(int *)((char *)&clients[i] + offset);
    return total;
}
# define SUM(field) sum(offsetof(struct client, field))

static int have_id(void)
{
    int count = 0;
    for (int i = 0; i < CLIENTS; ++i)
        count += clients[i].id != 0;
    return count;
}

/* run the loop until cond holds, 20 seconds at most */
# define WAIT(cond) do { \
    for (int _i = 0; _i < 1000 && !(cond); ++_i) \
        ut_run_for(0.02); \
    CHECK(cond); \
} while (0)

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    nw_svr_bind bind;
    CHECK_EQ(nw_sock_addr_parse("tcp@127.0.0.1:0", &bind.addr, &bind.sock_type), 0);
    nw_hub_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.svr.bind_count = 1;
    cfg.svr.binds = &bind;
    cfg.svr.max_pkg_size = 1024;
    cfg.thread_count = THREADS;
    nw_hub_type type;
    memset(&type, 0, sizeof(type));
    type.svr.decode_pkg = ut_line_decode;
    type.svr.on_recv_pkg = on_recv_pkg;
    type.svr.on_close = on_close;
    type.on_send = on_send;
    hub = nw_hub_create(&cfg, &type, NULL);
    CHECK(hub != NULL);
    CHECK_EQ(nw_hub_start(hub), 0);

    char addr[64];
    snprintf(addr, sizeof(addr), "tcp@127.0.0.1:%d", ut_svr_port(hub->acceptor, 0));
    nw_clt_type ct;
    memset(&ct, 0, sizeof(ct));
    ct.decode_pkg = ut_line_decode;
    ct.on_recv_pkg = clt_on_recv_pkg;
    ct.on_connect = clt_on_connect;
    ct.on_close = clt_on_close;
    for (int i = 0; i < CLIENTS; ++i) {
        clients[i].clt = ut_clt(addr, &ct, 1024, 10, &clients[i]);
        CHECK_EQ(nw_clt_start(clients[i].clt), 0);
    }
    WAIT(have_id() == CLIENTS);
    CHECK_EQ(GET(hooks), 0);

    /* by id from the hub thread: each is told once, by the hook */
    for (int i = 0; i < CLIENTS; ++i)
        CHECK_EQ(nw_hub_send(hub, clients[i].id, "say hub", 7), 0);
    WAIT(SUM(hub) == CLIENTS);
    for (int i = 0; i < CLIENTS; ++i)
        CHECK_EQ(clients[i].hub, 1);
    CHECK_EQ(GET(hooks), CLIENTS);

    /* from the worker of the connection itself */
    for (int i = 0; i < CLIENTS; ++i)
        CHECK_EQ(nw_ses_send(&clients[i].clt->ses, "self\n", 5), 0);
    WAIT(SUM(self) == CLIENTS);
    CHECK_EQ(GET(hooks), 2 * CLIENTS);

    /* from a worker to a connection of another one, and of its own */
    char line[64];
    int other = -1, same = -1;
    for (int i = 1; i < CLIENTS; ++i) {
        if (nw_hub_index_of(clients[i].id) != nw_hub_index_of(clients[0].id))
            other = i;
        else
            same = i;
    }
    CHECK(other > 0 && same > 0);
    int len = snprintf(line, sizeof(line), "peer %llu\n", (unsigned long long)clients[other].id);
    CHECK_EQ(nw_ses_send(&clients[0].clt->ses, line, len), 0);
    len = snprintf(line, sizeof(line), "peer %llu\n", (unsigned long long)clients[same].id);
    CHECK_EQ(nw_ses_send(&clients[0].clt->ses, line, len), 0);
    WAIT(clients[other].peer == 1 && clients[same].peer == 1);
    CHECK_EQ(SUM(peer), 2);
    CHECK_EQ(GET(hooks), 2 * CLIENTS + 2);

    /* to all, from the hub thread and from a worker */
    CHECK_EQ(nw_hub_broadcast(hub, "say all", 7), 0);
    WAIT(SUM(all) == CLIENTS);
    CHECK_EQ(nw_ses_send(&clients[1].clt->ses, "all\n", 4), 0);
    WAIT(SUM(all) == 2 * CLIENTS);
    for (int i = 0; i < CLIENTS; ++i)
        CHECK_EQ(clients[i].all, 2);
    CHECK_EQ(GET(hooks), 4 * CLIENTS + 2);

    /* raw: past the hook, as they are, by id, to all, and on the own
     * worker */
    for (int i = 0; i < CLIENTS; ++i)
        CHECK_EQ(nw_hub_send_raw(hub, clients[i].id, "raw one\n", 8), 0);
    CHECK_EQ(nw_hub_broadcast_raw(hub, "raw all\n", 8), 0);
    CHECK_EQ(nw_ses_send(&clients[2].clt->ses, "rawself\n", 8), 0);
    WAIT(SUM(raw_one) == CLIENTS && SUM(raw_all) == CLIENTS && clients[2].raw_self == 1);
    CHECK_EQ(GET(hooks), 4 * CLIENTS + 2);

    /* nobody has this id: queued from here, refused on its own worker,
     * and the hook hears of neither */
    CHECK_EQ(nw_hub_send(hub, clients[0].id + 1000000, "say gone", 8), 0);
    CHECK_EQ(nw_ses_send(&clients[0].clt->ses, "gone\n", 5), 0);
    WAIT(GET(gone_checked) == 1);
    ut_run_for(0.1);
    CHECK_EQ(GET(hooks), 4 * CLIENTS + 2);

    /* a hook that closes: one by id */
    CHECK_EQ(nw_hub_send(hub, clients[0].id, "close", 5), 0);
    WAIT(clients[0].closed == 1);
    CHECK_EQ(SUM(closed), 1);
    CHECK_EQ(GET(hooks), 4 * CLIENTS + 3);
    /* told after it is gone: dropped */
    CHECK_EQ(nw_hub_send(hub, clients[0].id, "say hub", 7), 0);
    ut_run_for(0.1);
    CHECK_EQ(GET(hooks), 4 * CLIENTS + 3);

    /* and the rest in one broadcast, each while the others of its worker
     * are being walked */
    CHECK_EQ(nw_hub_broadcast(hub, "close", 5), 0);
    WAIT(SUM(closed) == CLIENTS);
    for (int i = 0; i < 1000 && GET(closes) < CLIENTS; ++i)
        usleep(1000);
    CHECK_EQ(GET(closes), CLIENTS);
    CHECK_EQ(GET(hooks), 5 * CLIENTS + 2);
    CHECK_EQ(GET(wrong), 0);
    CHECK_EQ(SUM(hub), CLIENTS);
    CHECK_EQ(SUM(self), CLIENTS);

    for (int i = 0; i < CLIENTS; ++i)
        nw_clt_release(clients[i].clt);
    nw_hub_release(hub);
    nw_loop_release();
    return 0;
}
