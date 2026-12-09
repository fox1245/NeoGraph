// Tests of the commit queue of SQLiteProgramTransitionStore (Options::commit_queue): asynchronous publications that
// callers make while an earlier transaction runs share one transaction and one flush, and each keeps its own answer.

#include "fixtures/manual_executor.h"
#include "fixtures/memory_v3_reads_fixtures.h"
#include "fixtures/sqlite_v3_publication_oracle.h"
#include "fixtures/sqlite_v3_reads_helper.h"
#include "fixtures/unique_temp_dir.h"

#include "checked_transitions.h"
#include "loop_handoff.h"
#include "publication_queue.h"
#include "sqlite_v3_store_shadow.h"
#include "store_method_counters.h"

#include <neograph/async/host_loop.h>
#include <neograph/program/sqlite_transition_store.h>
#include <neograph/program/store_call.h>
#include <neograph/program/transition_store.h>

#include <asio/bind_cancellation_slot.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/co_spawn.hpp>
#include <asio/deferred.hpp>
#include <asio/detached.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/experimental/parallel_group.hpp>
#include <asio/io_context.hpp>
#include <asio/strand.hpp>
#include <asio/thread_pool.hpp>
#include <asio/use_awaitable.hpp>

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------------------------------------------------
// The allocator of this executable: it counts allocations while `counting` is set, and records the thread that frees
// the block at `watched`.
// ---------------------------------------------------------------------------------------------------------------------
namespace queue_allocations {
inline std::atomic<bool>            counting{false};
inline std::atomic<std::uint64_t>   count{0};
inline std::atomic<void*>           watched{nullptr};
inline std::atomic<std::thread::id> freed_by{};
inline void* allocate(std::size_t size) {
    if (counting.load(std::memory_order_relaxed)) count.fetch_add(1, std::memory_order_relaxed);
    if (void* memory = std::malloc(size == 0 ? 1 : size)) return memory;
    throw std::bad_alloc();
}
inline void release(void* memory) noexcept {
    if (memory != nullptr && memory == watched.load(std::memory_order_relaxed)) {
        freed_by.store(std::this_thread::get_id(), std::memory_order_relaxed);
        watched.store(nullptr, std::memory_order_relaxed);
    }
    std::free(memory);
}
}  // namespace queue_allocations

void* operator new(std::size_t size) { return queue_allocations::allocate(size); }
void* operator new[](std::size_t size) { return queue_allocations::allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return queue_allocations::allocate(size);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return queue_allocations::allocate(size);
    } catch (...) {
        return nullptr;
    }
}
void operator delete(void* memory) noexcept { queue_allocations::release(memory); }
void operator delete[](void* memory) noexcept { queue_allocations::release(memory); }
void operator delete(void* memory, std::size_t) noexcept { queue_allocations::release(memory); }
void operator delete[](void* memory, std::size_t) noexcept { queue_allocations::release(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { queue_allocations::release(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { queue_allocations::release(memory); }

namespace neograph::program {
namespace {

namespace mv3 = neograph::program::detail::memory_v3;
using detail::PublicationQueueTestHooks;
using detail::SqliteStoreShadowAccess;
using Result = ProgramTransitionPublishResult;
using namespace sqlite_v3_oracle;
// The queue's record of batch sizes: size -> how many batches of that size it ran.
using BatchSizes = std::map<std::size_t, std::uint64_t>;

constexpr const char* kQueueOwner = "owner-a";  // the owner of the fixtures' runs
// Every wait below is for an event; one that does not come within this bound is a failure.
constexpr auto kEventWaitBound = std::chrono::seconds(60);

SQLiteProgramTransitionStore::Options queued_options(std::size_t members = 64, std::size_t bytes = std::size_t{1} << 24) {
    SQLiteProgramTransitionStore::Options options;
    options.write_format = 3;
    options.commit_queue = SQLiteProgramTransitionStore::Options::CommitQueueOptions{members, bytes};
    return options;
}

RunBudget wide_parent_budget() { return {100000, 1000, 1000, 16, 1000, 1000, 16, 3, 64}; }

ProgramTransitionPublication spawn_of(const std::string& child, const std::string& parent, std::int64_t time) {
    auto spawn            = mv3::first_pub(child, mv3::leaf_grant(), time, parent, 1);
    spawn.child_relations = ProgramChildRelationPart{};
    spawn.child_relations->spawn = ProgramChildRelationSpawn{
        parent, 1, mv3::child_record(child, mv3::leaf_grant(), parent, 1, ProgramChildState::Dispatched)};
    return spawn;
}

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
    bool is_open() const {
        std::lock_guard lock(mutex_);
        return open_;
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
    bool                  done = false;
    std::optional<Result> result;
    std::exception_ptr    error;
};

// Callers that await the store on their own threads (one unless the test names more). Declare it before the store,
// so that the store (whose destructor answers what is still queued) goes first.
class AsyncCallers {
public:
    explicit AsyncCallers(std::size_t threads = 1) : work_(asio::make_work_guard(io_)) {
        for (std::size_t i = 0; i < threads; ++i) threads_.emplace_back([this] { io_.run(); });
    }
    ~AsyncCallers() { join(); }
    void join() {
        work_.reset();
        for (auto& thread : threads_) {
            if (thread.joinable()) thread.join();
        }
    }
    AsyncCallers(const AsyncCallers&)            = delete;
    AsyncCallers& operator=(const AsyncCallers&) = delete;

    asio::strand<asio::io_context::executor_type> strand() { return asio::make_strand(io_); }
    std::size_t start(std::function<asio::awaitable<Result>()> call) { return start_on(io_.get_executor(), std::move(call)); }
    template <typename Executor>
    std::size_t start_on(const Executor& executor, std::function<asio::awaitable<Result>()> call) {
        std::size_t index = 0;
        {
            std::lock_guard lock(mutex_);
            index = outcomes_.size();
            outcomes_.emplace_back();
        }
        asio::co_spawn(
            executor,
            [this, index, call = std::move(call)]() -> asio::awaitable<void> {
                std::optional<Result> result;
                std::exception_ptr    error;
                try {
                    result = co_await call();
                } catch (...) {
                    error = std::current_exception();
                }
                {
                    std::lock_guard lock(mutex_);
                    outcomes_[index].done   = true;
                    outcomes_[index].result = result;
                    outcomes_[index].error  = error;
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
    asio::io_context                                           io_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::mutex                                                 mutex_;
    std::deque<CallOutcome>                                    outcomes_;
    Events                                                     finished_;
    std::vector<std::thread>                                   threads_;
};

// Ends, when it goes out of scope, every thread that can still run one of the test's hooks: `release_store` drops the
// test's references to the store (whose destructor waits for its drain), then the callers' threads are joined. The
// test declares this after every object its hooks use, so that those objects outlive every thread that can use them.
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

using Store = std::shared_ptr<SQLiteProgramTransitionStore>;

std::function<asio::awaitable<Result>()> publish_call(Store store, ProgramTransitionPublication publication,
                                                       std::string expected_head = "") {
    return [store = std::move(store), publication = std::move(publication),
            expected_head = std::move(expected_head)]() mutable {
        return store->compare_publish(kQueueOwner, expected_head, 1, std::move(publication));
    };
}

// Counts the COMMITs of a connection (SQLite calls the hook for each COMMIT of a write transaction); while armed, the
// next COMMIT waits for `hold` (on the drain's thread, inside the COMMIT) or fails.
// The test detaches it while the store is alive (the release of HookThreadsEnd does), with no batch running.
class CommitHook {
public:
    explicit CommitHook(sqlite3* db) : db_(db) { (void)sqlite3_commit_hook(db_, &CommitHook::on_commit, this); }
    ~CommitHook() { detach(); }
    CommitHook(const CommitHook&)            = delete;
    CommitHook& operator=(const CommitHook&) = delete;
    void detach() noexcept {
        if (db_ != nullptr) (void)sqlite3_commit_hook(db_, nullptr, nullptr);
        db_ = nullptr;
    }
    /// The store closed the connection: there is nothing left to detach from.
    void forget() noexcept { db_ = nullptr; }
    int  commits() const noexcept { return commits_.load(); }
    void hold_next() noexcept { hold_next_ = true; }
    void fail_next() noexcept { fail_next_ = true; }
    bool returned() const noexcept { return returned_.load(); }
    Events entered;
    Gate   hold;

private:
    static int on_commit(void* self) {
        auto* hook = static_cast<CommitHook*>(self);
        ++hook->commits_;
        if (hook->hold_next_.exchange(false)) {
            hook->entered.note();
            hook->hold.wait();
        }
        hook->returned_ = true;
        return hook->fail_next_.exchange(false) ? 1 : 0;
    }
    std::atomic<bool> returned_{false};
    sqlite3*          db_ = nullptr;
    std::atomic<int>  commits_{0};
    std::atomic<bool> hold_next_{false};
    std::atomic<bool> fail_next_{false};
};

struct QueueFixture {
    explicit QueueFixture(SQLiteProgramTransitionStore::Options options = queued_options(), std::size_t threads = 1)
        : dir("neograph-sqlite-v3-queue-"), callers(threads),
          store(std::make_shared<SQLiteProgramTransitionStore>(dir.file("store.db"), options)) {}
    detail::PublicationQueue& queue() { return SqliteStoreShadowAccess::publication_queue(*store); }
    sqlite3* db() { return SqliteStoreShadowAccess::database_handle(*store); }

    neograph::graph::test_support::UniqueTempDir dir;
    AsyncCallers                                 callers;
    Store                                        store;
};

// Holds the drain before it takes its first batch, until opened.
struct HeldFirstBatch {
    std::atomic<bool> hold{true};
    Events            reached;
    Gate              gate;
    void operator()(std::size_t) {
        if (!hold.exchange(false)) return;
        reached.note();
        gate.wait();
    }
};

// ---------------------------------------------------------------------------------------------------------------------

TEST(SqliteV3Queue, ACapOfZeroIsRefused) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-queue-caps-");
    EXPECT_THROW(SQLiteProgramTransitionStore(dir.file("a.db"), queued_options(0, 1)), std::invalid_argument);
    EXPECT_THROW(SQLiteProgramTransitionStore(dir.file("b.db"), queued_options(1, 0)), std::invalid_argument);
}

TEST(SqliteV3Queue, ALonePublicationIsTakenAtOnceAndCommitsAlone) {
    QueueFixture         f;
    CommitHook           commits(f.db());
    const HookThreadsEnd end(f.callers, [&] {
        commits.detach();
        f.store.reset();
    });
    f.callers.start(publish_call(f.store, mv3::first_pub("run-alone", mv3::solo_budget(), 10)));
    ASSERT_TRUE(f.callers.wait_finished(1));
    const auto outcome = f.callers.outcome(0);
    EXPECT_FALSE(outcome.error);
    EXPECT_EQ(outcome.result, std::optional<Result>(Result::Published));
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{1, 1}}));
    EXPECT_EQ(commits.commits(), 1);
}

// Publications queued while the drain is held before its first batch: one transaction, one COMMIT, arrival order.
TEST(SqliteV3Queue, PublicationsQueuedWhileTheDrainIsHeldShareOneCommitInArrivalOrder) {
    QueueFixture f;
    ASSERT_EQ(f.store->compare_publish_sync(kQueueOwner, "", 1, mv3::first_pub("par-q", wide_parent_budget(), 10)),
              Result::Published);
    HeldFirstBatch            held;
    Events                    visible;
    PublicationQueueTestHooks hooks;
    hooks.before_batch = [&](std::size_t queued) { held(queued); };
    hooks.visible      = [&] { visible.note(); };
    f.queue().set_hooks(hooks);
    CommitHook           commits(f.db());
    const HookThreadsEnd end(f.callers, [&] {
        commits.detach();
        f.store.reset();
    });
    auto                 strand = f.callers.strand();
    for (int i = 0; i < 3; ++i)
        f.callers.start_on(strand, publish_call(f.store, spawn_of("child-q" + std::to_string(i), "par-q", 20 + i)));
    ASSERT_TRUE(held.reached.wait_for(1));
    ASSERT_TRUE(visible.wait_for(3));
    held.gate.open();
    ASSERT_TRUE(f.callers.wait_finished(3));
    for (std::size_t i = 0; i < 3; ++i) {
        EXPECT_FALSE(f.callers.outcome(i).error) << i;
        EXPECT_EQ(f.callers.outcome(i).result, std::optional<Result>(Result::Published)) << i;
    }
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{3, 1}}));
    EXPECT_EQ(commits.commits(), 1);
    const auto rows = f.store->load_child_relations_sync(kQueueOwner, "par-q", false);
    ASSERT_EQ(rows.size(), 3U);
    for (std::size_t i = 0; i < 3; ++i) EXPECT_EQ(rows[i].data().child.child_run_id, "child-q" + std::to_string(i));
    EXPECT_FALSE(held.gate.timed_out());
}

// Publications queued while a batch is inside its COMMIT form the next batch together.
TEST(SqliteV3Queue, PublicationsQueuedDuringACommitFormTheNextBatch) {
    QueueFixture f;
    ASSERT_EQ(f.store->compare_publish_sync(kQueueOwner, "", 1, mv3::first_pub("par-c", wide_parent_budget(), 10)),
              Result::Published);
    Events                    visible;
    PublicationQueueTestHooks hooks;
    hooks.visible = [&] { visible.note(); };
    f.queue().set_hooks(hooks);
    CommitHook commits(f.db());
    commits.hold_next();
    const HookThreadsEnd end(f.callers, [&] {
        commits.detach();
        f.store.reset();
    });
    f.callers.start(publish_call(f.store, spawn_of("child-c0", "par-c", 20)));
    ASSERT_TRUE(commits.entered.wait_for(1));
    auto strand = f.callers.strand();
    f.callers.start_on(strand, publish_call(f.store, spawn_of("child-c1", "par-c", 21)));
    f.callers.start_on(strand, publish_call(f.store, spawn_of("child-c2", "par-c", 22)));
    ASSERT_TRUE(visible.wait_for(3));
    commits.hold.open();
    ASSERT_TRUE(f.callers.wait_finished(3));
    for (std::size_t i = 0; i < 3; ++i) EXPECT_EQ(f.callers.outcome(i).result, std::optional<Result>(Result::Published));
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{1, 1}, {2, 1}}));
    EXPECT_EQ(commits.commits(), 2);
}

