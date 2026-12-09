#include <neograph/program/sqlite_transition_store.h>

#include "../core/process_generation.h"
#include "../core/runtime_clock.h"
#include "../core/sqlite_wal.h"
#include "canonical_json.h"
#include "checked_transitions.h"
#include "node_retry_budget.h"
#include "store_method_counters.h"
#include "command_publication_head.h"
#include "memory_v3_codec.h"
#include "memory_v3_reads.h"
#include "own_head_hints.h"
#include "publication_queue.h"
#include "publication_plan.h"
#include "record_v3_error.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_typed.h"
#include "run_record_cache.h"
#include "sqlite_statement_cache.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_gc.h"
#include "sqlite_v3_mixed_reads.h"
#include "sqlite_v3_reencode.h"
#include "sqlite_v3_seeded_source.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_store_shadow.h"
#include "sqlite_v3_writer.h"
#include "transition_history_fold.h"
#include "transition_validator.h"
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace neograph::program {
namespace {

using detail::transition::Borrowed;

[[noreturn]] void throw_sqlite(sqlite3* db, std::string_view operation) {
    throw std::runtime_error(std::string(operation) + ": " +
                             (db ? sqlite3_errmsg(db) : "SQLite unavailable"));
}

void exec(sqlite3* db, std::string_view sql) {
    char* error = nullptr;
    if (sqlite3_exec(db, sql.data(), nullptr, nullptr, &error) != SQLITE_OK) {
        const std::string message = error ? error : sqlite3_errmsg(db);
        sqlite3_free(error);
        throw std::runtime_error("SQLite " + std::string(sql.substr(0, 48)) + ": " + message);
    }
}

using detail::sqlite_v3::find_statement_cache;
using detail::sqlite_v3::PooledStatement;
using detail::sqlite_v3::register_statement_cache;
using detail::sqlite_v3::StatementCache;
using detail::sqlite_v3::unregister_statement_cache;

class Statement final {
public:
    Statement(sqlite3* db, std::string_view sql) : db_(db), pooled_(db, sql), statement_(pooled_.get()) {}
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;

    sqlite3_stmt* get() const noexcept { return statement_; }

    void bind_text(int index, std::string_view value) {
        if (sqlite3_bind_text(statement_, index, value.data(), static_cast<int>(value.size()),
                              SQLITE_TRANSIENT) != SQLITE_OK)
            throw_sqlite(db_, "SQLite bind text");
    }

    void bind_blob(int index, std::string_view value) {
        if (sqlite3_bind_blob(statement_, index, value.data(), static_cast<int>(value.size()),
                              SQLITE_TRANSIENT) != SQLITE_OK)
            throw_sqlite(db_, "SQLite bind blob");
    }

    void bind_null(int index) {
        if (sqlite3_bind_null(statement_, index) != SQLITE_OK)
            throw_sqlite(db_, "SQLite bind null");
    }

    void bind_uint64(int index, std::uint64_t value) {
        if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
            throw std::invalid_argument("Program transition sequence exceeds SQLite integer range");
        if (sqlite3_bind_int64(statement_, index, static_cast<sqlite3_int64>(value)) != SQLITE_OK)
            throw_sqlite(db_, "SQLite bind integer");
    }

    void bind_int64(int index, std::int64_t value) {
        if (sqlite3_bind_int64(statement_, index, static_cast<sqlite3_int64>(value)) != SQLITE_OK)
            throw_sqlite(db_, "SQLite bind signed integer");
    }

    bool step_row() {
        const int result = sqlite3_step(statement_);
        if (result == SQLITE_ROW) return true;
        if (result == SQLITE_DONE) return false;
        throw_sqlite(db_, "SQLite step");
    }

    void step_done() {
        if (sqlite3_step(statement_) != SQLITE_DONE) throw_sqlite(db_, "SQLite step");
    }

    void reset() {
        if (sqlite3_reset(statement_) != SQLITE_OK) throw_sqlite(db_, "SQLite reset");
        if (sqlite3_clear_bindings(statement_) != SQLITE_OK)
            throw_sqlite(db_, "SQLite clear bindings");
    }

private:
    sqlite3*        db_ = nullptr;
    PooledStatement pooled_;
    sqlite3_stmt*   statement_ = nullptr;
};

using Transaction = detail::sqlite_v3::SqlTransactionGuard;

std::string column_blob(sqlite3_stmt* statement, int index) {
    const auto* bytes = static_cast<const char*>(sqlite3_column_blob(statement, index));
    const int size = sqlite3_column_bytes(statement, index);
    if ((!bytes && size != 0) || size < 0)
        throw std::runtime_error("SQLite returned an invalid transition blob");
    return std::string(bytes ? bytes : "", static_cast<std::size_t>(size));
}

std::string column_text(sqlite3_stmt* statement, int index) {
    const auto* bytes = reinterpret_cast<const char*>(sqlite3_column_text(statement, index));
    const int size = sqlite3_column_bytes(statement, index);
    if ((!bytes && size != 0) || size < 0)
        throw std::runtime_error("SQLite returned an invalid transition text value");
    return std::string(bytes ? bytes : "", static_cast<std::size_t>(size));
}

std::optional<std::string> column_optional_blob(sqlite3_stmt* statement, int index) {
    if (sqlite3_column_type(statement, index) == SQLITE_NULL) return std::nullopt;
    return column_blob(statement, index);
}

bool table_exists(sqlite3* db, std::string_view name) {
    Statement statement(
        db, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?1 LIMIT 1");
    statement.bind_text(1, name);
    return statement.step_row();
}

struct StoredHead {
    ProgramRunRecord          run_record;
    ProgramJournalRecord      journal_record;
    std::optional<MigrationPlan> migration_plan;
    std::string               last_publication_bytes;
};

ProgramRunRecord parse_run_record(detail::RunRecordCache* cache,
                                  std::string_view        owner_scope,
                                  std::string_view        run_id,
                                  std::string_view        stored_bytes) {
    if (cache) return cache->parse(owner_scope, run_id, stored_bytes);
    auto parsed = ProgramRunRecord::parse(stored_bytes);
    if (parsed.owner_scope() != owner_scope || parsed.run_id() != run_id) {
        throw std::invalid_argument("Stored Program run record key binding is corrupt");
    }
    return parsed;
}

std::optional<StoredHead> load_head(sqlite3*                db,
                                    std::string_view        owner_scope,
                                    std::string_view        run_id,
                                    detail::RunRecordCache* cache = nullptr) {
    Statement statement(
        db, "SELECT run_record_bytes, journal_record_bytes, migration_plan_bytes, "
            "last_publication_bytes FROM main.program_transition_run_heads_v2 "
            "WHERE owner_scope = ?1 AND run_id = ?2");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    if (!statement.step_row()) {
        if (cache) cache->erase(owner_scope, run_id);
        return std::nullopt;
    }

    const auto migration_plan_bytes = column_optional_blob(statement.get(), 2);
    return StoredHead{parse_run_record(cache, owner_scope, run_id, column_blob(statement.get(), 0)),
                      ProgramJournalRecord::parse(column_blob(statement.get(), 1)),
                      migration_plan_bytes
                          ? std::optional<MigrationPlan>(MigrationPlan::parse(*migration_plan_bytes))
                          : std::nullopt,
                       column_blob(statement.get(), 3)};
}

// One column of a run head, for a caller that needs only that column. An absent row reads as absent and drops the
// parsed-record cache entry, as load_head does; `parse` turns the column of a present row into the result.
template <typename Parse>
auto read_head_column(sqlite3* db, std::string_view owner_scope, std::string_view run_id,
                      const char* column, detail::RunRecordCache* cache, Parse&& parse)
    -> std::optional<decltype(parse(std::declval<Statement&>()))> {
    Statement statement(db, std::string("SELECT ") + column +
                                " FROM main.program_transition_run_heads_v2 WHERE owner_scope = ?1 AND run_id = ?2");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    if (!statement.step_row()) {
        if (cache) cache->erase(owner_scope, run_id);
        return std::nullopt;
    }
    return parse(statement);
}

std::string with_v3_stream_state_sql(std::string_view select_sql) {
    std::string_view probe = detail::sqlite_v3::schema::kSelectHasAnyV3StreamSql;
    while (!probe.empty() && (probe.back() == ';' || probe.back() == ' ')) {
        probe.remove_suffix(1);
    }
    return "WITH v3_state(has_v3) AS (" + std::string(probe) + ") " + std::string(select_sql);
}

bool step_v3_state_single_row(Statement& statement) {
    if (!statement.step_row()) throw std::runtime_error("SQLite v3 state probe returned no row");
    return sqlite3_column_int(statement.get(), 0) != 0;
}

std::optional<ProgramRunRecord> load_head_run_record(sqlite3* db, std::string_view owner_scope,
                                                     std::string_view run_id,
                                                     detail::RunRecordCache* cache) {
    return read_head_column(db, owner_scope, run_id, "run_record_bytes", cache, [&](Statement& row) {
        return parse_run_record(cache, owner_scope, run_id, column_blob(row.get(), 0));
    });
}

detail::sqlite_v3::V2OnlyRead<std::optional<ProgramRunRecord>> load_head_run_record_if_no_v3(
    sqlite3* db, std::string_view owner_scope, std::string_view run_id, detail::RunRecordCache* cache) {
    static const std::string kSql = with_v3_stream_state_sql(
        "SELECT v3_state.has_v3, h.run_record_bytes FROM v3_state "
        "LEFT JOIN main.program_transition_run_heads_v2 h "
        "ON v3_state.has_v3 = 0 AND h.owner_scope = ?1 AND h.run_id = ?2");
    Statement statement(db, kSql);
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    if (step_v3_state_single_row(statement)) return {true, std::nullopt};
    if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) {
        if (cache) cache->erase(owner_scope, run_id);
        return {false, std::nullopt};
    }
    return {false, parse_run_record(cache, owner_scope, run_id, column_blob(statement.get(), 1))};
}

std::optional<ProgramJournalRecord> load_head_journal_record(sqlite3* db, std::string_view owner_scope,
                                                             std::string_view run_id,
                                                             detail::RunRecordCache* cache) {
    return read_head_column(db, owner_scope, run_id, "journal_record_bytes", cache, [&](Statement& row) {
        return ProgramJournalRecord::parse(column_blob(row.get(), 0));
    });
}

std::optional<MigrationPlan> load_head_migration_plan(sqlite3* db, std::string_view owner_scope,
                                                      std::string_view run_id,
                                                      detail::RunRecordCache* cache) {
    const auto plan = read_head_column(
        db, owner_scope, run_id, "migration_plan_bytes", cache, [&](Statement& row) {
            const auto bytes = column_optional_blob(row.get(), 0);
            return bytes ? std::optional<MigrationPlan>(MigrationPlan::parse(*bytes)) : std::nullopt;
        });
    return plan ? *plan : std::nullopt;
}

ProgramRunLineage parse_lineage_head(std::string_view bytes, std::string_view owner_scope,
                                     std::string_view lineage_id) {
    auto lineage = ProgramRunLineage::parse(bytes);
    if (lineage.owner_scope() != owner_scope || lineage.lineage_id() != lineage_id)
        throw std::invalid_argument("Stored Program lineage head binding is corrupt");
    return lineage;
}

std::optional<ProgramRunLineage> load_current_lineage_head(sqlite3* db,
                                                            std::string_view owner_scope,
                                                            std::string_view lineage_id) {
    Statement statement(
        db, "SELECT head_bytes FROM main.program_run_lineage_heads_v1 "
            "WHERE owner_scope = ?1 AND lineage_id = ?2");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, lineage_id);
    if (!statement.step_row()) return std::nullopt;
    return parse_lineage_head(column_blob(statement.get(), 0), owner_scope, lineage_id);
}

// The lineage a run belongs to and that lineage's head, in one statement. `id` is empty when the run belongs to
// no lineage; `head` is empty when the association names a lineage with no head.
struct RunLineageRead {
    std::optional<std::string>       id;
    std::optional<ProgramRunLineage> head;
};

RunLineageRead load_run_lineage_and_head(sqlite3* db, std::string_view owner_scope,
                                         std::string_view run_id) {
    Statement statement(
        db, "SELECT r.lineage_id, h.head_bytes FROM main.program_run_lineage_runs_v1 r "
            "LEFT JOIN main.program_run_lineage_heads_v1 h "
            "ON h.owner_scope = r.owner_scope AND h.lineage_id = r.lineage_id "
            "WHERE r.owner_scope = ?1 AND r.run_id = ?2");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    if (!statement.step_row()) return {};
    RunLineageRead read;
    read.id = column_text(statement.get(), 0);
    if (sqlite3_column_type(statement.get(), 1) != SQLITE_NULL)
        read.head = parse_lineage_head(column_blob(statement.get(), 1), owner_scope, *read.id);
    return read;
}

ProgramRunLineage parse_lineage_history_head(std::string_view bytes, std::string_view owner_scope,
                                               std::string_view lineage_id, std::string_view head_id) {
    auto lineage = ProgramRunLineage::parse(bytes);
    if (lineage.owner_scope() != owner_scope || lineage.lineage_id() != lineage_id ||
        lineage.id() != head_id)
        throw std::invalid_argument("Stored Program lineage history is corrupt");
    return lineage;
}

std::optional<ProgramRunLineage> load_historical_lineage_head(sqlite3* db,
                                                               std::string_view owner_scope,
                                                               std::string_view lineage_id,
                                                               std::string_view head_id) {
    Statement statement(
        db, "SELECT canonical_bytes FROM main.program_run_lineage_history_v1 "
            "WHERE owner_scope = ?1 AND lineage_id = ?2 AND head_id = ?3");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, lineage_id);
    statement.bind_text(3, head_id);
    if (!statement.step_row()) return std::nullopt;
    return parse_lineage_history_head(column_blob(statement.get(), 0), owner_scope, lineage_id, head_id);
}

ProgramRunGeneration parse_generation_row(sqlite3_stmt* stmt, int id_col, int bytes_col,
                                          std::string_view owner_scope, std::string_view lineage_id,
                                          std::uint64_t generation, detail::GenerationCache* cache) {
    auto value = ProgramRunGeneration::parse(column_blob(stmt, bytes_col));
    if (value.owner_scope() != owner_scope || value.lineage_id() != lineage_id ||
        value.generation() != generation || value.id() != column_text(stmt, id_col))
        throw std::invalid_argument("Stored Program generation binding is corrupt");
    if (cache) cache->put(owner_scope, lineage_id, generation, value);
    return value;
}

std::optional<ProgramRunGeneration> load_generation_record(sqlite3* db,
                                                            std::string_view owner_scope,
                                                            std::string_view lineage_id,
                                                            std::uint64_t generation,
                                                            detail::GenerationCache* cache = nullptr) {
    if (cache) {
        if (auto cached = cache->get(owner_scope, lineage_id, generation)) return cached;
    }
    Statement statement(
        db, "SELECT generation_id, canonical_bytes FROM main.program_run_generations_v1 "
            "WHERE owner_scope = ?1 AND lineage_id = ?2 AND generation = ?3");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, lineage_id);
    statement.bind_uint64(3, generation);
    if (!statement.step_row()) return std::nullopt;
    return parse_generation_row(statement.get(), 0, 1, owner_scope, lineage_id, generation, cache);
}

ProgramTransitionPublication parse_generation_initial_publication_row(
    sqlite3_stmt* stmt, int pub_gen_id_col, int bytes_col, int gen_id_col,
    std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) {
    auto publication = ProgramTransitionPublication::parse(column_blob(stmt, bytes_col));
    if (!publication.run_generation || !publication.run_lineage ||
        column_text(stmt, pub_gen_id_col) != column_text(stmt, gen_id_col) ||
        publication.run_generation->id() != column_text(stmt, gen_id_col) ||
        publication.run_generation->owner_scope() != owner_scope ||
        publication.run_generation->lineage_id() != lineage_id ||
        publication.run_generation->generation() != generation) {
        throw std::invalid_argument("Stored Program generation publication binding is corrupt");
    }
    return publication;
}

std::optional<ProgramTransitionPublication> load_generation_initial_publication_record(
    sqlite3* db, std::string_view owner_scope, std::string_view lineage_id,
    std::uint64_t generation) {
    Statement statement(
        db, "SELECT p.generation_id, p.canonical_bytes, g.generation_id FROM "
            "main.program_run_generation_publications_v1 p JOIN main.program_run_generations_v1 g "
            "ON g.owner_scope = p.owner_scope AND g.lineage_id = p.lineage_id "
            "AND g.generation = p.generation "
            "WHERE p.owner_scope = ?1 AND p.lineage_id = ?2 AND p.generation = ?3");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, lineage_id);
    statement.bind_uint64(3, generation);
    if (!statement.step_row()) return std::nullopt;
    return parse_generation_initial_publication_row(
        statement.get(), 0, 1, 2, owner_scope, lineage_id, generation);
}

GraphMigrationCapsule parse_graph_migration_capsule_row(
    sqlite3_stmt* stmt, int id_col, int bytes_col, std::string_view owner_scope,
    std::string_view source_run_id, std::string_view source_lineage_head_id) {
    auto capsule = GraphMigrationCapsule::parse(column_blob(stmt, bytes_col));
    if (capsule.owner_scope() != owner_scope || capsule.source_run_id() != source_run_id ||
        capsule.source_lineage_head_id() != source_lineage_head_id ||
        capsule.id() != column_text(stmt, id_col)) {
        throw std::invalid_argument("Stored graph migration capsule binding is corrupt");
    }
    return capsule;
}

std::optional<GraphMigrationCapsule> load_graph_migration_capsule_record(
    sqlite3* db, std::string_view owner_scope, std::string_view source_run_id,
    std::string_view source_lineage_head_id) {
    Statement statement(
        db, "SELECT capsule_id, capsule_bytes FROM main.program_graph_migration_capsules_v1 "
            "WHERE owner_scope = ?1 AND source_run_id = ?2 AND source_lineage_head_id = ?3");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, source_run_id);
    statement.bind_text(3, source_lineage_head_id);
    if (!statement.step_row()) return std::nullopt;
    return parse_graph_migration_capsule_row(
        statement.get(), 0, 1, owner_scope, source_run_id, source_lineage_head_id);
}

ProgramExecutionLease parse_execution_lease(std::string_view owner_scope, std::string_view run_id,
                                            std::string_view lease_id, std::string_view lease_bytes) {
    auto lease = ProgramExecutionLease::parse(lease_bytes);
    if (lease.owner_scope() != owner_scope || lease.run_id() != run_id || lease.id() != lease_id) {
        throw std::invalid_argument("Stored Program execution lease binding is corrupt");
    }
    return lease;
}

std::optional<ProgramExecutionLease> load_execution_lease_record(
    sqlite3* db, std::string_view owner_scope, std::string_view run_id) {
    Statement statement(
        db, "SELECT lease_id, lease_bytes FROM main.program_execution_leases_v1 "
            "WHERE owner_scope = ?1 AND run_id = ?2");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    if (!statement.step_row()) return std::nullopt;
    return parse_execution_lease(owner_scope, run_id, column_text(statement.get(), 0),
                                 column_blob(statement.get(), 1));
}

// What a publication reads first, in one statement: the run's head and its execution lease, the lineage the run is
// recorded in and that lineage's head, and the relation head of the run's logical id. Each is absent when its row is.
struct PublicationRead {
    std::optional<StoredHead>               head;
    std::optional<ProgramExecutionLease>    lease;
    std::optional<std::string>              lineage_id;
    /// The stored bytes of the lineage head and of the relation head: SqliteReads parses them when the validator reads
    /// them, as the separate reads did.
    std::optional<std::string>              lineage_head_bytes;
    std::optional<std::string>              relation_head_bytes;
};

PublicationRead load_publication_read(sqlite3* db, std::string_view owner_scope, std::string_view run_id,
                                      std::string_view logical_run_id, detail::RunRecordCache* cache) {
    Statement statement(
        db, "SELECT h.run_record_bytes, h.journal_record_bytes, h.migration_plan_bytes, "
            "h.last_publication_bytes, l.lease_id, l.lease_bytes, r.lineage_id, lh.head_bytes, rh.head_bytes "
            "FROM (SELECT ?1 AS owner_scope, ?2 AS run_id, ?3 AS logical_run_id) q "
            "LEFT JOIN main.program_transition_run_heads_v2 h "
            "ON h.owner_scope = q.owner_scope AND h.run_id = q.run_id "
            "LEFT JOIN main.program_execution_leases_v1 l "
            "ON l.owner_scope = h.owner_scope AND l.run_id = h.run_id "
            "LEFT JOIN main.program_run_lineage_runs_v1 r "
            "ON r.owner_scope = q.owner_scope AND r.run_id = q.run_id "
            "LEFT JOIN main.program_run_lineage_heads_v1 lh "
            "ON lh.owner_scope = r.owner_scope AND lh.lineage_id = r.lineage_id "
            "LEFT JOIN main.program_child_relation_heads_v1 rh "
            "ON rh.owner_scope = q.owner_scope AND rh.parent_run_id = q.logical_run_id");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    statement.bind_text(3, logical_run_id);
    if (!statement.step_row()) throw std::runtime_error("SQLite publication read returned no row");
    PublicationRead read;
    auto*           stmt = statement.get();
    if (sqlite3_column_type(stmt, 0) == SQLITE_NULL) {
        if (cache) cache->erase(owner_scope, run_id);
    } else {
        const auto migration_plan_bytes = column_optional_blob(stmt, 2);
        read.head = StoredHead{parse_run_record(cache, owner_scope, run_id, column_blob(stmt, 0)),
                               ProgramJournalRecord::parse(column_blob(stmt, 1)),
                               migration_plan_bytes
                                   ? std::optional<MigrationPlan>(MigrationPlan::parse(*migration_plan_bytes))
                                   : std::nullopt,
                               column_blob(stmt, 3)};
        if (sqlite3_column_type(stmt, 4) != SQLITE_NULL)
            read.lease = parse_execution_lease(owner_scope, run_id, column_text(stmt, 4), column_blob(stmt, 5));
    }
    if (sqlite3_column_type(stmt, 6) != SQLITE_NULL) {
        read.lineage_id = column_text(stmt, 6);
        if (sqlite3_column_type(stmt, 7) != SQLITE_NULL) read.lineage_head_bytes = column_blob(stmt, 7);
    }
    if (sqlite3_column_type(stmt, 8) != SQLITE_NULL) read.relation_head_bytes = column_blob(stmt, 8);
    return read;
}

ProgramJavaScriptCommandJournalEntry parse_javascript_command_row(
    sqlite3_stmt* stmt, int seq_col, int coord_col, int bytes_col) {
    const auto sequence = sqlite3_column_int64(stmt, seq_col);
    auto entry = ProgramJavaScriptCommandJournalEntry::parse(column_blob(stmt, bytes_col));
    if (sequence <= 0 || entry.sequence() != static_cast<std::uint64_t>(sequence) ||
        column_text(stmt, coord_col) != entry.coordinate_id()) {
        throw std::invalid_argument("Stored JavaScript command journal coordinate column mismatch");
    }
    return entry;
}

std::optional<ProgramJavaScriptCommandJournalEntry> load_latest_javascript_command(
    sqlite3* db, std::string_view owner_scope, std::string_view run_id) {
    Statement statement(
        db, "SELECT sequence, coordinate_id, canonical_bytes FROM "
            "main.program_transition_javascript_command_log_v2 "
            "WHERE owner_scope = ?1 AND run_id = ?2 ORDER BY sequence DESC LIMIT 1");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    if (!statement.step_row()) return std::nullopt;
    return parse_javascript_command_row(statement.get(), 0, 1, 2);
}

std::vector<ProgramJavaScriptCommandJournalEntry> load_all_javascript_commands(
    sqlite3* db, std::string_view owner_scope, std::string_view run_id,
    detail::RunRecordCache* cache = nullptr) {
    Statement statement(
        db, "SELECT sequence, coordinate_id, canonical_bytes FROM "
            "main.program_transition_javascript_command_log_v2 "
            "WHERE owner_scope = ?1 AND run_id = ?2 ORDER BY sequence ASC");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    std::vector<ProgramJavaScriptCommandJournalEntry> commands;
    while (statement.step_row()) {
        commands.push_back(parse_javascript_command_row(statement.get(), 0, 1, 2));
    }
    if (!commands.empty()) {
        const auto run = load_head_run_record(db, owner_scope, run_id, cache);
        if (!run || !detail::transition::valid_command_history_append(*run, {}, commands)) {
            throw std::invalid_argument("Stored JavaScript command journal history is corrupt");
        }
    }
    return commands;
}

std::string context_publication_bytes(const ProgramContextPublication& context) {
    json artifacts = json::array();
    for (const auto& artifact : context.artifacts) {
        artifacts.push_back(detail::parse_json_strict(artifact.serialize_canonical()));
    }
    return detail::canonical_json_bytes(
        json{{"epoch", detail::parse_json_strict(context.epoch.serialize_canonical())},
             {"artifacts", std::move(artifacts)},
             {"assembly_receipt",
              detail::parse_json_strict(context.assembly_receipt.serialize_canonical())}});
}

ProgramContextPublication parse_context_publication_bytes(std::string_view bytes,
                                                           const ProgramRunRecord& run) {
    const auto encoded = detail::parse_json_strict(bytes);
    if (!encoded.is_object()) {
        throw std::invalid_argument("Stored Program context publication must be an object");
    }
    detail::reject_unknown_fields(encoded, "Stored Program context publication",
                                  {"epoch", "artifacts", "assembly_receipt"});
    if (!encoded.contains("epoch") || !encoded.contains("artifacts") ||
        !encoded.contains("assembly_receipt") || !encoded.at("artifacts").is_array()) {
        throw std::invalid_argument("Stored Program context publication is incomplete");
    }
    auto epoch = ContextEpoch::parse(detail::canonical_json_bytes(encoded.at("epoch")));
    std::vector<ContextArtifact> artifacts;
    artifacts.reserve(encoded.at("artifacts").size());
    for (const auto& artifact : encoded.at("artifacts")) {
        artifacts.push_back(ContextArtifact::parse(detail::canonical_json_bytes(artifact)));
    }
    auto receipt = ContextAssemblyReceipt::parse(
        detail::canonical_json_bytes(encoded.at("assembly_receipt")), epoch, artifacts);
    ProgramContextPublication context{std::move(epoch), std::move(artifacts), std::move(receipt)};
    validate_program_context_publication(context, run);
    return context;
}

std::vector<ProgramContextPublication> load_context_publication_log(
    sqlite3* db, std::string_view owner_scope, std::string_view run_id, const ProgramRunRecord& run,
    std::uint64_t after_sequence = 0) {
    Statement statement(
        db, "SELECT sequence, canonical_bytes FROM main.program_transition_context_log_v1 "
            "WHERE owner_scope = ?1 AND run_id = ?2 AND sequence > ?3 ORDER BY sequence ASC");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    statement.bind_uint64(3, after_sequence);
    std::vector<ProgramContextPublication> result;
    while (statement.step_row()) {
        const auto stored_sequence = sqlite3_column_int64(statement.get(), 0);
        if (stored_sequence <= 0) {
            throw std::invalid_argument("Stored Program context sequence is corrupt");
        }
        auto context = parse_context_publication_bytes(column_blob(statement.get(), 1), run);
        if (context.epoch.sequence() != static_cast<std::uint64_t>(stored_sequence)) {
            throw std::invalid_argument("Stored Program context sequence column mismatch");
        }
        result.push_back(std::move(context));
    }
    return result;
}

detail::transition::TransitionReads::LatestContextPublication load_latest_context_publication_log(
    sqlite3* db, std::string_view owner_scope, std::string_view run_id, const ProgramRunRecord& run) {
    Statement statement(
        db, "SELECT "
            "(SELECT sequence FROM main.program_transition_context_log_v1 "
            " WHERE owner_scope = ?1 AND run_id = ?2 ORDER BY sequence ASC LIMIT 1), "
            "sequence, canonical_bytes "
            "FROM main.program_transition_context_log_v1 "
            "WHERE owner_scope = ?1 AND run_id = ?2 ORDER BY sequence DESC LIMIT 1");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    if (!statement.step_row()) return {true, std::nullopt};
    const auto min_seq         = sqlite3_column_int64(statement.get(), 0);
    const auto stored_sequence = sqlite3_column_int64(statement.get(), 1);
    if (min_seq <= 0 || stored_sequence <= 0) {
        throw std::invalid_argument("Stored Program context sequence is corrupt");
    }
    if (min_seq != 1) {
        return {false, std::nullopt};
    }
    auto context = parse_context_publication_bytes(column_blob(statement.get(), 2), run);
    if (context.epoch.sequence() != static_cast<std::uint64_t>(stored_sequence)) {
        throw std::invalid_argument("Stored Program context sequence column mismatch");
    }
    if ((stored_sequence == 1 && context.epoch.predecessor_id().has_value()) ||
        (stored_sequence > 1 && !context.epoch.predecessor_id().has_value())) {
        return {false, std::nullopt};
    }
    return {true, std::move(context)};
}

std::vector<ProgramContextPublication> load_context_publication_history(
    sqlite3* db, std::string_view owner_scope, std::string_view run_id,
    std::uint64_t after_sequence = 0, detail::RunRecordCache* cache = nullptr) {
    const auto run = load_head_run_record(db, owner_scope, run_id, cache);
    if (!run) return {};
    return load_context_publication_log(db, owner_scope, run_id, *run, after_sequence);
}

std::vector<HookOutboxEntry> load_hook_outbox_heads(sqlite3* db, std::string_view owner_scope,
                                                      std::string_view run_id,
                                                      const ProgramRunRecord& run) {
    Statement statement(db, "SELECT invocation_id, canonical_bytes FROM "
                          "main.program_transition_hook_outbox_log_v1 WHERE owner_scope=?1 AND run_id=?2 "
                          "ORDER BY sequence ASC");
    statement.bind_text(1, owner_scope); statement.bind_text(2, run_id);
    detail::transition::HookHeadFold heads;
    while (statement.step_row()) {
        auto entry = HookOutboxEntry::parse(column_blob(statement.get(), 1));
        if (column_text(statement.get(), 0) != entry.data().invocation.id())
            throw std::invalid_argument("Stored Program hook invocation binding is corrupt");
        if (!heads.append_checked(entry, run))
            throw std::invalid_argument("Stored Program hook outbox transition is corrupt");
    }
    return std::move(heads).heads();
}

std::optional<HookOutboxEntry> load_hook_outbox_head_for_invocation(
    sqlite3* db, std::string_view owner_scope, std::string_view run_id,
    std::string_view invocation_id, const ProgramRunRecord& run) {
    Statement statement(
        db, "SELECT invocation_id, canonical_bytes FROM main.program_transition_hook_outbox_log_v1 "
            "WHERE owner_scope = ?1 AND run_id = ?2 AND invocation_id = ?3 ORDER BY sequence ASC");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    statement.bind_text(3, invocation_id);
    detail::transition::HookHeadFold heads;
    while (statement.step_row()) {
        auto entry = HookOutboxEntry::parse(column_blob(statement.get(), 1));
        if (column_text(statement.get(), 0) != entry.data().invocation.id() ||
            entry.data().invocation.id() != invocation_id) {
            throw std::invalid_argument("Stored Program hook invocation binding is corrupt");
        }
        if (!heads.append_checked(entry, run)) {
            throw std::invalid_argument("Stored Program hook outbox transition is corrupt");
        }
    }
    auto folded = std::move(heads).heads();
    if (folded.empty()) return std::nullopt;
    return std::move(folded.front());
}

void append_synthesis_row(std::vector<ProgramChildSynthesisRecord>& heads,
                          sqlite3_stmt*                           stmt,
                          int                                     col_offset,
                          std::string_view                        owner_scope,
                          std::string_view                        run_id) {
    auto entry = ProgramChildSynthesisRecord::parse(column_blob(stmt, col_offset + 2));
    if (entry.data().proposal.id() != column_text(stmt, col_offset) ||
        entry.id() != column_text(stmt, col_offset + 1))
        throw std::invalid_argument("Stored child synthesis key is corrupt");
    if (entry.data().proposal.data().owner_scope != owner_scope ||
        entry.data().parent.run.run_id() != run_id ||
        !is_valid_program_child_synthesis_append(heads, entry))
        throw std::invalid_argument("Stored child synthesis history is corrupt");
    auto found = std::find_if(heads.begin(), heads.end(), [&](const auto& head) {
        return head.data().proposal.id() == entry.data().proposal.id();
    });
    if (found == heads.end())
        heads.push_back(std::move(entry));
    else
        *found = std::move(entry);
}

std::vector<ProgramChildSynthesisRecord> synthesis_heads_of_rows(Statement&        rows,
                                                                 std::string_view owner_scope,
                                                                 std::string_view run_id) {
    std::vector<ProgramChildSynthesisRecord> heads;
    while (rows.step_row()) {
        if (sqlite3_column_type(rows.get(), 0) == SQLITE_NULL) continue;  // the run has a head and no synthesis rows
        append_synthesis_row(heads, rows.get(), 0, owner_scope, run_id);
    }
    return heads;
}

std::vector<ProgramChildSynthesisRecord> load_synthesis_heads(sqlite3*         db,
                                                              std::string_view owner_scope,
                                                              std::string_view run_id) {
    Statement rows(
        db,
        "SELECT proposal_id, head_id, canonical_bytes FROM main.program_transition_synthesis_log_v1 "
        "WHERE owner_scope=?1 AND run_id=?2 ORDER BY sequence ASC");
    rows.bind_text(1, owner_scope);
    rows.bind_text(2, run_id);
    return synthesis_heads_of_rows(rows, owner_scope, run_id);
}

// The synthesis records of a stored run, or none when the run has no head: one statement reads both.
std::vector<ProgramChildSynthesisRecord> load_synthesis_heads_of_stored_run(sqlite3*         db,
                                                                            std::string_view owner_scope,
                                                                            std::string_view run_id) {
    Statement rows(
        db,
        "SELECT l.proposal_id, l.head_id, l.canonical_bytes FROM main.program_transition_run_heads_v2 h "
        "LEFT JOIN main.program_transition_synthesis_log_v1 l "
        "ON l.owner_scope = h.owner_scope AND l.run_id = h.run_id "
        "WHERE h.owner_scope = ?1 AND h.run_id = ?2 ORDER BY l.sequence ASC");
    rows.bind_text(1, owner_scope);
    rows.bind_text(2, run_id);
    return synthesis_heads_of_rows(rows, owner_scope, run_id);
}

