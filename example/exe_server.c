/*
 * Example: counters behind a nw_hub, each owned by one thread, see nw_exe.h.
 *
 *   exe_server 4 2 'tcp@127.0.0.1:1234'      4 network threads, 2 exes
 *   nc 127.0.0.1 1234
 *
 *   add apples 3        ->  apples = 3
 *   add apples -1       ->  apples = 2
 *   get apples          ->  apples = 2
 *
 * the network threads only read and write: every request goes to an exe,
 * chosen by the name of the counter, so that one counter is always in the
 * hands of the same thread and needs no lock. the exe does the work and
 * answers by the id of the connection. ctrl-c ends it, in the order that
 * a hub and its exes have to be ended in.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <signal.h>
# include <inttypes.h>

# include "nw_hub.h"
# include "nw_exe.h"
# include "nw_timer.h"

# define MAX_NAME 32

static nw_hub *hub;
static nw_exe **exes;
static struct shard *shards;
static int exe_count;

/* what a network thread hands to an exe: copied into its queue, so it
 * holds no pointers */
struct request {
    /* whom to answer */
    uint64_t id;
    int64_t delta;
    char name[MAX_NAME];
};

/* ---- on the thread of an exe ---- */

struct counter {
    char name[MAX_NAME];
    int64_t value;
    struct counter *next;
};

/* what one exe owns. nobody else looks at it, so there is no lock */
struct shard {
    int index;
    struct counter *counters;
    uint32_t counter_count;
    uint64_t tasks;
    nw_timer timer;
};

/* an exe is a loop thread: a timer of its own works as on any other */
static void on_timer(nw_timer *timer, void *privdata)
{
    nw_exe *exe = privdata;
    struct shard *shard = exe->privdata;
    uint32_t waiting;
    size_t bytes;
    nw_exe_pending(exe, &waiting, &bytes);
    printf("exe %d: %u counters, %"PRIu64" tasks done, %u waiting (%zu bytes)\n",
            shard->index, shard->counter_count, shard->tasks, waiting, bytes);
}

static int on_thread_start(nw_exe *exe)
{
    struct shard *shard = exe->privdata;
    nw_timer_set(&shard->timer, 10.0, true, on_timer, exe);
    nw_timer_start(&shard->timer);
    return 0;
}

/* the counter of that name, made on first use; NULL if memory runs out */
static struct counter *counter_get(struct shard *shard, const char *name)
{
    struct counter *counter = shard->counters;
    while (counter && strcmp(counter->name, name) != 0)
        counter = counter->next;
    if (counter)
        return counter;

    counter = calloc(1, sizeof(struct counter));
    if (counter == NULL)
        return NULL;
    strcpy(counter->name, name);
    counter->next = shard->counters;
    shard->counters = counter;
    shard->counter_count++;
    return counter;
}

static void on_task(nw_exe *exe, void *data, size_t size)
{
    struct shard *shard = exe->privdata;
    struct request *req = data;
    shard->tasks++;

    struct counter *counter = counter_get(shard, req->name);
    if (counter == NULL)
        return;
    counter->value += req->delta;

    /* the connection is on a network thread: by id, from any thread */
    char line[128];
    int len = snprintf(line, sizeof(line), "%s = %"PRId64"\n", counter->name, counter->value);
    nw_hub_send(hub, req->id, line, len);
}

static void on_thread_stop(nw_exe *exe)
{
    struct shard *shard = exe->privdata;
    nw_timer_stop(&shard->timer);
    while (shard->counters) {
        struct counter *next = shard->counters->next;
        free(shard->counters);
        shard->counters = next;
    }
}

/* ---- on the network threads ---- */

static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    char *end = memchr(data, '\n', max);
    return end ? end - (char *)data + 1 : 0;
}

/* the same name always goes to the same exe */
static nw_exe *exe_for(const char *name)
{
    uint32_t hash = 5381;
    for (const char *s = name; *s; ++s)
        hash = hash * 33 + (unsigned char)*s;
    return exes[hash % exe_count];
}

