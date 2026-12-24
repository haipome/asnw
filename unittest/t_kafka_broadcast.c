/* clients/as_kafka, the broadcast consumer, against the mock cluster of
 * librdkafka; and against a real broker too, given ASNW_KAFKA_BROKERS */
# include "kafka_test.h"

/* the partitions c has now */
static int assigned(as_kafka_consumer *c)
{
    rd_kafka_topic_partition_list_t *list = NULL;
    int count = -1;
    if (rd_kafka_assignment(c->rk, &list) == 0) {
        count = list->cnt;
        rd_kafka_topic_partition_list_destroy(list);
    }
    return count;
}

static void check_broadcast(const char *brokers, as_kafka_producer *p, const char *topic, const char *other,
        int partitions, const char *const *tuning)
{
    /* every consumer gets every message from its start on, none of before;
     * one started again gets the new ones only */
    produce_values(p, topic, 0, 5);
    got a, b;
    as_kafka_consumer *ca = broadcaster(brokers, topic, tuning, &a);
    as_kafka_consumer *cb = broadcaster(brokers, topic, tuning, &b);
    CHECK(strcmp(ca->cfg.group, cb->cfg.group) != 0);
    wait_assigned(ca, partitions, 20);
    wait_assigned(cb, partitions, 20);
    produce_values(p, topic, 5, 10);
    wait_for(&a.count, 10, 10);
    wait_for(&b.count, 10, 10);
    run_for(0.5);
    CHECK_EQ(a.count, 10);
    CHECK_EQ(b.count, 10);
    for (int i = 0; i < 15; ++i) {
        CHECK_EQ(a.seen[i], i >= 5);
        CHECK_EQ(b.seen[i], i >= 5);
    }
    CHECK_EQ(as_kafka_ack(ca, topic, 0, 0), 0);

    as_kafka_consumer_release(ca);
    ca = broadcaster(brokers, topic, tuning, &a);
    wait_assigned(ca, partitions, 20);
    produce_values(p, topic, 15, 3);
    wait_for(&a.count, 3, 10);
    wait_for(&b.count, 13, 10);
    run_for(0.5);
    CHECK_EQ(a.count, 3);
    CHECK_EQ(b.count, 13);
    for (int i = 15; i < 18; ++i)
        CHECK_EQ(a.seen[i], 1);

    /* a rebalance goes on where it was: subscribed again, to one topic
     * more, cb gives its partitions back and gets them again; what is
     * produced while it has none comes all the same, once */
    const char *both[] = { topic, other };
    CHECK_EQ(as_kafka_subscribe(cb, both, 2), 0);
    double end = now() + 20;
    while (assigned(cb) != 0 && now() < end)
        ev_run(nw_default_loop, EVRUN_ONCE);
    CHECK_EQ(assigned(cb), 0);
    produce_values(p, topic, 18, 5);
    wait_for(&b.count, 18, 20);
    run_for(0.5);
    CHECK_EQ(b.count, 18);
    for (int i = 18; i < 23; ++i)
        CHECK_EQ(b.seen[i], 1);
    as_kafka_consumer_release(ca);
    as_kafka_consumer_release(cb);
}

static void test_broadcast(void)
{
    done_count = errors = 0;
    as_kafka_producer *p = producer(5, 1, NULL);
    CHECK_EQ(rd_kafka_mock_topic_create(rd_kafka_handle_mock_cluster(p->rk), "t_bcast", 3, 1), 0);
    CHECK_EQ(rd_kafka_mock_topic_create(rd_kafka_handle_mock_cluster(p->rk), "t_bcast2", 1, 1), 0);
    double start = now();
    check_broadcast(bootstraps(p), p, "t_bcast", "t_bcast2", 3, mock_group);
    fprintf(stderr, "broadcast on the mock: %.2fs\n", now() - start);
    as_kafka_producer_release(p);
}

/* two topics, the messages of the second fetched and waiting behind those of
 * the first, when the consumer subscribes to a third: the rebalance drops
 * what was fetched, and it comes again, all of it. regression (fixed): the
 * consumer went on behind them, and none came */
static struct {
    int first;
    int second;
    int64_t next;
} queued;

static void on_queued(as_kafka_consumer *c, as_kafka_record *r)
{
    if (strcmp(r->topic, "t_q1") == 0) {
        usleep(500);            /* the others wait */
        if (++queued.first == 300) {
            const char *three[] = { "t_q1", "t_q2", "t_q3" };
            CHECK_EQ(as_kafka_subscribe(c, three, 3), 0);
        }
    } else {
        CHECK_EQ(r->offset, queued.next);
        queued.next++;
        queued.second++;
    }
}

