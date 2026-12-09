#include "sqlite_v3_reencode.h"

#include "canonical_json.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "sqlite_statement_cache.h"
#include "sqlite_v3_error.h"
#include "transition_validator.h"
#include "v3_v2_reencode_planner.h"

#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3 {
namespace {

class ReencStmt final {
public:
    ReencStmt(sqlite3* db, std::string_view sql) : db_(db), stmt_(db, sql) {}

    [[nodiscard]] sqlite3_stmt* get() const noexcept { return stmt_.get(); }

    [[nodiscard]] bool step_row() const {
        const int rc = sqlite3_step(stmt_.get());
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        throw std::runtime_error(std::string("SQLite reencode step failed: ") + sqlite3_errmsg(db_));
    }

    void step_done() const {
        if (step_row()) {
            throw std::runtime_error("SQLite reencode expected no result row");
        }
    }

    void reset() const {
        (void)sqlite3_reset(stmt_.get());
        (void)sqlite3_clear_bindings(stmt_.get());
    }

private:
    sqlite3*        db_ = nullptr;
    PooledStatement stmt_;
};

class ReencTxGuard final {
public:
    explicit ReencTxGuard(sqlite3* db) noexcept : db_(db) {}
    ~ReencTxGuard() {
        if (active_) {
            char* err = nullptr;
            (void)sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, &err);
            sqlite3_free(err);
        }
    }
    ReencTxGuard(const ReencTxGuard&)            = delete;
    ReencTxGuard& operator=(const ReencTxGuard&) = delete;

    void begin_deferred() {
        const ReencStmt stmt(db_, schema::kBeginDeferredSql);
        stmt.step_done();
        active_ = true;
    }

    void begin_immediate() {
        const ReencStmt stmt(db_, schema::kBeginImmediateSql);
        stmt.step_done();
        active_ = true;
    }

    void commit() {
        const ReencStmt stmt(db_, schema::kCommitSql);
        stmt.step_done();
        active_ = false;
    }

    void rollback() {
        if (!active_) return;
        const ReencStmt stmt(db_, schema::kRollbackSql);
        stmt.step_done();
        active_ = false;
    }

private:
    sqlite3* db_     = nullptr;
    bool     active_ = false;
};

sqlite3_int64 to_i64(std::uint64_t value) {
    if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw std::runtime_error("SQLite reencode integer exceeds signed 64-bit SQLite range");
    }
    return static_cast<sqlite3_int64>(value);
}

