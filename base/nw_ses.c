/*
 * Network session, one socket with its buffers and callbacks.
 */

# ifndef _GNU_SOURCE
# define _GNU_SOURCE     /* accept4, POLLRDHUP */
# endif
# include <stdio.h>
# include <string.h>
# include <errno.h>
# include <fcntl.h>
# include <unistd.h>
# include <pthread.h>
# include <poll.h>
# include <sys/ioctl.h>
# include <linux/sockios.h>

# include "nw_ses.h"

/* a session reads this often in one turn of the loop at most, then the
 * others have their turn, and the timers: a peer that sends faster than its
 * messages are dealt with would keep the loop for itself else. what is left
 * in the socket brings the next event. a stream fills its buf with each
 * read, many messages maybe; the others read one packet */
# define READ_ROUNDS    4
# define READ_PACKETS   64

static void libev_on_read_write_evt(struct ev_loop *loop, ev_io *watcher, int events);
static void libev_on_accept_evt(struct ev_loop *loop, ev_io *watcher, int events);
static void libev_on_connect_evt(struct ev_loop *loop, ev_io *watcher, int events);
static void libev_on_send_failed_evt(struct ev_loop *loop, ev_io *watcher, int events);

/* spare fd, see shed_connection(). one for the process, shared by the
 * threads */
static int idle_fd = -1;
static pthread_mutex_t idle_lock = PTHREAD_MUTEX_INITIALIZER;

/* also when the watcher is not active: an event may have been fed to it
 * (send_failed), and would come to whoever has the memory by then */
static void watch_stop(nw_ses *ses)
{
    ev_io_stop(ses->loop, &ses->ev);
}

/* messages held back while reading was paused are not in the socket, so
 * no event comes for them: nw_ses_resume_read feeds one. stopping the
 * watcher drops an event fed and not yet handled, so each restart feeds
 * it again while they are still waiting */
static void feed_held(nw_ses *ses)
{
    if (ses->resume_decode && !ses->read_paused && ev_is_active(&ses->ev))
        ev_feed_event(ses->loop, &ses->ev, EV_READ);
}

/* a session whose reading is paused (nw_ses_pause_read), or whose peer
 * has nothing more to say, watches for nothing, or for writable only */
static void watch_read(nw_ses *ses)
{
    watch_stop(ses);
    ev_io_init(&ses->ev, libev_on_read_write_evt, ses->sockfd, EV_READ);
    if (!ses->read_paused && !ses->peer_done)
        ev_io_start(ses->loop, &ses->ev);
    feed_held(ses);
}

static void watch_read_write(nw_ses *ses)
{
    watch_stop(ses);
    ev_io_init(&ses->ev, libev_on_read_write_evt, ses->sockfd,
            ses->read_paused || ses->peer_done ? EV_WRITE : EV_READ | EV_WRITE);
    ev_io_start(ses->loop, &ses->ev);
    feed_held(ses);
}

static void watch_update(nw_ses *ses)
{
    if (ses->write_buf->count > 0) {
        watch_read_write(ses);
    } else {
        watch_read(ses);
    }
}

static void watch_accept(nw_ses *ses)
{
    ev_io_init(&ses->ev, libev_on_accept_evt, ses->sockfd, EV_READ);
    ev_io_start(ses->loop, &ses->ev);
}

static void watch_connect(nw_ses *ses)
{
    ev_io_init(&ses->ev, libev_on_connect_evt, ses->sockfd, EV_WRITE);
    ev_io_start(ses->loop, &ses->ev);
}

/* tell the session that a system call failed: "<what> error: <why>" */
static void report_errno(nw_ses *ses, const char *what)
{
    char errmsg[100];
    snprintf(errmsg, sizeof(errmsg), "%s error: %m", what);
    ses->on_error(ses, errmsg);
}

/* a send on a connection failed: it is over, but the caller of nw_ses_send
 * may be in the middle of something, with the session and what belongs to
 * it in its hands, or on a walk through sessions of its own. so nothing is
 * called here: the watcher, of no use any more, brings an event as soon as
 * the running callback has returned, and then the error is told and the
 * session closed. until then it is only good for being closed: it has
 * stopped reading, and does not send. return -1, errno set */
