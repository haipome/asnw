/*
 * A thread with a loop of its own that takes tasks from any thread.
 */

# ifndef _NW_EXE_H_
# define _NW_EXE_H_

# include <stdint.h>
# include <stddef.h>
# include <stdbool.h>
# include <pthread.h>

# include "nw_loop.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * nw_exe is one thread and one queue. any thread adds a task, which is a
 * block of bytes of yours, and the thread of the exe is given the tasks
 * one by one, in the order they were added:
 *
 *   any thread      nw_exe_add(exe, data, size)      the bytes are copied
 *   exe thread      on_task(exe, data, size)         do it, answer
 *
 * nothing comes back to the one who added: where a nw_job brings a result
 * back to the loop thread, a task of an exe is done and answered where it
 * runs. it is for the state that one thread should own, and the requests
 * that many threads have for it, e.g. behind a nw_hub:
 *
 *   hub worker, on_recv_pkg   req.id = ses->id; ...
 *                             if (nw_exe_add(exes[req.user_id % count], &req, sizeof(req)) < 0)
 *                                 answer that the server is busy
 *   exe thread, on_task       handle it with the state of this thread,
 *                             nw_hub_send(hub, req->id, ...)
 *
 * what is sent may be the reply itself, or the plain result, which the
 * worker of the connection turns into a reply (on_send of the hub,
 * rpc_hub_send in rpc_svr.h): the exe then does only its own work.
 *
 * to spread work over several threads create several, and choose the one
 * to add to yourself: an exe knows nothing of the others.
 *
 * when to use it: the work is to be done on several cpus, but not any
 * request by any thread, because requests for the same thing have to be
 * done one after the other. then choose a key that says what the same
 * thing is (the user of an order, the name of a counter), divide the keys
 * among several exes, and send each request to the exe of its key.
 * requests of one key are done by one thread, in the order they came,
 * without a lock or a queue for each key; those of different keys are
 * done at the same time.
 *
 * what belongs to one key is in the hands of one thread and needs no
 * lock. what the keys share is still shared, and yours to lock: in a
 * matching engine that divides its users among exes, the order book of a
 * market is where the orders of all users meet, and it has a lock. an exe
 * keeps the order within a key, it does not make shared state private.
 * one exe alone is the case where nothing is shared: all of the state on
 * one thread, and the network on others.
 *
 * when not: work that blocks (a database query) is for a nw_job, whose
 * workers take any job.
 *
 * the thread of an exe is a loop thread like any other (see nw_loop.h):
 * in its callbacks everything of the library may be used, timers, clients
 * and a nw_job of its own included, and what is created there belongs to
 * that thread.
 *
 * a task is copied into the queue, which is memory of a fixed size, and
 * read from there: nothing is allocated for it and nothing has to be
 * freed on the other side. the hand-over takes no lock, and no system
 * call while the thread is at work; it costs one wake-up when the thread
 * sleeps. with spin_timeout the thread keeps looking at its queue for a
 * while before it goes to sleep, which saves the wake-up when the next
 * task comes soon after, at the price of a busy cpu.
 *
 * two things to know about the thread of an exe:
 *
 * - it takes all the tasks that have come at once, and does them before
 *   it looks at anything else. its timers and connections wait that
 *   long: at the worst the time a full queue of tasks takes. if the
 *   thread has any that can't wait, keep the tasks short or the queue
 *   small.
 * - no lock, but before it reads what it took it waits for the threads
 *   that are in the middle of copying a task in. that is a moment, unless
 *   one of them has just lost its cpu, which happens when more threads
 *   are busy than there are cpus: then it waits until that one runs
 *   again.
 */

# define NW_EXE_DEFAULT_QUEUE_SIZE (1024 * 1024)

typedef struct nw_exe nw_exe;

typedef struct nw_exe_cfg {
    /* optional
     *
     * the room for tasks that wait, in bytes: 0 for
     * NW_EXE_DEFAULT_QUEUE_SIZE. a task takes its size, rounded up to 8,
     * and 8 more. nw_exe_add returns -1 when there is no room, and always
     * for a task that would not fit into an empty queue. twice this much
     * memory is used: while the thread does what it took, as much again
     * may be added */
    uint32_t queue_size;
    /* optional
     *
     * how long the thread, with nothing to do, keeps looking at its queue
     * before it goes to sleep, in seconds. 0: it sleeps at once.
     *
     * worth it when tasks come at short intervals, shorter than this:
     * they then find the thread awake and cost no wake-up. about the time
     * a wake-up takes is a good value (some tens of microseconds, 50e-6).
     * while tasks keep coming at such intervals the thread never sleeps
     * and takes a cpu for itself, so leave it at 0 for a thread that has
     * no hurry, and when there are more busy threads than cpus. timers
     * and connections of the thread may wait this long as well */
    double spin_timeout;
} nw_exe_cfg;

