# ADR-0116: A served file is sent by the kernel where the socket is plain (sendfile on Linux and macOS, TransmitFile on Windows)

- **Status:** implemented. Linux: built and measured, 8 new tests, the whole C++ suite (851) and the Python suite (990 passed, 12 skipped). macOS and Windows: written but not built or run in the development environment; the same tests run there in CI. The Windows code was only syntax-checked with a MinGW cross compiler (everything of `async_server.cpp` and `path.cpp` compiles except two errors that are old and MinGW's own, `std::fstream::open` with a wide string in `path.hpp`). The BSDs keep the piece reader of ADR-0114 and ADR-0115.
- **Date:** 2026-11-29
- **Decided by:** the project owner, after the benchmark part `file` showed httpp using more server CPU per request than a bare ASGI app (82.8 us against 59.5 us), and he asked to implement `sendfile`.
- **Source:** `src/core/async_server.cpp` (`file_state`, `file_pump`), `src/core/internal/async_server.hpp` (`wire_response::file`), `src/core/server.cpp` (the file answer), `include/httpp/path.hpp` (`path::reader::native_handle`)
- **Follows:** ADR-0114 (one piece ahead), ADR-0115 (one open handle, `pread`)

## Context

After ADR-0114 and ADR-0115 a file of 256 KiB is still read into the process in two pieces on a pool thread, handed to the loop thread, and written. Per request, with `strace -f -c` on Linux (`io_threads=1`, one connection): 18 futex calls, 8 `epoll_wait`, 5 `sendto`, 2 `pread`. For a 4 MiB file it is 170 futex calls per request. All of it moves bytes that the process never looks at.

## Decision

1. **The engine can send a file body with `sendfile(2)`.** `wire_response` has a `file` member: an open descriptor, the offset where the body starts, and an owner that keeps the descriptor open. The length is the existing `length`. The server sets it for a served file next to `next`; `next` stays and gives the same bytes.
2. **When it is used.** On Linux, macOS and Windows, on a plain socket (no TLS), when the body is not empty and the request is not HEAD. After the head is written the loop thread calls `sendfile` on the socket. When the socket buffer is full (`EAGAIN`) it waits with `async_wait(wait_write)` under the write timeout, like any write, and goes on when the socket can take more. No pool thread is involved at all.
3. **Fairness.** A turn sends at most 8 MiB and then posts itself again, and one call asks for at most 4 MiB, so one fast transfer does not keep the other connections of the loop thread waiting.
4. **Every other case is unchanged:** TLS, compression (which never touches files anyway), other systems (the BSDs), an empty range, HEAD. They use `next` as before.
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
- The two systems differ in the call, and one function, `send_file_some()` in `async_server.cpp`, is the only place that knows. Linux: `sendfile(out_fd, in_fd, &offset, count)` returns the bytes sent. macOS: `sendfile(fd, socket, offset, &len, nullptr, 0)` has the length in and out; on `EAGAIN` or `EINTR` it holds the bytes sent before, which counts as progress, and at the end of the file it returns 0 with less than asked, which the engine treats as a file that ended early.
- SIGPIPE: `sendfile` has no `MSG_NOSIGNAL`. Every `asio::io_context` ignores SIGPIPE when it is made (`signal_init`), so a client that left is an `EPIPE`, not a signal. macOS sockets also get `SO_NOSIGPIPE` from asio.
- Windows has its own `file_pump()`: `TransmitFile` through `asio::windows::overlapped_ptr`, 4 MiB at a time, with the file offset in the `OVERLAPPED`; the completion port calls back, nothing runs on the loop thread while the kernel sends, and the write timeout covers one piece. The reader opens the file with `FILE_FLAG_SEQUENTIAL_SCAN` (the hint `TransmitFile` asks for; reads at an offset still work). If `TransmitFile` refuses before one byte of the body is out (a handle or a state it does not like), the engine logs it and sends the same file by the piece reader, so a Windows quirk costs speed and not the download; after the first byte an error drops the connection. This fallback is what keeps a blind-written branch from being a risk to users. The test that checks that `next` is never called fails on Windows if the fallback happens, so CI shows it.
- The BSDs (`sendfile` with yet another signature) can be added as one more branch of `send_file_some()` and the guard `HTTPP_HAS_SENDFILE`, without changing the callers. They are not written, because they could not be built or run here.

## Rejected

- **Bigger pieces (1 MiB)**: fewer futex calls but a higher latency for small files (ADR-0114).
- **`sendfile` in a pool thread with blocking sockets**: it would keep the hand-off to the pool, the thing that costs.
- **`splice` or `io_uring`**: more machinery for the same copy-free result; `sendfile` is enough and is in every libc.
- **kTLS** (so `sendfile` works over TLS): needs kernel support and a TLS library that can hand the keys over; not available in the mbedTLS this project uses.
