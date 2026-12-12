// Tests for declared CheckpointDurability (PerStep vs AtBarriers) behavior
// at the store, wrapper, and CommitQueue layers.

#include "fixtures/typed_provider.h"
#include "fixtures/unique_temp_dir.h"
#include "fixtures/wal_sync_log.h"
#include "../src/core/checkpoint_delta_internal.h"
#include "../src/core/managed_budget_journal.h"

#include <core/native.h>

#include <neograph/artifact_provider.h>
#include <neograph/async/run_sync.h>
#include <neograph/controlled_provider.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/graph/compiler.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/graph/registry.h>
#include <neograph/graph/run_context.h>
#include <neograph/graph/safe_point.h>
#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/graph/types.h>
#include <neograph/hook.h>
#include <neograph/hook_outbox.h>
#include <neograph/hook_runtime.h>
#include <neograph/provider.h>
#include <neograph/provider_outcome_codec.h>
#include <neograph/runtime_interposition_consumer.h>
#include <neograph/runtime_interposition_controller.h>
#include <neograph/sqlite_runtime_stores.h>
#include <neograph/tenant.h>
#include <neograph/tool_dispatch.h>
#include <neograph/tool_effect_broker.h>
#include <neograph/tool_execution.h>
#include <neograph/tool_set.h>

#if defined(NEOGRAPH_DURABILITY_HAVE_A2A)
#include <neograph/a2a/a2a_caller_node.h>
#include <neograph/a2a/client.h>
#define CPPHTTPLIB_OPENSSL_SUPPORT
#include <httplib.h>
#include "fixtures/endpoint_peer.h"
#endif

#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/use_future.hpp>
#include <gtest/gtest.h>
#include <sqlite3.h>

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace neograph;
using namespace neograph::graph;
using neograph::test::durability::EventLog;
using neograph::test::durability::WalSyncLog;
using StoreTestAccess = test_access::SqliteCheckpointStoreTestAccess;

Checkpoint make_checkpoint(const std::string& thread_id,
                           int step,
                           int value,
                           std::string parent_id = {}) {
    Checkpoint cp;
    cp.id = Checkpoint::generate_id();
    cp.thread_id = thread_id;
    cp.parent_id = std::move(parent_id);
    cp.current_node = "node_" + std::to_string(step);
    cp.next_nodes = {"__end__"};
    cp.interrupt_phase = CheckpointPhase::Completed;
    cp.step = step;
    cp.timestamp = static_cast<std::int64_t>(step) * 100 + 1;
    const auto ver = static_cast<std::uint64_t>(step + 1);
    cp.channel_values = json{
        {"channels", json{{"value", json{{"value", value}, {"version", ver}}}}},
        {"global_version", ver},
    };
    return cp;
}

Checkpoint make_managed_checkpoint(const ManagedBudgetLeaseScope& scope,
                                   int step,
                                   int value,
                                   std::string parent_id = {}) {
    Checkpoint cp = make_checkpoint(scope.thread_id, step, value, std::move(parent_id));
    cp.channel_values["provider_managed_budget"] = json{
        {"data",
         json{
             {"schema", "neograph.graph-managed-bank/v1"},
             {"charged", std::uint64_t{0}},
             {"reserved", std::uint64_t{0}},
             {"provider_effects", json::array()},
             {"reports", provider_codec::encode_usage(sp::Usage{})},
             {"has_report", false},
             {"ceiling", scope.original_ceiling},
             {"owner_scope", scope.owner_scope},
             {"thread_id", scope.thread_id},
             {"graph_identity", scope.graph_identity},
         }},
    };
    return cp;
}

PendingWrite make_pending_write(const std::string& task_id, int step, int value) {
    PendingWrite pw;
    pw.task_id = task_id;
    pw.task_path = task_id;
    pw.node_name = "worker";
    pw.writes = json::array({json{{"channel", "value"}, {"value", value}}});
    pw.command = nullptr;
    pw.sends = json::array();
    pw.step = step;
    pw.timestamp = static_cast<std::int64_t>(step) * 100 + 2;
    return pw;
}

class CountingCoreStore final : public CheckpointStoreCore {
public:
    void save(const Checkpoint& cp) override {
        by_id_[cp.id] = cp;
        latest_[cp.thread_id] = cp;
    }
    std::optional<Checkpoint> load_latest(const std::string& thread_id) override {
        const auto it = latest_.find(thread_id);
        return it == latest_.end() ? std::nullopt : std::optional<Checkpoint>(it->second);
    }
    std::optional<Checkpoint> load_by_id(const std::string& id) override {
        const auto it = by_id_.find(id);
        return it == by_id_.end() ? std::nullopt : std::optional<Checkpoint>(it->second);
    }
    std::vector<Checkpoint> list(const std::string& thread_id, int limit) override {
        std::vector<Checkpoint> out;
        for (const auto& [id, cp] : by_id_) {
            (void)id;
            if (cp.thread_id == thread_id) out.push_back(cp);
        }
        if (limit > 0 && static_cast<int>(out.size()) > limit) {
            out.resize(static_cast<std::size_t>(limit));
        }
        return out;
    }
    void delete_thread(const std::string& thread_id) override { latest_.erase(thread_id); }

private:
    std::map<std::string, Checkpoint> by_id_;
    std::map<std::string, Checkpoint> latest_;
};

class DerivedSqliteStore final : public SqliteCheckpointStore {
public:
    using SqliteCheckpointStore::SqliteCheckpointStore;
    void save(const Checkpoint& cp) override { SqliteCheckpointStore::save(cp); }
};

TEST(CheckpointDurabilityStoreTest, T1_PerStepDefaultSyncsEveryCommitAndIssuesNoSynchronousPragma) {
    test_support::UniqueTempDir dir("cp_durability_t1");
    const auto db_path = dir.path() / "t1.sqlite";

    EventLog events;
    WalSyncLog sync_log(&events);
    sync_log.target(db_path);

    SqliteCheckpointStore store(db_path.string());
    EXPECT_EQ(store.durability(), CheckpointDurability::PerStep);
    EXPECT_EQ(StoreTestAccess::synchronous_pragma_count(store), 0U);

    Checkpoint parent;
    for (int step = 0; step < 5; ++step) {
        const auto cp = make_checkpoint("t1", step, step * 10, parent.id);
        sync_log.reset_counts();
        if (step % 2 == 0) {
            store.commit_step_interior(cp, {}, parent.id);
        } else {
            async::run_sync(store.commit_step_interior_async(cp, {}, parent.id));
        }
        EXPECT_GE(sync_log.wal_syncs(), 1U) << "PerStep must sync every step=" << step;
        parent = cp;
    }

    sync_log.reset_counts();
    store.sync_barrier();
    async::run_sync(store.sync_barrier_async());
    EXPECT_EQ(sync_log.wal_syncs(), 0U);
    EXPECT_EQ(StoreTestAccess::synchronous_pragma_count(store), 0U);
}

TEST(CheckpointDurabilityStoreTest, T2_AtBarriersDefersInteriorCommitsAndFlushesAtBarrier) {
    for (const bool with_queue : {false, true}) {
        test_support::UniqueTempDir dir(with_queue ? "cp_durability_t2_q" : "cp_durability_t2_nq");
        const auto db_path = dir.path() / "t2.sqlite";

        EventLog events;
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        if (!with_queue) opts.commit_queue = SqliteCheckpointStore::CommitQueueOptions::off();

        auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);
        EXPECT_EQ(store->durability(), CheckpointDurability::AtBarriers);

        const auto cp0 = make_checkpoint("t2", 0, 100);
        store->commit_step(cp0, {}, "");
        const auto syncs_after_cp0 = sync_log.wal_syncs();
        EXPECT_GE(syncs_after_cp0, 1U);

        sync_log.reset_counts();
        const auto cp1 = make_checkpoint("t2", 1, 200, cp0.id);
        const auto cp2 = make_checkpoint("t2", 2, 300, cp1.id);
        const auto cp3 = make_checkpoint("t2", 3, 400, cp2.id);

        if (with_queue) {
            async::run_sync(store->commit_step_interior_async(cp1, {}, cp0.id));
            async::run_sync(store->commit_step_interior_async(cp2, {}, cp1.id));
            async::run_sync(store->commit_step_interior_async(cp3, {}, cp2.id));
        } else {
            store->commit_step_interior(cp1, {}, cp0.id);
            store->commit_step_interior(cp2, {}, cp1.id);
            store->commit_step_interior(cp3, {}, cp2.id);
        }
        EXPECT_EQ(sync_log.wal_syncs(), 0U)
            << "Interior commits under AtBarriers must not emit WAL syncs (queue=" << with_queue << ")";
        EXPECT_GE(sync_log.unsynced_wal_ops(), 1U);

        if (with_queue) {
            async::run_sync(store->sync_barrier_async());
        } else {
            store->sync_barrier();
        }
        EXPECT_GE(sync_log.wal_syncs(), 1U);
        EXPECT_EQ(sync_log.unsynced_wal_ops(), 0U);

        // Second immediate barrier is an exact no-op (0 syncs, 0 extra PRAGMAs).
        const auto pragmas_before = StoreTestAccess::synchronous_pragma_count(*store);
        sync_log.reset_counts();
        store->sync_barrier();
        async::run_sync(store->sync_barrier_async());
        EXPECT_EQ(sync_log.wal_syncs(), 0U);
        EXPECT_EQ(StoreTestAccess::synchronous_pragma_count(*store), pragmas_before);

        if (with_queue) {
            auto run_pair_in_one_batch = [&](auto op1, auto op2) {
                std::mutex m;
                std::condition_variable cv;
                bool drain_in_before_batch = false;
                int enqueued_count = 0;
                std::vector<std::vector<test_access::SqliteQueuedWriteKind>> batches;

                test_access::SqliteCommitQueueTestHooks hooks;
                hooks.enqueued = [&](test_access::SqliteQueuedWriteKind) {
                    std::lock_guard lk(m);
                    ++enqueued_count;
                    cv.notify_all();
                };
                hooks.before_batch = [&](const std::vector<test_access::SqliteQueuedWriteKind>&) {
                    std::unique_lock lk(m);
                    drain_in_before_batch = true;
                    cv.notify_all();
                    cv.wait(lk, [&] { return enqueued_count >= 2; });
                };
                hooks.before_commit = [&](const std::vector<test_access::SqliteQueuedWriteKind>& kinds) {
                    batches.push_back(kinds);
                };
                StoreTestAccess::set_commit_queue_hooks(*store, hooks);

                std::exception_ptr e1, e2;
                std::thread t1([&] {
                    try {
                        async::run_sync(op1());
                    } catch (...) {
                        e1 = std::current_exception();
                    }
                });
                {
                    std::unique_lock lk(m);
                    cv.wait(lk, [&] { return drain_in_before_batch; });
                }
                std::thread t2([&] {
                    try {
                        async::run_sync(op2());
                    } catch (...) {
                        e2 = std::current_exception();
                    }
                });
                t1.join();
                t2.join();
                StoreTestAccess::set_commit_queue_hooks(*store, {});
                if (e1) std::rethrow_exception(e1);
                if (e2) std::rethrow_exception(e2);
                return batches;
            };

            // Pure-interior batch (2 interior StepCommits in one transaction) must STILL defer.
            const auto cp_b1 = make_checkpoint("t2-batch-a", 0, 10);
            const auto cp_b2 = make_checkpoint("t2-batch-b", 0, 20);
            sync_log.reset_counts();
            const auto pure_batches = run_pair_in_one_batch(
                [&] { return store->commit_step_interior_async(cp_b1, {}, ""); },
                [&] { return store->commit_step_interior_async(cp_b2, {}, ""); });
            ASSERT_EQ(pure_batches.size(), 1U);
            EXPECT_EQ(pure_batches[0].size(), 2U);
            EXPECT_EQ(sync_log.wal_syncs(), 0U);
            store->sync_barrier();
            EXPECT_GE(sync_log.wal_syncs(), 1U);

            // Mixed queued batch (interior step + put_writes) must run under FULL.
            const auto cp4 = make_checkpoint("t2", 4, 500, cp3.id);
            const auto pw = make_pending_write("task-a", 4, 500);
            sync_log.reset_counts();
            const auto mixed_batches = run_pair_in_one_batch(
                [&] { return store->commit_step_interior_async(cp4, {}, cp3.id); },
                [&] { return store->put_writes_async("t2", cp3.id, pw); });
            ASSERT_EQ(mixed_batches.size(), 1U);
            EXPECT_EQ(mixed_batches[0].size(), 2U);
            EXPECT_GE(sync_log.wal_syncs(), 1U);

            sync_log.reset_counts();
            store->sync_barrier();
            EXPECT_EQ(sync_log.wal_syncs(), 0U);
        }
    }
}

TEST(CheckpointDurabilityStoreTest, T3_TailLossAndNoopWritesPreserveUnsyncedTracking) {
    test_support::UniqueTempDir dir("cp_durability_t3");
    const auto db_path = dir.path() / "t3.sqlite";

    WalSyncLog sync_log;
    sync_log.target(db_path);

    SqliteCheckpointStore::Options opts;
    opts.durability = CheckpointDurability::AtBarriers;
    opts.commit_queue = SqliteCheckpointStore::CommitQueueOptions::off();

    Checkpoint cp0, cp1, cp2;
    {
        SqliteCheckpointStore store(db_path.string(), opts);
        ASSERT_EQ(store.raise_fence("owner", "run-1", 5U), 5U);
        const CheckpointWriteFence fence{"owner", "run-1", 5U};

        cp0 = make_checkpoint("t3", 0, 10);
        store.commit_step(cp0, {}, "", fence);

        sync_log.reset_counts();
        cp1 = make_checkpoint("t3", 1, 20, cp0.id);
        cp2 = make_checkpoint("t3", 2, 30, cp1.id);
        store.commit_step_interior(cp1, {}, cp0.id, fence);
        store.commit_step_interior(cp2, {}, cp1.id, fence);
        EXPECT_EQ(sync_log.wal_syncs(), 0U);

        // No-op FULL transactions (raise_fence <= stored, 0-row clear_writes) must NOT clear
        // has_unsynced_commits_!
        EXPECT_EQ(store.raise_fence("owner", "run-1", 5U), 5U);
        store.clear_writes("t3", "nonexistent-parent-id", fence);
        EXPECT_EQ(sync_log.wal_syncs(), 0U);

        sync_log.enter_power_loss();
    }

    sync_log.lose_unsynced();

    // Recover before barrier: only cp0 survived.
    {
        SqliteCheckpointStore reopened(db_path.string(), opts);
        const auto latest = reopened.load_latest("t3");
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, cp0.id);
        EXPECT_FALSE(reopened.load_by_id(cp1.id).has_value());
        EXPECT_FALSE(reopened.load_by_id(cp2.id).has_value());
    }

    // Repeat with no-op FULL writes followed by sync_barrier(): cp1 and cp2 MUST survive!
    sync_log.reset_counts();
    {
        SqliteCheckpointStore store(db_path.string(), opts);
        const CheckpointWriteFence fence{"owner", "run-1", 5U};
        store.commit_step_interior(cp1, {}, cp0.id, fence);
        store.commit_step_interior(cp2, {}, cp1.id, fence);
        EXPECT_EQ(store.raise_fence("owner", "run-1", 5U), 5U);
        store.clear_writes("t3", "nonexistent-parent-id", fence);
        sync_log.reset_counts();
        store.sync_barrier();
        EXPECT_GE(sync_log.wal_syncs(), 1U);
        sync_log.enter_power_loss();
    }

    sync_log.lose_unsynced();

    {
        SqliteCheckpointStore reopened(db_path.string(), opts);
        const auto latest = reopened.load_latest("t3");
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, cp2.id);
    }
}

