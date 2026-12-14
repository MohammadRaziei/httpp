#include <atomic>
#include <chrono>
#include <mutex>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "utest/utest.h"
#include "httpp/logging.hpp"
#include "httpp/client.hpp"
#include "local_server.hpp"

// httpp::logging: levels, the logger tree, handlers, the formatter. Every test uses its own logger names
// ("test.logging.<case>") and handlers it adds itself, so tests do not see each other and the root logger
// is left as it was found.

#define ASSERT_SAME(a, b) ASSERT_TRUE(std::string(a) == std::string(b))
#define ASSERT_THROWS(expr, type)                                  \
    do {                                                           \
        bool threw_ = false;                                       \
        try { (void)(expr); } catch (const type&) { threw_ = true; } \
        ASSERT_TRUE(threw_);                                       \
    } while (0)

namespace {

namespace lg = httpp::logging;

struct collector {
    std::vector<std::string> messages;
    std::vector<lg::level> levels;
};

// A handler that appends each record to a collector (through the callback handler).
lg::callback_handler into(collector& c) {
    return lg::callback_handler([&c](const lg::record& r) {
        c.messages.emplace_back(r.message);
        c.levels.push_back(r.levelno);
    });
}

// A name inside the folder of this process (one per process, removed with its content when the process ends), so the tests
// leave nothing behind in the build directory.
httpp::path tmp(const char* name) {
    static const httpp::temp_path dir("httpp_logging_test_");
    return dir.get() / name;
}

// The file as text: a file_handler writes native line ends (CRLF on Windows, as Python's FileHandler does), and
// reading in text mode gives them back as "\n".
std::string slurp(const httpp::path& p) {
    std::ifstream f(p.native());
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

// A temporary FILE for a stream_handler (tmpfile_s is the form MSVC asks for).
std::FILE* temp_file() {
#if defined(_MSC_VER)
    std::FILE* f = nullptr;
    return tmpfile_s(&f) == 0 ? f : nullptr;
#else
    return std::tmpfile();
#endif
}

lg::record make_record(const char* name, lg::level lv, const char* message, std::chrono::milliseconds since_epoch) {
    return lg::record{{}, name, lv, message, std::chrono::system_clock::time_point(since_epoch), std::this_thread::get_id()};
}

}  // namespace

// ------------------------------------------------------------------------------------ levels

UTEST(httpp_logging_tests, test_level_names_and_numbers_are_pythons) {
    ASSERT_EQ(int(lg::level::debug), 10);
    ASSERT_EQ(int(lg::level::info), 20);
    ASSERT_EQ(int(lg::level::warning), 30);
    ASSERT_EQ(int(lg::level::error), 40);
    ASSERT_EQ(int(lg::level::critical), 50);
    ASSERT_SAME(lg::level_name(lg::level::notset), "NOTSET");
    ASSERT_SAME(lg::level_name(lg::level::warning), "WARNING");
    ASSERT_SAME(lg::level_name(lg::level::critical), "CRITICAL");
    ASSERT_SAME(lg::level_name(lg::level(25)), "Level 25");
    ASSERT_EQ(int(lg::level::off), 60);  // above critical, a threshold only (ADR-0011)
    ASSERT_SAME(lg::level_name(lg::level::off), "OFF");
}

// `off` on a logger lets nothing through, not even a critical line (ADR-0011: one level type, in the tree and in set_log_level).
UTEST(httpp_logging_tests, test_a_logger_at_off_drops_everything) {
    auto& log = lg::get_logger("off_level_probe");
    log.set_propagate(false);
    int seen = 0;
    log.add_handler(lg::callback_handler([&seen](const lg::record&) { ++seen; }));
    log.set_level(lg::level::off);
    log.critical("x");
    log.error("x");
    ASSERT_EQ(seen, 0);
    ASSERT_FALSE(log.is_enabled_for(lg::level::critical));
    log.set_level(lg::level::critical);
    log.critical("x");
    ASSERT_EQ(seen, 1);
}

UTEST(httpp_logging_tests, test_level_from_string) {
    ASSERT_TRUE(lg::level_from_string("debug") == lg::level::debug);
    ASSERT_TRUE(lg::level_from_string("  Info ") == lg::level::info);
    ASSERT_TRUE(lg::level_from_string("WARN") == lg::level::warning);
    ASSERT_TRUE(lg::level_from_string("warning") == lg::level::warning);
    ASSERT_TRUE(lg::level_from_string("fatal") == lg::level::critical);
    ASSERT_TRUE(lg::level_from_string("OFF") == lg::level::off);
    ASSERT_TRUE(lg::level_from_string("25") == lg::level(25));
    ASSERT_TRUE(!lg::level_from_string("").has_value());
    ASSERT_TRUE(!lg::level_from_string("loud").has_value());
    ASSERT_TRUE(!lg::level_from_string("-5").has_value());
    ASSERT_TRUE(!lg::level_from_string("12345").has_value());
}

// ------------------------------------------------------------------------- the registry and tree

UTEST(httpp_logging_tests, test_get_logger_returns_the_same_logger_for_a_name) {
    lg::logger& a = lg::get_logger("test.logging.same");
    lg::logger& b = lg::get_logger("test.logging.same");
    ASSERT_TRUE(&a == &b);
    ASSERT_SAME(a.name(), "test.logging.same");
    ASSERT_TRUE(&lg::get_logger() == &lg::get_logger("root"));
    ASSERT_SAME(lg::get_logger().name(), "root");
    ASSERT_TRUE(lg::get_logger().parent() == nullptr);
    ASSERT_TRUE(lg::get_logger().get_level() == lg::level::warning);
}

UTEST(httpp_logging_tests, test_dotted_names_make_a_tree) {
    lg::logger& top = lg::get_logger("test.logging.tree");
    lg::logger& mid = lg::get_logger("test.logging.tree.mid");
    lg::logger& leaf = lg::get_logger("test.logging.tree.mid.leaf");
    ASSERT_TRUE(leaf.parent() == &mid);
    ASSERT_TRUE(mid.parent() == &top);
    ASSERT_TRUE(top.parent() != nullptr);
    // a name with no logger above it hangs from the root
    ASSERT_TRUE(lg::get_logger("test_logging_alone").parent() == &lg::get_logger());
    // httpp's own loggers all sit under "httpp"
    ASSERT_TRUE(lg::get_logger("httpp").parent() == &lg::get_logger());
    ASSERT_TRUE(lg::get_logger("httpp.simd").parent() == &lg::get_logger("httpp"));
}

UTEST(httpp_logging_tests, test_a_logger_made_before_its_parent_is_adopted_by_it) {
    lg::logger& leaf = lg::get_logger("test.logging.late.a.b.c");
    ASSERT_TRUE(leaf.parent() != nullptr);
    lg::logger& deep = lg::get_logger("test.logging.late.a.b");  // closer ancestor, made afterwards
    ASSERT_TRUE(leaf.parent() == &deep);
    lg::logger& far_up = lg::get_logger("test.logging.late.a");
    ASSERT_TRUE(deep.parent() == &far_up);
    ASSERT_TRUE(leaf.parent() == &deep);  // still the nearest one
}

// ---------------------------------------------------------------------------------------- levels

UTEST(httpp_logging_tests, test_effective_level_comes_from_the_nearest_set_ancestor) {
    lg::logger& parent = lg::get_logger("test.logging.eff");
    lg::logger& child = lg::get_logger("test.logging.eff.child");
    ASSERT_TRUE(parent.get_level() == lg::level::notset);
    ASSERT_TRUE(child.effective_level() == lg::level::warning);  // from the root
    parent.set_level(lg::level::info);
    ASSERT_TRUE(child.get_level() == lg::level::notset);
    ASSERT_TRUE(child.effective_level() == lg::level::info);
    ASSERT_TRUE(child.is_enabled_for(lg::level::info));
    ASSERT_TRUE(!child.is_enabled_for(lg::level::debug));
    child.set_level(lg::level::debug);
    ASSERT_TRUE(child.is_enabled_for(lg::level::debug));
    ASSERT_TRUE(parent.effective_level() == lg::level::info);  // the child's level does not go up
    parent.set_level(lg::level::notset);
    child.set_level(lg::level::notset);
}

UTEST(httpp_logging_tests, test_a_disabled_level_builds_nothing_and_an_enabled_one_formats_printf_style) {
    lg::logger& log = lg::get_logger("test.logging.printf");
    collector c;
    auto& h = log.add_handler(into(c));
    log.set_level(lg::level::info);

    log.debug("not %d", 1);
    log.info("loaded %dx%d (%s) %.2f", 640, 480, "photo", 1.5);
    log.warning("%s", "100%");
    log.error("e");
    log.critical("c");
    log.log(lg::level(25), "between %d", 25);
    log.log(lg::level::debug, "also dropped");

    ASSERT_EQ(int(c.messages.size()), 5);
    ASSERT_SAME(c.messages[0], "loaded 640x480 (photo) 1.50");
    ASSERT_SAME(c.messages[1], "100%");
    ASSERT_SAME(c.messages[2], "e");
    ASSERT_SAME(c.messages[3], "c");
    ASSERT_SAME(c.messages[4], "between 25");
    ASSERT_TRUE(c.levels[0] == lg::level::info);
    ASSERT_TRUE(c.levels[4] == lg::level(25));

    log.remove_handler(h);
    log.set_level(lg::level::notset);
}

// ---------------------------------------------------------------------------------------- handlers

UTEST(httpp_logging_tests, test_records_go_up_to_the_parents_handlers_unless_propagate_is_off) {
    lg::logger& parent = lg::get_logger("test.logging.up");
    lg::logger& child = lg::get_logger("test.logging.up.child");
    parent.set_level(lg::level::debug);
    collector on_parent, on_child;
    auto& hp = parent.add_handler(into(on_parent));
    auto& hc = child.add_handler(into(on_child));

    child.info("one");
    ASSERT_EQ(int(on_child.messages.size()), 1);
    ASSERT_EQ(int(on_parent.messages.size()), 1);
    ASSERT_TRUE(child.propagate());

    child.set_propagate(false);
    child.info("two");
    ASSERT_EQ(int(on_child.messages.size()), 2);
    ASSERT_EQ(int(on_parent.messages.size()), 1);

    child.set_propagate(true);
    parent.remove_handler(hp);
    child.remove_handler(hc);
    parent.set_level(lg::level::notset);
}

UTEST(httpp_logging_tests, test_a_handler_has_its_own_level_and_filters) {
    lg::logger& log = lg::get_logger("test.logging.hlevel");
    log.set_level(lg::level::debug);
    collector all, errors, filtered;
    auto& h1 = log.add_handler(into(all));
    auto& h2 = log.add_handler(into(errors));
    h2.set_level(lg::level::error);
    auto& h3 = log.add_handler(into(filtered));
    h3.add_filter([](const lg::record& r) { return r.message.find("keep") != std::string_view::npos; });

    log.info("keep this");
    log.info("drop this");
    log.error("keep the error");

    ASSERT_EQ(int(all.messages.size()), 3);
    ASSERT_EQ(int(errors.messages.size()), 1);
    ASSERT_SAME(errors.messages[0], "keep the error");
    ASSERT_EQ(int(filtered.messages.size()), 2);
    ASSERT_TRUE(h2.get_level() == lg::level::error);

    log.clear_handlers();
    ASSERT_EQ(int(log.handler_count()), 0);
    (void)h1;
    log.set_level(lg::level::notset);
}

UTEST(httpp_logging_tests, test_remove_handler_stops_delivery_and_has_handlers_follows_the_tree) {
    lg::logger& parent = lg::get_logger("test.logging.rm");
    lg::logger& child = lg::get_logger("test.logging.rm.child");
    ASSERT_TRUE(!child.has_handlers());
    collector c;
    auto& h = parent.add_handler(into(c));
    ASSERT_TRUE(child.has_handlers());
    child.set_propagate(false);
    ASSERT_TRUE(!child.has_handlers());
    child.set_propagate(true);

    parent.set_level(lg::level::info);
    child.info("seen");
    parent.remove_handler(h);
    child.info("not seen");
    ASSERT_EQ(int(c.messages.size()), 1);
    ASSERT_TRUE(!child.has_handlers());
    parent.set_level(lg::level::notset);
}

namespace {
struct counting_handler : lg::handler {
    int* count;
    explicit counting_handler(int* c) : count(c) {}
    void emit(const lg::record& r) override {
        ++*count;
        last = format(r);
    }
    std::string last;
};
struct throwing_handler : lg::handler {
    void emit(const lg::record&) override { throw std::runtime_error("handler failed"); }
};
}  // namespace

UTEST(httpp_logging_tests, test_a_custom_handler_uses_its_formatter_and_a_failing_one_breaks_nothing) {
    lg::logger& log = lg::get_logger("test.logging.custom");
    log.set_level(lg::level::debug);
    int count = 0;
    auto& counting = log.add_handler(counting_handler(&count));
    counting.set_formatter(lg::formatter("%(levelname)s|%(name)s|%(message)s"));
    log.add_handler(throwing_handler());
    collector after;
    log.add_handler(into(after));  // added after the failing one: it must still get the record

    log.warning("w %d", 7);  // must not throw
    ASSERT_EQ(count, 1);
    ASSERT_SAME(counting.last, "WARNING|test.logging.custom|w 7");
    ASSERT_EQ(int(after.messages.size()), 1);

    log.clear_handlers();
    log.set_level(lg::level::notset);
}

UTEST(httpp_logging_tests, test_stream_handler_writes_a_line_and_colors_only_when_asked) {
    std::FILE* plain = temp_file();
    std::FILE* colored = temp_file();
    ASSERT_TRUE(plain != nullptr && colored != nullptr);

    lg::logger& log = lg::get_logger("test.logging.stream");
    log.set_level(lg::level::debug);
    log.set_propagate(false);
    auto& h1 = log.add_handler(lg::stream_handler(plain, lg::color_mode::never));
    h1.set_formatter(lg::formatter("%(levelname)s %(message)s"));
    auto& h2 = log.add_handler(lg::stream_handler(colored, lg::color_mode::always));
    h2.set_formatter(lg::formatter("%(message)s"));

    log.warning("careful");
    log.clear_handlers();
    log.set_propagate(true);
    log.set_level(lg::level::notset);

    auto read_all = [](std::FILE* f) {
        std::rewind(f);
        std::string out;
        char buf[256];
        std::size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
        std::fclose(f);
        return out;
    };
    ASSERT_SAME(read_all(plain), "WARNING careful\n");
    ASSERT_SAME(read_all(colored), "\x1b[33mcareful\x1b[0m\n");
}

UTEST(httpp_logging_tests, test_file_handler_appends_truncates_and_reports_an_unopenable_file) {
    const auto path = tmp("httpp_test_logging.log");
    path.unlink();
    lg::logger& log = lg::get_logger("test.logging.file");
    log.set_level(lg::level::info);
    log.set_propagate(false);

    {
        auto& h = log.add_handler(lg::file_handler(path));
        h.set_formatter(lg::formatter("%(levelname)s:%(message)s"));
        log.info("first");
        log.remove_handler(h);
    }
    {
        auto& h = log.add_handler(lg::file_handler(path));  // append: the first line stays
        h.set_formatter(lg::formatter("%(levelname)s:%(message)s"));
        log.error("second");
        log.remove_handler(h);
    }
    ASSERT_SAME(slurp(path), "INFO:first\nERROR:second\n");
    {
        auto& h = log.add_handler(lg::file_handler(path, false));  // truncate
        h.set_formatter(lg::formatter("%(message)s"));
        log.info("only");
        log.remove_handler(h);
    }
    ASSERT_SAME(slurp(path), "only\n");

    ASSERT_THROWS(lg::file_handler(tmp("httpp_no_such_dir_xyz") / "x" / "y.log"), std::runtime_error);

    log.set_propagate(true);
    log.set_level(lg::level::notset);
    path.unlink();
}

UTEST(httpp_logging_tests, test_callback_handler_gets_the_whole_record) {
    lg::logger& log = lg::get_logger("test.logging.record");
    log.set_level(lg::level::debug);
    std::string name, message;
    lg::level lv = lg::level::notset;
    bool same_thread = false;
    auto& h = log.add_handler(lg::callback_handler([&](const lg::record& r) {
        name = std::string(r.name);
        message = std::string(r.message);
        lv = r.levelno;
        same_thread = r.thread == std::this_thread::get_id();
    }));
    log.error("boom %d", 3);
    log.remove_handler(h);
    ASSERT_SAME(name, "test.logging.record");
    ASSERT_SAME(message, "boom 3");
    ASSERT_TRUE(lv == lg::level::error);
    ASSERT_TRUE(same_thread);
    log.set_level(lg::level::notset);
}

UTEST(httpp_logging_tests, test_many_threads_log_without_losing_or_interleaving_records) {
    lg::logger& log = lg::get_logger("test.logging.threads");
    log.set_level(lg::level::info);
    long counted = 0;  // only touched inside the handler, which runs one record at a time
    bool whole = true;
    auto& h = log.add_handler(lg::callback_handler([&](const lg::record& r) {
        ++counted;
        if (r.message.substr(0, 4) != "msg ") whole = false;
    }));
    const int threads = 4, each = 250;
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; ++t)
        pool.emplace_back([&log, t, each] {  // `each` by value: MSVC does not see a constexpr as always usable
            for (int i = 0; i < each; ++i) log.info("msg %d %d", t, i);
        });
    for (std::thread& th : pool) th.join();
    log.remove_handler(h);
    ASSERT_EQ(int(counted), threads * each);
    ASSERT_TRUE(whole);
    log.set_level(lg::level::notset);
}

