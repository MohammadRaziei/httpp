#include "httpp/cookie_jar.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <ostream>
#include <istream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace httpp {

namespace {

using clock = cookie_jar::clock;
using time_point = clock::time_point;

// --- text helpers ---

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(std::string_view s) {
    const auto blank = [](char c) { return c == ' ' || c == '\t'; };
    while (!s.empty() && blank(s.front())) s.remove_prefix(1);
    while (!s.empty() && blank(s.back())) s.remove_suffix(1);
    return std::string(s);
}

bool all_digits(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; });
}

// --- the matching rules of RFC 6265 section 5.1 ---

bool is_ip_literal(const std::string& host) {
    if (host.find(':') != std::string::npos) return true; // IPv6
    return !host.empty() && std::all_of(host.begin(), host.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || c == '.'; });
}

// 5.1.3: the host is the domain, or ends with ".domain" and is a name, not an address.
bool domain_match(const std::string& host, const std::string& domain) {
    if (host == domain) return true;
    if (is_ip_literal(host) || host.size() <= domain.size()) return false;
    const std::size_t start = host.size() - domain.size();
    return host.compare(start, domain.size(), domain) == 0 && host[start - 1] == '.';
}

// 5.1.4: the cookie path is the request path, or a prefix of it that ends at a '/'.
bool path_match(const std::string& request_path, const std::string& cookie_path) {
    if (request_path == cookie_path) return true;
    if (request_path.size() < cookie_path.size() || request_path.compare(0, cookie_path.size(), cookie_path) != 0) return false;
    return cookie_path.back() == '/' || request_path[cookie_path.size()] == '/';
}

// 5.1.4: the directory of the request path.
std::string default_path(const std::string& request_path) {
    if (request_path.empty() || request_path[0] != '/') return "/";
    const auto last = request_path.rfind('/');
    return last == 0 ? std::string("/") : request_path.substr(0, last);
}

// --- dates ---

// Days from 1970-01-01 to a date of the proleptic Gregorian calendar (Howard Hinnant's algorithm; no timegm, so it works everywhere).
long long days_from_civil(long long y, unsigned m, unsigned d) {
    y -= m <= 2 ? 1 : 0;
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<long long>(doe) - 719468;
}

time_point from_unix(long long seconds) {
    return time_point(std::chrono::duration_cast<clock::duration>(std::chrono::seconds(seconds)));
}

long long to_unix(time_point t) {
    return std::chrono::duration_cast<std::chrono::seconds>(t.time_since_epoch()).count();
}

bool date_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == ':'; }

// 5.1.1, simplified: the tokens "hh:mm:ss", a day of the month, a month name and a year, in any order and with any separators.
std::optional<time_point> parse_date(const std::string& text) {
    static const char* const months[] = {"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"};
    int day = -1, month = -1, year = -1, hour = -1, minute = -1, second = -1;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && !date_char(text[i])) ++i;
        std::size_t j = i;
        while (j < text.size() && date_char(text[j])) ++j;
        if (j == i) break;
        const std::string token = text.substr(i, j - i);
        i = j;
        int a = 0, b = 0, c = 0;
        if (hour < 0 && std::sscanf(token.c_str(), "%d:%d:%d", &a, &b, &c) == 3) {
            hour = a; minute = b; second = c;
        } else if (day < 0 && all_digits(token) && token.size() <= 2) {
            day = std::stoi(token);
        } else if (month < 0 && token.size() >= 3 && std::isalpha(static_cast<unsigned char>(token[0]))) {
            const std::string name = lower(token.substr(0, 3));
            for (int m = 0; m < 12; ++m) if (name == months[m]) month = m + 1;
        } else if (year < 0 && all_digits(token) && token.size() >= 2 && token.size() <= 4) {
            year = std::stoi(token);
        }
    }
    if (day < 0 || month < 0 || year < 0 || hour < 0) return std::nullopt;
    if (year >= 70 && year <= 99) year += 1900;
    else if (year >= 0 && year <= 69) year += 2000;
    if (day < 1 || day > 31 || hour > 23 || minute > 59 || second > 59 || year < 1601) return std::nullopt;
    return from_unix(days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day)) * 86400 + hour * 3600 + minute * 60 + second);
}

bool expired(const stored_cookie& c, time_point now) { return c.expires && *c.expires <= now; }

bool same_key(const stored_cookie& a, const stored_cookie& b) { return a.name == b.name && a.domain == b.domain && a.path == b.path; }