ProgramChildRelationHead parse_relation_head(std::string_view bytes, std::string_view owner_scope,
                                               std::string_view parent_run_id) {
    auto head = ProgramChildRelationHead::parse(bytes);
    if (head.data().owner_scope != owner_scope || head.data().parent_run_id != parent_run_id)
        throw std::invalid_argument("Stored Program child relation head binding is corrupt");
    return head;
}

// The stored state as the transition validator reads it, inside the caller's transaction.
std::optional<ProgramChildRelationHead> load_relation_head_record(sqlite3*         db,
                                                                   std::string_view owner_scope,
                                                                   std::string_view parent_run_id) {
    Statement statement(
        db, "SELECT head_bytes FROM main.program_child_relation_heads_v1 "
            "WHERE owner_scope = ?1 AND parent_run_id = ?2");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, parent_run_id);
    if (!statement.step_row()) return std::nullopt;
    return parse_relation_head(column_blob(statement.get(), 0), owner_scope, parent_run_id);
}

ProgramChildRelation parse_relation_row(std::string_view owner_scope, std::string_view parent_run_id,
                                        std::string_view bytes) {
    auto row = ProgramChildRelation::parse(bytes);
    if (row.owner_scope() != owner_scope || row.parent_run_id() != parent_run_id)
        throw std::invalid_argument("Stored Program child relation binding is corrupt");
    return row;
}

std::optional<ProgramChildRelation> load_relation_row_record(sqlite3*         db,
                                                             std::string_view owner_scope,
                                                             std::string_view parent_run_id,
                                                             std::string_view child_run_id) {
    Statement statement(
        db, "SELECT row_bytes FROM main.program_child_relations_v1 "
            "WHERE owner_scope = ?1 AND parent_run_id = ?2 AND child_run_id = ?3");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, parent_run_id);
    statement.bind_text(3, child_run_id);
    if (!statement.step_row()) return std::nullopt;
    auto row = parse_relation_row(owner_scope, parent_run_id, column_blob(statement.get(), 0));
    if (row.child_run_id() != child_run_id)
        throw std::invalid_argument("Stored Program child relation binding is corrupt");
    return row;
}

std::vector<ProgramChildRelation> load_relation_rows(sqlite3*         db,
                                                     std::string_view owner_scope,
                                                     std::string_view parent_run_id,
                                                     bool             open_only) {
    Statement statement(
        db, open_only ? "SELECT row_bytes FROM main.program_child_relations_v1 "
                        "WHERE owner_scope = ?1 AND parent_run_id = ?2 AND open = 1 ORDER BY ordinal"
                      : "SELECT row_bytes FROM main.program_child_relations_v1 "
                        "WHERE owner_scope = ?1 AND parent_run_id = ?2 ORDER BY ordinal");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, parent_run_id);
    std::vector<ProgramChildRelation> rows;
    while (statement.step_row())
        rows.push_back(parse_relation_row(owner_scope, parent_run_id, column_blob(statement.get(), 0)));
    return rows;
}

class SqliteReads final : public detail::transition::TransitionReads {
public:
    SqliteReads(sqlite3* db, std::string_view owner_scope, detail::RunRecordCache* cache,
                detail::GenerationCache* generations = nullptr)
        : db_(db), owner_scope_(owner_scope), cache_(cache), generations_(generations) {}

    /// The transaction has read the head of `run_id`; `run` is its record, or null when the run has no head. A
    /// read of that run's head inside the same transaction answers from it.
    void know_head(std::string_view run_id, const ProgramRunRecord* run) {
        known_run_id_ = std::string(run_id);
        known_run_    = run;
        has_known_    = true;
    }

    /// What the publication's first read found (load_publication_read): the run's head, the lineage the run is recorded
    /// in with that lineage's head, and the relation head of the run's logical id. A later read of any of them in this
    /// transaction answers from it; anything else is read when asked.
    void seed(std::string_view run_id, std::string_view logical_run_id, PublicationRead& read) {
        heads_.insert_or_assign(std::string(run_id), std::move(read.head));
        seeded_run_id_ = std::string(run_id);
        seeded_run_lineage_ = read.lineage_id;
        if (read.lineage_id) {
            seeded_lineage_bytes_ = std::move(read.lineage_head_bytes);
            lineage_memo_         = LineageMemo{*read.lineage_id, std::nullopt};
            lineage_unparsed_     = true;
        }
        seeded_relation_id_    = std::string(logical_run_id);
        seeded_relation_bytes_ = std::move(read.relation_head_bytes);
    }
    const std::optional<StoredHead>& head_of(std::string_view run_id) const { return heads_.at(std::string(run_id)); }

    std::optional<GraphMigrationCapsule> graph_migration_capsule(
        std::string_view run_id, std::string_view lineage_head_id) override {
        return load_graph_migration_capsule_record(db_, owner_scope_, run_id, lineage_head_id);
    }
    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
        Statement statement(
            db_, "SELECT 1 FROM main.program_transition_effect_log_v2 "
                 "WHERE owner_scope = ?1 AND run_id = ?2 AND effect_id = ?3 LIMIT 1");
        statement.bind_text(1, owner_scope_);
        statement.bind_text(2, run_id);
        statement.bind_text(3, effect_id);
        return statement.step_row();
    }
    Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(
        std::string_view run_id) override {
        return Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(
            load_all_javascript_commands(db_, owner_scope_, run_id, cache_));
    }
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(
        std::string_view run_id) override {
        return load_latest_javascript_command(db_, owner_scope_, run_id);
    }
    std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock) override {
        const auto& head = stored_head(run_id);
        if (!head) return std::nullopt;
        return head->run_record;
    }
    std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock) override {
        // The head the run's lineage lookup already read in this transaction.
        if (lineage_memo_ && lineage_memo_->id == lineage_id) {
            if (lineage_unparsed_) {
                if (seeded_lineage_bytes_)
                    lineage_memo_->head = parse_lineage_head(*seeded_lineage_bytes_, owner_scope_, lineage_id);
                lineage_unparsed_ = false;
            }
            return lineage_memo_->head;
        }
        return load_current_lineage_head(db_, owner_scope_, lineage_id);
    }
    std::optional<ProgramRunGeneration> generation(std::string_view lineage_id,
                                                   std::uint64_t    ordinal) override {
        return load_generation_record(db_, owner_scope_, lineage_id, ordinal, generations_);
    }
    std::optional<std::string> run_lineage_id(std::string_view run_id) override {
        if (seeded_run_id_ && *seeded_run_id_ == run_id) return seeded_run_lineage_;
        // The lineage id and its head come from one statement: the validator reads the head of the lineage a
        // run is recorded in right after it learns the id.
        auto read = load_run_lineage_and_head(db_, owner_scope_, run_id);
        lineage_memo_.reset();
        lineage_unparsed_ = false;
        if (read.id) lineage_memo_ = LineageMemo{*read.id, std::move(read.head)};
        return read.id;
    }
    Borrowed<std::vector<ProgramContextPublication>> context_history(
        std::string_view run_id) override {
        if (has_known_ && known_run_id_ == run_id) {
            if (!known_run_)
                return Borrowed<std::vector<ProgramContextPublication>>(
                    std::vector<ProgramContextPublication>{});
            return Borrowed<std::vector<ProgramContextPublication>>(
                load_context_publication_log(db_, owner_scope_, run_id, *known_run_));
        }
        return Borrowed<std::vector<ProgramContextPublication>>(
            load_context_publication_history(db_, owner_scope_, run_id, 0, cache_));
    }
    LatestContextPublication latest_context_publication(
        std::string_view run_id) override {
        if (has_known_ && known_run_id_ == run_id) {
            if (!known_run_) return {true, std::nullopt};
            return load_latest_context_publication_log(db_, owner_scope_, run_id, *known_run_);
        }
        const auto run = load_head_run_record(db_, owner_scope_, run_id, cache_);
        if (!run) return {true, std::nullopt};
        return load_latest_context_publication_log(db_, owner_scope_, run_id, *run);
    }
    bool context_history_is_intact(const std::vector<ProgramContextPublication>& history) override {
        return detail::transition::context_chain_is_intact(history);
    }
    Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(
        std::string_view run_id) override {
        return Borrowed<std::vector<ProgramChildSynthesisRecord>>(
            load_synthesis_heads(db_, owner_scope_, run_id));
    }
    Borrowed<std::vector<HookOutboxEntry>> hook_heads(std::string_view       run_id,
                                                      const ProgramRunRecord& run) override {
        return Borrowed<std::vector<HookOutboxEntry>>(
            load_hook_outbox_heads(db_, owner_scope_, run_id, run));
    }
    std::optional<HookOutboxEntry> hook_head_for_invocation(
        std::string_view run_id, std::string_view invocation_id,
        const ProgramRunRecord& run) override {
        return load_hook_outbox_head_for_invocation(db_, owner_scope_, run_id, invocation_id, run);
    }
    std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock) override {
        const auto& head = stored_head(run_id);
        if (!head) return std::nullopt;
        return head->journal_record;
    }
    std::optional<ProgramChildRelationHead> relation_head(std::string_view parent_run_id,
                                                          Lock) override {
        // Nothing is written while the transaction validates.
        if (seeded_relation_id_ && *seeded_relation_id_ == parent_run_id) {
            std::optional<ProgramChildRelationHead> head;
            if (seeded_relation_bytes_) {
                head = ProgramChildRelationHead::parse(*seeded_relation_bytes_);
                if (head->data().owner_scope != owner_scope_ || head->data().parent_run_id != parent_run_id)
                    throw std::invalid_argument("Stored Program child relation head binding is corrupt");
            }
            relation_heads_.insert_or_assign(std::string(parent_run_id), std::move(head));
            seeded_relation_id_.reset();
        }
        if (const auto found = relation_heads_.find(parent_run_id); found != relation_heads_.end())
            return found->second;
        auto head = load_relation_head_record(db_, owner_scope_, parent_run_id);
        relation_heads_.insert_or_assign(std::string(parent_run_id), head);
        return head;
    }
    std::optional<ProgramChildRelation> relation_row(std::string_view parent_run_id,
                                                      std::string_view child_run_id, Lock) override {
        return load_relation_row_record(db_, owner_scope_, parent_run_id, child_run_id);
    }

private:
    struct LineageMemo {
        std::string                      id;
        std::optional<ProgramRunLineage> head;
    };
    // What the transaction has read of a run's head: the validator reads the same row for several of its checks.
    const std::optional<StoredHead>& stored_head(std::string_view run_id) {
        auto found = heads_.find(run_id);
        if (found == heads_.end())
            found = heads_.emplace(std::string(run_id), load_head(db_, owner_scope_, run_id, cache_)).first;
        return found->second;
    }

    sqlite3*                   db_;
    std::string_view           owner_scope_;
    detail::RunRecordCache*    cache_;
    detail::GenerationCache*   generations_;
    std::optional<LineageMemo> lineage_memo_;
    std::optional<std::string> seeded_lineage_bytes_;  // the lineage head of the association, parsed when asked
    bool                       lineage_unparsed_ = false;
    std::optional<std::string> seeded_relation_id_;    // the relation head the first read answered, parsed when asked
    std::optional<std::string> seeded_relation_bytes_;
    std::optional<std::string> seeded_run_id_;  // the run whose lineage association the first read answered
    std::optional<std::string> seeded_run_lineage_;
    std::map<std::string, std::optional<StoredHead>, std::less<>>                 heads_;
    std::map<std::string, std::optional<ProgramChildRelationHead>, std::less<>> relation_heads_;
    std::string                known_run_id_;
    const ProgramRunRecord*    known_run_ = nullptr;
    bool                       has_known_ = false;
};


void create_v2_schema(sqlite3* db) {
    exec(db, "CREATE TABLE IF NOT EXISTS program_transition_run_heads_v2 ("
             "owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, "
             "run_record_bytes BLOB NOT NULL, journal_record_bytes BLOB NOT NULL, "
             "migration_plan_bytes BLOB, last_publication_bytes BLOB NOT NULL, "
             "PRIMARY KEY(owner_scope, run_id))");
    exec(db, "CREATE TABLE IF NOT EXISTS program_transition_event_log_v2 ("
             "owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, sequence INTEGER NOT NULL, "
             "canonical_bytes BLOB NOT NULL, PRIMARY KEY(owner_scope, run_id, sequence), "
             "FOREIGN KEY(owner_scope, run_id) REFERENCES "
             "program_transition_run_heads_v2(owner_scope, run_id) ON DELETE CASCADE)");
    exec(db, "CREATE TABLE IF NOT EXISTS program_transition_effect_log_v2 ("
             "owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, sequence INTEGER NOT NULL, "
             "effect_id TEXT NOT NULL, canonical_bytes BLOB NOT NULL, "
             "PRIMARY KEY(owner_scope, run_id, sequence), UNIQUE(owner_scope, run_id, effect_id), "
             "FOREIGN KEY(owner_scope, run_id) REFERENCES "
             "program_transition_run_heads_v2(owner_scope, run_id) ON DELETE CASCADE)");
    exec(db, "CREATE TABLE IF NOT EXISTS program_transition_javascript_command_log_v2 ("
             "owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, sequence INTEGER NOT NULL, "
             "coordinate_id TEXT NOT NULL, canonical_bytes BLOB NOT NULL, "
             "PRIMARY KEY(owner_scope, run_id, sequence), "
              "FOREIGN KEY(owner_scope, run_id) REFERENCES "
               "program_transition_run_heads_v2(owner_scope, run_id) ON DELETE CASCADE)");
    exec(db, "CREATE TABLE IF NOT EXISTS program_transition_context_log_v1 ("
              "owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, sequence INTEGER NOT NULL, "
              "canonical_bytes BLOB NOT NULL, PRIMARY KEY(owner_scope, run_id, sequence), "
              "FOREIGN KEY(owner_scope, run_id) REFERENCES "
              "program_transition_run_heads_v2(owner_scope, run_id) ON DELETE CASCADE)");
    exec(db,
         "CREATE TABLE IF NOT EXISTS program_transition_synthesis_log_v1 ("
         "sequence INTEGER PRIMARY KEY AUTOINCREMENT, owner_scope TEXT NOT NULL, run_id TEXT NOT "
         "NULL, "
         "proposal_id TEXT NOT NULL, head_id TEXT NOT NULL, canonical_bytes BLOB NOT NULL, "
         "UNIQUE(owner_scope, run_id, head_id), FOREIGN KEY(owner_scope, run_id) "
         "REFERENCES program_transition_run_heads_v2(owner_scope, run_id) ON DELETE CASCADE)");
    exec(db,
         "CREATE INDEX IF NOT EXISTS program_transition_synthesis_run_v1 ON "
         "program_transition_synthesis_log_v1(owner_scope, run_id, sequence)");
    exec(db, "CREATE TABLE IF NOT EXISTS program_transition_hook_outbox_log_v1 ("
             "sequence INTEGER PRIMARY KEY AUTOINCREMENT, owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, "
             "invocation_id TEXT NOT NULL, head_id TEXT NOT NULL, canonical_bytes BLOB NOT NULL, "
             "FOREIGN KEY(owner_scope, run_id) REFERENCES program_transition_run_heads_v2(owner_scope, run_id) ON DELETE CASCADE)");
    exec(db, "CREATE INDEX IF NOT EXISTS program_transition_hook_outbox_log_run_v1 "
             "ON program_transition_hook_outbox_log_v1(owner_scope, run_id, sequence)");
    exec(db, "CREATE TABLE IF NOT EXISTS program_run_lineage_heads_v1 ("
             "owner_scope TEXT NOT NULL, lineage_id TEXT NOT NULL, head_bytes BLOB NOT NULL, "
             "PRIMARY KEY(owner_scope, lineage_id))");
    exec(db, "CREATE TABLE IF NOT EXISTS program_run_generations_v1 ("
             "owner_scope TEXT NOT NULL, lineage_id TEXT NOT NULL, generation INTEGER NOT NULL, "
             "generation_id TEXT NOT NULL, canonical_bytes BLOB NOT NULL, "
             "PRIMARY KEY(owner_scope, lineage_id, generation), "
             "UNIQUE(owner_scope, lineage_id, generation_id), "
             "FOREIGN KEY(owner_scope, lineage_id) REFERENCES "
             "program_run_lineage_heads_v1(owner_scope, lineage_id) ON DELETE CASCADE)");
    exec(db, "CREATE TABLE IF NOT EXISTS program_run_generation_publications_v1 ("
             "owner_scope TEXT NOT NULL, lineage_id TEXT NOT NULL, generation INTEGER NOT NULL, "
             "generation_id TEXT NOT NULL, canonical_bytes BLOB NOT NULL, "
             "PRIMARY KEY(owner_scope, lineage_id, generation), "
             "FOREIGN KEY(owner_scope, lineage_id, generation) REFERENCES "
             "program_run_generations_v1(owner_scope, lineage_id, generation) ON DELETE CASCADE)");
    exec(db, "CREATE TABLE IF NOT EXISTS program_run_lineage_history_v1 ("
             "owner_scope TEXT NOT NULL, lineage_id TEXT NOT NULL, head_id TEXT NOT NULL, "
             "canonical_bytes BLOB NOT NULL, PRIMARY KEY(owner_scope, lineage_id, head_id), "
             "FOREIGN KEY(owner_scope, lineage_id) REFERENCES "
             "program_run_lineage_heads_v1(owner_scope, lineage_id) ON DELETE CASCADE)");
    exec(db, "CREATE TABLE IF NOT EXISTS program_run_lineage_runs_v1 ("
             "owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, lineage_id TEXT NOT NULL, "
             "PRIMARY KEY(owner_scope, run_id), "
             "FOREIGN KEY(owner_scope, lineage_id) REFERENCES "
             "program_run_lineage_heads_v1(owner_scope, lineage_id) ON DELETE CASCADE)");
    exec(db, "CREATE TABLE IF NOT EXISTS program_graph_migration_capsules_v1 ("
             "owner_scope TEXT NOT NULL, source_run_id TEXT NOT NULL, "
             "source_lineage_head_id TEXT NOT NULL, capsule_id TEXT NOT NULL, "
             "capsule_bytes BLOB NOT NULL, "
             "PRIMARY KEY(owner_scope, source_run_id, source_lineage_head_id))");
    exec(db, "CREATE TABLE IF NOT EXISTS program_execution_leases_v1 ("
             "owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, lease_id TEXT NOT NULL, "
             "lease_bytes BLOB NOT NULL, PRIMARY KEY(owner_scope, run_id))");
    // Child relations (#661): one head per parent and one row per child, keyed by the parent's logical run id.
    exec(db, "CREATE TABLE IF NOT EXISTS program_child_relation_heads_v1 ("
             "owner_scope TEXT NOT NULL, parent_run_id TEXT NOT NULL, head_bytes BLOB NOT NULL, "
             "PRIMARY KEY(owner_scope, parent_run_id))");
    exec(db, "CREATE TABLE IF NOT EXISTS program_child_relations_v1 ("
             "owner_scope TEXT NOT NULL, parent_run_id TEXT NOT NULL, child_run_id TEXT NOT NULL, "
             "ordinal INTEGER NOT NULL, open INTEGER NOT NULL, row_bytes BLOB NOT NULL, "
             "PRIMARY KEY(owner_scope, parent_run_id, child_run_id), "
             "UNIQUE(owner_scope, parent_run_id, ordinal), "
             "FOREIGN KEY(owner_scope, parent_run_id) REFERENCES "
             "program_child_relation_heads_v1(owner_scope, parent_run_id) ON DELETE CASCADE)");
    exec(db, "CREATE INDEX IF NOT EXISTS program_child_relations_open_v1 ON "
             "program_child_relations_v1(owner_scope, parent_run_id, open, ordinal)");
}

void write_relation_head(sqlite3* db, const ProgramChildRelationHead& head) {
    Statement statement(
        db, "INSERT INTO main.program_child_relation_heads_v1(owner_scope, parent_run_id, head_bytes) "
            "VALUES(?1, ?2, ?3) ON CONFLICT(owner_scope, parent_run_id) DO UPDATE SET "
            "head_bytes = excluded.head_bytes");
    statement.bind_text(1, head.data().owner_scope);
    statement.bind_text(2, head.data().parent_run_id);
    statement.bind_blob(3, detail::ChildRelationHeadAccess::canonical_bytes(head));
    statement.step_done();
}

void write_relation_row(sqlite3* db, const ProgramChildRelation& row) {
    Statement statement(
        db, "INSERT INTO main.program_child_relations_v1"
            "(owner_scope, parent_run_id, child_run_id, ordinal, open, row_bytes) "
            "VALUES(?1, ?2, ?3, ?4, ?5, ?6) ON CONFLICT(owner_scope, parent_run_id, child_run_id) "
            "DO UPDATE SET open = excluded.open, row_bytes = excluded.row_bytes");
    statement.bind_text(1, row.owner_scope());
    statement.bind_text(2, row.parent_run_id());
    statement.bind_text(3, row.child_run_id());
    statement.bind_uint64(4, row.ordinal());
    statement.bind_uint64(5, row.is_open() ? 1 : 0);
    statement.bind_blob(6, detail::ChildRelationAccess::canonical_bytes(row));
    statement.step_done();
}

// The writes a relation plan names, in the transaction that validated it: the head first, which the rows reference.
void apply_relation_writes(sqlite3*                                        db,
                           const std::optional<ProgramChildRelation>&       row,
                           const std::optional<ProgramChildRelationHead>&   head,
                           const std::optional<ProgramChildRelationHead>&   closed_head) {
    if (row && head) {
        write_relation_head(db, *head);
        write_relation_row(db, *row);
    }
    if (closed_head) write_relation_head(db, *closed_head);
}

void insert_lineage_head(sqlite3* db, const ProgramRunLineage& lineage) {
    Statement statement(
        db, "INSERT INTO main.program_run_lineage_heads_v1"
            "(owner_scope, lineage_id, head_bytes) VALUES(?1, ?2, ?3)");
    statement.bind_text(1, lineage.owner_scope());
    statement.bind_text(2, lineage.lineage_id());
    statement.bind_blob(3, detail::RunLineageAccess::canonical_bytes(lineage));
    statement.step_done();
}

void update_lineage_head(sqlite3* db, const ProgramRunLineage& lineage) {
    Statement statement(
        db, "UPDATE main.program_run_lineage_heads_v1 SET head_bytes = ?1 "
            "WHERE owner_scope = ?2 AND lineage_id = ?3");
    statement.bind_blob(1, detail::RunLineageAccess::canonical_bytes(lineage));
    statement.bind_text(2, lineage.owner_scope());
    statement.bind_text(3, lineage.lineage_id());
    statement.step_done();
}

void insert_generation(sqlite3* db, const ProgramRunGeneration& generation) {
    Statement statement(
        db, "INSERT INTO main.program_run_generations_v1"
            "(owner_scope, lineage_id, generation, generation_id, canonical_bytes) "
            "VALUES(?1, ?2, ?3, ?4, ?5)");
    statement.bind_text(1, generation.owner_scope());
    statement.bind_text(2, generation.lineage_id());
    statement.bind_uint64(3, generation.generation());
    statement.bind_text(4, generation.id());
    statement.bind_blob(5, detail::RunGenerationAccess::canonical_bytes(generation));
    statement.step_done();
}

void insert_generation_initial_publication(
    sqlite3* db, const ProgramRunGeneration& generation, std::string_view publication_bytes) {
    Statement statement(
        db, "INSERT INTO main.program_run_generation_publications_v1"
            "(owner_scope, lineage_id, generation, generation_id, canonical_bytes) "
            "VALUES(?1, ?2, ?3, ?4, ?5)");
    statement.bind_text(1, generation.owner_scope());
    statement.bind_text(2, generation.lineage_id());
    statement.bind_uint64(3, generation.generation());
    statement.bind_text(4, generation.id());
    statement.bind_blob(5, publication_bytes);
    statement.step_done();
}

void insert_lineage_history(sqlite3* db, const ProgramRunLineage& lineage) {
    Statement statement(
        db, "INSERT INTO main.program_run_lineage_history_v1"
            "(owner_scope, lineage_id, head_id, canonical_bytes) VALUES(?1, ?2, ?3, ?4)");
    statement.bind_text(1, lineage.owner_scope());
    statement.bind_text(2, lineage.lineage_id());
    statement.bind_text(3, lineage.id());
    statement.bind_blob(4, detail::RunLineageAccess::canonical_bytes(lineage));
    statement.step_done();
}

void insert_run_lineage(sqlite3* db,
                        std::string_view owner_scope,
                        std::string_view run_id,
                        std::string_view lineage_id) {
    Statement statement(
        db, "INSERT INTO main.program_run_lineage_runs_v1"
            "(owner_scope, run_id, lineage_id) VALUES(?1, ?2, ?3)");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    statement.bind_text(3, lineage_id);
    statement.step_done();
}

void insert_graph_migration_capsule(sqlite3* db,
                                    const GraphMigrationCapsule& capsule) {
    Statement statement(
        db, "INSERT INTO main.program_graph_migration_capsules_v1"
            "(owner_scope, source_run_id, source_lineage_head_id, capsule_id, capsule_bytes) "
            "VALUES(?1, ?2, ?3, ?4, ?5)");
    statement.bind_text(1, capsule.owner_scope());
    statement.bind_text(2, capsule.source_run_id());
    statement.bind_text(3, capsule.source_lineage_head_id());
    statement.bind_text(4, capsule.id());
    statement.bind_blob(5, detail::GraphMigrationAccess::canonical_bytes(capsule));
    statement.step_done();
}

void insert_execution_lease(sqlite3* db, const ProgramExecutionLease& lease) {
    Statement statement(
        db, "INSERT INTO main.program_execution_leases_v1"
            "(owner_scope, run_id, lease_id, lease_bytes) VALUES(?1, ?2, ?3, ?4) "
            "ON CONFLICT(owner_scope, run_id) DO UPDATE SET "
            "lease_id = excluded.lease_id, lease_bytes = excluded.lease_bytes");
    statement.bind_text(1, lease.owner_scope());
    statement.bind_text(2, lease.run_id());
    statement.bind_text(3, lease.id());
    statement.bind_blob(4, lease.serialize_canonical());
    statement.step_done();
}

void delete_execution_lease(sqlite3* db, const ProgramExecutionLease& lease) {
    Statement statement(
        db, "DELETE FROM main.program_execution_leases_v1 "
            "WHERE owner_scope = ?1 AND run_id = ?2 AND lease_id = ?3");
    statement.bind_text(1, lease.owner_scope());
    statement.bind_text(2, lease.run_id());
    statement.bind_text(3, lease.id());
    statement.step_done();
    if (sqlite3_changes(db) != 1) {
        throw std::runtime_error("Program execution lease delete lost its compare-and-swap");
    }
}

void insert_head(sqlite3*                            db,
                 std::string_view                    owner_scope,
                 std::string_view                    run_id,
                 std::string_view                    run_record_bytes,
                 const ProgramJournalRecord&         journal_record,
                 const std::optional<MigrationPlan>& migration_plan,
                 std::string_view                    last_publication_bytes) {
    Statement statement(
        db, "INSERT INTO main.program_transition_run_heads_v2"
            "(owner_scope, run_id, run_record_bytes, journal_record_bytes, migration_plan_bytes, "
            "last_publication_bytes) VALUES(?1, ?2, ?3, ?4, ?5, ?6)");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    statement.bind_blob(3, run_record_bytes);
    statement.bind_blob(4, journal_record.serialize_canonical());
    if (migration_plan)
        statement.bind_blob(5, migration_plan->serialize_canonical());
    else
        statement.bind_null(5);
    statement.bind_blob(6, last_publication_bytes);
    statement.step_done();
}

void update_head(sqlite3*                            db,
                 std::string_view                    owner_scope,
                 std::string_view                    run_id,
                 std::string_view                    run_record_bytes,
                 const ProgramJournalRecord&         journal_record,
                 const std::optional<MigrationPlan>& migration_plan,
                 std::string_view                    last_publication_bytes) {
    Statement statement(
        db, "UPDATE main.program_transition_run_heads_v2 SET run_record_bytes = ?1, "
            "journal_record_bytes = ?2, migration_plan_bytes = ?3, last_publication_bytes = ?4 "
            "WHERE owner_scope = ?5 AND run_id = ?6");
    statement.bind_blob(1, run_record_bytes);
    statement.bind_blob(2, journal_record.serialize_canonical());
    if (migration_plan)
        statement.bind_blob(3, migration_plan->serialize_canonical());
    else
        statement.bind_null(3);
    statement.bind_blob(4, last_publication_bytes);
    statement.bind_text(5, owner_scope);
    statement.bind_text(6, run_id);
    statement.step_done();
}

void append_events(sqlite3* db, std::string_view owner_scope, std::string_view run_id,
                   const std::vector<ProgramEvent>& events) {
    if (events.empty()) return;
    Statement statement(
        db, "INSERT INTO main.program_transition_event_log_v2"
            "(owner_scope, run_id, sequence, canonical_bytes) VALUES(?1, ?2, ?3, ?4)");
    for (const auto& event : events) {
        statement.bind_text(1, owner_scope);
        statement.bind_text(2, run_id);
        statement.bind_uint64(3, event.sequence);
        statement.bind_blob(4, event.serialize_canonical());
        statement.step_done();
        statement.reset();
    }
}

void append_effects(sqlite3* db, std::string_view owner_scope, std::string_view run_id,
                    const std::vector<ProgramEffectOutboxEntry>& effects) {
    if (effects.empty()) return;
    Statement statement(
        db, "INSERT INTO main.program_transition_effect_log_v2"
            "(owner_scope, run_id, sequence, effect_id, canonical_bytes) VALUES(?1, ?2, ?3, ?4, ?5)");
    for (const auto& effect : effects) {
        statement.bind_text(1, owner_scope);
        statement.bind_text(2, run_id);
        statement.bind_uint64(3, effect.sequence());
        statement.bind_text(4, effect.effect().effect_id());
        statement.bind_blob(5, detail::ProgramEffectOutboxEntryAccess::canonical_bytes(effect));
        statement.step_done();
        statement.reset();
    }
}

void append_javascript_commands(
    sqlite3* db, std::string_view owner_scope, std::string_view run_id,
    const std::vector<ProgramJavaScriptCommandJournalEntry>& commands) {
    if (commands.empty()) return;
    Statement statement(
        db, "INSERT INTO main.program_transition_javascript_command_log_v2"
            "(owner_scope, run_id, sequence, coordinate_id, canonical_bytes) "
            "VALUES(?1, ?2, ?3, ?4, ?5)");
    for (const auto& command : commands) {
        statement.bind_text(1, owner_scope);
        statement.bind_text(2, run_id);
        statement.bind_uint64(3, command.sequence());
        statement.bind_text(4, command.coordinate_id());
        statement.bind_blob(5, detail::CommandJournalEntryAccess::canonical_bytes(command));
        statement.step_done();
        statement.reset();
    }
}

void append_context_publication(sqlite3* db, std::string_view owner_scope,
                                std::string_view run_id,
                                const std::optional<ProgramContextPublication>& context) {
    if (!context) return;
    Statement statement(
        db, "INSERT INTO main.program_transition_context_log_v1"
            "(owner_scope, run_id, sequence, canonical_bytes) VALUES(?1, ?2, ?3, ?4)");
    statement.bind_text(1, owner_scope);
    statement.bind_text(2, run_id);
    statement.bind_uint64(3, context->epoch.sequence());
    statement.bind_blob(4, context_publication_bytes(*context));
    statement.step_done();
}

void append_synthesis_records(sqlite3*                                        db,
                              std::string_view                                owner_scope,
                              std::string_view                                run_id,
                              const std::vector<ProgramChildSynthesisRecord>& entries) {
    Statement statement(db,
                        "INSERT INTO "
                        "main.program_transition_synthesis_log_v1(owner_scope,run_id,proposal_id,head_"
                        "id,canonical_bytes) VALUES(?1,?2,?3,?4,?5)");
    for (const auto& entry : entries) {
        statement.bind_text(1, owner_scope);
        statement.bind_text(2, run_id);
        statement.bind_text(3, entry.data().proposal.id());
        statement.bind_text(4, entry.id());
        statement.bind_blob(5, detail::ProgramChildSynthesisRecordAccess::canonical_bytes(entry));
        statement.step_done();
        statement.reset();
    }
}

void append_hook_outbox_entries(sqlite3* db, std::string_view owner_scope,
                                std::string_view run_id,
                                const std::vector<HookOutboxEntry>& entries) {
    Statement statement(db, "INSERT INTO main.program_transition_hook_outbox_log_v1"
                          "(owner_scope, run_id, invocation_id, head_id, canonical_bytes) "
                          "VALUES(?1, ?2, ?3, ?4, ?5)");
    for (const auto& entry : entries) {
        statement.bind_text(1, owner_scope); statement.bind_text(2, run_id);
        statement.bind_text(3, entry.data().invocation.id()); statement.bind_text(4, entry.id());
        statement.bind_blob(5, entry.serialize_canonical()); statement.step_done(); statement.reset();
    }
}

// A row of the legacy layout predates the command journal, so its envelope has no "commands". The publication parser
// requires the member, so the migration states the empty journal before the parser reads the row.
std::string with_command_journal(std::string_view envelope) {
    auto value = detail::parse_json_strict(envelope);
    if (value.is_object() && !value.contains("commands")) value["commands"] = json::array();
    return detail::canonical_json_bytes(value);
}

