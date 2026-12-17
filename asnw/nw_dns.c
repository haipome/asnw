/*
 * Name lookups: turn a host name into addresses without blocking the loop.
 */

# ifndef _GNU_SOURCE
# define _GNU_SOURCE     /* pthread_setname_np */
# endif

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <errno.h>
# include <netdb.h>
# include <pthread.h>

# include "nw_dns.h"
# include "nw_job.h"
# include "nw_loop.h"

struct nw_dns_query {
    char name[NW_DNS_MAX_NAME];
    uint16_t port;
    nw_dns_callback callback;
    void *privdata;
    /* set on the loop thread only */
    bool cancelled;
    /* the result, written by the resolver thread before it hands the
     * request back */
    int error;
    int sys_errno;
    uint32_t count;
    nw_addr addrs[NW_DNS_MAX_ADDRS];
};

/* the resolver threads of the calling loop thread */
static __thread nw_job *resolver;
/* the requests made and not ended yet (on_cleanup). each keeps the loop
 * of the thread from ending, the pool itself does not: nw_loop_run
 * returns once nothing else is left and no answer is to come */
static __thread uint32_t in_flight;
/* 0: NW_DNS_DEFAULT_THREADS */
static __thread uint32_t thread_count;

/* on a resolver thread */
static void on_job(nw_job_entry *entry, void *privdata)
{
    struct nw_dns_query *query = entry->request;
    char port[8];
    snprintf(port, sizeof(port), "%u", query->port);

    struct addrinfo hints;
    struct addrinfo *list = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    /* one entry per address, not one per socket type */
    hints.ai_socktype = SOCK_STREAM;
    query->error = getaddrinfo(query->name, port, &hints, &list);
    if (query->error != 0) {
        query->sys_errno = errno;
        return;
    }

    for (struct addrinfo *ai = list; ai && query->count < NW_DNS_MAX_ADDRS; ai = ai->ai_next) {
        nw_addr *addr = &query->addrs[query->count];
        if (ai->ai_family == AF_INET && ai->ai_addrlen == sizeof(addr->in)) {
            memcpy(&addr->in, ai->ai_addr, sizeof(addr->in));
        } else if (ai->ai_family == AF_INET6 && ai->ai_addrlen == sizeof(addr->in6)) {
            memcpy(&addr->in6, ai->ai_addr, sizeof(addr->in6));
        } else {
            continue;
        }
        addr->family = ai->ai_family;
        addr->addrlen = ai->ai_addrlen;
        query->count++;
    }
    freeaddrinfo(list);
    if (query->count == 0)
        query->error = EAI_NONAME;
}

/* back on the loop thread */
static void on_finish(nw_job_entry *entry)
{
    struct nw_dns_query *query = entry->request;
    if (query->cancelled)
        return;
    if (query->error == EAI_SYSTEM)
        errno = query->sys_errno;
    query->callback(query->error, query->error ? NULL : query->addrs, query->count, query->privdata);
}

/* answered, cancelled or never run: the request ends here */
static void on_cleanup(nw_job_entry *entry)
{
    free(entry->request);
    ev_unref(nw_default_loop);
    in_flight--;
}

static void resolver_release(void)
{
    if (resolver) {
        /* the unref of resolver_init is given back before its wakeup is
         * stopped; on_cleanup takes back the ref of each request left */
        ev_ref(resolver->loop);
        nw_job_release(resolver);
        resolver = NULL;
    }
}

/* a name of their own in top -H, not the one of the loop thread that
 * started them */
static int on_thread_start(void *privdata)
{
    pthread_setname_np(pthread_self(), "nw_dns");
    return 0;
}

/* in the child of a fork, on the thread that forked: the resolver threads
 * did not come along. forget them, so that the next lookup starts threads
 * of its own and nw_loop_release does not wait for ones that are not
 * there. their memory stays, and lookups that were on their way are not
 * answered */
static nw_job *left_by_fork;

static void on_fork_child(void)
{
    /* kept where it can be found, not lost: freeing it would wait for the
     * threads. its wakeup leaves the loop: it came along set if a result
     * was handed back before the fork, and libev looks at every async of
     * a forked loop, so on_wakeup would deliver the result of the parent
     * here, under a lock that a thread left behind may hold for ever */
    if (resolver) {
        ev_ref(resolver->loop);
        ev_async_stop(resolver->loop, &resolver->wakeup);
        left_by_fork = resolver;
        /* nor do those on their way keep the loop running here */
        while (in_flight > 0) {
            ev_unref(resolver->loop);
            in_flight--;
        }
    }
    resolver = NULL;
}

static pthread_once_t fork_once = PTHREAD_ONCE_INIT;

static void watch_fork(void)
{
    pthread_atfork(NULL, NULL, on_fork_child);
}

static int resolver_init(void)
{
    if (resolver)
        return 0;
    pthread_once(&fork_once, watch_fork);
    nw_job_type type;
    memset(&type, 0, sizeof(type));
    type.on_thread_start = on_thread_start;
    type.on_job = on_job;
    type.on_finish = on_finish;
    type.on_cleanup = on_cleanup;
    resolver = nw_job_create(thread_count ? thread_count : NW_DNS_DEFAULT_THREADS, &type, NULL);
    if (resolver == NULL)
        return -1;
    /* an idle pool does not keep nw_loop_run from returning, a request on
     * its way does: see in_flight */
    ev_unref(resolver->loop);
    /* the threads go when the loop of this thread goes */
    if (nw_loop_at_release(resolver_release) < 0) {
        resolver_release();
        return -1;
    }
    return 0;
}

int nw_dns_set_threads(uint32_t count)
{
    if (count == 0 || count > NW_DNS_MAX_THREADS || resolver)
        return -1;
    thread_count = count;
    return 0;
}

nw_dns_query *nw_dns_resolve(const char *name, uint16_t port, nw_dns_callback callback, void *privdata)
{
    size_t len = strlen(name);
    if (len == 0 || len >= NW_DNS_MAX_NAME)
        return NULL;
    if (resolver_init() < 0)
        return NULL;

    struct nw_dns_query *query = malloc(sizeof(struct nw_dns_query));
    if (query == NULL)
        return NULL;
    memset(query, 0, sizeof(struct nw_dns_query));
    memcpy(query->name, name, len);
    query->port = port;
    query->callback = callback;
    query->privdata = privdata;
    if (nw_job_add(resolver, 0, query) < 0) {
        free(query);
        return NULL;
    }
    ev_ref(resolver->loop);
    in_flight++;
    return query;
}

void nw_dns_cancel(nw_dns_query *query)
{
    query->cancelled = true;
}

const char *nw_dns_strerror(int error)
{
    if (error == EAI_SYSTEM) {
        static __thread char text[80];
        snprintf(text, sizeof(text), "%m");
        return text;
    }
    return gai_strerror(error);
}
