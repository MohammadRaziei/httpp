#include "internal/async_server.hpp"
#include "internal/http_reason.hpp"
#include "internal/logging.hpp"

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

// A file body that the kernel sends (ADR-0116): sendfile(2) on Linux and macOS, TransmitFile on Windows. The POSIX two differ in the call, so
// send_file_some() below is the only place that knows; Windows completes through the IO completion port and has its own file_pump().
// Other systems (the BSDs) keep the piece reader; they would add a branch to send_file_some() and nothing else.
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
#  define HTTPP_HAS_SENDFILE 1
#  if defined(_WIN32)
#    include <cstdint>
#    include <mswsock.h> // TransmitFile; the library (mswsock) is linked by CMakeLists.txt
#  else
#    include <cerrno>
#    include <sys/socket.h>
#    include <sys/types.h>
#    if defined(__linux__)
#      include <sys/sendfile.h>
#    else
#      include <sys/uio.h>
#    endif
#  endif
#else
#  define HTTPP_HAS_SENDFILE 0
#endif

#include "llhttp.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <deque>
#include <ctime>
#include <mutex>
#include <optional>
#include <vector>
#include <unordered_set>

namespace httpp::detail {
#if HTTPP_HAS_SENDFILE && !defined(_WIN32)
namespace {
// Sends up to `want` bytes of `fd` from `offset` to the (non-blocking) socket. Returns the bytes sent (> 0), 0 when the file has no byte at
// that offset, or -1 with errno set (EAGAIN: the socket is full). SIGPIPE is ignored by every asio::io_context (signal_init), so a client that
// left is an EPIPE here, not a signal.
ssize_t send_file_some(int socket, int fd, long long offset, std::size_t want) {
#  if defined(__linux__)
    off_t o = static_cast<off_t>(offset);
    return ::sendfile(socket, fd, &o, want);
#  else
    // macOS: the length is in and out. On EAGAIN or EINTR it holds what was sent before, which is progress and not an error. At the end of
    // the file the call succeeds with less than was asked, or with 0.
    off_t len = static_cast<off_t>(want);
    const int r = ::sendfile(fd, socket, static_cast<off_t>(offset), &len, nullptr, 0);
    if (len > 0) return static_cast<ssize_t>(len);
    return r == 0 ? 0 : -1;
#  endif
}
} // namespace
#endif

namespace {

using asio::ip::tcp;

constexpr std::size_t max_uri = 8192;          // request target
constexpr std::size_t max_header_line = 8192;  // one header name or value
constexpr std::size_t max_header_total = 65536; // the whole head
constexpr std::size_t no_limit = static_cast<std::size_t>(-1) / 2;  // keep_alive_max 0: more requests than any connection will see
constexpr int linger_seconds = 2;               // how long to drain a request we refused

const char* reason(int status) {
    if (const char* known = known_reason(status); *known) return known;
    return status >= 200 && status < 300 ? "OK" : status >= 400 && status < 500 ? "Client Error"
           : status >= 500 ? "Server Error" : "Unknown";
}

inline unsigned char ascii_lower(unsigned char c) { return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c; }

// Same bytes, ASCII case folded. The length test is inline, so for a literal it is a constant compare (no strlen call).
bool ieq_bytes(const char* a, const char* b, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i)
        if (ascii_lower(static_cast<unsigned char>(a[i])) != ascii_lower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}
inline bool ieq(const std::string& a, const char* b) {
    const std::size_t n = std::char_traits<char>::length(b);
    return a.size() == n && ieq_bytes(a.data(), b, n);
}

// The response head is written with plain copies into a buffer whose size is a known upper bound (see conn::send):
// a literal is a copy of a constant length, with no strlen and no capacity check per piece.
template <std::size_t N>
inline char* put(char* p, const char (&lit)[N]) {
    std::memcpy(p, lit, N - 1);
    return p + (N - 1);
}
inline char* put(char* p, const std::string& s) {
    std::memcpy(p, s.data(), s.size());
    return p + s.size();
}
inline char* put(char* p, const char* s, std::size_t n) {
    std::memcpy(p, s, n);
    return p + n;
}
inline char* put_uint(char* p, unsigned long long v) {
    char buf[24];
    char* q = buf + sizeof buf;
    do { *--q = static_cast<char>('0' + v % 10); v /= 10; } while (v);
    return put(p, q, static_cast<std::size_t>(buf + sizeof buf - q));
}

// The headers the engine writes itself, found by length first (a user header of another length costs one compare).
bool engine_owned(const std::string& name) {
    switch (name.size()) {
        case 4: return ieq(name, "Date");
        case 10: return ieq(name, "Connection");
        case 14: return ieq(name, "Content-Length");
        case 17: return ieq(name, "Transfer-Encoding");
        default: return false;
    }
}

// "Sat, 10 Oct 2026 12:00:00 GMT"; locale independent; cached per second. The cache is per thread: with several I/O
// threads (io_threads) a shared one is a data race, and two first answers at once could corrupt the string.
const std::string& http_date() {
    static const char* days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    static thread_local std::time_t cached = 0;
    static thread_local std::string text;
    const std::time_t now = std::time(nullptr);
    if (now != cached || text.empty()) {
        std::tm tm{};
#ifdef _WIN32
        gmtime_s(&tm, &now);
#else
        gmtime_r(&now, &tm);
#endif
        char buf[48];
        std::snprintf(buf, sizeof buf, "%s, %02d %s %04d %02d:%02d:%02d GMT", days[tm.tm_wday], tm.tm_mday,
                      months[tm.tm_mon], tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
        text = buf;
        cached = now;
    }
    return text;
}

// The engine whose loop this thread is running (null on every other thread). An answer produced on that very
// thread (route_io, an inline handler) is sent at once instead of going through the poster. Only compared,
// never dereferenced, so it cannot touch an engine that was destroyed in the meantime.
thread_local const void* t_loop_engine = nullptr;

// Answers may come from any thread; this lets them post to the loop without touching a loop that
// was destroyed in the meantime (io becomes null in ~impl).
struct poster {
    std::mutex mu;
    asio::io_context* io = nullptr;
    std::vector<std::function<void()>> pending;  // answers waiting for the I/O thread
    // ponytail: answers are batched. Only the push that finds `pending` empty posts a drain task, so a
    // burst of answers costs one asio post (one allocation, one reactor wake) instead of one each.
    void post(std::function<void()> fn) {
        std::lock_guard<std::mutex> lk(mu);
        if (!io) return;
        const bool first = pending.empty();
        pending.push_back(std::move(fn));
        if (first) asio::post(*io, [this] { drain(); });
    }
    void drain() {
        std::vector<std::function<void()>> batch;
        {
            std::lock_guard<std::mutex> lk(mu);
            batch.swap(pending);
        }
        for (auto& f : batch) f();
    }
};

} // namespace

struct async_server::impl {
    std::atomic<int> read_to, write_to, ka_to;
    std::atomic<int> head_to{10};          // seconds for a whole request head to arrive (slowloris), 0 = no limit
    std::atomic<int> body_to{120};         // seconds for a whole request body to arrive after its head, 0 = no limit
    std::atomic<std::size_t> ka_max, max_body, max_form_body;
    std::atomic<std::size_t> max_conn{0};  // 0 = no limit
    request_fn on_request;
    blocking_fn run_blocking;

    // ponytail: no locking in the reactor (ADR-0033). Every socket and timer is used on the loop thread only; other threads
    // go through `poster`. The scheduler keeps its lock, so posting from any thread stays safe. Upgrade path: none needed.
    asio::io_context io{ASIO_CONCURRENCY_HINT_UNSAFE_IO};
    tcp::acceptor acceptor{io};
    asio::steady_timer backoff{io};
    std::shared_ptr<poster> poster_ = std::make_shared<poster>();
    std::unordered_set<std::shared_ptr<asio::steady_timer>> timers; // loop thread only
    bool closing = false;                                           // loop thread only
    bool draining = false;                                          // loop thread only: a graceful stop is in progress
    std::shared_ptr<const tls_context> tls_ctx;                     // set before run(); null = plain HTTP
    bool failed = false;

