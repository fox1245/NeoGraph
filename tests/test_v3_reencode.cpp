#include "fixtures/unique_temp_dir.h"
#include "fixtures/v3_reencode_fixtures.h"

#include "memory_v3_codec.h"
#include "record_v3_error.h"
#include "record_v3_tuple.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_store_shadow.h"
#include "v3_v2_reencode_planner.h"

#include <neograph/program/sqlite_transition_store.h>
#include <neograph/program/transition_store.h>

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace neograph::program {
namespace {

using namespace v3_reencode_test;
using graph::test_support::UniqueTempDir;

SQLiteProgramTransitionStore::Options make_opts(std::int64_t write_format) {
    SQLiteProgramTransitionStore::Options opts;
    opts.write_format = write_format;
    return opts;
}

void exec_sql(sqlite3* db, const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        const std::string msg = err ? err : sqlite3_errmsg(db);
        sqlite3_free(err);
        throw std::runtime_error("SQLite exec failed (" + std::string(sql) + "): " + msg);
    }
}

void exec_sql_text(sqlite3* db, const char* sql, std::vector<std::string_view> params) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    for (std::size_t i = 0; i < params.size(); ++i) {
        sqlite3_bind_text(stmt, static_cast<int>(i + 1), params[i].data(), static_cast<int>(params[i].size()),
                          SQLITE_TRANSIENT);
    }
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(db));
}

std::int64_t query_i64(sqlite3* db, const std::string& sql, std::vector<std::string_view> params = {}) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    for (std::size_t i = 0; i < params.size(); ++i) {
        sqlite3_bind_text(stmt, static_cast<int>(i + 1), params[i].data(), static_cast<int>(params[i].size()),
                          SQLITE_TRANSIENT);
    }
    std::int64_t val = 0;
    const int    rc  = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        val = sqlite3_column_int64(stmt, 0);
    } else if (rc != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    sqlite3_finalize(stmt);
    return val;
}

std::vector<std::string> query_strings(sqlite3* db, const std::string& sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    std::vector<std::string> out;
    while (true) {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            out.emplace_back(txt ? txt : "");
        } else if (rc == SQLITE_DONE) {
            break;
        } else {
            sqlite3_finalize(stmt);
            throw std::runtime_error(sqlite3_errmsg(db));
        }
    }
    sqlite3_finalize(stmt);
    return out;
}

struct ReencodedStreamRow {
    std::int64_t head_sequence = 0;
    std::optional<std::int64_t> initial_sequence;
};

std::optional<ReencodedStreamRow> lookup_reencoded_stream(sqlite3* db, std::string_view owner, int stream_kind,
                                                          std::string_view subject_table, std::string_view subject_col,
                                                          std::string_view subject_id) {
    const std::string sql =
        "SELECT rs.head_sequence, rs.initial_sequence "
        "FROM main.reencoded_stream rs "
        "JOIN main.owner o ON o.ordinal = rs.owner_ordinal "
        "JOIN main." +
        std::string(subject_table) +
        " s ON s.owner_ordinal = o.ordinal AND s.ordinal = rs.subject_ordinal "
        "WHERE o.owner_scope = ?1 AND rs.stream_kind = ?2 AND s." +
        std::string(subject_col) + " = ?3;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    sqlite3_bind_text(stmt, 1, owner.data(), static_cast<int>(owner.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, stream_kind);
    sqlite3_bind_text(stmt, 3, subject_id.data(), static_cast<int>(subject_id.size()), SQLITE_TRANSIENT);
    std::optional<ReencodedStreamRow> out;
    const int                         rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        ReencodedStreamRow row;
        row.head_sequence = sqlite3_column_int64(stmt, 0);
        if (sqlite3_column_type(stmt, 1) != SQLITE_NULL) {
            row.initial_sequence = sqlite3_column_int64(stmt, 1);
        }
        out = row;
    } else if (rc != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    sqlite3_finalize(stmt);
    return out;
}

void assert_all_16_v2_tables_empty_for_owner(sqlite3* db, std::string_view owner) {
    const auto all_tables =
        query_strings(db, "SELECT name FROM sqlite_master WHERE type='table' AND name LIKE 'program_%' ORDER BY 1;");
    std::vector<std::string> tables;
    for (const auto& t : all_tables) {
        if (t != "program_child_relation_migration_v1") tables.push_back(t);
    }
    ASSERT_EQ(tables.size(), 16U);
    for (const auto& t : tables) {
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main." + t + " WHERE owner_scope = ?1;", {owner}), 0)
            << "Remaining v2 rows in table " << t << " for owner " << owner;
    }
}

