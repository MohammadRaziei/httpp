// loop_handle and loop_ref (ADR-0142): how other threads reach an event loop, and the check of where loop-bound objects are destroyed.
// A small loop of our own stands in for the engines' Asio loop (the header knows nothing of Asio).
#include "utest/utest.h"
#include "internal/loop_ref.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#if !HTTPP_LOOP_CHECKS
#error "the tests of the loop handle need HTTPP_LOOP_CHECKS=1"
#endif

namespace {

using httpp::detail::loop_handle;
using httpp::detail::loop_ref;

// A loop thread with a queue: what an engine's io_context is to loop_handle.
class mini_loop {
public:
    std::shared_ptr<loop_handle> handle;
    std::atomic<int> submissions{0};

    mini_loop() {
        handle = std::make_shared<loop_handle>([this](std::function<void()> f) {
            ++submissions;
            std::lock_guard<std::mutex> lk(mu_);
            queue_.push_back(std::move(f));
            cv_.notify_one();
        });
        std::promise<void> entered;
        auto entered_f = entered.get_future();
        thread_ = std::thread([this, &entered] {
            handle->enter();
            entered.set_value();
            for (;;) {
                std::function<void()> f;
                {
                    std::unique_lock<std::mutex> lk(mu_);
                    cv_.wait(lk, [this] { return stop_ || !queue_.empty(); });
                    if (queue_.empty()) break; // stopped and drained
                    f = std::move(queue_.front());
                    queue_.pop_front();
                }
                f();
            }
            handle->leave();
        });
        entered_f.wait(); // the loop is running when the constructor returns
    }
    ~mini_loop() { stop(); }

    // The loop ends (the queue is run to its end first) and the handle is closed, as an engine's teardown does.
    void stop() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
        handle->close();
    }

    std::thread::id thread_id() {
        std::promise<std::thread::id> p;
        auto f = p.get_future();
        handle->post([&p] { p.set_value(std::this_thread::get_id()); });
        return f.get();
    }

    // Runs fn on the loop thread and waits for it.
    template <class F>
    void sync(F fn) {
        std::promise<void> p;
        auto f = p.get_future();
        handle->post([&] {
            fn();
            p.set_value();
        });
        f.get();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    bool stop_ = false;
    std::thread thread_;
};

// What a violation does in these tests: it is counted (the default aborts the process).
std::atomic<int> g_violations{0};
std::string g_last_what, g_last_why;
std::mutex g_violation_mu;
void count_violation(const char* what, const char* why) {
    std::lock_guard<std::mutex> lk(g_violation_mu);
    g_last_what = what;
    g_last_why = why;
    ++g_violations;
}

struct violation_scope {
    loop_handle::violation_fn previous;
    violation_scope() : previous(loop_handle::set_violation_handler(&count_violation)) { g_violations = 0; }
    ~violation_scope() { loop_handle::set_violation_handler(previous); }
};

} // namespace

