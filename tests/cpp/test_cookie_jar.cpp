// httpp::cookie_jar, httpp::netscape and request::cookie_jar (ADR-0120). The jar tests pass the time themselves, so none of them depends on the clock.
#include "utest/utest.h"
#include "httpp/client.hpp"
#include "httpp/cookie_jar.hpp"
#include "httpp/download.hpp"
#include "httpp/server.hpp"
#include "httpp/utils.hpp"
#include "local_server.hpp"

#include <chrono>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>

using testutil::local_server;
using httpp::cookie_jar;
using httpp::cookie_scope;

namespace {

using clock_type = cookie_jar::clock;
const clock_type::time_point t0{std::chrono::seconds(1700000000)}; // 2023-11-14
clock_type::time_point after(long long seconds) { return t0 + std::chrono::seconds(seconds); }

// What a client sends to `host` + `path`.
std::string sent(const cookie_jar& jar, const std::string& host, const std::string& path = "/", bool secure = false, clock_type::time_point now = t0) {
    return jar.cookie_header(cookie_scope{host, path, secure}, now);
}

} // namespace

// ---- store and match ----

UTEST(httpp_cookie_jar, a_cookie_without_domain_goes_back_to_its_host_only) {
    cookie_jar jar;
    ASSERT_TRUE(jar.store({"example.com", "/"}, "a=1", t0));
    ASSERT_STREQ("a=1", sent(jar, "example.com").c_str());
    ASSERT_STREQ("a=1", sent(jar, "EXAMPLE.com").c_str());
    ASSERT_STREQ("", sent(jar, "www.example.com").c_str());
    ASSERT_STREQ("", sent(jar, "other.com").c_str());
}

UTEST(httpp_cookie_jar, a_domain_cookie_goes_to_the_host_and_its_subdomains) {
    cookie_jar jar;
    ASSERT_TRUE(jar.store({"www.example.com", "/"}, "a=1; Domain=.Example.com", t0));
    ASSERT_STREQ("a=1", sent(jar, "example.com").c_str());
    ASSERT_STREQ("a=1", sent(jar, "www.example.com").c_str());
    ASSERT_STREQ("a=1", sent(jar, "deep.www.example.com").c_str());
    ASSERT_STREQ("", sent(jar, "notexample.com").c_str()); // a suffix of the text is not a parent domain
    ASSERT_STREQ("", sent(jar, "example.com.evil.net").c_str());
}

UTEST(httpp_cookie_jar, a_domain_the_host_does_not_belong_to_is_refused) {
    cookie_jar jar;
    ASSERT_FALSE(jar.store({"example.com", "/"}, "a=1; Domain=other.com", t0));
    ASSERT_FALSE(jar.store({"example.com", "/"}, "a=1; Domain=sub.example.com", t0)); // a child, not a parent
    ASSERT_FALSE(jar.store({"example.com", "/"}, "a=1; Domain=com", t0));             // a bare top-level name
    ASSERT_TRUE(jar.store({"localhost", "/"}, "a=1; Domain=localhost", t0));          // the host itself is fine, dot or no dot
    ASSERT_EQ(1u, jar.size());
}

UTEST(httpp_cookie_jar, an_address_is_never_matched_as_a_subdomain) {
    cookie_jar jar;
    ASSERT_TRUE(jar.store({"10.0.0.1", "/"}, "a=1", t0));
    ASSERT_STREQ("a=1", sent(jar, "10.0.0.1").c_str());
    ASSERT_STREQ("", sent(jar, "0.0.1").c_str());
    cookie_jar other;
    ASSERT_FALSE(other.store({"10.0.0.1", "/"}, "a=1; Domain=0.0.1", t0));
}

UTEST(httpp_cookie_jar, the_path_decides_which_requests_get_a_cookie) {
    cookie_jar jar;
    ASSERT_TRUE(jar.store({"h", "/"}, "a=1; Path=/app", t0));
    ASSERT_STREQ("a=1", sent(jar, "h", "/app").c_str());
    ASSERT_STREQ("a=1", sent(jar, "h", "/app/").c_str());
    ASSERT_STREQ("a=1", sent(jar, "h", "/app/page").c_str());
    ASSERT_STREQ("", sent(jar, "h", "/application").c_str()); // a prefix of the text, not of the path
    ASSERT_STREQ("", sent(jar, "h", "/").c_str());
    ASSERT_STREQ("", sent(jar, "h", "/ap").c_str());
}

