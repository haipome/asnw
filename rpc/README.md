# rpc

A small binary RPC protocol on top of asnw: a server (`rpc_svr`, a `nw_svr`) and a client (`rpc_clt`, a `nw_clt`) that exchange packets with a fixed header, an optional ext block, a body and a checksum.

It is not a part of the library but built on it, and an example of wrapping `nw_svr` and `nw_clt` into something higher level: use it as it is inside a trusted network, or take it as the starting point of a protocol of your own. What it does not have: versions of the protocol, and anything that tells who the peer is (no TLS, as in the library). What it adds to the core:

- **A packet format** with a magic number, size limits and a checksum, so a broken or foreign stream is detected instead of misread.
- **Heartbeats**, so both ends notice a dead or too slow connection, each within a timeout of its own (3 seconds by default).
- **Failover**: the client takes a list of equivalent servers, connects to any of them, and moves to the next one when a connection fails or is lost.
- **Requests with a callback**: a pool of clients that tells each request its reply, or that none came.

The headers are the reference: `rpc_pkg.h` (packet, `rpc_send`), `rpc_svr.h`, `rpc_clt.h`, `rpc_pool.h`.

## Files

| File | What it is |
|------|------------|
| `rpc_pkg.h`, `rpc_pkg.c` | The packet, `rpc_decode` and `rpc_send`, its checksum, what a heartbeat is |
| `rpc_svr.h`, `rpc_svr.c` | The server |
| `rpc_clt.h`, `rpc_clt.c` | The client, with heartbeats and several servers |
| `rpc_pool.h`, `rpc_pool.c` | A few clients to one service, for requests that are each told their reply |

## Build

From the top of the repository, `make` builds `build/debug/librpc.a`, and with the other examples `build/debug/example/rpc_server` and `rpc_clt`, from `example/rpc_server.c` and `example/rpc_clt.c`. Link with `-lrpc -lasnw -lev -lpthread` and add `base/` and `rpc/` to the include path.

To take `rpc/` into a project of your own, the `makefile` in this directory builds `librpc.a` on its own, as the one in `base/` builds `libasnw.a`.

Try it, an echo server on two ports and a client that pings it once a second:

```
build/debug/example/rpc_server 'tcp@127.0.0.1:4000' &
build/debug/example/rpc_server 'tcp@127.0.0.1:4001' &
build/debug/example/rpc_clt demo 'tcp@127.0.0.1:4000' 'tcp@127.0.0.1:4001'
```

Kill the server it is connected to and the client moves to the other.

## The packet

```
| header, 40 bytes | ext, ext_size bytes | body, body_size bytes |
```

All integers are little endian, and every field of the header sits at a multiple of its own size. The header:

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 0 | 4 | `magic` | `0x70656562`, the bytes `beep` on the wire, filled in by `rpc_send` |
| 4 | 4 | `command` | What to do, defined by the application. 0 is the heartbeat |
| 8 | 2 | `pkg_type` | 0 request, 1 reply, 2 push |
| 10 | 2 | `ext_size` | Size of the ext block |
| 12 | 4 | `result` | Result code of a reply, defined by the application |
| 16 | 4 | `checksum` | Checksum of the whole packet, filled in by `rpc_send`. 0: none |
| 20 | 4 | `sequence` | Set by the requester and copied into the reply, to match the two |
| 24 | 8 | `req_id` | An id for the application, e.g. to trace a request across services |
| 32 | 4 | `body_size` | Size of the body |
| 36 | 4 | `resv` | Reserved: sent as 0, not looked at on receive |

- How big a whole packet may be is for each end to say for what it receives: `max_pkg_size` in the cfg of the server and of the client. A packet that announces more makes its receiver close the connection. The ext block is at most 65535 bytes.
- The content of ext and body is up to the application. ext is meant for what travels with a request but is not part of it, such as routing or tracing data.
- The checksum is of the whole packet with the `checksum` field at 0, by an algorithm of its own: see below.
- A `checksum` of 0 means that the sender has computed none, and the receiver does not verify. `rpc_set_checksum(false)` makes `rpc_send` send such packets, for the whole process; it is on by default. It saves about a tenth of a millisecond for every megabyte on each side and next to nothing on a small packet. A peer in another language may do the same and leave it at 0.
- `pkg_type` is a convention between the two ends, the library does not act on it: a request expects a reply with the same `sequence`, a push expects nothing back.