std::string normalize_legacy_snapshot(std::string_view                    owner_scope,
                                      std::string_view                    run_id,
                                      const ProgramTransitionPublication& publication,
                                      std::string_view                    last_publication_bytes) {
    const auto& run = publication.run_record;
    if (run.owner_scope() != owner_scope || run.run_id() != run_id ||
        run.journal_head() != publication.journal_record.id ||
        run.event_sequence() != publication.events.size() ||
        run.effect_sequence() != publication.effects.size())
        throw std::invalid_argument("Legacy Program transition snapshot is inconsistent");

    for (std::size_t index = 0; index < publication.events.size(); ++index)
        if (publication.events[index].sequence != index + 1)
            throw std::invalid_argument("Legacy Program transition events are not contiguous");

    std::set<std::string, std::less<>> effect_ids;
    for (std::size_t index = 0; index < publication.effects.size(); ++index) {
        const auto& effect = publication.effects[index];
        if (effect.sequence() != index + 1 ||
            !effect_ids.emplace(effect.effect().effect_id()).second)
            throw std::invalid_argument("Legacy Program transition effects are inconsistent");
    }

    if (!detail::transition::valid_command_history_append(run, {}, publication.commands))
        throw std::invalid_argument("Legacy Program transition commands are inconsistent");

    const auto last_publication =
        ProgramTransitionPublication::parse(with_command_journal(last_publication_bytes));
    if (last_publication.run_record.owner_scope() != owner_scope ||
        last_publication.run_record.run_id() != run_id ||
        last_publication.journal_record.id != publication.journal_record.id)
        throw std::invalid_argument("Legacy Program transition retry record is inconsistent");

    // Older publication envelopes predate the durable command journal and
    // therefore omit "commands". Parsing treats that legacy shape as an empty
    // journal; reserialization upgrades it to the one canonical byte form used
    // by exact-retry comparisons after migration.
    return last_publication.serialize_canonical();
}

void migrate_legacy_schema(sqlite3* db) {
    if (!table_exists(db, "program_transition_runs")) return;

    {
        Statement statement(
            db, "SELECT owner_scope, run_id, canonical_bytes, last_publication_bytes "
                "FROM program_transition_runs");
        while (statement.step_row()) {
            const auto owner_scope            = column_text(statement.get(), 0);
            const auto run_id                 = column_text(statement.get(), 1);
            const auto canonical_bytes        = column_blob(statement.get(), 2);
            const auto last_publication_bytes = column_blob(statement.get(), 3);
            const auto publication =
                ProgramTransitionPublication::parse(with_command_journal(canonical_bytes));
            const auto normalized_last_publication =
                normalize_legacy_snapshot(owner_scope, run_id, publication, last_publication_bytes);
            insert_head(db, owner_scope, run_id,
                        detail::RunRecordAccess::canonical_bytes(publication.run_record),
                        publication.journal_record, publication.migration_plan,
                        normalized_last_publication);
            append_events(db, owner_scope, run_id, publication.events);
            append_effects(db, owner_scope, run_id, publication.effects);
            append_javascript_commands(db, owner_scope, run_id, publication.commands);
            append_context_publication(db, owner_scope, run_id, publication.context_publication);
            append_hook_outbox_entries(db, owner_scope, run_id, publication.hook_outbox_entries);
        }
    }
    exec(db, "DROP TABLE program_transition_runs");
}

void backfill_generation_initial_publications(sqlite3* db) {
    struct MissingPublication {
        std::string          owner_scope;
        std::string          lineage_id;
        std::uint64_t        generation = 0;
        ProgramRunGeneration record;
    };
    std::vector<MissingPublication> missing;
    {
        Statement statement(
            db, "SELECT g.owner_scope, g.lineage_id, g.generation, g.canonical_bytes FROM "
                "main.program_run_generations_v1 g LEFT JOIN "
                "main.program_run_generation_publications_v1 p ON "
                "p.owner_scope = g.owner_scope AND p.lineage_id = g.lineage_id "
                "AND p.generation = g.generation WHERE p.generation IS NULL");
        while (statement.step_row()) {
            const auto stored_ordinal = sqlite3_column_int64(statement.get(), 2);
            if (stored_ordinal <= 0) {
                throw std::invalid_argument("Stored Program generation ordinal is corrupt");
            }
            const auto ordinal = static_cast<std::uint64_t>(stored_ordinal);
            auto       generation =
                ProgramRunGeneration::parse(column_blob(statement.get(), 3));
            if (generation.owner_scope() != column_text(statement.get(), 0) ||
                generation.lineage_id() != column_text(statement.get(), 1) ||
                generation.generation() != ordinal) {
                throw std::invalid_argument("Stored Program generation binding is corrupt");
            }
            missing.push_back(MissingPublication{
                column_text(statement.get(), 0), column_text(statement.get(), 1), ordinal,
                std::move(generation)});
        }
    }
    for (const auto& item : missing) {
        const auto head = load_head(db, item.owner_scope, item.record.run_id());
        if (!head || head->run_record.id() != item.record.initial_run_record_id() ||
            head->journal_record.id != item.record.initial_journal_head()) {
            continue;
        }
        const auto publication = ProgramTransitionPublication::parse(
            head->last_publication_bytes);
        if (!publication.run_generation || !publication.run_lineage ||
            publication.run_generation->id() != item.record.id() ||
            publication.run_record.id() != item.record.initial_run_record_id() ||
            publication.journal_record.id != item.record.initial_journal_head()) {
            continue;
        }
        insert_generation_initial_publication(
            db, item.record, publication.serialize_canonical());
    }
}

// A database written before the children left the run record holds them inside the record. One pass at open turns
// them into relation rows (the record is not rewritten: its id binds lineage, generations and receipts), and a marker
// says the pass is done. A parent with several stored generations is read from its newest record.
void materialize_legacy_relations(sqlite3* db) {
    exec(db, "CREATE TABLE IF NOT EXISTS program_child_relation_migration_v1 (done INTEGER NOT NULL)");
    {
        Statement marker(db, "SELECT COUNT(*) FROM main.program_child_relation_migration_v1");
        if (marker.step_row() && sqlite3_column_int64(marker.get(), 0) > 0) return;
    }
    struct Found {
        std::int64_t                                            updated_at_ms = 0;
        detail::transition::LegacyRelationPlan                  plan;
    };
    std::map<std::pair<std::string, std::string>, Found> newest;
    {
        Statement scan(db, "SELECT run_record_bytes FROM main.program_transition_run_heads_v2");
        while (scan.step_row()) {
            const auto record = ProgramRunRecord::parse(column_blob(scan.get(), 0));
            auto       plan   = detail::transition::plan_legacy_relations(record);
            if (!plan) continue;
            const auto key = std::make_pair(record.owner_scope(), record.logical_run_id());
            const auto at  = newest.find(key);
            if (at == newest.end() || at->second.updated_at_ms <= record.updated_at_ms())
                newest.insert_or_assign(key, Found{record.updated_at_ms(), std::move(*plan)});
        }
    }
    for (const auto& [key, found] : newest) {
        Statement present(db, "SELECT COUNT(*) FROM main.program_child_relation_heads_v1 "
                              "WHERE owner_scope = ?1 AND parent_run_id = ?2");
        present.bind_text(1, key.first);
        present.bind_text(2, key.second);
        if (present.step_row() && sqlite3_column_int64(present.get(), 0) > 0) continue;
        write_relation_head(db, found.plan.head);
        for (const auto& row : found.plan.rows) write_relation_row(db, row);
    }
    exec(db, "INSERT INTO main.program_child_relation_migration_v1(done) VALUES(1)");
}

bool has_table(sqlite3* db, std::string_view table_name) {
    Statement stmt(db, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?1");
    stmt.bind_text(1, table_name);
    return stmt.step_row();
}

detail::record_v3::CodecProfileTable verify_store_header_and_profiles(
    sqlite3* db, const detail::memory_v3::MemoryV3Codec& codec, bool* out_is_v3_write_format = nullptr) {
    return detail::sqlite_v3::verify_sqlite_v3_store_header_and_profiles(
        db, codec, *detail::sqlite_v3::default_sqlite_v3_statements(), out_is_v3_write_format);
}

void verify_existing_v3_metadata_if_present(sqlite3*                               db,
                                            const detail::memory_v3::MemoryV3Codec& codec) {
    namespace schema = detail::sqlite_v3::schema;
    const bool has_header   = has_table(db, schema::kStoreHeaderTableName);
    const bool has_profiles = has_table(db, schema::kCodecProfileTableName);
    if (has_header != has_profiles) {
        throw detail::sqlite_v3::SqliteV3Error(
            detail::sqlite_v3::SqliteV3ErrorReason::CorruptStoreHeader,
            "SQLite v3 store has inconsistent store_header and codec_profile presence");
    }
    if (has_header) {
        (void)verify_store_header_and_profiles(db, codec);
    }
}

void register_writer_generation_function(sqlite3* db) {
    detail::sqlite_v3::register_sqlite_v3_writer_generation_function(db);
}

detail::record_v3::CodecProfileTable initialize_schema(
    sqlite3* db, const detail::memory_v3::MemoryV3Codec& codec, std::int64_t initial_write_format,
    bool* out_is_v3_write_format = nullptr) {
    namespace schema = detail::sqlite_v3::schema;
    using detail::sqlite_v3::SqliteV3Error;
    using detail::sqlite_v3::SqliteV3ErrorReason;

    Transaction transaction(db);
    create_v2_schema(db);
    migrate_legacy_schema(db);
    backfill_generation_initial_publications(db);
    materialize_legacy_relations(db);
    for (const auto trigger_ddl : schema::kCreateOlderBinaryGuardTriggerStatements) {
        exec(db, std::string(trigger_ddl));
    }

    detail::record_v3::CodecProfileTable profiles = detail::sqlite_v3::initialize_sqlite_v3_schema(
        db, codec, *detail::sqlite_v3::default_sqlite_v3_statements(), initial_write_format, out_is_v3_write_format);

    transaction.commit();
    return profiles;
}

class LocalV2ReadBackend final : public detail::sqlite_v3::SqliteV2ReadBackend {
public:
    LocalV2ReadBackend(sqlite3*                 db,
                       detail::RunRecordCache*  run_record_cache,
                       detail::GenerationCache* generations) noexcept
        : db_(db), cache_(run_record_cache), generations_(generations) {}

    std::optional<ProgramRunPublicationHead> run_publication_head(
        std::string_view owner, std::string_view run_id) const override {
        Statement statement(
            db_,
            "SELECT run_record_bytes, journal_record_bytes FROM main.program_transition_run_heads_v2 "
            "WHERE owner_scope = ?1 AND run_id = ?2");
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        if (!statement.step_row()) {
            cache_->erase(owner, run_id);
            return std::nullopt;
        }
        return parse_run_publication_head_row(statement.get(), 0, owner, run_id);
    }

    std::optional<ProgramCommandPublicationHead> command_publication_head(
        std::string_view owner, std::string_view run_id) const override {
        Statement statement(
            db_,
            "SELECT h.run_record_bytes, h.journal_record_bytes, c.sequence, c.coordinate_id, "
            "c.canonical_bytes FROM main.program_transition_run_heads_v2 h "
            "LEFT JOIN main.program_transition_javascript_command_log_v2 c "
            "ON c.owner_scope = h.owner_scope AND c.run_id = h.run_id AND c.sequence = "
            "(SELECT MAX(t.sequence) FROM main.program_transition_javascript_command_log_v2 t "
            "WHERE t.owner_scope = h.owner_scope AND t.run_id = h.run_id) "
            "WHERE h.owner_scope = ?1 AND h.run_id = ?2");
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        if (!statement.step_row()) {
            cache_->erase(owner, run_id);
            return std::nullopt;
        }
        return parse_command_publication_head_row(statement.get(), 0, owner, run_id);
    }

    std::optional<ProgramRunRecord> run(std::string_view owner, std::string_view run_id) const override {
        return load_head_run_record(db_, owner, run_id, cache_);
    }

    std::optional<ProgramJournalRecord> latest(std::string_view owner, std::string_view run_id) const override {
        return load_head_journal_record(db_, owner, run_id, cache_);
    }

    std::vector<ProgramEvent> events(std::string_view owner,
                                     std::string_view run_id,
                                     std::uint64_t    after_sequence) const override {
        Statement statement(
            db_,
            "SELECT canonical_bytes FROM main.program_transition_event_log_v2 "
            "WHERE owner_scope = ?1 AND run_id = ?2 AND sequence > ?3 "
            "ORDER BY sequence ASC");
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        statement.bind_uint64(3, after_sequence);

        std::vector<ProgramEvent> result;
        while (statement.step_row()) result.push_back(ProgramEvent::parse(column_blob(statement.get(), 0)));
        return result;
    }

    std::vector<ProgramEffectOutboxEntry> effects(std::string_view owner,
                                                  std::string_view run_id,
                                                  std::uint64_t    after_sequence) const override {
        Statement statement(
            db_,
            "SELECT canonical_bytes FROM main.program_transition_effect_log_v2 "
            "WHERE owner_scope = ?1 AND run_id = ?2 AND sequence > ?3 "
            "ORDER BY sequence ASC");
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        statement.bind_uint64(3, after_sequence);

        std::vector<ProgramEffectOutboxEntry> result;
        while (statement.step_row())
            result.push_back(ProgramEffectOutboxEntry::parse(column_blob(statement.get(), 0)));
        return result;
    }

    std::vector<ProgramJavaScriptCommandJournalEntry> javascript_commands(
        std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const override {
        return filter_commands_after_sequence(load_all_javascript_commands(db_, owner, run_id, cache_), after_sequence);
    }

    std::vector<ProgramContextPublication> context_publications(
        std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const override {
        if (owner.empty() || run_id.empty()) return {};
        const auto all = load_context_publication_history(db_, owner, run_id, 0, cache_);
        return verify_and_filter_context_publications(all, after_sequence);
    }

    std::vector<ProgramChildSynthesisRecord> child_syntheses(
        std::string_view owner, std::string_view run_id) const override {
        return load_synthesis_heads_of_stored_run(db_, owner, run_id);
    }

    std::vector<HookOutboxEntry> hook_outbox_entries(
        std::string_view owner, std::string_view run_id) const override {
        if (owner.empty() || run_id.empty()) return {};
        const auto r = load_head_run_record(db_, owner, run_id, cache_);
        if (!r) return {};
        return load_verified_hook_outbox_entries(*r, owner, run_id);
    }

    void verify_stored_history(std::string_view owner, std::string_view run_id) const override {
        if (owner.empty() || run_id.empty()) return;
        const auto all = load_context_publication_history(db_, owner, run_id, 0, cache_);
        if (!detail::transition::context_chain_is_intact(all)) {
            throw std::invalid_argument("Stored Program context history is not contiguous");
        }
        const auto r = load_head_run_record(db_, owner, run_id, cache_);
        if (!r) return;
        (void)load_verified_hook_outbox_entries(*r, owner, run_id);
    }

    std::optional<MigrationPlan> migration_plan(std::string_view owner, std::string_view run_id) const override {
        return load_head_migration_plan(db_, owner, run_id, cache_);
    }

    std::optional<ProgramRunLineage> lineage(std::string_view owner, std::string_view lineage_id) const override {
        if (owner.empty() || lineage_id.empty()) return std::nullopt;
        return load_current_lineage_head(db_, owner, lineage_id);
    }

    std::optional<std::string> run_lineage_id(std::string_view owner, std::string_view run_id) const override {
        if (owner.empty() || run_id.empty()) return std::nullopt;
        Statement statement(
            db_,
            "SELECT lineage_id FROM main.program_run_lineage_runs_v1 "
            "WHERE owner_scope = ?1 AND run_id = ?2");
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        if (!statement.step_row()) return std::nullopt;
        return column_text(statement.get(), 0);
    }

    std::optional<ProgramRunLineage> run_lineage(std::string_view owner, std::string_view run_id) const override {
        if (owner.empty() || run_id.empty()) return std::nullopt;
        auto read = load_run_lineage_and_head(db_, owner, run_id);
        if (!read.id) return std::nullopt;
        if (!read.head)
            throw std::invalid_argument("Stored Program run lineage association is corrupt");
        return std::move(read.head);
    }

    std::optional<ProgramRunLineage> lineage_head(
        std::string_view owner, std::string_view lineage_id, std::string_view head_id) const override {
        if (owner.empty() || lineage_id.empty() || head_id.empty()) return std::nullopt;
        return load_historical_lineage_head(db_, owner, lineage_id, head_id);
    }

    std::optional<ProgramRunGeneration> generation(
        std::string_view owner, std::string_view lineage_id, std::uint64_t gen) const override {
        if (owner.empty() || lineage_id.empty() || gen == 0) return std::nullopt;
        return load_generation_record(db_, owner, lineage_id, gen, generations_);
    }

    std::optional<ProgramTransitionPublication> generation_initial_publication(
        std::string_view owner, std::string_view lineage_id, std::uint64_t gen) const override {
        if (owner.empty() || lineage_id.empty() || gen == 0) return std::nullopt;
        return load_generation_initial_publication_record(db_, owner, lineage_id, gen);
    }

    std::optional<GraphMigrationCapsule> graph_migration_capsule(
        std::string_view owner, std::string_view run_id, std::string_view source_lineage_head_id) const override {
        if (owner.empty() || run_id.empty() || source_lineage_head_id.empty()) return std::nullopt;
        return load_graph_migration_capsule_record(db_, owner, run_id, source_lineage_head_id);
    }

    std::optional<ProgramExecutionLease> execution_lease(
        std::string_view owner, std::string_view run_id) const override {
        if (owner.empty() || run_id.empty()) return std::nullopt;
        return load_execution_lease_record(db_, owner, run_id);
    }

    std::optional<ProgramChildRelationHead> child_relation_head(
        std::string_view owner, std::string_view parent_run_id) const override {
        if (owner.empty() || parent_run_id.empty()) return std::nullopt;
        return load_relation_head_record(db_, owner, parent_run_id);
    }

    std::optional<ProgramChildRelation> child_relation(
        std::string_view owner, std::string_view parent_run_id, std::string_view child_run_id) const override {
        if (owner.empty() || parent_run_id.empty() || child_run_id.empty()) return std::nullopt;
        return load_relation_row_record(db_, owner, parent_run_id, child_run_id);
    }

    std::vector<ProgramChildRelation> child_relations(
        std::string_view owner, std::string_view parent_run_id, bool open_only) const override {
        if (owner.empty() || parent_run_id.empty()) return {};
        return load_relation_rows(db_, owner, parent_run_id, open_only);
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<ProgramRunPublicationHead>> run_publication_head_if_no_v3(
        std::string_view owner, std::string_view run_id) const override {
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, h.run_record_bytes, h.journal_record_bytes FROM v3_state "
            "LEFT JOIN main.program_transition_run_heads_v2 h "
            "ON v3_state.has_v3 = 0 AND h.owner_scope = ?1 AND h.run_id = ?2");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        if (step_v3_state_single_row(statement)) return {true, std::nullopt};
        if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) {
            cache_->erase(owner, run_id);
            return {false, std::nullopt};
        }
        return {false, parse_run_publication_head_row(statement.get(), 1, owner, run_id)};
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<ProgramCommandPublicationHead>> command_publication_head_if_no_v3(
        std::string_view owner, std::string_view run_id) const override {
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, h.run_record_bytes, h.journal_record_bytes, "
            "c.sequence, c.coordinate_id, c.canonical_bytes FROM v3_state "
            "LEFT JOIN main.program_transition_run_heads_v2 h "
            "ON v3_state.has_v3 = 0 AND h.owner_scope = ?1 AND h.run_id = ?2 "
            "LEFT JOIN main.program_transition_javascript_command_log_v2 c "
            "ON c.owner_scope = h.owner_scope AND c.run_id = h.run_id AND c.sequence = "
            "(SELECT MAX(t.sequence) FROM main.program_transition_javascript_command_log_v2 t "
            "WHERE t.owner_scope = h.owner_scope AND t.run_id = h.run_id)");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        if (step_v3_state_single_row(statement)) return {true, std::nullopt};
        if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) {
            cache_->erase(owner, run_id);
            return {false, std::nullopt};
        }
        return {false, parse_command_publication_head_row(statement.get(), 1, owner, run_id)};
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<ProgramRunRecord>> run_if_no_v3(
        std::string_view owner, std::string_view run_id) const override {
        return load_head_run_record_if_no_v3(db_, owner, run_id, cache_);
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<ProgramJournalRecord>> latest_if_no_v3(
        std::string_view owner, std::string_view run_id) const override {
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, h.journal_record_bytes FROM v3_state "
            "LEFT JOIN main.program_transition_run_heads_v2 h "
            "ON v3_state.has_v3 = 0 AND h.owner_scope = ?1 AND h.run_id = ?2");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        if (step_v3_state_single_row(statement)) return {true, std::nullopt};
        if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) {
            cache_->erase(owner, run_id);
            return {false, std::nullopt};
        }
        return {false, ProgramJournalRecord::parse(column_blob(statement.get(), 1))};
    }

    detail::sqlite_v3::V2OnlyRead<std::vector<ProgramEvent>> events_if_no_v3(
        std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const override {
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, e.canonical_bytes FROM v3_state "
            "LEFT JOIN main.program_transition_event_log_v2 e "
            "ON v3_state.has_v3 = 0 AND e.owner_scope = ?1 AND e.run_id = ?2 AND e.sequence > ?3 "
            "ORDER BY e.sequence ASC");
        return read_log_if_no_v3<ProgramEvent>(kSql, owner, run_id, after_sequence);
    }

    detail::sqlite_v3::V2OnlyRead<std::vector<ProgramEffectOutboxEntry>> effects_if_no_v3(
        std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const override {
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, e.canonical_bytes FROM v3_state "
            "LEFT JOIN main.program_transition_effect_log_v2 e "
            "ON v3_state.has_v3 = 0 AND e.owner_scope = ?1 AND e.run_id = ?2 AND e.sequence > ?3 "
            "ORDER BY e.sequence ASC");
        return read_log_if_no_v3<ProgramEffectOutboxEntry>(kSql, owner, run_id, after_sequence);
    }

    detail::sqlite_v3::V2OnlyRead<std::vector<ProgramJavaScriptCommandJournalEntry>> javascript_commands_if_no_v3(
        std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const override {
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, c.sequence, c.coordinate_id, c.canonical_bytes FROM v3_state "
            "LEFT JOIN main.program_transition_javascript_command_log_v2 c "
            "ON v3_state.has_v3 = 0 AND c.owner_scope = ?1 AND c.run_id = ?2 "
            "ORDER BY c.sequence ASC");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        std::vector<ProgramJavaScriptCommandJournalEntry> all;
        while (statement.step_row()) {
            if (sqlite3_column_int(statement.get(), 0) != 0) return {true, {}};
            if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) continue;
            all.push_back(parse_javascript_command_row(statement.get(), 1, 2, 3));
        }
        if (!all.empty()) {
            const auto run = load_head_run_record(db_, owner, run_id, cache_);
            if (!run || !detail::transition::valid_command_history_append(*run, {}, all)) {
                throw std::invalid_argument("Stored JavaScript command journal history is corrupt");
            }
        }
        return {false, filter_commands_after_sequence(all, after_sequence)};
    }

    detail::sqlite_v3::V2OnlyRead<std::vector<ProgramContextPublication>> context_publications_if_no_v3(
        std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const override {
        if (owner.empty() || run_id.empty()) return {false, {}};
        const auto run = load_head_run_record_if_no_v3(db_, owner, run_id, cache_);
        if (run.has_v3_stream) return {true, {}};
        if (!run.value) return {false, {}};
        const auto all = load_context_publication_log(db_, owner, run_id, *run.value, 0);
        return {false, verify_and_filter_context_publications(all, after_sequence)};
    }

    detail::sqlite_v3::V2OnlyRead<std::vector<ProgramChildSynthesisRecord>> child_syntheses_if_no_v3(
        std::string_view owner, std::string_view run_id) const override {
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, l.proposal_id, l.head_id, l.canonical_bytes FROM v3_state "
            "LEFT JOIN main.program_transition_run_heads_v2 h "
            "ON v3_state.has_v3 = 0 AND h.owner_scope = ?1 AND h.run_id = ?2 "
            "LEFT JOIN main.program_transition_synthesis_log_v1 l "
            "ON l.owner_scope = h.owner_scope AND l.run_id = h.run_id "
            "ORDER BY l.sequence ASC");
        Statement rows(db_, kSql);
        rows.bind_text(1, owner);
        rows.bind_text(2, run_id);
        std::vector<ProgramChildSynthesisRecord> heads;
        while (rows.step_row()) {
            if (sqlite3_column_int(rows.get(), 0) != 0) return {true, {}};
            if (sqlite3_column_type(rows.get(), 1) == SQLITE_NULL) continue;
            append_synthesis_row(heads, rows.get(), 1, owner, run_id);
        }
        return {false, std::move(heads)};
    }

    detail::sqlite_v3::V2OnlyRead<std::vector<HookOutboxEntry>> hook_outbox_entries_if_no_v3(
        std::string_view owner, std::string_view run_id) const override {
        if (owner.empty() || run_id.empty()) return {false, {}};
        const auto r = load_head_run_record_if_no_v3(db_, owner, run_id, cache_);
        if (r.has_v3_stream) return {true, {}};
        if (!r.value) return {false, {}};
        return {false, load_verified_hook_outbox_entries(*r.value, owner, run_id)};
    }

    detail::sqlite_v3::V2OnlyVoidRead verify_stored_history_if_no_v3(
        std::string_view owner, std::string_view run_id) const override {
        if (owner.empty() || run_id.empty()) return {false};
        const auto first_run = load_head_run_record_if_no_v3(db_, owner, run_id, cache_);
        if (first_run.has_v3_stream) return {true};
        const auto all = first_run.value
                             ? load_context_publication_log(db_, owner, run_id, *first_run.value, 0)
                             : std::vector<ProgramContextPublication>{};
        if (!detail::transition::context_chain_is_intact(all)) {
            throw std::invalid_argument("Stored Program context history is not contiguous");
        }
        const auto r = load_head_run_record(db_, owner, run_id, cache_);
        if (!r) return {false};
        (void)load_verified_hook_outbox_entries(*r, owner, run_id);
        return {false};
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<MigrationPlan>> migration_plan_if_no_v3(
        std::string_view owner, std::string_view run_id) const override {
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, h.run_id, h.migration_plan_bytes FROM v3_state "
            "LEFT JOIN main.program_transition_run_heads_v2 h "
            "ON v3_state.has_v3 = 0 AND h.owner_scope = ?1 AND h.run_id = ?2");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        if (step_v3_state_single_row(statement)) return {true, std::nullopt};
        if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) {
            cache_->erase(owner, run_id);
            return {false, std::nullopt};
        }
        const auto bytes = column_optional_blob(statement.get(), 2);
        return {false, bytes ? std::optional<MigrationPlan>(MigrationPlan::parse(*bytes)) : std::nullopt};
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<ProgramRunLineage>> lineage_if_no_v3(
        std::string_view owner, std::string_view lineage_id) const override {
        if (owner.empty() || lineage_id.empty()) return {false, std::nullopt};
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, h.head_bytes FROM v3_state "
            "LEFT JOIN main.program_run_lineage_heads_v1 h "
            "ON v3_state.has_v3 = 0 AND h.owner_scope = ?1 AND h.lineage_id = ?2");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, lineage_id);
        if (step_v3_state_single_row(statement)) return {true, std::nullopt};
        if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) return {false, std::nullopt};
        return {false, parse_lineage_head(column_blob(statement.get(), 1), owner, lineage_id)};
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<ProgramRunLineage>> run_lineage_if_no_v3(
        std::string_view owner, std::string_view run_id) const override {
        if (owner.empty() || run_id.empty()) return {false, std::nullopt};
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, r.lineage_id, h.head_bytes FROM v3_state "
            "LEFT JOIN main.program_run_lineage_runs_v1 r "
            "ON v3_state.has_v3 = 0 AND r.owner_scope = ?1 AND r.run_id = ?2 "
            "LEFT JOIN main.program_run_lineage_heads_v1 h "
            "ON h.owner_scope = r.owner_scope AND h.lineage_id = r.lineage_id");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        if (step_v3_state_single_row(statement)) return {true, std::nullopt};
        if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) return {false, std::nullopt};
        if (sqlite3_column_type(statement.get(), 2) == SQLITE_NULL) {
            throw std::invalid_argument("Stored Program run lineage association is corrupt");
        }
        return {false, parse_lineage_head(column_blob(statement.get(), 2), owner, column_text(statement.get(), 1))};
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<ProgramRunLineage>> lineage_head_if_no_v3(
        std::string_view owner, std::string_view lineage_id, std::string_view head_id) const override {
        if (owner.empty() || lineage_id.empty() || head_id.empty()) return {false, std::nullopt};
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, h.canonical_bytes FROM v3_state "
            "LEFT JOIN main.program_run_lineage_history_v1 h "
            "ON v3_state.has_v3 = 0 AND h.owner_scope = ?1 AND h.lineage_id = ?2 AND h.head_id = ?3");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, lineage_id);
        statement.bind_text(3, head_id);
        if (step_v3_state_single_row(statement)) return {true, std::nullopt};
        if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) return {false, std::nullopt};
        return {false, parse_lineage_history_head(column_blob(statement.get(), 1), owner, lineage_id, head_id)};
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<ProgramRunGeneration>> generation_if_no_v3(
        std::string_view owner, std::string_view lineage_id, std::uint64_t gen) const override {
        if (owner.empty() || lineage_id.empty() || gen == 0) return {false, std::nullopt};
        if (generations_) {
            // A generation is immutable once written, so a warm cache entry answers from memory with no statement
            // while writes and uncached reads check the stream layout.
            if (auto cached = generations_->get(owner, lineage_id, gen)) return {false, cached};
        }
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, g.generation_id, g.canonical_bytes FROM v3_state "
            "LEFT JOIN main.program_run_generations_v1 g "
            "ON v3_state.has_v3 = 0 AND g.owner_scope = ?1 AND g.lineage_id = ?2 AND g.generation = ?3");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, lineage_id);
        statement.bind_uint64(3, gen);
        if (step_v3_state_single_row(statement)) return {true, std::nullopt};
        if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) return {false, std::nullopt};
        return {false, parse_generation_row(statement.get(), 1, 2, owner, lineage_id, gen, generations_)};
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<ProgramTransitionPublication>> generation_initial_publication_if_no_v3(
        std::string_view owner, std::string_view lineage_id, std::uint64_t gen) const override {
        if (owner.empty() || lineage_id.empty() || gen == 0) return {false, std::nullopt};
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, p.generation_id, p.canonical_bytes, g.generation_id FROM v3_state "
            "LEFT JOIN main.program_run_generation_publications_v1 p "
            "ON v3_state.has_v3 = 0 AND p.owner_scope = ?1 AND p.lineage_id = ?2 AND p.generation = ?3 "
            "LEFT JOIN main.program_run_generations_v1 g "
            "ON g.owner_scope = p.owner_scope AND g.lineage_id = p.lineage_id AND g.generation = p.generation");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, lineage_id);
        statement.bind_uint64(3, gen);
        if (step_v3_state_single_row(statement)) return {true, std::nullopt};
        if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL ||
            sqlite3_column_type(statement.get(), 3) == SQLITE_NULL) {
            return {false, std::nullopt};
        }
        return {false, parse_generation_initial_publication_row(statement.get(), 1, 2, 3, owner, lineage_id, gen)};
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<GraphMigrationCapsule>> graph_migration_capsule_if_no_v3(
        std::string_view owner, std::string_view run_id, std::string_view source_lineage_head_id) const override {
        if (owner.empty() || run_id.empty() || source_lineage_head_id.empty()) return {false, std::nullopt};
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, c.capsule_id, c.capsule_bytes FROM v3_state "
            "LEFT JOIN main.program_graph_migration_capsules_v1 c "
            "ON v3_state.has_v3 = 0 AND c.owner_scope = ?1 AND c.source_run_id = ?2 "
            "AND c.source_lineage_head_id = ?3");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        statement.bind_text(3, source_lineage_head_id);
        if (step_v3_state_single_row(statement)) return {true, std::nullopt};
        if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) return {false, std::nullopt};
        return {false,
                parse_graph_migration_capsule_row(statement.get(), 1, 2, owner, run_id, source_lineage_head_id)};
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<ProgramExecutionLease>> execution_lease_if_no_v3(
        std::string_view owner, std::string_view run_id) const override {
        if (owner.empty() || run_id.empty()) return {false, std::nullopt};
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, l.lease_id, l.lease_bytes FROM v3_state "
            "LEFT JOIN main.program_execution_leases_v1 l "
            "ON v3_state.has_v3 = 0 AND l.owner_scope = ?1 AND l.run_id = ?2");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        if (step_v3_state_single_row(statement)) return {true, std::nullopt};
        if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) return {false, std::nullopt};
        return {false, parse_execution_lease(owner, run_id, column_text(statement.get(), 1),
                                             column_blob(statement.get(), 2))};
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<ProgramChildRelationHead>> child_relation_head_if_no_v3(
        std::string_view owner, std::string_view parent_run_id) const override {
        if (owner.empty() || parent_run_id.empty()) return {false, std::nullopt};
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, h.head_bytes FROM v3_state "
            "LEFT JOIN main.program_child_relation_heads_v1 h "
            "ON v3_state.has_v3 = 0 AND h.owner_scope = ?1 AND h.parent_run_id = ?2");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, parent_run_id);
        if (step_v3_state_single_row(statement)) return {true, std::nullopt};
        if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) return {false, std::nullopt};
        return {false, parse_relation_head(column_blob(statement.get(), 1), owner, parent_run_id)};
    }

    detail::sqlite_v3::V2OnlyRead<std::optional<ProgramChildRelation>> child_relation_if_no_v3(
        std::string_view owner, std::string_view parent_run_id, std::string_view child_run_id) const override {
        if (owner.empty() || parent_run_id.empty() || child_run_id.empty()) return {false, std::nullopt};
        static const std::string kSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, r.row_bytes FROM v3_state "
            "LEFT JOIN main.program_child_relations_v1 r "
            "ON v3_state.has_v3 = 0 AND r.owner_scope = ?1 AND r.parent_run_id = ?2 AND r.child_run_id = ?3");
        Statement statement(db_, kSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, parent_run_id);
        statement.bind_text(3, child_run_id);
        if (step_v3_state_single_row(statement)) return {true, std::nullopt};
        if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) return {false, std::nullopt};
        auto row = parse_relation_row(owner, parent_run_id, column_blob(statement.get(), 1));
        if (row.child_run_id() != child_run_id) {
            throw std::invalid_argument("Stored Program child relation binding is corrupt");
        }
        return {false, std::move(row)};
    }

    detail::sqlite_v3::V2OnlyRead<std::vector<ProgramChildRelation>> child_relations_if_no_v3(
        std::string_view owner, std::string_view parent_run_id, bool open_only) const override {
        if (owner.empty() || parent_run_id.empty()) return {false, {}};
        static const std::string kOpenSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, r.row_bytes FROM v3_state "
            "LEFT JOIN main.program_child_relations_v1 r "
            "ON v3_state.has_v3 = 0 AND r.owner_scope = ?1 AND r.parent_run_id = ?2 AND r.open = 1 "
            "ORDER BY r.ordinal");
        static const std::string kAllSql = with_v3_stream_state_sql(
            "SELECT v3_state.has_v3, r.row_bytes FROM v3_state "
            "LEFT JOIN main.program_child_relations_v1 r "
            "ON v3_state.has_v3 = 0 AND r.owner_scope = ?1 AND r.parent_run_id = ?2 "
            "ORDER BY r.ordinal");
        Statement statement(db_, open_only ? kOpenSql : kAllSql);
        statement.bind_text(1, owner);
        statement.bind_text(2, parent_run_id);
        std::vector<ProgramChildRelation> rows;
        while (statement.step_row()) {
            if (sqlite3_column_int(statement.get(), 0) != 0) return {true, {}};
            if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) continue;
            rows.push_back(parse_relation_row(owner, parent_run_id, column_blob(statement.get(), 1)));
        }
        return {false, std::move(rows)};
    }

