# asnw: notes for AI agents

asnw is an asynchronous network and threading library in C on top of libev
(github.com/haipome/asnw), for Linux, built with gcc or clang. This
directory is the library itself: the loop, connections, threads. Its only
dependencies are libev and pthread. `make` here builds `libasnw.a`: link
with `-lasnw -lev -lpthread`, or compile the `.c` files into the program.

HTTP and WebSocket, a server and a client each, are in `http/`, next to
this directory, a library on top of this one. `make` there builds
`libnwhttp.a` (it needs zlib and libcurl): a program that uses it adds
`http/` to its include path and links with
`-lnwhttp -lasnw -lev -lpthread -lz`, and `-lcurl` if it uses
`nw_http_clt`. These notes are for both.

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
| `nw_svr` | Server: tcp, udp, unix stream / dgram / seqpacket, same callbacks for all; the PROXY protocol behind a load balancer | You write a server with a protocol of your own |
| `nw_clt` | Client: one connection to one of its servers (addresses or names), goes on to the next when one fails, reconnects by itself | A service keeps a long connection to another one |
| `nw_hub` | A `nw_svr` on N worker threads, one thread accepts | One thread is not enough, and the connections reach each other or share data (a service without global state runs as several processes instead, see "Several workers" below) |
| `nw_cli` | A command line (telnet, nc): a line typed is a command of the program, with `argc` and `argv` | The people who run the program need to look inside it or change something while it runs |
| `nw_exe` | One thread with a loop of its own and a queue: tasks from any thread, done one by one, nothing comes back | The work needs several cpus, but requests for the same thing must be done in order: divide the keys among several exes (the orders of one user in a matching engine, behind a hub) |
| `nw_job` | Thread pool: work on worker threads, result back on the loop thread | Something blocks: a database query, a disk read |
| `nw_req` | HTTP GET and POST on a thread of its own, response back on the loop thread | The occasional request inside a trusted network: fetching a configuration, posting an alert |
| `nw_dns` | Name lookup (getaddrinfo) off the loop thread | You resolve a name yourself; `nw_clt` already uses it |
| `nw_state` | Pending requests by id, each with a timeout | You wait for the answer to something you sent |
| `nw_timer` | One-shot and repeating timers | |
| `nw_log` | A log: a line costs the thread that logs it no lock and no system call; a thread of the library writes, rotates and expires the files. Macros for each level (`log_error` ...) | Any thread logs, without waiting for the disk. Created after any fork |
| `nw_ses` | A session: one socket and its buffers | You receive it in callbacks; `nw_ses_send` and flow control live here |
| `nw_loop` | The event loop of the thread: `nw_loop_run`, `nw_loop_break`, `nw_loop_release`, `nw_loop_signal` | |
| `nw_sock` | Addresses: `nw_sock_addr_parse("tcp@127.0.0.1:80")`, socket options | |
| `nw_buf` | Buffer pool and object cache | Internal; a program rarely needs it |
| `nw_dict` | Hash table with uint64 keys | Internal, usable on its own |

In `http/`:

| Module | What it is | Reach for it when |
|---|---|---|
| `nw_http` | What more than one of the modules below needs: request, response, parsing, close codes. No network in it | Included by their headers, not by you |
| `nw_http_svr` | HTTP/1.0 and 1.1 server, behind a web server or a gateway, not facing browsers. `thread_count` runs it on a hub | You expose an HTTP interface to services and proxies |
| `nw_http_clt` | HTTP client on libcurl, on the loop: https, HTTP/2, keep-alive, many requests at a time | You call an API all the time, or over https |
| `nw_ws_svr` | WebSocket server (RFC 6455). `thread_count` runs it on a hub | You push to browsers or apps |
| `nw_ws_clt` | WebSocket client on a `nw_clt`, reconnects by itself; `wss://` through a proxy that does the TLS | You read a feed that is offered over WebSocket |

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
`nw_http_reply_body` or `nw_http_reply`. Complete programs are in the
`example/` directory of the repository.

## Rules that are easy to get wrong

