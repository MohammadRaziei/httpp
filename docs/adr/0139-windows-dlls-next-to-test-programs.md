# ADR-0139: On Windows a test program gets the DLLs it needs copied next to it

Status: written, not verified (no Windows machine was at hand; the next Windows run of CI is the check)

## Context

The first Windows run of `ctest` in CI (ADR-0137) gave 3 passing tests out of 8: the Python suite passed (1034 tests), and five failed:

- `test_httpp_cpp`, `utils_consumer`, `utils_one_registry` and `utils_fast_path` ran into the 900 s limit of the job. The last three are programs that link only `httpp_utils` and take well under a second.
- `test_httpp_cmake` failed with "consumer app failed to run" and no output at all.

Reading the build files, what these have in common:

- Windows has no rpath. A program finds a DLL in its own folder, the system folders or on `PATH`. `httpp_utils.dll` and `httpp_core.dll` are written to the build folder of the root project (`build/Release`),
  and each test program to its own (`build/tests/utils/Release`, `build/tests/cpp/Release`). Nothing copied the DLLs, set an output folder, or put a folder on `PATH`, so none of the four test programs could start.
  Whether a program that cannot start fails or waits depends on the machine: where the loader's error dialog can be shown it waits for a click. That is the explanation of a timeout from a program that needs a second; it is a
  reading of the build files, not something a log has shown.
- `test_httpp_cmake` builds `consumer_project` and runs `${EXAMPLE_BINARY_DIR}/app`. With a multi-config generator (Visual Studio) the program is in a folder named after the configuration and has the suffix `.exe`,
  and `--build` without `--config` builds Debug, and the DLLs of the installed package are not next to the program either. The empty output is what `execute_process` gives for a file that does not exist.

None of this ran on Windows before ADR-0137 (ctest was skipped there), so these are latent faults of the tests' build files, not regressions.

## Decision

- **`httpp_copy_runtime_dlls(<target>)`** (`cmake/CopyRuntimeDlls.cmake`): on Windows, and only for a shared build, a post-build step copies `$<TARGET_RUNTIME_DLLS:target>` next to the program. It is called for `test_httpp_cpp`, `utils_consumer`,
  `utils_one_registry` and `utils_fast_path`. `copy_if_different`, so a DLL that is already in the folder (the probe library of `utils_one_registry`) is left alone.
- **The utils tests get `TIMEOUT 120`.** A program that cannot start now fails in two minutes, with the rest of the suite still running, instead of holding the job for fifteen. `test_httpp_cpp` keeps the limit of the job.
- **The consumer test builds one known configuration to one known place.** The script configures with `-DCMAKE_RUNTIME_OUTPUT_DIRECTORY[_RELEASE]=<build>/bin`, builds with `--config Release`, runs `bin/app` (`app.exe` on a Windows host) and says
  which file and which result code when it fails. The example project copies the DLLs of httpp next to the program (`$<TARGET_RUNTIME_DLLS:app>`), which is also what a real consumer on Windows has to do, so the example now shows it. Its
  `cmake_minimum_required` is 3.21, the version of the root project, for that generator expression.

## Rejected alternatives

- **One output folder for the whole build** (`CMAKE_RUNTIME_OUTPUT_DIRECTORY` in the root project). It also fixes the tests, but it changes where every binary is built, for every platform and for the wheel build, to fix a Windows-only problem of test programs.
- **`PATH` per test** (`ENVIRONMENT_MODIFICATION`, CMake 3.22). Fine for ctest, but a program started from a shell or a debugger still cannot start; the copy makes the program runnable where it is.
- **Skipping these tests on Windows again.** It is how the faults stayed hidden.

## Consequences

- Not verified: if the next Windows run still times out, the cause was something else (for example a hang at start-up or at exit inside `httpp_utils`), and the first lines of the log of `utils_consumer` are what is needed.
- `test_httpp_cpp` is the whole C++ suite and may also be slow on its own; if it runs into its limit without the DLL fault, its output shows how far it got.
- The helper does nothing for a static build, which has no DLL (ADR-0138).

## Related

ADR-0137 (CI runs the tests on every platform), ADR-0138 (`HTTPP_BUILD_SHARED_LIBS`), ADR-0086 (httpp_utils).
