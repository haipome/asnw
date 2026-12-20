/* clients/as_kafka, the consumer of a group, against the mock cluster of
 * librdkafka; and against a real broker too, given ASNW_KAFKA_BROKERS */
# include "kafka_test.h"

static void test_consume(void)
{
    /* a group reads all there is, in the order of each partition, on the
     * loop thread, a batch at a time; and after a restart goes on from what
     * it acked */
    done_count = errors = 0;
    as_kafka_producer *p = producer(5, 1, NULL);
    CHECK_EQ(rd_kafka_mock_topic_create(rd_kafka_handle_mock_cluster(p->rk), "t_consume", 3, 1), 0);
    produce_values(p, "t_consume", 0, 30);

    got g;
    double start = now();
    as_kafka_consumer *c = consumer(bootstraps(p), "g1", "t_consume", true, 7, mock_group, &g);
    wait_for(&g.count, 30, 20);
    fprintf(stderr, "30 messages consumed in %.2fs (joining the group included)\n", now() - start);
    CHECK_EQ(g.count, 30);
    CHECK_EQ(g.other_thread, 0);
    CHECK_EQ(g.out_of_order, 0);
    for (int i = 0; i < 30; ++i)
        CHECK_EQ(g.seen[i], 1);
    as_kafka_consumer_release(c);

    /* the same group again: only what came since */
    produce_values(p, "t_consume", 30, 10);
    c = consumer(bootstraps(p), "g1", "t_consume", true, 0, mock_group, &g);
    wait_for(&g.count, 10, 20);
    run_for(1);
    CHECK_EQ(g.count, 10);
    for (int i = 30; i < 40; ++i)
        CHECK_EQ(g.seen[i], 1);
    as_kafka_consumer_release(c);
    as_kafka_producer_release(p);
}

static void test_manual_ack(void)
{
    /* acked by hand, the first 4 of 10: the next member of the group reads
     * from the 5th on, the 6 not acked come again */
    done_count = errors = 0;
    as_kafka_producer *p = producer(5, 1, NULL);
    CHECK_EQ(rd_kafka_mock_topic_create(rd_kafka_handle_mock_cluster(p->rk), "t_manual", 1, 1), 0);
    produce_values(p, "t_manual", 0, 10);

    got g;
    as_kafka_consumer *c = consumer(bootstraps(p), "g2", "t_manual", false, 0, mock_group, &g);
    g.ack_up_to = 3;
    wait_for(&g.count, 10, 20);
    CHECK_EQ(g.count, 10);
    CHECK_EQ(g.acked, 4);
    /* one of a partition it does not have: refused */
    CHECK_EQ(as_kafka_ack(c, "t_manual", 5, 0), -1);
    as_kafka_consumer_release(c);

    c = consumer(bootstraps(p), "g2", "t_manual", false, 0, mock_group, &g);
    wait_for(&g.count, 6, 20);
    run_for(1);
    CHECK_EQ(g.count, 6);
    CHECK_EQ(g.first_offset, 4);
    as_kafka_consumer_release(c);
    as_kafka_producer_release(p);
}

static void test_idle(void)
{
    /* no message for longer than max.poll.interval.ms: still in the group,
     * as it polls once a second, and the next message comes. nothing goes
     * wrong meanwhile */
    done_count = errors = 0;
    last_error[0] = 0;
    as_kafka_producer *p = producer(5, 1, NULL);
    CHECK_EQ(rd_kafka_mock_topic_create(rd_kafka_handle_mock_cluster(p->rk), "t_idle", 1, 1), 0);
    got g;
    as_kafka_consumer *c = consumer(bootstraps(p), "g3", "t_idle", true, 0, mock_group, &g);
    produce_values(p, "t_idle", 0, 1);
    wait_for(&g.count, 1, 20);
    CHECK_EQ(g.count, 1);
    /* longer than max.poll.interval.ms (3 s on the mock) */
    errors = 0;
    run_for(5);
    produce_values(p, "t_idle", 1, 1);
    wait_for(&g.count, 2, 5);
    if (errors)
        fprintf(stderr, "idle: %s\n", last_error);
    CHECK_EQ(g.count, 2);
    CHECK_EQ(errors, 0);
    as_kafka_consumer_release(c);
    as_kafka_producer_release(p);
}

