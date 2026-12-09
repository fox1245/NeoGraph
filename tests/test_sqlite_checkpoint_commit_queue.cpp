// Tests for the commit queue of SqliteCheckpointStore: asynchronous writes that callers issue while an earlier
// transaction runs share one transaction and one flush, and each keeps its own checks and its own answer.

#include "allocation_family.h"
#include "fixtures/manual_executor.h"
#include "fixtures/unique_temp_dir.h"

#include <neograph/async/host_loop.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/graph/coordinator.h>
#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/graph/types.h>
#include <neograph/store_opened_in_another_process.h>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/strand.hpp>

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace neograph;
using namespace neograph::graph;

namespace {

using StoreTestAccess = test_access::SqliteCheckpointStoreTestAccess;
using test_access::SqliteCommitQueueTestHooks;
using test_access::SqliteQueuedWriteKind;

// Every wait below is for an event; one that does not come within this bound is a failure.
constexpr auto kEventWaitBound = std::chrono::seconds(60);
// The busy timeout the other constructors use.
constexpr auto kBusyTimeout = std::chrono::seconds(5);

// Fixture caps that no test reaches unless it names its own (chosen by the tests, not the store's default caps).
SqliteCheckpointStore::CommitQueueOptions roomy_caps() {
    SqliteCheckpointStore::CommitQueueOptions caps;
    caps.max_batch_members = 64;
    caps.max_batch_bytes   = std::size_t{1} << 24;
    return caps;
}

std::shared_ptr<SqliteCheckpointStore> open_queued_store(
    const std::string& path, SqliteCheckpointStore::WriteGuard guard = {},
    SqliteCheckpointStore::CommitQueueOptions caps = roomy_caps()) {
    return std::make_shared<SqliteCheckpointStore>(path, kBusyTimeout, std::move(guard),
                                                   SqliteCheckpointStore::RaiseGuard{}, caps);
}

Checkpoint make_checkpoint(const std::string& thread_id, int step, int value, std::string parent_id = {}) {
    Checkpoint cp;
    cp.id              = Checkpoint::generate_id();
    cp.thread_id       = thread_id;
    cp.parent_id       = std::move(parent_id);
    cp.current_node    = "node_" + std::to_string(step);
    cp.next_nodes      = {"__end__"};
    cp.interrupt_phase = CheckpointPhase::Completed;
    cp.step            = step;
    cp.timestamp       = static_cast<std::int64_t>(step) * 100 + 1;
    cp.channel_values  = json{
        {"channels", json{{"value", json{{"value", value}, {"version", step + 1}}}}},
        {"global_version", static_cast<std::uint64_t>(step + 1)}};
    return cp;
}

PendingWrite make_write(const std::string& task_id, int value) {
    PendingWrite pw;
    pw.task_id   = task_id;
    pw.task_path = task_id;
    pw.node_name = "node";
    pw.writes    = json::array({json{{"channel", "log"}, {"value", json::array({value})}}});
    pw.command   = nullptr;
    pw.sends     = json::array();
    pw.step      = 1;
    pw.timestamp = 200 + value;
    return pw;
}

int write_value(const PendingWrite& pw) { return pw.writes.at(0).at("value").at(0).get<int>(); }

class Events {
public:
    void note() {
        {
            std::lock_guard lock(mutex_);
            ++count_;
        }
        changed_.notify_all();
    }
    std::size_t count() const {
        std::lock_guard lock(mutex_);
        return count_;
    }
    bool wait_for(std::size_t at_least) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, kEventWaitBound, [&] { return count_ >= at_least; });
    }

private:
    mutable std::mutex      mutex_;
    std::condition_variable changed_;
    std::size_t             count_ = 0;
};

// Holds whoever waits on it until it is opened; a wait that outlasts the bound is recorded and returns.
class Gate {
public:
    void wait() {
        std::unique_lock lock(mutex_);
        if (!changed_.wait_for(lock, kEventWaitBound, [&] { return open_; })) timed_out_ = true;
    }
    void open() {
        {
            std::lock_guard lock(mutex_);
            open_ = true;
        }
        changed_.notify_all();
    }
    bool timed_out() const {
        std::lock_guard lock(mutex_);
        return timed_out_;
    }

private:
    mutable std::mutex      mutex_;
    std::condition_variable changed_;
    bool                    open_      = false;
    bool                    timed_out_ = false;
};

struct CallOutcome {
    bool               done = false;
    std::exception_ptr error;
};

// Callers that await the store on their own threads, as the branches of a step do on the engine's executor (one
// thread unless the test names more: then any of them may resume a caller). Declare it before the store, so that
// the store (whose destructor answers writes still queued) goes first.
class AsyncCallers {
public:
    explicit AsyncCallers(std::size_t threads = 1) : work_(asio::make_work_guard(io_)) {
        for (std::size_t i = 0; i < threads; ++i) threads_.emplace_back([this] { io_.run(); });
    }
    ~AsyncCallers() { join(); }
    // Lets the callers' threads end once every call has ended, and waits for them.
    void join() {
        work_.reset();
        for (auto& thread : threads_) {
            if (thread.joinable()) thread.join();
        }
    }
    AsyncCallers(const AsyncCallers&)            = delete;
    AsyncCallers& operator=(const AsyncCallers&) = delete;

    // Starts `call` on the callers' thread; its outcome is kept when it ends. Returns its index.
    std::size_t start(std::function<asio::awaitable<void>()> call) { return start_on(io_.get_executor(), std::move(call)); }
    // A strand of the callers' threads: calls started on it begin in the order they were started, one at a time.
    asio::strand<asio::io_context::executor_type> strand() { return asio::make_strand(io_); }
    // Starts `call` on `executor` (the callers' threads or one of their strands).
    template <typename Executor>
    std::size_t start_on(const Executor& executor, std::function<asio::awaitable<void>()> call) {
        std::size_t index = 0;
        {
            std::lock_guard lock(mutex_);
            index = outcomes_.size();
            outcomes_.emplace_back();
        }
        asio::co_spawn(
            executor,
            [this, index, call = std::move(call)]() -> asio::awaitable<void> {
                std::exception_ptr error;
                try {
                    co_await call();
                } catch (...) {
                    error = std::current_exception();
                }
                {
                    std::lock_guard lock(mutex_);
                    outcomes_[index].done  = true;
                    outcomes_[index].error = error;
                }
                finished_.note();
            },
            asio::detached);
        return index;
    }
    bool        wait_finished(std::size_t at_least) { return finished_.wait_for(at_least); }
    std::size_t finished() const { return finished_.count(); }
    CallOutcome outcome(std::size_t index) {
        std::lock_guard lock(mutex_);
        return outcomes_.at(index);
    }

private:
    asio::io_context                                         io_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::mutex                                               mutex_;
    std::deque<CallOutcome>                                  outcomes_;
    Events                                                   finished_;
    std::vector<std::thread>                                 threads_;
};

// Ends, when it goes out of scope, every thread that can still run one of the test's hooks: `release_store` drops
// the test's references to the store (whose destructor waits for its drain; a caller that holds the last one
// destroys it before its thread ends), then the callers' threads are joined. A hook runs on those threads after the
// point a test waits for (a hook that noted an event may still be inside the notify), so the test declares this
// after every object its hooks use: those objects then outlive every thread that can use them, also when an
// assertion leaves the test early.
class HookThreadsEnd {
public:
    HookThreadsEnd(AsyncCallers& callers, std::function<void()> release_store)
        : callers_(callers), release_store_(std::move(release_store)) {}
    ~HookThreadsEnd() {
        release_store_();
        callers_.join();
    }
    HookThreadsEnd(const HookThreadsEnd&)            = delete;
    HookThreadsEnd& operator=(const HookThreadsEnd&) = delete;

private:
    AsyncCallers&         callers_;
    std::function<void()> release_store_;
};

std::function<asio::awaitable<void>()> pending_write_call(std::shared_ptr<CheckpointStore> store,
                                                          std::string thread_id, std::string parent_id,
                                                          PendingWrite write,
                                                          CheckpointWriteFence fence = {}) {
    return [store = std::move(store), thread_id = std::move(thread_id), parent_id = std::move(parent_id),
            write = std::move(write), fence = std::move(fence)]() {
        return store->put_writes_async(thread_id, parent_id, write, fence);
    };
}

std::function<asio::awaitable<void>()> step_commit_call(std::shared_ptr<SqliteCheckpointStore> store,
                                                        Checkpoint checkpoint) {
    return [store = std::move(store), checkpoint = std::move(checkpoint)]() {
        const auto parent = checkpoint.parent_id;
        return store->commit_step_async(checkpoint, {}, parent);
    };
}

template <typename Error>
bool failed_with(const CallOutcome& outcome) {
    if (!outcome.done || !outcome.error) return false;
    try {
        std::rethrow_exception(outcome.error);
    } catch (const Error&) {
        return true;
    } catch (...) {
        return false;
    }
}

class GuardRefusal final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class DrainFault final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

std::uint64_t commits(const SqliteCheckpointStore& store) {
    return StoreTestAccess::committed_write_transactions(store);
}

} // namespace

TEST(SqliteCheckpointCommitQueue, ALoneWriteIsTakenAtOnceAndCommitsAlone) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-lone-");
    AsyncCallers callers;
    auto         store  = open_queued_store(dir.file("lone.sqlite"));
    const auto   parent = make_checkpoint("t-lone", 0, 1);
    store->save(parent);

    Events                     enqueued;
    Events                     batches;
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) { batches.note(); };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    const auto before = commits(*store);
    callers.start(pending_write_call(store, "t-lone", parent.id, make_write("a", 1)));
    ASSERT_TRUE(callers.wait_finished(1));
    EXPECT_FALSE(callers.outcome(0).error);
    EXPECT_EQ(commits(*store) - before, 1u);
    EXPECT_EQ(enqueued.count(), 1u) << "the write did not go through the queue";
    EXPECT_EQ(batches.count(), 1u);
    EXPECT_EQ(store->get_writes("t-lone", parent.id).size(), 1u);
}

TEST(SqliteCheckpointCommitQueue, WritesQueuedWhileTheDrainIsHeldCommitInOneTransactionInArrivalOrder) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-batch-");
    AsyncCallers callers;
    auto         store  = open_queued_store(dir.file("batch.sqlite"));
    const auto   parent = make_checkpoint("t-batch", 0, 1);
    store->save(parent);

    constexpr std::size_t      kWrites = 8;
    Events                     enqueued;
    Gate                       first_batch;
    std::atomic<std::size_t>   batches{0};
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) first_batch.wait();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    const auto before = commits(*store);
    for (std::size_t i = 0; i < kWrites; ++i) {
        callers.start(pending_write_call(store, "t-batch", parent.id,
                                         make_write("task-" + std::to_string(i), static_cast<int>(i))));
        // One at a time, so the arrival order is the order of i.
        ASSERT_TRUE(enqueued.wait_for(i + 1));
    }
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(kWrites));
    EXPECT_FALSE(first_batch.timed_out());
    for (std::size_t i = 0; i < kWrites; ++i) EXPECT_FALSE(callers.outcome(i).error) << i;
    EXPECT_EQ(commits(*store) - before, 1u);
    EXPECT_EQ(batches.load(), 1u);

    const auto rows = store->get_writes("t-batch", parent.id);
    ASSERT_EQ(rows.size(), kWrites);
    for (std::size_t i = 0; i < kWrites; ++i) {
        EXPECT_EQ(rows[i].task_id, "task-" + std::to_string(i)) << "seq order is not the arrival order";
    }
}

TEST(SqliteCheckpointCommitQueue, NoCallerIsAnsweredBeforeTheSharedCommit) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-answer-");
    AsyncCallers callers;
    auto         store  = open_queued_store(dir.file("answer.sqlite"));
    const auto   parent = make_checkpoint("t-answer", 0, 1);
    store->save(parent);

    constexpr std::size_t      kWrites = 4;
    Events                     enqueued;
    Events                     commit_reached;
    Gate                       first_batch;
    std::atomic<std::size_t>   batches{0};
    std::uint64_t              answered_at_commit = 0;
    std::size_t                finished_at_commit = 0;
    std::size_t                batch_size         = 0;
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) first_batch.wait();
    };
    hooks.before_commit = [&](const std::vector<SqliteQueuedWriteKind>& kinds) {
        answered_at_commit = StoreTestAccess::answered_queued_writes(*store);
        finished_at_commit = callers.finished();
        batch_size         = kinds.size();
        commit_reached.note();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    for (std::size_t i = 0; i < kWrites; ++i) {
        callers.start(pending_write_call(store, "t-answer", parent.id,
                                         make_write("task-" + std::to_string(i), static_cast<int>(i))));
    }
    ASSERT_TRUE(enqueued.wait_for(kWrites));
    first_batch.open();
    ASSERT_TRUE(commit_reached.wait_for(1));
    ASSERT_TRUE(callers.wait_finished(kWrites));
    EXPECT_EQ(batch_size, kWrites);
    EXPECT_EQ(answered_at_commit, 0u) << "a caller was answered before the COMMIT";
    EXPECT_EQ(finished_at_commit, 0u);
    EXPECT_EQ(StoreTestAccess::answered_queued_writes(*store), kWrites);
    for (std::size_t i = 0; i < kWrites; ++i) EXPECT_FALSE(callers.outcome(i).error) << i;
}

TEST(SqliteCheckpointCommitQueue, AFenceRefusalIsTheWritesOwnAndEachWriteIsCheckedAgainstTheFenceAtItsTurn) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-fence-");
    AsyncCallers      callers;
    auto              store  = open_queued_store(dir.file("fence.sqlite"));
    const std::string owner  = "scope-fence";
    const std::string run_id = "run-fence";
    const auto        parent = make_checkpoint("t-fence", 0, 1);
    store->save(parent);
    ASSERT_EQ(store->raise_fence(owner, run_id, 1), 1u);

    Events                     enqueued;
    Gate                       first_batch;
    std::atomic<std::size_t>   batches{0};
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) first_batch.wait();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    // A raises the stored fence to 2; B, under fence 1, is then stale at its turn; C, under 2, is current.
    const CheckpointWriteFence f1{owner, run_id, 1};
    const CheckpointWriteFence f2{owner, run_id, 2};
    const auto                 before = commits(*store);
    callers.start(pending_write_call(store, "t-fence", parent.id, make_write("a", 1), f2));
    ASSERT_TRUE(enqueued.wait_for(1));
    callers.start(pending_write_call(store, "t-fence", parent.id, make_write("b", 2), f1));
    ASSERT_TRUE(enqueued.wait_for(2));
    callers.start(pending_write_call(store, "t-fence", parent.id, make_write("c", 3), f2));
    ASSERT_TRUE(enqueued.wait_for(3));
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(3));

    EXPECT_FALSE(callers.outcome(0).error);
    ASSERT_TRUE(failed_with<CheckpointWriteFenceError>(callers.outcome(1)));
    try {
        std::rethrow_exception(callers.outcome(1).error);
    } catch (const CheckpointWriteFenceError& refusal) {
        EXPECT_EQ(refusal.refusal().writer_fence, 1u);
        EXPECT_EQ(refusal.refusal().stored_fence, 2u);
    }
    EXPECT_FALSE(callers.outcome(2).error);
    EXPECT_EQ(commits(*store) - before, 1u);
    EXPECT_EQ(store->load_fence(owner, run_id), 2u);
    const auto rows = store->get_writes("t-fence", parent.id);
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0].task_id, "a");
    EXPECT_EQ(rows[1].task_id, "c");
}