static int send_failed(nw_ses *ses, int error)
{
    ses->send_errno = error;
    watch_stop(ses);
    ev_set_cb(&ses->ev, libev_on_send_failed_evt);
    ev_feed_event(ses->loop, &ses->ev, EV_CUSTOM);
    errno = error;
    return -1;
}

static bool has_failed(nw_ses *ses)
{
    return ses->sockfd >= 0 && ev_cb(&ses->ev) == libev_on_send_failed_evt;
}

/* ask decode_pkg where the first message ends. an error is reported here,
 * and so is a size past the end of the data, which would have the message
 * read beyond it (a length prefix believed before the bytes were there):
 * -1 for both */
static int decode(nw_ses *ses, void *data, size_t size)
{
    int ret = ses->decode_pkg(ses, data, size);
    if (ret >= 0 && (size_t)ret <= size)
        return ret;
    char errmsg[100];
    if (ret < 0)
        snprintf(errmsg, sizeof(errmsg), "decode msg error: %d", ret);
    else
        snprintf(errmsg, sizeof(errmsg), "decode msg error: %d bytes of %zu", ret, size);
    ses->on_error(ses, errmsg);
    return -1;
}

/* returns the number of bytes written; if less than size, errno tells why */
static size_t write_stream(nw_ses *ses, const void *data, size_t size)
{
    size_t spos = 0;
    while (spos < size) {
        int ret = send(ses->sockfd, data + spos, size - spos, MSG_NOSIGNAL);
        if (ret > 0) {
            spos += ret;
            ses->written += ret;
        } else if (ret < 0) {
            if (errno == EINTR)
                continue;
            break;
        } else {
            break;
        }
    }

    return spos;
}

static int write_packet(nw_ses *ses, const void *data, size_t size)
{
    while (true) {
        struct msghdr msg;
        struct iovec io;

        memset(&msg, 0, sizeof(msg));
        io.iov_base = (void *)data;
        io.iov_len = size;
        msg.msg_iov = &io;
        msg.msg_iovlen = 1;

        int ret = sendmsg(ses->sockfd, &msg, MSG_EOR | MSG_NOSIGNAL);
        if (ret < 0 && errno == EINTR) {
            continue;
        } else {
            return ret;
        }
    }
}

/* is this datagram from the server a client session is configured for? */
static bool dgram_from_peer(nw_addr *peer, nw_addr *from)
{
    if (peer->family == AF_INET) {
        /* replies to a broadcast, multicast or wildcard target come from
         * the responders' own addresses */
        uint32_t ip = ntohl(peer->in.sin_addr.s_addr);
        if (ip == INADDR_ANY || ip == INADDR_BROADCAST || IN_MULTICAST(ip))
            return true;
        return from->family == AF_INET && from->in.sin_port == peer->in.sin_port &&
            from->in.sin_addr.s_addr == peer->in.sin_addr.s_addr;
    } else if (peer->family == AF_INET6) {
        if (IN6_IS_ADDR_UNSPECIFIED(&peer->in6.sin6_addr) || IN6_IS_ADDR_MULTICAST(&peer->in6.sin6_addr))
            return true;
        return from->family == AF_INET6 && from->in6.sin6_port == peer->in6.sin6_port &&
            memcmp(&from->in6.sin6_addr, &peer->in6.sin6_addr, sizeof(struct in6_addr)) == 0;
    }
    /* unix: only local processes can reach the socket and the same server
     * may be known under different path spellings, don't filter */
    return true;
}

/*
 * The process (or system) is out of fds. The pending connection stays in the
 * backlog and keeps the listen fd readable, so just returning would spin the
 * loop at 100% cpu. Give up the spare fd, accept the connection and close it
 * right away: the peer sees a clean close, the backlog drains.
 *
 * return 1: a connection was shed, 0: the backlog is empty (accept reports
 * EMFILE before it even looks at the backlog), -1: could not shed.
 */
static int shed_connection(nw_ses *ses)
{
    int ret = -1;
    pthread_mutex_lock(&idle_lock);
    if (idle_fd >= 0) {
        close(idle_fd);
        int sockfd = accept4(ses->sockfd, NULL, NULL, SOCK_CLOEXEC);
        if (sockfd >= 0) {
            close(sockfd);
            ret = 1;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            ret = 0;
        }
        idle_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    }
    pthread_mutex_unlock(&idle_lock);
    return ret;
}

