/*
 * A server that spreads its connections over several threads.
 */

# include <stdlib.h>
# include <string.h>
# include <unistd.h>
# include <signal.h>

# include "nw_hub.h"

/* the worker index lives in the top bits of the connection id */
# define ID_SHIFT 48

enum {
    EVENT_ADD_FD,
    EVENT_SEND,
    EVENT_SEND_RAW,
    EVENT_CLOSE,
    EVENT_SHUTDOWN,
    EVENT_BROADCAST,
    EVENT_BROADCAST_RAW,
    EVENT_POST,
    EVENT_RUN,
    EVENT_DONE,
    EVENT_EXIT,
};

/* data of a broadcast or a post, one copy shared by all the workers */
/* data is aligned to 8 bytes, behind a size_t: on_send and on_post may
 * cast it to a struct */
struct shared_data {
    int refs;
    size_t size;
    char data[];
};

/* one nw_hub_run: every worker is sent an EVENT_RUN that points here, and
 * sends it back as an EVENT_DONE when it has done the job */
struct run {
    nw_hub_callback on_job;
    nw_hub_callback on_finish;
    nw_hub_callback on_cleanup;
    void *privdata;
    /* workers that have not done it yet. only the hub thread counts */
    uint32_t waiting;
};

/* a request to a worker, made by another thread, or the answer of a
 * worker to the hub thread */
struct event {
    struct event *next;
    int type;
    /* EVENT_ADD_FD */
    int fd;
    uint32_t bind_index;
    /* EVENT_SEND, EVENT_SEND_RAW, EVENT_CLOSE, EVENT_SHUTDOWN */
    uint64_t id;
    /* EVENT_BROADCAST, EVENT_BROADCAST_RAW, EVENT_POST */
    struct shared_data *shared;
    /* EVENT_RUN, EVENT_DONE */
    struct run *run;
    /* EVENT_SEND, EVENT_SEND_RAW: the data, aligned to 8 bytes as in
     * shared_data. EVENT_ADD_FD: the peer address */
    size_t size;
    char data[];
};

enum {
    WORKER_STARTING,
    WORKER_READY,
    WORKER_FAILED,
};

/* a worker thread and its queue. the hub thread has such a queue too, for
 * what the workers answer (hub->inbox): of that one only the queue is used */
struct nw_hub_worker {
    nw_hub *hub;
    uint32_t index;
    pthread_t thread;
    bool thread_created;
    /* set once by the thread itself, under hub->lock */
    int state;
    /* the rest belongs to the worker thread */
    nw_svr *svr;
    struct ev_loop *loop;
    bool exit;
    /* the queue: any thread appends under lock and wakes the worker up.
     * open is false before the worker is ready and once it is ending, when
     * there is nobody left to wake up: requests are refused then */
    ev_async wakeup;
    pthread_mutex_t lock;
    bool open;
    struct event *head;
    struct event *tail;
    size_t queued_size;
};

/* the worker the calling thread is, NULL for any other thread */
static __thread struct nw_hub_worker *current;
/* the hubs the calling thread created and accepts for */
static __thread nw_hub *hubs_here;

static void shared_unref(struct shared_data *shared)
{
    if (__atomic_sub_fetch(&shared->refs, 1, __ATOMIC_SEQ_CST) == 0)
        free(shared);
}

static struct event *event_new(int type, size_t size)
{
    struct event *event = malloc(sizeof(struct event) + size);
    if (event == NULL)
        return NULL;
    memset(event, 0, sizeof(struct event));
    event->type = type;
    event->fd = -1;
    event->size = size;
    return event;
}

/* what a request carries along is given back when it is not carried out */
static void event_drop(struct event *event)
{
    if (event->type == EVENT_ADD_FD && event->fd >= 0)
        close(event->fd);
    if (event->shared)
        shared_unref(event->shared);
    free(event);
}

