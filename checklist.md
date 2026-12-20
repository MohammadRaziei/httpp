# httpp: Checklist

> Marks: `[x]` done and verified, `[ ]` not done, `[~]` partly done. Measurement conditions are next to every number.
> The sandbox that produced most measurements has 2 cores and shares them with the load generator; multi-core numbers come from the owner's machine only (see `HANDOFF.md` section 4).
> Accepted decisions are in [docs/adr](docs/adr/README.md). Items marked **(proposed)** are suggestions that the owner has not agreed to yet.
> Last update: 2026-11-05 (CI items of section 4: 2026-12-12).

---

## Current status (built and verified)

- [x] Own async server engine (Asio + llhttp): keep-alive, pipelining, chunked, limits (413/414/431); connections balanced over I/O threads ([ADR-0034](docs/adr/0034-balanced-connections-between-io-threads.md))
- [x] Server on top of it: router, static files with HEAD/Range, hooks, `route_async` with a 504 backstop, `route_io`/`route_shared`
- [x] Retire cpp-httplib, step 1: blocking client on the async engine and the shared policy layer (ADR-0051)
- [x] Retire cpp-httplib, step 2: downloads on a streaming body sink (ADR-0051); step 3: the vendored copy is deleted (ADR-0051)
- [x] Async client engine (TLS with mbedTLS, keep-alive pool, proxy, redirects, cookies/auth); the blocking client and downloads run on it too
- [x] FastAPI-like layer: `Query/Path/Header/Cookie/Body/Depends`, forms and uploads, OpenAPI 3.1 + compiled-in Swagger UI, response classes, `HTTPException`, `BackgroundTasks`, `APIRouter`, startup/shutdown hooks ([ADR-0007](docs/adr/0007-openapi-and-swagger.md), [0008](docs/adr/0007-openapi-and-swagger.md), [0020](docs/adr/0020-http-exception-and-response-classes.md))
- [x] Own Pydantic-v2-shaped models with Cython validators ([ADR-0006](docs/adr/0006-own-model-layer.md))
- [x] `httpp run main:app`, `app.run()`, `--workers N` (Linux), `io_threads`, lanes, inline async, free-threaded builds ([ADR-0012](docs/adr/0012-run-wins-over-listen.md), [0023](docs/adr/0023-inline-async-handlers.md), [0024](docs/adr/0024-io-threads-and-defaults.md), [0025](docs/adr/0024-io-threads-and-defaults.md))
- [x] WebSocket: C++ engine tunnel and RFC 6455 session, Python `@app.websocket`; Autobahn 589 OK, no FAILED ([ADR-0026](docs/adr/0026-websocket.md), [0027](docs/adr/0026-websocket.md), [0029](docs/adr/0029-incremental-utf8-validation.md))
- [x] Logging bridge, compiled and compressed embedded files ([ADR-0031](docs/adr/0031-compressed-embedded-files.md)), vendored gzip/deflate in the clients ([ADR-0019](docs/adr/0019-vendored-deflate-inflate.md))
- [x] Read-only file browser: C++ `httpp::file_browser(root)...mount(server, base)` ([ADR-0032](docs/adr/0032-file-browser.md)), Python `httpp.FileBrowser`, `httpp browse` ([ADR-0032](docs/adr/0032-file-browser.md))
- [x] Engine cost work: [ADR-0033](docs/adr/0033-engine-per-request-cost.md) (with the 2026-11-05 addendum), [0035](docs/adr/0035-hook-path-needs-no-server-pointer.md), [0036](docs/adr/0036-connection-read-buffer-not-zero-filled.md). Against Drogon on 4 I/O threads the two are now roughly equal (medians 652k against 618k req/s, ranges overlap; see `HANDOFF.md` section 5)
- [x] Tests (2026-11-05): 407 C++ tests, clean under ASan and TSan; Python 665 passed / 4 skipped (3.14 GIL), 664 / 5 (3.14t), 665 / 4 (3.13)
- [x] Reverse proxy ([ADR-0141](docs/adr/0141-reverse-proxy.md)): C++ `httpp::reverse_proxy` and Python `httpp.ReverseProxy`; streamed answers with back-pressure, WebSocket as a byte pipe (TLS both ways), `idle_timeout`, 502/504/508, `X-Forwarded-*`, hop-by-hop headers; CI green 2026-12-20
- [x] Loop ownership ([ADR-0142](docs/adr/0142-loop-ownership.md)): `loop_handle` / `loop_ref`, no strong reference to a loop-bound object on another thread, a destruction check in debug and test builds; found and fixed four lifetime defects (the `stream_async` callback, the pool job of a streamed body, `hold` resume, the upgrade handle) and a data race in `ws_shared`
- [ ] Reverse proxy: a streamed request body (server delivers a body as a stream, client engine sends an asynchronous one; designs and hard cases in `HANDOFF.md` section 5)
- [ ] CI green on Linux, macOS and Windows for the current tree (owner; earlier runs were green, nothing newer is confirmed)