1. **One loop per thread, no locks.** What a thread creates (server,
   client, timer, job pool) belongs to that thread and its callbacks run
   there, inside `nw_loop_run`. Never touch an object of another thread.
   The functions that may be called from any thread say so in their
   header: `nw_job_add`, `nw_exe_add`, `nw_hub_send` / `close` / `shutdown` /
   `broadcast` / `post`, `nw_http_reply_id`, the `nw_ws_*_id` and broadcast
   functions.

2. **Never block in a callback.** No sleep, no blocking read, no database
   call, no `getaddrinfo`. Blocking work goes to `nw_job`, a URL to
   `nw_req`, a name to `nw_dns`.

3. **Keep `ses->id`, not the `nw_ses` pointer.** A `nw_ses` is valid until
   its connection closes, then the memory is reused for another client.
   Across anything asynchronous keep the id (unique, never 0, never
   reused) and use `nw_svr_send(svr, id, ...)`, `nw_svr_close_id`,
   `nw_svr_get`, `nw_http_reply_id`, `nw_ws_send_text_id`.

4. **What a callback is given is only valid inside the callback.** The
   `data` of `on_recv_pkg`, a `nw_http_request` and everything it points to
   (parsed in place), a `nw_req_response`, a `nw_job_entry`, the `data` of
   `on_task`, `on_send` and `on_post`. Copy what you keep.

5. **`decode_pkg` only tells where a message ends.** It must not send,
   close, or keep state about the connection. A message it accepts goes to
   `on_recv_pkg` at once and exactly once, so it may rewrite that message in
   place; data it returns 0 for is decoded again and must be left as it is.

6. **`nw_ses_send` returning -1 means that the connection is over** (or,
   for a client, that it is not there yet).
   `on_error_msg` and `on_close` are called from the loop, as soon as the
   running callback has returned, never from inside the send: `ses` and its
   `privdata` are good until then, and a walk through a list that
   `on_close` changes is safe. Nothing more is sent or received on it. Do
   not free in the -1 branch what `on_close` frees too. 0 means sent or
   queued, not delivered. A datagram that fails closes nothing.

7. **`nw_svr_close` drops what was not sent yet.** To say something
   last, send it and call `nw_svr_shutdown`. What is queued goes out for as
   long as the peer takes it, however much it is; a peer that takes nothing
   for 10 seconds is given up.

8. **Sending is not limited by default.** `buf_limit` 0 queues without
   bound. A program that sends a lot to slow peers looks at
   `nw_ses_pending(ses)` and uses `on_drain`, or `nw_ses_pause_read`: the
   library reports the facts, the program decides the policy.

9. **A client may not be connected.** Check `nw_clt_connected(clt)` before
   sending. `on_close` is called once per lost connection or failed
   attempt; the client goes on by itself: to the next server of its list
   at once, and after `reconnect_timeout` seconds when all of them have
   failed (a connection that ends within a second counts as a failure). To
   stay closed, call `nw_clt_stop` in `on_close`. The list is put in a
   random order by `nw_clt_create`: do not count on the first one being
   tried first. A datagram client uses one of them and no other.

10. **Release order.** Release what adds work before what does it: a hub
    or server before the `nw_job` its callbacks add to. A hub and the
    `nw_exe` that answers through it need each other: `nw_exe_stop`, then
    release the hub, then the exe. `nw_loop_release` comes last. A thread
    of your own that used the library calls it before it exits; on the
    main thread it is also what stops the threads of `nw_dns` and
    `nw_req`.

11. **Per connection data** is `ses->privdata`. It comes from
    `on_privdata_alloc` / `on_privdata_free` in `nw_svr_type`, or, in a
    server without `on_privdata_alloc`, the application sets it in
    `on_open` and cleans up in `on_close`. On a connection of
    `nw_http_svr` or `nw_ws_svr` it belongs to that module
    (`nw_ws_privdata` is the place there);
    `ses->svr` is the `nw_svr`, and `svr->privdata` is what was given to
    `nw_svr_create`. For a client `ses->privdata` is what was given to
    `nw_clt_create`.