TEST(CheckpointDurabilityStoreTest, T3_AllRefusedQueuedBatchDoesNotClearUnsyncedFlag) {
    test_support::UniqueTempDir dir("cp_durability_t3_refused_batch");
    const auto db_path = dir.path() / "t3_refused.sqlite";

    WalSyncLog sync_log;
    sync_log.target(db_path);

    SqliteCheckpointStore::Options opts;
    opts.durability = CheckpointDurability::AtBarriers;

    Checkpoint cp0 = make_checkpoint("t3r", 0, 1);
    Checkpoint cp1 = make_checkpoint("t3r", 1, 2, cp0.id);
    Checkpoint stale = make_checkpoint("t3r", 2, 3, cp1.id);
    {
        SqliteCheckpointStore store(db_path.string(), opts);
        ASSERT_EQ(store.raise_fence("owner", "run-1", 5U), 5U);
        const CheckpointWriteFence good{"owner", "run-1", 5U};
        const CheckpointWriteFence stale_fence{"owner", "run-1", 4U};

        store.commit_step(cp0, {}, "", good);
        async::run_sync(store.commit_step_interior_async(cp1, {}, cp0.id, good));

        // Stale-fence interior step in the commit queue gets refused.
        EXPECT_THROW(async::run_sync(store.commit_step_interior_async(stale, {}, cp1.id, stale_fence)),
                     CheckpointWriteFenceError);

        sync_log.reset_counts();
        store.sync_barrier();
        EXPECT_GE(sync_log.wal_syncs(), 1U);
        sync_log.enter_power_loss();
    }

    sync_log.lose_unsynced();
    SqliteCheckpointStore reopened(db_path.string(), opts);
    const auto latest = reopened.load_latest("t3r");
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, cp1.id);
}

TEST(CheckpointDurabilityStoreTest, T7_SettleManagedBudgetEffectIsNeverDeferred) {
    test_support::UniqueTempDir dir("cp_durability_t7");
    const auto db_path = dir.path() / "t7.sqlite";

    WalSyncLog sync_log;
    sync_log.target(db_path);

    SqliteCheckpointStore::Options opts;
    opts.durability = CheckpointDurability::AtBarriers;

    ManagedBudgetLeaseScope mb_scope;
    mb_scope.owner_scope = "scope-t7";
    mb_scope.thread_id = "mb-thread-t7";
    mb_scope.graph_identity = "mb-graph-t7";
    mb_scope.original_ceiling = 100;

    const CheckpointWriteFence fence{"scope-t7", "run-t7", 1U};
    Checkpoint cp1 = make_managed_checkpoint(mb_scope, 1, 42);
    Checkpoint cp2;
    {
        SqliteCheckpointStore store(db_path.string(), opts);
        auto lease = store.acquire_managed_budget_lease(mb_scope, "", "", fence);
        ASSERT_NE(lease, nullptr);

        const json owned_head = {
            {"schema", "neograph.managed-bank-head/v1"},
            {"scope", {
                {"owner_scope", mb_scope.owner_scope},
                {"thread_id", mb_scope.thread_id},
                {"storage_thread_id", mb_scope.thread_id},
                {"graph_identity", mb_scope.graph_identity},
                {"original_ceiling", mb_scope.original_ceiling},
                {"original_deadline_ticks", nullptr},
                {"deadline_clock_identity", ""},
            }},
            {"bank_generation", lease->bank_generation()},
            {"head_checkpoint_id", ""},
            {"head_commitment", ""},
            {"revision", lease->revision()},
            {"actor", lease->actor_id()},
            {"state", "owned"},
            {"charged", std::uint64_t{0}},
            {"reserved", std::uint64_t{0}},
            {"pending_count", std::uint64_t{0}},
            {"effect_dedup", json::object()},
            {"provider_effects", json::array()},
            {"reports", provider_codec::encode_usage(sp::Usage{})},
            {"has_report", false},
            {"report_effects", json::array()},
            {"source_consumed", false},
            {"publication_count", std::uint64_t{0}},
        };
        graph::detail::ManagedBudgetJournalAccess::bind_cpp_native_retention(lease, owned_head);

        // Defer a prior interior commit first to test crash survival after settle.
        store.commit_step_interior(cp1, lease, "", fence);

        const std::string req_digest = "sha256:" + std::string(64, 'b');
        auto receipt = store.begin_managed_budget_effect(lease, "eff-t7", 10, req_digest, fence);
        ASSERT_TRUE(receipt.active());

        // Put the connection back into synchronous=NORMAL on an unrelated thread so
        // settle_managed_budget_effect must explicitly switch back to FULL.
        store.commit_step_interior(make_checkpoint("t7-other", 0, 1), {}, "", fence);

        sp::Usage usage;
        usage.stage = sp::UsageStage::Final;
        usage.quality = sp::UsageQuality::Consistent;
        usage.input_total = sp::Count{3, sp::Evidence::Derived};
        usage.output_total = sp::Count{2, sp::Evidence::Derived};
        usage.total = sp::Count{5, sp::Evidence::Derived};

        UsageAccumulator acc;
        ASSERT_TRUE(acc.try_reserve(10, mb_scope.original_ceiling));
        ASSERT_TRUE(acc.remember_provider_effect("eff-t7"));
        acc.settle_reservation(10, usage);
        const auto authority = acc.authority_snapshot();

        sp::Completion comp;
        comp.usage = usage;
        auto outcome = std::make_shared<const sp::Outcome>(std::move(comp));

        sync_log.reset_counts();
        store.settle_managed_budget_effect(lease, receipt, outcome, authority, fence);
        EXPECT_GE(sync_log.wal_syncs(), 1U);
        EXPECT_EQ(sync_log.unsynced_wal_ops(), 0U);

        cp2 = make_checkpoint(mb_scope.thread_id, 2, 43, cp1.id);
        cp2.channel_values["provider_managed_budget"] = json{
            {"data",
             json{
                 {"schema", "neograph.graph-managed-bank/v1"},
                 {"charged", authority.charged},
                 {"reserved", authority.reserved},
                 {"provider_effects", json(authority.provider_effects)},
                 {"reports", provider_codec::encode_usage(authority.reports)},
                 {"has_report", authority.has_report},
                 {"ceiling", mb_scope.original_ceiling},
                 {"owner_scope", mb_scope.owner_scope},
                 {"thread_id", mb_scope.thread_id},
                 {"graph_identity", mb_scope.graph_identity},
             }},
        };
        store.commit_step_interior(cp2, lease, "", fence);
        store.release_managed_budget_lease(lease, fence);

        // No explicit sync_barrier(): lose_unsynced() simulates power cut right after release.
        sync_log.enter_power_loss();
    }

    sync_log.lose_unsynced();

    SqliteCheckpointStore reopened(db_path.string(), opts);
    const auto loaded = reopened.load_latest(mb_scope.thread_id);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->id, cp2.id);
    auto reacquired = reopened.acquire_managed_budget_lease(
        mb_scope, cp2.id, managed_budget_checkpoint_commitment(*loaded), fence);
    ASSERT_NE(reacquired, nullptr);
    EXPECT_EQ(reacquired->head_checkpoint_id(), cp2.id);
}

TEST(CheckpointDurabilityStoreTest, T8_WrappersAndNonDeferringStores) {
    // InMemory, adapted core, Rollback-mode SQLite, and derived SQLite report PerStep.
    InMemoryCheckpointStore in_mem;
    EXPECT_EQ(in_mem.durability(), CheckpointDurability::PerStep);
    in_mem.sync_barrier();
    async::run_sync(in_mem.sync_barrier_async());

    auto adapted = adapt_checkpoint_store(std::make_shared<CountingCoreStore>());
    EXPECT_EQ(adapted->durability(), CheckpointDurability::PerStep);
    const auto mem_cp = make_checkpoint("t8-core", 0, 7);
    adapted->commit_step_interior(mem_cp, {}, "");
    ASSERT_TRUE(adapted->load_latest("t8-core").has_value());
    adapted->sync_barrier();

    test_support::UniqueTempDir dir("cp_durability_t8");
    const auto rb_path = dir.path() / "t8_rb.sqlite";
    {
        SqliteCheckpointStore::Options rb_opts;
        rb_opts.journal_mode = SqliteCheckpointStore::JournalMode::Rollback;
        rb_opts.durability = CheckpointDurability::AtBarriers;
        SqliteCheckpointStore rb_store(rb_path.string(), rb_opts);
        EXPECT_EQ(rb_store.durability(), CheckpointDurability::PerStep);

        SqliteCheckpointStore::Options bad_opts;
        bad_opts.durability = static_cast<CheckpointDurability>(99);
        EXPECT_THROW((void)SqliteCheckpointStore((dir.path() / "bad.sqlite").string(), bad_opts),
                     std::invalid_argument);
    }

    const auto derived_path = dir.path() / "t8_derived.sqlite";
    {
        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        DerivedSqliteStore derived(derived_path.string(), opts);
        EXPECT_EQ(derived.durability(), CheckpointDurability::PerStep);
    }

    // FencedCheckpointStore + ScopedCheckpointStore forward durability, commit_step_interior[_async],
    // and sync_barrier[_async].
    const auto wrap_path = dir.path() / "t8_wrap.sqlite";
    EventLog events;
    WalSyncLog sync_log(&events);
    sync_log.target(wrap_path);

    SqliteCheckpointStore::Options opts;
    opts.durability = CheckpointDurability::AtBarriers;
    auto inner = std::make_shared<SqliteCheckpointStore>(wrap_path.string(), opts);
    auto fenced = std::make_shared<FencedCheckpointStore>(inner, "owner", "run-w", 1U);
    auto scoped = std::make_shared<ScopedCheckpointStore>(TenantScope{"tenant-1", "auth-1"}, fenced);

    EXPECT_EQ(fenced->durability(), CheckpointDurability::AtBarriers);
    EXPECT_EQ(scoped->durability(), CheckpointDurability::AtBarriers);

    sync_log.reset_counts();
    const auto w0 = make_checkpoint("t8-wrap", 0, 1);
    const auto w1 = make_checkpoint("t8-wrap", 1, 2, w0.id);
    scoped->commit_step_interior(w0, {}, "");
    async::run_sync(scoped->commit_step_interior_async(w1, {}, w0.id));
    EXPECT_EQ(sync_log.wal_syncs(), 0U);

    sync_log.reset_counts();
    scoped->sync_barrier();
    EXPECT_GE(sync_log.wal_syncs(), 1U);

    sync_log.enter_power_loss();
    scoped.reset();
    fenced.reset();
    inner.reset();
    sync_log.lose_unsynced();

    auto reopened_inner = std::make_shared<SqliteCheckpointStore>(wrap_path.string(), opts);
    ScopedCheckpointStore reopened_scoped(TenantScope{"tenant-1", "auth-1"}, reopened_inner);
    const auto latest = reopened_scoped.load_latest("t8-wrap");
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, w1.id);

    // In-memory SQLite does not enable WAL, so AtBarriers reports PerStep and skips pragma flips.
    {
        SqliteCheckpointStore::Options mem_opts;
        mem_opts.durability = CheckpointDurability::AtBarriers;
        SqliteCheckpointStore mem_barriers(":memory:", mem_opts);
        EXPECT_EQ(mem_barriers.durability(), CheckpointDurability::PerStep);
        const auto m0 = make_checkpoint("t8-mem-barriers", 0, 1);
        mem_barriers.commit_step_interior(m0, {}, "");
        EXPECT_EQ(StoreTestAccess::synchronous_pragma_count(mem_barriers), 0U);
        mem_barriers.sync_barrier();
        async::run_sync(mem_barriers.sync_barrier_async());
        EXPECT_EQ(StoreTestAccess::synchronous_pragma_count(mem_barriers), 0U);
        const auto mem_latest = mem_barriers.load_latest("t8-mem-barriers");
        ASSERT_TRUE(mem_latest.has_value());
        EXPECT_EQ(mem_latest->id, m0.id);
    }

    // DerivedSqliteStore stays PerStep even under Options::durability = AtBarriers, so
    // commit_step_interior and sync_barrier never toggle PRAGMA synchronous and still persist.
    {
        const auto sub_path = dir.path() / "t8_derived_calls.sqlite";
        EventLog sub_events;
        WalSyncLog sub_sync_log(&sub_events);
        sub_sync_log.target(sub_path);

        DerivedSqliteStore sub_store(sub_path.string(), opts);
        EXPECT_EQ(sub_store.durability(), CheckpointDurability::PerStep);

        sub_sync_log.reset_counts();
        const auto d0 = make_checkpoint("t8-derived", 0, 1);
        const auto d1 = make_checkpoint("t8-derived", 1, 2, d0.id);
        sub_store.commit_step_interior(d0, {}, "");
        async::run_sync(sub_store.commit_step_interior_async(d1, {}, d0.id));
        EXPECT_EQ(StoreTestAccess::synchronous_pragma_count(sub_store), 0U);
        EXPECT_GE(sub_sync_log.wal_syncs(), 2U);

        sub_sync_log.reset_counts();
        sub_store.sync_barrier();
        async::run_sync(sub_store.sync_barrier_async());
        EXPECT_EQ(StoreTestAccess::synchronous_pragma_count(sub_store), 0U);
        EXPECT_EQ(sub_sync_log.wal_syncs(), 0U);

        const auto derived_latest = sub_store.load_latest("t8-derived");
        ASSERT_TRUE(derived_latest.has_value());
        EXPECT_EQ(derived_latest->id, d1.id);
    }
}

#if !defined(_WIN32)
TEST(CheckpointDurabilityStoreTest, SyncBarrierRefusesForkedChildBeforeCheckingDurability) {
    test_support::UniqueTempDir dir("cp_durability_fork");
    const auto db_path = dir.path() / "fork.sqlite";

    SqliteCheckpointStore store(db_path.string());  // PerStep + no unsynced commits
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        ::alarm(5);
        int code = 0;
        try {
            store.sync_barrier();
            code = 2;
        } catch (const StoreOpenedInAnotherProcess&) {
        } catch (...) {
            code = 3;
        }
        if (code == 0) {
            try {
                async::run_sync(store.sync_barrier_async());
                code = 4;
            } catch (const StoreOpenedInAnotherProcess&) {
            } catch (...) {
                code = 5;
            }
        }
        std::_Exit(code);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}
#endif

// ── Unit 4: Engine Barriers (B1–B6, B8) & Tail-Loss Sweeps ──────────────────

class EngineRecorder {
public:
    void set_event_log(EventLog* log) {
        std::lock_guard lock(mutex_);
        log_ = log;
    }

    void set_on_invocation(std::function<void(int, const std::string&)> cb) {
        std::lock_guard lock(mutex_);
        on_invocation_ = std::move(cb);
    }

    void record_invocation(int step, const std::string& node_name) {
        EventLog* log = nullptr;
        std::function<void(int, const std::string&)> cb;
        {
            std::lock_guard lock(mutex_);
            ++counts_[node_name];
            log = log_;
            cb = on_invocation_;
        }
        if (log) log->record("node:" + node_name);
        if (cb) cb(step, node_name);
    }

    std::size_t count_of(const std::string& node_name) const {
        std::lock_guard lock(mutex_);
        const auto it = counts_.find(node_name);
        return it == counts_.end() ? std::size_t{0} : it->second;
    }

    std::map<std::string, std::size_t> snapshot_counts() const {
        std::lock_guard lock(mutex_);
        return counts_;
    }

    void reset_counts() {
        std::lock_guard lock(mutex_);
        counts_.clear();
    }

private:
    mutable std::mutex mutex_;
    EventLog* log_ = nullptr;
    std::function<void(int, const std::string&)> on_invocation_;
    std::map<std::string, std::size_t> counts_;
};

class DurabilityNode final : public GraphNode {
public:
    DurabilityNode(std::string name, json config, std::shared_ptr<EngineRecorder> recorder)
        : name_(std::move(name)), config_(std::move(config)), recorder_(std::move(recorder)) {}

