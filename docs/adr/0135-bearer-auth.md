# ADR-0135: `httpp::bearer_auth` and `BearerAuthMiddleware`: static-token authentication in C++

Status: written, partly verified (see Consequences)

## Context

`docs/Architecture.md` (principle 2, "wake Python as little as possible") listed "static-token auth" as a goal. HTTP Basic (`httpp::basic_auth`, ADR-0037) was built, and a token gate was not: an API server that is meant to
replace a FastAPI one is protected with an API key or a bearer token far more often than with a user name and a password, and checking it in Python costs a Python call for every request, refused ones included.

## Decision

- **`httpp::bearer_auth`** in `httpp/middleware.hpp`, next to `basic_auth` and with the same shape and rules: `realm`, `tokens`, `path_prefix`, `verifier`, `install(server&)`; setters validate and throw
  `std::invalid_argument`; no tokens and no verifier throws at `install`. `path_prefix` means the same ("/admin" covers "/admin" and "/admin/x", not "/administrator").
- **RFC 6750.** The scheme is `Bearer`, in any case, with blanks around; the token is what the RFC allows after it (letters, digits, `- . _ ~ + /`, `=` only at the end). A configured token that could never be sent
  (empty, a blank, `:`) is refused when it is set. A request without a header, with another scheme or with a token that is not in the list gets **401** and `WWW-Authenticate: Bearer realm="..."`; when a token was
  sent the challenge also says `error="invalid_token"`, as the RFC asks.
- **Constant time.** Every configured token is compared with the one that came in, with the comparison `basic_auth` uses (the time depends on the longer length, not on where they differ), and the result is
  combined without an early exit, so the time does not tell how close a guess was.
- **`verifier(fn)`** takes over the check: `fn(token) -> bool` for a database, a hash or an expiry. With tokens and a verifier a request passes when either accepts it. A throwing verifier is a 500 and never lets the
  request in; a request without a token does not ask it. As in `basic_auth`, it runs on a server thread and must be thread-safe and constant time itself.
- **Python: `BearerAuthMiddleware(tokens, realm="Restricted", path_prefix="/")`**, installed with `app.add_middleware`, through `Server._add_bearer_auth` like the others. It has **no verifier**: the Python callback of
  `basic_auth` needs a trampoline that takes the GIL for every request, which is what this feature exists to avoid; a token that is checked against a store belongs in a `before_request` hook or a dependency. The C++ class has it.

## Rejected alternatives

- **Reading a JWT.** Signatures, algorithms, expiry and key rotation are a library's job (and a source of well-known mistakes); `verifier` is where one plugs in.
- **Hashed tokens in the list.** The list is for a few fixed tokens of a small tool; a store with hashes is a `verifier`.
- **`Authorization: Bearer` in `basic_auth`.** Two schemes with two challenges in one class would blur what each setter means; a second class keeps the rules plain.
- **A Python `verifier` now.** See above; it can be added with a GIL-aware trampoline when someone needs it.

## Consequences

- Written with C++ and Python tests (`httpp_bearer_auth` in `tests/cpp/test_server_middleware.cpp`, `test_bearer_auth_*` in `tests/python/test_auth_rate_limit.py`). The header parser was run standalone against the cases of the tests;
  the middleware and the bindings were only compiled (syntax), the Cython module was transpiled. The first full run is CI.
- Credentials are in memory in clear text and travel in clear text, as with Basic: the header says to use TLS.
- It is listed in the changelog under **Added**.

## Related

ADR-0037 (middleware through `use`), ADR-0040 (server TLS).
