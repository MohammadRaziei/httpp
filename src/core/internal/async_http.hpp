#pragma once

// Internal, NOT installed. A non-blocking HTTP/1.1 client engine: Asio does the socket I/O,
// llhttp parses the response. One thread runs every exchange, so thousands of requests can be
// in flight without a thread each (unlike the blocking client, which needs one thread per request).
//
// HTTPS goes through tls_session (mbedtls) on the same loop. Connections can be kept alive and
// reused (job.keep_alive), and an HTTP proxy is supported (plain http through it, https via CONNECT).
// Redirects, auth and cookies are NOT here: they are policy for the layer above (client.cpp), which
// builds one async_job per hop.
//
// Like async_server.hpp this header includes neither Asio nor mbedtls.

#include "httpp/client.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httpp::detail {

// The longest wait any setting can ask for (about 31 years): it keeps `now() + wait` inside the range of steady_clock.
inline constexpr double longest_wait_seconds = 1e9;

// A wait given in seconds (fractions allowed) as the milliseconds a timer takes. 0, a negative number or not-a-number is 0;
// anything above 0 is at least 1 ms, so a tiny wait never turns into "no wait" (0 means "none" or "the default" in the settings).
inline std::chrono::milliseconds seconds_to_ms(double seconds) {
    if (!(seconds > 0)) return std::chrono::milliseconds(0);
    if (seconds > longest_wait_seconds) seconds = longest_wait_seconds;
    const long long ms = static_cast<long long>(seconds * 1000.0 + 0.5);
    return std::chrono::milliseconds(ms < 1 ? 1 : ms);
}

// How the proxy of a job is spoken to (ADR-0067 and 0068).
enum class proxy_kind {
    http,    // plain http goes in absolute form, https through CONNECT; credentials are a Proxy-Authorization header
    socks5,  // SOCKS5 (RFC 1928), the target name is resolved here and its address sent
    socks5h, // SOCKS5, the target name is sent to the proxy to resolve
};

// Receives a response body as it arrives, instead of it being collected in response::body (downloads).
// Both callbacks run on the engine's loop thread, so they may do short blocking work (a file write) but
// belong on an engine of their own (see download_async_http()), not on the one API calls share.
struct body_sink {
    enum class verdict {
        stream, // deliver the body to on_data
        skip,   // read the body and throw it away; the response still comes back (a redirect, an error status)
        abort,  // stop now (error_kind::canceled)
    };
    // The head of the final response (1xx are skipped): status and headers, body empty. Called once, before
    // any on_data.
    std::function<verdict(const response& head)> on_head;
    // A chunk of the body exactly as the server sent it (not gzip/deflate decoded). False stops the exchange
    // with error_kind::canceled. The next chunk is read only after this returns: that is the back-pressure.
    std::function<bool(const char* data, std::size_t size)> on_data;
    // Optional: pause the exchange between reads without blocking the loop thread (a proxy that can only take the next piece when its own
    // client has taken the last one). Called on the loop thread after the bytes of each read were given to on_data; the engine does not read
    // again until `resume(true)` is called, from any thread, exactly once. `resume(false)` ends the exchange with error_kind::canceled.
    // Dropping `resume` without calling it leaves the exchange waiting (until its deadline, if it has one). No per-step timeout runs while
    // the exchange is paused.
    std::function<void(std::function<void(bool go_on)> resume)> hold;
};

// One pass over a request body that is not held in memory (ADR-0113): the bytes of a file, or a multipart body made of text and files.
class body_reader {
public:
    virtual ~body_reader() = default;
    // Puts up to `capacity` bytes at `out` and returns how many. A short count is not the end: only 0 is. Throws std::runtime_error, with a
    // message that names the file, when the source cannot be read (it is gone, or it got shorter than when the request started).
    virtual std::size_t read(char* out, std::size_t capacity) = 0;
};

// A request body that the engine pulls piece by piece while it writes (async_job::source), so a file of any size costs one buffer. Its
// length is known before the first byte and becomes Content-Length: the body is never chunked.
struct body_source {
    std::uint64_t length = 0;
    // Starts a pass over the body from its first byte. Every try of the request, and every redirect that sends the body again, starts a new
    // one. Returns null and sets `error` when the source cannot be opened at all.
    std::function<std::unique_ptr<body_reader>(std::string& error)> open;
    // Optional. Called on the engine's loop thread after each piece is written, with the body bytes written so far in this pass (the head of
    // the request is not counted). A pass that starts again (a retry) starts again from a smaller number.
    std::function<void(std::uint64_t sent)> on_sent;
};

// An upgraded connection (ADR-0141, ADR-0142): after a 101 answer to a job that has an `upgrade_sink`, the exchange ends and the socket belongs to the
// sink, as a byte stream in both directions (TLS included). What the sink gets to drive it is this object; every method is thread-safe and may be
// called from inside the sink's own callbacks.
struct upgrade_io {
    virtual ~upgrade_io() = default;
    virtual void write(std::string data) = 0;     // queued, written in order, one async write at a time
    virtual void pause_reading(bool pause) = 0;   // stop (or resume) reading the socket: TCP then pushes back on the peer
    virtual void close() = 0;                     // now; what is queued is dropped
    virtual void close_after_flush() = 0;         // write the queue, half-close, wait for the peer to end (3 s at most), close
};

