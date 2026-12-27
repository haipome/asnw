/*
 * Name lookups: turn a host name into addresses without blocking the loop.
 */

# ifndef _NW_DNS_H_
# define _NW_DNS_H_

# include <stdint.h>

# include "nw_sock.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * nw_dns resolves a host name with the resolver of the system
 * (getaddrinfo: /etc/hosts, the name servers of /etc/resolv.conf, the
 * search domains, ipv4 and ipv6 in the order the system prefers), so a
 * name means here what it means for every other program on the machine.
 *
 * the system resolver blocks, sometimes for many seconds when a name
 * server does not answer. it is therefore run on a few threads of its own
 * (NW_DNS_DEFAULT_THREADS per loop thread unless nw_dns_set_threads says
 * otherwise, started when first needed, named "nw_dns" in top -H) and the
 * result comes back as a callback on the loop thread.
 *
 * nw_clt uses this for a server given by name, see nw_clt.h: you only
 * need nw_dns directly for names of your own.
 *
 * a lookup that hangs can't be interrupted: it keeps one of the threads
 * busy until the system gives up, and releasing the loop of a thread
 * (nw_loop_release) waits for the lookups that are running.
 */

# define NW_DNS_DEFAULT_THREADS 2
# define NW_DNS_MAX_THREADS     64
/* longest host name, with the terminating 0 */
# define NW_DNS_MAX_NAME    256
/* a name with more addresses than this gets the first ones */
# define NW_DNS_MAX_ADDRS    16

typedef struct nw_dns_query nw_dns_query;

/*
 * the result of nw_dns_resolve, called once on the loop thread.
 * error is 0 and addrs holds count (at least 1) addresses, in the order
 * to try them, each with the port asked for; or error is not 0, see
 * nw_dns_strerror, and there are none.
 * addrs is only valid during the call, and the query is over: don't
 * cancel it any more.
 */
typedef void (*nw_dns_callback)(int error, nw_addr *addrs, uint32_t count, void *privdata);

/* resolve name, a host name or a numeric ipv4 / ipv6 address. port is put
 * into the addresses. return the query, for nw_dns_cancel, or NULL if name is
 * empty or too long or memory or threads can't be had; then callback is
 * not called */
nw_dns_query *nw_dns_resolve(const char *name, uint16_t port, nw_dns_callback callback, void *privdata);

/* forget a query that has not been answered yet: its callback will not
 * be called. to be called on the thread that made the query */
void nw_dns_cancel(nw_dns_query *query);

/*
 * the number of resolver threads of the calling loop thread, 1 to
 * NW_DNS_MAX_THREADS, in place of NW_DNS_DEFAULT_THREADS: more when
 * lookups that hang (a name server that does not answer) could keep them
 * all busy, and the other lookups waiting, those of nw_clt included. it is
 * taken while the threads are not running: before the first lookup of the
 * thread, or after nw_loop_release, which stops them; the next lookup
 * starts that many, and the number stays for the thread until it is set
 * again.
 * return -1 if count is out of range or the threads are running.
 */
int nw_dns_set_threads(uint32_t count);

/* what an error given to the callback means, for your log */
const char *nw_dns_strerror(int error);

# ifdef __cplusplus
}
# endif

# endif
