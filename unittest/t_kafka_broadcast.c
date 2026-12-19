/* clients/ut_kafka, the broadcast consumer, against the mock cluster of
 * librdkafka; and against a real broker too, given ASNW_KAFKA_BROKERS */
# include "kafka_test.h"

/* the partitions c has now */
static int assigned(ut_kafka_consumer *c)
{
    rd_kafka_topic_partition_list_t *list = NULL;
    int count = -1;
    if (rd_kafka_assignment(c->rk, &list) == 0) {
        count = list->cnt;
        rd_kafka_topic_partition_list_destroy(list);
    }
    return count;
}

static void check_broadcast(const char *brokers, ut_kafka_producer *p, const char *topic, const char *other,
        int partitions, const char *const *tuning)
{
    /* every consumer gets every message from its start on, none of before;
     * one started again gets the new ones only */
    produce_values(p, topic, 0, 5);
    got a, b;
    ut_kafka_consumer *ca = broadcaster(brokers, topic, tuning, &a);
    ut_kafka_consumer *cb = broadcaster(brokers, topic, tuning, &b);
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
    CHECK_EQ(ut_kafka_ack(ca, topic, 0, 0), 0);

    ut_kafka_consumer_release(ca);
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
    CHECK_EQ(ut_kafka_subscribe(cb, both, 2), 0);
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
    ut_kafka_consumer_release(ca);
    ut_kafka_consumer_release(cb);
}

static void test_broadcast(void)
{
    done_count = errors = 0;
    ut_kafka_producer *p = producer(5, 1, NULL);
    CHECK_EQ(rd_kafka_mock_topic_create(rd_kafka_handle_mock_cluster(p->rk), "t_bcast", 3, 1), 0);
    CHECK_EQ(rd_kafka_mock_topic_create(rd_kafka_handle_mock_cluster(p->rk), "t_bcast2", 1, 1), 0);
    double start = now();
    check_broadcast(bootstraps(p), p, "t_bcast", "t_bcast2", 3, mock_group);
    fprintf(stderr, "broadcast on the mock: %.2fs\n", now() - start);
    ut_kafka_producer_release(p);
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
    ut_kafka_producer_cfg pcfg;
    memset(&pcfg, 0, sizeof(pcfg));
    pcfg.brokers = brokers;
    pcfg.on_done = on_done;
    ut_kafka_producer *p = ut_kafka_producer_create(&pcfg);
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
    ut_kafka_producer_release(p);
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
    test_real();
    kafka_test_end();
    return 0;
}