static void test_queued_in_rebalance(bool earliest)
{
    done_count = errors = 0;
    memset(&queued, 0, sizeof(queued));
    as_kafka_producer *p = producer(5, 1, NULL);
    rd_kafka_mock_cluster_t *mock = rd_kafka_handle_mock_cluster(p->rk);
    const char *topics[] = { "t_q1", "t_q2", "t_q3" };
    for (int i = 0; i < 3; ++i)
        CHECK_EQ(rd_kafka_mock_topic_create(mock, topics[i], 1, 1), 0);
    enum { N = 1100 };
    static seen sent;
    for (int i = 0; earliest && i < N; ++i)
        CHECK_EQ(produce(p, topics[i >= N - 100], NULL, "v1", NULL, &sent), 0);
    if (earliest)
        wait_for(&done_count, N, 10);
    const char *config[16];
    int n = 0;
    for (const char **c = mock_group; *c; ++c)
        config[n++] = *c;
    if (earliest) {
        config[n++] = "auto.offset.reset";
        config[n++] = "earliest";
    }
    config[n] = NULL;
    as_kafka_consumer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.brokers = bootstraps(p);
    cfg.config = config;
    cfg.on_message = on_queued;
    cfg.on_error = on_error;
    as_kafka_consumer *c = as_kafka_consumer_create(&cfg, NULL);
    CHECK(c != NULL);
    CHECK_EQ(as_kafka_subscribe(c, topics, 2), 0);
    if (!earliest) {
        wait_assigned(c, 2, 20);
        for (int i = 0; i < N; ++i)
            CHECK_EQ(produce(p, topics[i >= N - 100], NULL, "v1", NULL, &sent), 0);
    }
    wait_for(&queued.second, 100, 25);
    fprintf(stderr, "queued in a rebalance, from the %s: %d of 1000 and %d of 100\n",
            earliest ? "beginning" : "end", queued.first, queued.second);
    CHECK_EQ(queued.second, 100);
    wait_for(&queued.first, 1000, 10);
    CHECK_EQ(queued.first, 1000);
    as_kafka_consumer_release(c);
    as_kafka_producer_release(p);
}

/* on a real broker (ASNW_KAFKA_BROKERS): the same */
static void test_real(void)
{
    const char *brokers = getenv("ASNW_KAFKA_BROKERS");
    if (brokers == NULL || brokers[0] == 0) {
        printf("real broker not checked: ASNW_KAFKA_BROKERS is not set\n");
        return;
    }
    done_count = errors = 0;
    as_kafka_producer_cfg pcfg;
    memset(&pcfg, 0, sizeof(pcfg));
    pcfg.brokers = brokers;
    pcfg.on_done = on_done;
    as_kafka_producer *p = as_kafka_producer_create(&pcfg);
    CHECK(p != NULL);
    char topic[64];
    /* made by the first produce, with the partitions of the broker; the
     * one message is from before the consumers start */
    snprintf(topic, sizeof(topic), "t_kafka_bcast_%d", (int)getpid());
    produce_values(p, topic, 200, 1);
    rd_kafka_topic_t *rkt = rd_kafka_topic_new(p->rk, topic, NULL);
    const struct rd_kafka_metadata *md = NULL;
    CHECK_EQ(rd_kafka_metadata(p->rk, 0, rkt, &md, 5000), 0);
    int partitions = md->topics[0].partition_cnt;
    rd_kafka_metadata_destroy(md);
    rd_kafka_topic_destroy(rkt);
    char other[64];
    snprintf(other, sizeof(other), "t_kafka_bcast2_%d", (int)getpid());
    produce_values(p, other, 200, 1);
    double start = now();
    check_broadcast(brokers, p, topic, other, partitions, NULL);
    fprintf(stderr, "broadcast on the real broker, %d partitions: %.2fs\n", partitions, now() - start);
    as_kafka_producer_release(p);
}

int main(void)
{
# ifdef __SANITIZE_THREAD__
    /* librdkafka starts its threads with thrd_create (C11), which the
     * ThreadSanitizer of gcc 13 does not intercept: they are unknown to it,
     * and it crashes in the first malloc of one */
    printf("skipped: librdkafka's threads (thrd_create) are unknown to tsan\n");
    return 0;
# endif
    kafka_test_start();
    test_broadcast();
    test_queued_in_rebalance(false);
    test_queued_in_rebalance(true);
    test_real();
    kafka_test_end();
    return 0;
}