UTEST(loop_handle, posted_work_runs_on_the_loop_thread_and_in_order) {
    mini_loop loop;
    const auto loop_id = loop.thread_id();
    std::vector<int> seen;
    std::atomic<int> off_thread{0};
    std::promise<void> done;
    for (int i = 0; i < 200; ++i) {
        loop.handle->post([&, i] {
            if (std::this_thread::get_id() != loop_id) ++off_thread;
            seen.push_back(i); // loop thread only
            if (i == 199) done.set_value();
        });
    }
    ASSERT_TRUE(done.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    ASSERT_EQ(0, off_thread.load());
    ASSERT_EQ(200u, seen.size());
    for (int i = 0; i < 200; ++i) ASSERT_EQ(i, seen[static_cast<std::size_t>(i)]);
}

UTEST(loop_handle, a_burst_costs_one_submission) {
    mini_loop loop;
    std::promise<void> release;
    auto release_f = release.get_future().share();
    std::promise<void> blocked;
    loop.handle->post([&] {
        blocked.set_value();
        release_f.wait(); // the loop is busy while the burst is posted
    });
    ASSERT_TRUE(blocked.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    const int before = loop.submissions.load();
    std::atomic<int> ran{0};
    std::promise<void> done;
    for (int i = 0; i < 1000; ++i)
        loop.handle->post([&] {
            if (++ran == 1000) done.set_value();
        });
    ASSERT_EQ(before + 1, loop.submissions.load()); // only the post that found nothing waiting submitted a drain
    release.set_value();
    ASSERT_TRUE(done.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready);
}

namespace {
struct thing {
    int hits = 0;
};
} // namespace

UTEST(loop_ref, a_call_from_another_thread_runs_on_the_loop_thread_and_one_from_the_loop_runs_at_once) {
    mini_loop loop;
    const auto loop_id = loop.thread_id();
    auto t = std::make_shared<thing>();
    const loop_ref<thing> ref(t, loop.handle);

    std::promise<std::thread::id> where;
    ref.run([&](thing& x) {
        ++x.hits;
        where.set_value(std::this_thread::get_id());
    });
    ASSERT_TRUE(where.get_future().get() == loop_id); // not inline here: this is not the loop thread

    bool inline_ran = false, order_ok = false;
    loop.sync([&] {
        ref.run([&](thing& x) { ++x.hits; inline_ran = true; });
        order_ok = inline_ran; // run() returned after the call
    });
    ASSERT_TRUE(order_ok);

    bool post_ran_inline = true;
    loop.sync([&] {
        auto ran = std::make_shared<bool>(false); // the posted call runs after this lambda has returned: it must not point into it
        ref.post([ran](thing& x) { ++x.hits; *ran = true; });
        post_ran_inline = *ran; // post() never runs inline
    });
    ASSERT_FALSE(post_ran_inline);
    loop.sync([] {}); // the posted call has run by now
    ASSERT_EQ(3, t->hits);
}

namespace {
// Records where it was destroyed and what the check made of it.
struct bound_thing {
    std::shared_ptr<loop_handle> handle;
    std::atomic<int>* destroyed_on_loop;
    std::atomic<int>* destroyed_elsewhere;
    std::atomic<int> hits{0};
    ~bound_thing() {
        handle->check_destroy("bound_thing");
        (handle->on_loop_thread() ? *destroyed_on_loop : *destroyed_elsewhere)++;
    }
};
} // namespace

UTEST(loop_ref, a_thread_that_holds_one_never_owns_the_object_so_the_last_reference_is_dropped_on_the_loop) {
    violation_scope scope;
    std::atomic<int> on_loop{0}, elsewhere{0};
    mini_loop loop;
    // The owner lives on the loop thread (an engine's table); other threads get loop_refs only.
    std::shared_ptr<bound_thing> owner;
    loop.sync([&] {
        owner = std::make_shared<bound_thing>();
        owner->handle = loop.handle;
        owner->destroyed_on_loop = &on_loop;
        owner->destroyed_elsewhere = &elsewhere;
    });
    const loop_ref<bound_thing> ref(owner, loop.handle);

    std::atomic<bool> go{true};
    std::vector<std::thread> storm;
    for (int k = 0; k < 4; ++k)
        storm.emplace_back([&] {
            while (go) {
                ref.post([](bound_thing& x) { ++x.hits; });
                ref.run([](bound_thing& x) { ++x.hits; });
            }
        });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    loop.sync([&] { owner.reset(); }); // the engine lets the object go while the other threads keep calling
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    go = false;
    for (auto& t : storm) t.join();
    loop.sync([] {});

    ASSERT_EQ(1, on_loop.load());   // destroyed once, and on the loop thread
    ASSERT_EQ(0, elsewhere.load());
    ASSERT_EQ(0, g_violations.load());
    ASSERT_TRUE(ref.expired());
}

UTEST(loop_ref, a_call_after_the_loop_is_closed_does_nothing) {
    auto t = std::make_shared<thing>();
    loop_ref<thing> ref;
    {
        mini_loop loop;
        ref = loop_ref<thing>(t, loop.handle);
        ASSERT_FALSE(ref.expired());
    } // the loop ends and its handle is closed; the object is still alive
    ASSERT_TRUE(ref.expired());
    std::thread other([&] {
        ref.post([](thing& x) { ++x.hits; });
        ref.run([](thing& x) { ++x.hits; });
    });
    other.join();
    ASSERT_EQ(0, t->hits);

    loop_ref<thing> empty; // a default one is harmless
    empty.post([](thing&) {});
    empty.run([](thing&) {});
    ASSERT_TRUE(empty.expired());
}

UTEST(loop_handle, the_check_reports_an_object_destroyed_where_it_must_not_be) {
    violation_scope scope;
    mini_loop loop;

    // On another thread while the loop runs: reported.
    loop.handle->check_destroy("elsewhere");
    ASSERT_EQ(1, g_violations.load());
    ASSERT_TRUE(g_last_what == "elsewhere");

    // On the loop thread: fine.
    loop.sync([&] { loop.handle->check_destroy("on the loop"); });
    ASSERT_EQ(1, g_violations.load());

    // A loop that is not running (not started, or ended while the tables are emptied): fine, from any thread.
    auto idle = std::make_shared<loop_handle>([](std::function<void()>) {});
    idle->check_destroy("not started");
    idle->enter();
    idle->leave();
    idle->check_destroy("ended");
    ASSERT_EQ(1, g_violations.load());

    // After the handle is closed (the io_context is gone): reported, from any thread.
    idle->close();
    idle->check_destroy("too late");
    ASSERT_EQ(2, g_violations.load());
    ASSERT_TRUE(g_last_why.find("io_context") != std::string::npos);
}
