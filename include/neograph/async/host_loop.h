/**
 * @file async/host_loop.h
 * @brief Runs coroutines on an Asio io_context that a host's own event loop pumps (#535).
 *
 * A WebAssembly host (a browser, a Worker, Node) owns the thread. NeoGraph cannot block it, and nothing in it can
 * block, so the engine's io_context is run in short turns that the host schedules: a turn runs the handlers that
 * are ready and returns. HostLoop schedules those turns on a SchemaProvider host executor
 * (`sp::runtime::Executor`, the interface a Client runs on), the same seam that the SDK's own work goes through.
 * The SDK's tasks and the engine's turns are then all tasks of the host's event loop.
 *
 * A turn is scheduled when:
 *   - work is posted to executor(), whether by `spawn`, by a cancellation, or by the SDK completing a call that a
 *     coroutine awaits (the completion posts the coroutine's continuation);
 *   - a deadline noted with `wake_at` or `note_deadline` arrives, for an Asio timer that the loop cannot see.
 * It is never scheduled while the loop has nothing to do, so an idle loop costs the host nothing.
 *
 * The loop runs no thread and calls no blocking function. A synchronous entry point (`GraphEngine::run`,
 * `Provider::dispatch`) drives a private io_context to completion and would wait for work that only the host can
 * do; when it reaches a provider on a host-pumped executor it fails with the SDK's `runtime.blocking.host_pumped`
 * refusal instead. Use the `_async` forms on a HostLoop.
 *
 * Threads (#602). The loop is the host's. Its turns, and every handler in them, run one at a time on the host's thread,
 * and a handler never runs on any other. Create the loop, take executor(), call `spawn`, `wake_at`, `forget_at`,
 * `idle`, `note_deadline` and `forget_deadline`, and destroy the loop on that thread.
 *
 * Handing work to the loop is the one thing other threads may do, as with an io_context:
 *   - `execute`, `post` and `dispatch` on a copy of executor() that was taken on the host's thread (so `asio::post`, the
 *     completion of an operation bound to it, and a coroutine's continuation), and `wake()`, may be called from any
 *     thread, while the loop exists. A blocking tool that runs on the process's blocking pool completes this way: its
 *     continuation is posted from the pool's thread and runs in a later turn, on the host's thread.
 *   - A post from another thread schedules a turn if none is scheduled. A post from inside a turn is run by that turn.
 *     At most one turn of the loop is queued on the host at a time.
 *   - The host executor's `post` is called from the posting thread, whichever it is, with no lock of the loop's held.
 *     It must queue the task and return without running it and without waiting for the host's thread, and it must be
 *     safe to call from several threads at once when work is posted from threads other than the host's. Its
 *     `schedule`, `cancel` and `now` are called on the host's thread only, from inside a turn or from the calls
 *     listed above as the host's. `on_error` runs on the host's thread.
 *   - A host executor that refuses a post (it throws) leaves the loop without a turn. The work posted meanwhile waits
 *     for the next wake: `wake()`, or any post once the host takes posts again. A post that found the turn being asked
 *     for, while the host refused it, is not left behind: the loop asks again, a few times at most.
 *   - The loop must outlive the posts of threads that the host owns. Its destructor destroys the handlers that did not
 *     run and cannot wait for a thread that is still posting or still holds a work guard on executor(): join those
 *     threads, or wait for the work they post, before the loop is destroyed, and do not use a copy of executor() after
 *     that.
 *
 * Work on the process's pools (#605). The host cannot join the pools that run a synchronous tool, a process tool or a
 * synchronous checkpoint store for a coroutine of the loop, nor the draining thread of a store's commit queue (the
 * SQLite checkpoint store's, the SQLite Program transition store's) that answers a queued write, so the library does
 * not ask it to: the loop may be destroyed while such work is still running. Below, "a pool thread" is any of these.
 * Only executors run by a HostLoop (`is_host_pumped`) use this handoff; other executors are unchanged. The destructor
 * takes the coroutine that awaits the pool and destroys it on the host's
 * thread, as it does every coroutine that has not finished, and the result is dropped when the work ends. A pool thread
 * posts the result with a lock held that the destructor takes, so it either posts before the destructor runs (the
 * handler is destroyed with the loop's other queued handlers) or finds the coroutine gone, and it touches nothing of the
 * loop in the second case. The host executor is asked for the turn after that lock is released, as for any post,
 * re-asks after a refusal included, and the destructor waits for any such pool wake that is already in progress before
 * returning, so `host->post` is never called after `~HostLoop()` has returned. The run that awaited never completes:
 * the `done` of `spawn` or `co_spawn` is destroyed without being called, as for any run that is in flight when the loop
 * is destroyed. A resource lease (`ResourceLease` or `HostResourceLease`) held for a pool tool call stays held until the
 * pool work itself has finished, so another run cannot enter the same non-reentrant tool while the abandoned call is
 * still running on the pool; a `SingleFlight` leader whose coroutine is destroyed publishes a failure to its followers
 * instead of leaving them waiting. What the work did is not undone, and the tool, and whatever else the work uses, must
 * stay alive until the pool thread has returned from it: the library holds no reference to a `Tool` that it was given
 * by reference. The destructor releases the loop's reference to the host executor and `Options::on_error` on the
 * host's thread once any in-progress pool wake has returned, so a pool thread that finishes later holds neither. Such
 * a thread may release the last of the loop's internal state when it finishes; by then that state holds nothing the
 * host gave and no coroutine.
 */
