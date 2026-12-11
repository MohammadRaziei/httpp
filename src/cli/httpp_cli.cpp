// httpp: the command line (ADR-0041, ADR-0128).
//
// Native commands, no interpreter and no GIL, one file each (src/cli): server and browse (serve.cpp), download (download.cpp), curl
// (curl_command.cpp). This file only puts them in one application and starts the one the command line names.
//   httpp server   [DIRECTORY]   serve a directory
//   httpp browse   [DIRECTORY]   read-only file browser
//   httpp download URL           download a URL
//   httpp curl     URL           a small curl
// The Python commands (`py run`, `py path`) exist in the Python install only (ADR-0126); here `py` answers with how to get them.
//
// macOS 10.13 limits apply here too: no std::filesystem, the file system goes through httpp::path (ADR-0054).

#include <algorithm>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "CLI11.hpp"

#include "httpp.h"
#include "httpp/utils.hpp"

#include "command.hpp"
#include "internal/env_file.hpp"
#include "common.hpp"

namespace {

// The help in color: the titles of the groups (OPTIONS, SUBCOMMANDS, ...) in bold, the names of options and subcommands in cyan. CLI11 pads a
// name with spaces by its length, so the color goes around the names after CLI11 has made the line, never into a name before it.
class colored_help final : public CLI::Formatter {
public:
    std::string make_option(const CLI::Option* opt, bool is_positional) const override {
        std::string line = CLI::Formatter::make_option(opt, is_positional);
        std::vector<std::string> names; // what to color: the flags of an option (CLI11 spaces "-h," and "--help" apart), or the name of a positional
        if (is_positional) {
            names.push_back(opt->get_name(true, false));
        } else {
            for (const std::string& s : opt->get_snames()) names.push_back("-" + s);
            for (const std::string& l : opt->get_lnames()) names.push_back("--" + l);
        }
        // only the left column of the first line: a description may name the same flag
        const std::size_t zone = std::min(line.size(), static_cast<std::size_t>(get_column_width()) + 2);
        std::vector<std::pair<std::size_t, std::size_t>> found; // (begin, length), none overlapping
        for (const std::string& name : names) {
            for (std::size_t at = line.find(name); at != std::string::npos && at + name.size() <= zone; at = line.find(name, at + 1)) {
                const bool taken = std::any_of(found.begin(), found.end(), [&](const auto& f) { return at < f.first + f.second && f.first < at + name.size(); });
                if (!taken) { found.emplace_back(at, name.size()); break; }
            }
        }
        std::sort(found.begin(), found.end(), [](const auto& x, const auto& y) { return x.first > y.first; }); // from the right: positions stay valid
        for (const auto& [begin, length] : found) {
            line.insert(begin + length, "\x1b[0m");
            line.insert(begin, "\x1b[36m");
        }
        return line;
    }

    std::string make_subcommand(const CLI::App* sub) const override {
        std::string line = CLI::Formatter::make_subcommand(sub);
        const std::string name = sub->get_display_name(true);
        const std::size_t at = line.find(name);
        if (at == std::string::npos) return line;
        line.insert(at + name.size(), "\x1b[0m");
        line.insert(at, "\x1b[36m");
        return line;
    }

    std::string make_help(const CLI::App* app, std::string name, CLI::AppFormatMode mode) const override {
        std::string help = CLI::Formatter::make_help(app, std::move(name), mode);
        std::vector<std::string> titles = app->get_groups();
        titles.push_back(get_label("POSITIONALS"));
        titles.push_back(get_label("SUBCOMMANDS"));
        for (const CLI::App* sub : app->get_subcommands([](const CLI::App*) { return true; })) titles.push_back(sub->get_group()); // all of them, not only the parsed ones
        std::sort(titles.begin(), titles.end());
        titles.erase(std::unique(titles.begin(), titles.end()), titles.end());
        for (const std::string& title : titles) {
            const std::string plain = "\n" + title + ":\n";
            const std::size_t at = help.find(plain);
            if (at != std::string::npos) help.replace(at, plain.size(), "\n\x1b[1m" + title + "\x1b[0m:\n");
        }
        return help;
    }
};

} // namespace

int main(int argc, char** argv) {
    // The Python commands (`py run`, `py path`) are not in this executable: the `httpp` command of the Python install handles them in its own
    // process (ADR-0126). They are decided before the parser sees anything, so whatever follows `py` gets the same answer.
    if (argc >= 2) {
        const std::string first = argv[1];
        if (first == "py") {
            std::cerr << "httpp: the py commands (run, path) only exist in the Python install: run `pip install httpp` to enable them." << std::endl;
            return 2;
        }
        if (first == "run" || first == "path") {
            std::cerr << "httpp: '" << first << "' is a Python command, and Python commands go behind `py`: `httpp py " << first << "`. They only exist in "
                         "the Python install: run `pip install httpp` to enable them." << std::endl;
            return 2;
        }
    }

    CLI::App app{"httpp: a lightweight HTTP client + server toolkit."};
    app.set_version_flag("--version", std::string("httpp ") + httpp_cli::k_version);
    app.require_subcommand(0, 1);
    app.footer("The Python commands go behind py and only exist in the Python install (pip install httpp), for example:\n"
               "httpp py run main:app --reload\n"
               "httpp py path --include-dir\n"
               "httpp py --help");

    std::vector<std::unique_ptr<httpp_cli::command>> commands;
    commands.push_back(httpp_cli::make_server_command());
    commands.push_back(httpp_cli::make_browse_command());
    commands.push_back(httpp_cli::make_download_command());
    commands.push_back(httpp_cli::make_curl_command());
    for (const auto& command : commands) command->add_to(app);

    // `py` exists for --help only: it is answered before parsing.
    app.add_subcommand("py", "Python commands: run, path. Only in the Python install: pip install httpp.");

    if (httpp::supports_color(stdout)) { // the help goes to stdout
        const auto colors = std::make_shared<colored_help>();
        app.formatter(colors);
        for (CLI::App* sub : app.get_subcommands([](CLI::App*) { return true; })) sub->formatter(colors); // all of them, not only the parsed ones
    }

    // `--env-file` of a command that has it (server, browse) is read before the parser runs: an option can take its value from what the file holds
    // (ADR-0131). The command is the first word, as `py` and `run` above are.
    if (argc >= 2) {
        for (const auto& command : commands) {
            if (!command->reads_env_file() || command->name() != argv[1]) continue;
            try {
                httpp::detail::load_env_file(false, argc, argv);
            } catch (const std::exception& e) {
                std::cerr << "httpp: error: " << e.what() << std::endl;
                return 1;
            }
        }
    }

    try {
        app.parse(argc, argv);
    } catch (const CLI::ParseError& e) {
        int code = app.exit(e);
        return code == 0 ? 0 : 2;
    }

    for (const auto& command : commands) {
        if (command->parsed()) return command->run(argc);
    }

    std::cout << app.help() << std::flush;
    return 1;
}
