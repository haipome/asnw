/*
 * PostgreSQL client on the loop: queries with the asynchronous interface of
 * libpq, on a pool of connections, without threads.
 */

# ifndef _AS_PGSQL_H_
# define _AS_PGSQL_H_

# include <stdint.h>
# include <libpq-fe.h>

# include "nw_loop.h"
# include "nw_timer.h"
# include "nw_dns.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * a pool is a few connections to one server, each watched on the loop of
 * the thread that created the pool, where everything of it happens: the
 * queries are sent, the answers read and the callbacks called there. it is
 * not to be used from another thread; with a nw_hub, every worker creates a
 * pool of its own in on_thread_start.
 *
 *   as_pgsql_create       connects, in the background: queries may be given
 *                         at once and wait for a connection
 *   as_pgsql_query        a query on any free connection, or after the ones
 *                         that wait for one
 *   as_pgsql_acquire      a connection of its own, for a transaction: the
 *                         queries of a transaction must be on one connection
 *   as_pgsql_release      the end; every query not answered is told so
 *
 * a connection does one query at a time. a query string holds one statement
 * (PQsendQueryParams): BEGIN, the statements and COMMIT of a transaction are
 * as many queries, on a connection that was acquired. a query on the pool
 * that leaves its connection inside a transaction (a BEGIN there) is
 * answered, then the connection is closed and on_error told, so that
 * nobody else's query goes into that transaction.
 *
 * a connection that the server closes while nothing is on it is connected
 * again at once, if it was up for retry seconds or more; one that breaks
 * sooner, or otherwise, or does not come up within timeout, retry seconds
 * later, by itself. a query that was sent on it is told that the connection
 * was lost, and is not sent again: it may have been done or not, and to do
 * an update twice is worse than to say that it failed. the same holds for a
 * query that timed out, whose connection is closed, as the only way to stop
 * it that does not block: the server ends it when it sees that the client is
 * gone. a query that waits for a connection longer than timeout, and never
 * was sent, times out too.
 *
 * a host given by name is looked up with nw_dns on each connect, as libpq
 * would block the loop to do it, and given to libpq as hostaddr (host stays,
 * for the checks of TLS). a list of hosts (host=a,b) is not looked up: give
 * addresses there.
 * its addresses are tried in turn (an IPv6 one first, often, that the
 * server may not listen on), each within timeout, and on_error is told
 * only when the last fails.
 *
 * the callbacks may query, acquire and release a connection, but not release
 * the pool.
 */

typedef struct as_pgsql_pool as_pgsql_pool;
typedef struct as_pgsql_conn as_pgsql_conn;

typedef enum as_pgsql_status {
    /* res holds the result */
    AS_PGSQL_OK,
    /* the server refused the statement, or its commit: sqlstate says why
     * ("23505" for a unique key that is taken, "40001" for a serialization
     * failure, to be tried again ...), message in words. it was not done */
    AS_PGSQL_SQL_ERROR,
    /* the connection broke while the query was on it: done or not, nobody
     * knows */
    AS_PGSQL_CONN_LOST,
    /* no answer within timeout: if it was sent, done or not, nobody knows */
    AS_PGSQL_TIMEOUT,
    /* the pool is being released */
    AS_PGSQL_SHUTDOWN,
} as_pgsql_status;

typedef struct as_pgsql_reply {
    as_pgsql_status status;
    /* with AS_PGSQL_OK: the result, read it with libpq (PQntuples,
     * PQgetvalue ...). NULL otherwise */
    PGresult *res;
    /* with AS_PGSQL_SQL_ERROR: the five characters of the error, "" otherwise */
    const char *sqlstate;
    /* what went wrong, "" with AS_PGSQL_OK */
    const char *message;
} as_pgsql_reply;

/* the reply and all it points to are only valid during the call */
typedef void (*as_pgsql_callback)(as_pgsql_reply *reply, void *privdata);

/* conn is the connection, yours until as_pgsql_conn_release; or NULL, when
 * error says why there is none (timeout, shutdown) */
typedef void (*as_pgsql_acquire_callback)(as_pgsql_conn *conn, const char *error, void *privdata);

typedef struct as_pgsql_cfg {
    /* must: of the key=value form, "host=db.internal user=app dbname=app".
     * what libpq takes, a server setting too:
     * options='-c statement_timeout=5000' */
    const char *conninfo;
    /* connections, 0 for 4 */
    uint32_t size;
    /* queries and acquires that may wait for a connection, 0 for 10000.
     * beyond it as_pgsql_query and as_pgsql_acquire return -1 */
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
     * took from as_pgsql_query on (the wait for a connection included), its sql
     * and what went wrong ("" if nothing did): for the log of slow or failed
     * queries, or for counts of your own. called before the callback */
    void (*on_done)(as_pgsql_status status, double seconds, const char *sql, const char *message);
} as_pgsql_cfg;