/* read returned 0: the peer has sent all it had to. it may be gone, or half
 * closed and waiting for the answer; the two look the same. what is queued is
 * sent first (to a peer that is gone the write fails, which closes the
 * session too) and nothing more is read. with nothing queued the session is
 * closed at once */
static void on_peer_done(nw_ses *ses)
{
    if (ses->write_buf->count == 0) {
        ses->on_close(ses);
        return;
    }
    ses->peer_done = true;
    watch_update(ses);
}

/*
 * hand the complete messages in the read buffer of a stream session to
 * the application. return false if on_can_read has to stop there: the
 * session was closed or is about to be (a send failed), or its reading was
 * paused by the callback.
 */
static bool stream_decode(nw_ses *ses)
{
    size_t size = 0;
    while ((size = nw_buf_size(ses->read_buf)) > 0) {
        int ret = decode(ses, ses->read_buf->data + ses->read_buf->rpos, size);
        if (ret < 0) {
            return false;
        } else if (ret > 0) {
            ses->on_recv_pkg(ses, ses->read_buf->data + ses->read_buf->rpos, ret);
            if (!ses->read_buf || has_failed(ses))
                return false;
            if (ses->closing) {
                /* the callback shut the session down: the rest
                 * of what was read goes the same way */
                ses->read_buf->rpos = ses->read_buf->wpos = 0;
                break;
            }
            ses->read_buf->rpos += ret;
            if (ses->read_paused) {
                /* the callback paused reading: what is left waits here
                 * for nw_ses_resume_read */
                if (nw_buf_size(ses->read_buf) == 0) {
                    nw_buf_free(ses->pool, ses->read_buf);
                    ses->read_buf = NULL;
                } else {
                    nw_buf_shift(ses->read_buf);
                    ses->resume_decode = true;
                }
                return false;
            }
        } else {
            nw_buf_shift(ses->read_buf);
            if (ses->read_buf->wpos == ses->read_buf->size) {
                ses->on_error(ses, "decode msg error");
                return false;
            }
            break;
        }
    }

    nw_buf_shift(ses->read_buf);
    return true;
}

/* read what is there and hand the complete messages to the application */
static void read_stream(nw_ses *ses)
{
    if (ses->resume_decode) {
        /* messages held back while reading was paused */
        ses->resume_decode = false;
        if (!stream_decode(ses))
            return;
    }
    for (int i = 0; i < READ_ROUNDS; ++i) {
        size_t want = nw_buf_avail(ses->read_buf);
        int ret = read(ses->sockfd, ses->read_buf->data + ses->read_buf->wpos, want);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else {
                report_errno(ses, "read");
                return;
            }
        } else if (ret == 0) {
            on_peer_done(ses);
            return;
        } else {
            ses->read_buf->wpos += ret;
            ses->active_time = nw_loop_monotonic();
        }
        if (ses->closing) {
            /* shutting down: read on, so that the peer's close is
             * seen, but nobody wants the data any more */
            ses->read_buf->rpos = ses->read_buf->wpos = 0;
        } else if (!stream_decode(ses)) {
            return;
        }
        /* less than asked for: the socket is empty, another read
         * would only say so. what comes next, the end of the
         * stream included, is announced by the event loop */
        if ((size_t)ret < want)
            break;
    }
    if (nw_buf_size(ses->read_buf) == 0) {
        nw_buf_free(ses->pool, ses->read_buf);
        ses->read_buf = NULL;
    }
}

/*
 * the messages of one datagram or seqpacket packet, as many as it holds
 * (statsd puts several lines in one). a packet can't be completed later:
 * what is left at its end, not a full message, is dropped and said so. a
 * pause of reading takes effect at the next packet; a shutdown drops the
 * rest of this one, as on a stream. return false if a callback closed the
 * session, or a send on it failed
 */
static bool deliver_packet(nw_ses *ses, size_t size)
{
    size_t pos = 0;
    while (pos < size) {
        int ret = decode(ses, ses->read_buf->data + pos, size - pos);
        if (ret < 0)
            return ses->read_buf != NULL;
        if (ret == 0) {
            char errmsg[100];
            snprintf(errmsg, sizeof(errmsg), "%zu bytes at the end of a packet dropped: not a full message",
                    size - pos);
            ses->on_error(ses, errmsg);
            return ses->read_buf != NULL;
        }
        ses->on_recv_pkg(ses, ses->read_buf->data + pos, ret);
        if (!ses->read_buf || has_failed(ses))
            return false;
        if (ses->closing)
            return true;
        pos += ret;
    }
    return true;
}

