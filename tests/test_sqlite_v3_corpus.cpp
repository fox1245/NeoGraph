#include "fixtures/sqlite_v3_corpus_coverage.h"
#include "fixtures/sqlite_v3_corpus_encoding_matrix_data.h"
#include "fixtures/sqlite_v3_corpus_encoding_mutations.h"
#include "fixtures/sqlite_v3_corpus_pointer_matrix_data.h"
#include "fixtures/sqlite_v3_corpus_pointer_mutations.h"
#include "fixtures/sqlite_v3_corpus_ref_segment_matrix_data.h"
#include "fixtures/sqlite_v3_corpus_ref_segment_mutations.h"
#include "fixtures/sqlite_v3_corpus_sql_matrix_data.h"
#include "fixtures/sqlite_v3_corpus_sql_mutations.h"
#include "fixtures/sqlite_v3_corpus_support.h"

#include "record_v3_segment.h"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace neograph::program::detail::sqlite_v3::corpus {
namespace {

struct SqliteReadHandle final {
    sqlite3* db = nullptr;

    explicit SqliteReadHandle(const std::filesystem::path& path) {
        if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            const std::string msg = db != nullptr ? sqlite3_errmsg(db) : "sqlite3_open_v2 failed";
            if (db != nullptr) {
                sqlite3_close(db);
                db = nullptr;
            }
            throw std::runtime_error(msg);
        }
    }

    ~SqliteReadHandle() {
        if (db != nullptr) {
            sqlite3_close(db);
        }
    }

    SqliteReadHandle(const SqliteReadHandle&)            = delete;
    SqliteReadHandle& operator=(const SqliteReadHandle&) = delete;
};

template <class Enum, std::size_t N>
void verify_enum_list(const std::array<Enum, N>& list, std::string_view label) {
    SCOPED_TRACE(std::string(label));
    EXPECT_FALSE(list.empty());
    EXPECT_TRUE(enum_list_is_bijective(list));
    std::set<std::size_t> positions;
    for (std::size_t i = 0; i < N; ++i) {
        EXPECT_EQ(enum_list_position(list[i]), i);
        EXPECT_TRUE(positions.insert(i).second);
        const std::string_view name = enum_name(list[i]);
        EXPECT_FALSE(name.empty());
        EXPECT_NE(name, "Unknown");
    }
    EXPECT_EQ(positions.size(), N);
}

