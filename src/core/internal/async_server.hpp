#pragma once

// Internal, NOT installed. The HTTP/1.1 server engine behind httpp::server: Asio does all socket
// I/O on ONE thread (epoll on Linux, kqueue on macOS, IOCP on Windows) and llhttp parses requests.
// Accepting, reading, idle keep-alive connections, timeouts and writing never occupy a worker
// thread. Code that may block (route handlers, file/stream body providers) runs on a pool owned
// by the caller; the engine only ever asks the caller to run it.
//
// Like async_http.hpp this header includes neither Asio nor mbedtls.

#include "tls_session.hpp"
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace httpp::detail {

// After a 101 answer the connection stops being HTTP and becomes a byte stream owned by a `tunnel` (WebSocket is the first user,
// see websocket.hpp). The engine only moves bytes: it reads, queues and writes, applies the write timeout, and tells the tunnel when
// bytes arrived, were written, or nothing came for a while. Everything here runs on the loop thread of the connection.
struct tunnel_io {
    virtual ~tunnel_io() = default;
    virtual void write(std::string data) = 0;          // queued; written in order, one async write at a time
    virtual std::size_t queued() const = 0;            // bytes handed to write() and not yet written
    virtual void pause_reading(bool pause) = 0;        // stop (or resume) reading the socket; TCP pushes back on the peer
    virtual void close() = 0;                          // now; the queue is dropped
    virtual void close_after_flush() = 0;              // write the queue, half-close, drain the peer for a moment, close
    virtual void set_idle(int seconds) = 0;            // on_idle every time this long passes without a byte received; 0 = never
    virtual void set_deadline(std::chrono::milliseconds after) = 0; // hard close at that time; zero cancels
};
// Runs a function on the loop thread of the connection, with its tunnel_io. Thread-safe; does nothing once the connection is gone.
using tunnel_post_fn = std::function<void(std::function<void(tunnel_io&)>)>;

class tunnel {
public:
    virtual ~tunnel() = default;
    virtual void on_open(tunnel_io& io, tunnel_post_fn post) = 0; // before any byte is delivered
    virtual void on_bytes(tunnel_io& io, const char* data, std::size_t n) = 0;
    virtual void on_written(tunnel_io& io, std::size_t n) { (void)io; (void)n; } // n bytes of the queue went out
    virtual void on_idle(tunnel_io& io) { (void)io; }
    // The server started a graceful shutdown (async_server::drain). End the connection politely if the protocol has a way (WebSocket: a close
    // frame, then wait for the peer); the default closes at once. Whatever is still open when the grace period ends is cut by the engine.
    virtual void on_drain(tunnel_io& io) { io.close(); }
    virtual void on_close() = 0;                                   // exactly once, however the connection ends
};

struct http_request {
    std::string method;   // "GET", "POST", ...
    std::string target;   // raw request target: "/path?query" (not decoded)
    int version_minor = 1;
    std::vector<std::pair<std::string, std::string>> headers; // wire order
    std::string body;     // whole body, de-chunked
    bool secure = false;  // the connection is TLS
    std::string peer;     // address of the other end of the connection as text ("203.0.113.5", "2001:db8::1"), "" when unknown
};

// What the engine writes back. It adds Content-Length / Transfer-Encoding, Connection and Date.
struct wire_response {
    int status = 200;                       // 0 = send nothing and close the connection
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;                       // used when `next` is empty
    // Streaming body: `next` appends the next piece to its argument and returns true while there
    // is more (the piece may be empty); false means the body ended (the piece it appended on
    // that last call still counts). It runs on a pool thread, one call at a time. Throwing aborts
    // the response: the connection is dropped, never ended cleanly. `length` is the total size if
    // known (then Content-Length is sent), else -1 (chunked).
    std::function<bool(std::string&)> next;
    // Streaming body made without a thread waiting for it: instead of `next`. Called on the loop thread, one call at a time, and must not
    // block. It starts producing the next piece and calls `piece(data, more, failed)` once, from any thread, when it is ready (the same
    // meaning as `next`: `more` false ends the body, `failed` drops the connection). The function is destroyed when the response is over or
    // the connection is gone, which is the producer's signal to stop. Unlike `next` it is never used for a file, so `file` has no fallback.
    std::function<void(std::function<void(std::string piece, bool more, bool failed)> piece)> next_async;
    long long length = -1;
    // A file body that the engine may send without reading it: sendfile(2), ADR-0116. `handle` is an open file descriptor that `owner`
    // keeps open, `offset` is where the body starts in it, and `length` (above, >= 0) is how many bytes. The engine uses it only on Linux, macOS and Windows, on
    // a plain socket (not TLS), for a body that is not empty and not for HEAD. In every other case it ignores it and calls `next`, which
    // must produce the same bytes, so a caller sets both.
    struct file_range {
        std::shared_ptr<void> owner;
        long long handle = -1;
        long long offset = 0;
    } file;
    bool close = false;                     // end the connection after this response
    // Runs once on a pool thread after the response has been written, or when the connection ended while writing it.
    // Never called for status 0 or when the server is gone. Exceptions are logged and dropped.
    std::function<void()> after_send;
    // Whatever the caller wants released on the I/O thread once this answer has been handled there (or dropped).
    // The server keeps its per-request memory in it, so that memory is freed by the thread that allocated it
    // and not by the thread that answered (a free on another thread waits for the allocator's lock).
    std::shared_ptr<void> keep;
    // Status 101 only: `headers` are written as they are (the engine adds nothing, not even Date), then the connection belongs to this tunnel.
    std::shared_ptr<tunnel> upgrade;
};

class async_server {
public:
    struct options {
        int read_timeout_sec = 5;        // between reads while a request arrives
        int write_timeout_sec = 5;       // per write of a response
        int keep_alive_timeout_sec = 5;  // idle connection waiting for its next request
        std::size_t keep_alive_max = 1000; // requests one connection may serve (0 = no limit)
        std::size_t max_body = 100u * 1024 * 1024; // 0 = no limit
        std::size_t max_form_body = 1u * 1024 * 1024; // a body of type application/x-www-form-urlencoded; 0 = only max_body applies
    };

    // `answer` may be called from any thread, once; later calls and calls after the connection or
    // the server is gone do nothing.
    using answer_fn = std::function<void(wire_response&&)>;
    // Called on the loop thread for every complete request: must not block. If it returns false
    // (e.g. the pool is shutting down) the connection is dropped.
    using request_fn = std::function<bool(http_request, answer_fn)>;
    // Runs `job` (which may block) on a pool thread; false if there is none.
    using blocking_fn = std::function<bool(std::function<void()>)>;

    async_server(options opt, request_fn on_request, blocking_fn run_blocking);
    ~async_server();
    async_server(const async_server&) = delete;
    async_server& operator=(const async_server&) = delete;

    // Serve TLS on every connection this engine accepts (a context from make_tls_server_context); null = plain. Set it before
    // run(); it is read on the loop thread without a lock.
    void tls(std::shared_ptr<const tls_context> ctx);

    // Opens, binds, listens. `port` 0 picks a free one. Returns the bound port or -1.
    int bind(const std::string& host, int port);
    // Runs the loop on the calling thread until stop(). False if not bound or the listener failed.
    bool run();
    // Thread-safe. Closes the listener and every connection; run() then returns. A stop()
    // requested after bind() but before run() is honoured.
    void stop();
    // Thread-safe. Graceful stop: the listener closes, idle and tunnel connections close at once, a request in progress is
    // answered with "Connection: close", and whatever is still open after `grace` is closed as stop() does. run() returns
    // when the last connection is gone. A hard stop() during a drain ends it. Before run(), same as stop().
    void drain(std::chrono::milliseconds grace);

    // Thread-safe. Runs `fn` on the loop thread after `delay`; it must not block. Dropped when the
    // loop stops. Does nothing if the loop is not running.
    void after(std::chrono::milliseconds delay, std::function<void()> fn);

    // Settings: call before run().
    void read_timeout(int seconds);
    void write_timeout(int seconds);
    void keep_alive_timeout(int seconds);
    void keep_alive_max(std::size_t requests);
    void max_body(std::size_t bytes);
    // Largest application/x-www-form-urlencoded body (413 above it); a form is parsed into many small strings, so it gets a smaller limit
    // than a file upload. 0 = no extra limit (max_body only).
    void max_form_body(std::size_t bytes);
    // Seconds a whole request head (request line + headers) may take from its first byte; 0 = no limit (default 10).
    void header_timeout(int seconds);
    void body_timeout(int seconds);
    // Most connections open at once; one over it gets a 503 and is closed. 0 = no limit (default).
    void max_connections(std::size_t n);
    // Several processes may listen on the same port and the kernel spreads connections between
    // them (Linux SO_REUSEPORT). bind() fails where that is not available.
    void reuse_port(bool on);

    // Engines that share one port (reuse_port) hand each accepted connection to the engine with the fewest connections, so every
    // I/O thread gets the same share (the kernel spreads connections by a hash, which is uneven for a few dozen connections). Call
    // before run() with every engine, this one included, after all of them are bound; the engines must outlive the loops. An empty
    // list (the default) keeps each connection on the engine that accepted it.
    void balance_with(const std::vector<async_server*>& engines);
    // Thread-safe. Connections open now, plus those another engine has decided to hand to this one.
    std::size_t connections() const;

private:
    struct impl;
    std::unique_ptr<impl> impl_;
};

} // namespace httpp::detail
