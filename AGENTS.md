# asnw: notes for AI agents, changing the library

asnw is an asynchronous network and threading library in C on top of libev,
for Linux, built with gcc or clang. These notes are for all of the
repository. How a program uses the library, and the rules for callbacks,
sessions and threads, are in `base/AGENTS.md`: read it too before you
change something or write a program.

| Directory | What it is | Needs |
|---|---|---|
| `base/` | The library itself, `libasnw.a`: the loop, connections, threads | libev |
| `http/` | HTTP and WebSocket, a server and a client each: `libnwhttp.a`, `libnwws.a`, `libnwhttpclt.a` | `base/`; WebSocket zlib, the HTTP client libcurl |
| `clients/` | Clients of other services, a library each | `base/`, and the client library of each |
| `rpc/` | A small RPC protocol, `librpc.a`, and an example of a protocol of your own | `base/` |
| `example/` | Programs that show how the modules are used | |
| `unittest/` | The tests | |

`base/` uses nothing of the others, and `http/`, `clients/` and `rpc/` use
nothing of each other. A directory is for what belongs together, a library
for what needs the same dependencies.

**The headers are the documentation.** Read the header of a module before
changing it, and change it with the code.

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
  closes it once what is pending was sent (`nw_http_svr_shutdown`: every
  connection of the server, after the answers to the requests that are
  being handled). `free` gives an item back to a pool, `cancel` forgets
  something asynchronous.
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

The tests are in `unittest/`. From the root of the repository:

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
