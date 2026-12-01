"""httpp.CookieJar (ADR-0120, ADR-0121): the C++ httpp::cookie_jar, on Client, AsyncClient, Request and Download. The matching rules are tested
in tests/cpp/test_cookie_jar.cpp; here it is that Python reaches them and that the jar is the same one on every side."""

import asyncio
import threading
import time
from contextlib import contextmanager

import pytest

import httpp
from httpp import CookieJar, Server


@contextmanager
def running():
    app = Server()

    @app.get("/set")
    def set_cookie():
        return "set", 200, {"Set-Cookie": "sid=abc; Path=/"}

    @app.get("/login")
    def login():  # the cookie is set on the redirect itself
        return "", 302, {"Location": "/who", "Set-Cookie": "sid=abc; Path=/"}

    @app.get("/who")
    def who(request):
        return request.headers.get("cookie") or ""

    port = app.bind_to_any_port("127.0.0.1")
    th = threading.Thread(target=app.listen_after_bind)
    th.start()
    time.sleep(0.05)
    try:
        yield f"http://127.0.0.1:{port}"
    finally:
        app.stop()
        th.join()


NETSCAPE = (
    "# Netscape HTTP Cookie File\n"
    "127.0.0.1\tFALSE\t/\tFALSE\t0\tsession\t1\n"
    "127.0.0.1\tFALSE\t/app\tTRUE\t4102444800\tlasting\t2\n"
    "#HttpOnly_.example.com\tTRUE\t/\tFALSE\t4102444800\tsid\t42\n"
)


def test_a_jar_loads_and_saves_the_netscape_format(tmp_path):
    source = tmp_path / "in.txt"
    source.write_text(NETSCAPE)
    jar = CookieJar()
    assert len(jar) == 0
    assert jar.load(source) == 3  # a pathlib.Path is fine, like everywhere else
    assert len(jar) == 3
    by_name = {c["name"]: c for c in jar.cookies()}
    assert by_name["session"]["expires"] is None and by_name["session"]["host_only"] is True
    assert by_name["lasting"] == {"name": "lasting", "value": "2", "domain": "127.0.0.1", "path": "/app", "expires": 4102444800,
                                  "secure": True, "http_only": False, "host_only": True}
    assert by_name["sid"]["http_only"] is True and by_name["sid"]["host_only"] is False and by_name["sid"]["domain"] == "example.com"

    out = tmp_path / "out.txt"
    jar.save(str(out))
    again = CookieJar()
    assert again.load(out) == 3
    assert sorted(c["name"] for c in again.cookies()) == ["lasting", "session", "sid"]
    jar.clear()
    assert len(jar) == 0


def test_loading_a_file_that_is_not_there_raises_oserror(tmp_path):
    with pytest.raises(OSError):
        CookieJar().load(tmp_path / "missing.txt")
    with pytest.raises(OSError):
        CookieJar().save(tmp_path / "no_such_folder" / "x.txt")


def test_remove_session_cookies_and_remove_expired(tmp_path):
    source = tmp_path / "in.txt"
    source.write_text(NETSCAPE)
    jar = CookieJar()
    jar.load(source)
    jar.remove_session_cookies()
    assert sorted(c["name"] for c in jar.cookies()) == ["lasting", "sid"]
    jar.remove_expired()  # nothing has expired
    assert len(jar) == 2


def test_a_client_keeps_and_sends_the_cookies_of_its_jar():
    jar = CookieJar()
    with running() as url:
        client = httpp.Client(url, cookie_jar=jar)
        assert client.get("/who").text == ""
        client.get("/set")
        assert len(jar) == 1
        assert client.get("/who").text == "sid=abc"
        assert client.cookie_jar is not None and len(client.cookie_jar) == 1  # the same jar, seen through the client
        assert client.clone().get("/who").text == "sid=abc"                   # shared, not copied
        assert client.make_request("/who").run().text == "sid=abc"
        assert httpp.Client(url).get("/who").text == ""                       # a client without a jar sends nothing


def test_a_client_without_a_jar_has_none_and_a_wrong_type_is_refused():
    assert httpp.Client("http://127.0.0.1:1").cookie_jar is None
    with pytest.raises(TypeError):
        httpp.Client("http://127.0.0.1:1", cookie_jar="cookies.txt")


def test_a_request_takes_a_jar_and_follows_the_cookie_of_a_redirect():
    jar = CookieJar()
    with running() as url:
        assert httpp.Request(url + "/login", max_redirects=5, cookie_jar=jar).run().text == "sid=abc"
        assert len(jar) == 1
        request = httpp.Request(url + "/who")
        assert request.cookie_jar(jar) is request  # a builder: it returns itself
        assert request.run().text == "sid=abc"
        assert httpp.Request(url + "/who").cookie_jar(jar).cookie_jar(None).run().text == ""  # None turns it off again
        assert httpp.Request(url + "/who", cookies={"sid": "mine"}, cookie_jar=jar).run().text == "sid=mine"  # the given cookie comes first


def test_an_async_client_takes_a_jar():
    jar = CookieJar()

    async def main(url):
        async with httpp.AsyncClient(url, cookie_jar=jar) as client:
            await client.get("/set")
            seen = (await client.get("/who")).text
            return seen, client.cookie_jar is not None and len(client.cookie_jar)

    with running() as url:
        assert asyncio.run(main(url)) == ("sid=abc", 1)


def test_a_download_sends_the_cookies_of_the_jar(tmp_path):
    jar = CookieJar()
    with running() as url:
        httpp.Client(url, cookie_jar=jar).get("/set")
        out = tmp_path / "who.bin"
        assert httpp.Download(url + "/who", str(out)).enable_progress(False).cookie_jar(jar).run().ok
        assert out.read_text() == "sid=abc"
