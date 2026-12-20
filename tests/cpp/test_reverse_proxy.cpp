// httpp::reverse_proxy (ADR-0141) and the pieces it stands on: response::stream_async, server_request::target, server::forward.
#include "utest/utest.h"
#include "httpp/client.hpp"
#include "httpp/path.hpp"
#include "httpp/reverse_proxy.hpp"
#include "httpp/server.hpp"
#include "internal/async_http.hpp"
#include "local_server.hpp"
#include "test_certs.hpp"
#include "ws_test_client.hpp"

#include <atomic>
#include <fstream>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr std::size_t big = 6 * 1024 * 1024;

// True when `fn` throws std::invalid_argument.
template <class F>
bool rejects(F fn) {
    try { fn(); } catch (const std::invalid_argument&) { return true; } catch (...) {}
    return false;
}

std::string header_of(const httpp::response& r, const std::string& name) {
    for (const auto& [k, v] : r.headers) {
        if (k.size() != name.size()) continue;
        bool same = true;
        for (std::size_t i = 0; i < k.size(); ++i) same = same && std::tolower(static_cast<unsigned char>(k[i])) == std::tolower(static_cast<unsigned char>(name[i]));
        if (same) return v;
    }
    return "";
}

// What the upstream says it was asked, one line each: the proxy tests read it back.
std::string describe(const httpp::server_request& req) {
    std::string out = req.method + " " + req.target + "\n";
    for (const char* name : {"Host", "X-Forwarded-For", "X-Forwarded-Proto", "X-Forwarded-Host", "X-Custom", "Connection", "X-Secret", "Keep-Alive", "TE", "Upgrade", "Via"})
        out += std::string(name) + ": " + req.header(name) + "\n";
    out += "body: " + req.body;
    return out;
}

void upstream_routes(httpp::server& s) {
    auto echo = [](const httpp::server_request& req, httpp::response& res) {
        res.status = 200;
        res.headers.emplace_back("X-Upstream", "yes");
        res.headers.emplace_back("Keep-Alive", "timeout=1"); // the engine drops Connection itself, so a header of the fixed list stands for "one connection's"
        res.headers.emplace_back("Content-Type", "text/x-echo");
        res.body = describe(req);
    };
    s.get("/echo", echo);
    s.post("/echo", echo);
    s.put("/echo", echo);
    s.get("/v1/echo", echo);
    s.get("/missing", [](const httpp::server_request&, httpp::response& res) {
        res.status = 404;
        res.body = "not here";
    });
    s.get("/redirect", [](const httpp::server_request&, httpp::response& res) { res.redirect("/echo", 302); });
    s.get("/big", [](const httpp::server_request&, httpp::response& res) {
        res.status = 200;
        res.body.assign(big, 'q');
    });
    s.get("/gz", [](const httpp::server_request&, httpp::response& res) {
        res.status = 200;
        res.headers.emplace_back("Content-Encoding", "gzip");
        res.body = "these bytes are not gzip, and the proxy must not touch them";
    });
    s.get("/slow", [](const httpp::server_request&, httpp::response& res) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        res.body = "late";
    });
    s.get("/pieces", [](const httpp::server_request&, httpp::response& res) {
        res.status = 200;
        res.headers.emplace_back("Content-Type", "text/event-stream");
        int sent = 0;
        res.stream = [sent](std::size_t, std::string& chunk) mutable {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            chunk = "piece" + std::to_string(sent) + ";";
            return ++sent < 4;
        };
    });
}

} // namespace

UTEST(reverse_proxy, the_request_goes_to_the_upstream_without_the_mount_point_and_the_answer_comes_back) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/api"); });
    httpp::client c(front.url());
    auto r = c.get("/api/echo?a=1&b=x%20y", {{"X-Custom", "hello"}});
    ASSERT_EQ(200, r.status);
    ASSERT_TRUE(std::string(header_of(r, "X-Upstream")) == "yes");
    ASSERT_TRUE(std::string(header_of(r, "Content-Type")) == "text/x-echo");
    ASSERT_TRUE(r.body.find("GET /echo?a=1&b=x%20y\n") == 0); // the query goes on exactly as it was sent
    ASSERT_TRUE(r.body.find("X-Custom: hello\n") != std::string::npos);
    ASSERT_TRUE(r.body.find("Host: 127.0.0.1:" + std::to_string(up.port) + "\n") != std::string::npos); // the upstream's own
}

