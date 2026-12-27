/*
 * A server that spreads its connections over several threads.
 */

# ifndef _NW_HUB_H_
# define _NW_HUB_H_

# include <stdint.h>
# include <pthread.h>

# include "nw_svr.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * nw_hub is a nw_svr on several threads. one thread, the one that creates
 * the hub, accepts the connections and deals them out in turn to a number
 * of worker threads. each worker has an event loop and a nw_svr of its
 * own, and a connection stays with the worker it was given to for all its
 * life.
 *
 *   hub thread     accepts, runs nw_loop_run like any asnw program
 *   worker 0       nw_svr: connections 0, n, 2n ...
 *   worker 1       nw_svr: connections 1, n + 1 ...
 *   ...
 *
 * you write the same callbacks as for a nw_svr. they are called on the
 * worker thread of the connection, and inside them everything works as in
 * a single threaded server: ses->svr is the nw_svr of that worker (the
 * privdata of every nw_svr of a hub is the one given to nw_hub_create,
 * unless a layer creates them itself with on_svr_create: see nw_ws_svr.h and
 * nw_http_svr.h for theirs), and every nw_svr function can be used on it and
 * on the connections of the same worker (nw_ses_send, nw_svr_close,
 * nw_svr_shutdown, the timeouts, the iterator ...). there are no locks to
 * take.
 *
 * what is new is that connections on different workers cannot touch each
 * other directly, and that your own data, if several connections share
 * it, is now reached from several threads at once: guard it yourself, or
 * keep it per thread (see on_thread_start).
 *
 * to reach a connection from another thread - another worker, the hub
 * thread, a thread of your own - there is its id and the functions below:
 * nw_hub_send, nw_hub_close, nw_hub_shutdown, nw_hub_broadcast, and the
 * _raw forms of send and broadcast. they may be called from any thread.
 * on the worker that owns the connection they act at once; from elsewhere
 * the request is queued for that worker (the data is copied) and carried
 * out a moment later.
 *
 * nw_hub_post, also for any thread, hands data to every worker rather than
 * to every connection: on_post is called once on each worker, which then
 * picks the connections that want it. it is for a message that goes to
 * some connections only (those that subscribed to it): each worker keeps
 * an index of its own connections, which only its own thread touches.
 *
 * the hub thread has none of the connections. to learn something about
 * them (how many, who, what they have done) it asks the workers:
 * nw_hub_run has a function of yours run on every one of them, and then
 * another one on the hub thread, when all of them are done.
 *
 * ids are unique in the whole hub, never 0 and never reused; the worker
 * of a connection can be told from its id.
 *
 * only connection oriented binds are possible: stream (tcp, unix) and
 * seqpacket. see example/hub_server.c.
 */

typedef struct nw_hub nw_hub;

/* a function to run on the worker threads, or on the hub thread when they
 * are done, see nw_hub_run */
typedef void (*nw_hub_callback)(nw_hub *hub, void *privdata);

typedef struct nw_hub_cfg {
    /* addresses, sizes, limits and the idle timeout: see nw_svr_cfg. a
     * bind must not be of type SOCK_DGRAM */
    nw_svr_cfg svr;
    /* number of worker threads, 1 to NW_HUB_MAX_THREADS */
    uint32_t thread_count;
    /* max bytes of data, sent with nw_hub_send, nw_hub_broadcast (and
     * their _raw forms) and nw_hub_post from other threads, that may wait
     * for one worker; beyond it they fail. a worker that is stuck in a
     * callback can then not pile up memory without end. 0 means no limit.
     * what carries no data is not counted and never refused for it: a
     * new connection, nw_hub_close, nw_hub_shutdown, nw_hub_run */
    size_t queue_limit;
} nw_hub_cfg;

# define NW_HUB_MAX_THREADS 1024