    asio::awaitable<NodeOutput> run(NodeInput in) override {
        recorder_->record_invocation(in.ctx.step, name_);
        if (config_.value("flaky", false)) {
            const std::string first_attempt = "s" + std::to_string(in.ctx.step) + ":" + name_;
            if (make_tool_execution_context(in.ctx).effect_task_id == first_attempt) {
                throw std::runtime_error("transient failure on attempt 0 for " + name_);
            }
        }
        if (config_.value("exhaust_budget", false) && in.ctx.budget_exhausted) {
            in.ctx.budget_exhausted->store(true, std::memory_order_release);
        }
        NodeOutput out;
        if (config_.contains("label")) {
            out.writes.push_back(
                ChannelWrite{"log", json::array({config_.at("label").get<std::string>()})});
        }
        const int send_count = config_.value("send_count", 0);
        for (int i = 0; i < send_count; ++i) {
            out.sends.push_back(Send{"worker", json{{"item", "send_" + std::to_string(i)}}});
        }
        co_return out;
    }

    std::string get_name() const override { return name_; }

private:
    std::string name_;
    json config_;
    std::shared_ptr<EngineRecorder> recorder_;
};

class DurabilitySendWorker final : public GraphNode {
public:
    DurabilitySendWorker(std::string name, std::shared_ptr<EngineRecorder> recorder)
        : name_(std::move(name)), recorder_(std::move(recorder)) {}

    asio::awaitable<NodeOutput> run(NodeInput in) override {
        const auto item = in.state.get("item").get<std::string>();
        recorder_->record_invocation(in.ctx.step, item);
        NodeOutput out;
        out.writes.push_back(ChannelWrite{"log", json::array({item})});
        co_return out;
    }

    std::string get_name() const override { return name_; }

private:
    std::string name_;
    std::shared_ptr<EngineRecorder> recorder_;
};

class DummyAuditTool final : public Tool {
public:
    explicit DummyAuditTool(std::string name = "durability-audit") : name_(std::move(name)) {}
    ChatTool get_definition() const override { return {name_, "", json::object()}; }
    std::string get_name() const override { return name_; }
    std::string execute(const json&) override { return "ok"; }

private:
    std::string name_;
};

GraphRegistry make_durability_registry(std::shared_ptr<EngineRecorder> recorder) {
    GraphRegistry registry(GraphRegistry::Fallback::BuiltinsOnly);
    registry.register_type(
        "durability.node",
        [recorder](const std::string& name, const json& config, const NodeContext&) {
            return std::make_unique<DurabilityNode>(name, config, recorder);
        },
        json{{"type", "object"}});
    registry.register_type(
        "durability.worker",
        [recorder](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<DurabilitySendWorker>(name, recorder);
        },
        json{{"type", "object"}});
    return registry;
}

std::unique_ptr<GraphEngine> build_durability_engine(
    const json& definition,
    std::shared_ptr<CheckpointStore> store,
    const GraphRegistry& registry,
    std::shared_ptr<::neograph::HookRuntime> hook_runtime = {},
    std::optional<GraphGenerationIdentity> generation = std::nullopt,
    std::shared_ptr<sp::NativeArchive> native_archive = {}) {
    EngineConfig config;
    config.checkpoint_store = std::move(store);
    config.hook_runtime = std::move(hook_runtime);
    config.native_history_archive = std::move(native_archive);
    config.stderr_notices = false;
    if (definition.contains("nodes") && definition["nodes"].contains("middle") &&
        definition["nodes"]["middle"].value("flaky", false)) {
        config.node_retry_policies["middle"] = RetryPolicy{1, 0, 1.0f, 0, 0.0f};
    }
    if (generation) {
        auto compiled = GraphCompiler::compile(definition, NodeContext{}, registry);
        return GraphEngine::link(std::move(compiled), std::move(config), EngineResources{{}, registry.snapshot()},
                                 *generation);
    }
    return GraphEngine::build(definition, std::move(config), EngineResources{{}, registry.snapshot()});
}

json make_durability_chain_graph(std::size_t length,
                                 bool pause_middle = false,
                                 bool flaky_middle = false,
                                 std::optional<std::string> exhaust_budget_node = std::nullopt) {
    json nodes = json::object();
    json edges = json::array();
    std::vector<std::string> names;
    if (length == 2) {
        names = {"entry", "exit"};
    } else if (length == 3) {
        names = {"entry", "middle", "exit"};
    } else {
        for (std::size_t i = 0; i < length; ++i) {
            names.push_back("n" + std::to_string(i));
        }
    }
    for (const auto& name : names) {
        json cfg = {{"type", "durability.node"}, {"label", name}};
        if (flaky_middle && name == "middle") cfg["flaky"] = true;
        if (exhaust_budget_node && name == *exhaust_budget_node) cfg["exhaust_budget"] = true;
        nodes[name] = std::move(cfg);
    }
    edges.push_back(json{{"from", "__start__"}, {"to", names.front()}});
    for (std::size_t i = 0; i + 1 < names.size(); ++i) {
        edges.push_back(json{{"from", names[i]}, {"to", names[i + 1]}});
    }
    edges.push_back(json{{"from", names.back()}, {"to", "__end__"}});

    json def = {
        {"schema_version", 1},
        {"name", "durability_chain"},
        {"channels", json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}}}},
        {"nodes", std::move(nodes)},
        {"edges", std::move(edges)},
    };
    if (pause_middle) def["interrupt_after"] = json::array({"middle"});
    return def;
}

json make_durability_parallel_graph(std::size_t fanout) {
    json nodes = json::object();
    json edges = json::array();
    json wait_for = json::array();
    nodes["entry"] = json{{"type", "durability.node"}, {"label", "entry"}};
    edges.push_back(json{{"from", "__start__"}, {"to", "entry"}});
    for (std::size_t i = 0; i < fanout; ++i) {
        const std::string branch = "branch_" + std::to_string(i);
        nodes[branch] = json{{"type", "durability.node"}, {"label", branch}};
        wait_for.push_back(branch);
        edges.push_back(json{{"from", "entry"}, {"to", branch}});
        edges.push_back(json{{"from", branch}, {"to", "exit"}});
    }
    nodes["exit"] = json{
        {"type", "durability.node"},
        {"label", "exit"},
        {"barrier", json{{"wait_for", wait_for}}},
    };
    edges.push_back(json{{"from", "exit"}, {"to", "__end__"}});
    return json{
        {"schema_version", 1},
        {"name", "durability_parallel"},
        {"channels", json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}}}},
        {"nodes", std::move(nodes)},
        {"edges", std::move(edges)},
    };
}

json make_durability_send_graph(std::size_t send_count) {
    json nodes = json::object();
    json edges = json::array();
    nodes["entry"] = json{{"type", "durability.node"}, {"label", "entry"}};
    nodes["sender"] = json{{"type", "durability.node"}, {"label", "sender"}, {"send_count", static_cast<int>(send_count)}};
    nodes["worker"] = json{{"type", "durability.worker"}};
    nodes["exit"] = json{{"type", "durability.node"}, {"label", "exit"}};
    edges.push_back(json{{"from", "__start__"}, {"to", "entry"}});
    edges.push_back(json{{"from", "entry"}, {"to", "sender"}});
    edges.push_back(json{{"from", "sender"}, {"to", "exit"}});
    edges.push_back(json{{"from", "exit"}, {"to", "__end__"}});
    return json{
        {"schema_version", 1},
        {"name", "durability_sends"},
        {"channels",
         json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}},
              {"item", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
        {"nodes", std::move(nodes)},
        {"edges", std::move(edges)},
    };
}

std::vector<std::string> sorted_log(const json& output) {
    std::vector<std::string> out;
    for (const auto& entry : output.at("channels").at("log").at("value")) {
        out.push_back(entry.get<std::string>());
    }
    std::sort(out.begin(), out.end());
    return out;
}

RunResult drive_durability_to_completion(GraphEngine& engine,
                                         const std::string& thread_id,
                                         const RunMetadata& meta = {}) {
    RunConfig cfg;
    cfg.thread_id = thread_id;
    RunResult res = engine.run(cfg, meta);
    while (res.interrupted) {
        res = engine.resume(cfg, json(), {}, meta);
    }
    return res;
}

RunResult recover_durability_to_completion(GraphEngine& engine,
                                           CheckpointStore& store,
                                           const std::string& thread_id) {
    RunResult res;
    if (!store.load_latest(thread_id).has_value()) {
        RunConfig cfg;
        cfg.thread_id = thread_id;
        res = engine.run(cfg);
    } else {
        res = engine.resume(thread_id);
    }
    while (res.interrupted) {
        res = engine.resume(thread_id);
    }
    return res;
}

std::size_t count_events_between(const std::vector<std::string>& events,
                                 std::string_view start_marker,
                                 std::string_view end_marker,
                                 std::string_view needle) {
    auto it_start = std::find(events.begin(), events.end(), start_marker);
    if (it_start == events.end()) return 0;
    auto it_end = std::find(std::next(it_start), events.end(), end_marker);
    if (it_end == events.end()) return 0;
    std::size_t count = 0;
    for (auto it = std::next(it_start); it != it_end; ++it) {
        if (*it == needle) ++count;
    }
    return count;
}

std::shared_ptr<::neograph::HookRuntime> make_phase_hook_runtime(
    DummyAuditTool& tool,
    HookPhase phase,
    std::function<void(const RuntimeEvent&)> callback) {
    HookTargetResolver resolver = [&tool](std::string_view target) -> std::optional<HookTargetContract> {
        if (target != tool.get_name()) return std::nullopt;
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    auto registry = std::make_shared<HookRegistry>(resolver, std::set<std::string>{"capture"});
    HookDefinitionData def;
    def.priority = 1;
    def.phase = phase;
    def.target_id = tool.get_name();
    def.required_capabilities = {"audit"};
    def.effect = ToolEffectClass::ReadOnly;
    def.input_mapper = {HookInputMapperKind::HostMapper, {}, json(), "capture"};
    registry->admit(HookDefinition::create(std::move(def)));
    auto adapter = std::make_shared<NativeHookExecutionAdapter>(
        resolver,
        std::make_shared<ToolExecutionController>(),
        [cb = std::move(callback)](std::string_view, const RuntimeEvent& event) {
            if (cb) cb(event);
            return json::object();
        },
        std::set<std::string>{"capture"});
    return std::make_shared<::neograph::HookRuntime>(std::make_shared<MandatoryHookRunner>(
        std::make_shared<InMemoryHookJournal>(), std::move(registry), std::move(adapter)));
}

TEST(CheckpointDurabilityEngineTest, T2_ChainDefersInteriorSyncsIncludingSelectiveHookRuntime) {
    test_support::UniqueTempDir dir("cp_durability_u4_t2");
    auto recorder = std::make_shared<EngineRecorder>();
    const auto registry = make_durability_registry(recorder);
    constexpr std::size_t kChainLen = 6;
    const json graph = make_durability_chain_graph(kChainLen);

    for (const bool with_non_checkpoint_hook : {false, true}) {
        SCOPED_TRACE(with_non_checkpoint_hook ? "with_tool_only_hook" : "no_hook");
        const auto db_path = dir.path() / (with_non_checkpoint_hook ? "t2_hook.sqlite" : "t2_plain.sqlite");
        EventLog events;
        recorder->set_event_log(&events);
        recorder->reset_counts();
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);

        DummyAuditTool audit_tool;
        std::shared_ptr<::neograph::HookRuntime> hook_rt;
        RunMetadata meta;
        if (with_non_checkpoint_hook) {
            hook_rt = make_phase_hook_runtime(audit_tool, HookPhase::BeforeToolExecution, {});
            meta.owner_scope = "scope-t2";
            meta.run_id = "run-t2";
            meta.trace_id = "trace-t2";
        }

        auto engine = build_durability_engine(graph, store, registry, hook_rt);
        events.clear();
        sync_log.reset_counts();

        RunConfig cfg;
        cfg.thread_id = with_non_checkpoint_hook ? "t2-hook" : "t2-plain";
        const auto result = drive_durability_to_completion(*engine, cfg.thread_id, meta);
        events.record("return");
        ASSERT_FALSE(result.interrupted);
        EXPECT_EQ(result.output.at("channels").at("log").at("value").size(), kChainLen);

        const auto log = events.snapshot();
        // Interior step commits (steps 0..4 between n0 and n5) emit ZERO WAL syncs.
        EXPECT_EQ(count_events_between(log, "node:n0", "node:n5", "sync:wal"), 0U);
        // Final completion (B1) emits a WAL sync before return, leaving B8 with nothing extra to write.
        EXPECT_GE(count_events_between(log, "node:n5", "return", "sync:wal"), 1U);
        EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store), kChainLen);
        EXPECT_EQ(sync_log.unsynced_wal_ops(), 0U);
    }
    recorder->set_event_log(nullptr);
}

TEST(CheckpointDurabilityEngineTest, T3_TailLossRecoveryAcrossWorkloadsAndCutPoints) {
    struct WorkloadSpec {
        std::string name;
        json graph;
        std::vector<std::string> counting_nodes;
    };
    const std::vector<WorkloadSpec> workloads{
        {"chain", make_durability_chain_graph(5), {"n0", "n1", "n2", "n3", "n4"}},
        {"parallel", make_durability_parallel_graph(3), {"entry", "branch_0", "branch_1", "branch_2", "exit"}},
        {"sends", make_durability_send_graph(3), {"entry", "sender", "send_0", "send_1", "send_2", "exit"}},
        {"pause_after", make_durability_chain_graph(3, /*pause_middle=*/true, false), {"entry", "middle", "exit"}},
        {"retry", make_durability_chain_graph(3, false, /*flaky_middle=*/true), {"entry", "exit"}},
    };

    test_support::UniqueTempDir dir("cp_durability_u4_t3");
    auto recorder = std::make_shared<EngineRecorder>();
    const auto registry = make_durability_registry(recorder);

    SqliteCheckpointStore::Options opts;
    opts.durability = CheckpointDurability::AtBarriers;
    opts.commit_queue = SqliteCheckpointStore::CommitQueueOptions::off();

    for (const auto& w : workloads) {
        SCOPED_TRACE(w.name);
        recorder->reset_counts();
        recorder->set_on_invocation({});
        const auto ref_path = dir.path() / (w.name + "_ref.sqlite");
        auto ref_store = std::make_shared<SqliteCheckpointStore>(ref_path.string(), opts);
        auto ref_engine = build_durability_engine(w.graph, ref_store, registry);
        const RunResult reference = drive_durability_to_completion(*ref_engine, "ref-" + w.name);
        const std::uint64_t total_tx = StoreTestAccess::committed_write_transactions(*ref_store);
        ASSERT_GT(total_tx, 0U);

        // 1. Committed-transaction cut sweep followed by WAL tail loss on reopen.
        for (std::uint64_t k = 0; k <= total_tx; ++k) {
            SCOPED_TRACE("tx_cut_" + std::to_string(k));
            const auto db_path = dir.path() / (w.name + "_tx_" + std::to_string(k) + ".sqlite");
            const std::string tid = "tid-" + w.name + "-" + std::to_string(k);
            WalSyncLog sync_log;
            sync_log.target(db_path);

            recorder->reset_counts();
            {
                auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);
                StoreTestAccess::stop_after_committed_transactions(*store, k);
                auto engine = build_durability_engine(w.graph, store, registry);
                try {
                    (void)drive_durability_to_completion(*engine, tid);
                } catch (const std::exception&) {
                }
                sync_log.enter_power_loss();
            }
            sync_log.lose_unsynced();

            recorder->reset_counts();
            auto reopened_store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);
            const auto latest_before_recovery = reopened_store->load_latest(tid);
            const int surviving_steps = latest_before_recovery
                ? (latest_before_recovery->step + 1)
                : 0;

            auto reopened_engine = build_durability_engine(w.graph, reopened_store, registry);
            const RunResult recovered = recover_durability_to_completion(*reopened_engine, *reopened_store, tid);
            EXPECT_FALSE(recovered.interrupted);
            EXPECT_EQ(sorted_log(recovered.output), sorted_log(reference.output));
            for (const auto& cp : reopened_store->list(tid)) {
                EXPECT_TRUE(reopened_store->get_writes(tid, cp.id).empty());
            }
            // No already-surviving checkpointed node is re-executed.
            if (w.name == "chain" && surviving_steps > 0) {
                for (int s = 0; s < surviving_steps; ++s) {
                    EXPECT_EQ(recorder->count_of("n" + std::to_string(s)), 0U);
                }
            }
        }

        // 2. Snapshot power-loss sweep captured right at every node entry without injecting SQLite errors.
        std::vector<std::filesystem::path> snapshots;
        {
            const auto live_path = dir.path() / (w.name + "_snap_live.sqlite");
            WalSyncLog sync_log;
            sync_log.target(live_path);
            std::mutex snap_mu;
            std::size_t snap_idx = 0;
            recorder->set_on_invocation([&](int, const std::string&) {
                std::lock_guard lock(snap_mu);
                const auto snap_path = dir.path() / (w.name + "_snap_" + std::to_string(snap_idx++) + ".sqlite");
                sync_log.snapshot_after_crash(snap_path);
                snapshots.push_back(snap_path);
            });
            auto store = std::make_shared<SqliteCheckpointStore>(live_path.string(), opts);
            auto engine = build_durability_engine(w.graph, store, registry);
            (void)drive_durability_to_completion(*engine, "snap-" + w.name);
            recorder->set_on_invocation({});
        }
        ASSERT_FALSE(snapshots.empty());
        for (const auto& snap_path : snapshots) {
            auto reopened_store = std::make_shared<SqliteCheckpointStore>(snap_path.string(), opts);
            auto reopened_engine = build_durability_engine(w.graph, reopened_store, registry);
            const RunResult recovered = recover_durability_to_completion(
                *reopened_engine, *reopened_store, "snap-" + w.name);
            EXPECT_FALSE(recovered.interrupted);
            EXPECT_EQ(sorted_log(recovered.output), sorted_log(reference.output));
            for (const auto& cp : reopened_store->list("snap-" + w.name)) {
                EXPECT_TRUE(reopened_store->get_writes("snap-" + w.name, cp.id).empty());
            }
        }
    }
}