TEST(SqliteCheckpointCommitQueue, WritesUnderOneUnchangedFenceInOneBatchAreAllAdmitted) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-samefence-");
    AsyncCallers      callers;
    auto              store  = open_queued_store(dir.file("samefence.sqlite"));
    const std::string owner  = "scope-same";
    const std::string run_id = "run-same";
    const auto        parent = make_checkpoint("t-same", 0, 1);
    store->save(parent);

    constexpr std::size_t      kWrites = 4;
    Events                     enqueued;
    Gate                       first_batch;
    std::atomic<std::size_t>   batches{0};
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) first_batch.wait();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    const CheckpointWriteFence f1{owner, run_id, 1};
    const auto                 before = commits(*store);
    for (std::size_t i = 0; i < kWrites; ++i) {
        callers.start(pending_write_call(store, "t-same", parent.id,
                                         make_write("task-" + std::to_string(i), static_cast<int>(i)), f1));
    }
    ASSERT_TRUE(enqueued.wait_for(kWrites));
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(kWrites));
    for (std::size_t i = 0; i < kWrites; ++i) EXPECT_FALSE(callers.outcome(i).error) << i;
    EXPECT_EQ(commits(*store) - before, 1u);
    EXPECT_EQ(store->load_fence(owner, run_id), 1u);
    EXPECT_EQ(store->get_writes("t-same", parent.id).size(), kWrites);
}

TEST(SqliteCheckpointCommitQueue, AWriteGuardThrowFailsOnlyItsWriteAndUndoesTheFenceItRaised) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-guard-");
    AsyncCallers      callers;
    const std::string refused_thread = "t-guard-refused";
    auto              store          = open_queued_store(
        dir.file("guard.sqlite"), [&](sqlite3*, const std::string& thread_id) {
            if (thread_id == refused_thread) throw GuardRefusal("the guard refuses this thread");
        });
    const std::string owner   = "scope-guard";
    const std::string run_id  = "run-guard";
    const auto        refused = make_checkpoint(refused_thread, 0, 1);
    const auto        kept    = make_checkpoint("t-guard-kept", 0, 2);
    store->save(kept);
    ASSERT_EQ(store->raise_fence(owner, run_id, 1), 1u);

    Events                     enqueued;
    Gate                       first_batch;
    std::atomic<std::size_t>   batches{0};
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) first_batch.wait();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    // X raises the fence to 3 and is then refused by the guard: its rollback must take the 3 back, or Y and Z,
    // under fence 2, would be stale at their turn.
    const CheckpointWriteFence f2{owner, run_id, 2};
    const CheckpointWriteFence f3{owner, run_id, 3};
    const auto                 before = commits(*store);
    callers.start(pending_write_call(store, refused_thread, refused.id, make_write("x", 1), f3));
    ASSERT_TRUE(enqueued.wait_for(1));
    callers.start(pending_write_call(store, "t-guard-kept", kept.id, make_write("y", 2), f2));
    ASSERT_TRUE(enqueued.wait_for(2));
    callers.start(pending_write_call(store, "t-guard-kept", kept.id, make_write("z", 3), f2));
    ASSERT_TRUE(enqueued.wait_for(3));
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(3));

    EXPECT_TRUE(failed_with<GuardRefusal>(callers.outcome(0)));
    EXPECT_FALSE(callers.outcome(1).error);
    EXPECT_FALSE(callers.outcome(2).error);
    EXPECT_EQ(commits(*store) - before, 1u);
    EXPECT_EQ(store->load_fence(owner, run_id), 2u);
    EXPECT_TRUE(store->get_writes(refused_thread, refused.id).empty());
    const auto rows = store->get_writes("t-guard-kept", kept.id);
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0].task_id, "y");
    EXPECT_EQ(rows[1].task_id, "z");
}

// A Program run writes through its FencedCheckpointStore, which forwards to the store's 4-argument form with the
// run's fence: those writes reach the queue too and share one transaction.
TEST(SqliteCheckpointCommitQueue, FencedWritesThroughTheRunWrapperShareOneTransaction) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-wrapper-");
    AsyncCallers      callers;
    auto              store  = open_queued_store(dir.file("wrapper.sqlite"));
    const std::string owner  = "scope-wrapper";
    const std::string run_id = "run-wrapper";
    const auto        parent = make_checkpoint("t-wrapper", 0, 1);
    store->save(parent);
    auto fenced = std::make_shared<FencedCheckpointStore>(store, owner, run_id, 1);

    constexpr std::size_t      kWrites = 3;
    Events                     enqueued;
    Gate                       first_batch;
    std::atomic<std::size_t>   batches{0};
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) first_batch.wait();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { fenced.reset(); store.reset(); });

    const auto before = commits(*store);
    for (std::size_t i = 0; i < kWrites; ++i) {
        callers.start(pending_write_call(fenced, "t-wrapper", parent.id,
                                         make_write("task-" + std::to_string(i), static_cast<int>(i))));
        ASSERT_TRUE(enqueued.wait_for(i + 1));
    }
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(kWrites));
    for (std::size_t i = 0; i < kWrites; ++i) EXPECT_FALSE(callers.outcome(i).error) << i;
    EXPECT_EQ(commits(*store) - before, 1u);
    EXPECT_EQ(store->load_fence(owner, run_id), 1u) << "the run's fence was not checked in the batch";
    const auto rows = store->get_writes("t-wrapper", parent.id);
    ASSERT_EQ(rows.size(), kWrites);
    for (std::size_t i = 0; i < kWrites; ++i) EXPECT_EQ(rows[i].task_id, "task-" + std::to_string(i));
}

TEST(SqliteCheckpointCommitQueue, StepCommitsOfTwoThreadsShareOneTransaction) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-steps-");
    AsyncCallers callers;
    auto         store    = open_queued_store(dir.file("steps.sqlite"));
    const auto   parent_a = make_checkpoint("t-step-a", 0, 1);
    const auto   parent_b = make_checkpoint("t-step-b", 0, 2);
    store->save(parent_a);
    store->save(parent_b);
    store->put_writes("t-step-a", parent_a.id, make_write("a", 1));
    store->put_writes("t-step-b", parent_b.id, make_write("b", 2));
    const auto step_a = make_checkpoint("t-step-a", 1, 3, parent_a.id);
    const auto step_b = make_checkpoint("t-step-b", 1, 4, parent_b.id);

    Events                     step_commits_enqueued;
    Gate                       first_batch;
    std::atomic<std::size_t>   batches{0};
    std::vector<SqliteQueuedWriteKind> committed_kinds;
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued = [&](SqliteQueuedWriteKind kind) {
        if (kind == SqliteQueuedWriteKind::StepCommit) step_commits_enqueued.note();
    };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) first_batch.wait();
    };
    hooks.before_commit = [&](const std::vector<SqliteQueuedWriteKind>& kinds) { committed_kinds = kinds; };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    const auto before = commits(*store);
    callers.start(step_commit_call(store, step_a));
    callers.start(step_commit_call(store, step_b));
    ASSERT_TRUE(step_commits_enqueued.wait_for(2));
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(2));
    EXPECT_FALSE(callers.outcome(0).error);
    EXPECT_FALSE(callers.outcome(1).error);
    EXPECT_EQ(commits(*store) - before, 1u);
    EXPECT_EQ(committed_kinds, (std::vector<SqliteQueuedWriteKind>{SqliteQueuedWriteKind::StepCommit,
                                                                   SqliteQueuedWriteKind::StepCommit}));
    EXPECT_EQ(store->load_latest("t-step-a")->id, step_a.id);
    EXPECT_EQ(store->load_latest("t-step-b")->id, step_b.id);
    EXPECT_TRUE(store->get_writes("t-step-a", parent_a.id).empty());
    EXPECT_TRUE(store->get_writes("t-step-b", parent_b.id).empty());
}

// Two rows of one task id under one parent come from a second execution of the step (another attempt, under a
// higher fence), not from one worker. In one batch they keep their arrival order, and resume replays what it
// replays without the queue: the newest row of the task id.
TEST(SqliteCheckpointCommitQueue, TwoExecutionsOfOneTaskKeepTheirArrivalOrderAndResumeReplaysTheNewerRow) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-attempts-");
    const std::string owner  = "scope-attempts";
    const std::string run_id = "run-attempts";
    const CheckpointWriteFence attempt1{owner, run_id, 1};
    const CheckpointWriteFence attempt2{owner, run_id, 2};
    const auto parent = make_checkpoint("t-attempts", 0, 1);

    // Without the queue: the two executions write one after the other.
    std::string unqueued_choice;
    {
        SqliteCheckpointStore plain(dir.file("plain.sqlite"));
        plain.save(parent);
        plain.put_writes("t-attempts", parent.id, make_write("a", 1), attempt1);
        plain.put_writes("t-attempts", parent.id, make_write("a", 2), attempt2);
        const auto replay = resume_pending_writes(plain, parent);
        ASSERT_EQ(replay.size(), 1u);
        unqueued_choice = std::to_string(write_value(replay.front()));
    }

    AsyncCallers               callers;
    auto                       store = open_queued_store(dir.file("queued.sqlite"));
    store->save(parent);
    Events                     enqueued;
    Gate                       first_batch;
    std::atomic<std::size_t>   batches{0};
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) first_batch.wait();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    const auto before = commits(*store);
    callers.start(pending_write_call(store, "t-attempts", parent.id, make_write("a", 1), attempt1));
    ASSERT_TRUE(enqueued.wait_for(1));
    callers.start(pending_write_call(store, "t-attempts", parent.id, make_write("a", 2), attempt2));
    ASSERT_TRUE(enqueued.wait_for(2));
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(2));
    EXPECT_FALSE(callers.outcome(0).error);
    EXPECT_FALSE(callers.outcome(1).error);
    EXPECT_EQ(commits(*store) - before, 1u);

    const auto rows = store->get_writes("t-attempts", parent.id);
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(write_value(rows[0]), 1) << "the earlier execution's row must have the lower seq";
    EXPECT_EQ(write_value(rows[1]), 2);
    const auto replay = resume_pending_writes(*store, parent);
    ASSERT_EQ(replay.size(), 1u);
    EXPECT_EQ(std::to_string(write_value(replay.front())), unqueued_choice);
    EXPECT_EQ(write_value(replay.front()), 2) << "resume replays the newest row of a task id";
}

TEST(SqliteCheckpointCommitQueue, TheCapsSplitABatchAndTheFirstWriteIsTakenWhateverItsSize) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-caps-");
    struct Case {
        std::string name;
        std::size_t members;
        std::size_t bytes;
        std::size_t writes;
        std::size_t expected_commits;
    };
    // Every write below is larger than one byte, so the byte cap of 1 takes one write per batch.
    const std::vector<Case> cases{
        {"members", 2, roomy_caps().max_batch_bytes, 5, 3},
        {"bytes", roomy_caps().max_batch_members, 1, 3, 3},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        AsyncCallers callers;
        SqliteCheckpointStore::CommitQueueOptions caps;
        caps.max_batch_members = c.members;
        caps.max_batch_bytes   = c.bytes;
        auto       store  = open_queued_store(dir.file(c.name + ".sqlite"), {}, caps);
        const auto parent = make_checkpoint("t-caps", 0, 1);
        store->save(parent);

        Events                     enqueued;
        Gate                       first_batch;
        std::atomic<std::size_t>   batches{0};
        SqliteCommitQueueTestHooks hooks;
        hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
        hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
            if (batches.fetch_add(1) == 0) first_batch.wait();
        };
        StoreTestAccess::set_commit_queue_hooks(*store, hooks);
        const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

        const auto before = commits(*store);
        for (std::size_t i = 0; i < c.writes; ++i) {
            callers.start(pending_write_call(store, "t-caps", parent.id,
                                             make_write("task-" + std::to_string(i), static_cast<int>(i))));
            ASSERT_TRUE(enqueued.wait_for(i + 1));
        }
        first_batch.open();
        ASSERT_TRUE(callers.wait_finished(c.writes));
        for (std::size_t i = 0; i < c.writes; ++i) EXPECT_FALSE(callers.outcome(i).error) << i;
        EXPECT_EQ(commits(*store) - before, c.expected_commits);
        const auto rows = store->get_writes("t-caps", parent.id);
        ASSERT_EQ(rows.size(), c.writes);
        for (std::size_t i = 0; i < c.writes; ++i) EXPECT_EQ(rows[i].task_id, "task-" + std::to_string(i));
    }
}

// The drain clears "in flight" under the queue's lock when it finds the queue empty, so a write queued right
// after that starts a drain of its own instead of waiting for one that has stopped.
TEST(SqliteCheckpointCommitQueue, AWriteQueuedRightAfterTheDrainWentIdleIsStillCommitted) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-idle-");
    AsyncCallers     callers;
    asio::io_context late_io;  // before the store, which may still hold the late write's answer for it
    auto             store  = open_queued_store(dir.file("idle.sqlite"));
    const auto       parent = make_checkpoint("t-idle", 0, 1);
    store->save(parent);

    std::atomic<bool>          armed{true};
    std::atomic<bool>          late_done{false};
    std::exception_ptr         late_error;
    Events                     idle_hook_done;
    SqliteCommitQueueTestHooks hooks;
    hooks.idle = [&] {
        if (!armed.exchange(false)) return;
        // On the drain's thread, at the moment it went idle: queue a write and return.
        asio::co_spawn(
            late_io,
            [&]() -> asio::awaitable<void> {
                try {
                    co_await store->put_writes_async("t-idle", parent.id, make_write("late", 2));
                } catch (...) {
                    late_error = std::current_exception();
                }
                late_done = true;
            },
            asio::detached);
        late_io.poll();
        idle_hook_done.note();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    callers.start(pending_write_call(store, "t-idle", parent.id, make_write("first", 1)));
    ASSERT_TRUE(callers.wait_finished(1));
    ASSERT_TRUE(idle_hook_done.wait_for(1));
    late_io.restart();
    late_io.run_for(kEventWaitBound);
    ASSERT_TRUE(late_done.load()) << "the write queued as the drain went idle was never committed";
    EXPECT_FALSE(late_error);
    EXPECT_EQ(store->get_writes("t-idle", parent.id).size(), 2u);
}