UTEST(httpp_cookie_jar, without_a_path_the_directory_of_the_request_is_used) {
    cookie_jar jar;
    ASSERT_TRUE(jar.store({"h", "/shop/cart/view"}, "a=1", t0));
    ASSERT_TRUE(jar.store({"h", "/top"}, "b=2", t0));
    ASSERT_TRUE(jar.store({"h", "/x"}, "c=3; Path=relative", t0)); // not a path: the default is used
    ASSERT_STREQ("a=1; b=2; c=3", sent(jar, "h", "/shop/cart/other").c_str()); // the longest path first
    ASSERT_STREQ("b=2; c=3", sent(jar, "h", "/shop").c_str());
    ASSERT_STREQ("b=2; c=3", sent(jar, "h", "/anything").c_str());
}

UTEST(httpp_cookie_jar, a_secure_cookie_goes_over_https_only) {
    cookie_jar jar;
    ASSERT_TRUE(jar.store({"h", "/", true}, "s=1; Secure", t0));
    ASSERT_STREQ("s=1", sent(jar, "h", "/", true).c_str());
    ASSERT_STREQ("", sent(jar, "h", "/", false).c_str());
    ASSERT_FALSE(jar.store({"h", "/", false}, "t=1; Secure", t0)); // a connection that is not private cannot set one
    ASSERT_EQ(1u, jar.size());
}

UTEST(httpp_cookie_jar, the_longest_path_comes_first_then_the_oldest) {
    cookie_jar jar;
    ASSERT_TRUE(jar.store({"h", "/"}, "root=1; Path=/", t0));
    ASSERT_TRUE(jar.store({"h", "/"}, "deep=2; Path=/a/b", after(1)));
    ASSERT_TRUE(jar.store({"h", "/"}, "mid=3; Path=/a", after(2)));
    ASSERT_TRUE(jar.store({"h", "/"}, "root2=4; Path=/", after(3)));
    ASSERT_STREQ("deep=2; mid=3; root=1; root2=4", sent(jar, "h", "/a/b/c").c_str());
}

UTEST(httpp_cookie_jar, a_cookie_with_the_same_name_domain_and_path_replaces_the_old_one) {
    cookie_jar jar;
    jar.store({"h", "/"}, "a=1", t0);
    jar.store({"h", "/"}, "b=2", after(1));
    jar.store({"h", "/"}, "a=9", after(2));
    ASSERT_EQ(2u, jar.size());
    ASSERT_STREQ("a=9; b=2", sent(jar, "h", "/", false, after(3)).c_str()); // a keeps the place of its first creation
    jar.store({"h", "/"}, "a=7; Path=/other", after(4)); // another path is another cookie
    ASSERT_EQ(3u, jar.size());
}

UTEST(httpp_cookie_jar, what_is_not_a_cookie_is_refused) {
    cookie_jar jar;
    ASSERT_FALSE(jar.store({"h", "/"}, "", t0));
    ASSERT_FALSE(jar.store({"h", "/"}, "novalue", t0));
    ASSERT_FALSE(jar.store({"h", "/"}, "=x", t0));
    ASSERT_FALSE(jar.store({"", "/"}, "a=1", t0));
    ASSERT_TRUE(jar.store({"h", "/"}, "empty=", t0));
    ASSERT_TRUE(jar.store({"h", "/"}, "  spaced  =  v  ; HttpOnly", t0));
    ASSERT_STREQ("empty=; spaced=v", sent(jar, "h").c_str());
}

// ---- expiry ----

