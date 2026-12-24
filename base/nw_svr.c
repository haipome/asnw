/*
 * Server, listens on one or more addresses.
 */

# include <math.h>
# include <stdlib.h>
# include <stdio.h>
# include <string.h>
# include <unistd.h>
# include <arpa/inet.h>

# include "nw_svr.h"

/* how long a connection that is shutting down is given to hang up, once
 * everything is out */
# define NW_SVR_LINGER_TIME     2.0
/* and before that: how long it may take nothing of what is still queued */
# define NW_SVR_STALL_TIME      10.0
/* the timeout timer normally runs once a second, faster if a timeout is
 * shorter than that asks for, but not faster than this */
# define NW_SVR_TIMER_INTERVAL  1.0
# define NW_SVR_TIMER_MIN       0.05
/* seconds between two looks at what the server has no use for any more.
 * a test may build the library with another value */
# ifndef NW_SVR_SHRINK_INTERVAL
# define NW_SVR_SHRINK_INTERVAL 60.0
# endif

static void on_error(nw_ses *ses, const char *msg);
static void on_timer(nw_timer *timer, void *privdata);
static void proxy_error(nw_ses *ses, const char *msg);

/* how often the connections have to be looked at for a timeout of
 * `period` seconds to be noticed in time */
static double interval_for(double period)
{
    double interval = NW_SVR_TIMER_INTERVAL;
    if (period < 2 * interval)
        interval = period / 2;
    if (interval < NW_SVR_TIMER_MIN)
        interval = NW_SVR_TIMER_MIN;
    return interval;
}

static void set_timer(nw_svr *svr, double interval)
{
    nw_timer_stop(&svr->timer);
    nw_timer_set(&svr->timer, interval, true, on_timer, svr);
    nw_timer_start(&svr->timer);
    svr->timer_interval = interval;
}

/* a connection that is shutting down has until then to take some more of
 * what is queued or, with all of it out, to hang up */
static void set_close_deadline(nw_ses *ses)
{
    ses->close_pending = ses->write_pending;
    ses->close_deadline = nw_loop_monotonic() + (ses->write_pending > 0 ? NW_SVR_STALL_TIME : NW_SVR_LINGER_TIME);
}

/* walk the connections: close the ones done shutting down, report the ones
 * whose idle timeout or deadline has passed. the shortest timeout still in
 * force decides when to look again, so the timer follows the connections of
 * the moment and stops when none of them needs it */
static void on_timer(nw_timer *timer, void *privdata)
{
    nw_svr *svr = privdata;
    double now = nw_loop_monotonic();
    double shortest = INFINITY;

    /* timeouts set by the callbacks below are taken into account at the
     * end, see need_timer */
    svr->in_sweep = true;
    svr->sweep_shortest = INFINITY;

    nw_svr_iterator iter;
    nw_ses *ses;
    /* connections waiting for their PROXY protocol header */
    if (svr->proxy_dict) {
        nw_dict_iter_init(&iter.iter, svr->proxy_dict);
        while ((ses = nw_svr_next(&iter)) != NULL) {
            if (now >= ses->deadline)
                proxy_error(ses, "no header in time");
            else if (NW_SVR_PROXY_TIMEOUT < shortest)
                shortest = NW_SVR_PROXY_TIMEOUT;
        }
    }
    nw_svr_iter_init(&iter, svr);
    while ((ses = nw_svr_next(&iter)) != NULL) {
        if (ses->closing) {
            /* some more went out since the last look: it gets its time anew */
            if (ses->write_pending != ses->close_pending)
                set_close_deadline(ses);
            if (now >= ses->close_deadline) {
                nw_svr_close(svr, ses);
            } else if (NW_SVR_LINGER_TIME < shortest) {
                shortest = NW_SVR_LINGER_TIME;
            }
            continue;
        }
        bool expired = false;
        if (ses->deadline > 0) {
            if (now >= ses->deadline) {
                ses->deadline = 0;
                expired = true;
            } else if (ses->deadline_span < shortest) {
                shortest = ses->deadline_span;
            }
        }
        if (ses->idle_timeout > 0) {
            /* silent since the last data, or since the timeout last fired */
            double since = ses->active_time > ses->idle_mark ? ses->active_time : ses->idle_mark;
            if (now - since >= ses->idle_timeout) {
                ses->idle_mark = now;
                expired = true;
            }
            /* if it stays open it times out again one period later */
            if (ses->idle_timeout < shortest)
                shortest = ses->idle_timeout;
        }
        if (!expired)
            continue;
        if (svr->type.on_timeout) {
            svr->type.on_timeout(ses);
        } else {
            on_error(ses, "timeout");
        }
    }

    svr->in_sweep = false;
    if (svr->sweep_shortest < shortest)
        shortest = svr->sweep_shortest;
    if (shortest == INFINITY) {
        /* nothing to watch: the next connection that needs it starts it again */
        nw_timer_stop(&svr->timer);
        svr->timer_interval = 0;
        return;
    }
    double interval = interval_for(shortest);
    if (interval != svr->timer_interval)
        set_timer(svr, interval);
}

