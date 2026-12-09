#include <neograph/program/sqlite_transition_store.h>
#include <neograph/program/transition_store.h>

#include "../core/sqlite_wal.h"
#include "fixtures/memory_v3_reads_fixtures.h"
#include "fixtures/store_handle.h"
#include "memory_transition_store_shadow.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_stream.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_gc.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_store_shadow.h"
#include "sqlite_v3_writer.h"

#ifdef NEOGRAPH_V3_GC_TESTS_HAVE_HARNESS
#include <neograph/mcp/harness.h>
#include <neograph/mcp/harness_program_store.h>
#include <neograph/mcp/sqlite_harness_store.h>
#include <neograph/program/contract.h>
#include <neograph/program/registry.h>
#include "sqlite_harness_v3_internal.h"
#endif

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3 {
namespace {

namespace fs  = std::filesystem;
namespace mv3 = memory_v3;
namespace rv3 = record_v3;

struct TempDir final {
    fs::path path;

    TempDir() {
        static std::atomic<std::uint64_t> counter{0};
        const auto                        id = counter.fetch_add(1, std::memory_order_relaxed);
        const auto now = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        path           = fs::temp_directory_path() /
               ("neograph-v3-gc-test-" + std::to_string(static_cast<unsigned long>(::getpid())) + "-" +
                std::to_string(now) + "-" + std::to_string(id));
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }

    TempDir(const TempDir&)            = delete;
    TempDir& operator=(const TempDir&) = delete;
};

struct RawSqliteDb final {
    sqlite3* db = nullptr;

    explicit RawSqliteDb(const fs::path& file, int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE) {
        if (sqlite3_open_v2(file.c_str(), &db, flags, nullptr) != SQLITE_OK) {
            const std::string msg = db ? sqlite3_errmsg(db) : "sqlite3_open_v2 failed";
            if (db) {
                sqlite3_close(db);
                db = nullptr;
            }
            throw std::runtime_error(msg);
        }
        register_sqlite_v3_writer_generation_function(db);
    }

    ~RawSqliteDb() {
        if (db != nullptr) {
            sqlite3_close(db);
        }
    }

    RawSqliteDb(const RawSqliteDb&)            = delete;
    RawSqliteDb& operator=(const RawSqliteDb&) = delete;
};

void exec_sql(sqlite3* db, std::string_view sql) {
    char*             err = nullptr;
    const std::string copy(sql);
    if (sqlite3_exec(db, copy.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
        const std::string msg = err ? err : sqlite3_errmsg(db);
        sqlite3_free(err);
        throw std::runtime_error("exec_sql failed: " + msg);
    }
}

std::int64_t query_i64(sqlite3* db, std::string_view sql) {
    sqlite3_stmt*     stmt = nullptr;
    const std::string copy(sql);
    if (sqlite3_prepare_v2(db, copy.c_str(), static_cast<int>(copy.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("expected row from query: " + copy);
    }
    const sqlite3_int64 val = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return val;
}

std::int64_t query_run_ord(sqlite3* db, std::string_view run_id) {
    sqlite3_stmt*              stmt = nullptr;
    constexpr std::string_view kSql = "SELECT ordinal FROM run WHERE run_id = ?1;";
    if (sqlite3_prepare_v2(db, kSql.data(), static_cast<int>(kSql.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    sqlite3_bind_text(stmt, 1, run_id.data(), static_cast<int>(run_id.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("missing run ordinal for " + std::string(run_id));
    }
    const std::int64_t ord = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return ord;
}

std::int64_t query_count_for_run(sqlite3* db, std::string_view table, std::string_view run_col, std::int64_t run_ord) {
    sqlite3_stmt*     stmt = nullptr;
    const std::string sql =
        "SELECT COUNT(*) FROM " + std::string(table) + " WHERE " + std::string(run_col) + " = ?1;";
    if (sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    sqlite3_bind_int64(stmt, 1, run_ord);
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const std::int64_t count = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return count;
}

SQLiteProgramTransitionStore::Options wal_v3_options() {
    SQLiteProgramTransitionStore::Options opts;
    opts.write_format = schema::kV3WriteFormat;
    opts.journal_mode = SQLiteProgramTransitionStore::JournalMode::Wal;
    return opts;
}

struct HookCleanupGuard final {
    std::string db_path;
    ~HookCleanupGuard() {
        SqliteStoreShadowAccess::clear_open_hooks(db_path);
        SqliteStoreShadowAccess::set_next_open_configuration_hook(db_path, nullptr);
#ifdef NEOGRAPH_V3_GC_TESTS_HAVE_HARNESS
        mcp::detail::SqliteHarnessV3Access::clear_open_hooks(db_path);
#endif
    }
};

void attach_initial_lineage_with_depth(ProgramTransitionPublication& publication) {
    const auto& run        = publication.run_record;
    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms(), run.child_depth()});
    auto lineage = ProgramRunLineage::create(ProgramRunLineageData{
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
    const auto& src_run    = prev_pub.run_record;
    const auto  gen2_budget = program_replacement_remaining_budget(src_run, previous, time_ms);
    auto        successor  = mv3::first_pub(std::move(new_run_id), gen2_budget, time_ms);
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
    const auto& ckpt_done = prev_pub.commands.back();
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

void write_to_memory_layout(mv3::MemoryV3Codec&                       codec,
                            mv3::MemoryV3Layout&                      layout,
                            const ProgramTransitionPublication&       pub,
                            std::optional<ProgramTransitionPublication> prev = std::nullopt) {
    const std::string bytes = pub.serialize_canonical();
    const std::string exp_head = prev ? prev->journal_record.id : std::string{};
    const transition::TransitionRequest req{mv3::kOwner, exp_head, pub.run_record.continuation().fence, pub, bytes,
                                            nullptr,     nullptr};
    transition::TransitionPlan          tplan;
    if (pub.run_lineage && pub.run_lineage->predecessor_head_id().has_value()) {
        tplan.lineage_head_exists = true;
    }
    mv3::Stage stage =
        codec.write_publication(layout, mv3::PublicationWrite{req, tplan, std::nullopt, std::nullopt});
    ASSERT_TRUE(stage.check().ok());
    ASSERT_TRUE(stage.commit());
}

// Scenario 1: Universal SQLite PRAGMA foreign_keys read-back failure paths.
TEST(V3GcTest, ForeignKeysReadBackEnforcedAcrossSqlStores) {
    std::string err;
    EXPECT_FALSE(neograph::detail::sqlite_enable_and_verify_foreign_keys(nullptr, &err));
    EXPECT_FALSE(err.empty());

    {
        RawSqliteDb raw(":memory:");
        EXPECT_TRUE(neograph::detail::sqlite_enable_and_verify_foreign_keys(raw.db, &err));
        EXPECT_EQ(query_i64(raw.db, "PRAGMA foreign_keys;"), 1);

        err.clear();
        const bool ok = neograph::detail::sqlite_enable_and_verify_foreign_keys(
            raw.db, &err, [](sqlite3* db) { exec_sql(db, "PRAGMA foreign_keys = OFF;"); });
        EXPECT_FALSE(ok);
        EXPECT_FALSE(err.empty());
    }

    TempDir          dir;
    const fs::path   ts_path = dir.path / "ts-fk.sqlite";
    HookCleanupGuard ts_guard{ts_path.string()};
    SqliteStoreShadowAccess::set_next_open_pragma_hook(
        ts_path.string(), [](sqlite3* db) { exec_sql(db, "PRAGMA foreign_keys = OFF;"); });
    try {
        SQLiteProgramTransitionStore store(ts_path.string(), wal_v3_options());
        FAIL() << "Expected ForeignKeysOff from SQLiteProgramTransitionStore";
    } catch (const SqliteV3Error& e) {
        EXPECT_EQ(e.reason(), SqliteV3ErrorReason::ForeignKeysOff);
    }

#ifdef NEOGRAPH_V3_GC_TESTS_HAVE_HARNESS
    const fs::path   hs_path = dir.path / "hs-fk.sqlite";
    HookCleanupGuard hs_guard{hs_path.string()};
    mcp::detail::SqliteHarnessV3Access::set_next_open_pragma_hook(
        hs_path.string(), [](sqlite3* db) { exec_sql(db, "PRAGMA foreign_keys = OFF;"); });
    try {
        mcp::SqliteHarnessRecordStore store(hs_path.string());
        FAIL() << "Expected ForeignKeysOff from SqliteHarnessRecordStore";
    } catch (const SqliteV3Error& e) {
        EXPECT_EQ(e.reason(), SqliteV3ErrorReason::ForeignKeysOff);
    }
#endif
}

// Scenario 2: Memory & SQLite frame-whole closure and generation_index protection.
TEST(V3GcTest, MemoryAndSqliteFrameWholeClosureAndGenerationProtection) {
    mv3::ScopedSimulatedClock clock;

    // 2A. MemoryV3Layout whole-frame closure + generation_index preservation + peer preservation.
    {
        mv3::MemoryV3Codec  codec(mv3::config_with_k(2));
        mv3::MemoryV3Layout layout({.chunk_segments = 4});

        auto p1_lin = mv3::first_pub("mem-r1", mv3::solo_budget(), 10);
        attach_pending_replacement_checkpoint(p1_lin);
        mv3::attach_initial_lineage(p1_lin);
        write_to_memory_layout(codec, layout, p1_lin);

        auto p2 = mv3::next_pub(p1_lin, 20);
        attach_completed_replacement_checkpoint(p2);
        mv3::attach_same_generation_lineage(p2, *p1_lin.run_lineage);
        write_to_memory_layout(codec, layout, p2, p1_lin);

        const auto owner_ord = *layout.find_owner(mv3::kOwner);
        const auto lin_ord   = *layout.find_lineage(owner_ord, p1_lin.run_lineage->lineage_id());
        ASSERT_TRUE(layout.gc_state(owner_ord).has_value());
        EXPECT_TRUE(layout.gc_state(owner_ord)->edges_checked);

        // Add an extra 2-segment frame on a separate run and retire it cleanly.
        const auto orphan_p1 = mv3::first_pub("mem-orphan", mv3::solo_budget(), 30);
        write_to_memory_layout(codec, layout, orphan_p1);
        const auto orphan_p2 = mv3::next_pub(orphan_p1, 40);
        write_to_memory_layout(codec, layout, orphan_p2, orphan_p1);
        const auto orphan_ord = *layout.find_run(owner_ord, "mem-orphan");
        ASSERT_NE(layout.stream(rv3::StreamKind::Run, orphan_ord).at(1), nullptr);
        ASSERT_NE(layout.stream(rv3::StreamKind::Run, orphan_ord).at(2), nullptr);

        // Append a generation-2 successor run so retiring mem-r1 leaves generation 1 + frame 1 alive.
        const auto succ = make_successor_pub(p2, *p1_lin.run_generation, *p2.run_lineage, "mem-r2", 50);
        write_to_memory_layout(codec, layout, succ);
        const auto r1_ord = *layout.find_run(owner_ord, "mem-r1");
        const auto r2_ord = *layout.find_run(owner_ord, "mem-r2");

        const auto gc1 = layout.collect_garbage(
            owner_ord, {.retire_run_ids = {"mem-r1", "mem-orphan"}});
        EXPECT_EQ(gc1.status, ProgramTransitionGcStatus::Collected);
        EXPECT_EQ(gc1.deleted_run_segments, 2U);
        EXPECT_EQ(layout.stream(rv3::StreamKind::Run, orphan_ord).at(1), nullptr);
        EXPECT_EQ(layout.stream(rv3::StreamKind::Run, orphan_ord).at(2), nullptr);
        // Whole frame {1, 2} of mem-r1 and its lineage peers remain intact.
        EXPECT_NE(layout.stream(rv3::StreamKind::Run, r1_ord).at(1), nullptr);
        EXPECT_NE(layout.stream(rv3::StreamKind::Run, r1_ord).at(2), nullptr);
        EXPECT_NE(layout.stream(rv3::StreamKind::Lineage, lin_ord).at(1), nullptr);
        EXPECT_NE(layout.stream(rv3::StreamKind::Lineage, lin_ord).at(2), nullptr);
        EXPECT_FALSE(layout.run_ref(r1_ord).has_value());
        EXPECT_TRUE(layout.run_ref(r2_ord).has_value());
        const auto retired_gen1 = codec.read_generation_initial(layout, owner_ord, lin_ord, 1);
        ASSERT_TRUE(retired_gen1.has_value());
        ASSERT_TRUE(retired_gen1->publication.has_value());
        EXPECT_EQ(retired_gen1->publication->run_record.run_id(), "mem-r1");

        // Retire mem-r2 and lineage: now all remaining frames collect cleanly.
        const auto gc2 = layout.collect_garbage(
            owner_ord,
            {.retire_run_ids = {"mem-r2"}, .retire_lineage_ids = {p1_lin.run_lineage->lineage_id()}});
        EXPECT_EQ(gc2.status, ProgramTransitionGcStatus::Collected);
        EXPECT_EQ(gc2.deleted_run_segments, 3U);
        EXPECT_EQ(gc2.deleted_lineage_segments, 3U);
        EXPECT_GT(gc2.deleted_edges, 0U);
        EXPECT_EQ(layout.stream(rv3::StreamKind::Run, r1_ord).at(1), nullptr);
        EXPECT_EQ(layout.stream(rv3::StreamKind::Run, r1_ord).at(2), nullptr);
        EXPECT_EQ(layout.stream(rv3::StreamKind::Run, r2_ord).at(1), nullptr);
        EXPECT_EQ(layout.stream(rv3::StreamKind::Lineage, lin_ord).at(1), nullptr);
    }

    // 2B. SQLiteProgramTransitionStore with k=2: multi-segment frame preservation + generation index + full sweep.
    {
        TempDir          dir;
        const fs::path   db_path = dir.path / "frame-whole.sqlite";
        HookCleanupGuard guard{db_path.string()};
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path.string(), [](rv3::Configuration& cfg) { cfg.restart_frame_k = 2; });

        SQLiteProgramTransitionStore store(db_path.string(), wal_v3_options());

        auto lin1_p1 = mv3::first_pub("sq-lin-1", mv3::solo_budget(), 10);
        attach_pending_replacement_checkpoint(lin1_p1);
        mv3::attach_initial_lineage(lin1_p1);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, lin1_p1), ProgramTransitionPublishResult::Published);

        auto lin1_p2 = mv3::next_pub(lin1_p1, 20);
        attach_completed_replacement_checkpoint(lin1_p2);
        mv3::attach_same_generation_lineage(lin1_p2, *lin1_p1.run_lineage);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, lin1_p1.journal_record.id, 1, lin1_p2),
                  ProgramTransitionPublishResult::Published);

        const std::string lineage_id = lin1_p1.run_lineage->lineage_id();
        const auto        succ = make_successor_pub(lin1_p2, *lin1_p1.run_generation, *lin1_p2.run_lineage, "sq-lin-2", 30);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, succ), ProgramTransitionPublishResult::Published);

        const auto solo1 = mv3::first_pub("sq-solo", mv3::solo_budget(), 40);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, solo1), ProgramTransitionPublishResult::Published);
        const auto solo2 = mv3::next_pub(solo1, 50);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, solo1.journal_record.id, 1, solo2),
                  ProgramTransitionPublishResult::Published);

        sqlite3*           db        = SqliteStoreShadowAccess::database_handle(store);
        const std::int64_t lin1_ord  = query_run_ord(db, "sq-lin-1");
        const std::int64_t solo_ord  = query_run_ord(db, "sq-solo");

        const auto gc1 = store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"sq-lin-1", "sq-solo"}});
        EXPECT_EQ(gc1.status, ProgramTransitionGcStatus::Collected);
        EXPECT_EQ(gc1.deleted_run_segments, 2U);
        EXPECT_EQ(query_count_for_run(db, "run_segment", "run_ordinal", solo_ord), 0);
        EXPECT_EQ(query_count_for_run(db, "run_segment", "run_ordinal", lin1_ord), 2);
        EXPECT_TRUE(store.load_generation_initial_publication_sync(mv3::kOwner, lineage_id, 1).has_value());
        EXPECT_NO_THROW(store.verify_stored_history_sync(mv3::kOwner, "sq-lin-2"));

        const auto gc2 = store.collect_garbage_sync(
            mv3::kOwner, {.retire_run_ids = {"sq-lin-2"}, .retire_lineage_ids = {lineage_id}});
        EXPECT_EQ(gc2.status, ProgramTransitionGcStatus::Collected);
        EXPECT_EQ(gc2.deleted_run_segments, 3U);
        EXPECT_EQ(gc2.deleted_lineage_segments, 3U);
        EXPECT_GT(gc2.deleted_edges, 0U);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment;"), 0);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM lineage_segment;"), 0);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM segment_edge;"), 0);
    }
}

