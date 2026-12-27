/*
 * MySQL / MariaDB client on the loop: queries with the non-blocking interface
 * of MariaDB Connector/C, on a pool of connections, without threads.
 */

# ifndef _AS_MYSQL_H_
# define _AS_MYSQL_H_

# include <stdint.h>
# include <mysql.h>

# include "nw_loop.h"
# include "nw_timer.h"
# include "nw_dns.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * as clients/as_pgsql.h, for MySQL and MariaDB servers, with the client library
 * of MariaDB (libmariadb, "Connector/C"), whose calls have a form that does
 * not block (mysql_real_query_start / _cont ...). a pool is a few
 * connections to one server, all of it on the loop of the thread that
 * created it; with a nw_hub, a pool on every worker.
 *
 *   as_mysql_create       connects, in the background
 *   as_mysql_query        a query on any free connection, or after the ones
 *                         that wait
 *   as_mysql_acquire      a connection of its own, for a transaction
 *   as_mysql_release      the end; every query not answered is told so
 *
 * parameters: the text protocol of MySQL has none, so a ? of the query
 * (not one inside quotes or a comment) is replaced, when it is sent, by its
 * parameter, escaped for the connection (mysql_real_escape_string) and
 * quoted, or by NULL. the server compares a quoted number with a number as
 * a number: WHERE id = ? works with "7". with parameters, a comment that the
 * server may run must hold no quote, no ? and no comment: what is a string
 * depends on the version of the server then, and the query is refused.
 *
 * a query string holds one statement. its result is read whole
 * (mysql_store_result) and handed to the callback; the further results of a
 * CALL are read and dropped. a transaction goes on a connection that was
 * acquired: a query on the pool that leaves its connection inside one (a
 * BEGIN, autocommit = 0, or a CALL whose procedure began one and failed) is
 * answered, then the connection is closed and on_error told, so that nobody
 * else's query goes into it.
 *
 * the rest is as with as_pgsql: a connection that breaks is connected again by
 * itself, retry seconds later; a query that was on it, or that timed out,
 * is told so and not sent again, as nobody knows whether it was done; a
 * query that timed out closes its connection, the way to stop it that does
 * not block; the time waited for a connection counts. the server closes a
 * connection left idle for long (wait_timeout): that is seen on the idle
 * connection, which is connected again at once, if it was up for retry
 * seconds or more.
 *
 * a host given by name is looked up with nw_dns on each connect, as the
 * client library would block the loop to do it. "localhost" is not: for
 * MySQL it is the unix socket.
 * its addresses are tried in turn (an IPv6 one first, often, that the
 * server may not listen on), each within timeout, and on_error is told
 * only when the last fails.
 *
 * the callbacks may query, acquire and release a connection, but not release
 * the pool.
 */

typedef struct as_mysql_pool as_mysql_pool;
typedef struct as_mysql_conn as_mysql_conn;

typedef enum as_mysql_status {
    /* done: res, affected_rows, insert_id */
    AS_MYSQL_OK,
    /* the server refused the statement: error (1062 for a duplicate key
     * ...), sqlstate, message. it was not done */
    AS_MYSQL_SQL_ERROR,
    /* the connection broke while the query was on it: done or not, nobody
     * knows */
    AS_MYSQL_CONN_LOST,
    /* no answer within timeout: if it was sent, done or not, nobody knows */
    AS_MYSQL_TIMEOUT,
    /* the pool is being released */
    AS_MYSQL_SHUTDOWN,
} as_mysql_status;

typedef struct as_mysql_reply {
    as_mysql_status status;
    /* with AS_MYSQL_OK and a statement that gives rows: the rows, read with
     * mysql_fetch_row, mysql_num_rows ... NULL otherwise */
    MYSQL_RES *res;
    /* with AS_MYSQL_OK: rows changed, and the id given by AUTO_INCREMENT */
    uint64_t affected_rows;
    uint64_t insert_id;
    /* with AS_MYSQL_SQL_ERROR: the number of the error, its five characters;
     * 0 and "" otherwise */
    unsigned int error;
    const char *sqlstate;
    /* what went wrong, "" with AS_MYSQL_OK */
    const char *message;
} as_mysql_reply;

/* the reply and all it points to are only valid during the call */
typedef void (*as_mysql_callback)(as_mysql_reply *reply, void *privdata);

/* conn is the connection, yours until as_mysql_conn_release; or NULL, when
 * error says why there is none (timeout, shutdown) */
typedef void (*as_mysql_acquire_callback)(as_mysql_conn *conn, const char *error, void *privdata);

