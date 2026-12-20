#include "internal/async_http.hpp"
#include "internal/content_decode.hpp"
#include "internal/logging.hpp"
#include "internal/loop_ref.hpp"
#include "internal/thread_exit.hpp"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#endif
#ifndef ASIO_STANDALONE
#  define ASIO_STANDALONE
#endif
#include <asio.hpp>

#include "internal/tls_session.hpp"
#include "llhttp.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <deque>
#include <map>
#include <atomic>
#include <mutex>
#include <thread>
#include <tuple>
#include <unordered_set>

namespace httpp::detail {
namespace {

// The status line and headers of a response, and the same for each 1xx before it (curl 100 KB, Go 1 MB, urllib3 64 KiB per line): the
// size the server side allows for a request head too (async_server.cpp, max_header_total).
constexpr std::size_t max_response_head = 64u * 1024;

using asio::ip::tcp;

// A new connection is opened only when no idle one is available, so the pool never holds more than the peak number of requests that were in
// flight at once. This limit only guards against a huge burst. It used to be 8: with more than 8 requests in flight at once (32 threads on a
// free-threaded Python, or 32 asyncio tasks) every connection above the 8th was closed when its response ended and opened again for the next
// request, which made the network thread several times slower per request (ADR-0071).
// ponytail: after a burst, up to this many idle sockets stay open until idle_timeout_sec. Upgrade: shrink the pool faster than the timeout.
constexpr std::size_t max_idle_per_origin = 256;
constexpr int idle_timeout_sec = 60; // an idle pooled connection is closed after this long

bool ieq(const std::string& a, const char* b) {
    std::size_t n = std::char_traits<char>::length(b);
    return a.size() == n && std::equal(a.begin(), a.end(), b, [](unsigned char x, unsigned char y) {
        return std::tolower(x) == std::tolower(y);
    });
}

bool has_header(const async_job& j, const char* name) {
    for (const auto& h : j.headers) if (ieq(h.first, name)) return true;
    return false;
}

// Header injection guard: nothing that ends up on the wire may contain CR or LF.
bool clean(const std::string& s, bool allow_space) {
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == 0) return false;
        if (!allow_space && c == ' ') return false;
    }
    return true;
}

bool idempotent(const std::string& m) {
    return ieq(m, "GET") || ieq(m, "HEAD") || ieq(m, "OPTIONS") || ieq(m, "PUT") || ieq(m, "DELETE");
}

// Outcome of one connection operation.
struct io_result {
    bool ok = true;
    bool eof = false;        // read: the peer closed the connection
    error_kind kind = error_kind::other;
    std::string message;
    std::string data;        // read: plaintext (after TLS decryption)
};

// host, port, tls, verify, ca file, proxy host, proxy port, proxy kind, SOCKS user and password (the credentials shape the tunnel itself)
using key_t = std::tuple<std::string, int, bool, bool, std::string, std::string, int, int, std::string, std::string>;

} // namespace

struct async_http::impl {
    asio::io_context io;
    asio::executor_work_guard<asio::io_context::executor_type> guard{io.get_executor()};
    // The way other threads reach the loop (ADR-0142). The tables below hold what is bound to `io`; they are destroyed before `loop_closer`,
    // which is destroyed before `io`: the handle is open for as long as any of it can be destroyed.
    std::shared_ptr<loop_handle> loop = std::make_shared<loop_handle>([this](std::function<void()> f) { asio::post(io, std::move(f)); });
    loop_closer loop_closer_{loop};
    std::thread thread;

    struct connection;
    struct exchange;
    // Destruction order matters (reverse of declaration): idle connections go first, while `io` lives.
    std::map<key_t, std::deque<std::shared_ptr<connection>>> idle; // loop thread only
    std::unordered_set<std::shared_ptr<exchange>> live;             // loop thread only
    struct duplex;
    std::unordered_set<std::shared_ptr<duplex>> pipes;              // upgraded connections (loop thread only)
    // Trust settings per (verify, ca_file). The system roots take tens of ms to parse: do it once.
    // ponytail: never evicted; a program uses a handful of ca_file values. Upgrade: LRU if that changes.
    std::map<std::tuple<bool, std::string>, std::shared_ptr<const tls_context>> tls_contexts; // loop thread only

    std::shared_ptr<const tls_context> context_for(bool verify, const std::string& ca_file, std::string& error) {
        auto key = std::make_tuple(verify, verify ? ca_file : std::string());
        auto it = tls_contexts.find(key);
        if (it != tls_contexts.end()) return it->second;
        auto c = make_tls_context(verify, ca_file, error);
        if (c) tls_contexts.emplace(std::move(key), c);
        return c;
    }

    // The thread exit hook runs after the loop ended (the Python binding frees the thread state it kept for this network thread).
    impl() : thread([this] {
        thread_exit_scope at_exit;
        loop_thread_scope on_loop(*loop);
        io.run();
    }) {}

    static key_t key_of(const async_job& j) {
        const bool socks = !j.proxy_host.empty() && j.proxy_type != proxy_kind::http;
        return {j.host, j.port, j.tls, j.verify, j.verify ? j.ca_file : std::string(), j.proxy_host, j.proxy_port,
                static_cast<int>(j.proxy_type), socks ? j.proxy_user : std::string(), socks ? j.proxy_password : std::string()};
    }

    std::shared_ptr<connection> take_idle(const key_t& key);
    void put_idle(const std::shared_ptr<connection>& c);
    void forget_idle(connection* c);

    // ---------------------------------------------------------------- one TCP (+TLS) connection
    // Hides resolving, connecting, the proxy CONNECT tunnel and TLS behind three operations (connect,
    // write, read) that deal in plaintext. One operation at a time; its callback runs on the loop thread
    // exactly once (also on timeout or abort). A closed connection never calls back.
    struct connection : std::enable_shared_from_this<connection> {
        impl& owner;
        std::shared_ptr<loop_handle> loop; // its own copy: the check in the destructor must not reach through `owner`, which may be gone
        key_t key;
        tcp::resolver resolver;
        tcp::socket sock;
        asio::steady_timer timer;       // deadline of the current operation
        asio::steady_timer idle_timer;  // lifetime of an idle, pooled connection
        std::uint64_t armed = 0;
        std::uint64_t watch_gen = 0;
        std::function<void(io_result)> pending;
        std::unique_ptr<tls_session> tls;
        bool tls_ready = false;
        bool reused = false;
        bool closed = false;
        double timeout = 0; // seconds
        std::function<void(trace_step, std::string_view)> trace; // the current exchange's on_trace (cleared when it ends)
        void note(trace_step step, std::string_view detail) const { if (trace) trace(step, detail); }
        const char* phase = ""; // what the connection is doing, for a timeout's message: "timed out while <phase>" (a string literal)
        std::string rbuf = std::string(16384, '\0');
        std::string wire;               // ciphertext (or plain bytes) being written
        std::string head;               // proxy CONNECT response head