    std::mutex mu; // lifecycle flags
    bool bound = false, running = false, stop_requested = false;
    bool reuse_port = false;

    struct conn;
    std::unordered_set<std::shared_ptr<conn>> conns; // loop thread only
    // Balancing between engines on one port (see balance_with): `load` counts open connections plus the ones already promised to this
    // engine (a burst of accepts must not all pick the engine that looks empty); `peers` is set before the loops run and never changes.
    std::atomic<std::size_t> load{0};
    std::vector<impl*> peers;

    impl(options o, request_fn r, blocking_fn b)
        : read_to(o.read_timeout_sec), write_to(o.write_timeout_sec), ka_to(o.keep_alive_timeout_sec),
          ka_max(o.keep_alive_max == 0 ? no_limit : o.keep_alive_max), max_body(o.max_body), max_form_body(o.max_form_body),
          on_request(std::move(r)), run_blocking(std::move(b)) {
        poster_->io = &io;
    }
    ~impl() {
        std::vector<std::function<void()>> dropped;
        {
            std::lock_guard<std::mutex> lk(poster_->mu);
            poster_->io = nullptr;
            dropped.swap(poster_->pending);
        }
    }

    void begin_close();
    void begin_drain(std::chrono::milliseconds grace);
    void accept_next();
    void adopt(tcp::socket s);        // loop thread: the connection becomes this engine's (or is refused over the limit)
    impl* pick_engine();              // any thread: the engine with the fewest connections, this one on a tie; counts the promise
};

// One client connection. Lives on the loop thread; answers and body pieces hop back onto it.
struct async_server::impl::conn : std::enable_shared_from_this<conn> {
    impl& srv;
    tcp::socket sock;
    asio::steady_timer timer;
    llhttp_t parser;
    llhttp_settings_t settings;

    // ponytail: not zero-filled. A zeroed 16 KiB per connection cost a memset (and its cache misses) on every new connection and made every idle
    // connection touch all four pages; recv() writes only the bytes it gets. Upgrade path: a smaller first buffer that grows (ADR-0036).
    static constexpr std::size_t rbuf_size = 16384;
    std::unique_ptr<char[]> rbuf{new char[rbuf_size]};
    std::string leftover;     // bytes of a pipelined next request, parsed after this one is answered
    std::string wbuf;         // what is being written
    http_request req;         // being assembled
    bool last_was_value = true;
    bool headers_done = false;
    std::size_t header_bytes = 0;
    int reject = 0;           // set by a parser callback that wants the request refused with this status
    bool got_bytes = false;   // part of a request has arrived (read timeout instead of idle timeout)
    std::chrono::steady_clock::time_point head_start; // when the first byte of this request arrived
    std::chrono::steady_clock::time_point body_start; // when the head of this request was complete
    std::size_t body_limit = 0; // the body size this request may have (0 = none), set when its head is complete
    bool req_keep = false;    // the client allows keep-alive
    bool req_head = false;
    int req_minor = 1;
    std::string log_what;     // "METHOD target" of the request being answered, kept only when the info level is on
    std::size_t remaining;    // requests this connection may still serve, counting the current one

    // ---- TLS (null `tls`: plain TCP; every path below checks it once) ----
    // The loop thread only. The session is a memory BIO: ciphertext goes in (feed), ciphertext and alerts come out (take_output).
    std::unique_ptr<tls_session> tls;
    bool hs_done = false;
    std::string plain_in;                 // decrypted bytes not yet handed to a reader
    std::unique_ptr<char[]> cbuf;         // ciphertext read buffer, made on first use
    struct net_item { std::string data; std::function<void(std::error_code)> done; };
    std::deque<net_item> net_q;           // ciphertext waiting for the socket, in order
    std::string net_wbuf;                 // what is being written
    bool net_writing = false;

    std::atomic<bool> closed{false};
    std::uint64_t armed = 0;          // generation of the scheduled timer wait; older waits are ignored
    std::chrono::steady_clock::time_point deadline{}, wake{};  // when the connection times out, and when the timer wakes
    bool has_deadline = false, timer_on = false;
    bool answering = false;   // a request was handed out and its answer has not been written yet

    struct stream_state {
        std::function<bool(std::string&)> next;
        std::function<void(std::function<void(std::string, bool, bool)>)> next_async; // instead of `next`: see wire_response
        long long length = -1;
        long long sent = 0;
        bool chunked = false;
        bool keep = false;
        // One piece is read ahead (ADR-0114): while a piece is written, the next one is already being read on a pool thread. A piece
        // that arrives before the write of the previous one is done waits here; there is never more than this one.
        struct piece_result {
            std::string data;
            bool more = false;
            bool failed = false;
        };
        std::optional<piece_result> ahead;
        bool writing = false; // a piece is on its way to the socket
    };
    std::shared_ptr<stream_state> stream;
#if HTTPP_HAS_SENDFILE
    // A file body that goes out with sendfile(2) (ADR-0116): the kernel copies from the file to the socket, nothing is read into the process.
    struct file_state {
        std::shared_ptr<void> owner; // keeps the descriptor (a HANDLE on Windows) open
        long long handle = -1;
        long long off = 0;
        long long left = 0;
        bool keep = false;
#if defined(_WIN32)
        // Windows only: if TransmitFile refuses before one byte of the body is out (a handle it does not like), the same bytes go by the piece
        // reader instead of the connection being dropped.
        std::function<bool(std::string&)> fallback;
        long long total = 0;
        bool sent_any = false;
#endif
    };
    std::optional<file_state> file_tx;
#endif
    // Holds the answer's after_send job. Dropping it (the answer is written, or the connection closed) hands the job to
    // the pool, so the job runs exactly once whichever way the answer ends.
    std::shared_ptr<void> sent_guard;

    conn(impl& s, tcp::socket sk) : srv(s), sock(std::move(sk)), timer(s.io), remaining(s.ka_max.load()) {
        llhttp_settings_init(&settings);
        settings.on_url = [](llhttp_t* p, const char* at, std::size_t n) -> int {
            auto* c = static_cast<conn*>(p->data);
            c->req.target.append(at, n);
            if (c->req.target.size() > max_uri) { c->reject = 414; return HPE_USER; }
            return 0;
        };
        settings.on_header_field = [](llhttp_t* p, const char* at, std::size_t n) -> int {
            auto* c = static_cast<conn*>(p->data);
            if (c->last_was_value) c->req.headers.emplace_back();
            c->last_was_value = false;
            c->header_bytes += n + 4;
            auto& name = c->req.headers.back().first;
            name.append(at, n);
            if (name.size() > max_header_line || c->header_bytes > max_header_total) { c->reject = 431; return HPE_USER; }
            return 0;
        };
        settings.on_header_value = [](llhttp_t* p, const char* at, std::size_t n) -> int {
            auto* c = static_cast<conn*>(p->data);
            c->last_was_value = true;
            c->header_bytes += n;
            auto& value = c->req.headers.back().second;
            value.append(at, n);
            if (value.size() > max_header_line || c->header_bytes > max_header_total) { c->reject = 431; return HPE_USER; }
            return 0;
        };
        settings.on_headers_complete = [](llhttp_t* p) -> int {
            auto* c = static_cast<conn*>(p->data);
            c->headers_done = true;
            c->body_start = std::chrono::steady_clock::now();
            c->req.method = llhttp_method_name(static_cast<llhttp_method_t>(p->method));
            c->req.version_minor = p->http_minor;
            c->req_minor = p->http_minor;
            c->req_head = std::string_view(c->req.method) == "HEAD";
            c->req_keep = llhttp_should_keep_alive(p) != 0;
            // One pass over the headers: the body type (a urlencoded form has the smaller limit) and the Host header, which HTTP/1.1
            // requires exactly once (RFC 9112 section 3.2): none, or two that may differ, is how a proxy and this server end up with
            // different ideas of the target host, so it is refused.
            std::size_t limit = c->srv.max_body.load();
            const std::size_t form_limit = c->srv.max_form_body.load();
            std::size_t hosts = 0;
            bool form = false;
            for (const auto& h : c->req.headers) {
                if (ieq(h.first, "Host")) ++hosts;
                else if (ieq(h.first, "Content-Type") && h.second.size() >= 33 && ieq_bytes(h.second.data(), "application/x-www-form-urlencoded", 33)) form = true;
            }
            if (p->http_minor >= 1 && hosts != 1) { c->reject = 400; return HPE_USER; }
            if (form && form_limit && (!limit || form_limit < limit)) limit = form_limit;
            c->body_limit = limit;
            if (limit && p->content_length > limit && !(p->flags & F_CHUNKED)) { c->reject = 413; return HPE_USER; }
            if (p->http_minor >= 1) {
                for (const auto& h : c->req.headers) {
                    if (ieq(h.first, "Expect") && ieq(h.second, "100-continue")) {
                        // ponytail: 25 bytes into an empty send buffer, so a blocking write cannot stall.
                        // Upgrade: make it an async write if this ever shows up in a profile.
                        static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                        if (c->tls) {
                            c->tls->write(std::string(cont, sizeof cont - 1));
                            c->net_send(c->tls->take_output(), nullptr);
                        } else {
                            std::error_code ec;
                            asio::write(c->sock, asio::buffer(cont, sizeof cont - 1), ec);
                        }
                    }
                }
            }
            return 0;
        };
        settings.on_body = [](llhttp_t* p, const char* at, std::size_t n) -> int {
            auto* c = static_cast<conn*>(p->data);
            const std::size_t limit = c->body_limit;
            if (limit && c->req.body.size() + n > limit) { c->reject = 413; return HPE_USER; }
            c->req.body.append(at, n);
            return 0;
        };
        settings.on_message_complete = [](llhttp_t*) -> int { return HPE_PAUSED; }; // one request at a time
        llhttp_init(&parser, HTTP_REQUEST, &settings);
        parser.data = this;
    }

