# ADR-0133: `trace_step::sending` carries the request head, and `httpp curl -v` prints it

Status: written, not compiled and not run (see Consequences)

## Context

`httpp curl -v` printed the request from the command's own data: the method, the path and the headers given with `-H`. The headers the library adds when it writes the request (`Host`, `Accept`, `Accept-Encoding`,
`Content-Length`, `Connection`, the `Proxy-Authorization` of a proxy, an `Authorization` from `-u`) were not shown, and the docs said so ("`-v` shows the headers you gave, not the ones the client adds itself"). A debugging
view that leaves out part of what was sent is a weak one, and the only way to fix it inside the command was to copy the library's rules there, where they would drift from it.

## Decision

- **The library reports what it wrote.** `trace_step::sending` (ADR-0122) had an empty detail. Its detail is now the head of the request: the request line and the headers, ending with the empty line, as they go out
  (`request_head()` in `async_http.cpp`, taken from the same string that is written). Never the body. It comes again for a retry or a redirect, as before.
- **The command prints it.** `print_request_head` in `curl_command.cpp` writes it as `> ` lines and a bare `>`; only the first hop is shown, as before. `show_request`, the path and the `plan.sent` loop are gone.
- **The login is not shown.** `Authorization` and `Proxy-Authorization` print as `Name: Scheme [redacted]`. The command already kept the proxy login out of `* Uses proxy ...`, and a `-v` log is the text that gets pasted into a bug
  report. This also covers a header given with `-H "Authorization: ..."`, which was printed in full before. Cookies are shown, as curl shows them.
- **The library does not redact.** The detail is for the caller's own process and says so in `client.hpp` (it can hold credentials: log it with care). What to hide is the caller's decision.

## Rejected alternatives

- **Copying the library's header rules into `httpp curl`** (ADR-0132 rejected this): two places to keep equal.
- **A new callback for the request head.** `on_trace` already has a step at the right moment; a second hook would split one idea in two.
- **Redacting in the library.** It would make the trace unusable for the caller that wants the real bytes, for example in a test.
- **Showing the body.** It can be large or binary, and `-d` and `-T` are known to the user.

## Consequences

- **Not verified:** written without a build or a run. `tests/python/test_cli.py` (`test_curl_v_shows_the_request_as_it_was_written_and_hides_the_login`) and `tests/cpp/test_async_https.cpp` (the `sending` detail is a head that ends
  with the empty line and has `Host`) have the checks.
- The lines of `-v` change: they now include `Host`, `Accept`, `Accept-Encoding` and `Content-Length`, and an `Authorization` given with `-H` is redacted. It is listed under **Changed**.
- Anyone who used `on_trace` and relied on `sending` having an empty detail (nothing in this repository does) now gets the head.

## Related

ADR-0122 (`on_trace`), ADR-0132 (the status line of `httpp curl`).
