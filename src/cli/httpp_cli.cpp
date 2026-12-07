// httpp: the command line (ADR-0041).
//
// Native commands, no interpreter and no GIL:
//   httpp server   [DIRECTORY]   serve a directory
//   httpp browse   [DIRECTORY]   read-only file browser
//   httpp download URL           download a URL
//   httpp curl     URL           a small curl
// Python commands live behind `py` and need a Python with httpp installed:
//   httpp py run main:app ...    run an httpp app
//   httpp py path ...            print the SDK directories
//
// Everything after `py` is handed to `<python> -m httpp py` untouched, so the options of the Python commands are defined
// in one place only (src/bindings/python/httpp/__main__.py).
//
// macOS 10.13 limits apply here too: no std::filesystem, the file system goes through httpp::path (ADR-0054).

#include "CLI11.hpp"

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
#  include <process.h>
#  include <sys/stat.h>
#  include <windows.h>
#else
#  include <sys/stat.h>
#  include <unistd.h>
#  ifdef __APPLE__
#    include <mach-o/dyld.h>
#  endif
#endif

namespace {


#define HTTPP_CLI_STR2(x) #x
#define HTTPP_CLI_STR(x) HTTPP_CLI_STR2(x)
// The curl release whose behaviour `httpp curl` follows: it is in the default User-Agent and in `httpp curl --version`.
const char* const k_curl_compat_version = "8.18.0";
const char* const k_version =HTTPP_CLI_STR(HTTPP_VERSION_MAJOR) "." HTTPP_CLI_STR(HTTPP_VERSION_MINOR) "." HTTPP_CLI_STR(HTTPP_VERSION_PATCH);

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

// Standard output as plain bytes. On Windows a text-mode stdout turns every "\n" into "\r\n", which corrupts a body.
void stdout_binary() {
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
}

// What curl prints before it waits for the next try: the library sends the request again (ADR-0099, ADR-0109), this is only the notice.
void print_retry_warning(int number, long delay_seconds, int total) {
    std::cerr << "Warning: transient problem, will retry in " << delay_seconds << " seconds (" << number << " of " << total << ")" << std::endl;
}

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

std::string trim_ws(const std::string& s) {
    const char* ws = " \t\r\n";
    std::size_t b = s.find_first_not_of(ws);
    if (b == std::string::npos) return std::string();
    return s.substr(b, s.find_last_not_of(ws) - b + 1);
}

// The status line and the headers of a response, ended by an empty line, the way they come off the wire. The engine speaks
// HTTP/1.1 and the response carries neither a version nor a reason phrase, so the line is "HTTP/1.1 <status>".
std::string head_text(const httpp::response& res) {
    std::string out = "HTTP/1.1 " + std::to_string(res.status) + "\r\n";
    for (const auto& [name, value] : res.headers) out += name + ": " + value + "\r\n";
    out += "\r\n";
    return out;
}

bool same_header_name(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

// Which option a piece of data came from; curl joins them all with '&' in the order they stand on the command line.
enum class data_kind { text, binary, urlencoded };

// Everything `httpp curl` takes from the command line.
struct curl_args {
    std::vector<std::string> urls;
    std::vector<std::string> outputs; // every -o; the n-th goes with the n-th URL
    std::string method, user, user_agent, referer, write_out, upload_file, dump_header;
    std::vector<std::string> headers;
    std::vector<std::string> cookies; // every -b: "name=value; ..." to send, or (no '=') a Netscape cookie file to load
    std::string cookie_jar;           // -c: write the cookies to this file when the transfer ends ('-' is stdout)
    bool junk_session_cookies = false; // -j: the session cookies of a -b file are not used
    std::vector<std::string> data; // every -d; joined with '&' like curl; "@file" reads a file without its line breaks
    std::vector<std::string> data_binary; // every --data-binary: as -d, but a "@file" is sent exactly as it is
    std::vector<std::string> data_urlencode; // every --data-urlencode (see urlencoded_text)
    std::vector<data_kind> data_order;    // for each -d, --data-binary and --data-urlencode in command-line order, so the pieces are joined in that order
    std::string proxy, noproxy;   // -x, --noproxy
    std::string cacert, output_dir; // --cacert, --output-dir
    std::vector<std::string> json;  // every --json; joined without a separator
    std::vector<std::string> form;        // every -F: name=value, name=@file[;type=T][;filename=F], name=<file
    std::vector<std::string> form_string; // every --form-string: name=value, the value is never read as a file
    bool progress_bar = false;    // -#: a progress bar on stderr while a file is sent
    bool has_data() const { return !data.empty() || !data_binary.empty() || !data_urlencode.empty(); }
    bool has_user = false;
    bool has_proxy = false;       // -x was given (an empty value means no proxy at all)
    bool has_noproxy = false;     // --noproxy was given (an empty value excludes nothing)
    bool remote_name = false;     // -O
    bool silent = false;          // -s
    bool show_error = false;      // -S
    bool get_mode = false;        // -G: the data goes into the URL's query string instead of the body
    bool no_buffer = false;       // -N: accepted; the body is already written as it arrives
    std::string range;            // -r: sent as "Range: bytes=RANGE"
    std::uint64_t max_filesize = 0; // --max-filesize, in bytes; 0 when not given
    std::vector<std::string> url_options; // every --url, added after the URLs given as arguments
    bool compressed = false;      // --compressed: accepted, changes nothing (the answer is streamed and arrives uncoded)
    bool fail = false;            // -f
    bool fail_with_body = false;  // --fail-with-body: as -f, but the body is shown
    bool insecure = false;        // -k
    bool create_dirs = false;     // --create-dirs
    bool remote_header_name = false; // -J
    bool include_headers = false; // -i
    bool head_only = false;       // -I
    bool verbose = false;         // -v
    bool location = false;        // -L
    bool retry_connrefused = false;
    long max_time = 0;            // -m, in seconds; 0 when not given
    long connect_timeout = 0;     // --connect-timeout, in seconds; 0 when not given
    int max_redirs = -2;          // --max-redirs; -2 when not given, -1 = no limit
    int retry = 0;                // --retry
    long retry_delay = 0;         // --retry-delay, in seconds; 0 = 1, 2, 4, ... up to 10 minutes
};

// One -F or --form-string, worked out once.
struct form_item {
    std::string name, value; // value: the text, or the path of the file
    std::string filename, type;
    bool is_file = false;
};

// What the command works out once, before the first transfer.
struct curl_plan {
    std::vector<std::pair<std::string, std::string>> sent; // headers from -H, -A, -e and --compressed
    bool has_body = false;
    std::string body;
    std::string query;                         // -G: the data, added to the query string of every URL
    std::string upload_path;                   // -T FILE: the body is this file, read while it is sent (not "-")
    std::vector<form_item> form_parts;        // -F and --form-string, in the order given
    std::string user_name, user_password;
    std::vector<std::pair<std::string, std::string>> cookie_pairs; // -b "name=value; ...": sent as given
    std::shared_ptr<httpp::cookie_jar> jar; // -b FILE or -c: the cookies of the whole run, shared by every transfer and redirect (ADR-0120)
    std::ofstream dump_file; // -D FILE
    bool dump_to_stdout = false;
};

// What went wrong with a transfer, in a few words, for the "error:" line.
const char* error_label(httpp::error_kind kind) {
    switch (kind) {
        case httpp::error_kind::invalid_url: return "invalid URL";
        case httpp::error_kind::unsupported_method: return "unsupported method";
        case httpp::error_kind::connection: return "connection failed";
        case httpp::error_kind::resolve: return "host lookup failed";
        case httpp::error_kind::timeout: return "timed out";
        case httpp::error_kind::tls: return "TLS failed";
        case httpp::error_kind::too_many_redirects: return "too many redirects";
        case httpp::error_kind::too_large: return "response too large";
        case httpp::error_kind::canceled: return "canceled";
        default: return "request failed";
    }
}

// The exit code curl uses for the same trouble, so a script can tell them apart.
int curl_exit_code(httpp::error_kind kind) {
    switch (kind) {
        case httpp::error_kind::invalid_url: return 3;          // CURLE_URL_MALFORMAT
        case httpp::error_kind::resolve: return 6;              // CURLE_COULDNT_RESOLVE_HOST
        case httpp::error_kind::connection: return 7;           // CURLE_COULDNT_CONNECT
        case httpp::error_kind::timeout: return 28;             // CURLE_OPERATION_TIMEDOUT
        case httpp::error_kind::tls: return 35;                 // CURLE_SSL_CONNECT_ERROR
        case httpp::error_kind::too_many_redirects: return 47;  // CURLE_TOO_MANY_REDIRECTS
        case httpp::error_kind::too_large: return 63;           // CURLE_FILESIZE_EXCEEDED
        default: return 1;
    }
}

constexpr int curl_exit_proxy = 5;        // CURLE_COULDNT_RESOLVE_PROXY: the proxy from -x or the environment is not usable
constexpr int curl_exit_http_error = 22; // CURLE_HTTP_RETURNED_ERROR, with -f
constexpr int curl_exit_write_error = 23; // CURLE_WRITE_ERROR: a file could not be written or named
constexpr int curl_exit_cacert = 77;      // CURLE_SSL_CACERT_BADFILE: the --cacert file is not usable
constexpr int curl_exit_read_error = 26;  // CURLE_READ_ERROR: a file for -d or -T could not be read

// "error: ..." on stderr, unless -s hides it and -S does not bring it back.
// The proxy for one URL, as curl picks it: -x, else the environment (http_proxy, https_proxy, all_proxy), unless --noproxy or no_proxy lists
// the host. A proxy that cannot be used is not thrown: `error` says why, so that the caller can report it as curl does (exit code 5).
struct proxy_choice {
    std::optional<httpp::url> proxy; // none: go direct
    std::string error;               // empty when the choice is usable
};

proxy_choice choose_proxy(const curl_args& a, const std::string& url) {
    proxy_choice chosen;
    try {
        chosen.proxy = httpp::resolve_proxy(httpp::parse_url(url), a.has_proxy ? std::optional<std::string>(a.proxy) : std::nullopt,
                                            a.has_noproxy ? std::optional<std::string>(a.noproxy) : std::nullopt);
    } catch (const std::exception& e) {
        chosen.error = e.what();
    }
    return chosen;
}

void curl_error(const curl_args& a, const std::string& message) {
    if (!a.silent || a.show_error) std::cerr << "error: " << message << std::endl;
}

void stdin_binary() {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
#endif
}

// A whole file, or standard input for "-". False when it cannot be read.
bool read_whole(const std::string& path, std::string& out) {
    if (path == "-") {
        stdin_binary();
        out.assign(std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>());
        return true;
    }
    std::ifstream in(httpp::path(path).native(), std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

// One --data-urlencode argument as curl sends it: "content", "=content" (the same), "name=content" (only the content is encoded),
// "@file" or "name@file" (the whole file, line breaks included). The first '=' decides; without one the first '@' does.
// False when the file cannot be read: `unreadable` is then its path.
bool urlencoded_text(const std::string& spec, std::string& text, std::string& unreadable) {
    std::size_t at = spec.find('=');
    if (at == std::string::npos) at = spec.find('@');
    std::string name;
    std::string content = spec;
    if (at != std::string::npos) {
        name = spec.substr(0, at);
        content = spec.substr(at + 1);
        if (spec[at] == '@') {
            const std::string path = content;
            if (!read_whole(path, content)) {
                unreadable = path;
                return false;
            }
        }
    }
    const std::string encoded = urlparser::percent_codec::encode(content);
    text = name.empty() ? encoded : name + "=" + encoded;
    return true;
}

std::string file_base_name(const std::string& path) {
    std::size_t cut = path.find_last_of("/\\");
    return cut == std::string::npos ? path : path.substr(cut + 1);
}

// The file name -O uses: the last piece of the URL path. Empty when there is none to use.
std::string remote_file_name(const std::string& url) {
    try {
        return httpp::url_filename(httpp::parse_url(url));
    } catch (const std::exception&) {
        return std::string();
    }
}

// -T: a URL whose path ends with a slash gets the file's name added, as curl does.
std::string with_upload_name(const std::string& url, const std::string& name) {
    std::size_t cut = url.find_first_of("?#");
    std::string head = url.substr(0, cut);
    std::string tail = cut == std::string::npos ? std::string() : url.substr(cut);
    if (name.empty() || head.empty() || head.back() != '/') return url;
    return head + name + tail;
}

// curl reads a URL with no "://" as http://, so `httpp curl parrot.live` and `httpp curl localhost:8080/x` work.
std::string with_default_scheme(const std::string& url) {
    return url.find("://") == std::string::npos ? "http://" + url : url;
}

// curl rejects a URL with a space or a control character (exit 3) instead of sending a broken request line.
bool url_has_unsafe_character(const std::string& url) {
    return std::any_of(url.begin(), url.end(), [](unsigned char c) { return c <= 0x20 || c == 0x7f; });
}

std::string response_header(const httpp::response& res, const char* name) {
    for (const auto& [key, value] : res.headers)
        if (same_header_name(key, name)) return value;
    return std::string();
}

// -w: %{http_code} %{content_type} %{size_download} %{exitcode} %{errormsg} %{url}, and \n \r \t \\ %%.
// A %{name} that is not one of these stays as typed. size_download is response::bytes_received.
std::string expand_write_out(const std::string& format, const std::string& url, const httpp::response& res, int exit_code,
                             const std::string& error_text) {
    std::string out;
    for (std::size_t i = 0; i < format.size(); ++i) {
        char c = format[i];
        if (c == '\\' && i + 1 < format.size()) {
            char next = format[++i];
            if (next == 'n') out += '\n';
            else if (next == 'r') out += '\r';
            else if (next == 't') out += '\t';
            else if (next == '\\') out += '\\';
            else { out += '\\'; out += next; }
        } else if (c == '%' && i + 1 < format.size() && format[i + 1] == '%') {
            out += '%';
            ++i;
        } else if (c == '%' && i + 1 < format.size() && format[i + 1] == '{') {
            std::size_t close = format.find('}', i + 2);
            std::string name = close == std::string::npos ? std::string() : format.substr(i + 2, close - i - 2);
            std::string value;
            bool known = true;
            if (name == "http_code") {
                value = std::to_string(res.status);
                while (value.size() < 3) value.insert(value.begin(), '0'); // 000 when there was no answer
            } else if (name == "content_type") value = response_header(res, "content-type");
            else if (name == "size_download") value = std::to_string(res.bytes_received);
            else if (name == "exitcode") value = std::to_string(exit_code);
            else if (name == "errormsg") value = error_text;
            else if (name == "url") value = url;
            else known = false;
            if (known) {
                out += value;
                i = close;
            } else {
                out += c;
            }
        } else {
            out += c;
        }
    }
    return out;
}

void write_stdout(const std::string& bytes) {
    stdout_binary();
    std::fwrite(bytes.data(), 1, bytes.size(), stdout);
    std::fflush(stdout);
}

// One transfer. Returns its exit code.
int curl_transfer(const curl_args& a, curl_plan& plan, const std::string& given_url, const std::string& output) {
    std::string url = urlparser::append_query(with_default_scheme(given_url), plan.query);
    if (!a.upload_file.empty() && a.upload_file != "-") url = with_upload_name(url, file_base_name(a.upload_file));

    // The method that will be sent, as curl picks it: -X wins, then -I, then PUT for -T, then POST when there is a body.
    std::string chosen = a.method;
    if (chosen.empty() && a.head_only) chosen = "HEAD";
    if (chosen.empty() && !a.upload_file.empty()) chosen = "PUT";
    const std::string effective = chosen.empty() ? (plan.has_body ? "POST" : "GET") : chosen;

    // ponytail: the proxy is chosen for the first URL; a redirect to another host keeps it.
    const proxy_choice picked = choose_proxy(a, url);
    const std::optional<httpp::url>& proxy = picked.proxy;
    const std::string& proxy_error = picked.error;

    auto fill = [&](httpp::request& req) {
        if (proxy) req.proxy(*proxy);
        if (!chosen.empty()) req.method(chosen);
        for (const auto& [name, value] : plan.sent) req.header(name, value);
        for (const auto& [name, value] : plan.cookie_pairs) req.cookie(name, value);
        if (plan.jar) req.cookie_jar(plan.jar);
        if (!plan.upload_path.empty()) {
            // -T FILE is read while it is sent. curl sends no type of its own for -T; this command always sent the urlencoded
            // default (the body was passed to data()), and keeps doing so.
            req.body_file(httpp::path(plan.upload_path)).content_type("application/x-www-form-urlencoded");
        } else if (!plan.form_parts.empty()) {
            for (const form_item& part : plan.form_parts) {
                if (part.is_file) req.file(part.name, httpp::path(part.value), part.filename, part.type);
                else req.field(part.name, part.value);
            }
        } else if (plan.has_body) {
            req.data(plan.body);
        }
        if ((!plan.upload_path.empty() || !plan.form_parts.empty()) && a.progress_bar) {
            auto bar = std::make_shared<std::unique_ptr<httpp::progress::bar>>();
            req.progress([bar](std::uint64_t sent, std::uint64_t total) {
                if (total == 0) return;
                if (!*bar) *bar = std::make_unique<httpp::progress::bar>(static_cast<std::size_t>(total), "upload");
                if (sent >= total) (*bar)->finish();
                else (*bar)->set_progress(static_cast<std::size_t>(sent));
            });
        }
        // -L with --max-redirs 0 follows nothing and fails on the first redirect (exit 47): on_head() checks that.
        if (a.location && a.max_redirs != 0) req.max_redirects(a.max_redirs == -2 ? 20 : a.max_redirs);
        if (a.max_time > 0) req.max_time(a.max_time);
        if (a.connect_timeout > 0) req.connect_timeout(a.connect_timeout);
        if (a.has_user) req.basic_auth(plan.user_name, plan.user_password);
        if (a.insecure) req.verify(false);
        else if (!a.cacert.empty()) req.ca_file(httpp::path(a.cacert));
        if (a.retry > 0) { // the library sends the request again (ADR-0097); the warning is only what curl prints before it waits
            req.retry(a.retry).retry_delay(a.retry_delay).retry_connrefused(a.retry_connrefused);
            if (!a.silent) {
                req.on_retry([&a](const httpp::response&, int number, long delay) { print_retry_warning(number, delay, a.retry); });
            }
        }
    };

    // Not just an unsafe character: a text that httpp::request cannot take (a port that is not a number, a scheme other than http and https)
    // makes its constructor throw, and nothing here would catch it (`httpp curl http://a:b:c/` aborted the process).
    const bool malformed = url_has_unsafe_character(url) || !httpp::url_is_http(httpp::parse_url(url));

    int code = 0;
    std::string error_text;
    httpp::response res;

    // Where the body goes: a file (-o, or -O named after the URL, or with -J after the answer's Content-Disposition), else
    // stdout. --output-dir puts a relative name in that folder; an absolute one stays where it is.
    const bool name_from_answer = a.remote_header_name && a.remote_name && output.empty();
    auto in_output_dir = [&](const std::string& name) {
        return a.output_dir.empty() || name.empty() ? name : (httpp::path(a.output_dir) / httpp::path(name)).str();
    };
    std::string target = output;
    if (target.empty() && a.remote_name) {
        target = remote_file_name(url);
        if (target.empty() && !name_from_answer) {
            error_text = "no file name to use for -O in '" + url + "'";
            curl_error(a, error_text);
            code = curl_exit_write_error;
        }
    }
    target = in_output_dir(target);

    if (code == 0 && !proxy_error.empty()) {
        error_text = proxy_error;
        curl_error(a, error_text);
        code = curl_exit_proxy;
    }

    if (code == 0) {
        // -v: the request lines are shown when the request is about to be written (after the connection lines, as curl does), not
        // before anything has happened; a lookup that fails never gets as far as "> GET".
        std::function<void()> show_request;
        bool request_shown = false;
        const auto on_trace = [&](httpp::trace_step step, std::string_view detail) {
            switch (step) {
            case httpp::trace_step::resolved: std::cerr << "* Resolved " << detail << "\n"; break;
            case httpp::trace_step::connected: std::cerr << "* Connected to " << detail << "\n"; break;
            case httpp::trace_step::reused: std::cerr << "* Re-using the connection to " << detail << "\n"; break;
            case httpp::trace_step::tls_established: std::cerr << "* TLS handshake done (" << detail << ")\n"; break;
            case httpp::trace_step::sending:
                if (show_request && !request_shown) { request_shown = true; show_request(); } // later hops (redirects, retries) are not shown again
                break;
            }
        };
        if (a.verbose && !malformed) {
            std::string path = url; // shown as typed when it does not parse; the request then fails below
            try {
                httpp::url parsed = httpp::parse_url(url);
                path = httpp::url_path(parsed);
                std::string query = httpp::url_query(parsed);
                if (!query.empty()) path += "?" + query;
            } catch (const std::exception&) {
            }
            if (proxy) std::cerr << "* Uses proxy " << httpp::url_scheme(*proxy) << "://" << httpp::url_host(*proxy) << ":" << proxy->effective_port() << "\n"; // without the login
            show_request = [&, path] {
                std::cerr << "> " << effective << " " << path << " HTTP/1.1\n";
                for (const auto& [name, value] : plan.sent) std::cerr << "> " << name << ": " << value << "\n";
                std::cerr << ">" << std::endl;
            };
        }

        // The answer is written as it arrives (ADR-0077): an endless one shows up at once, a big one never sits in
        // memory, and a closed pipe stops the transfer. The file is opened when the final head is accepted, so a
        // transfer that never happens leaves no file behind.
        // A file is written by the library (save_to / save_in, ADR-0097); only standard output is written here.
        const bool to_file = !target.empty() || name_from_answer;
        bool write_failed = false;
        std::string write_error;
        bool redirect_refused = false; // -L --max-redirs 0: the first redirect is an error, as in curl
        bool size_exceeded = false;    // --max-filesize: the announced or the received size is over the limit (exit 63)
        std::uint64_t body_received = 0;

        auto put = [&](const char* data, std::size_t size) {
            stdout_binary();
            if (std::fwrite(data, 1, size, stdout) != size || std::fflush(stdout) != 0) {
                write_failed = true;
                write_error = "cannot write to standard output";
            }
            return !write_failed;
        };

        auto on_head = [&](const httpp::response& head) {
            if (a.location && a.max_redirs == 0 && head.status >= 301 && head.status <= 308 && head.status != 304 &&
                head.status != 305 && head.status != 306) {
                for (const auto& h : head.headers) {
                    std::string n = h.first;
                    std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (n == "location") { redirect_refused = true; return false; }
                }
            }
            if (a.max_filesize > 0) { // a size announced up front is refused before anything is written, as curl does
                for (const auto& h : head.headers) {
                    if (!same_header_name(h.first, "Content-Length")) continue;
                    char* end = nullptr;
                    const unsigned long long announced = std::strtoull(h.second.c_str(), &end, 10);
                    if (end != h.second.c_str() && announced > a.max_filesize) { size_exceeded = true; return false; }
                }
            }
            if (a.verbose) {
                std::cerr << "< HTTP/1.1 " << head.status << "\n";
                for (const auto& [name, value] : head.headers) std::cerr << "< " << name << ": " << value << "\n";
                std::cerr << "<" << std::endl;
            }
            const std::string head_block = head_text(head);
            if (plan.dump_to_stdout) write_stdout(head_block);
            else if (plan.dump_file.is_open()) plan.dump_file << head_block << std::flush;
            if (a.fail && head.status >= 400) return false; // like curl, an HTTP error status is an answer, not a failure, unless -f asks for one
            // -i and -I put the head in front of the body (-I has no body). A file gets it from the library (include_head).
            if (!to_file && (a.include_headers || a.head_only) && !put(head_block.data(), head_block.size())) return false;
            return to_file || !a.head_only; // a HEAD has no body to write; the file is made even for it, with the head in it
        };

        auto attempt = [&]() {
            if (malformed) { // never sent: not transient, so no retry either
                httpp::response bad;
                bad.error = httpp::error_kind::invalid_url;
                bad.error_message = "not a usable http(s) URL: " + given_url;
                return bad;
            }
            httpp::request req(url);
            fill(req);
            req.on_head(on_head);
            if (a.verbose && !malformed) req.on_trace(on_trace);
            if (to_file) {
                if (name_from_answer) req.save_in(a.output_dir).overwrite(false); // -J: the server's name, never over a file that is there
                else req.save_to(target);
                req.create_dirs(a.create_dirs).include_head(a.include_headers || a.head_only);
            } else {
                req.on_body([&](std::string_view piece) {
                    body_received += piece.size();
                    if (a.max_filesize > 0 && body_received > a.max_filesize) { size_exceeded = true; return false; } // an endless answer stops here
                    return put(piece.data(), piece.size());
                });
            }
            redirect_refused = false;
            size_exceeded = false;
            body_received = 0;
            httpp::response answer = req.run();
            if (redirect_refused) {
                answer = httpp::response{};
                answer.error = httpp::error_kind::too_many_redirects;
                answer.error_message = "too many redirects";
            } else if (size_exceeded) {
                answer = httpp::response{};
                answer.error = httpp::error_kind::too_large; // exit 63, as curl
                answer.error_message = "Maximum file size exceeded";
            }
            return answer;
        };
        res = attempt();

        if (write_failed || res.error == httpp::error_kind::file) { // a file or a closed pipe: curl's exit code 23, or 26 for a file being sent
            error_text = write_failed ? write_error : res.error_message;
            curl_error(a, error_text);
            const bool sending_file = !plan.upload_path.empty() || !plan.form_parts.empty();
            code = !write_failed && sending_file && !to_file ? curl_exit_read_error : curl_exit_write_error;
        } else if (res.failed()) { // no HTTP answer to show
            error_text = error_label(res.error);
            if (res.error == httpp::error_kind::timeout) {
                // As curl does: how long it ran and how much arrived, which tells a dead server from a slow endless one.
                error_text += " after " + std::to_string(res.elapsed_ms) + " ms with " + std::to_string(res.bytes_received) + " bytes received";
                // The engine says what it was doing ("... while doing the TLS handshake"): curl gives no such hint, and "0 bytes
                // received" alone cannot tell a dead lookup from a stuck handshake (only the body is counted).
                constexpr std::string_view while_ = " while ";
                if (const auto at = res.error_message.find(while_); at != std::string::npos)
                    error_text += " (" + res.error_message.substr(at + while_.size()) + ")";
            } else if (!res.error_message.empty() && res.error_message != error_text) {
                error_text += " (" + res.error_message + ")";
            }
            curl_error(a, error_text);
            code = curl_exit_code(res.error);
        } else if ((a.fail || a.fail_with_body) && res.status >= 400) {
            error_text = "the requested URL returned error: " + std::to_string(res.status);
            curl_error(a, error_text);
            code = curl_exit_http_error;
        }
    }

    if (!a.write_out.empty()) write_stdout(expand_write_out(a.write_out, given_url, res, code, error_text));
    return code;
}

int cmd_curl(const curl_args& a) {
    curl_plan plan;
    bool form_failed = false; // a -F file could not be read (exit 26) rather than the field being malformed (exit 1)
#if !defined(_WIN32)
    std::signal(SIGPIPE, SIG_IGN); // like curl: a closed pipe is a failed write (exit 23), not a silent death by signal
#endif

    for (const std::string& h : a.headers) {
        std::size_t colon = h.find(':');
        if (colon == std::string::npos) {
            curl_error(a, "malformed header (expected 'Name: value'): '" + h + "'");
            return 1;
        }
        plan.sent.emplace_back(trim_ws(h.substr(0, colon)), trim_ws(h.substr(colon + 1)));
    }
    // -A and -e are just headers, unless -H already gave one of the same name.
    auto add_unless_given = [&](const char* name, const std::string& value) {
        if (value.empty()) return;
        for (const auto& h : plan.sent) if (same_header_name(h.first, name)) return;
        plan.sent.emplace_back(name, value);
    };
    // Like curl, announce ourselves as curl/<version> unless -A or -H says otherwise: some sites (parrot.live) answer only that.
    add_unless_given("User-Agent", a.user_agent.empty() ? std::string("curl/") + k_curl_compat_version : a.user_agent);
    add_unless_given("Referer", a.referer);
    if (!a.range.empty()) add_unless_given("Range", "bytes=" + a.range); // -r

    // -b: a text with an '=' is cookies to send as they are, any other text is a cookie file to load (curl tells them apart the same way).
    // -b FILE and -c turn the cookie engine on: what the server sets is kept and sent on, redirects included.
    for (const std::string& text : a.cookies) {
        if (text.find('=') != std::string::npos) {
            for (std::size_t start = 0; start <= text.size();) {
                const std::size_t semi = std::min(text.find(';', start), text.size());
                const std::string pair = trim_ws(text.substr(start, semi - start));
                start = semi + 1;
                const std::size_t eq = pair.find('=');
                if (eq == std::string::npos) continue;
                std::string name = trim_ws(pair.substr(0, eq)), value = trim_ws(pair.substr(eq + 1));
                try {
                    httpp::cookie check(name, value); // refuses what could not be sent as a Cookie pair
                } catch (const std::invalid_argument&) {
                    curl_error(a, "malformed cookie (expected 'name=value'): '" + pair + "'");
                    return 1;
                }
                plan.cookie_pairs.emplace_back(std::move(name), std::move(value));
            }
        } else if (!text.empty()) {
            if (!plan.jar) plan.jar = std::make_shared<httpp::cookie_jar>();
            try {
                httpp::netscape::load(*plan.jar, httpp::path(text));
            } catch (const std::runtime_error&) { // curl: a file that is not there is no error, there are just no cookies
            }
        }
    }
    if (!a.cookie_jar.empty() && !plan.jar) plan.jar = std::make_shared<httpp::cookie_jar>();
    if (a.junk_session_cookies && plan.jar) plan.jar->remove_session_cookies(); // only what the files brought in: the servers have not answered yet

    if (a.has_user) {
        std::size_t colon = a.user.find(':'); // only the first colon splits: a password may contain more
        if (colon == std::string::npos) {
            curl_error(a, "malformed --user (expected 'user:password')");
            return 1;
        }
        plan.user_name = a.user.substr(0, colon);
        plan.user_password = a.user.substr(colon + 1);
    }

    if (!a.upload_file.empty() && a.has_data()) {
        curl_error(a, "-T cannot be used with -d, --data-binary or --data-urlencode");
        return 1;
    }
    if (!a.json.empty() && (!a.upload_file.empty() || a.has_data())) {
        curl_error(a, "--json cannot be used with -d, --data-binary, --data-urlencode or -T");
        return 1;
    }
    if ((!a.form.empty() || !a.form_string.empty()) && (!a.upload_file.empty() || a.has_data() || !a.json.empty())) {
        curl_error(a, "-F cannot be used with -d, --data-binary, --data-urlencode, --json or -T");
        return 1;
    }
    if (!a.cacert.empty() && !a.insecure && !httpp::path(a.cacert).is_file()) {
        curl_error(a, "error setting certificate file: " + a.cacert);
        return curl_exit_cacert;
    }
    if (!a.json.empty()) {
        add_unless_given("Content-Type", "application/json");
        add_unless_given("Accept", "application/json");
        for (const std::string& piece : a.json) {
            std::string value = piece;
            if (!piece.empty() && piece[0] == '@' && !read_whole(piece.substr(1), value)) { // unlike -d, the line breaks stay
                curl_error(a, "cannot read '" + piece.substr(1) + "'");
                return curl_exit_read_error;
            }
            plan.body += value;
        }
        plan.has_body = true;
    }
    if (!a.form.empty() || !a.form_string.empty()) {
        // -F name=value, -F name=@file[;type=T][;filename=F], -F name=<file (the text of the file as the value), --form-string name=value.
        // ponytail: -F and --form-string parts are sent -F first, then --form-string, not in command-line order. Upgrade: record the argument position of each.
        auto split = [&](const std::string& text, bool literal) -> bool {
            const std::size_t eq = text.find('=');
            if (eq == std::string::npos || eq == 0) {
                curl_error(a, "malformed form field (expected 'name=value'): '" + text + "'");
                return false;
            }
            form_item item;
            item.name = text.substr(0, eq);
            std::string value = text.substr(eq + 1);
            if (!literal && !value.empty() && (value[0] == '@' || value[0] == '<')) {
                const bool as_text = value[0] == '<';
                value.erase(0, 1);
                if (!as_text) { // ;type=... and ;filename=... follow the path
                    std::size_t semi;
                    while ((semi = value.rfind(';')) != std::string::npos) {
                        const std::string option = value.substr(semi + 1);
                        if (option.compare(0, 5, "type=") == 0) item.type = option.substr(5);
                        else if (option.compare(0, 9, "filename=") == 0) item.filename = option.substr(9);
                        else break;
                        value.erase(semi);
                    }
                    if (!httpp::path(value).is_file()) {
                        curl_error(a, "cannot read '" + value + "'");
                        form_failed = true;
                        return false;
                    }
                    item.is_file = true;
                } else {
                    std::string content;
                    if (!read_whole(value, content)) {
                        curl_error(a, "cannot read '" + value + "'");
                        form_failed = true;
                        return false;
                    }
                    value = content;
                }
            }
            item.value = std::move(value);
            plan.form_parts.push_back(std::move(item));
            return true;
        };
        for (const std::string& text : a.form) if (!split(text, false)) return form_failed ? curl_exit_read_error : 1;
        for (const std::string& text : a.form_string) if (!split(text, true)) return 1;
        plan.has_body = true;
    } else if (!a.upload_file.empty() && a.upload_file != "-") {
        if (!httpp::path(a.upload_file).is_file() || !std::ifstream(httpp::path(a.upload_file).native(), std::ios::binary)) {
            curl_error(a, "cannot read '" + a.upload_file + "'");
            return curl_exit_read_error;
        }
        plan.upload_path = a.upload_file; // read while it is sent, never held whole in memory (ADR-0113)
        plan.has_body = true;
    } else if (!a.upload_file.empty()) { // -T -: standard input has no size known up front, so it is read whole first
        if (!read_whole(a.upload_file, plan.body)) {
            curl_error(a, "cannot read '" + a.upload_file + "'");
            return curl_exit_read_error;
        }
        plan.has_body = true;
    } else if (a.has_data()) {
        // curl joins every -d and --data-binary with '&' in the order they stand on the command line. data_order records that order;
        // the parse_complete_callback of the subcommand fills it, so it has one entry for each -d and --data-binary.
        std::size_t next_text = 0, next_binary = 0, next_encoded = 0;
        for (const data_kind kind : a.data_order) {
            const bool binary = kind == data_kind::binary;
            if (kind == data_kind::urlencoded) {
                std::string text, unreadable;
                if (!urlencoded_text(a.data_urlencode[next_encoded++], text, unreadable)) {
                    curl_error(a, "cannot read '" + unreadable + "'");
                    return curl_exit_read_error;
                }
                plan.body += (plan.body.empty() ? "" : "&") + text;
                continue;
            }
            const std::string& piece = binary ? a.data_binary[next_binary++] : a.data[next_text++];
            std::string value = piece;
            if (!piece.empty() && piece[0] == '@') { // "@file", or "@-" for standard input
                if (!read_whole(piece.substr(1), value)) {
                    curl_error(a, "cannot read '" + piece.substr(1) + "'");
                    return curl_exit_read_error;
                }
                // -d drops the line breaks of a file (as curl does); --data-binary sends it exactly as it is
                if (!binary) value.erase(std::remove_if(value.begin(), value.end(), [](char c) { return c == '\r' || c == '\n'; }), value.end());
            }
            plan.body += (plan.body.empty() ? "" : "&") + value;
        }
        if (a.get_mode) { // -G: what would have been the body is the query string, and the request has no body
            plan.query = std::move(plan.body);
            plan.body.clear();
        } else {
            plan.has_body = true;
        }
    }

    std::string write_out = a.write_out;
    if (!write_out.empty() && write_out[0] == '@') { // -w @file
        std::string text;
        if (!read_whole(write_out.substr(1), text)) {
            curl_error(a, "cannot read '" + write_out.substr(1) + "'");
            return curl_exit_read_error;
        }
        write_out = text;
    }

    if (a.dump_header == "-") {
        plan.dump_to_stdout = true;
    } else if (!a.dump_header.empty()) {
        plan.dump_file.open(httpp::path(a.dump_header).native(), std::ios::binary);
        if (!plan.dump_file) {
            curl_error(a, "cannot write '" + a.dump_header + "'");
            return curl_exit_write_error;
        }
    }

    // Each URL in turn. A failure does not stop the rest; the first failure is the exit code.
    curl_args run_args = a;
    run_args.write_out = write_out;
    int first_failure = 0;
    for (std::size_t i = 0; i < a.urls.size(); ++i) {
        int code = curl_transfer(run_args, plan, a.urls[i], i < a.outputs.size() ? a.outputs[i] : std::string());
        if (code != 0 && first_failure == 0) first_failure = code;
    }
    if (!a.cookie_jar.empty() && plan.jar) { // like curl, a jar that cannot be written is a warning, not a failed transfer
        try {
            if (a.cookie_jar == "-") httpp::netscape::write(*plan.jar, std::cout);
            else httpp::netscape::save(*plan.jar, httpp::path(a.cookie_jar));
        } catch (const std::runtime_error& e) {
            curl_error(a, e.what());
        }
    }
    return first_failure;
}

// --- `httpp py ...`: hand the rest to the Python half ---

// The directory of this executable, with a trailing separator, or "" if it cannot be told.
std::string exe_dir(const char* argv0) {
    std::string path;
#if defined(_WIN32)
    char buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof buf));
    if (n > 0 && n < sizeof buf) path.assign(buf, n);
#elif defined(__APPLE__)
    char buf[4096];
    uint32_t size = sizeof buf;
    if (_NSGetExecutablePath(buf, &size) == 0) path = buf;
#else
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n > 0) path.assign(buf, static_cast<std::size_t>(n));
#endif
    if (path.empty() && argv0 && std::strchr(argv0, '/')) path = argv0;
    std::size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}

bool is_executable_file(const std::string& file) { return httpp::path(file).is_executable(); }

#ifdef _WIN32
// One argument in the form CommandLineToArgvW and the C runtime read back (the CRT does not quote for us).
std::string quote_windows_arg(const std::string& arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) return arg;
    std::string out = "\"";
    std::size_t backslashes = 0;
    for (char c : arg) {
        if (c == '\\') {
            ++backslashes;
        } else if (c == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out += '"';
            backslashes = 0;
        } else {
            out.append(backslashes, '\\');
            out += c;
            backslashes = 0;
        }
    }
    out.append(backslashes * 2, '\\');
    out += '"';
    return out;
}
#endif

