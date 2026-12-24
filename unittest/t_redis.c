/* clients/as_redis against a running Redis, given by ASNW_REDIS
 * ("127.0.0.1:6379"); without it, nothing is checked and the test passes,
 * as there is no server to check against */
# include "common.h"
# include "many_addrs.h"
# include <time.h>
# include <sys/random.h>
# include "as_redis.h"

static char host[256];
static int port;

/* what on_done and on_error were told */
static int told[8];
static char last_text[512];
static int errors;
static char last_error[512];

static void done_reset(void)
{
    memset(told, 0, sizeof(told));
    last_text[0] = 0;
    errors = 0;
    last_error[0] = 0;
}

static void on_done(as_redis_status status, double seconds, const char *command, const char *message)
{
    CHECK(command != NULL && command[0] != 0);
    CHECK(message != NULL);
    CHECK(seconds >= 0);
    CHECK((status == AS_REDIS_OK) == (message[0] == 0));
    told[status]++;
    snprintf(last_text, sizeof(last_text), "%s", command);
}

static void on_error(const char *message)
{
    errors++;
    snprintf(last_error, sizeof(last_error), "%s", message);
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* a timer that beats, so that a turn of the loop never waits long */
static nw_timer beat;
static void on_beat(nw_timer *timer, void *privdata) {}

/* turns of the loop until *count reaches want, or max seconds pass */
static void wait_for(int *count, int want, double max)
{
    double end = now() + max;
    while (*count < want && now() < end)
        ev_run(nw_default_loop, EVRUN_ONCE);
}

static void run_for(double seconds)
{
    int never = 0;
    wait_for(&never, 1, seconds);
}

static void cfg_init(as_redis_cfg *cfg, uint32_t size, double timeout)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->host = host;
    cfg->port = port;
    cfg->size = size;
    cfg->timeout = timeout;
    cfg->on_done = on_done;
    cfg->on_error = on_error;
}

static as_redis_pool *pool_new(uint32_t size, double timeout)
{
    as_redis_cfg cfg;
    cfg_init(&cfg, size, timeout);
    as_redis_pool *pool = as_redis_create(&cfg);
    CHECK(pool != NULL);
    return pool;
}

/* what a callback saw */
typedef struct seen {
    int count;
    as_redis_status status;
    int type;
    long long integer;
    char str[1024];
    uint32_t replies;
    int types[8];
    char message[256];
} seen;

static void on_reply(as_redis_reply *r, void *privdata)
{
    seen *s = privdata;
    s->count++;
    s->status = r->status;
    snprintf(s->message, sizeof(s->message), "%s", r->message);
    s->replies = r->count;
    s->type = r->reply ? r->reply->type : -1;
    s->integer = r->reply ? r->reply->integer : 0;
    s->str[0] = 0;
    if (r->reply && r->reply->str) {
        size_t n = r->reply->len < sizeof(s->str) - 1 ? r->reply->len : sizeof(s->str) - 1;
        memcpy(s->str, r->reply->str, n);
        s->str[n] = 0;
    }
    for (uint32_t i = 0; i < r->count && i < 8; ++i)
        s->types[i] = r->replies[i]->type;
    if (r->count > 0)
        CHECK(r->reply == r->replies[r->count - 1]);
}

