# asnw: notes for AI agents

asnw is an asynchronous network library in C on top of libev
(github.com/haipome/asnw), for Linux, built with gcc or clang. This
directory is the whole library. The only dependencies are libev and
pthread. `make` in this directory builds `libasnw.a`: link with
`-lasnw -lev -lpthread`, or compile the `.c` files into the program.

It is designed for servers that run as long-lived processes: daemons that
are started once and stay up, not programs that start, do one thing and
exit.

**The headers are the documentation.** Each `nw_*.h` starts with a comment
that explains the module, and every callback and function is described
where it is declared. Read the header of a module before using or changing
it; do not guess a signature.

## Modules

| Module | What it is | Reach for it when |
|---|---|---|
| `nw_svr` | Server: tcp, udp, unix stream / dgram / seqpacket, same callbacks for all | You write a server with a protocol of your own |
| `nw_clt` | Client: one connection to one of its servers (addresses or names), goes on to the next when one fails, reconnects by itself | A service keeps a long connection to another one |
| `nw_hub` | A `nw_svr` on N worker threads, one thread accepts | One thread is not enough (or several processes, see "Several workers" below) |
| `nw_http` | HTTP/1.0 and 1.1 server. `thread_count` runs it on a hub | You expose an HTTP interface |
| `nw_ws` | WebSocket server (RFC 6455). `thread_count` runs it on a hub | You push to browsers or apps |
| `nw_job` | Thread pool: work on worker threads, result back on the loop thread | Something blocks: a database query, a disk read |
| `nw_req` | HTTP GET and POST on a thread of its own, response back on the loop thread | The occasional request inside a trusted network: fetching a configuration, posting an alert |
| `nw_dns` | Name lookup (getaddrinfo) off the loop thread | You resolve a name yourself; `nw_clt` already uses it |
| `nw_state` | Pending requests by id, each with a timeout | You wait for the answer to something you sent |
| `nw_timer` | One-shot and repeating timers | |
| `nw_ses` | A session: one socket and its buffers | You receive it in callbacks; `nw_ses_send` and flow control live here |
| `nw_loop` | The event loop of the thread: `nw_loop_run`, `nw_loop_break`, `nw_loop_release` | |
| `nw_sock` | Addresses: `nw_sock_addr_parse("tcp@127.0.0.1:80")`, socket options | |
| `nw_buf` | Buffer pool and object cache | Internal; a program rarely needs it |
| `nw_dict` | Hash table with uint64 keys | Internal, usable on its own |

## The shape of a program

Fill a `cfg` struct and a `type` struct (the callbacks), create, start, run
the loop. **Always `memset` both structs to 0 first**: unset fields mean
"default" or "not used", and new fields are added over time.

```c
# include <string.h>
# include "nw_svr.h"

static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    /* where does the first message end? > 0: its size, 0: not complete
     * yet, < 0: broken data, close the connection */
    char *end = memchr(data, '\n', max);
    return end ? end - (char *)data + 1 : 0;
}

static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    nw_ses_send(ses, data, size);
}

int main(void)
{
    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    if (nw_sock_addr_parse("tcp@127.0.0.1:1234", &bind.addr, &bind.sock_type) < 0)
        return 1;
    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.max_pkg_size = 10240;
    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = decode_pkg;
    type.on_recv_pkg = on_recv_pkg;

    nw_svr *svr = nw_svr_create(&cfg, &type, NULL);
    if (svr == NULL || nw_svr_start(svr) < 0)
        return 1;
    nw_loop_run();
    nw_svr_release(svr);
    nw_loop_release();
    return 0;
}
```

A client is the same with `nw_clt_cfg` (`addrs` and `addr_count`: one
server or several, each an address or a name, as `nw_sock_addr_parse`
gives them), `nw_clt_type`, `nw_clt_create`, `nw_clt_start`. An
HTTP server sets `on_request` in `nw_http_svr_type` and answers with
`nw_http_reply_body` or `nw_http_reply`. Complete examples are in the
`example/` directory of the repository: `echo_server.c`, `ping_clt.c`,
`http_server.c`, `ws_server.c`, `hub_server.c`, `req_get.c`,
`reuse_port_server.c`, and `tcp_proxy.c` for flow control and for a
server connection and a client that belong together.

## Rules that are easy to get wrong