TEST(SqliteCheckpointCommitQueue, ACapOfZeroIsRefused) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-zero-");
    for (const bool zero_members : {true, false}) {
        auto caps = roomy_caps();
        if (zero_members) caps.max_batch_members = 0;
        else caps.max_batch_bytes = 0;
        EXPECT_THROW(SqliteCheckpointStore(dir.file(zero_members ? "m.sqlite" : "b.sqlite"), kBusyTimeout,
                                           SqliteCheckpointStore::WriteGuard{},
                                           SqliteCheckpointStore::RaiseGuard{}, caps),
                     std::invalid_argument);
    }
}

namespace {
class DerivedQueuedStore final : public SqliteCheckpointStore {
public:
    explicit DerivedQueuedStore(const std::string& path)
        : SqliteCheckpointStore(path, kBusyTimeout, WriteGuard{}, RaiseGuard{}, roomy_caps()) {}
};
} // namespace

TEST(SqliteCheckpointCommitQueue, ASubclassKeepsTheWritesOfTheBaseClass) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-derived-");
    AsyncCallers               callers;
    auto                       store  = std::make_shared<DerivedQueuedStore>(dir.file("derived.sqlite"));
    const auto                 parent = make_checkpoint("t-derived", 0, 1);
    store->save(parent);
    Events                     enqueued;
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    const auto before = commits(*store);
    std::shared_ptr<SqliteCheckpointStore> base = store;
    callers.start(pending_write_call(base, "t-derived", parent.id, make_write("a", 1)));
    ASSERT_TRUE(callers.wait_finished(1));
    EXPECT_FALSE(callers.outcome(0).error);
    EXPECT_EQ(commits(*store) - before, 1u);
    EXPECT_EQ(enqueued.count(), 0u);
}

TEST(SqliteCheckpointCommitQueue, AThrowOfTheDrainAnswersEveryQueuedWriteOnceAndALaterWriteStartsAgain) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-throw-");
    AsyncCallers callers;
    auto         store  = open_queued_store(dir.file("throw.sqlite"));
    const auto   parent = make_checkpoint("t-throw", 0, 1);
    store->save(parent);

    constexpr std::size_t      kWrites = 3;
    Events                     enqueued;
    Gate                       first_batch;
    std::atomic<std::size_t>   batches{0};
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) != 0) return;
        first_batch.wait();
        throw DrainFault("the drain fails before it takes a batch");
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    const auto before = commits(*store);
    for (std::size_t i = 0; i < kWrites; ++i) {
        callers.start(pending_write_call(store, "t-throw", parent.id,
                                         make_write("task-" + std::to_string(i), static_cast<int>(i))));
    }
    ASSERT_TRUE(enqueued.wait_for(kWrites));
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(kWrites));
    for (std::size_t i = 0; i < kWrites; ++i) EXPECT_TRUE(failed_with<DrainFault>(callers.outcome(i))) << i;
    EXPECT_EQ(StoreTestAccess::answered_queued_writes(*store), kWrites);
    EXPECT_EQ(commits(*store) - before, 0u);
    EXPECT_TRUE(store->get_writes("t-throw", parent.id).empty());

    // "In flight" was released: the next write starts a drain and commits.
    callers.start(pending_write_call(store, "t-throw", parent.id, make_write("after", 9)));
    ASSERT_TRUE(callers.wait_finished(kWrites + 1));
    EXPECT_FALSE(callers.outcome(kWrites).error);
    EXPECT_EQ(StoreTestAccess::answered_queued_writes(*store), kWrites + 1);
    EXPECT_EQ(store->get_writes("t-throw", parent.id).size(), 1u);
}

TEST(SqliteCheckpointCommitQueue, AFailedStartOfTheDrainAnswersTheWriteAndALaterWriteStartsAgain) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-start-");
    AsyncCallers callers;
    auto         store  = open_queued_store(dir.file("start.sqlite"));
    const auto   parent = make_checkpoint("t-start", 0, 1);
    store->save(parent);

    std::atomic<bool>          fail_start{true};
    SqliteCommitQueueTestHooks hooks;
    hooks.start = [&] {
        if (fail_start.exchange(false)) throw DrainFault("the drain cannot start");
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    callers.start(pending_write_call(store, "t-start", parent.id, make_write("first", 1)));
    ASSERT_TRUE(callers.wait_finished(1));
    EXPECT_TRUE(failed_with<DrainFault>(callers.outcome(0)));
    EXPECT_TRUE(store->get_writes("t-start", parent.id).empty());

    callers.start(pending_write_call(store, "t-start", parent.id, make_write("second", 2)));
    ASSERT_TRUE(callers.wait_finished(2)) << "\"in flight\" stayed set after the failed start";
    EXPECT_FALSE(callers.outcome(1).error);
    EXPECT_EQ(store->get_writes("t-start", parent.id).size(), 1u);
}

TEST(SqliteCheckpointCommitQueue, DestroyingTheStoreAnswersTheWritesStillQueuedWithTheClosedError) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-close-");
    const std::string                 path = dir.file("close.sqlite");
    AsyncCallers                      callers;
    auto                              store  = open_queued_store(path);
    const auto                        parent = make_checkpoint("t-close", 0, 1);
    store->save(parent);

    constexpr std::size_t      kWrites = 3;
    Events                     enqueued;
    Gate                       first_batch;
    std::atomic<std::size_t>   batches{0};
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) first_batch.wait();
    };
    // The destructor closed the queue: the drain, held before its first batch, may go on.
    hooks.closing = [&] { first_batch.open(); };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    // The callers hold the store only through this pointer, as a frame that was destroyed would.
    SqliteCheckpointStore* const raw = store.get();
    for (std::size_t i = 0; i < kWrites; ++i) {
        callers.start([raw, parent_id = parent.id, i]() -> asio::awaitable<void> {
            const auto write = make_write("task-" + std::to_string(i), static_cast<int>(i));
            co_await raw->put_writes_async("t-close", parent_id, write);
        });
    }
    ASSERT_TRUE(enqueued.wait_for(kWrites));
    store.reset();
    ASSERT_TRUE(callers.wait_finished(kWrites));
    EXPECT_FALSE(first_batch.timed_out());
    for (std::size_t i = 0; i < kWrites; ++i) {
        EXPECT_TRUE(failed_with<SqliteCheckpointStoreClosed>(callers.outcome(i))) << i;
    }
    SqliteCheckpointStore reopened(path);
    EXPECT_TRUE(reopened.get_writes("t-close", parent.id).empty());
}

// The drain holds no reference to the store: a caller whose frame holds the last one destroys the store on its own
// thread after its answer, never on the drain's.
TEST(SqliteCheckpointCommitQueue, TheLastCallerDestroysTheStoreOnItsOwnThreadNeverOnTheDrains) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-lastref-");
    AsyncCallers                      callers;
    auto                              store  = open_queued_store(dir.file("lastref.sqlite"));
    const auto                        parent = make_checkpoint("t-lastref", 0, 1);
    store->save(parent);

    std::atomic<std::thread::id> drain_thread{};
    std::atomic<std::thread::id> destroying_thread{};
    Events                       enqueued;
    Events                       destroyed;
    Gate                         first_batch;
    SqliteCommitQueueTestHooks   hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        drain_thread = std::this_thread::get_id();
        first_batch.wait();
    };
    hooks.closing = [&] {
        destroying_thread = std::this_thread::get_id();
        destroyed.note();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    callers.start(pending_write_call(store, "t-lastref", parent.id, make_write("a", 1)));
    ASSERT_TRUE(enqueued.wait_for(1));
    store.reset();  // the call's frame now holds the only reference
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(1));
    ASSERT_TRUE(destroyed.wait_for(1));
    EXPECT_FALSE(callers.outcome(0).error);
    EXPECT_NE(destroying_thread.load(), std::thread::id{});
    EXPECT_NE(destroying_thread.load(), drain_thread.load());
    EXPECT_NE(destroying_thread.load(), std::this_thread::get_id()) << "the test thread held no reference";
    callers.join();  // the destructor ran on a caller's thread: it has returned once that thread has ended
    SqliteCheckpointStore reopened(dir.file("lastref.sqlite"));
    EXPECT_EQ(reopened.get_writes("t-lastref", parent.id).size(), 1u);
}

namespace {
// Records the thread that destroys the coroutine frame it lives in.
struct FrameMarker {
    std::atomic<std::thread::id>* destroyed_on;
    Events*                       destroyed;
    ~FrameMarker() {
        *destroyed_on = std::this_thread::get_id();
        destroyed->note();
    }
};
}  // namespace

// An answer whose post fails does not end the drain (it is not a throw out of it) and does not end the caller's
// coroutine on the drain's thread, where its frame could hold the last reference to the store: the caller is not
// resumed, and its coroutine is unwound through its own executor. The write itself was committed, and the drain
// goes on with the next write.
TEST(SqliteCheckpointCommitQueue, AnAnswerWhosePostFailsUnwindsTheCallerOnItsOwnExecutorNotOnTheDrain) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-postfail-");
    AsyncCallers                      callers;
    auto                              store  = open_queued_store(dir.file("postfail.sqlite"));
    const auto                        parent = make_checkpoint("t-postfail", 0, 1);
    store->save(parent);

    std::atomic<std::thread::id> drain_thread{};
    std::atomic<std::thread::id> frame_destroyed_on{};
    std::atomic<bool>            fail_post{true};
    Events                       post_failed;
    Events                       frame_destroyed;
    SqliteCommitQueueTestHooks   hooks;
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        drain_thread = std::this_thread::get_id();
    };
    hooks.post = [&] {
        if (!fail_post.exchange(false)) return;
        post_failed.note();
        throw DrainFault("the post of an answer fails");
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    SqliteCheckpointStore* const raw = store.get();
    callers.start([raw, parent_id = parent.id, &frame_destroyed_on, &frame_destroyed]() -> asio::awaitable<void> {
        FrameMarker marker{&frame_destroyed_on, &frame_destroyed};
        const auto  write = make_write("a", 1);
        co_await raw->put_writes_async("t-postfail", parent_id, write);
    });
    ASSERT_TRUE(post_failed.wait_for(1));
    ASSERT_TRUE(frame_destroyed.wait_for(1));
    EXPECT_NE(frame_destroyed_on.load(), drain_thread.load()) << "the caller's coroutine ended on the drain's thread";
    EXPECT_NE(frame_destroyed_on.load(), std::this_thread::get_id());
    EXPECT_EQ(callers.finished(), 0u) << "a caller whose answer was not posted was resumed";
    EXPECT_EQ(store->get_writes("t-postfail", parent.id).size(), 1u);
    // The drain is still there: the next write is answered.
    callers.start(pending_write_call(store, "t-postfail", parent.id, make_write("b", 2)));
    ASSERT_TRUE(callers.wait_finished(1));
    EXPECT_FALSE(callers.outcome(1).error);
    EXPECT_EQ(store->get_writes("t-postfail", parent.id).size(), 2u);
}

// A write queued while the drain waits for one is taken as soon as it is in the queue: the thread that queued it,
// held right after the queue's lock was released, has nothing left to do for it. (Waking the drain after that point
// would leave the write waiting for that thread, and touch the store after its caller may have been answered.)
TEST(SqliteCheckpointCommitQueue, AWriteQueuedWhileTheDrainWaitsIsTakenWithNothingMoreFromTheThreadThatQueuedIt) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-wake-");
    AsyncCallers                      callers(2);
    auto                              store  = open_queued_store(dir.file("wake.sqlite"));
    const auto                        parent = make_checkpoint("t-wake", 0, 1);
    store->save(parent);

    Events                     drain_waits;
    Events                     enqueued;
    Events                     held;
    std::atomic<bool>          hold_next{false};
    std::atomic<bool>          answered_while_held{false};
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.waiting  = [&] { drain_waits.note(); };
    hooks.visible  = [&] {
        if (!hold_next.exchange(false)) return;
        held.note();
        answered_while_held = callers.wait_finished(2);
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    // A first write starts the drain; once it is answered the drain finds the queue empty and waits. Its queuing
    // thread may still be on its way out of the store after the answer: the hold is armed once it has returned.
    callers.start(pending_write_call(store, "t-wake", parent.id, make_write("first", 1)));
    ASSERT_TRUE(callers.wait_finished(1));
    ASSERT_TRUE(enqueued.wait_for(1));
    ASSERT_TRUE(drain_waits.wait_for(1));

    hold_next = true;
    callers.start(pending_write_call(store, "t-wake", parent.id, make_write("second", 2)));
    ASSERT_TRUE(held.wait_for(1));
    ASSERT_TRUE(callers.wait_finished(2)) << "the write was not answered while its queuing thread was held";
    ASSERT_TRUE(enqueued.wait_for(2));  // the held thread has returned, so its record is complete
    EXPECT_TRUE(answered_while_held.load())
        << "the write waited for the thread that queued it to wake the drain after the write was in the queue";
    EXPECT_FALSE(callers.outcome(1).error);
    EXPECT_EQ(store->get_writes("t-wake", parent.id).size(), 2u);
}