typedef struct nw_hub_type {
    /* the callbacks of the connections, see nw_svr_type. each is called on
     * the worker thread of its connection: different connections run them
     * at the same time. the svr argument of on_privdata_alloc /
     * on_privdata_free is the nw_svr of the worker.
     *
     * two exceptions: on_accept is not used, leave it NULL. and
     * on_error_msg is also called on the hub thread, with the listening
     * session, when accepting fails. */
    nw_svr_type svr;
    /* optional
     *
     * called on every worker thread before it gets any connection, index
     * is 0 .. thread_count - 1. the place to set up what that thread
     * needs: its own timers, states, clients, a database connection.
     * everything created here runs on the loop of this thread.
     * return < 0 if that fails: nw_hub_create then fails as a whole */
    int (*on_thread_start)(nw_hub *hub, uint32_t index);
    /* optional
     *
     * called on every worker thread before it ends, after its connections
     * were closed. release here what on_thread_start created */
    void (*on_thread_stop)(nw_hub *hub, uint32_t index);
    /* optional, for a layer that wraps a nw_svr (nw_ws_svr does). if set,
     * on_svr_release must be set too
     *
     * called on every worker thread, before on_thread_start, to create
     * the nw_svr of that worker in place of the default, which is
     * nw_svr_create(&cfg.svr, &type.svr, privdata). the server must have
     * the binds of cfg.svr and must not be started. its callbacks are the
     * ones used for the connections; type.svr then only serves the hub
     * thread (on_error_msg). return NULL on failure */
    nw_svr *(*on_svr_create)(nw_hub *hub, uint32_t index);
    /* called on the worker thread when it ends, after on_thread_stop, to
     * release what on_svr_create made. the connections are closed already */
    void (*on_svr_release)(nw_hub *hub, uint32_t index, nw_svr *svr);
    /* optional, for a layer with a protocol of its own (nw_ws_svr,
     * nw_http_svr)
     *
     * called on the worker of a connection for what nw_hub_send and
     * nw_hub_broadcast bring to it, in place of sending those bytes as
     * they are. the layer decides what they mean: it is on the thread
     * where the state of the connection (ses->privdata) may be looked at,
     * so it can check it before it sends, and do more than send.
     * nw_hub_broadcast calls it once for every connection. what came from
     * another thread is a copy aligned to 8 bytes, so it may be cast to a
     * struct of ordinary members (not one that needs 16: long double,
     * __int128, vectors); sent on the worker itself it is the sender's data
     * as it was. ses may be closed in it */
    void (*on_send)(nw_ses *ses, const void *data, size_t size);
    /* optional, needed for nw_hub_post
     *
     * called once on every worker thread for what nw_hub_post brings,
     * index as in on_thread_start. no connection comes with it: the worker
     * finds the ones that want the data in state of its own (who
     * subscribed to what, kept by its callbacks), or with nw_hub_svr and
     * nw_svr_get, and sends to them. so work that is the same for all of
     * them, such as putting a message together, is done once per worker,
     * not once per connection. data is as for on_send: a copy aligned to 8
     * bytes when it came from another thread, the sender's data as it was
     * on the worker itself. it is only valid during the call */
    void (*on_post)(nw_hub *hub, uint32_t index, const void *data, size_t size);
} nw_hub_type;

/* the fields are for reading only */
struct nw_hub {
    uint32_t thread_count;
    struct nw_hub_worker *workers;
    /* the queue of the hub thread, for what the workers answer */
    struct nw_hub_worker *inbox;
    /* accepts, on the hub thread. its binds holds the listening
     * sessions */
    nw_svr *acceptor;
    nw_hub_type type;
    nw_svr_cfg svr_cfg;
    size_t queue_limit;
    /* next worker to get a connection */
    uint32_t turn;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    /* the privdata given to nw_hub_create. reach it from a callback with
     * ((nw_svr *)ses->svr)->privdata, or nw_hub_of(ses)->privdata */
    void *privdata;
    /* the hubs created by one thread */
    struct nw_hub *next;
};

/* create a hub and start its worker threads (on_thread_start is called on
 * each). cfg and type are copied. nothing is bound yet. the calling thread
 * becomes the hub thread: it must call the next three functions, and run
 * nw_loop_run for connections to be accepted.
 * return NULL if cfg or type is incomplete or not possible, a thread or
 * socket can't be created, an on_thread_start failed or memory runs out */
nw_hub *nw_hub_create(nw_hub_cfg *cfg, nw_hub_type *type, void *privdata);

/* bind every address and start accepting. return 0, or -1 with errno set
 * if an address can't be bound */
int nw_hub_start(nw_hub *hub);

/* stop accepting. existing connections keep working. can't be started
 * again */
int nw_hub_stop(nw_hub *hub);

/* close every connection (on_close is called for each, on its
 * worker), end the worker threads (on_thread_stop) and free the hub.
 * returns when all of that is done. for what nw_hub_run was asked and the
 * hub thread has not heard of yet, on_finish is not called any more;
 * on_cleanup is, from here. no other thread may still be using the hub.
 * don't call it from a callback of the hub */
void nw_hub_release(nw_hub *hub);

/*
 * the next seven may be called from any thread. requests made by one
 * thread for one connection, or for the connections of one worker, are
 * carried out in the order they were made.
 */

/* send to a connection by id. (in a hub with an on_send, that is called
 * with the data on the worker of the connection, here and for
 * nw_hub_broadcast, and "sent" means handed to it. the hub of a
 * nw_ws_svr or nw_http_svr is one: not for you to send on, see there.)
 * on the worker of that connection: sent at once. return 0, or -1 if the
 * connection is gone or nw_ses_send failed.
 * from any other thread: data is copied and queued for that worker. return
 * 0 if queued, -1 if not (no such worker, queue_limit reached, out of
 * memory). 0 then does not say the connection still exists: if it is gone
 * by the time the worker gets to it, the data is dropped silently */
