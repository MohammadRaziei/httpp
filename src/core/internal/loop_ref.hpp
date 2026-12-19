#pragma once

// Internal, NOT installed. How the two engines (the client's async_http and the server's async_server) let other threads reach their event loop
// (ADR-0142). It includes no Asio: an engine hands the handle the function that submits work to its loop.
//
// The rule: an object bound to an event loop (a connection, an exchange: it owns sockets and timers made against the loop's io_context) belongs
// to the loop. Its owners are the engine's own tables and the operations pending on the loop, nothing else. A thread other than the loop's
// thread never owns such an object and never locks a weak pointer to it: what it is given is a loop_ref, which has a weak pointer and the loop
// handle and no way to get anything stronger out. It can only ask the loop to call a function on the object; the loop thread, which owns
// the object, takes the weak pointer. So the last reference to the object is never dropped on a foreign thread, and a call that comes after
// the engine is gone finds the loop closed and does nothing.
//
// This is checked, not only agreed: where such an object is destroyed it calls check_destroy(), which reports (the process stops, unless a
// test has set its own handler) an object destroyed on another thread while the loop runs, or after the loop's io_context is gone.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

// The calls to check_destroy() are compiled in debug builds and wherever HTTPP_LOOP_CHECKS is 1 (the tests are built so). The class itself
// is the same either way, so the two kinds of translation unit agree on it.
#ifndef HTTPP_LOOP_CHECKS
#ifdef NDEBUG
#define HTTPP_LOOP_CHECKS 0
#else
#define HTTPP_LOOP_CHECKS 1
#endif
#endif

#if HTTPP_LOOP_CHECKS
#define HTTPP_LOOP_CHECK_DESTROY(handle, what) ((handle)->check_destroy(what))
#else
#define HTTPP_LOOP_CHECK_DESTROY(handle, what) ((void)0)
#endif

namespace httpp::detail {

class loop_handle : public std::enable_shared_from_this<loop_handle> {
public:
    // Hands a function to the loop, to be called on its thread. May be called from any thread (an Asio engine: asio::post on its io_context).
    using submit_fn = std::function<void(std::function<void()>)>;
    using violation_fn = void (*)(const char* what, const char* why);

    explicit loop_handle(submit_fn submit) : submit_(std::move(submit)) {}

    // ---- from any thread ----

    // Runs `fn` on the loop thread, later; does nothing once the handle is closed. Work posted in a burst is batched: only the post that finds
    // nothing waiting submits a drain, so a burst costs one submission to the loop (one allocation, one wake-up), not one each.
    void post(std::function<void()> fn) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!submit_) return;
        const bool first = pending_.empty();
        pending_.push_back(std::move(fn));
        if (first) submit_([self = shared_from_this()] { self->drain(); });
    }

    // False once the engine's io_context is gone (or going): nothing posted reaches the loop any more.
    bool open() const noexcept { return open_.load(std::memory_order_acquire); }

    // ---- the loop's thread ----

    // The thread that runs the loop calls these around it (enter before it starts to run, leave after it returned).
    void enter() noexcept {
        current_ = this;
        running_.store(true, std::memory_order_release);
    }
    void leave() noexcept {
        running_.store(false, std::memory_order_release);
        current_ = nullptr;
    }
    bool on_loop_thread() const noexcept { return current_ == this; }
    bool running() const noexcept { return running_.load(std::memory_order_acquire); }

    // ---- the engine's teardown ----

    // After everything bound to the loop is destroyed and before the io_context is: from here post() does nothing, and an object that is
    // destroyed is reported. What was still waiting to be posted is dropped.
    void close() {
        std::vector<std::function<void()>> dropped;
        {
            std::lock_guard<std::mutex> lk(mu_);
            open_.store(false, std::memory_order_release);
            submit_ = nullptr;
            dropped.swap(pending_);
        }
    }

    // ---- the check ----

    // An object bound to this loop is being destroyed here. Allowed: on the loop thread; or with the loop not running (not started yet, or ended
    // and the engine tearing its tables down) while the io_context still exists. Not allowed: on another thread while the loop runs (the loop is
    // using its sockets and timers), and once the handle is closed (they were made against an io_context that no longer exists).
    void check_destroy(const char* what) const noexcept {
        if (!open()) return violation(what, "destroyed after the io_context it is bound to");
        if (running() && !on_loop_thread()) return violation(what, "destroyed on another thread while its loop is running");
    }

    // For tests: replaces what a violation does (the default prints and aborts). Returns the previous one.
    static violation_fn set_violation_handler(violation_fn fn) noexcept { return handler().exchange(fn ? fn : &default_violation); }