// A caller may destroy the store as soon as its write was answered, which can happen on another thread of its
// executor while the thread that queued the write has not yet returned from the store: that thread then touches
// nothing of the store. Here the drain is held idle, so it takes the write without being woken; the queuing thread
// is held right after the queue's lock was released until the caller, resumed on the other thread, destroyed the
// store with the last reference. Store code run by that thread afterwards shows as a call of the start hook.
TEST(SqliteCheckpointCommitQueue, TheLastCallerMayDestroyTheStoreBeforeTheThreadThatQueuedItsWriteReturns) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-early-destroy-");
    const std::string                 path = dir.file("early-destroy.sqlite");
    AsyncCallers                      callers(2);
    auto                              store  = open_queued_store(path);
    const auto                        parent = make_checkpoint("t-early-destroy", 0, 1);
    store->save(parent);

    std::atomic<bool>            hold_next_idle{true};
    Events                       drain_idle;
    Gate                         drain_release;
    std::atomic<bool>            hold_next_visible{false};
    std::atomic<std::thread::id> queuing_thread{};
    std::atomic<bool>            queuing_thread_released{false};
    Events                       held;
    Gate                         queuing_release;
    std::atomic<std::size_t>     store_code_after_release{0};
    Events                       destroyed;
    Events                       enqueued;
    SqliteCommitQueueTestHooks   hooks;
    hooks.enqueued = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.idle     = [&] {
        if (!hold_next_idle.exchange(false)) return;
        drain_idle.note();
        drain_release.wait();
    };
    hooks.visible = [&] {
        if (!hold_next_visible.exchange(false)) return;
        queuing_thread = std::this_thread::get_id();
        held.note();
        queuing_release.wait();
        queuing_thread_released = true;
    };
    hooks.start = [&] {
        if (queuing_thread_released.load() && std::this_thread::get_id() == queuing_thread.load()) {
            store_code_after_release.fetch_add(1);
        }
    };
    hooks.closing = [&] { destroyed.note(); };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    // A first write starts the drain, which is then held idle: it will take the next write without being woken.
    // The hold of a queuing thread is armed once the first write's has returned from the store. The first call
    // reaches the store through a raw pointer, so that only the second call's frame shares the store with the test.
    SqliteCheckpointStore* const raw = store.get();
    callers.start([raw, parent_id = parent.id]() -> asio::awaitable<void> {
        const auto write = make_write("first", 1);
        co_await raw->put_writes_async("t-early-destroy", parent_id, write);
    });
    ASSERT_TRUE(callers.wait_finished(1));
    ASSERT_TRUE(enqueued.wait_for(1));
    ASSERT_TRUE(drain_idle.wait_for(1));

    hold_next_visible = true;
    callers.start(pending_write_call(store, "t-early-destroy", parent.id, make_write("second", 2)));
    ASSERT_TRUE(held.wait_for(1));
    store.reset();  // the second call's frame now holds the only reference
    drain_release.open();
    ASSERT_TRUE(callers.wait_finished(2));
    ASSERT_TRUE(destroyed.wait_for(1)) << "the caller did not destroy the store while the queuing thread was held";
    queuing_release.open();
    ASSERT_TRUE(enqueued.wait_for(2)) << "the queuing thread did not return from the store";
    EXPECT_EQ(store_code_after_release.load(), 0u)
        << "the thread that queued the write ran store code after the store was destroyed";
    EXPECT_FALSE(callers.outcome(1).error);
    EXPECT_FALSE(drain_release.timed_out());
    EXPECT_FALSE(queuing_release.timed_out());
    callers.join();  // the destructor ran on a caller's thread: it has returned once that thread has ended
    SqliteCheckpointStore reopened(path);
    EXPECT_EQ(reopened.get_writes("t-early-destroy", parent.id).size(), 2u);
}

// Memory exhausted says nothing about one write, wherever it happens: a WriteGuard that runs out of memory fails
// the whole batch, as an exhausted body does, instead of refusing only its own write.
TEST(SqliteCheckpointCommitQueue, MemoryExhaustedInTheWriteGuardFailsTheWholeBatch) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-guard-oom-");
    AsyncCallers      callers;
    const std::string exhausted_thread = "t-guard-oom";
    auto              store            = open_queued_store(
        dir.file("guard-oom.sqlite"), [&](sqlite3*, const std::string& thread_id) {
            if (thread_id == exhausted_thread) throw std::bad_alloc();
        });
    const auto exhausted = make_checkpoint(exhausted_thread, 0, 1);
    const auto kept      = make_checkpoint("t-guard-oom-kept", 0, 2);
    store->save(kept);

    Events                     enqueued;
    Gate                       first_batch;
    std::atomic<std::size_t>   batches{0};
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) first_batch.wait();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    const auto before = commits(*store);
    callers.start(pending_write_call(store, "t-guard-oom-kept", kept.id, make_write("before", 1)));
    ASSERT_TRUE(enqueued.wait_for(1));
    callers.start(pending_write_call(store, exhausted_thread, exhausted.id, make_write("x", 2)));
    ASSERT_TRUE(enqueued.wait_for(2));
    callers.start(pending_write_call(store, "t-guard-oom-kept", kept.id, make_write("after", 3)));
    ASSERT_TRUE(enqueued.wait_for(3));
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(3));

    for (std::size_t i = 0; i < 3; ++i) EXPECT_TRUE(failed_with<std::bad_alloc>(callers.outcome(i))) << i;
    EXPECT_EQ(batches.load(), 1u);
    EXPECT_EQ(commits(*store) - before, 0u);
    EXPECT_TRUE(store->get_writes("t-guard-oom-kept", kept.id).empty());
    EXPECT_TRUE(store->get_writes(exhausted_thread, exhausted.id).empty());

    // The queue goes on.
    callers.start(pending_write_call(store, "t-guard-oom-kept", kept.id, make_write("later", 4)));
    ASSERT_TRUE(callers.wait_finished(4));
    EXPECT_FALSE(callers.outcome(3).error);
    EXPECT_EQ(store->get_writes("t-guard-oom-kept", kept.id).size(), 1u);
}

// Writers that do not wait for one another: every write is stored, each writer's in the order it issued them, in
// no more transactions than writes.
//   - Writers that each wait for their write before the next (as the branches of a step do): the sizes of the
//     batches the queue formed are printed (they depend on timing). A writer has one write in flight at a time,
//     so the queue cannot change the order of its writes here.
//   - Writers that each queue all their writes in order without waiting for them (each on its own strand, so its
//     writes reach the queue in the order it issued them), while the drain holds its first batch until every write
//     is queued: each batch then holds several writes of one writer, and their order is the queue's to keep.
TEST(SqliteCheckpointCommitQueue, WritersThatDoNotWaitForEachOtherAreAllStoredInTheirOwnOrder) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-free-");
    constexpr std::size_t             kWriters    = 16;
    constexpr std::size_t             kWritesEach = 16;
    constexpr std::size_t             kWrites     = kWriters * kWritesEach;
    for (const bool each_waits_for_its_write : {true, false}) {
        SCOPED_TRACE(each_waits_for_its_write ? "each writer waits for its write" : "each writer queues all of its writes");
        AsyncCallers callers(4);
        auto         store  = open_queued_store(dir.file(each_waits_for_its_write ? "free-wait.sqlite" : "free-queue.sqlite"));
        const auto   parent = make_checkpoint("t-free", 0, 1);
        store->save(parent);

        std::mutex                         sizes_mutex;
        std::map<std::size_t, std::size_t> batch_sizes;
        Events                             enqueued;
        std::atomic<std::size_t>           batches_begun{0};
        SqliteCommitQueueTestHooks         hooks;
        hooks.enqueued      = [&](SqliteQueuedWriteKind) { enqueued.note(); };
        hooks.before_commit = [&](const std::vector<SqliteQueuedWriteKind>& kinds) {
            std::lock_guard lock(sizes_mutex);
            ++batch_sizes[kinds.size()];
        };
        if (!each_waits_for_its_write) {
            hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
                if (batches_begun.fetch_add(1) == 0) (void)enqueued.wait_for(kWrites);
            };
        }
        StoreTestAccess::set_commit_queue_hooks(*store, hooks);
        const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

        const auto before = commits(*store);
        for (std::size_t w = 0; w < kWriters; ++w) {
            if (each_waits_for_its_write) {
                callers.start([store, parent_id = parent.id, w]() -> asio::awaitable<void> {
                    for (std::size_t i = 0; i < kWritesEach; ++i) {
                        const auto write = make_write("w" + std::to_string(w) + "-" + std::to_string(i),
                                                      static_cast<int>(w * kWritesEach + i));
                        co_await store->put_writes_async("t-free", parent_id, write);
                    }
                });
                continue;
            }
            const auto writer = callers.strand();
            for (std::size_t i = 0; i < kWritesEach; ++i) {
                callers.start_on(writer, [store, parent_id = parent.id, w, i]() -> asio::awaitable<void> {
                    const auto write = make_write("w" + std::to_string(w) + "-" + std::to_string(i),
                                                  static_cast<int>(w * kWritesEach + i));
                    co_await store->put_writes_async("t-free", parent_id, write);
                });
            }
        }
        const std::size_t calls = each_waits_for_its_write ? kWriters : kWrites;
        ASSERT_TRUE(callers.wait_finished(calls));
        for (std::size_t c = 0; c < calls; ++c) EXPECT_FALSE(callers.outcome(c).error) << c;

        const auto rows = store->get_writes("t-free", parent.id);
        ASSERT_EQ(rows.size(), kWrites);
        std::vector<int> next_value(kWriters, 0);
        for (const auto& row : rows) {
            const auto value  = write_value(row);
            const auto writer = static_cast<std::size_t>(value) / kWritesEach;
            ASSERT_LT(writer, kWriters);
            EXPECT_EQ(value, static_cast<int>(writer * kWritesEach) + next_value[writer]) << "writer " << writer;
            ++next_value[writer];
        }

        std::size_t batches = 0;
        std::size_t members = 0;
        std::size_t largest = 0;
        std::string printed;
        {
            std::lock_guard lock(sizes_mutex);
            for (const auto& [size, count] : batch_sizes) {
                batches += count;
                members += size * count;
                largest = std::max(largest, size);
                printed += " " + std::to_string(size) + "x" + std::to_string(count);
            }
        }
        EXPECT_EQ(members, kWrites);
        EXPECT_EQ(commits(*store) - before, batches);
        if (each_waits_for_its_write) {
            std::printf("[ batch sizes ] %zu writes of %zu writers in %zu transactions (size x count):%s\n",
                        members, kWriters, batches, printed.c_str());
        } else {
            // The first batch took as many writes as the cap allows, so several of one writer.
            EXPECT_EQ(largest, roomy_caps().max_batch_members);
        }
    }
}

namespace {
// A step commit's checkpoint that carries an in-memory native object (the store does not keep one, so the batch
// refuses the step commit as its own), whose release runs `on_release` on the thread that releases it.
Checkpoint checkpoint_carrying(const std::string& thread_id, const std::string& parent_id,
                               std::function<void()> on_release) {
    auto checkpoint = make_checkpoint(thread_id, 1, 2, parent_id);
    checkpoint.native_subgraph_writes = std::shared_ptr<const std::vector<ChannelWrite>>(
        new std::vector<ChannelWrite>(), [on_release = std::move(on_release)](const std::vector<ChannelWrite>* writes) {
            delete writes;
            on_release();
        });
    return checkpoint;
}

// A call that hands its checkpoint over to the store, so that the queued write holds the only reference to what
// the checkpoint carries.
std::function<asio::awaitable<void>()> handing_over_step_commit(SqliteCheckpointStore* store, Checkpoint checkpoint) {
    return [store, checkpoint = std::move(checkpoint)]() mutable -> asio::awaitable<void> {
        const auto parent = checkpoint.parent_id;
        co_await store->commit_step_async(std::move(checkpoint), {}, parent);
    };
}
}  // namespace

// What a queued write carries (here a checkpoint's native object) is released on its caller's side once the
// caller was answered, never on the drain's thread.
TEST(SqliteCheckpointCommitQueue, WhatAQueuedWriteCarriesIsReleasedOnItsCallersSideNotOnTheDrains) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-carried-");
    AsyncCallers                      callers;
    auto                              store  = open_queued_store(dir.file("carried.sqlite"));
    const auto                        parent = make_checkpoint("t-carried", 0, 1);
    store->save(parent);

    std::atomic<std::thread::id> drain_thread{};
    std::atomic<std::thread::id> released_on{};
    Events                       released;
    SqliteCommitQueueTestHooks   hooks;
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) { drain_thread = std::this_thread::get_id(); };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    callers.start(handing_over_step_commit(store.get(), checkpoint_carrying("t-carried", parent.id, [&] {
        released_on = std::this_thread::get_id();
        released.note();
    })));
    ASSERT_TRUE(callers.wait_finished(1));
    ASSERT_TRUE(released.wait_for(1));
    EXPECT_TRUE(failed_with<std::invalid_argument>(callers.outcome(0)));
    EXPECT_NE(drain_thread.load(), std::thread::id{});
    EXPECT_NE(released_on.load(), drain_thread.load()) << "the write's contents were released on the drain's thread";
    EXPECT_NE(released_on.load(), std::this_thread::get_id());
}

// The same when what the write carries holds the last reference to the store: the store is destroyed on the
// caller's side, and its destructor waits for the drain from there.
TEST(SqliteCheckpointCommitQueue, AQueuedWriteThatCarriesTheLastReferenceToTheStoreLetsItGoOnItsCallersSide) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-carried-last-");
    AsyncCallers                      callers;
    auto                              store  = open_queued_store(dir.file("carried-last.sqlite"));
    const auto                        parent = make_checkpoint("t-carried-last", 0, 1);
    store->save(parent);

    std::atomic<std::thread::id>           drain_thread{};
    std::atomic<std::thread::id>           destroying_thread{};
    Events                                 enqueued;
    Events                                 destroyed;
    Gate                                   first_batch;
    std::shared_ptr<SqliteCheckpointStore> carried_reference;
    SqliteCommitQueueTestHooks             hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        drain_thread = std::this_thread::get_id();
        first_batch.wait();
    };
    hooks.closing = [&] {
        destroying_thread = std::this_thread::get_id();
        destroyed.note();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    callers.start(handing_over_step_commit(store.get(), checkpoint_carrying("t-carried-last", parent.id, [&] {
        carried_reference.reset();
    })));
    ASSERT_TRUE(enqueued.wait_for(1));
    carried_reference = std::move(store);  // what the queued write carries now holds the only reference
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(1));
    ASSERT_TRUE(destroyed.wait_for(1));
    EXPECT_TRUE(failed_with<std::invalid_argument>(callers.outcome(0)));
    EXPECT_NE(destroying_thread.load(), std::thread::id{});
    EXPECT_NE(destroying_thread.load(), drain_thread.load()) << "the store was destroyed on the drain's thread";
}

// A write answered by a failed start of the drain is released on its caller's side too, and not while the queue's
// lock is held: the release here waits until the test thread has looked at that lock.
TEST(SqliteCheckpointCommitQueue, AWriteAnsweredByAFailedStartIsReleasedOutsideTheQueuesLock) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-carried-start-");
    AsyncCallers                      callers;
    auto                              store  = open_queued_store(dir.file("carried-start.sqlite"));
    const auto                        parent = make_checkpoint("t-carried-start", 0, 1);
    store->save(parent);

    std::atomic<bool>          fail_start{true};
    Events                     releasing;
    Gate                       looked;
    SqliteCommitQueueTestHooks hooks;
    hooks.start = [&] {
        if (fail_start.exchange(false)) throw DrainFault("the drain cannot start");
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    callers.start(handing_over_step_commit(store.get(), checkpoint_carrying("t-carried-start", parent.id, [&] {
        releasing.note();
        looked.wait();
    })));
    ASSERT_TRUE(releasing.wait_for(1));
    const bool lock_was_free = StoreTestAccess::commit_queue_lock_is_free(*store);
    looked.open();
    ASSERT_TRUE(callers.wait_finished(1));
    EXPECT_TRUE(failed_with<DrainFault>(callers.outcome(0)));
    EXPECT_TRUE(lock_was_free) << "the write's contents were released while the queue's lock was held";
}