void insert_synthetic_v2_zero_child_closed_relation(sqlite3* db, std::string_view owner,
                                                    std::string_view parent_run_id,
                                                    std::string_view closed_by_journal_id, std::uint64_t epoch) {
    const auto head = ProgramChildRelationHead::create(
        {std::string(owner), std::string(parent_run_id), epoch, 0, 0, RunBudget{}, true,
         std::string(closed_by_journal_id)});
    const std::string bytes = head.serialize_canonical();
    sqlite3_stmt*     stmt  = nullptr;
    const char*       sql =
        "INSERT INTO main.program_child_relation_heads_v1(owner_scope, parent_run_id, head_bytes) "
        "VALUES(?1, ?2, ?3);";
    ASSERT_EQ(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr), SQLITE_OK);
    sqlite3_bind_text(stmt, 1, owner.data(), static_cast<int>(owner.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, parent_run_id.data(), static_cast<int>(parent_run_id.size()), SQLITE_TRANSIENT);
    sqlite3_bind_blob(stmt, 3, bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
    sqlite3_finalize(stmt);
}

TEST(SqliteV3ReencodeTest, Full23MethodParity16TableCleanupAndPostReencodeForkReplay) {
    UniqueTempDir dir("sqlite-reencode-parity-");
    const std::string db_path = dir.file("store.db");

    std::vector<ReadCoordinates> all_coords;
    {
        SQLiteProgramTransitionStore v2_store(db_path, make_opts(2));
        sqlite3* raw_v2 = detail::SqliteStoreShadowAccess::database_handle(v2_store);
        detail::SqliteStoreShadowAccess::register_writer_generation(raw_v2);

        all_coords.push_back(populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "solo-n3"));
        all_coords.push_back(populate_solo_rich_archival(v2_store, "owner-a", "solo-rich"));

        const auto two_gen = populate_two_gen_lineage(v2_store, "owner-a", "lin-r1", "lin-r2");
        all_coords.push_back(two_gen.first);
        all_coords.push_back(two_gen.second);

        all_coords.push_back(populate_adopted_s_init_gt1_run(v2_store, "owner-a", "adopt-r1"));

        for (const auto& c : populate_closed_relation_family(v2_store, "owner-a", "rel-p1", {"rel-p1-c1"})) {
            all_coords.push_back(c);
        }
        for (const auto& c :
             populate_closed_relation_family(v2_store, "owner-a", "rel-pn", {"rel-pn-c1", "rel-pn-c2", "rel-pn-c3"})) {
            all_coords.push_back(c);
        }
        for (const auto& c :
             populate_fork_and_replay_chain(v2_store, "owner-a", "fk-src", "fk-tgt", "fk-replay")) {
            all_coords.push_back(c);
        }

        // 0-child closed relations: epoch=1 (1 segment {1}, no reencoded_stream) and epoch=2 (reencoded_stream)
        auto       zero_rel_e1 = populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "rel-zero-e1");
        const auto zero_e1_j   = v2_store.latest_sync("owner-a", "rel-zero-e1");
        ASSERT_TRUE(zero_e1_j.has_value());
        insert_synthetic_v2_zero_child_closed_relation(raw_v2, "owner-a", "rel-zero-e1", zero_e1_j->id, 1);
        all_coords.push_back(zero_rel_e1);

        auto       zero_rel_e2 = populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "rel-zero-e2");
        const auto zero_e2_j   = v2_store.latest_sync("owner-a", "rel-zero-e2");
        ASSERT_TRUE(zero_e2_j.has_value());
        insert_synthetic_v2_zero_child_closed_relation(raw_v2, "owner-a", "rel-zero-e2", zero_e2_j->id, 2);
        all_coords.push_back(zero_rel_e2);

        // Multi-seq N=3 finished lineage source specifically for post-reencode native v3 fork/replay test
        auto src_multi = populate_adopted_s_init_gt1_run(v2_store, "owner-a", "reenc-fork-src");
        all_coords.push_back(src_multi);

        // Refusal when write_format == 2
        const auto refused = v2_store.reencode_finished_legacy_sync("owner-a");
        EXPECT_EQ(refused.status, ProgramTransitionLegacyReencodeStatus::RequiresCurrentWriteFormat);
        EXPECT_EQ(refused.reencoded_runs, 0U);
        EXPECT_EQ(refused.reencoded_lineages, 0U);
        EXPECT_EQ(refused.reencoded_relations, 0U);
        EXPECT_GT(query_i64(raw_v2, "SELECT COUNT(*) FROM main.program_transition_run_heads_v2;"), 0);
    }

    // Capture pure v2 baseline via write_format=2 reopened reader
    std::vector<Snapshot23> pre_snapshots;
    {
        SQLiteProgramTransitionStore v2_reader(db_path, make_opts(2));
        for (const auto& q : all_coords) pre_snapshots.push_back(capture_all_23(v2_reader, "owner-a", q));
    }

    // Reopen with write_format = 3 and re-encode everything
    {
        SQLiteProgramTransitionStore v3_store(db_path, make_opts(3));
        const auto res = v3_store.reencode_finished_legacy_sync("owner-a");
        EXPECT_EQ(res.status, ProgramTransitionLegacyReencodeStatus::Completed) << res.detail;
        EXPECT_EQ(res.remaining_units, 0U);
        EXPECT_GT(res.reencoded_runs, 0U);
        EXPECT_GT(res.reencoded_lineages, 0U);
        EXPECT_GE(res.reencoded_relations, 3U);
        EXPECT_EQ(res.skipped_live_runs, 0U);
        EXPECT_EQ(res.skipped_live_lineages, 0U);
        EXPECT_EQ(res.skipped_open_relations, 0U);
        EXPECT_EQ(res.skipped_seeded_streams, 0U);

        sqlite3* raw_v3 = detail::SqliteStoreShadowAccess::database_handle(v3_store);
        assert_all_16_v2_tables_empty_for_owner(raw_v3, "owner-a");

        // All from_v2 flags cleared
        EXPECT_EQ(query_i64(raw_v3,
                            "SELECT COUNT(*) FROM main.run_ref rr JOIN main.owner o ON o.ordinal=rr.owner_ordinal "
                            "WHERE o.owner_scope='owner-a' AND rr.from_v2 != 0;"),
                  0);
        EXPECT_EQ(query_i64(raw_v3,
                            "SELECT COUNT(*) FROM main.lineage_ref lr JOIN main.owner o ON o.ordinal=lr.owner_ordinal "
                            "WHERE o.owner_scope='owner-a' AND lr.from_v2 != 0;"),
                  0);
        EXPECT_EQ(query_i64(raw_v3,
                            "SELECT COUNT(*) FROM main.relation_ref rl JOIN main.owner o ON o.ordinal=rl.owner_ordinal "
                            "WHERE o.owner_scope='owner-a' AND rl.from_v2 != 0;"),
                  0);

        // Verify reencoded_stream metadata rows
        EXPECT_FALSE(lookup_reencoded_stream(raw_v3, "owner-a", 2, "run", "run_id", "rel-zero-e1").has_value());
        const auto solo_n3_meta = lookup_reencoded_stream(raw_v3, "owner-a", 1, "run", "run_id", "solo-n3");
        ASSERT_TRUE(solo_n3_meta.has_value());
        EXPECT_EQ(solo_n3_meta->head_sequence, 3);
        EXPECT_FALSE(solo_n3_meta->initial_sequence.has_value());

        const auto adopt_meta = lookup_reencoded_stream(raw_v3, "owner-a", 1, "run", "run_id", "adopt-r1");
        ASSERT_TRUE(adopt_meta.has_value());
        EXPECT_EQ(adopt_meta->head_sequence, 8);
        ASSERT_TRUE(adopt_meta->initial_sequence.has_value());
        EXPECT_EQ(*adopt_meta->initial_sequence, 3);

        const auto rel_zero_meta =
            lookup_reencoded_stream(raw_v3, "owner-a", 2, "run", "run_id", "rel-zero-e2");
        ASSERT_TRUE(rel_zero_meta.has_value());
        EXPECT_EQ(rel_zero_meta->head_sequence, 2);

        // Warm 23-method parity
        for (std::size_t i = 0; i < all_coords.size(); ++i) {
            expect_parity_23(pre_snapshots[i], capture_all_23(v3_store, "owner-a", all_coords[i]),
                             "warm:" + all_coords[i].run_id);
        }

        // Idempotent second call
        const auto again = v3_store.reencode_finished_legacy_sync("owner-a");
        EXPECT_EQ(again.status, ProgramTransitionLegacyReencodeStatus::NothingToReencode);
    }

    // Fresh cold reopen with write_format = 3
    {
        SQLiteProgramTransitionStore v3_cold(db_path, make_opts(3));
        for (std::size_t i = 0; i < all_coords.size(); ++i) {
            expect_parity_23(pre_snapshots[i], capture_all_23(v3_cold, "owner-a", all_coords[i]),
                             "cold:" + all_coords[i].run_id);
        }

        // Post-reencode native v3 fork rejection (Completed source) + native v3 recorded replay referencing
        // N=8 S_init=3 re-encoded source run (mutates reenc-fork-src lineage head in v3 after parity check).
        verify_post_reencode_native_v3_fork_and_replay(v3_cold, "owner-a", "reenc-fork-src", "post-fork", "post-rep");
    }

    {
        SQLiteProgramTransitionStore v3_post_cold(db_path, make_opts(3));
        EXPECT_FALSE(v3_post_cold.load_sync("owner-a", "post-fork").has_value());
        EXPECT_TRUE(v3_post_cold.load_sync("owner-a", "post-rep").has_value());
    }
}

