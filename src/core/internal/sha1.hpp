#pragma once

// Internal, NOT installed. SHA-1 (RFC 3174) for the one place that needs it: the WebSocket handshake's Sec-WebSocket-Accept (RFC 6455). It is not
// used for anything that must resist an attacker, so it is a small self-contained implementation instead of a crypto library: WebSocket then works
// in a build without TLS (HTTPP_WITH_TLS=OFF, ADR-0140).

#include <array>
#include <string_view>

namespace httpp::detail {

std::array<unsigned char, 20> sha1(std::string_view data);

} // namespace httpp::detail
