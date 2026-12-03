"""Type stubs for the compiled module httpp.httpp_utils_python (the log part of the bindings, ADR-0086)."""

import os
from collections.abc import Callable
from typing import Any

def set_log_level(level: str) -> None: ...  # "trace", "debug", "info", "warning", "error" or "off"
def set_log_file(path: str | os.PathLike[str] | None) -> None: ...
def set_log_system(which: str = "native", name: str = "httpp") -> None: ...
def set_log_callback(callback: Callable[[str, str, str], object] | None) -> None: ...  # callback(level, where, message)

# Helpers used by httpp/_log.py.
def __getattr__(name: str) -> Any: ...
