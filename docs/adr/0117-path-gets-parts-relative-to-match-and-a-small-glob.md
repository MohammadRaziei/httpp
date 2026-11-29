# ADR-0117: `path` gets `parts`, `relative_to`, `match` and a small, non-recursive `glob`

- **Status:** implemented in `include/httpp/path.hpp` and `src/utils/path.cpp`, with 7 tests in `tests/cpp/test_path.cpp`; built and passed on Linux. The Windows branch (ASCII case folding in `match`) is plain text code, not built or run in the development environment; it runs in CI.
- **Date:** 2026-11-29
- **Decided by:** the project owner, after the question of what `path` still lacks next to `pathlib` and `std::filesystem`.
- **Follows:** ADR-0054 (the pathlib-shaped `path`)

## Context

`path` is httpp's own pathlib-shaped path (it needs no `<filesystem>`, which macOS 10.13 does not have). Its header listed what it does not cover: iterating the parts, `relative_to`, `glob`, permissions and copying. A C++ caller who needs a relative name for a zip entry or a file listing, or all the `*.txt` of a folder, had to write that text work again each time.

## Decision

Added, with the semantics of `pathlib`:

- `parts()`: `"/a/b"` gives `"/"`, `"a"`, `"b"`; `"C:/a"` gives `"C:/"`, `"a"`; `""` and `"."` give none.
- `relative_to(root)`: text only, whole parts (`"/data2"` is not inside `"/data"`). Equal paths give `"."`. Not inside gives an empty path, where pathlib raises `ValueError`: nothing in this class throws, and `is_relative_to()` already tells beforehand.
- `match(pattern)`: text only. A relative pattern is matched against the last parts, an absolute one against the whole path. A part fits with `*` (any run, never `/`) and `?` (one UTF-8 character, not one byte); everything else is literal. Windows folds the case of ASCII letters, as its file system does; elsewhere the case counts.
- `glob(pattern)`: the entries that fit, sorted. Several parts are allowed (`"*/readme.txt"`); each is matched like `match()`; a part without `*` and `?` is looked up with `exists()` or `is_dir()` and the folder is not listed for it; a part that is not the last must be a directory; a hidden name fits `*` (pathlib, not a shell). Nothing is recursive, so there is no link loop to guard against: the depth is the number of parts of the pattern.

A pattern with `**`, an absolute pattern and an empty pattern match nothing. An unreadable folder contributes nothing.

## Not added, on purpose

- **`rglob` and `**`**: a recursive walk meets symbolic links and Windows junctions that point back up. That needs a rule for links and a depth limit, and nobody needs it yet.
- **Character classes (`[abc]`)**: no need so far; `*` and `?` cover the listing of a folder. A pattern with `[` treats it as a literal.
- **`copy`**: `CopyFileW` and a read-write loop differ in permissions, overwriting and a half-written target. httpp itself never copies (a download renames its part file), so a public `copy` would be a promise without a user.
- **Permissions (`chmod`, mode bits)**: Windows has no real mode bits, so the call would do nothing there or lie. `is_executable()` stays as it is.

They can be added later, each with its own tests and decision.

## Consequences

- Python is not affected: the Python layer takes `pathlib.Path` and has all of this already.
- The order of `glob` results is sorted by text, not the order of the file system, so a test or a caller can rely on it. `iterdir()` stays unordered.
- `match` and `glob` agree by construction: `glob` uses the same part matcher.
