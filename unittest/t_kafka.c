/* clients/as_kafka, the producer, against the mock cluster of librdkafka, a
 * broker inside the process (test.mock.num.brokers): nothing outside is
 * needed */
# include "kafka_test.h"

static void test_produce(void)
{
    done_count = errors = 0;
    as_kafka_producer *p = producer(5, 1, NULL);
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
    as_kafka_producer_stats st;
    as_kafka_producer_get_stats(p, &st);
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
    as_kafka_producer_get_stats(p, &st);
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
    as_kafka_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.topic = "t_kafka";
    /* a partition the topic does not have: known from its metadata */
    msg.partition = 1000;
    CHECK_EQ(as_kafka_produce(p, &msg, on_reply, &r), -1);
    run_for(0.1);
    CHECK_EQ(r.count, 0);
    /* without a callback: fine, on_done tells it */
    int before = done_count;
    msg.partition = -1;
    msg.value = "no callback";
    msg.value_size = 11;
    CHECK_EQ(as_kafka_produce(p, &msg, NULL, NULL), 0);
    wait_for(&done_count, before + 1, 5);
    CHECK_EQ(done_count, before + 1);
    as_kafka_producer_release(p);
}

static void test_broker_down(void)
{
    /* no broker within timeout: not written, said so, and the producer goes
     * on once the broker is back */
    done_count = errors = 0;
    /* reconnect soon once the broker is back: the default backoff of
     * librdkafka grows up to 10 seconds */
    const char *backoff[] = { "reconnect.backoff.ms", "50", "reconnect.backoff.max.ms", "200", NULL };
    as_kafka_producer *p = producer(1, 1, backoff);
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
    CHECK(lost.status == AS_KAFKA_ERROR || lost.status == AS_KAFKA_UNKNOWN);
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
    as_kafka_producer_release(p);
}

static void test_release(void)
{
    /* what is not written when it is released is waited for up to
     * flush_timeout, then given up on: each told, from inside the release */
    done_count = errors = 0;
    as_kafka_producer *p = producer(30, 0.3, NULL);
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
    as_kafka_producer_release(p);
    fprintf(stderr, "release with %d pending: %.2fs\n", N, now() - start);
    CHECK(now() - start < 3);
    for (int i = 0; i < N; ++i) {
        CHECK_EQ(s[i].count, 1);
        CHECK(s[i].status == AS_KAFKA_SHUTDOWN || s[i].status == AS_KAFKA_UNKNOWN);
    }
}

static int read_back;

static void on_read_back(as_kafka_consumer *c, as_kafka_record *r)
{
    read_back++;
}

/* released while a message that was written waits to be sent again, as its
 * answer was lost with the connection: nobody knows, and not "not written".
 * regression (fixed): a program that keeps those to send them again later
 * wrote them twice */
static void test_release_after_lost_answer(void)
{
    done_count = errors = 0;
    as_kafka_producer *host = producer(5, 1, NULL);
    rd_kafka_mock_cluster_t *mock = rd_kafka_handle_mock_cluster(host->rk);
    CHECK_EQ(rd_kafka_mock_topic_create(mock, "t_lost", 1, 1), 0);
    as_kafka_producer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.brokers = bootstraps(host);
    cfg.flush_timeout = 0.5;
    as_kafka_producer *p = as_kafka_producer_create(&cfg);
    CHECK(p != NULL);
    seen first, second;
    memset(&first, 0, sizeof(first));
    memset(&second, 0, sizeof(second));
    CHECK_EQ(produce(p, "t_lost", NULL, "v0", NULL, &first), 0);
    wait_for(&first.count, 1, 5);
    CHECK_EQ(first.ok, 1);
    /* the answers take 2 s from now on, and the broker goes away before */
    rd_kafka_mock_broker_set_rtt(mock, 1, 2000);
    run_for(0.2);
    CHECK_EQ(produce(p, "t_lost", NULL, "v1", NULL, &second), 0);
    run_for(0.5);
    rd_kafka_mock_broker_set_down(mock, 1);
    run_for(0.5);
    as_kafka_producer_release(p);
    CHECK_EQ(second.count, 1);
    rd_kafka_mock_broker_set_rtt(mock, 1, 0);
    rd_kafka_mock_broker_set_up(mock, 1);
    const char *config[] = { "auto.offset.reset", "earliest", NULL };
    as_kafka_consumer_cfg ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.brokers = bootstraps(host);
    ccfg.group = "t_lost";
    ccfg.config = config;
    ccfg.on_message = on_read_back;
    as_kafka_consumer *c = as_kafka_consumer_create(&ccfg, NULL);
    const char *topics[] = { "t_lost" };
    CHECK_EQ(as_kafka_subscribe(c, topics, 1), 0);
    wait_for(&read_back, 2, 15);
    CHECK_EQ(read_back, 2);
    CHECK_EQ(second.status, AS_KAFKA_UNKNOWN);
    as_kafka_consumer_release(c);
    as_kafka_producer_release(host);
}

