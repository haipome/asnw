/*
 * Redis client on the loop: commands with the asynchronous interface of
 * hiredis, pipelined on a few connections, without threads.
 */

# ifndef _AS_REDIS_H_
# define _AS_REDIS_H_

# include <stdint.h>
# include <stdbool.h>
# include <arpa/inet.h>
# include <hiredis/hiredis.h>
# include <hiredis/async.h>

# include "nw_loop.h"
# include "nw_timer.h"
# include "nw_dns.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * a pool is a few connections to one server, each watched on the loop of
 * the thread that created the pool, where everything of it happens: the
 * commands are sent, the answers read and the callbacks called there. it is
 * not to be used from another thread; with a nw_hub, every worker creates a
 * pool of its own in on_thread_start.
 *
 *   as_redis_create       connects, in the background: commands may be
 *                         given at once and wait for a connection
 *   as_redis_command      a command, on the connection with the fewest
 *                         commands on it
 *   as_redis_batch_send   a few commands, one after the other on one
 *                         connection, with one callback for all: MULTI ...
 *                         EXEC is a transaction this way
 *   as_redis_release      the end; every command not answered is told so
 *
 * a connection takes many commands at a time, as Redis answers them in the
 * order they came (pipelining): so a few connections are enough, and a slow
 * command (a big KEYS, a BLPOP that waits) holds up the ones behind it on
 * its connection. commands given one after the other may go on two
 * connections, and be done in the other order: to have one done after
 * another, wait for its answer, or send both in a batch.
 *
 * a connection that the server closes is connected again at once, if it
 * was up for retry seconds or more; one that breaks sooner, or does not
 * come up within timeout (AUTH and SELECT included), retry seconds later.
 * a command that was sent on it is told that the connection was lost, and
 * is not sent again: it may have been done or not, and to do an INCR twice
 * is worse than to say that it failed. a command not answered within
 * timeout closes its connection, as the only way to stop waiting for it:
 * the ones behind it on that connection are told that it was lost. a
 * command that waits for a connection longer than timeout, and never was
 * sent, times out too.
 *
 * SIGPIPE: hiredis writes to its socket with send(2) and no MSG_NOSIGNAL,
 * so a write to a connection that the server closed raises SIGPIPE, which
 * ends the process by default. hiredis gives up a connection at its first
 * error, so that it takes a write after another that failed, which was not
 * seen in a test; but a program that uses as_redis ignores SIGPIPE
 * (signal(SIGPIPE, SIG_IGN) at the start) to be sure. asnw itself and the
 * other clients (libpq, MariaDB Connector/C, libcurl, librdkafka) send with
 * MSG_NOSIGNAL or the like.
 *
 * what changes the connection itself is refused, as it is shared:
 * SUBSCRIBE and the like, MONITOR, SELECT (give db), AUTH and HELLO (give
 * user and password), WATCH, QUIT, RESET, READONLY; CLIENT but for ID,
 * INFO, LIST, KILL, GETNAME, PAUSE, UNPAUSE, UNBLOCK, GETREDIR,
 * TRACKINGINFO and HELP (CLIENT REPLY OFF would leave the answers of all
 * that follows to the wrong callers); MULTI, EXEC and DISCARD only in
 * a batch, a MULTI ended by its EXEC or DISCARD there. for what WATCH is
 * for, read and write in one EVAL.
 *
 * a host given by name is looked up with nw_dns on each connect, as hiredis
 * would block the loop to do it. a host that starts with '/' is a unix
 * socket.
 * its addresses are tried in turn (an IPv6 one first, often, that the
 * server may not listen on), each within timeout, and on_error is told
 * only when the last fails.
 *
 * the callbacks may give commands, but not release the pool.
 */

typedef struct as_redis_pool as_redis_pool;
typedef struct as_redis_conn as_redis_conn;

typedef enum as_redis_status {
    /* the server answered, and no answer is an error */
    AS_REDIS_OK,
    /* the server answered, and an answer is an error (-ERR, -WRONGTYPE
     * ...): message says the first. the answers are there all the same. in a
     * transaction it may be one in the array of EXEC: redis undoes nothing,
     * the other commands of it were done */
    AS_REDIS_ERROR,
    /* the connection broke while the command was on it: done or not,
     * nobody knows */
    AS_REDIS_CONN_LOST,
    /* no answer within timeout: if it was sent, done or not, nobody knows */
    AS_REDIS_TIMEOUT,
    /* the pool is being released */
    AS_REDIS_SHUTDOWN,
} as_redis_status;

typedef struct as_redis_reply {
    as_redis_status status;
    /* with AS_REDIS_OK and AS_REDIS_ERROR: the answer of the command, or of
     * the last command of a batch (EXEC, in a transaction). NULL otherwise */
    redisReply *reply;
    /* the answers of all the commands, count of them; 1 for a command */
    redisReply **replies;
    uint32_t count;
    /* what went wrong, "" with AS_REDIS_OK */
    const char *message;
} as_redis_reply;

/* the reply and all it points to are only valid during the call */
typedef void (*as_redis_callback)(as_redis_reply *reply, void *privdata);

