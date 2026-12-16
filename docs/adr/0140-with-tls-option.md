# ADR-0140: `HTTPP_WITH_TLS`: Mbed TLS is optional

Status: written, built and tested on Linux in both configurations (the C++ suite: 944 tests with TLS, 905 without); not yet run in CI or on Windows and macOS

## Context

Mbed TLS (a submodule) was built into every httpp binary, and the CMake configure step ran its two code generators (`make_generated_files.py` for tf-psa-crypto and for Mbed TLS) unconditionally. A build that
only serves or fetches plain HTTP, behind a reverse proxy that ends TLS, still compiled Mbed TLS and still needed Python with `jsonschema` and `jinja2` at configure time. There was no way to say "no TLS". The
reason to want one is a smaller and faster build, and fewer build requirements, for a program that never uses TLS.

TLS reaches httpp in one place: `src/core/internal/tls_session.hpp`, an internal interface with no Mbed TLS (or Asio) type in it. The client (`async_http.cpp`: https, the CONNECT tunnel) and the server
(`server::tls`, https and wss) use only that interface. One more file used Mbed TLS for something that is not TLS: the WebSocket handshake (`websocket.cpp`) asked PSA for a SHA-1.

## Decision

- **`option(HTTPP_WITH_TLS ... ON)`.** Default ON: nothing changes for the wheels, the SDK or any consumer. OFF skips the generator step, `add_subdirectory(mbedtls)` and the link to `mbedtls`/`mbedx509`.
- **One translation unit is swapped, nothing else.** With the option OFF, `src/core/tls_session_off.cpp` is built instead of `tls_session.cpp` (and `mbedtls_threading.cpp` is left out). It implements the same
  internal interface: `make_tls_context` and `make_tls_server_context` return null with the error `httpp was built without TLS support (CMake option HTTPP_WITH_TLS=OFF)`. The callers already handle a null
  context, so no `#if` appears in the engines:
  - an https request, or a `wss` one, ends as `error_kind::tls` with that message (before any connection is made, also through a proxy);
  - `server::tls()` throws `std::runtime_error` (`tls: httpp was built without TLS support ...`).
- **WebSocket gets its own SHA-1** (`src/core/sha1.cpp`, RFC 3174, about 50 lines), used in every build. It is only the `Sec-WebSocket-Accept` of RFC 6455, not a security use, and with it WebSocket needs
  no crypto library. It is tested with the standard vectors and the RFC 6455 example (`test_sha1.cpp`); with TLS ON it replaces the PSA call as well, so there is one code path.
- **Tests.** The test program gets `HTTPP_WITH_TLS` as a compile definition (0 or 1). With TLS OFF, `test_server_tls.cpp`, `test_tls_session.cpp` and `test_async_https.cpp` are not built, the tests that drive
  a real TLS peer in `test_async_pool_proxy.cpp`, `test_client_async_engine.cpp` and `test_server_lifecycle.cpp` are under `#if HTTPP_WITH_TLS`, and `test_tls_off.cpp` (built only for OFF) checks the refusal.
- **CI** (`cmake.yml`, job `no-tls`): Linux, `-DHTTPP_WITH_TLS=OFF -DHTTPP_BUILD_PYTHON=OFF`, and **without** `pip install -r requirements-dev.txt`, so the job also proves that nothing in the configure step
  needs the generators' Python packages.

## Rejected alternatives

- **`#if` around every TLS use in the engines.** The interface already ends at one internal class; a second implementation of it is smaller and cannot leave a call site unguarded.
- **Leaving the stub out and failing at link time.** `https://` would then be a linker error for the user of a static build instead of a message.
- **Refusing OFF together with the Python bindings** (as ADR-0138 does for static libraries). A Python module without TLS works and nothing is lost by building it, unlike several copies of the logger registry.
- **Keeping PSA for SHA-1 when TLS is ON.** Two implementations of the same function, and the only one that needs a backend would be the one used least.

## Consequences

- With the option OFF the public API is unchanged and a program fails at run time, with a message, when it asks for TLS. There is no `httpp::has_tls()` query yet.
- Two configurations to keep green; only the Linux one is in CI.
- Not checked: Windows and macOS with the option OFF (the Keychain and `crypt32` links of the test program are only added with TLS ON).

## Related

ADR-0138 (`HTTPP_BUILD_SHARED_LIBS`, the same kind of option), ADR-0137 (CI tests and sanitizers).
