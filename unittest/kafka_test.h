/*
 * shared by the tests of clients/ut_kafka: the mock cluster of librdkafka
 * (test.mock.num.brokers), a producer on it, consumers, what they saw
 */
# ifndef _UT_KAFKA_TEST_H_
# define _UT_KAFKA_TEST_H_

# include "common.h"
# include <time.h>
# include <pthread.h>
# include "ut_kafka.h"
/* after rdkafka.h, which ut_kafka.h brings */
# include <librdkafka/rdkafka_mock.h>

static pthread_t loop_thread;
static int done_count;
static int errors;
static char last_error[512];

UT_UNUSED static void on_done(ut_kafka_status status, double seconds, const char *topic, const char *message)
{
    CHECK(topic != NULL && message != NULL);
    CHECK(seconds >= 0);
    CHECK((status == UT_KAFKA_OK) == (message[0] == 0));
    done_count++;
}

UT_UNUSED static void on_error(const char *message)
{
    errors++;
    snprintf(last_error, sizeof(last_error), "%s", message);
}

UT_UNUSED static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static nw_timer beat;
UT_UNUSED static void on_beat(nw_timer *timer, void *privdata) {}

UT_UNUSED static void wait_for(int *count, int want, double max)
{
    double end = now() + max;
    while (*count < want && now() < end)
        ev_run(nw_default_loop, EVRUN_ONCE);
}

/* a producer on the mock cluster, with more config after the mock's */
UT_UNUSED static void run_for(double seconds)
{
    int never = 0;
    wait_for(&never, 1, seconds);
}

UT_UNUSED static ut_kafka_producer *producer(double timeout, double flush_timeout, const char *const *more)
{
    const char *config[16] = { "test.mock.num.brokers", "1", NULL };
    int n = 2;
    for (const char *const *c = more; c && *c; ++c)
        config[n++] = *c;
    config[n] = NULL;
    ut_kafka_producer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.brokers = "localhost:9092";      /* replaced by the mock's */
    cfg.config = config;
    cfg.timeout = timeout;
    cfg.flush_timeout = flush_timeout;
    cfg.on_error = on_error;
    cfg.on_done = on_done;
    ut_kafka_producer *p = ut_kafka_producer_create(&cfg);
    CHECK(p != NULL);
    return p;
}

/* what the callbacks saw */
typedef struct seen {
    int count;
    int ok;
    int in_call;
    int other_thread;
    ut_kafka_status status;
    int error;
    int32_t partition;
    int64_t offset;
    char value[64];
} seen;

static bool producing;

UT_UNUSED static void on_reply(ut_kafka_reply *r, void *privdata)
{
    seen *s = privdata;
    s->count++;
    s->in_call += producing;
    s->other_thread += !pthread_equal(pthread_self(), loop_thread);
    s->ok += r->status == UT_KAFKA_OK;
    s->status = r->status;
    s->error = r->error;
    s->partition = r->partition;
    s->offset = r->offset;
    snprintf(s->value, sizeof(s->value), "%.*s", (int)r->value_size, r->value ? (const char *)r->value : "");
    if (r->status == UT_KAFKA_OK) {
        CHECK(r->partition >= 0 && r->offset >= 0 && r->error == 0 && r->message[0] == 0);
    } else {
        CHECK(r->partition == -1 && r->offset == -1 && r->error != 0 && r->message[0] != 0);
    }
}

UT_UNUSED static int produce(ut_kafka_producer *p, const char *topic, const char *key, const char *value,
        const char *const *headers, seen *s)
{
    ut_kafka_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.topic = topic;
    msg.partition = -1;
    msg.key = key;
    msg.key_size = key ? strlen(key) : 0;
    msg.value = value;
    msg.value_size = value ? strlen(value) : 0;
    msg.headers = headers;
    producing = true;
    int ret = ut_kafka_produce(p, &msg, on_reply, s);
    producing = false;
    return ret;
}

/*
 * the consumer
 */

/* what a consumer got */
typedef struct got {
    int count;
    int other_thread;
    /* value -> times seen, for values "v<n>" */
    int seen[256];
    /* the last offset of each partition, to check the order */
    int64_t last[8];
    int out_of_order;
    int64_t first_offset;
    /* what to ack by hand: up to this offset, -1 for none */
    int64_t ack_up_to;
    int acked;
    /* pause the consumer once this many came, 0 for never */
    int pause_at;
} got;

UT_UNUSED static void on_message(ut_kafka_consumer *c, ut_kafka_record *r)
{
    got *g = c->privdata;
    if (g->count == 0)
        g->first_offset = r->offset;
    g->count++;
    g->other_thread += !pthread_equal(pthread_self(), loop_thread);
    CHECK(r->partition >= 0 && r->partition < 8);
    if (g->count > 1 && r->offset <= g->last[r->partition])
        g->out_of_order++;
    g->last[r->partition] = r->offset;
    int n;
    if (r->value_size > 1 && sscanf(r->value, "v%d", &n) == 1 && n >= 0 && n < 256)
        g->seen[n]++;
    CHECK(r->raw != NULL && r->timestamp > 0);
    if (!c->cfg.auto_ack && r->offset <= g->ack_up_to) {
        CHECK_EQ(ut_kafka_ack(c, r->topic, r->partition, r->offset), 0);
        g->acked++;
    }
    if (g->pause_at && g->count == g->pause_at)
        ut_kafka_consumer_pause(c);
}

