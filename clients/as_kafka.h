/*
 * Kafka on the loop, with librdkafka: a producer, whose messages are told
 * on the loop thread once written or failed, and a consumer of a group,
 * whose messages are handed over on the loop thread; the threads of
 * librdkafka kept out of sight.
 */

# ifndef _AS_KAFKA_H_
# define _AS_KAFKA_H_

# include <stdint.h>
# include <stdbool.h>
# include <librdkafka/rdkafka.h>

# include "nw_loop.h"
# include "nw_timer.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * a producer is one librdkafka handle, owned by the loop of the thread that
 * created it: messages are given there, and their callbacks are called
 * there. it is not to be used from another thread; with a nw_hub, give it
 * one thread (the main thread, or a nw_exe) and hand it the messages of the
 * workers, as one handle is meant for the whole process.
 *
 *   as_kafka_producer_create    connects, in the background: messages may
 *                               be given at once and wait in its queue
 *   as_kafka_produce            a message: copied, batched with others,
 *                               sent, and its callback called once it is
 *                               written or has failed
 *   as_kafka_producer_release   waits up to flush_timeout for what is not
 *                               written yet, then gives up on the rest
 *
 * threads: librdkafka runs threads of its own, a few per handle (one per
 * broker, and some more), whatever is done here. they never call back into
 * the application: their results wait in a queue, which wakes the loop
 * through a pipe, and are handed over on the loop thread.
 * they block all signals, those of a fault too: a crash in one of them
 * ends the process at once, not through nw_log_catch_crashes, and what the
 * buffers of nw_log hold is not written.
 *
 * what a message can come to (see as_kafka_status): written, not written,
 * or not known. librdkafka retries on its own within timeout; a message
 * that was sent and whose answer was lost may have been written. with
 * enable.idempotence (on by default here) a retry never writes it twice.
 *
 * a fatal error makes the handle of librdkafka useless for good: with
 * enable.idempotence, when it can't keep its promise any more (the brokers
 * lost messages it wrote, say), a rare thing. on_fatal tells it; from then
 * on as_kafka_produce returns -1, and what waits is told AS_KAFKA_ERROR
 * (never sent) or AS_KAFKA_UNKNOWN (on its way). the simplest is to end the
 * process, and start again.
 *
 * configuration: any property of librdkafka (CONFIGURATION.md of librdkafka)
 * can be given in cfg.config, which wins over what is set here: acks,
 * linger.ms, compression.type, security.protocol (SASL, SSL: TLS is done by
 * librdkafka itself) ...
 *
 * the callbacks may produce, but not release the producer.
 */

typedef struct as_kafka_producer as_kafka_producer;

typedef enum as_kafka_status {
    /* written: partition and offset tell where */
    AS_KAFKA_OK,
    /* not written: the broker refused it (too big, no such topic ...) or it
     * never left (no broker within timeout). error and message say why */
    AS_KAFKA_ERROR,
    /* written or not, nobody knows: it was sent, and the answer did not come
     * (a connection lost, the timeout passed, the producer released) */
    AS_KAFKA_UNKNOWN,
    /* the producer was released while it waited to be sent: not written */
    AS_KAFKA_SHUTDOWN,
} as_kafka_status;

/* a message to produce. everything is copied */
typedef struct as_kafka_msg {
    /* must */
    const char *topic;
    /* -1: chosen by the key (the same key goes to the same partition), or
     * spread when there is none */
    int32_t partition;
    /* optional, either may be NULL */
    const void *key;
    size_t key_size;
    const void *value;
    size_t value_size;
    /* optional: name, value, name, value ..., NULL at the end (the values
     * strings) */
    const char *const *headers;
} as_kafka_msg;

typedef struct as_kafka_reply {
    as_kafka_status status;
    const char *topic;
    /* where it was written; -1 when that is not known */
    int32_t partition;
    int64_t offset;
    /* the rd_kafka_resp_err_t of librdkafka, 0 with AS_KAFKA_OK */
    int error;
    /* what went wrong, "" with AS_KAFKA_OK */
    const char *message;
    /* the key and the value as they were given, for a log or a retry */
    const void *key;
    size_t key_size;
    const void *value;
    size_t value_size;
} as_kafka_reply;

/* the reply and all it points to are only valid during the call */
typedef void (*as_kafka_callback)(as_kafka_reply *reply, void *privdata);