// ---- callback_handler(fn, serialized = false) (ADR-0074) ---------------------------------------------------

// Runs `body` in its own thread. A deadlock ends the program with a message (the stuck threads cannot be
// joined) instead of leaving the test run to hang until an outside timeout kills it.
template <class F>
void run_or_abort(const char* what, F body) {
    std::atomic<bool> done{false};
    std::thread runner([&] {
        body();
        done = true;
    });
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done.load() && std::chrono::steady_clock::now() < limit)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    if (!done.load()) {
        std::fprintf(stderr, "deadlock: %s\n", what);
        std::abort();
    }
    runner.join();
}

UTEST(httpp_logging_tests, test_a_serialized_callback_handler_never_runs_two_records_at_once) {
    lg::logger& log = lg::get_logger("test.logging.serialized");
    log.set_level(lg::level::info);
    std::atomic<int> inside{0}, most{0}, seen{0};
    auto& h = log.add_handler(lg::callback_handler([&](const lg::record&) {
        const int now = ++inside;
        int old = most.load();
        while (now > old && !most.compare_exchange_weak(old, now)) {}
        std::this_thread::sleep_for(std::chrono::microseconds(200));  // long enough for another thread to try
        --inside;
        ++seen;
    }));
    std::vector<std::thread> pool;
    for (int t = 0; t < 4; ++t)
        pool.emplace_back([&log] {
            for (int i = 0; i < 40; ++i) log.info("x");
        });
    for (std::thread& th : pool) th.join();
    log.remove_handler(h);
    ASSERT_EQ(seen.load(), 160);
    ASSERT_EQ(most.load(), 1);
    log.set_level(lg::level::notset);
}