// No caller of a batch is answered before its COMMIT returned: the COMMIT is held, and no caller has finished.
TEST(SqliteV3Queue, NoCallerIsAnsweredBeforeTheSharedCommit) {
    QueueFixture f(queued_options(), 2);
    ASSERT_EQ(f.store->compare_publish_sync(kQueueOwner, "", 1, mv3::first_pub("par-n", wide_parent_budget(), 10)),
              Result::Published);
    HeldFirstBatch            held;
    Events                    visible;
    CommitHook                commits(f.db());
    std::atomic<bool>         answered_before_commit{false};
    PublicationQueueTestHooks hooks;
    hooks.before_batch = [&](std::size_t queued) { held(queued); };
    hooks.visible      = [&] { visible.note(); };
    hooks.post         = [&] {
        if (!commits.returned()) answered_before_commit = true;
    };
    f.queue().set_hooks(hooks);
    commits.hold_next();
    const HookThreadsEnd end(f.callers, [&] {
        commits.detach();
        f.store.reset();
    });
    f.callers.start(publish_call(f.store, spawn_of("child-n0", "par-n", 20)));
    f.callers.start(publish_call(f.store, spawn_of("child-n1", "par-n", 21)));
    ASSERT_TRUE(held.reached.wait_for(1));
    ASSERT_TRUE(visible.wait_for(2));
    held.gate.open();
    ASSERT_TRUE(commits.entered.wait_for(1));
    commits.hold.open();
    ASSERT_TRUE(f.callers.wait_finished(2));
    EXPECT_EQ(f.callers.finished(), 2U);
    for (std::size_t i = 0; i < 2; ++i) EXPECT_EQ(f.callers.outcome(i).result, std::optional<Result>(Result::Published));
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{2, 1}}));
    EXPECT_FALSE(answered_before_commit.load()) << "a caller was answered before the shared COMMIT";
}

// A failed COMMIT answers every caller of the batch with its error, and nothing is published.
TEST(SqliteV3Queue, AFailedCommitAnswersEveryCallerOfTheBatchWithItsError) {
    QueueFixture f;
    ASSERT_EQ(f.store->compare_publish_sync(kQueueOwner, "", 1, mv3::first_pub("par-f", wide_parent_budget(), 10)),
              Result::Published);
    HeldFirstBatch            held;
    Events                    visible;
    PublicationQueueTestHooks hooks;
    hooks.before_batch = [&](std::size_t queued) { held(queued); };
    hooks.visible      = [&] { visible.note(); };
    f.queue().set_hooks(hooks);
    CommitHook commits(f.db());
    commits.fail_next();
    const HookThreadsEnd end(f.callers, [&] {
        commits.detach();
        f.store.reset();
    });
    for (int i = 0; i < 3; ++i) f.callers.start(publish_call(f.store, spawn_of("child-f" + std::to_string(i), "par-f", 20 + i)));
    ASSERT_TRUE(held.reached.wait_for(1));
    ASSERT_TRUE(visible.wait_for(3));
    held.gate.open();
    ASSERT_TRUE(f.callers.wait_finished(3));
    for (std::size_t i = 0; i < 3; ++i) {
        EXPECT_TRUE(f.callers.outcome(i).error) << i;
        EXPECT_FALSE(f.callers.outcome(i).result.has_value()) << i;
    }
    EXPECT_TRUE(f.store->load_child_relations_sync(kQueueOwner, "par-f", false).empty());
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{3, 1}}));
}

// The member cap splits what is queued into batches; the byte cap of 1 takes every publication alone (the first of a
// batch is taken whatever its size).
TEST(SqliteV3Queue, TheCapsSplitABatchAndTheFirstPublicationIsTakenWhateverItsSize) {
    for (const auto& [options, expected] :
         {std::pair{queued_options(2), BatchSizes{{2, 2}}}, std::pair{queued_options(64, 1), BatchSizes{{1, 4}}}}) {
        QueueFixture f(options);
        ASSERT_EQ(f.store->compare_publish_sync(kQueueOwner, "", 1, mv3::first_pub("par-cap", wide_parent_budget(), 10)),
                  Result::Published);
        HeldFirstBatch            held;
        Events                    visible;
        PublicationQueueTestHooks hooks;
        hooks.before_batch = [&](std::size_t queued) { held(queued); };
        hooks.visible      = [&] { visible.note(); };
        f.queue().set_hooks(hooks);
        const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });
        auto                 strand = f.callers.strand();
        for (int i = 0; i < 4; ++i)
            f.callers.start_on(strand, publish_call(f.store, spawn_of("child-cap" + std::to_string(i), "par-cap", 20 + i)));
        ASSERT_TRUE(held.reached.wait_for(1));
        ASSERT_TRUE(visible.wait_for(4));
        held.gate.open();
        ASSERT_TRUE(f.callers.wait_finished(4));
        for (std::size_t i = 0; i < 4; ++i)
            EXPECT_EQ(f.callers.outcome(i).result, std::optional<Result>(Result::Published)) << i;
        EXPECT_EQ(f.queue().batch_sizes(), expected);
    }
}

// A batch ends before a run that would repeat; that publication waits for the next batch, and publishes on the head
// the first one wrote.
TEST(SqliteV3Queue, ABatchEndsBeforeARunThatWouldRepeat) {
    QueueFixture f;
    const auto   run = mv3::first_pub("run-rep", mv3::solo_budget(), 10);
    ASSERT_EQ(f.store->compare_publish_sync(kQueueOwner, "", 1, run), Result::Published);
    const auto                second = mv3::next_pub(run, 20);
    const auto                third  = mv3::next_pub(second, 30);
    HeldFirstBatch            held;
    Events                    visible;
    PublicationQueueTestHooks hooks;
    hooks.before_batch = [&](std::size_t queued) { held(queued); };
    hooks.visible      = [&] { visible.note(); };
    f.queue().set_hooks(hooks);
    const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });
    auto                 strand = f.callers.strand();
    f.callers.start_on(strand, publish_call(f.store, second, run.journal_record.id));
    f.callers.start_on(strand, publish_call(f.store, mv3::first_pub("run-other", mv3::solo_budget(), 21)));
    f.callers.start_on(strand, publish_call(f.store, third, second.journal_record.id));
    ASSERT_TRUE(held.reached.wait_for(1));
    ASSERT_TRUE(visible.wait_for(3));
    held.gate.open();
    ASSERT_TRUE(f.callers.wait_finished(3));
    for (std::size_t i = 0; i < 3; ++i) EXPECT_EQ(f.callers.outcome(i).result, std::optional<Result>(Result::Published));
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{1, 1}, {2, 1}}));
    EXPECT_EQ(f.store->latest_sync(kQueueOwner, "run-rep")->id, third.journal_record.id);
}

// The drain clears "in flight" under the queue's lock when it finds the queue empty, so a publication queued right
// after that starts it again instead of waiting for a drain that has stopped.
TEST(SqliteV3Queue, APublicationQueuedRightAfterTheDrainWentIdleIsStillPublished) {
    QueueFixture              f;
    Events                    idle;
    PublicationQueueTestHooks hooks;
    hooks.idle = [&] { idle.note(); };
    f.queue().set_hooks(hooks);
    const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });
    f.callers.start(publish_call(f.store, mv3::first_pub("run-idle-a", mv3::solo_budget(), 10)));
    ASSERT_TRUE(idle.wait_for(1));
    f.callers.start(publish_call(f.store, mv3::first_pub("run-idle-b", mv3::solo_budget(), 11)));
    ASSERT_TRUE(f.callers.wait_finished(2));
    EXPECT_EQ(f.callers.outcome(1).result, std::optional<Result>(Result::Published));
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{1, 2}}));
}

// Lesson 1: a publication queued while the drain waits is taken as soon as it is in the queue; the thread that queued
// it, held right after the queue's lock was released, has nothing left to do for it.
TEST(SqliteV3Queue, APublicationQueuedWhileTheDrainWaitsIsTakenWithNothingMoreFromTheThreadThatQueuedIt) {
    QueueFixture              f(queued_options(), 2);
    Events                    drain_waits;
    Events                    enqueued;
    Events                    held;
    std::atomic<bool>         hold_next{false};
    std::atomic<bool>         answered_while_held{false};
    PublicationQueueTestHooks hooks;
    hooks.enqueued = [&] { enqueued.note(); };
    hooks.waiting  = [&] { drain_waits.note(); };
    hooks.visible  = [&] {
        if (!hold_next.exchange(false)) return;
        held.note();
        answered_while_held = f.callers.wait_finished(2);
    };
    f.queue().set_hooks(hooks);
    const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });
    f.callers.start(publish_call(f.store, mv3::first_pub("run-wake-a", mv3::solo_budget(), 10)));
    ASSERT_TRUE(f.callers.wait_finished(1));
    ASSERT_TRUE(enqueued.wait_for(1));
    ASSERT_TRUE(drain_waits.wait_for(1));
    hold_next = true;
    f.callers.start(publish_call(f.store, mv3::first_pub("run-wake-b", mv3::solo_budget(), 11)));
    ASSERT_TRUE(held.wait_for(1));
    ASSERT_TRUE(f.callers.wait_finished(2)) << "the publication was not answered while its queuing thread was held";
    ASSERT_TRUE(enqueued.wait_for(2));
    EXPECT_TRUE(answered_while_held.load())
        << "the publication waited for the thread that queued it to wake the drain after the unlock";
    EXPECT_EQ(f.callers.outcome(1).result, std::optional<Result>(Result::Published));
}

// Lesson 1: a caller may destroy the store as soon as its publication was answered, on another thread of its
// executor, while the thread that queued it has not yet returned: that thread then touches nothing of the store.
TEST(SqliteV3Queue, TheLastCallerMayDestroyTheStoreBeforeTheThreadThatQueuedItsPublicationReturns) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-queue-early-destroy-");
    const std::string                                  path = dir.file("store.db");
    AsyncCallers                                       callers(2);
    auto store = std::make_shared<SQLiteProgramTransitionStore>(path, queued_options());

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
    PublicationQueueTestHooks    hooks;
    hooks.enqueued = [&] { enqueued.note(); };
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
        if (queuing_thread_released.load() && std::this_thread::get_id() == queuing_thread.load())
            store_code_after_release.fetch_add(1);
    };
    hooks.closing = [&] { destroyed.note(); };
    SqliteStoreShadowAccess::publication_queue(*store).set_hooks(hooks);
    const HookThreadsEnd end(callers, [&] { store.reset(); });

    // The first call reaches the store through a raw pointer, so that only the second call's frame shares the store.
    SQLiteProgramTransitionStore* const raw = store.get();
    callers.start([raw]() -> asio::awaitable<Result> {
        co_return co_await raw->compare_publish(kQueueOwner, "", 1, mv3::first_pub("run-early-a", mv3::solo_budget(), 10));
    });
    ASSERT_TRUE(callers.wait_finished(1));
    ASSERT_TRUE(enqueued.wait_for(1));
    ASSERT_TRUE(drain_idle.wait_for(1));

    hold_next_visible = true;
    callers.start(publish_call(store, mv3::first_pub("run-early-b", mv3::solo_budget(), 11)));
    ASSERT_TRUE(held.wait_for(1));
    store.reset();  // the second call's frame now holds the only reference
    drain_release.open();
    ASSERT_TRUE(callers.wait_finished(2));
    ASSERT_TRUE(destroyed.wait_for(1)) << "the caller did not destroy the store while the queuing thread was held";
    queuing_release.open();
    ASSERT_TRUE(enqueued.wait_for(2)) << "the queuing thread did not return";
    EXPECT_EQ(store_code_after_release.load(), 0U)
        << "the thread that queued the publication ran store code after the store was destroyed";
    EXPECT_EQ(callers.outcome(1).result, std::optional<Result>(Result::Published));
    EXPECT_FALSE(drain_release.timed_out());
    EXPECT_FALSE(queuing_release.timed_out());
    callers.join();
    SQLiteProgramTransitionStore reopened(path, queued_options());
    EXPECT_TRUE(reopened.load_sync(kQueueOwner, "run-early-b").has_value());
}

// Lesson 2: what a queued publication carries, and the error it is answered with, are released on its caller's side,
// never on the drain's thread: the block of the publication's events and an error whose destructor records its thread.
struct ErrorLife {
    std::atomic<int>             live{0};
    std::atomic<std::thread::id> last_destroyed_on{};
};
struct ThreadRecordingError final : std::runtime_error {
    explicit ThreadRecordingError(std::shared_ptr<ErrorLife> life)
        : std::runtime_error("a fault of the test"), life_(std::move(life)) {
        ++life_->live;
    }
    ThreadRecordingError(const ThreadRecordingError& other) : std::runtime_error(other), life_(other.life_) {
        ++life_->live;
    }
    ~ThreadRecordingError() override {
        if (--life_->live == 0) life_->last_destroyed_on = std::this_thread::get_id();
    }
    std::shared_ptr<ErrorLife> life_;
};

TEST(SqliteV3Queue, WhatAQueuedPublicationCarriesIsReleasedOnItsCallersSideNeverOnTheDrains) {
    QueueFixture                 f;
    std::atomic<std::thread::id> drain_thread{};
    auto                         error_life = std::make_shared<ErrorLife>();
    PublicationQueueTestHooks    hooks;
    hooks.before_batch = [&](std::size_t) { drain_thread = std::this_thread::get_id(); };
    f.queue().set_hooks(hooks);
    const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });

    // A publication whose events' block is watched: the frame that queued it frees it.
    auto publication = mv3::first_pub("run-owned", mv3::solo_budget(), 10);
    ASSERT_FALSE(publication.events.empty());
    queue_allocations::watched = static_cast<void*>(publication.events.data());
    f.callers.start(publish_call(f.store, std::move(publication)));
    ASSERT_TRUE(f.callers.wait_finished(1));
    f.callers.join();  // every frame of the callers has ended
    EXPECT_NE(queue_allocations::freed_by.load(), std::thread::id{}) << "the publication's block was not freed";
    EXPECT_NE(queue_allocations::freed_by.load(), drain_thread.load()) << "the publication was released on the drain";

    // A batch error thrown on the drain's thread (inside the batch's write): the last reference to it ends on a
    // caller's side, when the callers' records of it end with the scope.
    std::atomic<std::thread::id> second_drain{};
    {
        QueueFixture              g;
        PublicationQueueTestHooks second_hooks;
        second_hooks.before_batch = [&](std::size_t) { second_drain = std::this_thread::get_id(); };
        g.queue().set_hooks(second_hooks);
        const HookThreadsEnd second_end(g.callers, [&] { g.store.reset(); });
        SqliteStoreShadowAccess::set_next_before_cas_hook(
            *g.store, [error_life](sqlite3*) { throw ThreadRecordingError(error_life); });
        g.callers.start(publish_call(g.store, mv3::first_pub("run-faulted", mv3::solo_budget(), 10)));
        ASSERT_TRUE(g.callers.wait_finished(1));
        EXPECT_TRUE(g.callers.outcome(0).error);
    }
    EXPECT_EQ(error_life->live.load(), 0);
    EXPECT_NE(error_life->last_destroyed_on.load(), std::thread::id{});
    EXPECT_NE(error_life->last_destroyed_on.load(), second_drain.load()) << "the error was released on the drain";
}