UTEST(httpp_cookie_jar, max_age_sets_the_end_and_wins_over_expires) {
    cookie_jar jar;
    ASSERT_TRUE(jar.store({"h", "/"}, "a=1; Max-Age=60; Expires=Wed, 21 Oct 2026 07:28:00 GMT", t0));
    ASSERT_STREQ("a=1", sent(jar, "h", "/", false, after(59)).c_str());
    ASSERT_STREQ("", sent(jar, "h", "/", false, after(60)).c_str());
    ASSERT_EQ(1u, jar.size()); // held until remove_expired()
    jar.remove_expired(after(60));
    ASSERT_EQ(0u, jar.size());
}

UTEST(httpp_cookie_jar, expires_is_read_in_the_common_date_formats) {
    cookie_jar jar;
    ASSERT_TRUE(jar.store({"h", "/"}, "a=1; Expires=Wed, 21 Oct 2026 07:28:00 GMT", t0));
    ASSERT_TRUE(jar.store({"h", "/"}, "b=2; Expires=Tuesday, 01-Jan-30 00:00:00 GMT", t0)); // two-digit year, long weekday, dashes
    const auto stored = jar.cookies();
    ASSERT_EQ(2u, stored.size());
    ASSERT_TRUE(stored[0].expires.has_value());
    ASSERT_EQ(1792567680LL, std::chrono::duration_cast<std::chrono::seconds>(stored[0].expires->time_since_epoch()).count());
    ASSERT_EQ(1893456000LL, std::chrono::duration_cast<std::chrono::seconds>(stored[1].expires->time_since_epoch()).count());
    cookie_jar nonsense;
    nonsense.store({"h", "/"}, "c=3; Expires=not a date", t0);
    ASSERT_FALSE(nonsense.cookies()[0].expires.has_value()); // an unreadable date leaves a session cookie
}

UTEST(httpp_cookie_jar, an_expired_cookie_from_the_server_deletes_the_one_it_names) {
    cookie_jar jar;
    jar.store({"h", "/"}, "sid=abc", t0);
    jar.store({"h", "/"}, "keep=1", t0);
    ASSERT_TRUE(jar.store({"h", "/"}, "sid=; Max-Age=0", after(5)));
    ASSERT_STREQ("keep=1", sent(jar, "h", "/", false, after(6)).c_str());
    ASSERT_TRUE(jar.store({"h", "/"}, "keep=; Expires=Fri, 31 Dec 1999 23:59:59 GMT", after(7)));
    ASSERT_EQ(0u, jar.size());
    ASSERT_TRUE(jar.store({"h", "/"}, "never=; Max-Age=-1", after(8))); // nothing to delete: still accepted, nothing stored
    ASSERT_EQ(0u, jar.size());
}

UTEST(httpp_cookie_jar, clear_empties_the_jar) {
    cookie_jar jar;
    jar.store({"h", "/"}, "a=1", t0);
    jar.clear();
    ASSERT_EQ(0u, jar.size());
}

// ---- the Netscape file format ----

UTEST(httpp_cookie_jar, netscape_reads_what_curl_writes) {
    std::istringstream file(
        "# Netscape HTTP Cookie File\n"
        "# https://curl.se/docs/http-cookies.html\n"
        "\n"
        ".example.com\tTRUE\t/\tFALSE\t0\tsession\tabc\n"
        "www.example.com\tFALSE\t/app\tTRUE\t1893456000\ttoken\txyz\r\n"
        "#HttpOnly_.example.com\tTRUE\t/\tFALSE\t1893456000\tsid\t42\n"
        "old.example.com\tFALSE\t/\tFALSE\t1000\tgone\t1\n"
        "broken line without tabs\n"
        "h\tFALSE\t/\tFALSE\tnot-a-number\tx\ty\n"
        "h\tFALSE\t/\tFALSE\t0\tnovalue\n");
    cookie_jar jar;
    ASSERT_EQ(4u, httpp::netscape::read(jar, file, t0)); // session, token, sid, novalue: the expired and the two malformed lines are skipped
    ASSERT_STREQ("session=abc; sid=42", sent(jar, "www.example.com", "/", false, t0).c_str()); // .example.com TRUE: subdomains too
    ASSERT_STREQ("token=xyz; session=abc; sid=42", sent(jar, "www.example.com", "/app", true, t0).c_str());
    ASSERT_STREQ("session=abc; sid=42", sent(jar, "example.com").c_str());
    bool http_only = false, host_only_token = false;
    for (const auto& c : jar.cookies()) {
        if (c.name == "sid") http_only = c.http_only;
        if (c.name == "token") host_only_token = c.host_only;
    }
    ASSERT_TRUE(http_only);
    ASSERT_TRUE(host_only_token); // FALSE in the second field: this host only
}