std::int64_t query_count(sqlite3* db, std::string_view sql) {
    sqlite3_stmt* stmt = nullptr;
    const std::string copy(sql);
    if (sqlite3_prepare_v2(db, copy.c_str(), static_cast<int>(copy.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("expected row for query: " + copy);
    }
    const std::int64_t val = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return val;
}

std::int64_t query_count_bound_text(sqlite3* db, std::string_view sql, std::string_view arg) {
    sqlite3_stmt* stmt = nullptr;
    const std::string copy(sql);
    if (sqlite3_prepare_v2(db, copy.c_str(), static_cast<int>(copy.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    sqlite3_bind_text(stmt, 1, arg.data(), static_cast<int>(arg.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("expected row for bound query: " + copy);
    }
    const std::int64_t val = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return val;
}

std::map<std::uint64_t, std::uint64_t> query_profile_frame_sizes(sqlite3* db) {
    sqlite3_stmt* stmt = nullptr;
    constexpr std::string_view kSql = "SELECT profile_id, restart_frame_k FROM codec_profile ORDER BY profile_id;";
    if (sqlite3_prepare_v2(db, kSql.data(), static_cast<int>(kSql.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    std::map<std::uint64_t, std::uint64_t> out;
    while (true) {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            sqlite3_finalize(stmt);
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        const auto pid = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 0));
        const auto k   = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 1));
        out.emplace(pid, k);
    }
    sqlite3_finalize(stmt);
    return out;
}

std::vector<record_v3::SegmentHeader> query_run_segment_headers(sqlite3* db, std::string_view run_id) {
    sqlite3_stmt* stmt = nullptr;
    constexpr std::string_view kSql =
        "SELECT s.header FROM run_segment s JOIN run r ON r.ordinal = s.run_ordinal "
        "WHERE r.run_id = ?1 ORDER BY s.sequence;";
    if (sqlite3_prepare_v2(db, kSql.data(), static_cast<int>(kSql.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    sqlite3_bind_text(stmt, 1, run_id.data(), static_cast<int>(run_id.size()), SQLITE_TRANSIENT);
    std::vector<record_v3::SegmentHeader> headers;
    while (true) {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            sqlite3_finalize(stmt);
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        const auto* ptr = static_cast<const char*>(sqlite3_column_blob(stmt, 0));
        const int   sz  = sqlite3_column_bytes(stmt, 0);
        const std::string bytes(ptr != nullptr ? ptr : "", sz > 0 ? static_cast<std::size_t>(sz) : 0U);
        headers.push_back(record_v3::decode_segment_header(bytes));
    }
    sqlite3_finalize(stmt);
    return headers;
}

std::map<std::string, std::string> capture_v3_schema_ddl(sqlite3* db) {
    sqlite3_stmt* stmt = nullptr;
    constexpr std::string_view kSql =
        "SELECT name, sql FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%' ORDER BY name;";
    if (sqlite3_prepare_v2(db, kSql.data(), static_cast<int>(kSql.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    std::map<std::string, std::string> out;
    while (true) {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            sqlite3_finalize(stmt);
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        const auto* name_ptr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const auto* sql_ptr  = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        out.emplace(name_ptr != nullptr ? name_ptr : "", sql_ptr != nullptr ? sql_ptr : "");
    }
    sqlite3_finalize(stmt);
    for (const auto& table : schema::kTables) {
        if (out.count(std::string(table.name)) != 1U) {
            throw std::runtime_error("missing table DDL in sqlite_master: " + std::string(table.name));
        }
    }
    return out;
}

std::map<std::string, std::string> capture_v3_schema_ddl_from_path(const std::filesystem::path& db_path) {
    SqliteReadHandle raw(db_path);
    return capture_v3_schema_ddl(raw.db);
}

std::vector<std::vector<detail_sql_mut::SqlValue>> capture_table_rows_from_path(
    const std::filesystem::path&          db_path,
    const detail_sql_mut::SqlTableSchema& tbl) {
    SqliteReadHandle raw(db_path);
    return detail_sql_mut::select_rows_ordered(raw.db, tbl);
}

void assert_clean_baseline_reads(const CleanCorpusStore& baseline) {
    SQLiteProgramTransitionStore store(baseline.db_path.string(), v3_store_options());
    const auto run = store.load_sync(baseline.owner_scope, baseline.main_run_id);
    ASSERT_TRUE(run.has_value());
    EXPECT_EQ(run->journal_head(), baseline.main_head_publication->journal_record.id);

    const auto events = store.load_events_sync(baseline.owner_scope, baseline.main_run_id, 0);
    EXPECT_EQ(events.size(), baseline.expected_main_events);

    const auto lineage = store.load_run_lineage_sync(baseline.owner_scope, baseline.main_run_id);
    ASSERT_TRUE(lineage.has_value());
    EXPECT_EQ(lineage->id(), baseline.main_head_lineage->id());

    const auto first_head = store.load_lineage_head_sync(
        baseline.owner_scope, baseline.main_lineage_id, baseline.first_lineage_head_id);
    ASSERT_TRUE(first_head.has_value());

    const auto gen = store.load_generation_sync(baseline.owner_scope, baseline.main_lineage_id, 1);
    ASSERT_TRUE(gen.has_value());

    const auto rel_head = store.load_child_relation_head_sync(baseline.owner_scope, baseline.main_run_id);
    ASSERT_TRUE(rel_head.has_value());
    EXPECT_EQ(rel_head->count(), 1U);

    const auto rel = store.load_child_relation_sync(
        baseline.owner_scope, baseline.main_run_id, baseline.child_run_id);
    ASSERT_TRUE(rel.has_value());
    EXPECT_EQ(rel->child().state, ProgramChildState::Dispatched);
}

TEST(SqliteV3CorpusTest, ReasonEnumerationListsAreCompleteUniqueAndPositionBijective) {
    verify_enum_list(kAllVerdictKinds, "VerdictKind");
    verify_enum_list(kAllCorruptReasons, "CorruptReason");
    verify_enum_list(kAllSqliteV3ErrorReasons, "SqliteV3ErrorReason");
    verify_enum_list(kAllRecordV3ErrorCodes, "RecordV3ErrorCode");
}

TEST(SqliteV3CorpusTest, InventoryCoversDeclaredSourcesWithUniqueIdsAndTypedReasons) {
    const auto& inventory = corpus_inventory();
    EXPECT_FALSE(inventory.empty());

    std::set<std::string>      seen_ids;
    std::set<InvariantSource>  seen_sources;
    std::set<std::string>      seen_sql_tables;
    std::set<std::size_t>      verdict_positions;
    std::set<std::size_t>      corrupt_positions;
    std::set<std::size_t>      sqlite_positions;
    std::set<std::size_t>      record_positions;

    for (const auto& entry : inventory) {
        EXPECT_FALSE(entry.id.empty());
        EXPECT_TRUE(seen_ids.insert(entry.id).second) << "duplicate inventory id: " << entry.id;
        EXPECT_FALSE(std::holds_alternative<std::monostate>(entry.expected_reason)) << entry.id;
        EXPECT_TRUE(is_corpus_reason_enum(entry.expected_reason)) << entry.id;
        seen_sources.insert(entry.source);

        if (entry.sql.has_value()) {
            seen_sql_tables.insert(entry.sql->table);
        }
        if (const auto* v = std::get_if<memory_v3::VerdictKind>(&entry.expected_reason)) {
            EXPECT_NE(*v, memory_v3::VerdictKind::Ok);
            verdict_positions.insert(enum_list_position(*v));
        } else if (const auto* c = std::get_if<memory_v3::CorruptReason>(&entry.expected_reason)) {
            corrupt_positions.insert(enum_list_position(*c));
        } else if (const auto* s = std::get_if<SqliteV3ErrorReason>(&entry.expected_reason)) {
            sqlite_positions.insert(enum_list_position(*s));
        } else if (const auto* r = std::get_if<record_v3::RecordV3ErrorCode>(&entry.expected_reason)) {
            record_positions.insert(enum_list_position(*r));
        }
    }

    EXPECT_TRUE(seen_sources.count(InvariantSource::SqlSchema) == 1U);
    EXPECT_TRUE(seen_sources.count(InvariantSource::RecordSchema) == 1U);
    EXPECT_TRUE(seen_sources.count(InvariantSource::StageVerdictKind) == 1U);
    EXPECT_TRUE(seen_sources.count(InvariantSource::ReaderCorruptReason) == 1U);
    EXPECT_TRUE(seen_sources.count(InvariantSource::StoreSqliteV3ErrorReason) == 1U);
    for (const auto& table : schema::kTables) {
        EXPECT_TRUE(seen_sql_tables.count(std::string(table.name)) == 1U)
            << "missing SQL table in inventory: " << table.name;
    }

    for (const UnreachableReasonEntry& entry : kUnreachableReasonEnumerators) {
        if (const auto* v = std::get_if<memory_v3::VerdictKind>(&entry.enumerator)) {
            verdict_positions.insert(enum_list_position(*v));
        } else if (const auto* c = std::get_if<memory_v3::CorruptReason>(&entry.enumerator)) {
            corrupt_positions.insert(enum_list_position(*c));
        } else if (const auto* s = std::get_if<SqliteV3ErrorReason>(&entry.enumerator)) {
            sqlite_positions.insert(enum_list_position(*s));
        } else if (const auto* r = std::get_if<record_v3::RecordV3ErrorCode>(&entry.enumerator)) {
            record_positions.insert(enum_list_position(*r));
        }
    }

    EXPECT_EQ(verdict_positions.size(), kAllVerdictKinds.size());
    EXPECT_EQ(corrupt_positions.size(), kAllCorruptReasons.size());
    EXPECT_EQ(sqlite_positions.size(), kAllSqliteV3ErrorReasons.size());
    EXPECT_EQ(record_positions.size(), kAllRecordV3ErrorCodes.size());
}

TEST(SqliteV3CorpusTest, CleanStoreMultiFrameRunCoversFrameSizesOneTwoEightWithZeroFindingsAtEveryEntry) {
    CorpusTempDir dir;
    const CleanCorpusStore baseline = build_clean_corpus_store(dir.file("clean-multi.db"));

    EXPECT_FALSE(std::filesystem::exists(baseline.db_path.string() + "-wal"));
    EXPECT_FALSE(std::filesystem::exists(baseline.db_path.string() + "-shm"));

    {
        SqliteReadHandle raw(baseline.db_path);
        const auto       profile_ks = query_profile_frame_sizes(raw.db);
        std::set<std::uint64_t> seen_ks;
        const auto headers = query_run_segment_headers(raw.db, baseline.main_run_id);
        ASSERT_EQ(headers.size(), baseline.expected_main_run_segments);
        for (const auto& header : headers) {
            ASSERT_TRUE(profile_ks.count(header.profile_id) == 1U);
            seen_ks.insert(profile_ks.at(header.profile_id));
        }
        const std::set<std::uint64_t> expected_ks(baseline.expected_frame_sizes.begin(),
                                                  baseline.expected_frame_sizes.end());
        EXPECT_EQ(seen_ks, expected_ks);
        EXPECT_EQ(query_count(raw.db, "SELECT COUNT(*) FROM lineage_segment"),
                  static_cast<std::int64_t>(baseline.expected_total_lineage_segments));
        EXPECT_EQ(query_count_bound_text(raw.db,
                                         "SELECT COUNT(*) FROM relation_segment WHERE parent_run_ordinal = "
                                         "(SELECT ordinal FROM run WHERE run_id = ?1)",
                                         baseline.main_run_id),
                  static_cast<std::int64_t>(baseline.expected_main_relation_segments));
        for (const auto& table : schema::kTables) {
            EXPECT_GT(query_count(raw.db, "SELECT COUNT(*) FROM \"" + std::string(table.name) + "\""), 0)
                << "clean corpus store missing row in table: " << table.name;
        }
        EXPECT_GT(query_count(raw.db,
                              "SELECT COUNT(*) FROM run_ref WHERE lease_id IS NOT NULL "
                              "AND lease_segment_sequence IS NOT NULL AND latest_command_sequence IS NOT NULL"),
                  0);
    }

    assert_clean_baseline_reads(baseline);

    for (const CorpusEntry entry : kAllCorpusEntries) {
        SCOPED_TRACE(std::string(entry_name(entry)));
        const std::filesystem::path scratch = dir.path() / ("entry-" + std::string(entry_name(entry)));
        const EntryResult           res     = run_entry_on_store(baseline, baseline.db_path, entry, scratch);
        EXPECT_FALSE(res.has_finding) << describe_typed_reason(res.reason) << ": " << res.detail;
    }
}

TEST(SqliteV3CorpusTest, CleanStorePerFrameSizeOneTwoAndEightGivesZeroFindingsAtEveryEntry) {
    CorpusTempDir dir;
    for (const std::uint64_t k : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{8}}) {
        SCOPED_TRACE("restart_frame_k=" + std::to_string(k));
        const CleanCorpusStore baseline = build_clean_corpus_store_single_frame_k(
            dir.file("clean-k" + std::to_string(k) + ".db"), k);
        EXPECT_FALSE(std::filesystem::exists(baseline.db_path.string() + "-wal"));
        EXPECT_FALSE(std::filesystem::exists(baseline.db_path.string() + "-shm"));
        assert_clean_baseline_reads(baseline);

        for (const CorpusEntry entry : kAllCorpusEntries) {
            SCOPED_TRACE(std::string(entry_name(entry)));
            const std::filesystem::path scratch =
                dir.path() / ("single-k" + std::to_string(k) + "-" + std::string(entry_name(entry)));
            const EntryResult res = run_entry_on_store(baseline, baseline.db_path, entry, scratch);
            EXPECT_FALSE(res.has_finding) << describe_typed_reason(res.reason) << ": " << res.detail;
        }
    }
}

std::string compact_cell_token(const MatrixCell& cell) {
    switch (cell.kind) {
        case MatrixOutcomeKind::RefusedExpected: return "R";
        case MatrixOutcomeKind::NotLookedAt: return "N";
        case MatrixOutcomeKind::Accepted: return "A";
        case MatrixOutcomeKind::RefusedOtherReason: {
            const TypedReason& r = cell.other_reason;
            if (std::holds_alternative<UntypedException>(r)) {
                return "U";
            }
            if (const auto* v = std::get_if<memory_v3::VerdictKind>(&r)) {
                return "V" + std::to_string(enum_list_position(*v));
            }
            if (const auto* v = std::get_if<memory_v3::CorruptReason>(&r)) {
                return "C" + std::to_string(enum_list_position(*v));
            }
            if (const auto* v = std::get_if<SqliteV3ErrorReason>(&r)) {
                return "S" + std::to_string(enum_list_position(*v));
            }
            if (const auto* v = std::get_if<record_v3::RecordV3ErrorCode>(&r)) {
                return "E" + std::to_string(enum_list_position(*v));
            }
            if (const auto* v = std::get_if<memory_v3::HistoryReason>(&r)) {
                return "H:" + std::string(history_reason_name(*v));
            }
            if (const auto* v = std::get_if<memory_v3::RefusalReason>(&r)) {
                return "F:" + std::string(refusal_reason_name(*v));
            }
            if (const auto* v = std::get_if<ProgramTransitionPublishResult>(&r)) {
                return "P:" + std::string(publish_result_name(*v));
            }
            if (const auto* v = std::get_if<ProgramChildRelationRefusal>(&r)) {
                return "L:" + std::string(to_string(*v));
            }
            return "?";
        }
    }
    return "?";
}

TEST(SqliteV3CorpusTest, SqlDeclaredInvariantsMatchExpectedMatrixAndKnownGaps) {
    std::vector<const InvariantEntry*> sql_invariants;
    for (const auto& entry : corpus_inventory()) {
        if (entry.source == InvariantSource::SqlSchema) {
            sql_invariants.push_back(&entry);
        }
    }
    ASSERT_GE(sql_invariants.size(), schema::kTables.size());

    CorpusTempDir          dir;
    const CleanCorpusStore baseline = build_clean_corpus_store(dir.file("sql-baseline.db"));
    (void)detail_sql_mut::sql_schema_map();
    (void)record_v3::schema_data();
    const auto baseline_ddl = capture_v3_schema_ddl_from_path(baseline.db_path);
    std::map<std::string, std::vector<std::vector<detail_sql_mut::SqlValue>>> baseline_tables;
    for (const auto& [tname, tschema] : detail_sql_mut::sql_schema_map()) {
        baseline_tables.emplace(tname, capture_table_rows_from_path(baseline.db_path, tschema));
    }

    memory_v3::ScopedSimulatedClock sim_clock;
    PoisonProbeCache                poison_cache;

    std::vector<std::array<MatrixCell, kAllCorpusEntries.size()>> observed_rows(sql_invariants.size());
    std::vector<MutationRecord>                                   observed_records(sql_invariants.size());
    std::vector<std::optional<DatabaseRefusal>>                   observed_refusals(sql_invariants.size());
    std::vector<std::string>                                      case_errors(sql_invariants.size());
    std::atomic<std::size_t>                                      next_idx{0};

    const unsigned worker_count = std::min<unsigned>(6U, std::max<unsigned>(2U, std::thread::hardware_concurrency()));
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    for (unsigned w = 0; w < worker_count; ++w) {
        workers.emplace_back([&] {
            for (;;) {
                const std::size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= sql_invariants.size()) {
                    break;
                }
                const InvariantEntry&       inv      = *sql_invariants[idx];
                const std::filesystem::path case_dir = dir.path() / ("sql-case-" + std::to_string(idx));
                std::filesystem::create_directories(case_dir);
                const std::filesystem::path mutated_db = case_dir / "mutated.db";
                std::filesystem::copy_file(
                    baseline.db_path, mutated_db, std::filesystem::copy_options::overwrite_existing);
                detail_matrix::clean_sqlite_sidecars(mutated_db);

                try {
                    const AppliedSqlMutation mut = apply_sql_schema_mutation(inv, mutated_db);
                    observed_records[idx]        = mut.record;
                    observed_refusals[idx]       = mut.refused_by_db;
                    if (capture_v3_schema_ddl_from_path(mutated_db) != baseline_ddl) {
                        case_errors[idx] = "schema DDL changed during mutation";
                    } else if (mut.refused_by_db.has_value()) {
                        const auto& tbl = detail_sql_mut::require_table_schema(inv.sql->table);
                        if (capture_table_rows_from_path(mutated_db, tbl) != baseline_tables.at(inv.sql->table)) {
                            case_errors[idx] = "table rows modified despite database refusal";
                        }
                    } else {
                        for (std::size_t ei = 0; ei < kAllCorpusEntries.size(); ++ei) {
                            observed_rows[idx][ei] = evaluate_entry_cell(
                                baseline, inv, mutated_db, kAllCorpusEntries[ei], mut.poison_hook,
                                case_dir / std::string(entry_name(kAllCorpusEntries[ei])), &poison_cache);
                        }
                    }
                } catch (const std::exception& err) {
                    case_errors[idx] = err.what();
                }

                std::error_code ec;
                std::filesystem::remove_all(case_dir, ec);
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }

    std::string compact_report;
    std::string operator_errors;
    for (std::size_t idx = 0; idx < sql_invariants.size(); ++idx) {
        const InvariantEntry& inv = *sql_invariants[idx];
        if (!case_errors[idx].empty()) {
            operator_errors += inv.id + ": " + case_errors[idx] + "\n";
            continue;
        }
        const MutationRecord& rec = observed_records[idx];
        EXPECT_EQ(rec.table, inv.sql->table) << inv.id;
        EXPECT_FALSE(rec.key.empty()) << inv.id;
        EXPECT_FALSE(rec.column.empty()) << inv.id;
        EXPECT_FALSE(rec.old_value.empty()) << inv.id;
        EXPECT_FALSE(rec.new_value.empty()) << inv.id;
        EXPECT_NE(rec.old_value, rec.new_value) << inv.id;

        compact_report += std::to_string(idx) + "=";
        if (observed_refusals[idx].has_value()) {
            compact_report += "DBREF(" + std::to_string(observed_refusals[idx]->extended_errcode) + ")";
        } else {
            for (std::size_t ei = 0; ei < kAllCorpusEntries.size(); ++ei) {
                if (ei > 0) {
                    compact_report += ",";
                }
                compact_report += compact_cell_token(observed_rows[idx][ei]);
            }
        }
        compact_report += ";";
    }

    ASSERT_TRUE(operator_errors.empty()) << operator_errors;

    if (kSqlSchemaExpectedMatrix.size() + kSqlSchemaRefusedByDatabase.size() != sql_invariants.size()) {
        ADD_FAILURE() << "MATRIX_OBSERVED[" << sql_invariants.size() << "]:\n" << compact_report;
        return;
    }

    std::vector<std::size_t>      stored_indices;
    std::vector<std::size_t>      refused_indices;
    std::vector<std::string>      refused_op_names;
    for (std::size_t idx = 0; idx < sql_invariants.size(); ++idx) {
        if (observed_refusals[idx].has_value()) {
            refused_indices.push_back(idx);
            refused_op_names.push_back(describe_sql_operator_name(*sql_invariants[idx]));
        } else {
            stored_indices.push_back(idx);
        }
    }

    ASSERT_EQ(refused_indices.size(), kSqlSchemaRefusedByDatabase.size()) << compact_report;
    for (std::size_t ri = 0; ri < refused_indices.size(); ++ri) {
        const std::size_t           idx      = refused_indices[ri];
        const InvariantEntry&       inv      = *sql_invariants[idx];
        const RefusedByDatabaseRow& expected = kSqlSchemaRefusedByDatabase[ri];
        const RefusedByDatabaseRow  observed{
            inv.id, refused_op_names[ri], observed_refusals[idx]->extended_errcode, observed_refusals[idx]->message};
        EXPECT_EQ(observed.case_id, expected.case_id);
        EXPECT_EQ(observed.operator_name, expected.operator_name) << inv.id;
        EXPECT_EQ(observed.sqlite_extended_errcode, expected.sqlite_extended_errcode) << inv.id;
        EXPECT_EQ(observed.sqlite_error, expected.sqlite_error) << inv.id;
    }

    ASSERT_EQ(stored_indices.size(), kSqlSchemaExpectedMatrix.size()) << compact_report;
    std::vector<std::string_view> observed_gap_ids;
    for (std::size_t si = 0; si < stored_indices.size(); ++si) {
        const std::size_t            idx      = stored_indices[si];
        const InvariantEntry&        inv      = *sql_invariants[idx];
        const ExpectedCaseMatrixRow& expected = kSqlSchemaExpectedMatrix[si];
        EXPECT_EQ(expected.case_id, inv.id);

        bool any_expected = false;
        for (std::size_t ei = 0; ei < kAllCorpusEntries.size(); ++ei) {
            EXPECT_EQ(observed_rows[idx][ei], expected.cells[ei])
                << "matrix mismatch at " << inv.id << " entry " << entry_name(kAllCorpusEntries[ei])
                << " observed=" << format_matrix_cell(observed_rows[idx][ei])
                << " expected=" << format_matrix_cell(expected.cells[ei]);
            if (observed_rows[idx][ei].kind == MatrixOutcomeKind::RefusedExpected) {
                any_expected = true;
            }
        }
        if (!any_expected) {
            observed_gap_ids.push_back(inv.id);
        }
    }

    std::vector<std::string_view> expected_gap_ids;
    expected_gap_ids.reserve(kSqlSchemaKnownGaps.size());
    for (const auto& gap : kSqlSchemaKnownGaps) {
        EXPECT_FALSE(gap.case_id.empty());
        EXPECT_FALSE(gap.operator_name.empty());
        EXPECT_FALSE(gap.entries.empty());
        EXPECT_FALSE(gap.observed_outcome.empty());
        expected_gap_ids.push_back(gap.case_id);
    }
    EXPECT_EQ(observed_gap_ids, expected_gap_ids);
}

template <class ApplyFn>
void verify_corpus_case_suite_with_baseline(std::string_view                           suite_label,
                                            const CleanCorpusStore&                    baseline,
                                            const std::filesystem::path&               dir_path,
                                            const std::vector<CorpusCaseDescriptor>&   cases,
                                            ApplyFn&&                                  apply_fn,
                                            const std::vector<ExpectedCaseMatrixRow>&  expected_matrix,
                                            const std::vector<KnownGapRow>&            expected_gaps,
                                            std::size_t                                min_records_per_case,
                                            const std::vector<RefusedByDatabaseRow>&   expected_refused = {}) {
    const auto baseline_ddl = capture_v3_schema_ddl_from_path(baseline.db_path);
    std::vector<std::array<MatrixCell, kAllCorpusEntries.size()>> observed_rows(cases.size());
    std::vector<std::optional<DatabaseRefusal>>                   observed_refusals(cases.size());
    std::string                                                   compact_report;
    std::string                                                   operator_errors;

    for (std::size_t idx = 0; idx < cases.size(); ++idx) {
        const CorpusCaseDescriptor& desc = cases[idx];
        ASSERT_NE(desc.inventory_entry, nullptr) << desc.case_id;
        EXPECT_EQ(desc.expected_reason, desc.inventory_entry->expected_reason) << desc.case_id;
        const std::filesystem::path case_dir = dir_path / (std::string(suite_label) + "-case-" + std::to_string(idx));
        std::filesystem::create_directories(case_dir);
        const std::filesystem::path mutated_db = case_dir / "mutated.db";
        std::filesystem::copy_file(baseline.db_path, mutated_db, std::filesystem::copy_options::overwrite_existing);
        detail_matrix::clean_sqlite_sidecars(mutated_db);

        try {
            const AppliedCorpusMutation mut = apply_fn(baseline, desc, mutated_db);
            EXPECT_GE(mut.records.size(), min_records_per_case) << desc.case_id;
            for (const auto& rec : mut.records) {
                EXPECT_FALSE(rec.table.empty()) << desc.case_id;
                EXPECT_FALSE(rec.key.empty()) << desc.case_id;
                EXPECT_FALSE(rec.column.empty()) << desc.case_id;
                EXPECT_FALSE(rec.old_value.empty()) << desc.case_id;
                EXPECT_FALSE(rec.new_value.empty()) << desc.case_id;
                EXPECT_NE(rec.old_value, rec.new_value) << desc.case_id << " col=" << rec.column;
            }
            if (capture_v3_schema_ddl_from_path(mutated_db) != baseline_ddl) {
                operator_errors += desc.case_id + ": schema DDL changed during mutation\n";
            } else if (mut.refused_by_db.has_value()) {
                observed_refusals[idx] = mut.refused_by_db;
                compact_report += std::to_string(idx) + "=DBREF(" +
                                  std::to_string(mut.refused_by_db->extended_errcode) + ");";
            } else {
                compact_report += std::to_string(idx) + "=";
                for (std::size_t ei = 0; ei < kAllCorpusEntries.size(); ++ei) {
                    observed_rows[idx][ei] = evaluate_entry_cell_for_reason(
                        baseline, desc.expected_reason, mutated_db, kAllCorpusEntries[ei], mut.poison_hook,
                        case_dir / std::string(entry_name(kAllCorpusEntries[ei])));
                    if (ei > 0) {
                        compact_report += ",";
                    }
                    compact_report += compact_cell_token(observed_rows[idx][ei]);
                }
                compact_report += ";";
            }
        } catch (const std::exception& err) {
            operator_errors += desc.case_id + ": " + err.what() + "\n";
        }

        std::error_code ec;
        std::filesystem::remove_all(case_dir, ec);
    }

    ASSERT_TRUE(operator_errors.empty()) << operator_errors;

    if (expected_matrix.size() + expected_refused.size() != cases.size()) {
        ADD_FAILURE() << "MATRIX_OBSERVED_" << suite_label << "[" << cases.size() << "]:\n" << compact_report;
        return;
    }

    std::vector<std::size_t> stored_indices;
    std::vector<std::size_t> refused_indices;
    for (std::size_t idx = 0; idx < cases.size(); ++idx) {
        if (observed_refusals[idx].has_value()) {
            refused_indices.push_back(idx);
        } else {
            stored_indices.push_back(idx);
        }
    }

    ASSERT_EQ(refused_indices.size(), expected_refused.size()) << compact_report;
    for (std::size_t ri = 0; ri < refused_indices.size(); ++ri) {
        const std::size_t           idx      = refused_indices[ri];
        const CorpusCaseDescriptor& desc     = cases[idx];
        const RefusedByDatabaseRow& expected = expected_refused[ri];
        const RefusedByDatabaseRow  observed{
            desc.case_id, desc.operator_name, observed_refusals[idx]->extended_errcode,
            observed_refusals[idx]->message};
        EXPECT_EQ(observed.case_id, expected.case_id);
        EXPECT_EQ(observed.operator_name, expected.operator_name) << desc.case_id;
        EXPECT_EQ(observed.sqlite_extended_errcode, expected.sqlite_extended_errcode) << desc.case_id;
        EXPECT_EQ(observed.sqlite_error, expected.sqlite_error) << desc.case_id;
    }

    ASSERT_EQ(stored_indices.size(), expected_matrix.size()) << compact_report;
    std::vector<std::string_view> observed_gap_ids;
    for (std::size_t si = 0; si < stored_indices.size(); ++si) {
        const std::size_t            idx      = stored_indices[si];
        const CorpusCaseDescriptor&  desc     = cases[idx];
        const ExpectedCaseMatrixRow& expected = expected_matrix[si];
        EXPECT_EQ(expected.case_id, desc.case_id);

        bool any_expected = false;
        for (std::size_t ei = 0; ei < kAllCorpusEntries.size(); ++ei) {
            EXPECT_EQ(observed_rows[idx][ei], expected.cells[ei])
                << "matrix mismatch at " << desc.case_id << " entry " << entry_name(kAllCorpusEntries[ei])
                << " observed=" << format_matrix_cell(observed_rows[idx][ei])
                << " expected=" << format_matrix_cell(expected.cells[ei]);
            if (observed_rows[idx][ei].kind == MatrixOutcomeKind::RefusedExpected) {
                any_expected = true;
            }
        }
        if (!any_expected) {
            observed_gap_ids.push_back(desc.case_id);
        }
    }

    std::vector<std::string_view> expected_gap_ids;
    expected_gap_ids.reserve(expected_gaps.size());
    for (const auto& gap : expected_gaps) {
        EXPECT_FALSE(gap.case_id.empty());
        EXPECT_FALSE(gap.operator_name.empty());
        EXPECT_FALSE(gap.entries.empty());
        EXPECT_FALSE(gap.observed_outcome.empty());
        expected_gap_ids.push_back(gap.case_id);
    }
    EXPECT_EQ(observed_gap_ids, expected_gap_ids);
}

template <class ApplyFn>
void verify_corpus_case_suite(std::string_view                           suite_label,
                              const std::vector<CorpusCaseDescriptor>&   cases,
                              ApplyFn&&                                  apply_fn,
                              const std::vector<ExpectedCaseMatrixRow>&  expected_matrix,
                              const std::vector<KnownGapRow>&            expected_gaps,
                              std::size_t                                min_records_per_case,
                              const std::vector<RefusedByDatabaseRow>&   expected_refused = {}) {
    CorpusTempDir          dir;
    const CleanCorpusStore baseline = build_clean_corpus_store(dir.file(std::string(suite_label) + "-baseline.db"));
    verify_corpus_case_suite_with_baseline(
        suite_label, baseline, dir.path(), cases, std::forward<ApplyFn>(apply_fn), expected_matrix, expected_gaps,
        min_records_per_case, expected_refused);
}

TEST(SqliteV3CorpusTest, RefSegmentAndIndexInvariantsMatchExpectedMatrixAndKnownGaps) {
    const auto& cases = ref_segment_index_cases();
    ASSERT_FALSE(cases.empty());
    verify_corpus_case_suite(
        "refseg", cases,
        [](const CleanCorpusStore& baseline, const CorpusCaseDescriptor& desc, const std::filesystem::path& db_path) {
            return apply_ref_segment_index_mutation(baseline, desc, db_path);
        },
        kRefSegmentIndexExpectedMatrix, kRefSegmentIndexKnownGaps, 1U);
}

// A publication reads the head it builds on through the store's seeded layout source, with no read of the public reads
// before it. A stored run record that names another owner than the run's own is refused there: the seeded source answers
// the publishing owner's ordinal for the publishing owner's scope only, so the other scope does not resolve to it.
// The effect run of the corpus is interrupted, so the validator answers Conflict to a plain step on it: reaching that
// answer means the head was read and accepted, and the damaged copy must not get there.
TEST(SqliteV3CorpusTest, APublicationOnAHeadWhoseRunRecordNamesAnotherOwnerIsRefusedWithoutAnyPriorRead) {
    CorpusTempDir          dir;
    const CleanCorpusStore baseline = build_clean_corpus_store(dir.file("owner-write-baseline.db"));
    const auto&            cases    = ref_segment_index_cases();
    const auto             desc     = std::find_if(cases.begin(), cases.end(), [](const CorpusCaseDescriptor& d) {
        return d.case_id == "corrupt.OwnerMismatch";
    });
    ASSERT_NE(desc, cases.end());
    const auto effect_run = std::find_if(baseline.runs.begin(), baseline.runs.end(), [](const CorpusRunInfo& r) {
        return r.effect_id.has_value() && r.head_publication.has_value();
    });
    ASSERT_NE(effect_run, baseline.runs.end());

    // The head the step builds on is read from the untouched store; the damaged copy is written without any read before it.
    const auto control_db = dir.file("owner-write-control.db");
    std::filesystem::copy_file(baseline.db_path, control_db, std::filesystem::copy_options::overwrite_existing);
    std::optional<ProgramTransitionPublication> base_pub;
    std::string                                 expected_head;
    std::uint64_t                               expected_fence = 0;
    {
        SQLiteProgramTransitionStore store(control_db.string(), v3_store_options());
        const auto head = store.load_command_publication_head_sync(effect_run->owner_scope, effect_run->run_id);
        ASSERT_TRUE(head.has_value());
        base_pub       = ProgramTransitionPublication{head->run_record, head->journal_record, {}, {}};
        expected_head  = head->journal_record.id;
        expected_fence = head->journal_record.continuation.fence;
    }
    const auto publish_on_effect_run = [&](const std::filesystem::path& db_path) {
        memory_v3::ScopedSimulatedClock clock;
        SQLiteProgramTransitionStore    store(db_path.string(), v3_store_options());
        auto next = make_emit_step(*base_pub, base_pub->run_record.updated_at_ms() + 10, "write-without-prior-read");
        return store.compare_publish_sync(effect_run->owner_scope, expected_head, expected_fence, std::move(next));
    };
    EXPECT_EQ(publish_on_effect_run(control_db), ProgramTransitionPublishResult::Conflict)
        << "the untouched store reads the head and the validator answers";

    const auto case_db = dir.file("owner-write-case.db");
    std::filesystem::copy_file(baseline.db_path, case_db, std::filesystem::copy_options::overwrite_existing);
    (void)apply_ref_segment_index_mutation(baseline, *desc, case_db);
    std::optional<memory_v3::CorruptReason>       refused;
    std::optional<ProgramTransitionPublishResult> result;
    try {
        result = publish_on_effect_run(case_db);
    } catch (const memory_v3::StoredSegmentCorrupt& error) {
        refused = error.reason();
    }
    EXPECT_FALSE(result.has_value()) << "the head of the damaged copy was read and accepted";
    EXPECT_EQ(refused, std::optional<memory_v3::CorruptReason>(memory_v3::CorruptReason::OwnerMismatch));
}

TEST(SqliteV3CorpusTest, CoupledOperatorsMatchExpectedMatrixAndKnownGaps) {
    const auto& cases = coupled_corpus_cases();
    ASSERT_FALSE(cases.empty());
    verify_corpus_case_suite(
        "coupled", cases,
        [](const CleanCorpusStore& baseline, const CorpusCaseDescriptor& desc, const std::filesystem::path& db_path) {
            return apply_coupled_mutation(baseline, desc, db_path);
        },
        kCoupledExpectedMatrix, kCoupledKnownGaps, 2U);
}

TEST(SqliteV3CorpusTest, PointerMisdirectionOperatorsMatchExpectedMatrixAndKnownGaps) {
    const auto& cases = pointer_misdirection_cases();
    ASSERT_FALSE(cases.empty());

    std::map<std::string, std::set<std::string>> targets_by_kind;
    for (const CorpusCaseDescriptor& desc : cases) {
        const std::size_t dot = desc.case_id.rfind('.');
        ASSERT_NE(dot, std::string::npos) << desc.case_id;
        const std::string kind   = desc.case_id.substr(0, dot);
        const std::string target = desc.case_id.substr(dot + 1U);
        EXPECT_TRUE(targets_by_kind[kind].insert(target).second) << desc.case_id;
    }
    const std::set<std::string> expected_targets{"nothing", "older_same_run", "other_format", "other_run"};
    EXPECT_EQ(targets_by_kind.size(), 8U);
    for (const auto& [kind, targets] : targets_by_kind) {
        EXPECT_EQ(targets, expected_targets) << kind;
    }

    std::optional<std::multiset<HashedRecordFingerprint>> baseline_records;
    verify_corpus_case_suite(
        "pointer", cases,
        [&](const CleanCorpusStore& baseline, const CorpusCaseDescriptor& desc, const std::filesystem::path& db_path) {
            if (!baseline_records.has_value()) {
                baseline_records = collect_hashed_record_fingerprints(baseline.db_path);
            }
            const AppliedCorpusMutation mut = apply_pointer_misdirection_mutation(baseline, desc, db_path);
            EXPECT_EQ(collect_hashed_record_fingerprints(db_path), *baseline_records) << desc.case_id;
            return mut;
        },
        kPointerMisdirectionExpectedMatrix, kPointerMisdirectionKnownGaps, 1U, kPointerMisdirectionRefusedByDatabase);
}

TEST(SqliteV3CorpusTest, EquivalentEncodingOperatorsMatchExpectedMatrixAndKnownGaps) {
    const auto& cases = equivalent_encoding_cases();
    ASSERT_FALSE(cases.empty());

    CorpusTempDir          dir;
    const CleanCorpusStore baseline = build_encoding_corpus_store(dir.file("encoding-baseline.db"));
    for (const CorpusEntry entry : kAllCorpusEntries) {
        SCOPED_TRACE(std::string(entry_name(entry)));
        const EntryResult res = run_entry_on_store(
            baseline, baseline.db_path, entry, dir.path() / ("encoding-clean-" + std::string(entry_name(entry))));
        EXPECT_FALSE(res.has_finding) << describe_typed_reason(res.reason) << ": " << res.detail;
    }

    std::vector<std::string>          baseline_tuples;
    const auto baseline_envelopes = collect_segment_entry_envelopes(baseline.db_path, &baseline_tuples);

    verify_corpus_case_suite_with_baseline(
        "encoding", baseline, dir.path(), cases,
        [&](const CleanCorpusStore& cur_baseline, const CorpusCaseDescriptor& desc,
            const std::filesystem::path& db_path) {
            const AppliedCorpusMutation mut = apply_equivalent_encoding_mutation(cur_baseline, desc, db_path);
            std::vector<std::string>    mut_tuples;
            EXPECT_EQ(collect_segment_entry_envelopes(db_path, &mut_tuples), baseline_envelopes) << desc.case_id;
            EXPECT_NE(mut_tuples, baseline_tuples) << desc.case_id;
            return mut;
        },
        kEquivalentEncodingExpectedMatrix, kEquivalentEncodingKnownGaps, 1U);
}

TEST(SqliteV3CorpusTest, CoverageSupplementAndAllFourReasonEnumerationsAndSummary) {
    const auto& cases = coverage_supplement_cases();
    ASSERT_FALSE(cases.empty());
    verify_corpus_case_suite(
        "coverage", cases,
        [](const CleanCorpusStore& baseline, const CorpusCaseDescriptor& desc, const std::filesystem::path& db_path) {
            return apply_coverage_supplement_mutation(baseline, desc, db_path);
        },
        kCoverageSupplementExpectedMatrix, kCoverageSupplementKnownGaps, 1U);

    std::set<std::size_t>         verdict_reached;
    std::set<std::size_t>         corrupt_reached;
    std::set<std::size_t>         sqlite_reached;
    std::set<std::size_t>         record_reached;
    std::vector<std::string_view> observed_gap_ids;
    std::vector<std::string_view> observed_real_gap_ids;
    std::vector<std::string_view> observed_product_question_ids;

    const CorpusOutcomeSummary summary = compute_corpus_summary_and_reached(
        kSqlSchemaExpectedMatrix, kSqlSchemaRefusedByDatabase, verdict_reached, corrupt_reached,
        sqlite_reached, record_reached, &observed_gap_ids, &observed_real_gap_ids, &observed_product_question_ids);

    std::set<std::size_t> verdict_unreachable;
    std::set<std::size_t> corrupt_unreachable;
    std::set<std::size_t> sqlite_unreachable;
    std::set<std::size_t> record_unreachable;

    for (const UnreachableReasonEntry& entry : kUnreachableReasonEnumerators) {
        EXPECT_FALSE(entry.why_unreachable_from_stored_state.empty()) << describe_typed_reason(entry.enumerator);
        EXPECT_TRUE(is_corpus_reason_enum(entry.enumerator)) << describe_typed_reason(entry.enumerator);
        if (const auto* v = std::get_if<memory_v3::VerdictKind>(&entry.enumerator)) {
            EXPECT_TRUE(verdict_unreachable.insert(enum_list_position(*v)).second)
                << describe_typed_reason(entry.enumerator);
        } else if (const auto* c = std::get_if<memory_v3::CorruptReason>(&entry.enumerator)) {
            EXPECT_TRUE(corrupt_unreachable.insert(enum_list_position(*c)).second)
                << describe_typed_reason(entry.enumerator);
        } else if (const auto* s = std::get_if<SqliteV3ErrorReason>(&entry.enumerator)) {
            EXPECT_TRUE(sqlite_unreachable.insert(enum_list_position(*s)).second)
                << describe_typed_reason(entry.enumerator);
        } else if (const auto* r = std::get_if<record_v3::RecordV3ErrorCode>(&entry.enumerator)) {
            EXPECT_TRUE(record_unreachable.insert(enum_list_position(*r)).second)
                << describe_typed_reason(entry.enumerator);
        }
    }

    const auto check_enum_partition = [](const auto&                 all_list,
                                         const std::set<std::size_t>& reached_set,
                                         const std::set<std::size_t>& unreachable_set,
                                         std::string_view             enum_label) {
        SCOPED_TRACE(std::string(enum_label));
        for (const auto val : all_list) {
            const std::size_t pos          = enum_list_position(val);
            const bool        in_reached   = reached_set.count(pos) != 0U;
            const bool        in_unreached = unreachable_set.count(pos) != 0U;
            EXPECT_NE(in_reached, in_unreached)
                << enum_label << "::" << enum_name(val)
                << " (in_reached=" << in_reached << ", in_unreached=" << in_unreached << ")";
        }
        EXPECT_EQ(reached_set.size() + unreachable_set.size(), all_list.size());
    };

    check_enum_partition(kAllVerdictKinds, verdict_reached, verdict_unreachable, "VerdictKind");
    check_enum_partition(kAllCorruptReasons, corrupt_reached, corrupt_unreachable, "CorruptReason");
    check_enum_partition(kAllSqliteV3ErrorReasons, sqlite_reached, sqlite_unreachable, "SqliteV3ErrorReason");
    check_enum_partition(kAllRecordV3ErrorCodes, record_reached, record_unreachable, "RecordV3ErrorCode");

    const std::size_t expected_total_cases =
        kSqlSchemaExpectedMatrix.size() + kSqlSchemaRefusedByDatabase.size() + ref_segment_index_cases().size() +
        coupled_corpus_cases().size() + pointer_misdirection_cases().size() + equivalent_encoding_cases().size() +
        coverage_supplement_cases().size();
    EXPECT_EQ(summary.total_cases, expected_total_cases);

    const std::vector<RefusedByDatabaseRow> all_refused = collect_all_refused_by_database();
    EXPECT_EQ(summary.refused_by_database_cases, all_refused.size());
    EXPECT_EQ(summary.stored_state_cases + summary.refused_by_database_cases, summary.total_cases);
    EXPECT_EQ(summary.total_cells, summary.stored_state_cases * kAllCorpusEntries.size());
    EXPECT_EQ(summary.refused_expected_cells + summary.refused_other_reason_cells + summary.not_looked_at_cells +
                  summary.accepted_cells,
              summary.total_cells);
    EXPECT_EQ(summary.cases_reaching_expected_reason + summary.known_gap_cases, summary.stored_state_cases);
    EXPECT_EQ(summary.cases_refused_other_reason_only + summary.cases_accepted_without_refusal +
                  summary.cases_not_looked_at_only,
              summary.known_gap_cases);

    std::set<std::string_view> refused_ids;
    for (const RefusedByDatabaseRow& row : all_refused) {
        EXPECT_FALSE(row.case_id.empty());
        EXPECT_FALSE(row.operator_name.empty());
        EXPECT_NE(row.sqlite_extended_errcode, 0);
        EXPECT_FALSE(row.sqlite_error.empty());
        EXPECT_TRUE(refused_ids.insert(row.case_id).second) << row.case_id;
    }

    const std::vector<KnownGapRow> all_gaps = collect_all_known_gaps();
    EXPECT_EQ(all_gaps.size(), summary.known_gap_cases);
    std::vector<std::string_view> listed_gap_ids;
    listed_gap_ids.reserve(all_gaps.size());
    for (const KnownGapRow& gap : all_gaps) {
        EXPECT_FALSE(gap.case_id.empty());
        EXPECT_FALSE(gap.operator_name.empty());
        EXPECT_FALSE(gap.entries.empty());
        EXPECT_FALSE(gap.observed_outcome.empty());
        EXPECT_EQ(refused_ids.count(gap.case_id), 0U) << gap.case_id;
        listed_gap_ids.push_back(gap.case_id);
    }
    EXPECT_EQ(observed_gap_ids, listed_gap_ids);

    const std::vector<KnownGapRow> real_gaps         = collect_real_gaps();
    const std::vector<KnownGapRow> product_questions = collect_product_questions();
    EXPECT_FALSE(real_gaps.empty());
    EXPECT_FALSE(product_questions.empty());
    EXPECT_EQ(summary.real_gap_cases + summary.product_question_cases, summary.known_gap_cases);
    EXPECT_EQ(real_gaps.size(), summary.real_gap_cases);
    EXPECT_EQ(product_questions.size(), summary.product_question_cases);

    std::vector<std::string_view> listed_real_gap_ids;
    listed_real_gap_ids.reserve(real_gaps.size());
    for (const KnownGapRow& row : real_gaps) {
        listed_real_gap_ids.push_back(row.case_id);
    }
    EXPECT_EQ(observed_real_gap_ids, listed_real_gap_ids);

    std::vector<std::string_view> listed_question_ids;
    listed_question_ids.reserve(product_questions.size());
    for (const KnownGapRow& row : product_questions) {
        listed_question_ids.push_back(row.case_id);
    }
    EXPECT_EQ(observed_product_question_ids, listed_question_ids);
}

TEST(SqliteV3CorpusTest, DuplicateRowPoisonProbeLeavesOriginalRowIntactAndDistinguishesDuplicateReads) {
    CorpusTempDir          dir;
    const CleanCorpusStore baseline = build_clean_corpus_store(dir.file("dup-poison-baseline.db"));

    const detail_sql_mut::SqlTableSchema& owner_tbl = detail_sql_mut::require_table_schema("owner");

    const std::filesystem::path dup_db = dir.file("dup-owner.db");
    std::filesystem::copy_file(baseline.db_path, dup_db, std::filesystem::copy_options::overwrite_existing);

    std::vector<detail_sql_mut::SqlValue> orig_row;
    {
        detail_sql_mut::RawRwDb rw(dup_db);
        const auto              rows = detail_sql_mut::select_rows_ordered(rw.get(), owner_tbl);
        ASSERT_FALSE(rows.empty());
        orig_row = rows.front();
        detail_sql_mut::exec_sql(rw.get(), "PRAGMA foreign_keys = OFF;");
        const std::vector<detail_sql_mut::SqlValue> extra_dup1{
            detail_sql_mut::SqlValue::int_val(999),
            detail_sql_mut::SqlValue::text_val(baseline.owner_scope + "-dup-1"),
        };
        detail_sql_mut::insert_row_values(rw.get(), owner_tbl, extra_dup1);
    }

    const std::vector<detail_sql_mut::SqlValue> dup_row1{
        detail_sql_mut::SqlValue::int_val(999),
        detail_sql_mut::SqlValue::text_val(baseline.owner_scope + "-dup-1"),
    };
    const std::vector<detail_sql_mut::SqlValue> dup_row2{
        detail_sql_mut::SqlValue::int_val(998),
        detail_sql_mut::SqlValue::text_val(baseline.owner_scope + "-dup-2"),
    };
    const PoisonProbeHook orig_hook = detail_sql_mut::make_duplicate_row_poison_hook(owner_tbl, orig_row);
    const PoisonProbeHook dup1_hook = detail_sql_mut::make_duplicate_row_poison_hook(owner_tbl, dup_row1);
    const PoisonProbeHook dup2_hook = detail_sql_mut::make_duplicate_row_poison_hook(owner_tbl, dup_row2);

    EXPECT_NE(orig_hook.cache_key, dup1_hook.cache_key);
    EXPECT_NE(dup1_hook.cache_key, dup2_hook.cache_key);

    const std::filesystem::path verify_poison_db = dir.file("verify-poison.db");
    std::filesystem::copy_file(dup_db, verify_poison_db, std::filesystem::copy_options::overwrite_existing);
    dup1_hook.apply_poison(verify_poison_db);
    {
        SqliteReadHandle raw(verify_poison_db);
        EXPECT_EQ(query_count(raw.db, "SELECT COUNT(*) FROM owner WHERE ordinal = 1;"), 1);
        EXPECT_EQ(query_count(raw.db, "SELECT COUNT(*) FROM owner WHERE ordinal = 999;"), 0);
        EXPECT_EQ(query_count(raw.db, "SELECT COUNT(*) FROM owner WHERE ordinal = -99;"), 1);
    }

    PoisonProbeCache cache;
    const MatrixCell dup1_cell = evaluate_entry_cell_for_reason(
        baseline, memory_v3::CorruptReason::NoTableRow, dup_db, CorpusEntry::PointReadHead, dup1_hook,
        dir.file("scratch-dup1"), &cache);
    EXPECT_EQ(dup1_cell.kind, MatrixOutcomeKind::NotLookedAt);
    ASSERT_TRUE(cache.lookup(dup1_hook.cache_key, CorpusEntry::PointReadHead).has_value());
    EXPECT_FALSE(*cache.lookup(dup1_hook.cache_key, CorpusEntry::PointReadHead));

    const MatrixCell orig_cell = evaluate_entry_cell_for_reason(
        baseline, memory_v3::CorruptReason::NoTableRow, dup_db, CorpusEntry::PointReadHead, orig_hook,
        dir.file("scratch-orig"), &cache);
    EXPECT_EQ(orig_cell.kind, MatrixOutcomeKind::Accepted);
    ASSERT_TRUE(cache.lookup(orig_hook.cache_key, CorpusEntry::PointReadHead).has_value());
    EXPECT_TRUE(*cache.lookup(orig_hook.cache_key, CorpusEntry::PointReadHead));
}

TEST(SqliteV3CorpusTest, CorpusSummaryPrintsCountsRealGapsProductQuestionsAndUnreachableReasons) {
    std::set<std::size_t>         verdict_reached;
    std::set<std::size_t>         corrupt_reached;
    std::set<std::size_t>         sqlite_reached;
    std::set<std::size_t>         record_reached;
    std::vector<std::string_view> observed_gap_ids;
    std::vector<std::string_view> observed_real_gap_ids;
    std::vector<std::string_view> observed_product_question_ids;

    const CorpusOutcomeSummary summary = compute_corpus_summary_and_reached(
        kSqlSchemaExpectedMatrix, kSqlSchemaRefusedByDatabase, verdict_reached, corrupt_reached,
        sqlite_reached, record_reached, &observed_gap_ids, &observed_real_gap_ids, &observed_product_question_ids);

    const std::vector<KnownGapRow> real_gaps         = collect_real_gaps();
    const std::vector<KnownGapRow> product_questions = collect_product_questions();

    EXPECT_GT(summary.total_cases, 0U);
    EXPECT_EQ(summary.stored_state_cases + summary.refused_by_database_cases, summary.total_cases);
    EXPECT_EQ(summary.cases_reaching_expected_reason + summary.known_gap_cases, summary.stored_state_cases);
    EXPECT_EQ(summary.real_gap_cases + summary.product_question_cases, summary.known_gap_cases);
    EXPECT_EQ(real_gaps.size(), summary.real_gap_cases);
    EXPECT_EQ(product_questions.size(), summary.product_question_cases);
    EXPECT_EQ(observed_gap_ids.size(), summary.known_gap_cases);
    EXPECT_EQ(observed_real_gap_ids.size(), real_gaps.size());
    EXPECT_EQ(observed_product_question_ids.size(), product_questions.size());

    const std::size_t total_enum_values = kAllVerdictKinds.size() + kAllCorruptReasons.size() +
                                          kAllSqliteV3ErrorReasons.size() + kAllRecordV3ErrorCodes.size();
    const std::size_t reached_enum_values =
        verdict_reached.size() + corrupt_reached.size() + sqlite_reached.size() + record_reached.size();
    EXPECT_EQ(reached_enum_values + kUnreachableReasonEnumerators.size(), total_enum_values);

    const std::string report =
        format_corpus_summary_report(summary, real_gaps, product_questions, kUnreachableReasonEnumerators);
    std::cout << report << std::flush;

    EXPECT_NE(report.find("SQLite v3 Corruption Corpus Summary\n"), std::string::npos);
    EXPECT_NE(report.find("cases generated: " + std::to_string(summary.total_cases) + "\n"), std::string::npos);
    EXPECT_NE(report.find("refused by the database: " + std::to_string(summary.refused_by_database_cases) + "\n"),
              std::string::npos);
    EXPECT_NE(report.find("detected with the inventory's reason: " +
                          std::to_string(summary.cases_reaching_expected_reason) + "\n"),
              std::string::npos);
    EXPECT_NE(report.find("real gaps (" + std::to_string(real_gaps.size()) + "):\n"), std::string::npos);
    for (const KnownGapRow& gap : real_gaps) {
        EXPECT_NE(report.find("  - " + std::string(gap.case_id) + "\n"), std::string::npos) << gap.case_id;
    }
    EXPECT_NE(report.find("questions for the product (" + std::to_string(product_questions.size()) + "):\n"),
              std::string::npos);
    for (const KnownGapRow& question : product_questions) {
        EXPECT_NE(report.find("  - " + std::string(question.case_id) + "\n"), std::string::npos) << question.case_id;
    }
    EXPECT_NE(
        report.find("unreachable reason values (" + std::to_string(kUnreachableReasonEnumerators.size()) + "):\n"),
        std::string::npos);
    for (const UnreachableReasonEntry& entry : kUnreachableReasonEnumerators) {
        EXPECT_NE(report.find("  - " + describe_typed_reason(entry.enumerator) + "\n"), std::string::npos)
            << describe_typed_reason(entry.enumerator);
    }
}

}  // namespace
}  // namespace neograph::program::detail::sqlite_v3::corpus
