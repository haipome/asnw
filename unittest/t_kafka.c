/* clients/ut_kafka, the producer, against the mock cluster of librdkafka, a
 * broker inside the process (test.mock.num.brokers): nothing outside is
 * needed */
# include "kafka_test.h"

static void test_produce(void)
{
    done_count = errors = 0;
    ut_kafka_producer *p = producer(5, 1, NULL);
    fprintf(stderr, "threads with one producer: %d\n", ut_thread_count());

    /* many, with and without a key, with headers: all written, each at a
     * place of its own, told on the loop thread and never inside the call */
    enum { N = 200 };
    static seen s[N];
    memset(s, 0, sizeof(s));
    const char *headers[] = { "trace", "abc", "kind", "test", NULL };
    for (int i = 0; i < N; ++i) {
        char key[16], value[32];
        snprintf(key, sizeof(key), "k%d", i % 7);
        snprintf(value, sizeof(value), "v%d", i);
        CHECK_EQ(produce(p, "t_kafka", i % 2 ? key : NULL, value, i % 3 ? NULL : headers, &s[i]), 0);
    }
    ut_kafka_producer_stats st;
    ut_kafka_producer_get_stats(p, &st);
    CHECK_EQ(st.pending, N);
    wait_for(&done_count, N, 10);
    CHECK_EQ(done_count, N);
    for (int i = 0; i < N; ++i) {
        CHECK_EQ(s[i].count, 1);
        CHECK_EQ(s[i].ok, 1);
        CHECK_EQ(s[i].in_call, 0);
        CHECK_EQ(s[i].other_thread, 0);
        char value[32];
        snprintf(value, sizeof(value), "v%d", i);
        CHECK(strcmp(s[i].value, value) == 0);
        for (int j = 0; j < i; ++j)
            CHECK(s[i].partition != s[j].partition || s[i].offset != s[j].offset);
    }
    /* the same key, the same partition */
    for (int i = 1; i < N; i += 2) {
        for (int j = i + 14; j < N; j += 14)
            CHECK_EQ(s[j].partition, s[i].partition);
    }
    ut_kafka_producer_get_stats(p, &st);
    CHECK_EQ(st.pending, 0);
    CHECK_EQ(st.queued, 0);
    CHECK_EQ(errors, 0);

    /* what can't be taken is refused at once, without a callback */
    seen r;
    memset(&r, 0, sizeof(r));
    static char big[2 * 1024 * 1024];
    memset(big, 'x', sizeof(big) - 1);
    CHECK_EQ(produce(p, "t_kafka", NULL, big, NULL, &r), -1);
    CHECK_EQ(produce(p, NULL, NULL, "v", NULL, &r), -1);
    CHECK_EQ(produce(p, "", NULL, "v", NULL, &r), -1);
    const char *odd[] = { "name", NULL };
    CHECK_EQ(produce(p, "t_kafka", NULL, "v", odd, &r), -1);
    ut_kafka_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.topic = "t_kafka";
    /* a partition the topic does not have: known from its metadata */
    msg.partition = 1000;
    CHECK_EQ(ut_kafka_produce(p, &msg, on_reply, &r), -1);
    run_for(0.1);
    CHECK_EQ(r.count, 0);
    /* without a callback: fine, on_done tells it */
    int before = done_count;
    msg.partition = -1;
    msg.value = "no callback";
    msg.value_size = 11;
    CHECK_EQ(ut_kafka_produce(p, &msg, NULL, NULL), 0);
    wait_for(&done_count, before + 1, 5);
    CHECK_EQ(done_count, before + 1);
    ut_kafka_producer_release(p);
}

