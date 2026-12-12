# ADR-0134: `httpp.dotenv` for Python, and `httpp py run --env-file`

Status: written, built in a scratch directory (see Consequences)

## Context

After ADR-0129 to ADR-0131 the C++ side had `httpp::dotenv`, `httpp::application --env-file`, and `--env-file` on `httpp server` and `httpp browse`. `httpp py run` was the one program that serves without it, and Python had no
`.env` support of its own (`python-dotenv` is a third-party package). Two things make a plain binding wrong: the syntax would be implemented twice if Python had its own parser, and C++ changes the process environment while
`os.environ` is a copy that Python took at start, so a C++ `setenv` is invisible to `os.environ` and `os.getenv`.

## Decision

- **One implementation of the syntax: the C++ one.** `httpp_utils_python.pyx` binds `parse`, `apply`, `find` (and `env::get`, for the sync below) with small inline C++ helpers, as bytes in and out. The module links only `libhttpp_utils`,
  as the log part of the bindings does (ADR-0086), so importing it does not load the HTTP stack.
- **`httpp/dotenv.py` is the Python API**, `from httpp import dotenv`: `parse(text) -> dict`, `apply(text, override=False) -> int`, `load(path, override=False) -> bool`, `find(start=".", name=".env") -> Path | None`. The names and
  the rules are the C++ ones: a variable that is already set is kept unless `override`; `load` is `False` for a file that is not there; a malformed line changes nothing.
- **`os.environ` is brought up to date.** After the C++ `apply`, the keys the text names are read back from the process environment and written to `os.environ` (which calls `putenv` again, harmlessly). Without that step the
  variable would exist for C code and not for Python code.
- **Python's own errors.** A malformed line is a `ValueError` that names the line (`line 3: ...`), with the file name in front for `load`; anything else the C++ code reports stays a `RuntimeError`. `parse` returns a `dict`, so a key
  written twice keeps its last value, as the C++ rule says.
- **`httpp py run --env-file FILE`** loads the file before the app is imported, so a module can read the environment at import time. A missing or malformed file is exit code 1 and `httpp: error: ...` with no traceback, as the native
  commands do (ADR-0131). `--reload` and `--workers` need nothing more: the children inherit the environment. There is no autoload and no `run(env_file=...)` argument: `httpp.dotenv.load()` is one line, and the API of
  `httpp.run` stays as it is.

## Rejected alternatives

- **A Python parser.** Two implementations of one syntax drift apart; the C++ tests (`httpp_dotenv`) and the Python tests would each check only one of them.
- **Binding the C++ `load` and nothing else.** It sets the C environment and not `os.environ`, and `load` cannot say which keys it set.
- **`os.environ.update(parse(text))` for `apply`.** That ignores the "one value for the whole file" rule of ADR-0129 (an earlier line kept from the environment must be what a later `${}` sees).
- **`--env-file` as an option of `httpp.run()`.** It is a command line concern; Python code that wants a file calls `dotenv.load`.

## Consequences

- The extension module and a copy of `tests/python/test_dotenv.py` were built and run in a scratch directory (15 passed) with Cython 3.3.2 and g++ on Linux. `tests/python/test_run.py` (`--env-file` read before the import, a missing and a
  malformed file) was only compiled; it needs the wheel.
- `httpp_utils_python.pyi` lists the four private functions, so `stubtest` (ADR-0123) checks them.
- Windows: `os.fsencode` and the C++ `env::set` (ADR-0107) decide what a non-ASCII value looks like; nothing here was run there.

## Related

ADR-0086 (the utils bindings), ADR-0107 (`httpp::env`), ADR-0129 (`httpp::dotenv`), ADR-0131 (`--env-file` on the native commands).