TEST(CheckpointDurabilityEngineTest, T4_AtBarriersProcessCrashRecoveryMatchesPerStep) {
    struct WorkloadSpec {
        std::string name;
        json graph;
    };
    const std::vector<WorkloadSpec> workloads{
        {"chain", make_durability_chain_graph(3, false, false)},
        {"parallel", make_durability_parallel_graph(3)},
        {"sends", make_durability_send_graph(3)},
        {"pause_after", make_durability_chain_graph(3, /*pause_middle=*/true, false)},
        {"retry", make_durability_chain_graph(3, false, /*flaky_middle=*/true)},
    };

    test_support::UniqueTempDir dir("cp_durability_u4_t4");
    auto recorder = std::make_shared<EngineRecorder>();
    const auto registry = make_durability_registry(recorder);

    SqliteCheckpointStore::Options at_barriers_opts;
    at_barriers_opts.durability = CheckpointDurability::AtBarriers;
    at_barriers_opts.commit_queue = SqliteCheckpointStore::CommitQueueOptions::off();

    SqliteCheckpointStore::Options per_step_opts;
    per_step_opts.durability = CheckpointDurability::PerStep;
    per_step_opts.commit_queue = SqliteCheckpointStore::CommitQueueOptions::off();

    for (const auto& w : workloads) {
        SCOPED_TRACE(w.name);
        auto per_step_ref = std::make_shared<SqliteCheckpointStore>(
            (dir.path() / (w.name + "_ps.sqlite")).string(), per_step_opts);
        auto per_step_engine = build_durability_engine(w.graph, per_step_ref, registry);
        const RunResult ref_result = drive_durability_to_completion(*per_step_engine, "ps-" + w.name);
        const std::uint64_t total_tx = StoreTestAccess::committed_write_transactions(*per_step_ref);
        const std::uint64_t total_stmts = StoreTestAccess::executed_write_statements(*per_step_ref);

        for (std::uint64_t k = 0; k <= total_tx; ++k) {
            const auto db_path = dir.path() / (w.name + "_ab_tx_" + std::to_string(k) + ".sqlite");
            const std::string tid = "ab-tx-" + w.name + "-" + std::to_string(k);
            {
                auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), at_barriers_opts);
                StoreTestAccess::stop_after_committed_transactions(*store, k);
                auto engine = build_durability_engine(w.graph, store, registry);
                try {
                    (void)drive_durability_to_completion(*engine, tid);
                } catch (const std::exception&) {
                }
            }
            recorder->reset_counts();
            auto reopened = std::make_shared<SqliteCheckpointStore>(db_path.string(), at_barriers_opts);
            std::set<int> committed_steps;
            for (const auto& cp : reopened->list(tid)) {
                if (cp.interrupt_phase == CheckpointPhase::Completed ||
                    cp.interrupt_phase == CheckpointPhase::After) {
                    committed_steps.insert(static_cast<int>(cp.step));
                }
            }
            auto eng = build_durability_engine(w.graph, reopened, registry);
            const RunResult rec = recover_durability_to_completion(*eng, *reopened, tid);
            EXPECT_FALSE(rec.interrupted);
            EXPECT_EQ(sorted_log(rec.output), sorted_log(ref_result.output));
            for (const auto& cp : reopened->list(tid)) {
                EXPECT_TRUE(reopened->get_writes(tid, cp.id).empty());
            }
            if (w.name == "chain") {
                for (const int step : committed_steps) {
                    const std::string name = step == 0 ? "entry" : (step == 1 ? "middle" : "exit");
                    EXPECT_EQ(recorder->count_of(name), 0U);
                }
            }
        }

        for (std::uint64_t s = 1; s <= total_stmts; ++s) {
            const auto db_path = dir.path() / (w.name + "_ab_st_" + std::to_string(s) + ".sqlite");
            const std::string tid = "ab-st-" + w.name + "-" + std::to_string(s);
            {
                auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), at_barriers_opts);
                StoreTestAccess::stop_after_write_statements(*store, s);
                auto engine = build_durability_engine(w.graph, store, registry);
                try {
                    (void)drive_durability_to_completion(*engine, tid);
                } catch (const std::exception&) {
                }
            }
            auto reopened = std::make_shared<SqliteCheckpointStore>(db_path.string(), at_barriers_opts);
            auto eng = build_durability_engine(w.graph, reopened, registry);
            const RunResult rec = recover_durability_to_completion(*eng, *reopened, tid);
            EXPECT_FALSE(rec.interrupted);
            EXPECT_EQ(sorted_log(rec.output), sorted_log(ref_result.output));
            for (const auto& cp : reopened->list(tid)) {
                EXPECT_TRUE(reopened->get_writes(tid, cp.id).empty());
            }
        }
    }
}

TEST(CheckpointDurabilityEngineTest, T6_BarriersB1B2B5B6SyncStrictlyBeforeExternalVisibility) {
    test_support::UniqueTempDir dir("cp_durability_u4_t6");
    auto recorder = std::make_shared<EngineRecorder>();
    const auto registry = make_durability_registry(recorder);

    // 1. B1: normal completion and max_steps exhaustion set barrier=true on final step (no extra B8 tx).
    {
        const auto db_path = dir.path() / "t6_b1_normal.sqlite";
        EventLog events;
        recorder->set_event_log(&events);
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);
        auto engine = build_durability_engine(make_durability_chain_graph(3), store, registry);

        events.clear();
        sync_log.reset_counts();
        RunConfig cfg;
        cfg.thread_id = "t6-b1-normal";
        const auto res = engine->run(cfg);
        events.record("return");
        ASSERT_FALSE(res.interrupted);
        const auto log = events.snapshot();
        EXPECT_EQ(count_events_between(log, "node:entry", "node:exit", "sync:wal"), 0U);
        EXPECT_GE(count_events_between(log, "node:exit", "return", "sync:wal"), 1U);
        EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store), 3U);
        EXPECT_EQ(sync_log.unsynced_wal_ops(), 0U);
    }
    {
        const auto db_path = dir.path() / "t6_b1_max_steps.sqlite";
        EventLog events;
        recorder->set_event_log(&events);
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        std::string last_cp;
        {
            auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);
            auto engine = build_durability_engine(make_durability_chain_graph(5), store, registry);
            events.clear();
            sync_log.reset_counts();
            RunConfig cfg;
            cfg.thread_id = "t6-b1-max-steps";
            cfg.max_steps = 2;
            const auto res = engine->run(cfg);
            events.record("return");
            ASSERT_FALSE(res.interrupted);
            EXPECT_TRUE(res.output.value("_neograph", json::object()).value("max_steps_exhausted", false));
            last_cp = res.checkpoint_id;
            const auto log = events.snapshot();
            EXPECT_EQ(count_events_between(log, "node:n0", "node:n1", "sync:wal"), 0U);
            EXPECT_GE(count_events_between(log, "node:n1", "return", "sync:wal"), 1U);
            EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store), 2U);
            sync_log.enter_power_loss();
        }
        sync_log.lose_unsynced();
        SqliteCheckpointStore reopened(db_path.string(), opts);
        const auto latest = reopened.load_latest("t6-b1-max-steps");
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, last_cp);
    }

    // 2. B2: budget_exhausted commits with barrier=true before returning (no extra B8 tx).
    {
        const auto db_path = dir.path() / "t6_b2_budget.sqlite";
        EventLog events;
        recorder->set_event_log(&events);
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        std::string last_cp;
        {
            auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);
            auto engine = build_durability_engine(
                make_durability_chain_graph(3, false, false, std::string("middle")),
                store, registry);
            events.clear();
            sync_log.reset_counts();
            RunConfig cfg;
            cfg.thread_id = "t6-b2";
            cfg.budget_exhausted = std::make_shared<std::atomic<bool>>(false);
            const auto res = engine->run(cfg);
            events.record("return");
            ASSERT_FALSE(res.interrupted);
            last_cp = res.checkpoint_id;
            const auto log = events.snapshot();
            EXPECT_EQ(count_events_between(log, "node:entry", "node:middle", "sync:wal"), 0U);
            EXPECT_GE(count_events_between(log, "node:middle", "return", "sync:wal"), 1U);
            EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store), 3U);
            sync_log.enter_power_loss();
        }
        sync_log.lose_unsynced();
        SqliteCheckpointStore reopened(db_path.string(), opts);
        const auto latest = reopened.load_latest("t6-b2");
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, last_cp);
    }

    // 3. B5: SafePointRequest forces barrier=true on captured step before capture() (no extra B8 tx).
    {
        const auto db_path = dir.path() / "t6_b5_safepoint.sqlite";
        EventLog events;
        recorder->set_event_log(&events);
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        std::string captured_id;
        {
            auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);
            const GraphGenerationIdentity gen{"durability_chain", "test-gen-v1"};
            auto engine = build_durability_engine(make_durability_chain_graph(4), store, registry, {}, gen);
            auto sp_request = std::make_shared<GraphSafePointRequest>(gen);
            ASSERT_TRUE(sp_request->request());

            events.clear();
            sync_log.reset_counts();
            RunConfig cfg;
            cfg.thread_id = "t6-b5";
            const RunResult res = async::run_sync(
                engine->run_until_safe_point_async(cfg, sp_request));
            events.record("return");
            EXPECT_EQ(res.status(), RunStatus::SafePoint);
            ASSERT_TRUE(sp_request->captured());
            captured_id = sp_request->safe_point()->checkpoint().id;
            EXPECT_EQ(captured_id, res.checkpoint_id);
            const auto log = events.snapshot();
            EXPECT_GE(count_events_between(log, "node:n0", "return", "sync:wal"), 1U);
            // B5 synced step 0 on commit; B8 emitted zero follow-up sync transactions.
            EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store), 1U);
            EXPECT_EQ(sync_log.unsynced_wal_ops(), 0U);
            sync_log.enter_power_loss();
        }
        sync_log.lose_unsynced();
        SqliteCheckpointStore reopened(db_path.string(), opts);
        ASSERT_TRUE(reopened.load_by_id(captured_id).has_value());
    }

    // 4. B6: HookRuntime with CheckpointPublished syncs EVERY step before invoking the hook.
    {
        const auto db_path = dir.path() / "t6_b6_hook.sqlite";
        EventLog events;
        recorder->set_event_log(&events);
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);

        DummyAuditTool audit_tool;
        std::vector<int> observed_steps;
        auto hook_rt = make_phase_hook_runtime(
            audit_tool, HookPhase::CheckpointPublished,
            [&](const RuntimeEvent& ev) {
                const int step = ev.data().at("checkpoint_step").get<int>();
                observed_steps.push_back(step);
                EXPECT_EQ(sync_log.unsynced_wal_ops(), 0U)
                    << "WAL still had unsynced ops when CheckpointPublished hook fired for step=" << step;
                events.record("hook:CheckpointPublished:" + std::to_string(step));
            });

        auto engine = build_durability_engine(make_durability_chain_graph(4), store, registry, hook_rt);
        RunMetadata meta;
        meta.owner_scope = "scope-t6";
        meta.run_id = "run-t6";
        meta.trace_id = "trace-t6";

        events.clear();
        sync_log.reset_counts();
        const auto res = drive_durability_to_completion(*engine, "t6-b6", meta);
        ASSERT_FALSE(res.interrupted);
        ASSERT_EQ(observed_steps.size(), 4U);

        const auto log = events.snapshot();
        for (int s = 0; s < 4; ++s) {
            const std::string node_marker = "node:n" + std::to_string(s);
            const std::string hook_marker = "hook:CheckpointPublished:" + std::to_string(s);
            EXPECT_GE(count_events_between(log, node_marker, hook_marker, "sync:wal"), 1U)
                << "Expected sync:wal between " << node_marker << " and " << hook_marker;
        }
    }

    // 5. B8 exit barrier: an uncaught exception after an unsynced interior step flushes before unwinding.
    {
        const auto db_path = dir.path() / "t6_b8_exception_unwind.sqlite";
        EventLog events;
        recorder->set_event_log(&events);
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        {
            auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);
            recorder->set_on_invocation([&](int, const std::string& node_name) {
                if (node_name == "n2") {
                    throw std::runtime_error("injected fault at n2");
                }
            });
            auto engine = build_durability_engine(make_durability_chain_graph(4), store, registry);

            events.clear();
            sync_log.reset_counts();
            RunConfig cfg;
            cfg.thread_id = "t6-b8-throw";
            EXPECT_THROW((void)engine->run(cfg), std::runtime_error);
            events.record("threw");
            recorder->set_on_invocation({});

            const auto log = events.snapshot();
            // n0 and n1 committed internally without syncing; B8 flushed before run() threw.
            EXPECT_EQ(count_events_between(log, "node:n0", "node:n2", "sync:wal"), 0U);
            EXPECT_GE(count_events_between(log, "node:n1", "threw", "sync:wal"), 1U);
            EXPECT_EQ(sync_log.unsynced_wal_ops(), 0U);
            sync_log.enter_power_loss();
        }
        sync_log.lose_unsynced();
        SqliteCheckpointStore reopened(db_path.string(), opts);
        const auto latest = reopened.load_latest("t6-b8-throw");
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->current_node, "n1");
    }

    recorder->set_event_log(nullptr);
}

