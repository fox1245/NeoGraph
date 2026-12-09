#include "fixtures/postgres_v3_mirror.h"
#include "memory_v3_codec.h"
#include "postgres_v3_error.h"
#include "postgres_v3_gc.h"
#include "postgres_v3_source.h"
#include "postgres_v3_writer.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"

#include <neograph/program/postgres_transition_store.h>

#include <gtest/gtest.h>
#include <postgres_v3_schema_generated.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace neograph::program::detail::postgres_v3 {
namespace {

class PostgresV3GcDbTest : public PostgresV3WriterDbTest {};

PostgreSQLProgramTransitionStore::Options pg_v2_options() {
    PostgreSQLProgramTransitionStore::Options options;
    options.write_format = schema::kV2WriteFormat;
    return options;
}

PostgreSQLProgramTransitionStore::Options pg_v3_options(bool use_pipeline = true) {
    PostgreSQLProgramTransitionStore::Options options;
    options.write_format = schema::kV3WriteFormat;
    options.use_pipeline = use_pipeline;
    return options;
}

std::int64_t query_i64(PGconn* conn, std::string_view sql) {
    const auto res = exec_pg(conn, sql);
    if (PQntuples(res.get()) != 1) {
        throw std::runtime_error("Expected scalar row from PostgreSQL query");
    }
    return std::stoll(std::string(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0))));
}

std::int64_t query_owner_ord(PGconn* conn, std::string_view owner_scope) {
    const std::string scope(owner_scope);
    const auto        res = exec_pg_params(
        conn, "SELECT ordinal FROM " + pg_table("owner") + " WHERE owner_scope = $1::text",
        std::array{detail::PgParam::text(scope)});
    if (PQntuples(res.get()) != 1) {
        throw std::runtime_error("Missing owner ordinal for " + scope);
    }
    return std::stoll(std::string(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0))));
}

std::int64_t query_run_ord(PGconn* conn, std::string_view owner_scope, std::string_view run_id) {
    const std::string owner_s = std::to_string(query_owner_ord(conn, owner_scope));
    const std::string run_s(run_id);
    const auto        res = exec_pg_params(
        conn,
        "SELECT ordinal FROM " + pg_table("run") + " WHERE owner_ordinal = $1::int8 AND run_id = $2::text",
        std::array{detail::PgParam::text(owner_s), detail::PgParam::text(run_s)});
    if (PQntuples(res.get()) != 1) {
        throw std::runtime_error("Missing run ordinal for " + run_s);
    }
    return std::stoll(std::string(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0))));
}

std::int64_t query_lineage_ord(PGconn* conn, std::string_view owner_scope, std::string_view lineage_id) {
    const std::string owner_s   = std::to_string(query_owner_ord(conn, owner_scope));
    const std::string lineage_s = std::string(lineage_id);
    const auto        res       = exec_pg_params(
        conn,
        "SELECT ordinal FROM " + pg_table("lineage") + " WHERE owner_ordinal = $1::int8 AND lineage_id = $2::text",
        std::array{detail::PgParam::text(owner_s), detail::PgParam::text(lineage_s)});
    if (PQntuples(res.get()) != 1) {
        throw std::runtime_error("Missing lineage ordinal for " + lineage_s);
    }
    return std::stoll(std::string(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0))));
}

std::int64_t query_count_for_subject(PGconn* conn, std::string_view table_name, std::string_view subject_col,
                                     std::int64_t owner_ord, std::int64_t subject_ord) {
    const std::string owner_s = std::to_string(owner_ord);
    const std::string subj_s  = std::to_string(subject_ord);
    const auto        res     = exec_pg_params(
        conn,
        "SELECT COUNT(*) FROM " + pg_table(table_name) + " WHERE owner_ordinal = $1::int8 AND " +
            std::string(subject_col) + " = $2::int8",
        std::array{detail::PgParam::text(owner_s), detail::PgParam::text(subj_s)});
    return std::stoll(std::string(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0))));
}

void attach_initial_lineage_with_depth(ProgramTransitionPublication& publication) {
    const auto& run        = publication.run_record;
    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto        generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms(), run.child_depth()});
    auto        lineage    = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(), run.journal_head(),
        publication.journal_record.remaining_budget, publication.journal_record.inflight_reservation, std::nullopt,
        run.created_at_ms(), run.updated_at_ms()});
    publication.run_generation = std::move(generation);
    publication.run_lineage    = std::move(lineage);
}

void attach_pending_replacement_checkpoint(ProgramTransitionPublication& pub,
                                           const json&                   handoff = json{{"step", 2}}) {
    const ProgramJavaScriptCommandJournalEntry ckpt_pending(ProgramJavaScriptCommandJournalEntryData{
        1, mv3::digest('2'), 1, JavaScriptCommand::checkpoint("replacement:checkpoint", handoff), mv3::digest('8'),
        std::nullopt, std::nullopt, std::nullopt});
    pub.commands.push_back(ckpt_pending);
}

void attach_completed_replacement_checkpoint(ProgramTransitionPublication& pub,
                                             const json&                   handoff = json{{"step", 2}}) {
    const ProgramJavaScriptCommandJournalEntry ckpt_done(ProgramJavaScriptCommandJournalEntryData{
        2, mv3::digest('2'), 1, JavaScriptCommand::checkpoint("replacement:checkpoint", handoff), mv3::digest('8'),
        json{{"status", "completed"},
             {"output", handoff},
             {"failure", nullptr},
             {"execution_trace", json::array()},
             {"usage",
              json{{"wall_time_ms", 0},
                   {"model_tokens", 0},
                   {"monetary_microunits", 0},
                   {"program_operations", 0},
                   {"core_steps", 0},
                   {"peak_concurrency", 0}}}},
        std::nullopt, std::nullopt});
    pub.commands.push_back(ckpt_done);
}

ProgramTransitionPublication make_successor_pub(const ProgramTransitionPublication& prev_pub,
                                                const ProgramRunGeneration&         prev_gen,
                                                const ProgramRunLineage&            previous,
                                                std::string                         new_run_id,
                                                std::int64_t                        time_ms,
                                                const json&                         handoff = json{{"step", 2}}) {
    const auto& src_run     = prev_pub.run_record;
    const auto  gen2_budget = program_replacement_remaining_budget(src_run, previous, time_ms);
    auto        successor   = mv3::first_pub(std::move(new_run_id), gen2_budget, time_ms);
    {
        ProgramRunRecordData d;
        d.owner_scope         = successor.run_record.owner_scope();
        d.run_id              = successor.run_record.run_id();
        d.logical_run_id      = src_run.logical_run_id();
        d.program_version_id  = successor.run_record.program_version_id();
        d.bundle_id           = successor.run_record.bundle_id();
        d.binding_fingerprint = successor.run_record.binding_fingerprint();
        d.invocation          = successor.run_record.invocation();
        d.invocation.input    = json{{"handoff", handoff}, {"previous_run_id", src_run.run_id()}};
        d.child_depth         = successor.run_record.child_depth();
        d.continuation        = successor.run_record.continuation();
        d.remaining_budget    = successor.run_record.remaining_budget();
        d.journal_head        = successor.run_record.journal_head();
        d.event_sequence      = successor.run_record.event_sequence();
        d.effect_sequence     = successor.run_record.effect_sequence();
        d.created_at_ms       = successor.run_record.created_at_ms();
        d.updated_at_ms       = successor.run_record.updated_at_ms();
        successor.run_record  = ProgramRunRecord::create(std::move(d));
    }
    const auto& tgt_run    = successor.run_record;
    const auto  lineage_id = previous.lineage_id();

    ProgramReplacementReceiptData receipt;
    receipt.owner_scope                  = mv3::kOwner;
    receipt.lineage_id                   = lineage_id;
    receipt.source_generation            = previous.active_generation();
    receipt.source_generation_id         = prev_gen.id();
    receipt.source_lineage_head_id       = previous.id();
    receipt.source_run_id                = src_run.run_id();
    receipt.source_run_record_id         = src_run.id();
    receipt.source_journal_head          = src_run.journal_head();
    receipt.source_program_version_id    = src_run.program_version_id();
    receipt.source_bundle_id             = src_run.bundle_id();
    const auto& ckpt_done                = prev_pub.commands.back();
    receipt.checkpoint_coordinate_id     = ckpt_done.coordinate_id();
    receipt.checkpoint_entry_id          = ckpt_done.id();
    receipt.handoff_value_identity       = program_replacement_handoff_identity(handoff);
    receipt.target_generation            = previous.active_generation() + 1;
    receipt.target_run_id                = tgt_run.run_id();
    receipt.target_program_version_id    = tgt_run.program_version_id();
    receipt.target_bundle_id             = tgt_run.bundle_id();
    receipt.target_input_identity        = program_replacement_input_identity(tgt_run.invocation().input);
    receipt.target_invocation_id         = tgt_run.invocation().canonical_identity();
    receipt.target_binding_fingerprint   = tgt_run.binding_fingerprint();
    receipt.target_initial_run_record_id = tgt_run.id();
    receipt.target_initial_journal_head  = successor.journal_record.id;

    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        mv3::kOwner, lineage_id, previous.active_generation() + 1, tgt_run.run_id(), tgt_run.program_version_id(),
        tgt_run.bundle_id(), tgt_run.id(), successor.journal_record.id, prev_gen.id(), tgt_run.created_at_ms(),
        tgt_run.child_depth(), ProgramReplacementReceipt(std::move(receipt))});
    successor.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        previous.owner_scope(), lineage_id, previous.root_run_id(), generation.generation(), generation.id(),
        tgt_run.id(), successor.journal_record.id, successor.journal_record.remaining_budget,
        successor.journal_record.inflight_reservation, previous.id(), previous.created_at_ms(),
        tgt_run.updated_at_ms(), previous.committed_descendant_budget()});
    successor.run_generation = std::move(generation);
    return successor;
}

