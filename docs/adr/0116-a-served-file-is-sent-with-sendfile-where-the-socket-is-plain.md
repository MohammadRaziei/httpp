# ADR-0116: A served file is sent with sendfile(2) where the socket is plain

- **Status:** implemented in C++ and built on Linux: 8 new tests in `tests/cpp/test_async_server.cpp` and `tests/cpp/test_server_tls.cpp`, the whole C++ suite (851), the Python suite (990 passed, 12 skipped). Measured on Linux only. macOS and Windows keep the piece reader of ADR-0114 and ADR-0115 and are not changed; they have not been built with this change.
- **Date:** 2026-11-29
- **Decided by:** the project owner, after the benchmark part `file` showed httpp using more server CPU per request than a bare ASGI app (82.8 us against 59.5 us), and he asked to implement `sendfile`.
- **Source:** `src/core/async_server.cpp` (`file_state`, `file_pump`), `src/core/internal/async_server.hpp` (`wire_response::file`), `src/core/server.cpp` (the file answer), `include/httpp/path.hpp` (`path::reader::native_handle`)
- **Follows:** ADR-0114 (one piece ahead), ADR-0115 (one open handle, `pread`)

## Context

After ADR-0114 and ADR-0115 a file of 256 KiB is still read into the process in two pieces on a pool thread, handed to the loop thread, and written. Per request, with `strace -f -c` on Linux (`io_threads=1`, one connection): 18 futex calls, 8 `epoll_wait`, 5 `sendto`, 2 `pread`. For a 4 MiB file it is 170 futex calls per request. All of it moves bytes that the process never looks at.

## Decision

1. **The engine can send a file body with `sendfile(2)`.** `wire_response` has a `file` member: an open descriptor, the offset where the body starts, and an owner that keeps the descriptor open. The length is the existing `length`. The server sets it for a served file next to `next`; `next` stays and gives the same bytes.
2. **When it is used.** On Linux, on a plain socket (no TLS), when the body is not empty and the request is not HEAD. After the head is written the loop thread calls `sendfile` on the socket. When the socket buffer is full (`EAGAIN`) it waits with `async_wait(wait_write)` under the write timeout, like any write, and goes on when the socket can take more. No pool thread is involved at all.
3. **Fairness.** A turn sends at most 8 MiB and then posts itself again, and one call asks for at most 4 MiB, so one fast transfer does not keep the other connections of the loop thread waiting.
4. **Every other case is unchanged:** TLS, compression (which never touches files anyway), other systems, an empty range, HEAD. They use `next` as before.
5. **A file that is shorter than announced** (changed during the transfer): `sendfile` returns 0 with bytes left, the engine logs a warning and drops the connection, as the piece reader does.
6. **The descriptor is released** when the answer is complete, when the connection closes (the client left, a timeout, a reset), and with the server.

## Consequences

Measured on Linux, Python 3.14, `io_threads=1`, one connection, same interpreter for both builds (before = ADR-0115, after = this change):

| | before | after |
|---|---|---|
| 256 KiB: futex per request | 18.3 | 5.9 |
| 256 KiB: `epoll_wait` per request | 8.4 | 3.0 |
| 256 KiB: `sendto` per request | 5 | 1 (the head) |
| 256 KiB: read calls per request | 2 `pread` | 1 `sendfile` |
| 256 KiB: sequential latency, median of 9 runs of 1500 | 284 and 191 us (two sessions) | 178 and 171 us |
| 4 MiB: futex per request | 170 | 5.3 |
| 4 MiB: sequential latency | 3080 us | 2449 us |

The latency of the 256 KiB file is noisy on this machine (the same build moved by 50 percent between sessions), so only the 4 MiB difference (about 20 percent) and the syscall counts are firm. The effect on throughput under load (benchmark part `file`) needs `benchmarks/run.sh full` on a quiet machine.

- The process does not read the file at all on this path, so its memory use for a download is the socket buffer, not two pieces.
- `sendfile` reads the page cache at the moment of the call. A file that is overwritten in place during the transfer can mix old and new bytes, as with the piece reader; a file that is replaced (a new inode) is not affected, the descriptor keeps the old one.
- Linux only. Windows (`TransmitFile` over IOCP) and macOS and FreeBSD (`sendfile` with another signature and length handling) can be added behind the same `wire_response::file` member without changing the callers; they are not written, because they could not be built or run here.

## Rejected

- **Bigger pieces (1 MiB)**: fewer futex calls but a higher latency for small files (ADR-0114).
- **`sendfile` in a pool thread with blocking sockets**: it would keep the hand-off to the pool, the thing that costs.
- **`splice` or `io_uring`**: more machinery for the same copy-free result; `sendfile` is enough and is in every libc.
- **kTLS** (so `sendfile` works over TLS): needs kernel support and a TLS library that can hand the keys over; not available in the mbedTLS this project uses.