// Scenario 3: Cross-tx edges protect targets, and concurrent GC produces TargetCollected -> Collected.
TEST(V3GcTest, CrossTxEdgesProtectTargetsAndConcurrentGcCausesTargetCollected) {
    mv3::ScopedSimulatedClock clock;

    // 3A. Direct stage check on MemoryV3Layout produces VerdictKind::TargetCollected.
    {
        mv3::MemoryV3Codec  codec(mv3::config_with_k(1));
        mv3::MemoryV3Layout layout({.chunk_segments = 4});
        const auto          pub = mv3::first_pub("target-gone", mv3::solo_budget(), 10);
        write_to_memory_layout(codec, layout, pub);
        const auto owner_ord = *layout.find_owner(mv3::kOwner);
        const auto run_ord   = *layout.find_run(owner_ord, "target-gone");
        ASSERT_EQ(layout.collect_garbage(owner_ord, {.retire_run_ids = {"target-gone"}}).status,
                  ProgramTransitionGcStatus::Collected);

        const auto                          other_pub   = mv3::first_pub("caller-run", mv3::solo_budget(), 20);
        const std::string                   other_bytes = other_pub.serialize_canonical();
        const transition::TransitionRequest req{mv3::kOwner, {}, 1, other_pub, other_bytes, nullptr, nullptr};
        mv3::Stage stage = codec.write_publication(layout, mv3::PublicationWrite{req, {}, std::nullopt, std::nullopt});
        const auto caller_ord = stage.run_ordinal(owner_ord, "caller-run");
        stage.add_segment_edge(mv3::SegmentEdge{
            owner_ord,
            rv3::SegmentKey{rv3::StreamKind::Run, caller_ord, 1},
            rv3::SegmentKey{rv3::StreamKind::Run, run_ord, 1},
            mv3::EdgeKind::CrossTxRef});
        const mv3::StageVerdict verdict = stage.check();
        EXPECT_EQ(verdict.kind, mv3::VerdictKind::TargetCollected);
    }

    // 3B. Fork/replay/child cross-tx edges protect targets, and barrier-hook GC triggers Collected.
    TempDir        dir;
    const fs::path db_path = dir.path / "cross-tx.sqlite";
    SQLiteProgramTransitionStore s1(db_path.string(), wal_v3_options());
    SQLiteProgramTransitionStore s2(db_path.string(), wal_v3_options());

    auto src_start = mv3::first_pub("src-parent", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(src_start);
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, src_start), ProgramTransitionPublishResult::Published);
    auto src_pub = mv3::interrupted_effect_pub(src_start, 15);
    mv3::attach_same_generation_lineage(src_pub, *src_start.run_lineage);
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, src_start.journal_record.id, 1, src_pub),
              ProgramTransitionPublishResult::Published);

    const std::string src_lin_id = src_pub.run_lineage->lineage_id();
    const auto        src_head   = *s1.load_lineage_sync(mv3::kOwner, src_lin_id);

    // Concurrent GC via s2 during after_plan_barrier_hook deletes src-parent -> fork returns Collected.
    {
        const json resume_val = json{{"result", "recorded"}};
        const auto consumed =
            src_pub.run_record.pending_effect()->submit("effect-call", "effect-one", resume_val, 20);
        ASSERT_EQ(consumed.disposition, ProgramPendingDisposition::Applied);
        const auto fork_receipt =
            ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                                         std::string(mv3::kOwner), "src-parent", mv3::digest('1'), "checkpoint-1",
                                         mv3::digest('1'), ForkCompatibilityStatus::Compatible, {}})
                .with_initial_resume_binding("effect-call", resume_val);
        auto fork_pub = mv3::with_run_data(mv3::first_pub("fork-raced", mv3::solo_budget(), 20),
                                           [&](ProgramRunRecordData& d) {
                                               d.pending_effect = consumed.value;
                                               d.fork_receipt   = fork_receipt;
                                           });
        mv3::attach_initial_lineage(fork_pub);
        fork_pub.migration_plan = MigrationPlan::create(MigrationPlanData{
            mv3::digest('1'), mv3::digest('1'), std::string(mv3::kOwner), MigrationCompatibility::ForkCompatible, {}, {},
            {}});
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
            src_head.inflight_reservation(), src_head.id(), src_head.created_at_ms(), 20,
            src_head.committed_descendant_budget()});

        SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(s1, [&] {
            const auto gc = s2.collect_garbage_sync(
                mv3::kOwner, {.retire_run_ids = {"src-parent"}, .retire_lineage_ids = {src_lin_id}});
            ASSERT_EQ(gc.status, ProgramTransitionGcStatus::Collected);
        });
        EXPECT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, fork_pub), ProgramTransitionPublishResult::Collected);
        EXPECT_FALSE(s2.load_sync(mv3::kOwner, "fork-raced").has_value());
    }

    // Re-create a parent + child + relation stream to verify persisted CrossTxRef edges protect retired sources.
    auto src2 = mv3::first_pub("src-alive", mv3::parent_budget(), 30);
    mv3::attach_initial_lineage(src2);
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, src2), ProgramTransitionPublishResult::Published);
    const std::string src2_lin_id = src2.run_lineage->lineage_id();

    const auto standalone_rec = mv3::child_record("child-standalone", mv3::leaf_grant(), "src-alive", 1,
                                                  ProgramChildState::Publishing);
    ASSERT_EQ(s1.insert_child_relation_sync(mv3::kOwner, "src-alive", 1, standalone_rec).status,
              ProgramChildRelationStatus::Applied);
    auto child_pub = mv3::first_pub("child-live", mv3::leaf_grant(), 40, "src-alive", 1);
    attach_initial_lineage_with_depth(child_pub);
    child_pub.child_relations = ProgramChildRelationPart{};
    child_pub.child_relations->spawn = ProgramChildRelationSpawn{
        "src-alive", 1,
        mv3::child_record("child-live", mv3::leaf_grant(), "src-alive", 1, ProgramChildState::Dispatched)};
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, child_pub), ProgramTransitionPublishResult::Published);

    sqlite3* db = SqliteStoreShadowAccess::database_handle(s1);
    EXPECT_GT(query_i64(db, "SELECT COUNT(*) FROM segment_edge WHERE edge_kind = 3;"), 0);
    const std::int64_t src2_ord = query_run_ord(db, "src-alive");

    // Retire src-alive run & lineage only, keeping relation stream live: CrossTxRef keeps src-alive segment alive.
    const auto protected_gc = s1.collect_garbage_sync(
        mv3::kOwner, {.retire_run_ids = {"src-alive"}, .retire_lineage_ids = {src2_lin_id}});
    EXPECT_EQ(protected_gc.status, ProgramTransitionGcStatus::NothingToCollect);
    EXPECT_EQ(query_count_for_run(db, "run_segment", "run_ordinal", src2_ord), 1);

    // Retiring the referencing relation & child collects everything.
    const auto full_gc = s1.collect_garbage_sync(
        mv3::kOwner,
        {.retire_run_ids = {"child-live"},
         .retire_lineage_ids = {child_pub.run_lineage->lineage_id()},
         .retire_relation_parent_run_ids = {"src-alive"}});
    EXPECT_EQ(full_gc.status, ProgramTransitionGcStatus::Collected);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment;"), 0);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM relation_segment;"), 0);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM lineage_segment;"), 0);
}

