# cpp-systems-programming

Systems-programming modules in C, built and verified on Linux.

Each module is a self-contained library with a public header, a test suite, and its own
build target — not a single-file exercise.

## Modules

| Module | What it covers | Public interface | Verification |
|---|---|---|---|
| [`concurrent-lock`](src/concurrent-lock) | Six ways to increment a shared counter: unsynchronised, mutex, spinlock, `__atomic` builtins, x86 inline assembly, and an adaptive lock that spins a bounded number of times before blocking (the spin count is a compile-time constant and is swept by `make bench-spins`); benchmarks driven either by threads the driver creates itself or by tasks submitted to `thread-pool` (`-p`), with per-task batch size and queue capacity as knobs | `counter.h` | 89 checks · 51 end-to-end · ASan/UBSan · TSan |
| [`thread-pool`](src/thread-pool) | Fixed-size pool with an FIFO task queue, condition-variable handoff, a drain-on-destroy shutdown, and optional bounded queues with three backpressure modes: reject, block, or block until a monotonic deadline; both the submission and the drain barrier carry a deadline; the mutex and the condition variables live in a separately allocated `tp_sync` so every `const` query locks without a cast | `threadpool.h` | 215 checks · 64 end-to-end · race stress (destroy vs barrier waiter, ASan, 300 rounds behind a watchdog that turns a hang into exit code 3, runs in CI) · ASan/UBSan · TSan |
| [`mysql-client`](src/mysql-client) | MySQL C API behind an opaque handle: buffered and streaming result sets with column names, a tagged-union parameter binder (`mc_exec_params`, six kinds, long fields go out through `send_long_data`), a reusable statement object (`mc_stmt`: prepare once, execute N times, parameters allowed on the query side too), BLOB round-trip, and error numbers / SQLSTATE so a caller can tell a retryable deadlock (1213) from a lock-wait timeout (1205) without matching message text | `mysqlclient.h` | 122 checks · 41 end-to-end · 96 live checks · 65 parameter-binding checks · 56 streaming checks · 100 statement-object checks · 52 concurrency checks (8 connections, deadlock, lock-wait timeout) · 1M-row memory comparison against MySQL 8.0 · ASan/UBSan |
| [`contact-list`](src/contact-list) | Contact book on a doubly linked list plus a hash index that grows and shrinks with the load factor; seeded hashing (`mix64(FNV-1a ^ seed)`, seed 0 keeps the pre-1.4 bucket layout) so a name-to-bucket mapping cannot be built offline; text format that round-trips byte for byte; byte-order sorting over a caller-supplied pointer array; save-failure injection (read-only dir, `RLIMIT_FSIZE`, failing `rename`) | `contacts.h` | 242 checks · 466 allocation-failure injections · 20 save-failure injections · 43 seed checks · 50 end-to-end · ASan/UBSan |
| [`word-count`](src/word-count) | Streaming byte scanner for lines, words, and bytes, with a `-j` parallel driver built on `thread-pool` (one shared queue of byte-range tasks, submitted longest-first; split points are aligned to separators with an alignment scan budgeted at `min(chunk / 4, 1 MiB)`; the number of split files kept open is bounded by an fd quota derived from `RLIMIT_NOFILE`, and files beyond it fall back to whole-file tasks) | `wordcount.h` | 266 checks · 28 parallel-vs-sequential comparisons · 87 single-file-split comparisons · 72 alignment-budget comparisons · 24 mixed-load scheduling comparisons · 12 fd-quota comparisons · cross-checked against `wc` · ASan/UBSan · TSan |
| [`dns-client`](src/dns-client) | DNS query over UDP with a hand-written message: 12-byte header, length-prefixed labels, compression-pointer decoding, A and CNAME answers. A library since 2026-11-27 — `dnsclient.h` exposes header, question and request construction, response parsing, and one release helper, and the driver formats the output. The 2019 logic is untouched except for the parser and the resource accounting: since 2026-11-28 it takes the received byte count, rejects truncated messages and compression pointers that do not point backwards, and returns -1 instead of reading past the buffer; since 2026-11-29 the TTL is read as the 4-byte field it is (RFC 1035 §4.1.3) and stored in the result, `type` is converted with `ntohs` instead of `htons`, the library no longer touches `stdout` (`nm -u` on `libdnsclient.a` has no `printf`), and the caller owns the result through `dns_items_free`; since 2026-11-30 the query takes its target address, port and timeout as parameters, times the receive out with `SO_RCVTIMEO` (a timeout is its own return code, `DNS_ERR_TIMEOUT`, because "no answer" and "a broken answer" call for different handling) and validates the address with `inet_pton`; since 2026-12-02 a reply must prove it belongs to the request — the transaction ID is compared byte for byte and the question name case-insensitively (RFC 1035 §2.3.3), a reply that fails either check or carries no question section is discarded and the wait continues inside the same total budget; since 2026-12-03 the transaction ID comes from `getrandom(2)` with `/dev/urandom` as fallback, so consecutive queries in the same second no longer share one, and the build no longer needs `-D_DEFAULT_SOURCE`; since 2026-12-04 a TTL whose most significant bit is set is treated as zero as RFC 2181 §8 requires, so the value handed out never exceeds 2^31 - 1. Still open and still measured rather than guessed: QTYPE and QCLASS left uncompared, and a driver that only ever queries the default server (the library no longer hard-codes it) | `dnsclient.h` | 24 message-construction checks · 48 response-parsing checks (ten fixed replies in `testdata/`: A, CNAME chain, oversized TTL, the two TTL boundary values §8 turns on, uncompressed name, NXDOMAIN, two truncations, self-pointing pointer) · 49 connection and round-trip checks (loopback peer that accepts the datagram and never answers; refused port; byte-for-byte check of the request that was actually sent; a forked fake server that answers from fixed bytes, so the return value, the parsed record with its 604800-second TTL and an NXDOMAIN reply are asserted end to end, and `timeout_ms <= 0` cannot turn a live answer into a timeout; the same server can send a stale reply with a flipped ID first, and the client must discard it in favour of the next one, time out when that is the only reply, and reject a reply whose question name or question section does not match) · 3 CLI checks · ASan/UBSan/LSan · one live query cross-checked field by field against `dig @114.114.114.114` |
| [`http-client`](src/http-client) | HTTP/1.1 GET over TCP with a hand-written request: request line, `Host`, `Connection: close` (so "`recv` returned 0" is the only end-of-response signal it needs), `select` on a single descriptor, reads appended to a heap string. A library since 2026-12-05 — `httpclient.h` exposes the name lookup, the connection setup and the request/response step, and the driver links only `libhttpclient.a`. Since 2026-12-06 the two halves of that step are functions of their own: `http_build_request` takes the capacity of the caller's buffer and returns -1 instead of writing past it (the request is formatted twice with `snprintf`, so a failed call leaves the buffer untouched), and `http_collect_response` returns the descriptor's bytes plus a length, reporting `recv` == -1 as failure rather than feeding `(size_t)-1` into `realloc` — the RST path that used to end in `strncat(NULL, ...)` now ends in exit code 2. The 2019 logic is otherwise untouched; since 2026-12-07 the last remaining crash is closed at three points — a NULL hostname is rejected before `gethostbyname`, a NULL address before `inet_addr`, and the composition no longer hands a failed lookup to the socket call — so a name that does not resolve ends in exit code 2 instead of SIGSEGV (measured: 139 before, 2 after, ASan-clean). Since 2026-12-08 a failed `socket()` or `connect()` is reported as -1 with the original `errno` preserved instead of being used as a descriptor, and every exit of `http_send_request` closes the descriptor (measured on loopback: 200 requests leave 3 descriptors before and after, against 3 → 203 before the change). Since 2026-12-09 the initial response buffer is allocated as what it holds — one byte for the empty string — instead of `sizeof(int)`, and the same change drops the four-byte `memset` that went with it; that capacity is invisible to content or return-value checks, so it is observed by link-time symbol interposition (`--wrap=malloc/calloc/realloc`, which also caught that -O2 folds `malloc` + `memset(0)` into `calloc`). Since 2026-12-10 the flag word is no longer overwritten when the connection is switched to non-blocking — `http_set_nonblock` reads `F_GETFL` and ORs in `O_NONBLOCK` instead of passing `O_NONBLOCK` to `F_SETFL`, which per POSIX *sets* the file status flags rather than adding to them (the difference is invisible on a fresh socket, so it is observed on a socketpair carrying `O_ASYNC` and on a regular file carrying `O_APPEND`, both of which the old call erased); the same change stops discarding `fcntl`'s return value. In the same day the `select` wait state became per-round — `fd_set` and `timeval` are rebuilt inside the loop, so the 5-second limit now means "longest gap between two chunks" (idle timeout) rather than a budget for the whole call, which is pinned by a forked slow peer that delivers four chunks 1.8 s apart (the old loop gives up at 5 s with three of them). Since 2026-12-11 `select`'s -1 has an exit of its own: EINTR means "a signal handler interrupted the wait, no data state changed" and the round is retried without spending the idle budget, while any other `errno` frees the bytes already received and returns -1. The defect as recorded on 12-06 was described wrongly — `!(-1)` is 0, so the old code did not `break` on error; it fell into `recv`, which on a non-blocking descriptor returned EAGAIN and threw the prefix away, and on a blocking one simply blocked, so the idle timeout was bypassed altogether (measured: one 0.5 s signal plus a silent peer kept the old loop running past 9 s until `timeout 9` killed it, where the new code returns at 5.51 s). Since 2026-12-12 the write side no longer trusts a single `send`: `http_send_all` retries short writes (POSIX only promises the number of bytes actually written) and waits for writability with `select` inside one absolute budget for the call, because the descriptor is non-blocking and a full buffer yields `EAGAIN` rather than a partial success; running out of budget reports `ETIMEDOUT`, a code `send` itself cannot produce. The test builds its own target — both kernel buffers squeezed to 4 KiB and a 64 KiB payload, so one call physically cannot finish, plus a forked reader that returns the byte count and an FNV-1a checksum | `httpclient.h` | 107 API checks · 5 CLI checks · ASan/UBSan · request bytes compared against hand-written literals (including the extra empty line tolerated per RFC 9112 §2.2) · loopback peer feeding a fixed response, an empty response, 12288 bytes in three rounds, and a RST · descriptor count via `/proc/self/fd` and `errno` under an exhausted `RLIMIT_NOFILE` · allocation request sizes through `--wrap` · flag word read back with `F_GETFL` after `O_ASYNC` / `O_APPEND` were set · idle timeout measured with a `fork`ed peer that paces its writes · `select` interrupted by a `SIGALRM` handler without `SA_RESTART`, asserting the call still collects every byte and keeps the prefix it already had |
| [`tcp-server`](src/tcp-server) | TCP server on `epoll` in edge-triggered mode: one `EPOLLIN` registration for the listener, one `EPOLLET` registration per accepted connection, a single-threaded `epoll_wait` loop with a 5 ms timeout, and a read loop that drains the socket before returning. A library since 2026-12-13 and a contract since 2026-12-14 — `tcpserver.h` exposes ten functions: four one-to-one syscall wrappers (socket, bind, listen, `epoll_create`, each returning its syscall's value untouched), `tcp_server_epoll_add` (returns `epoll_ctl`'s value; both call sites now check it), `tcp_server_read`, `tcp_server_drain`, `tcp_server_set_nonblock`, an accept with a failure contract (returns -1 with the failing errno preserved, closes the fresh fd if non-blocking setup or `epoll_ctl(ADD)` fails, so `EMFILE` stays distinguishable from `EBADF`), and a close that deletes from the epoll set before `close` (returns 0/-1 plus errno, still closes when `DEL` fails); the driver links only `libtcpserver.a`; the split exists because "should this connection be registered" and "should this read happen again" had no call site and therefore no observation surface. `drain` loops `recv` until `EAGAIN`, handing each segment to a `tcp_server_sink` callback before the buffer is overwritten, and reports `TCP_SERVER_EOF` / `TCP_SERVER_AGAIN` / -1 so "the socket is empty" stays distinguishable from "the peer closed"; the driver closes a connection on the latter two, also branches on `epoll_wait`'s -1 by errno (`EINTR` retried, `EBADF`/`EINVAL` reported and exit 5 instead of a busy loop), reads `events[i].events` and closes on `EPOLLERR`/`EPOLLHUP` (draining first, since a reset delivers bytes that arrived before it), and writes output by length (`fwrite`) instead of `%s`, so `nm -u` on the library has no `printf`. 10 of the 21 defects are closed (single `recv` per event, blocking accepted fd, `-1` folded into disconnect, `%s` without NUL, no per-connection state, `accept` failure left unchecked, ignored `epoll_ctl`/`close` results, `close` before `DEL`, `epoll_wait` error ignored, `EPOLLERR`/`EPOLLHUP` never read); 11 stay open, and what the fixes bought is measured rather than argued: a 65536-byte write now produces 64 segments and delivers all 65536 bytes (66880 bytes of output), where the 2026-12-13 binary delivered 3072 of the same write and left 62464 bytes in the kernel buffer forever, a reset reports mask `EPOLLIN | EPOLLERR | EPOLLHUP` and the 5 bytes sent before it are still delivered ahead of `ECONNRESET`, and the same loop still calls `epoll_wait` 195 times a second with nothing to do | `tcpserver.h` | 44 API and listen-chain checks (fcntl word, port 0, truncation of port 70000 to 4464 as recorded, `bind(-1)` yielding `EBADF`, duplicate `epoll_ctl(ADD)` yielding `EEXIST`, `O_NONBLOCK` landing on both a socket and a character device while an existing `O_APPEND` survives, failure channels: `accept(-1)` → `EBADF`, close on an unregistered socket → -1/`ENOENT` with the fd still closed) · 93 loopback checks: `read` returning 1024 of 4096 against `drain` returning all 4096, `drain`'s three exits plus `EINVAL` on zero capacity and byte counting with a null sink, 65536 bytes drained in one call with no residue 100 ms later, the accepted fd carrying `O_NONBLOCK`, a level-triggered listener reporting three times against an edge-triggered one reporting once for the same pending connect, `FIN` → `EOF`, `tcp_server_close` → 0 with the descriptor gone from the set, `accept` on a closed listener → `EBADF` with the set unchanged, `RLIMIT_NOFILE`-induced `EMFILE` preserved and recoverable, failed `epoll_ctl(ADD)` closing the accepted fd (fd count unchanged), and a reset reporting `EPOLLERR`/`EPOLLHUP` with the pre-reset 5 bytes delivered before `ECONNRESET` · 5 CLI checks · ASan/UBSan · eleven mutations caught in tests (4 / 12 / 1 / 1 on 12-14; 1 / 8 / 2 / 1 / 1 on 12-15, the 12-14 m4 by an `alarm`-guarded `_exit(142)`) plus two driver-level ones measured at process level (old `epoll_wait` continue busy-loops under an `EBADF` shim until `timeout` kills it at 124 vs exit 5; closing on `EPOLLERR`/`EPOLLHUP` without draining drops the pre-reset `hello` line) |
| [`epoll-server`](src/epoll-server) | Multi-port `epoll` server plus its load client, as two executables in one module: the server creates 100 listening sockets (`port..port+99`), registers them all level-triggered in one epoll instance, and tells a listener event from a connection event by scanning that array (`islistenfd`); accepted fds are switched to non-blocking and registered edge-triggered, then read once per event. The client cycles the same 100 ports, connects, sends a greeting, and polls its own epoll set once every 1000 connections. Currently in admission state — the 2019 course sources as two single-file programs, and a defect list measured rather than argued: the client's read and write both use the loop's newest `sockfd` instead of `events[i].data.fd`, so 999 writable sockets produced 999 payloads on one connection while an echo server's 2923 replies were read zero times; a peer reset kills it with `SIGPIPE` (exit 141) at connection 189; the server keeps the same edge-triggered loss as `tcp-server` (16384 bytes written, 2048 read) | — (not a library yet) | 11 offline checks · ASan/UBSan · loopback: 100 listening ports, 386 `epoll_wait` calls in 2 s, ~900 connections/s, `ulimit`-bound `EMFILE` at 999 connections |