UTEST(httpp_logging_tests, test_an_unserialized_callback_handler_lets_threads_in_together) {
    lg::logger& log = lg::get_logger("test.logging.unserialized");
    log.set_level(lg::level::info);
    std::atomic<int> arrived{0}, saw_the_other{0};
    auto& h = log.add_handler(lg::callback_handler(
        [&](const lg::record&) {
            ++arrived;
            // Each thread waits, still inside the callback, until the other one has come in as well. With the
            // lock held the second thread cannot come in, and the first gives up at the limit.
            const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (arrived.load() < 2 && std::chrono::steady_clock::now() < limit) std::this_thread::yield();
            if (arrived.load() >= 2) ++saw_the_other;
        },
        false));
    std::thread a([&log] { log.info("a"); });
    std::thread b([&log] { log.info("b"); });
    a.join();
    b.join();
    log.remove_handler(h);
    ASSERT_EQ(saw_the_other.load(), 2);
    log.set_level(lg::level::notset);
}

// The Python GIL, played by a recursive mutex: the callback needs it (as Python's `with gil` does), and a
// "Python" thread holds it while it logs. With the handler's lock held around the callback this is a
// deadlock: the library thread holds the lock and waits for the GIL, the Python thread holds the GIL and
// waits for the lock. The order is forced (not left to luck): the Python thread takes the GIL, the library
// thread logs and gets stuck inside the callback, and only then does the Python thread log.
UTEST(httpp_logging_tests, test_an_unserialized_callback_that_waits_for_a_lock_the_logging_thread_holds_does_not_deadlock) {
    lg::logger& log = lg::get_logger("test.logging.gil");
    log.set_level(lg::level::info);
    std::recursive_mutex gil;
    std::atomic<int> seen{0};
    std::atomic<bool> python_has_gil{false}, library_is_logging{false};
    auto& h = log.add_handler(lg::callback_handler(
        [&](const lg::record&) {
            std::lock_guard<std::recursive_mutex> hold(gil);
            ++seen;
        },
        false));
    run_or_abort("an unserialized callback_handler waited for a lock held by a logging thread", [&] {
        std::thread python_thread([&] {  // holds the "GIL" around a call that logs
            std::lock_guard<std::recursive_mutex> hold(gil);
            python_has_gil = true;
            while (!library_is_logging.load()) std::this_thread::yield();
            // Give the library thread time to get into the callback and wait for the GIL (a short sleep is
            // enough: the test cannot pass by luck, it can only wait longer than needed).
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            log.info("python");
        });
        std::thread library_thread([&] {  // not a Python thread: it holds nothing while it logs
            while (!python_has_gil.load()) std::this_thread::yield();
            library_is_logging = true;
            log.info("library");
        });
        python_thread.join();
        library_thread.join();
    });
    log.remove_handler(h);
    ASSERT_EQ(seen.load(), 2);
    log.set_level(lg::level::notset);
}

