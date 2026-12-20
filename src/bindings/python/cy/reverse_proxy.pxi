# A reverse proxy: the Python face of httpp::reverse_proxy (include/httpp/reverse_proxy.hpp, ADR-0141). Included by httpp_python.pyx after directory.pxi.

cdef class ReverseProxy:
    """Passes the requests under a base path of a server on to another HTTP server and streams its answers back.

        ReverseProxy("http://127.0.0.1:9000").timeout(30).mount(app, "/api")
        ReverseProxy("http://127.0.0.1:9000", timeout=30, preserve_host=True).mount(app, "/api")   # the same, with keywords

    "/api/users?x=1" is asked of the upstream as "/users?x=1"; a path in the upstream URL goes in front. A route of the server wins over
    the proxy. The answer is streamed (Server-Sent Events and big downloads work), hop-by-hop headers are not passed on, X-Forwarded-For,
    -Proto and -Host are set, a WebSocket (any Upgrade the upstream accepts with 101) goes through as a byte pipe, an upstream that cannot
    be reached answers 502 and one that is too slow 504. It all runs in C++: no GIL, no Python handler in the path.

    The upstream is an http or https URL (a path in it is the base path; a user, a query or a fragment is refused with ValueError). A setter
    raises ValueError for a value it cannot use and then leaves the proxy unchanged; `mount` raises ValueError when `base` does not start with
    "/". The settings are read when the proxy is mounted: change them and mount again to replace it. `ca_file` is a str, bytes or os.PathLike.
    """
    cdef cpp_reverse_proxy* _p

    def __cinit__(self, str upstream, *, timeout=None, connect_timeout=None, idle_timeout=None, preserve_host=None, verify=None, ca_file=None):
        self._p = new cpp_reverse_proxy(upstream.encode("utf-8"))
        if timeout is not None: self.timeout(timeout)
        if connect_timeout is not None: self.connect_timeout(connect_timeout)
        if idle_timeout is not None: self.idle_timeout(idle_timeout)
        if preserve_host is not None: self.preserve_host(preserve_host)
        if verify is not None: self.verify(verify)
        if ca_file is not None: self.ca_file(ca_file)

    def __dealloc__(self):
        if self._p != NULL:
            del self._p

    def timeout(self, double seconds):
        """Seconds the upstream may stay silent (connecting, being sent the request, between two reads of its answer); over it the client gets
        504. Must be above 0. Default 30."""
        self._p.timeout(seconds)
        return self

    def connect_timeout(self, double seconds):
        """Seconds allowed to resolve, connect and (https) handshake; 0 uses timeout(). Default 0."""
        self._p.connect_timeout(seconds)
        return self

    def idle_timeout(self, double seconds):
        """Seconds an open WebSocket (or other upgraded connection) may be silent in both directions before the proxy closes it; 0 = never.
        Default 0."""
        self._p.idle_timeout(seconds)
        return self

    def preserve_host(self, bint on):
        """True: the upstream gets the Host header of the client's request instead of its own. Default False."""
        self._p.preserve_host(on)
        return self

    def verify(self, bint on):
        """https upstream: check its certificate and name. Default True."""
        self._p.verify(on)
        return self

    def ca_file(self, pem):
        """https upstream: trust only the certificates in this PEM file (default: the system's)."""
        self._p.ca_file(_fs(pem))
        return self

    def mount(self, Server server, str base="/"):
        """Put the proxy on `server` under `base` ("/api", or "/" for the whole server); runs entirely in C++ (no GIL). Returns `server`."""
        try:
            self._p.mount(server._srv[0], base.encode("utf-8"))
        except (RuntimeError, ValueError) as e:
            raise ValueError(str(e)) from None
        return server
