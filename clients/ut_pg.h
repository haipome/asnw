/*
 * PostgreSQL client on the loop: queries with the asynchronous interface of
 * libpq, on a pool of connections, without threads.
 */

# ifndef _UT_PG_H_
# define _UT_PG_H_

# include <stdint.h>
# include <libpq-fe.h>

# include "nw_loop.h"
# include "nw_timer.h"
# include "nw_dns.h"

/*
 * a pool is a few connections to one server, each watched on the loop of
 * the thread that created the pool, where everything of it happens: the
 * queries are sent, the answers read and the callbacks called there. it is
 * not to be used from another thread; with a nw_hub, every worker creates a
 * pool of its own in on_thread_start.
 *
 *   ut_pg_create          connects, in the background: queries may be given
 *                         at once and wait for a connection
 *   ut_pg_query           a query on any free connection, or after the ones
 *                         that wait for one
 *   ut_pg_acquire         a connection of its own, for a transaction: the
 *                         queries of a transaction must be on one connection
 *   ut_pg_release         the end; every query not answered is told so
 *
 * a connection does one query at a time. a query string holds one statement
 * (PQsendQueryParams): BEGIN, the statements and COMMIT of a transaction are
 * as many queries, on a connection that was acquired.
 *
 * a connection that the server closes while nothing is on it is connected
 * again at once; one that breaks otherwise, or does not come up within
 * timeout, retry seconds later, by itself. a query that was sent on it is told that the connection was lost,
 * and is not sent again: it may have been done or not, and to do an update
 * twice is worse than to say that it failed. the same holds for a query that
 * timed out, whose connection is closed, as the only way to stop it that does
 * not block: the server ends it when it sees that the client is gone. a query
 * that waits for a connection longer than timeout, and never was sent, times
 * out too.
 *
 * a host given by name is looked up with nw_dns on each connect, as libpq
 * would block the loop to do it, and given to libpq as hostaddr (host stays,
 * for the checks of TLS). a list of hosts (host=a,b) is not looked up: give
 * addresses there.
 *
 * the callbacks may query, acquire and release a connection, but not release
 * the pool.
 */

typedef struct ut_pg_pool ut_pg_pool;
typedef struct ut_pg_conn ut_pg_conn;

typedef enum ut_pg_status {
    /* res holds the result */
    UT_PG_OK,
    /* the server refused the statement: sqlstate says why ("23505" for a
     * unique key that is taken ...), message in words. it was not done */
    UT_PG_SQL_ERROR,
    /* the connection broke while the query was on it: done or not, nobody
     * knows */
    UT_PG_CONN_LOST,
    /* no answer within timeout: if it was sent, done or not, nobody knows */
    UT_PG_TIMEOUT,
    /* the pool is being released */
    UT_PG_SHUTDOWN,
} ut_pg_status;

typedef struct ut_pg_reply {
    ut_pg_status status;
    /* with UT_PG_OK: the result, read it with libpq (PQntuples,
     * PQgetvalue ...). NULL otherwise */
    PGresult *res;
    /* with UT_PG_SQL_ERROR: the five characters of the error, "" otherwise */
    const char *sqlstate;
    /* what went wrong, "" with UT_PG_OK */
    const char *message;
} ut_pg_reply;

/* the reply and all it points to are only valid during the call */
typedef void (*ut_pg_callback)(ut_pg_reply *reply, void *privdata);

/* conn is the connection, yours until ut_pg_conn_release; or NULL, when
 * error says why there is none (timeout, shutdown) */
typedef void (*ut_pg_acquire_callback)(ut_pg_conn *conn, const char *error, void *privdata);