// A write that reaches the queue after the store's destructor began is answered with the closed error and starts
// no drain (the destructor has already taken the drain's thread to wait for it).
TEST(SqliteCheckpointCommitQueue, AWriteThatArrivesWhileTheStoreClosesIsAnsweredClosedAndStartsNothing) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-late-close-");
    const std::string                 path = dir.file("late-close.sqlite");
    AsyncCallers                      callers;
    auto                              store  = open_queued_store(path);
    const auto                        parent = make_checkpoint("t-late-close", 0, 1);
    store->save(parent);

    // A first write starts the drain, which then waits for the next. Every call reaches the store through a raw
    // pointer, so that the test holds the only reference and the destructor runs on the test thread.
    SqliteCheckpointStore* const raw = store.get();
    callers.start([raw, parent_id = parent.id]() -> asio::awaitable<void> {
        const auto write = make_write("first", 1);
        co_await raw->put_writes_async("t-late-close", parent_id, write);
    });
    ASSERT_TRUE(callers.wait_finished(1));

    std::atomic<bool>          closing_began{false};
    std::atomic<std::size_t>   starts_while_closing{0};
    std::atomic<bool>          late_answered{false};
    SqliteCommitQueueTestHooks hooks;
    hooks.start = [&] {
        if (closing_began.load()) starts_while_closing.fetch_add(1);
    };
    hooks.closing = [&] {
        closing_began = true;
        callers.start([raw, parent_id = parent.id]() -> asio::awaitable<void> {
            const auto write = make_write("late", 2);
            co_await raw->put_writes_async("t-late-close", parent_id, write);
        });
        late_answered = callers.wait_finished(2);
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    store.reset();  // the only reference: the destructor, and its closing hook, run here and have returned
    EXPECT_TRUE(late_answered.load());
    EXPECT_TRUE(failed_with<SqliteCheckpointStoreClosed>(callers.outcome(1)));
    EXPECT_EQ(starts_while_closing.load(), 0u) << "a write that arrived during the close started a drain";
    SqliteCheckpointStore reopened(path);
    EXPECT_EQ(reopened.get_writes("t-late-close", parent.id).size(), 1u);
}

// The write that finds no drain in flight wakes the drain while it still holds the queue's lock (the test thread
// looks at the lock from the wake's seam): nothing of the wake-up is left for after the unlock.
TEST(SqliteCheckpointCommitQueue, AWriteThatStartsTheDrainWakesItBeforeReleasingTheQueuesLock) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-woken-");
    AsyncCallers                      callers;
    auto                              store  = open_queued_store(dir.file("woken.sqlite"));
    const auto                        parent = make_checkpoint("t-woken", 0, 1);
    store->save(parent);

    std::atomic<bool>          armed{false};
    Events                     enqueued;
    Events                     drain_waits;
    Events                     woke;
    Gate                       looked;
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.waiting  = [&] { drain_waits.note(); };
    hooks.woken    = [&] {
        if (!armed.exchange(false)) return;
        woke.note();
        looked.wait();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    // A first write starts the drain; once it is answered, its queuing thread has returned and the drain waits.
    callers.start(pending_write_call(store, "t-woken", parent.id, make_write("first", 1)));
    ASSERT_TRUE(callers.wait_finished(1));
    ASSERT_TRUE(enqueued.wait_for(1));
    ASSERT_TRUE(drain_waits.wait_for(1));

    armed = true;
    callers.start(pending_write_call(store, "t-woken", parent.id, make_write("second", 2)));
    ASSERT_TRUE(woke.wait_for(1));
    const bool lock_was_free = StoreTestAccess::commit_queue_lock_is_free(*store);
    looked.open();
    ASSERT_TRUE(callers.wait_finished(2));
    EXPECT_FALSE(lock_was_free) << "the drain was woken after the queue's lock was released";
    EXPECT_EQ(store->get_writes("t-woken", parent.id).size(), 2u);
}

// After it released the queue's lock, the thread that queued a write neither takes that lock again nor reads the
// store's hooks: held right after the unlock, it is released while the test holds the queue's lock and has replaced
// the store's hooks, and it still returns at once, through the hooks it copied under the lock.
TEST(SqliteCheckpointCommitQueue, AfterReleasingTheQueuesLockTheQueuingThreadNeitherTakesItAgainNorReadsTheStoresHooks) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-copies-");
    AsyncCallers                      callers;
    auto                              store  = open_queued_store(dir.file("copies.sqlite"));
    const auto                        parent = make_checkpoint("t-copies", 0, 1);
    store->save(parent);

    std::atomic<bool>          hold_next{true};
    Events                     held;
    Gate                       release;
    Events                     copied_hook_ran;
    std::atomic<std::size_t>   replaced_hook_ran{0};
    SqliteCommitQueueTestHooks copied;
    copied.enqueued = [&](SqliteQueuedWriteKind) { copied_hook_ran.note(); };
    copied.visible  = [&] {
        if (!hold_next.exchange(false)) return;
        held.note();
        release.wait();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, copied);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    callers.start(pending_write_call(store, "t-copies", parent.id, make_write("a", 1)));
    ASSERT_TRUE(held.wait_for(1));
    SqliteCommitQueueTestHooks replaced;
    replaced.enqueued = [&](SqliteQueuedWriteKind) { replaced_hook_ran.fetch_add(1); };
    StoreTestAccess::set_commit_queue_hooks(*store, replaced);
    bool returned_while_the_lock_was_held = false;
    {
        const auto lock = StoreTestAccess::hold_commit_queue_lock(*store);
        release.open();
        returned_while_the_lock_was_held = copied_hook_ran.wait_for(1);
    }
    ASSERT_TRUE(callers.wait_finished(1));
    EXPECT_TRUE(returned_while_the_lock_was_held) << "the queuing thread took the queue's lock again";
    EXPECT_EQ(replaced_hook_ran.load(), 0u) << "the queuing thread read the store's hooks after the unlock";
    EXPECT_FALSE(callers.outcome(0).error);
    EXPECT_EQ(store->get_writes("t-copies", parent.id).size(), 1u);
}

// Two step commits of one batch store different values at one (thread, channel, version): the second
// sees the first's value at the base address (one transaction) and keeps its own beside it. A member
// whose own check refuses it after it stored a second value is rolled back to its savepoint, second
// value included; the members around it are kept.
namespace {

Checkpoint checkpoint_with_x(const std::string& thread_id, const std::string& id, const std::string& parent_id,
                             json x, json y = json("y")) {
    Checkpoint cp;
    cp.id              = id;
    cp.thread_id       = thread_id;
    cp.parent_id       = parent_id;
    cp.current_node    = "n";
    cp.next_nodes      = {"__end__"};
    cp.interrupt_phase = CheckpointPhase::Completed;
    cp.step            = 1;
    cp.timestamp       = 1;
    cp.channel_values  = json{{"channels", json{{"x", json{{"value", std::move(x)}, {"version", 7}}},
                                                {"y", json{{"value", std::move(y)}, {"version", 8}}}}},
                              {"global_version", 8}};
    return cp;
}

// Runs one statement on the database file through a connection of its own.
void exec_sql(const std::string& path, const char* sql) {
    sqlite3* db = nullptr;
    if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) throw std::runtime_error("open failed");
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, nullptr);
    sqlite3_close(db);
    if (rc != SQLITE_OK) throw std::runtime_error("statement failed");
}

std::uint64_t second_values(const std::string& path) {
    sqlite3* db = nullptr;
    if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) throw std::runtime_error("open failed");
    sqlite3_stmt* q = nullptr;
    sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM neograph_checkpoint_blob_variants", -1, &q, nullptr);
    const bool row = sqlite3_step(q) == SQLITE_ROW;
    const auto n   = row ? static_cast<std::uint64_t>(sqlite3_column_int64(q, 0)) : ~std::uint64_t{0};
    sqlite3_finalize(q);
    sqlite3_close(db);
    return n;
}

}  // namespace

TEST(SqliteCheckpointCommitQueue, TwoMembersOfOneBatchThatStoreDifferentValuesAtOneVersionReadBackTheirOwn) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-variants-");
    AsyncCallers callers;
    const auto   path  = dir.file("variants.sqlite");
    auto         store = open_queued_store(path);
    store->save(checkpoint_with_x("t", "root", "", json("root")));
    const auto first  = checkpoint_with_x("t", "first", "root", json("from first"));
    const auto second = checkpoint_with_x("t", "second", "root", json("from second"));

    Events                     enqueued;
    Gate                       first_batch;
    std::atomic<std::size_t>   batches{0};
    std::vector<SqliteQueuedWriteKind> committed_kinds;
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) first_batch.wait();
    };
    hooks.before_commit = [&](const std::vector<SqliteQueuedWriteKind>& kinds) { committed_kinds = kinds; };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    callers.start(step_commit_call(store, first));
    ASSERT_TRUE(enqueued.wait_for(1));
    callers.start(step_commit_call(store, second));
    ASSERT_TRUE(enqueued.wait_for(2));
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(2));
    EXPECT_FALSE(callers.outcome(0).error);
    EXPECT_FALSE(callers.outcome(1).error);
    EXPECT_EQ(committed_kinds.size(), 2u) << "both step commits rode one batch";
    EXPECT_EQ(store->load_by_id("root")->channel_values["channels"]["x"]["value"], json("root"));
    EXPECT_EQ(store->load_by_id("first")->channel_values["channels"]["x"]["value"], json("from first"));
    EXPECT_EQ(store->load_by_id("second")->channel_values["channels"]["x"]["value"], json("from second"));
    EXPECT_EQ(second_values(path), 2u);
}

TEST(SqliteCheckpointCommitQueue, AMemberRolledBackAfterItStoredASecondValueLeavesNoneBehind) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-variant-rollback-");
    AsyncCallers callers;
    const auto   path  = dir.file("rollback.sqlite");
    auto         store = open_queued_store(path);
    store->save(checkpoint_with_x("t", "root", "", json("root")));
    // x collides first and gets a second value; y then collides with a stored text that is not JSON (written
    // through a connection of the test's own), a damaged row, so the member is refused with the store's typed
    // error inside its savepoint. The kept member has y at another version.
    exec_sql(path, "UPDATE neograph_checkpoint_blobs SET blob_data = 'not JSON' WHERE channel = 'y'");
    const auto refused = checkpoint_with_x("t", "refused", "root", json("from refused"), json("from refused"));
    auto       kept    = checkpoint_with_x("t", "kept", "root", json("from kept"));
    kept.channel_values = json{{"channels", json{{"x", json{{"value", "from kept"}, {"version", 7}}},
                                                 {"y", json{{"value", "y"}, {"version", 9}}}}},
                               {"global_version", 9}};

    Events                     enqueued;
    Gate                       first_batch;
    std::atomic<std::size_t>   batches{0};
    std::vector<SqliteQueuedWriteKind> committed_kinds;
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) first_batch.wait();
    };
    hooks.before_commit = [&](const std::vector<SqliteQueuedWriteKind>& kinds) { committed_kinds = kinds; };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    callers.start(step_commit_call(store, refused));
    ASSERT_TRUE(enqueued.wait_for(1));
    callers.start(step_commit_call(store, kept));
    ASSERT_TRUE(enqueued.wait_for(2));
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(2));
    EXPECT_TRUE(failed_with<CheckpointStoredValueDamaged>(callers.outcome(0)))
        << "the member whose stored value cannot be read is refused";
    EXPECT_FALSE(callers.outcome(1).error);
    EXPECT_EQ(committed_kinds.size(), 2u) << "both members were in the batch that committed";
    EXPECT_FALSE(store->load_by_id("refused"));
    EXPECT_EQ(store->load_by_id("kept")->channel_values["channels"]["x"]["value"], json("from kept"));
    EXPECT_EQ(second_values(path), 1u) << "only the kept member's second value of x is stored";
}

// ---------------------------------------------------------------------------------------------------------------------
// A caller whose execution context ends while its write is queued.
// ---------------------------------------------------------------------------------------------------------------------

namespace {
struct NoteWhenDestroyed {
    Events& events;
    ~NoteWhenDestroyed() { events.note(); }
};

// A caller's coroutine that hands a step commit over to the store and notes when its frame ends.
asio::awaitable<int> hand_over_step_commit_once(SqliteCheckpointStore* store, Checkpoint checkpoint,
                                                Events& frame_ended) {
    const NoteWhenDestroyed note{frame_ended};
    const auto              parent = checkpoint.parent_id;
    co_await store->commit_step_async(std::move(checkpoint), {}, parent);
    co_return 0;
}

asio::awaitable<int> put_write_once(SqliteCheckpointStore* store, std::string thread_id, std::string parent_id,
                                    PendingWrite write, Events& frame_ended) {
    const NoteWhenDestroyed note{frame_ended};
    co_await store->put_writes_async(thread_id, parent_id, write);
    co_return 0;
}

// The drain's first batch waits here until the test opens it; later batches do not.
struct HeldFirstBatch {
    Events            reached;
    Gate              gate;
    std::atomic<bool> first{true};
    void              operator()() {
        if (!first.exchange(false)) return;
        reached.note();
        gate.wait();
    }
};
}  // namespace