UTEST(reverse_proxy, the_mount_point_itself_is_the_root_of_the_upstream) {
    testutil::local_server up([](httpp::server& s) {
        s.get("/", [](const httpp::server_request& req, httpp::response& res) { res.body = "root " + req.target; });
    });
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/api"); });
    httpp::client c(front.url());
    ASSERT_TRUE(std::string(c.get("/api").body) == "root /");
    ASSERT_TRUE(std::string(c.get("/api/").body) == "root /");
}

UTEST(reverse_proxy, a_path_in_the_upstream_url_goes_in_front) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url("/v1")).mount(s, "/api"); });
    httpp::client c(front.url());
    auto r = c.get("/api/echo");
    ASSERT_EQ(200, r.status);
    ASSERT_TRUE(r.body.find("GET /v1/echo\n") == 0);
}

UTEST(reverse_proxy, a_body_and_the_method_are_passed_on) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/api"); });
    httpp::client c(front.url());
    auto post = c.post("/api/echo", "name=ada", "application/x-www-form-urlencoded");
    ASSERT_EQ(200, post.status);
    ASSERT_TRUE(post.body.find("POST /echo\n") == 0);
    ASSERT_TRUE(post.body.find("body: name=ada") != std::string::npos);
    auto put = c.put("/api/echo", "{\"a\":1}", "application/json");
    ASSERT_TRUE(put.body.find("PUT /echo\n") == 0);
    ASSERT_TRUE(put.body.find("body: {\"a\":1}") != std::string::npos);
}

UTEST(reverse_proxy, the_forwarding_headers_are_set_and_the_clients_own_are_not_trusted_for_proto_and_host) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    httpp::client c(front.url());
    auto r = c.get("/echo", {{"X-Forwarded-For", "203.0.113.9"}, {"X-Forwarded-Proto", "https"}, {"X-Forwarded-Host", "evil.example"}});
    ASSERT_EQ(200, r.status);
    ASSERT_TRUE(r.body.find("X-Forwarded-For: 203.0.113.9, 127.0.0.1\n") != std::string::npos); // the client's address is appended
    ASSERT_TRUE(r.body.find("X-Forwarded-Proto: http\n") != std::string::npos);
    ASSERT_TRUE(r.body.find("X-Forwarded-Host: 127.0.0.1:" + std::to_string(front.port) + "\n") != std::string::npos);
}

UTEST(reverse_proxy, preserve_host_sends_the_clients_host_to_the_upstream) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).preserve_host(true).mount(s, "/"); });
    httpp::client c(front.url());
    auto r = c.get("/echo");
    ASSERT_TRUE(r.body.find("Host: 127.0.0.1:" + std::to_string(front.port) + "\n") != std::string::npos);
}

UTEST(reverse_proxy, hop_by_hop_headers_and_the_ones_connection_names_are_not_passed_on) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    httpp::client c(front.url());
    auto r = c.get("/echo", {{"Connection", "X-Secret, keep-alive"}, {"X-Secret", "token"}, {"Keep-Alive", "timeout=5"}, {"TE", "trailers"}, {"Upgrade", "h2c"}});
    ASSERT_EQ(200, r.status);
    ASSERT_TRUE(r.body.find("X-Secret: \n") != std::string::npos);
    ASSERT_TRUE(r.body.find("Keep-Alive: \n") != std::string::npos);
    ASSERT_TRUE(r.body.find("TE: \n") != std::string::npos);
    ASSERT_TRUE(r.body.find("Upgrade: \n") != std::string::npos);
    ASSERT_TRUE(header_of(r, "Keep-Alive").empty()); // and the same way back
}

UTEST(reverse_proxy, status_codes_and_redirects_pass_through_untouched) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    httpp::client c(front.url());
    auto missing = c.get("/missing");
    ASSERT_EQ(404, missing.status);
    ASSERT_TRUE(std::string(missing.body) == "not here");
    auto redirect = c.get("/redirect");
    ASSERT_EQ(302, redirect.status); // not followed: the client sees it
    ASSERT_TRUE(std::string(header_of(redirect, "Location")) == "/echo");
    auto head = c.head("/echo");
    ASSERT_EQ(200, head.status);
    ASSERT_TRUE(head.body.empty());
    ASSERT_TRUE(std::string(header_of(head, "X-Upstream")) == "yes");
}

UTEST(reverse_proxy, a_big_body_arrives_whole) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    httpp::client c(front.url());
    auto r = c.get("/big");
    ASSERT_EQ(200, r.status);
    ASSERT_EQ(big, r.body.size());
    ASSERT_TRUE(r.body.find_first_not_of('q') == std::string::npos);
}

