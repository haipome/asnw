/* clients/as_kafka, a consumer paused and resumed, against the mock cluster
 * of librdkafka: for long, for a moment, and from on_error */
# include "kafka_test.h"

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

static nw_timer resume_timer;
static int pauses;

static void on_resume(nw_timer *timer, void *privdata)
{
    as_kafka_consumer *c = privdata;
    got *g = c->privdata;
    int before = g->count;
    as_kafka_consumer_resume(c);
    /* not from inside the call */
    CHECK_EQ(g->count, before);
}

static void on_message_in_tens(as_kafka_consumer *c, as_kafka_record *r)
{
    got *g = c->privdata;
    CHECK(!c->paused);
    on_message(c, r);
    if (g->count % 10 == 0) {
        as_kafka_consumer_pause(c);
        pauses++;
        nw_timer_set(&resume_timer, 0.005, false, on_resume, c);
        nw_timer_start(&resume_timer);
    }
}

static void test_short_pauses(void)
{
    /* no more than 10 at a time, and 5 ms until they are done: 20 pauses,
     * and all is there soon. regression (fixed): librdkafka, told of each
     * pause, took a second to go on after it */
    done_count = errors = 0;
    last_error[0] = 0;
    pauses = 0;
    as_kafka_producer *p = producer(5, 1, NULL);
    CHECK_EQ(rd_kafka_mock_topic_create(rd_kafka_handle_mock_cluster(p->rk), "t_short", 3, 1), 0);
    produce_values(p, "t_short", 0, 200);
    got g;
    as_kafka_consumer *c = consumer(bootstraps(p), "g6", "t_short", true, 0, mock_group, &g);
    c->cfg.on_message = on_message_in_tens;
    wait_for(&g.count, 1, 20);
    double start = now();
    wait_for(&g.count, 200, 8);
    double took = now() - start;
    fprintf(stderr, "%d messages with %d pauses of 5 ms in %.2fs\n", g.count, pauses, took);
    CHECK_EQ(g.count, 200);
    CHECK(took < 3);
    run_for(0.5);
    CHECK_EQ(errors, 0);
    CHECK_EQ(g.count, 200);
    for (int i = 0; i < 200; ++i)
        CHECK_EQ(g.seen[i], 1);
    CHECK_EQ(g.out_of_order, 0);
    CHECK(!c->paused);
    as_kafka_consumer_release(c);

    /* released while just paused: only what was handed over is committed */
    produce_values(p, "t_short", 200, 10);
    c = consumer(bootstraps(p), "g6", "t_short", true, 0, mock_group, &g);
    g.pause_at = 4;
    wait_for(&g.count, 4, 20);
    as_kafka_consumer_release(c);
    CHECK_EQ(g.count, 4);
    c = consumer(bootstraps(p), "g6", "t_short", true, 0, mock_group, &g);
    wait_for(&g.count, 6, 20);
    run_for(0.5);
    CHECK_EQ(g.count, 6);
    as_kafka_consumer_release(c);
    as_kafka_producer_release(p);
}

static as_kafka_consumer *pause_on_error;

static void on_error_pause(const char *message)
{
    on_error(message);
    if (pause_on_error && !pause_on_error->paused) {
        CHECK(pause_on_error->polling);
        as_kafka_consumer_pause(pause_on_error);
    }
}

static void test_pause_from_on_error(void)
{
    /* the broker went away and came back: an error waits, and messages
     * behind it. paused from on_error, none of them comes */
    done_count = errors = 0;
    as_kafka_producer *p = producer(10, 1, NULL);
    rd_kafka_mock_cluster_t *mock = rd_kafka_handle_mock_cluster(p->rk);
    CHECK_EQ(rd_kafka_mock_topic_create(mock, "t_error", 1, 1), 0);
    produce_values(p, "t_error", 0, 3);
    got g;
    const char *config[] = { "max.poll.interval.ms", "10000", "session.timeout.ms", "10000",
        "heartbeat.interval.ms", "500", "reconnect.backoff.max.ms", "200", NULL };
    as_kafka_consumer *c = consumer(bootstraps(p), "g7", "t_error", true, 0, config, &g);
    c->cfg.on_error = on_error_pause;
    wait_for(&g.count, 3, 20);
    CHECK_EQ(g.count, 3);
    pause_on_error = c;
    /* the loop does not run: all that comes has to wait */
    CHECK_EQ(rd_kafka_mock_broker_set_down(mock, 1), 0);
    usleep(500 * 1000);
    CHECK_EQ(rd_kafka_mock_broker_set_up(mock, 1), 0);
    seen s[5];
    memset(s, 0, sizeof(s));
    for (int i = 0; i < 5; ++i) {
        char value[16];
        snprintf(value, sizeof(value), "v%d", 3 + i);
        CHECK_EQ(produce(p, "t_error", NULL, value, NULL, &s[i]), 0);
    }
    usleep(3000 * 1000);
    run_for(1.5);
    CHECK(c->paused);
    CHECK_EQ(g.count, 3);
    pause_on_error = NULL;
    as_kafka_consumer_resume(c);
    wait_for(&g.count, 8, 10);
    CHECK_EQ(g.count, 8);
    for (int i = 0; i < 8; ++i)
        CHECK_EQ(g.seen[i], 1);
    as_kafka_consumer_release(c);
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
    test_pause();
    test_short_pauses();
    test_pause_from_on_error();
    kafka_test_end();
    return 0;
}
