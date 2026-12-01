# ADR-0121: The cookie jar as a setting of `configurable`, `httpp.CookieJar` in Python, `httpp curl -j`, and `choose_proxy`

- **Status:** implemented, not built or run where it was written (the C++ and the Cython module were only compiled for syntax); the tests below are written and CI is the check
- **Date:** 2026-12-01
- **Decided by:** the project owner, who asked for everything listed as next after ADR-0120 and left the design to the author
- **Source:** `include/httpp/client.hpp`, `src/core/client.cpp`, `src/core/http_exchange.cpp`, `src/core/internal/http_exchange.hpp`, `include/httpp/cookie_jar.hpp`, `src/core/cookie_jar.cpp`, `src/cli/httpp_cli.cpp`, `src/bindings/python/cy/cookie_jar.pxi`, `cy/client.pxi`, `cy/transfer.pxi`, `httpp/_http.py`, `httpp/__init__.py`, `docs/site/docs/client/cookies.mdx`; tests in `tests/cpp/test_cookie_jar.cpp`, `tests/python/test_cookie_jar.py`, `tests/python/test_cli.py`
- **Follows:** ADR-0120, ADR-0093 (the `configurable` mixin)

## Context

ADR-0120 added `httpp::cookie_jar` and `request::cookie_jar`, held in the private part of `request`. That left `client`, `async_client` and `download` without it, so a session had to give the jar to every request by hand, and Python had no way to use it.

## Decision

1. **The jar is a setting, in `session_settings`, and the setter is declared once in `configurable<Self>`** (with the getter, under the same name, ADR-0092). `client`, `async_client`, `request` and `download` get it from the one declaration, the way they get `proxy` or `verify`, and `make_spec` copies the pointer into the spec of every call. Nothing else changed in the engine: `make_job` and `run_hops` already ask the spec's jar.
2. **A jar is shared, never copied.** A request made from a client, a `clone()` of the client and a second client given the same pointer all hold the same jar, which is the point of a session. The `request` clone test keeps passing for free: the jar travels with the settings that clone copies.
3. **`request` loses its own `cookie_jar` member** (the field and the two setters of ADR-0120); the name now comes from `configurable`, with the same signature, so no caller changes.
4. **`httpp.CookieJar` is a thin Python wrapper over the C++ jar** (a `shared_ptr` in a cdef class). The rules, the expiry and the file format stay in C++, so there is nothing to keep in step. `load` and `save` raise `OSError` (the C++ `std::runtime_error` is turned into `std::ios_base::failure`, which Cython maps to it), `cookies()` returns a list of dicts. The setters take a jar or `None`; anything else is a `TypeError`.
5. **Where Python takes it:** `Client(..., cookie_jar=)` and `AsyncClient(..., cookie_jar=)` as options (the same helper applies them to both), the read-only `cookie_jar` property of both (it wraps the same C++ jar, so `client.cookie_jar` shows the same cookies, though it is a new Python object), `Request(..., cookie_jar=)` and `Request.cookie_jar(jar)`, `Download.cookie_jar(jar)`. A builder returns itself, as the others do.
6. **`httpp curl -j`** is `cookie_jar::remove_session_cookies()` applied right after the `-b` files are loaded and before any transfer, so only the file's session cookies are dropped, never those a server sets during the run.
7. **`choose_proxy(args, url)`** is one function outside the transfer. It returns the proxy (or none) and the reason a proxy cannot be used, which the transfer reports as exit code 5. It does what the inline block did, so there is no change in behaviour; the transfer function no longer holds a lookup, a try block and an error string of its own.

## Rejected alternatives

- **A jar on `client` only.** `request` and `async_client` already share their settings with it through `configurable`, and a one-off setter on one class is what ADR-0093 was written to stop.
- **Copying the jar into a clone.** A clone is "the independent copy" for headers and timeouts, but a jar is state that a session shares by design; a copy would silently split one login into two.
- **A Python `CookieJar` written in Python.** It would repeat the matching rules and the file format in a second language, which is what the C++ core is there to avoid.
- **`cookie_jar` as a plain property on the Python `Request`.** The class is a builder whose setters return `self`; a property would be the one setting that works another way.

## Consequences

- **New API in a 0.x release:** `cookie_jar(jar)` and `cookie_jar()` on `client`, `async_client`, `request` and `download`; `cookie_jar::remove_session_cookies()`; `httpp.CookieJar`; the `cookie_jar` option of the Python clients and requests; `httpp curl -j`.
- **Not done:** a `cookie_jar` getter on the Python `Request` and `Download` builders (they have no getters for their other settings either), a Python `CookieJar` constructor argument that loads a file, and the items of ADR-0120 that stay out (a public-suffix list, `SameSite`, per-domain limits).
- **Not verified:** that the Python module and the C++ tests pass (only compiled for syntax; the Cython source was translated by Cython 3.3 without error and the C++ it produced was checked for syntax with GCC 13); that a download sends the jar's cookies to the checksum file on another host (it should not, by the jar's own host rule, but no test goes that far).