/* a connection got a timeout of `period` seconds: make sure the timer
 * runs, and often enough for it */
static void need_timer(nw_svr *svr, double period)
{
    if (svr->in_sweep) {
        /* the walk in progress sets the timer when it is done */
        if (period < svr->sweep_shortest)
            svr->sweep_shortest = period;
        return;
    }
    double interval = interval_for(period);
    if (nw_timer_active(&svr->timer) && svr->timer_interval <= interval)
        return;
    set_timer(svr, interval);
}

static int create_socket(int family, int sock_type, bool reuse_port)
{
    int sockfd = socket(family, sock_type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (sockfd < 0)
        return -1;
    if (nw_sock_set_reuse_addr(sockfd) < 0) {
        close(sockfd);
        return -1;
    }
    /* the kernel has it for tcp and udp only */
    if (reuse_port && (family == AF_INET || family == AF_INET6)) {
        if (nw_sock_set_reuse_port(sockfd) < 0) {
            close(sockfd);
            return -1;
        }
    }
    if (sock_type == SOCK_STREAM && (family == AF_INET || family == AF_INET6)) {
        if (nw_sock_set_no_delay(sockfd) < 0) {
            close(sockfd);
            return -1;
        }
    }

    return sockfd;
}

/* best effort: a refused buffer size is not a reason to drop the connection */
static void set_socket_option(nw_svr *svr, int sockfd)
{
    if (svr->read_mem > 0)
        nw_sock_set_recv_buf(sockfd, svr->read_mem);
    if (svr->write_mem > 0)
        nw_sock_set_send_buf(sockfd, svr->write_mem);
}

static void on_error(nw_ses *ses, const char *msg)
{
    nw_svr *svr = ses->svr;
    if (svr->type.on_error_msg)
        svr->type.on_error_msg(ses, msg);
    if (ses->ses_type == NW_SES_TYPE_COMMON)
        nw_svr_close(svr, ses);
}

static void on_close(nw_ses *ses)
{
    nw_svr *svr = ses->svr;
    if (ses->ses_type == NW_SES_TYPE_COMMON)
        nw_svr_close(svr, ses);
}

static void on_recv_fd(nw_ses *ses, int fd)
{
    close(fd);
}

/* the single place that frees a server; also used on a half built one */
static void svr_free(nw_svr *svr)
{
    if (svr->binds) {
        for (uint32_t i = 0; i < svr->bind_count; ++i) {
            nw_ses *ses = &svr->binds[i];
            if (ses->write_buf != NULL)
                nw_ses_release(ses);
            free(ses->local_addr);
        }
        free(svr->binds);
    }
    if (svr->ses_dict)
        nw_dict_release(svr->ses_dict);
    if (svr->proxy_dict)
        nw_dict_release(svr->proxy_dict);
    /* sessions hand their bufs back to the pool, so the pool goes last */
    if (svr->ses_cache)
        nw_cache_release(svr->ses_cache);
    if (svr->buf_pool)
        nw_buf_pool_release(svr->buf_pool);
    free(svr);
}

/* a connection that is in ses_dict and started: count it, give it its
 * callbacks and timeout, tell the application */
static void open_clt(nw_svr *svr, nw_ses *clt)
{
    clt->decode_pkg  = svr->type.decode_pkg;
    clt->on_recv_pkg = svr->type.on_recv_pkg;
    clt->on_error    = on_error;
    clt->on_drain    = svr->type.on_drain;
    svr->ses_count++;
    clt->idle_timeout = svr->idle_timeout;
    if (clt->idle_timeout > 0)
        need_timer(svr, clt->idle_timeout);
    if (svr->type.on_open)
        svr->type.on_open(clt);
}

/*
 * the PROXY protocol (www.haproxy.org/download/2.0/doc/proxy-protocol.txt):
 * version 1 is a line of text, version 2 a binary header with a signature
 * of its own. decode_pkg and on_recv_pkg of a connection that waits for
 * it
 */
static const char proxy_v2_sig[12] = "\r\n\r\n\0\r\nQUIT\n";
# define PROXY_V1_MAX 107

static int proxy_decode(nw_ses *ses, void *data, size_t max)
{
    const uint8_t *p = data;
    if (memcmp(p, proxy_v2_sig, max < 12 ? max : 12) == 0) {
        if (max < 16)
            return 0;
        /* version 2, the command LOCAL or PROXY */
        if ((p[12] >> 4) != 2 || (p[12] & 0x0f) > 1)
            return -1;
        size_t size = 16 + ((size_t)p[14] << 8 | p[15]);
        return max < size ? 0 : (int)size;
    }
    if (memcmp(p, "PROXY ", max < 6 ? max : 6) == 0) {
        size_t limit = max < PROXY_V1_MAX ? max : PROXY_V1_MAX;
        for (size_t i = 0; i + 1 < limit; ++i) {
            if (p[i] == '\r' && p[i + 1] == '\n')
                return i + 2;
        }
        return max < PROXY_V1_MAX ? 0 : -1;
    }
    return -1;
}

static bool set_inet(nw_addr *addr, int family, const void *ip, uint16_t port)
{
    memset(addr, 0, sizeof(nw_addr));
    addr->family = family;
    if (family == AF_INET) {
        addr->addrlen = sizeof(struct sockaddr_in);
        addr->in.sin_family = AF_INET;
        memcpy(&addr->in.sin_addr, ip, 4);
        addr->in.sin_port = htons(port);
    } else {
        addr->addrlen = sizeof(struct sockaddr_in6);
        addr->in6.sin6_family = AF_INET6;
        memcpy(&addr->in6.sin6_addr, ip, 16);
        addr->in6.sin6_port = htons(port);
    }
    return true;
}

/* a port of version 1: 0 .. 65535, digits only, no leading zero */
static bool v1_port(const char *s, size_t size, uint16_t *port)
{
    if (size == 0 || size > 5 || (size > 1 && s[0] == '0'))
        return false;
    uint32_t value = 0;
    for (size_t i = 0; i < size; ++i) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        value = value * 10 + (s[i] - '0');
    }
    if (value > 65535)
        return false;
    *port = value;
    return true;
}

