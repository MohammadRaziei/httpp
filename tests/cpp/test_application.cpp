// httpp::application (ADR-0130): the standard options, own options, mountable parts (a value and a function that makes one), the exit codes,
// and the .env file. Each test runs the application on port 0 and asks the running server through the after_bind hook.
#include "utest/utest.h"
#include "httpp/application.hpp"
#include "httpp/client.hpp"
#include "httpp/file_browser.hpp"
#include "httpp/path.hpp"
#include "httpp/server.hpp"
#include "httpp/swagger.hpp"
#include "httpp/utils.hpp"

#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace env = httpp::env;

static_assert(!std::is_copy_constructible_v<httpp::application>, "an application is not copied");
static_assert(std::is_nothrow_move_constructible_v<httpp::application>, "an application can be returned from a function");

namespace {

struct reply {
    int status = 0;
    std::string body;
};

// GET with a few tries: the server may need a moment after bind() before it accepts (a refused connection is status 0).
reply get(const std::string& url) {
    reply last;
    for (int attempt = 0; attempt < 100; ++attempt) {
        const auto answer = httpp::client::fetch(url);
        last.status = answer.status;
        last.body = answer.body;
        if (last.status != 0) return last;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return last;
}

std::string without_slash(std::string url) {
    if (!url.empty() && url.back() == '/') url.pop_back();
    return url;
}

// Runs `app` with `args` (plus the options that keep a test quiet and on a free port). Once the server is bound, `probe` is called on another
// thread with the address (no trailing '/'), and when it returns the server is shut down, so run() returns. Returns the exit code of run().
int run_and_probe(httpp::application& app, std::vector<std::string> args, std::function<void(const std::string&)> probe) {
    std::thread worker;
    app.after_bind([&](httpp::server& s) {
        worker = std::thread([base = without_slash(s.url()), stop = s.stopper(), probe] {
            probe(base);
            stop.shutdown(std::chrono::milliseconds(500));
        });
    });
    for (const char* word : {"--port", "0", "--no-banner", "--log-level", "off"}) args.push_back(word);
    const int code = app.run(args);
    if (worker.joinable()) worker.join();
    return code;
}

} // namespace

UTEST(httpp_application, help_and_version_exit_with_zero_and_an_unknown_option_with_two) {
    httpp::application app("app_test", "A test program.");
    app.version("1.2.3");
    ASSERT_EQ(0, app.run(std::vector<std::string>{"--help"}));
    ASSERT_EQ(0, app.run(std::vector<std::string>{"--version"}));
    ASSERT_EQ(2, app.run(std::vector<std::string>{"--no-such-option"}));
    ASSERT_EQ(2, app.run(std::vector<std::string>{"--port", "70000"}));

    httpp::application plain("app_test");
    ASSERT_EQ(2, plain.run(std::vector<std::string>{"--version"})); // no version was given: no such option
}

UTEST(httpp_application, a_name_a_port_and_a_host_that_cannot_be_used_are_refused_at_once) {
    bool name_refused = false, port_refused = false, host_refused = false;
    try { httpp::application app(""); } catch (const std::invalid_argument&) { name_refused = true; }
    httpp::application app("app_test");
    try { app.port(70000); } catch (const std::invalid_argument&) { port_refused = true; }
    try { app.host(""); } catch (const std::invalid_argument&) { host_refused = true; }
    ASSERT_TRUE(name_refused);
    ASSERT_TRUE(port_refused);
    ASSERT_TRUE(host_refused);
}

UTEST(httpp_application, routes_made_on_the_server_handle_are_served) {
    httpp::application app("app_test");
    httpp::server srv = app.server();
    srv.get("/ping", [](const httpp::server_request&, httpp::response& res) { res.body = "pong"; });
    int status = 0;
    std::string body;
    ASSERT_EQ(0, run_and_probe(app, {}, [&](const std::string& base) {
        const auto r = get(base + "/ping");
        status = r.status;
        body = r.body;
    }));
    ASSERT_EQ(200, status);
    ASSERT_STREQ("pong", body.c_str());
}

UTEST(httpp_application, options_of_the_program_are_read_into_their_targets) {
    httpp::application app("app_test");
    std::string name = "nobody";
    int count = 1;
    double ratio = 0.5;
    bool loud = false;
    app.option("--name", name, "Who").option("--count", count, "How many").option("--ratio", ratio).flag("--loud", loud, "Say it louder");
    ASSERT_EQ(0, run_and_probe(app, {"--name", "bob", "--count", "7", "--ratio", "2.5", "--loud"}, [](const std::string& base) { get(base + "/"); }));
    ASSERT_STREQ("bob", name.c_str());
    ASSERT_EQ(7, count);
    ASSERT_TRUE(ratio == 2.5);
    ASSERT_TRUE(loud);
}

UTEST(httpp_application, an_own_option_with_the_name_of_a_standard_one_is_an_error_not_a_crash) {
    httpp::application app("app_test");
    bool flag = false;
    app.flag("--port", flag);
    ASSERT_EQ(1, app.run(std::vector<std::string>{}));
}

UTEST(httpp_application, parts_are_mounted_under_their_own_default_base_or_under_the_one_given) {
    httpp::temp_path dir("httpp_app_");
    (dir / "a.txt").write_text("hello from the folder");
    httpp::application app("app_test");
    app.mount(httpp::swagger("/openapi.json")); // the base swagger declares: /docs
    app.mount(httpp::directory(dir.get()), "/static");
    app.mount(httpp::file_browser(dir.get()), "/files");
    int docs = 0, file_status = 0, files = 0;
    std::string file_body;
    ASSERT_EQ(0, run_and_probe(app, {}, [&](const std::string& base) {
        docs = get(base + "/docs").status;
        const auto file = get(base + "/static/a.txt");
        file_status = file.status;
        file_body = file.body;
        files = get(base + "/files").status;
    }));
    ASSERT_EQ(200, docs);
    ASSERT_EQ(200, file_status);
    ASSERT_STREQ("hello from the folder", file_body.c_str());
    ASSERT_EQ(200, files);
}

UTEST(httpp_application, a_function_that_makes_the_part_runs_after_the_command_line_was_read) {
    httpp::temp_path dir("httpp_app_");
    (dir / "a.txt").write_text("from the option");
    httpp::application app("app_test");
    std::string root = "does_not_exist"; // the default; the command line replaces it before the function runs
    app.option("--root", root, "The folder to serve");
    app.mount([&] { return httpp::directory(root); }, "/files");
    int status = 0;
    std::string body;
    ASSERT_EQ(0, run_and_probe(app, {"--root", dir->str()}, [&](const std::string& base) {
        const auto r = get(base + "/files/a.txt");
        status = r.status;
        body = r.body;
    }));
    ASSERT_EQ(200, status);
    ASSERT_STREQ("from the option", body.c_str());
}

UTEST(httpp_application, a_part_that_refuses_stops_the_start_with_exit_code_one) {
    httpp::application app("app_test");
    app.mount(httpp::swagger("/openapi.json"), "no_leading_slash"); // swagger refuses it: std::invalid_argument
    bool bound = false;
    app.after_bind([&](httpp::server&) { bound = true; });
    ASSERT_EQ(1, app.run(std::vector<std::string>{"--port", "0", "--no-banner", "--log-level", "off"}));
    ASSERT_FALSE(bound); // nothing listened
}

UTEST(httpp_application, env_file_is_read_before_the_command_line_and_a_missing_one_is_an_error) {
    httpp::temp_path dir("httpp_app_");
    (dir / "app.env").write_text("HTTPP_TEST_APP_FROM_FILE=from-file\n");
    env::scope variable("HTTPP_TEST_APP_FROM_FILE");
    httpp::application app("app_test");
    ASSERT_EQ(0, run_and_probe(app, {"--env-file", (dir / "app.env").str()}, [](const std::string& base) { get(base + "/"); }));
    ASSERT_TRUE(env::get("HTTPP_TEST_APP_FROM_FILE").has_value());
    ASSERT_STREQ("from-file", env::get("HTTPP_TEST_APP_FROM_FILE")->c_str());

    httpp::application missing("app_test");
    ASSERT_EQ(1, missing.run(std::vector<std::string>{"--env-file", (dir / "none.env").str()}));
}

UTEST(httpp_application, a_malformed_env_file_is_an_error_and_serves_nothing) {
    httpp::temp_path dir("httpp_app_");
    (dir / "bad.env").write_text("this is not an assignment\n");
    httpp::application app("app_test");
    bool bound = false;
    app.after_bind([&](httpp::server&) { bound = true; });
    ASSERT_EQ(1, app.run(std::vector<std::string>{"--env-file", (dir / "bad.env").str(), "--port", "0"}));
    ASSERT_FALSE(bound);
}
