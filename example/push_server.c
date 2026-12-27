/*
 * Example: a websocket push server on several threads.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <signal.h>
# include <unistd.h>
# include <pthread.h>
# include "nw_ws_svr.h"

/*
 * clients subscribe to topics with "sub <topic>". a thread of its own (the
 * place of a kafka consumer) publishes a message for a topic now and then:
 * nw_hub_post hands it to every worker once, and each worker sends it to
 * those of its own connections that subscribed. each worker keeps that
 * table itself, so only its thread touches it and nothing is locked. a
 * message is compressed once, by the thread that publishes.
 *
 * try it with:
 *   ./push_server 4 'tcp@127.0.0.1:8081'
 * and in the console of a browser tab:
 *   ws = new WebSocket("ws://127.0.0.1:8081/");
 *   ws.onmessage = e => console.log(e.data);
 *   ws.onopen = () => ws.send("sub 1");
 */

# define MAX_TOPICS 256

/* what is posted: this header, then the plain message, then the same
 * compressed (if it got smaller). 16 bytes, so what follows stays
 * aligned and the header can be read in place on the workers */
struct push {
    uint32_t topic;
    uint32_t plain_size;
    uint32_t deflated_size;
    uint32_t reserved;
};

/* the subscribers of one topic, on one worker */
struct topic {
    nw_ses **ses;
    uint32_t count;
    uint32_t cap;
};

/* per worker: only its own thread touches it, no lock */
static __thread struct topic topics[MAX_TOPICS];

/* per connection: the topics it subscribed to */
struct client {
    uint8_t subscribed[MAX_TOPICS / 8];
};

static nw_ws_svr *svr;
/* set to 0, from the main thread, to stop the feed */
static int feeding = 1;

/* ---- the caller: a thread of its own ---- */

/* plain compressed, if it is long enough to try and comes out smaller;
 * otherwise NULL and *size 0. free it after use */
static void *deflate_if_smaller(const void *plain, size_t plain_size, size_t *size)
{
    *size = 0;
    if (plain_size < 256)
        return NULL;
    void *deflated = nw_ws_deflate(plain, plain_size, 0, size);
    if (deflated == NULL || *size >= plain_size) {
        free(deflated);
        *size = 0;
        return NULL;
    }
    return deflated;
}

/* one message for every subscriber of a topic, on all the workers */
static int publish(uint32_t topic, const void *plain, size_t plain_size)
{
    /* compress once here, not once per worker or per connection */
    size_t deflated_size;
    void *deflated = deflate_if_smaller(plain, plain_size, &deflated_size);

    /* put together in a buffer of this thread: nw_hub_post copies it, so
     * it can be used again right after the call */
    static __thread char *buf;
    static __thread size_t buf_size;
    size_t size = sizeof(struct push) + plain_size + deflated_size;
    if (size > buf_size) {
        char *bigger = realloc(buf, size);
        if (bigger == NULL) {
            free(deflated);
            return -1;
        }
        buf = bigger;
        buf_size = size;
    }
    struct push *head = (struct push *)buf;
    head->topic = topic;
    head->plain_size = plain_size;
    head->deflated_size = deflated_size;
    head->reserved = 0;
    memcpy(buf + sizeof(*head), plain, plain_size);
    if (deflated)
        memcpy(buf + sizeof(*head) + plain_size, deflated, deflated_size);
    free(deflated);

    /* -1: some worker did not get it (queue_limit, memory), the others
     * did. don't post it again: those would get it twice */
    return nw_hub_post(svr->hub, buf, size);
}

static void *feed(void *arg)
{
    char text[128];
    for (uint64_t n = 1; __atomic_load_n(&feeding, __ATOMIC_RELAXED); ++n) {
        uint32_t topic = n % 4;
        int len = snprintf(text, sizeof(text), "{\"topic\":%u,\"n\":%llu}", topic, (unsigned long long)n);
        if (publish(topic, text, len) < 0)
            fprintf(stderr, "message %llu missed some workers\n", (unsigned long long)n);
        usleep(100000);
    }
    return NULL;
}

/* ---- the workers ---- */

