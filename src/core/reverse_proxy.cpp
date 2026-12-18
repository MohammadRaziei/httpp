#include "httpp/reverse_proxy.hpp"

#include "internal/async_http.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httpp {
namespace {

using headers_t = std::vector<std::pair<std::string, std::string>>;

bool ieq(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// The headers that belong to one connection and are not passed on (RFC 9110 section 7.6.1), and, with them, every name a Connection header lists.
bool is_hop_by_hop(std::string_view name) {
    static constexpr std::string_view fixed[] = {"connection", "keep-alive", "proxy-authenticate", "proxy-authorization", "proxy-connection", "te", "trailer", "transfer-encoding", "upgrade"};
    for (std::string_view f : fixed)
        if (ieq(name, f)) return true;
    return false;
}

std::vector<std::string> connection_tokens(const headers_t& headers) {
    std::vector<std::string> out;
    for (const auto& [name, value] : headers) {
        if (!ieq(name, "Connection")) continue;
        std::size_t at = 0;
        while (at <= value.size()) {
            std::size_t comma = value.find(',', at);
            if (comma == std::string::npos) comma = value.size();
            std::size_t a = at, b = comma;
            while (a < b && (value[a] == ' ' || value[a] == '\t')) ++a;
            while (b > a && (value[b - 1] == ' ' || value[b - 1] == '\t')) --b;
            if (b > a) out.push_back(lower(std::string_view(value).substr(a, b - a)));
            at = comma + 1;
        }
    }
    return out;
}

bool dropped(std::string_view name, const std::vector<std::string>& named) {
    if (is_hop_by_hop(name)) return true;
    const std::string l = lower(name);
    return std::find(named.begin(), named.end(), l) != named.end();
}

// The proxy has an engine of its own. The answer to a client may run the server's hooks on the thread that calls responder::send(), which
// here is this engine's loop thread; keeping it apart means a slow hook delays proxied requests only, never the client API of the process.
// Leaked on purpose, like the two engines of client.cpp: joining a loop thread during static destruction is a way to hang at exit.
detail::async_http& proxy_engine() {
    static detail::async_http* instance = new detail::async_http;
    return *instance;
}

// The body of one answer on its way from the upstream (read on the engine's loop thread) to the client (written by the server's I/O thread).
// It holds at most one read of the upstream: the engine is paused after each read until the server asks for the next piece, so a slow client
// slows the upstream down instead of filling memory. Every function is called from any thread; nothing is called with the lock held.
struct channel {
    using piece_fn = std::function<void(std::string, bool, bool)>;
    using resume_fn = std::function<void(bool)>;

    std::mutex mu;
    std::string buffer;
    bool ended = false;     // the upstream is done (or failed): nothing more is coming
    bool failed = false;    // ... and it did not finish cleanly
    bool canceled = false;  // the client is gone
    resume_fn paused;       // the engine waits here for the buffer to be taken
    piece_fn wanted;        // the server waits here for the next piece

    // The engine has read some bytes and offers to pause. Resumes at once unless there is something the server has not taken yet.
    void hold(resume_fn resume) {
        piece_fn deliver;
        std::string data;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (canceled) { /* resumed with false below */ }
            else if (buffer.empty()) { /* nothing waits to be taken: read on */ }
            else if (wanted) {
                deliver = std::move(wanted);
                wanted = nullptr;
                data = std::move(buffer);
                buffer.clear();
            } else {
                paused = std::move(resume);
                return;
            }
        }
        if (deliver) deliver(std::move(data), true, false);
        resume(!is_canceled());
    }

    bool is_canceled() {
        std::lock_guard<std::mutex> lk(mu);
        return canceled;
    }

    // The sink takes bytes from the upstream. False once the client is gone.
    bool push(const char* data, std::size_t n) {
        std::lock_guard<std::mutex> lk(mu);
        if (canceled) return false;
        buffer.append(data, n);
        return true;
    }

    // The upstream's exchange is over.
    void finish(bool ok) {
        piece_fn deliver;
        std::string data;
        {
            std::lock_guard<std::mutex> lk(mu);
            ended = true;
            failed = !ok;
            if (!wanted) return; // the server picks it up at its next pull
            deliver = std::move(wanted);
            wanted = nullptr;
            data = std::move(buffer);
            buffer.clear();
        }
        if (failed) deliver(std::string(), false, true);
        else deliver(std::move(data), false, false);
    }

    // The server asks for the next piece.
    void pull(piece_fn piece) {
        std::string data;
        resume_fn go;
        bool more = true, bad = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (canceled) return;
            if (ended && failed) { data.clear(); more = false; bad = true; }
            else if (!buffer.empty()) { data = std::move(buffer); buffer.clear(); more = !ended; go = std::move(paused); paused = nullptr; }
            else if (ended) { more = false; }
            else { wanted = std::move(piece); return; }
        }
        piece(std::move(data), more, bad);
        if (go) go(true);
    }

