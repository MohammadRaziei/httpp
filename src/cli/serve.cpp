// `httpp server` and `httpp browse` (ADR-0041, ADR-0128).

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

int fail(const std::string& message) {
    std::cerr << "httpp: error: " << message << std::endl;
    return 1;
}

bool is_directory(const std::string& dir) { return httpp::path(dir).is_dir(); }

// The absolute form of a directory that exists, for the "Browsing ..." line (the library resolves it again itself).
std::string absolute_path(const std::string& dir) {
    const std::string real = httpp::path(dir).resolve().str();
    return real.empty() ? dir : real;
}

// The native commands log like `httpp py run`: info by default (the listening line, then one line per request), and
// --log-level changes it (ADR-0011). The library itself stays at warning for listen(); only these commands raise it.
const std::initializer_list<std::string> k_log_levels = {"trace", "debug", "info", "warning", "error", "off"};

// What `server` and `browse` do once their server is built: set the log level, show the banner, bind (so the address is known), say where it is,
// then serve until Ctrl+C or SIGTERM. All of it is calls into the library.
// True for an address that only this computer can reach: "localhost", ::1 and 127.x.x.x.
bool is_loopback_host(const std::string& host) {
    return host == "localhost" || host == "::1" || host == "[::1]" || host.compare(0, 4, "127.") == 0;
}

int run_server(httpp::server& srv, const std::string& what, const std::string& host, int port, double grace, bool banner, const std::string& log_level) {
    httpp::set_log_level(log_level);  // the option values are checked by CLI11 against k_log_levels
    // A server on the loopback address is meant for this computer only, yet any web page the user opens can reach it: with DNS rebinding the
    // page's own name is made to point at 127.0.0.1 and its script then reads every answer as "same origin". The browser still sends that name as
    // the Host header, so only the names of the loopback address itself are served (the port is not compared). On any other address the names
    // are not known, so nothing is refused.
    if (is_loopback_host(host)) {
        std::string own = host == "::1" ? "[::1]" : host;
        httpp::trusted_host({"localhost", "127.0.0.1", "[::1]", own}).www_redirect(false).install(srv);
    }
    if (banner && log_level != "off") httpp::print_banner();  // a terminal only: a pipe, a log file and a CI run never see it
    if (!srv.bind(host, port)) return fail("cannot listen on " + host + ":" + std::to_string(port));
    std::cout << what << " at " << srv.url() << std::endl;
    return srv.listen_until_signal(std::chrono::milliseconds(static_cast<long long>(grace * 1000.0))) ? 0 : 1;
}

// HTTPS for the two commands that stay up (server, browse), with the same option names as `httpp run`. The password of an encrypted key
// can come from the environment so it stays out of the process list.
struct tls_args {
    std::string certfile;
    std::string keyfile;
    std::string keyfile_password;
    bool on() const { return !certfile.empty(); }
};

void add_tls_options(CLI::App* cmd, tls_args& t) {
    CLI::Validator existing_file = CLI::ExistingFile;
    existing_file.description("");  // otherwise the help says FILE:FILE
    auto* cert = cmd->add_option("--ssl-certfile", t.certfile, "Serve https: the certificate chain (PEM, leaf first)")
                     ->type_name("FILE")->check(existing_file);
    auto* key = cmd->add_option("--ssl-keyfile", t.keyfile, "The private key (PEM) of --ssl-certfile")
                    ->type_name("FILE")->check(existing_file);
    cert->needs(key);
    key->needs(cert);
    cmd->add_option("--ssl-keyfile-password", t.keyfile_password, "The password of an encrypted --ssl-keyfile (or set HTTPP_SSL_KEYFILE_PASSWORD, which keeps it out of the process list)")
        ->type_name("PASSWORD")->envname("HTTPP_SSL_KEYFILE_PASSWORD");
}

struct server_args {
    std::string directory = ".";
    std::string host = "0.0.0.0";
    int port = 8000;
    double grace = 10;
    std::string log_level = "info";
    bool hidden = false;
    bool no_dates = false;
    bool no_banner = false;
    tls_args tls;
};

int cmd_server(const server_args& a) {
    if (!is_directory(a.directory)) return fail("'" + a.directory + "' is not a folder");
    httpp::server srv;
    try {
        // The same as serve_directory("/", dir), with the two privacy settings: names that start with a dot answer 404 unless --hidden, and
        // --no-dates sends no file times.
        httpp::directory(httpp::path(a.directory)).show_hidden(a.hidden).show_dates(!a.no_dates).mount(srv, "/");
        if (a.tls.on()) srv.tls(httpp::path(a.tls.certfile), httpp::path(a.tls.keyfile), a.tls.keyfile_password);
    } catch (const std::exception& e) {
        return fail(e.what());
    }
    return run_server(srv, "Serving '" + a.directory + "'", a.host, a.port, a.grace, !a.no_banner, a.log_level);
}

struct browse_args {
    std::string directory = ".";
    std::string host = "127.0.0.1";
    int port = 8000;
    double grace = 10;
    std::string title = "Files";
    std::string theme = "auto";
    std::string accent;
    bool hidden = false;
    std::size_t max_entries = 5000;
    std::string view = "list";
    std::string sort = "name";
    std::string log_level = "info";
    bool no_search = false;
    bool safe = false;
    bool no_zip = false;
    bool no_powered_by = false;
    bool no_dates = false;
    bool no_banner = false;
    tls_args tls;
};