UTEST(reverse_proxy, a_compressed_answer_stays_compressed) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    httpp::client c(front.url());
    c.auto_compression(false);
    auto r = c.get("/gz");
    ASSERT_TRUE(std::string(header_of(r, "Content-Encoding")) == "gzip");
    ASSERT_TRUE(std::string(r.body) == "these bytes are not gzip, and the proxy must not touch them");
}

UTEST(reverse_proxy, a_chunked_answer_goes_back_piece_by_piece_and_the_head_does_not_wait_for_the_body) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });

    using httpp::detail::async_http;
    using httpp::detail::body_sink;
    async_http eng;
    std::mutex mu;
    std::string body;
    std::chrono::steady_clock::time_point head_at{}, end_at{};
    int status = 0;
    auto sink = std::make_shared<body_sink>();
    sink->on_head = [&](const httpp::response& h) {
        std::lock_guard<std::mutex> lk(mu);
        status = h.status;
        head_at = std::chrono::steady_clock::now();
        return body_sink::verdict::stream;
    };
    sink->on_data = [&](const char* d, std::size_t n) {
        std::lock_guard<std::mutex> lk(mu);
        body.append(d, n);
        return true;
    };
    httpp::detail::async_job job;
    job.host = "127.0.0.1";
    job.port = front.port;
    job.target = "/pieces";
    job.sink = sink;
    auto p = std::make_shared<std::promise<httpp::response>>();
    auto done = p->get_future();
    const auto start = std::chrono::steady_clock::now();
    eng.submit(std::move(job), [p](httpp::response r) { p->set_value(std::move(r)); });
    ASSERT_TRUE(done.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    end_at = std::chrono::steady_clock::now();
    auto r = done.get();
    ASSERT_TRUE(r.error == httpp::error_kind::none);
    ASSERT_EQ(200, status);
    ASSERT_TRUE(std::string(body) == "piece0;piece1;piece2;piece3;");
    // The body takes about 600 ms to be produced; the head went out well before the end of it.
    ASSERT_TRUE(head_at - start < std::chrono::milliseconds(400));
    ASSERT_TRUE(end_at - head_at > std::chrono::milliseconds(300));
}

UTEST(reverse_proxy, an_upstream_that_cannot_be_reached_is_a_502) {
    // The upstream exists while the front server is made (so the two cannot get the same port) and is gone before the request.
    auto gone = std::make_unique<testutil::local_server>([](httpp::server&) {});
    const int dead_port = gone->port;
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy("http://127.0.0.1:" + std::to_string(dead_port)).mount(s, "/"); });
    gone.reset();
    httpp::client c(front.url());
    ASSERT_EQ(502, c.get("/x").status);
}

UTEST(reverse_proxy, an_upstream_that_answers_too_late_is_a_504) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).timeout(0.3).mount(s, "/"); });
    httpp::client c(front.url());
    const auto start = std::chrono::steady_clock::now();
    ASSERT_EQ(504, c.get("/slow").status);
    ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1400));
}

UTEST(reverse_proxy, a_route_of_the_server_wins_over_the_proxy_and_the_longest_mount_wins_among_proxies) {
    testutil::local_server a([](httpp::server& s) {
        s.get("/x", [](const httpp::server_request&, httpp::response& res) { res.body = "from a"; });
    });
    testutil::local_server b([](httpp::server& s) {
        s.get("/x", [](const httpp::server_request&, httpp::response& res) { res.body = "from b"; });
    });
    testutil::local_server front([&](httpp::server& s) {
        s.get("/api/local", [](const httpp::server_request&, httpp::response& res) { res.body = "local"; });
        httpp::reverse_proxy(a.url()).mount(s, "/api");
        httpp::reverse_proxy(b.url()).mount(s, "/api/b");
    });
    httpp::client c(front.url());
    ASSERT_TRUE(std::string(c.get("/api/local").body) == "local");
    ASSERT_TRUE(std::string(c.get("/api/x").body) == "from a");
    ASSERT_TRUE(std::string(c.get("/api/b/x").body) == "from b");
    ASSERT_EQ(404, c.get("/other").status); // outside every mount: the server's own 404
    ASSERT_EQ(404, c.get("/apix/x").status); // "/apix" is not under "/api"
}

UTEST(reverse_proxy, a_dot_dot_segment_is_refused) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url("/v1")).mount(s, "/api"); });
    httpp::client c(front.url());
    ASSERT_EQ(400, c.get("/api/%2e%2e/echo").status);
    ASSERT_EQ(400, c.get("/api/a/%2E%2E/%2e%2e/echo").status);
}

