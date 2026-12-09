#include "fixtures/postgres_v3_mirror.h"
#include "fixtures/v3_reencode_fixtures.h"

#include "postgres_v3_source.h"

#include <neograph/program/postgres_transition_store.h>
#include <neograph/program/transition_store.h>

#include <gtest/gtest.h>
#include <postgres_v3_schema_generated.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace neograph::program::detail::postgres_v3 {
namespace {

using namespace neograph::program::v3_reencode_test;

class PostgresV3ReencodeDbTest : public PostgresV3WriterDbTest {};

PostgreSQLProgramTransitionStore::Options pg_v2_opts() {
    PostgreSQLProgramTransitionStore::Options opts;
    opts.write_format = schema::kV2WriteFormat;
    return opts;
}

PostgreSQLProgramTransitionStore::Options pg_v3_opts(bool use_pipeline = true) {
    PostgreSQLProgramTransitionStore::Options opts;
    opts.write_format = schema::kV3WriteFormat;
    opts.use_pipeline = use_pipeline;
    return opts;
}

std::int64_t pg_query_i64(PGconn* conn, std::string_view sql, std::span<const PgParam> params = {}) {
    const auto res = params.empty() ? exec_pg(conn, sql) : exec_pg_params(conn, sql, params);
    if (PQntuples(res.get()) != 1) throw std::runtime_error("Expected scalar row");
    return std::stoll(std::string(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0))));
}

std::string pg_query_str(PGconn* conn, std::string_view sql, std::span<const PgParam> params = {}) {
    const auto res = params.empty() ? exec_pg(conn, sql) : exec_pg_params(conn, sql, params);
    if (PQntuples(res.get()) != 1) throw std::runtime_error("Expected single text row");
    return std::string(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0)));
}

void enable_raw_pg_writer_gen(PGconn* conn) {
    const std::string setting(schema::kWriterGenerationSetting);
    const std::string gen_s = std::to_string(schema::kWriterGeneration);
    (void)exec_pg_params(conn, "SELECT set_config($1::text, $2::text, false)",
                         std::array{PgParam::text(setting), PgParam::text(gen_s)});
}

struct PgReencodedMeta {
    std::int64_t                head_sequence = 0;
    std::optional<std::int64_t> initial_sequence;
};

std::optional<PgReencodedMeta> lookup_pg_reencoded_stream(PGconn* conn, std::string_view owner, int stream_kind,
                                                          std::string_view subject_table, std::string_view subject_col,
                                                          std::string_view subject_id) {
    const std::string owner_s(owner);
    const std::string kind_s = std::to_string(stream_kind);
    const std::string subj_s(subject_id);
    const std::string sql =
        "SELECT rs.head_sequence, rs.initial_sequence "
        "FROM " +
        pg_table("reencoded_stream") + " rs JOIN " + pg_table("owner") + " o ON o.ordinal = rs.owner_ordinal JOIN " +
        pg_table(subject_table) + " s ON s.owner_ordinal = o.ordinal AND s.ordinal = rs.subject_ordinal "
        "WHERE o.owner_scope = $1::text AND rs.stream_kind = $2::int4 AND s." +
        std::string(subject_col) + " = $3::text";
    const auto res = exec_pg_params(conn, sql, std::array{PgParam::text(owner_s), PgParam::text(kind_s),
                                                          PgParam::text(subj_s)});
    if (PQntuples(res.get()) == 0) return std::nullopt;
    PgReencodedMeta meta;
    meta.head_sequence =
        std::stoll(std::string(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0))));
    if (!PQgetisnull(res.get(), 0, 1)) {
        meta.initial_sequence = std::stoll(
            std::string(PQgetvalue(res.get(), 0, 1), static_cast<std::size_t>(PQgetlength(res.get(), 0, 1))));
    }
    return meta;
}

void assert_all_16_pg_v2_tables_empty_for_owner(PGconn* conn, std::string_view owner) {
    // kLegacyV2Tables[0..15] are the 16 per-subject legacy v2 data tables; [16] is the migration marker table.
    ASSERT_GE(schema::kLegacyV2Tables.size(), 16U);
    const std::string owner_s(owner);
    for (std::size_t i = 0; i < 16; ++i) {
        const std::string table(schema::kLegacyV2Tables[i]);
        const std::string sql = "SELECT COUNT(*) FROM " + table + " WHERE owner_scope = $1::text";
        EXPECT_EQ(pg_query_i64(conn, sql, std::array{PgParam::text(owner_s)}), 0)
            << "Remaining PG v2 rows in " << table << " for owner " << owner_s;
    }
}

void insert_pg_synthetic_v2_zero_child_closed_relation(PGconn* conn, std::string_view owner,
                                                       std::string_view parent_run_id,
                                                       std::string_view closed_by_journal_id, std::uint64_t epoch) {
    enable_raw_pg_writer_gen(conn);
    const auto head = ProgramChildRelationHead::create(
        {std::string(owner), std::string(parent_run_id), epoch, 0, 0, RunBudget{}, true,
         std::string(closed_by_journal_id)});
    const std::string owner_s(owner);
    const std::string parent_s(parent_run_id);
    const std::string bytes = head.serialize_canonical();
    (void)exec_pg_params(
        conn,
        "INSERT INTO neograph_program_child_relation_heads_v1(owner_scope, parent_run_id, head_bytes) "
        "VALUES($1::text, $2::text, $3::text)",
        std::array{PgParam::text(owner_s), PgParam::text(parent_s), PgParam::text(bytes)});
}

