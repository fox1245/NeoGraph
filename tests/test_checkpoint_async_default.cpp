// Non-recursive checkpoint contract: the engine awaits canonical async
// operations; explicit adapters expose native async and offloaded sync-only
// backends to the legacy synchronous administration surface.
//
// InMemoryCheckpointStore provides direct async peers because its storage is
// local mutex-protected memory. These cases pin its value semantics; the
// SyncOnlyStore case below pins the generic blocking-pool fallback:
//   * save_async()/load_latest_async() round-trip a checkpoint.
//   * load_by_id_async() finds an explicit id.
//   * list_async() returns the persisted set.
//   * put_writes_async / get_writes_async / clear_writes_async track
//     pending writes.

#include <gtest/gtest.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/async/run_sync.h>
#include <neograph/neograph.h>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>

#include <atomic>
#include <chrono>
#include <thread>
class SyncOnlyStore final : public neograph::graph::CheckpointStore {
public:
    void save(const neograph::graph::Checkpoint& cp) override {
        if (std::this_thread::get_id() != caller_thread) {
            ran_off_thread.store(true, std::memory_order_release);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        saved = cp;
    }

    std::thread::id caller_thread;
    std::atomic<bool> ran_off_thread{false};
    std::optional<neograph::graph::Checkpoint> saved;
};

using namespace neograph::graph;

namespace {

// Upper limit for waits on events; it is reached only when something hangs.
constexpr std::chrono::seconds kEventBound{600};

Checkpoint make_cp(const std::string& thread, int step) {
    Checkpoint cp;
    cp.id = Checkpoint::generate_id();
    cp.thread_id = thread;
    cp.step = step;
    cp.timestamp = step * 1000;
    cp.interrupt_phase = CheckpointPhase::Completed;
    return cp;
}

class BlockingInMemorySaveStore final : public InMemoryCheckpointStore {
public:
    void save(const Checkpoint& cp) override {
        if (std::this_thread::get_id() != caller_thread) {
            ran_off_thread.store(true, std::memory_order_release);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        InMemoryCheckpointStore::save(cp);
    }

    std::thread::id caller_thread;
    std::atomic<bool> ran_off_thread{false};
};

class SyncFallbackStore final : public InMemoryCheckpointStore {};

class CapabilityStore final : public CheckpointStoreCore,
                              public AsyncCheckpointStore,
                              public PendingWritesCheckpointStore {
public:
    void save(const Checkpoint& cp) override { checkpoints[cp.id] = cp; }
    std::optional<Checkpoint> load_latest(const std::string& thread_id) override {
        for (auto it = checkpoints.rbegin(); it != checkpoints.rend(); ++it) {
            if (it->second.thread_id == thread_id) return it->second;
        }
        return std::nullopt;
    }
    std::optional<Checkpoint> load_by_id(const std::string& id) override {
        auto it = checkpoints.find(id);
        return it == checkpoints.end() ? std::nullopt
                                       : std::optional<Checkpoint>{it->second};
    }
    std::vector<Checkpoint> list(const std::string& thread_id, int limit) override {
        std::vector<Checkpoint> result;
        for (auto it = checkpoints.rbegin(); it != checkpoints.rend()
             && static_cast<int>(result.size()) < limit; ++it) {
            if (it->second.thread_id == thread_id) result.push_back(it->second);
        }
        return result;
    }
    void delete_thread(const std::string& thread_id) override {
        for (auto it = checkpoints.begin(); it != checkpoints.end();) {
            if (it->second.thread_id == thread_id) it = checkpoints.erase(it);
            else ++it;
        }
    }

    asio::awaitable<void> save_async(const Checkpoint& cp) override {
        ++async_calls;
        save(cp);
        co_return;
    }
    asio::awaitable<std::optional<Checkpoint>>
    load_latest_async(const std::string& thread_id) override {
        ++async_calls;
        co_return load_latest(thread_id);
    }
    asio::awaitable<std::optional<Checkpoint>>
    load_by_id_async(const std::string& id) override {
        ++async_calls;
        co_return load_by_id(id);
    }
    asio::awaitable<std::vector<Checkpoint>>
    list_async(const std::string& thread_id, int limit) override {
        ++async_calls;
        co_return list(thread_id, limit);
    }
    asio::awaitable<void> delete_thread_async(const std::string& thread_id) override {
        ++async_calls;
        delete_thread(thread_id);
        co_return;
    }

    void put_writes(const std::string&, const std::string&,
                    const PendingWrite& write) override {
        pending.push_back(write);
    }
    std::vector<PendingWrite> get_writes(const std::string&,
                                         const std::string&) override {
        return pending;
    }
    void clear_writes(const std::string&, const std::string&) override {
        pending.clear();
    }

    std::map<std::string, Checkpoint> checkpoints;
    std::vector<PendingWrite> pending;
    int async_calls = 0;
};

class CoreOnlyCapabilityStore final : public CheckpointStoreCore {
public:
    void save(const Checkpoint& cp) override { saved = cp; }
    std::optional<Checkpoint> load_latest(const std::string& thread_id) override {
        return saved && saved->thread_id == thread_id ? saved : std::nullopt;
    }
    std::optional<Checkpoint> load_by_id(const std::string& id) override {
        return saved && saved->id == id ? saved : std::nullopt;
    }
    std::vector<Checkpoint> list(const std::string& thread_id, int limit) override {
        if (limit > 0 && saved && saved->thread_id == thread_id) return {*saved};
        return {};
    }
    void delete_thread(const std::string& thread_id) override {
        if (saved && saved->thread_id == thread_id) saved.reset();
    }

