/*
 * Example: from Kafka to PostgreSQL, with clients/as_kafka and
 * clients/as_pgsql: each message of a topic written as a row, on the loop,
 * no threads of our own, and acked only once it is in the database.
 *
 *   kafka_pgsql localhost:9092 events kafka_pgsql 'host=127.0.0.1 user=asnw password=asnw dbname=asnw' [connections, default 4]
 *   kafka-console-producer.sh --bootstrap-server localhost:9092 --topic events \
 *       --property parse.key=true --property key.separator=:
 *   >order-1:paid
 *   psql ... -c 'SELECT * FROM events'
 *
 * at start, before the loop runs, it creates the table events if there is
 * none, the one place where it waits for the database.
 *
 * what it shows:
 *
 *   acked by hand (auto_ack off): a message is acked once its row is
 *   written, so that none is lost if the process dies meanwhile; it then
 *   comes again (at least once).
 *
 *   in the order of each partition: the queries run on several connections
 *   at a time and end in any order, but an ack says "this one and all
 *   before it", so a message is acked only when all before it in its
 *   partition are written: a queue per partition, acked from its head.
 *
 *   written once all the same: the row has a key of its own (the key of
 *   the message, or topic/partition/offset for one with none), and a
 *   message that comes again is not written twice (ON CONFLICT DO
 *   NOTHING).
 *
 *   flow control: a write that fails (the database down, a timeout) is
 *   tried again a second later, never skipped. the messages wait meanwhile;
 *   with too many waiting the consumer is paused, and resumed once half of
 *   them are written.
 */

# define _GNU_SOURCE     /* asprintf */
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <inttypes.h>
# include <signal.h>

# include "nw_timer.h"
# include "as_kafka.h"
# include "as_pgsql.h"

/* messages taken and not written yet, at most: then the consumer pauses */
# define MAX_WAITING    1000
/* seconds before a write that failed is tried again */
# define RETRY          1.0

static const char *topic;
static as_kafka_consumer *consumer;
static as_pgsql_pool *pool;
static bool stopping;

/* a message on its way to the database */
typedef struct message {
    struct message *next;
    int32_t partition;
    int64_t offset;
    char *id;
    char *body;
    bool written;
    nw_timer retry;
} message;

/* the messages of a partition not acked yet, in their order */
typedef struct lane {
    message *first;
    message *last;
} lane;

static lane *lanes;
static int32_t lane_count;
static uint32_t waiting;

static void message_free(message *m)
{
    nw_timer_stop(&m->retry);
    free(m->id);
    free(m->body);
    free(m);
}

/* the lane of a partition, made when it first comes. NULL if memory runs
 * out */
static lane *lane_of(int32_t partition)
{
    if (partition >= lane_count) {
        lane *more = realloc(lanes, (partition + 1) * sizeof(lane));
        if (more == NULL)
            return NULL;
        memset(more + lane_count, 0, (partition + 1 - lane_count) * sizeof(lane));
        lanes = more;
        lane_count = partition + 1;
    }
    return &lanes[partition];
}

/*
 * a message: written, tried again until it is, then acked in its order
 */

/* the written ones at the head of the lane: acked, the last of them for
 * all (an ack is for it and all before it). -1 from as_kafka_ack: the
 * partition went to another member, which reads them again from the last
 * commit, and finds their rows there */
static void ack_head(lane *l)
{
    message *last = NULL;
    while (l->first && l->first->written) {
        message *m = l->first;
        l->first = m->next;
        if (l->first == NULL)
            l->last = NULL;
        if (last)
            message_free(last);
        last = m;
        waiting--;
    }
    if (last == NULL)
        return;
    as_kafka_ack(consumer, topic, last->partition, last->offset);
    message_free(last);
    /* room again: read on */
    if (consumer->paused && waiting <= MAX_WAITING / 2) {
        printf("resumed, %u waiting\n", waiting);
        as_kafka_consumer_resume(consumer);
    }
}

static void on_written(as_pgsql_reply *r, void *privdata)
{
    message *m = privdata;
    /* the pool is being released: the messages are freed after it */
    if (stopping)
        return;
    if (r->status != AS_PGSQL_OK) {
        /* told for the first of its partition only: the others wait for
         * the same database */
        if (lane_of(m->partition)->first == m)
            fprintf(stderr, "write [%" PRId32 "] %" PRId64 ": %s, again in %.0fs\n", m->partition, m->offset,
                    r->message, RETRY);
        nw_timer_start(&m->retry);
        return;
    }
    m->written = true;
    ack_head(lane_of(m->partition));
}

static void write_message(message *m)
{
    const char *params[] = { m->id, m->body };
    if (as_pgsql_query(pool, "INSERT INTO events (id, body) VALUES ($1, $2) ON CONFLICT (id) DO NOTHING",
                2, params, on_written, m) < 0) {
        /* too many wait, or no connection is up: later */
        nw_timer_start(&m->retry);
    }
}

static void on_retry(nw_timer *timer, void *privdata)
{
    /* it fired: a start alone would have it fire again at once */
    nw_timer_set(timer, RETRY, false, on_retry, privdata);
    write_message(privdata);
}

