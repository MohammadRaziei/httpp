#pragma once

// A reverse proxy: the requests under a base path of a server are passed on to another HTTP server (the upstream) and its answers come
// back. It is a mountable part, like directory and file_browser:
//
//   httpp::server srv;
//   httpp::reverse_proxy("http://127.0.0.1:9000").timeout(30).mount(srv, "/api");
//
// "/api/users?x=1" is asked of the upstream as "/users?x=1"; an upstream that has a path of its own ("http://host/v1") gets it in front
// ("/v1/users?x=1"). Routes of the server win over the proxy, so "/api/health" can still be answered locally.
//
// What it does for you:
//  - the answer is streamed: its head goes back as soon as the upstream sends it and the body follows piece by piece, with back-pressure
//    (the upstream is not read faster than the client takes it), so Server-Sent Events and big downloads work and cost one piece of memory;
//  - hop-by-hop headers (Connection and the ones it names, Keep-Alive, Proxy-*, TE, Trailer, Transfer-Encoding, Upgrade) are not passed on;
//  - X-Forwarded-For (the client's address appended), X-Forwarded-Proto and X-Forwarded-Host are set for the upstream;
//  - the Host header is the upstream's unless preserve_host(true);
//  - bodies are passed on as they are: a compressed answer stays compressed, redirects are not followed (the client sees them);
//  - the upstream's connections are kept alive and reused;
//  - a request the upstream cannot answer (cannot connect, drops the connection before the head) gets 502; one that takes longer than
//    timeout() to answer gets 504; a path with a "." or ".." segment gets 400 (it could climb out of the upstream's base path).
//
//  - an Upgrade request (WebSocket) that the upstream accepts with 101 becomes a byte pipe between the two connections, in both directions,
//    with back-pressure. The proxy does not read frames, so extensions and sub-protocols pass untouched and any protocol that upgrades works.
//    An upstream that answers the Upgrade request with anything but 101 is answered like any other request. The upstream's per-step timeout
//    covers the handshake only; an open pipe has no idle limit unless idle_timeout() sets one (or ping from one end);
//  - a request that has been through this proxy already (a proxy that points at itself, or two that point at each other) gets 508: every
//    request goes on with a "Via" header naming this proxy, and one that arrives with that name, or with more than 16 "Via" entries, is refused.
//
// What it does not do (yet): streaming of the REQUEST body (the server holds a whole request in memory, see server::max_body), load balancing,
// health checks, caching.
//
// Behind this server a forwarded_headers middleware should be installed when another proxy stands in front of it, so that the client address
// and scheme it passes on are the real ones.

#include "httpp/export.hpp"
#include "httpp/path.hpp"
#include "httpp/server.hpp"
#include "httpp/url.hpp"

#include <string>

namespace httpp {

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251) // the std members of the exported class are private and never touched by a caller
#endif

// The upstream is an http or https URL; a path in it is the base path of every request. A user, a query or a fragment in it is refused.
// Every setter validates its argument and throws std::invalid_argument, leaving the object unchanged. mount() throws
// std::invalid_argument when `base` does not start with '/'. The settings are read when the proxy is mounted: change a copy
// afterwards and mount it again to replace it.
class HTTPP_API reverse_proxy : public mountable {
public:
    HTTPP_MEMBER explicit reverse_proxy(const url& upstream);
    // Seconds the upstream may stay silent: while connecting, while it is sent the request and between two reads of its answer. Over it the
    // client gets 504 (or, when the head has gone out already, a cut-off body). A long-lived stream (SSE) needs an upstream that sends
    // something more often than this. The answer to a request that has not started within server::async_timeout() (60 s) is a 504 as well.
    // Default 30; must be above 0.
    HTTPP_MEMBER reverse_proxy& timeout(double seconds);
    // Seconds allowed to resolve and connect (and, for https, to handshake); 0 = use timeout(). Default 0.
    HTTPP_MEMBER reverse_proxy& connect_timeout(double seconds);
    // Seconds an open WebSocket (or other upgraded connection) may stay silent, in both directions, before the proxy closes it; 0 = never.
    // Default 0 (the connection lives as long as its peers keep it).
    HTTPP_MEMBER reverse_proxy& idle_timeout(double seconds);
    // true: the upstream gets the Host header of the client's request instead of its own. Default false.
    HTTPP_MEMBER reverse_proxy& preserve_host(bool on);
    // https upstream: check its certificate and name. Default true.
    HTTPP_MEMBER reverse_proxy& verify(bool on);
    // https upstream: trust only the certificates in this PEM file (default: the system's).
    HTTPP_MEMBER reverse_proxy& ca_file(path pem);
    // Puts the proxy on the server `s` points to (see server) under `base` ("/" = the whole site) and returns that handle.
    HTTPP_MEMBER server mount(server s, const std::string& base = "/") const override;

private:
    std::string scheme_;
    std::string host_;
    int port_ = 80;
    std::string base_path_; // no trailing '/'; "" = the root
    double timeout_ = 30;
    double connect_timeout_ = 0;
    double idle_timeout_ = 0;
    bool preserve_host_ = false;
    bool verify_ = true;
    std::string ca_file_;
};

#ifdef _MSC_VER
#pragma warning(pop)
#endif

} // namespace httpp