1. **One loop per thread, no locks.** What a thread creates (server,
   client, timer, job pool) belongs to that thread and its callbacks run
   there, inside `nw_loop_run`. Never touch an object of another thread.
   The functions that may be called from any thread say so in their
   header: `nw_job_add`, `nw_hub_send` / `close` / `shutdown` /
   `broadcast` / `run`, `nw_http_reply_id`, the `nw_ws_*_id` and broadcast
   functions.

2. **Never block in a callback.** No sleep, no blocking read, no database
   call, no `getaddrinfo`. Blocking work goes to `nw_job`, a URL to
   `nw_req`, a name to `nw_dns`.

3. **Keep `ses->id`, not the `nw_ses` pointer.** A `nw_ses` is valid until
   its connection closes, then the memory is reused for another client.
   Across anything asynchronous keep the id (unique, never 0, never
   reused) and use `nw_svr_send(svr, id, ...)`, `nw_svr_get`,
   `nw_http_reply_id`, `nw_ws_send_text_id`.

4. **What a callback is given is only valid inside the callback.** The
   `data` of `on_recv_pkg`, a `nw_http_request` and everything it points to
   (parsed in place), a `nw_req_response`, a `nw_job_entry`. Copy what you keep.

5. **`decode_pkg` only tells where a message ends.** It must not send,
   close, or keep state about the connection. A message it accepts goes to
   `on_recv_pkg` at once and exactly once, so it may rewrite that message in
   place; data it returns 0 for is decoded again and must be left as it is.

6. **After `nw_ses_send` returns -1, do not use the session**: for a
   connection it is closed already. 0 means sent or queued, not delivered.

7. **`nw_svr_close` drops what was not sent yet.** To say something
   last, send it and call `nw_svr_shutdown`. It waits 2 seconds at most:
   with a lot still queued, wait for `on_drain` first.

8. **Sending is not limited by default.** `buf_limit` 0 queues without
   bound. A program that sends a lot to slow peers looks at
   `nw_ses_pending(ses)` and uses `on_drain`, or `nw_ses_pause_read`: the
   library reports the facts, the program decides the policy.

9. **A client may not be connected.** Check `nw_clt_connected(clt)` before
   sending. `on_close` is called once per lost connection or failed
   attempt; the client goes on by itself: to the next server of its list
   at once, and after `reconnect_timeout` seconds when all of them have
   failed. To stay closed, call `nw_clt_stop` in `on_close`. A datagram
   client only ever uses the first server of its list.

10. **Release order.** Release what adds work before what does it: a hub
    or server before the `nw_job` its callbacks add to. `nw_loop_release`
    comes last. A thread of your own that used the library calls it
    before it exits; on the main thread it is also what stops the threads
    of `nw_dns` and `nw_req`.

11. **Per connection data** is `ses->privdata`. It comes from
    `on_privdata_alloc` / `on_privdata_free` in `nw_svr_type`, or, in a
    server without `on_privdata_alloc`, the application sets it in
    `on_open` and cleans up in `on_close`. On a connection of `nw_http` or
    `nw_ws` it belongs to that module (`nw_ws_privdata` is the place there);
    `ses->svr` is the `nw_svr`, and `svr->privdata` is what was given to
    `nw_svr_create`. For a client `ses->privdata` is what was given to
    `nw_clt_create`.

## Several workers

`nw_hub` (or `thread_count` in the cfg of `nw_http` / `nw_ws`) gives each
connection to one of N worker threads, where all its callbacks run. The
callbacks stay as they are if they only use per connection data; data
shared between connections is then used by several threads and is the
program's to lock, or to keep once per thread (set up in
`on_thread_start`). To reach a connection of another thread, use its id.

For blocking work on a hub, create one `nw_job` on the main thread, call
`nw_job_add` from the workers, and answer by id from `on_finish`, which
runs on the main thread.

Threads are one of three ways to have several workers. The other two are
processes: each with a server of its own on the same port (`reuse_port`
in the cfg, `example/reuse_port_server.c`), or one that accepts and passes
every connection to a worker (`example/listener_worker.c`). Processes
share nothing and fail one at a time; threads reach each other's
connections by id for next to nothing. "Several workers" in the README of
the repository compares the three.

A program that forks does so before it uses anything of the library, and
every process creates its own objects: a child does not take the threads
of its parent along.

## Decisions that are not bugs

These were considered and decided. Do not "fix" them, and do not propose
them again without a new reason:

- **Nothing is freed at the moment it is given back to a pool or a
  cache.** The library relies on it: memory returned to a `nw_cache` or
  `nw_buf_pool` stays readable (a session is still read after it is
  closed, a callback that closed its connection still reads its message,
  an iterator steps off a deleted entry). Freeing it there creates
  use-after-free; it has been tried. Memory is given back later and from
  a timer only: every `nw_svr` calls `nw_buf_pool_shrink` for its bufs and
  `nw_cache_shrink` for its sessions once a minute, keeping as many free
  ones as are in use and at least 64. That policy lives in `nw_svr.c`, the
  two functions only take the number to keep. The other caches (dict
  entries, `nw_state`, `nw_job`, the connections of `nw_http` and `nw_ws`)
  and the pool of a client are not shrunk: they are small, or have no
  timer of their own to do it from.
- **`buf_limit` defaults to unlimited**, and there is no built-in rate
  limiting or backpressure policy. That belongs to the program.
- **`nw_clt` has no reconnect backoff, no idle timeout and no heartbeat.**
  Connections between services are few; heartbeats belong to the protocol
  above (see `wrapper/ut_rpc_clt.c` in the repository).
- **`nw_clt` has no preference among its servers.** They have their turn
  in the order of the list, and a lost connection sends the client on to
  the next one, not back to the first: which server comes first is said
  by the order the program gives, there is no primary to return to.
- **`reuse_port` is off by default**, and is one switch of the cfg, not of
  each bind. Off, because a second server started by mistake must fail to
  bind, not take a share of the clients. In the cfg, because every program
  sets its cfg to 0 first and few do so for their binds.
- **A `nw_addr` can hold a host name** (`NW_SOCK_AF_NAME`), of at most
  `NW_SOCK_MAX_NAME` - 1 characters: the room of a unix path, so that
  sessions are no bigger for it. Only `nw_clt` takes one.
- **No TLS, no HTTP/2, no general HTTP client.** `nw_req` is GET and POST
  over plain HTTP inside a trusted network, on purpose: no https, no
  request headers, no retries. For TLS put a proxy in front of a server
  and a local forwarder (stunnel ...) in front of a client; use libcurl
  for a real HTTP client.
- **`nw_ws` does not check that a text message is valid UTF-8.** It is
  listed as not supported in `nw_ws.h`. A program that passes the text of
  one client on to browsers checks it first, as a browser closes its
  connection on text that is not UTF-8; one that parses what it receives
  has no need to.
- **`nw_ses_send` takes one block, and per connection data comes from
  `on_privdata_alloc` only.** A send of several parts (`writev`) and a
  `privdata_size` in the type were looked at and left out: each saves the
  layers above a few lines and gives the core a second way to do one
  thing. A protocol puts its header and payload together itself.
- **`nw_dns` and `nw_req` start two threads for each loop thread that uses
  them**, not one pool shared by all: nothing is shared between loop
  threads, and each stops its own in `nw_loop_release`.
- **A struct is cast from the libev watcher that is its first member**
  (`nw_ses`, `nw_timer`). It is the convention of libev and needs no
  assert.
- **The code is GNU C11 for Linux**: `void *` arithmetic, `%m`, `__thread`,
  `accept4`, `<endian.h>`. It does not build as ISO C and is not meant to.
- **Timeouts of `nw_svr` are accurate to about a second**, checked by one
  timer that walks the connections.
- **`wrapper/ut_rpc`** in the repository is an example of a protocol on
  top of the library, not something to build production systems on. Its
  header is a packed struct (`#pragma pack(1)`) that `rpc_decode` reads
  and converts to host byte order where it lies in the read buffer,
  without a copy: rule 5 allows it, and it is on purpose.
- **Plain C, kept simple.** No C++, no new dependency, no configuration
  knob without a user for it. A fixed constant beats an option.

## Names

New names follow the ones that exist. The patterns:

- **Functions** are `nw_<module>_<verb>`, types `nw_<module>`, its config
  `nw_<module>_cfg`, its set of callbacks `nw_<module>_type`, a single
  callback `nw_<module>_callback`, an iterator `nw_<module>_iterator` with
  `nw_<module>_iter_init` and `nw_<module>_next`. No `_t` suffix.
- **Life of an object**: `create`, `start`, `stop`, `release`, for
  servers and clients alike. `stop` and `release` act on the object,
  `close` and `shutdown` on one of its connections: `close` drops it now,
  `shutdown` closes it once what is pending was sent (`nw_svr_close`,
  `nw_svr_shutdown`, `nw_hub_close`). `free` gives an item back to a pool
  (`nw_buf_free`), `cancel` forgets something asynchronous
  (`nw_dns_cancel`).