static void test_commands(void)
{
    done_reset();
    as_redis_pool *pool = pool_new(2, 5);
    seen a, b, c;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    memset(&c, 0, sizeof(c));

    /* the callback is never called from inside the call, the value may hold
     * any byte */
    CHECK_EQ(as_redis_command(pool, on_reply, &a, "SET t_redis:k %b", "a\0b", (size_t)3), 0);
    CHECK_EQ(a.count, 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_REDIS_OK);
    CHECK(strcmp(a.str, "OK") == 0);
    CHECK_EQ(a.replies, 1);
    CHECK(strcmp(last_text, "SET t_redis:k a.b") == 0);

    const char *argv[] = { "GET", "t_redis:k" };
    CHECK_EQ(as_redis_command_argv(pool, on_reply, &b, 2, argv, NULL), 0);
    wait_for(&b.count, 1, 5);
    CHECK_EQ(b.status, AS_REDIS_OK);
    CHECK_EQ(b.type, REDIS_REPLY_STRING);
    CHECK(memcmp(b.str, "a\0b", 3) == 0);

    /* an error answer: told, with the answer */
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "INCR t_redis:k"), 0);
    wait_for(&c.count, 1, 5);
    CHECK_EQ(c.status, AS_REDIS_ERROR);
    CHECK_EQ(c.type, REDIS_REPLY_ERROR);
    CHECK(strstr(c.message, "not an integer") != NULL);
    CHECK_EQ(told[AS_REDIS_ERROR], 1);

    /* a missing key */
    memset(&c, 0, sizeof(c));
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "GET t_redis:none"), 0);
    wait_for(&c.count, 1, 5);
    CHECK_EQ(c.status, AS_REDIS_OK);
    CHECK_EQ(c.type, REDIS_REPLY_NIL);

    /* what would change the shared connection is refused */
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "SUBSCRIBE ch"), -1);
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "select 1"), -1);
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "MULTI"), -1);
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "EXEC"), -1);
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "WATCH k"), -1);
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "AUTH x"), -1);
    CHECK_EQ(as_redis_command(pool, on_reply, &c, ""), -1);
    /* a CLIENT that would change it too: with no answer to a command, every
     * answer after it would go to the one before */
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "CLIENT REPLY SKIP"), -1);
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "client reply off"), -1);
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "CLIENT TRACKING on"), -1);
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "CLIENT SETNAME x"), -1);
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "CLIENT"), -1);
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "READONLY"), -1);
    memset(&c, 0, sizeof(c));
    CHECK_EQ(as_redis_command(pool, on_reply, &c, "client id"), 0);
    wait_for(&c.count, 1, 5);
    CHECK_EQ(c.status, AS_REDIS_OK);
    as_redis_release(pool);
}