// Lesson 3: destroying the store waits for the batch in flight (held inside its COMMIT), which keeps its answers, and
// answers what is still queued with the closed error. The callers reach the store through a raw pointer, so that the
// test's reference is the last.
TEST(SqliteV3Queue, DestroyingTheStoreWaitsForTheBatchInFlightAndAnswersTheQueuedWithTheClosedError) {
    QueueFixture f;
    ASSERT_EQ(f.store->compare_publish_sync(kQueueOwner, "", 1, mv3::first_pub("par-d", wide_parent_budget(), 10)),
              Result::Published);
    Events                    visible;
    Events                    closing;
    PublicationQueueTestHooks hooks;
    hooks.visible = [&] { visible.note(); };
    hooks.closing = [&] { closing.note(); };
    f.queue().set_hooks(hooks);
    CommitHook commits(f.db());
    commits.hold_next();
    std::atomic<bool> destroyed{false};
    std::thread       destroyer;
    const HookThreadsEnd end(f.callers, [&] {
        commits.hold.open();
        if (destroyer.joinable()) destroyer.join();
        if (f.store) {
            commits.detach();
            f.store.reset();
        } else {
            commits.forget();
        }
    });
    SQLiteProgramTransitionStore* const raw  = f.store.get();
    const auto                          call = [raw](std::string child, std::int64_t time) {
        return [raw, child = std::move(child), time]() -> asio::awaitable<Result> {
            co_return co_await raw->compare_publish(kQueueOwner, "", 1, spawn_of(child, "par-d", time));
        };
    };
    f.callers.start(call("child-d0", 20));
    ASSERT_TRUE(commits.entered.wait_for(1));
    auto strand = f.callers.strand();
    f.callers.start_on(strand, call("child-d1", 21));
    f.callers.start_on(strand, call("child-d2", 22));
    ASSERT_TRUE(visible.wait_for(3));
    destroyer = std::thread([&] {
        Store last = std::move(f.store);
        last.reset();
        destroyed = true;
    });
    ASSERT_TRUE(closing.wait_for(1));
    EXPECT_FALSE(destroyed.load()) << "the store's destruction did not wait for the batch in flight";
    commits.hold.open();
    ASSERT_TRUE(f.callers.wait_finished(3));
    destroyer.join();
    commits.forget();  // the store closed its connection
    EXPECT_TRUE(destroyed.load());
    EXPECT_EQ(f.callers.outcome(0).result, std::optional<Result>(Result::Published));
    for (std::size_t i = 1; i < 3; ++i) {
        const auto outcome = f.callers.outcome(i);
        bool       closed  = false;
        try {
            if (outcome.error) std::rethrow_exception(outcome.error);
        } catch (const ProgramTransitionStoreClosed&) {
            closed = true;
        } catch (...) {
        }
        EXPECT_TRUE(closed) << i << ": a queued publication was not answered with the closed error";
    }
    SQLiteProgramTransitionStore reopened(f.dir.file("store.db"), queued_options());
    EXPECT_EQ(reopened.load_child_relations_sync(kQueueOwner, "par-d", false).size(), 1U);
}

// Lesson 3: a publication that arrives while the store closes is answered with the closed error and starts nothing.
TEST(SqliteV3Queue, APublicationArrivingWhileTheStoreClosesIsAnsweredClosedAndStartsNothing) {
    QueueFixture                        f;
    SQLiteProgramTransitionStore* const raw = f.store.get();
    std::atomic<std::size_t>            starts{0};
    std::atomic<bool>                   closing_now{false};
    std::optional<CallOutcome>          late;
    PublicationQueueTestHooks           hooks;
    hooks.start   = [&] {
        if (closing_now.load()) starts.fetch_add(1);
    };
    hooks.closing = [&] {
        closing_now = true;
        const auto index = f.callers.start([raw]() -> asio::awaitable<Result> {
            co_return co_await raw->compare_publish(kQueueOwner, "", 1, mv3::first_pub("run-late", mv3::solo_budget(), 30));
        });
        if (f.callers.wait_finished(index + 1)) late = f.callers.outcome(index);
    };
    f.queue().set_hooks(hooks);
    const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });
    f.callers.start([raw]() -> asio::awaitable<Result> {
        co_return co_await raw->compare_publish(kQueueOwner, "", 1, mv3::first_pub("run-before-close", mv3::solo_budget(), 10));
    });
    ASSERT_TRUE(f.callers.wait_finished(1));
    f.store.reset();  // the destructor runs the closing hook on this thread
    ASSERT_TRUE(late.has_value()) << "the publication made during the close was not answered";
    bool closed = false;
    try {
        if (late->error) std::rethrow_exception(late->error);
    } catch (const ProgramTransitionStoreClosed&) {
        closed = true;
    } catch (...) {
    }
    EXPECT_TRUE(closed) << "the publication made during the close was not answered with the closed error";
    EXPECT_EQ(starts.load(), 0U) << "a publication made during the close started the drain";
}

// Without the option: no queue and no thread, and an asynchronous publication makes the statements and the
// allocations of the synchronous call made inline in a coroutine. Both are paths of one build: this says nothing of
// what the path costs against an earlier build.
TEST(SqliteV3Queue, WithoutTheOptionAnAsynchronousPublicationMakesTheStatementsAndAllocationsOfTheSynchronousCall) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-queue-absent-");
    SQLiteProgramTransitionStore::Options               plain;
    plain.write_format = 3;
    SQLiteProgramTransitionStore through(dir.file("a.db"), plain);
    SQLiteProgramTransitionStore before(dir.file("b.db"), plain);
    EXPECT_FALSE(SqliteStoreShadowAccess::has_publication_queue(through));
    SQLiteProgramTransitionStore::Options format_two = queued_options();
    format_two.write_format                          = 2;
    SQLiteProgramTransitionStore older(dir.file("c.db"), format_two);
    EXPECT_FALSE(SqliteStoreShadowAccess::has_publication_queue(older)) << "a format-2 store has a queue";

    const auto measure = [](std::function<asio::awaitable<Result>()> call) {
        asio::io_context io;
        std::optional<Result> result;
        queue_allocations::count    = 0;
        queue_allocations::counting = true;
        asio::co_spawn(io, call(), [&](std::exception_ptr, Result value) { result = value; });
        io.run();
        queue_allocations::counting = false;
        EXPECT_EQ(result, std::optional<Result>(Result::Published));
        return queue_allocations::count.load();
    };
    // Warm both stores and the coroutine machinery up with one publication each, then measure the next.
    // Match the length class of "run-absent" so thread-local string pools warm up before measurement.
    for (auto* store : {&through, &before})
        ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, mv3::first_pub("run-warm-0", mv3::solo_budget(), 5)),
                  Result::Published);
    const auto publication = mv3::first_pub("run-absent", mv3::solo_budget(), 10);
    SqliteStoreShadowAccess::reset_statement_count(through);
    SqliteStoreShadowAccess::reset_statement_count(before);
    const auto through_allocations = measure([&]() -> asio::awaitable<Result> {
        co_return co_await through.compare_publish(kQueueOwner, "", 1, publication);
    });
    const auto before_allocations = measure([&]() -> asio::awaitable<Result> {
        // The synchronous body inline in a coroutine, as compare_publish runs it for a store that does not offload.
        co_return co_await [&]() -> asio::awaitable<Result> {
            co_return before.compare_publish_sync(kQueueOwner, "", 1, publication);
        }();
    });
    EXPECT_EQ(SqliteStoreShadowAccess::statement_count(through), SqliteStoreShadowAccess::statement_count(before));
    EXPECT_EQ(through_allocations, before_allocations);
}

// The synchronous API is not queued: a publication through run_to_completion (InlineStoreCalls) completes at once on
// its thread while the drain is held before its batch; queued, it would wait for the held drain.
TEST(SqliteV3Queue, TheSynchronousApiIsNotQueued) {
    QueueFixture              f;
    HeldFirstBatch            held;
    PublicationQueueTestHooks hooks;
    hooks.before_batch = [&](std::size_t queued) { held(queued); };
    f.queue().set_hooks(hooks);
    const HookThreadsEnd end(f.callers, [&] {
        held.gate.open();
        f.store.reset();
    });
    f.callers.start(publish_call(f.store, mv3::first_pub("run-held", mv3::solo_budget(), 10)));
    ASSERT_TRUE(held.reached.wait_for(1));
    const auto result = detail::run_to_completion(
        f.store->compare_publish(kQueueOwner, "", 1, mv3::first_pub("run-inline", mv3::solo_budget(), 11)),
        "test synchronous publication");
    EXPECT_FALSE(held.gate.is_open() || held.gate.timed_out()) << "the synchronous publication waited for the drain";
    EXPECT_EQ(result, Result::Published);
    EXPECT_EQ(f.store->compare_publish_sync(kQueueOwner, "", 1, mv3::first_pub("run-sync", mv3::solo_budget(), 12)),
              Result::Published);
    held.gate.open();
    ASSERT_TRUE(f.callers.wait_finished(1));
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{1, 1}})) << "a synchronous publication was queued";
}


// A queued publication is prepared once (the checks before any state is read and its vouched text), on its caller's
// thread: the batch does not prepare it again. The answers and the stored bytes equal those of the same calls through
// the public batch call, which prepares each member itself.
TEST(SqliteV3Queue, AQueuedPublicationIsPreparedOnceAndAnsweredAsThePublicBatchAnswersIt) {
    QueueFixture f;
    SQLiteProgramTransitionStore::Options plain_options;
    plain_options.write_format = 3;
    SQLiteProgramTransitionStore plain(f.dir.file("plain.db"), plain_options);
    const auto                   parent = mv3::first_pub("par-p", wide_parent_budget(), 10);
    ASSERT_EQ(f.store->compare_publish_sync(kQueueOwner, "", 1, parent), Result::Published);
    ASSERT_EQ(plain.compare_publish_sync(kQueueOwner, "", 1, parent), Result::Published);
    const auto calls = [&] {
        std::vector<std::pair<std::string, ProgramTransitionPublication>> out;
        for (int i = 0; i < 3; ++i) out.emplace_back("", spawn_of("child-p" + std::to_string(i), "par-p", 20 + i));
        out.emplace_back(mv3::digest('9'), mv3::next_pub(parent, 30));  // refused inside the transaction
        return out;
    };
    HeldFirstBatch            held;
    Events                    visible;
    PublicationQueueTestHooks hooks;
    hooks.before_batch = [&](std::size_t queued) { held(queued); };
    hooks.visible      = [&] { visible.note(); };
    f.queue().set_hooks(hooks);
    const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });
    const auto           before = SqliteStoreShadowAccess::publication_preparations(*f.store);
    auto                 strand = f.callers.strand();
    for (auto& [head, publication] : calls()) f.callers.start_on(strand, publish_call(f.store, publication, head));
    ASSERT_TRUE(held.reached.wait_for(1));
    ASSERT_TRUE(visible.wait_for(4));
    held.gate.open();
    ASSERT_TRUE(f.callers.wait_finished(4));
    EXPECT_EQ(SqliteStoreShadowAccess::publication_preparations(*f.store) - before, 4U)
        << "a queued publication was prepared more than once";
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{4, 1}}));

    std::vector<ProgramPublicationCall> public_calls;
    for (auto& [head, publication] : calls())
        public_calls.push_back(ProgramPublicationCall{kQueueOwner, head, 1, std::move(publication), std::nullopt, std::nullopt});
    const auto oracle = plain.compare_publish_batch_sync(std::move(public_calls));
    ASSERT_EQ(oracle.size(), 4U);
    for (std::size_t i = 0; i < 4; ++i) {
        const auto outcome = f.callers.outcome(i);
        EXPECT_EQ(static_cast<bool>(outcome.error), static_cast<bool>(oracle[i].error)) << i;
        if (!oracle[i].error) EXPECT_EQ(outcome.result, std::optional<Result>(oracle[i].result)) << i;
    }
    EXPECT_EQ(layout_of(*f.store), layout_of(plain)) << "the queue wrote other bytes than the public batch call";
}

// A publication refused before any state is read (here: a fence of 0) is answered on its caller's thread and never
// queued: no drain starts for it.
TEST(SqliteV3Queue, APublicationRefusedBeforeAnyStateIsReadIsAnsweredOnItsCallersThreadAndNeverQueued) {
    QueueFixture         f;
    const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });
    const Store          store = f.store;
    f.callers.start([store]() -> asio::awaitable<Result> {
        co_return co_await store->compare_publish(kQueueOwner, "", 0, mv3::first_pub("run-fence-0", mv3::solo_budget(), 10));
    });
    ASSERT_TRUE(f.callers.wait_finished(1));
    EXPECT_EQ(f.callers.outcome(0).result, std::optional<Result>(Result::Conflict));
    EXPECT_FALSE(f.queue().drain_started()) << "a publication refused before any state is read started the drain";
    EXPECT_TRUE(f.queue().batch_sizes().empty());
}

// ---------------------------------------------------------------------------------------------------------------------
// The queue against the serial order: every answer and every stored row equal those of the same calls made one by one,
// in the order the queue took them, on a second store without a queue.
// ---------------------------------------------------------------------------------------------------------------------

SQLiteProgramTransitionStore::Options plain_options() {
    SQLiteProgramTransitionStore::Options options;
    options.write_format = 3;
    return options;
}

ProgramPublicationCall call_of(ProgramTransitionPublication publication, std::string expected_head = "") {
    return ProgramPublicationCall{kQueueOwner, std::move(expected_head), 1, std::move(publication), std::nullopt,
                                  std::nullopt};
}

ProgramPublicationMemberResult member_of(const CallOutcome& outcome) {
    ProgramPublicationMemberResult member;
    if (outcome.result) member.result = *outcome.result;
    member.error = outcome.error;
    return member;
}

std::function<asio::awaitable<Result>()> publish_call_of(Store store, ProgramPublicationCall call) {
    return publish_call(std::move(store), std::move(call.publication), std::move(call.expected_journal_head));
}

// The journal id of each publication as the queue receives it and as the drain takes it, both under the queue's lock.
struct QueueOrder {
    explicit QueueOrder(std::size_t publications) {
        arrived.reserve(publications);
        taken.reserve(publications);
    }
    void hook_into(PublicationQueueTestHooks& hooks) {
        hooks.queued = [this](const ProgramPublicationCall& call) {
            std::lock_guard lock(mutex);
            arrived.push_back(call.publication.journal_record.id);
        };
        hooks.taken = [this](const ProgramPublicationCall& call) {
            std::lock_guard lock(mutex);
            taken.push_back(call.publication.journal_record.id);
            if (batches.empty()) batches.push_back(0);
            ++batches.back();
        };
    }
    // From the drain's seam before each batch: what it takes from now on is the next batch.
    void next_batch() {
        std::lock_guard lock(mutex);
        batches.push_back(0);
    }
    // The size of each batch the drain took, in the order it ran them.
    std::vector<std::size_t> batch_sizes() {
        std::lock_guard          lock(mutex);
        std::vector<std::size_t> sizes;
        for (const auto size : batches) {
            if (size != 0) sizes.push_back(size);
        }
        return sizes;
    }
    std::pair<std::vector<std::string>, std::vector<std::string>> read() {
        std::lock_guard lock(mutex);
        return {arrived, taken};
    }

    std::mutex               mutex;
    std::vector<std::string> arrived;
    std::vector<std::string> taken;
    std::vector<std::size_t> batches;
};

