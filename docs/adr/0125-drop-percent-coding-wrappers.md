# ADR-0125: `httpp::encode_component` and `decode_component` are removed; percent coding is liburlparser's

Status: implemented

## Context

`src/core/url.cpp` held a hand-written copy of percent coding (`encode_component`, `decode_component`) next to liburlparser, which has
`percent_codec::encode` and `decode` and already did the decoding for `url_username` and `url_password`. The two copies agree: unreserved
characters stay, `%XX` is uppercase, a malformed `%XX` is left alone and `+` stays `+` when decoding. Making the httpp functions call
liburlparser would leave two one-line wrappers that add nothing.

## Decision

- **`encode_component` and `decode_component` are removed from the C++ API** (`include/httpp/url.hpp`, `src/core/url.cpp`). A C++ program that
  called them uses `urlparser::percent_codec::encode` and `decode`, the same results.
- **`build_query` stays.** It joins pairs, and liburlparser's `build_search_params` cannot replace it: that one follows form rules (a space is `+`,
  a narrower safe set), where `build_query` and Python's `URL.build_query` encode by RFC 3986 (`%20`). It calls `percent_codec::encode` directly.
- **Python is unchanged.** `URL.encode_component` and `URL.decode_component` stay; their declarations in `declarations.pxi` name
  `urlparser::percent_codec::encode` and `decode` instead of the httpp functions.
- **The C++ test of the two functions goes**, as it only tested liburlparser; `build_query` keeps its own test, and the Python tests still cover
  `URL.encode_component` and `URL.decode_component`.

## Rejected alternatives

- **Keeping the two as thin wrappers over liburlparser.** A public name that only forwards is one more thing to read and to keep in step.
- **Replacing `build_query` with `build_search_params`.** It would change what `%20` and `+` mean in every URL httpp builds.