// Scenario 4: Mark-to-sweep concurrent re-reference and stale gc_epoch conflict handling.
TEST(V3GcTest, MarkToSweepReReferenceAndStaleEpochConflict) {
    mv3::ScopedSimulatedClock clock;

    // 4A. MemoryV3Layout hooks: concurrent re-reference without epoch bump -> RetryableConflict.
    {
        mv3::MemoryV3Codec  codec(mv3::config_with_k(1));
        mv3::MemoryV3Layout layout({.chunk_segments = 4});
        const auto          live_pub = mv3::first_pub("mem-live", mv3::solo_budget(), 10);
        write_to_memory_layout(codec, layout, live_pub);
        const auto cand_pub = mv3::first_pub("mem-cand", mv3::solo_budget(), 20);
        write_to_memory_layout(codec, layout, cand_pub);

        const auto owner_ord = *layout.find_owner(mv3::kOwner);
        const auto live_ord  = *layout.find_run(owner_ord, "mem-live");
        const auto cand_ord  = *layout.find_run(owner_ord, "mem-cand");

        mv3::MemoryV3GcHooks hooks;
        hooks.after_mark_before_sweep = [&](std::uint64_t) {
            const auto                          next_live  = mv3::next_pub(live_pub, 30);
            const std::string                   next_bytes = next_live.serialize_canonical();
            const transition::TransitionRequest req{mv3::kOwner, live_pub.journal_record.id, 1, next_live, next_bytes,
                                                    nullptr,     nullptr};
            mv3::Stage stage =
                codec.write_publication(layout, mv3::PublicationWrite{req, {}, std::nullopt, std::nullopt});
            stage.add_segment_edge(mv3::SegmentEdge{
                owner_ord,
                rv3::SegmentKey{rv3::StreamKind::Run, live_ord, 2},
                rv3::SegmentKey{rv3::StreamKind::Run, cand_ord, 1},
                mv3::EdgeKind::CrossTxRef});
            ASSERT_TRUE(stage.check().ok());
            ASSERT_TRUE(stage.commit());
        };
        const auto reref_res = layout.collect_garbage(owner_ord, {.retire_run_ids = {"mem-cand"}}, hooks);
        EXPECT_EQ(reref_res.status, ProgramTransitionGcStatus::RetryableConflict);
        EXPECT_EQ(reref_res.mark_to_sweep_conflicts, 1U);
        EXPECT_EQ(reref_res.deleted_run_segments, 0U);
        EXPECT_NE(layout.stream(rv3::StreamKind::Run, cand_ord).at(1), nullptr);

        // Now add a truly unreferenced run and test concurrent epoch bump in MemoryV3Layout.
        const auto drop_pub = mv3::first_pub("mem-drop", mv3::solo_budget(), 40);
        write_to_memory_layout(codec, layout, drop_pub);
        const auto drop_ord = *layout.find_run(owner_ord, "mem-drop");

        mv3::MemoryV3GcHooks stale_hooks;
        stale_hooks.after_mark_before_sweep = [&](std::uint64_t) {
            const auto inner = layout.collect_garbage(owner_ord);
            EXPECT_EQ(inner.status, ProgramTransitionGcStatus::Collected);
            EXPECT_EQ(inner.deleted_run_segments, 1U);
        };
        const auto stale_res =
            layout.collect_garbage(owner_ord, {.retire_run_ids = {"mem-drop"}}, stale_hooks);
        EXPECT_EQ(stale_res.status, ProgramTransitionGcStatus::RetryableConflict);
        EXPECT_EQ(stale_res.deleted_run_segments, 0U);
        EXPECT_EQ(layout.stream(rv3::StreamKind::Run, drop_ord).at(1), nullptr);
    }

    // 4B. SQLite hooks: re-reference during mark-to-sweep gap, force_stale_epoch_on_sweep, and live epoch overtake.
    TempDir                      dir;
    const fs::path               db_path = dir.path / "conflicts.sqlite";
    SQLiteProgramTransitionStore s1(db_path.string(), wal_v3_options());
    SQLiteProgramTransitionStore s2(db_path.string(), wal_v3_options());

    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("sq-live", mv3::solo_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("sq-cand", mv3::solo_budget(), 20)),
              ProgramTransitionPublishResult::Published);

    sqlite3*           db       = SqliteStoreShadowAccess::database_handle(s1);
    const std::int64_t live_ord = query_run_ord(db, "sq-live");
    const std::int64_t cand_ord = query_run_ord(db, "sq-cand");

    // Re-reference candidate between mark and sweep via second connection without bumping gc_epoch.
    {
        SqliteV3GcHooks hooks;
        hooks.after_mark_before_sweep = [&](std::uint64_t) {
            sqlite3* db2 = SqliteStoreShadowAccess::database_handle(s2);
            exec_sql(db2, "BEGIN IMMEDIATE;");
            exec_sql(db2, "INSERT INTO segment_edge(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, "
                          "dst_stream_kind, dst_subject_ordinal, dst_sequence, edge_kind, dst_run_ordinal, "
                          "dst_run_sequence, dst_relation_parent_ordinal, dst_relation_sequence, dst_lineage_ordinal, "
                          "dst_lineage_sequence) VALUES (1, 1, " +
                              std::to_string(live_ord) + ", 1, 1, " + std::to_string(cand_ord) + ", 1, 3, " +
                              std::to_string(cand_ord) + ", 1, NULL, NULL, NULL, NULL);");
            exec_sql(db2, "COMMIT;");
        };
        const auto res = SqliteStoreShadowAccess::collect_garbage_with_hooks(
            s1, mv3::kOwner, {.retire_run_ids = {"sq-cand"}}, hooks);
        EXPECT_EQ(res.status, ProgramTransitionGcStatus::RetryableConflict);
        EXPECT_EQ(res.mark_to_sweep_conflicts, 1U);
        EXPECT_EQ(res.deleted_run_segments, 0U);
        EXPECT_EQ(query_count_for_run(db, "run_segment", "run_ordinal", cand_ord), 1);
    }

    // force_stale_epoch_on_sweep flag must abort sweep cleanly, and subsequent unhooked GC sweeps sq-drop.
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("sq-drop", mv3::solo_budget(), 30)),
              ProgramTransitionPublishResult::Published);
    const std::int64_t drop_ord = query_run_ord(db, "sq-drop");
    {
        SqliteV3GcHooks hooks;
        hooks.force_stale_epoch_on_sweep = true;
        const auto res = SqliteStoreShadowAccess::collect_garbage_with_hooks(
            s1, mv3::kOwner, {.retire_run_ids = {"sq-drop"}}, hooks);
        EXPECT_EQ(res.status, ProgramTransitionGcStatus::RetryableConflict);
        EXPECT_EQ(res.deleted_run_segments, 0U);
        EXPECT_EQ(query_count_for_run(db, "run_segment", "run_ordinal", drop_ord), 1);
    }
    const auto clean = s1.collect_garbage_sync(mv3::kOwner);
    EXPECT_EQ(clean.status, ProgramTransitionGcStatus::Collected);
    EXPECT_EQ(clean.deleted_run_segments, 1U);
    EXPECT_EQ(query_count_for_run(db, "run_segment", "run_ordinal", drop_ord), 0);

    // Real concurrent GC bumping gc_epoch in after_mark_before_sweep overtakes and aborts older GC with RetryableConflict.
    ASSERT_EQ(s1.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("sq-drop-2", mv3::solo_budget(), 40)),
              ProgramTransitionPublishResult::Published);
    const std::int64_t drop2_ord = query_run_ord(db, "sq-drop-2");
    {
        SqliteV3GcHooks hooks;
        hooks.after_mark_before_sweep = [&](std::uint64_t) {
            const auto inner = s2.collect_garbage_sync(mv3::kOwner);
            EXPECT_EQ(inner.status, ProgramTransitionGcStatus::Collected);
            EXPECT_EQ(inner.deleted_run_segments, 1U);
        };
        const auto res = SqliteStoreShadowAccess::collect_garbage_with_hooks(
            s1, mv3::kOwner, {.retire_run_ids = {"sq-drop-2"}}, hooks);
        EXPECT_EQ(res.status, ProgramTransitionGcStatus::RetryableConflict);
        EXPECT_EQ(res.deleted_run_segments, 0U);
        EXPECT_EQ(query_count_for_run(db, "run_segment", "run_ordinal", drop2_ord), 0);
    }
    EXPECT_EQ(s1.collect_garbage_sync(mv3::kOwner).status, ProgramTransitionGcStatus::NothingToCollect);
}