typedef struct as_kafka_producer_cfg {
    /* must: the brokers to start from, "host1:9092,host2:9092" */
    const char *brokers;
    /* optional: more properties of librdkafka, name, value, name, value ...,
     * NULL at the end: { "security.protocol", "SASL_SSL", "compression.type",
     * "lz4", NULL } */
    const char *const *config;
    /* seconds a message may take to be written, retries included
     * (delivery.timeout.ms). 0 for 30. librdkafka looks for the messages
     * that are over it once a second: one may be told up to a second late */
    double timeout;
    /* seconds as_kafka_producer_release waits for what is not written yet,
     * 0 for 5 */
    double flush_timeout;
    /* optional: what went wrong with the brokers, the warnings and errors of
     * librdkafka, for the log. nothing is printed otherwise */
    void (*on_error)(const char *message);
    /* optional: every message when it ends, with its status, the seconds it
     * took from as_kafka_produce on, its topic and what went wrong ("" if
     * nothing did). called before its callback */
    void (*on_done)(as_kafka_status status, double seconds, const char *topic, const char *message);
    /* optional: a fatal error (see above), once, with what librdkafka says:
     * the producer is good for nothing from now on. to end the process,
     * nw_loop_break; not to release the producer from inside */
    void (*on_fatal)(const char *message);
} as_kafka_producer_cfg;

/* how it stands now: counts over time are on_done's.
 *
 * pending and pending_bytes against their limits say how full the queue
 * is: a program that would rather refuse a request than have its messages
 * refused looks at them before it takes the request in, and refuses it
 * while they are near the limits. only its own thread adds to the queue,
 * so the room it saw is still there when it produces; leave enough for
 * all the messages of a request:
 *
 *   as_kafka_producer_get_stats(p, &st);
 *   if ((st.max_pending && st.pending > st.max_pending / 10 * 8) ||
 *           st.pending_bytes > st.max_bytes / 10 * 8)
 *       refuse it, busy;
 *
 * pending is counted from as_kafka_produce to the callback, a little longer
 * than librdkafka counts it: the limits are reached here first */
typedef struct as_kafka_producer_stats {
    /* given to as_kafka_produce, not told yet */
    uint32_t pending;
    /* of those, still in the queues of librdkafka (rd_kafka_outq_len) */
    int queued;
    /* the bytes of the key and the value of the pending ones */
    uint64_t pending_bytes;
    /* the limits of the queue, as librdkafka took them from config:
     * queue.buffering.max.messages (0: none) and queue.buffering.max.kbytes,
     * in bytes */
    uint32_t max_pending;
    uint64_t max_bytes;
} as_kafka_producer_stats;

/* a queue of the handle, and the pipe it writes to when it gets something
 * while empty: what wakes the loop. internal */
struct as_kafka_wakeup {
    rd_kafka_queue_t *queue;
    int fds[2];
    ev_io io;
};

/* the fields are for reading only */
struct as_kafka_producer {
    /* for the user */

    as_kafka_producer_cfg cfg;
    /* the handle of librdkafka, for what is not wrapped here (metadata,
     * rd_kafka_outq_len ...): not to produce on it, or to poll it */
    rd_kafka_t *rk;

    /* the rest is internal */

    struct ev_loop *loop;
    struct as_kafka_wakeup wakeup;
    uint32_t pending;
    uint64_t pending_bytes;
    uint32_t max_pending;
    uint64_t max_bytes;
    /* the rest of the queue, next turn */
    nw_timer more;
    bool releasing;
};

/* create the producer and start connecting. cfg is copied, its strings
 * too. return NULL without brokers, with a property librdkafka does not
 * take (on_error says which), or if memory runs out */
as_kafka_producer *as_kafka_producer_create(as_kafka_producer_cfg *cfg);

/* produce msg: everything copied. callback (may be NULL) is called once, on
 * this thread, never inside this call. return 0, or -1 if the message
 * can't be taken, callback then not called: errno ENOBUFS, its queue is
 * full (queue.buffering.max.messages or .kbytes, see the stats to refuse
 * before it is); EINVAL, it is too big (message.max.bytes), the partition
 * does not exist, the producer is being released; ENOMEM */
int as_kafka_produce(as_kafka_producer *p, as_kafka_msg *msg, as_kafka_callback callback, void *privdata);

void as_kafka_producer_get_stats(as_kafka_producer *p, as_kafka_producer_stats *stats);

/* wait up to flush_timeout for the messages not written yet (the loop does
 * not run meanwhile: their callbacks are called from inside), give up on
 * the rest (AS_KAFKA_SHUTDOWN, or AS_KAFKA_UNKNOWN for one on its way), and
 * free the producer. not from a callback of the producer */