ProgramTransitionPublication make_fork_pub_for(const PostgreSQLProgramTransitionStore& store,
                                               std::string_view                        owner_scope,
                                               const ProgramTransitionPublication&     src_interrupted,
                                               const std::string&                      fork_run_id,
                                               const RunBudget&                        fork_budget,
                                               std::int64_t                            ts) {
    const auto src_head   = *store.load_lineage_sync(owner_scope, src_interrupted.run_lineage->lineage_id());
    const json resume_val = json{{"result", "recorded"}};
    const auto consumed   = src_interrupted.run_record.pending_effect()->submit("effect-call", "effect-one", resume_val, ts);
    EXPECT_EQ(consumed.disposition, ProgramPendingDisposition::Applied);
    const std::string ckpt_id = src_interrupted.run_record.exact_checkpoint()
                                    ? src_interrupted.run_record.exact_checkpoint()->checkpoint_id
                                    : std::string("checkpoint-1");
    const auto fork_receipt = ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                                                           std::string(owner_scope), src_interrupted.run_record.run_id(),
                                                           src_interrupted.run_record.program_version_id(), ckpt_id,
                                                           src_interrupted.run_record.program_version_id(),
                                                           ForkCompatibilityStatus::Compatible, {}})
                                  .with_initial_resume_binding("effect-call", resume_val);
    auto fork_pub = mv3::with_run_data(mv3::first_pub(fork_run_id, fork_budget, ts), [&](ProgramRunRecordData& d) {
        d.owner_scope                    = std::string(owner_scope);
        d.invocation.owner_scope         = std::string(owner_scope);
        d.pending_effect                 = consumed.value;
        d.fork_receipt                   = fork_receipt;
        d.fork_source_run_id             = src_interrupted.run_record.run_id();
        d.fork_source_program_version_id = src_interrupted.run_record.program_version_id();
        d.fork_source_checkpoint_id      = ckpt_id;
    });
    mv3::attach_initial_lineage(fork_pub);
    fork_pub.migration_plan = MigrationPlan::create(MigrationPlanData{
        mv3::digest('1'), mv3::digest('1'), std::string(owner_scope), MigrationCompatibility::ForkCompatible, {}, {}, {}});
    RunBudget rem = src_head.remaining_budget();
    rem.wall_time_ms -= fork_pub.journal_record.remaining_budget.wall_time_ms;
    rem.model_tokens -= fork_pub.journal_record.remaining_budget.model_tokens;
    rem.monetary_microunits -= fork_pub.journal_record.remaining_budget.monetary_microunits;
    rem.max_program_operations -= fork_pub.journal_record.remaining_budget.max_program_operations;
    rem.max_core_steps -= fork_pub.journal_record.remaining_budget.max_core_steps;
    rem.max_dynamic_compiles -= fork_pub.journal_record.remaining_budget.max_dynamic_compiles;
    rem.max_child_depth -= fork_pub.journal_record.remaining_budget.max_child_depth;
    rem.max_total_children -= fork_pub.journal_record.remaining_budget.max_total_children;
    fork_pub.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        src_head.owner_scope(), src_head.lineage_id(), src_head.root_run_id(), src_head.active_generation(),
        src_head.active_generation_id(), src_head.active_run_record_id(), src_head.active_journal_head(), rem,
        src_head.inflight_reservation(), src_head.id(), src_head.created_at_ms(), ts,
        src_head.committed_descendant_budget()});
    return fork_pub;
}

ProgramTransitionPublication with_owner(std::string_view owner_scope, ProgramTransitionPublication pub) {
    auto data = mv3::copy_run_record_data(pub.run_record);
    data.owner_scope            = std::string(owner_scope);
    data.invocation.owner_scope = std::string(owner_scope);
    pub.run_record              = ProgramRunRecord::create(std::move(data));
    if (pub.run_generation) {
        const auto& g = *pub.run_generation;
        pub.run_generation = ProgramRunGeneration::create(ProgramRunGenerationData{
            std::string(owner_scope), g.lineage_id(), g.generation(), g.run_id(), g.program_version_id(),
            g.bundle_id(), g.initial_run_record_id(), g.initial_journal_head(), g.predecessor_generation_id(),
            g.created_at_ms(), g.child_depth(), g.replacement_receipt(), g.graph_migration_receipt(),
            g.runtime_state_transfer_receipt()});
    }
    if (pub.run_lineage) {
        const auto& l = *pub.run_lineage;
        pub.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            std::string(owner_scope), l.lineage_id(), l.root_run_id(), l.active_generation(),
            l.active_generation_id(), l.active_run_record_id(), l.active_journal_head(), l.remaining_budget(),
            l.inflight_reservation(), l.predecessor_head_id(), l.created_at_ms(), l.updated_at_ms(),
            l.committed_descendant_budget()});
    }
    return pub;
}

// Scenario 1: Frame-whole closure (k=2), generation_index protection, peer preservation, and full sweep.
TEST_F(PostgresV3GcDbTest, FrameWholeClosureGenerationProtectionAndFullSweep) {
    mv3::ScopedSimulatedClock clock;
    PostgreSQLProgramTransitionStore store(url_, pg_v3_options());
    PostgresStoreTestAccess::reconfigure_v3_codec(store, mv3::config_with_k(2));

    auto lin1_p1 = mv3::first_pub("pg-lin-1", mv3::solo_budget(), 10);
    attach_pending_replacement_checkpoint(lin1_p1);
    mv3::attach_initial_lineage(lin1_p1);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, lin1_p1), ProgramTransitionPublishResult::Published);

    auto lin1_p2 = mv3::next_pub(lin1_p1, 20);
    attach_completed_replacement_checkpoint(lin1_p2);
    mv3::attach_same_generation_lineage(lin1_p2, *lin1_p1.run_lineage);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, lin1_p1.journal_record.id, 1, lin1_p2),
              ProgramTransitionPublishResult::Published);

    const std::string lineage_id = lin1_p1.run_lineage->lineage_id();
    const auto        succ = make_successor_pub(lin1_p2, *lin1_p1.run_generation, *lin1_p2.run_lineage, "pg-lin-2", 30);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, succ), ProgramTransitionPublishResult::Published);

    const auto solo1 = mv3::first_pub("pg-solo", mv3::solo_budget(), 40);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, solo1), ProgramTransitionPublishResult::Published);
    const auto solo2 = mv3::next_pub(solo1, 50);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, solo1.journal_record.id, 1, solo2),
              ProgramTransitionPublishResult::Published);

    const std::int64_t owner_ord = query_owner_ord(conn(), mv3::kOwner);
    const std::int64_t lin1_ord  = query_run_ord(conn(), mv3::kOwner, "pg-lin-1");
    const std::int64_t solo_ord  = query_run_ord(conn(), mv3::kOwner, "pg-solo");

    const auto gc1 = store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"pg-lin-1", "pg-solo"}});
    EXPECT_EQ(gc1.status, ProgramTransitionGcStatus::Collected);
    EXPECT_EQ(gc1.deleted_run_segments, 2U);
    EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, solo_ord), 0);
    EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, lin1_ord), 2);
    EXPECT_TRUE(store.load_generation_initial_publication_sync(mv3::kOwner, lineage_id, 1).has_value());
    EXPECT_NO_THROW(store.verify_stored_history_sync(mv3::kOwner, "pg-lin-2"));

    const auto gc2 =
        store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"pg-lin-2"}, .retire_lineage_ids = {lineage_id}});
    EXPECT_EQ(gc2.status, ProgramTransitionGcStatus::Collected);
    EXPECT_EQ(gc2.deleted_run_segments, 3U);
    EXPECT_EQ(gc2.deleted_lineage_segments, 3U);
    EXPECT_GT(gc2.deleted_edges, 0U);
    EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("run_segment")), 0);
    EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("lineage_segment")), 0);
    EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("segment_edge")), 0);
}