TEST_F(PostgresV3ReencodeDbTest, Full23MethodParity16TableCleanupAndPostReencodeForkReplay) {
    std::vector<ReadCoordinates> all_coords;
    {
        PostgreSQLProgramTransitionStore v2_store(url_, pg_v2_opts());
        all_coords.push_back(populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "pg-solo-n3"));
        all_coords.push_back(populate_solo_rich_archival(v2_store, "owner-a", "pg-solo-rich"));

        const auto two_gen = populate_two_gen_lineage(v2_store, "owner-a", "pg-lin-r1", "pg-lin-r2");
        all_coords.push_back(two_gen.first);
        all_coords.push_back(two_gen.second);

        all_coords.push_back(populate_adopted_s_init_gt1_run(v2_store, "owner-a", "pg-adopt-r1"));

        for (const auto& c : populate_closed_relation_family(v2_store, "owner-a", "pg-rel-p1", {"pg-rel-p1-c1"})) {
            all_coords.push_back(c);
        }
        for (const auto& c : populate_closed_relation_family(v2_store, "owner-a", "pg-rel-pn",
                                                             {"pg-rel-pn-c1", "pg-rel-pn-c2", "pg-rel-pn-c3"})) {
            all_coords.push_back(c);
        }
        for (const auto& c :
             populate_fork_and_replay_chain(v2_store, "owner-a", "pg-fk-src", "pg-fk-tgt", "pg-fk-replay")) {
            all_coords.push_back(c);
        }

        auto       zero_rel_e1 = populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "pg-rel-zero-e1");
        const auto zero_e1_j   = v2_store.latest_sync("owner-a", "pg-rel-zero-e1");
        ASSERT_TRUE(zero_e1_j.has_value());
        insert_pg_synthetic_v2_zero_child_closed_relation(conn(), "owner-a", "pg-rel-zero-e1", zero_e1_j->id, 1);
        all_coords.push_back(std::move(zero_rel_e1));

        auto       zero_rel_e2 = populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "pg-rel-zero-e2");
        const auto zero_e2_j   = v2_store.latest_sync("owner-a", "pg-rel-zero-e2");
        ASSERT_TRUE(zero_e2_j.has_value());
        insert_pg_synthetic_v2_zero_child_closed_relation(conn(), "owner-a", "pg-rel-zero-e2", zero_e2_j->id, 2);
        all_coords.push_back(std::move(zero_rel_e2));

        all_coords.push_back(populate_adopted_s_init_gt1_run(v2_store, "owner-a", "pg-reenc-fork-src"));

        // Refuse while write_format == 2
        const auto refused = v2_store.reencode_finished_legacy_sync("owner-a");
        EXPECT_EQ(refused.status, ProgramTransitionLegacyReencodeStatus::RequiresCurrentWriteFormat);
        EXPECT_EQ(refused.reencoded_runs, 0U);
        EXPECT_GT(pg_query_i64(conn(), "SELECT COUNT(*) FROM neograph_program_transition_run_heads_v2"), 0);
    }

    std::vector<Snapshot23> pre_snapshots;
    {
        PostgreSQLProgramTransitionStore v2_reader(url_, pg_v2_opts());
        for (const auto& q : all_coords) pre_snapshots.push_back(capture_all_23(v2_reader, "owner-a", q));
    }

    {
        PostgreSQLProgramTransitionStore v3_store(url_, pg_v3_opts());
        const auto                       res = v3_store.reencode_finished_legacy_sync("owner-a");
        EXPECT_EQ(res.status, ProgramTransitionLegacyReencodeStatus::Completed) << res.detail;
        EXPECT_EQ(res.remaining_units, 0U);
        EXPECT_GT(res.reencoded_runs, 0U);
        EXPECT_GT(res.reencoded_lineages, 0U);
        EXPECT_GE(res.reencoded_relations, 3U);
        EXPECT_EQ(res.skipped_live_runs, 0U);
        EXPECT_EQ(res.skipped_live_lineages, 0U);
        EXPECT_EQ(res.skipped_open_relations, 0U);
        EXPECT_EQ(res.skipped_seeded_streams, 0U);

        assert_all_16_pg_v2_tables_empty_for_owner(conn(), "owner-a");
        EXPECT_EQ(pg_query_i64(conn(),
                               "SELECT COUNT(*) FROM " + pg_table("run_ref") + " rr JOIN " + pg_table("owner") +
                                   " o ON o.ordinal=rr.owner_ordinal WHERE o.owner_scope='owner-a' AND rr.from_v2 <> 0"),
                  0);
        EXPECT_EQ(pg_query_i64(conn(),
                               "SELECT COUNT(*) FROM " + pg_table("lineage_ref") + " lr JOIN " + pg_table("owner") +
                                   " o ON o.ordinal=lr.owner_ordinal WHERE o.owner_scope='owner-a' AND lr.from_v2 <> 0"),
                  0);
        EXPECT_EQ(pg_query_i64(conn(),
                               "SELECT COUNT(*) FROM " + pg_table("relation_ref") + " rl JOIN " + pg_table("owner") +
                                   " o ON o.ordinal=rl.owner_ordinal WHERE o.owner_scope='owner-a' AND rl.from_v2 <> 0"),
                  0);

        EXPECT_FALSE(lookup_pg_reencoded_stream(conn(), "owner-a", 2, "run", "run_id", "pg-rel-zero-e1").has_value());
        const auto solo_n3_meta = lookup_pg_reencoded_stream(conn(), "owner-a", 1, "run", "run_id", "pg-solo-n3");
        ASSERT_TRUE(solo_n3_meta.has_value());
        EXPECT_EQ(solo_n3_meta->head_sequence, 3);
        EXPECT_FALSE(solo_n3_meta->initial_sequence.has_value());

        const auto adopt_meta = lookup_pg_reencoded_stream(conn(), "owner-a", 1, "run", "run_id", "pg-adopt-r1");
        ASSERT_TRUE(adopt_meta.has_value());
        EXPECT_EQ(adopt_meta->head_sequence, 8);
        ASSERT_TRUE(adopt_meta->initial_sequence.has_value());
        EXPECT_EQ(*adopt_meta->initial_sequence, 3);

        const auto zero_rel_meta =
            lookup_pg_reencoded_stream(conn(), "owner-a", 2, "run", "run_id", "pg-rel-zero-e2");
        ASSERT_TRUE(zero_rel_meta.has_value());
        EXPECT_EQ(zero_rel_meta->head_sequence, 2);

        for (std::size_t i = 0; i < all_coords.size(); ++i) {
            expect_parity_23(pre_snapshots[i], capture_all_23(v3_store, "owner-a", all_coords[i]),
                             "pg-warm:" + all_coords[i].run_id);
        }

        const auto again = v3_store.reencode_finished_legacy_sync("owner-a");
        EXPECT_EQ(again.status, ProgramTransitionLegacyReencodeStatus::NothingToReencode);
    }

    {
        PostgreSQLProgramTransitionStore v3_cold(url_, pg_v3_opts());
        for (std::size_t i = 0; i < all_coords.size(); ++i) {
            expect_parity_23(pre_snapshots[i], capture_all_23(v3_cold, "owner-a", all_coords[i]),
                             "pg-cold:" + all_coords[i].run_id);
        }

        // Exercises PostgresSeededLayout::reencoded_stream_info closed->open retry and native v3 fork/replay on PG16
        // after parity check against pre_snapshots completes.
        verify_post_reencode_native_v3_fork_and_replay(v3_cold, "owner-a", "pg-reenc-fork-src", "pg-post-fork",
                                                       "pg-post-rep");
    }

    {
        PostgreSQLProgramTransitionStore v3_post_cold(url_, pg_v3_opts());
        EXPECT_FALSE(v3_post_cold.load_sync("owner-a", "pg-post-fork").has_value());
        EXPECT_TRUE(v3_post_cold.load_sync("owner-a", "pg-post-rep").has_value());
    }
}