typedef struct ut_pg_cfg {
    /* must: of the key=value form, "host=db.internal user=app dbname=app".
     * what libpq takes, a server setting too:
     * options='-c statement_timeout=5000' */
    const char *conninfo;
    /* connections, 0 for 4 */
    uint32_t size;
    /* queries and acquires that may wait for a connection, 0 for 10000.
     * beyond it ut_pg_query and ut_pg_acquire return -1 */
    uint32_t max_waiting;
    /* seconds a query may take, waiting for a connection included, an
     * acquire may wait, and a connect may take. 0 for 10 */
    double timeout;
    /* seconds before a connection that broke, or never came up, is tried
     * again. 0 for 1 */
    double retry;
    /* optional: a connect that failed, a connection that broke, for the log.
     * nothing is printed otherwise */
    void (*on_error)(const char *message);
    /* optional: every query when it ends, with its status, the seconds it
     * took from ut_pg_query on (the wait for a connection included), its sql
     * and what went wrong ("" if nothing did): for the log of slow or failed
     * queries, or for counts of your own. called before the callback */
    void (*on_done)(ut_pg_status status, double seconds, const char *sql, const char *message);
} ut_pg_cfg;

/* how it stands now: counts over time are on_done's */
typedef struct ut_pg_stats {
    uint32_t size;
    /* connected */
    uint32_t up;
    /* with a query on it */
    uint32_t busy;
    /* acquired */
    uint32_t held;
    uint32_t waiting;
} ut_pg_stats;

/* a query or an acquire, inside the pool */
struct ut_pg_request;

/* the fields are for reading only */
struct ut_pg_conn {
    /* first: the watcher leads back to the connection */
    ev_io io;
    ut_pg_pool *pool;
    PGconn *conn;
    int state;
    struct ut_pg_request *query;
    /* the first result of the query */
    PGresult *result;
    /* the timeout of the connect or of the query on it, or when to connect
     * again: one at a time */
    nw_timer timer;
    nw_dns_query *dns;
    /* acquired; and, broken since, so that its transaction is gone */
    bool held;
    bool lost;
    char hostaddr[INET6_ADDRSTRLEN];
};

struct ut_pg_pool {
    struct ev_loop *loop;
    ut_pg_cfg cfg;
    /* the options of the conninfo that are set, as PQconnectStartParams
     * takes them, with room for hostaddr and the NULL at the end */
    PQconninfoOption *options;
    const char **keywords;
    const char **values;
    int count;
    /* the host to look up, NULL if there is none to look up */
    const char *host;
    ut_pg_conn *conns;
    struct ut_pg_request *head;
    struct ut_pg_request *tail;
    uint32_t waiting;
    nw_timer tick;
    /* hands what waits to the free connections, in the next turn of the
     * loop: a callback is never called from inside a call of the caller */
    nw_timer kick;
    bool releasing;
};

/* create the pool and start connecting. cfg is copied. return NULL if the
 * conninfo can't be parsed or memory runs out */
ut_pg_pool *ut_pg_create(ut_pg_cfg *cfg);

/* send sql with its parameters ($1 ...; text, NULL for NULL; all copied) on
 * a free connection, or when one is free. callback is called once, on this
 * thread, never inside this call. return 0, or -1 if too many wait, or no
 * connection is up and none is coming up: callback is then not called */
int ut_pg_query(ut_pg_pool *pool, const char *sql, int nparams, const char *const *params,
        ut_pg_callback callback, void *privdata);

/* get a connection of its own, for the queries of a transaction. callback
 * is called once with it, or with NULL after timeout. return 0, or -1 as
 * ut_pg_query */
int ut_pg_acquire(ut_pg_pool *pool, ut_pg_acquire_callback callback, void *privdata);

/* a query on an acquired connection, one at a time: return -1 while one is
 * on it, or once the connection broke (its transaction is gone: release
 * it). the callback as with ut_pg_query */
int ut_pg_conn_query(ut_pg_conn *conn, const char *sql, int nparams, const char *const *params,
        ut_pg_callback callback, void *privdata);

/* give an acquired connection back. one that is not out of its transaction
 * (no COMMIT or ROLLBACK, or a query still on it) is closed and connected
 * again, never handed to someone else as it is: what it began is rolled
 * back by the server. a query still on it is told UT_PG_CONN_LOST, from
 * inside this call: the one case where a callback is */
void ut_pg_conn_release(ut_pg_conn *conn);

void ut_pg_get_stats(ut_pg_pool *pool, ut_pg_stats *stats);

/* close the connections and free the pool. every query and acquire not
 * answered yet is, with UT_PG_SHUTDOWN or NULL. not from a callback of the
 * pool. the connections acquired end with it: don't use or release them
 * afterwards */
void ut_pg_release(ut_pg_pool *pool);

# endif
