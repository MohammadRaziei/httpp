// `httpp curl` (ADR-0077, ADR-0124, ADR-0128).

#include "internal/http_reason.hpp"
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

std::string trim_ws(const std::string& s) {
    const char* ws = " \t\r\n";
    std::size_t b = s.find_first_not_of(ws);
    if (b == std::string::npos) return std::string();
    return s.substr(b, s.find_last_not_of(ws) - b + 1);
}

// The status line of an answer: "HTTP/1.1 200 OK". The engine speaks HTTP/1.1 and the response carries neither a version nor the
// reason phrase the server sent, so the phrase is the standard one of the code (the one the httpp server sends, and what curl
// shows for any usual server); a code without a standard phrase gets none: "HTTP/1.1 299".
std::string status_line(int status) {
    std::string out = "HTTP/1.1 " + std::to_string(status);
    const std::string reason = httpp::detail::known_reason(status);
    if (!reason.empty()) out += " " + reason;
    return out;
}

// The status line and the headers of a response, ended by an empty line, the way they come off the wire.
std::string head_text(const httpp::response& res) {
    std::string out = status_line(res.status) + "\r\n";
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

// -v: the head of the request as the library wrote it, one "> " line each, ending with a bare ">". The login of Authorization and
// Proxy-Authorization is not shown (their scheme is): a -v log is the kind of text that gets pasted into a bug report.
void print_request_head(std::string_view head) {
    std::size_t pos = 0;
    while (pos < head.size()) {
        std::size_t end = head.find("\r\n", pos);
        if (end == std::string_view::npos) end = head.size();
        const std::string_view line = head.substr(pos, end - pos);
        pos = end + 2;
        if (line.empty()) {
            std::cerr << ">" << std::endl;
            continue;
        }
        const std::size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            const std::string name(line.substr(0, colon));
            if (same_header_name(name, "Authorization") || same_header_name(name, "Proxy-Authorization")) {
                const std::string value = trim_ws(std::string(line.substr(colon + 1)));
                const std::size_t space = value.find(' ');
                const std::string scheme = space == std::string::npos ? std::string() : value.substr(0, space + 1);
                std::cerr << "> " << name << ": " << scheme << "[redacted]\n";
                continue;
            }
        }
        std::cerr << "> " << line << "\n";
    }
}

// Which option a piece of data came from, and the piece: curl joins them all with '&' in the order they stand on the command line.
enum class data_kind { text, binary, urlencoded };
struct data_piece {
    data_kind kind;
    std::string text; // as typed: "@file" and the forms of --data-urlencode are resolved when the body is made
};