/* the size a request counts for against queue_limit */
static size_t event_cost(struct event *event)
{
    if (event->shared)
        return event->shared->size;
    if (event->type == EVENT_SEND || event->type == EVENT_SEND_RAW)
        return event->size;
    return 0;
}

/* hand a request to a worker. return -1 if its queue is full or it is
 * ending, the event is then still the caller's */
static int worker_queue(struct nw_hub_worker *worker, struct event *event)
{
    size_t cost = event_cost(event);
    size_t limit = worker->hub->queue_limit;

    pthread_mutex_lock(&worker->lock);
    if (!worker->open || (cost && limit && worker->queued_size + cost > limit)) {
        pthread_mutex_unlock(&worker->lock);
        return -1;
    }
    worker->queued_size += cost;
    if (worker->tail) {
        worker->tail->next = event;
    } else {
        worker->head = event;
    }
    worker->tail = event;
    /* inside the lock: the loop is sure to exist while open is true */
    ev_async_send(worker->loop, &worker->wakeup);
    pthread_mutex_unlock(&worker->lock);
    return 0;
}

static struct event *worker_take(struct nw_hub_worker *worker)
{
    pthread_mutex_lock(&worker->lock);
    struct event *head = worker->head;
    worker->head = NULL;
    worker->tail = NULL;
    worker->queued_size = 0;
    pthread_mutex_unlock(&worker->lock);
    return head;
}

/* on the worker of a connection: what was sent to it through the hub. a
 * layer above (on_send) takes it as a message of its own; otherwise, or
 * when it was sent raw, it is the bytes to send */
static int send_here(nw_hub *hub, nw_ses *ses, bool raw, const void *data, size_t size)
{
    if (raw || hub->type.on_send == NULL)
        return nw_ses_send(ses, data, size);
    hub->type.on_send(ses, data, size);
    return 0;
}

static void broadcast_here(nw_hub *hub, nw_svr *svr, bool raw, const void *data, size_t size)
{
    nw_svr_iterator iter;
    nw_ses *ses;
    nw_svr_iter_init(&iter, svr);
    /* a connection may be closed by what is done with it, which the
     * iterator allows */
    while ((ses = nw_svr_next(&iter)) != NULL)
        send_here(hub, ses, raw, data, size);
}

/* on the hub thread: one more worker has done the job of a nw_hub_run.
 * finish is false when the hub is being released: nobody is told then,
 * but what was given is still to be freed */
static void run_done(nw_hub *hub, struct run *run, bool finish)
{
    if (--run->waiting > 0)
        return;
    if (finish && run->on_finish)
        run->on_finish(hub, run->privdata);
    if (run->on_cleanup)
        run->on_cleanup(hub, run->privdata);
    free(run);
}

static void worker_handle(struct nw_hub_worker *worker, struct event *event)
{
    nw_svr *svr = worker->svr;
    nw_ses *ses;

    switch (event->type) {
    case EVENT_ADD_FD:
        if (!worker->exit && nw_svr_add_accepted_fd(svr, event->bind_index, event->fd, (nw_addr *)event->data) == 0)
            event->fd = -1;
        break;
    case EVENT_SEND:
    case EVENT_SEND_RAW:
        ses = nw_svr_get(svr, event->id);
        if (ses)
            send_here(worker->hub, ses, event->type == EVENT_SEND_RAW, event->data, event->size);
        break;
    case EVENT_CLOSE:
        ses = nw_svr_get(svr, event->id);
        if (ses)
            nw_svr_close(svr, ses);
        break;
    case EVENT_SHUTDOWN:
        ses = nw_svr_get(svr, event->id);
        if (ses)
            nw_svr_shutdown(svr, ses);
        break;
    case EVENT_BROADCAST:
    case EVENT_BROADCAST_RAW:
        broadcast_here(worker->hub, svr, event->type == EVENT_BROADCAST_RAW, event->shared->data, event->shared->size);
        break;
    case EVENT_POST:
        worker->hub->type.on_post(worker->hub, worker->index, event->shared->data, event->shared->size);
        break;
    case EVENT_RUN:
        event->run->on_job(worker->hub, event->run->privdata);
        /* the event that brought the job goes back to say that it is
         * done: there is nothing to allocate, it counts for nothing
         * against queue_limit, and the queue of the hub thread is there
         * for as long as there are workers. so it always arrives */
        event->type = EVENT_DONE;
        event->next = NULL;
        if (worker_queue(worker->hub->inbox, event) == 0)
            return;
        break;
    case EVENT_DONE:
        run_done(worker->hub, event->run, true);
        break;
    case EVENT_EXIT:
        worker->exit = true;
        nw_loop_break();
        break;
    }
    event_drop(event);
}