// ── Unit 5: Effect Gates (G1–G3) & Broker/Managed Tail-Loss Tests ──────────

class EffectSqliteTool final : public Tool {
public:
    EffectSqliteTool(std::string db_path, EventLog* events = nullptr, std::string name = "durability_fx")
        : db_path_(std::move(db_path)), events_(events), name_(std::move(name)) {
        sqlite3* db = nullptr;
        if (sqlite3_open(db_path_.c_str(), &db) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            throw std::runtime_error("cannot open tool effect ledger");
        }
        char* err = nullptr;
        const int rc = sqlite3_exec(
            db, "CREATE TABLE IF NOT EXISTS fx_log(id INTEGER PRIMARY KEY AUTOINCREMENT, note TEXT NOT NULL)",
            nullptr, nullptr, &err);
        if (rc != SQLITE_OK) {
            std::string msg = err ? err : "sqlite error";
            sqlite3_free(err);
            sqlite3_close(db);
            throw std::runtime_error(msg);
        }
        sqlite3_close(db);
    }

    ChatTool get_definition() const override {
        return {name_, "Records one physical tool execution", json::object()};
    }
    std::string get_name() const override { return name_; }

    std::string execute(const json& args) override {
        if (events_) events_->record("effect:tool");
        ++calls_;
        sqlite3* db = nullptr;
        if (sqlite3_open(db_path_.c_str(), &db) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            throw std::runtime_error("cannot open tool ledger");
        }
        sqlite3_stmt* stmt = nullptr;
        const std::string payload = args.dump();
        sqlite3_prepare_v2(db, "INSERT INTO fx_log(note) VALUES(?1)", -1, &stmt, nullptr);
        sqlite3_bind_text(stmt, 1, payload.c_str(), static_cast<int>(payload.size()), SQLITE_TRANSIENT);
        const int step_rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        if (step_rc != SQLITE_DONE) throw std::runtime_error("failed inserting tool ledger row");
        return json{{"tool", name_}, {"recorded", true}}.dump();
    }

    std::size_t calls() const noexcept { return calls_.load(std::memory_order_acquire); }

    std::size_t row_count() const {
        sqlite3* db = nullptr;
        if (sqlite3_open_v2(db_path_.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            return 0;
        }
        sqlite3_stmt* stmt = nullptr;
        std::size_t n = 0;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM fx_log", -1, &stmt, nullptr) == SQLITE_OK) {
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                n = static_cast<std::size_t>(sqlite3_column_int64(stmt, 0));
            }
            sqlite3_finalize(stmt);
        }
        sqlite3_close(db);
        return n;
    }

private:
    std::string db_path_;
    EventLog* events_ = nullptr;
    std::string name_;
    std::atomic<std::size_t> calls_{0};
};

class GateRecordingArtifactProvider final : public ArtifactProvider {
public:
    explicit GateRecordingArtifactProvider(EventLog* events) : events_(events) {}
    std::string get_name() const override { return "durability-artifact"; }

protected:
    asio::awaitable<ArtifactOperation> do_start(ArtifactRequest, ArtifactEventCallback) override {
        if (events_) events_->record("effect:artifact_start");
        ArtifactOperation op;
        op.id = "op-1";
        op.status = ArtifactOperationStatus::Running;
        co_return op;
    }

    asio::awaitable<ArtifactOperation> do_poll(ArtifactOperation op) override {
        if (events_) events_->record("effect:artifact_poll");
        op.status = ArtifactOperationStatus::Succeeded;
        op.artifacts.push_back(Artifact{
            .identity = "art-1",
            .uri = "artifact://art-1",
            .media_type = "text/plain",
            .size_bytes = 2,
            .metadata = json::object(),
        });
        co_return op;
    }

private:
    EventLog* events_ = nullptr;
};

class GateRecordingBroker final : public ProviderCallBroker {
public:
    explicit GateRecordingBroker(EventLog* events) : events_(events) {}

    asio::awaitable<sp::runtime::Result> invoke(ProviderCallIdentity,
                                                std::shared_ptr<Provider> provider,
                                                ProviderRequest request) override {
        if (events_) events_->record("broker:invoke");
        co_return co_await provider->invoke_async(std::move(request));
    }

private:
    EventLog* events_ = nullptr;
};

struct EffectNodeDeps {
    std::shared_ptr<EngineRecorder> recorder;
    std::shared_ptr<Provider> provider;
    std::shared_ptr<Tool> tool;
    std::shared_ptr<ArtifactProvider> artifact_provider;
    EventLog* events = nullptr;
};

class EffectDispatchNode final : public GraphNode, public RuntimeInterpositionConsumer {
public:
    EffectDispatchNode(std::string name, json config, std::shared_ptr<EffectNodeDeps> deps)
        : name_(std::move(name)), config_(std::move(config)), deps_(std::move(deps)) {}

    asio::awaitable<NodeOutput> run(NodeInput in) override {
        deps_->recorder->record_invocation(in.ctx.step, name_);
        const std::string mode = config_.at("mode").get<std::string>();
        std::string label = name_;

        if (mode == "tool") {
            auto exec = make_tool_execution_context(in.ctx);
            // GCC 13 cannot lower nested temporary vectors across this co_await.
            std::vector<ToolCall> calls;
            calls.push_back(ToolCall{"tc-1", deps_->tool->get_name(), json{{"step", in.ctx.step}}.dump()});
            std::vector<Tool*> tools{deps_->tool.get()};
            ToolGate gate = in.ctx.tool_gate;
            ToolGateContext gate_ctx;
            const auto msgs = co_await dispatch_tool_calls(
                std::move(calls), std::move(tools), gate, std::move(gate_ctx), std::move(exec));
            const bool expect_denied = config_.value("expect_denied", false);
            if (msgs.size() != 1 || msgs[0].tool_status != (expect_denied ? "rejected" : "succeeded")) {
                throw std::runtime_error("tool dispatch failed");
            }
            label = "tool:" + msgs[0].content;
        } else if (mode == "direct_provider") {
            auto req = test::request("fixture-model", "hi");
            auto res = co_await deps_->provider->invoke_async(std::move(req));
            if (!res || !std::holds_alternative<sp::Completion>(*res)) {
                throw std::runtime_error("direct provider failed");
            }
        } else if (mode == "broker_provider" || mode == "strict_provider") {
            auto req = test::request("fixture-model", "hi");
            auto broker = provider_call_broker(in.ctx);
            auto identity = make_provider_call_identity(in.ctx, name_);
            auto res = co_await invoke_provider(
                deps_->provider, std::move(req), {}, {}, std::move(broker), std::move(identity));
            if (!res || !std::holds_alternative<sp::Completion>(*res)) {
                throw std::runtime_error(mode + " failed");
            }
        } else if (mode == "managed_provider") {
            ProviderControls controls;
            controls.max_output_tokens = 1;
            auto req = make_provider_request(
                *deps_->provider, "managed-model", {test::message("hi", sp::Role::User)}, {},
                std::move(controls));
            req.cancel_token = in.ctx.cancel_token;
            req.options.deadline = in.ctx.deadline;
            auto broker = provider_call_broker(in.ctx);
            auto identity = make_provider_call_identity(in.ctx, name_);
            auto res = co_await invoke_provider(
                deps_->provider, std::move(req), {}, {}, std::move(broker), std::move(identity));
            if (!res || !std::holds_alternative<sp::Completion>(*res)) {
                throw std::runtime_error("managed provider failed");
            }
        } else if (mode == "artifact") {
            ArtifactRequest req;
            req.operation = "render";
            req.input = json{{"prompt", "hi"}};
            req.mode = ArtifactExecutionMode::LongRunning;
            req.poll.interval = std::chrono::milliseconds(1);
            req.poll.max_attempts = 4;
            req.cancel_token = in.ctx.cancel_token;
            const auto op = co_await deps_->artifact_provider->execute_async(std::move(req));
            if (!op.succeeded()) throw std::runtime_error("artifact provider failed");
        } else {
            throw std::logic_error("unknown EffectDispatchNode mode: " + mode);
        }

        NodeOutput out;
        out.writes.push_back(ChannelWrite{"log", json::array({std::move(label)})});
        co_return out;
    }

    std::string get_name() const override { return name_; }

private:
    std::string name_;
    json config_;
    std::shared_ptr<EffectNodeDeps> deps_;
};

#if defined(NEOGRAPH_DURABILITY_HAVE_A2A)
struct DurabilityA2AServer {
    httplib::Server svr;
    std::thread thread;
    int port = 0;
    EventLog* events = nullptr;

    explicit DurabilityA2AServer(EventLog* events) : events(events) {
        svr.Get("/.well-known/agent-card.json", [this](const httplib::Request&, httplib::Response& res) {
            const json card = {
                {"name", "durability-a2a"},
                {"description", "gate test agent"},
                {"url", this->url()},
                {"version", "1.0"},
                {"protocolVersion", "0.3.0"},
                {"preferredTransport", "JSONRPC"},
                {"capabilities", {{"streaming", false}, {"pushNotifications", false}}},
                {"defaultInputModes", {"text/plain"}},
                {"defaultOutputModes", {"text/plain"}},
                {"skills", json::array()},
            };
            res.status = 200;
            res.set_content(card.dump(), "application/json");
        });
        svr.Post("/", [this](const httplib::Request& req, httplib::Response& res) {
            if (this->events) this->events->record("effect:a2a");
            int id = 0;
            try {
                const auto parsed = json::parse(req.body);
                if (parsed.is_object()) id = parsed.value("id", 0);
            } catch (...) {
            }
            const json envelope = {
                {"jsonrpc", "2.0"},
                {"id", id},
                {"result",
                 {{"kind", "task"},
                  {"id", "a2a-t-1"},
                  {"contextId", "a2a-c-1"},
                  {"status", {{"state", "completed"}}},
                  {"history",
                   json::array({{{"kind", "message"},
                                 {"messageId", "a2a-m-1"},
                                 {"role", "agent"},
                                 {"parts", json::array({{{"kind", "text"}, {"text", "a2a-ok"}}})}}})}}},
            };
            res.status = 200;
            res.set_content(envelope.dump(), "application/json");
        });
        port = svr.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { svr.listen_after_bind(); });
        for (int i = 0; i < 200 && !svr.is_running(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    ~DurabilityA2AServer() {
        svr.stop();
        if (thread.joinable()) thread.join();
    }

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port); }
};
#endif

GraphRegistry make_effect_gate_registry(std::shared_ptr<EffectNodeDeps> deps) {
    GraphRegistry reg = make_durability_registry(deps->recorder);
    reg.register_type(
        "durability.effect",
        [deps](const std::string& name, const json& config, const NodeContext&) {
            return std::make_unique<EffectDispatchNode>(name, config, deps);
        },
        json{{"type", "object"}});
    return reg;
}

json make_three_step_effect_graph(const std::string& effect_node_type,
                                  const json& effect_node_config,
                                  const std::string& name = "durability_effect_gate") {
    json effect_node = effect_node_config;
    effect_node["type"] = effect_node_type;
    return {
        {"schema_version", 1},
        {"name", name},
        {"channels", json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}}}},
        {"nodes",
         {{"prefix", json{{"type", "durability.node"}, {"label", "prefix"}}},
          {"act", std::move(effect_node)},
          {"suffix", json{{"type", "durability.node"}, {"label", "suffix"}}}}},
        {"edges",
         json::array({json{{"from", "__start__"}, {"to", "prefix"}},
                      json{{"from", "prefix"}, {"to", "act"}},
                      json{{"from", "act"}, {"to", "suffix"}},
                      json{{"from", "suffix"}, {"to", "__end__"}}})},
    };
}