private:
    ProgramRunPublicationHead parse_run_publication_head_row(
        sqlite3_stmt* stmt, int col_offset, std::string_view owner, std::string_view run_id) const {
        ProgramRunPublicationHead head{
            cache_->parse(owner, run_id, column_blob(stmt, col_offset)),
            ProgramJournalRecord::parse(column_blob(stmt, col_offset + 1))};
        detail::validate_run_publication_head(head.run_record, head.journal_record, owner, run_id);
        return head;
    }

    ProgramCommandPublicationHead parse_command_publication_head_row(
        sqlite3_stmt* stmt, int col_offset, std::string_view owner, std::string_view run_id) const {
        ProgramCommandPublicationHead head{
            cache_->parse(owner, run_id, column_blob(stmt, col_offset)),
            ProgramJournalRecord::parse(column_blob(stmt, col_offset + 1)), std::nullopt};
        if (sqlite3_column_type(stmt, col_offset + 2) != SQLITE_NULL) {
            head.latest_command = ProgramJavaScriptCommandJournalEntry::parse(column_blob(stmt, col_offset + 4));
            const auto sequence = sqlite3_column_int64(stmt, col_offset + 2);
            if (sequence <= 0 || head.latest_command->sequence() != static_cast<std::uint64_t>(sequence) ||
                head.latest_command->coordinate_id() != column_text(stmt, col_offset + 3)) {
                throw std::invalid_argument("Stored JavaScript command publication head is corrupt");
            }
        }
        detail::validate_command_publication_head(head, owner, run_id);
        return head;
    }

    template <typename T>
    detail::sqlite_v3::V2OnlyRead<std::vector<T>> read_log_if_no_v3(
        const std::string& sql, std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const {
        Statement statement(db_, sql);
        statement.bind_text(1, owner);
        statement.bind_text(2, run_id);
        statement.bind_uint64(3, after_sequence);
        std::vector<T> result;
        while (statement.step_row()) {
            if (sqlite3_column_int(statement.get(), 0) != 0) return {true, {}};
            if (sqlite3_column_type(statement.get(), 1) == SQLITE_NULL) continue;
            result.push_back(T::parse(column_blob(statement.get(), 1)));
        }
        return {false, std::move(result)};
    }

    static std::vector<ProgramJavaScriptCommandJournalEntry> filter_commands_after_sequence(
        const std::vector<ProgramJavaScriptCommandJournalEntry>& all, std::uint64_t after_sequence) {
        std::vector<ProgramJavaScriptCommandJournalEntry> result;
        for (const auto& entry : all) {
            if (entry.sequence() > after_sequence) result.push_back(entry);
        }
        return result;
    }

    static std::vector<ProgramContextPublication> verify_and_filter_context_publications(
        const std::vector<ProgramContextPublication>& all, std::uint64_t after_sequence) {
        if (!detail::transition::context_chain_is_intact(all)) {
            throw std::invalid_argument("Stored Program context history is not contiguous");
        }
        std::vector<ProgramContextPublication> result;
        for (const auto& context : all) {
            if (context.epoch.sequence() > after_sequence) result.push_back(context);
        }
        return result;
    }

    std::vector<HookOutboxEntry> load_verified_hook_outbox_entries(
        const ProgramRunRecord& r, std::string_view owner, std::string_view run_id) const {
        auto entries = load_hook_outbox_heads(db_, owner, run_id, r);
        if (!is_valid_program_hook_history_append({}, entries, r))
            throw std::invalid_argument("Stored Program hook outbox history is corrupt");
        return entries;
    }

    sqlite3*                 db_          = nullptr;
    detail::RunRecordCache*  cache_       = nullptr;
    detail::GenerationCache* generations_ = nullptr;
};

thread_local bool g_suppress_stmt_trace = false;

class ScopedSuppressStmtTrace final {
public:
    ScopedSuppressStmtTrace() noexcept : prev_(g_suppress_stmt_trace) { g_suppress_stmt_trace = true; }
    ~ScopedSuppressStmtTrace() noexcept { g_suppress_stmt_trace = prev_; }
    ScopedSuppressStmtTrace(const ScopedSuppressStmtTrace&)            = delete;
    ScopedSuppressStmtTrace& operator=(const ScopedSuppressStmtTrace&) = delete;

private:
    bool prev_ = false;
};

int trace_store_statement_count(unsigned mask, void* ctx, void*, void* sql_ptr) noexcept {
    if (g_suppress_stmt_trace) return 0;
    if ((mask & SQLITE_TRACE_STMT) != 0U) {
        const auto* sql = static_cast<const char*>(sql_ptr);
        if (sql != nullptr && !(sql[0] == '-' && sql[1] == '-')) {
            static_cast<std::atomic<std::uint64_t>*>(ctx)->fetch_add(1, std::memory_order_relaxed);
        }
    }
    return 0;
}

void install_statement_counter_trace(sqlite3* db, std::atomic<std::uint64_t>* counter) noexcept {
    if (db != nullptr && counter != nullptr) {
        sqlite3_trace_v2(db, SQLITE_TRACE_STMT, trace_store_statement_count, counter);
    }
}

std::uint64_t read_raw_data_version_suppressed(sqlite3* db) {
    const ScopedSuppressStmtTrace suppress;
    Statement statement(db, detail::sqlite_v3::schema::kPragmaDataVersionSql);
    if (!statement.step_row() || sqlite3_column_type(statement.get(), 0) != SQLITE_INTEGER) {
        throw detail::sqlite_v3::SqliteV3Error(
            detail::sqlite_v3::SqliteV3ErrorReason::DataVersionUnavailable,
            "SQLite PRAGMA data_version did not return an integer row");
    }
    const sqlite3_int64 val = sqlite3_column_int64(statement.get(), 0);
    if (val < 0) {
        throw detail::sqlite_v3::SqliteV3Error(
            detail::sqlite_v3::SqliteV3ErrorReason::DataVersionUnavailable,
            "SQLite PRAGMA data_version returned a negative value");
    }
    return static_cast<std::uint64_t>(val);
}

bool is_memory_database_path(std::string_view path, sqlite3* db) noexcept {
    if (path.empty() || path == ":memory:" || path.find("mode=memory") != std::string_view::npos) {
        return true;
    }
    if (db == nullptr) return true;
    const char* const filename = sqlite3_db_filename(db, "main");
    return filename == nullptr || *filename == '\0';
}

}  // namespace

namespace detail {

class ScopedStoreEntry final {
public:
    explicit ScopedStoreEntry(const void* store_id) : store_id_(store_id) {
        auto& active = active_stores();
        if (std::find(active.begin(), active.end(), store_id_) != active.end()) {
            throw sqlite_v3::SqliteV3Error(sqlite_v3::SqliteV3ErrorReason::ReentrantStoreCall,
                                           "SQLite transition store called from inside one of its own calls");
        }
        active.push_back(store_id_);
    }
    ~ScopedStoreEntry() {
        auto& active = active_stores();
        if (!active.empty() && active.back() == store_id_) {
            active.pop_back();
        } else {
            const auto it = std::find(active.rbegin(), active.rend(), store_id_);
            if (it != active.rend()) active.erase(std::next(it).base());
        }
    }
    ScopedStoreEntry(const ScopedStoreEntry&)            = delete;
    ScopedStoreEntry& operator=(const ScopedStoreEntry&) = delete;

private:
    static std::vector<const void*>& active_stores() {
        thread_local std::vector<const void*> stores;
        return stores;
    }

    const void* store_id_ = nullptr;
};

struct StoreHookSlots {
    std::mutex                                          mutex;
    SqliteStoreShadowAccess::WriteDbHook                next_before_read_set_check;
    SqliteStoreShadowAccess::WriteDbHook                next_before_cas;
    SqliteStoreShadowAccess::WritePlanHook              next_write_plan;
    SqliteStoreShadowAccess::BarrierHook                next_after_plan_barrier;
    SqliteStoreShadowAccess::StageHook                  next_stage;
    sqlite_v3::SqliteLayoutSource::RefReadObserver      ref_read_observer;
    std::optional<ProgramTransitionFaultPoint>          armed_v3_fault;
    bool                                                force_next_cas_zero_rows = false;
    std::optional<bool>                                 last_stage_committed;
};

// The store's lock. A call holds it while it may call an observer it was given (the ref-read observer of the test
// access runs inside the call's transaction). A call into the same store from that observer, on the thread that holds
// the lock, is refused with a typed reason instead of waiting for itself; other threads wait as on a plain mutex.
class StoreMutex final {
public:
    void lock() {
        if (owner_.load(std::memory_order_relaxed) == std::this_thread::get_id()) {
            throw sqlite_v3::SqliteV3Error(sqlite_v3::SqliteV3ErrorReason::ReentrantStoreCall,
                                           "SQLite transition store called from inside one of its own calls");
        }
#if defined(NEOGRAPH_PROGRAM_TESTING)
        // Counted in the testing build only: how often a call waited for another (a read behind a commit queue's
        // flush), and how long by the runtime's clock. An ordinary build takes the lock and nothing else.
        if (!mutex_.try_lock()) {
            const auto waited_from = neograph::async::RuntimeClock::now();
            std::function<void()> wait_hook;
            {
                std::lock_guard hook_lock(wait_hook_mutex_);
                wait_hook = wait_hook_;
            }
            if (wait_hook) wait_hook();
            mutex_.lock();
            contended_.fetch_add(1, std::memory_order_relaxed);
            waited_ns_.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                                 neograph::async::RuntimeClock::now() - waited_from)
                                                                 .count()),
                                 std::memory_order_relaxed);
        }
#else
        mutex_.lock();
#endif
        owner_.store(std::this_thread::get_id(), std::memory_order_relaxed);
    }
#if defined(NEOGRAPH_PROGRAM_TESTING)

    std::uint64_t contended() const noexcept { return contended_.load(std::memory_order_relaxed); }
    std::uint64_t waited_ns() const noexcept { return waited_ns_.load(std::memory_order_relaxed); }

    // Test access: called on a thread that found the lock held, just before it waits for it.
    void set_wait_hook(std::function<void()> hook) {
        std::lock_guard hook_lock(wait_hook_mutex_);
        wait_hook_ = std::move(hook);
    }
#endif

    void unlock() noexcept {
        owner_.store(std::thread::id{}, std::memory_order_relaxed);
        mutex_.unlock();
    }

    [[nodiscard]] bool try_lock() {
        if (owner_.load(std::memory_order_relaxed) == std::this_thread::get_id()) {
            throw sqlite_v3::SqliteV3Error(sqlite_v3::SqliteV3ErrorReason::ReentrantStoreCall,
                                           "SQLite transition store called from inside one of its own calls");
        }
        if (!mutex_.try_lock()) return false;
        owner_.store(std::this_thread::get_id(), std::memory_order_relaxed);
        return true;
    }

private:
    std::mutex                   mutex_;
    std::atomic<std::thread::id> owner_{};  // the holder; only the holder writes its own id, so only it can read it
#if defined(NEOGRAPH_PROGRAM_TESTING)
    std::atomic<std::uint64_t>   contended_{0};
    std::atomic<std::uint64_t>   waited_ns_{0};
    std::mutex                   wait_hook_mutex_;
    std::function<void()>        wait_hook_;
#endif
};

#if defined(NEOGRAPH_PROGRAM_TESTING)
// Test access (the testing build only): the evaluations of publications a store made, and what its batches' members
// found as their run's own-head hint.
struct PublicationEvaluationLog {
    std::mutex                                                  mutex;
    std::vector<SqliteStoreShadowAccess::PublicationEvaluation> entries;
};
struct BatchHintCounters {
    std::atomic<std::uint64_t> members{0};
    std::atomic<std::uint64_t> with_a_stored_hint{0};
    std::atomic<std::uint64_t> with_a_hint_one_by_one{0};
    std::atomic<std::uint64_t> stored_hint_not_one_by_one{0};
};

#endif
}  // namespace detail

struct SQLiteProgramTransitionStore::Impl {
    // First, so the opening generation is recorded before any database handle or drain thread exists.
    neograph::detail::OpenedInProcess opened;

    static constexpr std::size_t kMaxReaderSlots = 4;

    struct ReaderSlot {
        sqlite3*                                               db = nullptr;
        neograph::detail::SqliteBusyState                      busy_state;
        mutable StatementCache                                 statement_cache;
        std::unique_ptr<detail::sqlite_v3::SqliteV3Codec>      v3_codec;
        std::unique_ptr<detail::sqlite_v3::SqliteLayoutSource> v3_source;
        bool                                                   in_use                 = false;
        std::uint64_t                                          last_raw_dv            = 0;
        std::uint64_t                                          synced_epoch           = 0;
        std::uint64_t                                          pre_read_epoch         = 0;
        bool                                                   current_read_ephemeral = false;

        static bool allows_keep(const void* ctx) noexcept {
            const auto* slot = static_cast<const ReaderSlot*>(ctx);
            return slot != nullptr && !slot->current_read_ephemeral;
        }

        void close() noexcept {
            v3_source.reset();
            v3_codec.reset();
            if (db != nullptr) {
                sqlite3_trace_v2(db, 0, nullptr, nullptr);
                neograph::detail::sqlite_clear_busy_handler(db);
                unregister_statement_cache(db);
                statement_cache.clear();
                if (sqlite3_close(db) != SQLITE_OK) {
                    sqlite3_close_v2(db);
                }
                db = nullptr;
            }
        }
    };

    struct ReaderDrainGuard final {
        Impl* impl = nullptr;
        explicit ReaderDrainGuard(Impl* value) noexcept : impl(value) {}
        ~ReaderDrainGuard() {
            if (impl != nullptr) {
                {
                    std::lock_guard pool_lock(impl->reader_pool_mutex);
                    impl->readers_draining = false;
                }
                impl->reader_pool_cv.notify_all();
            }
        }
        ReaderDrainGuard(const ReaderDrainGuard&)            = delete;
        ReaderDrainGuard& operator=(const ReaderDrainGuard&) = delete;
    };

    struct ReaderSlotGuard final {
        const Impl* impl = nullptr;
        ReaderSlot* slot = nullptr;
        ReaderSlotGuard(const Impl* impl_ptr, ReaderSlot* slot_ptr) noexcept : impl(impl_ptr), slot(slot_ptr) {}
        ~ReaderSlotGuard() {
            if (impl != nullptr && slot != nullptr) impl->release_reader_slot(slot);
        }
        ReaderSlotGuard(const ReaderSlotGuard&)            = delete;
        ReaderSlotGuard& operator=(const ReaderSlotGuard&) = delete;
    };

    Impl(std::string value, Options options)
        : path(std::move(value)),
          write_format(options.write_format),
          run_record_cache(options.run_record_cache_capacity),
          own_heads(options.own_head_hint_capacity),
          generations(options.generation_cache_capacity) {}
    ~Impl() {
        {
            std::lock_guard pool_lock(reader_pool_mutex);
            for (auto& slot : reader_slots) {
                if (slot) slot->close();
                slot.reset();
            }
        }
        empty_v2_cache.invalidate();
        v3_source.reset();
        reader_codec_template.reset();
        v3_codec.reset();
        shared_v3_cache.reset();
        if (db) {
            sqlite3_trace_v2(db, 0, nullptr, nullptr);
            neograph::detail::sqlite_clear_busy_handler(db);
            unregister_statement_cache(db);
            statement_cache.clear();
            if (sqlite3_close(db) != SQLITE_OK) {
                sqlite3_close_v2(db);
            }
        }
    }

    ReaderDrainGuard drain_readers_locked() const {
        {
            std::unique_lock pool_lock(reader_pool_mutex);
            readers_draining = true;
            reader_pool_cv.wait(pool_lock, [&] {
                if (opening_readers > 0) return false;
                for (const auto& slot : reader_slots) {
                    if (slot && slot->in_use) return false;
                }
                return true;
            });
        }
        return ReaderDrainGuard{const_cast<Impl*>(this)};
    }

    void install_writer_data_version_transform() {
        v3_source->set_data_version_transform(
            [this](std::uint64_t raw_dv) noexcept -> std::optional<std::uint64_t> {
                if (raw_dv != writer_last_raw_dv) {
                    writer_last_raw_dv = raw_dv;
                    const std::uint64_t next_ep =
                        logical_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
                    empty_v2_cache.invalidate(next_ep);
                    return next_ep;
                }
                return logical_epoch_.load(std::memory_order_acquire);
            });
    }

    void install_reader_data_version_transform(ReaderSlot* slot) const {
        slot->v3_source->set_data_version_transform(
            [this, slot](std::uint64_t raw_dv) -> std::optional<std::uint64_t> {
                const std::uint64_t cur_epoch = logical_epoch_.load(std::memory_order_acquire);
                if (raw_dv == slot->last_raw_dv) {
                    if (cur_epoch == slot->synced_epoch) {
                        return cur_epoch;
                    }
                    if (cur_epoch == slot->pre_read_epoch) {
                        slot->synced_epoch = cur_epoch;
                        return cur_epoch;
                    }
                    slot->current_read_ephemeral = true;
                    return (std::uint64_t{1} << 63) |
                           ephemeral_reader_epoch_.fetch_add(1, std::memory_order_relaxed);
                }
                if (mutex.try_lock()) {
                    struct Unlock {
                        detail::StoreMutex& m;
                        ~Unlock() { m.unlock(); }
                    } unlock_guard{mutex};
                    const std::uint64_t locked_epoch = logical_epoch_.load(std::memory_order_acquire);
                    if (locked_epoch != slot->pre_read_epoch) {
                        slot->current_read_ephemeral = true;
                        return (std::uint64_t{1} << 63) |
                               ephemeral_reader_epoch_.fetch_add(1, std::memory_order_relaxed);
                    }
                    const std::uint64_t raw_dv_w = read_raw_data_version_suppressed(db);
                    if (raw_dv_w != writer_last_raw_dv) {
                        // Do NOT advance `writer_last_raw_dv` to `raw_dv_w`: `slot->db` opened its WAL snapshot before
                        // `impl_->db` read `raw_dv_w`, so an external commit may have landed between the two snapshots.
                        // Leaving `writer_last_raw_dv` unchanged forces the writer handle and any other reader slot whose
                        // own `raw_dv` later advances to observe the mismatch and mint a fresh epoch, while this slot
                        // gets a brand-new `next_ep` bound strictly to its own `raw_dv` (Read 1 keeps safely and Read 2
                        // on the same snapshot hits `next_ep`; a later snapshot on this slot has a new `raw_dv` and
                        // cannot falsely hit `next_ep`).
                        const std::uint64_t next_ep =
                            logical_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
                        empty_v2_cache.invalidate(next_ep);
                        slot->last_raw_dv  = raw_dv;
                        slot->synced_epoch = next_ep;
                        return next_ep;
                    }
                    slot->last_raw_dv  = raw_dv;
                    slot->synced_epoch = locked_epoch;
                    return locked_epoch;
                }
                const std::uint64_t seq1 = writer_verified_seq_.load(std::memory_order_acquire);
                if ((seq1 & 1u) != 0u) {
                    const std::uint64_t epoch_now = logical_epoch_.load(std::memory_order_acquire);
                    const std::uint64_t seq2      = writer_verified_seq_.load(std::memory_order_acquire);
                    if (seq2 == seq1 && epoch_now == slot->pre_read_epoch) {
                        slot->last_raw_dv  = raw_dv;
                        slot->synced_epoch = epoch_now;
                        return epoch_now;
                    }
                }
                slot->current_read_ephemeral = true;
                return (std::uint64_t{1} << 63) |
                       ephemeral_reader_epoch_.fetch_add(1, std::memory_order_relaxed);
            });
    }

    std::unique_ptr<ReaderSlot> create_reader_slot(const detail::sqlite_v3::SqliteV3Codec& template_codec,
                                                   std::uint64_t                           template_epoch,
                                                   bool                                    cache_enabled,
                                                   bool                                    trust_template_profiles_epoch) const;

    ReaderSlot* acquire_reader_slot() const {
        std::unique_lock pool_lock(reader_pool_mutex);
        for (;;) {
            reader_pool_cv.wait(pool_lock, [&] { return !readers_draining; });
            std::size_t allocated = 0;
            for (const auto& slot : reader_slots) {
                if (slot) {
                    ++allocated;
                    if (!slot->in_use) {
                        slot->in_use                 = true;
                        slot->current_read_ephemeral = false;
                        return slot.get();
                    }
                }
            }
            if (allocated + opening_readers < kMaxReaderSlots) {
                ++opening_readers;
                const auto tpl       = reader_codec_template;
                const auto tpl_epoch = reader_codec_template_epoch;
                const bool cache_on  = statement_cache_enabled;
                pool_lock.unlock();
                std::unique_ptr<ReaderSlot> created;
                try {
                    created = create_reader_slot(*tpl, tpl_epoch, cache_on, false);
                } catch (...) {
                    pool_lock.lock();
                    --opening_readers;
                    reader_pool_cv.notify_all();
                    throw;
                }
                pool_lock.lock();
                --opening_readers;
                std::size_t free_idx = kMaxReaderSlots;
                for (std::size_t i = 0; i < kMaxReaderSlots; ++i) {
                    if (!reader_slots[i]) {
                        free_idx = i;
                        break;
                    }
                }
                ReaderSlot* raw = nullptr;
                if (free_idx < kMaxReaderSlots) {
                    reader_slots[free_idx] = std::move(created);
                    raw                    = reader_slots[free_idx].get();
                }
                if (raw != nullptr && !readers_draining) {
                    raw->in_use                 = true;
                    raw->current_read_ephemeral = false;
                    reader_pool_cv.notify_all();
                    return raw;
                }
                reader_pool_cv.notify_all();
                continue;
            }
            reader_pool_cv.wait(pool_lock);
        }
    }

    void release_reader_slot(ReaderSlot* slot) const noexcept {
        {
            std::lock_guard pool_lock(reader_pool_mutex);
            if (slot != nullptr) {
                slot->current_read_ephemeral = false;
                slot->in_use                 = false;
            }
        }
        reader_pool_cv.notify_all();
    }

    template <typename Fn>
    auto with_read_context(Fn&& fn) const {
        opened.check("SQLiteProgramTransitionStore");
        const detail::ScopedStoreEntry store_entry(this);
        if (!wal_reader_pool_enabled) {
            std::lock_guard lock(mutex);
            return fn(db, *v3_codec, *v3_source);
        }
        const ReaderSlotGuard guard{this, acquire_reader_slot()};
        guard.slot->pre_read_epoch = logical_epoch_.load(std::memory_order_acquire);
        return fn(guard.slot->db, *guard.slot->v3_codec, *guard.slot->v3_source);
    }

    ProgramTransitionGcResult collect_v3_garbage(std::string_view                    owner_scope,
                                                   const ProgramTransitionGcOptions&   options,
                                                   const detail::sqlite_v3::SqliteV3GcHooks& gc_hooks) {
        opened.check("SQLiteProgramTransitionStore");
        const detail::ScopedStoreEntry store_entry(this);
        std::lock_guard                lock(mutex);
        if (write_format != detail::sqlite_v3::schema::kV3WriteFormat || !v3_codec || db == nullptr) {
            ProgramTransitionGcResult blocked;
            blocked.status = ProgramTransitionGcStatus::BlockedByLegacyWriter;
            blocked.detail = "GC blocked by live v2 writer mode on store";
            return blocked;
        }
        bool   mutated = false;
        struct MutatedResetGuard {
            Impl& impl;
            bool& mutated;
            ~MutatedResetGuard() {
                if (!mutated) return;
                const auto drain_guard = impl.drain_readers_locked();
                impl.run_record_cache.clear();
                impl.own_heads.clear();
                impl.generations.clear();
                try {
                    impl.writer_last_raw_dv = read_raw_data_version_suppressed(impl.db);
                } catch (...) {
                }
                const std::uint64_t next_epoch =
                    impl.logical_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
                impl.empty_v2_cache.invalidate(next_epoch);
                if (impl.shared_v3_cache) {
                    impl.shared_v3_cache->drop_kept_scopes();
                }
                if (impl.v3_codec) {
                    impl.v3_codec->drop_kept_scopes();
                    impl.v3_codec->set_profiles_data_version(next_epoch);
                }
                if (impl.reader_codec_template) {
                    impl.reader_codec_template->drop_kept_scopes();
                }
                if (impl.v3_source) {
                    impl.v3_source->invalidate_reencoded_cache();
                }
                std::lock_guard pool_lock(impl.reader_pool_mutex);
                for (const auto& slot : impl.reader_slots) {
                    if (!slot) continue;
                    if (slot->v3_codec) {
                        slot->v3_codec->drop_kept_scopes();
                        slot->v3_codec->set_profiles_data_version(std::nullopt);
                    }
                    if (slot->v3_source) {
                        slot->v3_source->invalidate_reencoded_cache();
                    }
                    slot->last_raw_dv  = 0;
                    slot->synced_epoch = 0;
                }
            }
        } reset_guard{*this, mutated};
        return detail::sqlite_v3::run_sqlite_v3_gc(
            db, detail::sqlite_v3::default_sqlite_v3_statements(), *v3_codec, owner_scope, options, gc_hooks, &mutated);
    }

    ProgramTransitionLegacyReencodeResult reencode_finished_v2(std::string_view                           owner_scope,
                                                           const ProgramTransitionLegacyReencodeOptions& options) {
        opened.check("SQLiteProgramTransitionStore");
        const detail::ScopedStoreEntry store_entry(this);
        std::lock_guard                lock(mutex);
        if (write_format != detail::sqlite_v3::schema::kV3WriteFormat || !v3_codec || !v3_source || db == nullptr) {
            ProgramTransitionLegacyReencodeResult blocked;
            blocked.status = ProgramTransitionLegacyReencodeStatus::RequiresCurrentWriteFormat;
            blocked.detail = "reencode_finished_legacy_sync requires store write_format == 3";
            return blocked;
        }
        bool   mutated = false;
        struct MutatedResetGuard {
            Impl& impl;
            bool& mutated;
            ~MutatedResetGuard() {
                if (!mutated) return;
                const auto drain_guard = impl.drain_readers_locked();
                impl.run_record_cache.clear();
                impl.own_heads.clear();
                impl.generations.clear();
                try {
                    impl.writer_last_raw_dv = read_raw_data_version_suppressed(impl.db);
                } catch (...) {
                }
                const std::uint64_t next_epoch =
                    impl.logical_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
                impl.empty_v2_cache.invalidate(next_epoch);
                if (impl.shared_v3_cache) {
                    impl.shared_v3_cache->drop_kept_scopes();
                }
                if (impl.v3_codec) {
                    impl.v3_codec->drop_kept_scopes();
                    impl.v3_codec->set_profiles_data_version(next_epoch);
                }
                if (impl.reader_codec_template) {
                    impl.reader_codec_template->drop_kept_scopes();
                }
                if (impl.v3_source) {
                    impl.v3_source->invalidate_reencoded_cache();
                }
                std::lock_guard pool_lock(impl.reader_pool_mutex);
                for (const auto& slot : impl.reader_slots) {
                    if (!slot) continue;
                    if (slot->v3_codec) {
                        slot->v3_codec->drop_kept_scopes();
                        slot->v3_codec->set_profiles_data_version(std::nullopt);
                    }
                    if (slot->v3_source) {
                        slot->v3_source->invalidate_reencoded_cache();
                    }
                    slot->last_raw_dv  = 0;
                    slot->synced_epoch = 0;
                }
            }
        } reset_guard{*this, mutated};
        return detail::sqlite_v3::run_sqlite_v3_reencode(
            db, detail::sqlite_v3::default_sqlite_v3_statements(), *v3_codec, *v3_source, owner_scope, options,
            &mutated, [this] {
                store_header_is_v3 = true;
                const std::uint64_t next_epoch =
                    logical_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
                empty_v2_cache.invalidate(next_epoch);
                run_record_cache.clear();
                own_heads.clear();
                generations.clear();
                v3_source->invalidate_reencoded_cache();
                if (shared_v3_cache) {
                    shared_v3_cache->drop_kept_scopes();
                }
                if (v3_codec) {
                    v3_codec->drop_kept_scopes();
                    v3_codec->set_profiles_data_version(next_epoch);
                }
            });
    }

    std::string                                               path;
    std::string                                               coordination_key;
    neograph::detail::SqliteBusyState                         busy_state;
    sqlite3*                                                  db = nullptr;
    detail::SqliteStoreShadowAccess::OpenPragmaHook           open_pragma_hook;
    std::int64_t                                              write_format = default_write_format();
    bool                                                      store_header_is_v3 = false;
    bool                                                      wal_reader_pool_enabled = false;
    detail::record_v3::CodecProfileTable                      codec_profiles;
    mutable StatementCache                                    statement_cache;
    mutable detail::RunRecordCache                            run_record_cache;
    mutable detail::OwnHeadHints                              own_heads;
    mutable detail::GenerationCache                           generations;
    mutable std::shared_ptr<detail::memory_v3::SharedV3CodecCache>      shared_v3_cache;
    mutable std::unique_ptr<detail::sqlite_v3::SqliteV3Codec>           v3_codec;
    mutable std::shared_ptr<const detail::sqlite_v3::SqliteV3Codec>     reader_codec_template;
    mutable std::uint64_t                                     reader_codec_template_epoch = 1;
    mutable std::unique_ptr<detail::sqlite_v3::SqliteLayoutSource> v3_source;
    mutable detail::sqlite_v3::EmptyV2Cache                   empty_v2_cache;
    mutable std::uint64_t                                     writer_last_raw_dv = 0;
    mutable std::atomic<std::uint64_t>                        logical_epoch_{1};
    mutable std::atomic<std::uint64_t>                        writer_verified_seq_{0};
    mutable std::atomic<std::uint64_t>                        ephemeral_reader_epoch_{1};
    mutable std::atomic<bool>                                 data_version_unavailable_{false};
    mutable std::mutex                                        reader_pool_mutex;
    mutable std::condition_variable                           reader_pool_cv;
    mutable std::array<std::unique_ptr<ReaderSlot>, kMaxReaderSlots> reader_slots;
    mutable bool                                              readers_draining = false;
    mutable std::size_t                                       opening_readers  = 0;
    bool                                                      statement_cache_enabled = true;
    mutable std::atomic<std::uint64_t>                        statement_count{0};
    // The run record cache entries the writes copied to leave the cache as it was when they do not commit: those their
    // write scopes held, since the store opened (test access).
    mutable std::atomic<std::uint64_t>                        cache_entries_copied_by_writes{0};
    mutable detail::StoreHookSlots                            hooks;
    mutable detail::StoreMutex                                mutex;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    // The preparations of publications (the checks before any state is read and the vouched text) the store made (test
    // access, the testing build only; the commit queue counts those it made on the callers' threads).
    mutable std::atomic<std::uint64_t>                        publication_preparations{0};
    mutable detail::PublicationEvaluationLog                  publication_evaluations;
    mutable detail::BatchHintCounters                         batch_hints;
#endif
    // Null without the option. The store's destructor closes it (waits for its drain) before anything else here ends.
    std::unique_ptr<detail::PublicationQueue>                 publication_queue;
};

namespace {

std::mutex& shadow_hook_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::string normalize_open_hook_key(std::string_view database_path) {
    if (database_path.empty() || database_path.front() == ':' ||
        database_path.rfind("file:", 0) == 0) {
        return std::string(database_path);
    }
    std::error_code ec;
    const std::filesystem::path fs_path(database_path);
    auto canonical = std::filesystem::weakly_canonical(fs_path, ec);
    if (!ec) return canonical.generic_string();
    auto abs = std::filesystem::absolute(fs_path, ec);
    if (!ec) return abs.lexically_normal().generic_string();
    return fs_path.lexically_normal().generic_string();
}

std::map<std::string, detail::SqliteStoreShadowAccess::OpenPragmaHook, std::less<>>&
open_pragma_hook_slots() {
    static std::map<std::string, detail::SqliteStoreShadowAccess::OpenPragmaHook, std::less<>> slots;
    return slots;
}

std::map<std::string, detail::SqliteStoreShadowAccess::OpenConfigHook, std::less<>>&
open_config_hook_slots() {
    static std::map<std::string, detail::SqliteStoreShadowAccess::OpenConfigHook, std::less<>> slots;
    return slots;
}

template <typename HookMap>
typename HookMap::mapped_type take_path_hook(HookMap& slots, std::string_view database_path) {
    const auto      key = normalize_open_hook_key(database_path);
    std::lock_guard lock(shadow_hook_mutex());
    const auto      it = slots.find(key);
    if (it == slots.end()) return {};
    auto hook = std::move(it->second);
    slots.erase(it);
    return hook;
}

void inject_v3_fault(detail::StoreHookSlots& hooks, ProgramTransitionFaultPoint point) {
    bool fire = false;
    {
        std::lock_guard lock(hooks.mutex);
        if (hooks.armed_v3_fault == point) {
            hooks.armed_v3_fault.reset();
            fire = true;
        }
    }
    if (fire) throw ProgramTransitionInjectedFault(point);
}

// `end_transaction`: a single write rolls its transaction back before it throws; a member of a batch leaves the batch's
// transaction open and is rolled back to its own savepoint by the batch.
void guard_stream_layout(Transaction&                       tx,
                         detail::sqlite_v3::SqliteStreamLayout layout,
                         bool                                  writing_v3,
                         std::string_view                      stream_kind,
                         std::string_view                      stream_id,
                         bool                                  end_transaction = true) {
    using detail::sqlite_v3::SqliteStreamLayout;
    using detail::sqlite_v3::SqliteV3Error;
    using detail::sqlite_v3::SqliteV3ErrorReason;
    if (!writing_v3 &&
        (layout == SqliteStreamLayout::V3 || layout == SqliteStreamLayout::V3Seeded)) {
        if (end_transaction) tx.rollback();
        throw SqliteV3Error(SqliteV3ErrorReason::V3StreamUnderWriteFormat2,
                            "SQLite write_format " +
                                std::to_string(detail::sqlite_v3::schema::kV2WriteFormat) +
                                " cannot target v3 " + std::string(stream_kind) +
                                " stream: " + std::string(stream_id));
    }
}

class ScopedRefReadObserverSuppression final {
public:
    ScopedRefReadObserverSuppression(detail::sqlite_v3::SqliteLayoutSource& source, bool enabled) noexcept
        : source_(source), previous_(source_.set_ref_read_observer_enabled(enabled)) {}

