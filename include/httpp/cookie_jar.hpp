// httpp::cookie_jar (ADR-0120): the cookies a client has received, kept and sent back as RFC 6265 describes. Three small pieces, one job each:
//
//   stored_cookie   a cookie as a server sent it and the jar keeps it (domain, path, expiry, flags). A plain value: no rules, no behaviour.
//   cookie_jar      stores what `Set-Cookie` headers say and answers "which cookies go to this place now". It knows nothing about files or URLs.
//   httpp::netscape reads and writes the Netscape cookie-file format (curl's -b / -c) from and to a jar. The jar does not know the format,
//                   so another format (or a database) is another module, not a change here.
//
// A request takes a jar by shared_ptr (request::cookie_jar), so several requests and clients can share one; every member is thread-safe.
//
//     auto jar = std::make_shared<httpp::cookie_jar>();
//     httpp::netscape::load(*jar, "cookies.txt");
//     httpp::request("https://example.com/login").cookie_jar(jar).run();   // Set-Cookie of the answer (and of every redirect) is kept
//     httpp::netscape::save(*jar, "cookies.txt");
//
// Not done, on purpose: a public-suffix list (a `Domain` with no dot is refused, which covers "com" but not "co.uk"), `SameSite` (a jar
// serves one client, not a page that embeds other sites), and the 4096-byte / 50-per-domain limits.
#pragma once

#include "httpp/export.hpp"
#include "httpp/path.hpp"

#include <chrono>
#include <cstddef>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace httpp {

// A cookie as the jar keeps it.
struct stored_cookie {
    using time_point = std::chrono::system_clock::time_point;

    std::string name, value;
    std::string domain;              // lower case, without a leading dot
    std::string path = "/";
    std::optional<time_point> expires; // empty: a session cookie, kept until the jar is dropped
    time_point created{};            // breaks ties when two cookies have paths of the same length
    bool secure = false;             // sent over https only
    bool http_only = false;          // kept so that a saved file keeps it; nothing here runs scripts
    bool host_only = true;           // no Domain attribute: only the host that set it gets it back, not its subdomains
};

// The place a cookie is set from, or sent to.
struct cookie_scope {
    std::string host;    // the name or address of the host, no port
    std::string path = "/"; // the request path, without the query
    bool secure = false; // the connection is https
};

class cookie_jar {
public:
    using clock = std::chrono::system_clock;

    HTTPP_API cookie_jar();
    HTTPP_API ~cookie_jar();
    cookie_jar(const cookie_jar&) = delete;            // a jar is shared, not copied
    cookie_jar& operator=(const cookie_jar&) = delete;

    // Applies one `Set-Cookie` header that `from` sent. False when the jar refused it: no `name=value`, a `Domain` that `from.host` does not
    // belong to or that has no dot, or `Secure` over a connection that is not https. An already expired cookie (Max-Age <= 0, or an Expires
    // in the past) is accepted and deletes the cookie with the same name, domain and path, which is how a server logs a client out.
    HTTPP_API bool store(const cookie_scope& from, const std::string& set_cookie, clock::time_point now = clock::now());

    // Puts a cookie in as it is (a file loader uses this); one with the same name, domain and path is replaced. No rule is checked.
    HTTPP_API void add(stored_cookie cookie);

    // The value of the `Cookie` header for a request to `to`: "a=1; b=2", the longest path first, then the oldest; "" when none goes.
    HTTPP_API std::string cookie_header(const cookie_scope& to, clock::time_point now = clock::now()) const;

    HTTPP_API std::vector<stored_cookie> cookies() const; // a copy of everything held (expired ones too, until remove_expired())
    HTTPP_API std::size_t size() const;
    HTTPP_API void remove_expired(clock::time_point now = clock::now());
    HTTPP_API void remove_session_cookies(); // every cookie with no expiry: what curl's -j does to a file that was just loaded
    HTTPP_API void clear();

private:
    struct impl;
    std::unique_ptr<impl> impl_;
};

// The Netscape cookie-file format, the one curl reads with -b and writes with -c: one cookie per line, seven fields separated by a tab
//     domain  include-subdomains  path  secure  expires  name  value
// "#HttpOnly_" in front of the domain marks an HttpOnly cookie, other lines starting with '#' are comments, an expiry of 0 is a session cookie.
namespace netscape {

// Adds every well-formed, not yet expired cookie of the stream to the jar and returns how many; a line that is not a cookie is skipped.
HTTPP_API std::size_t read(cookie_jar& jar, std::istream& in, cookie_jar::clock::time_point now = cookie_jar::clock::now());
HTTPP_API void write(const cookie_jar& jar, std::ostream& out);

// The same for a file. load() throws std::runtime_error when the file cannot be opened; save() when it cannot be written.
HTTPP_API std::size_t load(cookie_jar& jar, const httpp::path& file);
HTTPP_API void save(const cookie_jar& jar, const httpp::path& file);

} // namespace netscape

} // namespace httpp