UTEST(httpp_logging_tests, test_an_unserialized_callback_may_log_again) {
    lg::logger& log = lg::get_logger("test.logging.relog");
    lg::logger& other = lg::get_logger("test.logging.relog.other");  // a child: its records also reach `log`'s handler
    log.set_level(lg::level::info);
    std::atomic<int> seen{0};
    auto& h = log.add_handler(lg::callback_handler(
        [&](const lg::record& r) {
            ++seen;
            if (r.name == "test.logging.relog") other.info("again");  // would be a self-deadlock with the lock held
        },
        false));
    run_or_abort("an unserialized callback_handler locked itself", [&] { log.info("first"); });
    log.remove_handler(h);
    ASSERT_EQ(seen.load(), 2);
    log.set_level(lg::level::notset);
}

UTEST(httpp_logging_tests, test_basic_config_adds_one_handler_and_sets_the_root_level) {
    lg::logger& root = lg::get_logger();
    ASSERT_EQ(int(root.handler_count()), 0);
    lg::basic_config(lg::level::error);
    ASSERT_EQ(int(root.handler_count()), 1);
    ASSERT_TRUE(root.get_level() == lg::level::error);
    lg::basic_config(lg::level::warning);  // a second call adds nothing
    ASSERT_EQ(int(root.handler_count()), 1);
    root.clear_handlers();
    root.set_level(lg::level::warning);
}