void bind_i64(sqlite3* db, sqlite3_stmt* stmt, int idx, std::uint64_t value) {
    if (sqlite3_bind_int64(stmt, idx, to_i64(value)) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

void bind_opt_i64(sqlite3* db, sqlite3_stmt* stmt, int idx, std::optional<std::uint64_t> value) {
    if (!value) {
        if (sqlite3_bind_null(stmt, idx) != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
    } else {
        bind_i64(db, stmt, idx, *value);
    }
}

void bind_text(sqlite3* db, sqlite3_stmt* stmt, int idx, std::string_view text) {
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw std::runtime_error("SQLite reencode text exceeds bind limit");
    }
    const char* ptr = text.empty() ? "" : text.data();
    if (sqlite3_bind_text(stmt, idx, ptr, static_cast<int>(text.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

void bind_opt_text(sqlite3* db, sqlite3_stmt* stmt, int idx, const std::optional<std::string>& text) {
    if (!text) {
        if (sqlite3_bind_null(stmt, idx) != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
    } else {
        bind_text(db, stmt, idx, *text);
    }
}

void bind_blob(sqlite3* db, sqlite3_stmt* stmt, int idx, std::string_view bytes) {
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw std::runtime_error("SQLite reencode blob exceeds bind limit");
    }
    const char* ptr = bytes.empty() ? "" : bytes.data();
    if (sqlite3_bind_blob(stmt, idx, ptr, static_cast<int>(bytes.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

void bind_opt_blob(sqlite3* db, sqlite3_stmt* stmt, int idx, const std::optional<std::string>& bytes) {
    if (!bytes) {
        if (sqlite3_bind_null(stmt, idx) != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
    } else {
        bind_blob(db, stmt, idx, *bytes);
    }
}

std::uint64_t read_u64(sqlite3_stmt* stmt, int col) {
    const sqlite3_int64 v = sqlite3_column_int64(stmt, col);
    if (v < 0) {
        throw std::runtime_error("SQLite reencode read negative integer column");
    }
    return static_cast<std::uint64_t>(v);
}

std::string read_col_bytes(sqlite3_stmt* stmt, int col, bool is_blob) {
    const void* raw = is_blob ? sqlite3_column_blob(stmt, col) : sqlite3_column_text(stmt, col);
    const int   len = sqlite3_column_bytes(stmt, col);
    if ((!raw && len != 0) || len < 0) {
        throw std::runtime_error("SQLite reencode read invalid column");
    }
    return std::string(static_cast<const char*>(raw ? raw : ""), static_cast<std::size_t>(len));
}

std::optional<std::string> read_opt_blob(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) return std::nullopt;
    return read_col_bytes(stmt, col, true);
}

std::uint64_t stream_kind_code(record_v3::StreamKind kind) {
    const auto* entry = record_v3::find_stream_kind(kind);
    if (!entry) {
        throw std::invalid_argument("unknown StreamKind");
    }
    return entry->code;
}

struct V2TablesPresent {
    bool run_heads               = false;
    bool events                  = false;
    bool effects                 = false;
    bool commands                = false;
    bool contexts                = false;
    bool syntheses               = false;
    bool hooks                   = false;
    bool lineage_heads           = false;
    bool generations             = false;
    bool generation_publications = false;
    bool lineage_history         = false;
    bool lineage_runs            = false;
    bool capsules                = false;
    bool leases                  = false;
    bool relation_heads          = false;
    bool relation_rows           = false;
};

V2TablesPresent detect_v2_tables(sqlite3* db) {
    V2TablesPresent mask;
    const ReencStmt stmt(
        db, "SELECT name FROM main.sqlite_master WHERE type = 'table' AND name LIKE 'program_%';");
    while (stmt.step_row()) {
        const std::string name = read_col_bytes(stmt.get(), 0, false);
        if (name == "program_transition_run_heads_v2") mask.run_heads = true;
        else if (name == "program_transition_event_log_v2") mask.events = true;
        else if (name == "program_transition_effect_log_v2") mask.effects = true;
        else if (name == "program_transition_javascript_command_log_v2") mask.commands = true;
        else if (name == "program_transition_context_log_v1") mask.contexts = true;
        else if (name == "program_transition_synthesis_log_v1") mask.syntheses = true;
        else if (name == "program_transition_hook_outbox_log_v1") mask.hooks = true;
        else if (name == "program_run_lineage_heads_v1") mask.lineage_heads = true;
        else if (name == "program_run_generations_v1") mask.generations = true;
        else if (name == "program_run_generation_publications_v1") mask.generation_publications = true;
        else if (name == "program_run_lineage_history_v1") mask.lineage_history = true;
        else if (name == "program_run_lineage_runs_v1") mask.lineage_runs = true;
        else if (name == "program_graph_migration_capsules_v1") mask.capsules = true;
        else if (name == "program_execution_leases_v1") mask.leases = true;
        else if (name == "program_child_relation_heads_v1") mask.relation_heads = true;
        else if (name == "program_child_relations_v1") mask.relation_rows = true;
    }
    return mask;
}

struct PersistedMigrationState {
    bool          exists              = false;
    std::uint64_t status              = 0;
    std::uint64_t pass_count          = 0;
    std::uint64_t reencoded_runs      = 0;
    std::uint64_t reencoded_lineages  = 0;
    std::uint64_t reencoded_relations = 0;
};

PersistedMigrationState load_migration_state(sqlite3*                  db,
                                             const SqliteV3Statements& sql,
                                             std::string_view          owner_scope,
                                             std::string_view          name) {
    PersistedMigrationState state;
    const ReencStmt stmt(db, sql.select_migration_state);
    bind_text(db, stmt.get(), 1, owner_scope);
    bind_text(db, stmt.get(), 2, name);
    if (stmt.step_row()) {
        state.exists              = true;
        state.status              = read_u64(stmt.get(), 0);
        state.pass_count          = read_u64(stmt.get(), 1);
        state.reencoded_runs      = read_u64(stmt.get(), 2);
        state.reencoded_lineages  = read_u64(stmt.get(), 3);
        state.reencoded_relations = read_u64(stmt.get(), 4);
    }
    return state;
}

void upsert_migration_state(sqlite3*                   db,
                            const SqliteV3Statements&  sql,
                            std::string_view           owner_scope,
                            std::string_view           name,
                            std::uint64_t              db_status,
                            std::uint64_t              pass_count,
                            std::uint64_t              reencoded_runs,
                            std::uint64_t              reencoded_lineages,
                            std::uint64_t              reencoded_relations,
                            std::uint64_t              skipped_live,
                            std::uint64_t              skipped_seeded,
                            std::string_view           detail) {
    const ReencStmt stmt(db, sql.upsert_migration_state);
    bind_text(db, stmt.get(), 1, owner_scope);
    bind_text(db, stmt.get(), 2, name);
    bind_i64(db, stmt.get(), 3, db_status);
    bind_i64(db, stmt.get(), 4, pass_count);
    bind_i64(db, stmt.get(), 5, reencoded_runs);
    bind_i64(db, stmt.get(), 6, reencoded_lineages);
    bind_i64(db, stmt.get(), 7, reencoded_relations);
    bind_i64(db, stmt.get(), 8, skipped_live);
    bind_i64(db, stmt.get(), 9, skipped_seeded);
    bind_text(db, stmt.get(), 10, detail);
    stmt.step_done();
}

struct RunRawHead {
    std::string                run_record_bytes;
    std::string                journal_record_bytes;
    std::optional<std::string> migration_plan_bytes;
    std::string                last_publication_bytes;
    std::size_t                capsule_count = 0;
};

struct LineageRawMeta {
    std::string head_bytes;
    std::size_t gen_count          = 0;
    std::size_t history_count      = 0;
    std::size_t gen_pub_count      = 0;
    std::size_t lineage_runs_count = 0;
};

struct RelationRawMeta {
    std::string head_bytes;
    std::size_t row_count = 0;
};

std::optional<std::uint64_t> find_owner_ordinal(sqlite3* db, const SqliteV3Statements& sql, std::string_view owner) {
    const ReencStmt stmt(db, sql.select_owner_ordinal_by_scope);
    bind_text(db, stmt.get(), 1, owner);
    if (!stmt.step_row()) return std::nullopt;
    return read_u64(stmt.get(), 0);
}

std::uint64_t ensure_owner_ordinal(sqlite3* db, const SqliteV3Statements& sql, std::string_view owner) {
    if (const auto existing = find_owner_ordinal(db, sql, owner)) {
        return *existing;
    }
    std::uint64_t next_ord = 1;
    {
        const ReencStmt stmt(db, sql.select_next_owner_ordinal);
        if (stmt.step_row() && sqlite3_column_type(stmt.get(), 0) != SQLITE_NULL) {
            next_ord = read_u64(stmt.get(), 0) + 1ULL;
        }
    }
    {
        const ReencStmt ins(db, sql.insert_owner);
        bind_i64(db, ins.get(), 1, next_ord);
        bind_text(db, ins.get(), 2, owner);
        ins.step_done();
    }
    {
        const ReencStmt gc_stmt(db, sql.insert_gc_state_if_absent);
        bind_i64(db, gc_stmt.get(), 1, next_ord);
        bind_i64(db, gc_stmt.get(), 2, 0);
        bind_i64(db, gc_stmt.get(), 3, 1);
        gc_stmt.step_done();
    }
    return next_ord;
}

std::optional<std::uint64_t> find_lineage_ordinal(sqlite3* db, const SqliteV3Statements& sql, std::uint64_t owner_ord,
                                                  std::string_view lineage_id) {
    const ReencStmt stmt(db, sql.select_lineage_ordinal_by_id);
    bind_i64(db, stmt.get(), 1, owner_ord);
    bind_text(db, stmt.get(), 2, lineage_id);
    if (!stmt.step_row()) return std::nullopt;
    return read_u64(stmt.get(), 0);
}

std::uint64_t ensure_lineage_ordinal(sqlite3* db, const SqliteV3Statements& sql, std::uint64_t owner_ord,
                                     std::string_view lineage_id) {
    if (const auto existing = find_lineage_ordinal(db, sql, owner_ord, lineage_id)) {
        return *existing;
    }
    std::uint64_t next_ord = 1;
    {
        const ReencStmt stmt(db, sql.select_next_lineage_ordinal);
        if (stmt.step_row() && sqlite3_column_type(stmt.get(), 0) != SQLITE_NULL) {
            next_ord = read_u64(stmt.get(), 0) + 1ULL;
        }
    }
    {
        const ReencStmt ins(db, sql.insert_lineage);
        bind_i64(db, ins.get(), 1, next_ord);
        bind_i64(db, ins.get(), 2, owner_ord);
        bind_text(db, ins.get(), 3, lineage_id);
        ins.step_done();
    }
    return next_ord;
}

std::optional<std::uint64_t> find_run_ordinal(sqlite3* db, const SqliteV3Statements& sql, std::uint64_t owner_ord,
                                              std::string_view run_id) {
    const ReencStmt stmt(db, sql.select_run_ordinal_by_id);
    bind_i64(db, stmt.get(), 1, owner_ord);
    bind_text(db, stmt.get(), 2, run_id);
    if (!stmt.step_row()) return std::nullopt;
    return read_u64(stmt.get(), 0);
}

std::uint64_t ensure_run_ordinal(sqlite3* db, const SqliteV3Statements& sql, std::uint64_t owner_ord,
                                 std::string_view run_id) {
    if (const auto existing = find_run_ordinal(db, sql, owner_ord, run_id)) {
        return *existing;
    }
    std::uint64_t next_ord = 1;
    {
        const ReencStmt stmt(db, sql.select_next_run_ordinal);
        if (stmt.step_row() && sqlite3_column_type(stmt.get(), 0) != SQLITE_NULL) {
            next_ord = read_u64(stmt.get(), 0) + 1ULL;
        }
    }
    {
        const ReencStmt ins(db, sql.insert_run);
        bind_i64(db, ins.get(), 1, next_ord);
        bind_i64(db, ins.get(), 2, owner_ord);
        bind_text(db, ins.get(), 3, run_id);
        bind_opt_i64(db, ins.get(), 4, std::nullopt);
        ins.step_done();
    }
    return next_ord;
}

void exec_delete_by_key(sqlite3* db, std::string_view sql_text, std::string_view owner_scope, std::string_view key) {
    const ReencStmt stmt(db, sql_text);
    bind_text(db, stmt.get(), 1, owner_scope);
    bind_text(db, stmt.get(), 2, key);
    stmt.step_done();
}

void delete_v2_run_rows(sqlite3* db, const V2TablesPresent& mask, std::string_view owner_scope,
                        std::string_view run_id) {
    if (mask.events) {
        exec_delete_by_key(db, "DELETE FROM main.program_transition_event_log_v2 WHERE owner_scope = ?1 AND run_id = ?2;",
                           owner_scope, run_id);
    }
    if (mask.effects) {
        exec_delete_by_key(db, "DELETE FROM main.program_transition_effect_log_v2 WHERE owner_scope = ?1 AND run_id = ?2;",
                           owner_scope, run_id);
    }
    if (mask.commands) {
        exec_delete_by_key(
            db, "DELETE FROM main.program_transition_javascript_command_log_v2 WHERE owner_scope = ?1 AND run_id = ?2;",
            owner_scope, run_id);
    }
    if (mask.contexts) {
        exec_delete_by_key(
            db, "DELETE FROM main.program_transition_context_log_v1 WHERE owner_scope = ?1 AND run_id = ?2;",
            owner_scope, run_id);
    }
    if (mask.syntheses) {
        exec_delete_by_key(
            db, "DELETE FROM main.program_transition_synthesis_log_v1 WHERE owner_scope = ?1 AND run_id = ?2;",
            owner_scope, run_id);
    }
    if (mask.hooks) {
        exec_delete_by_key(
            db, "DELETE FROM main.program_transition_hook_outbox_log_v1 WHERE owner_scope = ?1 AND run_id = ?2;",
            owner_scope, run_id);
    }
    if (mask.capsules) {
        exec_delete_by_key(
            db, "DELETE FROM main.program_graph_migration_capsules_v1 WHERE owner_scope = ?1 AND source_run_id = ?2;",
            owner_scope, run_id);
    }
    if (mask.lineage_runs) {
        exec_delete_by_key(db, "DELETE FROM main.program_run_lineage_runs_v1 WHERE owner_scope = ?1 AND run_id = ?2;",
                           owner_scope, run_id);
    }
    if (mask.leases) {
        exec_delete_by_key(db, "DELETE FROM main.program_execution_leases_v1 WHERE owner_scope = ?1 AND run_id = ?2;",
                           owner_scope, run_id);
    }
    if (mask.run_heads) {
        exec_delete_by_key(db, "DELETE FROM main.program_transition_run_heads_v2 WHERE owner_scope = ?1 AND run_id = ?2;",
                           owner_scope, run_id);
    }
}

void delete_v2_lineage_rows(sqlite3* db, const V2TablesPresent& mask, std::string_view owner_scope,
                            std::string_view lineage_id) {
    if (mask.generation_publications) {
        exec_delete_by_key(
            db, "DELETE FROM main.program_run_generation_publications_v1 WHERE owner_scope = ?1 AND lineage_id = ?2;",
            owner_scope, lineage_id);
    }
    if (mask.generations) {
        exec_delete_by_key(
            db, "DELETE FROM main.program_run_generations_v1 WHERE owner_scope = ?1 AND lineage_id = ?2;",
            owner_scope, lineage_id);
    }
    if (mask.lineage_history) {
        exec_delete_by_key(
            db, "DELETE FROM main.program_run_lineage_history_v1 WHERE owner_scope = ?1 AND lineage_id = ?2;",
            owner_scope, lineage_id);
    }
    if (mask.lineage_runs) {
        exec_delete_by_key(
            db, "DELETE FROM main.program_run_lineage_runs_v1 WHERE owner_scope = ?1 AND lineage_id = ?2;",
            owner_scope, lineage_id);
    }
    if (mask.lineage_heads) {
        exec_delete_by_key(
            db, "DELETE FROM main.program_run_lineage_heads_v1 WHERE owner_scope = ?1 AND lineage_id = ?2;",
            owner_scope, lineage_id);
    }
}

void delete_v2_relation_rows(sqlite3* db, const V2TablesPresent& mask, std::string_view owner_scope,
                             std::string_view parent_run_id) {
    if (mask.relation_rows) {
        exec_delete_by_key(
            db, "DELETE FROM main.program_child_relations_v1 WHERE owner_scope = ?1 AND parent_run_id = ?2;",
            owner_scope, parent_run_id);
    }
    if (mask.relation_heads) {
        exec_delete_by_key(
            db, "DELETE FROM main.program_child_relation_heads_v1 WHERE owner_scope = ?1 AND parent_run_id = ?2;",
            owner_scope, parent_run_id);
    }
}

void write_planned_unit_v3_with_owner(sqlite3*                              db,
                                      const SqliteV3Statements&             sql,
                                      std::uint64_t                         owner_ord,
                                      const memory_v3::PlannedReencodeUnit& unit) {
    const auto& plan = unit.write_plan;

    if (!plan.run_lineages.empty()) {
        const ReencStmt stmt(db, sql.update_run_lineage);
        for (const auto& [run_ord, lin_ord] : plan.run_lineages) {
            stmt.reset();
            bind_i64(db, stmt.get(), 1, lin_ord);
            bind_i64(db, stmt.get(), 2, run_ord);
            stmt.step_done();
            if (sqlite3_changes(db) != 1) {
                throw std::runtime_error("SQLite reencode failed to bind run lineage_ordinal");
            }
        }
    }

    if (!plan.shared_blobs.empty()) {
        std::vector<const memory_v3::SharedBlobRow*> sorted_blobs;
        sorted_blobs.reserve(plan.shared_blobs.size());
        for (const memory_v3::SharedBlobRow& blob : plan.shared_blobs) {
            sorted_blobs.push_back(&blob);
        }
        std::sort(sorted_blobs.begin(), sorted_blobs.end(),
                  [](const memory_v3::SharedBlobRow* a, const memory_v3::SharedBlobRow* b) {
                      return std::tie(a->owner_ordinal, a->digest) < std::tie(b->owner_ordinal, b->digest);
                  });
        const ReencStmt stmt(db, sql.upsert_shared_blob);
        for (const memory_v3::SharedBlobRow* blob : sorted_blobs) {
            stmt.reset();
            bind_i64(db, stmt.get(), 1, blob->owner_ordinal);
            bind_blob(db, stmt.get(), 2, blob->digest);
            bind_i64(db, stmt.get(), 3, blob->codec);
            bind_i64(db, stmt.get(), 4, blob->raw_bytes_len);
            bind_i64(db, stmt.get(), 5, blob->max_rel_depth);
            bind_blob(db, stmt.get(), 6, *blob->body);
            stmt.step_done();
        }
    }

    {
        std::optional<ReencStmt> run_stmt;
        std::optional<ReencStmt> lin_stmt;
        std::optional<ReencStmt> rel_stmt;
        for (const memory_v3::PlannedSegment& ps : plan.segments) {
            std::optional<std::string> peers_col;
            if (!ps.columns.peers.empty()) {
                peers_col = record_v3::encode_transaction_peers(ps.columns.peers);
            }
            switch (ps.key.kind) {
                case record_v3::StreamKind::Run: {
                    if (!run_stmt) run_stmt.emplace(db, sql.insert_run_segment);
                    else run_stmt->reset();
                    bind_i64(db, run_stmt->get(), 1, owner_ord);
                    bind_i64(db, run_stmt->get(), 2, ps.key.subject);
                    bind_i64(db, run_stmt->get(), 3, ps.key.sequence);
                    bind_blob(db, run_stmt->get(), 4, ps.segment.header);
                    bind_blob(db, run_stmt->get(), 5, ps.segment.body);
                    bind_opt_blob(db, run_stmt->get(), 6, peers_col);
                    run_stmt->step_done();
                    break;
                }
                case record_v3::StreamKind::Lineage: {
                    if (!lin_stmt) lin_stmt.emplace(db, sql.insert_lineage_segment);
                    else lin_stmt->reset();
                    bind_i64(db, lin_stmt->get(), 1, owner_ord);
                    bind_i64(db, lin_stmt->get(), 2, ps.key.subject);
                    bind_i64(db, lin_stmt->get(), 3, ps.key.sequence);
                    bind_opt_i64(db, lin_stmt->get(), 4, ps.columns.generation_ordinal);
                    bind_blob(db, lin_stmt->get(), 5, ps.segment.header);
                    bind_blob(db, lin_stmt->get(), 6, ps.segment.body);
                    bind_opt_blob(db, lin_stmt->get(), 7, peers_col);
                    lin_stmt->step_done();
                    break;
                }
                case record_v3::StreamKind::Relation: {
                    if (!rel_stmt) rel_stmt.emplace(db, sql.insert_relation_segment);
                    else rel_stmt->reset();
                    bind_i64(db, rel_stmt->get(), 1, owner_ord);
                    bind_i64(db, rel_stmt->get(), 2, ps.key.subject);
                    bind_i64(db, rel_stmt->get(), 3, ps.key.sequence);
                    bind_opt_i64(db, rel_stmt->get(), 4, ps.columns.child_run_ordinal);
                    bind_blob(db, rel_stmt->get(), 5, ps.segment.header);
                    bind_blob(db, rel_stmt->get(), 6, ps.segment.body);
                    bind_opt_blob(db, rel_stmt->get(), 7, peers_col);
                    rel_stmt->step_done();
                    break;
                }
                default:
                    throw std::invalid_argument("Unsupported stream kind during v2 re-encode");
            }
        }
    }

    const auto insert_digest_rows = [&](std::string_view ins_sql,
                                        const std::vector<memory_v3::PlannedDigestRow>& rows) {
        if (rows.empty()) return;
        const ReencStmt stmt(db, ins_sql);
        for (const auto& r : rows) {
            stmt.reset();
            bind_i64(db, stmt.get(), 1, r.owner);
            bind_i64(db, stmt.get(), 2, r.run);
            bind_blob(db, stmt.get(), 3, r.digest);
            bind_i64(db, stmt.get(), 4, r.run_segment_sequence);
            stmt.step_done();
        }
    };
    insert_digest_rows(sql.insert_effect_id_index, plan.effect_rows);
    insert_digest_rows(sql.insert_capsule_index, plan.capsule_rows);
    insert_digest_rows(sql.insert_synthesis_head_index, plan.synthesis_rows);

    if (!plan.generation_rows.empty()) {
        const ReencStmt stmt(db, sql.insert_generation_index);
        for (const auto& g : plan.generation_rows) {
            stmt.reset();
            bind_i64(db, stmt.get(), 1, g.owner);
            bind_i64(db, stmt.get(), 2, g.lineage);
            bind_i64(db, stmt.get(), 3, g.generation);
            bind_i64(db, stmt.get(), 4, g.locator.lineage_segment_sequence);
            bind_i64(db, stmt.get(), 5, g.locator.run_ordinal);
            bind_i64(db, stmt.get(), 6, g.locator.run_segment_sequence);
            stmt.step_done();
        }
    }

    if (!plan.child_rows.empty()) {
        const ReencStmt stmt(db, sql.insert_child_index);
        for (const auto& c : plan.child_rows) {
            stmt.reset();
            bind_i64(db, stmt.get(), 1, c.owner);
            bind_i64(db, stmt.get(), 2, c.parent.ordinal);
            bind_i64(db, stmt.get(), 3, c.child_run);
            bind_i64(db, stmt.get(), 4, c.relation_segment_sequence);
            stmt.step_done();
        }
    }

    if (!plan.edges.empty()) {
        const ReencStmt stmt(db, sql.insert_segment_edge);
        for (const memory_v3::SegmentEdge& edge : plan.edges) {
            stmt.reset();
            bind_i64(db, stmt.get(), 1, edge.owner);
            bind_i64(db, stmt.get(), 2, stream_kind_code(edge.src.kind));
            bind_i64(db, stmt.get(), 3, edge.src.subject);
            bind_i64(db, stmt.get(), 4, edge.src.sequence);
            bind_i64(db, stmt.get(), 5, stream_kind_code(edge.dst.kind));
            bind_i64(db, stmt.get(), 6, edge.dst.subject);
            bind_i64(db, stmt.get(), 7, edge.dst.sequence);
            bind_i64(db, stmt.get(), 8, static_cast<std::uint64_t>(edge.kind));
            bind_opt_i64(db, stmt.get(), 9,
                         edge.dst.kind == record_v3::StreamKind::Run ? std::optional(edge.dst.subject) : std::nullopt);
            bind_opt_i64(db, stmt.get(), 10,
                         edge.dst.kind == record_v3::StreamKind::Run ? std::optional(edge.dst.sequence) : std::nullopt);
            bind_opt_i64(db, stmt.get(), 11,
                         edge.dst.kind == record_v3::StreamKind::Relation ? std::optional(edge.dst.subject)
                                                                          : std::nullopt);
            bind_opt_i64(db, stmt.get(), 12,
                         edge.dst.kind == record_v3::StreamKind::Relation ? std::optional(edge.dst.sequence)
                                                                          : std::nullopt);
            bind_opt_i64(db, stmt.get(), 13,
                         edge.dst.kind == record_v3::StreamKind::Lineage ? std::optional(edge.dst.subject) : std::nullopt);
            bind_opt_i64(db, stmt.get(), 14,
                         edge.dst.kind == record_v3::StreamKind::Lineage ? std::optional(edge.dst.sequence)
                                                                         : std::nullopt);
            stmt.step_done();
        }
    }

    if (!plan.segment_blob_edges.empty()) {
        std::vector<const memory_v3::SegmentBlobEdge*> sorted_edges;
        sorted_edges.reserve(plan.segment_blob_edges.size());
        for (const memory_v3::SegmentBlobEdge& edge : plan.segment_blob_edges) {
            sorted_edges.push_back(&edge);
        }
        std::sort(sorted_edges.begin(), sorted_edges.end(),
                  [](const memory_v3::SegmentBlobEdge* a, const memory_v3::SegmentBlobEdge* b) {
                      return std::tie(a->owner_ordinal, a->blob_digest, a->src_stream_kind,
                                      a->src_subject_ordinal, a->src_sequence) <
                             std::tie(b->owner_ordinal, b->blob_digest, b->src_stream_kind,
                                      b->src_subject_ordinal, b->src_sequence);
                  });
        const ReencStmt stmt(db, sql.insert_segment_blob_edge);
        for (const memory_v3::SegmentBlobEdge* edge : sorted_edges) {
            stmt.reset();
            bind_i64(db, stmt.get(), 1, edge->owner_ordinal);
            bind_i64(db, stmt.get(), 2, stream_kind_code(edge->src_stream_kind));
            bind_i64(db, stmt.get(), 3, edge->src_subject_ordinal);
            bind_i64(db, stmt.get(), 4, edge->src_sequence);
            bind_blob(db, stmt.get(), 5, edge->blob_digest);
            stmt.step_done();
        }
    }

    if (!plan.lineage_moves.empty()) {
        const ReencStmt stmt(db, sql.insert_lineage_ref_if_absent);
        for (const auto& lm : plan.lineage_moves) {
            stmt.reset();
            bind_i64(db, stmt.get(), 1, owner_ord);
            bind_i64(db, stmt.get(), 2, lm.lineage);
            bind_i64(db, stmt.get(), 3, lm.next.sequence);
            bind_text(db, stmt.get(), 4, lm.next.head_id);
            bind_i64(db, stmt.get(), 5, 0);
            stmt.step_done();
            if (sqlite3_changes(db) != 1) {
                throw std::runtime_error("SQLite reencode lineage_ref already exists");
            }
        }
    }

    if (!plan.run_moves.empty()) {
        const ReencStmt stmt(db, sql.insert_run_ref_if_absent);
        for (const auto& rm : plan.run_moves) {
            stmt.reset();
            bind_i64(db, stmt.get(), 1, owner_ord);
            bind_i64(db, stmt.get(), 2, rm.run);
            bind_i64(db, stmt.get(), 3, rm.next.sequence);
            bind_i64(db, stmt.get(), 4, rm.next.fence);
            bind_text(db, stmt.get(), 5, rm.next.head_id);
            bind_opt_text(db, stmt.get(), 6, rm.next.lease_id);
            bind_opt_i64(db, stmt.get(), 7, rm.next.lease_segment_sequence);
            bind_opt_i64(db, stmt.get(), 8, rm.next.latest_command_sequence);
            bind_i64(db, stmt.get(), 9, 0);
            stmt.step_done();
            if (sqlite3_changes(db) != 1) {
                throw std::runtime_error("SQLite reencode run_ref already exists");
            }
        }
    }

    if (!plan.relation_moves.empty()) {
        const ReencStmt stmt(db, sql.insert_relation_ref_if_absent);
        for (const auto& relm : plan.relation_moves) {
            stmt.reset();
            bind_i64(db, stmt.get(), 1, owner_ord);
            bind_i64(db, stmt.get(), 2, relm.subject.ordinal);
            bind_i64(db, stmt.get(), 3, relm.next.sequence);
            bind_text(db, stmt.get(), 4, relm.next.head_id);
            bind_i64(db, stmt.get(), 5, 0);
            stmt.step_done();
            if (sqlite3_changes(db) != 1) {
                throw std::runtime_error("SQLite reencode relation_ref already exists");
            }
        }
    }

    if (!unit.reencoded_streams.empty()) {
        const ReencStmt stmt(db, sql.insert_reencoded_stream);
        for (const auto& rs : unit.reencoded_streams) {
            stmt.reset();
            bind_i64(db, stmt.get(), 1, rs.owner);
            bind_i64(db, stmt.get(), 2, stream_kind_code(rs.kind));
            bind_i64(db, stmt.get(), 3, rs.subject);
            bind_i64(db, stmt.get(), 4, rs.head_sequence);
            bind_opt_i64(db, stmt.get(), 5, rs.initial_sequence);
            stmt.step_done();
        }
    }
}

void collect_external_dependencies(const memory_v3::V2LineageSnapshot&                  lin,
                                   const std::map<std::string, memory_v3::V2RunSnapshot, std::less<>>& runs,
                                   std::set<std::string, std::less<>>&                  out_lineages,
                                   std::set<std::string, std::less<>>&                  out_runs) {
    std::set<std::string, std::less<>> own_runs(lin.member_run_ids.begin(), lin.member_run_ids.end());
    auto collect_pub = [&](const ProgramTransitionPublication& pub) {
        if (pub.fork_source_lineage && pub.fork_source_lineage->lineage_id() != lin.lineage_id) {
            out_lineages.insert(pub.fork_source_lineage->lineage_id());
        }
        if (pub.recorded_replay_source_lineage &&
            pub.recorded_replay_source_lineage->lineage_id() != lin.lineage_id) {
            out_lineages.insert(pub.recorded_replay_source_lineage->lineage_id());
        }
        if (const auto& f = pub.run_record.fork_source_run_id(); f && !f->empty() && own_runs.count(*f) == 0) {
            out_runs.insert(*f);
        }
        if (pub.recorded_replay_source && !pub.recorded_replay_source->run_id.empty() &&
            own_runs.count(pub.recorded_replay_source->run_id) == 0) {
            out_runs.insert(pub.recorded_replay_source->run_id);
        }
        if (pub.run_generation) {
            if (const auto rep = pub.run_generation->replacement_receipt();
                rep && !rep->source_run_id().empty() && own_runs.count(rep->source_run_id()) == 0) {
                out_runs.insert(rep->source_run_id());
            }
            if (const auto gm = pub.run_generation->graph_migration_receipt();
                gm && !gm->capsule().source_run_id().empty() &&
                own_runs.count(gm->capsule().source_run_id()) == 0) {
                out_runs.insert(gm->capsule().source_run_id());
            }
            if (const auto rst = pub.run_generation->runtime_state_transfer_receipt();
                rst && !rst->source_run_id().empty() && own_runs.count(rst->source_run_id()) == 0) {
                out_runs.insert(rst->source_run_id());
            }
        }
    };
    for (const auto& [g, pub] : lin.generation_initial_publications) {
        (void)g;
        collect_pub(pub);
    }
    for (const auto& rid : own_runs) {
        const auto it = runs.find(rid);
        if (it == runs.end() || it->second.last_publication_bytes.empty()) continue;
        try {
            collect_pub(ProgramTransitionPublication::parse(it->second.last_publication_bytes));
        } catch (...) {
        }
    }
}

void collect_solo_dependencies(const memory_v3::V2RunSnapshot&       run,
                               std::set<std::string, std::less<>>&   out_lineages,
                               std::set<std::string, std::less<>>&   out_runs) {
    if (run.last_publication_bytes.empty()) return;
    try {
        const auto pub = ProgramTransitionPublication::parse(run.last_publication_bytes);
        if (pub.fork_source_lineage) out_lineages.insert(pub.fork_source_lineage->lineage_id());
        if (pub.recorded_replay_source_lineage) out_lineages.insert(pub.recorded_replay_source_lineage->lineage_id());
        if (const auto& f = pub.run_record.fork_source_run_id(); f && !f->empty() && *f != run.run_id) {
            out_runs.insert(*f);
        }
        if (pub.recorded_replay_source && !pub.recorded_replay_source->run_id.empty() &&
            pub.recorded_replay_source->run_id != run.run_id) {
            out_runs.insert(pub.recorded_replay_source->run_id);
        }
    } catch (...) {
    }
}

bool ref_check_has_conflict(sqlite3*                            db,
                            const SqliteV3Statements&           sql,
                            std::optional<std::uint64_t>        owner_ord,
                            record_v3::StreamKind               kind,
                            std::string_view                    id,
                            bool&                               out_seeded) {
    if (!owner_ord) return false;
    if (kind == record_v3::StreamKind::Run) {
        const auto ord = find_run_ordinal(db, sql, *owner_ord, id);
        if (!ord) return false;
        const ReencStmt stmt(db, sql.select_run_ref);
        bind_i64(db, stmt.get(), 1, *owner_ord);
        bind_i64(db, stmt.get(), 2, *ord);
        if (!stmt.step_row()) return false;
        out_seeded = (read_u64(stmt.get(), 6) != 0);
        return true;
    }
    if (kind == record_v3::StreamKind::Lineage) {
        const auto ord = find_lineage_ordinal(db, sql, *owner_ord, id);
        if (!ord) return false;
        const ReencStmt stmt(db, sql.select_lineage_ref);
        bind_i64(db, stmt.get(), 1, *owner_ord);
        bind_i64(db, stmt.get(), 2, *ord);
        if (!stmt.step_row()) return false;
        out_seeded = (read_u64(stmt.get(), 2) != 0);
        return true;
    }
    const auto ord = find_run_ordinal(db, sql, *owner_ord, id);
    if (!ord) return false;
    const ReencStmt stmt(db, sql.select_relation_ref);
    bind_i64(db, stmt.get(), 1, *owner_ord);
    bind_i64(db, stmt.get(), 2, *ord);
    if (!stmt.step_row()) return false;
    out_seeded = (read_u64(stmt.get(), 2) != 0);
    return true;
}

bool reverify_v2_run(sqlite3*                    db,
                     const V2TablesPresent&      mask,
                     std::string_view            owner_scope,
                     std::string_view            run_id,
                     const RunRawHead&           expected,
                     bool                        require_no_lineage) {
    if (mask.leases) {
        const ReencStmt lease_stmt(
            db, "SELECT 1 FROM main.program_execution_leases_v1 WHERE owner_scope = ?1 AND run_id = ?2 LIMIT 1;");
        bind_text(db, lease_stmt.get(), 1, owner_scope);
        bind_text(db, lease_stmt.get(), 2, run_id);
        if (lease_stmt.step_row()) return false;
    }
    if (require_no_lineage && mask.lineage_runs) {
        const ReencStmt lin_stmt(
            db, "SELECT 1 FROM main.program_run_lineage_runs_v1 WHERE owner_scope = ?1 AND run_id = ?2 LIMIT 1;");
        bind_text(db, lin_stmt.get(), 1, owner_scope);
        bind_text(db, lin_stmt.get(), 2, run_id);
        if (lin_stmt.step_row()) return false;
    }
    if (mask.capsules) {
        const ReencStmt cstmt(
            db, "SELECT COUNT(*) FROM main.program_graph_migration_capsules_v1 "
                "WHERE owner_scope = ?1 AND source_run_id = ?2;");
        bind_text(db, cstmt.get(), 1, owner_scope);
        bind_text(db, cstmt.get(), 2, run_id);
        if (!cstmt.step_row() || read_u64(cstmt.get(), 0) != expected.capsule_count) {
            return false;
        }
    } else if (expected.capsule_count != 0) {
        return false;
    }
    const ReencStmt stmt(
        db, "SELECT run_record_bytes, journal_record_bytes, migration_plan_bytes, last_publication_bytes "
            "FROM main.program_transition_run_heads_v2 WHERE owner_scope = ?1 AND run_id = ?2;");
    bind_text(db, stmt.get(), 1, owner_scope);
    bind_text(db, stmt.get(), 2, run_id);
    if (!stmt.step_row()) return false;
    return read_col_bytes(stmt.get(), 0, true) == expected.run_record_bytes &&
           read_col_bytes(stmt.get(), 1, true) == expected.journal_record_bytes &&
           read_opt_blob(stmt.get(), 2) == expected.migration_plan_bytes &&
           read_opt_blob(stmt.get(), 3).value_or("") == expected.last_publication_bytes;
}

bool reverify_v2_lineage(sqlite3*                                       db,
                         const V2TablesPresent&                         mask,
                         std::string_view                               owner_scope,
                         const std::string&                             lineage_id,
                         const LineageRawMeta&                          expected_lin,
                         const std::vector<std::string>&                members,
                         const std::map<std::string, RunRawHead, std::less<>>& raw_runs) {
    {
        const ReencStmt stmt(
            db, "SELECT head_bytes FROM main.program_run_lineage_heads_v1 WHERE owner_scope = ?1 AND lineage_id = ?2;");
        bind_text(db, stmt.get(), 1, owner_scope);
        bind_text(db, stmt.get(), 2, lineage_id);
        if (!stmt.step_row() || read_col_bytes(stmt.get(), 0, true) != expected_lin.head_bytes) {
            return false;
        }
    }
    if (mask.generations) {
        const ReencStmt gstmt(
            db, "SELECT COUNT(*) FROM main.program_run_generations_v1 WHERE owner_scope = ?1 AND lineage_id = ?2;");
        bind_text(db, gstmt.get(), 1, owner_scope);
        bind_text(db, gstmt.get(), 2, lineage_id);
        if (!gstmt.step_row() || read_u64(gstmt.get(), 0) != expected_lin.gen_count) {
            return false;
        }
    } else if (expected_lin.gen_count != 0) {
        return false;
    }
    if (mask.lineage_history) {
        const ReencStmt hstmt(
            db, "SELECT COUNT(*) FROM main.program_run_lineage_history_v1 WHERE owner_scope = ?1 AND lineage_id = ?2;");
        bind_text(db, hstmt.get(), 1, owner_scope);
        bind_text(db, hstmt.get(), 2, lineage_id);
        if (!hstmt.step_row() || read_u64(hstmt.get(), 0) != expected_lin.history_count) {
            return false;
        }
    } else if (expected_lin.history_count != 0) {
        return false;
    }
    if (mask.generation_publications) {
        const ReencStmt pstmt(
            db, "SELECT COUNT(*) FROM main.program_run_generation_publications_v1 "
                "WHERE owner_scope = ?1 AND lineage_id = ?2;");
        bind_text(db, pstmt.get(), 1, owner_scope);
        bind_text(db, pstmt.get(), 2, lineage_id);
        if (!pstmt.step_row() || read_u64(pstmt.get(), 0) != expected_lin.gen_pub_count) {
            return false;
        }
    } else if (expected_lin.gen_pub_count != 0) {
        return false;
    }
    if (mask.lineage_runs) {
        const ReencStmt lstmt(
            db, "SELECT COUNT(*) FROM main.program_run_lineage_runs_v1 WHERE owner_scope = ?1 AND lineage_id = ?2;");
        bind_text(db, lstmt.get(), 1, owner_scope);
        bind_text(db, lstmt.get(), 2, lineage_id);
        if (!lstmt.step_row() || read_u64(lstmt.get(), 0) != expected_lin.lineage_runs_count) {
            return false;
        }
    } else if (expected_lin.lineage_runs_count != 0) {
        return false;
    }
    for (const std::string& rid : members) {
        const auto it = raw_runs.find(rid);
        if (it == raw_runs.end() || !reverify_v2_run(db, mask, owner_scope, rid, it->second, false)) {
            return false;
        }
    }
    return true;
}

bool reverify_v2_relation(sqlite3*               db,
                          const V2TablesPresent& mask,
                          std::string_view       owner_scope,
                          std::string_view       parent_run_id,
                          const RelationRawMeta& expected_rel) {
    {
        const ReencStmt stmt(
            db, "SELECT head_bytes FROM main.program_child_relation_heads_v1 "
                "WHERE owner_scope = ?1 AND parent_run_id = ?2;");
        bind_text(db, stmt.get(), 1, owner_scope);
        bind_text(db, stmt.get(), 2, parent_run_id);
        if (!stmt.step_row() || read_col_bytes(stmt.get(), 0, true) != expected_rel.head_bytes) {
            return false;
        }
    }
    if (mask.relation_rows) {
        const ReencStmt rstmt(
            db, "SELECT COUNT(*), SUM(CASE WHEN open <> 0 THEN 1 ELSE 0 END) "
                "FROM main.program_child_relations_v1 WHERE owner_scope = ?1 AND parent_run_id = ?2;");
        bind_text(db, rstmt.get(), 1, owner_scope);
        bind_text(db, rstmt.get(), 2, parent_run_id);
        if (!rstmt.step_row() || read_u64(rstmt.get(), 0) != expected_rel.row_count) {
            return false;
        }
        if (sqlite3_column_type(rstmt.get(), 1) != SQLITE_NULL && read_u64(rstmt.get(), 1) != 0) {
            return false;
        }
    } else if (expected_rel.row_count != 0) {
        return false;
    }
    return true;
}

}  // namespace

ProgramTransitionLegacyReencodeResult run_sqlite_v3_reencode(
    sqlite3*                                         db,
    const std::shared_ptr<const SqliteV3Statements>& sql,
    const SqliteV3Codec&                             codec,
    const SqliteLayoutSource&                        layout,
    std::string_view                                 owner_scope,
    const ProgramTransitionLegacyReencodeOptions&        options,
    bool*                                            out_mutated,
    const std::function<void()>&                     on_unit_committed) {
    if (out_mutated) *out_mutated = false;
    if (db == nullptr || !sql) {
        throw std::invalid_argument("run_sqlite_v3_reencode requires valid db and sql");
    }
    if (options.migration_name.empty()) {
        throw std::invalid_argument("ProgramTransitionLegacyReencodeOptions::migration_name must not be empty");
    }

    memory_v3::ReencodeOwnerInventory               inventory;
    inventory.owner_scope = std::string(owner_scope);
    std::map<std::string, RunRawHead, std::less<>>      raw_runs;
    std::map<std::string, LineageRawMeta, std::less<>>  raw_lineages;
    std::map<std::string, RelationRawMeta, std::less<>> raw_relations;
    std::map<std::string, memory_v3::ExistingRunHead, std::less<>> known_run_heads;
    std::map<std::pair<std::string, std::string>, memory_v3::ExistingLineageHead> produced_lineage_heads;
    std::set<std::string, std::less<>> loaded_native_lineages;

    V2TablesPresent         tables;
    PersistedMigrationState prev_state;
    {
        ReencTxGuard read_tx(db);
        read_tx.begin_deferred();

        prev_state = load_migration_state(db, *sql, owner_scope, options.migration_name);
        tables     = detect_v2_tables(db);
        if (!tables.run_heads && !tables.lineage_heads && !tables.relation_heads) {
            read_tx.rollback();
            ProgramTransitionLegacyReencodeResult out;
            out.status     = ProgramTransitionLegacyReencodeStatus::NothingToReencode;
            out.pass_count = prev_state.pass_count;
            out.detail     = "no legacy v2 tables present";
            return out;
        }

        if (tables.run_heads) {
            const ReencStmt stmt(
                db, "SELECT run_id, run_record_bytes, journal_record_bytes, migration_plan_bytes, "
                    "last_publication_bytes FROM main.program_transition_run_heads_v2 "
                    "WHERE owner_scope = ?1 ORDER BY run_id ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                std::string run_id   = read_col_bytes(stmt.get(), 0, false);
                RunRawHead  raw;
                raw.run_record_bytes     = read_col_bytes(stmt.get(), 1, true);
                raw.journal_record_bytes = read_col_bytes(stmt.get(), 2, true);
                raw.migration_plan_bytes = read_opt_blob(stmt.get(), 3);
                raw.last_publication_bytes = read_opt_blob(stmt.get(), 4).value_or("");

                ProgramRunRecord     run_rec     = ProgramRunRecord::parse(raw.run_record_bytes);
                ProgramJournalRecord journal_rec = ProgramJournalRecord::parse(raw.journal_record_bytes);
                if (run_rec.owner_scope() != owner_scope || run_rec.run_id() != run_id ||
                    journal_rec.run_id != run_id) {
                    throw std::invalid_argument("Stored SQLite v2 run head binding is corrupt");
                }
                std::optional<MigrationPlan> mp;
                if (raw.migration_plan_bytes) {
                    mp = MigrationPlan::parse(*raw.migration_plan_bytes);
                }

                memory_v3::V2RunSnapshot snap{
                    run_id, std::move(run_rec), std::move(journal_rec), std::move(mp), raw.last_publication_bytes};
                raw_runs.emplace(run_id, std::move(raw));
                inventory.v2_runs.emplace(std::move(run_id), std::move(snap));
            }
        }

        if (tables.leases) {
            const ReencStmt stmt(
                db, "SELECT run_id, lease_id, lease_bytes FROM main.program_execution_leases_v1 "
                    "WHERE owner_scope = ?1;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                const std::string run_id   = read_col_bytes(stmt.get(), 0, false);
                const std::string lease_id = read_col_bytes(stmt.get(), 1, false);
                const auto        lease    = ProgramExecutionLease::parse(read_col_bytes(stmt.get(), 2, true));
                if (lease.owner_scope() != owner_scope || lease.run_id() != run_id || lease.id() != lease_id) {
                    throw std::invalid_argument("Stored SQLite execution lease binding is corrupt");
                }
                if (const auto it = inventory.v2_runs.find(run_id); it != inventory.v2_runs.end()) {
                    it->second.has_active_lease = true;
                }
            }
        }

        if (tables.events) {
            const ReencStmt stmt(
                db, "SELECT run_id, canonical_bytes FROM main.program_transition_event_log_v2 "
                    "WHERE owner_scope = ?1 ORDER BY run_id ASC, sequence ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                const std::string run_id = read_col_bytes(stmt.get(), 0, false);
                const auto        it     = inventory.v2_runs.find(run_id);
                if (it == inventory.v2_runs.end()) continue;
                it->second.events.push_back(ProgramEvent::parse(read_col_bytes(stmt.get(), 1, true)));
            }
        }

        if (tables.effects) {
            const ReencStmt stmt(
                db, "SELECT run_id, canonical_bytes FROM main.program_transition_effect_log_v2 "
                    "WHERE owner_scope = ?1 ORDER BY run_id ASC, sequence ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                const std::string run_id = read_col_bytes(stmt.get(), 0, false);
                const auto        it     = inventory.v2_runs.find(run_id);
                if (it == inventory.v2_runs.end()) continue;
                it->second.effects.push_back(ProgramEffectOutboxEntry::parse(read_col_bytes(stmt.get(), 1, true)));
            }
        }

        if (tables.commands) {
            const ReencStmt stmt(
                db, "SELECT run_id, sequence, coordinate_id, canonical_bytes "
                    "FROM main.program_transition_javascript_command_log_v2 "
                    "WHERE owner_scope = ?1 ORDER BY run_id ASC, sequence ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                const std::string   run_id = read_col_bytes(stmt.get(), 0, false);
                const auto          it     = inventory.v2_runs.find(run_id);
                if (it == inventory.v2_runs.end()) continue;
                const std::uint64_t seq    = read_u64(stmt.get(), 1);
                const std::string   coord  = read_col_bytes(stmt.get(), 2, false);
                auto                entry  = ProgramJavaScriptCommandJournalEntry::parse(read_col_bytes(stmt.get(), 3, true));
                if (entry.sequence() != seq || entry.coordinate_id() != coord) {
                    throw std::invalid_argument("Stored SQLite v2 JavaScript command is corrupt");
                }
                it->second.commands.push_back(std::move(entry));
            }
        }

        if (tables.contexts) {
            const ReencStmt stmt(
                db, "SELECT run_id, sequence, canonical_bytes FROM main.program_transition_context_log_v1 "
                    "WHERE owner_scope = ?1 ORDER BY run_id ASC, sequence ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                const std::string   run_id = read_col_bytes(stmt.get(), 0, false);
                const auto          it     = inventory.v2_runs.find(run_id);
                if (it == inventory.v2_runs.end()) continue;
                const std::uint64_t seq    = read_u64(stmt.get(), 1);
                auto                ctx    = memory_v3::parse_v2_context_publication_bytes(
                    read_col_bytes(stmt.get(), 2, true), it->second.run_record);
                if (ctx.epoch.sequence() != seq) {
                    throw std::invalid_argument("Stored SQLite v2 context sequence disagrees with epoch");
                }
                it->second.contexts.push_back(std::move(ctx));
            }
        }

        if (tables.syntheses) {
            const ReencStmt stmt(
                db, "SELECT run_id, proposal_id, head_id, canonical_bytes "
                    "FROM main.program_transition_synthesis_log_v1 "
                    "WHERE owner_scope = ?1 ORDER BY run_id ASC, sequence ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                const std::string run_id      = read_col_bytes(stmt.get(), 0, false);
                const auto        it          = inventory.v2_runs.find(run_id);
                if (it == inventory.v2_runs.end()) continue;
                const std::string proposal_id = read_col_bytes(stmt.get(), 1, false);
                const std::string head_id     = read_col_bytes(stmt.get(), 2, false);
                auto              entry       = ProgramChildSynthesisRecord::parse(read_col_bytes(stmt.get(), 3, true));
                if (entry.data().proposal.id() != proposal_id || entry.id() != head_id ||
                    entry.data().proposal.data().owner_scope != owner_scope ||
                    entry.data().parent.run.run_id() != run_id) {
                    throw std::invalid_argument("Stored SQLite v2 child synthesis binding is corrupt");
                }
                it->second.syntheses.push_back(std::move(entry));
            }
        }

        if (tables.hooks) {
            const ReencStmt stmt(
                db, "SELECT run_id, invocation_id, head_id, canonical_bytes "
                    "FROM main.program_transition_hook_outbox_log_v1 "
                    "WHERE owner_scope = ?1 ORDER BY run_id ASC, sequence ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                const std::string run_id = read_col_bytes(stmt.get(), 0, false);
                const auto        it     = inventory.v2_runs.find(run_id);
                if (it == inventory.v2_runs.end()) continue;
                const std::string inv_id  = read_col_bytes(stmt.get(), 1, false);
                const std::string head_id = read_col_bytes(stmt.get(), 2, false);
                auto              entry   = HookOutboxEntry::parse(read_col_bytes(stmt.get(), 3, true));
                if (entry.data().invocation.id() != inv_id || entry.id() != head_id) {
                    throw std::invalid_argument("Stored SQLite v2 hook outbox binding is corrupt");
                }
                it->second.hooks.push_back(std::move(entry));
            }
        }

        if (tables.capsules) {
            const ReencStmt stmt(
                db, "SELECT source_run_id, source_lineage_head_id, capsule_id, capsule_bytes "
                    "FROM main.program_graph_migration_capsules_v1 "
                    "WHERE owner_scope = ?1 ORDER BY source_run_id ASC, source_lineage_head_id ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                const std::string source_run_id = read_col_bytes(stmt.get(), 0, false);
                const auto        it            = inventory.v2_runs.find(source_run_id);
                if (it == inventory.v2_runs.end()) continue;
                const std::string head_id    = read_col_bytes(stmt.get(), 1, false);
                const std::string capsule_id = read_col_bytes(stmt.get(), 2, false);
                auto              capsule    = GraphMigrationCapsule::parse(read_col_bytes(stmt.get(), 3, true));
                if (capsule.owner_scope() != owner_scope || capsule.source_run_id() != source_run_id ||
                    capsule.source_lineage_head_id() != head_id || capsule.id() != capsule_id) {
                    throw std::invalid_argument("Stored SQLite v2 capsule binding is corrupt");
                }
                it->second.capsules.push_back(std::move(capsule));
                ++raw_runs.at(source_run_id).capsule_count;
            }
        }

        if (tables.lineage_heads) {
            const ReencStmt stmt(
                db, "SELECT lineage_id, head_bytes FROM main.program_run_lineage_heads_v1 "
                    "WHERE owner_scope = ?1 ORDER BY lineage_id ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                std::string lin_id     = read_col_bytes(stmt.get(), 0, false);
                std::string head_bytes = read_col_bytes(stmt.get(), 1, true);
                auto        head       = ProgramRunLineage::parse(head_bytes);
                if (head.owner_scope() != owner_scope || head.lineage_id() != lin_id) {
                    throw std::invalid_argument("Stored SQLite v2 lineage head binding is corrupt");
                }
                raw_lineages.emplace(lin_id, LineageRawMeta{std::move(head_bytes), 0, 0, 0, 0});
                memory_v3::V2LineageSnapshot snap{lin_id, std::move(head)};
                inventory.v2_lineages.emplace(std::move(lin_id), std::move(snap));
            }
        }

        if (tables.lineage_history) {
            const ReencStmt stmt(
                db, "SELECT lineage_id, head_id, canonical_bytes FROM main.program_run_lineage_history_v1 "
                    "WHERE owner_scope = ?1 ORDER BY lineage_id ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                const std::string lin_id  = read_col_bytes(stmt.get(), 0, false);
                const auto        it      = inventory.v2_lineages.find(lin_id);
                if (it == inventory.v2_lineages.end()) continue;
                const std::string head_id = read_col_bytes(stmt.get(), 1, false);
                auto              entry   = ProgramRunLineage::parse(read_col_bytes(stmt.get(), 2, true));
                if (entry.owner_scope() != owner_scope || entry.lineage_id() != lin_id || entry.id() != head_id) {
                    throw std::invalid_argument("Stored SQLite v2 lineage history binding is corrupt");
                }
                it->second.history.push_back(std::move(entry));
                ++raw_lineages.at(lin_id).history_count;
            }
        }

        if (tables.generations) {
            const ReencStmt stmt(
                db, "SELECT lineage_id, generation, generation_id, canonical_bytes "
                    "FROM main.program_run_generations_v1 WHERE owner_scope = ?1 "
                    "ORDER BY lineage_id ASC, generation ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                const std::string   lin_id = read_col_bytes(stmt.get(), 0, false);
                const auto          it     = inventory.v2_lineages.find(lin_id);
                if (it == inventory.v2_lineages.end()) continue;
                const std::uint64_t g      = read_u64(stmt.get(), 1);
                const std::string   gid    = read_col_bytes(stmt.get(), 2, false);
                auto                gen    = ProgramRunGeneration::parse(read_col_bytes(stmt.get(), 3, true));
                if (gen.owner_scope() != owner_scope || gen.lineage_id() != lin_id || gen.generation() != g ||
                    gen.id() != gid) {
                    throw std::invalid_argument("Stored SQLite v2 generation binding is corrupt");
                }
                it->second.generations.push_back(std::move(gen));
                ++raw_lineages.at(lin_id).gen_count;
            }
        }

        if (tables.generation_publications) {
            const ReencStmt stmt(
                db, "SELECT lineage_id, generation, generation_id, canonical_bytes "
                    "FROM main.program_run_generation_publications_v1 WHERE owner_scope = ?1 "
                    "ORDER BY lineage_id ASC, generation ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                const std::string   lin_id = read_col_bytes(stmt.get(), 0, false);
                const auto          it     = inventory.v2_lineages.find(lin_id);
                if (it == inventory.v2_lineages.end()) continue;
                const std::uint64_t g      = read_u64(stmt.get(), 1);
                const std::string   gid    = read_col_bytes(stmt.get(), 2, false);
                auto pub = ProgramTransitionPublication::parse(read_col_bytes(stmt.get(), 3, true));
                if (!pub.run_generation || pub.run_generation->owner_scope() != owner_scope ||
                    pub.run_generation->lineage_id() != lin_id || pub.run_generation->generation() != g ||
                    pub.run_generation->id() != gid) {
                    throw std::invalid_argument("Stored SQLite v2 generation publication binding is corrupt");
                }
                it->second.generation_initial_publications.emplace(g, std::move(pub));
                ++raw_lineages.at(lin_id).gen_pub_count;
            }
        }

        if (tables.lineage_runs) {
            const ReencStmt stmt(
                db, "SELECT run_id, lineage_id FROM main.program_run_lineage_runs_v1 "
                    "WHERE owner_scope = ?1 ORDER BY run_id ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                const std::string run_id = read_col_bytes(stmt.get(), 0, false);
                const std::string lin_id = read_col_bytes(stmt.get(), 1, false);
                if (const auto r_it = inventory.v2_runs.find(run_id); r_it != inventory.v2_runs.end()) {
                    r_it->second.lineage_id = lin_id;
                }
                if (const auto l_it = inventory.v2_lineages.find(lin_id); l_it != inventory.v2_lineages.end()) {
                    l_it->second.member_run_ids.push_back(run_id);
                    ++raw_lineages.at(lin_id).lineage_runs_count;
                }
            }
        }

        if (tables.relation_heads) {
            const ReencStmt stmt(
                db, "SELECT parent_run_id, head_bytes FROM main.program_child_relation_heads_v1 "
                    "WHERE owner_scope = ?1 ORDER BY parent_run_id ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                std::string parent_id  = read_col_bytes(stmt.get(), 0, false);
                std::string head_bytes = read_col_bytes(stmt.get(), 1, true);
                auto        head       = ProgramChildRelationHead::parse(head_bytes);
                if (head.data().owner_scope != owner_scope || head.data().parent_run_id != parent_id) {
                    throw std::invalid_argument("Stored SQLite v2 child relation head binding is corrupt");
                }
                raw_relations.emplace(parent_id, RelationRawMeta{std::move(head_bytes), 0});
                memory_v3::V2RelationSnapshot snap{parent_id, std::move(head)};
                inventory.v2_relations.emplace(std::move(parent_id), std::move(snap));
            }
        }

        if (tables.relation_rows) {
            const ReencStmt stmt(
                db, "SELECT parent_run_id, child_run_id, row_bytes FROM main.program_child_relations_v1 "
                    "WHERE owner_scope = ?1 ORDER BY parent_run_id ASC, ordinal ASC;");
            bind_text(db, stmt.get(), 1, owner_scope);
            while (stmt.step_row()) {
                const std::string parent_id = read_col_bytes(stmt.get(), 0, false);
                const auto        it        = inventory.v2_relations.find(parent_id);
                if (it == inventory.v2_relations.end()) continue;
                const std::string child_id  = read_col_bytes(stmt.get(), 1, false);
                auto              row       = ProgramChildRelation::parse(read_col_bytes(stmt.get(), 2, true));
                if (row.owner_scope() != owner_scope || row.parent_run_id() != parent_id ||
                    row.child_run_id() != child_id) {
                    throw std::invalid_argument("Stored SQLite v2 child relation row binding is corrupt");
                }
                it->second.rows.push_back(std::move(row));
                ++raw_relations.at(parent_id).row_count;
            }
        }

        if (inventory.v2_runs.empty() && inventory.v2_lineages.empty() && inventory.v2_relations.empty()) {
            read_tx.rollback();
            ProgramTransitionLegacyReencodeResult out;
            out.status     = ProgramTransitionLegacyReencodeStatus::NothingToReencode;
            out.pass_count = prev_state.pass_count;
            out.detail     = "no legacy v2 rows for owner";
            return out;
        }

        if (const auto existing_owner_ord = find_owner_ordinal(db, *sql, owner_scope)) {
            {
                const ReencStmt stmt(db, sql->select_owner_run_refs);
                bind_i64(db, stmt.get(), 1, *existing_owner_ord);
                while (stmt.step_row()) {
                    const std::string   rid     = read_col_bytes(stmt.get(), 0, false);
                    const std::uint64_t r_ord   = read_u64(stmt.get(), 1);
                    const std::uint64_t r_seq   = read_u64(stmt.get(), 2);
                    const bool          from_v2 = read_u64(stmt.get(), 8) != 0;
                    if (from_v2) {
                        inventory.existing_v3.seeded_v3_runs.insert(rid);
                    } else {
                        inventory.existing_v3.native_v3_runs.insert(rid);
                        known_run_heads.emplace(rid, memory_v3::ExistingRunHead{r_ord, r_seq});
                    }
                }
            }
            {
                const ReencStmt stmt(db, sql->select_owner_lineage_refs);
                bind_i64(db, stmt.get(), 1, *existing_owner_ord);
                while (stmt.step_row()) {
                    const std::string lid     = read_col_bytes(stmt.get(), 0, false);
                    const bool        from_v2 = read_u64(stmt.get(), 4) != 0;
                    if (from_v2) {
                        inventory.existing_v3.seeded_v3_lineages.insert(lid);
                    } else {
                        inventory.existing_v3.native_v3_lineages.insert(lid);
                    }
                }
            }
            {
                const ReencStmt stmt(db, sql->select_owner_relation_refs);
                bind_i64(db, stmt.get(), 1, *existing_owner_ord);
                while (stmt.step_row()) {
                    const std::string pid     = read_col_bytes(stmt.get(), 0, false);
                    const bool        from_v2 = read_u64(stmt.get(), 4) != 0;
                    if (from_v2) {
                        inventory.existing_v3.seeded_v3_relations.insert(pid);
                    } else {
                        inventory.existing_v3.native_v3_relations.insert(pid);
                    }
                }
            }
        }

        read_tx.rollback();
    }

    const memory_v3::ReencodeSelectionResult selection = memory_v3::select_and_order_reencode_units(inventory);

    const std::size_t total_eligible = selection.ordered_units.size();
    const std::size_t limit = (options.max_units > 0 && options.max_units < total_eligible)
                                  ? static_cast<std::size_t>(options.max_units)
                                  : total_eligible;
    const std::uint64_t remaining_units = static_cast<std::uint64_t>(total_eligible - limit);

    ProgramTransitionLegacyReencodeResult result;
    result.skipped_live_runs      = selection.skipped_live_runs;
    result.skipped_live_lineages  = selection.skipped_live_lineages;
    result.skipped_open_relations = selection.skipped_open_relations;
    result.skipped_seeded_streams = selection.skipped_seeded_streams;
    result.remaining_units        = remaining_units;
    result.pass_count             = prev_state.pass_count;

    std::uint64_t                      committed_units       = 0;
    bool                               needs_final_state_sync = false;
    std::set<std::string, std::less<>> unavailable_runs;
    std::set<std::string, std::less<>> unavailable_lineages;

    const auto note_phase_b_skip = [&](const memory_v3::SelectedReencodeUnit& u, bool is_seeded) {
        if (committed_units > 0) needs_final_state_sync = true;
        if (is_seeded) {
            ++result.skipped_seeded_streams;
        } else {
            switch (u.kind) {
                case memory_v3::PlannedReencodeUnitKind::Lineage:
                    ++result.skipped_live_lineages;
                    break;
                case memory_v3::PlannedReencodeUnitKind::SoloRun:
                    ++result.skipped_live_runs;
                    break;
                case memory_v3::PlannedReencodeUnitKind::Relation:
                    ++result.skipped_open_relations;
                    break;
            }
        }
        if (u.kind == memory_v3::PlannedReencodeUnitKind::Lineage) {
            unavailable_lineages.insert(u.id);
        }
        for (const auto& rid : u.member_run_ids) {
            unavailable_runs.insert(rid);
        }
    };

    const std::uint64_t next_pass_count = prev_state.pass_count + 1ULL;

    for (std::size_t i = 0; i < limit; ++i) {
        const memory_v3::SelectedReencodeUnit& unit_desc = selection.ordered_units[i];

        // Dependency check against units skipped during earlier iterations of Phase B.
        bool dep_unavailable = false;
        if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::Lineage) {
            std::set<std::string, std::less<>> dep_lin;
            std::set<std::string, std::less<>> dep_runs;
            collect_external_dependencies(inventory.v2_lineages.at(unit_desc.id), inventory.v2_runs, dep_lin,
                                          dep_runs);
            for (const auto& lid : dep_lin) {
                if (unavailable_lineages.count(lid)) {
                    dep_unavailable = true;
                    break;
                }
            }
            for (const auto& rid : dep_runs) {
                if (unavailable_runs.count(rid)) {
                    dep_unavailable = true;
                    break;
                }
            }
        } else if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::SoloRun) {
            std::set<std::string, std::less<>> dep_lin;
            std::set<std::string, std::less<>> dep_runs;
            collect_solo_dependencies(inventory.v2_runs.at(unit_desc.id), dep_lin, dep_runs);
            for (const auto& lid : dep_lin) {
                if (unavailable_lineages.count(lid)) {
                    dep_unavailable = true;
                    break;
                }
            }
            for (const auto& rid : dep_runs) {
                if (unavailable_runs.count(rid)) {
                    dep_unavailable = true;
                    break;
                }
            }
        } else {
            const auto& rel = inventory.v2_relations.at(unit_desc.id);
            if (unavailable_runs.count(rel.parent_run_id)) {
                dep_unavailable = true;
            }
            for (const auto& row : rel.rows) {
                if (unavailable_runs.count(row.child_run_id())) {
                    dep_unavailable = true;
                    break;
                }
            }
        }
        if (dep_unavailable) {
            note_phase_b_skip(unit_desc, false);
            continue;
        }

        ReencTxGuard write_tx(db);
        write_tx.begin_immediate();

        const std::optional<std::uint64_t> existing_owner = find_owner_ordinal(db, *sql, owner_scope);

        // Check existing v3 refs before touching anything.
        bool already_v3_seeded = false;
        bool already_v3_native = false;
        if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::Lineage) {
            bool seeded = false;
            if (ref_check_has_conflict(db, *sql, existing_owner, record_v3::StreamKind::Lineage, unit_desc.id,
                                       seeded)) {
                already_v3_seeded = already_v3_seeded || seeded;
                already_v3_native = !seeded;
            }
            for (const auto& rid : unit_desc.member_run_ids) {
                bool r_seeded = false;
                if (ref_check_has_conflict(db, *sql, existing_owner, record_v3::StreamKind::Run, rid, r_seeded)) {
                    already_v3_seeded = already_v3_seeded || r_seeded;
                    if (!r_seeded) already_v3_native = true;
                }
            }
        } else if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::SoloRun) {
            bool seeded = false;
            if (ref_check_has_conflict(db, *sql, existing_owner, record_v3::StreamKind::Run, unit_desc.id, seeded)) {
                already_v3_seeded = seeded;
                already_v3_native = !seeded;
            }
        } else {
            bool seeded = false;
            if (ref_check_has_conflict(db, *sql, existing_owner, record_v3::StreamKind::Relation, unit_desc.id,
                                       seeded)) {
                already_v3_seeded = seeded;
                already_v3_native = !seeded;
            }
        }

        if (already_v3_seeded) {
            write_tx.rollback();
            note_phase_b_skip(unit_desc, true);
            continue;
        }
        if (already_v3_native) {
            write_tx.rollback();
            if (committed_units > 0) needs_final_state_sync = true;
            continue;
        }

        // Re-verify intact v2 rows & absence of leases.
        bool v2_ok = false;
        if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::Lineage) {
            v2_ok = reverify_v2_lineage(db, tables, owner_scope, unit_desc.id, raw_lineages.at(unit_desc.id),
                                        unit_desc.member_run_ids, raw_runs);
        } else if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::SoloRun) {
            v2_ok = reverify_v2_run(db, tables, owner_scope, unit_desc.id, raw_runs.at(unit_desc.id), true);
        } else {
            v2_ok = reverify_v2_relation(db, tables, owner_scope, unit_desc.id, raw_relations.at(unit_desc.id));
        }
        if (!v2_ok) {
            write_tx.rollback();
            note_phase_b_skip(unit_desc, false);
            continue;
        }

        const std::uint64_t owner_ord = ensure_owner_ordinal(db, *sql, owner_scope);

        const auto lookup_lin = [&](std::string_view lin_id,
                                    std::string_view head_id) -> std::optional<memory_v3::ExistingLineageHead> {
            const auto key = std::make_pair(std::string(lin_id), std::string(head_id));
            if (const auto it = produced_lineage_heads.find(key); it != produced_lineage_heads.end()) {
                return it->second;
            }
            memory_v3::populate_native_v3_lineage_heads(
                layout, codec.env(false), owner_ord, lin_id, produced_lineage_heads, loaded_native_lineages);
            if (const auto it = produced_lineage_heads.find(key); it != produced_lineage_heads.end()) {
                return it->second;
            }
            return std::nullopt;
        };

        const auto lookup_run = [&](std::string_view run_id) -> std::optional<memory_v3::ExistingRunHead> {
            return memory_v3::lookup_native_v3_run_head(layout, owner_ord, run_id, known_run_heads);
        };

        const auto run_ord_of = [&](std::string_view rid) -> std::uint64_t {
            return ensure_run_ordinal(db, *sql, owner_ord, rid);
        };

        memory_v3::PlannedReencodeUnit planned;
        std::uint64_t                  delta_runs      = 0;
        std::uint64_t                  delta_lineages  = 0;
        std::uint64_t                  delta_relations = 0;
        const auto                     enc_env         = codec.env(false);
        const std::size_t              sb_threshold    =
            enc_env.enable_shared_blobs ? enc_env.shared_blob_threshold_bytes : 0;

        if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::Lineage) {
            const std::uint64_t                 lin_ord = ensure_lineage_ordinal(db, *sql, owner_ord, unit_desc.id);
            const memory_v3::V2LineageSnapshot& lin     = inventory.v2_lineages.at(unit_desc.id);
            planned = memory_v3::plan_reencoded_lineage_unit(
                owner_ord, lin_ord, lin, inventory.v2_runs, run_ord_of, lookup_lin, lookup_run, codec.profiles(),
                codec.rules(), codec.write_profile_id(), codec.read_env().dictionaries(),
                sb_threshold, enc_env.shared_blob_write_memo.get());
            delta_lineages = 1;
            delta_runs     = static_cast<std::uint64_t>(lin.generations.size());
        } else if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::SoloRun) {
            const std::uint64_t             run_ord = ensure_run_ordinal(db, *sql, owner_ord, unit_desc.id);
            const memory_v3::V2RunSnapshot& run     = inventory.v2_runs.at(unit_desc.id);
            planned = memory_v3::plan_reencoded_solo_run_unit(
                owner_ord, run_ord, run, lookup_lin, lookup_run, codec.profiles(), codec.rules(),
                codec.write_profile_id(), codec.read_env().dictionaries(),
                sb_threshold, enc_env.shared_blob_write_memo.get());
            delta_runs = 1;
        } else {
            const std::uint64_t                  parent_ord = ensure_run_ordinal(db, *sql, owner_ord, unit_desc.id);
            const memory_v3::V2RelationSnapshot& rel        = inventory.v2_relations.at(unit_desc.id);
            planned = memory_v3::plan_reencoded_relation_unit(
                owner_ord, parent_ord, rel, run_ord_of, lookup_run, codec.profiles(), codec.rules(),
                codec.write_profile_id(), codec.read_env().dictionaries(),
                sb_threshold, enc_env.shared_blob_write_memo.get());
            delta_relations = 1;
        }

        // Delete migrated v2 rows FIRST so v2/v3 stream-guard triggers permit the write.
        if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::Lineage) {
            for (const auto& rid : unit_desc.member_run_ids) {
                delete_v2_run_rows(db, tables, owner_scope, rid);
            }
            delete_v2_lineage_rows(db, tables, owner_scope, unit_desc.id);
        } else if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::SoloRun) {
            delete_v2_run_rows(db, tables, owner_scope, unit_desc.id);
        } else {
            delete_v2_relation_rows(db, tables, owner_scope, unit_desc.id);
        }

        write_planned_unit_v3_with_owner(db, *sql, owner_ord, planned);

        {
            const ReencStmt hdr_stmt(db, sql->raise_store_header_write_format);
            bind_i64(db, hdr_stmt.get(), 1, schema::kV3WriteFormat);
            hdr_stmt.step_done();
        }

        const std::uint64_t new_runs      = result.reencoded_runs + delta_runs;
        const std::uint64_t new_lineages  = result.reencoded_lineages + delta_lineages;
        const std::uint64_t new_relations = result.reencoded_relations + delta_relations;
        const std::uint64_t skipped_live =
            result.skipped_live_runs + result.skipped_live_lineages + result.skipped_open_relations;
        const std::uint64_t total_skipped_now = skipped_live + result.skipped_seeded_streams;
        const bool          will_complete_now = (i + 1 == limit) && (remaining_units == 0) && (total_skipped_now == 0);
        const std::uint64_t db_status         = will_complete_now ? 1ULL : 0ULL;
        const auto          step_status =
            will_complete_now ? ProgramTransitionLegacyReencodeStatus::Completed
                              : ProgramTransitionLegacyReencodeStatus::PartialProgress;
        const std::string step_detail = memory_v3::format_reencode_detail(
            step_status, prev_state.reencoded_runs + new_runs, prev_state.reencoded_lineages + new_lineages,
            prev_state.reencoded_relations + new_relations, skipped_live, result.skipped_seeded_streams,
            remaining_units + static_cast<std::uint64_t>(limit - (i + 1)));

        upsert_migration_state(
            db, *sql, owner_scope, options.migration_name, db_status, next_pass_count,
            prev_state.reencoded_runs + new_runs, prev_state.reencoded_lineages + new_lineages,
            prev_state.reencoded_relations + new_relations, skipped_live, result.skipped_seeded_streams, step_detail);

        write_tx.commit();

        result.reencoded_runs      = new_runs;
        result.reencoded_lineages  = new_lineages;
        result.reencoded_relations = new_relations;
        ++committed_units;

        for (auto& [k, v] : planned.produced_lineage_heads) {
            produced_lineage_heads.insert_or_assign(k, std::move(v));
        }
        for (auto& [k, v] : planned.produced_run_heads) {
            known_run_heads.insert_or_assign(k, v);
        }

        if (out_mutated) *out_mutated = true;
        if (on_unit_committed) on_unit_committed();
    }

    const std::uint64_t total_skipped_live =
        result.skipped_live_runs + result.skipped_live_lineages + result.skipped_open_relations;
    const std::uint64_t total_skipped = total_skipped_live + result.skipped_seeded_streams;
    result.status = memory_v3::compute_reencode_result_status(committed_units, remaining_units, total_skipped);
    if (committed_units > 0) {
        result.pass_count = next_pass_count;
    }
    result.detail = memory_v3::format_reencode_detail(
        result.status, result.reencoded_runs, result.reencoded_lineages, result.reencoded_relations, total_skipped_live,
        result.skipped_seeded_streams, result.remaining_units);

    // Sync final migration_state row if any skip or concurrent native move occurred after the last committed unit.
    if (committed_units > 0 && needs_final_state_sync) {
        ReencTxGuard fix_tx(db);
        fix_tx.begin_immediate();
        const std::string persisted_detail = memory_v3::format_reencode_detail(
            result.status, prev_state.reencoded_runs + result.reencoded_runs,
            prev_state.reencoded_lineages + result.reencoded_lineages,
            prev_state.reencoded_relations + result.reencoded_relations, total_skipped_live,
            result.skipped_seeded_streams, result.remaining_units);
        upsert_migration_state(
            db, *sql, owner_scope, options.migration_name,
            result.status == ProgramTransitionLegacyReencodeStatus::Completed ? 1ULL : 0ULL, result.pass_count,
            prev_state.reencoded_runs + result.reencoded_runs,
            prev_state.reencoded_lineages + result.reencoded_lineages,
            prev_state.reencoded_relations + result.reencoded_relations, total_skipped_live,
            result.skipped_seeded_streams, persisted_detail);
        fix_tx.commit();
        if (out_mutated) *out_mutated = true;
    }

    return result;
}

}  // namespace neograph::program::detail::sqlite_v3