/* the address of the client from a complete header. false if the header is
 * not valid; true with addr->family 0 if it has no address to tell */
static bool proxy_parse(const uint8_t *p, size_t size, nw_addr *addr)
{
    memset(addr, 0, sizeof(nw_addr));
    if (size >= 16 && memcmp(p, proxy_v2_sig, 12) == 0) {
        size_t len = size - 16;
        const uint8_t *a = p + 16;
        if ((p[12] & 0x0f) == 0)
            return true;                    /* LOCAL */
        switch (p[13]) {
        case 0x11:                          /* TCP over IPv4 */
            if (len < 12)
                return false;
            return set_inet(addr, AF_INET, a, (uint16_t)(a[8] << 8 | a[9]));
        case 0x21:                          /* TCP over IPv6 */
            if (len < 36)
                return false;
            return set_inet(addr, AF_INET6, a, (uint16_t)(a[32] << 8 | a[33]));
        case 0x00:                          /* UNSPEC */
            return true;
        default:
            /* udp, unix: not what a stream bind gets */
            return false;
        }
    }

    /* "PROXY TCP4 <src> <dst> <srcport> <dstport>\r\n", "PROXY UNKNOWN ..." */
    char line[PROXY_V1_MAX + 1];
    if (size < 8 || size > PROXY_V1_MAX)
        return false;
    memcpy(line, p, size - 2);
    line[size - 2] = '\0';
    if (strncmp(line, "PROXY UNKNOWN", 13) == 0 && (line[13] == '\0' || line[13] == ' '))
        return true;
    const char *fields[6];
    size_t sizes[6];
    int count = 0;
    char *pos = line;
    while (count < 6) {
        char *space = strchr(pos, ' ');
        fields[count] = pos;
        sizes[count] = space ? (size_t)(space - pos) : strlen(pos);
        count++;
        if (space == NULL)
            break;
        pos = space + 1;
    }
    if (count != 6 || strchr(fields[5], ' ') != NULL)
        return false;
    int family;
    if (sizes[1] == 4 && memcmp(fields[1], "TCP4", 4) == 0)
        family = AF_INET;
    else if (sizes[1] == 4 && memcmp(fields[1], "TCP6", 4) == 0)
        family = AF_INET6;
    else
        return false;
    char ip_text[INET6_ADDRSTRLEN];
    if (sizes[2] == 0 || sizes[2] >= sizeof(ip_text))
        return false;
    memcpy(ip_text, fields[2], sizes[2]);
    ip_text[sizes[2]] = '\0';
    uint8_t ip[16];
    uint8_t dst[16];
    char dst_text[INET6_ADDRSTRLEN];
    uint16_t port, dst_port;
    if (sizes[3] == 0 || sizes[3] >= sizeof(dst_text))
        return false;
    memcpy(dst_text, fields[3], sizes[3]);
    dst_text[sizes[3]] = '\0';
    if (inet_pton(family, ip_text, ip) != 1 || inet_pton(family, dst_text, dst) != 1)
        return false;
    if (!v1_port(fields[4], sizes[4], &port) || !v1_port(fields[5], sizes[5], &dst_port))
        return false;
    return set_inet(addr, family, ip, port);
}

