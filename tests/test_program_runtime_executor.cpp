// ProgramRuntime on an executor the host supplies (#557): no thread of the runtime's own, attempts, deadlines and
// waiters on that executor, the synchronous calls refused where they would hang a host loop, and an awaitable form
// of every call. The host here is a manual executor that the test steps from its own thread, as a JavaScript host
// runs its microtasks, so nothing waits and nothing runs on another thread.
#include <gtest/gtest.h>

#include "program_expansion_fixture.h"
#include "operation_lock.h"
#include "fixtures/manual_executor.h"
#include "fixtures/thread_census.h"
#include <neograph/program/core_tool_grant_store.h>

#include <neograph/async/host_loop.h>
#include <neograph/program/runtime.h>
#include <neograph/program/store_call.h>
#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES_CHECKPOINT)
#include <neograph/graph/postgres_checkpoint.h>
#endif

#include <runtime/host.h>

#include <asio/bind_cancellation_slot.hpp>
#include <asio/detached.hpp>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>

#include <atomic>
#include <condition_variable>
#include <chrono>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "fixtures/relation_forwarding.h"

using namespace neograph;
using namespace neograph::program;
using namespace neograph::program_test;
using namespace std::chrono_literals;
using neograph::host_test::HostedRuntime;
using neograph::host_test::ManualExecutor;

namespace {

// An upper limit for waits on events, reached only on a hang.
constexpr std::chrono::seconds kEventBound{600};

std::mutex                  executor_threads_mutex;
std::vector<std::thread::id> executor_node_threads;
std::atomic<int>            executor_nodes_waiting{0};

void note_node_thread() {
    std::lock_guard lock(executor_threads_mutex);
    executor_node_threads.push_back(std::this_thread::get_id());
}

std::vector<std::thread::id> node_threads() {
    std::lock_guard lock(executor_threads_mutex);
    return executor_node_threads;
}

void forget_node_threads() {
    std::lock_guard lock(executor_threads_mutex);
    executor_node_threads.clear();
}

class RecordNode final : public graph::GraphNode {
public:
    explicit RecordNode(std::string name) : name_(std::move(name)) {}
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput) override {
        note_node_thread();
        graph::NodeOutput output;
        output.writes.push_back(graph::ChannelWrite{"value", "recorded"});
        co_return output;
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

// Waits on a timer for as long as the run lets it, and leaves when the run is cancelled.
class WaitNode final : public graph::GraphNode {
public:
    explicit WaitNode(std::string name) : name_(std::move(name)) {}
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput input) override {
        note_node_thread();
        executor_nodes_waiting.fetch_add(1);
        asio::steady_timer timer(co_await asio::this_coro::executor);
        timer.expires_after(5s);
        async::note_deadline(co_await asio::this_coro::executor, timer.expiry());
        asio::error_code ended;
        co_await timer.async_wait(asio::bind_cancellation_slot(
            input.ctx.cancel_token->slot(), asio::redirect_error(asio::use_awaitable, ended)));
        executor_nodes_waiting.fetch_sub(1);
        if (ended) throw asio::system_error(ended);
        co_return graph::NodeOutput{};
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

RegistrySnapshot executor_registry(ExecutionGuarantee guarantee = ExecutionGuarantee::Strict) {
    (void)guarantee;
    RegistrySnapshotBuilder builder;
    builder.add_node(
        manifest(ExecutableKind::Node, "executor-record", '1'),
        [](const std::string& name, const json&, const graph::NodeContext&) {
            return std::make_unique<RecordNode>(name);
        },
        json{{"type", "object"}},
        json{{"writes", json::array({"value"})}, {"exports", json::array({"value"})}});
    builder.add_node(
        manifest(ExecutableKind::Node, "executor-wait", '2'),
        [](const std::string& name, const json&, const graph::NodeContext&) {
            return std::make_unique<WaitNode>(name);
        },
        json{{"type", "object"}}, json::object());
    builder.add_reducer(manifest(ExecutableKind::Reducer, "runtime-overwrite", '3'),
                        [](const json&, const json& incoming) { return json(incoming); });
    return std::move(builder).build();
}

using ExecutorFixture = BasicAdmittedRuntime<executor_registry>;

RunBudget grant(std::uint64_t wall_time_ms = 10000) {
    return RunBudget{wall_time_ms, 1000, 1000, 1, 1, 20, 0, 0, 0};
}

ProgramInvocation invocation(std::string trace, std::uint64_t wall_time_ms = 10000) {
    return ProgramInvocation{json::object(), grant(wall_time_ms), std::move(trace), {}};
}

RuntimeConfig runtime_config(ExecutorFixture& fixture) {
    RuntimeConfig config{fixture.catalog, fixture.checkpoints, {}, fixture.journal, 1};
    return config;
}

// A transition store over the in-memory one whose backend "blocks for long": every operation an awaiting coroutine makes
// runs on a pool thread, as a PostgreSQL store's does. It records the threads its operations ran on, and can hold the
// first operation that ran on a pool thread.
class OffloadingJournal final : public SyncProgramTransitionStore {
public:
    NG_FORWARD_RELATION_SYNC(*inner_)
    OffloadingJournal() : inner_(std::make_shared<InMemoryProgramTransitionStore>()) {}

    std::set<std::thread::id> threads() const {
        std::lock_guard lock(mutex_);
        return threads_;
    }
    // Holds the first operation that runs on a thread other than `a` and `b`, until release_gate().
    void hold_first_pool_operation(std::thread::id a, std::thread::id b) {
        std::lock_guard lock(mutex_);
        gate_armed_ = true;
        main_       = a;
        io_         = b;
    }
    bool wait_for_gate(std::chrono::milliseconds limit) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, limit, [this] { return gate_entered_; });
    }
    void release_gate() {
        std::lock_guard lock(mutex_);
        gate_released_ = true;
        changed_.notify_all();
    }

    std::optional<ProgramRunRecord> load_sync(std::string_view owner, std::string_view run) const override {
        enter();
        return inner_->load_sync(owner, run);
    }
    std::optional<ProgramJournalRecord> latest_sync(std::string_view owner, std::string_view run) const override {
        enter();
        return inner_->latest_sync(owner, run);
    }
    std::vector<ProgramEvent> load_events_sync(std::string_view owner, std::string_view run,
                                               std::uint64_t after) const override {
        enter();
        return inner_->load_events_sync(owner, run, after);
    }
    std::vector<ProgramEffectOutboxEntry> load_effects_sync(std::string_view owner, std::string_view run,
                                                            std::uint64_t after) const override {
        enter();
        return inner_->load_effects_sync(owner, run, after);
    }
    std::vector<ProgramJavaScriptCommandJournalEntry> load_javascript_commands_sync(
        std::string_view owner, std::string_view run, std::uint64_t after) const override {
        enter();
        return inner_->load_javascript_commands_sync(owner, run, after);
    }
    std::vector<ProgramContextPublication> load_context_publications_sync(
        std::string_view owner, std::string_view run, std::uint64_t after) const override {
        enter();
        return inner_->load_context_publications_sync(owner, run, after);
    }
    std::vector<HookOutboxEntry> load_hook_outbox_entries_sync(std::string_view owner,
                                                               std::string_view run) const override {
        enter();
        return inner_->load_hook_outbox_entries_sync(owner, run);
    }
    void verify_stored_history_sync(std::string_view owner,
                                    std::string_view run) const override {
        enter();
        inner_->verify_stored_history_sync(owner, run);
    }
    std::optional<MigrationPlan> load_migration_plan_sync(std::string_view owner,
                                                          std::string_view run) const override {
        enter();
        return inner_->load_migration_plan_sync(owner, run);
    }
    std::optional<ProgramRunLineage> load_lineage_sync(std::string_view owner,
                                                       std::string_view lineage) const override {
        enter();
        return inner_->load_lineage_sync(owner, lineage);
    }
    std::optional<ProgramRunLineage> load_run_lineage_sync(std::string_view owner,
                                                           std::string_view run) const override {
        enter();
        return inner_->load_run_lineage_sync(owner, run);
    }
    std::optional<ProgramRunLineage> load_lineage_head_sync(std::string_view owner, std::string_view lineage,
                                                            std::string_view head) const override {
        enter();
        return inner_->load_lineage_head_sync(owner, lineage, head);
    }
    std::optional<ProgramRunGeneration> load_generation_sync(std::string_view owner, std::string_view lineage,
                                                             std::uint64_t generation) const override {
        enter();
        return inner_->load_generation_sync(owner, lineage, generation);
    }
    std::optional<ProgramTransitionPublication> load_generation_initial_publication_sync(
        std::string_view owner, std::string_view lineage, std::uint64_t generation) const override {
        enter();
        return inner_->load_generation_initial_publication_sync(owner, lineage, generation);
    }
    std::optional<GraphMigrationCapsule> load_graph_migration_capsule_sync(
        std::string_view owner, std::string_view run, std::string_view head) const override {
        enter();
        return inner_->load_graph_migration_capsule_sync(owner, run, head);
    }
    std::optional<ProgramExecutionLease> load_execution_lease_sync(std::string_view owner,
                                                                   std::string_view run) const override {
        enter();
        return inner_->load_execution_lease_sync(owner, run);
    }
    ProgramTransitionPublishResult compare_publish_sync(std::string_view owner, std::string_view expected,
                                                        std::uint64_t expected_fence,
                                                        ProgramTransitionPublication publication) override {
        enter();
        return inner_->compare_publish_sync(owner, expected, expected_fence, std::move(publication));
    }
    ProgramTransitionPublishResult compare_publish_execution_sync(
        std::string_view owner, std::string_view expected, std::uint64_t expected_fence,
        ProgramTransitionPublication publication,
        std::optional<ProgramExecutionLease> expected_lease,
        std::optional<ProgramExecutionLease> next_lease) override {
        enter();
        return inner_->compare_publish_execution_sync(owner, expected, expected_fence, std::move(publication),
                                                      std::move(expected_lease), std::move(next_lease));
    }
    ProgramTransitionPublishResult compare_publish_graph_safe_point_sync(
        std::string_view owner, std::string_view expected, std::uint64_t expected_fence,
        ProgramTransitionPublication publication,
        const ProgramGraphSafePointEvidence& evidence, const GraphMigrationCapsule& capsule,
        const ProgramExecutionLease& lease) override {
        enter();
        return inner_->compare_publish_graph_safe_point_sync(owner, expected, expected_fence, std::move(publication),
                                                             evidence, capsule, lease);
    }
    ProgramTransitionPublishResult compare_publish_takeover_sync(std::string_view owner,
                                                                 std::string_view run_id,
                                                                 std::string_view expected,
                                                                 std::uint64_t expected_fence) override {
        enter();
        return inner_->compare_publish_takeover_sync(owner, run_id, expected, expected_fence);
    }
    ProgramTransitionPublishResult compare_publish_takeover_execution_sync(std::string_view owner,
                                                                 std::string_view run_id,
                                                                 std::string_view expected,
                                                                 std::uint64_t expected_fence, ProgramExecutionLease expected_lease) override {
        enter();
        return inner_->compare_publish_takeover_execution_sync(owner, run_id, expected, expected_fence, std::move(expected_lease));
    }

protected:
    bool offloads() const noexcept override { return true; }

private:
    void enter() const {
        std::unique_lock lock(mutex_);
        const auto       self = std::this_thread::get_id();
        threads_.insert(self);
        if (gate_armed_ && self != main_ && self != io_ && !gate_entered_) {
            gate_entered_ = true;
            changed_.notify_all();
            // The gate holds until release_gate(): a run that finishes while it holds did not need this thread. It must
            // not open by itself before the test's own wait gives up, or that wait would prove nothing.
            changed_.wait_for(lock, kEventBound, [this] { return gate_released_; });
        }
    }

    std::shared_ptr<InMemoryProgramTransitionStore> inner_;
    mutable std::mutex                              mutex_;
    mutable std::condition_variable                 changed_;
    mutable std::set<std::thread::id>               threads_;
    mutable bool                                    gate_entered_ = false;
    bool                                            gate_armed_   = false;
    bool                                            gate_released_ = false;
    std::thread::id                                 main_;
    std::thread::id                                 io_;
};

// A transition store that is not synchronous: every operation completes after a short wait on the awaiting coroutine's
// executor, as a store whose backend answers through an event loop does.
class DelayedJournal final : public ProgramTransitionStore {
public:
    NG_FORWARD_RELATION_ASYNC(*inner_, co_await pause();)
    DelayedJournal() : inner_(std::make_shared<InMemoryProgramTransitionStore>()) {}

