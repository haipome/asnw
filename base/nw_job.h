/*
 * Thread pool, runs blocking work off the loop thread.
 */

# ifndef _NW_JOB_H_
# define _NW_JOB_H_

# include <stdint.h>
# include <stdbool.h>
# include <pthread.h>

# include "nw_loop.h"
# include "nw_buf.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * nw_job is a thread pool for work that would block the event loop: a
 * database query, a disk read, heavy computation.
 *
 * the life of a job:
 *   any thread      nw_job_add(job, id, request)
 *   worker thread   on_job(entry, privdata)      do the work, set entry->result
 *   loop thread     on_finish(entry)             use the result
 *   loop thread     on_cleanup(entry)            free request and result
 *
 * jobs are started in the order they were added, but with more than one
 * worker they may finish in any order.
 *
 * the loop thread is the thread that created the pool. a program with
 * several loop threads (a nw_hub) can give each thread a pool of its own,
 * or share one: create it on the main thread and call nw_job_add from the
 * others. on_finish then runs on the main thread, which answers by id
 * (nw_hub_send, nw_http_reply_id ...) and must not touch a connection of
 * another thread in any other way.
 *
 * only on_job runs on a worker thread, and the same on_job runs on several
 * threads at once: it must not touch anything else of asnw (no nw_ses_send,
 * no timers, no nw_state) nor unprotected shared data. give each worker its
 * own resources (a database connection ...) with on_init. what you gave to
 * nw_job_create is job->privdata, and every entry leads back to its job:
 * entry->job->privdata.
 *
 * the life of a worker:
 *   loop thread     on_init(job)                 its private data
 *   worker thread   on_thread_start(privdata)    what has to be done on the thread
 *   worker thread   on_job(entry, privdata)      ... for every job it gets
 *   worker thread   on_thread_stop(privdata)
 *   loop thread     on_release(privdata)
 */

typedef struct nw_job nw_job;

typedef struct nw_job_entry {
    /* the pool the job was added to */
    nw_job *job;
    /* the id given to nw_job_add, yours to use: the id of the connection
     * waiting for the result (ses->id), or a nw_state id that leads back
     * to it */
    uint64_t id;
    /* the request given to nw_job_add */
    void *request;
    /* the result, set by on_job. NULL until then */
    void *result;
    struct nw_job_entry *next;
} nw_job_entry;

typedef struct nw_job_type {
    /* optional, if set on_release must be set too
     *
     * called once per worker, on the loop thread, inside nw_job_create.
     * the return value is that worker's private data, passed to every
     * on_job it runs. job->privdata is set already. returning NULL makes
     * nw_job_create fail */
    void *(*on_init)(nw_job *job);
    /* optional
     *
     * called on each worker thread when it starts, inside nw_job_create,
     * before the first job, with what on_init returned for this worker
     * (NULL without on_init). for what has to be done on the thread
     * itself: the per thread init of a client library, a name or a cpu
     * for the thread. like on_job it uses nothing of asnw. return 0, or
     * -1 to make nw_job_create fail */
    int (*on_thread_start)(void *privdata);
    /* must
     *
     * do the work, on a worker thread. read entry->request, store the
     * result in entry->result. privdata is what on_init returned for this
     * worker, NULL without on_init */
    void (*on_job)(nw_job_entry *entry, void *privdata);
    /* optional
     *
     * called on the loop thread when a job is done, to use entry->result.
     * the entry is only valid during the call */
    void (*on_finish)(nw_job_entry *entry);
    /* optional
     *
     * called on the loop thread right after on_finish, to free
     * entry->request and entry->result. kept apart from on_finish because
     * it is also called, alone, for the jobs that nw_job_release drops:
     * entry->result may then be NULL */
    void (*on_cleanup)(nw_job_entry *entry);
    /* optional
     *
     * called on each worker thread before it ends, inside nw_job_release,
     * after its last job: undo here what on_thread_start did. not called
     * on a thread whose on_thread_start returned -1 */
    void (*on_thread_stop)(void *privdata);
    /* optional
     *
     * called once per worker, on the loop thread, inside nw_job_release,
     * to free what on_init returned */
    void (*on_release)(void *privdata);
} nw_job_type;

/* the fields are internal, but privdata */
struct nw_job {
    /* the privdata given to nw_job_create */
    void *privdata;
    nw_job_type type;
    struct ev_loop *loop;
    nw_cache *cache;
    uint32_t thread_count;
    uint32_t thread_start;
    /* workers that have said how their start went */
    uint32_t thread_ready;
    bool thread_failed;
    pthread_cond_t started;
    pthread_t *threads;
    /* jobs waiting for a worker */
    pthread_mutex_t request_lock;
    pthread_cond_t notify;
    bool shutdown;
    nw_job_entry *request_head;
    nw_job_entry *request_tail;
    uint32_t pending;
    /* jobs done, waiting for the loop thread, which wakeup calls */
    pthread_mutex_t result_lock;
    nw_job_entry *result_head;
    nw_job_entry *result_tail;
    ev_async wakeup;
};

/* create a pool of thread_count workers (at least 1) and start them. type
 * is copied, privdata is yours and is kept in job->privdata. return NULL
 * if on_job is missing, on_init is set without on_release, on_init or
 * on_thread_start fails, or a thread can't be created */
nw_job *nw_job_create(uint32_t thread_count, nw_job_type *type, void *privdata);

/* queue a job. id and request are handed to the callbacks untouched.
 * return 0, or -1 if out of memory. it may be called from any thread;
 * on_finish and on_cleanup run on the thread that created the pool.
 * the queue has no upper bound: if jobs are added faster than the workers
 * finish them, memory grows. nw_job_pending tells how far behind they are */
int nw_job_add(nw_job *job, uint64_t id, void *request);

/* the number of jobs that wait for a worker: added, and on_job not yet
 * called. those a worker is busy with and those waiting for on_finish do
 * not count. may be called from any thread */
uint32_t nw_job_pending(nw_job *job);

/* stop the workers and free the pool. it blocks until the jobs being
 * processed right now are done. jobs still queued are not run, and results
 * not delivered yet are not passed to on_finish; on_cleanup is called for
 * each of them so that request and result can be freed. call it from the
 * loop thread, not from a callback of this pool, and only when no other
 * thread can call nw_job_add any more (release the hub first) */
void nw_job_release(nw_job *job);

# ifdef __cplusplus
}
# endif

# endif
