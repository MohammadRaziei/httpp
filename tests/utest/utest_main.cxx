#include "utest.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <exception>

#ifdef _WIN32
#include <crtdbg.h>
#include <csignal>
#endif

// A test program that dies must say where. Its output goes to a pipe in CI, where the C library buffers it, so a crash used to cut the last
// lines off in the middle of a name and left no hint of which test was running. Unbuffered output keeps every line; the handlers below put
// a reason on stderr for the three ways a Windows program ends with the "fast fail" exit code 0xC0000409.
namespace {

[[noreturn]] void terminate_with_reason() {
    std::fputs("\nstd::terminate called", stderr);
    if (const auto ep = std::current_exception()) {
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            std::fprintf(stderr, " after an exception: %s", e.what());
        } catch (...) {
            std::fputs(" after an exception that is not a std::exception", stderr);
        }
    }
    std::fputs("\n", stderr);
    std::fflush(stderr);
    std::_Exit(134);
}

#ifdef _WIN32
void invalid_parameter(const wchar_t* expression, const wchar_t* function, const wchar_t* file, unsigned line, uintptr_t) {
    std::fwprintf(stderr, L"\nC runtime: invalid parameter in %ls (%ls) at %ls:%u\n", function ? function : L"?", expression ? expression : L"?",
                  file ? file : L"?", line);
    std::fflush(stderr);
    std::_Exit(135);
}

void on_abort(int) {
    std::fputs("\nabort() called\n", stderr);
    std::fflush(stderr);
    std::_Exit(136);
}
#endif

struct crash_report {
    crash_report() {
        std::setvbuf(stdout, nullptr, _IONBF, 0);
        std::set_terminate(terminate_with_reason);
#ifdef _WIN32
        _set_invalid_parameter_handler(invalid_parameter);
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
        std::signal(SIGABRT, on_abort);
#endif
    }
} crash_report_instance;

}  // namespace

UTEST_MAIN();