void as_kafka_producer_release(as_kafka_producer *p);

/*
 * the consumer
 *
 * a member of a consumer group: the partitions of the topics it subscribed
 * to are shared out among the members (one member reads a partition), and
 * shared out again when one comes or goes (a rebalance, done by librdkafka
 * on its own). its messages come in on_message, on the loop thread, those
 * of a partition in their order. like the producer, it belongs to the loop
 * that created it.
 *
 * two ways to read:
 *
 *   group set     the members of the group share the partitions, and the
 *                 group goes on after a restart from where it was: each
 *                 message is read by one member, at least once
 *   group NULL    broadcast: every consumer gets every message, from the
 *                 time it starts, and nothing is committed: a restart goes
 *                 on from the newest (a rebalance, where it was: it keeps
 *                 that in memory). it is a group of its own (a name made
 *                 up, of this host and process), alone in it, so it gets all
 *                 partitions; the first ones come once it has joined, a few
 *                 seconds after the start (group.initial.rebalance.delay.ms
 *                 of the broker, 3 s by default): what is produced before is
 *                 not seen. for each that comes the first time the brokers
 *                 are asked where it ends, which blocks the loop for a round
 *                 trip (1 s at most). acks do nothing
 *
 * where a group goes on after a restart: the offsets are committed by
 * librdkafka now and then (auto.commit.interval.ms, 5 s), and at the
 * release, but only those that were acked. with auto_ack a message is
 * acked when on_message returns; without, by as_kafka_ack, when the
 * application is done with it (a write to a database that ends later,
 * say). either way a message is acked only once it was dealt with, so none
 * is lost.
 *
 * but one can come twice (at least once, not exactly once): what was acked
 * and not committed yet comes again after a crash (up to 5 s of messages),
 * or to the member that takes over a partition from one that is too slow
 * (over max.poll.interval.ms) or cut off (over session.timeout.ms); and a
 * message that a producer sent again comes twice, at two offsets. where
 * twice is once too many, the application tells them apart itself: by a
 * key of its own (a unique key in its database, INSERT ... ON CONFLICT DO
 * NOTHING), or by topic, partition and offset, kept for every partition in
 * the same transaction as what the message did (the offset of another
 * partition says nothing; and a producer's second copy has an offset of
 * its own, only a key catches it).
 *
 * group.instance.id (static membership) is not to be used: a member whose
 * id another member took gets a fatal error, reads nothing more, and with
 * librdkafka 2.3 never comes back from its destroy (seen in a test):
 * as_kafka_consumer_release would hang.
 *
 * the strategy of the assignment is librdkafka's own (range,roundrobin).
 * cooperative-sticky (partition.assignment.strategy in config) moves fewer
 * partitions in a rebalance, but a consumer closed while a commit is on its
 * way does not leave the group (librdkafka 2.3 at least): its partitions
 * then wait session.timeout.ms for the others, at every restart.
 *
 * the poll that librdkafka asks for at least every max.poll.interval.ms
 * (or the member is put out of the group) is done here: when messages come,
 * and once a second when none do.
 */

typedef struct as_kafka_consumer as_kafka_consumer;

/* a message as it was read: only valid during on_message */
typedef struct as_kafka_record {
    const char *topic;
    int32_t partition;
    int64_t offset;
    const void *key;
    size_t key_size;
    const void *value;
    size_t value_size;
    /* milliseconds since 1970, as the producer or the broker put it; -1 if
     * none */
    int64_t timestamp;
    /* the message of librdkafka, for what is not here */
    const rd_kafka_message_t *raw;
} as_kafka_record;

/* the headers of a record, during on_message. a value is bytes, size of
 * them, with no \0 at the end (a string given to as_kafka_produce has none
 * here either); NULL and 0 for a header with no value.
 *
 * header: the value of name (the last, if it is there more than once).
 * header_at: the one at index, from 0 on, with its name, to go through all.
 * return 0, or -1 when there is no such header */
int as_kafka_header(as_kafka_record *record, const char *name, const void **value, size_t *size);
int as_kafka_header_at(as_kafka_record *record, size_t index, const char **name, const void **value,
        size_t *size);