static void proxy_recv(nw_ses *ses, void *data, size_t size)
{
    nw_svr *svr = ses->svr;
    nw_addr addr;
    if (!proxy_parse(data, size, &addr)) {
        proxy_error(ses, "bad header");
        return;
    }
    if (addr.family != 0)
        memcpy(&ses->peer_addr, &addr, sizeof(nw_addr));
    nw_dict_del(svr->proxy_dict, ses->id);
    if (nw_dict_add(svr->ses_dict, ses->id, ses) < 0) {
        /* not in either dict: close it as a connection that never opened */
        nw_dict_add(svr->proxy_dict, ses->id, ses);
        proxy_error(ses, "out of memory");
        return;
    }
    ses->proxy_pending = false;
    ses->proxied = true;
    ses->deadline = 0;
    /* what came behind the header goes to decode_pkg of the server, in the
     * same turn: nw_ses reads ses->decode_pkg again for every message */
    open_clt(svr, ses);
}

/* a connection that never opened: say why, and close it without on_close */
static void proxy_error(nw_ses *ses, const char *msg)
{
    nw_svr *svr = ses->svr;
    if (svr->type.on_error_msg) {
        char text[128];
        snprintf(text, sizeof(text), "proxy protocol: %s", msg);
        svr->type.on_error_msg(ses, text);
    }
    nw_svr_close(svr, ses);
}

static int svr_add_clt(nw_ses *ses, int sockfd, nw_addr *peer_addr)
{
    nw_svr *svr = ses->svr;
    set_socket_option(svr, sockfd);

    void *privdata = NULL;
    if (svr->type.on_privdata_alloc) {
        privdata = svr->type.on_privdata_alloc(svr);
        if (privdata == NULL)
            return -1;
    }

    nw_ses *clt = nw_cache_alloc(svr->ses_cache);
    if (clt == NULL) {
        if (privdata)
            svr->type.on_privdata_free(svr, privdata);
        return -1;
    }
    memset(clt, 0, sizeof(nw_ses));
    if (nw_ses_init(clt, nw_default_loop, svr->buf_pool, svr->buf_limit, NW_SES_TYPE_COMMON) < 0) {
        nw_cache_free(svr->ses_cache, clt);
        if (privdata)
            svr->type.on_privdata_free(svr, privdata);
        return -1;
    }
    memcpy(&clt->peer_addr, peer_addr, sizeof(nw_addr));
    clt->local_addr   = ses->local_addr;
    clt->sockfd      = sockfd;
    clt->sock_type   = ses->sock_type;
    clt->privdata    = privdata;
    clt->svr         = svr;

    clt->id = svr->id_start++;
    if (clt->id == 0)
        clt->id = svr->id_start++;
    /* behind a load balancer it waits for its header first, in proxy_dict
     * only, where nothing of the application sees it. with proxy_trusted,
     * only the connections of a trusted proxy do; the others came straight */
    bool proxy = svr->proxy_protocol && clt->sock_type == SOCK_STREAM &&
        (svr->type.proxy_trusted == NULL || svr->type.proxy_trusted(clt));
    if (nw_dict_add(proxy ? svr->proxy_dict : svr->ses_dict, clt->id, clt) < 0) {
        /* nothing else knows this session yet, undo it. sockfd is closed
         * by the caller, as for every failure of this function */
        clt->sockfd = -1;
        nw_ses_release(clt);
        nw_cache_free(svr->ses_cache, clt);
        if (privdata)
            svr->type.on_privdata_free(svr, privdata);
        return -1;
    }
    clt->on_recv_fd  = svr->type.on_recv_fd == NULL ? on_recv_fd : svr->type.on_recv_fd;
    clt->on_close    = on_close;
    clt->active_time = nw_loop_monotonic();

    if (proxy) {
        clt->proxy_pending = true;
        clt->decode_pkg  = proxy_decode;
        clt->on_recv_pkg = proxy_recv;
        clt->on_error    = proxy_error;
        clt->deadline = clt->active_time + NW_SVR_PROXY_TIMEOUT;
        clt->deadline_span = NW_SVR_PROXY_TIMEOUT;
        need_timer(svr, NW_SVR_PROXY_TIMEOUT);
        nw_ses_start(clt);
        return 0;
    }
    nw_ses_start(clt);
    open_clt(svr, clt);
    return 0;
}