TEST(SqliteV3ReencodeTest, ProtectionInvariantsMultiPassUnblockingAndOwnerIsolation) {
    UniqueTempDir dir("sqlite-reencode-protect-");
    const std::string db_path = dir.file("store.db");

    {
        SQLiteProgramTransitionStore v2_store(db_path, make_opts(2));
        // Live runs: Running, Interrupted, AmbiguousEffect, Leased
        auto live_running = make_start("owner-a", "live-run", make_budget(), 10);
        attach_initial_lineage(live_running);
        publish_checked(v2_store, "owner-a", {}, live_running);

        auto live_int = make_start("owner-a", "live-int", make_budget(), 10);
        const auto await_in = make_awaiting_input("await-live-int");
        auto j_int    = ProgramJournalRecord::create(
            {live_int.journal_record.id, "live-int", digest('1'), digest('2'), 2,
             {"root", ContinuationState::Interrupted, 1}, make_budget(), {}, make_checkpoint("live-int"), 20});
        auto d_int             = copy_run_data(live_int.run_record);
        d_int.continuation     = j_int.continuation;
        d_int.journal_head     = j_int.id;
        d_int.exact_checkpoint = make_checkpoint("live-int");
        d_int.pending_input    = await_in;
        d_int.event_sequence   = 2;
        ProgramResultData res_int;
        res_int.status             = ProgramTerminalStatus::Interrupted;
        res_int.run_id             = "live-int";
        res_int.program_version_id = digest('1');
        res_int.bundle_id          = digest('2');
        res_int.attempt            = 1;
        res_int.remaining_budget   = make_budget();
        res_int.checkpoint         = make_checkpoint("live-int");
        res_int.interrupt          = ProgramInterrupt{"main", await_in.core_interrupt_value(), await_in, std::nullopt};
        d_int.terminal_result      = ProgramResult::create(std::move(res_int));
        publish_checked(v2_store, "owner-a", {}, live_int);
        publish_checked(v2_store, "owner-a", live_int.journal_record.id,
                        {ProgramRunRecord::create(std::move(d_int)),
                         j_int,
                         {make_event("live-int", 2, ProgramEventKind::Terminal,
                                     ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 20)},
                         {}});

        auto live_amb = make_start("owner-a", "live-amb", make_budget(), 10);
        ProgramPendingEffectData amb_d;
        amb_d.operation_id         = "root";
        amb_d.call_id              = "amb-call";
        amb_d.effect_id            = "amb-ef";
        amb_d.result_schema        = {{"type", "object"}, {"additionalProperties", true}};
        amb_d.payload              = {{"tag", 1}};
        amb_d.expires_at_unix_ms   = 50000;
        amb_d.effect_mode          = EffectMode::Brokered;
        amb_d.idempotency          = ProgramEffectIdempotency::NonIdempotent;
        amb_d.core_node            = "main";
        amb_d.core_interrupt_value = {{"tag", 1}};
        amb_d.state                = ProgramPendingState::Ambiguous;
        ProgramPendingEffect amb_eff(std::move(amb_d));
        auto j_amb    = ProgramJournalRecord::create(
            {live_amb.journal_record.id, "live-amb", digest('1'), digest('2'), 2,
             {"root", ContinuationState::AmbiguousEffect, 1}, make_budget(), {}, make_checkpoint("live-amb"), 20});
        auto d_amb            = copy_run_data(live_amb.run_record);
        d_amb.continuation    = j_amb.continuation;
        d_amb.journal_head    = j_amb.id;
        d_amb.exact_checkpoint = make_checkpoint("live-amb");
        d_amb.pending_effect  = amb_eff;
        d_amb.event_sequence  = 2;
        d_amb.effect_sequence = 1;
        ProgramResultData res_amb;
        res_amb.status             = ProgramTerminalStatus::AmbiguousEffect;
        res_amb.run_id             = "live-amb";
        res_amb.program_version_id = digest('1');
        res_amb.bundle_id          = digest('2');
        res_amb.attempt            = 1;
        res_amb.remaining_budget   = make_budget();
        res_amb.checkpoint         = make_checkpoint("live-amb");
        res_amb.interrupt          = ProgramInterrupt{"main", amb_eff.core_interrupt_value(), std::nullopt, amb_eff};
        d_amb.terminal_result      = ProgramResult::create(std::move(res_amb));
        publish_checked(v2_store, "owner-a", {}, live_amb);
        publish_checked(v2_store, "owner-a", live_amb.journal_record.id,
                        {ProgramRunRecord::create(std::move(d_amb)),
                         j_amb,
                         {make_event("live-amb", 2, ProgramEventKind::Terminal,
                                     ProgramTerminalEvent{ProgramTerminalStatus::AmbiguousEffect}, 20)},
                         {{1, amb_eff}}});

        // Leased run
        auto leased_start = make_start("owner-a", "live-leased", make_budget(), 10);
        ProgramExecutionLease lease(ProgramExecutionLeaseData{
            "owner-a", "live-leased", 1, digest('1'), digest('2'), "main", digest('4'),
            program_root_core_thread_id("live-leased", digest('4')), digest('6'), 10, 10010});
        ASSERT_EQ(v2_store.compare_publish_execution_sync("owner-a", {}, 1, leased_start, std::nullopt, lease),
                  ProgramTransitionPublishResult::Published);

        // Open child relation (Dispatched child, open head)
        const auto child_grant = make_budget();
        auto       op_parent   = make_start("owner-a", "open-rel-parent", make_budget(0, 1, 2), 10);
        attach_initial_lineage(op_parent);
        publish_checked(v2_store, "owner-a", {}, op_parent);
        auto op_child = make_start("owner-a", "open-rel-child", child_grant, 20, digest('5'), digest('6'),
                                   false, "open-rel-parent", 1);
        op_child.child_relations = ProgramChildRelationPart{};
        op_child.child_relations->spawn = ProgramChildRelationSpawn{
            "open-rel-parent", 1,
            {"open-rel-child", digest('7'), "link-oc",
             ProgramPersistedInvocation{json::object(), child_grant, "trace-oc", "open-rel-parent", 1},
             ProgramChildState::Dispatched, std::nullopt, 0}};
        publish_checked(v2_store, "owner-a", {}, op_child);

        // Finished closed relation + finished runs ready to unblock in multiple passes
        (void)populate_closed_relation_family(v2_store, "owner-a", "ready-p", {"ready-c1", "ready-c2"});

        // Seeded v3 candidate prepared in v2
        auto seed_start = make_start("owner-a", "seeded-run", make_budget(), 10);
        publish_checked(v2_store, "owner-a", {}, seed_start);

        // Different owner-b finished run
        (void)populate_solo_zero_archival_multi_seq(v2_store, "owner-b", "ob-run");
    }

    // Open in write_format=3 and make `seeded-run` transition into v3 with from_v2=1, then finish it
    {
        SQLiteProgramTransitionStore v3_store(db_path, make_opts(3));
        const auto                   s_cur = v3_store.load_run_publication_head_sync("owner-a", "seeded-run");
        ASSERT_TRUE(s_cur.has_value());
        const auto s_end = make_terminal_next(
            {s_cur->run_record, s_cur->journal_record, {}, {}}, 40, ContinuationState::Completed, false);
        publish_checked(v3_store, "owner-a", s_cur->journal_record.id, s_end);

        ProgramTransitionLegacyReencodeOptions opt;
        opt.migration_name = "protect-mp";
        opt.max_units      = 2;
        const auto res1    = v3_store.reencode_finished_legacy_sync("owner-a", opt);
        EXPECT_EQ(res1.status, ProgramTransitionLegacyReencodeStatus::PartialProgress) << res1.detail;
        EXPECT_EQ(res1.reencoded_runs, 2U);      // ready-p (Lineage), ready-c1 (SoloRun)
        EXPECT_EQ(res1.reencoded_lineages, 1U);  // ready-p lineage
        EXPECT_EQ(res1.reencoded_relations, 0U);
        EXPECT_EQ(res1.remaining_units, 2U);     // ready-c2, ready-p relation
        EXPECT_EQ(res1.pass_count, 1U);
        EXPECT_EQ(res1.skipped_live_runs, 4U);       // live-int, live-amb, live-leased, open-rel-child
        EXPECT_EQ(res1.skipped_live_lineages, 2U);   // live-run, open-rel-parent
        EXPECT_EQ(res1.skipped_open_relations, 1U);  // open-rel-parent
        EXPECT_EQ(res1.skipped_seeded_streams, 1U);  // seeded-run (from_v2=1)

        opt.max_units   = 0;
        const auto res2 = v3_store.reencode_finished_legacy_sync("owner-a", opt);
        EXPECT_EQ(res2.status, ProgramTransitionLegacyReencodeStatus::PartialProgress) << res2.detail;
        EXPECT_EQ(res2.reencoded_runs, 1U);      // ready-c2
        EXPECT_EQ(res2.reencoded_lineages, 0U);
        EXPECT_EQ(res2.reencoded_relations, 1U); // ready-p closed relation unblocked against native v3 children
        EXPECT_EQ(res2.remaining_units, 0U);
        EXPECT_EQ(res2.pass_count, 2U);
        EXPECT_EQ(res2.skipped_live_runs, 4U);
        EXPECT_EQ(res2.skipped_live_lineages, 2U);
        EXPECT_EQ(res2.skipped_open_relations, 1U);
        EXPECT_EQ(res2.skipped_seeded_streams, 1U);

        const auto res3 = v3_store.reencode_finished_legacy_sync("owner-a", opt);
        EXPECT_EQ(res3.status, ProgramTransitionLegacyReencodeStatus::NothingToReencode) << res3.detail;
        EXPECT_EQ(res3.reencoded_runs, 0U);
        EXPECT_EQ(res3.remaining_units, 0U);
        EXPECT_EQ(res3.skipped_live_runs, 4U);
        EXPECT_EQ(res3.skipped_live_lineages, 2U);
        EXPECT_EQ(res3.skipped_open_relations, 1U);
        EXPECT_EQ(res3.skipped_seeded_streams, 1U);

        sqlite3* raw = detail::SqliteStoreShadowAccess::database_handle(v3_store);
        // owner-b untouched
        EXPECT_EQ(query_i64(raw, "SELECT COUNT(*) FROM main.program_transition_run_heads_v2 WHERE owner_scope='owner-b';"),
                  1);
        EXPECT_EQ(query_i64(raw, "SELECT COUNT(*) FROM main.program_transition_run_heads_v2 "
                                 "WHERE owner_scope='owner-a' AND run_id='ready-p';"),
                  0);
        // live & seeded intact
        EXPECT_TRUE(v3_store.load_sync("owner-a", "live-run").has_value());
        EXPECT_TRUE(v3_store.load_sync("owner-a", "live-leased").has_value());
        EXPECT_TRUE(v3_store.load_sync("owner-a", "seeded-run").has_value());
        EXPECT_TRUE(v3_store.load_sync("owner-b", "ob-run").has_value());
    }
}