static void say(nw_ses *ses, const char *text)
{
    nw_ses_send(ses, text, strlen(text));
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    char *line = data;
    line[size - 1] = 0;

    struct request req;
    memset(&req, 0, sizeof(req));
    req.id = ses->id;
    long long delta = 0;
    if (sscanf(line, "add %31s %lld", req.name, &delta) == 2) {
        req.delta = delta;
    } else if (sscanf(line, "get %31s", req.name) != 1) {
        say(ses, "usage: add <name> <number>, get <name>\n");
        return;
    }

    /* -1: its queue is full. to say so is one way to deal with it; to
     * stop reading from this connection for a while is the other */
    if (nw_exe_add(exe_for(req.name), &req, sizeof(req)) < 0)
        say(ses, "busy\n");
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    printf("error: %s, peer: %s\n", msg, nw_sock_human_addr(&ses->peer_addr));
}

/* on this thread, in its loop: any function may be called here */
static void on_signal(int signum, void *privdata)
{
    nw_hub_stop(hub);
    nw_loop_break();
}

/* at least one exe, each with a shard of its own: their threads start here */
static void start_exes(int count)
{
    exe_count = count < 1 ? 1 : count;
    exes = calloc(exe_count, sizeof(nw_exe *));
    shards = calloc(exe_count, sizeof(struct shard));
    nw_exe_cfg exe_cfg;
    memset(&exe_cfg, 0, sizeof(exe_cfg));
    /* worth it when requests come in quick succession, see nw_exe.h */
    exe_cfg.spin_timeout = 50e-6;
    nw_exe_type exe_type;
    memset(&exe_type, 0, sizeof(exe_type));
    exe_type.on_thread_start = on_thread_start;
    exe_type.on_task = on_task;
    exe_type.on_thread_stop = on_thread_stop;
    for (int i = 0; i < exe_count; ++i) {
        shards[i].index = i;
        exes[i] = nw_exe_create(&exe_cfg, &exe_type, &shards[i]);
        if (exes[i] == NULL) {
            printf("nw_exe_create fail\n");
            exit(0);
        }
    }
}

int main(int argc, char *argv[])
{
    if (argc != 4) {
        printf("usage: %s threads exes bind\n", argv[0]);
        exit(0);
    }
    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    if (nw_sock_addr_parse(argv[3], &bind.addr, &bind.sock_type) < 0) {
        printf("parse bind: %s fail\n", argv[3]);
        exit(0);
    }

    /* the exes first: the network threads add to them from their first request on */
    start_exes(atoi(argv[2]));

    nw_hub_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.svr.bind_count = 1;
    cfg.svr.binds = &bind;
    cfg.svr.max_pkg_size = 1024;
    cfg.thread_count = atoi(argv[1]);
    nw_hub_type type;
    memset(&type, 0, sizeof(type));
    type.svr.decode_pkg = decode_pkg;
    type.svr.on_recv_pkg = on_recv_pkg;
    type.svr.on_error_msg = on_error_msg;
    hub = nw_hub_create(&cfg, &type, NULL);
    if (hub == NULL || nw_hub_start(hub) < 0) {
        printf("nw_hub_create or nw_hub_start fail\n");
        exit(0);
    }

    nw_loop_signal(SIGINT, on_signal, NULL);
    nw_loop_signal(SIGTERM, on_signal, NULL);

    printf("exe server start, %u network threads, %d exes\n", hub->thread_count, exe_count);
    nw_loop_run();
    printf("exe server stop\n");

    /* the network threads add to the exes, and the exes answer through
     * the hub: neither can go first. stop the exes, which do what they
     * have taken and say no from then on, release the hub, release the
     * exes */
    for (int i = 0; i < exe_count; ++i)
        nw_exe_stop(exes[i]);
    nw_hub_release(hub);
    for (int i = 0; i < exe_count; ++i)
        nw_exe_release(exes[i]);
    free(exes);
    free(shards);
    nw_loop_release();
    return 0;
}