    // ---- tunnel mode (after a 101, see tunnel in async_server.hpp) ----
    struct tio_impl final : tunnel_io {
        conn& c;
        explicit tio_impl(conn& cc) : c(cc) {}
        void write(std::string data) override { c.t_write(std::move(data)); }
        std::size_t queued() const override { return c.tq_bytes; }
        void pause_reading(bool pause) override { c.t_pause(pause); }
        void close() override { c.close(); }
        void close_after_flush() override { c.t_flush_close(); }
        void set_idle(int seconds) override { c.t_set_idle(seconds); }
        void set_deadline(std::chrono::milliseconds after) override { c.t_set_deadline(after); }
    };
    tio_impl tio{*this};
    std::shared_ptr<tunnel> tun;
    std::deque<std::string> tq;      // handed to write(), not yet given to the socket
    std::size_t tq_bytes = 0;        // queued plus in flight (not counting the 101 head)
    std::size_t head_bytes = 0;      // the 101 head, until it is written
    bool twriting = false, treading = false, tpaused = false, tflush = false;
    int idle_sec = 0;
    std::unique_ptr<asio::steady_timer> idle_timer, deadline_timer;
    std::uint64_t idle_gen = 0, deadline_gen = 0;

    void start_tunnel(wire_response r) {
        std::string head = "HTTP/1.1 101 Switching Protocols\r\n";
        for (const auto& h : r.headers) {
            if (h.first.find_first_of("\r\n:") != std::string::npos || h.second.find_first_of("\r\n") != std::string::npos) {
                HTTPP_LIB_LOG(warning) << "an upgrade answer with a malformed header: dropping the connection";
                return close();
            }
            head += h.first + ": " + h.second + "\r\n";
        }
        head += "\r\n";
        if (!log_what.empty()) {
            HTTPP_LIB_LOG(info) << log_what << " 101";
            log_what.clear();
        }
        tun = std::move(r.upgrade);
        // The head goes first in the queue, and the tunnel opens right away: whatever on_open sends follows the head in the same write,
        // and a client that has seen the 101 knows on_open has run. The head is not part of what the tunnel counts (tq_bytes).
        head_bytes = head.size();
        tq.push_back(std::move(head));
        tunnel_begin();
    }

    void tunnel_begin() {
        if (closed || !tun) return;
        auto t = tun;
        std::weak_ptr<conn> weak = shared_from_this();
        auto post = srv.poster_;
        t->on_open(tio, [weak, post](std::function<void(tunnel_io&)> fn) {
            post->post([weak, fn = std::move(fn)]() mutable {
                if (auto c = weak.lock()) if (!c->closed && c->tun) fn(c->tio);
            });
        });
        if (closed) return;
        // A drain that began while the upgrade answer was still on its way to this loop did not see this connection as a tunnel:
        // tell the tunnel now, or it would stay open until the grace period cuts it (ADR-0026).
        if (srv.draining) {
            t->on_drain(tio);
            if (closed) return;
        }
        t_write_next();  // starts the write of the head (and of what on_open queued) if on_open did not already
        if (!leftover.empty()) {
            std::string d = std::move(leftover);
            leftover.clear();
            t->on_bytes(tio, d.data(), d.size());
            if (closed) return;
        }
        t_read();
    }

    void t_read() {
        if (closed || !tun || treading || (tpaused && !tflush)) return;
        treading = true;
        io_read([self = shared_from_this()](std::error_code ec, std::size_t n) {
            self->treading = false;
            if (self->closed) return;
            if (ec) return self->close();
            if (self->tflush) return self->t_read();  // closing: whatever the peer still sends is thrown away
            self->t_idle_restart();
            auto t = self->tun;                        // the connection may close inside the callback
            t->on_bytes(self->tio, self->rbuf.get(), n);
            self->t_read();
        });
    }

    void t_pause(bool pause) {
        tpaused = pause;
        if (!pause) t_read();
    }

    void t_write(std::string data) {
        if (closed || tflush || data.empty()) return;
        tq_bytes += data.size();
        tq.push_back(std::move(data));
        if (!twriting) t_write_next();
    }

    void t_write_next() {
        if (closed || twriting || tq.empty()) return;
        if (tq.size() > 1) {  // one write for everything that is waiting
            std::string all;
            for (auto& piece : tq) all += piece;
            tq.clear();
            tq.push_back(std::move(all));
        }
        wbuf = std::move(tq.front());
        tq.pop_front();
        twriting = true;
        arm(srv.write_to.load());
        io_write(wbuf, [self = shared_from_this()](std::error_code ec, std::size_t n) {
            self->twriting = false;
            if (self->closed) return;
            if (ec) return self->close();
            self->disarm();
            const std::size_t head = std::min(n, self->head_bytes);  // the head rides in the first write and is not the tunnel's
            self->head_bytes -= head;
            n -= head;
            self->tq_bytes -= n;
            if (auto t = self->tun; t && !self->tflush && n > 0) t->on_written(self->tio, n);
            if (self->closed) return;
            if (!self->tq.empty()) return self->t_write_next();
            if (self->tflush) self->t_finish_flush();
        });
    }

    void t_flush_close() {
        if (closed || tflush) return;
        tflush = true;
        if (!twriting && tq.empty()) t_finish_flush();
    }

    void t_finish_flush() {
        std::error_code ec;
        sock.shutdown(tcp::socket::shutdown_send, ec);
        arm(linger_seconds);
        if (!treading) t_read();  // keeps reading and discarding until the peer is done or the timer fires
    }

    void t_set_idle(int seconds) {
        idle_sec = seconds;
        t_idle_restart();
    }
    void t_idle_restart() {
        if (idle_sec <= 0) {
            if (idle_timer) { ++idle_gen; idle_timer->cancel(); }
            return;
        }
        if (!idle_timer) idle_timer = std::make_unique<asio::steady_timer>(srv.io);
        const std::uint64_t gen = ++idle_gen;
        idle_timer->expires_after(std::chrono::seconds(idle_sec));
        idle_timer->async_wait([self = shared_from_this(), gen](std::error_code ec) {
            if (ec || gen != self->idle_gen || self->closed || self->tflush) return;
            self->t_idle_restart();            // a new interval starts now; on_idle may end the connection
            if (auto t = self->tun) t->on_idle(self->tio);
        });
    }

