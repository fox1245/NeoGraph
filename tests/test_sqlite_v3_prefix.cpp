#include "fixtures/memory_v3_reads_fixtures.h"

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_schema.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_mixed_reads.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_sql.h"
#include "sqlite_v3_writer.h"
#include "transition_validator.h"

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3 {
namespace {

namespace mv3 = neograph::program::detail::memory_v3;
namespace rv3 = neograph::program::detail::record_v3;
namespace tr  = neograph::program::detail::transition;

struct MemoryDb {
    sqlite3* db = nullptr;

    MemoryDb() {
        if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
            const std::string msg = db ? sqlite3_errmsg(db) : "sqlite3_open_v2 failed";
            if (db) sqlite3_close(db);
            db = nullptr;
            throw std::runtime_error(msg);
        }
        exec(schema::kEnableForeignKeysSql);
    }

    ~MemoryDb() {
        if (db != nullptr) sqlite3_close(db);
    }

    MemoryDb(const MemoryDb&)            = delete;
    MemoryDb& operator=(const MemoryDb&) = delete;

    void exec(std::string_view sql) const {
        char*             err = nullptr;
        const std::string copy(sql);
        if (sqlite3_exec(db, copy.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
            const std::string msg = err ? err : sqlite3_errmsg(db);
            sqlite3_free(err);
            throw std::runtime_error(msg);
        }
    }

    void init_v3(const SqliteV3Statements& sql,
                 bool                      insert_store_header = true,
                 std::int64_t              write_format        = schema::kV3WriteFormat) const {
        for (const auto& ddl : sql.create_table_statements) {
            exec(ddl);
        }
        for (const auto& ddl : sql.create_index_statements) {
            exec(ddl);
        }
        if (insert_store_header) {
            sqlite3_stmt* stmt = nullptr;
            if (sqlite3_prepare_v2(db, sql.insert_store_header.c_str(),
                                   static_cast<int>(sql.insert_store_header.size()), &stmt, nullptr) != SQLITE_OK) {
                throw std::runtime_error(sqlite3_errmsg(db));
            }
            if (sqlite3_bind_int64(stmt, 1, schema::kFormatVersion) != SQLITE_OK ||
                sqlite3_bind_int64(stmt, 2, write_format) != SQLITE_OK ||
                sqlite3_bind_int64(stmt, 3, schema::kMetadataVersion) != SQLITE_OK) {
                const std::string msg = sqlite3_errmsg(db);
                sqlite3_finalize(stmt);
                throw std::runtime_error(msg);
            }
            const int rc = sqlite3_step(stmt);
            sqlite3_finalize(stmt);
            if (rc != SQLITE_DONE) {
                throw std::runtime_error(sqlite3_errmsg(db));
            }
        }
    }

    [[nodiscard]] int count_rows(std::string_view table_name) const {
        const std::string sql  = "SELECT COUNT(*) FROM main." + std::string(table_name) + ";";
        sqlite3_stmt*     stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        int count = 0;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            count = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
        return count;
    }

    [[nodiscard]] bool has_table(std::string_view table_name) const {
        static constexpr std::string_view kSql =
            "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?1;";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, kSql.data(), static_cast<int>(kSql.size()), &stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        sqlite3_bind_text(stmt, 1, table_name.data(), static_cast<int>(table_name.size()), SQLITE_TRANSIENT);
        const int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        return rc == SQLITE_ROW;
    }
};

class ThrowingV2Backend final : public SqliteV2ReadBackend {
public:
    [[noreturn]] static void fail() { throw std::runtime_error("unexpected legacy v2 backend call"); }

    std::optional<ProgramRunPublicationHead> run_publication_head(std::string_view, std::string_view) const override {
        fail();
    }
    std::optional<ProgramCommandPublicationHead> command_publication_head(std::string_view,
                                                                          std::string_view) const override {
        fail();
    }
    std::optional<ProgramRunRecord>     run(std::string_view, std::string_view) const override { fail(); }
    std::optional<ProgramJournalRecord> latest(std::string_view, std::string_view) const override { fail(); }
    std::vector<ProgramEvent>           events(std::string_view, std::string_view, std::uint64_t) const override {
        fail();
    }
    std::vector<ProgramEffectOutboxEntry> effects(std::string_view, std::string_view, std::uint64_t) const override {
        fail();
    }
    std::vector<ProgramJavaScriptCommandJournalEntry> javascript_commands(std::string_view,
                                                                          std::string_view,
                                                                          std::uint64_t) const override {
        fail();
    }
    std::vector<ProgramContextPublication> context_publications(std::string_view,
                                                                std::string_view,
                                                                std::uint64_t) const override {
        fail();
    }
    std::vector<ProgramChildSynthesisRecord> child_syntheses(std::string_view, std::string_view) const override {
        fail();
    }
    std::vector<HookOutboxEntry> hook_outbox_entries(std::string_view, std::string_view) const override { fail(); }
    void                         verify_stored_history(std::string_view, std::string_view) const override { fail(); }
    std::optional<MigrationPlan> migration_plan(std::string_view, std::string_view) const override { fail(); }
    std::optional<ProgramRunLineage> lineage(std::string_view, std::string_view) const override { fail(); }
    std::optional<std::string>       run_lineage_id(std::string_view, std::string_view) const override { fail(); }
    std::optional<ProgramRunLineage> run_lineage(std::string_view, std::string_view) const override { fail(); }
    std::optional<ProgramRunLineage> lineage_head(std::string_view,
                                                  std::string_view,
                                                  std::string_view) const override {
        fail();
    }
    std::optional<ProgramRunGeneration> generation(std::string_view,
                                                   std::string_view,
                                                   std::uint64_t) const override {
        fail();
    }
    std::optional<ProgramTransitionPublication> generation_initial_publication(std::string_view,
                                                                               std::string_view,
                                                                               std::uint64_t) const override {
        fail();
    }
    std::optional<GraphMigrationCapsule> graph_migration_capsule(std::string_view,
                                                                 std::string_view,
                                                                 std::string_view) const override {
        fail();
    }
    std::optional<ProgramExecutionLease> execution_lease(std::string_view, std::string_view) const override {
        fail();
    }
    std::optional<ProgramChildRelationHead> child_relation_head(std::string_view, std::string_view) const override {
        fail();
    }
    std::optional<ProgramChildRelation> child_relation(std::string_view,
                                                       std::string_view,
                                                       std::string_view) const override {
        fail();
    }
    std::vector<ProgramChildRelation> child_relations(std::string_view, std::string_view, bool) const override {
        fail();
    }

    V2OnlyRead<std::optional<ProgramRunPublicationHead>> run_publication_head_if_no_v3(
        std::string_view, std::string_view) const override {
        fail();
    }
    V2OnlyRead<std::optional<ProgramRunRecord>> run_if_no_v3(std::string_view, std::string_view) const override {
        fail();
    }
    V2OnlyRead<std::optional<ProgramJournalRecord>> latest_if_no_v3(std::string_view, std::string_view) const override {
        fail();
    }
    V2OnlyRead<std::vector<ProgramEvent>> events_if_no_v3(std::string_view,
                                                          std::string_view,
                                                          std::uint64_t) const override {
        fail();
    }
    V2OnlyRead<std::vector<ProgramChildRelation>> child_relations_if_no_v3(std::string_view,
                                                                           std::string_view,
                                                                           bool) const override {
        fail();
    }
};

class ThrowingTransitionReads final : public tr::TransitionReads {
public:
    [[noreturn]] static void fail() { throw std::runtime_error("unexpected legacy TransitionReads call"); }

    std::optional<GraphMigrationCapsule> graph_migration_capsule(std::string_view, std::string_view) override {
        fail();
    }
    bool effect_id_published(std::string_view, std::string_view) override { fail(); }
    tr::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(std::string_view) override { fail(); }
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view) override { fail(); }
    std::optional<ProgramRunRecord>                     run_record(std::string_view, Lock) override { fail(); }
    std::optional<ProgramRunLineage>                    lineage_head(std::string_view, Lock) override { fail(); }
    std::optional<ProgramRunGeneration>                 generation(std::string_view, std::uint64_t) override { fail(); }
    std::optional<std::string>                          run_lineage_id(std::string_view) override { fail(); }
    tr::Borrowed<std::vector<ProgramContextPublication>> context_history(std::string_view) override { fail(); }
    tr::Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(std::string_view) override { fail(); }
    tr::Borrowed<std::vector<HookOutboxEntry>>         hook_heads(std::string_view, const ProgramRunRecord&) override {
        fail();
    }
    std::optional<ProgramJournalRecord>     journal_record(std::string_view, Lock) override { fail(); }
    std::optional<ProgramChildRelationHead> relation_head(std::string_view, Lock) override { fail(); }
    std::optional<ProgramChildRelation>     relation_row(std::string_view, std::string_view, Lock) override { fail(); }
};

void write_first_publication(sqlite3*                                   db,
                             const SqliteV3Codec&                       codec,
                             const SqliteLayoutSource&                  layout,
                             const std::shared_ptr<const SqliteV3Statements>& sql,
                             std::string_view                           owner,
                             const ProgramTransitionPublication&        pub) {
    const std::string     bytes = pub.serialize_canonical();
    const tr::TransitionRequest req{owner, {}, pub.run_record.continuation().fence, pub, bytes, nullptr, nullptr};
    tr::TransitionPlan    plan;
    if (pub.run_lineage && pub.run_lineage->predecessor_head_id().has_value()) {
        plan.lineage_head_exists = true;
    }
    const mv3::PublicationWrite pw{req, plan, std::nullopt, std::nullopt};

    SqliteStage          stage(db, layout, layout.serial(), sql);
    const mv3::WritePlan wp = mv3::with_v3_read_scope(layout, [&](mv3::V3ScopedLayout scoped_layout) {
        return mv3::plan_v3_publication(stage, scoped_layout, codec.write_env(), pw);
    });
    mv3::apply_v3_write_plan(stage, wp);
    ASSERT_TRUE(validate_sqlite_stage(db, stage).ok());
    const SqliteCommitResult commit = commit_sqlite_stage(db, stage, {.sql = sql});
    ASSERT_TRUE(commit.ok()) << commit.verdict.detail;
}

TEST(SqliteV3PrefixTests, DefaultStatementsMatchGeneratedSchemaByteForByte) {
    const auto def = default_sqlite_v3_statements();
    ASSERT_NE(def, nullptr);
    EXPECT_EQ(def, default_sqlite_v3_statements());
    EXPECT_EQ(def->table_prefix, "");
    EXPECT_TRUE(def->legacy_v2_enabled);
    EXPECT_EQ(def->store_header_table, schema::kStoreHeaderTableName);
    EXPECT_EQ(def->codec_profile_table, schema::kCodecProfileTableName);

    ASSERT_EQ(def->v3_table_names.size(), schema::templates::kV3TableBaseNames.size());
    for (std::size_t i = 0; i < def->v3_table_names.size(); ++i) {
        EXPECT_EQ(def->v3_table_names[i], schema::templates::kV3TableBaseNames[i]);
    }

    ASSERT_EQ(def->create_table_statements.size(), schema::kCreateTableStatements.size());
    for (std::size_t i = 0; i < def->create_table_statements.size(); ++i) {
        EXPECT_EQ(def->create_table_statements[i], schema::kCreateTableStatements[i]);
    }
    ASSERT_EQ(def->create_index_statements.size(), schema::kCreateIndexStatements.size());
    for (std::size_t i = 0; i < def->create_index_statements.size(); ++i) {
        EXPECT_EQ(def->create_index_statements[i], schema::kCreateIndexStatements[i]);
    }
    EXPECT_EQ(def->shared_blob_table, schema::templates::kSharedBlobTableBaseName);
    EXPECT_EQ(def->segment_blob_edge_table, schema::templates::kSegmentBlobEdgeTableBaseName);

    EXPECT_EQ(def->select_store_header, schema::kSelectStoreHeaderSql);
    EXPECT_EQ(def->insert_store_header, schema::kInsertStoreHeaderSql);
    EXPECT_EQ(def->raise_store_header_write_format, schema::kRaiseStoreHeaderWriteFormatSql);
    EXPECT_EQ(def->select_codec_profiles, schema::kSelectCodecProfilesSql);
    EXPECT_EQ(def->insert_codec_profile, schema::kInsertCodecProfileSql);

    EXPECT_EQ(def->select_owner_ordinal_by_scope, schema::kSelectOwnerOrdinalByScopeSql);
    EXPECT_EQ(def->select_owner_scope_by_ordinal, schema::kSelectOwnerScopeByOrdinalSql);
    EXPECT_EQ(def->select_owner_exists_by_ordinal, schema::kSelectOwnerExistsByOrdinalSql);
    EXPECT_EQ(def->select_next_owner_ordinal, schema::kSelectNextOwnerOrdinalSql);
    EXPECT_EQ(def->insert_owner, schema::kInsertOwnerSql);
    EXPECT_EQ(def->select_lineage_ordinal_by_id, schema::kSelectLineageOrdinalByIdSql);
    EXPECT_EQ(def->select_lineage_ordinal_and_ref_by_id, schema::kSelectLineageOrdinalAndRefByIdSql);
    EXPECT_EQ(def->select_lineage_owner_by_ordinal, schema::kSelectLineageOwnerByOrdinalSql);
    EXPECT_EQ(def->select_next_lineage_ordinal, schema::kSelectNextLineageOrdinalSql);
    EXPECT_EQ(def->insert_lineage, schema::kInsertLineageSql);
    EXPECT_EQ(def->select_run_ordinal_by_id, schema::kSelectRunOrdinalByIdSql);
    EXPECT_EQ(def->select_run_ordinal_and_ref_by_id, schema::kSelectRunOrdinalAndRefByIdSql);
    EXPECT_EQ(def->select_run_owner_by_ordinal, schema::kSelectRunOwnerByOrdinalSql);
    EXPECT_EQ(def->select_run_lineage_by_ordinal, schema::kSelectRunLineageByOrdinalSql);
    EXPECT_EQ(def->select_next_run_ordinal, schema::kSelectNextRunOrdinalSql);
    EXPECT_EQ(def->insert_run, schema::kInsertRunSql);
    EXPECT_EQ(def->update_run_lineage, schema::kUpdateRunLineageSql);
    EXPECT_EQ(def->select_run_id_by_ordinal, schema::kSelectRunIdByOrdinalSql);
    EXPECT_EQ(def->select_lineage_id_by_ordinal, schema::kSelectLineageIdByOrdinalSql);

    EXPECT_EQ(def->select_run_ref, schema::kSelectRunRefSql);
    EXPECT_EQ(def->select_run_first_sequence, schema::kSelectRunFirstSequenceSql);
    EXPECT_EQ(def->insert_run_ref_if_absent, schema::kInsertRunRefIfAbsentSql);
    EXPECT_EQ(def->update_run_ref_cas, schema::kUpdateRunRefCasSql);
    EXPECT_EQ(def->select_lineage_ref, schema::kSelectLineageRefSql);
    EXPECT_EQ(def->select_lineage_first_sequence, schema::kSelectLineageFirstSequenceSql);
    EXPECT_EQ(def->insert_lineage_ref_if_absent, schema::kInsertLineageRefIfAbsentSql);
    EXPECT_EQ(def->update_lineage_ref_cas, schema::kUpdateLineageRefCasSql);
    EXPECT_EQ(def->select_relation_ref, schema::kSelectRelationRefSql);
    EXPECT_EQ(def->select_relation_first_sequence, schema::kSelectRelationFirstSequenceSql);
    EXPECT_EQ(def->select_relation_ordinal_and_ref_by_id, schema::kSelectRelationOrdinalAndRefByIdSql);
    EXPECT_EQ(def->insert_relation_ref_if_absent, schema::kInsertRelationRefIfAbsentSql);
    EXPECT_EQ(def->update_relation_ref_cas, schema::kUpdateRelationRefCasSql);

    EXPECT_EQ(def->select_run_segment_meta, schema::kSelectRunSegmentMetaSql);
    EXPECT_EQ(def->insert_run_segment, schema::kInsertRunSegmentSql);
    EXPECT_EQ(def->select_lineage_segment_meta, schema::kSelectLineageSegmentMetaSql);
    EXPECT_EQ(def->insert_lineage_segment, schema::kInsertLineageSegmentSql);
    EXPECT_EQ(def->select_relation_segment_meta, schema::kSelectRelationSegmentMetaSql);
    EXPECT_EQ(def->insert_relation_segment, schema::kInsertRelationSegmentSql);
    EXPECT_EQ(def->fetch_segments, schema::kFetchSegmentsSql);

    EXPECT_EQ(def->select_effect_id_segment, schema::kSelectEffectIdSegmentSql);
    EXPECT_EQ(def->insert_effect_id_index, schema::kInsertEffectIdIndexSql);
    EXPECT_EQ(def->select_capsule_segment, schema::kSelectCapsuleSegmentSql);
    EXPECT_EQ(def->insert_capsule_index, schema::kInsertCapsuleIndexSql);
    EXPECT_EQ(def->select_synthesis_head_segment, schema::kSelectSynthesisHeadSegmentSql);
    EXPECT_EQ(def->insert_synthesis_head_index, schema::kInsertSynthesisHeadIndexSql);
    EXPECT_EQ(def->select_generation_index, schema::kSelectGenerationIndexSql);
    EXPECT_EQ(def->insert_generation_index, schema::kInsertGenerationIndexSql);
    EXPECT_EQ(def->select_child_segment, schema::kSelectChildSegmentSql);
    EXPECT_EQ(def->select_child_segment_by_ids, schema::kSelectChildSegmentByIdsSql);
    EXPECT_EQ(def->select_has_child_row, schema::kSelectHasChildRowSql);
    EXPECT_EQ(def->select_children_of, schema::kSelectChildrenOfSql);
    EXPECT_EQ(def->insert_child_index, schema::kInsertChildIndexSql);
    EXPECT_EQ(def->select_has_any_v3_stream, schema::kSelectHasAnyV3StreamSql);

    EXPECT_EQ(def->select_gc_state, schema::kSelectGcStateSql);
    EXPECT_EQ(def->insert_gc_state_if_absent, schema::kInsertGcStateIfAbsentSql);
    EXPECT_EQ(def->bump_gc_epoch, schema::kBumpGcEpochSql);
    EXPECT_EQ(def->set_gc_edges_checked, schema::kSetGcEdgesCheckedSql);
    EXPECT_EQ(def->insert_segment_edge, schema::kInsertSegmentEdgeSql);
    EXPECT_EQ(def->select_segment_edges_by_owner, schema::kSelectSegmentEdgesByOwnerSql);
    EXPECT_EQ(def->delete_outgoing_segment_edges_by_src, schema::kDeleteOutgoingSegmentEdgesBySrcSql);
    EXPECT_EQ(def->select_owner_run_segments, schema::kSelectOwnerRunSegmentsSql);
    EXPECT_EQ(def->select_owner_lineage_segments, schema::kSelectOwnerLineageSegmentsSql);
    EXPECT_EQ(def->select_owner_relation_segments, schema::kSelectOwnerRelationSegmentsSql);
    EXPECT_EQ(def->select_owner_run_refs, schema::kSelectOwnerRunRefsSql);
    EXPECT_EQ(def->select_owner_lineage_refs, schema::kSelectOwnerLineageRefsSql);
    EXPECT_EQ(def->select_owner_relation_refs, schema::kSelectOwnerRelationRefsSql);
    EXPECT_EQ(def->select_owner_generation_indexes, schema::kSelectOwnerGenerationIndexesSql);
    EXPECT_EQ(def->select_owner_effect_indexes, schema::kSelectOwnerEffectIndexesSql);
    EXPECT_EQ(def->select_owner_capsule_indexes, schema::kSelectOwnerCapsuleIndexesSql);
    EXPECT_EQ(def->select_owner_synthesis_indexes, schema::kSelectOwnerSynthesisIndexesSql);
    EXPECT_EQ(def->select_owner_child_indexes, schema::kSelectOwnerChildIndexesSql);
    EXPECT_EQ(def->select_owner_has_from_v2, schema::kSelectOwnerHasFromV2Sql);
    EXPECT_EQ(def->delete_owner_run_effect_indexes, schema::kDeleteOwnerRunEffectIndexesSql);
    EXPECT_EQ(def->delete_owner_run_capsule_indexes, schema::kDeleteOwnerRunCapsuleIndexesSql);
    EXPECT_EQ(def->delete_owner_run_synthesis_indexes, schema::kDeleteOwnerRunSynthesisIndexesSql);
    EXPECT_EQ(def->delete_run_ref, schema::kDeleteRunRefSql);
    EXPECT_EQ(def->delete_owner_lineage_generations, schema::kDeleteOwnerLineageGenerationsSql);
    EXPECT_EQ(def->delete_lineage_ref, schema::kDeleteLineageRefSql);
    EXPECT_EQ(def->delete_owner_parent_child_indexes, schema::kDeleteOwnerParentChildIndexesSql);
    EXPECT_EQ(def->delete_relation_ref, schema::kDeleteRelationRefSql);
    EXPECT_EQ(def->delete_run_segment_guarded, schema::kDeleteRunSegmentGuardedSql);
    EXPECT_EQ(def->delete_lineage_segment_guarded, schema::kDeleteLineageSegmentGuardedSql);
    EXPECT_EQ(def->delete_relation_segment_guarded, schema::kDeleteRelationSegmentGuardedSql);
    EXPECT_EQ(def->select_migration_state, schema::kSelectMigrationStateSql);
    EXPECT_EQ(def->upsert_migration_state, schema::kUpsertMigrationStateSql);
    EXPECT_EQ(def->select_has_any_reencoded_stream, schema::kSelectHasAnyReencodedStreamSql);
    EXPECT_EQ(def->select_reencoded_stream, schema::kSelectReencodedStreamSql);
    EXPECT_EQ(def->insert_reencoded_stream, schema::kInsertReencodedStreamSql);
    EXPECT_EQ(def->delete_reencoded_stream, schema::kDeleteReencodedStreamSql);
    EXPECT_EQ(def->select_shared_blob, schema::kSelectSharedBlobSql);
    EXPECT_EQ(def->upsert_shared_blob, schema::kUpsertSharedBlobSql);
    EXPECT_EQ(def->insert_segment_blob_edge, schema::kInsertSegmentBlobEdgeSql);
    EXPECT_EQ(def->select_has_segment_blob_edge, schema::kSelectHasSegmentBlobEdgeSql);
    EXPECT_EQ(def->delete_segment_blob_edges_by_src, schema::kDeleteSegmentBlobEdgesBySrcSql);
    EXPECT_EQ(def->select_unreferenced_shared_blob_digests, schema::kSelectUnreferencedSharedBlobDigestsSql);
    EXPECT_EQ(def->delete_shared_blob_if_unreferenced, schema::kDeleteSharedBlobIfUnreferencedSql);

    EXPECT_EQ(def->select_v2_run_head_exists, schema::kSelectV2RunHeadExistsSql);
    EXPECT_EQ(def->select_v2_lineage_head_exists, schema::kSelectV2LineageHeadExistsSql);
    EXPECT_EQ(def->select_v2_relation_head_exists, schema::kSelectV2RelationHeadExistsSql);

    const auto triggers = build_older_binary_guard_trigger_statements(
        schema::templates::kOlderBinaryGuardTriggerPrefix, schema::templates::kLegacyV2GuardedTables);
    ASSERT_EQ(triggers.size(), schema::kCreateOlderBinaryGuardTriggerStatements.size());
    for (std::size_t i = 0; i < triggers.size(); ++i) {
        EXPECT_EQ(triggers[i], schema::kCreateOlderBinaryGuardTriggerStatements[i]);
    }
}

TEST(SqliteV3PrefixTests, ValidationRefusesBadPrefixesIdentifiersTriggersAndMismatches) {
    for (const std::string& bad_prefix :
         {std::string("1abc"), std::string("bad-prefix"), std::string("bad prefix"), std::string("a;b"),
          std::string("a'b"), std::string("sqlite_"), std::string("SQLITE_v3_"), std::string(65, 'x')}) {
        EXPECT_THROW(validate_sqlite_v3_table_prefix(bad_prefix), std::invalid_argument);
        EXPECT_THROW((void)SqliteV3Statements::create({bad_prefix, LegacyV2HeadConfig::none()}),
                     std::invalid_argument);
    }

    EXPECT_NO_THROW(validate_sqlite_v3_table_prefix(""));
    EXPECT_NO_THROW(validate_sqlite_v3_table_prefix("_"));
    EXPECT_NO_THROW(validate_sqlite_v3_table_prefix("sqliteowner_"));
    EXPECT_NO_THROW(validate_sqlite_v3_table_prefix(std::string(64, 'a')));
    EXPECT_NO_THROW((void)SqliteV3Statements::create({std::string(64, 'a'), LegacyV2HeadConfig::none()}));

    {
        auto bad_cfg        = SqliteV3TableConfig{};
        bad_cfg.legacy_v2.run.table = "1bad_table";
        EXPECT_THROW((void)SqliteV3Statements::create(bad_cfg), std::invalid_argument);
        bad_cfg.legacy_v2.run.table = "sqlite_reserved_tbl";
        EXPECT_THROW((void)SqliteV3Statements::create(bad_cfg), std::invalid_argument);
    }
    {
        auto bad_cfg              = SqliteV3TableConfig{};
        bad_cfg.legacy_v2.lineage.owner_column = "owner scope";
        EXPECT_THROW((void)SqliteV3Statements::create(bad_cfg), std::invalid_argument);
    }
    {
        auto bad_cfg              = SqliteV3TableConfig{};
        bad_cfg.legacy_v2.relation.required_column = "col-x";
        EXPECT_THROW((void)SqliteV3Statements::create(bad_cfg), std::invalid_argument);
    }

    static constexpr std::array<std::string_view, 2> kDupTables    = {"tbl_a", "tbl_a"};
    static constexpr std::array<std::string_view, 1> kOneTable     = {"tbl_a"};
    static constexpr std::array<std::string_view, 1> kBadTable     = {"bad-table"};
    static constexpr std::array<std::string_view, 1> kSqliteTable  = {"sqlite_tbl"};
    EXPECT_THROW((void)build_older_binary_guard_trigger_statements("", kOneTable), std::invalid_argument);
    EXPECT_THROW((void)build_older_binary_guard_trigger_statements("sqlite_guard_", kOneTable), std::invalid_argument);
    EXPECT_THROW((void)build_older_binary_guard_trigger_statements("guard_", kBadTable), std::invalid_argument);
    EXPECT_THROW((void)build_older_binary_guard_trigger_statements("guard_", kSqliteTable), std::invalid_argument);
    EXPECT_THROW((void)build_older_binary_guard_trigger_statements("guard_", kDupTables), std::invalid_argument);
    EXPECT_THROW((void)build_older_binary_guard_trigger_statements("guard_", kOneTable, ""), std::invalid_argument);
    EXPECT_THROW((void)build_older_binary_guard_trigger_statements("guard_", kOneTable, "bad'msg"),
                 std::invalid_argument);
    EXPECT_THROW((void)build_older_binary_guard_trigger_statements(
                     "guard_", kOneTable, std::string_view("bad\0msg", 7)),
                 std::invalid_argument);

    const auto def      = default_sqlite_v3_statements();
    const auto prefixed = SqliteV3Statements::create({"neograph_harness_v3_", LegacyV2HeadConfig::none()});
    const auto def_no_v2 = SqliteV3Statements::create({"", LegacyV2HeadConfig::none()});
    SqliteV3TableConfig alt_v2_cfg;
    alt_v2_cfg.legacy_v2.run.table = "custom_alt_v2_run_heads";
    const auto def_alt_v2          = SqliteV3Statements::create(alt_v2_cfg);

    MemoryDb mdb;
    mdb.init_v3(*def);
    mdb.init_v3(*prefixed);

    EXPECT_THROW((void)EmptyV2Cache(nullptr), std::invalid_argument);
    EXPECT_THROW((void)SqliteSegmentSource(mdb.db, 1, nullptr), std::invalid_argument);
    EXPECT_THROW((void)SqliteColumnSegmentFetcher(mdb.db, 1, nullptr), std::invalid_argument);
    EXPECT_THROW((void)SqliteLayoutSource(mdb.db, 0, nullptr), std::invalid_argument);
    EXPECT_THROW((void)SqliteStage(mdb.db, 0, nullptr), std::invalid_argument);
    EXPECT_THROW((void)SqliteV3Codec(mdb.db, rv3::schema_data().configuration, true, nullptr), std::invalid_argument);
    EXPECT_THROW((void)lookup_run_id_by_ordinal(mdb.db, 1, nullptr), std::invalid_argument);
    EXPECT_THROW((void)lookup_lineage_id_by_ordinal(mdb.db, 1, nullptr), std::invalid_argument);

    const SqliteLayoutSource pref_layout(mdb.db, 1, prefixed);
    SqliteV3Codec            pref_codec(mdb.db, rv3::schema_data().configuration, true, prefixed);
    const EmptyV2Cache       def_cache(def);

    EXPECT_THROW((void)SqliteStage(mdb.db, pref_layout, 1, def), std::invalid_argument);
    {
        SqliteStage pref_stage(mdb.db, pref_layout);
        EXPECT_THROW((void)commit_sqlite_stage(mdb.db, pref_stage, {.sql = def}), std::invalid_argument);
        EXPECT_THROW((void)commit_sqlite_stage(mdb.db, pref_stage, {.seeded_layout = &pref_layout, .sql = def}),
                     std::invalid_argument);
    }
    EXPECT_THROW((void)apply_sqlite_write_plan(mdb.db, mv3::WritePlan{}, {.seeded_layout = &pref_layout, .sql = def}),
                 std::invalid_argument);
    EXPECT_THROW((void)SqliteV3Codec(mdb.db, pref_codec, std::nullopt, nullptr, nullptr, def), std::invalid_argument);
    EXPECT_THROW((void)route_run_stream(mdb.db, pref_layout, "owner", "run-1", &def_cache, std::nullopt),
                 std::invalid_argument);
    ThrowingV2Backend v2_stub;
    EXPECT_THROW((void)SqliteMixedReader(mdb.db, v2_stub, pref_codec, pref_layout, nullptr, true, true, false,
                                         nullptr, &def_cache),
                 std::invalid_argument);
    ThrowingTransitionReads tr_stub;
    EXPECT_THROW((void)SqliteMixedReads(mdb.db, "owner", tr_stub, pref_codec, pref_layout, nullptr, true, true,
                                        nullptr, &def_cache),
                 std::invalid_argument);

    // Same-prefix mismatch checks (legacy_v2_enabled or LegacyV2HeadConfig differing on "" prefix).
    const SqliteLayoutSource def_no_v2_layout(mdb.db, 1, def_no_v2);
    SqliteV3Codec            def_no_v2_codec(mdb.db, rv3::schema_data().configuration, true, def_no_v2);
    const EmptyV2Cache       def_no_v2_cache(def_no_v2);
    const EmptyV2Cache       def_alt_v2_cache(def_alt_v2);

    EXPECT_THROW((void)SqliteStage(mdb.db, def_no_v2_layout, 1, def), std::invalid_argument);
    {
        SqliteStage def_no_v2_stage(mdb.db, def_no_v2_layout);
        EXPECT_THROW((void)commit_sqlite_stage(mdb.db, def_no_v2_stage, {.sql = def}), std::invalid_argument);
        EXPECT_THROW(
            (void)commit_sqlite_stage(mdb.db, def_no_v2_stage, {.seeded_layout = &def_no_v2_layout, .sql = def}),
            std::invalid_argument);
    }
    EXPECT_THROW(
        (void)apply_sqlite_write_plan(mdb.db, mv3::WritePlan{}, {.seeded_layout = &def_no_v2_layout, .sql = def}),
        std::invalid_argument);
    EXPECT_THROW((void)SqliteV3Codec(mdb.db, def_no_v2_codec, std::nullopt, nullptr, nullptr, def),
                 std::invalid_argument);
    EXPECT_THROW((void)route_run_stream(mdb.db, def_no_v2_layout, "owner", "run-1", &def_cache, std::nullopt),
                 std::invalid_argument);
    EXPECT_THROW(
        (void)route_lineage_stream(mdb.db, def_no_v2_layout, "owner", "lin-1", nullptr, std::nullopt, def),
        std::invalid_argument);
    EXPECT_THROW(
        (void)union_child_relations(v2_stub, def_no_v2_codec, def_no_v2_layout, "owner", "run-1", true, def),
        std::invalid_argument);
    EXPECT_THROW((void)SqliteMixedReader(mdb.db, v2_stub, def_no_v2_codec, def_no_v2_layout, nullptr, true, true, true,
                                         nullptr, &def_cache),
                 std::invalid_argument);
    EXPECT_THROW((void)SqliteMixedReader(mdb.db, v2_stub, def_no_v2_codec, def_no_v2_layout, nullptr, true, true, true,
                                         nullptr, nullptr, def),
                 std::invalid_argument);
    EXPECT_THROW((void)SqliteMixedReads(mdb.db, "owner", tr_stub, def_no_v2_codec, def_no_v2_layout, nullptr, true,
                                        true, nullptr, &def_cache),
                 std::invalid_argument);
    EXPECT_THROW((void)SqliteMixedReads(mdb.db, "owner", tr_stub, def_no_v2_codec, def_no_v2_layout, nullptr, true,
                                        true, nullptr, &def_no_v2_cache, def),
                 std::invalid_argument);
    EXPECT_THROW((void)SqliteMixedReader(mdb.db, v2_stub, def_no_v2_codec, SqliteLayoutSource(mdb.db, 1, def),
                                         nullptr, true, true, true, nullptr, &def_alt_v2_cache),
                 std::invalid_argument);
}

TEST(SqliteV3PrefixTests, PrefixedPureV3EndToEndWithNoLegacyV2Tables) {
    const auto sql = SqliteV3Statements::create({"neograph_harness_v3_", LegacyV2HeadConfig::none()});
    MemoryDb   mdb;
    mdb.init_v3(*sql);

    ASSERT_FALSE(mdb.has_table("run"));
    ASSERT_FALSE(mdb.has_table("program_transition_run_heads_v2"));
    ASSERT_TRUE(mdb.has_table("neograph_harness_v3_run"));
    ASSERT_TRUE(mdb.has_table("neograph_harness_v3_codec_profile"));

    SqliteV3Codec      codec(mdb.db, rv3::schema_data().configuration, true, sql);
    SqliteLayoutSource layout(mdb.db, 1, sql);
    EmptyV2Cache       empty_v2(sql);
    empty_v2.warm_statement(mdb.db);
    EXPECT_EQ(layout.sql(), sql);
    EXPECT_EQ(codec.sql(), sql);
    EXPECT_EQ(empty_v2.sql(), sql);

    constexpr std::string_view kOwner = "owner-pref";
    const std::string          run_id = "run-pref-1";
    const std::string          lin_id = program_run_lineage_id(kOwner, run_id);

    auto pub1 = mv3::with_run_data(mv3::first_pub(run_id, mv3::parent_budget(), 100), [&](ProgramRunRecordData& d) {
        d.owner_scope            = std::string(kOwner);
        d.invocation.owner_scope = std::string(kOwner);
    });
    mv3::attach_initial_lineage(pub1);
    write_first_publication(mdb.db, codec, layout, sql, kOwner, pub1);

    const auto owner_ord = layout.find_owner(kOwner);
    ASSERT_TRUE(owner_ord.has_value());
    const auto run_ord = layout.find_run(*owner_ord, run_id);
    const auto lin_ord = layout.find_lineage(*owner_ord, lin_id);
    ASSERT_TRUE(run_ord.has_value());
    ASSERT_TRUE(lin_ord.has_value());
    EXPECT_EQ(lookup_run_id_by_ordinal(mdb.db, *run_ord, sql), std::optional<std::string>(run_id));
    EXPECT_EQ(lookup_lineage_id_by_ordinal(mdb.db, *lin_ord, sql), std::optional<std::string>(lin_id));

    const std::string child_id  = "child-pref-1";
    auto              child_pub = mv3::with_run_data(mv3::first_pub(child_id, mv3::parent_budget(), 101),
                                                     [&](ProgramRunRecordData& d) {
                                                         d.owner_scope            = std::string(kOwner);
                                                         d.invocation.owner_scope = std::string(kOwner);
                                                     });
    mv3::attach_initial_lineage(child_pub);
    write_first_publication(mdb.db, codec, layout, sql, kOwner, child_pub);

    // Exercise apply_sqlite_write_plan over existing ordinals with explicit sql options, adding a child relation row.
    const auto                  child_rec = mv3::child_record(child_id, mv3::leaf_grant(), run_id, 1,
                                                              ProgramChildState::Dispatched);
    const auto                  rel_row   = ProgramChildRelation::create({std::string(kOwner), run_id, 0, child_rec, 1});
    ProgramChildRelationHeadData rel_head_data;
    rel_head_data.owner_scope      = std::string(kOwner);
    rel_head_data.parent_run_id    = run_id;
    rel_head_data.epoch            = 1;
    rel_head_data.count            = 1;
    rel_head_data.open_count       = 1;
    rel_head_data.committed_budget = *tr::child_permanent_reservation(mv3::leaf_grant());
    const auto rel_head            = ProgramChildRelationHead::create(std::move(rel_head_data));
    const tr::RunRefRead     parent_read{
        run_id, pub1.journal_record.sequence, pub1.run_record.continuation().fence, pub1.journal_record.id};
    const mv3::RelationWrite rel_write{kOwner, rel_row, rel_head, std::nullopt, parent_read};

    SqliteStage          plan_stage(mdb.db, layout);
    const mv3::WritePlan rel_plan = mv3::with_v3_read_scope(layout, [&](mv3::V3ScopedLayout scoped_layout) {
        return mv3::plan_v3_relation(plan_stage, scoped_layout, codec.write_env(), rel_write);
    });
    const SqliteCommitResult rel_commit = apply_sqlite_write_plan(mdb.db, rel_plan, {.seeded_layout = &layout, .sql = sql});
    ASSERT_TRUE(rel_commit.ok()) << rel_commit.verdict.detail;

    const auto child_ord = layout.find_run(*owner_ord, child_id);
    ASSERT_TRUE(child_ord.has_value());
    EXPECT_EQ(layout.child_segment(*owner_ord, mv3::RelationSubject{*run_ord}, *child_ord),
              std::optional<std::uint64_t>(1));
    EXPECT_TRUE(layout.generation(*owner_ord, *lin_ord, 1).has_value());

    const auto routed_run = layout.read_routed_run_head(kOwner, run_id);
    const auto routed_lin = layout.read_routed_lineage_head(kOwner, lin_id);
    const auto routed_rel = layout.read_routed_relation_head(kOwner, run_id);
    EXPECT_FALSE(routed_run.has_v2);
    EXPECT_FALSE(routed_run.lineage_has_v2);
    EXPECT_FALSE(routed_lin.has_v2);
    EXPECT_FALSE(routed_rel.has_v2);
    ASSERT_TRUE(routed_run.ref.has_value());
    ASSERT_TRUE(routed_lin.ref.has_value());
    ASSERT_TRUE(routed_rel.ref.has_value());

    EXPECT_EQ(route_run_stream(mdb.db, layout, kOwner, run_id, &empty_v2, layout.data_version(), sql),
              SqliteStreamLayout::V3);
    EXPECT_EQ(route_lineage_stream(mdb.db, layout, kOwner, lin_id, &empty_v2, layout.data_version(), sql),
              SqliteStreamLayout::V3);
    EXPECT_EQ(route_relation_stream(mdb.db, layout, kOwner, run_id, &empty_v2, layout.data_version(), sql),
              SqliteStreamLayout::V3);
    EXPECT_EQ(route_run_stream(mdb.db, layout, kOwner, "missing-run", &empty_v2, layout.data_version(), sql),
              SqliteStreamLayout::Absent);

    SqliteSegmentSource        seg_src(mdb.db, static_cast<std::int64_t>(*owner_ord), sql);
    SqliteColumnSegmentFetcher col_fetcher(mdb.db, static_cast<std::int64_t>(*owner_ord), sql);
    const std::array<rv3::SegmentKey, 3> keys = {{
        {rv3::StreamKind::Run, *run_ord, 1},
        {rv3::StreamKind::Lineage, *lin_ord, 1},
        {rv3::StreamKind::Relation, *run_ord, 1},
    }};
    for (const auto& k : keys) {
        const auto single_seg = seg_src.fetch(std::span<const rv3::SegmentKey>(&k, 1));
        ASSERT_EQ(single_seg.size(), 1U);
        ASSERT_TRUE(single_seg[0].has_value());

        const auto single_col = col_fetcher.fetch(std::span<const rv3::SegmentKey>(&k, 1));
        ASSERT_EQ(single_col.size(), 1U);
        ASSERT_TRUE(single_col[0].has_value());
    }
    const auto batch_seg = seg_src.fetch(keys);
    const auto batch_col = col_fetcher.fetch(keys);
    ASSERT_EQ(batch_seg.size(), 3U);
    ASSERT_EQ(batch_col.size(), 3U);
    EXPECT_EQ(batch_col[1]->columns.generation_ordinal, std::optional<std::uint64_t>(1));
    EXPECT_EQ(batch_col[2]->child_run_id, std::optional<std::string>(child_id));
    EXPECT_TRUE(batch_col[2]->has_child_row);
    EXPECT_EQ(seg_src.stream_first_sequence(rv3::StreamKind::Run, *run_ord), 1U);

    ThrowingV2Backend v2_stub;
    for (const bool prefer_v3 : {false, true}) {
        SqliteMixedReader reader(mdb.db, v2_stub, codec, layout, nullptr, true, true, prefer_v3, nullptr, &empty_v2);
        EXPECT_EQ(reader.sql(), sql);
        const auto got_run = reader.run(kOwner, run_id);
        ASSERT_TRUE(got_run.has_value());
        EXPECT_EQ(got_run->id(), pub1.run_record.id());
        EXPECT_TRUE(reader.run_publication_head(kOwner, run_id).has_value());
        EXPECT_TRUE(reader.command_publication_head(kOwner, run_id).has_value());
        EXPECT_TRUE(reader.latest(kOwner, run_id).has_value());
        EXPECT_EQ(reader.events(kOwner, run_id, 0).size(), 1U);
        EXPECT_TRUE(reader.effects(kOwner, run_id, 0).empty());
        EXPECT_TRUE(reader.javascript_commands(kOwner, run_id, 0).empty());
        EXPECT_TRUE(reader.context_publications(kOwner, run_id, 0).empty());
        EXPECT_TRUE(reader.child_syntheses(kOwner, run_id).empty());
        EXPECT_TRUE(reader.hook_outbox_entries(kOwner, run_id).empty());
        EXPECT_NO_THROW(reader.verify_stored_history(kOwner, run_id));
        EXPECT_FALSE(reader.migration_plan(kOwner, run_id).has_value());
        const auto got_lin = reader.run_lineage(kOwner, run_id);
        ASSERT_TRUE(got_lin.has_value());
        EXPECT_EQ(got_lin->lineage_id(), lin_id);
        EXPECT_TRUE(reader.lineage(kOwner, lin_id).has_value());
        EXPECT_TRUE(reader.lineage_head(kOwner, lin_id, got_lin->id()).has_value());
        EXPECT_TRUE(reader.generation(kOwner, lin_id, 1).has_value());
        EXPECT_TRUE(reader.generation_initial_publication(kOwner, lin_id, 1).has_value());
        EXPECT_FALSE(reader.graph_migration_capsule(kOwner, run_id, got_lin->id()).has_value());
        EXPECT_FALSE(reader.execution_lease(kOwner, run_id).has_value());
        EXPECT_TRUE(reader.child_relation_head(kOwner, run_id).has_value());
        EXPECT_TRUE(reader.child_relation(kOwner, run_id, child_id).has_value());
        const auto rels = reader.child_relations(kOwner, run_id, true);
        ASSERT_EQ(rels.size(), 1U);
        EXPECT_EQ(rels[0].child_run_id(), child_id);
        EXPECT_FALSE(reader.writer_is_stale(kOwner, run_id, pub1.run_record.continuation().fence));
        EXPECT_TRUE(reader.v3_current_run(kOwner, run_id, pub1.journal_record.id, true).has_value());
        EXPECT_FALSE(reader.run(kOwner, "absent-run").has_value());
    }

    const auto unioned = union_child_relations(v2_stub, codec, layout, kOwner, run_id, true);
    ASSERT_EQ(unioned.size(), 1U);
    EXPECT_EQ(unioned[0].child_run_id(), child_id);

    ThrowingTransitionReads tr_stub;
    SqliteMixedReads        tr_reads(mdb.db, kOwner, tr_stub, codec, layout, nullptr, true, true, nullptr, &empty_v2);
    EXPECT_EQ(tr_reads.sql(), sql);
    const auto tr_run = tr_reads.run_record(run_id, tr::TransitionReads::Lock::None);
    ASSERT_TRUE(tr_run.has_value());
    EXPECT_EQ(tr_run->id(), pub1.run_record.id());
    EXPECT_EQ(tr_reads.run_lineage_id(run_id), std::optional<std::string>(lin_id));
    EXPECT_FALSE(tr_reads.effect_id_published(run_id, "missing-effect"));
    EXPECT_TRUE(tr_reads.command_log(run_id).get().empty());
    EXPECT_FALSE(tr_reads.latest_command(run_id).has_value());
    const auto tr_lin = tr_reads.lineage_head(lin_id, tr::TransitionReads::Lock::None);
    ASSERT_TRUE(tr_lin.has_value());
    EXPECT_TRUE(tr_reads.generation(lin_id, 1).has_value());
    EXPECT_TRUE(tr_reads.context_history(run_id).get().empty());
    EXPECT_FALSE(tr_reads.latest_context_publication(run_id).latest.has_value());
    EXPECT_TRUE(tr_reads.synthesis_heads(run_id).get().empty());
    EXPECT_TRUE(tr_reads.hook_heads(run_id, *tr_run).get().empty());
    EXPECT_FALSE(tr_reads.graph_migration_capsule(run_id, tr_lin->id()).has_value());
    EXPECT_TRUE(tr_reads.journal_record(run_id, tr::TransitionReads::Lock::None).has_value());
    EXPECT_TRUE(tr_reads.relation_head(run_id, tr::TransitionReads::Lock::None).has_value());
    EXPECT_TRUE(tr_reads.relation_row(run_id, child_id, tr::TransitionReads::Lock::None).has_value());
    EXPECT_FALSE(tr_reads.run_record("absent-run", tr::TransitionReads::Lock::None).has_value());
}

TEST(SqliteV3PrefixTests, DualPrefixesCoexistAndStayIsolatedInOneDatabase) {
    const auto def_sql  = SqliteV3Statements::create({"", LegacyV2HeadConfig::none()});
    const auto pref_sql = SqliteV3Statements::create({"neograph_harness_v3_", LegacyV2HeadConfig::none()});

    MemoryDb mdb;
    mdb.init_v3(*def_sql);
    mdb.init_v3(*pref_sql);

    SqliteV3Codec      def_codec(mdb.db, rv3::schema_data().configuration, true, def_sql);
    SqliteLayoutSource def_layout(mdb.db, 1, def_sql);

    SqliteV3Codec      pref_codec(mdb.db, rv3::schema_data().configuration, true, pref_sql);
    SqliteLayoutSource pref_layout(mdb.db, 2, pref_sql);

    constexpr std::string_view kOwner       = "owner-dual";
    const std::string          shared_run   = "run-shared";
    const std::string          harness_only = "run-harness-only";

    auto pub_def = mv3::with_run_data(mv3::first_pub(shared_run, mv3::parent_budget(), 111), [&](ProgramRunRecordData& d) {
        d.owner_scope            = std::string(kOwner);
        d.invocation.owner_scope = std::string(kOwner);
    });
    mv3::attach_initial_lineage(pub_def);
    write_first_publication(mdb.db, def_codec, def_layout, def_sql, kOwner, pub_def);

    auto pub_pref =
        mv3::with_run_data(mv3::first_pub(shared_run, mv3::parent_budget(), 222), [&](ProgramRunRecordData& d) {
            d.owner_scope            = std::string(kOwner);
            d.invocation.owner_scope = std::string(kOwner);
        });
    mv3::attach_initial_lineage(pub_pref);
    write_first_publication(mdb.db, pref_codec, pref_layout, pref_sql, kOwner, pub_pref);

    auto pub_only =
        mv3::with_run_data(mv3::first_pub(harness_only, mv3::parent_budget(), 333), [&](ProgramRunRecordData& d) {
            d.owner_scope            = std::string(kOwner);
            d.invocation.owner_scope = std::string(kOwner);
        });
    mv3::attach_initial_lineage(pub_only);
    write_first_publication(mdb.db, pref_codec, pref_layout, pref_sql, kOwner, pub_only);

    EXPECT_EQ(mdb.count_rows("run"), 1);
    EXPECT_EQ(mdb.count_rows("neograph_harness_v3_run"), 2);

    const mv3::V3Reader def_reader(def_codec.env(), def_layout);
    const mv3::V3Reader pref_reader(pref_codec.env(), pref_layout);

    const auto got_def_shared  = def_reader.run(kOwner, shared_run);
    const auto got_pref_shared = pref_reader.run(kOwner, shared_run);
    ASSERT_TRUE(got_def_shared.has_value());
    ASSERT_TRUE(got_pref_shared.has_value());
    EXPECT_EQ(got_def_shared->created_at_ms(), 111);
    EXPECT_EQ(got_pref_shared->created_at_ms(), 222);
    EXPECT_NE(got_def_shared->id(), got_pref_shared->id());

    EXPECT_FALSE(def_reader.run(kOwner, harness_only).has_value());
    EXPECT_TRUE(pref_reader.run(kOwner, harness_only).has_value());
}

TEST(SqliteV3PrefixTests, CustomLegacyV2RequiredColumnAndGuardTriggers) {
    SqliteV3TableConfig cfg;
    cfg.table_prefix      = "custom_v3_";
    cfg.legacy_v2.enabled = true;
    cfg.legacy_v2.run     = {"custom_legacy_run_heads", "scope_col", "key_col", "v2_blob"};
    cfg.legacy_v2.lineage = {"custom_legacy_lin_heads", "scope_col", "key_col", "v2_blob"};
    cfg.legacy_v2.relation = {"custom_legacy_rel_heads", "scope_col", "key_col", "v2_blob"};
    const auto sql        = SqliteV3Statements::create(cfg);

    MemoryDb mdb;
    mdb.init_v3(*sql);
    mdb.exec("CREATE TABLE main.custom_legacy_run_heads(scope_col TEXT NOT NULL, key_col TEXT NOT NULL, v2_blob BLOB);");
    mdb.exec("CREATE TABLE main.custom_legacy_lin_heads(scope_col TEXT NOT NULL, key_col TEXT NOT NULL, v2_blob BLOB);");
    mdb.exec("CREATE TABLE main.custom_legacy_rel_heads(scope_col TEXT NOT NULL, key_col TEXT NOT NULL, v2_blob BLOB);");

    const SqliteLayoutSource layout(mdb.db, 1, sql);
    const EmptyV2Cache       empty_v2(sql);

    // Row with NULL required_column must be ignored by v2 existence & empty probes.
    mdb.exec("INSERT INTO main.custom_legacy_run_heads(scope_col, key_col, v2_blob) VALUES('o1', 'r-null', NULL);");
    EXPECT_EQ(route_run_stream(mdb.db, layout, "o1", "r-null", &empty_v2, 1, sql), SqliteStreamLayout::Absent);
    EXPECT_FALSE(layout.read_routed_run_head("o1", "r-null").has_v2);

    // Row with non-NULL required_column must route as V2.
    mdb.exec("INSERT INTO main.custom_legacy_run_heads(scope_col, key_col, v2_blob) VALUES('o1', 'r-real', X'01');");
    EXPECT_EQ(route_run_stream(mdb.db, layout, "o1", "r-real", nullptr, std::nullopt, sql), SqliteStreamLayout::V2);
    EXPECT_TRUE(layout.read_routed_run_head("o1", "r-real").has_v2);

    // Custom older-binary guard triggers block inserts when writer generation < schema::kWriterGeneration.
    int         gen_value = 0;
    const auto  gen_fn    = +[](sqlite3_context* ctx, int, sqlite3_value**) {
        const auto* val = static_cast<const int*>(sqlite3_user_data(ctx));
        sqlite3_result_int(ctx, val != nullptr ? *val : 0);
    };
    const std::string fn_name(schema::kWriterGenerationFunctionName);
    ASSERT_EQ(sqlite3_create_function(mdb.db, fn_name.c_str(), 0, SQLITE_UTF8, &gen_value, gen_fn, nullptr, nullptr),
              SQLITE_OK);

    static constexpr std::array<std::string_view, 1> kCustomGuarded = {"custom_legacy_run_heads"};
    const auto triggers = build_older_binary_guard_trigger_statements(
        "custom_guard_", kCustomGuarded, "custom guard blocked older writer");
    for (const auto& trig : triggers) {
        mdb.exec(trig);
    }

    EXPECT_THROW(
        mdb.exec("INSERT INTO main.custom_legacy_run_heads(scope_col, key_col, v2_blob) VALUES('o1', 'r-blocked', X'02');"),
        std::runtime_error);
    gen_value = static_cast<int>(schema::kWriterGeneration);
    EXPECT_NO_THROW(
        mdb.exec("INSERT INTO main.custom_legacy_run_heads(scope_col, key_col, v2_blob) VALUES('o1', 'r-allowed', X'02');"));

    // A separate pure-v3 configuration on the same database ignores populated legacy v2 tables.
    const auto pure_prefixed = SqliteV3Statements::create({"pure_custom_", LegacyV2HeadConfig::none()});
    mdb.init_v3(*pure_prefixed);
    const EmptyV2Cache       pure_empty_v2(pure_prefixed);
    const SqliteLayoutSource pure_layout(mdb.db, 1, pure_prefixed);
    EXPECT_FALSE(pure_empty_v2.all_v2_tables_empty(nullptr, pure_layout.data_version()));
    EXPECT_TRUE(pure_empty_v2.all_v2_tables_empty(mdb.db, std::nullopt));
    EXPECT_TRUE(pure_empty_v2.all_v2_tables_empty(mdb.db, pure_layout.data_version()));
    pure_empty_v2.refresh(mdb.db, std::nullopt);
    EXPECT_TRUE(pure_empty_v2.all_v2_tables_empty(mdb.db, pure_layout.data_version()));
    EXPECT_EQ(route_run_stream(mdb.db, pure_layout, "o1", "r-real", &pure_empty_v2, std::nullopt, pure_prefixed),
              SqliteStreamLayout::Absent);
    EXPECT_FALSE(pure_layout.read_routed_run_head("o1", "r-real").has_v2);
}

TEST(SqliteV3PrefixTests, HarnessStoreDefaultsRouteUtf8StorageIdsAndEmptyJournalHeads) {
    const auto cfg = LegacyV2HeadConfig::harness_store_defaults();
    EXPECT_TRUE(cfg.enabled);
    EXPECT_EQ(cfg.run.table, "neograph_harness_runs");
    EXPECT_EQ(cfg.run.owner_column, "owner_scope");
    EXPECT_EQ(cfg.run.key_column, "run_id");
    EXPECT_EQ(cfg.run.required_column, "journal_head");
    EXPECT_EQ(cfg.run.key_encoding, LegacyV2KeyEncoding::HarnessProgramStorageRunId);
    EXPECT_TRUE(cfg.run.required_non_empty);
    EXPECT_EQ(cfg.lineage.table, "neograph_harness_program_lineage_heads");
    EXPECT_EQ(cfg.lineage.key_column, "lineage_id");
    EXPECT_EQ(cfg.lineage.key_encoding, LegacyV2KeyEncoding::Direct);
    EXPECT_EQ(cfg.relation.table, "neograph_harness_program_child_relation_heads");
    EXPECT_EQ(cfg.relation.key_column, "parent_run_id");
    EXPECT_EQ(cfg.relation.key_encoding, LegacyV2KeyEncoding::Direct);

    const auto sql = SqliteV3Statements::create({"neograph_harness_v3_", cfg});
    MemoryDb   mdb;
    mdb.exec("CREATE TABLE neograph_harness_runs ("
             "run_id TEXT PRIMARY KEY, owner_scope TEXT NOT NULL, journal_head TEXT);");
    mdb.exec("CREATE TABLE neograph_harness_program_lineage_heads ("
             "owner_scope TEXT NOT NULL, lineage_id TEXT NOT NULL, "
             "PRIMARY KEY (owner_scope, lineage_id));");
    mdb.exec("CREATE TABLE neograph_harness_program_child_relation_heads ("
             "owner_scope TEXT NOT NULL, parent_run_id TEXT NOT NULL, "
             "PRIMARY KEY (owner_scope, parent_run_id));");
    mdb.init_v3(*sql, false);

    const auto exec_text = [&](std::string_view stmt_sql, std::initializer_list<std::string_view> args) {
        sqlite3_stmt* stmt = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(mdb.db, stmt_sql.data(), static_cast<int>(stmt_sql.size()), &stmt, nullptr),
                  SQLITE_OK)
            << sqlite3_errmsg(mdb.db);
        int idx = 1;
        for (const auto arg : args) {
            ASSERT_EQ(sqlite3_bind_text(stmt, idx++, arg.data(), static_cast<int>(arg.size()), SQLITE_TRANSIENT),
                      SQLITE_OK);
        }
        const int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        ASSERT_EQ(rc, SQLITE_DONE) << sqlite3_errmsg(mdb.db);
    };

    const std::string utf8_owner = "\xED\x95\x9C\xEA\xB8\x80owner";
    const std::string utf8_run   = "run-\xF0\x9F\x9A\x80";
    const std::string storage_id = "program/" + std::to_string(utf8_owner.size()) + "/" + utf8_owner + "/" +
                                   std::to_string(utf8_run.size()) + "/" + utf8_run;
    const std::string null_run   = "run-null";
    const std::string null_storage_id = "program/" + std::to_string(utf8_owner.size()) + "/" + utf8_owner + "/" +
                                        std::to_string(null_run.size()) + "/" + null_run;

    exec_text("INSERT INTO neograph_harness_runs(run_id, owner_scope, journal_head) VALUES(?1, ?2, '');",
              {storage_id, utf8_owner});
    exec_text("INSERT INTO neograph_harness_runs(run_id, owner_scope, journal_head) VALUES(?1, ?2, NULL);",
              {null_storage_id, utf8_owner});

    const SqliteLayoutSource layout(mdb.db, 1, sql);
    const EmptyV2Cache       empty_v2(sql);
    EXPECT_TRUE(empty_v2.all_v2_tables_empty(mdb.db, layout.data_version()));
    EXPECT_EQ(route_run_stream(mdb.db, layout, utf8_owner, utf8_run, &empty_v2, layout.data_version(), sql),
              SqliteStreamLayout::Absent);
    EXPECT_EQ(route_run_stream(mdb.db, layout, utf8_owner, null_run, &empty_v2, layout.data_version(), sql),
              SqliteStreamLayout::Absent);
    EXPECT_FALSE(layout.read_routed_run_head(utf8_owner, utf8_run).has_v2);
    EXPECT_FALSE(layout.read_routed_run_head(utf8_owner, null_run).has_v2);

    exec_text("UPDATE neograph_harness_runs SET journal_head = 'sha256:v2' WHERE owner_scope = ?1 AND run_id = ?2;",
              {utf8_owner, storage_id});
    empty_v2.refresh(mdb.db, std::nullopt);
    EXPECT_FALSE(empty_v2.all_v2_tables_empty(mdb.db, std::nullopt));
    EXPECT_EQ(route_run_stream(mdb.db, layout, utf8_owner, utf8_run, &empty_v2, std::nullopt, sql),
              SqliteStreamLayout::V2);
    EXPECT_TRUE(layout.read_routed_run_head(utf8_owner, utf8_run).has_v2);

    exec_text("INSERT INTO neograph_harness_v3_owner(ordinal, owner_scope) VALUES(1, ?1);", {utf8_owner});
    exec_text("INSERT INTO neograph_harness_v3_run(ordinal, owner_ordinal, run_id, lineage_ordinal) "
              "VALUES(1, 1, ?1, NULL);",
              {utf8_run});
    mdb.exec("INSERT INTO neograph_harness_v3_run_segment("
             "owner_ordinal, run_ordinal, sequence, header, body, peers) "
             "VALUES(1, 1, 2, X'00', X'00', NULL);");
    mdb.exec("INSERT INTO neograph_harness_v3_run_ref("
             "owner_ordinal, run_ordinal, sequence, fence, head_id, lease_id, lease_segment_sequence, "
             "latest_command_sequence, from_v2) "
             "VALUES(1, 1, 2, 1, 'sha256:v3', NULL, NULL, NULL, 1);");
    EXPECT_EQ(route_run_stream(mdb.db, layout, utf8_owner, utf8_run, nullptr, std::nullopt, sql),
              SqliteStreamLayout::V3Seeded);
    {
        const auto routed = layout.read_routed_run_head(utf8_owner, utf8_run);
        EXPECT_TRUE(routed.has_v2);
        ASSERT_TRUE(routed.ref.has_value());
        EXPECT_TRUE(routed.ref->from_v2);
    }

    mdb.exec("UPDATE neograph_harness_v3_run_ref SET from_v2 = 0 WHERE owner_ordinal = 1 AND run_ordinal = 1;");
    try {
        (void)route_run_stream(mdb.db, layout, utf8_owner, utf8_run, nullptr, std::nullopt, sql);
        FAIL() << "Expected DualStreamLayout";
    } catch (const SqliteV3Error& err) {
        EXPECT_EQ(err.reason(), SqliteV3ErrorReason::DualStreamLayout);
    }
    {
        const auto routed = layout.read_routed_run_head(utf8_owner, utf8_run);
        EXPECT_TRUE(routed.has_v2);
        ASSERT_TRUE(routed.ref.has_value());
        EXPECT_FALSE(routed.ref->from_v2);
    }

    exec_text("UPDATE neograph_harness_runs SET journal_head = '' WHERE owner_scope = ?1 AND run_id = ?2;",
              {utf8_owner, storage_id});
    EXPECT_EQ(route_run_stream(mdb.db, layout, utf8_owner, utf8_run, nullptr, std::nullopt, sql),
              SqliteStreamLayout::V3);
    EXPECT_FALSE(layout.read_routed_run_head(utf8_owner, utf8_run).has_v2);

    // Validation & compatibility rejections.
    auto bad_req = cfg;
    bad_req.run.required_column.clear();
    EXPECT_THROW((void)SqliteV3Statements::create({"neograph_harness_v3_", bad_req}), std::invalid_argument);

    auto bad_enc = cfg;
    bad_enc.run.key_encoding = static_cast<LegacyV2KeyEncoding>(99);
    EXPECT_THROW((void)SqliteV3Statements::create({"neograph_harness_v3_", bad_enc}), std::invalid_argument);

    const auto pg_sql =
        SqliteV3Statements::create({"neograph_harness_v3_", LegacyV2HeadConfig::program_store_defaults()});
    const auto none_sql = SqliteV3Statements::create({"neograph_harness_v3_", LegacyV2HeadConfig::none()});
    EXPECT_THROW(require_compatible_sqlite_v3_statements(*sql, *pg_sql, "harness-vs-program"),
                 std::invalid_argument);
    EXPECT_THROW(require_compatible_sqlite_v3_statements(*sql, *none_sql, "harness-vs-none"),
                 std::invalid_argument);
}