// -------------------------------------------------------------------------------------- formatter

UTEST(httpp_logging_tests, test_formatter_fields_widths_and_alignment) {
    const lg::record r = make_record("abc", lg::level::warning, "hello", std::chrono::milliseconds(1234));
    ASSERT_SAME(lg::formatter("[%(levelname)-8s] %(name)s: %(message)s").format(r), "[WARNING ] abc: hello");
    ASSERT_SAME(lg::formatter("%(levelname)10s|").format(r), "   WARNING|");
    ASSERT_SAME(lg::formatter("%(levelno)d %(levelno)05d").format(r), "30 00030");
    ASSERT_SAME(lg::formatter("%(message).3s").format(r), "hel");
    ASSERT_SAME(lg::formatter("100%% %(message)s").format(r), "100% hello");
    ASSERT_SAME(lg::formatter("%(msecs)03d").format(r), "234");
    ASSERT_SAME(lg::formatter("%(created).3f").format(r), "1.234");
    ASSERT_SAME(lg::formatter("%(created)d").format(r), "1");
    ASSERT_SAME(lg::formatter("no fields at all").format(r), "no fields at all");
    ASSERT_SAME(lg::formatter("").format(r), "");
    ASSERT_TRUE(!lg::formatter("%(process)d %(thread)d").format(r).empty());
}

