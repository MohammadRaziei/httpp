# ADR-0136: `server::get_const` and `Server.get_const`: a GET route whose answer is kept in C++

Status: written, partly verified (see Consequences)

## Context

`docs/Architecture.md` (principle 2) listed the constant response as "simple and valuable" and not built. A health check, a version or a `robots.txt` returns the same bytes for ever, yet in the Python package every such
request took the GIL, called a Python function and went back. Static files and the middleware were already answered in C++ without Python.

## Decision

- **C++: `server::get_const(path, body, content_type = "text/plain; charset=utf-8", status = 200)`**, a shorthand for a GET route that fills the response from three fixed values. The body lives in a `shared_ptr` that the
  route's handler shares, so copying the route does not copy the body. A status outside 100..599 or a content type with a control character throws `std::invalid_argument` (a header cannot be injected through it).
  It is an ordinary route of the server (path rules, `{name}` segments, hooks and middleware all apply), not a new kind of dispatch.
- **Python: `Server.get_const(path, body, *, content_type=None, status_code=200, **meta)`.** `body` is a `str` (UTF-8, `text/plain; charset=utf-8`) or `bytes` (`application/octet-stream`). The route is registered in
  C++ (`_add_const_route`), so no Python function runs and the GIL is not taken.
- **It is still a route of the document.** The Python side adds a `Route` with a stand-in function (never called) so `/openapi.json` and `/docs` list it with its `summary`, `tags`, `deprecated`, `include_in_schema`,
  `security` and its `status_code` as for any route. `response_model` is refused: nothing is built or validated.
- **No path parameters in Python.** A constant answer cannot depend on them, so `{name}` is a `ValueError`. C++ lets the router parse them and ignores them.
- **C++ is registered first.** If it refuses (a status, a content type), nothing is added to the document.

## Rejected alternatives

- **An `io_handler`** (answers on the I/O thread, no worker hop). Faster again, but it must never block and changes the thread the answer is made on; the plain route is already free of Python, and the step can be taken
  later without changing the API.
- **A precomputed full response (head and body as one buffer).** It would skip the header assembly, at the price of a second path through the engine; not worth it before a measurement says so.
- **`get_const` as a decorator** (`@app.get_const(...)` on a function that returns the value). The point is that no function exists; a call with the value says that.
- **Other methods.** A constant answer to a POST is rare; `route("POST", ...)` with a C++ lambda covers it.

## Consequences

- C++ and Python tests (`get_const_*` in `tests/cpp/test_server.cpp`, `tests/python/test_get_const.py`). The C++ was only compiled (syntax) and the Cython module transpiled; the first full run is CI.
- Nothing is measured yet. The expectation, from how static files behave, is that such a route costs about what a file does; a benchmark in `benchmarks/` would settle it.

## Related

ADR-0037 (middleware), ADR-0081 (server handles).