/* every datagram is a message, several, or nothing */
static void read_dgram(nw_ses *ses)
{
    for (int i = 0; i < READ_PACKETS; ++i) {
        /* paused by the callback: the rest stays in the kernel */
        if (ses->read_paused)
            break;
        /* stopped from a callback (nw_svr_stop in on_recv_pkg): as for
         * accept, the datagrams still in the kernel wait there */
        if (!ev_is_active(&ses->ev))
            break;
        /* addrlen is value-result: it must be reset before every call,
         * otherwise a short source address truncates all later ones */
        nw_addr from;
        memset(&from, 0, sizeof(from));
        from.addrlen = sizeof(from.un);
        /* MSG_TRUNC: the length of the datagram, even if it did not
         * fit and only its beginning was put into the buf */
        int ret = recvfrom(ses->sockfd, ses->read_buf->data, ses->read_buf->size, MSG_TRUNC,
                NW_SOCKADDR(&from), &from.addrlen);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else {
                report_errno(ses, "recvfrom");
                return;
            }
        }
        from.family = from.addrlen ? NW_SOCKADDR(&from)->sa_family : ses->peer_addr.family;
        if (ses->ses_type == NW_SES_TYPE_CLIENT) {
            /* a client keeps talking to the configured server: its
             * peer_addr is never replaced by a source address, and
             * inet datagrams from anybody else are dropped */
            if (!dgram_from_peer(&ses->peer_addr, &from))
                continue;
        } else {
            /* a server replies to the sender of the current datagram */
            memcpy(&ses->peer_addr, &from, sizeof(nw_addr));
        }
        ses->active_time = nw_loop_monotonic();
        if ((size_t)ret > ses->read_buf->size) {
            /* the beginning of a datagram is not a message */
            char errmsg[100];
            snprintf(errmsg, sizeof(errmsg), "datagram of %d bytes dropped, max_pkg_size is %u", ret, ses->read_buf->size);
            ses->on_error(ses, errmsg);
            if (!ses->read_buf)
                return;
            continue;
        }
        if (!deliver_packet(ses, ret))
            return;
    }
    nw_buf_free(ses->pool, ses->read_buf);
    ses->read_buf = NULL;
}

/* the file descriptors a packet brought along: the first, which is passed
 * on, or -1. one per packet is what nw_ses_send_fd sends; any more a peer
 * puts in are closed here, or they would stay open in this process */
static int take_fd(struct msghdr *msg)
{
    int first = -1;
    struct cmsghdr *cmsg;
    for (cmsg = CMSG_FIRSTHDR(msg); cmsg != NULL; cmsg = CMSG_NXTHDR(msg, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS)
            continue;
        size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < count; ++i) {
            int fd;
            memcpy(&fd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(fd));
            if (first < 0)
                first = fd;
            else
                close(fd);
        }
    }
    return first;
}

/* a packet of 0 bytes without a fd: the end of the connection, or an
 * empty packet, which recvmsg tells the same way. the end is when the peer
 * has shut down and nothing is left in the queue (data sent before the
 * shutdown is still to be read); an empty packet carries nothing and is
 * passed over */
static bool peer_has_ended(nw_ses *ses)
{
    struct pollfd p = { ses->sockfd, POLLRDHUP, 0 };
    if (poll(&p, 1, 0) <= 0 || !(p.revents & (POLLRDHUP | POLLHUP)))
        return false;
    int queued = 0;
    return ioctl(ses->sockfd, SIOCINQ, &queued) < 0 || queued == 0;
}