UTEST(httpp_logging_tests, test_formatter_asctime) {
    // 2001-09-09 01:46:40 UTC plus 234 ms: the year is 2001 and the date 8th to 10th in every time zone.
    const lg::record r = make_record("n", lg::level::info, "m", std::chrono::milliseconds(1000000000234LL));
    const std::string with_ms = lg::formatter("%(asctime)s").format(r);
    ASSERT_TRUE(with_ms.rfind("2001-09-", 0) == 0);
    ASSERT_TRUE(with_ms.size() == 23);
    ASSERT_SAME(with_ms.substr(with_ms.size() - 4), ",234");
    ASSERT_SAME(lg::formatter("%(asctime)s", "%Y").format(r), "2001");  // a datefmt: strftime only
}

UTEST(httpp_logging_tests, test_formatter_rejects_a_bad_pattern) {
    ASSERT_THROWS(lg::formatter("%(nope)s"), std::invalid_argument);
    ASSERT_THROWS(lg::formatter("%"), std::invalid_argument);
    ASSERT_THROWS(lg::formatter("abc %"), std::invalid_argument);
    ASSERT_THROWS(lg::formatter("%(name"), std::invalid_argument);
    ASSERT_THROWS(lg::formatter("%(name)"), std::invalid_argument);
    ASSERT_THROWS(lg::formatter("%(name)d"), std::invalid_argument);
    ASSERT_THROWS(lg::formatter("%(levelno)s"), std::invalid_argument);
    ASSERT_THROWS(lg::formatter("%(message)f"), std::invalid_argument);
    ASSERT_THROWS(lg::formatter("%x"), std::invalid_argument);
    ASSERT_SAME(lg::formatter("%(name)s %(levelno)d").pattern(), "%(name)s %(levelno)d");
}