// A Domain attribute is kept without its leading dot and in lower case.
std::string clean_domain(std::string domain) {
    domain = lower(trim(domain));
    if (!domain.empty() && domain.front() == '.') domain.erase(0, 1);
    return domain;
}

} // namespace

// --- cookie_jar ---

struct cookie_jar::impl {
    mutable std::mutex lock;
    std::vector<stored_cookie> items;

    // Replaces the cookie with the same name, domain and path (keeping when it was first created), or appends. The caller holds the lock.
    void put(stored_cookie c) {
        const auto it = std::find_if(items.begin(), items.end(), [&](const stored_cookie& o) { return same_key(o, c); });
        if (it == items.end()) { items.push_back(std::move(c)); return; }
        c.created = it->created;
        *it = std::move(c);
    }
    void drop(const stored_cookie& key) {
        items.erase(std::remove_if(items.begin(), items.end(), [&](const stored_cookie& o) { return same_key(o, key); }), items.end());
    }
};

cookie_jar::cookie_jar() : impl_(std::make_unique<impl>()) {}
cookie_jar::~cookie_jar() = default;

bool cookie_jar::store(const cookie_scope& from, const std::string& set_cookie, time_point now) {
    // name=value ; attribute ; attribute ...
    std::vector<std::string> parts;
    for (std::size_t start = 0;;) {
        const auto semi = set_cookie.find(';', start);
        parts.push_back(set_cookie.substr(start, semi == std::string::npos ? std::string::npos : semi - start));
        if (semi == std::string::npos) break;
        start = semi + 1;
    }
    const auto eq = parts[0].find('=');
    if (eq == std::string::npos) return false;
    stored_cookie c;
    c.name = trim(std::string_view(parts[0]).substr(0, eq));
    c.value = trim(std::string_view(parts[0]).substr(eq + 1));
    if (c.name.empty()) return false;

    std::string domain_attribute, path_attribute;
    std::optional<time_point> expires_attribute;
    std::optional<long long> max_age;
    for (std::size_t i = 1; i < parts.size(); ++i) {
        const auto sep = parts[i].find('=');
        const std::string key = lower(trim(std::string_view(parts[i]).substr(0, sep)));
        const std::string val = sep == std::string::npos ? std::string() : trim(std::string_view(parts[i]).substr(sep + 1));
        if (key == "expires") expires_attribute = parse_date(val);
        else if (key == "max-age") {
            const bool negative = !val.empty() && val[0] == '-';
            const std::string digits = negative ? val.substr(1) : val;
            if (all_digits(digits)) {
                const long long limit = 100LL * 365 * 86400; // far enough to be "never", small enough not to overflow the clock
                long long n = digits.size() > 12 ? limit : std::min(std::stoll(digits), limit);
                max_age = negative ? -n : n;
            }
        }
        else if (key == "domain") domain_attribute = clean_domain(val);
        else if (key == "path") path_attribute = val;
        else if (key == "secure") c.secure = true;
        else if (key == "httponly") c.http_only = true;
    }

    const std::string host = lower(from.host);
    if (host.empty()) return false;
    if (!domain_attribute.empty()) {
        // A Domain the host does not belong to, or a bare top-level name such as "com", would let one site set cookies for others.
        if (!domain_match(host, domain_attribute)) return false;
        if (domain_attribute != host && domain_attribute.find('.') == std::string::npos) return false;
        c.domain = domain_attribute;
        c.host_only = false;
    } else {
        c.domain = host;
        c.host_only = true;
    }
    if (c.secure && !from.secure) return false;
    c.path = !path_attribute.empty() && path_attribute[0] == '/' ? path_attribute : default_path(from.path);
    if (max_age) c.expires = *max_age <= 0 ? time_point::min() : now + std::chrono::seconds(*max_age); // Max-Age wins over Expires
    else c.expires = expires_attribute;
    c.created = now;

    std::lock_guard<std::mutex> hold(impl_->lock);
    if (expired(c, now)) impl_->drop(c); // the server's way to delete a cookie
    else impl_->put(std::move(c));
    return true;
}

void cookie_jar::add(stored_cookie cookie) {
    cookie.domain = clean_domain(std::move(cookie.domain));
    std::lock_guard<std::mutex> hold(impl_->lock);
    impl_->put(std::move(cookie));
}