/* the key of the row: the key of the message, or where it is for one with
 * none */
static char *id_of(as_kafka_record *r)
{
    char *id;
    if (r->key && r->key_size > 0) {
        id = malloc(r->key_size + 1);
        if (id) {
            memcpy(id, r->key, r->key_size);
            id[r->key_size] = 0;
        }
    } else if (asprintf(&id, "%s/%" PRId32 "/%" PRId64, r->topic, r->partition, r->offset) < 0) {
        id = NULL;
    }
    return id;
}

/* the record is only valid during the call: what the write needs is copied */
static void on_message(as_kafka_consumer *c, as_kafka_record *r)
{
    lane *l = lane_of(r->partition);
    message *m = calloc(1, sizeof(message));
    if (m)
        m->id = id_of(r);
    if (m)
        m->body = strndup(r->value ? r->value : "", r->value ? r->value_size : 0);
    if (l == NULL || m == NULL || m->id == NULL || m->body == NULL) {
        /* it can't be skipped: an ack of one after it would be for it too.
         * no more, and the end: what was not acked comes again after a
         * restart */
        fprintf(stderr, "no memory for [%" PRId32 "] %" PRId64 ", stopping\n", r->partition, r->offset);
        if (m) {
            free(m->id);
            free(m->body);
            free(m);
        }
        as_kafka_consumer_pause(c);
        nw_loop_break();
        return;
    }
    m->partition = r->partition;
    m->offset = r->offset;
    nw_timer_set(&m->retry, RETRY, false, on_retry, m);
    if (l->last)
        l->last->next = m;
    else
        l->first = m;
    l->last = m;
    waiting++;
    /* too many on their way: no more until half of them are written */
    if (waiting >= MAX_WAITING && !c->paused) {
        printf("paused, %u waiting\n", waiting);
        as_kafka_consumer_pause(c);
    }
    write_message(m);
}

static void on_kafka_error(const char *message)
{
    fprintf(stderr, "kafka: %s\n", message);
}

static void on_pg_error(const char *message)
{
    fprintf(stderr, "pg: %s\n", message);
}

static void on_signal(int signum, void *privdata)
{
    nw_loop_break();
}

/* before the loop runs: here waiting for the database blocks nothing */
static bool create_table(const char *conninfo)
{
    PGconn *conn = PQconnectdb(conninfo);
    if (PQstatus(conn) != CONNECTION_OK) {
        printf("connect: %s", PQerrorMessage(conn));
        PQfinish(conn);
        return false;
    }
    PGresult *res = PQexec(conn,
            "SET client_min_messages = warning;"
            "CREATE TABLE IF NOT EXISTS events ("
            "    id text PRIMARY KEY,"
            "    body text NOT NULL,"
            "    at timestamptz NOT NULL DEFAULT now())");
    bool ok = PQresultStatus(res) == PGRES_COMMAND_OK;
    if (!ok)
        printf("create table: %s", PQresultErrorMessage(res));
    PQclear(res);
    PQfinish(conn);
    return ok;
}

int main(int argc, char *argv[])
{
    if (argc < 5 || argc > 6) {
        printf("usage: %s brokers topic group conninfo [connections]\n", argv[0]);
        exit(0);
    }
    if (!create_table(argv[4]))
        exit(1);

    as_pgsql_cfg pg_cfg;
    memset(&pg_cfg, 0, sizeof(pg_cfg));
    pg_cfg.conninfo = argv[4];
    pg_cfg.size = argc == 6 ? atoi(argv[5]) : 4;
    pg_cfg.on_error = on_pg_error;
    pool = as_pgsql_create(&pg_cfg);
    if (pool == NULL) {
        printf("as_pgsql_create fail\n");
        exit(1);
    }

    /* a new group reads all there is; then it goes on from what it acked */
    topic = argv[2];
    const char *config[] = { "auto.offset.reset", "earliest", NULL };
    as_kafka_consumer_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.brokers = argv[1];
    cfg.group = argv[3];
    cfg.config = config;
    cfg.auto_ack = false;
    cfg.on_message = on_message;
    cfg.on_error = on_kafka_error;
    consumer = as_kafka_consumer_create(&cfg, NULL);
    const char *topics[] = { topic };
    if (consumer == NULL || as_kafka_subscribe(consumer, topics, 1) < 0) {
        printf("as_kafka_consumer_create or as_kafka_subscribe fail\n");
        exit(1);
    }

    nw_loop_signal(SIGINT, on_signal, NULL);
    nw_loop_signal(SIGTERM, on_signal, NULL);
    printf("kafka_pgsql start: %s from %s, group %s\n", argv[2], argv[1], argv[3]);
    nw_loop_run();
    printf("kafka_pgsql stop, %u not written yet: they come again\n", waiting);

    /* the consumer first: what was acked is committed, and no more comes.
     * then the pool, whose callbacks see stopping */
    as_kafka_consumer_release(consumer);
    stopping = true;
    as_pgsql_release(pool);
    for (int32_t i = 0; i < lane_count; ++i) {
        for (message *m = lanes[i].first, *next; m; m = next) {
            next = m->next;
            message_free(m);
        }
    }
    free(lanes);
    nw_loop_release();
    return 0;
}
