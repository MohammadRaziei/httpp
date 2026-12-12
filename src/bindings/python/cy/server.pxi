# Server. Included by httpp_python.pyx (a textual include: the order of the includes matters).

cdef class Server:
    """Minimal HTTP server. Replaces spinning up cpp-httplib/libcurl
    yourself - this is also what `httpp server` (the CLI, similar to
    Python's own `python -m http.server`) is built on."""
    cdef cpp_server* _srv
    cdef list _handlers  # keeps route callables alive; C++ only holds a borrowed pointer

    def __init__(self):
        self._srv = new cpp_server()
        self._handlers = []

    def __dealloc__(self):
        if self._srv is not NULL:
            del self._srv

    def serve_directory(self, str mount_path, str local_dir):
        """Serve `local_dir` under `mount_path`, like `python -m http.server`."""
        self._srv.serve_directory(mount_path.encode("utf-8"), local_dir.encode("utf-8"))

    def _add_cors(self, origins, str origin_regex, methods, headers, bint credentials, expose, int max_age):
        """Install the C++ CORS middleware (include/httpp/middleware.hpp); use Server.add_middleware(CORSMiddleware, ...)."""
        cdef cpp_cors c
        c.allow_origins([x.encode("utf-8") for x in origins])
        c.allow_origin_regex(origin_regex.encode("utf-8"))
        c.allow_methods([x.encode("utf-8") for x in methods])
        c.allow_headers([x.encode("utf-8") for x in headers])
        c.allow_credentials(credentials)
        c.expose_headers([x.encode("utf-8") for x in expose])
        c.max_age(max_age)
        c.install(self._srv[0])

    def _add_forwarded_headers(self, trusted_proxies, bint trust_forwarded_host):
        """Install the C++ forwarded-headers rewrite; use Server.add_middleware(ProxyHeadersMiddleware, ...)."""
        cdef cpp_forwarded_headers f
        f.trusted_proxies([x.encode("utf-8") for x in trusted_proxies])
        f.trust_forwarded_host(trust_forwarded_host)
        f.install(self._srv[0])

    def _add_https_redirect(self, bint trust_forwarded_proto):
        """Install the C++ HTTPS redirect middleware; use Server.add_middleware(HTTPSRedirectMiddleware, ...)."""
        cdef cpp_https_redirect r
        r.trust_forwarded_proto(trust_forwarded_proto)
        r.install(self._srv[0])

    def _add_basic_auth(self, users, realm, path_prefix, verifier=None):
        """Install the C++ Basic authentication middleware; use Server.add_middleware(BasicAuthMiddleware, ...)."""
        cdef cpp_basic_auth* b = new cpp_basic_auth((<str>realm).encode("utf-8"))
        try:
            b.users([x.encode("utf-8") for x in users])
            b.path_prefix((<str>path_prefix).encode("utf-8"))
            if verifier is not None:
                httpp_py_set_verifier(b[0], <void*>verifier, <verify_fn>_verify_trampoline)
            b.install(self._srv[0])
        finally:
            del b

    def _add_bearer_auth(self, tokens, realm, path_prefix):
        """Install the C++ Bearer authentication middleware; use Server.add_middleware(BearerAuthMiddleware, ...)."""
        cdef cpp_bearer_auth* b = new cpp_bearer_auth((<str>realm).encode("utf-8"))
        try:
            b.tokens([x.encode("utf-8") for x in tokens])
            b.path_prefix((<str>path_prefix).encode("utf-8"))
            b.install(self._srv[0])
        finally:
            del b

    def _add_rate_limit(self, double requests_per_second, size_t burst, size_t max_clients):
        """Install the C++ rate-limit middleware; use Server.add_middleware(RateLimitMiddleware, ...)."""
        cdef cpp_rate_limit r
        r.rate(requests_per_second)
        r.burst(burst)
        r.max_clients(max_clients)
        r.install(self._srv[0])

    def tls(self, cert_file, key_file, password=None):
        """Serve https and wss: a certificate chain (PEM, leaf first) and its private key (PEM; `password` when encrypted).
        The files are read now; ValueError names the file for a missing or unreadable file, bad PEM, a wrong password or a
        key that does not belong to the certificate. Before listening. One port serves TLS or plain HTTP, not both."""
        cdef string pw = b"" if password is None else (<str>password).encode("utf-8")
        try:
            self._srv.tls(_fs(cert_file), _fs(key_file), pw)
        except RuntimeError as e:
            raise ValueError(str(e)) from None
        return self

    def _add_trusted_host(self, hosts, bint www_redirect):
        """Install the C++ trusted-host middleware; use Server.add_middleware(TrustedHostMiddleware, ...)."""
        cdef cpp_trusted_host* t = new cpp_trusted_host([x.encode("utf-8") for x in hosts])
        try:
            t.www_redirect(www_redirect)
            t.install(self._srv[0])
        finally:
            del t

    def add_route(self, str method, str path, handler):
        """Low-level: register `handler` for `method` + `path` ("/users/{id}").
        `handler(method, path, body, headers, query, path_params)` returns (status, body, headers):
        body is bytes, or a str / pathlib.Path = path of a file to stream (trusted, never from user input), or a
        callable returning the next bytes piece / None when done (chunked). headers: list of pairs.
        Use the decorators on httpp.Server (see httpp/server.py) instead.
        Must be called before listen()."""
        if not callable(handler):
            raise TypeError("handler must be callable")
        self._handlers.append(handler)
        self._srv.route(method.encode("utf-8"), path.encode("utf-8"),
                        make_handler(_dispatch, <void*>handler))

    def add_async_route(self, str method, str path, dispatch):
        """Low-level, like add_route, but non-blocking: `dispatch(method, path,
        body, headers, query, path_params, done)` must return quickly and
        arrange for `done(status, body, headers)` to be called later, from any
        thread. The worker thread is free in the meantime."""
        if not callable(dispatch):
            raise TypeError("dispatch must be callable")
        self._handlers.append(dispatch)
        self._srv.route_async(method.encode("utf-8"), path.encode("utf-8"),
                              make_async_handler(_dispatch_async, <void*>dispatch))

    def add_loop_route(self, str method, str path, dispatch):
        """Like add_async_route, but `dispatch` runs on the asyncio loop thread that drains the inbox
        (see httpp/server.py), not on a pool thread, and the C++ side never takes the GIL for it. Needs
        _attach_inbox() and a loop calling _drain_inbox(); httpp.Server arranges both when it listens."""
        if not callable(dispatch):
            raise TypeError("dispatch must be callable")
        self._add_raw_loop_route(method, path, lambda raw, done: dispatch(*raw._args(), done))

    def _add_const_route(self, str path, bytes body, str content_type, int status):
        """A GET route with a fixed answer, kept in C++: no Python call and no GIL per request. Use Server.get_const."""
        self._srv.get_const(path.encode("utf-8"), body, content_type.encode("utf-8"), status)

    def _add_raw_route(self, str method, str path, fn):
        """What httpp.Server uses for `def` routes: `fn(raw)` -> (status, body, headers), where `raw` is a
        RawRequest (built on demand). Runs on a worker thread, with the GIL."""
        if not callable(fn):
            raise TypeError("handler must be callable")
        self._handlers.append(fn)
        self._srv.route_shared(method.encode("utf-8"), path.encode("utf-8"),
                               make_shared_handler(_dispatch_raw, <void*>fn))

    def _add_raw_loop_route(self, str method, str path, dispatch):
        """What httpp.Server uses for `async def` routes: `dispatch(raw, done)` runs on the asyncio loop
        thread, fed through the inbox straight from the I/O thread (one thread hop, no GIL on the C++
        side), and must return quickly; `done(status, body, headers)` sends the answer, from any thread."""
        if not callable(dispatch):
            raise TypeError("dispatch must be callable")
        self._handlers.append(dispatch)
        self._srv.route_io(method.encode("utf-8"), path.encode("utf-8"),
                           make_io_handler(_dispatch_inbox, <void*>dispatch))

    def _add_ws_route(self, str path, dispatch, size_t max_message=1048576, size_t max_buffered=1048576,
                      int ping_interval=0, size_t max_queued=1048576):
        """What httpp.Server.websocket uses: `dispatch(raw, core)` runs on the asyncio loop thread (fed through the lane's
        inbox, the C++ side never takes the GIL), must return at once, and answers the upgrade through `core` (a _WsConn)
        from its own task. `max_queued` is how much received data may wait for the handler before the socket is no longer read."""
        if not callable(dispatch):
            raise TypeError("dispatch must be callable")
        self._handlers.append(dispatch)
        route_ws_c(self._srv[0], path.encode("utf-8"), <void*>dispatch, max_message, max_buffered, ping_interval, max_queued)

    def _add_raw_hybrid_route(self, str method, str path, dispatch):
        """Like _add_raw_loop_route, for a handler that cannot suspend: `dispatch(raw, done, inline=False)`
        runs on the I/O thread itself (inline=True) when the loop thread sleeps and no `def` handler runs,
        and on the loop thread otherwise. Needs the loop to use httpp.server's _GatedSelector."""
        if not callable(dispatch):
            raise TypeError("dispatch must be callable")
        self._handlers.append(dispatch)
        self._srv.route_io(method.encode("utf-8"), path.encode("utf-8"),
                           make_io_handler(_dispatch_hybrid, <void*>dispatch))

    # --- Hooks. Each one replaces the previous (like the C++ setters); httpp/server.py chains several. ---
    def set_before_hook(self, hook):
        """hook(method, path, body, headers, query, path_params) -> None | (status, body, headers):
        a tuple answers the request without calling the route."""
        if not callable(hook):
            raise TypeError("hook must be callable")
        self._handlers.append(hook)
        self._srv.before_request(make_before(_dispatch_before, <void*>hook))
        return self

    def set_after_hook(self, hook):
        """hook(method, path, body, headers, query, path_params, status, resp_headers) -> None |
        (status, resp_headers). Status and headers only; the body is never passed."""
        if not callable(hook):
            raise TypeError("hook must be callable")
        self._handlers.append(hook)
        self._srv.after_request(make_handler(_dispatch_after, <void*>hook))
        return self

    def set_error_hook(self, hook):
        """hook(method, path, body, headers, query, path_params, status) -> None | (status, body,
        headers), for 4xx/5xx the server made itself (404, 405, 413, ...)."""
        if not callable(hook):
            raise TypeError("hook must be callable")
        self._handlers.append(hook)
        self._srv.error_handler(make_handler(_dispatch_error, <void*>hook))
        return self

    # --- Settings; call them before listening. Each returns self. ---
    def thread_pool(self, size_t base, size_t max_threads=0, grow_after_ms=0.5):
        """Worker threads for sync handlers: `base` are kept, up to `max_threads` used under load
        (0 = 4 x base). A job that waited `grow_after_ms` for a free thread adds one more thread to the pool."""
        if base == 0:
            raise ValueError("the thread pool needs at least 1 thread")
        if 0 < max_threads < base:
            raise ValueError("max_threads can't be smaller than threads")
        self._srv.thread_pool(base, max_threads, microseconds(<long long>(grow_after_ms * 1000)))
        return self

    def read_timeout(self, int seconds):
        _check_seconds(seconds)
        self._srv.read_timeout(seconds)
        return self

    def write_timeout(self, int seconds):
        _check_seconds(seconds)
        self._srv.write_timeout(seconds)
        return self

    def keep_alive_timeout(self, int seconds):
        _check_seconds(seconds)
        self._srv.keep_alive_timeout(seconds)
        return self

    def keep_alive_max(self, size_t requests):
        self._srv.keep_alive_max(requests)
        return self

    def max_body(self, size_t nbytes):
        """Largest request body accepted (413 above it); 0 = no limit."""
        self._srv.max_body(nbytes)
        return self

    def max_form_body(self, size_t nbytes):
        """Largest application/x-www-form-urlencoded body accepted (413 above it; default 1 MiB); 0 = only max_body applies."""
        self._srv.max_form_body(nbytes)
        return self

    def header_timeout(self, int seconds):
        """Seconds the whole request head may take to arrive (slowloris guard); 0 = no limit."""
        self._srv.header_timeout(seconds)
        return self

    def body_timeout(self, int seconds):
        """Seconds the whole request body may take to arrive after its head (slow-drip guard); 0 = no limit."""
        self._srv.body_timeout(seconds)
        return self

    def compression(self, size_t min_size, int level=1):
        """Gzip text answers of at least min_size bytes for clients that accept it (level 1 fastest .. 9 smallest);
        min_size 0 turns it off. Files, streams and already encoded bodies are never touched."""
        self._srv.compression(min_size, level)
        return self

    def max_connections(self, size_t n):
        """Open connections allowed at once (one more gets a 503 and is closed); 0 = no limit."""
        self._srv.max_connections(n)
        return self

    def async_timeout(self, int seconds):
        """add_async_route: answer 504 if `done` isn't called within this; 0 = never."""
        _check_seconds(seconds)
        self._srv.async_timeout(seconds)
        return self

    def reuse_port(self, cbool on):
        """Several processes may listen on one port, the kernel balancing between them (Linux only;
        listen() then fails elsewhere). Used by `run(workers=N)`."""
        self._srv.reuse_port(on)
        return self

    def io_threads(self, size_t n):
        """How many I/O threads read, parse and answer (default 1); each has its own acceptor on the same port
        (needs SO_REUSEPORT; without it the server keeps one). Before listening."""
        self._srv.io_threads(n)
        return self

    def bind_to_any_port(self, str host):
        return self._srv.bind_to_any_port(host.encode("utf-8"))

    def bind(self, str host, int port):
        """Bind the socket now and listen later with listen_after_bind(): url() is known in between. Port 0 takes any free port
        (bind_to_any_port() returns it as a number, url() holds it). OSError when the address cannot be bound (the port is in use,
        or no permission)."""
        cdef string h = host.encode("utf-8")
        if not self._srv.bind(h, port):
            raise OSError(f"httpp: could not bind {host}:{port} (port in use, or no permission?)")

    def url(self):
        """The address the server is bound to, "https://127.0.0.1:8000/" (https after tls(), an IPv6 host in brackets, the port that
        was really bound), or "" before a bind. The host is the one that was asked for: "0.0.0.0" stays "0.0.0.0"."""
        return self._srv.url().decode("utf-8")

    def listen_after_bind(self):
        cdef cbool ok
        with nogil:
            ok = self._srv.listen_after_bind()
        if not ok:
            raise OSError("httpp: server failed to listen")

    def listen(self, str host, int port):
        cdef string h = host.encode("utf-8")
        cdef cbool ok
        with nogil:
            ok = self._srv.listen(h, port)
        if not ok:
            raise OSError(f"httpp: could not listen on {host}:{port} (port in use, or no permission?)")

    def stop(self):
        self._srv.stop()

    def shutdown(self, grace=10.0):
        """Graceful stop: refuse new connections, close idle ones, let requests in progress finish (with
        "Connection: close"), and cut whatever is still open after `grace` seconds (default 10). listen() returns
        when done. Does nothing when not listening; stop() is the immediate one."""
        if isinstance(grace, bool) or not isinstance(grace, (int, float)):
            raise TypeError("grace must be a number of seconds")
        if not (0 <= grace < 1e9):  # also false for nan
            raise ValueError("grace must be a number of seconds from 0 up")
        self._srv.shutdown(cpp_milliseconds(<long long>(grace * 1000)))
