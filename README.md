# asnw

An asynchronous network and threading library for Linux, written in C on top of [libev](http://software.schmorp.de/pkg/libev.html).

You describe a server or a client with a config struct and a few callbacks; asnw does the sockets, buffering, message framing, reconnecting and timers. One API covers TCP, UDP and unix stream / datagram / seqpacket sockets. HTTP and WebSocket are included, a server and a client each.

- **For servers that run for long:** daemons that are started once and stay up.
- **One event loop per thread, no locks in the callbacks.** When one thread is not enough there are a thread pool, servers on several threads or processes, and threads that each own a part of the state.
- **No dependency but libev.** WebSocket also needs zlib, and the HTTP client libcurl, each a library of its own.
- **No TLS, by design.** Only the HTTP client has it, from libcurl. For the rest put something in front that does it (nginx, haproxy, stunnel ...).

**The headers are the reference.** Each one starts with an overview of its module and documents every field, callback and function. This page only shows what there is and what to know first. [base/AGENTS.md](base/AGENTS.md) has the rules that are easy to get wrong, [AGENTS.md](AGENTS.md) the design decisions and how to change the library, both written for AI agents and useful to people too.

## What is in it

`base/`, the library itself, `libasnw.a`:

| Module | What it is for |
|--------|----------------|
| `nw_svr` | A server with a protocol of your own, on one address or several. |
| `nw_clt` | A client that keeps a connection to one of its servers, goes on to the next when one fails, and reconnects by itself. |
| `nw_req` | The occasional HTTP GET or POST inside a trusted network: fetching a configuration, posting an alert. No https. |
| `nw_dns` | Looking up a name without blocking the loop. `nw_clt` uses it. |
| `nw_job` | Work that blocks, on a pool of threads. The results come back on the loop thread. |
| `nw_hub` | A `nw_svr` on several threads. |
| `nw_exe` | Work that must be done in order, on a thread that takes tasks one by one. |
| `nw_timer` | Calling a function later, once or repeatedly. |
| `nw_state` | Requests you wait for the answer to: found again by id, given up after a while. |
| `nw_log` | A log for many threads that never makes them wait for the disk. Files are rotated by size or by time. |
| `nw_cli` | A command line into the running program, with telnet or nc. |
| `nw_loop` | The event loop, its clocks, and signals. |
| `nw_ses` | One connection: sending and flow control. You get it in the callbacks. |
| `nw_sock` | Parsing addresses, socket options. |
| `nw_buf`, `nw_dict` | Internal: buffers and caches, a hash table. |

`http/`, on top of it (what these share is in `nw_http`):

| Module | What it is for |
|--------|----------------|
| `nw_http_svr` | An HTTP/1.1 API behind a web server or a gateway. |
| `nw_http_clt` | The APIs a service calls all the time: https, HTTP/2, many requests at a time on one thread. On libcurl. |
| `nw_ws_svr` | Pushing to browsers and apps over WebSocket. |
| `nw_ws_clt` | Reading a feed that is offered over WebSocket. Reconnects by itself. |

`clients/`, clients of other services that run on the loop, each a library of its own:

| Module | For | Needs |
|--------|-----|-------|
| `as_redis` | Redis | hiredis |
| `as_mysql` | MySQL, MariaDB | libmariadb |
| `as_pgsql` | PostgreSQL | libpq |
| `as_kafka` | Kafka, producer and consumer | librdkafka |

`rpc/` is a small binary RPC protocol for a trusted network, on top of the library and not a part of it, with heartbeats, failover between servers, and requests that are each told their reply. See [rpc/README.md](rpc/README.md).

## Build

With gcc or clang, on Linux:

```
sudo apt-get install build-essential libev-dev
make lib                    # the library, the HTTP server and rpc, into build/debug
make lib VARIANT=release    # optimized, into build/release
make ws                     # WebSocket, needs zlib1g-dev
make httpclt                # the HTTP client, needs libcurl4-openssl-dev
make as_redis               # one client, needs its library: as_mysql, as_pgsql, as_kafka
```

Plain `make` builds all of it, the examples and the tests too, which need the libraries of all the clients, jemalloc and SQLite: `zlib1g-dev libcurl4-openssl-dev libhiredis-dev libmariadb-dev libpq-dev librdkafka-dev libjemalloc-dev libsqlite3-dev`.

What a program links:

| It uses | Include path | Link with |
|---------|--------------|-----------|
| the library | `base/` | `-lasnw -lev -lpthread` |
| `nw_http_svr` | `base/ http/` | `-lnwhttp -lasnw -lev -lpthread` |
| `nw_ws_svr`, `nw_ws_clt` | `base/ http/` | `-lnwws -lnwhttp -lasnw -lev -lpthread -lz` |
| `nw_http_clt` | `base/ http/` | `-lnwhttpclt -lasnw -lcurl -lev -lpthread` |
| a client | `base/ clients/` | `-las_redis -lasnw -lhiredis -lev -lpthread` |

A C++ program (C++11 or later) includes the headers as they are, and compiles the library as C. A lambda that captures nothing can be a callback. Don't let an exception leave a callback: the C code that called it would be left half done.

`base/` can be copied into another project as it is, under any name: its own makefile builds an optimized `libasnw.a`. `http/makefile` does the same for the three of `http/`, with `base/` next to it.

## A server in 40 lines

A line based echo server on TCP and on a unix socket:

```c
# include <string.h>
# include "nw_svr.h"

/* where does a message end? return its size, 0 if incomplete, < 0 if broken */
static int decode_pkg(nw_ses *ses, void *data, size_t max)
{
    char *end = memchr(data, '\n', max);
    return end ? (int)(end - (char *)data) + 1 : 0;
}

/* called once per complete message */
static void on_recv_pkg(nw_ses *ses, void *data, size_t size)
{
    nw_ses_send(ses, data, size);
}

int main(void)
{
    nw_svr_bind bind[2];
    memset(bind, 0, sizeof(bind));
    if (nw_sock_addr_parse("tcp@127.0.0.1:1234", &bind[0].addr, &bind[0].sock_type) < 0 ||
        nw_sock_addr_parse("stream@/tmp/echo.sock", &bind[1].addr, &bind[1].sock_type) < 0)
        return 1;

    nw_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 2;
    cfg.binds = bind;
    cfg.max_pkg_size = 10240;

    nw_svr_type type;
    memset(&type, 0, sizeof(type));
    type.decode_pkg = decode_pkg;
    type.on_recv_pkg = on_recv_pkg;

    nw_svr *svr = nw_svr_create(&cfg, &type, NULL);
    if (svr == NULL || nw_svr_start(svr) < 0)
        return 1;

    nw_loop_run();
    return 0;
}
```

Everything else is built the same way: fill a `cfg` and a `type` (set both to 0 first), create, start, run the loop. For a client that is `nw_clt_cfg`, `nw_clt_type`, `nw_clt_create` and `nw_clt_start`.

Addresses are written `protocol@address`:

| Example | Transport |
|---------|-----------|
| `tcp@127.0.0.1:3333`, `tcp@[::1]:3333` | TCP |
| `udp@127.0.0.1:3333` | UDP |
| `stream@/tmp/a.sock` | unix stream |
| `dgram@/tmp/a.sock` | unix datagram |
| `seqpacket@/tmp/a.sock` | unix seqpacket |

A client may be given a name in place of the ip: `tcp@db.internal:5432`.

## An HTTP server

```c
# include <string.h>
# include "nw_http_svr.h"

static void on_request(nw_ses *ses, nw_http_request *req)
{
    if (strcmp(req->path, "/") == 0) {
        nw_http_reply_body(ses, 200, "text/plain", "hello\n", 6);
    } else if (strcmp(req->path, "/echo") == 0) {
        nw_http_response rsp;
        memset(&rsp, 0, sizeof(rsp));
        rsp.status = 200;
        nw_http_add_header(&rsp, "Content-Type", "application/octet-stream");
        rsp.body = req->body;
        rsp.body_size = req->body_size;
        nw_http_reply(ses, &rsp);
    } else {
        nw_http_reply_body(ses, 404, "text/plain", "not found\n", 10);
    }
}
```

- **It stands behind a web server or a gateway**, not in front of browsers: requests and responses of a bounded size, parsed strictly. No TLS, HTTP/2 or streamed responses.
- **The request is only valid inside `on_request`**: it is parsed in place, in the read buffer.
- **To answer later**, keep `ses->id` and call `nw_http_reply_id(svr, id, &rsp)`, from a `nw_job` callback for instance. If the client has left, nothing happens.
- **On several threads** with `thread_count` in the cfg.

## A WebSocket server

```c
# include <string.h>
# include "nw_ws_svr.h"

/* look at the upgrade request, return < 0 to refuse the client */
static int on_upgrade(nw_ses *ses, nw_http_request *req)
{
    return strcmp(req->path, "/chat") == 0 ? 0 : -1;
}

static void on_open(nw_ses *ses)
{
    nw_ws_send_text(ses, "welcome");
}

/* data[size] is '\0', a text message is a C string */
static void on_message(nw_ses *ses, bool binary, void *data, size_t size)
{
    if (binary)
        nw_ws_close(ses, NW_WS_CLOSE_UNSUPPORTED, "text only");
    else
        nw_ws_broadcast_text(nw_ws_svr_of(ses), data);
}
```

- **To push from outside the callbacks**, keep `ses->id` and use `nw_ws_send_text_id(svr, id, ...)`. `nw_ws_broadcast_text` sends to everybody.
- **On several threads** with `thread_count`. Sending by id and the broadcasts work from any thread.
- **Set `buf_limit`**, so that a client that falls too far behind is dropped, and `ping_interval`, so that a dead one is noticed.
- **Compression** (permessage-deflate) with `deflate` in the cfg. A broadcast is compressed once for all.
- **Whether a text is valid UTF-8** is for the application to check.

## A command line

`nw_cli` listens on an address of its own, and a line typed there runs a command of the program:

```c
static void on_verbose(nw_ses *ses, int argc, char *argv[])
{
    if (argc == 2)
        verbose = strcmp(argv[1], "on") == 0;
    nw_cli_printf(ses, "verbose is %s\n", verbose ? "on" : "off");
}

nw_cli_add_cmd(cli, "verbose", "show or set it: verbose [on|off]", on_verbose);
```

```
$ telnet 127.0.0.1 7000
verbose on
verbose is on
```

There is no password: listen on 127.0.0.1 or on a unix socket, never on an address that others reach.

## Things to know

### Servers

- **Keep `ses->id`, not the pointer.** A `nw_ses *` is valid until its connection closes, then the memory is used for another one. Across anything asynchronous keep the id, and use `nw_svr_get(svr, id)` or `nw_svr_send(svr, id, ...)`. Ids are never 0 and never reused.
- **Sending.** `nw_ses_send` writes what it can and queues the rest. The queue has no limit unless you set `buf_limit`: do so for clients you don't trust. When a send returns -1 the connection is over; `on_close` follows once the running callback has returned, never from inside the call.
- **Flow control.** `nw_ses_pending(ses)` is what still waits to be sent, `on_drain` is called when all of it is out, and `nw_ses_pause_read` / `nw_ses_resume_read` hold back the one who sends to you. `example/tcp_proxy` uses all three.
- **Closing.** `nw_svr_close` closes at once and drops what was not sent. To say something last, send it and call `nw_svr_shutdown`: it goes out for as long as the peer goes on taking it. `on_close` is called exactly once either way.
- **Timeouts.** `idle_timeout` closes connections that send nothing for that long, or calls `on_timeout`, if set, to let you decide. `nw_svr_set_idle_timeout` and `nw_svr_set_deadline` are for one connection.
- **Behind a load balancer** that works on TCP (haproxy, nginx stream, AWS NLB), `proxy_protocol` in the cfg gives you the address of the client from the PROXY protocol, in `ses->peer_addr`. Behind an HTTP proxy it is in a header of the request, `X-Forwarded-For`, which the program reads itself.

### Clients

- **A list of servers.** A `nw_clt` takes one server or several, by address or by name, and goes on to the next when one fails. The order is random for each client, so that many clients spread over the servers. When all of them have failed it waits `reconnect_timeout` seconds and starts again. To stay closed, call `nw_clt_stop` in `on_close`.
- **It may not be connected**: check `nw_clt_connected` before sending, or send from `on_connect`.

### Logging

`nw_log_create` opens a log. Set `nw_log_default` to it, and `log_error("...")`, `log_info(...)` and the like write to it from any thread, at about 180 ns a line. A thread of its own writes the files. When its buffer is full, lines are dropped and counted, and nobody waits. Create it after any fork. `nw_log_catch_crashes` writes what is left, and the stack, when the program crashes.

### Signals and stopping

`nw_loop_signal` has a function called in the loop when a signal arrives, so it may call anything, not only what a signal handler may:

```c
static void on_term(int signum, void *privdata)
{
    nw_svr_stop(svr);       /* no new connections */
    nw_loop_break();        /* nw_loop_run returns after this callback */
}

nw_loop_signal(SIGTERM, on_term, NULL);
nw_loop_run();
nw_svr_release(svr);        /* closes the connections, on_close for each */
nw_loop_release();
```

- **To let the last replies go out**, call `nw_loop_break_later(seconds)` in place of `nw_loop_break`. A `nw_http_svr` has `nw_http_svr_shutdown` for it: no new requests, those that are being handled get their answers, and after a second all is closed. `nw_ws_svr_shutdown` tells the clients of a `nw_ws_svr` that the server goes, in the same way.
- **Release first what takes work in, then what does it**: a server before the `nw_job` it uses.
- **Under systemd** run in the foreground, and log to stderr or with `nw_log`. Raise `LimitNOFILE`, as every connection is a file descriptor, and keep `TimeoutStopSec` longer than the slowest `nw_job`, which can't be interrupted.

### Memory

**The allocator.** Link servers that run for long with jemalloc (`-ljemalloc`). With the malloc of glibc, memory that was freed often stays caught between live blocks, and the process keeps the size of its worst moment. In a 70 minute run of `example/memcached` with changing value sizes, the process took 1.66 times the memory of its items with glibc, and at most 1.20 times with jemalloc. Turn on its background thread, which gives memory back while the program is idle:

```c
/* in any one source file of the program; MALLOC_CONF overrides it */
const char *malloc_conf = "background_thread:true";
```

asnw itself keeps the buffers and sessions of closed connections for the next ones, and frees what it has no use for once a minute.

## When one thread is not enough

One thread with one loop serves a lot, and has nothing to lock. When it is not enough, the reason tells what to use:

| Because | Use | What it means for your code |
|---|---|---|
| something blocks: a database query, a disk read | `nw_job` | Your callbacks still run on one thread. |
| there are too many connections for one thread, and they have nothing to do with each other | several processes with `reuse_port` | Nothing changes: each process has one thread and data of its own. |
| there are too many connections for one thread, and they reach each other or use the same data | `nw_hub`, or `thread_count` in the cfg of the HTTP and WebSocket servers | A connection stays on one thread, others reach it by id. What the connections share is yours to lock. |
| requests for the same thing must be done in order, and all of it needs several cpus | several `nw_exe`, one key always on the same one | No lock for what belongs to one key. |

**The rule underneath:** what a thread creates belongs to that thread, and only that thread may use it. The few functions that may be called from any thread say so in their header.

**A busy service uses all of it.** A `nw_hub` reads and writes on its threads. What must stay in order goes to a `nw_exe` chosen by key (the user of an order, say), which answers by the id of the connection. What blocks goes to a `nw_job`. `example/exe_server` shows the first two, and how to stop them in the right order.

### Threads or processes

| | The workers are | A new connection goes to | When a worker crashes | Example |
|---|---|---|---|---|
| `nw_hub` | threads of one process | the next thread, in turn | everything is gone | `hub_server` |
| `reuse_port` | processes that each listen on the port | the one the kernel picks, about evenly | its own connections are lost | `reuse_port_server` |
| listener and workers | processes that are handed their connections | the one your listener picks | its own connections are lost | `listener_worker` |

Processes are the first choice for a service without global state, such as an HTTP interface in front of a database: nothing is shared, so there is nothing to lock, and each can be restarted on its own. Threads are for connections that talk to each other (a chat, a push by id), or that use the same data in memory. A listener is worth its trouble when you want to decide who gets a connection. Children that inherit one listening socket from their parent work too, but the kernel gives most connections to a few of them.

Fork before anything of asnw is created: threads do not come along into the child, and open sockets are shared by both.

## Examples

Built into `build/debug/example/`. How to run one is said at the start of its file, or printed when it is run without arguments.

| Program | What it shows |
|---------|---------------|
| `echo_server` | An echo server on any kind of address |
| `ping_clt` | A client that goes on to the next server when one fails |
| `tcp_proxy` | A TCP proxy with flow control |
| `http_server` | An HTTP server on one thread or several, with a log |
| `req_get` | Fetching a url with `nw_req` |
| `ws_server` | A WebSocket chat room |
| `push_server` | WebSocket push by topic, on several threads |
| `cli_server` | A command line into a server |
| `hub_server` | A chat server on several threads |
| `reuse_port_server` | Several processes on one port, restarted when one dies |
| `listener_worker` | One process that hands connections to others |
| `exe_server` | Counters, each owned by one of several threads |
| `memcached` | A cache with the memcached protocol, on several threads |
| `redis_list` | The lists of Redis: data on one thread, network on several |
| `shortlink` | A link shortener on SQLite, with `nw_job` |
| `pgsql_async` | PostgreSQL behind an HTTP server, with `as_pgsql` |
| `kafka_pgsql` | From Kafka to PostgreSQL, each message written once |
| `rpc_server`, `rpc_clt` | The protocol of `rpc/`, a server and a client |
| `timer`, `state` | Timers, and the table of pending requests |
| `c1000k_server`, `c1000k_client` | A test with one million connections |

## Testing

```
make check            # unit tests; one only: make check T=t_echo
make check-asan       # under AddressSanitizer and UBSan
make check-tsan       # under ThreadSanitizer
make check-valgrind   # under valgrind
make check-shrink     # under AddressSanitizer, servers giving memory back all the time
make coverage         # line coverage per source file
make lint             # gcc -Wextra and cppcheck
```

Tests that need a service are told where it is by a variable. Without it they check what they can, or nothing, and pass:

| Test | Variable |
|------|----------|
| `t_pgsql` | `ASNW_PGSQL_CONNINFO='host=127.0.0.1 user=... password=... dbname=...'` |
| `t_mysql` | `ASNW_MYSQL_CONN='host=127.0.0.1 user=... password=... database=...'` |
| `t_redis` | `ASNW_REDIS=127.0.0.1:6379` |
| `t_kafka*` | `ASNW_KAFKA_BROKERS=localhost:9092`; without it they run on the mock cluster of librdkafka |
| `t_http_clt` | `ASNW_HTTPS_URL`, and `ASNW_HTTPS_CA` for a CA file of your own, to check one https request too |
| the first three | `ASNW_TWO_ADDRS`, a name with two addresses, to check that a connect goes on to the second |

## License

MIT, see [LICENSE](LICENSE).