TEST_F(PostgresV3ReencodeDbTest, ProtectionInvariantsMultiPassUnblockingAndOwnerIsolation) {
    {
        PostgreSQLProgramTransitionStore v2_store(url_, pg_v2_opts());

        auto live_running = make_start("owner-a", "pg-live-run", make_budget(), 10);
        attach_initial_lineage(live_running);
        publish_checked(v2_store, "owner-a", {}, live_running);

        auto       live_int = make_start("owner-a", "pg-live-int", make_budget(), 10);
        const auto await_in = make_awaiting_input("pg-await-live-int");
        auto       j_int    = ProgramJournalRecord::create(
            {live_int.journal_record.id, "pg-live-int", digest('1'), digest('2'), 2,
             {"root", ContinuationState::Interrupted, 1}, make_budget(), {}, make_checkpoint("pg-live-int"), 20});
        auto d_int             = copy_run_data(live_int.run_record);
        d_int.continuation     = j_int.continuation;
        d_int.journal_head     = j_int.id;
        d_int.exact_checkpoint = make_checkpoint("pg-live-int");
        d_int.pending_input    = await_in;
        d_int.event_sequence   = 2;
        ProgramResultData res_int;
        res_int.status             = ProgramTerminalStatus::Interrupted;
        res_int.run_id             = "pg-live-int";
        res_int.program_version_id = digest('1');
        res_int.bundle_id          = digest('2');
        res_int.attempt            = 1;
        res_int.remaining_budget   = make_budget();
        res_int.checkpoint         = make_checkpoint("pg-live-int");
        res_int.interrupt          = ProgramInterrupt{"main", await_in.core_interrupt_value(), await_in, std::nullopt};
        d_int.terminal_result      = ProgramResult::create(std::move(res_int));
        publish_checked(v2_store, "owner-a", {}, live_int);
        publish_checked(v2_store, "owner-a", live_int.journal_record.id,
                        {ProgramRunRecord::create(std::move(d_int)),
                         j_int,
                         {make_event("pg-live-int", 2, ProgramEventKind::Terminal,
                                     ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 20)},
                         {}});

        auto live_amb = make_start("owner-a", "pg-live-amb", make_budget(), 10);
        ProgramPendingEffectData amb_d;
        amb_d.operation_id         = "root";
        amb_d.call_id              = "pg-amb-call";
        amb_d.effect_id            = "pg-amb-ef";
        amb_d.result_schema        = {{"type", "object"}, {"additionalProperties", true}};
        amb_d.payload              = {{"tag", 1}};
        amb_d.expires_at_unix_ms   = 50000;
        amb_d.effect_mode          = EffectMode::Brokered;
        amb_d.idempotency          = ProgramEffectIdempotency::NonIdempotent;
        amb_d.core_node            = "main";
        amb_d.core_interrupt_value = {{"tag", 1}};
        amb_d.state                = ProgramPendingState::Ambiguous;
        ProgramPendingEffect amb_eff(std::move(amb_d));
        auto j_amb = ProgramJournalRecord::create(
            {live_amb.journal_record.id, "pg-live-amb", digest('1'), digest('2'), 2,
             {"root", ContinuationState::AmbiguousEffect, 1}, make_budget(), {}, make_checkpoint("pg-live-amb"), 20});
        auto d_amb             = copy_run_data(live_amb.run_record);
        d_amb.continuation     = j_amb.continuation;
        d_amb.journal_head     = j_amb.id;
        d_amb.exact_checkpoint = make_checkpoint("pg-live-amb");
        d_amb.pending_effect   = amb_eff;
        d_amb.event_sequence   = 2;
        d_amb.effect_sequence  = 1;
        ProgramResultData res_amb;
        res_amb.status             = ProgramTerminalStatus::AmbiguousEffect;
        res_amb.run_id             = "pg-live-amb";
        res_amb.program_version_id = digest('1');
        res_amb.bundle_id          = digest('2');
        res_amb.attempt            = 1;
        res_amb.remaining_budget   = make_budget();
        res_amb.checkpoint         = make_checkpoint("pg-live-amb");
        res_amb.interrupt          = ProgramInterrupt{"main", amb_eff.core_interrupt_value(), std::nullopt, amb_eff};
        d_amb.terminal_result      = ProgramResult::create(std::move(res_amb));
        publish_checked(v2_store, "owner-a", {}, live_amb);
        publish_checked(v2_store, "owner-a", live_amb.journal_record.id,
                        {ProgramRunRecord::create(std::move(d_amb)),
                         j_amb,
                         {make_event("pg-live-amb", 2, ProgramEventKind::Terminal,
                                     ProgramTerminalEvent{ProgramTerminalStatus::AmbiguousEffect}, 20)},
                         {{1, amb_eff}}});

        auto leased_start = make_start("owner-a", "pg-live-leased", make_budget(), 10);
        ProgramExecutionLease lease(ProgramExecutionLeaseData{
            "owner-a", "pg-live-leased", 1, digest('1'), digest('2'), "main", digest('4'),
            program_root_core_thread_id("pg-live-leased", digest('4')), digest('6'), 10, 10010});
        ASSERT_EQ(v2_store.compare_publish_execution_sync("owner-a", {}, 1, leased_start, std::nullopt, lease),
                  ProgramTransitionPublishResult::Published);

        const auto child_grant = make_budget();
        auto       op_parent   = make_start("owner-a", "pg-open-rel-p", make_budget(0, 1, 2), 10);
        attach_initial_lineage(op_parent);
        publish_checked(v2_store, "owner-a", {}, op_parent);
        auto op_child = make_start("owner-a", "pg-open-rel-c", child_grant, 20, digest('5'), digest('6'),
                                   false, "pg-open-rel-p", 1);
        op_child.child_relations       = ProgramChildRelationPart{};
        op_child.child_relations->spawn = ProgramChildRelationSpawn{
            "pg-open-rel-p", 1,
            {"pg-open-rel-c", digest('7'), "link-pg-oc",
             ProgramPersistedInvocation{json::object(), child_grant, "trace-pg-oc", "pg-open-rel-p", 1},
             ProgramChildState::Dispatched, std::nullopt, 0}};
        publish_checked(v2_store, "owner-a", {}, op_child);

        (void)populate_closed_relation_family(v2_store, "owner-a", "pg-ready-p", {"pg-ready-c1", "pg-ready-c2"});

        auto seed_start = make_start("owner-a", "pg-seeded-run", make_budget(), 10);
        publish_checked(v2_store, "owner-a", {}, seed_start);

        (void)populate_solo_zero_archival_multi_seq(v2_store, "owner-b", "pg-ob-run");
    }

    PostgreSQLProgramTransitionStore v3_store(url_, pg_v3_opts());
    const auto                       s_cur = v3_store.load_run_publication_head_sync("owner-a", "pg-seeded-run");
    ASSERT_TRUE(s_cur.has_value());
    const auto s_end =
        make_terminal_next({s_cur->run_record, s_cur->journal_record, {}, {}}, 40, ContinuationState::Completed, false);
    publish_checked(v3_store, "owner-a", s_cur->journal_record.id, s_end);

    ProgramTransitionLegacyReencodeOptions opt;
    opt.migration_name = "pg-protect-mp";
    opt.max_units      = 2;
    const auto res1    = v3_store.reencode_finished_legacy_sync("owner-a", opt);
    EXPECT_EQ(res1.status, ProgramTransitionLegacyReencodeStatus::PartialProgress) << res1.detail;
    EXPECT_EQ(res1.reencoded_runs, 2U);      // pg-ready-p, pg-ready-c1
    EXPECT_EQ(res1.reencoded_lineages, 1U);  // pg-ready-p lineage
    EXPECT_EQ(res1.reencoded_relations, 0U);
    EXPECT_EQ(res1.remaining_units, 2U);     // pg-ready-c2, pg-ready-p relation
    EXPECT_EQ(res1.pass_count, 1U);
    EXPECT_EQ(res1.skipped_live_runs, 4U);
    EXPECT_EQ(res1.skipped_live_lineages, 2U);
    EXPECT_EQ(res1.skipped_open_relations, 1U);
    EXPECT_EQ(res1.skipped_seeded_streams, 1U);

    opt.max_units   = 0;
    const auto res2 = v3_store.reencode_finished_legacy_sync("owner-a", opt);
    EXPECT_EQ(res2.status, ProgramTransitionLegacyReencodeStatus::PartialProgress) << res2.detail;
    EXPECT_EQ(res2.reencoded_runs, 1U);      // pg-ready-c2
    EXPECT_EQ(res2.reencoded_lineages, 0U);
    EXPECT_EQ(res2.reencoded_relations, 1U); // pg-ready-p relation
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

    EXPECT_EQ(pg_query_i64(conn(), "SELECT COUNT(*) FROM neograph_program_transition_run_heads_v2 WHERE owner_scope='owner-b'"),
              1);
    EXPECT_EQ(pg_query_i64(conn(), "SELECT COUNT(*) FROM neograph_program_transition_run_heads_v2 "
                                   "WHERE owner_scope='owner-a' AND run_id='pg-ready-p'"),
              0);
    EXPECT_TRUE(v3_store.load_sync("owner-b", "pg-ob-run").has_value());
}

