# ADR-0127: `httpp::supports_color`, and the help of `httpp` in color

Status: implemented

## Context

Two places want to know whether a stream shows ANSI colors. The log handler (`stream_handler`, ADR-0090) decided by itself: a terminal and `NO_COLOR` not set,
and on Windows always no, because ANSI sequences need the console put into virtual-terminal mode by the program and nothing did that. The help of
`httpp` (CLI11) was plain. Writing the same decision twice, and the Windows set-up once more, would mean three places for one rule.

## Decision

- **`httpp::supports_color(std::FILE*)` in `httpp/utils.hpp`** is the one place that decides. In this order: no stream says no; `NO_COLOR` set and not empty says
  no (https://no-color.org); `FORCE_COLOR` set and not empty says yes, terminal or not; `TERM=dumb` says no; else the stream must be a terminal. On Windows
  the console's virtual-terminal mode is turned on for the stream (Windows 10 and later); a console that refuses says no. It is public because programs
  that use httpp's logging or write their own colored output want the same rule, and because `utils.hpp` is where the small helpers of the operating
  system already are (`env`, SHA-256).
- **`stream_handler` asks it** for `color_mode::automatic`. The line it colored on POSIX is colored the same; on Windows the lines are now colored on a
  console that shows colors, and `NO_COLOR` still turns them off everywhere.
- **The help of `httpp` is colored** when `supports_color(stdout)` says so: the titles of the groups (`OPTIONS`, `POSITIONALS`, `SUBCOMMANDS`) in bold,
  the flags of every option and the names of positionals and subcommands in cyan. `colored_help`, a `CLI::Formatter` of about 50 lines, sits in
  `httpp_cli.cpp` next to what uses it. CLI11 pads a name by its length, so the escape sequences are put around the names after CLI11 has made each
  line; with the sequences taken out the text is the same as the plain help, column for column (a test checks it). It is used by the program and every
  subcommand. Error messages (standard error) stay plain.
- **No Python binding:** the Python utils binding only has the log setters; `env` and the SHA-256 functions are not bound either, so `supports_color` is not.

## Rejected alternatives

- **Escape sequences inside the names handed to CLI11.** Its column width is the length of the string, escape sequences included, so every colored line
  would be too short and the descriptions would not line up.
- **Coloring the finished help with a pattern (a regular expression on lines).** A description that starts with two spaces, or wraps, looks like an
  option line; the overrides know which text is a name.
- **A `colored` option or `--color=auto|always|never`.** `NO_COLOR` and `FORCE_COLOR` are the convention of the tools users have, and `--help` is
  the only output that is colored.
- **Keeping the check private to the logger and writing it again in the CLI.** The Windows set-up would exist twice, or only for one of them.