    void t_set_deadline(std::chrono::milliseconds after) {
        if (!deadline_timer) {
            if (after.count() <= 0) return;
            deadline_timer = std::make_unique<asio::steady_timer>(srv.io);
        }
        const std::uint64_t gen = ++deadline_gen;
        if (after.count() <= 0) { deadline_timer->cancel(); return; }
        deadline_timer->expires_after(after);
        deadline_timer->async_wait([self = shared_from_this(), gen](std::error_code ec) {
            if (!ec && gen == self->deadline_gen) self->close();
        });
    }

    // ---- timers ----
    // ponytail: one deadline per connection and a timer that is armed lazily. arm/disarm only write the deadline (a clock read), so
    // the answer path of a keep-alive request touches no timer queue. The timer is (re)scheduled only when there is none or the
    // new deadline is earlier than the one it waits for; when it wakes early it just waits again for the current deadline.
    // Upgrade path: a timing wheel shared by all connections of the engine.
    using clock = std::chrono::steady_clock;
    void set_deadline(clock::time_point t) {
        deadline = t;
        has_deadline = true;
        if (!timer_on || t < wake) schedule(t);
    }
    void schedule(clock::time_point t) {
        const std::uint64_t gen = ++armed;
        timer_on = true;
        wake = t;
        timer.expires_at(t);
        timer.async_wait([self = shared_from_this(), gen](std::error_code ec) {
            if (ec || gen != self->armed || self->closed) return;
            self->timer_on = false;
            if (!self->has_deadline) return;
            if (clock::now() >= self->deadline) return self->close();
            self->schedule(self->deadline);
        });
    }
    void arm(int seconds) {
        if (seconds <= 0) return disarm();
        set_deadline(clock::now() + std::chrono::seconds(seconds));
    }
    void arm_ms(long long ms) { set_deadline(clock::now() + std::chrono::milliseconds(ms)); }
    void disarm() { has_deadline = false; }

    void close() {
        if (closed.exchange(true)) return;
        HTTPP_LIB_LOG(trace) << "connection closed";
        auto self = shared_from_this();
        ++armed;
        std::error_code ec;
        timer.cancel();
        tls_goodbye();
        sock.close(ec);
        stream.reset(); // releases a body generator whose client went away
#if HTTPP_HAS_SENDFILE
        file_tx.reset(); // and the file of a body that was being sent
#endif
        sent_guard.reset();
        if (idle_timer) idle_timer->cancel();
        if (deadline_timer) deadline_timer->cancel();
        if (srv.conns.erase(self)) srv.load.fetch_sub(1, std::memory_order_relaxed);
        if (tun) {
            auto t = std::move(tun);
            tq.clear();
            t->on_close();
        }
        if (srv.draining && !srv.closing && srv.conns.empty()) srv.begin_close(); // the last one left: the drain is over
    }

    // Waiting for the first byte of a request (nothing half read, nothing being answered), and not a tunnel.
    bool idle() const { return !answering && !got_bytes && !tun; }


    // ---- transport: every read and write of the connection goes through these two ----
    // io_read delivers PLAINTEXT into rbuf and calls h(ec, n); io_write writes `data` (plaintext) and calls h(ec, bytes of data written).
    template <class H> void io_read(H&& h) {
        if (!tls) { sock.async_read_some(asio::buffer(rbuf.get(), rbuf_size), std::forward<H>(h)); return; }
        tls_read(std::function<void(std::error_code, std::size_t)>(std::forward<H>(h)));
    }
    template <class H> void io_write(const std::string& data, H&& h) {
        if (!tls) { asio::async_write(sock, asio::buffer(data), std::forward<H>(h)); return; }
        tls_write(data, std::function<void(std::error_code, std::size_t)>(std::forward<H>(h)));
    }

    void tls_deliver(const std::function<void(std::error_code, std::size_t)>& h) {
        const std::size_t n = std::min(plain_in.size(), rbuf_size);
        std::memcpy(rbuf.get(), plain_in.data(), n);
        plain_in.erase(0, n);
        h({}, n);
    }
    void tls_flush() {
        std::string out = tls->take_output();
        if (!out.empty()) net_send(std::move(out), nullptr);
    }
    void tls_read(std::function<void(std::error_code, std::size_t)> h) {
        if (!plain_in.empty()) { // left over from the last record: hand it out from the loop, not from inside this call
            asio::post(srv.io, [self = shared_from_this(), h = std::move(h)] { if (!self->closed) self->tls_deliver(h); });
            return;
        }
        tls_pump(std::move(h));
    }
    // Runs the handshake and the decryption as far as the ciphertext we have goes; reads more from the socket when it runs out.
    void tls_pump(std::function<void(std::error_code, std::size_t)> h) {
        for (;;) {
            if (!hs_done) {
                const auto r = tls->handshake();
                tls_flush();
                if (r == tls_session::result::failed) {
                    HTTPP_LIB_LOG(debug) << tls->error();
                    return h(asio::error::connection_aborted, 0);
                }
                if (r == tls_session::result::ok) { hs_done = true; continue; }
                break;
            }
            const auto r = tls->read(plain_in);
            tls_flush();
            if (r == tls_session::result::ok) return tls_deliver(h);
            if (r == tls_session::result::closed) return h(asio::error::eof, 0);
            if (r == tls_session::result::failed) {
                HTTPP_LIB_LOG(debug) << tls->error();
                return h(asio::error::connection_aborted, 0);
            }
            break;
        }
        if (!cbuf) cbuf.reset(new char[rbuf_size]);
        sock.async_read_some(asio::buffer(cbuf.get(), rbuf_size),
                             [self = shared_from_this(), h = std::move(h)](std::error_code ec, std::size_t n) mutable {
                                 if (self->closed) return;
                                 if (ec) return h(ec, 0);
                                 self->tls->feed(self->cbuf.get(), n);
                                 self->tls_pump(std::move(h));
                             });
    }
    void tls_write(const std::string& data, std::function<void(std::error_code, std::size_t)> h) {
        if (tls->write(data) == tls_session::result::failed) {
            HTTPP_LIB_LOG(debug) << tls->error();
            asio::post(srv.io, [self = shared_from_this(), h = std::move(h)] { if (!self->closed) h(asio::error::connection_aborted, 0); });
            return;
        }
        const std::size_t n = data.size();
        net_send(tls->take_output(), [h = std::move(h), n](std::error_code ec) { h(ec, ec ? 0 : n); });
    }
    // One socket write at a time, in the order asked: handshake bytes, alerts and application data share the wire.
    void net_send(std::string data, std::function<void(std::error_code)> done) {
        net_q.push_back({std::move(data), std::move(done)});
        if (!net_writing) net_next();
    }
    void net_next() {
        if (closed || net_q.empty()) { net_writing = false; return; }
        net_writing = true;
        net_wbuf = std::move(net_q.front().data);
        auto done = std::move(net_q.front().done);
        net_q.pop_front();
        asio::async_write(sock, asio::buffer(net_wbuf), [self = shared_from_this(), done = std::move(done)](std::error_code ec, std::size_t) {
            if (self->closed) return;
            if (ec) { if (done) done(ec); else self->close(); return; }
            if (done) done({}); // may queue the next write; this one is over
            self->net_next();
        });
    }
    // Best effort, at the end of a connection: tell the peer the stream is over (so it can tell a close from a cut).
    void tls_goodbye() {
        if (!tls || !hs_done) return;
        tls->close_notify();
        const std::string out = tls->take_output();
        if (out.empty()) return;
        std::error_code ignore;
        sock.non_blocking(true, ignore);
        sock.send(asio::buffer(out), 0, ignore);
    }