A packet with a bad magic, a size over the limit or a wrong checksum closes the connection, and `on_error_msg` is told which: `decode msg error: -1`, `-2` or `-3`.

### The checksum

It takes 16 bytes at a time, multiplies one half by the other and folds the 128 bits of the product into 64. That is short, needs no table and no special instruction, and is several times as fast as a CRC-32 in software. Any damage goes unseen once in 2^32 times. It is no protection against somebody who changes packets on purpose. In Python:

```python
K = 0xa0761d6478bd642f
M = 2**64 - 1

def fold(a, b):
    m = a * b
    return (m ^ m >> 64) & M

def checksum(total, data):
    h = (total << 32 | len(data)) ^ K
    for i in range(0, len(data), 16):
        a = int.from_bytes(data[i:i + 8], "little")
        b = int.from_bytes(data[i + 8:i + 16], "little")
        h ^= fold(h ^ a, b ^ K)
    h = fold(h, K)
    return (h ^ h >> 32) & 0xffffffff
```

A packet has `checksum(0, header)`, then `checksum(that, ext)` if there is an ext, then `checksum(that, body)` if there is a body, and 1 if this comes to 0.

## A server

```c
# include <string.h>
# include "rpc_svr.h"

static void on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    /* pkg, pkg->ext and pkg->body are only valid during the call */
    rpc_pkg reply;
    memcpy(&reply, pkg, sizeof(reply));     /* same command, sequence, req_id */
    reply.pkg_type  = RPC_PKG_TYPE_REPLY;
    reply.result    = 0;
    reply.ext_size  = 0;
    reply.body      = "pong";
    reply.body_size = 4;
    rpc_send(ses, &reply);
}

int main(void)
{
    nw_svr_bind bind;
    if (nw_sock_addr_parse("tcp@127.0.0.1:4000", &bind.addr, &bind.sock_type) < 0)
        return 1;

    rpc_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 64 * 1024;

    rpc_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_recv_pkg = on_recv_pkg;

    rpc_svr *svr = rpc_svr_create(&cfg, &type, NULL);
    if (svr == NULL || rpc_svr_start(svr) < 0)
        return 1;
    nw_loop_run();
    return 0;
}
```

The binds of a `rpc_svr_cfg` are those of a `nw_svr`, so a server can listen on several addresses of different types; `max_pkg_size`, `buf_limit`, `read_mem`, `write_mem`, `reuse_port` and `proxy_protocol` are passed on as well. `max_pkg_size` is required: it is the biggest packet a connection may send, and the size of the bufs of the server, of which a connection with unfinished input holds one. `heartbeat_timeout` is how long a connection may go without a heartbeat, see Heartbeats. `on_open` and `on_close` are optional and behave as in `nw_svr`. With `thread_count` the server runs on several threads: see "Several threads" below.

The last argument of `rpc_svr_create` is a pointer of yours. In a callback `rpc_svr_of(ses)` is the server of the connection and `rpc_svr_of(ses)->privdata` that pointer.

`on_error_msg` is optional too, and the only way to learn what went wrong: a packet that was refused, a client that did not take what was sent to it, an error of a socket. Nothing here writes a log of its own, so set it and write yours there:

```c
static void on_error_msg(nw_ses *ses, const char *msg)
{
    log_error("peer: %s: %s", nw_sock_human_addr(&ses->peer_addr), msg);
}
```

To push to a client, keep its `ses->id` and send when there is something to say. Nothing happens if the client has left:

```c
rpc_svr_send(svr, id, &push);
```

To close one, `rpc_svr_close(svr, id)`, from a callback of the connection as well.

To push to all of them, `rpc_svr_broadcast(svr, &push)`: the packet is put together once and the same bytes go to every connection. A client that can't take it is closed and the others still get it; its `on_close` may broadcast in turn, to tell the others that it left.

`svr->raw_svr` is the `nw_svr` underneath, for everything `rpc_svr` does not wrap: walking the connections, flow control.

## A client

