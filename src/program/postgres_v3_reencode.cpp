#include "postgres_v3_reencode.h"

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "postgres_pipeline.h"
#include "postgres_v3_error.h"
#include "record_v3_error.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "transition_validator.h"
#include "v3_v2_reencode_planner.h"

#include <postgres_v3_schema_generated.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neograph::program::detail::postgres_v3 {
namespace {

constexpr int kMaxUnitAttempts = 5;

struct PgReencResultCloser {
    void operator()(PGresult* res) const noexcept {
        if (res) PQclear(res);
    }
};
using PgReencResultPtr = std::unique_ptr<PGresult, PgReencResultCloser>;

std::string_view cell_sv(PGresult* res, int row, int col) noexcept {
    const char* ptr = PQgetvalue(res, row, col);
    const int   len = PQgetlength(res, row, col);
    if (!ptr || len <= 0) return {};
    return std::string_view(ptr, static_cast<std::size_t>(len));
}

void check_raw_result(PGconn* connection, PGresult* res, std::string_view operation) {
    if (!res) {
        const char* detail = connection ? PQerrorMessage(connection) : nullptr;
        throw std::runtime_error(std::string(operation) + ": " + (detail && *detail ? detail : "null result"));
    }
    const auto status = PQresultStatus(res);
    if (status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK) return;
    const char* detail   = PQresultErrorMessage(res);
    const char* sqlstate = PQresultErrorField(res, PG_DIAG_SQLSTATE);
    throw PostgresV3StatementError(std::string(operation) + ": " + (detail && *detail ? detail : "command failed"),
                                   sqlstate ? sqlstate : "");
}

PgReencResultPtr exec_sql(PGconn* connection, std::string_view sql) {
    const std::string copy(sql);
    detail::note_pg_sync_query(connection);
    PgReencResultPtr res(PQexec(connection, copy.c_str()));
    check_raw_result(connection, res.get(), "PostgreSQL v3 reencode SQL");
    return res;
}

PgReencResultPtr exec_params_res(PGconn* connection, std::string_view sql, std::span<const detail::PgParam> params,
                                 detail::PgWireFormat result_format = detail::PgWireFormat::Text) {
    auto             res = detail::exec_params_formatted(connection, sql, params, result_format);
    PgReencResultPtr out(res.release());
    check_raw_result(connection, out.get(), "PostgreSQL v3 reencode query");
    return out;
}

void validate_pg_text_param(std::string_view value, std::string_view field) {
    if (value.size() > schema::kMaxParamBytes) {
        throw PostgresV3Error(PostgresV3ErrorReason::BindLengthExceeded,
                              "PostgreSQL reencode parameter exceeds bind length limit for " + std::string(field));
    }
    if (value.find('\0') != std::string_view::npos) {
        throw PostgresV3Error(PostgresV3ErrorReason::BindLengthExceeded,
                              "PostgreSQL reencode parameter contains NUL byte for " + std::string(field));
    }
}

std::string format_u64(std::uint64_t value, std::string_view field) {
    if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw PostgresV3Error(PostgresV3ErrorReason::IntegerOutOfRange,
                              "PostgreSQL reencode " + std::string(field) + " exceeds signed 64-bit range");
    }
    return std::to_string(static_cast<std::int64_t>(value));
}

std::uint64_t parse_text_u64(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0) {
        throw std::runtime_error("PostgreSQL reencode read unexpected NULL for " + std::string(field));
    }
    const std::string_view text  = cell_sv(res, row, col);
    std::int64_t           value = 0;
    const auto [ptr, ec]         = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value < 0) {
        throw std::runtime_error("PostgreSQL reencode read invalid integer for " + std::string(field));
    }
    return static_cast<std::uint64_t>(value);
}

std::optional<std::uint64_t> parse_text_opt_u64(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0) return std::nullopt;
    return parse_text_u64(res, row, col, field);
}

std::string parse_text_required(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0) {
        throw std::runtime_error("PostgreSQL reencode read unexpected NULL text for " + std::string(field));
    }
    return std::string(cell_sv(res, row, col));
}

std::optional<std::string> parse_text_opt(PGresult* res, int row, int col) {
    if (PQgetisnull(res, row, col) != 0) return std::nullopt;
    return std::string(cell_sv(res, row, col));
}

bool parse_text_bool(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0) {
        throw std::runtime_error("PostgreSQL reencode read unexpected NULL bool for " + std::string(field));
    }
    const std::string_view v = cell_sv(res, row, col);
    if (v == "t") return true;
    if (v == "f") return false;
    throw std::runtime_error("PostgreSQL reencode read unexpected boolean representation for " + std::string(field));
}

std::uint64_t stream_kind_code(record_v3::StreamKind kind) {
    const auto* entry = record_v3::find_stream_kind(kind);
    if (!entry) {
        throw std::invalid_argument("unknown StreamKind");
    }
    return entry->code;
}

class PgReencTxGuard final {
public:
    PgReencTxGuard(PGconn* connection, std::string_view begin_sql)
        : connection_(connection), reset_scope_(connection) {
        (void)exec_sql(connection_, begin_sql);
        active_ = true;
    }

    ~PgReencTxGuard() {
        if (!active_ || !connection_) return;
#ifdef LIBPQ_HAS_PIPELINING
        if (PQpipelineStatus(connection_) != PQ_PIPELINE_OFF) {
            detail::reset_pg_connection(connection_);
            return;
        }
#endif
        if (PQstatus(connection_) == CONNECTION_OK && PQtransactionStatus(connection_) != PQTRANS_IDLE) {
            const std::string rb(schema::kRollbackSql);
            detail::note_pg_sync_query(connection_);
            PgReencResultPtr res(PQexec(connection_, rb.c_str()));
            (void)res;
        }
        if (PQstatus(connection_) != CONNECTION_OK || PQtransactionStatus(connection_) != PQTRANS_IDLE ||
            PQisnonblocking(connection_) != 0) {
            detail::reset_pg_connection(connection_);
        }
    }

    PgReencTxGuard(const PgReencTxGuard&)            = delete;
    PgReencTxGuard& operator=(const PgReencTxGuard&) = delete;

    void commit() {
        if (!active_) return;
        if (reset_scope_.was_reset()) {
            throw std::runtime_error("PostgreSQL reencode transaction connection was reset before commit");
        }
        const auto  res = exec_sql(connection_, schema::kCommitSql);
        const char* tag = PQcmdStatus(res.get());
        if (!tag || std::string_view(tag) != "COMMIT") {
            throw std::runtime_error("PostgreSQL reencode transaction did not commit");
        }
        active_ = false;
    }

    void rollback() {
        if (!active_) return;
        active_ = false;
        if (!connection_) return;
#ifdef LIBPQ_HAS_PIPELINING
        if (PQpipelineStatus(connection_) != PQ_PIPELINE_OFF) {
            detail::reset_pg_connection(connection_);
            return;
        }
#endif
        if (PQstatus(connection_) == CONNECTION_OK && PQtransactionStatus(connection_) != PQTRANS_IDLE) {
            const auto res = exec_sql(connection_, schema::kRollbackSql);
            (void)res;
        }
        if (PQstatus(connection_) != CONNECTION_OK || PQtransactionStatus(connection_) != PQTRANS_IDLE ||
            PQisnonblocking(connection_) != 0) {
            detail::reset_pg_connection(connection_);
        }
    }

private:
    PGconn*                        connection_ = nullptr;
    detail::PgConnectionResetScope reset_scope_;
    bool                           active_ = false;
};

class PgOwnerSessionLockGuard final {
public:
    PgOwnerSessionLockGuard(PGconn* connection, std::string_view owner_scope)
        : connection_(connection), owner_scope_(owner_scope) {
        validate_pg_text_param(owner_scope_, "owner_scope");
        const std::array<detail::PgParam, 1> params{detail::PgParam::text(owner_scope_)};
        (void)exec_params_res(connection_, schema::kLockOwnerSessionSql, params);
        held_ = true;
    }

    ~PgOwnerSessionLockGuard() {
        if (!held_ || !connection_) return;
        held_ = false;
#ifdef LIBPQ_HAS_PIPELINING
        if (PQpipelineStatus(connection_) != PQ_PIPELINE_OFF) {
            detail::reset_pg_connection(connection_);
            return;
        }
#endif
        if (PQstatus(connection_) == CONNECTION_OK && PQtransactionStatus(connection_) == PQTRANS_IDLE) {
            try {
                const std::array<detail::PgParam, 1> params{detail::PgParam::text(owner_scope_)};
                auto res = detail::exec_params_formatted(connection_, schema::kUnlockOwnerSessionSql, params);
                if (res && PQresultStatus(res.get()) == PGRES_TUPLES_OK) {
                    return;
                }
            } catch (...) {
            }
            detail::reset_pg_connection(connection_);
        } else if (PQstatus(connection_) == CONNECTION_OK) {
            detail::reset_pg_connection(connection_);
        }
    }

    PgOwnerSessionLockGuard(const PgOwnerSessionLockGuard&)            = delete;
    PgOwnerSessionLockGuard& operator=(const PgOwnerSessionLockGuard&) = delete;

    void release() {
        if (!held_) return;
        const std::array<detail::PgParam, 1> params{detail::PgParam::text(owner_scope_)};
        (void)exec_params_res(connection_, schema::kUnlockOwnerSessionSql, params);
        held_ = false;
    }

private:
    PGconn*     connection_ = nullptr;
    std::string owner_scope_;
    bool        held_ = false;
};