int cmd_browse(const browse_args& a) {
    if (!is_directory(a.directory)) return fail("'" + a.directory + "' is not a folder");
    const std::string root = absolute_path(a.directory);
    httpp::server srv;
    try {
        using fb = httpp::file_browser;
        // The option values are checked by CLI11 against these names before this runs.
        const fb::theme_mode theme = a.theme == "light" ? fb::theme_mode::light : a.theme == "dark" ? fb::theme_mode::dark : fb::theme_mode::system;
        const fb::view_mode view = a.view == "grid" ? fb::view_mode::grid : fb::view_mode::list;
        const fb::sort_key sort = a.sort == "size" ? fb::sort_key::size : a.sort == "date" ? fb::sort_key::date : fb::sort_key::name;
        fb(root).title(a.title).theme(theme).accent(a.accent).search(!a.no_search).show_hidden(a.hidden).show_dates(!a.no_dates)
            .max_entries(a.max_entries).layout(view).sort_by(sort).safe_mode(a.safe).zip(!a.no_zip).powered_by(!a.no_powered_by).mount(srv, "/");
        if (a.tls.on()) srv.tls(httpp::path(a.tls.certfile), httpp::path(a.tls.keyfile), a.tls.keyfile_password);
    } catch (const std::exception& e) {
        return fail(e.what());
    }
    return run_server(srv, "Browsing '" + root + "' (read-only)", a.host, a.port, a.grace, !a.no_banner, a.log_level);
}

class server_command final : public command {
public:
    int run(int) override { return cmd_server(sv_); }

protected:
    CLI::App* define(CLI::App& app) override {
    auto* c_server = app.add_subcommand("server", "Serve a directory over HTTP, like `python -m http.server`.");
    c_server->add_option("directory", sv_.directory, "The folder to serve")->capture_default_str();
    c_server->add_option("--host", sv_.host, "Use 127.0.0.1 to keep it on this computer (the default is every interface, and there is no login)")->capture_default_str();
    c_server->add_option("--port,-p", sv_.port, "0 lets the system choose a free port (the address printed at start says which)")->check(CLI::Range(0, 65535))->capture_default_str();
    c_server->add_flag("--hidden", sv_.hidden, "Serve names that start with a dot too (otherwise they answer 404)");
    c_server->add_flag("--no-dates", sv_.no_dates, "Send no file times: no Last-Modified and no ETag (every answer says Cache-Control: no-cache)");
    c_server->add_flag("--no-banner", sv_.no_banner, "Do not print the banner on a terminal");
    add_tls_options(c_server, sv_.tls);
    c_server->add_option("--shutdown-timeout", sv_.grace, "On Ctrl+C or SIGTERM, how long requests in progress may take to finish")
        ->check(CLI::NonNegativeNumber)->capture_default_str()->type_name("SECONDS");
    c_server->add_option("--log-level", sv_.log_level, "What goes to stderr: info is the address and one line per request, off is nothing")
        ->check(CLI::IsMember(k_log_levels))->capture_default_str();
        return c_server;
    }

private:
    server_args sv_;
};

class browse_command final : public command {
public:
    int run(int) override { return cmd_browse(b_); }

protected:
    CLI::App* define(CLI::App& app) override {
    auto* c_browse = app.add_subcommand("browse", "Browse a directory in the web browser (read-only: list, open, download).");
    c_browse->add_option("directory", b_.directory, "The folder to browse")->capture_default_str();
    c_browse->add_option("--host", b_.host, "Use 0.0.0.0 to share on every interface (there is no login)")->capture_default_str();
    c_browse->add_option("--port,-p", b_.port, "0 lets the system choose a free port (the address printed at start says which)")->check(CLI::Range(0, 65535))->capture_default_str();
    c_browse->add_option("--title", b_.title)->capture_default_str();
    c_browse->add_option("--theme", b_.theme)->check(CLI::IsMember({"auto", "light", "dark"}))->capture_default_str();
    c_browse->add_option("--accent", b_.accent, "Accent colour")->type_name("#RRGGBB");
    c_browse->add_flag("--no-search", b_.no_search, "Hide the filter box");
    c_browse->add_flag("--hidden", b_.hidden, "List and serve names that start with a dot");
    c_browse->add_flag("--safe", b_.safe, "Only download html and svg files, never show them (default: shown, sandboxed so no script runs and nothing outside is fetched)");
    c_browse->add_flag("--no-zip", b_.no_zip, "Do not offer selecting files and downloading them as one ZIP (it is on here; the library default is off)");
    c_browse->add_flag("--no-dates", b_.no_dates, "Show and send no file times: no Modified column, no sort by date, no Last-Modified or ETag, ZIP entries dated 1980-01-01");
    c_browse->add_flag("--no-banner", b_.no_banner, "Do not print the banner on a terminal");
    add_tls_options(c_browse, b_.tls);
    c_browse->add_flag("--no-powered-by", b_.no_powered_by, "Hide the \"Powered by httpp\" line at the bottom of the page");
    c_browse->add_option("--max-entries", b_.max_entries, "Longest folder listing")->check(CLI::PositiveNumber)->capture_default_str()->type_name("N");
    c_browse->add_option("--view", b_.view)->check(CLI::IsMember({"list", "grid"}))->capture_default_str();
    c_browse->add_option("--sort", b_.sort)->check(CLI::IsMember({"name", "size", "date"}))->capture_default_str();
    c_browse->add_option("--log-level", b_.log_level, "What goes to stderr: info is the address and one line per request, off is nothing")
        ->check(CLI::IsMember(k_log_levels))->capture_default_str();
    c_browse->add_option("--shutdown-timeout", b_.grace, "On Ctrl+C or SIGTERM, how long requests in progress may take to finish")
        ->check(CLI::NonNegativeNumber)->capture_default_str()->type_name("SECONDS");
        return c_browse;
    }

private:
    browse_args b_;
};

} // namespace

std::unique_ptr<command> make_server_command() { return std::make_unique<server_command>(); }
std::unique_ptr<command> make_browse_command() { return std::make_unique<browse_command>(); }

} // namespace httpp_cli
