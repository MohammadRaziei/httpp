#pragma once

// str_cat, str_cat_to and print (ADR-0118): the pieces are turned into text and joined, with no format string.
//
//     std::string s = httpp::str_cat("took ", ms, " ms, ok=", ok);   // "took 12 ms, ok=true"
//     httpp::str_cat_to(s, " (", ratio, ")");                        // appends to s, like sformat_to
//     httpp::print("listening on ", host, ':', port);                // stdout, then one newline
//
// Header only; it needs nothing but the standard library. Nothing is put between the pieces.
//
// How a piece becomes text:
//   std::string, std::string_view, anything convertible to a string_view, and a C string   the characters (a null `const char*` adds nothing)
//   char                         that one character
//   bool                         `true` or `false`
//   other integers               decimal, with a `-` when negative
//   float, double, long double   the shortest `%g` text that reads back as the same value (`1` for 1.0, `0.1` for 0.1), `nan`, `inf`, `-inf`
//   nullptr                      `nullptr`
//   anything else with an `operator<<` for std::ostream (pointers, enums, user types)   what that operator writes
// A type that none of these covers does not compile (it is never printed as a number or an address by accident). The wide character types
// (wchar_t, char16_t, char32_t) and wide C strings are refused too: they are not text in this library.
//
// Define HTTPP_NO_PRINT before including this header to leave `print` out. Do that in a program that says `using namespace httpp;` and also
// has its own `print` or uses `std::print` (C++23): with both visible, a call such as print(some_std_string) is ambiguous.

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace httpp {
namespace detail {

template <class T>
inline constexpr bool str_cat_unsupported_v = false;

template <class T>
inline constexpr bool is_c_string_v = std::is_same_v<std::decay_t<T>, char*> || std::is_same_v<std::decay_t<T>, const char*>;

template <class T>
inline constexpr bool is_wide_char_v = std::is_same_v<T, wchar_t> || std::is_same_v<T, char16_t> || std::is_same_v<T, char32_t>;

// A wide C string (`L"text"`) would otherwise reach operator<< and be written as an address.
template <class T>
inline constexpr bool is_wide_c_string_v = std::is_pointer_v<std::decay_t<T>> && is_wide_char_v<std::remove_cv_t<std::remove_pointer_t<std::decay_t<T>>>>;

template <class T, class = void>
struct is_streamable : std::false_type {};
template <class T>
struct is_streamable<T, std::void_t<decltype(std::declval<std::ostream&>() << std::declval<const T&>())>> : std::true_type {};

// ---- integers ----
// to_chars writes at most digits10 + 1 digits, and one more place is needed for the sign.
inline constexpr std::size_t integer_extra_places = 2;

template <class T>
void append_integer(std::string& out, T value) {
    char buf[std::numeric_limits<T>::digits10 + integer_extra_places];
    const auto res = std::to_chars(buf, buf + sizeof buf, value);
    out.append(buf, res.ptr);
}

// ---- floating point ----
// std::to_chars for floating point is not available on the oldest macOS this library targets (ADR-0118), so the text comes from snprintf:
// the fewest digits, from digits10 up to max_digits10, that strto* reads back as the same value. It follows the C locale of the process,
// which httpp never changes (like sformat).
inline int format_float(char* buf, std::size_t size, int digits, float v) { return std::snprintf(buf, size, "%.*g", digits, static_cast<double>(v)); }
inline int format_float(char* buf, std::size_t size, int digits, double v) { return std::snprintf(buf, size, "%.*g", digits, v); }
inline int format_float(char* buf, std::size_t size, int digits, long double v) { return std::snprintf(buf, size, "%.*Lg", digits, v); }
inline void read_float(const char* text, float& v) { v = std::strtof(text, nullptr); }
inline void read_float(const char* text, double& v) { v = std::strtod(text, nullptr); }
inline void read_float(const char* text, long double& v) { v = std::strtold(text, nullptr); }

// Longest text: sign, max_digits10 digits, the point, `e`, the exponent sign, up to four exponent digits, the terminator and one spare.
inline constexpr std::size_t float_extra_places = 10;

template <class F>
void append_floating(std::string& out, F value) {
    if (std::isnan(value)) { out.append("nan"); return; }
    if (std::isinf(value)) { out.append(value < 0 ? "-inf" : "inf"); return; }
    char buf[std::numeric_limits<F>::max_digits10 + float_extra_places];
    for (int digits = std::numeric_limits<F>::digits10;; ++digits) {
        const int n = format_float(buf, sizeof buf, digits, value);
        if (n < 0) return;  // an encoding error cannot happen for %g; nothing is appended rather than garbage
        F back{};
        read_float(buf, back);
        if (back == value || digits >= std::numeric_limits<F>::max_digits10) {
            out.append(buf, static_cast<std::size_t>(n));
            return;
        }
    }
}

// ---- one piece ----
template <class T>
void append_piece(std::string& out, const T& value) {
    if constexpr (std::is_null_pointer_v<T>) {
        out.append("nullptr");
    } else if constexpr (std::is_same_v<T, bool>) {
        out.append(value ? "true" : "false");
    } else if constexpr (std::is_same_v<T, char>) {
        out.push_back(value);
    } else if constexpr (is_wide_char_v<T>) {
        static_assert(str_cat_unsupported_v<T>, "str_cat: wchar_t, char16_t and char32_t are not text here; convert to a UTF-8 std::string first");
    } else if constexpr (is_wide_c_string_v<T>) {
        static_assert(str_cat_unsupported_v<T>, "str_cat: a wide string is not text here; convert it to a UTF-8 std::string first");
    } else if constexpr (std::is_integral_v<T>) {
        append_integer(out, value);
    } else if constexpr (std::is_floating_point_v<T>) {
        append_floating(out, value);
    } else if constexpr (is_c_string_v<T>) {
        const char* s = value;
        if (s != nullptr) out.append(s);
    } else if constexpr (std::is_convertible_v<const T&, std::string_view>) {
        out.append(std::string_view(value));
    } else if constexpr (is_streamable<T>::value) {
        std::ostringstream os;
        os << value;
        out.append(os.str());
    } else {
        static_assert(str_cat_unsupported_v<T>, "str_cat: no conversion to text for this type; give it an operator<< for std::ostream, or convert it first");
    }
}

// What the pieces certainly need, so str_cat and print can grow the string once. Only text pieces are counted; the others are 0 (unknown).
template <class T>
std::size_t size_hint(const T& value) {
    if constexpr (is_c_string_v<T>) {
        const char* s = value;
        return s != nullptr ? std::char_traits<char>::length(s) : 0;
    } else if constexpr (std::is_convertible_v<const T&, std::string_view> && !std::is_null_pointer_v<T>) {
        return std::string_view(value).size();
    } else {
        return 0;
    }
}

template <class... Ts>
void print_to(std::FILE* file, const Ts&... parts) {
    std::string line;
    line.reserve((std::size_t(1) + ... + size_hint(parts)));
    (append_piece(line, parts), ...);
    line.push_back('\n');
    std::fwrite(line.data(), 1, line.size(), file);  // one call: the lines of two threads never mix inside a line
}

}  // namespace detail

// Appends the pieces to `out`.
template <class... Ts>
void str_cat_to(std::string& out, const Ts&... parts) {
    (detail::append_piece(out, parts), ...);
}

// The pieces joined into one new string.
template <class... Ts>
std::string str_cat(const Ts&... parts) {
    std::string out;
    out.reserve((std::size_t(0) + ... + detail::size_hint(parts)));
    str_cat_to(out, parts...);
    return out;
}

#ifndef HTTPP_NO_PRINT
// The pieces joined, then one newline, written to stdout with a single fwrite. A write error is ignored. On Windows the bytes go to the
// console as they are (UTF-8); the console shows them right only when its code page is UTF-8 (not verified, ADR-0118).
template <class... Ts>
void print(const Ts&... parts) {
    detail::print_to(stdout, parts...);
}
#endif

}  // namespace httpp