    ~ScopedRefReadObserverSuppression() noexcept { (void)source_.set_ref_read_observer_enabled(previous_); }

    ScopedRefReadObserverSuppression(const ScopedRefReadObserverSuppression&)            = delete;
    ScopedRefReadObserverSuppression& operator=(const ScopedRefReadObserverSuppression&) = delete;

private:
    detail::sqlite_v3::SqliteLayoutSource& source_;
    bool                                   previous_ = true;
};

void guard_v2_run_associated_lineages(sqlite3*                               db,
                                    detail::sqlite_v3::SqliteLayoutSource& v3_source,
                                    Transaction&                           tx,
                                    std::string_view                       owner_scope,
                                    std::string_view                       run_id) {
    const std::string default_lid = program_run_lineage_id(owner_scope, run_id);
    guard_stream_layout(tx, detail::sqlite_v3::route_lineage_stream(db, v3_source, owner_scope, default_lid),
                        false, "lineage", default_lid);

    const auto v2_lin = load_run_lineage_and_head(db, owner_scope, run_id);
    if (v2_lin.id && *v2_lin.id != default_lid) {
        guard_stream_layout(
            tx, detail::sqlite_v3::route_lineage_stream(db, v3_source, owner_scope, *v2_lin.id), false,
            "lineage", *v2_lin.id);
    }

    if (const auto owner_ord = v3_source.find_owner(owner_scope)) {
        if (const auto run_ord = v3_source.find_run(*owner_ord, run_id)) {
            if (const auto lin_ord = v3_source.run_lineage(*run_ord)) {
                if (const auto v3_lid = detail::sqlite_v3::lookup_lineage_id_by_ordinal(db, *lin_ord)) {
                    if (*v3_lid != default_lid && (!v2_lin.id || *v3_lid != *v2_lin.id)) {
                        guard_stream_layout(
                            tx,
                            detail::sqlite_v3::route_lineage_stream(db, v3_source, owner_scope, *v3_lid),
                            false, "lineage", *v3_lid);
                    }
                }
            }
        }
    }
}

void guard_v2_publication_streams(sqlite3*                                       db,
                                  detail::sqlite_v3::SqliteLayoutSource&         v3_source,
                                  Transaction&                                   tx,
                                  std::string_view                               owner_scope,
                                  std::string_view                               run_id,
                                  std::string_view                               logical_run_id,
                                  const detail::transition::PublicationLockPlan& lock_plan) {
    const ScopedRefReadObserverSuppression suppress(v3_source, false);
    for (const auto& lid : lock_plan.lineage_ids) {
        guard_stream_layout(tx, detail::sqlite_v3::route_lineage_stream(db, v3_source, owner_scope, lid),
                            false, "lineage", lid);
    }
    guard_v2_run_associated_lineages(db, v3_source, tx, owner_scope, run_id);
    if (!logical_run_id.empty() && logical_run_id != run_id) {
        guard_v2_run_associated_lineages(db, v3_source, tx, owner_scope, logical_run_id);
    }
    for (const auto& rid : lock_plan.run_ids) {
        guard_stream_layout(tx, detail::sqlite_v3::route_run_stream(db, v3_source, owner_scope, rid),
                            false, "run", rid);
    }
    for (const auto& pid : lock_plan.relation_parent_ids) {
        guard_stream_layout(tx, detail::sqlite_v3::route_relation_stream(db, v3_source, owner_scope, pid),
                            false, "relation", pid);
    }
    for (const auto& [pid, cid] : lock_plan.relation_rows) {
        guard_stream_layout(tx, detail::sqlite_v3::route_relation_stream(db, v3_source, owner_scope, pid),
                            false, "relation", pid);
        if (!cid.empty()) {
            guard_stream_layout(tx, detail::sqlite_v3::route_run_stream(db, v3_source, owner_scope, cid),
                                false, "run", cid);
            guard_v2_run_associated_lineages(db, v3_source, tx, owner_scope, cid);
        }
    }
    guard_stream_layout(tx, detail::sqlite_v3::route_relation_stream(db, v3_source, owner_scope, run_id),
                        false, "relation", run_id);
}

inline constexpr std::uint64_t kStoreLayoutSerial = 1;

using detail::sqlite_v3::SeededSqliteV3LayoutSource;

ProgramTransitionFaultPoint map_sqlite_write_step(detail::sqlite_v3::SqliteWriteStep step) noexcept {
    using detail::sqlite_v3::SqliteWriteStep;
    switch (step) {
        case SqliteWriteStep::AfterRunSegment:
            return ProgramTransitionFaultPoint::AfterRunSegment;
        case SqliteWriteStep::AfterLineageSegment:
            return ProgramTransitionFaultPoint::AfterLineageSegment;
        case SqliteWriteStep::AfterRelationSegment:
            return ProgramTransitionFaultPoint::AfterRelationSegment;
        case SqliteWriteStep::AfterIndexRows:
            return ProgramTransitionFaultPoint::AfterIndexRows;
        case SqliteWriteStep::AfterRunRefMove:
            return ProgramTransitionFaultPoint::AfterRunRefMove;
        case SqliteWriteStep::AfterLineageRefMove:
            return ProgramTransitionFaultPoint::AfterLineageRefMove;
        case SqliteWriteStep::AfterRelationRefMove:
            return ProgramTransitionFaultPoint::AfterRelationRefMove;
        case SqliteWriteStep::BeforeCommit:
            return ProgramTransitionFaultPoint::BeforeCommit;
    }
    return ProgramTransitionFaultPoint::BeforeCommit;
}

// Tracks the writer's verified WAL external data_version window via a seqlock while the store mutex and an active
// `Transaction` (`BEGIN IMMEDIATE`) serialize writers in SQLite WAL mode. Odd sequence values certify that no external
// connection can commit and that `writer_last_raw_dv` and `logical_epoch` are already synchronized with `db`'s current
// WAL snapshot; `leave()` clears odd -> even before COMMIT or ROLLBACK releases the write lock.
class VerifiedWalWriteGuard final {
public:
    VerifiedWalWriteGuard(sqlite3*                         db,
                          detail::sqlite_v3::EmptyV2Cache& empty_v2_cache,
                          std::uint64_t&                   writer_last_raw_dv,
                          std::atomic<std::uint64_t>&      logical_epoch,
                          std::atomic<std::uint64_t>&      writer_verified_seq,
                          bool                             enabled = true)
        : db_(db),
          empty_v2_cache_(empty_v2_cache),
          writer_last_raw_dv_(writer_last_raw_dv),
          logical_epoch_(logical_epoch),
          writer_verified_seq_(writer_verified_seq),
          enabled_(enabled) {
        if (enabled_) enter();
    }

    ~VerifiedWalWriteGuard() noexcept {
        leave();
    }

    void enter() {
        if (!enabled_ || armed_) return;
        std::uint64_t raw_dv_w = 0;
        try {
            raw_dv_w = read_raw_data_version_suppressed(db_);
        } catch (const detail::sqlite_v3::SqliteV3Error& e) {
            if (e.reason() == detail::sqlite_v3::SqliteV3ErrorReason::DataVersionUnavailable) return;
            throw;
        }
        if (raw_dv_w != writer_last_raw_dv_) {
            writer_last_raw_dv_ = raw_dv_w;
            const std::uint64_t next_ep =
                logical_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
            empty_v2_cache_.invalidate(next_ep);
        }
        writer_verified_seq_.fetch_add(1, std::memory_order_release);
        armed_ = true;
    }

    void leave() noexcept {
        if (!armed_) return;
        writer_verified_seq_.fetch_add(1, std::memory_order_release);
        armed_ = false;
    }

    VerifiedWalWriteGuard(const VerifiedWalWriteGuard&)            = delete;
    VerifiedWalWriteGuard& operator=(const VerifiedWalWriteGuard&) = delete;

private:
    sqlite3*                         db_;
    detail::sqlite_v3::EmptyV2Cache& empty_v2_cache_;
    std::uint64_t&                   writer_last_raw_dv_;
    std::atomic<std::uint64_t>&      logical_epoch_;
    std::atomic<std::uint64_t>&      writer_verified_seq_;
    bool                             enabled_ = false;
    bool                             armed_   = false;
};

detail::sqlite_v3::SqliteWriteOptions make_v3_write_options(
    detail::StoreHookSlots&                  hooks,
    Transaction&                             tx,
    const detail::memory_v3::V3LayoutSource* seeded_layout,
    bool                                     raise_store_write_format,
    std::function<void()>                    member_rollback = {},
    VerifiedWalWriteGuard*                   wal_guard       = nullptr) {
    detail::sqlite_v3::SqliteWriteOptions opts;
    opts.manage_transaction       = false;
    opts.rely_on_sql_cas          = true;
    opts.raise_store_write_format = raise_store_write_format;
    opts.seeded_layout            = seeded_layout;
    {
        std::lock_guard lock(hooks.mutex);
        opts.force_zero_row_cas    = std::exchange(hooks.force_next_cas_zero_rows, false);
        opts.before_cas            = std::exchange(hooks.next_before_cas, nullptr);
        opts.before_read_set_check = std::exchange(hooks.next_before_read_set_check, nullptr);
    }
    // A member of a batch is rolled back to its savepoint; a single write rolls its transaction back.
    if (member_rollback)
        opts.rollback_transaction = std::move(member_rollback);
    else
        opts.rollback_transaction = [&tx, wal_guard] {
            if (wal_guard != nullptr) wal_guard->leave();
            tx.rollback();
        };
    opts.on_step              = [&hooks](detail::sqlite_v3::SqliteWriteStep step) {
        inject_v3_fault(hooks, map_sqlite_write_step(step));
    };
    return opts;
}

class StageCommitRecorder final {
public:
    StageCommitRecorder(detail::StoreHookSlots& hooks, const detail::sqlite_v3::SqliteStage& stage)
        : hooks_(hooks), stage_(stage) {
        std::lock_guard lock(hooks_.mutex);
        hooks_.last_stage_committed.reset();
    }
    ~StageCommitRecorder() {
        std::lock_guard lock(hooks_.mutex);
        hooks_.last_stage_committed = stage_.committed();
    }

private:
    detail::StoreHookSlots&               hooks_;
    const detail::sqlite_v3::SqliteStage& stage_;
};

detail::sqlite_v3::SqliteCommitResult execute_v3_staged_write(
    sqlite3*                                 db,
    detail::StoreHookSlots&                  hooks,
    Transaction&                             tx,
    detail::sqlite_v3::SqliteStage&          stage,
    detail::memory_v3::WritePlan&            write_plan,
    const detail::memory_v3::V3LayoutSource* seeded_layout,
    bool                                     raise_store_write_format,
    std::function<void()>                    member_rollback = {},
    VerifiedWalWriteGuard*                   wal_guard       = nullptr) {
    inject_v3_fault(hooks, ProgramTransitionFaultPoint::AfterEncode);
    detail::SqliteStoreShadowAccess::WritePlanHook plan_hook;
    {
        std::lock_guard lock(hooks.mutex);
        plan_hook = std::exchange(hooks.next_write_plan, nullptr);
    }
    if (plan_hook) {
        plan_hook(write_plan);
    }
    detail::SqliteStoreShadowAccess::BarrierHook barrier_hook;
    {
        std::lock_guard lock(hooks.mutex);
        barrier_hook = std::exchange(hooks.next_after_plan_barrier, nullptr);
    }
    const bool used_barrier = static_cast<bool>(barrier_hook);
    // The seam ends and begins the transaction again: a batch's members share theirs.
    if (barrier_hook && member_rollback)
        throw std::logic_error("SQLite v3 store: the after-plan barrier hook cannot run inside a publication batch");
    if (barrier_hook) {
        if (wal_guard != nullptr) wal_guard->leave();
        tx.rollback();
        barrier_hook();
        tx.begin_immediate();
        if (wal_guard != nullptr) wal_guard->enter();
    }
    detail::memory_v3::apply_v3_write_plan(stage, write_plan);
    detail::SqliteStoreShadowAccess::StageHook stage_hook;
    {
        std::lock_guard lock(hooks.mutex);
        stage_hook = std::exchange(hooks.next_stage, nullptr);
    }
    if (stage_hook) {
        stage_hook(stage);
    }
    return detail::sqlite_v3::commit_sqlite_stage(
        db, stage,
        make_v3_write_options(hooks, tx, used_barrier ? nullptr : seeded_layout,
                              used_barrier ? true : raise_store_write_format, std::move(member_rollback),
                              wal_guard));
}

void apply_and_verify_foreign_keys(sqlite3*                                               db,
                                   const detail::SqliteStoreShadowAccess::OpenPragmaHook& hook) {
    detail::sqlite_v3::apply_and_verify_sqlite_foreign_keys(db, hook);
}

}  // namespace

std::unique_ptr<SQLiteProgramTransitionStore::Impl::ReaderSlot>
SQLiteProgramTransitionStore::Impl::create_reader_slot(
    const detail::sqlite_v3::SqliteV3Codec& template_codec,
    std::uint64_t                           template_epoch,
    bool                                    cache_enabled,
    bool                                    trust_template_profiles_epoch) const {
    auto slot = std::make_unique<ReaderSlot>();
    try {
        const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX;
        if (sqlite3_open_v2(path.c_str(), &slot->db, flags, nullptr) != SQLITE_OK) {
            throw_sqlite(slot->db, "SQLite reader open");
        }
        if (neograph::detail::sqlite_install_subms_busy_handler(
                slot->db, &slot->busy_state, std::chrono::milliseconds(30000)) != SQLITE_OK) {
            throw_sqlite(slot->db, "SQLite configure reader busy timeout");
        }
#ifdef SQLITE_DBCONFIG_ENABLE_QPSG
        // Keep query plans stable across bound parameter values so SQLite
        // builds with STAT4 or small-int reprepare masks do not recompile
        // cached statements after sqlite3_clear_bindings() / sqlite3_bind_*().
        (void)sqlite3_db_config(slot->db, SQLITE_DBCONFIG_ENABLE_QPSG, 1, nullptr);
#endif
        exec(slot->db, "PRAGMA temp_store = MEMORY;");
        apply_and_verify_foreign_keys(slot->db, open_pragma_hook);
        exec(slot->db, "PRAGMA query_only = ON;");
        exec(slot->db, "PRAGMA cache_size = -2048;");
        if (cache_enabled) {
            register_statement_cache(slot->db, &slot->statement_cache);
        }
        slot->v3_codec = std::make_unique<detail::sqlite_v3::SqliteV3Codec>(
            slot->db, template_codec, template_epoch, &ReaderSlot::allows_keep, slot.get());
        slot->v3_codec->reload_profiles();
        if (!trust_template_profiles_epoch) {
            slot->v3_codec->set_profiles_data_version(std::nullopt);
        }
        empty_v2_cache.warm_statement(slot->db);
        slot->v3_source = std::make_unique<detail::sqlite_v3::SqliteLayoutSource>(
            slot->db, kStoreLayoutSerial);
        slot->v3_source->set_data_version_unavailable(data_version_unavailable_.load(std::memory_order_relaxed));
        detail::sqlite_v3::SqliteLayoutSource::RefReadObserver obs;
        {
            std::lock_guard hooks_lock(hooks.mutex);
            obs = hooks.ref_read_observer;
        }
        if (obs) {
            slot->v3_source->set_ref_read_observer(std::move(obs));
        }
        install_reader_data_version_transform(slot.get());
        // Leave last_raw_dv/synced_epoch unset (0) so every reader slot reconciles its first read
        // against writer_last_raw_dv on impl_->db rather than binding a later snapshot's raw data_version
        // to an already-populated cache/epoch.
        slot->last_raw_dv  = 0;
        slot->synced_epoch = 0;
        install_statement_counter_trace(slot->db, &statement_count);
    } catch (...) {
        slot->close();
        throw;
    }
    return slot;
}

namespace detail {

namespace {

class LockedMixedTransitionReads final : public transition::TransitionReads {
public:
    LockedMixedTransitionReads(const void*                                  store_id,
                               const neograph::detail::OpenedInProcess&     opened,
                               StoreMutex&                                  mutex,
                               sqlite3*                                     db,
                               std::string                                  owner_scope,
                               detail::RunRecordCache*                      run_record_cache,
                               detail::GenerationCache*                     generations,
                               detail::sqlite_v3::SqliteV3Codec&            v3_codec,
                               const detail::sqlite_v3::SqliteLayoutSource& v3_source)
        : store_id_(store_id),
          opened_(opened),
          mutex_(mutex),
          owner_scope_(std::move(owner_scope)),
          v2_(db, owner_scope_, run_record_cache, generations),
          mixed_(db, owner_scope_, v2_, v3_codec, v3_source) {}

    std::optional<GraphMigrationCapsule> graph_migration_capsule(
        std::string_view run_id, std::string_view lineage_head_id) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return mixed_.graph_migration_capsule(run_id, lineage_head_id);
    }

    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return mixed_.effect_id_published(run_id, effect_id);
    }

    transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(
        std::string_view run_id) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(
            std::vector<ProgramJavaScriptCommandJournalEntry>(mixed_.command_log(run_id).get()));
    }

    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view run_id) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return mixed_.latest_command(run_id);
    }

    std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock lock) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return mixed_.run_record(run_id, lock);
    }

    std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock lock) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return mixed_.lineage_head(lineage_id, lock);
    }

    std::optional<ProgramRunGeneration> generation(std::string_view lineage_id, std::uint64_t ordinal) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return mixed_.generation(lineage_id, ordinal);
    }

    std::optional<std::string> run_lineage_id(std::string_view run_id) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return mixed_.run_lineage_id(run_id);
    }

    transition::Borrowed<std::vector<ProgramContextPublication>> context_history(std::string_view run_id) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return transition::Borrowed<std::vector<ProgramContextPublication>>(
            std::vector<ProgramContextPublication>(mixed_.context_history(run_id).get()));
    }

    detail::transition::TransitionReads::LatestContextPublication latest_context_publication(std::string_view run_id) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return mixed_.latest_context_publication(run_id);
    }

    bool context_history_is_intact(const std::vector<ProgramContextPublication>& history) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return mixed_.context_history_is_intact(history);
    }

    transition::Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(std::string_view run_id) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return transition::Borrowed<std::vector<ProgramChildSynthesisRecord>>(
            std::vector<ProgramChildSynthesisRecord>(mixed_.synthesis_heads(run_id).get()));
    }

    transition::Borrowed<std::vector<HookOutboxEntry>> hook_heads(
        std::string_view run_id, const ProgramRunRecord& run) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return transition::Borrowed<std::vector<HookOutboxEntry>>(
            std::vector<HookOutboxEntry>(mixed_.hook_heads(run_id, run).get()));
    }

    std::optional<HookOutboxEntry> hook_head_for_invocation(
        std::string_view run_id, std::string_view invocation_id, const ProgramRunRecord& run) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return mixed_.hook_head_for_invocation(run_id, invocation_id, run);
    }

    std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock lock) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return mixed_.journal_record(run_id, lock);
    }

    std::optional<ProgramChildRelationHead> relation_head(std::string_view parent_run_id, Lock lock) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return mixed_.relation_head(parent_run_id, lock);
    }

    std::optional<ProgramChildRelation> relation_row(
        std::string_view parent_run_id, std::string_view child_run_id, Lock lock) override {
        opened_.check("SQLiteProgramTransitionStore");
        const ScopedStoreEntry entry(store_id_);
        std::lock_guard        lock_guard(mutex_);
        return mixed_.relation_row(parent_run_id, child_run_id, lock);
    }

private:
    const void*                              store_id_ = nullptr;
    const neograph::detail::OpenedInProcess& opened_;
    StoreMutex&                              mutex_;
    std::string                         owner_scope_;
    SqliteReads                         v2_;
    detail::sqlite_v3::SqliteMixedReads mixed_;
};

}  // namespace

void SqliteStoreShadowAccess::set_next_open_pragma_hook(std::string_view database_path,
                                                         OpenPragmaHook   hook) {
    const auto      key = normalize_open_hook_key(database_path);
    std::lock_guard lock(shadow_hook_mutex());
    if (hook) {
        open_pragma_hook_slots()[key] = std::move(hook);
    } else {
        open_pragma_hook_slots().erase(key);
    }
}

void SqliteStoreShadowAccess::clear_open_hooks(std::string_view database_path) noexcept {
    try {
        const auto      key = normalize_open_hook_key(database_path);
        std::lock_guard lock(shadow_hook_mutex());
        open_pragma_hook_slots().erase(key);
        open_config_hook_slots().erase(key);
    } catch (...) {
    }
}

void SqliteStoreShadowAccess::register_writer_generation(sqlite3* db) {
    register_writer_generation_function(db);
}

sqlite3* SqliteStoreShadowAccess::database_handle(const SQLiteProgramTransitionStore& store) noexcept {
    return store.impl_ ? store.impl_->db : nullptr;
}

sqlite3* SqliteStoreShadowAccess::reader_database_handle(const SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_ || !store.impl_->wal_reader_pool_enabled) return nullptr;
    std::lock_guard lock(store.impl_->reader_pool_mutex);
    return store.impl_->reader_slots[0] ? store.impl_->reader_slots[0]->db : nullptr;
}

std::unique_ptr<transition::TransitionReads> SqliteStoreShadowAccess::make_transition_reads(
    const SQLiteProgramTransitionStore& store,
    std::string_view                    owner_scope) {
    if (!store.impl_ || !store.impl_->db || !store.impl_->v3_codec || !store.impl_->v3_source) {
        throw std::invalid_argument("SQLite store is not initialized for TransitionReads");
    }
    return std::make_unique<LockedMixedTransitionReads>(
        store.impl_.get(), store.impl_->opened, store.impl_->mutex, store.impl_->db, std::string(owner_scope),
        &store.impl_->run_record_cache, &store.impl_->generations, *store.impl_->v3_codec,
        *store.impl_->v3_source);
}

void SqliteStoreShadowAccess::arm_v3_fault(SQLiteProgramTransitionStore& store,
                                           ProgramTransitionFaultPoint   point) {
    if (!store.impl_) return;
    std::lock_guard lock(store.impl_->hooks.mutex);
    store.impl_->hooks.armed_v3_fault = point;
}

void SqliteStoreShadowAccess::clear_v3_faults(SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_) return;
    std::lock_guard lock(store.impl_->hooks.mutex);
    store.impl_->hooks.armed_v3_fault.reset();
}

bool SqliteStoreShadowAccess::has_armed_v3_fault(const SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_) return false;
    std::lock_guard lock(store.impl_->hooks.mutex);
    return store.impl_->hooks.armed_v3_fault.has_value();
}

void SqliteStoreShadowAccess::set_lock_order_observer(SQLiteProgramTransitionStore& store,
                                                      LockOrderHook                 hook) {
    if (!store.impl_ || !store.impl_->v3_source) return;
    if (!hook) {
        clear_lock_order_observer(store);
        return;
    }
    sqlite_v3::SqliteLayoutSource::RefReadObserver obs =
        [hook = std::move(hook)](const sqlite_v3::SqliteLayoutSource::RefReadObservation& obs) {
            LockedRefKind kind = LockedRefKind::Run;
            switch (obs.kind) {
                case sqlite_v3::SqliteLayoutSource::RefReadKind::Lineage:
                    kind = LockedRefKind::Lineage;
                    break;
                case sqlite_v3::SqliteLayoutSource::RefReadKind::Run:
                    kind = LockedRefKind::Run;
                    break;
                case sqlite_v3::SqliteLayoutSource::RefReadKind::RelationParent:
                    kind = LockedRefKind::RelationParent;
                    break;
                case sqlite_v3::SqliteLayoutSource::RefReadKind::RelationRow:
                    kind = LockedRefKind::RelationRow;
                    break;
            }
            hook(LockedRefObservation{kind, obs.owner_scope, obs.key, obs.secondary_key, obs.sequence, obs.fence,
                                      obs.head_id, obs.in_transaction});
        };
    {
        std::lock_guard hooks_lock(store.impl_->hooks.mutex);
        store.impl_->hooks.ref_read_observer = obs;
    }
    store.impl_->v3_source->set_ref_read_observer(obs);
    std::lock_guard pool_lock(store.impl_->reader_pool_mutex);
    for (const auto& slot : store.impl_->reader_slots) {
        if (slot && slot->v3_source) {
            slot->v3_source->set_ref_read_observer(obs);
        }
    }
}

void SqliteStoreShadowAccess::clear_lock_order_observer(SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_ || !store.impl_->v3_source) return;
    {
        std::lock_guard hooks_lock(store.impl_->hooks.mutex);
        store.impl_->hooks.ref_read_observer = nullptr;
    }
    store.impl_->v3_source->clear_ref_read_observer();
    std::lock_guard pool_lock(store.impl_->reader_pool_mutex);
    for (const auto& slot : store.impl_->reader_slots) {
        if (slot && slot->v3_source) {
            slot->v3_source->clear_ref_read_observer();
        }
    }
}

void SqliteStoreShadowAccess::set_next_before_read_set_check_hook(SQLiteProgramTransitionStore& store,
                                                                   WriteDbHook                   hook) {
    if (!store.impl_) return;
    std::lock_guard lock(store.impl_->hooks.mutex);
    store.impl_->hooks.next_before_read_set_check = std::move(hook);
}

void SqliteStoreShadowAccess::set_next_before_cas_hook(SQLiteProgramTransitionStore& store,
                                                        WriteDbHook                   hook) {
    if (!store.impl_) return;
    std::lock_guard lock(store.impl_->hooks.mutex);
    store.impl_->hooks.next_before_cas = std::move(hook);
}

void SqliteStoreShadowAccess::set_next_write_plan_hook(SQLiteProgramTransitionStore& store,
                                                       WritePlanHook                 hook) {
    if (!store.impl_) return;
    std::lock_guard lock(store.impl_->hooks.mutex);
    store.impl_->hooks.next_write_plan = std::move(hook);
}

void SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(SQLiteProgramTransitionStore& store,
                                                               BarrierHook                   hook) {
    if (!store.impl_) return;
    std::lock_guard lock(store.impl_->hooks.mutex);
    store.impl_->hooks.next_after_plan_barrier = std::move(hook);
}

void SqliteStoreShadowAccess::set_next_open_configuration_hook(std::string_view database_path,
                                                                OpenConfigHook   hook) {
    const auto      key = normalize_open_hook_key(database_path);
    std::lock_guard lock(shadow_hook_mutex());
    if (hook) {
        open_config_hook_slots()[key] = std::move(hook);
    } else {
        open_config_hook_slots().erase(key);
    }
}

void SqliteStoreShadowAccess::set_next_stage_hook(SQLiteProgramTransitionStore& store,
                                                  StageHook                     hook) {
    if (!store.impl_) return;
    std::lock_guard lock(store.impl_->hooks.mutex);
    store.impl_->hooks.next_stage = std::move(hook);
}

std::optional<bool> SqliteStoreShadowAccess::last_stage_committed(
    const SQLiteProgramTransitionStore& store) {
    if (!store.impl_) return std::nullopt;
    std::lock_guard lock(store.impl_->hooks.mutex);
    return store.impl_->hooks.last_stage_committed;
}

void SqliteStoreShadowAccess::reconfigure_write_codec(
    SQLiteProgramTransitionStore&   store,
    const record_v3::Configuration& configuration,
    bool                            register_write_profile) {
    if (!store.impl_) return;
    std::lock_guard lock(store.impl_->mutex);
    const auto      drain_guard = store.impl_->drain_readers_locked();
    // The statements prepared under the old codec's use of the connection are dropped with it.
    store.impl_->statement_cache.clear();
    const std::uint64_t raw_dv_before = read_raw_data_version_suppressed(store.impl_->db);
    store.impl_->writer_last_raw_dv   = raw_dv_before;
    const std::uint64_t next_epoch =
        store.impl_->logical_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
    store.impl_->empty_v2_cache.invalidate(next_epoch);
    if (store.impl_->shared_v3_cache) {
        store.impl_->shared_v3_cache->drop_kept_scopes();
    }
    store.impl_->shared_v3_cache = std::make_shared<memory_v3::SharedV3CodecCache>(
        memory_v3::checked_kept_scope_options(configuration));
    store.impl_->v3_codec = std::make_unique<sqlite_v3::SqliteV3Codec>(
        store.impl_->db, configuration, register_write_profile, sqlite_v3::default_sqlite_v3_statements(),
        store.impl_->shared_v3_cache);
    store.impl_->v3_codec->set_profiles_data_version(next_epoch);
    store.impl_->reader_codec_template = std::make_shared<sqlite_v3::SqliteV3Codec>(
        store.impl_->db, *store.impl_->v3_codec, next_epoch);
    store.impl_->reader_codec_template_epoch = next_epoch;
    std::lock_guard pool_lock(store.impl_->reader_pool_mutex);
    for (const auto& slot : store.impl_->reader_slots) {
        if (!slot || slot->db == nullptr) continue;
        slot->statement_cache.clear();
        slot->v3_codec = std::make_unique<sqlite_v3::SqliteV3Codec>(
            slot->db, *store.impl_->reader_codec_template, next_epoch,
            &SQLiteProgramTransitionStore::Impl::ReaderSlot::allows_keep, slot.get());
        slot->last_raw_dv  = 0;
        slot->synced_epoch = 0;
    }
}

void SqliteStoreShadowAccess::force_next_cas_zero_rows(SQLiteProgramTransitionStore& store,
                                                       bool                          force) noexcept {
    if (!store.impl_) return;
    std::lock_guard lock(store.impl_->hooks.mutex);
    store.impl_->hooks.force_next_cas_zero_rows = force;
}

void SqliteStoreShadowAccess::arm_next_kept_map_bad_alloc(SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_ || !store.impl_->v3_codec) return;
    memory_v3::arm_v3_kept_map_bad_alloc(store.impl_->v3_codec->env());
}

void SqliteStoreShadowAccess::set_data_version_unavailable(SQLiteProgramTransitionStore& store,
                                                           bool                          unavailable) noexcept {
    if (!store.impl_ || !store.impl_->v3_source) return;
    store.impl_->data_version_unavailable_.store(unavailable, std::memory_order_relaxed);
    store.impl_->v3_source->set_data_version_unavailable(unavailable);
    std::lock_guard pool_lock(store.impl_->reader_pool_mutex);
    for (const auto& slot : store.impl_->reader_slots) {
        if (slot && slot->v3_source) {
            slot->v3_source->set_data_version_unavailable(unavailable);
        }
    }
}

sqlite_v3::StatementCacheStats SqliteStoreShadowAccess::statement_cache_stats(
    const SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_) return {};
    sqlite_v3::StatementCacheStats total = store.impl_->statement_cache.stats();
    std::lock_guard                pool_lock(store.impl_->reader_pool_mutex);
    for (const auto& slot : store.impl_->reader_slots) {
        if (!slot) continue;
        const auto s = slot->statement_cache.stats();
        total.prepares += s.prepares;
        total.idle     += s.idle;
        total.texts    += s.texts;
    }
    return total;
}

void SqliteStoreShadowAccess::reset_statement_prepare_count(
    const SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_) return;
    store.impl_->statement_cache.reset_prepare_count();
    std::lock_guard pool_lock(store.impl_->reader_pool_mutex);
    for (const auto& slot : store.impl_->reader_slots) {
        if (slot) slot->statement_cache.reset_prepare_count();
    }
}

void SqliteStoreShadowAccess::set_statement_cache_enabled(SQLiteProgramTransitionStore& store, bool enabled) {
    if (!store.impl_) return;
    std::lock_guard lock(store.impl_->mutex);
    const auto      drain_guard          = store.impl_->drain_readers_locked();
    store.impl_->statement_cache_enabled = enabled;
    if (enabled) {
        sqlite_v3::register_statement_cache(store.impl_->db, &store.impl_->statement_cache);
    } else {
        sqlite_v3::unregister_statement_cache(store.impl_->db);
        store.impl_->statement_cache.clear();
    }
    std::lock_guard pool_lock(store.impl_->reader_pool_mutex);
    for (const auto& slot : store.impl_->reader_slots) {
        if (!slot || slot->db == nullptr) continue;
        if (enabled) {
            sqlite_v3::register_statement_cache(slot->db, &slot->statement_cache);
        } else {
            sqlite_v3::unregister_statement_cache(slot->db);
            slot->statement_cache.clear();
        }
    }
}

bool SqliteStoreShadowAccess::has_publication_queue(const SQLiteProgramTransitionStore& store) noexcept {
    return store.impl_ && store.impl_->publication_queue != nullptr;
}

bool SqliteStoreShadowAccess::supports_runtime_batching(const SQLiteProgramTransitionStore& store) noexcept {
#if !NEOGRAPH_BUILD_THREADS
    (void)store;
    return false;
#else
    return store.impl_ && store.impl_->write_format == sqlite_v3::schema::kV3WriteFormat &&
           store.impl_->publication_queue == nullptr;
#endif
}

namespace {

bool sqlite_runtime_batch_eligible(const ProgramTransitionStore& store) noexcept {
    const auto* sqlite = dynamic_cast<const SQLiteProgramTransitionStore*>(&store);
    return sqlite != nullptr && SqliteStoreShadowAccess::supports_runtime_batching(*sqlite);
}

const bool kRegisteredSqliteRuntimeBatchCheck = [] {
    register_sqlite_runtime_batch_check(&sqlite_runtime_batch_eligible);
    return true;
}();

}  // namespace

PublicationQueue& SqliteStoreShadowAccess::publication_queue(SQLiteProgramTransitionStore& store) {
    if (!store.impl_ || !store.impl_->publication_queue)
        throw std::logic_error("SQLite transition store: no commit queue");
    return *store.impl_->publication_queue;
}