// Scenario 5: Live-v2 writer exclusion blocks GC cleanly without deleting segments.
TEST(V3GcTest, LiveV2WriterBlocksGc) {
    mv3::ScopedSimulatedClock clock;

    // 5A. MemoryV3Layout live v2 writer override and from_v2 ref checks.
    {
        mv3::MemoryV3Codec  codec(mv3::config_with_k(1));
        mv3::MemoryV3Layout layout({.chunk_segments = 4});
        write_to_memory_layout(codec, layout, mv3::first_pub("mem-v2", mv3::solo_budget(), 10));
        const auto owner_ord = *layout.find_owner(mv3::kOwner);

        mv3::MemoryV3GcHooks hooks;
        hooks.live_v2_writer_override = true;
        const auto res = layout.collect_garbage(owner_ord, {.retire_run_ids = {"mem-v2"}}, hooks);
        EXPECT_EQ(res.status, ProgramTransitionGcStatus::BlockedByLegacyWriter);
        EXPECT_EQ(res.deleted_run_segments, 0U);
        EXPECT_TRUE(layout.run_ref(*layout.find_run(owner_ord, "mem-v2")).has_value());
    }

    // 5B. Store opened with write_format == 2 refuses GC.
    TempDir dir;
    {
        const fs::path                        v2_path = dir.path / "v2-store.sqlite";
        SQLiteProgramTransitionStore::Options opts    = wal_v3_options();
        opts.write_format                             = 2;
        SQLiteProgramTransitionStore v2_store(v2_path.string(), opts);
        const auto                   res = v2_store.collect_garbage_sync(mv3::kOwner, {});
        EXPECT_EQ(res.status, ProgramTransitionGcStatus::BlockedByLegacyWriter);
    }

    // 5C. DB write_format=2 header, from_v2=1 ref, and legacy v2 rows all block GC without mutation.
    const fs::path               db_path = dir.path / "v2-gates.sqlite";
    SQLiteProgramTransitionStore store(db_path.string(), wal_v3_options());
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("r-guard", mv3::solo_budget(), 10)),
              ProgramTransitionPublishResult::Published);

    sqlite3* db = SqliteStoreShadowAccess::database_handle(store);

    exec_sql(db, "UPDATE store_header SET write_format = 2 WHERE id = 1;");
    EXPECT_EQ(store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"r-guard"}}).status,
              ProgramTransitionGcStatus::BlockedByLegacyWriter);
    exec_sql(db, "UPDATE store_header SET write_format = 3 WHERE id = 1;");

    exec_sql(db, "UPDATE run_ref SET from_v2 = 1;");
    EXPECT_EQ(store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"r-guard"}}).status,
              ProgramTransitionGcStatus::BlockedByLegacyWriter);
    exec_sql(db, "UPDATE run_ref SET from_v2 = 0;");

    {
        RawSqliteDb raw(db_path);
        exec_sql(raw.db,
                 "INSERT INTO program_transition_run_heads_v2("
                 "owner_scope, run_id, run_record_bytes, journal_record_bytes, migration_plan_bytes, "
                 "last_publication_bytes) VALUES('owner-a', 'legacy-1', X'01', X'01', NULL, X'01');");
    }
    EXPECT_EQ(store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"r-guard"}}).status,
              ProgramTransitionGcStatus::BlockedByLegacyWriter);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment;"), 1);
}