TEST(SqliteV3ReencodeTest, MaxUnitsBatchingMigrationStateAndResume) {
    UniqueTempDir dir("sqlite-reencode-batch-");
    const std::string db_path = dir.file("store.db");
    std::vector<ReadCoordinates> coords;
    {
        SQLiteProgramTransitionStore v2_store(db_path, make_opts(2));
        for (int i = 0; i < 12; ++i) {
            coords.push_back(populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "batch-" + std::to_string(i)));
        }
    }
    std::vector<Snapshot23> pre;
    {
        SQLiteProgramTransitionStore v2_reader(db_path, make_opts(2));
        for (const auto& q : coords) pre.push_back(capture_all_23(v2_reader, "owner-a", q));
    }

    SQLiteProgramTransitionStore v3_store(db_path, make_opts(3));
    sqlite3*                     raw = detail::SqliteStoreShadowAccess::database_handle(v3_store);

    ProgramTransitionLegacyReencodeOptions opt;
    opt.migration_name = "batch-m1";
    opt.max_units      = 5;
    const auto r1      = v3_store.reencode_finished_legacy_sync("owner-a", opt);
    EXPECT_EQ(r1.status, ProgramTransitionLegacyReencodeStatus::PartialProgress);
    EXPECT_EQ(r1.reencoded_runs, 5U);
    EXPECT_EQ(r1.remaining_units, 7U);
    EXPECT_EQ(query_i64(raw, "SELECT status FROM main.migration_state WHERE owner_scope='owner-a' AND migration_name='batch-m1';"), 0);
    EXPECT_EQ(query_i64(raw, "SELECT reencoded_runs FROM main.migration_state WHERE owner_scope='owner-a' AND migration_name='batch-m1';"), 5);

    const auto r2 = v3_store.reencode_finished_legacy_sync("owner-a", opt);
    EXPECT_EQ(r2.status, ProgramTransitionLegacyReencodeStatus::PartialProgress);
    EXPECT_EQ(r2.reencoded_runs, 5U);
    EXPECT_EQ(r2.remaining_units, 2U);
    EXPECT_EQ(query_i64(raw, "SELECT reencoded_runs FROM main.migration_state WHERE owner_scope='owner-a' AND migration_name='batch-m1';"), 10);

    opt.max_units = 0;
    const auto r3 = v3_store.reencode_finished_legacy_sync("owner-a", opt);
    EXPECT_EQ(r3.status, ProgramTransitionLegacyReencodeStatus::Completed);
    EXPECT_EQ(r3.reencoded_runs, 2U);
    EXPECT_EQ(r3.remaining_units, 0U);
    EXPECT_EQ(query_i64(raw, "SELECT status FROM main.migration_state WHERE owner_scope='owner-a' AND migration_name='batch-m1';"), 1);
    EXPECT_EQ(query_i64(raw, "SELECT reencoded_runs FROM main.migration_state WHERE owner_scope='owner-a' AND migration_name='batch-m1';"), 12);

    assert_all_16_v2_tables_empty_for_owner(raw, "owner-a");
    for (std::size_t i = 0; i < coords.size(); ++i) {
        expect_parity_23(pre[i], capture_all_23(v3_store, "owner-a", coords[i]), coords[i].run_id);
    }
}

TEST(SqliteV3ReencodeTest, PostReencodeSlice16GcCleansReencodedStream) {
    UniqueTempDir dir("sqlite-reencode-gc-");
    const std::string db_path = dir.file("store.db");
    ReadCoordinates   adopt_q, rel_p_q, survive_q;
    std::string       rel_c_id = "gc-rel-c1";
    {
        SQLiteProgramTransitionStore v2_store(db_path, make_opts(2));
        adopt_q   = populate_adopted_s_init_gt1_run(v2_store, "owner-a", "gc-adopt");
        auto fam  = populate_closed_relation_family(v2_store, "owner-a", "gc-rel-p", {rel_c_id});
        rel_p_q   = fam.front();
        survive_q = populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "gc-survive");
    }
    Snapshot23 survive_pre;
    {
        SQLiteProgramTransitionStore v2_reader(db_path, make_opts(2));
        survive_pre = capture_all_23(v2_reader, "owner-a", survive_q);
    }

    SQLiteProgramTransitionStore v3_store(db_path, make_opts(3));
    ASSERT_EQ(v3_store.reencode_finished_legacy_sync("owner-a").status, ProgramTransitionLegacyReencodeStatus::Completed);
    sqlite3* raw = detail::SqliteStoreShadowAccess::database_handle(v3_store);
    EXPECT_TRUE(lookup_reencoded_stream(raw, "owner-a", 1, "run", "run_id", "gc-adopt").has_value());
    EXPECT_TRUE(lookup_reencoded_stream(raw, "owner-a", 2, "run", "run_id", "gc-rel-p").has_value());
    EXPECT_TRUE(lookup_reencoded_stream(raw, "owner-a", 1, "run", "run_id", "gc-survive").has_value());

    ProgramTransitionGcOptions gc_opt;
    gc_opt.backfill_missing_edges         = true;
    gc_opt.retire_run_ids                 = {"gc-adopt", "gc-rel-p", rel_c_id};
    gc_opt.retire_lineage_ids             = {adopt_q.lineage_id, rel_p_q.lineage_id};
    gc_opt.retire_relation_parent_run_ids = {"gc-rel-p"};
    const auto gc_res                     = v3_store.collect_garbage_sync("owner-a", gc_opt);
    EXPECT_EQ(gc_res.status, ProgramTransitionGcStatus::Collected) << gc_res.detail;

    EXPECT_FALSE(lookup_reencoded_stream(raw, "owner-a", 1, "run", "run_id", "gc-adopt").has_value());
    EXPECT_FALSE(lookup_reencoded_stream(raw, "owner-a", 2, "run", "run_id", "gc-rel-p").has_value());
    EXPECT_TRUE(lookup_reencoded_stream(raw, "owner-a", 1, "run", "run_id", "gc-survive").has_value());
    expect_parity_23(survive_pre, capture_all_23(v3_store, "owner-a", survive_q), "survive");
}

