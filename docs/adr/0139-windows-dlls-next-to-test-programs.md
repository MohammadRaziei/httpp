# ADR-0139: On Windows a test program gets the DLLs it needs copied next to it

Status: written, verified for the DLL part (the next Windows run of CI: the three utils tests, the consumer test and the Python suite passed; `test_httpp_cpp` still has findings, below)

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

## Findings of that run in `test_httpp_cpp` (Windows, 914 tests)

- The DLL fault was the cause of the timeouts: the program now starts. Then it died with 0xC0000409 (a "fast fail": `std::terminate`, `abort()` or the C runtime's invalid-parameter handler) in a test the log does not name, because its output
  was buffered and cut in the middle of a line. `tests/utest/utest_main.cxx` now writes unbuffered and says on stderr which of the three it was, so the next run names the test and the reason.
- The crash was `std::terminate` after `std::future_error: no state`, in `client_async.bad_input_comes_back_as_an_error_not_an_exception`. Two faults of the test, not of the engine: it connects to a closed port with a 2 s limit and Windows needs about
  2 s to report a refusal (so the answer was a timeout, not `connection`), and utest's `ASSERT_TRUE(x)` evaluates `x` a second time to print "Actual", which consumed an already consumed future. Sixteen assertions of that file had the form
  `ASSERT_*(get(f)...)`; each now takes the response first. The limit is 10 s.
- `async_server.a_stream_reads_one_piece_ahead_of_a_write_that_cannot_finish_and_no_further` read 4 pieces (expected 2) with the client reading nothing: Windows takes 96 MiB of overlapped sends without a reader, so the premise of the test does not
  hold there. It returns early on Windows; whether the engine itself reads further ahead there is not shown by this test.
- `client_socks5.set_proxy_takes_a_socks_url_and_refuses_what_it_cannot_speak` passes but takes 60 s on Windows (17 ms elsewhere): something in it waits for a timeout, probably the destruction of the socks test server while the engine still pools its
  tunnel. Not looked at yet.

- `path.a_reader_sees_only_whole_texts_while_writers_replace_the_file` ended the program with `abort()`: on Windows an exception escaped one of its three threads. Replacing a file that another thread is replacing or opening fails for an instant
  with ACCESS_DENIED (the old file is delete pending), for the rename and for opening the file to read it. `path::write_text_atomic` now tries the replace again up to 20 times, and the Windows `path::read_text` tries the open again up to 10 times when
  the error is ACCESS_DENIED or SHARING_VIOLATION (NOT_FOUND is not tried again). The test catches in its threads and counts what threw. The terminate handler of `utest_main.cxx` did not speak here because MSVC keeps that handler per thread; the
  SIGABRT line was what showed.

- `httpp_proxy.uppercase_HTTP_PROXY_is_ignored_like_curl_but_HTTPS_PROXY_is_read` and `httpp_proxy.lowercase_no_proxy_is_read_before_uppercase` failed only on Windows: its environment variable names are not case sensitive, so
  `HTTP_PROXY` and `http_proxy` are one variable and there is no second spelling to ignore or to read first. The Python tests of the same rules were already skipped there for that reason; the two C++ tests now return early on Windows too.

## Related

ADR-0137 (CI runs the tests on every platform), ADR-0138 (`HTTPP_BUILD_SHARED_LIBS`), ADR-0086 (httpp_utils).