static void on_wakeup(struct ev_loop *loop, ev_async *watcher, int events)
{
    struct nw_hub_worker *worker = watcher->data;
    struct event *event = worker_take(worker);
    while (event) {
        struct event *next = event->next;
        worker_handle(worker, event);
        event = next;
    }
}

static void worker_set_open(struct nw_hub_worker *worker, bool open)
{
    pthread_mutex_lock(&worker->lock);
    worker->open = open;
    pthread_mutex_unlock(&worker->lock);
}

static void worker_svr_release(struct nw_hub_worker *worker)
{
    nw_hub *hub = worker->hub;
    nw_svr *svr = worker->svr;
    worker->svr = NULL;
    if (hub->type.on_svr_create) {
        hub->type.on_svr_release(hub, worker->index, svr);
    } else {
        nw_svr_release(svr);
    }
}

/* tell nw_hub_create how the start of this worker went */
static void worker_report(struct nw_hub_worker *worker, int state)
{
    nw_hub *hub = worker->hub;
    pthread_mutex_lock(&hub->lock);
    worker->state = state;
    pthread_cond_broadcast(&hub->cond);
    pthread_mutex_unlock(&hub->lock);
}

static void *worker_main(void *arg)
{
    struct nw_hub_worker *worker = arg;
    nw_hub *hub = worker->hub;
    current = worker;

    /*
     * a complete nw_svr with the same binds, which is never started: it
     * does not listen, connections are put into it by the hub thread
     * (EVENT_ADD_FD). that way a connection of a hub is a connection of a
     * nw_svr in every respect. the price is one unused socket per bind.
     */
    nw_loop_init();
    if (!nw_loop_can_wake()) {
        nw_loop_release();
        worker_report(worker, WORKER_FAILED);
        return NULL;
    }
    worker->loop = nw_default_loop;
    if (hub->type.on_svr_create) {
        worker->svr = hub->type.on_svr_create(hub, worker->index);
    } else {
        worker->svr = nw_svr_create(&hub->svr_cfg, &hub->type.svr, hub->privdata);
    }
    if (worker->svr == NULL) {
        nw_loop_release();
        worker_report(worker, WORKER_FAILED);
        return NULL;
    }
    worker->svr->id_start = ((uint64_t)worker->index << ID_SHIFT) + 1;
    ev_async_init(&worker->wakeup, on_wakeup);
    worker->wakeup.data = worker;
    ev_async_start(worker->loop, &worker->wakeup);

    if (hub->type.on_thread_start && hub->type.on_thread_start(hub, worker->index) < 0) {
        ev_async_stop(worker->loop, &worker->wakeup);
        worker_svr_release(worker);
        nw_loop_release();
        worker_report(worker, WORKER_FAILED);
        return NULL;
    }
    worker_set_open(worker, true);
    worker_report(worker, WORKER_READY);

    /* a callback that calls nw_loop_break by mistake does not end the worker */
    while (!worker->exit)
        nw_loop_run();

    /* close the connections, then let the application clean up. other
     * workers may still be running and sending here: from now on they are
     * told no */
    worker_set_open(worker, false);
    nw_svr_iterator iter;
    nw_ses *ses;
    nw_svr_iter_init(&iter, worker->svr);
    while ((ses = nw_svr_next(&iter)) != NULL)
        nw_svr_close(worker->svr, ses);
    /* and the ones that still wait for their PROXY header: on_privdata_free
     * may use what on_thread_stop tears down */
    if (worker->svr->proxy_dict) {
        nw_dict_iter_init(&iter.iter, worker->svr->proxy_dict);
        while ((ses = nw_svr_next(&iter)) != NULL)
            nw_svr_close(worker->svr, ses);
    }
    if (hub->type.on_thread_stop)
        hub->type.on_thread_stop(hub, worker->index);

    ev_async_stop(worker->loop, &worker->wakeup);
    worker_svr_release(worker);
    nw_loop_release();
    return NULL;
}