TEST(SqliteV3ReencodeTest, FailClosedTamperDetectionColdAndWarm) {
    UniqueTempDir dir("sqlite-reencode-tamper-");
    const std::string db_path = dir.file("store.db");
    {
        SQLiteProgramTransitionStore v2_store(db_path, make_opts(2));
        (void)populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "tamp-run");
        (void)populate_closed_relation_family(v2_store, "owner-a", "tamp-rel-p", {"tamp-rel-c1"});
    }
    {
        SQLiteProgramTransitionStore v3_store(db_path, make_opts(3));
        ASSERT_EQ(v3_store.reencode_finished_legacy_sync("owner-a").status, ProgramTransitionLegacyReencodeStatus::Completed);
        // Native v3 N=3 run without reencoded_stream row
        (void)populate_solo_zero_archival_multi_seq(v3_store, "owner-a", "native-n3");

        sqlite3* raw = detail::SqliteStoreShadowAccess::database_handle(v3_store);
        // Warm all three streams (head + full read on reencoded, head on native-n3 so seq 1 still fetches or verifies)
        ASSERT_EQ(v3_store.load_events_sync("owner-a", "tamp-run", 0).size(), 2U);
        ASSERT_TRUE(v3_store.load_child_relation_head_sync("owner-a", "tamp-rel-p").has_value());
        ASSERT_TRUE(v3_store.load_sync("owner-a", "native-n3").has_value());
        ASSERT_FALSE(lookup_reencoded_stream(raw, "owner-a", 1, "run", "run_id", "native-n3").has_value());

        struct ExternalDbGuard {
            sqlite3* db = nullptr;
            ~ExternalDbGuard() {
                if (db) sqlite3_close(db);
            }
        } tamper_guard;
        ASSERT_EQ(sqlite3_open(db_path.c_str(), &tamper_guard.db), SQLITE_OK);
        sqlite3_busy_timeout(tamper_guard.db, 5000);

        // Delete reencoded_stream for re-encoded run -> warm & cold fail closed
        const auto run_meta = lookup_reencoded_stream(raw, "owner-a", 1, "run", "run_id", "tamp-run");
        ASSERT_TRUE(run_meta.has_value());
        exec_sql(tamper_guard.db,
                 "DELETE FROM main.reencoded_stream WHERE stream_kind = 1 AND subject_ordinal = "
                 "(SELECT r.ordinal FROM main.run r JOIN main.owner o ON o.ordinal=r.owner_ordinal "
                 "WHERE o.owner_scope='owner-a' AND r.run_id='tamp-run');");
        EXPECT_THROW((void)v3_store.load_events_sync("owner-a", "tamp-run", 0), std::exception);
        EXPECT_THROW(v3_store.verify_stored_history_sync("owner-a", "tamp-run"), std::exception);
        {
            SQLiteProgramTransitionStore cold(db_path, make_opts(3));
            EXPECT_THROW((void)cold.load_events_sync("owner-a", "tamp-run", 0), std::exception);
        }

        // Delete reencoded_stream for re-encoded closed relation -> warm & cold fail closed
        exec_sql(tamper_guard.db,
                 "DELETE FROM main.reencoded_stream WHERE stream_kind = 2 AND subject_ordinal = "
                 "(SELECT r.ordinal FROM main.run r JOIN main.owner o ON o.ordinal=r.owner_ordinal "
                 "WHERE o.owner_scope='owner-a' AND r.run_id='tamp-rel-p');");
        EXPECT_THROW((void)v3_store.load_child_relation_head_sync("owner-a", "tamp-rel-p"), std::exception);
        {
            SQLiteProgramTransitionStore cold(db_path, make_opts(3));
            EXPECT_THROW((void)cold.load_child_relations_sync("owner-a", "tamp-rel-p", false), std::exception);
        }

        // Delete segment 1 of native N=3 run -> warm & cold fail closed
        exec_sql(tamper_guard.db,
                 "DELETE FROM main.run_segment WHERE sequence = 1 AND run_ordinal = "
                 "(SELECT r.ordinal FROM main.run r JOIN main.owner o ON o.ordinal=r.owner_ordinal "
                 "WHERE o.owner_scope='owner-a' AND r.run_id='native-n3');");
        EXPECT_THROW((void)v3_store.load_events_sync("owner-a", "native-n3", 0), std::exception);
        EXPECT_THROW(v3_store.verify_stored_history_sync("owner-a", "native-n3"), std::exception);
        {
            SQLiteProgramTransitionStore cold(db_path, make_opts(3));
            EXPECT_THROW((void)cold.load_events_sync("owner-a", "native-n3", 0), std::exception);
        }
    }
}

#if !defined(_WIN32)
TEST(SqliteV3ReencodeTest, SigkillCrashMidReencodeRecoversAndResumes) {
    UniqueTempDir dir("sqlite-reencode-sigkill-");
    const std::string db_path = dir.file("store.db");
    std::vector<ReadCoordinates> coords;
    {
        SQLiteProgramTransitionStore v2_store(db_path, make_opts(2));
        for (int i = 0; i < 60; ++i) {
            coords.push_back(
                populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "sigrun-" + std::to_string(i)));
        }
    }
    std::vector<Snapshot23> pre;
    {
        SQLiteProgramTransitionStore v2_reader(db_path, make_opts(2));
        for (const auto& q : coords) pre.push_back(capture_all_23(v2_reader, "owner-a", q));
    }

    std::fflush(nullptr);
    const pid_t pid = ::fork();
    ASSERT_NE(pid, -1);
    if (pid == 0) {
        try {
            SQLiteProgramTransitionStore child_store(db_path, make_opts(3));
            ProgramTransitionLegacyReencodeOptions batch;
            batch.migration_name = "sigkill-mig";
            batch.max_units      = 3;
            const auto first     = child_store.reencode_finished_legacy_sync("owner-a", batch);
            if (first.status != ProgramTransitionLegacyReencodeStatus::PartialProgress) ::_exit(3);

            sqlite3* raw   = detail::SqliteStoreShadowAccess::database_handle(child_store);
            int      ticks = 0;
            sqlite3_progress_handler(
                raw, 50,
                [](void* ctx) -> int {
                    int* count = static_cast<int*>(ctx);
                    if (++(*count) >= 12) ::kill(::getpid(), SIGKILL);
                    return 0;
                },
                &ticks);
            batch.max_units = 0;
            (void)child_store.reencode_finished_legacy_sync("owner-a", batch);
        } catch (...) {
            ::_exit(4);
        }
        ::_exit(2);
    }

    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFSIGNALED(status)) << "status=" << status;
    EXPECT_EQ(WTERMSIG(status), SIGKILL);

    SQLiteProgramTransitionStore recovered(db_path, make_opts(3));
    for (std::size_t i = 0; i < coords.size(); ++i) {
        expect_parity_23(pre[i], capture_all_23(recovered, "owner-a", coords[i]), "mixed:" + coords[i].run_id);
    }

    ProgramTransitionLegacyReencodeOptions resume_opt;
    resume_opt.migration_name = "sigkill-mig";
    const auto done           = recovered.reencode_finished_legacy_sync("owner-a", resume_opt);
    EXPECT_EQ(done.status, ProgramTransitionLegacyReencodeStatus::Completed) << done.detail;
    EXPECT_EQ(done.remaining_units, 0U);
    assert_all_16_v2_tables_empty_for_owner(detail::SqliteStoreShadowAccess::database_handle(recovered), "owner-a");
    for (std::size_t i = 0; i < coords.size(); ++i) {
        expect_parity_23(pre[i], capture_all_23(recovered, "owner-a", coords[i]), "resumed:" + coords[i].run_id);
    }
}
#endif