    // ---- reading ----
    std::string peer;         // text of the other end's address, read once when the connection starts
    void start() {
        std::error_code pec;
        sock.non_blocking(true, pec); // the inline send in write() must never wait; asio's own operations are fine with it
        inline_send_ok = !pec;        // when the switch failed, write() never sends inline: a blocking send would stall the whole loop
        const auto ep = sock.remote_endpoint(pec);
        if (!pec) {
            auto a = ep.address();
            if (a.is_v6() && a.to_v6().is_v4_mapped()) a = asio::ip::make_address_v4(asio::ip::v4_mapped, a.to_v6());
            peer = a.to_string();
        }
        next_request();
    }

    void next_request() {
        if (closed) return;
        req = http_request{};
        req.secure = tls != nullptr;
        req.peer = peer;
        last_was_value = true;
        headers_done = false;
        header_bytes = 0;
        reject = 0;
        answering = false;
        llhttp_reset(&parser);
        if (!leftover.empty()) {
            std::string d = std::move(leftover);
            leftover.clear();
            got_bytes = true;
            head_start = std::chrono::steady_clock::now();
            feed(d.data(), d.size());
        } else {
            got_bytes = false;
            read();
        }
    }

    void read() {
        const int per_read = got_bytes ? srv.read_to.load() : srv.ka_to.load();
        // A client that sends a byte now and then keeps every single read alive: the whole head and
        // the whole body each have one deadline too (slowloris).
        const bool in_head = !headers_done;
        const int total = in_head ? srv.head_to.load() : srv.body_to.load();
        if (got_bytes && total > 0) {
            const auto since = in_head ? head_start : body_start;
            const long long left = total * 1000LL - std::chrono::duration_cast<std::chrono::milliseconds>(
                                                        std::chrono::steady_clock::now() - since).count();
            if (left <= 0) {
                HTTPP_LIB_LOG(debug) << "request " << (in_head ? "head" : "body") << " took longer than " << total
                                 << " s: closing";
                return close();
            }
            arm_ms(per_read > 0 ? std::min<long long>(left, per_read * 1000LL) : left);
        } else {
            arm(per_read);
        }
        io_read([self = shared_from_this()](std::error_code ec, std::size_t n) {
            if (self->closed) return;
            if (ec) return self->close(); // peer closed, or timeout/shutdown cancelled the read
            if (!self->got_bytes) self->head_start = std::chrono::steady_clock::now();
            self->got_bytes = true;
            self->feed(self->rbuf.get(), n);
        });
    }

    void feed(const char* data, std::size_t n) {
        const llhttp_errno_t err = llhttp_execute(&parser, data, n);
        if (closed) return;
        switch (err) {
            case HPE_OK:
                return read(); // need more bytes
            case HPE_PAUSED:
            case HPE_PAUSED_UPGRADE: {
                const char* pos = llhttp_get_error_pos(&parser);
                if (pos && pos >= data && pos <= data + n) leftover.assign(pos, static_cast<std::size_t>(data + n - pos));
                if (err == HPE_PAUSED_UPGRADE) llhttp_resume_after_upgrade(&parser);
                else llhttp_resume(&parser);
                return request_complete();
            }
            default:
                return refuse(reject ? reject : 400);
        }
    }

    void request_complete() {
        disarm();
        answering = true;
        if (detail::lib_logger().enabled(logging::level::info)) log_what = req.method + ' ' + req.target;  // req is moved below
        // ponytail: everything an answer needs lives in ONE shared object, so the answer function holds a single pointer (it fits
        // std::function's own storage: no second allocation) and copying it is one count, not three. Upgrade path: none needed.
        struct answer_state {
            std::weak_ptr<conn> weak;
            std::shared_ptr<poster> post;
            const void* engine;
            std::atomic<bool> once{false};
        };
        auto st = std::make_shared<answer_state>();
        st->weak = shared_from_this();
        st->post = srv.poster_;
        st->engine = &srv;
        answer_fn answer = [st = std::move(st)](wire_response&& r) {
            if (st->once.exchange(true)) return;
            // ponytail: on the loop thread nothing needs a hop: the write below is asynchronous and the read handler
            // touches nothing of the connection after on_request returns. Upgrade path: none needed.
            if (t_loop_engine == st->engine) {
                if (auto c = st->weak.lock()) c->send(std::move(r));
                return;
            }
            st->post->post([weak = st->weak, r = std::move(r)]() mutable {
                if (auto c = weak.lock()) c->send(std::move(r));
            });
        };
        if (!srv.on_request(std::move(req), std::move(answer))) close();
    }

    // The engine's own error answers (400, 413, 414, 431): always close afterwards.
    void refuse(int status) {
        HTTPP_LIB_LOG(debug) << "refusing a request with " << status << " " << reason(status);
        disarm();
        answering = true;
        if (detail::lib_logger().enabled(logging::level::info)) log_what = req.method + ' ' + req.target;
        wire_response r;
        r.status = status;
        r.close = true;
        r.headers.emplace_back("Content-Type", "text/plain");
        r.body = reason(status);
        send(std::move(r));
    }

    // ---- writing ----
    // The answers pipelined in one read are sent one after the other; with the inline send below that would nest one level per answer. At
    // most this many nest, then the send goes by the completion port as before.
    static constexpr int max_inline_sends = 4;
    int inline_sends = 0;
    bool inline_send_ok = false; // set in start(): true only when the socket is in non-blocking mode, so write_some can never wait

    // Keeps the nesting count right on every way out of the inline branch.
    struct inline_depth {
        int& depth;
        explicit inline_depth(int& d) : depth(d) { ++depth; }
        ~inline_depth() { --depth; }
        inline_depth(const inline_depth&) = delete;
        inline_depth& operator=(const inline_depth&) = delete;
    };

    enum class inline_result { sent_all, partly_sent, failed };

    // One send of wbuf on a plain socket, without waiting. On a partial send the sent part is dropped from wbuf, so what is left goes by the
    // completion port as usual. A full buffer (would_block) or a signal (interrupted) is not an error: nothing was sent, all of wbuf is left.
    inline_result send_inline() {
        std::error_code ec;
        const std::size_t n = sock.write_some(asio::buffer(wbuf), ec);
        if (!ec) {
            if (n == wbuf.size()) return inline_result::sent_all;
            wbuf.erase(0, n);
            return inline_result::partly_sent;
        }
        if (ec == asio::error::would_block || ec == asio::error::try_again || ec == asio::error::interrupted) return inline_result::partly_sent;
        return inline_result::failed;
    }

    void write(std::string data, std::function<void()> then) {
        wbuf = std::move(data);
        if (inline_send_ok && !tls && inline_sends < max_inline_sends) {
            // A plain socket and an answer that fits what the kernel takes right now (nearly always): send it here and go on. asio's async_write
            // would try the same send, then queue the completion, and the loop would poll the reactor once more before it runs it.
            switch (send_inline()) {
            case inline_result::sent_all: {
                const auto self = shared_from_this(); // then() may close the connection: it stays alive until the depth guard below is gone
                const inline_depth guard(inline_sends);
                then();
                return;
            }
            case inline_result::failed: return close();
            case inline_result::partly_sent: break;
            }
        }
        arm(srv.write_to.load());
        io_write(wbuf, [self = shared_from_this(), then = std::move(then)](std::error_code ec, std::size_t) {
            if (self->closed) return;
            if (ec) return self->close();
            self->disarm();
            then();
        });
    }