UTEST(httpp_cookie_jar, netscape_write_and_read_give_the_same_cookies_back) {
    cookie_jar jar;
    jar.store({"www.example.com", "/"}, "host=1; HttpOnly; Max-Age=3600", t0);
    jar.store({"www.example.com", "/", true}, "dom=2; Domain=example.com; Path=/p; Secure", t0);
    jar.store({"www.example.com", "/"}, "sess=3", t0);
    std::ostringstream out;
    httpp::netscape::write(jar, out);
    const std::string text = out.str();
    ASSERT_TRUE(text.find("#HttpOnly_www.example.com\tFALSE\t/\tFALSE\t1700003600\thost\t1\n") != std::string::npos);
    ASSERT_TRUE(text.find(".example.com\tTRUE\t/p\tTRUE\t0\tdom\t2\n") != std::string::npos);
    ASSERT_TRUE(text.find("www.example.com\tFALSE\t/\tFALSE\t0\tsess\t3\n") != std::string::npos);

    std::istringstream in(text);
    cookie_jar back;
    ASSERT_EQ(3u, httpp::netscape::read(back, in, t0));
    ASSERT_STREQ(sent(jar, "www.example.com", "/p", true).c_str(), sent(back, "www.example.com", "/p", true).c_str());
    ASSERT_STREQ(sent(jar, "example.com", "/p", true).c_str(), sent(back, "example.com", "/p", true).c_str());
}

UTEST(httpp_cookie_jar, netscape_files_are_loaded_and_saved_and_a_bad_path_throws) {
    httpp::temp_path dir("httpp_jar_");
    const httpp::path file = dir / "cookies.txt";
    cookie_jar jar;
    jar.store({"h", "/"}, "a=1; Max-Age=3600", std::chrono::system_clock::now());
    httpp::netscape::save(jar, file);
    cookie_jar back;
    ASSERT_EQ(1u, httpp::netscape::load(back, file));
    ASSERT_STREQ("a=1", back.cookie_header({"h", "/", false}).c_str());
    bool thrown = false;
    try { httpp::netscape::load(back, dir / "missing.txt"); } catch (const std::runtime_error&) { thrown = true; }
    ASSERT_TRUE(thrown);
    thrown = false;
    try { httpp::netscape::save(jar, dir / "no_such_folder" / "x.txt"); } catch (const std::runtime_error&) { thrown = true; }
    ASSERT_TRUE(thrown);
}

// ---- on a request ----

UTEST(httpp_cookie_jar, a_request_keeps_the_cookies_of_every_answer_and_sends_them_on_each_hop) {
    local_server srv([](httpp::server& s) {
        s.get("/login", [](const httpp::server_request&, httpp::response& res) { // the cookie is set on the redirect itself
            res.status = 302;
            res.headers.emplace_back("Location", "/who");
            res.set_cookie(httpp::cookie("sid", "abc").path("/"));
        });
        s.get("/who", [](const httpp::server_request& r, httpp::response& res) { res.body = r.header("Cookie"); });
        s.get("/logout", [](const httpp::server_request&, httpp::response& res) { res.set_cookie(httpp::cookie("sid", "").max_age(0)); });
    });
    auto jar = std::make_shared<cookie_jar>();
    auto login = httpp::request(srv.url("/login")).max_redirects(5).cookie_jar(jar).run();
    ASSERT_EQ(200, login.status);
    ASSERT_STREQ("sid=abc", login.body.c_str());
    ASSERT_EQ(1u, jar->size());
    ASSERT_STREQ("sid=abc", httpp::request(srv.url("/who")).cookie_jar(jar).run().body.c_str()); // a later request of the same jar
    ASSERT_STREQ("", httpp::request(srv.url("/who")).run().body.c_str());                           // one without the jar sends nothing
    httpp::request(srv.url("/logout")).cookie_jar(jar).run();
    ASSERT_EQ(0u, jar->size());
    ASSERT_STREQ("", httpp::request(srv.url("/who")).cookie_jar(jar).run().body.c_str());
}