#if defined(NEOGRAPH_PROGRAM_TESTING)
std::uint64_t SqliteStoreShadowAccess::publication_preparations(const SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_) return 0;
    return store.impl_->publication_preparations.load(std::memory_order_relaxed) +
           (store.impl_->publication_queue ? store.impl_->publication_queue->preparations() : 0);
}

std::vector<SqliteStoreShadowAccess::PublicationEvaluation> SqliteStoreShadowAccess::publication_evaluations(
    const SQLiteProgramTransitionStore& store) {
    if (!store.impl_) return {};
    std::lock_guard lock(store.impl_->publication_evaluations.mutex);
    return store.impl_->publication_evaluations.entries;
}

void SqliteStoreShadowAccess::reset_publication_evaluations(const SQLiteProgramTransitionStore& store) {
    if (!store.impl_) return;
    std::lock_guard lock(store.impl_->publication_evaluations.mutex);
    store.impl_->publication_evaluations.entries.clear();
}

SqliteStoreShadowAccess::BatchHintCounts SqliteStoreShadowAccess::batch_hint_counts(
    const SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_) return {};
    const auto& counts = store.impl_->batch_hints;
    return BatchHintCounts{counts.members.load(), counts.with_a_stored_hint.load(), counts.with_a_hint_one_by_one.load(),
                           counts.stored_hint_not_one_by_one.load()};
}

SqliteStoreShadowAccess::LockContention SqliteStoreShadowAccess::store_lock_contention(
    const SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_) return {};
    return LockContention{store.impl_->mutex.contended(), store.impl_->mutex.waited_ns()};
}

void SqliteStoreShadowAccess::set_store_lock_wait_hook(SQLiteProgramTransitionStore& store,
                                                       std::function<void()>         hook) {
    if (!store.impl_) return;
    store.impl_->mutex.set_wait_hook(std::move(hook));
}
#endif

std::uint64_t SqliteStoreShadowAccess::statement_count(
    const SQLiteProgramTransitionStore& store) noexcept {
    return store.impl_ ? store.impl_->statement_count.load(std::memory_order_relaxed) : 0U;
}

void SqliteStoreShadowAccess::reset_statement_count(
    const SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_) return;
    store.impl_->statement_count.store(0, std::memory_order_relaxed);
    install_statement_counter_trace(store.impl_->db, &store.impl_->statement_count);
    std::lock_guard pool_lock(store.impl_->reader_pool_mutex);
    for (const auto& slot : store.impl_->reader_slots) {
        if (slot && slot->db != nullptr) {
            install_statement_counter_trace(slot->db, &store.impl_->statement_count);
        }
    }
}

memory_v3::ScopeStats SqliteStoreShadowAccess::scope_stats(
    const SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_) return {};
    std::lock_guard lock(store.impl_->mutex);
    return store.impl_->v3_codec ? store.impl_->v3_codec->scope_stats() : memory_v3::ScopeStats{};
}

std::vector<memory_v3::KeptStream> SqliteStoreShadowAccess::kept_streams(
    const SQLiteProgramTransitionStore& store) {
    if (!store.impl_) return {};
    std::lock_guard lock(store.impl_->mutex);
    return store.impl_->v3_codec ? store.impl_->v3_codec->kept_streams()
                                 : std::vector<memory_v3::KeptStream>{};
}

SqliteStoreShadowAccess::SegmentFetchStats SqliteStoreShadowAccess::segment_fetch_stats(
    const SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_ || !store.impl_->v3_source) return {};
    SegmentFetchStats total{
        store.impl_->v3_source->fetched_segment_count(),
        store.impl_->v3_source->fetched_frame_segment_count(),
    };
    std::lock_guard pool_lock(store.impl_->reader_pool_mutex);
    for (const auto& slot : store.impl_->reader_slots) {
        if (!slot || !slot->v3_source) continue;
        total.segments       += slot->v3_source->fetched_segment_count();
        total.frame_segments += slot->v3_source->fetched_frame_segment_count();
    }
    return total;
}

void SqliteStoreShadowAccess::reset_segment_fetch_stats(
    const SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_ || !store.impl_->v3_source) return;
    store.impl_->v3_source->reset_segment_fetch_stats();
    std::lock_guard pool_lock(store.impl_->reader_pool_mutex);
    for (const auto& slot : store.impl_->reader_slots) {
        if (slot && slot->v3_source) {
            slot->v3_source->reset_segment_fetch_stats();
        }
    }
}

std::vector<SqliteStoreShadowAccess::CachedRunRecordObservation>
SqliteStoreShadowAccess::cached_run_records(const SQLiteProgramTransitionStore& store) {
    if (!store.impl_) return {};
    std::lock_guard lock(store.impl_->mutex);
    const auto      entries = store.impl_->run_record_cache.snapshot();
    std::vector<CachedRunRecordObservation> out;
    out.reserve(entries.size());
    for (const auto& entry : entries) {
        out.push_back(CachedRunRecordObservation{
            entry.owner_scope, entry.run_id, entry.stored_bytes, entry.record.id()});
    }
    return out;
}

std::uint64_t SqliteStoreShadowAccess::run_record_cache_entries_copied_by_writes(
    const SQLiteProgramTransitionStore& store) noexcept {
    if (!store.impl_) return 0;
    return store.impl_->cache_entries_copied_by_writes.load(std::memory_order_relaxed);
}

SqliteStoreShadowAccess::CodecProfileStateObservation
SqliteStoreShadowAccess::codec_profile_state(const SQLiteProgramTransitionStore& store) {
    if (!store.impl_ || !store.impl_->v3_codec) return {};
    std::lock_guard lock(store.impl_->mutex);
    const auto      span = store.impl_->v3_codec->profiles().profiles();
    return CodecProfileStateObservation{
        std::vector<record_v3::CodecProfile>(span.begin(), span.end()),
        store.impl_->v3_codec->optional_write_profile_id()};
}

std::string SqliteStoreShadowAccess::sha256_bytes(std::string_view value) {
    return memory_v3::index_digest(value);
}

ProgramTransitionGcResult SqliteStoreShadowAccess::collect_garbage_with_hooks(
    SQLiteProgramTransitionStore&     store,
    std::string_view                  owner_scope,
    const ProgramTransitionGcOptions& options,
    const sqlite_v3::SqliteV3GcHooks& hooks) {
    return store.impl_->collect_v3_garbage(owner_scope, options, hooks);
}

}  // namespace detail

std::int64_t SQLiteProgramTransitionStore::default_write_format() noexcept {
    return static_cast<std::int64_t>(detail::record_v3::schema_data().configuration.write_format);
}

SQLiteProgramTransitionStore::SQLiteProgramTransitionStore(std::string database_path)
    : SQLiteProgramTransitionStore(std::move(database_path), Options{}) {}

SQLiteProgramTransitionStore::SQLiteProgramTransitionStore(std::string database_path,
                                                           Options     options)
    : impl_(std::make_unique<Impl>(std::move(database_path), options)) {
    namespace schema = detail::sqlite_v3::schema;
    if (impl_->path.empty())
        throw std::invalid_argument("SQLite ProgramTransitionStore path must not be empty");
    auto open_config_hook = take_path_hook(open_config_hook_slots(), impl_->path);
    if (!detail::record_v3::is_allowed_write_format(options.write_format)) {
        throw detail::sqlite_v3::SqliteV3Error(
            detail::sqlite_v3::SqliteV3ErrorReason::InvalidWriteFormat,
            "Unsupported SQLite ProgramTransitionStore write_format: " +
                std::to_string(options.write_format));
    }
    if (options.journal_mode != JournalMode::Wal &&
        options.journal_mode != JournalMode::Rollback) {
        throw std::invalid_argument("Unsupported SQLite ProgramTransitionStore journal mode");
    }

    const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
    if (sqlite3_open_v2(impl_->path.c_str(), &impl_->db, flags, nullptr) != SQLITE_OK)
        throw_sqlite(impl_->db, "SQLite open");

    try {
        register_writer_generation_function(impl_->db);
        if (const auto* filename = sqlite3_db_filename(impl_->db, "main");
            filename && *filename) {
            std::error_code error;
            auto canonical = std::filesystem::weakly_canonical(filename, error);
            if (error) canonical = std::filesystem::absolute(filename, error).lexically_normal();
            if (!error) {
                impl_->coordination_key =
                    "neograph-program-sqlite:" + canonical.generic_string();
            }
        }
        // https://www.sqlite.org/c3ref/busy_timeout.html (fetched 2026-08-06)
        // Serialize concurrent SQLite writers instead of surfacing transient SQLITE_BUSY.
        if (neograph::detail::sqlite_install_subms_busy_handler(
                impl_->db, &impl_->busy_state, std::chrono::milliseconds(30000)) != SQLITE_OK)
            throw_sqlite(impl_->db, "SQLite configure busy timeout");
#ifdef SQLITE_DBCONFIG_ENABLE_QPSG
        // Keep query plans stable across bound parameter values so SQLite
        // builds with STAT4 or small-int reprepare masks do not recompile
        // cached statements after sqlite3_clear_bindings() / sqlite3_bind_*().
        (void)sqlite3_db_config(impl_->db, SQLITE_DBCONFIG_ENABLE_QPSG, 1, nullptr);
#endif
        exec(impl_->db, "PRAGMA temp_store = MEMORY");
        impl_->open_pragma_hook = take_path_hook(open_pragma_hook_slots(), impl_->path);
        apply_and_verify_foreign_keys(impl_->db, impl_->open_pragma_hook);

        auto v3_config = detail::record_v3::schema_data().configuration;
        if (open_config_hook) {
            open_config_hook(v3_config);
        }
        const detail::memory_v3::MemoryV3Codec configured_codec(v3_config);
        verify_existing_v3_metadata_if_present(impl_->db, configured_codec);

        switch (options.journal_mode) {
            case JournalMode::Wal:
                exec(impl_->db, "PRAGMA journal_mode = WAL");
                break;
            case JournalMode::Rollback:
                exec(impl_->db, "PRAGMA journal_mode = DELETE");
                break;
        }
        // Keep PRAGMA synchronous = FULL in both WAL and rollback journal modes
        // so every committed publication is synced to durable storage before
        // commit returns.
        exec(impl_->db, std::string(schema::kSynchronousFullSql));
        exec(impl_->db, "PRAGMA cache_size = -8192");
        if (options.journal_mode == JournalMode::Wal) {
            exec(impl_->db, "PRAGMA wal_autocheckpoint = 2000");
        }
        impl_->codec_profiles = initialize_schema(
            impl_->db, configured_codec, options.write_format, &impl_->store_header_is_v3);
        register_statement_cache(impl_->db, &impl_->statement_cache);
        impl_->writer_last_raw_dv = read_raw_data_version_suppressed(impl_->db);
        impl_->shared_v3_cache = std::make_shared<detail::memory_v3::SharedV3CodecCache>(
            detail::memory_v3::checked_kept_scope_options(v3_config));
        impl_->v3_codec = std::make_unique<detail::sqlite_v3::SqliteV3Codec>(
            impl_->db, v3_config, options.write_format == schema::kV3WriteFormat,
            detail::sqlite_v3::default_sqlite_v3_statements(), impl_->shared_v3_cache);
        impl_->codec_profiles = impl_->v3_codec->profiles();
        impl_->v3_source = std::make_unique<detail::sqlite_v3::SqliteLayoutSource>(
            impl_->db, kStoreLayoutSerial);
        impl_->logical_epoch_.store(1, std::memory_order_release);
        impl_->v3_codec->set_profiles_data_version(1);
        impl_->install_writer_data_version_transform();
        impl_->reader_codec_template = std::make_shared<detail::sqlite_v3::SqliteV3Codec>(
            impl_->db, *impl_->v3_codec, std::uint64_t{1});
        impl_->reader_codec_template_epoch = 1;
        impl_->empty_v2_cache.refresh(impl_->db, 1);
        impl_->statement_count.store(0, std::memory_order_relaxed);
        install_statement_counter_trace(impl_->db, &impl_->statement_count);
        impl_->wal_reader_pool_enabled =
            (NEOGRAPH_BUILD_THREADS != 0) &&
#if defined(__EMSCRIPTEN__) || defined(__wasi__)
            false &&
#endif
            (options.journal_mode == JournalMode::Wal) &&
            !is_memory_database_path(impl_->path, impl_->db);
        if (impl_->wal_reader_pool_enabled) {
            impl_->reader_slots[0] = impl_->create_reader_slot(
                *impl_->reader_codec_template, impl_->reader_codec_template_epoch,
                impl_->statement_cache_enabled, true);
        }
        if (options.commit_queue) {
            const detail::PublicationQueueCaps caps{options.commit_queue->max_batch_members,
                                                    options.commit_queue->max_batch_bytes};
            if (caps.max_batch_members == 0 || caps.max_batch_bytes == 0)
                throw std::invalid_argument("SQLite ProgramTransitionStore: a commit queue cap must be at least 1");
            // Only the record layout 3 batches its publications; a build without threads has no drain.
            if (options.write_format == schema::kV3WriteFormat && NEOGRAPH_BUILD_THREADS) {
                impl_->publication_queue = std::make_unique<detail::PublicationQueue>(
                    *this, caps, &SQLiteProgramTransitionStore::run_prepared_batch);
                publication_queue_ = impl_->publication_queue.get();
            }
        }
        detail::register_sqlite_runtime_batch_check(&detail::sqlite_runtime_batch_eligible);
    } catch (...) {
        {
            std::lock_guard pool_lock(impl_->reader_pool_mutex);
            for (auto& slot : impl_->reader_slots) {
                if (slot) slot->close();
                slot.reset();
            }
        }
        impl_->v3_source.reset();
        impl_->reader_codec_template.reset();
        impl_->v3_codec.reset();
        impl_->shared_v3_cache.reset();
        unregister_statement_cache(impl_->db);
        impl_->statement_cache.clear();
        if (impl_->db) {
            sqlite3_trace_v2(impl_->db, 0, nullptr, nullptr);
            neograph::detail::sqlite_clear_busy_handler(impl_->db);
            if (sqlite3_close(impl_->db) != SQLITE_OK) {
                sqlite3_close_v2(impl_->db);
            }
            impl_->db = nullptr;
        }
        throw;
    }
}

// A store is not moved while calls are in flight (an offloaded call holds it, as a queued one does); a move re-points
// the commit queue at the store it now belongs to.
SQLiteProgramTransitionStore::SQLiteProgramTransitionStore(SQLiteProgramTransitionStore&& other) noexcept
    : SyncProgramTransitionStore(std::move(other)), impl_(std::move(other.impl_)) {
    other.publication_queue_ = nullptr;
    if (impl_ && impl_->publication_queue) impl_->publication_queue->rebind(*this);
}

SQLiteProgramTransitionStore&
SQLiteProgramTransitionStore::operator=(SQLiteProgramTransitionStore&& other) noexcept {
    if (this == &other) return *this;
    if (impl_ && impl_->opened.inherited()) {
        static_cast<void>(impl_.release());
    } else if (impl_ && impl_->publication_queue) {
        impl_->publication_queue->close();
    }
    publication_queue_ = nullptr;
    SyncProgramTransitionStore::operator=(std::move(other));
    impl_                    = std::move(other.impl_);
    publication_queue_       = (impl_ && impl_->publication_queue) ? impl_->publication_queue.get() : nullptr;
    other.publication_queue_ = nullptr;
    if (impl_ && impl_->publication_queue) impl_->publication_queue->rebind(*this);
    return *this;
}

SQLiteProgramTransitionStore::~SQLiteProgramTransitionStore() {
    if (impl_ && impl_->opened.inherited()) {
        publication_queue_ = nullptr;
        static_cast<void>(impl_.release());
        return;
    }
    // The commit queue's drain calls this store: it ends first (the batch in flight finishes; what is still queued is
    // answered with the closed error).
    if (impl_ && impl_->publication_queue) impl_->publication_queue->close();
}


std::string SQLiteProgramTransitionStore::process_coordination_key() const {
    return impl_->coordination_key;
}

std::optional<ProgramOwnHeadHint> SQLiteProgramTransitionStore::own_head_hint(
    std::string_view owner_scope, std::string_view run_id) const {
    if (impl_) impl_->opened.check("SQLiteProgramTransitionStore");
    return impl_->own_heads.get(owner_scope, run_id);
}

void SQLiteProgramTransitionStore::forget_own_head(std::string_view owner_scope,
                                                   std::string_view run_id) const noexcept {
    if (!impl_ || impl_->opened.inherited()) return;
    impl_->own_heads.erase(owner_scope, run_id);
}

namespace {

detail::sqlite_v3::SqliteMixedReader make_mixed_reader(
    sqlite3*                               db,
    const LocalV2ReadBackend&              v2,
    detail::sqlite_v3::SqliteV3Codec&      v3_codec,
    const detail::memory_v3::V3LayoutSource& v3_layout,
    std::int64_t                           write_format,
    detail::RunRecordCache*                run_cache      = nullptr,
    const detail::sqlite_v3::EmptyV2Cache* empty_v2_cache = nullptr) {
    const bool kept_enabled = v3_codec.kept_budget_bytes() > 0;
    const bool prefer_v3 =
        write_format == detail::sqlite_v3::schema::kV3WriteFormat ||
        v3_codec.scope_stats().kept_streams > 0;
    return detail::sqlite_v3::SqliteMixedReader(
        db, v2, v3_codec, v3_layout, run_cache, kept_enabled, !kept_enabled, prefer_v3, nullptr,
        kept_enabled ? empty_v2_cache : nullptr);
}

}  // namespace

std::optional<ProgramRunPublicationHead>
SQLiteProgramTransitionStore::load_run_publication_head_sync(std::string_view owner,
                                                             std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadRunPublicationHead);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format,
                                 &impl_->run_record_cache, &impl_->empty_v2_cache)
            .run_publication_head(owner, run_id);
    });
}

std::optional<ProgramCommandPublicationHead>
SQLiteProgramTransitionStore::load_command_publication_head_sync(std::string_view owner,
                                                                 std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadCommandPublicationHead);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format,
                                 &impl_->run_record_cache, &impl_->empty_v2_cache)
            .command_publication_head(owner, run_id);
    });
}

std::optional<ProgramRunRecord> SQLiteProgramTransitionStore::load_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::Load);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format,
                                 &impl_->run_record_cache, &impl_->empty_v2_cache)
            .run(owner_scope, run_id);
    });
}

std::optional<ProgramJournalRecord> SQLiteProgramTransitionStore::latest_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::Latest);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .latest(owner_scope, run_id);
    });
}

std::vector<ProgramEvent> SQLiteProgramTransitionStore::load_events_sync(
    std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
    detail::note_store_method(detail::StoreMethod::LoadEvents);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .events(owner_scope, run_id, after_sequence);
    });
}

std::vector<ProgramEffectOutboxEntry> SQLiteProgramTransitionStore::load_effects_sync(
    std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
    detail::note_store_method(detail::StoreMethod::LoadEffects);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .effects(owner_scope, run_id, after_sequence);
    });
}

std::vector<ProgramJavaScriptCommandJournalEntry>
SQLiteProgramTransitionStore::load_javascript_commands_sync(std::string_view owner_scope,
                                                            std::string_view run_id,
                                                            std::uint64_t    after_sequence) const {
    detail::note_store_method(detail::StoreMethod::LoadJavaScriptCommands);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .javascript_commands(owner_scope, run_id, after_sequence);
    });
}

std::vector<ProgramContextPublication> SQLiteProgramTransitionStore::load_context_publications_sync(
    std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
    detail::note_store_method(detail::StoreMethod::LoadContextPublications);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .context_publications(owner_scope, run_id, after_sequence);
    });
}

std::vector<ProgramChildSynthesisRecord> SQLiteProgramTransitionStore::load_child_syntheses_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadChildSyntheses);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .child_syntheses(owner_scope, run_id);
    });
}

std::vector<HookOutboxEntry> SQLiteProgramTransitionStore::load_hook_outbox_entries_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadHookOutboxEntries);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .hook_outbox_entries(owner_scope, run_id);
    });
}

void SQLiteProgramTransitionStore::verify_stored_history_sync(std::string_view owner_scope,
                                                              std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::VerifyStoredHistory);
    impl_->with_read_context([&](sqlite3*                                     db,
                                 detail::sqlite_v3::SqliteV3Codec&            codec,
                                 const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .verify_stored_history(owner_scope, run_id);
    });
}

std::optional<MigrationPlan> SQLiteProgramTransitionStore::load_migration_plan_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadMigrationPlan);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .migration_plan(owner_scope, run_id);
    });
}

std::optional<ProgramRunLineage> SQLiteProgramTransitionStore::load_lineage_sync(
    std::string_view owner_scope, std::string_view lineage_id) const {
    detail::note_store_method(detail::StoreMethod::LoadLineage);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .lineage(owner_scope, lineage_id);
    });
}

std::optional<ProgramRunLineage> SQLiteProgramTransitionStore::load_run_lineage_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadRunLineage);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .run_lineage(owner_scope, run_id);
    });
}

std::optional<ProgramRunGeneration> SQLiteProgramTransitionStore::load_generation_sync(
    std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const {
    detail::note_store_method(detail::StoreMethod::LoadGeneration);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .generation(owner_scope, lineage_id, generation);
    });
}

std::optional<ProgramTransitionPublication>
SQLiteProgramTransitionStore::load_generation_initial_publication_sync(
    std::string_view owner_scope, std::string_view lineage_id,
    std::uint64_t generation) const {
    detail::note_store_method(detail::StoreMethod::LoadGenerationInitialPublication);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .generation_initial_publication(owner_scope, lineage_id, generation);
    });
}

std::optional<GraphMigrationCapsule>
SQLiteProgramTransitionStore::load_graph_migration_capsule_sync(
    std::string_view owner_scope, std::string_view source_run_id,
    std::string_view source_lineage_head_id) const {
    detail::note_store_method(detail::StoreMethod::LoadGraphMigrationCapsule);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .graph_migration_capsule(owner_scope, source_run_id, source_lineage_head_id);
    });
}

std::optional<ProgramExecutionLease>
SQLiteProgramTransitionStore::load_execution_lease_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadExecutionLease);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .execution_lease(owner_scope, run_id);
    });
}

std::optional<ProgramRunLineage> SQLiteProgramTransitionStore::load_lineage_head_sync(
    std::string_view owner_scope, std::string_view lineage_id, std::string_view head_id) const {
    detail::note_store_method(detail::StoreMethod::LoadLineageHead);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .lineage_head(owner_scope, lineage_id, head_id);
    });
}

std::optional<ProgramChildRelationHead> SQLiteProgramTransitionStore::load_child_relation_head_sync(
    std::string_view owner_scope, std::string_view parent_run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadChildRelationHead);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .child_relation_head(owner_scope, parent_run_id);
    });
}

std::optional<ProgramChildRelation> SQLiteProgramTransitionStore::load_child_relation_sync(
    std::string_view owner_scope, std::string_view parent_run_id, std::string_view child_run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadChildRelation);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .child_relation(owner_scope, parent_run_id, child_run_id);
    });
}

std::vector<ProgramChildRelation> SQLiteProgramTransitionStore::load_child_relations_sync(
    std::string_view owner_scope, std::string_view parent_run_id, bool open_only) const {
    detail::note_store_method(detail::StoreMethod::LoadChildRelations);
    return impl_->with_read_context([&](sqlite3*                                     db,
                                        detail::sqlite_v3::SqliteV3Codec&            codec,
                                        const detail::sqlite_v3::SqliteLayoutSource& source) {
        const LocalV2ReadBackend v2(db, &impl_->run_record_cache, &impl_->generations);
        return make_mixed_reader(db, v2, codec, source, impl_->write_format, nullptr, &impl_->empty_v2_cache)
            .child_relations(owner_scope, parent_run_id, open_only);
    });
}

namespace {

// Reads the profile table at the start of a write transaction, before anything of the transaction is decoded. A codec
// that keeps frames reads the data version first, through the write's own layout, which keeps it for the transaction: the
// reads and the plan of the write then find the table current and read neither again.
void reload_profiles_for_write(detail::sqlite_v3::SqliteV3Codec& codec, const detail::memory_v3::V3LayoutSource& layout) {
    if (codec.kept_budget_bytes() > 0 && layout.has_external_writers()) {
        codec.reload_profiles_at(layout.data_version());
    } else {
        codec.reload_profiles();
    }
}

// What a write does to the store's in-memory state beside the database, undone when the write throws. The run
// record cache is changed by the write's reads only after the write's transaction committed: its calls run in a write
// scope of the cache (RunRecordCache), applied in order by committed() and dropped otherwise, so a write that does not
// commit leaves the cache exactly as it was, order included, without copying it. The codec's profile state is restored
// when the write throws and kept when it ends, committed or rolled back.
class WriteInMemoryRollbackGuard final {
public:
    WriteInMemoryRollbackGuard(detail::RunRecordCache& cache, detail::sqlite_v3::SqliteV3Codec& codec,
                               std::atomic<std::uint64_t>& copied_entries)
        : cache_(cache),
          codec_(codec),
          copied_entries_(copied_entries),
          saved_codec_(codec.snapshot_profile_state()) {
        cache_.open_write_scope();
    }

    ~WriteInMemoryRollbackGuard() noexcept {
        if (armed_) {
            end_cache_scope(false);
            codec_.restore_profile_state(std::move(saved_codec_));
        }
    }

    /// The write's transaction committed: the cache takes what the write's calls did to it, in order.
    void committed() noexcept {
        end_cache_scope(true);
        armed_ = false;
    }

    /// The write ended with its transaction rolled back: the cache stays as it was before the write.
    void rolled_back() noexcept {
        end_cache_scope(false);
        armed_ = false;
    }

    WriteInMemoryRollbackGuard(const WriteInMemoryRollbackGuard&)            = delete;
    WriteInMemoryRollbackGuard& operator=(const WriteInMemoryRollbackGuard&) = delete;

private:
    void end_cache_scope(bool committed) noexcept {
        if (!cache_.write_scope_open()) return;
        copied_entries_.fetch_add(cache_.write_scope_entries(), std::memory_order_relaxed);
        if (committed) {
            cache_.commit_write_scope();
        } else {
            cache_.discard_write_scope();
        }
    }

    detail::RunRecordCache&                                cache_;
    detail::sqlite_v3::SqliteV3Codec&                      codec_;
    std::atomic<std::uint64_t>&                            copied_entries_;
    detail::sqlite_v3::SqliteV3Codec::ProfileStateSnapshot saved_codec_;
    bool                                                   armed_ = true;
};

void guard_relation_streams(sqlite3*                               db,
                            detail::sqlite_v3::SqliteLayoutSource& v3_source,
                            Transaction&                           tx,
                            bool                                   writing_v3,
                            std::string_view                       owner_scope,
                            std::string_view                       parent_run_id,
                            std::string_view                       child_run_id,
                            std::uint64_t                          terminal_generation,
                            const detail::sqlite_v3::EmptyV2Cache* empty_v2_cache     = nullptr,
                            std::optional<std::uint64_t>           known_data_version = std::nullopt) {
    std::optional<ScopedRefReadObserverSuppression> suppress;
    if (!writing_v3) {
        suppress.emplace(v3_source, false);
        guard_v2_run_associated_lineages(db, v3_source, tx, owner_scope, parent_run_id);
    } else {
        const auto parent_lineage = program_run_lineage_id(owner_scope, parent_run_id);
        guard_stream_layout(
            tx,
            detail::sqlite_v3::route_lineage_stream(
                db, v3_source, owner_scope, parent_lineage, empty_v2_cache, known_data_version),
            writing_v3, "lineage", parent_lineage);
    }
    guard_stream_layout(
        tx,
        detail::sqlite_v3::route_run_stream(
            db, v3_source, owner_scope, parent_run_id, empty_v2_cache, known_data_version),
        writing_v3, "run", parent_run_id);
    guard_stream_layout(
        tx,
        detail::sqlite_v3::route_relation_stream(
            db, v3_source, owner_scope, parent_run_id, empty_v2_cache, known_data_version),
        writing_v3, "relation", parent_run_id);
    if (!child_run_id.empty()) {
        guard_stream_layout(
            tx,
            detail::sqlite_v3::route_run_stream(
                db, v3_source, owner_scope, child_run_id, empty_v2_cache, known_data_version),
            writing_v3, "run", child_run_id);
        if (!writing_v3) {
            guard_v2_run_associated_lineages(db, v3_source, tx, owner_scope, child_run_id);
        } else if (terminal_generation != 0) {
            const auto child_lineage = program_run_lineage_id(owner_scope, child_run_id);
            guard_stream_layout(
                tx,
                detail::sqlite_v3::route_lineage_stream(
                    db, v3_source, owner_scope, child_lineage, empty_v2_cache, known_data_version),
                writing_v3, "lineage", child_lineage);
        }
    }
}

template <typename PlannerFn>
ProgramChildRelationOutcome execute_child_relation_write(
    sqlite3*                               db,
    detail::StoreHookSlots&                hooks,
    detail::sqlite_v3::SqliteV3Codec&      v3_codec,
    detail::sqlite_v3::SqliteLayoutSource& v3_source,
    detail::sqlite_v3::EmptyV2Cache&       empty_v2_cache,
    detail::RunRecordCache&                run_record_cache,
    std::atomic<std::uint64_t>&            cache_entries_copied,
    detail::GenerationCache&               generations,
    std::atomic<std::uint64_t>&            logical_epoch,
    std::uint64_t&                         writer_last_raw_dv,
    std::atomic<std::uint64_t>&            writer_verified_seq,
    bool                                   wal_seqlock_enabled,
    bool                                   writing_v3,
    bool&                                  store_header_is_v3,
    std::string_view                       owner_scope,
    std::string_view                       parent_run_id,
    std::string_view                       child_run_id,
    std::uint64_t                          terminal_generation,
    PlannerFn&&                            planner) {
    WriteInMemoryRollbackGuard state_guard(run_record_cache, v3_codec, cache_entries_copied);
    if (!writing_v3) {
        Transaction           tx(db);
        VerifiedWalWriteGuard wal_guard(
            db, empty_v2_cache, writer_last_raw_dv, logical_epoch, writer_verified_seq, wal_seqlock_enabled);
        guard_relation_streams(
            db, v3_source, tx, false, owner_scope, parent_run_id, child_run_id, terminal_generation);
        SqliteReads reads(db, owner_scope, &run_record_cache, &generations);
        auto planned = planner(reads);
        if (planned.status == ProgramChildRelationStatus::Applied) {
            detail::sqlite_v3::EmptyV2Cache::ScopedV2Write v2_write(empty_v2_cache);
            apply_relation_writes(db, planned.row, planned.head, std::nullopt);
            wal_guard.leave();
            tx.commit();
            const std::uint64_t next_ep = logical_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
            empty_v2_cache.invalidate(next_ep);
        } else {
            wal_guard.leave();
            tx.commit();
        }
        state_guard.committed();
        return ProgramChildRelationOutcome{planned.status, planned.refusal, std::move(planned.row),
                                           std::move(planned.head)};
    }

    std::unique_ptr<SeededSqliteV3LayoutSource> write_source;
    const auto evaluate_v3 = [&](Transaction& tx) {
        const bool                                  cache_enabled = v3_codec.kept_budget_bytes() > 0;
        const detail::sqlite_v3::EmptyV2Cache* const empty_v2_ptr =
            cache_enabled ? &empty_v2_cache : nullptr;
        write_source = std::make_unique<SeededSqliteV3LayoutSource>(
            db, v3_source, owner_scope, kStoreLayoutSerial, cache_enabled, empty_v2_ptr);
        reload_profiles_for_write(v3_codec, *write_source);
        const std::optional<std::uint64_t> known_dv =
            cache_enabled ? write_source->data_version() : std::nullopt;
        guard_relation_streams(
            db, v3_source, tx, true, owner_scope, parent_run_id, child_run_id, terminal_generation,
            empty_v2_ptr, known_dv);
        (void)detail::sqlite_v3::route_run_stream(
            db, *write_source, owner_scope, parent_run_id, empty_v2_ptr, known_dv);
        const auto rel_layout = detail::sqlite_v3::route_relation_stream(
            db, *write_source, owner_scope, parent_run_id, empty_v2_ptr, known_dv);
        SqliteReads v2_reads(db, owner_scope, &run_record_cache, &generations);
        detail::sqlite_v3::SqliteMixedReads mixed_reads(
            db, owner_scope, v2_reads, v3_codec, *write_source, &generations, false, false,
            write_source.get(), empty_v2_ptr);
        auto planned = planner(mixed_reads);
        std::optional<ProgramChildRelationHead> head_before;
        bool                                    parent_run_is_v2 = false;
        if (planned.status == ProgramChildRelationStatus::Applied) {
            head_before = mixed_reads.relation_head(
                parent_run_id, detail::transition::TransitionReads::Lock::None);
            if (planned.parent_read) {
                const auto active_parent_layout = detail::sqlite_v3::route_run_stream(
                    db, *write_source, owner_scope, planned.parent_read->run_id, empty_v2_ptr, known_dv);
                parent_run_is_v2 = (active_parent_layout == detail::sqlite_v3::SqliteStreamLayout::V2);
            }
        }
        return std::tuple{
            std::move(planned),
            std::move(head_before),
            rel_layout == detail::sqlite_v3::SqliteStreamLayout::V2,
            parent_run_is_v2};
    };

    Transaction           tx(db);
    VerifiedWalWriteGuard wal_guard(
        db, empty_v2_cache, writer_last_raw_dv, logical_epoch, writer_verified_seq, wal_seqlock_enabled);
    auto [planned, head_before, seed_relation_from_v2, parent_run_is_v2] = evaluate_v3(tx);
    if (planned.status != ProgramChildRelationStatus::Applied) {
        wal_guard.leave();
        tx.commit();
        state_guard.committed();
        return ProgramChildRelationOutcome{planned.status, planned.refusal, std::move(planned.row),
                                           std::move(planned.head)};
    }

    inject_v3_fault(hooks, ProgramTransitionFaultPoint::AfterValidate);
    detail::sqlite_v3::SqliteStage stage(db, *write_source, kStoreLayoutSerial);
    StageCommitRecorder            stage_commit_recorder(hooks, stage);
    // The seeded source opens no read scope of its own: the store's transaction is the snapshot.
    auto write_plan = detail::memory_v3::with_v3_read_scope(
        *write_source, [&](detail::memory_v3::V3ScopedLayout scoped_layout) {
            return detail::memory_v3::plan_v3_relation(
                stage, scoped_layout, v3_codec.write_env(),
                detail::memory_v3::RelationWrite{
                    owner_scope, *planned.row, *planned.head, std::move(head_before),
                    std::move(planned.parent_read), seed_relation_from_v2, parent_run_is_v2});
        });
    const auto commit_result = execute_v3_staged_write(
        db, hooks, tx, stage, write_plan, write_source.get(), !store_header_is_v3, {}, &wal_guard);
    if (!commit_result.ok()) {
        wal_guard.leave();
        if (commit_result.verdict.kind == detail::memory_v3::VerdictKind::RetryableConflict) {
            state_guard.rolled_back();
            return ProgramChildRelationOutcome{ProgramChildRelationStatus::Refused,
                                               ProgramChildRelationRefusal::RowConflict, std::nullopt, std::nullopt};
        }
        if (commit_result.verdict.kind != detail::memory_v3::VerdictKind::RefMismatch &&
            commit_result.verdict.kind != detail::memory_v3::VerdictKind::TargetCollected) {
            throw detail::sqlite_v3::SqliteStageRefused(commit_result.verdict);
        }
        Transaction recheck_tx(db);
        auto [recheck_planned, recheck_head, recheck_seed_rel, recheck_parent_v2] = evaluate_v3(recheck_tx);
        (void)recheck_head;
        (void)recheck_seed_rel;
        (void)recheck_parent_v2;
        recheck_tx.rollback();
        if (recheck_planned.status != ProgramChildRelationStatus::Applied) {
            state_guard.rolled_back();
            return ProgramChildRelationOutcome{recheck_planned.status, recheck_planned.refusal,
                                               std::move(recheck_planned.row),
                                               std::move(recheck_planned.head)};
        }
        throw detail::sqlite_v3::SqliteStageRefused(commit_result.verdict);
    }
    wal_guard.leave();
    tx.commit();
    store_header_is_v3 = true;
    state_guard.committed();
    stage.complete_commit();
    return ProgramChildRelationOutcome{planned.status, planned.refusal, std::move(planned.row),
                                       std::move(planned.head)};
}

}  // namespace