typedef struct as_redis_cfg {
    /* must: a name, an address, or the path of a unix socket */
    const char *host;
    /* 0 for 6379 */
    int port;
    /* optional: AUTH password, or AUTH user password with user too */
    const char *user;
    const char *password;
    /* SELECT db, if not 0 */
    int db;
    /* connections, 0 for 2 */
    uint32_t size;
    /* commands not answered yet, waiting or sent, 0 for 100000. beyond it
     * as_redis_command and as_redis_batch_send return -1 */
    uint32_t max_pending;
    /* seconds a command may take, waiting for a connection included, and a
     * connect may take. 0 for 5 */
    double timeout;
    /* seconds before a connection that broke, or never came up, is tried
     * again. 0 for 1 */
    double retry;
    /* optional: a connect that failed, a connection that broke, for the log.
     * nothing is printed otherwise */
    void (*on_error)(const char *message);
    /* optional: every command or batch when it ends, with its status, the
     * seconds it took from as_redis_command on (the wait for a connection
     * included), the command in words (cut short, "; " between the commands
     * of a batch) and what went wrong ("" if nothing did): for the log of
     * slow or failed commands, or for counts of your own. called before the
     * callback */
    void (*on_done)(as_redis_status status, double seconds, const char *command, const char *message);
} as_redis_cfg;

/* how it stands now: counts over time are on_done's */
typedef struct as_redis_stats {
    uint32_t size;
    /* connected */
    uint32_t up;
    /* commands and batches sent, not answered yet */
    uint32_t sent;
    /* not sent yet */
    uint32_t waiting;
} as_redis_stats;

/* a few commands, to send on one connection: the fields are for reading
 * only */
typedef struct as_redis_batch {
    /* in the form of the protocol, as redisFormatCommand makes them */
    char **cmds;
    size_t *lens;
    uint32_t count;
    uint32_t cap;
    /* an add failed: the batch is not sent */
    bool bad;
} as_redis_batch;

/* a command or a batch, inside the pool */
struct as_redis_request;

/* the fields are for reading only */
struct as_redis_conn {
    /* for the user */

    as_redis_pool *pool;
    int state;

    /* the rest is internal, grouped by what it is for */

    /* NULL while it is not connected */
    redisAsyncContext *ac;
    /* the timeout of the connect, or when to connect again */
    nw_timer timer;
    /* how it came up, and why it went down */
    struct {
        /* nw_loop_monotonic() when it came up */
        double up_since;
        /* answers of AUTH and SELECT still to come, -1 once one was an error */
        int hello;
        /* why it was closed, for what was on it; or why AUTH or SELECT failed */
        char why[256];
    } life;
    /* what was sent on it, oldest first: answered in that order */
    struct {
        struct as_redis_request *head;
        struct as_redis_request *tail;
        uint32_t count;
    } sent;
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

struct as_redis_pool {
    /* for the user */
    /* with the defaults filled in, its strings NULL: see connect */
    as_redis_cfg cfg;
    /* cfg.size of them */
    as_redis_conn *conns;

    /* the rest is internal, grouped by what it is for */
    struct ev_loop *loop;
    /* where the connections go, and as whom */
    struct {
        /* copies of the strings of cfg */
        char *host;
        char *user;
        char *password;
        /* host is a name to look up */
        bool lookup;
    } connect;
    /* the requests that wait for a connection, oldest first; and the count
     * of all not answered yet */
    struct {
        struct as_redis_request *head;
        struct as_redis_request *tail;
        uint32_t waiting;
        /* waiting and sent */
        uint32_t pending;
    } queue;
    /* the timers of the pool */
    struct {
        /* what waited too long, every tick */
        nw_timer tick;
        /* hands what waits to the connections, in the next turn of the loop:
         * a callback is never called from inside a call of the caller */
        nw_timer kick;
    } timer;
    bool releasing;
};

/* create the pool and start connecting. cfg is copied, its strings too.
 * return NULL without a host, or if memory runs out */
as_redis_pool *as_redis_create(as_redis_cfg *cfg);

/* send a command, in the format of redisCommand: "SET %s %b", key, value,
 * len. callback is called once, on this thread, never inside this call.
 * return 0, or -1 if the command is refused (see above) or can't be made,
 * too many are pending, or no connection is up and none is coming up:
 * callback is then not called */
int as_redis_command(as_redis_pool *pool, as_redis_callback callback, void *privdata, const char *format, ...);

/* the same, with the arguments given one by one: argvlen NULL for strings
 * that end with 0 */
int as_redis_command_argv(as_redis_pool *pool, as_redis_callback callback, void *privdata,
        int argc, const char **argv, const size_t *argvlen);

/* NULL if memory runs out */
as_redis_batch *as_redis_batch_new(void);

/* add a command, as as_redis_command and as_redis_command_argv take it.
 * return 0, or -1 if it can't be made: the batch is then bad, and won't be
 * sent */
int as_redis_batch_add(as_redis_batch *batch, const char *format, ...);
int as_redis_batch_add_argv(as_redis_batch *batch, int argc, const char **argv, const size_t *argvlen);

/* send the commands of batch, one after the other on one connection; the
 * callback once, with all the answers. the batch is freed, sent or not.
 * return 0, or -1 as as_redis_command, or if the batch is empty or bad */
int as_redis_batch_send(as_redis_pool *pool, as_redis_batch *batch, as_redis_callback callback, void *privdata);

/* free a batch that will not be sent */
void as_redis_batch_free(as_redis_batch *batch);

void as_redis_get_stats(as_redis_pool *pool, as_redis_stats *stats);

/* close the connections and free the pool. every command not answered yet
 * is, with AS_REDIS_SHUTDOWN. not from a callback of the pool */
void as_redis_release(as_redis_pool *pool);

# ifdef __cplusplus
}
# endif

# endif

