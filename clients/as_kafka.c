/*
 * Kafka on the loop, see as_kafka.h.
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
# include "as_kafka.h"

# define DEFAULT_TIMEOUT        30.0
# define DEFAULT_FLUSH_TIMEOUT  5.0
/* after a purge: how long the callbacks of what was purged may take to come */
# define PURGE_WAIT_MS          1000
/* to be told where new partitions end, at most, see restore_positions */
# define END_WAIT_MS            1000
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

static void wakeup_init(struct as_kafka_wakeup *w)
{
    memset(w, 0, sizeof(*w));
    w->fds[0] = w->fds[1] = -1;
}

/* the pipe is written to when the queue gets something while empty: the
 * callback has to serve it until it is empty again */
static int wakeup_start(struct as_kafka_wakeup *w, struct ev_loop *loop, rd_kafka_queue_t *queue,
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

static void wakeup_drain(struct as_kafka_wakeup *w)
{
    char buf[64];
    while (read(w->fds[0], buf, sizeof(buf)) > 0)
        ;
}

static void wakeup_stop(struct as_kafka_wakeup *w, struct ev_loop *loop)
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
    as_kafka_callback callback;
    void *privdata;
    /* nw_loop_monotonic() when it was produced */
    double start;
    /* key and value, in pending_bytes till it is told */
    size_t size;
} request;

/* the callbacks of librdkafka for a producer: all of them are served by
 * rd_kafka_poll on the main queue, so they run on the loop thread */

/* a message is written, or failed for good */
static void on_delivery(rd_kafka_t *rk, const rd_kafka_message_t *m, void *opaque)
{
    as_kafka_producer *p = opaque;
    request *q = m->_private;
    p->pending--;
    p->pending_bytes -= q->size;

    as_kafka_status status = AS_KAFKA_OK;
    const char *message = "";
    if (m->err) {
        message = rd_kafka_err2str(m->err);
        /* first: one that was sent, lost its answer and waits to be sent
         * again is in the queue too when that is purged */
        if (rd_kafka_message_status(m) != RD_KAFKA_MSG_STATUS_NOT_PERSISTED)
            status = AS_KAFKA_UNKNOWN;
        /* purged by the release; or by librdkafka after a fatal error */
        else if (m->err == RD_KAFKA_RESP_ERR__PURGE_QUEUE && p->releasing)
            status = AS_KAFKA_SHUTDOWN;
        else
            status = AS_KAFKA_ERROR;
    }
    const char *topic = m->rkt ? rd_kafka_topic_name(m->rkt) : "";
    if (p->cfg.on_done)
        p->cfg.on_done(status, nw_loop_monotonic() - q->start, topic, message);
    if (q->callback) {
        as_kafka_reply reply = {
            .status = status,
            .topic = topic,
            /* librdkafka knows the partition only once it chose one */
            .partition = m->err || m->partition == RD_KAFKA_PARTITION_UA ? -1 : m->partition,
            .offset = m->err ? -1 : m->offset,
            .error = m->err,
            .message = message,
            .key = m->key,
            .key_size = m->key_len,
            .value = m->payload,
            .value_size = m->len,
        };
        q->callback(&reply, q->privdata);
    }
    free(q);
}

/* the brokers, as a whole: all down, a configuration refused ... or a
 * fatal error, after which the handle is good for nothing */
static void on_producer_error(rd_kafka_t *rk, int err, const char *reason, void *opaque)
{
    as_kafka_producer *p = opaque;
    if (err != RD_KAFKA_RESP_ERR__FATAL) {
        tell(p->cfg.on_error, "kafka: %s: %s", rd_kafka_err2name(err), reason);
        return;
    }
    char why[512];
    rd_kafka_resp_err_t cause = rd_kafka_fatal_error(rk, why, sizeof(why));
    char message[640];
    snprintf(message, sizeof(message), "kafka: fatal: %s: %s", rd_kafka_err2name(cause), why);
    tell(p->cfg.on_error, "%s", message);
    if (p->cfg.on_fatal)
        p->cfg.on_fatal(message);
}