ProgramChildRelationOutcome SQLiteProgramTransitionStore::insert_child_relation_sync(
    std::string_view owner_scope, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
    ProgramChildRecord child) {
    detail::note_store_method(detail::StoreMethod::InsertChildRelation);
    impl_->opened.check("SQLiteProgramTransitionStore");
    if (owner_scope.empty() || parent_run_id.empty())
        return ProgramChildRelationOutcome{ProgramChildRelationStatus::Refused,
                                           ProgramChildRelationRefusal::Invalid, std::nullopt,
                                           std::nullopt};
    const detail::ScopedStoreEntry store_entry(impl_.get());
    std::lock_guard                lock(impl_->mutex);
    const bool                     writing_v3 = impl_->write_format == detail::sqlite_v3::schema::kV3WriteFormat;
    const bool                     wal_seqlock_enabled =
        impl_->wal_reader_pool_enabled && !impl_->data_version_unavailable_.load(std::memory_order_relaxed);
    const std::string              child_run_id = child.child_run_id;
    const std::uint64_t            terminal_generation = child.terminal_generation;
    return execute_child_relation_write(
        impl_->db, impl_->hooks, *impl_->v3_codec, *impl_->v3_source, impl_->empty_v2_cache, impl_->run_record_cache,
        impl_->cache_entries_copied_by_writes, impl_->generations, impl_->logical_epoch_,
        impl_->writer_last_raw_dv, impl_->writer_verified_seq_, wal_seqlock_enabled,
        writing_v3, impl_->store_header_is_v3, owner_scope, parent_run_id, child_run_id, terminal_generation,
        [&](detail::transition::TransitionReads& reads) {
            return detail::transition::plan_relation_insert(
                reads, owner_scope, parent_run_id, expected_parent_fence, child, false);
        });
}

ProgramChildRelationOutcome SQLiteProgramTransitionStore::update_child_relation_sync(
    std::string_view owner_scope, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
    std::optional<std::uint64_t> expected_row_version, ProgramChildRecord next) {
    detail::note_store_method(detail::StoreMethod::UpdateChildRelation);
    impl_->opened.check("SQLiteProgramTransitionStore");
    if (owner_scope.empty() || parent_run_id.empty())
        return ProgramChildRelationOutcome{ProgramChildRelationStatus::Refused,
                                           ProgramChildRelationRefusal::Invalid, std::nullopt,
                                           std::nullopt};
    const detail::ScopedStoreEntry store_entry(impl_.get());
    std::lock_guard                lock(impl_->mutex);
    const bool                     writing_v3 = impl_->write_format == detail::sqlite_v3::schema::kV3WriteFormat;
    const bool                     wal_seqlock_enabled =
        impl_->wal_reader_pool_enabled && !impl_->data_version_unavailable_.load(std::memory_order_relaxed);
    const std::string              child_run_id = next.child_run_id;
    const std::uint64_t            terminal_generation = next.terminal_generation;
    return execute_child_relation_write(
        impl_->db, impl_->hooks, *impl_->v3_codec, *impl_->v3_source, impl_->empty_v2_cache, impl_->run_record_cache,
        impl_->cache_entries_copied_by_writes, impl_->generations, impl_->logical_epoch_,
        impl_->writer_last_raw_dv, impl_->writer_verified_seq_, wal_seqlock_enabled,
        writing_v3, impl_->store_header_is_v3, owner_scope, parent_run_id, child_run_id, terminal_generation,
        [&](detail::transition::TransitionReads& reads) {
            return detail::transition::plan_relation_update(
                reads, owner_scope, parent_run_id, expected_parent_fence, expected_row_version, next,
                nullptr);
        });
}

ProgramTransitionPublishResult SQLiteProgramTransitionStore::compare_publish_sync(
    std::string_view owner_scope, std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication) {
    detail::note_store_method(detail::StoreMethod::ComparePublish);
    return compare_publish_impl(owner_scope, expected_journal_head, expected_fence,
                                std::move(publication), nullptr, nullptr, nullptr, nullptr);
}

ProgramTransitionPublishResult
SQLiteProgramTransitionStore::compare_publish_execution_sync(
    std::string_view owner_scope, std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    std::optional<ProgramExecutionLease> expected_lease,
    std::optional<ProgramExecutionLease> next_lease) {
    detail::note_store_method(detail::StoreMethod::ComparePublishExecution);
    return compare_publish_impl(
        owner_scope, expected_journal_head, expected_fence, std::move(publication), nullptr,
        nullptr,
        expected_lease ? &*expected_lease : nullptr,
        next_lease ? &*next_lease : nullptr);
}

ProgramTransitionPublishResult
SQLiteProgramTransitionStore::compare_publish_graph_safe_point_sync(
    std::string_view owner_scope, std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    const ProgramGraphSafePointEvidence& evidence,
    const GraphMigrationCapsule& capsule,
    const ProgramExecutionLease& execution_lease) {
    detail::note_store_method(detail::StoreMethod::ComparePublishGraphSafePoint);
    return compare_publish_impl(owner_scope, expected_journal_head, expected_fence,
                                std::move(publication), &evidence, &capsule,
                                &execution_lease, nullptr);
}

ProgramTransitionPublishResult
SQLiteProgramTransitionStore::compare_publish_takeover_sync(
    std::string_view owner_scope,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence) {
    detail::note_store_method(detail::StoreMethod::ComparePublishTakeover);
    return compare_publish_takeover_impl(owner_scope, run_id, expected_journal_head,
                                         expected_fence, nullptr);
}

ProgramTransitionPublishResult
SQLiteProgramTransitionStore::compare_publish_takeover_execution_sync(
    std::string_view owner_scope,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramExecutionLease expected_lease) {
    detail::note_store_method(detail::StoreMethod::ComparePublishTakeoverExecution);
    return compare_publish_takeover_impl(owner_scope, run_id, expected_journal_head,
                                         expected_fence, &expected_lease);
}

ProgramTransitionGcResult SQLiteProgramTransitionStore::collect_garbage_sync(
    std::string_view                  owner_scope,
    const ProgramTransitionGcOptions& options) {
    return impl_->collect_v3_garbage(owner_scope, options, {});
}

ProgramTransitionLegacyReencodeResult SQLiteProgramTransitionStore::reencode_finished_legacy_sync(
    std::string_view                          owner_scope,
    const ProgramTransitionLegacyReencodeOptions& options) {
    return impl_->reencode_finished_v2(owner_scope, options);
}

ProgramTransitionPublishResult
SQLiteProgramTransitionStore::compare_publish_takeover_impl(
    std::string_view owner_scope,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    const ProgramExecutionLease* expected_lease) {
    impl_->opened.check("SQLiteProgramTransitionStore");
    if (!detail::transition::valid_takeover_request(owner_scope, run_id, expected_journal_head,
                                                    expected_fence))
        return ProgramTransitionPublishResult::Conflict;
    const detail::ScopedStoreEntry store_entry(impl_.get());
    std::lock_guard                lock(impl_->mutex);
    WriteInMemoryRollbackGuard state_guard(impl_->run_record_cache, *impl_->v3_codec,
                                           impl_->cache_entries_copied_by_writes);
    Transaction           transaction(impl_->db);
    const bool            wal_seqlock_enabled =
        impl_->wal_reader_pool_enabled && !impl_->data_version_unavailable_.load(std::memory_order_relaxed);
    VerifiedWalWriteGuard wal_guard(
        impl_->db, impl_->empty_v2_cache, impl_->writer_last_raw_dv, impl_->logical_epoch_,
        impl_->writer_verified_seq_, wal_seqlock_enabled);
    if (impl_->write_format != detail::sqlite_v3::schema::kV3WriteFormat) {
        {
            const ScopedRefReadObserverSuppression suppress(*impl_->v3_source, false);
            guard_stream_layout(
                transaction,
                detail::sqlite_v3::route_run_stream(impl_->db, *impl_->v3_source, owner_scope, run_id),
                false, "run", run_id);
            guard_v2_run_associated_lineages(
                impl_->db, *impl_->v3_source, transaction, owner_scope, run_id);
        }
        const auto loaded  = load_publication_read(impl_->db, owner_scope, run_id, {}, &impl_->run_record_cache);
        const auto& current = loaded.head;
        if (!current ||
            !detail::transition::takeover_lease_binds(owner_scope, current->run_record,
                                                      loaded.lease ? &*loaded.lease : nullptr,
                                                      expected_lease)) {
            wal_guard.leave();
            transaction.commit();
            state_guard.committed();
            // A takeover moves the run's head and its lineage head from under every hint of them.
            impl_->own_heads.erase(owner_scope, run_id);
            return ProgramTransitionPublishResult::Conflict;
        }
        if (current->run_record.logical_run_id() != run_id) {
            const ScopedRefReadObserverSuppression suppress(*impl_->v3_source, false);
            guard_v2_run_associated_lineages(
                impl_->db, *impl_->v3_source, transaction, owner_scope,
                current->run_record.logical_run_id());
        }
        std::optional<ProgramRunLineage> current_lineage;
        {
            auto read = load_run_lineage_and_head(impl_->db, owner_scope, run_id);
            if (read.id) {
                {
                    const ScopedRefReadObserverSuppression suppress(*impl_->v3_source, false);
                    guard_stream_layout(
                        transaction,
                        detail::sqlite_v3::route_lineage_stream(
                            impl_->db, *impl_->v3_source, owner_scope, *read.id),
                        false, "lineage", *read.id);
                }
                if (!read.head) {
                    wal_guard.leave();
                    transaction.commit();
                    state_guard.committed();
                    impl_->own_heads.erase(owner_scope, run_id);
                    return ProgramTransitionPublishResult::Conflict;
                }
                current_lineage = std::move(read.head);
            }
        }
        auto takeover = detail::transition::prepare_takeover(
            owner_scope, run_id, expected_journal_head, expected_fence, current->run_record,
            current->journal_record, current_lineage);
        if (!takeover) {
            wal_guard.leave();
            transaction.commit();
            state_guard.committed();
            impl_->own_heads.erase(owner_scope, run_id);
            return ProgramTransitionPublishResult::Conflict;
        }
        detail::sqlite_v3::EmptyV2Cache::ScopedV2Write v2_write(impl_->empty_v2_cache);
        const auto run_record_bytes = detail::RunRecordAccess::canonical_bytes(takeover->run_record);
        update_head(impl_->db, owner_scope, run_id, run_record_bytes, takeover->journal_record,
                    current->migration_plan, "");
        if (takeover->run_lineage) {
            update_lineage_head(impl_->db, *takeover->run_lineage);
            insert_lineage_history(impl_->db, *takeover->run_lineage);
        }
        // The lease the takeover was given ends with it, in the same transaction: the new owner holds no lease.
        if (expected_lease) delete_execution_lease(impl_->db, *expected_lease);
        wal_guard.leave();
        transaction.commit();
        const std::uint64_t next_ep = impl_->logical_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
        impl_->empty_v2_cache.invalidate(next_ep);
        state_guard.committed();
        impl_->own_heads.erase(owner_scope, run_id);
        impl_->run_record_cache.erase(owner_scope, run_id);
        if (takeover->run_lineage) impl_->own_heads.forget_lineage(owner_scope, takeover->run_lineage->lineage_id());
        return ProgramTransitionPublishResult::Published;
    }

    std::unique_ptr<SeededSqliteV3LayoutSource> write_source;
    struct TakeoverEval {
        enum class Kind { Proceed, Stale, Conflict } kind = Kind::Conflict;
        std::optional<detail::transition::TakeoverPublication> takeover;
        bool                                                   seed_run_from_v2     = false;
        bool                                                   seed_lineage_from_v2 = false;
        std::optional<ProgramResult>                           v2_head_terminal_result;
    };
    const auto evaluate_takeover = [&](Transaction& tx) -> TakeoverEval {
        const bool                                  cache_enabled = impl_->v3_codec->kept_budget_bytes() > 0;
        const detail::sqlite_v3::EmptyV2Cache* const empty_v2_ptr =
            cache_enabled ? &impl_->empty_v2_cache : nullptr;
        write_source = std::make_unique<SeededSqliteV3LayoutSource>(
            impl_->db, *impl_->v3_source, owner_scope, kStoreLayoutSerial, cache_enabled, empty_v2_ptr);
        reload_profiles_for_write(*impl_->v3_codec, *write_source);
        const std::optional<std::uint64_t> known_dv =
            cache_enabled ? write_source->data_version() : std::nullopt;
        const auto run_layout = detail::sqlite_v3::route_run_stream(
            impl_->db, *impl_->v3_source, owner_scope, run_id, empty_v2_ptr, known_dv);
        guard_stream_layout(tx, run_layout, true, "run", run_id);
        const LocalV2ReadBackend v2(impl_->db, &impl_->run_record_cache, &impl_->generations);
        const detail::sqlite_v3::SqliteMixedReader reader(
            impl_->db, v2, *impl_->v3_codec, *write_source, &impl_->run_record_cache, false, false, false,
            write_source.get(), empty_v2_ptr);
        std::optional<ProgramRunRecord>      current_run;
        std::optional<ProgramJournalRecord>  current_journal;
        bool                                 seed_run_from_v2 = false;
        std::optional<ProgramResult>         v2_head_terminal_result;
        if (run_layout == detail::sqlite_v3::SqliteStreamLayout::V2) {
            const auto v2_read = load_publication_read(impl_->db, owner_scope, run_id, {}, &impl_->run_record_cache);
            if (!v2_read.head) {
                return TakeoverEval{TakeoverEval::Kind::Conflict};
            }
            if (detail::transition::writer_fence_is_below_stored(
                    expected_fence, v2_read.head->run_record.continuation().fence)) {
                return TakeoverEval{TakeoverEval::Kind::Stale};
            }
            if (!detail::transition::takeover_lease_binds(
                    owner_scope, v2_read.head->run_record, v2_read.lease ? &*v2_read.lease : nullptr,
                    expected_lease)) {
                return TakeoverEval{TakeoverEval::Kind::Conflict};
            }
            seed_run_from_v2        = true;
            v2_head_terminal_result = v2_read.head->run_record.terminal_result();
            current_run             = v2_read.head->run_record;
            current_journal         = v2_read.head->journal_record;
        } else {
            if (reader.writer_is_stale(owner_scope, run_id, expected_fence)) {
                return TakeoverEval{TakeoverEval::Kind::Stale};
            }
            const auto current = reader.v3_current_run(owner_scope, run_id, {}, false);
            if (!current ||
                !detail::transition::takeover_lease_binds(
                    owner_scope, current->run_record, current->lease ? &*current->lease : nullptr,
                    expected_lease)) {
                return TakeoverEval{TakeoverEval::Kind::Conflict};
            }
            current_run     = current->run_record;
            current_journal = current->journal_record;
        }
        std::optional<ProgramRunLineage> current_lineage;
        const auto owner_ord = write_source->find_owner(owner_scope);
        const auto run_ord =
            owner_ord ? write_source->find_run(*owner_ord, run_id) : std::nullopt;
        std::optional<std::string> lin_id;
        if (const auto lin_ord = run_ord ? write_source->run_lineage(*run_ord) : std::nullopt) {
            lin_id = write_source->cached_lineage_id(*lin_ord);
            if (!lin_id) lin_id = detail::sqlite_v3::lookup_lineage_id_by_ordinal(impl_->db, *lin_ord);
            if (!lin_id) {
                return TakeoverEval{TakeoverEval::Kind::Conflict};
            }
        } else if (run_layout == detail::sqlite_v3::SqliteStreamLayout::V2 ||
                   run_layout == detail::sqlite_v3::SqliteStreamLayout::V3Seeded) {
            lin_id = v2.run_lineage_id(owner_scope, run_id);
        }
        bool seed_lineage_from_v2 = false;
        if (lin_id) {
            const auto lin_layout = detail::sqlite_v3::route_lineage_stream(
                impl_->db, *write_source, owner_scope, *lin_id, empty_v2_ptr, known_dv);
            guard_stream_layout(tx, lin_layout, true, "lineage", *lin_id);
            seed_lineage_from_v2 = (lin_layout == detail::sqlite_v3::SqliteStreamLayout::V2);
            current_lineage      = reader.lineage(owner_scope, *lin_id);
            if (!current_lineage) {
                return TakeoverEval{TakeoverEval::Kind::Conflict};
            }
        }
        auto takeover = detail::transition::prepare_takeover(
            owner_scope, run_id, expected_journal_head, expected_fence, *current_run, *current_journal,
            current_lineage);
        if (!takeover) {
            return TakeoverEval{TakeoverEval::Kind::Conflict};
        }
        return TakeoverEval{TakeoverEval::Kind::Proceed, std::move(takeover), seed_run_from_v2,
                            seed_lineage_from_v2, std::move(v2_head_terminal_result)};
    };

    const auto eval = evaluate_takeover(transaction);
    if (eval.kind == TakeoverEval::Kind::Stale) {
        wal_guard.leave();
        transaction.rollback();
        state_guard.rolled_back();
        impl_->own_heads.erase(owner_scope, run_id);
        return ProgramTransitionPublishResult::Stale;
    }
    if (eval.kind == TakeoverEval::Kind::Conflict) {
        wal_guard.leave();
        transaction.rollback();
        state_guard.rolled_back();
        impl_->own_heads.erase(owner_scope, run_id);
        return ProgramTransitionPublishResult::Conflict;
    }

    inject_v3_fault(impl_->hooks, ProgramTransitionFaultPoint::AfterValidate);
    detail::sqlite_v3::SqliteStage stage(impl_->db, *write_source, kStoreLayoutSerial);
    StageCommitRecorder            stage_commit_recorder(impl_->hooks, stage);
    auto write_plan = detail::memory_v3::with_v3_read_scope(
        *write_source, [&](detail::memory_v3::V3ScopedLayout scoped_layout) {
            return detail::memory_v3::plan_v3_takeover(
                stage, scoped_layout, impl_->v3_codec->write_env(),
                detail::memory_v3::TakeoverWrite{owner_scope, expected_journal_head, expected_fence,
                                                 *eval.takeover, expected_lease, eval.seed_run_from_v2,
                                                 eval.seed_lineage_from_v2, eval.v2_head_terminal_result});
        });
    const auto commit_result = execute_v3_staged_write(
        impl_->db, impl_->hooks, transaction, stage, write_plan, write_source.get(),
        !impl_->store_header_is_v3, {}, &wal_guard);
    if (!commit_result.ok()) {
        wal_guard.leave();
        if (commit_result.verdict.kind == detail::memory_v3::VerdictKind::TargetCollected) {
            state_guard.rolled_back();
            impl_->own_heads.erase(owner_scope, run_id);
            return ProgramTransitionPublishResult::Collected;
        }
        if (commit_result.verdict.kind == detail::memory_v3::VerdictKind::RetryableConflict) {
            state_guard.rolled_back();
            impl_->own_heads.erase(owner_scope, run_id);
            return ProgramTransitionPublishResult::Conflict;
        }
        if (commit_result.verdict.kind != detail::memory_v3::VerdictKind::RefMismatch) {
            throw detail::sqlite_v3::SqliteStageRefused(commit_result.verdict);
        }
        Transaction recheck_tx(impl_->db);
        const auto recheck = evaluate_takeover(recheck_tx);
        recheck_tx.rollback();
        if (recheck.kind == TakeoverEval::Kind::Stale) {
            state_guard.rolled_back();
            impl_->own_heads.erase(owner_scope, run_id);
            return ProgramTransitionPublishResult::Stale;
        }
        if (recheck.kind == TakeoverEval::Kind::Conflict) {
            state_guard.rolled_back();
            impl_->own_heads.erase(owner_scope, run_id);
            return ProgramTransitionPublishResult::Conflict;
        }
        throw detail::sqlite_v3::SqliteStageRefused(commit_result.verdict);
    }
    wal_guard.leave();
    transaction.commit();
    impl_->store_header_is_v3 = true;
    state_guard.committed();
    stage.complete_commit();
    impl_->run_record_cache.erase(owner_scope, run_id);
    impl_->own_heads.erase(owner_scope, run_id);
    if (eval.takeover->run_lineage) {
        impl_->own_heads.forget_lineage(owner_scope, eval.takeover->run_lineage->lineage_id());
    }
    return ProgramTransitionPublishResult::Published;
}

namespace {

// The v3 evaluation of one publication inside a transaction its caller holds: the write's own seeded source, its
// validation plan and the relation heads its planner reads. A single publication and every member of a batch run
// it; a member sees what the earlier members of its batch wrote because its source is seeded inside the shared
// transaction, at its turn.
struct V3PublicationEvaluation {
    enum class Kind { Proceed, Stale, Conflict, AlreadyPresent };
    bool                                         stored_history_vouched = false;
    detail::transition::TransitionPlan           plan;
    std::optional<detail::memory_v3::CurrentRun> current;
    std::optional<ProgramChildRelationHead>      parent_before;
    std::optional<ProgramChildRelationHead>      own_before;
    bool                                         seed_run_from_v2             = false;
    bool                                         seed_own_lineage_from_v2     = false;
    bool                                         seed_source_lineage_from_v2  = false;
    bool                                         seed_parent_relation_from_v2 = false;
    bool                                         seed_own_relation_from_v2    = false;
    bool                                         own_relation_read_is_v2      = false;
    std::optional<ProgramResult>                         v2_head_terminal_result;
    std::unique_ptr<SeededSqliteV3LayoutSource>          seeded_source;
    std::unique_ptr<detail::memory_v3::V3ReadKeepScope>  deferred_keeps;
};

struct V3StoreParts {
    sqlite3*                               db;
    detail::sqlite_v3::SqliteLayoutSource& source;
    detail::sqlite_v3::SqliteV3Codec&      codec;
    detail::RunRecordCache&                run_record_cache;
    detail::GenerationCache&               generations;
    const detail::sqlite_v3::EmptyV2Cache& empty_v2_cache;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    // Test access: where the store's evaluations are recorded (null: not recorded).
    mutable detail::PublicationEvaluationLog* evaluations = nullptr;
#endif
};

#if defined(NEOGRAPH_PROGRAM_TESTING)
// Records one evaluation and the history reads it made when it ends, however it ends.
class PublicationEvaluationRecorder {
public:
    PublicationEvaluationRecorder(const V3StoreParts& parts, std::string_view owner_scope, std::string_view run_id,
                                  detail::sqlite_v3::SqliteMixedReads& reads) noexcept
        : log_(parts.evaluations), owner_scope_(owner_scope), run_id_(run_id) {
        reads.count_history_reads(&counts_);
    }
    PublicationEvaluationRecorder(const PublicationEvaluationRecorder&)            = delete;
    PublicationEvaluationRecorder& operator=(const PublicationEvaluationRecorder&) = delete;
    ~PublicationEvaluationRecorder() {
        if (!log_) return;
        try {
            std::lock_guard lock(log_->mutex);
            log_->entries.push_back(detail::SqliteStoreShadowAccess::PublicationEvaluation{
                std::string(owner_scope_), std::string(run_id_), counts_.context_histories, counts_.hook_heads,
                counts_.latest_commands_read, counts_.latest_commands_seeded});
        } catch (...) {
        }
    }

private:
    detail::PublicationEvaluationLog*      log_;
    std::string_view                       owner_scope_;
    std::string_view                       run_id_;
    detail::sqlite_v3::HistoryReadCounts   counts_;
};

#endif
template <class Hint>
V3PublicationEvaluation::Kind evaluate_v3_publication(
    const V3StoreParts& parts,
    const detail::transition::PublicationLockPlan& lock_plan,
    const detail::transition::TransitionRequest&   base,
    const Hint& previous_hint, bool observe_locks,
    bool allow_vouch, V3PublicationEvaluation& out,
    const std::shared_ptr<const detail::OwnHeadHints::VouchedRunHistory>& previous_vouched       = {},
    bool                                                                  capture_deferred_keeps = false) {
    const std::string_view owner_scope    = base.owner_scope;
    const std::string&     run_id         = base.publication.run_record.run_id();
    const std::uint64_t    expected_fence = base.expected_fence;
    const auto&            publication    = base.publication;
    out.stored_history_vouched       = false;
    out.plan                         = {};
    out.current.reset();
    out.parent_before.reset();
    out.own_before.reset();
    out.seed_run_from_v2             = false;
    out.seed_own_lineage_from_v2     = false;
    out.seed_source_lineage_from_v2  = false;
    out.seed_parent_relation_from_v2 = false;
    out.seed_own_relation_from_v2    = false;
    out.own_relation_read_is_v2      = false;
    out.v2_head_terminal_result.reset();
    out.deferred_keeps.reset();

    std::optional<ScopedRefReadObserverSuppression> suppress;
    if (!observe_locks) {
        suppress.emplace(parts.source, false);
    }
    const bool                                  cache_enabled = parts.codec.kept_budget_bytes() > 0;
    const detail::sqlite_v3::EmptyV2Cache* const empty_v2_ptr =
        cache_enabled ? &parts.empty_v2_cache : nullptr;
    if (capture_deferred_keeps && cache_enabled && !parts.source.data_version_unavailable()) {
        out.deferred_keeps =
            std::make_unique<detail::memory_v3::V3ReadKeepScope>(parts.codec.deferred_write_eval_env(nullptr));
    }
    out.seeded_source = std::make_unique<SeededSqliteV3LayoutSource>(
        parts.db, parts.source, owner_scope, kStoreLayoutSerial, cache_enabled, empty_v2_ptr);
    reload_profiles_for_write(parts.codec, *out.seeded_source);
    out.seeded_source->seed_lock_plan(lock_plan);
    const std::optional<std::uint64_t> known_dv =
        cache_enabled ? out.seeded_source->data_version() : std::nullopt;
    const auto resolve_run_layout = [&](std::string_view rid) {
        if (const auto cached = out.seeded_source->cached_run_route(owner_scope, rid)) return *cached;
        return detail::sqlite_v3::route_run_stream(
            parts.db, *out.seeded_source, owner_scope, rid, empty_v2_ptr, known_dv);
    };
    const auto resolve_lineage_layout = [&](std::string_view lid) {
        if (const auto cached = out.seeded_source->cached_lineage_route(owner_scope, lid)) return *cached;
        return detail::sqlite_v3::route_lineage_stream(
            parts.db, *out.seeded_source, owner_scope, lid, empty_v2_ptr, known_dv);
    };
    const auto resolve_relation_layout = [&](std::string_view pid) {
        if (const auto cached = out.seeded_source->cached_relation_route(owner_scope, pid)) return *cached;
        return detail::sqlite_v3::route_relation_stream(
            parts.db, *out.seeded_source, owner_scope, pid, empty_v2_ptr, known_dv);
    };
    const LocalV2ReadBackend v2(parts.db, &parts.run_record_cache, &parts.generations);
    const detail::sqlite_v3::SqliteMixedReader reader(
        parts.db, v2, parts.codec, *out.seeded_source, &parts.run_record_cache, false, false, false,
        out.seeded_source.get(), empty_v2_ptr, {},
        out.deferred_keeps ? out.deferred_keeps->batch() : nullptr);
    if (resolve_run_layout(run_id) == detail::sqlite_v3::SqliteStreamLayout::V2) {
        auto v2_read = load_publication_read(
            parts.db, owner_scope, run_id, publication.run_record.logical_run_id(), &parts.run_record_cache);
        if (v2_read.head) {
            if (detail::transition::writer_fence_is_below_stored(
                    expected_fence, v2_read.head->run_record.continuation().fence)) {
                return V3PublicationEvaluation::Kind::Stale;
            }
            out.seed_run_from_v2        = true;
            out.v2_head_terminal_result = v2_read.head->run_record.terminal_result();
            out.current.emplace(detail::memory_v3::CurrentRun{
                std::move(v2_read.head->run_record), std::move(v2_read.head->journal_record),
                std::move(v2_read.head->migration_plan), std::move(v2_read.head->last_publication_bytes),
                std::move(v2_read.lease)});
        }
    } else {
        if (reader.writer_is_stale(owner_scope, run_id, expected_fence)) {
            return V3PublicationEvaluation::Kind::Stale;
        }
        out.current = reader.v3_current_run(
            owner_scope, run_id, publication.journal_record.id,
            publication.migration_plan.has_value());
    }
    SqliteReads v2_reads(parts.db, owner_scope, &parts.run_record_cache, &parts.generations);
    detail::sqlite_v3::SqliteMixedReads mixed_reads(
        parts.db, owner_scope, v2_reads, parts.codec, *out.seeded_source, &parts.generations, false,
        false, out.seeded_source.get(), empty_v2_ptr, {},
        out.deferred_keeps ? out.deferred_keeps->batch() : nullptr);
    const ProgramExecutionLease* current_lease =
        (out.current && out.current->lease) ? &*out.current->lease : nullptr;
    std::optional<detail::transition::CurrentHead> head;
    if (out.current) head.emplace(out.current->head());
    out.stored_history_vouched =
        allow_vouch && !out.seed_run_from_v2 && out.current && previous_hint &&
        previous_hint->journal_record.id == out.current->journal_record.id;
    if (out.stored_history_vouched) {
        if (previous_hint->latest_command_known) {
            mixed_reads.seed_latest_command(run_id, previous_hint->latest_command);
        }
        if (previous_vouched) {
            mixed_reads.seed_vouched_history(run_id, previous_vouched);
        }
    }
#if defined(NEOGRAPH_PROGRAM_TESTING)
    const PublicationEvaluationRecorder recorder(parts, owner_scope, run_id, mixed_reads);
#endif
    const detail::transition::TransitionRequest request{
        base.owner_scope, base.expected_journal_head, base.expected_fence, base.publication, base.publication_bytes,
        base.safe_point_evidence, base.safe_point_capsule, base.expected_lease, base.next_lease,
        out.stored_history_vouched, base.vouched_publication};
    switch (detail::transition::validate_transition(
        request, head ? &*head : nullptr, current_lease, mixed_reads, out.plan)) {
    case detail::transition::TransitionVerdict::Conflict:
        return V3PublicationEvaluation::Kind::Conflict;
    case detail::transition::TransitionVerdict::AlreadyPresent:
        return V3PublicationEvaluation::Kind::AlreadyPresent;
    case detail::transition::TransitionVerdict::Proceed:
        break;
    }
    if (publication.run_lineage) {
        out.seed_own_lineage_from_v2 =
            (resolve_lineage_layout(publication.run_lineage->lineage_id()) ==
             detail::sqlite_v3::SqliteStreamLayout::V2);
    }
    const ProgramRunLineage* source_lin = publication.fork_source_lineage
                                            ? &*publication.fork_source_lineage
                                            : (publication.recorded_replay_source_lineage
                                                   ? &*publication.recorded_replay_source_lineage
                                                   : nullptr);
    if (source_lin != nullptr) {
        out.seed_source_lineage_from_v2 =
            (resolve_lineage_layout(source_lin->lineage_id()) ==
             detail::sqlite_v3::SqliteStreamLayout::V2);
    }
    if (out.plan.relation_head) {
        out.seed_parent_relation_from_v2 =
            (resolve_relation_layout(out.plan.relation_head->data().parent_run_id) ==
             detail::sqlite_v3::SqliteStreamLayout::V2);
        out.parent_before = mixed_reads.relation_head(
            out.plan.relation_head->data().parent_run_id,
            detail::transition::TransitionReads::Lock::None);
    }
    if (out.plan.closed_relation_head) {
        out.seed_own_relation_from_v2 =
            (resolve_relation_layout(out.plan.closed_relation_head->data().parent_run_id) ==
             detail::sqlite_v3::SqliteStreamLayout::V2);
        out.own_before = mixed_reads.relation_head(
            out.plan.closed_relation_head->data().parent_run_id,
            detail::transition::TransitionReads::Lock::None);
    }
    if (out.plan.own_relation_read && !out.plan.closed_relation_head) {
        out.own_relation_read_is_v2 =
            (resolve_relation_layout(publication.run_record.logical_run_id()) ==
             detail::sqlite_v3::SqliteStreamLayout::V2);
    }
    return V3PublicationEvaluation::Kind::Proceed;
}

}  // namespace