        connection(impl& o, key_t k) : owner(o), loop(o.loop), key(std::move(k)), resolver(o.io), sock(o.io), timer(o.io), idle_timer(o.io) {}
        ~connection() { HTTPP_LOOP_CHECK_DESTROY(loop, "client connection"); }

        // ---- operation plumbing ----
        void begin(double timeout_sec, std::function<void(io_result)> cb) {
            pending = std::move(cb);
            timeout = timeout_sec;
            arm();
        }
        void arm() {
            const std::uint64_t gen = ++armed;
            if (timeout <= 0) return;
            timer.expires_after(seconds_to_ms(timeout));
            timer.async_wait([self = shared_from_this(), gen](std::error_code ec) {
                if (ec || gen != self->armed || self->closed) return;
                self->fail(error_kind::timeout, *self->phase ? std::string("timed out while ") + self->phase : std::string("timed out"));
            });
        }
        // Releases the callback of the operation in flight without calling it. The callback holds the exchange that owns this
        // connection, so keeping it after the exchange gave up would be a reference cycle (the exchange then leaks, ADR-0047).
        void drop_pending() {
            auto dead = std::move(pending);
            pending = nullptr;
        }

        void finish(io_result r) {
            ++armed;
            timer.cancel();
            if (auto cb = std::move(pending)) {
                pending = nullptr;
                cb(std::move(r));
            }
        }
        void fail(error_kind k, std::string msg) {
            if (closed) return;
            close();
            io_result r;
            r.ok = false;
            r.kind = k;
            r.message = std::move(msg);
            finish(std::move(r));
        }
        void close() {
            if (closed) return;
            closed = true;
            ++watch_gen;
            std::error_code ignored;
            sock.close(ignored);
            resolver.cancel();
            idle_timer.cancel();
            owner.forget_idle(this);
        }

        // ---- connect: resolve, connect, [proxy CONNECT], [TLS handshake] ----
        void connect(const async_job& job, std::function<void(io_result)> cb) {
            const bool via_proxy = !job.proxy_host.empty();
            const bool socks = via_proxy && job.proxy_type != proxy_kind::http;
            if (job.tls) {
                std::string err;
                auto ctx = owner.context_for(job.verify, job.ca_file, err);
                if (!ctx) { pending = std::move(cb); return fail(error_kind::tls, err); }
                tls = std::make_unique<tls_session>(std::move(ctx), std::string(urlparser::bare_host(job.host)));
                if (!tls->ok()) { pending = std::move(cb); return fail(error_kind::tls, tls->error()); }
            }
            trace = job.on_trace;
            begin(job.connect_timeout_sec > 0 ? job.connect_timeout_sec : job.timeout_sec, std::move(cb));
            // job.host and job.proxy_host are URL authority text and keep an IPv6 literal's brackets ("[::1]"), which a resolver does not know
            const std::string host(urlparser::bare_host(via_proxy ? job.proxy_host : job.host));
            const int port = via_proxy ? job.proxy_port : job.port;
            phase = "resolving the host";
            resolver.async_resolve(host, std::to_string(port),
                [self = shared_from_this(), job_host = job.host, job_proxy_host = job.proxy_host, job_port = job.port, via_proxy, tunnel = via_proxy && !socks && job.tls,
                 auth = job.proxy_authorization, socks, remote_dns = job.proxy_type == proxy_kind::socks5h,
                 user = job.proxy_user, pass = job.proxy_password](std::error_code ec, tcp::resolver::results_type eps) {
                    if (self->closed) return;
                    if (ec) return self->fail(error_kind::resolve, "cannot resolve host: " + ec.message());
                    self->phase = "connecting";
                    if (self->trace) {
                        std::string found;
                        for (const auto& e : eps) found += (found.empty() ? "" : ", ") + e.endpoint().address().to_string();
                        self->note(trace_step::resolved, std::string(urlparser::bare_host(via_proxy ? job_proxy_host : job_host)) + ": " + found);
                    }
                    self->arm();
                    asio::async_connect(self->sock, eps,
                        [self, job_host, job_port, via_proxy, tunnel, auth, socks, remote_dns, user, pass](std::error_code ec2, const tcp::endpoint& ep) {
                            if (self->closed) return;
                            if (ec2) return self->fail(error_kind::connection, (via_proxy ? "cannot connect to the proxy: " : "cannot connect: ") + ec2.message());
                            if (self->trace) self->note(trace_step::connected, ep.address().to_string() + " port " + std::to_string(ep.port()));
                            if (socks) return self->socks_handshake(job_host, job_port, remote_dns, user, pass);
                            if (tunnel) return self->open_tunnel(job_host, job_port, auth);
                            self->after_tcp();
                        });
                });
        }

        // ---- SOCKS5 (RFC 1928, user/password RFC 1929): negotiate, authenticate, CONNECT; then the socket is a plain tunnel ----
        void socks_write(std::string data, std::function<void()> next) {
            wire = std::move(data);
            arm();
            asio::async_write(sock, asio::buffer(wire), [self = shared_from_this(), next = std::move(next)](std::error_code ec, std::size_t) {
                if (self->closed) return;
                if (ec) return self->fail(error_kind::connection, "SOCKS5 proxy write failed: " + ec.message());
                next();
            });
        }

        void socks_read(std::size_t n, std::function<void(std::string)> next) {
            arm();
            asio::async_read(sock, asio::buffer(&rbuf[0], n), [self = shared_from_this(), n, next = std::move(next)](std::error_code ec, std::size_t) {
                if (self->closed) return;
                if (ec) return self->fail(error_kind::connection, "the SOCKS5 proxy closed the connection during the handshake");
                next(std::string(self->rbuf.data(), n));
            });
        }