// Callers on several threads, each making its publications one after another, publish through the queue: two that race
// for the same head of a shared run, spawns that compete for fewer child slots than there are spawns, and a run of each
// caller's own. The drain takes the publications in the order they arrived; every answer (with its reason) and every
// stored row equal those of the same calls made one by one, in that order, on a second store.
TEST(SqliteV3Queue, ConcurrentCallersGetTheAnswersAndStoredRowsOfTheOrderTheQueueTookMadeOneByOne) {
    constexpr std::size_t kCallers = 8;
    constexpr std::size_t kSteps   = 6;  // the publications of a caller's own run
    QueueFixture          f(queued_options(), 4);
    SQLiteProgramTransitionStore plain(f.dir.file("plain.db"), plain_options());

    RunBudget limited          = wide_parent_budget();
    limited.max_total_children = kCallers - 2;  // two spawns are refused; which two depends on the order
    const auto parent          = mv3::first_pub("par-o", limited, 10);
    const auto shared          = mv3::first_pub("run-shared", mv3::solo_budget(), 11);
    for (auto* store : {static_cast<SQLiteProgramTransitionStore*>(f.store.get()), &plain}) {
        ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, parent), Result::Published);
        ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, shared), Result::Published);
    }

    // Each caller's calls in its own order. The first two callers start with a publication on the shared run's head:
    // both are queued while the drain is held, so they are candidates of one batch (which ends before the second).
    std::vector<std::vector<ProgramPublicationCall>> plans(kCallers);
    std::map<std::string, ProgramPublicationCall>   by_id;
    std::map<std::string, std::string>              kind_by_id;
    std::size_t                                     publications = 0;
    for (std::size_t c = 0; c < kCallers; ++c) {
        const auto tag  = std::to_string(c);
        const auto time = static_cast<std::int64_t>(c);
        auto&      plan = plans[c];
        if (c < 2) {
            plan.push_back(call_of(mv3::next_pub(shared, 300 + time), shared.journal_record.id));
            kind_by_id[plan.back().publication.journal_record.id] = "shared";
        }
        plan.push_back(call_of(spawn_of("child-o" + tag, "par-o", 100 + time)));
        kind_by_id[plan.back().publication.journal_record.id] = "spawn";
        auto own = mv3::first_pub("run-o" + tag, mv3::solo_budget(), 200 + time);
        plan.push_back(call_of(own));
        for (std::size_t s = 1; s < kSteps; ++s) {
            auto next = mv3::next_pub(own, 200 + time + 10 * static_cast<std::int64_t>(s));
            plan.push_back(call_of(next, own.journal_record.id));
            own = std::move(next);
        }
        for (const auto& call : plan) ASSERT_TRUE(by_id.emplace(call.publication.journal_record.id, call).second);
        publications += plan.size();
    }
    // One more caller keeps two publications of its own run in flight, in order (one strand): both are queued while the
    // drain is held, and a batch ends between them.
    const auto pair_first = mv3::first_pub("run-pair", mv3::solo_budget(), 400);
    plans.push_back({call_of(pair_first)});
    plans.push_back({call_of(mv3::next_pub(pair_first, 410), pair_first.journal_record.id)});
    for (std::size_t p = kCallers; p < plans.size(); ++p) {
        for (const auto& call : plans[p]) ASSERT_TRUE(by_id.emplace(call.publication.journal_record.id, call).second);
        publications += plans[p].size();
    }

    QueueOrder                order(publications);
    HeldFirstBatch            held;
    Events                    visible;
    PublicationQueueTestHooks hooks;
    order.hook_into(hooks);
    hooks.before_batch = [&](std::size_t queued) {
        order.next_batch();
        held(queued);
    };
    hooks.visible      = [&] { visible.note(); };
    f.queue().set_hooks(hooks);
    std::mutex                         answers_mutex;
    std::map<std::string, CallOutcome> answers;
    const HookThreadsEnd               end(f.callers, [&] { f.store.reset(); });
    const auto caller_of = [&](const std::vector<ProgramPublicationCall>& calls) {
        return [store = f.store, plan = calls, &answers, &answers_mutex]() -> asio::awaitable<Result> {
            for (auto call : plan) {
                const auto  id = call.publication.journal_record.id;
                CallOutcome outcome;
                try {
                    outcome.result = co_await store->compare_publish(call.owner_scope, call.expected_journal_head,
                                                                     call.expected_fence, std::move(call.publication));
                } catch (...) {
                    outcome.error = std::current_exception();
                }
                outcome.done = true;
                std::lock_guard lock(answers_mutex);
                answers[id] = outcome;
            }
            co_return Result::Published;
        };
    };
    for (std::size_t c = 0; c < kCallers; ++c) f.callers.start(caller_of(plans[c]));
    auto pair_strand = f.callers.strand();
    for (std::size_t p = kCallers; p < plans.size(); ++p) f.callers.start_on(pair_strand, caller_of(plans[p]));
    ASSERT_TRUE(held.reached.wait_for(1));
    ASSERT_TRUE(visible.wait_for(plans.size())) << "every caller's first publication is queued";
    held.gate.open();
    ASSERT_TRUE(f.callers.wait_finished(plans.size()));

    const auto [arrived, taken] = order.read();
    ASSERT_EQ(arrived.size(), publications);
    EXPECT_EQ(taken, arrived) << "the drain did not take the publications in the order they arrived";
    const auto sizes = order.batch_sizes();
    ASSERT_FALSE(sizes.empty());
    BatchSizes counted;
    for (const auto size : sizes) ++counted[size];
    EXPECT_EQ(f.queue().batch_sizes(), counted) << "the queue's record differs from the batches the drain took";
    EXPECT_GT(*std::max_element(sizes.begin(), sizes.end()), 1U) << "no two publications shared a transaction";
    // The batches are consecutive slices of the order taken; none publishes a run twice.
    std::size_t start = 0;
    for (const auto size : sizes) {
        std::set<std::string> runs;
        for (std::size_t i = start; i < start + size && i < taken.size(); ++i)
            EXPECT_TRUE(runs.insert(by_id.at(taken[i]).publication.run_record.run_id()).second)
                << "a batch publishes run " << by_id.at(taken[i]).publication.run_record.run_id() << " twice";
        start += size;
    }
    EXPECT_EQ(start, taken.size());
    std::map<std::size_t, std::size_t> histogram;
    for (const auto size : sizes) ++histogram[size];
    std::cout << "batch sizes (size: count):";
    for (const auto& [size, count] : histogram) std::cout << ' ' << size << ": " << count;
    std::cout << " (" << sizes.size() << " transactions for " << publications << " publications)\n";

    std::vector<ProgramPublicationCall> serial;
    for (const auto& id : taken) serial.push_back(by_id.at(id));
    const auto  oracle          = serial_results(plain, std::move(serial));
    std::size_t refused_spawns  = 0;
    std::size_t refused_racers  = 0;
    for (std::size_t i = 0; i < taken.size(); ++i) {
        CallOutcome outcome;
        {
            std::lock_guard lock(answers_mutex);
            outcome = answers.at(taken[i]);
        }
        EXPECT_EQ(answer_of(member_of(outcome)), answer_of(oracle[i])) << "publication " << i << " " << taken[i];
        const bool refused = oracle[i].error || oracle[i].result != Result::Published;
        if (refused && kind_by_id[taken[i]] == "spawn") ++refused_spawns;
        if (refused && kind_by_id[taken[i]] == "shared") ++refused_racers;
    }
    EXPECT_EQ(refused_spawns, 2U) << "the spawns did not compete";
    EXPECT_EQ(refused_racers, 1U) << "the two callers did not race for the shared head";
    EXPECT_EQ(layout_of(*f.store), layout_of(plain));
    EXPECT_EQ(header_and_profiles_of(*f.store), header_and_profiles_of(plain));
    EXPECT_EQ(kept_of(*f.store), kept_of(plain));
}

// ---------------------------------------------------------------------------------------------------------------------
// Takeovers take the store's lock outside any batch; a batch never contains one.
// ---------------------------------------------------------------------------------------------------------------------

ProgramTransitionPublication parent_with_lineage(const std::string& run_id, RunBudget budget = wide_parent_budget()) {
    auto parent = mv3::first_pub(run_id, budget, 10);
    mv3::attach_initial_lineage(parent);
    return parent;
}

// A spawn queued (held before its batch) when its parent is taken over: the takeover runs at once, and the spawn,
// planned under the parent's earlier fence, is answered Conflict, as when it is made after the takeover.
TEST(SqliteV3Queue, ASpawnQueuedBeforeATakeoverOfItsParentIsAnsweredAsOneMadeAfterIt) {
    QueueFixture                 f;
    SQLiteProgramTransitionStore plain(f.dir.file("plain.db"), plain_options());
    const auto                   parent = parent_with_lineage("par-t");
    for (auto* store : {static_cast<SQLiteProgramTransitionStore*>(f.store.get()), &plain})
        ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, parent), Result::Published);
    HeldFirstBatch            held;
    Events                    visible;
    PublicationQueueTestHooks hooks;
    hooks.before_batch = [&](std::size_t queued) { held(queued); };
    hooks.visible      = [&] { visible.note(); };
    f.queue().set_hooks(hooks);
    const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });
    const auto           spawn = call_of(spawn_of("child-t0", "par-t", 20));
    f.callers.start(publish_call_of(f.store, spawn));
    ASSERT_TRUE(held.reached.wait_for(1));
    ASSERT_TRUE(visible.wait_for(1));
    // The drain waits before its batch and holds no lock of the store: the takeover is decided now.
    ASSERT_EQ(f.store->compare_publish_takeover_sync(kQueueOwner, "par-t", parent.journal_record.id, 1),
              Result::Published);
    held.gate.open();
    ASSERT_TRUE(f.callers.wait_finished(1));

    ASSERT_EQ(plain.compare_publish_takeover_sync(kQueueOwner, "par-t", parent.journal_record.id, 1), Result::Published);
    const auto oracle = serial_results(plain, {spawn});
    EXPECT_EQ(answer_of(member_of(f.callers.outcome(0))), answer_of(oracle[0]));
    EXPECT_EQ(f.callers.outcome(0).result, std::optional<Result>(Result::Conflict));
    EXPECT_EQ(layout_of(*f.store), layout_of(plain));
}

// A wave of four spawns split over two batches, with the parent taken over while the drain is between them: the first
// half is published, the second half (planned under the earlier fence) refused Conflict, as one by one with the
// takeover at the same place.
TEST(SqliteV3Queue, AWaveSplitAroundATakeoverBetweenTwoBatchesPublishesItsFirstHalfAndRefusesItsSecond) {
    QueueFixture                 f;
    SQLiteProgramTransitionStore plain(f.dir.file("plain.db"), plain_options());
    const auto                   parent = parent_with_lineage("par-w");
    for (auto* store : {static_cast<SQLiteProgramTransitionStore*>(f.store.get()), &plain})
        ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, parent), Result::Published);
    std::atomic<int>          batches{0};
    HeldFirstBatch            first;
    Events                    second_reached;
    Gate                      second_gate;
    Events                    visible;
    PublicationQueueTestHooks hooks;
    hooks.before_batch = [&](std::size_t queued) {
        const int n = ++batches;
        if (n == 1) first(queued);
        if (n == 2) {
            second_reached.note();
            second_gate.wait();
        }
    };
    hooks.visible = [&] { visible.note(); };
    f.queue().set_hooks(hooks);
    CommitHook           commits(f.db());
    const HookThreadsEnd end(f.callers, [&] {
        commits.detach();
        f.store.reset();
    });
    std::vector<ProgramPublicationCall> wave;
    for (int i = 0; i < 4; ++i) wave.push_back(call_of(spawn_of("child-w" + std::to_string(i), "par-w", 20 + i)));
    auto strand = f.callers.strand();
    f.callers.start_on(strand, publish_call_of(f.store, wave[0]));
    f.callers.start_on(strand, publish_call_of(f.store, wave[1]));
    ASSERT_TRUE(first.reached.wait_for(1));
    ASSERT_TRUE(visible.wait_for(2));
    commits.hold_next();
    first.gate.open();
    ASSERT_TRUE(commits.entered.wait_for(1)) << "the first batch did not reach its COMMIT";
    f.callers.start_on(strand, publish_call_of(f.store, wave[2]));
    f.callers.start_on(strand, publish_call_of(f.store, wave[3]));
    ASSERT_TRUE(visible.wait_for(4));
    commits.hold.open();
    ASSERT_TRUE(second_reached.wait_for(1)) << "the drain did not come between the two batches";
    ASSERT_EQ(f.store->compare_publish_takeover_sync(kQueueOwner, "par-w", parent.journal_record.id, 1),
              Result::Published);
    second_gate.open();
    ASSERT_TRUE(f.callers.wait_finished(4));
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{2, 2}}));

    auto oracle = serial_results(plain, {wave[0], wave[1]});
    ASSERT_EQ(plain.compare_publish_takeover_sync(kQueueOwner, "par-w", parent.journal_record.id, 1), Result::Published);
    for (auto& member : serial_results(plain, {wave[2], wave[3]})) oracle.push_back(std::move(member));
    const std::vector<std::optional<Result>> expected{Result::Published, Result::Published, Result::Conflict,
                                                      Result::Conflict};
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(answer_of(member_of(f.callers.outcome(i))), answer_of(oracle[i])) << i;
        EXPECT_EQ(f.callers.outcome(i).result, expected[i]) << i;
    }
    EXPECT_EQ(layout_of(*f.store), layout_of(plain));
    EXPECT_FALSE(second_gate.timed_out());
}

// A takeover made from another thread while a batch is open (from inside its first member's write) waits for the
// store's lock, which the batch holds until its COMMIT returned: the batch's members are published under the earlier
// fence, and the takeover is decided after that COMMIT.
TEST(SqliteV3Queue, ATakeoverMadeWhileABatchIsOpenIsDecidedAfterTheBatchsCommit) {
    QueueFixture f(queued_options(), 2);
    const auto   parent = parent_with_lineage("par-x");
    ASSERT_EQ(f.store->compare_publish_sync(kQueueOwner, "", 1, parent), Result::Published);
    HeldFirstBatch            held;
    Events                    visible;
    Events                    takeover_progress;  // the takeover waits for the store's lock, or it has ended
    std::optional<Result>     takeover_result;
    std::exception_ptr        takeover_error;
    std::atomic<int>          commits_when_decided{-1};
    std::thread               takeover;
    PublicationQueueTestHooks hooks;
    hooks.before_batch = [&](std::size_t queued) { held(queued); };
    hooks.visible      = [&] { visible.note(); };
    f.queue().set_hooks(hooks);
    CommitHook                          commits(f.db());
    SQLiteProgramTransitionStore* const raw = f.store.get();
    const HookThreadsEnd                end(f.callers, [&] {
        if (takeover.joinable()) takeover.join();
        commits.detach();
        if (f.store) SqliteStoreShadowAccess::set_store_lock_wait_hook(*f.store, {});
        f.store.reset();
    });
    SqliteStoreShadowAccess::set_store_lock_wait_hook(*f.store, [&] { takeover_progress.note(); });
    SqliteStoreShadowAccess::set_next_before_cas_hook(*f.store, [&, raw](sqlite3*) {
        takeover = std::thread([&, raw] {
            try {
                takeover_result = raw->compare_publish_takeover_sync(kQueueOwner, "par-x", parent.journal_record.id, 1);
            } catch (...) {
                takeover_error = std::current_exception();
            }
            commits_when_decided = commits.commits();
            takeover_progress.note();
        });
        (void)takeover_progress.wait_for(1);
    });
    auto strand = f.callers.strand();
    f.callers.start_on(strand, publish_call(f.store, spawn_of("child-x0", "par-x", 20)));
    f.callers.start_on(strand, publish_call(f.store, spawn_of("child-x1", "par-x", 21)));
    ASSERT_TRUE(held.reached.wait_for(1));
    ASSERT_TRUE(visible.wait_for(2));
    held.gate.open();
    ASSERT_TRUE(f.callers.wait_finished(2));
    if (takeover.joinable()) takeover.join();

    for (std::size_t i = 0; i < 2; ++i)
        EXPECT_EQ(f.callers.outcome(i).result, std::optional<Result>(Result::Published)) << i;
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{2, 1}}));
    EXPECT_FALSE(takeover_error) << "the takeover ran inside the batch's transaction";
    EXPECT_EQ(takeover_result, std::optional<Result>(Result::Published));
    EXPECT_EQ(commits_when_decided.load(), 2) << "the takeover was not decided after the batch's COMMIT";
    const auto stored = f.store->load_sync(kQueueOwner, "par-x");
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(stored->continuation().fence, 2U);
    EXPECT_EQ(f.store->load_child_relations_sync(kQueueOwner, "par-x", false).size(), 2U);
}

