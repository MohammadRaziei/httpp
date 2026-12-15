#pragma once

// Helpers shared by the C++ tests.

#include "httpp/logging.hpp"

namespace testing {

// Puts the library's log back to its defaults when a test ends (also when an ASSERT_* leaves it early), so tests do not leak
// logging state into each other: no callback, the warning level, and stderr instead of a file.
struct log_guard {
    log_guard() = default;
    log_guard(const log_guard&) = delete;
    log_guard& operator=(const log_guard&) = delete;
    ~log_guard() {
        httpp::set_log_callback({});
        httpp::set_log_level(httpp::logging::level::warning);
        httpp::set_log_file("");
    }
};

} // namespace testing