        void socks_handshake(const std::string& host, int port, bool remote_dns, const std::string& user, const std::string& pass) {
            const bool auth = !user.empty() || !pass.empty();
            phase = "negotiating with the SOCKS proxy";
            socks_write(auth ? std::string("\x05\x02\x00\x02", 4) : std::string("\x05\x01\x00", 3),
                [self = shared_from_this(), host, port, remote_dns, user, pass, auth] {
                    self->socks_read(2, [self, host, port, remote_dns, user, pass, auth](std::string r) {
                        if (static_cast<unsigned char>(r[0]) != 5) return self->fail(error_kind::connection, "not a SOCKS5 proxy (bad version in its reply)");
                        const unsigned char method = static_cast<unsigned char>(r[1]);
                        if (method == 0x00) return self->socks_request(host, port, remote_dns);
                        if (method == 0x02 && auth) {
                            std::string req(1, '\x01');
                            req += static_cast<char>(user.size()); req += user;
                            req += static_cast<char>(pass.size()); req += pass;
                            return self->socks_write(std::move(req), [self, host, port, remote_dns] {
                                self->socks_read(2, [self, host, port, remote_dns](std::string a) {
                                    if (a[1] != 0) return self->fail(error_kind::connection, "the SOCKS5 proxy refused the user name and password");
                                    self->socks_request(host, port, remote_dns);
                                });
                            });
                        }
                        self->fail(error_kind::connection, method == 0xFF ? "the SOCKS5 proxy accepts none of the offered authentication methods"
                                                                          : "the SOCKS5 proxy chose an authentication method that was not offered");
                    });
                });
        }

        // The CONNECT request: an IP literal goes as an address; a name goes to the proxy (socks5h) or is resolved here first (socks5).
        void socks_request(const std::string& host, int port, bool remote_dns) {
            const std::string literal(urlparser::bare_host(host));
            std::error_code ip_ec;
            const auto ip = asio::ip::make_address(literal, ip_ec);
            if (!ip_ec) return socks_send_connect(ip, std::string(), port);
            if (remote_dns) {
                if (host.size() > 255) return fail(error_kind::connection, "the host name is too long for SOCKS5 (255 bytes)");
                return socks_send_connect(asio::ip::address(), host, port);
            }
            arm();
            resolver.async_resolve(host, std::to_string(port), [self = shared_from_this(), port](std::error_code ec, tcp::resolver::results_type eps) {
                if (self->closed) return;
                if (ec || eps.begin() == eps.end()) return self->fail(error_kind::resolve, "cannot resolve host: " + ec.message());
                self->socks_send_connect(eps.begin()->endpoint().address(), std::string(), port);
            });
        }

        void socks_send_connect(const asio::ip::address& ip, const std::string& name, int port) {
            std::string req("\x05\x01\x00", 3);
            if (!name.empty()) {
                req += '\x03';
                req += static_cast<char>(name.size());
                req += name;
            } else if (ip.is_v4()) {
                req += '\x01';
                const auto b = ip.to_v4().to_bytes();
                req.append(reinterpret_cast<const char*>(b.data()), b.size());
            } else {
                req += '\x04';
                const auto b = ip.to_v6().to_bytes();
                req.append(reinterpret_cast<const char*>(b.data()), b.size());
            }
            req += static_cast<char>((port >> 8) & 0xFF);
            req += static_cast<char>(port & 0xFF);
            socks_write(std::move(req), [self = shared_from_this()] {
                self->socks_read(4, [self](std::string h) {
                    static const char* why[] = {"succeeded", "general failure", "not allowed by the proxy's rules", "network unreachable",
                                                "host unreachable", "connection refused", "TTL expired", "command not supported", "address type not supported"};
                    const unsigned char rep = static_cast<unsigned char>(h[1]);
                    if (static_cast<unsigned char>(h[0]) != 5) return self->fail(error_kind::connection, "not a SOCKS5 proxy (bad version in its reply)");
                    if (rep != 0) return self->fail(error_kind::connection, std::string("the SOCKS5 proxy refused the connection: ") + (rep <= 8 ? why[rep] : "unknown error"));
                    auto done = [self](std::string) { self->after_tcp(); };
                    switch (static_cast<unsigned char>(h[3])) {
                        case 1: return self->socks_read(4 + 2, done);
                        case 4: return self->socks_read(16 + 2, done);
                        case 3:
                            return self->socks_read(1, [self, done](std::string len) {
                                self->socks_read(static_cast<unsigned char>(len[0]) + 2, done);
                            });
                        default: return self->fail(error_kind::connection, "the SOCKS5 proxy sent an address type that is not defined");
                    }
                });
            });
        }

        void open_tunnel(const std::string& host, int port, const std::string& auth) {
            const std::string authority = host + ":" + std::to_string(port);
            phase = "opening the proxy tunnel";
            std::string req = "CONNECT " + authority + " HTTP/1.1\r\nHost: " + authority + "\r\n";
            if (!auth.empty()) req += "Proxy-Authorization: " + auth + "\r\n";
            req += "\r\n";
            wire = std::move(req);
            arm();
            asio::async_write(sock, asio::buffer(wire), [self = shared_from_this()](std::error_code ec, std::size_t) {
                if (self->closed) return;
                if (ec) return self->fail(error_kind::connection, "proxy write failed: " + ec.message());
                self->head.clear();
                self->read_tunnel_reply();
            });
        }

        void read_tunnel_reply() {
            arm();
            sock.async_read_some(asio::buffer(rbuf), [self = shared_from_this()](std::error_code ec, std::size_t n) {
                if (self->closed) return;
                if (ec) return self->fail(error_kind::connection, "the proxy closed the connection during CONNECT");
                self->head.append(self->rbuf.data(), n);
                const auto end = self->head.find("\r\n\r\n");
                if (end == std::string::npos) {
                    if (self->head.size() > 16384) return self->fail(error_kind::connection, "proxy CONNECT reply too large");
                    return self->read_tunnel_reply();
                }
                // "HTTP/1.1 200 Connection established"
                int status = 0;
                const auto sp = self->head.find(' ');
                if (sp != std::string::npos) status = std::atoi(self->head.c_str() + sp + 1);
                if (status < 200 || status > 299)
                    return self->fail(error_kind::connection, "the proxy refused CONNECT (status " + std::to_string(status) + ")" + (status == 407 ? ": proxy authentication required" : ""));
                self->head.clear();
                self->after_tcp();
            });
        }

