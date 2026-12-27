/*
 * a simple rpc protocol on top of asnw: packet format.
 */

# ifndef _RPC_PKG_H_
# define _RPC_PKG_H_

# include <assert.h>
# include <stddef.h>
# include <stdint.h>
# include "nw_ses.h"

# ifdef __cplusplus
extern "C" {
# endif

/*
 * rpc/ is a small rpc protocol on top of nw_svr and nw_clt, and an
 * example of wrapping the two into something higher level: use it as it
 * is inside a trusted network, or take it as the starting point of a
 * protocol of your own. it adds:
 *   - a packet format: fixed header, optional ext data, body, checksum
 *   - heartbeats, so that both ends notice a dead connection
 *   - a client that fails over between several server addresses
 *   - a pool of such clients, for requests that are each told their reply
 * what it does not have: versions of the protocol, and anything that tells
 * who the peer is (no TLS, as in the library).
 * see rpc_svr.h, rpc_clt.h, rpc_pool.h, and example/rpc_server.c and
 * example/rpc_clt.c.
 *
 * a packet on the wire, all integers little endian:
 *
 *   | header, RPC_PKG_HEAD_SIZE bytes | ext, ext_size bytes | body, body_size bytes |
 *
 * the content of ext and body is up to the application.
 */

/* first 4 bytes of every packet: "beep" on the wire */
# define RPC_PKG_MAGIC 0x70656562

/* pkg_type. the library does not interpret it, it is a convention between
 * the two ends: a request expects a reply carrying the same sequence, a
 * push is sent by the server on its own and expects nothing back */
# define RPC_PKG_TYPE_REQUEST 0
# define RPC_PKG_TYPE_REPLY   1
# define RPC_PKG_TYPE_PUSH    2

/* the header as it is on the wire, 40 bytes, followed by two pointers
 * that exist in memory only. every field sits at a multiple of its own
 * size. packed all the same: a packet starts wherever the one before it
 * ended, and the header is read where it lies, through a rpc_pkg pointer
 * that only a packed struct allows at any address */
# pragma pack(1)
typedef struct rpc_pkg {
    /* RPC_PKG_MAGIC, filled in by rpc_send */
    uint32_t magic;
    /* what to do, defined by the application. 0 is the heartbeat */
    uint32_t command;
    /* RPC_PKG_TYPE_REQUEST, RPC_PKG_TYPE_REPLY or RPC_PKG_TYPE_PUSH */
    uint16_t pkg_type;
    /* size of ext in bytes */
    uint16_t ext_size;
    /* result code of a reply, defined by the application */
    uint32_t result;
    /* checksum of the whole packet, filled in by rpc_send and verified by
     * rpc_decode. 0 if the sender has computed none, see rpc_set_checksum */
    uint32_t checksum;
    /* set by the requester and copied into the reply, to match the two */
    uint32_t sequence;
    /* an id for the application, e.g. to trace a request across services */
    uint64_t req_id;
    /* size of body in bytes */
    uint32_t body_size;
    /* reserved: sent as 0, not looked at on receive */
    uint32_t resv;
    /* not on the wire. to send: point them at your data. on receive: they
     * point into the read buffer and are only valid during on_recv_pkg */
    void   * ext;
    void   * body;
} rpc_pkg;
# pragma pack()

/* size of the header on the wire */
# define RPC_PKG_HEAD_SIZE offsetof(rpc_pkg, ext)
static_assert(RPC_PKG_HEAD_SIZE == 40, "the header of rpc_pkg is 40 bytes on the wire");

/*
 * the decode_pkg callback for nw_svr / nw_clt. checks magic, size and
 * checksum (if the packet has one: 0 there says it has none) and
 * converts the header to host byte order in place.
 * return the packet size, 0 if the packet is not complete yet, or
 *   -1: bad magic
 *   -2: bigger than the max_pkg_size of the connection, which is in the
 *       cfg of its rpc_svr or rpc_clt
 *   -3: checksum mismatch
 */
int rpc_decode(nw_ses *ses, void *data, size_t max);

/*
 * send a packet. set command, pkg_type, result, sequence, req_id, ext,
 * ext_size, body and body_size (memset the rpc_pkg to 0 first); magic,
 * checksum and resv are filled in. pkg is not modified, ext and body are copied.
 * return 0 on success, -1 if memory ran out or nw_ses_send failed (see
 * there). call it on the thread ses belongs to.
 *
 * how big a packet may be is for the receiver to say, with the
 * max_pkg_size of its cfg: one that is bigger is not checked for here,
 * and makes the peer close the connection. on a seqpacket connection the
 * max_pkg_size of the sender counts as well: a bigger packet fails when
 * it has to wait to be sent, see nw_ses_send.
 */
int rpc_send(nw_ses *ses, rpc_pkg *pkg);

/*
 * the bytes of a packet as they go over the wire, which is what rpc_send
 * and rpc_svr_send send. pkg is filled in as for rpc_send and not
 * modified. the packet is put together in a buffer that is kept for
 * the calling thread, and that is what is returned: the bytes are good
 * until this thread calls rpc_pack, rpc_send or rpc_svr_send again, and
 * are not to be freed. the buffer grows to the biggest packet the thread
 * has sent and is freed when the thread ends. as it is replaced when it
 * grows, ext and body must not point into what an earlier rpc_pack
 * returned. *size is set to the number of bytes. return NULL if memory
 * ran out, or if the sizes of ext and body do not add up to a size of 32
 * bits.
 */
void *rpc_pack(rpc_pkg *pkg, uint32_t *size);

/*
 * the header alone as it goes over the wire: RPC_PKG_HEAD_SIZE bytes are
 * written to head, at any address. it is for who sends header, ext and
 * body as pieces of their own (or has them in one place already, with
 * room for the header in front) and wants no copy of ext and body. pkg is
 * filled in as for rpc_send and not modified, so head is not pkg itself;
 * ext and body are read for the checksum, which is of the whole packet.
 * what follows head on the wire is ext_size bytes of ext, then body_size
 * bytes of body, unchanged since this call. return 0, or -1 if the sizes
 * of ext and body do not add up to a size of 32 bits.
 */
int rpc_pack_head(rpc_pkg *pkg, void *head);

/*
 * whether rpc_send computes the checksum of what it sends, for the whole
 * process. on by default. without it the checksum of a packet is 0, which
 * tells the receiver not to verify it: there is nothing to set on the
 * receiving side, and the two ends need not agree.
 *
 * the checksum finds what the one of TCP lets through. it costs next to
 * nothing on a small packet and about a tenth of a millisecond for every
 * megabyte on each side, so turn it off only for big packets whose content
 * may be wrong.
 *
 * call it once at startup, before any other thread sends.
 */
void rpc_set_checksum(bool on);

/*
 * the checksum of size bytes; sum is that of the bytes before, 0 for the
 * first ones. a packet has that of its header (with 0 in the field of the
 * checksum), its ext and its body one after the other, a part of size 0 left
 * out, and 1 where that gives 0. rpc_send and rpc_decode do it by themselves.
 *
 * it is an algorithm of our own, see README.md: 16 bytes at a time, with
 * one multiplication, no table and no special instruction, which makes it
 * short, and several times as fast as a CRC-32 in software. any damage goes
 * unseen once in 2^32 times. it is no protection against somebody who
 * changes packets on purpose. it needs a compiler with 128 bit integers, as
 * gcc and clang have for 64 bit systems.
 */
uint32_t rpc_checksum(uint32_t sum, const void *data, size_t size);


/*
 * heartbeat, on stream and seqpacket connections: the client sends a
 * RPC_CMD_HEARTBEAT request every RPC_HEARTBEAT_INTERVAL seconds and the
 * server answers with a reply of the same command and sequence, without
 * ext and body. each end gives up a connection on which it saw no
 * heartbeat for its heartbeat_timeout: the client counts the answers, the
 * server the requests. the timeout is in the cfg of each, set on its own
 * (RPC_HEARTBEAT_TIMEOUT if 0), and the two need not agree.
 *
 * only heartbeats count, not other packets. so the timeout measures how
 * long a heartbeat takes to go round, waiting behind what was sent before
 * it, and a connection that is so far behind gives up as well: a peer
 * that is gone and a path that is too slow look the same. a connection
 * that carries a lot at once needs a longer timeout.
 *
 * both ends look about once a second, so it takes them up to a second
 * more than the timeout to notice. heartbeats are handled in here
 * and never reach the application callbacks.
 */
# define RPC_HEARTBEAT_INTERVAL    1.0
# define RPC_HEARTBEAT_TIMEOUT     3.0
/* a heartbeat goes every second: the timeout has to leave room for one */
# define RPC_HEARTBEAT_MIN_TIMEOUT (2 * RPC_HEARTBEAT_INTERVAL)

/* reserved command, don't use 0 for your own packets */
# define RPC_CMD_HEARTBEAT 0

# ifdef __cplusplus
}
# endif

# endif
