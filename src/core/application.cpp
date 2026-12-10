// httpp::application (ADR-0130): the options every server has, read from argc/argv, and the serving that follows. The options and the serving are
// httpp::detail::server_options, which `httpp server` and `httpp browse` use as well; CLI11 appears here and nowhere in the public header.

#include "httpp/application.hpp"

#include "internal/server_options.hpp"

#include "httpp/path.hpp"
#include "httpp/utils.hpp"

#include <iostream>
#include <stdexcept>
#include <utility>

namespace httpp {

struct application::impl {
    std::string name;
    std::string description;
    std::string version;
    httpp::server srv;
    detail::server_options net;
    bool read_dotenv = false;
    std::vector<std::function<void(CLI::App&)>> own_options; // each adds one option of the program to the parser that run() makes
    std::vector<std::function<void(httpp::server)>> mounts;
    std::function<void(httpp::server&)> after_bind;

    int fail(const std::string& message) const {
        std::cerr << name << ": error: " << message << std::endl;
        return 1;
    }
};

namespace {

// Phase one of a run: --env-file is looked for by a parser of its own, because what the file holds must be in the environment before the real
// parser runs (an option can take its value from a variable, like --ssl-keyfile-password). Everything else is left alone, --help included.
// A command line this small parser cannot read is left for the real one to report.
void load_environment(bool read_dotenv, int argc, const char* const* argv) {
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
    } else if (read_dotenv) {
        const httpp::path found = httpp::dotenv::find();
        if (!found.empty()) httpp::dotenv::load(found);
    }
}

} // namespace

application::application(std::string name, std::string description) : impl_(std::make_unique<impl>()) {
    if (name.empty()) throw std::invalid_argument("httpp::application: the name is empty");
    impl_->name = std::move(name);
    impl_->description = std::move(description);
    impl_->net.host = "127.0.0.1";
}

application::application(application&&) noexcept = default;
application& application::operator=(application&&) noexcept = default;
application::~application() = default;

application& application::version(std::string text) {
    impl_->version = std::move(text);
    return *this;
}

application& application::host(std::string address) {
    if (address.empty()) throw std::invalid_argument("httpp::application::host: the address is empty");
    impl_->net.host = std::move(address);
    return *this;
}

application& application::port(int number) {
    if (number < 0 || number > 65535) throw std::invalid_argument("httpp::application::port: the port must be 0 to 65535");
    impl_->net.port = number;
    return *this;
}

application& application::dotenv(bool on) {
    impl_->read_dotenv = on;
    return *this;
}

application& application::option(std::string names, std::string& target, std::string help) {
    impl_->own_options.push_back([names = std::move(names), &target, help = std::move(help)](CLI::App& cli) {
        cli.add_option(names, target, help)->capture_default_str();
    });
    return *this;
}

application& application::option(std::string names, int& target, std::string help) {
    impl_->own_options.push_back([names = std::move(names), &target, help = std::move(help)](CLI::App& cli) {
        cli.add_option(names, target, help)->capture_default_str();
    });
    return *this;
}

application& application::option(std::string names, double& target, std::string help) {
    impl_->own_options.push_back([names = std::move(names), &target, help = std::move(help)](CLI::App& cli) {
        cli.add_option(names, target, help)->capture_default_str();
    });
    return *this;
}

application& application::flag(std::string names, bool& target, std::string help) {
    impl_->own_options.push_back([names = std::move(names), &target, help = std::move(help)](CLI::App& cli) { cli.add_flag(names, target, help); });
    return *this;
}

httpp::server application::server() const { return impl_->srv; }

void application::add_mount(std::function<void(httpp::server)> mount_it) { impl_->mounts.push_back(std::move(mount_it)); }

application& application::after_bind(std::function<void(httpp::server&)> hook) {
    impl_->after_bind = std::move(hook);
    return *this;
}

int application::run(const std::vector<std::string>& args) {
    std::vector<const char*> words;
    words.reserve(args.size() + 1);
    words.push_back(impl_->name.c_str());
    for (const std::string& arg : args) words.push_back(arg.c_str());
    return run(static_cast<int>(words.size()), words.data());
}

int application::run(int argc, const char* const* argv) {
    impl& m = *impl_;

    try {
        load_environment(m.read_dotenv, argc, argv);
    } catch (const std::exception& e) {
        return m.fail(e.what());
    }

    CLI::App cli{m.description, m.name};
    std::string env_file; // read by load_environment(); here it only has to be a known option, so it is accepted and shown in the help
    try {
        if (!m.version.empty()) cli.set_version_flag("--version", m.version);
        for (const auto& add : m.own_options) add(cli);
        m.net.add_host(&cli, "The address to listen on (the default keeps the server on this computer; use 0.0.0.0 for every interface, with no guard)");
        m.net.add_port(&cli);
        m.net.add_no_banner(&cli);
        m.net.add_tls(&cli);
        m.net.add_shutdown_timeout(&cli);
        m.net.add_log_level(&cli);
        cli.add_option("--env-file", env_file, "Read this .env file first (a variable that is already set is kept)")->type_name("FILE");
    } catch (const std::exception& e) { // an option of the program that has the name of another one
        return m.fail(e.what());
    }

    try {
        cli.parse(argc, argv);
    } catch (const CLI::ParseError& e) {
        const int code = cli.exit(e);
        return code == 0 ? 0 : 2;
    }

    try {
        for (const auto& mount_it : m.mounts) mount_it(m.srv);
        m.net.apply_tls(m.srv);
    } catch (const std::exception& e) {
        return m.fail(e.what());
    }
    return m.net.serve(m.srv, m.name, m.name, m.after_bind);
}

} // namespace httpp
