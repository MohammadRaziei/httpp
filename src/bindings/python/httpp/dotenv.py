"""`.env` files, the Python side of `httpp::dotenv` (httpp/utils.hpp, ADR-0129, ADR-0134). The syntax is read by the C++ code, so both languages agree:

    httpp.dotenv.load(httpp.dotenv.find())      # ./.env or the nearest one above it; False when there is none
    httpp.dotenv.load(".env.local", override=True)    # the file wins over what is already set
    httpp.dotenv.parse("A=1\\nB=${A}2\\n")        # {"A": "1", "B": "12"}; nothing is set

One assignment to a line: `NAME=value`, `export NAME=value`, `#` comments, `'literal'` and `"escaped\\n"` values, `${NAME}` and `${NAME:-default}`. A value
does not run over several lines (write `\\n` inside double quotes). A malformed line raises ValueError that names the line ("line 3: ...").

A variable that is already set is kept, unless `override` is true. `load` and `apply` change the process environment and `os.environ` (which Python
copied when it started, so setting the variable in C++ alone would not show in it).
"""

from __future__ import annotations

import os
from pathlib import Path

from . import httpp_utils_python as _native

__all__ = ["apply", "find", "load", "parse"]


def _bytes(text: str | bytes) -> bytes:
    return os.fsencode(text) if isinstance(text, str) else bytes(text)


def _malformed(error: RuntimeError) -> Exception:
    """A bad line is a ValueError; anything else the C++ code reports (a variable it cannot set) stays a RuntimeError."""
    return ValueError(str(error)) if str(error).startswith("line ") else error


def parse(text: str | bytes) -> dict[str, str]:
    """The assignments of `text`, in the order of the text (a key written twice keeps its last value). `${}` looks at the earlier lines first, then
    at the environment. Nothing is set. ValueError for a malformed line."""
    try:
        pairs = _native._dotenv_parse(_bytes(text))
    except RuntimeError as error:
        raise _malformed(error) from None
    return {os.fsdecode(key): os.fsdecode(value) for key, value in pairs}


def apply(text: str | bytes, override: bool = False) -> int:
    """Puts the assignments of `text` into the environment and returns how many variables it set. A variable that is already set (even empty) is
    kept, unless `override`. Nothing is set when a line is malformed (ValueError)."""
    data = _bytes(text)
    try:
        count = _native._dotenv_apply(data, bool(override))
    except RuntimeError as error:
        raise _malformed(error) from None
    for key, _ in _native._dotenv_parse(data):  # the process environment is changed; os.environ is a copy, so it is brought up to date too
        value = _native._env_get(key)
        if value is not None:
            os.environ[os.fsdecode(key)] = os.fsdecode(value)
    return count


def load(path: str | os.PathLike[str], override: bool = False) -> bool:
    """`apply` on the text of the file `path`. False when there is no such file (a .env is optional); OSError when it is there but cannot be read;
    ValueError, with the file name in front, for a malformed line."""
    name = os.fspath(path)
    if not os.path.isfile(name):
        return False
    with open(name, "rb") as handle:
        data = handle.read()
    try:
        apply(data, override)
    except ValueError as error:
        raise ValueError(f"{os.fsdecode(name)}: {error}") from None
    return True


def find(start: str | os.PathLike[str] = ".", name: str = ".env") -> Path | None:
    """The nearest file called `name` in `start` or in a folder above it, or None."""
    found = _native._dotenv_find(start, name)
    return Path(os.fsdecode(found)) if found else None