    asio::awaitable<std::optional<ProgramRunRecord>> load(std::string_view owner_scope, std::string_view run_id) const override {
        co_await pause();
        co_return co_await inner_->load(owner_scope, run_id);
    }
    asio::awaitable<std::optional<ProgramJournalRecord>> latest(std::string_view owner_scope, std::string_view run_id) const override {
        co_await pause();
        co_return co_await inner_->latest(owner_scope, run_id);
    }
    asio::awaitable<std::optional<ProgramRunPublicationHead>> load_run_publication_head(std::string_view owner_scope, std::string_view run_id) const override {
        co_await pause();
        co_return co_await inner_->load_run_publication_head(owner_scope, run_id);
    }
    asio::awaitable<std::vector<ProgramEvent>> load_events(std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const override {
        co_await pause();
        co_return co_await inner_->load_events(owner_scope, run_id, after_sequence);
    }
    asio::awaitable<std::vector<ProgramEffectOutboxEntry>> load_effects(std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const override {
        co_await pause();
        co_return co_await inner_->load_effects(owner_scope, run_id, after_sequence);
    }
    asio::awaitable<std::vector<ProgramJavaScriptCommandJournalEntry>> load_javascript_commands(std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const override {
        co_await pause();
        co_return co_await inner_->load_javascript_commands(owner_scope, run_id, after_sequence);
    }
    asio::awaitable<std::optional<ProgramCommandPublicationHead>> load_command_publication_head(std::string_view owner_scope, std::string_view run_id) const override {
        co_await pause();
        co_return co_await inner_->load_command_publication_head(owner_scope, run_id);
    }
    asio::awaitable<std::vector<ProgramContextPublication>> load_context_publications(std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const override {
        co_await pause();
        co_return co_await inner_->load_context_publications(owner_scope, run_id, after_sequence);
    }
    asio::awaitable<std::vector<HookOutboxEntry>> load_hook_outbox_entries(std::string_view owner_scope, std::string_view run_id) const override {
        co_await pause();
        co_return co_await inner_->load_hook_outbox_entries(owner_scope, run_id);
    }
    asio::awaitable<void> verify_stored_history(std::string_view owner_scope, std::string_view run_id) const override {
        co_await pause();
        co_await inner_->verify_stored_history(owner_scope, run_id);
    }
    asio::awaitable<ProgramEffectiveRuntimeState> load_effective_runtime_state(std::string_view owner_scope, std::string_view run_id) const override {
        co_await pause();
        co_return co_await inner_->load_effective_runtime_state(owner_scope, run_id);
    }
    asio::awaitable<std::vector<ProgramChildSynthesisRecord>> load_child_syntheses(std::string_view owner_scope, std::string_view run_id) const override {
        co_await pause();
        co_return co_await inner_->load_child_syntheses(owner_scope, run_id);
    }
    asio::awaitable<std::optional<MigrationPlan>> load_migration_plan(std::string_view owner_scope, std::string_view run_id) const override {
        co_await pause();
        co_return co_await inner_->load_migration_plan(owner_scope, run_id);
    }
    asio::awaitable<std::optional<ProgramRunLineage>> load_lineage(std::string_view owner_scope, std::string_view lineage_id) const override {
        co_await pause();
        co_return co_await inner_->load_lineage(owner_scope, lineage_id);
    }
    asio::awaitable<std::optional<ProgramRunLineage>> load_run_lineage(std::string_view owner_scope, std::string_view run_id) const override {
        co_await pause();
        co_return co_await inner_->load_run_lineage(owner_scope, run_id);
    }
    asio::awaitable<std::optional<ProgramRunLineage>> load_lineage_head(std::string_view owner_scope, std::string_view lineage_id, std::string_view head_id) const override {
        co_await pause();
        co_return co_await inner_->load_lineage_head(owner_scope, lineage_id, head_id);
    }
    asio::awaitable<std::optional<ProgramRunGeneration>> load_generation(std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const override {
        co_await pause();
        co_return co_await inner_->load_generation(owner_scope, lineage_id, generation);
    }
    asio::awaitable<std::optional<ProgramTransitionPublication>> load_generation_initial_publication(std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const override {
        co_await pause();
        co_return co_await inner_->load_generation_initial_publication(owner_scope, lineage_id, generation);
    }
    asio::awaitable<std::optional<GraphMigrationCapsule>> load_graph_migration_capsule(std::string_view owner_scope, std::string_view source_run_id, std::string_view source_lineage_head_id) const override {
        co_await pause();
        co_return co_await inner_->load_graph_migration_capsule(owner_scope, source_run_id, source_lineage_head_id);
    }
    asio::awaitable<std::optional<ProgramExecutionLease>> load_execution_lease(std::string_view owner_scope, std::string_view run_id) const override {
        co_await pause();
        co_return co_await inner_->load_execution_lease(owner_scope, run_id);
    }
    asio::awaitable<ProgramTransitionPublishResult> compare_publish(std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence, ProgramTransitionPublication publication) override {
        co_await pause();
        co_return co_await inner_->compare_publish(owner_scope, expected_journal_head, expected_fence, std::move(publication));
    }
    asio::awaitable<ProgramTransitionPublishResult> compare_publish_execution(std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence, ProgramTransitionPublication publication, std::optional<ProgramExecutionLease> expected_lease, std::optional<ProgramExecutionLease> next_lease) override {
        co_await pause();
        co_return co_await inner_->compare_publish_execution(owner_scope, expected_journal_head, expected_fence, std::move(publication), std::move(expected_lease), std::move(next_lease));
    }
    asio::awaitable<ProgramTransitionPublishResult> compare_publish_graph_safe_point(std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence, ProgramTransitionPublication publication, const ProgramGraphSafePointEvidence& evidence, const GraphMigrationCapsule& capsule, const ProgramExecutionLease& execution_lease) override {
        co_await pause();
        co_return co_await inner_->compare_publish_graph_safe_point(owner_scope, expected_journal_head, expected_fence, std::move(publication), evidence, capsule, execution_lease);
    }
    asio::awaitable<ProgramTransitionPublishResult> compare_publish_takeover(std::string_view owner_scope, std::string_view run_id, std::string_view expected_journal_head, std::uint64_t expected_fence) override {
        co_await pause();
        co_return co_await inner_->compare_publish_takeover(owner_scope, run_id, expected_journal_head, expected_fence);
    }
    asio::awaitable<ProgramTransitionPublishResult> compare_publish_takeover_execution(std::string_view owner_scope, std::string_view run_id, std::string_view expected_journal_head, std::uint64_t expected_fence, ProgramExecutionLease expected_lease) override {
        co_await pause();
        co_return co_await inner_->compare_publish_takeover_execution(owner_scope, run_id, expected_journal_head, expected_fence, std::move(expected_lease));
    }

private:
    asio::awaitable<void> pause() const {
        asio::steady_timer timer(co_await asio::this_coro::executor);
        timer.expires_after(1ms);
        // A host loop wakes for a deadline it has been told about.
        async::note_deadline(co_await asio::this_coro::executor, timer.expiry());
        co_await timer.async_wait(asio::use_awaitable);
    }

    std::shared_ptr<InMemoryProgramTransitionStore> inner_;
};

// co_spawn builds a default result for a failure, and a ProgramHandle has none: the handle is kept on the side.
asio::awaitable<int> start_and_keep(ProgramRuntime& runtime, ProgramVersion version, ProgramInvocation invocation,
                                    std::optional<ProgramHandle>& out) {
    out.emplace(co_await runtime.start_async("tenant:runtime", std::move(version), std::move(invocation)));
    co_return 0;
}

// A grant store that is not synchronous: every operation finishes after a short wait on the awaiting coroutine's executor.
class LaterGrantStore final : public ProgramCoreToolGrantStore {
public:
    asio::awaitable<ProgramCoreToolGrantAdmission> admit(const ProgramCoreToolGrantRecord&) override {
        co_await pause();
        co_return ProgramCoreToolGrantAdmission::Admitted;
    }
    asio::awaitable<std::optional<ProgramCoreToolGrantRecord>> load(const ProgramCoreToolGrantContext&) const override {
        co_await pause();
        co_return std::nullopt;
    }
    asio::awaitable<bool> revoke(const ProgramCoreToolGrantContext&) override {
        co_await pause();
        co_return false;
    }

private:
    static asio::awaitable<void> pause() {
        asio::steady_timer timer(co_await asio::this_coro::executor);
        timer.expires_after(1ms);
        async::note_deadline(co_await asio::this_coro::executor, timer.expiry());
        co_await timer.async_wait(asio::use_awaitable);
    }
};

// Reads through a view that has no policy, from a handler of the loop: the way ProgramCatalog and the grant resolver
// read a store.
asio::awaitable<int> read_grant_in_a_turn(const BlockingProgramCoreToolGrantStore& view,
                                          ProgramCoreToolGrantContext context, std::optional<std::string>& verdict) {
    try {
        (void)view.load(context);
        verdict = "waited";
    } catch (const ProgramBlockingCallRefused& error) {
        verdict = error.operation();
    }
    co_return 0;
}

}  // namespace

// ---- A single-thread io_context the test runs on its own thread ----

TEST(ProgramRuntimeExecutorTest, AnInjectedIoContextRunsTheAttemptOnItsThread) {
    forget_node_threads();
    ExecutorFixture fixture(1);
    fixture.runtime.reset();
    const auto version = fixture.admit("executor-record");

    asio::io_context io;
    auto             work = asio::make_work_guard(io);
    std::thread      io_thread([&] { io.run(); });
    const auto       io_id = io_thread.get_id();

    auto config     = runtime_config(fixture);
    config.executor = io.get_executor();
    {
        ProgramRuntime runtime(std::move(config));
        auto           handle = runtime.start("tenant:runtime", version, invocation("trace-io"));
        const auto     result = handle.wait();
        EXPECT_EQ(result.status(), ProgramTerminalStatus::Completed);
    }
    const auto threads = node_threads();
    ASSERT_EQ(threads.size(), 1U);
    EXPECT_EQ(threads.front(), io_id);
    EXPECT_NE(threads.front(), std::this_thread::get_id());
    work.reset();
    io_thread.join();
}

TEST(ProgramRuntimeExecutorTest, AWallTimeDeadlineFiresOnTheInjectedExecutor) {
    ExecutorFixture fixture(1);
    fixture.runtime.reset();
    const auto version = fixture.admit("executor-wait");

    asio::io_context io;
    auto             work = asio::make_work_guard(io);
    std::thread      io_thread([&] { io.run(); });
    auto config     = runtime_config(fixture);
    config.executor = io.get_executor();
    const auto started = std::chrono::steady_clock::now();
    {
        ProgramRuntime runtime(std::move(config));
        auto           handle = runtime.start("tenant:runtime", version, invocation("trace-deadline", 200));
        const auto     result = handle.wait();
        EXPECT_EQ(result.status(), ProgramTerminalStatus::TimedOut);
    }
    EXPECT_LT(std::chrono::steady_clock::now() - started, 4s);
    work.reset();
    io_thread.join();
}

TEST(ProgramRuntimeExecutorTest, AWaitMadeOnTheExecutorsOwnThreadIsRefused) {
    ExecutorFixture fixture(1);
    fixture.runtime.reset();
    const auto version = fixture.admit("executor-wait");

    asio::io_context io;
    auto             work = asio::make_work_guard(io);
    std::thread      io_thread([&] { io.run(); });
    auto config     = runtime_config(fixture);
    config.executor = io.get_executor();
    ProgramRuntime runtime(std::move(config));
    auto           handle = runtime.start("tenant:runtime", version, invocation("trace-own-thread"));

    std::promise<std::string> verdict;
    asio::post(io, [&] {
        try {
            (void)handle.wait();
            verdict.set_value("waited");
        } catch (const ProgramBlockingCallRefused& error) {
            verdict.set_value(error.alternative());
        } catch (...) {
            verdict.set_value("other");
        }
    });
    EXPECT_EQ(verdict.get_future().get(), "ProgramHandle::wait_async");
    // Made from another thread, the same call waits, and ends when the run does.
    handle.cancel();
    EXPECT_EQ(handle.wait().status(), ProgramTerminalStatus::Cancelled);
    work.reset();
    io_thread.join();
}

// run and migrate_graph wait for work that only the executor can do. Made on a thread that runs it they would wait for
// ever, so they are refused, and run is refused before it starts the Program.
TEST(ProgramRuntimeExecutorTest, RunAndMigrateGraphAreRefusedOnTheExecutorsOwnThread) {
    ExecutorFixture fixture(1);
    fixture.runtime.reset();
    const auto version = fixture.admit("executor-wait");

    asio::io_context io;
    auto             work = asio::make_work_guard(io);
    std::thread      io_thread([&] { io.run(); });
    auto config     = runtime_config(fixture);
    config.executor = io.get_executor();
    ProgramRuntime runtime(std::move(config));
    const int      waiting_before = executor_nodes_waiting.load();
    auto           handle = runtime.start("tenant:runtime", version, invocation("trace-own-thread-calls"));
    const auto waiting_deadline = std::chrono::steady_clock::now() + kEventBound;
    while (executor_nodes_waiting.load() == waiting_before && std::chrono::steady_clock::now() < waiting_deadline)
        std::this_thread::sleep_for(1ms);
    ASSERT_EQ(executor_nodes_waiting.load(), waiting_before + 1)
        << "the first run's node did not reach its wait before kEventBound";

    std::promise<std::vector<std::string>> verdicts;
    asio::post(io, [&] {
        std::vector<std::string> seen;
        try {
            (void)runtime.run("tenant:runtime", version, invocation("trace-own-thread-run"));
            seen.push_back("run: ran");
        } catch (const ProgramBlockingCallRefused& error) {
            seen.push_back(error.alternative());
        } catch (...) {
            seen.push_back("run: other");
        }
        try {
            (void)runtime.migrate_graph(handle, ProgramGraphMigrationTarget{version.id()});
            seen.push_back("migrate_graph: ran");
        } catch (const ProgramBlockingCallRefused& error) {
            seen.push_back(error.alternative());
        } catch (...) {
            seen.push_back("migrate_graph: other");
        }
        verdicts.set_value(std::move(seen));
    });
    EXPECT_EQ(verdicts.get_future().get(),
              (std::vector<std::string>{"ProgramRuntime::run_async", "ProgramRuntime::migrate_graph_async"}));
    // The refused run started nothing: the node of the first run is the only one waiting.
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(executor_nodes_waiting.load(), waiting_before + 1);
    handle.cancel();
    EXPECT_EQ(handle.wait().status(), ProgramTerminalStatus::Cancelled);
    work.reset();
    io_thread.join();
}

// ---- The runtime's own pools, as before ----

TEST(ProgramRuntimeExecutorTest, WithoutAnExecutorTheRuntimeKeepsItsPools) {
    ExecutorFixture fixture(2);
    const auto      version = fixture.admit("executor-record");
    auto            handle  = fixture.runtime->start("tenant:runtime", version, invocation("trace-pools"));
    EXPECT_EQ(handle.wait().status(), ProgramTerminalStatus::Completed);
    EXPECT_NO_THROW((void)fixture.runtime->run("tenant:runtime", version, invocation("trace-pools-run")));
}

// ---- An executor that a host's event loop pumps ----

TEST(ProgramRuntimeExecutorTest, SynchronousCallsAreRefusedOnAHostPumpedExecutor) {
    ExecutorFixture fixture(1);
    fixture.runtime.reset();
    const auto version = fixture.admit("executor-record");

    HostedRuntime hosted;
    auto          config = runtime_config(fixture);
    config.executor      = hosted.loop.executor();
    EXPECT_TRUE(async::is_host_pumped(config.executor));
    ProgramRuntime runtime(std::move(config));

    try {
        (void)runtime.start("tenant:runtime", version, invocation("trace-refused"));
        FAIL() << "a synchronous start was accepted";
    } catch (const ProgramBlockingCallRefused& error) {
        EXPECT_EQ(error.operation(), "ProgramRuntime::start");
        EXPECT_EQ(error.alternative(), "ProgramRuntime::start_async");
        EXPECT_NE(std::string(error.what()).find("start_async"), std::string::npos);
        EXPECT_NE(dynamic_cast<const graph::ConfigurationFailure*>(&error), nullptr);
    }
    EXPECT_THROW((void)runtime.run("tenant:runtime", version, invocation("trace-refused-run")),
                 ProgramBlockingCallRefused);
    EXPECT_THROW((void)runtime.reconnect("tenant:runtime", "run-absent"), ProgramBlockingCallRefused);
    // Nothing was started: the executor has nothing to run.
    EXPECT_FALSE(hosted.host->step());
}

TEST(ProgramRuntimeExecutorTest, AProgramRunsOnAHostPumpedExecutorWithoutAThread) {
    forget_node_threads();
    ExecutorFixture fixture(1);
    fixture.runtime.reset();
    const auto version = fixture.admit("executor-record");

    HostedRuntime hosted;
    auto          config = runtime_config(fixture);
    config.executor      = hosted.loop.executor();
    const neograph::test::ThreadCensus census;
    ProgramRuntime runtime(std::move(config));

    bool                         done = false;
    std::exception_ptr           failure;
    std::optional<ProgramResult> result;
    hosted.loop.spawn(
        runtime.run_async("tenant:runtime", version, invocation("trace-host")),
        [&](std::exception_ptr error, ProgramResult value) {
            failure = error;
            if (!error) result = std::move(value);
            done = true;
        });
    ASSERT_TRUE(hosted.host->run_until([&] { return done; }));
    if (failure) std::rethrow_exception(failure);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status(), ProgramTerminalStatus::Completed);

    // The node ran in a host turn, on this thread, and the runtime started no thread.
    const auto nodes = node_threads();
    ASSERT_EQ(nodes.size(), 1U);
    EXPECT_EQ(nodes.front(), std::this_thread::get_id());
    if (census.available()) {
        const auto started = census.started();
        EXPECT_TRUE(started.empty()) << "the runtime started " << started.size() << " thread(s)";
    }
}

TEST(ProgramRuntimeExecutorTest, AHandleCannotBeWaitedOnWhileTheHostLoopMustRunTheProgram) {
    ExecutorFixture fixture(1);
    fixture.runtime.reset();
    const auto version = fixture.admit("executor-wait");

    HostedRuntime hosted;
    auto          config = runtime_config(fixture);
    config.executor      = hosted.loop.executor();
    ProgramRuntime runtime(std::move(config));

    std::optional<ProgramHandle> handle;
    std::exception_ptr           failure;
    hosted.loop.spawn(start_and_keep(runtime, version, invocation("trace-wait"), handle),
                      [&](std::exception_ptr error, int) { failure = error; });
    ASSERT_TRUE(hosted.host->run_until([&] { return handle.has_value() || failure; }));
    if (failure) std::rethrow_exception(failure);
    // The node waits on a timer that only a later turn of the host loop can fire. A blocking wait here would wait for
    // a turn that only this thread can run.
    try {
        (void)handle->wait();
        FAIL() << "a blocking wait was accepted";
    } catch (const ProgramBlockingCallRefused& error) {
        EXPECT_EQ(error.alternative(), "ProgramHandle::wait_async");
    }
    EXPECT_FALSE(handle->try_result().has_value());
    handle->cancel();
    ASSERT_TRUE(hosted.host->run_until([&] { return handle->try_result().has_value(); }));
    // With the result in, the same call returns it.
    EXPECT_EQ(handle->wait().status(), ProgramTerminalStatus::Cancelled);
}

TEST(ProgramRuntimeExecutorTest, ADeadlineTimerFiresThroughTheHostLoop) {
    ExecutorFixture fixture(1);
    fixture.runtime.reset();
    const auto version = fixture.admit("executor-wait");

    HostedRuntime hosted;
    auto          config = runtime_config(fixture);
    config.executor      = hosted.loop.executor();
    ProgramRuntime runtime(std::move(config));

    bool                         done = false;
    std::optional<ProgramResult> result;
    const auto                   started = std::chrono::steady_clock::now();
    hosted.loop.spawn(
        runtime.run_async("tenant:runtime", version, invocation("trace-host-deadline", 200)),
        [&](std::exception_ptr error, ProgramResult value) {
            if (!error) result = std::move(value);
            done = true;
        });
    ASSERT_TRUE(hosted.host->run_until([&] { return done; }));
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status(), ProgramTerminalStatus::TimedOut);
    EXPECT_LT(std::chrono::steady_clock::now() - started, 4s);
}

TEST(ProgramRuntimeExecutorTest, EveryCallHasAnAwaitableFormThatRunsOnTheExecutor) {
    forget_node_threads();
    ExecutorFixture fixture(1);
    fixture.runtime.reset();
    const auto version = fixture.admit("executor-record");

    HostedRuntime hosted;
    auto          config = runtime_config(fixture);
    config.executor      = hosted.loop.executor();
    ProgramRuntime runtime(std::move(config));

    bool               done = false;
    std::exception_ptr failure;
    std::string        run_id;
    std::optional<ProgramResult> first;
    std::optional<ProgramResult> reconnected;
    auto flow = [&]() -> asio::awaitable<int> {
        auto handle = co_await runtime.start_async("tenant:runtime", version, invocation("trace-flow"));
        run_id      = handle.run_id();
        first       = co_await handle.wait_async();
        auto again  = co_await runtime.reconnect_async("tenant:runtime", run_id);
        reconnected = co_await again.wait_async();
        co_return 0;
    };
    hosted.loop.spawn(flow(), [&](std::exception_ptr error, int) {
        failure = error;
        done    = true;
    });
    ASSERT_TRUE(hosted.host->run_until([&] { return done; }));
    if (failure) std::rethrow_exception(failure);
    ASSERT_TRUE(first && reconnected);
    EXPECT_EQ(first->status(), ProgramTerminalStatus::Completed);
    EXPECT_EQ(reconnected->status(), ProgramTerminalStatus::Completed);
    EXPECT_EQ(reconnected->run_id(), run_id);
}

// ---- Store calls the run awaits (#556) ----

TEST(ProgramRuntimeExecutorTest, AStoreThatOffloadsIsAwaitedByTheRunOnItsPoolThreads) {
    forget_node_threads();
    auto            journal = std::make_shared<OffloadingJournal>();
    ExecutorFixture fixture(1, {}, journal);
    fixture.runtime.reset();
    const auto version = fixture.admit("executor-record");

    asio::io_context io;
    auto             work = asio::make_work_guard(io);
    std::thread      io_thread([&] { io.run(); });
    const auto       io_id = io_thread.get_id();

    auto config     = runtime_config(fixture);
    config.executor = io.get_executor();
    {
        ProgramRuntime runtime(std::move(config));
        auto           handle = runtime.start("tenant:runtime", version, invocation("trace-offload"));
        const auto     result = handle.wait();
        EXPECT_EQ(result.status(), ProgramTerminalStatus::Completed);
    }
    work.reset();
    io_thread.join();

    // A read the attempt awaits ran on a pool thread: a thread of neither the caller nor the executor.
    std::size_t pool_threads = 0;
    for (const auto id : journal->threads())
        if (id != std::this_thread::get_id() && id != io_id) ++pool_threads;
    EXPECT_GE(pool_threads, 1U);
}

TEST(ProgramRuntimeExecutorTest, ARunWaitingForAStoreLeavesTheExecutorFreeForAnotherRun) {
    forget_node_threads();
    auto            journal = std::make_shared<OffloadingJournal>();
    ExecutorFixture fixture(1, {}, journal);
    fixture.runtime.reset();
    const auto version = fixture.admit("executor-record");

    asio::io_context io;
    auto             work = asio::make_work_guard(io);
    std::thread      io_thread([&] { io.run(); });
    journal->hold_first_pool_operation(std::this_thread::get_id(), io_thread.get_id());

    auto config     = runtime_config(fixture);
    config.executor = io.get_executor();
    {
        ProgramRuntime runtime(std::move(config));
        auto           first = runtime.start("tenant:runtime", version, invocation("trace-held"));
        // The first run's attempt is waiting for its store call on a pool thread.
        EXPECT_TRUE(journal->wait_for_gate(kEventBound));

        // The executor has one thread. If the attempt were waiting on it, a second run could not run.
        auto second  = runtime.start("tenant:runtime", version, invocation("trace-free"));
        auto outcome = std::async(std::launch::async, [&] { return second.wait(); });
        const bool second_finished = outcome.wait_for(kEventBound) == std::future_status::ready;
        journal->release_gate();
        EXPECT_TRUE(second_finished) << "the second run could not run while the first waited for its store";
        if (second_finished) EXPECT_EQ(outcome.get().status(), ProgramTerminalStatus::Completed);
        else outcome.wait();
        EXPECT_EQ(first.wait().status(), ProgramTerminalStatus::Completed);
    }
    work.reset();
    io_thread.join();
}

TEST(ProgramRuntimeExecutorTest, AStoreThatCompletesLaterServesAProgramRunByTheHostLoop) {
    ExecutorFixture fixture(1, {}, std::make_shared<DelayedJournal>());
    fixture.runtime.reset();
    const auto version = fixture.admit("executor-record");

    HostedRuntime hosted;
    auto          config = runtime_config(fixture);
    config.executor      = hosted.loop.executor();
    ProgramRuntime runtime(std::move(config));

    // The runtime's entry points await their stores on the host loop (#557), so a store that completes in a later turn
    // is served: nothing waits for it, and nothing is refused.
    bool                         done = false;
    std::exception_ptr           failure;
    std::optional<ProgramResult> result;
    hosted.loop.spawn(runtime.run_async("tenant:runtime", version, invocation("trace-late")),
                      [&](std::exception_ptr error, ProgramResult value) {
                          failure = error;
                          if (!error) result = std::move(value);
                          done = true;
                      });
    ASSERT_TRUE(hosted.host->run_until([&] { return done; }));
    if (failure) std::rethrow_exception(failure);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status(), ProgramTerminalStatus::Completed);

    // The synchronous form is still refused there, before it touches a store.
    try {
        (void)runtime.start("tenant:runtime", version, invocation("trace-late-sync"));
        FAIL() << "a synchronous start was accepted";
    } catch (const ProgramBlockingCallRefused& error) {
        EXPECT_EQ(error.operation(), "ProgramRuntime::start");
        EXPECT_EQ(error.alternative(), "ProgramRuntime::start_async");
    }
}

TEST(ProgramRuntimeExecutorTest, AStoreThatCompletesLaterIsRefusedBySynchronousCallsInsideAHostTurn) {
    // A runtime with its own pools, called from a handler of an unrelated host loop: the call would wait for a store that
    // only a later turn of that loop can complete, so it is refused before the store is touched.
    ExecutorFixture fixture(1, {}, std::make_shared<DelayedJournal>());
    const auto      version = fixture.admit("executor-record");

    HostedRuntime hosted;
    std::optional<std::string> verdict;
    auto call = [&]() -> asio::awaitable<int> {
        try {
            (void)fixture.runtime->start("tenant:runtime", version, invocation("trace-in-turn"));
            verdict = "started";
        } catch (const ProgramBlockingCallRefused& error) {
            verdict = error.operation();
        }
        co_return 0;
    };
    hosted.loop.spawn(call(), [](std::exception_ptr, int) {});
    ASSERT_TRUE(hosted.host->run_until([&] { return verdict.has_value(); }));
    EXPECT_EQ(*verdict, "ProgramRuntime::start");
}

TEST(ProgramRuntimeExecutorTest, AStoreThatCompletesLaterServesARuntimeWithItsOwnPools) {
    // Without an executor of the host's, a thread that waits for a store blocks nothing but itself, so the same store
    // that a host loop refuses completes the run: the entry points wait for it, and the attempt awaits it.
    ExecutorFixture fixture(1, {}, std::make_shared<DelayedJournal>());
    const auto      version = fixture.admit("executor-record");
    const auto      result  = fixture.runtime->run("tenant:runtime", version, invocation("trace-pools"));
    EXPECT_EQ(result.status(), ProgramTerminalStatus::Completed);
    const auto record = fixture.journal->load("tenant:runtime", result.run_id());
    ASSERT_TRUE(record);
    EXPECT_EQ(record->continuation().state, ContinuationState::Completed);
}

TEST(ProgramRuntimeExecutorTest, AViewWithoutAPolicyRefusesToWaitForAStoreInsideAHostTurn) {
    HostedRuntime hosted;
    const ProgramCoreToolGrantContext context{"tenant:runtime", "version-1", "run-1", "root", 1, "binding-1"};
    const BlockingProgramCoreToolGrantStore view(std::make_shared<LaterGrantStore>());

    // Called from the host's own thread, outside a turn, the view waits for the store, as a view always has.
    EXPECT_FALSE(view.load(context));

    // Called by a handler of the loop, it would block the thread that has to turn the loop: it refuses, with no policy.
    std::optional<std::string> verdict;
    hosted.loop.spawn(read_grant_in_a_turn(view, context, verdict), [](std::exception_ptr, int) {});
    ASSERT_TRUE(hosted.host->run_until([&] { return verdict.has_value(); }));
    EXPECT_EQ(*verdict, "ProgramCoreToolGrantStore::load");
}

// ---- A checkpoint store whose pool is exhausted when the run reaches it ----

#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES_CHECKPOINT)
namespace neograph::graph::test_access {
/// Takes and returns a pool slot of a PostgreSQL store without running a query.
class PostgresCheckpointStoreTestAccess {
public:
    static std::size_t acquire(PostgresCheckpointStore& store) { return store.acquire_slot(); }
    static void        release(PostgresCheckpointStore& store, std::size_t slot) { store.release_slot(slot); }
};
}  // namespace neograph::graph::test_access

namespace {

using PoolAccess = graph::test_access::PostgresCheckpointStoreTestAccess;

/// A one-connection PostgreSQL checkpoint store that is busy whenever an operation reaches it. Each operation, before
/// it runs, finds the only connection taken by another user whose way of giving it back is a handler on the executor
/// that the run's coroutines use: the position of an asynchronous operation of the store that is waiting for its
/// socket. An operation that waits for the connection while holding a thread of that executor can then never be
/// served; an operation that suspends its coroutine can.
class BusyPoolStore final : public graph::PostgresCheckpointStore {
    using Base = graph::PostgresCheckpointStore;

public:
    explicit BusyPoolStore(const std::string& url) : Base(url, 1) {}

    /// The executor whose handlers return the connection, and the thread that runs them.
    void serve_on(asio::any_io_executor executor, std::thread::id thread) {
        executor_ = std::move(executor);
        thread_   = thread;
    }
    /// The synchronous operations that were entered on the executor's thread.
    std::vector<std::string> blocking_operations() const {
        std::lock_guard lock(mutex_);
        return blocking_;
    }
    /// Gives every connection that the executor has not returned back, from the calling thread, and takes none from
    /// then on. A test calls it once when the run did not finish, so that every thread waiting for a connection can
    /// end, later operations do not wait again, and the test can fail.
    void return_connections() {
        std::vector<std::shared_ptr<Return>> pending;
        {
            std::lock_guard lock(mutex_);
            released_ = true;
            pending   = returns_;
        }
        for (const auto& item : pending) item->run(*this);
    }
    std::size_t operations() const {
        std::lock_guard lock(mutex_);
        return operations_;
    }

    void save(const graph::Checkpoint& checkpoint) override {
        busy("save", true);
        Base::save(checkpoint);
    }
    std::optional<graph::Checkpoint> load_latest(const std::string& thread_id) override {
        busy("load_latest", true);
        return Base::load_latest(thread_id);
    }
    std::optional<graph::Checkpoint> load_by_id(const std::string& id) override {
        busy("load_by_id", true);
        return Base::load_by_id(id);
    }
    std::vector<graph::Checkpoint> list(const std::string& thread_id, int limit) override {
        busy("list", true);
        return Base::list(thread_id, limit);
    }
    void delete_thread(const std::string& thread_id) override {
        busy("delete_thread", true);
        Base::delete_thread(thread_id);
    }
    void put_writes(const std::string& thread_id, const std::string& parent_checkpoint_id,
                    const graph::PendingWrite& write) override {
        busy("put_writes", true);
        Base::put_writes(thread_id, parent_checkpoint_id, write);
    }
    std::vector<graph::PendingWrite> get_writes(const std::string& thread_id,
                                                const std::string& parent_checkpoint_id) override {
        busy("get_writes", true);
        return Base::get_writes(thread_id, parent_checkpoint_id);
    }
    void clear_writes(const std::string& thread_id, const std::string& parent_checkpoint_id) override {
        busy("clear_writes", true);
        Base::clear_writes(thread_id, parent_checkpoint_id);
    }
    bool requires_managed_budget(const std::string& thread_id) override {
        busy("requires_managed_budget", true);
        return Base::requires_managed_budget(thread_id);
    }

    asio::awaitable<void> save_async(const graph::Checkpoint& checkpoint) override {
        busy("save_async", false);
        co_await Base::save_async(checkpoint);
    }
    asio::awaitable<std::optional<graph::Checkpoint>> load_latest_async(const std::string& thread_id) override {
        busy("load_latest_async", false);
        co_return co_await Base::load_latest_async(thread_id);
    }
    asio::awaitable<std::optional<graph::Checkpoint>> load_by_id_async(const std::string& id) override {
        busy("load_by_id_async", false);
        co_return co_await Base::load_by_id_async(id);
    }
    asio::awaitable<std::vector<graph::Checkpoint>> list_async(const std::string& thread_id, int limit) override {
        busy("list_async", false);
        co_return co_await Base::list_async(thread_id, limit);
    }
    asio::awaitable<void> delete_thread_async(const std::string& thread_id) override {
        busy("delete_thread_async", false);
        co_await Base::delete_thread_async(thread_id);
    }
    asio::awaitable<void> put_writes_async(const std::string& thread_id, const std::string& parent_checkpoint_id,
                                           const graph::PendingWrite& write) override {
        busy("put_writes_async", false);
        co_await Base::put_writes_async(thread_id, parent_checkpoint_id, write);
    }
    asio::awaitable<std::vector<graph::PendingWrite>> get_writes_async(
        const std::string& thread_id, const std::string& parent_checkpoint_id) override {
        busy("get_writes_async", false);
        co_return co_await Base::get_writes_async(thread_id, parent_checkpoint_id);
    }
    asio::awaitable<void> clear_writes_async(const std::string& thread_id,
                                             const std::string& parent_checkpoint_id) override {
        busy("clear_writes_async", false);
        co_await Base::clear_writes_async(thread_id, parent_checkpoint_id);
    }
    asio::awaitable<bool> requires_managed_budget_async(std::string thread_id) override {
        busy("requires_managed_budget_async", false);
        co_return co_await Base::requires_managed_budget_async(std::move(thread_id));
    }

private:
    struct Return {
        std::size_t       slot = 0;
        std::atomic<bool> done{false};
        void              run(BusyPoolStore& store) {
            if (!done.exchange(true)) PoolAccess::release(store, slot);
        }
    };

    void busy(const char* operation, bool synchronous) {
        {
            std::lock_guard lock(mutex_);
            if (synchronous && std::this_thread::get_id() == thread_) blocking_.emplace_back(operation);
            if (released_) return;
        }
        auto taken  = std::make_shared<Return>();
        taken->slot = PoolAccess::acquire(*this);
        {
            std::lock_guard lock(mutex_);
            ++operations_;
            returns_.push_back(taken);
        }
        asio::post(executor_, [this, taken] { taken->run(*this); });
    }

    asio::any_io_executor                executor_;
    std::thread::id                      thread_;
    mutable std::mutex                   mutex_;
    std::vector<std::string>             blocking_;
    std::vector<std::shared_ptr<Return>> returns_;
    std::size_t                          operations_ = 0;
    bool                                 released_   = false;
};

/// Runs `version` on a single-thread executor over a store with one busy connection, and reports whether the run
/// ended. The wait is bounded only so that a run that cannot end fails the test instead of hanging the suite.
struct BusyPoolRun {
    bool                     finished = false;
    ProgramTerminalStatus    status   = ProgramTerminalStatus::Failed;
    std::vector<std::string> blocking;
    std::size_t              operations = 0;
};

BusyPoolRun run_over_busy_pool(const std::function<ProgramVersion(ExecutorFixture&)>& admit,
                               const std::shared_ptr<BusyPoolStore>& store, ExecutionGuarantee guarantee,
                               bool allow_javascript) {
    ExecutorFixture fixture(1, store, {}, {}, guarantee, allow_javascript);
    fixture.runtime.reset();
    const auto version = admit(fixture);

    asio::io_context io;
    auto             work = asio::make_work_guard(io);
    std::thread      io_thread([&] { io.run(); });
    store->serve_on(io.get_executor(), io_thread.get_id());

    auto config     = runtime_config(fixture);
    config.executor = io.get_executor();
    BusyPoolRun report;
    {
        ProgramRuntime runtime(std::move(config));
        auto           handle  = runtime.start("tenant:runtime", version, invocation("trace-busy-pool"));
        auto           outcome = std::async(std::launch::async, [&] { return handle.wait(); });
        report.finished        = outcome.wait_for(kEventBound) == std::future_status::ready;
        if (!report.finished) store->return_connections();
        report.status = outcome.get().status();
    }
    report.blocking   = store->blocking_operations();
    report.operations = store->operations();
    work.reset();
    io_thread.join();
    return report;
}

std::string describe_blocking(const BusyPoolRun& run) {
    std::string text = "synchronous store operations entered on the executor thread:";
    for (const auto& name : run.blocking) text += " " + name;
    return text;
}

}  // namespace

TEST(ProgramRuntimeExecutorTest, ACoreResultIsReadFromAnExhaustedCheckpointPoolWithoutHoldingTheExecutor) {
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url) GTEST_SKIP() << "PostgreSQL test URL is required";
    auto store = std::make_shared<BusyPoolStore>(url);
    const auto run = run_over_busy_pool(
        [](ExecutorFixture& fixture) { return fixture.admit("executor-record"); },
        store, ExecutionGuarantee::Strict, false);
    EXPECT_TRUE(run.finished) << "the run did not end: its coroutine waits for a connection on the executor's only "
                                 "thread, so the handler that returns the connection cannot run; "
                              << describe_blocking(run);
    EXPECT_EQ(run.status, ProgramTerminalStatus::Completed);
    EXPECT_TRUE(run.blocking.empty()) << describe_blocking(run);
    EXPECT_GT(run.operations, 0U);
}

TEST(ProgramRuntimeExecutorTest, ATerminalCheckpointIsSavedToAnExhaustedCheckpointPoolWithoutHoldingTheExecutor) {
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url) GTEST_SKIP() << "PostgreSQL test URL is required";
    auto store = std::make_shared<BusyPoolStore>(url);
    const auto run = run_over_busy_pool(
        [](ExecutorFixture& fixture) {
            return fixture.admit_javascript(
                R"JS(
                    export function define() {
                        const graph = ng.graph("main");
                        graph.channel("value", {reducer: "runtime-overwrite", initial: ""});
                        graph.node("work", {type: "executor-record"});
                        graph.entry("work");
                        graph.exit("work");
                        return graph;
                    }

                    export function* main() {
                        return {finished: true};
                    }
                )JS");
        },
        store, ExecutionGuarantee::Unmanaged, true);
    EXPECT_TRUE(run.finished) << "the run did not end: its coroutine waits for a connection on the executor's only "
                                 "thread, so the handler that returns the connection cannot run; "
                              << describe_blocking(run);
    EXPECT_EQ(run.status, ProgramTerminalStatus::Completed);
    EXPECT_TRUE(run.blocking.empty()) << describe_blocking(run);
}
#endif

// ---- The operation lock ----

TEST(ProgramOperationLockTest, GrantsInOrderAndNeverToTwoHoldersAtOnce) {
    neograph::program::detail::OperationLock lock;
    asio::io_context      io;
    std::vector<int>      order;
    int                   inside = 0;
    int                   peak   = 0;
    auto contender = [&](int id) -> asio::awaitable<void> {
        auto guard = co_await lock.lock_async();
        ++inside;
        peak = std::max(peak, inside);
        order.push_back(id);
        asio::steady_timer pause(co_await asio::this_coro::executor);
        pause.expires_after(2ms);
        co_await pause.async_wait(asio::use_awaitable);
        --inside;
    };
    for (int id = 0; id < 5; ++id) asio::co_spawn(io, contender(id), asio::detached);
    io.run();
    EXPECT_EQ(peak, 1);
    EXPECT_EQ(order, (std::vector<int>{0, 1, 2, 3, 4}));
    EXPECT_TRUE(lock.try_lock().has_value());
}

// A thread that waits for the lock through the synchronous path runs its coroutine on a private io_context, which the
// thread destroys when it exits. The releasing thread must be finished with that context's wake-up primitives by then.
// Several drivers run at once so that a releasing thread is often preempted inside the hand-over while its waiter ends.
TEST(ProgramOperationLockTest, AShortLivedSynchronousWaiterMayExitRightAfterTheHandOver) {
    constexpr int kDrivers = 8;
    constexpr int kRounds  = 500;
    auto          driver   = [] {
        for (int round = 0; round < kRounds; ++round) {
            neograph::program::detail::OperationLock lock;
            auto                                     held = lock.try_lock();
            ASSERT_TRUE(held.has_value());
            std::promise<void> arrived;
            std::thread        waiter([&] {
                neograph::program::detail::run_to_completion(
                    [&]() -> asio::awaitable<void> {
                        arrived.set_value();
                        auto guard = co_await lock.lock_async();
                    }(),
                    "operation lock hand-over");
            });
            arrived.get_future().get();
            held->unlock();  // hands the lock over by a post to the waiter's context; the waiter then ends and exits
            waiter.join();
            EXPECT_TRUE(lock.try_lock().has_value());
        }
    };
    std::vector<std::thread> drivers;
    for (int i = 0; i < kDrivers; ++i) drivers.emplace_back(driver);
    for (auto& d : drivers) d.join();
}

TEST(ProgramOperationLockTest, ABlockingCallerWaitsForAnAwaitingHolder) {
    neograph::program::detail::OperationLock lock;
    asio::io_context      io;
    auto                  work = asio::make_work_guard(io);
    std::thread           io_thread([&] { io.run(); });
    std::promise<void>    held;
    std::promise<void>    release;
    auto                  release_future = release.get_future().share();
    asio::co_spawn(
        io,
        [&]() -> asio::awaitable<void> {
            auto guard = co_await lock.lock_async();
            held.set_value();
            asio::steady_timer pause(co_await asio::this_coro::executor);
            pause.expires_after(50ms);
            co_await pause.async_wait(asio::use_awaitable);
        },
        asio::detached);
    held.get_future().get();
    EXPECT_FALSE(lock.try_lock().has_value());
    const auto started = std::chrono::steady_clock::now();
    {
        auto guard = lock.lock_blocking();
        EXPECT_TRUE(guard.owns());
        EXPECT_GE(std::chrono::steady_clock::now() - started, 30ms);
    }
    EXPECT_TRUE(lock.try_lock().has_value());
    work.reset();
    io_thread.join();
}

namespace {

asio::awaitable<void> park_coroutine(std::vector<std::function<void()>>& continuations) {
    const auto executor = co_await asio::this_coro::executor;
    co_await asio::async_initiate<decltype(asio::use_awaitable), void()>(
        [&continuations, executor](auto handler) {
            using Handler   = std::decay_t<decltype(handler)>;
            auto completion = std::make_shared<Handler>(std::move(handler));
            continuations.push_back([executor, completion]() mutable {
                asio::post(executor, [completion] { (*completion)(); });
            });
        },
        asio::use_awaitable);
}

class FirstPublicationParkingJournal final : public ProgramTransitionStore {
public:
    NG_FORWARD_RELATION_ASYNC(*inner_, ;)
    FirstPublicationParkingJournal() : inner_(std::make_shared<InMemoryProgramTransitionStore>()) {}