void require_idle_reenc_connection(PGconn* connection) {
    if (!connection) {
        throw std::invalid_argument("run_postgres_v3_reencode requires a valid PGconn");
    }
    if (PQstatus(connection) != CONNECTION_OK) {
        throw std::runtime_error("PostgreSQL reencode requires an open PGconn");
    }
    if (PQtransactionStatus(connection) != PQTRANS_IDLE) {
        throw std::runtime_error("PostgreSQL reencode requires an idle connection outside an existing transaction");
    }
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

V2TablesPresent detect_v2_tables(PGconn* connection) {
    V2TablesPresent mask;
    const auto      res = exec_sql(
        connection,
        "SELECT c.relname FROM pg_catalog.pg_class c "
        "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = current_schema() AND c.relkind = 'r' AND c.relname LIKE 'neograph_program_%';");
    const int n = PQntuples(res.get());
    for (int i = 0; i < n; ++i) {
        const std::string_view name = cell_sv(res.get(), i, 0);
        if (name == "neograph_program_transition_run_heads_v2") mask.run_heads = true;
        else if (name == "neograph_program_transition_event_log_v2") mask.events = true;
        else if (name == "neograph_program_transition_effect_log_v2") mask.effects = true;
        else if (name == "neograph_program_transition_javascript_command_log_v2") mask.commands = true;
        else if (name == "neograph_program_transition_context_log_v1") mask.contexts = true;
        else if (name == "neograph_program_transition_synthesis_log_v1") mask.syntheses = true;
        else if (name == "neograph_program_transition_hook_outbox_log_v1") mask.hooks = true;
        else if (name == "neograph_program_run_lineage_heads_v1") mask.lineage_heads = true;
        else if (name == "neograph_program_run_generations_v1") mask.generations = true;
        else if (name == "neograph_program_run_generation_publications_v1") mask.generation_publications = true;
        else if (name == "neograph_program_run_lineage_history_v1") mask.lineage_history = true;
        else if (name == "neograph_program_run_lineage_runs_v1") mask.lineage_runs = true;
        else if (name == "neograph_program_graph_migration_capsules_v1") mask.capsules = true;
        else if (name == "neograph_program_execution_leases_v1") mask.leases = true;
        else if (name == "neograph_program_child_relation_heads_v1") mask.relation_heads = true;
        else if (name == "neograph_program_child_relations_v1") mask.relation_rows = true;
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

PersistedMigrationState load_migration_state(PGconn*          connection,
                                             std::string_view owner_scope,
                                             std::string_view name) {
    validate_pg_text_param(owner_scope, "owner_scope");
    validate_pg_text_param(name, "migration_name");
    PersistedMigrationState state;
    const std::string       p1(owner_scope);
    const std::string       p2(name);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};
    const auto                           res = exec_params_res(connection, schema::kSelectMigrationStateSql, params);
    if (PQntuples(res.get()) > 0) {
        state.exists              = true;
        state.status              = parse_text_u64(res.get(), 0, 0, "migration_state.status");
        state.pass_count          = parse_text_u64(res.get(), 0, 1, "migration_state.pass_count");
        state.reencoded_runs      = parse_text_u64(res.get(), 0, 2, "migration_state.reencoded_runs");
        state.reencoded_lineages  = parse_text_u64(res.get(), 0, 3, "migration_state.reencoded_lineages");
        state.reencoded_relations = parse_text_u64(res.get(), 0, 4, "migration_state.reencoded_relations");
    }
    return state;
}

void upsert_migration_state(PGconn*          connection,
                            std::string_view owner_scope,
                            std::string_view name,
                            std::uint64_t    db_status,
                            std::uint64_t    pass_count,
                            std::uint64_t    reencoded_runs,
                            std::uint64_t    reencoded_lineages,
                            std::uint64_t    reencoded_relations,
                            std::uint64_t    skipped_live,
                            std::uint64_t    skipped_seeded,
                            std::string_view detail_str) {
    validate_pg_text_param(owner_scope, "owner_scope");
    validate_pg_text_param(name, "migration_name");
    validate_pg_text_param(detail_str, "migration_state.detail");
    const std::string p1(owner_scope);
    const std::string p2(name);
    const std::string p3 = format_u64(db_status, "migration_state.status");
    const std::string p4 = format_u64(pass_count, "migration_state.pass_count");
    const std::string p5 = format_u64(reencoded_runs, "migration_state.reencoded_runs");
    const std::string p6 = format_u64(reencoded_lineages, "migration_state.reencoded_lineages");
    const std::string p7 = format_u64(reencoded_relations, "migration_state.reencoded_relations");
    const std::string p8 = format_u64(skipped_live, "migration_state.skipped_live");
    const std::string p9 = format_u64(skipped_seeded, "migration_state.skipped_seeded");
    const std::string p10(detail_str);
    const std::array<detail::PgParam, 10> params{
        detail::PgParam::text(p1), detail::PgParam::text(p2), detail::PgParam::text(p3),
        detail::PgParam::text(p4), detail::PgParam::text(p5), detail::PgParam::text(p6),
        detail::PgParam::text(p7), detail::PgParam::text(p8), detail::PgParam::text(p9),
        detail::PgParam::text(p10),
    };
    (void)exec_params_res(connection, schema::kUpsertMigrationStateSql, params);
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

std::optional<std::uint64_t> find_owner_ordinal(PGconn* connection, std::string_view owner) {
    const std::string                    p1(owner);
    const std::array<detail::PgParam, 1> params{detail::PgParam::text(p1)};
    const auto                           res = exec_params_res(connection, schema::kSelectOwnerOrdinalByScopeSql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return parse_text_u64(res.get(), 0, 0, "owner.ordinal");
}

std::uint64_t ensure_owner_ordinal(PGconn* connection, std::string_view owner) {
    if (const auto existing = find_owner_ordinal(connection, owner)) {
        return *existing;
    }
    const std::string                    p1(owner);
    const std::array<detail::PgParam, 1> params{detail::PgParam::text(p1)};
    const auto                           ins = exec_params_res(connection, schema::kInsertOwnerWithGcStateSql, params);
    if (PQntuples(ins.get()) > 0 && PQgetisnull(ins.get(), 0, 0) == 0) {
        return parse_text_u64(ins.get(), 0, 0, "owner.ordinal");
    }
    if (const auto retry_found = find_owner_ordinal(connection, owner)) {
        return *retry_found;
    }
    throw PostgresV3StatementError("concurrent owner insert under repeatable read snapshot",
                                   std::string(schema::kSerializationFailureSqlState));
}

std::optional<std::uint64_t> find_lineage_ordinal(PGconn* connection, std::uint64_t owner_ord,
                                                  std::string_view lineage_id) {
    validate_pg_text_param(lineage_id, "lineage_id");
    const std::string                    p1 = format_u64(owner_ord, "owner_ordinal");
    const std::string                    p2(lineage_id);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};
    const auto                           res = exec_params_res(connection, schema::kSelectLineageOrdinalByIdSql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return parse_text_u64(res.get(), 0, 0, "lineage.ordinal");
}

std::uint64_t ensure_lineage_ordinal(PGconn* connection, std::uint64_t owner_ord, std::string_view lineage_id) {
    if (const auto existing = find_lineage_ordinal(connection, owner_ord, lineage_id)) {
        return *existing;
    }
    const std::string                    p1 = format_u64(owner_ord, "owner_ordinal");
    const std::string                    p2(lineage_id);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};
    const auto                           ins = exec_params_res(connection, schema::kInsertLineageSql, params);
    if (PQntuples(ins.get()) > 0 && PQgetisnull(ins.get(), 0, 0) == 0) {
        return parse_text_u64(ins.get(), 0, 0, "lineage.ordinal");
    }
    if (const auto retry_found = find_lineage_ordinal(connection, owner_ord, lineage_id)) {
        return *retry_found;
    }
    throw PostgresV3StatementError("concurrent lineage insert under repeatable read snapshot",
                                   std::string(schema::kSerializationFailureSqlState));
}

std::optional<std::uint64_t> find_run_ordinal(PGconn* connection, std::uint64_t owner_ord, std::string_view run_id) {
    validate_pg_text_param(run_id, "run_id");
    const std::string                    p1 = format_u64(owner_ord, "owner_ordinal");
    const std::string                    p2(run_id);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};
    const auto                           res = exec_params_res(connection, schema::kSelectRunOrdinalByIdSql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return parse_text_u64(res.get(), 0, 0, "run.ordinal");
}

std::uint64_t ensure_run_ordinal(PGconn* connection, std::uint64_t owner_ord, std::string_view run_id) {
    if (const auto existing = find_run_ordinal(connection, owner_ord, run_id)) {
        return *existing;
    }
    const std::string                    p1 = format_u64(owner_ord, "owner_ordinal");
    const std::string                    p2(run_id);
    const std::array<detail::PgParam, 3> params{
        detail::PgParam::text(p1), detail::PgParam::text(p2), detail::PgParam::null(detail::PgWireFormat::Text)};
    const auto ins = exec_params_res(connection, schema::kInsertRunSql, params);
    if (PQntuples(ins.get()) > 0 && PQgetisnull(ins.get(), 0, 0) == 0) {
        return parse_text_u64(ins.get(), 0, 0, "run.ordinal");
    }
    if (const auto retry_found = find_run_ordinal(connection, owner_ord, run_id)) {
        return *retry_found;
    }
    throw PostgresV3StatementError("concurrent run insert under repeatable read snapshot",
                                   std::string(schema::kSerializationFailureSqlState));
}

void exec_delete_by_key(PGconn* connection, std::string_view sql_text, std::string_view owner_scope,
                        std::string_view key) {
    const std::string                    p1(owner_scope);
    const std::string                    p2(key);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};
    (void)exec_params_res(connection, sql_text, params);
}

void delete_v2_run_rows(PGconn* connection, const V2TablesPresent& mask, std::string_view owner_scope,
                        std::string_view run_id) {
    if (mask.events) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_transition_event_log_v2 WHERE owner_scope = $1::text AND run_id = $2::text;",
            owner_scope, run_id);
    }
    if (mask.effects) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_transition_effect_log_v2 WHERE owner_scope = $1::text AND run_id = $2::text;",
            owner_scope, run_id);
    }
    if (mask.commands) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_transition_javascript_command_log_v2 "
            "WHERE owner_scope = $1::text AND run_id = $2::text;",
            owner_scope, run_id);
    }
    if (mask.contexts) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_transition_context_log_v1 WHERE owner_scope = $1::text AND run_id = $2::text;",
            owner_scope, run_id);
    }
    if (mask.syntheses) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_transition_synthesis_log_v1 "
            "WHERE owner_scope = $1::text AND run_id = $2::text;",
            owner_scope, run_id);
    }
    if (mask.hooks) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_transition_hook_outbox_log_v1 "
            "WHERE owner_scope = $1::text AND run_id = $2::text;",
            owner_scope, run_id);
    }
    if (mask.capsules) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_graph_migration_capsules_v1 "
            "WHERE owner_scope = $1::text AND source_run_id = $2::text;",
            owner_scope, run_id);
    }
    if (mask.lineage_runs) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_run_lineage_runs_v1 WHERE owner_scope = $1::text AND run_id = $2::text;",
            owner_scope, run_id);
    }
    if (mask.leases) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_execution_leases_v1 WHERE owner_scope = $1::text AND run_id = $2::text;",
            owner_scope, run_id);
    }
    if (mask.run_heads) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_transition_run_heads_v2 WHERE owner_scope = $1::text AND run_id = $2::text;",
            owner_scope, run_id);
    }
}