/* on the hub thread: a connection was accepted, pass it on */
static int on_accept(nw_ses *ses, int sockfd, nw_addr *peer_addr)
{
    nw_hub *hub = nw_hub_of(ses);
    struct event *event = event_new(EVENT_ADD_FD, sizeof(nw_addr));
    if (event == NULL)
        return -1;
    event->fd = sockfd;
    event->bind_index = ses - hub->acceptor->binds;
    memcpy(event->data, peer_addr, sizeof(nw_addr));

    struct nw_hub_worker *worker = &hub->workers[hub->turn++ % hub->thread_count];
    if (worker_queue(worker, event) < 0) {
        /* the caller closes sockfd */
        event->fd = -1;
        event_drop(event);
        return -1;
    }
    return 0;
}

/* stop and join the workers that run, free everything. also used on a
 * half built hub */
static void hub_free(nw_hub *hub)
{
    if (hub->workers) {
        /* tell all of them, then wait for all of them: while one is still
         * running it may send to any other, so nothing is taken apart
         * before the last one has ended. the jobs of nw_hub_run that a
         * worker was sent before come before this in its queue: it does
         * them first */
        for (uint32_t i = 0; i < hub->thread_count; ++i) {
            struct nw_hub_worker *worker = &hub->workers[i];
            if (!worker->thread_created || worker->state != WORKER_READY)
                continue;
            struct event *event;
            /* this one has to get through */
            while ((event = event_new(EVENT_EXIT, 0)) == NULL)
                usleep(1000);
            if (worker_queue(worker, event) < 0)
                event_drop(event);
        }
        for (uint32_t i = 0; i < hub->thread_count; ++i) {
            struct nw_hub_worker *worker = &hub->workers[i];
            if (worker->thread_created)
                pthread_join(worker->thread, NULL);
        }
        if (hub->inbox->loop) {
            worker_set_open(hub->inbox, false);
            ev_ref(hub->inbox->loop);
            ev_async_stop(hub->inbox->loop, &hub->inbox->wakeup);
        }
        for (uint32_t i = 0; i <= hub->thread_count; ++i) {
            struct nw_hub_worker *worker = &hub->workers[i];
            /* what came too late. the answers of the workers that the hub
             * thread has not heard are among it: their on_finish is not
             * called any more, their on_cleanup is, so that a nw_hub_run
             * that was accepted gets it whatever happens. (no job is left
             * behind by a worker, but if one were, it would count too) */
            struct event *event = worker_take(worker);
            while (event) {
                struct event *next = event->next;
                if (event->type == EVENT_RUN || event->type == EVENT_DONE)
                    run_done(hub, event->run, false);
                event_drop(event);
                event = next;
            }
        }
        /* only now: an on_cleanup above may still have used the hub, and
         * is then refused by a queue that is closed, not by one that is
         * gone */
        for (uint32_t i = 0; i <= hub->thread_count; ++i)
            pthread_mutex_destroy(&hub->workers[i].lock);
        free(hub->workers);
    }
    if (hub->acceptor)
        nw_svr_release(hub->acceptor);
    free(hub->svr_cfg.binds);
    pthread_cond_destroy(&hub->cond);
    pthread_mutex_destroy(&hub->lock);
    free(hub);
}