// Scenario 6: Unchecked-edges gate and backfill reconstruction.
TEST(V3GcTest, UncheckedEdgesGateAndBackfill) {
    mv3::ScopedSimulatedClock clock;

    // 6A. MemoryV3Layout gate + fail-closed direct GC + full codec-backed backfill.
    {
        mv3::MemoryV3Codec  codec(mv3::config_with_k(2));
        mv3::MemoryV3Layout layout({.chunk_segments = 4});

        auto p1 = mv3::first_pub("bf-r1", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(p1);
        write_to_memory_layout(codec, layout, p1);
        auto p2 = mv3::next_pub(p1, 20);
        mv3::attach_same_generation_lineage(p2, *p1.run_lineage);
        write_to_memory_layout(codec, layout, p2, p1);

        auto fork_src = mv3::first_pub("bf-fork-src", mv3::parent_budget(), 12);
        mv3::attach_initial_lineage(fork_src);
        write_to_memory_layout(codec, layout, fork_src);

        auto fork_child = mv3::with_run_data(mv3::first_pub("bf-fork-child", mv3::solo_budget(), 14),
                                             [](ProgramRunRecordData& d) {
                                                 d.fork_source_run_id             = std::string("bf-fork-src");
                                                 d.fork_source_program_version_id = d.program_version_id;
                                                 d.fork_source_checkpoint_id      = std::string("ckpt-src");
                                                 d.fork_receipt = ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                                                     std::string(mv3::kOwner), *d.fork_source_run_id,
                                                     *d.fork_source_program_version_id, *d.fork_source_checkpoint_id,
                                                     d.program_version_id, ForkCompatibilityStatus::Compatible, {}})
                                                                      .with_initial_resume_binding(
                                                                          "effect-call", json{{"ok", true}});
                                             });
        mv3::attach_initial_lineage(fork_child);
        write_to_memory_layout(codec, layout, fork_child);

        auto rel_parent = mv3::first_pub("bf-rel-parent", mv3::parent_budget(), 16);
        mv3::attach_initial_lineage(rel_parent);
        write_to_memory_layout(codec, layout, rel_parent);

        auto rel_child = mv3::first_pub("bf-rel-child", mv3::leaf_grant(), 18, "bf-rel-parent", 1);
        attach_initial_lineage_with_depth(rel_child);
        write_to_memory_layout(codec, layout, rel_child);

        const auto owner_ord = *layout.find_owner(mv3::kOwner);
        {
            const auto rel_row = ProgramChildRelation::create(ProgramChildRelationData{
                std::string(mv3::kOwner),
                "bf-rel-parent",
                0,
                mv3::child_record("bf-rel-child", mv3::leaf_grant(), "bf-rel-parent", 1,
                                  ProgramChildState::Publishing),
                1});
            const RunBudget committed = *transition::child_permanent_reservation(mv3::leaf_grant());
            const auto rel_head = ProgramChildRelationHead::create(ProgramChildRelationHeadData{
                std::string(mv3::kOwner), "bf-rel-parent", 1, 1, 1, committed, false, {}});
            const auto pref = layout.run_ref(*layout.find_run(owner_ord, "bf-rel-parent"));
            ASSERT_TRUE(pref.has_value());
            mv3::Stage rel_stage = codec.write_relation(
                layout,
                mv3::RelationWrite{mv3::kOwner, rel_row, rel_head, std::nullopt,
                                   transition::RunRefRead{"bf-rel-parent", pref->sequence, pref->fence, pref->head_id}});
            ASSERT_TRUE(rel_stage.check().ok());
            ASSERT_TRUE(rel_stage.commit());
        }
        write_to_memory_layout(codec, layout, mv3::first_pub("bf-drop", mv3::solo_budget(), 22));

        layout.clear_edges_for_testing(owner_ord);
        layout.set_gc_edges_checked_for_testing(owner_ord, false);
        EXPECT_EQ(layout.collect_garbage(owner_ord, {}).status, ProgramTransitionGcStatus::BlockedByUncheckedEdges);

        // Direct MemoryV3Layout::collect_garbage with run segments but without extractor fails closed.
        const auto direct_no_ext =
            layout.collect_garbage(owner_ord, {.retire_run_ids = {"bf-drop"}, .backfill_missing_edges = true});
        EXPECT_EQ(direct_no_ext.status, ProgramTransitionGcStatus::BlockedByUncheckedEdges);
        EXPECT_EQ(direct_no_ext.deleted_run_segments, 0U);
        EXPECT_FALSE(layout.gc_state(owner_ord)->edges_checked);

        mv3::MemoryV3GcHooks failing_hooks;
        failing_hooks.extract_run_cross_edges = [](std::uint64_t, std::vector<mv3::SegmentEdge>&) { return false; };
        const auto failed_ext = layout.collect_garbage(
            owner_ord, {.retire_run_ids = {"bf-drop"}, .backfill_missing_edges = true}, failing_hooks);
        EXPECT_EQ(failed_ext.status, ProgramTransitionGcStatus::BlockedByUncheckedEdges);
        EXPECT_EQ(failed_ext.deleted_run_segments, 0U);
        EXPECT_FALSE(layout.gc_state(owner_ord)->edges_checked);

        const auto bf = mv3::collect_v3_memory_garbage(
            codec, layout, owner_ord,
            {.retire_run_ids = {"bf-fork-src", "bf-rel-child", "bf-drop"}, .backfill_missing_edges = true});
        EXPECT_EQ(bf.status, ProgramTransitionGcStatus::Collected);
        EXPECT_TRUE(layout.gc_state(owner_ord)->edges_checked);
        EXPECT_GT(bf.backfilled_edges, 0U);
        EXPECT_EQ(bf.deleted_run_segments, 1U);
        EXPECT_NE(layout.stream(rv3::StreamKind::Run, *layout.find_run(owner_ord, "bf-fork-src")).at(1), nullptr);
        EXPECT_NE(layout.stream(rv3::StreamKind::Run, *layout.find_run(owner_ord, "bf-rel-child")).at(1), nullptr);
        EXPECT_EQ(layout.stream(rv3::StreamKind::Run, *layout.find_run(owner_ord, "bf-drop")).at(1), nullptr);
    }

    // 6B. SQLite gate + backfill from cleared edges.
    TempDir                      dir;
    const fs::path               db_path = dir.path / "backfill.sqlite";
    HookCleanupGuard             hook_guard{db_path.string()};
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg.restart_frame_k = 2; });
    SQLiteProgramTransitionStore store(db_path.string(), wal_v3_options());

    auto p1 = mv3::first_pub("sq-bf-1", mv3::solo_budget(), 10);
    attach_pending_replacement_checkpoint(p1);
    mv3::attach_initial_lineage(p1);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, p1), ProgramTransitionPublishResult::Published);

    auto p2 = mv3::next_pub(p1, 20);
    attach_completed_replacement_checkpoint(p2);
    mv3::attach_same_generation_lineage(p2, *p1.run_lineage);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, p1.journal_record.id, 1, p2),
              ProgramTransitionPublishResult::Published);

    const auto succ = make_successor_pub(p2, *p1.run_generation, *p2.run_lineage, "sq-bf-2", 30);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, succ), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("sq-bf-drop", mv3::solo_budget(), 40)),
              ProgramTransitionPublishResult::Published);

    sqlite3* db = SqliteStoreShadowAccess::database_handle(store);
    exec_sql(db, "DELETE FROM segment_edge;");
    exec_sql(db, "UPDATE gc_state SET edges_checked = 0;");

    const auto blocked = store.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"sq-bf-drop"}});
    EXPECT_EQ(blocked.status, ProgramTransitionGcStatus::BlockedByUncheckedEdges);
    EXPECT_EQ(blocked.deleted_run_segments, 0U);

    ProgramTransitionGcOptions backfill_opts;
    backfill_opts.retire_run_ids         = {"sq-bf-1", "sq-bf-drop"};
    backfill_opts.backfill_missing_edges = true;
    const auto done                      = store.collect_garbage_sync(mv3::kOwner, backfill_opts);
    EXPECT_EQ(done.status, ProgramTransitionGcStatus::Collected);
    EXPECT_GT(done.backfilled_edges, 0U);
    EXPECT_EQ(done.deleted_run_segments, 1U);
    EXPECT_EQ(query_i64(db, "SELECT edges_checked FROM gc_state;"), 1);
    EXPECT_GT(query_i64(db, "SELECT COUNT(*) FROM segment_edge;"), 0);
    EXPECT_TRUE(store.load_generation_initial_publication_sync(mv3::kOwner, p1.run_lineage->lineage_id(), 1).has_value());

    // 6C. SQLite backfill decodes retired Run segments and protects retired CrossTxRef targets.
    {
        const fs::path               chain_path = dir.path / "backfill-retired-chain.sqlite";
        SQLiteProgramTransitionStore chain_store(chain_path.string(), wal_v3_options());

        const auto make_fork_pub = [&](const ProgramTransitionPublication& src_interrupted,
                                       const std::string&                  fork_run_id,
                                       const RunBudget&                    fork_budget,
                                       std::int64_t                        ts) {
            const auto     src_head   = *chain_store.load_lineage_sync(mv3::kOwner, src_interrupted.run_lineage->lineage_id());
            const json     resume_val = json{{"result", "recorded"}};
            const auto     consumed   = src_interrupted.run_record.pending_effect()->submit(
                "effect-call", "effect-one", resume_val, ts);
            EXPECT_EQ(consumed.disposition, ProgramPendingDisposition::Applied);
            const std::string ckpt_id = src_interrupted.run_record.exact_checkpoint()
                                            ? src_interrupted.run_record.exact_checkpoint()->checkpoint_id
                                            : std::string("checkpoint-1");
            const auto fork_receipt =
                ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                                             std::string(mv3::kOwner), src_interrupted.run_record.run_id(),
                                             src_interrupted.run_record.program_version_id(), ckpt_id,
                                             src_interrupted.run_record.program_version_id(),
                                             ForkCompatibilityStatus::Compatible, {}})
                    .with_initial_resume_binding("effect-call", resume_val);
            auto fork_pub = mv3::with_run_data(mv3::first_pub(fork_run_id, fork_budget, ts),
                                               [&](ProgramRunRecordData& d) {
                                                   d.pending_effect                 = consumed.value;
                                                   d.fork_receipt                   = fork_receipt;
                                                   d.fork_source_run_id             = src_interrupted.run_record.run_id();
                                                   d.fork_source_program_version_id =
                                                       src_interrupted.run_record.program_version_id();
                                                   d.fork_source_checkpoint_id      = ckpt_id;
                                               });
            mv3::attach_initial_lineage(fork_pub);
            fork_pub.migration_plan = MigrationPlan::create(MigrationPlanData{
                mv3::digest('1'), mv3::digest('1'), std::string(mv3::kOwner),
                MigrationCompatibility::ForkCompatible, {}, {}, {}});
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
                src_head.owner_scope(), src_head.lineage_id(), src_head.root_run_id(),
                src_head.active_generation(), src_head.active_generation_id(), src_head.active_run_record_id(),
                src_head.active_journal_head(), rem, src_head.inflight_reservation(), src_head.id(),
                src_head.created_at_ms(), ts, src_head.committed_descendant_budget()});
            return fork_pub;
        };

        auto src_1 = mv3::first_pub("sq-chain-src", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(src_1);
        ASSERT_EQ(chain_store.compare_publish_sync(mv3::kOwner, {}, 1, src_1),
                  ProgramTransitionPublishResult::Published);
        auto src_2 = mv3::interrupted_effect_pub(src_1, 15);
        mv3::attach_same_generation_lineage(src_2, *src_1.run_lineage);
        ASSERT_EQ(chain_store.compare_publish_sync(mv3::kOwner, src_1.journal_record.id, 1, src_2),
                  ProgramTransitionPublishResult::Published);

        const RunBudget mid_budget{10000, 500, 500, 2, 50, 50, 2, 1, 2};
        auto            mid_1 = make_fork_pub(src_2, "sq-chain-mid", mid_budget, 20);
        ASSERT_EQ(chain_store.compare_publish_sync(mv3::kOwner, {}, 1, mid_1),
                  ProgramTransitionPublishResult::Published);
        auto mid_2 = mv3::with_run_data(mv3::next_pub(mid_1, 25),
                                        [](ProgramRunRecordData& d) { d.pending_effect.reset(); });
        mv3::attach_same_generation_lineage(mid_2, *mid_1.run_lineage);
        ASSERT_EQ(chain_store.compare_publish_sync(mv3::kOwner, mid_1.journal_record.id, 1, mid_2),
                  ProgramTransitionPublishResult::Published);
        auto mid_3 = mv3::interrupted_effect_pub(mid_2, 30);
        mv3::attach_same_generation_lineage(mid_3, *mid_2.run_lineage);
        ASSERT_EQ(chain_store.compare_publish_sync(mv3::kOwner, mid_2.journal_record.id, 1, mid_3),
                  ProgramTransitionPublishResult::Published);

        auto leaf_1 = make_fork_pub(mid_3, "sq-chain-leaf", mv3::solo_budget(), 35);
        ASSERT_EQ(chain_store.compare_publish_sync(mv3::kOwner, {}, 1, leaf_1),
                  ProgramTransitionPublishResult::Published);

        // Retire mid while leaf is live -> mid keeps surviving segments without a run_ref.
        const auto mid_retire = chain_store.collect_garbage_sync(
            mv3::kOwner,
            {.retire_run_ids = {"sq-chain-mid"}, .retire_lineage_ids = {mid_1.run_lineage->lineage_id()}});
        EXPECT_EQ(mid_retire.status, ProgramTransitionGcStatus::NothingToCollect);

        sqlite3*           chain_db = SqliteStoreShadowAccess::database_handle(chain_store);
        const std::int64_t src_ord  = query_run_ord(chain_db, "sq-chain-src");
        exec_sql(chain_db, "DELETE FROM segment_edge;");
        exec_sql(chain_db, "UPDATE gc_state SET edges_checked = 0;");

        // Backfill must decode retired sq-chain-mid and resolve sq-chain-src via max_run_seq to protect it.
        const auto src_retire = chain_store.collect_garbage_sync(
            mv3::kOwner,
            {.retire_run_ids = {"sq-chain-src"},
             .retire_lineage_ids = {src_1.run_lineage->lineage_id()},
             .backfill_missing_edges = true});
        EXPECT_EQ(src_retire.status, ProgramTransitionGcStatus::NothingToCollect);
        EXPECT_EQ(query_i64(chain_db, "SELECT edges_checked FROM gc_state;"), 1);
        EXPECT_EQ(query_count_for_run(chain_db, "run_segment", "run_ordinal", src_ord), 2);

        const auto leaf_retire = chain_store.collect_garbage_sync(
            mv3::kOwner,
            {.retire_run_ids = {"sq-chain-leaf"}, .retire_lineage_ids = {leaf_1.run_lineage->lineage_id()}});
        EXPECT_EQ(leaf_retire.status, ProgramTransitionGcStatus::Collected);
        EXPECT_EQ(query_count_for_run(chain_db, "run_segment", "run_ordinal", src_ord), 0);
    }

    // 6D. SQLite backfill refuses fail-closed when a run segment body is corrupt.
    {
        const fs::path               bad_path = dir.path / "backfill-corrupt-body.sqlite";
        SQLiteProgramTransitionStore bad_store(bad_path.string(), wal_v3_options());
        ASSERT_EQ(bad_store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("sq-corrupt", mv3::solo_budget(), 10)),
                  ProgramTransitionPublishResult::Published);

        sqlite3* bad_db = SqliteStoreShadowAccess::database_handle(bad_store);
        exec_sql(bad_db, "DELETE FROM segment_edge;");
        exec_sql(bad_db, "UPDATE gc_state SET edges_checked = 0;");
        exec_sql(bad_db, "UPDATE run_segment SET body = X'DEADBEEF';");

        const auto blocked_corrupt = bad_store.collect_garbage_sync(
            mv3::kOwner, {.retire_run_ids = {"sq-corrupt"}, .backfill_missing_edges = true});
        EXPECT_EQ(blocked_corrupt.status, ProgramTransitionGcStatus::BlockedByUncheckedEdges);
        EXPECT_EQ(blocked_corrupt.deleted_run_segments, 0U);
        EXPECT_EQ(query_i64(bad_db, "SELECT edges_checked FROM gc_state;"), 0);
        EXPECT_EQ(query_i64(bad_db, "SELECT COUNT(*) FROM run_segment;"), 1);
    }
}