static void test_batches(void)
{
    done_reset();
    as_redis_pool *pool = pool_new(2, 5);
    seen a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));

    /* a transaction */
    as_redis_batch *batch = as_redis_batch_new();
    CHECK_EQ(as_redis_batch_add(batch, "MULTI"), 0);
    CHECK_EQ(as_redis_batch_add(batch, "SET t_redis:n 41"), 0);
    const char *argv[] = { "INCR", "t_redis:n" };
    CHECK_EQ(as_redis_batch_add_argv(batch, 2, argv, NULL), 0);
    CHECK_EQ(as_redis_batch_add(batch, "EXEC"), 0);
    CHECK_EQ(as_redis_batch_send(pool, batch, on_reply, &a), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_REDIS_OK);
    CHECK_EQ(a.replies, 4);
    CHECK_EQ(a.types[1], REDIS_REPLY_STATUS);
    CHECK_EQ(a.type, REDIS_REPLY_ARRAY);
    CHECK(strcmp(last_text, "MULTI; SET t_redis:n 41; INCR t_redis:n; EXEC") == 0);

    /* an error among the answers: the first is told, all are given */
    batch = as_redis_batch_new();
    as_redis_batch_add(batch, "SET t_redis:s x");
    as_redis_batch_add(batch, "INCR t_redis:s");
    as_redis_batch_add(batch, "GET t_redis:n");
    CHECK_EQ(as_redis_batch_send(pool, batch, on_reply, &b), 0);
    wait_for(&b.count, 1, 5);
    CHECK_EQ(b.status, AS_REDIS_ERROR);
    CHECK_EQ(b.replies, 3);
    CHECK_EQ(b.types[1], REDIS_REPLY_ERROR);
    CHECK(strcmp(b.str, "42") == 0);

    /* an error inside a transaction, which EXEC gives as one of its array:
     * told as well. regression (fixed): it was told as done */
    memset(&b, 0, sizeof(b));
    batch = as_redis_batch_new();
    as_redis_batch_add(batch, "MULTI");
    as_redis_batch_add(batch, "SET t_redis:s x");
    as_redis_batch_add(batch, "INCR t_redis:s");
    as_redis_batch_add(batch, "EXEC");
    CHECK_EQ(as_redis_batch_send(pool, batch, on_reply, &b), 0);
    wait_for(&b.count, 1, 5);
    CHECK_EQ(b.status, AS_REDIS_ERROR);
    CHECK_EQ(b.replies, 4);
    CHECK_EQ(b.type, REDIS_REPLY_ARRAY);
    /* an array of another command is what it is */
    memset(&b, 0, sizeof(b));
    CHECK_EQ(as_redis_command(pool, on_reply, &b, "EVAL %s 0", "return {1, redis.pcall('INCR', 't_redis:s')}"), 0);
    wait_for(&b.count, 1, 5);
    CHECK_EQ(b.status, AS_REDIS_OK);

    /* a MULTI that does not end in the batch, and the refused, are not sent */
    batch = as_redis_batch_new();
    as_redis_batch_add(batch, "MULTI");
    as_redis_batch_add(batch, "SET t_redis:n 1");
    CHECK_EQ(as_redis_batch_send(pool, batch, on_reply, &b), -1);
    batch = as_redis_batch_new();
    as_redis_batch_add(batch, "EXEC");
    CHECK_EQ(as_redis_batch_send(pool, batch, on_reply, &b), -1);
    batch = as_redis_batch_new();
    as_redis_batch_add(batch, "GET a");
    as_redis_batch_add(batch, "MONITOR");
    CHECK_EQ(as_redis_batch_send(pool, batch, on_reply, &b), -1);
    batch = as_redis_batch_new();
    CHECK_EQ(as_redis_batch_send(pool, batch, on_reply, &b), -1);
    batch = as_redis_batch_new();
    as_redis_batch_add(batch, "GET a");
    as_redis_batch_free(batch);
    as_redis_release(pool);
}

static int counted;
static void on_count(as_redis_reply *r, void *privdata)
{
    CHECK_EQ(r->status, AS_REDIS_OK);
    counted++;
}

static void test_pipelining(void)
{
    done_reset();
    as_redis_pool *pool = pool_new(2, 5);
    seen a;
    memset(&a, 0, sizeof(a));
    /* the commands go on two connections, in no order between them: the
     * DEL first, then */
    CHECK_EQ(as_redis_command(pool, on_reply, &a, "DEL t_redis:c"), 0);
    wait_for(&a.count, 1, 5);
    counted = 0;
    for (int i = 0; i < 2000; ++i)
        CHECK_EQ(as_redis_command(pool, on_count, NULL, "INCR t_redis:c"), 0);
    as_redis_stats st;
    as_redis_get_stats(pool, &st);
    CHECK_EQ(st.waiting, 2000);
    wait_for(&counted, 2000, 10);
    CHECK_EQ(counted, 2000);
    memset(&a, 0, sizeof(a));
    CHECK_EQ(as_redis_command(pool, on_reply, &a, "GET t_redis:c"), 0);
    wait_for(&a.count, 1, 5);
    CHECK(strcmp(a.str, "2000") == 0);
    as_redis_get_stats(pool, &st);
    CHECK_EQ(st.size, 2);
    CHECK_EQ(st.up, 2);
    CHECK_EQ(st.sent, 0);
    CHECK_EQ(st.waiting, 0);
    as_redis_release(pool);

    /* no more than max_pending at a time */
    as_redis_cfg cfg;
    cfg_init(&cfg, 1, 5);
    cfg.max_pending = 3;
    pool = as_redis_create(&cfg);
    counted = 0;
    for (int i = 0; i < 3; ++i)
        CHECK_EQ(as_redis_command(pool, on_count, NULL, "PING"), 0);
    CHECK_EQ(as_redis_command(pool, on_count, NULL, "PING"), -1);
    wait_for(&counted, 3, 5);
    CHECK_EQ(as_redis_command(pool, on_count, NULL, "PING"), 0);
    wait_for(&counted, 4, 5);
    as_redis_release(pool);
}

