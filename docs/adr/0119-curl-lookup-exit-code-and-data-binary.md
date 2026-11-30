# ADR-0119: `httpp curl` closes two curl gaps: a failed lookup exits 6 (`error_kind::resolve`), and `--data-binary`

- **Status:** implemented, not built or run where it was written (only compiled with `-fsyntax-only`); the tests below are written and CI is the check
- **Date:** 2026-11-30
- **Decided by:** the project owner, who agreed to close the gaps found when `httpp curl` was compared with curl: exit code 7 for an unknown host (curl: 6) and the missing `--data-binary`
- **Source:** `include/httpp/client.hpp`, `src/core/async_http.cpp`, `src/core/http_exchange.cpp`, `src/cli/httpp_cli.cpp`, `docs/site/docs/client/curl-command.mdx`; tests in `tests/cpp/test_async_http.cpp`, `tests/python/test_client.py`, `tests/python/test_cli.py`
- **Follows:** the exit codes of `httpp curl` (the curl guide), ADR-0097 (retry in the library)

## Context

The README says `httpp curl` "uses curl's exit codes", and a script may test `$? -eq 6` to tell a lookup that failed from a connect that failed. The engine already knew the difference (its message says "cannot resolve host"), but it filed a failed lookup under `error_kind::connection`, so the command exited 7. The guide said so ("A failed lookup is reported here too"), and a code comment next to the exit-code table did too, but a documented gap is still a gap. Separately, `--data-binary` was on the list of missing flags; it is the flag people use to send a file with its line breaks, which `-d @file` removes.

## Decision

1. **A new `error_kind::resolve`, name `"resolve"`,** placed right after `connection`. The numbers of the kinds after it move by one; nothing stores them (Python and the logs use `error_name()`).
2. **The engine reports it for every failed lookup:** the target host, and the target of a SOCKS5 connect that resolves it locally. The lookup of a proxy's own host name is also `resolve`; curl exits 5 for that case, and telling the two apart would need a second kind, which is not done.
3. **`retry_connrefused` does not cover `resolve`.** curl's `--retry-connrefused` does not cover a failed lookup either. Before this change a failed lookup was retried by it, because it was `connection`.
4. **`httpp curl`:** the line says "host lookup failed" and the exit code is 6.
5. **Python:** `Response.error` is `"resolve"`; there is no new exception class, so `raise_for_status()` raises `RequestError` as it does for `connection`.
6. **`--data-binary TEXT`:** the same as `-d`, except that `@file` and `@-` are sent exactly as they are, line breaks included. All `-d` and `--data-binary` pieces are joined with `&` **in the order they stand on the command line**, as curl does. CLI11 keeps one list per option, so the order is read back from `parse_order()` in a `parse_complete_callback`; if it is ever missing the pieces are joined with all `-d` first. `-T`, `--json` and `-F` refuse it, as they refuse `-d`.

## Rejected alternatives

- **Keep `connection` and let the command tell the cases apart by the message text.** It would parse English text that the library may reword.
- **A second field on `response` (a `lookup_failed` flag).** Two ways to say one thing; `error` is where callers already look.
- **Retry `resolve` too under `retry_connrefused`.** The name says "refused", and curl does not.
- **Join `--data-binary` after all the `-d` pieces.** It gives another body than curl when the two are mixed.
- **`-b` in the same step.** Cookies need a jar file format and the `-b name=value` against `-b file` rule; it stays in the list of missing flags.

## Consequences

- **A change in a 0.x API:** C++ code that tests `error == error_kind::connection` for an unknown host, and Python code that tests `r.error == "connection"` for one, must also accept `resolve`. It is listed under Changed in the CHANGELOG.
- A failed lookup is no longer retried by `retry_connrefused` (see 3).
- **Not verified:** the new tests have not been run, only compiled for syntax with GCC; the mapping of every resolver error (including a temporary failure) to `resolve` on Windows and macOS; `--data-binary @-` on a Windows console, where a text-mode pipe may change line breaks. A computer with no DNS at all may time out before the lookup answers, so the tests accept a timeout (exit 28) as well.