#pragma once

#include <neograph/api.h>
#include <runtime/host.h>

#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/execution_context.hpp>
#include <asio/io_context.hpp>
#include <asio/prefer.hpp>
#include <asio/query.hpp>
#include <asio/require.hpp>

#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

namespace neograph::async {

namespace detail {
class HostLoopCore;
/// Schedules a turn of the loop. Does nothing once the loop is closed.
NEOGRAPH_API void host_loop_wake(HostLoopCore* core) noexcept;

struct RuntimeClockTag {};
/// Tells the loop that runs `executor` about a RuntimeClock timer (HostTimer) that expires at `at`.
NEOGRAPH_API void note_deadline(const asio::any_io_executor& executor,
                                std::chrono::steady_clock::time_point at,
                                RuntimeClockTag) noexcept;
/// Takes back one RuntimeClock `note_deadline` for `at`.
NEOGRAPH_API void forget_deadline(const asio::any_io_executor& executor,
                                  std::chrono::steady_clock::time_point at,
                                  RuntimeClockTag) noexcept;

/// The io_context's executor, plus a turn of the loop whenever work is executed on it. Properties are forwarded, so
/// the adapted executors that Asio derives from it (blocking.never for a post, a strand's inner executor) wake the
/// loop too. `execute` may be called from any thread (see the note on threads above).
template <typename Executor>
class PumpedExecutor {
public:
    PumpedExecutor(Executor executor, HostLoopCore* core) noexcept
        : executor_(std::move(executor)), core_(core) {}

    template <typename Function>
    void execute(Function&& function) const {
        executor_.execute(std::forward<Function>(function));
        host_loop_wake(core_);
    }

    template <typename Property>
    auto query(const Property& property) const
        noexcept(noexcept(asio::query(std::declval<const Executor&>(), property)))
        -> decltype(asio::query(std::declval<const Executor&>(), property)) {
        return asio::query(executor_, property);
    }

    template <typename Property>
        requires asio::can_require<const Executor&, const Property&>::value
    auto require(const Property& property) const
        -> PumpedExecutor<std::decay_t<asio::require_result_t<const Executor&, const Property&>>> {
        return {asio::require(executor_, property), core_};
    }

    template <typename Property>
        requires asio::can_prefer<const Executor&, const Property&>::value
    auto prefer(const Property& property) const
        -> PumpedExecutor<std::decay_t<asio::prefer_result_t<const Executor&, const Property&>>> {
        return {asio::prefer(executor_, property), core_};
    }