    void send(wire_response&& r) {
        if (closed || !answering) return;
        answering = false;
        if (r.status == 0) return close(); // convention: no answer at all (a handler that gave up)
        if (r.status == 101 && r.upgrade) return start_tunnel(std::move(r));
        if (r.after_send) sent_guard = make_sent_guard(std::move(r.after_send));
        if (!log_what.empty()) {  // the access log
            HTTPP_LIB_LOG(info) << log_what << ' ' << r.status;
            log_what.clear();
        }
        const bool bodyless = req_head || r.status < 200 || r.status == 204 || r.status == 304;
        bool keep = req_keep && remaining > 1 && !r.close && !srv.closing && !srv.draining;
        const bool streaming = static_cast<bool>(r.next) || static_cast<bool>(r.next_async);
        bool chunked = false;
        if (streaming && r.length < 0 && !bodyless) {
            if (req_minor >= 1) chunked = true;
            else keep = false; // HTTP/1.0 cannot do chunked: the end of the body is the end of the connection
        }

        // ponytail: the head is built with appends into one reserved string (no temporaries per header); the four headers
        // the engine owns are found by length first, so a normal header costs one size compare. Upgrade path: none needed.
        // Upper bound of what the engine writes itself: status line 22 + reason, Date 37, Transfer-Encoding 28, Content-Length 38,
        // Connection 24, closing CRLF 2 (151 in all, 256 is a margin), plus every user header with its ": " and CRLF.
        const char* const reason_text = reason(r.status);
        const std::size_t reason_len = std::char_traits<char>::length(reason_text);
        std::size_t head_max = 256 + reason_len;
        for (const auto& h : r.headers) head_max += h.first.size() + h.second.size() + 4;
        const bool with_body = !streaming && !bodyless;
        std::string out;
        out.reserve(head_max + (with_body ? r.body.size() : 0)); // the body is appended below without a second allocation
        out.resize(head_max);
        char* p = &out[0];
        p = put(p, "HTTP/1.1 ");
        p = put_uint(p, static_cast<unsigned long long>(r.status));
        p = put(p, " ");
        p = put(p, reason_text, reason_len);
        p = put(p, "\r\n");
        for (const auto& h : r.headers) {
            if (engine_owned(h.first)) continue;
            p = put(p, h.first);
            p = put(p, ": ");
            p = put(p, h.second);
            p = put(p, "\r\n");
        }
        p = put(p, "Date: ");
        p = put(p, http_date());
        p = put(p, "\r\n");
        if (!(r.status < 200 || r.status == 204 || r.status == 304)) { // a 304 has no body, so no length of its own either (RFC 9110 section 15.4.5)
            if (chunked) p = put(p, "Transfer-Encoding: chunked\r\n");
            else if (!streaming) { p = put(p, "Content-Length: "); p = put_uint(p, r.body.size()); p = put(p, "\r\n"); }
            else if (r.length >= 0) { p = put(p, "Content-Length: "); p = put_uint(p, static_cast<unsigned long long>(r.length)); p = put(p, "\r\n"); }
        }
        if (!keep) p = put(p, "Connection: close\r\n");
        else if (req_minor == 0) p = put(p, "Connection: keep-alive\r\n");
        p = put(p, "\r\n");
        out.resize(static_cast<std::size_t>(p - out.data())); // shrinks only: the capacity stays

        if (!streaming || bodyless) {
            if (!bodyless && !streaming) out += r.body;
            return write(std::move(out), [self = shared_from_this(), keep] { self->done(keep); });
        }
#if HTTPP_HAS_SENDFILE
        if (!tls && r.file.handle >= 0 && r.length > 0) { // a plain socket and a body: the kernel moves it (bodyless answers returned above)
            file_state fs;
            fs.owner = std::move(r.file.owner);
            fs.handle = r.file.handle;
            fs.off = r.file.offset;
            fs.left = r.length;
            fs.keep = keep;
#if defined(_WIN32)
            fs.fallback = std::move(r.next);
            fs.total = r.length;
#endif
            file_tx = std::move(fs);
            return write(std::move(out), [self = shared_from_this()] { self->file_pump(); });
        }
#endif
        stream = std::make_shared<stream_state>();
        stream->next = std::move(r.next);
        stream->next_async = std::move(r.next_async);
        stream->length = r.length;
        stream->chunked = chunked;
        stream->keep = keep;
        write(std::move(out), [self = shared_from_this()] { self->pump(); });
    }

#if HTTPP_HAS_SENDFILE && !defined(_WIN32)
    // The head is written: sends the file. sendfile takes what the socket buffer has room for; when it is full the loop waits for the socket
    // to become writable (with the write timeout, like any write) and goes on. A turn is limited, so one fast transfer does not keep the
    // other connections of this loop thread waiting.
    void file_pump() {
        if (closed || !file_tx) return;
        file_state& f = *file_tx;
        long long budget = 8ll << 20;
        while (f.left > 0) {
            if (budget <= 0) {
                asio::post(srv.io, [self = shared_from_this()] { self->file_pump(); });
                return;
            }
            const std::size_t want = static_cast<std::size_t>(std::min<long long>(f.left, 4ll << 20));
            const ssize_t n = send_file_some(sock.native_handle(), static_cast<int>(f.handle), f.off, want);
            if (n > 0) {
                f.off += n;
                f.left -= n;
                budget -= n;
                continue;
            }
            if (n == 0) { // the file is shorter than it was announced to be: it was changed meanwhile
                HTTPP_LIB_LOG(warning) << "a file body ended " << f.left << " bytes early: dropping the connection";
                return close();
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                arm(srv.write_to.load());
                sock.async_wait(tcp::socket::wait_write, [self = shared_from_this()](std::error_code ec) {
                    if (self->closed) return;
                    if (ec) return self->close();
                    self->disarm();
                    self->file_pump();
                });
                return;
            }
            return close(); // a reset, a broken pipe, a read error of the file
        }
        const bool keep = f.keep;
        file_tx.reset();
        done(keep);
    }
#endif

#if defined(_WIN32)
    // The head is written: sends the file with TransmitFile, 4 MiB at a time, each through the completion port (the write timeout covers one
    // such piece, like any write). The file offset goes in the OVERLAPPED. Nothing runs on this thread while the kernel sends.
    void file_pump() {
        if (closed || !file_tx) return;
        file_state& f = *file_tx;
        if (f.left <= 0) {
            const bool keep = f.keep;
            file_tx.reset();
            return done(keep);
        }
        const DWORD want = static_cast<DWORD>(std::min<long long>(f.left, 4ll << 20));
        asio::windows::overlapped_ptr ov(srv.io, [self = shared_from_this(), want](const std::error_code& ec, std::size_t sent) { self->file_sent(ec, sent, want); });
        OVERLAPPED* o = ov.get();
        o->Offset = static_cast<DWORD>(static_cast<unsigned long long>(f.off) & 0xFFFFFFFFu);
        o->OffsetHigh = static_cast<DWORD>(static_cast<unsigned long long>(f.off) >> 32);
        arm(srv.write_to.load());
        const BOOL ok = ::TransmitFile(sock.native_handle(), reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(f.handle)), want, 0, o, nullptr, 0);
        const DWORD err = ::GetLastError();
        if (!ok && err != ERROR_IO_PENDING) ov.complete(std::error_code(static_cast<int>(err), std::system_category()), 0); // the handler runs with the error
        else ov.release();                                                                                                 // the completion port calls the handler
    }

    void file_sent(const std::error_code& ec, std::size_t sent, DWORD want) {
        if (closed || !file_tx) return;
        disarm();
        file_state& f = *file_tx;
        if (ec) {
            if (!f.sent_any && f.fallback && ec != asio::error::operation_aborted) return file_fallback(ec);
            return close();
        }
        if (sent == 0) sent = want; // a completed TransmitFile reports all it was asked to send
        f.sent_any = true;
        f.off += static_cast<long long>(sent);
        f.left -= static_cast<long long>(sent);
        file_pump();
    }

    // TransmitFile refused before a byte of the body went out: the same bytes go by the piece reader.
    void file_fallback(const std::error_code& ec) {
        HTTPP_LIB_LOG(warning) << "TransmitFile failed (" << ec.message() << "): sending the file by pieces";
        file_state f = std::move(*file_tx);
        file_tx.reset();
        stream = std::make_shared<stream_state>();
        stream->next = std::move(f.fallback);
        stream->length = f.total;
        stream->chunked = false;
        stream->keep = f.keep;
        pump();
    }
#endif