int nw_hub_send(nw_hub *hub, uint64_t id, const void *data, size_t size);
/* the same, but the bytes are sent as they are even in a hub with an
 * on_send: a layer that has messages of its own for on_send and packets
 * ready to go (rpc_svr) keeps the two apart this way */
int nw_hub_send_raw(nw_hub *hub, uint64_t id, const void *data, size_t size);

/* close a connection by id, see nw_svr_close. nothing happens if it is
 * gone. return 0, or -1 if the request could not be queued */
int nw_hub_close(nw_hub *hub, uint64_t id);

/* close a connection by id in an orderly way, see nw_svr_shutdown:
 * what was sent to it before, through this hub from the same thread,
 * still arrives. return as nw_hub_close */
int nw_hub_shutdown(nw_hub *hub, uint64_t id);

/* send to every connection of the hub. the data is copied once, whatever
 * the number of threads. connections that fail are closed like after any
 * failed send. return 0, or -1 if some worker could not be reached:
 * past its queue_limit, the others still get it; out of memory, it may be
 * that no other worker gets it (the calling thread, if it is a worker,
 * always does) */
int nw_hub_broadcast(nw_hub *hub, const void *data, size_t size);
/* the same, sent as it is past an on_send, see nw_hub_send_raw */
int nw_hub_broadcast_raw(nw_hub *hub, const void *data, size_t size);

/* hand data to every worker thread, for on_post to be called with it once
 * on each. copied once and shared, as for nw_hub_broadcast; on the calling
 * thread, if it is a worker of this hub, on_post is called at once.
 * nothing comes back. return 0, or -1 if the hub has no on_post (nothing
 * is done then) or some worker could not be reached: past its
 * queue_limit, the others still get it; out of memory, it may be that no
 * other worker gets it (the calling thread, if it is a worker, always
 * does) */
int nw_hub_post(nw_hub *hub, const void *data, size_t size);

/*
 * the next one is for the hub thread only.
 */

/* have every worker do something and learn of it when all are done.
 *
 *   hub thread       nw_hub_run(hub, on_job, on_finish, on_cleanup, privdata)
 *   every worker     on_job(hub, privdata)        do it, write the result
 *   hub thread       on_finish(hub, privdata)     use the results
 *   hub thread       on_cleanup(hub, privdata)    free privdata
 *
 * on_job is called once on each worker thread, at the same time on all of
 * them, a moment later. on a worker nw_hub_index says which one it is and
 * nw_hub_svr gives its nw_svr, with the connections of that thread. when
 * the last of them is done, on_finish is called once on the hub thread,
 * from its nw_loop_run, and right after it on_cleanup. both may be NULL.
 *
 * privdata is passed on as it is: nothing is copied, and the memory is
 * yours. the usual way is to allocate a block before the call, with one
 * place in it for every worker, which on_job fills in for its own worker
 * and no other (the workers write at the same time), to read it in
 * on_finish and to free it in on_cleanup:
 *
 *   struct report { uint64_t who_asked; uint32_t ses_count[THREADS]; };
 *
 *   on_job:      report->ses_count[nw_hub_index(hub)] = nw_hub_svr(hub)->ses_count;
 *   on_finish:   add them up, answer
 *   on_cleanup:  free(report);
 *
 * on_cleanup is kept apart from on_finish, as in a nw_job, because it is
 * also called alone: nw_hub_release calls no on_finish for what the hub
 * thread has not heard of yet, as there may be nobody left to answer, but
 * the memory is still to be freed. once this has returned 0, on_cleanup
 * is called exactly once, without exception (a job is not held back by
 * queue_limit).
 *
 * return 0, or -1 if the calling thread is not the hub thread, the hub is
 * being released, or memory runs out; nothing is called then */
int nw_hub_run(nw_hub *hub, nw_hub_callback on_job, nw_hub_callback on_finish, nw_hub_callback on_cleanup, void *privdata);

/*
 * for the callbacks
 */

/* the hub a session belongs to: a connection, asked on its worker thread,
 * or a listening session, asked on the hub thread (in on_error_msg).
 * NULL for anything else */
nw_hub *nw_hub_of(nw_ses *ses);

/* the index of the calling worker thread of this hub, -1 if the calling
 * thread is not one of its workers */
int nw_hub_index(nw_hub *hub);

/* the nw_svr of the calling worker thread, which holds the connections of
 * this thread: for ses_count, the iterator, nw_svr_get. NULL if the
 * calling thread is not a worker of this hub */
nw_svr *nw_hub_svr(nw_hub *hub);

/* the index of the worker a connection id belongs to */
uint32_t nw_hub_index_of(uint64_t id);

# ifdef __cplusplus
}
# endif

# endif
