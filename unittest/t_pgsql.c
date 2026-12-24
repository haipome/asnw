/* clients/as_pgsql against a running PostgreSQL, given by ASNW_PGSQL_CONNINFO
 * ("host=127.0.0.1 user=... password=... dbname=..."); without it, nothing
 * is checked and the test passes, as there is no server to check against */
# include "common.h"
# include "many_addrs.h"
# include <time.h>
# include "as_pgsql.h"

static const char *conninfo;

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

static void on_done(as_pgsql_status status, double seconds, const char *sql, const char *message)
{
    CHECK(sql != NULL && sql[0] != 0);
    CHECK(message != NULL);
    CHECK(seconds >= 0);
    CHECK((status == AS_PGSQL_OK) == (message[0] == 0));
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

static as_pgsql_pool *pool_new(const char *extra, uint32_t size, double timeout, uint32_t max_waiting)
{
    char info[512];
    snprintf(info, sizeof(info), "%s %s", conninfo, extra ? extra : "");
    as_pgsql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.conninfo = info;
    cfg.size = size;
    cfg.timeout = timeout;
    cfg.max_waiting = max_waiting;
    cfg.on_done = on_done;
    cfg.on_error = on_error;
    as_pgsql_pool *pool = as_pgsql_create(&cfg);
    CHECK(pool != NULL);
    return pool;
}

/* what a callback saw */
typedef struct seen {
    int count;
    as_pgsql_status status;
    char value[64];
    char sqlstate[8];
    double at;
} seen;

static void on_reply(as_pgsql_reply *r, void *privdata)
{
    seen *s = privdata;
    s->count++;
    s->status = r->status;
    s->at = now();
    snprintf(s->sqlstate, sizeof(s->sqlstate), "%s", r->sqlstate);
    s->value[0] = 0;
    if (r->status == AS_PGSQL_OK && PQntuples(r->res) > 0)
        snprintf(s->value, sizeof(s->value), "%s", PQgetvalue(r->res, 0, 0));
}

static int query(as_pgsql_pool *pool, const char *sql, seen *s)
{
    memset(s, 0, sizeof(*s));
    return as_pgsql_query(pool, sql, 0, NULL, on_reply, s);
}

static void test_queries(void)
{
    done_reset();
    as_pgsql_pool *pool = pool_new(NULL, 2, 5, 0);
    seen a, b, c;

    /* the callback is never called from inside the call */
    CHECK_EQ(query(pool, "SELECT 1 + 1", &a), 0);
    CHECK_EQ(a.count, 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_PGSQL_OK);
    CHECK(strcmp(a.value, "2") == 0);

    /* parameters, a NULL among them */
    const char *params[] = { "41", NULL };
    memset(&b, 0, sizeof(b));
    CHECK_EQ(as_pgsql_query(pool, "SELECT $1::int + 1 || '/' || ($2::text IS NULL)", 2, params, on_reply, &b), 0);
    wait_for(&b.count, 1, 5);
    CHECK(strcmp(b.value, "42/true") == 0);

    /* a statement refused: its sqlstate */
    CHECK_EQ(query(pool, "SELECT 1 / 0", &c), 0);
    wait_for(&c.count, 1, 5);
    CHECK_EQ(c.status, AS_PGSQL_SQL_ERROR);
    CHECK(strcmp(c.sqlstate, "22012") == 0);

    /* more than there are connections: they wait, and all are done */
    seen many[10];
    double t0 = now();
    for (int i = 0; i < 10; ++i)
        CHECK_EQ(query(pool, "SELECT pg_sleep(0.1)", &many[i]), 0);
    int done = 0;
    while (done < 10 && now() - t0 < 5) {
        ev_run(nw_default_loop, EVRUN_ONCE);
        done = 0;
        for (int i = 0; i < 10; ++i)
            done += many[i].count;
    }
    CHECK_EQ(done, 10);
    for (int i = 0; i < 10; ++i)
        CHECK_EQ(many[i].status, AS_PGSQL_OK);
    /* 10 of 0.1 s on 2 connections: 5 rounds */
    CHECK(now() - t0 >= 0.45);

    as_pgsql_stats st;
    as_pgsql_get_stats(pool, &st);
    CHECK_EQ(st.size, 2u);
    CHECK_EQ(st.up, 2u);
    CHECK_EQ(st.busy, 0u);
    CHECK_EQ(st.waiting, 0u);
    /* each query told once; the last of the ten waited for a connection */
    CHECK_EQ(told[AS_PGSQL_OK], 12);
    CHECK_EQ(told[AS_PGSQL_SQL_ERROR], 1);
    CHECK(done_longest >= 0.45);
    as_pgsql_release(pool);
}

static void test_timeouts(void)
{
    /* margins wide enough for valgrind */
    done_reset();
    as_pgsql_pool *pool = pool_new(NULL, 1, 0.5, 2);
    seen slow, waits, third, after;

    /* no answer in time: told, the connection closed and connected again */
    double t0 = now();
    CHECK_EQ(query(pool, "SELECT pg_sleep(2)", &slow), 0);
    wait_for(&slow.count, 1, 5);
    CHECK_EQ(slow.status, AS_PGSQL_TIMEOUT);
    CHECK(slow.at - t0 >= 0.45 && slow.at - t0 < 1.5);
    CHECK_EQ(query(pool, "SELECT 7", &after), 0);
    wait_for(&after.count, 1, 5);
    CHECK_EQ(after.status, AS_PGSQL_OK);
    CHECK(strcmp(after.value, "7") == 0);

    /* the time waited for a connection counts: sent after 0.3 s, with 0.2 s
     * left for a query of 0.3 */
    CHECK_EQ(query(pool, "SELECT pg_sleep(0.3)", &slow), 0);
    CHECK_EQ(query(pool, "SELECT pg_sleep(0.3)", &waits), 0);
    /* max_waiting is 2: the third is refused, and never called back */
    CHECK_EQ(query(pool, "SELECT 1", &third), -1);
    wait_for(&waits.count, 1, 5);
    CHECK_EQ(slow.status, AS_PGSQL_OK);
    CHECK_EQ(waits.status, AS_PGSQL_TIMEOUT);
    run_for(0.1);
    CHECK_EQ(third.count, 0);

    CHECK_EQ(told[AS_PGSQL_TIMEOUT], 2);
    CHECK(done_longest >= 0.45);
    as_pgsql_release(pool);
}

/* a transaction on an acquired connection */
typedef struct tx {
    as_pgsql_conn *conn;
    int acquired;
    seen step;
} tx;

static void on_acquired(as_pgsql_conn *conn, const char *error, void *privdata)
{
    tx *t = privdata;
    t->conn = conn;
    t->acquired++;
}

static void tx_query(tx *t, const char *sql)
{
    int before = t->step.count;
    CHECK_EQ(as_pgsql_conn_query(t->conn, sql, 0, NULL, on_reply, &t->step), 0);
    wait_for(&t->step.count, before + 1, 5);
    CHECK_EQ(t->step.status, AS_PGSQL_OK);
}

static void test_transactions(void)
{
    as_pgsql_pool *pool = pool_new(NULL, 1, 5, 0);
    seen s;
    CHECK_EQ(query(pool, "SET client_min_messages = warning", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(query(pool, "CREATE TABLE IF NOT EXISTS t_pgsql (k text PRIMARY KEY)", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(query(pool, "DELETE FROM t_pgsql", &s), 0);
    wait_for(&s.count, 1, 5);

    /* committed: there */
    tx t;
    memset(&t, 0, sizeof(t));
    CHECK_EQ(as_pgsql_acquire(pool, on_acquired, &t), 0);
    CHECK_EQ(t.acquired, 0);
    wait_for(&t.acquired, 1, 5);
    CHECK(t.conn != NULL);
    tx_query(&t, "BEGIN");
    tx_query(&t, "INSERT INTO t_pgsql VALUES ('kept')");

    /* the only connection is held: a query waits for it */
    seen other;
    CHECK_EQ(query(pool, "SELECT count(*) FROM t_pgsql", &other), 0);
    run_for(0.2);
    CHECK_EQ(other.count, 0);

    /* one query at a time on it */
    seen busy;
    memset(&busy, 0, sizeof(busy));
    CHECK_EQ(as_pgsql_conn_query(t.conn, "SELECT pg_sleep(0.1)", 0, NULL, on_reply, &busy), 0);
    CHECK_EQ(as_pgsql_conn_query(t.conn, "SELECT 1", 0, NULL, on_reply, &busy), -1);
    wait_for(&busy.count, 1, 5);
    tx_query(&t, "COMMIT");
    as_pgsql_conn_release(t.conn);
    wait_for(&other.count, 1, 5);
    CHECK(strcmp(other.value, "1") == 0);

    /* given back inside its transaction: closed, rolled back, never handed
     * on as it is */
    memset(&t, 0, sizeof(t));
    CHECK_EQ(as_pgsql_acquire(pool, on_acquired, &t), 0);
    wait_for(&t.acquired, 1, 5);
    tx_query(&t, "BEGIN");
    tx_query(&t, "SELECT pg_backend_pid()");
    char pid[64];
    snprintf(pid, sizeof(pid), "%s", t.step.value);
    tx_query(&t, "INSERT INTO t_pgsql VALUES ('dropped')");
    as_pgsql_conn_release(t.conn);
    /* the row is not there, and the backend of that connection is gone:
     * only it is looked at, not what else runs on the server. it ends a
     * moment after the client closed it, so it is asked again till then */
    const char *params[] = { pid };
    for (int i = 0; i < 50; ++i) {
        memset(&s, 0, sizeof(s));
        CHECK_EQ(as_pgsql_query(pool, "SELECT count(*) || '/' || (SELECT count(*) FROM pg_stat_activity WHERE pid = $1::int) FROM t_pgsql",
                    1, params, on_reply, &s), 0);
        wait_for(&s.count, 1, 5);
        CHECK_EQ(s.status, AS_PGSQL_OK);
        if (strcmp(s.value, "1/1") != 0)
            break;
        run_for(0.02);
    }
    CHECK(strcmp(s.value, "1/0") == 0);

    CHECK_EQ(query(pool, "DROP TABLE t_pgsql", &s), 0);
    wait_for(&s.count, 1, 5);
    as_pgsql_release(pool);
}

static void test_name_and_release(void)
{
    /* a host by name, looked up with nw_dns: the later host wins */
    as_pgsql_pool *pool = pool_new("host=localhost", 2, 5, 0);
    seen a;
    CHECK_EQ(query(pool, "SELECT 'by name'", &a), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_PGSQL_OK);

    /* released with one on a connection and one waiting for it: both told */
    seen running[2], waiting, acquire_seen;
    CHECK_EQ(query(pool, "SELECT pg_sleep(2)", &running[0]), 0);
    CHECK_EQ(query(pool, "SELECT pg_sleep(2)", &running[1]), 0);
    CHECK_EQ(query(pool, "SELECT 1", &waiting), 0);
    tx t;
    memset(&t, 0, sizeof(t));
    memset(&acquire_seen, 0, sizeof(acquire_seen));
    CHECK_EQ(as_pgsql_acquire(pool, on_acquired, &t), 0);
    run_for(0.2);
    as_pgsql_release(pool);
    CHECK_EQ(running[0].status, AS_PGSQL_SHUTDOWN);
    CHECK_EQ(running[1].status, AS_PGSQL_SHUTDOWN);
    CHECK_EQ(waiting.count, 1);
    CHECK_EQ(waiting.status, AS_PGSQL_SHUTDOWN);
    CHECK_EQ(t.acquired, 1);
    CHECK(t.conn == NULL);
}

static void test_no_server(void)
{
    /* nothing listens there: no connection comes up, queries are refused,
     * and what waited is told */
    as_pgsql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.conninfo = "host=127.0.0.1 port=1 connect_timeout=2";
    cfg.size = 1;
    cfg.on_done = on_done;
    cfg.on_error = on_error;
    done_reset();
    as_pgsql_pool *pool = as_pgsql_create(&cfg);
    CHECK(pool != NULL);
    seen a;
    CHECK_EQ(query(pool, "SELECT 1", &a), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_PGSQL_CONN_LOST);
    CHECK_EQ(query(pool, "SELECT 1", &a), -1);
    as_pgsql_stats st;
    as_pgsql_get_stats(pool, &st);
    CHECK(errors >= 1);
    CHECK_EQ(told[AS_PGSQL_CONN_LOST], 1);
    CHECK_EQ(st.up, 0u);
    as_pgsql_release(pool);
}

static void test_idle_loss(void)
{
    /* the server ends a connection that waits for work (an idle timeout, a
     * restart): it is told, and up again at once, not retry seconds later,
     * as it was up for longer than that (1 s) */
    done_reset();
    as_pgsql_pool *pool = pool_new(NULL, 1, 5, 0);
    seen a;
    CHECK_EQ(query(pool, "SELECT pg_backend_pid()", &a), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_PGSQL_OK);
    char pid[64];
    snprintf(pid, sizeof(pid), "%s", a.value);
    run_for(1.1);

    PGconn *admin = PQconnectdb(conninfo);
    CHECK(PQstatus(admin) == CONNECTION_OK);
    const char *params[] = { pid };
    PGresult *res = PQexecParams(admin, "SELECT pg_terminate_backend($1::int)", 1, NULL, params, NULL, NULL, 0);
    CHECK(PQresultStatus(res) == PGRES_TUPLES_OK);
    PQclear(res);
    PQfinish(admin);

    wait_for(&errors, 1, 2);
    CHECK_EQ(errors, 1);
    run_for(0.1);
    CHECK_EQ(query(pool, "SELECT pg_backend_pid()", &a), 0);
    wait_for(&a.count, 1, 5);
    CHECK_EQ(a.status, AS_PGSQL_OK);
    CHECK(strcmp(a.value, pid) != 0);
    CHECK_EQ(told[AS_PGSQL_CONN_LOST], 0);
    as_pgsql_release(pool);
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

    char info[128];
    snprintf(info, sizeof(info), "host=127.0.0.1 port=%d user=asnw dbname=asnw", ntohs(addr.sin_port));
    as_pgsql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.conninfo = info;
    cfg.size = 1;
    cfg.timeout = 0.5;
    cfg.retry = 5;
    cfg.on_done = on_done;
    cfg.on_error = on_error;
    done_reset();
    as_pgsql_pool *pool = as_pgsql_create(&cfg);
    CHECK(pool != NULL);
    double start = now();
    wait_for(&errors, 1, 3);
    CHECK_EQ(errors, 1);
    CHECK(now() - start < 1.5);
    as_pgsql_stats st;
    as_pgsql_get_stats(pool, &st);
    CHECK_EQ(st.up, 0u);
    as_pgsql_release(pool);
    close(fd);
}

/* a callback that gives a connection back, as the header allows: from
 * inside the release of the pool too */
typedef struct give_back {
    as_pgsql_conn *conn;
    int count;
    as_pgsql_status status;
} give_back;

static void on_give_back(as_pgsql_reply *r, void *privdata)
{
    give_back *g = privdata;
    g->count++;
    g->status = r->status;
    as_pgsql_conn_release(g->conn);
}

static void test_release_in_callback(void)
{
    done_reset();
    as_pgsql_pool *pool = pool_new(NULL, 2, 5, 0);
    tx busy, idle;
    memset(&busy, 0, sizeof(busy));
    memset(&idle, 0, sizeof(idle));
    CHECK_EQ(as_pgsql_acquire(pool, on_acquired, &busy), 0);
    CHECK_EQ(as_pgsql_acquire(pool, on_acquired, &idle), 0);
    wait_for(&busy.acquired, 1, 5);
    wait_for(&idle.acquired, 1, 5);
    tx_query(&idle, "BEGIN");
    /* held with a query on it, held and idle inside a transaction, and a
     * query that waits for one of them */
    give_back g1 = { busy.conn, 0, 0 }, g2 = { idle.conn, 0, 0 };
    CHECK_EQ(as_pgsql_conn_query(busy.conn, "SELECT pg_sleep(5)", 0, NULL, on_give_back, &g1), 0);
    CHECK_EQ(as_pgsql_query(pool, "SELECT 1", 0, NULL, on_give_back, &g2), 0);
    run_for(0.1);
    as_pgsql_release(pool);
    CHECK_EQ(g1.count, 1);
    CHECK_EQ(g1.status, AS_PGSQL_SHUTDOWN);
    CHECK_EQ(g2.count, 1);
    CHECK_EQ(g2.status, AS_PGSQL_SHUTDOWN);
}

static void test_transaction_on_pool(void)
{
    /* a BEGIN on the pool, not on an acquired connection: what follows on
     * that connection, from anyone, would be inside it. it is closed, and
     * said so */
    done_reset();
    as_pgsql_pool *pool = pool_new(NULL, 1, 5, 0);
    seen s;
    CHECK_EQ(query(pool, "SELECT pg_backend_pid()", &s), 0);
    wait_for(&s.count, 1, 5);
    char id[64];
    snprintf(id, sizeof(id), "%s", s.value);
    CHECK_EQ(query(pool, "BEGIN", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(s.status, AS_PGSQL_OK);
    CHECK_EQ(errors, 1);
    CHECK_EQ(query(pool, "SELECT pg_backend_pid()", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(s.status, AS_PGSQL_OK);
    CHECK(strcmp(s.value, id) != 0);
    as_pgsql_release(pool);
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
    char info[256];
    snprintf(info, sizeof(info), "host=%s port=%d user=asnw dbname=asnw", name, port);
    as_pgsql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.conninfo = info;
    cfg.size = 1;
    cfg.timeout = 2;
    cfg.retry = 5;
    cfg.on_done = on_done;
    cfg.on_error = on_error;
    done_reset();
    as_pgsql_pool *pool = as_pgsql_create(&cfg);
    CHECK(pool != NULL);
    CHECK(accepted(fd, 1));
    as_pgsql_release(pool);
    close(fd);
}

/* a statement that the server does, and then can't commit: a deferred
 * constraint, or a serialization failure. regression (fixed): it was told
 * as done */
static void test_commit_fails(void)
{
    done_reset();
    as_pgsql_pool *pool = pool_new(NULL, 1, 5, 0);
    seen s;
    const char *setup[] = {
        "DROP TABLE IF EXISTS t_pgsql_child",
        "DROP TABLE IF EXISTS t_pgsql_parent",
        "CREATE TABLE t_pgsql_parent (id int PRIMARY KEY)",
        "CREATE TABLE t_pgsql_child (id int, parent int REFERENCES t_pgsql_parent DEFERRABLE INITIALLY DEFERRED)",
        NULL,
    };
    for (const char **q = setup; *q; ++q) {
        CHECK_EQ(query(pool, *q, &s), 0);
        wait_for(&s.count, 1, 5);
        CHECK_EQ(s.status, AS_PGSQL_OK);
    }
    CHECK_EQ(query(pool, "INSERT INTO t_pgsql_child VALUES (1, 999)", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(s.status, AS_PGSQL_SQL_ERROR);
    CHECK(strcmp(s.sqlstate, "23503") == 0);
    CHECK_EQ(query(pool, "SELECT count(*) FROM t_pgsql_child", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(s.status, AS_PGSQL_OK);
    CHECK(strcmp(s.value, "0") == 0);
    CHECK_EQ(errors, 0);
    CHECK_EQ(query(pool, "DROP TABLE t_pgsql_child", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(query(pool, "DROP TABLE t_pgsql_parent", &s), 0);
    wait_for(&s.count, 1, 5);
    as_pgsql_release(pool);
}

/* a server that takes the login, and answers a query with what is no
 * message: libpq gives the connection up. told as lost, and connected again.
 * regression (fixed): the loop was given the socket that was gone, which
 * libev aborts for */
static int logins;

static int fake_decode(nw_ses *ses, void *data, size_t max)
{
    return max;
}

static void fake_recv(nw_ses *ses, void *data, size_t size)
{
    if (((char *)data)[0] == 0) {
        /* the startup: AuthenticationOk, ReadyForQuery */
        logins++;
        CHECK_EQ(nw_ses_send(ses, "R\0\0\0\x08\0\0\0\0Z\0\0\0\x05I", 15), 0);
        return;
    }
    char nonsense[100];
    memset(nonsense, '?', sizeof(nonsense));
    nw_ses_send(ses, nonsense, sizeof(nonsense));
}

static void test_nonsense(void)
{
    done_reset();
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = fake_decode;
    type.on_recv_pkg = fake_recv;
    nw_svr *svr = ut_svr("tcp@127.0.0.1:0", &type, 4096, NULL);
    char info[128];
    snprintf(info, sizeof(info), "host=127.0.0.1 port=%d user=nobody dbname=none sslmode=disable gssencmode=disable",
            ut_svr_port(svr, 0));
    as_pgsql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.conninfo = info;
    cfg.size = 1;
    cfg.retry = 0.1;
    cfg.on_error = on_error;
    as_pgsql_pool *pool = as_pgsql_create(&cfg);
    CHECK(pool != NULL);
    seen s;
    CHECK_EQ(query(pool, "SELECT 1", &s), 0);
    wait_for(&s.count, 1, 5);
    CHECK_EQ(s.count, 1);
    CHECK_EQ(s.status, AS_PGSQL_CONN_LOST);
    CHECK_EQ(errors, 1);
    wait_for(&logins, 2, 5);
    CHECK_EQ(logins, 2);
    as_pgsql_release(pool);
    nw_svr_release(svr);
}

/* a server that takes the login and hangs up at once, a proxy with nothing
 * behind it say: connected again retry seconds later. regression (fixed): at
 * once, thousands of times a second */
static void hang_up_recv(nw_ses *ses, void *data, size_t size)
{
    logins++;
    CHECK_EQ(nw_ses_send(ses, "R\0\0\0\x08\0\0\0\0Z\0\0\0\x05I", 15), 0);
    nw_svr_close(ses->svr, ses);
}

static void test_login_and_hang_up(void)
{
    done_reset();
    logins = 0;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = fake_decode;
    type.on_recv_pkg = hang_up_recv;
    nw_svr *svr = ut_svr("tcp@127.0.0.1:0", &type, 4096, NULL);
    char info[128];
    snprintf(info, sizeof(info), "host=127.0.0.1 port=%d user=nobody dbname=none sslmode=disable gssencmode=disable",
            ut_svr_port(svr, 0));
    as_pgsql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.conninfo = info;
    cfg.size = 1;
    cfg.retry = 0.3;
    cfg.on_error = on_error;
    as_pgsql_pool *pool = as_pgsql_create(&cfg);
    CHECK(pool != NULL);
    ut_run_for(1);
    fprintf(stderr, "a server that hangs up after the login: %d logins in 1 s, on_error %d times\n", logins, errors);
    CHECK(logins >= 2 && logins <= 4);
    CHECK(errors >= logins - 1 && errors <= logins);
    as_pgsql_release(pool);
    nw_svr_release(svr);
}

/* a name whose first two addresses fail at once: the third is tried right
 * after them, and on_error is told of none. regression (fixed): it was
 * tried retry seconds later */
static void test_many_addrs(void)
{
    int port_third;
    int fd = listen_on_third(&port_third);
    done_reset();
    char info[128];
    snprintf(info, sizeof(info), "host=many.test port=%d user=asnw dbname=asnw", port_third);
    as_pgsql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.conninfo = info;
    cfg.size = 1;
    cfg.timeout = 2;
    cfg.retry = 3;
    cfg.on_error = on_error;
    as_pgsql_pool *pool = as_pgsql_create(&cfg);
    CHECK(pool != NULL);
    CHECK(accepted(fd, 1));
    CHECK_EQ(errors, 0);
    as_pgsql_release(pool);
    close(fd);
}

/* the most parameters that the protocol can count, and one more: refused, on
 * the pool and on an acquired connection, whose transaction goes on.
 * regression (fixed): libpq refused it, which was taken for a connection that
 * broke: closed, and with it what others did on the pool */
static void test_many_params(void)
{
    enum { MOST = 65535 };
    done_reset();
    as_pgsql_pool *pool = pool_new(NULL, 1, 10, 0);
    const char **params = malloc((MOST + 1) * sizeof(char *));
    char *sql = malloc((MOST + 1) * 8 + 64), *p = sql;
    p += sprintf(p, "SELECT cardinality(ARRAY[");
    for (int i = 0; i <= MOST; ++i) {
        params[i] = "x";
        if (i < MOST)
            p += sprintf(p, "%s$%d", i ? "," : "", i + 1);
    }
    strcpy(p, "]::text[])");
    seen a;
    memset(&a, 0, sizeof(a));
    CHECK_EQ(as_pgsql_query(pool, sql, MOST + 1, params, on_reply, &a), -1);
    CHECK_EQ(as_pgsql_query(pool, sql, MOST, params, on_reply, &a), 0);
    wait_for(&a.count, 1, 10);
    CHECK_EQ(a.status, AS_PGSQL_OK);
    CHECK(strcmp(a.value, "65535") == 0);

    tx t;
    memset(&t, 0, sizeof(t));
    CHECK_EQ(as_pgsql_acquire(pool, on_acquired, &t), 0);
    wait_for(&t.acquired, 1, 5);
    tx_query(&t, "BEGIN");
    CHECK_EQ(as_pgsql_conn_query(t.conn, sql, MOST + 1, params, on_reply, &a), -1);
    tx_query(&t, "SELECT 1");
    CHECK(strcmp(t.step.value, "1") == 0);
    tx_query(&t, "COMMIT");
    as_pgsql_conn_release(t.conn);
    CHECK_EQ(errors, 0);
    as_pgsql_release(pool);
    free(sql);
    free(params);
}

/* a pool released by a timer, in the turn of the loop in which the kick of an
 * earlier query is due as well, after one more query. no server is needed.
 * regression (fixed): the kick was called on the pool that was gone, which
 * asan sees */
static void on_nobody(as_pgsql_reply *r, void *privdata)
{
    CHECK_EQ(r->status, AS_PGSQL_SHUTDOWN);
    (*(int *)privdata)++;
}

static int shut_down;

static void on_release_now(nw_timer *timer, void *privdata)
{
    as_pgsql_pool *pool = privdata;
    CHECK_EQ(as_pgsql_query(pool, "SELECT 1", 0, NULL, on_nobody, &shut_down), 0);
    as_pgsql_release(pool);
}

static void test_release_with_kick_due(void)
{
    as_pgsql_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    char info[128];
    snprintf(info, sizeof(info), "host=127.0.0.1 port=%d user=nobody", ut_free_port(SOCK_STREAM));
    cfg.conninfo = info;
    cfg.size = 1;
    as_pgsql_pool *pool = as_pgsql_create(&cfg);
    CHECK(pool != NULL);
    nw_timer timer;
    nw_timer_set(&timer, 0, false, on_release_now, pool);
    nw_timer_start(&timer);
    CHECK_EQ(as_pgsql_query(pool, "SELECT 1", 0, NULL, on_nobody, &shut_down), 0);
    ut_run_for(0.1);
    CHECK_EQ(shut_down, 2);
}

int main(void)
{
    nw_loop_init();
    test_release_with_kick_due();
    test_nonsense();
    test_login_and_hang_up();
    test_many_addrs();
    conninfo = getenv("ASNW_PGSQL_CONNINFO");
    if (conninfo == NULL || conninfo[0] == 0) {
        printf("skipped: ASNW_PGSQL_CONNINFO is not set\n");
        return 0;
    }
    test_queries();
    test_many_params();
    test_commit_fails();
    test_timeouts();
    test_transactions();
    test_name_and_release();
    test_no_server();
    test_two_addrs();
    test_release_in_callback();
    test_transaction_on_pool();
    test_idle_loss();
    test_connect_timeout();
    nw_loop_release();
    return 0;
}