TEST_F(PostgresV3ReencodeDbTest, MaxUnitsBatchingMigrationStateAndResume) {
    std::vector<ReadCoordinates> coords;
    {
        PostgreSQLProgramTransitionStore v2_store(url_, pg_v2_opts());
        for (int i = 0; i < 12; ++i) {
            coords.push_back(populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "pg-batch-" + std::to_string(i)));
        }
    }
    std::vector<Snapshot23> pre;
    {
        PostgreSQLProgramTransitionStore v2_reader(url_, pg_v2_opts());
        for (const auto& q : coords) pre.push_back(capture_all_23(v2_reader, "owner-a", q));
    }

    PostgreSQLProgramTransitionStore   v3_store(url_, pg_v3_opts());
    ProgramTransitionLegacyReencodeOptions opt;
    opt.migration_name = "pg-batch-m1";
    opt.max_units      = 5;

    const auto r1 = v3_store.reencode_finished_legacy_sync("owner-a", opt);
    EXPECT_EQ(r1.status, ProgramTransitionLegacyReencodeStatus::PartialProgress);
    EXPECT_EQ(r1.reencoded_runs, 5U);
    EXPECT_EQ(r1.remaining_units, 7U);
    EXPECT_EQ(pg_query_i64(conn(), "SELECT status FROM " + pg_table("migration_state") +
                                       " WHERE owner_scope='owner-a' AND migration_name='pg-batch-m1'"),
              0);
    EXPECT_EQ(pg_query_i64(conn(), "SELECT reencoded_runs FROM " + pg_table("migration_state") +
                                       " WHERE owner_scope='owner-a' AND migration_name='pg-batch-m1'"),
              5);

    const auto r2 = v3_store.reencode_finished_legacy_sync("owner-a", opt);
    EXPECT_EQ(r2.status, ProgramTransitionLegacyReencodeStatus::PartialProgress);
    EXPECT_EQ(r2.reencoded_runs, 5U);
    EXPECT_EQ(r2.remaining_units, 2U);

    opt.max_units = 0;
    const auto r3 = v3_store.reencode_finished_legacy_sync("owner-a", opt);
    EXPECT_EQ(r3.status, ProgramTransitionLegacyReencodeStatus::Completed);
    EXPECT_EQ(r3.reencoded_runs, 2U);
    EXPECT_EQ(r3.remaining_units, 0U);
    EXPECT_EQ(pg_query_i64(conn(), "SELECT status FROM " + pg_table("migration_state") +
                                       " WHERE owner_scope='owner-a' AND migration_name='pg-batch-m1'"),
              1);
    EXPECT_EQ(pg_query_i64(conn(), "SELECT reencoded_runs FROM " + pg_table("migration_state") +
                                       " WHERE owner_scope='owner-a' AND migration_name='pg-batch-m1'"),
              12);

    assert_all_16_pg_v2_tables_empty_for_owner(conn(), "owner-a");
    for (std::size_t i = 0; i < coords.size(); ++i) {
        expect_parity_23(pre[i], capture_all_23(v3_store, "owner-a", coords[i]), coords[i].run_id);
    }
}

TEST_F(PostgresV3ReencodeDbTest, PostReencodeSlice16GcCleansReencodedStream) {
    ReadCoordinates adopt_q, rel_p_q, survive_q;
    {
        PostgreSQLProgramTransitionStore v2_store(url_, pg_v2_opts());
        adopt_q   = populate_adopted_s_init_gt1_run(v2_store, "owner-a", "pg-gc-adopt");
        auto fam  = populate_closed_relation_family(v2_store, "owner-a", "pg-gc-rel-p", {"pg-gc-rel-c1"});
        rel_p_q   = fam.front();
        survive_q = populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "pg-gc-survive");
    }
    Snapshot23 survive_pre;
    {
        PostgreSQLProgramTransitionStore v2_reader(url_, pg_v2_opts());
        survive_pre = capture_all_23(v2_reader, "owner-a", survive_q);
    }

    PostgreSQLProgramTransitionStore v3_store(url_, pg_v3_opts());
    ASSERT_EQ(v3_store.reencode_finished_legacy_sync("owner-a").status, ProgramTransitionLegacyReencodeStatus::Completed);
    EXPECT_TRUE(lookup_pg_reencoded_stream(conn(), "owner-a", 1, "run", "run_id", "pg-gc-adopt").has_value());
    EXPECT_TRUE(lookup_pg_reencoded_stream(conn(), "owner-a", 2, "run", "run_id", "pg-gc-rel-p").has_value());
    EXPECT_TRUE(lookup_pg_reencoded_stream(conn(), "owner-a", 1, "run", "run_id", "pg-gc-survive").has_value());

    ProgramTransitionGcOptions gc_opt;
    gc_opt.backfill_missing_edges         = true;
    gc_opt.retire_run_ids                 = {"pg-gc-adopt", "pg-gc-rel-p", "pg-gc-rel-c1"};
    gc_opt.retire_lineage_ids             = {adopt_q.lineage_id, rel_p_q.lineage_id};
    gc_opt.retire_relation_parent_run_ids = {"pg-gc-rel-p"};
    const auto gc_res                     = v3_store.collect_garbage_sync("owner-a", gc_opt);
    EXPECT_EQ(gc_res.status, ProgramTransitionGcStatus::Collected) << gc_res.detail;

    EXPECT_FALSE(lookup_pg_reencoded_stream(conn(), "owner-a", 1, "run", "run_id", "pg-gc-adopt").has_value());
    EXPECT_FALSE(lookup_pg_reencoded_stream(conn(), "owner-a", 2, "run", "run_id", "pg-gc-rel-p").has_value());
    EXPECT_TRUE(lookup_pg_reencoded_stream(conn(), "owner-a", 1, "run", "run_id", "pg-gc-survive").has_value());
    expect_parity_23(survive_pre, capture_all_23(v3_store, "owner-a", survive_q), "pg-gc-survive");
}

