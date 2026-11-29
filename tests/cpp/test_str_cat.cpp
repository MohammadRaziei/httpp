// str_cat, str_cat_to and print (ADR-0118): pieces turned into text and joined, no format string.
#include "utest/utest.h"
#include "httpp/str_cat.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <sstream>
#include <string>
#include <string_view>

namespace {

// The result is kept in a named string: ASSERT_STREQ must not see a c_str() of a temporary.
#define CHECK_CAT(expected, ...)                                  \
    do {                                                          \
        const std::string got = httpp::str_cat(__VA_ARGS__);      \
        ASSERT_STREQ(expected, got.c_str());                      \
    } while (0)

struct point {
    int x, y;
};
std::ostream& operator<<(std::ostream& os, const point& p) { return os << '(' << p.x << ',' << p.y << ')'; }

enum plain_enum { first_value = 7 };

}  // namespace

UTEST(str_cat, text_pieces_are_joined_with_nothing_between_them) {
    const std::string s = "b";
    const std::string_view v = "c";
    const char* c_string = "e";
    char buffer[] = "f";
    CHECK_CAT("abcdef", "a", s, v, 'd', c_string, buffer);
}

UTEST(str_cat, no_pieces_give_an_empty_string) {
    ASSERT_TRUE(httpp::str_cat().empty());
}

UTEST(str_cat, a_null_c_string_adds_nothing) {
    const char* none = nullptr;
    CHECK_CAT("ab", "a", none, "b");
}

UTEST(str_cat, a_text_longer_than_any_internal_buffer_is_kept_whole) {
    constexpr std::size_t long_text_size = 100000;
    const std::string big(long_text_size, 'z');
    const std::string got = httpp::str_cat("<", big, ">");
    ASSERT_EQ(long_text_size + 2, got.size());
    ASSERT_TRUE(got.front() == '<' && got.back() == '>' && got.find_first_not_of('z', 1) == got.size() - 1);
}

UTEST(str_cat, integers_are_decimal_with_a_sign_when_negative) {
    CHECK_CAT("0", 0);
    CHECK_CAT("-1", -1);
    CHECK_CAT("42", 42u);
    CHECK_CAT("-32768", std::numeric_limits<std::int16_t>::min());
    CHECK_CAT("2147483647", std::numeric_limits<std::int32_t>::max());
    CHECK_CAT("-9223372036854775808", std::numeric_limits<std::int64_t>::min());
    CHECK_CAT("18446744073709551615", std::numeric_limits<std::uint64_t>::max());
    CHECK_CAT("65", static_cast<unsigned char>(65));  // a number, not a letter: only `char` is a character
    CHECK_CAT("-5", static_cast<signed char>(-5));
    CHECK_CAT("3", std::size_t(3));
}

UTEST(str_cat, bool_is_true_or_false) {
    CHECK_CAT("true/false", true, '/', false);
}

UTEST(str_cat, floating_point_is_the_shortest_text_that_reads_back_the_same) {
    CHECK_CAT("1", 1.0);
    CHECK_CAT("0.1", 0.1);
    CHECK_CAT("0.5", 0.5);
    CHECK_CAT("-2.25", -2.25);
    CHECK_CAT("123456789.125", 123456789.125);
    CHECK_CAT("0.30000000000000004", 0.1 + 0.2);  // needs 17 digits, and gets exactly them
    CHECK_CAT("0.1", 0.1f);
    CHECK_CAT("0.1", 0.1L);
    CHECK_CAT("1e+21", 1e21);
    CHECK_CAT("-0", -0.0);
    CHECK_CAT("1.7976931348623157e+308", std::numeric_limits<double>::max());
}

UTEST(str_cat, not_a_number_and_infinity_have_fixed_spellings) {
    CHECK_CAT("nan", std::numeric_limits<double>::quiet_NaN());
    CHECK_CAT("nan", -std::numeric_limits<float>::quiet_NaN());
    CHECK_CAT("inf", std::numeric_limits<double>::infinity());
    CHECK_CAT("-inf", -std::numeric_limits<long double>::infinity());
}

UTEST(str_cat, every_floating_point_text_reads_back_as_the_same_value) {
    constexpr int sample_count = 2000;
    constexpr std::uint64_t seed = 20261129;
    std::mt19937_64 gen(seed);
    for (int i = 0; i < sample_count; ++i) {
        const std::uint64_t bits = gen();
        double d;
        static_assert(sizeof d == sizeof bits, "a double is as wide as its bit pattern");
        std::memcpy(&d, &bits, sizeof d);
        if (d != d || d == std::numeric_limits<double>::infinity() || d == -std::numeric_limits<double>::infinity()) continue;
        const std::string got = httpp::str_cat(d);
        ASSERT_TRUE(std::strtod(got.c_str(), nullptr) == d);
        const float f = static_cast<float>(d);
        if (f != f || f == std::numeric_limits<float>::infinity() || f == -std::numeric_limits<float>::infinity()) continue;
        const std::string got_f = httpp::str_cat(f);
        ASSERT_TRUE(std::strtof(got_f.c_str(), nullptr) == f);
    }
}

UTEST(str_cat, nullptr_is_spelled_out) {
    CHECK_CAT("p=nullptr", "p=", nullptr);
}

UTEST(str_cat, a_type_with_an_ostream_operator_uses_it) {
    CHECK_CAT("at (1,2)", "at ", point{1, 2});
    CHECK_CAT("7", first_value);
}

UTEST(str_cat, str_cat_to_appends_and_keeps_what_was_there) {
    std::string s = "x=";
    httpp::str_cat_to(s, 1, ';', "y=", 2.5);
    ASSERT_STREQ("x=1;y=2.5", s.c_str());
    httpp::str_cat_to(s);
    ASSERT_STREQ("x=1;y=2.5", s.c_str());
}

UTEST(str_cat, print_writes_the_pieces_and_one_newline_in_one_piece) {
    std::FILE* f = std::tmpfile();
    ASSERT_TRUE(f != nullptr);
    httpp::detail::print_to(f, "n=", 3, ' ', true);
    httpp::detail::print_to(f);
    std::rewind(f);
    char buf[64] = {};
    const std::size_t got = std::fread(buf, 1, sizeof buf - 1, f);
    std::fclose(f);
    ASSERT_EQ(std::string("n=3 true\n\n").size(), got);
    ASSERT_STREQ("n=3 true\n\n", buf);
}

UTEST(str_cat, print_exists_unless_it_is_switched_off) {
    auto fn = &httpp::print<int>;  // named, not called: nothing is written to the test output
    ASSERT_TRUE(fn != nullptr);
}
