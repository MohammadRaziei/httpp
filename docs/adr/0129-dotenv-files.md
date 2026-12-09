# ADR-0129: `httpp::dotenv`: `.env` files in `httpp_utils`

Status: written, not compiled and not run (see Consequences)

## Context

httpp is meant to replace FastAPI above and uvicorn below (ADR-0001). In that world a `.env` file next to the program is normal (`python-dotenv`,
`pydantic-settings`), and httpp already reads the environment in four places (proxy variables, `TMPDIR`, `NO_COLOR`, `FORCE_COLOR`), all through
`httpp::env` (ADR-0107). What is missing is the step before: putting the lines of a `.env` file into that environment.

The owner asked whether `httpp::dotenv` is a good idea, and then decided where it lives: in `httpp_utils`, next to `httpp::env`.

## Decision

- **Where.** `include/httpp/utils.hpp` and `src/utils/utils.cpp`, namespace `httpp::dotenv`, right after `httpp::env`, the same way ADR-0107 put `env` there instead of
  in files of its own. No new library, no new dependency; it uses only `httpp::env` and `httpp::path` (so no `std::filesystem`).
- **API.** Four free functions, no options struct:
  - `parse(text)`: the assignments in file order, the environment untouched;
  - `apply(text, override_existing = false)`: puts them into the environment, returns how many variables it set;
  - `load(file, override_existing = false)`: `apply` on a file; `false` when there is no such file (a `.env` is optional), a throw when it is there but unreadable or malformed;
  - `find(start = ".", name = ".env")`: the nearest such file in `start` or above it, or an empty path.
- **Existing variables win by default**, like `python-dotenv`: a real environment variable set by the shell, a container or CI is not replaced by a file. `override_existing`
  turns that around. A key written twice in one file: the last line counts.
- **Syntax** (one assignment on one line): `KEY=value`, `export KEY=value`, `#` comments (in an unquoted value only after a space, so `a#b` stays), spaces around `=`;
  `'single'` is literal; `"double"` has the escapes `\n \r \t \" \\ \$`; a BOM and CRLF are accepted. `KEY` is `[A-Za-z_][A-Za-z0-9_]*`.
- **Expansion**: `${NAME}` and `${NAME:-default}` in unquoted and double quoted values (the default is used when the variable is not set or is empty, as in a shell).
  `parse` looks at the earlier lines first, then at the environment. `apply` looks at the environment only: it already holds what each earlier line ended up as (its own value,
  or the one that was kept), so a variable has one value for the whole file in both modes.
- **Errors are not swept away.** A malformed line throws `std::runtime_error` with `line N: ...` (`load` puts the file name before it), and `apply` reads the whole text before it
  touches the environment, so a bad file changes nothing.

## Rejected alternatives

- **A separate `dotenv.hpp` / `dotenv.cpp`.** ADR-0107 moved env into `utils` on purpose; this is the same kind of small helper (about 150 lines).
- **Skipping bad lines quietly** (what `python-dotenv` does). A typo in `.env` then shows up as a missing variable far from its cause.
- **Values over several lines.** A quoted value that runs over lines needs a scanner over the whole text and makes the line numbers in errors harder; `\n` in double quotes covers
  the usual case (a private key). It can be added later without changing the API.
- **`$NAME` without braces, nested `${}`, `${NAME:?error}`, `${NAME-default}`.** Not needed yet; each is a few lines when it is.
- **Reading `.env` automatically in `httpp run`, `app.run()` and the CLI.** That is a behaviour change nobody asked for. Opt-in first (`dotenv::load(dotenv::find())`); a
  `--env-file` option for the CLI is a separate decision.
- **A Python binding.** `httpp::env` has none either (Python has `os.environ`), and `httpp.utils` binds only what is there to be checked against the standard library. Python code
  can keep using `python-dotenv`. If the owner wants `httpp.dotenv.parse` for the parity check, it is a small addition to `httpp_utils_python.pyx`.

## Consequences

- **Not verified:** this change was written without compiling or running anything (the owner is working on the same tree). The tests in `tests/cpp/test_utils.cpp` (`httpp_dotenv`)
  were written first and are the thing to run: `--filter='httpp_dotenv*'`. The Windows path is the one of `httpp::env` (an empty value removes a variable there).
- `${}` against a variable that `env::set` could not set (cannot happen for a name the scanner accepted) would throw `cannot set the variable`.
- No effect on any existing code path: nothing calls `dotenv` yet.

## Related

ADR-0107 (`httpp::env`), ADR-0054 (`httpp::path`), ADR-0086 (`httpp_utils`).
