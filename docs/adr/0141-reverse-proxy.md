# ADR-0141: `reverse_proxy`: a streaming reverse proxy as a mountable part

Status: written, built and tested on Linux with `HTTPP_WITH_TLS=OFF` (the C++ suite: 934 tests, 29 of them new); not yet run in CI, with TLS ON, under a thread sanitizer, on Windows or on macOS

## Context

httpp could use a proxy (ADR-0067, 0068) but not be one. A server that answers `/api/*` from another process (a backend, a dev server, a second service) needed a program of its own. The pieces were
there: a server with a router, an async client engine with a connection pool. Two things in them made a straight "read the upstream, write the client" impossible without a cost:

- The server pulls a streamed body (`response::stream`) from a pool thread, one piece at a time; the client engine pushes a body (`body_sink::on_data`) from its loop thread and could not be told to wait.
  Joining them with a blocking queue would block the loop thread of the engine, which every other streamed exchange shares, whenever one client reads slowly.
- A route is a fixed pattern; there was no way to say "everything under `/api`, any method".

## Decision

- **`httpp::reverse_proxy` (`httpp/reverse_proxy.hpp`)** derives from `mountable` and is configured with chained setters (`timeout`, `connect_timeout`, `preserve_host`, `verify`, `ca_file`), like `directory`. The
  settings are copied when it is mounted.
- **The request** goes to the upstream with the same method and body, the path with the mount point cut off and the upstream's base path put in front, and the query as sent (`server_request::target`, new: the raw
  request target). Hop-by-hop headers and the names a `Connection` header lists are dropped, `Host` is the upstream's unless `preserve_host`, and `X-Forwarded-For` (client address appended),
  `X-Forwarded-Proto` and `X-Forwarded-Host` are set from what this server saw (so a `forwarded_headers` middleware in front of it is honoured). A path with a `.` or `..` segment is a 400.
- **The answer** is streamed. The head is sent as soon as the upstream's head arrives; `Content-Length` is kept when the upstream sent one, else the body is chunked. Bodies are not decoded and redirects are not
  followed. Nothing was reachable: 502; nothing answered in `timeout()`: 504.
- **Back-pressure through two small engine additions**, both usable on their own:
  - `body_sink::hold` (internal): after each read the sink may pause the exchange and resume it from any thread (`resume(true)`), or end it (`resume(false)`, `error_kind::canceled`). No timer runs while paused.
  - `response::stream_async` and `stream_length` (public) and `wire_response::next_async` (internal): a streamed body whose pieces are made by something that waits. The server calls it on the loop thread to *start*
    a piece and the producer answers from any thread; no pool thread waits. The function's destruction (response over, connection gone) is the producer's signal to stop.
  The proxy keeps one read of the upstream between the two: the engine is paused until the server asks for the next piece, so memory is one piece and a slow client slows the upstream down.
- **`server::forward(prefix, handler)`** (private, `reverse_proxy` is a friend): every method under a prefix goes to an async handler when no route matches. The prefix is matched on the path as sent, on whole
  segments; the longest wins. Routes win over it, so `/api/health` can be answered locally.
- **WebSocket (and any `Upgrade`)** is a byte pipe, not a parsed protocol. An upgrade request (`GET` with `Connection: Upgrade` and `Upgrade: ...`) is passed on with those two headers. If the upstream answers
  101, its head goes back to the client as it is through a new private `responder::upgrade` (the server's existing `tunnel`, the same one WebSocket routes use), and the two sockets are tied together:
  - Upstream side: `async_job::upgrade` (an `upgrade_sink`) makes the client engine end the exchange at the 101 and hand the connection to a `duplex`, which reads and writes the socket at the same time
    (the engine's connection class does one operation at a time) and speaks TLS through the connection's own session. Bytes that came with the head are delivered first.
  - Each side pushes to the other's thread (the server's I/O thread, the proxy engine's loop thread). When more than 1 MiB waits to go out on one side, the other side stops reading its socket until it
    is down to 256 KiB, so a slow peer slows the fast one down; a drain that happens while the pause is being set is re-checked.
  - Either side ending ends the other: what was already sent is still delivered, then the other connection is closed after its queue is flushed (3 s of lingering at most).
  Frames are never parsed, so `permessage-deflate`, sub-protocols and non-WebSocket upgrades pass. An answer other than 101 is an ordinary answer.
- The proxy has an **engine of its own** (not the shared client engine): the server's hooks may run on the thread that calls `responder::send`, which here is the engine's loop thread, and a slow hook must delay
  proxied requests only.

## Rejected alternatives

- **A blocking queue between `on_data` and `stream`.** It blocks the loop thread of a shared engine; one slow client would stall every other exchange on it.
- **Buffering the whole answer (`run_async`) and sending it.** A few lines, but Server-Sent Events never end and a large download needs memory of its own size.
- **A thread per proxied request.** It undoes what the async engines are for.
- **Wildcard routes (`/api/*`) in the router.** A change in the route syntax, the OpenAPI writer and the Python binding for one user; `forward` is private and does not touch them.
- **Building on `async_client`/`request::run_async`.** It would repeat what the proxy must not do (a default `User-Agent` and `Accept-Encoding`, decoding, cookies, redirects) and still needs `hold`.
- **A forward proxy.** Different problem (CONNECT tunnels, access control, SSRF); not done.

## Consequences

- `response` gains two fields and `server_request` one; Python's parity is not extended (no binding of `stream_async`, `target` or the proxy yet).
- Request bodies are not streamed: the server holds a whole request in memory (up to `max_body`), so a very large upload is held and copied once.
- An open WebSocket has no idle limit unless `idle_timeout()` sets one (default 0 = none; the proxy's `timeout()` is for the handshake). With it, the proxy engine's `duplex` keeps one timer for the whole span and a last-activity time that every read and write updates, closes the pipe when nothing moved in either direction for that long, and the usual end of a pipe follows (the other side is closed after its queue is flushed).
- A request that comes back to a proxy is refused with 508: every request is sent on with a `Via` line naming the mount (a random per-process part and a counter), and one that arrives with that name, or with more than 16 `Via` entries, is a loop. Two proxies that point at each other, or one at itself, are stopped at the second pass instead of growing a header until the server refuses it (that is how the loop first showed up, as a 431 in a test).
- A client that disconnects while the upstream is silent is noticed when the next piece arrives or the upstream's `timeout()` passes; the server does not read a connection while it writes an answer.
- `timeout()` is per step (connect, write, each read), not for the whole request, so a stream may last as long as the upstream keeps sending. The answer to a request that has not started within
  `server::async_timeout()` (60 s) is a 504 whatever `timeout()` says.
- Not verified: TLS ON (an https/wss upstream goes through the same engine as every https request and the duplex has a TLS path, but no test of the proxy uses it), a thread sanitizer run of the pipe (it is
  shared between two threads), Windows, macOS, load.

## Related

ADR-0007 (mountable parts), ADR-0026 (the server's tunnel), ADR-0051 (the body sink), ADR-0069 (`forwarded_headers`), ADR-0114 (one piece read ahead), ADR-0140.
