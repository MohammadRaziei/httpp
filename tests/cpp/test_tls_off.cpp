// A build without TLS (CMake option HTTPP_WITH_TLS=OFF, ADR-0140): https and server::tls() refuse with one clear message. CMake compiles this file only for that
// build; with TLS the same behaviour is covered by test_server_tls.cpp and test_async_https.cpp.
#include "utest/utest.h"
#include "httpp/client.hpp"
#include "httpp/server.hpp"

#include <stdexcept>
#include <string>

namespace {
bool says_no_tls(const std::string& message) { return message.find("without TLS") != std::string::npos; }
} // namespace

UTEST(httpp_without_tls, an_https_request_fails_as_a_tls_error_that_says_why) {
    const auto response = httpp::request("https://127.0.0.1:1/").run();
    ASSERT_TRUE(response.error == httpp::error_kind::tls);
    ASSERT_TRUE(says_no_tls(response.error_message));
}

UTEST(httpp_without_tls, a_plain_http_request_is_unaffected) {
    const auto response = httpp::request("http://127.0.0.1:1/").run();
    ASSERT_TRUE(response.error == httpp::error_kind::connection); // nothing listens there: a refused connection, not a TLS error
}

UTEST(httpp_without_tls, server_tls_throws_and_says_why) {
    std::string message;
    try {
        httpp::server srv;
        srv.tls("cert.pem", "key.pem");
    } catch (const std::runtime_error& e) {
        message = e.what();
    }
    ASSERT_TRUE(says_no_tls(message));
}