        void after_tcp() {
            if (!tls) return finish(io_result{});
            phase = "doing the TLS handshake";
            tls_pump_handshake();
        }

        // ---- TLS handshake / read pumps share the socket I/O below ----
        void tls_pump_handshake() {
            auto r = tls->handshake();
            if (r == tls_session::result::failed) return fail(error_kind::tls, tls->error());
            if (r == tls_session::result::ok) {
                tls_ready = true;
                if (trace) note(trace_step::tls_established, tls->description());
                return flush_then([self = shared_from_this()] { self->finish(io_result{}); });
            }
            flush_then([self = shared_from_this()] {
                self->read_wire([self](const std::string& bytes) {
                    self->tls->feed(bytes.data(), bytes.size());
                    self->tls_pump_handshake();
                }, [self](bool eof, const std::string& msg) {
                    self->fail(error_kind::tls, eof ? "connection closed during the TLS handshake" : msg);
                });
            });
        }

        // Writes tls->take_output() if there is any, then calls `next`.
        void flush_then(std::function<void()> next) {
            wire = tls->take_output();
            if (wire.empty()) return next();
            arm();
            asio::async_write(sock, asio::buffer(wire), [self = shared_from_this(), next = std::move(next)](std::error_code ec, std::size_t) {
                if (self->closed) return;
                if (ec) return self->fail(self->tls_ready ? error_kind::connection : error_kind::tls, "write failed: " + ec.message());
                next();
            });
        }

        void read_wire(std::function<void(const std::string&)> on_bytes, std::function<void(bool, const std::string&)> on_error) {
            arm();
            sock.async_read_some(asio::buffer(rbuf), [self = shared_from_this(), on_bytes = std::move(on_bytes), on_error = std::move(on_error)](std::error_code ec, std::size_t n) {
                if (self->closed) return;
                if (ec) return on_error(ec == asio::error::eof, "read failed: " + ec.message());
                on_bytes(std::string(self->rbuf.data(), n));
            });
        }

        // ---- write ----
        void write(std::string data, double timeout_sec, std::function<void(io_result)> cb) {
            begin(timeout_sec, std::move(cb));
            phase = "sending the request";
            if (!tls) {
                wire = std::move(data);
                return asio::async_write(sock, asio::buffer(wire), [self = shared_from_this()](std::error_code ec, std::size_t) {
                    if (self->closed) return;
                    if (ec) return self->fail(error_kind::connection, "write failed: " + ec.message());
                    self->finish(io_result{});
                });
            }
            if (tls->write(data) == tls_session::result::failed) return fail(error_kind::tls, tls->error());
            flush_then([self = shared_from_this()] { self->finish(io_result{}); });
        }

        // ---- read: the next chunk of plaintext, or eof ----
        void read(double timeout_sec, std::function<void(io_result)> cb) {
            begin(timeout_sec, std::move(cb));
            phase = "waiting for the response";
            if (!tls) {
                return read_wire([self = shared_from_this()](const std::string& bytes) {
                    io_result r;
                    r.data = bytes;
                    self->finish(std::move(r));
                }, [self = shared_from_this()](bool eof, const std::string& msg) {
                    if (eof) { io_result r; r.eof = true; return self->finish(std::move(r)); }
                    self->fail(error_kind::connection, msg);
                });
            }
            tls_read_pump();
        }

        void tls_read_pump() {
            std::string plain;
            auto r = tls->read(plain);
            if (r == tls_session::result::ok) {
                io_result out;
                out.data = std::move(plain);
                return flush_then([self = shared_from_this(), out = std::move(out)]() mutable { self->finish(std::move(out)); });
            }
            if (r == tls_session::result::closed) { io_result e; e.eof = true; return finish(std::move(e)); }
            if (r == tls_session::result::failed) return fail(error_kind::tls, tls->error());
            flush_then([self = shared_from_this()] { // needs more ciphertext
                self->read_wire([self](const std::string& bytes) {
                    self->tls->feed(bytes.data(), bytes.size());
                    self->tls_read_pump();
                }, [self](bool eof, const std::string& msg) {
                    if (eof) { io_result e; e.eof = true; return self->finish(std::move(e)); }
                    self->fail(error_kind::connection, msg);
                });
            });
        }

        // ---- idle in the pool: notice a server that hung up ----
        void watch_idle() {
            const std::uint64_t gen = ++watch_gen;
            idle_timer.expires_after(std::chrono::seconds(idle_timeout_sec));
            idle_timer.async_wait([self = shared_from_this(), gen](std::error_code ec) {
                if (!ec && gen == self->watch_gen) self->close();
            });
            sock.async_wait(tcp::socket::wait_read, [self = shared_from_this(), gen](std::error_code ec) {
                if (ec || gen != self->watch_gen || self->closed) return;
                self->idle_readable();
            });
        }
        void stop_watch() {
            ++watch_gen;
            idle_timer.cancel();
            std::error_code ignored;
            sock.cancel(ignored);
        }
        void idle_readable() {
            if (!tls) return close(); // EOF, or bytes nobody asked for: not reusable either way
            // TLS 1.3 sends session tickets after the handshake: those are normal on an idle connection.
            // ponytail: a blocking read on a socket that is known to be readable returns at once.
            std::error_code ec;
            const std::size_t n = sock.read_some(asio::buffer(rbuf), ec);
            if (ec || n == 0) return close();
            tls->feed(rbuf.data(), n);
            std::string plain;
            if (tls->read(plain) != tls_session::result::more) return close();
            const std::string out = tls->take_output();
            if (!out.empty()) asio::write(sock, asio::buffer(out), ec);
            if (ec) return close();
            watch_idle();
        }
    };

    // ---------------------------------------------------------------- one request/response
    struct exchange : std::enable_shared_from_this<exchange> {
        impl& owner;
        std::shared_ptr<loop_handle> loop;
        async_job job;
        done_fn done;

        std::shared_ptr<connection> conn;
        std::string out;          // the request bytes

