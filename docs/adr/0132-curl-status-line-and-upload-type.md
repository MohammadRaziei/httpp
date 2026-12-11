# ADR-0132: `httpp curl`: the status line has the standard reason phrase, and `-T` sends no form type

Status: written, not compiled and not run (see Consequences)

## Context

Comparing `httpp curl` with curl 8.5.0 on the same requests (the same echo server, 13 request shapes: `-d`, `-G`, `-H`, `-A`, `-e`, `-u`, `-b`, `-r`, `-L`, `-F`, `-T`, cookie jars) found two differences that are
defects, not choices:

1. `-i`, `-D` and `-v` printed `HTTP/1.1 200`. The server sent `HTTP/1.1 200 OK`, and curl shows it. A script that looks for `200 OK` found nothing. The cause was that the client's response does not keep the
   reason phrase, and `curl_command.cpp` printed what it had.
2. `-T FILE` sent `Content-Type: application/x-www-form-urlencoded`. curl sends no type for `-T`. A server that parses form bodies then read the file as fields (the httpp Python server put the file's text into
   `request.query`). The code said it "always sent the urlencoded default and keeps doing so": a leftover from when the body went through `data()`.

## Decision

- **Status line**: `status_line(status)` in `curl_command.cpp` writes `HTTP/1.1 <status> <phrase>`, the phrase from `detail::known_reason` (`src/core/internal/http_reason.hpp`), the table the httpp server writes its own status
  lines with. A code without a standard phrase gets none (`HTTP/1.1 299`, no trailing space). It is used by `head_text` (`-i`, `-I`, `-D`) and by the `<` line of `-v`.
  This is the standard phrase, not necessarily the one the server sent. Keeping the sent phrase would mean storing it in `httpp::response` and filling it from the parser, a change to the client's public type for a
  piece of text that HTTP/1.1 clients are told to ignore; if it is ever wanted, the one function changes.
- **`-T`**: no `content_type()` of its own. The library already takes the type of a `body_file()` from the file name, and `-H "Content-Type: ..."` (set earlier on the request) overrules it.

## Rejected alternatives

- **Storing the server's reason phrase in `httpp::response`.** See above: a public type changes for a cosmetic gain.
- **Showing `Host:` and `Accept:` in `-v`.** They are added inside the library, not by the command; printing them would mean copying the library's rules into the command, and a line that is shown but not what was sent
  is worse than a missing one.
- **`Accept-Encoding: identity` (curl sends none) and `%20` for a space in `--data-urlencode` (curl 8.5.0 sends `+`).** Both are valid on the wire and change nothing for a server; not worth a difference in the library.

## Consequences

- **Not verified:** written without a build or a run. `tests/python/test_cli.py` has the checks: the first line of `-i` is `HTTP/1.1 200 OK` and `HTTP/1.1 404 Not Found`, `-v` shows `< HTTP/1.1 200 OK`, `-T` does not send the form
  type and `-H` still decides it. Three older assertions that expected the bare `HTTP/1.1 200` were changed.
- A script that parsed the old line `HTTP/1.1 200` exactly (and not the number) sees `HTTP/1.1 200 OK` now. It is listed under **Changed**.

## Related

ADR-0041 (the command line), ADR-0113 (streamed bodies and multipart, `body_file`).