TEST(SqliteV3PrefixTests, VerifyAndInitializeSharedStoreHeaderAndProfilesHelpers) {
    const auto            sql = SqliteV3Statements::create({"custom_v3_", LegacyV2HeadConfig::none()});
    const mv3::MemoryV3Codec base_codec;

    const auto expect_same_profiles = [&](const rv3::CodecProfileTable& lhs,
                                            const rv3::CodecProfileTable& rhs) {
        const auto& a = lhs.profiles();
        const auto& b = rhs.profiles();
        EXPECT_TRUE(std::equal(a.begin(), a.end(), b.begin(), b.end()));
    };

    // 1. Fresh initialization under kV2WriteFormat + verification + idempotent reopen.
    {
        MemoryDb mdb;
        bool     is_v3 = true;
        const auto seeded_profiles =
            initialize_sqlite_v3_schema(mdb.db, base_codec, *sql, schema::kV2WriteFormat, &is_v3);
        EXPECT_FALSE(is_v3);
        expect_same_profiles(seeded_profiles, base_codec.profiles());

        bool verified_v3 = true;
        const auto verified_profiles =
            verify_sqlite_v3_store_header_and_profiles(mdb.db, base_codec, *sql, &verified_v3);
        EXPECT_FALSE(verified_v3);
        expect_same_profiles(verified_profiles, base_codec.profiles());

        is_v3 = true;
        const auto reopened_profiles =
            initialize_sqlite_v3_schema(mdb.db, base_codec, *sql, schema::kV3WriteFormat, &is_v3);
        EXPECT_FALSE(is_v3);
        expect_same_profiles(reopened_profiles, base_codec.profiles());
    }

    // 2. Fresh initialization under kV3WriteFormat + verify + register_sqlite_v3_writer_generation_function.
    {
        MemoryDb mdb;
        bool     is_v3 = false;
        (void)initialize_sqlite_v3_schema(mdb.db, base_codec, *sql, schema::kV3WriteFormat, &is_v3);
        EXPECT_TRUE(is_v3);

        bool verified_v3 = false;
        (void)verify_sqlite_v3_store_header_and_profiles(mdb.db, base_codec, *sql, &verified_v3);
        EXPECT_TRUE(verified_v3);

        register_sqlite_v3_writer_generation_function(mdb.db);
        const std::string gen_sql =
            "SELECT " + std::string(schema::kWriterGenerationFunctionName) + "();";
        sqlite3_stmt* stmt = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(mdb.db, gen_sql.c_str(), static_cast<int>(gen_sql.size()), &stmt, nullptr),
                  SQLITE_OK)
            << sqlite3_errmsg(mdb.db);
        ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
        EXPECT_EQ(sqlite3_column_int64(stmt, 0), schema::kWriterGeneration);
        sqlite3_finalize(stmt);
    }

    // 3. MemoryDb::init_v3 seeds valid format_version/write_format/metadata_version accepted by verification.
    {
        MemoryDb mdb;
        mdb.init_v3(*sql);
        const SqliteV3Codec v3_codec(mdb.db, rv3::schema_data().configuration, true, sql);
        bool                verified_v3 = false;
        const auto verified_profiles =
            verify_sqlite_v3_store_header_and_profiles(mdb.db, base_codec, *sql, &verified_v3);
        EXPECT_TRUE(verified_v3);
        expect_same_profiles(verified_profiles, v3_codec.profiles());
    }

    const auto expect_v3_error = [&](auto&& fn, SqliteV3ErrorReason expected) {
        try {
            fn();
            FAIL() << "Expected SqliteV3Error";
        } catch (const SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), expected) << err.what();
        }
    };

    // 4. InvalidWriteFormat on fresh init.
    {
        MemoryDb mdb;
        expect_v3_error(
            [&] { (void)initialize_sqlite_v3_schema(mdb.db, base_codec, *sql, 99, nullptr); },
            SqliteV3ErrorReason::InvalidWriteFormat);
    }

    // 5. had_header != had_profiles (both orientations).
    {
        MemoryDb mdb;
        (void)initialize_sqlite_v3_schema(mdb.db, base_codec, *sql, schema::kV3WriteFormat, nullptr);
        mdb.exec("DROP TABLE main.custom_v3_codec_profile;");
        expect_v3_error(
            [&] { (void)initialize_sqlite_v3_schema(mdb.db, base_codec, *sql, schema::kV3WriteFormat, nullptr); },
            SqliteV3ErrorReason::CorruptStoreHeader);
    }
    {
        MemoryDb mdb;
        (void)initialize_sqlite_v3_schema(mdb.db, base_codec, *sql, schema::kV3WriteFormat, nullptr);
        mdb.exec("DROP TABLE main.custom_v3_store_header;");
        expect_v3_error(
            [&] { (void)initialize_sqlite_v3_schema(mdb.db, base_codec, *sql, schema::kV3WriteFormat, nullptr); },
            SqliteV3ErrorReason::CorruptStoreHeader);
    }

    // 6. Store header validation failures in verify_sqlite_v3_store_header_and_profiles.
    {
        MemoryDb mdb;
        (void)initialize_sqlite_v3_schema(mdb.db, base_codec, *sql, schema::kV3WriteFormat, nullptr);
        mdb.exec("UPDATE main.custom_v3_store_header SET format_version = 99 WHERE id = 1;");
        expect_v3_error(
            [&] { (void)verify_sqlite_v3_store_header_and_profiles(mdb.db, base_codec, *sql, nullptr); },
            SqliteV3ErrorReason::UnknownFormatVersion);
    }
    {
        MemoryDb mdb;
        (void)initialize_sqlite_v3_schema(mdb.db, base_codec, *sql, schema::kV3WriteFormat, nullptr);
        mdb.exec("UPDATE main.custom_v3_store_header SET metadata_version = 99 WHERE id = 1;");
        expect_v3_error(
            [&] { (void)verify_sqlite_v3_store_header_and_profiles(mdb.db, base_codec, *sql, nullptr); },
            SqliteV3ErrorReason::UnknownMetadataVersion);
    }
    {
        MemoryDb mdb;
        (void)initialize_sqlite_v3_schema(mdb.db, base_codec, *sql, schema::kV3WriteFormat, nullptr);
        mdb.exec("DELETE FROM main.custom_v3_store_header;");
        expect_v3_error(
            [&] { (void)verify_sqlite_v3_store_header_and_profiles(mdb.db, base_codec, *sql, nullptr); },
            SqliteV3ErrorReason::CorruptStoreHeader);
    }
}

}  // namespace
}  // namespace neograph::program::detail::sqlite_v3
