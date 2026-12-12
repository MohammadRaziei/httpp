"""Server.get_const: a GET route whose answer is kept in C++ (ADR-0136)."""

import http.client
import threading
import time
from contextlib import contextmanager

import pytest

from httpp import Server


@contextmanager
def running(app):
    port = app.bind_to_any_port("127.0.0.1")
    th = threading.Thread(target=app.listen_after_bind)
    th.start()
    time.sleep(0.05)
    try:
        yield "127.0.0.1", port
    finally:
        app.stop()
        th.join()


def get(addr, path):
    conn = http.client.HTTPConnection(*addr)
    conn.request("GET", path)
    r = conn.getresponse()
    out = (r.status, {k.lower(): v for k, v in r.getheaders()}, r.read())
    conn.close()
    return out


def test_a_constant_route_answers_with_its_status_type_and_body():
    app = Server(openapi_url=None)
    app.get_const("/health", "ok")
    app.get_const("/version.json", '{"version": "1.2.3"}', content_type="application/json", status_code=202)
    app.get_const("/blob", b"\xff\x00\xfe")
    with running(app) as addr:
        status, headers, body = get(addr, "/health")
        assert (status, body) == (200, b"ok") and headers["content-type"] == "text/plain; charset=utf-8"
        status, headers, body = get(addr, "/version.json")
        assert (status, body) == (202, b'{"version": "1.2.3"}') and headers["content-type"] == "application/json"
        status, headers, body = get(addr, "/blob")
        assert (status, body) == (200, b"\xff\x00\xfe") and headers["content-type"] == "application/octet-stream"  # bytes go out as they are
        assert get(addr, "/health")[2] == b"ok"  # the same answer every time


def test_a_constant_route_takes_utf8_text_and_returns_the_server_to_chain():
    app = Server(openapi_url=None)
    assert app.get_const("/a", "café") is app
    with running(app) as addr:
        assert get(addr, "/a")[2] == "café".encode()


def test_a_constant_route_is_in_the_openapi_document_with_its_status():
    app = Server()
    app.get_const("/health", "ok", summary="Is it up", tags=["ops"], status_code=200)
    app.get_const("/hidden", "x", include_in_schema=False)
    app.get_const("/made", "x", status_code=201)
    doc = app.openapi()
    assert set(doc["paths"]) == {"/health", "/made"}
    assert doc["paths"]["/health"]["get"]["summary"] == "Is it up" and doc["paths"]["/health"]["get"]["tags"] == ["ops"]
    assert "201" in doc["paths"]["/made"]["get"]["responses"]


@pytest.mark.parametrize("kwargs, error", [
    (dict(path="/p/{id}", body="x"), ValueError),  # parameters: a constant answer cannot depend on them
    (dict(path="/s", body="x", status_code=99), ValueError),
    (dict(path="/s", body="x", status_code=600), ValueError),
    (dict(path="/t", body="x", content_type="text/plain\r\nX-Evil: 1"), ValueError),
    (dict(path="/b", body=5), TypeError),
    (dict(path="/b", body="x", content_type=5), TypeError),
    (dict(path="/b", body="x", status_code="200"), TypeError),
    (dict(path="/b", body="x", response_model=dict), TypeError),  # nothing is built or checked
    (dict(path="/b", body="x", nonsense=1), TypeError),
])
def test_a_constant_route_refuses_bad_arguments_and_leaves_no_route_behind(kwargs, error):
    app = Server()
    with pytest.raises(error):
        app.get_const(**kwargs)
    assert set(app.openapi()["paths"]) == set()
