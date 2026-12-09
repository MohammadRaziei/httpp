// `httpp download` (ADR-0041, ADR-0128).

#include "command.hpp"
#include "common.hpp"

#include "httpp.h"
#include "httpp/client.hpp"
#include "httpp/download.hpp"
#include "httpp/utils.hpp"
#include "httpp/file_browser.hpp"
#include "httpp/logging.hpp"
#include "httpp/middleware.hpp"
#include "httpp/progress.hpp"
#include "httpp/proxy.hpp"
#include "httpp/server.hpp"
#include "httpp/url.hpp"


#include <algorithm>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <functional>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#  include <fcntl.h>
#  include <io.h>
#  include <sys/stat.h>
#  include <windows.h>
#else
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace httpp_cli {
namespace {

struct download_args {
    std::string url, output;
    bool quiet = false;
    int retry = 0;                // --retry
    long retry_delay = 0;         // --retry-delay, in seconds; 0 = 1, 2, 4, ... up to 10 minutes
    bool retry_connrefused = false;
};

int cmd_download(const download_args& a) {
    // -q hides the retry warning too, as curl's -s does; the library sends the request again, the CLI only passes the flags on
    const auto notice = [&a](const httpp::response&, int number, long delay) { print_retry_warning(number, delay, a.retry); };
    // The constructors below throw for a URL they cannot take (a port that is not a number); parse_url does not, and says valid or not.
    if (!httpp::url_is_http(httpp::parse_url(a.url))) {
        std::cerr << "error: not a usable http(s) URL: " << a.url << std::endl;
        return 1;
    }
    if (!a.output.empty()) {
        // A real download to a file, with a terminal progress bar: all of it is httpp::download.
        httpp::download job(a.url, a.output);
        job.enable_progress(!a.quiet).retry(a.retry).retry_delay(a.retry_delay).retry_connrefused(a.retry_connrefused);
        if (a.retry > 0 && !a.quiet) job.on_retry(notice);
        httpp::download_result result = job.run();
        if (!result.ok) {
            std::cerr << "error: " << result.error << std::endl;
            return 1;
        }
        return 0;
    }
    // No destination: like `curl URL`, the body goes to stdout.
    httpp::request req(a.url);
    req.retry(a.retry).retry_delay(a.retry_delay).retry_connrefused(a.retry_connrefused);
    if (a.retry > 0 && !a.quiet) req.on_retry(notice);
    httpp::response res = req.run();
    if (res.failed()) { // a timeout or a failed connection: say why, not "status 0"
        std::cerr << "error: request failed (" << res.error_name() << "): " << res.error_message << std::endl;
        return 1;
    }
    if (!res.ok()) {
        std::cerr << "error: request failed with status " << res.status << std::endl;
        return 1;
    }
    stdout_binary();
    std::fwrite(res.body.data(), 1, res.body.size(), stdout);
    std::fflush(stdout);
    return 0;
}

class download_command final : public command {
public:
    int run(int) override { return cmd_download(dl_); }

protected:
    CLI::App* define(CLI::App& app) override {
    auto* c_download = app.add_subcommand("download", "Download a URL (to stdout, or a file with -o).");
    c_download->add_option("url", dl_.url)->required();
    c_download->add_option("--output,-o", dl_.output, "Save to this file (shows a progress bar) instead of printing to stdout");
    c_download->add_flag("--quiet,-q", dl_.quiet, "Suppress the progress bar (with -o) and the retry warnings");
    c_download->add_option("--retry", dl_.retry, "Try again up to NUM times after a timeout or a 408, 429, 500, 502, 503 or 504")->check(CLI::Range(0, 1000000))->type_name("NUM");
    c_download->add_option("--retry-delay", dl_.retry_delay, "Seconds between retries (default 1, 2, 4, ... up to 600)")->check(CLI::Range(0L, 86400L))->type_name("SECONDS");
    c_download->add_flag("--retry-connrefused", dl_.retry_connrefused, "Also retry when the connection fails (a refused connection, a failed lookup)");
        return c_download;
    }

private:
    download_args dl_;
};

} // namespace

std::unique_ptr<command> make_download_command() { return std::make_unique<download_command>(); }

} // namespace httpp_cli