// Callers on a HostLoop whose loop is destroyed while their writes are queued: the loop destroys the callers' frames
// on the host's thread. The writes were queued, so they are still made (the pending write is stored; the step commit,
// which carries an object the store does not keep, is refused as before) and their answers are dropped. What they
// carry is released off the drain's thread: by the thread of the next write that reaches the queue, or, when none
// comes, by the thread that destroys the store.
void check_writes_whose_host_loop_is_destroyed_while_they_are_queued(bool next_write_releases_them) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-loop-gone-");
    AsyncCallers                      callers;
    auto                              store  = open_queued_store(dir.file("loop-gone.sqlite"));
    const auto                        parent = make_checkpoint("t-loop-gone", 0, 1);
    store->save(parent);

    std::atomic<std::thread::id> drain_thread{};
    std::atomic<std::thread::id> next_write_thread{};
    std::atomic<std::thread::id> released_on{};
    HeldFirstBatch               held;
    Events                       visible;
    Events                       enqueued;
    Events                       idle;
    Events                       frame_ended;
    Events                       released;
    SqliteCommitQueueTestHooks   hooks;
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        drain_thread = std::this_thread::get_id();
        held();
    };
    // The third write's queuing thread: it releases what the queue kept after this seam and before `enqueued`.
    hooks.visible = [&] {
        if (visible.count() == 2) next_write_thread = std::this_thread::get_id();
        visible.note();
    };
    hooks.enqueued = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.idle     = [&] { idle.note(); };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    auto                 host = std::make_shared<neograph::host_test::ManualExecutor>();
    const HookThreadsEnd hook_threads_end(callers, [&] {
        held.gate.open();
        store.reset();
    });

    auto carrying = checkpoint_carrying("t-loop-gone", parent.id, [&] {
        released_on = std::this_thread::get_id();
        released.note();
    });
    const auto carrying_id = carrying.id;
    {
        async::HostLoop loop(host);
        loop.spawn(hand_over_step_commit_once(store.get(), std::move(carrying), frame_ended),
                   [](std::exception_ptr, int) {});
        loop.spawn(put_write_once(store.get(), "t-loop-gone", parent.id, make_write("a", 1), frame_ended),
                   [](std::exception_ptr, int) {});
        ASSERT_TRUE(host->run_until([&] { return visible.count() >= 2; })) << "the writes were not queued";
        ASSERT_TRUE(held.reached.wait_for(1));
    }
    // The loop destroyed the callers' frames (on this thread, the host's).
    ASSERT_TRUE(host->run_until([&] { return frame_ended.count() >= 2; })) << "the callers' frames were not destroyed";
    EXPECT_EQ(released.count(), 0u) << "what a queued write carries was released before it was made";
    held.gate.open();
    ASSERT_TRUE(idle.wait_for(1));
    EXPECT_EQ(store->get_writes("t-loop-gone", parent.id).size(), 1u) << "the queued pending write was not made";
    EXPECT_FALSE(store->load_by_id(carrying_id)) << "the step commit carrying a native object was stored";
    EXPECT_NE(drain_thread.load(), std::thread::id{});
    if (next_write_releases_them) {
        EXPECT_EQ(released.count(), 0u) << "released before the next write";
        callers.start(pending_write_call(store, "t-loop-gone", parent.id, make_write("b", 2)));
        ASSERT_TRUE(callers.wait_finished(1));
        ASSERT_TRUE(enqueued.wait_for(3)) << "the next write's queuing did not end";
        EXPECT_FALSE(callers.outcome(0).error);
        EXPECT_EQ(released_on.load(), next_write_thread.load())
            << "the next write's thread did not release what the queue kept";
    } else {
        store.reset();  // the store's destruction ends the drain and releases what it kept
        EXPECT_EQ(released_on.load(), std::this_thread::get_id())
            << "the store's destruction did not release what the queue kept";
    }
    EXPECT_EQ(released.count(), 1u) << "what the write carried was never released";
    EXPECT_NE(released_on.load(), drain_thread.load())
        << "what the write of a destroyed frame carried was released on the drain's thread";
    EXPECT_FALSE(held.gate.timed_out());
}

TEST(SqliteCheckpointCommitQueue, WritesWhoseHostLoopIsDestroyedWhileTheyAreQueuedAreMadeAndReleasedOffTheDrain) {
    check_writes_whose_host_loop_is_destroyed_while_they_are_queued(false);
}

TEST(SqliteCheckpointCommitQueue, WritesWhoseHostLoopIsDestroyedWhileTheyAreQueuedAreReleasedByTheNextWritesThread) {
    check_writes_whose_host_loop_is_destroyed_while_they_are_queued(true);
}

// A caller on a HostLoop whose loop is destroyed while the drain answers its write: the drain has marked it answered
// and not yet let go of it when the loop destroys the caller's frame on the host's thread. What the write carries is
// released there, never by the drain.
TEST(SqliteCheckpointCommitQueue, AWriteWhoseHostLoopIsDestroyedWhileItIsAnsweredIsReleasedOnTheHostsThread) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-loop-gone-answered-");
    AsyncCallers                      callers;
    auto                              store  = open_queued_store(dir.file("loop-gone-answered.sqlite"));
    const auto                        parent = make_checkpoint("t-loop-gone-answered", 0, 1);
    store->save(parent);

    std::atomic<std::thread::id> drain_thread{};
    std::atomic<std::thread::id> released_on{};
    std::atomic<bool>            hold_answer{true};
    Events                       visible;
    Events                       answering;
    Gate                         answer_release;
    Events                       idle;
    Events                       frame_ended;
    Events                       released;
    SqliteCommitQueueTestHooks   hooks;
    hooks.before_batch  = [&](const std::vector<SqliteQueuedWriteKind>&) { drain_thread = std::this_thread::get_id(); };
    hooks.visible       = [&] { visible.note(); };
    hooks.answer_marked = [&] {
        if (std::this_thread::get_id() != drain_thread.load() || !hold_answer.exchange(false)) return;
        answering.note();
        answer_release.wait();
    };
    hooks.idle = [&] { idle.note(); };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    auto                 host = std::make_shared<neograph::host_test::ManualExecutor>();
    const HookThreadsEnd hook_threads_end(callers, [&] {
        answer_release.open();
        store.reset();
    });

    std::optional<async::HostLoop> loop;
    loop.emplace(host);
    loop->spawn(hand_over_step_commit_once(store.get(),
                                           checkpoint_carrying("t-loop-gone-answered", parent.id,
                                                               [&] {
                                                                   released_on = std::this_thread::get_id();
                                                                   released.note();
                                                               }),
                                           frame_ended),
                [](std::exception_ptr, int) {});
    ASSERT_TRUE(host->run_until([&] { return visible.count() >= 1; })) << "the write was not queued";
    ASSERT_TRUE(answering.wait_for(1)) << "the drain did not answer the write";
    // The loop takes the caller's continuation, which the drain has not handed over yet, and destroys the frame.
    loop.reset();
    ASSERT_TRUE(host->run_until([&] { return frame_ended.count() >= 1; })) << "the caller's frame was not destroyed";
    answer_release.open();
    ASSERT_TRUE(idle.wait_for(1));
    ASSERT_TRUE(released.wait_for(1)) << "what the write carried was never released";
    EXPECT_NE(released_on.load(), drain_thread.load())
        << "what the write of a frame destroyed during its answer carried was released on the drain's thread";
    EXPECT_EQ(released_on.load(), std::this_thread::get_id())
        << "the frame's end did not release what the write carried on the host's thread";
    EXPECT_FALSE(answer_release.timed_out());
}

// A caller that is not on a HostLoop: its io_context is stopped while its write is queued (its frame keeps work on
// the context, which must outlive the call) and destroyed after the answer was posted. The posted answer is destroyed
// with the context, and with it the caller's frame and what its write carried, on the thread that destroys it.
TEST(SqliteCheckpointCommitQueue, AWriteWhoseContextIsStoppedWhileItIsQueuedIsReleasedWhereTheContextGoes) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-context-stopped-");
    AsyncCallers                      callers;
    auto                              store  = open_queued_store(dir.file("context-stopped.sqlite"));
    const auto                        parent = make_checkpoint("t-context-stopped", 0, 1);
    store->save(parent);

    std::atomic<std::thread::id> released_on{};
    HeldFirstBatch               held;
    Events                       visible;
    Events                       idle;
    Events                       frame_ended;
    Events                       released;
    SqliteCommitQueueTestHooks   hooks;
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) { held(); };
    hooks.visible      = [&] { visible.note(); };
    hooks.idle         = [&] { idle.note(); };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] {
        held.gate.open();
        store.reset();
    });

    bool queued   = false;
    bool answered = false;
    {
        asio::io_context io;
        asio::co_spawn(io,
                       hand_over_step_commit_once(store.get(),
                                                  checkpoint_carrying("t-context-stopped", parent.id,
                                                                      [&] {
                                                                          released_on = std::this_thread::get_id();
                                                                          released.note();
                                                                      }),
                                                  frame_ended),
                       asio::detached);
        std::thread runner([&] { io.run(); });
        queued = visible.wait_for(1) && held.reached.wait_for(1);
        io.stop();
        runner.join();
        held.gate.open();
        answered = idle.wait_for(1);
        EXPECT_EQ(frame_ended.count(), 0u) << "the frame ended although its context was stopped";
        EXPECT_EQ(released.count(), 0u) << "released before the context went";
    }
    ASSERT_TRUE(queued);
    ASSERT_TRUE(answered);
    EXPECT_EQ(frame_ended.count(), 1u) << "the context's destruction did not destroy the caller's frame";
    EXPECT_EQ(released.count(), 1u);
    EXPECT_EQ(released_on.load(), std::this_thread::get_id())
        << "what the write carried was not released by the thread that destroyed the context";
}

// ---------------------------------------------------------------------------------------------------------------------
// The queue is on by default.
// ---------------------------------------------------------------------------------------------------------------------

// A store that makes no asynchronous write pays nothing for the queue: whatever else it does, no state of the queue is
// made and no thread is started. Its first queued write makes the state and starts the one drain.
TEST(SqliteCheckpointCommitQueue, AStoreMakesItsQueueAndStartsItsThreadOnlyWithItsFirstAsynchronousWrite) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-late-start-");
    AsyncCallers                      callers;
    auto       store  = std::make_shared<SqliteCheckpointStore>(dir.file("late-start.sqlite"));
    const auto parent = make_checkpoint("t-late-start", 0, 1);
    store->save(parent);
    store->put_writes("t-late-start", parent.id, make_write("sync", 1));
    (void)store->get_writes("t-late-start", parent.id);
    store->commit_step(make_checkpoint("t-late-start", 1, 2, parent.id), {}, parent.id);
    (void)store->load_latest("t-late-start");
    (void)store->list("t-late-start");
    EXPECT_FALSE(StoreTestAccess::commit_queue_made(*store)) << "a store without an asynchronous write made its queue";
    EXPECT_EQ(StoreTestAccess::commit_queue_threads(*store), 0u)
        << "a store without an asynchronous write started a thread";
    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });

    callers.start(pending_write_call(store, "t-late-start", parent.id, make_write("async", 2)));
    ASSERT_TRUE(callers.wait_finished(1));
    EXPECT_FALSE(callers.outcome(0).error);
    EXPECT_TRUE(StoreTestAccess::commit_queue_made(*store)) << "the asynchronous write did not make the queue";
    EXPECT_EQ(StoreTestAccess::commit_queue_threads(*store), 1u) << "the queue did not start its one drain";
    EXPECT_EQ(StoreTestAccess::answered_queued_writes(*store), 1u) << "the write did not go through the queue";
    EXPECT_EQ(store->get_writes("t-late-start", parent.id).size(), 1u);
}

namespace {
using OpenStore = std::function<std::shared_ptr<SqliteCheckpointStore>(const std::string&)>;

// Each public constructor of the store, as a host calls it without naming the queue.
std::vector<std::pair<std::string, OpenStore>> constructors_without_queue_options() {
    return {
        {"path", [](const std::string& path) { return std::make_shared<SqliteCheckpointStore>(path); }},
        {"path-timeout",
         [](const std::string& path) { return std::make_shared<SqliteCheckpointStore>(path, kBusyTimeout); }},
        {"path-timeout-guard",
         [](const std::string& path) {
             return std::make_shared<SqliteCheckpointStore>(path, kBusyTimeout, SqliteCheckpointStore::WriteGuard{});
         }},
        {"path-timeout-guards",
         [](const std::string& path) {
             return std::make_shared<SqliteCheckpointStore>(path, kBusyTimeout, SqliteCheckpointStore::WriteGuard{},
                                                            SqliteCheckpointStore::RaiseGuard{});
         }},
    };
}

// One asynchronous write to a fresh store opened by `open`: whether it went through the queue.
void expect_an_asynchronous_write_is_queued(const std::string& name, const OpenStore& open, const std::string& path) {
    AsyncCallers callers;
    auto         store  = open(path);
    const auto   parent = make_checkpoint("t-" + name, 0, 1);
    store->save(parent);
    {
        const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });
        callers.start(pending_write_call(store, "t-" + name, parent.id, make_write("a", 1)));
        ASSERT_TRUE(callers.wait_finished(1)) << name;
        EXPECT_FALSE(callers.outcome(0).error) << name;
        EXPECT_EQ(StoreTestAccess::answered_queued_writes(*store), 1u) << name << ": the write was not queued";
        EXPECT_EQ(StoreTestAccess::commit_queue_threads(*store), 1u) << name;
    }
}
}  // namespace

TEST(SqliteCheckpointCommitQueue, EveryConstructorGivesAStoreWithTheQueue) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-every-constructor-");
    auto constructors = constructors_without_queue_options();
    constructors.emplace_back("path-options", [](const std::string& path) {
        return std::make_shared<SqliteCheckpointStore>(path, SqliteCheckpointStore::CommitQueueOptions{});
    });
    constructors.emplace_back("path-timeout-guards-options", [](const std::string& path) {
        return std::make_shared<SqliteCheckpointStore>(path, kBusyTimeout, SqliteCheckpointStore::WriteGuard{},
                                                       SqliteCheckpointStore::RaiseGuard{},
                                                       SqliteCheckpointStore::CommitQueueOptions{});
    });
    for (const auto& [name, open] : constructors)
        expect_an_asynchronous_write_is_queued(name, open, dir.file(name + ".sqlite"));
}

// CommitQueueOptions::off() gives a store without the queue, through either constructor that takes the options:
// its asynchronous writes are not queued (no state, no thread, no answer of the queue), and each commits alone even
// when they are issued together. Its caps are not read: a 0 there is not refused.
TEST(SqliteCheckpointCommitQueue, TheOffOptionsGiveAStoreWithoutTheQueue) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-off-");
    auto off_with_zero_caps              = SqliteCheckpointStore::CommitQueueOptions::off();
    off_with_zero_caps.max_batch_members = 0;
    off_with_zero_caps.max_batch_bytes   = 0;
    const std::vector<std::pair<std::string, OpenStore>> constructors = {
        {"path-off",
         [](const std::string& path) {
             return std::make_shared<SqliteCheckpointStore>(path, SqliteCheckpointStore::CommitQueueOptions::off());
         }},
        {"path-timeout-guards-off",
         [off_with_zero_caps](const std::string& path) {
             return std::make_shared<SqliteCheckpointStore>(path, kBusyTimeout, SqliteCheckpointStore::WriteGuard{},
                                                            SqliteCheckpointStore::RaiseGuard{}, off_with_zero_caps);
         }},
    };
    for (const auto& [name, open] : constructors) {
        AsyncCallers callers(2);
        auto         store  = open(dir.file(name + ".sqlite"));
        const auto   parent = make_checkpoint("t-" + name, 0, 1);
        store->save(parent);
        const auto before = commits(*store);
        {
            const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });
            for (int i = 0; i < 4; ++i)
                callers.start(pending_write_call(store, "t-" + name, parent.id, make_write("w" + std::to_string(i), i)));
            ASSERT_TRUE(callers.wait_finished(4)) << name;
            for (std::size_t i = 0; i < 4; ++i) EXPECT_FALSE(callers.outcome(i).error) << name << " " << i;
            EXPECT_EQ(commits(*store) - before, 4u) << name << ": the writes did not commit alone";
            EXPECT_EQ(StoreTestAccess::answered_queued_writes(*store), 0u) << name << ": a write was queued";
            EXPECT_FALSE(StoreTestAccess::commit_queue_made(*store)) << name;
            EXPECT_EQ(StoreTestAccess::commit_queue_threads(*store), 0u) << name;
            EXPECT_EQ(store->get_writes("t-" + name, parent.id).size(), 4u) << name;
        }
    }
}