Seven of the nine modules are libraries (the five above, plus `dns-client` as of
2026-11-27 and `tcp-server` as of 2026-12-13): the CLI links against `lib*.a` and never
recompiles the module sources, so "this module can be linked independently" is
re-verified on every build. `mysql-client` goes one step further and keeps
`<mysql.h>` out of its public header, so callers are not tied to a client-library
version; `mysql-client/tests/test_pure` links with no MySQL dependency at all and
runs on machines that have no client library installed.

`epoll-server` is the last module still in admission state: the 2019 course source
from `9.` sits in the tree as two single-file programs (a server and its load
client) with `static` functions and no public header. `dns-client` was the first of
the four to be split (2026-11-27: `include/dnsclient.h` + `libdnsclient.a` + a thin
driver), `http-client` the second (2026-12-05) and `tcp-server` the third
(2026-12-13), and that split is the pattern for the last one — until it exists,
half of the documented defects cannot be given a test at all, because the message
bytes never leave the file that holds `main`.
`epoll-server` also happens to be the only one that ships two executables — the
course source is a server plus its load client, and they are useless apart.

Two modules are wired together with `thread-pool`, and in both cases only the CLI
driver depends on it — `libwordcount.a` and `libcounter.a` themselves keep zero
references, so a caller that only wants to count a file or increment a counter
needs neither pthread nor a worker pool:

- `word-count` submits one task per **byte range**: files of 2 MiB and above are split
  into separator-aligned chunks, everything else is one whole-file task, and all tasks
  share a single queue ordered by task size (longest first). That way a 400 MB file no
  longer pins the whole run to one thread, and a mixed set of files no longer leaves
  workers idle behind the largest one — a 64 MiB file plus seven 1 MiB files runs 2.5×
  faster than the old floor, which is the 64 MiB file's single-threaded time
  (`wc_align_chunk` + `wc_count_fd_range` in the library, threading stays in the driver).
  Each split file holds one descriptor from planning until every task is done, so the
  count of open files is capped by an fd quota computed from `RLIMIT_NOFILE`; files past
  the quota fall back to whole-file tasks instead of failing with `EMFILE`.
- `concurrent-lock` submits one task per batch of increments (`-p`). That second
  consumer exists to answer a different question: how much of a throughput number
  is the counter, and how much is the dispatch that carries it. Measured dispatch
  cost is ~633 ns per task against ~11 ns per atomic increment, so at a
  one-increment task the queue dominates and the five implementations become
  indistinguishable; from ~64 increments per task upward the ranking from the
  thread-driven benchmark comes back.

## Layout

```
.
├── src/                  one directory per module
│   ├── concurrent-lock/
│   ├── thread-pool/
│   ├── mysql-client/
│   ├── contact-list/
│   ├── word-count/
│   ├── dns-client/       library since 11-27; 6 of 16 defects still open
│   ├── http-client/      library since 12-05; 17 defects, 11 closed (12-06 ~ 12-12)
│   ├── tcp-server/       library since 12-13; 10 of 21 defects closed (12-16)
│   └── epoll-server/     admission state: two programs (server + load client)
├── docs/                 design notes and diagrams
├── CHANGELOG.md          day-by-day work log
├── Makefile              builds every module that has one
├── LICENSE
└── README.md
```