// Everything `httpp curl` takes from the command line.
struct curl_args {
    std::vector<std::string> urls;
    std::vector<std::string> outputs; // every -o; the n-th goes with the n-th URL
    std::string method, user, user_agent, referer, write_out, upload_file, dump_header;
    std::vector<std::string> headers;
    std::vector<std::string> cookies; // every -b: "name=value; ..." to send, or (no '=') a Netscape cookie file to load
    std::string cookie_jar;           // -c: write the cookies to this file when the transfer ends ('-' is stdout)
    bool junk_session_cookies = false; // -j: the session cookies of a -b file are not used
    std::vector<std::string> data, data_binary, data_urlencode; // what CLI11 collects for -d, --data-binary and --data-urlencode (one list for each option); only read to fill data_pieces
    std::vector<data_piece> data_pieces; // all of them in command-line order: -d drops the line breaks of an "@file", --data-binary keeps them, --data-urlencode encodes (see urlencoded_text)
    std::string proxy, noproxy;   // -x, --noproxy
    std::string cacert, output_dir; // --cacert, --output-dir
    std::vector<std::string> json;  // every --json; joined without a separator
    std::vector<std::string> form;        // every -F: name=value, name=@file[;type=T][;filename=F], name=<file
    std::vector<std::string> form_string; // every --form-string: name=value, the value is never read as a file
    bool progress_bar = false;    // -#: a progress bar on stderr while a file is sent
    bool has_data() const { return !data_pieces.empty(); }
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
            // -T FILE is read while it is sent. curl sends no Content-Type of its own for -T, and neither does this command: the
            // library takes the type from the file name, and -H "Content-Type: ..." (in plan.sent, set above) overrules it. It used
            // to send the urlencoded form type, which made a server read an uploaded file as form fields (ADR-0132).
            req.body_file(httpp::path(plan.upload_path));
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
        // -v: the request is shown when it is about to be written (after the connection lines, as curl does), not before anything has
        // happened; a lookup that fails never gets as far as "> GET". What is shown is the head the library hands to the trace, so it
        // is what goes out: Host, Accept and the rest included (ADR-0133).
        bool request_shown = false;
        const auto on_trace = [&](httpp::trace_step step, std::string_view detail) {
            switch (step) {
            case httpp::trace_step::resolved: std::cerr << "* Resolved " << detail << "\n"; break;
            case httpp::trace_step::connected: std::cerr << "* Connected to " << detail << "\n"; break;
            case httpp::trace_step::reused: std::cerr << "* Re-using the connection to " << detail << "\n"; break;
            case httpp::trace_step::tls_established: std::cerr << "* TLS handshake done (" << detail << ")\n"; break;
            case httpp::trace_step::sending:
                if (!request_shown) { request_shown = true; print_request_head(detail); } // later hops (redirects, retries) are not shown again
                break;
            }
        };
        if (a.verbose && !malformed && proxy) {
            std::cerr << "* Uses proxy " << httpp::url_scheme(*proxy) << "://" << httpp::url_host(*proxy) << ":" << proxy->effective_port() << "\n"; // without the login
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
                std::cerr << "< " << status_line(head.status) << "\n";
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
        // curl joins every -d, --data-binary and --data-urlencode with '&' in the order they stand on the command line (data_pieces).
        for (const data_piece& piece : a.data_pieces) {
            std::string value = piece.text;
            if (piece.kind == data_kind::urlencoded) {
                std::string unreadable;
                if (!urlencoded_text(piece.text, value, unreadable)) {
                    curl_error(a, "cannot read '" + unreadable + "'");
                    return curl_exit_read_error;
                }
            } else if (!piece.text.empty() && piece.text[0] == '@') { // "@file", or "@-" for standard input
                if (!read_whole(piece.text.substr(1), value)) {
                    curl_error(a, "cannot read '" + piece.text.substr(1) + "'");
                    return curl_exit_read_error;
                }
                // -d drops the line breaks of a file (as curl does); --data-binary sends it exactly as it is
                if (piece.kind == data_kind::text) value.erase(std::remove_if(value.begin(), value.end(), [](char c) { return c == '\r' || c == '\n'; }), value.end());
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

class curl_command final : public command {
public:
    int run(int argc) override {
        ca_.urls.insert(ca_.urls.end(), ca_.url_options.begin(), ca_.url_options.end());
        if (ca_.urls.empty()) { // curl: bare `curl` only points at --help, with other options it also says what is missing
            if (argc > 2) std::cerr << "httpp curl: no URL specified\n";
            std::cerr << "httpp curl: try 'httpp curl --help' for more information" << std::endl;
            return 2;
        }
        ca_.has_user = user_opt_->count() > 0;
        ca_.has_proxy = proxy_opt_->count() > 0;
        ca_.has_noproxy = noproxy_opt_->count() > 0;
        return cmd_curl(ca_);
    }

protected:
    CLI::App* define(CLI::App& app) override {
    auto* c_curl = app.add_subcommand("curl", "Make requests (a curl-like subset: -X -H -b -c -j -d --data-binary --data-urlencode -G -r -o -O -f -s -S -i -I -v -L -m -u -A -e -w -T -F -D -d @file -N --max-filesize --compressed --retry --url; several URLs).");
    // Not ->required(): a missing URL is reported below the way curl does (exit code 2), not as a CLI11 usage error.
    // "URL", not "url": CLI11 refuses a positional and an option with the same name, and --url is an option
    c_curl->add_option("URL", ca_.urls, "URL (several are fetched in turn; a failure does not stop the rest, the first one sets the exit code)");
    c_curl->set_version_flag("--version,-V", std::string("httpp curl ") + k_version + " compatible with curl " + k_curl_compat_version);
    c_curl->add_option("--request,-X", ca_.method, "HTTP method (default: GET, or POST if -d is given, PUT with -T, HEAD with -I)");
    c_curl->add_option("--header,-H", ca_.headers, "Extra header 'Name: value' (repeatable)")->type_name("HEADER")->allow_extra_args(false);
    auto* o_data = c_curl->add_option("--data,-d", ca_.data, "Request body (repeatable: joined with '&'; '@file' reads a file without its line breaks, '@-' stdin)")->allow_extra_args(false);
    auto* o_data_binary = c_curl->add_option("--data-binary", ca_.data_binary, "Like -d, but '@file' and '@-' are sent exactly as they are, line breaks included")->allow_extra_args(false);
    auto* o_data_urlencode = c_curl->add_option("--data-urlencode", ca_.data_urlencode, "Like -d, but the content is percent-encoded: 'content', '=content', 'name=content' (only the content is encoded), '@file' or 'name@file' (the whole file is encoded)")->type_name("DATA")->allow_extra_args(false);
    // -d, --data-binary and --data-urlencode are joined in the order they were given; CLI11 keeps one list per option, so the pieces are put
    // in one list here, in the order the options were parsed
    c_curl->parse_complete_callback([this, c_curl, o_data, o_data_binary, o_data_urlencode] {
        ca_.data_pieces.clear();
        std::size_t next_text = 0, next_binary = 0, next_encoded = 0;
        for (const CLI::Option* option : c_curl->parse_order()) {
            if (option == o_data) ca_.data_pieces.push_back({data_kind::text, ca_.data[next_text++]});
            else if (option == o_data_binary) ca_.data_pieces.push_back({data_kind::binary, ca_.data_binary[next_binary++]});
            else if (option == o_data_urlencode) ca_.data_pieces.push_back({data_kind::urlencoded, ca_.data_urlencode[next_encoded++]});
        }
    });
    c_curl->add_flag("--get,-G", ca_.get_mode, "Put the data of -d, --data-binary and --data-urlencode in the URL's query string and send the request without a body (GET, or HEAD with -I)");
    c_curl->add_option("--range,-r", ca_.range, "Ask for this part of the answer: sent as 'Range: bytes=RANGE', for example 0-99, 100- or -50 (an explicit -H wins)")->type_name("RANGE");
    c_curl->add_option("--max-filesize", ca_.max_filesize, "Fail with exit code 63 when the answer is bigger than this (K, M and G count 1024): an announced Content-Length is refused before anything is written, a body that is too long is cut off when it goes to stdout")->transform(CLI::AsSizeValue(false))->type_name("BYTES");
    c_curl->add_option("--url", ca_.url_options, "A URL given as an option; it is fetched after the URLs given as arguments (repeatable)")->type_name("URL")->allow_extra_args(false);
    c_curl->add_flag("--no-buffer,-N", ca_.no_buffer, "Accepted for curl scripts: the body is always written as it arrives");
    c_curl->add_option("--cookie,-b", ca_.cookies, "Send these cookies: 'name=value; ...', or (no '=') load a Netscape cookie file. A cookie file turns the cookie engine on (repeatable)")->type_name("DATA|FILE")->allow_extra_args(false);
    c_curl->add_flag("--junk-session-cookies,-j", ca_.junk_session_cookies, "Ignore the session cookies (the ones with no expiry) of the cookie files given with -b; those the servers set during this run are kept");
    c_curl->add_option("--cookie-jar,-c", ca_.cookie_jar, "Keep the cookies the servers set (redirects included) and write them to this Netscape cookie file at the end ('-' is stdout)")->type_name("FILE");
    c_curl->add_option("--output,-o", ca_.outputs, "Write the response body to this file instead of stdout (repeatable: the n-th file goes with the n-th URL)")->allow_extra_args(false);
    c_curl->add_flag("--remote-name,-O", ca_.remote_name, "Write the body to a file named after the end of the URL path (for URLs without -o)");
    c_curl->add_flag("--silent,-s", ca_.silent, "Hide the error line and the retry warnings");
    c_curl->add_flag("--show-error,-S", ca_.show_error, "With -s: show the error line anyway");
    c_curl->add_option("--write-out,-w", ca_.write_out, "After each transfer print FORMAT: %{http_code} %{content_type} %{size_download} %{exitcode} %{errormsg} %{url}, \\n \\t; '@file' reads it from a file")->type_name("FORMAT");
    c_curl->add_option("--upload-file,-T", ca_.upload_file, "Send this file ('-' is stdin) with PUT, read while it is sent; a URL ending in '/' gets the file name added")->type_name("FILE");
    c_curl->add_option("--form,-F", ca_.form, "Send a multipart/form-data body (repeatable): 'name=value', 'name=@file[;type=T][;filename=F]' to upload a file, 'name=<file' for the text of a file")->type_name("NAME=CONTENT")->allow_extra_args(false);
    c_curl->add_option("--form-string", ca_.form_string, "Like -F name=value, but a value that starts with '@' or '<' is text, not a file (repeatable)")->type_name("NAME=VALUE")->allow_extra_args(false);
    c_curl->add_flag("--progress-bar,-#", ca_.progress_bar, "Show a progress bar on stderr while a file of -F or -T is sent");
    c_curl->add_option("--dump-header,-D", ca_.dump_header, "Write the status line and headers of each answer to this file ('-' is stdout)")->type_name("FILE");
    c_curl->add_flag("--compressed", ca_.compressed, "Accepted for curl scripts: it changes nothing, the answer is written as it arrives and the request asks for 'Accept-Encoding: identity' (an explicit -H wins)");
    c_curl->add_option("--retry", ca_.retry, "Try again up to NUM times after a timeout or a 408, 429, 500, 502, 503 or 504")->check(CLI::Range(0, 1000000))->type_name("NUM");
    c_curl->add_option("--retry-delay", ca_.retry_delay, "Seconds between retries (default 1, 2, 4, ... up to 600)")->check(CLI::Range(0L, 86400L))->type_name("SECONDS");
    c_curl->add_flag("--retry-connrefused", ca_.retry_connrefused, "Also retry when the connection fails (a refused connection, a failed lookup)");
    auto* curl_fail_opt = c_curl->add_flag("--fail,-f", ca_.fail, "Exit with 22 and print nothing when the status is 400 or more");
    c_curl->add_flag("--fail-with-body", ca_.fail_with_body, "Like -f (exit 22 when the status is 400 or more), but the body is still shown or saved")->excludes(curl_fail_opt);
    c_curl->add_flag("--insecure,-k", ca_.insecure, "https: do not check the server's certificate");
    c_curl->add_option("--cacert", ca_.cacert, "https: trust the CA certificates in this PEM file instead of the system's (ignored with -k)")->type_name("FILE");
    c_curl->add_option("--output-dir", ca_.output_dir, "Put the files of -o and -O in this folder (a name that is an absolute path stays where it is)")->type_name("DIR");
    c_curl->add_flag("--create-dirs", ca_.create_dirs, "Create the folders above an -o or -O file when they are missing");
    c_curl->add_flag("--remote-header-name,-J", ca_.remote_header_name, "With -O: name the file after the answer's Content-Disposition filename instead of the URL (never replaces a file that exists)");
    c_curl->add_option("--json", ca_.json, "Send this JSON as the body with Content-Type and Accept application/json ('@file' reads a file as it is; repeatable: pieces are joined without a separator)")->type_name("DATA")->allow_extra_args(false);
    c_curl->add_flag("--include,-i", ca_.include_headers, "Print the status line and the response headers before the body");
    c_curl->add_flag("--head,-I", ca_.head_only, "Send HEAD and print only the status line and the headers");
    c_curl->add_flag("--verbose,-v", ca_.verbose, "Print the request line and the -H headers, then the response status and headers, to stderr");
    c_curl->add_flag("--location,-L", ca_.location, "Follow redirects");
    c_curl->add_option("--max-time,-m", ca_.max_time, "Give up when the whole transfer takes longer than this many seconds")->check(CLI::Range(1L, 2147483647L))->type_name("SECONDS");
    c_curl->add_option("--connect-timeout", ca_.connect_timeout, "Give up when resolving, connecting or the TLS handshake takes longer than this many seconds")
        ->check(CLI::Range(1L, 2147483647L))->type_name("SECONDS");
    c_curl->add_option("--max-redirs", ca_.max_redirs, "With -L: fail with exit code 47 after this many redirects (default 20, -1 = no limit)")
        ->check(CLI::Range(-1, 2147483647))->type_name("NUM");
    c_curl->add_option("--user-agent,-A", ca_.user_agent, "Send this User-Agent (an explicit -H wins)")->type_name("NAME");
    c_curl->add_option("--referer,-e", ca_.referer, "Send this Referer (an explicit -H wins)")->type_name("URL");
    user_opt_ = c_curl->add_option("--user,-u", ca_.user, "Basic authentication as 'user:password'")->type_name("USER:PASSWORD");
    proxy_opt_ = c_curl->add_option("--proxy,-x", ca_.proxy, "Use this proxy: [http://][user:password@]host[:port], socks5://... or socks5h://... ('' or 'direct://' = no proxy at all). Without it the variables http_proxy, https_proxy and all_proxy are read, as curl does")->type_name("URL");
    noproxy_opt_ = c_curl->add_option("--noproxy", ca_.noproxy, "Hosts that go direct, comma separated: names (with their subdomains), IPv4 addresses and a.b.c.d/n ranges, '*' for all. Replaces no_proxy")->type_name("LIST");
        return c_curl;
    }

private:
    curl_args ca_;
    CLI::Option* user_opt_ = nullptr;
    CLI::Option* proxy_opt_ = nullptr;
    CLI::Option* noproxy_opt_ = nullptr;
};

} // namespace

std::unique_ptr<command> make_curl_command() { return std::make_unique<curl_command>(); }

} // namespace httpp_cli