std::shared_ptr<sp::NativeArchive> provision_managed_archive(
    const std::filesystem::path& custody_dir,
    const std::string& owner_scope) {
    std::filesystem::create_directory(custody_dir);
    std::filesystem::permissions(custody_dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
    const auto desc = test::descriptor(
        "openai.chat", "https://fixture.invalid",
        test::policy_with_models(json::parse(sp::config_defaults::descriptor_policy_json),
                                 {{"openai.chat", "managed-model", 8}}));
    auto provisioned = sp::NativeArchive::provision(
        (custody_dir / "archive").string(), (custody_dir / "archive.key").string(),
        owner_scope, desc);
    if (!std::holds_alternative<std::shared_ptr<sp::NativeArchive>>(provisioned)) {
        throw std::runtime_error("failed provisioning NativeArchive for durability test");
    }
    return std::get<std::shared_ptr<sp::NativeArchive>>(std::move(provisioned));
}

TEST(CheckpointDurabilityGateTest, T5_EffectGatesSyncBeforeEffectsAndForceStepBarrier) {
    test_support::UniqueTempDir dir("cp_durability_u5_t5");

    // 1. Tool dispatch (G2) + BeforeToolExecution hook: sync precedes hook, hook precedes tool, and B7 syncs step.
    {
        const auto db_path = dir.path() / "t5_tool.sqlite";
        EventLog events;
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);

        auto deps = std::make_shared<EffectNodeDeps>();
        deps->recorder = std::make_shared<EngineRecorder>();
        deps->recorder->set_event_log(&events);
        deps->tool = std::make_shared<EffectSqliteTool>((dir.path() / "tool_fx_a.sqlite").string(), &events);
        deps->events = &events;

        DummyAuditTool hook_audit_tool;
        auto hook_rt = make_phase_hook_runtime(
            hook_audit_tool, HookPhase::BeforeToolExecution,
            [&](const RuntimeEvent&) { events.record("hook:BeforeToolExecution"); });

        const auto reg = make_effect_gate_registry(deps);
        auto engine = build_durability_engine(
            make_three_step_effect_graph("durability.effect", json{{"mode", "tool"}}),
            store, reg, hook_rt);

        events.clear();
        sync_log.reset_counts();
        RunMetadata meta;
        meta.owner_scope = "scope-t5-tool";
        meta.run_id = "run-t5-tool";
        meta.trace_id = "trace-t5-tool";
        const auto res = drive_durability_to_completion(*engine, "t5-tool", meta);
        ASSERT_FALSE(res.interrupted);

        const auto log = events.snapshot();
        EXPECT_GE(count_events_between(log, "node:prefix", "hook:BeforeToolExecution", "sync:wal"), 1U);
        EXPECT_GE(count_events_between(log, "node:prefix", "effect:tool", "sync:wal"), 1U);
        EXPECT_EQ(count_events_between(log, "node:prefix", "effect:tool", "hook:BeforeToolExecution"), 1U);
        EXPECT_GE(count_events_between(log, "effect:tool", "node:suffix", "sync:wal"), 1U);
    }

    // 2. Direct unmediated provider dispatch (G1).
    {
        const auto db_path = dir.path() / "t5_direct_provider.sqlite";
        EventLog events;
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);

        auto deps = std::make_shared<EffectNodeDeps>();
        deps->recorder = std::make_shared<EngineRecorder>();
        deps->recorder->set_event_log(&events);
        deps->events = &events;
        deps->provider = std::make_shared<test::LocalProvider>(
            [&events](ProviderRequest, const PreparedProviderRequest&,
                      const test::LocalProvider::EventCallback&) -> asio::awaitable<sp::runtime::Result> {
                events.record("effect:provider_direct");
                co_return test::success("ok");
            },
            "direct-probe");

        const auto reg = make_effect_gate_registry(deps);
        auto engine = build_durability_engine(
            make_three_step_effect_graph("durability.effect", json{{"mode", "direct_provider"}}),
            store, reg);

        events.clear();
        sync_log.reset_counts();
        const auto res = drive_durability_to_completion(*engine, "t5-direct");
        ASSERT_FALSE(res.interrupted);

        const auto log = events.snapshot();
        EXPECT_GE(count_events_between(log, "node:prefix", "effect:provider_direct", "sync:wal"), 1U);
        EXPECT_GE(count_events_between(log, "effect:provider_direct", "node:suffix", "sync:wal"), 1U);
    }

    // 3. Brokered provider dispatch (G1 broker).
    {
        const auto db_path = dir.path() / "t5_broker_provider.sqlite";
        EventLog events;
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);

        auto deps = std::make_shared<EffectNodeDeps>();
        deps->recorder = std::make_shared<EngineRecorder>();
        deps->recorder->set_event_log(&events);
        deps->events = &events;
        deps->provider = std::make_shared<test::LocalProvider>(
            [&events](ProviderRequest, const PreparedProviderRequest&,
                      const test::LocalProvider::EventCallback&) -> asio::awaitable<sp::runtime::Result> {
                events.record("effect:provider_broker");
                co_return test::success("ok");
            },
            "broker-probe");

        const auto reg = make_effect_gate_registry(deps);
        auto engine = build_durability_engine(
            make_three_step_effect_graph("durability.effect", json{{"mode", "broker_provider"}}),
            store, reg);

        RunConfig cfg;
        cfg.thread_id = "t5-broker";
        RunMetadata meta;
        meta.owner_scope = "scope-t5-broker";
        meta.run_id = "run-t5-broker";
        RunResources res_cfg;
        res_cfg.provider_call_broker = std::make_shared<GateRecordingBroker>(&events);

        events.clear();
        sync_log.reset_counts();
        const auto res = async::run_sync(engine->run_async(std::move(cfg), std::move(meta), std::move(res_cfg)));
        ASSERT_FALSE(res.interrupted);

        const auto log = events.snapshot();
        EXPECT_GE(count_events_between(log, "node:prefix", "broker:invoke", "sync:wal"), 1U);
        EXPECT_GE(count_events_between(log, "effect:provider_broker", "node:suffix", "sync:wal"), 1U);
    }

    // 4. Managed-budget provider dispatch (G1 managed claim): no duplicate standalone barrier tx before begin_managed_effect.
    {
        const auto db_path = dir.path() / "t5_managed_provider.sqlite";
        EventLog events;
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        opts.commit_queue = SqliteCheckpointStore::CommitQueueOptions::off();
        auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);

        auto deps = std::make_shared<EffectNodeDeps>();
        deps->recorder = std::make_shared<EngineRecorder>();
        deps->recorder->set_event_log(&events);
        deps->events = &events;
        deps->provider = std::make_shared<test::LocalProvider>(
            [&events](ProviderRequest, const PreparedProviderRequest&,
                      const test::LocalProvider::EventCallback&) -> asio::awaitable<sp::runtime::Result> {
                events.record("effect:provider_managed");
                co_return test::success("ok", test::usage(2, 1, 3));
            },
            "managed-probe", test::bounded_client("managed-model", 8));

        auto archive = provision_managed_archive(dir.path() / "t5_mb_custody", "scope-t5-managed");
        const auto reg = make_effect_gate_registry(deps);
        auto engine = build_durability_engine(
            make_three_step_effect_graph("durability.effect", json{{"mode", "managed_provider"}}),
            store, reg, {}, std::nullopt, archive);

        events.clear();
        sync_log.reset_counts();
        RunConfig cfg;
        cfg.thread_id = "t5-managed";
        cfg.model_token_budget = 30;
        RunMetadata meta;
        meta.owner_scope = "scope-t5-managed";
        meta.run_id = "run-t5-managed";
        const auto res = engine->run(cfg, meta);
        ASSERT_FALSE(res.interrupted);

        const auto log = events.snapshot();
        EXPECT_GE(count_events_between(log, "node:prefix", "effect:provider_managed", "sync:wal"), 1U);
        EXPECT_GE(count_events_between(log, "effect:provider_managed", "node:suffix", "sync:wal"), 1U);
        // Acquire + kManagedBankRootNode + prefix + begin + settle + act + suffix + lease release == 8 write txs
        // (zero extra standalone sync_barrier transactions before begin_managed_effect or after suffix).
        EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store), 8U);
    }

    // 5. Strict RuntimeInterpositionController dispatch (G1 strict).
    {
        const auto db_path = dir.path() / "t5_strict.sqlite";
        EventLog events;
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);

        auto deps = std::make_shared<EffectNodeDeps>();
        deps->recorder = std::make_shared<EngineRecorder>();
        deps->recorder->set_event_log(&events);
        deps->events = &events;
        deps->provider = std::make_shared<test::LocalProvider>(
            [&events](ProviderRequest, const PreparedProviderRequest&,
                      const test::LocalProvider::EventCallback&) -> asio::awaitable<sp::runtime::Result> {
                events.record("effect:provider_strict");
                co_return test::success("ok");
            },
            "strict-probe");

        auto contexts = std::make_shared<SQLiteContextStore>((dir.path() / "strict_ctx.sqlite").string());
        auto receipts = std::make_shared<SQLiteProviderDispatchReceiptStore>(
            (dir.path() / "strict_rcpt.sqlite").string());
        const ContextStoreFeed feed{"scope-strict", "feed-strict"};
        RuntimeHistoryRecordData rec_data;
        rec_data.feed_id = "feed-strict";
        rec_data.sequence = 1;
        rec_data.message_id = "m-1";
        rec_data.trust = RuntimeTrustClass::UntrustedInput;
        rec_data.message = test::message("hello", sp::Role::User);
        ASSERT_EQ(contexts->append_history(feed, RuntimeHistoryRecord::create(std::move(rec_data)), std::nullopt),
                  ContextStoreAppendResult::Appended);
        const auto snap = contexts->snapshot_history(feed, 1, 1);
        ContextEpochData epoch_data;
        epoch_data.run_id = "run-strict";
        epoch_data.sequence = 1;
        epoch_data.feed_id = "feed-strict";
        epoch_data.raw_from_sequence = 1;
        epoch_data.raw_through_sequence = 1;
        epoch_data.raw_window_digest = snap.digest;
        epoch_data.guarantee_profile = RuntimeGuaranteeProfile::Strict;
        const std::string policy_digest = Provider::request_policy_identity(
            deps->provider->prepare(test::request("fixture-model", "hi")));
        auto controller = std::make_shared<RuntimeInterpositionController>(
            deps->provider, contexts, receipts, policy_digest, 1000);
        controller->activate("scope-strict", ContextEpoch::create(std::move(epoch_data)));

        const auto reg = make_effect_gate_registry(deps);
        auto engine = build_durability_engine(
            make_three_step_effect_graph("durability.effect", json{{"mode", "strict_provider"}}),
            store, reg);
        engine->set_runtime_interposition(controller);

        events.clear();
        sync_log.reset_counts();
        RunMetadata meta;
        meta.owner_scope = "scope-strict";
        meta.run_id = "run-strict";
        const auto res = drive_durability_to_completion(*engine, "t5-strict", meta);
        ASSERT_FALSE(res.interrupted);

        const auto log = events.snapshot();
        EXPECT_GE(count_events_between(log, "node:prefix", "effect:provider_strict", "sync:wal"), 1U);
        EXPECT_GE(count_events_between(log, "effect:provider_strict", "node:suffix", "sync:wal"), 1U);
    }

    // 6. A2ACallerNode (G3 A2A).
#if defined(NEOGRAPH_DURABILITY_HAVE_A2A)
    {
        const auto db_path = dir.path() / "t5_a2a.sqlite";
        EventLog events;
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        DurabilityA2AServer srv(&events);
        auto client = std::make_shared<a2a::A2AClient>(srv.url());
        (void)client->fetch_agent_card();

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);

        auto deps = std::make_shared<EffectNodeDeps>();
        deps->recorder = std::make_shared<EngineRecorder>();
        deps->recorder->set_event_log(&events);
        deps->events = &events;
        GraphRegistry reg = make_effect_gate_registry(deps);
        reg.register_type(
            "durability.a2a",
            [client](const std::string& name, const json&, const NodeContext&) {
                return std::make_unique<a2a::A2ACallerNode>(name, client, "prompt", "response");
            },
            json{{"type", "object"}});

        json graph = make_three_step_effect_graph("durability.a2a", json::object(), "durability_a2a");
        graph["channels"]["prompt"] = json{{"reducer", "overwrite"}, {"initial", "ping"}};
        graph["channels"]["response"] = json{{"reducer", "overwrite"}, {"initial", ""}};
        graph["channels"]["response_task_id"] = json{{"reducer", "overwrite"}, {"initial", ""}};
        graph["channels"]["response_context_id"] = json{{"reducer", "overwrite"}, {"initial", ""}};
        auto engine = build_durability_engine(graph, store, reg);

        events.clear();
        sync_log.reset_counts();
        const auto res = drive_durability_to_completion(*engine, "t5-a2a");
        ASSERT_FALSE(res.interrupted);
        EXPECT_EQ(res.output.at("channels").at("response").at("value"), json("a2a-ok"));

        const auto log = events.snapshot();
        EXPECT_GE(count_events_between(log, "node:prefix", "effect:a2a", "sync:wal"), 1U);
        EXPECT_GE(count_events_between(log, "effect:a2a", "node:suffix", "sync:wal"), 1U);
    }
#endif

    // 7. ArtifactProvider (G3 start + poll).
    {
        const auto db_path = dir.path() / "t5_artifact.sqlite";
        EventLog events;
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);

        auto deps = std::make_shared<EffectNodeDeps>();
        deps->recorder = std::make_shared<EngineRecorder>();
        deps->recorder->set_event_log(&events);
        deps->events = &events;
        deps->artifact_provider = std::make_shared<GateRecordingArtifactProvider>(&events);

        const auto reg = make_effect_gate_registry(deps);
        auto engine = build_durability_engine(
            make_three_step_effect_graph("durability.effect", json{{"mode", "artifact"}}),
            store, reg);

        events.clear();
        sync_log.reset_counts();
        const auto res = drive_durability_to_completion(*engine, "t5-artifact");
        ASSERT_FALSE(res.interrupted);

        const auto log = events.snapshot();
        EXPECT_GE(count_events_between(log, "node:prefix", "effect:artifact_start", "sync:wal"), 1U);
        EXPECT_GE(count_events_between(log, "effect:artifact_poll", "node:suffix", "sync:wal"), 1U);
    }

    // 8. Stateless Subgraph invoking an external effect bubbles mark_effect() to parent (B7 + sync).
    {
        const auto db_path = dir.path() / "t5_stateless_subgraph.sqlite";
        EventLog events;
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);

        auto deps = std::make_shared<EffectNodeDeps>();
        deps->recorder = std::make_shared<EngineRecorder>();
        deps->recorder->set_event_log(&events);
        deps->events = &events;
        deps->provider = std::make_shared<test::LocalProvider>(
            [&events](ProviderRequest, const PreparedProviderRequest&,
                      const test::LocalProvider::EventCallback&) -> asio::awaitable<sp::runtime::Result> {
                events.record("effect:subgraph_provider");
                co_return test::success("sub-ok");
            },
            "sub-probe");

        GraphRegistry reg = make_effect_gate_registry(deps);
        const json child_def = {
            {"schema_version", 1},
            {"name", "stateless_effect_child"},
            {"channels", json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}}}},
            {"nodes", {{"child_act", json{{"type", "durability.effect"}, {"mode", "direct_provider"}}}}},
            {"edges",
             json::array({json{{"from", "__start__"}, {"to", "child_act"}},
                          json{{"from", "child_act"}, {"to", "__end__"}}})},
        };
        auto child_raw = build_durability_engine(child_def, nullptr, reg);
        std::shared_ptr<GraphEngine> child_engine(child_raw.release());
        reg.register_type(
            "durability.stateless_sub",
            [child_engine](const std::string& name, const json&, const NodeContext&) {
                return std::make_unique<SubgraphNode>(
                    name, child_engine, std::map<std::string, std::string>{},
                    std::map<std::string, std::string>{}, SubgraphPersistence::Stateless);
            },
            json{{"type", "object"}});

        auto engine = build_durability_engine(
            make_three_step_effect_graph("durability.stateless_sub", json::object(), "parent_stateless"),
            store, reg);

        events.clear();
        sync_log.reset_counts();
        const auto res = drive_durability_to_completion(*engine, "t5-stateless-sub");
        ASSERT_FALSE(res.interrupted);

        const auto log = events.snapshot();
        EXPECT_GE(count_events_between(log, "node:prefix", "effect:subgraph_provider", "sync:wal"), 1U);
        // B7 must bubble up to parent's step 1 commit before suffix starts.
        EXPECT_GE(count_events_between(log, "effect:subgraph_provider", "node:suffix", "sync:wal"), 1U);
    }

    // 9. All-denied ToolGate fast path skips G2 pre-tool sync and does not set B7.
    {
        const auto db_path = dir.path() / "t5_tool_all_denied.sqlite";
        EventLog events;
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        SqliteCheckpointStore::Options opts;
        opts.durability = CheckpointDurability::AtBarriers;
        auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);

        auto deps = std::make_shared<EffectNodeDeps>();
        deps->recorder = std::make_shared<EngineRecorder>();
        deps->recorder->set_event_log(&events);
        auto fx_tool = std::make_shared<EffectSqliteTool>((dir.path() / "tool_fx_denied.sqlite").string(), &events);
        deps->tool = fx_tool;
        deps->events = &events;

        const auto reg = make_effect_gate_registry(deps);
        auto engine = build_durability_engine(
            make_three_step_effect_graph(
                "durability.effect", json{{"mode", "tool"}, {"expect_denied", true}}, "denied_tool_graph"),
            store, reg);
        std::atomic<std::size_t> gate_calls{0};
        engine->set_tool_gate([&events, &gate_calls](ToolCall, ToolGateContext) -> asio::awaitable<ToolDecision> {
            ++gate_calls;
            events.record("gate:deny");
            co_return ToolDecision::deny("policy denied all tool calls");
        });

        events.clear();
        sync_log.reset_counts();
        const auto res = drive_durability_to_completion(*engine, "t5-tool-denied");
        ASSERT_FALSE(res.interrupted);
        EXPECT_EQ(gate_calls.load(), 1U);
        EXPECT_EQ(fx_tool->calls(), 0U);
        EXPECT_EQ(fx_tool->row_count(), 0U);

        const auto log = events.snapshot();
        EXPECT_EQ(count_events_between(log, "node:prefix", "node:suffix", "sync:wal"), 0U);
        EXPECT_GE(sync_log.wal_syncs(), 1U);
    }

    // 10. is_same_store_child Subgraphs (PerThread & PerInvocation) sharing parent's AtBarriers store:
    //     interior child steps defer without child B1/B8 syncs; child effect gates sync & bubble B7;
    //     parent exit barrier flushes everything on completion or unwind.
    {
        // (a) PerThread interior-only child defers all child steps across parent step boundaries.
        {
            const auto db_path = dir.path() / "t5_same_store_per_thread.sqlite";
            EventLog events;
            WalSyncLog sync_log(&events);
            sync_log.target(db_path);

            SqliteCheckpointStore::Options opts;
            opts.durability = CheckpointDurability::AtBarriers;
            auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);

            auto recorder = std::make_shared<EngineRecorder>();
            recorder->set_event_log(&events);
            GraphRegistry reg = make_durability_registry(recorder);
            auto child_raw = build_durability_engine(make_durability_chain_graph(4), store, reg);
            std::shared_ptr<GraphEngine> child_engine(child_raw.release());
            reg.register_type(
                "durability.per_thread_sub",
                [child_engine](const std::string& name, const json&, const NodeContext&) {
                    return std::make_unique<SubgraphNode>(
                        name, child_engine, std::map<std::string, std::string>{},
                        std::map<std::string, std::string>{}, SubgraphPersistence::PerThread);
                },
                json{{"type", "object"}});

            auto engine = build_durability_engine(
                make_three_step_effect_graph("durability.per_thread_sub", json::object(), "parent_per_thread"),
                store, reg);

            events.clear();
            sync_log.reset_counts();
            const auto res = drive_durability_to_completion(*engine, "t5-same-store-per-thread");
            ASSERT_FALSE(res.interrupted);
            EXPECT_EQ(sync_log.unsynced_wal_ops(), 0U);

            const auto log = events.snapshot();
            // Neither prefix, nor child n0/n1/n2, nor parent step 1 synced before suffix started.
            EXPECT_EQ(count_events_between(log, "node:prefix", "node:suffix", "sync:wal"), 0U);
            EXPECT_GE(sync_log.wal_syncs(), 1U);
            EXPECT_TRUE(store->load_latest("t5-same-store-per-thread").has_value());
        }

        // (b) PerInvocation effect-emitting child syncs before its effect, bubbles B7 to parent,
        //     and parent B8 exit flushes child + parent tail on unwind.
        {
            const auto db_path = dir.path() / "t5_same_store_per_invocation.sqlite";
            EventLog events;
            WalSyncLog sync_log(&events);
            sync_log.target(db_path);

            SqliteCheckpointStore::Options opts;
            opts.durability = CheckpointDurability::AtBarriers;
            {
                auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);
                auto deps = std::make_shared<EffectNodeDeps>();
                deps->recorder = std::make_shared<EngineRecorder>();
                deps->recorder->set_event_log(&events);
                deps->events = &events;
                deps->provider = std::make_shared<test::LocalProvider>(
                    [&events](ProviderRequest, const PreparedProviderRequest&,
                              const test::LocalProvider::EventCallback&) -> asio::awaitable<sp::runtime::Result> {
                        events.record("effect:per_inv_provider");
                        co_return test::success("sub-inv-ok");
                    },
                    "per-inv-probe");

                GraphRegistry reg = make_effect_gate_registry(deps);
                const json child_def = {
                    {"schema_version", 1},
                    {"name", "per_inv_effect_child"},
                    {"channels", json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}}}},
                    {"nodes",
                     {{"c0", json{{"type", "durability.node"}, {"label", "c0"}}},
                      {"child_act", json{{"type", "durability.effect"}, {"mode", "direct_provider"}}}}},
                    {"edges",
                     json::array({json{{"from", "__start__"}, {"to", "c0"}},
                                  json{{"from", "c0"}, {"to", "child_act"}},
                                  json{{"from", "child_act"}, {"to", "__end__"}}})},
                };
                auto child_raw = build_durability_engine(child_def, store, reg);
                std::shared_ptr<GraphEngine> child_engine(child_raw.release());
                reg.register_type(
                    "durability.per_inv_sub",
                    [child_engine](const std::string& name, const json&, const NodeContext&) {
                        return std::make_unique<SubgraphNode>(
                            name, child_engine, std::map<std::string, std::string>{},
                            std::map<std::string, std::string>{}, SubgraphPersistence::PerInvocation);
                    },
                    json{{"type", "object"}});

                auto engine = build_durability_engine(
                    make_three_step_effect_graph("durability.per_inv_sub", json::object(), "parent_per_inv"),
                    store, reg);

                events.clear();
                sync_log.reset_counts();
                const auto res = drive_durability_to_completion(*engine, "t5-same-store-per-inv");
                ASSERT_FALSE(res.interrupted);

                const auto log = events.snapshot();
                EXPECT_GE(count_events_between(log, "node:c0", "effect:per_inv_provider", "sync:wal"), 1U);
                EXPECT_GE(count_events_between(log, "effect:per_inv_provider", "node:suffix", "sync:wal"), 1U);
                EXPECT_EQ(sync_log.unsynced_wal_ops(), 0U);
            }

            // Parent unwind fault after child interior steps flushes child tail at parent B8.
            {
                const auto fail_db = dir.path() / "t5_same_store_per_inv_fail.sqlite";
                EventLog fail_events;
                WalSyncLog fail_sync_log(&fail_events);
                fail_sync_log.target(fail_db);
                {
                    auto fail_store = std::make_shared<SqliteCheckpointStore>(fail_db.string(), opts);
                    auto recorder = std::make_shared<EngineRecorder>();
                    recorder->set_event_log(&fail_events);
                    recorder->set_on_invocation([&](int, const std::string& node_name) {
                        if (node_name == "suffix") {
                            throw std::runtime_error("parent suffix fault");
                        }
                    });
                    GraphRegistry reg = make_durability_registry(recorder);
                    auto child_raw = build_durability_engine(
                        make_durability_chain_graph(2), fail_store, reg);
                    std::shared_ptr<GraphEngine> child_engine(child_raw.release());
                    reg.register_type(
                        "durability.per_inv_fail_sub",
                        [child_engine](const std::string& name, const json&, const NodeContext&) {
                            return std::make_unique<SubgraphNode>(
                                name, child_engine, std::map<std::string, std::string>{},
                                std::map<std::string, std::string>{}, SubgraphPersistence::PerInvocation);
                        },
                        json{{"type", "object"}});
                    auto engine = build_durability_engine(
                        make_three_step_effect_graph("durability.per_inv_fail_sub", json::object(),
                                                     "parent_per_inv_fail"),
                        fail_store, reg);

                    fail_events.clear();
                    fail_sync_log.reset_counts();
                    RunConfig cfg;
                    cfg.thread_id = "t5-same-store-unwind";
                    EXPECT_THROW((void)engine->run(cfg), std::runtime_error);
                    fail_events.record("threw");

                    const auto log = fail_events.snapshot();
                    EXPECT_EQ(count_events_between(log, "node:prefix", "node:suffix", "sync:wal"), 0U);
                    EXPECT_GE(count_events_between(log, "node:exit", "threw", "sync:wal"), 1U);
                    EXPECT_EQ(fail_sync_log.unsynced_wal_ops(), 0U);
                    fail_sync_log.enter_power_loss();
                }
                fail_sync_log.lose_unsynced();
                SqliteCheckpointStore reopened(fail_db.string(), opts);
                const auto latest = reopened.load_latest("t5-same-store-unwind");
                ASSERT_TRUE(latest.has_value());
                EXPECT_EQ(latest->current_node, "act");
            }
        }
    }