// ---------------------------------------------------------------------------------------------------------------------
// Refusals and errors inside one batch.
// ---------------------------------------------------------------------------------------------------------------------

// Runs `calls` through the queue as one batch (queued while the drain is held, in this order) and returns the answers.
// `before_release` runs once they are all queued, before the drain is let go.
std::vector<CallOutcome> run_as_one_batch(QueueFixture& f, const std::vector<ProgramPublicationCall>& calls,
                                          const std::function<void()>& before_release = {}) {
    // The hooks own what they use, so it lives as long as any thread that can still call them.
    const auto                held    = std::make_shared<HeldFirstBatch>();
    const auto                visible = std::make_shared<Events>();
    PublicationQueueTestHooks hooks;
    hooks.before_batch = [held](std::size_t queued) { (*held)(queued); };
    hooks.visible      = [visible] { visible->note(); };
    f.queue().set_hooks(hooks);
    std::vector<CallOutcome> out;
    auto                     strand = f.callers.strand();
    const auto               first  = f.callers.finished();
    for (const auto& call : calls) f.callers.start_on(strand, publish_call_of(f.store, call));
    EXPECT_TRUE(held->reached.wait_for(1));
    EXPECT_TRUE(visible->wait_for(calls.size()));
    if (before_release) before_release();
    held->gate.open();
    EXPECT_TRUE(f.callers.wait_finished(first + calls.size()));
    for (std::size_t i = 0; i < calls.size(); ++i) out.push_back(f.callers.outcome(first + i));
    return out;
}

// A refusal that depended on an earlier member of its batch (the parent's last child slot taken by that member), then
// a failed COMMIT: every member gets the COMMIT's error, the refused one too, and nothing is stored.
TEST(SqliteV3Queue, AFailedCommitGivesItsErrorAlsoToAMemberRefusedBecauseOfAnEarlierMember) {
    QueueFixture                 f;
    SQLiteProgramTransitionStore plain(f.dir.file("plain.db"), plain_options());
    RunBudget                    one_slot = wide_parent_budget();
    one_slot.max_total_children           = 1;
    const auto parent                     = mv3::first_pub("par-f2", one_slot, 10);
    for (auto* store : {static_cast<SQLiteProgramTransitionStore*>(f.store.get()), &plain})
        ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, parent), Result::Published);
    const std::vector<ProgramPublicationCall> calls{call_of(spawn_of("child-f2a", "par-f2", 20)),
                                                    call_of(spawn_of("child-f2b", "par-f2", 21))};
    const auto oracle = serial_results(plain, calls);
    ASSERT_EQ(answer_of(oracle[0]), answer_of(ProgramPublicationMemberResult{Result::Published, nullptr}));
    ASSERT_NE(answer_of(oracle[1]), answer_of(oracle[0])) << "the second spawn does not depend on the first";

    CommitHook           commits(f.db());
    const HookThreadsEnd end(f.callers, [&] {
        commits.detach();
        f.store.reset();
    });
    const auto answers = run_as_one_batch(f, calls, [&] { commits.fail_next(); });
    ASSERT_EQ(answers.size(), 2U);
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_TRUE(answers[i].error) << i << ": answered " << answer_of(member_of(answers[i]));
        EXPECT_FALSE(answers[i].result.has_value()) << i;
    }
    EXPECT_EQ(answer_of(member_of(answers[0])), answer_of(member_of(answers[1])))
        << "the refused member was not given the COMMIT's error";
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{2, 1}}));
    EXPECT_TRUE(f.store->load_child_relations_sync(kQueueOwner, "par-f2", false).empty());
}

// Two parents in one batch: a spawn refused under the first (its last child slot is taken) leaves the spawn under the
// second published, as one by one.
TEST(SqliteV3Queue, ARefusalUnderOneParentLeavesTheOtherParentsSpawnOfTheSameBatchPublished) {
    QueueFixture                 f;
    SQLiteProgramTransitionStore plain(f.dir.file("plain.db"), plain_options());
    RunBudget                    one_slot = wide_parent_budget();
    one_slot.max_total_children           = 1;
    const auto full                       = mv3::first_pub("par-a6", one_slot, 10);
    const auto open                       = mv3::first_pub("par-b6", wide_parent_budget(), 11);
    const auto first_child                = spawn_of("child-a6-0", "par-a6", 15);
    for (auto* store : {static_cast<SQLiteProgramTransitionStore*>(f.store.get()), &plain}) {
        ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, full), Result::Published);
        ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, open), Result::Published);
        ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, first_child), Result::Published);
    }
    const std::vector<ProgramPublicationCall> calls{call_of(spawn_of("child-a6-1", "par-a6", 20)),
                                                    call_of(spawn_of("child-b6-0", "par-b6", 21))};
    const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });
    const auto           answers = run_as_one_batch(f, calls);
    const auto           oracle  = serial_results(plain, calls);
    ASSERT_EQ(answers.size(), 2U);
    for (std::size_t i = 0; i < 2; ++i) EXPECT_EQ(answer_of(member_of(answers[i])), answer_of(oracle[i])) << i;
    EXPECT_NE(answer_of(oracle[0]), answer_of(oracle[1])) << "the first spawn was not refused";
    EXPECT_EQ(answers[1].result, std::optional<Result>(Result::Published));
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{2, 1}}));
    EXPECT_EQ(layout_of(*f.store), layout_of(plain));
}

// An error of the batch raised at its second member's write (after the first member's savepoint was released), over
// two parents: both members get it, and nothing of either is stored.
TEST(SqliteV3Queue, ABatchErrorOverTwoParentsAnswersBothWithItAndStoresNothingOfEither) {
    QueueFixture f;
    const auto   first_parent  = mv3::first_pub("par-a9", wide_parent_budget(), 10);
    const auto   second_parent = mv3::first_pub("par-b9", wide_parent_budget(), 11);
    ASSERT_EQ(f.store->compare_publish_sync(kQueueOwner, "", 1, first_parent), Result::Published);
    ASSERT_EQ(f.store->compare_publish_sync(kQueueOwner, "", 1, second_parent), Result::Published);
    const auto                                before = layout_of(*f.store);
    const std::vector<ProgramPublicationCall> calls{call_of(spawn_of("child-a9", "par-a9", 20)),
                                                    call_of(spawn_of("child-b9", "par-b9", 21))};
    SQLiteProgramTransitionStore* const       raw = f.store.get();
    std::atomic<int>                          cas_calls{0};
    const HookThreadsEnd                      end(f.callers, [&] { f.store.reset(); });
    // The first member's hook arms the second member's, which throws.
    SqliteStoreShadowAccess::set_next_before_cas_hook(*f.store, [raw, &cas_calls](sqlite3*) {
        ++cas_calls;
        SqliteStoreShadowAccess::set_next_before_cas_hook(*raw, [&cas_calls](sqlite3*) {
            ++cas_calls;
            throw std::runtime_error("a fault of the test at the second member's write");
        });
    });
    const auto answers = run_as_one_batch(f, calls);
    ASSERT_EQ(answers.size(), 2U);
    EXPECT_EQ(cas_calls.load(), 2) << "the fault was not raised at the second member";
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_TRUE(answers[i].error) << i;
        EXPECT_FALSE(answers[i].result.has_value()) << i;
    }
    EXPECT_EQ(answer_of(member_of(answers[0])), answer_of(member_of(answers[1])));
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{2, 1}}));
    EXPECT_EQ(layout_of(*f.store), before) << "a member of a failed batch left rows";
}

// A failed COMMIT on SQLite is a rollback (the commit hook's refusal here): nothing of the batch reached the log, so
// the exact same call made again through the queue is published.
TEST(SqliteV3Queue, TheExactRetryOfAPublicationWhoseCommitFailedIsPublishedThroughTheQueue) {
    QueueFixture         f;
    CommitHook           commits(f.db());
    const HookThreadsEnd end(f.callers, [&] {
        commits.detach();
        f.store.reset();
    });
    const auto call = call_of(mv3::first_pub("run-retry", mv3::solo_budget(), 10));
    commits.fail_next();
    f.callers.start(publish_call_of(f.store, call));
    ASSERT_TRUE(f.callers.wait_finished(1));
    EXPECT_TRUE(f.callers.outcome(0).error);
    EXPECT_FALSE(f.store->load_sync(kQueueOwner, "run-retry").has_value());
    f.callers.start(publish_call_of(f.store, call));
    ASSERT_TRUE(f.callers.wait_finished(2));
    EXPECT_FALSE(f.callers.outcome(1).error);
    EXPECT_EQ(f.callers.outcome(1).result, std::optional<Result>(Result::Published));
    const auto latest = f.store->latest_sync(kQueueOwner, "run-retry");
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, call.publication.journal_record.id);
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{1, 2}}));
}

// ---------------------------------------------------------------------------------------------------------------------
// A caller whose execution context ends while its publication is queued.
// ---------------------------------------------------------------------------------------------------------------------

struct NoteWhenDestroyed {
    Events& events;
    ~NoteWhenDestroyed() { events.note(); }
};

asio::awaitable<int> publish_once(Store store, ProgramTransitionPublication publication, Events& frame_ended) {
    const NoteWhenDestroyed note{frame_ended};
    (void)co_await store->compare_publish(kQueueOwner, "", 1, std::move(publication));
    co_return 0;
}

// A caller on a HostLoop whose loop is destroyed while its publication is queued: the loop destroys the caller's frame
// on the host's thread. The publication was queued, so it is still committed and its answer is dropped; what it carries
// is released off the drain's thread: by the thread of the next publication, or, when none comes, by the thread that
// destroys the store.
void check_a_publication_whose_host_loop_is_destroyed_while_it_is_queued(bool next_publication_releases_it) {
    const auto                   handoffs_before = async::detail::LoopHandoff::active_count();
    QueueFixture                 f;
    std::atomic<std::thread::id> drain_thread{};
    std::atomic<std::thread::id> next_publication_thread{};
    HeldFirstBatch               held;
    Events                       visible;
    Events                       enqueued;
    Events                       idle;
    Events                       frame_ended;
    PublicationQueueTestHooks    hooks;
    hooks.before_batch = [&](std::size_t queued) {
        drain_thread = std::this_thread::get_id();
        held(queued);
    };
    // The second publication's queuing thread: it releases what the queue kept after this seam and before `enqueued`.
    hooks.visible = [&] {
        if (visible.count() == 1) next_publication_thread = std::this_thread::get_id();
        visible.note();
    };
    hooks.enqueued = [&] { enqueued.note(); };
    hooks.idle     = [&] { idle.note(); };
    f.queue().set_hooks(hooks);
    auto                 host = std::make_shared<neograph::host_test::ManualExecutor>();
    const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });

    auto publication = mv3::first_pub("run-loop-gone", mv3::solo_budget(), 10);
    ASSERT_FALSE(publication.events.empty());
    queue_allocations::freed_by = std::thread::id{};
    queue_allocations::watched  = static_cast<void*>(publication.events.data());
    {
        async::HostLoop loop(host);
        loop.spawn(publish_once(f.store, std::move(publication), frame_ended), [](std::exception_ptr, int) {});
        ASSERT_TRUE(host->run_until([&] { return visible.count() >= 1; })) << "the publication was not queued";
        ASSERT_TRUE(held.reached.wait_for(1));
    }
    // The loop destroyed the caller's frame (on this thread, the host's).
    ASSERT_TRUE(host->run_until([&] { return frame_ended.count() >= 1; })) << "the caller's frame was not destroyed";
    EXPECT_EQ(queue_allocations::freed_by.load(), std::thread::id{}) << "the queued publication was released early";
    held.gate.open();
    ASSERT_TRUE(idle.wait_for(1));
    EXPECT_TRUE(f.store->load_sync(kQueueOwner, "run-loop-gone").has_value()) << "the queued publication was not committed";
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{1, 1}}));
    EXPECT_NE(queue_allocations::freed_by.load(), drain_thread.load())
        << "the publication of a destroyed frame was released on the drain's thread";
    if (next_publication_releases_it) {
        EXPECT_EQ(queue_allocations::freed_by.load(), std::thread::id{}) << "released before the next publication";
        f.callers.start(publish_call(f.store, mv3::first_pub("run-after-loop-gone", mv3::solo_budget(), 11)));
        ASSERT_TRUE(f.callers.wait_finished(1));
        ASSERT_TRUE(enqueued.wait_for(2)) << "the next publication's queuing did not end";
        EXPECT_EQ(f.callers.outcome(0).result, std::optional<Result>(Result::Published));
        EXPECT_EQ(queue_allocations::freed_by.load(), next_publication_thread.load())
            << "the next publication's thread did not release what the queue kept";
    } else {
        f.store.reset();  // the store's destruction ends the drain and releases what it kept
        EXPECT_EQ(queue_allocations::freed_by.load(), std::this_thread::get_id())
            << "the store's destruction did not release what the queue kept";
    }
    EXPECT_NE(queue_allocations::freed_by.load(), std::thread::id{}) << "the publication was never released";
    EXPECT_NE(queue_allocations::freed_by.load(), drain_thread.load())
        << "the publication of a destroyed frame was released on the drain's thread";
    EXPECT_EQ(async::detail::LoopHandoff::active_count(), handoffs_before);
    EXPECT_FALSE(held.gate.timed_out());
}

TEST(SqliteV3Queue, APublicationWhoseHostLoopIsDestroyedWhileItIsQueuedIsCommittedAndReleasedOffTheDrain) {
    check_a_publication_whose_host_loop_is_destroyed_while_it_is_queued(false);
}

