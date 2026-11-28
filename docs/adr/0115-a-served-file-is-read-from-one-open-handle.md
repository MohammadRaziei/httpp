# ADR-0115: A served file is read from one open handle, with its own offset for every piece

- **Status:** implemented in C++ and built on Linux: `tests/cpp/test_path_reader.cpp` (6 tests). The first version, with the class in `src/core/internal`, passed the whole C++ suite (843) and the Python suite (990 passed, 12 skipped); the move into the public `path` API described below was written afterwards and has not been built. The Windows branch (`CreateFileW`, `GetFileInformationByHandle`, `ReadFile` with an `OVERLAPPED` offset) is written but not compiled or run here; it needs the project's Windows CI.
- **Date:** 2026-11-29
- **Decided by:** the project owner, who asked whether the `std::ifstream` kept open by ADR-0114 was needed and then asked for the most principled way.
- **Source:** `include/httpp/path.hpp` and `src/utils/path.cpp` (`path::reader`), `src/core/server.cpp` (the file answer)
- **Follows:** ADR-0114 (one open of a served file, one piece read ahead)

## Context

ADR-0114 opened the file once, but did it with a path `stat` followed by a `std::ifstream` open, and read each piece with `clear`, `seekg` and `read`. That has four weak points:

1. `stat` by path and then `open` by path are two steps. If the path is replaced between them, the type and size come from one file and the bytes from another.
2. `seekg` is an `lseek` for every piece, and the stream keeps an 8 KiB buffer that the piece reads never use.
3. `std::ifstream` on MSVC opens without `FILE_SHARE_DELETE`, so a file that is being downloaded cannot be deleted or renamed (known MSVC behavior, not tested here). The rest of httpp (`path::resolve`) already opens with all three share flags.
4. The stream carries a position that has to stay in step with `pos` in the reader.

## Decision

A small class in the path API, `path::reader` (next to `read_text`, which already has the Windows share-flag code), owns one open file:

- `open(path)` opens it for reading (`O_RDONLY | O_CLOEXEC`, `CreateFileW` with `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE`) and asks the open handle for the type and the size (`fstat`, `GetFileInformationByHandle`). It fails for a missing file, an unreadable file and anything that is not a regular file, so a directory is still a 404.
- `read_at(offset, buf, n)` reads with `pread`, or `ReadFile` with an `OVERLAPPED` offset. It retries on `EINTR`, returns 0 at the end of the file and -1 on an error. No seek, no buffer, no position to keep.
- The reader is move-only and closes the handle in its destructor, so a file is released when its response ends or the client leaves.

The answers are unchanged: 404 when the file cannot be served, the same `offset` and `length` clamping, a connection that is dropped if the file ends early.

It is not named `file_handle` because glibc declares `struct file_handle` in `<fcntl.h>`, and not `file_reader` because `body_source.cpp` has a class of that name. It is public because it is the same kind of file access as `read_text`, and the handle is held as `std::intptr_t` so `path.hpp` includes no platform header.

## Consequences

- Measured with `strace -f -c` on Linux for 500 requests of a 256 KiB file: per request one `openat`, one `fstat`, two `pread64` (the two pieces), and no `lseek` and no path `stat`.
- The type and size describe the file that is read, also when the path is replaced during the transfer. A file that is deleted during the transfer is still read to the end on POSIX, and on Windows because of the share flags.
- One file descriptor stays open per response that is still being sent, as in ADR-0114.
- One reader at a time per handle: the engine never has two piece reads of one body in flight (ADR-0114). `read_at` does not move a position on POSIX; on Windows `ReadFile` with an offset moves the handle position, which nothing here uses.
- `file_size()` stays for the directory-serving path, which only needs to know that a file can be read.
- Not verified: Windows and macOS builds, and the speed on the benchmark part `file` (needs `benchmarks/run.sh full`).

## Rejected

- **Keeping `std::ifstream` and only adding the share flag**: MSVC has no portable way to do it with the standard stream, and the other points stay.
- **`sendfile(2)`**: Linux-only here, no help for TLS or compression, and untestable on the other platforms from this environment. It can be a separate task.
- **Opening the file for every piece**: an open per 128 KiB, and the pieces could come from different files.