void delete_v2_lineage_rows(PGconn* connection, const V2TablesPresent& mask, std::string_view owner_scope,
                            std::string_view lineage_id) {
    if (mask.generation_publications) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_run_generation_publications_v1 "
            "WHERE owner_scope = $1::text AND lineage_id = $2::text;",
            owner_scope, lineage_id);
    }
    if (mask.generations) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_run_generations_v1 WHERE owner_scope = $1::text AND lineage_id = $2::text;",
            owner_scope, lineage_id);
    }
    if (mask.lineage_history) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_run_lineage_history_v1 WHERE owner_scope = $1::text AND lineage_id = $2::text;",
            owner_scope, lineage_id);
    }
    if (mask.lineage_runs) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_run_lineage_runs_v1 WHERE owner_scope = $1::text AND lineage_id = $2::text;",
            owner_scope, lineage_id);
    }
    if (mask.lineage_heads) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_run_lineage_heads_v1 WHERE owner_scope = $1::text AND lineage_id = $2::text;",
            owner_scope, lineage_id);
    }
}

void delete_v2_relation_rows(PGconn* connection, const V2TablesPresent& mask, std::string_view owner_scope,
                             std::string_view parent_run_id) {
    if (mask.relation_rows) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_child_relations_v1 "
            "WHERE owner_scope = $1::text AND parent_run_id = $2::text;",
            owner_scope, parent_run_id);
    }
    if (mask.relation_heads) {
        exec_delete_by_key(
            connection,
            "DELETE FROM neograph_program_child_relation_heads_v1 "
            "WHERE owner_scope = $1::text AND parent_run_id = $2::text;",
            owner_scope, parent_run_id);
    }
}