static void test_broker_down(void)
{
    /* no broker within timeout: not written, said so, and the producer goes
     * on once the broker is back */
    done_count = errors = 0;
    /* reconnect soon once the broker is back: the default backoff of
     * librdkafka grows up to 10 seconds */
    const char *backoff[] = { "reconnect.backoff.ms", "50", "reconnect.backoff.max.ms", "200", NULL };
    ut_kafka_producer *p = producer(1, 1, backoff);
    seen first;
    memset(&first, 0, sizeof(first));
    CHECK_EQ(produce(p, "t_kafka", NULL, "first", NULL, &first), 0);
    wait_for(&first.count, 1, 5);
    CHECK_EQ(first.ok, 1);

    rd_kafka_mock_cluster_t *mock = rd_kafka_handle_mock_cluster(p->rk);
    CHECK(mock != NULL);
    CHECK_EQ(rd_kafka_mock_broker_set_down(mock, -1), 0);
    seen lost;
    memset(&lost, 0, sizeof(lost));
    double start = now();
    CHECK_EQ(produce(p, "t_kafka", NULL, "lost", NULL, &lost), 0);
    wait_for(&lost.count, 1, 5);
    CHECK_EQ(lost.count, 1);
    CHECK(lost.status == UT_KAFKA_ERROR || lost.status == UT_KAFKA_UNKNOWN);
    fprintf(stderr, "broker down: status %d after %.2fs, %d errors told: %s\n",
            lost.status, now() - start, errors, last_error);
    CHECK_EQ(lost.error, RD_KAFKA_RESP_ERR__MSG_TIMED_OUT);
    /* librdkafka looks for messages that timed out once a second */
    CHECK(now() - start < 4);

    CHECK_EQ(rd_kafka_mock_broker_set_up(mock, -1), 0);
    seen back;
    memset(&back, 0, sizeof(back));
    CHECK_EQ(produce(p, "t_kafka", NULL, "back", NULL, &back), 0);
    wait_for(&back.count, 1, 10);
    if (back.ok != 1)
        fprintf(stderr, "back: count %d status %d error %d (%s): %s\n", back.count, back.status, back.error,
                rd_kafka_err2name(back.error), last_error);
    CHECK_EQ(back.ok, 1);
    ut_kafka_producer_release(p);
}

static void test_release(void)
{
    /* what is not written when it is released is waited for up to
     * flush_timeout, then given up on: each told, from inside the release */
    done_count = errors = 0;
    ut_kafka_producer *p = producer(30, 0.3, NULL);
    seen first;
    memset(&first, 0, sizeof(first));
    CHECK_EQ(produce(p, "t_kafka", NULL, "first", NULL, &first), 0);
    wait_for(&first.count, 1, 5);
    CHECK_EQ(first.ok, 1);
    CHECK_EQ(rd_kafka_mock_broker_set_down(rd_kafka_handle_mock_cluster(p->rk), -1), 0);
    enum { N = 5 };
    seen s[N];
    memset(s, 0, sizeof(s));
    for (int i = 0; i < N; ++i)
        CHECK_EQ(produce(p, "t_kafka", NULL, "pending", NULL, &s[i]), 0);
    double start = now();
    ut_kafka_producer_release(p);
    fprintf(stderr, "release with %d pending: %.2fs\n", N, now() - start);
    CHECK(now() - start < 3);
    for (int i = 0; i < N; ++i) {
        CHECK_EQ(s[i].count, 1);
        CHECK(s[i].status == UT_KAFKA_SHUTDOWN || s[i].status == UT_KAFKA_UNKNOWN);
    }
}

static void test_bad_config(void)
{
    ut_kafka_producer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.on_error = on_error;
    CHECK(ut_kafka_producer_create(&cfg) == NULL);
    cfg.brokers = "";
    CHECK(ut_kafka_producer_create(&cfg) == NULL);
    errors = 0;
    cfg.brokers = "localhost:9092";
    const char *bad[] = { "no.such.property", "1", NULL };
    cfg.config = bad;
    CHECK(ut_kafka_producer_create(&cfg) == NULL);
    CHECK_EQ(errors, 1);
    CHECK(strstr(last_error, "no.such.property") != NULL);
    const char *odd[] = { "linger.ms", NULL };
    cfg.config = odd;
    CHECK(ut_kafka_producer_create(&cfg) == NULL);
}

