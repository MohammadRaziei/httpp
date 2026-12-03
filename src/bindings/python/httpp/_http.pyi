"""Type stubs for httpp._http (AsyncClient). The keywords are the ones of Client and of the compiled _AsyncClientCore."""

from collections.abc import Iterable, Mapping
from typing import Any

from typing_extensions import Self

from .httpp_python import CookieJar, Request, Response

_Path = str
_Headers = Mapping[str, str] | Iterable[tuple[str, str]]
_Params = Mapping[str, Any] | Iterable[tuple[str, Any]]
_Seconds = int | float

class AsyncClient:
    def __init__(
        self,
        base_url: str,
        *,
        max_connections: int = 8,
        headers: _Headers | None = None,
        timeout: _Seconds | None = None,
        max_redirects: int | None = None,
        connect_timeout: _Seconds | None = None,
        max_time: _Seconds | None = None,
        auto_compression: bool = True,
        basic_auth: tuple[str, str] | None = None,
        bearer: str | None = None,
        verify: bool = True,
        ca_file: str | None = None,
        proxy: str | None = None,
        retry: int | None = None,
        retry_delay: _Seconds | None = None,
        retry_connrefused: bool | None = None,
        cookie_jar: CookieJar | None = None,
    ) -> None: ...
    @property
    def cookie_jar(self) -> CookieJar | None: ...
    def clone(self) -> AsyncClient: ...
    def make_request(self, path: str, *, params: _Params | None = None) -> Request: ...
    async def send(self, method: str, path: str, *, params: _Params | None = None, headers: _Headers | None = None, data: str | bytes | None = None, json: Any = None, form: _Params | None = None, content_type: str | None = None) -> Response: ...
    async def get(self, path: str, *, params: _Params | None = None, headers: _Headers | None = None, data: str | bytes | None = None, json: Any = None, form: _Params | None = None, content_type: str | None = None) -> Response: ...
    async def head(self, path: str, *, params: _Params | None = None, headers: _Headers | None = None, data: str | bytes | None = None, json: Any = None, form: _Params | None = None, content_type: str | None = None) -> Response: ...
    async def options(self, path: str, *, params: _Params | None = None, headers: _Headers | None = None, data: str | bytes | None = None, json: Any = None, form: _Params | None = None, content_type: str | None = None) -> Response: ...
    async def post(self, path: str, *, params: _Params | None = None, headers: _Headers | None = None, data: str | bytes | None = None, json: Any = None, form: _Params | None = None, content_type: str | None = None) -> Response: ...
    async def put(self, path: str, *, params: _Params | None = None, headers: _Headers | None = None, data: str | bytes | None = None, json: Any = None, form: _Params | None = None, content_type: str | None = None) -> Response: ...
    async def patch(self, path: str, *, params: _Params | None = None, headers: _Headers | None = None, data: str | bytes | None = None, json: Any = None, form: _Params | None = None, content_type: str | None = None) -> Response: ...
    async def delete(self, path: str, *, params: _Params | None = None, headers: _Headers | None = None, data: str | bytes | None = None, json: Any = None, form: _Params | None = None, content_type: str | None = None) -> Response: ...
    async def aclose(self) -> None: ...
    async def __aenter__(self) -> Self: ...
    async def __aexit__(self, *exc: object) -> None: ...
