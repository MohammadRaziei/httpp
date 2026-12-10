# ADR-0130: `httpp::application`: argc/argv, the standard server options, and mountable parts

Status: written, not compiled and not run (see Consequences)

## Context

`httpp server` and `httpp browse` own the options every server needs (`--host`, `--port`, the TLS files, the shutdown time, the log level, the banner) and the code that
follows them (log level, the loopback guard, banner, bind, address line, listen until a signal). A program that is built on httpp had to write all of it again, and
`httpp::mountable` (ADR-0007: `directory`, `file_browser`, `swagger`) had no place to be put on a server from a command line. Python has `httpp run main:app`; C++ had nothing.

The owner proposed a class that takes `argc` and `argv`, like `QApplication` or `InitGoogleTest`, and asked for the most principled design, one that is good for mountable parts too.

## Decision

- **`httpp::application`** (`include/httpp/application.hpp`, `src/core/application.cpp`, in `httpp_core`): `application app("name", "description"); ... return app.run(argc, argv);`.
  `run` reads the command line, mounts the parts, binds, serves until Ctrl+C or SIGTERM, and returns the exit code (0 normal or `--help`/`--version`, 1 could not start, 2 usage).
- **The options are defined once.** `src/core/internal/server_options.hpp` holds `httpp::detail::server_options`: one `add_*` function for each option (so a command keeps the order of its
  own help) and `serve()` for what follows. It is header-only and internal: `httpp_core` and the `httpp` executable each compile it, nothing is exported, and `httpp server`,
  `httpp browse` and `application` can no longer drift apart. `serve.cpp` lost its copies of the TLS options, the log levels, the loopback guard and `run_server`; the help text of the two
  commands is unchanged.
- **CLI11 stays out of the public header.** `application.hpp` has `std::string`, `std::function` and a pimpl. Own options go through four small overloads (`option` for `std::string&`,
  `int&`, `double&`, and `flag` for `bool&`), not through CLI11 types. The cost is that only these four exist; more come when a program needs them.
- **Construction does not parse.** `run()` does, as a separate step: parsing can print the help and decide to stop, which a constructor should not do, and mounts and options have to be
  registered before it. `run(int, const char* const*)` is the real one; `run(std::vector<std::string>)` (no program name) is for tests and programs that build their own line.
- **Mountable parts, three ways.** `mount(part)` uses the base the part's own class declares (`"/docs"` for `swagger`, `"/"` for the others: the static type of the argument decides, as it does
  for a direct call), `mount(part, base)` names one, and `mount(make[, base])` takes a function that returns the part and is called **after** the command line was read, so a part can depend
  on an option (`app.option("--root", root); app.mount([&] { return httpp::file_browser(root); }, "/files");`). The three are templates over `httpp::mountable`: a part of the owner's own makes
  works too, with no change to `mountable`. A part that refuses (`std::invalid_argument`) gives `name: error: ...` and exit code 1 before anything listens.
- **The server is a handle** (ADR-0081): `app.server()` returns it, so routes, hooks and settings are made the usual way. The settings `run()` owns (address, TLS, log level) come from the
  command line.
- **Defaults.** `127.0.0.1`, port 8000, so a new program is private until its author opens it, and the loopback guard of `httpp browse` (only loopback names are served, DNS rebinding) is on
  with it. `host("0.0.0.0")` or `--host` turns both off. `version(text)` adds `--version`; without it there is none.
- **`.env`**: `--env-file FILE` always exists. It is found by a small parser of its own before the real one, because what the file holds must be in the environment when the real parser
  runs (`--ssl-keyfile-password` can come from a variable). `dotenv(true)` also reads the nearest `.env` from the current folder up (`httpp::dotenv`, ADR-0129); default off. A missing
  `--env-file`, or a malformed file, is exit code 1 and nothing is served.
- **`after_bind(hook)`**: called when the address is known, before listening. It is the place for a line of output of your own, and it is how the tests reach the running server.
- **The model is gtest's, not Qt's.** Qt's `QApplication` owns the event loop. httpp has none of its own: the server does. `application` is the code every `main()` of a server writes anyway,
  and nothing else.

## Rejected alternatives

- **Parse in the constructor** (`application app(argc, argv)`). It cannot report a bad line or print the help without exiting from a constructor, and the options of the program and the parts
  would have to be known before it.
- **Expose CLI11** (`application::cli()`). It puts a 20,000 line header and its version into every user's build and into the ABI, for options that four overloads cover.
- **A way for a mountable to declare its own command line options** (a new virtual in `mountable`). It would tie `mountable` to an option vocabulary; the function form of `mount` gives the
  same result, without changing the three parts or the base. It can still be added later if many parts want it.
- **Reading `.env` always.** A file nobody asked for is a surprise; `dotenv(true)` and `--env-file` are one line each.
- **Giving `httpp server` and `httpp browse` `--env-file`.** They are not built on `application` (their positional folder and their own options are CLI11 subcommands); the two-phase read needs the top
  of `main`. A separate decision.
- **`application` for the Python layer.** Python has `httpp run main:app`, and `application` gives the C++ side the same. No binding.
- **Several runs of one application.** `run` mounts the parts on the server each time; it is documented as once, like `server::listen`.

## Consequences

- **Not verified:** this was written without compiling or running anything (the owner is working on the same tree). Both the new tests (`tests/cpp/test_application.cpp`, `--filter='httpp_application*'`)
  and the refactored `serve.cpp` need a first build; `httpp server --help` and `httpp browse --help` should be compared with the output of the build before this change (the order and the text of the
  options were kept).
- `httpp_core` now compiles CLI11 in one translation unit (`CLI11_HAS_FILESYSTEM=0`, the same switch as `httpp_cli`), which adds to its build time but to nothing a user compiles.
- Windows: `httpp::dotenv` and the signal handling are the ones of ADR-0129 and `listen_until_signal`; not run there.
- `httpp::application` is not in `httpp.h` (neither are `file_browser`, `swagger` and `middleware`).

## Related

ADR-0007 (mountable), ADR-0041 and ADR-0128 (the native commands), ADR-0081 (server handles), ADR-0129 (`httpp::dotenv`).