typedef struct as_mysql_cfg {
    /* must: a name, an address, or "localhost" for the unix socket */
    const char *host;
    /* 0 for 3306 */
    unsigned int port;
    const char *user;
    const char *password;
    /* optional */
    const char *database;
    /* optional, with "localhost": the path of the socket */
    const char *unix_socket;
    /* of the connection, NULL for utf8mb4 */
    const char *charset;
    /* connections, 0 for 4 */
    uint32_t size;
    /* queries and acquires that may wait for a connection, 0 for 10000 */
    uint32_t max_waiting;
    /* seconds a query may take, waiting for a connection included, an
     * acquire may wait, and a connect may take. 0 for 10 */
    double timeout;
    /* seconds before a connection that broke, or never came up, is tried
     * again. 0 for 1 */
    double retry;
    /* optional: a connect that failed, a connection that broke, for the log */
    void (*on_error)(const char *message);
    /* optional: every query when it ends, with its status, the seconds it
     * took from as_mysql_query on (the wait for a connection included), its sql
     * and what went wrong ("" if nothing did): for the log of slow or failed
     * queries, or for counts of your own. called before the callback */
    void (*on_done)(as_mysql_status status, double seconds, const char *sql, const char *message);
} as_mysql_cfg;

/* how it stands now: counts over time are on_done's */
typedef struct as_mysql_stats {
    uint32_t size;
    uint32_t up;
    uint32_t busy;
    uint32_t held;
    uint32_t waiting;
} as_mysql_stats;

/* a query or an acquire, inside the pool */
struct as_mysql_request;

/* the fields are for reading only */
struct as_mysql_conn {
    /* first: the watcher leads back to the connection */
    ev_io io;

    /* for the user */

    as_mysql_pool *pool;
    int state;
    /* acquired; and, broken since, so that its transaction is gone */
    bool held;
    bool lost;

    /* the rest is internal, grouped by what it is for */

    MYSQL *mysql;
    double up_since;
    /* the last statement failed, and may have left a transaction open */
    bool unsure;
    /* the timeout of the query on it or of the connect, or when to connect
     * again */
    nw_timer timer;
    /* the query on it */
    struct {
        struct as_mysql_request *request;
        /* what the client library is in the middle of */
        int op;
        /* the query as sent, its ? replaced */
        char *text;
        /* the first result */
        MYSQL_RES *res;
        uint64_t affected_rows;
        uint64_t insert_id;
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
struct as_mysql_pool {
    /* for the user */

    as_mysql_cfg cfg;

    /* the rest is internal, grouped by what it is for */

    struct ev_loop *loop;
    /* cfg.size of them */
    as_mysql_conn *conns;
    /* as_mysql_release is under way */
    bool releasing;
    /* what a connect passes to the client library: cfg, its strings copied */
    struct {
        /* cfg.host is a name to look up, not an address or "localhost" */
        bool lookup;
    } connect;
    /* the queries and acquires that wait for a connection, oldest first */
    struct {
        struct as_mysql_request *head;
        struct as_mysql_request *tail;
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

/* create the pool and start connecting. cfg and its strings are copied.
 * return NULL if host or user is missing, or memory runs out */
as_mysql_pool *as_mysql_create(as_mysql_cfg *cfg);

/* send sql, its ? replaced by params (text, NULL for NULL), on a free
 * connection, or when one is free. callback is called once, on this thread,
 * never inside this call. return 0, or -1 if the number of ? is not
 * nparams or can't be told (a comment that the server may run, see above),
 * too many wait, or no connection is up and none is coming up: callback is
 * then not called */
int as_mysql_query(as_mysql_pool *pool, const char *sql, int nparams, const char *const *params,
        as_mysql_callback callback, void *privdata);

/* get a connection of its own, for the queries of a transaction. callback
 * is called once with it, or with NULL after timeout. return 0, or -1 as
 * as_mysql_query */
int as_mysql_acquire(as_mysql_pool *pool, as_mysql_acquire_callback callback, void *privdata);

/* a query on an acquired connection, one at a time: return -1 while one is
 * on it, or once the connection broke (its transaction is gone: release
 * it) */
int as_mysql_conn_query(as_mysql_conn *conn, const char *sql, int nparams, const char *const *params,
        as_mysql_callback callback, void *privdata);

/* give an acquired connection back. one still inside its transaction (or
 * with autocommit off), or with a query on it, is closed and connected again, never handed on as it
 * is: what it began is rolled back by the server. a query still on it is
 * told AS_MYSQL_CONN_LOST, from inside this call: the one case where a
 * callback is */
void as_mysql_conn_release(as_mysql_conn *conn);

void as_mysql_get_stats(as_mysql_pool *pool, as_mysql_stats *stats);

/* close the connections and free the pool. every query and acquire not
 * answered yet is, with AS_MYSQL_SHUTDOWN or NULL. not from a callback of the
 * pool. the connections acquired end with it */
void as_mysql_release(as_mysql_pool *pool);

# ifdef __cplusplus
}
# endif

# endif