TEST(SqliteV3Queue, APublicationWhoseHostLoopIsDestroyedWhileItIsQueuedIsReleasedByTheNextPublicationsThread) {
    check_a_publication_whose_host_loop_is_destroyed_while_it_is_queued(true);
}

// What a host-given object reports when it is destroyed, and whether that was on the host's thread.
struct HostObjectProbe {
    std::atomic<int> destroyed{0};
    std::atomic<int> destroyed_on_host{0};
    std::thread::id  host = std::this_thread::get_id();
    void note() {
        ++destroyed;
        if (std::this_thread::get_id() == host) ++destroyed_on_host;
    }
};

struct HostObjectSentinel {
    explicit HostObjectSentinel(HostObjectProbe* p) noexcept : probe(p) {}
    HostObjectSentinel(const HostObjectSentinel&)            = delete;
    HostObjectSentinel& operator=(const HostObjectSentinel&) = delete;
    ~HostObjectSentinel() { probe->note(); }
    HostObjectProbe* probe;
};

// Forwards every call to `inner` and reports its own destruction.
class DestructionTrackingExecutor final : public sp::runtime::Executor {
public:
    DestructionTrackingExecutor(neograph::host_test::ManualExecutor* inner, HostObjectProbe* probe) noexcept
        : inner_(inner), probe_(probe) {}
    ~DestructionTrackingExecutor() override { probe_->note(); }

    void post(Task task) override { inner_->post(std::move(task)); }
    Timer schedule(sp::runtime::SteadyTime at, Task task) override { return inner_->schedule(at, std::move(task)); }
    void cancel(Timer timer) noexcept override { inner_->cancel(timer); }
    sp::runtime::SteadyTime now() const noexcept override { return inner_->now(); }
    sp::runtime::WallTime wall_now() const noexcept override { return inner_->wall_now(); }
    bool in_thread() const noexcept override { return inner_->in_thread(); }
    bool host_pumped() const noexcept override { return inner_->host_pumped(); }
    void shutdown() noexcept override { inner_->shutdown(); }

private:
    neograph::host_test::ManualExecutor* inner_;
    HostObjectProbe*                     probe_;
};

// A HostLoop destroyed while its publication is queued: the drain answers the publication later, on its own thread,
// and its handoff's reference may be the last one to what is left of the loop. The loop released the host executor
// and Options::on_error before ~HostLoop() returned, on the host's thread, so the drain destroys neither.
TEST(SqliteV3Queue, AHostLoopDestroyedWhileItsPublicationIsQueuedReleasesWhatTheHostGaveOnTheHostsThread) {
    const auto                handoffs_before = async::detail::LoopHandoff::active_count();
    QueueFixture              f;
    HeldFirstBatch            held;
    Events                    visible;
    Events                    idle;
    Events                    frame_ended;
    PublicationQueueTestHooks hooks;
    hooks.before_batch = [&](std::size_t queued) { held(queued); };
    hooks.visible      = [&] { visible.note(); };
    hooks.idle         = [&] { idle.note(); };
    f.queue().set_hooks(hooks);
    neograph::host_test::ManualExecutor driver;
    HostObjectProbe                     executor_probe;
    HostObjectProbe                     on_error_probe;
    const HookThreadsEnd                end(f.callers, [&] { f.store.reset(); });
    {
        auto executor          = std::make_shared<DestructionTrackingExecutor>(&driver, &executor_probe);
        auto on_error_sentinel = std::make_shared<HostObjectSentinel>(&on_error_probe);
        async::HostLoop::Options options;
        options.on_error = [on_error_sentinel = std::move(on_error_sentinel)](std::exception_ptr) {};
        async::HostLoop loop(std::move(executor), std::move(options));
        loop.spawn(publish_once(f.store, mv3::first_pub("run-loop-gone-host-objects", mv3::solo_budget(), 10),
                                frame_ended),
                   [](std::exception_ptr, int) {});
        ASSERT_TRUE(driver.run_until([&] { return visible.count() >= 1; })) << "the publication was not queued";
        ASSERT_TRUE(held.reached.wait_for(1));
        EXPECT_EQ(executor_probe.destroyed.load(), 0);
        EXPECT_EQ(on_error_probe.destroyed.load(), 0);
    }
    const int executor_destroyed_by_loop = executor_probe.destroyed.load();
    const int on_error_destroyed_by_loop = on_error_probe.destroyed.load();
    ASSERT_TRUE(driver.run_until([&] { return frame_ended.count() >= 1; })) << "the caller's frame was not destroyed";
    held.gate.open();
    ASSERT_TRUE(idle.wait_for(1));
    f.store.reset();  // ends the drain
    EXPECT_EQ(executor_destroyed_by_loop, 1) << "~HostLoop() released the host executor before returning";
    EXPECT_EQ(on_error_destroyed_by_loop, 1) << "~HostLoop() released Options::on_error before returning";
    EXPECT_EQ(executor_probe.destroyed.load(), 1);
    EXPECT_EQ(executor_probe.destroyed_on_host.load(), 1) << "the host executor was destroyed off the host's thread";
    EXPECT_EQ(on_error_probe.destroyed.load(), 1);
    EXPECT_EQ(on_error_probe.destroyed_on_host.load(), 1) << "Options::on_error was destroyed off the host's thread";
    EXPECT_EQ(async::detail::LoopHandoff::active_count(), handoffs_before);
    EXPECT_FALSE(held.gate.timed_out());
}

// A caller that is not on a HostLoop: its io_context is stopped while its publication is queued (its frame keeps work
// on the context, which must outlive the call) and destroyed after the answer was posted. The posted answer is
// destroyed with the context, and with it the caller's frame and its publication, on the thread that destroys it.
TEST(SqliteV3Queue, APublicationWhoseContextIsStoppedWhileItIsQueuedIsCommittedAndReleasedWhereTheContextGoes) {
    QueueFixture                 f;
    std::atomic<std::thread::id> drain_thread{};
    HeldFirstBatch               held;
    Events                       visible;
    Events                       idle;
    Events                       frame_ended;
    PublicationQueueTestHooks    hooks;
    hooks.before_batch = [&](std::size_t queued) {
        drain_thread = std::this_thread::get_id();
        held(queued);
    };
    hooks.visible = [&] { visible.note(); };
    hooks.idle    = [&] { idle.note(); };
    f.queue().set_hooks(hooks);
    const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });

    auto publication = mv3::first_pub("run-context-stopped", mv3::solo_budget(), 10);
    ASSERT_FALSE(publication.events.empty());
    queue_allocations::freed_by = std::thread::id{};
    queue_allocations::watched  = static_cast<void*>(publication.events.data());
    bool queued                 = false;
    bool answered               = false;
    {
        asio::io_context io;
        asio::co_spawn(io, publish_once(f.store, std::move(publication), frame_ended), asio::detached);
        std::thread runner([&] { io.run(); });
        queued = visible.wait_for(1) && held.reached.wait_for(1);
        io.stop();
        runner.join();
        held.gate.open();
        answered = idle.wait_for(1);
        EXPECT_EQ(frame_ended.count(), 0U) << "the frame ended although its context was stopped";
        EXPECT_EQ(queue_allocations::freed_by.load(), std::thread::id{}) << "released before the context went";
    }
    ASSERT_TRUE(queued);
    ASSERT_TRUE(answered);
    EXPECT_EQ(frame_ended.count(), 1U) << "the context's destruction did not destroy the caller's frame";
    EXPECT_EQ(queue_allocations::freed_by.load(), std::this_thread::get_id())
        << "the publication was not released by the thread that destroyed the context";
    EXPECT_TRUE(f.store->load_sync(kQueueOwner, "run-context-stopped").has_value());
}

// A caller on a HostLoop whose loop is destroyed while the drain answers its publication: the drain has marked it
// answered and not yet let go of it when the loop destroys the caller's frame on the host's thread. The frame's end
// releases what the publication carries there; the drain lets go of an entry that holds none of it.
TEST(SqliteV3Queue, APublicationWhoseHostLoopIsDestroyedWhileItIsAnsweredIsReleasedOnTheHostsThread) {
    const auto                   handoffs_before = async::detail::LoopHandoff::active_count();
    QueueFixture                 f;
    std::atomic<std::thread::id> drain_thread{};
    std::atomic<bool>            hold_answer{true};
    Events                       visible;
    Events                       answering;
    Gate                         answer_release;
    Events                       idle;
    Events                       frame_ended;
    PublicationQueueTestHooks    hooks;
    hooks.before_batch  = [&](std::size_t) { drain_thread = std::this_thread::get_id(); };
    hooks.visible       = [&] { visible.note(); };
    hooks.answer_marked = [&] {
        if (std::this_thread::get_id() != drain_thread.load() || !hold_answer.exchange(false)) return;
        answering.note();
        answer_release.wait();
    };
    hooks.idle = [&] { idle.note(); };
    f.queue().set_hooks(hooks);
    auto                 host = std::make_shared<neograph::host_test::ManualExecutor>();
    const HookThreadsEnd end(f.callers, [&] {
        answer_release.open();
        f.store.reset();
    });

    auto publication = mv3::first_pub("run-loop-gone-answered", mv3::solo_budget(), 10);
    ASSERT_FALSE(publication.events.empty());
    queue_allocations::freed_by = std::thread::id{};
    queue_allocations::watched  = static_cast<void*>(publication.events.data());
    std::optional<async::HostLoop> loop;
    loop.emplace(host);
    loop->spawn(publish_once(f.store, std::move(publication), frame_ended), [](std::exception_ptr, int) {});
    ASSERT_TRUE(host->run_until([&] { return visible.count() >= 1; })) << "the publication was not queued";
    ASSERT_TRUE(answering.wait_for(1)) << "the drain did not answer the publication";
    // The loop takes the caller's continuation, which the drain has not handed over yet, and destroys the frame.
    loop.reset();
    ASSERT_TRUE(host->run_until([&] { return frame_ended.count() >= 1; })) << "the caller's frame was not destroyed";
    answer_release.open();
    ASSERT_TRUE(idle.wait_for(1));
    EXPECT_NE(queue_allocations::freed_by.load(), std::thread::id{}) << "the publication was never released";
    EXPECT_NE(queue_allocations::freed_by.load(), drain_thread.load())
        << "the publication of a frame destroyed during its answer was released on the drain's thread";
    EXPECT_EQ(queue_allocations::freed_by.load(), std::this_thread::get_id())
        << "the frame's end did not release the publication on the host's thread";
    EXPECT_TRUE(f.store->load_sync(kQueueOwner, "run-loop-gone-answered").has_value());
    EXPECT_EQ(async::detail::LoopHandoff::active_count(), handoffs_before);
    EXPECT_FALSE(answer_release.timed_out());
}

// The record of batch sizes is a count per size: what it holds does not grow with the publications.
TEST(SqliteV3Queue, TheRecordOfBatchSizesDoesNotGrowWithThePublications) {
    QueueFixture         f;
    const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });
    std::size_t          published = 0;
    const auto           publish_alone = [&](std::size_t count) {
        for (std::size_t i = 0; i < count; ++i, ++published) {
            const auto index = f.callers.start(publish_call(
                f.store, mv3::first_pub("run-record-" + std::to_string(published), mv3::solo_budget(), 10)));
            ASSERT_TRUE(f.callers.wait_finished(index + 1));
            ASSERT_EQ(f.callers.outcome(index).result, std::optional<Result>(Result::Published)) << index;
        }
    };
    publish_alone(4);
    const auto after_few = f.queue().batch_size_record_bytes();
    // More transactions than the record holds bytes: a record that keeps anything per transaction has grown past what
    // it held, whatever room it had kept.
    publish_alone(after_few + 4);
    EXPECT_EQ(f.queue().batch_size_record_bytes(), after_few) << "the record of batch sizes grew with the publications";
    EXPECT_EQ(f.queue().batch_sizes(), (BatchSizes{{1, published}}));
}

// A batch call of the test's own: it returns exactly one result fewer than the members it was given, with no spare
// room.
std::vector<ProgramPublicationMemberResult> one_result_fewer(SyncProgramTransitionStore&,
                                                             std::vector<detail::PreparedPublicationCall> members) {
    std::vector<ProgramPublicationMemberResult> results(members.size() - 1,
                                                        ProgramPublicationMemberResult{Result::Published, nullptr});
    results.shrink_to_fit();
    return results;
}

// A batch call that answers another number of members than it was given: every member of the batch gets the one typed
// error, and none is answered from a result that is not its own.
TEST(SqliteV3Queue, ABatchCallThatAnswersFewerMembersThanItWasGivenAnswersEveryMemberWithTheTypedError) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-queue-short-batch-");
    AsyncCallers                                       callers;
    SQLiteProgramTransitionStore                       store(dir.file("store.db"), plain_options());
    detail::PublicationQueue  queue(store, detail::PublicationQueueCaps{64, std::size_t{1} << 24}, &one_result_fewer);
    HeldFirstBatch            held;
    Events                    visible;
    PublicationQueueTestHooks hooks;
    hooks.before_batch = [&](std::size_t queued) { held(queued); };
    hooks.visible      = [&] { visible.note(); };
    queue.set_hooks(hooks);
    const HookThreadsEnd end(callers, [&] {
        held.gate.open();
        queue.close();
    });
    for (int i = 0; i < 2; ++i) {
        callers.start([&queue, i]() {
            return queue.publish(call_of(mv3::first_pub("run-short-" + std::to_string(i), mv3::solo_budget(), 10 + i)));
        });
    }
    ASSERT_TRUE(held.reached.wait_for(1));
    ASSERT_TRUE(visible.wait_for(2));
    held.gate.open();
    ASSERT_TRUE(callers.wait_finished(2));
    for (std::size_t i = 0; i < 2; ++i) {
        const auto outcome  = callers.outcome(i);
        bool       mismatch = false;
        try {
            if (outcome.error) std::rethrow_exception(outcome.error);
        } catch (const detail::PublicationBatchAnswerCountMismatch&) {
            mismatch = true;
        } catch (...) {
        }
        EXPECT_TRUE(mismatch) << i << ": not answered with the typed error of a batch call's answer count";
        EXPECT_FALSE(outcome.result.has_value()) << i;
    }
}