#if defined(NEOGRAPH_DURABILITY_HAVE_A2A)
    // 11. Direct Provider::complete_endpoint (sync) & complete_endpoint_async (async) enforce G1 + B7.
    {
        struct ScopedEndpointServer {
            httplib::Server svr;
            std::thread server_thread;
            int port = 0;
            EventLog* events = nullptr;
            std::atomic<std::size_t> calls{0};

            explicit ScopedEndpointServer(EventLog* log_ptr) : events(log_ptr) {
                svr.Post("/v1/embeddings", [this](const httplib::Request&, httplib::Response& res) {
                    calls.fetch_add(1U, std::memory_order_relaxed);
                    if (events) events->record("effect:endpoint_http");
                    res.status = 200;
                    res.set_content(test::endpoints::embedding_body(), "application/json");
                });
                port = svr.bind_to_any_port("127.0.0.1");
                if (port > 0) {
                    server_thread = std::thread([this] { svr.listen_after_bind(); });
                    for (int i = 0; i < 200 && !svr.is_running(); ++i) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                }
            }
            ~ScopedEndpointServer() {
                svr.stop();
                if (server_thread.joinable()) server_thread.join();
            }
            ScopedEndpointServer(const ScopedEndpointServer&) = delete;
            ScopedEndpointServer& operator=(const ScopedEndpointServer&) = delete;
            std::string origin() const { return "http://127.0.0.1:" + std::to_string(port); }
        };

        const std::vector<std::string> ep_modes = {
            "ep_sync_req", "ep_sync_prep", "ep_async_req", "ep_async_prep"};
        for (const std::string& mode : ep_modes) {
            const auto db_path = dir.path() / ("t5_" + mode + ".sqlite");
            EventLog events;
            WalSyncLog sync_log(&events);
            sync_log.target(db_path);

            ScopedEndpointServer http_server(&events);
            ASSERT_GT(http_server.port, 0);
            struct LocalEndpointProvider final : public Provider {
                explicit LocalEndpointProvider(std::shared_ptr<sp::runtime::Client> c) : client(std::move(c)) {}
                std::string get_name() const override { return "durability-endpoint"; }
                std::string_view family() const noexcept override { return "openai.chat"; }
                PreparedProviderRequest prepare(ProviderRequest) override {
                    return reject_preparation(sp::Error{});
                }
                std::shared_ptr<sp::runtime::Client> endpoint_runtime() const override { return client; }
                std::shared_ptr<sp::runtime::Client> client;
            };
            sp::runtime::Options ep_opts;
            ep_opts.api_key = "fixture-key";
            ep_opts.default_timeout = std::chrono::seconds(5);
            ep_opts.retry_tokens = 0;
            ep_opts.retry_tokens_per_second = 0;
            auto ep_policy = test::endpoints::policy_at(http_server.origin(), {"https://api.openai.com"});
            auto ep_desc = test::descriptor("openai.chat", http_server.origin(), std::move(ep_policy));
            auto ep_client = std::make_shared<sp::runtime::Client>(std::move(ep_desc), std::move(ep_opts));
            auto ep_provider = std::make_shared<LocalEndpointProvider>(std::move(ep_client));

            struct EndpointGateNode final : public GraphNode {
                EndpointGateNode(std::string n, std::string m, std::shared_ptr<Provider> p)
                    : node_name(std::move(n)), ep_mode(std::move(m)), prov(std::move(p)) {}
                asio::awaitable<NodeOutput> run(NodeInput) override {
                    sp::embeddings::Request req;
                    req.model = "fixture-embed";
                    req.inputs.push_back({"durability-ep"});
                    if (ep_mode == "ep_sync_req") {
                        auto out = prov->complete_endpoint(std::move(req));
                        if (!std::holds_alternative<sp::embeddings::Result>(out)) {
                            throw std::runtime_error("endpoint sync request failed");
                        }
                    } else if (ep_mode == "ep_sync_prep") {
                        auto prep = prov->prepare_endpoint(std::move(req));
                        auto out = prov->complete_endpoint(std::move(prep));
                        if (!std::holds_alternative<sp::embeddings::Result>(out)) {
                            throw std::runtime_error("endpoint sync prepared failed");
                        }
                    } else if (ep_mode == "ep_async_req") {
                        auto out = co_await prov->complete_endpoint_async(std::move(req));
                        if (!std::holds_alternative<sp::embeddings::Result>(out)) {
                            throw std::runtime_error("endpoint async request failed");
                        }
                    } else {
                        auto prep = prov->prepare_endpoint(std::move(req));
                        auto out = co_await prov->complete_endpoint_async(std::move(prep));
                        if (!std::holds_alternative<sp::embeddings::Result>(out)) {
                            throw std::runtime_error("endpoint async prepared failed");
                        }
                    }
                    NodeOutput output;
                    ChannelWrite w{"log", json::array({ep_mode})};
                    output.writes.push_back(std::move(w));
                    co_return output;
                }
                std::string get_name() const override { return node_name; }
                std::string node_name;
                std::string ep_mode;
                std::shared_ptr<Provider> prov;
            };

            auto recorder = std::make_shared<EngineRecorder>();
            recorder->set_event_log(&events);
            GraphRegistry reg = make_durability_registry(recorder);
            reg.register_type(
                "durability.endpoint",
                [ep_provider](const std::string& n, const json& cfg, const NodeContext&) {
                    return std::make_unique<EndpointGateNode>(n, cfg.at("mode").get<std::string>(), ep_provider);
                },
                json{{"type", "object"}});

            SqliteCheckpointStore::Options opts;
            opts.durability = CheckpointDurability::AtBarriers;
            auto store = std::make_shared<SqliteCheckpointStore>(db_path.string(), opts);
            auto engine = build_durability_engine(
                make_three_step_effect_graph("durability.endpoint", json{{"mode", mode}}, "ep_gate"),
                store, reg);

            events.clear();
            sync_log.reset_counts();
            const auto res = drive_durability_to_completion(*engine, "t5-" + mode);

            ASSERT_FALSE(res.interrupted) << mode;
            EXPECT_EQ(http_server.calls.load(), 1U) << mode;
            const auto log = events.snapshot();
            EXPECT_GE(count_events_between(log, "node:prefix", "effect:endpoint_http", "sync:wal"), 1U)
                << mode;
            EXPECT_GE(count_events_between(log, "effect:endpoint_http", "node:suffix", "sync:wal"), 1U)
                << mode;
        }
    }
#endif
}

