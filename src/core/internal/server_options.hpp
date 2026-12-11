#pragma once

// The command line options that every program which serves has (ADR-0130): the address, the port, the TLS files, the shutdown time, the log
// level, the banner and --env-file (ADR-0131, read by env_file.hpp), and what happens after they are read: log level, the loopback guard, the banner, bind, the address line, listen
// until a signal. `httpp server`, `httpp browse` and httpp::application all use this one class, so an option has one name, one help text
// and one meaning everywhere.
//
// Header only on purpose: httpp_core and the httpp executable each compile their own copy, so nothing here is exported from the shared
// library and CLI11 stays out of every public header.

#include <chrono>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "CLI11.hpp"

#include "httpp/banner.hpp"
#include "httpp/logging.hpp"
#include "httpp/middleware.hpp"
#include "httpp/path.hpp"
#include "httpp/server.hpp"

namespace httpp::detail {

// The names --log-level accepts: the ones httpp::set_log_level(string) knows.
inline const std::vector<std::string>& log_level_names() {
    static const std::vector<std::string> names = {"trace", "debug", "info", "warning", "error", "off"};
    return names;
}

// True for an address that only this computer can reach: "localhost", ::1 and 127.x.x.x.
inline bool is_loopback_host(const std::string& host) {
    return host == "localhost" || host == "::1" || host == "[::1]" || host.compare(0, 4, "127.") == 0;
}

class server_options {
public:
    // The values are the defaults before the command line is read and the values after it.
    std::string host = "0.0.0.0";
    int port = 8000;
    double grace = 10; // seconds
    std::string log_level = "info";
    bool no_banner = false;
    std::string certfile;
    std::string keyfile;
    std::string keyfile_password;
    std::string env_file; // read by load_env_file() before the parser runs; here the option only has to exist, to be accepted and shown in the help

    // ---- one function for each option, so a command can put them in the order of its own help ----

    void add_host(CLI::App* cmd, const std::string& help) { cmd->add_option("--host", host, help)->capture_default_str(); }

    void add_port(CLI::App* cmd) {
        cmd->add_option("--port,-p", port, "0 lets the system choose a free port (the address printed at start says which)")
            ->check(CLI::Range(0, 65535))->capture_default_str();
    }

    void add_no_banner(CLI::App* cmd) { cmd->add_flag("--no-banner", no_banner, "Do not print the banner on a terminal"); }

    // HTTPS, with the same option names as `httpp run`. The password of an encrypted key can come from the environment so it stays out of the
    // process list.
    void add_tls(CLI::App* cmd) {
        CLI::Validator existing_file = CLI::ExistingFile;
        existing_file.description(""); // otherwise the help says FILE:FILE
        auto* cert = cmd->add_option("--ssl-certfile", certfile, "Serve https: the certificate chain (PEM, leaf first)")
                         ->type_name("FILE")->check(existing_file);
        auto* key = cmd->add_option("--ssl-keyfile", keyfile, "The private key (PEM) of --ssl-certfile")
                        ->type_name("FILE")->check(existing_file);
        cert->needs(key);
        key->needs(cert);
        cmd->add_option("--ssl-keyfile-password", keyfile_password,
                        "The password of an encrypted --ssl-keyfile (or set HTTPP_SSL_KEYFILE_PASSWORD, which keeps it out of the process list)")
            ->type_name("PASSWORD")->envname("HTTPP_SSL_KEYFILE_PASSWORD");
    }

    void add_shutdown_timeout(CLI::App* cmd) {
        cmd->add_option("--shutdown-timeout", grace, "On Ctrl+C or SIGTERM, how long requests in progress may take to finish")
            ->check(CLI::NonNegativeNumber)->capture_default_str()->type_name("SECONDS");
    }

    void add_env_file(CLI::App* cmd) {
        cmd->add_option("--env-file", env_file, "Read this .env file first (a variable that is already set is kept)")->type_name("FILE");
    }

    void add_log_level(CLI::App* cmd) {
        cmd->add_option("--log-level", log_level, "What goes to stderr: info is the address and one line per request, off is nothing")
            ->check(CLI::IsMember(log_level_names()))->capture_default_str();
    }

    // ---- after the command line was read ----

    bool tls_on() const { return !certfile.empty(); }

    // Turns https on when the certificate options were given. Throws what server::tls throws (an unreadable or wrong file).
    void apply_tls(httpp::server& srv) const {
        if (tls_on()) srv.tls(httpp::path(certfile), httpp::path(keyfile), keyfile_password);
    }

    // Sets the log level, guards a loopback address, shows the banner, binds (so the address is known), says where it is, calls `after_bind`
    // (when there is one), then serves until Ctrl+C or SIGTERM. `what` starts the address line ("Serving 'dir'"), `program` starts an error.
    // Returns the exit code: 0 after a normal stop, 1 when the server could not listen.
    int serve(httpp::server& srv, const std::string& what, const std::string& program,
              const std::function<void(httpp::server&)>& after_bind = nullptr) const {
        httpp::set_log_level(log_level); // the option value is checked by CLI11 against log_level_names()
        // A server on the loopback address is meant for this computer only, yet any web page the user opens can reach it: with DNS rebinding the
        // page's own name is made to point at 127.0.0.1 and its script then reads every answer as "same origin". The browser still sends that name
        // as the Host header, so only the names of the loopback address itself are served (the port is not compared). On any other address the
        // names are not known, so nothing is refused.
        if (is_loopback_host(host)) {
            const std::string own = host == "::1" ? "[::1]" : host;
            httpp::trusted_host({"localhost", "127.0.0.1", "[::1]", own}).www_redirect(false).install(srv);
        }
        if (!no_banner && log_level != "off") httpp::print_banner(); // a terminal only: a pipe, a log file and a CI run never see it
        if (!srv.bind(host, port)) {
            std::cerr << program << ": error: cannot listen on " << host << ":" << port << std::endl;
            return 1;
        }
        std::cout << what << " at " << srv.url() << std::endl;
        if (after_bind) after_bind(srv);
        return srv.listen_until_signal(std::chrono::milliseconds(static_cast<long long>(grace * 1000.0))) ? 0 : 1;
    }
};

} // namespace httpp::detail