nw_hub *nw_hub_create(nw_hub_cfg *cfg, nw_hub_type *type, void *privdata)
{
    if (cfg->thread_count == 0 || cfg->thread_count > NW_HUB_MAX_THREADS)
        return NULL;
    if (cfg->svr.bind_count == 0)
        return NULL;
    if (type->on_svr_create && !type->on_svr_release)
        return NULL;
    for (uint32_t i = 0; i < cfg->svr.bind_count; ++i) {
        if (cfg->svr.binds[i].sock_type == SOCK_DGRAM)
            return NULL;
    }

    nw_hub *hub = malloc(sizeof(nw_hub));
    if (hub == NULL)
        return NULL;
    memset(hub, 0, sizeof(nw_hub));
    pthread_mutex_init(&hub->lock, NULL);
    pthread_cond_init(&hub->cond, NULL);
    hub->type = *type;
    hub->type.svr.on_accept = NULL;
    hub->svr_cfg = cfg->svr;
    hub->svr_cfg.binds = NULL;
    hub->queue_limit = cfg->queue_limit;
    hub->privdata = privdata;

    /* the workers read the binds after this function has returned */
    hub->svr_cfg.binds = malloc(sizeof(nw_svr_bind) * cfg->svr.bind_count);
    if (hub->svr_cfg.binds == NULL) {
        hub_free(hub);
        return NULL;
    }
    memcpy(hub->svr_cfg.binds, cfg->svr.binds, sizeof(nw_svr_bind) * cfg->svr.bind_count);

    /* one more than there are threads: the queue of this thread */
    hub->workers = calloc(cfg->thread_count + 1, sizeof(struct nw_hub_worker));
    if (hub->workers == NULL) {
        hub_free(hub);
        return NULL;
    }
    hub->thread_count = cfg->thread_count;
    hub->inbox = &hub->workers[hub->thread_count];
    for (uint32_t i = 0; i <= hub->thread_count; ++i) {
        struct nw_hub_worker *worker = &hub->workers[i];
        worker->hub = hub;
        worker->index = i;
        pthread_mutex_init(&worker->lock, NULL);
    }

    /* on this thread: a nw_svr that only accepts */
    nw_svr_type acceptor_type = hub->type.svr;
    acceptor_type.on_accept = on_accept;
    hub->acceptor = nw_svr_create(&hub->svr_cfg, &acceptor_type, hub->privdata);
    if (hub->acceptor == NULL || !nw_loop_can_wake()) {
        hub_free(hub);
        return NULL;
    }

    /* what the workers answer wakes this thread up. the loop is not kept
     * running for it alone */
    hub->inbox->loop = nw_default_loop;
    ev_async_init(&hub->inbox->wakeup, on_wakeup);
    hub->inbox->wakeup.data = hub->inbox;
    ev_async_start(hub->inbox->loop, &hub->inbox->wakeup);
    ev_unref(hub->inbox->loop);
    worker_set_open(hub->inbox, true);

    /* signals are for the threads of the application, not for the workers */
    sigset_t old;
    nw_loop_block_signals(&old);
    bool failed = false;
    for (uint32_t i = 0; i < hub->thread_count; ++i) {
        struct nw_hub_worker *worker = &hub->workers[i];
        if (pthread_create(&worker->thread, NULL, worker_main, worker) != 0) {
            failed = true;
            break;
        }
        worker->thread_created = true;
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);

    /* wait until every thread that was started says how it went */
    pthread_mutex_lock(&hub->lock);
    for (uint32_t i = 0; i < hub->thread_count; ++i) {
        struct nw_hub_worker *worker = &hub->workers[i];
        if (!worker->thread_created)
            continue;
        while (worker->state == WORKER_STARTING)
            pthread_cond_wait(&hub->cond, &hub->lock);
        if (worker->state == WORKER_FAILED)
            failed = true;
    }
    pthread_mutex_unlock(&hub->lock);

    if (failed) {
        hub_free(hub);
        return NULL;
    }
    hub->next = hubs_here;
    hubs_here = hub;
    return hub;
}