// Scenario 7: Orphaned segment beyond ref.sequence is quarantined while active, then swept when released.
TEST(V3GcTest, OrphanedSegmentQuarantineAndSweep) {
    mv3::ScopedSimulatedClock clock;
    TempDir                   dir;
    const fs::path            db_path = dir.path / "quarantine.sqlite";
    SQLiteProgramTransitionStore store(db_path.string(), wal_v3_options());

    const auto pub = mv3::first_pub("r-quarantine", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);

    sqlite3*           db    = SqliteStoreShadowAccess::database_handle(store);
    const std::int64_t r_ord = query_run_ord(db, "r-quarantine");
    exec_sql(db,
             "INSERT INTO run_segment(owner_ordinal, run_ordinal, sequence, header, body, peers) "
             "SELECT owner_ordinal, run_ordinal, 2, header, body, NULL FROM run_segment "
             "WHERE run_ordinal = " +
                 std::to_string(r_ord) + " AND sequence = 1;");

    SqliteV3GcHooks hooks;
    hooks.quarantined_segments.insert(rv3::SegmentKey{rv3::StreamKind::Run, static_cast<std::uint64_t>(r_ord), 2});
    const auto qres = SqliteStoreShadowAccess::collect_garbage_with_hooks(store, mv3::kOwner, {}, hooks);
    EXPECT_EQ(qres.status, ProgramTransitionGcStatus::NothingToCollect);
    EXPECT_EQ(query_count_for_run(db, "run_segment", "run_ordinal", r_ord), 2);

    const auto sres = store.collect_garbage_sync(mv3::kOwner);
    EXPECT_EQ(sres.status, ProgramTransitionGcStatus::Collected);
    EXPECT_EQ(sres.deleted_run_segments, 1U);
    EXPECT_EQ(query_count_for_run(db, "run_segment", "run_ordinal", r_ord), 1);

    const auto loaded = store.load_sync(mv3::kOwner, "r-quarantine");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->journal_head(), pub.journal_record.id);
}