12. **`nw_log`: after any fork, never in a signal handler, released
    last.** Create the logs after any fork: their thread does not go on
    in a child, which is not to use the logs of its parent. Do not log in
    a signal handler, a short line neither (`vsnprintf` may allocate, and
    the time of a line takes the lock of `localtime_r`): watch the signal
    with `nw_loop_signal`, whose callback runs in the loop and may log;
    for a crash, `nw_log_catch_crashes`, whose handler calls only
    `nw_log_flush_all_signal` and `nw_log_backtrace_signal` (a handler of
    one's own does the same, and not with `SA_RESETHAND`: see the header).
    Release a log once the threads that log
    to it are done (the servers, hubs, exes and jobs released first), and
    before `nw_loop_release`.

## Several workers

`nw_hub` (or `thread_count` in the cfg of `nw_http_svr`, `nw_ws_svr`, `rpc_svr`)
gives each connection to one of N worker threads, where all its callbacks
run. The callbacks stay as they are if they only use per connection data;
data shared between connections is then used by several threads and is
the program's to lock, or to keep once per thread (set up in
`on_thread_start`). To reach a connection of another thread, use its id.

The hub thread has none of the connections. To learn something about
them it asks the workers:
`nw_hub_run(hub, on_job, on_finish, on_cleanup, privdata)` runs `on_job`
once on every worker, then `on_finish` and `on_cleanup` once, back on the
hub thread. Only the hub thread may call it. `privdata` is passed on as it
is, nothing is copied: give it a place for every worker, which each fills
in for itself, read it in `on_finish` and free it in `on_cleanup`. As in a
`nw_job`, `on_cleanup` is the one that is always called: releasing the hub
skips `on_finish`. Both may be NULL.

To push to the connections that want something (those that subscribed),
from any thread: `nw_hub_post(hub, data, size)` copies the data once and
calls `on_post(hub, index, data, size)` of the type once on every worker.
Each worker keeps its own index of who wants what, filled in by its
callbacks, and sends to them; work that is the same for all of them
(compressing a WebSocket message) is done once, before posting or once per
worker. `nw_hub_broadcast` is for what every connection gets.
`nw_ws_svr`, `nw_http_svr` and `rpc_svr` pass it on as `on_hub_post` of
their types.

A layer with a protocol of its own (`nw_ws_svr`, `nw_http_svr`, `rpc_svr`)
sets `on_send` in the `nw_hub_type`: what `nw_hub_send` and `nw_hub_broadcast`
bring is then given to it on the worker of the connection, in place of
being sent as it is. `rpc_svr` hands it on as `on_hub_send`, for what
`rpc_hub_send` brings: a thread behind the hub (an exe) sends its plain
results, and the worker puts the reply together. `nw_hub_send_raw` and
`nw_hub_broadcast_raw` go past `on_send`, for bytes ready to go out.

On the `hub` of a `nw_ws_svr` or `nw_http_svr` call only `nw_hub_run` and
`nw_hub_post`. Their `on_send` takes what comes for a message of the
module's own, without a check: `nw_hub_send` and `nw_hub_broadcast` with
bytes of the program read and write out of bounds, and the `_raw` forms
send bytes that are no frame and no response. To send there are
`nw_ws_send_text_id`, `nw_ws_broadcast_text`, `nw_http_reply_id` and the
like.

`nw_exe` is for work that needs several cpus but where requests for the
same thing have to be done in order (the orders of one user in a matching
engine). A key says what the same thing is; the keys are divided among
several `nw_exe`, each a thread with a loop of its own, and a request goes
to the exe of its key. One key is then always done by the same thread, in
order, without a lock or a queue for each key, and different keys at the
same time. What belongs to one key needs no lock; what the keys share (the
order book of a market, where the orders of all users meet) is still
shared and the program's to lock. One exe alone is the case where nothing
is shared. Work that blocks is for `nw_job`, not for an exe.

A worker hands the request over with `nw_exe_add(exe, data, size)`, which
copies the bytes into the queue of the exe; `on_task` runs on the thread
of the exe with that copy, one task at a time and in order, does the work
and answers with `nw_hub_send` by id. Nothing comes back to the worker.
`nw_exe_add` returns -1 when the queue (`queue_size` bytes) is full or the
exe was stopped; `nw_exe_pending` gives the number of tasks that wait and
the bytes of the queue they hold.

