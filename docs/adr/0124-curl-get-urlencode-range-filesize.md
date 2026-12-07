# ADR-0124: `httpp curl` -G, --data-urlencode, -r, --max-filesize, --url, -N

Status: implemented

## Context

A comparison of `httpp curl --help` with curl 8.5 listed what scripts reach for and the command did not take. This ADR covers the part that
needs nothing from the library: the options are either a different way to build the request or a check on what comes back. The options that
need a new library class (TLS, redirects, connection, authentication, timings) are decided separately.

## Decision

- **`-G/--get`** moves the data of `-d`, `--data-binary` and `--data-urlencode` into the URL's query string and sends the request without a
  body (joined to the query the URL already has with liburlparser's `append_query`; the fragment stays at the end, where no server reads it). The method stays GET, or HEAD with `-I`; `-X` still wins.
- **`--data-urlencode`** takes curl's five forms (`content`, `=content`, `name=content`, `@file`, `name@file`): the first `=` decides, only without
  one the first `@` does; the content (a whole file, line breaks included) is percent-encoded with liburlparser's `percent_codec::encode`, the name is used as
  given. It is joined with the other data in the order of the command line, so `data_order` holds a `data_kind` (text, binary, urlencoded) instead
  of a `bool`. Like `-d`, it cannot go with `-T`, `--json` or `-F`.
- **`-r/--range`** is `Range: bytes=<value>` added the way `-A` and `-e` are: an explicit `-H "Range: ..."` wins.
- **`--max-filesize`** (`K`, `M`, `G` count 1024) fails with exit code 63. An announced `Content-Length` over the limit is refused in `on_head`,
  before anything is written, as curl does; a body that is too long is cut off while it goes to stdout. A body the library writes into a file
  (`save_to`) is only checked against the announced size: the library has no per-piece hook there and the command does not add one for this.
- **`--url`** is an option form of the URL argument; those URLs are fetched after the ones given as arguments.
- **`-N/--no-buffer`** is accepted and does nothing: the body is already written and flushed as it arrives.

## Rejected alternatives

- **Wiring `--compressed` to `auto_compression(true)` in this step.** It is not just wiring: `httpp curl` always streams the body (`on_body` or
  `save_to`), and a streaming request asks for `Accept-Encoding: identity` and gets the bytes undecoded (ADR-0051, ADR-0077). A real
  `--compressed` needs a decoder that works on pieces, which is a library change of its own.
- **A class or a file of its own for `--data-urlencode`.** Reading one argument is a dozen lines used in one place, next to `read_whole`, which it
  needs; a header for it was a wrapper with nothing to wrap.
- **A `url_with_query` helper in httpp.** Extending a URL's query is not an HTTP matter and url has no setters, so it is liburlparser's
  `append_query` (liburlparser 2.4.0). `resolve(url, "?...")` replaced the query and dropped the fragment, and splitting at `?` and `#` by hand
  in the CLI would have been a second copy of what the URL library knows.
- **A hook in the library for `--max-filesize` on files.** It would add a callback to `save_to` for one rarely combined pair of options.