TEST_F(PostgresV3ReencodeDbTest, FailClosedTamperDetectionColdAndWarm) {
    {
        PostgreSQLProgramTransitionStore v2_store(url_, pg_v2_opts());
        (void)populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "pg-tamp-run");
        (void)populate_closed_relation_family(v2_store, "owner-a", "pg-tamp-rel-p", {"pg-tamp-rel-c1"});
    }

    PostgreSQLProgramTransitionStore v3_store(url_, pg_v3_opts());
    ASSERT_EQ(v3_store.reencode_finished_legacy_sync("owner-a").status, ProgramTransitionLegacyReencodeStatus::Completed);
    (void)populate_solo_zero_archival_multi_seq(v3_store, "owner-a", "pg-native-n3");

    ASSERT_EQ(v3_store.load_events_sync("owner-a", "pg-tamp-run", 0).size(), 2U);
    ASSERT_TRUE(v3_store.load_child_relation_head_sync("owner-a", "pg-tamp-rel-p").has_value());
    ASSERT_TRUE(v3_store.load_sync("owner-a", "pg-native-n3").has_value());
    ASSERT_FALSE(lookup_pg_reencoded_stream(conn(), "owner-a", 1, "run", "run_id", "pg-native-n3").has_value());

    enable_raw_pg_writer_gen(conn());

    // Delete reencoded_stream for re-encoded run -> warm & cold fail closed
    (void)exec_pg(conn(), "DELETE FROM " + pg_table("reencoded_stream") +
                              " WHERE stream_kind = 1 AND subject_ordinal = (SELECT r.ordinal FROM " + pg_table("run") +
                              " r JOIN " + pg_table("owner") +
                              " o ON o.ordinal=r.owner_ordinal WHERE o.owner_scope='owner-a' AND r.run_id='pg-tamp-run')");
    EXPECT_THROW((void)v3_store.load_events_sync("owner-a", "pg-tamp-run", 0), std::exception);
    EXPECT_THROW(v3_store.verify_stored_history_sync("owner-a", "pg-tamp-run"), std::exception);
    {
        PostgreSQLProgramTransitionStore cold(url_, pg_v3_opts());
        EXPECT_THROW((void)cold.load_events_sync("owner-a", "pg-tamp-run", 0), std::exception);
    }

    // Delete reencoded_stream for re-encoded relation -> warm & cold fail closed
    (void)exec_pg(conn(),
                  "DELETE FROM " + pg_table("reencoded_stream") +
                      " WHERE stream_kind = 2 AND subject_ordinal = (SELECT r.ordinal FROM " + pg_table("run") +
                      " r JOIN " + pg_table("owner") +
                      " o ON o.ordinal=r.owner_ordinal WHERE o.owner_scope='owner-a' AND r.run_id='pg-tamp-rel-p')");
    EXPECT_THROW((void)v3_store.load_child_relation_head_sync("owner-a", "pg-tamp-rel-p"), std::exception);
    {
        PostgreSQLProgramTransitionStore cold(url_, pg_v3_opts());
        EXPECT_THROW((void)cold.load_child_relations_sync("owner-a", "pg-tamp-rel-p", false), std::exception);
    }

    // Delete segment 1 of native v3 N=3 run -> warm & cold fail closed (clear incoming segment_edge FK first)
    (void)exec_pg(conn(),
                  "DELETE FROM " + pg_table("segment_edge") +
                      " WHERE dst_stream_kind = 1 AND dst_run_sequence = 1 AND dst_run_ordinal = (SELECT r.ordinal FROM " +
                      pg_table("run") + " r JOIN " + pg_table("owner") +
                      " o ON o.ordinal=r.owner_ordinal WHERE o.owner_scope='owner-a' AND r.run_id='pg-native-n3')");
    (void)exec_pg(conn(),
                  "DELETE FROM " + pg_table("run_segment") + " WHERE sequence = 1 AND run_ordinal = (SELECT r.ordinal FROM " +
                      pg_table("run") + " r JOIN " + pg_table("owner") +
                      " o ON o.ordinal=r.owner_ordinal WHERE o.owner_scope='owner-a' AND r.run_id='pg-native-n3')");
    EXPECT_THROW((void)v3_store.load_events_sync("owner-a", "pg-native-n3", 0), std::exception);
    EXPECT_THROW(v3_store.verify_stored_history_sync("owner-a", "pg-native-n3"), std::exception);
    {
        PostgreSQLProgramTransitionStore cold(url_, pg_v3_opts());
        EXPECT_THROW((void)cold.load_events_sync("owner-a", "pg-native-n3", 0), std::exception);
    }
}