// An allocation of the queue's container fails while a publication is queued: the publication is answered with that
// error, its caller resumes on its own context and its frame ends; the next publication is queued and published.
TEST(SqliteV3Queue, APublicationWhoseQueuingFailsIsAnsweredWithTheErrorAndItsCallerResumes) {
    QueueFixture              f;
    std::atomic<bool>         fail_next_push{true};
    Events                    frame_ended;
    PublicationQueueTestHooks hooks;
    hooks.push = [&] {
        if (fail_next_push.exchange(false)) throw std::bad_alloc();
    };
    f.queue().set_hooks(hooks);
    const HookThreadsEnd end(f.callers, [&] { f.store.reset(); });
    bool                 resumed = false;
    std::exception_ptr   answer;
    bool                 escaped = false;
    {
        asio::io_context io;
        asio::co_spawn(io, publish_once(f.store, mv3::first_pub("run-push-fails", mv3::solo_budget(), 10), frame_ended),
                       [&](std::exception_ptr error, int) {
                           resumed = true;
                           answer  = error;
                       });
        try {
            io.run_for(kEventWaitBound);
        } catch (...) {
            escaped = true;
        }
    }
    EXPECT_FALSE(escaped) << "the error of the queuing escaped the caller's context";
    ASSERT_TRUE(resumed) << "the caller was not resumed";
    bool out_of_memory = false;
    try {
        if (answer) std::rethrow_exception(answer);
    } catch (const std::bad_alloc&) {
        out_of_memory = true;
    } catch (...) {
    }
    EXPECT_TRUE(out_of_memory) << "the caller was not answered with the error of the queuing";
    EXPECT_EQ(frame_ended.count(), 1U) << "the caller's frame did not end";
    EXPECT_FALSE(f.store->load_sync(kQueueOwner, "run-push-fails").has_value());
    f.callers.start(publish_call(f.store, mv3::first_pub("run-after-push-fails", mv3::solo_budget(), 11)));
    ASSERT_TRUE(f.callers.wait_finished(1));
    EXPECT_EQ(f.callers.outcome(0).result, std::optional<Result>(Result::Published));
}

// [8.O-A10] In WAL mode on a file-backed store, reads run on a reader connection and do not block while another thread
// holds the store mutex inside an active write transaction.
TEST(SqliteV3Queue, WalReadsDoNotBlockBehindAConcurrentWriterHoldingTheStoreMutex) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-wal-read-");
    SQLiteProgramTransitionStore::Options              options = plain_options();
    options.journal_mode                                       = SQLiteProgramTransitionStore::JournalMode::Wal;
    auto store = std::make_shared<SQLiteProgramTransitionStore>(dir.file("wal.db"), options);

    const auto parent = mv3::first_pub("par-wal-concurrent", wide_parent_budget(), 10);
    ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, parent), Result::Published);
    const auto child0 = spawn_of("child-wal-0", "par-wal-concurrent", 20);
    ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, child0), Result::Published);

    Events                  in_cas;
    Gate                    release_writer;
    std::mutex              reader_mutex;
    std::condition_variable reader_cv;
    bool                    reader_finished = false;

    std::optional<Result>                              writer_result;
    std::exception_ptr                                 writer_error;
    std::exception_ptr                                 reader_error;
    std::optional<ProgramRunRecord>                    loaded_parent;
    std::optional<ProgramJournalRecord>                loaded_latest;
    std::vector<ProgramChildRelation>                  loaded_children;
    std::thread                                        writer;
    std::thread                                        reader;

    struct CleanupThreads {
        Gate&        gate;
        std::thread& writer;
        std::thread& reader;
        ~CleanupThreads() {
            gate.open();
            if (reader.joinable()) reader.join();
            if (writer.joinable()) writer.join();
        }
    } cleanup{release_writer, writer, reader};

    SqliteStoreShadowAccess::set_next_before_cas_hook(*store, [&](sqlite3*) {
        in_cas.note();
        release_writer.wait();
    });

    writer = std::thread([&] {
        try {
            writer_result = store->compare_publish_sync(
                kQueueOwner, "", 1, spawn_of("child-wal-1", "par-wal-concurrent", 21));
        } catch (...) {
            writer_error = std::current_exception();
        }
    });
    ASSERT_TRUE(in_cas.wait_for(1));

    reader = std::thread([&] {
        try {
            loaded_parent   = store->load_sync(kQueueOwner, "par-wal-concurrent");
            loaded_latest   = store->latest_sync(kQueueOwner, "par-wal-concurrent");
            loaded_children = store->load_child_relations_sync(kQueueOwner, "par-wal-concurrent", false);
        } catch (...) {
            reader_error = std::current_exception();
        }
        {
            std::lock_guard lock(reader_mutex);
            reader_finished = true;
        }
        reader_cv.notify_all();
    });

    bool finished_while_writer_blocked = false;
    {
        std::unique_lock lock(reader_mutex);
        finished_while_writer_blocked =
            reader_cv.wait_for(lock, std::chrono::seconds(5), [&] { return reader_finished; });
    }
    EXPECT_TRUE(finished_while_writer_blocked)
        << "WAL read blocked while concurrent writer held the store mutex inside before_cas";

    release_writer.open();
    if (reader.joinable()) reader.join();
    if (writer.joinable()) writer.join();

    EXPECT_FALSE(release_writer.timed_out());
    EXPECT_FALSE(reader_error);
    EXPECT_FALSE(writer_error);
    EXPECT_EQ(writer_result, std::optional<Result>(Result::Published));
    if (finished_while_writer_blocked) {
        ASSERT_TRUE(loaded_parent.has_value());
        ASSERT_TRUE(loaded_latest.has_value());
        EXPECT_EQ(loaded_latest->id, parent.journal_record.id);
        ASSERT_EQ(loaded_children.size(), 1U);
        EXPECT_EQ(loaded_children[0].data().child.child_run_id, "child-wal-0");
    }
    const auto post_children = store->load_child_relations_sync(kQueueOwner, "par-wal-concurrent", false);
    ASSERT_EQ(post_children.size(), 2U);
    EXPECT_EQ(post_children[0].data().child.child_run_id, "child-wal-0");
    EXPECT_EQ(post_children[1].data().child.child_run_id, "child-wal-1");
}

// [8.O-A10] Four concurrent WAL reader threads + queued writer + external writer freshness + TSan stress.
TEST(SqliteV3Queue, WalMultiReaderPoolHandlesFourConcurrentReadersWithQueuedWriterAndExternalWrites) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-wal-4r-");
    const std::string                                  db_path = dir.file("wal-4r.db");
    SQLiteProgramTransitionStore::Options              options = queued_options();
    options.journal_mode                                       = SQLiteProgramTransitionStore::JournalMode::Wal;
    auto store = std::make_shared<SQLiteProgramTransitionStore>(db_path, options);

    constexpr int                        kRuns  = 4;
    constexpr int                        kSteps = 10;
    std::vector<ProgramTransitionPublication> heads;
    heads.reserve(kRuns);
    for (int r = 0; r < kRuns; ++r) {
        const std::string run_id = "wal-run-" + std::to_string(r);
        auto              pub    = mv3::first_pub(run_id, mv3::solo_budget(), 10 + r);
        pub.events               = {mv3::make_event(run_id, 1, ProgramEventKind::Started,
                                                    ProgramStartedEvent{mv3::solo_budget()}, 10 + r)};
        ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, pub), Result::Published);
        heads.push_back(std::move(pub));
    }

    std::atomic<bool>        stop_readers{false};
    std::vector<std::thread> readers;
    std::mutex               errors_mutex;
    std::vector<std::string> errors;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&, t] {
            std::vector<std::size_t> min_events(kRuns, 1);
            try {
                while (!stop_readers.load(std::memory_order_acquire)) {
                    const int r = (t + static_cast<int>(min_events[0])) % kRuns;
                    const std::string run_id = "wal-run-" + std::to_string(r);
                    const auto run_rec = store->load_sync(kQueueOwner, run_id);
                    const auto latest  = store->latest_sync(kQueueOwner, run_id);
                    const auto events  = store->load_events_sync(kQueueOwner, run_id, 0);
                    if (!run_rec.has_value() || !latest.has_value() || events.size() < min_events[r]) {
                        std::lock_guard lock(errors_mutex);
                        errors.push_back("reader saw missing or regressed state");
                        return;
                    }
                    min_events[r] = events.size();
                }
            } catch (const std::exception& e) {
                std::lock_guard lock(errors_mutex);
                errors.push_back(e.what());
            }
        });
    }

    AsyncCallers callers(2);
    for (int step = 2; step <= kSteps; ++step) {
        std::vector<std::size_t> ids;
        for (int r = 0; r < kRuns; ++r) {
            const std::string run_id = "wal-run-" + std::to_string(r);
            auto              next = mv3::with_run_data(mv3::next_pub(heads[r], 100LL * step + r),
                                                        [&](ProgramRunRecordData& d) { d.event_sequence = step; });
            next.events = {mv3::make_event(run_id, step, ProgramEventKind::Started,
                                          ProgramStartedEvent{mv3::solo_budget()}, 100LL * step + r)};
            ids.push_back(callers.start(publish_call(store, next, heads[r].journal_record.id)));
            heads[r] = std::move(next);
        }
        ASSERT_TRUE(callers.wait_finished(ids.back() + 1));
        for (const auto id : ids) {
            EXPECT_EQ(callers.outcome(id).result, std::optional<Result>(Result::Published));
        }
    }

    stop_readers.store(true, std::memory_order_release);
    for (auto& reader : readers) reader.join();
    EXPECT_TRUE(errors.empty()) << (errors.empty() ? "" : errors.front());

    for (int r = 0; r < kRuns; ++r) {
        const std::string run_id = "wal-run-" + std::to_string(r);
        const auto        latest = store->latest_sync(kQueueOwner, run_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, heads[r].journal_record.id);
        EXPECT_EQ(store->load_events_sync(kQueueOwner, run_id, 0).size(), static_cast<std::size_t>(kSteps));
    }

    // External writer commit on a second connection invalidates logical epoch & caches cleanly.
    {
        SQLiteProgramTransitionStore::Options ext_opts = plain_options();
        ext_opts.journal_mode                          = SQLiteProgramTransitionStore::JournalMode::Wal;
        SQLiteProgramTransitionStore external(db_path, ext_opts);
        auto                         ext_next = mv3::with_run_data(mv3::next_pub(heads[0], 9999),
                                                                   [&](ProgramRunRecordData& d) { d.event_sequence = kSteps + 1; });
        ext_next.events                       = {mv3::make_event("wal-run-0", kSteps + 1, ProgramEventKind::Started,
                                                                  ProgramStartedEvent{mv3::solo_budget()}, 9999)};
        ASSERT_EQ(external.compare_publish_sync(kQueueOwner, heads[0].journal_record.id, 1, ext_next),
                  Result::Published);
        heads[0] = std::move(ext_next);
    }
    const auto refreshed_latest = store->latest_sync(kQueueOwner, "wal-run-0");
    ASSERT_TRUE(refreshed_latest.has_value());
    EXPECT_EQ(refreshed_latest->id, heads[0].journal_record.id);
    EXPECT_EQ(store->load_events_sync(kQueueOwner, "wal-run-0", 0).size(),
              static_cast<std::size_t>(kSteps + 1));
}

// [8.O-A10] Reentrant calls (R->R, R->W, W->R) across separate WAL reader and writer locks are refused cleanly.
TEST(SqliteV3Queue, WalReaderAndWriterRejectAllReentrantCallCombinations) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-wal-reentrant-");
    SQLiteProgramTransitionStore::Options              options = plain_options();
    options.journal_mode                                       = SQLiteProgramTransitionStore::JournalMode::Wal;
    auto store = std::make_shared<SQLiteProgramTransitionStore>(dir.file("reentrant.db"), options);

    const auto p0 = mv3::first_pub("run-reent", mv3::solo_budget(), 10);
    ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, p0), Result::Published);

    enum class ReentryMode { ReadFromRead, WriteFromRead, ReadFromWrite };
    for (const auto mode : {ReentryMode::ReadFromRead, ReentryMode::WriteFromRead, ReentryMode::ReadFromWrite}) {
        bool armed           = true;
        bool saw_reentrant   = false;
        SqliteStoreShadowAccess::set_lock_order_observer(
            *store, [&](const SqliteStoreShadowAccess::LockedRefObservation&) {
                if (!armed) return;
                armed = false;
                try {
                    if (mode == ReentryMode::ReadFromRead || mode == ReentryMode::ReadFromWrite) {
                        (void)store->latest_sync(kQueueOwner, "run-reent");
                    } else {
                        (void)store->compare_publish_sync(kQueueOwner, p0.journal_record.id, 1,
                                                          mv3::next_pub(p0, 20));
                    }
                } catch (const detail::sqlite_v3::SqliteV3Error& err) {
                    if (err.reason() == detail::sqlite_v3::SqliteV3ErrorReason::ReentrantStoreCall) {
                        saw_reentrant = true;
                    } else {
                        throw;
                    }
                }
            });
        if (mode == ReentryMode::ReadFromWrite) {
            EXPECT_EQ(store->compare_publish_sync(kQueueOwner, p0.journal_record.id, 1, mv3::next_pub(p0, 20)),
                      Result::Published);
        } else {
            (void)store->load_sync(kQueueOwner, "run-reent");
        }
        SqliteStoreShadowAccess::clear_lock_order_observer(*store);
        EXPECT_TRUE(saw_reentrant);
    }
}

// [8.O-A10] External WAL commits advance writer_last_raw_dv once without repeated epoch invalidations.
TEST(SqliteV3Queue, WalExternalCommitResetsEpochOnceAndAllowsSubsequentKeptReads) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-wal-ext-epoch-");
    const std::string                                  db_path = dir.file("ext.db");
    SQLiteProgramTransitionStore::Options              options = plain_options();
    options.journal_mode                                       = SQLiteProgramTransitionStore::JournalMode::Wal;
    auto store = std::make_shared<SQLiteProgramTransitionStore>(db_path, options);

    const std::string run_id = "run-ext-sync";
    const auto        p0     = mv3::first_pub(run_id, mv3::parent_budget(), 10);
    ASSERT_EQ(store->compare_publish_sync(kQueueOwner, "", 1, p0), Result::Published);
    const auto child = mv3::child_record("child-ext", mv3::leaf_grant(), run_id, 1, ProgramChildState::Publishing);
    ASSERT_EQ(store->insert_child_relation_sync(kQueueOwner, run_id, 1, child).status,
              ProgramChildRelationStatus::Applied);

    // Warm reader pool & kept caches on initial epoch.
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(store->load_sync(kQueueOwner, run_id).has_value());
        ASSERT_TRUE(store->load_child_relation_head_sync(kQueueOwner, run_id).has_value());
        EXPECT_EQ(store->load_child_relations_sync(kQueueOwner, run_id, false).size(), 1U);
    }

    auto p1 = mv3::with_run_data(mv3::next_pub(p0, 20), [&](ProgramRunRecordData& d) { d.event_sequence = 2; });
    p1.events = {mv3::make_event(run_id, 2, ProgramEventKind::Started, ProgramStartedEvent{mv3::parent_budget()}, 20)};
    {
        SQLiteProgramTransitionStore::Options ext_opts = plain_options();
        ext_opts.journal_mode                          = SQLiteProgramTransitionStore::JournalMode::Wal;
        SQLiteProgramTransitionStore external(db_path, ext_opts);
        ASSERT_EQ(external.compare_publish_sync(kQueueOwner, p0.journal_record.id, 1, p1), Result::Published);
    }

    // Read 1 discovers the external commit, mints a fresh logical epoch bound to its snapshot's data_version
    // without advancing `writer_last_raw_dv`, returns fresh state, and keeps cleanly under the new epoch.
    const auto rec1 = store->load_sync(kQueueOwner, run_id);
    ASSERT_TRUE(rec1.has_value());
    EXPECT_EQ(rec1->journal_head(), p1.journal_record.id);

    // Read 2 on the unchanged snapshot immediately hits the kept cache (0 SQLite segment fetches).
    SqliteStoreShadowAccess::reset_segment_fetch_stats(*store);
    const auto rec2 = store->load_sync(kQueueOwner, run_id);
    ASSERT_TRUE(rec2.has_value());
    EXPECT_EQ(rec2->journal_head(), p1.journal_record.id);
    EXPECT_EQ(SqliteStoreShadowAccess::segment_fetch_stats(*store).segments, 0U);

    // A second external commit moves the database again; Read 3 sees `p2` fresh and Read 4 hits kept cleanly.
    const auto p2 = mv3::next_pub(p1, 30);
    {
        SQLiteProgramTransitionStore::Options ext_opts = plain_options();
        ext_opts.journal_mode                          = SQLiteProgramTransitionStore::JournalMode::Wal;
        SQLiteProgramTransitionStore external(db_path, ext_opts);
        ASSERT_EQ(external.compare_publish_sync(kQueueOwner, p1.journal_record.id, 1, p2), Result::Published);
    }

    const auto rec3 = store->load_sync(kQueueOwner, run_id);
    ASSERT_TRUE(rec3.has_value());
    EXPECT_EQ(rec3->journal_head(), p2.journal_record.id);

    SqliteStoreShadowAccess::reset_segment_fetch_stats(*store);
    const auto rec4 = store->load_sync(kQueueOwner, run_id);
    ASSERT_TRUE(rec4.has_value());
    EXPECT_EQ(rec4->journal_head(), p2.journal_record.id);
    EXPECT_EQ(SqliteStoreShadowAccess::segment_fetch_stats(*store).segments, 0U);
}