void write_planned_unit_v3_with_owner(PGconn*                               connection,
                                      std::uint64_t                         owner_ord,
                                      const memory_v3::PlannedReencodeUnit& unit) {
    const auto&       plan       = unit.write_plan;
    const std::string owner_text = format_u64(owner_ord, "owner_ordinal");

    for (const auto& [run_ord, lin_ord] : plan.run_lineages) {
        const std::string                    p1 = format_u64(lin_ord, "lineage_ordinal");
        const std::string                    p2 = format_u64(run_ord, "run_ordinal");
        const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};
        (void)exec_params_res(connection, schema::kSetRunLineageGuardedSql, params);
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
        for (const memory_v3::SharedBlobRow* blob : sorted_blobs) {
            const std::string                    owner_s = format_u64(blob->owner_ordinal, "shared_blob.owner_ordinal");
            const std::string                    codec_s = format_u64(blob->codec, "shared_blob.codec");
            const std::string                    raw_s   = format_u64(blob->raw_bytes_len, "shared_blob.raw_bytes_len");
            const std::string                    depth_s = format_u64(blob->max_rel_depth, "shared_blob.max_rel_depth");
            const std::array<detail::PgParam, 6> params{
                detail::PgParam::text(owner_s), detail::PgParam::binary(blob->digest),
                detail::PgParam::text(codec_s), detail::PgParam::text(raw_s),
                detail::PgParam::text(depth_s), detail::PgParam::binary(*blob->body),
            };
            (void)exec_params_res(connection, schema::kUpsertSharedBlobSql, params);
        }
    }

    for (const memory_v3::PlannedSegment& ps : plan.segments) {
        std::optional<std::string> peers_col;
        if (!ps.columns.peers.empty()) {
            peers_col = record_v3::encode_transaction_peers(ps.columns.peers);
        }
        const detail::PgParam peers_param = peers_col ? detail::PgParam::binary(*peers_col)
                                                      : detail::PgParam::null(detail::PgWireFormat::Binary);
        const std::string     subj_text   = format_u64(ps.key.subject, "subject_ordinal");
        const std::string     seq_text    = format_u64(ps.key.sequence, "sequence");

        switch (ps.key.kind) {
            case record_v3::StreamKind::Run: {
                const std::array<detail::PgParam, 6> params{
                    detail::PgParam::text(owner_text),
                    detail::PgParam::text(subj_text),
                    detail::PgParam::text(seq_text),
                    detail::PgParam::binary(ps.segment.header),
                    detail::PgParam::binary(ps.segment.body),
                    peers_param,
                };
                (void)exec_params_res(connection, schema::kInsertRunSegmentSql, params);
                break;
            }
            case record_v3::StreamKind::Lineage: {
                std::optional<std::string> gen_text;
                if (ps.columns.generation_ordinal) {
                    gen_text = format_u64(*ps.columns.generation_ordinal, "generation_ordinal");
                }
                const detail::PgParam gen_param = gen_text ? detail::PgParam::text(*gen_text)
                                                           : detail::PgParam::null(detail::PgWireFormat::Text);
                const std::array<detail::PgParam, 7> params{
                    detail::PgParam::text(owner_text),
                    detail::PgParam::text(subj_text),
                    detail::PgParam::text(seq_text),
                    gen_param,
                    detail::PgParam::binary(ps.segment.header),
                    detail::PgParam::binary(ps.segment.body),
                    peers_param,
                };
                (void)exec_params_res(connection, schema::kInsertLineageSegmentSql, params);
                break;
            }
            case record_v3::StreamKind::Relation: {
                std::optional<std::string> child_text;
                if (ps.columns.child_run_ordinal) {
                    child_text = format_u64(*ps.columns.child_run_ordinal, "child_run_ordinal");
                }
                const detail::PgParam child_param = child_text ? detail::PgParam::text(*child_text)
                                                               : detail::PgParam::null(detail::PgWireFormat::Text);
                const std::array<detail::PgParam, 7> params{
                    detail::PgParam::text(owner_text),
                    detail::PgParam::text(subj_text),
                    detail::PgParam::text(seq_text),
                    child_param,
                    detail::PgParam::binary(ps.segment.header),
                    detail::PgParam::binary(ps.segment.body),
                    peers_param,
                };
                (void)exec_params_res(connection, schema::kInsertRelationSegmentSql, params);
                break;
            }
            default:
                throw std::invalid_argument("Unsupported stream kind during PG v2 re-encode");
        }
    }

    const auto insert_digest_rows = [&](std::string_view ins_sql,
                                        const std::vector<memory_v3::PlannedDigestRow>& rows) {
        for (const auto& r : rows) {
            const std::string                    p1 = format_u64(r.owner, "owner_ordinal");
            const std::string                    p2 = format_u64(r.run, "run_ordinal");
            const std::string                    p4 = format_u64(r.run_segment_sequence, "sequence");
            const std::array<detail::PgParam, 4> params{
                detail::PgParam::text(p1),
                detail::PgParam::text(p2),
                detail::PgParam::binary(r.digest),
                detail::PgParam::text(p4),
            };
            (void)exec_params_res(connection, ins_sql, params);
        }
    };
    insert_digest_rows(schema::kInsertEffectIdIndexSql, plan.effect_rows);
    insert_digest_rows(schema::kInsertCapsuleIndexSql, plan.capsule_rows);
    insert_digest_rows(schema::kInsertSynthesisHeadIndexSql, plan.synthesis_rows);

    for (const auto& g : plan.generation_rows) {
        const std::string                    p1 = format_u64(g.owner, "owner_ordinal");
        const std::string                    p2 = format_u64(g.lineage, "lineage_ordinal");
        const std::string                    p3 = format_u64(g.generation, "generation_ordinal");
        const std::string                    p4 = format_u64(g.locator.lineage_segment_sequence, "lin_seg_seq");
        const std::string                    p5 = format_u64(g.locator.run_ordinal, "run_ordinal");
        const std::string                    p6 = format_u64(g.locator.run_segment_sequence, "run_seg_seq");
        const std::array<detail::PgParam, 6> params{
            detail::PgParam::text(p1), detail::PgParam::text(p2), detail::PgParam::text(p3),
            detail::PgParam::text(p4), detail::PgParam::text(p5), detail::PgParam::text(p6),
        };
        (void)exec_params_res(connection, schema::kInsertGenerationIndexSql, params);
    }

    for (const auto& c : plan.child_rows) {
        const std::string                    p1 = format_u64(c.owner, "owner_ordinal");
        const std::string                    p2 = format_u64(c.parent.ordinal, "parent_run_ordinal");
        const std::string                    p3 = format_u64(c.child_run, "child_run_ordinal");
        const std::string                    p4 = format_u64(c.relation_segment_sequence, "sequence");
        const std::array<detail::PgParam, 4> params{
            detail::PgParam::text(p1), detail::PgParam::text(p2), detail::PgParam::text(p3), detail::PgParam::text(p4),
        };
        (void)exec_params_res(connection, schema::kInsertChildIndexSql, params);
    }

    for (const memory_v3::SegmentEdge& edge : plan.edges) {
        const std::string p1 = format_u64(edge.owner, "edge.owner");
        const std::string p2 = format_u64(stream_kind_code(edge.src.kind), "edge.src_kind");
        const std::string p3 = format_u64(edge.src.subject, "edge.src_subject");
        const std::string p4 = format_u64(edge.src.sequence, "edge.src_seq");
        const std::string p5 = format_u64(stream_kind_code(edge.dst.kind), "edge.dst_kind");
        const std::string p6 = format_u64(edge.dst.subject, "edge.dst_subject");
        const std::string p7 = format_u64(edge.dst.sequence, "edge.dst_seq");
        const std::string p8 = format_u64(static_cast<std::uint64_t>(edge.kind), "edge.kind");

        std::optional<std::string> dst_sub_s;
        std::optional<std::string> dst_seq_s;
        dst_sub_s = p6;
        dst_seq_s = p7;

        const auto null_int = [] { return detail::PgParam::null(detail::PgWireFormat::Text); };
        const detail::PgParam p9  = edge.dst.kind == record_v3::StreamKind::Run ? detail::PgParam::text(*dst_sub_s) : null_int();
        const detail::PgParam p10 = edge.dst.kind == record_v3::StreamKind::Run ? detail::PgParam::text(*dst_seq_s) : null_int();
        const detail::PgParam p11 = edge.dst.kind == record_v3::StreamKind::Relation ? detail::PgParam::text(*dst_sub_s) : null_int();
        const detail::PgParam p12 = edge.dst.kind == record_v3::StreamKind::Relation ? detail::PgParam::text(*dst_seq_s) : null_int();
        const detail::PgParam p13 = edge.dst.kind == record_v3::StreamKind::Lineage ? detail::PgParam::text(*dst_sub_s) : null_int();
        const detail::PgParam p14 = edge.dst.kind == record_v3::StreamKind::Lineage ? detail::PgParam::text(*dst_seq_s) : null_int();

        const std::array<detail::PgParam, 14> params{
            detail::PgParam::text(p1), detail::PgParam::text(p2), detail::PgParam::text(p3), detail::PgParam::text(p4),
            detail::PgParam::text(p5), detail::PgParam::text(p6), detail::PgParam::text(p7), detail::PgParam::text(p8),
            p9, p10, p11, p12, p13, p14,
        };
        (void)exec_params_res(connection, schema::kInsertSegmentEdgeSql, params);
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
        for (const memory_v3::SegmentBlobEdge* edge : sorted_edges) {
            const std::string owner_s = format_u64(edge->owner_ordinal, "segment_blob_edge.owner_ordinal");
            const std::string kind_s  = format_u64(stream_kind_code(edge->src_stream_kind), "segment_blob_edge.src_stream_kind");
            const std::string subj_s  = format_u64(edge->src_subject_ordinal, "segment_blob_edge.src_subject_ordinal");
            const std::string seq_s   = format_u64(edge->src_sequence, "segment_blob_edge.src_sequence");
            const std::array<detail::PgParam, 5> params{
                detail::PgParam::text(owner_s), detail::PgParam::text(kind_s), detail::PgParam::text(subj_s),
                detail::PgParam::text(seq_s),   detail::PgParam::binary(edge->blob_digest),
            };
            (void)exec_params_res(connection, schema::kInsertSegmentBlobEdgeSql, params);
        }
    }

    for (const auto& lm : plan.lineage_moves) {
        const std::string                    p2 = format_u64(lm.lineage, "lineage_ordinal");
        const std::string                    p3 = format_u64(lm.next.sequence, "sequence");
        validate_pg_text_param(lm.next.head_id, "lineage_ref.head_id");
        const std::string                    p4 = lm.next.head_id;
        const std::string                    p5 = "0";
        const std::array<detail::PgParam, 5> params{
            detail::PgParam::text(owner_text), detail::PgParam::text(p2), detail::PgParam::text(p3),
            detail::PgParam::text(p4),         detail::PgParam::text(p5),
        };
        (void)exec_params_res(connection, schema::kInsertLineageRefGuardedSql, params);
    }

    for (const auto& rm : plan.run_moves) {
        const std::string p2 = format_u64(rm.run, "run_ordinal");
        const std::string p3 = format_u64(rm.next.sequence, "sequence");
        const std::string p4 = format_u64(rm.next.fence, "fence");
        validate_pg_text_param(rm.next.head_id, "run_ref.head_id");
        const std::string p5 = rm.next.head_id;
        std::optional<std::string> lease_seg_str;
        if (rm.next.lease_segment_sequence) {
            lease_seg_str = format_u64(*rm.next.lease_segment_sequence, "lease_segment_sequence");
        }
        std::optional<std::string> latest_cmd_str;
        if (rm.next.latest_command_sequence) {
            latest_cmd_str = format_u64(*rm.next.latest_command_sequence, "latest_command_sequence");
        }
        const detail::PgParam p6 = rm.next.lease_id ? detail::PgParam::text(*rm.next.lease_id)
                                                    : detail::PgParam::null(detail::PgWireFormat::Text);
        const detail::PgParam p7 = lease_seg_str ? detail::PgParam::text(*lease_seg_str)
                                                 : detail::PgParam::null(detail::PgWireFormat::Text);
        const detail::PgParam p8 = latest_cmd_str ? detail::PgParam::text(*latest_cmd_str)
                                                  : detail::PgParam::null(detail::PgWireFormat::Text);
        const std::string p9 = "0";
        const std::array<detail::PgParam, 9> params{
            detail::PgParam::text(owner_text), detail::PgParam::text(p2), detail::PgParam::text(p3),
            detail::PgParam::text(p4),         detail::PgParam::text(p5), p6, p7, p8,
            detail::PgParam::text(p9),
        };
        (void)exec_params_res(connection, schema::kInsertRunRefGuardedSql, params);
    }

    for (const auto& relm : plan.relation_moves) {
        const std::string p2 = format_u64(relm.subject.ordinal, "parent_run_ordinal");
        const std::string p3 = format_u64(relm.next.sequence, "sequence");
        validate_pg_text_param(relm.next.head_id, "relation_ref.head_id");
        const std::string p4 = relm.next.head_id;
        const std::string p5 = "0";
        const std::array<detail::PgParam, 5> params{
            detail::PgParam::text(owner_text), detail::PgParam::text(p2), detail::PgParam::text(p3),
            detail::PgParam::text(p4),         detail::PgParam::text(p5),
        };
        (void)exec_params_res(connection, schema::kInsertRelationRefGuardedSql, params);
    }

    for (const auto& rs : unit.reencoded_streams) {
        const std::string p1 = format_u64(rs.owner, "owner_ordinal");
        const std::string p2 = format_u64(stream_kind_code(rs.kind), "stream_kind");
        const std::string p3 = format_u64(rs.subject, "subject_ordinal");
        const std::string p4 = format_u64(rs.head_sequence, "head_sequence");
        std::optional<std::string> init_str;
        if (rs.initial_sequence) {
            init_str = format_u64(*rs.initial_sequence, "initial_sequence");
        }
        const detail::PgParam p5 = init_str ? detail::PgParam::text(*init_str)
                                            : detail::PgParam::null(detail::PgWireFormat::Text);
        const std::array<detail::PgParam, 5> params{
            detail::PgParam::text(p1), detail::PgParam::text(p2), detail::PgParam::text(p3),
            detail::PgParam::text(p4), p5,
        };
        (void)exec_params_res(connection, schema::kInsertReencodedStreamSql, params);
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

void collect_solo_dependencies(const memory_v3::V2RunSnapshot&     run,
                               std::set<std::string, std::less<>>& out_lineages,
                               std::set<std::string, std::less<>>& out_runs) {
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

bool ref_check_has_conflict(PGconn*                      connection,
                            std::optional<std::uint64_t> owner_ord,
                            record_v3::StreamKind        kind,
                            std::string_view             id,
                            bool&                        out_seeded) {
    if (!owner_ord) return false;
    const std::string owner_text = format_u64(*owner_ord, "owner_ordinal");
    if (kind == record_v3::StreamKind::Run) {
        const auto ord = find_run_ordinal(connection, *owner_ord, id);
        if (!ord) return false;
        const std::string                    p2 = format_u64(*ord, "run_ordinal");
        const std::array<detail::PgParam, 2> params{detail::PgParam::text(owner_text), detail::PgParam::text(p2)};
        const auto                           res = exec_params_res(connection, schema::kSelectRunRefSql, params);
        if (PQntuples(res.get()) == 0) return false;
        out_seeded = (parse_text_u64(res.get(), 0, 6, "run_ref.from_v2") != 0);
        return true;
    }
    if (kind == record_v3::StreamKind::Lineage) {
        const auto ord = find_lineage_ordinal(connection, *owner_ord, id);
        if (!ord) return false;
        const std::string                    p2 = format_u64(*ord, "lineage_ordinal");
        const std::array<detail::PgParam, 2> params{detail::PgParam::text(owner_text), detail::PgParam::text(p2)};
        const auto                           res = exec_params_res(connection, schema::kSelectLineageRefSql, params);
        if (PQntuples(res.get()) == 0) return false;
        out_seeded = (parse_text_u64(res.get(), 0, 2, "lineage_ref.from_v2") != 0);
        return true;
    }
    const auto ord = find_run_ordinal(connection, *owner_ord, id);
    if (!ord) return false;
    const std::string                    p2 = format_u64(*ord, "parent_run_ordinal");
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(owner_text), detail::PgParam::text(p2)};
    const auto                           res = exec_params_res(connection, schema::kSelectRelationRefSql, params);
    if (PQntuples(res.get()) == 0) return false;
    out_seeded = (parse_text_u64(res.get(), 0, 2, "relation_ref.from_v2") != 0);
    return true;
}

bool reverify_v2_run(PGconn*                connection,
                     const V2TablesPresent& mask,
                     std::string_view       owner_scope,
                     std::string_view       run_id,
                     const RunRawHead&      expected,
                     bool                   require_no_lineage) {
    const std::string                    p1(owner_scope);
    const std::string                    p2(run_id);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};

    if (mask.leases) {
        const auto lease_res = exec_params_res(
            connection,
            "SELECT 1 FROM neograph_program_execution_leases_v1 "
            "WHERE owner_scope = $1::text AND run_id = $2::text FOR UPDATE;",
            params);
        if (PQntuples(lease_res.get()) > 0) return false;
    }
    if (require_no_lineage && mask.lineage_runs) {
        const auto lin_res = exec_params_res(
            connection,
            "SELECT 1 FROM neograph_program_run_lineage_runs_v1 "
            "WHERE owner_scope = $1::text AND run_id = $2::text FOR UPDATE;",
            params);
        if (PQntuples(lin_res.get()) > 0) return false;
    }
    if (mask.capsules) {
        (void)exec_params_res(
            connection,
            "SELECT 1 FROM neograph_program_graph_migration_capsules_v1 "
            "WHERE owner_scope = $1::text AND source_run_id = $2::text FOR UPDATE;",
            params);
        const auto cres = exec_params_res(
            connection,
            "SELECT COUNT(*) FROM neograph_program_graph_migration_capsules_v1 "
            "WHERE owner_scope = $1::text AND source_run_id = $2::text;",
            params);
        if (PQntuples(cres.get()) == 0 ||
            parse_text_u64(cres.get(), 0, 0, "capsule_count") != expected.capsule_count) {
            return false;
        }
    } else if (expected.capsule_count != 0) {
        return false;
    }
    const auto head_res = exec_params_res(
        connection,
        "SELECT run_record_bytes, journal_record_bytes, migration_plan_bytes, last_publication_bytes "
        "FROM neograph_program_transition_run_heads_v2 WHERE owner_scope = $1::text AND run_id = $2::text FOR UPDATE;",
        params);
    if (PQntuples(head_res.get()) == 0) return false;
    return parse_text_required(head_res.get(), 0, 0, "run_record_bytes") == expected.run_record_bytes &&
           parse_text_required(head_res.get(), 0, 1, "journal_record_bytes") == expected.journal_record_bytes &&
           parse_text_opt(head_res.get(), 0, 2) == expected.migration_plan_bytes &&
           parse_text_opt(head_res.get(), 0, 3).value_or("") == expected.last_publication_bytes;
}