```c
# include <string.h>
# include "rpc_clt.h"

static void on_connect(nw_ses *ses, bool result)
{
    if (!result)
        return;                             /* no server could be reached, tried again later */
    rpc_clt *clt = ses->privdata;
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command   = 100;
    pkg.pkg_type  = RPC_PKG_TYPE_REQUEST;
    pkg.sequence  = 1;
    pkg.body      = "ping";
    pkg.body_size = 4;
    rpc_clt_send(clt, &pkg);
}

static void on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    /* the reply: pkg->sequence says to which request */
}

int main(void)
{
    nw_addr addr[2];
    rpc_clt_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.name = "demo";
    cfg.addr_count = 2;
    cfg.addrs = addr;
    cfg.max_pkg_size = 64 * 1024;
    if (nw_sock_addr_parse("tcp@127.0.0.1:4000", &addr[0], &cfg.sock_type) < 0 ||
        nw_sock_addr_parse("tcp@127.0.0.1:4001", &addr[1], &cfg.sock_type) < 0)
        return 1;

    rpc_clt_type type;
    memset(&type, 0, sizeof(type));
    type.on_connect = on_connect;
    type.on_recv_pkg = on_recv_pkg;

    rpc_clt *clt = rpc_clt_create(&cfg, &type, NULL);
    if (clt == NULL || rpc_clt_start(clt) < 0)
        return 1;
    nw_loop_run();
    return 0;
}
```

**The cfg.** `max_pkg_size` is required, as for the server: the biggest packet the client takes from its server. `buf_limit`, `read_mem`, `write_mem` and `reconnect_timeout` are passed on to the `nw_clt`; `heartbeat_timeout` is how long the client waits for the answer to a heartbeat before it goes on to the next server, see Heartbeats. `name` is required and copied.

**Your pointer and your log.** The last argument of `rpc_clt_create` is a pointer of yours: in a callback `ses->privdata` is the `rpc_clt`, and its `privdata` that pointer. `on_error_msg` in the type is optional and tells what went wrong, a server that can't be reached among it; `clt->name` is there to tell your clients apart in the log.

**Sending.** Set the `rpc_pkg` to 0, fill in `command`, `pkg_type`, `sequence` and whatever else you use, point `ext` and `body` at your data, and call `rpc_clt_send` (or `rpc_send` with a session). The data is copied, and the magic and the checksum are filled in. Sending returns -1 while there is no connection, so check `rpc_clt_connected` first, or send from `on_connect`.

**Several servers.** The list of the cfg is handed to the `nw_clt` underneath, which does the rest: all entries must be of the same type, each is an address or the name of a host (`tcp@rpc.internal:7000`), and they have their turn one after the other, round and round, in an order that is random for each client, so that many clients spread over the servers. A server that can't be reached is passed over without a wait; when none of them answers the client waits `reconnect_timeout` and goes on. A connection that is lost sends it on to the next server at once (one that ends within a second counts as a server that can't be reached), and so does a server that stops answering heartbeats. `on_connect` is called with `true` when the client is connected, `ses->peer_addr` telling to which server, and with `false` when all of them have failed; the optional `on_close` when a connection that was established is over. Requests that were waiting for a reply when the connection went away are not sent again: that is for the application to decide, and `on_close` is the place to do it.

**Requests and their replies** are not matched by a `rpc_clt`: it hands over packets. For that there is `rpc_pool`, see below.

## Requests, each told its reply

`rpc_pool` is a few `rpc_clt` to one service. A request has a callback, which is called once: with the reply, or with why there is none.

```c
# include "rpc_pool.h"

static void on_reply(rpc_pool_reply *reply, void *privdata)
{
    if (reply->status != RPC_POOL_OK) {
        /* no reply (reply->message says why): done or not, nobody knows */
        return;
    }
    /* reply->pkg: its result, ext and body, only valid during the call */
}

/* cfg.clt is a rpc_clt_cfg, as in the client above */
rpc_pool_cfg cfg;
memset(&cfg, 0, sizeof(cfg));
cfg.clt = clt_cfg;
cfg.size = 4;                               /* connections */
cfg.timeout = 5;                            /* seconds for a reply */
rpc_pool *pool = rpc_pool_create(&cfg);

rpc_pkg pkg;
memset(&pkg, 0, sizeof(pkg));
pkg.command   = 100;
pkg.body      = "ping";
pkg.body_size = 4;
if (rpc_pool_call(pool, user_id, &pkg, on_reply, privdata) < 0) {
    /* not sent: no connection is up, say. it may be sent again */
}
```

- **Done or not.** After a -1 the server has not got the request. After any status but `RPC_POOL_OK` it may have done it. The pool never sends a request twice.
- **The key**, `user_id` here, picks the connection: requests with the same key go on the same one and arrive in the order they were sent. 0 takes the connections in turn. When the connection of a key is down, the next one that is up is used.
- **The timeout** ends the request, not the connection. A reply that comes later is dropped.
- **A push** has no place in a pool, as every connection would get it: take a `rpc_clt` for those.
- **For the log**, all optional in the cfg: `on_connect` and `on_close` when a connection is up and when it is over, `on_error` for what went wrong, `on_done` for every request when it ends.
- **One thread**, as everything: with a `nw_hub`, a pool on every worker.