// Scenario 2: Cross-tx edges protect targets; direct PostgresStage FKs and concurrent GC race yield TargetCollected.
TEST_F(PostgresV3GcDbTest, CrossTxEdgesProtectTargetsAndConcurrentGcCausesCollected) {
    mv3::ScopedSimulatedClock clock;

    // 2A. Direct PostgresStage FK refusals on collected Run and Lineage segment edges produce TargetCollected.
    {
        PostgreSQLProgramTransitionStore s_seed(url_, pg_v3_options());
        auto                             target_pub = mv3::first_pub("target-gone", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(target_pub);
        const std::string target_lin_id = target_pub.run_lineage->lineage_id();
        ASSERT_EQ(s_seed.compare_publish_sync(mv3::kOwner, {}, 1, target_pub), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(s_seed.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("caller-live", mv3::solo_budget(), 20)),
                  ProgramTransitionPublishResult::Published);

        const std::uint64_t owner_ord      = static_cast<std::uint64_t>(query_owner_ord(conn(), mv3::kOwner));
        const std::uint64_t target_ord     = static_cast<std::uint64_t>(query_run_ord(conn(), mv3::kOwner, "target-gone"));
        const std::uint64_t target_lin_ord = static_cast<std::uint64_t>(query_lineage_ord(conn(), mv3::kOwner, target_lin_id));
        const std::uint64_t caller_ord     = static_cast<std::uint64_t>(query_run_ord(conn(), mv3::kOwner, "caller-live"));

        const auto gc = s_seed.collect_garbage_sync(
            mv3::kOwner, {.retire_run_ids = {"target-gone"}, .retire_lineage_ids = {target_lin_id}});
        ASSERT_EQ(gc.status, ProgramTransitionGcStatus::Collected);

        PgConnPtr       raw_stage_conn = connect_pg(url_.c_str());
        PostgresV3Codec stage_codec(raw_stage_conn.get(), mv3::config_with_k(1), true);

        {
            PostgresStage stage(raw_stage_conn.get(), stage_codec);
            EXPECT_EQ(stage.owner_ordinal(mv3::kOwner), owner_ord);
            EXPECT_EQ(stage.run_ordinal(owner_ord, "caller-live"), caller_ord);
            EXPECT_EQ(stage.run_ordinal(owner_ord, "target-gone"), target_ord);
            stage.add_segment_edge(mv3::SegmentEdge{
                owner_ord, rv3::SegmentKey{rv3::StreamKind::Run, caller_ord, 1},
                rv3::SegmentKey{rv3::StreamKind::Run, target_ord, 1}, mv3::EdgeKind::CrossTxRef});
            const auto commit_res = commit_postgres_stage(stage, {});
            EXPECT_FALSE(commit_res.ok());
            EXPECT_EQ(commit_res.verdict.kind, mv3::VerdictKind::TargetCollected);
            EXPECT_EQ(commit_res.verdict.segment, (rv3::SegmentKey{rv3::StreamKind::Run, target_ord, 1}));
        }

        {
            PostgresStage stage(raw_stage_conn.get(), stage_codec);
            EXPECT_EQ(stage.owner_ordinal(mv3::kOwner), owner_ord);
            EXPECT_EQ(stage.run_ordinal(owner_ord, "caller-live"), caller_ord);
            EXPECT_EQ(stage.lineage_ordinal(owner_ord, target_lin_id), target_lin_ord);
            stage.add_segment_edge(mv3::SegmentEdge{
                owner_ord, rv3::SegmentKey{rv3::StreamKind::Run, caller_ord, 1},
                rv3::SegmentKey{rv3::StreamKind::Lineage, target_lin_ord, 1}, mv3::EdgeKind::CrossTxRef});
            const auto commit_res = commit_postgres_stage(stage, {});
            EXPECT_FALSE(commit_res.ok());
            EXPECT_EQ(commit_res.verdict.kind, mv3::VerdictKind::TargetCollected);
            EXPECT_EQ(commit_res.verdict.segment, (rv3::SegmentKey{rv3::StreamKind::Lineage, target_lin_ord, 1}));
        }
    }

    reset_all_program_tables(conn());

    // 2B. Concurrent GC during writer commit collects fork source -> writer returns Collected cleanly.
    PostgreSQLProgramTransitionStore s1(url_, pg_v3_options());
    PostgreSQLProgramTransitionStore s2(url_, pg_v3_options());

    auto src_start = mv3::first_pub("pg-src-parent", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(src_start);
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, src_start), ProgramTransitionPublishResult::Published);
    auto src_pub = mv3::interrupted_effect_pub(src_start, 15);
    mv3::attach_same_generation_lineage(src_pub, *src_start.run_lineage);
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, src_start.journal_record.id, 1, src_pub),
              ProgramTransitionPublishResult::Published);

    {
        const auto        fork_pub  = make_fork_pub_for(s1, mv3::kOwner, src_pub, "pg-fork-raced", mv3::solo_budget(), 20);
        const std::string src_lin   = src_pub.run_lineage->lineage_id();
        auto              race_hooks = std::make_shared<detail::PublicationTestHooks>();
        // Writer skips owner advisory lock so s2's Tx 1 exclusive owner xact lock does not wait inside before_commit.
        race_hooks->skip_owner_lock = true;
        race_hooks->before_commit   = [&] {
            const auto gc =
                s2.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"pg-src-parent"}, .retire_lineage_ids = {src_lin}});
            ASSERT_EQ(gc.status, ProgramTransitionGcStatus::Collected);
        };
        s1.set_publication_test_hooks(race_hooks);
        EXPECT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, fork_pub), ProgramTransitionPublishResult::Collected);
        s1.set_publication_test_hooks(nullptr);
        EXPECT_FALSE(s2.load_sync(mv3::kOwner, "pg-fork-raced").has_value());
    }

    // 2C. Persisted CrossTxRef child relation protects retired source run until relation + child retire.
    auto src2 = mv3::first_pub("pg-src-alive", mv3::parent_budget(), 30);
    mv3::attach_initial_lineage(src2);
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, src2), ProgramTransitionPublishResult::Published);
    const std::string src2_lin = src2.run_lineage->lineage_id();

    ASSERT_EQ(s1.insert_child_relation_sync(
                    mv3::kOwner, "pg-src-alive", 1,
                    mv3::child_record("pg-child-standalone", mv3::leaf_grant(), "pg-src-alive", 1,
                                      ProgramChildState::Publishing))
                  .status,
              ProgramChildRelationStatus::Applied);
    auto child_pub = mv3::first_pub("pg-child-live", mv3::leaf_grant(), 40, "pg-src-alive", 1);
    attach_initial_lineage_with_depth(child_pub);
    child_pub.child_relations = ProgramChildRelationPart{};
    child_pub.child_relations->spawn = ProgramChildRelationSpawn{
        "pg-src-alive", 1,
        mv3::child_record("pg-child-live", mv3::leaf_grant(), "pg-src-alive", 1, ProgramChildState::Dispatched)};
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, child_pub), ProgramTransitionPublishResult::Published);

    EXPECT_GT(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("segment_edge") + " WHERE edge_kind = 3"), 0);
    const std::int64_t owner_ord = query_owner_ord(conn(), mv3::kOwner);
    const std::int64_t src2_ord  = query_run_ord(conn(), mv3::kOwner, "pg-src-alive");

    const auto protected_gc =
        s1.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"pg-src-alive"}, .retire_lineage_ids = {src2_lin}});
    EXPECT_EQ(protected_gc.status, ProgramTransitionGcStatus::NothingToCollect);
    EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, src2_ord), 1);

    const auto full_gc = s1.collect_garbage_sync(
        mv3::kOwner,
        {.retire_run_ids = {"pg-child-live"},
         .retire_lineage_ids = {child_pub.run_lineage->lineage_id()},
         .retire_relation_parent_run_ids = {"pg-src-alive"}});
    EXPECT_EQ(full_gc.status, ProgramTransitionGcStatus::Collected);
    EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("run_segment")), 0);
    EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("relation_segment")), 0);
    EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("lineage_segment")), 0);
}