// ---- The library's own log: set_log_level, set_log_file, set_log_callback, set_log_system (formerly test_log.cpp) ----

namespace {

struct captured {
    std::mutex mu;
    std::vector<std::pair<httpp::logging::level, std::string>> lines;
    std::string where;
    bool contains(const std::string& needle) {
        std::lock_guard<std::mutex> lk(mu);
        for (auto& l : lines) if (l.second.find(needle) != std::string::npos) return true;
        return false;
    }
};

// Restores the defaults when a test ends, so tests do not leak logging state into each other.
struct log_guard {
    ~log_guard() {
        httpp::set_log_callback({});
        httpp::set_log_level(httpp::logging::level::warning);
    }
};

void install(captured& c) {
    httpp::set_log_callback([&c](httpp::logging::level l, const std::string& where, const std::string& msg) {
        std::lock_guard<std::mutex> lk(c.mu);
        c.lines.emplace_back(l, msg);
        c.where = where;
    });
}

// A route that throws, with no exception handler: the library logs it and answers 500.
void trigger_warning() {
    testutil::local_server srv([](httpp::server& s) {
        s.get("/boom", [](const httpp::server_request&, httpp::response&) { throw std::runtime_error("kaboom"); });
    });
    auto r = httpp::client::fetch(srv.url("/boom"));
    (void)r;
}

} // namespace

UTEST(log, a_swallowed_handler_exception_is_logged_as_a_warning) {
    log_guard g;
    captured c;
    install(c);
    httpp::set_log_level(httpp::logging::level::warning);
    trigger_warning();
    ASSERT_TRUE(c.contains("kaboom"));
    ASSERT_TRUE(c.contains("/boom"));
    std::lock_guard<std::mutex> lk(c.mu);
    ASSERT_TRUE(c.lines.front().first == httpp::logging::level::warning);
    ASSERT_FALSE(c.where.empty());
}

UTEST(log, the_level_filters_messages) {
    log_guard g;
    captured c;
    install(c);
    httpp::set_log_level(httpp::logging::level::error); // a warning is below this
    trigger_warning();
    ASSERT_FALSE(c.contains("kaboom"));
    httpp::set_log_level(httpp::logging::level::off);
    trigger_warning();
    ASSERT_FALSE(c.contains("kaboom"));
    httpp::set_log_level(httpp::logging::level::warning);
    trigger_warning();
    ASSERT_TRUE(c.contains("kaboom"));
}

UTEST(log, debug_level_shows_connection_level_detail) {
    log_guard g;
    captured c;
    install(c);
    httpp::set_log_level(httpp::logging::level::trace);
    trigger_warning();
    std::lock_guard<std::mutex> lk(c.mu);
    ASSERT_TRUE(c.lines.size() >= 2); // the warning plus trace/debug lines (connection closed ...)
}