The server has nothing to do for it but what every server does: reply with `RPC_PKG_TYPE_REPLY` and the `sequence` of the request, on the connection it came on, in any order.

## Several threads

`cfg.thread_count = 4` runs the server on a `nw_hub` with 4 worker threads, as it does for `nw_http_svr` and `nw_ws_svr`: the thread that created it accepts, every connection lives on one worker, and `on_recv_pkg`, `on_open` and `on_close` run there, for different connections at the same time. The callbacks themselves need no change (`rpc_send(ses, &pkg)` still answers from the thread of the connection, heartbeats are answered by the workers), but what they share is now used by several threads.

`rpc_svr_broadcast` may be called from any thread too and goes to the connections of all of them, copied once.

To answer from another thread, keep `ses->id` and call `rpc_svr_send(svr, id, &pkg)`: it puts the packet together where it is called and hands the bytes to the thread of the connection. That is how a request is given to a thread that owns the state all requests act on, a `nw_exe`, and answered from there:

```c
/* on a worker thread */
static void on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    struct order order;
    order.id = ses->id;
    order.sequence = pkg->sequence;
    /* ... the rest, from pkg->body ... */
    if (nw_exe_add(exe, &order, sizeof(order)) < 0)
        reply_busy(ses, pkg);
}

/* on the thread of the exe */
static void on_task(nw_exe *exe, void *data, size_t size)
{
    struct order *order = data;
    rpc_pkg reply;
    memset(&reply, 0, sizeof(reply));
    /* ... do it, fill in the reply ... */
    reply.sequence = order->sequence;
    rpc_svr_send(svr, order->id, &reply);
}
```

`rpc_svr_send` copies ext and body next to a header before it sends them. A reply that is written into a buffer of yours, with `RPC_PKG_HEAD_SIZE` bytes of room in front, needs no such copy: `rpc_pack_head(&reply, buf)` writes the header there, and `rpc_svr_send_raw(svr, id, buf, size)` sends the bytes as they are, with or without threads. A client does the same with `rpc_clt_send_raw(clt, buf, size)`. Several packets put together one after the other in one buffer go out with one call, and one write: the peer takes them apart.

A thread that should not put replies together itself, such as a matching engine behind the workers, hands its results over as they are: `rpc_hub_send(svr, id, &result, sizeof(result))` copies them to the worker of the connection, where `on_hub_send(ses, data, size)` of the type turns them into packets and sends them with `rpc_send`. The data is yours, of one kind or several that `on_hub_send` tells apart; with threads it arrives aligned to 8 bytes, so it can be cast to a struct of ordinary members. Without threads `on_hub_send` is called at once. `rpc_svr_send` and the broadcasts still send their packets as they are next to it.

For data that goes to some connections of every worker, such as what they subscribed to, `nw_hub_post(svr->hub, data, size)` has `on_hub_post(svr, index, data, size)` called once on every worker, which finds those connections itself; see `nw_hub_post` in `nw_hub.h`.

What a worker thread needs for itself, such as a `rpc_clt` to another service or a `nw_job`, is created in `on_thread_start(svr, index)` of the type, which is called on every worker before it gets a connection, and given up in `on_thread_stop`. An object of asnw belongs to the thread that created it, so this is the only place for them.

With threads `svr->hub` is the `nw_hub` and `svr->raw_svr` is NULL; the `nw_svr` of a connection is `ses->svr`. At the end the server and the exe need each other: `nw_exe_stop`, then `rpc_svr_release`, then `nw_exe_release`. Stream and seqpacket addresses only, as for any hub. `queue_limit` in the cfg is the one of the hub: how many bytes may wait for one worker.

## Heartbeats

On stream and seqpacket connections the client sends a heartbeat every second, a request with command 0, and the server answers with a reply of the same command and sequence, without ext and body. The server and the client handle them by themselves: they never reach `on_recv_pkg`.

- The client gives up a connection on which no heartbeat was answered for its `heartbeat_timeout` and goes on to its next server. `on_close` is called, and `rpc_clt_stop` from there keeps the client closed.
- The server closes a connection that sent no heartbeat for its `heartbeat_timeout`.
- Both report it to `on_error_msg` as `heartbeat timeout`.