#if NEOGRAPH_BUILD_THREADS
TEST(SqliteV3ReencodeTest, ConcurrentWalReadersDuringReencode) {
    UniqueTempDir dir("sqlite-reencode-wal-");
    const std::string db_path = dir.file("store.db");
    std::vector<ReadCoordinates> coords;
    {
        SQLiteProgramTransitionStore v2_store(db_path, make_opts(2));
        for (int i = 0; i < 20; ++i) {
            coords.push_back(populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "wal-" + std::to_string(i)));
        }
        const auto lin = populate_two_gen_lineage(v2_store, "owner-a", "wal-l1-r1", "wal-l1-r2");
        coords.push_back(lin.first);
        coords.push_back(lin.second);
        for (const auto& c : populate_closed_relation_family(v2_store, "owner-a", "wal-rel-p", {"wal-rel-c1"})) {
            coords.push_back(c);
        }
    }
    std::vector<Snapshot23> pre;
    {
        SQLiteProgramTransitionStore v2_reader(db_path, make_opts(2));
        for (const auto& q : coords) pre.push_back(capture_all_23(v2_reader, "owner-a", q));
    }

    SQLiteProgramTransitionStore writer_store(db_path, make_opts(3));
    std::atomic<bool>            done{false};
    std::atomic<std::uint64_t>   reads_completed{0};
    std::vector<std::string>     errors(4);
    std::vector<std::thread>     readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&, t]() {
            try {
                std::optional<SQLiteProgramTransitionStore> owned_reader;
                if (t > 0) {
                    owned_reader.emplace(db_path, make_opts(3));
                }
                const SyncProgramTransitionStore& active_store = (t == 0) ? writer_store : *owned_reader;
                std::size_t                       idx          = static_cast<std::size_t>(t);
                while (!done.load(std::memory_order_acquire)) {
                    const std::size_t slot = idx % coords.size();
                    const Snapshot23  got  = capture_all_23(active_store, "owner-a", coords[slot]);
                    if (const auto err = check_parity_23_message(pre[slot], got, coords[slot].run_id)) {
                        errors[static_cast<std::size_t>(t)] = *err;
                        break;
                    }
                    reads_completed.fetch_add(1, std::memory_order_relaxed);
                    ++idx;
                }
            } catch (const std::exception& e) {
                errors[static_cast<std::size_t>(t)] = e.what();
            }
        });
    }

    ProgramTransitionLegacyReencodeOptions batch;
    batch.migration_name = "conc-wal";
    batch.max_units      = 4;
    while (true) {
        const auto res = writer_store.reencode_finished_legacy_sync("owner-a", batch);
        if (res.status == ProgramTransitionLegacyReencodeStatus::Completed ||
            res.status == ProgramTransitionLegacyReencodeStatus::NothingToReencode) {
            break;
        }
        ASSERT_EQ(res.status, ProgramTransitionLegacyReencodeStatus::PartialProgress) << res.detail;
    }
    done.store(true, std::memory_order_release);
    for (auto& th : readers) th.join();
    for (int t = 0; t < 4; ++t) EXPECT_TRUE(errors[static_cast<std::size_t>(t)].empty()) << errors[t];
    EXPECT_GT(reads_completed.load(), 0U);
    assert_all_16_v2_tables_empty_for_owner(detail::SqliteStoreShadowAccess::database_handle(writer_store), "owner-a");
    for (std::size_t i = 0; i < coords.size(); ++i) {
        expect_parity_23(pre[i], capture_all_23(writer_store, "owner-a", coords[i]), "final:" + coords[i].run_id);
    }
}
#endif

TEST(SqliteV3ReencodeTest, MultiOwnerDefaultMigrationStateIsolation) {
    UniqueTempDir dir("sqlite-reencode-multiowner-");
    const std::string db_path = dir.file("store.db");
    {
        SQLiteProgramTransitionStore v2_store(db_path, make_opts(2));
        for (int i = 0; i < 3; ++i) {
            (void)populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "mo-a-" + std::to_string(i));
        }
        for (int i = 0; i < 2; ++i) {
            (void)populate_solo_zero_archival_multi_seq(v2_store, "owner-b", "mo-b-" + std::to_string(i));
        }
    }
    SQLiteProgramTransitionStore v3_store(db_path, make_opts(3));
    const auto                   res_a = v3_store.reencode_finished_legacy_sync("owner-a");
    EXPECT_EQ(res_a.status, ProgramTransitionLegacyReencodeStatus::Completed);
    EXPECT_EQ(res_a.pass_count, 1U);
    EXPECT_EQ(res_a.reencoded_runs, 3U);

    const auto res_b = v3_store.reencode_finished_legacy_sync("owner-b");
    EXPECT_EQ(res_b.status, ProgramTransitionLegacyReencodeStatus::Completed);
    EXPECT_EQ(res_b.pass_count, 1U);
    EXPECT_EQ(res_b.reencoded_runs, 2U);

    sqlite3* raw = detail::SqliteStoreShadowAccess::database_handle(v3_store);
    EXPECT_EQ(query_i64(raw,
                        "SELECT reencoded_runs FROM main.migration_state "
                        "WHERE owner_scope='owner-a' AND migration_name='v2-to-v3-finished-runs-v1';"),
              3);
    EXPECT_EQ(query_i64(raw,
                        "SELECT reencoded_runs FROM main.migration_state "
                        "WHERE owner_scope='owner-b' AND migration_name='v2-to-v3-finished-runs-v1';"),
              2);

    const auto res_a2 = v3_store.reencode_finished_legacy_sync("owner-a");
    EXPECT_EQ(res_a2.status, ProgramTransitionLegacyReencodeStatus::NothingToReencode);
    EXPECT_EQ(res_a2.pass_count, 1U);
    EXPECT_EQ(query_i64(raw,
                        "SELECT pass_count FROM main.migration_state "
                        "WHERE owner_scope='owner-b' AND migration_name='v2-to-v3-finished-runs-v1';"),
              1);
}