static void test_fatal(void)
{
    /* a fatal error: a new handle takes the place of the old on its own.
     * what was never sent (in the queue, the broker down) goes out on it,
     * in its order, after it what was produced meanwhile; and the
     * producer goes on. a mock cluster of its own, which outlives the
     * handles */
    done_count = errors = 0;
    last_error[0] = 0;
    char errstr[256];
    rd_kafka_t *owner = rd_kafka_new(RD_KAFKA_PRODUCER, NULL, errstr, sizeof(errstr));
    CHECK(owner != NULL);
    rd_kafka_mock_cluster_t *mock = rd_kafka_mock_cluster_new(owner, 1);
    CHECK(mock != NULL);
    CHECK_EQ(rd_kafka_mock_topic_create(mock, "t_fatal", 1, 1), 0);
    const char *config[] = { "reconnect.backoff.ms", "50", "reconnect.backoff.max.ms", "200", NULL };
    ut_kafka_producer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.brokers = rd_kafka_mock_cluster_bootstraps(mock);
    cfg.config = config;
    cfg.timeout = 10;
    cfg.flush_timeout = 1;
    cfg.on_error = on_error;
    cfg.on_done = on_done;
    ut_kafka_producer *p = ut_kafka_producer_create(&cfg);
    CHECK(p != NULL);

    enum { N = 10 };
    static seen s[N];
    memset(s, 0, sizeof(s));
    char value[16];
    for (int i = 0; i < 3; ++i) {
        snprintf(value, sizeof(value), "v%d", i);
        CHECK_EQ(produce(p, "t_fatal", NULL, value, NULL, &s[i]), 0);
    }
    wait_for(&done_count, 3, 10);
    CHECK_EQ(done_count, 3);

    CHECK_EQ(rd_kafka_mock_broker_set_down(mock, -1), 0);
    for (int i = 3; i < 8; ++i) {
        snprintf(value, sizeof(value), "v%d", i);
        CHECK_EQ(produce(p, "t_fatal", NULL, value, NULL, &s[i]), 0);
    }
    run_for(0.5);
    rd_kafka_t *old = p->rk;
    CHECK_EQ(rd_kafka_test_fatal_error(old, RD_KAFKA_RESP_ERR_OUT_OF_ORDER_SEQUENCE_NUMBER, "a test"), 0);
    /* taken meanwhile as before, the fatal error told or not yet */
    for (int i = 8; i < N; ++i) {
        snprintf(value, sizeof(value), "v%d", i);
        CHECK_EQ(produce(p, "t_fatal", NULL, value, NULL, &s[i]), 0);
    }
    CHECK_EQ(rd_kafka_mock_broker_set_up(mock, -1), 0);
    wait_for(&done_count, N, 15);
    CHECK_EQ(done_count, N);
    CHECK(p->rk != old);
    CHECK(!p->fatal);
    fprintf(stderr, "fatal: told \"%s\", all %d written on the new handle\n", last_error, N);
    CHECK(strstr(last_error, "fatal") != NULL || errors > 0);
    for (int i = 0; i < N; ++i) {
        if (s[i].ok != 1)
            fprintf(stderr, "fatal: v%d: status %d, %s\n", i, s[i].status, rd_kafka_err2name(s[i].error));
        CHECK_EQ(s[i].count, 1);
        CHECK_EQ(s[i].ok, 1);
        CHECK_EQ(s[i].in_call, 0);
        /* one partition: in the order they were produced */
        if (i > 0)
            CHECK(s[i].offset > s[i - 1].offset);
    }
    ut_kafka_producer_stats st;
    ut_kafka_producer_get_stats(p, &st);
    CHECK_EQ(st.pending, 0);

    /* and it goes on */
    seen after;
    memset(&after, 0, sizeof(after));
    CHECK_EQ(produce(p, "t_fatal", NULL, "after", NULL, &after), 0);
    wait_for(&after.count, 1, 10);
    CHECK_EQ(after.ok, 1);
    ut_kafka_producer_release(p);
    rd_kafka_mock_cluster_destroy(mock);
    rd_kafka_destroy(owner);
}

int main(void)
{
# ifdef __SANITIZE_THREAD__
    /* librdkafka starts its threads with thrd_create (C11), which the
     * ThreadSanitizer of gcc 13 does not intercept: they are unknown to it,
     * and it crashes in the first malloc of one. the callbacks of ut_kafka
     * are checked to be on the loop thread in the other builds */
    printf("skipped: librdkafka's threads (thrd_create) are unknown to tsan\n");
    return 0;
# endif
    kafka_test_start();
    test_produce();
    test_broker_down();
    test_release();
    test_fatal();
    test_bad_config();
    kafka_test_end();
    return 0;
}