    friend bool operator==(const PumpedExecutor& left, const PumpedExecutor& right) noexcept {
        return left.core_ == right.core_ && left.executor_ == right.executor_;
    }
    friend bool operator!=(const PumpedExecutor& left, const PumpedExecutor& right) noexcept {
        return !(left == right);
    }

private:
    Executor executor_;
    HostLoopCore* core_;
};
}  // namespace detail

struct HostLoopOptions {
    /// Handlers one turn runs before it yields to the host and schedules another. Bounds how long a graph of
    /// steps that never wait can hold the host's thread.
    std::size_t turn_handlers = 256;
    /// Called with a failure that escapes a handler. The engine's coroutines and `spawn` catch their own, so
    /// this is for a handler that someone posted to the loop. The loop continues. Unset: the failure is dropped.
    std::function<void(std::exception_ptr)> on_error;
};

class NEOGRAPH_API HostLoop {
public:
    using Options = HostLoopOptions;

    /// `host` is the executor that turns are scheduled on. Give the loop an executor of its own, not the one a
    /// Client runs on: a Client shuts its executor down when it is destroyed. The loop's turns and the Clients'
    /// tasks are then separate queues of one host event loop.
    explicit HostLoop(std::shared_ptr<sp::runtime::Executor> host, Options options = {});
    /// Destroys the io_context, and with it every coroutine that has not finished, those that await work on a pool of
    /// the process included (see the note on pools above).
    ~HostLoop();
    HostLoop(const HostLoop&) = delete;
    HostLoop& operator=(const HostLoop&) = delete;

    /// The executor to run engine work on (`engine->run_async`, `co_spawn`). It must not outlive the loop.
    asio::any_io_executor executor();

    /// Starts `work` on executor() and returns at once; `done(exception, result)` is called from a later turn when it
    /// finishes. The result of a failed `work` is default-constructed.
    template <typename T, typename Done>
    void spawn(asio::awaitable<T> work, Done done) {
        asio::co_spawn(executor(), std::move(work), std::move(done));
        wake();
    }

    /// Schedules a turn if none is scheduled. May be called from any thread.
    void wake() noexcept;
    /// Schedules a turn no earlier than `at` for an Asio timer that expires then.
    void wake_at(sp::runtime::SteadyTime at) noexcept;
    /// Takes back one `wake_at` for `at` whose timer was cancelled. Does nothing if none is noted.
    void forget_at(sp::runtime::SteadyTime at) noexcept;

    /// True when no turn is scheduled and no handler is ready. The host's thread asks.
    bool idle() const noexcept;

private:
    std::shared_ptr<detail::HostLoopCore> core_;
};

/// Tells the loop that runs `executor` about an Asio timer that expires at `at`, so that a turn is scheduled then. A
/// timer cannot do that itself: the host's loop does not see Asio's timer queue. Does nothing for an executor that
/// no HostLoop runs. Code that waits on an Asio timer under a HostLoop calls it, as the engine's own waits do. A turn
/// can run before Asio dispatches the timer, because the host's clock runs ahead of Asio's or Asio learns that the
/// timer is due from a thread of its own; the loop then looks again shortly, until Asio has dispatched it.
NEOGRAPH_API void note_deadline(const asio::any_io_executor& executor,
                                std::chrono::steady_clock::time_point at) noexcept;

/// Takes back one `note_deadline` for `at`, once the Asio timer it was for is cancelled, so that the loop does not
/// keep a host timer armed for a deadline nothing waits for. Does nothing for an executor that no HostLoop runs.
NEOGRAPH_API void forget_deadline(const asio::any_io_executor& executor,
                                  std::chrono::steady_clock::time_point at) noexcept;

/// True when `executor` is run by a HostLoop, including an executor derived from it (a strand of it, or one with
/// other properties). Nothing that waits for work on such an executor can finish: only the host's own turn runs it.
NEOGRAPH_API bool is_host_pumped(const asio::any_io_executor& executor) noexcept;

/// True while the calling thread is running a turn of a HostLoop (#556). Code there that blocks its thread waits for
/// work that only a later turn can do, and that turn cannot start until this one returns.
NEOGRAPH_API bool in_host_turn() noexcept;

}  // namespace neograph::async