#ifdef NEOGRAPH_V3_GC_TESTS_HAVE_HARNESS
// Scenario 8: SqliteHarnessRecordStore collects v3 garbage, drops kept scopes, and resolves retired runs as nullopt.
TEST(V3GcTest, HarnessStoreCollectsV3GarbageAndDropsKeptScopes) {
    RegistrySnapshotBuilder reg_builder;
    reg_builder.add_reducer(
        ExecutableManifest{{ExecutableKind::Reducer, "gc-reducer", "1.0.0", mv3::digest('8')},
                           EffectMode::Brokered,
                           "attestation:gc",
                           {},
                           {}},
        [](const json&, const json& incoming) { return json(incoming); });
    const RegistrySnapshot reg = std::move(reg_builder).build();

    const json          def = {{"schema_version", SealedCoreDefinition::STORAGE_SCHEMA_VERSION},
                               {"nodes", json{{"main", json{{"type", "gc-node"}}}}}};
    ProgramBundleData   bdata;
    bdata.source_kind                    = SourceKind::CppBuilder;
    bdata.source_hash                    = mv3::digest('1');
    bdata.canonical_program_hash         = mv3::digest('2');
    bdata.compiler_build_id              = "gc-compiler/v1";
    bdata.program_schema_version         = 1;
    bdata.registry_snapshot_fingerprint  = reg.fingerprint();
    bdata.module_dependency_merkle_root  = mv3::digest('3');
    bdata.input_contract                 = {1, json{{"type", "object"}}};
    bdata.output_contract                = {1, json{{"type", "object"}}};
    bdata.orchestration_plan             = {1, json{{"entry", "main"}}};
    bdata.sealed_core_definitions        = {{"main", sealed_core_definition_hash(def), def}};
    bdata.core_plan_identities           = {{"main", mv3::digest('4')}};
    bdata.executable_registry_identities = reg.identities();
    bdata.declared_budget_requirements   = {{"steps", 0, 10}};
    const ProgramBundle bundle(std::move(bdata));

    AdmissionProfileBuilder pbuilder;
    pbuilder.id("gc-profile")
        .semantic_version("1.0.0")
        .registry(reg)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .allow_source_kind(SourceKind::CppBuilder)
        .allow_effect_mode(EffectMode::Brokered);
    const AdmissionProfile profile = std::move(pbuilder).build();

    constexpr std::string_view kHarnessOwner = "tenant-gc";
    const BudgetLimits         ceiling{1000, 100, 100, 1, 10, 100, 1, 1, 1};
    const RunBudget            budget{1000, 100, 100, 1, 10, 100, 1, 1, 1};
    PolicySnapshotBuilder      pol_builder;
    pol_builder.id("gc-policy")
        .semantic_version("1.0.0")
        .owner_scope(std::string(kHarnessOwner))
        .admission_profile(profile)
        .budget_ceiling(ceiling);
    const PolicySnapshot policy = std::move(pol_builder).build();

    const ProgramVersion version(ProgramVersionData(
        bundle.id(), profile, policy, {}, policy.owner_scope(),
        CoreMaterializationReceipt{"gc-compiler/v1", reg.fingerprint(), bundle.core_plan_identities(), {}}));
    const mcp::HarnessProgramArtifactRecord artifact = mcp::HarnessProgramArtifactRecord::create(
        "artifact-gc", policy.owner_scope(), bundle, version,
        mcp::HarnessInvocationTemplate{json{{"request", "gc"}}, budget}, json{{"status", "queued"}});

    const auto make_harness_pub = [&](std::string run_id, std::int64_t ts) {
        auto journal = ProgramJournalRecord::create(
            {{}, run_id, version.id(), bundle.id(), 1, {"root", ContinuationState::Running, 1}, budget, {},
             std::nullopt, ts});
        auto inv = mcp::bind_harness_invocation(
            artifact.invocation_template(), artifact.owner_scope(), version.id(), run_id, "trace-gc");
        inv.budget = budget;
        ProgramRunRecordData rdata;
        rdata.owner_scope         = std::string(kHarnessOwner);
        rdata.run_id              = run_id;
        rdata.program_version_id  = version.id();
        rdata.bundle_id           = bundle.id();
        rdata.binding_fingerprint = mv3::digest('6');
        rdata.invocation          = std::move(inv);
        rdata.continuation        = journal.continuation;
        rdata.remaining_budget    = journal.remaining_budget;
        rdata.journal_head        = journal.id;
        rdata.event_sequence      = 1;
        rdata.created_at_ms       = ts;
        rdata.updated_at_ms       = ts;

        ProgramEvent ev;
        ev.sequence           = 1;
        ev.timestamp_ms       = ts;
        ev.run_id             = run_id;
        ev.program_version_id = version.id();
        ev.bundle_id          = bundle.id();
        ev.operation_id       = "root";
        ev.core_generation_id = mv3::digest('4');
        ev.core_run_id        = program_root_core_thread_id(run_id, mv3::digest('4'));
        ev.trace_id           = "trace-gc";
        ev.attempt            = 1;
        ev.kind               = ProgramEventKind::Started;
        ev.payload            = ProgramStartedEvent{budget};

        ProgramTransitionPublication pub{
            ProgramRunRecord::create(std::move(rdata)), std::move(journal), {ProgramEvent::create(std::move(ev))}, {}};
        mv3::attach_initial_lineage(pub);
        return pub;
    };

    TempDir        dir;
    const fs::path db_path = dir.path / "harness-gc.sqlite";
    auto           store   = std::make_shared<mcp::SqliteHarnessRecordStore>(db_path.string());

    mcp::HarnessBoundedProgramStore bounded(
        store, artifact.artifact_id(), artifact.owner_scope(), artifact.invocation_template(), artifact.projection());
    bounded.publish_admitted_sync(bundle, version);
    test_support::TransitionStoreHandle ts =
        mcp::require_harness_program_adapter_store(store)->bind_program_transitions(artifact);

    const auto p_retire = make_harness_pub("h-retire", 10);
    const auto p_keep   = make_harness_pub("h-keep", 20);
    ASSERT_EQ(ts->compare_publish(kHarnessOwner, {}, 1, p_retire), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(ts->compare_publish(kHarnessOwner, {}, 1, p_keep), ProgramTransitionPublishResult::Published);

    ASSERT_TRUE(store->resolve_program_run(kHarnessOwner, "h-retire").has_value());
    ASSERT_TRUE(store->resolve_program_run(kHarnessOwner, "h-keep").has_value());
    EXPECT_GT(mcp::detail::SqliteHarnessV3Access::v3_codec(*store).scope_stats().kept_streams, 0U);

    const auto gc = store->collect_program_garbage(
        kHarnessOwner,
        {.retire_run_ids = {"h-retire"}, .retire_lineage_ids = {p_retire.run_lineage->lineage_id()}});
    EXPECT_EQ(gc.status, ProgramTransitionGcStatus::Collected);
    EXPECT_GT(gc.deleted_run_segments, 0U);
    EXPECT_GT(gc.deleted_lineage_segments, 0U);
    EXPECT_EQ(mcp::detail::SqliteHarnessV3Access::v3_codec(*store).scope_stats().kept_streams, 0U);
    EXPECT_EQ(mcp::detail::SqliteHarnessV3Access::v3_codec(*store).scope_stats().kept_bytes, 0U);

    EXPECT_FALSE(store->resolve_program_run(kHarnessOwner, "h-retire").has_value());
    const auto kept = store->resolve_program_run(kHarnessOwner, "h-keep");
    ASSERT_TRUE(kept.has_value());
    EXPECT_EQ(kept->run_record().run_id(), "h-keep");

    // Collected v3 run alias is pruned so the same run_id can be republished cleanly.
    sqlite3*          db               = store->connection_for_testing();
    const std::string retire_alias_id  = "program/" + std::to_string(kHarnessOwner.size()) + "/" +
                                        std::string(kHarnessOwner) + "/8/h-retire";
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM neograph_harness_runs WHERE run_id = '" + retire_alias_id + "';"), 0);
    ASSERT_EQ(ts->compare_publish(kHarnessOwner, {}, 1, make_harness_pub("h-retire", 30)),
              ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(store->resolve_program_run(kHarnessOwner, "h-retire").has_value());

    // Non-empty legacy journal_head in neograph_harness_runs blocks v3 GC.
    exec_sql(db,
             "INSERT INTO neograph_harness_runs("
             "run_id, artifact_id, revision_digest, protocol_version, profile, status, "
             "source_run_id, source_checkpoint_id, owner_scope, bundle_id, program_version_id, "
             "program_run_id, journal_head, program_publication_json, record_json, updated_at_ms) "
             "VALUES('program/legacy-v2', 'artifact-gc', 'rev', 'program-v1', 'prof', 'running', "
             "'', '', 'tenant-gc', 'b', 'v', 'r', 'sha256:v2-live', '{}', '{}', 1);");
    const auto blocked = store->collect_program_garbage(
        kHarnessOwner,
        {.retire_run_ids = {"h-keep"}, .retire_lineage_ids = {p_keep.run_lineage->lineage_id()}});
    EXPECT_EQ(blocked.status, ProgramTransitionGcStatus::BlockedByLegacyWriter);
    EXPECT_EQ(blocked.deleted_run_segments, 0U);
}
#endif

TEST(V3GcTest, InMemoryStoreGcGatesV2CollectsRetiredV3AndDropsCaches) {
    // 1. Format-2 in-memory stores refuse GC without touching any stored records.
    {
        InMemoryStoreShadowAccess::InternalOptions wf2_opts;
        wf2_opts.write_format = 2;
        auto wf2              = InMemoryStoreShadowAccess::make_store(wf2_opts);
        ASSERT_EQ(wf2.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("mem-v2", mv3::solo_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
        const auto blocked = wf2.collect_garbage_sync(mv3::kOwner, {.retire_run_ids = {"mem-v2"}});
        EXPECT_EQ(blocked.status, ProgramTransitionGcStatus::BlockedByLegacyWriter);
        EXPECT_EQ(blocked.deleted_run_segments, 0U);
        EXPECT_TRUE(wf2.load_sync(mv3::kOwner, "mem-v2").has_value());

        auto shadow_wf2 = InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{true});
        EXPECT_EQ(shadow_wf2.collect_garbage_sync(mv3::kOwner, {}).status,
                  ProgramTransitionGcStatus::BlockedByLegacyWriter);
    }

    // 2. Format-3 authoritative store collects retired runs, clears kept scopes & own_head_hint, and leaves active runs intact.
    InMemoryStoreShadowAccess::InternalOptions opts;
    opts.write_format = 3;
    auto store        = InMemoryStoreShadowAccess::make_store(opts);

    EXPECT_EQ(store.collect_garbage_sync("unknown-owner", {}).status,
              ProgramTransitionGcStatus::NothingToCollect);

    auto p_keep   = mv3::first_pub("mem-keep", mv3::solo_budget(), 10);
    auto p_retire = mv3::first_pub("mem-retire", mv3::solo_budget(), 20);
    mv3::attach_initial_lineage(p_retire);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, p_keep), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, p_retire), ProgramTransitionPublishResult::Published);

    ASSERT_TRUE(store.own_head_hint(mv3::kOwner, "mem-keep").has_value());
    ASSERT_TRUE(store.own_head_hint(mv3::kOwner, "mem-retire").has_value());
    EXPECT_GT(InMemoryStoreShadowAccess::storage(store).codec().scope_stats().kept_streams, 0U);

    const auto gc = store.collect_garbage_sync(
        mv3::kOwner,
        {.retire_run_ids = {"mem-retire"}, .retire_lineage_ids = {p_retire.run_lineage->lineage_id()}});
    EXPECT_EQ(gc.status, ProgramTransitionGcStatus::Collected);
    EXPECT_GT(gc.deleted_run_segments, 0U);
    EXPECT_GT(gc.deleted_lineage_segments, 0U);
    EXPECT_FALSE(store.own_head_hint(mv3::kOwner, "mem-keep").has_value());
    EXPECT_FALSE(store.own_head_hint(mv3::kOwner, "mem-retire").has_value());
    EXPECT_EQ(InMemoryStoreShadowAccess::storage(store).codec().scope_stats().kept_streams, 0U);
    EXPECT_FALSE(store.load_sync(mv3::kOwner, "mem-retire").has_value());
    EXPECT_TRUE(store.load_sync(mv3::kOwner, "mem-keep").has_value());
    const auto p_keep2 = mv3::next_pub(p_keep, 30);
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, p_keep.journal_record.id, 1, p_keep2),
              ProgramTransitionPublishResult::Published);
}

}  // namespace
}  // namespace neograph::program::detail::sqlite_v3