static int on_accept(nw_ses *ses, int sockfd, nw_addr *peer_addr)
{
    nw_svr *svr = ses->svr;
    if (svr->type.on_accept)
        return svr->type.on_accept(ses, sockfd, peer_addr);
    return svr_add_clt(ses, sockfd, peer_addr);
}

int nw_svr_add_fd(nw_svr *svr, int fd)
{
    nw_addr peer_addr;
    if (nw_sock_peer_addr(fd, &peer_addr) < 0)
        return -1;
    /* it comes from somewhere else: make it what an accepted one is */
    if (nw_sock_set_nonblock(fd) < 0 || nw_sock_set_cloexec(fd) < 0)
        return -1;
    /* the first bind of its kind: same family, same type of socket */
    int sock_type;
    socklen_t len = sizeof(sock_type);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &sock_type, &len) < 0)
        return -1;
    nw_ses *ses = NULL;
    for (uint32_t i = 0; i < svr->bind_count; ++i) {
        if (peer_addr.family == svr->binds[i].local_addr->family && sock_type == svr->binds[i].sock_type) {
            ses = &svr->binds[i];
            break;
        }
    }
    if (ses == NULL)
        return -1;
    return svr_add_clt(ses, fd, &peer_addr);
}

int nw_svr_add_accepted_fd(nw_svr *svr, uint32_t bind_index, int fd, nw_addr *peer_addr)
{
    if (bind_index >= svr->bind_count)
        return -1;
    nw_ses *ses = &svr->binds[bind_index];
    if (ses->sock_type == SOCK_DGRAM)
        return -1;
    return svr_add_clt(ses, fd, peer_addr);
}

/* once a minute, give back the bufs and sessions left over from a busier
 * time: as many free ones stay as are in use, and the shrink functions keep
 * at least 64. from a timer, because nothing may be freed while a callback of
 * a connection is running, see nw_buf.h */
static void on_shrink_timer(nw_timer *timer, void *privdata)
{
    nw_svr *svr = privdata;
    nw_buf_pool_shrink(svr->buf_pool, svr->buf_pool->used);
    nw_cache_shrink(svr->ses_cache, svr->ses_cache->used);
}