/* every packet is a message, or a file descriptor that comes along */
static void read_packet(nw_ses *ses)
{
    for (int i = 0; i < READ_PACKETS; ++i) {
        if (ses->read_paused)
            break;
        struct msghdr msg;
        struct iovec io;
        char control[CMSG_SPACE(sizeof(int))];

        memset(&msg, 0, sizeof(msg));
        io.iov_base = ses->read_buf->data;
        io.iov_len = ses->read_buf->size;
        msg.msg_iov = &io;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);

        /* a file descriptor that comes along is close-on-exec */
        int ret = recvmsg(ses->sockfd, &msg, MSG_CMSG_CLOEXEC);
        if (ret < 0) {
            if (errno == EINTR) {
               continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else {
                report_errno(ses, "recvmsg");
                return;
            }
        }
        int fd = take_fd(&msg);
        /* 0 bytes and no fd: the end, or an empty packet, which goes on
         * below and delivers nothing */
        if (ret == 0 && fd < 0 && peer_has_ended(ses)) {
            on_peer_done(ses);
            return;
        }
        ses->active_time = nw_loop_monotonic();

        if (fd >= 0) {
            if (ses->closing) {
                close(fd);
                continue;
            }
            ses->on_recv_fd(ses, fd);
            /* the callback may have closed this session, or failed to
             * send on it */
            if (!ses->read_buf || has_failed(ses))
                return;
        } else {
            if (ses->closing)
                continue;
            if (msg.msg_flags & MSG_TRUNC) {
                /* too big a packet: an error, as too big a message on
                 * a stream */
                ses->on_error(ses, "packet larger than max_pkg_size");
                return;
            }
            /* broken data closes the connection, as on a stream */
            if (!deliver_packet(ses, ret) || ses->closing)
                return;
        }
    }
    nw_buf_free(ses->pool, ses->read_buf);
    ses->read_buf = NULL;
}

static void on_can_read(nw_ses *ses)
{
    if (ses->sockfd < 0 || ses->read_paused)
        return;
    if (ses->read_buf == NULL) {
        ses->read_buf = nw_buf_alloc(ses->pool);
        if (ses->read_buf == NULL) {
            ses->on_error(ses, "no recv buf");
            return;
        }
    }

    switch (ses->sock_type) {
    case SOCK_STREAM:
        read_stream(ses);
        break;
    case SOCK_DGRAM:
        read_dgram(ses);
        break;
    case SOCK_SEQPACKET:
        read_packet(ses);
        break;
    }
}

static void on_can_write(nw_ses *ses)
{
    if (ses->sockfd < 0)
        return;

    while (ses->write_buf->count > 0) {
        nw_buf *buf = ses->write_buf->head;
        size_t size = nw_buf_size(buf);
        bool done;
        if (ses->sock_type == SOCK_STREAM) {
            /* returns the bytes written so far, never negative */
            size_t nwrite = write_stream(ses, buf->data + buf->rpos, size);
            buf->rpos += nwrite;
            ses->write_pending -= nwrite;
            done = (nwrite == size);
        } else {
            /* a packet is sent whole or not at all, -1 on failure */
            done = (write_packet(ses, buf->data + buf->rpos, size) >= 0);
            if (done)
                ses->write_pending -= size;
        }
        if (!done) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else if (ses->peer_done) {
                /* it had gone, not only finished: an end, not an error */
                ses->on_close(ses);
                return;
            } else {
                report_errno(ses, "write");
                return;
            }
        }
        nw_buf_list_shift(ses->write_buf);
    }

    if (ses->write_buf->count == 0) {
        watch_read(ses);
        /* everything is out: a session that is shutting down can tell the
         * peer that nothing more will come */
        if (ses->closing) {
            if (!ses->write_shut) {
                shutdown(ses->sockfd, SHUT_WR);
                ses->write_shut = true;
            }
        } else if (ses->on_drain) {
            /* the callback may close the session, or send more */
            ses->on_drain(ses);
        }
        /* the peer was only waited for to take what was left: done */
        if (ses->sockfd >= 0 && ses->peer_done && ses->write_buf->count == 0)
            ses->on_close(ses);
    }
}