static void on_hub_post(nw_ws_svr *worker, uint32_t index, const void *data, size_t size)
{
    const struct push *head = data;
    if (size < sizeof(*head) || head->topic >= MAX_TOPICS)
        return;
    const char *plain = (const char *)(head + 1);
    const char *deflated = head->deflated_size ? plain + head->plain_size : NULL;
    struct topic *t = &topics[head->topic];
    /* a send that fails closes that connection, but not before this has
     * returned: no on_close changes the list during the walk */
    for (uint32_t i = 0; i < t->count; ++i)
        nw_ws_send_deflated(t->ses[i], false, plain, head->plain_size, deflated, head->deflated_size);
}

static bool is_subscribed(struct client *c, uint32_t topic)
{
    return c->subscribed[topic / 8] & (1 << (topic % 8));
}

static void set_subscribed(struct client *c, uint32_t topic)
{
    c->subscribed[topic / 8] |= 1 << (topic % 8);
}

static int subscribe(nw_ses *ses, uint32_t topic)
{
    struct client *c = nw_ws_privdata(ses);
    if (is_subscribed(c, topic))
        return 0;
    struct topic *t = &topics[topic];
    if (t->count == t->cap) {
        uint32_t cap = t->cap ? t->cap * 2 : 16;
        nw_ses **bigger = realloc(t->ses, cap * sizeof(nw_ses *));
        if (bigger == NULL)
            return -1;
        t->ses = bigger;
        t->cap = cap;
    }
    /* the pointer is safe to keep: on_close takes it out, on this thread */
    t->ses[t->count++] = ses;
    set_subscribed(c, topic);
    return 0;
}

static void on_message(nw_ses *ses, bool binary, void *data, size_t size)
{
    unsigned topic;
    if (!binary && sscanf(data, "sub %u", &topic) == 1 && topic < MAX_TOPICS)
        nw_ws_send_text(ses, subscribe(ses, topic) == 0 ? "ok" : "error");
}

/* the last subscriber moves into the place of the one that goes */
static void topic_remove(struct topic *t, nw_ses *ses)
{
    for (uint32_t i = 0; i < t->count; ++i) {
        if (t->ses[i] == ses) {
            t->ses[i] = t->ses[--t->count];
            return;
        }
    }
}

static void on_close(nw_ses *ses)
{
    struct client *c = nw_ws_privdata(ses);
    for (uint32_t topic = 0; topic < MAX_TOPICS; ++topic) {
        if (is_subscribed(c, topic))
            topic_remove(&topics[topic], ses);
    }
}

static void *on_privdata_alloc(void *s)
{
    return calloc(1, sizeof(struct client));
}

static void on_privdata_free(void *s, void *privdata)
{
    free(privdata);
}

static void on_thread_stop(nw_ws_svr *worker, uint32_t index)
{
    for (uint32_t topic = 0; topic < MAX_TOPICS; ++topic)
        free(topics[topic].ses);
}

/* ---- main ---- */

static void on_term(int signum, void *privdata)
{
    /* the clients are told that the server goes, and not cut off */
    nw_ws_svr_shutdown(svr);
    nw_loop_break_later(NW_WS_SHUTDOWN_TIMEOUT);
}

int main(int argc, char *argv[])
{
    if (argc != 3)
        return 1;
    nw_svr_bind bind;
    if (nw_sock_addr_parse(argv[2], &bind.addr, &bind.sock_type) < 0)
        return 1;

    nw_ws_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.thread_count = atoi(argv[1]);
    cfg.buf_limit = 16;
    cfg.deflate = true;
    /* the library compresses nothing itself: publish does, once */
    cfg.deflate_min_size = 0;

    nw_ws_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_message = on_message;
    type.on_close = on_close;
    type.on_privdata_alloc = on_privdata_alloc;
    type.on_privdata_free = on_privdata_free;
    type.on_thread_stop = on_thread_stop;
    type.on_hub_post = on_hub_post;

    /* with threads only: without, svr->hub is NULL */
    if (cfg.thread_count == 0)
        return 1;
    svr = nw_ws_svr_create(&cfg, &type, NULL);
    if (svr == NULL || nw_ws_svr_start(svr) < 0)
        return 1;

    pthread_t thread;
    if (pthread_create(&thread, NULL, feed, NULL) != 0)
        return 1;

    nw_loop_signal(SIGTERM, on_term, NULL);
    nw_loop_signal(SIGINT, on_term, NULL);
    nw_loop_run();

    /* the feed thread stops first: nobody may post to a hub being released */
    __atomic_store_n(&feeding, 0, __ATOMIC_RELAXED);
    pthread_join(thread, NULL);
    nw_ws_svr_release(svr);
    nw_loop_release();
    return 0;
}