private:
    void drain() {
        std::vector<std::function<void()>> batch;
        {
            std::lock_guard<std::mutex> lk(mu_);
            batch.swap(pending_);
        }
        for (auto& f : batch) f();
    }
    static void default_violation(const char* what, const char* why) {
        std::fprintf(stderr, "httpp: an object bound to an event loop (%s) was %s: it must be owned by the loop (ADR-0142)\n", what, why);
        std::abort();
    }
    static std::atomic<violation_fn>& handler() {
        static std::atomic<violation_fn> h{&default_violation};
        return h;
    }
    static void violation(const char* what, const char* why) noexcept { handler().load()(what, why); }

    inline static thread_local const loop_handle* current_ = nullptr; // the loop this thread runs: compared, never dereferenced

    std::mutex mu_;
    submit_fn submit_;                              // null once closed
    std::vector<std::function<void()>> pending_;    // waiting for the loop thread
    std::atomic<bool> open_{true};
    std::atomic<bool> running_{false};
};

// What code on another thread is given instead of the object: a weak pointer and the loop handle, and no way to get anything stronger. It may
// be copied, kept and called from any thread, from inside the loop too, whatever happens to the object or to the engine meanwhile.
template <class T>
class loop_ref {
public:
    loop_ref() = default;
    loop_ref(const std::shared_ptr<T>& object, std::shared_ptr<loop_handle> loop) : object_(object), loop_(std::move(loop)) {}

    // Calls fn(T&) on the loop thread, later, from the loop's own queue (never inline, even on the loop thread). Nothing happens if the engine
    // or the object is gone by then. `fn` is copied: it must be copyable.
    template <class F>
    void post(F fn) const {
        if (!loop_) return;
        loop_->post([weak = object_, fn = std::move(fn)]() mutable {
            if (auto self = weak.lock()) fn(*self); // on the loop thread: it is the one that may end up dropping the last reference
        });
    }

    // Like post(), but at once when called on the loop thread already (the caller wants the effect before it returns to the loop).
    template <class F>
    void run(F fn) const {
        if (!loop_) return;
        if (loop_->on_loop_thread()) {
            if (auto self = object_.lock()) fn(*self);
            return;
        }
        post(std::move(fn));
    }

    // Whether the object may still be alive (it can be gone the next moment): a hint for the caller, never a guarantee.
    bool expired() const noexcept { return object_.expired() || !loop_ || !loop_->open(); }

private:
    std::weak_ptr<T> object_;
    std::shared_ptr<loop_handle> loop_;
};

// Closes the handle when it goes out of scope. An engine declares one right after its io_context and before the tables of objects bound to
// it: it is then destroyed after them and before the io_context.
class loop_closer {
public:
    explicit loop_closer(std::shared_ptr<loop_handle> h) : handle_(std::move(h)) {}
    loop_closer(const loop_closer&) = delete;
    loop_closer& operator=(const loop_closer&) = delete;
    ~loop_closer() { handle_->close(); }

private:
    std::shared_ptr<loop_handle> handle_;
};

// The thread that runs a loop: constructed before it runs, destroyed after it returned.
class loop_thread_scope {
public:
    explicit loop_thread_scope(loop_handle& h) noexcept : handle_(h) { handle_.enter(); }
    loop_thread_scope(const loop_thread_scope&) = delete;
    loop_thread_scope& operator=(const loop_thread_scope&) = delete;
    ~loop_thread_scope() { handle_.leave(); }

private:
    loop_handle& handle_;
};

} // namespace httpp::detail