struct upgrade_sink {
    // All run on the loop thread of the engine, one at a time, and must not block.
    std::function<void(std::shared_ptr<upgrade_io>)> on_open;      // first; before any byte is delivered
    std::function<void(const char* data, std::size_t size)> on_bytes;
    // `n` bytes that were handed to write() have gone out (for TLS: have been encrypted and written). Lets the owner keep a count of what is queued.
    std::function<void(std::size_t n)> on_written;
    std::function<void()> on_close;                                // exactly once, however the connection ends (not called when on_open was not)
};

struct async_job {
    std::string host;
    int port = 80;
    bool tls = false;                   // https: port is usually 443
    bool verify = true;                 // check the server certificate and host name
    std::string ca_file;                // PEM; only trust this (default: the system roots)
    std::string method = "GET";
    std::string target = "/"; // path and query, already percent-encoded
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    // The body read from a source while it is written (a request with a file), instead of `body`, which stays empty. The Content-Length is the
    // source's length. The job should run on download_async_http(): reading a file blocks the loop thread for a moment.
    std::shared_ptr<const body_source> source;
    std::function<void(trace_step, std::string_view)> on_trace; // optional: runs on the loop thread at each step towards the server
    double timeout_sec = 0;             // seconds per step (resolve, connect, write, each read); 0 = none
    std::chrono::steady_clock::time_point deadline{}; // the whole request must end by then (error_kind::timeout); epoch = no limit
    double connect_timeout_sec = 0;     // resolve, connect, proxy and TLS handshake instead of timeout_sec; 0 = timeout_sec
    std::size_t max_response_size = 0;  // body bytes; 0 = no limit
    bool auto_decode = true;            // undo gzip / deflate in response::body (a sink always gets the bytes as sent)
    // Keep the connection for the next request to the same place, and reuse an idle one if there is one.
    // A reused connection the server had already closed is retried once on a fresh one, but only for
    // idempotent methods (GET, HEAD, OPTIONS, PUT, DELETE) and only if no response byte arrived.
    bool keep_alive = false;
    // HTTP proxy. http:// targets are sent in absolute form; https:// targets are tunnelled with CONNECT.
    std::string proxy_host;
    int proxy_port = 0;
    std::string proxy_authorization;    // http proxy: value for Proxy-Authorization (e.g. "Basic ..."), or empty
    proxy_kind proxy_type = proxy_kind::http;
    std::string proxy_user, proxy_password; // SOCKS5 user/password authentication (RFC 1929); both empty = none
    // Stream the body to this sink; response::body stays empty and max_response_size does not apply.
    std::shared_ptr<body_sink> sink;
    // The request asks to switch protocols (Upgrade): when the answer is 101, `sink->on_head` is called as for any answer and then the exchange
    // ends (the done callback gets the 101 head) and the connection goes to this sink. Any other answer is an ordinary one. Needs `sink`.
    std::shared_ptr<upgrade_sink> upgrade;
    // With `upgrade`: seconds an upgraded connection may be silent, in both directions (nothing read, nothing written), before the engine closes it
    // (the sink's on_close runs); 0 = never. The per-step `timeout_sec` covers the handshake only.
    double upgrade_idle_sec = 0;
};

class async_http {
public:
    // Runs on the loop thread: must not block (fulfil a promise, or hand work to a pool).
    using done_fn = std::function<void(response)>;

    async_http();
    ~async_http(); // pending requests finish with error_kind::canceled
    async_http(const async_http&) = delete;
    async_http& operator=(const async_http&) = delete;

    // Thread-safe. `done` is called exactly once. Never throws for network trouble: the
    // response carries status 0 and `error` instead (same contract as httpp::client).
    void submit(async_job job, done_fn done);

    // Thread-safe. Runs `fn` on the loop thread once `delay` has passed: a timer, not a sleep, so the loop goes on with other
    // exchanges meanwhile (the wait between two tries of a retried request, ADR-0097). Like `done` it must not block. A
    // timer still pending when the engine is destroyed never fires; the two engines of the process are never destroyed.
    void post_after(std::chrono::milliseconds delay, std::function<void()> fn);

    // True on the engine's own thread, i.e. inside a `done` callback. A blocking wait there would
    // wait for the very loop it blocks, so callers use this to refuse instead.
    bool on_loop_thread() const;

private:
    struct impl;
    std::unique_ptr<impl> impl_;
};

// One engine (one loop thread) for the whole process, created on first use. Intentionally never
// destroyed: joining the loop thread during static destruction (or while an embedding interpreter is
// shutting down) is a classic way to hang at exit. The OS reclaims it with the process.
async_http& shared_async_http();

// A second engine, for transfers that stream to a sink (downloads) or from a source (uploads): a slow disk then stalls other transfers
// only, never the short API calls on shared_async_http().
async_http& download_async_http();

} // namespace httpp::detail