        llhttp_t parser;
        llhttp_settings_t settings;
        response res;
        bool last_was_value = true;
        std::size_t head_bytes = 0; // header bytes of the message being read (see max_response_head)
        bool finished = false;
        bool message_done = false;
        bool informational = false; // current message is a 1xx we skip
        bool streaming = false;     // the body goes to job.sink->on_data
        bool discarding = false;    // the body is read and thrown away
        bool resp_keep = false;     // the response allows the connection to be reused
        bool upgraded = false;      // the answer is a 101 and the job has an upgrade_sink: the connection becomes a pipe
        bool got_bytes = false;     // any response byte arrived on this attempt
        bool retried = false;
        std::string leftover;       // bytes after the end of the response (then the connection is not reusable)
        asio::steady_timer total;   // the whole-request deadline (job.deadline), when there is one

        ~exchange() { HTTPP_LOOP_CHECK_DESTROY(loop, "client exchange"); }
        exchange(impl& o, async_job j, done_fn d) : owner(o), loop(o.loop), job(std::move(j)), done(std::move(d)), total(o.io) {
            llhttp_settings_init(&settings);
            settings.on_header_field = [](llhttp_t* p, const char* at, std::size_t n) -> int {
                auto* e = static_cast<exchange*>(p->data);
                if (e->last_was_value) e->res.headers.emplace_back();
                e->last_was_value = false;
                e->res.headers.back().first.append(at, n);
                return e->head_too_big(n + 4);
            };
            settings.on_header_value = [](llhttp_t* p, const char* at, std::size_t n) -> int {
                auto* e = static_cast<exchange*>(p->data);
                e->last_was_value = true;
                e->res.headers.back().second.append(at, n);
                return e->head_too_big(n);
            };
            settings.on_headers_complete = [](llhttp_t* p) -> int {
                auto* e = static_cast<exchange*>(p->data);
                int code = p->status_code;
                if (code >= 100 && code < 200 && code != 101) { // 100 Continue etc.: the real one follows
                    e->informational = true;
                    return 0;
                }
                e->res.status = code;
                e->resp_keep = llhttp_should_keep_alive(p) != 0;
                if (e->job.sink) {
                    switch (e->job.sink->on_head(e->res)) {
                    case body_sink::verdict::stream: e->streaming = true; break;
                    case body_sink::verdict::skip: e->discarding = true; break;
                    case body_sink::verdict::abort:
                        e->fail(error_kind::canceled, "stopped by the body sink");
                        return HPE_USER;
                    }
                }
                return ieq(e->job.method, "HEAD") ? 1 : 0; // 1: this response has no body
            };
            settings.on_body = [](llhttp_t* p, const char* at, std::size_t n) -> int {
                auto* e = static_cast<exchange*>(p->data);
                if (e->discarding) return 0;
                if (e->streaming) {
                    e->res.bytes_received += n; // counted before the sink sees them, so a sink that stops the transfer is included
                    if (e->job.sink->on_data(at, n)) return 0;
                    e->fail(error_kind::canceled, "stopped by the body sink");
                    return HPE_USER;
                }
                if (e->job.max_response_size && e->res.body.size() + n > e->job.max_response_size) {
                    e->res.status = 413;
                    e->fail(error_kind::too_large, "response body exceeds max_response_size");
                    return HPE_USER;
                }
                e->res.body.append(at, n);
                e->res.bytes_received += n;
                return 0;
            };
            settings.on_message_complete = [](llhttp_t* p) -> int {
                auto* e = static_cast<exchange*>(p->data);
                if (e->informational) { // discard the 1xx head and keep waiting
                    e->informational = false;
                    e->res.headers.clear();
                    e->head_bytes = 0;
                    e->last_was_value = true;
                    return 0;
                }
                e->message_done = true;
                if (e->job.upgrade && e->res.status == 101) e->upgraded = true;
                return HPE_PAUSED; // stop here: whatever follows is not part of this response
            };
            llhttp_init(&parser, HTTP_RESPONSE, &settings);
            parser.data = this;
        }

        void abort_now(error_kind k, const std::string& msg) { fail(k, msg); }

        // Called with the size of each piece of a header: refuses a head over the limit (a server that sends headers for ever).
        int head_too_big(std::size_t n) {
            head_bytes += n;
            if (head_bytes <= max_response_head) return 0;
            res.status = 413;
            fail(error_kind::too_large, "response head exceeds " + std::to_string(max_response_head) + " bytes");
            return HPE_USER;
        }

        // Ends the exchange (once) with an error. Never reuses the connection.
        void fail(error_kind k, const std::string& msg) {
            if (finished) return;
            HTTPP_LIB_LOG(debug) << job.method << ' ' << job.host << ':' << job.port << job.target << " failed: " << msg;
            if (conn) {
                conn->close();
                conn->drop_pending();  // a callback still waiting names this exchange: break the cycle (the exchange is held by `live` until complete())
            }
            res.error = k;
            res.error_message = msg;
            if (k != error_kind::too_large) res.status = 0;
            complete();
        }
        void succeed() {
            if (finished) return;
            if (conn) {
                if (job.keep_alive && resp_keep && leftover.empty() && !conn->closed) owner.put_idle(conn);
                else conn->close();
            }
            if (!job.sink && job.auto_decode) decode_content(res, job.max_response_size); // gzip / deflate bodies, see content_decode.hpp; a sink gets the bytes as sent
            complete();
        }
        void complete() {
            finished = true;
            if (conn) conn->trace = nullptr; // a pooled connection must not keep calling this request's callback
            total.cancel(); // releases the handler, which holds this exchange
            auto self = shared_from_this();
            owner.live.erase(self);
            if (done) { auto d = std::move(done); d(std::move(res)); }
        }

        // The total limit (--max-time) ends the request wherever it stands; say where, so a timeout is not just "0 bytes received".
        std::string total_limit_message() const {
            std::string m = "total time limit reached";
            if (conn && *conn->phase) { m += " while "; m += conn->phase; }
            return m;
        }

