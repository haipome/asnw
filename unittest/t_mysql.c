/* clients/as_mysql against a running MySQL or MariaDB, given by ASNW_MYSQL_CONN
 * ("host=127.0.0.1 user=... password=... database=..."); without it,
 * nothing is checked and the test passes, as there is no server to check
 * against */
# include "common.h"
# include <time.h>
# include <arpa/inet.h>
# include "many_addrs.h"
# include "as_mysql.h"

static char host[128], user[64], password[64], database[64];

/* what on_done and on_error were told */
static int told[8];
static double done_longest;
static int errors;

static void done_reset(void)
{
    memset(told, 0, sizeof(told));
    done_longest = 0;
    errors = 0;
}

static void on_done(as_mysql_status status, double seconds, const char *sql, const char *message)
{
    CHECK(sql != NULL && sql[0] != 0);
    CHECK(message != NULL);
    CHECK(seconds >= 0);
    CHECK((status == AS_MYSQL_OK) == (message[0] == 0));
    told[status]++;
    if (seconds > done_longest)
        done_longest = seconds;
}

static void on_error(const char *message)
{
    errors++;
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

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

/* key=value pairs, separated by spaces */
static bool parse_conn(const char *conn)
{
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", conn);
    for (char *tok = strtok(buf, " "); tok; tok = strtok(NULL, " ")) {
        char *eq = strchr(tok, '=');
        if (eq == NULL)
            return false;
        *eq = 0;
        char *dst = strcmp(tok, "host") == 0 ? host : strcmp(tok, "user") == 0 ? user :
            strcmp(tok, "password") == 0 ? password : strcmp(tok, "database") == 0 ? database : NULL;
        if (dst == NULL)
            return false;
        snprintf(dst, 64, "%s", eq + 1);
    }
    return host[0] && user[0];
}

static as_mysql_pool *pool_new(const char *h, uint32_t size, double timeout, uint32_t max_waiting)
{
    as_mysql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.host = h ? h : host;
    cfg.user = user;
    cfg.password = password;
    cfg.database = database;
    cfg.size = size;
    cfg.timeout = timeout;
    cfg.max_waiting = max_waiting;
    cfg.on_done = on_done;
    cfg.on_error = on_error;
    as_mysql_pool *pool = as_mysql_create(&cfg);
    CHECK(pool != NULL);
    return pool;
}

typedef struct seen {
    int count;
    as_mysql_status status;
    char value[64];
    unsigned int error;
    char sqlstate[8];
    uint64_t affected_rows;
    uint64_t insert_id;
    double at;
} seen;

static void on_reply(as_mysql_reply *r, void *privdata)
{
    seen *s = privdata;
    s->count++;
    s->status = r->status;
    s->at = now();
    s->error = r->error;
    s->affected_rows = r->affected_rows;
    s->insert_id = r->insert_id;
    snprintf(s->sqlstate, sizeof(s->sqlstate), "%s", r->sqlstate);
    s->value[0] = 0;
    if (r->status == AS_MYSQL_OK && r->res) {
        MYSQL_ROW row = mysql_fetch_row(r->res);
        if (row)
            snprintf(s->value, sizeof(s->value), "%s", row[0] ? row[0] : "(null)");
    }
}

static int query(as_mysql_pool *pool, const char *sql, seen *s)
{
    memset(s, 0, sizeof(*s));
    return as_mysql_query(pool, sql, 0, NULL, on_reply, s);
}

/* a query that has to work */
static void must(as_mysql_pool *pool, const char *sql)
{
    seen s;
    CHECK_EQ(query(pool, sql, &s), 0);
    wait_for(&s.count, 1, 5);
    if (s.status != AS_MYSQL_OK)
        printf("%s: status %d, error %u\n", sql, s.status, s.error);
    CHECK_EQ(s.status, AS_MYSQL_OK);
}

static void test_queries(void)
{
    done_reset();
    as_mysql_pool *pool = pool_new(NULL, 2, 5, 0);
    seen a, b, c;

    /* never from inside the call */
    CHECK_EQ(query(pool, "SELECT 1 + 1", &a), 0);
    CHECK_EQ(a.count, 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_MYSQL_OK);
    CHECK(strcmp(a.value, "2") == 0);

    /* parameters escaped and quoted, NULL; a ? in quotes or a comment is not
     * one */
    const char *params[] = { "it's \\ \"x\"", NULL };
    memset(&b, 0, sizeof(b));
    CHECK_EQ(as_mysql_query(pool, "SELECT CONCAT(?, '/?/', ? IS NULL) /* ? */", 2, params, on_reply, &b), 0);
    wait_for(&b.count, 1, 5);
    CHECK_EQ(b.status, AS_MYSQL_OK);
    CHECK(strcmp(b.value, "it's \\ \"x\"/?/1") == 0);
    /* as many parameters as ?, or refused */
    CHECK_EQ(as_mysql_query(pool, "SELECT ?", 0, NULL, on_reply, &b), -1);
    CHECK_EQ(as_mysql_query(pool, "SELECT '?'", 1, params, on_reply, &b), -1);

    /* refused by the server: its error, the connection is fine */
    CHECK_EQ(query(pool, "SELECT * FROM t_mysql_no_such_table", &c), 0);
    wait_for(&c.count, 1, 5);
    CHECK_EQ(c.status, AS_MYSQL_SQL_ERROR);
    CHECK_EQ(c.error, 1146u);
    CHECK(strcmp(c.sqlstate, "42S02") == 0);

    /* rows changed, the id given */
    must(pool, "DROP TABLE IF EXISTS t_mysql");
    must(pool, "CREATE TABLE t_mysql (id INT AUTO_INCREMENT PRIMARY KEY, k VARCHAR(32) UNIQUE) ENGINE=InnoDB");
    CHECK_EQ(query(pool, "INSERT INTO t_mysql (k) VALUES ('a'), ('b')", &c), 0);
    wait_for(&c.count, 1, 5);
    CHECK_EQ(c.status, AS_MYSQL_OK);
    CHECK_EQ(c.affected_rows, 2u);
    CHECK(c.insert_id >= 1);
    CHECK_EQ(query(pool, "INSERT INTO t_mysql (k) VALUES ('a')", &c), 0);
    wait_for(&c.count, 1, 5);
    CHECK_EQ(c.status, AS_MYSQL_SQL_ERROR);
    CHECK_EQ(c.error, 1062u);
    CHECK(strcmp(c.sqlstate, "23000") == 0);

    /* a CALL with two results: the first one, and the connections stay in
     * step */
    must(pool, "DROP PROCEDURE IF EXISTS t_mysql_two");
    must(pool, "CREATE PROCEDURE t_mysql_two() BEGIN SELECT 'first'; SELECT 'second'; END");
    for (int i = 0; i < 4; ++i) {
        CHECK_EQ(query(pool, "CALL t_mysql_two()", &c), 0);
        wait_for(&c.count, 1, 5);
        CHECK_EQ(c.status, AS_MYSQL_OK);
        CHECK(strcmp(c.value, "first") == 0);
    }
    CHECK_EQ(query(pool, "SELECT 'after'", &c), 0);
    wait_for(&c.count, 1, 5);
    CHECK(strcmp(c.value, "after") == 0);
    must(pool, "DROP PROCEDURE t_mysql_two");

    /* more than there are connections: they wait, and all are done */
    seen many[10];
    double t0 = now();
    for (int i = 0; i < 10; ++i)
        CHECK_EQ(query(pool, "SELECT SLEEP(0.1)", &many[i]), 0);
    int done = 0;
    while (done < 10 && now() - t0 < 5) {
        ev_run(nw_default_loop, EVRUN_ONCE);
        done = 0;
        for (int i = 0; i < 10; ++i)
            done += many[i].count;
    }
    CHECK_EQ(done, 10);
    for (int i = 0; i < 10; ++i)
        CHECK_EQ(many[i].status, AS_MYSQL_OK);
    CHECK(now() - t0 >= 0.45);

    as_mysql_stats st;
    as_mysql_get_stats(pool, &st);
    CHECK_EQ(st.size, 2u);
    CHECK_EQ(st.up, 2u);
    CHECK_EQ(st.busy, 0u);
    CHECK_EQ(st.waiting, 0u);
    /* each query told once: the two refused, the ones refused by the call
     * (wrong number of ?) never; the last of the ten waited */
    CHECK_EQ(told[AS_MYSQL_SQL_ERROR], 2);
    CHECK_EQ(told[AS_MYSQL_OK], 23);
    CHECK(done_longest >= 0.45);
    as_mysql_release(pool);
}

/* one parameter, or none if param is NULL: the first value of the answer */
static void expect_value(as_mysql_pool *pool, const char *sql, const char *param, const char *value)
{
    seen a;
    memset(&a, 0, sizeof(a));
    CHECK_EQ(as_mysql_query(pool, sql, param ? 1 : 0, &param, on_reply, &a), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_MYSQL_OK);
    CHECK(strcmp(a.value, value) == 0);
}

/* which ? are parameters, where the server and a quick look differ */
static void test_marks(void)
{
    done_reset();
    as_mysql_pool *pool = pool_new(NULL, 1, 5, 0);
    seen a;
    const char *params[] = { "+ 1 +", "b" };
    /* regression (fixed): the comment was over at the first end of one, the
     * quote behind it began a string, and the ? in the string '?' was
     * replaced: what is in the parameter was code */
    CHECK_EQ(as_mysql_query(pool, "SELECT /*! '*/', '?' */", 1, params, on_reply, &a), -1);
    CHECK_EQ(as_mysql_query(pool, "SELECT /*M! '*/', '?' */", 1, params, on_reply, &a), -1);
    /* a ? there is not replaced: for an older server it is in a comment, which
     * a parameter could end */
    CHECK_EQ(as_mysql_query(pool, "SELECT 1 /*!99999 + ? */", 1, params, on_reply, &a), -1);
    CHECK_EQ(as_mysql_query(pool, "SELECT ? /*!50000 # */ , '?' */", 1, params, on_reply, &a), -1);
    CHECK_EQ(as_mysql_query(pool, "SELECT ? /*! /* */ , '?' */", 1, params, on_reply, &a), -1);
    /* a plain one is fine, and any without parameters */
    expect_value(pool, "SELECT /*!40001 SQL_NO_CACHE */ ?", "x", "x");
    expect_value(pool, "SELECT /* it's, isn't it? */ ?", "x", "x");
    expect_value(pool, "SELECT /*! '*/', '?' */", NULL, "*/");
    /* regression (fixed): -- with a \r behind it was no comment, and the
     * quote in it began a string */
    memset(&a, 0, sizeof(a));
    CHECK_EQ(as_mysql_query(pool, "SELECT CONCAT(? --\r it's\n, ?)", 2, params, on_reply, &a), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_MYSQL_OK);
    CHECK(strcmp(a.value, "+ 1 +b") == 0);
    expect_value(pool, "SELECT 5--1 + ?", "1", "7");
    as_mysql_release(pool);
}

static void test_timeouts(void)
{
    /* margins wide enough for valgrind */
    done_reset();
    as_mysql_pool *pool = pool_new(NULL, 1, 0.5, 2);
    seen slow, waits, third, after;

    double t0 = now();
    CHECK_EQ(query(pool, "SELECT SLEEP(2)", &slow), 0);
    wait_for(&slow.count, 1, 5);
    CHECK_EQ(slow.status, AS_MYSQL_TIMEOUT);
    CHECK(slow.at - t0 >= 0.45 && slow.at - t0 < 1.5);
    CHECK_EQ(query(pool, "SELECT 7", &after), 0);
    wait_for(&after.count, 1, 5);
    CHECK_EQ(after.status, AS_MYSQL_OK);
    CHECK(strcmp(after.value, "7") == 0);

    /* the time waited counts: sent after 0.3 s, 0.2 s left for 0.3 */
    CHECK_EQ(query(pool, "SELECT SLEEP(0.3)", &slow), 0);
    CHECK_EQ(query(pool, "SELECT SLEEP(0.3)", &waits), 0);
    CHECK_EQ(query(pool, "SELECT 1", &third), -1);
    wait_for(&waits.count, 1, 5);
    CHECK_EQ(slow.status, AS_MYSQL_OK);
    CHECK_EQ(waits.status, AS_MYSQL_TIMEOUT);
    run_for(0.1);
    CHECK_EQ(third.count, 0);

    CHECK_EQ(told[AS_MYSQL_TIMEOUT], 2);
    CHECK(done_longest >= 0.45);
    as_mysql_release(pool);
}

typedef struct tx {
    as_mysql_conn *conn;
    int acquired;
    seen step;
} tx;

static void on_acquired(as_mysql_conn *conn, const char *error, void *privdata)
{
    tx *t = privdata;
    t->conn = conn;
    t->acquired++;
}

static void tx_query(tx *t, const char *sql)
{
    int before = t->step.count;
    CHECK_EQ(as_mysql_conn_query(t->conn, sql, 0, NULL, on_reply, &t->step), 0);
    wait_for(&t->step.count, before + 1, 5);
    CHECK_EQ(t->step.status, AS_MYSQL_OK);
}

static void test_transactions(void)
{
    as_mysql_pool *pool = pool_new(NULL, 1, 5, 0);
    must(pool, "DELETE FROM t_mysql");

    tx t;
    memset(&t, 0, sizeof(t));
    CHECK_EQ(as_mysql_acquire(pool, on_acquired, &t), 0);
    CHECK_EQ(t.acquired, 0);
    wait_for(&t.acquired, 1, 5);
    CHECK(t.conn != NULL);
    tx_query(&t, "BEGIN");
    tx_query(&t, "INSERT INTO t_mysql (k) VALUES ('kept')");

    /* held: a query waits for it */
    seen other;
    CHECK_EQ(query(pool, "SELECT COUNT(*) FROM t_mysql", &other), 0);
    run_for(0.2);
    CHECK_EQ(other.count, 0);

    /* one query at a time */
    seen busy;
    memset(&busy, 0, sizeof(busy));
    CHECK_EQ(as_mysql_conn_query(t.conn, "SELECT SLEEP(0.1)", 0, NULL, on_reply, &busy), 0);
    CHECK_EQ(as_mysql_conn_query(t.conn, "SELECT 1", 0, NULL, on_reply, &busy), -1);
    wait_for(&busy.count, 1, 5);
    tx_query(&t, "COMMIT");
    as_mysql_conn_release(t.conn);
    wait_for(&other.count, 1, 5);
    CHECK(strcmp(other.value, "1") == 0);

    /* given back inside its transaction: closed, rolled back */
    memset(&t, 0, sizeof(t));
    CHECK_EQ(as_mysql_acquire(pool, on_acquired, &t), 0);
    wait_for(&t.acquired, 1, 5);
    tx_query(&t, "BEGIN");
    tx_query(&t, "INSERT INTO t_mysql (k) VALUES ('dropped')");
    as_mysql_conn_release(t.conn);
    seen s;
    CHECK_EQ(query(pool, "SELECT COUNT(*) FROM t_mysql", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(s.status, AS_MYSQL_OK);
    CHECK(strcmp(s.value, "1") == 0);

    must(pool, "DROP TABLE t_mysql");
    as_mysql_release(pool);
}

/* a name of this machine that is not localhost and leads to 127.0.0.1 */
static bool loopback_name(char *name, size_t size)
{
    if (gethostname(name, size) != 0 || strcmp(name, "localhost") == 0)
        return false;
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    if (getaddrinfo(name, NULL, &hints, &res) != 0)
        return false;
    bool ok = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK);
    freeaddrinfo(res);
    return ok;
}

static void test_name_and_release(void)
{
    char name[128];
    if (strcmp(host, "127.0.0.1") == 0 && loopback_name(name, sizeof(name))) {
        /* looked up with nw_dns */
        as_mysql_pool *pool = pool_new(name, 1, 5, 0);
        seen a;
        CHECK_EQ(query(pool, "SELECT 'by name'", &a), 0);
        wait_for(&a.count, 1, 5);
        CHECK_EQ(a.status, AS_MYSQL_OK);
        as_mysql_release(pool);
    } else {
        printf("lookup not checked: no name of this machine leads to 127.0.0.1\n");
    }

    as_mysql_pool *pool = pool_new(NULL, 2, 5, 0);
    seen running[2], waiting;
    CHECK_EQ(query(pool, "SELECT SLEEP(2)", &running[0]), 0);
    CHECK_EQ(query(pool, "SELECT SLEEP(2)", &running[1]), 0);
    CHECK_EQ(query(pool, "SELECT 1", &waiting), 0);
    tx t;
    memset(&t, 0, sizeof(t));
    CHECK_EQ(as_mysql_acquire(pool, on_acquired, &t), 0);
    run_for(0.2);
    as_mysql_release(pool);
    CHECK_EQ(running[0].status, AS_MYSQL_SHUTDOWN);
    CHECK_EQ(running[1].status, AS_MYSQL_SHUTDOWN);
    CHECK_EQ(waiting.count, 1);
    CHECK_EQ(waiting.status, AS_MYSQL_SHUTDOWN);
    CHECK_EQ(t.acquired, 1);
    CHECK(t.conn == NULL);
}

/* the server closes a connection idle for longer than wait_timeout: seen on
 * the idle connection, connected again at once, and the next query works */
static void test_idle_close(void)
{
    as_mysql_pool *pool = pool_new(NULL, 1, 5, 0);
    must(pool, "SET SESSION wait_timeout = 1");
    run_for(2.5);
    seen a;
    CHECK_EQ(query(pool, "SELECT @@SESSION.wait_timeout", &a), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_MYSQL_OK);
    /* a new connection, with the timeout of the server again */
    CHECK(strcmp(a.value, "1") != 0);
    as_mysql_release(pool);
}

static void test_no_server(void)
{
    as_mysql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.host = "127.0.0.1";
    cfg.port = 1;
    cfg.user = "nobody";
    cfg.size = 1;
    cfg.timeout = 2;
    cfg.on_done = on_done;
    cfg.on_error = on_error;
    done_reset();
    as_mysql_pool *pool = as_mysql_create(&cfg);
    CHECK(pool != NULL);
    seen a;
    CHECK_EQ(query(pool, "SELECT 1", &a), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_MYSQL_CONN_LOST);
    CHECK_EQ(query(pool, "SELECT 1", &a), -1);
    as_mysql_stats st;
    as_mysql_get_stats(pool, &st);
    CHECK(errors >= 1);
    CHECK_EQ(told[AS_MYSQL_CONN_LOST], 1);
    CHECK_EQ(st.up, 0u);
    as_mysql_release(pool);
}

/* a callback that gives a connection back, as the header allows: from
 * inside the release of the pool too */
typedef struct give_back {
    as_mysql_conn *conn;
    int count;
    as_mysql_status status;
} give_back;

static void on_give_back(as_mysql_reply *r, void *privdata)
{
    give_back *g = privdata;
    g->count++;
    g->status = r->status;
    as_mysql_conn_release(g->conn);
}

static void test_release_in_callback(void)
{
    done_reset();
    as_mysql_pool *pool = pool_new(NULL, 2, 5, 0);
    tx busy, idle;
    memset(&busy, 0, sizeof(busy));
    memset(&idle, 0, sizeof(idle));
    CHECK_EQ(as_mysql_acquire(pool, on_acquired, &busy), 0);
    CHECK_EQ(as_mysql_acquire(pool, on_acquired, &idle), 0);
    wait_for(&busy.acquired, 1, 5);
    wait_for(&idle.acquired, 1, 5);
    tx_query(&idle, "BEGIN");
    /* held with a query on it, held and idle inside a transaction, and a
     * query that waits for one of them */
    give_back g1 = { busy.conn, 0, 0 }, g2 = { idle.conn, 0, 0 };
    CHECK_EQ(as_mysql_conn_query(busy.conn, "SELECT SLEEP(5)", 0, NULL, on_give_back, &g1), 0);
    CHECK_EQ(as_mysql_query(pool, "SELECT 1", 0, NULL, on_give_back, &g2), 0);
    run_for(0.1);
    as_mysql_release(pool);
    CHECK_EQ(g1.count, 1);
    CHECK_EQ(g1.status, AS_MYSQL_SHUTDOWN);
    CHECK_EQ(g2.count, 1);
    CHECK_EQ(g2.status, AS_MYSQL_SHUTDOWN);
}

static void test_transaction_on_pool(void)
{
    /* a BEGIN on the pool, not on an acquired connection: what follows on
     * that connection, from anyone, would be inside it. it is closed, and
     * said so */
    done_reset();
    as_mysql_pool *pool = pool_new(NULL, 1, 5, 0);
    seen s;
    CHECK_EQ(query(pool, "SELECT CONNECTION_ID()", &s), 0);
    wait_for(&s.count, 1, 5);
    char id[64];
    snprintf(id, sizeof(id), "%s", s.value);
    CHECK_EQ(query(pool, "BEGIN", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(s.status, AS_MYSQL_OK);
    CHECK_EQ(errors, 1);
    CHECK_EQ(query(pool, "SELECT CONNECTION_ID()", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(s.status, AS_MYSQL_OK);
    CHECK(strcmp(s.value, id) != 0);

    /* autocommit off is the same: the next statement would open one */
    CHECK_EQ(query(pool, "SET autocommit = 0", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(s.status, AS_MYSQL_OK);
    CHECK_EQ(errors, 2);
    CHECK_EQ(query(pool, "SELECT @@autocommit", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK(strcmp(s.value, "1") == 0);
    as_mysql_release(pool);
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
    int port;
    int fd = listen_on_second(&name, &port);
    if (fd < 0)
        return;
    as_mysql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.host = name;
    cfg.port = port;
    cfg.user = user;
    cfg.password = password;
    cfg.size = 1;
    cfg.timeout = 2;
    cfg.retry = 5;
    cfg.on_done = on_done;
    cfg.on_error = on_error;
    done_reset();
    as_mysql_pool *pool = as_mysql_create(&cfg);
    CHECK(pool != NULL);
    CHECK(accepted(fd, 1));
    as_mysql_release(pool);
    close(fd);
}

/* the connection breaks while the rows of a result come: the query is told
 * so, and the pool goes on. regression (fixed): taken for the end of a
 * statement without a result, on a socket that was gone, which libev aborts
 * for */
static void test_lost_in_result(void)
{
    done_reset();
    as_mysql_pool *pool = pool_new(NULL, 1, 10, 0);
    as_mysql_pool *other = pool_new(NULL, 1, 10, 0);
    seen s, k;
    CHECK_EQ(query(pool, "SELECT CONNECTION_ID()", &s), 0);
    wait_for(&s.count, 1, 5);
    char kill_it[80];
    snprintf(kill_it, sizeof(kill_it), "KILL %s", s.value);
    CHECK_EQ(query(pool, "SELECT REPEAT('x', 1000), SLEEP(0.0005) FROM information_schema.COLUMNS a, "
                "information_schema.COLUMNS b LIMIT 100000", &s), 0);
    run_for(0.5);
    CHECK_EQ(s.count, 0);
    CHECK_EQ(query(other, kill_it, &k), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(s.count, 1);
    CHECK_EQ(s.status, AS_MYSQL_CONN_LOST);
    run_for(1.2);
    CHECK_EQ(query(pool, "SELECT 'back'", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(s.status, AS_MYSQL_OK);
    CHECK(strcmp(s.value, "back") == 0);
    as_mysql_release(other);
    as_mysql_release(pool);
}

# if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
static long resident(void)
{
    long pages = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    CHECK(f != NULL);
    CHECK_EQ(fscanf(f, "%*s %ld", &pages), 1);
    fclose(f);
    return pages * sysconf(_SC_PAGESIZE);
}
# else
/* a sanitizer keeps what was freed; asan tells of a leak itself */
static long resident(void)
{
    return 0;
}
# endif

/* a query that times out in the middle of a big result, and a pool released
 * then: what was read so far is given back. regression (fixed): it stayed in
 * the client library, some 40 MB each time here */
static void test_timeout_in_big_result(void)
{
    done_reset();
    long before = 0;
    for (int i = 0; i < 5; ++i) {
        as_mysql_pool *pool = pool_new(NULL, 1, 0.4, 0);
        seen s;
        CHECK_EQ(query(pool, "SELECT 1", &s), 0);
        wait_for(&s.count, 1, 5);
        CHECK_EQ(s.status, AS_MYSQL_OK);
        const char *big = "SELECT REPEAT('x', 100000), SLEEP(0.0005) FROM information_schema.COLUMNS a, "
            "information_schema.COLUMNS b LIMIT 100000";
        CHECK_EQ(query(pool, big, &s), 0);
        wait_for(&s.count, 1, 5);
        CHECK_EQ(s.status, AS_MYSQL_TIMEOUT);
        CHECK_EQ(query(pool, "SELECT 'back'", &s), 0);
        wait_for(&s.count, 1, 5);
        CHECK_EQ(s.status, AS_MYSQL_OK);
        CHECK_EQ(query(pool, big, &s), 0);
        run_for(0.2);
        CHECK_EQ(s.count, 0);
        as_mysql_release(pool);
        CHECK_EQ(s.status, AS_MYSQL_SHUTDOWN);
        if (i == 0)
            before = resident();
    }
    long grown = resident() - before;
    fprintf(stderr, "4 times a big result cut short, twice each: %ld KB more\n", grown / 1024);
    CHECK(grown < 20 * 1024 * 1024);
}

/* a CALL whose procedure fails inside a transaction of its own leaves the
 * connection in it, and the error does not say so. regression (fixed): the
 * next query, of anyone, went into that transaction, was told OK, and was
 * rolled back with it */
static void test_call_fails_in_transaction(void)
{
    done_reset();
    as_mysql_pool *pool = pool_new(NULL, 1, 10, 0);
    seen s;
    const char *setup[] = {
        "DROP TABLE IF EXISTS t_mysql_call",
        "CREATE TABLE t_mysql_call (id INT PRIMARY KEY, v INT) ENGINE=InnoDB",
        "INSERT INTO t_mysql_call VALUES (1, 100)",
        "DROP PROCEDURE IF EXISTS t_mysql_move",
        "CREATE PROCEDURE t_mysql_move() BEGIN START TRANSACTION; UPDATE t_mysql_call SET v = v - 10 WHERE id = 1; "
            "INSERT INTO t_mysql_call VALUES (1, 0); COMMIT; END",
        "DROP PROCEDURE IF EXISTS t_mysql_refuse",
        "CREATE PROCEDURE t_mysql_refuse() SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'no'",
        NULL,
    };
    for (const char **q = setup; *q; ++q) {
        CHECK_EQ(query(pool, *q, &s), 0);
        wait_for(&s.count, 1, 5);
        CHECK_EQ(s.status, AS_MYSQL_OK);
    }
    /* given back to the pool, and from an acquired connection */
    for (int held = 0; held < 2; ++held) {
        errors = 0;
        if (held) {
            tx t;
            memset(&t, 0, sizeof(t));
            CHECK_EQ(as_mysql_acquire(pool, on_acquired, &t), 0);
            wait_for(&t.acquired, 1, 5);
            memset(&s, 0, sizeof(s));
            CHECK_EQ(as_mysql_conn_query(t.conn, "CALL t_mysql_move()", 0, NULL, on_reply, &s), 0);
            wait_for(&s.count, 1, 5);
            as_mysql_conn_release(t.conn);
        } else {
            CHECK_EQ(query(pool, "CALL t_mysql_move()", &s), 0);
            wait_for(&s.count, 1, 5);
        }
        CHECK_EQ(s.status, AS_MYSQL_SQL_ERROR);
        CHECK_EQ(s.error, 1062);
        CHECK_EQ(query(pool, held ? "INSERT INTO t_mysql_call VALUES (3, 50)" :
                    "INSERT INTO t_mysql_call VALUES (2, 50)", &s), 0);
        wait_for(&s.count, 1, 5);
        CHECK_EQ(s.status, AS_MYSQL_OK);
        CHECK_EQ(errors, 1);            /* closed, before anyone else got it */
        CHECK_EQ(query(pool, "SELECT GROUP_CONCAT(id, '=', v ORDER BY id) FROM t_mysql_call", &s), 0);
        wait_for(&s.count, 1, 5);
        CHECK(strcmp(s.value, held ? "1=100,2=50,3=50" : "1=100,2=50") == 0);
    }
    /* one that fails outside a transaction costs nobody a connection, and
     * neither does a plain statement */
    errors = 0;
    CHECK_EQ(query(pool, "SELECT CONNECTION_ID()", &s), 0);
    wait_for(&s.count, 1, 5);
    char id[64];
    snprintf(id, sizeof(id), "%s", s.value);
    CHECK_EQ(query(pool, "CALL t_mysql_refuse()", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(s.status, AS_MYSQL_SQL_ERROR);
    CHECK(strcmp(s.sqlstate, "45000") == 0);
    CHECK_EQ(query(pool, "INSERT INTO t_mysql_call VALUES (1, 0)", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(s.error, 1062);
    CHECK_EQ(query(pool, "SELECT CONNECTION_ID()", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK(strcmp(s.value, id) == 0);
    CHECK_EQ(errors, 0);
    const char *cleanup[] = { "DROP TABLE t_mysql_call", "DROP PROCEDURE t_mysql_move", "DROP PROCEDURE t_mysql_refuse",
        NULL };
    for (const char **q = cleanup; *q; ++q) {
        CHECK_EQ(query(pool, *q, &s), 0);
        wait_for(&s.count, 1, 5);
        CHECK_EQ(s.status, AS_MYSQL_OK);
    }
    as_mysql_release(pool);
}

/* a server that takes the login and hangs up at once, a proxy with nothing
 * behind it say: connected again retry seconds later. regression (fixed): at
 * once, thousands of times a second */
static int logins;

static int fake_decode(nw_ses *ses, void *data, size_t max)
{
    return max;
}

static void fake_new(nw_ses *ses)
{
    /* the greeting, version 10: the length of the packet and its number 0,
     * then the version, the thread, 8 bytes of a salt, the capabilities
     * (4.1, authentication by plugin), the charset, the status (autocommit),
     * the length of the salt, 12 more bytes of it and the plugin */
    static const char greeting[] = "\x49\0\0\0" "\x0a" "5.7.0\0" "\x01\0\0\0" "abcdefgh\0" "\x09\xa2" "\x21"
        "\x02\0" "\x08\0" "\x15" "\0\0\0\0\0\0\0\0\0\0" "ijklmnopqrst\0" "mysql_native_password";
    CHECK_EQ(sizeof(greeting), 4 + 0x49);
    CHECK_EQ(nw_ses_send(ses, greeting, sizeof(greeting)), 0);
}

static void hang_up_recv(nw_ses *ses, void *data, size_t size)
{
    logins++;
    /* OK */
    CHECK_EQ(nw_ses_send(ses, "\x07\0\0\x02" "\0\0\0\x02\0\0\0", 11), 0);
    nw_svr_close(ses->svr, ses);
}

static void test_login_and_hang_up(void)
{
    done_reset();
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = fake_decode;
    type.on_open = fake_new;
    type.on_recv_pkg = hang_up_recv;
    nw_svr *svr = ut_svr("tcp@127.0.0.1:0", &type, 4096, NULL);
    as_mysql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.host = "127.0.0.1";
    cfg.port = ut_svr_port(svr, 0);
    cfg.user = "nobody";
    cfg.size = 1;
    cfg.retry = 0.3;
    cfg.on_error = on_error;
    as_mysql_pool *pool = as_mysql_create(&cfg);
    CHECK(pool != NULL);
    ut_run_for(1);
    fprintf(stderr, "a server that hangs up after the login: %d logins in 1 s, on_error %d times\n", logins, errors);
    CHECK(logins >= 2 && logins <= 4);
    CHECK(errors >= logins - 1 && errors <= logins);
    as_mysql_release(pool);
    nw_svr_release(svr);
}

/* a name whose first two addresses fail at once: the third is tried right
 * after them, and on_error is told of none */
static void test_many_addrs(void)
{
    int port_third;
    int fd = listen_on_third(&port_third);
    done_reset();
    as_mysql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.host = "many.test";
    cfg.port = port_third;
    cfg.user = "nobody";
    cfg.size = 1;
    cfg.timeout = 2;
    cfg.retry = 3;
    cfg.on_error = on_error;
    as_mysql_pool *pool = as_mysql_create(&cfg);
    CHECK(pool != NULL);
    CHECK(accepted(fd, 1));
    CHECK_EQ(errors, 0);
    as_mysql_release(pool);
    close(fd);
}

/* a pool released by a timer, in the turn of the loop in which the kick of an
 * earlier query is due as well, after one more query. no server is needed.
 * regression (fixed): the kick was called on the pool that was gone, which
 * asan sees */
static void on_nobody(as_mysql_reply *r, void *privdata)
{
    CHECK_EQ(r->status, AS_MYSQL_SHUTDOWN);
    (*(int *)privdata)++;
}

static int shut_down;

static void on_release_now(nw_timer *timer, void *privdata)
{
    as_mysql_pool *pool = privdata;
    CHECK_EQ(as_mysql_query(pool, "SELECT 1", 0, NULL, on_nobody, &shut_down), 0);
    as_mysql_release(pool);
}

static void test_release_with_kick_due(void)
{
    as_mysql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.host = "127.0.0.1";
    cfg.port = ut_free_port(SOCK_STREAM);
    cfg.user = "nobody";
    cfg.size = 1;
    as_mysql_pool *pool = as_mysql_create(&cfg);
    CHECK(pool != NULL);
    nw_timer timer;
    nw_timer_set(&timer, 0, false, on_release_now, pool);
    nw_timer_start(&timer);
    CHECK_EQ(as_mysql_query(pool, "SELECT 1", 0, NULL, on_nobody, &shut_down), 0);
    ut_run_for(0.1);
    CHECK_EQ(shut_down, 2);
}

int main(void)
{
    nw_loop_init();
    test_release_with_kick_due();
    test_login_and_hang_up();
    test_many_addrs();
    const char *conn = getenv("ASNW_MYSQL_CONN");
    if (conn == NULL || conn[0] == 0) {
        printf("skipped: ASNW_MYSQL_CONN is not set\n");
        return 0;
    }
    CHECK(parse_conn(conn));
    test_queries();
    test_marks();
    test_timeouts();
    test_transactions();
    test_name_and_release();
    test_idle_close();
    test_no_server();
    test_two_addrs();
    test_release_in_callback();
    test_transaction_on_pool();
    test_lost_in_result();
    test_timeout_in_big_result();
    test_call_fails_in_transaction();
    nw_loop_release();
    mysql_library_end();
    return 0;
}