#if NEOGRAPH_BUILD_THREADS
TEST_F(PostgresV3ReencodeDbTest, ConcurrentMultiSlotReadersDuringReencode) {
    std::vector<ReadCoordinates> coords;
    {
        PostgreSQLProgramTransitionStore v2_store(url_, pg_v2_opts());
        for (int i = 0; i < 20; ++i) {
            coords.push_back(populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "pg-conc-" + std::to_string(i)));
        }
        const auto lin = populate_two_gen_lineage(v2_store, "owner-a", "pg-conc-l1-r1", "pg-conc-l1-r2");
        coords.push_back(lin.first);
        coords.push_back(lin.second);
        for (const auto& c : populate_closed_relation_family(v2_store, "owner-a", "pg-conc-rel-p", {"pg-conc-rel-c1"})) {
            coords.push_back(c);
        }
    }
    std::vector<Snapshot23> pre;
    {
        PostgreSQLProgramTransitionStore v2_reader(url_, pg_v2_opts());
        for (const auto& q : coords) pre.push_back(capture_all_23(v2_reader, "owner-a", q));
    }

    PostgreSQLProgramTransitionStore writer_store(url_, pg_v3_opts());
    std::atomic<bool>                done{false};
    std::atomic<std::uint64_t>       reads_completed{0};
    std::vector<std::string>         errors(4);
    std::vector<std::thread>         readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&, t]() {
            try {
                std::optional<PostgreSQLProgramTransitionStore> owned_reader;
                if (t > 0) {
                    owned_reader.emplace(url_, pg_v3_opts());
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
    batch.migration_name = "pg-conc-mig";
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
    assert_all_16_pg_v2_tables_empty_for_owner(conn(), "owner-a");
    for (std::size_t i = 0; i < coords.size(); ++i) {
        expect_parity_23(pre[i], capture_all_23(writer_store, "owner-a", coords[i]), "pg-final:" + coords[i].run_id);
    }
}

TEST_F(PostgresV3ReencodeDbTest, ConcurrentOwnerLockContentionWithLiveWrites) {
    std::vector<ReadCoordinates> finished_coords;
    {
        PostgreSQLProgramTransitionStore v2_store(url_, pg_v2_opts());
        for (int i = 0; i < 12; ++i) {
            finished_coords.push_back(
                populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "pg-lock-fin-" + std::to_string(i)));
        }
    }
    std::vector<Snapshot23> pre;
    {
        PostgreSQLProgramTransitionStore v2_reader(url_, pg_v2_opts());
        for (const auto& q : finished_coords) pre.push_back(capture_all_23(v2_reader, "owner-a", q));
    }

    PostgreSQLProgramTransitionStore live_writer(url_, pg_v3_opts());
    const auto                       b         = make_budget();
    auto                             live_head = make_start("owner-a", "pg-lock-live", b, 10);
    publish_checked(live_writer, "owner-a", {}, live_head);

    std::atomic<bool> reenc_done{false};
    std::string       live_error;
    std::uint64_t     live_seq = 1;
    std::thread       writer_thread([&]() {
        try {
            while (!reenc_done.load(std::memory_order_acquire) || live_seq < 6) {
                const std::uint64_t next_s = live_seq + 1;
                auto j_next = ProgramJournalRecord::create(
                    {live_head.journal_record.id, "pg-lock-live", digest('1'), digest('2'), next_s,
                     {"root", ContinuationState::Running, 1}, b, {}, std::nullopt,
                     static_cast<std::int64_t>(next_s * 10)});
                auto rdata          = copy_run_data(live_head.run_record);
                rdata.journal_head  = j_next.id;
                rdata.updated_at_ms = static_cast<std::int64_t>(next_s * 10);
                ProgramTransitionPublication p_next{ProgramRunRecord::create(std::move(rdata)), std::move(j_next), {}, {}};
                publish_checked(live_writer, "owner-a", live_head.journal_record.id, p_next);
                live_head = std::move(p_next);
                live_seq  = next_s;
                if (live_seq >= 40 && reenc_done.load(std::memory_order_acquire)) break;
            }
        } catch (const std::exception& e) {
            live_error = e.what();
        }
    });

    PostgreSQLProgramTransitionStore   reenc_store(url_, pg_v3_opts());
    ProgramTransitionLegacyReencodeOptions batch;
    batch.migration_name = "pg-lock-mig";
    batch.max_units      = 2;
    while (true) {
        const auto res = reenc_store.reencode_finished_legacy_sync("owner-a", batch);
        if (res.status == ProgramTransitionLegacyReencodeStatus::Completed ||
            res.status == ProgramTransitionLegacyReencodeStatus::NothingToReencode) {
            break;
        }
        ASSERT_EQ(res.status, ProgramTransitionLegacyReencodeStatus::PartialProgress) << res.detail;
    }
    reenc_done.store(true, std::memory_order_release);
    writer_thread.join();
    EXPECT_TRUE(live_error.empty()) << live_error;
    EXPECT_EQ(pg_query_i64(conn(), "SELECT COUNT(*) FROM pg_locks WHERE locktype = 'advisory' AND granted"), 0);

    for (std::size_t i = 0; i < finished_coords.size(); ++i) {
        expect_parity_23(pre[i], capture_all_23(reenc_store, "owner-a", finished_coords[i]),
                         "pg-lock:" + finished_coords[i].run_id);
    }
    const auto live_latest = reenc_store.latest_sync("owner-a", "pg-lock-live");
    ASSERT_TRUE(live_latest.has_value());
    EXPECT_EQ(live_latest->sequence, live_seq);
}
#endif

TEST_F(PostgresV3ReencodeDbTest, MultiOwnerDefaultMigrationStateIsolation) {
    {
        PostgreSQLProgramTransitionStore v2_store(url_, pg_v2_opts());
        for (int i = 0; i < 3; ++i) {
            (void)populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "pg-mo-a-" + std::to_string(i));
        }
        for (int i = 0; i < 2; ++i) {
            (void)populate_solo_zero_archival_multi_seq(v2_store, "owner-b", "pg-mo-b-" + std::to_string(i));
        }
    }
    PostgreSQLProgramTransitionStore v3_store(url_, pg_v3_opts());
    const auto                       res_a = v3_store.reencode_finished_legacy_sync("owner-a");
    EXPECT_EQ(res_a.status, ProgramTransitionLegacyReencodeStatus::Completed);
    EXPECT_EQ(res_a.pass_count, 1U);
    EXPECT_EQ(res_a.reencoded_runs, 3U);

    const auto res_b = v3_store.reencode_finished_legacy_sync("owner-b");
    EXPECT_EQ(res_b.status, ProgramTransitionLegacyReencodeStatus::Completed);
    EXPECT_EQ(res_b.pass_count, 1U);
    EXPECT_EQ(res_b.reencoded_runs, 2U);

    EXPECT_EQ(pg_query_i64(conn(),
                           "SELECT reencoded_runs FROM " + pg_table("migration_state") +
                               " WHERE owner_scope='owner-a' AND migration_name='v2-to-v3-finished-runs-v1'"),
              3);
    EXPECT_EQ(pg_query_i64(conn(),
                           "SELECT reencoded_runs FROM " + pg_table("migration_state") +
                               " WHERE owner_scope='owner-b' AND migration_name='v2-to-v3-finished-runs-v1'"),
              2);

    const auto res_a2 = v3_store.reencode_finished_legacy_sync("owner-a");
    EXPECT_EQ(res_a2.status, ProgramTransitionLegacyReencodeStatus::NothingToReencode);
    EXPECT_EQ(res_a2.pass_count, 1U);
    EXPECT_EQ(pg_query_i64(conn(),
                           "SELECT pass_count FROM " + pg_table("migration_state") +
                               " WHERE owner_scope='owner-b' AND migration_name='v2-to-v3-finished-runs-v1'"),
              1);
}