static void test_bad_config(void)
{
    as_kafka_producer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.on_error = on_error;
    CHECK(as_kafka_producer_create(&cfg) == NULL);
    cfg.brokers = "";
    CHECK(as_kafka_producer_create(&cfg) == NULL);
    errors = 0;
    cfg.brokers = "localhost:9092";
    const char *bad[] = { "no.such.property", "1", NULL };
    cfg.config = bad;
    CHECK(as_kafka_producer_create(&cfg) == NULL);
    CHECK_EQ(errors, 1);
    CHECK(strstr(last_error, "no.such.property") != NULL);
    const char *odd[] = { "linger.ms", NULL };
    cfg.config = odd;
    CHECK(as_kafka_producer_create(&cfg) == NULL);
}

static int fatal_count;
static char fatal_message[512];

static void on_fatal(const char *message)
{
    fatal_count++;
    snprintf(fatal_message, sizeof(fatal_message), "%s", message);
}

static void test_fatal(void)
{
    /* a fatal error: told to on_fatal once; what waited (the broker down)
     * is told not written; as_kafka_produce refuses from then on; and the
     * release goes as ever */
    done_count = errors = 0;
    fatal_count = 0;
    const char *config[] = { "test.mock.num.brokers", "1", NULL };
    as_kafka_producer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.brokers = "localhost:9092";      /* replaced by the mock's */
    cfg.config = config;
    cfg.timeout = 10;
    cfg.flush_timeout = 1;
    cfg.on_error = on_error;
    cfg.on_done = on_done;
    cfg.on_fatal = on_fatal;
    as_kafka_producer *p = as_kafka_producer_create(&cfg);
    CHECK(p != NULL);
    seen first;
    memset(&first, 0, sizeof(first));
    CHECK_EQ(produce(p, "t_fatal", NULL, "first", NULL, &first), 0);
    wait_for(&first.count, 1, 10);
    CHECK_EQ(first.ok, 1);

    rd_kafka_mock_cluster_t *mock = rd_kafka_handle_mock_cluster(p->rk);
    CHECK_EQ(rd_kafka_mock_broker_set_down(mock, -1), 0);
    enum { N = 3 };
    static seen s[N];
    memset(s, 0, sizeof(s));
    for (int i = 0; i < N; ++i)
        CHECK_EQ(produce(p, "t_fatal", NULL, "waits", NULL, &s[i]), 0);
    run_for(0.5);
    CHECK_EQ(rd_kafka_test_fatal_error(p->rk, RD_KAFKA_RESP_ERR_OUT_OF_ORDER_SEQUENCE_NUMBER, "a test"), 0);
    wait_for(&fatal_count, 1, 5);
    CHECK_EQ(fatal_count, 1);
    CHECK(strstr(fatal_message, "OUT_OF_ORDER_SEQUENCE_NUMBER") != NULL);
    wait_for(&done_count, 1 + N, 5);
    for (int i = 0; i < N; ++i) {
        CHECK_EQ(s[i].count, 1);
        CHECK_EQ(s[i].status, AS_KAFKA_ERROR);
    }
    fprintf(stderr, "fatal: on_fatal \"%s\", %d waiting told %s\n", fatal_message, N,
            rd_kafka_err2name(s[0].error));
    seen after;
    memset(&after, 0, sizeof(after));
    CHECK_EQ(produce(p, "t_fatal", NULL, "after", NULL, &after), -1);
    run_for(0.5);
    CHECK_EQ(fatal_count, 1);
    CHECK_EQ(rd_kafka_mock_broker_set_up(mock, -1), 0);
    as_kafka_producer_release(p);
}

