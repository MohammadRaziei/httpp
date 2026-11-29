# ADR-0118: `str_cat`, `str_cat_to` and `print` join pieces into text, with no format string

- **Status:** implemented. Built with GCC (C++17 and C++20, `-Wall -Wextra -Wpedantic -Wconversion -Wshadow`, no warning from the header) and run under ASan and UBSan on Linux: 15 tests. Clang, MSVC, macOS and Windows are not built in the development environment; the same tests run there in CI.
- **Date:** 2026-11-29
- **Decided by:** the project owner, who asked for a `print` that joins its arguments, chose the names `str_cat` and `str_cat_to`, and asked for a macro that switches `print` off.
- **Source:** `include/httpp/str_cat.hpp` (header only, part of `httpp_utils`), `tests/cpp/test_str_cat.cpp`, `tests/cpp/test_str_cat_no_print.cpp`
- **Follows:** ADR-0086 (`httpp_utils`), ADR-0011 (`sformat`, the printf style)

## Context

Building a text of several parts needs either `sformat` (a printf format string; the compiler checks the arguments) or an `std::ostringstream` (verbose, and a stream object per text). The library has no way to say "these pieces, one after the other". The CLI and the logging helpers write such code by hand.

## Decision

1. **Three functions in `httpp::`, no format string, nothing between the pieces:**
   - `str_cat(pieces...)` returns one `std::string`.
   - `str_cat_to(out, pieces...)` appends to `out` (the same `_to` meaning as `sformat_to`).
   - `print(pieces...)` joins the pieces, adds one `'\n'` and writes the whole line to `stdout` with one `fwrite`, so the lines of two threads never mix inside a line. A write error is ignored.
2. **How a piece becomes text** (fixed, so a reader does not have to guess): strings, string views, anything convertible to a `string_view` and C strings as their characters (a null `const char*` adds nothing); `char` as that character; `bool` as `true` or `false`; the other integers in decimal; `float`, `double` and `long double` as the shortest `%g` text that reads back as the same value (`1` for 1.0, no `.0`), with `nan`, `inf` and `-inf`; `nullptr` as `nullptr`; anything else that has an `operator<<` for `std::ostream` (pointers, enums, user types) as what that operator writes.
3. **What does not compile, on purpose:** a type with none of these conversions, and `wchar_t`, `char16_t`, `char32_t` and wide C strings. A number or an address must never appear by accident (`str_cat(L"w")` would reach `operator<<` and print an address).
4. **Integers** use `std::to_chars` (already used in `src/core/server.cpp`). **Floating point does not**: `std::to_chars` for floating point is not available on the oldest macOS the library targets (10.13). The text comes from `snprintf("%.*g")` with the fewest digits, from `digits10` up to `max_digits10`, that `strtod` (`strtof`, `strtold`) reads back as the same value. It follows the C locale of the process, which httpp never changes (as `sformat` does). There are no magic numbers: every buffer size is derived from `numeric_limits` plus a named constant.
5. **`HTTPP_NO_PRINT`:** define it before including the header and `print` is not declared. It is for a program that writes `using namespace httpp;` and also has its own `print` or uses `std::print` (C++23): with both visible, `print(some_std_string)` is ambiguous (ADL finds `std::print`). The rest of the header stays. `tests/cpp/test_str_cat_no_print.cpp` is the proof: it compiles only because the macro is defined (without it the call is ambiguous; checked by hand).
6. **Location:** `httpp_utils`, next to `sformat`, not `httpp_core`.
7. **The umbrella header** `httpp.h` includes `httpp/str_cat.hpp`, so the C++ examples (which include only `<httpp.h>`) use `httpp::print` instead of `std::cout` with no extra include. `HTTPP_NO_PRINT` set before `<httpp.h>` still works (`test_str_cat_no_print.cpp` includes the umbrella). One example keeps `std::cerr` (`download/cpp/verified.cpp`): `print` writes to `stdout` only.
8. **Python:** no binding. `str()` and `print()` are the counterpart (an intentional exception to the dual-API rule, like logging).

## Rejected alternatives

- **`std::format` style (`{}`).** Another job: it needs a format language and, before C++20, a vendored library ({fmt}); the owner wanted plain joining. `sformat` stays the formatted style.
- **`sprint` / `concat` / `strcat` as names.** `sprint` reads as `sprintf`, which takes a format; plain `strcat` is a C function (`<cstring>`) that changes its first argument, and can be a macro on some SDKs. `str_cat` has the meaning of Abseil's `StrCat` and no clash.
- **A separator (Python's space).** Joining with nothing is what `str_cat` means and what the owner asked for; a separator would be a separate function.
- **`std::to_chars` for floating point.** Not available on macOS 10.13 (see 4).
- **`print` writing piece by piece.** Two threads would mix inside a line; one `fwrite` of the finished line does not.

## Consequences

- A third way to build a text next to `sformat` (printf, compiler-checked) and `HTTPP_LOG(...) <<` (streams). `str_cat` is for joining parts without a format; `sformat` is for widths, precision and padding.
- Floating point has no `.0` and no fixed decimals: `str_cat(1.0)` is `1`. Use `sformat("%.2f", v)` when the shape matters.
- Each piece is converted by value rules, so `str_cat` of a user type costs one `ostringstream` (only that type pays it).
- **Not verified:** Clang, MSVC, macOS and Windows builds; `print` on the Windows console (the bytes are written as they are, UTF-8, and the console shows them right only with a UTF-8 code page); `print` itself on stdout (the tests use the same code on a temporary file); `-Wfloat-equal`.

## Related

ADR-0086, ADR-0011.