TEST_F(PostgresV3ReencodeDbTest, ColdClosedReadsOnMultiSegmentReencodedStreamsZeroMisses) {
    {
        PostgreSQLProgramTransitionStore v2_store(url_, pg_v2_opts());
        (void)populate_solo_zero_archival_multi_seq(v2_store, "owner-a", "pg-miss-solo");
        (void)populate_adopted_s_init_gt1_run(v2_store, "owner-a", "pg-miss-adopt");
        (void)populate_closed_relation_family(v2_store, "owner-a", "pg-miss-rel", {"pg-miss-c1", "pg-miss-c2"});
    }
    {
        PostgreSQLProgramTransitionStore v3_store(url_, pg_v3_opts());
        ASSERT_EQ(v3_store.reencode_finished_legacy_sync("owner-a").status, ProgramTransitionLegacyReencodeStatus::Completed);
    }

    {
        PostgreSQLProgramTransitionStore cold(url_, pg_v3_opts());
        EXPECT_TRUE(cold.load_sync("owner-a", "pg-miss-solo").has_value());
        EXPECT_EQ(PostgresStoreTestAccess::v3_read_misses(cold), 0U)
            << "last miss: " << PostgresStoreTestAccess::v3_last_read_miss(cold);
        EXPECT_EQ(PostgresStoreTestAccess::v3_read_retries(cold), 0U);
    }
    {
        PostgreSQLProgramTransitionStore cold(url_, pg_v3_opts());
        EXPECT_TRUE(cold.load_sync("owner-a", "pg-miss-adopt").has_value());
        EXPECT_EQ(PostgresStoreTestAccess::v3_read_misses(cold), 0U)
            << "last miss: " << PostgresStoreTestAccess::v3_last_read_miss(cold);
        EXPECT_EQ(PostgresStoreTestAccess::v3_read_retries(cold), 0U);
    }
    {
        PostgreSQLProgramTransitionStore cold(url_, pg_v3_opts());
        EXPECT_TRUE(cold.load_child_relation_head_sync("owner-a", "pg-miss-rel").has_value());
        EXPECT_EQ(PostgresStoreTestAccess::v3_read_misses(cold), 0U)
            << "last miss: " << PostgresStoreTestAccess::v3_last_read_miss(cold);
        EXPECT_EQ(PostgresStoreTestAccess::v3_read_retries(cold), 0U);
    }
    {
        PostgreSQLProgramTransitionStore cold(url_, pg_v3_opts());
        EXPECT_TRUE(cold.load_child_relation_sync("owner-a", "pg-miss-rel", "pg-miss-c1").has_value());
        EXPECT_EQ(PostgresStoreTestAccess::v3_read_misses(cold), 0U)
            << "last miss: " << PostgresStoreTestAccess::v3_last_read_miss(cold);
        EXPECT_EQ(PostgresStoreTestAccess::v3_read_retries(cold), 0U);
    }
}