// [8.O-A10] External WAL v2 commits arriving right after open() or reconfigure_write_codec() are seen on Read 1.
TEST(SqliteV3Queue, WalReaderDetectsExternalV2CommitAfterOpenAndReconfigure) {
    // 1. After open(): store populates EmptyV2Cache and reader_slots[0], then an external v2 writer commits before
    //    `store` executes any read.
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-wal-open-v2-");
        const std::string                                  db_path = dir.file("open.db");
        SQLiteProgramTransitionStore::Options              opts    = plain_options();
        opts.journal_mode                                          = SQLiteProgramTransitionStore::JournalMode::Wal;
        SQLiteProgramTransitionStore store(db_path, opts);

        const auto v2_open = mv3::first_pub("run-v2-after-open", mv3::parent_budget(), 10);
        {
            SQLiteProgramTransitionStore::Options ext_opts;
            ext_opts.write_format = 2;
            ext_opts.journal_mode = SQLiteProgramTransitionStore::JournalMode::Wal;
            SQLiteProgramTransitionStore ext_v2(db_path, ext_opts);
            ASSERT_EQ(ext_v2.compare_publish_sync(kQueueOwner, "", 1, v2_open), Result::Published);
            ASSERT_EQ(ext_v2.insert_child_relation_sync(
                                kQueueOwner, "run-v2-after-open", 1,
                                mv3::child_record("child-v2-open", mv3::leaf_grant(), "run-v2-after-open", 1,
                                                  ProgramChildState::Publishing))
                          .status,
                      ProgramChildRelationStatus::Applied);
        }

        const auto rec = store.load_sync(kQueueOwner, "run-v2-after-open");
        ASSERT_TRUE(rec.has_value());
        EXPECT_EQ(rec->id(), v2_open.run_record.id());
        const auto children = store.load_child_relations_sync(kQueueOwner, "run-v2-after-open", false);
        ASSERT_EQ(children.size(), 1U);
        EXPECT_EQ(children[0].child_run_id(), "child-v2-open");
    }

    // 2. After reconfigure_write_codec(): external v2 commit between reconfigure and the next read is seen immediately.
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-wal-reconf-v2-");
        const std::string                                  db_path = dir.file("reconf.db");
        SQLiteProgramTransitionStore::Options              opts    = plain_options();
        opts.journal_mode                                          = SQLiteProgramTransitionStore::JournalMode::Wal;
        SQLiteProgramTransitionStore store2(db_path, opts);

        const auto v3_seed = mv3::first_pub("run-v3-seed", mv3::parent_budget(), 10);
        ASSERT_EQ(store2.compare_publish_sync(kQueueOwner, "", 1, v3_seed), Result::Published);
        ASSERT_TRUE(store2.load_sync(kQueueOwner, "run-v3-seed").has_value());
        EXPECT_TRUE(store2.load_child_relations_sync(kQueueOwner, "run-v3-seed", false).empty());

        SqliteStoreShadowAccess::reconfigure_write_codec(store2, mv3::config_with_k(4), true);

        const auto v2_reconf = mv3::first_pub("run-v2-after-reconf", mv3::parent_budget(), 20);
        {
            SQLiteProgramTransitionStore::Options ext_opts;
            ext_opts.write_format = 2;
            ext_opts.journal_mode = SQLiteProgramTransitionStore::JournalMode::Wal;
            SQLiteProgramTransitionStore ext_v2(db_path, ext_opts);
            ASSERT_EQ(ext_v2.compare_publish_sync(kQueueOwner, "", 1, v2_reconf), Result::Published);
            ASSERT_EQ(ext_v2.insert_child_relation_sync(
                                kQueueOwner, "run-v2-after-reconf", 1,
                                mv3::child_record("child-v2-reconf", mv3::leaf_grant(), "run-v2-after-reconf", 1,
                                                  ProgramChildState::Publishing))
                          .status,
                      ProgramChildRelationStatus::Applied);
        }

        const auto rec = store2.load_sync(kQueueOwner, "run-v2-after-reconf");
        ASSERT_TRUE(rec.has_value());
        EXPECT_EQ(rec->id(), v2_reconf.run_record.id());
        const auto children = store2.load_child_relations_sync(kQueueOwner, "run-v2-after-reconf", false);
        ASSERT_EQ(children.size(), 1U);
        EXPECT_EQ(children[0].child_run_id(), "child-v2-reconf");
    }
}

TEST(SqliteV3RuntimeCoalescer, CoalescesDefaultStoreWithoutDoubleBatchingAndSupportsQueuedCancellation) {
    // 1. Default format-3 store (options.commit_queue == nullopt): coalesces via CheckedTransitions without
    //    mutating Options::commit_queue or constructing PublicationQueue.
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-runtime-coalesce-");
        SQLiteProgramTransitionStore::Options              opts;
        opts.write_format = 3;
        auto store        = std::make_shared<SQLiteProgramTransitionStore>(dir.file("coalesce.db"), opts);
        EXPECT_FALSE(SqliteStoreShadowAccess::has_publication_queue(*store));
        EXPECT_TRUE(SqliteStoreShadowAccess::supports_runtime_batching(*store));

        detail::CheckedTransitions ct(store);
        std::atomic<bool>          in_cas{false};
        Gate                       release_cas;
        SqliteStoreShadowAccess::set_next_before_cas_hook(*store, [&](sqlite3*) {
            in_cas.store(true, std::memory_order_release);
            release_cas.wait();
        });

#if defined(NEOGRAPH_PROGRAM_TESTING)
        detail::StoreMethodCountScope method_scope;
#endif
        asio::io_context      io;
        std::vector<Result>   outcomes(5, Result::Conflict);
        std::vector<bool>     finished(5, false);
        std::exception_ptr    first_error;

        const auto launch = [&](std::size_t idx, std::string run_id) {
            asio::co_spawn(
                io,
                [&, idx, run_id = std::move(run_id)]() -> asio::awaitable<Result> {
                    co_return co_await ct.publish(kQueueOwner, "", 1, mv3::first_pub(run_id, mv3::solo_budget(), 10));
                },
                [&, idx](std::exception_ptr ep, Result res) {
                    if (ep && !first_error) first_error = ep;
                    if (!ep) outcomes[idx] = res;
                    finished[idx] = true;
                });
        };

        launch(0, "coal-0");
        const auto deadline = std::chrono::steady_clock::now() + kEventWaitBound;
        while (!in_cas.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            io.poll_one();
            std::this_thread::yield();
        }
        EXPECT_TRUE(in_cas.load(std::memory_order_acquire));
        (void)io.poll();
        EXPECT_FALSE(finished[0]);

        for (std::size_t i = 1; i <= 4; ++i) launch(i, "coal-" + std::to_string(i));
        (void)io.poll();
        release_cas.open();
        io.run();

        ASSERT_EQ(first_error, nullptr);
        for (std::size_t i = 0; i < 5; ++i) {
            EXPECT_TRUE(finished[i]);
            EXPECT_EQ(outcomes[i], Result::Published);
            EXPECT_TRUE(store->load_sync(kQueueOwner, "coal-" + std::to_string(i)).has_value());
        }
#if defined(NEOGRAPH_PROGRAM_TESTING)
        const auto counts = method_scope.elapsed();
        EXPECT_GE(counts.compare_publish_batch, 1U);
#endif
    }

    // 2. Explicit commit_queue set: CheckedTransitions defers to PublicationQueue with zero double-batching.
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-no-double-batch-");
        auto store = std::make_shared<SQLiteProgramTransitionStore>(dir.file("queued.db"), queued_options());
        EXPECT_TRUE(SqliteStoreShadowAccess::has_publication_queue(*store));
        EXPECT_FALSE(SqliteStoreShadowAccess::supports_runtime_batching(*store));

        detail::CheckedTransitions ct(store);
        asio::io_context io;
        std::size_t      done = 0;
        for (int i = 0; i < 4; ++i) {
            asio::co_spawn(
                io,
                [&, i]() -> asio::awaitable<Result> {
                    co_return co_await ct.publish(
                        kQueueOwner, "", 1, mv3::first_pub("nodbl-" + std::to_string(i), mv3::solo_budget(), 10));
                },
                [&](std::exception_ptr ep, Result res) {
                    EXPECT_EQ(ep, nullptr);
                    EXPECT_EQ(res, Result::Published);
                    ++done;
                });
        }
        io.run();
        EXPECT_EQ(done, 4U);
        EXPECT_EQ(SqliteStoreShadowAccess::publication_queue(*store).answered(), 4U);
    }

    // 3. Cancellation of a still-queued entry aborts before dispatch without corrupting in-flight commits.
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-coalesce-cancel-");
        SQLiteProgramTransitionStore::Options              opts;
        opts.write_format = 3;
        auto store        = std::make_shared<SQLiteProgramTransitionStore>(dir.file("cancel.db"), opts);
        detail::CheckedTransitions ct(store);

        std::atomic<bool> in_cas{false};
        Gate              release_cas;
        SqliteStoreShadowAccess::set_next_before_cas_hook(*store, [&](sqlite3*) {
            in_cas.store(true, std::memory_order_release);
            release_cas.wait();
        });

        asio::io_context io;
        bool             r0_done     = false;
        bool             cancel_done = false;
        bool             r2_done     = false;
        std::exception_ptr cancel_err;

        asio::co_spawn(
            io,
            [&]() -> asio::awaitable<Result> {
                co_return co_await ct.publish(kQueueOwner, "", 1, mv3::first_pub("can-0", mv3::solo_budget(), 10));
            },
            [&](std::exception_ptr ep, Result res) {
                EXPECT_EQ(ep, nullptr);
                EXPECT_EQ(res, Result::Published);
                r0_done = true;
            });
        while (!in_cas.load(std::memory_order_acquire)) {
            io.poll();
            std::this_thread::yield();
        }

        asio::cancellation_signal sig;
        asio::co_spawn(
            io,
            [&]() -> asio::awaitable<Result> {
                co_return co_await ct.publish(kQueueOwner, "", 1, mv3::first_pub("can-1", mv3::solo_budget(), 10));
            },
            asio::bind_cancellation_slot(sig.slot(), [&](std::exception_ptr ep, Result) {
                cancel_err  = ep;
                cancel_done = true;
            }));
        asio::co_spawn(
            io,
            [&]() -> asio::awaitable<Result> {
                co_return co_await ct.publish(kQueueOwner, "", 1, mv3::first_pub("can-2", mv3::solo_budget(), 10));
            },
            [&](std::exception_ptr ep, Result res) {
                EXPECT_EQ(ep, nullptr);
                EXPECT_EQ(res, Result::Published);
                r2_done = true;
            });
        (void)io.poll();
        EXPECT_FALSE(cancel_done);

        sig.emit(asio::cancellation_type::terminal);
        while (!cancel_done) {
            io.poll();
            std::this_thread::yield();
        }
        EXPECT_NE(cancel_err, nullptr);
        EXPECT_FALSE(r0_done);

        release_cas.open();
        io.run();
        EXPECT_TRUE(r0_done);
        EXPECT_TRUE(r2_done);
        EXPECT_TRUE(store->load_sync(kQueueOwner, "can-0").has_value());
        EXPECT_FALSE(store->load_sync(kQueueOwner, "can-1").has_value());
        EXPECT_TRUE(store->load_sync(kQueueOwner, "can-2").has_value());
    }

    // 4. Multi-threaded parallel_group cancellation race across Pending/Queued/Dispatched states completes once.
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-coalesce-race-cancel-");
        SQLiteProgramTransitionStore::Options              opts;
        opts.write_format = 3;
        auto store        = std::make_shared<SQLiteProgramTransitionStore>(dir.file("race-cancel.db"), opts);
        detail::CheckedTransitions ct(store);

        asio::thread_pool    pool(4);
        std::atomic<int>     completed{0};
        std::atomic<int>     unexpected_errors{0};
        constexpr int        kIters = 64;

        for (int i = 0; i < kIters; ++i) {
            auto ex = pool.get_executor();
            asio::co_spawn(
                ex,
                [&, i, ex]() -> asio::awaitable<void> {
                    auto [order, pub_err, pub_res, win_err] =
                        co_await asio::experimental::make_parallel_group(
                            asio::co_spawn(
                                ex,
                                [&ct, i]() -> asio::awaitable<Result> {
                                    co_return co_await ct.publish(
                                        kQueueOwner, "", 1,
                                        mv3::first_pub("race-" + std::to_string(i), mv3::solo_budget(), 10));
                                },
                                asio::deferred),
                            asio::co_spawn(
                                ex,
                                []() -> asio::awaitable<void> { co_return; },
                                asio::deferred))
                            .async_wait(asio::experimental::wait_for_one(), asio::use_awaitable);
                    (void)order;
                    (void)win_err;
                    (void)pub_res;
                    if (pub_err) {
                        try {
                            std::rethrow_exception(pub_err);
                        } catch (const asio::system_error& se) {
                            if (se.code() != asio::error::operation_aborted) {
                                unexpected_errors.fetch_add(1, std::memory_order_relaxed);
                            }
                        } catch (...) {
                            unexpected_errors.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    completed.fetch_add(1, std::memory_order_relaxed);
                },
                asio::detached);
        }
        pool.join();
        EXPECT_EQ(completed.load(), kIters);
        EXPECT_EQ(unexpected_errors.load(), 0);
    }
}

}  // namespace
}  // namespace neograph::program