---

## 1. Command line in C++ (done in the tree, ADR-0041; verification below)

Design: `docs/adr/0041-command-line.md`. `httpp server|browse|download|curl` native, `httpp py run|path` Python (only in the Python install, ADR-0126).

- [x] Tests: `tests/python/test_cli.py` (server, download, curl, `--help`, exit codes, `py` in the Python install, the executable's answer for `py`), `tests/python/conftest.py` (`httpp_exe`), `test_file_browser.py` uses the executable
- [x] Vendor `CLI11.hpp` v2.5.0 in `src/third_party/CLI11/`, listed in `src/third_party/README.md`
- [x] `src/cli/httpp_cli.cpp`; `python -m httpp ARGS` is the same program as `httpp ARGS` (one grammar: `py run`, `py path`, `server`, `browse`, `download`, `curl`, `--version`)
- [x] CMake: `httpp_cli` target (`OUTPUT_NAME httpp`), SDK install to `bin/`, wheel install to `httpp/sdk/bin/`; `httpp_cli.py` (next to the package in site-packages) is the console script that finds and runs it
- [x] README, CHANGELOG, ADR-0041
- [x] Decided 2026-11-06: no `install` or `uninstall`
- [ ] Wheel CI: the executable is present and runs in every wheel (`cp39-abi3`, `cp314t`, `cp315t`) on three OS (also check `auditwheel repair` and `delocate` with an executable inside the package, and that the execute bit survives or is restored)
- [ ] Windows: the launcher's PATH for the DLL and the executable's own `py` spawn were never compiled or run
- [x] Launcher outside the `httpp` package: native commands start in 25 ms through the console script (2 ms for the executable alone)
- [ ] macOS: `@executable_path` RPATH and the 10.13 limits in `src/cli` were never compiled or run
- [ ] Windows registry lookup of a Python (PEP 514) when none is next to the executable or on PATH

## 2. Features

### Server and framework
- [x] A test client in Python (`httpp.testclient.TestClient`, ADR-0042), Starlette-shaped: a real server on a loopback port of its own. `files=` and `websocket_connect` came with ADR-0042. Open: an in-memory mode
- [x] Middleware set (ADR-0037 and 0040): CORS, TrustedHost, GZip and HTTPS redirect (C++ and Python)
- [x] TLS for the server (`https`, `wss`) (ADR-0040); not yet: certificate reload without restart, session tickets, client certificates, ALPN
- [x] `--reload` for development (ADR-0039)
- [x] Graceful shutdown with connection drain and a timeout (ADR-0038); open WebSockets get a close 1001 and are waited for (ADR-0026)
- [x] `--workers` respawn of crashed workers with a back-off, give-up after a crash loop, and workers that end with their supervisor (ADR-0044); open: a restart budget over a long time, jitter
- [ ] Dependencies with `yield` (cleanup after the response) and `response_model` filtering: check what the FastAPI layer lacks against FastAPI's docs
- [x] ETag, `Last-Modified`, 304, 412 and `If-Range` for mounted files and the file browser raw route (ADR-0045)
- [ ] Static files mounted from Python (`mount_static`-style) beyond `serve_directory`
- [x] A total deadline for a dripped request body (`body_timeout`, already in place; this line was stale)
- [ ] Swagger UI body is copied per request (changes a public type; ask the owner first)
- [ ] The 504 deadline of an unanswered async request starts when the handler returns (document or change)

### WebSocket
- [x] `APIRouter.websocket` and `router::route_ws`, dependencies on WebSocket routes (ADR-0026); WebSocket routes stay out of OpenAPI by design
- [ ] `on_close` earlier than the lingering close (considered, kept), permessage-deflate (not planned)
- [ ] The WebSocket benchmark and idle-connection memory (`BENCH_ONLY=ws,idle`) were written (ADR-0030) but never run on the owner's machine; httpp is about 20 KiB per idle connection against Drogon about 9 KiB in the sandbox (unchecked): look for per-connection buffers

### File browser
- [ ] Recursive search with depth, count and time limits (the first version only filters the open folder)
- [ ] Windows branch of `file_browser.cpp` (never compiled): drive letters, `:` and reserved names
- [ ] Documentation of authentication through the `before` hook (README mentions it; add an example)

### Clients and downloads
- [ ] `Client(keep_alive=False)` Python binding decision; sync client against async client (two engines for one behaviour; separate decision)
- [x] MIME types: one table for `serve_directory` and Python `file()` through the public `httpp::mime_type_for` (ADR-0047)
- [ ] Real zlib instead of the vendored stb codecs (owner said drop it for now; recommendation if it returns: madler/zlib as a pinned submodule)

### Python layer
- [ ] `listen()` via `signal.set_wakeup_fd` instead of the 50 ms poll
- [ ] Thread-safety review of module-level state under free-threading (`_tasks`, `_loop`, `_lanes`)
- [ ] `--workers N` as threads on free-threaded builds
- [ ] Free-threaded default `io_threads` (1 today for semantic safety; hello `def` is about 2.4 times slower than with 4): decide
- [ ] ASGI adapter (low priority), sub-interpreter experiment, running Starlette's and FastAPI's own test suites against httpp (`docs/agent.md` section 6)

## 3. Performance (optional, small; the owner called the Drogon gap closed enough)
- [ ] Official interleaved bench on the current tree (needs the owner's `uv` to reach PyPI; try a proxy or VPN, `UV_HTTP_TIMEOUT=600`)
- [ ] A ten-round A/B script (medians, min, max) for httpp against Drogon, and the `performance` governor
- [ ] Fewer `shared_ptr` copies per request (about 14 releases; ceiling about 2 percent; needs ASan, TSan and the outlive tests)
- [x] 3.14t `def` pool starts at 2 (ADR-0024: starts at 2, grows after 2 ms; +20 percent and half the p99 at 1 I/O thread). Still open: `def JSON` plateau on 3.14t, non-monotone inline on 3.14t
- [ ] Competitors: uWebSockets, libhv, Crow, oat++, RESTinio, Boost.Beast, granian, Robyn (Drogon and uvicorn are done)
- [ ] Optional: take conntrack out of the loopback path for fair benchmarking (about 5 percent of cycles for both servers)

## 4. Quality and release
- [ ] Windows and macOS runtime: nothing of the server, the tunnel, the descriptor handover (ADR-0034) or the file browser has run there
- [x] CI runs the C++ and Python suites on Linux x86_64, Linux Arm, macOS and Windows; every wheel runs pytest; the C++ suite runs under ASan+UBSan and TSan in CI (ADR-0137, green in CI on 2026-12-12)
- [x] `HTTPP_BUILD_SHARED_LIBS` (ADR-0138): static `httpp_utils`/`httpp_core` for a one-module process, a static ASan leg in CI (ADR-0138, green in CI on 2026-12-12, Linux only)
- [ ] ASan and TSan on the Python extension (CI covers the C++ suite only; needs the runtime preloaded into the interpreter)
- [x] The 18 KB exit leak of `async_http` exchanges (a reference cycle, fixed, ADR-0047); still open: the `worker_pool*` read in ADR-0035
- [ ] Python 3.15t locally (CI only so far)
- [ ] README gaps: when to use `def` against `async def`, `HTTPException`, response classes, `httpp.status`, 405; the GZip section
- [x] An ADR and a benchmark for server gzip (`compression`): [ADR-0061](docs/adr/0061-server-gzip-defaults.md), `benchmarks/gzip_bench.py`
- [x] 0.8.1 committed, tagged and released by the owner (2026-11-11)
- [x] 0.9.0 committed, tagged and released by the owner (tag v0.9.0)
- [x] 0.10.0 committed, tagged and released by the owner (tag v0.10.0)
- [x] 0.10.1 committed, tagged and released by the owner (tag v0.10.1)
- [x] 0.11.0 committed, tagged and released by the owner (tag v0.11.0)
- [ ] 0.11.1 committed, tagged and released by the owner (changelog and `include/httpp.h` are ready; the wheel jobs, the C++ tests and `tests/python` must be green first)

## 5. Binding policy (ADR-0016), unchanged
Python binds only what `include/` exports; a public C++ function is bound only when necessary; `tests/python/test_cpp_python_parity.py` forces every public C++ name to be bound or listed in `NOT_EXPOSED` with a reason. Not exposed on purpose: `route_io`, `route_shared`, `route_ws`, `find_swagger_ui_asset`. The new `mount_file_browser` is bound (as `Server.mount_file_browser`).
- [ ] Run the wheel jobs `cp314t-win32` and `cp315t-win32` with the ADR-0112 changes: `MEMTRACE states=` and `free=` must stay flat from test to test (on Linux the maximum of `states=` fell from 440 to 17) and both jobs must pass; then remove the trace from `tests/python/conftest.py`. Also check that the tests with 16 and 24 threads (`test_server_features.py`, `test_io_threads.py`) fit on 32-bit