ProgramTransitionPublishResult SQLiteProgramTransitionStore::compare_publish_impl(
    std::string_view owner_scope, std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    const ProgramGraphSafePointEvidence* safe_point_evidence,
    const GraphMigrationCapsule* safe_point_capsule,
    const ProgramExecutionLease* expected_lease,
    const ProgramExecutionLease* next_lease) {
    impl_->opened.check("SQLiteProgramTransitionStore");
#if defined(NEOGRAPH_PROGRAM_TESTING)
    impl_->publication_preparations.fetch_add(1, std::memory_order_relaxed);
#endif
    const auto vouched_publication = detail::transition::prepare_vouched_transition(
        owner_scope, expected_journal_head, expected_fence, publication, safe_point_evidence, safe_point_capsule,
        expected_lease, next_lease);
    if (!vouched_publication) return ProgramTransitionPublishResult::Conflict;
    const std::string_view publication_bytes = vouched_publication->text();

    const std::string              run_id = publication.run_record.run_id();
    const detail::ScopedStoreEntry store_entry(impl_.get());
    std::lock_guard                lock(impl_->mutex);
    // Only a publication that publishes leaves a hint of the run: every other way out forgets it.
    auto previous_entry = impl_->own_heads.get_with_vouched(owner_scope, run_id);
    const std::optional<ProgramOwnHeadHint> previous_hint =
        previous_entry ? std::optional<ProgramOwnHeadHint>(previous_entry->hint) : std::nullopt;
    WriteInMemoryRollbackGuard state_guard(impl_->run_record_cache, *impl_->v3_codec,
                                           impl_->cache_entries_copied_by_writes);
    Transaction           transaction(impl_->db);
    const bool            wal_seqlock_enabled =
        impl_->wal_reader_pool_enabled && !impl_->data_version_unavailable_.load(std::memory_order_relaxed);
    VerifiedWalWriteGuard wal_guard(
        impl_->db, impl_->empty_v2_cache, impl_->writer_last_raw_dv, impl_->logical_epoch_,
        impl_->writer_verified_seq_, wal_seqlock_enabled);
    const auto lock_plan = detail::transition::plan_publication_locks(
        detail::transition::TransitionRequest{
            owner_scope, expected_journal_head, expected_fence, publication, publication_bytes,
            safe_point_evidence, safe_point_capsule, expected_lease, next_lease, false, &*vouched_publication});

    if (impl_->write_format != detail::sqlite_v3::schema::kV3WriteFormat) {
        guard_v2_publication_streams(impl_->db, *impl_->v3_source, transaction, owner_scope, run_id,
                                     publication.run_record.logical_run_id(), lock_plan);
        SqliteReads reads(impl_->db, owner_scope, &impl_->run_record_cache, &impl_->generations);
        auto        first_read    = load_publication_read(impl_->db, owner_scope, run_id,
                                                          publication.run_record.logical_run_id(),
                                                          &impl_->run_record_cache);
        const auto  current_lease = first_read.lease;
        reads.seed(run_id, publication.run_record.logical_run_id(), first_read);
        const auto& current = reads.head_of(run_id);

        std::optional<detail::transition::CurrentHead> head;
        if (current)
            head.emplace(detail::transition::CurrentHead{current->run_record, current->journal_record,
                                                         current->migration_plan,
                                                         current->last_publication_bytes});
        reads.know_head(run_id, current ? &current->run_record : nullptr);
        const bool stored_history_vouched =
            current && previous_hint &&
            previous_hint->journal_record.id == current->journal_record.id;
        detail::transition::TransitionPlan plan;
        const auto verdict = detail::transition::validate_transition(
            {owner_scope, expected_journal_head, expected_fence, publication, publication_bytes,
             safe_point_evidence, safe_point_capsule, expected_lease, next_lease,
             stored_history_vouched, &*vouched_publication},
            head ? &*head : nullptr, current_lease ? &*current_lease : nullptr, reads, plan);
        switch (verdict) {
        case detail::transition::TransitionVerdict::Conflict:
            wal_guard.leave();
            transaction.commit();
            state_guard.committed();
            impl_->own_heads.erase(owner_scope, run_id);
            return ProgramTransitionPublishResult::Conflict;
        case detail::transition::TransitionVerdict::AlreadyPresent:
            wal_guard.leave();
            transaction.commit();
            state_guard.committed();
            impl_->own_heads.erase(owner_scope, run_id);
            return ProgramTransitionPublishResult::AlreadyPresent;
        case detail::transition::TransitionVerdict::Proceed:
            break;
        }

        detail::sqlite_v3::EmptyV2Cache::ScopedV2Write v2_write(impl_->empty_v2_cache);
        const auto run_record_bytes = detail::RunRecordAccess::canonical_bytes(publication.run_record);
        const auto& migration_plan   = current ? current->migration_plan : publication.migration_plan;
        if (current)
            update_head(impl_->db, owner_scope, run_id, run_record_bytes, publication.journal_record,
                        migration_plan, publication_bytes);
        else
            insert_head(impl_->db, owner_scope, run_id, run_record_bytes, publication.journal_record,
                        migration_plan, publication_bytes);
        append_events(impl_->db, owner_scope, run_id, publication.events);
        append_effects(impl_->db, owner_scope, run_id, publication.effects);
        append_javascript_commands(impl_->db, owner_scope, run_id, publication.commands);
        append_context_publication(impl_->db, owner_scope, run_id, publication.context_publication);
        append_synthesis_records(impl_->db, owner_scope, run_id, publication.child_synthesis_records);
        append_hook_outbox_entries(impl_->db, owner_scope, run_id, publication.hook_outbox_entries);
        if (publication.run_lineage) {
            if (plan.lineage_head_exists)
                update_lineage_head(impl_->db, *publication.run_lineage);
            else
                insert_lineage_head(impl_->db, *publication.run_lineage);
            insert_lineage_history(impl_->db, *publication.run_lineage);
            if (publication.run_generation) {
                insert_generation(impl_->db, *publication.run_generation);
                insert_generation_initial_publication(
                    impl_->db, *publication.run_generation, publication_bytes);
            }
            if (!plan.run_lineage_recorded)
                insert_run_lineage(impl_->db, owner_scope, run_id,
                                   publication.run_lineage->lineage_id());
        }
        if (publication.fork_source_lineage) {
            update_lineage_head(impl_->db, *publication.fork_source_lineage);
            insert_lineage_history(impl_->db, *publication.fork_source_lineage);
        }
        if (publication.recorded_replay_source_lineage) {
            update_lineage_head(impl_->db, *publication.recorded_replay_source_lineage);
            insert_lineage_history(impl_->db, *publication.recorded_replay_source_lineage);
        }
        apply_relation_writes(impl_->db, plan.relation_row, plan.relation_head, plan.closed_relation_head);
        if (safe_point_capsule) insert_graph_migration_capsule(impl_->db, *safe_point_capsule);
        if (next_lease)
            insert_execution_lease(impl_->db, *next_lease);
        else if (expected_lease)
            delete_execution_lease(impl_->db, *expected_lease);
        wal_guard.leave();
        transaction.commit();
        const std::uint64_t next_ep = impl_->logical_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
        impl_->empty_v2_cache.invalidate(next_ep);
        state_guard.committed();
        impl_->own_heads.erase(owner_scope, run_id);
        // A record without a terminal result and without runtime-only state is exactly what its stored bytes parse to: the
        // next read of the run finds it cached. A terminal result may carry state that its bytes do not (a live provider
        // cause), so a record that has one is dropped and the next read caches what the stored bytes parse to.
        if (!detail::memory_v3::run_record_is_its_stored_bytes(publication.run_record))
            impl_->run_record_cache.erase(owner_scope, run_id);
        else
            impl_->run_record_cache.put(owner_scope, run_id, run_record_bytes, publication.run_record);
        detail::record_published_head(
            impl_->own_heads, owner_scope, run_id, expected_journal_head, previous_hint,
            publication, current.has_value(), nullptr, false);
        return ProgramTransitionPublishResult::Published;
    }

    using PublishEvalKind = V3PublicationEvaluation::Kind;
    V3PublicationEvaluation eval;
    const V3StoreParts      parts{impl_->db, *impl_->v3_source, *impl_->v3_codec, impl_->run_record_cache,
                             impl_->generations, impl_->empty_v2_cache};
#if defined(NEOGRAPH_PROGRAM_TESTING)
    parts.evaluations = &impl_->publication_evaluations;
#endif
    const detail::transition::TransitionRequest base_request{
        owner_scope, expected_journal_head, expected_fence, publication, publication_bytes,
        safe_point_evidence, safe_point_capsule, expected_lease, next_lease, false, &*vouched_publication};
    const auto evaluate_publication = [&](bool observe_locks, bool allow_vouch,
                                          bool capture_deferred_keeps) {
        return evaluate_v3_publication(
            parts, lock_plan, base_request, previous_hint, observe_locks, allow_vouch, eval,
            previous_entry ? previous_entry->vouched
                           : std::shared_ptr<const detail::OwnHeadHints::VouchedRunHistory>{},
            capture_deferred_keeps);
    };

    switch (evaluate_publication(true, true, true)) {
    case PublishEvalKind::Stale:
        wal_guard.leave();
        transaction.rollback();
        state_guard.rolled_back();
        impl_->own_heads.erase(owner_scope, run_id);
        return ProgramTransitionPublishResult::Stale;
    case PublishEvalKind::Conflict:
        wal_guard.leave();
        transaction.rollback();
        state_guard.rolled_back();
        impl_->own_heads.erase(owner_scope, run_id);
        return ProgramTransitionPublishResult::Conflict;
    case PublishEvalKind::AlreadyPresent:
        wal_guard.leave();
        transaction.rollback();
        state_guard.rolled_back();
        impl_->own_heads.erase(owner_scope, run_id);
        return ProgramTransitionPublishResult::AlreadyPresent;
    case PublishEvalKind::Proceed:
        break;
    }

    inject_v3_fault(impl_->hooks, ProgramTransitionFaultPoint::AfterValidate);
    detail::sqlite_v3::SqliteStage stage(impl_->db, *eval.seeded_source, kStoreLayoutSerial);
    StageCommitRecorder            stage_commit_recorder(impl_->hooks, stage);
    const detail::transition::TransitionRequest request{
        owner_scope, expected_journal_head, expected_fence, publication, publication_bytes,
        safe_point_evidence, safe_point_capsule, expected_lease, next_lease,
        eval.stored_history_vouched, &*vouched_publication};
    auto write_plan = detail::memory_v3::with_v3_read_scope(
        *eval.seeded_source, [&](detail::memory_v3::V3ScopedLayout scoped_layout) {
            return detail::memory_v3::plan_v3_publication(
                stage, scoped_layout, impl_->v3_codec->write_env(),
                detail::memory_v3::PublicationWrite{
                    request, eval.plan, std::move(eval.parent_before), std::move(eval.own_before),
                    eval.seed_run_from_v2, eval.seed_own_lineage_from_v2, eval.seed_source_lineage_from_v2,
                    eval.seed_parent_relation_from_v2, eval.seed_own_relation_from_v2,
                    eval.own_relation_read_is_v2, eval.v2_head_terminal_result});
        });
    const auto commit_result = execute_v3_staged_write(
        impl_->db, impl_->hooks, transaction, stage, write_plan, eval.seeded_source.get(),
        !impl_->store_header_is_v3, {}, &wal_guard);
    if (!commit_result.ok()) {
        wal_guard.leave();
        if (commit_result.verdict.kind == detail::memory_v3::VerdictKind::TargetCollected) {
            state_guard.rolled_back();
            impl_->own_heads.erase(owner_scope, run_id);
            return ProgramTransitionPublishResult::Collected;
        }
        if (commit_result.verdict.kind == detail::memory_v3::VerdictKind::RetryableConflict) {
            state_guard.rolled_back();
            impl_->own_heads.erase(owner_scope, run_id);
            return ProgramTransitionPublishResult::Conflict;
        }
        if (commit_result.verdict.kind != detail::memory_v3::VerdictKind::RefMismatch) {
            throw detail::sqlite_v3::SqliteStageRefused(commit_result.verdict);
        }
        Transaction recheck_tx(impl_->db);
        const auto recheck = evaluate_publication(false, false, false);
        recheck_tx.rollback();
        if (recheck == PublishEvalKind::Stale) {
            state_guard.rolled_back();
            impl_->own_heads.erase(owner_scope, run_id);
            return ProgramTransitionPublishResult::Stale;
        }
        if (recheck == PublishEvalKind::Conflict) {
            state_guard.rolled_back();
            impl_->own_heads.erase(owner_scope, run_id);
            return ProgramTransitionPublishResult::Conflict;
        }
        if (recheck == PublishEvalKind::AlreadyPresent) {
            state_guard.rolled_back();
            impl_->own_heads.erase(owner_scope, run_id);
            return ProgramTransitionPublishResult::AlreadyPresent;
        }
        throw detail::sqlite_v3::SqliteStageRefused(commit_result.verdict);
    }
    // What the in-memory state takes after the COMMIT is built before it: after the COMMIT nothing below can throw
    // (every step is noexcept; the stage, fresh, refuses only a second commit, and its commit actions are noexcept),
    // so a publication whose rows are durable is answered Published.
    std::vector<detail::memory_v3::StreamId> mutated_streams;
    mutated_streams.reserve(write_plan.segments.size());
    for (const auto& seg : write_plan.segments) {
        mutated_streams.push_back(detail::memory_v3::StreamId{seg.key.kind, seg.key.subject});
    }
    const auto run_record_bytes = detail::RunRecordAccess::canonical_bytes(publication.run_record);
    const bool keeps_record     = detail::memory_v3::run_record_is_its_stored_bytes(publication.run_record);
    wal_guard.leave();
    transaction.commit();
    impl_->store_header_is_v3 = true;
    state_guard.committed();
    stage.complete_commit();
    if (eval.deferred_keeps) {
        eval.deferred_keeps->commit_excluding(mutated_streams);
    }
    if (publication.run_generation) {
        impl_->generations.put(owner_scope, publication.run_generation->lineage_id(),
                               publication.run_generation->generation(), *publication.run_generation);
    }
    impl_->own_heads.erase(owner_scope, run_id);
    if (!keeps_record)
        impl_->run_record_cache.erase(owner_scope, run_id);
    else
        impl_->run_record_cache.put(owner_scope, run_id, run_record_bytes, publication.run_record);
    detail::record_published_head(
        impl_->own_heads, owner_scope, run_id, expected_journal_head, previous_hint,
        publication, eval.current.has_value(),
        previous_entry ? std::move(previous_entry->vouched) : nullptr, true);
    return ProgramTransitionPublishResult::Published;
}

namespace {

// The errors a member of a batch answers alone: the typed refusals of its stage and of its plan, and the typed errors
// that say something about its own data or limits. Everything else that a member throws (a plain std::runtime_error
// from below, a SQLite status as text, an allocation failure, anything unclassified) fails the batch: the batch never
// goes on with the next member after an error it cannot name.
// A record error says something about a member's data when it names the bytes or the content of a record; the codes
// that name the store's codec setup (a profile, a codec, a version this build does not hold) or its resources (an
// allocation) are not the member's.
bool record_error_is_about_data(detail::record_v3::RecordV3ErrorCode code) noexcept {
    using Code = detail::record_v3::RecordV3ErrorCode;
    switch (code) {
        case Code::Truncated:
        case Code::NonMinimalHead:
        case Code::IndefiniteLength:
        case Code::ReservedAdditionalInfo:
        case Code::UnsupportedSimpleValue:
        case Code::UnsupportedTag:
        case Code::WrongMajorType:
        case Code::IntegerOutOfRange:
        case Code::DepthExceeded:
        case Code::TrailingBytes:
        case Code::BadHeader:
        case Code::BodyTooLarge:
        case Code::BodyLengthMismatch:
        case Code::EntryCountMismatch:
        case Code::BadEntry:
        case Code::BadOwnId:
        case Code::BadFramePosition:
        case Code::FrameBroken:
        case Code::BadRecordText:
        case Code::NotCanonical:
        case Code::UnknownFormat:
        case Code::UnknownTable:
        case Code::WrongStream:
        case Code::UndeclaredMember:
        case Code::PresenceMismatch:
        case Code::TypeMismatch:
        case Code::BadToken:
        case Code::BadDigest:
        case Code::BadUtf8:
        case Code::UnsortedMapKeys:
        case Code::UnsupportedFloat:
        case Code::TupleLengthMismatch:
        case Code::WrongTargetFormat:
        case Code::MissingReference:
        case Code::AmbiguousReference:
        case Code::ReferenceMismatch:
        case Code::ReferenceCycle:
        case Code::DuplicateEntry:
        case Code::BadScope:
        case Code::BadReference:
        case Code::IdMismatch:
        case Code::CorruptBody:
        case Code::NoSegmentForStream:
        case Code::BadPeers:
        case Code::UnusedPeer:
            return true;
        default:
            return false;
    }
}

bool is_members_own_error(const std::exception_ptr& error) {
    try {
        std::rethrow_exception(error);
    } catch (const detail::sqlite_v3::SqliteStageRefused&) {
        return true;
    } catch (const detail::sqlite_v3::SqliteV3Error& store_error) {
        // An integer or a bind beyond SQLite's range: the member's own data.
        return store_error.reason() == detail::sqlite_v3::SqliteV3ErrorReason::IntegerOutOfRange ||
               store_error.reason() == detail::sqlite_v3::SqliteV3ErrorReason::BindLengthExceeded;
    } catch (const detail::memory_v3::WriteRefused&) {
        return true;
    } catch (const detail::memory_v3::StoredSegmentCorrupt&) {
        return true;
    } catch (const detail::memory_v3::HistoryCorrupt&) {
        return true;
    } catch (const detail::record_v3::RecordV3Error& record) {
        return record_error_is_about_data(record.code());
    } catch (...) {
        return false;
    }
}

constexpr std::string_view kSavepointSql        = "SAVEPOINT neograph_publication_member";
constexpr std::string_view kRollbackToSavepoint = "ROLLBACK TO neograph_publication_member";
constexpr std::string_view kReleaseSavepoint    = "RELEASE neograph_publication_member";

}  // namespace

std::vector<ProgramPublicationMemberResult> SQLiteProgramTransitionStore::compare_publish_batch_sync(
    std::vector<ProgramPublicationCall> calls) {
    impl_->opened.check("SQLiteProgramTransitionStore");
    if (impl_->write_format != detail::sqlite_v3::schema::kV3WriteFormat)
        return SyncProgramTransitionStore::compare_publish_batch_sync(std::move(calls));
    if (calls.empty()) throw std::invalid_argument("A publication batch needs at least one member");
    {
        std::set<std::pair<std::string, std::string>> runs;
        for (const auto& call : calls) {
            if (!runs.emplace(call.owner_scope, call.publication.run_record.run_id()).second)
                throw std::invalid_argument("A publication batch publishes each run at most once");
        }
    }
    // The checks a single publication makes before its transaction, per member (a refusal there is the member's
    // Conflict and reads nothing).
    std::vector<detail::PreparedPublicationCall> members;
    members.reserve(calls.size());
    for (auto& call : calls) {
        detail::PreparedPublicationCall member{std::move(call), std::nullopt, nullptr};
        try {
#if defined(NEOGRAPH_PROGRAM_TESTING)
            impl_->publication_preparations.fetch_add(1, std::memory_order_relaxed);
#endif
            member.vouched = detail::transition::prepare_vouched_transition(
                member.call.owner_scope, member.call.expected_journal_head, member.call.expected_fence,
                member.call.publication, nullptr, nullptr,
                member.call.expected_lease ? &*member.call.expected_lease : nullptr,
                member.call.next_lease ? &*member.call.next_lease : nullptr);
        } catch (const neograph::detail::JsonLimitExceeded&) {
            // The member's own publication is over a document limit: its own typed error, as when it is published
            // alone (the commit queue answers it on its caller's thread); the other members are decided without it.
            member.error = std::current_exception();
        } catch (...) {
            auto error = std::current_exception();
            if (!is_members_own_error(error)) {
                std::vector<ProgramPublicationMemberResult> failed(calls.size());
                for (auto& result : failed) result.error = error;
                return failed;
            }
            member.error = std::move(error);
        }
        members.push_back(std::move(member));
    }
    return compare_publish_prepared_batch(std::move(members));
}

std::vector<ProgramPublicationMemberResult> SQLiteProgramTransitionStore::run_prepared_batch(
    SyncProgramTransitionStore& store, std::vector<detail::PreparedPublicationCall> members) {
    return static_cast<SQLiteProgramTransitionStore&>(store).compare_publish_prepared_batch(std::move(members));
}

// The batch over members whose preparation (the checks before any state is read, and the vouched text) was made: by
// compare_publish_batch_sync, or on the caller's thread by the commit queue, which never queues a refused member.
std::vector<ProgramPublicationMemberResult> SQLiteProgramTransitionStore::compare_publish_prepared_batch(
    std::vector<detail::PreparedPublicationCall> members) {
    detail::note_store_method(detail::StoreMethod::ComparePublishBatch);
    using Result = ProgramTransitionPublishResult;
    std::vector<ProgramPublicationMemberResult> results(members.size());
    for (std::size_t i = 0; i < members.size(); ++i) results[i].error = members[i].error;

    const auto fail_batch = [&results](const std::exception_ptr& error) {
        for (auto& result : results) {
            result.result = Result::Conflict;
            result.error  = error;
        }
        return results;
    };

    impl_->opened.check("SQLiteProgramTransitionStore");
    const detail::ScopedStoreEntry store_entry(impl_.get());
    std::lock_guard                lock(impl_->mutex);
    const V3StoreParts             parts{impl_->db, *impl_->v3_source, *impl_->v3_codec, impl_->run_record_cache,
                             impl_->generations, impl_->empty_v2_cache};
#if defined(NEOGRAPH_PROGRAM_TESTING)
    parts.evaluations = &impl_->publication_evaluations;
#endif
    // One guard for the batch: a batch that does not commit leaves the cache and the codec as they were.
    WriteInMemoryRollbackGuard batch_guard(impl_->run_record_cache, *impl_->v3_codec,
                                           impl_->cache_entries_copied_by_writes);
    // What each member changes in memory, run after the shared COMMIT in member order and dropped otherwise. Each step
    // is built at its member's turn (the record's bytes included) and is noexcept: after the COMMIT nothing can fail a
    // member whose rows are durable.
    std::vector<std::function<void()>> after_commit;
    // The own-head hints as the earlier members of the batch, made one by one, would have left them. A member's hint
    // change is applied at its turn to a copy of the store's hints (made at the first change that a later member may
    // read) and, after the COMMIT, in member order, to the store's hints: the same change both times. A member reads a
    // hint only when both hold it, so a hint the store forgot meanwhile is forgotten for the batch as well. The copy
    // ends with the batch, whether it commits or not.
    using HintChange = std::function<void(detail::OwnHeadHints&)>;  // each noexcept, as the steps above
    std::optional<detail::OwnHeadHints> hints_one_by_one;
    std::vector<HintChange>             hint_changes;
    const auto change_hints = [&](std::size_t member, HintChange change) {
        if (member + 1 < members.size()) {
            if (!hints_one_by_one) hints_one_by_one.emplace(detail::OwnHeadHints::CopyOf{impl_->own_heads});
            change(*hints_one_by_one);
        }
        hint_changes.push_back(std::move(change));
    };
    const auto hint_one_by_one = [&](const std::string& owner, const std::string& run_id) {
        auto hint = impl_->own_heads.get_with_vouched(owner, run_id);
        if (hint && hints_one_by_one) hint = hints_one_by_one->get_with_vouched(owner, run_id);
        return hint;
    };
    // A published member's stage and the source it was planned against live until its commit actions ran.
    struct PublishedMember {
        std::unique_ptr<SeededSqliteV3LayoutSource>        source;
        std::unique_ptr<detail::sqlite_v3::SqliteStage>    stage;
        std::unique_ptr<detail::memory_v3::V3ReadKeepScope> deferred_keeps;
    };
    std::vector<PublishedMember> published;
    bool                                                         header_is_v3 = impl_->store_header_is_v3;
    bool                                                         admitted     = false;
    try {
        Transaction           transaction(impl_->db);
        const bool            wal_seqlock_enabled =
            impl_->wal_reader_pool_enabled && !impl_->data_version_unavailable_.load(std::memory_order_relaxed);
        VerifiedWalWriteGuard wal_guard(
            impl_->db, impl_->empty_v2_cache, impl_->writer_last_raw_dv, impl_->logical_epoch_,
            impl_->writer_verified_seq_, wal_seqlock_enabled);
        for (std::size_t i = 0; i < members.size(); ++i) {
            if (results[i].error) continue;
            auto&             call   = members[i].call;
            const std::string owner  = call.owner_scope;
            const std::string run_id = call.publication.run_record.run_id();
            const auto forget = [owner, run_id](detail::OwnHeadHints& hints) noexcept { hints.erase(owner, run_id); };
            // Refused before any state is read: the run's hint stays, as a single publication refused there leaves it.
            if (!members[i].vouched) {
                results[i].result = Result::Conflict;
                continue;
            }
            const ProgramExecutionLease* expected_lease = call.expected_lease ? &*call.expected_lease : nullptr;
            const ProgramExecutionLease* next_lease     = call.next_lease ? &*call.next_lease : nullptr;
            const auto                   previous_entry = hint_one_by_one(owner, run_id);
            const std::optional<ProgramOwnHeadHint> previous_hint =
                previous_entry ? std::optional<ProgramOwnHeadHint>(previous_entry->hint) : std::nullopt;
#if defined(NEOGRAPH_PROGRAM_TESTING)
            {
                const bool stored     = impl_->own_heads.get(owner, run_id).has_value();
                const bool one_by_one = hint_one_by_one(owner, run_id).has_value();
                auto&      counts     = impl_->batch_hints;
                counts.members.fetch_add(1, std::memory_order_relaxed);
                if (stored) counts.with_a_stored_hint.fetch_add(1, std::memory_order_relaxed);
                if (one_by_one) counts.with_a_hint_one_by_one.fetch_add(1, std::memory_order_relaxed);
                if (stored && !one_by_one) counts.stored_hint_not_one_by_one.fetch_add(1, std::memory_order_relaxed);
            }
#endif
            const detail::transition::TransitionRequest base{
                owner, call.expected_journal_head, call.expected_fence, call.publication, members[i].vouched->text(),
                nullptr, nullptr, expected_lease, next_lease, false, &*members[i].vouched};
            const auto lock_plan = detail::transition::plan_publication_locks(base);

            exec(impl_->db, kSavepointSql);
            auto       codec_before = impl_->v3_codec->snapshot_profile_state();
            const auto refuse       = [&](Result verdict, std::exception_ptr error) {
                exec(impl_->db, kRollbackToSavepoint);
                exec(impl_->db, kReleaseSavepoint);
                impl_->v3_codec->restore_profile_state(std::move(codec_before));
                results[i].result = verdict;
                // A refusal with a verdict forgets the run's hint, as a single publication's does; a member's own error
                // leaves it, as a single publication that throws does.
                if (!error) change_hints(i, forget);
                results[i].error = std::move(error);
            };
            const auto as_result = [](V3PublicationEvaluation::Kind kind) {
                switch (kind) {
                    case V3PublicationEvaluation::Kind::Stale:          return Result::Stale;
                    case V3PublicationEvaluation::Kind::AlreadyPresent: return Result::AlreadyPresent;
                    default:                                            return Result::Conflict;
                }
            };
            try {
                V3PublicationEvaluation eval;
                const auto              kind = evaluate_v3_publication(
                    parts, lock_plan, base, previous_hint, true, true, eval,
                    previous_entry ? previous_entry->vouched
                                   : std::shared_ptr<const detail::OwnHeadHints::VouchedRunHistory>{},
                    true);
                if (kind != V3PublicationEvaluation::Kind::Proceed) {
                    refuse(as_result(kind), nullptr);
                    continue;
                }
                inject_v3_fault(impl_->hooks, ProgramTransitionFaultPoint::AfterValidate);
                auto stage = std::make_unique<detail::sqlite_v3::SqliteStage>(impl_->db, *eval.seeded_source,
                                                                              kStoreLayoutSerial);
                const detail::transition::TransitionRequest request{
                    owner, call.expected_journal_head, call.expected_fence, call.publication, members[i].vouched->text(),
                    nullptr, nullptr, expected_lease, next_lease, eval.stored_history_vouched, &*members[i].vouched};
                auto write_plan = detail::memory_v3::with_v3_read_scope(
                    *eval.seeded_source, [&](detail::memory_v3::V3ScopedLayout scoped_layout) {
                        return detail::memory_v3::plan_v3_publication(
                            *stage, scoped_layout, impl_->v3_codec->write_env(),
                            detail::memory_v3::PublicationWrite{
                                request, eval.plan, std::move(eval.parent_before), std::move(eval.own_before),
                                eval.seed_run_from_v2, eval.seed_own_lineage_from_v2,
                                eval.seed_source_lineage_from_v2, eval.seed_parent_relation_from_v2,
                                eval.seed_own_relation_from_v2, eval.own_relation_read_is_v2,
                                eval.v2_head_terminal_result});
                    });
                // A refusal of the stage rolls the member back to its savepoint, never the batch's transaction.
                const auto commit_result = execute_v3_staged_write(
                    impl_->db, impl_->hooks, transaction, *stage, write_plan, eval.seeded_source.get(), !header_is_v3,
                    [db = impl_->db] { exec(db, kRollbackToSavepoint); });
                if (!commit_result.ok()) {
                    if (commit_result.verdict.kind == detail::memory_v3::VerdictKind::TargetCollected) {
                        refuse(Result::Collected, nullptr);
                        continue;
                    }
                    if (commit_result.verdict.kind == detail::memory_v3::VerdictKind::RetryableConflict) {
                        refuse(Result::Conflict, nullptr);
                        continue;
                    }
                    if (commit_result.verdict.kind != detail::memory_v3::VerdictKind::RefMismatch) {
                        refuse(Result::Conflict,
                               std::make_exception_ptr(detail::sqlite_v3::SqliteStageRefused(commit_result.verdict)));
                        continue;
                    }
                    // A compare-and-set that matched no row. Inside the batch's IMMEDIATE transaction no other
                    // connection writes, and the member's own rows were rolled back to its savepoint, so the member is
                    // evaluated again on exactly the state its plan was read from: the evaluation admits it again and the
                    // member gets the stage refusal a single publication gets when its re-check admits it (the single
                    // path re-checks in a new transaction, where another connection's commit can refuse it). That the
                    // re-evaluation admits the member is an invariant of the batch: if it ever does not, the member was
                    // planned on another state than the one it is read at, and the batch fails.
                    V3PublicationEvaluation recheck;
                    if (evaluate_v3_publication(parts, lock_plan, base, previous_hint, false, false,
                                                recheck, {}, false) != V3PublicationEvaluation::Kind::Proceed) {
                        throw std::logic_error(
                            "SQLite v3 store: a publication batch member's re-evaluation refuses the state it was "
                            "planned on");
                    }
                    refuse(Result::Conflict,
                           std::make_exception_ptr(detail::sqlite_v3::SqliteStageRefused(commit_result.verdict)));
                    continue;
                }
                exec(impl_->db, kReleaseSavepoint);
                header_is_v3 = true;
                admitted     = true;
                auto* const            staged           = stage.get();
                const bool             had_current      = eval.current.has_value();
                const std::string_view run_record_bytes = detail::RunRecordAccess::canonical_bytes(call.publication.run_record);
                const bool             keeps_record     = detail::memory_v3::run_record_is_its_stored_bytes(call.publication.run_record);
                std::vector<detail::memory_v3::StreamId> member_mutated_streams;
                member_mutated_streams.reserve(write_plan.segments.size());
                for (const auto& seg : write_plan.segments) {
                    member_mutated_streams.push_back(detail::memory_v3::StreamId{seg.key.kind, seg.key.subject});
                }
                detail::memory_v3::V3ReadKeepScope* const deferred_ptr = eval.deferred_keeps.get();
                published.push_back(PublishedMember{
                    std::move(eval.seeded_source), std::move(stage), std::move(eval.deferred_keeps)});
                // noexcept: the stage, fresh, refuses only a second commit, and its commit actions are noexcept; every
                // other step is noexcept. `calls` (holding `call.publication.run_record`) outlives `after_commit`.
                after_commit.emplace_back([this, staged, deferred_ptr,
                                           member_mutated_streams = std::move(member_mutated_streams),
                                           &call, owner, run_id,
                                           run_record_bytes, keeps_record]() noexcept {
                    staged->complete_commit();
                    if (deferred_ptr != nullptr) {
                        deferred_ptr->commit_excluding(member_mutated_streams);
                    }
                    if (call.publication.run_generation) {
                        impl_->generations.put(owner, call.publication.run_generation->lineage_id(),
                                               call.publication.run_generation->generation(),
                                               *call.publication.run_generation);
                    }
                    if (!keeps_record)
                        impl_->run_record_cache.erase(owner, run_id);
                    else
                        impl_->run_record_cache.put(owner, run_id, run_record_bytes, call.publication.run_record);
                });
                change_hints(i, [&call, owner, run_id, previous_entry, previous_hint,
                                 had_current](detail::OwnHeadHints& hints) noexcept {
                    hints.erase(owner, run_id);
                    detail::record_published_head(
                        hints, owner, run_id, call.expected_journal_head, previous_hint, call.publication,
                        had_current, previous_entry ? previous_entry->vouched : nullptr, true);
                });
                results[i].result = Result::Published;
            } catch (...) {
                auto error = std::current_exception();
                // A member's own error answers that member alone only while the batch's transaction is still open:
                // a step below that ended it (a rollback of the whole transaction) ends the batch.
                if (!is_members_own_error(error) || sqlite3_get_autocommit(impl_->db) != 0) throw;
                refuse(Result::Conflict, std::move(error));
            }
        }
        // A batch that admitted no member wrote nothing: its refusals stand as a single publication's do.
        wal_guard.leave();
        if (admitted) {
            transaction.commit();
        } else {
            transaction.rollback();
        }
    } catch (...) {
        // The batch's error: its transaction was rolled back (the guard of the transaction), the guard of the batch
        // restores the cache and the codec, nothing queued runs, and every member gets this error, no verdict.
        return fail_batch(std::current_exception());
    }
    if (admitted) {
        impl_->store_header_is_v3 = true;
        batch_guard.committed();
    } else {
        batch_guard.rolled_back();
    }
    for (auto& action : after_commit) action();
    for (auto& change : hint_changes) change(impl_->own_heads);
    return results;
}

}  // namespace neograph::program