// Runs `python -m httpp py <args>`; returns the exit code (on POSIX it only returns when the interpreter could not be started).
// Which Python: $HTTPP_PYTHON (httpp/httpp_cli.py sets it to its own interpreter when it starts this executable), else python3 or python
// next to this executable (an SDK install has none), else python3 or python on PATH.
int run_python(const char* argv0, const std::vector<std::string>& args) {
    std::vector<std::string> candidates;
    const std::string from_environment = httpp::env::first({"HTTPP_PYTHON"});
    if (!from_environment.empty()) candidates.push_back(from_environment);
    const std::string dir = exe_dir(argv0);
    if (!dir.empty()) {
#ifdef _WIN32
        candidates.push_back(dir + "python.exe");
#else
        candidates.push_back(dir + "python3");
        candidates.push_back(dir + "python");
#endif
    }
    for (const char* name : {"python3", "python"}) candidates.push_back(name);

    for (const std::string& py : candidates) {
        const bool bare = py.find_first_of("/\\") == std::string::npos;  // a bare name is looked up on PATH
        if (!bare && !is_executable_file(py)) {
            if (!from_environment.empty() && py == from_environment) return fail("HTTPP_PYTHON is set to '" + py + "', which is not an executable file");
            continue;
        }
        std::vector<std::string> argv_store{py, "-m", "httpp", "py"};
        argv_store.insert(argv_store.end(), args.begin(), args.end());
#ifdef _WIN32
        std::vector<std::string> quoted;
        for (const std::string& a : argv_store) quoted.push_back(quote_windows_arg(a));
        std::vector<const char*> argv_c;
        for (const std::string& a : quoted) argv_c.push_back(a.c_str());
        argv_c.push_back(nullptr);
        intptr_t code = bare ? _spawnvp(_P_WAIT, py.c_str(), argv_c.data()) : _spawnv(_P_WAIT, py.c_str(), argv_c.data());
        if (code == -1) continue;
        return static_cast<int>(code);
#else
        std::vector<char*> argv_c;
        for (std::string& a : argv_store) argv_c.push_back(&a[0]);
        argv_c.push_back(nullptr);
        if (bare) ::execvp(py.c_str(), argv_c.data());
        else ::execv(py.c_str(), argv_c.data());
        // exec failed (not found, not permitted): try the next candidate
#endif
    }
    std::cerr << "httpp: error: py commands need a Python with httpp installed (pip install httpp); none was found.\n"
                 "Set HTTPP_PYTHON to the interpreter to use." << std::endl;
    return 1;
}

} // namespace

