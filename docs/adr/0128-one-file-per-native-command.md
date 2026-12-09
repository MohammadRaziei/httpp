# ADR-0128: The native commands are one class and one file each

Status: implemented

## Context

`src/cli/httpp_cli.cpp` held all four commands, the help formatter and `main`: about 1,250 lines, of which `curl` was 60% (two functions of 240 and 220
lines, and 90 lines of option registration inside `main`). Every new `curl` option (the next ones: `-w` timings, `-Z`, `-K`, globbing, `--next`) lands
in the same file, and `main` knew the argument struct of each command.

## Decision

- **A command is a class.** `httpp_cli::command` (`src/cli/command.hpp`) has `add_to(app)` (create the subcommand and its options), `parsed()` and `run(argc)`.
  Each command keeps its own argument struct as a member, so `main` no longer holds `server_args`, `browse_args`, `download_args` and `curl_args`.
- **One file for each command, grouped by what they share:** `serve.cpp` (`server` and `browse`: they share the TLS options, `run_server` and the log levels),
  `download.cpp`, `curl_command.cpp`. Each file exposes one factory (`make_server_command()` and so on, declared in `command.hpp`); the classes and their helpers are in an
  anonymous namespace.
- **`common.hpp`** holds only what more than one command uses: the version strings, `stdout_binary()` and `print_retry_warning()`.
- **`httpp_cli.cpp` is `main`** (the answer for `py`, the application, the list of commands, the help formatter) in about 140 lines. `colored_help` stays there: only
  `main` uses it.
- **No behaviour changes.** The code moved as it was. The help of every command, the messages and the exit codes were compared with the binary built before the move.

## Rejected alternatives

- **One file per command, `server` and `browse` apart.** They are 15 to 40 lines of registration each and share three helpers; two files would be two headers for one idea.
- **A folder `src/cli/curl/` now.** `curl_command.cpp` is still two long functions. The folder comes with the first piece that is a unit of its own (the write-out, the parallel queue),
  not before.
- **Breaking `curl_transfer` and `cmd_curl` into methods in the same change.** It would hide a pure move in a rewrite. It is the next change.

## Consequences

- The `Source` lines of ADRs written before this one name `src/cli/httpp_cli.cpp`; for a command they mean its own file (`serve.cpp`, `download.cpp`, `curl_command.cpp`).
- The new files keep the include block of the old one as it was: pruning it needs a build on Windows, and it is not part of this change.
