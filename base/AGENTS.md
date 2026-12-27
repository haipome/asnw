# asnw: notes for AI agents, using the library

asnw is an asynchronous network and threading library in C on top of libev
(github.com/haipome/asnw), for Linux, built with gcc or clang. This
directory is the library itself: the loop, connections, threads. Its only
dependencies are libev and pthread. `make` here builds `libasnw.a`: link
with `-lasnw -lev -lpthread`, or compile the `.c` files into the program.

HTTP and WebSocket, a server and a client each, are in `http/`, next to
this directory, on top of this library: `http/makefile` says which library
has what, and what it needs. These notes are for both.

It is designed for servers that run as long-lived processes: daemons that
are started once and stay up, not programs that start, do one thing and
exit.

**The headers are the documentation.** Each `nw_*.h` starts with a comment
that explains the module, and every callback and function is described
where it is declared. Read the header of a module before using it; do not
guess a signature.

To change the library itself, read `AGENTS.md` at the root of its
repository first. It also has the decisions that may look like bugs.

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