    // The client is gone (or the response ended): stop reading the upstream.
    void cancel() {
        resume_fn go;
        {
            std::lock_guard<std::mutex> lk(mu);
            canceled = true;
            wanted = nullptr;
            go = std::move(paused);
            paused = nullptr;
        }
        if (go) go(false);
    }
};

// Held by the function that serves the body: its destruction (the response is over, or the connection is gone) cancels the channel.
struct channel_guard {
    std::shared_ptr<channel> ch;
    explicit channel_guard(std::shared_ptr<channel> c) : ch(std::move(c)) {}
    ~channel_guard() { ch->cancel(); }
};

struct exchange_state {
    responder rsp;
    std::shared_ptr<channel> ch = std::make_shared<channel>();
    std::mutex mu;
    bool head_sent = false;
};

void send_error(responder& rsp, int status, const char* text) {
    response r;
    r.status = status;
    r.body = text;
    rsp.send(std::move(r));
}

struct settings {
    std::string scheme, host;
    int port = 80;
    std::string base_path;
    double timeout = 30, connect_timeout = 0;
    bool preserve_host = false, verify = true;
    std::string ca_file;
    std::string prefix; // the mount point, no trailing '/'
};

bool has_dot_segment(const std::string& path) {
    std::size_t at = 0;
    while (at <= path.size()) {
        std::size_t slash = path.find('/', at);
        if (slash == std::string::npos) slash = path.size();
        const std::string_view seg = std::string_view(path).substr(at, slash - at);
        if (seg == "." || seg == "..") return true;
        at = slash + 1;
    }
    return path.find('\\') != std::string::npos; // some servers read it as a separator
}

// The request to the upstream: same method and body, the client's headers less what belongs to one connection, plus the forwarding headers.
bool build_job(const settings& cfg, const server_request& req, detail::async_job& job) {
    // The target as sent, less the mount point: it starts with '/' or '?' (or is empty) when the prefix matched whole segments.
    if (req.target.compare(0, cfg.prefix.size(), cfg.prefix) != 0) return false;
    std::string rest = req.target.substr(cfg.prefix.size());
    if (rest.empty() || rest[0] == '?') rest.insert(rest.begin(), '/');
    if (rest[0] != '/') return false;
    if (has_dot_segment(req.path)) return false;

    job.host = cfg.host;
    job.port = cfg.port;
    job.tls = cfg.scheme == "https";
    job.verify = cfg.verify;
    job.ca_file = cfg.ca_file;
    job.method = req.method;
    job.target = cfg.base_path + rest;
    job.body = req.body;
    job.timeout_sec = cfg.timeout;
    job.connect_timeout_sec = cfg.connect_timeout;
    job.keep_alive = true;
    job.auto_decode = false;

    const std::vector<std::string> named = connection_tokens(req.headers);
    std::string forwarded_for;
    for (const auto& [name, value] : req.headers) {
        if (dropped(name, named)) continue;
        if (ieq(name, "Host")) { if (cfg.preserve_host) job.headers.emplace_back(name, value); continue; }
        if (ieq(name, "Content-Length") || ieq(name, "Expect")) continue; // the body is whole in memory: the engine sets its own length
        if (ieq(name, "X-Forwarded-For")) { forwarded_for += (forwarded_for.empty() ? "" : ", ") + value; continue; }
        if (ieq(name, "X-Forwarded-Proto") || ieq(name, "X-Forwarded-Host")) continue; // set below from what this server saw
        job.headers.emplace_back(name, value);
    }
    if (!req.client_ip.empty()) forwarded_for += (forwarded_for.empty() ? "" : ", ") + req.client_ip;
    if (!forwarded_for.empty()) job.headers.emplace_back("X-Forwarded-For", std::move(forwarded_for));
    job.headers.emplace_back("X-Forwarded-Proto", req.scheme());
    if (const std::string host = req.header("Host"); !host.empty()) job.headers.emplace_back("X-Forwarded-Host", host);
    return true;
}