- **Callbacks** start with `on_`. The one exception is `decode_pkg`, which
  is a question, not an event. A connection of a server opens and closes:
  `on_open`, `on_close`, in `nw_svr`, `nw_hub`, `nw_http` and `nw_ws`. A
  client connects, or fails to: `on_connect(ses, result)`, `on_close`.
- **By id**: a function that takes an id instead of a `nw_ses` gets the
  `_id` suffix only when the `nw_ses` version has the same name:
  `nw_http_reply` / `nw_http_reply_id`. `nw_svr_send` and `nw_hub_send`
  take an id and need no suffix, their `nw_ses` version being
  `nw_ses_send`.
- **Limits** are `max_<unit>_size` in a cfg (`max_pkg_size`,
  `max_request_size`, `max_message_size`) and `NW_<MODULE>_MAX_<WHAT>` as
  constants; a default is `NW_<MODULE>_DEFAULT_<WHAT>`. Times are seconds
  in a `double`, called `<what>_timeout` or `<what>_interval`.
- **Parameters**: bytes are `data, size`, never `len`. The pointer of the
  user is `privdata`. An array is a plural with its count: `binds` and
  `bind_count`, `headers` and `header_count`.

Words that mean one thing each:

| Word | Means | As in |
|---|---|---|
| `request`, `response` | The two HTTP messages, as nouns | `nw_http_request`, `nw_req_response`, `on_request` |
| `reply` | To answer the peer, as a verb | `nw_http_reply`, `nw_http_reply_body` |
| `req`, `rsp` | Variables and parameters only, never part of a type | `nw_http_response *rsp` |
| `result` | What a job produced | `entry->result` |
| `query` | A name lookup on its way | `nw_dns_query` |
| `msg` | The text of an error, for a person | `on_error_msg`, `rsp->error_msg` |
| `message` | A WebSocket message | `on_message`, `max_message_size` |
| `pkg` | One message of the application on a `nw_svr` or `nw_clt` | `decode_pkg`, `on_recv_pkg` |
| `body` | The payload of an HTTP message | `req->body`, `body_size` |
| `bind` | An address a server listens on | `binds`, `bind_count` |
| `name` | The name of a server to connect to | `tcp@db.internal:5432`, `NW_SOCK_MAX_NAME` |
| `local`, `peer` | The two ends of a socket | `ses->local_addr`, `ses->peer_addr` |
| `ses` | A connection, in the names of a server | `ses_count`, `nw_svr_get` returns one |
| `post` | The HTTP method | `nw_req_post` |
| `run` | To have a function called on another thread | `nw_hub_run` |

## Changing the library

Style, as in the existing files: 4 spaces, `# include` and `# define` with
a space after `#`, `snake_case` with the `nw_` prefix for everything
public, static helpers without it, no braces around a single statement
that stands alone, no cast where a `void *` is assigned. Atomic operations
are written with `__atomic_*`. Comments are short lower-case English and
say why, not what. A public function or callback is documented in the
header, where its users look.

The tests are in the repository, not in this directory. From its root:

```
make check            unit tests, debug build
make check-asan       AddressSanitizer + UBSan
make check-tsan       ThreadSanitizer
make check-valgrind   valgrind memcheck
make check-shrink     AddressSanitizer, with servers that give their free
                      bufs and sessions back every millisecond, all of them
make VARIANT=release check
make lint             gcc -Wextra and cppcheck
make check-asan T=t_echo      one test only
```

A change is not done until all of them pass, and their output has been
read: a sanitizer report is a failure even when the test itself passes.
Anything with threads is run several times under TSan. A fix comes with a
test in `unittest/t_*.c` that fails without it; a new module comes with
tests and a paragraph in `README.md`.

Things the code depends on that are easy to break:

- A callback may close its own connection, or release other ones, and the
  library goes on reading the session afterwards: see the note on pools
  above before touching anything that frees memory. `make check-shrink` is
  the test for it: what a server gives back once a minute is given back
  at once there, so a read of freed memory cannot stay hidden.
- A session is closed before its close callback runs, never after.
- One read per readable event for streams: the loop stops after a short
  read. Do not turn it back into "read until EAGAIN".
- Every socket is created non-blocking and close-on-exec, at creation
  (`SOCK_NONBLOCK | SOCK_CLOEXEC`, `accept4`), not with a later `fcntl`.
- Worker threads of the library block all signals; signals are for the
  threads of the program.
- Code that runs on a worker thread (`on_job` of `nw_job`, and the inside
  of `nw_dns` and `nw_req`) uses nothing of the library but what it was
  given.