// Scenario 3: Mark-to-sweep concurrent re-reference, force_stale_epoch_on_sweep, and live epoch overtake.
TEST_F(PostgresV3GcDbTest, MarkToSweepReReferenceAndStaleEpochConflict) {
    mv3::ScopedSimulatedClock        clock;
    PostgreSQLProgramTransitionStore s1(url_, pg_v3_options());
    PostgreSQLProgramTransitionStore s2(url_, pg_v3_options());

    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("pg-live", mv3::solo_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("pg-cand", mv3::solo_budget(), 20)),
              ProgramTransitionPublishResult::Published);

    const std::int64_t owner_ord = query_owner_ord(conn(), mv3::kOwner);
    const std::int64_t live_ord  = query_run_ord(conn(), mv3::kOwner, "pg-live");
    const std::int64_t cand_ord  = query_run_ord(conn(), mv3::kOwner, "pg-cand");

    // 3A. Another connection inserts a segment_edge targeting the retired candidate during mark->sweep.
    {
        PgConnPtr         other = connect_pg(url_.c_str());
        PostgresV3GcHooks hooks;
        hooks.after_mark_before_sweep = [&](std::uint64_t) {
            const std::string o = std::to_string(owner_ord);
            const std::string l = std::to_string(live_ord);
            const std::string c = std::to_string(cand_ord);
            (void)exec_pg_params(
                other.get(),
                "INSERT INTO " + pg_table("segment_edge") +
                    "(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, "
                    "dst_stream_kind, dst_subject_ordinal, dst_sequence, edge_kind, "
                    "dst_run_ordinal, dst_run_sequence, dst_relation_parent_ordinal, dst_relation_sequence, "
                    "dst_lineage_ordinal, dst_lineage_sequence) "
                    "VALUES($1::int8, 1, $2::int8, 1, 1, $3::int8, 1, 3, $3::int8, 1, NULL, NULL, NULL, NULL)",
                std::array{detail::PgParam::text(o), detail::PgParam::text(l), detail::PgParam::text(c)});
        };
        const auto res = PostgresStoreTestAccess::collect_garbage_with_hooks(
            s1, mv3::kOwner, {.retire_run_ids = {"pg-cand"}}, hooks);
        EXPECT_EQ(res.status, ProgramTransitionGcStatus::RetryableConflict);
        EXPECT_EQ(res.mark_to_sweep_conflicts, 1U);
        EXPECT_EQ(res.deleted_run_segments, 0U);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, cand_ord), 1);
    }

    // 3B. force_stale_epoch_on_sweep aborts cleanly before deletion; unhooked GC subsequently sweeps it.
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("pg-drop", mv3::solo_budget(), 30)),
              ProgramTransitionPublishResult::Published);
    const std::int64_t drop_ord = query_run_ord(conn(), mv3::kOwner, "pg-drop");
    {
        PostgresV3GcHooks hooks;
        hooks.force_stale_epoch_on_sweep = true;
        const auto res                   = PostgresStoreTestAccess::collect_garbage_with_hooks(
            s1, mv3::kOwner, {.retire_run_ids = {"pg-drop"}}, hooks);
        EXPECT_EQ(res.status, ProgramTransitionGcStatus::RetryableConflict);
        EXPECT_EQ(res.deleted_run_segments, 0U);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, drop_ord), 1);
    }
    const auto clean = s1.collect_garbage_sync(mv3::kOwner);
    EXPECT_EQ(clean.status, ProgramTransitionGcStatus::Collected);
    EXPECT_EQ(clean.deleted_run_segments, 1U);
    EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, drop_ord), 0);

    // 3C. Concurrent GC in after_mark_before_sweep bumps gc_epoch -> outer GC sees RetryableConflict.
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("pg-drop-2", mv3::solo_budget(), 40)),
              ProgramTransitionPublishResult::Published);
    const std::int64_t drop2_ord = query_run_ord(conn(), mv3::kOwner, "pg-drop-2");
    {
        PostgresV3GcHooks hooks;
        hooks.after_mark_before_sweep = [&](std::uint64_t) {
            const auto inner = s2.collect_garbage_sync(mv3::kOwner);
            EXPECT_EQ(inner.status, ProgramTransitionGcStatus::Collected);
            EXPECT_EQ(inner.deleted_run_segments, 1U);
        };
        const auto res = PostgresStoreTestAccess::collect_garbage_with_hooks(
            s1, mv3::kOwner, {.retire_run_ids = {"pg-drop-2"}}, hooks);
        EXPECT_EQ(res.status, ProgramTransitionGcStatus::RetryableConflict);
        EXPECT_EQ(res.deleted_run_segments, 0U);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, drop2_ord), 0);
    }
    EXPECT_EQ(s1.collect_garbage_sync(mv3::kOwner).status, ProgramTransitionGcStatus::NothingToCollect);
}

// Scenario 4: Quarantined segments preserve their closure while unrelated retired runs sweep.
TEST_F(PostgresV3GcDbTest, QuarantinedSegmentsPreservedWhileUnrelatedRetiredSwept) {
    mv3::ScopedSimulatedClock        clock;
    PostgreSQLProgramTransitionStore store(url_, pg_v3_options());

    const auto q_pub = mv3::first_pub("r-quarantine", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, q_pub), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("r-unrelated", mv3::solo_budget(), 20)),
              ProgramTransitionPublishResult::Published);

    const std::int64_t owner_ord = query_owner_ord(conn(), mv3::kOwner);
    const std::int64_t q_ord     = query_run_ord(conn(), mv3::kOwner, "r-quarantine");
    const std::int64_t u_ord     = query_run_ord(conn(), mv3::kOwner, "r-unrelated");

    // Duplicate sequence 1 as an orphaned sequence 2 unreferenced by run_ref.
    {
        const std::string owner_s = std::to_string(owner_ord);
        const std::string q_s     = std::to_string(q_ord);
        (void)exec_pg_params(
            conn(),
            "INSERT INTO " + pg_table("run_segment") +
                "(owner_ordinal, run_ordinal, sequence, header, body, peers) "
                "SELECT owner_ordinal, run_ordinal, 2, header, body, NULL FROM " +
                pg_table("run_segment") +
                " WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8 AND sequence = 1",
            std::array{detail::PgParam::text(owner_s), detail::PgParam::text(q_s)});
    }

    PostgresV3GcHooks hooks;
    hooks.quarantined_segments.insert(
        rv3::SegmentKey{rv3::StreamKind::Run, static_cast<std::uint64_t>(q_ord), 2});
    const auto gc1 = PostgresStoreTestAccess::collect_garbage_with_hooks(
        store, mv3::kOwner, {.retire_run_ids = {"r-unrelated"}}, hooks);
    EXPECT_EQ(gc1.status, ProgramTransitionGcStatus::Collected);
    EXPECT_EQ(gc1.deleted_run_segments, 1U);
    EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, u_ord), 0);
    EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, q_ord), 2);

    const auto gc2 = store.collect_garbage_sync(mv3::kOwner);
    EXPECT_EQ(gc2.status, ProgramTransitionGcStatus::Collected);
    EXPECT_EQ(gc2.deleted_run_segments, 1U);
    EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, q_ord), 1);

    const auto loaded = store.load_sync(mv3::kOwner, "r-quarantine");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->journal_head(), q_pub.journal_record.id);
}

