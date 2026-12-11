#pragma once

// `--env-file FILE` for every program that has the standard server options (ADR-0130, ADR-0131): httpp::application, `httpp server` and `httpp browse`.
// It is phase one of reading a command line. What the file holds must be in the environment before the real parser runs, because an option can take
// its value from a variable (--ssl-keyfile-password reads HTTPP_SSL_KEYFILE_PASSWORD), so --env-file is looked for by a small parser of its own.
// Header only and internal, like server_options.hpp: nothing here is exported.

#include <stdexcept>
#include <string>

#include "CLI11.hpp"

#include "httpp/path.hpp"
#include "httpp/utils.hpp"

namespace httpp::detail {

// Loads the file named by --env-file, or, when there is none and `autoload` is true, the nearest `.env` from the current folder upward (when there
// is one). A variable that is already set is kept. Everything else on the command line is left alone, --help included, and a command line this small
// parser cannot read is left for the real one to report. Throws std::runtime_error when the named file is missing, unreadable or malformed.
inline void load_env_file(bool autoload, int argc, const char* const* argv) {
    std::string file;
    CLI::App early;
    early.allow_extras();
    early.set_help_flag(); // no help flag: `--help` belongs to the real parser
    early.add_option("--env-file", file);
    try {
        early.parse(argc, argv);
    } catch (const CLI::ParseError&) {
        return;
    }
    if (!file.empty()) {
        if (!httpp::dotenv::load(httpp::path(file))) throw std::runtime_error("cannot find the .env file '" + file + "'");
    } else if (autoload) {
        const httpp::path found = httpp::dotenv::find();
        if (!found.empty()) httpp::dotenv::load(found);
    }
}

} // namespace httpp::detail
