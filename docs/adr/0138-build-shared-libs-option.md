# ADR-0138: `HTTPP_BUILD_SHARED_LIBS`: httpp_utils and httpp_core as static archives, for a process with one module

Status: written, verified on Linux (the CI run of 2026-12-12 was green, the static ASan leg included; reported by the author)

## Context

`httpp_utils` and `httpp_core` were always `SHARED` (ADR-0086: the logger registry must exist once per process). The first AddressSanitizer run in CI (ADR-0137) stopped at start-up with an
`odr-violation` for `__tag`, the tag object of libstdc++'s `std::make_shared`, registered by `libhttpp.so` and by `libhttpp_utils.so` at the same address. The two libraries are one merged object at run time,
so the report is a false positive; the only handle on it was a suppression by name. A build in which the two libraries are one module with the test program does not have the situation at all.

## Decision

- **`option(HTTPP_BUILD_SHARED_LIBS ... ON)`.** Default ON: nothing changes for the wheel, the SDK or any consumer. OFF makes `httpp_utils` and `httpp_core` `STATIC`. The name follows the other options
  (`HTTPP_BUILD_TESTS`, `HTTPP_BUILD_PYTHON`, `HTTPP_BUILD_CLI`).
- **OFF is refused together with the Python bindings** (`HTTPP_BUILD_PYTHON` or a scikit-build run): `FATAL_ERROR` with the reason. Every extension module would carry its own copy of the registry, which
  is the failure ADR-0086 was written against. It is an error, not a silent switch-off of the bindings, so no build ends up different from what was asked.
- **`HTTPP_STATIC`**, defined PUBLIC on both targets when static, switches `HTTPP_API` and `HTTPP_UTILS_API` to nothing on Windows (`include/httpp/export.hpp`): an archive has no DLL to export from or
  import into. On other platforms the macros stay as they are (a visibility attribute in an archive is harmless).
- **`tests/utils` is skipped when static.** Those tests are about the shared library itself: the `NEEDED` entries of `libhttpp_utils`, and one registry across a **shared** probe library. A static
  build has neither a library to inspect nor a second module. Their absence is the only difference in what ctest runs.
- **CI** (`cmake.yml`, job `sanitizers`) gets a leg `asan-ubsan-static` next to `asan-ubsan`: the same sanitizer flags, `-DHTTPP_BUILD_SHARED_LIBS=OFF`, and **no suppression file**. The shared leg keeps
  `.github/sanitizers/asan.supp`, so the shape that ships is still tested.

## Rejected alternatives

- **Static as the only sanitizer configuration.** It would be clean, but it checks a shape no user has: lifetime and ownership problems across the boundary between libhttpp and libhttpp_utils
  would not show.
- **Making the option silently disable the Python bindings.** Hidden changes of what is built; a refusal says what to do.
- **A third way of getting one registry with several static copies (an exported registry pointer).** More machinery in the library for a case the option does not need.

## Consequences

- **Verified on Linux only**, by the CI run named in the status. Windows and macOS never build with the option OFF. At the first run these were the things most likely to need a fix, and none did: a source that relies on a symbol being exported from a DLL (Windows only, and only
  with the option OFF), a static link order or a missing transitive library (`httpp_core` has PRIVATE dependencies: `httpp_llhttp`, mbedtls, `ws2_32` ..., which a static consumer inherits as link-only
  dependencies), and `install(TARGETS ...)` on archives (the rule is generic and was not changed).
- The static leg removes the `__tag` report only if no second module registers it. In the configuration of the job `urlparser` is itself static (`URLPARSER_SHARED` defaults to the scikit-build flag), so the
  test executable is the one module; if a report still appears, something else is a module of its own and the leg shows what.
- No Windows or macOS job uses the option; it is covered on Linux only.

## Related

ADR-0086 (httpp_utils), ADR-0137 (CI tests and sanitizers), ADR-0112 (`HTTPP_BUILDING_DLL`).