static void test_timeouts(void)
{
    /* a command that takes too long closes its connection: the one behind
     * it is lost with it, the next ones go on a new connection */
    done_reset();
    as_redis_pool *pool = pool_new(1, 0.5);
    seen slow, behind, next;
    memset(&slow, 0, sizeof(slow));
    memset(&behind, 0, sizeof(behind));
    memset(&next, 0, sizeof(next));
    double start = now();
    CHECK_EQ(as_redis_command(pool, on_reply, &slow, "BLPOP t_redis:none 3"), 0);
    run_for(0.2);
    CHECK_EQ(as_redis_command(pool, on_reply, &behind, "PING"), 0);
    wait_for(&behind.count, 1, 3);
    CHECK_EQ(slow.status, AS_REDIS_TIMEOUT);
    CHECK_EQ(behind.status, AS_REDIS_CONN_LOST);
    CHECK(strstr(behind.message, "no answer in time") != NULL);
    CHECK(now() - start < 1.2);
    CHECK_EQ(errors, 0);
    CHECK_EQ(as_redis_command(pool, on_reply, &next, "PING"), 0);
    wait_for(&next.count, 1, 3);
    CHECK_EQ(next.status, AS_REDIS_OK);
    CHECK(strcmp(next.str, "PONG") == 0);
    as_redis_release(pool);
}

static void test_idle_loss(void)
{
    /* the server ends a connection that was up a while: told, and up again
     * at once, not retry seconds later */
    done_reset();
    as_redis_cfg cfg;
    cfg_init(&cfg, 1, 5);
    cfg.retry = 0.3;
    as_redis_pool *pool = as_redis_create(&cfg);
    as_redis_pool *admin = pool_new(1, 5);
    seen a, k;
    memset(&a, 0, sizeof(a));
    CHECK_EQ(as_redis_command(pool, on_reply, &a, "CLIENT ID"), 0);
    wait_for(&a.count, 1, 5);
    long long id = a.integer;
    CHECK(id > 0);
    run_for(0.4);

    memset(&k, 0, sizeof(k));
    CHECK_EQ(as_redis_command(admin, on_reply, &k, "CLIENT KILL ID %lld", id), 0);
    wait_for(&k.count, 1, 5);
    CHECK_EQ(k.integer, 1);
    wait_for(&errors, 1, 2);
    CHECK_EQ(errors, 1);
    run_for(0.05);
    memset(&a, 0, sizeof(a));
    CHECK_EQ(as_redis_command(pool, on_reply, &a, "CLIENT ID"), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_REDIS_OK);
    CHECK(a.integer != id);
    CHECK_EQ(errors, 1);

    /* killed again at once: not up for retry seconds, so the next connect
     * waits retry */
    id = a.integer;
    memset(&k, 0, sizeof(k));
    CHECK_EQ(as_redis_command(admin, on_reply, &k, "CLIENT KILL ID %lld", id), 0);
    wait_for(&k.count, 1, 5);
    wait_for(&errors, 2, 2);
    run_for(0.1);
    as_redis_stats st;
    as_redis_get_stats(pool, &st);
    CHECK_EQ(st.up, 0);
    run_for(0.4);
    as_redis_get_stats(pool, &st);
    CHECK_EQ(st.up, 1);
    as_redis_release(pool);
    as_redis_release(admin);
}

/* the user of test_auth_and_db goes, on a connection of its own (the loop
 * may not run any more): at the start, for what a run that was killed left,
 * and at the exit, however the test ends, a CHECK that fails included */