For blocking work on a hub, create one `nw_job` on the main thread, call
`nw_job_add` from the workers, and answer by id from `on_finish`, which
runs on the main thread.

The workers can be processes instead: with `reuse_port` set in the cfg,
every process has a server of its own on the same port. This is the first
choice for a service without global state: the data of each process is
its own, so nothing is locked and there is no concurrency to think about.
Threads are for connections that have to reach each other or use the same
data in memory. Fork before anything of the library is used: a child does
not take the threads of its parent along, and shares every socket that was
open. The one exception is a parent that ends at once, as in `daemon()`:
the thread that forked is the one left in the child, and its loop gets an
epoll of its own there (`nw_loop` calls `ev_loop_fork` from a
`pthread_atfork` handler; `EVFLAG_FORKCHECK` is not used, it costs a
`getpid` per turn of the loop). Threads still do not come along: `nw_dns`
and `nw_req` forget theirs in the child (their own `pthread_atfork`) and
start new ones when asked, but a hub, exe or job pool of the program is
gone, so those are created after the fork.

## Decisions that are not bugs

These were considered and decided. Do not "fix" them, and do not propose
them again without a new reason:

- **Nothing is freed at the moment it is given back to a pool or a
  cache.** The library relies on it: such memory stays readable (a session
  is still read after it is closed, a callback that closed its connection
  still reads its message, an iterator steps off a deleted entry). Freeing
  it there creates use-after-free; it has been tried. Memory is given back
  from a timer only: once a minute every `nw_svr` shrinks its bufs and its
  sessions, keeping as many free ones as are in use and at least 64. The
  other caches and the pool of a client are small and are not shrunk.
- **`buf_limit` defaults to unlimited**, and there is no built-in rate
  limiting or backpressure policy. That belongs to the program.
- **`nw_clt` has no reconnect backoff, no idle timeout and no heartbeat.**
  Connections between services are few; heartbeats belong to the protocol
  above.
- **`nw_clt` has no preference among its servers**, and no option for one:
  their order is random, so that the clients of a service spread over them,
  and a lost connection sends the client on to the next one, not back to
  the one before. Which server gets which request is not its concern: it
  is one connection. A program that needs that has a client for each server
  and chooses among them.
- **`reuse_port` is off by default**, so that a second server started by
  mistake fails to bind. It is a switch of the cfg, which every program
  sets to 0 first, not of each bind.
- **A `nw_addr` can hold a host name** (`NW_SOCK_AF_NAME`), of at most
  `NW_SOCK_MAX_NAME` - 1 characters: the room of a unix path, so that
  sessions are no bigger for it. Only `nw_clt` takes one.
- **No TLS and no HTTP/2 of its own.** They are for a proxy or a forwarder
  in front (a `wss://` url of `nw_ws_clt` goes through one too), and
  `nw_http_clt` has them from libcurl. `nw_req` stays what it is, GET and
  POST over plain HTTP inside a trusted network with nothing to link: no
  https, no request headers, no retries.
- **`nw_ses_send` writes at once; sends are not delayed to batch them.**
  A message that the socket takes goes out without being copied or kept.
  Holding messages until the end of the turn would keep each one in a buf
  (up to `max_pkg_size`) to save some system calls. A program with several
  messages at once puts them into one buffer and sends that
  (`rpc_svr_send_raw` takes several packets).
- **The library names only the threads it keeps for itself** (`nw_dns`,
  `nw_req`, `nw_log`). The workers of a hub, a job pool or an exe are the program's
  to name, in their `on_thread_start`.
- **`nw_ws_svr` does not check that a text message is valid UTF-8.** A
  program that passes the text of one client on to browsers checks it
  first.
- **`nw_ws_svr` compresses without context takeover, in both
  directions.** The server answers so to every offer of permessage-deflate (RFC 7692 lets it
  ask that of the client too): no connection keeps compression state, and
  a broadcast is compressed once. A message that does not get smaller is
  sent plain; the extension decides it per message.