nw_svr *nw_svr_create(nw_svr_cfg *cfg, nw_svr_type *type, void *privdata)
{
    nw_loop_init();

    if (cfg->bind_count == 0)
        return NULL;
    if (cfg->max_pkg_size == 0)
        return NULL;
    if (type->decode_pkg == NULL)
        return NULL;
    if (type->on_recv_pkg == NULL)
        return NULL;
    if (type->on_privdata_alloc && !type->on_privdata_free)
        return NULL;
    /* a name is for a client to look up, not something to listen on */
    for (uint32_t i = 0; i < cfg->bind_count; ++i) {
        if (cfg->binds[i].addr.family == NW_SOCK_AF_NAME)
            return NULL;
    }

    nw_svr *svr = malloc(sizeof(nw_svr));
    if (svr == NULL)
        return NULL;
    memset(svr, 0, sizeof(nw_svr));
    svr->type = *type;
    svr->bind_count = cfg->bind_count;
    svr->binds = calloc(svr->bind_count, sizeof(nw_ses));
    if (svr->binds == NULL) {
        svr_free(svr);
        return NULL;
    }
    svr->buf_pool = nw_buf_pool_create(cfg->max_pkg_size);
    if (svr->buf_pool == NULL) {
        svr_free(svr);
        return NULL;
    }
    svr->ses_cache = nw_cache_create(sizeof(nw_ses));
    if (svr->ses_cache == NULL) {
        svr_free(svr);
        return NULL;
    }
    svr->ses_dict = nw_dict_create(0);
    if (svr->ses_dict == NULL) {
        svr_free(svr);
        return NULL;
    }
    if (cfg->proxy_protocol) {
        svr->proxy_protocol = true;
        svr->proxy_dict = nw_dict_create(0);
        if (svr->proxy_dict == NULL) {
            svr_free(svr);
            return NULL;
        }
    }
    svr->idle_timeout = cfg->idle_timeout > 0 ? cfg->idle_timeout : 0;
    svr->buf_limit = cfg->buf_limit;
    svr->read_mem = cfg->read_mem;
    svr->write_mem = cfg->write_mem;
    svr->privdata = privdata;
    for (uint32_t i = 0; i < svr->bind_count; ++i) {
        nw_ses *ses = &svr->binds[i];
        int sockfd = create_socket(cfg->binds[i].addr.family, cfg->binds[i].sock_type, cfg->reuse_port);
        if (sockfd < 0) {
            svr_free(svr);
            return NULL;
        }
        nw_addr *local_addr = malloc(sizeof(nw_addr));
        if (local_addr == NULL) {
            close(sockfd);
            svr_free(svr);
            return NULL;
        }
        memcpy(local_addr, &cfg->binds[i].addr, sizeof(nw_addr));
        if (nw_ses_init(ses, nw_default_loop, svr->buf_pool, svr->buf_limit, NW_SES_TYPE_SERVER) < 0) {
            close(sockfd);
            free(local_addr);
            svr_free(svr);
            return NULL;
        }
        ses->sockfd      = sockfd;
        ses->sock_type   = cfg->binds[i].sock_type;
        ses->local_addr   = local_addr;
        ses->svr         = svr;

        ses->on_accept   = on_accept;
        ses->decode_pkg  = type->decode_pkg;
        ses->on_recv_pkg = type->on_recv_pkg;
        ses->on_recv_fd  = type->on_recv_fd == NULL ? on_recv_fd : type->on_recv_fd;
        ses->on_error    = on_error;
        ses->on_close    = on_close;

        if (cfg->binds[i].sock_type == SOCK_DGRAM) {
            ses->peer_addr.family = local_addr->family;
            ses->peer_addr.addrlen = local_addr->addrlen;
            set_socket_option(svr, sockfd);
        }
    }

    /* from create to release, started or not: the servers of a nw_hub never
     * are. unref, so that the loop does not run for its sake */
    nw_timer_set(&svr->shrink_timer, NW_SVR_SHRINK_INTERVAL, true, on_shrink_timer, svr);
    nw_timer_start(&svr->shrink_timer);
    ev_unref(svr->shrink_timer.loop);

    return svr;
}

int nw_svr_start(nw_svr *svr)
{
    for (uint32_t i = 0; i < svr->bind_count; ++i) {
        nw_ses *ses = &svr->binds[i];
        if (nw_ses_bind(ses, ses->local_addr) < 0)
            return -1;
        if (nw_ses_start(ses) < 0)
            return -1;
    }

    return 0;
}

int nw_svr_stop(nw_svr *svr)
{
    for (uint32_t i = 0; i < svr->bind_count; ++i) {
        if (nw_ses_stop(&svr->binds[i]) < 0)
            return -1;
    }
    return 0;
}

void nw_svr_release(nw_svr *svr)
{
    nw_svr_stop(svr);
    /* undo the unref of nw_svr_create */
    ev_ref(svr->shrink_timer.loop);
    nw_timer_stop(&svr->shrink_timer);
    nw_svr_iterator iter;
    nw_ses *curr;
    if (svr->proxy_dict) {
        nw_dict_iter_init(&iter.iter, svr->proxy_dict);
        while ((curr = nw_svr_next(&iter)) != NULL)
            nw_svr_close(svr, curr);
    }
    nw_svr_iter_init(&iter, svr);
    while ((curr = nw_svr_next(&iter)) != NULL)
        nw_svr_close(svr, curr);
    /* last: an on_close above may have started it again, with a shutdown
     * or a timeout set on a connection that was still open */
    nw_timer_stop(&svr->timer);
    svr_free(svr);
}