// Scenario 5: All live-v2 exclusion gates block GC without mutation.
TEST_F(PostgresV3GcDbTest, LiveV2WriterGatesBlockGcInTx1AndTx3) {
    mv3::ScopedSimulatedClock clock;

    // 5A. Store opened in write_format = 2 refuses GC.
    {
        PostgreSQLProgramTransitionStore v2_store(url_, pg_v2_options());
        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("legacy-run", mv3::solo_budget(), 5)),
                  ProgramTransitionPublishResult::Published);
        const auto res = v2_store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"legacy-run"}});
        EXPECT_EQ(res.status, ProgramTransitionGcStatus::BlockedByLegacyWriter);
    }

    // 5B. Legacy v2 row alongside v3 writes blocks GC until legacy rows are cleared.
    {
        PostgreSQLProgramTransitionStore v3_store(url_, pg_v3_options());
        ASSERT_EQ(v3_store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("v3-guard", mv3::solo_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(v3_store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"v3-guard"}}).status,
                  ProgramTransitionGcStatus::BlockedByLegacyWriter);

        (void)exec_pg(conn(), "SELECT set_config('neograph.writer_generation', '1', false);");
        (void)exec_pg(conn(), "DELETE FROM neograph_program_transition_run_heads_v2;");
    }

    reset_all_program_tables(conn());

    PostgreSQLProgramTransitionStore store(url_, pg_v3_options());
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("r-guard", mv3::solo_budget(), 10)),
              ProgramTransitionPublishResult::Published);

    // 5C. store_header.write_format = 2 blocks GC.
    (void)exec_pg(conn(), "UPDATE " + pg_table("store_header") + " SET write_format = 2 WHERE id = 1");
    EXPECT_EQ(store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"r-guard"}}).status,
              ProgramTransitionGcStatus::BlockedByLegacyWriter);
    (void)exec_pg(conn(), "UPDATE " + pg_table("store_header") + " SET write_format = 3 WHERE id = 1");

    // 5D. Unpromoted from_v2 = 1 stream blocks GC.
    (void)exec_pg(conn(), "UPDATE " + pg_table("run_ref") + " SET from_v2 = 1");
    EXPECT_EQ(store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"r-guard"}}).status,
              ProgramTransitionGcStatus::BlockedByLegacyWriter);
    (void)exec_pg(conn(), "UPDATE " + pg_table("run_ref") + " SET from_v2 = 0");

    // 5E. live_v2_writer_check hook in Tx 1 and Tx 3 blocks cleanly without deleting segments or refs.
    {
        PostgresV3GcHooks tx1_hook;
        tx1_hook.live_v2_writer_check = [](PGconn*) { return true; };
        const auto res = PostgresStoreTestAccess::collect_garbage_with_hooks(
            store, mv3::kOwner, {.retire_run_ids = {"r-guard"}}, tx1_hook);
        EXPECT_EQ(res.status, ProgramTransitionGcStatus::BlockedByLegacyWriter);
        EXPECT_EQ(res.deleted_run_segments, 0U);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("run_ref")), 1);
    }
    {
        std::atomic<int>  checks{0};
        PostgresV3GcHooks tx3_hook;
        tx3_hook.live_v2_writer_check = [&](PGconn*) { return checks.fetch_add(1) >= 1; };
        const auto res                = PostgresStoreTestAccess::collect_garbage_with_hooks(store, mv3::kOwner, {}, tx3_hook);
        EXPECT_EQ(res.status, ProgramTransitionGcStatus::BlockedByLegacyWriter);
        EXPECT_GE(checks.load(), 2);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("run_segment")), 1);
    }
}

// Scenario 6: edges_checked=0 / missing gc_state gate, pipelined + non-pipelined backfill, and fail-closed corruption.
TEST_F(PostgresV3GcDbTest, UncheckedEdgesAndMissingGcStateGateBackfillAndCorruptFailClosed) {
    mv3::ScopedSimulatedClock clock;

    for (const bool use_pipeline : {true, false}) {
        reset_all_program_tables(conn());
        PostgreSQLProgramTransitionStore store(url_, pg_v3_options(use_pipeline));
        PostgresStoreTestAccess::reconfigure_v3_codec(store, mv3::config_with_k(2));

        auto src_1 = mv3::first_pub("bf-src", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(src_1);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, src_1), ProgramTransitionPublishResult::Published);
        auto src_2 = mv3::interrupted_effect_pub(src_1, 15);
        mv3::attach_same_generation_lineage(src_2, *src_1.run_lineage);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, src_1.journal_record.id, 1, src_2),
                  ProgramTransitionPublishResult::Published);

        auto fork_pub = make_fork_pub_for(store, mv3::kOwner, src_2, "bf-fork", mv3::solo_budget(), 25);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, fork_pub), ProgramTransitionPublishResult::Published);

        auto replay_src = mv3::first_pub("bf-replay-src", mv3::solo_budget(), 26);
        mv3::attach_initial_lineage(replay_src);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, replay_src), ProgramTransitionPublishResult::Published);
        auto replay_src_done = mv3::terminal_pub(replay_src, 27);
        {
            ProgramResultData res_data;
            res_data.status                    = ProgramTerminalStatus::Completed;
            res_data.run_id                    = "bf-replay-src";
            res_data.program_version_id        = mv3::digest('1');
            res_data.bundle_id                 = mv3::digest('2');
            res_data.attempt                   = 1;
            res_data.output                    = {{"ok", true}};
            res_data.remaining_budget          = mv3::solo_budget();
            res_data.checkpoint                = mv3::checkpoint_of("bf-replay-src");
            res_data.provider_budget_authority = neograph::UsageAccumulator::AuthoritySnapshot{};
            auto run_data                      = mv3::copy_run_record_data(replay_src_done.run_record);
            run_data.terminal_result           = ProgramResult::create(std::move(res_data));
            replay_src_done.run_record         = ProgramRunRecord::create(std::move(run_data));
        }
        mv3::attach_same_generation_lineage(replay_src_done, *replay_src.run_lineage);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, replay_src.journal_record.id, 1, replay_src_done),
                  ProgramTransitionPublishResult::Published);
        const auto replay_src_lin = *store.load_lineage_sync(mv3::kOwner, replay_src_done.run_lineage->lineage_id());
        auto       replay_pub     = mv3::with_run_data(mv3::first_pub("bf-replay", mv3::solo_budget(), 28),
                                                       [](ProgramRunRecordData& d) { d.recorded_binding_set_fingerprint = mv3::digest('4'); });
        mv3::attach_initial_lineage(replay_pub);
        replay_pub.recorded_replay_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            replay_src_lin.owner_scope(), replay_src_lin.lineage_id(), replay_src_lin.root_run_id(),
            replay_src_lin.active_generation(), replay_src_lin.active_generation_id(),
            replay_src_lin.active_run_record_id(), replay_src_lin.active_journal_head(), RunBudget{},
            replay_src_lin.inflight_reservation(), replay_src_lin.id(), replay_src_lin.created_at_ms(), 28,
            replay_src_lin.committed_descendant_budget()});
        replay_pub.recorded_replay_source =
            ProgramRecordedReplaySource{replay_src_done.run_record.run_id(), replay_src_done.run_record.id(),
                                        replay_src_done.run_record.journal_head(), replay_src_lin.id()};
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, replay_pub), ProgramTransitionPublishResult::Published);

        auto parent_pub = mv3::first_pub("bf-parent", mv3::parent_budget(), 30);
        mv3::attach_initial_lineage(parent_pub);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, parent_pub), ProgramTransitionPublishResult::Published);
        auto child_pub = mv3::first_pub("bf-child", mv3::leaf_grant(), 32, "bf-parent", 1);
        attach_initial_lineage_with_depth(child_pub);
        child_pub.child_relations = ProgramChildRelationPart{};
        child_pub.child_relations->spawn = ProgramChildRelationSpawn{
            "bf-parent", 1,
            mv3::child_record("bf-child", mv3::leaf_grant(), "bf-parent", 1, ProgramChildState::Dispatched)};
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, child_pub), ProgramTransitionPublishResult::Published);

        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("bf-drop", mv3::solo_budget(), 35)),
                  ProgramTransitionPublishResult::Published);

        (void)exec_pg(conn(), "DELETE FROM " + pg_table("segment_edge"));
        (void)exec_pg(conn(), "UPDATE " + pg_table("gc_state") + " SET edges_checked = 0");

        const auto blocked = store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"bf-drop"}});
        EXPECT_EQ(blocked.status, ProgramTransitionGcStatus::BlockedByUncheckedEdges);
        EXPECT_EQ(blocked.deleted_run_segments, 0U);

        // Missing gc_state row also blocks without backfill and is recreated cleanly when backfill_missing_edges=true.
        (void)exec_pg(conn(), "DELETE FROM " + pg_table("gc_state"));
        const auto blocked_missing = store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"bf-drop"}});
        EXPECT_EQ(blocked_missing.status, ProgramTransitionGcStatus::BlockedByUncheckedEdges);

        ProgramTransitionGcOptions bf_opts;
        bf_opts.retire_run_ids         = {"bf-src", "bf-replay-src", "bf-child", "bf-drop"};
        bf_opts.backfill_missing_edges = true;
        const auto done                = store.collect_garbage_sync(mv3::kOwner, bf_opts);
        EXPECT_EQ(done.status, ProgramTransitionGcStatus::Collected);
        EXPECT_GT(done.backfilled_edges, 0U);
        EXPECT_EQ(done.deleted_run_segments, 1U);
        EXPECT_EQ(query_i64(conn(), "SELECT edges_checked FROM " + pg_table("gc_state")), 1);

        const std::int64_t owner_ord      = query_owner_ord(conn(), mv3::kOwner);
        const std::int64_t src_ord        = query_run_ord(conn(), mv3::kOwner, "bf-src");
        const std::int64_t replay_src_ord = query_run_ord(conn(), mv3::kOwner, "bf-replay-src");
        const std::int64_t child_ord      = query_run_ord(conn(), mv3::kOwner, "bf-child");
        // Backfilled CrossTxRef edges from fork, recorded_replay_source, and child_index keep retired targets alive.
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, src_ord), 2);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, replay_src_ord), 2);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, child_ord), 1);
    }

    // Corrupt segment body during backfill fails closed without setting edges_checked = 1 or deleting rows.
    reset_all_program_tables(conn());
    PostgreSQLProgramTransitionStore bad_store(url_, pg_v3_options());
    ASSERT_EQ(bad_store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("pg-corrupt", mv3::solo_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    (void)exec_pg(conn(), "DELETE FROM " + pg_table("segment_edge"));
    (void)exec_pg(conn(), "UPDATE " + pg_table("gc_state") + " SET edges_checked = 0");
    (void)exec_pg(conn(), "UPDATE " + pg_table("run_segment") + " SET body = '\\xDEADBEEF'::bytea");

    const auto blocked_corrupt =
        bad_store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"pg-corrupt"}, .backfill_missing_edges = true});
    EXPECT_EQ(blocked_corrupt.status, ProgramTransitionGcStatus::BlockedByUncheckedEdges);
    EXPECT_EQ(blocked_corrupt.deleted_run_segments, 0U);
    EXPECT_EQ(query_i64(conn(), "SELECT edges_checked FROM " + pg_table("gc_state")), 0);
    EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("run_segment")), 1);
}

