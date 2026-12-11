#pragma once

// A native command of `httpp` (ADR-0128): it adds its subcommand, options included, to the application, and runs when it was the one parsed.

#include <memory>
#include <string>

#include "CLI11.hpp"

namespace httpp_cli {

class command {
public:
    virtual ~command() = default;

    // Adds the subcommand and all its options to `app`.
    void add_to(CLI::App& app) { sub_ = define(app); }

    // True when the command line named this command.
    bool parsed() const { return sub_ != nullptr && sub_->parsed(); }

    // The word that names this command on the command line ("server"), empty before add_to().
    std::string name() const { return sub_ != nullptr ? sub_->get_name() : std::string(); }

    // True for a command that has --env-file: main() loads the file before the parser runs (ADR-0131).
    virtual bool reads_env_file() const { return false; }

    // Runs the command after the command line was parsed. `argc` is the argc of main (the words typed, the program name included).
    virtual int run(int argc) = 0;

protected:
    // Creates the subcommand in `app`, defines its options and returns it.
    virtual CLI::App* define(CLI::App& app) = 0;

private:
    CLI::App* sub_ = nullptr;
};

std::unique_ptr<command> make_server_command();
std::unique_ptr<command> make_browse_command();
std::unique_ptr<command> make_download_command();
std::unique_ptr<command> make_curl_command();

} // namespace httpp_cli