typedef struct as_kafka_consumer_cfg {
    /* must: the brokers to start from */
    const char *brokers;
    /* the consumer group; NULL for a broadcast consumer (see above) */
    const char *group;
    /* optional: more properties of librdkafka, as for the producer:
     * auto.offset.reset (where a group with no offset yet starts: "latest"
     * by default, "earliest" for all there is), session.timeout.ms ... */
    const char *const *config;
    /* ack each message when on_message returns. without it, as_kafka_ack
     * does, and must be called for every message, in the order of its
     * partition. nothing is acked by a broadcast consumer */
    bool auto_ack;
    /* messages handed over in one turn of the loop at most, 0 for 1000: the
     * rest in the next, so that the loop goes on with other work */
    uint32_t batch;
    /* must */
    void (*on_message)(as_kafka_consumer *c, as_kafka_record *record);
    /* optional: what went wrong (a topic that does not exist, brokers that
     * can't be reached ...), and the warnings of librdkafka, for the log */
    void (*on_error)(const char *message);
} as_kafka_consumer_cfg;

/* the fields are for reading only */
struct as_kafka_consumer {
    /* for the user */

    as_kafka_consumer_cfg cfg;
    /* the handle of librdkafka, for what is not wrapped here (assignment,
     * committed offsets ...): not to poll it */
    rd_kafka_t *rk;
    /* the one given to as_kafka_consumer_create */
    void *privdata;
    /* made with group NULL: every message, from its start on */
    bool broadcast;
    /* between as_kafka_consumer_pause and as_kafka_consumer_resume */
    bool paused;

    /* the rest is internal */

    /* a broadcast consumer: where its partitions were when a rebalance took
     * them, to go on there when they come back; and does it start at the end
     * of a partition it never had (auto.offset.reset) */
    rd_kafka_topic_partition_list_t *positions;
    bool from_end;
    struct ev_loop *loop;
    /* the consumer queue, where the main queue is forwarded to as well */
    struct as_kafka_wakeup wakeup;
    /* the poll of every second; and the rest of a batch, next turn */
    nw_timer tick;
    nw_timer more;
    /* paused, for less than a second yet: not polled, librdkafka not told */
    bool held;
    /* inside rd_kafka_consumer_poll */
    bool polling;
    bool releasing;
};

/* create the consumer and join the group, in the background. cfg is copied,
 * its strings too (cfg.group is the made up name of a broadcast consumer).
 * return NULL without brokers or on_message, with a property librdkafka does
 * not take (on_error says which), or if memory runs out */
as_kafka_consumer *as_kafka_consumer_create(as_kafka_consumer_cfg *cfg, void *privdata);

/* the topics to read, count of them (one that starts with ^ is a regular
 * expression: every topic it matches, also those made later), in place of
 * those before. a partition starts where the group was (what was
 * committed); where it committed nothing yet (a new group, a new topic), as
 * auto.offset.reset says: "latest" by default (what comes from now on),
 * "earliest" for all there is. a broadcast consumer commits nothing: from
 * the newest, unless auto.offset.reset says otherwise. return 0 or -1 */
int as_kafka_subscribe(as_kafka_consumer *c, const char *const *topics, int count);

/* without auto_ack: done with this message, of on_message, which may have
 * returned long ago. the offset after it is committed with the next commit.
 * return 0, or -1 if the partition is not this member's any more (a
 * rebalance gave it to another, which reads it again from the last commit).
 * a broadcast consumer remembers nothing: 0, and nothing done */
int as_kafka_ack(as_kafka_consumer *c, const char *topic, int32_t partition, int64_t offset);

/* stop handing over messages, for an application that can't take more now
 * (as many as it can deal with at a time are not done yet, say), and go on.
 * no on_message comes after the pause, also when it is called from inside
 * one, and none from inside the resume. nothing is lost. a pause of less than
 * a second costs nothing: what was fetched waits, and comes right after the
 * resume. with a longer one librdkafka stops fetching, and fetches again what
 * it had not handed over yet: the next message may take a second or so to
 * come. the consumer stays in the group meanwhile (it still polls every
 * second), and partitions that come to it in a rebalance are paused too. acks
 * go on as before. calling either again does nothing */
void as_kafka_consumer_pause(as_kafka_consumer *c);
void as_kafka_consumer_resume(as_kafka_consumer *c);

/* leave the group, after a last commit of what was acked, and free the
 * consumer. it blocks for that (the loop does not run meanwhile): a moment,
 * but if no broker answers, session.timeout.ms (45 s by default), which
 * librdkafka waits for them whatever it is told; a shorter session
 * (session.timeout.ms in config, 6 s at least on a broker) shortens it,
 * and finds a member that is gone sooner too. no on_message comes from
 * inside. not from a callback of the consumer */
void as_kafka_consumer_release(as_kafka_consumer *c);

# ifdef __cplusplus
}
# endif

# endif