int nw_hub_start(nw_hub *hub)
{
    return nw_svr_start(hub->acceptor);
}

int nw_hub_stop(nw_hub *hub)
{
    return nw_svr_stop(hub->acceptor);
}

void nw_hub_release(nw_hub *hub)
{
    for (nw_hub **link = &hubs_here; *link; link = &(*link)->next) {
        if (*link == hub) {
            *link = hub->next;
            break;
        }
    }
    nw_svr_stop(hub->acceptor);
    hub_free(hub);
}

uint32_t nw_hub_index_of(uint64_t id)
{
    return id >> ID_SHIFT;
}

/* the worker of a connection id. *local says whether that is the calling
 * thread, which then acts directly instead of asking itself */
static struct nw_hub_worker *worker_of(nw_hub *hub, uint64_t id, bool *local)
{
    uint32_t index = nw_hub_index_of(id);
    if (id == 0 || index >= hub->thread_count)
        return NULL;
    struct nw_hub_worker *worker = &hub->workers[index];
    *local = (worker == current);
    return worker;
}

static int send_by_id(nw_hub *hub, uint64_t id, bool raw, const void *data, size_t size)
{
    bool local;
    struct nw_hub_worker *worker = worker_of(hub, id, &local);
    if (worker == NULL)
        return -1;
    if (local) {
        nw_ses *ses = nw_svr_get(worker->svr, id);
        if (ses == NULL)
            return -1;
        return send_here(hub, ses, raw, data, size);
    }

    struct event *event = event_new(raw ? EVENT_SEND_RAW : EVENT_SEND, size);
    if (event == NULL)
        return -1;
    event->id = id;
    if (size > 0)
        memcpy(event->data, data, size);
    if (worker_queue(worker, event) < 0) {
        event_drop(event);
        return -1;
    }
    return 0;
}

int nw_hub_send(nw_hub *hub, uint64_t id, const void *data, size_t size)
{
    return send_by_id(hub, id, false, data, size);
}

int nw_hub_send_raw(nw_hub *hub, uint64_t id, const void *data, size_t size)
{
    return send_by_id(hub, id, true, data, size);
}

static int close_by_id(nw_hub *hub, uint64_t id, int type)
{
    bool local;
    struct nw_hub_worker *worker = worker_of(hub, id, &local);
    if (worker == NULL)
        return -1;
    if (local) {
        nw_ses *ses = nw_svr_get(worker->svr, id);
        if (ses == NULL)
            return 0;
        if (type == EVENT_CLOSE) {
            nw_svr_close(worker->svr, ses);
        } else {
            nw_svr_shutdown(worker->svr, ses);
        }
        return 0;
    }

    struct event *event = event_new(type, 0);
    if (event == NULL)
        return -1;
    event->id = id;
    if (worker_queue(worker, event) < 0) {
        event_drop(event);
        return -1;
    }
    return 0;
}

int nw_hub_close(nw_hub *hub, uint64_t id)
{
    return close_by_id(hub, id, EVENT_CLOSE);
}

int nw_hub_shutdown(nw_hub *hub, uint64_t id)
{
    return close_by_id(hub, id, EVENT_SHUTDOWN);
}

/* the same data for every worker: a broadcast (type EVENT_BROADCAST or
 * EVENT_BROADCAST_RAW) or a post (EVENT_POST) */