static void test_backpressure(void)
{
    /* the broker down, so that what is produced stays in the queue: its
     * fill and its limits in the stats, ENOBUFS once it is full, all of it
     * told once the broker is back */
    done_count = errors = 0;
    const char *by_count[] = { "queue.buffering.max.messages", "10", "reconnect.backoff.ms", "50",
        "reconnect.backoff.max.ms", "200", NULL };
    as_kafka_producer *p = producer(10, 1, by_count);
    as_kafka_producer_stats st;
    as_kafka_producer_get_stats(p, &st);
    CHECK_EQ(st.max_pending, 10);
    CHECK_EQ(st.max_bytes, 1048576ULL * 1024);
    CHECK_EQ(st.pending, 0);
    CHECK_EQ(st.pending_bytes, 0);
    /* first produce makes the topic: written, before the broker goes */
    seen first;
    memset(&first, 0, sizeof(first));
    CHECK_EQ(produce(p, "t_back", "k", "first", NULL, &first), 0);
    wait_for(&first.count, 1, 10);
    CHECK_EQ(first.ok, 1);

    rd_kafka_mock_cluster_t *mock = rd_kafka_handle_mock_cluster(p->rk);
    CHECK_EQ(rd_kafka_mock_broker_set_down(mock, -1), 0);
    static seen s[10];
    memset(s, 0, sizeof(s));
    for (int i = 0; i < 10; ++i)
        CHECK_EQ(produce(p, "t_back", "key", "a value", NULL, &s[i]), 0);
    as_kafka_producer_get_stats(p, &st);
    CHECK_EQ(st.pending, 10);
    CHECK_EQ(st.pending_bytes, 10 * (3 + 7));
    seen over;
    memset(&over, 0, sizeof(over));
    errno = 0;
    CHECK_EQ(produce(p, "t_back", "key", "a value", NULL, &over), -1);
    CHECK_EQ(errno, ENOBUFS);
    /* the other refusals are not ENOBUFS */
    errno = 0;
    CHECK_EQ(produce(p, "", NULL, "v", NULL, &over), -1);
    CHECK_EQ(errno, EINVAL);

    CHECK_EQ(rd_kafka_mock_broker_set_up(mock, -1), 0);
    wait_for(&done_count, 1 + 10, 10);
    for (int i = 0; i < 10; ++i)
        CHECK_EQ(s[i].ok, 1);
    as_kafka_producer_get_stats(p, &st);
    CHECK_EQ(st.pending, 0);
    CHECK_EQ(st.pending_bytes, 0);
    as_kafka_producer_release(p);

    /* by bytes: 1 KB, values of 300 */
    const char *by_bytes[] = { "queue.buffering.max.kbytes", "1", NULL };
    p = producer(10, 1, by_bytes);
    as_kafka_producer_get_stats(p, &st);
    CHECK_EQ(st.max_bytes, 1024);
    mock = rd_kafka_handle_mock_cluster(p->rk);
    CHECK_EQ(rd_kafka_mock_broker_set_down(mock, -1), 0);
    static char value[301];
    memset(value, 'v', 300);
    static seen b[10];
    memset(b, 0, sizeof(b));
    int taken = 0;
    while (taken < 10 && produce(p, "t_back_bytes", NULL, value, NULL, &b[taken]) == 0)
        taken++;
    CHECK_EQ(errno, ENOBUFS);
    as_kafka_producer_get_stats(p, &st);
    CHECK(taken >= 1 && taken < 10);
    CHECK_EQ(st.pending, taken);
    CHECK_EQ(st.pending_bytes, taken * 300);
    CHECK(st.pending_bytes + 300 > st.max_bytes);
    fprintf(stderr, "backpressure: 10 by count, then ENOBUFS; %d of 300 bytes in 1 KB, then ENOBUFS\n", taken);
    as_kafka_producer_release(p);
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
    test_produce();
    test_broker_down();
    test_release();
    test_release_after_lost_answer();
    test_fatal();
    test_backpressure();
    test_bad_config();
    kafka_test_end();
    return 0;
}