        void start() {
            if (job.deadline != std::chrono::steady_clock::time_point{}) {
                if (std::chrono::steady_clock::now() >= job.deadline) return fail(error_kind::timeout, total_limit_message());
                total.expires_at(job.deadline);
                total.async_wait([self = shared_from_this()](std::error_code ec) {
                    if (ec || self->finished) return;
                    self->fail(error_kind::timeout, self->total_limit_message());
                });
            }
            if (!clean(job.method, false) || !clean(job.target, false) || !clean(job.host, false) ||
                job.method.empty() || job.target.empty() || !clean(job.proxy_authorization, true)) {
                return fail(error_kind::other, "invalid request line");
            }
            for (const auto& h : job.headers) {
                if (h.first.empty() || !clean(h.first, false) || !clean(h.second, true) ||
                    h.first.find(':') != std::string::npos) {
                    return fail(error_kind::other, "invalid header");
                }
            }
            const bool plain_via_proxy = !job.proxy_host.empty() && !job.tls && job.proxy_type == proxy_kind::http;
            std::string target = job.target;
            if (plain_via_proxy) { // absolute form: the proxy needs to know where to go
                target = "http://" + job.host + (job.port != 80 ? ":" + std::to_string(job.port) : std::string()) + job.target;
            }
            out = job.method + " " + target + " HTTP/1.1\r\n";
            if (!has_header(job, "Host")) {
                out += "Host: " + job.host;
                if (job.port != (job.tls ? 443 : 80)) out += ":" + std::to_string(job.port);
                out += "\r\n";
            }
            for (const auto& h : job.headers) out += h.first + ": " + h.second + "\r\n";
            if (plain_via_proxy && !job.proxy_authorization.empty()) out += "Proxy-Authorization: " + job.proxy_authorization + "\r\n";
            if (!job.keep_alive && !has_header(job, "Connection")) out += "Connection: close\r\n";
            bool wants_len = job.source || !job.body.empty() || ieq(job.method, "POST") || ieq(job.method, "PUT") ||
                             ieq(job.method, "PATCH");
            if (wants_len && !has_header(job, "Content-Length"))
                out += "Content-Length: " + std::to_string(job.source ? job.source->length : job.body.size()) + "\r\n";
            out += "\r\n";
            if (!job.source) out += job.body; // a source is written piece by piece in send()
            use_connection(false);
        }

        void use_connection(bool fresh) {
            const key_t key = impl::key_of(job);
            if (!fresh && job.keep_alive) {
                if (auto c = owner.take_idle(key)) {
                    conn = std::move(c);
                    conn->reused = true;
                    conn->trace = job.on_trace;
                    conn->note(trace_step::reused, job.host + ":" + std::to_string(job.port));
                    return send();
                }
            }
            conn = std::make_shared<connection>(owner, key);
            conn->connect(job, [self = shared_from_this()](io_result r) {
                if (self->finished) return;
                if (!r.ok) return self->fail(r.kind, r.message);
                self->send();
            });
        }

        // The connection was reused and the server had already hung up: try once more on a new one.
        bool maybe_retry(const io_result& r) {
            if (!conn || !conn->reused || got_bytes || retried || r.kind == error_kind::timeout || !idempotent(job.method)) return false;
            retried = true;
            conn->close();
            llhttp_reset(&parser);
            res = response{};
            head_bytes = 0;
            last_was_value = true;
            message_done = false;
            informational = false;
            streaming = discarding = false;
            leftover.clear();
            use_connection(true);
            return true;
        }

        // A body from job.source: the head and the first piece go out together, then one piece per write. Each piece is read when the one
        // before it has been written (back-pressure), so a file of any size costs one buffer.
        std::unique_ptr<body_reader> reader; // the current pass over the source
        std::uint64_t sent = 0;              // body bytes written in this pass

        // ponytail: the response is read only after the whole body is written, so a server that answers early (413) and closes is seen as a
        // write error. Upgrade: start read() before the last piece and keep writing.
        void send_source() {
            std::string error;
            reader = job.source->open(error);
            if (!reader) return fail(error_kind::file, error.empty() ? "cannot open the request body" : error);
            sent = 0;
            if (job.source->on_sent) job.source->on_sent(0);
            pump(out);
        }

        void pump(std::string buf) {
            constexpr std::size_t piece = 64 * 1024;
            const std::size_t head = buf.size();
            std::size_t n = 0;
            const std::uint64_t left = job.source->length - sent;
            if (left > 0) {
                const std::size_t want = left < piece ? static_cast<std::size_t>(left) : piece;
                buf.resize(head + want);
                try {
                    n = reader->read(&buf[head], want);
                } catch (const std::exception& e) {
                    return fail(error_kind::file, e.what());
                }
                if (n == 0) return fail(error_kind::file, "the request body is shorter than it was when the request started");
                buf.resize(head + n);
            }
            conn->write(std::move(buf), job.timeout_sec, [self = shared_from_this(), n](io_result r) {
                if (self->finished) return;
                if (!r.ok) {
                    if (self->maybe_retry(r)) return;
                    return self->fail(r.kind, r.message);
                }
                self->sent += n;
                if (self->job.source->on_sent) self->job.source->on_sent(self->sent);
                if (self->sent >= self->job.source->length) {
                    self->reader.reset();
                    return self->read();
                }
                self->pump(std::string());
            });
        }

        // The head of the request in `out`: the request line and the headers, ending with the empty line, exactly as they are written (the body,
        // if there is one, follows it in `out` and is not part of this).
        std::string_view request_head() const {
            const std::size_t end = out.find("\r\n\r\n");
            return std::string_view(out).substr(0, end == std::string::npos ? out.size() : end + 4);
        }

        void send() {
            if (job.on_trace) job.on_trace(trace_step::sending, request_head());
            if (job.source) return send_source();
            conn->write(out, job.timeout_sec, [self = shared_from_this()](io_result r) {
                if (self->finished) return;
                if (!r.ok) {
                    if (self->maybe_retry(r)) return;
                    return self->fail(r.kind, r.message);
                }
                self->read();
            });
        }

        void read() {
            conn->read(job.timeout_sec, [self = shared_from_this()](io_result r) {
                if (self->finished) return;
                if (!r.ok) {
                    if (self->maybe_retry(r)) return;
                    return self->fail(r.kind, r.message);
                }
                if (r.eof) {
                    if (!self->got_bytes && self->maybe_retry(r)) return;
                    return self->on_eof();
                }
                self->got_bytes = true;
                if (!self->feed_parser(r.data.data(), r.data.size())) return;
                if (self->streaming && self->job.sink->hold) return self->hold_read();
                self->read();
            });
        }