    std::optional<Checkpoint> saved;
};

class NativeAsyncOnlyStore final : public AsyncCheckpointStore {
public:
    asio::awaitable<void> save_async(const Checkpoint& cp) override {
        last_thread = std::this_thread::get_id();
        saved = cp;
        co_return;
    }
    asio::awaitable<std::optional<Checkpoint>>
    load_latest_async(const std::string& thread_id) override {
        last_thread = std::this_thread::get_id();
        co_return saved && saved->thread_id == thread_id ? saved : std::nullopt;
    }
    asio::awaitable<std::optional<Checkpoint>>
    load_by_id_async(const std::string& id) override {
        co_return saved && saved->id == id ? saved : std::nullopt;
    }
    asio::awaitable<std::vector<Checkpoint>>
    list_async(const std::string& thread_id, int limit) override {
        if (limit > 0 && saved && saved->thread_id == thread_id)
            co_return std::vector<Checkpoint>{*saved};
        co_return std::vector<Checkpoint>{};
    }
    asio::awaitable<void> delete_thread_async(const std::string& thread_id) override {
        if (saved && saved->thread_id == thread_id) saved.reset();
        co_return;
    }
    std::optional<Checkpoint> saved;
    std::thread::id last_thread;
};

// Each sync-only save waits for the executor to run a posted handler. A
// NodeInterrupt pause saves its checkpoint through the async default, which
// offloads the save, so the executor keeps running; the run then reports that
// checkpoint without loading the thread's latest (#386).
class InterruptProgressStore final : public InMemoryCheckpointStore {
public:
    asio::io_context* io = nullptr;
    std::atomic<bool> progress{false};
    std::atomic<bool> blocked_save{false};
    std::atomic<int>  saves{0};
    std::atomic<int>  latest_loads{0};
    void save(const Checkpoint& checkpoint) override {
        ++saves;
        progress.store(false, std::memory_order_release);
        asio::post(*io, [this] { progress.store(true, std::memory_order_release); });
        const auto deadline = std::chrono::steady_clock::now() + kEventBound;
        while (!progress.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (!progress.load(std::memory_order_acquire)) blocked_save = true;
        InMemoryCheckpointStore::save(checkpoint);
    }
    std::optional<Checkpoint> load_latest(const std::string& thread) override {
        ++latest_loads;
        return InMemoryCheckpointStore::load_latest(thread);
    }
};

class InterruptProgressNode final : public GraphNode {
public:
    asio::awaitable<NodeOutput> run(NodeInput) override {
        throw NodeInterrupt("approval");
        co_return NodeOutput{};
    }
    std::string get_name() const override { return "work"; }
};

} // namespace

TEST(CheckpointAsyncDefault, InMemorySaveAndLoadLatestRoundTrip) {
    InMemoryCheckpointStore store;
    auto cp = make_cp("t1", 1);
    auto cp_id = cp.id;

    asio::io_context io;
    std::optional<Checkpoint> loaded;
    asio::co_spawn(
        io,
        [&]() -> asio::awaitable<void> {
            co_await store.save_async(cp);
            loaded = co_await store.load_latest_async("t1");
        },
        asio::detached);
    io.run();

    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->id, cp_id);
    EXPECT_EQ(loaded->step, 1);
}

TEST(CheckpointAsyncDefault, InMemoryLoadByIdAndListRoundTrip) {
    InMemoryCheckpointStore store;
    store.save(make_cp("t1", 1));
    auto cp2 = make_cp("t1", 2);
    store.save(cp2);
    store.save(make_cp("t1", 3));

    auto by_id = neograph::async::run_sync(store.load_by_id_async(cp2.id));
    ASSERT_TRUE(by_id.has_value());
    EXPECT_EQ(by_id->step, 2);

    auto listed = neograph::async::run_sync(store.list_async("t1", 100));
    EXPECT_EQ(listed.size(), 3u);
}

TEST(CheckpointAsyncDefault, InMemoryPendingWritesRoundTrip) {
    InMemoryCheckpointStore store;
    PendingWrite w;
    w.task_id = "task-A";
    w.task_path = "s1:n1";
    w.node_name = "n1";
    w.step = 1;
    w.timestamp = 100;

    neograph::async::run_sync(
        store.put_writes_async("t1", "parent-1", w));

    auto loaded = neograph::async::run_sync(
        store.get_writes_async("t1", "parent-1"));
    ASSERT_EQ(loaded.size(), 1u);
    EXPECT_EQ(loaded[0].task_id, "task-A");

    neograph::async::run_sync(
        store.clear_writes_async("t1", "parent-1"));

    auto after = neograph::async::run_sync(
        store.get_writes_async("t1", "parent-1"));
    EXPECT_TRUE(after.empty());
}

TEST(CheckpointAsyncDefault, DeleteThreadAsyncRoutesToSync) {
    InMemoryCheckpointStore store;
    store.save(make_cp("doomed", 1));
    store.save(make_cp("kept", 1));

    neograph::async::run_sync(store.delete_thread_async("doomed"));

    EXPECT_FALSE(store.load_latest("doomed").has_value());
    EXPECT_TRUE(store.load_latest("kept").has_value());
}

TEST(CheckpointAsyncDefault, SyncOnlyAsyncFallbackUsesBlockingPool) {
    SyncOnlyStore store;
    store.caller_thread = std::this_thread::get_id();
    const auto cp = make_cp("sync-only", 1);

    asio::io_context io;
    bool timer_fired = false;
    bool completed = false;
    asio::co_spawn(
        io,
        [&]() -> asio::awaitable<void> {
            asio::steady_timer timer(co_await asio::this_coro::executor);
            timer.expires_after(std::chrono::milliseconds(5));
            timer.async_wait([&](auto) { timer_fired = true; });
            co_await store.save_async(cp);
            completed = true;
        },
        asio::detached);
    io.run();

    EXPECT_TRUE(timer_fired);
    EXPECT_TRUE(completed);
    EXPECT_TRUE(store.ran_off_thread.load(std::memory_order_acquire));
    ASSERT_TRUE(store.saved.has_value());
    EXPECT_EQ(store.saved->id, cp.id);
}

TEST(CheckpointAsyncDefault, InMemorySubclassRetainsBlockingPoolFallback) {
    BlockingInMemorySaveStore store;
    store.caller_thread = std::this_thread::get_id();
    const auto cp = make_cp("derived-sync-only", 1);

    asio::io_context io;
    bool timer_fired_before_completion = false;
    bool completed = false;
    asio::co_spawn(
        io,
        [&]() -> asio::awaitable<void> {
            asio::steady_timer timer(co_await asio::this_coro::executor);
            timer.expires_after(std::chrono::milliseconds(5));
            timer.async_wait([&](auto) {
                timer_fired_before_completion = !completed;
            });
            co_await store.save_async(cp);
            completed = true;
        },
        asio::detached);
    io.run();

    EXPECT_TRUE(timer_fired_before_completion);
    EXPECT_TRUE(completed);
    EXPECT_TRUE(store.ran_off_thread.load(std::memory_order_acquire));
    ASSERT_TRUE(store.load_latest("derived-sync-only").has_value());
}

TEST(CheckpointAsyncDefault, SyncFallbackReleasesStrandBeforeRunSyncReturns) {
    // Every call owns a fresh io_context and cancellation strand. A fast
    // completion must release the blocking worker's strand before run_sync
    // returns and tears down the context, for both void and value operations.
    for (int iteration = 0; iteration < 128; ++iteration) {
        SyncFallbackStore store;
        CancelToken cancel;
        const auto cp = make_cp("short-lived-executor", iteration);
        neograph::async::run_sync(store.save_async(cp), &cancel);
        const auto loaded = neograph::async::run_sync(
            store.load_latest_async(cp.thread_id), &cancel);
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(loaded->id, cp.id);
        EXPECT_EQ(loaded->step, iteration);
    }
}

TEST(CheckpointAsyncDefault, NeitherSideOverrideFailsClosed) {
    CheckpointStore store;
    EXPECT_THROW(
        neograph::async::run_sync(store.save_async(make_cp("empty", 1))),
        std::logic_error);
    EXPECT_THROW(store.save(make_cp("empty", 1)), std::logic_error);
    EXPECT_THROW(store.load_latest("empty"), std::logic_error);
    EXPECT_THROW(store.load_by_id("missing"), std::logic_error);
    EXPECT_THROW(store.list("empty"), std::logic_error);
    EXPECT_THROW(store.delete_thread("empty"), std::logic_error);
}

TEST(CheckpointCapabilities, AdapterDelegatesCoreAsyncAndPendingWrites) {
    auto capabilities = std::make_shared<CapabilityStore>();
    auto store = adapt_checkpoint_store(capabilities);
    auto cp = make_cp("capabilities", 1);

    neograph::async::run_sync(store->save_async(cp));
    auto loaded = neograph::async::run_sync(
        store->load_latest_async("capabilities"));
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->id, cp.id);
    EXPECT_EQ(capabilities->async_calls, 2);