static void on_can_accept(nw_ses *ses)
{
    if (ses->sockfd < 0)
        return;

    while (true) {
        nw_addr peer_addr;
        memset(&peer_addr, 0, sizeof(peer_addr));
        peer_addr.family = ses->local_addr->family;
        peer_addr.addrlen = ses->local_addr->addrlen;
        int sockfd = accept4(ses->sockfd, NW_SOCKADDR(&peer_addr), &peer_addr.addrlen, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (sockfd < 0) {
            if (errno == EINTR || errno == ECONNABORTED || errno == EPROTO) {
                /* ECONNABORTED: that connection is gone, the next one may be fine */
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else if (errno == EMFILE || errno == ENFILE) {
                int accept_errno = errno;
                int shed = shed_connection(ses);
                if (shed == 0)
                    break;
                char errmsg[100];
                errno = accept_errno;
                snprintf(errmsg, sizeof(errmsg), "accept error: %m%s", shed > 0 ? ", connection rejected" : "");
                ses->on_error(ses, errmsg);
                if (shed < 0 || ses->sockfd < 0)
                    return;
            } else {
                report_errno(ses, "accept");
                return;
            }
        } else {
            int ret = ses->on_accept(ses, sockfd, &peer_addr);
            if (ret < 0)
                close(sockfd);
            /* stopped from a callback (nw_svr_stop in on_open): the ones
             * still in the backlog wait there */
            if (!ev_is_active(&ses->ev))
                return;
        }
    }
}

static void on_can_connect(nw_ses *ses)
{
    if (ses->sockfd < 0)
        return;
    errno = nw_sock_errno(ses->sockfd);
    if (errno != 0) {
        ses->on_connect(ses, false);
        return;
    }
    watch_read(ses);
    ses->on_connect(ses, true);
}

static void libev_on_read_write_evt(struct ev_loop *loop, ev_io *watcher, int events)
{
    nw_ses *ses = (nw_ses *)watcher;
    if (events & EV_READ)
        on_can_read(ses);
    /* a read callback may have closed the session, or closed and restarted
     * it (nw_clt reconnect): then the watcher is no longer this one */
    if (!ev_is_active(&ses->ev) || ev_cb(&ses->ev) != libev_on_read_write_evt)
        return;
    if (events & EV_WRITE)
        on_can_write(ses);
}

static void libev_on_accept_evt(struct ev_loop *loop, ev_io *watcher, int events)
{
    nw_ses *ses = (nw_ses *)watcher;
    if (events & EV_READ)
        on_can_accept(ses);
}

static void libev_on_connect_evt(struct ev_loop *loop, ev_io *watcher, int events)
{
    nw_ses *ses = (nw_ses *)watcher;
    watch_stop(ses);
    if (events & EV_WRITE)
        on_can_connect(ses);
}

/* what send_failed put off. on_error closes the session */
static void libev_on_send_failed_evt(struct ev_loop *loop, ev_io *watcher, int events)
{
    nw_ses *ses = (nw_ses *)watcher;
    if (ses->send_errno == ENOBUFS) {
        ses->on_error(ses, "no send buf");
        return;
    }
    errno = ses->send_errno;
    report_errno(ses, ses->sock_type == SOCK_STREAM ? "write" : "sendmsg");
}

/* a socket file is in the way: left by a run that is over, or does somebody
 * answer on it? only a refused connection makes it a leftover. taken, refused
 * for another reason, no fd to try with: it is not ours to remove. return 1
 * for a leftover, 0 if the file has gone meanwhile, -1 if it must stay (errno
 * says why, EADDRINUSE when somebody answers). a server that has bound the
 * path and does not listen yet refuses like a leftover: two servers started
 * in the same instant are not kept apart here, that takes a lock held by
 * whoever starts them */
static int unix_path_leftover(nw_addr *addr, int sock_type)
{
    int fd = socket(AF_UNIX, sock_type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    int ret = connect(fd, NW_SOCKADDR(addr), addr->addrlen);
    int error = errno;
    close(fd);
    if (ret < 0 && error == ECONNREFUSED)
        return 1;
    if (ret < 0 && error == ENOENT)
        return 0;
    /* taken, backlog full, or a live socket of another type */
    if (ret == 0 || error == EAGAIN || error == EINPROGRESS || error == EPROTOTYPE)
        error = EADDRINUSE;
    errno = error;
    return -1;
}

int nw_ses_bind(nw_ses *ses, nw_addr *addr)
{
    if (addr->family == AF_UNIX) {
        /* a leftover of a previous run is removed: nothing else, and nothing
         * that may be in use */
        struct stat st;
        if (lstat(addr->un.sun_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
            int leftover = unix_path_leftover(addr, ses->sock_type);
            if (leftover < 0)
                return -1;
            if (leftover > 0)
                unlink(addr->un.sun_path);
        }
    }
    int ret = bind(ses->sockfd, NW_SOCKADDR(addr), addr->addrlen);
    if (ret < 0)
        return ret;
    if (addr->family == AF_UNIX)
        return nw_sock_set_mode(addr, 0777);
    return 0;
}

int nw_ses_listen(nw_ses *ses, int backlog)
{
    int ret = listen(ses->sockfd, backlog);
    if (ret < 0)
        return -1;
    pthread_mutex_lock(&idle_lock);
    if (idle_fd < 0)
        idle_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    pthread_mutex_unlock(&idle_lock);
    watch_accept(ses);
    return 0;
}

int nw_ses_connect(nw_ses *ses, nw_addr *addr)
{
    int ret = connect(ses->sockfd, NW_SOCKADDR(addr), addr->addrlen);
    /* done at once (a unix socket) or on its way (tcp): the loop tells
     * either way, so that no callback runs inside the caller (nw_clt_start,
     * or an on_close that starts the client again) */
    if (ret == 0 || errno == EINPROGRESS) {
        watch_connect(ses);
        return 0;
    }
    /* immediate failure: errno is set, the caller handles it (on_connect is
     * NOT called here, so the failure is processed exactly once). until it
     * does, the session counts as connecting, so that nw_ses_send refuses:
     * the watcher is set up for it, and not started */
    int connect_errno = errno;
    watch_stop(ses);
    ev_io_init(&ses->ev, libev_on_connect_evt, ses->sockfd, EV_WRITE);
    errno = connect_errno;
    return -1;
}

int nw_ses_start(nw_ses *ses)
{
    if (ses->ses_type == NW_SES_TYPE_SERVER && (ses->sock_type == SOCK_STREAM || ses->sock_type == SOCK_SEQPACKET)) {
        return nw_ses_listen(ses, SOMAXCONN);
    } else {
        watch_read(ses);
    }
    return 0;
}

int nw_ses_stop(nw_ses *ses)
{
    watch_stop(ses);
    return 0;
}

/* the three below send when nothing is queued: what the socket does not
 * take now is queued, and written when it can take more */
static int send_stream(nw_ses *ses, const void *data, size_t size)
{
    size_t nwrite = write_stream(ses, data, size);
    if (nwrite < size) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (nw_buf_list_write(ses->write_buf, data + nwrite, size - nwrite) != (size - nwrite))
                return send_failed(ses, ENOBUFS);
            ses->write_pending += size - nwrite;
            watch_read_write(ses);
        } else {
            return send_failed(ses, errno);
        }
    }
    return 0;
}

/* a datagram that is not sent is told at once: nothing is closed for it */
static int send_dgram(nw_ses *ses, const void *data, size_t size)
{
    int ret = sendto(ses->sockfd, data, size, MSG_NOSIGNAL, NW_SOCKADDR(&ses->peer_addr), ses->peer_addr.addrlen);
    if (ret < 0) {
        report_errno(ses, "sendto");
        return -1;
    }
    return 0;
}

static int send_packet(nw_ses *ses, const void *data, size_t size)
{
    int ret = write_packet(ses, data, size);
    if (ret < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (nw_buf_list_append(ses->write_buf, data, size) != size)
                return send_failed(ses, ENOBUFS);
            ses->write_pending += size;
            watch_read_write(ses);
        } else {
            return send_failed(ses, errno);
        }
    }
    return 0;
}

int nw_ses_send(nw_ses *ses, const void *data, size_t size)
{
    /* still connecting: the watcher waits for the answer of connect, a
     * send that queued would make it one that writes, and the answer
     * would never be told */
    if (ses->sockfd < 0 || ses->closing || has_failed(ses) || ev_cb(&ses->ev) == libev_on_connect_evt)
        return -1;

    if (ses->write_buf->count > 0) {
        /* behind what is waiting already */
        size_t nwrite;
        if (ses->sock_type == SOCK_STREAM) {
            nwrite = nw_buf_list_write(ses->write_buf, data, size);
        } else {
            nwrite = nw_buf_list_append(ses->write_buf, data, size);
        }
        if (nwrite != size)
            return send_failed(ses, ENOBUFS);
        ses->write_pending += size;
        return 0;
    }

    switch (ses->sock_type) {
    case SOCK_STREAM:
        return send_stream(ses, data, size);
    case SOCK_DGRAM:
        return send_dgram(ses, data, size);
    case SOCK_SEQPACKET:
        return send_packet(ses, data, size);
    }
    return 0;
}

size_t nw_ses_pending(nw_ses *ses)
{
    return ses->write_pending;
}

uint64_t nw_ses_delivered(nw_ses *ses)
{
    int left = 0;
    if (ses->sockfd < 0 || ioctl(ses->sockfd, SIOCOUTQ, &left) < 0 || left < 0)
        return 0;
    /* of a unix socket left is the memory in use, more than the bytes */
    return (uint64_t)left < ses->written ? ses->written - left : 0;
}

/* is this a session that reads and writes data right now: not a listening
 * one, not one that is still connecting, not a closed one, not one that a
 * send failed on */
static bool is_flowing(nw_ses *ses)
{
    return ses->sockfd >= 0 && ev_cb(&ses->ev) == libev_on_read_write_evt;
}

void nw_ses_pause_read(nw_ses *ses)
{
    if (!is_flowing(ses) || ses->read_paused || ses->closing)
        return;
    ses->read_paused = true;
    watch_update(ses);
}

void nw_ses_resume_read(nw_ses *ses)
{
    if (!is_flowing(ses) || !ses->read_paused)
        return;
    ses->read_paused = false;
    watch_update(ses);
    /* look at the socket, and at what was held back, on the next turn of
     * the loop: the caller may be in the middle of something */
    ev_feed_event(ses->loop, &ses->ev, EV_READ);
}

int nw_ses_send_fd(nw_ses *ses, int fd)
{
    /* as nw_ses_send: nothing goes out of a session that is shutting down
     * or in on_close, and a caller that closes its fd after a 0 would
     * lose it */
    if (ses->sockfd < 0 || ses->closing || has_failed(ses) || ses->sock_type != SOCK_SEQPACKET)
        return -1;

    struct msghdr msg;
    struct iovec io;
    char control[CMSG_SPACE(sizeof(int))];

    memset(&msg, 0, sizeof(msg));
    memset(control, 0, sizeof(control));
    io.iov_base = &fd;
    io.iov_len = sizeof(fd);
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    *((int *)CMSG_DATA(cmsg)) = fd;

    if (sendmsg(ses->sockfd, &msg, MSG_EOR | MSG_NOSIGNAL) < 0)
        return -1;
    return 0;
}

int nw_ses_init(nw_ses *ses, struct ev_loop *loop, nw_buf_pool *pool, uint32_t buf_limit, int ses_type)
{
    memset(ses, 0, sizeof(nw_ses));
    ses->sockfd = -1;
    ses->loop = loop;
    ses->ses_type = ses_type;
    ses->pool = pool;
    ses->write_buf = nw_buf_list_create(pool, buf_limit);
    if (ses->write_buf == NULL)
        return -1;

    return 0;
}

void nw_ses_shutdown(nw_ses *ses)
{
    /* a send failed: there is nothing to wait for, it is closed right after */
    if (ses->sockfd < 0 || ses->closing || has_failed(ses))
        return;
    ses->closing = true;
    if (ses->read_paused) {
        /* read again, to see the peer hang up; the data is thrown away */
        ses->read_paused = false;
        ses->resume_decode = false;
        watch_update(ses);
    }
    if (ses->write_buf->count == 0) {
        shutdown(ses->sockfd, SHUT_WR);
        ses->write_shut = true;
    }
}

int nw_ses_close(nw_ses *ses)
{
    watch_stop(ses);
    ses->id = 0;
    ses->closing = false;
    ses->write_shut = false;
    ses->peer_done = false;
    ses->deadline = 0;
    ses->idle_mark = 0;
    ses->write_pending = 0;
    ses->written = 0;
    ses->read_paused = false;
    ses->resume_decode = false;
    if (ses->sockfd >= 0) {
        close(ses->sockfd);
        ses->sockfd = -1;
    }
    if (ses->read_buf) {
        nw_buf_free(ses->pool, ses->read_buf);
        ses->read_buf = NULL;
    }
    if (ses->write_buf) {
        while (ses->write_buf->count)
            nw_buf_list_shift(ses->write_buf);
    }

    return 0;
}

int nw_ses_release(nw_ses *ses)
{
    nw_ses_close(ses);
    if (ses->write_buf) {
        nw_buf_list_release(ses->write_buf);
        ses->write_buf = NULL;
    }

    return 0;
}
