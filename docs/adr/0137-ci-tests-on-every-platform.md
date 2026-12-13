# ADR-0137: CI runs the tests on every platform it builds on, and the C++ suite under sanitizers

Status: written, verified (the CI run of 2026-12-12 was green after the fixes listed under Consequences; reported by the author, the logs were not seen in full)

## Context

A review of `.github/workflows` against the README and `checklist.md` found four gaps between what the project says and what CI runs:

- `cmake.yml` built on Linux, macOS and Windows but ran `ctest` only where `runner.os != 'Windows'` (since the first version of the workflow). On Windows the C++ suite
  and the Python suite (registered in CTest as `test_httpp_python`) were compiled against and never run. README said "built and tested in CI".
- `wheels.yml` set `CIBW_TEST_COMMAND` to `import httpp` in commit e86df53 (2026-12-03). An environment variable wins over `pyproject.toml`, so the `test-command` of
  `[tool.cibuildwheel]` (the whole `tests/` directory under pytest) stopped running on **every** runner, not only on the new aarch64 one the comment spoke about.
  From that commit on a wheel only had to import.
- The native Arm runner built wheels but ran no C++ test.
- AddressSanitizer and ThreadSanitizer, which `HANDOFF.md` lists as required for lifetime and concurrency changes, ran only by hand in the author's sandbox.

## Decision

- **`cmake.yml`: one test step for all runners.** The `if: runner.os != 'Windows'` is removed; `ctest` gets `-C Release` (needed by multi-config generators, ignored by the others).
  `ubuntu-24.04-arm` joins the matrix, so the C++ suite and the Python suite run on Linux x86_64, Linux aarch64, macOS and Windows.
- **`cmake.yml`: a `sanitizers` job** (Linux, two legs, `fail-fast: false`): AddressSanitizer with UndefinedBehaviorSanitizer (`-fno-sanitize-recover=undefined`, so a finding fails the run), and
  ThreadSanitizer. `HTTPP_BUILD_PYTHON=OFF`, target `test_httpp_cpp` only. A sanitizer report fails the job (ASan and UBSan abort; TSan exits with its report code); nothing is suppressed.
- **`wheels.yml`: no `CIBW_TEST_COMMAND`.** Both cibuildwheel steps (4.x and the 3.x one for cp313t) fall back to the `pyproject.toml` command, so every wheel on every runner, the aarch64 ones
  included (a native runner, no emulation), runs the Python suite against the installed wheel in a clean environment. The comment in the workflow says why the variable must stay unset.
- README's platform paragraph is changed to say exactly this; `checklist.md` records what is done and what is still open.

## Rejected alternatives

- **Keep the Windows exclusion until the suite is known to pass there.** That keeps the CI green by not looking. A red Windows job is information; the checklist already lists the Windows
  runtime as unverified, and the owner accepted that CI decides (`HANDOFF.md` section 5).
- **An import-only check for aarch64 through `[[tool.cibuildwheel.overrides]]`.** It would match what the old comment intended, but the runner is native, so there is no cost reason to test less than on x86_64.
- **`continue-on-error` on the sanitizer legs.** A job that cannot fail is not a check. The release workflow does not wait for `cmake.yml` (only the docs job does), so a red sanitizer leg does not block publishing wheels.
- **`detect_odr_violation=0`.** The first ASan run aborted at start-up on an ODR report for `__tag` of libstdc++'s `std::make_shared` (`bits/shared_ptr_base.h`, in `libhttpp.so` and `libhttpp_utils.so`, both at the
  same address, so one merged object registered twice). It is a false positive of ASan with shared libraries, and the run never reached a test. The option would switch off every ODR check; the suppression file
  `.github/sanitizers/asan.supp` (`odr_violation:__tag`) names only this global. If another libstdc++ internal shows up the same way, it gets its own line with a comment, not a switch.
- **Only the suppression, with no static configuration next to it.** The shape that ships has two shared libraries, so the suppression stays for that leg; ADR-0138 adds the option `HTTPP_BUILD_SHARED_LIBS=OFF` and a
  second ASan leg that needs no suppression at all.
- **ASan on the Python extension in the same change.** It needs the sanitizer runtime preloaded into the interpreter (`LD_PRELOAD` of `libasan`, `ASAN_OPTIONS=detect_leaks=0` because CPython allocates at exit)
  and a build of the extension with the flags; a separate step, still open.

## Consequences

- **Nothing here was run.** The workflows parse as YAML, that is all that was checked. The first push shows what the Windows, Arm and sanitizer legs find; red legs are expected and are the point.
- The first ASan run failed before any test ran (the `__tag` report above); with the suppression the suite runs, which has not been seen yet.
- First finding of the sanitizer run: `async_server.a_file_body_waits_for_a_client_that_reads_slowly_and_then_arrives_whole` failed on its 30 s read limit. The cause is in the test, not the server: its
  predicate copied the whole received body after every 8 KiB read (`body_of(b).size()`), a quadratic cost that a sanitizer makes visible (5 MiB took 6 s, 16 MiB took about a minute). It counts the bytes in place now (`body_size`).
- The TSan leg prints `-Wtsan` warnings (`atomic_thread_fence is not supported with -fsanitize=thread`) many times during the build. They are accurate and expected: Asio's fenced block (`std_fenced_block.hpp`) is the only
  user in the tree, and TSan does not see the ordering a standalone fence gives. They are left as they are: they do not change the verdict, and a flag or a check built only to hide them would be more machinery than the noise is worth.
  If TSan reports a race inside Asio's handler dispatch, that report is judged on its own; one that is a limit of the tool gets a named entry in a TSan suppression file with its reason, as `asan.supp` does.
  Rejected: `-Wno-tsan` (hides a true statement about a blind spot, for every file), and `ASIO_DISABLE_FENCED_BLOCK` in this leg (the program under test would no longer be the program that ships).
- Likely first findings, from `checklist.md` and `HANDOFF.md`: the `cp314t-win32` failures that `pyproject.toml` marks TEMPORARY (`--maxfail=3`, `-rf`; kept as they are until understood), the Windows branches of
  `path.cpp` and `file_browser.cpp`, the `async_socks5` test (it hung in the author's sandbox), a macOS failure whose test name was never seen.
- A failing wheel test now blocks `release-wheels` again, as it did before e86df53, which is the intent of `checklist.md` ("the wheel jobs ... must be green first").
- Wheel jobs get longer (the suite runs once per wheel: Python versions times platforms). The job already has `timeout-minutes: 90` and pytest-timeout per test.
- Still open: ASan/TSan on the Python extension; the `performance` of CI is not measured.

## Related

ADR-0028 (autobahn is informational), ADR-0112 (MEMTRACE on the 32-bit Windows wheels), ADR-0126 (`py` only in the Python install).