bool reverify_v2_lineage(PGconn*                                                connection,
                         const V2TablesPresent&                                 mask,
                         std::string_view                                       owner_scope,
                         const std::string&                                     lineage_id,
                         const LineageRawMeta&                                  expected_lin,
                         const std::vector<std::string>&                        members,
                         const std::map<std::string, RunRawHead, std::less<>>& raw_runs) {
    const std::string                    p1(owner_scope);
    const std::string                    p2(lineage_id);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};

    {
        const auto res = exec_params_res(
            connection,
            "SELECT head_bytes FROM neograph_program_run_lineage_heads_v1 "
            "WHERE owner_scope = $1::text AND lineage_id = $2::text FOR UPDATE;",
            params);
        if (PQntuples(res.get()) == 0 ||
            parse_text_required(res.get(), 0, 0, "lineage_head_bytes") != expected_lin.head_bytes) {
            return false;
        }
    }
    if (mask.generations) {
        const auto gres = exec_params_res(
            connection,
            "SELECT COUNT(*) FROM neograph_program_run_generations_v1 "
            "WHERE owner_scope = $1::text AND lineage_id = $2::text;",
            params);
        if (PQntuples(gres.get()) == 0 || parse_text_u64(gres.get(), 0, 0, "gen_count") != expected_lin.gen_count) {
            return false;
        }
    } else if (expected_lin.gen_count != 0) {
        return false;
    }
    if (mask.lineage_history) {
        const auto hres = exec_params_res(
            connection,
            "SELECT COUNT(*) FROM neograph_program_run_lineage_history_v1 "
            "WHERE owner_scope = $1::text AND lineage_id = $2::text;",
            params);
        if (PQntuples(hres.get()) == 0 ||
            parse_text_u64(hres.get(), 0, 0, "history_count") != expected_lin.history_count) {
            return false;
        }
    } else if (expected_lin.history_count != 0) {
        return false;
    }
    if (mask.generation_publications) {
        const auto pres = exec_params_res(
            connection,
            "SELECT COUNT(*) FROM neograph_program_run_generation_publications_v1 "
            "WHERE owner_scope = $1::text AND lineage_id = $2::text;",
            params);
        if (PQntuples(pres.get()) == 0 ||
            parse_text_u64(pres.get(), 0, 0, "gen_pub_count") != expected_lin.gen_pub_count) {
            return false;
        }
    } else if (expected_lin.gen_pub_count != 0) {
        return false;
    }
    if (mask.lineage_runs) {
        const auto lres = exec_params_res(
            connection,
            "SELECT COUNT(*) FROM neograph_program_run_lineage_runs_v1 "
            "WHERE owner_scope = $1::text AND lineage_id = $2::text;",
            params);
        if (PQntuples(lres.get()) == 0 ||
            parse_text_u64(lres.get(), 0, 0, "lineage_runs_count") != expected_lin.lineage_runs_count) {
            return false;
        }
    } else if (expected_lin.lineage_runs_count != 0) {
        return false;
    }
    for (const std::string& rid : members) {
        const auto it = raw_runs.find(rid);
        if (it == raw_runs.end() || !reverify_v2_run(connection, mask, owner_scope, rid, it->second, false)) {
            return false;
        }
    }
    return true;
}

bool reverify_v2_relation(PGconn*                connection,
                          const V2TablesPresent& mask,
                          std::string_view       owner_scope,
                          std::string_view       parent_run_id,
                          const RelationRawMeta& expected_rel) {
    const std::string                    p1(owner_scope);
    const std::string                    p2(parent_run_id);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};
    {
        const auto res = exec_params_res(
            connection,
            "SELECT head_bytes FROM neograph_program_child_relation_heads_v1 "
            "WHERE owner_scope = $1::text AND parent_run_id = $2::text FOR UPDATE;",
            params);
        if (PQntuples(res.get()) == 0 ||
            parse_text_required(res.get(), 0, 0, "relation_head_bytes") != expected_rel.head_bytes) {
            return false;
        }
    }
    if (mask.relation_rows) {
        (void)exec_params_res(
            connection,
            "SELECT 1 FROM neograph_program_child_relations_v1 "
            "WHERE owner_scope = $1::text AND parent_run_id = $2::text FOR UPDATE;",
            params);
        const auto rres = exec_params_res(
            connection,
            "SELECT COUNT(*), COALESCE(SUM(CASE WHEN open THEN 1 ELSE 0 END), 0) "
            "FROM neograph_program_child_relations_v1 WHERE owner_scope = $1::text AND parent_run_id = $2::text;",
            params);
        if (PQntuples(rres.get()) == 0 ||
            parse_text_u64(rres.get(), 0, 0, "relation_row_count") != expected_rel.row_count ||
            parse_text_u64(rres.get(), 0, 1, "relation_open_count") != 0) {
            return false;
        }
    } else if (expected_rel.row_count != 0) {
        return false;
    }
    return true;
}

bool is_retryable_statement_error(const PostgresV3StatementError& err) noexcept {
    const std::string_view ss = err.sqlstate();
    if (ss == schema::kSerializationFailureSqlState || ss == schema::kDeadlockDetectedSqlState ||
        ss == schema::kUniqueViolationSqlState) {
        return true;
    }
    if (ss == "23514" && std::string_view(err.what()).find(schema::kCasGuardConstraintName) != std::string_view::npos) {
        return true;
    }
    return false;
}

}  // namespace

