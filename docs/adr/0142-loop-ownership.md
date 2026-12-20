# ADR-0142: Objects bound to an event loop belong to the loop: `loop_handle`, `loop_ref` and a check where they are destroyed

Status: written, built and tested on Linux with `HTTPP_WITH_TLS=OFF` (the C++ suite, and every suite under the address sanitizer); not yet run in CI, with TLS ON, on Windows or on macOS

## Context

Both engines (the client's `async_http`, the server's `async_server`) run an Asio loop on one thread and keep per-connection objects (`connection`, `exchange`, `duplex`, `conn`) that own sockets and timers made against that loop's `io_context`. Code on other threads has to reach those objects: a handler that answers later, a producer of a streamed body, the proxy's two halves of a WebSocket, a sink that pauses and resumes a read.

The convention was a weak pointer plus a shared poster that goes quiet when the engine dies. It was applied by hand, and it was missed three times in a few days (the callback given to a `stream_async` producer, the `resume` of `body_sink::hold`, the `upgrade_io` of an upgraded connection) and once more where nobody had noticed (the pool job of an ordinary streamed body). Every time the same thing: a thread other than the loop's held a strong reference to a loop-bound object, so the last reference could be dropped there, possibly after the engine and its `io_context` were gone, and the destructor of a timer touched freed memory. It showed up only as a rare use-after-free under the sanitizer, depending on timing.

## Decision

The invariant, stated once: **an object bound to a loop belongs to the loop.** Its owners are the engine's own tables and the operations pending on the loop. A foreign thread never owns it and never locks a weak pointer to it.

- **`loop_handle` (`src/core/internal/loop_ref.hpp`)** is the way any thread reaches a loop. It holds the function that submits work to the loop (so it includes no Asio), batches posted work (one submission per burst, as the server's old `poster` did), and goes quiet when it is closed: later posts do nothing and what was waiting is dropped. It also knows which thread runs the loop and whether it is running.
- **`loop_ref<T>`** is what a foreign thread is given instead of the object: a weak pointer and the handle, and no way to get anything stronger out. `post(fn)` asks the loop to call `fn(T&)` later; `run(fn)` does it at once when already on the loop thread. The loop thread takes the weak pointer, so it is the one that may drop the last reference. A call after the engine or the object is gone does nothing. Because the type has no accessor, the mistake (a `[self = shared_from_this()]` in a callback that leaves the loop) cannot be written by using it.
- **The destruction check.** A loop-bound object calls `check_destroy()` in its destructor. It is reported when the object is destroyed on another thread while the loop runs, or after the handle was closed (the `io_context` is gone). Allowed: on the loop thread, and, with the loop not running, on the thread that tears the engine down (its tables are emptied there). A report prints and aborts, so the failure is immediate, deterministic and names the kind of object, with no sanitizer and no luck with timing. The calls are compiled in debug builds (`NDEBUG` not defined) and in builds that have the tests (the build defines `HTTPP_BUILD_TESTS`, which `loop_ref.hpp` tests; the wheels do not); a release build has none. The class is the same either way.
- **Engines.** Each declares its `loop_handle` and a `loop_closer` right after the `io_context` and before the tables that hold bound objects, so the handle is open for as long as any of them can be destroyed and is closed before the `io_context` dies. The thread that runs the loop brackets it with a `loop_thread_scope`. Each bound object keeps its own copy of the handle for the check (it must not reach through the engine, which may be gone). The server's `poster` and thread-local engine pointer are gone; the client's own handle is replaced by the shared one.
- **Sites moved to `loop_ref`:** the server's answer function, the tunnel's `post`, the callback of a `stream_async` producer and the pool job of an ordinary streamed body (which held the connection strongly: a real, so far unnoticed, defect), the client's `hold` resume and the `upgrade_io` handle.

## What the rule covers (audit)

The rule is about what is **handed out**: a callback, a function or a handle that another thread keeps and calls, and that may outlive the engine (it is stored in a producer, a channel, a user's `websocket` handle). Those are the sites listed above, and they are the whole of it:

- The server's `answer_fn`, `tunnel_post_fn`, the `stream_async` piece callback and the pool job of a streamed body; the client's `hold` resume and `upgrade_io`.
- `ws_shared` (what a user's `websocket` handle holds) already followed the rule: it holds the session weakly and reaches the loop through the tunnel's post function, which is a `loop_ref` to the connection. One fix came out of the audit: it read `post_` and `loop_thread_` from other threads without an ordering against the loop thread that writes them in `on_open`; `ws_shared::run` now returns unless `open_` (the release store that follows those writes) is seen first.

It does not cover a **method on the engine object** that any thread may call (`async_http::submit`, `post_after`, `async_server::stop`, `drain`). Those post a closure that captures `this` or the engine by reference, and that is ordinary C++ lifetime: the engine must outlive the calls made on it, as any object must, so there is nothing a `loop_ref` could add (it could not be obtained from an engine that is being destroyed either). The closures that do run, run on the loop thread while the engine exists (its destructor lets the loop drain what was posted before it joins the thread); those still queued when the loop ends are destroyed with the `io_context`.

## Rejected alternatives

- **Delete later** (hand the last reference to the loop to drop): fixes the wrong thread, not the dead loop (there is nothing to post to), and still lengthens the life of a connection past the end of its server.
- **Sharing the `io_context` so it outlives its objects:** keeps the memory valid, but a foreign thread dropping the last reference still destroys sockets and timers while the loop uses them, and a server that is destroyed would not release its loop.
- **A table of handles with ids and generations, nothing but ids outside:** the same guarantee by construction, with a rewrite of both engines; `loop_ref` gets the guarantee that matters (no foreign ownership) from the types and is checked at runtime for the rest.

## Consequences

- Closures that go to other threads must be copyable (`loop_ref::post` stores them in a `std::function`).
- `loop_ref` keeps the object's memory (the control block of a `make_shared`) while a weak pointer lives; the object itself is destroyed on time.
- A violation aborts a debug or test build. A release build does not check, and behaves as before if the rule is broken, which is why the rule is in the types.
- New code that hands a callback to another thread should use `loop_ref`; a strong capture of a bound object in such a callback is the bug this ADR is about.
- Not verified: TLS ON, Windows, macOS, a thread-sanitizer run.

## Related

ADR-0033 (no locking in the server's reactor), ADR-0141 (the proxy, which gave the engines the callbacks that showed the problem).