        // The sink asked to decide when the next read happens (body_sink::hold). Resuming posts to the loop thread, so it may come from any thread.
        void hold_read() {
            // What the sink may keep and call from another thread holds the exchange weakly and reaches the loop through the loop handle: the
            // engine may be destroyed while it is held, and the exchange must then go with it, on the loop's own thread.
            // It is always posted, never run inline: the sink may call it from inside its own hold() callback, which is inside a read.
            job.sink->hold([ref = loop_ref<exchange>(shared_from_this(), loop)](bool go_on) {
                ref.post([go_on](exchange& e) {
                    if (e.finished) return;
                    if (!go_on) return e.fail(error_kind::canceled, "stopped by the body sink");
                    e.read();
                });
            });
        }

        // Plaintext HTTP bytes into llhttp. Returns false once the exchange is over (done or failed).
        bool feed_parser(const char* data, std::size_t n) {
            llhttp_errno_t r = llhttp_execute(&parser, data, n);
            if (finished) return false; // too_large already reported from the body callback
            if (r == HPE_PAUSED) { // the response is complete; anything after it is stray
                const char* pos = llhttp_get_error_pos(&parser);
                if (pos && pos >= data && pos < data + n) leftover.assign(pos, static_cast<std::size_t>(data + n - pos));
                if (upgraded) { begin_pipe(); return false; }
                succeed();
                return false;
            }
            if (r != HPE_OK && r != HPE_PAUSED_UPGRADE) {
                fail(error_kind::other, std::string("malformed response: ") + llhttp_errno_name(r));
                return false;
            }
            return true;
        }

        // The 101 came: the connection leaves HTTP. The pipe owns it from here; the exchange reports the 101 head and is over.
        void begin_pipe() {
            auto pipe = std::make_shared<duplex>(owner, conn, std::move(job.upgrade), std::move(leftover), job.upgrade_idle_sec);
            leftover.clear();
            conn->drop_pending();
            ++conn->armed; // no per-step deadline runs on a pipe
            conn->timer.cancel();
            complete();
            pipe->start(std::make_shared<upgrade_handle>(loop_ref<duplex>(pipe, loop)));
        }

        // The peer closed the connection: a body that ends there is legal, a cut-off one is not.
        void on_eof() {
            llhttp_errno_t r = llhttp_finish(&parser);
            if ((r == HPE_OK || r == HPE_PAUSED) && (message_done || res.status != 0)) {
                resp_keep = false; // it ended by closing: the connection is gone
                return succeed();
            }
            fail(error_kind::connection, "connection closed before the response was complete");
        }
    };

    // ---------------------------------------------------------------- an upgraded connection (after a 101)
    // Reads and writes run at the same time (the connection class does one operation at a time, which is right for a request and its answer but
    // not for a stream), so this does its own socket I/O on the connection's socket and TLS session. Loop thread only, except the methods of
    // upgrade_io, which post to it.
    struct duplex : std::enable_shared_from_this<duplex> {
        impl& owner;
        std::shared_ptr<loop_handle> loop;
        std::shared_ptr<connection> conn;
        std::shared_ptr<upgrade_sink> sink;
        std::string first;              // plaintext that arrived in the same read as the head
        std::string outq;               // bytes (ciphertext for TLS) waiting for the socket
        std::size_t outq_plain = 0;     // the plaintext that outq stands for
        std::string wire;               // in flight
        std::size_t wire_plain = 0;
        bool writing = false, reading = false, paused = false, flushing = false, shut = false, dead = false;
        asio::steady_timer linger_timer;
        // The idle limit: one timer, armed for the whole span; when it fires it looks at the last activity and re-arms for what is left, so
        // an active connection costs one clock read per read or write and no timer work.
        asio::steady_timer idle_timer;
        std::chrono::steady_clock::duration idle_span{0};
        std::chrono::steady_clock::time_point last_activity;

        duplex(impl& o, std::shared_ptr<connection> c, std::shared_ptr<upgrade_sink> s, std::string head_rest, double idle_sec)
            : owner(o), loop(o.loop), conn(std::move(c)), sink(std::move(s)), first(std::move(head_rest)), linger_timer(o.io), idle_timer(o.io),
              idle_span(idle_sec > 0 ? std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(idle_sec))
                                     : std::chrono::steady_clock::duration{0}),
              last_activity(std::chrono::steady_clock::now()) {}

        void touch() { last_activity = std::chrono::steady_clock::now(); }

        void arm_idle(std::chrono::steady_clock::duration wait) {
            idle_timer.expires_after(wait);
            idle_timer.async_wait([self = shared_from_this()](std::error_code ec) {
                if (ec || self->dead) return;
                const auto quiet = std::chrono::steady_clock::now() - self->last_activity;
                if (quiet >= self->idle_span) return self->kill(); // nothing moved for the whole span
                self->arm_idle(self->idle_span - quiet);
            });
        }
        ~duplex() { HTTPP_LOOP_CHECK_DESTROY(loop, "upgraded connection"); }

        void start(std::shared_ptr<upgrade_io> handle) {
            owner.pipes.insert(shared_from_this());
            if (idle_span.count() > 0) arm_idle(idle_span);
            if (sink->on_open) sink->on_open(std::move(handle));
            if (dead) return;
            if (!first.empty()) {
                std::string d = std::move(first);
                first.clear();
                deliver(d.data(), d.size());
                if (dead) return;
            }
            if (conn->tls) drain_tls();      // plaintext the TLS session already holds
            if (!dead) read_more();
        }

        void do_pause(bool pause) {
            paused = pause;
            if (!pause) read_more();
        }
        void do_close_after_flush() {
            if (dead || flushing) return;
            flushing = true;
            if (conn->tls) {
                conn->tls->close_notify();
                outq += conn->tls->take_output();
            }
            linger_timer.expires_after(std::chrono::seconds(3));
            linger_timer.async_wait([self = shared_from_this()](std::error_code ec) { if (!ec) self->kill(); });
            pump_write();
            read_more(); // the peer's last bytes are thrown away; its end ends the wait
        }

        void do_write(std::string d) {
            if (dead || flushing) return;
            if (conn->tls) {
                if (conn->tls->write(d) == tls_session::result::failed) return kill();
                outq += conn->tls->take_output();
            } else {
                outq += d;
            }
            outq_plain += d.size();
            pump_write();
        }