TEST(SqliteV3ReencodeTest, UnboundNonFinalPredecessorRejectedByPlannerAndReader) {
    // Part A: Planner rejects an unbound Running predecessor both in selection and in plan_reencoded_lineage_unit.
    {
        const auto ver = digest('1');
        const auto bun = digest('2');
        const auto b   = make_budget();
        auto       g1  = make_start("owner-a", "unbound-r1", b, 10, ver, bun);
        attach_initial_lineage(g1);
        const std::string lin_id = g1.run_lineage->lineage_id();

        auto j1_step2 = ProgramJournalRecord::create(
            {g1.journal_record.id, "unbound-r1", ver, bun, 2, {"root", ContinuationState::Running, 1}, b, {}, std::nullopt,
             20});
        auto r1_step2_data          = copy_run_data(g1.run_record);
        r1_step2_data.journal_head  = j1_step2.id;
        r1_step2_data.updated_at_ms = 20;
        ProgramTransitionPublication p1_step2{
            ProgramRunRecord::create(std::move(r1_step2_data)), std::move(j1_step2), {}, {}};
        attach_same_gen_lineage(p1_step2, *g1.run_lineage);

        // Build generation 2 whose receipt binds g1 (seq 1) rather than p1_step2 (seq 2).
        auto j2 = ProgramJournalRecord::create(
            {{}, "unbound-r2", ver, bun, 1, {"root", ContinuationState::Running, 1}, b, {}, std::nullopt, 30});
        auto g2_start_data          = copy_run_data(make_start("owner-a", "unbound-r2", b, 30, ver, bun).run_record);
        g2_start_data.journal_head  = j2.id;
        g2_start_data.continuation  = j2.continuation;
        auto g2_rec                 = ProgramRunRecord::create(std::move(g2_start_data));
        const auto repl_cp          = make_command(2, 1, bun, true, true, json{{"k", 1}});
        auto repl_receipt = ProgramReplacementReceipt(ProgramReplacementReceiptData{
            "owner-a", lin_id, 1, g1.run_generation->id(), g1.run_lineage->id(), g1.run_record.run_id(),
            g1.run_record.id(), g1.run_record.journal_head(), ver, bun, repl_cp.coordinate_id(), repl_cp.id(),
            digest('5'), 2, g2_rec.run_id(), ver, bun, digest('6'), g2_rec.invocation().canonical_identity(),
            g2_rec.binding_fingerprint(), g2_rec.id(), g2_rec.journal_head()});
        auto gen2 = ProgramRunGeneration::create(ProgramRunGenerationData{
            "owner-a", lin_id, 2, "unbound-r2", ver, bun, g2_rec.id(), g2_rec.journal_head(),
            g1.run_generation->id(), 30, 0, std::move(repl_receipt), std::nullopt, std::nullopt});
        auto lin_g2 = ProgramRunLineage::create(ProgramRunLineageData{
            "owner-a", lin_id, "unbound-r1", 2, gen2.id(), g2_rec.id(), g2_rec.journal_head(), b, {},
            p1_step2.run_lineage->id(), 10, 30});
        ProgramTransitionPublication g2_init{g2_rec, std::move(j2), {}, {}};
        g2_init.run_generation = gen2;
        g2_init.run_lineage    = lin_g2;

        auto g2_end = make_terminal_next(g2_init, 40, ContinuationState::Completed, true);

        detail::memory_v3::ReencodeOwnerInventory inv;
        inv.owner_scope = "owner-a";
        inv.v2_runs.emplace(
            "unbound-r1",
            detail::memory_v3::V2RunSnapshot{
                "unbound-r1", p1_step2.run_record, p1_step2.journal_record, std::nullopt,
                p1_step2.serialize_canonical(), false, lin_id, {}, {}, {}, {}, {}, {}, {}});
        inv.v2_runs.emplace(
            "unbound-r2",
            detail::memory_v3::V2RunSnapshot{
                "unbound-r2", g2_end.run_record, g2_end.journal_record, std::nullopt, g2_end.serialize_canonical(),
                false, lin_id, g2_end.events, {}, {}, {}, {}, {}, {}});
        detail::memory_v3::V2LineageSnapshot lin_snap{lin_id, *g2_end.run_lineage};
        lin_snap.history    = {*g1.run_lineage, *p1_step2.run_lineage, lin_g2, *g2_end.run_lineage};
        lin_snap.generations = {*g1.run_generation, gen2};
        lin_snap.generation_initial_publications.emplace(1, g1);
        lin_snap.generation_initial_publications.emplace(2, g2_init);
        lin_snap.member_run_ids = {"unbound-r1", "unbound-r2"};
        inv.v2_lineages.emplace(lin_id, lin_snap);

        const auto sel = detail::memory_v3::select_and_order_reencode_units(inv);
        EXPECT_TRUE(sel.ordered_units.empty());
        EXPECT_EQ(sel.skipped_live_lineages, 1U);

        const auto rules = detail::record_v3::container_rules(64ULL * 1024ULL * 1024ULL, 64U, 8U);
        detail::record_v3::CodecProfileTable profiles;
        const std::uint64_t pid = profiles.intern(
            detail::record_v3::CodecProfile{rules.write_container_version, rules.write_field_table_version, 0,
                                            std::nullopt, std::nullopt, std::nullopt, 1},
            rules);
        EXPECT_THROW(
            (void)detail::memory_v3::plan_reencoded_lineage_unit(
                1, 1, lin_snap, inv.v2_runs,
                [](std::string_view rid) -> std::uint64_t { return rid == "unbound-r1" ? 1 : 2; },
                [](std::string_view, std::string_view) { return std::nullopt; },
                [](std::string_view) { return std::nullopt; }, profiles, rules, pid, nullptr),
            std::invalid_argument);
    }

    // Part B: Reader rejects a Running re-encoded run head when generation_index lacks its generation membership.
    UniqueTempDir dir("sqlite-reencode-tamp-gen-");
    const std::string db_path = dir.file("store.db");
    ReadCoordinates   r1_coords;
    {
        SQLiteProgramTransitionStore v2_store(db_path, make_opts(2));
        const auto two_gen = populate_two_gen_lineage(v2_store, "owner-a", "tgen-r1", "tgen-r2");
        r1_coords          = two_gen.first;
    }
    {
        SQLiteProgramTransitionStore v3_store(db_path, make_opts(3));
        ASSERT_EQ(v3_store.reencode_finished_legacy_sync("owner-a").status, ProgramTransitionLegacyReencodeStatus::Completed);
        ASSERT_TRUE(v3_store.load_sync("owner-a", r1_coords.run_id).has_value());

        struct ExternalDbGuard {
            sqlite3* db = nullptr;
            ~ExternalDbGuard() {
                if (db) sqlite3_close(db);
            }
        } tamper_guard;
        ASSERT_EQ(sqlite3_open(db_path.c_str(), &tamper_guard.db), SQLITE_OK);
        sqlite3_busy_timeout(tamper_guard.db, 5000);
        exec_sql(tamper_guard.db, "DELETE FROM main.generation_index WHERE generation_ordinal = 1;");

        SQLiteProgramTransitionStore cold(db_path, make_opts(3));
        EXPECT_THROW((void)cold.load_sync("owner-a", r1_coords.run_id), std::exception);
        EXPECT_THROW(cold.verify_stored_history_sync("owner-a", r1_coords.run_id), std::exception);
    }
}

std::uint64_t sqlite_db_bytes(const std::filesystem::path& db_file) {
    std::error_code ec;
    std::uint64_t   total = 0;
    if (const auto sz = std::filesystem::file_size(db_file, ec); !ec) total += sz;
    std::filesystem::path wal(db_file.string() + "-wal");
    if (const auto sz = std::filesystem::file_size(wal, ec); !ec) total += sz;
    return total;
}

