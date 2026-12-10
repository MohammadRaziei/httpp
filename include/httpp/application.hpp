#pragma once

// A program that serves, with the command line it needs (ADR-0130): `httpp::application` reads argc and argv, puts the options every server has
// (--host, --port, --ssl-certfile, --ssl-keyfile, --shutdown-timeout, --log-level, --no-banner, --env-file, --help) in front of the program, mounts the
// parts it was given, and serves until Ctrl+C or SIGTERM. The same options as `httpp server` and `httpp browse`: one definition for all three.
//
//     int main(int argc, char** argv) {
//         httpp::application app("myapp", "A small service.");
//         app.server().get("/ping", [](const httpp::server_request&, httpp::response& res) { res.body = "pong"; });
//         app.mount(httpp::swagger("/openapi.json"));                        // each part under the base its class declares ("/docs" here)
//         app.mount(httpp::directory("public"), "/static");                  // or under a base of your own
//         return app.run(argc, argv);
//     }
//
// What it does not do: it owns no event loop and no thread (the server does, as always), it does not read a config file, and it does not
// watch files. It is the code every `main()` of a server would write anyway.
//
// Mountable parts (httpp::mountable: directory, file_browser, swagger, and any class of your own that derives from it):
//   - app.mount(part)            the part goes under the base that its own class declares as the default of mount()
//   - app.mount(part, "/base")   under that base
//   - app.mount(make)            `make` is a function that returns the part. It is called after the command line was read, so the part can
//   - app.mount(make, "/base")   depend on an option: `std::string root = "."; app.option("--root", root, "Folder"); app.mount([&] { return httpp::file_browser(root); }, "/files");`
// Parts are mounted in the order they were given, before the server starts to listen. A part that refuses (a base it does not accept, a folder that
// does not exist: std::invalid_argument) makes run() print the reason and return 1; nothing is served then.
//
// A part and a `make` are copied into the application, so they must be copyable (the three parts of httpp are).

#include "httpp/export.hpp"
#include "httpp/server.hpp"

#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace httpp {

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251) // the std members of the exported classes are private and never touched by a caller
#endif

class application {
public:
    // `name` is the program's name in the help, in the address line ("myapp at http://127.0.0.1:8000/") and in errors; `description` is the first
    // line of the help. Throws std::invalid_argument for an empty name.
    HTTPP_API explicit application(std::string name, std::string description = std::string());
    HTTPP_API application(application&&) noexcept;
    HTTPP_API application& operator=(application&&) noexcept;
    application(const application&) = delete;
    application& operator=(const application&) = delete;
    HTTPP_API ~application();

    // ---- the defaults of the standard options (the command line still wins) ----

    // `--version` prints this text and exits. Without it there is no --version.
    HTTPP_API application& version(std::string text);
    // The address to listen on. Default "127.0.0.1": this computer only, and on that address only requests addressed to a loopback name are served
    // (the guard against DNS rebinding that `httpp browse` has). Use "0.0.0.0" for every interface; no guard is installed then.
    HTTPP_API application& host(std::string address);
    // The port, 0 to let the system choose. Default 8000. Throws std::invalid_argument outside 0..65535.
    HTTPP_API application& port(int number);
    // Read a `.env` file before the command line is parsed (httpp::dotenv, ADR-0129): the nearest one from the current folder upward, if there is
    // one. A variable that is already set is kept. `--env-file FILE` always works and names the file to read instead (an error if it is missing).
    // Default off: reading a file nobody asked for is a surprise.
    HTTPP_API application& dotenv(bool on = true);

    // ---- options of the program itself ----
    // `names` is CLI11's form: "--db", "--db,-d", "-v". The value goes into `target`, which must stay alive until run() returns; what it holds
    // now is the default, and the help shows it. `help` is the line in the help. A name that is already an option here makes run() print the
    // reason and return 1.
    HTTPP_API application& option(std::string names, std::string& target, std::string help = std::string());
    HTTPP_API application& option(std::string names, int& target, std::string help = std::string());
    HTTPP_API application& option(std::string names, double& target, std::string help = std::string());
    // A switch without a value: it sets `target` to true when it is given.
    HTTPP_API application& flag(std::string names, bool& target, std::string help = std::string());

    // ---- what is served ----

    // The server that run() serves: a handle (ADR-0081), so routes, hooks and settings made through it are the application's. Settings that run()
    // owns (the address, TLS, the log level) are taken from the command line when run() starts.
    HTTPP_API httpp::server server() const;

    template <class M, std::enable_if_t<std::is_base_of_v<mountable, M>, int> = 0>
    application& mount(M part) {
        add_mount([part = std::move(part)](httpp::server s) { part.mount(s); });
        return *this;
    }
    template <class M, std::enable_if_t<std::is_base_of_v<mountable, M>, int> = 0>
    application& mount(M part, std::string base) {
        add_mount([part = std::move(part), base = std::move(base)](httpp::server s) { part.mount(s, base); });
        return *this;
    }
    template <class F, std::enable_if_t<!std::is_base_of_v<mountable, F> && std::is_invocable_v<F&>, int> = 0>
    application& mount(F make) {
        add_mount([make = std::move(make)](httpp::server s) mutable {
            auto part = make();
            static_assert(std::is_base_of_v<mountable, decltype(part)>, "the function given to mount() must return a httpp::mountable");
            part.mount(s);
        });
        return *this;
    }
    template <class F, std::enable_if_t<!std::is_base_of_v<mountable, F> && std::is_invocable_v<F&>, int> = 0>
    application& mount(F make, std::string base) {
        add_mount([make = std::move(make), base = std::move(base)](httpp::server s) mutable {
            auto part = make();
            static_assert(std::is_base_of_v<mountable, decltype(part)>, "the function given to mount() must return a httpp::mountable");
            part.mount(s, base);
        });
        return *this;
    }

    // Called once the server is bound and its address is known, just before it starts to listen: the place to print more, or to start something
    // that needs the address. `s` is the server (url() is set).
    HTTPP_API application& after_bind(std::function<void(httpp::server&)> hook);

    // ---- run ----

    // Reads `.env` (when asked), parses the command line, mounts the parts, binds, and serves until a signal. `argv[0]` is the program's name as
    // main() gets it. Returns the exit code for main():
    //   0  a normal stop, or --help / --version
    //   1  it could not start: the address is in use, a part refused, a TLS file is wrong, the .env file is missing or malformed
    //   2  the command line is wrong (the reason and the usage went to stderr)
    // Call it once: it mounts the parts on the server each time it runs.
    HTTPP_API int run(int argc, const char* const* argv);
    // The same for a list of words that does not hold the program's name (for tests, and for a program that builds its own command line).
    HTTPP_API int run(const std::vector<std::string>& args);

private:
    HTTPP_API void add_mount(std::function<void(httpp::server)> mount_it);

    struct impl;
    std::unique_ptr<impl> impl_;
};

#ifdef _MSC_VER
#pragma warning(pop)
#endif

} // namespace httpp