std::string cookie_jar::cookie_header(const cookie_scope& to, time_point now) const {
    const std::string host = lower(to.host);
    const std::string path = to.path.empty() ? std::string("/") : to.path;
    std::vector<stored_cookie> hits;
    {
        std::lock_guard<std::mutex> hold(impl_->lock);
        for (const stored_cookie& c : impl_->items) {
            if (expired(c, now) || (c.secure && !to.secure)) continue;
            if (c.host_only ? host != c.domain : !domain_match(host, c.domain)) continue;
            if (!path_match(path, c.path)) continue;
            hits.push_back(c);
        }
    }
    // RFC 6265 5.4: the longest path first; of equal paths the one created first.
    std::stable_sort(hits.begin(), hits.end(), [](const stored_cookie& a, const stored_cookie& b) {
        return a.path.size() != b.path.size() ? a.path.size() > b.path.size() : a.created < b.created;
    });
    std::string header;
    for (const stored_cookie& c : hits) {
        if (!header.empty()) header += "; ";
        header += c.name + "=" + c.value;
    }
    return header;
}

std::vector<stored_cookie> cookie_jar::cookies() const {
    std::lock_guard<std::mutex> hold(impl_->lock);
    return impl_->items;
}

std::size_t cookie_jar::size() const {
    std::lock_guard<std::mutex> hold(impl_->lock);
    return impl_->items.size();
}

void cookie_jar::remove_expired(time_point now) {
    std::lock_guard<std::mutex> hold(impl_->lock);
    impl_->items.erase(std::remove_if(impl_->items.begin(), impl_->items.end(), [&](const stored_cookie& c) { return expired(c, now); }), impl_->items.end());
}

void cookie_jar::remove_session_cookies() {
    std::lock_guard<std::mutex> hold(impl_->lock);
    impl_->items.erase(std::remove_if(impl_->items.begin(), impl_->items.end(), [](const stored_cookie& c) { return !c.expires; }), impl_->items.end());
}

void cookie_jar::clear() {
    std::lock_guard<std::mutex> hold(impl_->lock);
    impl_->items.clear();
}

// --- the Netscape cookie-file format ---

namespace netscape {

namespace {

const std::string http_only_prefix = "#HttpOnly_";

std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> fields;
    for (std::size_t start = 0;;) {
        const auto tab = line.find('\t', start);
        fields.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
        if (tab == std::string::npos) return fields;
        start = tab + 1;
    }
}

bool is_true(const std::string& s) { return lower(s) == "true"; }

} // namespace

std::size_t read(cookie_jar& jar, std::istream& in, time_point now) {
    std::size_t added = 0;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        bool http_only = false;
        if (line.compare(0, http_only_prefix.size(), http_only_prefix) == 0) {
            http_only = true;
            line.erase(0, http_only_prefix.size());
        } else if (line.empty() || line[0] == '#') {
            continue;
        }
        const std::vector<std::string> f = split_tabs(line);
        if (f.size() < 6) continue; // a line with no name is not a cookie; a missing value is an empty one
        stored_cookie c;
        c.domain = f[0];
        c.host_only = !is_true(f[1]);
        c.path = f[2].empty() ? std::string("/") : f[2];
        c.secure = is_true(f[3]);
        c.http_only = http_only;
        c.name = f[5];
        c.value = f.size() > 6 ? f[6] : std::string();
        c.created = now;
        if (c.name.empty() || clean_domain(c.domain).empty()) continue;
        try {
            const long long seconds = std::stoll(f[4]);
            if (seconds != 0) c.expires = from_unix(seconds); // 0 is a session cookie
        } catch (const std::exception&) {
            continue;
        }
        if (expired(c, now)) continue;
        jar.add(std::move(c));
        ++added;
    }
    return added;
}

void write(const cookie_jar& jar, std::ostream& out) {
    out << "# Netscape HTTP Cookie File\n# This file was generated by httpp. Edit at your own risk.\n\n";
    for (const stored_cookie& c : jar.cookies()) {
        if (c.http_only) out << http_only_prefix;
        out << (c.host_only ? c.domain : "." + c.domain) << '\t' << (c.host_only ? "FALSE" : "TRUE") << '\t' << c.path << '\t'
            << (c.secure ? "TRUE" : "FALSE") << '\t' << (c.expires ? to_unix(*c.expires) : 0) << '\t' << c.name << '\t' << c.value << '\n';
    }
}

std::size_t load(cookie_jar& jar, const httpp::path& file) {
    std::ifstream in(file.native(), std::ios::binary);
    if (!in) throw std::runtime_error("cannot read the cookie file '" + file.str() + "'");
    return read(jar, in);
}

void save(const cookie_jar& jar, const httpp::path& file) {
    std::ofstream out(file.native(), std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("cannot write the cookie file '" + file.str() + "'");
    write(jar, out);
    out.flush();
    if (!out) throw std::runtime_error("cannot write the cookie file '" + file.str() + "'");
}

} // namespace netscape

} // namespace httpp
