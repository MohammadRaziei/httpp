"""The type stubs (src/bindings/python/httpp/*.pyi, ADR-0123) agree with the compiled modules, and a downstream program type-checks.

Needs mypy (`pip install mypy`); skipped without it."""

import subprocess
import sys
import textwrap
from pathlib import Path

import pytest

pytest.importorskip("mypy")

ALLOWLIST = Path(__file__).with_name("stubtest_allowlist.txt")


def test_the_stubs_match_the_compiled_modules():
    done = subprocess.run(
        [sys.executable, "-m", "mypy.stubtest", "httpp.httpp_python", "httpp.httpp_utils_python", "httpp._http", "httpp.errors",
         "--allowlist", str(ALLOWLIST)],
        capture_output=True, text=True, timeout=240,
    )
    assert done.returncode == 0, done.stdout + done.stderr


def test_a_program_that_uses_the_client_type_checks(tmp_path):
    from mypy import api

    program = tmp_path / "program.py"
    program.write_text(textwrap.dedent('''
        import httpp


        async def fetch(proxy: str | None) -> int:
            async with httpp.AsyncClient("https://example.com", max_connections=4, proxy=proxy, max_time=10) as c:
                res = await c.get("/get", params={"a": 1})
                err: str | None = res.error
                headers: list[tuple[str, str]] = res.headers
                return res.status + len(headers) + (len(err) if err else 0)


        def blocking() -> bytes:
            r = httpp.Request("https://example.com", method="GET", timeout=3).header("x", "y").run()
            reply: httpp.Response = httpp.Client("http://h").post("/p", json={"a": 1}).raise_for_status()
            return r.content + reply.content


        def mistakes(res: httpp.Response) -> None:
            res.nonexistent  # type: ignore[attr-defined]
            httpp.Request("u", timeout="slow")  # type: ignore[arg-type]
    '''))
    out, err, status = api.run(["--strict", "--warn-unused-ignores", str(program)])
    assert status == 0, out + err  # an unused ignore would mean the stub lets a mistake through (Any)