void nw_svr_close(nw_svr *svr, nw_ses *ses)
{
    if (ses->id == 0)
        return;
    if (ses->ses_type != NW_SES_TYPE_COMMON)
        return;

    if (ses->proxy_pending) {
        /* it never opened: no on_close, only its privdata to free */
        if (nw_dict_del(svr->proxy_dict, ses->id) < 0)
            return;
        ses->proxy_pending = false;
        ses->closing = true;
        nw_ses_stop(ses);
        if (ses->privdata && svr->type.on_privdata_free)
            svr->type.on_privdata_free(svr, ses->privdata);
        nw_ses_release(ses);
        nw_cache_free(svr->ses_cache, ses);
        return;
    }

    /* take the connection out of the server BEFORE telling the application:
     * whatever on_close does (send on it, close it again, close others that
     * look for it) cannot get back in here for it */
    if (nw_dict_del(svr->ses_dict, ses->id) < 0)
        return;
    svr->ses_count--;
    ses->closing = true;
    nw_ses_stop(ses);

    if (svr->type.on_close)
        svr->type.on_close(ses);
    if (ses->privdata && svr->type.on_privdata_free)
        svr->type.on_privdata_free(svr, ses->privdata);
    nw_ses_release(ses);
    nw_cache_free(svr->ses_cache, ses);
}

nw_ses *nw_svr_get(nw_svr *svr, uint64_t id)
{
    return nw_dict_get(svr->ses_dict, id);
}

int nw_svr_send(nw_svr *svr, uint64_t id, const void *data, size_t size)
{
    nw_ses *ses = nw_svr_get(svr, id);
    if (ses == NULL)
        return -1;
    return nw_ses_send(ses, data, size);
}

int nw_svr_close_id(nw_svr *svr, uint64_t id)
{
    nw_ses *ses = nw_svr_get(svr, id);
    if (ses == NULL)
        return -1;
    nw_svr_close(svr, ses);
    return 0;
}

int nw_svr_shutdown_id(nw_svr *svr, uint64_t id)
{
    nw_ses *ses = nw_svr_get(svr, id);
    if (ses == NULL)
        return -1;
    nw_svr_shutdown(svr, ses);
    return 0;
}

int nw_svr_broadcast(nw_svr *svr, const void *data, size_t size)
{
    int count = 0;
    nw_svr_iterator iter;
    nw_ses *ses;
    nw_svr_iter_init(&iter, svr);
    while ((ses = nw_svr_next(&iter)) != NULL) {
        if (nw_ses_send(ses, data, size) == 0)
            count++;
    }
    return count;
}

void nw_svr_iter_init(nw_svr_iterator *iter, nw_svr *svr)
{
    nw_dict_iter_init(&iter->iter, svr->ses_dict);
}

nw_ses *nw_svr_next(nw_svr_iterator *iter)
{
    /* connections closed since the iterator got here (by a callback of the
     * loop that is running) are skipped: a closed session has lost its id */
    nw_dict_entry *entry;
    while ((entry = nw_dict_next(&iter->iter)) != NULL) {
        nw_ses *ses = entry->val;
        if (ses->id == entry->key)
            return ses;
    }
    return NULL;
}

static bool is_clt(nw_ses *ses)
{
    return ses->ses_type == NW_SES_TYPE_COMMON && ses->id != 0;
}

void nw_svr_shutdown(nw_svr *svr, nw_ses *ses)
{
    if (!is_clt(ses) || ses->closing)
        return;
    set_close_deadline(ses);
    nw_ses_shutdown(ses);
    need_timer(svr, NW_SVR_LINGER_TIME);
}

void nw_svr_set_idle_timeout(nw_svr *svr, nw_ses *ses, double timeout)
{
    if (!is_clt(ses))
        return;
    ses->idle_timeout = timeout > 0 ? timeout : 0;
    ses->idle_mark = nw_loop_monotonic();
    if (ses->idle_timeout > 0)
        need_timer(svr, ses->idle_timeout);
}

void nw_svr_set_deadline(nw_svr *svr, nw_ses *ses, double timeout)
{
    if (!is_clt(ses))
        return;
    if (timeout <= 0) {
        ses->deadline = 0;
        return;
    }
    ses->deadline = nw_loop_monotonic() + timeout;
    ses->deadline_span = timeout;
    need_timer(svr, timeout);
}