UTEST(reverse_proxy, settings_are_checked) {
    ASSERT_TRUE(rejects([] { httpp::reverse_proxy p("ftp://example.com"); }));
    ASSERT_TRUE(rejects([] { httpp::reverse_proxy p("nonsense"); }));
    ASSERT_TRUE(rejects([] { httpp::reverse_proxy p("http://user:pw@example.com"); }));
    ASSERT_TRUE(rejects([] { httpp::reverse_proxy p("http://example.com/?q=1"); }));
    httpp::reverse_proxy p("http://example.com");
    ASSERT_TRUE(rejects([&] { p.timeout(0); }));
    ASSERT_TRUE(rejects([&] { p.timeout(-1); }));
    ASSERT_TRUE(rejects([&] { p.connect_timeout(-1); }));
    ASSERT_TRUE(rejects([&] { p.mount(httpp::server(), "api"); }));
}

// ---- response::stream_async, without a proxy ----

UTEST(stream_async, a_body_made_on_another_thread_is_sent_piece_by_piece_with_its_length) {
    testutil::local_server srv([](httpp::server& s) {
        s.get("/a", [](const httpp::server_request&, httpp::response& res) {
            res.status = 200;
            res.stream_length = 9;
            auto n = std::make_shared<int>(0);
            res.stream_async = [n](std::function<void(std::string, bool, bool)> piece) {
                std::thread([n, piece] {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    const int i = (*n)++;
                    piece("abc", i < 2, false);
                }).detach();
            };
        });
    });
    httpp::client c(srv.url());
    auto r = c.get("/a");
    ASSERT_EQ(200, r.status);
    ASSERT_TRUE(std::string(r.body) == "abcabcabc");
    ASSERT_TRUE(std::string(header_of(r, "Content-Length")) == "9");
}

UTEST(stream_async, a_failed_piece_cuts_the_body_off) {
    testutil::local_server srv([](httpp::server& s) {
        s.get("/a", [](const httpp::server_request&, httpp::response& res) {
            res.status = 200;
            auto n = std::make_shared<int>(0);
            res.stream_async = [n](std::function<void(std::string, bool, bool)> piece) {
                if ((*n)++ == 0) return piece("first", true, false);
                piece("", false, true);
            };
        });
    });
    httpp::client c(srv.url());
    auto r = c.get("/a");
    ASSERT_TRUE(r.error != httpp::error_kind::none); // the client saw a body that did not end
}

UTEST(stream_async, the_producer_is_released_when_the_client_goes_away) {
    auto released = std::make_shared<std::promise<void>>();
    auto gone = released->get_future();
    struct token {
        std::shared_ptr<std::promise<void>> p;
        explicit token(std::shared_ptr<std::promise<void>> x) : p(std::move(x)) {}
        ~token() { p->set_value(); }
    };
    testutil::local_server srv([released](httpp::server& s) {
        s.get("/a", [released](const httpp::server_request&, httpp::response& res) {
            res.status = 200;
            auto held = std::make_shared<token>(released); // only the body function keeps it
            res.stream_async = [held](std::function<void(std::string, bool, bool)> piece) {
                std::thread([piece] {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    piece(std::string(64 * 1024, 'x'), true, false);
                }).detach();
            };
        });
    });
    released.reset();
    httpp::client c(srv.url());
    c.max_time(0.5);
    c.get("/a"); // a body that never ends: the client gives up and closes the connection
    ASSERT_TRUE(gone.wait_for(std::chrono::seconds(10)) == std::future_status::ready); // the server let go of the body function
}