TEST(CheckpointDurabilityGateTest, T3_BrokeredToolAndManagedProviderTailLoss) {
    test_support::UniqueTempDir dir("cp_durability_u5_t3");
    SqliteCheckpointStore::Options opts;
    opts.durability = CheckpointDurability::AtBarriers;
    opts.commit_queue = SqliteCheckpointStore::CommitQueueOptions::off();

    // 1. Brokered tool execution with separate SQLiteToolEffectBroker journal:
    //    Tool executes ONCE in total across every WAL tail-loss cut point, and prefix/act never regress after gates.
    {
        const auto ref_cp = dir.path() / "ref_broker_cp.sqlite";
        const auto ref_journal = dir.path() / "ref_broker_journal.sqlite";
        const auto ref_fx = dir.path() / "ref_broker_fx.sqlite";

        auto make_broker_engine = [&](const std::shared_ptr<SqliteCheckpointStore>& cp_store,
                                      const std::shared_ptr<EffectSqliteTool>& tool,
                                      const std::shared_ptr<EngineRecorder>& recorder) {
            auto deps = std::make_shared<EffectNodeDeps>();
            deps->recorder = recorder;
            deps->tool = tool;
            const auto reg = make_effect_gate_registry(deps);
            return build_durability_engine(
                make_three_step_effect_graph("durability.effect", json{{"mode", "tool"}}, "broker_t3"),
                cp_store, reg);
        };

        RunMetadata ref_meta;
        ref_meta.owner_scope = "scope-t3-broker";
        ref_meta.run_id = "run-t3-broker-ref";

        std::uint64_t total_tx = 0;
        RunResult ref_result;
        {
            auto rec = std::make_shared<EngineRecorder>();
            auto tool = std::make_shared<EffectSqliteTool>(ref_fx.string());
            auto broker = std::make_shared<SQLiteToolEffectBroker>(
                ref_journal.string(),
                std::vector<SQLiteToolExecutableBinding>{{tool.get(), "durability-fx:v1"}});
            auto store = std::make_shared<SqliteCheckpointStore>(ref_cp.string(), opts);
            auto engine = make_broker_engine(store, tool, rec);
            RunConfig cfg;
            cfg.thread_id = "t3-broker-ref";
            RunResources res_cfg;
            res_cfg.tool_effect_broker = broker;
            res_cfg.tool_effect_grant = {"", "durability-op", "durability-grant", 1};
            ref_result = async::run_sync(engine->run_async(std::move(cfg), ref_meta, std::move(res_cfg)));
            ASSERT_FALSE(ref_result.interrupted);
            EXPECT_EQ(tool->calls(), 1U);
            EXPECT_EQ(tool->row_count(), 1U);
            total_tx = StoreTestAccess::committed_write_transactions(*store);
        }

        for (std::uint64_t k = 0; k <= total_tx; ++k) {
            SCOPED_TRACE("broker_cut_" + std::to_string(k));
            const auto cp_path = dir.path() / ("cut_b_cp_" + std::to_string(k) + ".sqlite");
            const auto journal_path = dir.path() / ("cut_b_j_" + std::to_string(k) + ".sqlite");
            const auto fx_path = dir.path() / ("cut_b_fx_" + std::to_string(k) + ".sqlite");
            const std::string tid = "t3-broker-" + std::to_string(k);
            RunMetadata cut_meta;
            cut_meta.owner_scope = "scope-t3-broker";
            cut_meta.run_id = "run-t3-broker-" + std::to_string(k);

            WalSyncLog sync_log;
            sync_log.target(cp_path);

            auto rec = std::make_shared<EngineRecorder>();
            auto tool = std::make_shared<EffectSqliteTool>(fx_path.string());
            auto broker = std::make_shared<SQLiteToolEffectBroker>(
                journal_path.string(),
                std::vector<SQLiteToolExecutableBinding>{{tool.get(), "durability-fx:v1"}});
            {
                auto store = std::make_shared<SqliteCheckpointStore>(cp_path.string(), opts);
                StoreTestAccess::stop_after_committed_transactions(*store, k);
                auto engine = make_broker_engine(store, tool, rec);
                RunConfig cfg;
                cfg.thread_id = tid;
                RunResources res_cfg;
                res_cfg.tool_effect_broker = broker;
                res_cfg.tool_effect_grant = {"", "durability-op", "durability-grant", 1};
                try {
                    (void)async::run_sync(engine->run_async(std::move(cfg), cut_meta, std::move(res_cfg)));
                } catch (const std::exception&) {
                }
                sync_log.enter_power_loss();
            }
            sync_log.lose_unsynced();
            const std::size_t tool_runs_before_resume = tool->calls();
            EXPECT_LE(tool_runs_before_resume, 1U);

            auto reopened_store = std::make_shared<SqliteCheckpointStore>(cp_path.string(), opts);
            const auto latest_surviving = reopened_store->load_latest(tid);
            if (tool_runs_before_resume == 1U) {
                // G2 synced prefix before tool ran, so step 0 (prefix) MUST NOT be lost!
                ASSERT_TRUE(latest_surviving.has_value());
            }
            rec->reset_counts();
            auto reopened_engine = make_broker_engine(reopened_store, tool, rec);
            RunResources resume_res;
            resume_res.tool_effect_broker = broker;
            resume_res.tool_effect_grant = {"", "durability-op", "durability-grant", 1};
            RunResult final_res;
            if (!latest_surviving.has_value()) {
                RunConfig cfg;
                cfg.thread_id = tid;
                final_res = async::run_sync(
                    reopened_engine->run_async(std::move(cfg), cut_meta, std::move(resume_res)));
            } else {
                RunConfig cfg;
                cfg.thread_id = tid;
                final_res = async::run_sync(reopened_engine->resume_from_async(
                    std::move(cfg), latest_surviving->id, {}, {}, cut_meta, std::move(resume_res)));
            }
            EXPECT_FALSE(final_res.interrupted);
            EXPECT_EQ(tool->calls(), 1U);
            EXPECT_EQ(tool->row_count(), 1U);
            EXPECT_EQ(final_res.output.at("channels").at("log").at("value"),
                      ref_result.output.at("channels").at("log").at("value"));
            if (tool_runs_before_resume == 1U) {
                EXPECT_EQ(rec->count_of("prefix"), 0U);
            }
        }
    }

    // 2. Managed-budget provider step followed by deferred suffix:
    //    (a) Mid-run WAL power-loss snapshot after act proves act + settled managed-budget journal survive,
    //    (b) Clean unwind releasing the lease after act allows reopen + resume_from without repeating provider.
    {
        const auto cp_path = dir.path() / "t3_managed_snap.sqlite";
        WalSyncLog sync_log;
        sync_log.target(cp_path);

        std::atomic<std::size_t> provider_calls{0};
        auto make_provider = [&] {
            return std::make_shared<test::LocalProvider>(
                [&provider_calls](ProviderRequest, const PreparedProviderRequest&,
                                  const test::LocalProvider::EventCallback&)
                    -> asio::awaitable<sp::runtime::Result> {
                    ++provider_calls;
                    co_return test::success("ok", test::usage(2, 1, 3));
                },
                "managed-t3-probe", test::bounded_client("managed-model", 8));
        };

        auto deps = std::make_shared<EffectNodeDeps>();
        deps->recorder = std::make_shared<EngineRecorder>();
        deps->provider = make_provider();
        const std::filesystem::path crash_at_suffix = dir.path() / "t3_managed_crash_suffix.sqlite";
        deps->recorder->set_on_invocation([&](int, const std::string& node_name) {
            if (node_name == "suffix") {
                sync_log.snapshot_after_crash(crash_at_suffix);
            }
        });
        auto archive = provision_managed_archive(dir.path() / "t3_mb_custody", "scope-t3-mb");
        const auto reg = make_effect_gate_registry(deps);
        const auto graph = make_three_step_effect_graph(
            "durability.effect", json{{"mode", "managed_provider"}}, "managed_t3");

        auto store = std::make_shared<SqliteCheckpointStore>(cp_path.string(), opts);
        auto engine = build_durability_engine(graph, store, reg, {}, std::nullopt, archive);
        RunConfig cfg;
        cfg.thread_id = "t3-managed-snap";
        cfg.model_token_budget = 30;
        RunMetadata meta;
        meta.owner_scope = "scope-t3-mb";
        meta.run_id = "run-t3-mb";
        const auto ref = engine->run(cfg, meta);
        ASSERT_FALSE(ref.interrupted);
        EXPECT_EQ(provider_calls.load(), 1U);
        deps->recorder->set_on_invocation({});

        // (a) Verify durable surviving bytes on the mid-run WAL power-loss snapshot.
        {
            auto snap_store = std::make_shared<SqliteCheckpointStore>(crash_at_suffix.string(), opts);
            const auto latest = snap_store->load_latest(cfg.thread_id);
            ASSERT_TRUE(latest.has_value());
            EXPECT_EQ(latest->current_node, "act");
            EXPECT_TRUE(snap_store->requires_managed_budget(cfg.thread_id));

            sqlite3* raw_db = nullptr;
            ASSERT_EQ(sqlite3_open_v2(crash_at_suffix.c_str(), &raw_db, SQLITE_OPEN_READONLY, nullptr),
                      SQLITE_OK);
            sqlite3_stmt* stmt = nullptr;
            const int prep_rc = sqlite3_prepare_v2(
                raw_db, "SELECT head_json FROM neograph_checkpoint_managed_budget_heads WHERE thread_id = ?1",
                -1, &stmt, nullptr);
            ASSERT_EQ(prep_rc, SQLITE_OK);
            sqlite3_bind_text(stmt, 1, cfg.thread_id.c_str(),
                              static_cast<int>(cfg.thread_id.size()), SQLITE_TRANSIENT);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
            const unsigned char* raw_text = sqlite3_column_text(stmt, 0);
            ASSERT_NE(raw_text, nullptr);
            const json head = json::parse(reinterpret_cast<const char*>(raw_text));
            sqlite3_finalize(stmt);
            sqlite3_close(raw_db);

            EXPECT_EQ(head.at("head_checkpoint_id"), json(latest->id));
            EXPECT_EQ(head.at("pending_count"), json(0));
            EXPECT_EQ(head.at("source_consumed"), json(false));
        }

        // (b) Fail cleanly on suffix before step 2 commits (B8 releases the lease to "available"),
        // apply lose_unsynced(), reopen with the same NativeArchive, and resume_from(act).
        {
            const auto resume_cp_path = dir.path() / "t3_managed_resume.sqlite";
            WalSyncLog resume_sync_log;
            resume_sync_log.target(resume_cp_path);

            provider_calls.store(0);
            auto resume_deps = std::make_shared<EffectNodeDeps>();
            resume_deps->recorder = std::make_shared<EngineRecorder>();
            resume_deps->provider = make_provider();
            std::atomic<bool> threw_suffix{false};
            resume_deps->recorder->set_on_invocation([&](int, const std::string& node_name) {
                if (node_name == "suffix" && !threw_suffix.exchange(true)) {
                    throw std::runtime_error("transient suffix fault");
                }
            });

            {
                auto first_store = std::make_shared<SqliteCheckpointStore>(resume_cp_path.string(), opts);
                auto first_engine = build_durability_engine(
                    graph, first_store, make_effect_gate_registry(resume_deps), {}, std::nullopt, archive);
                RunConfig rcfg;
                rcfg.thread_id = "t3-managed-resume";
                rcfg.model_token_budget = 30;
                RunMetadata rmeta;
                rmeta.owner_scope = "scope-t3-mb";
                rmeta.run_id = "run-t3-mb-resume-1";
                EXPECT_THROW((void)first_engine->run(rcfg, rmeta), std::runtime_error);
                resume_sync_log.enter_power_loss();
            }
            resume_sync_log.lose_unsynced();

            auto reopened_store = std::make_shared<SqliteCheckpointStore>(resume_cp_path.string(), opts);
            const auto latest = reopened_store->load_latest("t3-managed-resume");
            ASSERT_TRUE(latest.has_value());
            EXPECT_EQ(latest->current_node, "act");
            resume_deps->recorder->set_on_invocation({});
            resume_deps->provider = make_provider();
            auto reopened_engine = build_durability_engine(
                graph, reopened_store, make_effect_gate_registry(resume_deps), {}, std::nullopt, archive);
            RunConfig resume_cfg;
            resume_cfg.thread_id = "t3-managed-resume";
            resume_cfg.model_token_budget = 30;
            RunMetadata resume_meta;
            resume_meta.owner_scope = "scope-t3-mb";
            resume_meta.run_id = "run-t3-mb-resume-2";
            const auto resumed = reopened_engine->resume_from(resume_cfg, latest->id, {}, {}, resume_meta);
            EXPECT_FALSE(resumed.interrupted);
            EXPECT_EQ(provider_calls.load(), 1U);
            EXPECT_EQ(resumed.output.at("channels").at("log").at("value"),
                      ref.output.at("channels").at("log").at("value"));
        }
    }
}

TEST(CheckpointDurabilityStoreTest, BlockingPoolReleasesStoreReferenceBeforeCallerResumes) {
    test_support::UniqueTempDir dir("cp_durability_pool_release");
    const auto db_path = dir.path() / "pool_release.sqlite";
    auto store = std::make_shared<SqliteCheckpointStore>(db_path.string());
    const std::string thread_id = "pool-release-thread";

    Checkpoint cp;
    cp.thread_id = thread_id;
    cp.id = "cp-pool-1";
    cp.step = 0;
    cp.channel_values = json{{"channels", json::object()}, {"global_version", 1}};

    for (int i = 0; i < 16; ++i) {
        cp.id = "cp-pool-" + std::to_string(i);
        cp.step = i;
        static_cast<void>(async::run_sync(
            neograph::graph::detail::CheckpointDeltaAccess::save_with_delta_async(store, cp, nullptr)));
        EXPECT_EQ(store.use_count(), 1L);

        const auto loaded_delta = async::run_sync(
            neograph::graph::detail::CheckpointDeltaAccess::load_latest_with_token_async(store, thread_id));
        ASSERT_TRUE(loaded_delta.first.has_value());
        EXPECT_EQ(loaded_delta.first->id, cp.id);
        EXPECT_EQ(store.use_count(), 1L);

        const auto loaded_plain = async::run_sync(store->load_latest_async(thread_id));
        ASSERT_TRUE(loaded_plain.has_value());
        EXPECT_EQ(loaded_plain->id, cp.id);
        EXPECT_EQ(store.use_count(), 1L);
    }
}

TEST(CheckpointDurabilityStoreTest, DeferredAsyncOperationsOwnTemporaryReferenceArguments) {
    auto defer = [](auto&& factory) { return factory(); };
    auto exercise_store = [&](CheckpointStore& store, const CheckpointWriteFence& fence,
                              std::string prefix) {
        const std::string thread_id = prefix + "-thread";
        const auto cp0 = make_checkpoint(thread_id, 0, 10);
        const auto cp1 = make_checkpoint(thread_id, 1, 20, cp0.id);

        async::run_sync(defer([&] { return store.save_async(make_checkpoint(thread_id, 0, 10)); }));
        async::run_sync(defer([&] { return store.save_async(Checkpoint(cp0), CheckpointWriteFence{}); }));
        async::run_sync(defer([&] {
            auto copy = cp1;
            return store.save_async(copy, CheckpointWriteFence(fence));
        }));

        const auto latest = async::run_sync(
            defer([&] { return store.load_latest_async(std::string(prefix) + "-thread"); }));
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, cp1.id);

        const auto by_id = async::run_sync(
            defer([&] { return store.load_by_id_async(std::string(cp0.id) + ""); }));
        ASSERT_TRUE(by_id.has_value());
        EXPECT_EQ(by_id->id, cp0.id);

        const auto listed = async::run_sync(
            defer([&] { return store.list_async(std::string(prefix) + "-thread", 10); }));
        EXPECT_GE(listed.size(), 2U);

        async::run_sync(defer([&] {
            return store.put_writes_async(
                std::string(prefix) + "-thread", std::string(cp1.id) + "",
                make_pending_write("deferred-task-a", 1, 100));
        }));
        async::run_sync(defer([&] {
            return store.put_writes_async(
                std::string(prefix) + "-thread", std::string(cp1.id) + "",
                make_pending_write("deferred-task-b", 1, 200), CheckpointWriteFence(fence));
        }));

        const auto writes = async::run_sync(defer([&] {
            return store.get_writes_async(std::string(prefix) + "-thread", std::string(cp1.id) + "");
        }));
        ASSERT_EQ(writes.size(), 2U);

        async::run_sync(defer([&] {
            return store.clear_writes_async(
                std::string(prefix) + "-thread", std::string(cp1.id) + "",
                CheckpointWriteFence(fence));
        }));
        EXPECT_TRUE(async::run_sync(defer([&] {
            return store.get_writes_async(std::string(prefix) + "-thread", std::string(cp1.id) + "");
        })).empty());

        async::run_sync(defer([&] {
            return store.put_writes_async(
                std::string(prefix) + "-thread", std::string(cp1.id) + "",
                make_pending_write("deferred-task-c", 1, 300));
        }));
        async::run_sync(defer([&] {
            return store.clear_writes_async(
                std::string(prefix) + "-thread", std::string(cp1.id) + "");
        }));
        EXPECT_TRUE(async::run_sync(defer([&] {
            return store.get_writes_async(std::string(prefix) + "-thread", std::string(cp1.id) + "");
        })).empty());

        async::run_sync(defer([&] {
            return store.delete_thread_async(std::string(prefix) + "-thread",
                                             CheckpointWriteFence(fence));
        }));
        EXPECT_FALSE(async::run_sync(defer([&] {
            return store.load_latest_async(std::string(prefix) + "-thread");
        })).has_value());

        async::run_sync(defer([&] { return store.save_async(Checkpoint(cp0)); }));
        async::run_sync(defer([&] {
            return store.delete_thread_async(std::string(prefix) + "-thread");
        }));
        EXPECT_FALSE(async::run_sync(defer([&] {
            return store.load_latest_async(std::string(prefix) + "-thread");
        })).has_value());
    };

    InMemoryCheckpointStore in_memory;
    exercise_store(in_memory, CheckpointWriteFence{}, "inmem-def");

    for (const bool with_queue : {false, true}) {
        test_support::UniqueTempDir dir(with_queue ? "cp_deferred_q" : "cp_deferred_nq");
        SqliteCheckpointStore::Options opts;
        if (!with_queue) opts.commit_queue = SqliteCheckpointStore::CommitQueueOptions::off();
        auto raw_store = std::make_shared<SqliteCheckpointStore>((dir.path() / "deferred.sqlite").string(), opts);
        ASSERT_EQ(raw_store->raise_fence("owner", "run-deferred", 1U), 1U);
        const CheckpointWriteFence active_fence{"owner", "run-deferred", 1U};

        exercise_store(*raw_store, CheckpointWriteFence{}, with_queue ? "sq-q" : "sq-nq");

        FencedCheckpointStore fenced(raw_store, active_fence);
        exercise_store(fenced, active_fence, with_queue ? "sq-fenced-q" : "sq-fenced-nq");
    }
}

}  // namespace