static void test_pause(void)
{
    /* paused from on_message after the 3rd of 10, in 3 partitions: nothing
     * more comes, also what was fetched already, and nothing new, for longer
     * than max.poll.interval.ms, and the consumer stays in the group. after
     * the resume, all the rest, each once */
    done_count = errors = 0;
    last_error[0] = 0;
    as_kafka_producer *p = producer(5, 1, NULL);
    CHECK_EQ(rd_kafka_mock_topic_create(rd_kafka_handle_mock_cluster(p->rk), "t_pause", 3, 1), 0);
    produce_values(p, "t_pause", 0, 10);
    got g;
    as_kafka_consumer *c = consumer(bootstraps(p), "g5", "t_pause", true, 0, mock_group, &g);
    g.pause_at = 3;
    wait_for(&g.count, 3, 20);
    CHECK(c->paused);
    produce_values(p, "t_pause", 10, 5);
    errors = 0;
    /* longer than max.poll.interval.ms (3 s on the mock) */
    run_for(4);
    CHECK_EQ(g.count, 3);
    as_kafka_consumer_resume(c);
    CHECK(!c->paused);
    wait_for(&g.count, 15, 10);
    run_for(0.5);
    if (errors)
        fprintf(stderr, "pause: %s\n", last_error);
    CHECK_EQ(errors, 0);
    CHECK_EQ(g.count, 15);
    for (int i = 0; i < 15; ++i)
        CHECK_EQ(g.seen[i], 1);
    CHECK_EQ(g.out_of_order, 0);
    as_kafka_consumer_release(c);
    as_kafka_producer_release(p);
}

static int headers_checked;

static void on_headers(as_kafka_consumer *c, as_kafka_record *r)
{
    const void *value;
    size_t size;
    const char *name;
    if (r->value_size == 2 && memcmp(r->value, "v0", 2) == 0) {
        /* none */
        CHECK_EQ(as_kafka_header(r, "trace", &value, &size), -1);
        CHECK(value == NULL && size == 0);
        CHECK_EQ(as_kafka_header_at(r, 0, &name, &value, &size), -1);
        CHECK(name == NULL);
    } else {
        CHECK_EQ(as_kafka_header(r, "trace", &value, &size), 0);
        CHECK(size == 3 && memcmp(value, "abc", 3) == 0);
        /* the last of two */
        CHECK_EQ(as_kafka_header(r, "kind", &value, &size), 0);
        CHECK(size == 1 && memcmp(value, "b", 1) == 0);
        CHECK_EQ(as_kafka_header(r, "none", &value, &size), -1);
        /* all, in their order */
        static const char *const all[] = { "trace", "abc", "kind", "a", "kind", "b" };
        for (size_t i = 0; i < 3; ++i) {
            CHECK_EQ(as_kafka_header_at(r, i, &name, &value, &size), 0);
            CHECK(strcmp(name, all[i * 2]) == 0);
            CHECK(size == strlen(all[i * 2 + 1]) && memcmp(value, all[i * 2 + 1], size) == 0);
        }
        CHECK_EQ(as_kafka_header_at(r, 3, &name, &value, &size), -1);
    }
    headers_checked++;
}

static void test_headers(void)
{
    /* the headers given to as_kafka_produce, read back: by name, and all */
    done_count = errors = 0;
    as_kafka_producer *p = producer(5, 1, NULL);
    CHECK_EQ(rd_kafka_mock_topic_create(rd_kafka_handle_mock_cluster(p->rk), "t_headers", 1, 1), 0);
    const char *headers[] = { "trace", "abc", "kind", "a", "kind", "b", NULL };
    seen s[2];
    memset(s, 0, sizeof(s));
    CHECK_EQ(produce(p, "t_headers", NULL, "v0", NULL, &s[0]), 0);
    CHECK_EQ(produce(p, "t_headers", NULL, "v1", headers, &s[1]), 0);
    wait_for(&done_count, 2, 10);
    CHECK(s[0].ok == 1 && s[1].ok == 1);
    const char *config[] = { "auto.offset.reset", "earliest", NULL };
    as_kafka_consumer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.brokers = bootstraps(p);
    cfg.group = "g6";
    cfg.config = config;
    cfg.auto_ack = true;
    cfg.on_message = on_headers;
    cfg.on_error = on_error;
    as_kafka_consumer *c = as_kafka_consumer_create(&cfg, NULL);
    CHECK(c != NULL);
    const char *topics[] = { "t_headers" };
    CHECK_EQ(as_kafka_subscribe(c, topics, 1), 0);
    headers_checked = 0;
    wait_for(&headers_checked, 2, 20);
    CHECK_EQ(headers_checked, 2);
    as_kafka_consumer_release(c);
    as_kafka_producer_release(p);
}