int main(int argc, char** argv) {
    // `py` and the two names that used to be top-level Python commands are decided before the parser sees anything, so the
    // arguments of a Python command reach Python untouched (even `--help`, even a value that looks like one of our options).
    if (argc >= 2) {
        const std::string first = argv[1];
        if (first == "py") {
            std::vector<std::string> rest(argv + 2, argv + argc);
            if (rest.empty()) {
                std::cerr << "usage: httpp py COMMAND [ARGS...]\n"
                             "Python commands: run, path. Try: httpp py --help" << std::endl;
                return 2;
            }
            return run_python(argv[0], rest);
        }
        if (first == "run" || first == "path") {
            std::cerr << "httpp: '" << first << "' is a Python command: use `httpp py " << first << "`" << std::endl;
            return 2;
        }
    }

    CLI::App app{"httpp: a lightweight HTTP client + server toolkit."};
    app.set_version_flag("--version", std::string("httpp ") + k_version);
    app.require_subcommand(0, 1);
    app.footer("Python commands need a Python with httpp installed and go behind py, for example:\n"
               "httpp py run main:app --reload\n"
               "httpp py path --include-dir\n"
               "httpp py --help");

    // server
    server_args sv;
    auto* c_server = app.add_subcommand("server", "Serve a directory over HTTP, like `python -m http.server`.");
    c_server->add_option("directory", sv.directory, "The folder to serve")->capture_default_str();
    c_server->add_option("--host", sv.host, "Use 127.0.0.1 to keep it on this computer (the default is every interface, and there is no login)")->capture_default_str();
    c_server->add_option("--port,-p", sv.port, "0 lets the system choose a free port (the address printed at start says which)")->check(CLI::Range(0, 65535))->capture_default_str();
    c_server->add_flag("--hidden", sv.hidden, "Serve names that start with a dot too (otherwise they answer 404)");
    c_server->add_flag("--no-dates", sv.no_dates, "Send no file times: no Last-Modified and no ETag (every answer says Cache-Control: no-cache)");
    c_server->add_flag("--no-banner", sv.no_banner, "Do not print the banner on a terminal");
    add_tls_options(c_server, sv.tls);
    c_server->add_option("--shutdown-timeout", sv.grace, "On Ctrl+C or SIGTERM, how long requests in progress may take to finish")
        ->check(CLI::NonNegativeNumber)->capture_default_str()->type_name("SECONDS");
    c_server->add_option("--log-level", sv.log_level, "What goes to stderr: info is the address and one line per request, off is nothing")
        ->check(CLI::IsMember(k_log_levels))->capture_default_str();

    // browse
    browse_args b;
    auto* c_browse = app.add_subcommand("browse", "Browse a directory in the web browser (read-only: list, open, download).");
    c_browse->add_option("directory", b.directory, "The folder to browse")->capture_default_str();
    c_browse->add_option("--host", b.host, "Use 0.0.0.0 to share on every interface (there is no login)")->capture_default_str();
    c_browse->add_option("--port,-p", b.port, "0 lets the system choose a free port (the address printed at start says which)")->check(CLI::Range(0, 65535))->capture_default_str();
    c_browse->add_option("--title", b.title)->capture_default_str();
    c_browse->add_option("--theme", b.theme)->check(CLI::IsMember({"auto", "light", "dark"}))->capture_default_str();
    c_browse->add_option("--accent", b.accent, "Accent colour")->type_name("#RRGGBB");
    c_browse->add_flag("--no-search", b.no_search, "Hide the filter box");
    c_browse->add_flag("--hidden", b.hidden, "List and serve names that start with a dot");
    c_browse->add_flag("--safe", b.safe, "Only download html and svg files, never show them (default: shown, sandboxed so no script runs and nothing outside is fetched)");
    c_browse->add_flag("--no-zip", b.no_zip, "Do not offer selecting files and downloading them as one ZIP (it is on here; the library default is off)");
    c_browse->add_flag("--no-dates", b.no_dates, "Show and send no file times: no Modified column, no sort by date, no Last-Modified or ETag, ZIP entries dated 1980-01-01");
    c_browse->add_flag("--no-banner", b.no_banner, "Do not print the banner on a terminal");
    add_tls_options(c_browse, b.tls);
    c_browse->add_flag("--no-powered-by", b.no_powered_by, "Hide the \"Powered by httpp\" line at the bottom of the page");
    c_browse->add_option("--max-entries", b.max_entries, "Longest folder listing")->check(CLI::PositiveNumber)->capture_default_str()->type_name("N");
    c_browse->add_option("--view", b.view)->check(CLI::IsMember({"list", "grid"}))->capture_default_str();
    c_browse->add_option("--sort", b.sort)->check(CLI::IsMember({"name", "size", "date"}))->capture_default_str();
    c_browse->add_option("--log-level", b.log_level, "What goes to stderr: info is the address and one line per request, off is nothing")
        ->check(CLI::IsMember(k_log_levels))->capture_default_str();
    c_browse->add_option("--shutdown-timeout", b.grace, "On Ctrl+C or SIGTERM, how long requests in progress may take to finish")
        ->check(CLI::NonNegativeNumber)->capture_default_str()->type_name("SECONDS");

    // download
    download_args dl;
    auto* c_download = app.add_subcommand("download", "Download a URL (to stdout, or a file with -o).");
    c_download->add_option("url", dl.url)->required();
    c_download->add_option("--output,-o", dl.output, "Save to this file (shows a progress bar) instead of printing to stdout");
    c_download->add_flag("--quiet,-q", dl.quiet, "Suppress the progress bar (with -o) and the retry warnings");
    c_download->add_option("--retry", dl.retry, "Try again up to NUM times after a timeout or a 408, 429, 500, 502, 503 or 504")->check(CLI::Range(0, 1000000))->type_name("NUM");
    c_download->add_option("--retry-delay", dl.retry_delay, "Seconds between retries (default 1, 2, 4, ... up to 600)")->check(CLI::Range(0L, 86400L))->type_name("SECONDS");
    c_download->add_flag("--retry-connrefused", dl.retry_connrefused, "Also retry when the connection fails (a refused connection, a failed lookup)");

    // curl
    curl_args ca;
    auto* c_curl = app.add_subcommand("curl", "Make requests (a curl-like subset: -X -H -b -c -j -d --data-binary --data-urlencode -G -r -o -O -f -s -S -i -I -v -L -m -u -A -e -w -T -F -D -d @file -N --max-filesize --compressed --retry --url; several URLs).");
    // Not ->required(): a missing URL is reported below the way curl does (exit code 2), not as a CLI11 usage error.
    // "URL", not "url": CLI11 refuses a positional and an option with the same name, and --url is an option
    c_curl->add_option("URL", ca.urls, "URL (several are fetched in turn; a failure does not stop the rest, the first one sets the exit code)");
    c_curl->set_version_flag("--version,-V", std::string("httpp curl ") + k_version + " compatible with curl " + k_curl_compat_version);
    c_curl->add_option("--request,-X", ca.method, "HTTP method (default: GET, or POST if -d is given, PUT with -T, HEAD with -I)");
    c_curl->add_option("--header,-H", ca.headers, "Extra header 'Name: value' (repeatable)")->type_name("HEADER")->allow_extra_args(false);
    auto* o_data = c_curl->add_option("--data,-d", ca.data, "Request body (repeatable: joined with '&'; '@file' reads a file without its line breaks, '@-' stdin)")->allow_extra_args(false);
    auto* o_data_binary = c_curl->add_option("--data-binary", ca.data_binary, "Like -d, but '@file' and '@-' are sent exactly as they are, line breaks included")->allow_extra_args(false);
    auto* o_data_urlencode = c_curl->add_option("--data-urlencode", ca.data_urlencode, "Like -d, but the content is percent-encoded: 'content', '=content', 'name=content' (only the content is encoded), '@file' or 'name@file' (the whole file is encoded)")->type_name("DATA")->allow_extra_args(false);
    // -d, --data-binary and --data-urlencode are joined in the order they were given; CLI11 keeps one list per option, so the order is read back from the parse order
    c_curl->parse_complete_callback([&ca, c_curl, o_data, o_data_binary, o_data_urlencode] {
        ca.data_order.clear();
        for (const CLI::Option* option : c_curl->parse_order()) {
            if (option == o_data) ca.data_order.push_back(data_kind::text);
            else if (option == o_data_binary) ca.data_order.push_back(data_kind::binary);
            else if (option == o_data_urlencode) ca.data_order.push_back(data_kind::urlencoded);
        }
    });
    c_curl->add_flag("--get,-G", ca.get_mode, "Put the data of -d, --data-binary and --data-urlencode in the URL's query string and send the request without a body (GET, or HEAD with -I)");
    c_curl->add_option("--range,-r", ca.range, "Ask for this part of the answer: sent as 'Range: bytes=RANGE', for example 0-99, 100- or -50 (an explicit -H wins)")->type_name("RANGE");
    c_curl->add_option("--max-filesize", ca.max_filesize, "Fail with exit code 63 when the answer is bigger than this (K, M and G count 1024): an announced Content-Length is refused before anything is written, a body that is too long is cut off when it goes to stdout")->transform(CLI::AsSizeValue(false))->type_name("BYTES");
    c_curl->add_option("--url", ca.url_options, "A URL given as an option; it is fetched after the URLs given as arguments (repeatable)")->type_name("URL")->allow_extra_args(false);
    c_curl->add_flag("--no-buffer,-N", ca.no_buffer, "Accepted for curl scripts: the body is always written as it arrives");
    c_curl->add_option("--cookie,-b", ca.cookies, "Send these cookies: 'name=value; ...', or (no '=') load a Netscape cookie file. A cookie file turns the cookie engine on (repeatable)")->type_name("DATA|FILE")->allow_extra_args(false);
    c_curl->add_flag("--junk-session-cookies,-j", ca.junk_session_cookies, "Ignore the session cookies (the ones with no expiry) of the cookie files given with -b; those the servers set during this run are kept");
    c_curl->add_option("--cookie-jar,-c", ca.cookie_jar, "Keep the cookies the servers set (redirects included) and write them to this Netscape cookie file at the end ('-' is stdout)")->type_name("FILE");
    c_curl->add_option("--output,-o", ca.outputs, "Write the response body to this file instead of stdout (repeatable: the n-th file goes with the n-th URL)")->allow_extra_args(false);
    c_curl->add_flag("--remote-name,-O", ca.remote_name, "Write the body to a file named after the end of the URL path (for URLs without -o)");
    c_curl->add_flag("--silent,-s", ca.silent, "Hide the error line and the retry warnings");
    c_curl->add_flag("--show-error,-S", ca.show_error, "With -s: show the error line anyway");
    c_curl->add_option("--write-out,-w", ca.write_out, "After each transfer print FORMAT: %{http_code} %{content_type} %{size_download} %{exitcode} %{errormsg} %{url}, \\n \\t; '@file' reads it from a file")->type_name("FORMAT");
    c_curl->add_option("--upload-file,-T", ca.upload_file, "Send this file ('-' is stdin) with PUT, read while it is sent; a URL ending in '/' gets the file name added")->type_name("FILE");
    c_curl->add_option("--form,-F", ca.form, "Send a multipart/form-data body (repeatable): 'name=value', 'name=@file[;type=T][;filename=F]' to upload a file, 'name=<file' for the text of a file")->type_name("NAME=CONTENT")->allow_extra_args(false);
    c_curl->add_option("--form-string", ca.form_string, "Like -F name=value, but a value that starts with '@' or '<' is text, not a file (repeatable)")->type_name("NAME=VALUE")->allow_extra_args(false);
    c_curl->add_flag("--progress-bar,-#", ca.progress_bar, "Show a progress bar on stderr while a file of -F or -T is sent");
    c_curl->add_option("--dump-header,-D", ca.dump_header, "Write the status line and headers of each answer to this file ('-' is stdout)")->type_name("FILE");
    c_curl->add_flag("--compressed", ca.compressed, "Accepted for curl scripts: it changes nothing, the answer is written as it arrives and the request asks for 'Accept-Encoding: identity' (an explicit -H wins)");
    c_curl->add_option("--retry", ca.retry, "Try again up to NUM times after a timeout or a 408, 429, 500, 502, 503 or 504")->check(CLI::Range(0, 1000000))->type_name("NUM");
    c_curl->add_option("--retry-delay", ca.retry_delay, "Seconds between retries (default 1, 2, 4, ... up to 600)")->check(CLI::Range(0L, 86400L))->type_name("SECONDS");
    c_curl->add_flag("--retry-connrefused", ca.retry_connrefused, "Also retry when the connection fails (a refused connection, a failed lookup)");
    auto* curl_fail_opt = c_curl->add_flag("--fail,-f", ca.fail, "Exit with 22 and print nothing when the status is 400 or more");
    c_curl->add_flag("--fail-with-body", ca.fail_with_body, "Like -f (exit 22 when the status is 400 or more), but the body is still shown or saved")->excludes(curl_fail_opt);
    c_curl->add_flag("--insecure,-k", ca.insecure, "https: do not check the server's certificate");
    c_curl->add_option("--cacert", ca.cacert, "https: trust the CA certificates in this PEM file instead of the system's (ignored with -k)")->type_name("FILE");
    c_curl->add_option("--output-dir", ca.output_dir, "Put the files of -o and -O in this folder (a name that is an absolute path stays where it is)")->type_name("DIR");
    c_curl->add_flag("--create-dirs", ca.create_dirs, "Create the folders above an -o or -O file when they are missing");
    c_curl->add_flag("--remote-header-name,-J", ca.remote_header_name, "With -O: name the file after the answer's Content-Disposition filename instead of the URL (never replaces a file that exists)");
    c_curl->add_option("--json", ca.json, "Send this JSON as the body with Content-Type and Accept application/json ('@file' reads a file as it is; repeatable: pieces are joined without a separator)")->type_name("DATA")->allow_extra_args(false);
    c_curl->add_flag("--include,-i", ca.include_headers, "Print the status line and the response headers before the body");
    c_curl->add_flag("--head,-I", ca.head_only, "Send HEAD and print only the status line and the headers");
    c_curl->add_flag("--verbose,-v", ca.verbose, "Print the request line and the -H headers, then the response status and headers, to stderr");
    c_curl->add_flag("--location,-L", ca.location, "Follow redirects");
    c_curl->add_option("--max-time,-m", ca.max_time, "Give up when the whole transfer takes longer than this many seconds")->check(CLI::Range(1L, 2147483647L))->type_name("SECONDS");
    c_curl->add_option("--connect-timeout", ca.connect_timeout, "Give up when resolving, connecting or the TLS handshake takes longer than this many seconds")
        ->check(CLI::Range(1L, 2147483647L))->type_name("SECONDS");
    c_curl->add_option("--max-redirs", ca.max_redirs, "With -L: fail with exit code 47 after this many redirects (default 20, -1 = no limit)")
        ->check(CLI::Range(-1, 2147483647))->type_name("NUM");
    c_curl->add_option("--user-agent,-A", ca.user_agent, "Send this User-Agent (an explicit -H wins)")->type_name("NAME");
    c_curl->add_option("--referer,-e", ca.referer, "Send this Referer (an explicit -H wins)")->type_name("URL");
    auto* curl_user_opt = c_curl->add_option("--user,-u", ca.user, "Basic authentication as 'user:password'")->type_name("USER:PASSWORD");
    auto* curl_proxy_opt = c_curl->add_option("--proxy,-x", ca.proxy, "Use this proxy: [http://][user:password@]host[:port], socks5://... or socks5h://... ('' or 'direct://' = no proxy at all). Without it the variables http_proxy, https_proxy and all_proxy are read, as curl does")->type_name("URL");
    auto* curl_noproxy_opt = c_curl->add_option("--noproxy", ca.noproxy, "Hosts that go direct, comma separated: names (with their subdomains), IPv4 addresses and a.b.c.d/n ranges, '*' for all. Replaces no_proxy")->type_name("LIST");

    // `py` exists for --help only: the real work is done before parsing.
    app.add_subcommand("py", "Python commands: run, path (need a Python with httpp installed). Everything after `py` goes to Python.");

    try {
        app.parse(argc, argv);
    } catch (const CLI::ParseError& e) {
        int code = app.exit(e);
        return code == 0 ? 0 : 2;
    }

    if (c_server->parsed()) return cmd_server(sv);
    if (c_browse->parsed()) return cmd_browse(b);
    if (c_download->parsed()) return cmd_download(dl);
    if (c_curl->parsed()) {
        ca.urls.insert(ca.urls.end(), ca.url_options.begin(), ca.url_options.end());
        if (ca.urls.empty()) { // curl: bare `curl` only points at --help, with other options it also says what is missing
            if (argc > 2) std::cerr << "httpp curl: no URL specified\n";
            std::cerr << "httpp curl: try 'httpp curl --help' for more information" << std::endl;
            return 2;
        }
        ca.has_user = curl_user_opt->count() > 0;
        ca.has_proxy = curl_proxy_opt->count() > 0;
        ca.has_noproxy = curl_noproxy_opt->count() > 0;
        return cmd_curl(ca);
    }

    std::cout << app.help() << std::flush;
    return 1;
}