    bool wait_for_parked(std::size_t target, std::chrono::milliseconds limit) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, limit, [this, target] { return parked_runs_.size() >= target; });
    }

    std::size_t parked_count() const {
        std::lock_guard lock(mutex_);
        return parked_runs_.size();
    }

    void release_all() {
        std::vector<std::function<void()>> continuations;
        {
            std::lock_guard lock(mutex_);
            released_ = true;
            continuations.swap(continuations_);
        }
        for (auto& resume : continuations) resume();
    }

    asio::awaitable<std::optional<ProgramRunRecord>> load(std::string_view owner_scope, std::string_view run_id) const override {
        co_return co_await inner_->load(owner_scope, run_id);
    }
    asio::awaitable<std::optional<ProgramJournalRecord>> latest(std::string_view owner_scope, std::string_view run_id) const override {
        co_return co_await inner_->latest(owner_scope, run_id);
    }
    asio::awaitable<std::optional<ProgramRunPublicationHead>> load_run_publication_head(std::string_view owner_scope, std::string_view run_id) const override {
        co_return co_await inner_->load_run_publication_head(owner_scope, run_id);
    }
    asio::awaitable<std::vector<ProgramEvent>> load_events(std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const override {
        co_return co_await inner_->load_events(owner_scope, run_id, after_sequence);
    }
    asio::awaitable<std::vector<ProgramEffectOutboxEntry>> load_effects(std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const override {
        co_return co_await inner_->load_effects(owner_scope, run_id, after_sequence);
    }
    asio::awaitable<std::vector<ProgramJavaScriptCommandJournalEntry>> load_javascript_commands(std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const override {
        co_return co_await inner_->load_javascript_commands(owner_scope, run_id, after_sequence);
    }
    asio::awaitable<std::optional<ProgramCommandPublicationHead>> load_command_publication_head(std::string_view owner_scope, std::string_view run_id) const override {
        co_return co_await inner_->load_command_publication_head(owner_scope, run_id);
    }
    asio::awaitable<std::vector<ProgramContextPublication>> load_context_publications(std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const override {
        co_return co_await inner_->load_context_publications(owner_scope, run_id, after_sequence);
    }
    asio::awaitable<std::vector<HookOutboxEntry>> load_hook_outbox_entries(std::string_view owner_scope, std::string_view run_id) const override {
        co_return co_await inner_->load_hook_outbox_entries(owner_scope, run_id);
    }
    asio::awaitable<ProgramEffectiveRuntimeState> load_effective_runtime_state(std::string_view owner_scope, std::string_view run_id) const override {
        co_return co_await inner_->load_effective_runtime_state(owner_scope, run_id);
    }
    asio::awaitable<std::vector<ProgramChildSynthesisRecord>> load_child_syntheses(std::string_view owner_scope, std::string_view run_id) const override {
        co_return co_await inner_->load_child_syntheses(owner_scope, run_id);
    }
    asio::awaitable<std::optional<MigrationPlan>> load_migration_plan(std::string_view owner_scope, std::string_view run_id) const override {
        co_return co_await inner_->load_migration_plan(owner_scope, run_id);
    }
    asio::awaitable<std::optional<ProgramRunLineage>> load_lineage(std::string_view owner_scope, std::string_view lineage_id) const override {
        co_return co_await inner_->load_lineage(owner_scope, lineage_id);
    }
    asio::awaitable<std::optional<ProgramRunLineage>> load_run_lineage(std::string_view owner_scope, std::string_view run_id) const override {
        co_return co_await inner_->load_run_lineage(owner_scope, run_id);
    }
    asio::awaitable<std::optional<ProgramRunLineage>> load_lineage_head(std::string_view owner_scope, std::string_view lineage_id, std::string_view head_id) const override {
        co_return co_await inner_->load_lineage_head(owner_scope, lineage_id, head_id);
    }
    asio::awaitable<std::optional<ProgramRunGeneration>> load_generation(std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const override {
        co_return co_await inner_->load_generation(owner_scope, lineage_id, generation);
    }
    asio::awaitable<std::optional<ProgramTransitionPublication>> load_generation_initial_publication(std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const override {
        co_return co_await inner_->load_generation_initial_publication(owner_scope, lineage_id, generation);
    }
    asio::awaitable<std::optional<GraphMigrationCapsule>> load_graph_migration_capsule(std::string_view owner_scope, std::string_view source_run_id, std::string_view source_lineage_head_id) const override {
        co_return co_await inner_->load_graph_migration_capsule(owner_scope, source_run_id, source_lineage_head_id);
    }
    asio::awaitable<std::optional<ProgramExecutionLease>> load_execution_lease(std::string_view owner_scope, std::string_view run_id) const override {
        co_return co_await inner_->load_execution_lease(owner_scope, run_id);
    }
    asio::awaitable<ProgramTransitionPublishResult> compare_publish(std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence, ProgramTransitionPublication publication) override {
        if (!expected_journal_head.empty()) {
            const auto executor = co_await asio::this_coro::executor;
            auto       token    = asio::bind_executor(executor, asio::use_awaitable);
            co_await asio::async_initiate<decltype(token), void()>(
                [this, executor, run_id = publication.run_record.run_id()](auto handler) {
                    using Handler   = std::decay_t<decltype(handler)>;
                    auto completion = std::make_shared<Handler>(std::move(handler));
                    bool resume_now = false;
                    {
                        std::lock_guard lock(mutex_);
                        if (released_ || !parked_runs_.insert(run_id).second) {
                            resume_now = true;
                        } else {
                            continuations_.push_back([executor, completion]() mutable {
                                asio::post(executor, [completion] { (*completion)(); });
                            });
                            changed_.notify_all();
                        }
                    }
                    if (resume_now) asio::post(executor, [completion] { (*completion)(); });
                },
                token);
        }
        co_return co_await inner_->compare_publish(owner_scope, expected_journal_head, expected_fence, std::move(publication));
    }
    asio::awaitable<ProgramTransitionPublishResult> compare_publish_execution(std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence, ProgramTransitionPublication publication, std::optional<ProgramExecutionLease> expected_lease, std::optional<ProgramExecutionLease> next_lease) override {
        co_return co_await inner_->compare_publish_execution(owner_scope, expected_journal_head, expected_fence, std::move(publication), std::move(expected_lease), std::move(next_lease));
    }
    asio::awaitable<ProgramTransitionPublishResult> compare_publish_graph_safe_point(std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence, ProgramTransitionPublication publication, const ProgramGraphSafePointEvidence& evidence, const GraphMigrationCapsule& capsule, const ProgramExecutionLease& execution_lease) override {
        co_return co_await inner_->compare_publish_graph_safe_point(owner_scope, expected_journal_head, expected_fence, std::move(publication), evidence, capsule, execution_lease);
    }
    asio::awaitable<ProgramTransitionPublishResult> compare_publish_takeover(std::string_view owner_scope, std::string_view run_id, std::string_view expected_journal_head, std::uint64_t expected_fence) override {
        co_return co_await inner_->compare_publish_takeover(owner_scope, run_id, expected_journal_head, expected_fence);
    }
    asio::awaitable<ProgramTransitionPublishResult> compare_publish_takeover_execution(std::string_view owner_scope, std::string_view run_id, std::string_view expected_journal_head, std::uint64_t expected_fence, ProgramExecutionLease expected_lease) override {
        co_return co_await inner_->compare_publish_takeover_execution(owner_scope, run_id, expected_journal_head, expected_fence, std::move(expected_lease));
    }

private:
    std::shared_ptr<InMemoryProgramTransitionStore> inner_;
    mutable std::mutex                              mutex_;
    std::condition_variable                         changed_;
    std::set<std::string>                           parked_runs_;
    std::vector<std::function<void()>>              continuations_;
    bool                                            released_ = false;
};

}  // namespace

namespace {

// Runs every handler that is ready on `ioc` and returns when none is: coroutines that are parked do not keep it going.
void run_ready(asio::io_context& ioc) {
    ioc.restart();
    ioc.poll();
}

}  // namespace

TEST(ProgramOperationLockTest, KeyedOperationLockHasNoCollisions) {
    neograph::program::detail::KeyedOperationLock lock;
    asio::io_context                              ioc(1);
    std::vector<std::function<void()>>            continuations;
    int                                           holders = 0;

    for (int index = 0; index < 258; ++index) {
        asio::co_spawn(
            ioc,
            [&, index]() -> asio::awaitable<void> {
                auto guard = co_await lock.lock_async(
                    {"coord", "tenant:runtime", "run-" + std::to_string(index)});
                ++holders;
                co_await park_coroutine(continuations);
                --holders;
            },
            asio::detached);
    }
    run_ready(ioc);
    EXPECT_EQ(holders, 258);
    EXPECT_EQ(continuations.size(), 258U);
    EXPECT_EQ(lock.size_for_test(), 258U);

    for (auto& resume : continuations) resume();
    run_ready(ioc);
    EXPECT_EQ(holders, 0);
    EXPECT_EQ(lock.size_for_test(), 0U);
}

TEST(ProgramOperationLockTest, KeyedOperationLockGrantsOneKeyInOrder) {
    neograph::program::detail::KeyedOperationLock            lock;
    const neograph::program::detail::KeyedOperationLock::Key key{"coord", "tenant:runtime", "run-shared"};
    asio::io_context                                         ioc(1);
    std::vector<std::function<void()>>                       continuations;
    std::vector<int>                                         order;
    int                                                      inside = 0;
    int                                                      peak   = 0;
    asio::cancellation_signal                                cancel;
    std::optional<std::size_t>                               cancelled_waiter_ended_after;
    std::size_t                                              released = 0;

    auto spawn_acquirer = [&](int index) {
        asio::co_spawn(
            ioc,
            [&, index]() -> asio::awaitable<void> {
                auto guard = co_await lock.lock_async(key);
                ++inside;
                peak = std::max(peak, inside);
                order.push_back(index);
                co_await park_coroutine(continuations);
                --inside;
            },
            asio::detached);
    };

    for (int index = 0; index < 128; ++index) spawn_acquirer(index);
    // A waiter that is cancelled while it waits keeps its place in the queue, takes its turn and releases.
    asio::co_spawn(
        ioc,
        [&]() -> asio::awaitable<void> {
            auto guard = co_await lock.lock_async(key);
            order.push_back(-1);
        },
        asio::bind_cancellation_slot(cancel.slot(), [&](std::exception_ptr) {
            cancelled_waiter_ended_after = released;
        }));
    for (int index = 128; index < 258; ++index) spawn_acquirer(index);

    run_ready(ioc);
    ASSERT_EQ(continuations.size(), 1U);
    EXPECT_EQ(inside, 1);
    EXPECT_EQ(lock.size_for_test(), 1U);

    cancel.emit(asio::cancellation_type::terminal);
    run_ready(ioc);
    EXPECT_FALSE(cancelled_waiter_ended_after.has_value());

    while (released < continuations.size()) {
        EXPECT_EQ(inside, 1);
        EXPECT_EQ(lock.size_for_test(), 1U);
        continuations[released++]();
        run_ready(ioc);
    }

    EXPECT_EQ(inside, 0);
    EXPECT_EQ(peak, 1);
    // 258 acquirers park in turn; the cancelled waiter took its turn after the 128th and released at once.
    EXPECT_EQ(released, 258U);
    ASSERT_TRUE(cancelled_waiter_ended_after.has_value());
    EXPECT_EQ(*cancelled_waiter_ended_after, 128U);
    ASSERT_EQ(order.size(), 259U);
    for (std::size_t position = 0; position < order.size(); ++position) {
        const int expected = position < 128 ? static_cast<int>(position)
                           : position == 128 ? -1
                                             : static_cast<int>(position) - 1;
        EXPECT_EQ(order[position], expected);
    }
    EXPECT_EQ(lock.size_for_test(), 0U);
}

#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_QUICKJS)
TEST(ProgramRuntimeExecutorTest, Runtime258RunsReachTheirFirstPublication) {
    auto            journal = std::make_shared<FirstPublicationParkingJournal>();
    ExecutorFixture fixture(4, {}, journal, {}, ExecutionGuarantee::Unmanaged, true);

    // The runs are started one after another, and each one's wall clock runs while it is parked, so the wall budget
    // has to outlast the whole start-up of the 258 runs on a slow host; it is a guard here, the subject is the
    // parking. The fixture's version and policy admit at most 60000 ms, so this test admits its own version under a
    // policy that differs from the fixture's in the wall-time ceiling only. A run that is not parked within
    // kEventBound fails the wait below, and a run that does not complete after the release ends TimedOut when this
    // budget expires, which the Completed expectation below reports.
    const RunBudget child_enabled_budget{
        static_cast<std::uint64_t>(std::chrono::milliseconds(kEventBound).count()),
        1000, 1000, 1, 4, 20, 0, 1, 1};
    auto policy_ceiling         = fixture.policy.budget_ceiling();
    policy_ceiling.wall_time_ms = child_enabled_budget.wall_time_ms;
    PolicySnapshotBuilder policy_builder;
    policy_builder.id(fixture.policy.id() + "-long-wall")
        .semantic_version(fixture.policy.semantic_version())
        .owner_scope(fixture.policy.owner_scope())
        .admission_profile(fixture.profile)
        .budget_ceiling(policy_ceiling)
        .minimum_execution_guarantee(fixture.policy.minimum_execution_guarantee());
    const auto      long_wall_policy = std::move(policy_builder).build();
    ProgramCompiler compiler(fixture.registry, {"program-runtime-test/v1"});
    const auto      bundle = compiler.compile(
        ProgramSource::from_javascript(
            "test:runtime-control.js",
            "export function define() {\n"
            "  const graph = ng.graph(\"main\");\n"
            "  graph.channel(\"value\", {reducer: \"runtime-overwrite\", initial: \"\"});\n"
            "  graph.node(\"work\", {type: \"executor-record\"});\n"
            "  graph.entry(\"work\");\n"
            "  graph.exit(\"work\");\n"
            "  return graph;\n"
            "}\n\n"
            "export function* main(input) {\n"
            "  return yield ng.callCore(\"main\", input, \"first\");\n"
            "}\n"),
        ProgramBudgetBounds{RunBudget{1, 0, 0, 1, 1, 1, 0, 0, 0}, child_enabled_budget});
    const auto version = fixture.catalog->admit(
        bundle, ProgramAdmission{"tenant:runtime", fixture.profile, long_wall_policy, {}});

    std::vector<ProgramHandle> handles;
    handles.reserve(258);
    for (int index = 0; index < 258; ++index) {
        handles.push_back(fixture.runtime->start(
            "tenant:runtime", version,
            ProgramInvocation{json::object(), child_enabled_budget,
                              "trace-258-" + std::to_string(index), {},
                              "run-258-" + std::to_string(index)}));
    }

    EXPECT_TRUE(journal->wait_for_parked(258, kEventBound));
    EXPECT_EQ(journal->parked_count(), 258U);
    journal->release_all();

    for (auto& handle : handles) {
        const auto result = handle.wait();
        EXPECT_EQ(result.status(), ProgramTerminalStatus::Completed);
    }
}
#endif

TEST(ProgramOperationLockTest, KeyedOperationLockStress) {
    neograph::program::detail::KeyedOperationLock lock;
    const std::array<neograph::program::detail::KeyedOperationLock::Key, 4> keys{{
        {"coord", "tenant:runtime", "key-0"},
        {"coord", "tenant:runtime", "key-1"},
        {"coord", "tenant:runtime", "key-2"},
        {"coord", "tenant:runtime", "key-3"},
    }};
    std::array<std::atomic<int>, 4> active{{0, 0, 0, 0}};
    std::atomic<bool>               overlap{false};
    std::vector<std::thread>        threads;
    threads.reserve(8);

    for (int thread_id = 0; thread_id < 8; ++thread_id) {
        threads.emplace_back([&, thread_id] {
            for (int cycle = 0; cycle < 20000; ++cycle) {
                const auto index = static_cast<std::size_t>((thread_id + cycle) & 3);
                auto       guard = lock.lock_blocking(keys[index]);
                if (active[index].fetch_add(1, std::memory_order_acq_rel) != 0)
                    overlap.store(true, std::memory_order_relaxed);
                if (active[index].fetch_sub(1, std::memory_order_acq_rel) != 1)
                    overlap.store(true, std::memory_order_relaxed);
            }
        });
    }
    for (auto& thread : threads) thread.join();

    EXPECT_FALSE(overlap.load());
    EXPECT_EQ(lock.size_for_test(), 0U);
}