static void test_release_broker_down(void)
{
    /* released while no broker answers: it can't commit or leave the
     * group, and librdkafka gives up after session.timeout.ms (3 s here),
     * not later */
    done_count = errors = 0;
    as_kafka_producer *p = producer(5, 1, NULL);
    rd_kafka_mock_cluster_t *mock = rd_kafka_handle_mock_cluster(p->rk);
    CHECK_EQ(rd_kafka_mock_topic_create(mock, "t_down", 1, 1), 0);
    produce_values(p, "t_down", 0, 3);
    got g;
    as_kafka_consumer *c = consumer(bootstraps(p), "g7", "t_down", true, 0, mock_group, &g);
    wait_for(&g.count, 3, 20);
    CHECK_EQ(g.count, 3);
    CHECK_EQ(rd_kafka_mock_broker_set_down(mock, -1), 0);
    run_for(0.5);
    double start = now();
    as_kafka_consumer_release(c);
    double took = now() - start;
    fprintf(stderr, "release with the broker down: %.2fs (session.timeout.ms 3 s)\n", took);
    CHECK(took < 3 + 2);
    CHECK_EQ(rd_kafka_mock_broker_set_up(mock, -1), 0);
    as_kafka_producer_release(p);
}

static void test_real_restart(void)
{
    /* on a real broker (ASNW_KAFKA_BROKERS): a member that is released
     * leaves the group at once, so the next one goes on in a moment, not
     * after session.timeout.ms (as it did with cooperative-sticky) */
    const char *brokers = getenv("ASNW_KAFKA_BROKERS");
    if (brokers == NULL || brokers[0] == 0) {
        printf("real broker not checked: ASNW_KAFKA_BROKERS is not set\n");
        return;
    }
    char topic[64], group[64];
    snprintf(topic, sizeof(topic), "t_kafka_%d", (int)getpid());
    snprintf(group, sizeof(group), "g_kafka_%d", (int)getpid());
    done_count = errors = 0;
    as_kafka_producer_cfg pcfg;
    memset(&pcfg, 0, sizeof(pcfg));
    pcfg.brokers = brokers;
    pcfg.on_done = on_done;
    as_kafka_producer *p = as_kafka_producer_create(&pcfg);
    CHECK(p != NULL);
    produce_values(p, topic, 0, 20);

    got g;
    as_kafka_consumer *c = consumer(brokers, group, topic, true, 0, NULL, &g);
    wait_for(&g.count, 20, 30);
    CHECK_EQ(g.count, 20);
    as_kafka_consumer_release(c);

    produce_values(p, topic, 20, 5);
    double start = now();
    c = consumer(brokers, group, topic, true, 0, NULL, &g);
    wait_for(&g.count, 5, 30);
    fprintf(stderr, "real broker: the next member went on after %.2fs\n", now() - start);
    CHECK_EQ(g.count, 5);
    CHECK(now() - start < 10);
    as_kafka_consumer_release(c);

    as_kafka_producer_release(p);
}

static void test_consumer_refused(void)
{
    as_kafka_consumer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.group = "g";
    cfg.on_message = on_message;
    CHECK(as_kafka_consumer_create(&cfg, NULL) == NULL);
    cfg.brokers = "localhost:9092";
    cfg.on_message = NULL;
    CHECK(as_kafka_consumer_create(&cfg, NULL) == NULL);
    cfg.on_message = on_message;
    got g;
    as_kafka_consumer *c = as_kafka_consumer_create(&cfg, &g);
    CHECK(c != NULL);
    const char *empty[] = { "" };
    const char *none[] = { NULL };
    const char *two[] = { "t", "t2" };
    CHECK_EQ(as_kafka_subscribe(c, empty, 1), -1);
    CHECK_EQ(as_kafka_subscribe(c, none, 1), -1);
    CHECK_EQ(as_kafka_subscribe(c, NULL, 1), -1);
    CHECK_EQ(as_kafka_subscribe(c, two, 0), -1);
    CHECK_EQ(as_kafka_subscribe(c, two, 2), 0);
    /* again, in place of those before */
    CHECK_EQ(as_kafka_subscribe(c, two, 1), 0);
    as_kafka_consumer_release(c);
}

int main(void)
{
# ifdef __SANITIZE_THREAD__
    /* librdkafka starts its threads with thrd_create (C11), which the
     * ThreadSanitizer of gcc 13 does not intercept: they are unknown to it,
     * and it crashes in the first malloc of one. the callbacks of as_kafka
     * are checked to be on the loop thread in the other builds */
    printf("skipped: librdkafka's threads (thrd_create) are unknown to tsan\n");
    return 0;
# endif
    kafka_test_start();
    test_consume();
    test_manual_ack();
    test_idle();
    test_pause();
    test_headers();
    test_release_broker_down();
    test_consumer_refused();
    test_real_restart();
    kafka_test_end();
    return 0;
}