typedef struct nw_exe_type {
    /* optional
     *
     * called on the thread of the exe when it starts, inside
     * nw_exe_create, with the loop of the thread ready: the place to
     * create what the thread owns. return 0, or -1 to make nw_exe_create
     * fail (on_thread_stop is not called then) */
    int (*on_thread_start)(nw_exe *exe);
    /* must
     *
     * called on the thread of the exe for every task, one at a time, in
     * the order of nw_exe_add (the order of one thread that adds; what
     * several threads add at once is in no order among them). data is the
     * copy in the queue, aligned to 8 bytes, and only valid during the
     * call; it may be written to */
    void (*on_task)(nw_exe *exe, void *data, size_t size);
    /* optional
     *
     * called on the thread of the exe when it stops, inside nw_exe_stop
     * or nw_exe_release, after the last task: release here what
     * on_thread_start created */
    void (*on_thread_stop)(nw_exe *exe);
} nw_exe_type;

/* internal: one of the two halves of the queue */
struct nw_exe_buf {
    /* bytes written in the low half, tasks in the high half */
    uint64_t used;
    /* threads that are writing to it */
    uint32_t writers;
    char *data;
};

struct nw_exe {
    /* as given to nw_exe_create */
    void *privdata;
    /* private: */
    nw_exe_type type;
    uint32_t queue_size;
    double spin_timeout;
    pthread_t thread;
    struct ev_loop *loop;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int state;
    bool stopping;
    bool exiting;
    /* where tasks are added now, NULL once stopped. changed by the thread
     * of the exe, read by all who add */
    struct nw_exe_buf *active;
    /* the three groups are written by different threads all the time and
     * are kept out of each other's cache lines */
    char pad1[64];
    /* written by the threads that add */
    ev_async wakeup;
    struct nw_exe_buf bufs[2];
    char pad2[64];
    /* written by the thread of the exe */
    ev_prepare prepare;
    bool stopped;
    uint64_t taken;
    uint64_t done;
};

/* create an exe and start its thread. cfg may be NULL. return NULL if
 * on_task is missing, memory is short, the thread can't be started or
 * on_thread_start returned -1 */
nw_exe *nw_exe_create(nw_exe_cfg *cfg, nw_exe_type *type, void *privdata);

/* give a task to the exe: size bytes at data, which are copied. size may
 * be 0. may be called from any thread, the one of the exe included.
 *
 * return 0: on_task will be called with it, without exception, also when
 * the exe is stopped or released right after. return -1 if the queue has
 * no room for it or the exe was stopped: nothing was taken.
 *
 * what to do when there is no room is yours to decide. either say that
 * the server is busy; or keep the request, stop reading from its
 * connection (nw_ses_pause_read), try again from a timer of your thread a
 * millisecond later, and read again (nw_ses_resume_read) once it is
 * taken. nothing tells a thread that there is room again: it would have
 * to be told on its own thread, of which the exe knows nothing */
int nw_exe_add(nw_exe *exe, const void *data, size_t size);

/* what waits, in two numbers; either pointer may be NULL.
 *
 * tasks: the tasks added and on_task not yet called for, those the thread
 * has taken and not done yet included.
 * size: the room in the queue held by those not taken yet, in bytes, as
 * queue_size counts it (a task its size rounded up to 8, and 8 more).
 * queue_size minus this is the room left for nw_exe_add.
 *
 * may be called from any thread. while tasks are added and done the
 * numbers are a moment old; they are never below what waited at that
 * moment, and at times above it (by what was done in the same instant,
 * and by the tasks the thread is just taking): numbers to show, or to
 * decide by that there is too much, not ones to count with */
void nw_exe_pending(nw_exe *exe, uint32_t *tasks, size_t *size);

/* stop the exe: from here on nw_exe_add returns -1, the tasks that were
 * taken before are done, on_thread_stop is called, and then this returns.
 * the exe itself stays, so that other threads may go on calling
 * nw_exe_add (and be told no) until they are stopped too. calling it
 * again does nothing. not to be called from a callback of this exe.
 *
 * it is what takes a ring apart: when a server adds to an exe and the exe
 * answers through that server, neither can be released first. stop the
 * exe, release the server, release the exe */
void nw_exe_stop(nw_exe *exe);

/* stop the exe if nw_exe_stop has not done so, end its thread and free
 * it. no other thread may still be using the exe. not to be called from a
 * callback of this exe */
void nw_exe_release(nw_exe *exe);

# ifdef __cplusplus
}
# endif

# endif

