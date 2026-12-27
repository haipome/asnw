/*
 * HTTP client on the loop: requests with the multi interface of libcurl,
 * many at a time, without threads of its own.
 */

# ifndef _NW_HTTP_CLT_H_
# define _NW_HTTP_CLT_H_

# include <stdint.h>
# include <stddef.h>
# include <stdbool.h>
# include <curl/curl.h>

# include "nw_loop.h"
# include "nw_timer.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * for the APIs a service calls often: https, keep-alive, many requests at a
 * time on one thread. libcurl does the protocol (TLS, HTTP/2, chunked,
 * proxies from the environment, the reuse of connections); its sockets and
 * its timer are watched on the loop of the thread that created the client
 * (CURLMOPT_SOCKETFUNCTION, CURLMOPT_TIMERFUNCTION), and that is where every
 * callback is called. a name is looked up by libcurl on a thread of its own
 * (AsynchDNS), not on the loop. a request that times out while its name is
 * looked up leaves that thread to itself with libcurl 7.87 and later; an
 * older one waits for the lookup to end, and the loop stands still.
 *
 * it is not to be used from another thread; with a nw_hub, every worker
 * creates a client of its own in on_thread_start. nw_req, for comparison,
 * makes a request now and then on a thread of its own, plain http only,
 * with nothing to link but asnw.
 *
 * a response with any status is a response: 404 and 500 come with
 * NW_HTTP_CLT_OK and their code. redirects are not followed, a 3xx is handed
 * back as it is.
 *
 * a request that failed or timed out after it was sent may have been done (a
 * POST ...): it is not sent again, the caller knows whether to try again.
 * libcurl does send again by itself in one case: a kept connection that the
 * server closes without a byte of an answer. it takes the request for one
 * the server never read, and sends it on a new connection, a POST too. a
 * server that did read it, and closed before it answered, then gets it
 * twice, while the callback is called once. what must not be done twice (an
 * order, a payment) carries an id of its own that the server knows it by.
 */

typedef struct nw_http_clt nw_http_clt;

typedef enum nw_http_clt_status {
    /* a response came: code, headers, body */
    NW_HTTP_CLT_OK,
    /* none came: no connection, a name not found, TLS refused, the
     * connection broken ... message says which */
    NW_HTTP_CLT_ERROR,
    /* none came in time: if it was sent, done or not, nobody knows */
    NW_HTTP_CLT_TIMEOUT,
    /* the body would have been bigger than max_body_size */
    NW_HTTP_CLT_TOO_BIG,
    /* the client is being released */
    NW_HTTP_CLT_SHUTDOWN,
} nw_http_clt_status;

typedef struct nw_http_clt_reply {
    nw_http_clt_status status;
    /* the status code of the response, 0 when none came */
    int code;
    /* "Name: value", in the order they came, NULL at the end; see
     * nw_http_clt_get_header */
    const char *const *headers;
    /* not '\0' terminated */
    const char *body;
    size_t body_size;
    /* what went wrong, "" with NW_HTTP_CLT_OK */
    const char *message;
} nw_http_clt_reply;

/* the reply and all it points to are only valid during the call */
typedef void (*nw_http_clt_callback)(nw_http_clt_reply *reply, void *privdata);

typedef struct nw_http_clt_req {
    /* "GET", "POST", "PUT", "DELETE" ..., in any case; NULL for GET. a
     * POST, PUT or PATCH without a body is sent with Content-Length: 0 */
    const char *method;
    /* http:// or https:// */
    const char *url;
    /* "Name: value", without a line break, NULL at the end; may be NULL */
    const char *const *headers;
    /* may be NULL. without a Content-Type of yours in headers, libcurl says
     * application/x-www-form-urlencoded, which a JSON body is not */
    const void *body;
    size_t body_size;
    /* seconds for the whole request, 0 for the timeout of the cfg */
    double timeout;
} nw_http_clt_req;

typedef struct nw_http_clt_cfg {
    /* connections open at a time, 0 for 64; to one host, 0 for 8. more
     * requests than that wait in libcurl for a connection, their time
     * counting */
    uint32_t max_connections;
    uint32_t max_host_connections;
    /* requests in flight, waiting ones included, 0 for 10000; beyond it
     * nw_http_clt_request returns -1 */
    uint32_t max_requests;
    /* seconds for a request, 0 for 10 */
    double timeout;
    /* bytes of a response body, 0 for 16 MB */
    size_t max_body_size;
    /* optional: a file of CA certificates to check servers with, in place
     * of the system ones */
    const char *ca_file;
    /* optional: what went wrong in libcurl outside of any request, for the
     * log */
    void (*on_error)(const char *message);
    /* optional: every request when it ends, with its status, the code of the
     * response (0 if none came), the seconds it took from nw_http_clt_request
     * on, its url and what went wrong ("" if nothing did): for the log of
     * slow or failed requests, or for counts of your own. called before the
     * callback */
    void (*on_done)(nw_http_clt_status status, int code, double seconds, const char *url, const char *message);
} nw_http_clt_cfg;

/* how it stands now: counts over time are on_done's */
typedef struct nw_http_clt_stats {
    uint32_t in_flight;
} nw_http_clt_stats;

/* a request, a socket of libcurl, inside the client */
struct nw_http_clt_request;
struct nw_http_clt_sock;

/* the fields are for reading only */
struct nw_http_clt {
    /* for the user */
    /* with the defaults filled in */
    nw_http_clt_cfg cfg;
    /* requests not ended yet, the ones waiting for a connection included */
    uint32_t in_flight;

    /* the rest is internal */
    struct ev_loop *loop;
    CURLM *multi;
    /* the copy cfg.ca_file points to */
    char *ca_file;
    /* the one timer libcurl asks for */
    nw_timer timer;
    struct nw_http_clt_request *requests;
    struct nw_http_clt_sock *socks;
    bool releasing;
};

/* return NULL if libcurl can't be set up or memory runs out. cfg is
 * copied */
nw_http_clt *nw_http_clt_create(nw_http_clt_cfg *cfg);

/* send a request; req and all it points to are copied. callback is called
 * once, on this thread, never inside this call. return 0, or -1 if url is
 * missing, a header holds a line break, too many are in flight, or libcurl
 * refuses it: callback is then not called */
int nw_http_clt_request(nw_http_clt *h, nw_http_clt_req *req, nw_http_clt_callback callback, void *privdata);

/* the value of a header of the reply, by name, case insensitive; the first
 * if it came several times, NULL if it did not come */
const char *nw_http_clt_get_header(nw_http_clt_reply *reply, const char *name);

void nw_http_clt_get_stats(nw_http_clt *h, nw_http_clt_stats *stats);

/* end every request in flight, with NW_HTTP_CLT_SHUTDOWN, and free the client.
 * not from a callback of it */
void nw_http_clt_release(nw_http_clt *h);

# ifdef __cplusplus
}
# endif

# endif