UTEST(httpp_cookie_jar, cookies_given_to_the_request_come_first_and_are_not_repeated_from_the_jar) {
    local_server srv([](httpp::server& s) {
        s.get("/who", [](const httpp::server_request& r, httpp::response& res) { res.body = r.header("Cookie"); });
    });
    auto jar = std::make_shared<cookie_jar>();
    jar->add([] { httpp::stored_cookie c; c.name = "a"; c.value = "from-jar"; c.domain = "127.0.0.1"; return c; }());
    jar->add([] { httpp::stored_cookie c; c.name = "b"; c.value = "from-jar"; c.domain = "127.0.0.1"; return c; }());
    auto answer = httpp::request(srv.url("/who")).cookie("a", "given").cookie_jar(jar).run();
    ASSERT_STREQ("a=given; b=from-jar", answer.body.c_str());
}

UTEST(httpp_cookie_jar, a_clone_shares_the_jar_of_the_request_it_was_made_from) {
    local_server srv([](httpp::server& s) {
        s.get("/set", [](const httpp::server_request&, httpp::response& res) { res.set_cookie("k", "v"); });
    });
    auto jar = std::make_shared<cookie_jar>();
    httpp::request base(srv.url("/set"));
    base.cookie_jar(jar);
    base.clone().run();
    ASSERT_EQ(1u, jar->size());
}

// ---- on a client (ADR-0121) ----

UTEST(httpp_cookie_jar, a_client_with_a_jar_is_one_session_for_its_calls_and_for_the_requests_made_from_it) {
    local_server srv([](httpp::server& s) {
        s.get("/set", [](const httpp::server_request&, httpp::response& res) { res.set_cookie(httpp::cookie("sid", "abc").path("/")); });
        s.get("/who", [](const httpp::server_request& r, httpp::response& res) { res.body = r.header("Cookie"); });
    });
    auto jar = std::make_shared<cookie_jar>();
    httpp::client session(srv.url(""));
    ASSERT_TRUE(session.cookie_jar() == nullptr);
    session.cookie_jar(jar);
    ASSERT_TRUE(session.cookie_jar() == jar);
    session.get("/set");
    ASSERT_EQ(1u, jar->size());
    ASSERT_STREQ("sid=abc", session.get("/who").body.c_str());
    ASSERT_STREQ("sid=abc", session.make_request("/who").run().body.c_str()); // a request made from the client holds its jar
    ASSERT_STREQ("sid=abc", session.clone().get("/who").body.c_str());         // so does an independent copy: the jar is shared, not copied
    session.cookie_jar(nullptr);
    ASSERT_STREQ("", session.get("/who").body.c_str());
    ASSERT_EQ(1u, jar->size()); // turning it off does not empty it
}

UTEST(httpp_cookie_jar, an_async_client_and_a_download_take_the_same_setter) {
    auto jar = std::make_shared<cookie_jar>();
    httpp::async_client many("http://127.0.0.1:1/");
    many.cookie_jar(jar);
    ASSERT_TRUE(many.cookie_jar() == jar);
    httpp::download fetch(httpp::url("http://127.0.0.1:1/f"), httpp::path());
    fetch.cookie_jar(jar);
    ASSERT_TRUE(fetch.cookie_jar() == jar);
}

UTEST(httpp_cookie_jar, remove_session_cookies_keeps_the_ones_with_an_expiry) {
    cookie_jar jar;
    jar.store({"h", "/"}, "session=1", t0);
    jar.store({"h", "/"}, "lasting=2; Max-Age=3600", t0);
    jar.remove_session_cookies();
    ASSERT_EQ(1u, jar.size());
    ASSERT_STREQ("lasting=2", sent(jar, "h").c_str());
}