A module that has been made into a library follows this layout:

```
src/<module>/
├── include/<module>.h    public interface
├── src/                  implementation + CLI driver
├── tests/                unit tests and end-to-end checks
├── testdata/             input data whose byte count is documented behaviour
├── Makefile              all / lib / cli / test / check / sanitize / bench / stress / clean
└── README.md             deep technical notes (in Chinese)
```

## Quick start

```bash
git clone https://github.com/joker2025350/cpp-systems-programming.git
cd cpp-systems-programming

make                    # build every module that has a Makefile
make test               # run every test suite

# or work on one module
cd src/word-count
make && make test && make check
```

`mysql-client` needs `libmysqlclient-dev`. Without it, either point the build at an
unpacked copy of the packages (no root required — see
[its README](src/mysql-client/README.md#41-外部依赖libmysqlclient)) or skip it:

```bash
make SKIP=mysql-client
```

Per-module targets:

| Target | Purpose |
|---|---|
| `make` | build the static library and the CLI |
| `make test` | unit tests |
| `make check` | end-to-end checks (where present) |
| `make check-live` | checks that need a running MySQL server (`mysql-client` only) |
| `make check-scale` | 1M-row peak-memory comparison, buffered vs streaming (`mysql-client` only) |
| `make sanitize` | rebuild with AddressSanitizer + UndefinedBehaviorSanitizer and run the tests |
| `make tsan` | rebuild with ThreadSanitizer (`concurrent-lock`, `thread-pool`, `word-count`) |
| `make bench` | throughput measurements |
| `make stress` | race stress under ASan (`thread-pool`: destroy vs a blocked barrier waiter) |
| `make clean` | remove `bin/` |

## Continuous integration

`.github/workflows/ci.yml` runs on `ubuntu-22.04` (gcc 11.4.0 — the same compiler the
module READMEs quote) on every push: default build, unit tests, end-to-end checks, the
`thread-pool` race stress, ASan+UBSan, TSan, benchmarks, and a strict-warning build. Zero
warnings and a clean sanitizer run are hard conditions. `mysql-client` is excluded via
`SKIP=mysql-client`, since it needs the client headers and a live server.

The race stress is the one check that no unit test can replace: with the `waiters` term
removed from `destroy`'s wait condition, `make test` passes all 215 checks and only 300
rounds of 32 concurrent barrier waiters under ASan reproduce the fault — and the fault
shows up as a hang rather than a report. The stress binary therefore carries its own
watchdog: 30 s without any phase progress writes the round and phase to `stderr` and
exits with code 3, and a `selftest` mode (deliberately hanging, expected exit code 3)
proves on every run that the watchdog itself works. The `timeout` wrapped around it in CI
only covers a broken watchdog, because `timeout` kills `make` and leaves the grandchildren
holding the pipe.

The job ends by writing its summary — per-stage warning counts, per-module check
counts, benchmark tables — to the `ci-reports` branch, one file per commit SHA. That
branch exists because Actions logs need credentials to read while repository content
does not, so `ci-reports` is the part of the build record anyone can inspect.

The strict build is now zero-warning with no exceptions. Until 1.4.0 `-Wcast-qual` was
counted but not enforced: the `const` query functions in `counter` and `threadpool` had
to lock a synchronisation primitive, and `pthread_mutex_lock` takes a non-`const` pointer.
Casting away `const` was well-defined under C11 6.7.3p6 (the objects are allocated by
`create`, never `const`-qualified), but it left every query relying on a precondition the
type system could not see. Both modules now keep the primitive behind a pointer member
(`tp_sync` in `thread-pool`, `lock` / `lock_mem` in `counter`), so `const` stops at the
pointer and no cast is needed. Keeping the exception would have let the next cast slip
through silently.

## Requirements

- Linux (the code targets POSIX; `concurrent-lock/asm` additionally requires x86)
- gcc or clang with C11 support
- pthread
- `libmysqlclient-dev` — `mysql-client` only

Nothing here builds on Windows without a POSIX layer. `src/mysql-client` reads
credentials from `config.h` when present (copy `config.h.example`, it is git-ignored),
then from `MC_*` environment variables, then from command-line flags; without
`config.h` it still builds and defaults to a password-less connection on localhost.

## Conventions

- C11 only. Every module compiles clean under `-Wall -Wextra -Wconversion`; a warning is
  treated as a defect, not as noise.
- Public interface in `include/`, implementation in `src/`. Tests link against the built
  library rather than including the sources.
- Behaviour claims in a module README are backed by a command the reader can run. Numbers
  are measured, not estimated, and the environment is stated.
- Text formats must round-trip: whatever the writer produces, the reader must return
  byte for byte.
- Test data whose byte count is part of the documented behaviour is marked `-text` in
  `.gitattributes`, so line-ending conversion cannot quietly change it.

## Notes

- Module READMEs are written in Chinese and contain the full reasoning, defect history,
  and measurements. This top-level README stays in English so the repository is
  readable at a glance.
- `CHANGELOG.md` records what changed and why, one entry per working day.

## License

[MIT](LICENSE)