static void drop_test_user(void)
{
    redisContext *c = redisConnect(host, port);
    if (c && !c->err) {
        redisReply *r = redisCommand(c, "ACL DELUSER t_redis");
        if (r)
            freeReplyObject(r);
    }
    if (c)
        redisFree(c);
}

static void test_auth_and_db(void)
{
    drop_test_user();
    atexit(drop_test_user);
    /* a password of this run, and only the commands the test needs: the
     * user is on a server that is not ours */
    unsigned char bytes[16];
    CHECK_EQ(getrandom(bytes, sizeof(bytes), 0), sizeof(bytes));
    char password[sizeof(bytes) * 2 + 1];
    for (size_t i = 0; i < sizeof(bytes); ++i)
        snprintf(password + i * 2, 3, "%02x", bytes[i]);

    done_reset();
    as_redis_pool *admin = pool_new(1, 5);
    seen a;
    memset(&a, 0, sizeof(a));
    CHECK_EQ(as_redis_command(admin, on_reply, &a,
                "ACL SETUSER t_redis on >%s resetkeys resetchannels -@all +ping +select +client|info", password), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_REDIS_OK);

    /* a user, its password, a db */
    as_redis_cfg cfg;
    cfg_init(&cfg, 1, 2);
    cfg.user = "t_redis";
    cfg.password = password;
    cfg.db = 3;
    as_redis_pool *pool = as_redis_create(&cfg);
    memset(&a, 0, sizeof(a));
    CHECK_EQ(as_redis_command(pool, on_reply, &a, "CLIENT INFO"), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_REDIS_OK);
    CHECK(strstr(a.str, "db=3") != NULL);
    CHECK(strstr(a.str, "user=t_redis") != NULL);
    CHECK_EQ(errors, 0);
    as_redis_release(pool);

    /* a wrong password: told, and the connection does not come up */
    cfg.password = "wrong";
    pool = as_redis_create(&cfg);
    memset(&a, 0, sizeof(a));
    CHECK_EQ(as_redis_command(pool, on_reply, &a, "PING"), 0);
    wait_for(&a.count, 1, 3);
    CHECK_EQ(a.status, AS_REDIS_CONN_LOST);
    CHECK(strstr(last_error, "hello") != NULL);
    CHECK_EQ(as_redis_command(pool, on_reply, &a, "PING"), -1);
    as_redis_stats st;
    as_redis_get_stats(pool, &st);
    CHECK_EQ(st.up, 0);
    as_redis_release(pool);

    memset(&a, 0, sizeof(a));
    CHECK_EQ(as_redis_command(admin, on_reply, &a, "ACL DELUSER t_redis"), 0);
    wait_for(&a.count, 1, 5);
    as_redis_release(admin);
}

static void test_lookup(void)
{
    /* a name, looked up with nw_dns */
    if (strcmp(host, "127.0.0.1") != 0)
        return;
    done_reset();
    as_redis_cfg cfg;
    cfg_init(&cfg, 1, 5);
    cfg.host = "localhost";
    as_redis_pool *pool = as_redis_create(&cfg);
    CHECK(pool->connect.lookup);
    seen a;
    memset(&a, 0, sizeof(a));
    CHECK_EQ(as_redis_command(pool, on_reply, &a, "PING"), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_REDIS_OK);
    as_redis_release(pool);
}