// Scenario 7: GC invalidates caches and codec kept scopes across pooled connections; retired run IDs can be re-published.
TEST_F(PostgresV3GcDbTest, CacheAndKeptScopeInvalidationAfterGcAcrossPool) {
    mv3::ScopedSimulatedClock        clock;
    PostgreSQLProgramTransitionStore store(url_, pg_v3_options());

    auto p_retire = mv3::first_pub("pg-cache-retire", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(p_retire);
    const std::string retire_lin = p_retire.run_lineage->lineage_id();

    auto p_keep = mv3::first_pub("pg-cache-keep", mv3::parent_budget(), 20);
    mv3::attach_initial_lineage(p_keep);

    auto p_peer = mv3::first_pub("pg-cache-peer", mv3::solo_budget(), 25);

    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, p_retire), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, p_keep), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, p_peer), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.insert_child_relation_sync(
                    mv3::kOwner, "pg-cache-retire", 1,
                    mv3::child_record("pg-cache-retire-child", mv3::leaf_grant(), "pg-cache-retire", 1,
                                      ProgramChildState::Dispatched))
                  .status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(store.insert_child_relation_sync(
                    mv3::kOwner, "pg-cache-keep", 1,
                    mv3::child_record("pg-cache-keep-child", mv3::leaf_grant(), "pg-cache-keep", 1,
                                      ProgramChildState::Dispatched))
                  .status,
              ProgramChildRelationStatus::Applied);

    // Populate caches and kept frames across concurrent overlapping pooled reader threads.
    {
        constexpr int           kReaders = 4;
        std::mutex              mu;
        std::condition_variable cv;
        int                     arrived = 0;
        std::vector<std::thread> readers;
        readers.reserve(kReaders);
        for (int t = 0; t < kReaders; ++t) {
            readers.emplace_back([&] {
                {
                    std::unique_lock lk(mu);
                    ++arrived;
                    if (arrived == kReaders) cv.notify_all();
                    else cv.wait(lk, [&] { return arrived == kReaders; });
                }
                for (int iter = 0; iter < 4; ++iter) {
                    EXPECT_TRUE(store.load_sync(mv3::kOwner, "pg-cache-retire").has_value());
                    EXPECT_TRUE(store.load_generation_sync(mv3::kOwner, retire_lin, 1).has_value());
                    EXPECT_TRUE(store.load_run_lineage_sync(mv3::kOwner, "pg-cache-retire").has_value());
                    EXPECT_EQ(store.load_child_relations_sync(mv3::kOwner, "pg-cache-retire", false).size(), 1U);
                    EXPECT_TRUE(store.load_sync(mv3::kOwner, "pg-cache-keep").has_value());
                    EXPECT_TRUE(store.load_run_lineage_sync(mv3::kOwner, "pg-cache-keep").has_value());
                    EXPECT_EQ(store.load_child_relations_sync(mv3::kOwner, "pg-cache-keep", false).size(), 1U);
                }
            });
        }
        for (auto& th : readers) th.join();
    }

    EXPECT_GT(PostgresStoreTestAccess::v3_scope_stats(store).kept_streams, 0U);
    EXPECT_GT(PostgresStoreTestAccess::v3_scope_stats(store).kept_bytes, 0U);
    EXPECT_TRUE(store.own_head_hint(mv3::kOwner, "pg-cache-retire").has_value());
    EXPECT_TRUE(store.load_generation_sync(mv3::kOwner, retire_lin, 1).has_value());

    // During GC pause right after Tx 1 commit, caches/kept scopes are already invalidated and concurrent pool
    // reads/writes force multiple open pool connections without resurrecting retired cache/generation entries.
    PostgresV3GcHooks hooks;
    bool              saw_immediate_post_tx1_invalidation = false;
    hooks.after_fence_before_mark = [&](std::uint64_t) {
        const auto stats_immediately      = PostgresStoreTestAccess::v3_scope_stats(store);
        const bool empty_kept_immediately = stats_immediately.kept_streams == 0U && stats_immediately.kept_bytes == 0U;
        const bool own_hint_cleared       = !store.own_head_hint(mv3::kOwner, "pg-cache-retire").has_value();
        const bool gen_cleared            = !store.load_generation_sync(mv3::kOwner, retire_lin, 1).has_value();
        const bool gen_pub_cleared =
            !store.load_generation_initial_publication_sync(mv3::kOwner, retire_lin, 1).has_value();
        const bool run_lin_cleared        = !store.load_run_lineage_sync(mv3::kOwner, "pg-cache-retire").has_value();
        const bool rel_cleared =
            store.load_child_relations_sync(mv3::kOwner, "pg-cache-retire", false).empty();
        EXPECT_EQ(stats_immediately.kept_streams, 0U);
        EXPECT_EQ(stats_immediately.kept_bytes, 0U);
        EXPECT_TRUE(own_hint_cleared);
        EXPECT_TRUE(gen_cleared);
        EXPECT_TRUE(gen_pub_cleared);
        EXPECT_TRUE(run_lin_cleared);
        EXPECT_TRUE(rel_cleared);
        saw_immediate_post_tx1_invalidation =
            empty_kept_immediately && own_hint_cleared && gen_cleared && gen_pub_cleared && run_lin_cleared &&
            rel_cleared;

        auto peer_next = mv3::next_pub(p_peer, 26);
        std::thread r_thread([&] {
            EXPECT_FALSE(store.load_sync(mv3::kOwner, "pg-cache-retire").has_value());
            EXPECT_FALSE(store.load_generation_sync(mv3::kOwner, retire_lin, 1).has_value());
            EXPECT_FALSE(store.load_generation_initial_publication_sync(mv3::kOwner, retire_lin, 1).has_value());
            EXPECT_FALSE(store.load_run_lineage_sync(mv3::kOwner, "pg-cache-retire").has_value());
            EXPECT_TRUE(store.load_child_relations_sync(mv3::kOwner, "pg-cache-retire", false).empty());
            EXPECT_TRUE(store.load_sync(mv3::kOwner, "pg-cache-keep").has_value());
            EXPECT_TRUE(store.load_run_lineage_sync(mv3::kOwner, "pg-cache-keep").has_value());
            EXPECT_EQ(store.load_child_relations_sync(mv3::kOwner, "pg-cache-keep", false).size(), 1U);
        });
        std::thread w_thread([&] {
            EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, p_peer.journal_record.id, 1, peer_next),
                      ProgramTransitionPublishResult::Published);
        });
        r_thread.join();
        w_thread.join();
        EXPECT_GE(PostgresStoreTestAccess::open_pool_connections(store), 2U);
    };

    const auto gc = PostgresStoreTestAccess::collect_garbage_with_hooks(
        store, mv3::kOwner,
        {.retire_run_ids                 = {"pg-cache-retire"},
         .retire_lineage_ids             = {retire_lin},
         .retire_relation_parent_run_ids = {"pg-cache-retire"}},
        hooks);
    EXPECT_TRUE(saw_immediate_post_tx1_invalidation);
    EXPECT_EQ(gc.status, ProgramTransitionGcStatus::Collected);
    EXPECT_EQ(gc.deleted_run_segments, 1U);
    EXPECT_EQ(gc.deleted_lineage_segments, 1U);
    EXPECT_EQ(gc.deleted_relation_segments, 1U);
    EXPECT_EQ(PostgresStoreTestAccess::v3_scope_stats(store).kept_streams, 0U);
    EXPECT_EQ(PostgresStoreTestAccess::v3_scope_stats(store).kept_bytes, 0U);

    EXPECT_FALSE(store.own_head_hint(mv3::kOwner, "pg-cache-retire").has_value());
    EXPECT_FALSE(store.load_generation_sync(mv3::kOwner, retire_lin, 1).has_value());
    EXPECT_FALSE(store.load_generation_initial_publication_sync(mv3::kOwner, retire_lin, 1).has_value());
    EXPECT_FALSE(store.load_sync(mv3::kOwner, "pg-cache-retire").has_value());
    EXPECT_FALSE(store.load_lineage_sync(mv3::kOwner, retire_lin).has_value());
    EXPECT_FALSE(store.load_run_lineage_sync(mv3::kOwner, "pg-cache-retire").has_value());
    EXPECT_TRUE(store.load_child_relations_sync(mv3::kOwner, "pg-cache-retire", false).empty());
    const auto kept = store.load_sync(mv3::kOwner, "pg-cache-keep");
    ASSERT_TRUE(kept.has_value());
    EXPECT_EQ(kept->run_id(), "pg-cache-keep");
    EXPECT_TRUE(store.load_run_lineage_sync(mv3::kOwner, "pg-cache-keep").has_value());
    EXPECT_EQ(store.load_child_relations_sync(mv3::kOwner, "pg-cache-keep", false).size(), 1U);

    // Re-create the retired run after full GC and ordinal cache invalidation.
    auto p_recreate = mv3::first_pub("pg-cache-retire", mv3::solo_budget(), 30);
    mv3::attach_initial_lineage(p_recreate);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, p_recreate), ProgramTransitionPublishResult::Published);
    const auto reloaded = store.load_sync(mv3::kOwner, "pg-cache-retire");
    ASSERT_TRUE(reloaded.has_value());
    EXPECT_EQ(reloaded->journal_head(), p_recreate.journal_record.id);

    // Cross-store retirement: another store instance retires a run & lineage cached in `store`, and `store` reads return nullopt.
    auto p_cross = mv3::first_pub("pg-cache-cross", mv3::solo_budget(), 35);
    mv3::attach_initial_lineage(p_cross);
    const std::string cross_lin = p_cross.run_lineage->lineage_id();
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, p_cross), ProgramTransitionPublishResult::Published);
    ASSERT_TRUE(store.load_sync(mv3::kOwner, "pg-cache-cross").has_value());
    ASSERT_TRUE(store.load_lineage_sync(mv3::kOwner, cross_lin).has_value());
    ASSERT_TRUE(store.load_generation_sync(mv3::kOwner, cross_lin, 1).has_value());
    ASSERT_TRUE(store.load_generation_initial_publication_sync(mv3::kOwner, cross_lin, 1).has_value());

    PostgreSQLProgramTransitionStore other_store(url_, pg_v3_options());
    const auto cross_gc = other_store.collect_garbage_sync(
        mv3::kOwner, {.retire_run_ids = {"pg-cache-cross"}, .retire_lineage_ids = {cross_lin}});
    EXPECT_EQ(cross_gc.status, ProgramTransitionGcStatus::Collected);
    EXPECT_EQ(cross_gc.deleted_run_segments, 1U);
    EXPECT_EQ(cross_gc.deleted_lineage_segments, 1U);
    EXPECT_FALSE(store.load_sync(mv3::kOwner, "pg-cache-cross").has_value());
    EXPECT_FALSE(store.load_lineage_sync(mv3::kOwner, cross_lin).has_value());
    EXPECT_FALSE(store.load_generation_sync(mv3::kOwner, cross_lin, 1).has_value());
    EXPECT_FALSE(store.load_generation_initial_publication_sync(mv3::kOwner, cross_lin, 1).has_value());
}