    PendingWrite write;
    write.task_id = "task-capability";
    store->put_writes("capabilities", cp.id, write);
    ASSERT_EQ(store->get_writes("capabilities", cp.id).size(), 1u);
    EXPECT_EQ(store->get_writes("capabilities", cp.id)[0].task_id,
              "task-capability");
    store->clear_writes("capabilities", cp.id);
    EXPECT_TRUE(store->get_writes("capabilities", cp.id).empty());
}

TEST(CheckpointCapabilities, AdapterRejectsNullCore) {
    EXPECT_THROW((void)adapt_checkpoint_store(nullptr), std::invalid_argument);
}

TEST(CheckpointCapabilities, CoreOnlyAdapterProvidesLegacyAsyncFallback) {
    auto capabilities = std::make_shared<CoreOnlyCapabilityStore>();
    auto store = adapt_checkpoint_store(capabilities);
    auto cp = make_cp("core-only", 1);

    neograph::async::run_sync(store->save_async(cp));
    auto loaded = neograph::async::run_sync(store->load_latest_async("core-only"));
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->id, cp.id);
}

TEST(CheckpointCapabilities, NativeAsyncBackendProvidesExplicitSyncFacade) {
    auto native = std::make_shared<NativeAsyncOnlyStore>();
    std::weak_ptr<NativeAsyncOnlyStore> lifetime = native;
    auto store = adapt_async_checkpoint_store(native);
    native.reset();
    const auto cp = make_cp("native-async", 2);
    store->save(cp);
    auto loaded = neograph::async::run_sync(store->load_latest_async(cp.thread_id));
    ASSERT_TRUE(loaded);
    EXPECT_EQ(loaded->id, cp.id);
    auto still_owned = lifetime.lock();
    ASSERT_TRUE(still_owned);
    EXPECT_EQ(still_owned->last_thread, std::this_thread::get_id());
    still_owned.reset();
    auto by_id = store->load_by_id(cp.id);
    ASSERT_TRUE(by_id);
    EXPECT_EQ(by_id->step, 2);
    auto listed = store->list(cp.thread_id, 1);
    ASSERT_EQ(listed.size(), 1U);
    EXPECT_EQ(listed.front().id, cp.id);
    EXPECT_TRUE(store->get_writes(cp.thread_id, cp.id).empty());
    store->delete_thread(cp.thread_id);
    EXPECT_FALSE(neograph::async::run_sync(store->load_latest_async(cp.thread_id)));
    store.reset();
    EXPECT_TRUE(lifetime.expired());
}

