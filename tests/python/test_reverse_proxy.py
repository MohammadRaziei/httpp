"""httpp.ReverseProxy: the C++ reverse proxy through the Python API (the matrix is in tests/cpp/test_reverse_proxy.cpp)."""

import json
import socket
import threading
import time
from contextlib import contextmanager

import pytest

from httpp import Request, ReverseProxy, Server


@contextmanager
def running(app):
    port = app.bind_to_any_port("127.0.0.1")
    th = threading.Thread(target=app.listen_after_bind)
    th.start()
    time.sleep(0.05)
    try:
        yield f"http://127.0.0.1:{port}"
    finally:
        app.stop()
        th.join()


def _upstream():
    app = Server()

    @app.get("/echo")
    def echo(request):
        return {"path": request.path, "q": request.query.get("a"), "h": request.headers.get("x-token"), "m": request.method}

    @app.post("/items")
    def items(request):
        return {"got": request.json()}, 201, {"X-Made": "yes"}

    @app.get("/v1/echo")
    def versioned(request):
        return "v1 " + request.path

    return app


def test_a_request_goes_to_the_upstream_and_the_answer_comes_back():
    with running(_upstream()) as up:
        front = Server()
        assert ReverseProxy(up).mount(front, "/api") is front  # the server, so a chain can go on
        with running(front) as url:
            res = Request(url + "/api/echo?a=1").header("X-Token", "abc").run()
            assert res.status == 200
            assert json.loads(res.body) == {"path": "/echo", "q": "1", "h": "abc", "m": "GET"}  # the mount point is cut off

            res = Request(url + "/api/items").method("POST").content_type("application/json").data('{"a": 1}').run()
            assert res.status == 201 and res.header("X-Made") == "yes"
            assert json.loads(res.body) == {"got": {"a": 1}}


def test_a_path_in_the_upstream_url_goes_in_front_and_a_route_of_the_server_wins():
    with running(_upstream()) as up:
        front = Server()

        @front.get("/api/local")
        def local():
            return "local"

        ReverseProxy(up + "/v1").mount(front, "/api")
        with running(front) as url:
            assert Request(url + "/api/echo").run().body == "v1 /v1/echo"
            assert Request(url + "/api/local").run().body == "local"


def test_keywords_and_setters_do_the_same():
    a = ReverseProxy("http://example.com", timeout=5, connect_timeout=2, idle_timeout=60, preserve_host=True, verify=False)
    b = ReverseProxy("http://example.com").timeout(5).connect_timeout(2).idle_timeout(60).preserve_host(True).verify(False)
    assert isinstance(a, ReverseProxy) and isinstance(b, ReverseProxy)
    assert b.timeout(7) is b  # every setter returns the proxy


def test_an_upstream_that_cannot_be_reached_is_a_502():
    with socket.socket() as probe:  # a port that was free a moment ago, with nothing listening
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    front = Server()
    ReverseProxy(f"http://127.0.0.1:{port}").mount(front, "/")
    with running(front) as url:
        assert Request(url + "/x").run().status == 502


def test_a_proxy_that_points_at_itself_is_refused_as_a_loop():
    # two servers that point at each other: the request goes round once and is stopped by the Via line it carries
    a, b = Server(), Server()
    pa, pb = a.bind_to_any_port("127.0.0.1"), b.bind_to_any_port("127.0.0.1")
    ReverseProxy(f"http://127.0.0.1:{pb}").mount(a, "/")
    ReverseProxy(f"http://127.0.0.1:{pa}").mount(b, "/")
    ta, tb = threading.Thread(target=a.listen_after_bind), threading.Thread(target=b.listen_after_bind)
    ta.start()
    tb.start()
    time.sleep(0.05)
    try:
        assert Request(f"http://127.0.0.1:{pa}/x").run().status == 508
    finally:
        a.stop()
        b.stop()
        ta.join()
        tb.join()


def test_bad_arguments_are_refused_and_change_nothing():
    for bad in ("ftp://example.com", "nonsense", "http://user:pw@example.com", "http://example.com/?q=1"):
        with pytest.raises(ValueError):
            ReverseProxy(bad)
    p = ReverseProxy("http://example.com")
    with pytest.raises(ValueError):
        p.timeout(0)
    with pytest.raises(ValueError):
        p.timeout(-1)
    with pytest.raises(ValueError):
        p.connect_timeout(-1)
    with pytest.raises(ValueError):
        p.idle_timeout(-1)
    with pytest.raises(ValueError):
        p.mount(Server(), "api")  # a base must start with "/"
    p.mount(Server(), "/ok")  # and the proxy is still usable