void run_x5_sqlite_bench(int count) {
    const char* env = std::getenv("NEOGRAPH_RUN_X5_BENCH");
    if (!env || std::string_view(env) != "1") GTEST_SKIP() << "NEOGRAPH_RUN_X5_BENCH=1 not set";

    UniqueTempDir               dir("sqlite-reencode-x5-");
    const std::string           db_path = dir.file("bench.db");
    std::vector<ReadCoordinates> spot;
    {
        SQLiteProgramTransitionStore v2_store(db_path, make_opts(2));
        sqlite3*                     raw = detail::SqliteStoreShadowAccess::database_handle(v2_store);
        exec_sql(raw, "PRAGMA synchronous = OFF;");
        for (int i = 0; i < count; ++i) {
            auto q = populate_solo_zero_archival_multi_seq(v2_store, "owner-bench", "x5-" + std::to_string(i));
            if (i == 0 || i == count / 2 || i == count - 1) spot.push_back(std::move(q));
        }
        exec_sql(raw, "PRAGMA wal_checkpoint(TRUNCATE);");
    }
    const std::uint64_t bytes_before = sqlite_db_bytes(db_path);

    std::vector<Snapshot23> pre_spot;
    {
        SQLiteProgramTransitionStore v2_reader(db_path, make_opts(2));
        for (const auto& q : spot) pre_spot.push_back(capture_all_23(v2_reader, "owner-bench", q));
    }

    std::uint64_t elapsed_ms  = 0;
    std::uint64_t bytes_after = 0;
    std::uint64_t bytes_vac   = 0;
    {
        SQLiteProgramTransitionStore v3_store(db_path, make_opts(3));
        const auto                   t0  = std::chrono::steady_clock::now();
        const auto                   res = v3_store.reencode_finished_legacy_sync("owner-bench");
        const auto                   t1  = std::chrono::steady_clock::now();
        elapsed_ms                       = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());
        ASSERT_EQ(res.status, ProgramTransitionLegacyReencodeStatus::Completed) << res.detail;
        ASSERT_EQ(res.reencoded_runs, static_cast<std::uint64_t>(count));

        sqlite3* raw = detail::SqliteStoreShadowAccess::database_handle(v3_store);
        assert_all_16_v2_tables_empty_for_owner(raw, "owner-bench");
        exec_sql(raw, "PRAGMA wal_checkpoint(TRUNCATE);");
        bytes_after = sqlite_db_bytes(db_path);
        exec_sql(raw, "VACUUM;");
        exec_sql(raw, "PRAGMA wal_checkpoint(TRUNCATE);");
        bytes_vac = sqlite_db_bytes(db_path);

        for (std::size_t i = 0; i < spot.size(); ++i) {
            expect_parity_23(pre_spot[i], capture_all_23(v3_store, "owner-bench", spot[i]), spot[i].run_id);
        }
    }
    const double ups = elapsed_ms > 0 ? (static_cast<double>(count) * 1000.0 / static_cast<double>(elapsed_ms)) : 0.0;
    std::cout << "[X5-SQLite-" << count << "] elapsed_ms=" << elapsed_ms << " units_per_sec=" << ups
              << " bytes_before=" << bytes_before << " bytes_after=" << bytes_after
              << " bytes_after_vacuum=" << bytes_vac << "\n";
}

TEST(SqliteV3ReencodeTest, LongAdoptedRunFirstSequenceAndParity) {
    UniqueTempDir dir("sqlite-reencode-long-adopt-");
    const std::string db_path = dir.file("store.db");
    ReadCoordinates   q;
    ReadCoordinates   rel_q;
    {
        SQLiteProgramTransitionStore v2_store(db_path, make_opts(2));
        q     = populate_long_adopted_run(v2_store, "owner-a", "long-adopt-r1");
        rel_q = populate_closed_relation_family(v2_store, "owner-a", "long-rel-p", {"long-rel-c1", "long-rel-c2"})
                    .front();
    }
    Snapshot23 pre_run;
    Snapshot23 pre_rel;
    {
        SQLiteProgramTransitionStore v2_reader(db_path, make_opts(2));
        pre_run = capture_all_23(v2_reader, "owner-a", q);
        pre_rel = capture_all_23(v2_reader, "owner-a", rel_q);
    }

    {
        SQLiteProgramTransitionStore v3_store(db_path, make_opts(3));
        const auto                   res = v3_store.reencode_finished_legacy_sync("owner-a");
        ASSERT_EQ(res.status, ProgramTransitionLegacyReencodeStatus::Completed) << res.detail;

        sqlite3* raw = detail::SqliteStoreShadowAccess::database_handle(v3_store);
        assert_all_16_v2_tables_empty_for_owner(raw, "owner-a");
        const auto run_meta = lookup_reencoded_stream(raw, "owner-a", 1, "run", "run_id", "long-adopt-r1");
        ASSERT_TRUE(run_meta.has_value());
        EXPECT_EQ(run_meta->head_sequence, 12);
        ASSERT_TRUE(run_meta->initial_sequence.has_value());
        EXPECT_EQ(*run_meta->initial_sequence, 3);

        const auto rel_meta = lookup_reencoded_stream(raw, "owner-a", 2, "run", "run_id", "long-rel-p");
        ASSERT_TRUE(rel_meta.has_value());
        EXPECT_GT(rel_meta->head_sequence, 1);
        EXPECT_FALSE(rel_meta->initial_sequence.has_value());

        detail::sqlite_v3::SqliteLayoutSource layout(raw);
        const auto                            owner_ord = layout.find_owner("owner-a");
        ASSERT_TRUE(owner_ord.has_value());
        const auto run_ord = layout.find_run(*owner_ord, "long-adopt-r1");
        const auto rel_ord = layout.find_run(*owner_ord, "long-rel-p");
        ASSERT_TRUE(run_ord.has_value());
        ASSERT_TRUE(rel_ord.has_value());

        EXPECT_EQ(layout.first_sequence(detail::record_v3::StreamKind::Run, *run_ord),
                  std::optional<std::uint64_t>(3));
        EXPECT_EQ(layout.read_run_by_id("owner-a", "long-adopt-r1").first_sequence,
                  std::optional<std::uint64_t>(3));
        EXPECT_EQ(layout.read_routed_run_head("owner-a", "long-adopt-r1").first_sequence,
                  std::optional<std::uint64_t>(3));
        EXPECT_EQ(layout.first_sequence(detail::record_v3::StreamKind::Relation, *rel_ord),
                  std::optional<std::uint64_t>(static_cast<std::uint64_t>(rel_meta->head_sequence)));
        EXPECT_EQ(layout.read_relation_by_id("owner-a", "long-rel-p").first_sequence,
                  std::optional<std::uint64_t>(static_cast<std::uint64_t>(rel_meta->head_sequence)));
        EXPECT_EQ(layout.read_routed_relation_head("owner-a", "long-rel-p").first_sequence,
                  std::optional<std::uint64_t>(static_cast<std::uint64_t>(rel_meta->head_sequence)));

        expect_parity_23(pre_run, capture_all_23(v3_store, "owner-a", q), "warm:long-adopt-r1");
        expect_parity_23(pre_rel, capture_all_23(v3_store, "owner-a", rel_q), "warm:long-rel-p");
    }

    {
        SQLiteProgramTransitionStore v3_cold(db_path, make_opts(3));
        expect_parity_23(pre_run, capture_all_23(v3_cold, "owner-a", q), "cold:long-adopt-r1");
        expect_parity_23(pre_rel, capture_all_23(v3_cold, "owner-a", rel_q), "cold:long-rel-p");
        EXPECT_TRUE(v3_cold.load_generation_initial_publication_sync("owner-a", q.lineage_id, 1).has_value());
    }
}

TEST(SqliteV3ReencodeTest, X5Bench_1111FinishedRuns) {
    run_x5_sqlite_bench(1111);
}

TEST(SqliteV3ReencodeTest, X5Bench_10000FinishedRuns) {
    run_x5_sqlite_bench(10000);
}

}  // namespace
}  // namespace neograph::program
