// Built instead of tls_session.cpp when the CMake option HTTPP_WITH_TLS is OFF (ADR-0140): the same internal interface, with no Mbed TLS behind it. Every way
// into TLS ends in one error message, so https from the client and server::tls() fail cleanly instead of failing to link.
#include "internal/tls_session.hpp"

namespace httpp::detail {

namespace {
const char* const no_tls = "httpp was built without TLS support (CMake option HTTPP_WITH_TLS=OFF)";
} // namespace

struct tls_session::impl {};

std::shared_ptr<const tls_context> make_tls_context(bool, const std::string&, std::string& error) {
    error = no_tls;
    return nullptr;
}

std::shared_ptr<const tls_context> make_tls_server_context(const std::string&, const std::string&, const std::string&, std::string& error) {
    error = no_tls;
    return nullptr;
}

// No context can exist, so these are only reachable by a caller that skipped the null check: a session that never got set up.
tls_session::tls_session(std::shared_ptr<const tls_context>, const std::string&) : error_(no_tls) {}
tls_session::tls_session(std::shared_ptr<const tls_context>) : error_(no_tls) {}
tls_session::~tls_session() = default;

bool tls_session::ok() const { return false; }
tls_session::result tls_session::handshake() { return result::failed; }
void tls_session::feed(const char*, std::size_t) {}
std::string tls_session::take_output() { return {}; }
tls_session::result tls_session::write(const std::string&) { return result::failed; }
tls_session::result tls_session::read(std::string&) { return result::failed; }
void tls_session::close_notify() {}
std::string tls_session::description() const { return {}; }

} // namespace httpp::detail