static int to_every_worker(nw_hub *hub, int type, const void *data, size_t size)
{
    int ret = 0;
    struct shared_data *shared = NULL;

    for (uint32_t i = 0; i < hub->thread_count; ++i) {
        struct nw_hub_worker *worker = &hub->workers[i];
        if (worker == current)
            continue;
        if (shared == NULL) {
            shared = malloc(sizeof(struct shared_data) + size);
            if (shared == NULL) {
                ret = -1;
                break;
            }
            /* one reference is ours until the loop is done */
            shared->refs = 1;
            shared->size = size;
            if (size > 0)
                memcpy(shared->data, data, size);
        }
        struct event *event = event_new(type, 0);
        if (event == NULL) {
            ret = -1;
            continue;
        }
        __atomic_add_fetch(&shared->refs, 1, __ATOMIC_SEQ_CST);
        event->shared = shared;
        if (worker_queue(worker, event) < 0) {
            event_drop(event);
            ret = -1;
        }
    }
    if (shared)
        shared_unref(shared);

    /* this thread itself, if it is a worker of this hub */
    if (current && current->hub == hub) {
        if (type == EVENT_POST) {
            hub->type.on_post(hub, current->index, data, size);
        } else {
            broadcast_here(hub, current->svr, type == EVENT_BROADCAST_RAW, data, size);
        }
    }
    return ret;
}

int nw_hub_broadcast(nw_hub *hub, const void *data, size_t size)
{
    return to_every_worker(hub, EVENT_BROADCAST, data, size);
}

int nw_hub_broadcast_raw(nw_hub *hub, const void *data, size_t size)
{
    return to_every_worker(hub, EVENT_BROADCAST_RAW, data, size);
}

int nw_hub_post(nw_hub *hub, const void *data, size_t size)
{
    if (hub->type.on_post == NULL)
        return -1;
    return to_every_worker(hub, EVENT_POST, data, size);
}

int nw_hub_run(nw_hub *hub, nw_hub_callback on_job, nw_hub_callback on_finish, nw_hub_callback on_cleanup, void *privdata)
{
    /* only the thread that has the queue the workers answer to, and not
     * once nw_hub_release has begun: the hub is then no longer on its list */
    bool here = false;
    for (nw_hub *one = hubs_here; one; one = one->next) {
        if (one == hub)
            here = true;
    }
    if (!here)
        return -1;

    /* everything it takes first: every worker gets the job, or none does */
    struct run *run = malloc(sizeof(struct run));
    if (run == NULL)
        return -1;
    run->on_job = on_job;
    run->on_finish = on_finish;
    run->on_cleanup = on_cleanup;
    run->privdata = privdata;
    run->waiting = hub->thread_count;
    struct event *events = NULL;
    for (uint32_t i = 0; i < hub->thread_count; ++i) {
        struct event *event = event_new(EVENT_RUN, 0);
        if (event == NULL) {
            while (events) {
                struct event *next = events->next;
                event_drop(events);
                events = next;
            }
            free(run);
            return -1;
        }
        event->run = run;
        event->next = events;
        events = event;
    }
    for (uint32_t i = 0; i < hub->thread_count; ++i) {
        struct event *event = events;
        events = event->next;
        event->next = NULL;
        /* a job is not held back by queue_limit, and the workers are
         * there until the hub is released: this can't fail. if it did,
         * that worker would not be waited for */
        if (worker_queue(&hub->workers[i], event) < 0) {
            event_drop(event);
            run->waiting--;
        }
    }
    if (run->waiting == 0) {
        free(run);
        return -1;
    }
    return 0;
}

nw_hub *nw_hub_of(nw_ses *ses)
{
    /* a connection: its worker is the calling thread */
    if (current && current->svr == ses->svr)
        return current->hub;
    /* a listening session: the calling thread accepts for its hub */
    for (nw_hub *hub = hubs_here; hub; hub = hub->next) {
        if (hub->acceptor == ses->svr)
            return hub;
    }
    return NULL;
}

int nw_hub_index(nw_hub *hub)
{
    if (current && current->hub == hub)
        return current->index;
    return -1;
}

nw_svr *nw_hub_svr(nw_hub *hub)
{
    if (current && current->hub == hub)
        return current->svr;
    return NULL;
}
