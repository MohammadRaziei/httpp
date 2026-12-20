<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="https://raw.githubusercontent.com/MohammadRaziei/httpp/master/docs/site/static/img/logo-dark.svg">
  <img src="https://raw.githubusercontent.com/MohammadRaziei/httpp/master/docs/site/static/img/logo.svg" alt="httpp" height="72">
</picture>

**A lightweight HTTP client and server for Python and C++: one `pip install`, no system dependencies.**

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE.txt)
[![Python 3.9+](https://img.shields.io/badge/Python-3.9+-blue.svg)](https://www.python.org/)
[![C++17](https://img.shields.io/badge/C++-17-blue.svg)](https://en.cppreference.com/w/cpp/17)
[![CMake 3.21+](https://img.shields.io/badge/CMake-3.21+-blue.svg)](https://cmake.org/)
[![Status: alpha](https://img.shields.io/badge/status-alpha-orange.svg)](#status)

</div>

```python
from httpp import Server

app = Server()

@app.get("/hello/{name}")
def hello(name):
    return f"hello {name}"

app.listen("127.0.0.1", 8000)   # that's it, no separate server process needed
```

`pip install httpp` gives you a Python package, a command-line tool, and a compiled C++ library with
headers and a CMake config. Every third-party component is built from source, so nothing has to be
installed system-wide (no `apt`, `brew` or `choco`).

## Contents

- [Features](#features)
- [Install](#install)
- [Python](#python) (the client is under [Sessions and async](#sessions-and-async))
  - [Serving: routes](#serving-routes) · [Handler reference](#handler-reference) · [`def` or `async def`](#def-or-async-def) · [Routers](#routers) · [Forms and uploads](#forms-and-uploads) · [`response` and background work](#the-response-argument-and-background-work) · [Streaming and files](#streaming-and-files) · [File browser](#a-read-only-file-browser) · [Settings](#settings) · [Hooks and error handling](#hooks-and-error-handling) · [Free-threaded Python](#free-threaded-python-313t-314t) · [Command line](#command-line) · [Running the server](#running-the-server) · [Sessions and async](#sessions-and-async) · [Testing your app](#testing-your-app) · [TLS](#tls-https-wss) · [Middleware](#middleware)
- [C++](#c) · [A program with a command line](#a-program-with-a-command-line) · [`.env` files](#env-files)
- [Build from source](#build-from-source)
- [Status](#status)
- [Logging](#logging)
- [License](#license)

## Features

- **Client and server in one library.** Most lightweight HTTP libraries only do one side.
- **Decorator-style routing in Python**, in the spirit of Flask and FastAPI: path parameters, typed
  conversion, JSON responses, `async def` handlers.
- **Built-in server, no ASGI/WSGI.** Plain `def` and `async def` handlers run on httpp itself: `def` handlers on a worker pool,
  `async def` handlers on an asyncio event loop, plus `@app.websocket` and `on_startup` / `on_shutdown`. The routing API follows
  FastAPI's, so moving an app over takes little rewriting. The price: no third-party ASGI/WSGI apps or middleware
  (`add_middleware` takes the classes of `httpp.middleware` only). Why, and what is measured: [No ASGI or WSGI](docs/site/docs/no-asgi.mdx)
  and [Speed](#running-the-server).
- **Real async.** `async def` handlers run on an asyncio event loop and release their
  worker thread while they `await`. Idle connections wait in an event loop too (epoll, kqueue or IOCP,
  via [Asio](https://think-async.com/Asio/)), so thousands of slow or idle requests cost
  almost no threads.
- **Python, C++ and a CLI from the same wheel.** One binary core, three front ends.
- **HTTP and HTTPS** on the client (mbedtls, vendored).
- **WebSocket server** in both languages: `server::route_ws` in C++ (callbacks on the I/O thread, thread-safe sends, a bounded send
  queue) and `@app.websocket` with `async def` in Python.
- **Hooks, streaming and files** on the server: `before_request` / `after_request`, error and exception
  handlers, generators as streamed bodies, files sent from disk, cookies and redirects.
- **A client with a real error model**: `res.json()`, `res.error`, `raise_for_status()`, typed
  exceptions, sessions, an `AsyncClient`, timeouts, redirects, TLS verification.
- **Downloads** that can resume, with a tqdm-style progress bar (drawn on stderr, so piped output
  stays clean). The features above exist in both C++ and Python, with similar APIs.
- **A modern `curl`**: `httpp curl URL...` covers the everyday flags (`-X -H -d --data-binary -o -O -f -s -S -i -I -v -L -m -u -A -e -w -T -F -D -d @file --compressed --retry`, several URLs) and uses curl's exit codes ([guide](docs/site/docs/client/curl-command.mdx)); in C++ the same job is `httpp::request`, in Python `httpp.Request`.
- **No system dependencies.** Nothing to install system-wide; the only build-time download is the
  header-only Asio (about 3 MB, pinned by hash), which can be supplied locally instead.

## Install

```bash
pip install httpp
```

Requires Python 3.9 or newer. Building the C++ side on its own needs CMake 3.21+ and a C++17 compiler
(see [Build from source](#build-from-source)).

## Python

This part is about the Python package: the server first, then the client (`Client`, `Request`, `Download`: see
[Sessions and async](#sessions-and-async)), the command line and testing. The C++ API has [its own section](#c).

### Serving: routes

Register handlers with decorators, then call `listen()`:

```python
import asyncio
from httpp import Server

app = Server()

@app.get("/hello/{name}")
def hello(name):
    return f"hello {name}"

@app.get("/square/{n}")
def square(n: int):                    # annotate as int/float to get a converted value
    return {"n": n, "square": n * n}   # dict/list -> JSON

@app.post("/items")
def create_item(request):              # ask for `request` by name
    return {"got": request.json()}, 201, {"Location": "/items/1"}

@app.get("/slow")
async def slow():                      # async handlers: no thread is held while awaiting
    await asyncio.sleep(1)
    return "done"

app.listen("127.0.0.1", 8000)
```

All of `get`, `post`, `put`, `patch` and `delete` are available, and `route()` takes a list of methods
(`@app.route("/thing", methods=["PUT", "PATCH"])`). Register routes **before** calling `listen()`.

Static files can be served next to your routes:

```python
app.serve_directory("/static", "./public")
httpp.Directory("./public", index=False, show_hidden=False).mount(app, "/assets")   # with settings
```

### Handler reference

A handler may declare any of its path parameters by name, plus `request`. It returns one of:

| Return value | Response |
|---|---|
| `str` | `200`, `text/plain; charset=utf-8` |
| `bytes` | `200`, `application/octet-stream` |
| `dict` / `list` | `200`, `application/json` |
| `None` | `200`, empty body |
| `(body, status)` | same, with your status code |
| `(body, status, headers)` | same, with extra headers: a dict, or a list of `(name, value)` pairs when a name repeats, e.g. several `Set-Cookie` (a `Content-Type` you set wins) |
| a generator / async generator | `200`, sent in chunks as it produces `str` or `bytes` pieces (see [Streaming and files](#streaming-and-files)) |
| `httpp.file(path)` | `200`, the file streamed from disk, `Content-Type` guessed from its extension |

The `request` object:

| Attribute | Meaning |
|---|---|
| `method`, `path` | HTTP method and path |
| `body` / `text` / `json()` | raw bytes, decoded text, parsed JSON |
| `headers` | `dict`, names lower-cased (`request.headers["x-token"]`) |
| `query` | `dict` of `?a=1` parameters |
| `path_params` | `dict` of captured path parameters (all `str`) |
| `cookies` | `dict` parsed from the `Cookie` header (first value wins) |

For repeated headers or query names the first value wins.

Error behavior:

- Return a status yourself for expected failures: `return {"error": "not found"}, 404`.
- A path parameter annotated `int`/`float` that does not parse answers **422** automatically.
- An uncaught exception answers a generic **500**; the traceback goes to stderr, never to the client.
  `@app.exception_handler(...)` and `@app.error_handler(...)` let you shape these answers (see
  [Hooks and error handling](#hooks-and-error-handling)).
- A response header whose name or value contains a line break is refused (a 500), never sent.

### Typed parameters and models

A handler can declare its arguments the way FastAPI's do, and httpp works out where each one comes from. The same plan feeds the OpenAPI document, so what the document says is what the server does:

- a name that is in the path is a path parameter;
- any other argument whose hint is a scalar (`int`, `str`, `Optional[int]`, `Literal`, `Enum`, ...) or a list, set or tuple of scalars is a query parameter;
- anything else (a model, a dataclass, a `dict`, a list of models) is the JSON request body;
- `request` is the request itself.

`Query()`, `Path()`, `Header()`, `Cookie()` and `Body()` (as a default or inside `Annotated`) override the guess and add constraints and documentation; `Depends()` runs another function first and passes its result. Input that fails its checks answers **422** with a `{"detail": [...]}` body, as FastAPI does.

```python
from httpp import Server
from httpp.models import BaseModel, Field

app = Server()

class Item(BaseModel):
    name: str = Field(min_length=1)
    price: float = Field(gt=0)
    tags: list[str] = []

@app.post("/items", response_model=Item)
def create(item: Item):
    return item
```

`httpp.models` is a small Pydantic-v2-shaped model layer, so this code runs without Pydantic installed. It has `BaseModel`, `Field`, `ConfigDict`, `field_validator`, `model_validator`, `model_dump`, `model_dump_json`, `model_validate`, `model_validate_json`, `model_copy` and `model_json_schema`. Field types and constraints, defaults and `default_factory`, aliases, nested models, `Optional`, `Union`, `Literal`, `Enum`, containers and dataclasses are supported, and so are before and after validators and `model_config` (`extra`, `populate_by_name`, `from_attributes`, `str_strip_whitespace`). A real Pydantic model also works wherever a model is accepted, and `tests/python/test_models_vs_pydantic.py` runs the same models against both. Not supported: `validate_assignment`, computed fields, private attributes, custom serializers, strict mode and generic models. Request bodies are always JSON here (forms and files are read with `Form()` and `File()`, see [Forms and uploads](#forms-and-uploads)).

### `def` or `async def`

Use `def` for CPU work and for blocking libraries (a database driver, `requests`, `time.sleep`). It
runs on a pool thread, which is the faster path when the handler does nothing slow. Use `async def`
when the handler mostly waits on the network and you can `await` it.

An `async def` handler with no `await` at all (and no `Depends`) skips the hop to the event loop thread when the server is idle
enough: it runs right on the I/O thread, while the loop thread sleeps and no `def` handler runs (Python 3.12+). It gives the same
answers as before; it only makes such handlers about 30 percent cheaper. A handler that awaits always runs on the loop thread.

The difference shows when handlers wait. With a 10 ms wait per request (2 cores, Python 3.13, one
run; see `benchmarks/io_bench.py`):

| connections | 32 | 128 | 512 |
|---|---|---|---|
| `def` with `time.sleep` | 3.0k req/s | 3.1k | 3.2k |
| `async def` with `asyncio.sleep` | 2.8k req/s | 10.2k | 32.5k |

A blocking `def` handler holds one pool thread (about 32) for the whole wait, so throughput stops at
roughly 3k req/s and latency grows with the load. A waiting coroutine holds no thread, so `async def`
keeps scaling. Never call a blocking function inside `async def`: it stalls the shared event loop
for every request.

### Routers

Group routes under a shared prefix and add them to a server with `include()`. The same idea exists in C++
(`httpp::router`, `server::include`), with the same rules:

```python
from httpp import APIRouter, Server

users = APIRouter("/users", tags=["users"])

@users.get("/{user_id}")
def one(user_id: int):
    return {"id": user_id}

api = APIRouter("/api")
api.include(users)            # GET /api/users/{user_id}

app = Server()
app.include(api, "/v1")       # GET /v1/api/users/{user_id}  (include_router is the same method)
```

The order is: outer prefix, the router's own prefix, then the route's path. A route path `/` under a prefix is the
prefix itself (`/users`, never `/users/`). Prefixes are joined once, when `include()` runs, so a request costs the same as
with plain `@app.get(...)`. A router is not kept by the server: routes added to it afterwards are not on the server.
WebSocket routes work the same way (`@users.websocket("/ws/{room}")`, C++: `router::route_ws`), and a WebSocket handler may use `Depends` (for example to check a token before the upgrade).

### The `response` argument and background work

A handler that declares an argument called `response` gets a mutable object, the Python side of the C++ `response&`.
What you set is added to the answer; the handler still returns the body:

```python
from httpp import BackgroundTasks

@app.post("/signup")
def signup(request, response, tasks: BackgroundTasks):
    response.status = 201                       # wins over a status the handler returns
    response.add_header("X-Trace", "abc")
    response.set_cookie("sid", "token")
    tasks.add_task(send_welcome_mail, "a@b.c")  # runs after the answer was written
    return {"ok": True}
```

`tasks` is found by its annotation (`BackgroundTasks`), any name works. Tasks run in order on a worker thread after the
answer was written, so the client never waits for them; an `async def` task is awaited on the shared event loop. A task
that raises is printed and the next one still runs. If the handler raises, no task runs. Both are available to
routes only, not to dependencies.

Underneath there is one job per answer, `response.after_send` (C++: `res.after_send = [] { ... };`), which you can set
yourself. It never runs when the answer was never sent (the server stopped first).

### Forms and uploads

`request.form()` returns a `FormData` for an `application/x-www-form-urlencoded` or `multipart/form-data` body (any other
`Content-Type` gives an empty one). C++ parses it, and only when you ask. In C++ it is `req.form()` with the same names:

```python
@app.post("/upload")
def upload(request):
    form = request.form()            # a malformed body answers 400 by itself
    doc = form.file("doc")           # an UploadFile: filename, content_type, data, size, text(), save(path)
    return {"who": form.field("who"), "tags": form.getlist("tag"), "name": doc.filename, "size": doc.size}
```

Or declare what you need, like FastAPI. These are converted and checked like query parameters (a bad one answers **422**,
`loc` starting with `"body"`), and they appear in the OpenAPI document as a form body:

```python
from httpp import File, Form, UploadFile

@app.post("/profile")
async def profile(name: str = Form(), age: int = Form(18), avatar: UploadFile = File(), extra: list[UploadFile] = File(None)):
    ...
```

`File()` can also be annotated `bytes`. The whole body is in memory: size it with `max_body` (default 100 MiB). `filename` is what the
client sent, cut to its last path component; never build a disk path from it unchecked. At most 1024 parts and 8 KiB of headers per part.
`UploadFile.read()` is not there: the data is already in `data` (no `await` needed).

Sending a file from the client is `Request.file()` (C++ `request::file()`): the file is read from disk while it is sent, so its size is not limited by memory ([guide](docs/site/docs/client/upload.mdx)):

```python
res = httpp.Request(url).field("who", "ada").file("doc", "report.pdf").progress(lambda sent, total: print(sent, total)).run()
httpp.Request(url).body_file("backup.tar").run()   # PUT the whole file
```

From the command line: `httpp curl -F who=ada -F doc=@report.pdf URL`, and `-T file` streams too.

### Streaming and files

```python
import asyncio, httpp

@app.get("/events")
async def events():
    async def pieces():
        for n in range(3):
            await asyncio.sleep(1)
            yield f"data: {n}\n\n"            # str or bytes
    return pieces(), 200, {"Content-Type": "text/event-stream"}

@app.get("/report")
def report():
    return httpp.file("/srv/reports/latest.pdf")      # streamed from disk, length known

@app.get("/old")
def old():
    return httpp.redirect("/new", 301)                # default status 302

@app.get("/login")
def login():
    return "welcome", 200, [httpp.set_cookie("session", token, max_age=3600, same_site="lax"),
                            httpp.set_cookie("theme", "dark", http_only=False)]
```

- A **generator** (or **async generator**, in a plain or an `async def` route) is sent chunked, one
  piece at a time, so the whole body never sits in memory. Without a `Content-Type` of yours it is
  `text/plain; charset=utf-8`. A generator that raises midway **drops the connection**: the client sees a
  truncated body rather than a clean end, and the traceback goes to stderr. If the client hangs up, the
  generator is released.
- `httpp.file(path)` takes an optional `content_type`. A missing or unreadable file answers **404**.
  `path` is trusted: never build it from user input (path traversal); use `serve_directory` for that.
- `httpp.set_cookie` defaults to `Path=/; HttpOnly`, like the C++ helper. A name or value that is not
  cookie-safe raises `ValueError` (percent-encode spaces, quotes, commas and semicolons yourself).

### A read-only file browser

```python
from httpp import FileBrowser

FileBrowser("/srv/shared", title="Shared", theme=FileBrowser.Theme.DARK, accent="#2a7de1").mount(app, "/files")
# or chained: FileBrowser("/srv/shared").title("Shared").show_hidden(False).mount(app, "/files")
```

The same in C++ (a builder with enums; a bad accent or `max_entries` throws at the setter):

```cpp
httpp::file_browser("/srv/shared")
    .title("Shared")
    .theme(httpp::file_browser::theme_mode::dark)
    .accent("#2a7de1")
    .mount(server, "/files");
```

```
httpp browse ~/Downloads --port 8000 --theme auto
```

### Reverse proxy

`httpp::reverse_proxy` passes everything under a base path to another HTTP server and streams the answer back, piece by piece, without reading the upstream faster than the client takes it
(Server-Sent Events and large downloads work). It is a mountable part like the others, in C++ and in Python (`httpp.ReverseProxy("http://127.0.0.1:9000").timeout(30).mount(app, "/api")`):

```cpp
httpp::server srv;
srv.get("/api/health", [](const httpp::server_request&, httpp::response& res) { res.body = "ok"; }); // a route wins over the proxy
httpp::reverse_proxy("http://127.0.0.1:9000").timeout(30).mount(srv, "/api");
```

`/api/users?x=1` is asked of the upstream as `/users?x=1`; a path in the upstream URL goes in front. Hop-by-hop headers are dropped, `X-Forwarded-For`, `-Proto` and `-Host` are set, an upstream that cannot
be reached is a 502 and one that is too slow a 504. A WebSocket goes through too (a byte pipe in both directions, frames are not parsed; `idle_timeout()` closes a silent one), and a request that comes back to a proxy is refused with 508. Streaming of the request body is not done yet. See `include/httpp/reverse_proxy.hpp` and ADR-0141.

Lists folders, opens text and images, downloads files; nothing can be written, renamed or deleted. The folder you give is a ceiling:
`..`, absolute paths and symlinks that leave it are refused, dotfiles are hidden (404 too) unless `show_hidden=True` / `--hidden`, `show_dates=False` / `--no-dates` removes every file time (the Modified column, `mtime`, `Last-Modified`, `ETag`, ZIP dates), and html, svg and
other active types are downloads, but html and svg are rendered by "Open raw", sandboxed so no script runs (`safe_mode=True` / `--safe` makes them downloads too). A folder is cut at `max_entries` (5000). With `zip=True` (on in `httpp browse`, `--no-zip` turns it off) the page selects files (checkboxes, a dragged rectangle, Ctrl+A), has its own right-click menu, and downloads the selection or a folder as one streamed, uncompressed ZIP (Zip64, UTF-8 names). It has **no login**: it listens on 127.0.0.1 by default, and for anything
else put a `before_request` hook in front of it. A bad option or folder raises `ValueError`.

### Settings

```python
app = Server(threads=8, read_timeout=10, max_body=5_000_000, handler_timeout=30)
```

| Argument | Meaning (leave it out to keep the default) |
|---|---|
| `threads`, `max_threads` | worker threads for plain `def` handlers: `threads` are kept, up to `max_threads` are used under load. Default: about one per core, at least 8, growing to 4x that |
| `read_timeout`, `write_timeout`, `keep_alive_timeout` | seconds to read a request, write a response, keep an idle connection (default 5 each) |
| `keep_alive_max` | requests served per connection (default 1000, `0` = no limit) |
| `max_body` | largest request body in bytes, refused above it with a **413** (a client still sending a huge body may see the connection closed instead); default 100 MiB, `0` = no limit |
| `max_form_body` | the same for an `application/x-www-form-urlencoded` body, which is split into many small strings (default 1 MiB, `0` = only `max_body` applies). A query string or form with more than 1024 pairs is refused with a **400** |
| `header_timeout` | seconds the whole request head (request line and headers) may take, however slowly it is dripped (default 10, `0` = no limit): the slowloris guard. |
| `body_timeout` | the same guard for the request body, counted from the end of the head (default 120, `0` = no limit) |
| `compression` | gzip text answers (`text/*`, JSON, XML, JavaScript, SVG) of at least this many bytes, for clients that send `Accept-Encoding: gzip` (default: off). `compression_level` is 1 (fastest, default) to 9. Files, streams and already encoded bodies are left alone; a `Vary: Accept-Encoding` header is added |
| `io_threads` | I/O threads sharing the port (default 1; not on Windows). On a free-threaded Python each also gets an asyncio loop of its own |
| `max_connections` | open connections allowed at once; one more gets a **503** and is closed (default 10000, `0` = no limit) |
| `handler_timeout` | seconds an `async def` handler may take (default **60**, `None` = never): after that the coroutine is **cancelled** and the client gets a **504** |

`handler_timeout` only covers `async def` handlers: a plain `def` handler cannot be cancelled. The time
spent streaming the body afterwards is not counted. The same settings exist as methods
(`app.read_timeout(10)`, ...), each returning `app`, mirroring the C++ `httpp::server`.

### Hooks and error handling

```python
@app.on_startup
def starting():
    print("about to listen")

@app.before_request
def require_key(request):
    if request.headers.get("x-key") != "secret":
        return {"error": "forbidden"}, 403          # answers here; the route never runs

@app.after_request
def stamp(request, response):
    response.set_header("X-Served-By", "httpp")      # status and headers only

@app.error_handler(404)
def not_found(request):
    return {"error": "no such page", "path": request.path}

@app.exception_handler(ValueError)
def bad_value(request, exc):
    return {"error": str(exc)}, 400
```

- `before_request` returns `None` to carry on, or anything a route may return to answer right there.
  `after_request` gets a `ResponseHead` (`status`, `headers` as a list of pairs, plus `header()`,
  `set_header()`, `add_header()`); the body is not passed, because it may be a huge file or a stream.
- Both run for **every** request, static files and unknown paths included, and you can register several:
  they run in registration order. Hooks may be `async def`, but they hold their worker thread while they
  await. A hook that raises answers a **500**.
- `error_handler(404, ...)` dresses only errors **the server** makes itself (no such route, body too
  large, ...), never a response a route returned on purpose, and it keeps the original status unless
  you return another. A handler that raises leaves the plain error as it was.
- `exception_handler(Exc, ...)` runs when a route raises; the most specific class wins, the status
  defaults to 500, and an exception nobody handles is still the generic 500. A handler that raises
  itself is a generic 500 too.
- `on_startup` / `on_shutdown` (plain or `async def`) run around `listen()`: startup before the server
  listens, shutdown after it stopped, in reverse order. A failing startup hook stops the launch; a failing
  shutdown hook is logged and the others still run.

### Free-threaded Python (3.14t, 3.15t)

There are two kinds of wheel: a `cp39-abi3` wheel per platform for every ordinary Python 3.9+,
and version-specific `cp314-cp314t` / `cp315-cp315t` wheels for the free-threaded builds, which have no
stable ABI yet (it arrives with 3.15 as `abi3t`; we will move to it once Cython and
scikit-build-core support it). The extension declares itself free-threading compatible, so importing
httpp keeps the GIL off. On such an interpreter plain `def` handlers on the server's pool threads
are meant to run in parallel, in one process. What is verified so far: the whole Python test suite
and a mixed sync/async/client stress test pass on 3.14t with the GIL off, on a single-core machine.
Speed-up on several cores is measured once: on an Intel Core i7-13620H (the server on 8 logical CPUs, the load on the other 8, three rounds), a
CPU-bound `def` handler served about 71k requests per second on 3.14t and about 24k on 3.14 with the GIL, from one I/O thread (the work runs on the pool
threads). That is one machine and three rounds; the [Benchmarks](docs/site/docs/benchmarks.mdx) page has the rest. The classifier still says "Unstable".
Your own handler code must be thread-safe: shared dicts, counters and globals now really are
touched by several threads at once.

### Command line

`httpp` is a command that starts a native executable (`httpp/sdk/bin/httpp` inside the package; `bin/httpp` of a C++ SDK install runs on its own). The commands below need no Python and run without the GIL:

```sh
httpp server ./site --port 8000          # serve a directory (dot names answer 404 unless --hidden; --no-dates sends no file times)
httpp browse ~/Downloads                 # read-only file browser (see below)
httpp server ./site --ssl-certfile cert.pem --ssl-keyfile key.pem   # https; browse takes the same options
httpp download https://example.com/f.zip -o f.zip --retry 3   # also after a timeout or a 5xx, with the same flags as curl
httpp curl https://example.com/api -X POST -H "X-Key: 1" -d "a=1"
httpp curl https://example.com -L -i -m 10   # follow redirects, print status and headers, give up after 10 s (also -I, -v, -f, -u user:password)
httpp curl https://example.com/a.zip -L -O --retry 3   # save as a.zip, try again up to 3 times after a timeout or a 5xx
```

Commands that run your Python code go behind `py`; everything after `py` goes to Python as typed. They exist in the Python install (`pip install httpp`); the native `bin/httpp` of an SDK install says so and exits with 2:

```sh
httpp py run main:app --reload           # was `httpp run main:app`
httpp py path --include-dir
```

### Running the server

`app.run()` is the launcher: `python app.py` is all it takes. The same app also runs from the shell
with `httpp py run main:app`.

```python
if __name__ == "__main__":
    app.run(host="0.0.0.0", port=8000)     # defaults: 127.0.0.1, 8000
```

```sh
httpp py run main:app --host 0.0.0.0 --port 8000
httpp py run main:app --workers 4             # four processes sharing the port (Linux only)
httpp py run main:app --workers auto          # one per usable CPU
httpp py run main:app --reload                # development: restart when a .py file changes
httpp py run main:app --env-file .env           # read a .env file before the app is imported (a variable that is already set is kept)
```

- `run()` stops on **Ctrl+C or SIGTERM**, gracefully: the port closes at once, requests in progress finish (they are answered with
  `Connection: close`), then `on_shutdown` hooks run. `--shutdown-timeout SECONDS` (`run(shutdown_timeout=...)`, default 10) is how long
  that may take before what is still open is cut; a second Ctrl+C cuts at once. `app.shutdown(grace)` / `server::shutdown(grace)` do the same from code.
- **`--reload` is for development.** The app runs in a child process; when a file matching `--reload-pattern` (repeatable, default `*.py`) under
  `--reload-dir` (repeatable, default the current directory) changes, the child is stopped (1 second grace) and a new one starts, so the new code is
  imported fresh. A syntax error leaves the watcher waiting for the next save. It needs an import string and one worker, and it polls the files
  (hidden directories, `__pycache__`, `node_modules` and virtual environments are skipped), so it works the same on every OS.
  `httpp.run(app_or_"module:attr", ...)` is the same function; `listen()` stays as the low-level call.
- **`--workers N` (`workers=N`) is how you get past the GIL.** Python code in a handler needs the GIL
  whatever the server does, so one process runs at most one handler's Python at a time. N processes
  each have their own GIL and share one port (`SO_REUSEPORT`; the kernel spreads connections). Each
  worker is a fresh process that imports the app itself, which is why `workers > 1` needs an import
  string (`"main:app"`), like uvicorn and gunicorn; module-level state is therefore per worker.
  Linux only for now. If a worker dies, the supervisor starts a new one (at once the first time, then
  after 0.5, 1, 2 and 4 seconds while it keeps dying right after it starts); a worker that keeps dying
  that way stops the whole group with exit code 1, so a broken app or a busy port is not hidden. If the
  supervisor itself is killed, even with SIGKILL, the kernel sends SIGTERM to its workers.
- `workers="auto"` / `--workers auto` starts one worker per CPU the process can use: its affinity mask,
  capped by a container CPU quota (rounded down, at least 1). It runs a single process on one CPU, off
  Linux, and when `app` is an object rather than an import string (it says so).
- `reuse_port=True` / `--reuse-port` lets separately started httpp processes share a port the same way.
  It is off by default, because it also lets an unrelated process of the same user bind the port silently.

- It blocks until `stop()` is called or you press **Ctrl+C**.
- It raises `OSError` if the address cannot be bound (for example, the port is already taken).
  Two httpp servers cannot share a port unless both set `reuse_port` (above).
- Plain `def` handlers run on the server's thread pool (see [Settings](#settings)), so a handler that
  blocks holds its thread for as long as it blocks.
- `async def` handlers run on **one shared asyncio event loop** (a background thread, started when the
  server starts listening; a free-threaded Python runs one loop per I/O thread instead, see
  [ADR-0024](docs/adr/0024-io-threads-and-defaults.md)). The server's I/O thread parses the request, matches the route and queues it
  for the loop right there, without taking the GIL and without a thread-pool hop (a `before_request` hook,
  which may block, still goes through the pool first). It pokes the loop through a socket, and the loop
  thread takes the GIL once per burst of requests, not once per request. Each request is one asyncio task,
  and a handler that does not take `request` never gets one built. While they `await`, no thread is held,
  so far more requests can be in flight than there are threads. With the GIL every request shares the same
  loop, so loop-bound objects (an `aiohttp.ClientSession`, an async DB pool) can be created once and reused;
  on a free-threaded Python each loop needs its own. A blocking call inside an `async def` handler blocks
  **every** async request on its loop: all of them with the GIL, and those of the same I/O thread on a
  free-threaded Python.
- **Speed.** `benchmarks/` measures requests per second with `oha` against uvicorn (a bare ASGI app, uvloop,
  httptools, one worker) and against FastAPI on uvicorn. In the published run (CPython 3.14, a laptop with a Core
  i7-13620H, the server on 8 CPUs and the load generator on 8 others, 64 connections), with one I/O thread, the
  like-for-like setting against one uvicorn event loop, `def` and `async def` routes did 2.8 to 3.3 times the
  requests per second of bare uvicorn on `hello` (a constant answer) and `json` (a path parameter and a JSON
  body), and 11 to 15 times FastAPI, on both the GIL and the free-threaded build. With more I/O threads `hello`
  reached 7.3 times (GIL) and 7.7 times (free-threaded) bare uvicorn. A CPU-bound `def` handler (about 60 µs of
  work) did 23 to 24 thousand requests per second on the GIL build and 58 to 71 thousand on the free-threaded
  build, against 20 and 18 thousand for bare uvicorn. A run is one machine on one day, so only comparisons
  inside one run mean anything, and how much of the gain is the missing ASGI layer, and how much the C++ engine,
  the thread pool and the routing, has not been measured. Tables for more servers and clients:
  [Benchmarks](docs/site/docs/benchmarks.mdx).
- **The server is event-driven** on every platform: all socket I/O (accepting, reading, keep-alive idle
  connections, timeouts, writing) runs on one Asio thread (epoll on Linux, kqueue on macOS, IOCP on
  Windows), and requests are parsed by llhttp. Idle connections cost no worker thread. A worker is used
  only while your handler (or a file/stream body piece) is actually running, never while waiting for the
  network. This also applies to async routes. Keep-alive works on every platform.

### Sessions and async

Requests made from asyncio code run on the library's own non-blocking network thread (Asio + llhttp, with
TLS and proxy support): no thread per request, keep-alive connections are pooled and reused, so thousands
can be in flight.

```python
import asyncio, httpp

async def main():
    # one request
    r = await httpp.Request("https://example.com/api").params({"q": "x"}).run_async()

    # many requests to one server; at most 16 in flight at once, the rest wait their turn
    async with httpp.AsyncClient("https://example.com", max_connections=16, headers={"X-Token": "abc"}) as c:
        replies = await asyncio.gather(*(c.get(f"/items/{i}") for i in range(1000)))

asyncio.run(main())
```

Redirects are off by default (`Request.max_redirects(n)` follows up to `n` hops and `0`, the default, none; -1 has no limit; `Authorization` and `Cookie`
are not sent to a different origin). `Request.connect_timeout(seconds)` limits the connect steps (lookup, connect, TLS handshake) separately from `timeout`. `Request`, `Download`, `Client` and `AsyncClient` take the settings as keywords with the names of the setters (`Request(url, method="PUT", timeout=10, bearer=token)`; `basic_auth=(user, password)`; `headers`, `params`, `cookies` are dicts), and `Client.header(name, value)` adds a default header. A cancelled `await` stops waiting, but the request itself keeps
running until it finishes. In C++: `request::run_async()` returns a `std::future`, or takes a callback
that runs on the network thread; `async_client` is the session form.

### Testing your app

```python
from httpp.testclient import TestClient

def test_items():
    with TestClient(app) as client:                      # startup hooks run here, shutdown hooks when the block ends
        r = client.post("/items", json={"name": "apple"})
        assert r.status_code == 200 and r.json()["name"] == "apple"
        assert client.get("/items/1", params={"q": "x"}).json()["id"] == 1
```

`TestClient(app)` serves the app on a free loopback port of its own and sends the requests through httpp's client, so routing, middleware, validation and gzip are the real ones.
It follows Starlette's interface: `get`, `post`, `put`, `patch`, `delete`, `head`, `options`, `request`; `params`, `headers`, `json`, `data` (a dict is a form), `content`, `cookies`, `auth=("user", "pw")`,
`follow_redirects` (on by default), `base_url` (default `http://testserver`, the `Host` the app sees). Cookies the server sets are kept and sent back (`client.cookies`).
A handler that raises with no exception handler for it is raised again in your test (`raise_server_exceptions=False` gives you the 500 instead). Without `with`, the first request starts the server and `client.close()` stops it.
`files=` sends multipart, and `client.websocket_connect("/ws")` gives a session with `send_text`, `receive_text`, `send_json` and friends. Not there: a mode without a socket.

### TLS (https, wss)

```bash
httpp py run main:app --port 8443 --ssl-certfile cert.pem --ssl-keyfile key.pem   # [--ssl-keyfile-password ...]
```

```python
app.tls("cert.pem", "key.pem")        # C++: server.tls(cert, key)
```

PEM files (certificate chain, leaf first; private key), TLS 1.2 and 1.3, no client certificates, no session resumption. The files are checked when you call it and are
not watched: restart after renewing. One port serves TLS or plain HTTP, never both; a plain request to a TLS port is dropped. `request.secure` / `request.scheme` tell a handler which one it got.
Behind a proxy that terminates TLS, `add_middleware(HTTPSRedirectMiddleware, trust_forwarded_proto=True)` redirects what arrived as plain http.

### Constant answers

A route whose answer never changes (a health check, a version, a `robots.txt`) can be kept in C++ and answered without calling Python at all:

```python
app.get_const("/health", "ok")
app.get_const("/version.json", '{"version": "1.2.3"}', content_type="application/json")
```

`body` is a `str` (UTF-8, `text/plain; charset=utf-8` unless you give a type) or `bytes`. No Python function runs and the GIL is not taken, so such a route costs what a static
file costs. It is listed in the OpenAPI document like any route (`summary`, `tags`, `status_code`, ... work). In C++: `server.get_const("/health", "ok")`.

### Middleware

```python
from httpp import Server, CORSMiddleware, TrustedHostMiddleware, GZipMiddleware

app = Server()
app.add_middleware(TrustedHostMiddleware, allowed_hosts=["example.com", "*.example.com"])
app.add_middleware(CORSMiddleware, allow_origins=["https://app.example.com"], allow_methods=["GET", "POST"],
                   allow_headers=["Authorization"], allow_credentials=True)
app.add_middleware(GZipMiddleware, minimum_size=1000)
```

The options are Starlette's. The work runs in C++ without the GIL: a CORS preflight is answered on the I/O thread and never reaches Python.
`before_request` hooks run after the middleware, `after_request` hooks before it. In C++: `httpp::cors().allow_origins({...}).install(server&)`,
`httpp::trusted_host({...}).install(server&)` (`httpp/middleware.hpp`), or your own pair of hooks with `server::use(before, after)`.
Authentication that needs no Python is middleware too: `BasicAuthMiddleware(users={"alice": "s3cret"})` and `BearerAuthMiddleware(tokens=["abc123"])` (an API key: `Authorization: Bearer abc123`),
and `RateLimitMiddleware`. A request without a valid credential is answered 401 in C++ and never reaches Python. In C++: `httpp::basic_auth()`, `httpp::bearer_auth().tokens({...})`
(both also take a `verifier` function that checks against your own store) and `httpp::rate_limit()`. The credentials are kept in memory in clear text and travel in clear text: use TLS.
Not supported: ASGI middleware. `HTTPSRedirectMiddleware` sends plain requests to the https address (see TLS below).

## C++

The Python package is the C++ library with bindings: the server, the client and downloads are the same code, and the names match
(`server`, `client`, `request`, `download`, `router`, `cookie`, ...). `pip install httpp` also installs the headers and a CMake
package, so a C++ program can use the library without building it; [Build from source](#build-from-source) is for working on httpp itself.

A server (`#include <httpp.h>` is the one header you need):

```cpp
#include <httpp.h>

int main() {
    httpp::server app;

    app.get("/hello/{name}", [](const httpp::server_request& req, httpp::response& res) {
        res.body = "hello " + req.path_param("name");
    });

    app.listen("127.0.0.1", 8000);  // blocks until app.stop()
}
```

A client, and a download:

```cpp
#include <httpp.h>

int main() {
    httpp::client client("127.0.0.1", 8000);
    httpp::response res = client.get("/hello/world");
    httpp::print(res.status, " ", res.body);  // 200 hello world

    // One call with a full URL, no host and port to split:
    httpp::print(httpp::client::fetch("http://127.0.0.1:8000/hello/world").status);

    httpp::download_result result = httpp::download("http://127.0.0.1:8000/hello/world", "hello.txt").run();
    httpp::print(result.status);  // 200; hello.txt now holds "hello world"
}
```

Build it with the package that `pip install httpp` put in your Python environment (`httpp::core` is the HTTP stack; `httpp::utils` is the base library without it: logging, `path`, the progress bar, SHA-256,
environment variables and `.env` files, terminal colors):

```cmake
cmake_minimum_required(VERSION 3.21)
project(app LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
execute_process(COMMAND ${Python3_EXECUTABLE} -c "import httpp; print(httpp.get_cmake_dir())"
                OUTPUT_VARIABLE httpp_DIR OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
find_package(httpp CONFIG REQUIRED)

add_executable(app main.cpp)
target_link_libraries(app PRIVATE httpp::core)
```

The rest of the API follows the Python names: hooks, routers, middleware, WebSocket routes (`server::route_ws`), cookies, uploads,
streaming, TLS, `request` with retries and `save_to`. Every topic has a C++ and a Python version in [`examples/`](examples/), which
`tests/python/test_examples.py` builds and runs, and the headers in [`include/httpp/`](include/httpp/) are commented. The same
`httpp` command that the wheel installs is a native program ([Command line](#command-line)).

`#include <httpp.h>` covers the server, the client and downloads. A few parts have a header of their own and are not in it:
`httpp/application.hpp`, `httpp/file_browser.hpp`, `httpp/reverse_proxy.hpp`, `httpp/swagger.hpp`, `httpp/middleware.hpp` and `httpp/utils.hpp`.

### A program with a command line

`httpp::application` is the `main()` of a server: it reads `argc` and `argv`, gives the program the options that every server has (the
same as `httpp server` and `httpp browse`, defined once), mounts the parts you hand it, and serves until Ctrl+C or SIGTERM.

```cpp
#include <httpp/application.hpp>
#include <httpp/swagger.hpp>

int main(int argc, char** argv) {
    httpp::application app("myapp", "A small service.");
    app.server().get("/ping", [](const httpp::server_request&, httpp::response& res) { res.body = "pong"; });
    app.mount(httpp::swagger("/openapi.json"));         // under the base its class declares: /docs
    app.mount(httpp::directory("public"), "/static");   // or under a base of your own
    return app.run(argc, argv);
}
```

`./myapp --port 9000 --log-level debug` and `./myapp --help` work with no more code. The options are `--host` (default `127.0.0.1`),
`--port`/`-p` (8000, `0` for a free port), `--ssl-certfile`, `--ssl-keyfile`, `--ssl-keyfile-password`, `--shutdown-timeout`,
`--log-level`, `--no-banner`, `--env-file` and `--help` (`--version` when the program called `version("1.2.3")`). On the default address
only this computer can reach the server, and only requests addressed to a loopback name are served (the guard of `httpp browse` against
DNS rebinding); `--host 0.0.0.0` turns both off. `run` returns the exit code for `main`: 0 for a normal stop, `--help` or `--version`,
1 when it could not start, 2 for a wrong command line.

Options of the program itself: `app.option("--db", db, "help")` (a `std::string`, `int` or `double` variable) and
`app.flag("--verbose", verbose, "help")`. Mountable parts (`directory`, `file_browser`, `swagger`, or a class of your own that derives from
`httpp::mountable`): `app.mount(part)` uses the base the class declares, `app.mount(part, "/base")` names one, and
`app.mount([&] { return httpp::file_browser(root); }, "/files")` takes a function that is called after the command line was read, so a part
can depend on an option. The whole page, with the tables, is [A program with a command line](https://mohammadraziei.github.io/httpp/docs/server/application/).

### `.env` files

`httpp::dotenv` (in `httpp/utils.hpp`, next to `httpp::env`) puts a `.env` file into the environment: `dotenv::load(dotenv::find())` reads the
nearest `.env` from the current folder upward, and a variable that is already set stays unless you pass `true` as the second argument.
`dotenv::parse(text)` gives the pairs without touching the environment. It reads `NAME=value`, `export NAME=value`, `#` comments, `'literal'`
and `"escaped\n"` values, and `${NAME}` and `${NAME:-default}`; a bad line throws `std::runtime_error` with its line number. `httpp::application`
takes `--env-file FILE`, and `app.dotenv()` also reads the nearest `.env`. In Python the same code is `httpp.dotenv` (`from httpp import dotenv`: `load`, `apply`,
`parse`, `find`; it also brings `os.environ` up to date), and `httpp py run main:app --env-file .env` reads the file before the app is imported.

## Build from source

Most dependencies are vendored (`llhttp`, unmodified) or git submodules
(`mbedtls`, `liburlparser`, `asio`). The full history of the `mbedtls` submodule is large; if you only need the source, clone
with `git clone --depth 1 --recurse-submodules --shallow-submodules`.

[Asio](https://think-async.com/Asio/) (header-only, used unmodified) is found in this order:
`-DHTTPP_ASIO_INCLUDE_DIR=<dir containing asio.hpp>`, then a copy in `src/third_party/asio` (for example a
git submodule), then it is downloaded at configure time (about 3 MB, pinned to 1.34.2 by SHA-256). Offline
builds should pass the first option. See [`src/third_party/README.md`](src/third_party/README.md#asio).

```sh
cmake -B build -G Ninja -DHTTPP_BUILD_TESTS=ON && ninja -C build   # the C++ library and its tests
build/tests/cpp/test_httpp_cpp
pip install .                                                       # the Python package
```

`httpp_utils` and `httpp_core` are shared libraries. `-DHTTPP_BUILD_SHARED_LIBS=OFF -DHTTPP_BUILD_PYTHON=OFF` builds them as static archives for a
program that links httpp into its own executable (it is refused together with the Python bindings; ADR-0138).

TLS (https, wss) comes from Mbed TLS. `-DHTTPP_WITH_TLS=OFF` leaves it out: a smaller, faster build that needs no Python packages at configure time. https and `server::tls()` then fail with a
message that says the build has no TLS; plain HTTP and WebSocket work as before (ADR-0140).

## Status

httpp is **alpha**: the API can still change between minor versions. Current limitations:

- Awaitable downloads (`Download.run_async`) still run on the event loop's thread pool; the server's hooks hold a worker thread while they await; a plain `def` handler cannot
  be cancelled by `handler_timeout`. Handler code is Python, so it still needs the GIL: `async def`
  handlers share one loop thread (a free-threaded Python has one per I/O thread), plain `def` handlers take the GIL on pool threads (set `threads=` to
  fit your blocking calls), and real parallelism needs `--workers` or a free-threaded Python (below).
- HTTP/1.1 only (the server speaks TLS, see the TLS section); a cancelled `await` stops waiting but the request itself
  keeps running until it finishes.
- Platforms: Linux (x86_64 and aarch64), macOS and Windows are built in CI, and the C++ tests and the Python tests run on each of them
  (on every push to master); the C++ tests also run under AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer on Linux (the Python
  extension does not). The author works on Linux, so a problem that shows only on the other platforms is likely to be found there first.
- Wheels: Linux x86_64 and aarch64 (manylinux_2_28 and musllinux_1_2 each), macOS universal2, and Windows x86 and x64, all for CPython.
  The aarch64 wheels are built on native Arm runners, and every wheel runs the Python test suite once against the installed package.
  PyPy is not supported: the extension is built against CPython's stable ABI (and, for free-threaded builds, its version-specific ABI).
  On any other platform pip builds from the source distribution, which needs CMake and Cython.
- cpp-httplib is no longer used: the server, the client (blocking and async) and downloads all run on our own
  engines (Asio + llhttp + mbedTLS).
- `httpp curl` is a subset of curl (no `-C`, no `--http2`); there is no libcurl-style C API.
- `--workers` is Linux only.

Issues and pull requests are welcome.

## Logging

Logging, `httpp::sformat` and `httpp::path` live in their own small library, `httpp::utils` (`libhttpp_utils`): link just that if you only want to log, without the HTTP stack.

The library logs through a private logger of its own (it never touches `std::clog` or your own logging). By default
warnings and errors go to stderr, e.g. a handler that throws with no exception handler installed.

```cpp
httpp::set_log_level(httpp::logging::level::debug); // trace, debug, info, warning (default), error, off (the one level type)
httpp::set_log_file("httpp.log");                    // instead of stderr; "" goes back
httpp::set_log_callback([](httpp::logging::level, const std::string& where, const std::string& message) { /* your logger */ });
```

```python
httpp.set_log_level("debug")       # same levels, as strings
httpp.set_log_file("httpp.log")
httpp.set_log_callback(lambda level, where, message: ...)   # called from library threads
```

A program (or another library) that logs through `httpp::logging` with its own loggers (`libspeech`, `libspeech.dsp.stft`, ...) can have
them go through Python's `logging` under the same names, with the C++ levels following the Python ones:

```python
httpp.bridge_logger("libspeech")                               # C++ "libspeech.dsp.stft" -> logging.getLogger("libspeech.dsp.stft")
logging.getLogger("libspeech.dsp").setLevel(logging.DEBUG)     # also from dictConfig and basicConfig
```


### Stream style and lazy lines

```cpp
auto& log = httpp::logging::get_logger("libspeech.dsp");
HTTPP_LOG(log, debug) << "frame " << n << " in " << path;   // streams; nothing is evaluated when debug is off
HTTPP_LOGF(log, debug, "frame %d in %s", n, name);          // printf style, same laziness
log.debug("frame %d", n);                                      // the method form still works (its arguments are always evaluated)
```

### Using `httpp_utils` from another wheel

A package that wants the logger registry, `httpp::sformat`, `httpp::path` or the progress bar without shipping the HTTP stack (for
example libspeech) depends on `httpp` at run time and does not bundle its own copy of `libhttpp_utils`:

- **Build:** `find_package(httpp REQUIRED PATHS "$(python -m httpp py --cmake-dir)")` and link `httpp::utils` only (not `httpp::core`).
- **Do not repair it into your wheel:** `auditwheel repair --exclude libhttpp_utils.so` (Linux) / `delocate-wheel --exclude libhttpp_utils` (macOS).
  A second copy would be a second logger registry and records would be lost.
- **Find it at run time:** an RPATH of `$ORIGIN/../httpp/sdk/lib` (`@loader_path/../httpp/sdk/lib` on macOS) on your extension, and `import httpp`
  before you load your extension (Windows has no RPATH: `import httpp` adds `httpp/sdk/bin` to the DLL search path).
- **Declare the dependency:** `httpp>=X,<Y` in your `pyproject.toml`. `HTTPP_UTILS_ABI_VERSION` / `httpp::utils_abi_compatible()` catch a header that
  does not match the library at run time (call it once at start; the linker and the loader already refuse a missing symbol, the number is for a changed layout).
- **Logs reach Python without any binding of yours:** log from C++ with `get_logger("libspeech.dsp")` and call `httpp.bridge_logger("libspeech")`.

## License

[MIT](LICENSE.txt)