// Scenario 8: Multi-owner isolation and NothingToCollect edge cases.
TEST_F(PostgresV3GcDbTest, MultiOwnerIsolationAndNothingToCollect) {
    mv3::ScopedSimulatedClock        clock;
    PostgreSQLProgramTransitionStore store(url_, pg_v3_options());

    EXPECT_EQ(store.collect_garbage_sync("").status, ProgramTransitionGcStatus::NothingToCollect);
    EXPECT_EQ(store.collect_garbage_sync("unknown-owner").status, ProgramTransitionGcStatus::NothingToCollect);

    constexpr std::string_view kAlpha = "owner-alpha";
    constexpr std::string_view kBeta  = "owner-beta";

    auto pub_a = with_owner(kAlpha, mv3::first_pub("run-a", mv3::solo_budget(), 10));
    mv3::attach_initial_lineage(pub_a);
    auto pub_b = with_owner(kBeta, mv3::first_pub("run-b", mv3::solo_budget(), 20));
    mv3::attach_initial_lineage(pub_b);

    ASSERT_EQ(store.compare_publish_sync(kAlpha, {}, 1, pub_a), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kBeta, {}, 1, pub_b), ProgramTransitionPublishResult::Published);

    EXPECT_EQ(store.collect_garbage_sync(kAlpha).status, ProgramTransitionGcStatus::NothingToCollect);

    const std::int64_t beta_ord = query_owner_ord(conn(), kBeta);
    const std::int64_t beta_run = query_run_ord(conn(), kBeta, "run-b");

    const auto gc_alpha = store.collect_garbage_sync(
        kAlpha, {.retire_run_ids = {"run-a"}, .retire_lineage_ids = {pub_a.run_lineage->lineage_id()}});
    EXPECT_EQ(gc_alpha.status, ProgramTransitionGcStatus::Collected);
    EXPECT_EQ(gc_alpha.deleted_run_segments, 1U);
    EXPECT_EQ(gc_alpha.deleted_lineage_segments, 1U);

    // Beta's segments, edges, and gc_state remain untouched.
    EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", beta_ord, beta_run), 1);
    const std::string beta_s  = std::to_string(beta_ord);
    const auto        beta_gs = exec_pg_params(
        conn(), "SELECT gc_epoch, edges_checked FROM " + pg_table("gc_state") + " WHERE owner_ordinal = $1::int8",
        std::array{detail::PgParam::text(beta_s)});
    ASSERT_EQ(PQntuples(beta_gs.get()), 1);
    EXPECT_EQ(std::string(PQgetvalue(beta_gs.get(), 0, 0)), "0");
    EXPECT_EQ(std::string(PQgetvalue(beta_gs.get(), 0, 1)), "1");

    const auto beta_loaded = store.load_sync(kBeta, "run-b");
    ASSERT_TRUE(beta_loaded.has_value());
    EXPECT_EQ(beta_loaded->journal_head(), pub_b.journal_record.id);
}