UTEST(log, a_file_name_is_utf8_and_a_missing_directory_is_reported) {
    log_guard g;
    // A Persian word, in UTF-8. The file is read and removed through httpp::path: std::ifstream(const char*) and std::remove take
    // the ANSI code page on Windows and would not find a file the library made under its UTF-8 name.
    const httpp::path file = tmp("httpp_test_log_\xD9\x84\xD9\x88\xD8\xAC.txt");
    file.unlink();
    ASSERT_TRUE(httpp::set_log_file(file));
    httpp::set_log_level(httpp::logging::level::warning);
    trigger_warning();
    httpp::set_log_file("");
    std::fstream in = file.open(std::ios::in);
    ASSERT_TRUE(in.good());
    in.close();
    file.unlink();
    ASSERT_FALSE(httpp::set_log_file("no_such_directory_for_httpp/log.txt"));
}

UTEST(log, can_write_to_a_file_and_back_to_stderr) {
    log_guard g;
    const std::string path = tmp("httpp_test_log.txt").str();
    std::remove(path.c_str());
    ASSERT_TRUE(httpp::set_log_file(path));
    httpp::set_log_level(httpp::logging::level::warning);
    trigger_warning();
    httpp::set_log_file(""); // closes and flushes the file sink
    std::ifstream in(path);
    std::stringstream text;
    text << in.rdbuf();
    ASSERT_TRUE(text.str().find("kaboom") != std::string::npos);
    ASSERT_TRUE(text.str().find("httpp") != std::string::npos); // the tag
    std::remove(path.c_str());
}

UTEST(log, an_unwritable_file_is_reported_and_keeps_the_previous_output) {
    log_guard g;
    captured c;
    install(c);
    ASSERT_FALSE(httpp::set_log_file("/no/such/dir/x.log"));
    trigger_warning();
    ASSERT_TRUE(c.contains("kaboom")); // still going to the callback
}

UTEST(log, std_clog_is_left_alone) {
    // Whatever the library does, it must neither redirect the process-wide std::clog nor write into it.
    std::ostringstream mine;
    std::streambuf* original = std::clog.rdbuf(mine.rdbuf());
    {
        log_guard g;
        captured c;
        install(c);
        trigger_warning();
        httpp::set_log_callback({}); // back to the default sink (stderr)
        trigger_warning();
    }
    std::streambuf* during = std::clog.rdbuf(original);
    ASSERT_TRUE(during == mine.rdbuf()); // still our buffer: nobody swapped it
    ASSERT_TRUE(mine.str().empty());     // and nothing was written through it
}

// --- access log: one info line per answered request (method, target, status) ---------------------

namespace {
void fetch_ok_and_missing() {
    testutil::local_server srv([](httpp::server& s) {
        s.get("/ok", [](const httpp::server_request&, httpp::response& res) { res.status = 200; res.body = "hi"; });
    });
    (void)httpp::client::fetch(srv.url("/ok?x=1"));
    (void)httpp::client::fetch(srv.url("/nope"));
}
} // namespace

UTEST(log, info_level_logs_one_access_line_per_request) {
    log_guard g;
    captured c;
    install(c);
    httpp::set_log_level(httpp::logging::level::info);
    fetch_ok_and_missing();
    ASSERT_TRUE(c.contains("GET /ok?x=1 200"));
    ASSERT_TRUE(c.contains("GET /nope 404")); // answers the server makes itself are logged too
    std::lock_guard<std::mutex> lk(c.mu);
    for (auto& l : c.lines) ASSERT_TRUE(l.first == httpp::logging::level::info);
}

UTEST(log, the_default_level_does_not_log_requests) {
    log_guard g;
    captured c;
    install(c);
    httpp::set_log_level(httpp::logging::level::warning);
    fetch_ok_and_missing();
    ASSERT_FALSE(c.contains("GET /ok"));
}

UTEST(log, info_level_says_where_the_server_is_listening) {
    log_guard g;
    captured c;
    install(c);
    httpp::set_log_level(httpp::logging::level::info);
    { testutil::local_server srv([](httpp::server&) {}); }
    ASSERT_TRUE(c.contains("listening on http://127.0.0.1:"));
    c.lines.clear();
    httpp::set_log_level(httpp::logging::level::warning);
    { testutil::local_server srv([](httpp::server&) {}); }
    ASSERT_FALSE(c.contains("listening on"));
}
