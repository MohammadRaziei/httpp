# ADR-0126: `httpp py` is only in the Python install; the native executable says so

Status: implemented

## Context

ADR-0041 gave the native executable a way to Python: for `httpp py ...` it started `<python> -m httpp py ...` (the Python named by `HTTPP_PYTHON`,
else one next to it, else one on PATH; `exec` on POSIX, wait on Windows with every argument quoted for the C runtime). That serves one case: the
executable run on its own, with no `httpp` command of the Python install in front of it. When `httpp` is started the usual way (pip), the launcher
`httpp_cli.py` already runs `py` in its own process and never gives it to the executable. The executable on its own is the SDK install
(`<prefix>/bin/httpp`), made for C++ programs, which has no Python next to it. So the code that found and started a Python served almost nobody,
and it was about 100 lines of process handling (finding the executable's folder, finding a Python, quoting arguments for Windows) in a command
line whose commands only call the library.

## Decision

- **The native executable does not start Python.** `httpp py ...` (and the old spellings `httpp run`, `httpp path`) answer on standard error with
  what is missing and how to get it, and exit with 2: `the py commands (run, path) only exist in the Python install: run `pip install httpp` to enable them`.
  Whatever follows `py` gets the same answer, `--help` included.
- **Removed from `src/cli/httpp_cli.cpp`:** `run_python`, `exe_dir`, `is_executable_file`, `quote_windows_arg`, the `_spawnv` / `execv` calls and the
  includes they needed (`<process.h>`, `<mach-o/dyld.h>`). `py` stays in `httpp --help`, with the same message about the Python install.
- **`HTTPP_PYTHON` is gone.** The launcher no longer sets it and nothing reads it.
- **The Python side is unchanged:** `httpp py run`, `httpp py path` and `python -m httpp ...` work as before, through the launcher.
- **Tests:** the `py` tests run against the command of the Python install (`httpp_py`: the console script or `python -m httpp`), not the executable;
  one test checks the executable's answer. The three tests of the executable starting a Python (arguments unchanged, a bad `HTTPP_PYTHON`, no
  Python found) are gone with the code.

## Rejected alternatives

- **Moving `quote_windows_arg` and the process start into `httpp::path`, liburlparser, or a new `httpp::execute`.** Argument quoting is not a path
  matter, and not a URL matter; a public `execute` is an API to keep for a case that does not need to exist.
- **Keeping the start of Python for the SDK's executable.** A C++ program's install does not hold a Python, and a user who wants `py` has the pip install.

## Consequences

- A user who runs the executable of an SDK install and types `httpp py run ...` gets the message above instead of a started Python.
- ADR-0041 (points 3 and 4 of the decision) and ADR-0107 (which lists `HTTPP_PYTHON` among the environment variables read) say the old thing; their
  *Current state* and this ADR win.