// Scenario 9: Child relation TargetCollected retries cleanly without throwing; concurrent GC conflicts & corrupt metadata.
TEST_F(PostgresV3GcDbTest, ChildRelationTargetCollectedConcurrentGcCorruptMetadataAndGcConflict) {
    mv3::ScopedSimulatedClock clock;

    // 9A & 9B: Concurrent GC during insert_child_relation_sync and update_child_relation_sync (Publishing -> Dispatched).
    {
        PostgreSQLProgramTransitionStore s1(url_, pg_v3_options());
        PostgreSQLProgramTransitionStore s2(url_, pg_v3_options());

        auto parent1 = mv3::first_pub("rel-parent-1", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(parent1);
        ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, parent1), ProgramTransitionPublishResult::Published);
        const std::string p1_lin = parent1.run_lineage->lineage_id();

        bool fired_ins = false;
        const std::uint64_t retries_before_ins = PostgresStoreTestAccess::v3_write_retries(s1);
        auto race_ins = std::make_shared<detail::PublicationTestHooks>();
        race_ins->skip_owner_lock = true;
        race_ins->before_commit   = [&] {
            if (fired_ins) return;
            fired_ins     = true;
            const auto gc = s2.collect_garbage_sync(
                mv3::kOwner, {.retire_run_ids = {"rel-parent-1"}, .retire_lineage_ids = {p1_lin}});
            ASSERT_EQ(gc.status, ProgramTransitionGcStatus::Collected);
        };
        s1.set_publication_test_hooks(race_ins);
        const auto ins_res = s1.insert_child_relation_sync(
            mv3::kOwner, "rel-parent-1", 1,
            mv3::child_record("rel-child-1", mv3::leaf_grant(), "rel-parent-1", 1, ProgramChildState::Publishing));
        s1.set_publication_test_hooks(nullptr);
        EXPECT_TRUE(fired_ins);
        EXPECT_GE(PostgresStoreTestAccess::v3_write_retries(s1), retries_before_ins + 1U);
        EXPECT_NE(PostgresStoreTestAccess::v3_last_retry_cause(s1).find("target segment was collected"),
                  std::string::npos);
        EXPECT_EQ(ins_res.status, ProgramChildRelationStatus::Refused);
        EXPECT_EQ(ins_res.refusal, ProgramChildRelationRefusal::ParentAbsent);

        auto parent2 = mv3::first_pub("rel-parent-2", mv3::parent_budget(), 20);
        mv3::attach_initial_lineage(parent2);
        ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, parent2), ProgramTransitionPublishResult::Published);
        const std::string p2_lin = parent2.run_lineage->lineage_id();
        ASSERT_EQ(s1.insert_child_relation_sync(
                        mv3::kOwner, "rel-parent-2", 1,
                        mv3::child_record("rel-child-2", mv3::leaf_grant(), "rel-parent-2", 1,
                                          ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);

        bool fired_upd = false;
        const std::uint64_t retries_before_upd = PostgresStoreTestAccess::v3_write_retries(s1);
        auto race_upd = std::make_shared<detail::PublicationTestHooks>();
        race_upd->skip_owner_lock = true;
        race_upd->before_commit   = [&] {
            if (fired_upd) return;
            fired_upd     = true;
            const auto gc = s2.collect_garbage_sync(mv3::kOwner,
                                                    {.retire_run_ids                 = {"rel-parent-2"},
                                                     .retire_lineage_ids             = {p2_lin},
                                                     .retire_relation_parent_run_ids = {"rel-parent-2"}});
            ASSERT_EQ(gc.status, ProgramTransitionGcStatus::Collected);
        };
        s1.set_publication_test_hooks(race_upd);
        const auto upd_res = s1.update_child_relation_sync(
            mv3::kOwner, "rel-parent-2", 1, std::nullopt,
            mv3::child_record("rel-child-2", mv3::leaf_grant(), "rel-parent-2", 1, ProgramChildState::Dispatched));
        s1.set_publication_test_hooks(nullptr);
        EXPECT_TRUE(fired_upd);
        EXPECT_GE(PostgresStoreTestAccess::v3_write_retries(s1), retries_before_upd + 1U);
        EXPECT_NE(PostgresStoreTestAccess::v3_last_retry_cause(s1).find("target segment was collected"),
                  std::string::npos);
        EXPECT_EQ(upd_res.status, ProgramChildRelationStatus::Refused);
        EXPECT_EQ(upd_res.refusal, ProgramChildRelationRefusal::RowMissing);
    }

    // 9C: Concurrent collect_garbage_sync vs collect_garbage_sync aborts stale epoch cleanly as RetryableConflict.
    {
        reset_all_program_tables(conn());
        PostgreSQLProgramTransitionStore s1(url_, pg_v3_options());
        PostgreSQLProgramTransitionStore s2(url_, pg_v3_options());

        ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("gc-race-1", mv3::solo_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("gc-race-2", mv3::solo_budget(), 20)),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("gc-race-3", mv3::solo_budget(), 30)),
                  ProgramTransitionPublishResult::Published);

        const std::int64_t owner_ord = query_owner_ord(conn(), mv3::kOwner);
        const std::int64_t r1_ord    = query_run_ord(conn(), mv3::kOwner, "gc-race-1");
        const std::int64_t r2_ord    = query_run_ord(conn(), mv3::kOwner, "gc-race-2");
        const std::int64_t r3_ord    = query_run_ord(conn(), mv3::kOwner, "gc-race-3");

        PostgresV3GcHooks hooks;
        hooks.after_mark_before_sweep = [&](std::uint64_t) {
            const auto inner = s2.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"gc-race-2"}});
            EXPECT_EQ(inner.status, ProgramTransitionGcStatus::Collected);
            EXPECT_EQ(inner.deleted_run_segments, 2U);
        };

        const auto outer =
            PostgresStoreTestAccess::collect_garbage_with_hooks(s1, mv3::kOwner, {.retire_run_ids = {"gc-race-1"}}, hooks);
        EXPECT_EQ(outer.status, ProgramTransitionGcStatus::RetryableConflict);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, r1_ord), 0);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, r2_ord), 0);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, r3_ord), 1);

        const auto retry = s1.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"gc-race-3"}});
        EXPECT_EQ(retry.status, ProgramTransitionGcStatus::Collected);
        EXPECT_EQ(retry.deleted_run_segments, 1U);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, r3_ord), 0);
    }

    // 9D: Corrupt header and peers metadata with edges_checked = 1 are treated as live roots and never swept.
    {
        reset_all_program_tables(conn());
        PostgreSQLProgramTransitionStore store(url_, pg_v3_options());

        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("corrupt-hdr", mv3::solo_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(
            store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("corrupt-peers", mv3::solo_budget(), 20)),
            ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("clean-sib", mv3::solo_budget(), 30)),
                  ProgramTransitionPublishResult::Published);

        const std::int64_t owner_ord = query_owner_ord(conn(), mv3::kOwner);
        const std::int64_t hdr_ord   = query_run_ord(conn(), mv3::kOwner, "corrupt-hdr");
        const std::int64_t peers_ord = query_run_ord(conn(), mv3::kOwner, "corrupt-peers");
        const std::int64_t clean_ord = query_run_ord(conn(), mv3::kOwner, "clean-sib");

        const std::string hdr_s   = std::to_string(hdr_ord);
        const std::string peers_s = std::to_string(peers_ord);
        (void)exec_pg_params(
            conn(),
            "UPDATE " + pg_table("run_segment") + " SET header = '\\xDEADBEEF'::bytea WHERE run_ordinal = $1::int8",
            std::array{detail::PgParam::text(hdr_s)});
        (void)exec_pg_params(
            conn(),
            "UPDATE " + pg_table("run_segment") + " SET peers = '\\xDEADBEEF'::bytea WHERE run_ordinal = $1::int8",
            std::array{detail::PgParam::text(peers_s)});

        const auto gc1 = store.collect_garbage_sync(
            mv3::kOwner, {.retire_run_ids = {"corrupt-hdr", "corrupt-peers", "clean-sib"}});
        EXPECT_EQ(gc1.status, ProgramTransitionGcStatus::Collected);
        EXPECT_EQ(gc1.deleted_run_segments, 1U);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, clean_ord), 0);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, hdr_ord), 1);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, peers_ord), 1);

        const auto gc2 = store.collect_garbage_sync(mv3::kOwner);
        EXPECT_EQ(gc2.status, ProgramTransitionGcStatus::NothingToCollect);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, hdr_ord), 1);
        EXPECT_EQ(query_count_for_subject(conn(), "run_segment", "run_ordinal", owner_ord, peers_ord), 1);
    }
}

}  // namespace
}  // namespace neograph::program::detail::postgres_v3