/* how it stands now: counts over time are on_done's */
typedef struct as_pgsql_stats {
    uint32_t size;
    /* connected */
    uint32_t up;
    /* with a query on it */
    uint32_t busy;
    /* acquired */
    uint32_t held;
    uint32_t waiting;
} as_pgsql_stats;

/* a query or an acquire, inside the pool */
struct as_pgsql_request;

/* the fields are for reading only */
struct as_pgsql_conn {
    /* first: the watcher leads back to the connection */
    ev_io io;

    /* for the user */

    as_pgsql_pool *pool;
    int state;
    /* acquired; and, broken since, so that its transaction is gone */
    bool held;
    bool lost;

    /* the rest is internal, grouped by what it is for */

    PGconn *conn;
    double up_since;
    /* the timeout of the connect or of the query on it, or when to connect
     * again: one at a time */
    nw_timer timer;
    /* the query on it */
    struct {
        struct as_pgsql_request *request;
        /* the first result of the query */
        PGresult *result;
    } query;
    /* the lookup of the host, and the address it gave to connect to */
    struct {
        nw_dns_query *dns;
        /* the addresses of the last lookup, and the next to try: a connect
         * that fails goes on to the next address before it gives up */
        nw_addr *list;
        uint32_t count;
        uint32_t next;
        char hostaddr[INET6_ADDRSTRLEN];
    } addr;
};

/* the fields are for reading only */
struct as_pgsql_pool {
    /* for the user */

    as_pgsql_cfg cfg;

    /* the rest is internal, grouped by what it is for */

    struct ev_loop *loop;
    /* cfg.size of them */
    as_pgsql_conn *conns;
    /* as_pgsql_release is under way */
    bool releasing;
    /* what a connect passes to libpq */
    struct {
        /* the options of the conninfo that are set, as PQconnectStartParams
         * takes them, with room for hostaddr and the NULL at the end */
        PQconninfoOption *options;
        const char **keywords;
        const char **values;
        int count;
        /* the host to look up, NULL if there is none to look up */
        const char *host;
    } connect;
    /* the queries and acquires that wait for a connection, oldest first */
    struct {
        struct as_pgsql_request *head;
        struct as_pgsql_request *tail;
        uint32_t waiting;
    } queue;
    /* the timers of the pool */
    struct {
        /* times out what waited too long */
        nw_timer tick;
        /* hands what waits to the free connections, in the next turn of the
         * loop: a callback is never called from inside a call of the caller */
        nw_timer kick;
    } timer;
};

/* create the pool and start connecting. cfg is copied. return NULL if the
 * conninfo can't be parsed or memory runs out */
as_pgsql_pool *as_pgsql_create(as_pgsql_cfg *cfg);

/* send sql with its parameters ($1 ...; text, NULL for NULL; all copied) on
 * a free connection, or when one is free. callback is called once, on this
 * thread, never inside this call. return 0, or -1 if too many wait, no
 * connection is up and none is coming up, or nparams is over 65535, the most
 * that PostgreSQL takes (a big INSERT goes in several): callback is then not
 * called */
int as_pgsql_query(as_pgsql_pool *pool, const char *sql, int nparams, const char *const *params,
        as_pgsql_callback callback, void *privdata);

/* get a connection of its own, for the queries of a transaction. callback
 * is called once with it, or with NULL after timeout. return 0, or -1 as
 * as_pgsql_query */
int as_pgsql_acquire(as_pgsql_pool *pool, as_pgsql_acquire_callback callback, void *privdata);

/* a query on an acquired connection, one at a time: return -1 while one is
 * on it, with nparams over 65535, or once the connection broke (its
 * transaction is gone: release it). the callback as with as_pgsql_query */
int as_pgsql_conn_query(as_pgsql_conn *conn, const char *sql, int nparams, const char *const *params,
        as_pgsql_callback callback, void *privdata);

/* give an acquired connection back. one that is not out of its transaction
 * (no COMMIT or ROLLBACK, or a query still on it) is closed and connected
 * again, never handed to someone else as it is: what it began is rolled
 * back by the server. a query still on it is told AS_PGSQL_CONN_LOST, from
 * inside this call: the one case where a callback is */
void as_pgsql_conn_release(as_pgsql_conn *conn);

void as_pgsql_get_stats(as_pgsql_pool *pool, as_pgsql_stats *stats);

/* close the connections and free the pool. every query and acquire not
 * answered yet is, with AS_PGSQL_SHUTDOWN or NULL. not from a callback of the
 * pool. the connections acquired end with it: don't use or release them
 * afterwards */
void as_pgsql_release(as_pgsql_pool *pool);

# ifdef __cplusplus
}
# endif

# endif