// The default caps take more than one write: writes queued while the drain is held commit in one transaction.
TEST(SqliteCheckpointCommitQueue, TheDefaultStoreCommitsTheWritesQueuedWhileTheDrainIsHeldInOneTransaction) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-default-batch-");
    AsyncCallers                      callers;
    auto       store  = std::make_shared<SqliteCheckpointStore>(dir.file("default-batch.sqlite"));
    const auto parent = make_checkpoint("t-default-batch", 0, 1);
    store->save(parent);

    Events                     enqueued;
    Gate                       first_batch;
    std::atomic<bool>          hold{true};
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { enqueued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (hold.exchange(false)) first_batch.wait();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    const HookThreadsEnd hook_threads_end(callers, [&] {
        first_batch.open();
        store.reset();
    });

    const auto before = commits(*store);
    for (int i = 0; i < 3; ++i)
        callers.start(pending_write_call(store, "t-default-batch", parent.id, make_write("w" + std::to_string(i), i)));
    ASSERT_TRUE(enqueued.wait_for(3)) << "the writes of a default store did not go through the queue";
    first_batch.open();
    ASSERT_TRUE(callers.wait_finished(3));
    for (std::size_t i = 0; i < 3; ++i) EXPECT_FALSE(callers.outcome(i).error) << i;
    EXPECT_EQ(commits(*store) - before, 1u);
    EXPECT_EQ(store->get_writes("t-default-batch", parent.id).size(), 3u);
}

#if !defined(_WIN32)
// A process forked after the store's queue started its drain has a copy of the queue but not its thread. There an
// asynchronous write is refused with StoreOpenedInAnotherProcess, as every operation of the copy is, instead of
// waiting for a drain that never comes, and the store's destructor returns instead of waiting for that thread. The
// child here makes one refused call and lets go of its copy of the store. The parent's store goes on.
TEST(SqliteCheckpointCommitQueue, AStoreCarriedAcrossAForkRefusesQueuedWritesInTheChildAndItsDestructorReturns) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-fork-");
    AsyncCallers                      callers;
    auto                              store  = open_queued_store(dir.file("fork.sqlite"));
    const auto                        parent = make_checkpoint("t-fork", 0, 1);
    store->save(parent);
    SqliteCheckpointStore* const raw = store.get();
    const auto write_call = [raw, parent_id = parent.id](PendingWrite write) {
        return [raw, parent_id, write = std::move(write)]() -> asio::awaitable<void> {
            co_await raw->put_writes_async("t-fork", parent_id, write);
        };
    };
    callers.start(write_call(make_write("before", 1)));
    ASSERT_TRUE(callers.wait_finished(1));
    ASSERT_FALSE(callers.outcome(0).error);
    ASSERT_EQ(StoreTestAccess::commit_queue_threads(*store), 1u) << "the queue's drain did not start before the fork";

    const pid_t child = ::fork();
    ASSERT_GE(child, 0) << "fork failed";
    if (child == 0) {
        // In the child: no gtest assertion (its report is the parent's); the exit code says what happened. A child
        // that waits past the suite's event bound is ended by the alarm, which the parent reports as a failure.
        ::alarm(static_cast<unsigned>(std::chrono::duration_cast<std::chrono::seconds>(kEventWaitBound).count()));
        int code = 0;
        {
            asio::io_context   io;
            std::exception_ptr error;
            bool               ended = false;
            asio::co_spawn(io, write_call(make_write("child", 2)), [&](std::exception_ptr e) {
                error = e;
                ended = true;
            });
            io.run();
            if (!ended) {
                code = 2;
            } else if (!error) {
                code = 3;
            } else {
                try {
                    std::rethrow_exception(error);
                } catch (const StoreOpenedInAnotherProcess&) {
                } catch (...) {
                    code = 4;
                }
            }
        }
        store.reset();
        std::_Exit(code);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status)) << "the child did not exit";
    EXPECT_EQ(WEXITSTATUS(status), 0) << "2: the child's write did not end; 3: it was not refused; 4: another error";

    const HookThreadsEnd hook_threads_end(callers, [&] { store.reset(); });
    callers.start(write_call(make_write("after", 3)));
    ASSERT_TRUE(callers.wait_finished(2));
    EXPECT_FALSE(callers.outcome(1).error);
    const auto stored = store->get_writes("t-fork", parent.id);
    ASSERT_EQ(stored.size(), 2u) << "the child's write was stored, or the parent's store did not go on";
    EXPECT_EQ(write_value(stored[0]), 1);
    EXPECT_EQ(write_value(stored[1]), 3);
}
#endif

// ---------------------------------------------------------------------------------------------------------------------
// Every write handed to the queue is answered, also when memory runs out. The callers below run on the test thread
// (one io_context, driven by poll and run), and the tests wait for the drain without a time bound: a test that would
// never end is ended by its test timeout.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

// tests/allocation_family.cpp, which this program links, replaces the whole family of global allocation functions: it
// fails the next allocations of the thread that asked for it, as when memory runs out, and counts that thread's
// allocations while a CountAllocations is alive.
using neograph::test::allocation::CountAllocations;
using neograph::test::allocation::exchange_forced_failures;
using neograph::test::allocation::FailNextAllocations;
using neograph::test::allocation::forced_failures_pending;

// Whether the store's library allocates through this program's operator new: only then can a test make the store's
// allocations fail. A library that binds its own allocation functions (a Windows DLL) does not.
bool store_allocates_through_this_program() {
    SqliteCheckpointStore store(":memory:", SqliteCheckpointStore::CommitQueueOptions::off());
    const auto            checkpoint = make_checkpoint("t-probe", 0, 1);
    const CountAllocations count;
    store.save(checkpoint);
    return count.count() != 0;
}

// Holds whoever waits on it until it is opened, without a time bound.
class Latch {
public:
    void wait() {
        std::unique_lock lock(mutex_);
        opened_.wait(lock, [&] { return open_; });
    }
    void open() {
        {
            std::lock_guard lock(mutex_);
            open_ = true;
        }
        opened_.notify_all();
    }

private:
    std::mutex              mutex_;
    std::condition_variable opened_;
    bool                    open_ = false;
};

// Opens a latch when it goes out of scope. Declared after the store, so that a drain held on the latch goes on before
// the store's destructor waits for it, also when an assertion leaves the test early.
class OpenOnExit {
public:
    explicit OpenOnExit(Latch& latch) : latch_(latch) {}
    ~OpenOnExit() { latch_.open(); }
    OpenOnExit(const OpenOnExit&)            = delete;
    OpenOnExit& operator=(const OpenOnExit&) = delete;

private:
    Latch& latch_;
};

// How a call started on a test's io_context ended.
struct CallEnd {
    bool               ended = false;
    std::exception_ptr error;
};

void start_call(asio::io_context& io, std::function<asio::awaitable<void>()> call, CallEnd& end) {
    asio::co_spawn(
        io, [call = std::move(call)]() -> asio::awaitable<void> { co_await call(); },
        [&end](std::exception_ptr error) {
            end.ended = true;
            end.error = error;
        });
}

template <typename Error>
bool ended_with(const CallEnd& end) {
    if (!end.ended || !end.error) return false;
    try {
        std::rethrow_exception(end.error);
    } catch (const Error&) {
        return true;
    } catch (...) {
        return false;
    }
}

// Notes that the coroutine frame it lives in ended.
struct NoteFrameEnd {
    bool& ended;
    ~NoteFrameEnd() { ended = true; }
};

// A hook whose copy throws std::bad_alloc while `fails` is set. The store copies its hooks when it queues a write, so
// this stands for an allocation that fails while a write is being queued.
struct HookWhoseCopyFails {
    explicit HookWhoseCopyFails(const std::atomic<bool>& copy_fails) : fails(&copy_fails) {}
    HookWhoseCopyFails(const HookWhoseCopyFails& other) : fails(other.fails) {
        if (fails->load()) throw std::bad_alloc();
    }
    HookWhoseCopyFails& operator=(const HookWhoseCopyFails&) = default;
    void                operator()() const {}

    const std::atomic<bool>* fails;
};

// A failed start of the drain that allocates nothing itself.
class DrainCannotStart final : public std::exception {
public:
    const char* what() const noexcept override { return "the drain cannot start"; }
};

// A WriteGuard's refusal that notes the thread that releases it (its last copy).
class RefusalThatNotesItsRelease final : public std::runtime_error {
public:
    explicit RefusalThatNotesItsRelease(std::atomic<std::thread::id>& released_on)
        : std::runtime_error("the guard refuses this write"), note_(std::make_shared<Note>(released_on)) {}

private:
    struct Note {
        explicit Note(std::atomic<std::thread::id>& where_released) : where(where_released) {}
        ~Note() { where = std::this_thread::get_id(); }
        Note(const Note&)            = delete;
        Note& operator=(const Note&) = delete;
        std::atomic<std::thread::id>& where;
    };
    std::shared_ptr<Note> note_;
};

}  // namespace

// A write that cannot be queued (an allocation fails while it is being queued) is answered with that error: its
// caller's coroutine ends, its execution context runs out of work, nothing of it is stored, and a later write of the
// store is stored.
TEST(SqliteCheckpointCommitQueue, AWriteThatCannotBeQueuedIsAnsweredWithTheErrorAndItsCallerEnds) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-not-queued-");
    std::atomic<bool>                 copy_fails{false};
    bool                              frame_ended = false;
    CallEnd                           refused;
    CallEnd                           later;
    asio::io_context                  io;
    auto                              store  = open_queued_store(dir.file("not-queued.sqlite"));
    const auto                        parent = make_checkpoint("t-not-queued", 0, 1);
    store->save(parent);
    SqliteCommitQueueTestHooks hooks;
    hooks.visible = HookWhoseCopyFails(copy_fails);
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);

    copy_fails = true;
    start_call(
        io,
        [&]() -> asio::awaitable<void> {
            const NoteFrameEnd note{frame_ended};
            const auto         write = make_write("refused", 1);
            co_await store->put_writes_async("t-not-queued", parent.id, write);
        },
        refused);
    bool run_threw = false;
    try {
        io.run();
    } catch (const std::bad_alloc&) {
        run_threw = true;
    }
    copy_fails = false;
    EXPECT_FALSE(run_threw) << "the error reached the caller's execution context instead of the caller";
    ASSERT_TRUE(refused.ended) << "the caller of the write that could not be queued was not answered";
    EXPECT_TRUE(ended_with<std::bad_alloc>(refused));
    EXPECT_TRUE(frame_ended) << "the caller's coroutine did not end";
    EXPECT_TRUE(io.stopped()) << "the caller's execution context did not run out of work";
    EXPECT_TRUE(store->get_writes("t-not-queued", parent.id).empty());

    io.restart();
    start_call(io, pending_write_call(store, "t-not-queued", parent.id, make_write("later", 2)), later);
    io.run();
    ASSERT_TRUE(later.ended);
    EXPECT_FALSE(later.error);
    const auto stored = store->get_writes("t-not-queued", parent.id);
    ASSERT_EQ(stored.size(), 1u);
    EXPECT_EQ(stored[0].task_id, "later");
}

// A drain that cannot start answers the write that tried to start it with that error, and allocates nothing until it
// has answered it: here the first allocation of the queuing thread after the failed start fails, as when memory runs
// out. "In flight" is released: a later write starts the drain and is stored.
TEST(SqliteCheckpointCommitQueue, AFailedStartAnswersItsWriteWithoutAllocatingAndALaterWriteStartsTheDrain) {
    if (!store_allocates_through_this_program()) {
        GTEST_SKIP() << "the store's library does not allocate through this program's operator new";
    }
    const test_support::UniqueTempDir dir("neograph-commit-queue-start-oom-");
    std::atomic<std::size_t>          starts{0};
    std::atomic<bool>                 check_next_answer{false};
    std::atomic<bool>                 answered_after_the_failed_start{false};
    std::atomic<bool>                 allocated_before_the_answer{false};
    CallEnd                           first;
    CallEnd                           later;
    // Ends, when it goes out of scope, a failure of the test thread's allocations that nothing consumed.
    const FailNextAllocations         clear_allocation_failures(0);
    asio::io_context                  io;
    auto                              store  = open_queued_store(dir.file("start-oom.sqlite"));
    const auto                        parent = make_checkpoint("t-start-oom", 0, 1);
    store->save(parent);
    SqliteCommitQueueTestHooks hooks;
    hooks.start = [&] {
        if (starts.fetch_add(1) != 0) return;
        const DrainCannotStart cannot_start;  // made before the failure is set: it allocates nothing anyway
        check_next_answer   = true;
        exchange_forced_failures(1);
        throw cannot_start;
    };
    // The answer of the failed start runs on the queuing thread: whether its allocation failure is still waiting.
    hooks.answer_marked = [&] {
        if (!check_next_answer.exchange(false)) return;
        allocated_before_the_answer     = forced_failures_pending() == 0;
        exchange_forced_failures(0);
        answered_after_the_failed_start = true;
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);

    start_call(io, pending_write_call(store, "t-start-oom", parent.id, make_write("first", 1)), first);
    bool run_threw = false;
    try {
        io.run();
    } catch (const std::bad_alloc&) {
        run_threw = true;
    }
    exchange_forced_failures(0);
    EXPECT_FALSE(run_threw) << "an allocation of the failed start failed and left the queuing thread";
    EXPECT_TRUE(first.ended) << "the write whose drain could not start was not answered";
    EXPECT_TRUE(ended_with<DrainCannotStart>(first));
    EXPECT_TRUE(answered_after_the_failed_start.load());
    EXPECT_FALSE(allocated_before_the_answer.load()) << "the failed start allocated before it answered its write";
    EXPECT_TRUE(store->get_writes("t-start-oom", parent.id).empty());

    io.restart();
    start_call(io, pending_write_call(store, "t-start-oom", parent.id, make_write("later", 2)), later);
    io.poll();  // the later write is queued on this thread
    ASSERT_EQ(starts.load(), 2u) << "\"in flight\" stayed set after the failed start: the later write started nothing";
    io.run();
    ASSERT_TRUE(later.ended);
    EXPECT_FALSE(later.error);
    const auto stored = store->get_writes("t-start-oom", parent.id);
    ASSERT_EQ(stored.size(), 1u);
    EXPECT_EQ(stored[0].task_id, "later");
}