ProgramTransitionLegacyReencodeResult run_postgres_v3_reencode(
    PGconn*                                   connection,
    const PostgresV3Codec&                    codec,
    const PostgresLayoutSource&               layout,
    std::string_view                          owner_scope,
    const ProgramTransitionLegacyReencodeOptions& options,
    bool*                                     out_mutated,
    const std::function<void()>&              on_unit_committed) {
    if (out_mutated) *out_mutated = false;
    require_idle_reenc_connection(connection);
    validate_pg_text_param(owner_scope, "owner_scope");
    validate_pg_text_param(options.migration_name, "migration_name");
    if (options.migration_name.empty()) {
        throw std::invalid_argument("ProgramTransitionLegacyReencodeOptions::migration_name must not be empty");
    }

    memory_v3::ReencodeOwnerInventory inventory;
    inventory.owner_scope = std::string(owner_scope);
    std::map<std::string, RunRawHead, std::less<>>                                  raw_runs;
    std::map<std::string, LineageRawMeta, std::less<>>                              raw_lineages;
    std::map<std::string, RelationRawMeta, std::less<>>                             raw_relations;
    std::map<std::string, memory_v3::ExistingRunHead, std::less<>>                  known_run_heads;
    std::map<std::pair<std::string, std::string>, memory_v3::ExistingLineageHead>   produced_lineage_heads;
    std::set<std::string, std::less<>>                                              loaded_native_lineages;

    V2TablesPresent         tables;
    PersistedMigrationState prev_state;
    {
        PgReencTxGuard read_tx(connection, schema::kBeginRepeatableReadOnlySql);

        prev_state = load_migration_state(connection, owner_scope, options.migration_name);
        tables     = detect_v2_tables(connection);
        if (!tables.run_heads && !tables.lineage_heads && !tables.relation_heads) {
            read_tx.rollback();
            ProgramTransitionLegacyReencodeResult out;
            out.status     = ProgramTransitionLegacyReencodeStatus::NothingToReencode;
            out.pass_count = prev_state.pass_count;
            out.detail     = "no legacy v2 tables present";
            return out;
        }

        const std::string                    owner_param(owner_scope);
        const std::array<detail::PgParam, 1> owner_params{detail::PgParam::text(owner_param)};

        if (tables.run_heads) {
            const auto res = exec_params_res(
                connection,
                "SELECT run_id, run_record_bytes, journal_record_bytes, migration_plan_bytes, last_publication_bytes "
                "FROM neograph_program_transition_run_heads_v2 WHERE owner_scope = $1::text ORDER BY run_id ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                std::string run_id = parse_text_required(res.get(), i, 0, "run_heads.run_id");
                RunRawHead  raw;
                raw.run_record_bytes       = parse_text_required(res.get(), i, 1, "run_heads.run_record_bytes");
                raw.journal_record_bytes   = parse_text_required(res.get(), i, 2, "run_heads.journal_record_bytes");
                raw.migration_plan_bytes   = parse_text_opt(res.get(), i, 3);
                raw.last_publication_bytes = parse_text_opt(res.get(), i, 4).value_or("");

                ProgramRunRecord     run_rec     = ProgramRunRecord::parse(raw.run_record_bytes);
                ProgramJournalRecord journal_rec = ProgramJournalRecord::parse(raw.journal_record_bytes);
                if (run_rec.owner_scope() != owner_scope || run_rec.run_id() != run_id ||
                    journal_rec.run_id != run_id) {
                    throw std::invalid_argument("Stored PostgreSQL v2 run head binding is corrupt");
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
            const auto res = exec_params_res(
                connection,
                "SELECT run_id, lease_id, lease_bytes FROM neograph_program_execution_leases_v1 "
                "WHERE owner_scope = $1::text;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                const std::string run_id   = parse_text_required(res.get(), i, 0, "leases.run_id");
                const std::string lease_id = parse_text_required(res.get(), i, 1, "leases.lease_id");
                const auto        lease    = ProgramExecutionLease::parse(
                    parse_text_required(res.get(), i, 2, "leases.lease_bytes"));
                if (lease.owner_scope() != owner_scope || lease.run_id() != run_id || lease.id() != lease_id) {
                    throw std::invalid_argument("Stored PostgreSQL execution lease binding is corrupt");
                }
                if (const auto it = inventory.v2_runs.find(run_id); it != inventory.v2_runs.end()) {
                    it->second.has_active_lease = true;
                }
            }
        }

        if (tables.events) {
            const auto res = exec_params_res(
                connection,
                "SELECT run_id, canonical_bytes FROM neograph_program_transition_event_log_v2 "
                "WHERE owner_scope = $1::text ORDER BY run_id ASC, sequence ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                const std::string run_id = parse_text_required(res.get(), i, 0, "event_log.run_id");
                const auto        it     = inventory.v2_runs.find(run_id);
                if (it == inventory.v2_runs.end()) continue;
                it->second.events.push_back(
                    ProgramEvent::parse(parse_text_required(res.get(), i, 1, "event_log.canonical_bytes")));
            }
        }

        if (tables.effects) {
            const auto res = exec_params_res(
                connection,
                "SELECT run_id, canonical_bytes FROM neograph_program_transition_effect_log_v2 "
                "WHERE owner_scope = $1::text ORDER BY run_id ASC, sequence ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                const std::string run_id = parse_text_required(res.get(), i, 0, "effect_log.run_id");
                const auto        it     = inventory.v2_runs.find(run_id);
                if (it == inventory.v2_runs.end()) continue;
                it->second.effects.push_back(
                    ProgramEffectOutboxEntry::parse(
                        parse_text_required(res.get(), i, 1, "effect_log.canonical_bytes")));
            }
        }

        if (tables.commands) {
            const auto res = exec_params_res(
                connection,
                "SELECT run_id, sequence, coordinate_id, canonical_bytes "
                "FROM neograph_program_transition_javascript_command_log_v2 "
                "WHERE owner_scope = $1::text ORDER BY run_id ASC, sequence ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                const std::string   run_id = parse_text_required(res.get(), i, 0, "cmd_log.run_id");
                const auto          it     = inventory.v2_runs.find(run_id);
                if (it == inventory.v2_runs.end()) continue;
                const std::uint64_t seq    = parse_text_u64(res.get(), i, 1, "cmd_log.sequence");
                const std::string   coord  = parse_text_required(res.get(), i, 2, "cmd_log.coordinate_id");
                auto                entry  = ProgramJavaScriptCommandJournalEntry::parse(
                    parse_text_required(res.get(), i, 3, "cmd_log.canonical_bytes"));
                if (entry.sequence() != seq || entry.coordinate_id() != coord) {
                    throw std::invalid_argument("Stored PostgreSQL v2 JavaScript command is corrupt");
                }
                it->second.commands.push_back(std::move(entry));
            }
        }

        if (tables.contexts) {
            const auto res = exec_params_res(
                connection,
                "SELECT run_id, sequence, canonical_bytes FROM neograph_program_transition_context_log_v1 "
                "WHERE owner_scope = $1::text ORDER BY run_id ASC, sequence ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                const std::string   run_id = parse_text_required(res.get(), i, 0, "ctx_log.run_id");
                const auto          it     = inventory.v2_runs.find(run_id);
                if (it == inventory.v2_runs.end()) continue;
                const std::uint64_t seq    = parse_text_u64(res.get(), i, 1, "ctx_log.sequence");
                auto                ctx    = memory_v3::parse_v2_context_publication_bytes(
                    parse_text_required(res.get(), i, 2, "ctx_log.canonical_bytes"), it->second.run_record);
                if (ctx.epoch.sequence() != seq) {
                    throw std::invalid_argument("Stored PostgreSQL v2 context sequence disagrees with epoch");
                }
                it->second.contexts.push_back(std::move(ctx));
            }
        }

        if (tables.syntheses) {
            const auto res = exec_params_res(
                connection,
                "SELECT run_id, proposal_id, head_id, canonical_bytes "
                "FROM neograph_program_transition_synthesis_log_v1 "
                "WHERE owner_scope = $1::text ORDER BY run_id ASC, sequence ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                const std::string run_id = parse_text_required(res.get(), i, 0, "syn_log.run_id");
                const auto        it     = inventory.v2_runs.find(run_id);
                if (it == inventory.v2_runs.end()) continue;
                const std::string proposal_id = parse_text_required(res.get(), i, 1, "syn_log.proposal_id");
                const std::string head_id     = parse_text_required(res.get(), i, 2, "syn_log.head_id");
                auto              entry       = ProgramChildSynthesisRecord::parse(
                    parse_text_required(res.get(), i, 3, "syn_log.canonical_bytes"));
                if (entry.data().proposal.id() != proposal_id || entry.id() != head_id ||
                    entry.data().proposal.data().owner_scope != owner_scope ||
                    entry.data().parent.run.run_id() != run_id) {
                    throw std::invalid_argument("Stored PostgreSQL v2 child synthesis binding is corrupt");
                }
                it->second.syntheses.push_back(std::move(entry));
            }
        }

        if (tables.hooks) {
            const auto res = exec_params_res(
                connection,
                "SELECT run_id, invocation_id, head_id, canonical_bytes "
                "FROM neograph_program_transition_hook_outbox_log_v1 "
                "WHERE owner_scope = $1::text ORDER BY run_id ASC, sequence ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                const std::string run_id = parse_text_required(res.get(), i, 0, "hook_log.run_id");
                const auto        it     = inventory.v2_runs.find(run_id);
                if (it == inventory.v2_runs.end()) continue;
                const std::string inv_id  = parse_text_required(res.get(), i, 1, "hook_log.invocation_id");
                const std::string head_id = parse_text_required(res.get(), i, 2, "hook_log.head_id");
                auto              entry   = HookOutboxEntry::parse(
                    parse_text_required(res.get(), i, 3, "hook_log.canonical_bytes"));
                if (entry.data().invocation.id() != inv_id || entry.id() != head_id) {
                    throw std::invalid_argument("Stored PostgreSQL v2 hook outbox binding is corrupt");
                }
                it->second.hooks.push_back(std::move(entry));
            }
        }

        if (tables.capsules) {
            const auto res = exec_params_res(
                connection,
                "SELECT source_run_id, source_lineage_head_id, capsule_id, capsule_bytes "
                "FROM neograph_program_graph_migration_capsules_v1 "
                "WHERE owner_scope = $1::text ORDER BY source_run_id ASC, source_lineage_head_id ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                const std::string source_run_id = parse_text_required(res.get(), i, 0, "capsule.source_run_id");
                const auto        it            = inventory.v2_runs.find(source_run_id);
                if (it == inventory.v2_runs.end()) continue;
                const std::string head_id    = parse_text_required(res.get(), i, 1, "capsule.head_id");
                const std::string capsule_id = parse_text_required(res.get(), i, 2, "capsule.capsule_id");
                auto              capsule    = GraphMigrationCapsule::parse(
                    parse_text_required(res.get(), i, 3, "capsule.capsule_bytes"));
                if (capsule.owner_scope() != owner_scope || capsule.source_run_id() != source_run_id ||
                    capsule.source_lineage_head_id() != head_id || capsule.id() != capsule_id) {
                    throw std::invalid_argument("Stored PostgreSQL v2 capsule binding is corrupt");
                }
                it->second.capsules.push_back(std::move(capsule));
                ++raw_runs.at(source_run_id).capsule_count;
            }
        }

        if (tables.lineage_heads) {
            const auto res = exec_params_res(
                connection,
                "SELECT lineage_id, head_bytes FROM neograph_program_run_lineage_heads_v1 "
                "WHERE owner_scope = $1::text ORDER BY lineage_id ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                std::string lin_id     = parse_text_required(res.get(), i, 0, "lin_heads.lineage_id");
                std::string head_bytes = parse_text_required(res.get(), i, 1, "lin_heads.head_bytes");
                auto        head       = ProgramRunLineage::parse(head_bytes);
                if (head.owner_scope() != owner_scope || head.lineage_id() != lin_id) {
                    throw std::invalid_argument("Stored PostgreSQL v2 lineage head binding is corrupt");
                }
                raw_lineages.emplace(lin_id, LineageRawMeta{std::move(head_bytes), 0, 0, 0, 0});
                memory_v3::V2LineageSnapshot snap{lin_id, std::move(head)};
                inventory.v2_lineages.emplace(std::move(lin_id), std::move(snap));
            }
        }

        if (tables.lineage_history) {
            const auto res = exec_params_res(
                connection,
                "SELECT lineage_id, head_id, canonical_bytes FROM neograph_program_run_lineage_history_v1 "
                "WHERE owner_scope = $1::text ORDER BY lineage_id ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                const std::string lin_id = parse_text_required(res.get(), i, 0, "lin_history.lineage_id");
                const auto        it     = inventory.v2_lineages.find(lin_id);
                if (it == inventory.v2_lineages.end()) continue;
                const std::string head_id = parse_text_required(res.get(), i, 1, "lin_history.head_id");
                auto              entry   = ProgramRunLineage::parse(
                    parse_text_required(res.get(), i, 2, "lin_history.canonical_bytes"));
                if (entry.owner_scope() != owner_scope || entry.lineage_id() != lin_id || entry.id() != head_id) {
                    throw std::invalid_argument("Stored PostgreSQL v2 lineage history binding is corrupt");
                }
                it->second.history.push_back(std::move(entry));
                ++raw_lineages.at(lin_id).history_count;
            }
        }

        if (tables.generations) {
            const auto res = exec_params_res(
                connection,
                "SELECT lineage_id, generation, generation_id, canonical_bytes "
                "FROM neograph_program_run_generations_v1 WHERE owner_scope = $1::text "
                "ORDER BY lineage_id ASC, generation ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                const std::string lin_id = parse_text_required(res.get(), i, 0, "generations.lineage_id");
                const auto        it     = inventory.v2_lineages.find(lin_id);
                if (it == inventory.v2_lineages.end()) continue;
                const std::uint64_t g   = parse_text_u64(res.get(), i, 1, "generations.generation");
                const std::string   gid = parse_text_required(res.get(), i, 2, "generations.generation_id");
                auto                gen = ProgramRunGeneration::parse(
                    parse_text_required(res.get(), i, 3, "generations.canonical_bytes"));
                if (gen.owner_scope() != owner_scope || gen.lineage_id() != lin_id || gen.generation() != g ||
                    gen.id() != gid) {
                    throw std::invalid_argument("Stored PostgreSQL v2 generation binding is corrupt");
                }
                it->second.generations.push_back(std::move(gen));
                ++raw_lineages.at(lin_id).gen_count;
            }
        }

        if (tables.generation_publications) {
            const auto res = exec_params_res(
                connection,
                "SELECT lineage_id, generation, generation_id, canonical_bytes "
                "FROM neograph_program_run_generation_publications_v1 WHERE owner_scope = $1::text "
                "ORDER BY lineage_id ASC, generation ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                const std::string lin_id = parse_text_required(res.get(), i, 0, "gen_pubs.lineage_id");
                const auto        it     = inventory.v2_lineages.find(lin_id);
                if (it == inventory.v2_lineages.end()) continue;
                const std::uint64_t g   = parse_text_u64(res.get(), i, 1, "gen_pubs.generation");
                const std::string   gid = parse_text_required(res.get(), i, 2, "gen_pubs.generation_id");
                auto pub = ProgramTransitionPublication::parse(
                    parse_text_required(res.get(), i, 3, "gen_pubs.canonical_bytes"));
                if (!pub.run_generation || pub.run_generation->owner_scope() != owner_scope ||
                    pub.run_generation->lineage_id() != lin_id || pub.run_generation->generation() != g ||
                    pub.run_generation->id() != gid) {
                    throw std::invalid_argument("Stored PostgreSQL v2 generation publication binding is corrupt");
                }
                it->second.generation_initial_publications.emplace(g, std::move(pub));
                ++raw_lineages.at(lin_id).gen_pub_count;
            }
        }

        if (tables.lineage_runs) {
            const auto res = exec_params_res(
                connection,
                "SELECT run_id, lineage_id FROM neograph_program_run_lineage_runs_v1 "
                "WHERE owner_scope = $1::text ORDER BY run_id ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                const std::string run_id = parse_text_required(res.get(), i, 0, "lineage_runs.run_id");
                const std::string lin_id = parse_text_required(res.get(), i, 1, "lineage_runs.lineage_id");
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
            const auto res = exec_params_res(
                connection,
                "SELECT parent_run_id, head_bytes FROM neograph_program_child_relation_heads_v1 "
                "WHERE owner_scope = $1::text ORDER BY parent_run_id ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                std::string parent_id  = parse_text_required(res.get(), i, 0, "rel_heads.parent_run_id");
                std::string head_bytes = parse_text_required(res.get(), i, 1, "rel_heads.head_bytes");
                auto        head       = ProgramChildRelationHead::parse(head_bytes);
                if (head.data().owner_scope != owner_scope || head.data().parent_run_id != parent_id) {
                    throw std::invalid_argument("Stored PostgreSQL v2 child relation head binding is corrupt");
                }
                raw_relations.emplace(parent_id, RelationRawMeta{std::move(head_bytes), 0});
                memory_v3::V2RelationSnapshot snap{parent_id, std::move(head)};
                inventory.v2_relations.emplace(std::move(parent_id), std::move(snap));
            }
        }

        if (tables.relation_rows) {
            const auto res = exec_params_res(
                connection,
                "SELECT parent_run_id, child_run_id, open, row_bytes FROM neograph_program_child_relations_v1 "
                "WHERE owner_scope = $1::text ORDER BY parent_run_id ASC, ordinal ASC;",
                owner_params);
            const int n = PQntuples(res.get());
            for (int i = 0; i < n; ++i) {
                const std::string parent_id = parse_text_required(res.get(), i, 0, "rel_rows.parent_run_id");
                const auto        it        = inventory.v2_relations.find(parent_id);
                if (it == inventory.v2_relations.end()) continue;
                const std::string child_id = parse_text_required(res.get(), i, 1, "rel_rows.child_run_id");
                const bool        open_col = parse_text_bool(res.get(), i, 2, "rel_rows.open");
                auto              row      = ProgramChildRelation::parse(
                    parse_text_required(res.get(), i, 3, "rel_rows.row_bytes"));
                if (row.owner_scope() != owner_scope || row.parent_run_id() != parent_id ||
                    row.child_run_id() != child_id || row.is_open() != open_col) {
                    throw std::invalid_argument("Stored PostgreSQL v2 child relation row binding is corrupt");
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

        if (const auto existing_owner_ord = find_owner_ordinal(connection, owner_scope)) {
            const std::string                    owner_ord_str = format_u64(*existing_owner_ord, "owner_ordinal");
            const std::array<detail::PgParam, 1> ord_params{detail::PgParam::text(owner_ord_str)};
            {
                const auto res = exec_params_res(connection, schema::kSelectOwnerRunRefsSql, ord_params);
                const int  n   = PQntuples(res.get());
                for (int i = 0; i < n; ++i) {
                    const std::string   rid     = parse_text_required(res.get(), i, 0, "run_ref.run_id");
                    const std::uint64_t r_ord   = parse_text_u64(res.get(), i, 1, "run_ref.run_ordinal");
                    const std::uint64_t r_seq   = parse_text_u64(res.get(), i, 2, "run_ref.sequence");
                    const bool          from_v2 = parse_text_u64(res.get(), i, 8, "run_ref.from_v2") != 0;
                    if (from_v2) {
                        inventory.existing_v3.seeded_v3_runs.insert(rid);
                    } else {
                        inventory.existing_v3.native_v3_runs.insert(rid);
                        known_run_heads.emplace(rid, memory_v3::ExistingRunHead{r_ord, r_seq});
                    }
                }
            }
            {
                const auto res = exec_params_res(connection, schema::kSelectOwnerLineageRefsSql, ord_params);
                const int  n   = PQntuples(res.get());
                for (int i = 0; i < n; ++i) {
                    const std::string lid     = parse_text_required(res.get(), i, 0, "lineage_ref.lineage_id");
                    const bool        from_v2 = parse_text_u64(res.get(), i, 4, "lineage_ref.from_v2") != 0;
                    if (from_v2) {
                        inventory.existing_v3.seeded_v3_lineages.insert(lid);
                    } else {
                        inventory.existing_v3.native_v3_lineages.insert(lid);
                    }
                }
            }
            {
                const auto res = exec_params_res(connection, schema::kSelectOwnerRelationRefsSql, ord_params);
                const int  n   = PQntuples(res.get());
                for (int i = 0; i < n; ++i) {
                    const std::string pid     = parse_text_required(res.get(), i, 0, "relation_ref.run_id");
                    const bool        from_v2 = parse_text_u64(res.get(), i, 4, "relation_ref.from_v2") != 0;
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

    std::uint64_t                      committed_units        = 0;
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

    const std::uint64_t                next_pass_count = prev_state.pass_count + 1ULL;
    const memory_v3::V3CodecEnv        read_env        = codec.read_env(false);
    const std::optional<std::uint64_t> write_profile   = codec.write_profile_id();
    const std::string                  writer_setting(schema::kWriterGenerationSetting);
    const std::string                  writer_gen_str = std::to_string(schema::kWriterGeneration);

    for (std::size_t i = 0; i < limit; ++i) {
        const memory_v3::SelectedReencodeUnit& unit_desc = selection.ordered_units[i];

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

        if (!write_profile.has_value()) {
            throw std::invalid_argument("PostgresV3Codec holds no registered write_profile_id for v2 re-encode");
        }

        for (int attempt = 0; attempt < kMaxUnitAttempts; ++attempt) {
            try {
                // Acquire session advisory lock BEFORE BEGIN REPEATABLE READ so the transaction's snapshot
                // is taken after prior owner-locked commits, then hand off to the xact lock and enable the GUC.
                PgOwnerSessionLockGuard session_lock(connection, owner_scope);
                PgReencTxGuard          write_tx(connection, schema::kBeginRepeatableReadSql);
                {
                    const std::string                    p1(owner_scope);
                    const std::array<detail::PgParam, 1> params{detail::PgParam::text(p1)};
                    (void)exec_params_res(connection, schema::kLockOwnerTransactionSql, params);
                }
                session_lock.release();
                {
                    const std::array<detail::PgParam, 2> params{
                        detail::PgParam::text(writer_setting), detail::PgParam::text(writer_gen_str)};
                    (void)exec_params_res(connection, "SELECT pg_catalog.set_config($1::text, $2::text, true);", params);
                }

                const std::optional<std::uint64_t> existing_owner = find_owner_ordinal(connection, owner_scope);

                bool already_v3_seeded = false;
                bool already_v3_native = false;
                if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::Lineage) {
                    bool seeded = false;
                    if (ref_check_has_conflict(connection, existing_owner, record_v3::StreamKind::Lineage, unit_desc.id,
                                               seeded)) {
                        already_v3_seeded = already_v3_seeded || seeded;
                        already_v3_native = !seeded;
                    }
                    for (const auto& rid : unit_desc.member_run_ids) {
                        bool r_seeded = false;
                        if (ref_check_has_conflict(connection, existing_owner, record_v3::StreamKind::Run, rid,
                                                   r_seeded)) {
                            already_v3_seeded = already_v3_seeded || r_seeded;
                            if (!r_seeded) already_v3_native = true;
                        }
                    }
                } else if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::SoloRun) {
                    bool seeded = false;
                    if (ref_check_has_conflict(connection, existing_owner, record_v3::StreamKind::Run, unit_desc.id,
                                               seeded)) {
                        already_v3_seeded = seeded;
                        already_v3_native = !seeded;
                    }
                } else {
                    bool seeded = false;
                    if (ref_check_has_conflict(connection, existing_owner, record_v3::StreamKind::Relation,
                                               unit_desc.id, seeded)) {
                        already_v3_seeded = seeded;
                        already_v3_native = !seeded;
                    }
                }

                if (already_v3_seeded) {
                    write_tx.rollback();
                    note_phase_b_skip(unit_desc, true);
                    break;
                }
                if (already_v3_native) {
                    write_tx.rollback();
                    if (committed_units > 0) needs_final_state_sync = true;
                    break;
                }

                bool v2_ok = false;
                if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::Lineage) {
                    v2_ok = reverify_v2_lineage(connection, tables, owner_scope, unit_desc.id,
                                                raw_lineages.at(unit_desc.id), unit_desc.member_run_ids, raw_runs);
                } else if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::SoloRun) {
                    v2_ok = reverify_v2_run(connection, tables, owner_scope, unit_desc.id, raw_runs.at(unit_desc.id),
                                            true);
                } else {
                    v2_ok = reverify_v2_relation(connection, tables, owner_scope, unit_desc.id,
                                                 raw_relations.at(unit_desc.id));
                }
                if (!v2_ok) {
                    write_tx.rollback();
                    note_phase_b_skip(unit_desc, false);
                    break;
                }

                const std::uint64_t owner_ord = ensure_owner_ordinal(connection, owner_scope);

                const auto lookup_lin = [&](std::string_view lin_id,
                                            std::string_view head_id) -> std::optional<memory_v3::ExistingLineageHead> {
                    const auto key = std::make_pair(std::string(lin_id), std::string(head_id));
                    if (const auto it = produced_lineage_heads.find(key); it != produced_lineage_heads.end()) {
                        return it->second;
                    }
                    memory_v3::populate_native_v3_lineage_heads(
                        layout, read_env, owner_ord, lin_id, produced_lineage_heads, loaded_native_lineages);
                    if (const auto it = produced_lineage_heads.find(key); it != produced_lineage_heads.end()) {
                        return it->second;
                    }
                    return std::nullopt;
                };

                const auto lookup_run = [&](std::string_view run_id) -> std::optional<memory_v3::ExistingRunHead> {
                    return memory_v3::lookup_native_v3_run_head(layout, owner_ord, run_id, known_run_heads);
                };

                const auto run_ord_of = [&](std::string_view rid) -> std::uint64_t {
                    return ensure_run_ordinal(connection, owner_ord, rid);
                };

                memory_v3::PlannedReencodeUnit planned;
                std::uint64_t                  delta_runs      = 0;
                std::uint64_t                  delta_lineages  = 0;
                std::uint64_t                  delta_relations = 0;
                const auto                     enc_env         = codec.read_env(false);
                const std::size_t              sb_threshold =
                    enc_env.enable_shared_blobs ? enc_env.shared_blob_threshold_bytes : 0;
                record_v3::SharedBlobWriteMemo unit_memo(
                    enc_env.shared_blob_write_memo ? enc_env.shared_blob_write_memo->budget_bytes() : 0);

                if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::Lineage) {
                    const std::uint64_t lin_ord = ensure_lineage_ordinal(connection, owner_ord, unit_desc.id);
                    const memory_v3::V2LineageSnapshot& lin = inventory.v2_lineages.at(unit_desc.id);
                    planned = memory_v3::plan_reencoded_lineage_unit(
                        owner_ord, lin_ord, lin, inventory.v2_runs, run_ord_of, lookup_lin, lookup_run,
                        codec.profiles(), read_env.read_env.rules(), *write_profile,
                        read_env.read_env.dictionaries(), sb_threshold, &unit_memo);
                    delta_lineages = 1;
                    delta_runs     = static_cast<std::uint64_t>(lin.generations.size());
                } else if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::SoloRun) {
                    const std::uint64_t             run_ord = ensure_run_ordinal(connection, owner_ord, unit_desc.id);
                    const memory_v3::V2RunSnapshot& run     = inventory.v2_runs.at(unit_desc.id);
                    planned = memory_v3::plan_reencoded_solo_run_unit(
                        owner_ord, run_ord, run, lookup_lin, lookup_run, codec.profiles(), read_env.read_env.rules(),
                        *write_profile, read_env.read_env.dictionaries(), sb_threshold, &unit_memo);
                    delta_runs = 1;
                } else {
                    const std::uint64_t parent_ord = ensure_run_ordinal(connection, owner_ord, unit_desc.id);
                    const memory_v3::V2RelationSnapshot& rel = inventory.v2_relations.at(unit_desc.id);
                    planned = memory_v3::plan_reencoded_relation_unit(
                        owner_ord, parent_ord, rel, run_ord_of, lookup_run, codec.profiles(), read_env.read_env.rules(),
                        *write_profile, read_env.read_env.dictionaries(), sb_threshold, &unit_memo);
                    delta_relations = 1;
                }

                // Delete migrated v2 rows FIRST so v2/v3 stream-guard triggers permit the write.
                if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::Lineage) {
                    for (const auto& rid : unit_desc.member_run_ids) {
                        delete_v2_run_rows(connection, tables, owner_scope, rid);
                    }
                    delete_v2_lineage_rows(connection, tables, owner_scope, unit_desc.id);
                } else if (unit_desc.kind == memory_v3::PlannedReencodeUnitKind::SoloRun) {
                    delete_v2_run_rows(connection, tables, owner_scope, unit_desc.id);
                } else {
                    delete_v2_relation_rows(connection, tables, owner_scope, unit_desc.id);
                }

                write_planned_unit_v3_with_owner(connection, owner_ord, planned);

                {
                    const std::string fmt = format_u64(static_cast<std::uint64_t>(schema::kV3WriteFormat), "write_format");
                    const std::array<detail::PgParam, 1> params{detail::PgParam::text(fmt)};
                    (void)exec_params_res(connection, schema::kRaiseStoreHeaderWriteFormatSql, params);
                }

                const std::uint64_t new_runs      = result.reencoded_runs + delta_runs;
                const std::uint64_t new_lineages  = result.reencoded_lineages + delta_lineages;
                const std::uint64_t new_relations = result.reencoded_relations + delta_relations;
                const std::uint64_t skipped_live =
                    result.skipped_live_runs + result.skipped_live_lineages + result.skipped_open_relations;
                const std::uint64_t total_skipped_now = skipped_live + result.skipped_seeded_streams;
                const bool          will_complete_now =
                    (i + 1 == limit) && (remaining_units == 0) && (total_skipped_now == 0);
                const std::uint64_t db_status = will_complete_now ? 1ULL : 0ULL;
                const auto          step_status =
                    will_complete_now ? ProgramTransitionLegacyReencodeStatus::Completed
                                      : ProgramTransitionLegacyReencodeStatus::PartialProgress;
                const std::string step_detail = memory_v3::format_reencode_detail(
                    step_status, prev_state.reencoded_runs + new_runs, prev_state.reencoded_lineages + new_lineages,
                    prev_state.reencoded_relations + new_relations, skipped_live, result.skipped_seeded_streams,
                    remaining_units + static_cast<std::uint64_t>(limit - (i + 1)));

                upsert_migration_state(
                    connection, owner_scope, options.migration_name, db_status, next_pass_count,
                    prev_state.reencoded_runs + new_runs, prev_state.reencoded_lineages + new_lineages,
                    prev_state.reencoded_relations + new_relations, skipped_live, result.skipped_seeded_streams,
                    step_detail);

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
                break;
            } catch (const PostgresV3StatementError& err) {
                if (PQstatus(connection) != CONNECTION_OK) {
                    throw;
                }
                if (!is_retryable_statement_error(err) || attempt + 1 >= kMaxUnitAttempts) {
                    throw;
                }
            }
        }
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

    if (committed_units > 0 && needs_final_state_sync) {
        for (int attempt = 0; attempt < kMaxUnitAttempts; ++attempt) {
            try {
                PgOwnerSessionLockGuard session_lock(connection, owner_scope);
                PgReencTxGuard          fix_tx(connection, schema::kBeginRepeatableReadSql);
                {
                    const std::string                    p1(owner_scope);
                    const std::array<detail::PgParam, 1> params{detail::PgParam::text(p1)};
                    (void)exec_params_res(connection, schema::kLockOwnerTransactionSql, params);
                }
                session_lock.release();
                const std::string persisted_detail = memory_v3::format_reencode_detail(
                    result.status, prev_state.reencoded_runs + result.reencoded_runs,
                    prev_state.reencoded_lineages + result.reencoded_lineages,
                    prev_state.reencoded_relations + result.reencoded_relations, total_skipped_live,
                    result.skipped_seeded_streams, result.remaining_units);
                upsert_migration_state(
                    connection, owner_scope, options.migration_name,
                    result.status == ProgramTransitionLegacyReencodeStatus::Completed ? 1ULL : 0ULL, result.pass_count,
                    prev_state.reencoded_runs + result.reencoded_runs,
                    prev_state.reencoded_lineages + result.reencoded_lineages,
                    prev_state.reencoded_relations + result.reencoded_relations, total_skipped_live,
                    result.skipped_seeded_streams, persisted_detail);
                fix_tx.commit();
                if (out_mutated) *out_mutated = true;
                break;
            } catch (const PostgresV3StatementError& err) {
                if (PQstatus(connection) != CONNECTION_OK) {
                    throw;
                }
                if (!is_retryable_statement_error(err) || attempt + 1 >= kMaxUnitAttempts) {
                    throw;
                }
            }
        }
    }

    return result;
}

}  // namespace neograph::program::detail::postgres_v3