/* the coordinator of the mock cluster keeps a member that left (it answers
 * the LeaveGroup, and goes on waiting for it) until the rebalance timeout,
 * max.poll.interval.ms, 5 minutes by default: short on the mock, so that the
 * next member of the group gets in. the mock takes short sessions, which a
 * real broker would not (group.min.session.timeout.ms, 6 s): for the mock
 * only */
UT_UNUSED static const char *mock_group[] = { "max.poll.interval.ms", "3000", "session.timeout.ms", "3000",
    "heartbeat.interval.ms", "500", NULL };

UT_UNUSED static ut_kafka_consumer *consumer(const char *brokers, const char *group, const char *topic,
        bool auto_ack, uint32_t batch, const char *const *more, got *g)
{
    const char *config[16] = { "auto.offset.reset", "earliest", NULL };
    int n = 2;
    for (const char *const *c = more; c && *c; ++c)
        config[n++] = *c;
    config[n] = NULL;
    ut_kafka_consumer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.brokers = brokers;
    cfg.group = group;
    cfg.config = config;
    cfg.auto_ack = auto_ack;
    cfg.batch = batch;
    cfg.on_message = on_message;
    cfg.on_error = on_error;
    memset(g, 0, sizeof(*g));
    for (int i = 0; i < 8; ++i)
        g->last[i] = -1;
    g->ack_up_to = -1;
    ut_kafka_consumer *c = ut_kafka_consumer_create(&cfg, g);
    CHECK(c != NULL);
    CHECK_EQ(ut_kafka_subscribe(c, &topic, 1), 0);
    return c;
}

/* n messages "v<from>" ... to topic, all written */
UT_UNUSED static void produce_values(ut_kafka_producer *p, const char *topic, int from, int n)
{
    static seen s[256];
    memset(s, 0, sizeof(s));
    int before = done_count;
    for (int i = from; i < from + n; ++i) {
        char key[16], value[16];
        snprintf(key, sizeof(key), "k%d", i % 5);
        snprintf(value, sizeof(value), "v%d", i);
        CHECK_EQ(produce(p, topic, key, value, NULL, &s[i]), 0);
    }
    wait_for(&done_count, before + n, 10);
    for (int i = from; i < from + n; ++i)
        CHECK_EQ(s[i].ok, 1);
}

UT_UNUSED static const char *bootstraps(ut_kafka_producer *p)
{
    return rd_kafka_mock_cluster_bootstraps(rd_kafka_handle_mock_cluster(p->rk));
}


/* a broadcast consumer: no group, and nothing else set but more (the
 * tuning of the mock, mock_group: a rebalance there waits for
 * max.poll.interval.ms otherwise) */
UT_UNUSED static ut_kafka_consumer *broadcaster(const char *brokers, const char *topic, const char *const *more,
        got *g)
{
    ut_kafka_consumer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.brokers = brokers;
    cfg.config = more;
    cfg.auto_ack = true;
    cfg.on_message = on_message;
    cfg.on_error = on_error;
    memset(g, 0, sizeof(*g));
    for (int i = 0; i < 8; ++i)
        g->last[i] = -1;
    g->ack_up_to = -1;
    ut_kafka_consumer *c = ut_kafka_consumer_create(&cfg, g);
    CHECK(c != NULL);
    CHECK(c->broadcast);
    CHECK(strncmp(c->cfg.group, "ut_kafka-broadcast-", 19) == 0);
    CHECK_EQ(ut_kafka_subscribe(c, &topic, 1), 0);
    return c;
}

/* until c has its partitions, and has asked where the newest is */
UT_UNUSED static void wait_assigned(ut_kafka_consumer *c, int partitions, double max)
{
    double end = now() + max;
    int count = 0;
    while (count < partitions && now() < end) {
        ev_run(nw_default_loop, EVRUN_ONCE);
        rd_kafka_topic_partition_list_t *list = NULL;
        if (rd_kafka_assignment(c->rk, &list) == 0) {
            count = list->cnt;
            rd_kafka_topic_partition_list_destroy(list);
        }
    }
    CHECK_EQ(count, partitions);
    /* "latest" is looked up once a partition is assigned: what is produced
     * before the answer would be counted as old */
    run_for(1);
}

/* the loop thread, and a beat so that a turn of the loop never waits long */
UT_UNUSED static void kafka_test_start(void)
{
    loop_thread = pthread_self();
    nw_loop_init();
    nw_timer_set(&beat, 0.01, true, on_beat, NULL);
    nw_timer_start(&beat);
}

UT_UNUSED static void kafka_test_end(void)
{
    nw_timer_stop(&beat);
    nw_loop_release();
}

# endif