// A write refused by its WriteGuard in a batch that then fails gets the batch's error. Its own refusal, which that
// error replaced, stays with the write: it is released where the write is, on its caller's side, never on the
// drain's thread.
TEST(SqliteCheckpointCommitQueue, ARefusalThatTheBatchsErrorReplacedIsReleasedOnItsCallersSide) {
    const test_support::UniqueTempDir dir("neograph-commit-queue-replaced-");
    const std::string                 refused_thread = "t-replaced-refused";
    const std::string                 failing_thread = "t-replaced-batch-fails";
    std::atomic<std::thread::id>      drain_thread{};
    std::atomic<std::thread::id>      refusal_released_on{};
    std::atomic<bool>                 first_batch{true};
    std::atomic<bool>                 guard_refuses{false};
    Latch                             held;
    CallEnd                           refused;
    CallEnd                           failing;
    asio::io_context                  io;
    auto                              store = open_queued_store(
        dir.file("replaced.sqlite"), [&](sqlite3*, const std::string& thread_id) {
            if (!guard_refuses.load()) return;
            if (thread_id == refused_thread) throw RefusalThatNotesItsRelease(refusal_released_on);
            if (thread_id == failing_thread) throw std::bad_alloc();
        });
    const OpenOnExit release_held(held);
    const auto       refused_parent = make_checkpoint(refused_thread, 0, 1);
    const auto       failing_parent = make_checkpoint(failing_thread, 0, 2);
    store->save(refused_parent);
    store->save(failing_parent);
    guard_refuses = true;
    SqliteCommitQueueTestHooks hooks;
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        drain_thread = std::this_thread::get_id();
        if (first_batch.exchange(false)) held.wait();
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);

    // Both are queued while the drain is held before its first batch, so that batch takes both: the first is refused
    // by the guard, then the second's guard runs out of memory, which fails the batch.
    start_call(io, pending_write_call(store, refused_thread, refused_parent.id, make_write("refused", 1)), refused);
    io.poll();
    start_call(io, pending_write_call(store, failing_thread, failing_parent.id, make_write("fails", 2)), failing);
    io.poll();
    held.open();
    io.run();
    ASSERT_TRUE(refused.ended);
    ASSERT_TRUE(failing.ended);
    EXPECT_TRUE(ended_with<std::bad_alloc>(refused)) << "the batch's error replaces the write's own refusal";
    EXPECT_TRUE(ended_with<std::bad_alloc>(failing));
    EXPECT_NE(drain_thread.load(), std::thread::id{});
    EXPECT_NE(refusal_released_on.load(), std::thread::id{}) << "the replaced refusal was never released";
    EXPECT_NE(refusal_released_on.load(), drain_thread.load()) << "the replaced refusal was released on the drain's thread";
    EXPECT_EQ(refusal_released_on.load(), std::this_thread::get_id()) << "the replaced refusal was not released with its write";
    EXPECT_TRUE(store->get_writes(refused_thread, refused_parent.id).empty());
    EXPECT_TRUE(store->get_writes(failing_thread, failing_parent.id).empty());
}

// A step commit over a stored value that cannot be read (a damaged row) is refused with the store's typed error as its
// own; a pending write of the same batch is stored.
TEST(SqliteCheckpointCommitQueue, AStepCommitOverADamagedRowIsRefusedAloneAndAPendingWriteOfItsBatchIsStored) {
    const test_support::UniqueTempDir  dir("neograph-commit-queue-damaged-");
    const auto                         path = dir.file("damaged.sqlite");
    std::atomic<bool>                  first_batch{true};
    std::vector<SqliteQueuedWriteKind> committed_kinds;
    Latch                              held;
    CallEnd                            over_damaged_end;
    CallEnd                            pending_end;
    asio::io_context                   io;
    auto                               store = open_queued_store(path);
    const OpenOnExit                   release_held(held);
    store->save(checkpoint_with_x("t", "root", "", json("root")));
    // The stored text of y is not JSON: a step commit that stores another value of y at its version cannot compare.
    exec_sql(path, "UPDATE neograph_checkpoint_blobs SET blob_data = 'not JSON' WHERE channel = 'y'");
    const auto over_damaged =
        checkpoint_with_x("t", "over-damaged", "root", json("from over-damaged"), json("from over-damaged"));
    const auto pending_parent = make_checkpoint("t-beside-damaged", 0, 1);
    store->save(pending_parent);
    SqliteCommitQueueTestHooks hooks;
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (first_batch.exchange(false)) held.wait();
    };
    hooks.before_commit = [&](const std::vector<SqliteQueuedWriteKind>& kinds) { committed_kinds = kinds; };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);

    start_call(io, step_commit_call(store, over_damaged), over_damaged_end);
    io.poll();
    start_call(io, pending_write_call(store, "t-beside-damaged", pending_parent.id, make_write("beside", 1)),
               pending_end);
    io.poll();
    held.open();
    io.run();
    ASSERT_TRUE(over_damaged_end.ended);
    ASSERT_TRUE(pending_end.ended);
    EXPECT_TRUE(ended_with<CheckpointStoredValueDamaged>(over_damaged_end));
    EXPECT_FALSE(pending_end.error);
    ASSERT_EQ(committed_kinds.size(), 2u) << "both writes were in the batch that committed";
    EXPECT_TRUE(committed_kinds[0] == SqliteQueuedWriteKind::StepCommit);
    EXPECT_TRUE(committed_kinds[1] == SqliteQueuedWriteKind::PendingWrite);
    EXPECT_FALSE(store->load_by_id("over-damaged"));
    EXPECT_EQ(store->get_writes("t-beside-damaged", pending_parent.id).size(), 1u);
}

// A step commit with a malformed fence is refused before the before-write hook runs, by a store with the queue and by
// one without it: the hook never sees a fence that is not valid. A step commit with a valid fence reaches the hook.
TEST(SqliteCheckpointCommitQueue, AStepCommitWithAMalformedFenceIsRefusedBeforeTheBeforeWriteHookWithAndWithoutTheQueue) {
    const test_support::UniqueTempDir       dir("neograph-commit-queue-malformed-fence-");
    const std::vector<CheckpointWriteFence> malformed = {
        {"", "run-malformed", 0},    // a run without a fence
        {"", "", 3},                 // a fence without a run
        {"scope-malformed", "", 0},  // a scope without a run
    };
    for (const bool with_queue : {true, false}) {
        const char* const        form = with_queue ? "with the queue" : "without the queue";
        std::atomic<std::size_t> hook_calls{0};
        auto                     store =
            open_queued_store(dir.file(with_queue ? "queued.sqlite" : "off.sqlite"), {},
                              with_queue ? roomy_caps() : SqliteCheckpointStore::CommitQueueOptions::off());
        store->set_before_write_hook(
            [&](const std::string&, const CheckpointWriteFence&) { hook_calls.fetch_add(1); });
        for (std::size_t i = 0; i < malformed.size(); ++i) {
            asio::io_context io;
            CallEnd          end;
            const auto       checkpoint = make_checkpoint("t-malformed-fence", 0, 1);
            const auto       fence      = malformed[i];
            start_call(io, [&store, checkpoint, fence]() { return store->commit_step_async(checkpoint, {}, {}, fence); },
                       end);
            io.run();
            ASSERT_TRUE(end.ended) << form << ", fence " << i;
            EXPECT_TRUE(ended_with<std::invalid_argument>(end)) << form << ", fence " << i;
        }
        EXPECT_EQ(hook_calls.load(), 0u) << form << ": the before-write hook saw a malformed fence";
        EXPECT_FALSE(store->load_latest("t-malformed-fence")) << form;

        asio::io_context io;
        CallEnd          valid;
        const auto       checkpoint = make_checkpoint("t-malformed-fence", 0, 1);
        start_call(io, [&store, checkpoint]() { return store->commit_step_async(checkpoint, {}, {}, {}); }, valid);
        io.run();
        ASSERT_TRUE(valid.ended) << form;
        EXPECT_FALSE(valid.error) << form;
        EXPECT_EQ(hook_calls.load(), 1u) << form << ": a step commit with a valid fence did not reach the hook";
    }
}

namespace {

class QueueCompileCounter {
public:
    QueueCompileCounter() = default;
    ~QueueCompileCounter() { detach(); }
    QueueCompileCounter(const QueueCompileCounter&)            = delete;
    QueueCompileCounter& operator=(const QueueCompileCounter&) = delete;

    void attach(sqlite3* db) {
        db_ = db;
        if (db_ != nullptr) sqlite3_set_authorizer(db_, &QueueCompileCounter::on_compile, this);
    }
    void detach() noexcept {
        if (db_ != nullptr) {
            sqlite3_set_authorizer(db_, nullptr, nullptr);
            db_ = nullptr;
        }
    }
    void forget() noexcept { db_ = nullptr; }

    [[nodiscard]] std::uint64_t calls() const noexcept { return calls_.load(std::memory_order_acquire); }

private:
    static int on_compile(void* self, int, const char*, const char*, const char*, const char*) {
        auto* counter = static_cast<QueueCompileCounter*>(self);
        counter->calls_.fetch_add(1, std::memory_order_relaxed);
        return SQLITE_OK;
    }

    sqlite3*                   db_    = nullptr;
    std::atomic<std::uint64_t> calls_{0};
};

}  // namespace

TEST(SqliteCheckpointCommitQueue, QueuedBatchCompilesZeroStatementsAfterWarmup) {
    // Declare synchronization state, `counter`, `CallEnd`s, and `io` before `store` so `~SqliteCheckpointStore()`
    // joins the commit-queue drain thread (and closes `db_`) before `io`, `counter`, `idle`, or latches unwind.
    std::atomic<bool>   hold_next_batch{true};
    Latch               held_warm;
    Latch               held_steady;
    std::atomic<int>    phase{0};
    Events              idle;
    QueueCompileCounter counter;
    CallEnd             warm_pw, warm_refused, warm_step;
    CallEnd             steady_pw, steady_refused, steady_step;
    asio::io_context    io;

    const test_support::UniqueTempDir dir("neograph-commit-queue-stmt-cache-");
    auto                              store = open_queued_store(
        dir.file("queued-stmt-cache.sqlite"),
        [](sqlite3*, const std::string& thread_id) {
            if (thread_id == "t-refuse") throw GuardRefusal("refused in test");
        });
    struct TeardownGuard {
        std::shared_ptr<SqliteCheckpointStore>& store;
        QueueCompileCounter&                    counter;
        ~TeardownGuard() {
            store.reset();
            counter.forget();
        }
    } teardown{store, counter};
    const OpenOnExit release_warm(held_warm);
    const OpenOnExit release_steady(held_steady);

    const auto p_warm   = make_checkpoint("t-q-warm", 0, 1);
    const auto p_steady = make_checkpoint("t-q-steady", 0, 1);
    counter.attach(StoreTestAccess::connection(*store));
    store->save(p_warm);
    store->save(p_steady);

    SqliteCommitQueueTestHooks hooks;
    hooks.before_batch = [&hold_next_batch, &phase, &held_warm, &held_steady](const std::vector<SqliteQueuedWriteKind>&) {
        if (!hold_next_batch.exchange(false)) return;
        if (phase.load() == 0)
            held_warm.wait();
        else
            held_steady.wait();
    };
    hooks.idle = [&idle] { idle.note(); };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);

    SqliteCheckpointStore* const raw = store.get();
    auto run_queued_batch_cycle      = [&](const std::string& thread_id,
                                      const Checkpoint&  parent,
                                      const std::string& run_id,
                                      Latch&             latch,
                                      CallEnd&           pw_end,
                                      CallEnd&           refused_end,
                                      CallEnd&           step_end) {
        io.restart();
        auto pw_write      = make_write("pw-" + run_id, 1);
        auto refused_write = make_write("refused-" + run_id, 2);
        auto next_cp       = make_checkpoint(thread_id, 1, 2, parent.id);
        start_call(
            io,
            [raw, thread_id, parent_id = parent.id, pw_write = std::move(pw_write), run_id]() {
                return raw->put_writes_async(thread_id, parent_id, pw_write,
                                             CheckpointWriteFence{"scope-q", run_id, 1});
            },
            pw_end);
        io.poll();
        start_call(
            io,
            [raw, refused_thread = std::string("t-refuse"), parent_id = parent.id,
             refused_write = std::move(refused_write), run_id]() {
                return raw->put_writes_async(refused_thread, parent_id, refused_write,
                                             CheckpointWriteFence{"scope-q", run_id + "-refuse", 1});
            },
            refused_end);
        io.poll();
        start_call(
            io,
            [raw, next_cp = std::move(next_cp), run_id]() {
                return raw->commit_step_async(next_cp, {}, next_cp.parent_id,
                                              CheckpointWriteFence{"scope-q", run_id, 2});
            },
            step_end);
        io.poll();
        latch.open();
        io.run();
    };

    run_queued_batch_cycle("t-q-warm", p_warm, "run-warm", held_warm, warm_pw, warm_refused, warm_step);
    ASSERT_TRUE(warm_pw.ended && !warm_pw.error);
    ASSERT_TRUE(warm_refused.ended && ended_with<GuardRefusal>(warm_refused));
    ASSERT_TRUE(warm_step.ended && !warm_step.error);
    ASSERT_TRUE(idle.wait_for(1));

    EXPECT_GT(StoreTestAccess::statement_prepare_count(*store), 0u);
    const auto compiles_after_warmup = counter.calls();
    StoreTestAccess::reset_statement_prepare_count(*store);

    phase.store(1);
    hold_next_batch.store(true);
    run_queued_batch_cycle("t-q-steady", p_steady, "run-steady", held_steady,
                           steady_pw, steady_refused, steady_step);
    ASSERT_TRUE(steady_pw.ended && !steady_pw.error);
    ASSERT_TRUE(steady_refused.ended && ended_with<GuardRefusal>(steady_refused));
    ASSERT_TRUE(steady_step.ended && !steady_step.error);
    ASSERT_TRUE(idle.wait_for(2));

    EXPECT_EQ(counter.calls() - compiles_after_warmup, 0u)
        << "Steady-state queued batch compiled uncached SQL statements";
    EXPECT_EQ(StoreTestAccess::statement_prepare_count(*store), 0u);
    counter.detach();
}
