// SHA-1 for the WebSocket handshake (src/core/sha1.cpp): the FIPS 180 / RFC 3174 vectors, and the RFC 6455 handshake example.
#include "utest/utest.h"
#include "internal/sha1.hpp"
#include "internal/websocket.hpp"

#include <string>

namespace {

std::string hex(const std::array<unsigned char, 20>& d) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (unsigned char c : d) { out.push_back(digits[c >> 4]); out.push_back(digits[c & 15]); }
    return out;
}

} // namespace

UTEST(httpp_sha1, the_standard_vectors) {
    using httpp::detail::sha1;
    ASSERT_STREQ("da39a3ee5e6b4b0d3255bfef95601890afd80709", hex(sha1("")).c_str());
    ASSERT_STREQ("a9993e364706816aba3e25717850c26c9cd0d89d", hex(sha1("abc")).c_str());
    // 56 bytes: the length field no longer fits in the block that holds the padding bit, so the tail is two blocks.
    ASSERT_STREQ("84983e441c3bd26ebaae4aa1f95129e5e54670f1", hex(sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")).c_str());
    ASSERT_STREQ("34aa973cd4c4daa4f61eeb2bdbad27316534016f", hex(sha1(std::string(1000000, 'a'))).c_str());
}

UTEST(httpp_sha1, every_length_around_a_block_boundary_is_padded_right) {
    // 55 bytes is the longest message whose padding fits in one block; 64 is a whole block. The known digests are of 'a' repeated.
    using httpp::detail::sha1;
    ASSERT_STREQ("c1c8bbdc22796e28c0e15163d20899b65621d65a", hex(sha1(std::string(55, 'a'))).c_str());
    ASSERT_STREQ("c2db330f6083854c99d4b5bfb6e8f29f201be699", hex(sha1(std::string(56, 'a'))).c_str());
    ASSERT_STREQ("0098ba824b5c16427bd7a1122a5a442a25ec644d", hex(sha1(std::string(64, 'a'))).c_str());
}

UTEST(httpp_sha1, the_websocket_accept_key_of_the_rfc_6455_example) {
    ASSERT_STREQ("s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", httpp::detail::ws_accept_key("dGhlIHNhbXBsZSBub25jZQ==").c_str());
}