static void test_connect_timeout(void)
{
    /* the kernel takes the connection, nobody answers it: the connect gives
     * up after timeout, and says so */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK_EQ(bind(fd, (struct sockaddr *)&addr, sizeof(addr)), 0);
    CHECK_EQ(listen(fd, 16), 0);
    socklen_t len = sizeof(addr);
    CHECK_EQ(getsockname(fd, (struct sockaddr *)&addr, &len), 0);

    /* without AUTH, a TCP connect is all there is to it, and the kernel
     * does it: a password makes the connect wait for an answer */
    done_reset();
    as_redis_cfg cfg;
    cfg_init(&cfg, 1, 0.5);
    cfg.host = "127.0.0.1";
    cfg.port = ntohs(addr.sin_port);
    cfg.password = "x";
    cfg.retry = 5;
    as_redis_pool *pool = as_redis_create(&cfg);
    double start = now();
    wait_for(&errors, 1, 3);
    CHECK_EQ(errors, 1);
    CHECK(now() - start < 1.5);
    CHECK(strstr(last_error, "no answer in time") != NULL);
    as_redis_stats st;
    as_redis_get_stats(pool, &st);
    CHECK_EQ(st.up, 0);
    as_redis_release(pool);
    close(fd);
}

static void test_no_server(void)
{
    /* nothing listens there: no connection comes up, commands are refused,
     * and what waited is told */
    done_reset();
    as_redis_cfg cfg;
    cfg_init(&cfg, 1, 5);
    cfg.host = "127.0.0.1";
    cfg.port = 1;
    as_redis_pool *pool = as_redis_create(&cfg);
    CHECK(pool != NULL);
    seen a;
    memset(&a, 0, sizeof(a));
    CHECK_EQ(as_redis_command(pool, on_reply, &a, "PING"), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_REDIS_CONN_LOST);
    CHECK(a.message[0] != 0);
    CHECK_EQ(as_redis_command(pool, on_reply, &a, "PING"), -1);
    CHECK(errors >= 1);
    CHECK_EQ(told[AS_REDIS_CONN_LOST], 1);
    as_redis_release(pool);

    cfg.host = NULL;
    CHECK(as_redis_create(&cfg) == NULL);
}

static void test_release(void)
{
    /* what is sent and what waits are told, from inside the release */
    done_reset();
    as_redis_pool *pool = pool_new(1, 5);
    seen ping, slow, waiting;
    memset(&ping, 0, sizeof(ping));
    memset(&slow, 0, sizeof(slow));
    memset(&waiting, 0, sizeof(waiting));
    CHECK_EQ(as_redis_command(pool, on_reply, &ping, "PING"), 0);
    wait_for(&ping.count, 1, 5);
    CHECK_EQ(as_redis_command(pool, on_reply, &slow, "BLPOP t_redis:none 3"), 0);
    run_for(0.1);
    CHECK_EQ(as_redis_command(pool, on_reply, &waiting, "PING"), 0);
    as_redis_release(pool);
    CHECK_EQ(slow.count, 1);
    CHECK_EQ(slow.status, AS_REDIS_SHUTDOWN);
    CHECK_EQ(waiting.count, 1);
    CHECK_EQ(waiting.status, AS_REDIS_SHUTDOWN);
    CHECK_EQ(told[AS_REDIS_SHUTDOWN], 2);
}

/* a name of two addresses, from ASNW_TWO_ADDRS: in /etc/hosts, say,
 * "127.0.0.1 asnw-two" then "127.0.0.2 asnw-two". a socket listens on the
 * second, nothing on the first: a connect that tries only the first never
 * gets there. return the socket, its port in *port; -1 without the name */
static int listen_on_second(const char **name, int *port)
{
    *name = getenv("ASNW_TWO_ADDRS");
    if (*name == NULL || (*name)[0] == 0)
        return -1;
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    CHECK_EQ(getaddrinfo(*name, NULL, &hints, &res), 0);
    CHECK(res->ai_next != NULL && res->ai_next->ai_family == AF_INET);
    struct sockaddr_in addr;
    memcpy(&addr, res->ai_next->ai_addr, sizeof(addr));
    freeaddrinfo(res);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(fd >= 0);
    addr.sin_port = 0;
    CHECK_EQ(bind(fd, (struct sockaddr *)&addr, sizeof(addr)), 0);
    CHECK_EQ(listen(fd, 16), 0);
    socklen_t len = sizeof(addr);
    CHECK_EQ(getsockname(fd, (struct sockaddr *)&addr, &len), 0);
    *port = ntohs(addr.sin_port);
    return fd;
}

