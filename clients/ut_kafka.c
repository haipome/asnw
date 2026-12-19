/*
 * Kafka on the loop, see ut_kafka.h.
 */

# define _GNU_SOURCE     /* pipe2 */
# include <stdio.h>
# include <stdarg.h>
# include <time.h>
# include <stdlib.h>
# include <string.h>
# include <unistd.h>
# include <fcntl.h>
# include <errno.h>
# include <syslog.h>

# include "nw_loop.h"
# include "nw_timer.h"
# include "ut_kafka.h"

# define DEFAULT_TIMEOUT        30.0
# define DEFAULT_FLUSH_TIMEOUT  5.0
/* after a purge: how long the callbacks of what was purged may take to come */
# define PURGE_WAIT_MS          1000
# define DEFAULT_BATCH          1000
/* a consumer polls at least this often, messages or not, as librdkafka asks
 * for it within max.poll.interval.ms */
# define POLL_INTERVAL          1.0

typedef void (*on_error_fn)(const char *message);

static void tell(on_error_fn on_error, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void tell(on_error_fn on_error, const char *fmt, ...)
{
    if (on_error == NULL)
        return;
    char message[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(message, sizeof(message), fmt, ap);
    va_end(ap);
    on_error(message);
}

static double clock_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/*
 * what the producer and the consumer share: the configuration, and the
 * queue that wakes the loop
 */

static bool conf_set(on_error_fn on_error, rd_kafka_conf_t *conf, const char *name, const char *value)
{
    char errstr[512];
    if (rd_kafka_conf_set(conf, name, value, errstr, sizeof(errstr)) == RD_KAFKA_CONF_OK)
        return true;
    tell(on_error, "kafka config %s: %s", name, errstr);
    return false;
}

/* ours first, name, value ..., then the application's, which win. NULL if
 * one is refused */
static rd_kafka_conf_t *make_conf(on_error_fn on_error, const char *const *ours, const char *const *theirs)
{
    rd_kafka_conf_t *conf = rd_kafka_conf_new();
    const char *const *lists[] = { ours, theirs };
    for (int l = 0; l < 2; ++l) {
        for (const char *const *c = lists[l]; c && c[0]; c += 2) {
            if (c[1] == NULL) {
                tell(on_error, "kafka config %s: no value", c[0]);
                rd_kafka_conf_destroy(conf);
                return NULL;
            }
            if (!conf_set(on_error, conf, c[0], c[1])) {
                rd_kafka_conf_destroy(conf);
                return NULL;
            }
        }
    }
    return conf;
}

static void wakeup_init(struct ut_kafka_wakeup *w)
{
    memset(w, 0, sizeof(*w));
    w->fds[0] = w->fds[1] = -1;
}

/* the pipe is written to when the queue gets something while empty: the
 * callback has to serve it until it is empty again */
static int wakeup_start(struct ut_kafka_wakeup *w, struct ev_loop *loop, rd_kafka_queue_t *queue,
        void (*cb)(struct ev_loop *, ev_io *, int), void *data)
{
    w->queue = queue;
    if (pipe2(w->fds, O_NONBLOCK | O_CLOEXEC) < 0)
        return -1;
    static const char one = 1;
    rd_kafka_queue_io_event_enable(queue, w->fds[1], &one, 1);
    ev_io_init(&w->io, cb, w->fds[0], EV_READ);
    w->io.data = data;
    ev_io_start(loop, &w->io);
    /* rd_kafka_new may have put things (logs) in the queue already, which
     * would then never be written about: a wakeup of our own, served in
     * the next turn of the loop, never from inside the create */
    if (write(w->fds[1], &one, 1) < 0)
        return -1;
    return 0;
}

static void wakeup_drain(struct ut_kafka_wakeup *w)
{
    char buf[64];
    while (read(w->fds[0], buf, sizeof(buf)) > 0)
        ;
}

static void wakeup_stop(struct ut_kafka_wakeup *w, struct ev_loop *loop)
{
    if (w->queue) {
        rd_kafka_queue_io_event_enable(w->queue, -1, NULL, 0);
        rd_kafka_queue_destroy(w->queue);
        w->queue = NULL;
    }
    ev_io_stop(loop, &w->io);
    if (w->fds[0] >= 0)
        close(w->fds[0]);
    if (w->fds[1] >= 0)
        close(w->fds[1]);
    w->fds[0] = w->fds[1] = -1;
}

/*
 * the producer
 */

/* what librdkafka carries with each message, and hands back with its
 * delivery report */
typedef struct request {
    ut_kafka_callback callback;
    void *privdata;
    /* nw_loop_monotonic() when it was produced */
    double start;
    /* as given: to produce it again on a new handle */
    int32_t partition;
} request;

/* a message that was never sent, held after a fatal error until the new
 * handle is there: its own copy of all */
struct ut_kafka_held {
    struct ut_kafka_held *next;
    request *q;
    char *topic;
    void *key;
    size_t key_size;
    void *value;
    size_t value_size;
    rd_kafka_headers_t *headers;
};
typedef struct ut_kafka_held held;

/* the message is over: told to on_done and its callback, and forgotten */
static void report(ut_kafka_producer *p, request *q, ut_kafka_status status, const char *topic, int32_t partition,
        int64_t offset, int error, const char *message, const void *key, size_t key_size, const void *value,
        size_t value_size)
{
    p->pending--;
    if (p->cfg.on_done)
        p->cfg.on_done(status, nw_loop_monotonic() - q->start, topic, message);
    if (q->callback) {
        ut_kafka_reply reply = {
            .status = status,
            .topic = topic,
            .partition = partition,
            .offset = offset,
            .error = error,
            .message = message,
            .key = key,
            .key_size = key_size,
            .value = value,
            .value_size = value_size,
        };
        q->callback(&reply, q->privdata);
    }
    free(q);
}

static void *copy_of(const void *data, size_t size)
{
    if (data == NULL)
        return NULL;
    void *copy = malloc(size ? size : 1);
    if (copy)
        memcpy(copy, data, size);
    return copy;
}

/* hold a message till the new handle is there, at the end of list: 0, or
 * -1 if memory runs out. headers become the held message's when it works */
static int hold(struct ut_kafka_held_list *list, request *q, const char *topic, const void *key,
        size_t key_size, const void *value, size_t value_size, rd_kafka_headers_t *headers)
{
    held *h = calloc(1, sizeof(held));
    if (h == NULL)
        return -1;
    h->q = q;
    h->topic = strdup(topic);
    h->key = copy_of(key, key_size);
    h->key_size = key ? key_size : 0;
    h->value = copy_of(value, value_size);
    h->value_size = value ? value_size : 0;
    if (h->topic == NULL || (key && h->key == NULL) || (value && h->value == NULL)) {
        free(h->topic);
        free(h->key);
        free(h->value);
        free(h);
        return -1;
    }
    h->headers = headers;
    if (list->last)
        list->last->next = h;
    else
        list->first = h;
    list->last = h;
    return 0;
}

static rd_kafka_resp_err_t send_message(ut_kafka_producer *p, const char *topic, int32_t partition,
        const void *key, size_t key_size, const void *value, size_t value_size, rd_kafka_headers_t *headers,
        request *q)
{
    /* copied (F_COPY), and never told from inside this call: librdkafka
     * reports delivery only through the queue */
    return rd_kafka_producev(p->rk,
            RD_KAFKA_V_TOPIC(topic),
            RD_KAFKA_V_PARTITION(partition < 0 ? RD_KAFKA_PARTITION_UA : partition),
            RD_KAFKA_V_MSGFLAGS(RD_KAFKA_MSG_F_COPY),
            RD_KAFKA_V_KEY(key, key ? key_size : 0),
            RD_KAFKA_V_VALUE((void *)value, value ? value_size : 0),
            RD_KAFKA_V_HEADERS(headers),
            RD_KAFKA_V_OPAQUE(q),
            RD_KAFKA_V_END);
}

/* once per fatal error: what comes while the timer waits, or while it
 * runs, is for this rebuild */
static void rebuild_soon(ut_kafka_producer *p, double after)
{
    p->fatal = true;
    nw_timer_set(&p->rebuild, after, false, p->rebuild.callback, p);
    nw_timer_start(&p->rebuild);
}

/* the callbacks of librdkafka for a producer: all of them are served by
 * rd_kafka_poll on the main queue, so they run on the loop thread */

/* a message is written, or failed for good */
static void on_delivery(rd_kafka_t *rk, const rd_kafka_message_t *m, void *opaque)
{
    ut_kafka_producer *p = opaque;
    request *q = m->_private;
    const char *topic = m->rkt ? rd_kafka_topic_name(m->rkt) : "";

    /* given up on by a handle that had a fatal error, never sent: held,
     * and produced again on the new one */
    if (p->fatal && !p->releasing && rd_kafka_message_status(m) == RD_KAFKA_MSG_STATUS_NOT_PERSISTED &&
            (m->err == RD_KAFKA_RESP_ERR__PURGE_QUEUE || m->err == RD_KAFKA_RESP_ERR__PURGE_INFLIGHT ||
             m->err == RD_KAFKA_RESP_ERR__FATAL)) {
        rd_kafka_headers_t *headers = NULL, *copy = NULL;
        if (rd_kafka_message_headers(m, &headers) == RD_KAFKA_RESP_ERR_NO_ERROR)
            copy = rd_kafka_headers_copy(headers);
        if (hold(&p->held.given_back, q, topic, m->key, m->key_len, m->payload, m->len, copy) == 0)
            return;
        if (copy)
            rd_kafka_headers_destroy(copy);
    }

    ut_kafka_status status = UT_KAFKA_OK;
    const char *message = "";
    if (m->err) {
        message = rd_kafka_err2str(m->err);
        if (m->err == RD_KAFKA_RESP_ERR__PURGE_QUEUE)
            status = p->releasing ? UT_KAFKA_SHUTDOWN : UT_KAFKA_ERROR;
        else if (rd_kafka_message_status(m) == RD_KAFKA_MSG_STATUS_NOT_PERSISTED)
            status = UT_KAFKA_ERROR;
        else
            status = UT_KAFKA_UNKNOWN;
    }
    /* librdkafka knows the partition only once it chose one */
    int32_t partition = m->err || m->partition == RD_KAFKA_PARTITION_UA ? -1 : m->partition;
    report(p, q, status, topic, partition, m->err ? -1 : m->offset, m->err, message, m->key, m->key_len,
            m->payload, m->len);
}

/* the brokers, as a whole: all down, a configuration refused ... */
static void on_producer_error(rd_kafka_t *rk, int err, const char *reason, void *opaque)
{
    ut_kafka_producer *p = opaque;
    if (err != RD_KAFKA_RESP_ERR__FATAL) {
        tell(p->cfg.on_error, "kafka: %s: %s", rd_kafka_err2name(err), reason);
        return;
    }
    /* the handle can't be used any more: a new one, next turn (not from
     * inside its poll) */
    char why[512];
    rd_kafka_resp_err_t cause = rd_kafka_fatal_error(rk, why, sizeof(why));
    tell(p->cfg.on_error, "kafka: fatal: %s: %s, a new producer in its place", rd_kafka_err2name(cause), why);
    if (!p->releasing && !p->fatal)
        rebuild_soon(p, 0);
}

/* its logs come through the main queue too (log.queue): the warnings and
 * errors are told, the rest is left out */
static void on_producer_log(const rd_kafka_t *rk, int level, const char *fac, const char *buf)
{
    ut_kafka_producer *p = rd_kafka_opaque(rk);
    if (level <= LOG_WARNING)
        tell(p->cfg.on_error, "kafka %s: %s", fac, buf);
}

/* what is in the queue is served, all of it: the pipe is written to again
 * only once it was empty */
static void on_producer_wakeup(struct ev_loop *loop, ev_io *io, int events)
{
    ut_kafka_producer *p = io->data;
    wakeup_drain(&p->wakeup);
    /* what comes while this runs is served by this loop as well */
    while (rd_kafka_poll(p->rk, 0) > 0 || rd_kafka_queue_length(p->wakeup.queue) > 0)
        ;
}

/* the headers of a message, as librdkafka takes them; NULL without any */
static rd_kafka_headers_t *make_headers(const char *const *headers, bool *ok)
{
    *ok = true;
    if (headers == NULL || headers[0] == NULL)
        return NULL;
    size_t count = 0;
    for (const char *const *h = headers; h[0]; h += 2) {
        if (h[1] == NULL) {
            *ok = false;
            return NULL;
        }
        count++;
    }
    rd_kafka_headers_t *hdrs = rd_kafka_headers_new(count);
    for (const char *const *h = headers; h[0]; h += 2)
        rd_kafka_header_add(hdrs, h[0], -1, h[1], -1);
    return hdrs;
}

int ut_kafka_produce(ut_kafka_producer *p, ut_kafka_msg *msg, ut_kafka_callback callback, void *privdata)
{
    if (p->releasing || msg->topic == NULL || msg->topic[0] == 0)
        return -1;
    bool ok;
    rd_kafka_headers_t *hdrs = make_headers(msg->headers, &ok);
    if (!ok)
        return -1;
    request *q = malloc(sizeof(request));
    if (q == NULL) {
        if (hdrs)
            rd_kafka_headers_destroy(hdrs);
        return -1;
    }
    q->callback = callback;
    q->privdata = privdata;
    q->start = nw_loop_monotonic();
    q->partition = msg->partition;

    rd_kafka_resp_err_t err = RD_KAFKA_RESP_ERR__FATAL;
    if (!p->fatal)
        err = send_message(p, msg->topic, msg->partition, msg->key, msg->key_size, msg->value, msg->value_size,
                hdrs, q);
    /* the handle had a fatal error (maybe not told yet): held for the new
     * one, after what the old one gives back */
    if (err == RD_KAFKA_RESP_ERR__FATAL &&
            hold(&p->held.produced, q, msg->topic, msg->key, msg->key_size, msg->value, msg->value_size,
                hdrs) == 0) {
        if (!p->fatal)
            rebuild_soon(p, 0);
        err = RD_KAFKA_RESP_ERR_NO_ERROR;
    }
    if (err) {
        /* the headers stay the caller's when it fails */
        if (hdrs)
            rd_kafka_headers_destroy(hdrs);
        free(q);
        return -1;
    }
    p->pending++;
    return 0;
}

/* the held messages of list: produced on the new handle, in their order;
 * or, at the release, given up on */
static void flush_list(ut_kafka_producer *p, struct ut_kafka_held_list *list)
{
    held *h = list->first;
    list->first = list->last = NULL;
    while (h) {
        held *next = h->next;
        rd_kafka_resp_err_t err = RD_KAFKA_RESP_ERR__PURGE_QUEUE;
        if (!p->releasing)
            err = send_message(p, h->topic, h->q->partition, h->key, h->key_size, h->value, h->value_size,
                    h->headers, h->q);
        if (err) {
            if (h->headers)
                rd_kafka_headers_destroy(h->headers);
            report(p, h->q, p->releasing ? UT_KAFKA_SHUTDOWN : UT_KAFKA_ERROR, h->topic, -1, -1, err,
                    rd_kafka_err2str(err), h->key, h->key_size, h->value, h->value_size);
        }
        free(h->topic);
        free(h->key);
        free(h->value);
        free(h);
        h = next;
    }
}

/* what the old handle gave back first, what was produced since after */
static void flush_held(ut_kafka_producer *p)
{
    flush_list(p, &p->held.given_back);
    flush_list(p, &p->held.produced);
}

/* after a fatal error: a new handle, from the configuration of the old */
static void on_rebuild(nw_timer *timer, void *privdata)
{
    ut_kafka_producer *p = privdata;
    rd_kafka_t *old = p->rk;
    rd_kafka_conf_t *conf = rd_kafka_conf_dup(rd_kafka_conf(old));
    char errstr[512];
    rd_kafka_t *rk = rd_kafka_new(RD_KAFKA_PRODUCER, conf, errstr, sizeof(errstr));
    if (rk == NULL) {
        rd_kafka_conf_destroy(conf);
        tell(p->cfg.on_error, "kafka: no new producer: %s, again in a second", errstr);
        rebuild_soon(p, 1);
        return;
    }
    /* the old one is not woken for any more. what it has is given up on:
     * what was never sent comes back held (on_delivery), the rest is told
     * not known. the clock itself, as in the release */
    wakeup_stop(&p->wakeup, p->loop);
    rd_kafka_purge(old, RD_KAFKA_PURGE_F_QUEUE | RD_KAFKA_PURGE_F_INFLIGHT);
    double end = clock_now() + PURGE_WAIT_MS / 1000.0;
    while (rd_kafka_outq_len(old) > 0 && clock_now() < end)
        rd_kafka_poll(old, 50);
    rd_kafka_destroy(old);

    p->rk = rk;
    p->fatal = false;
    wakeup_init(&p->wakeup);
    if (rd_kafka_set_log_queue(rk, NULL) != RD_KAFKA_RESP_ERR_NO_ERROR ||
            wakeup_start(&p->wakeup, p->loop, rd_kafka_queue_get_main(rk), on_producer_wakeup, p) < 0)
        tell(p->cfg.on_error, "kafka: the new producer can't wake the loop: %s", strerror(errno));
    flush_held(p);
}

ut_kafka_producer *ut_kafka_producer_create(ut_kafka_producer_cfg *cfg)
{
    if (cfg->brokers == NULL || cfg->brokers[0] == 0)
        return NULL;
    nw_loop_init();
    ut_kafka_producer *p = calloc(1, sizeof(ut_kafka_producer));
    if (p == NULL)
        return NULL;
    p->loop = nw_default_loop;
    nw_timer_set(&p->rebuild, 0, false, on_rebuild, p);
    p->cfg = *cfg;
    p->cfg.config = NULL;
    p->cfg.brokers = strdup(cfg->brokers);
    if (p->cfg.timeout <= 0)
        p->cfg.timeout = DEFAULT_TIMEOUT;
    if (p->cfg.flush_timeout <= 0)
        p->cfg.flush_timeout = DEFAULT_FLUSH_TIMEOUT;
    wakeup_init(&p->wakeup);

    char timeout_ms[32];
    snprintf(timeout_ms, sizeof(timeout_ms), "%.0f", p->cfg.timeout * 1000);
    const char *ours[] = {
        "bootstrap.servers", p->cfg.brokers ? p->cfg.brokers : "",
        "delivery.timeout.ms", timeout_ms,
        /* a retry never writes a message twice, nor out of order */
        "enable.idempotence", "true",
        /* its logs on the main queue, served on the loop thread */
        "log.queue", "true",
        NULL,
    };
    rd_kafka_conf_t *conf = p->cfg.brokers ? make_conf(p->cfg.on_error, ours, cfg->config) : NULL;
    if (conf == NULL) {
        free((char *)p->cfg.brokers);
        free(p);
        return NULL;
    }
    rd_kafka_conf_set_dr_msg_cb(conf, on_delivery);
    rd_kafka_conf_set_error_cb(conf, on_producer_error);
    rd_kafka_conf_set_log_cb(conf, on_producer_log);
    rd_kafka_conf_set_opaque(conf, p);
    char errstr[512];
    /* rd_kafka_new takes conf when it works; when not, it is still ours */
    p->rk = rd_kafka_new(RD_KAFKA_PRODUCER, conf, errstr, sizeof(errstr));
    if (p->rk == NULL) {
        tell(p->cfg.on_error, "kafka: %s", errstr);
        rd_kafka_conf_destroy(conf);
        free((char *)p->cfg.brokers);
        free(p);
        return NULL;
    }
    /* the logs to the main queue, as log.queue asks for */
    if (rd_kafka_set_log_queue(p->rk, NULL) != RD_KAFKA_RESP_ERR_NO_ERROR ||
            wakeup_start(&p->wakeup, p->loop, rd_kafka_queue_get_main(p->rk), on_producer_wakeup, p) < 0) {
        wakeup_stop(&p->wakeup, p->loop);
        rd_kafka_destroy(p->rk);
        free((char *)p->cfg.brokers);
        free(p);
        return NULL;
    }
    return p;
}

void ut_kafka_producer_get_stats(ut_kafka_producer *p, ut_kafka_producer_stats *stats)
{
    stats->pending = p->pending;
    stats->queued = rd_kafka_outq_len(p->rk);
}

void ut_kafka_producer_release(ut_kafka_producer *p)
{
    p->releasing = true;
    nw_timer_stop(&p->rebuild);
    /* held after a fatal error, for a new handle that will not come. from
     * here on nothing is held: what is given back is told SHUTDOWN */
    flush_held(p);
    /* what can still be written within flush_timeout is: flush serves the
     * queue meanwhile, the callbacks are called from here */
    rd_kafka_flush(p->rk, (int)(p->cfg.flush_timeout * 1000));
    if (p->pending > 0) {
        /* the rest is given up on, and told so. the clock itself: from a
         * callback of the loop, the time of the loop would stand still */
        rd_kafka_purge(p->rk, RD_KAFKA_PURGE_F_QUEUE | RD_KAFKA_PURGE_F_INFLIGHT);
        double end = clock_now() + PURGE_WAIT_MS / 1000.0;
        while (p->pending > 0 && clock_now() < end)
            rd_kafka_poll(p->rk, 50);
    }
    wakeup_stop(&p->wakeup, p->loop);
    rd_kafka_destroy(p->rk);
    free((char *)p->cfg.brokers);
    free(p);
}

/*
 * the consumer
 */

static void on_consumer_error(rd_kafka_t *rk, int err, const char *reason, void *opaque)
{
    ut_kafka_consumer *c = opaque;
    tell(c->cfg.on_error, "kafka: %s: %s", rd_kafka_err2name(err), reason);
}

static void on_consumer_log(const rd_kafka_t *rk, int level, const char *fac, const char *buf)
{
    ut_kafka_consumer *c = rd_kafka_opaque(rk);
    if (level <= LOG_WARNING)
        tell(c->cfg.on_error, "kafka %s: %s", fac, buf);
}

/* one message, or an event of the consumer in its place */
static void deliver(ut_kafka_consumer *c, rd_kafka_message_t *m)
{
    if (m->err) {
        /* the end of a partition (enable.partition.eof) is no error */
        if (m->err != RD_KAFKA_RESP_ERR__PARTITION_EOF)
            tell(c->cfg.on_error, "kafka consume %s: %s", m->rkt ? rd_kafka_topic_name(m->rkt) : "",
                    rd_kafka_message_errstr(m));
        return;
    }
    rd_kafka_timestamp_type_t type;
    int64_t timestamp = rd_kafka_message_timestamp(m, &type);
    ut_kafka_record record = {
        .topic = rd_kafka_topic_name(m->rkt),
        .partition = m->partition,
        .offset = m->offset,
        .key = m->key,
        .key_size = m->key_len,
        .value = m->payload,
        .value_size = m->len,
        .timestamp = type == RD_KAFKA_TIMESTAMP_NOT_AVAILABLE ? -1 : timestamp,
        .raw = m,
    };
    c->cfg.on_message(c, &record);
    if (c->cfg.auto_ack && !c->broadcast && !c->releasing) {
        /* the offset after it, from the next commit on. a partition taken
         * away meanwhile is not ours to store for */
        rd_kafka_error_t *error = rd_kafka_offset_store_message(m);
        if (error)
            rd_kafka_error_destroy(error);
    }
}

/* the messages there are, a batch at most: the rest in the next turn of the
 * loop, as the pipe is written to again only once the queue was empty */
static void consume(ut_kafka_consumer *c)
{
    for (uint32_t n = 0; n < c->cfg.batch && !c->releasing; ++n) {
        rd_kafka_message_t *m = rd_kafka_consumer_poll(c->rk, 0);
        if (m == NULL)
            return;
        deliver(c, m);
        rd_kafka_message_destroy(m);
    }
    if (!c->releasing && !nw_timer_active(&c->more)) {
        nw_timer_set(&c->more, 0, false, c->more.callback, c);
        nw_timer_start(&c->more);
    }
}

static void on_consumer_wakeup(struct ev_loop *loop, ev_io *io, int events)
{
    ut_kafka_consumer *c = io->data;
    wakeup_drain(&c->wakeup);
    consume(c);
}

static void on_more(nw_timer *timer, void *privdata)
{
    consume(privdata);
}

/* messages or not: within max.poll.interval.ms, or out of the group */
static void on_tick(nw_timer *timer, void *privdata)
{
    consume(privdata);
}

/* pause or resume these partitions, or all this member has (NULL) */
static void pause_resume(ut_kafka_consumer *c, rd_kafka_topic_partition_list_t *partitions, bool pause)
{
    rd_kafka_topic_partition_list_t *all = NULL;
    if (partitions == NULL) {
        if (rd_kafka_assignment(c->rk, &all) != RD_KAFKA_RESP_ERR_NO_ERROR)
            return;
        partitions = all;
    }
    if (partitions->cnt > 0) {
        if (pause)
            rd_kafka_pause_partitions(c->rk, partitions);
        else
            rd_kafka_resume_partitions(c->rk, partitions);
    }
    if (all)
        rd_kafka_topic_partition_list_destroy(all);
}

/* partitions come and go: served by rd_kafka_consumer_poll, on the loop
 * thread (and inside rd_kafka_consumer_close, for the last ones to go). they
 * start from what was committed, or as auto.offset.reset says; done here,
 * and not by librdkafka on its own, for a pause to hold across it */
static void on_rebalance(rd_kafka_t *rk, rd_kafka_resp_err_t err, rd_kafka_topic_partition_list_t *partitions,
        void *opaque)
{
    ut_kafka_consumer *c = opaque;
    /* cooperative-sticky moves partitions one by one, the others all at once */
    bool cooperative = strcmp(rd_kafka_rebalance_protocol(rk), "COOPERATIVE") == 0;
    rd_kafka_error_t *error = NULL;
    rd_kafka_resp_err_t assign_err = RD_KAFKA_RESP_ERR_NO_ERROR;
    if (err == RD_KAFKA_RESP_ERR__ASSIGN_PARTITIONS) {
        if (cooperative)
            error = rd_kafka_incremental_assign(rk, partitions);
        else
            assign_err = rd_kafka_assign(rk, partitions);
        /* those that come while paused are paused too */
        if (c->paused)
            pause_resume(c, partitions, true);
    } else if (err == RD_KAFKA_RESP_ERR__REVOKE_PARTITIONS) {
        if (cooperative)
            error = rd_kafka_incremental_unassign(rk, partitions);
        else
            assign_err = rd_kafka_assign(rk, NULL);
        /* librdkafka keeps a partition paused once it is gone: it would
         * still be when it comes back, after ut_kafka_consumer_resume */
        if (c->paused)
            pause_resume(c, partitions, false);
    } else {
        tell(c->cfg.on_error, "kafka rebalance: %s", rd_kafka_err2str(err));
        rd_kafka_topic_partition_list_t *all = NULL;
        if (c->paused && rd_kafka_assignment(rk, &all) != RD_KAFKA_RESP_ERR_NO_ERROR)
            all = NULL;
        assign_err = rd_kafka_assign(rk, NULL);
        if (all) {
            pause_resume(c, all, false);
            rd_kafka_topic_partition_list_destroy(all);
        }
    }
    if (error) {
        tell(c->cfg.on_error, "kafka assign: %s", rd_kafka_error_string(error));
        rd_kafka_error_destroy(error);
    } else if (assign_err) {
        tell(c->cfg.on_error, "kafka assign: %s", rd_kafka_err2str(assign_err));
    }
}

/* the group of a broadcast consumer, its own: host, process and a random
 * part, so that two in one process are not one member */
static char *broadcast_group(void)
{
    char host[64] = "";
    gethostname(host, sizeof(host) - 1);
    unsigned int random = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (read(fd, &random, sizeof(random)) < 0)
            random = 0;
        close(fd);
    }
    char group[160];
    snprintf(group, sizeof(group), "ut_kafka-broadcast-%s-%d-%08x", host, (int)getpid(), random);
    return strdup(group);
}

ut_kafka_consumer *ut_kafka_consumer_create(ut_kafka_consumer_cfg *cfg, void *privdata)
{
    if (cfg->brokers == NULL || cfg->brokers[0] == 0 || cfg->on_message == NULL)
        return NULL;
    nw_loop_init();
    ut_kafka_consumer *c = calloc(1, sizeof(ut_kafka_consumer));
    if (c == NULL)
        return NULL;
    c->loop = nw_default_loop;
    c->privdata = privdata;
    c->cfg = *cfg;
    c->cfg.config = NULL;
    c->cfg.brokers = strdup(cfg->brokers);
    c->broadcast = cfg->group == NULL || cfg->group[0] == 0;
    c->cfg.group = c->broadcast ? broadcast_group() : strdup(cfg->group);
    if (c->cfg.batch == 0)
        c->cfg.batch = DEFAULT_BATCH;
    wakeup_init(&c->wakeup);
    nw_timer_set(&c->more, 0, false, on_more, c);
    nw_timer_set(&c->tick, POLL_INTERVAL, true, on_tick, c);

    const char *ours[] = {
        "bootstrap.servers", c->cfg.brokers ? c->cfg.brokers : "",
        "group.id", c->cfg.group ? c->cfg.group : "",
        /* committed now and then, but only what was acked. a broadcast
         * consumer commits nothing, and starts from the newest */
        "enable.auto.commit", c->broadcast ? "false" : "true",
        "enable.auto.offset.store", "false",
        /* the assignment strategy is librdkafka's (range,roundrobin), not
         * cooperative-sticky: with that one (librdkafka 2.3 at least) a
         * consumer closed while a commit is on its way does not leave the
         * group, which then waits session.timeout.ms (45 s) to give its
         * partitions to the others, at every restart */
        "log.queue", "true",
        /* last: for a group, the NULL here ends the list */
        c->broadcast ? "auto.offset.reset" : NULL, "latest",
        NULL,
    };
    rd_kafka_conf_t *conf = c->cfg.brokers && c->cfg.group ? make_conf(c->cfg.on_error, ours, cfg->config) : NULL;
    if (conf == NULL) {
        free((char *)c->cfg.brokers);
        free((char *)c->cfg.group);
        free(c);
        return NULL;
    }
    rd_kafka_conf_set_error_cb(conf, on_consumer_error);
    rd_kafka_conf_set_rebalance_cb(conf, on_rebalance);
    rd_kafka_conf_set_log_cb(conf, on_consumer_log);
    rd_kafka_conf_set_opaque(conf, c);
    char errstr[512];
    c->rk = rd_kafka_new(RD_KAFKA_CONSUMER, conf, errstr, sizeof(errstr));
    if (c->rk == NULL) {
        tell(c->cfg.on_error, "kafka: %s", errstr);
        rd_kafka_conf_destroy(conf);
        free((char *)c->cfg.brokers);
        free((char *)c->cfg.group);
        free(c);
        return NULL;
    }
    /* one queue for all: the main queue (errors, logs) forwarded to the
     * consumer queue, which wakes the loop. the io event goes on the queue
     * at the end of the forwarding, as librdkafka asks */
    if (rd_kafka_poll_set_consumer(c->rk) != RD_KAFKA_RESP_ERR_NO_ERROR ||
            rd_kafka_set_log_queue(c->rk, NULL) != RD_KAFKA_RESP_ERR_NO_ERROR ||
            wakeup_start(&c->wakeup, c->loop, rd_kafka_queue_get_consumer(c->rk), on_consumer_wakeup, c) < 0) {
        wakeup_stop(&c->wakeup, c->loop);
        rd_kafka_destroy(c->rk);
        free((char *)c->cfg.brokers);
        free((char *)c->cfg.group);
        free(c);
        return NULL;
    }
    nw_timer_start(&c->tick);
    return c;
}

int ut_kafka_subscribe(ut_kafka_consumer *c, const char *const *topics, int count)
{
    if (c->releasing || topics == NULL || count <= 0)
        return -1;
    rd_kafka_topic_partition_list_t *list = rd_kafka_topic_partition_list_new(count);
    for (int i = 0; i < count; ++i) {
        if (topics[i] == NULL || topics[i][0] == 0) {
            rd_kafka_topic_partition_list_destroy(list);
            return -1;
        }
        rd_kafka_topic_partition_list_add(list, topics[i], RD_KAFKA_PARTITION_UA);
    }
    rd_kafka_resp_err_t err = rd_kafka_subscribe(c->rk, list);
    rd_kafka_topic_partition_list_destroy(list);
    if (err) {
        tell(c->cfg.on_error, "kafka subscribe: %s", rd_kafka_err2str(err));
        return -1;
    }
    return 0;
}

int ut_kafka_ack(ut_kafka_consumer *c, const char *topic, int32_t partition, int64_t offset)
{
    if (c->broadcast)
        return 0;
    if (c->releasing || topic == NULL || partition < 0 || offset < 0)
        return -1;
    rd_kafka_topic_partition_list_t *list = rd_kafka_topic_partition_list_new(1);
    /* what is stored is where to go on from: the one after it */
    rd_kafka_topic_partition_list_add(list, topic, partition)->offset = offset + 1;
    rd_kafka_resp_err_t err = rd_kafka_offsets_store(c->rk, list);
    if (!err)
        err = list->elems[0].err;
    rd_kafka_topic_partition_list_destroy(list);
    return err ? -1 : 0;
}

int ut_kafka_header(ut_kafka_record *record, const char *name, const void **value, size_t *size)
{
    *value = NULL;
    *size = 0;
    rd_kafka_headers_t *hdrs;
    if (rd_kafka_message_headers(record->raw, &hdrs) != RD_KAFKA_RESP_ERR_NO_ERROR)
        return -1;
    if (rd_kafka_header_get_last(hdrs, name, value, size) != RD_KAFKA_RESP_ERR_NO_ERROR)
        return -1;
    return 0;
}

int ut_kafka_header_at(ut_kafka_record *record, size_t index, const char **name, const void **value,
        size_t *size)
{
    *name = NULL;
    *value = NULL;
    *size = 0;
    rd_kafka_headers_t *hdrs;
    if (rd_kafka_message_headers(record->raw, &hdrs) != RD_KAFKA_RESP_ERR_NO_ERROR)
        return -1;
    if (rd_kafka_header_get_all(hdrs, index, name, value, size) != RD_KAFKA_RESP_ERR_NO_ERROR)
        return -1;
    return 0;
}

void ut_kafka_consumer_pause(ut_kafka_consumer *c)
{
    if (c->releasing || c->paused)
        return;
    c->paused = true;
    pause_resume(c, NULL, true);
}

void ut_kafka_consumer_resume(ut_kafka_consumer *c)
{
    if (c->releasing || !c->paused)
        return;
    c->paused = false;
    pause_resume(c, NULL, false);
}

void ut_kafka_consumer_release(ut_kafka_consumer *c)
{
    c->releasing = true;
    nw_timer_stop(&c->tick);
    nw_timer_stop(&c->more);
    /* librdkafka wants the reference to the consumer queue given back before
     * the close */
    wakeup_stop(&c->wakeup, c->loop);
    /* the last commit, and out of the group: what it gets meanwhile is not
     * handed over. with no broker to answer, librdkafka gives up on them
     * after session.timeout.ms, in the close or in the destroy, whatever it
     * is told: a wait of its own, which can't be cut shorter from here */
    rd_kafka_consumer_close(c->rk);
    rd_kafka_destroy(c->rk);
    free((char *)c->cfg.brokers);
    free((char *)c->cfg.group);
    free(c);
}