    // The head is written: asks for the first piece. After that every piece asks for the next one itself (piece_ready).
    void pump() {
        if (stream && !closed) fetch(stream);
    }

    // Asks a pool thread for the next piece of a streamed body. Never two at once: the next ask comes only after the previous piece has
    // arrived (fetched), so the generator is still called one piece at a time and in order, just earlier than the write of the piece before.
    void fetch(const std::shared_ptr<stream_state>& st) {
        auto self = shared_from_this();
        auto post = srv.poster_;
        if (st->next_async) {
            // No thread waits for the piece: the producer calls back when it has one. The callback holds the stream weakly, so a connection
            // that closes meanwhile releases the producer (the destruction of next_async is its signal to stop) instead of the callback keeping it.
            // Weak, too, on the connection: a producer may keep this callback long after the server is gone (a slow upstream), and
            // a strong reference would make the connection die then, on the producer's thread, after the io_context it points into.
            std::weak_ptr<stream_state> weak = st;
            std::weak_ptr<conn> weak_self = self;
            st->next_async([weak_self, weak, post](std::string piece, bool more, bool failed) {
                post->post([weak_self, weak, piece = std::move(piece), more, failed]() mutable {
                    auto me = weak_self.lock();
                    auto live = weak.lock();
                    if (me && live) me->fetched(live, std::move(piece), more, failed);
                });
            });
            return;
        }
        const bool queued = srv.run_blocking([self, st, post] {
            std::string piece;
            bool more = false, failed = false;
            try {
                more = st->next(piece);
            } catch (...) {
                failed = true;
            }
            post->post([self, st, piece = std::move(piece), more, failed]() mutable {
                self->fetched(st, std::move(piece), more, failed);
            });
        });
        if (!queued) close();
    }

    // A piece has been read. It goes out now, unless the previous piece is still being written: then it waits (at most one does).
    void fetched(const std::shared_ptr<stream_state>& st, std::string piece, bool more, bool failed) {
        if (closed || stream != st) return;
        if (st->writing) {
            st->ahead = stream_state::piece_result{std::move(piece), more, failed};
            return;
        }
        piece_ready(st, std::move(piece), more, failed);
    }

    // A piece has been written: the one that was read meanwhile goes out. If it is not there yet, fetched() sends it when it comes.
    void piece_written(const std::shared_ptr<stream_state>& st) {
        if (closed || stream != st) return;
        st->writing = false;
        if (st->ahead) {
            stream_state::piece_result next = std::move(*st->ahead);
            st->ahead.reset();
            piece_ready(st, std::move(next.data), next.more, next.failed);
        }
    }

    void piece_ready(const std::shared_ptr<stream_state>& st, std::string piece, bool more, bool failed) {
        if (closed || stream != st) return;
        if (failed) {
            HTTPP_LIB_LOG(warning) << "a response body generator threw: dropping the connection";
            return close(); // never end a broken stream cleanly: the client must see it fail
        }
        st->sent += static_cast<long long>(piece.size());
        if (st->length >= 0 && (st->sent > st->length || (!more && st->sent != st->length))) {
            HTTPP_LIB_LOG(warning) << "a response body produced " << st->sent << " bytes but announced " << st->length << ": dropping the connection";
            return close();
        }
        std::string out;
        if (!piece.empty()) {
            if (st->chunked) {
                char hex[24];
                std::snprintf(hex, sizeof hex, "%zx\r\n", piece.size());
                out += hex;
                out += piece;
                out += "\r\n";
            } else {
                out = std::move(piece);
            }
        }
        if (!more) {
            if (st->chunked) out += "0\r\n\r\n";
            const bool keep = st->keep;
            stream.reset(); // the generator is released as soon as the body is complete
            if (out.empty()) return done(keep);
            return write(std::move(out), [self = shared_from_this(), keep] { self->done(keep); });
        }
        fetch(st); // the read of the next piece runs while this one is written
        if (closed || out.empty()) return;
        st->writing = true;
        write(std::move(out), [self = shared_from_this(), st] { self->piece_written(st); });
    }

    std::shared_ptr<void> make_sent_guard(std::function<void()> job) {
        // The deleter runs on the loop thread: it only enqueues, the job itself runs on a pool thread.
        return std::shared_ptr<void>(static_cast<void*>(this), [job = std::move(job), run = srv.run_blocking, post = srv.poster_](void*) {
            {
                std::lock_guard<std::mutex> lk(post->mu);
                if (!post->io) return; // the server is being destroyed: its pool may be gone, drop the job
            }
            run([job] {
                try {
                    job();
                } catch (...) {
                    HTTPP_LIB_LOG(warning) << "an after_send job threw: ignored";
                }
            });
        });
    }

    void done(bool keep) {
        sent_guard.reset();
        if (closed) return;
        if (!keep) return linger();
        --remaining;
        next_request();
    }