/* a connect comes to fd within max seconds */
static bool accepted(int fd, double max)
{
    double end = now() + max;
    while (now() < end) {
        int s = accept(fd, NULL, NULL);
        if (s >= 0) {
            close(s);
            return true;
        }
        ev_run(nw_default_loop, EVRUN_ONCE);
    }
    return false;
}

static void test_two_addrs(void)
{
    /* a name of two addresses: the first refuses, the second is tried */
    const char *name;
    int port_two;
    int fd = listen_on_second(&name, &port_two);
    if (fd < 0)
        return;
    as_redis_cfg cfg;
    cfg_init(&cfg, 1, 2);
    cfg.host = name;
    cfg.port = port_two;
    cfg.retry = 5;
    done_reset();
    as_redis_pool *pool = as_redis_create(&cfg);
    CHECK(pool != NULL);
    CHECK(accepted(fd, 1));
    as_redis_release(pool);
    close(fd);
}

/* a name whose first two addresses fail at once: the third is tried right
 * after them, and on_error is told of none. regression (fixed): it was
 * tried retry seconds later */
static void test_many_addrs(void)
{
    int port_third;
    int fd = listen_on_third(&port_third);
    done_reset();
    as_redis_cfg cfg;
    cfg_init(&cfg, 1, 2);
    cfg.host = "many.test";
    cfg.port = port_third;
    cfg.retry = 3;
    as_redis_pool *pool = as_redis_create(&cfg);
    CHECK(pool != NULL);
    CHECK(accepted(fd, 1));
    CHECK_EQ(errors, 0);
    as_redis_release(pool);
    close(fd);
}

/* a pool released by a timer, in the turn of the loop in which the kick of an
 * earlier command is due as well, after one more command. no server is needed.
 * regression (fixed): the kick was called on the pool that was gone, which
 * asan sees */
static void on_nobody(as_redis_reply *r, void *privdata)
{
    CHECK_EQ(r->status, AS_REDIS_SHUTDOWN);
    (*(int *)privdata)++;
}

static int shut_down;

static void on_release_now(nw_timer *timer, void *privdata)
{
    as_redis_pool *pool = privdata;
    CHECK_EQ(as_redis_command(pool, on_nobody, &shut_down, "PING"), 0);
    as_redis_release(pool);
}

static void test_release_with_kick_due(void)
{
    as_redis_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.host = "127.0.0.1";
    cfg.port = ut_free_port(SOCK_STREAM);
    cfg.size = 1;
    as_redis_pool *pool = as_redis_create(&cfg);
    CHECK(pool != NULL);
    nw_timer timer;
    nw_timer_set(&timer, 0, false, on_release_now, pool);
    nw_timer_start(&timer);
    CHECK_EQ(as_redis_command(pool, on_nobody, &shut_down, "PING"), 0);
    ut_run_for(0.1);
    CHECK_EQ(shut_down, 2);
}

int main(void)
{
    test_release_with_kick_due();
    test_many_addrs();
    const char *where = getenv("ASNW_REDIS");
    if (where == NULL || where[0] == 0) {
        printf("skipped: ASNW_REDIS is not set\n");
        return 0;
    }
    snprintf(host, sizeof(host), "%s", where);
    char *colon = strrchr(host, ':');
    if (colon) {
        *colon = 0;
        port = atoi(colon + 1);
    }
    nw_loop_init();
    nw_timer_set(&beat, 0.01, true, on_beat, NULL);
    nw_timer_start(&beat);
    test_commands();
    test_batches();
    test_pipelining();
    test_timeouts();
    test_idle_loss();
    test_auth_and_db();
    test_lookup();
    test_connect_timeout();
    test_no_server();
    test_two_addrs();
    test_release();
    nw_timer_stop(&beat);
    nw_loop_release();
    return 0;
}