TEST_F(PostgresV3ReencodeDbTest, LongAdoptedRunIndexesRefByOrdinalWriteRefusalAndSupersededPredecessor) {
    ReadCoordinates                    long_q;
    std::pair<ReadCoordinates, ReadCoordinates> sup_q;
    std::vector<ReadCoordinates>       rel_q;
    {
        PostgreSQLProgramTransitionStore v2_store(url_, pg_v2_opts());
        long_q = populate_long_adopted_run(v2_store, "owner-a", "pg-long-adopt");
        sup_q  = populate_two_gen_lineage(v2_store, "owner-a", "pg-sup-r1", "pg-sup-r2");
        rel_q  = populate_closed_relation_family(v2_store, "owner-a", "pg-fin-rel-p", {"pg-fin-rel-c1", "pg-fin-rel-c2"});
    }
    Snapshot23 pre_long, pre_sup1, pre_sup2, pre_rel;
    {
        PostgreSQLProgramTransitionStore v2_reader(url_, pg_v2_opts());
        pre_long = capture_all_23(v2_reader, "owner-a", long_q);
        pre_sup1 = capture_all_23(v2_reader, "owner-a", sup_q.first);
        pre_sup2 = capture_all_23(v2_reader, "owner-a", sup_q.second);
        pre_rel  = capture_all_23(v2_reader, "owner-a", rel_q.front());
    }

    {
        PostgreSQLProgramTransitionStore v3_store(url_, pg_v3_opts());
        ASSERT_EQ(v3_store.reencode_finished_legacy_sync("owner-a").status, ProgramTransitionLegacyReencodeStatus::Completed);
        assert_all_16_pg_v2_tables_empty_for_owner(conn(), "owner-a");
    }

    const auto long_meta = lookup_pg_reencoded_stream(conn(), "owner-a", 1, "run", "run_id", "pg-long-adopt");
    ASSERT_TRUE(long_meta.has_value());
    EXPECT_EQ(long_meta->head_sequence, 12);
    ASSERT_TRUE(long_meta->initial_sequence.has_value());
    EXPECT_EQ(*long_meta->initial_sequence, 3);

    const auto rel_meta = lookup_pg_reencoded_stream(conn(), "owner-a", 2, "run", "run_id", "pg-fin-rel-p");
    ASSERT_TRUE(rel_meta.has_value());
    EXPECT_GT(rel_meta->head_sequence, 1);

    // Verify kReadRunRefByOrdinalSql and kReadRelationRefByOrdinalSql report exact first_sequence on re-encoded streams.
    const std::string long_ord_s = std::to_string(pg_query_i64(
        conn(), "SELECT r.ordinal FROM " + pg_table("run") + " r JOIN " + pg_table("owner") +
                    " o ON o.ordinal=r.owner_ordinal WHERE o.owner_scope='owner-a' AND r.run_id='pg-long-adopt'"));
    const std::string rel_ord_s = std::to_string(pg_query_i64(
        conn(), "SELECT r.ordinal FROM " + pg_table("run") + " r JOIN " + pg_table("owner") +
                    " o ON o.ordinal=r.owner_ordinal WHERE o.owner_scope='owner-a' AND r.run_id='pg-fin-rel-p'"));
    {
        const auto res = exec_pg_params(conn(), schema::kReadRunRefByOrdinalSql, std::array{PgParam::text(long_ord_s)});
        ASSERT_EQ(PQntuples(res.get()), 1);
        ASSERT_GE(PQnfields(res.get()), 9);
        EXPECT_EQ(std::string(PQgetvalue(res.get(), 0, 8), static_cast<std::size_t>(PQgetlength(res.get(), 0, 8))),
                  "3");
    }
    {
        const auto res =
            exec_pg_params(conn(), schema::kReadRelationRefByOrdinalSql, std::array{PgParam::text(rel_ord_s)});
        ASSERT_EQ(PQntuples(res.get()), 1);
        ASSERT_GE(PQnfields(res.get()), 5);
        EXPECT_EQ(std::string(PQgetvalue(res.get(), 0, 4), static_cast<std::size_t>(PQgetlength(res.get(), 0, 4))),
                  std::to_string(rel_meta->head_sequence));
    }

    // Verify kSeedRunIndexRowsSql and kSeedRunIndexRowsBatchSql include effect row at S_init = 3 when head - S_init >= 8.
    const std::string owner_s = "owner-a";
    const std::string run_s   = "pg-long-adopt";
    const std::string frame_s = "8";
    const std::string arr_s   = "{pg-long-adopt}";
    {
        const auto res = exec_pg_params(
            conn(), schema::kSeedRunIndexRowsSql,
            std::array{PgParam::text(owner_s), PgParam::text(run_s), PgParam::text(frame_s)});
        bool saw_s_init = false;
        bool saw_head   = false;
        for (int r = 0; r < PQntuples(res.get()); ++r) {
            const auto seq = std::stoll(
                std::string(PQgetvalue(res.get(), r, 2), static_cast<std::size_t>(PQgetlength(res.get(), r, 2))));
            if (seq == 3) saw_s_init = true;
            if (seq == 12) saw_head = true;
        }
        EXPECT_TRUE(saw_s_init);
        EXPECT_TRUE(saw_head);
    }
    {
        const auto res = exec_pg_params(
            conn(), schema::kSeedRunIndexRowsBatchSql,
            std::array{PgParam::text(owner_s), PgParam::text(arr_s), PgParam::text(frame_s)});
        bool saw_s_init = false;
        bool saw_head   = false;
        for (int r = 0; r < PQntuples(res.get()); ++r) {
            const auto seq = std::stoll(
                std::string(PQgetvalue(res.get(), r, 3), static_cast<std::size_t>(PQgetlength(res.get(), r, 3))));
            if (seq == 3) saw_s_init = true;
            if (seq == 12) saw_head = true;
        }
        EXPECT_TRUE(saw_s_init);
        EXPECT_TRUE(saw_head);
    }

    // Cold reads on S_init = 3, head_sequence = 12 (head - S_init >= 8): 0 misses, 0 retries across run & history reads,
    // plus full 23-method parity.
    {
        PostgreSQLProgramTransitionStore cold(url_, pg_v3_opts());
        EXPECT_TRUE(cold.load_sync("owner-a", "pg-long-adopt").has_value());
        EXPECT_TRUE(cold.load_run_publication_head_sync("owner-a", "pg-long-adopt").has_value());
        EXPECT_FALSE(cold.load_javascript_commands_sync("owner-a", "pg-long-adopt", 0).empty());
        EXPECT_FALSE(cold.load_javascript_commands_sync("owner-a", "pg-long-adopt", 1).empty());
        EXPECT_TRUE(cold.load_command_publication_head_sync("owner-a", "pg-long-adopt").has_value());
        (void)cold.load_migration_plan_sync("owner-a", "pg-long-adopt");
        EXPECT_TRUE(cold.load_lineage_sync("owner-a", long_q.lineage_id).has_value());
        EXPECT_TRUE(cold.load_run_lineage_sync("owner-a", "pg-long-adopt").has_value());
        EXPECT_TRUE(cold.load_generation_sync("owner-a", long_q.lineage_id, 1).has_value());
        EXPECT_FALSE(cold.load_events_sync("owner-a", "pg-long-adopt", 0).empty());
        EXPECT_FALSE(cold.load_effects_sync("owner-a", "pg-long-adopt", 0).empty());
        EXPECT_FALSE(cold.load_context_publications_sync("owner-a", "pg-long-adopt").empty());
        EXPECT_FALSE(cold.load_hook_outbox_entries_sync("owner-a", "pg-long-adopt").empty());
        EXPECT_FALSE(cold.load_child_syntheses_sync("owner-a", "pg-long-adopt").empty());
        cold.verify_stored_history_sync("owner-a", "pg-long-adopt");
        EXPECT_EQ(PostgresStoreTestAccess::v3_read_misses(cold), 0U)
            << "last miss: " << PostgresStoreTestAccess::v3_last_read_miss(cold);
        EXPECT_EQ(PostgresStoreTestAccess::v3_read_retries(cold), 0U);
        // load_generation_initial_publication_sync intentionally opens in Open (walks_history = true) mode to pivot
        // from generation_index onto the run stream with 0 retries.
        EXPECT_TRUE(cold.load_generation_initial_publication_sync("owner-a", long_q.lineage_id, 1).has_value());
        expect_parity_23(pre_long, capture_all_23(cold, "owner-a", long_q), "pg-cold-long-adopt");
        EXPECT_EQ(PostgresStoreTestAccess::v3_read_retries(cold), 0U);
    }

    // Cold Closed read on non-final superseded gen-1 predecessor ("pg-sup-r1"): 0 misses, 0 retries, full parity.
    {
        PostgreSQLProgramTransitionStore cold(url_, pg_v3_opts());
        const auto                       r1 = cold.load_sync("owner-a", "pg-sup-r1");
        ASSERT_TRUE(r1.has_value());
        EXPECT_EQ(r1->continuation().state, ContinuationState::Running);
        EXPECT_EQ(PostgresStoreTestAccess::v3_read_misses(cold), 0U)
            << "last miss: " << PostgresStoreTestAccess::v3_last_read_miss(cold);
        EXPECT_EQ(PostgresStoreTestAccess::v3_read_retries(cold), 0U);
        expect_parity_23(pre_sup1, capture_all_23(cold, "owner-a", sup_q.first), "pg-cold-sup-r1");
        expect_parity_23(pre_sup2, capture_all_23(cold, "owner-a", sup_q.second), "pg-cold-sup-r2");
    }

    // PG write-path refusal on finalized multi-child re-encoded parent ("pg-fin-rel-p") with 0 v3_seed_misses.
    {
        PostgreSQLProgramTransitionStore cold_w(url_, pg_v3_opts());
        const RunBudget                  child_grant{1000, 100, 100, 1, 10, 10, 0, 0, 0};
        const ProgramChildRecord         new_child{
            "pg-fin-rel-c-extra", digest('7'), "link-extra",
            ProgramPersistedInvocation{{{"run", "pg-fin-rel-c-extra"}}, child_grant, "trace-extra", "pg-fin-rel-p", 1},
            ProgramChildState::Dispatched, std::nullopt, 0};
        const auto ins_out = cold_w.insert_child_relation_sync("owner-a", "pg-fin-rel-p", 1, new_child);
        EXPECT_EQ(ins_out.status, ProgramChildRelationStatus::Refused);
        EXPECT_TRUE(ins_out.refusal == ProgramChildRelationRefusal::Closed ||
                    ins_out.refusal == ProgramChildRelationRefusal::ParentNotRunning)
            << "unexpected refusal: " << to_string(ins_out.refusal);

        const auto existing_row = cold_w.load_child_relation_sync("owner-a", "pg-fin-rel-p", "pg-fin-rel-c1");
        ASSERT_TRUE(existing_row.has_value());
        ProgramChildRecord upd_child = existing_row->child();
        upd_child.state              = ProgramChildState::Cancelled;
        const auto upd_out =
            cold_w.update_child_relation_sync("owner-a", "pg-fin-rel-p", 1, existing_row->row_version(), upd_child);
        EXPECT_EQ(upd_out.status, ProgramChildRelationStatus::Refused);
        EXPECT_EQ(upd_out.refusal, ProgramChildRelationRefusal::InvalidTransition)
            << "unexpected refusal: " << to_string(upd_out.refusal);
        EXPECT_EQ(PostgresStoreTestAccess::v3_seed_misses(cold_w), 0U)
            << "last seed miss: " << PostgresStoreTestAccess::v3_last_seed_miss(cold_w);
        expect_parity_23(pre_rel, capture_all_23(cold_w, "owner-a", rel_q.front()), "pg-post-refusal-rel");
    }
}

}  // namespace
}  // namespace neograph::program::detail::postgres_v3