    // Closing right after a response can reset the connection and destroy the answer before the
    // client has read it (when request bytes are still in flight, as with a refused upload). So: stop
    // sending, read and discard whatever arrives until the peer is done (or a short limit), then close.
    void linger() {
        std::error_code ec;
        tls_goodbye();
        sock.shutdown(tcp::socket::shutdown_send, ec);
        arm(linger_seconds);
        drain();
    }
    void drain() {
        sock.async_read_some(asio::buffer(rbuf.get(), rbuf_size), [self = shared_from_this()](std::error_code ec, std::size_t) {
            if (self->closed) return;
            if (ec) return self->close();
            self->drain();
        });
    }
};

void async_server::impl::begin_close() {
    if (closing) return;
    closing = true;
    std::error_code ec;
    acceptor.close(ec);
    backoff.cancel();
    for (auto& t : timers) t->cancel();
    timers.clear();
    auto all = conns; // close() erases from the set
    for (auto& c : all) c->close();
}

void async_server::impl::begin_drain(std::chrono::milliseconds grace) {
    if (closing || draining) return;
    draining = true;
    std::error_code ec;
    acceptor.close(ec);
    backoff.cancel();
    auto all = conns; // close() erases from the set
    for (auto& c : all) {
        if (c->tun) {
            // A tunnel ends in its own way (WebSocket: close 1001 and wait for the peer's close). The grace timer below cuts the ones that do not.
            auto t = c->tun;  // the tunnel may close the connection inside the call
            t->on_drain(c->tio);
        } else if (c->idle()) {
            c->close();
        }
    }
    if (closing || conns.empty()) { begin_close(); return; }
    auto t = std::make_shared<asio::steady_timer>(io);
    timers.insert(t);
    t->expires_after(grace);
    t->async_wait([this, t](std::error_code e) {
        timers.erase(t);
        if (!e && !closing) begin_close(); // the grace period is over: cut what is left
    });
}

// A socket that was released from one engine's reactor on its way to another engine. If the other engine never takes it (it is shutting
// down) the descriptor is closed here instead of leaking.
struct parked_socket {
    tcp::socket::native_handle_type handle;
    asio::ip::tcp protocol;
    bool taken = false;
    parked_socket(tcp::socket::native_handle_type h, asio::ip::tcp p) : handle(h), protocol(p) {}
    ~parked_socket() {
        if (taken) return;
        asio::io_context scratch; // a throw-away context only to let asio close the descriptor the portable way
        std::error_code ignore;
        tcp::socket s(scratch);
        s.assign(protocol, handle, ignore);
    }
};

async_server::impl* async_server::impl::pick_engine() {
    impl* best = this;
    if (!peers.empty()) {
        std::size_t best_load = load.load(std::memory_order_relaxed);
        for (impl* p : peers) {
            const std::size_t l = p->load.load(std::memory_order_relaxed);
            if (l < best_load) { best = p; best_load = l; }
        }
    }
    best->load.fetch_add(1, std::memory_order_relaxed);
    return best;
}

void async_server::impl::adopt(tcp::socket s) {
    std::error_code ignore;
    const std::size_t cap = max_conn.load();
    if (closing || (cap && conns.size() >= cap)) {
        if (!closing && !tls_ctx) { // over the limit: a short 503 (not over TLS: it would be noise before a handshake), then hang up
            static const char busy[] = "HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
            s.send(asio::buffer(busy, sizeof busy - 1), 0, ignore); // best effort into an empty send buffer
            HTTPP_LIB_LOG(debug) << "connection refused: " << cap << " connections already open";
        }
        s.close(ignore);
        load.fetch_sub(1, std::memory_order_relaxed);
        return;
    }
    s.set_option(tcp::no_delay(true), ignore);
    auto c = std::make_shared<conn>(*this, std::move(s));
    conns.insert(c);
    if (tls_ctx) {
        c->tls = std::make_unique<tls_session>(tls_ctx);
        if (!c->tls->ok()) { c->close(); return; }
    }
    c->start();
}

void async_server::impl::accept_next() {
    acceptor.async_accept([this](std::error_code ec, tcp::socket s) {
        if (closing) return; // `s` closes itself
        if (!ec) {
            impl* target = pick_engine();
            if (target == this) {
                adopt(std::move(s));
            } else {
                // ponytail: one cross-thread hop per new connection (never per request): the descriptor leaves this reactor and is
                // registered in the target's. Upgrade path: none needed.
                std::error_code ignore;
                const auto protocol = s.local_endpoint(ignore).protocol();
                auto box = std::make_shared<parked_socket>(s.release(ignore), protocol);
                target->poster_->post([target, box] {
                    box->taken = true;
                    std::error_code e;
                    tcp::socket moved(target->io);
                    moved.assign(box->protocol, box->handle, e);
                    if (e) { target->load.fetch_sub(1, std::memory_order_relaxed); return; }
                    target->adopt(std::move(moved));
                });
            }
            accept_next();
            return;
        }
        if (ec == asio::error::operation_aborted) return;
        if (!acceptor.is_open()) { // the listener is gone: nothing left to accept on
            HTTPP_LIB_LOG(error) << "listener failed: " << ec.message();
            failed = true;
            begin_close();
            return;
        }
        // Transient (aborted handshake) or resource exhaustion (out of fds): pause briefly, keep accepting.
        const bool exhausted = ec == asio::error::no_descriptors || ec == asio::error::no_buffer_space ||
                               ec == asio::error::no_memory;
        if (exhausted) { HTTPP_LIB_LOG(warning) << "accept failed (" << ec.message() << "): out of resources, retrying"; } // braces: the macro ends in an else
        backoff.expires_after(std::chrono::milliseconds(exhausted ? 20 : 1));
        backoff.async_wait([this](std::error_code e) {
            if (!e && !closing) accept_next();
        });
    });
}

async_server::async_server(options opt, request_fn on_request, blocking_fn run_blocking)
    : impl_(std::make_unique<impl>(opt, std::move(on_request), std::move(run_blocking))) {}

async_server::~async_server() = default;

void async_server::tls(std::shared_ptr<const tls_context> ctx) { impl_->tls_ctx = std::move(ctx); }
void async_server::read_timeout(int seconds) { impl_->read_to = seconds; }
void async_server::write_timeout(int seconds) { impl_->write_to = seconds; }
void async_server::keep_alive_timeout(int seconds) { impl_->ka_to = seconds; }
void async_server::keep_alive_max(std::size_t requests) { impl_->ka_max = requests == 0 ? no_limit : requests; }
void async_server::max_body(std::size_t bytes) { impl_->max_body = bytes; }
void async_server::max_form_body(std::size_t bytes) { impl_->max_form_body = bytes; }
void async_server::header_timeout(int seconds) { impl_->head_to = seconds; }
void async_server::body_timeout(int seconds) { impl_->body_to = seconds; }
void async_server::max_connections(std::size_t n) { impl_->max_conn = n; }
void async_server::reuse_port(bool on) { impl_->reuse_port = on; }
void async_server::balance_with(const std::vector<async_server*>& engines) {
    impl_->peers.clear();
    if (engines.size() < 2) return;
    for (async_server* e : engines)
        if (e != this) impl_->peers.push_back(e->impl_.get());
}
std::size_t async_server::connections() const { return impl_->load.load(std::memory_order_relaxed); }

void async_server::after(std::chrono::milliseconds delay, std::function<void()> fn) {
    auto& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mu);
    if (!m.running) return;
    asio::post(m.io, [&m, delay, fn = std::move(fn)]() mutable {
        if (m.closing) return;
        auto timer = std::make_shared<asio::steady_timer>(m.io);
        m.timers.insert(timer);
        timer->expires_after(delay);
        timer->async_wait([&m, timer, fn = std::move(fn)](std::error_code ec) {
            m.timers.erase(timer);
            if (!ec) fn();
        });
    });
}

int async_server::bind(const std::string& host, int port) {
    auto& m = *impl_;
    std::error_code ec;

    auto address = asio::ip::make_address(host, ec);
    if (ec) { // not a literal address: resolve the name
        tcp::resolver resolver(m.io);
        auto results = resolver.resolve(host, "", ec);
        if (ec || results.empty()) return -1;
        address = results.begin()->endpoint().address();
    }
    const tcp::endpoint endpoint(address, static_cast<unsigned short>(port));

    if (m.acceptor.is_open()) m.acceptor.close(ec);
    m.acceptor.open(endpoint.protocol(), ec);
    if (ec) return -1;
#ifdef _WIN32
    // SO_REUSEADDR on Windows lets a second process take over a port that is already served; ask
    // for the opposite instead.
    const int one = 1;
    ::setsockopt(m.acceptor.native_handle(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&one),
                 sizeof(one));
#else
    // Fast restart after a stop (TIME_WAIT), but a second server cannot bind a port that is already listened on.
    m.acceptor.set_option(asio::socket_base::reuse_address(true), ec);
#endif
    if (m.reuse_port) {
        // Not SO_REUSEADDR: on Windows that would let anyone take over the port. Only Linux spreads
        // connections between the listeners fairly, so that is the one platform we claim.
#if defined(SO_REUSEPORT) && !defined(_WIN32)
        const int on = 1;
        if (::setsockopt(m.acceptor.native_handle(), SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) != 0) {
            m.acceptor.close(ec);
            return -1;
        }
#else
        m.acceptor.close(ec);
        return -1;
#endif
    }
    m.acceptor.bind(endpoint, ec);
    if (!ec) m.acceptor.listen(asio::socket_base::max_listen_connections, ec);
    if (ec) {
        std::error_code ignore;
        m.acceptor.close(ignore);
        return -1;
    }
    const auto bound_port = m.acceptor.local_endpoint(ec).port();
    if (ec) return -1;

    std::lock_guard<std::mutex> lock(m.mu);
    m.bound = true;
    m.stop_requested = false;
    return bound_port;
}

bool async_server::run() {
    auto& m = *impl_;
    bool stop_now = false;
    {
        std::lock_guard<std::mutex> lock(m.mu);
        if (!m.bound || m.running) return false;
        m.running = true;
        stop_now = m.stop_requested;
    }
    m.closing = false;
    m.draining = false;
    m.failed = false;
    m.io.restart();
    m.accept_next();
    if (stop_now) asio::post(m.io, [&m] { m.begin_close(); });

    t_loop_engine = &m;
    m.io.run(); // returns once the listener, timers and connections are all closed

    {
        std::lock_guard<std::mutex> lock(m.mu);
        m.running = false;
        m.bound = false;
    }
    // Run what was queued meanwhile (late answers); their connections are closed, so they do nothing.
    m.io.restart();
    m.io.poll();
    t_loop_engine = nullptr;
    return !m.failed;
}

void async_server::drain(std::chrono::milliseconds grace) {
    auto& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mu);
    if (!m.bound) return;
    if (!m.running) { m.stop_requested = true; return; }
    asio::post(m.io, [&m, grace] { m.begin_drain(grace); });
}

void async_server::stop() {
    auto& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mu);
    if (!m.bound) return;
    m.stop_requested = true;
    if (m.running) asio::post(m.io, [&m] { m.begin_close(); });
}

} // namespace httpp::detail
