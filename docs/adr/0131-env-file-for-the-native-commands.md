# ADR-0131: `--env-file` for `httpp server` and `httpp browse`, and one pre-scan for all three programs

Status: written, not compiled and not run (see Consequences)

## Context

ADR-0130 gave `httpp::application` an `--env-file FILE` option and left it out of `httpp server` and `httpp browse` ("they are not built on `application`; the two-phase read needs the top
of `main`", under Rejected alternatives). That left one set of standard options with one option missing in two of its three users, and the reason was only where the code happened to live.

## Decision

- **One pre-scan.** `src/core/internal/env_file.hpp` holds `httpp::detail::load_env_file(autoload, argc, argv)`: a small CLI11 parser that knows only `--env-file`, allows extras and has no help flag,
  runs before the real parser, and loads the file with `httpp::dotenv::load` (ADR-0129). It used to be a private function of `application.cpp`; `application` now calls the shared one.
  A named file that is missing, unreadable or malformed throws, and the caller prints `error: ...` and returns 1 before anything else happens. A variable that is already set is kept.
- **One option.** `server_options::add_env_file` registers `--env-file FILE` (help: "Read this .env file first (a variable that is already set is kept)"). `application`, `httpp server` and
  `httpp browse` call it, so the name and the help are the same everywhere. The option itself does nothing in the real parser: the file was read before it.
- **Only the commands that have it.** `httpp::command` got `reads_env_file()` (false by default; `server` and `browse` say true) and `name()`. `main()` loads the file when the first word of the command
  line names such a command, as it already decides `py` and `run` before parsing. `httpp curl --env-file x` stays a usage error, because `curl` has no such option and nothing reads a file for it.
- **No autoload.** `httpp server` does not look for a `.env` on its own, as `application` does not unless `dotenv()` is called: reading a file nobody named is a surprise, and a `.env` next to a folder that is
  being served is itself a file the owner may not mean to have read.

## Consequences

- **Not verified:** this was written without compiling or running anything. `tests/python/test_cli.py` has the checks: the password of an encrypted key read from an env file (`how="env-file"`, the same
  test as the argument and the environment), the option in the help of both commands, and exit code 1 for a missing or malformed file.
- `--env-file` before the subcommand (`httpp --env-file x server`) is not looked at: the file is read only when the command is the first word, like `py`. The option belongs to the command.
- The ADR-0130 sentence that put `httpp server` and `httpp browse` out of scope is superseded by this one.

## Related

ADR-0128 (one file per command), ADR-0129 (`httpp::dotenv`), ADR-0130 (`httpp::application`).
