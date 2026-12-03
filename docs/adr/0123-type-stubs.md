# ADR-0123: Type stubs are written by hand and checked against the compiled modules

Status: implemented

## Context

httpp 0.10.0 shipped no `.pyi` files and no `py.typed`. A type checker saw the Cython classes (`Client`, `Request`, `Response`, `Download`, ...) as an untyped
extension module, so the first things a downstream project touches (`AsyncClient(base_url, *, max_connections=8, **client_options)`, `Response.status`,
`Response.error`, the fluent `Request` setters) had no signature. The project's `pyproject.toml` also said Python 3.8 to 3.12 and carried a leftover
`[tool.setuptools.package-dir]`, while the wheels start at cp39 (found while moving pip-size from aiohttp to httpp).

## Decision

- **Stubs are files in the package, next to the modules they describe** (`src/bindings/python/httpp/httpp_python.pyi`, `httpp_utils_python.pyi`, `_http.pyi`,
  `errors.pyi`), with a `py.typed` marker, and are installed into the wheel by the same rule as the `.py` files. `Self` comes from `typing_extensions`, which
  is read by the checker only (a stub is never run).
- **Written by hand, not generated.** pygixml generates its stub with `stubgen-pyx` from the `.pyx` at build time. That does not work here: `stubgen-pyx`
  0.3.0 stops with `'NoneType' object has no attribute 'name'` on the keyword-only marker `*,` (13 signatures in `cy/*.pxi`), and where it works it copies
  the untyped signatures (`def set_log_level(level):`), so the result carries no types. Here the types are the point: `Self` for the fluent setters,
  `Awaitable[Response]` for `run_async`, `str | None` for `Response.error`.
- **A test keeps them true** (`tests/python/test_typing.py`): `mypy.stubtest` compares every stub with the compiled module (renamed or missing members,
  wrong parameters), and `mypy --strict --warn-unused-ignores` checks a downstream program, including two lines that must be errors (an unused ignore
  means the stub lets a mistake through). What stubtest reports for any Cython module (pickling hooks, `__test__`, "disjoint base") is in
  `tests/python/stubtest_allowlist.txt`.
- **The module-level `__getattr__` in `httpp_python.pyi`** marks the stub as incomplete: the server core and the helpers of the Python layer are `Any`, so a
  name missing from the stub is not an error for a user.
- The metadata matches the wheels: `requires-python >= 3.9`, classifiers 3.9 to 3.15 (CPython, free-threaded), `Typing :: Typed`, a real description;
  the unused setuptools table is gone.

## Rejected alternatives

- **`stubgen-pyx` in the build.** See above; revisit when it handles `*,` and types come from annotations in the `.pxi` files.
- **Annotating the `.pxi` files.** Cython 3 reads `str`/`int` annotations as types and would change what is accepted at runtime (a `str` argument stops taking a
  `PathLike`), which is not what a stub is for.
- **`@disjoint_base` in the stubs.** It needs typing_extensions 4.15 or newer on the user's side; the allowlist costs nothing.

## Consequences

- A change to a public signature in a `.pxi` file needs the matching change in the stub; `test_typing.py` fails otherwise (when mypy is installed).
- Only the client side is typed in full. `Server` and the rest of the Python layer keep their own annotations (mostly none), now visible to checkers
  because of `py.typed`.