        void pump_write() {
            if (dead || writing) return;
            if (outq.empty()) {
                if (flushing && !shut) { // everything is out: tell the peer there is no more
                    shut = true;
                    std::error_code ignored;
                    conn->sock.shutdown(tcp::socket::shutdown_send, ignored);
                }
                return;
            }
            wire = std::move(outq);
            outq.clear();
            wire_plain = outq_plain;
            outq_plain = 0;
            writing = true;
            asio::async_write(conn->sock, asio::buffer(wire), [self = shared_from_this()](std::error_code ec, std::size_t) {
                self->writing = false;
                if (self->dead) return;
                if (ec) return self->kill();
                self->touch();
                const std::size_t plain = self->wire_plain;
                self->wire_plain = 0;
                if (plain && self->sink->on_written) self->sink->on_written(plain);
                if (self->dead) return;
                self->pump_write();
            });
        }

        void read_more() {
            if (dead || reading || (paused && !flushing)) return;
            reading = true;
            conn->sock.async_read_some(asio::buffer(conn->rbuf), [self = shared_from_this()](std::error_code ec, std::size_t n) {
                self->reading = false;
                if (self->dead) return;
                if (ec) return self->kill(); // the peer ended (or the socket failed)
                self->on_wire(n);
            });
        }

        void on_wire(std::size_t n) {
            touch();
            if (flushing) return read_more(); // closing: whatever the peer still sends is thrown away
            if (!conn->tls) {
                deliver(conn->rbuf.data(), n);
            } else {
                conn->tls->feed(conn->rbuf.data(), n);
                drain_tls();
            }
            if (!dead) read_more();
        }

        void drain_tls() {
            for (;;) {
                std::string plain;
                const auto r = conn->tls->read(plain);
                if (r == tls_session::result::ok) {
                    deliver(plain.data(), plain.size());
                    if (dead) return;
                    continue;
                }
                if (r != tls_session::result::more) return kill(); // close_notify, or a failure
                break;
            }
            const std::string out = conn->tls->take_output(); // alerts, session tickets
            if (!out.empty()) {
                outq += out;
                pump_write();
            }
        }

        void deliver(const char* data, std::size_t n) {
            if (n && sink->on_bytes) sink->on_bytes(data, n);
        }

        void kill() {
            if (dead) return;
            dead = true;
            auto keep = shared_from_this();
            linger_timer.cancel();
            idle_timer.cancel();
            conn->close();
            owner.pipes.erase(keep);
            if (sink->on_close) sink->on_close();
        }
    };

    // What the sink of an upgraded connection gets, and may keep and call from any thread: a loop_ref to the duplex. On the loop thread a call takes
    // effect at once (a pause asked for inside on_bytes holds back the very next read); from another thread it is posted, and does nothing if the
    // connection or the engine is gone by then.
    struct upgrade_handle : upgrade_io {
        loop_ref<duplex> ref;
        explicit upgrade_handle(loop_ref<duplex> r) : ref(std::move(r)) {}

        void write(std::string data) override {
            if (data.empty()) return;
            ref.run([d = std::move(data)](duplex& x) mutable { x.do_write(std::move(d)); });
        }
        void pause_reading(bool pause) override {
            ref.run([pause](duplex& x) { x.do_pause(pause); });
        }
        void close() override {
            ref.run([](duplex& x) { x.kill(); });
        }
        void close_after_flush() override {
            ref.run([](duplex& x) { x.do_close_after_flush(); });
        }
    };
};

std::shared_ptr<async_http::impl::connection> async_http::impl::take_idle(const key_t& key) {
    auto it = idle.find(key);
    if (it == idle.end()) return nullptr;
    while (!it->second.empty()) {
        auto c = std::move(it->second.back());
        it->second.pop_back();
        if (!c->closed) {
            c->stop_watch();
            if (it->second.empty()) idle.erase(it);
            return c;
        }
    }
    idle.erase(it);
    return nullptr;
}

void async_http::impl::put_idle(const std::shared_ptr<connection>& c) {
    auto& list = idle[c->key];
    if (list.size() >= max_idle_per_origin) return c->close();
    list.push_back(c);
    c->watch_idle();
}

void async_http::impl::forget_idle(connection* c) {
    auto it = idle.find(c->key);
    if (it == idle.end()) return;
    auto& list = it->second;
    list.erase(std::remove_if(list.begin(), list.end(), [c](const std::shared_ptr<connection>& p) { return p.get() == c; }), list.end());
    if (list.empty()) idle.erase(it);
}

async_http::async_http() : impl_(std::make_unique<impl>()) {}

async_http::~async_http() {
    // Cancel what is in flight on the loop thread, then let the loop drain and exit.
    asio::post(impl_->io, [this] {
        auto copy = impl_->live;
        for (auto& e : copy) e->abort_now(error_kind::canceled, "client destroyed");
        auto pipes = impl_->pipes;
        for (auto& d : pipes) d->kill();
        std::vector<std::shared_ptr<impl::connection>> pooled;
        for (auto& [key, list] : impl_->idle) for (auto& c : list) pooled.push_back(c);
        for (auto& c : pooled) c->close();
    });
    impl_->guard.reset();
    if (impl_->thread.joinable()) impl_->thread.join();
    // The tables are emptied and the handle closed when impl_ is destroyed (see the order of its members).
}

void async_http::submit(async_job job, done_fn done) {
    asio::post(impl_->io, [this, job = std::move(job), done = std::move(done)]() mutable {
        auto ex = std::make_shared<impl::exchange>(*impl_, std::move(job), std::move(done));
        impl_->live.insert(ex);
        ex->start();
    });
}

void async_http::post_after(std::chrono::milliseconds delay, std::function<void()> fn) {
    asio::post(impl_->io, [this, delay, fn = std::move(fn)]() mutable {
        auto timer = std::make_shared<asio::steady_timer>(impl_->io, delay);
        timer->async_wait([timer, fn = std::move(fn)](const asio::error_code& ec) {
            if (!ec) fn();
        });
    });
}

bool async_http::on_loop_thread() const { return std::this_thread::get_id() == impl_->thread.get_id(); }

async_http& shared_async_http() {
    static async_http* instance = new async_http; // see the header: leaked on purpose
    return *instance;
}

async_http& download_async_http() {
    static async_http* instance = new async_http; // leaked on purpose, like shared_async_http()
    return *instance;
}

} // namespace httpp::detail
