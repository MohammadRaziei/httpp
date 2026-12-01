# ADR-0120: A cookie jar, the Netscape file format as its own module, and `httpp curl -b` / `-c`

- **Status:** implemented, not built or run where it was written (only compiled with `-fsyntax-only`); the tests below are written and CI is the check
- **Date:** 2026-12-01
- **Decided by:** the project owner, who asked for the cleanest design (SOLID, object oriented) and left the choices to the author
- **Source:** `include/httpp/cookie_jar.hpp`, `src/core/cookie_jar.cpp`, `include/httpp/client.hpp`, `src/core/client.cpp`, `src/core/http_exchange.cpp`, `src/core/internal/http_exchange.hpp`, `src/cli/httpp_cli.cpp`, `docs/site/docs/client/curl-command.mdx`; tests in `tests/cpp/test_cookie_jar.cpp`, `tests/python/test_cli.py`
- **Follows:** ADR-0119 (which left `-b` out because it needs a jar and a file format)

## Context

`httpp::cookie` (`httpp/cookie.hpp`) writes a `Set-Cookie` header for a server and reads a `Cookie` header. `httpp::request::cookie(name, value)` sends fixed pairs. Nothing receives, keeps, matches or expires cookies, so a login that answers `302` with a `Set-Cookie` cannot work, and `httpp curl` has neither `-b` nor `-c`. A cookie that arrives is a different thing from one a server builds: it carries an absolute expiry, a host-only flag and the domain and path it was set for, and it must be accepted as the server sent it, not refused with an exception.

## Decision

1. **`httpp::cookie_jar` is a new class; `httpp::cookie` does not change and is not a base of anything.** The two have different invariants (`cookie` guarantees that an object can always be written into a header, a received cookie must be kept whatever it says) and different defaults (`HttpOnly`, `Path=/`). They share rules by sharing functions, not a parent. A common base for a few plain fields would be an abstraction with one caller each, and it would have to carry the stricter invariant to one side or drop it from the other.
2. **One responsibility per piece.** `stored_cookie` is a plain value. `cookie_jar` stores what `Set-Cookie` headers say (RFC 6265 section 5.3) and answers "which cookies go to this place now" (section 5.4); it knows no URL type and no file. The jar takes a small `cookie_scope` (host, path, secure) instead of a long parameter list.
3. **The Netscape file format is the separate `httpp::netscape` module** (`read` / `write` on streams, `load` / `save` on files). The jar does not know the format, so another format or a database is another module, not a change to the jar (open for extension, closed for modification), and the format code is tested without a jar's rules or a file.
4. **The jar is shared, not copied:** `request::cookie_jar(std::shared_ptr<cookie_jar>)`. Several requests with the same pointer are one session; the request depends on the jar's small interface only (`store`, `cookie_header`). The jar hides its state and its mutex behind a pimpl and every member is thread-safe, because one jar can serve requests running on different threads.
5. **Where it meets the engine:** the `Cookie` header of a hop is worked out in `make_job`, for every hop, so a redirect to another host gets that host's cookies and none of the first host's; every answer's `Set-Cookie` headers, a redirect's included, are stored in `run_hops` before the redirect is followed. Cookies given with `request::cookie()` or a `Cookie` header are sent first and a jar cookie of the same name is not sent beside them.
6. **Rules kept from RFC 6265:** host-only against `Domain`; a `Domain` the host does not belong to is refused; a `Domain` with no dot (`com`) is refused unless it is the host itself; an address is never matched as a subdomain; `Max-Age` wins over `Expires`; an already expired cookie deletes the one with the same name, domain and path; paths match on a `/` boundary; the longest path comes first, then the oldest; `Secure` cookies go over https only and cannot be set over http.
7. **`httpp curl`:** `-b TEXT` with an `=` sends the pairs as given; any other text is a cookie file to load, and a file that is missing gives no cookies, as in curl. `-b FILE` and `-c` turn the engine on for the whole run (every URL and redirect shares one jar). `-c FILE` writes the jar after the last transfer (`-` is standard output); a file that cannot be written is a warning, not an exit code, as in curl.

## Rejected alternatives

- **`cookie_jar::load` / `save` as members.** The jar would know a file format, and every new format would change it.
- **A parent class for `cookie` and `stored_cookie`.** See decision 1.
- **A `cookie_store` interface with several implementations now.** Nothing needs a second one; a class with a single implementation behind an interface is cost without a reader. The `httpp::netscape` functions already depend only on the jar's public members, so the interface can be cut out of them later.
- **Matching in the request layer.** The matching rules are the jar's job; the layer that follows redirects only asks for the header and offers the answer's headers.
- **A public-suffix list.** It is a data file that changes every week; a `Domain` with no dot covers the worst case and the gap is written in the header.

## Consequences

- **New API in a 0.x release:** `httpp::cookie_jar`, `httpp::stored_cookie`, `httpp::cookie_scope`, `httpp::netscape::*`, `request::cookie_jar`.
- **Not done:** a Python binding (`Client` and `AsyncClient` take no jar yet, and `request` is the only C++ class that does), `httpp curl -j`, a jar on `httpp::client` as a session setting, `SameSite`, a public-suffix list, and the per-domain limits of RFC 6265.
- **Not verified:** the new tests have not been run, only compiled for syntax with GCC; the cookie file on Windows (line breaks and the `native()` path); how a very large `Max-Age` behaves on a platform whose `system_clock` has a coarser tick (it is clamped to 100 years).