// The head of the upstream's answer, as the response the server sends: status and headers now, the body through stream_async.
bool build_head(const response& head, const std::shared_ptr<channel>& ch, response& out) {
    if (head.status < 200 || head.status > 999) return false; // 101 and the like: nothing was asked to switch protocol
    out.status = head.status;
    const std::vector<std::string> named = connection_tokens(head.headers);
    for (const auto& [name, value] : head.headers) {
        if (dropped(name, named)) continue;
        if (ieq(name, "Content-Length")) {
            long long n = -1;
            const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), n);
            if (ec == std::errc() && end == value.data() + value.size() && n >= 0) out.stream_length = n;
            continue;
        }
        if (ieq(name, "Date")) continue; // the server writes its own
        out.headers.emplace_back(name, value);
    }
    auto guard = std::make_shared<channel_guard>(ch);
    out.stream_async = [ch, guard](std::function<void(std::string, bool, bool)> piece) { ch->pull(std::move(piece)); };
    return true;
}

void handle(const std::shared_ptr<const settings>& cfg, const server_request& req, responder rsp) {
    detail::async_job job;
    if (!build_job(*cfg, req, job)) return send_error(rsp, 400, "Bad Request");

    auto st = std::make_shared<exchange_state>();
    st->rsp = rsp;

    auto sink = std::make_shared<detail::body_sink>();
    sink->on_head = [st](const response& head) {
        response out;
        if (!build_head(head, st->ch, out)) {
            {
                std::lock_guard<std::mutex> lk(st->mu);
                st->head_sent = true;
            }
            send_error(st->rsp, 502, "Bad Gateway");
            return detail::body_sink::verdict::abort;
        }
        {
            std::lock_guard<std::mutex> lk(st->mu);
            st->head_sent = true;
        }
        st->rsp.send(std::move(out));
        return detail::body_sink::verdict::stream;
    };
    sink->on_data = [st](const char* data, std::size_t n) { return st->ch->push(data, n); };
    sink->hold = [st](std::function<void(bool)> resume) { st->ch->hold(std::move(resume)); };
    job.sink = std::move(sink);

    proxy_engine().submit(std::move(job), [st](response r) {
        bool sent;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            sent = st->head_sent;
        }
        if (sent) return st->ch->finish(r.error == error_kind::none);
        if (r.error == error_kind::canceled) return;
        if (r.error == error_kind::timeout) return send_error(st->rsp, 504, "Gateway Timeout");
        send_error(st->rsp, 502, "Bad Gateway");
    });
}

} // namespace

reverse_proxy::reverse_proxy(const url& upstream) {
    if (!url_is_http(upstream)) throw std::invalid_argument("reverse_proxy: the upstream must be an http or https URL with a host");
    if (!upstream.username().empty() || !upstream.query().empty() || !upstream.fragment().empty())
        throw std::invalid_argument("reverse_proxy: the upstream URL must not have a user, a query or a fragment");
    scheme_ = url_scheme(upstream);
    host_ = url_host(upstream);
    port_ = static_cast<int>(upstream.effective_port());
    base_path_ = url_path(upstream);
    while (!base_path_.empty() && base_path_.back() == '/') base_path_.pop_back(); // "/" -> "" (the root)
}

reverse_proxy& reverse_proxy::timeout(double seconds) {
    if (!(seconds > 0) || seconds > detail::longest_wait_seconds) throw std::invalid_argument("reverse_proxy::timeout: seconds must be above 0");
    timeout_ = seconds;
    return *this;
}

reverse_proxy& reverse_proxy::connect_timeout(double seconds) {
    if (!(seconds >= 0) || seconds > detail::longest_wait_seconds) throw std::invalid_argument("reverse_proxy::connect_timeout: seconds must be 0 or more");
    connect_timeout_ = seconds;
    return *this;
}

reverse_proxy& reverse_proxy::preserve_host(bool on) { preserve_host_ = on; return *this; }
reverse_proxy& reverse_proxy::verify(bool on) { verify_ = on; return *this; }
reverse_proxy& reverse_proxy::ca_file(path pem) { ca_file_ = pem.str(); return *this; }

server reverse_proxy::mount(server s, const std::string& base) const {
    if (base.empty() || base[0] != '/') throw std::invalid_argument("reverse_proxy: base must start with '/'");
    auto cfg = std::make_shared<settings>();
    cfg->scheme = scheme_;
    cfg->host = host_;
    cfg->port = port_;
    cfg->base_path = base_path_;
    cfg->timeout = timeout_;
    cfg->connect_timeout = connect_timeout_;
    cfg->preserve_host = preserve_host_;
    cfg->verify = verify_;
    cfg->ca_file = ca_file_;
    cfg->prefix = base;
    while (!cfg->prefix.empty() && cfg->prefix.back() == '/') cfg->prefix.pop_back();
    std::shared_ptr<const settings> shared = cfg;
    s.forward(cfg->prefix, [shared](const server_request& req, responder rsp) { handle(shared, req, std::move(rsp)); });
    return s;
}

} // namespace httpp