/* its logs come through the main queue too (log.queue): the warnings and
 * errors are told, the rest is left out */
static void on_producer_log(const rd_kafka_t *rk, int level, const char *fac, const char *buf)
{
    as_kafka_producer *p = rd_kafka_opaque(rk);
    if (level <= LOG_WARNING)
        tell(p->cfg.on_error, "kafka %s: %s", fac, buf);
}

/* what was in the queue when this turn of the loop came to it is served
 * (rd_kafka_poll takes what is there when called); what came since, in
 * the next turn, so that a steady flow of reports leaves the loop time for
 * the rest. the pipe is written to again only once the queue was empty:
 * till then a timer comes back for it */
static void serve_producer(as_kafka_producer *p)
{
    rd_kafka_poll(p->rk, 0);
    /* the timer is of interval 0, set once at the create: started again it
     * fires at once. not set again here: it may have fired in this turn and
     * wait to be called, which a set would make libev forget */
    if (!p->releasing && rd_kafka_queue_length(p->wakeup.queue) > 0)
        nw_timer_start(&p->more);
}

static void on_producer_wakeup(struct ev_loop *loop, ev_io *io, int events)
{
    as_kafka_producer *p = io->data;
    wakeup_drain(&p->wakeup);
    serve_producer(p);
}

static void on_producer_more(nw_timer *timer, void *privdata)
{
    serve_producer(privdata);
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

int as_kafka_produce(as_kafka_producer *p, as_kafka_msg *msg, as_kafka_callback callback, void *privdata)
{
    if (p->releasing || msg->topic == NULL || msg->topic[0] == 0) {
        errno = EINVAL;
        return -1;
    }
    bool ok;
    rd_kafka_headers_t *hdrs = make_headers(msg->headers, &ok);
    if (!ok) {
        errno = EINVAL;
        return -1;
    }
    request *q = malloc(sizeof(request));
    if (q == NULL) {
        if (hdrs)
            rd_kafka_headers_destroy(hdrs);
        errno = ENOMEM;
        return -1;
    }
    q->callback = callback;
    q->privdata = privdata;
    q->start = nw_loop_monotonic();
    q->size = (msg->key ? msg->key_size : 0) + (msg->value ? msg->value_size : 0);

    /* copied (F_COPY), and never told from inside this call: librdkafka
     * reports delivery only through the queue */
    rd_kafka_resp_err_t err = rd_kafka_producev(p->rk,
            RD_KAFKA_V_TOPIC(msg->topic),
            RD_KAFKA_V_PARTITION(msg->partition < 0 ? RD_KAFKA_PARTITION_UA : msg->partition),
            RD_KAFKA_V_MSGFLAGS(RD_KAFKA_MSG_F_COPY),
            RD_KAFKA_V_KEY(msg->key, msg->key ? msg->key_size : 0),
            RD_KAFKA_V_VALUE((void *)msg->value, msg->value ? msg->value_size : 0),
            RD_KAFKA_V_HEADERS(hdrs),
            RD_KAFKA_V_OPAQUE(q),
            RD_KAFKA_V_END);
    if (err) {
        /* the headers stay the caller's when it fails */
        if (hdrs)
            rd_kafka_headers_destroy(hdrs);
        free(q);
        /* the one a program may wait out: told apart from the others */
        errno = err == RD_KAFKA_RESP_ERR__QUEUE_FULL ? ENOBUFS : EINVAL;
        return -1;
    }
    p->pending++;
    p->pending_bytes += q->size;
    return 0;
}

/* a number of the configuration librdkafka uses, defaults and all; 0 if
 * it can't be read */
static uint64_t conf_number(rd_kafka_t *rk, const char *name)
{
    char value[32];
    size_t size = sizeof(value);
    if (rd_kafka_conf_get(rd_kafka_conf(rk), name, value, &size) != RD_KAFKA_CONF_OK)
        return 0;
    return strtoull(value, NULL, 10);
}

as_kafka_producer *as_kafka_producer_create(as_kafka_producer_cfg *cfg)
{
    if (cfg->brokers == NULL || cfg->brokers[0] == 0)
        return NULL;
    nw_loop_init();
    as_kafka_producer *p = calloc(1, sizeof(as_kafka_producer));
    if (p == NULL)
        return NULL;
    p->loop = nw_default_loop;
    nw_timer_set(&p->more, 0, false, on_producer_more, p);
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
    /* the limits of its queue, as librdkafka took them */
    p->max_pending = (uint32_t)conf_number(p->rk, "queue.buffering.max.messages");
    p->max_bytes = conf_number(p->rk, "queue.buffering.max.kbytes") * 1024;
    return p;
}

void as_kafka_producer_get_stats(as_kafka_producer *p, as_kafka_producer_stats *stats)
{
    stats->pending = p->pending;
    stats->queued = rd_kafka_outq_len(p->rk);
    stats->pending_bytes = p->pending_bytes;
    stats->max_pending = p->max_pending;
    stats->max_bytes = p->max_bytes;
}

void as_kafka_producer_release(as_kafka_producer *p)
{
    p->releasing = true;
    nw_timer_stop(&p->more);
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
    as_kafka_consumer *c = opaque;
    tell(c->cfg.on_error, "kafka: %s: %s", rd_kafka_err2name(err), reason);
}

static void on_consumer_log(const rd_kafka_t *rk, int level, const char *fac, const char *buf)
{
    as_kafka_consumer *c = rd_kafka_opaque(rk);
    if (level <= LOG_WARNING)
        tell(c->cfg.on_error, "kafka %s: %s", fac, buf);
}

/* one message, or an event of the consumer in its place */
static void deliver(as_kafka_consumer *c, rd_kafka_message_t *m)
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
    as_kafka_record record = {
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
 * loop, as the pipe is written to again only once the queue was empty. none
 * while held: they stay in the queue */
static void consume(as_kafka_consumer *c)
{
    for (uint32_t n = 0; n < c->cfg.batch && !c->releasing && !c->held; ++n) {
        c->polling = true;
        rd_kafka_message_t *m = rd_kafka_consumer_poll(c->rk, 0);
        c->polling = false;
        if (m == NULL)
            return;
        deliver(c, m);
        rd_kafka_message_destroy(m);
    }
    /* as in serve_producer: started again, not set again */
    if (!c->releasing && !c->held)
        nw_timer_start(&c->more);
}

static void on_consumer_wakeup(struct ev_loop *loop, ev_io *io, int events)
{
    as_kafka_consumer *c = io->data;
    wakeup_drain(&c->wakeup);
    consume(c);
}

static void on_more(nw_timer *timer, void *privdata)
{
    consume(privdata);
}

/* pause or resume these partitions, or all this member has (NULL) */
static void pause_resume(as_kafka_consumer *c, rd_kafka_topic_partition_list_t *partitions, bool pause)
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

/* messages or not: within max.poll.interval.ms, or out of the group. what is
 * paused for that long has to be paused in librdkafka, for a poll that hands
 * over nothing */
static void on_tick(nw_timer *timer, void *privdata)
{
    as_kafka_consumer *c = privdata;
    if (c->held) {
        c->held = false;
        pause_resume(c, NULL, true);
    }
    consume(c);
}

/* a broadcast consumer commits nothing: where its partitions are, kept when
 * they go in a rebalance (it subscribed again, a new topic matches, a topic
 * got partitions), for when they come back: the one after the last handed
 * over. with none handed over since they came, what was kept before still
 * holds: where they started. messages may have been fetched since, and are
 * dropped by the rebalance: they come again */
static void save_positions(as_kafka_consumer *c, const rd_kafka_topic_partition_list_t *partitions)
{
    rd_kafka_topic_partition_list_t *at = rd_kafka_topic_partition_list_copy(partitions);
    if (rd_kafka_position(c->rk, at) == RD_KAFKA_RESP_ERR_NO_ERROR) {
        if (c->positions == NULL)
            c->positions = rd_kafka_topic_partition_list_new(at->cnt);
        for (int i = 0; i < at->cnt; ++i) {
            rd_kafka_topic_partition_t *a = &at->elems[i];
            if (a->offset < 0)
                continue;
            rd_kafka_topic_partition_t *k = rd_kafka_topic_partition_list_find(c->positions, a->topic, a->partition);
            if (k == NULL)
                k = rd_kafka_topic_partition_list_add(c->positions, a->topic, a->partition);
            k->offset = a->offset;
        }
    }
    rd_kafka_topic_partition_list_destroy(at);
}

/* and where they come back: there. those that come for the first time start
 * at their end (or at the beginning, with auto.offset.reset earliest, and
 * then would again). where that end is, is asked for here, and kept: until
 * the first message was handed over nothing else tells, and a rebalance
 * before it would start them at the end of then. it blocks the loop for a
 * round trip to the brokers. without an answer librdkafka looks for the end
 * by itself, later */
static void restore_positions(as_kafka_consumer *c, rd_kafka_topic_partition_list_t *partitions)
{
    if (c->positions == NULL)
        c->positions = rd_kafka_topic_partition_list_new(partitions->cnt);
    rd_kafka_topic_partition_list_t *fresh = rd_kafka_topic_partition_list_new(partitions->cnt);
    for (int i = 0; i < partitions->cnt; ++i) {
        rd_kafka_topic_partition_t *p = &partitions->elems[i];
        rd_kafka_topic_partition_t *k = rd_kafka_topic_partition_list_find(c->positions, p->topic, p->partition);
        if (k)
            p->offset = k->offset;
        else if (c->from_end)
            rd_kafka_topic_partition_list_add(fresh, p->topic, p->partition)->offset = RD_KAFKA_OFFSET_END;
    }
    if (fresh->cnt > 0 && rd_kafka_offsets_for_times(c->rk, fresh, END_WAIT_MS) == RD_KAFKA_RESP_ERR_NO_ERROR) {
        for (int i = 0; i < fresh->cnt; ++i) {
            rd_kafka_topic_partition_t *f = &fresh->elems[i];
            if (f->err || f->offset < 0)
                continue;
            rd_kafka_topic_partition_list_find(partitions, f->topic, f->partition)->offset = f->offset;
            rd_kafka_topic_partition_list_add(c->positions, f->topic, f->partition)->offset = f->offset;
        }
    }
    rd_kafka_topic_partition_list_destroy(fresh);
}

/* partitions come and go: served by rd_kafka_consumer_poll, on the loop
 * thread (and inside rd_kafka_consumer_close, for the last ones to go). they
 * start from what was committed, or as auto.offset.reset says; done here,
 * and not by librdkafka on its own, for a pause to hold across it */
static void on_rebalance(rd_kafka_t *rk, rd_kafka_resp_err_t err, rd_kafka_topic_partition_list_t *partitions,
        void *opaque)
{
    as_kafka_consumer *c = opaque;
    /* cooperative-sticky moves partitions one by one, the others all at once */
    bool cooperative = strcmp(rd_kafka_rebalance_protocol(rk), "COOPERATIVE") == 0;
    rd_kafka_error_t *error = NULL;
    rd_kafka_resp_err_t assign_err = RD_KAFKA_RESP_ERR_NO_ERROR;
    if (err == RD_KAFKA_RESP_ERR__ASSIGN_PARTITIONS) {
        if (c->broadcast)
            restore_positions(c, partitions);
        if (cooperative)
            error = rd_kafka_incremental_assign(rk, partitions);
        else
            assign_err = rd_kafka_assign(rk, partitions);
        /* those that come while paused are paused too */
        if (c->paused)
            pause_resume(c, partitions, true);
    } else if (err == RD_KAFKA_RESP_ERR__REVOKE_PARTITIONS) {
        if (c->broadcast)
            save_positions(c, partitions);
        if (cooperative)
            error = rd_kafka_incremental_unassign(rk, partitions);
        else
            assign_err = rd_kafka_assign(rk, NULL);
        /* librdkafka keeps a partition paused once it is gone: it would
         * still be when it comes back, after as_kafka_consumer_resume */
        if (c->paused)
            pause_resume(c, partitions, false);
    } else {
        tell(c->cfg.on_error, "kafka rebalance: %s", rd_kafka_err2str(err));
        rd_kafka_topic_partition_list_t *all = NULL;
        if ((c->paused || c->broadcast) && rd_kafka_assignment(rk, &all) != RD_KAFKA_RESP_ERR_NO_ERROR)
            all = NULL;
        if (all && c->broadcast)
            save_positions(c, all);
        assign_err = rd_kafka_assign(rk, NULL);
        if (all && c->paused)
            pause_resume(c, all, false);
        if (all)
            rd_kafka_topic_partition_list_destroy(all);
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
    snprintf(group, sizeof(group), "as_kafka-broadcast-%s-%d-%08x", host, (int)getpid(), random);
    return strdup(group);
}

as_kafka_consumer *as_kafka_consumer_create(as_kafka_consumer_cfg *cfg, void *privdata)
{
    if (cfg->brokers == NULL || cfg->brokers[0] == 0 || cfg->on_message == NULL)
        return NULL;
    nw_loop_init();
    as_kafka_consumer *c = calloc(1, sizeof(as_kafka_consumer));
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
    /* does it start at the end: "latest", or a word of librdkafka for it */
    char reset[32] = "";
    size_t size = sizeof(reset);
    rd_kafka_conf_get(rd_kafka_conf(c->rk), "auto.offset.reset", reset, &size);
    c->from_end = strcmp(reset, "latest") == 0 || strcmp(reset, "largest") == 0 || strcmp(reset, "end") == 0;
    nw_timer_start(&c->tick);
    return c;
}

int as_kafka_subscribe(as_kafka_consumer *c, const char *const *topics, int count)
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

int as_kafka_ack(as_kafka_consumer *c, const char *topic, int32_t partition, int64_t offset)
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

int as_kafka_header(as_kafka_record *record, const char *name, const void **value, size_t *size)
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

int as_kafka_header_at(as_kafka_record *record, size_t index, const char **name, const void **value,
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

void as_kafka_consumer_pause(as_kafka_consumer *c)
{
    if (c->releasing || c->paused)
        return;
    c->paused = true;
    /* called from inside the poll (by on_error): it may be about to hand over
     * a message, which only librdkafka can still hold back */
    if (c->polling) {
        pause_resume(c, NULL, true);
        return;
    }
    /* librdkafka goes on slowly after a pause: its thread that fetches sleeps
     * for up to a second, and the resume does not wake it. so it is not told
     * of a short one: the messages just stay in its queue. a second from now
     * on_tick tells it */
    c->held = true;
    nw_timer_stop(&c->tick);
    nw_timer_set(&c->tick, POLL_INTERVAL, true, on_tick, c);
    nw_timer_start(&c->tick);
}

void as_kafka_consumer_resume(as_kafka_consumer *c)
{
    if (c->releasing || !c->paused)
        return;
    c->paused = false;
    if (c->held) {
        /* never from in here: in the next turn of the loop */
        c->held = false;
        nw_timer_start(&c->more);
    } else {
        pause_resume(c, NULL, false);
    }
}

void as_kafka_consumer_release(as_kafka_consumer *c)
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
    if (c->positions)
        rd_kafka_topic_partition_list_destroy(c->positions);
    free((char *)c->cfg.brokers);
    free((char *)c->cfg.group);
    free(c);
}