UTEST(stream_async, a_producer_that_outlives_the_server_does_not_keep_its_connection_alive) {
    // The callback a producer is given must not own the connection: a producer that is slow (an upstream that does not answer) holds it past
    // the end of the server, and the connection would then be destroyed on the producer's thread, after the event loop it points into
    // (a heap-use-after-free that the address sanitizer reports). The connection must go with the server.
    auto released = std::make_shared<std::promise<void>>();
    auto gone = released->get_future();
    struct token {
        std::shared_ptr<std::promise<void>> p;
        explicit token(std::shared_ptr<std::promise<void>> x) : p(std::move(x)) {}
        ~token() { p->set_value(); }
    };
    std::unique_ptr<testutil::ws_client> client; // a raw socket that sends a request and never reads
    {
        testutil::local_server srv([released](httpp::server& s) {
            s.get("/a", [released](const httpp::server_request&, httpp::response& res) {
                res.status = 200;
                auto held = std::make_shared<token>(released);
                auto calls = std::make_shared<std::atomic<int>>(0);
                res.stream_async = [held, calls](std::function<void(std::string, bool, bool)> piece) {
                    // The first piece is too big for the socket buffers, so the connection waits in a write; the next is asked for at once
                    // (one piece is read ahead) and answers long after the server is destroyed.
                    const bool first = calls->fetch_add(1) == 0;
                    std::thread([piece, first] {
                        std::this_thread::sleep_for(std::chrono::milliseconds(first ? 10 : 900));
                        piece(std::string(first ? (32u << 20) : 1024u, 'x'), true, false);
                    }).detach();
                };
            });
        });
        released.reset();
        client = std::make_unique<testutil::ws_client>(srv.port);
        client->send_raw("GET /a HTTP/1.1\r\nHost: x\r\n\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    } // the server is destroyed here, with the producer still asleep
    client.reset();
    ASSERT_TRUE(gone.wait_for(std::chrono::seconds(10)) == std::future_status::ready); // the body function went with the connection
    std::this_thread::sleep_for(std::chrono::milliseconds(1000)); // the producer wakes up now: nothing may be touched
}

UTEST(stream_async, a_blocking_generator_that_outlives_the_server_does_not_keep_its_connection_alive) {
    // The same for the ordinary kind of streamed body: its generator runs on a pool thread and answers late. The job it runs in must not own
    // the connection either (ADR-0142).
    auto done = std::make_shared<std::promise<void>>();
    auto done_f = done->get_future();
    std::unique_ptr<testutil::ws_client> client;
    {
        testutil::local_server srv([done](httpp::server& s) {
            s.get("/a", [done](const httpp::server_request&, httpp::response& res) {
                res.status = 200;
                auto calls = std::make_shared<int>(0);
                res.stream = [done, calls](std::size_t, std::string& chunk) {
                    const int n = (*calls)++;
                    std::this_thread::sleep_for(std::chrono::milliseconds(n == 0 ? 10 : 800));
                    chunk.assign(n == 0 ? (32u << 20) : 1024u, 'x');
                    if (n == 1) done->set_value();
                    return true;
                };
            });
        });
        client = std::make_unique<testutil::ws_client>(srv.port);
        client->send_raw("GET /a HTTP/1.1\r\nHost: x\r\n\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    } // the server is destroyed here, with the generator inside its second call
    client.reset();
    ASSERT_TRUE(done_f.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // what the job does after the generator returns must touch nothing
}

// ---- WebSocket through the proxy ----

namespace {

constexpr unsigned op_text = 1, op_binary = 2, op_close = 8;

httpp::ws_handler ws_echo() {
    httpp::ws_handler h;
    h.max_message = 4u << 20;
    h.on_message = [](const httpp::websocket& ws, std::string_view m, bool binary) {
        if (binary) ws.send_binary(m);
        else ws.send_text(m);
    };
    return h;
}

} // namespace

UTEST(reverse_proxy, a_websocket_goes_through_and_messages_are_echoed) {
    testutil::local_server up([](httpp::server& s) { s.route_ws("/echo", ws_echo()); });
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/api"); });
    testutil::ws_client c(front.port);
    const std::string head = c.handshake("/api/echo");
    ASSERT_EQ(101, testutil::head_status(head));
    ASSERT_TRUE(testutil::head_header(head, "Sec-WebSocket-Accept") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="); // the upstream's own, passed through
    c.send_frame(op_text, "hello");
    c.send_frame(op_binary, std::string("\x00\xff\x01", 3));
    testutil::ws_frame_in f;
    ASSERT_TRUE(c.read_frame(f));
    ASSERT_TRUE(f.op == op_text && f.payload == "hello");
    ASSERT_TRUE(c.read_frame(f));
    ASSERT_TRUE(f.op == op_binary && f.payload == std::string("\x00\xff\x01", 3));
}

UTEST(reverse_proxy, what_the_upstream_sends_on_open_arrives_right_after_the_101) {
    testutil::local_server up([](httpp::server& s) {
        httpp::ws_handler h;
        h.on_open = [](const httpp::websocket& ws) { ws.send_text("welcome"); };
        s.route_ws("/hello", std::move(h));
    });
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    testutil::ws_client c(front.port);
    ASSERT_EQ(101, testutil::head_status(c.handshake("/hello")));
    testutil::ws_frame_in f;
    ASSERT_TRUE(c.read_frame(f));
    ASSERT_TRUE(f.op == op_text && f.payload == "welcome");
}

UTEST(reverse_proxy, a_big_websocket_message_goes_both_ways) {
    testutil::local_server up([](httpp::server& s) { s.route_ws("/echo", ws_echo()); });
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    testutil::ws_client c(front.port);
    ASSERT_EQ(101, testutil::head_status(c.handshake("/echo")));
    std::string payload(3u << 20, 0);
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(i * 31 + 7);
    c.send_frame(op_binary, payload);
    testutil::ws_frame_in f;
    ASSERT_TRUE(c.read_frame(f, std::chrono::milliseconds(20000)));
    ASSERT_TRUE(f.op == op_binary);
    ASSERT_TRUE(f.payload == payload);
}

UTEST(reverse_proxy, the_closing_handshake_goes_through_and_both_connections_end) {
    auto closed = std::make_shared<std::promise<unsigned>>();
    auto closed_f = closed->get_future();
    testutil::local_server up([&](httpp::server& s) {
        auto h = ws_echo();
        h.on_close = [closed](const httpp::websocket&, std::uint16_t code, std::string_view) { closed->set_value(code); };
        s.route_ws("/echo", std::move(h));
    });
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    testutil::ws_client c(front.port);
    ASSERT_EQ(101, testutil::head_status(c.handshake("/echo")));
    c.send_frame(op_close, testutil::ws_close_body(1000, "bye"));
    testutil::ws_frame_in f;
    ASSERT_TRUE(c.read_frame(f));
    ASSERT_TRUE(f.op == op_close); // the upstream's answer to the close frame
    c.close_socket();
    ASSERT_TRUE(closed_f.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    ASSERT_EQ(1000u, closed_f.get());
}

UTEST(reverse_proxy, a_client_that_drops_the_connection_ends_the_upstream_one) {
    auto closed = std::make_shared<std::promise<unsigned>>();
    auto closed_f = closed->get_future();
    testutil::local_server up([&](httpp::server& s) {
        auto h = ws_echo();
        h.on_close = [closed](const httpp::websocket&, std::uint16_t code, std::string_view) { closed->set_value(code); };
        s.route_ws("/echo", std::move(h));
    });
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    {
        testutil::ws_client c(front.port);
        ASSERT_EQ(101, testutil::head_status(c.handshake("/echo")));
        c.send_frame(op_text, "x");
        testutil::ws_frame_in f;
        ASSERT_TRUE(c.read_frame(f));
    } // dropped without a close frame
    ASSERT_TRUE(closed_f.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    ASSERT_EQ(1006u, closed_f.get());
}

UTEST(reverse_proxy, an_upstream_that_closes_ends_the_client_connection) {
    testutil::local_server up([](httpp::server& s) {
        httpp::ws_handler h;
        h.on_open = [](const httpp::websocket& ws) { ws.close(1001, "going"); };
        s.route_ws("/bye", std::move(h));
    });
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    testutil::ws_client c(front.port);
    ASSERT_EQ(101, testutil::head_status(c.handshake("/bye")));
    testutil::ws_frame_in f;
    ASSERT_TRUE(c.read_frame(f));
    ASSERT_TRUE(f.op == op_close);
    c.send_frame(op_close, testutil::ws_close_body(1001));
    ASSERT_TRUE(c.closed_by_peer(std::chrono::milliseconds(8000)));
}

UTEST(reverse_proxy, an_upstream_that_refuses_the_upgrade_is_an_ordinary_answer) {
    testutil::local_server up([](httpp::server& s) {
        httpp::ws_handler h;
        h.on_handshake = [](std::shared_ptr<const httpp::server_request>, httpp::ws_acceptor a) { a.reject(403, "no ws for you"); };
        s.route_ws("/ws", std::move(h));
    });
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    testutil::ws_client c(front.port);
    c.send_raw(testutil::ws_client::upgrade_request("/ws"));
    const std::string head = c.read_head();
    ASSERT_EQ(403, testutil::head_status(head));
}

UTEST(reverse_proxy, an_upgrade_request_to_a_plain_route_is_answered_as_a_request) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    testutil::ws_client c(front.port);
    c.send_raw(testutil::ws_client::upgrade_request("/echo"));
    const std::string head = c.read_head();
    ASSERT_EQ(200, testutil::head_status(head)); // the upstream ignored the Upgrade: an ordinary answer, not a switch
}

// ---- what other threads hold of the client engine must not outlive it (ADR-0142) ----
// A resume function and an upgrade handle are given to code on other threads. The engine may be destroyed while they are held; calling them then
// must do nothing, and must not touch the engine, its loop, or the exchange or connection they stood for (the address sanitizer reports it).

UTEST(engine_handles, a_resume_function_kept_past_the_engine_does_nothing) {
    testutil::local_server srv(upstream_routes);
    std::function<void(bool)> kept;
    std::promise<void> held;
    auto held_f = held.get_future();
    std::atomic<int> holds{0};
    {
        httpp::detail::async_http eng;
        auto sink = std::make_shared<httpp::detail::body_sink>();
        sink->on_head = [](const httpp::response&) { return httpp::detail::body_sink::verdict::stream; };
        sink->on_data = [](const char*, std::size_t) { return true; };
        sink->hold = [&](std::function<void(bool)> resume) {
            if (holds++ == 0) {
                kept = std::move(resume);
                held.set_value();
            } else {
                resume(true);
            }
        };
        httpp::detail::async_job job;
        job.host = "127.0.0.1";
        job.port = srv.port;
        job.target = "/big";
        job.sink = sink;
        eng.submit(std::move(job), [](httpp::response) {});
        ASSERT_TRUE(held_f.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    } // the engine is destroyed with the exchange held
    std::thread other([&] {
        kept(true);
        kept(false);
    });
    other.join();
    kept = nullptr;
}

UTEST(engine_handles, an_upgrade_handle_kept_past_the_engine_does_nothing) {
    testutil::local_server up([](httpp::server& s) { s.route_ws("/echo", ws_echo()); });
    std::shared_ptr<httpp::detail::upgrade_io> kept;
    std::promise<void> opened;
    auto opened_f = opened.get_future();
    std::atomic<int> closes{0};
    {
        httpp::detail::async_http eng;
        auto sink = std::make_shared<httpp::detail::body_sink>();
        sink->on_head = [](const httpp::response&) { return httpp::detail::body_sink::verdict::stream; };
        auto pipe = std::make_shared<httpp::detail::upgrade_sink>();
        pipe->on_open = [&](std::shared_ptr<httpp::detail::upgrade_io> io) {
            kept = std::move(io);
            opened.set_value();
        };
        pipe->on_close = [&] { ++closes; };
        httpp::detail::async_job job;
        job.host = "127.0.0.1";
        job.port = up.port;
        job.target = "/echo";
        job.keep_alive = false;
        job.headers = {{"Connection", "Upgrade"}, {"Upgrade", "websocket"}, {"Sec-WebSocket-Version", "13"}, {"Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ=="}};
        job.sink = sink;
        job.upgrade = pipe;
        eng.submit(std::move(job), [](httpp::response) {});
        ASSERT_TRUE(opened_f.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    } // the engine is destroyed with the connection upgraded: the pipe is closed, once
    ASSERT_EQ(1, closes.load());
    std::thread other([&] {
        kept->write("late");
        kept->pause_reading(true);
        kept->pause_reading(false);
        kept->close_after_flush();
        kept->close();
    });
    other.join();
    kept.reset();
    ASSERT_EQ(1, closes.load());
}

// ---- a request that comes back to a proxy (ADR-0141) ----

UTEST(reverse_proxy, a_request_that_has_been_through_the_proxy_already_is_refused_as_a_loop) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    httpp::client c(front.url());

    // The upstream sees the name of the proxy in a Via line...
    auto first = c.get("/echo");
    ASSERT_EQ(200, first.status);
    const std::size_t at = first.body.find("Via: 1.1 httpp-");
    ASSERT_TRUE(at != std::string::npos);
    const std::size_t end = first.body.find('\n', at);
    const std::string via = first.body.substr(at + 5, end - at - 5); // "1.1 httpp-..."

    // ... and a request that arrives carrying that name has been here already: 508, and it never reaches the upstream.
    ASSERT_EQ(508, c.get("/echo", {{"Via", via}}).status);
    // A Via line of some other proxy passes, and is kept, with this one's added after it.
    auto other = c.get("/echo", {{"Via", "1.1 some-other-proxy"}});
    ASSERT_EQ(200, other.status);
    ASSERT_TRUE(other.body.find("some-other-proxy") != std::string::npos);
}

UTEST(reverse_proxy, a_chain_of_too_many_proxies_is_refused_as_a_loop) {
    testutil::local_server up(upstream_routes);
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).mount(s, "/"); });
    httpp::client c(front.url());
    std::string chain;
    for (int i = 0; i < 20; ++i) chain += (i ? ", 1.1 hop" : "1.1 hop") + std::to_string(i);
    ASSERT_EQ(508, c.get("/echo", {{"Via", chain}}).status);
    ASSERT_EQ(200, c.get("/echo", {{"Via", "1.1 hop0, 1.1 hop1, 1.1 hop2"}}).status);
}

// ---- an idle WebSocket is closed when idle_timeout() says so ----

UTEST(reverse_proxy, an_idle_websocket_is_closed_and_one_that_keeps_moving_is_not) {
    testutil::local_server up([](httpp::server& s) { s.route_ws("/echo", ws_echo()); });
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(up.url()).idle_timeout(0.5).mount(s, "/"); });

    {
        testutil::ws_client busy(front.port);
        ASSERT_EQ(101, testutil::head_status(busy.handshake("/echo")));
        for (int i = 0; i < 8; ++i) { // 1.2 s in all, more than twice the limit, but never silent for 0.5 s
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            busy.send_frame(op_text, "tick");
            testutil::ws_frame_in f;
            ASSERT_TRUE(busy.read_frame(f));
            ASSERT_TRUE(f.op == op_text && f.payload == "tick");
        }
    }
    testutil::ws_client idle(front.port);
    ASSERT_EQ(101, testutil::head_status(idle.handshake("/echo")));
    ASSERT_TRUE(idle.closed_by_peer(std::chrono::milliseconds(5000))); // nothing was said for 0.5 s: the proxy closed both sides
}

UTEST(reverse_proxy, idle_timeout_is_checked) {
    httpp::reverse_proxy p("http://example.com");
    ASSERT_TRUE(rejects([&] { p.idle_timeout(-1); }));
    p.idle_timeout(0); // never: the default
}

#if HTTPP_WITH_TLS
// ---- an https upstream, and wss ----

namespace {

// The test certificates as files (the API takes paths), written once per process into a folder that goes with the process.
struct proxy_cert_files {
    httpp::temp_path dir{"httpp_proxy_tls_"};
    std::string cert, key;
    proxy_cert_files() {
        auto put = [&](const char* name, const char* text) {
            const std::string p = (dir / name).str();
            std::ofstream(p, std::ios::binary) << text;
            return p;
        };
        cert = put("cert.pem", testcerts::good_cert);
        key = put("key.pem", testcerts::good_key);
    }
};

const proxy_cert_files& proxy_certs() {
    static proxy_cert_files files;
    return files;
}

std::string https_url(const testutil::local_server& s) { return "https://127.0.0.1:" + std::to_string(s.port); }

} // namespace

UTEST(reverse_proxy, an_https_upstream_is_reached_and_its_certificate_is_checked) {
    testutil::local_server up([](httpp::server& s) {
        upstream_routes(s);
        s.tls(proxy_certs().cert, proxy_certs().key);
    });
    testutil::local_server trusting([&](httpp::server& s) { httpp::reverse_proxy(https_url(up)).verify(false).mount(s, "/"); });
    testutil::local_server strict([&](httpp::server& s) { httpp::reverse_proxy(https_url(up)).mount(s, "/"); }); // a self-signed certificate is not trusted

    httpp::client c1(trusting.url());
    auto ok = c1.get("/echo?x=1");
    ASSERT_EQ(200, ok.status);
    ASSERT_TRUE(ok.body.find("GET /echo?x=1\n") == 0);
    ASSERT_TRUE(ok.body.find("X-Forwarded-Proto: http\n") != std::string::npos); // what this server saw, not what the upstream speaks

    httpp::client c2(strict.url());
    ASSERT_EQ(502, c2.get("/echo").status);
}

UTEST(reverse_proxy, a_websocket_goes_through_to_a_wss_upstream) {
    testutil::local_server up([](httpp::server& s) {
        s.route_ws("/echo", ws_echo());
        s.tls(proxy_certs().cert, proxy_certs().key);
    });
    testutil::local_server front([&](httpp::server& s) { httpp::reverse_proxy(https_url(up)).verify(false).mount(s, "/"); });
    testutil::ws_client c(front.port);
    ASSERT_EQ(101, testutil::head_status(c.handshake("/echo")));
    c.send_frame(op_text, "over tls");
    testutil::ws_frame_in f;
    ASSERT_TRUE(c.read_frame(f));
    ASSERT_TRUE(f.op == op_text && f.payload == "over tls");

    // and a big message, which spans many TLS records both ways
    std::string payload(1u << 20, 0);
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(i * 17 + 3);
    c.send_frame(op_binary, payload);
    ASSERT_TRUE(c.read_frame(f, std::chrono::milliseconds(20000)));
    ASSERT_TRUE(f.op == op_binary && f.payload == payload);
}
#endif // HTTPP_WITH_TLS
