#include "httpp/url.hpp"

#include "httpp/client.hpp"

#include <stdexcept>

namespace httpp {

std::string build_query(const std::vector<std::pair<std::string, std::string>>& params) {
    std::string out;
    for (const auto& [name, value] : params) {
        if (!out.empty()) out.push_back('&');
        out += urlparser::percent_codec::encode(name);
        out.push_back('=');
        out += urlparser::percent_codec::encode(value);
    }
    return out;
}

void fetch_public_suffix_list(const std::string& source, long timeout_seconds) {
    const std::string from = source.empty() ? std::string(urlparser::psl::instance().source_url()) : source;
    const response res = request(from).timeout(timeout_seconds).max_redirects(20).run();
    if (res.failed()) {
        throw std::runtime_error("fetch_public_suffix_list: " + from + ": " + res.error_name() + ": " + res.error_message);
    }
    if (res.status != 200) {
        throw std::runtime_error("fetch_public_suffix_list: " + from + ": HTTP status " + std::to_string(res.status));
    }
    const auto first = res.body.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        throw std::runtime_error("fetch_public_suffix_list: " + from + ": empty answer");
    }
    if (res.body[first] == '<') { // a 200 with a web page (a captive portal, an error page) would otherwise parse as rules
        throw std::runtime_error("fetch_public_suffix_list: " + from + ": not a Public Suffix List (got a web page)");
    }
    try {
        urlparser::psl::instance().load_from_string(res.body); // replaces the list only when it parsed
    } catch (const std::exception& e) {
        throw std::runtime_error("fetch_public_suffix_list: " + from + ": not a Public Suffix List: " + e.what());
    }
}

} // namespace httpp