TEST(CheckpointCapabilities, AsyncAdapterRejectsNullBackend) {
    EXPECT_THROW((void)adapt_async_checkpoint_store(nullptr), std::invalid_argument);
}

TEST(CheckpointAsyncDefault, NodeInterruptCheckpointSaveAllowsExecutorProgress) {
    using neograph::json;
    NodeFactory::instance().register_type("interrupt_progress_regression",
        [](const std::string&, const json&, const NodeContext&) {
            return std::make_unique<InterruptProgressNode>();
        });
    auto store = std::make_shared<InterruptProgressStore>();
    asio::io_context io;
    store->io = &io;
    json definition = {
        {"name", "interrupt_progress"},
        {"channels", {{"value", {{"reducer", "overwrite"}}}}},
        {"nodes", {{"work", {{"type", "interrupt_progress_regression"}}}}},
        {"edges", json::array({{{"from", "__start__"}, {"to", "work"}},
                               {{"from", "work"}, {"to", "__end__"}}})}};
    auto engine = GraphEngine::compile(definition, NodeContext{}, store);
    RunConfig config;
    config.thread_id = "interrupt-progress";
    std::optional<RunResult> result;
    std::exception_ptr error;
    asio::co_spawn(io, [&]() -> asio::awaitable<void> {
        result = co_await engine->run_async(config);
    }, [&](std::exception_ptr caught) { error = caught; });
    io.run();
    if (error) std::rethrow_exception(error);
    ASSERT_TRUE(result);
    EXPECT_TRUE(result->interrupted);
    const auto saved = store->InMemoryCheckpointStore::load_by_id(result->checkpoint_id);
    ASSERT_TRUE(saved);
    EXPECT_EQ(saved->interrupt_phase, CheckpointPhase::NodeInterrupt);
    EXPECT_GE(store->saves.load(), 1);
    EXPECT_FALSE(store->blocked_save.load())
        << "waited for the executor to run a posted handler while a save waited for it";
    EXPECT_EQ(store->latest_loads.load(), 0);
}
