#pragma once

// What more than one native command needs: the version the commands report, and two small helpers for output.

#include <iostream>
#include <string>

#include "httpp.h"

#ifdef _WIN32
#  include <fcntl.h>
#  include <io.h>
#endif

namespace httpp_cli {

#define HTTPP_CLI_STR2(x) #x
#define HTTPP_CLI_STR(x) HTTPP_CLI_STR2(x)
// The curl release whose behaviour `httpp curl` follows: it is in the default User-Agent and in `httpp curl --version`.
inline constexpr char k_curl_compat_version[] = "8.18.0";
inline constexpr char k_version[] =HTTPP_CLI_STR(HTTPP_VERSION_MAJOR) "." HTTPP_CLI_STR(HTTPP_VERSION_MINOR) "." HTTPP_CLI_STR(HTTPP_VERSION_PATCH);

// Standard output as plain bytes. On Windows a text-mode stdout turns every "\n" into "\r\n", which corrupts a body.
inline void stdout_binary() {
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
}

// What curl prints before it waits for the next try: the library sends the request again (ADR-0099, ADR-0109), this is only the notice.
inline void print_retry_warning(int number, long delay_seconds, int total) {
    std::cerr << "Warning: transient problem, will retry in " << delay_seconds << " seconds (" << number << " of " << total << ")" << std::endl;
}

} // namespace httpp_cli
