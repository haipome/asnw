# asnw

An asynchronous network and threading library for Linux, written in C on top of [libev](http://software.schmorp.de/pkg/libev.html).

You describe a server or a client with a config struct and a handful of callbacks; asnw does the sockets, buffering, message framing, reconnecting and timers. One API covers five transports: TCP, UDP, and unix stream / datagram / seqpacket sockets (including file descriptor passing). HTTP and WebSocket are included, a server and a client each.

It is designed for servers that run as long-lived processes: daemons that are started once and stay up, not programs that start, do one thing and exit.

No dependency other than libev; HTTP and WebSocket, a library of their own on top, also need zlib and libcurl. One event loop per thread and no locks in the callbacks. For when one thread is not enough there are a thread pool for work that blocks, a server on several threads or in several processes, and threads that each own a part of the state: see [When one thread is not enough](#when-one-thread-is-not-enough).

There is no TLS anywhere in the library, by design; only the HTTP client has it, from libcurl. Put something that does it in front: a proxy or a load balancer (nginx ...) in front of a server, a local forwarder (stunnel, haproxy ...) between a client and a server that wants TLS.

The headers in `asnw/` and `http/` are the reference: every struct field, callback and function is documented there, and each header starts with an overview of its module.

## Modules

None of these was added to make the library complete. Each is there because servers kept needing it, and was taken out of them once it had been written more than once. So the table says for each not only what it is, but the need that it answers.

To talk to others:

| Module | What it is | It is for |
|--------|------------|-----------|
| `nw_svr` | Server. One instance can listen on several addresses of different types at once. Finds connections by id, walks them, times them out and closes them in an orderly way. | A server with a protocol of your own: a gateway for devices, a service that other services call. |
| `nw_clt` | Client. Keeps a connection to one of its servers, each given by address or by name, goes on to the next one when a server fails, and reconnects automatically. | A service that keeps a long connection to another one, and has to live through that one being restarted or moved. |
| `nw_http_svr` | HTTP/1.0 and 1.1 server, with zero copy request parsing. On one thread, or on several with `thread_count`. | An API behind a web server or a gateway, a status page. |
| `nw_http_clt` | HTTP client on libcurl, its sockets and timer on the loop: https, HTTP/2, keep-alive, many requests at a time on one thread, a timeout and a limit on the body for each. | The APIs a service calls all the time. |
| `nw_ws_svr` | WebSocket server (RFC 6455): messages, broadcast, pings. On one thread, or on several with `thread_count`. | Pushing to browsers and apps. |
| `nw_ws_clt` | WebSocket client on a `nw_clt`: connected again by itself with a new handshake each time, whole messages, pings, permessage-deflate if asked for. `wss://` goes through a proxy that does the TLS (`proxy`, stunnel or socat in client mode), the handshake still naming the host of the url. | A feed that is offered over WebSocket. |
| `nw_req` | A small HTTP client: GET or POST from a thread of its own, the response comes back on the loop thread. No https, nothing to link but asnw. | The occasional request inside a trusted network, such as fetching a configuration or posting an alert, for which a full HTTP client is too much. |
| `nw_dns` | Name lookup without blocking the loop: the system resolver runs on worker threads, the answer comes back on the loop thread. | A server that is given by name. `nw_clt` uses it; call it yourself to resolve a name. |

The two servers and two clients for HTTP and WebSocket are in `http/`, a library of its own on top of the others, which are in `asnw/` and use nothing of it. What more than one of them needs (requests, responses and their parsing, the constants of WebSocket) is in `nw_http`, included by their headers; the HTTP client has its protocol from libcurl.

When one thread is not enough, which happens for different reasons that call for different answers (see [When one thread is not enough](#when-one-thread-is-not-enough)):

| Module | What it is | It is for |
|--------|------------|-----------|
| `nw_job` | Thread pool. Work runs on worker threads, results come back on the loop thread. | Something that blocks: a database query, a disk read. |
| `nw_hub` | A `nw_svr` on several threads: one thread accepts, each connection lives on one of N worker threads. Same callbacks, no locks, and sending by id across threads. | More connections than one thread can read and write: a gateway with many clients, a push server. |
| `nw_exe` | A thread with a loop of its own and a queue: any thread gives it tasks, it does them one by one, in the order they came. | Requests for the same thing that must be done in order, while all of it needs several cpus: the orders of one user in a matching engine. The keys are divided among several exes. |

Around a server:

| Module | What it is | It is for |
|--------|------------|-----------|
| `nw_timer` | Call a function after an interval, once or repeatedly. | Anything periodic or delayed. |
| `nw_log` | A log for many threads: a line costs the thread that logs it no lock and no system call; a thread of its own writes the files, rotates them (by size, minute, hour or day) and removes old ones. A full buffer (8 MB) drops lines and counts them, and nobody waits. Macros for each level (`log_error`, `log_info` ...). Create it after any fork. | Logging from the loop thread and from workers without waiting for the disk. |
| `nw_state` | Table of pending states that expire. | A request you passed on and wait for the answer to: it has to be found again by id, and given up on after a while. |
| `nw_cli` | A command line: connect with telnet or nc, type a command, get its answer. | The people who run the program, who need to look inside it or change something while it runs. |

What the others are made of:

| Module | What it is | It is for |
|--------|------------|-----------|
| `nw_ses` | A session: one socket and its buffers. | You receive it in callbacks; sending and flow control live here. |
| `nw_loop` | The event loop (`nw_loop_run`, `nw_loop_break`), its clocks, signals (`nw_loop_signal`). | Every program runs it. |
| `nw_sock` | Address parsing and socket option helpers. | Turning `tcp@127.0.0.1:80` into an address. |
| `nw_buf` | Buffer pool, buffer list and a fixed size object cache. | Internal; a program rarely needs it. |
| `nw_dict` | Hash table from integer keys to pointers. | Internal, usable on its own. |

## Build

It needs Linux, gcc or clang (the code is GNU C11) and libev, and `http/` zlib and libcurl. The memcached and redis_list examples also need jemalloc, shortlink SQLite, `clients/as_pgsql` with pgsql_async and kafka_pgsql libpq, `clients/as_mysql` libmariadb, `clients/as_redis` hiredis, and `clients/as_kafka` librdkafka.

```
sudo apt-get install build-essential libev-dev zlib1g-dev libjemalloc-dev libsqlite3-dev libpq-dev libmariadb-dev libcurl4-openssl-dev libhiredis-dev librdkafka-dev
make            # library, http, rpc, examples and tests into build/debug
make check      # run the tests
```

A program that uses a client builds only that one, with the library: `make as_redis` (or `as_pgsql`, `as_mysql`, `as_kafka`; `make clients` for all of them) gives `build/debug/libasnw.a` and `build/debug/libas_redis.a`. Add `asnw/` and `clients/` to the include path, and link the client before the library and its client library after them: `-las_redis -lasnw -lhiredis -lev -lpthread`.

The library is `build/debug/libasnw.a` (`make VARIANT=release` for an optimized one in `build/release`). To use it, add `asnw/` to the include path and link with `-lasnw -lev -lpthread`, and for a server that runs for long `-ljemalloc` too: see [The allocator](#servers).

A program that uses HTTP or WebSocket needs `build/debug/libnwhttp.a` as well: add `http/` to the include path too, and link with `-lnwhttp -lasnw -lev -lpthread -lz`, and `-lcurl` if it uses `nw_http_clt`. libcurl is needed to build the library, not to link a program that has no use for that client.

`asnw/makefile` builds an optimized `asnw/libasnw.a` (`-O2`) by itself and needs nothing else of the repository: it is the one to use when the `asnw/` directory is copied into another project. `http/makefile` does the same for `http/libnwhttp.a`, with `asnw/` next to `http/`.

## A server in 40 lines

A line based echo server listening on TCP and on a unix socket:

```c
# include <stdio.h>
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

`decode_pkg` and `on_recv_pkg` are required. The optional callbacks are `on_open`, `on_close`, `on_error_msg`, `on_timeout`, `on_drain`, `on_accept`, `on_recv_fd`, `proxy_trusted` (with the PROXY protocol) and `on_privdata_alloc` / `on_privdata_free` for per connection data. `nw_svr.h` documents each one.

A client is built the same way from `nw_clt_cfg` and `nw_clt_type`, then `nw_clt_start`. See `example/ping_clt.c`.

## An HTTP server

`nw_http_svr` turns the same machinery into an HTTP server: you get a parsed request, you give back a response. It is for interfaces that sit behind a web server or a gateway (nginx ...) and are reached by services and proxies, not by browsers directly: requests and responses of a bounded size, parsed strictly. TLS, HTTP/2, static files, big downloads and streams are for what stands in front. (`nw_ws_svr` is the one that faces browsers, with only TLS left to a proxy.)

```c
# include <string.h>
# include "nw_http_svr.h"

static void on_request(nw_ses *ses, nw_http_request *req)
{
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/") == 0) {
        nw_http_reply_body(ses, 200, "text/plain", "hello\n", 6);
        return;
    }
    if (strcmp(req->path, "/echo") == 0) {
        const char *type = nw_http_get_header(req, "Content-Type");
        nw_http_response rsp;
        memset(&rsp, 0, sizeof(rsp));
        rsp.status = 200;
        nw_http_add_header(&rsp, "Content-Type", type ? type : "application/octet-stream");
        rsp.body = req->body;
        rsp.body_size = req->body_size;
        nw_http_reply(ses, &rsp);
        return;
    }
    nw_http_reply_body(ses, 404, "text/plain", "not found\n", 10);
}

int main(void)
{
    nw_svr_bind bind;
    if (nw_sock_addr_parse("tcp@127.0.0.1:8080", &bind.addr, &bind.sock_type) < 0)
        return 1;

    nw_http_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;

    nw_http_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_request = on_request;

    nw_http_svr *svr = nw_http_svr_create(&cfg, &type, NULL);
    if (svr == NULL || nw_http_svr_start(svr) < 0)
        return 1;

    nw_loop_run();
    return 0;
}
```

- **Zero copy reads.** The request is parsed in place: method, path, query and every header name and value are C strings pointing into the connection's read buffer. Nothing is allocated or copied, which also means the request is only valid inside `on_request`.
- **Answering later.** Keep `ses->id` and call `nw_http_reply_id(svr, id, &rsp)` when the result is ready, for instance from a `nw_job` callback. If the client has left, nothing happens.
- **Several threads.** Set `thread_count` in the cfg and the server runs on a `nw_hub`: the thread that created it accepts, the connections live on that many worker threads and `on_request` runs there, for different connections at the same time. `nw_http_reply_id` works from any thread. To answer later without crossing threads, create what each worker needs (a `nw_job`, a client) in `on_thread_start`. Or share one `nw_job` created on the main thread: the workers call `nw_job_add`, and its `on_finish`, on the main thread, answers with `nw_http_reply_id`. Data shared between requests is yours to lock. 0, the default, means no threads at all.
- **Supported:** HTTP/1.0 and 1.1, keep-alive, `Content-Length` and chunked request bodies, `Expect: 100-continue`, `HEAD`, idle and slow-request timeouts.
- **Not supported:** TLS, HTTP/2, WebSocket, streamed responses, pipelining behind a request that is answered later. A request has to fit in `max_request_size` (64K by default).
- **Strict.** Requests that are malformed or ambiguous about where they end are answered with 400 and the connection is closed. See the list at the top of `nw_http_svr.h`.

## A WebSocket server

`nw_ws_svr` is a WebSocket server on a port of its own. Clients upgrade with the usual handshake; after that you get whole messages and send whole messages.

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

int main(void)
{
    nw_svr_bind bind;
    if (nw_sock_addr_parse("tcp@127.0.0.1:8081", &bind.addr, &bind.sock_type) < 0)
        return 1;

    nw_ws_svr_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;
    cfg.buf_limit = 16;         /* a client that falls this far behind is dropped */
    cfg.ping_interval = 20;

    nw_ws_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_upgrade = on_upgrade;
    type.on_open = on_open;
    type.on_message = on_message;

    nw_ws_svr *svr = nw_ws_svr_create(&cfg, &type, NULL);
    if (svr == NULL || nw_ws_svr_start(svr) < 0)
        return 1;

    nw_loop_run();
    return 0;
}
```

- **Zero copy reads.** A message that comes in one frame is unmasked in place and handed over where it lies in the read buffer; only a message split into several frames is put together in a buffer of its own.
- **Per connection data.** `on_privdata_alloc` / `on_privdata_free` give every connection a struct of yours, reached with `nw_ws_privdata(ses)`. The upgrade request is only valid in `on_upgrade`, so that is where to copy what you need from it.
- **Pushing.** `nw_ws_broadcast_text` sends to everybody. To push to one client from outside its callbacks, keep `ses->id` and use `nw_ws_send_text_id(svr, id, ...)`. With threads, a message for the clients that subscribed to it goes to every worker with `nw_hub_post`, and each worker sends it to its own subscribers: see [nw_hub](#more-connections-than-one-thread-can-serve-nw_hub).
- **Several threads.** Set `thread_count` in the cfg and the server runs on a `nw_hub`: the thread that created it accepts, the connections live on that many worker threads and their callbacks run there. Sending and closing by id and the broadcasts work from any thread. The callbacks stay as they are if they only use per connection data; data shared between connections is yours to lock. 0, the default, means no threads at all.
- **Keeping connections alive.** With `ping_interval` set the server pings silent clients; one that stays silent for `idle_timeout` is closed.
- **Text is passed on as it is.** Checking that a text message is valid UTF-8, as RFC 6455 asks, is the application's part: it checks what it reads anyway (a JSON parser does), and fails the connection with `NW_WS_CLOSE_INVALID_DATA` (1007) when it is not. `nw_ws_send_text` takes a C string: text with a `\0` in it goes as binary.
- **Compression.** With `deflate` in the cfg, clients that offer permessage-deflate (browsers do) get it, the others go on plain. The server has both sides compress every message on its own (no context takeover), so a connection keeps no compression state and a broadcast is compressed once for all. `on_message` gets messages decompressed, `max_message_size` holding for the result. What is sent is compressed when it is `deflate_min_size` bytes or more and gets smaller by it. With `deflate_min_size` 0 the library compresses nothing by itself and the application does it where it likes, in a `nw_job` or a service of its own: `nw_ws_deflate` compresses as the extension wants it, and `nw_ws_send_deflated` / `_id` / `nw_ws_broadcast_deflated` take a message in both forms, each connection getting the one it agreed to.
- **Not supported:** TLS, plain HTTP on the same port. A message has to fit in `max_message_size` (64K by default).

## A command line

`nw_cli` listens on an address of its own, and what is typed there runs a command of the program: to look at its state, change a setting, close a connection.

```c
# include <string.h>
# include "nw_cli.h"

static int verbose;

static void on_verbose(nw_ses *ses, int argc, char *argv[])
{
    if (argc == 2)
        verbose = strcmp(argv[1], "on") == 0;
    nw_cli_printf(ses, "verbose is %s\n", verbose ? "on" : "off");
}

int main(void)
{
    nw_svr_bind bind;
    memset(&bind, 0, sizeof(bind));
    nw_sock_addr_parse("tcp@127.0.0.1:7000", &bind.addr, &bind.sock_type);

    nw_cli_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_count = 1;
    cfg.binds = &bind;

    nw_cli *cli = nw_cli_create(&cfg, NULL, NULL);
    nw_cli_add_cmd(cli, "verbose", "show or set it: verbose [on|off]", on_verbose);
    nw_cli_start(cli);
    nw_loop_run();
    return 0;
}
```

```
$ telnet 127.0.0.1 7000
help
help     list the commands
quit     close the connection
verbose  show or set it: verbose [on|off]
verbose on
verbose is on
```

- **A line is a command and its arguments**, split at blanks and handed over as `argc` and `argv`. An argument with blanks in it goes in quotes, `"..."` or `'...'`.
- **`help` and `quit` are there from the start.** `help` lists the commands in order, each with the line given to `nw_cli_add_cmd`.
- **Commands run on the thread of the loop**, like every other callback: they use what lives on that thread directly, and must not block. To answer later, keep `ses->id`. On a `nw_hub` that thread is the hub thread, and a command asks the workers with `nw_hub_run` and answers in its `on_finish`; `example/hub_server` has one.
- **telnet and nc both work**, `nc -U` for a unix socket; ctrl-c in telnet is harmless. A script can use it too: `echo stat | nc -q1 127.0.0.1 7000`, or, for a command that answers later, `(echo stat; sleep 1) | nc -q0 127.0.0.1 7000`, since a connection is closed when its peer has finished sending.
- **There is no password.** Whoever can connect can run every command: listen on 127.0.0.1 or on a unix socket, never on an address that others reach.

## Addresses

Addresses are written `protocol@address` and parsed with `nw_sock_addr_parse`:

| Example | Transport |
|---------|-----------|
| `tcp@127.0.0.1:3333` | TCP |
| `tcp@[::1]:3333` | TCP over IPv6 |
| `udp@127.0.0.1:3333` | UDP |
| `stream@/tmp/a.sock` | unix stream |
| `dgram@/tmp/a.sock` | unix datagram |
| `seqpacket@/tmp/a.sock` | unix seqpacket |

The protocol name is case insensitive. In place of the ip of a `tcp` or `udp` address there may be the name of a host, as in `tcp@db.internal:5432`: `nw_sock_addr_parse` does not look it up, the `nw_addr` it fills just holds the name and the port. Such an address is for a client, see "A server given by name" below; a server can't listen on one.

## Things to know

### Servers

**Messages.** On stream connections `decode_pkg` finds message boundaries, and a message can be at most `max_pkg_size` bytes. On datagram and seqpacket sockets a message never crosses a packet: a packet holds one message, or several that `decode_pkg` finds one after the other, and what is left at its end that is not a full message is dropped and reported.

**Session lifetime.** A `nw_ses *` is valid until its connection closes, and the memory is reused for later connections. Across asynchronous work (a job, a state, a timer) keep `ses->id` instead of the pointer, and get the connection back with `nw_svr_get(svr, id)`, which returns NULL if the client is gone; `nw_svr_send(svr, id, ...)` does both steps, `nw_svr_close_id(svr, id)` closes by id. Ids are never 0 and never reused.

**Send buffering.** `nw_ses_send` writes directly when it can and queues the rest. `buf_limit` caps that queue in units of `max_pkg_size` buffers; the default 0 means unlimited, so set a limit on servers that face untrusted clients. Datagram sends are never queued: a full socket buffer is reported as an error. When a send returns -1 the connection is over, but it is not closed from inside the call: `on_error_msg` and `on_close` come from the loop as soon as the running callback has returned, so the session and its `privdata` may still be used until then, and a list of sessions may be walked and sent to while `on_close` is what takes them out of it.

**Flow control.** Dropping a peer that falls behind is the default and often the right thing. When it is not (a proxy, a relay, a big transfer), the library hands you the facts and the switches and leaves the policy to you: `nw_ses_pending(ses)` is the number of bytes still queued for a session, `on_drain` is called when that queue has been written out, and `nw_ses_pause_read` / `nw_ses_resume_read` stop and restart the input of a session, which makes the kernel hold its sender back. Passing data from `up` to `down` without piling it up is then two lines: pause `up` when `nw_ses_pending(down)` is over your mark, resume it in `on_drain` of `down`. All of it works on the connections of `nw_http_svr` and `nw_ws_svr` too. `example/tcp_proxy.c` is a proxy that does this in both directions.

**Timeouts.** `idle_timeout` in the server config (optional) drops connections that send nothing for that long. `on_timeout` lets you decide instead: left open, a silent connection times out again one period later, and `ses->active_time` tells how long it has been silent, which is all a "ping, then give up" policy needs. A single connection can be given its own timeout (`nw_svr_set_idle_timeout`) or a deadline that activity does not push back (`nw_svr_set_deadline`). Timeouts are accurate to about a second. They are measured with `nw_loop_monotonic`, a monotonic clock read once per turn of the loop, so setting the time of day (by ntp, by hand) does not close connections early or keep them late; `nw_loop_monotonic() - ses->active_time` is how long a connection has been silent. For a date (the Date of a response, a time in a log or a record) there is `nw_loop_now`, the time of day: `ev_now` inside the loop, the clock outside it.

**Closing.** `nw_svr_close` closes at once and drops unsent data. To say something last and have it arrive, send it and call `nw_svr_shutdown`: what is queued is written out, the peer is told that nothing more will come, and the connection is closed when the peer hangs up in turn, or after 2 seconds. Writing it out may take as long as the peer goes on taking it; one that takes nothing for 10 seconds is given up, and the rest is dropped. A peer that has finished sending but still reads (a TCP client that half-closes after its request) gets what was already queued for it before the connection is closed. Either way `on_close` is called exactly once, and by then the connection is already out of the server: it is not counted, not found by id, not visited by the iterator, and sending on it returns -1. So the callback is free to send to the other connections or close them; "tell everybody that this one left" needs no care.

**Walking the connections.** `nw_svr_iter_init` / `nw_svr_next` visit every connection of a server. Connections may be closed while walking, the current one or any other. To send the same bytes to all of them there is `nw_svr_broadcast`, the counterpart of `nw_hub_broadcast` on one thread: a connection that can't take them is closed, once the running callback has returned.

**Behind a load balancer.** A load balancer that works at the level of TCP (haproxy, nginx stream, AWS NLB) can tell the address of the client with the PROXY protocol: a header at the start of every connection. With `proxy_protocol` in the cfg (of `nw_svr`, `nw_http_svr`, `nw_ws_svr` or `rpc_svr`), a connection opens once its header has come, version 1 or 2: `ses->peer_addr` is then the address of the client, and `on_open` is where a client can be refused by it, like any other. Until then nothing of the program sees the connection: not counted, not found, no broadcast. A header that is not valid, or that has not come within 5 seconds, closes the connection, with `on_error_msg` and without `on_open` or `on_close`; the health checks of the balancer (LOCAL, UNKNOWN) keep the address of the socket. The header is required on every connection, which is what keeps a client from telling an address of its own: only the balancer must be able to reach that port. When one port takes both, clients that come straight and the balancer, `proxy_trusted` in the type says which peers (the address of the socket) are proxies to be believed: their connections need a header and are closed without one; the others open at once, and a header they send is only data, so no one can tell an address of their own. `ses->proxied` tells which a connection is. Behind an HTTP proxy (nginx `proxy_pass`) the address is a header of the request instead, `X-Forwarded-For`, which the program reads itself.

**Datagram servers.** The session passed to `on_recv_pkg` is the listening one, and `nw_ses_send` replies to the sender of the datagram being handled. Reply inside the callback, or copy `ses->peer_addr`.

**Memory.** A connection with unfinished input holds one buf of `max_pkg_size` bytes, and what waits to be sent is kept in such bufs. They come from the pool of the server, which reuses them, as its cache reuses the memory of sessions. Once a minute a server frees what it has no use for: it keeps as many free bufs as it has in use, and at least 64, and the same for sessions. The memory of a peak is thus freed within a minute or two, without anything to set or to call (freed to the allocator, which decides what goes back to the system); `nw_hub`, `nw_http_svr` and `nw_ws_svr` are built on `nw_svr` and do the same.

**The allocator.** asnw is made for servers that run for months, and for those the malloc of glibc is a poor fit: when the sizes a program allocates change over time, freed memory stays caught between live blocks and is not given back, so the process keeps the memory of its worst moment. Link servers with jemalloc and turn on its background thread, which gives unused pages back to the system even while the program is idle:

```c
/* in any one source file of the program; MALLOC_CONF overrides it */
const char *malloc_conf = "background_thread:true";
```

and add `-ljemalloc` to the link (`libjemalloc-dev`). In a 70 minute run of `example/memcached` with a limit of 512 MB, and value sizes that changed every 15 minutes, the process took 1.66 times the memory of its items with glibc, 4.7 times at the worst moment, and between 1.14 and 1.20 times with jemalloc, going down when the items did. A program that is already built can be tried with `LD_PRELOAD=libjemalloc.so.2 MALLOC_CONF=background_thread:true`. Builds under a sanitizer or valgrind keep the malloc of glibc: they bring their own checks of it.

**Unix sockets.** Binding replaces a stale socket file at the path, but not one a server still listens on: starting a second server on the same path fails with `EADDRINUSE`, as on a TCP port that is taken. The file is removed only when a connection to it is refused; whenever that cannot be told, it stays and the start fails. This does not make two servers started on one path in the same instant exclude each other, which is for whatever starts them to ensure. The socket is made accessible to all local users (mode 0777), so that a process of another user, a web server say, can connect; who may reach it is set by the permissions of the directory it is in.

### Clients

**A list of servers.** A client has a list of servers that can stand in for each other (`addrs` and `addr_count` of the cfg, one server or more), and they have their turn one after the other, round and round. A stream client connects to the first; when that fails, or when the connection is lost later, it goes on to the next one at once, and after the last one to the first again. A server that can't be reached is reported through `on_error_msg`. Only when all of them have failed one after the other has the attempt failed: `on_connect(false)`, `on_close`, and a wait of `reconnect_timeout` seconds (default 1.0, also the time a server has to answer a connect) before the client goes on. `on_close` is also called once for every connection that is lost; call `nw_clt_stop` from it to stay closed. Check `nw_clt_connected` before sending. A datagram client is usable right after `nw_clt_start`, ignores UDP packets from any address other than its server, and stays with the first server of its list: nothing tells it that one has failed.

**A server given by name.** An entry of the list may be a name instead of an address, as in `tcp@db.internal:5432`. The name is looked up with the system resolver (`/etc/hosts`, DNS ...) on worker threads, so the loop never waits for it, and it is looked up each time its turn comes, so a client follows a name that moves. When a name has several addresses they are tried one after the other within its turn, and the name has failed when the last of them has. A lookup that fails is reported through `on_error_msg` and is a failed server like another. A datagram client by name cannot send until its lookup is done: `on_connect(true)` tells when. It has no connection to lose, so its name is looked up once, when it starts: it keeps sending to the first address it got until `nw_clt_start` is called again. To resolve a name yourself, see `nw_dns.h`.

**Fetching a url.** `nw_req_get("http://config.internal:8500/v1/app", 3.0, on_response, privdata)` makes the request on a thread of its own and calls `on_response(error, rsp, privdata)` on the loop thread, with the status, the headers and the body. A status other than 200 is not an error: `error` is for requests that got no response (name not found, connection refused, timeout, a broken response), and `rsp->error_msg` says which. The timeout is for the whole request. `nw_req_post(url, content_type, body, size, timeout, on_response, privdata)` sends a body the same way, as `application/json` when `content_type` is NULL; a request that failed may still have been received, and is never sent twice. The callback may be NULL when the outcome does not matter. What is put into a url (the value of a parameter) is encoded first with `nw_req_url_encode`. It is plain HTTP for a trusted network: no https, no redirects, no request headers of your own, a new connection for each request, and two requests at a time per loop thread, which is what fetching a configuration or posting an alert now and then needs. When a slow server could keep both threads busy until its timeouts, `nw_req_set_threads(count)` gives the thread more, before its first request. See `nw_req.h`.

**Logging.** `nw_log_create` gives a log of files that start with `path` (`logs/app`), a new one each minute, hour or day (`logs/app.20261219.log`) or once one is over `max_file_size`, the old ones removed after `keep` of them. `nw_log_default = log`, then `log_error("...")`, `log_info(...)` and the other macros of the levels write `[2026-12-19 12:34:56.789012] [error]main.c:42(f): ...` to it, for the levels in `nw_log_levels` (fatal, error, warn and info by default, `nw_log_parse_levels("error, warn, info")`). Any thread logs: the line is formatted on its stack and copied into the buffer of the log with one compare and swap, as a task into `nw_exe`, no lock and no system call; the one thread of `nw_log` writes the buffers of all the logs every 10 ms. A buffer that is full (8 MB by default) drops the line, counts it and says so in the file, so that a thread never waits for the disk. On one core a line costs about 180 ns; eight threads together log about three million lines a second. Create the logs after any fork: the thread does not go on in a child, which is not to use the logs of its parent. `nw_log_flush()` waits until what was logged to any log is written; at exit it is written by itself. `nw_log_catch_crashes(log, NULL)`, once the logs are made, catches the signals of a crash: the handler writes the lines in the buffers and the stack of the thread, then ends the process by the signal, as it would have; when several threads crash at once, the others wait for the first to have written. See `nw_log.h`.

### Signals and stopping

**Watching a signal.** `nw_loop_signal(SIGTERM, on_term, privdata)` has `on_term(signum, privdata)` called on the loop of the calling thread, in a turn of the loop like any other callback. So it may call any function of the library, not only the few a signal handler may. A signal is watched by one thread at a time: a second thread that asks for it gets -1. While a signal is watched, `nw_loop_run` does not return by itself, so a main thread that only waits for SIGTERM can just run its loop. `nw_loop_signal_stop` gives the signal its default action back, and `nw_loop_release` stops what its thread watches. The threads of `nw_hub`, `nw_job` and `nw_exe` (and so those of name lookups and `nw_req`) block the signals: a signal for the process goes to a thread of yours, and never interrupts a worker in a system call. The signals of a fault (SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP, SIGSYS) are the exception: they go to the thread that faults, and a crash handler of yours has to run there, to write the log and the stack. Blocked, they would end the process without it.

**Stopping.** The callback stops what takes new work and breaks the loop; the program goes on after `nw_loop_run` and releases what it created:

```c
static void on_term(int signum, void *privdata)
{
    nw_svr_stop(svr);       /* no new connections */
    nw_loop_break();        /* nw_loop_run returns after this callback */
}

nw_loop_signal(SIGTERM, on_term, NULL);
nw_loop_signal(SIGINT, on_term, NULL);
nw_loop_run();
nw_svr_release(svr);        /* closes the connections, on_close for each */
nw_loop_release();
```

Releasing a server closes its connections at once and drops what was not sent. To let the last replies go out first, call `nw_loop_break_later(seconds)` instead of `nw_loop_break`. `nw_loop_break` acts on the loop of the calling thread only; the threads of the library are stopped by their release functions, which tell each thread, let it finish what it has, and join it. A worker of a `nw_hub` first does what was queued for it, then closes its connections. An exe does every task it took. A `nw_job` finishes the jobs that are running and calls `on_cleanup` for those that did not start. So the order of the releases is the order of the shutdown: first what takes work in, then what does it. "Together" below shows it for a hub with exes.

**Under systemd.** Run in the foreground: no `daemon()`, no fork, logs to stdout and stderr. `systemctl stop` sends SIGTERM, and SIGKILL when `TimeoutStopSec` is over: a `nw_job` can't be interrupted, so that has to be longer than the slowest job. Raise `LimitNOFILE`, as every connection is a file descriptor. Several processes on one port are a template unit (`gateway@.service`), one instance per process with `reuse_port`, in place of a parent that forks and watches; each instance is then restarted on its own.

## When one thread is not enough

One thread with one loop serves a lot, and a program with one thread has nothing to lock. Everything in this section is for when that is not enough, which happens for different reasons that call for different answers:

| One thread is not enough because | The answer | What stays as it was |
|---|---|---|
| something blocks: a database query, a disk read | `nw_job`: the work runs on worker threads, the result comes back to the loop thread | Your callbacks still run on one thread, and lock nothing. |
| there are more connections than one thread can read and write, and the service has no state that all of them use | processes: `reuse_port`, or a listener that passes connections on | Everything. Every process is a program with one thread and data of its own: nothing is shared, so there is nothing to lock and no concurrency to think about. |
| there are more connections than one thread can read and write, and they have to reach each other or use the same data | `nw_hub`: N threads, each connection on one of them for all of its life | The code for a connection is the same; another thread's connection is reached by id. What the connections share is now used by several threads. |
| requests for the same thing must be done in order, and all of it needs several cpus | `nw_exe`: the keys are divided among threads, one key always on the same one | The order within a key, without a lock or a queue for each key. |

They are made to be combined, and the last part of this section shows how.

### The rule underneath

Every thread has an event loop of its own: what a thread creates (servers, clients, timers ...) runs on that thread, inside its `nw_loop_run`. A program with one thread need not think about any of this. Several threads can each run their own loop side by side, as nothing is shared between them, but there is no locking: an object and its connections may only be used by the thread that created them. To pass work to a thread of its own there is `nw_exe` (below); to pass something to a loop thread that is there already, use a queue of your own and an `ev_async` watcher on the receiver's `nw_default_loop`. A thread other than the main one calls `nw_loop_release` before it exits.

### Work that blocks: nw_job

A callback must not block, as nothing else on its thread happens meanwhile. With a `nw_job` such work runs on worker threads, and its `on_finish` callback runs back on the loop thread that created the pool: the result is used where everything else is, so the rest of the program still locks nothing. `nw_job_add` may be called from any thread, so several loop threads can share one pool: its results arrive on the thread that created it, which answers by id. What has to be set up on a worker thread itself (the per thread init of a database library) goes into `on_thread_start` and `on_thread_stop` of the pool, and `nw_job_pending` tells how many jobs wait for a worker. Name lookups and `nw_req` use pools of their own: the first lookup or request of a loop thread starts two threads for it, which `nw_loop_release` stops. `nw_dns_set_threads` and `nw_req_set_threads`, called before that, set another number for the thread.

### More connections than one thread can serve: nw_hub

`nw_hub` takes the same config and callbacks as `nw_svr` (in `cfg.svr` and `type.svr`) plus a thread count. A connection is given to one worker thread and stays there; its callbacks run on that thread, where `ses->svr` is an ordinary `nw_svr` holding the connections of that thread, so everything under "Servers" applies unchanged. Connections on different threads reach each other by id: `nw_hub_send`, `nw_hub_close`, `nw_hub_shutdown` and `nw_hub_broadcast` may be called from any thread and queue the request for the thread that owns the connection (`queue_limit` bounds what may wait for a thread that is stuck). The hub thread has none of the connections; to learn something about them it calls `nw_hub_run`, which runs a function of yours (`on_job`) once on every worker and then two more once back on the hub thread: `on_finish`, to use the results, and `on_cleanup`, to free them. All get the pointer you gave, as it is: typically a block with a place for every worker. As with `nw_job`, `on_cleanup` is always called, and alone if the hub is released before the answers are in. What the library cannot do for you: data of your own that several connections share is now used by several threads, so lock it or keep one copy per thread, set up in `on_thread_start`. Stream and seqpacket binds only.

**Pushing to the connections that subscribed.** `nw_hub_broadcast` goes to every connection, and with an `on_send` it calls that once per connection, also for the many that don't want the message. `nw_hub_post` hands the data to every worker instead: `on_post(hub, index, data, size)` of the type is called once on each, and the worker sends to those of its connections that want it. Who wants what is an index that each worker keeps itself, filled in by its own callbacks, so only its thread touches it and nothing is locked. Work that is the same for all of them is done once: for WebSocket, compress the message before posting (`nw_ws_deflate`) and send it to each subscriber with `nw_ws_send_deflated`. Like a broadcast, `nw_hub_post` may be called from any thread (one that reads a message queue, say), the data is copied once and shared by the workers, and it counts against `queue_limit`. `nw_ws_svr`, `nw_http_svr` and `ut_rpc` pass it on as `on_hub_post` of their types; call `nw_hub_post` on their `hub` field.

### Threads or processes

A server can have several workers in one of three ways:

| | The workers are | A new connection goes to | To reach a connection of another worker | When a worker crashes | Example |
|---|---|---|---|---|---|
| `nw_hub` | threads of one process | the next thread, in turn | `nw_hub_send` and the like, by id | the process is gone, with every connection | `hub_server` |
| `reuse_port` | processes, each listening on the port | the one the kernel picks, about evenly | something of your own between the processes | its own connections are lost, the others stay | `reuse_port_server` |
| listener and workers | processes, one of which accepts and passes each connection on | the one your listener picks | something of your own between the processes | its own connections are lost, the others stay | `listener_worker` |

Processes are the first choice for a service that has no global state, where every connection or request is dealt with on its own: an HTTP interface in front of a database, a gateway that passes requests on. The data of one process can't be seen by another, so each of them stays what a program with one thread is, with nothing to lock and none of the questions that data used by several threads brings. That is what they are for; that they also fail one at a time, and can be restarted one at a time, comes with it. Threads are for when that does not fit: connections that talk to each other across workers (a chat, a push by id), or state in memory that all of them use. A message to another thread costs next to nothing, but what the threads share has to be shared with care. Of the two ways to have processes, `reuse_port` is the simple one, and the listener is the one that lets you decide who gets a connection (the worker with the fewest, the one that knows the user): the kernel only spreads new connections evenly, so a worker that was just restarted starts empty and stays behind the others for as long as their connections last.

With `reuse_port` set in the config (off by default), any number of servers may listen on the same tcp or udp address and port, each one a process with a `nw_svr` (or `nw_hub`, `nw_http_svr`, `nw_ws_svr`) of its own, started and restarted on its own; the kernel spreads the connections over them and wakes only the one that gets a connection. Every one of them has to set it: a server without it can't bind a port that is taken, which is what stops a second copy started by mistake. The processes can be started one by one, or forked by a parent that watches them and replaces one that dies, as `example/reuse_port_server` does. For the other way, where one process accepts and hands each connection to a worker over a unix socket (`nw_ses_send_fd`, `on_recv_fd`, `nw_svr_add_accepted_fd`), see `example/listener_worker`. Children that simply inherit one listening socket from their parent work too, but are the worst of the three: the kernel wakes all of them for every connection and gives most connections to a few.

Fork before anything of asnw is created, as both examples do. A loop exists from the first server, client, timer or pool on, and the threads of `nw_hub`, `nw_job`, `nw_exe` (and of `nw_req`, and of `nw_clt` when it looks up a name) are not in the child; every socket that was open is shared by the two processes. The one exception is a parent that ends right after the fork, as in `daemon()`: the child goes on with the loop of the thread that forked, which gets an epoll of its own there. Its threads stay behind even then: `nw_dns` and `nw_req` start new ones in the child when asked, but a hub, exe or job pool is created after the fork.

### Requests that must stay in order: nw_exe

`nw_exe` is for work that has to run on several cpus but can't be given to just any thread, because requests for the same thing must be done one after the other. A matching engine is what it was made for: the orders of one user have to be handled in the order they came, those of different users need not be. So the users are divided among several exes by their id and every request goes to the exe of its user. One user is then always in the hands of the same thread, which keeps his requests in order without a lock or a queue for each user, and different users are served at the same time.

What the exes share is still shared, and yours to lock: in that engine the order book of a market is where the orders of all users meet, and it has a lock. An exe keeps the order within a key; it does not make shared state private. Where all of the state can be divided along the key, as the counters of `example/exe_server` are, nothing is shared and there is no lock at all; a single exe is the simplest case of that, with the state on one thread and the network on others. Work that blocks is not for an exe but for a `nw_job`, whose workers take any job.

An exe is one thread with a loop of its own and a queue. A worker of a hub calls `nw_exe_add(exe, data, size)`, which copies the bytes into the queue of the exe, and `on_task` is called with them on the thread of the exe, for one task after the other, in order. There the work is done and the answer sent by the id of the connection (`nw_hub_send`); no result comes back to the one who added, unlike with a `nw_job`, and nothing is allocated or freed for a task. The answer may be the reply itself, or the plain result, which the worker of the connection turns into a reply: with an `on_send` in the hub, or `rpc_hub_send` and `on_hub_send` in `ut_rpc`. The exe then does only its own work. The hand-over takes no lock, and no system call while the exe is at work; with `spin_timeout` it looks at its queue for a while before it goes to sleep, which saves the wake-up when tasks come at short intervals, at the price of a busy cpu. That, and not the missing lock, is where the speed comes from: a thread that sleeps between two requests is woken for each of them. The queue is memory of a fixed size (`queue_size`): `nw_exe_add` returns -1 when it is full, and the worker answers that the server is busy or stops reading (`nw_ses_pause_read`); `nw_exe_pending` tells how many tasks wait, and how many bytes of the queue they hold.

### Together

The usual shape of a busy service uses all of it. A `nw_hub` (or a `nw_http_svr`, a `nw_ws_svr`, or the `rpc_svr` of `rpc/`, each with a `thread_count`) reads, parses and writes on its worker threads. Requests that must stay in order go from there to `nw_exe`s, chosen by key, and are answered from the thread of the exe by the id of the connection, with the reply or with a result that the worker makes into one. What blocks goes to a `nw_job`. A service without global state needs none of this: it is run as several processes behind `reuse_port`, each of them a program with one thread.

At the end the hub and the exes need each other, so neither can be released first: `nw_exe_stop` (an exe does what it has taken, and says no from then on), then release the hub, then the exes. What starts it is a signal: with `nw_loop_signal` the callback for SIGTERM runs in the loop of the main thread, stops accepting and breaks the loop, and the releases follow `nw_loop_run`. `example/exe_server` is a small server built this way, and `rpc/README.md` shows the same with RPC.

## Examples

Built into `build/debug/example/` and `build/debug/c1000k/`.

| Program | What it shows |
|---------|---------------|
| `example/echo_server` | Echo server on any number of addresses, of any kind: `echo_server 'tcp@127.0.0.1:1234' 'stream@/tmp/echo.sock'`, then `nc 127.0.0.1 1234` or `nc -U /tmp/echo.sock` (the file shows the commands for udp, unix dgram and seqpacket too) |
| `example/http_server` | HTTP server, try it with curl: `http_server 'tcp@127.0.0.1:8080'`. `http_server 4 'tcp@...'` runs it on 4 threads. Its log (`nw_log`) has a line for each request, from the thread that has it: to stderr, or with `'log=logs/http'` to a file of each day; `kill -USR1` turns one level more on (the headers at debug), `kill -USR2` one less |
| `example/cli_server` | An echo server with a command line to look at and close its connections: `cli_server 'tcp@127.0.0.1:1234' 'tcp@127.0.0.1:1235'`, then `telnet 127.0.0.1 1235` |
| `example/hub_server` | Chat server on N threads: `hub_server 4 'tcp@127.0.0.1:1234'`, then `nc 127.0.0.1 1234` in a few terminals. With `'cli=tcp@127.0.0.1:1235'` as a last argument it has a command line that asks the threads what they have |
| `example/ws_server` | WebSocket chat room: `ws_server 'tcp@127.0.0.1:8081'`, then connect from a browser console. `ws_server 4 'tcp@...'` runs it on 4 threads |
| `example/push_server` | WebSocket push on N threads: clients subscribe to topics, a thread of its own publishes with `nw_hub_post`, and every worker sends to its own subscribers: `push_server 4 'tcp@127.0.0.1:8081'` |
| `example/memcached` | A cache that speaks the text protocol of memcached, on N threads: the connections are spread with `nw_hub`, the items are shared in shards with a lock each, on jemalloc. `memcached 4 'tcp@127.0.0.1:11211' 64`, then any memcached client |
| `example/redis_list` | A server for the lists of redis (lpush, lpop, lrange, blpop ...), its data on one thread (`nw_exe`) behind N network threads, as redis 6 is with io-threads. `redis_list 4 'tcp@127.0.0.1:6379'`, then `redis-cli` |
| `example/shortlink` | A link shortener on SQLite: the queries run on `nw_job` pools, reads on several threads with a connection each, writes on one, and the hits are counted in memory and written once a second. `shortlink 'tcp@127.0.0.1:8080' links.db`, then `curl` |
| `example/pgsql_async` | PostgreSQL behind an HTTP server with `clients/as_pgsql`: queries on the loop, no threads, and a transfer as a transaction on an acquired connection. `pgsql_async 'tcp@127.0.0.1:8080' 'host=127.0.0.1 user=... dbname=...'`, then `curl` |
| `example/kafka_pgsql` | From Kafka to PostgreSQL with `clients/as_kafka` and `clients/as_pgsql`: each message written as a row and acked only once written, in the order of its partition, written once however often it comes (a key of its own), tried again while the database is down, and the consumer paused while too many wait. `kafka_pgsql localhost:9092 events kafka_pgsql 'host=127.0.0.1 user=... dbname=...'` |
| `example/tcp_proxy` | TCP proxy with flow control, one upstream connection for each client: `tcp_proxy 'tcp@0.0.0.0:8000' 'tcp@db.internal:5432'` |
| `example/ping_clt` | Client that pings one of its servers once a second: `ping_clt 'tcp@127.0.0.1:1234'`, or `ping_clt 'tcp@a.internal:1234' 'tcp@b.internal:1234'` |
| `example/rpc_server`, `example/rpc_clt` | `ut_rpc` (see `rpc/`): an echo server, and a client that pings one of its servers once a second and goes on to the next when it stops answering: `rpc_server 'tcp@127.0.0.1:4000'`, `rpc_clt demo 'tcp@127.0.0.1:4000' 'tcp@127.0.0.1:4001'` |
| `example/req_get` | GET a url with `nw_req` and print the response: `req_get 'http://127.0.0.1:8080/hello'` |
| `example/exe_server` | Counters behind N network threads, each counter owned by one of M threads of their own (`nw_exe`): `exe_server 4 2 'tcp@127.0.0.1:1234'`, then `nc 127.0.0.1 1234` and `add apples 3` |
| `example/reuse_port_server` | N processes that each listen on the same port (`reuse_port`), and a parent that replaces one that dies: `reuse_port_server 4 'tcp@127.0.0.1:1234'` |
| `example/listener_worker` | One process accepts and hands each connection to one of N worker processes by passing its fd: `listener_worker 'tcp@127.0.0.1:1234' 10` |
| `example/timer`, `example/state` | Timer and state table |
| `c1000k/` | Server and client for a one million connection test |

Also in the repository:

- `rpc/` is `ut_rpc`, a small binary RPC protocol built on `nw_svr` and `nw_clt`: packets with a checksum, heartbeats, a client that fails over between servers, a server on one thread or several. Use it inside a trusted network, or take it as the starting point of a protocol of your own. See [rpc/README.md](rpc/README.md).
- `clients/` holds clients of other services that run on the loop, a library each, as each needs a client library of its own. `as_pgsql` (`libas_pgsql.a`, needs libpq) is PostgreSQL with the asynchronous interface of libpq: a pool of connections, no threads, a timeout for every query, errors told apart (a statement refused, with its SQLSTATE, from a connection lost or a timeout, after which nobody knows whether it was done), an acquired connection for a transaction, and a host name looked up with `nw_dns`. See [clients/as_pgsql.h](clients/as_pgsql.h). `as_mysql` (`libas_mysql.a`, needs libmariadb, MariaDB Connector/C) is the same for MySQL and MariaDB, with the calls of that library that do not block; its parameters are `?`, escaped and put into the query, as the text protocol has none. See [clients/as_mysql.h](clients/as_mysql.h). `as_redis` (`libas_redis.a`, needs hiredis) is Redis with the asynchronous interface of hiredis: commands pipelined on a few connections, a batch of commands on one connection with one callback (MULTI ... EXEC as a transaction), a timeout for every command, the commands that would change a shared connection (SUBSCRIBE, SELECT, WATCH ...) refused, AUTH and SELECT on each connect, and a host name looked up with `nw_dns`. See [clients/as_redis.h](clients/as_redis.h). `as_kafka` (`libas_kafka.a`, needs librdkafka) is Kafka on librdkafka. A producer: messages copied and batched, each told once on the loop thread whether it was written (with its partition and offset), not written, or not known; a fatal error of librdkafka (rare: the handle is good for nothing after it) is told to on_fatal, where the simplest is to end the process. A consumer of a group: messages handed over on the loop thread a batch at a time, committed only once acked (when on_message returns, or by hand when the work is done), so none is lost, and it can be paused while the application catches up. Without a group, each consumer gets every message from the newest on (broadcast). The threads of librdkafka wake the loop through a pipe and never call back into the application; any property of librdkafka passes through, TLS and SASL included. See [clients/as_kafka.h](clients/as_kafka.h).
- `asnw/AGENTS.md` has notes for AI coding agents that use or change the library: the modules, the rules that are easy to get wrong, and the design decisions that are not bugs.

## Testing

```
make check            # unit tests
make check-asan       # under AddressSanitizer and UBSan
make check-tsan       # under ThreadSanitizer
make check-valgrind   # under valgrind
make check-shrink     # under AddressSanitizer, servers giving memory back all the time
make coverage         # line coverage per source file
make lint             # gcc -Wextra and cppcheck
```

The tests live in `unittest/`, one executable per test. `t_pgsql` needs a PostgreSQL to talk to, given as `ASNW_PGSQL_CONNINFO='host=127.0.0.1 user=... password=... dbname=...'`, and `t_mysql` a MySQL or MariaDB, as `ASNW_MYSQL_CONN='host=127.0.0.1 user=... password=... database=...'`, and `t_redis` a Redis, as `ASNW_REDIS=127.0.0.1:6379`; without them they check nothing and pass. `t_kafka`, `t_kafka_consumer` and `t_kafka_broadcast` need no broker: they run on the mock cluster of librdkafka, and with `ASNW_KAFKA_BROKERS=localhost:9092` check against a real one too. With `ASNW_TWO_ADDRS` too, a name of two addresses (say `127.0.0.1 asnw-two` and `127.0.0.2 asnw-two` in /etc/hosts), these three also check that a connect goes on to the second address when the first refuses. `t_http_clt` runs a server of its own, and makes one https request too if given `ASNW_HTTPS_URL` (and `ASNW_HTTPS_CA`, a CA file, if the system ones won't do).

## License

MIT, see [LICENSE](LICENSE).