Only heartbeats count, on both ends: a connection that carries other packets all the time but no heartbeat is given up all the same. So the timeout measures how long a heartbeat takes to go round, waiting behind whatever was sent before it, and a connection so far behind that a heartbeat waits longer than that is given up like one whose peer is gone. Give a longer timeout to connections that carry a lot at once.

`heartbeat_timeout` is in the cfg of the server and in that of the client, 3 seconds (`RPC_HEARTBEAT_TIMEOUT`) when 0, and at least 2 seconds (`RPC_HEARTBEAT_MIN_TIMEOUT`), as a heartbeat goes every second. Each end sets its own, and nothing tells the other: they need not be the same. Both ends look about once a second, so it takes them up to a second more than the timeout to notice.

The server keeps the time with the deadline of `nw_svr` (`nw_svr_set_deadline`), so don't set a deadline, an idle timeout or `on_timeout` of your own on its connections. A client of another making has to send a heartbeat well within the timeout of the server, whatever else it sends.

Datagram clients have no connection, so no heartbeat is sent and nothing tells whether the server is there.

## A protocol of your own

Copy the directory, give the files and functions names of your own, and change what depends on the packet:

| File | What to change |
|------|----------------|
| `rpc_pkg` | Most of it is here: the struct of a packet, `rpc_decode`, `rpc_pack` and `rpc_pack_head` |
| `rpc_svr` | `on_recv_pkg`, which takes the header apart and answers a heartbeat, and `rpc_svr_broadcast`, which puts a packet together |
| `rpc_clt` | `on_recv_pkg`, and `on_timer`, which sends the heartbeat |
| `rpc_pool` | Next to nothing, if a packet has a number to match a reply to its request, and says which of the two it is |

Start with `rpc_decode`, the `decode_pkg` of the `nw_svr` and the `nw_clt`. It has one question to answer: is there a whole packet at the start of these bytes, and how long is it? It returns the size, 0 to wait for more, or less than 0 to close the connection. Packets that arrive in pieces or several at once, sending, reconnecting and threads are then dealt with underneath.

What is easy to get wrong, and done here:

- A size that the peer sends is looked at before it is used: added up in 64 bits, and refused when it is over `max_pkg_size`.
- The header is read at any address, as a packet starts where the one before it ended, and every number has one byte order on the wire.
- Heartbeats stay inside: the program sees none.

## Things to know

- **Command 0 is reserved** for the heartbeat. Use other numbers for your own packets.
- **Received packets live in the read buffer.** `pkg`, `pkg->ext` and `pkg->body` are valid during `on_recv_pkg` only; copy what you keep. The header is already in host byte order.
- **One thread, unless you ask for more.** Like the rest of asnw, a server or a client belongs to the thread whose loop runs it, and `rpc_send` must be called on the thread of the connection. To do slow work for a request, hand it to `nw_job` and reply from its finish callback with `rpc_svr_send`, by the id of the connection. A server with a thread count is the exception, see "Several threads".
- **Errors are yours to log.** Nothing here writes one. A packet that fails to decode closes the connection and `on_error_msg` of the server or the client says why; without that callback nothing tells. A `max_pkg_size` that is too small for what the peer sends shows up there as `decode msg error: -2`.
- **The sender is not held back.** `rpc_send` sends a packet of any size; whether it is too big is for the receiver to say, with its `max_pkg_size`, and its answer is to close the connection.
- **Linux only**, like the library (`<endian.h>`).
- `rpc_clt_release` must not be called from one of the client's callbacks.

## Tests

`unittest/t_rpc.c` (request and reply, heartbeats, a connection that sends no heartbeat, the size limit, errors), `t_rpc_hub.c` (a server on threads, answers from another thread, the thread callbacks, a post), `t_rpc_hub_send.c` (results handed to the worker of a connection, `on_hub_send`), `t_rpc_broadcast.c` (to everybody, on one thread and on several, a client that does not read), `t_rpc_dgram.c` (over udp), `t_rpc_decode.c` (sizes, checksum, the buffer of `rpc_pack`), `t_rpc_failover.c` (dead servers, a server that does not answer heartbeats, a server by name, a client stopped from `on_close`), `t_rpc_pool.c` (replies in any order, timeouts, lost connections, keys, the limit, a release) and `t_rpc_checksum.c`, all run by `make check`.