- **`nw_ses_send` takes one block, and per connection data comes from
  `on_privdata_alloc`.** A send of several parts and a `privdata_size`
  were left out: a second way to do one thing.
- **A `nw_exe` is one thread and brings nothing back.** No `thread_count`:
  the program creates several and chooses one, as only it knows what
  belongs together. No `on_finish`: an answer is a message of its own, by
  id. A task is bytes copied into a queue of fixed size, not a pointer:
  nothing is allocated for it, and nothing has to be freed on another
  thread. The queue takes no lock, but what makes it fast is that the
  thread does not sleep between tasks (`spin_timeout`), not the missing
  lock.
- **`nw_log` drops a line when its buffer is full**, counted and told in
  the file: a thread that logs never waits for the disk. One thread writes
  the files of all the logs of the process, every 10 ms.
- **`nw_dns` and `nw_req` start threads of their own for each loop thread
  that uses them**, not one pool for all: loop threads share nothing. Two
  by default; `nw_dns_set_threads` / `nw_req_set_threads` set another
  number for the thread before its pool starts, not a size that changes
  while it runs.
- **A struct is cast from the libev watcher that is its first member**
  (`nw_ses`, `nw_timer`): the convention of libev, no assert needed.
- **Timeouts of `nw_svr` are accurate to about a second**, checked by one
  timer that walks the connections.
- **Plain C for Linux, kept simple.** GNU C11 (`void *` arithmetic, `%m`,
  `__thread`), no C++, no new dependency (zlib and libcurl are the
  ones taken, and only by `http/`), no configuration knob without a user
  for it. A fixed constant beats an option.
- **The headers are for C++ too** (C++11). A new one has its declarations
  in `extern "C"`, after its includes, as the others do, and goes into
  `unittest/t_cpp.cpp`.

## Names

New names follow the ones that exist:

- **The prefix** says what a thing is: `nw_` for the library and for `http/`,
  `as_` for a client of an outside service. `rpc/` is a protocol on top that
  a program may replace by its own, and has a prefix of its own, `rpc_`.
- **Functions** are `nw_<module>_<verb>`, types `nw_<module>`, its config
  `nw_<module>_cfg`, its callbacks `nw_<module>_type`, a single callback
  `nw_<module>_callback`. No `_t` suffix.
- **Life of an object**: `create`, `start`, `stop`, `release`. `close` and
  `shutdown` act on one connection: `close` drops it now, `shutdown`
  closes it once what is pending was sent. `free` gives an item back to a
  pool, `cancel` forgets something asynchronous.
- **Callbacks** start with `on_`, except `decode_pkg`, which is a question,
  not an event. A connection of a server opens and closes (`on_open`,
  `on_close`); a client connects, or fails to (`on_connect`, `on_close`).
- **By id**: a function that takes an id instead of a `nw_ses` gets the
  `_id` suffix only when the `nw_ses` version has the same name
  (`nw_http_reply` / `nw_http_reply_id`, but `nw_svr_send`).
- **Limits** are `max_<unit>_size` in a cfg and `NW_<MODULE>_MAX_<WHAT>` as
  constants; a default is `NW_<MODULE>_DEFAULT_<WHAT>`. Times are seconds
  in a `double`, called `<what>_timeout` or `<what>_interval`. Intervals
  are measured with `nw_loop_monotonic`, never with `nw_loop_now` or
  `ev_now`, which move when the time of day is set; a time of day (a
  date) is `nw_loop_now`. Both are read once per turn of the loop.
- **Parameters**: bytes are `data, size`, never `len`. The pointer of the
  user is `privdata`. An array is a plural with its count: `binds`,
  `bind_count`.

Words that mean one thing each:

| Word | Means | As in |
|---|---|---|
| `request`, `response` | The two HTTP messages, as nouns | `nw_http_request`, `nw_req_response` |
| `reply` | To answer the peer, as a verb | `nw_http_reply` |
| `req`, `rsp` | Variables and parameters only, never part of a type | `nw_http_response *rsp` |
| `msg` | The text of an error, for a person | `on_error_msg` |
| `message` | A WebSocket message | `on_message`, `max_message_size` |
| `pkg` | One message of the application on a `nw_svr` or `nw_clt` | `decode_pkg`, `on_recv_pkg` |
| `name` | The name of a server to connect to | `NW_SOCK_MAX_NAME` |
| `ses` | A connection, in the names of a server | `ses_count` |
| `post` | The HTTP method; on a hub, data handed to every worker | `nw_req_post`, `nw_hub_post` |
| `run` | To have a function called on the worker threads | `nw_hub_run` |
| `task` | What a `nw_exe` is given to do: bytes of the program, copied | `nw_exe_add`, `on_task` |
| `call` | To send a request to a service, with a callback for its reply | `rpc_pool_call` |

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

After a change, run the tests of what it touches (`T=<test>`), in the
modes that can tell: anything with threads several times under TSan,
anything that allocates under ASan and valgrind. Read their output: a
sanitizer report is a failure even when the test itself passes. All of
the tests in every mode take a long time; that run is for when it is
asked for, not for every change. A fix comes with a test in
`unittest/t_*.c` that fails without it; a new module comes with tests and
a line in `README.md`. The details go into the header, not there: the
README shows what there is and what to know first.

Things the code depends on that are easy to break:

- `base/` includes nothing of `http/`, and builds without it and without
  zlib and libcurl. What a protocol needs goes into the protocol's own
  directory. In `http/`, what two modules need is in `nw_http`, once, and
  it needs nothing but libc.
- A callback may close its own connection, or release other ones, and the
  library goes on reading the session afterwards: see the note on pools
  above before touching anything that frees memory. `make check-shrink` is
  the test for it: what a server gives back once a minute is given back
  at once there, so a read of freed memory cannot stay hidden.
- A session is closed before its close callback runs, never after.
- A send that fails closes nothing itself: `send_failed` in `nw_ses.c`
  feeds an event to the watcher of the session, which closes it. That
  event must not outlive the session: `watch_stop` takes it out, active
  watcher or not. After every callback that may have sent, the read loops
  ask `has_failed`.
- One read per readable event for streams: the loop stops after a short
  read. Do not turn it back into "read until EAGAIN".
- With `proxy_protocol` a connection waits for its PROXY protocol header
  in `proxy_dict`, not in `ses_dict`, with the decode and receive
  functions of `nw_svr` in place of those of the program: nothing of the
  program sees it before `on_open`, and one that never opens is closed
  without `on_close` (`proxy_pending` in the session). Keep it out of
  everything that counts, finds or walks the connections. A header is
  believed only from a trusted peer (`proxy_trusted`, by the address of
  the socket), never because of what the data looks like: a client that
  came straight could otherwise tell any address.
- Every socket is created non-blocking and close-on-exec, at creation
  (`SOCK_NONBLOCK | SOCK_CLOEXEC`, `accept4`), not with a later `fcntl`.
- What the library sends goes with `MSG_NOSIGNAL`: it never raises
  SIGPIPE, and does not ignore it for the program. hiredis (`as_redis`)
  does not send so, and the crash handler of `nw_log` writes to stderr:
  their headers tell the program to ignore SIGPIPE.
- Worker threads of the library block the signals; signals are for the
  threads of the program. The signals of a fault (SIGSEGV, SIGBUS, SIGFPE,
  SIGILL, SIGABRT, SIGTRAP, SIGSYS) stay open, so that a crash handler of
  the program (`nw_log_catch_crashes`, which catches these seven) runs on
  the worker that crashed (`nw_loop_block_signals`).
  `nw_loop_signal` watches one on the loop of the calling thread, the
  callback runs in the loop; one thread per signal (libev aborts on a
  second loop), and `nw_loop_release` gives the thread's signals up, as
  libev would keep them bound to a dead loop.
- Code that runs on a worker thread (`on_job` of `nw_job`, and the inside
  of `nw_dns` and `nw_req`) uses nothing of the library but what it was
  given. The thread of a `nw_exe` is not one of those: it is a loop thread,
  and its callbacks may use all of the library.
