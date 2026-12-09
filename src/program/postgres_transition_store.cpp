#include <neograph/program/postgres_transition_store.h>

#include "../core/process_generation.h"
#include "canonical_json.h"
#include "checked_transitions.h"
#include "node_retry_budget.h"
#include "store_method_counters.h"
#include "command_publication_head.h"
#include "own_head_hints.h"
#include "publication_plan.h"
#include "publication_queue.h"
#include "run_record_cache.h"
#include "transition_history_fold.h"
#include "transition_validator.h"

#include <libpq-fe.h>

#include "postgres_pipeline.h"
#include "memory_v3_reads.h"
#include "postgres_v3_error.h"
#include "postgres_v3_gc.h"
#include "postgres_v3_mixed_reads.h"
#include "postgres_v3_open_internal.h"
#include "postgres_v3_reencode.h"
#include "postgres_v3_source.h"
#include "postgres_v3_seed.h"
#include <neograph/postgres_defaults.h>
#include <charconv>
#include "postgres_v3_writer.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "record_v3_typed.h"

#include <postgres_v3_schema_generated.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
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
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace neograph::program {
namespace {

using detail::transition::Borrowed;

class PgResult final {
public:
    explicit PgResult(PGresult* result) : result_(result) {}
    PgResult(const PgResult&) = delete;
    PgResult& operator=(const PgResult&) = delete;
    PgResult(PgResult&& other) noexcept : result_(std::exchange(other.result_, nullptr)) {}
    PgResult& operator=(PgResult&& other) noexcept {
        if (this != &other) {
            clear();
            result_ = std::exchange(other.result_, nullptr);
        }
        return *this;
    }
    ~PgResult() { clear(); }

    PGresult* get() const noexcept { return result_; }

private:
    void clear() noexcept {
        if (result_) PQclear(result_);
        result_ = nullptr;
    }
    PGresult* result_ = nullptr;
};

// Counts one statement of a store call on the connection it is sent on (the count belongs to the connection).
inline void note_statement(PGconn* connection) {
    detail::note_transition_statement(connection);
}

[[noreturn]] void throw_pg(PGconn* connection, std::string_view operation) {
    std::string message(operation);
    message += ": ";
    if (connection) {
        const auto* detail = PQerrorMessage(connection);
        if (detail && *detail) message += detail;
    }
    throw std::runtime_error(std::move(message));
}

// A statement the server refused. `sqlstate` is the code the server reported (empty when it reported none).
class PgError final : public std::runtime_error {
public:
    PgError(const std::string& message, ExecStatusType status, std::string sqlstate, std::string constraint = {})
        : std::runtime_error(message),
          status_(status),
          sqlstate_(std::move(sqlstate)),
          constraint_(std::move(constraint)) {}
    ExecStatusType status() const noexcept { return status_; }
    const std::string& sqlstate() const noexcept { return sqlstate_; }
    /// The constraint the statement violated (empty when the error names none).
    const std::string& constraint() const noexcept { return constraint_; }

private:
    ExecStatusType status_;
    std::string    sqlstate_;
    std::string    constraint_;
};

// A compare-and-swap statement that changed no row (or more than one) inserts a row into an always-empty table whose
// check constraint refuses it: the server aborts the transaction, so a COMMIT sent after the statement in the same
// pipeline is skipped and nothing of the publication is committed.
constexpr const char* CAS_GUARD_TABLE      = "neograph_program_transition_cas_guard_v1";
constexpr const char* CAS_GUARD_CONSTRAINT = "neograph_program_transition_cas_miss";

// SQLSTATE of a unique violation: another writer inserted the row a statement inserts.
constexpr const char* UNIQUE_VIOLATION = "23505";
// SQLSTATE of a serialization failure under REPEATABLE READ after waiting for a concurrent writer.
constexpr const char* SERIALIZATION_FAILURE = "40001";
// SQLSTATE emitted by the PostgreSQL trigger that refuses a write_format=2 write targeting a Format v3 stream.
constexpr const char* V2_WRITE_TARGETS_V3_SQLSTATE = "P0002";

// Whether `error` is a statement error answered by the server on a connection that is still open.
bool is_server_statement_error(PGconn* connection, const PgError& error) noexcept {
    detail::consume_available_input(connection);
    return PQstatus(connection) == CONNECTION_OK && error.status() == PGRES_FATAL_ERROR && !error.sqlstate().empty();
}

void check_result(PGconn* connection, const PgResult& result, std::string_view operation) {
    if (!result.get()) throw_pg(connection, operation);
    const auto status = PQresultStatus(result.get());
    if (status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK) return;
    std::string message(operation);
    message += ": ";
    const auto* detail = PQresultErrorMessage(result.get());
    if (detail && *detail) message += detail;
    const auto* sqlstate   = PQresultErrorField(result.get(), PG_DIAG_SQLSTATE);
    const auto* constraint = PQresultErrorField(result.get(), PG_DIAG_CONSTRAINT_NAME);
    if (sqlstate && std::string_view(sqlstate) == V2_WRITE_TARGETS_V3_SQLSTATE && constraint &&
        std::string_view(constraint) == detail::postgres_v3::schema::kV2WriteTargetsV3ConstraintName) {
        throw detail::postgres_v3::PostgresV3Error(
            detail::postgres_v3::PostgresV3ErrorReason::V3StreamUnderWriteFormat2, message);
    }
    throw PgError(message, status, sqlstate ? sqlstate : "", constraint ? constraint : "");
}

PgResult exec_sql(PGconn* connection, std::string_view sql) {
    note_statement(connection);
    detail::note_pg_sync_query(connection);
    PgResult result(PQexec(connection, std::string(sql).c_str()));
    check_result(connection, result, "PostgreSQL transition command");
    return result;
}

PgResult exec_params(PGconn* connection, std::string_view sql,
                     const std::vector<std::string>& params) {
    const auto wire_params = detail::text_params(params);  // refuses a value a C string would cut short
    note_statement(connection);
    PgResult result(detail::exec_params_formatted(connection, sql, wire_params).release());
    check_result(connection, result, "PostgreSQL transition parameterized command");
    return result;
}

// One statement and its parameters (an absent parameter is SQL NULL). A statement of a write phase may state what the
// server must answer for it to count as done.
struct SqlStatement {
    std::string                             sql;
    std::vector<std::optional<std::string>> params;
    /// Not empty: the statement is a compare-and-swap that carries the guard of cas_guarded(); this is the error a
    /// miss is reported as.
    std::string cas_failure;
    /// Not empty: the command tag the server must answer (the tag of a COMMIT that did not roll back is "COMMIT").
    std::string command_tag;
};

// `target` is a data-modifying statement with RETURNING; the result is the statement that runs it and refuses, on the
// server, to go on unless it changed exactly one row.
std::string cas_guarded(std::string_view target) {
    return "WITH changed AS (" + std::string(target) + " RETURNING 1) INSERT INTO " + CAS_GUARD_TABLE +
           "(ok) SELECT false WHERE (SELECT count(*) FROM changed) <> 1";
}

// The answer of a statement that was sent is as the statement says it must be.
void verify_statement_result(PGconn* connection, const SqlStatement& statement, const PgResult& result) {
    try {
        check_result(connection, result, "PostgreSQL transition statement");
    } catch (const PgError& error) {
        if (!statement.cas_failure.empty() && error.constraint() == CAS_GUARD_CONSTRAINT)
            throw PgError(statement.cas_failure, error.status(), error.sqlstate(), error.constraint());
        throw;
    }
    if (!statement.command_tag.empty()) {
        const auto* tag = PQcmdStatus(result.get());
        if (!tag || statement.command_tag != tag)
            throw std::runtime_error("PostgreSQL transition statement did not complete as " + statement.command_tag);
    }
}

// The parameters of a statement as typed descriptors over the statement's own strings: an absent parameter is NULL and a
// value with an embedded zero byte is refused.
std::vector<detail::PgParam> statement_params(const SqlStatement& statement) {
    return detail::text_params(statement.params);
}

PgResult exec_statement(PGconn* connection, const SqlStatement& statement,
                        const std::function<void(int)>* after_send = nullptr, bool fail_send = false) {
    const auto wire_params = statement_params(statement);
    const auto arrays      = detail::wire_arrays(wire_params);
    note_statement(connection);
    if ((after_send && *after_send) || fail_send) {
        if (fail_send && !(after_send && *after_send))
            throw_pg(connection, "PostgreSQL transition statement");
        detail::note_pg_sync_query(connection);
        if (PQsendQueryParams(connection, statement.sql.c_str(), static_cast<int>(wire_params.size()), nullptr,
                              arrays.values.empty() ? nullptr : arrays.values.data(),
                              arrays.lengths.empty() ? nullptr : arrays.lengths.data(),
                              arrays.formats.empty() ? nullptr : arrays.formats.data(), 0) != 1)
            throw_pg(connection, "PostgreSQL transition statement");
        while (const int flushed = PQflush(connection)) {
            if (flushed < 0) throw_pg(connection, "PostgreSQL transition statement");
        }
        if (after_send && *after_send) {
            (*after_send)(PQsocket(connection));
            detail::consume_available_input(connection);
            if (PQstatus(connection) == CONNECTION_BAD) throw_pg(connection, "PostgreSQL transition statement");
        }
        if (fail_send) throw_pg(connection, "PostgreSQL transition statement");
        PgResult last(nullptr);
        while (PGresult* raw = PQgetResult(connection)) last = PgResult(raw);
        verify_statement_result(connection, statement, last);
        return last;
    }
    PgResult result(detail::exec_params_formatted(connection, statement.sql, wire_params).release());
    verify_statement_result(connection, statement, result);
    return result;
}

// Sends `statements` in order and returns their results. One at a time when `pipeline` is false: each statement is
// answered and checked before the next is sent. In pipeline mode all are sent before any answer is read, the first
// statement that fails decides the error (every statement after it was aborted by the server), and a statement's own
// check runs when its answer is read.
std::vector<PgResult> run_statements(PGconn* connection, const std::vector<SqlStatement>& statements,
                                     bool pipeline, detail::PublicationTestHooks* hooks = nullptr,
                                     const std::function<void(int)>* after_send = nullptr,
                                     bool fail_send = false) {
    std::vector<PgResult> results;
    results.reserve(statements.size());
#ifdef LIBPQ_HAS_PIPELINING
    if (pipeline) {
        {
            detail::PgPipeline queue(connection, hooks ? &hooks->fail_pipeline_leave : nullptr);
            for (const auto& statement : statements) {
                const auto wire_params = statement_params(statement);
                note_statement(connection);
                queue.send(statement.sql, wire_params);
            }
            for (auto& result : queue.finish(after_send, fail_send)) results.emplace_back(result.release());
        }
        for (std::size_t index = 0; index < statements.size(); ++index)
            verify_statement_result(connection, statements[index], results[index]);
        return results;
    }
#else
    (void)pipeline;
    (void)hooks;
#endif
    for (std::size_t index = 0; index < statements.size(); ++index) {
        const bool last = index + 1 == statements.size();
        results.push_back(exec_statement(connection, statements[index], last ? after_send : nullptr,
                                         last && fail_send));
    }
    return results;
}

std::string row_text(const PgResult& result, int row, int column) {
    if (PQgetisnull(result.get(), row, column))
        throw std::invalid_argument("Stored PostgreSQL Program transition field is null");
    return std::string(PQgetvalue(result.get(), row, column),
                       static_cast<std::size_t>(PQgetlength(result.get(), row, column)));
}

std::optional<std::string> row_optional_text(const PgResult& result, int row, int column) {
    if (PQgetisnull(result.get(), row, column)) return std::nullopt;
    return row_text(result, row, column);
}

std::uint64_t parse_u64(std::string_view value, std::string_view field) {
    if (value.empty() || value.front() == '-')
        throw std::invalid_argument("Stored PostgreSQL Program transition " +
                                    std::string(field) + " is invalid");
    std::size_t consumed = 0;
    const auto result = std::stoull(std::string(value), &consumed);
    if (consumed != value.size())
        throw std::invalid_argument("Stored PostgreSQL Program transition " +
                                    std::string(field) + " is invalid");
    return result;
}

bool is_pipeline_off(PGconn* connection) noexcept {
#ifdef LIBPQ_HAS_PIPELINING
    return PQpipelineStatus(connection) == PQ_PIPELINE_OFF;
#else
    (void)connection;
    return true;
#endif
}

// Connected, idle outside any transaction, out of pipeline mode and blocking: the state every call expects to find.
bool is_clean_idle_connection(PGconn* connection) noexcept {
    return connection && PQstatus(connection) == CONNECTION_OK && PQtransactionStatus(connection) == PQTRANS_IDLE &&
           is_pipeline_off(connection) && PQisnonblocking(connection) == 0;
}

// The server process of a connection's current session, identified by pid and backend_start from pg_stat_activity so
// a reused pid is not mistaken for the same session. Read when a session opens or is reset, without counting as a
// transition statement.
struct SessionIdentity {
    int         pid = 0;
    std::string backend_start;

    bool known() const noexcept { return pid > 0 && !backend_start.empty(); }
};

SessionIdentity read_session_identity(PGconn* connection) noexcept {
    if (!is_clean_idle_connection(connection)) return {};
    const int pid = PQbackendPID(connection);
    if (pid <= 0) return {};
    const auto pid_text   = std::to_string(pid);
    const auto setting    = std::string(detail::postgres_v3::schema::kWriterGenerationSetting);
    const auto generation = std::to_string(detail::postgres_v3::schema::kWriterGeneration);
    PgResult   result(nullptr);
    try {
        result = PgResult(
            detail::exec_params_formatted(
                connection,
                "SELECT (SELECT backend_start FROM pg_stat_activity WHERE pid = $1), pg_catalog.set_config($2, $3, false)",
                std::array<detail::PgParam, 3>{detail::PgParam::text(pid_text), detail::PgParam::text(setting),
                                               detail::PgParam::text(generation)})
                .release());
    } catch (const std::exception&) {
        return {};  // an identity that cannot be read is an unknown identity
    }
    if (!result.get() || PQresultStatus(result.get()) != PGRES_TUPLES_OK || PQntuples(result.get()) != 1 ||
        PQnfields(result.get()) != 2 || PQgetisnull(result.get(), 0, 0))
        return {};
    std::string started(PQgetvalue(result.get(), 0, 0), static_cast<std::size_t>(PQgetlength(result.get(), 0, 0)));
    if (started.empty()) return {};
    return SessionIdentity{pid, std::move(started)};
}

// Forces PostgreSQL 12+ to cache generic query plans immediately without extra sync-query wire counts.
void apply_v3_session_tuning(PGconn* connection) noexcept {
    if (!connection || PQstatus(connection) != CONNECTION_OK ||
        PQtransactionStatus(connection) != PQTRANS_IDLE) {
        return;
    }
    if (PQserverVersion(connection) < 120000) return;
    if (PGresult* res = PQexec(connection, "SET plan_cache_mode = force_generic_plan")) {
        PQclear(res);
    }
}

// Starts the session over: the server ends the old session's transaction and releases its locks.
void reset_connection(PGconn* connection, SessionIdentity* identity = nullptr) noexcept {
    if (!connection) {
        if (identity) *identity = {};
        return;
    }
    detail::reset_pg_connection(connection);
    if (identity && !detail::has_pg_connection_reset_handler(connection)) {
        *identity = read_session_identity(connection);
    }
}

class Transaction final {
public:
    explicit Transaction(PGconn* connection, SessionIdentity* identity = nullptr)
        : connection_(connection), identity_(identity), reset_scope_(connection) {
        exec_sql(connection_, detail::postgres_v3::schema::kBeginRepeatableReadSql);
    }
    /// The BEGIN is the first statement of a batch the caller sends next. The transaction is rolled back on every exit
    /// that did not commit, whether or not the BEGIN reached the server.
    struct BegunByBatch {};
    Transaction(PGconn* connection, BegunByBatch, SessionIdentity* identity = nullptr)
        : connection_(connection), identity_(identity), reset_scope_(connection) {}
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
    // A connection still in pipeline mode refuses a ROLLBACK, and one that is not idle afterwards would carry its
    // transaction and locks into the store's next call: either is reset instead.
    ~Transaction() {
        if (!committed_) {
            if (!is_pipeline_off(connection_)) {
                reset_connection(connection_, identity_);
                return;
            }
            if (reset_scope_.was_reset() && is_clean_idle_connection(connection_)) {
                if (identity_ && (!identity_->known() || PQbackendPID(connection_) != identity_->pid)) {
                    *identity_ = read_session_identity(connection_);
                }
                return;
            }
            if (connection_ && PQstatus(connection_) == CONNECTION_OK &&
                PQtransactionStatus(connection_) != PQTRANS_IDLE) {
                try {
                    exec_sql(connection_, "ROLLBACK");
                } catch (...) {
                }
            }
        }
        if (!is_clean_idle_connection(connection_)) {
            reset_connection(connection_, identity_);
        } else if (identity_ && identity_->known() && PQbackendPID(connection_) != identity_->pid) {
            *identity_ = read_session_identity(connection_);
        }
    }
    void require_active_for_commit() const {
        if (reset_scope_.was_reset()) {
            throw detail::PgTransactionError(
                detail::PgTransactionErrorReason::ConnectionReset,
                "PostgreSQL transaction cannot commit because its connection was reset");
        }
        if (!connection_ || (PQtransactionStatus(connection_) != PQTRANS_INTRANS &&
                             PQtransactionStatus(connection_) != PQTRANS_INERROR)) {
            throw detail::PgTransactionError(
                detail::PgTransactionErrorReason::NotInTransaction,
                "PostgreSQL transaction cannot commit when no transaction is active");
        }
    }
    void commit(const std::function<void(int)>* after_send = nullptr, bool fail_send = false) {
        require_active_for_commit();
        (void)exec_statement(connection_, {"COMMIT", {}, {}, "COMMIT"}, after_send, fail_send);
        committed_ = true;
    }
    /// A batch whose last statement is COMMIT was answered as a commit.
    void committed_by_batch() noexcept { committed_ = true; }
    /// The session was reset after a lost connection, ending this transaction on the old session.
    void ended_by_reset() noexcept { committed_ = true; }

private:
    PGconn*                     connection_ = nullptr;
    SessionIdentity*            identity_   = nullptr;
    detail::PgConnectionResetScope reset_scope_;
    bool                        committed_  = false;
};

SqlStatement lock_owner_statement(std::string_view owner_scope) {
    return {"SELECT pg_advisory_xact_lock(hashtextextended($1, 0))", {std::string(owner_scope)}, {}, {}};
}

void lock_owner(PGconn* connection, std::string_view owner_scope) {
    (void)exec_statement(connection, lock_owner_statement(owner_scope));
}

struct StoredHead {
    ProgramRunRecord run_record;
    ProgramJournalRecord journal_record;
    std::optional<MigrationPlan> migration_plan;
    std::string last_publication_bytes;
};

struct CacheEpochFence {
    std::mutex*                       mutex    = nullptr;
    const std::atomic<std::uint64_t>* epoch    = nullptr;
    std::uint64_t                     expected = 0;

    [[nodiscard]] bool is_current_locked() const noexcept {
        return !epoch || epoch->load(std::memory_order_acquire) == expected;
    }

    void erase_run_record(detail::RunRecordCache* cache, std::string_view owner_scope,
                          std::string_view run_id) const {
        if (!cache) return;
        if (mutex) {
            std::lock_guard cache_lock(*mutex);
            cache->erase(owner_scope, run_id);
        } else {
            cache->erase(owner_scope, run_id);
        }
    }
};

ProgramRunRecord parse_run_record(detail::RunRecordCache* cache,
                                  std::string_view        owner_scope,
                                  std::string_view        run_id,
                                  std::string_view        stored_bytes,
                                  CacheEpochFence         fence = {}) {
    if (cache) {
        if (fence.mutex) {
            std::lock_guard cache_lock(*fence.mutex);
            if (fence.is_current_locked()) {
                return cache->parse(owner_scope, run_id, stored_bytes);
            }
            cache->erase(owner_scope, run_id);
        } else {
            return cache->parse(owner_scope, run_id, stored_bytes);
        }
    }
    auto parsed = ProgramRunRecord::parse(stored_bytes);
    if (parsed.owner_scope() != owner_scope || parsed.run_id() != run_id) {
        throw std::invalid_argument("Stored Program run record key binding is corrupt");
    }
    return parsed;
}

std::optional<StoredHead> load_head(PGconn*                 connection,
                                    std::string_view        owner_scope,
                                    std::string_view        run_id,
                                    bool                    lock  = false,
                                    detail::RunRecordCache* cache = nullptr,
                                    CacheEpochFence         fence = {}) {
    auto result = exec_params(
        connection,
        std::string("SELECT run_record_bytes, journal_record_bytes, migration_plan_bytes, "
                    "last_publication_bytes FROM neograph_program_transition_run_heads_v2 "
                    "WHERE owner_scope = $1 AND run_id = $2") +
            (lock ? " FOR UPDATE" : ""),
        {std::string(owner_scope), std::string(run_id)});
    if (PQntuples(result.get()) == 0) {
        fence.erase_run_record(cache, owner_scope, run_id);
        return std::nullopt;
    }
    if (PQntuples(result.get()) != 1 || PQnfields(result.get()) != 4)
        throw std::invalid_argument("Stored PostgreSQL Program transition head shape is invalid");
    auto migration = row_optional_text(result, 0, 2);
    return StoredHead{
        parse_run_record(cache, owner_scope, run_id, row_text(result, 0, 0), fence),
        ProgramJournalRecord::parse(row_text(result, 0, 1)),
        migration ? std::optional<MigrationPlan>(MigrationPlan::parse(*migration)) : std::nullopt,
        row_text(result, 0, 3)};
}

// One column of a run head, for a caller that needs only that column. An absent row reads as absent and
// drops the parsed-record cache entry, as load_head does.
PgResult select_head_column(PGconn* connection, std::string_view owner_scope, std::string_view run_id,
                            const char* column, detail::RunRecordCache* cache, CacheEpochFence fence = {}) {
    auto result = exec_params(
        connection,
        std::string("SELECT ") + column +
            " FROM neograph_program_transition_run_heads_v2 WHERE owner_scope = $1 AND run_id = $2",
        {std::string(owner_scope), std::string(run_id)});
    if (PQntuples(result.get()) == 0) fence.erase_run_record(cache, owner_scope, run_id);
    if (PQntuples(result.get()) > 1 || (PQntuples(result.get()) == 1 && PQnfields(result.get()) != 1))
        throw std::invalid_argument("Stored PostgreSQL Program transition head shape is invalid");
    return result;
}

std::optional<ProgramRunRecord> load_head_run_record(PGconn* connection, std::string_view owner_scope,
                                                     std::string_view        run_id,
                                                     detail::RunRecordCache* cache,
                                                     CacheEpochFence         fence = {}) {
    const auto result = select_head_column(connection, owner_scope, run_id, "run_record_bytes", cache, fence);
    if (PQntuples(result.get()) == 0) return std::nullopt;
    return parse_run_record(cache, owner_scope, run_id, row_text(result, 0, 0), fence);
}

std::optional<ProgramJournalRecord> load_head_journal_record(PGconn* connection,
                                                             std::string_view owner_scope,
                                                             std::string_view run_id,
                                                             detail::RunRecordCache* cache,
                                                             CacheEpochFence fence = {}) {
    const auto result = select_head_column(connection, owner_scope, run_id, "journal_record_bytes", cache, fence);
    if (PQntuples(result.get()) == 0) return std::nullopt;
    return ProgramJournalRecord::parse(row_text(result, 0, 0));
}

std::optional<MigrationPlan> load_head_migration_plan(PGconn* connection, std::string_view owner_scope,
                                                      std::string_view run_id,
                                                      detail::RunRecordCache* cache,
                                                      CacheEpochFence fence = {}) {
    const auto result = select_head_column(connection, owner_scope, run_id, "migration_plan_bytes", cache, fence);
    if (PQntuples(result.get()) == 0) return std::nullopt;
    const auto migration = row_optional_text(result, 0, 0);
    return migration ? std::optional<MigrationPlan>(MigrationPlan::parse(*migration)) : std::nullopt;
}

ProgramExecutionLease parse_execution_lease(std::string_view owner_scope, std::string_view run_id,
                                            std::string_view lease_id, std::string_view lease_bytes) {
    auto lease = ProgramExecutionLease::parse(lease_bytes);
    if (lease.owner_scope() != owner_scope || lease.run_id() != run_id || lease.id() != lease_id)
        throw std::invalid_argument("Stored PostgreSQL execution lease is corrupt");
    return lease;
}

struct StoredHeadAndLease {
    std::optional<StoredHead>            head;
    std::optional<ProgramExecutionLease> lease;
};

// The run head, locked, and the execution lease of the run, in one statement. Every write of a lease is a
// publication of its run, which holds this head's lock and the owner lock; a lease row references its head, so a
// run without a head has no lease.
StoredHeadAndLease load_head_and_lease_for_update(PGconn* connection, std::string_view owner_scope,
                                                  std::string_view run_id,
                                                  detail::RunRecordCache* cache,
                                                  CacheEpochFence fence = {}) {
    auto result = exec_params(
        connection,
        "SELECT h.run_record_bytes, h.journal_record_bytes, h.migration_plan_bytes, "
        "h.last_publication_bytes, l.lease_id, l.lease_bytes "
        "FROM neograph_program_transition_run_heads_v2 h "
        "LEFT JOIN neograph_program_execution_leases_v1 l "
        "ON l.owner_scope = h.owner_scope AND l.run_id = h.run_id "
        "WHERE h.owner_scope = $1 AND h.run_id = $2 FOR UPDATE OF h",
        {std::string(owner_scope), std::string(run_id)});
    if (PQntuples(result.get()) == 0) {
        fence.erase_run_record(cache, owner_scope, run_id);
        return {};
    }
    if (PQntuples(result.get()) != 1 || PQnfields(result.get()) != 6)
        throw std::invalid_argument("Stored PostgreSQL Program transition head shape is invalid");
    auto migration = row_optional_text(result, 0, 2);
    StoredHeadAndLease loaded;
    loaded.head = StoredHead{
        parse_run_record(cache, owner_scope, run_id, row_text(result, 0, 0), fence),
        ProgramJournalRecord::parse(row_text(result, 0, 1)),
        migration ? std::optional<MigrationPlan>(MigrationPlan::parse(*migration)) : std::nullopt,
        row_text(result, 0, 3)};
    if (!PQgetisnull(result.get(), 0, 4))
        loaded.lease = parse_execution_lease(owner_scope, run_id, row_text(result, 0, 4),
                                             row_text(result, 0, 5));
    return loaded;
}

ProgramRunLineage parse_lineage_head(std::string_view bytes, std::string_view owner_scope,
                                     std::string_view lineage_id) {
    auto lineage = ProgramRunLineage::parse(bytes);
    if (lineage.owner_scope() != owner_scope || lineage.lineage_id() != lineage_id)
        throw std::invalid_argument("Stored PostgreSQL Program lineage head binding is corrupt");
    return lineage;
}

// The lineage a run belongs to and that lineage's head, in one statement (optionally locking the head). `id` is
// empty when the run belongs to no lineage; `head` is empty when the association names a lineage with no head.
struct RunLineageRead {
    std::optional<std::string>       id;
    std::optional<ProgramRunLineage> head;
};

RunLineageRead load_run_lineage_and_head(PGconn* connection, std::string_view owner_scope,
                                         std::string_view run_id, bool lock) {
    // A row lock cannot be taken on the nullable side of an outer join: the locking form reads the head in a
    // locking common table expression instead.
    auto result = exec_params(
        connection,
        lock ? "WITH r AS (SELECT owner_scope, lineage_id FROM neograph_program_run_lineage_runs_v1 "
               "WHERE owner_scope = $1 AND run_id = $2), "
               "h AS (SELECT lh.lineage_id, lh.head_bytes FROM neograph_program_run_lineage_heads_v1 lh "
               "JOIN r ON lh.owner_scope = r.owner_scope AND lh.lineage_id = r.lineage_id FOR UPDATE OF lh) "
               "SELECT r.lineage_id, h.head_bytes FROM r LEFT JOIN h ON h.lineage_id = r.lineage_id"
             : "SELECT r.lineage_id, h.head_bytes FROM neograph_program_run_lineage_runs_v1 r "
               "LEFT JOIN neograph_program_run_lineage_heads_v1 h "
               "ON h.owner_scope = r.owner_scope AND h.lineage_id = r.lineage_id "
               "WHERE r.owner_scope = $1 AND r.run_id = $2",
        {std::string(owner_scope), std::string(run_id)});
    if (PQntuples(result.get()) == 0) return {};
    if (PQntuples(result.get()) != 1 || PQnfields(result.get()) != 2)
        throw std::invalid_argument("Stored PostgreSQL run-lineage shape is invalid");
    RunLineageRead read;
    read.id = row_text(result, 0, 0);
    if (const auto bytes = row_optional_text(result, 0, 1))
        read.head = parse_lineage_head(*bytes, owner_scope, *read.id);
    return read;
}

std::optional<ProgramRunLineage> load_current_lineage_head(
    PGconn* connection, std::string_view owner_scope, std::string_view lineage_id,
    bool lock = false) {
    auto result = exec_params(
        connection,
        std::string("SELECT head_bytes FROM neograph_program_run_lineage_heads_v1 "
                    "WHERE owner_scope = $1 AND lineage_id = $2") +
            (lock ? " FOR UPDATE" : ""),
        {std::string(owner_scope), std::string(lineage_id)});
    if (PQntuples(result.get()) == 0) return std::nullopt;
    if (PQntuples(result.get()) != 1 || PQnfields(result.get()) != 1)
        throw std::invalid_argument("Stored PostgreSQL Program lineage head shape is invalid");
    return parse_lineage_head(row_text(result, 0, 0), owner_scope, lineage_id);
}

std::optional<ProgramRunLineage> load_historical_lineage_head(
    PGconn* connection, std::string_view owner_scope, std::string_view lineage_id,
    std::string_view head_id) {
    auto result = exec_params(
        connection,
        "SELECT canonical_bytes FROM neograph_program_run_lineage_history_v1 "
        "WHERE owner_scope = $1 AND lineage_id = $2 AND head_id = $3",
        {std::string(owner_scope), std::string(lineage_id), std::string(head_id)});
    if (PQntuples(result.get()) == 0) return std::nullopt;
    if (PQntuples(result.get()) != 1 || PQnfields(result.get()) != 1)
        throw std::invalid_argument("Stored PostgreSQL Program lineage history shape is invalid");
    auto lineage = ProgramRunLineage::parse(row_text(result, 0, 0));
    if (lineage.owner_scope() != owner_scope || lineage.lineage_id() != lineage_id ||
        lineage.id() != head_id)
        throw std::invalid_argument("Stored PostgreSQL Program lineage history is corrupt");
    return lineage;
}

std::optional<ProgramRunGeneration> load_generation_record(
    PGconn* connection, std::string_view owner_scope, std::string_view lineage_id,
    std::uint64_t generation, detail::GenerationCache* cache = nullptr, CacheEpochFence fence = {}) {
    if (generation == 0 || generation > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return std::nullopt;
    }
    if (cache) {
        if (fence.mutex) {
            std::lock_guard cache_lock(*fence.mutex);
            if (fence.is_current_locked()) {
                if (auto cached = cache->get(owner_scope, lineage_id, generation)) return cached;
            }
        } else if (auto cached = cache->get(owner_scope, lineage_id, generation)) {
            return cached;
        }
    }
    auto result = exec_params(
        connection,
        "SELECT generation_id, canonical_bytes FROM neograph_program_run_generations_v1 "
        "WHERE owner_scope = $1 AND lineage_id = $2 AND generation = $3",
        {std::string(owner_scope), std::string(lineage_id), std::to_string(generation)});
    if (PQntuples(result.get()) == 0) return std::nullopt;
    if (PQntuples(result.get()) != 1 || PQnfields(result.get()) != 2)
        throw std::invalid_argument("Stored PostgreSQL Program generation shape is invalid");
    auto value = ProgramRunGeneration::parse(row_text(result, 0, 1));
    if (value.owner_scope() != owner_scope || value.lineage_id() != lineage_id ||
        value.generation() != generation || value.id() != row_text(result, 0, 0))
        throw std::invalid_argument("Stored PostgreSQL Program generation binding is corrupt");
    if (cache) {
        if (fence.mutex) {
            std::lock_guard cache_lock(*fence.mutex);
            if (fence.is_current_locked()) {
                cache->put(owner_scope, lineage_id, generation, value);
            }
        } else {
            cache->put(owner_scope, lineage_id, generation, value);
        }
    }
    return value;
}

std::optional<ProgramTransitionPublication> load_generation_initial_publication_record(
    PGconn* connection, std::string_view owner_scope, std::string_view lineage_id,
    std::uint64_t generation) {
    if (generation == 0 || generation > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return std::nullopt;
    }
    auto result = exec_params(
        connection,
        "SELECT generation_id, canonical_bytes "
        "FROM neograph_program_run_generation_publications_v1 "
        "WHERE owner_scope = $1 AND lineage_id = $2 AND generation = $3",
        {std::string(owner_scope), std::string(lineage_id), std::to_string(generation)});
    if (PQntuples(result.get()) == 0) return std::nullopt;
    if (PQntuples(result.get()) != 1 || PQnfields(result.get()) != 2)
        throw std::invalid_argument("Stored PostgreSQL generation publication shape is invalid");
    auto publication = ProgramTransitionPublication::parse(row_text(result, 0, 1));
    if (!publication.run_generation || publication.run_generation->generation() != generation ||
        publication.run_generation->lineage_id() != lineage_id ||
        publication.run_generation->owner_scope() != owner_scope ||
        publication.run_generation->id() != row_text(result, 0, 0))
        throw std::invalid_argument("Stored PostgreSQL generation publication is corrupt");
    return publication;
}

std::optional<GraphMigrationCapsule> load_graph_migration_capsule_record(
    PGconn* connection, std::string_view owner_scope, std::string_view source_run_id,
    std::string_view source_lineage_head_id) {
    auto result = exec_params(
        connection,
        "SELECT capsule_id, capsule_bytes FROM neograph_program_graph_migration_capsules_v1 "
        "WHERE owner_scope = $1 AND source_run_id = $2 AND source_lineage_head_id = $3",
        {std::string(owner_scope), std::string(source_run_id),
         std::string(source_lineage_head_id)});
    if (PQntuples(result.get()) == 0) return std::nullopt;
    if (PQntuples(result.get()) != 1 || PQnfields(result.get()) != 2)
        throw std::invalid_argument("Stored PostgreSQL graph migration capsule shape is invalid");
    auto capsule = GraphMigrationCapsule::parse(row_text(result, 0, 1));
    if (capsule.owner_scope() != owner_scope || capsule.source_run_id() != source_run_id ||
        capsule.source_lineage_head_id() != source_lineage_head_id ||
        capsule.id() != row_text(result, 0, 0))
        throw std::invalid_argument("Stored PostgreSQL graph migration capsule is corrupt");
    return capsule;
}

std::optional<ProgramExecutionLease> load_execution_lease_record(
    PGconn* connection, std::string_view owner_scope, std::string_view run_id,
    bool lock = false) {
    auto result = exec_params(
        connection,
        std::string("SELECT lease_id, lease_bytes FROM neograph_program_execution_leases_v1 "
                    "WHERE owner_scope = $1 AND run_id = $2") +
            (lock ? " FOR UPDATE" : ""),
        {std::string(owner_scope), std::string(run_id)});
    if (PQntuples(result.get()) == 0) return std::nullopt;
    if (PQntuples(result.get()) != 1 || PQnfields(result.get()) != 2)
        throw std::invalid_argument("Stored PostgreSQL execution lease shape is invalid");
    return parse_execution_lease(owner_scope, run_id, row_text(result, 0, 0), row_text(result, 0, 1));
}

// A stored command from the columns of its row: sequence, coordinate id and canonical bytes.
ProgramJavaScriptCommandJournalEntry parse_command_row(std::string_view sequence_text, std::string_view coordinate_id,
                                                       std::string_view bytes) {
    const auto sequence = parse_u64(sequence_text, "command sequence");
    auto       entry    = ProgramJavaScriptCommandJournalEntry::parse(bytes);
    if (entry.sequence() != sequence || entry.coordinate_id() != coordinate_id)
        throw std::invalid_argument("Stored PostgreSQL JavaScript command is corrupt");
    return entry;
}

std::optional<ProgramJavaScriptCommandJournalEntry> load_latest_javascript_command(
    PGconn* connection, std::string_view owner_scope, std::string_view run_id) {
    auto result = exec_params(
        connection,
        "SELECT sequence, coordinate_id, canonical_bytes FROM "
        "neograph_program_transition_javascript_command_log_v2 "
        "WHERE owner_scope = $1 AND run_id = $2 ORDER BY sequence DESC LIMIT 1",
        {std::string(owner_scope), std::string(run_id)});
    if (PQntuples(result.get()) == 0) return std::nullopt;
    if (PQntuples(result.get()) != 1 || PQnfields(result.get()) != 3)
        throw std::invalid_argument("Stored PostgreSQL JavaScript command shape is invalid");
    return parse_command_row(row_text(result, 0, 0), row_text(result, 0, 1), row_text(result, 0, 2));
}

std::string context_publication_bytes(const ProgramContextPublication& context) {
    json artifacts = json::array();
    for (const auto& artifact : context.artifacts)
        artifacts.push_back(detail::parse_json_strict(artifact.serialize_canonical()));
    return detail::canonical_json_bytes(
        json{{"epoch", detail::parse_json_strict(context.epoch.serialize_canonical())},
             {"artifacts", std::move(artifacts)},
             {"assembly_receipt",
              detail::parse_json_strict(context.assembly_receipt.serialize_canonical())}});
}

ProgramContextPublication parse_context_publication_bytes(std::string_view bytes,
                                                           const ProgramRunRecord& run) {
    const auto encoded = detail::parse_json_strict(bytes);
    if (!encoded.is_object())
        throw std::invalid_argument("Stored Program context publication must be an object");
    detail::reject_unknown_fields(encoded, "Stored Program context publication",
                                  {"epoch", "artifacts", "assembly_receipt"});
    if (!encoded.contains("epoch") || !encoded.contains("artifacts") ||
        !encoded.contains("assembly_receipt") || !encoded.at("artifacts").is_array())
        throw std::invalid_argument("Stored Program context publication is incomplete");
    auto epoch = ContextEpoch::parse(detail::canonical_json_bytes(encoded.at("epoch")));
    std::vector<ContextArtifact> artifacts;
    for (const auto& artifact : encoded.at("artifacts"))
        artifacts.push_back(ContextArtifact::parse(detail::canonical_json_bytes(artifact)));
    auto receipt = ContextAssemblyReceipt::parse(
        detail::canonical_json_bytes(encoded.at("assembly_receipt")), epoch, artifacts);
    ProgramContextPublication context{std::move(epoch), std::move(artifacts), std::move(receipt)};
    validate_program_context_publication(context, run);
    return context;
}

std::vector<ProgramContextPublication> load_context_publication_log(
    PGconn* connection, std::string_view owner_scope, std::string_view run_id,
    const ProgramRunRecord& run) {
    auto rows = exec_params(
        connection,
        "SELECT sequence, canonical_bytes FROM neograph_program_transition_context_log_v1 "
        "WHERE owner_scope = $1 AND run_id = $2 ORDER BY sequence ASC",
        {std::string(owner_scope), std::string(run_id)});
    std::vector<ProgramContextPublication> result;
    for (int row = 0; row < PQntuples(rows.get()); ++row) {
        const auto sequence = parse_u64(row_text(rows, row, 0), "context sequence");
        auto context = parse_context_publication_bytes(row_text(rows, row, 1), run);
        if (context.epoch.sequence() != sequence)
            throw std::invalid_argument("Stored PostgreSQL context sequence is corrupt");
        result.push_back(std::move(context));
    }
    return result;
}

detail::transition::TransitionReads::LatestContextPublication load_latest_context_publication_log(
    PGconn* connection, std::string_view owner_scope, std::string_view run_id,
    const ProgramRunRecord& run) {
    auto rows = exec_params(
        connection,
        "SELECT "
        "(SELECT inner_ctx.sequence FROM neograph_program_transition_context_log_v1 AS inner_ctx "
        " WHERE inner_ctx.owner_scope = $1 AND inner_ctx.run_id = $2 "
        " ORDER BY inner_ctx.sequence ASC LIMIT 1) AS min_sequence, "
        "ctx.sequence, ctx.canonical_bytes "
        "FROM neograph_program_transition_context_log_v1 AS ctx "
        "WHERE ctx.owner_scope = $1 AND ctx.run_id = $2 ORDER BY ctx.sequence DESC LIMIT 1",
        {std::string(owner_scope), std::string(run_id)});
    if (PQntuples(rows.get()) == 0) return {true, std::nullopt};
    if (PQntuples(rows.get()) != 1 || PQnfields(rows.get()) != 3)
        throw std::invalid_argument("Stored PostgreSQL context row shape is invalid");
    const auto min_seq  = parse_u64(row_text(rows, 0, 0), "context sequence");
    const auto sequence = parse_u64(row_text(rows, 0, 1), "context sequence");
    if (min_seq == 0 || sequence == 0)
        throw std::invalid_argument("Stored PostgreSQL context sequence is corrupt");
    if (min_seq != 1) return {false, std::nullopt};
    auto context = parse_context_publication_bytes(row_text(rows, 0, 2), run);
    if (context.epoch.sequence() != sequence)
        throw std::invalid_argument("Stored PostgreSQL context sequence is corrupt");
    if ((sequence == 1 && context.epoch.predecessor_id().has_value()) ||
        (sequence > 1 && !context.epoch.predecessor_id().has_value())) {
        return {false, std::nullopt};
    }
    return {true, std::move(context)};
}

std::vector<ProgramContextPublication> load_context_publication_history(
    PGconn* connection, std::string_view owner_scope, std::string_view run_id,
    detail::RunRecordCache* cache = nullptr, CacheEpochFence fence = {}) {
    const auto run = load_head_run_record(connection, owner_scope, run_id, cache, fence);
    if (!run) return {};
    return load_context_publication_log(connection, owner_scope, run_id, *run);
}

std::vector<HookOutboxEntry> load_hook_outbox_heads(
    PGconn* connection, std::string_view owner_scope, std::string_view run_id,
    const ProgramRunRecord& run) {
    auto rows = exec_params(
        connection,
        "SELECT invocation_id, canonical_bytes FROM "
        "neograph_program_transition_hook_outbox_log_v1 "
        "WHERE owner_scope = $1 AND run_id = $2 ORDER BY sequence ASC",
        {std::string(owner_scope), std::string(run_id)});
    detail::transition::HookHeadFold heads;
    for (int row = 0; row < PQntuples(rows.get()); ++row) {
        auto entry = HookOutboxEntry::parse(row_text(rows, row, 1));
        if (entry.data().invocation.id() != row_text(rows, row, 0))
            throw std::invalid_argument("Stored PostgreSQL hook invocation is corrupt");
        if (!heads.append_checked(entry, run))
            throw std::invalid_argument("Stored PostgreSQL hook history is corrupt");
    }
    return std::move(heads).heads();
}

std::optional<HookOutboxEntry> load_hook_outbox_head_for_invocation(
    PGconn* connection, std::string_view owner_scope, std::string_view run_id,
    std::string_view invocation_id, const ProgramRunRecord& run) {
    auto rows = exec_params(
        connection,
        "SELECT invocation_id, canonical_bytes FROM "
        "neograph_program_transition_hook_outbox_log_v1 "
        "WHERE owner_scope = $1 AND run_id = $2 AND invocation_id = $3 "
        "ORDER BY sequence ASC",
        {std::string(owner_scope), std::string(run_id), std::string(invocation_id)});
    if (PQntuples(rows.get()) == 0) return std::nullopt;
    if (PQnfields(rows.get()) != 2)
        throw std::invalid_argument("Stored PostgreSQL hook row shape is invalid");
    detail::transition::HookHeadFold heads;
    for (int row = 0; row < PQntuples(rows.get()); ++row) {
        auto entry = HookOutboxEntry::parse(row_text(rows, row, 1));
        if (entry.data().invocation.id() != row_text(rows, row, 0) ||
            entry.data().invocation.id() != invocation_id)
            throw std::invalid_argument("Stored PostgreSQL hook invocation is corrupt");
        if (!heads.append_checked(entry, run))
            throw std::invalid_argument("Stored PostgreSQL hook history is corrupt");
    }
    auto folded = std::move(heads).heads();
    if (folded.empty()) return std::nullopt;
    return std::move(folded.front());
}

std::vector<ProgramChildSynthesisRecord> synthesis_heads_of_rows(const PgResult&   rows,
                                                                 std::string_view owner_scope,
                                                                 std::string_view run_id) {
    std::vector<ProgramChildSynthesisRecord> heads;
    for (int row = 0; row < PQntuples(rows.get()); ++row) {
        if (PQgetisnull(rows.get(), row, 0)) continue;  // the run has a head and no synthesis rows
        auto entry = ProgramChildSynthesisRecord::parse(row_text(rows, row, 2));
        if (entry.data().proposal.id() != row_text(rows, row, 0) ||
            entry.id() != row_text(rows, row, 1))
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
    return heads;
}

std::vector<ProgramChildSynthesisRecord> load_synthesis_heads(PGconn*          connection,
                                                              std::string_view owner_scope,
                                                              std::string_view run_id) {
    const auto rows = exec_params(connection,
                                  "SELECT proposal_id, head_id, canonical_bytes FROM "
                                  "neograph_program_transition_synthesis_log_v1 "
                                  "WHERE owner_scope=$1 AND run_id=$2 ORDER BY sequence ASC",
                                  {std::string(owner_scope), std::string(run_id)});
    return synthesis_heads_of_rows(rows, owner_scope, run_id);
}

// The synthesis records of a stored run, or none when the run has no head: one statement reads both.
std::vector<ProgramChildSynthesisRecord> load_synthesis_heads_of_stored_run(PGconn*          connection,
                                                                            std::string_view owner_scope,
                                                                            std::string_view run_id) {
    const auto rows = exec_params(
        connection,
        "SELECT l.proposal_id, l.head_id, l.canonical_bytes "
        "FROM neograph_program_transition_run_heads_v2 h "
        "LEFT JOIN neograph_program_transition_synthesis_log_v1 l "
        "ON l.owner_scope = h.owner_scope AND l.run_id = h.run_id "
        "WHERE h.owner_scope = $1 AND h.run_id = $2 ORDER BY l.sequence ASC",
        {std::string(owner_scope), std::string(run_id)});
    return synthesis_heads_of_rows(rows, owner_scope, run_id);
}

std::vector<ProgramJavaScriptCommandJournalEntry> load_all_javascript_commands(
    PGconn* connection, std::string_view owner_scope, std::string_view run_id,
    detail::RunRecordCache* cache = nullptr, CacheEpochFence fence = {}) {
    auto rows = exec_params(
        connection,
        "SELECT sequence, coordinate_id, canonical_bytes FROM "
        "neograph_program_transition_javascript_command_log_v2 "
        "WHERE owner_scope = $1 AND run_id = $2 ORDER BY sequence ASC",
        {std::string(owner_scope), std::string(run_id)});
    std::vector<ProgramJavaScriptCommandJournalEntry> result;
    for (int row = 0; row < PQntuples(rows.get()); ++row) {
        const auto sequence = parse_u64(row_text(rows, row, 0), "command sequence");
        auto entry = ProgramJavaScriptCommandJournalEntry::parse(row_text(rows, row, 2));
        if (entry.sequence() != sequence || entry.coordinate_id() != row_text(rows, row, 1))
            throw std::invalid_argument("Stored PostgreSQL JavaScript command is corrupt");
        result.push_back(std::move(entry));
    }
    if (!result.empty()) {
        const auto run = load_head_run_record(connection, owner_scope, run_id, cache, fence);
        if (!run || !detail::transition::valid_command_history_append(*run, {}, result))
            throw std::invalid_argument("Stored PostgreSQL JavaScript command history is corrupt");
    }
    return result;
}

// The stored state as the transition validator reads it, inside the caller's transaction,
// which already holds the advisory lock of the owner scope. A read the validator marks
// Lock::Update is a FOR UPDATE read.
ProgramChildRelationHead parse_relation_head(std::string_view owner_scope, std::string_view parent_run_id,
                                             std::string_view bytes) {
    auto head = ProgramChildRelationHead::parse(bytes);
    if (head.data().owner_scope != owner_scope || head.data().parent_run_id != parent_run_id)
        throw std::invalid_argument("Stored PostgreSQL Program child relation head binding is corrupt");
    return head;
}

std::optional<ProgramChildRelationHead> load_relation_head_record(PGconn*          connection,
                                                                   std::string_view owner_scope,
                                                                   std::string_view parent_run_id,
                                                                   bool             lock = false) {
    auto result = exec_params(
        connection,
        std::string("SELECT head_bytes FROM neograph_program_child_relation_heads_v1 "
                    "WHERE owner_scope = $1 AND parent_run_id = $2") +
            (lock ? " FOR UPDATE" : ""),
        {std::string(owner_scope), std::string(parent_run_id)});
    if (PQntuples(result.get()) == 0) return std::nullopt;
    if (PQntuples(result.get()) != 1 || PQnfields(result.get()) != 1)
        throw std::invalid_argument("Stored PostgreSQL Program child relation head shape is invalid");
    return parse_relation_head(owner_scope, parent_run_id, row_text(result, 0, 0));
}

ProgramChildRelation parse_relation_row(std::string_view owner_scope, std::string_view parent_run_id,
                                        std::string_view bytes) {
    auto row = ProgramChildRelation::parse(bytes);
    if (row.owner_scope() != owner_scope || row.parent_run_id() != parent_run_id)
        throw std::invalid_argument("Stored PostgreSQL Program child relation binding is corrupt");
    return row;
}

std::optional<ProgramChildRelation> load_relation_row_record(PGconn*          connection,
                                                             std::string_view owner_scope,
                                                             std::string_view parent_run_id,
                                                             std::string_view child_run_id,
                                                             bool             lock = false) {
    auto result = exec_params(
        connection,
        std::string("SELECT row_bytes FROM neograph_program_child_relations_v1 "
                    "WHERE owner_scope = $1 AND parent_run_id = $2 AND child_run_id = $3") +
            (lock ? " FOR UPDATE" : ""),
        {std::string(owner_scope), std::string(parent_run_id), std::string(child_run_id)});
    if (PQntuples(result.get()) == 0) return std::nullopt;
    if (PQntuples(result.get()) != 1 || PQnfields(result.get()) != 1)
        throw std::invalid_argument("Stored PostgreSQL Program child relation shape is invalid");
    auto row = parse_relation_row(owner_scope, parent_run_id, row_text(result, 0, 0));
    if (row.child_run_id() != child_run_id)
        throw std::invalid_argument("Stored PostgreSQL Program child relation binding is corrupt");
    return row;
}

std::vector<ProgramChildRelation> load_relation_rows(PGconn*          connection,
                                                     std::string_view owner_scope,
                                                     std::string_view parent_run_id,
                                                     bool             open_only) {
    auto result = exec_params(
        connection,
        open_only ? "SELECT row_bytes FROM neograph_program_child_relations_v1 "
                    "WHERE owner_scope = $1 AND parent_run_id = $2 AND open ORDER BY ordinal"
                  : "SELECT row_bytes FROM neograph_program_child_relations_v1 "
                    "WHERE owner_scope = $1 AND parent_run_id = $2 ORDER BY ordinal",
        {std::string(owner_scope), std::string(parent_run_id)});
    std::vector<ProgramChildRelation> rows;
    const int count = PQntuples(result.get());
    rows.reserve(static_cast<std::size_t>(count));
    for (int row = 0; row < count; ++row)
        rows.push_back(parse_relation_row(owner_scope, parent_run_id, row_text(result, row, 0)));
    return rows;
}

class PostgresReads : public detail::transition::TransitionReads {
public:
    PostgresReads(PGconn* connection, std::string_view owner_scope, detail::RunRecordCache* cache,
                  detail::GenerationCache* generations = nullptr, CacheEpochFence fence = {})
        : connection_(connection),
          owner_scope_(owner_scope),
          cache_(cache),
          generations_(generations),
          fence_(fence) {}
    virtual ~PostgresReads() = default;

    /// The transaction has read (and locked) the head of `run_id`; `run` is its record, or null when the run has
    /// no head. A read of that run's head inside the same transaction answers from it.
    void know_head(std::string_view run_id, const ProgramRunRecord* run) {
        known_run_id_ = std::string(run_id);
        known_run_    = run;
        has_known_    = true;
    }

    std::optional<GraphMigrationCapsule> graph_migration_capsule(
        std::string_view run_id, std::string_view lineage_head_id) override {
        return load_graph_migration_capsule_record(connection_, owner_scope_, run_id,
                                                   lineage_head_id);
    }
    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
        auto result = exec_params(
            connection_,
            "SELECT 1 FROM neograph_program_transition_effect_log_v2 "
            "WHERE owner_scope = $1 AND run_id = $2 AND effect_id = $3 LIMIT 1",
            {std::string(owner_scope_), std::string(run_id), std::string(effect_id)});
        return PQntuples(result.get()) != 0;
    }
    Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(
        std::string_view run_id) override {
        return Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(
            load_all_javascript_commands(connection_, owner_scope_, run_id, cache_, fence_));
    }
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(
        std::string_view run_id) override {
        return load_latest_javascript_command(connection_, owner_scope_, run_id);
    }
    std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock lock) override {
        const auto& head = stored_head(run_id, lock != Lock::None);
        if (!head) return std::nullopt;
        return head->run_record;
    }
    std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id,
                                                  Lock             lock) override {
        // The head the run's lineage lookup already read, locked, in this transaction.
        if (lineage_memo_ && lineage_memo_->id == lineage_id) return lineage_memo_->head;
        if (lock != Lock::None) locking_read_issued();
        return load_current_lineage_head(connection_, owner_scope_, lineage_id,
                                         lock != Lock::None);
    }
    std::optional<ProgramRunGeneration> generation(std::string_view lineage_id,
                                                   std::uint64_t    ordinal) override {
        return load_generation_record(connection_, owner_scope_, lineage_id, ordinal, generations_, fence_);
    }
    std::optional<std::string> run_lineage_id(std::string_view run_id) override {
        // The lineage id and its head come from one statement, the head locked: the validator reads
        // the head of the lineage a run is recorded in right after it learns the id.
        locking_read_issued();
        auto read = load_run_lineage_and_head(connection_, owner_scope_, run_id, true);
        lineage_memo_.reset();
        if (read.id) lineage_memo_ = LineageMemo{*read.id, std::move(read.head)};
        return read.id;
    }
    Borrowed<std::vector<ProgramContextPublication>> context_history(
        std::string_view run_id) override {
        if (has_known_ && known_run_id_ == run_id) {
            if (!known_run_) return Borrowed<std::vector<ProgramContextPublication>>(
                std::vector<ProgramContextPublication>{});
            return Borrowed<std::vector<ProgramContextPublication>>(
                load_context_publication_log(connection_, owner_scope_, run_id, *known_run_));
        }
        return Borrowed<std::vector<ProgramContextPublication>>(
            load_context_publication_history(connection_, owner_scope_, run_id, cache_, fence_));
    }
    LatestContextPublication latest_context_publication(
        std::string_view run_id) override {
        if (has_known_ && known_run_id_ == run_id) {
            if (!known_run_) return {true, std::nullopt};
            return load_latest_context_publication_log(connection_, owner_scope_, run_id, *known_run_);
        }
        const auto run = load_head_run_record(connection_, owner_scope_, run_id, cache_, fence_);
        if (!run) return {true, std::nullopt};
        return load_latest_context_publication_log(connection_, owner_scope_, run_id, *run);
    }
    bool context_history_is_intact(const std::vector<ProgramContextPublication>& history) override {
        return detail::transition::context_chain_is_intact(history);
    }
    Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(
        std::string_view run_id) override {
        return Borrowed<std::vector<ProgramChildSynthesisRecord>>(
            load_synthesis_heads(connection_, owner_scope_, run_id));
    }
    Borrowed<std::vector<HookOutboxEntry>> hook_heads(std::string_view       run_id,
                                                      const ProgramRunRecord& run) override {
        return Borrowed<std::vector<HookOutboxEntry>>(
            load_hook_outbox_heads(connection_, owner_scope_, run_id, run));
    }
    std::optional<HookOutboxEntry> hook_head_for_invocation(
        std::string_view run_id, std::string_view invocation_id,
        const ProgramRunRecord& run) override {
        return load_hook_outbox_head_for_invocation(connection_, owner_scope_, run_id, invocation_id, run);
    }
    std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock lock) override {
        const auto& head = stored_head(run_id, lock != Lock::None);
        if (!head) return std::nullopt;
        return head->journal_record;
    }
    std::optional<ProgramChildRelationHead> relation_head(std::string_view parent_run_id,
                                                          Lock             lock) override {
        // Nothing is written while the transaction validates, and a locked row stays as it was read.
        const bool update = lock != Lock::None;
        if (const auto found = relation_heads_.find(parent_run_id);
            found != relation_heads_.end() && (found->second.locked || !update))
            return found->second.head;
        if (update) locking_read_issued();
        auto head = load_relation_head_record(connection_, owner_scope_, parent_run_id, update);
        relation_heads_.insert_or_assign(std::string(parent_run_id), RelationHeadMemo{update, head});
        return head;
    }
    std::optional<ProgramChildRelation> relation_row(std::string_view parent_run_id,
                                                      std::string_view child_run_id,
                                                      Lock             lock) override {
        if (lock != Lock::None) locking_read_issued();
        return load_relation_row_record(connection_, owner_scope_, parent_run_id, child_run_id,
                                        lock != Lock::None);
    }

protected:
    /// A statement that takes a row lock is about to be sent for a row no earlier read of this transaction locked.
    virtual void locking_read_issued() {}

    struct LineageMemo {
        std::string                      id;
        std::optional<ProgramRunLineage> head;
    };
    // What the transaction has read of a run's head, or of a parent's relation head, and whether it holds the row's
    // lock: the validator reads the same row for several of its checks.
    struct HeadMemo {
        bool                      locked = false;
        std::optional<StoredHead> head;
    };
    struct RelationHeadMemo {
        bool                                    locked = false;
        std::optional<ProgramChildRelationHead> head;
    };
    const std::optional<StoredHead>& stored_head(std::string_view run_id, bool lock) {
        auto found = heads_.find(run_id);
        if (found != heads_.end() && (found->second.locked || !lock)) return found->second.head;
        if (lock) locking_read_issued();
        auto head = load_head(connection_, owner_scope_, run_id, lock, cache_, fence_);
        if (found == heads_.end())
            found = heads_.emplace(std::string(run_id), HeadMemo{lock, std::move(head)}).first;
        else
            found->second = HeadMemo{lock, std::move(head)};
        return found->second.head;
    }

    PGconn*                  connection_;
    std::string_view         owner_scope_;
    detail::RunRecordCache*  cache_;
    detail::GenerationCache* generations_;
    CacheEpochFence          fence_;
    std::optional<LineageMemo> lineage_memo_;
    std::map<std::string, HeadMemo, std::less<>>         heads_;
    std::map<std::string, RelationHeadMemo, std::less<>> relation_heads_;
    std::string             known_run_id_;
    const ProgramRunRecord* known_run_ = nullptr;
    bool                    has_known_ = false;
};

// ---------------------------------------------------------------------------------------------------------------
// Ordered read groups. A publication names, from the typed fields of its request, the rows it will lock
// (publication_plan.h). They are read in at most four statements, always in this order, each statement locking its
// rows in the order of its ORDER BY (byte order, whatever the database collation): lineage heads, run heads with
// their execution lease and lineage association, relation heads, relation rows. What a group returns seeds the memos
// of BatchedPostgresReads; a row a group did not return is absent, a row no group named is read when the validator
// asks, inside the same transaction, as it always was.
// ---------------------------------------------------------------------------------------------------------------

// A list of ids travels as one JSON text parameter, built by the JSON writer: an id may hold any character.
std::string json_text_array(const std::vector<std::string>& values) {
    auto array = json::array();
    for (const auto& value : values) array.push_back(value);
    return array.dump();
}

enum class ReadGroup : std::uint8_t { LineageHeads, RunHeads, RelationHeads, RelationRows };

struct ReadGroupStatement {
    ReadGroup    group;
    SqlStatement statement;
    /// The run group also returns the latest stored command of the publication's own run.
    bool with_latest_command = false;
};

// `latest_command_of` names the run whose latest command the run group returns too, or is empty: a publication that
// appends commands asks for it.
std::vector<ReadGroupStatement> read_group_statements(std::string_view owner_scope,
                                                      const detail::transition::PublicationLockPlan& plan,
                                                      std::string_view latest_command_of) {
    std::vector<ReadGroupStatement> groups;
    if (!plan.lineage_ids.empty())
        groups.push_back({ReadGroup::LineageHeads,
                          {"SELECT lineage_id, head_bytes FROM neograph_program_run_lineage_heads_v1 "
                           "WHERE owner_scope = $1 AND lineage_id = ANY(ARRAY(SELECT "
                           "jsonb_array_elements_text($2::jsonb))) "
                           "ORDER BY lineage_id COLLATE \"C\" FOR UPDATE",
                           {std::string(owner_scope), json_text_array(plan.lineage_ids)}}});
    if (!plan.run_ids.empty()) {
        const bool with_command = !latest_command_of.empty();
        SqlStatement statement{
            std::string("SELECT h.run_id, h.run_record_bytes, h.journal_record_bytes, h.migration_plan_bytes, "
                        "h.last_publication_bytes, l.lease_id, l.lease_bytes, r.lineage_id") +
                (with_command ? ", c.sequence, c.coordinate_id, c.canonical_bytes " : " ") +
                "FROM neograph_program_transition_run_heads_v2 h "
                "LEFT JOIN neograph_program_execution_leases_v1 l "
                "ON l.owner_scope = h.owner_scope AND l.run_id = h.run_id "
                "LEFT JOIN neograph_program_run_lineage_runs_v1 r "
                "ON r.owner_scope = h.owner_scope AND r.run_id = h.run_id " +
                (with_command ? "LEFT JOIN LATERAL (SELECT sequence, coordinate_id, canonical_bytes "
                                "FROM neograph_program_transition_javascript_command_log_v2 "
                                "WHERE owner_scope = h.owner_scope AND run_id = h.run_id AND run_id = $3 "
                                "ORDER BY sequence DESC LIMIT 1) c ON TRUE "
                              : "") +
                "WHERE h.owner_scope = $1 AND h.run_id = ANY(ARRAY(SELECT jsonb_array_elements_text($2::jsonb))) "
                "ORDER BY h.run_id COLLATE \"C\" FOR UPDATE OF h",
            {std::string(owner_scope), json_text_array(plan.run_ids)}, {}, {}};
        if (with_command) statement.params.emplace_back(std::string(latest_command_of));
        groups.push_back({ReadGroup::RunHeads, std::move(statement), with_command});
    }
    if (!plan.relation_parent_ids.empty())
        groups.push_back({ReadGroup::RelationHeads,
                          {"SELECT parent_run_id, head_bytes FROM neograph_program_child_relation_heads_v1 "
                           "WHERE owner_scope = $1 AND parent_run_id = ANY(ARRAY(SELECT "
                           "jsonb_array_elements_text($2::jsonb))) "
                           "ORDER BY parent_run_id COLLATE \"C\" FOR UPDATE",
                           {std::string(owner_scope), json_text_array(plan.relation_parent_ids)}}});
    if (!plan.relation_rows.empty()) {
        auto rows = json::array();
        for (const auto& [parent, child] : plan.relation_rows) rows.push_back(json{{"p", parent}, {"c", child}});
        groups.push_back({ReadGroup::RelationRows,
                          {"SELECT parent_run_id, child_run_id, row_bytes "
                           "FROM neograph_program_child_relations_v1 "
                           "WHERE owner_scope = $1 AND (parent_run_id, child_run_id) IN "
                           "(SELECT e->>'p', e->>'c' FROM jsonb_array_elements($2::jsonb) e) "
                           "ORDER BY parent_run_id COLLATE \"C\", child_run_id COLLATE \"C\" FOR UPDATE",
                           {std::string(owner_scope), rows.dump()}}});
    }
    return groups;
}

// The reads of one transaction, seeded from the groups. Anything not seeded is read by PostgresReads, and a read
// that takes a lock is counted: the plan did not cover that row.
class BatchedPostgresReads final : public PostgresReads {
public:
    BatchedPostgresReads(PGconn* connection, std::string_view owner_scope, detail::RunRecordCache* cache,
                         detail::GenerationCache* generations, std::atomic<std::uint64_t>* late_locks,
                         CacheEpochFence fence = {})
        : PostgresReads(connection, owner_scope, cache, generations, fence), late_locks_(late_locks) {}

    // The rows a group returned are parsed when the validator asks for them, as the sequential path reads them: a
    // stored row the validator never reads, or reads after it has decided, is not parsed. The publication's own run is
    // parsed at once, as every path parses the head it compares against.

    /// A lineage head (locked) as stored, or none.
    void seed_lineage_head(std::string lineage_id, std::optional<std::string> head_bytes) {
        lineage_heads_.insert_or_assign(std::move(lineage_id), std::move(head_bytes));
    }
    /// The columns of a stored run head.
    struct RunColumns {
        std::string                run_record;
        std::string                journal_record;
        std::optional<std::string> migration_plan;
        std::string                last_publication;
    };
    /// A run's head (locked) and the lineage it is recorded in. A run with no head has neither.
    void seed_run(std::string run_id, std::optional<RunColumns> columns, std::optional<std::string> lineage_id,
                  std::optional<ProgramExecutionLease> own_lease, bool own) {
        run_lineages_.insert_or_assign(run_id, std::move(lineage_id));
        if (own) {
            leases_.insert_or_assign(run_id, std::move(own_lease));
            heads_.insert_or_assign(run_id, HeadMemo{true, columns ? std::optional<StoredHead>(parse_head(run_id, *columns))
                                                                   : std::nullopt});
        } else if (columns) {
            run_columns_.insert_or_assign(std::move(run_id), std::move(*columns));
        } else {
            heads_.insert_or_assign(std::move(run_id), HeadMemo{true, std::nullopt});
        }
    }
    /// The columns of the latest stored command of `run_id` (sequence, coordinate id, bytes), or none when it has none.
    struct CommandColumns {
        std::string sequence;
        std::string coordinate_id;
        std::string bytes;
    };
    void seed_latest_command(std::string run_id, std::optional<CommandColumns> columns) {
        latest_command_run_ = std::move(run_id);
        latest_command_     = std::move(columns);
    }
    void seed_relation_head(std::string parent_run_id, std::optional<std::string> head_bytes) {
        relation_head_bytes_.insert_or_assign(std::move(parent_run_id), std::move(head_bytes));
    }
    void seed_relation_row(std::string parent_run_id, std::string child_run_id, std::optional<std::string> row_bytes) {
        relation_row_bytes_.insert_or_assign(std::make_pair(std::move(parent_run_id), std::move(child_run_id)),
                                             std::move(row_bytes));
    }

    /// The head and lease the run group read for `run_id`, which the caller named in the plan.
    const std::optional<StoredHead>& head_of(std::string_view run_id) const { return heads_.at(std::string(run_id)).head; }
    const std::optional<ProgramExecutionLease>& lease_of(std::string_view run_id) const {
        return leases_.at(std::string(run_id));
    }

    std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock lock) override {
        if (const auto found = lineage_heads_.find(lineage_id); found != lineage_heads_.end()) {
            if (!found->second) return std::nullopt;
            return parse_lineage_head(*found->second, owner_scope_, lineage_id);
        }
        return PostgresReads::lineage_head(lineage_id, lock);
    }
    std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock lock) override {
        materialize_run(run_id);
        return PostgresReads::run_record(run_id, lock);
    }
    std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock lock) override {
        materialize_run(run_id);
        return PostgresReads::journal_record(run_id, lock);
    }
    std::optional<ProgramChildRelationHead> relation_head(std::string_view parent_run_id, Lock lock) override {
        if (const auto found = relation_head_bytes_.find(parent_run_id); found != relation_head_bytes_.end()) {
            std::optional<ProgramChildRelationHead> head;
            if (found->second) head = parse_relation_head(owner_scope_, parent_run_id, *found->second);
            relation_heads_.insert_or_assign(std::string(parent_run_id), RelationHeadMemo{true, std::move(head)});
            relation_head_bytes_.erase(found);
        }
        return PostgresReads::relation_head(parent_run_id, lock);
    }
    std::optional<std::string> run_lineage_id(std::string_view run_id) override {
        if (const auto found = run_lineages_.find(run_id); found != run_lineages_.end()) return found->second;
        return PostgresReads::run_lineage_id(run_id);
    }
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view run_id) override {
        if (latest_command_run_ && *latest_command_run_ == run_id) {
            if (!latest_command_) return std::nullopt;
            return parse_command_row(latest_command_->sequence, latest_command_->coordinate_id,
                                     latest_command_->bytes);
        }
        return PostgresReads::latest_command(run_id);
    }
    std::optional<ProgramChildRelation> relation_row(std::string_view parent_run_id, std::string_view child_run_id,
                                                     Lock lock) override {
        if (const auto found =
                relation_row_bytes_.find(std::make_pair(std::string(parent_run_id), std::string(child_run_id)));
            found != relation_row_bytes_.end()) {
            if (!found->second) return std::nullopt;
            auto row = parse_relation_row(owner_scope_, parent_run_id, *found->second);
            if (row.child_run_id() != child_run_id)
                throw std::invalid_argument("Stored PostgreSQL Program child relation binding is corrupt");
            return row;
        }
        return PostgresReads::relation_row(parent_run_id, child_run_id, lock);
    }

protected:
    void locking_read_issued() override { late_locks_->fetch_add(1, std::memory_order_relaxed); }

private:
    StoredHead parse_head(std::string_view run_id, const RunColumns& columns) const {
        return StoredHead{parse_run_record(cache_, owner_scope_, run_id, columns.run_record, fence_),
                          ProgramJournalRecord::parse(columns.journal_record),
                          columns.migration_plan ? std::optional<MigrationPlan>(MigrationPlan::parse(*columns.migration_plan))
                                                 : std::nullopt,
                          columns.last_publication};
    }
    // A head of a run other than the publication's own is parsed the first time the validator reads it.
    void materialize_run(std::string_view run_id) {
        const auto found = run_columns_.find(run_id);
        if (found == run_columns_.end()) return;
        auto head = parse_head(run_id, found->second);
        heads_.insert_or_assign(std::string(run_id), HeadMemo{true, std::move(head)});
        run_columns_.erase(found);
    }

    std::map<std::string, RunColumns, std::less<>>                                  run_columns_;
    std::map<std::string, std::optional<std::string>, std::less<>>                  relation_head_bytes_;
    std::map<std::pair<std::string, std::string>, std::optional<std::string>>       relation_row_bytes_;
    std::atomic<std::uint64_t>*                                                     late_locks_;
    std::optional<std::string>                                                      latest_command_run_;
    std::optional<CommandColumns>                                                   latest_command_;
    std::map<std::string, std::optional<std::string>, std::less<>>                  lineage_heads_;
    std::map<std::string, std::optional<std::string>, std::less<>>                  run_lineages_;
    std::map<std::string, std::optional<ProgramExecutionLease>, std::less<>>        leases_;
};

void check_group_shape(const PgResult& result, int columns, std::string_view what) {
    if (PQnfields(result.get()) != columns)
        throw std::invalid_argument("Stored PostgreSQL Program " + std::string(what) + " group shape is invalid");
}

// Seeds `reads` from the results of the statements of read_group_statements, in the same order. A named row that a
// group did not return is absent. Only the shape of a group is checked here; the content of a row is parsed when the
// validator reads it (BatchedPostgresReads), except the publication's own run head.
void seed_read_groups(std::string_view owner_scope, std::string_view own_run_id,
                      const detail::transition::PublicationLockPlan& plan,
                      const std::vector<ReadGroupStatement>& groups, const std::vector<PgResult>& results,
                      detail::RunRecordCache* cache, BatchedPostgresReads& reads, CacheEpochFence fence = {}) {
    for (std::size_t index = 0; index < groups.size(); ++index) {
        const auto& result = results[index];
        const int   count  = PQntuples(result.get());
        switch (groups[index].group) {
        case ReadGroup::LineageHeads: {
            check_group_shape(result, 2, "lineage head");
            std::map<std::string, int, std::less<>> at_row;
            for (int row = 0; row < count; ++row) at_row.emplace(row_text(result, row, 0), row);
            if (at_row.size() != static_cast<std::size_t>(count) || at_row.size() > plan.lineage_ids.size())
                throw std::invalid_argument("Stored PostgreSQL Program lineage head group is invalid");
            for (const auto& id : plan.lineage_ids) {
                const auto at = at_row.find(id);
                reads.seed_lineage_head(id, at == at_row.end() ? std::nullopt
                                                               : std::optional<std::string>(row_text(result, at->second, 1)));
            }
            break;
        }
        case ReadGroup::RunHeads: {
            check_group_shape(result, groups[index].with_latest_command ? 11 : 8, "run head");
            std::map<std::string, int, std::less<>> at_row;
            for (int row = 0; row < count; ++row) at_row.emplace(row_text(result, row, 0), row);
            if (at_row.size() != static_cast<std::size_t>(count) || at_row.size() > plan.run_ids.size())
                throw std::invalid_argument("Stored PostgreSQL Program run head group is invalid");
            for (const auto& run_id : plan.run_ids) {
                const auto at = at_row.find(run_id);
                if (at == at_row.end()) {
                    fence.erase_run_record(cache, owner_scope, run_id);
                    reads.seed_run(run_id, std::nullopt, std::nullopt, std::nullopt, run_id == own_run_id);
                    continue;
                }
                const int row = at->second;
                BatchedPostgresReads::RunColumns columns{row_text(result, row, 1), row_text(result, row, 2),
                                                         row_optional_text(result, row, 3), row_text(result, row, 4)};
                std::optional<ProgramExecutionLease> lease;
                if (run_id == own_run_id && !PQgetisnull(result.get(), row, 5))
                    lease = parse_execution_lease(owner_scope, run_id, row_text(result, row, 5),
                                                  row_text(result, row, 6));
                reads.seed_run(run_id, std::move(columns), row_optional_text(result, row, 7), std::move(lease),
                               run_id == own_run_id);
            }
            if (groups[index].with_latest_command) {
                // The latest command of the named run: none when the run has no head or no command.
                std::optional<BatchedPostgresReads::CommandColumns> columns;
                const auto at = at_row.find(groups[index].statement.params.back().value());
                if (at != at_row.end() && !PQgetisnull(result.get(), at->second, 8))
                    columns = BatchedPostgresReads::CommandColumns{row_text(result, at->second, 8),
                                                                  row_text(result, at->second, 9),
                                                                  row_text(result, at->second, 10)};
                reads.seed_latest_command(groups[index].statement.params.back().value(), std::move(columns));
            }
            break;
        }
        case ReadGroup::RelationHeads: {
            check_group_shape(result, 2, "relation head");
            std::map<std::string, int, std::less<>> at_row;
            for (int row = 0; row < count; ++row) at_row.emplace(row_text(result, row, 0), row);
            if (at_row.size() != static_cast<std::size_t>(count) || at_row.size() > plan.relation_parent_ids.size())
                throw std::invalid_argument("Stored PostgreSQL Program relation head group is invalid");
            for (const auto& parent : plan.relation_parent_ids) {
                const auto at = at_row.find(parent);
                reads.seed_relation_head(parent, at == at_row.end()
                                                     ? std::nullopt
                                                     : std::optional<std::string>(row_text(result, at->second, 1)));
            }
            break;
        }
        case ReadGroup::RelationRows: {
            check_group_shape(result, 3, "relation row");
            std::map<std::pair<std::string, std::string>, int> at_row;
            for (int row = 0; row < count; ++row)
                at_row.emplace(std::make_pair(row_text(result, row, 0), row_text(result, row, 1)), row);
            if (at_row.size() != static_cast<std::size_t>(count) || at_row.size() > plan.relation_rows.size())
                throw std::invalid_argument("Stored PostgreSQL Program relation row group is invalid");
            for (const auto& key : plan.relation_rows) {
                const auto at = at_row.find(key);
                reads.seed_relation_row(key.first, key.second,
                                        at == at_row.end() ? std::nullopt
                                                           : std::optional<std::string>(row_text(result, at->second, 2)));
            }
            break;
        }
        }
    }
}

// ---- The statements of a publication's write phase. Each part is one statement here (the batched path may merge them);
// the wrappers below run one statement for the callers that write outside a publication.

SqlStatement insert_lineage_head_statement(const ProgramRunLineage& lineage) {
    return {"INSERT INTO neograph_program_run_lineage_heads_v1"
            "(owner_scope, lineage_id, head_bytes) VALUES($1, $2, $3)",
            {lineage.owner_scope(), lineage.lineage_id(),
             std::string(detail::RunLineageAccess::canonical_bytes(lineage))}, {}, {}};
}

SqlStatement update_lineage_head_statement(const ProgramRunLineage& lineage) {
    return {cas_guarded("UPDATE neograph_program_run_lineage_heads_v1 SET head_bytes = $1 "
                        "WHERE owner_scope = $2 AND lineage_id = $3"),
            {std::string(detail::RunLineageAccess::canonical_bytes(lineage)),
             lineage.owner_scope(), lineage.lineage_id()},
            "PostgreSQL Program lineage head update lost its CAS target", {}};
}

SqlStatement insert_generation_statement(const ProgramRunGeneration& generation) {
    return {"INSERT INTO neograph_program_run_generations_v1"
            "(owner_scope, lineage_id, generation, generation_id, canonical_bytes) "
            "VALUES($1, $2, $3, $4, $5)",
            {generation.owner_scope(), generation.lineage_id(), std::to_string(generation.generation()),
             generation.id(), std::string(detail::RunGenerationAccess::canonical_bytes(generation))},
            {}, {}};
}

SqlStatement insert_generation_initial_publication_statement(const ProgramRunGeneration& generation,
                                                             std::string_view            publication_bytes) {
    return {"INSERT INTO neograph_program_run_generation_publications_v1"
            "(owner_scope, lineage_id, generation, generation_id, canonical_bytes) "
            "VALUES($1, $2, $3, $4, $5)",
            {generation.owner_scope(), generation.lineage_id(), std::to_string(generation.generation()),
             generation.id(), std::string(publication_bytes)},
            {}, {}};
}

SqlStatement insert_lineage_history_statement(const ProgramRunLineage& lineage) {
    return {"INSERT INTO neograph_program_run_lineage_history_v1"
            "(owner_scope, lineage_id, head_id, canonical_bytes) VALUES($1, $2, $3, $4)",
            {lineage.owner_scope(), lineage.lineage_id(), lineage.id(),
             std::string(detail::RunLineageAccess::canonical_bytes(lineage))}, {}, {}};
}

SqlStatement insert_run_lineage_statement(std::string_view owner_scope, std::string_view run_id,
                                          std::string_view lineage_id) {
    return {"INSERT INTO neograph_program_run_lineage_runs_v1"
            "(owner_scope, run_id, lineage_id) VALUES($1, $2, $3)",
            {std::string(owner_scope), std::string(run_id), std::string(lineage_id)}, {}, {}};
}

SqlStatement insert_graph_migration_capsule_statement(const GraphMigrationCapsule& capsule) {
    return {"INSERT INTO neograph_program_graph_migration_capsules_v1"
            "(owner_scope, source_run_id, source_lineage_head_id, capsule_id, capsule_bytes) "
            "VALUES($1, $2, $3, $4, $5)",
            {capsule.owner_scope(), capsule.source_run_id(), capsule.source_lineage_head_id(), capsule.id(),
             std::string(detail::GraphMigrationAccess::canonical_bytes(capsule))},
            {}, {}};
}

SqlStatement insert_execution_lease_statement(const ProgramExecutionLease& lease) {
    return {"INSERT INTO neograph_program_execution_leases_v1"
            "(owner_scope, run_id, lease_id, lease_bytes) VALUES($1, $2, $3, $4) "
            "ON CONFLICT(owner_scope, run_id) DO UPDATE SET "
            "lease_id = EXCLUDED.lease_id, lease_bytes = EXCLUDED.lease_bytes",
            {lease.owner_scope(), lease.run_id(), lease.id(), lease.serialize_canonical()}, {}, {}};
}

SqlStatement delete_execution_lease_statement(const ProgramExecutionLease& lease) {
    return {cas_guarded("DELETE FROM neograph_program_execution_leases_v1 "
                        "WHERE owner_scope = $1 AND run_id = $2 AND lease_id = $3"),
            {lease.owner_scope(), lease.run_id(), lease.id()},
            "PostgreSQL Program execution lease delete lost its CAS target", {}};
}

SqlStatement insert_head_statement(std::string_view owner_scope, std::string_view run_id,
                                   const std::string& run_bytes, const ProgramJournalRecord& journal_record,
                                   const std::optional<MigrationPlan>& migration_plan,
                                   std::string_view last_publication_bytes) {
    return {"INSERT INTO neograph_program_transition_run_heads_v2"
            "(owner_scope, run_id, run_record_bytes, journal_record_bytes, migration_plan_bytes, "
            "last_publication_bytes) VALUES($1, $2, $3, $4, $5, $6)",
            {std::string(owner_scope), std::string(run_id), run_bytes, journal_record.serialize_canonical(),
             migration_plan ? std::optional<std::string>(migration_plan->serialize_canonical()) : std::nullopt,
             std::string(last_publication_bytes)},
            {}, {}};
}

SqlStatement update_head_statement(std::string_view owner_scope, std::string_view run_id,
                                   const std::string& run_bytes, const ProgramJournalRecord& journal_record,
                                   const std::optional<MigrationPlan>& migration_plan,
                                   std::string_view last_publication_bytes) {
    return {cas_guarded("UPDATE neograph_program_transition_run_heads_v2 SET run_record_bytes = $1, "
                        "journal_record_bytes = $2, migration_plan_bytes = $3, last_publication_bytes = $4 "
                        "WHERE owner_scope = $5 AND run_id = $6"),
            {run_bytes, journal_record.serialize_canonical(),
             migration_plan ? std::optional<std::string>(migration_plan->serialize_canonical()) : std::nullopt,
             std::string(last_publication_bytes), std::string(owner_scope), std::string(run_id)},
            "PostgreSQL Program transition head update lost its CAS target", {}};
}

void append_event_statements(std::vector<SqlStatement>& out, std::string_view owner_scope, std::string_view run_id,
                             const std::vector<ProgramEvent>& events) {
    for (const auto& event : events)
        out.push_back({"INSERT INTO neograph_program_transition_event_log_v2"
                       "(owner_scope, run_id, sequence, canonical_bytes) VALUES($1, $2, $3, $4)",
                       {std::string(owner_scope), std::string(run_id), std::to_string(event.sequence),
                        event.serialize_canonical()},
                       {}, {}});
}

void append_effect_statements(std::vector<SqlStatement>& out, std::string_view owner_scope, std::string_view run_id,
                              const std::vector<ProgramEffectOutboxEntry>& effects) {
    for (const auto& effect : effects)
        out.push_back({"INSERT INTO neograph_program_transition_effect_log_v2"
                       "(owner_scope, run_id, sequence, effect_id, canonical_bytes) "
                       "VALUES($1, $2, $3, $4, $5)",
                       {std::string(owner_scope), std::string(run_id), std::to_string(effect.sequence()),
                        effect.effect().effect_id(),
                        std::string(detail::ProgramEffectOutboxEntryAccess::canonical_bytes(effect))},
                       {}, {}});
}

void append_javascript_command_statements(std::vector<SqlStatement>& out, std::string_view owner_scope,
                                          std::string_view run_id,
                                          const std::vector<ProgramJavaScriptCommandJournalEntry>& commands) {
    for (const auto& command : commands)
        out.push_back({"INSERT INTO neograph_program_transition_javascript_command_log_v2"
                       "(owner_scope, run_id, sequence, coordinate_id, canonical_bytes) "
                       "VALUES($1, $2, $3, $4, $5)",
                       {std::string(owner_scope), std::string(run_id), std::to_string(command.sequence()),
                        command.coordinate_id(),
                        std::string(detail::CommandJournalEntryAccess::canonical_bytes(command))},
                       {}, {}});
}

void append_context_statement(std::vector<SqlStatement>& out, std::string_view owner_scope, std::string_view run_id,
                              const std::optional<ProgramContextPublication>& context) {
    if (!context) return;
    out.push_back({"INSERT INTO neograph_program_transition_context_log_v1"
                   "(owner_scope, run_id, sequence, canonical_bytes) VALUES($1, $2, $3, $4)",
                   {std::string(owner_scope), std::string(run_id), std::to_string(context->epoch.sequence()),
                    context_publication_bytes(*context)},
                   {}, {}});
}

void append_synthesis_statements(std::vector<SqlStatement>& out, std::string_view owner_scope,
                                 std::string_view run_id,
                                 const std::vector<ProgramChildSynthesisRecord>& entries) {
    for (const auto& entry : entries)
        out.push_back({"INSERT INTO "
                       "neograph_program_transition_synthesis_log_v1(owner_scope,run_id,"
                       "proposal_id,head_id,canonical_bytes) VALUES($1,$2,$3,$4,$5)",
                       {std::string(owner_scope), std::string(run_id), entry.data().proposal.id(), entry.id(),
                        std::string(detail::ProgramChildSynthesisRecordAccess::canonical_bytes(entry))},
                       {}, {}});
}

void append_hook_outbox_statements(std::vector<SqlStatement>& out, std::string_view owner_scope,
                                   std::string_view run_id, const std::vector<HookOutboxEntry>& entries) {
    for (const auto& entry : entries)
        out.push_back({"INSERT INTO neograph_program_transition_hook_outbox_log_v1"
                       "(owner_scope, run_id, invocation_id, head_id, canonical_bytes) "
                       "VALUES($1, $2, $3, $4, $5)",
                       {std::string(owner_scope), std::string(run_id), entry.data().invocation.id(), entry.id(),
                        entry.serialize_canonical()},
                       {}, {}});
}

SqlStatement write_relation_head_statement(const ProgramChildRelationHead& head) {
    return {"INSERT INTO neograph_program_child_relation_heads_v1(owner_scope, parent_run_id, head_bytes) "
            "VALUES($1, $2, $3) ON CONFLICT(owner_scope, parent_run_id) DO UPDATE SET "
            "head_bytes = EXCLUDED.head_bytes",
            {head.data().owner_scope, head.data().parent_run_id,
             std::string(detail::ChildRelationHeadAccess::canonical_bytes(head))}, {}, {}};
}

SqlStatement write_relation_row_statement(const ProgramChildRelation& row) {
    return {"INSERT INTO neograph_program_child_relations_v1"
            "(owner_scope, parent_run_id, child_run_id, ordinal, open, row_bytes) "
            "VALUES($1, $2, $3, $4, $5, $6) ON CONFLICT(owner_scope, parent_run_id, child_run_id) "
            "DO UPDATE SET open = EXCLUDED.open, row_bytes = EXCLUDED.row_bytes",
            {row.owner_scope(), row.parent_run_id(), row.child_run_id(), std::to_string(row.ordinal()),
             row.is_open() ? "true" : "false", std::string(detail::ChildRelationAccess::canonical_bytes(row))},
            {}, {}};
}

// The relation writes a plan names: the head first, which the rows reference.
void relation_write_statements(std::vector<SqlStatement>& out, const std::optional<ProgramChildRelation>& row,
                               const std::optional<ProgramChildRelationHead>& head,
                               const std::optional<ProgramChildRelationHead>& closed_head) {
    if (row && head) {
        out.push_back(write_relation_head_statement(*head));
        out.push_back(write_relation_row_statement(*row));
    }
    if (closed_head) out.push_back(write_relation_head_statement(*closed_head));
}

void exec_write(PGconn* connection, const SqlStatement& statement) { (void)exec_statement(connection, statement); }

void update_lineage_head(PGconn* connection, const ProgramRunLineage& lineage) {
    exec_write(connection, update_lineage_head_statement(lineage));
}

void insert_lineage_history(PGconn* connection, const ProgramRunLineage& lineage) {
    exec_write(connection, insert_lineage_history_statement(lineage));
}

void update_head(PGconn* connection, std::string_view owner_scope, std::string_view run_id,
                 const std::string& run_bytes, const ProgramJournalRecord& journal_record,
                 const std::optional<MigrationPlan>& migration_plan, std::string_view last_publication_bytes) {
    exec_write(connection, update_head_statement(owner_scope, run_id, run_bytes, journal_record, migration_plan,
                                                 last_publication_bytes));
}

void create_schema(PGconn* connection) {
    exec_sql(connection, std::string("CREATE TABLE IF NOT EXISTS ") + CAS_GUARD_TABLE +
                             " (ok BOOLEAN NOT NULL, CONSTRAINT " + CAS_GUARD_CONSTRAINT + " CHECK (ok))");
    exec_sql(connection, R"SQL(
CREATE TABLE IF NOT EXISTS neograph_program_transition_run_heads_v2 (
    owner_scope TEXT NOT NULL, run_id TEXT NOT NULL,
    run_record_bytes TEXT NOT NULL, journal_record_bytes TEXT NOT NULL,
    migration_plan_bytes TEXT, last_publication_bytes TEXT NOT NULL,
    PRIMARY KEY(owner_scope, run_id));
CREATE TABLE IF NOT EXISTS neograph_program_transition_event_log_v2 (
    owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, sequence BIGINT NOT NULL,
    canonical_bytes TEXT NOT NULL, PRIMARY KEY(owner_scope, run_id, sequence),
    FOREIGN KEY(owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE);
CREATE TABLE IF NOT EXISTS neograph_program_transition_effect_log_v2 (
    owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, sequence BIGINT NOT NULL,
    effect_id TEXT NOT NULL, canonical_bytes TEXT NOT NULL,
    PRIMARY KEY(owner_scope, run_id, sequence), UNIQUE(owner_scope, run_id, effect_id),
    FOREIGN KEY(owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE);
CREATE TABLE IF NOT EXISTS neograph_program_transition_javascript_command_log_v2 (
    owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, sequence BIGINT NOT NULL,
    coordinate_id TEXT NOT NULL, canonical_bytes TEXT NOT NULL,
    PRIMARY KEY(owner_scope, run_id, sequence),
    FOREIGN KEY(owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE);
CREATE TABLE IF NOT EXISTS neograph_program_transition_context_log_v1 (
    owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, sequence BIGINT NOT NULL,
    canonical_bytes TEXT NOT NULL, PRIMARY KEY(owner_scope, run_id, sequence),
    FOREIGN KEY(owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE);
CREATE TABLE IF NOT EXISTS neograph_program_transition_synthesis_log_v1 (
    sequence BIGSERIAL PRIMARY KEY, owner_scope TEXT NOT NULL, run_id TEXT NOT NULL,
    proposal_id TEXT NOT NULL, head_id TEXT NOT NULL, canonical_bytes TEXT NOT NULL,
    UNIQUE(owner_scope, run_id, head_id), FOREIGN KEY(owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id) ON DELETE CASCADE);
CREATE INDEX IF NOT EXISTS neograph_program_transition_synthesis_run_v1
    ON neograph_program_transition_synthesis_log_v1(owner_scope, run_id, sequence);
CREATE TABLE IF NOT EXISTS neograph_program_transition_hook_outbox_log_v1 (
    sequence BIGSERIAL PRIMARY KEY, owner_scope TEXT NOT NULL, run_id TEXT NOT NULL,
    invocation_id TEXT NOT NULL, head_id TEXT NOT NULL, canonical_bytes TEXT NOT NULL,
    FOREIGN KEY(owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE);
CREATE INDEX IF NOT EXISTS neograph_program_transition_hook_outbox_run_v1
    ON neograph_program_transition_hook_outbox_log_v1(owner_scope, run_id, sequence);
CREATE TABLE IF NOT EXISTS neograph_program_run_lineage_heads_v1 (
    owner_scope TEXT NOT NULL, lineage_id TEXT NOT NULL, head_bytes TEXT NOT NULL,
    PRIMARY KEY(owner_scope, lineage_id));
CREATE TABLE IF NOT EXISTS neograph_program_run_generations_v1 (
    owner_scope TEXT NOT NULL, lineage_id TEXT NOT NULL, generation BIGINT NOT NULL,
    generation_id TEXT NOT NULL, canonical_bytes TEXT NOT NULL,
    PRIMARY KEY(owner_scope, lineage_id, generation),
    UNIQUE(owner_scope, lineage_id, generation_id),
    FOREIGN KEY(owner_scope, lineage_id)
        REFERENCES neograph_program_run_lineage_heads_v1(owner_scope, lineage_id)
        ON DELETE CASCADE);
CREATE TABLE IF NOT EXISTS neograph_program_run_generation_publications_v1 (
    owner_scope TEXT NOT NULL, lineage_id TEXT NOT NULL, generation BIGINT NOT NULL,
    generation_id TEXT NOT NULL, canonical_bytes TEXT NOT NULL,
    PRIMARY KEY(owner_scope, lineage_id, generation),
    FOREIGN KEY(owner_scope, lineage_id, generation)
        REFERENCES neograph_program_run_generations_v1(owner_scope, lineage_id, generation)
        ON DELETE CASCADE);
CREATE TABLE IF NOT EXISTS neograph_program_run_lineage_history_v1 (
    owner_scope TEXT NOT NULL, lineage_id TEXT NOT NULL, head_id TEXT NOT NULL,
    canonical_bytes TEXT NOT NULL, PRIMARY KEY(owner_scope, lineage_id, head_id),
    FOREIGN KEY(owner_scope, lineage_id)
        REFERENCES neograph_program_run_lineage_heads_v1(owner_scope, lineage_id)
        ON DELETE CASCADE);
CREATE TABLE IF NOT EXISTS neograph_program_run_lineage_runs_v1 (
    owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, lineage_id TEXT NOT NULL,
    PRIMARY KEY(owner_scope, run_id),
    FOREIGN KEY(owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE,
    FOREIGN KEY(owner_scope, lineage_id)
        REFERENCES neograph_program_run_lineage_heads_v1(owner_scope, lineage_id)
        ON DELETE CASCADE);
CREATE TABLE IF NOT EXISTS neograph_program_graph_migration_capsules_v1 (
    owner_scope TEXT NOT NULL, source_run_id TEXT NOT NULL,
    source_lineage_head_id TEXT NOT NULL, capsule_id TEXT NOT NULL,
    capsule_bytes TEXT NOT NULL,
    PRIMARY KEY(owner_scope, source_run_id, source_lineage_head_id),
    FOREIGN KEY(owner_scope, source_run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE);
CREATE TABLE IF NOT EXISTS neograph_program_execution_leases_v1 (
    owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, lease_id TEXT NOT NULL,
    lease_bytes TEXT NOT NULL, PRIMARY KEY(owner_scope, run_id),
    FOREIGN KEY(owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE);
CREATE TABLE IF NOT EXISTS neograph_program_child_relation_heads_v1 (
    owner_scope TEXT NOT NULL, parent_run_id TEXT NOT NULL, head_bytes TEXT NOT NULL,
    PRIMARY KEY(owner_scope, parent_run_id));
CREATE TABLE IF NOT EXISTS neograph_program_child_relations_v1 (
    owner_scope TEXT NOT NULL, parent_run_id TEXT NOT NULL, child_run_id TEXT NOT NULL,
    ordinal BIGINT NOT NULL, open BOOLEAN NOT NULL, row_bytes TEXT NOT NULL,
    PRIMARY KEY(owner_scope, parent_run_id, child_run_id),
    UNIQUE(owner_scope, parent_run_id, ordinal),
    FOREIGN KEY(owner_scope, parent_run_id)
        REFERENCES neograph_program_child_relation_heads_v1(owner_scope, parent_run_id)
        ON DELETE CASCADE);
CREATE INDEX IF NOT EXISTS neograph_program_child_relations_open_v1
    ON neograph_program_child_relations_v1(owner_scope, parent_run_id, open, ordinal);
)SQL");
    exec_sql(connection, detail::postgres_v3::schema::kInstallLegacyV2WriteGuardSql);
}

void write_relation_head(PGconn* connection, const ProgramChildRelationHead& head) {
    exec_write(connection, write_relation_head_statement(head));
}

void write_relation_row(PGconn* connection, const ProgramChildRelation& row) {
    exec_write(connection, write_relation_row_statement(row));
}

// A database written before the children left the run record holds them inside the record. One pass at open turns
// them into relation rows (the record is not rewritten: its id binds lineage, generations and receipts), and a marker
// says the pass is done. The pass runs under an advisory lock, so stores that open at once migrate once. A parent with
// several stored generations is read from its newest record.
void open_legacy_v2_connection(PGconn* connection, SessionIdentity* session_identity,
                               bool legacy_v2_complete = false, bool install_v2_v3_stream_guard = false) {
    exec_sql(connection, detail::postgres_v3::schema::kBeginReadCommittedSql);
    Transaction transaction(connection, Transaction::BegunByBatch{}, session_identity);
    // The two-integer form of the lock, which no owner lock (one bigint) can equal: a Program owner named like the
    // migration cannot block it.
    (void)exec_params(connection, detail::postgres_v3::schema::kAcquireLegacyRelationMigrationLockSql,
                      {std::string(detail::postgres_v3::schema::kLegacyTablePrefix),
                       std::string(detail::postgres_v3::schema::kLegacyRelationMigrationLockKey)});
    if (!legacy_v2_complete || install_v2_v3_stream_guard) {
        (void)exec_params(connection, detail::postgres_v3::schema::kAcquireV2WriteGuardLockSql,
                          {std::string(detail::postgres_v3::schema::kV2WriteGuardLockKey)});
    }
    if (!legacy_v2_complete) {
        create_schema(connection);
        exec_sql(connection,
                 "CREATE TABLE IF NOT EXISTS neograph_program_child_relation_migration_v1 (done BOOLEAN NOT NULL)");
    }
    if (install_v2_v3_stream_guard) {
        exec_sql(connection, detail::postgres_v3::schema::kInstallV2V3StreamGuardSql);
    }
    {
        const auto marker = exec_params(
            connection, "SELECT COUNT(*) FROM neograph_program_child_relation_migration_v1", {});
        if (row_text(marker, 0, 0) != "0") {
            transaction.commit();
            if (session_identity) *session_identity = read_session_identity(connection);
            return;
        }
    }
    struct Found {
        std::int64_t                           updated_at_ms = 0;
        detail::transition::LegacyRelationPlan plan;
    };
    std::map<std::pair<std::string, std::string>, Found> newest;
    {
        const auto scan = exec_params(
            connection, "SELECT run_record_bytes FROM neograph_program_transition_run_heads_v2", {});
        for (int index = 0; index < PQntuples(scan.get()); ++index) {
            const auto record = ProgramRunRecord::parse(row_text(scan, index, 0));
            auto       plan   = detail::transition::plan_legacy_relations(record);
            if (!plan) continue;
            const auto key = std::make_pair(record.owner_scope(), record.logical_run_id());
            const auto at  = newest.find(key);
            if (at == newest.end() || at->second.updated_at_ms <= record.updated_at_ms())
                newest.insert_or_assign(key, Found{record.updated_at_ms(), std::move(*plan)});
        }
    }
    for (const auto& [key, found] : newest) {
        const auto present = exec_params(
            connection,
            "SELECT COUNT(*) FROM neograph_program_child_relation_heads_v1 WHERE owner_scope = $1 AND parent_run_id = $2",
            {key.first, key.second});
        if (row_text(present, 0, 0) != "0") continue;
        write_relation_head(connection, found.plan.head);
        for (const auto& row : found.plan.rows) write_relation_row(connection, row);
    }
    exec_sql(connection, "INSERT INTO neograph_program_child_relation_migration_v1(done) VALUES(TRUE)");
    transaction.commit();
    if (session_identity) *session_identity = read_session_identity(connection);
}

// The writes a relation plan names, in the transaction that validated it: the head first, which the rows reference.
void apply_relation_writes(PGconn*                                          connection,
                           const std::optional<ProgramChildRelation>&       row,
                           const std::optional<ProgramChildRelationHead>&   head,
                           const std::optional<ProgramChildRelationHead>&   closed_head) {
    std::vector<SqlStatement> statements;
    relation_write_statements(statements, row, head, closed_head);
    for (const auto& statement : statements) exec_write(connection, statement);
}

// What one publication call carries into the transaction.
struct PublishArgs {
    std::string_view                     owner_scope;
    std::string_view                     expected_journal_head;
    std::uint64_t                        expected_fence;
    const ProgramTransitionPublication&  publication;
    const std::string&                   publication_bytes;
    const ProgramGraphSafePointEvidence* safe_point_evidence;
    const GraphMigrationCapsule*         safe_point_capsule;
    const ProgramExecutionLease*         expected_lease;
    const ProgramExecutionLease*         next_lease;
};

// The writes of a validated publication, one statement per part, in the order that keeps every reference satisfied.
std::vector<SqlStatement> publication_write_statements(const PublishArgs& call, const std::string& run_id,
                                                       const std::string&                 run_record_bytes,
                                                       const std::optional<StoredHead>&   current,
                                                       const detail::transition::TransitionPlan& plan) {
    const auto&               owner_scope    = call.owner_scope;
    const auto&               publication    = call.publication;
    const auto&               migration_plan = current ? current->migration_plan : publication.migration_plan;
    std::vector<SqlStatement> out;
    out.push_back(current ? update_head_statement(owner_scope, run_id, run_record_bytes, publication.journal_record,
                                                  migration_plan, call.publication_bytes)
                          : insert_head_statement(owner_scope, run_id, run_record_bytes, publication.journal_record,
                                                  migration_plan, call.publication_bytes));
    append_event_statements(out, owner_scope, run_id, publication.events);
    append_effect_statements(out, owner_scope, run_id, publication.effects);
    append_javascript_command_statements(out, owner_scope, run_id, publication.commands);
    append_context_statement(out, owner_scope, run_id, publication.context_publication);
    append_synthesis_statements(out, owner_scope, run_id, publication.child_synthesis_records);
    append_hook_outbox_statements(out, owner_scope, run_id, publication.hook_outbox_entries);
    if (publication.run_lineage) {
        out.push_back(plan.lineage_head_exists ? update_lineage_head_statement(*publication.run_lineage)
                                               : insert_lineage_head_statement(*publication.run_lineage));
        out.push_back(insert_lineage_history_statement(*publication.run_lineage));
        if (publication.run_generation) {
            out.push_back(insert_generation_statement(*publication.run_generation));
            out.push_back(insert_generation_initial_publication_statement(*publication.run_generation,
                                                                          call.publication_bytes));
        }
        if (!plan.run_lineage_recorded)
            out.push_back(insert_run_lineage_statement(owner_scope, run_id, publication.run_lineage->lineage_id()));
    }
    if (publication.fork_source_lineage) {
        out.push_back(update_lineage_head_statement(*publication.fork_source_lineage));
        out.push_back(insert_lineage_history_statement(*publication.fork_source_lineage));
    }
    if (publication.recorded_replay_source_lineage) {
        out.push_back(update_lineage_head_statement(*publication.recorded_replay_source_lineage));
        out.push_back(insert_lineage_history_statement(*publication.recorded_replay_source_lineage));
    }
    relation_write_statements(out, plan.relation_row, plan.relation_head, plan.closed_relation_head);
    if (call.safe_point_capsule) out.push_back(insert_graph_migration_capsule_statement(*call.safe_point_capsule));
    if (call.next_lease)
        out.push_back(insert_execution_lease_statement(*call.next_lease));
    else if (call.expected_lease)
        out.push_back(delete_execution_lease_statement(*call.expected_lease));
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// One statement for the writes of the common publication shapes. The parts a publication has (typed flags) pick the
// fragments; each fragment is a data-modifying common table expression, and the server runs them all, to completion,
// as one statement. Rows of a log arrive as one JSON array parameter built by the JSON writer: the canonical bytes
// travel as a string and are inserted from it unchanged. A publication that has any part not covered here is written
// as one statement per part.
// ---------------------------------------------------------------------------------------------------------------

// The parts of a publication that one statement covers.
struct SingleWriteParts {
    bool head_exists          = false;  // UPDATE of the run head; else INSERT of a new run
    bool events               = false;
    bool effects              = false;
    bool commands             = false;
    bool lineage              = false;  // the publication's lineage head and its history row
    bool lineage_head_exists  = false;  // UPDATE of the lineage head; else INSERT
    bool generation           = false;
    bool run_lineage          = false;  // the association of the run with its lineage is inserted
    bool relation             = false;  // the relation head and row of a spawn or a completion
    bool closed_relation_head = false;
};

// The parts, or nothing when the publication has a part that is written as its own statement: a context publication,
// synthesis records, hook entries, a graph migration capsule, an execution lease write, a fork or replay source, or
// two relation writes of the same head (one statement cannot change a row twice).
std::optional<SingleWriteParts> single_write_parts(const PublishArgs& call, const std::optional<StoredHead>& current,
                                                   const detail::transition::TransitionPlan& plan) {
    const auto& publication = call.publication;
    if (publication.context_publication || !publication.child_synthesis_records.empty() ||
        !publication.hook_outbox_entries.empty() || call.safe_point_capsule || call.next_lease ||
        call.expected_lease || publication.fork_source_lineage || publication.recorded_replay_source_lineage)
        return std::nullopt;
    if (plan.relation_head && plan.closed_relation_head &&
        plan.relation_head->data().parent_run_id == plan.closed_relation_head->data().parent_run_id)
        return std::nullopt;
    SingleWriteParts parts;
    parts.head_exists          = current.has_value();
    parts.events               = !publication.events.empty();
    parts.effects              = !publication.effects.empty();
    parts.commands             = !publication.commands.empty();
    parts.lineage              = publication.run_lineage.has_value();
    parts.lineage_head_exists  = plan.lineage_head_exists;
    parts.generation           = publication.run_lineage && publication.run_generation;
    parts.run_lineage          = publication.run_lineage && !plan.run_lineage_recorded;
    parts.relation             = plan.relation_row && plan.relation_head;
    parts.closed_relation_head = plan.closed_relation_head.has_value();
    return parts;
}

// Numbers the parameters of one statement in the order they are added.
class ParameterList {
public:
    explicit ParameterList(std::vector<std::optional<std::string>>& values) : values_(values) {}
    std::string add(std::optional<std::string> value, const char* type) {
        values_.push_back(std::move(value));
        return "$" + std::to_string(values_.size()) + "::" + type;
    }

private:
    std::vector<std::optional<std::string>>& values_;
};

SqlStatement single_write_statement(const SingleWriteParts& parts, const PublishArgs& call, const std::string& run_id,
                                    const std::string&                         run_record_bytes,
                                    const std::optional<StoredHead>&           current,
                                    const detail::transition::TransitionPlan&  plan) {
    const auto&               publication    = call.publication;
    const auto&               migration_plan = current ? current->migration_plan : publication.migration_plan;
    SqlStatement              statement;
    ParameterList             parameters(statement.params);
    std::vector<std::string>  fragments;
    std::vector<std::string>  changed;  // the fragments whose row count must be one
    const auto owner = parameters.add(std::string(call.owner_scope), "text");
    const auto run   = parameters.add(run_id, "text");

    // The run head.
    {
        const auto record   = parameters.add(run_record_bytes, "text");
        const auto journal  = parameters.add(publication.journal_record.serialize_canonical(), "text");
        const auto plan_txt = parameters.add(migration_plan ? std::optional<std::string>(migration_plan->serialize_canonical())
                                                            : std::nullopt, "text");
        const auto last     = parameters.add(call.publication_bytes, "text");
        if (parts.head_exists) {
            fragments.push_back("head AS (UPDATE neograph_program_transition_run_heads_v2 SET run_record_bytes = " +
                                record + ", journal_record_bytes = " + journal + ", migration_plan_bytes = " + plan_txt +
                                ", last_publication_bytes = " + last + " WHERE owner_scope = " + owner +
                                " AND run_id = " + run + " RETURNING 1)");
            changed.push_back("head");
        } else {
            fragments.push_back("head AS (INSERT INTO neograph_program_transition_run_heads_v2(owner_scope, run_id, "
                                "run_record_bytes, journal_record_bytes, migration_plan_bytes, last_publication_bytes) "
                                "VALUES(" + owner + ", " + run + ", " + record + ", " + journal + ", " + plan_txt +
                                ", " + last + ") RETURNING 1)");
        }
    }

    // The rows of a log: one array parameter, one element per row.
    if (parts.events) {
        auto rows = json::array();
        for (const auto& event : publication.events)
            rows.push_back(json{{"s", event.sequence}, {"b", event.serialize_canonical()}});
        fragments.push_back("events AS (INSERT INTO neograph_program_transition_event_log_v2"
                            "(owner_scope, run_id, sequence, canonical_bytes) SELECT " + owner + ", " + run +
                            ", (e->>'s')::bigint, e->>'b' FROM jsonb_array_elements(" +
                            parameters.add(rows.dump(), "jsonb") + ") AS e)");
    }
    if (parts.effects) {
        auto rows = json::array();
        for (const auto& effect : publication.effects)
            rows.push_back(json{{"s", effect.sequence()}, {"i", effect.effect().effect_id()},
                                {"b", detail::ProgramEffectOutboxEntryAccess::canonical_bytes(effect)}});
        fragments.push_back("effects AS (INSERT INTO neograph_program_transition_effect_log_v2"
                            "(owner_scope, run_id, sequence, effect_id, canonical_bytes) SELECT " + owner + ", " + run +
                            ", (e->>'s')::bigint, e->>'i', e->>'b' FROM jsonb_array_elements(" +
                            parameters.add(rows.dump(), "jsonb") + ") AS e)");
    }
    if (parts.commands) {
        auto rows = json::array();
        for (const auto& command : publication.commands)
            rows.push_back(json{{"s", command.sequence()}, {"c", command.coordinate_id()},
                                {"b", detail::CommandJournalEntryAccess::canonical_bytes(command)}});
        fragments.push_back("commands AS (INSERT INTO neograph_program_transition_javascript_command_log_v2"
                            "(owner_scope, run_id, sequence, coordinate_id, canonical_bytes) SELECT " + owner + ", " +
                            run + ", (e->>'s')::bigint, e->>'c', e->>'b' FROM jsonb_array_elements(" +
                            parameters.add(rows.dump(), "jsonb") + ") AS e)");
    }

    // The lineage head, its history row, its first generation, and the run's association with it.
    if (parts.lineage) {
        const auto& lineage       = *publication.run_lineage;
        const auto  lineage_owner = parameters.add(lineage.owner_scope(), "text");
        const auto  lineage_id    = parameters.add(lineage.lineage_id(), "text");
        const auto  head_bytes    = parameters.add(std::string(detail::RunLineageAccess::canonical_bytes(lineage)), "text");
        if (parts.lineage_head_exists) {
            fragments.push_back("lineage AS (UPDATE neograph_program_run_lineage_heads_v1 SET head_bytes = " +
                                head_bytes + " WHERE owner_scope = " + lineage_owner + " AND lineage_id = " +
                                lineage_id + " RETURNING 1)");
            changed.push_back("lineage");
        } else {
            fragments.push_back("lineage AS (INSERT INTO neograph_program_run_lineage_heads_v1"
                                "(owner_scope, lineage_id, head_bytes) VALUES(" + lineage_owner + ", " + lineage_id +
                                ", " + head_bytes + ") RETURNING 1)");
        }
        fragments.push_back("lineage_history AS (INSERT INTO neograph_program_run_lineage_history_v1"
                            "(owner_scope, lineage_id, head_id, canonical_bytes) VALUES(" + lineage_owner + ", " +
                            lineage_id + ", " + parameters.add(lineage.id(), "text") + ", " + head_bytes + "))");
        if (parts.generation) {
            const auto& generation     = *publication.run_generation;
            const auto  generation_no  = parameters.add(std::to_string(generation.generation()), "bigint");
            const auto  generation_id  = parameters.add(generation.id(), "text");
            fragments.push_back("generation AS (INSERT INTO neograph_program_run_generations_v1"
                                "(owner_scope, lineage_id, generation, generation_id, canonical_bytes) VALUES(" +
                                owner + ", " + lineage_id + ", " + generation_no + ", " + generation_id + ", " +
                                parameters.add(std::string(detail::RunGenerationAccess::canonical_bytes(generation)), "text") + "))");
            fragments.push_back("generation_publication AS (INSERT INTO "
                                "neograph_program_run_generation_publications_v1"
                                "(owner_scope, lineage_id, generation, generation_id, canonical_bytes) VALUES(" +
                                owner + ", " + lineage_id + ", " + generation_no + ", " + generation_id + ", " +
                                parameters.add(call.publication_bytes, "text") + "))");
        }
        if (parts.run_lineage)
            fragments.push_back("run_lineage AS (INSERT INTO neograph_program_run_lineage_runs_v1"
                                "(owner_scope, run_id, lineage_id) VALUES(" + owner + ", " + run + ", " + lineage_id +
                                "))");
    }

    // The relation rows: the head first in meaning (a row references it), the same upserts as the per-part writes.
    const auto relation_head = [&](const ProgramChildRelationHead& head, const char* name) {
        fragments.push_back(std::string(name) + " AS (INSERT INTO neograph_program_child_relation_heads_v1"
                            "(owner_scope, parent_run_id, head_bytes) VALUES(" +
                            parameters.add(head.data().owner_scope, "text") + ", " +
                            parameters.add(head.data().parent_run_id, "text") + ", " +
                            parameters.add(std::string(detail::ChildRelationHeadAccess::canonical_bytes(head)), "text") +
                            ") ON CONFLICT(owner_scope, parent_run_id) DO UPDATE SET head_bytes = EXCLUDED.head_bytes)");
    };
    if (parts.relation) {
        relation_head(*plan.relation_head, "relation_head");
        const auto& row = *plan.relation_row;
        fragments.push_back("relation_row AS (INSERT INTO neograph_program_child_relations_v1"
                            "(owner_scope, parent_run_id, child_run_id, ordinal, open, row_bytes) VALUES(" +
                            parameters.add(row.owner_scope(), "text") + ", " +
                            parameters.add(row.parent_run_id(), "text") + ", " +
                            parameters.add(row.child_run_id(), "text") + ", " +
                            parameters.add(std::to_string(row.ordinal()), "bigint") + ", " +
                            parameters.add(row.is_open() ? "true" : "false", "boolean") + ", " +
                            parameters.add(std::string(detail::ChildRelationAccess::canonical_bytes(row)), "text") +
                            ") ON CONFLICT(owner_scope, parent_run_id, child_run_id) DO UPDATE SET "
                            "open = EXCLUDED.open, row_bytes = EXCLUDED.row_bytes)");
    }
    if (parts.closed_relation_head) relation_head(*plan.closed_relation_head, "closed_relation_head");

    // A compare-and-swap target that was not changed exactly once aborts the statement on the server (cas_guarded).
    if (!changed.empty()) {
        std::string miss;
        for (std::size_t index = 0; index < changed.size(); ++index)
            miss += (index ? " OR " : "") + std::string("(SELECT count(*) FROM ") + changed[index] + ") <> 1";
        fragments.push_back(std::string("cas AS (INSERT INTO ") + CAS_GUARD_TABLE + "(ok) SELECT false WHERE " + miss +
                            ")");
        statement.cas_failure = "PostgreSQL Program transition write lost its CAS target";
    }

    statement.sql = "WITH ";
    for (std::size_t index = 0; index < fragments.size(); ++index)
        statement.sql += (index ? ", " : "") + fragments[index];
    statement.sql += " SELECT 1";
    return statement;
}

std::vector<ProgramEvent> load_v2_events_after(PGconn* connection, std::string_view owner_scope, std::string_view run_id,
                                               std::uint64_t after_sequence) {
    auto rows = exec_params(connection,
                            "SELECT canonical_bytes FROM neograph_program_transition_event_log_v2 "
                            "WHERE owner_scope = $1 AND run_id = $2 AND sequence > $3 ORDER BY sequence ASC",
                            {std::string(owner_scope), std::string(run_id), std::to_string(after_sequence)});
    std::vector<ProgramEvent> result;
    result.reserve(static_cast<std::size_t>(PQntuples(rows.get())));
    for (int row = 0; row < PQntuples(rows.get()); ++row) result.push_back(ProgramEvent::parse(row_text(rows, row, 0)));
    return result;
}

std::vector<ProgramEffectOutboxEntry> load_v2_effects_after(PGconn* connection, std::string_view owner_scope,
                                                            std::string_view run_id, std::uint64_t after_sequence) {
    auto rows = exec_params(connection,
                            "SELECT canonical_bytes FROM neograph_program_transition_effect_log_v2 "
                            "WHERE owner_scope = $1 AND run_id = $2 AND sequence > $3 ORDER BY sequence ASC",
                            {std::string(owner_scope), std::string(run_id), std::to_string(after_sequence)});
    std::vector<ProgramEffectOutboxEntry> result;
    result.reserve(static_cast<std::size_t>(PQntuples(rows.get())));
    for (int row = 0; row < PQntuples(rows.get()); ++row) {
        result.push_back(ProgramEffectOutboxEntry::parse(row_text(rows, row, 0)));
    }
    return result;
}

template <typename Entry, typename BoundaryFn, typename LoadV2RunFn, typename RunCountFn, typename V2ListFn,
          typename SeqFn>
[[nodiscard]] std::vector<Entry> splice_pg_seeded_counted_tail(std::uint64_t                    after_sequence,
                                                               detail::memory_v3::HistoryReason reason,
                                                               std::string_view                 label,
                                                               BoundaryFn&&                     boundary_fn,
                                                               LoadV2RunFn&&                    load_v2_run,
                                                               RunCountFn&&                     run_count_fn,
                                                               V2ListFn&&                       v2_list_fn,
                                                               SeqFn&&                          seq_fn) {
    auto v3_tail = boundary_fn();
    if (!v3_tail.reached_first_v3) return std::move(v3_tail.entries);
    const auto v2_run = load_v2_run();
    if (!v2_run || !v3_tail.earliest_before || run_count_fn(*v2_run) != *v3_tail.earliest_before) {
        throw detail::memory_v3::HistoryCorrupt(
            reason, "v2 run head " + std::string(label) + " count does not match the first v3 segment boundary");
    }
    if (*v3_tail.earliest_before <= after_sequence) return std::move(v3_tail.entries);
    auto                v2_entries     = v2_list_fn();
    const std::uint64_t expected_count = *v3_tail.earliest_before - after_sequence;
    if (v2_entries.size() != expected_count) {
        throw detail::memory_v3::HistoryCorrupt(
            reason, "v2 " + std::string(label) + " before v3 seam do not match the expected sequence range");
    }
    for (std::size_t i = 0; i < v2_entries.size(); ++i) {
        if (seq_fn(v2_entries[i]) != after_sequence + i + 1) {
            throw detail::memory_v3::HistoryCorrupt(
                reason, "v2 " + std::string(label) + " before v3 seam are not contiguous");
        }
    }
    v2_entries.insert(v2_entries.end(), std::make_move_iterator(v3_tail.entries.begin()),
                      std::make_move_iterator(v3_tail.entries.end()));
    return v2_entries;
}

struct PgSeededHistories {
    std::optional<ProgramRunRecord>                   run_record;
    std::vector<ProgramContextPublication>            contexts;
    std::vector<ProgramChildSynthesisRecord>          syntheses;
    std::vector<HookOutboxEntry>                      hooks;
    std::vector<ProgramJavaScriptCommandJournalEntry> commands;
    std::set<std::string, std::less<>>                invalid_hook_invocations;
};

[[nodiscard]] PgSeededHistories load_pg_seeded_histories(const detail::memory_v3::V3Reader& reader, PGconn* connection,
                                                         std::string_view owner_scope, std::string_view run_id,
                                                         detail::RunRecordCache* cache, bool check_hook_transitions,
                                                         CacheEpochFence fence = {}) {
    const auto v2_head = load_head(connection, owner_scope, run_id, false, cache, fence);
    if (!v2_head) {
        throw detail::memory_v3::StoredSegmentCorrupt(detail::memory_v3::CorruptReason::NoTableRow,
                                                      "seeded v3 run is missing its v2 head");
    }
    PgSeededHistories out;
    out.contexts = load_context_publication_log(connection, owner_scope, run_id, v2_head->run_record);
    if (!detail::transition::context_chain_is_intact(out.contexts)) {
        throw std::invalid_argument("Stored PostgreSQL context history is not contiguous");
    }
    out.syntheses = load_synthesis_heads(connection, owner_scope, run_id);
    out.commands  = load_all_javascript_commands(connection, owner_scope, run_id, cache, fence);
    detail::transition::HookHeadFold fold;
    for (const auto& entry : load_hook_outbox_heads(connection, owner_scope, run_id, v2_head->run_record)) {
        fold.append(entry);
    }
    const auto head_run = reader.splice_seeded_histories(owner_scope, run_id, v2_head->journal_record,
                                                         check_hook_transitions, out.contexts, out.syntheses, fold,
                                                         out.commands, out.invalid_hook_invocations);
    if (!head_run) {
        throw detail::memory_v3::StoredSegmentCorrupt(detail::memory_v3::CorruptReason::NoTableRow,
                                                      "seeded v3 run has no head segment");
    }
    out.run_record = *head_run;
    out.hooks      = std::move(fold).heads();
    return out;
}

class PostgresMixedReads final : public detail::transition::TransitionReads {
public:
    using PresenceFn = std::function<detail::postgres_v3::StreamPresence(detail::record_v3::StreamKind, std::string_view)>;

    PostgresMixedReads(PGconn* connection, std::string_view owner_scope, detail::RunRecordCache* cache,
                       detail::GenerationCache* generations, detail::memory_v3::V3Reads& v3_reads,
                       const detail::memory_v3::V3Reader& v3_reader, const detail::memory_v3::V3LayoutSource& layout,
                       PresenceFn presence, CacheEpochFence fence = {})
        : connection_(connection),
          owner_scope_(owner_scope),
          cache_(cache),
          fence_(fence),
          v3_reads_(v3_reads),
          v3_reader_(v3_reader),
          layout_(layout),
          v2_reads_(connection, owner_scope, cache, generations, fence),
          presence_(std::move(presence)) {}

    std::optional<GraphMigrationCapsule> graph_migration_capsule(std::string_view run_id,
                                                                 std::string_view lineage_head_id) override {
        const auto layout = route(detail::record_v3::StreamKind::Run, run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) return std::nullopt;
        if (detail::postgres_v3::is_v3_layout(layout)) {
            if (auto found = v3_reads_.graph_migration_capsule(run_id, lineage_head_id)) return found;
            return layout == detail::postgres_v3::PostgresStreamLayout::V3Seeded
                       ? v2_reads_.graph_migration_capsule(run_id, lineage_head_id)
                       : std::optional<GraphMigrationCapsule>{};
        }
        return v2_reads_.graph_migration_capsule(run_id, lineage_head_id);
    }

    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
        const auto layout = route(detail::record_v3::StreamKind::Run, run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) return false;
        if (detail::postgres_v3::is_v3_layout(layout)) {
            if (v3_reads_.effect_id_published(run_id, effect_id)) return true;
            return layout == detail::postgres_v3::PostgresStreamLayout::V3Seeded
                       ? v2_reads_.effect_id_published(run_id, effect_id)
                       : false;
        }
        return v2_reads_.effect_id_published(run_id, effect_id);
    }

    Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(std::string_view run_id) override {
        const auto layout = route(detail::record_v3::StreamKind::Run, run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) {
            return Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(
                std::vector<ProgramJavaScriptCommandJournalEntry>{});
        }
        if (layout == detail::postgres_v3::PostgresStreamLayout::V3Seeded) {
            return Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(
                ensure_seeded_histories(run_id).commands);
        }
        if (layout == detail::postgres_v3::PostgresStreamLayout::V3) return v3_reads_.command_log(run_id);
        return v2_reads_.command_log(run_id);
    }

    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view run_id) override {
        const auto layout = route(detail::record_v3::StreamKind::Run, run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) return std::nullopt;
        if (detail::postgres_v3::is_v3_layout(layout)) {
            if (auto found = v3_reads_.latest_command(run_id)) return found;
            return layout == detail::postgres_v3::PostgresStreamLayout::V3Seeded
                       ? v2_reads_.latest_command(run_id)
                       : std::optional<ProgramJavaScriptCommandJournalEntry>{};
        }
        return v2_reads_.latest_command(run_id);
    }

    std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock) override {
        const auto layout = route(detail::record_v3::StreamKind::Run, run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) return std::nullopt;
        if (detail::postgres_v3::is_v3_layout(layout)) return v3_reads_.run_record(run_id, Lock::None);
        return v2_reads_.run_record(run_id, Lock::None);
    }

    std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock) override {
        const auto layout = route(detail::record_v3::StreamKind::Lineage, lineage_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) return std::nullopt;
        if (detail::postgres_v3::is_v3_layout(layout)) return v3_reads_.lineage_head(lineage_id, Lock::None);
        return v2_reads_.lineage_head(lineage_id, Lock::None);
    }

    std::optional<ProgramRunGeneration> generation(std::string_view lineage_id, std::uint64_t ordinal) override {
        const auto layout = route(detail::record_v3::StreamKind::Lineage, lineage_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent || ordinal == 0) return std::nullopt;
        if (detail::postgres_v3::is_v3_layout(layout)) {
            if (auto found = v3_reads_.generation(lineage_id, ordinal)) return found;
            return layout == detail::postgres_v3::PostgresStreamLayout::V3Seeded
                       ? v2_reads_.generation(lineage_id, ordinal)
                       : std::optional<ProgramRunGeneration>{};
        }
        return v2_reads_.generation(lineage_id, ordinal);
    }

    std::optional<std::string> run_lineage_id(std::string_view run_id) override {
        const auto layout = route(detail::record_v3::StreamKind::Run, run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) return std::nullopt;
        if (detail::postgres_v3::is_v3_layout(layout)) {
            const auto owner_ord = layout_.find_owner(owner_scope_);
            const auto run_ord   = owner_ord ? layout_.find_run(*owner_ord, run_id) : std::nullopt;
            if (run_ord && layout_.run_lineage(*run_ord).has_value()) {
                auto lin_id = v3_reads_.run_lineage_id(run_id);
                if (lin_id) (void)route(detail::record_v3::StreamKind::Lineage, *lin_id);
                return lin_id;
            }
            if (layout != detail::postgres_v3::PostgresStreamLayout::V3Seeded) return std::nullopt;
        }
        // Non-locking query: PostgresMixedReads also runs during READ ONLY validation rechecks.
        auto lin_id = load_run_lineage_and_head(connection_, owner_scope_, run_id, false).id;
        if (lin_id) (void)route(detail::record_v3::StreamKind::Lineage, *lin_id);
        return lin_id;
    }

    Borrowed<std::vector<ProgramContextPublication>> context_history(std::string_view run_id) override {
        const auto layout = route(detail::record_v3::StreamKind::Run, run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) {
            return Borrowed<std::vector<ProgramContextPublication>>(std::vector<ProgramContextPublication>{});
        }
        if (layout == detail::postgres_v3::PostgresStreamLayout::V3Seeded) {
            return Borrowed<std::vector<ProgramContextPublication>>(ensure_seeded_histories(run_id).contexts);
        }
        if (layout == detail::postgres_v3::PostgresStreamLayout::V3) return v3_reads_.context_history(run_id);
        return v2_reads_.context_history(run_id);
    }

    LatestContextPublication latest_context_publication(std::string_view run_id) override {
        const auto layout = route(detail::record_v3::StreamKind::Run, run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) return {true, std::nullopt};
        if (layout == detail::postgres_v3::PostgresStreamLayout::V3Seeded) {
            const auto& histories = ensure_seeded_histories(run_id);
            if (!histories.context_intact) return {false, std::nullopt};
            if (histories.contexts.empty()) return {true, std::nullopt};
            return {true, histories.contexts.back()};
        }
        if (layout == detail::postgres_v3::PostgresStreamLayout::V3) return v3_reads_.latest_context_publication(run_id);
        return v2_reads_.latest_context_publication(run_id);
    }

    bool context_history_is_intact(const std::vector<ProgramContextPublication>& history) override {
        return detail::transition::context_chain_is_intact(history);
    }

    Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(std::string_view run_id) override {
        const auto layout = route(detail::record_v3::StreamKind::Run, run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) {
            return Borrowed<std::vector<ProgramChildSynthesisRecord>>(std::vector<ProgramChildSynthesisRecord>{});
        }
        if (layout == detail::postgres_v3::PostgresStreamLayout::V3Seeded) {
            return Borrowed<std::vector<ProgramChildSynthesisRecord>>(ensure_seeded_histories(run_id).syntheses);
        }
        if (layout == detail::postgres_v3::PostgresStreamLayout::V3) return v3_reads_.synthesis_heads(run_id);
        return v2_reads_.synthesis_heads(run_id);
    }

    Borrowed<std::vector<HookOutboxEntry>> hook_heads(std::string_view run_id, const ProgramRunRecord& run) override {
        const auto layout = route(detail::record_v3::StreamKind::Run, run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) {
            return Borrowed<std::vector<HookOutboxEntry>>(std::vector<HookOutboxEntry>{});
        }
        if (layout == detail::postgres_v3::PostgresStreamLayout::V3Seeded) {
            const auto& histories = ensure_seeded_histories(run_id);
            if (!histories.invalid_hook_invocations.empty()) {
                throw std::invalid_argument("Stored v3 hook outbox transition is corrupt");
            }
            for (const auto& entry : histories.hooks) validate_program_hook_outbox_entry(entry, run);
            return Borrowed<std::vector<HookOutboxEntry>>(histories.hooks);
        }
        if (layout == detail::postgres_v3::PostgresStreamLayout::V3) return v3_reads_.hook_heads(run_id, run);
        return v2_reads_.hook_heads(run_id, run);
    }

    std::optional<HookOutboxEntry> hook_head_for_invocation(std::string_view run_id, std::string_view invocation_id,
                                                            const ProgramRunRecord& run) override {
        const auto layout = route(detail::record_v3::StreamKind::Run, run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) return std::nullopt;
        if (layout == detail::postgres_v3::PostgresStreamLayout::V3Seeded) {
            const auto& histories = ensure_seeded_histories(run_id);
            if (histories.invalid_hook_invocations.contains(invocation_id)) {
                throw std::invalid_argument("Stored v3 hook outbox transition is corrupt");
            }
            const auto& hooks = histories.hooks;
            const auto  found =
                std::lower_bound(hooks.begin(), hooks.end(), invocation_id,
                                 [](const HookOutboxEntry& candidate, std::string_view id) {
                                     return candidate.data().invocation.id() < id;
                                 });
            if (found == hooks.end() || found->data().invocation.id() != invocation_id) return std::nullopt;
            validate_program_hook_outbox_entry(*found, run);
            return *found;
        }
        if (layout == detail::postgres_v3::PostgresStreamLayout::V3) {
            return v3_reads_.hook_head_for_invocation(run_id, invocation_id, run);
        }
        return v2_reads_.hook_head_for_invocation(run_id, invocation_id, run);
    }

    std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock) override {
        const auto layout = route(detail::record_v3::StreamKind::Run, run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) return std::nullopt;
        if (detail::postgres_v3::is_v3_layout(layout)) return v3_reads_.journal_record(run_id, Lock::None);
        return v2_reads_.journal_record(run_id, Lock::None);
    }

    std::optional<ProgramChildRelationHead> relation_head(std::string_view parent_run_id, Lock) override {
        const auto layout = route(detail::record_v3::StreamKind::Relation, parent_run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) return std::nullopt;
        if (detail::postgres_v3::is_v3_layout(layout)) return v3_reads_.relation_head(parent_run_id, Lock::None);
        return v2_reads_.relation_head(parent_run_id, Lock::None);
    }

    std::optional<ProgramChildRelation> relation_row(std::string_view parent_run_id, std::string_view child_run_id,
                                                     Lock) override {
        const auto layout = route(detail::record_v3::StreamKind::Relation, parent_run_id);
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent) return std::nullopt;
        if (detail::postgres_v3::is_v3_layout(layout)) {
            if (auto found = v3_reads_.relation_row(parent_run_id, child_run_id, Lock::None)) return found;
            return layout == detail::postgres_v3::PostgresStreamLayout::V3Seeded
                       ? v2_reads_.relation_row(parent_run_id, child_run_id, Lock::None)
                       : std::optional<ProgramChildRelation>{};
        }
        return v2_reads_.relation_row(parent_run_id, child_run_id, Lock::None);
    }

private:
    struct SeededHistories {
        std::optional<ProgramRunRecord>                   run_record;
        std::vector<ProgramContextPublication>            contexts;
        std::vector<ProgramChildSynthesisRecord>          syntheses;
        std::vector<HookOutboxEntry>                      hooks;
        std::vector<ProgramJavaScriptCommandJournalEntry> commands;
        std::set<std::string, std::less<>>                invalid_hook_invocations;
        bool                                              context_intact = false;
    };

    detail::postgres_v3::PostgresStreamLayout route(detail::record_v3::StreamKind kind, std::string_view id) const {
        if (owner_scope_.empty() || id.empty()) return detail::postgres_v3::PostgresStreamLayout::Absent;
        const std::pair<detail::record_v3::StreamKind, std::string> key{kind, std::string(id)};
        if (const auto it = routes_.find(key); it != routes_.end()) return it->second;
        const auto layout = detail::postgres_v3::route_stream(presence_(kind, id));
        routes_.emplace(std::move(key), layout);
        return layout;
    }

    const SeededHistories& ensure_seeded_histories(std::string_view run_id) {
        if (const auto it = seeded_histories_.find(run_id); it != seeded_histories_.end()) return it->second;
        auto loaded = load_pg_seeded_histories(v3_reader_, connection_, owner_scope_, run_id, cache_, true, fence_);
        SeededHistories built;
        built.run_record               = std::move(loaded.run_record);
        built.contexts                 = std::move(loaded.contexts);
        built.syntheses                = std::move(loaded.syntheses);
        built.hooks                    = std::move(loaded.hooks);
        built.commands                 = std::move(loaded.commands);
        built.invalid_hook_invocations = std::move(loaded.invalid_hook_invocations);
        built.context_intact           = detail::transition::context_chain_is_intact(built.contexts);
        return seeded_histories_.emplace(std::string(run_id), std::move(built)).first->second;
    }

    PGconn*                                                                           connection_;
    std::string_view                                                                  owner_scope_;
    detail::RunRecordCache*                                                           cache_;
    CacheEpochFence                                                                   fence_;
    detail::memory_v3::V3Reads&                                                       v3_reads_;
    const detail::memory_v3::V3Reader&                                                v3_reader_;
    const detail::memory_v3::V3LayoutSource&                                          layout_;
    PostgresReads                                                                     v2_reads_;
    PresenceFn                                                                        presence_;
    mutable std::map<std::pair<detail::record_v3::StreamKind, std::string>,
                     detail::postgres_v3::PostgresStreamLayout, std::less<>>          routes_;
    std::map<std::string, SeededHistories, std::less<>>                               seeded_histories_;
};

struct V2LockPlan {
    std::set<std::string> lineage_update;
    std::set<std::string> run_update;
    std::set<std::string> run_share;
    std::set<std::string> relation_update;
    std::set<std::string> relation_share;
    CacheEpochFence       cache_fence;

    void clear() {
        lineage_update.clear();
        run_update.clear();
        run_share.clear();
        relation_update.clear();
        relation_share.clear();
        cache_fence = {};
    }

    [[nodiscard]] bool empty() const noexcept {
        return lineage_update.empty() && run_update.empty() && run_share.empty() && relation_update.empty() &&
               relation_share.empty();
    }
};

void apply_v2_lock_plan(PGconn* connection, std::string_view owner_scope, const V2LockPlan& locks) {
    if (locks.empty()) return;
    namespace schema = detail::postgres_v3::schema;
    const std::string owner(owner_scope);
    const auto exec_lock = [&](std::string_view sql, const std::string& id) {
        const std::array<detail::PgParam, 2> params{detail::PgParam::text(owner), detail::PgParam::text(id)};
        const auto                           res    = detail::exec_params_formatted(connection, sql, params);
        const auto                           status = res ? PQresultStatus(res.get()) : PGRES_FATAL_ERROR;
        if (status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK) return;
        const char* detail_msg = res ? PQresultErrorMessage(res.get()) : PQerrorMessage(connection);
        const char* sqlstate   = res ? PQresultErrorField(res.get(), PG_DIAG_SQLSTATE) : nullptr;
        throw detail::postgres_v3::PostgresV3StatementError(
            std::string("PostgreSQL v2 lock statement failed: ") + (detail_msg ? detail_msg : ""),
            sqlstate ? sqlstate : "");
    };
    for (const std::string& id : locks.lineage_update) exec_lock(schema::kLockV2LineageHeadSql, id);
    std::set<std::string> all_runs(locks.run_update.begin(), locks.run_update.end());
    all_runs.insert(locks.run_share.begin(), locks.run_share.end());
    for (const std::string& id : all_runs) {
        exec_lock(locks.run_update.count(id) ? schema::kLockV2RunHeadSql : schema::kShareLockV2RunHeadSql, id);
    }
    std::set<std::string> all_rels(locks.relation_update.begin(), locks.relation_update.end());
    all_rels.insert(locks.relation_share.begin(), locks.relation_share.end());
    for (const std::string& id : all_rels) {
        exec_lock(locks.relation_update.count(id) ? schema::kLockV2RelationHeadSql : schema::kShareLockV2RelationHeadSql,
                  id);
    }
}

// The transaction of one read of the binary layout (`PostgresSeededLayout::read_snapshot`), guarded from before its BEGIN
// can reach the server until its end is confirmed: a closed read's pipeline commits it (`PostgresReadForm::Closed`), and
// `finish` commits an open read's. The guard is made on a clean, idle connection, and on every exit it leaves the
// connection so: a connection still in pipeline mode (which refuses a ROLLBACK) is reset, a transaction still open is
// rolled back, and a connection that is not clean and idle after that is reset. The next read then begins on an idle
// connection and takes a snapshot of its own.
class ReadTransaction final {
public:
    ReadTransaction(PGconn* connection, bool open) : connection_(connection), open_(open) {}
    ReadTransaction(const ReadTransaction&)            = delete;
    ReadTransaction& operator=(const ReadTransaction&) = delete;
    ~ReadTransaction() {
        if (is_clean_idle_connection(connection_)) return;
        if (!is_pipeline_off(connection_)) {
            detail::reset_pg_connection(connection_);
            return;
        }
        try {
            if (PQstatus(connection_) == CONNECTION_OK && PQtransactionStatus(connection_) != PQTRANS_IDLE) {
                const auto rolled = detail::exec_params_formatted(connection_, detail::postgres_v3::schema::kRollbackSql,
                                                                  std::span<const detail::PgParam>{});
                const auto status = rolled ? PQresultStatus(rolled.get()) : PGRES_FATAL_ERROR;
                if (status != PGRES_COMMAND_OK) detail::reset_pg_connection(connection_);
            }
        } catch (...) {
            detail::reset_pg_connection(connection_);
        }
        if (!is_clean_idle_connection(connection_)) detail::reset_pg_connection(connection_);
    }
    void finish() {
        if (!open_) return;
        open_ = false;
        const auto committed = detail::exec_params_formatted(connection_, detail::postgres_v3::schema::kCommitSql,
                                                             std::span<const detail::PgParam>{});
        const auto status = committed ? PQresultStatus(committed.get()) : PGRES_FATAL_ERROR;
        if (status != PGRES_COMMAND_OK) throw_pg(connection_, "PostgreSQL v3 read COMMIT");  // the guard ends it
    }

private:
    PGconn* connection_ = nullptr;
    bool    open_       = false;
};

}  // namespace

struct PostgreSQLProgramTransitionStore::Impl {
    struct PoolSlot {
        explicit PoolSlot(std::size_t idx_in) : index(idx_in) {}
        ~PoolSlot() {
            v3_layout.reset();
            v3_codec.reset();
            counters = nullptr;
            if (connection) {
                detail::clear_pg_prepared_statement_resolver(connection);
                detail::clear_pg_connection_reset_handler(connection);
                PQfinish(connection);
                connection = nullptr;
            }
        }
        PoolSlot(const PoolSlot&)            = delete;
        PoolSlot& operator=(const PoolSlot&) = delete;

        std::size_t                                                index = 0;
        PGconn*                                                    connection = nullptr;
        const detail::pg_conn_detail::ConnectionCounters*          counters   = nullptr;
        SessionIdentity                                            session_identity;
        std::atomic<int>                                           backend_pid{0};
        std::unique_ptr<detail::postgres_v3::PostgresV3Codec>      v3_codec;
        std::unique_ptr<detail::postgres_v3::PostgresLayoutSource> v3_layout;
        const detail::postgres_v3::PostgresSeededLayout*           active_seed = nullptr;
        detail::memory_v3::ScopeStats                              last_scope_stats{};
        std::uint64_t                                              open_transition_statements = 0;
        std::uint64_t                                              open_pipeline_syncs        = 0;
        bool                                                       in_use = false;
    };

    class SlotLease final {
    public:
        SlotLease(Impl& impl, PoolSlot* slot) noexcept : impl_(&impl), slot_(slot) {}
        SlotLease(const SlotLease&)            = delete;
        SlotLease& operator=(const SlotLease&) = delete;
        SlotLease(SlotLease&& other) noexcept : impl_(other.impl_), slot_(other.slot_) {
            other.impl_ = nullptr;
            other.slot_ = nullptr;
        }
        SlotLease& operator=(SlotLease&&) = delete;
        ~SlotLease() {
            if (impl_ && slot_) impl_->release_slot(slot_);
        }

        [[nodiscard]] PoolSlot& slot() const noexcept { return *slot_; }

    private:
        Impl*     impl_ = nullptr;
        PoolSlot* slot_ = nullptr;
    };

    static void add_scope_stats(detail::memory_v3::ScopeStats&       dst,
                                const detail::memory_v3::ScopeStats& src) noexcept {
        dst.checks += src.checks;
        dst.kept += src.kept;
        dst.cold += src.cold;
        dst.kept_streams += src.kept_streams;
        dst.kept_bytes += src.kept_bytes;
        dst.evicted += src.evicted;
        dst.released += src.released;
        dst.digest_checks += src.digest_checks;
        dst.digest_kept += src.digest_kept;
        dst.content_hits += src.content_hits;
        dst.content_decoded += src.content_decoded;
        dst.content_streams += src.content_streams;
        dst.content_bytes += src.content_bytes;
        dst.relation_content_hits += src.relation_content_hits;
        dst.relation_content_decoded += src.relation_content_decoded;
    }

    Impl(std::string value, Options opts)
        : connection_string(std::move(value)),
          options(opts),
          max_pool_size(opts.write_format == detail::postgres_v3::schema::kV3WriteFormat
                            ? 4U
                            : 1U),
          run_record_cache(opts.run_record_cache_capacity),
          own_heads(opts.own_head_hint_capacity),
          generations(opts.generation_cache_capacity),
          pipeline_enabled(opts.use_pipeline && detail::pipeline_mode_supported()) {
        shared_v3_cache = std::make_shared<detail::memory_v3::SharedV3CodecCache>(
            detail::memory_v3::checked_kept_scope_options(v3_codec_config));
    }
    ~Impl() {
        std::vector<std::unique_ptr<PoolSlot>> to_close;
        {
            std::unique_lock lock(pool_mutex);
            pool_draining = true;
            pool_cv.notify_all();
            pool_cv.wait(lock, [&] {
                return opening_slots == 0 &&
                       std::all_of(pool.begin(), pool.end(), [](const auto& s) { return !s->in_use; });
            });
            to_close = std::move(pool);
        }
        to_close.clear();
    }
    void check_process() const { opened.check("PostgreSQLProgramTransitionStore"); }

    // First, so that it is recorded before any connection is opened.
    neograph::detail::OpenedInProcess opened;
    std::string                       connection_string;
    std::string                    coordination_key;
    Options                        options;
    std::size_t                    max_pool_size = 1;
    mutable std::mutex             pool_mutex;
    mutable std::condition_variable pool_cv;
    std::vector<std::unique_ptr<PoolSlot>> pool;
    std::size_t                    opening_slots = 0;
    bool                           pool_draining = false;
    mutable detail::RunRecordCache     run_record_cache;
    mutable detail::OwnHeadHints       own_heads;
    mutable detail::GenerationCache    generations;
    mutable std::mutex                 cache_fence_mutex;
    mutable std::atomic<std::uint64_t> gc_invalidation_epoch{0};
    /// Whether a batch of statements goes out in one pipeline: the option, and a libpq that has pipeline mode.
    bool                           pipeline_enabled = false;
    mutable std::mutex                                     hooks_mutex;
    std::shared_ptr<detail::PublicationTestHooks>          hooks;
    std::optional<ProgramTransitionFaultPoint>             armed_v3_fault;

    [[nodiscard]] bool has_armed_v3_fault() const noexcept {
        std::lock_guard lock(hooks_mutex);
        return armed_v3_fault.has_value();
    }

    void inject_v3_fault(ProgramTransitionFaultPoint point) {
        bool fire = false;
        {
            std::lock_guard lock(hooks_mutex);
            if (armed_v3_fault == point) {
                armed_v3_fault.reset();
                fire = true;
            }
        }
        if (fire) throw ProgramTransitionInjectedFault(point);
    }
    mutable std::mutex                                     stats_mutex;
    SessionIdentity                                        primary_session_identity;
    /// Locking reads a publication's plan did not cover.
    mutable std::atomic<std::uint64_t>                late_locks{0};
    detail::PgWireCounters                            open_wire_counters{};
    detail::PgWireCounters                            retired_wire_counters{};
    std::uint64_t                                     retired_transition_statements = 0;
    std::uint64_t                                     retired_pipeline_syncs        = 0;
    detail::memory_v3::ScopeStats                     retired_scope_stats{};
    std::uint64_t                                     retired_replay_fetches        = 0;
    detail::record_v3::Configuration                          v3_codec_config = detail::record_v3::schema_data().configuration;
    std::optional<detail::postgres_v3::BootstrapV3Result> v3_bootstrap;
    std::shared_ptr<detail::memory_v3::SharedV3CodecCache> shared_v3_cache;
    std::atomic<std::int64_t>                         v3_stored_write_format{0};
    /// Writes of the binary layout that started again on a newer snapshot, the cause of the last one, and what the commit
    /// of the last write sent.
    std::atomic<std::uint64_t> v3_retries{0};
    std::string                v3_last_retry_cause;
    detail::PgWireCounters     v3_last_commit_spent{};
    mutable detail::postgres_v3::PostgresOrdinalCache v3_ordinal_cache;

    [[nodiscard]] bool is_v3_format() const noexcept {
        return options.write_format == detail::postgres_v3::schema::kV3WriteFormat;
    }

    std::optional<std::vector<ProgramPublicationMemberResult>> compare_publish_batch_v3(
        std::vector<ProgramPublicationCall>& calls);
    std::optional<std::vector<ProgramPublicationMemberResult>> compare_publish_batch_v3_prepared(
        std::vector<detail::PreparedPublicationCall>& prepared);
    std::optional<ProgramPublicationMemberResult> compare_publish_v3_prepared_single(
        detail::PreparedPublicationCall& prepared);
    template <typename Item, typename CallOfFn, typename AcquireVouchedFn>
    std::optional<std::vector<ProgramPublicationMemberResult>> compare_publish_batch_v3_impl(
        std::vector<Item>& items, CallOfFn&& call_of, AcquireVouchedFn&& acquire_vouched);

    void install_reset_handler(PoolSlot& slot) noexcept {
        if (!slot.connection) return;
        PoolSlot* const slot_ptr = &slot;
        Impl* const     self     = this;
        detail::set_pg_connection_reset_handler(
            slot_ptr->connection, [self, slot_ptr]() noexcept {
                apply_v3_session_tuning(slot_ptr->connection);
                const SessionIdentity updated = read_session_identity(slot_ptr->connection);
                slot_ptr->session_identity    = updated;
                const int pid =
                    updated.pid > 0 ? updated.pid
                                    : (PQstatus(slot_ptr->connection) == CONNECTION_OK ? PQbackendPID(slot_ptr->connection)
                                                                                       : 0);
                slot_ptr->backend_pid.store(pid, std::memory_order_relaxed);
                if (slot_ptr->index == 0) {
                    std::lock_guard stats_lock(self->stats_mutex);
                    self->primary_session_identity = updated;
                }
            });
    }

    void reset_slot_connection(PoolSlot& slot) noexcept {
        reset_connection(slot.connection, &slot.session_identity);
        apply_v3_session_tuning(slot.connection);
        const int pid = (slot.connection && PQstatus(slot.connection) == CONNECTION_OK)
                            ? (slot.session_identity.pid > 0 ? slot.session_identity.pid : PQbackendPID(slot.connection))
                            : 0;
        slot.backend_pid.store(pid, std::memory_order_relaxed);
        if (slot.index == 0) {
            std::lock_guard stats_lock(stats_mutex);
            primary_session_identity = slot.session_identity;
        }
    }

    std::unique_ptr<PoolSlot> open_pooled_slot(
        std::size_t index, const detail::record_v3::Configuration& cfg,
        const std::optional<detail::postgres_v3::BootstrapV3Result>& boot,
        const std::shared_ptr<detail::memory_v3::SharedV3CodecCache>& cache) {
        auto slot        = std::make_unique<PoolSlot>(index);
        slot->connection = PQconnectdb(connection_string.c_str());
        if (!slot->connection || PQstatus(slot->connection) != CONNECTION_OK) {
            const auto* detail_msg = slot->connection ? PQerrorMessage(slot->connection) : nullptr;
            std::string message    = "PostgreSQL Program transition pooled connection failed";
            if (detail_msg && *detail_msg) message += ": " + std::string(detail_msg);
            throw std::runtime_error(std::move(message));
        }
        apply_v3_session_tuning(slot->connection);
        install_reset_handler(*slot);
        slot->counters = detail::connection_counters_ptr(slot->connection);
        detail::postgres_v3::enable_v3_prepared_statements(slot->connection);
        slot->session_identity = read_session_identity(slot->connection);
        if (is_v3_format()) {
            detail::postgres_v3::prewarm_v3_prepared_statements(slot->connection);
        }
        slot->backend_pid.store(
            slot->session_identity.pid > 0 ? slot->session_identity.pid : PQbackendPID(slot->connection),
            std::memory_order_relaxed);
        if (boot) {
            slot->v3_codec =
                std::make_unique<detail::postgres_v3::PostgresV3Codec>(slot->connection, cfg, *boot, cache);
        } else {
            slot->v3_codec = std::make_unique<detail::postgres_v3::PostgresV3Codec>(
                slot->connection, cfg, detail::memory_v3::checked_kept_scope_options(cfg), pipeline_enabled, cache);
        }
        slot->v3_layout = std::make_unique<detail::postgres_v3::PostgresLayoutSource>(
            slot->connection, slot->v3_codec->layout_serial(), pipeline_enabled);
        slot->open_transition_statements = detail::transition_statements_of(slot->counters);
        slot->open_pipeline_syncs        = detail::wire_counters_of(slot->counters).pipeline_syncs;
        return slot;
    }

    void release_slot(PoolSlot* slot) noexcept {
        if (!slot) return;
        slot->active_seed = nullptr;
        const int  pid    = (slot->connection && PQstatus(slot->connection) == CONNECTION_OK)
                                ? PQbackendPID(slot->connection)
                                : 0;
        slot->backend_pid.store(pid, std::memory_order_relaxed);
        if (slot->index == 0 && pid > 0 && slot->session_identity.pid == pid) {
            std::lock_guard stats_lock(stats_mutex);
            primary_session_identity = slot->session_identity;
        }
        {
            std::lock_guard lock(pool_mutex);
            slot->last_scope_stats = slot->v3_codec ? slot->v3_codec->scope_stats() : detail::memory_v3::ScopeStats{};
            slot->in_use           = false;
        }
        pool_cv.notify_all();
    }

    SlotLease acquire_slot(bool pin_primary = false) const {
        return const_cast<Impl*>(this)->acquire_slot_mut(pin_primary);
    }

    SlotLease acquire_slot_mut(bool pin_primary = false) {
        check_process();
        std::unique_lock lock(pool_mutex);
        for (;;) {
            pool_cv.wait(lock, [&] { return !pool_draining; });
            if (pool.empty()) throw std::runtime_error("PostgreSQL transition store has no open connections");
            if (pin_primary) {
                if (!pool[0]->in_use) {
                    pool[0]->in_use = true;
                    return SlotLease(*this, pool[0].get());
                }
                pool_cv.wait(lock, [&] { return !pool_draining && !pool[0]->in_use; });
                continue;
            }
            for (const auto& candidate : pool) {
                if (!candidate->in_use) {
                    candidate->in_use = true;
                    return SlotLease(*this, candidate.get());
                }
            }
            if (pool.size() + opening_slots < max_pool_size) {
                const std::size_t                      new_idx = pool.size() + opening_slots;
                const detail::record_v3::Configuration cfg     = v3_codec_config;
                const auto                             boot    = v3_bootstrap;
                const auto                             cache   = shared_v3_cache;
                ++opening_slots;
                lock.unlock();
                std::unique_ptr<PoolSlot> opened;
                try {
                    opened = open_pooled_slot(new_idx, cfg, boot, cache);
                } catch (...) {
                    lock.lock();
                    --opening_slots;
                    pool_cv.notify_all();
                    if (!pool.empty()) {
                        pool_cv.wait(lock, [&] {
                            return pool_draining ||
                                   std::any_of(pool.begin(), pool.end(), [](const auto& s) { return !s->in_use; });
                        });
                        continue;
                    }
                    throw;
                }
                lock.lock();
                --opening_slots;
                if (opened) {
                    opened->index  = pool.size();
                    opened->in_use = true;
                    PoolSlot* const raw = opened.get();
                    pool.push_back(std::move(opened));
                    pool_cv.notify_all();
                    return SlotLease(*this, raw);
                }
                pool_cv.notify_all();
                continue;
            }
            pool_cv.wait(lock, [&] {
                if (pool_draining) return true;
                if (std::any_of(pool.begin(), pool.end(), [](const auto& s) { return !s->in_use; })) return true;
                return pool.size() + opening_slots < max_pool_size;
            });
        }
    }

    void retire_slot_counters_locked(const PoolSlot& s) noexcept {
        if (s.counters) {
            const auto wc = detail::wire_counters_of(s.counters);
            retired_wire_counters.statements += wc.statements;
            retired_wire_counters.round_trips += wc.round_trips;
            retired_wire_counters.pipeline_syncs += wc.pipeline_syncs;
            retired_transition_statements +=
                detail::transition_statements_of(s.counters) - s.open_transition_statements;
            retired_pipeline_syncs += wc.pipeline_syncs - s.open_pipeline_syncs;
        }
        if (s.v3_layout) retired_replay_fetches += s.v3_layout->replay_fetch_statements();
    }

    void reconfigure_v3_codec(const detail::record_v3::Configuration& configuration) {
        std::unique_lock lock(pool_mutex);
        pool_cv.wait(lock, [&] {
            return !pool_draining && opening_slots == 0 &&
                   std::all_of(pool.begin(), pool.end(), [](const auto& s) { return !s->in_use; });
        });
        if (pool.empty() || !pool[0]->v3_codec) return;
        pool_draining = true;
        struct DrainGuard {
            Impl& impl;
            std::unique_lock<std::mutex>& lk;
            ~DrainGuard() {
                if (!lk.owns_lock()) lk.lock();
                impl.pool_draining = false;
                impl.pool_cv.notify_all();
            }
        } const drain_guard{*this, lock};
        std::vector<std::unique_ptr<PoolSlot>> retired;
        for (std::size_t i = 1; i < pool.size(); ++i) {
            retire_slot_counters_locked(*pool[i]);
            retired.push_back(std::move(pool[i]));
        }
        pool.resize(1);
        PoolSlot* const primary = pool[0].get();
        lock.unlock();
        retired.clear();
        auto fresh_cache = std::make_shared<detail::memory_v3::SharedV3CodecCache>(
            detail::memory_v3::checked_kept_scope_options(configuration));
        auto fresh_codec = std::make_unique<detail::postgres_v3::PostgresV3Codec>(
            primary->connection, configuration,
            detail::memory_v3::checked_kept_scope_options(configuration), pipeline_enabled, fresh_cache);
        lock.lock();
        v3_codec_config = configuration;
        if (shared_v3_cache) {
            shared_v3_cache->drop_kept_scopes();
            add_scope_stats(retired_scope_stats, shared_v3_cache->scope_stats());
        }
        shared_v3_cache           = std::move(fresh_cache);
        primary->v3_codec         = std::move(fresh_codec);
        primary->last_scope_stats = primary->v3_codec->scope_stats();
        if (v3_bootstrap) {
            v3_bootstrap->profiles         = primary->v3_codec->profiles();
            v3_bootstrap->write_profile_id = primary->v3_codec->write_profile_id();
        }
    }

    void record_committed_ordinals(const detail::postgres_v3::PostgresCommittedOrdinals&      ordinals,
                                   const std::vector<std::pair<std::uint64_t, std::uint64_t>>& assigned_run_lineages) {
        v3_ordinal_cache.record_committed(ordinals, assigned_run_lineages);
    }

    /// Writes of the binary layout. Each holds a pooled connection for the whole call.
    using V3Evaluation = std::function<std::optional<ProgramTransitionPublishResult>(
        detail::memory_v3::V3Reads&, const detail::memory_v3::V3Reader&)>;
    ProgramTransitionPublishResult publish_v3(std::string_view owner_scope, std::string_view expected_journal_head,
                                              std::uint64_t                        expected_fence,
                                              const ProgramTransitionPublication&  publication,
                                              const ProgramGraphSafePointEvidence* safe_point_evidence,
                                              const GraphMigrationCapsule*         safe_point_capsule,
                                              const ProgramExecutionLease*         expected_lease,
                                              const ProgramExecutionLease*   next_lease,
                                              detail::record_v3::VouchedText* prepped_vouched = nullptr);
    ProgramTransitionPublishResult takeover_v3(std::string_view owner_scope, std::string_view run_id,
                                               std::string_view expected_journal_head, std::uint64_t expected_fence,
                                               const ProgramExecutionLease* expected_lease);
    template <class Planner>
    ProgramChildRelationOutcome relation_v3(std::string_view owner_scope, std::string_view parent_run_id,
                                            std::string_view child_run_id, std::uint64_t terminal_generation,
                                            std::string_view writer_run_id, Planner&& planner);
    template <class Answer, class Evaluate, class MakePlan, class Committed>
    Answer write_v3(PoolSlot& slot, std::string_view owner_scope, const detail::PublicationTestHooks* test_hooks,
                    const detail::postgres_v3::PostgresSeedRequest& seed_request, Evaluate&& evaluate,
                    MakePlan&& make_plan, Committed&& committed);
    void invalidate_caches_for_gc(std::string_view owner_scope) const {
        std::scoped_lock lock(cache_fence_mutex, pool_mutex);
        gc_invalidation_epoch.fetch_add(1, std::memory_order_acq_rel);
        run_record_cache.clear();
        own_heads.clear();
        generations.clear();
        v3_ordinal_cache.invalidate_owner(owner_scope);
        if (shared_v3_cache) {
            shared_v3_cache->drop_kept_scopes();
            const auto dropped_stats = shared_v3_cache->scope_stats();
            for (const auto& s : pool) {
                if (s && s->v3_codec) {
                    s->last_scope_stats = dropped_stats;
                }
            }
        }
    }
    [[nodiscard]] CacheEpochFence cache_fence(std::uint64_t expected_epoch) const noexcept {
        return {&cache_fence_mutex, &gc_invalidation_epoch, expected_epoch};
    }
    ProgramRunRecord cache_intern_run_record(std::string_view owner_scope, std::string_view run_id,
                                             ProgramRunRecord record, std::uint64_t expected_epoch) const {
        std::lock_guard cache_lock(cache_fence_mutex);
        if (gc_invalidation_epoch.load(std::memory_order_acquire) == expected_epoch) {
            return run_record_cache.intern(owner_scope, run_id, std::move(record));
        }
        run_record_cache.erase(owner_scope, run_id);
        return record;
    }
    ProgramRunRecord cache_parse_run_record(std::string_view owner_scope, std::string_view run_id,
                                            std::string_view stored_bytes, std::uint64_t expected_epoch) const {
        return parse_run_record(&run_record_cache, owner_scope, run_id, stored_bytes, cache_fence(expected_epoch));
    }
    ProgramTransitionGcResult collect_v3_garbage(std::string_view                           owner_scope,
                                                 const ProgramTransitionGcOptions&          options,
                                                 const detail::postgres_v3::PostgresV3GcHooks& hooks);
    ProgramTransitionLegacyReencodeResult reencode_finished_v2(std::string_view                           owner_scope,
                                                           const ProgramTransitionLegacyReencodeOptions& options);
    [[nodiscard]] detail::postgres_v3::StreamPresence write_presence(const PoolSlot&                slot,
                                                                     detail::record_v3::StreamKind kind,
                                                                     std::string_view              owner_scope,
                                                                     std::string_view              id) const {
        if (slot.active_seed) return slot.active_seed->presence(kind, id);
        switch (kind) {
            case detail::record_v3::StreamKind::Run:
                return detail::postgres_v3::run_stream_presence(slot.connection, owner_scope, id);
            case detail::record_v3::StreamKind::Lineage:
                return detail::postgres_v3::lineage_stream_presence(slot.connection, owner_scope, id);
            case detail::record_v3::StreamKind::Relation:
                return detail::postgres_v3::relation_stream_presence(slot.connection, owner_scope, id);
            case detail::record_v3::StreamKind::CoreThread:
                break;
        }
        throw std::invalid_argument("PostgreSQL v3 layout does not hold CoreThread streams");
    }
    /// Whether writes read their seed (off only in tests that compare both), and what their seeds missed.
    std::atomic<bool>          v3_seeding{true};
    std::atomic<std::uint64_t> v3_commit_refusals{0};  // commits refused and answered from the stored state
    std::atomic<std::uint64_t> v3_seed_misses{0};
    std::atomic<std::uint64_t> v3_history_reads{0};
    std::string                v3_last_seed_miss;
    /// A ref a write moves: the tuple it planned from (none: absent) and the tuple it writes.
    struct V3MovedRef {
        detail::record_v3::StreamKind              kind{};
        std::uint64_t                              subject = 0;
        std::optional<detail::memory_v3::RefTuple> before;
        detail::memory_v3::RefTuple                after;
    };
    enum class LostCommit : std::uint8_t { Stored, NotStored, Unknown, InProgress };
    LostCommit decide_lost_commit(PoolSlot& slot, std::string_view owner_scope, const SessionIdentity& old_session,
                                  const detail::PublicationTestHooks* test_hooks, const std::string& transaction_id,
                                  const std::vector<V3MovedRef>& moved,
                                  const std::vector<detail::record_v3::StoredSegment>& planned);
    /// Ends the old session of a lost COMMIT unless, in one statement's view, it waits for a synchronous standby (or
    /// one is configured); returns whether it was ended.
    bool end_session_unless_it_waits_for_standby(PGconn* conn, const SessionIdentity& old_session,
                                                 const detail::PublicationTestHooks* test_hooks);
    std::string        v3_last_lost_commit_status;
    std::atomic<bool>  last_recheck_ended_old_session{false};
    [[nodiscard]] std::shared_ptr<detail::PublicationTestHooks> current_hooks() const {
        std::lock_guard hook_lock(hooks_mutex);
        return hooks;
    }

    [[nodiscard]] bool should_pin_primary_for_write(const detail::PublicationTestHooks* test_hooks) const noexcept {
        return test_hooks != nullptr || !v3_seeding.load(std::memory_order_relaxed);
    }

    template <class Read>
    static auto invoke_v3_read(Read& read, const detail::memory_v3::V3Reader& reader, bool is_seeded) {
        if constexpr (std::is_invocable_v<Read&, const detail::memory_v3::V3Reader&, bool>) {
            return read(reader, is_seeded);
        } else {
            (void)is_seeded;
            return read(reader);
        }
    }

    /// A read of the binary layout: the frames it builds are kept only after the whole read (its last check included)
    /// returned, and a segment named under a profile this store has not read yet makes it read the profiles once more.
    template <class Read>
    auto read_v3(const PoolSlot& slot, Read& read, bool is_seeded = false,
                 std::optional<std::uint64_t> caller_epoch = std::nullopt) const {
        const std::uint64_t read_epoch =
            caller_epoch.value_or(gc_invalidation_epoch.load(std::memory_order_acquire));
        const auto attempt = [&] {
            detail::memory_v3::V3ReadKeepScope keeps(slot.v3_codec->read_env(true));
            const detail::memory_v3::V3Reader  reader(keeps.env(), *slot.v3_layout);
            auto                               result = invoke_v3_read(read, reader, is_seeded);
            {
                std::lock_guard cache_lock(cache_fence_mutex);
                if (gc_invalidation_epoch.load(std::memory_order_acquire) == read_epoch) {
                    keeps.commit();
                }
            }
            return result;
        };
        try {
            return attempt();
        } catch (const detail::record_v3::RecordV3Error& error) {
            if (error.code() != detail::record_v3::RecordV3ErrorCode::UnknownProfile) throw;
#if defined(NEOGRAPH_PROGRAM_TESTING)
            {
                const auto rh = snapshot_read_hooks();
                if (rh.before_read_again) rh.before_read_again();
            }
#endif
            slot.v3_codec->reload_profiles();
            return attempt();
        }
    }

    /// Under the v3 write format a stream is read from the layout that holds it. `presence` (in the read's one snapshot)
    /// names it; a stream of the binary layout is answered by `read`, and nothing is answered for one of the older layout
    /// or none, which the caller reads from the older tables. A stream held in both is refused (DualStreamLayout) unless
    /// it carries an immutable `from_v2` seeding flag (`V3Seeded`).
    template <class Presence, class Read>
    auto read_routed(PoolSlot& slot, Presence&& presence, Read&& read,
                     bool absent_in_both_is_absent = false) const
        -> std::optional<decltype(invoke_v3_read(read, std::declval<const detail::memory_v3::V3Reader&>(), false))> {
        using Result = decltype(invoke_v3_read(read, std::declval<const detail::memory_v3::V3Reader&>(), false));
        if (!slot.v3_codec) return std::nullopt;
        const std::uint64_t read_epoch = gc_invalidation_epoch.load(std::memory_order_acquire);
        auto                scope      = slot.v3_layout->open_read_scope();
        const auto          layout     = detail::postgres_v3::route_stream(presence(slot.connection));
        if (layout == detail::postgres_v3::PostgresStreamLayout::Absent && absent_in_both_is_absent) {
            if (scope) scope->finish();
            return std::optional<Result>(std::in_place);
        }
        if (!detail::postgres_v3::is_v3_layout(layout)) {
            if (scope) scope->finish();
            return std::nullopt;
        }
        auto result = read_v3(slot, read, layout == detail::postgres_v3::PostgresStreamLayout::V3Seeded, read_epoch);
        if (scope) scope->finish();
        return result;
    }

#if defined(NEOGRAPH_PROGRAM_TESTING)
    /// What a test runs inside the store's reads of the binary layout: statements sent right after the one that takes
    /// a read's snapshot, and what runs before a read is sent again.
    struct V3ReadHooks {
        std::vector<std::string> after_snapshot;
        std::function<void()>    before_read_again;
        /// The next read's pipeline does not leave pipeline mode (a fault: the connection stays as a failed exit from
        /// pipeline mode leaves it).
        bool fail_pipeline_leave = false;
    };
    V3ReadHooks        v3_read_hooks;
    [[nodiscard]] V3ReadHooks snapshot_read_hooks(bool consume_one_shot = false) const {
        std::lock_guard hook_lock(hooks_mutex);
        V3ReadHooks     copy = v3_read_hooks;
        if (consume_one_shot) const_cast<V3ReadHooks&>(v3_read_hooks).fail_pipeline_leave = false;
        return copy;
    }
    [[nodiscard]] bool should_pin_primary_for_read(const V3ReadHooks& h) const noexcept {
        return !h.after_snapshot.empty() || static_cast<bool>(h.before_read_again) || h.fail_pipeline_leave;
    }
#else
    struct EmptyReadHooks {};
    EmptyReadHooks     snapshot_read_hooks(bool = false) const noexcept { return {}; }
    [[nodiscard]] bool should_pin_primary_for_read(const EmptyReadHooks&) const noexcept { return false; }
#endif
    [[nodiscard]] SlotLease acquire_read_slot() const {
        check_process();
        return acquire_slot(should_pin_primary_for_read(snapshot_read_hooks()));
    }
    /// The reads' pipelines, how often a read was sent again, the lookups their rows did not hold, and the last one.
    mutable std::atomic<std::uint64_t> v3_read_pipelines{0};
    mutable std::atomic<std::uint64_t> v3_read_retries{0};
    mutable std::atomic<std::uint64_t> v3_read_misses{0};
    mutable std::string                v3_last_read_miss;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    /// When a test asks: what each read pipeline and each write's first batch sent, and the lookups made of a read's
    /// rows; and reads that ask for everything a read can ask for (a test's reference).
    std::atomic<bool>                                         v3_record_reads{false};
    std::atomic<bool>                                         v3_reads_ask_for_everything{false};
    mutable std::vector<detail::postgres_v3::PostgresSeedLog> v3_read_log;
    std::vector<detail::postgres_v3::PostgresSeedLog>         v3_write_seed_log;
#endif

    template <class Presence, class Read>
    auto read_seeded(PoolSlot& slot, std::string_view owner_scope, const detail::postgres_v3::PostgresReadRequest& request,
                     detail::record_v3::StreamKind kind, std::string_view id, Presence&& presence, Read&& read) const
        -> std::optional<decltype(invoke_v3_read(read, std::declval<const detail::memory_v3::V3Reader&>(), false))> {
        using detail::postgres_v3::PostgresReadForm;
        using Result = decltype(invoke_v3_read(read, std::declval<const detail::memory_v3::V3Reader&>(), false));
        if (!slot.v3_codec) return std::nullopt;
        if (!is_clean_idle_connection(slot.connection)) {
            return read_routed(slot, std::forward<Presence>(presence), std::forward<Read>(read),
                               request.absent_in_both_is_absent);
        }
#if defined(NEOGRAPH_PROGRAM_TESTING)
        auto read_hooks = snapshot_read_hooks(true);
#endif
        PostgresReadForm                          form                = request.walks_history ? PostgresReadForm::Open : PostgresReadForm::Closed;
        detail::postgres_v3::PostgresReadWidening widen;
        bool                                      profiles_read_again = false;
        bool                                      widened             = false;
        for (;;) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
            if (read_hooks.before_read_again && (widened || profiles_read_again)) read_hooks.before_read_again();
#endif
            detail::postgres_v3::PostgresSeededLayout seed(*slot.v3_layout, std::string(owner_scope));
#if defined(NEOGRAPH_PROGRAM_TESTING)
            const bool record_reads = v3_record_reads.load(std::memory_order_relaxed);
            if (record_reads) detail::postgres_v3::PostgresSeededLayoutTestAccess::record(seed, true);
            struct LogAttempt {
                const Impl&                                      impl;
                bool                                             enabled;
                const detail::postgres_v3::PostgresSeededLayout& seed;
                ~LogAttempt() {
                    if (!enabled) return;
                    try {
                        auto            entry = detail::postgres_v3::PostgresSeededLayoutTestAccess::log_of(seed);
                        std::lock_guard stats_lock(impl.stats_mutex);
                        impl.v3_read_log.push_back(std::move(entry));
                    } catch (...) {
                    }
                }
            } const log_attempt{*this, record_reads, seed};
            const detail::postgres_v3::PostgresReadRequest asked_for_everything =
                v3_reads_ask_for_everything.load(std::memory_order_relaxed)
                    ? detail::postgres_v3::ask_for_everything(request)
                    : request;
            const detail::postgres_v3::PostgresReadRequest& asked = asked_for_everything;
#else
            const detail::postgres_v3::PostgresReadRequest& asked = request;
#endif
            const std::uint64_t read_epoch = gc_invalidation_epoch.load(std::memory_order_acquire);
            ReadTransaction     transaction(slot.connection, form == PostgresReadForm::Open);
#if defined(NEOGRAPH_PROGRAM_TESTING)
            seed.read_snapshot(slot.connection, *slot.v3_codec, asked, form, widen, pipeline_enabled,
                               read_hooks.after_snapshot, &read_hooks.fail_pipeline_leave);
#else
            seed.read_snapshot(slot.connection, *slot.v3_codec, asked, form, widen, pipeline_enabled);
#endif
            v3_read_pipelines.fetch_add(1, std::memory_order_relaxed);
            const auto layout = detail::postgres_v3::route_stream(seed.presence(kind, id));
            if (layout == detail::postgres_v3::PostgresStreamLayout::Absent && request.absent_in_both_is_absent) {
                transaction.finish();
                return std::optional<Result>(std::in_place);
            }
            if (!detail::postgres_v3::is_v3_layout(layout)) {
                transaction.finish();
                return std::nullopt;
            }
            seed.validate_loaded_presences();
            constexpr bool takes_seeded = std::is_invocable_v<Read&, const detail::memory_v3::V3Reader&, bool>;
            const bool     is_seeded    = (layout == detail::postgres_v3::PostgresStreamLayout::V3Seeded);
            if constexpr (takes_seeded) {
                if (is_seeded && form == PostgresReadForm::Closed) {
                    transaction.finish();
                    form = PostgresReadForm::Open;
                    v3_read_retries.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            }
            try {
                detail::memory_v3::V3ReadKeepScope keeps(slot.v3_codec->read_env(true));
                const detail::memory_v3::V3Reader  reader(keeps.env(), seed);
                auto                               result = invoke_v3_read(read, reader, is_seeded);
                transaction.finish();
                {
                    std::lock_guard cache_lock(cache_fence_mutex);
                    if (gc_invalidation_epoch.load(std::memory_order_acquire) == read_epoch) {
                        keeps.commit();
                    }
                }
                v3_read_misses.fetch_add(seed.misses(), std::memory_order_relaxed);
                return result;
            } catch (const detail::postgres_v3::PostgresReadMiss&) {
                v3_read_misses.fetch_add(seed.misses(), std::memory_order_relaxed);
                {
                    std::lock_guard stats_lock(stats_mutex);
                    v3_last_read_miss = seed.last_miss();
                }
                widen   = seed.widening(*slot.v3_codec);
                form    = (widened || widen.open) ? PostgresReadForm::Open : PostgresReadForm::Closed;
                widened = true;
                v3_read_retries.fetch_add(1, std::memory_order_relaxed);
            } catch (const detail::record_v3::RecordV3Error& error) {
                if (error.code() != detail::record_v3::RecordV3ErrorCode::UnknownProfile || profiles_read_again) throw;
                profiles_read_again = true;
                v3_read_retries.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    struct ValidatedAttempt {
        detail::transition::TransitionVerdict verdict = detail::transition::TransitionVerdict::Conflict;
        std::optional<StoredHead>             current;
        detail::transition::TransitionPlan    plan;
    };

    ValidatedAttempt read_and_validate_sequential(
        PoolSlot& slot, const PublishArgs& call, const std::string& run_id,
        const std::optional<detail::OwnHeadHints::HintAndVouched>& previous_entry,
        std::uint64_t write_epoch, detail::PublicationTestHooks* test_hooks);
    ValidatedAttempt read_and_validate_batched(
        PoolSlot& slot, const PublishArgs& call, const std::string& run_id,
        const std::optional<detail::OwnHeadHints::HintAndVouched>& previous_entry,
        std::uint64_t write_epoch, detail::PublicationTestHooks* test_hooks);
    std::optional<ProgramTransitionPublishResult> recheck_after_lost_commit(
        PoolSlot& slot, const PublishArgs& call, const std::string& run_id, const std::string& run_record_bytes,
        std::optional<detail::OwnHeadHints::HintAndVouched>& previous_entry, bool run_existed,
        SessionIdentity old_session, std::uint64_t write_epoch, detail::PublicationTestHooks* test_hooks);

    struct BatchedAttemptOutcome {
        std::optional<ProgramTransitionPublishResult> result;
        bool                                          retry_without_consuming_replan = false;
    };

    ProgramTransitionPublishResult publish_sequential(const PublishArgs& call);
    ProgramTransitionPublishResult publish_batched(const PublishArgs& call);
    BatchedAttemptOutcome          publish_batched_attempt(
        const PublishArgs& call, const std::string& run_id,
        std::optional<detail::OwnHeadHints::HintAndVouched>& previous_entry);
    void note_published(const PublishArgs& call, const std::string& run_id, const std::string& run_record_bytes,
                        std::optional<detail::OwnHeadHints::HintAndVouched> previous_entry, bool run_existed,
                        std::uint64_t write_epoch);
};

std::int64_t PostgreSQLProgramTransitionStore::default_write_format() noexcept {
    return static_cast<std::int64_t>(detail::record_v3::schema_data().configuration.write_format);
}

PostgreSQLProgramTransitionStore::PostgreSQLProgramTransitionStore(std::string connection_string)
    : PostgreSQLProgramTransitionStore(std::move(connection_string), Options{}) {}

PostgreSQLProgramTransitionStore::PostgreSQLProgramTransitionStore(std::string connection_string,
                                                                   Options     options)
    : impl_(std::make_unique<Impl>(std::move(connection_string), options)) {
    if (impl_->connection_string.empty())
        throw std::invalid_argument("PostgreSQL Program transition connection string is empty");
    if (!detail::record_v3::is_allowed_write_format(options.write_format)) {
        throw detail::postgres_v3::PostgresV3Error(
            detail::postgres_v3::PostgresV3ErrorReason::InvalidWriteFormat,
            "Unsupported PostgreSQL ProgramTransitionStore write_format: " +
                std::to_string(options.write_format));
    }
    impl_->coordination_key = "postgres-transition:" +
        std::to_string(std::hash<std::string>{}(impl_->connection_string));
    auto slot0 = std::make_unique<Impl::PoolSlot>(0);
    slot0->connection = PQconnectdb(impl_->connection_string.c_str());
    if (!slot0->connection || PQstatus(slot0->connection) != CONNECTION_OK) {
        const auto* detail_msg = slot0->connection ? PQerrorMessage(slot0->connection) : nullptr;
        std::string message    = "PostgreSQL Program transition connection failed";
        if (detail_msg && *detail_msg) message += ": " + std::string(detail_msg);
        throw std::runtime_error(std::move(message));
    }
    apply_v3_session_tuning(slot0->connection);
    impl_->install_reset_handler(*slot0);
    slot0->counters = detail::connection_counters_ptr(slot0->connection);
    detail::postgres_v3::enable_v3_prepared_statements(slot0->connection);
    const auto wire_start = detail::wire_counters_of(slot0->counters);
    if (options.write_format == detail::postgres_v3::schema::kV3WriteFormat) {
        impl_->v3_bootstrap = detail::postgres_v3::ensure_v3_schema(
            slot0->connection, impl_->v3_codec_config, true, impl_->pipeline_enabled);
        slot0->v3_codec = std::make_unique<detail::postgres_v3::PostgresV3Codec>(
            slot0->connection, impl_->v3_codec_config, *impl_->v3_bootstrap, impl_->shared_v3_cache);
        slot0->v3_layout = std::make_unique<detail::postgres_v3::PostgresLayoutSource>(
            slot0->connection, slot0->v3_codec->layout_serial(), impl_->pipeline_enabled);
        open_legacy_v2_connection(slot0->connection, &slot0->session_identity, false, true);
        impl_->v3_stored_write_format.store(impl_->v3_bootstrap->stored_write_format, std::memory_order_relaxed);
    } else {
        auto inspected = detail::postgres_v3::inspect_open_schema_for_older_format(
            slot0->connection, impl_->v3_codec_config, impl_->pipeline_enabled);
        impl_->v3_bootstrap = std::move(inspected.v3_bootstrap);
        open_legacy_v2_connection(slot0->connection, &slot0->session_identity, inspected.legacy_v2_complete,
                                  impl_->v3_bootstrap.has_value() && !inspected.v2_v3_stream_guard_complete);
    }
    slot0->last_scope_stats = slot0->v3_codec ? slot0->v3_codec->scope_stats() : detail::memory_v3::ScopeStats{};
    const int pid0 = slot0->session_identity.pid > 0
                         ? slot0->session_identity.pid
                         : (PQstatus(slot0->connection) == CONNECTION_OK ? PQbackendPID(slot0->connection) : 0);
    slot0->backend_pid.store(pid0, std::memory_order_relaxed);
    impl_->primary_session_identity    = slot0->session_identity;
    impl_->open_wire_counters          = detail::wire_counters_of(slot0->counters) - wire_start;
    if (impl_->is_v3_format()) {
        detail::postgres_v3::prewarm_v3_prepared_statements(slot0->connection);
    }
    slot0->open_transition_statements  = detail::transition_statements_of(slot0->counters);
    slot0->open_pipeline_syncs         = detail::wire_counters_of(slot0->counters).pipeline_syncs;
    impl_->pool.push_back(std::move(slot0));
}

PostgreSQLProgramTransitionStore::PostgreSQLProgramTransitionStore(
    PostgreSQLProgramTransitionStore&&) noexcept = default;

PostgreSQLProgramTransitionStore& PostgreSQLProgramTransitionStore::operator=(
    PostgreSQLProgramTransitionStore&& other) noexcept {
    if (this != &other) {
        neograph::detail::release_if_inherited(impl_);
        impl_ = std::move(other.impl_);
    }
    return *this;
}

PostgreSQLProgramTransitionStore::~PostgreSQLProgramTransitionStore() {
    neograph::detail::release_if_inherited(impl_);
}

bool PostgreSQLProgramTransitionStore::offloads() const noexcept {
    return impl_ && !impl_->opened.inherited();
}

std::string PostgreSQLProgramTransitionStore::process_coordination_key() const {
    return impl_ ? impl_->coordination_key : std::string{};
}

std::optional<ProgramOwnHeadHint> PostgreSQLProgramTransitionStore::own_head_hint(
    std::string_view owner_scope, std::string_view run_id) const {
    if (!impl_) return std::nullopt;
    impl_->check_process();
    return impl_->own_heads.get(owner_scope, run_id);
}

void PostgreSQLProgramTransitionStore::forget_own_head(std::string_view owner_scope,
                                                       std::string_view run_id) const noexcept {
    if (!impl_ || impl_->opened.inherited()) return;
    impl_->own_heads.erase(owner_scope, run_id);
}

namespace {

auto run_presence(std::string_view owner, std::string_view run_id) {
    return [owner, run_id](PGconn* connection) {
        return detail::postgres_v3::run_stream_presence(connection, owner, run_id);
    };
}
auto lineage_presence(std::string_view owner, std::string_view lineage_id) {
    return [owner, lineage_id](PGconn* connection) {
        return detail::postgres_v3::lineage_stream_presence(connection, owner, lineage_id);
    };
}
auto relation_presence(std::string_view owner, std::string_view parent_run_id) {
    return [owner, parent_run_id](PGconn* connection) {
        return detail::postgres_v3::relation_stream_presence(connection, owner, parent_run_id);
    };
}

// What each read of the binary layout reads in its pipeline (`PostgresReadRequest`), by the ids the call names. A
// read that walks a stream's history (events, effects, contexts, hooks, syntheses, capsules, older lineage heads)
// starts in the open form: its segments are not in a window a statement can name ahead.
// A run's read: its reader decodes segments of the run (the head, the first, the lease's, the latest command's, or the
// ones its walk reaches), so it asks for the run's index rows and the generation list of the run's lineage.
detail::postgres_v3::PostgresReadRequest run_read(std::string_view run_id, bool walks_history = false) {
    detail::postgres_v3::PostgresReadRequest request;
    request.runs.emplace_back(run_id);
    request.run_index_rows.emplace_back(run_id);
    request.run_lineage_generations.emplace_back(run_id);
    request.walks_history = walks_history;
    return request;
}
// The same request, for a read whose older-layout read looks only into the head table the presence column tests (or a
// table bound to it by a foreign key): absent in both layouts in the read's snapshot is its answer.
detail::postgres_v3::PostgresReadRequest absent_in_both_is_absent(detail::postgres_v3::PostgresReadRequest request) {
    request.absent_in_both_is_absent = true;
    return request;
}
// The read of a run's lineage: its reader reads the run's ref and the lineage it names, and decodes the lineage's head
// segment, never a segment of the run: it asks for the generation list of the lineage, not for the run's index rows.
detail::postgres_v3::PostgresReadRequest run_lineage_read(std::string_view run_id) {
    detail::postgres_v3::PostgresReadRequest request;
    request.runs.emplace_back(run_id);
    request.run_lineage_generations.emplace_back(run_id);
    request.run_lineages.emplace_back(run_id);
    return request;
}
detail::postgres_v3::PostgresReadRequest lineage_read(std::string_view lineage_id, bool walks_history = false) {
    detail::postgres_v3::PostgresReadRequest request;
    request.lineages.emplace_back(lineage_id);
    request.walks_history = walks_history;
    return request;
}
detail::postgres_v3::PostgresReadRequest generation_read(std::string_view lineage_id, std::uint64_t generation,
                                                         bool walks_history = false) {
    detail::postgres_v3::PostgresReadRequest request;
    request.generations.push_back({std::string(lineage_id), generation});
    request.walks_history = walks_history;
    return request;
}
detail::postgres_v3::PostgresReadRequest relation_head_read(std::string_view parent_run_id) {
    detail::postgres_v3::PostgresReadRequest request;
    request.relation_heads.emplace_back(parent_run_id);
    return request;
}
detail::postgres_v3::PostgresReadRequest relation_row_read(std::string_view parent_run_id, std::string_view child_run_id) {
    detail::postgres_v3::PostgresReadRequest request;
    request.relation_rows.push_back({std::string(parent_run_id), std::string(child_run_id)});
    return request;
}

}  // namespace

std::optional<ProgramRunPublicationHead>
PostgreSQLProgramTransitionStore::load_run_publication_head_sync(std::string_view owner,
                                                           std::string_view run_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadRunPublicationHead);
    auto                lease      = impl_->acquire_read_slot();
    auto&               slot       = lease.slot();
    const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
    if (auto v3 = impl_->read_seeded(slot, owner, absent_in_both_is_absent(run_read(run_id)), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner, run_id), [&](const detail::memory_v3::V3Reader& r) {
            return r.run_publication_head(owner, run_id);
        })) {
        if (!*v3) {
            impl_->run_record_cache.erase(owner, run_id);
        } else {
            (*v3)->run_record = impl_->cache_intern_run_record(owner, run_id, std::move((*v3)->run_record), read_epoch);
        }
        return std::move(*v3);
    }
    auto rows = exec_params(slot.connection,
        "SELECT run_record_bytes, journal_record_bytes FROM neograph_program_transition_run_heads_v2 "
        "WHERE owner_scope = $1 AND run_id = $2", {std::string(owner), std::string(run_id)});
    if (PQntuples(rows.get()) == 0) {
        impl_->run_record_cache.erase(owner, run_id);
        return std::nullopt;
    }
    if (PQntuples(rows.get()) != 1 || PQnfields(rows.get()) != 2)
        throw std::invalid_argument("Stored PostgreSQL run publication head shape is invalid");
    ProgramRunPublicationHead head{
        impl_->cache_parse_run_record(owner, run_id, row_text(rows, 0, 0), read_epoch),
        ProgramJournalRecord::parse(row_text(rows, 0, 1))};
    detail::validate_run_publication_head(head.run_record, head.journal_record, owner, run_id);
    return head;
}

std::optional<ProgramCommandPublicationHead>
PostgreSQLProgramTransitionStore::load_command_publication_head_sync(std::string_view owner,
                                                               std::string_view run_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadCommandPublicationHead);
    auto                lease      = impl_->acquire_read_slot();
    auto&               slot       = lease.slot();
    const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
    if (auto v3 = impl_->read_seeded(
            slot, owner, absent_in_both_is_absent(run_read(run_id)), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner, run_id), [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                auto head = r.command_publication_head(owner, run_id);
                if (is_seeded && head && !head->latest_command) {
                    if (auto cmd = load_latest_javascript_command(slot.connection, owner, run_id)) {
                        head->latest_command = std::move(cmd);
                        detail::validate_command_publication_head(*head, owner, run_id);
                    }
                }
                return head;
            })) {
        if (!*v3) {
            impl_->run_record_cache.erase(owner, run_id);
        } else {
            (*v3)->run_record = impl_->cache_intern_run_record(owner, run_id, std::move((*v3)->run_record), read_epoch);
        }
        return std::move(*v3);
    }
    auto rows = exec_params(slot.connection,
        "SELECT h.run_record_bytes, h.journal_record_bytes, c.sequence, c.coordinate_id, "
        "c.canonical_bytes FROM neograph_program_transition_run_heads_v2 h "
        "LEFT JOIN neograph_program_transition_javascript_command_log_v2 c "
        "ON c.owner_scope = h.owner_scope AND c.run_id = h.run_id AND c.sequence = "
        "(SELECT MAX(t.sequence) FROM neograph_program_transition_javascript_command_log_v2 t "
        "WHERE t.owner_scope = h.owner_scope AND t.run_id = h.run_id) "
        "WHERE h.owner_scope = $1 AND h.run_id = $2", {std::string(owner), std::string(run_id)});
    if (PQntuples(rows.get()) == 0) {
        impl_->run_record_cache.erase(owner, run_id);
        return std::nullopt;
    }
    if (PQntuples(rows.get()) != 1 || PQnfields(rows.get()) != 5)
        throw std::invalid_argument("Stored PostgreSQL command publication head shape is invalid");
    ProgramCommandPublicationHead head{
        impl_->cache_parse_run_record(owner, run_id, row_text(rows, 0, 0), read_epoch),
        ProgramJournalRecord::parse(row_text(rows, 0, 1)), std::nullopt};
    if (!PQgetisnull(rows.get(), 0, 2)) {
        head.latest_command = ProgramJavaScriptCommandJournalEntry::parse(row_text(rows, 0, 4));
        if (head.latest_command->sequence() != parse_u64(row_text(rows, 0, 2), "command sequence") ||
            head.latest_command->coordinate_id() != row_text(rows, 0, 3)) {
            throw std::invalid_argument("Stored PostgreSQL command publication head is corrupt");
        }
    }
    detail::validate_command_publication_head(head, owner, run_id);
    return head;
}

std::optional<ProgramRunRecord> PostgreSQLProgramTransitionStore::load_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::Load);
    auto                lease      = impl_->acquire_read_slot();
    auto&               slot       = lease.slot();
    const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
    if (auto v3 = impl_->read_seeded(slot, owner_scope, absent_in_both_is_absent(run_read(run_id)), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner_scope, run_id), [&](const detail::memory_v3::V3Reader& r) {
            return r.run(owner_scope, run_id);
        })) {
        if (!*v3) {
            impl_->run_record_cache.erase(owner_scope, run_id);
        } else {
            **v3 = impl_->cache_intern_run_record(owner_scope, run_id, std::move(**v3), read_epoch);
        }
        return std::move(*v3);
    }
    return load_head_run_record(slot.connection, owner_scope, run_id, &impl_->run_record_cache,
                                impl_->cache_fence(read_epoch));
}

std::optional<ProgramJournalRecord> PostgreSQLProgramTransitionStore::latest_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::Latest);
    auto                lease      = impl_->acquire_read_slot();
    auto&               slot       = lease.slot();
    const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
    if (auto v3 = impl_->read_seeded(slot, owner_scope, absent_in_both_is_absent(run_read(run_id)), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner_scope, run_id), [&](const detail::memory_v3::V3Reader& r) {
            return r.latest(owner_scope, run_id);
        })) {
        return std::move(*v3);
    }
    return load_head_journal_record(slot.connection, owner_scope, run_id, &impl_->run_record_cache,
                                    impl_->cache_fence(read_epoch));
}

std::vector<ProgramEvent> PostgreSQLProgramTransitionStore::load_events_sync(
    std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadEvents);
    auto                lease      = impl_->acquire_read_slot();
    auto&               slot       = lease.slot();
    const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
    if (auto v3 = impl_->read_seeded(
            slot, owner_scope, run_read(run_id, true), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner_scope, run_id), [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                if (!is_seeded) return r.events(owner_scope, run_id, after_sequence);
                return splice_pg_seeded_counted_tail<ProgramEvent>(
                    after_sequence, detail::memory_v3::HistoryReason::EventSequence, "event",
                    [&] { return r.events_with_boundary(owner_scope, run_id, after_sequence); },
                    [&] {
                        return load_head_run_record(slot.connection, owner_scope, run_id,
                                                    &impl_->run_record_cache, impl_->cache_fence(read_epoch));
                    },
                    [](const ProgramRunRecord& rec) { return rec.event_sequence(); },
                    [&] { return load_v2_events_after(slot.connection, owner_scope, run_id, after_sequence); },
                    [](const ProgramEvent& ev) { return ev.sequence; });
            })) {
        return std::move(*v3);
    }
    return load_v2_events_after(slot.connection, owner_scope, run_id, after_sequence);
}

std::vector<ProgramEffectOutboxEntry> PostgreSQLProgramTransitionStore::load_effects_sync(
    std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadEffects);
    auto                lease      = impl_->acquire_read_slot();
    auto&               slot       = lease.slot();
    const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
    if (auto v3 = impl_->read_seeded(
            slot, owner_scope, run_read(run_id, true), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner_scope, run_id), [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                if (!is_seeded) return r.effects(owner_scope, run_id, after_sequence);
                return splice_pg_seeded_counted_tail<ProgramEffectOutboxEntry>(
                    after_sequence, detail::memory_v3::HistoryReason::EffectSequence, "effect",
                    [&] { return r.effects_with_boundary(owner_scope, run_id, after_sequence); },
                    [&] {
                        return load_head_run_record(slot.connection, owner_scope, run_id,
                                                    &impl_->run_record_cache, impl_->cache_fence(read_epoch));
                    },
                    [](const ProgramRunRecord& rec) { return rec.effect_sequence(); },
                    [&] { return load_v2_effects_after(slot.connection, owner_scope, run_id, after_sequence); },
                    [](const ProgramEffectOutboxEntry& eff) { return eff.sequence(); });
            })) {
        return std::move(*v3);
    }
    return load_v2_effects_after(slot.connection, owner_scope, run_id, after_sequence);
}

std::vector<ProgramJavaScriptCommandJournalEntry>
PostgreSQLProgramTransitionStore::load_javascript_commands_sync(
    std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadJavaScriptCommands);
    auto                lease      = impl_->acquire_read_slot();
    auto&               slot       = lease.slot();
    const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
    if (auto v3 = impl_->read_seeded(
            slot, owner_scope, run_read(run_id), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner_scope, run_id), [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                if (!is_seeded) return r.javascript_commands(owner_scope, run_id, after_sequence);
                auto v3_tail = r.javascript_commands_with_boundary(owner_scope, run_id, after_sequence);
                if (!v3_tail.reached_first_v3) return std::move(v3_tail.commands);
                auto v2_all = load_all_javascript_commands(
                    slot.connection, owner_scope, run_id, &impl_->run_record_cache, impl_->cache_fence(read_epoch));
                const std::uint64_t expected_next = v2_all.empty() ? 1 : v2_all.back().sequence() + 1;
                if (v3_tail.earliest_sequence && *v3_tail.earliest_sequence != expected_next) {
                    throw detail::memory_v3::HistoryCorrupt(
                        detail::memory_v3::HistoryReason::CommandSequence,
                        "v3 seeded commands do not follow the v2 command sequence");
                }
                std::vector<ProgramJavaScriptCommandJournalEntry> out;
                for (auto& cmd : v2_all) {
                    if (cmd.sequence() > after_sequence) out.push_back(std::move(cmd));
                }
                out.insert(out.end(), std::make_move_iterator(v3_tail.commands.begin()),
                           std::make_move_iterator(v3_tail.commands.end()));
                return out;
            })) {
        return std::move(*v3);
    }
    const auto all = load_all_javascript_commands(
        slot.connection, owner_scope, run_id, &impl_->run_record_cache, impl_->cache_fence(read_epoch));
    std::vector<ProgramJavaScriptCommandJournalEntry> result;
    for (const auto& entry : all) {
        if (entry.sequence() > after_sequence) result.push_back(entry);
    }
    return result;
}

std::vector<ProgramContextPublication>
PostgreSQLProgramTransitionStore::load_context_publications_sync(
    std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadContextPublications);
    if (owner_scope.empty() || run_id.empty()) return {};
    auto                lease      = impl_->acquire_read_slot();
    auto&               slot       = lease.slot();
    const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
    if (auto v3 = impl_->read_seeded(
            slot, owner_scope, run_read(run_id, true), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner_scope, run_id), [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                if (!is_seeded) return r.context_publications(owner_scope, run_id, after_sequence);
                auto histories = load_pg_seeded_histories(
                    r, slot.connection, owner_scope, run_id, &impl_->run_record_cache, false,
                    impl_->cache_fence(read_epoch));
                if (!detail::transition::context_chain_is_intact(histories.contexts)) {
                    throw std::invalid_argument("Stored PostgreSQL context history is not contiguous");
                }
                std::vector<ProgramContextPublication> out;
                for (auto& ctx : histories.contexts) {
                    if (ctx.epoch.sequence() > after_sequence) out.push_back(std::move(ctx));
                }
                return out;
            })) {
        return std::move(*v3);
    }
    const auto all = load_context_publication_history(
        slot.connection, owner_scope, run_id, &impl_->run_record_cache, impl_->cache_fence(read_epoch));
    if (!detail::transition::context_chain_is_intact(all))
        throw std::invalid_argument("Stored PostgreSQL context history is not contiguous");
    std::vector<ProgramContextPublication> result;
    for (const auto& context : all) {
        if (context.epoch.sequence() > after_sequence) result.push_back(context);
    }
    return result;
}

std::vector<ProgramChildSynthesisRecord> PostgreSQLProgramTransitionStore::load_child_syntheses_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadChildSyntheses);
    auto                lease      = impl_->acquire_read_slot();
    auto&               slot       = lease.slot();
    const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
    if (auto v3 = impl_->read_seeded(
            slot, owner_scope, run_read(run_id, true), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner_scope, run_id), [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                if (!is_seeded) return r.child_syntheses(owner_scope, run_id);
                return load_pg_seeded_histories(
                           r, slot.connection, owner_scope, run_id, &impl_->run_record_cache, false,
                           impl_->cache_fence(read_epoch))
                    .syntheses;
            })) {
        return std::move(*v3);
    }
    return load_synthesis_heads_of_stored_run(slot.connection, owner_scope, run_id);
}

std::vector<HookOutboxEntry> PostgreSQLProgramTransitionStore::load_hook_outbox_entries_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadHookOutboxEntries);
    if (owner_scope.empty() || run_id.empty()) return {};
    auto                lease      = impl_->acquire_read_slot();
    auto&               slot       = lease.slot();
    const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
    if (auto v3 = impl_->read_seeded(
            slot, owner_scope, run_read(run_id, true), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner_scope, run_id), [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                if (!is_seeded) return r.hook_outbox_entries(owner_scope, run_id);
                auto histories = load_pg_seeded_histories(
                    r, slot.connection, owner_scope, run_id, &impl_->run_record_cache, false,
                    impl_->cache_fence(read_epoch));
                if (!histories.run_record ||
                    !is_valid_program_hook_history_append({}, histories.hooks, *histories.run_record)) {
                    throw std::invalid_argument("Stored PostgreSQL hook history is corrupt");
                }
                return std::move(histories.hooks);
            })) {
        return std::move(*v3);
    }
    const auto run = load_head_run_record(
        slot.connection, owner_scope, run_id, &impl_->run_record_cache, impl_->cache_fence(read_epoch));
    if (!run) return {};
    auto result = load_hook_outbox_heads(slot.connection, owner_scope, run_id, *run);
    if (!is_valid_program_hook_history_append({}, result, *run))
        throw std::invalid_argument("Stored PostgreSQL hook history is corrupt");
    return result;
}

void PostgreSQLProgramTransitionStore::verify_stored_history_sync(std::string_view owner_scope,
                                                                  std::string_view run_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::VerifyStoredHistory);
    if (owner_scope.empty() || run_id.empty()) return;
    auto                lease      = impl_->acquire_read_slot();
    auto&               slot       = lease.slot();
    const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
    if (impl_->read_seeded(
            slot, owner_scope, run_read(run_id, true), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner_scope, run_id), [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                if (is_seeded) {
                    (void)splice_pg_seeded_counted_tail<ProgramEvent>(
                        0, detail::memory_v3::HistoryReason::EventSequence, "event",
                        [&] { return r.events_with_boundary(owner_scope, run_id, 0); },
                        [&] {
                            return load_head_run_record(slot.connection, owner_scope, run_id,
                                                        &impl_->run_record_cache, impl_->cache_fence(read_epoch));
                        },
                        [](const ProgramRunRecord& rec) { return rec.event_sequence(); },
                        [&] { return load_v2_events_after(slot.connection, owner_scope, run_id, 0); },
                        [](const ProgramEvent& ev) { return ev.sequence; });
                    (void)splice_pg_seeded_counted_tail<ProgramEffectOutboxEntry>(
                        0, detail::memory_v3::HistoryReason::EffectSequence, "effect",
                        [&] { return r.effects_with_boundary(owner_scope, run_id, 0); },
                        [&] {
                            return load_head_run_record(slot.connection, owner_scope, run_id,
                                                        &impl_->run_record_cache, impl_->cache_fence(read_epoch));
                        },
                        [](const ProgramRunRecord& rec) { return rec.effect_sequence(); },
                        [&] { return load_v2_effects_after(slot.connection, owner_scope, run_id, 0); },
                        [](const ProgramEffectOutboxEntry& eff) { return eff.sequence(); });
                    const auto histories = load_pg_seeded_histories(
                        r, slot.connection, owner_scope, run_id, &impl_->run_record_cache, true,
                        impl_->cache_fence(read_epoch));
                    if (!detail::transition::context_chain_is_intact(histories.contexts))
                        throw std::invalid_argument("Stored PostgreSQL context history is not contiguous");
                    if (!histories.run_record || !histories.invalid_hook_invocations.empty() ||
                        !is_valid_program_hook_history_append({}, histories.hooks, *histories.run_record))
                        throw std::invalid_argument("Stored PostgreSQL hook history is corrupt");
                    detail::memory_v3::verify_v3_run_shared_blobs(
                        slot.v3_codec->read_env(false), *slot.v3_layout, owner_scope, run_id,
                        histories.run_record ? &*histories.run_record : nullptr);
                    return true;
                }
                if (const auto history = r.histories_with_head(owner_scope, run_id)) {
                    if (!detail::transition::context_chain_is_intact(history->contexts))
                        throw std::invalid_argument("Stored PostgreSQL context history is not contiguous");
                    if (!is_valid_program_hook_history_append({}, history->hooks, history->run_record))
                        throw std::invalid_argument("Stored PostgreSQL hook history is corrupt");
                    detail::memory_v3::verify_v3_run_shared_blobs(
                        slot.v3_codec->read_env(false), *slot.v3_layout, owner_scope, run_id, &history->run_record);
                }
                return true;
            })) {
        return;
    }
    const auto all = load_context_publication_history(
        slot.connection, owner_scope, run_id, &impl_->run_record_cache, impl_->cache_fence(read_epoch));
    if (!detail::transition::context_chain_is_intact(all))
        throw std::invalid_argument("Stored PostgreSQL context history is not contiguous");
    const auto run = load_head_run_record(
        slot.connection, owner_scope, run_id, &impl_->run_record_cache, impl_->cache_fence(read_epoch));
    if (!run) return;
    const auto result = load_hook_outbox_heads(slot.connection, owner_scope, run_id, *run);
    if (!is_valid_program_hook_history_append({}, result, *run))
        throw std::invalid_argument("Stored PostgreSQL hook history is corrupt");
}

std::optional<MigrationPlan> PostgreSQLProgramTransitionStore::load_migration_plan_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadMigrationPlan);
    auto                lease      = impl_->acquire_read_slot();
    auto&               slot       = lease.slot();
    const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
    if (auto v3 = impl_->read_seeded(
            slot, owner_scope, absent_in_both_is_absent(run_read(run_id)), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner_scope, run_id), [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                if (is_seeded) {
                    return load_head_migration_plan(
                        slot.connection, owner_scope, run_id, &impl_->run_record_cache, impl_->cache_fence(read_epoch));
                }
                return r.migration_plan(owner_scope, run_id);
            })) {
        return std::move(*v3);
    }
    return load_head_migration_plan(
        slot.connection, owner_scope, run_id, &impl_->run_record_cache, impl_->cache_fence(read_epoch));
}

std::optional<ProgramRunLineage> PostgreSQLProgramTransitionStore::load_lineage_sync(
    std::string_view owner_scope, std::string_view lineage_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadLineage);
    if (owner_scope.empty() || lineage_id.empty()) return std::nullopt;
    auto  lease = impl_->acquire_read_slot();
    auto& slot  = lease.slot();
    if (auto v3 = impl_->read_seeded(slot, owner_scope, absent_in_both_is_absent(lineage_read(lineage_id)), detail::record_v3::StreamKind::Lineage, lineage_id,
            lineage_presence(owner_scope, lineage_id), [&](const detail::memory_v3::V3Reader& r) {
            return r.lineage(owner_scope, lineage_id);
        })) {
        return std::move(*v3);
    }
    return load_current_lineage_head(slot.connection, owner_scope, lineage_id);
}

std::optional<ProgramRunLineage> PostgreSQLProgramTransitionStore::load_run_lineage_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadRunLineage);
    if (owner_scope.empty() || run_id.empty()) return std::nullopt;
    auto  lease = impl_->acquire_read_slot();
    auto& slot  = lease.slot();
    if (auto v3 = impl_->read_seeded(
            slot, owner_scope, run_lineage_read(run_id), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner_scope, run_id),
            [&](const detail::memory_v3::V3Reader& r, bool is_seeded) -> std::optional<ProgramRunLineage> {
                if (!is_seeded) return r.run_lineage(owner_scope, run_id);
                if (auto lin = r.run_lineage(owner_scope, run_id)) {
                    (void)detail::postgres_v3::route_stream(
                        detail::postgres_v3::lineage_stream_presence(slot.connection, owner_scope, lin->lineage_id()));
                    return lin;
                }
                auto v2_read = load_run_lineage_and_head(slot.connection, owner_scope, run_id, false);
                if (!v2_read.id) return std::nullopt;
                const auto lin_layout = detail::postgres_v3::route_stream(
                    detail::postgres_v3::lineage_stream_presence(slot.connection, owner_scope, *v2_read.id));
                if (detail::postgres_v3::is_v3_layout(lin_layout)) return r.lineage(owner_scope, *v2_read.id);
                if (!v2_read.head) throw std::invalid_argument("Stored PostgreSQL run-lineage binding is corrupt");
                return std::move(v2_read.head);
            })) {
        return std::move(*v3);
    }
    if (slot.v3_codec) {
        const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
        auto scope   = slot.v3_layout->open_read_scope();
        auto v2_read = load_run_lineage_and_head(slot.connection, owner_scope, run_id, false);
        if (!v2_read.id) {
            if (scope) scope->finish();
            return std::nullopt;
        }
        const auto lin_layout = detail::postgres_v3::route_stream(
            detail::postgres_v3::lineage_stream_presence(slot.connection, owner_scope, *v2_read.id));
        if (detail::postgres_v3::is_v3_layout(lin_layout)) {
            auto read = [&](const detail::memory_v3::V3Reader& r) { return r.lineage(owner_scope, *v2_read.id); };
            auto lin  = impl_->read_v3(slot, read, false, read_epoch);
            if (scope) scope->finish();
            return lin;
        }
        if (scope) scope->finish();
        if (!v2_read.head) throw std::invalid_argument("Stored PostgreSQL run-lineage binding is corrupt");
        return std::move(v2_read.head);
    }
    auto read = load_run_lineage_and_head(slot.connection, owner_scope, run_id, false);
    if (!read.id) return std::nullopt;
    if (!read.head) throw std::invalid_argument("Stored PostgreSQL run-lineage binding is corrupt");
    return std::move(read.head);
}

std::optional<ProgramRunLineage> PostgreSQLProgramTransitionStore::load_lineage_head_sync(
    std::string_view owner_scope, std::string_view lineage_id, std::string_view head_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadLineageHead);
    if (owner_scope.empty() || lineage_id.empty() || head_id.empty()) return std::nullopt;
    auto  lease = impl_->acquire_read_slot();
    auto& slot  = lease.slot();
    if (auto v3 = impl_->read_seeded(
            slot, owner_scope, lineage_read(lineage_id, true), detail::record_v3::StreamKind::Lineage, lineage_id,
            lineage_presence(owner_scope, lineage_id), [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                if (auto found = r.lineage_head(owner_scope, lineage_id, head_id)) return found;
                return is_seeded ? load_historical_lineage_head(slot.connection, owner_scope, lineage_id, head_id)
                                 : std::optional<ProgramRunLineage>{};
            })) {
        return std::move(*v3);
    }
    return load_historical_lineage_head(slot.connection, owner_scope, lineage_id, head_id);
}

std::optional<ProgramRunGeneration> PostgreSQLProgramTransitionStore::load_generation_sync(
    std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadGeneration);
    if (owner_scope.empty() || lineage_id.empty() || generation == 0 ||
        generation > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return std::nullopt;
    }
    auto                lease      = impl_->acquire_read_slot();
    auto&               slot       = lease.slot();
    const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
    if (auto v3 = impl_->read_seeded(
            slot, owner_scope, absent_in_both_is_absent(generation_read(lineage_id, generation)),
            detail::record_v3::StreamKind::Lineage, lineage_id, lineage_presence(owner_scope, lineage_id),
            [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                if (auto found = r.generation(owner_scope, lineage_id, generation)) return found;
                return is_seeded ? load_generation_record(slot.connection, owner_scope, lineage_id, generation,
                                                          &impl_->generations, impl_->cache_fence(read_epoch))
                                 : std::optional<ProgramRunGeneration>{};
            })) {
        if (!*v3) {
            impl_->generations.erase(owner_scope, lineage_id, generation);
        }
        return std::move(*v3);
    }
    return load_generation_record(slot.connection, owner_scope, lineage_id, generation,
                                  &impl_->generations, impl_->cache_fence(read_epoch));
}

std::optional<ProgramTransitionPublication>
PostgreSQLProgramTransitionStore::load_generation_initial_publication_sync(
    std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadGenerationInitialPublication);
    if (owner_scope.empty() || lineage_id.empty() || generation == 0 ||
        generation > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return std::nullopt;
    }
    auto  lease = impl_->acquire_read_slot();
    auto& slot  = lease.slot();
    if (auto v3 = impl_->read_seeded(
            slot, owner_scope, absent_in_both_is_absent(generation_read(lineage_id, generation, true)),
            detail::record_v3::StreamKind::Lineage, lineage_id, lineage_presence(owner_scope, lineage_id),
            [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                if (auto found = r.generation_initial_publication(owner_scope, lineage_id, generation)) return found;
                return is_seeded ? load_generation_initial_publication_record(slot.connection, owner_scope,
                                                                              lineage_id, generation)
                                 : std::optional<ProgramTransitionPublication>{};
            })) {
        return std::move(*v3);
    }
    return load_generation_initial_publication_record(
        slot.connection, owner_scope, lineage_id, generation);
}

std::optional<GraphMigrationCapsule>
PostgreSQLProgramTransitionStore::load_graph_migration_capsule_sync(
    std::string_view owner_scope, std::string_view source_run_id,
    std::string_view source_lineage_head_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadGraphMigrationCapsule);
    if (owner_scope.empty() || source_run_id.empty() || source_lineage_head_id.empty())
        return std::nullopt;
    auto  lease = impl_->acquire_read_slot();
    auto& slot  = lease.slot();
    if (auto v3 = impl_->read_seeded(
            slot, owner_scope, run_read(source_run_id, true), detail::record_v3::StreamKind::Run, source_run_id,
            run_presence(owner_scope, source_run_id), [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                if (auto found = r.graph_migration_capsule(owner_scope, source_run_id, source_lineage_head_id)) {
                    return found;
                }
                return is_seeded ? load_graph_migration_capsule_record(slot.connection, owner_scope, source_run_id,
                                                                       source_lineage_head_id)
                                 : std::optional<GraphMigrationCapsule>{};
            })) {
        return std::move(*v3);
    }
    return load_graph_migration_capsule_record(
        slot.connection, owner_scope, source_run_id, source_lineage_head_id);
}

std::optional<ProgramExecutionLease> PostgreSQLProgramTransitionStore::load_execution_lease_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadExecutionLease);
    if (owner_scope.empty() || run_id.empty()) return std::nullopt;
    auto  lease = impl_->acquire_read_slot();
    auto& slot  = lease.slot();
    if (auto v3 = impl_->read_seeded(slot, owner_scope, run_read(run_id), detail::record_v3::StreamKind::Run, run_id,
            run_presence(owner_scope, run_id), [&](const detail::memory_v3::V3Reader& r) {
            return r.execution_lease(owner_scope, run_id);
        })) {
        return std::move(*v3);
    }
    return load_execution_lease_record(slot.connection, owner_scope, run_id);
}

std::optional<ProgramChildRelationHead> PostgreSQLProgramTransitionStore::load_child_relation_head_sync(
    std::string_view owner_scope, std::string_view parent_run_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadChildRelationHead);
    if (owner_scope.empty() || parent_run_id.empty()) return std::nullopt;
    auto  lease = impl_->acquire_read_slot();
    auto& slot  = lease.slot();
    if (auto v3 = impl_->read_seeded(slot, owner_scope, absent_in_both_is_absent(relation_head_read(parent_run_id)), detail::record_v3::StreamKind::Relation, parent_run_id,
            relation_presence(owner_scope, parent_run_id), [&](const detail::memory_v3::V3Reader& r) {
            return r.child_relation_head(owner_scope, parent_run_id);
        })) {
        return std::move(*v3);
    }
    return load_relation_head_record(slot.connection, owner_scope, parent_run_id);
}

std::optional<ProgramChildRelation> PostgreSQLProgramTransitionStore::load_child_relation_sync(
    std::string_view owner_scope, std::string_view parent_run_id, std::string_view child_run_id) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadChildRelation);
    if (owner_scope.empty() || parent_run_id.empty() || child_run_id.empty()) return std::nullopt;
    auto  lease = impl_->acquire_read_slot();
    auto& slot  = lease.slot();
    if (auto v3 = impl_->read_seeded(
            slot, owner_scope, absent_in_both_is_absent(relation_row_read(parent_run_id, child_run_id)),
            detail::record_v3::StreamKind::Relation, parent_run_id, relation_presence(owner_scope, parent_run_id),
            [&](const detail::memory_v3::V3Reader& r, bool is_seeded) {
                if (auto found = r.child_relation(owner_scope, parent_run_id, child_run_id)) return found;
                return is_seeded ? load_relation_row_record(slot.connection, owner_scope, parent_run_id, child_run_id)
                                 : std::optional<ProgramChildRelation>{};
            })) {
        return std::move(*v3);
    }
    return load_relation_row_record(slot.connection, owner_scope, parent_run_id, child_run_id);
}

std::vector<ProgramChildRelation> PostgreSQLProgramTransitionStore::load_child_relations_sync(
    std::string_view owner_scope, std::string_view parent_run_id, bool open_only) const {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::LoadChildRelations);
    if (owner_scope.empty() || parent_run_id.empty()) return {};
    auto  lease = impl_->acquire_read_slot();
    auto& slot  = lease.slot();
    if (slot.v3_codec) {
        const std::uint64_t read_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
        auto       scope    = slot.v3_layout->open_read_scope();
        const auto presence = detail::postgres_v3::relation_stream_presence(slot.connection, owner_scope,
                                                                            parent_run_id);
        if (presence.v3) {
            if (presence.v3_from_v2 && !presence.v2) {
                throw detail::postgres_v3::PostgresV3Error(
                    detail::postgres_v3::PostgresV3ErrorReason::DualStreamLayout,
                    "PostgreSQL v2-seeded v3 ref is missing its legacy head");
            }
            auto older = load_relation_rows(slot.connection, owner_scope, parent_run_id, false);
            auto read  = [&](const detail::memory_v3::V3Reader& r) {
                return r.child_relations(owner_scope, parent_run_id, false);
            };
            auto binary = impl_->read_v3(slot, read, false, read_epoch);
            if (scope) scope->finish();
            return detail::postgres_v3::merge_child_relations(std::move(older), std::move(binary), open_only,
                                                              presence.v3_from_v2);
        }
        if (scope) scope->finish();
    }
    return load_relation_rows(slot.connection, owner_scope, parent_run_id, open_only);
}

// ---------------------------------------------------------------------------------------------------------------------
// Writes of the binary record layout: a store of the v3 write format.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

/// The ref a write of the binary layout was planned against: the tuple its stage expects of a ref it moves or reads.
enum class V3RefUse : std::uint8_t { Move, Read };
struct V3PlannedRef {
    V3RefUse                                          use = V3RefUse::Move;
    detail::record_v3::StreamKind                     kind{};
    std::uint64_t                                     subject = 0;
    std::optional<detail::memory_v3::RefTuple>        expected;
    bool operator==(const V3PlannedRef&) const = default;
};

std::vector<V3PlannedRef> v3_planned_from(const detail::memory_v3::WritePlan& plan) {
    using detail::record_v3::StreamKind;
    std::vector<V3PlannedRef> out;
    for (const auto& move : plan.run_moves) out.push_back({V3RefUse::Move, StreamKind::Run, move.run, move.expected});
    for (const auto& move : plan.relation_moves)
        out.push_back({V3RefUse::Move, StreamKind::Relation, move.subject.ordinal, move.expected});
    for (const auto& move : plan.lineage_moves)
        out.push_back({V3RefUse::Move, StreamKind::Lineage, move.lineage, move.expected});
    for (const auto& read : plan.read_refs) out.push_back({V3RefUse::Read, read.kind, read.subject, read.expected});
    return out;
}

ProgramTransitionFaultPoint map_postgres_write_step(detail::postgres_v3::PostgresWriteStep step) noexcept {
    using detail::postgres_v3::PostgresWriteStep;
    switch (step) {
        case PostgresWriteStep::AfterRunSegment:
            return ProgramTransitionFaultPoint::AfterRunSegment;
        case PostgresWriteStep::AfterLineageSegment:
            return ProgramTransitionFaultPoint::AfterLineageSegment;
        case PostgresWriteStep::AfterRelationSegment:
            return ProgramTransitionFaultPoint::AfterRelationSegment;
        case PostgresWriteStep::AfterIndexRows:
            return ProgramTransitionFaultPoint::AfterIndexRows;
        case PostgresWriteStep::AfterRunRefMove:
            return ProgramTransitionFaultPoint::AfterRunRefMove;
        case PostgresWriteStep::AfterLineageRefMove:
            return ProgramTransitionFaultPoint::AfterLineageRefMove;
        case PostgresWriteStep::AfterRelationRefMove:
            return ProgramTransitionFaultPoint::AfterRelationRefMove;
        case PostgresWriteStep::BeforeCommit:
            return ProgramTransitionFaultPoint::BeforeCommit;
    }
    return ProgramTransitionFaultPoint::BeforeCommit;
}

}  // namespace

// One write. Its first batch (one round trip) takes the owner scope's lock before the transaction's snapshot, begins the
// transaction at repeatable read, reads the profile table and the seed: every stream the write names, read in the
// write's own transaction (PostgresSeededLayout). A second batch, sent only when it has something to do, inserts the
// identity rows of the entities the write creates that the seed found absent, and reads the segments the seeded ones
// name as peers. `evaluate` (the layout guard and the validation; an answer to give without writing, or none to write)
// and `make_plan` read the seed. The guarded rows and the COMMIT are the last pipeline.
//
// A writer that takes the lock after its snapshot (the older layout's order, or a test hook) plans from a state older
// than a commit it waited for: the server answers a statement with a serialization failure, or the commit with a
// unique violation, and the write is started again on a newer snapshot, whose validation answers from what the other
// writer stored. A write commits only through the COMMIT of its own pipeline, so starting again never writes twice. A
// commit refusal that a newer snapshot does not explain (no other writer's row, or the same refs planned against as the
// refused attempt) is answered from the stored state when its validation has an answer, and refused otherwise.
template <class Answer, class Evaluate, class MakePlan, class Committed>
Answer PostgreSQLProgramTransitionStore::Impl::write_v3(PoolSlot&                                       slot,
                                                        std::string_view                                owner_scope,
                                                        const detail::PublicationTestHooks*             test_hooks,
                                                        const detail::postgres_v3::PostgresSeedRequest& seed_request,
                                                        Evaluate&& evaluate, MakePlan&& make_plan,
                                                        Committed&& committed) {
    namespace pv3 = detail::postgres_v3;
    namespace mv3 = detail::memory_v3;
    if (test_hooks && (test_hooks->fail_write || test_hooks->fail_commit_send || test_hooks->fail_pipeline_leave ||
                       !test_hooks->extra_write_statements.empty())) {
        throw pv3::PostgresV3Error(pv3::PostgresV3ErrorReason::UnsupportedTestHook,
                                   "a write of the binary layout does not honour fail_write, fail_commit_send, "
                                   "fail_pipeline_leave or extra_write_statements");
    }
    if (test_hooks && test_hooks->after_send && !(pipeline_enabled && detail::pipeline_mode_supported())) {
        throw pv3::PostgresV3Error(pv3::PostgresV3ErrorReason::UnsupportedTestHook,
                                   "after_send runs between sending a pipeline and reading its answers: a store without "
                                   "a pipeline sends no such batch");
    }
    pv3::PostgresOwnerLock lock_order =
        (test_hooks && test_hooks->skip_owner_lock)             ? pv3::PostgresOwnerLock::None
        : (test_hooks && test_hooks->owner_lock_after_snapshot) ? pv3::PostgresOwnerLock::AfterSnapshot
                                                                : pv3::PostgresOwnerLock::SharedXact;
    pv3::PostgresSeedRequest effective_seed = seed_request;
    effective_seed.ordinal_cache            = &v3_ordinal_cache;
    // The plans refused by a row another writer committed, in this call: a write starts again only from a stored state
    // it has not been refused at (refs only move forward, so a state is never seen twice unless nothing moved).
    std::vector<std::vector<V3PlannedRef>> refused_plans;
    V2LockPlan                             v2_locks;
    const auto evaluate_on = [&](const mv3::V3LayoutSource& layout, bool recheck,
                                 const pv3::PostgresSeededLayout* audit_seed, std::uint64_t eval_epoch) {
        v2_locks.clear();
        v2_locks.cache_fence = cache_fence(eval_epoch);
        mv3::V3Reads        reads(slot.v3_codec->read_env(false), layout, owner_scope);
        const mv3::V3Reader reader(slot.v3_codec->read_env(false), layout);
        PostgresMixedReads  mixed(slot.connection, owner_scope, &run_record_cache, &generations, reads, reader, layout,
                                  [&](detail::record_v3::StreamKind kind, std::string_view id) {
                                      return write_presence(slot, kind, owner_scope, id);
                                  },
                                  v2_locks.cache_fence);
        class AuditedV3TransitionReads final : public detail::transition::TransitionReads {
        public:
            AuditedV3TransitionReads(detail::transition::TransitionReads& inner,
                                     const pv3::PostgresSeededLayout&     seed,
                                     std::atomic<std::uint64_t>&          late) noexcept
                : inner_(inner), seed_(seed), late_(late) {}

            std::optional<GraphMigrationCapsule> graph_migration_capsule(
                std::string_view run_id, std::string_view lineage_head_id) override {
                return inner_.graph_migration_capsule(run_id, lineage_head_id);
            }
            bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
                return inner_.effect_id_published(run_id, effect_id);
            }
            Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(
                std::string_view run_id) override {
                return inner_.command_log(run_id);
            }
            std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view run_id) override {
                return inner_.latest_command(run_id);
            }
            std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock lock) override {
                check(detail::record_v3::StreamKind::Run, run_id, lock);
                return inner_.run_record(run_id, lock);
            }
            std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock lock) override {
                check(detail::record_v3::StreamKind::Lineage, lineage_id, lock);
                return inner_.lineage_head(lineage_id, lock);
            }
            std::optional<ProgramRunGeneration> generation(
                std::string_view lineage_id, std::uint64_t ordinal) override {
                return inner_.generation(lineage_id, ordinal);
            }
            std::optional<std::string> run_lineage_id(std::string_view run_id) override {
                check(detail::record_v3::StreamKind::Run, run_id, Lock::Share);
                return inner_.run_lineage_id(run_id);
            }
            Borrowed<std::vector<ProgramContextPublication>> context_history(std::string_view run_id) override {
                return inner_.context_history(run_id);
            }
            LatestContextPublication latest_context_publication(std::string_view run_id) override {
                return inner_.latest_context_publication(run_id);
            }
            bool context_history_is_intact(const std::vector<ProgramContextPublication>& history) override {
                return inner_.context_history_is_intact(history);
            }
            Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(std::string_view run_id) override {
                return inner_.synthesis_heads(run_id);
            }
            Borrowed<std::vector<HookOutboxEntry>> hook_heads(
                std::string_view run_id, const ProgramRunRecord& run) override {
                return inner_.hook_heads(run_id, run);
            }
            std::optional<HookOutboxEntry> hook_head_for_invocation(
                std::string_view run_id, std::string_view invocation_id, const ProgramRunRecord& run) override {
                return inner_.hook_head_for_invocation(run_id, invocation_id, run);
            }
            std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock lock) override {
                check(detail::record_v3::StreamKind::Run, run_id, lock);
                return inner_.journal_record(run_id, lock);
            }
            std::optional<ProgramChildRelationHead> relation_head(
                std::string_view parent_run_id, Lock lock) override {
                check(detail::record_v3::StreamKind::Relation, parent_run_id, lock);
                return inner_.relation_head(parent_run_id, lock);
            }
            std::optional<ProgramChildRelation> relation_row(
                std::string_view parent_run_id, std::string_view child_run_id, Lock lock) override {
                check(detail::record_v3::StreamKind::Relation, parent_run_id, lock);
                return inner_.relation_row(parent_run_id, child_run_id, lock);
            }

        private:
            void check(detail::record_v3::StreamKind kind, std::string_view id, Lock lock) const noexcept {
                if (!seed_.covers_lock(kind, id, lock)) late_.fetch_add(1, std::memory_order_relaxed);
            }
            detail::transition::TransitionReads& inner_;
            const pv3::PostgresSeededLayout&     seed_;
            std::atomic<std::uint64_t>&          late_;
        };
        if (!recheck && audit_seed != nullptr && v3_seeding.load(std::memory_order_relaxed) &&
            (lock_order == pv3::PostgresOwnerLock::SharedXact ||
             lock_order == pv3::PostgresOwnerLock::ExclusiveXact)) {
            AuditedV3TransitionReads audited(mixed, *audit_seed, late_locks);
            return evaluate(audited, reader, v2_locks, recheck);
        }
        return evaluate(mixed, reader, v2_locks, recheck);
    };
    const auto set_retry_cause = [&](std::string msg) {
        std::lock_guard stats_lock(stats_mutex);
        v3_last_retry_cause = std::move(msg);
    };
    bool        connection_replaced      = false;
    bool        retried_target_collected = false;
    std::size_t shared_blob_retries      = 0;
    constexpr std::size_t kMaxSharedBlobRetries = 8U;
    std::size_t seed_retries             = 0;
    for (;;) {
        // A session that ended while the store was idle is replaced before the write sends anything.
        if (PQstatus(slot.connection) != CONNECTION_OK) reset_slot_connection(slot);
        const std::uint64_t write_epoch = gc_invalidation_epoch.load(std::memory_order_acquire);
        std::optional<pv3::PostgresCommitResult>             refused;
        bool                                                 lost_commit     = false;
        const SessionIdentity                                attempt_session = slot.session_identity;
        std::string                                          transaction_id;
        std::vector<V3MovedRef>                              moved;
        std::vector<detail::record_v3::StoredSegment>        planned_segments;
        std::optional<pv3::PostgresCommittedOrdinals>        commit_ordinals;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> planned_run_lineages;
        detail::PgConnectionResetScope                       attempt_resets(slot.connection);
        const auto retry_on_session_loss = [&](const std::exception& error) -> bool {
            // A session lost before the COMMIT was sent: nothing of the attempt is stored; one fresh session.
            if (!connection_replaced && (attempt_resets.was_reset() || PQstatus(slot.connection) != CONNECTION_OK)) {
                connection_replaced = true;
                v3_retries.fetch_add(1, std::memory_order_relaxed);
                set_retry_cause(std::string("the session was lost before the COMMIT: ") + error.what());
                return true;
            }
            if (PQstatus(slot.connection) != CONNECTION_OK) reset_slot_connection(slot);
            return false;
        };
        const auto finish_committed = [&] {
            std::lock_guard cache_lock(cache_fence_mutex);
            const bool      cache_fresh =
                (gc_invalidation_epoch.load(std::memory_order_acquire) == write_epoch);
            if (cache_fresh) {
                if (commit_ordinals) record_committed_ordinals(*commit_ordinals, planned_run_lineages);
            } else if (slot.v3_codec) {
                slot.v3_codec->drop_kept_scopes();
            }
            return committed(cache_fresh);
        };
        try {
            pv3::PostgresSeededLayout seeded(
                *slot.v3_layout, std::string(owner_scope), v3_seeding.load(std::memory_order_relaxed));
#if defined(NEOGRAPH_PROGRAM_TESTING)
            const bool record_reads = v3_record_reads.load(std::memory_order_relaxed);
            if (record_reads) pv3::PostgresSeededLayoutTestAccess::record(seeded, true);
#endif
            pv3::PostgresStage        stage(slot.connection, *slot.v3_codec, pv3::PostgresStage::BegunByBatch{});
            const auto                count_seed = [&] {
                v3_seed_misses.fetch_add(seeded.misses(), std::memory_order_relaxed);
                v3_history_reads.fetch_add(seeded.history_reads(), std::memory_order_relaxed);
                if (seeded.misses() > 0) {
                    std::lock_guard stats_lock(stats_mutex);
                    v3_last_seed_miss = seeded.last_miss();
                }
            };
            struct SeedCount {
                std::function<void()> count;
                ~SeedCount() { count(); }
            } const seed_count{count_seed};
#if defined(NEOGRAPH_PROGRAM_TESTING)
            seeded.read_first_batch(slot.connection, *slot.v3_codec, effective_seed, lock_order, pipeline_enabled,
                                    test_hooks ? std::span<const std::string>(test_hooks->first_batch_after_session_hold)
                                               : std::span<const std::string>{});
            if (record_reads) {
                auto            entry = pv3::PostgresSeededLayoutTestAccess::log_of(seeded);
                std::lock_guard stats_lock(stats_mutex);
                v3_write_seed_log.push_back(std::move(entry));
            }
#else
            seeded.read_first_batch(slot.connection, *slot.v3_codec, effective_seed, lock_order, pipeline_enabled);
#endif
            transaction_id = seeded.transaction_id();
            seeded.read_second_batch(slot.connection, *slot.v3_codec, effective_seed, pipeline_enabled);
            if (test_hooks && test_hooks->after_reads) test_hooks->after_reads();
            slot.active_seed = &seeded;
            struct SeedScope {
                const pv3::PostgresSeededLayout*& ptr;
                ~SeedScope() { ptr = nullptr; }
            } const seed_scope{slot.active_seed};
            if (std::optional<Answer> answer = evaluate_on(seeded, false, &seeded, write_epoch)) {
                return std::move(*answer);
            }
            if (lock_order == pv3::PostgresOwnerLock::SharedXact && !v2_locks.empty()) {
                stage.rollback();
                lock_order = pv3::PostgresOwnerLock::ExclusiveXact;
                continue;
            }
            apply_v2_lock_plan(slot.connection, owner_scope, v2_locks);
            inject_v3_fault(ProgramTransitionFaultPoint::AfterValidate);
            if (test_hooks && test_hooks->before_write) test_hooks->before_write();
            seeded.hand_ordinals_to(stage);
            const mv3::WritePlan plan = mv3::with_v3_read_scope(seeded, [&](mv3::V3ScopedLayout layout) {
                return make_plan(stage, layout, slot.v3_codec->write_env());
            });
            inject_v3_fault(ProgramTransitionFaultPoint::AfterEncode);
            mv3::apply_v3_write_plan(stage, plan);
            for (const auto& move : plan.run_moves)
                moved.push_back({detail::record_v3::StreamKind::Run, move.run, move.expected,
                                 mv3::RefTuple{move.next.sequence, move.next.fence, move.next.head_id}});
            for (const auto& move : plan.relation_moves)
                moved.push_back({detail::record_v3::StreamKind::Relation, move.subject.ordinal, move.expected,
                                 mv3::RefTuple{move.next.sequence, std::nullopt, move.next.head_id}});
            for (const auto& move : plan.lineage_moves)
                moved.push_back({detail::record_v3::StreamKind::Lineage, move.lineage, move.expected,
                                 mv3::RefTuple{move.next.sequence, std::nullopt, move.next.head_id}});
            for (const auto& segment : plan.segments) {
                detail::record_v3::StoredSegment stored;
                stored.key     = segment.key;
                stored.segment = segment.segment;
                planned_segments.push_back(std::move(stored));
            }
            if (test_hooks && test_hooks->before_commit) test_hooks->before_commit();
            commit_ordinals      = seeded.committed_ordinals();
            planned_run_lineages = plan.run_lineages;
            pv3::PostgresWriteOptions options;
            options.raise_store_write_format =
                v3_stored_write_format.load(std::memory_order_relaxed) != pv3::schema::kV3WriteFormat;
            options.use_pipeline = pipeline_enabled;
            if (test_hooks && test_hooks->after_send) options.after_commit_send = test_hooks->after_send;
            if ((test_hooks && test_hooks->before_commit_statement) || has_armed_v3_fault()) {
                options.on_step = [&](pv3::PostgresWriteStep step) {
                    if (step == pv3::PostgresWriteStep::BeforeCommit && test_hooks &&
                        test_hooks->before_commit_statement) {
                        test_hooks->before_commit_statement();
                    }
                    inject_v3_fault(map_postgres_write_step(step));
                };
            }
            const auto                wire_before = detail::wire_counters_of(slot.connection);
            pv3::PostgresCommitResult result;
            try {
                result = pv3::commit_postgres_stage(stage, options);
            } catch (const pv3::PostgresV3Error& error) {
                if (error.reason() == pv3::PostgresV3ErrorReason::CommitOutcomeUnknown) {
                    lost_commit = true;
                } else if (error.reason() == pv3::PostgresV3ErrorReason::TransactionNotActive &&
                           (attempt_resets.was_reset() || PQstatus(slot.connection) != CONNECTION_OK)) {
                    stage.rollback();
                    throw std::runtime_error(
                        std::string("PostgreSQL v3 write lost its session before commit: ") + error.what());
                } else {
                    throw;
                }
            }
            if (!lost_commit) {
                const auto spent = detail::wire_counters_of(slot.connection) - wire_before;
                {
                    std::lock_guard stats_lock(stats_mutex);
                    v3_last_commit_spent = spent;
                }
                if (result.ok()) {
                    v3_stored_write_format.store(pv3::schema::kV3WriteFormat, std::memory_order_relaxed);
                    return finish_committed();
                }
                auto from = v3_planned_from(plan);
                if (result.verdict.kind == mv3::VerdictKind::RetryableConflict) {
                    invalidate_caches_for_gc(owner_scope);
                    if (shared_blob_retries < kMaxSharedBlobRetries) {
                        ++shared_blob_retries;
                        v3_retries.fetch_add(1, std::memory_order_relaxed);
                        set_retry_cause("shared blob write conflict: " + result.verdict.detail);
                        continue;
                    }
                    refused = std::move(result);
                    v3_commit_refusals.fetch_add(1, std::memory_order_relaxed);
                } else if (result.concurrent &&
                           std::find(refused_plans.begin(), refused_plans.end(), from) == refused_plans.end()) {
                    v3_retries.fetch_add(1, std::memory_order_relaxed);
                    set_retry_cause("the commit was refused: " + result.verdict.detail);
                    refused_plans.push_back(std::move(from));
                    continue;
                } else if (result.verdict.kind == mv3::VerdictKind::TargetCollected) {
                    invalidate_caches_for_gc(owner_scope);
                    if constexpr (std::is_same_v<Answer, ProgramTransitionPublishResult>) {
                        return ProgramTransitionPublishResult::Collected;
                    } else {
                        if (!retried_target_collected) {
                            retried_target_collected = true;
                            v3_retries.fetch_add(1, std::memory_order_relaxed);
                            set_retry_cause("target segment was collected: " + result.verdict.detail);
                            continue;
                        }
                        refused = std::move(result);
                        v3_commit_refusals.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    refused = std::move(result);
                    v3_commit_refusals.fetch_add(1, std::memory_order_relaxed);
                }
            }
        } catch (const pv3::PostgresV3StatementError& error) {
            if (error.sqlstate() == pv3::schema::kSerializationFailureSqlState && is_clean_idle_connection(slot.connection)) {
                v3_retries.fetch_add(1, std::memory_order_relaxed);
                set_retry_cause(std::string("a serialization failure: ") + error.what());
                continue;
            }
            if (retry_on_session_loss(error)) continue;
            throw;
        } catch (const PgError& error) {
            if (error.sqlstate() == pv3::schema::kSerializationFailureSqlState && is_clean_idle_connection(slot.connection)) {
                v3_retries.fetch_add(1, std::memory_order_relaxed);
                set_retry_cause(std::string("a serialization failure: ") + error.what());
                continue;
            }
            if (retry_on_session_loss(error)) continue;
            throw;
        } catch (const pv3::PostgresSeedRetryRequired& error) {
            if (seed_retries++ >= 64U) throw;
            if (!is_clean_idle_connection(slot.connection)) reset_slot_connection(slot);
            v3_retries.fetch_add(1, std::memory_order_relaxed);
            set_retry_cause(std::string("seed retry: ") + error.what());
            continue;
        } catch (const ProgramTransitionInjectedFault&) {
            if (!is_clean_idle_connection(slot.connection)) reset_slot_connection(slot);
            throw;
        } catch (const std::runtime_error& error) {
            if (retry_on_session_loss(error)) continue;
            throw;
        }
        if (lost_commit) {
            const LostCommit decision = decide_lost_commit(
                slot, owner_scope, attempt_session, test_hooks, transaction_id, moved, planned_segments);
            {
                std::lock_guard stats_lock(stats_mutex);
                v3_last_lost_commit_status = decision == LostCommit::Stored      ? "stored"
                                             : decision == LostCommit::NotStored ? "not stored"
                                             : decision == LostCommit::InProgress ? "in progress"
                                                                                  : "unknown";
            }
            if (decision == LostCommit::Stored) {
                v3_stored_write_format.store(pv3::schema::kV3WriteFormat, std::memory_order_relaxed);
                return finish_committed();
            }
            if (decision == LostCommit::NotStored) {
                if (!connection_replaced) {
                    connection_replaced = true;
                    v3_retries.fetch_add(1, std::memory_order_relaxed);
                    set_retry_cause("the COMMIT answer was lost and the write is not stored");
                    continue;
                }
                throw std::runtime_error(
                    "PostgreSQL Program transition lost its connection again before committing; the write is not stored");
            }
            throw ProgramTransitionOutcomeUnknown(
                "PostgreSQL Program transition lost its COMMIT answer and the stored heads are neither the ones it "
                "wrote nor the ones it started from");
        }
        const std::uint64_t recheck_epoch = gc_invalidation_epoch.load(std::memory_order_acquire);
        auto                  scope         = slot.v3_layout->open_read_scope();
        std::optional<Answer> answer        = evaluate_on(*slot.v3_layout, true, nullptr, recheck_epoch);
        if (scope) scope->finish();
        if (answer) return std::move(*answer);
        throw pv3::PostgresStageRefused(refused->verdict);
    }
}

bool PostgreSQLProgramTransitionStore::Impl::end_session_unless_it_waits_for_standby(
    PGconn* conn, const SessionIdentity& old_session, const detail::PublicationTestHooks* test_hooks) {
    namespace schema = detail::postgres_v3::schema;
    if (test_hooks && test_hooks->recheck_skip_terminate) return false;
    if (test_hooks && test_hooks->fail_recheck_terminate)
        (void)exec_params(conn,
                          "SELECT pg_terminate_backend(pid) FROM neograph_program_no_such_table_v1 "
                          "WHERE pid = $1 AND backend_start = $2",
                          {std::to_string(old_session.pid), old_session.backend_start});
    const bool treat_as_waiting = test_hooks && test_hooks->recheck_old_session_waits_for_sync_replication;
    const auto ended            = exec_params(conn, std::string(schema::kEndSessionUnlessItWaitsForStandbySql),
                                              {std::to_string(old_session.pid), old_session.backend_start,
                                               treat_as_waiting ? "true" : "false"});
    return PQntuples(ended.get()) == 1 && std::string(PQgetvalue(ended.get(), 0, 1)) == "t";
}

namespace {

// The bound of a wait on the server: a positive connect_timeout of the store's connection string (seconds), else the
// default NeoGraph gives such waits.
std::chrono::milliseconds server_wait_bound(PGconn* connection) {
    PQconninfoOption* options = PQconninfo(connection);
    std::optional<std::chrono::milliseconds> bound;
    for (const PQconninfoOption* option = options; option && option->keyword; ++option) {
        if (std::string_view(option->keyword) != "connect_timeout" || !option->val) continue;
        long long seconds = 0;
        const std::string_view text(option->val);
        const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), seconds);
        if (ec == std::errc() && end == text.data() + text.size() && seconds > 0) bound = std::chrono::seconds(seconds);
    }
    if (options) PQconninfoFree(options);
    return bound.value_or(std::chrono::duration_cast<std::chrono::milliseconds>(::neograph::kPostgresDefaultWaitBound));
}

}  // namespace

PostgreSQLProgramTransitionStore::Impl::LostCommit PostgreSQLProgramTransitionStore::Impl::decide_lost_commit(
    PoolSlot& slot, std::string_view owner_scope, const SessionIdentity& old_session,
    const detail::PublicationTestHooks* test_hooks, const std::string& transaction_id,
    const std::vector<V3MovedRef>& moved, const std::vector<detail::record_v3::StoredSegment>& planned) {
    namespace schema = detail::postgres_v3::schema;
    reset_slot_connection(slot);
    if (!is_clean_idle_connection(slot.connection) || !old_session.known() || moved.empty() || planned.empty() ||
        (test_hooks && test_hooks->unknown_session_identity))
        return LostCommit::Unknown;
    const auto deadline = std::chrono::steady_clock::now() + server_wait_bound(slot.connection);
    try {
        const bool ended_old = end_session_unless_it_waits_for_standby(slot.connection, old_session, test_hooks);
        last_recheck_ended_old_session.store(ended_old, std::memory_order_relaxed);
        if (!(test_hooks && (test_hooks->skip_owner_lock || test_hooks->recheck_skip_lock))) {
            const bool has_existing_ref = std::any_of(moved.begin(), moved.end(),
                                                      [](const V3MovedRef& ref) { return ref.before.has_value(); });
            const std::string pid_text  = std::to_string(old_session.pid);
            for (;;) {
                const auto act = exec_params(slot.connection, std::string(schema::kSelectSessionActivitySql),
                                             {pid_text, old_session.backend_start});
                if (PQntuples(act.get()) == 0) break;
                if (ended_old) {
                    if (std::chrono::steady_clock::now() >= deadline) return LostCommit::Unknown;
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    continue;
                }
                if (!has_existing_ref) {
                    const std::string state   = PQgetisnull(act.get(), 0, 0) ? "" : PQgetvalue(act.get(), 0, 0);
                    const std::string wait_ev = PQgetisnull(act.get(), 0, 2) ? "" : PQgetvalue(act.get(), 0, 2);
                    const std::string bxid    = PQgetisnull(act.get(), 0, 3) ? "" : PQgetvalue(act.get(), 0, 3);
                    const bool        cleared_tx = transaction_id.empty() || bxid != transaction_id;
                    bool              in_prog    = false;
                    if (!transaction_id.empty()) {
                        const auto st =
                            exec_params(slot.connection, std::string(schema::kSelectXactStatusSql), {transaction_id});
                        in_prog = PQntuples(st.get()) == 1 && !PQgetisnull(st.get(), 0, 0) &&
                                  std::string_view(PQgetvalue(st.get(), 0, 0)) == "in progress";
                    }
                    if (state == "idle" && cleared_tx && wait_ev != "SyncRep" && !in_prog) break;
                    if (std::chrono::steady_clock::now() >= deadline) return LostCommit::Unknown;
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    continue;
                }
                break;
            }
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining.count() <= 0) return LostCommit::Unknown;
            const std::string bound = std::to_string(std::max<std::int64_t>(1, remaining.count())) + "ms";
            (void)exec_params(slot.connection, std::string(schema::kBeginReadCommittedSql), {});
            (void)exec_params(slot.connection, std::string(schema::kSetLocalLockTimeoutSql), {bound});
            (void)exec_params(slot.connection, std::string(schema::kLockOwnerSharedTransactionSql),
                              {std::string(owner_scope)});
            if (has_existing_ref) {
                const auto owner_res = exec_params(
                    slot.connection, std::string(schema::kSelectOwnerOrdinalByScopeSql), {std::string(owner_scope)});
                if (PQntuples(owner_res.get()) == 1 && !PQgetisnull(owner_res.get(), 0, 0)) {
                    const std::string       owner_ord_text = PQgetvalue(owner_res.get(), 0, 0);
                    std::vector<V3MovedRef> existing;
                    for (const auto& ref : moved) {
                        if (ref.before.has_value()) existing.push_back(ref);
                    }
                    const auto group_rank = [](detail::record_v3::StreamKind kind) noexcept {
                        return kind == detail::record_v3::StreamKind::Lineage ? 0
                             : kind == detail::record_v3::StreamKind::Run     ? 1
                                                                              : 2;
                    };
                    std::sort(existing.begin(), existing.end(), [&](const V3MovedRef& a, const V3MovedRef& b) {
                        const int ra = group_rank(a.kind);
                        const int rb = group_rank(b.kind);
                        if (ra != rb) return ra < rb;
                        return a.subject < b.subject;
                    });
                    detail::record_v3::StreamKind prev_k{};
                    std::uint64_t                 prev_s   = 0;
                    bool                          has_prev = false;
                    for (const auto& ref : existing) {
                        if (has_prev && prev_k == ref.kind && prev_s == ref.subject) continue;
                        has_prev = true;
                        prev_k   = ref.kind;
                        prev_s   = ref.subject;
                        const std::string_view sql =
                            ref.kind == detail::record_v3::StreamKind::Lineage ? schema::kLockLineageRefUpdateSql
                            : ref.kind == detail::record_v3::StreamKind::Run   ? schema::kLockRunRefUpdateSql
                                                                               : schema::kLockRelationRefUpdateSql;
                        (void)exec_params(slot.connection, std::string(sql),
                                          {owner_ord_text, std::to_string(ref.subject)});
                    }
                }
            }
            (void)exec_params(slot.connection, std::string(schema::kRollbackSql), {});
            if (!ended_old) {
                for (;;) {
                    const auto act = exec_params(slot.connection, std::string(schema::kSelectSessionActivitySql),
                                                 {pid_text, old_session.backend_start});
                    if (PQntuples(act.get()) == 0) break;
                    const std::string wait_ev = PQgetisnull(act.get(), 0, 2) ? "" : PQgetvalue(act.get(), 0, 2);
                    const std::string bxid    = PQgetisnull(act.get(), 0, 3) ? "" : PQgetvalue(act.get(), 0, 3);
                    const bool        still_holding_xid = !transaction_id.empty() && bxid == transaction_id;
                    if (wait_ev != "SyncRep" && !still_holding_xid) break;
                    if (std::chrono::steady_clock::now() >= deadline) return LostCommit::Unknown;
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            }
        }
    } catch (...) {
        reset_slot_connection(slot);
        return LostCommit::Unknown;
    }
    try {
        std::string seen;
        if (!transaction_id.empty()) {
            const auto status = exec_params(slot.connection, std::string(schema::kSelectXactStatusSql), {transaction_id});
            seen = (test_hooks && test_hooks->recheck_transaction_status)
                       ? *test_hooks->recheck_transaction_status
                       : (PQntuples(status.get()) == 1 && PQgetisnull(status.get(), 0, 0) == 0
                              ? std::string(PQgetvalue(status.get(), 0, 0))
                              : std::string());
            if (seen == "in progress") return LostCommit::InProgress;
        }
        auto scope = slot.v3_layout->open_read_scope();
        std::vector<detail::memory_v3::StreamId>   streams;
        std::vector<detail::record_v3::SegmentKey> keys;
        for (const auto& segment : planned) {
            keys.push_back(segment.key);
            const detail::memory_v3::StreamId id{segment.key.kind, segment.key.subject};
            if (std::find(streams.begin(), streams.end(), id) == streams.end()) streams.push_back(id);
        }
        const auto stored_segments = slot.v3_layout->open_write_source(streams)->fetch(keys);
        bool       all_planned     = stored_segments.size() == planned.size();
        for (std::size_t i = 0; all_planned && i < planned.size(); ++i) {
            all_planned = stored_segments[i].has_value() &&
                          stored_segments[i]->segment.header == planned[i].segment.header &&
                          stored_segments[i]->segment.body == planned[i].segment.body;
        }
        bool all_before = true;
        for (const V3MovedRef& ref : moved) {
            std::optional<detail::memory_v3::RefTuple> stored;
            if (ref.kind == detail::record_v3::StreamKind::Run) {
                if (const auto r = slot.v3_layout->run_ref(ref.subject))
                    stored = detail::memory_v3::RefTuple{r->sequence, r->fence, r->head_id};
            } else if (ref.kind == detail::record_v3::StreamKind::Relation) {
                if (const auto r = slot.v3_layout->relation_ref(detail::memory_v3::RelationSubject{ref.subject}))
                    stored = detail::memory_v3::RefTuple{r->sequence, std::nullopt, r->head_id};
            } else {
                if (const auto r = slot.v3_layout->lineage_ref(ref.subject))
                    stored = detail::memory_v3::RefTuple{r->sequence, std::nullopt, r->head_id};
            }
            all_before = all_before && stored == ref.before;
        }
        if (scope) scope->finish();
        if (all_planned) return seen == "aborted" ? LostCommit::NotStored : LostCommit::Stored;
        if (all_before) return LostCommit::NotStored;
        return LostCommit::Unknown;
    } catch (...) {
        if (!is_clean_idle_connection(slot.connection)) reset_slot_connection(slot);
        return LostCommit::Unknown;
    }
}

ProgramTransitionPublishResult PostgreSQLProgramTransitionStore::Impl::publish_v3(
    std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence,
    const ProgramTransitionPublication& publication, const ProgramGraphSafePointEvidence* safe_point_evidence,
    const GraphMigrationCapsule* safe_point_capsule, const ProgramExecutionLease* expected_lease,
    const ProgramExecutionLease* next_lease, detail::record_v3::VouchedText* prepped_vouched) {
    namespace pv3 = detail::postgres_v3;
    namespace mv3 = detail::memory_v3;
    std::optional<detail::record_v3::VouchedText> owned_vouched;
    detail::record_v3::VouchedText*               vouched_ptr = prepped_vouched;
    if (vouched_ptr == nullptr) {
        owned_vouched = detail::transition::prepare_vouched_transition(
            owner_scope, expected_journal_head, expected_fence, publication, safe_point_evidence, safe_point_capsule,
            expected_lease, next_lease);
        if (!owned_vouched) return ProgramTransitionPublishResult::Conflict;
        vouched_ptr = &*owned_vouched;
    }
    const std::string_view publication_bytes = vouched_ptr->text();
    const std::string      run_id            = publication.run_record.run_id();
    const auto             test_hooks        = current_hooks();
    // Only a publication that publishes leaves a hint of the run: every other way out forgets it.
    auto previous_entry = own_heads.take_with_vouched(owner_scope, run_id);
    auto lease          = acquire_slot(should_pin_primary_for_write(test_hooks.get()));
    auto& slot          = lease.slot();
    const auto lock_plan = detail::transition::plan_publication_locks(detail::transition::TransitionRequest{
        owner_scope, expected_journal_head, expected_fence, publication, publication_bytes, safe_point_evidence,
        safe_point_capsule, expected_lease, next_lease, false, vouched_ptr});
    std::set<std::string> relation_parents(lock_plan.relation_parent_ids.begin(), lock_plan.relation_parent_ids.end());
    for (const auto& [parent, child] : lock_plan.relation_rows) relation_parents.insert(parent);
    std::set<std::string> run_ids(lock_plan.run_ids.begin(), lock_plan.run_ids.end());
    run_ids.insert(run_id);

    detail::transition::TransitionPlan      plan;
    std::optional<mv3::CurrentRun>          current;
    std::optional<ProgramChildRelationHead> parent_before;
    std::optional<ProgramChildRelationHead> own_before;
    bool                                    stored_history_vouched       = false;
    bool                                    run_existed                  = false;
    bool                                    seed_run_from_v2             = false;
    bool                                    seed_own_lineage_from_v2     = false;
    bool                                    seed_source_lineage_from_v2  = false;
    bool                                    seed_parent_relation_from_v2 = false;
    bool                                    seed_own_relation_from_v2    = false;
    bool                                    own_relation_read_is_v2      = false;
    std::optional<ProgramResult>            v2_head_terminal_result;
    const auto route_presence = [&](detail::record_v3::StreamKind kind, std::string_view id) {
        return pv3::route_stream(write_presence(slot, kind, owner_scope, id));
    };
    const auto evaluate = [&](detail::transition::TransitionReads& reads, const mv3::V3Reader& reader,
                              V2LockPlan& locks, bool recheck) -> std::optional<ProgramTransitionPublishResult> {
        plan = {};
        current.reset();
        parent_before.reset();
        own_before.reset();
        stored_history_vouched       = false;
        seed_run_from_v2             = false;
        seed_own_lineage_from_v2     = false;
        seed_source_lineage_from_v2  = false;
        seed_parent_relation_from_v2 = false;
        seed_own_relation_from_v2    = false;
        own_relation_read_is_v2      = false;
        v2_head_terminal_result.reset();
        for (const auto& lineage_id : lock_plan.lineage_ids) {
            (void)route_presence(detail::record_v3::StreamKind::Lineage, lineage_id);
        }
        for (const auto& id : run_ids) (void)route_presence(detail::record_v3::StreamKind::Run, id);
        for (const auto& parent : relation_parents) {
            (void)route_presence(detail::record_v3::StreamKind::Relation, parent);
        }
        const auto run_layout = route_presence(detail::record_v3::StreamKind::Run, run_id);
        if (run_layout == pv3::PostgresStreamLayout::V2) {
            if (auto v2_head =
                    load_head(slot.connection, owner_scope, run_id, false, &run_record_cache, locks.cache_fence)) {
                if (detail::transition::writer_fence_is_below_stored(
                        expected_fence, v2_head->run_record.continuation().fence)) {
                    return ProgramTransitionPublishResult::Stale;
                }
                seed_run_from_v2        = true;
                v2_head_terminal_result = v2_head->run_record.terminal_result();
                auto v2_lease           = load_execution_lease_record(slot.connection, owner_scope, run_id, false);
                current.emplace(mv3::CurrentRun{std::move(v2_head->run_record), std::move(v2_head->journal_record),
                                                std::move(v2_head->migration_plan),
                                                std::move(v2_head->last_publication_bytes), std::move(v2_lease)});
            }
        } else if (pv3::is_v3_layout(run_layout)) {
            if (reader.writer_is_stale(owner_scope, run_id, expected_fence)) {
                return ProgramTransitionPublishResult::Stale;
            }
            const bool is_seeded = (run_layout == pv3::PostgresStreamLayout::V3Seeded);
            current = reader.current_run(owner_scope, run_id, publication.journal_record.id,
                                         publication.migration_plan.has_value() && !is_seeded);
            if (is_seeded && current && publication.migration_plan.has_value()) {
                current->migration_plan = load_head_migration_plan(
                    slot.connection, owner_scope, run_id, &run_record_cache, locks.cache_fence);
            }
        }
        std::optional<detail::transition::CurrentHead> head;
        if (current) head.emplace(current->head());
        stored_history_vouched =
            !recheck && !seed_run_from_v2 && current && previous_entry &&
            previous_entry->hint.journal_record.id == current->journal_record.id;
        class VouchedPostgresV3Reads final : public detail::transition::TransitionReads {
        public:
            VouchedPostgresV3Reads(detail::transition::TransitionReads&                    inner,
                                   const detail::OwnHeadHints::VouchedRunHistory*          vouched,
                                   std::string_view                                        run_id,
                                   const std::optional<ProgramJavaScriptCommandJournalEntry>* vouched_latest_command = nullptr) noexcept
                : inner_(inner), vouched_(vouched), run_id_(run_id), vouched_latest_command_(vouched_latest_command) {}

            std::optional<GraphMigrationCapsule> graph_migration_capsule(
                std::string_view run_id, std::string_view lineage_head_id) override {
                return inner_.graph_migration_capsule(run_id, lineage_head_id);
            }
            bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
                return inner_.effect_id_published(run_id, effect_id);
            }
            detail::transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(
                std::string_view run_id) override {
                return inner_.command_log(run_id);
            }
            std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view run_id) override {
                if (vouched_latest_command_ && run_id == run_id_) return *vouched_latest_command_;
                return inner_.latest_command(run_id);
            }
            std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock lock) override {
                return inner_.run_record(run_id, lock);
            }
            std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock lock) override {
                return inner_.lineage_head(lineage_id, lock);
            }
            std::optional<ProgramRunGeneration> generation(
                std::string_view lineage_id, std::uint64_t ordinal) override {
                return inner_.generation(lineage_id, ordinal);
            }
            std::optional<std::string> run_lineage_id(std::string_view run_id) override {
                return inner_.run_lineage_id(run_id);
            }
            detail::transition::Borrowed<std::vector<ProgramContextPublication>> context_history(
                std::string_view run_id) override {
                return inner_.context_history(run_id);
            }
            LatestContextPublication latest_context_publication(
                std::string_view run_id) override {
                if (vouched_ && run_id == run_id_ && vouched_->context_known) {
                    return {true, vouched_->latest_context};
                }
                return inner_.latest_context_publication(run_id);
            }
            bool context_history_is_intact(const std::vector<ProgramContextPublication>& history) override {
                return inner_.context_history_is_intact(history);
            }
            detail::transition::Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(
                std::string_view run_id) override {
                return inner_.synthesis_heads(run_id);
            }
            detail::transition::Borrowed<std::vector<HookOutboxEntry>> hook_heads(
                std::string_view run_id, const ProgramRunRecord& run) override {
                return inner_.hook_heads(run_id, run);
            }
            std::optional<HookOutboxEntry> hook_head_for_invocation(
                std::string_view run_id, std::string_view invocation_id, const ProgramRunRecord& run) override {
                std::optional<HookOutboxEntry> entry;
                if (vouched_ && run_id == run_id_ && vouched_->hooks_known) {
                    const auto found = vouched_->hook_heads.find(std::string(invocation_id));
                    if (found == vouched_->hook_heads.end()) return std::nullopt;
                    entry = found->second;
                } else {
                    entry = inner_.hook_head_for_invocation(run_id, invocation_id, run);
                }
                if (entry) validate_program_hook_outbox_entry(*entry, run);
                return entry;
            }
            std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock lock) override {
                return inner_.journal_record(run_id, lock);
            }
            std::optional<ProgramChildRelationHead> relation_head(
                std::string_view parent_run_id, Lock lock) override {
                return inner_.relation_head(parent_run_id, lock);
            }
            std::optional<ProgramChildRelation> relation_row(
                std::string_view parent_run_id, std::string_view child_run_id, Lock lock) override {
                return inner_.relation_row(parent_run_id, child_run_id, lock);
            }

        private:
            detail::transition::TransitionReads&                       inner_;
            const detail::OwnHeadHints::VouchedRunHistory*             vouched_;
            std::string_view                                           run_id_;
            const std::optional<ProgramJavaScriptCommandJournalEntry>* vouched_latest_command_ = nullptr;
        };
        VouchedPostgresV3Reads vouched_reads(
            reads, (stored_history_vouched && previous_entry) ? previous_entry->vouched.get() : nullptr, run_id,
            (stored_history_vouched && previous_entry && previous_entry->hint.latest_command_known)
                ? &previous_entry->hint.latest_command
                : nullptr);
        const detail::transition::TransitionRequest request{
            owner_scope,         expected_journal_head, expected_fence, publication, publication_bytes,
            safe_point_evidence, safe_point_capsule,    expected_lease, next_lease,  stored_history_vouched,
            vouched_ptr};
        switch (detail::transition::validate_transition(
            request, head ? &*head : nullptr, current && current->lease ? &*current->lease : nullptr, vouched_reads,
            plan)) {
        case detail::transition::TransitionVerdict::Conflict:
            return ProgramTransitionPublishResult::Conflict;
        case detail::transition::TransitionVerdict::AlreadyPresent:
            return ProgramTransitionPublishResult::AlreadyPresent;
        case detail::transition::TransitionVerdict::Proceed:
            break;
        }
        if (publication.run_lineage) {
            seed_own_lineage_from_v2 =
                (route_presence(detail::record_v3::StreamKind::Lineage, publication.run_lineage->lineage_id()) ==
                 pv3::PostgresStreamLayout::V2);
        }
        const ProgramRunLineage* source_lin = publication.fork_source_lineage
                                                ? &*publication.fork_source_lineage
                                                : (publication.recorded_replay_source_lineage
                                                       ? &*publication.recorded_replay_source_lineage
                                                       : nullptr);
        if (source_lin != nullptr) {
            seed_source_lineage_from_v2 =
                (route_presence(detail::record_v3::StreamKind::Lineage, source_lin->lineage_id()) ==
                 pv3::PostgresStreamLayout::V2);
        }
        if (plan.relation_head) {
            seed_parent_relation_from_v2 =
                (route_presence(detail::record_v3::StreamKind::Relation, plan.relation_head->data().parent_run_id) ==
                 pv3::PostgresStreamLayout::V2);
            parent_before = reads.relation_head(plan.relation_head->data().parent_run_id,
                                                detail::transition::TransitionReads::Lock::Update);
        }
        if (plan.closed_relation_head) {
            seed_own_relation_from_v2 =
                (route_presence(detail::record_v3::StreamKind::Relation,
                                plan.closed_relation_head->data().parent_run_id) == pv3::PostgresStreamLayout::V2);
            own_before = reads.relation_head(plan.closed_relation_head->data().parent_run_id,
                                             detail::transition::TransitionReads::Lock::Update);
        }
        if (plan.own_relation_read && !plan.closed_relation_head) {
            own_relation_read_is_v2 =
                (route_presence(detail::record_v3::StreamKind::Relation, publication.run_record.logical_run_id()) ==
                 pv3::PostgresStreamLayout::V2);
        }
        if (seed_run_from_v2) locks.run_update.insert(run_id);
        if (seed_own_lineage_from_v2) locks.lineage_update.insert(publication.run_lineage->lineage_id());
        if (seed_source_lineage_from_v2 && source_lin != nullptr) {
            locks.lineage_update.insert(source_lin->lineage_id());
        }
        if (seed_parent_relation_from_v2 && plan.relation_head) {
            locks.relation_update.insert(plan.relation_head->data().parent_run_id);
        }
        if (seed_own_relation_from_v2 && plan.closed_relation_head) {
            locks.relation_update.insert(plan.closed_relation_head->data().parent_run_id);
        }
        if (own_relation_read_is_v2) locks.relation_share.insert(publication.run_record.logical_run_id());
        for (const auto& id : run_ids) {
            if (!locks.run_update.count(id) &&
                route_presence(detail::record_v3::StreamKind::Run, id) == pv3::PostgresStreamLayout::V2) {
                locks.run_share.insert(id);
            }
        }
        return std::nullopt;
    };
    std::string_view run_record_bytes;
    const auto make_plan = [&](mv3::V3OrdinalStage& stage, mv3::V3ScopedLayout layout, const mv3::V3CodecEnv& env) {
        run_existed = current.has_value();
        if (!publication.run_record.terminal_result() && !publication.run_record.has_runtime_overlay())
            run_record_bytes = detail::RunRecordAccess::canonical_bytes(publication.run_record);
        const detail::transition::TransitionRequest request{
            owner_scope,         expected_journal_head, expected_fence, publication, publication_bytes,
            safe_point_evidence, safe_point_capsule,    expected_lease, next_lease,  stored_history_vouched,
            vouched_ptr};
        mv3::WritePlan out_plan = mv3::plan_v3_publication(
            stage, layout, env,
            mv3::PublicationWrite{request, plan, parent_before, own_before, seed_run_from_v2, seed_own_lineage_from_v2,
                                  seed_source_lineage_from_v2, seed_parent_relation_from_v2,
                                  seed_own_relation_from_v2, own_relation_read_is_v2, v2_head_terminal_result});
        if (vouched_ptr != nullptr) vouched_ptr->clear_parsed();
        return out_plan;
    };
    const auto committed = [&](bool cache_fresh) {
        if (publication.run_generation)
            generations.erase(owner_scope, publication.run_generation->lineage_id(),
                              publication.run_generation->generation());
        if (cache_fresh) {
            // As the older layout's store does: a record without a terminal result and without runtime-only state is what
            // its stored bytes parse to.
            if (publication.run_record.terminal_result() || publication.run_record.has_runtime_overlay())
                run_record_cache.erase(owner_scope, run_id);
            else
                run_record_cache.put(owner_scope, run_id, run_record_bytes, publication.run_record);
            const std::optional<ProgramOwnHeadHint> previous_hint =
                previous_entry ? std::optional<ProgramOwnHeadHint>(previous_entry->hint) : std::nullopt;
            detail::record_published_head(
                own_heads, owner_scope, run_id, expected_journal_head, previous_hint,
                publication, run_existed, previous_entry ? std::move(previous_entry->vouched) : nullptr, true);
            if (publication.run_lineage) {
                if (publication.run_generation &&
                    publication.run_lineage->active_generation() == publication.run_generation->generation()) {
                    v3_ordinal_cache.record_lineage_active_run_by_scope(
                        owner_scope, publication.run_lineage->lineage_id(), run_id,
                        publication.run_generation->generation());
                } else {
                    v3_ordinal_cache.erase_lineage_active_run_if_generation_differs(
                        owner_scope, publication.run_lineage->lineage_id(),
                        publication.run_lineage->active_generation());
                }
            }
        } else {
            run_record_cache.erase(owner_scope, run_id);
            own_heads.erase(owner_scope, run_id);
        }
        return ProgramTransitionPublishResult::Published;
    };
    pv3::PostgresSeedRequest seed;
    seed.lineages.assign(lock_plan.lineage_ids.begin(), lock_plan.lineage_ids.end());
    seed.runs.assign(run_ids.begin(), run_ids.end());
    seed.relation_parents.assign(relation_parents.begin(), relation_parents.end());
    for (const auto& p : relation_parents) seed.relation_children_filter[p];
    for (const auto& [parent, child] : lock_plan.relation_rows) {
        auto& children = seed.relation_children_filter[parent];
        if (std::find(children.begin(), children.end(), child) == children.end()) children.push_back(child);
    }
    seed.lineage_locks                = lock_plan.lineage_locks;
    seed.run_locks                    = lock_plan.run_locks;
    seed.relation_locks               = lock_plan.relation_locks;
    seed.generation_runs              = lock_plan.generation_runs;
    seed.needs_active_generation_runs = lock_plan.needs_active_generation_runs;
    seed.needs_source_logical_run     = lock_plan.needs_source_logical_run;
    seed.new_runs.push_back(run_id);
    for (const auto& p : relation_parents) seed.new_runs.push_back(p);
    if (publication.run_lineage) seed.new_lineages.push_back(publication.run_lineage->lineage_id());
    if (publication.fork_source_lineage) seed.new_lineages.push_back(publication.fork_source_lineage->lineage_id());
    if (publication.recorded_replay_source_lineage) {
        seed.new_lineages.push_back(publication.recorded_replay_source_lineage->lineage_id());
    }
    if (!publication.effects.empty()) {
        std::vector<std::string> ids;
        for (const auto& effect : publication.effects) ids.push_back(effect.effect().effect_id());
        seed.effect_ids.emplace_back(run_id, std::move(ids));
    }
    return write_v3<ProgramTransitionPublishResult>(
        slot, owner_scope, test_hooks.get(), seed, evaluate, make_plan, committed);
}

ProgramTransitionPublishResult PostgreSQLProgramTransitionStore::Impl::takeover_v3(
    std::string_view owner_scope, std::string_view run_id, std::string_view expected_journal_head,
    std::uint64_t expected_fence, const ProgramExecutionLease* expected_lease) {
    namespace pv3 = detail::postgres_v3;
    namespace mv3 = detail::memory_v3;
    const auto     test_hooks = current_hooks();
    auto           lease      = acquire_slot(should_pin_primary_for_write(test_hooks.get()));
    auto&          slot       = lease.slot();
    std::optional<detail::transition::TakeoverPublication> takeover;
    bool                                                   seed_run_from_v2     = false;
    bool                                                   seed_lineage_from_v2 = false;
    std::optional<ProgramResult>                           v2_head_terminal_result;
    const auto route_presence = [&](detail::record_v3::StreamKind kind, std::string_view id) {
        return pv3::route_stream(write_presence(slot, kind, owner_scope, id));
    };
    const auto evaluate = [&](detail::transition::TransitionReads& reads, const mv3::V3Reader& reader,
                              V2LockPlan& locks, bool) -> std::optional<ProgramTransitionPublishResult> {
        takeover.reset();
        seed_run_from_v2     = false;
        seed_lineage_from_v2 = false;
        v2_head_terminal_result.reset();
        const auto run_layout = route_presence(detail::record_v3::StreamKind::Run, run_id);
        std::optional<ProgramRunRecord>     current_run;
        std::optional<ProgramJournalRecord> current_journal;
        if (run_layout == pv3::PostgresStreamLayout::V2) {
            const auto v2_head =
                load_head(slot.connection, owner_scope, run_id, false, &run_record_cache, locks.cache_fence);
            if (!v2_head) return ProgramTransitionPublishResult::Conflict;
            if (detail::transition::writer_fence_is_below_stored(expected_fence,
                                                                 v2_head->run_record.continuation().fence)) {
                return ProgramTransitionPublishResult::Stale;
            }
            const auto v2_lease = load_execution_lease_record(slot.connection, owner_scope, run_id, false);
            if (!detail::transition::takeover_lease_binds(owner_scope, v2_head->run_record,
                                                          v2_lease ? &*v2_lease : nullptr, expected_lease)) {
                return ProgramTransitionPublishResult::Conflict;
            }
            seed_run_from_v2        = true;
            v2_head_terminal_result = v2_head->run_record.terminal_result();
            current_run             = v2_head->run_record;
            current_journal         = v2_head->journal_record;
        } else if (pv3::is_v3_layout(run_layout)) {
            if (reader.writer_is_stale(owner_scope, run_id, expected_fence)) {
                return ProgramTransitionPublishResult::Stale;
            }
            const auto current = reader.current_run(owner_scope, run_id, {}, false);
            if (!current ||
                !detail::transition::takeover_lease_binds(owner_scope, current->run_record,
                                                          current->lease ? &*current->lease : nullptr, expected_lease)) {
                return ProgramTransitionPublishResult::Conflict;
            }
            current_run     = current->run_record;
            current_journal = current->journal_record;
        } else {
            return ProgramTransitionPublishResult::Conflict;
        }
        std::optional<ProgramRunLineage> current_lineage;
        std::optional<std::string>       lin_id;
        if (pv3::is_v3_layout(run_layout)) {
            lin_id = reads.run_lineage_id(run_id);
        } else {
            lin_id = load_run_lineage_and_head(slot.connection, owner_scope, run_id, false).id;
        }
        if (lin_id) {
            const auto lin_layout = route_presence(detail::record_v3::StreamKind::Lineage, *lin_id);
            if (lin_layout == pv3::PostgresStreamLayout::V2) {
                seed_lineage_from_v2 = true;
                current_lineage      = load_current_lineage_head(slot.connection, owner_scope, *lin_id, false);
            } else if (pv3::is_v3_layout(lin_layout)) {
                current_lineage = reader.lineage(owner_scope, *lin_id);
            }
            if (!current_lineage) return ProgramTransitionPublishResult::Conflict;
        }
        takeover = detail::transition::prepare_takeover(owner_scope, run_id, expected_journal_head, expected_fence,
                                                        *current_run, *current_journal, current_lineage);
        if (!takeover) return ProgramTransitionPublishResult::Conflict;
        if (seed_run_from_v2) locks.run_update.insert(std::string(run_id));
        if (seed_lineage_from_v2 && lin_id) locks.lineage_update.insert(*lin_id);
        return std::nullopt;
    };
    const auto make_plan = [&](mv3::V3OrdinalStage& stage, mv3::V3ScopedLayout layout, const mv3::V3CodecEnv& env) {
        return mv3::plan_v3_takeover(
            stage, layout, env,
            mv3::TakeoverWrite{owner_scope, expected_journal_head, expected_fence, *takeover, expected_lease,
                               seed_run_from_v2, seed_lineage_from_v2, v2_head_terminal_result});
    };
    const auto committed = [&](bool) {
        run_record_cache.erase(owner_scope, run_id);
        own_heads.erase(owner_scope, run_id);
        if (takeover->run_lineage) own_heads.forget_lineage(owner_scope, takeover->run_lineage->lineage_id());
        return ProgramTransitionPublishResult::Published;
    };
    const auto               lock_plan = detail::transition::plan_takeover_locks(run_id);
    pv3::PostgresSeedRequest seed;
    seed.lineage_locks  = lock_plan.lineage_locks;
    seed.run_locks      = lock_plan.run_locks;
    seed.relation_locks = lock_plan.relation_locks;
    seed.runs.emplace_back(run_id);
    seed.new_runs.emplace_back(run_id);
    seed.run_lineages.emplace_back(run_id);
    return write_v3<ProgramTransitionPublishResult>(
        slot, owner_scope, test_hooks.get(), seed, evaluate, make_plan, committed);
}

template <class Planner>
ProgramChildRelationOutcome PostgreSQLProgramTransitionStore::Impl::relation_v3(
    std::string_view owner_scope, std::string_view parent_run_id, std::string_view child_run_id,
    std::uint64_t terminal_generation, std::string_view writer_run_id, Planner&& planner) {
    namespace pv3 = detail::postgres_v3;
    namespace mv3 = detail::memory_v3;
    const auto     test_hooks = current_hooks();
    auto           lease      = acquire_slot(should_pin_primary_for_write(test_hooks.get()));
    auto&          slot       = lease.slot();
    detail::transition::RelationPlan        planned;
    std::optional<ProgramChildRelationHead> head_before;
    bool                                    seed_relation_from_v2 = false;
    bool                                    parent_run_is_v2      = false;
    const auto route_presence = [&](detail::record_v3::StreamKind kind, std::string_view id) {
        return pv3::route_stream(write_presence(slot, kind, owner_scope, id));
    };
    const auto evaluate = [&](detail::transition::TransitionReads& reads, const mv3::V3Reader&, V2LockPlan& locks,
                              bool) -> std::optional<ProgramChildRelationOutcome> {
        planned = {};
        head_before.reset();
        seed_relation_from_v2 = false;
        parent_run_is_v2      = false;
        const std::string parent_lineage = program_run_lineage_id(owner_scope, parent_run_id);
        (void)route_presence(detail::record_v3::StreamKind::Lineage, parent_lineage);
        (void)route_presence(detail::record_v3::StreamKind::Run, parent_run_id);
        const auto rel_layout        = route_presence(detail::record_v3::StreamKind::Relation, parent_run_id);
        std::optional<pv3::PostgresStreamLayout> child_run_layout;
        if (!child_run_id.empty()) {
            child_run_layout = route_presence(detail::record_v3::StreamKind::Run, child_run_id);
            if (terminal_generation != 0) {
                const std::string child_lineage = program_run_lineage_id(owner_scope, child_run_id);
                (void)route_presence(detail::record_v3::StreamKind::Lineage, child_lineage);
            }
        }
        planned = planner(reads);
        if (planned.status != ProgramChildRelationStatus::Applied)
            return ProgramChildRelationOutcome{planned.status, planned.refusal, planned.row, planned.head};
        head_before           = reads.relation_head(parent_run_id, detail::transition::TransitionReads::Lock::Update);
        seed_relation_from_v2 = (rel_layout == pv3::PostgresStreamLayout::V2);
        if (planned.parent_read) {
            const auto active_parent_layout =
                route_presence(detail::record_v3::StreamKind::Run, planned.parent_read->run_id);
            parent_run_is_v2 = (active_parent_layout == pv3::PostgresStreamLayout::V2);
            if (parent_run_is_v2) locks.run_share.insert(planned.parent_read->run_id);
        }
        if (seed_relation_from_v2) locks.relation_update.insert(std::string(parent_run_id));
        if (child_run_layout && *child_run_layout == pv3::PostgresStreamLayout::V2) {
            locks.run_share.insert(std::string(child_run_id));
        }
        if (planned.row && planned.row->child().terminal_result) {
            const std::string writer_run(planned.row->child().terminal_result->run_id());
            if (!writer_run.empty() && writer_run != child_run_id &&
                route_presence(detail::record_v3::StreamKind::Run, writer_run) == pv3::PostgresStreamLayout::V2) {
                locks.run_share.insert(writer_run);
            }
        }
        return std::nullopt;
    };
    const auto make_plan = [&](mv3::V3OrdinalStage& stage, mv3::V3ScopedLayout layout, const mv3::V3CodecEnv& env) {
        return mv3::plan_v3_relation(stage, layout, env,
                                     mv3::RelationWrite{owner_scope, *planned.row, *planned.head,
                                                        head_before, planned.parent_read, seed_relation_from_v2,
                                                        parent_run_is_v2});
    };
    const auto committed = [&](bool) {
        return ProgramChildRelationOutcome{planned.status, planned.refusal, planned.row, planned.head};
    };
    const auto lock_plan = detail::transition::plan_relation_locks(owner_scope, parent_run_id, child_run_id,
                                                                   terminal_generation, writer_run_id);
    pv3::PostgresSeedRequest seed;
    seed.lineages                     = lock_plan.lineage_ids;
    seed.runs                         = lock_plan.run_ids;
    seed.relation_parents             = lock_plan.relation_parent_ids;
    for (const auto& p : seed.relation_parents) seed.relation_children_filter[p];
    if (!child_run_id.empty()) {
        seed.relation_children_filter[std::string(parent_run_id)].emplace_back(child_run_id);
    }
    seed.lineage_locks                = lock_plan.lineage_locks;
    seed.run_locks                    = lock_plan.run_locks;
    seed.relation_locks               = lock_plan.relation_locks;
    seed.generation_runs              = lock_plan.generation_runs;
    seed.needs_active_generation_runs = lock_plan.needs_active_generation_runs;
    seed.new_runs.emplace_back(parent_run_id);
    if (!child_run_id.empty()) seed.new_runs.emplace_back(child_run_id);
    return write_v3<ProgramChildRelationOutcome>(slot, owner_scope, test_hooks.get(), seed, evaluate, make_plan,
                                                 committed);
}

ProgramTransitionGcResult PostgreSQLProgramTransitionStore::Impl::collect_v3_garbage(
    std::string_view owner_scope, const ProgramTransitionGcOptions& options,
    const detail::postgres_v3::PostgresV3GcHooks& hooks) {
    check_process();
    if (!is_v3_format()) {
        ProgramTransitionGcResult blocked;
        blocked.status = ProgramTransitionGcStatus::BlockedByLegacyWriter;
        blocked.detail = "GC blocked by live v2 writer mode on store";
        return blocked;
    }
    bool mutated = false;
    struct MutatedResetGuard {
        const Impl&      impl;
        std::string_view owner_scope;
        bool&            mutated;
        ~MutatedResetGuard() {
            if (!mutated) return;
            impl.invalidate_caches_for_gc(owner_scope);
        }
    } reset_guard{*this, owner_scope, mutated};
    auto  lease = acquire_slot();
    auto& slot  = lease.slot();
    if (PQstatus(slot.connection) != CONNECTION_OK) reset_slot_connection(slot);
    if (!slot.v3_codec) {
        ProgramTransitionGcResult blocked;
        blocked.status = ProgramTransitionGcStatus::BlockedByLegacyWriter;
        blocked.detail = "GC blocked by live v2 writer mode on store";
        return blocked;
    }
    return detail::postgres_v3::run_postgres_v3_gc(
        slot.connection, *slot.v3_codec, owner_scope, options, hooks, pipeline_enabled, &mutated,
        [this, owner_scope] { invalidate_caches_for_gc(owner_scope); });
}

ProgramTransitionLegacyReencodeResult PostgreSQLProgramTransitionStore::Impl::reencode_finished_v2(
    std::string_view owner_scope, const ProgramTransitionLegacyReencodeOptions& options) {
    check_process();
    if (!is_v3_format()) {
        ProgramTransitionLegacyReencodeResult blocked;
        blocked.status = ProgramTransitionLegacyReencodeStatus::RequiresCurrentWriteFormat;
        blocked.detail = "reencode_finished_legacy_sync requires store write_format == 3";
        return blocked;
    }
    bool   mutated = false;
    struct MutatedResetGuard {
        const Impl&      impl;
        std::string_view owner_scope;
        bool&            mutated;
        ~MutatedResetGuard() {
            if (!mutated) return;
            impl.invalidate_caches_for_gc(owner_scope);
        }
    } reset_guard{*this, owner_scope, mutated};
    auto  lease = acquire_slot();
    auto& slot  = lease.slot();
    if (PQstatus(slot.connection) != CONNECTION_OK) reset_slot_connection(slot);
    if (!slot.v3_codec || !slot.v3_layout) {
        ProgramTransitionLegacyReencodeResult blocked;
        blocked.status = ProgramTransitionLegacyReencodeStatus::RequiresCurrentWriteFormat;
        blocked.detail = "reencode_finished_legacy_sync requires store write_format == 3";
        return blocked;
    }
    return detail::postgres_v3::run_postgres_v3_reencode(
        slot.connection, *slot.v3_codec, *slot.v3_layout, owner_scope, options, &mutated, [this, owner_scope] {
            v3_stored_write_format.store(detail::postgres_v3::schema::kV3WriteFormat, std::memory_order_relaxed);
            invalidate_caches_for_gc(owner_scope);
        });
}

ProgramChildRelationOutcome PostgreSQLProgramTransitionStore::insert_child_relation_sync(
    std::string_view owner_scope, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
    ProgramChildRecord child) {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::InsertChildRelation);
    if (owner_scope.empty() || parent_run_id.empty())
        return ProgramChildRelationOutcome{ProgramChildRelationStatus::Refused,
                                           ProgramChildRelationRefusal::Invalid, std::nullopt,
                                           std::nullopt};
    if (impl_->is_v3_format()) {
        return impl_->relation_v3(owner_scope, parent_run_id, child.child_run_id, child.terminal_generation, {},
                                  [&](detail::transition::TransitionReads& reads) {
                                      return detail::transition::plan_relation_insert(
                                          reads, owner_scope, parent_run_id, expected_parent_fence, child, false);
                                  });
    }
    auto  lease = impl_->acquire_slot();
    auto& slot  = lease.slot();
    for (;;) {
        const std::uint64_t write_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
        try {
            Transaction   transaction(slot.connection, &slot.session_identity);
            lock_owner(slot.connection, owner_scope);
            PostgresReads reads(slot.connection, owner_scope, &impl_->run_record_cache, nullptr,
                                impl_->cache_fence(write_epoch));
            auto          planned = detail::transition::plan_relation_insert(
                reads, owner_scope, parent_run_id, expected_parent_fence, child, false);
            if (planned.status == ProgramChildRelationStatus::Applied)
                apply_relation_writes(slot.connection, planned.row, planned.head, std::nullopt);
            transaction.commit();
            return ProgramChildRelationOutcome{planned.status, planned.refusal, std::move(planned.row),
                                               std::move(planned.head)};
        } catch (const PgError& error) {
            if (is_server_statement_error(slot.connection, error) &&
                (error.sqlstate() == SERIALIZATION_FAILURE || error.sqlstate() == UNIQUE_VIOLATION)) {
                continue;
            }
            throw;
        }
    }
}

ProgramChildRelationOutcome PostgreSQLProgramTransitionStore::update_child_relation_sync(
    std::string_view owner_scope, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
    std::optional<std::uint64_t> expected_row_version, ProgramChildRecord next) {
    impl_->check_process();
    detail::note_store_method(detail::StoreMethod::UpdateChildRelation);
    if (owner_scope.empty() || parent_run_id.empty())
        return ProgramChildRelationOutcome{ProgramChildRelationStatus::Refused,
                                           ProgramChildRelationRefusal::Invalid, std::nullopt,
                                           std::nullopt};
    if (impl_->is_v3_format()) {
        const std::string_view writer_run_id =
            next.terminal_result ? next.terminal_result->run_id() : std::string_view{};
        return impl_->relation_v3(owner_scope, parent_run_id, next.child_run_id, next.terminal_generation,
                                  writer_run_id, [&](detail::transition::TransitionReads& reads) {
                                      return detail::transition::plan_relation_update(
                                          reads, owner_scope, parent_run_id, expected_parent_fence,
                                          expected_row_version, next, nullptr);
                                  });
    }
    auto  lease = impl_->acquire_slot();
    auto& slot  = lease.slot();
    for (;;) {
        const std::uint64_t write_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
        try {
            Transaction   transaction(slot.connection, &slot.session_identity);
            lock_owner(slot.connection, owner_scope);
            PostgresReads reads(slot.connection, owner_scope, &impl_->run_record_cache, nullptr,
                                impl_->cache_fence(write_epoch));
            auto          planned = detail::transition::plan_relation_update(
                reads, owner_scope, parent_run_id, expected_parent_fence, expected_row_version, next, nullptr);
            if (planned.status == ProgramChildRelationStatus::Applied)
                apply_relation_writes(slot.connection, planned.row, planned.head, std::nullopt);
            transaction.commit();
            return ProgramChildRelationOutcome{planned.status, planned.refusal, std::move(planned.row),
                                               std::move(planned.head)};
        } catch (const PgError& error) {
            if (is_server_statement_error(slot.connection, error) && error.sqlstate() == SERIALIZATION_FAILURE) {
                continue;
            }
            throw;
        }
    }
}

ProgramTransitionPublishResult PostgreSQLProgramTransitionStore::compare_publish_sync(
    std::string_view owner_scope, std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication) {
    detail::note_store_method(detail::StoreMethod::ComparePublish);
    return compare_publish_impl(owner_scope, expected_journal_head, expected_fence,
                                std::move(publication), nullptr, nullptr, nullptr, nullptr);
}

ProgramTransitionPublishResult PostgreSQLProgramTransitionStore::compare_publish_execution_sync(
    std::string_view owner_scope, std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    std::optional<ProgramExecutionLease> expected_lease,
    std::optional<ProgramExecutionLease> next_lease) {
    detail::note_store_method(detail::StoreMethod::ComparePublishExecution);
    return compare_publish_impl(owner_scope, expected_journal_head, expected_fence,
                                std::move(publication), nullptr, nullptr,
                                expected_lease ? &*expected_lease : nullptr,
                                next_lease ? &*next_lease : nullptr);
}

ProgramTransitionPublishResult
PostgreSQLProgramTransitionStore::compare_publish_graph_safe_point_sync(
    std::string_view owner_scope, std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    const ProgramGraphSafePointEvidence& evidence,
    const GraphMigrationCapsule& capsule,
    const ProgramExecutionLease& execution_lease) {
    detail::note_store_method(detail::StoreMethod::ComparePublishGraphSafePoint);
    return compare_publish_impl(owner_scope, expected_journal_head, expected_fence,
                                std::move(publication), &evidence, &capsule, &execution_lease,
                                nullptr);
}

ProgramTransitionPublishResult
PostgreSQLProgramTransitionStore::compare_publish_takeover_sync(
    std::string_view owner_scope,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence) {
    detail::note_store_method(detail::StoreMethod::ComparePublishTakeover);
    return compare_publish_takeover_impl(owner_scope, run_id, expected_journal_head,
                                         expected_fence, nullptr);
}

ProgramTransitionPublishResult
PostgreSQLProgramTransitionStore::compare_publish_takeover_execution_sync(
    std::string_view owner_scope,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramExecutionLease expected_lease) {
    detail::note_store_method(detail::StoreMethod::ComparePublishTakeoverExecution);
    return compare_publish_takeover_impl(owner_scope, run_id, expected_journal_head,
                                         expected_fence, &expected_lease);
}

std::vector<ProgramPublicationMemberResult> PostgreSQLProgramTransitionStore::compare_publish_batch_sync(
    std::vector<ProgramPublicationCall> calls) {
    impl_->check_process();
    return SyncProgramTransitionStore::compare_publish_batch_sync(std::move(calls));
}

ProgramTransitionPublishResult
PostgreSQLProgramTransitionStore::compare_publish_takeover_impl(
    std::string_view owner_scope,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    const ProgramExecutionLease* expected_lease) {
    impl_->check_process();
    if (!detail::transition::valid_takeover_request(owner_scope, run_id, expected_journal_head,
                                                    expected_fence))
        return ProgramTransitionPublishResult::Conflict;
    // A takeover moves the run's head and its lineage head from under every hint of them.
    impl_->own_heads.erase(owner_scope, run_id);
    if (impl_->is_v3_format()) {
        return impl_->takeover_v3(owner_scope, run_id, expected_journal_head, expected_fence, expected_lease);
    }
    auto  lease = impl_->acquire_slot();
    auto& slot  = lease.slot();
    for (;;) {
        const std::uint64_t write_epoch = impl_->gc_invalidation_epoch.load(std::memory_order_acquire);
        try {
            Transaction transaction(slot.connection, &slot.session_identity);
            lock_owner(slot.connection, owner_scope);
            const auto loaded = load_head_and_lease_for_update(
                slot.connection, owner_scope, run_id, &impl_->run_record_cache, impl_->cache_fence(write_epoch));
            const auto& current = loaded.head;
            if (!current ||
                !detail::transition::takeover_lease_binds(owner_scope, current->run_record,
                                                          loaded.lease ? &*loaded.lease : nullptr,
                                                          expected_lease)) {
                transaction.commit();
                return ProgramTransitionPublishResult::Conflict;
            }
            std::optional<ProgramRunLineage> current_lineage;
            {
                auto read = load_run_lineage_and_head(slot.connection, owner_scope, run_id, true);
                if (read.id) {
                    if (!read.head) {
                        transaction.commit();
                        return ProgramTransitionPublishResult::Conflict;
                    }
                    current_lineage = std::move(read.head);
                }
            }
            auto takeover = detail::transition::prepare_takeover(
                owner_scope, run_id, expected_journal_head, expected_fence, current->run_record,
                current->journal_record, current_lineage);
            if (!takeover) {
                transaction.commit();
                return ProgramTransitionPublishResult::Conflict;
            }
            const std::string run_record_bytes(detail::RunRecordAccess::canonical_bytes(takeover->run_record));
            update_head(slot.connection, owner_scope, run_id, run_record_bytes,
                        takeover->journal_record, current->migration_plan, "");
            if (takeover->run_lineage) {
                update_lineage_head(slot.connection, *takeover->run_lineage);
                insert_lineage_history(slot.connection, *takeover->run_lineage);
            }
            if (expected_lease) exec_write(slot.connection, delete_execution_lease_statement(*expected_lease));
            transaction.commit();
            {
                std::lock_guard cache_lock(impl_->cache_fence_mutex);
                impl_->run_record_cache.erase(owner_scope, run_id);
                if (takeover->run_lineage) impl_->own_heads.forget_lineage(owner_scope, takeover->run_lineage->lineage_id());
            }
            return ProgramTransitionPublishResult::Published;
        } catch (const PgError& error) {
            if (is_server_statement_error(slot.connection, error) && error.sqlstate() == SERIALIZATION_FAILURE) {
                continue;
            }
            throw;
        }
    }
}

ProgramTransitionPublishResult PostgreSQLProgramTransitionStore::compare_publish_impl(
    std::string_view owner_scope, std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    const ProgramGraphSafePointEvidence* safe_point_evidence,
    const GraphMigrationCapsule* safe_point_capsule,
    const ProgramExecutionLease* expected_lease,
    const ProgramExecutionLease* next_lease) {
    impl_->check_process();
    if (impl_->is_v3_format()) {
        return impl_->publish_v3(owner_scope, expected_journal_head, expected_fence, publication, safe_point_evidence,
                                 safe_point_capsule, expected_lease, next_lease);
    }
    const auto publication_bytes = detail::transition::prepare_transition(
        owner_scope, expected_journal_head, expected_fence, publication, safe_point_evidence, safe_point_capsule,
        expected_lease, next_lease);
    if (!publication_bytes) return ProgramTransitionPublishResult::Conflict;
    const PublishArgs call{owner_scope, expected_journal_head, expected_fence, publication, *publication_bytes,
                           safe_point_evidence, safe_point_capsule, expected_lease, next_lease};
    return impl_->options.batched_publication ? impl_->publish_batched(call) : impl_->publish_sequential(call);
}

std::uint64_t PostgreSQLProgramTransitionStore::late_lock_count() const noexcept {
    if (!impl_ || impl_->opened.inherited()) return 0;
    return impl_->late_locks.load(std::memory_order_relaxed);
}

std::uint64_t PostgreSQLProgramTransitionStore::statements_sent() const noexcept {
    if (!impl_ || impl_->opened.inherited()) return 0;
    std::lock_guard lock(impl_->pool_mutex);
    std::uint64_t   total = impl_->retired_transition_statements;
    for (const auto& s : impl_->pool) {
        if (s->counters) {
            total += detail::transition_statements_of(s->counters) - s->open_transition_statements;
        }
    }
    return total;
}

std::uint64_t PostgreSQLProgramTransitionStore::pipeline_syncs_sent() const noexcept {
    if (!impl_ || impl_->opened.inherited()) return 0;
    std::lock_guard lock(impl_->pool_mutex);
    std::uint64_t   total = impl_->retired_pipeline_syncs;
    for (const auto& s : impl_->pool) {
        if (s->counters) {
            total += detail::wire_counters_of(s->counters).pipeline_syncs - s->open_pipeline_syncs;
        }
    }
    return total;
}

ProgramTransitionGcResult PostgreSQLProgramTransitionStore::collect_garbage_sync(
    std::string_view owner_scope, const ProgramTransitionGcOptions& options) {
    return impl_->collect_v3_garbage(owner_scope, options, {});
}

ProgramTransitionLegacyReencodeResult PostgreSQLProgramTransitionStore::reencode_finished_legacy_sync(
    std::string_view owner_scope, const ProgramTransitionLegacyReencodeOptions& options) {
    return impl_->reencode_finished_v2(owner_scope, options);
}

namespace detail {

PgWireCounters PostgresStoreTestAccess::open_wire_counters(
    const PostgreSQLProgramTransitionStore& store) noexcept {
    return (store.impl_ && !store.impl_->opened.inherited()) ? store.impl_->open_wire_counters : PgWireCounters{};
}

bool PostgresStoreTestAccess::has_v3_bootstrap(
    const PostgreSQLProgramTransitionStore& store) noexcept {
    return store.impl_ && !store.impl_->opened.inherited() && store.impl_->v3_bootstrap.has_value();
}

memory_v3::ScopeStats PostgresStoreTestAccess::v3_scope_stats(const PostgreSQLProgramTransitionStore& store) noexcept {
    if (!store.impl_ || store.impl_->opened.inherited()) return {};
    std::lock_guard       lock(store.impl_->pool_mutex);
    memory_v3::ScopeStats total = store.impl_->retired_scope_stats;
    if (store.impl_->shared_v3_cache) {
        PostgreSQLProgramTransitionStore::Impl::add_scope_stats(total, store.impl_->shared_v3_cache->scope_stats());
    }
    return total;
}

PostgresStoreTestAccess::StoreCounters PostgresStoreTestAccess::store_counters(
    const PostgreSQLProgramTransitionStore& store) noexcept {
    if (!store.impl_ || store.impl_->opened.inherited()) return StoreCounters{};
    std::lock_guard       lock(store.impl_->pool_mutex);
    if (store.impl_->pool.empty()) return StoreCounters{};
    PgWireCounters        wire  = store.impl_->retired_wire_counters;
    memory_v3::ScopeStats scope = store.impl_->retired_scope_stats;
    for (const auto& s : store.impl_->pool) {
        if (s->counters) {
            const auto wc = detail::wire_counters_of(s->counters);
            wire.statements += wc.statements;
            wire.round_trips += wc.round_trips;
            wire.pipeline_syncs += wc.pipeline_syncs;
        }
    }
    if (store.impl_->shared_v3_cache) {
        PostgreSQLProgramTransitionStore::Impl::add_scope_stats(scope, store.impl_->shared_v3_cache->scope_stats());
    }
    return StoreCounters{wire, scope};
}

std::uint64_t PostgresStoreTestAccess::v3_replay_fetch_statements(
    const PostgreSQLProgramTransitionStore& store) noexcept {
    if (!store.impl_ || store.impl_->opened.inherited()) return 0U;
    std::lock_guard lock(store.impl_->pool_mutex);
    std::uint64_t   total = store.impl_->retired_replay_fetches;
    for (const auto& s : store.impl_->pool) {
        if (s->v3_layout) total += s->v3_layout->replay_fetch_statements();
    }
    return total;
}

void PostgresStoreTestAccess::reconfigure_v3_codec(PostgreSQLProgramTransitionStore& store,
                                                   const record_v3::Configuration&   configuration) {
    if (!store.impl_) return;
    store.impl_->check_process();
    store.impl_->reconfigure_v3_codec(configuration);
}

void PostgresStoreTestAccess::arm_v3_fault(PostgreSQLProgramTransitionStore& store,
                                           ProgramTransitionFaultPoint       point) {
    if (!store.impl_) return;
    store.impl_->check_process();
    std::lock_guard lock(store.impl_->hooks_mutex);
    store.impl_->armed_v3_fault = point;
}

void PostgresStoreTestAccess::clear_v3_faults(PostgreSQLProgramTransitionStore& store) noexcept {
    if (!store.impl_ || store.impl_->opened.inherited()) return;
    std::lock_guard lock(store.impl_->hooks_mutex);
    store.impl_->armed_v3_fault.reset();
}

bool PostgresStoreTestAccess::has_armed_v3_fault(const PostgreSQLProgramTransitionStore& store) noexcept {
    if (!store.impl_ || store.impl_->opened.inherited()) return false;
    std::lock_guard lock(store.impl_->hooks_mutex);
    return store.impl_->armed_v3_fault.has_value();
}

std::string PostgresStoreTestAccess::sha256_bytes(std::string_view value) {
    return memory_v3::index_digest(value);
}

std::uint64_t PostgresStoreTestAccess::v3_write_retries(const PostgreSQLProgramTransitionStore& store) noexcept {
    return (store.impl_ && !store.impl_->opened.inherited()) ? store.impl_->v3_retries.load(std::memory_order_relaxed)
                                                             : 0U;
}

std::string PostgresStoreTestAccess::v3_last_retry_cause(const PostgreSQLProgramTransitionStore& store) {
    if (!store.impl_) return {};
    store.impl_->check_process();
    std::lock_guard lock(store.impl_->stats_mutex);
    return store.impl_->v3_last_retry_cause;
}

PgWireCounters PostgresStoreTestAccess::v3_last_commit_spent(const PostgreSQLProgramTransitionStore& store) noexcept {
    if (!store.impl_ || store.impl_->opened.inherited()) return {};
    std::lock_guard lock(store.impl_->stats_mutex);
    return store.impl_->v3_last_commit_spent;
}

std::uint64_t PostgresStoreTestAccess::v3_read_pipelines(const PostgreSQLProgramTransitionStore& store) noexcept {
    return (store.impl_ && !store.impl_->opened.inherited())
               ? store.impl_->v3_read_pipelines.load(std::memory_order_relaxed)
               : 0U;
}

std::uint64_t PostgresStoreTestAccess::v3_read_retries(const PostgreSQLProgramTransitionStore& store) noexcept {
    return (store.impl_ && !store.impl_->opened.inherited())
               ? store.impl_->v3_read_retries.load(std::memory_order_relaxed)
               : 0U;
}

std::uint64_t PostgresStoreTestAccess::v3_read_misses(const PostgreSQLProgramTransitionStore& store) noexcept {
    return (store.impl_ && !store.impl_->opened.inherited())
               ? store.impl_->v3_read_misses.load(std::memory_order_relaxed)
               : 0U;
}

std::string PostgresStoreTestAccess::v3_last_read_miss(const PostgreSQLProgramTransitionStore& store) {
    if (!store.impl_) return {};
    store.impl_->check_process();
    std::lock_guard lock(store.impl_->stats_mutex);
    return store.impl_->v3_last_read_miss;
}

postgres_v3::PostgresLayoutSource* PostgresStoreTestAccess::v3_layout(PostgreSQLProgramTransitionStore& store) noexcept {
    if (!store.impl_ || store.impl_->opened.inherited()) return nullptr;
    std::lock_guard lock(store.impl_->pool_mutex);
    return store.impl_->pool.empty() ? nullptr : store.impl_->pool[0]->v3_layout.get();
}

#if defined(NEOGRAPH_PROGRAM_TESTING)
void PostgresStoreTestAccess::set_v3_read_hooks(PostgreSQLProgramTransitionStore& store,
                                                std::vector<std::string> after_snapshot,
                                                std::function<void()>    before_read_again) {
    if (!store.impl_) return;
    store.impl_->check_process();
    std::lock_guard lock(store.impl_->hooks_mutex);
    store.impl_->v3_read_hooks = {std::move(after_snapshot), std::move(before_read_again), false};
}

void PostgresStoreTestAccess::fail_next_v3_read_pipeline_leave(PostgreSQLProgramTransitionStore& store) {
    if (!store.impl_) return;
    store.impl_->check_process();
    std::lock_guard lock(store.impl_->hooks_mutex);
    store.impl_->v3_read_hooks.fail_pipeline_leave = true;
}

void PostgresStoreTestAccess::record_v3_reads(PostgreSQLProgramTransitionStore& store, bool recording) {
    if (!store.impl_) return;
    store.impl_->check_process();
    store.impl_->v3_record_reads.store(recording, std::memory_order_relaxed);
}

void PostgresStoreTestAccess::set_v3_reads_ask_for_everything(PostgreSQLProgramTransitionStore& store, bool everything) {
    if (!store.impl_) return;
    store.impl_->check_process();
    store.impl_->v3_reads_ask_for_everything.store(everything, std::memory_order_relaxed);
}

std::vector<postgres_v3::PostgresSeedLog> PostgresStoreTestAccess::take_v3_read_log(PostgreSQLProgramTransitionStore& store) {
    if (!store.impl_) return {};
    store.impl_->check_process();
    std::lock_guard lock(store.impl_->stats_mutex);
    return std::exchange(store.impl_->v3_read_log, {});
}

std::vector<postgres_v3::PostgresSeedLog> PostgresStoreTestAccess::take_v3_write_seed_log(
    PostgreSQLProgramTransitionStore& store) {
    if (!store.impl_) return {};
    store.impl_->check_process();
    std::lock_guard lock(store.impl_->stats_mutex);
    return std::exchange(store.impl_->v3_write_seed_log, {});
}
#endif

std::uint64_t PostgresStoreTestAccess::v3_seed_misses(const PostgreSQLProgramTransitionStore& store) noexcept {
    return (store.impl_ && !store.impl_->opened.inherited())
               ? store.impl_->v3_seed_misses.load(std::memory_order_relaxed)
               : 0U;
}

std::string PostgresStoreTestAccess::v3_last_seed_miss(const PostgreSQLProgramTransitionStore& store) {
    if (!store.impl_) return {};
    store.impl_->check_process();
    std::lock_guard lock(store.impl_->stats_mutex);
    return store.impl_->v3_last_seed_miss;
}

std::uint64_t PostgresStoreTestAccess::v3_history_reads(const PostgreSQLProgramTransitionStore& store) noexcept {
    return (store.impl_ && !store.impl_->opened.inherited())
               ? store.impl_->v3_history_reads.load(std::memory_order_relaxed)
               : 0U;
}

void PostgresStoreTestAccess::set_v3_seeding(PostgreSQLProgramTransitionStore& store, bool seeding) {
    if (!store.impl_) return;
    store.impl_->check_process();
    store.impl_->v3_seeding.store(seeding, std::memory_order_relaxed);
}

std::uint64_t PostgresStoreTestAccess::v3_commit_refusals(const PostgreSQLProgramTransitionStore& store) noexcept {
    return (store.impl_ && !store.impl_->opened.inherited())
               ? store.impl_->v3_commit_refusals.load(std::memory_order_relaxed)
               : 0U;
}

bool PostgresStoreTestAccess::recheck_ended_old_session(const PostgreSQLProgramTransitionStore& store) noexcept {
    return store.impl_ && !store.impl_->opened.inherited() &&
           store.impl_->last_recheck_ended_old_session.load(std::memory_order_relaxed);
}

std::size_t PostgresStoreTestAccess::open_pool_connections(const PostgreSQLProgramTransitionStore& store) noexcept {
    if (!store.impl_ || store.impl_->opened.inherited()) return 0U;
    std::lock_guard lock(store.impl_->pool_mutex);
    return store.impl_->pool.size();
}

ProgramTransitionGcResult PostgresStoreTestAccess::collect_garbage_with_hooks(
    PostgreSQLProgramTransitionStore& store, std::string_view owner_scope, const ProgramTransitionGcOptions& options,
    const postgres_v3::PostgresV3GcHooks& hooks) {
    if (!store.impl_) return {};
    return store.impl_->collect_v3_garbage(owner_scope, options, hooks);
}

std::string PostgresStoreTestAccess::v3_last_lost_commit_status(const PostgreSQLProgramTransitionStore& store) {
    if (!store.impl_) return {};
    store.impl_->check_process();
    std::lock_guard lock(store.impl_->stats_mutex);
    return store.impl_->v3_last_lost_commit_status;
}

PGconn* PostgresStoreTestAccess::connection_handle(PostgreSQLProgramTransitionStore& store) noexcept {
    if (!store.impl_ || store.impl_->opened.inherited()) return nullptr;
    std::lock_guard lock(store.impl_->pool_mutex);
    return store.impl_->pool.empty() ? nullptr : store.impl_->pool[0]->connection;
}

int PostgresStoreTestAccess::recorded_session_pid(const PostgreSQLProgramTransitionStore& store) noexcept {
    if (!store.impl_ || store.impl_->opened.inherited()) return 0;
    std::lock_guard lock(store.impl_->stats_mutex);
    return store.impl_->primary_session_identity.pid;
}

std::string PostgresStoreTestAccess::recorded_session_backend_start(
    const PostgreSQLProgramTransitionStore& store) {
    if (!store.impl_) return {};
    store.impl_->check_process();
    std::lock_guard lock(store.impl_->stats_mutex);
    return store.impl_->primary_session_identity.backend_start;
}

struct PostgresStoreTestAccess::StoreTransaction::State {
    Transaction tx;
    explicit State(PGconn* conn, SessionIdentity* identity = nullptr) : tx(conn, identity) {}
};

PostgresStoreTestAccess::StoreTransaction::StoreTransaction(PGconn* connection)
    : state_(std::make_unique<State>(connection, nullptr)) {}

PostgresStoreTestAccess::StoreTransaction::StoreTransaction(PostgreSQLProgramTransitionStore& store)
    : state_([&] {
          PGconn*          conn = nullptr;
          SessionIdentity* id   = nullptr;
          if (store.impl_) {
              store.impl_->check_process();
              std::lock_guard lock(store.impl_->pool_mutex);
              if (!store.impl_->pool.empty()) {
                  conn = store.impl_->pool[0]->connection;
                  id   = &store.impl_->pool[0]->session_identity;
              }
          }
          return std::make_unique<State>(conn, id);
      }()) {}

PostgresStoreTestAccess::StoreTransaction::~StoreTransaction() = default;

void PostgresStoreTestAccess::StoreTransaction::commit() {
    state_->tx.commit();
}

bool PostgresStoreTestAccess::supports_runtime_batching(const PostgreSQLProgramTransitionStore& store) noexcept {
#if !NEOGRAPH_BUILD_THREADS
    (void)store;
    return false;
#else
    return store.impl_ && !store.impl_->opened.inherited() && store.impl_->is_v3_format() &&
           store.impl_->pipeline_enabled && detail::pipeline_mode_supported();
#endif
}

std::optional<std::vector<ProgramPublicationMemberResult>> PostgresStoreTestAccess::try_compare_publish_batch(
    PostgreSQLProgramTransitionStore& store, std::vector<ProgramPublicationCall>& calls) {
    if (!store.impl_) return std::nullopt;
    return store.impl_->compare_publish_batch_v3(calls);
}

std::optional<std::vector<ProgramPublicationMemberResult>> PostgresStoreTestAccess::try_compare_publish_prepared_batch(
    PostgreSQLProgramTransitionStore& store, std::vector<PreparedPublicationCall>& calls) {
    if (!store.impl_) return std::nullopt;
    return store.impl_->compare_publish_batch_v3_prepared(calls);
}

std::optional<ProgramPublicationMemberResult> PostgresStoreTestAccess::try_compare_publish_prepared_single(
    PostgreSQLProgramTransitionStore& store, PreparedPublicationCall& call) {
    if (!store.impl_) return std::nullopt;
    return store.impl_->compare_publish_v3_prepared_single(call);
}

namespace {

bool pg_runtime_batch_eligible(const ProgramTransitionStore& store) noexcept {
    const auto* pg = dynamic_cast<const PostgreSQLProgramTransitionStore*>(&store);
    return pg != nullptr && PostgresStoreTestAccess::supports_runtime_batching(*pg);
}

std::optional<std::vector<ProgramPublicationMemberResult>> pg_batch_dispatch(
    SyncProgramTransitionStore& store, std::vector<ProgramPublicationCall>& calls) {
    auto* pg = dynamic_cast<PostgreSQLProgramTransitionStore*>(&store);
    if (!pg) return std::nullopt;
    return PostgresStoreTestAccess::try_compare_publish_batch(*pg, calls);
}

std::optional<std::vector<ProgramPublicationMemberResult>> pg_prepared_batch_dispatch(
    SyncProgramTransitionStore& store, std::vector<PreparedPublicationCall>& calls) {
    auto* pg = dynamic_cast<PostgreSQLProgramTransitionStore*>(&store);
    if (!pg) return std::nullopt;
    return PostgresStoreTestAccess::try_compare_publish_prepared_batch(*pg, calls);
}

std::optional<ProgramPublicationMemberResult> pg_prepared_single_dispatch(
    SyncProgramTransitionStore& store, PreparedPublicationCall& call) {
    auto* pg = dynamic_cast<PostgreSQLProgramTransitionStore*>(&store);
    if (!pg) return std::nullopt;
    return PostgresStoreTestAccess::try_compare_publish_prepared_single(*pg, call);
}

const bool kRegisteredPostgresRuntimeBatch = [] {
    register_postgres_runtime_batch_check(&pg_runtime_batch_eligible);
    register_postgres_batch_dispatch(&pg_batch_dispatch);
    register_postgres_prepared_batch_dispatch(&pg_prepared_batch_dispatch);
    register_postgres_prepared_single_dispatch(&pg_prepared_single_dispatch);
    return true;
}();

}  // namespace

}  // namespace detail

namespace detail::postgres_v3 {

detail::PgWireCounters store_open_wire_counters(const PostgreSQLProgramTransitionStore& store) noexcept {
    return detail::PostgresStoreTestAccess::open_wire_counters(store);
}

detail::PgWireCounters run_legacy_v2_open_sequence(PGconn* connection) {
    if (!connection) {
        throw std::invalid_argument("PostgreSQL legacy open baseline requires a non-null connection");
    }
    if (!is_clean_idle_connection(connection)) {
        throw std::runtime_error("PostgreSQL legacy open baseline requires a clean idle connection");
    }
    const auto      start = detail::wire_counters_of(connection);
    SessionIdentity identity;
    open_legacy_v2_connection(connection, &identity, false);
    return detail::wire_counters_of(connection) - start;
}

detail::PgWireCounters run_legacy_v2_existing_open_sequence(PGconn* connection) {
    if (!connection) {
        throw std::invalid_argument("PostgreSQL legacy existing open baseline requires a non-null connection");
    }
    if (!is_clean_idle_connection(connection)) {
        throw std::runtime_error("PostgreSQL legacy existing open baseline requires a clean idle connection");
    }
    const auto      start = detail::wire_counters_of(connection);
    SessionIdentity identity;
    open_legacy_v2_connection(connection, &identity, true);
    return detail::wire_counters_of(connection) - start;
}

}  // namespace detail::postgres_v3

std::vector<int> PostgreSQLProgramTransitionStore::connection_backend_pids() const {
    impl_->check_process();
    std::lock_guard<std::mutex> lock(impl_->pool_mutex);
    std::vector<int>            pids;
    pids.reserve(impl_->pool.size());
    for (const auto& s : impl_->pool) {
        const int pid = s->backend_pid.load(std::memory_order_relaxed);
        if (pid > 0) pids.push_back(pid);
    }
    return pids;
}

void PostgreSQLProgramTransitionStore::Impl::note_published(
    const PublishArgs& call, const std::string& run_id, const std::string& run_record_bytes,
    std::optional<detail::OwnHeadHints::HintAndVouched> previous_entry, bool run_existed,
    std::uint64_t write_epoch) {
    std::lock_guard cache_lock(cache_fence_mutex);
    if (gc_invalidation_epoch.load(std::memory_order_acquire) != write_epoch) {
        run_record_cache.erase(call.owner_scope, run_id);
        own_heads.erase(call.owner_scope, run_id);
        return;
    }
    const auto& publication = call.publication;
    if (publication.run_generation)
        generations.put(call.owner_scope, publication.run_generation->lineage_id(),
                        publication.run_generation->generation(), *publication.run_generation);
    if (publication.run_record.terminal_result() || publication.run_record.has_runtime_overlay())
        run_record_cache.erase(call.owner_scope, run_id);
    else
        run_record_cache.put(call.owner_scope, run_id, run_record_bytes, publication.run_record);
    const std::optional<ProgramOwnHeadHint> previous_hint =
        previous_entry ? std::optional<ProgramOwnHeadHint>(previous_entry->hint) : std::nullopt;
    detail::record_published_head(
        own_heads, call.owner_scope, run_id, call.expected_journal_head, previous_hint,
        publication, run_existed, previous_entry ? std::move(previous_entry->vouched) : nullptr);
}

PostgreSQLProgramTransitionStore::Impl::ValidatedAttempt
PostgreSQLProgramTransitionStore::Impl::read_and_validate_sequential(
    PoolSlot& slot, const PublishArgs& call, const std::string& run_id,
    const std::optional<detail::OwnHeadHints::HintAndVouched>& previous_entry,
    std::uint64_t write_epoch, detail::PublicationTestHooks* test_hooks) {
    const auto& owner_scope = call.owner_scope;
    const auto& publication = call.publication;
    if (!(test_hooks && test_hooks->skip_owner_lock)) lock_owner(slot.connection, owner_scope);
    auto locked = load_head_and_lease_for_update(slot.connection, owner_scope, run_id, &run_record_cache,
                                                 cache_fence(write_epoch));
    if (test_hooks && test_hooks->after_reads) test_hooks->after_reads();
    const auto& current       = locked.head;
    const auto& current_lease = locked.lease;

    std::optional<detail::transition::CurrentHead> head;
    if (current)
        head.emplace(detail::transition::CurrentHead{current->run_record, current->journal_record,
                                                     current->migration_plan,
                                                     current->last_publication_bytes});
    PostgresReads reads(slot.connection, owner_scope, &run_record_cache, &generations, cache_fence(write_epoch));
    reads.know_head(run_id, current ? &current->run_record : nullptr);
    const bool stored_history_vouched =
        current && previous_entry &&
        previous_entry->hint.journal_record.id == current->journal_record.id;
    ValidatedAttempt out;
    out.verdict = detail::transition::validate_transition(
        {owner_scope, call.expected_journal_head, call.expected_fence, publication, call.publication_bytes,
         call.safe_point_evidence, call.safe_point_capsule, call.expected_lease, call.next_lease,
         stored_history_vouched},
        head ? &*head : nullptr, current_lease ? &*current_lease : nullptr, reads, out.plan);
    out.current = std::move(locked.head);
    return out;
}

PostgreSQLProgramTransitionStore::Impl::ValidatedAttempt
PostgreSQLProgramTransitionStore::Impl::read_and_validate_batched(
    PoolSlot& slot, const PublishArgs& call, const std::string& run_id,
    const std::optional<detail::OwnHeadHints::HintAndVouched>& previous_entry,
    std::uint64_t write_epoch, detail::PublicationTestHooks* test_hooks) {
    const auto& owner_scope = call.owner_scope;
    const auto& publication = call.publication;
    detail::transition::TransitionRequest request{
        owner_scope, call.expected_journal_head, call.expected_fence, publication, call.publication_bytes,
        call.safe_point_evidence, call.safe_point_capsule, call.expected_lease, call.next_lease, false};
    const auto lock_plan = detail::transition::plan_publication_locks(request);
    const auto groups    = read_group_statements(
        owner_scope, lock_plan, publication.commands.empty() ? std::string_view() : std::string_view(run_id));

    std::vector<SqlStatement> first_batch;
    first_batch.push_back({std::string(detail::postgres_v3::schema::kBeginRepeatableReadSql), {}, {}, "BEGIN"});
    if (!(test_hooks && test_hooks->skip_owner_lock)) first_batch.push_back(lock_owner_statement(owner_scope));
    const auto group_offset = first_batch.size();
    for (const auto& group : groups) first_batch.push_back(group.statement);
    auto first_results = run_statements(slot.connection, first_batch, pipeline_enabled, test_hooks);
    std::vector<PgResult> results;
    results.reserve(groups.size());
    for (std::size_t index = group_offset; index < first_results.size(); ++index)
        results.push_back(std::move(first_results[index]));
    BatchedPostgresReads reads(slot.connection, owner_scope, &run_record_cache, &generations, &late_locks,
                               cache_fence(write_epoch));
    seed_read_groups(owner_scope, run_id, lock_plan, groups, results, &run_record_cache, reads,
                     cache_fence(write_epoch));
    if (test_hooks && test_hooks->after_reads) test_hooks->after_reads();

    const auto& current       = reads.head_of(run_id);
    const auto& current_lease = reads.lease_of(run_id);
    std::optional<detail::transition::CurrentHead> head;
    if (current)
        head.emplace(detail::transition::CurrentHead{current->run_record, current->journal_record,
                                                     current->migration_plan,
                                                     current->last_publication_bytes});
    reads.know_head(run_id, current ? &current->run_record : nullptr);
    request.stored_history_vouched =
        current && previous_entry &&
        previous_entry->hint.journal_record.id == current->journal_record.id;
    ValidatedAttempt out;
    out.verdict = detail::transition::validate_transition(
        request, head ? &*head : nullptr, current_lease ? &*current_lease : nullptr, reads, out.plan);
    out.current = current;
    return out;
}

std::optional<ProgramTransitionPublishResult> PostgreSQLProgramTransitionStore::Impl::recheck_after_lost_commit(
    PoolSlot& slot, const PublishArgs& call, const std::string& run_id, const std::string& run_record_bytes,
    std::optional<detail::OwnHeadHints::HintAndVouched>& previous_entry, bool run_existed,
    SessionIdentity old_session, std::uint64_t write_epoch, detail::PublicationTestHooks* test_hooks) {
    reset_slot_connection(slot);
    if (!is_clean_idle_connection(slot.connection) || !old_session.known() ||
        (test_hooks && test_hooks->unknown_session_identity))
        throw ProgramTransitionOutcomeUnknown(
            "PostgreSQL Program transition outcome cannot be checked without a live replacement session and previous "
            "session identity");
    try {
        last_recheck_ended_old_session.store(
            end_session_unless_it_waits_for_standby(slot.connection, old_session, test_hooks),
            std::memory_order_relaxed);
    } catch (...) {
        if (!is_clean_idle_connection(slot.connection)) reset_slot_connection(slot);
        throw ProgramTransitionOutcomeUnknown(
            "PostgreSQL Program transition outcome check could not fence the previous session");
    }

    ValidatedAttempt validated;
    try {
        for (;;) {
            try {
                if (options.batched_publication) {
                    Transaction recheck(slot.connection, Transaction::BegunByBatch{}, &slot.session_identity);
                    validated = read_and_validate_batched(slot, call, run_id, previous_entry, write_epoch, nullptr);
                    recheck.commit();
                } else {
                    Transaction recheck(slot.connection, &slot.session_identity);
                    validated = read_and_validate_sequential(slot, call, run_id, previous_entry, write_epoch, nullptr);
                    recheck.commit();
                }
                break;
            } catch (const PgError& error) {
                if (is_server_statement_error(slot.connection, error) && error.sqlstate() == SERIALIZATION_FAILURE) {
                    continue;
                }
                throw;
            }
        }
    } catch (...) {
        throw ProgramTransitionOutcomeUnknown(
            "PostgreSQL Program transition outcome check failed while reading stored state");
    }

    switch (validated.verdict) {
    case detail::transition::TransitionVerdict::AlreadyPresent:
        note_published(call, run_id, run_record_bytes, std::move(previous_entry), run_existed, write_epoch);
        return ProgramTransitionPublishResult::Published;
    case detail::transition::TransitionVerdict::Conflict:
        return ProgramTransitionPublishResult::Conflict;
    case detail::transition::TransitionVerdict::Proceed:
        return std::nullopt;
    }
    return std::nullopt;
}

ProgramTransitionPublishResult PostgreSQLProgramTransitionStore::Impl::publish_sequential(const PublishArgs& call) {
    const auto&                                   owner_scope = call.owner_scope;
    const auto&                                   publication = call.publication;
    const std::string                             run_id      = publication.run_record.run_id();
    const auto                                    test_hooks  = current_hooks();
    auto                                          previous_entry = own_heads.take_with_vouched(owner_scope, run_id);
    auto                                          lease       = acquire_slot();
    auto&                                         slot        = lease.slot();
    const auto                                    old_session = slot.session_identity;
    for (;;) {
        const std::uint64_t write_epoch = gc_invalidation_epoch.load(std::memory_order_acquire);
        Transaction         transaction(slot.connection, &slot.session_identity);
        ValidatedAttempt validated;
        try {
            validated = read_and_validate_sequential(slot, call, run_id, previous_entry, write_epoch, test_hooks.get());
        } catch (const PgError& error) {
            if (!(test_hooks && test_hooks->skip_owner_lock) &&
                is_server_statement_error(slot.connection, error) && error.sqlstate() == SERIALIZATION_FAILURE) {
                continue;
            }
            throw;
        }
        switch (validated.verdict) {
        case detail::transition::TransitionVerdict::Conflict:
            transaction.commit();
            return ProgramTransitionPublishResult::Conflict;
        case detail::transition::TransitionVerdict::AlreadyPresent:
            transaction.commit();
            return ProgramTransitionPublishResult::AlreadyPresent;
        case detail::transition::TransitionVerdict::Proceed:
            break;
        }
        if (test_hooks && test_hooks->before_write) test_hooks->before_write();

        const std::string run_record_bytes(detail::RunRecordAccess::canonical_bytes(publication.run_record));
        if (test_hooks) {
            for (const auto& sql : test_hooks->extra_write_statements)
                exec_write(slot.connection, SqlStatement{sql, {}, {}, {}});
            if (test_hooks->fail_write)
                exec_write(slot.connection,
                           SqlStatement{"INSERT INTO neograph_program_transition_run_heads_v2(owner_scope, run_id) "
                                        "VALUES(NULL, NULL)",
                                        {}, {}, {}});
        }
        const bool inserts_absent_rows =
            !validated.current ||
            (publication.run_lineage && (!validated.plan.lineage_head_exists || !validated.plan.run_lineage_recorded));
        try {
            for (const auto& statement :
                 publication_write_statements(call, run_id, run_record_bytes, validated.current, validated.plan))
                exec_write(slot.connection, statement);
        } catch (const PgError& error) {
            if (!(test_hooks && test_hooks->skip_owner_lock) && inserts_absent_rows &&
                is_server_statement_error(slot.connection, error) && error.sqlstate() == UNIQUE_VIOLATION) {
                continue;
            }
            throw;
        }
        if (test_hooks && test_hooks->before_commit) test_hooks->before_commit();
        try {
            transaction.commit(test_hooks ? &test_hooks->after_send : nullptr,
                               test_hooks && test_hooks->fail_commit_send);
        } catch (const detail::PgTransactionError&) {
            throw;
        } catch (const detail::postgres_v3::PostgresV3Error&) {
            throw;
        } catch (const PgError& error) {
            if (is_server_statement_error(slot.connection, error)) throw;
            transaction.ended_by_reset();
            if (const auto outcome = recheck_after_lost_commit(slot, call, run_id, run_record_bytes, previous_entry,
                                                               validated.current.has_value(), old_session, write_epoch,
                                                               test_hooks.get()))
                return *outcome;
            throw;
        } catch (...) {
            transaction.ended_by_reset();
            if (const auto outcome = recheck_after_lost_commit(slot, call, run_id, run_record_bytes, previous_entry,
                                                               validated.current.has_value(), old_session, write_epoch,
                                                               test_hooks.get()))
                return *outcome;
            throw;
        }
        note_published(call, run_id, run_record_bytes, std::move(previous_entry), validated.current.has_value(),
                       write_epoch);
        return ProgramTransitionPublishResult::Published;
    }
}

void PostgreSQLProgramTransitionStore::set_publication_test_hooks(std::shared_ptr<detail::PublicationTestHooks> hooks) {
    impl_->check_process();
    std::lock_guard lock(impl_->hooks_mutex);
    impl_->hooks = std::move(hooks);
}

ProgramTransitionPublishResult PostgreSQLProgramTransitionStore::Impl::publish_batched(const PublishArgs& call) {
    const std::string run_id = call.publication.run_record.run_id();
    auto previous_entry      = own_heads.take_with_vouched(call.owner_scope, run_id);
    for (std::size_t attempt = 0; attempt <= options.lost_race_replans;) {
        const auto outcome = publish_batched_attempt(call, run_id, previous_entry);
        if (outcome.result) return *outcome.result;
        if (!outcome.retry_without_consuming_replan) ++attempt;
    }
    return ProgramTransitionPublishResult::Conflict;
}

PostgreSQLProgramTransitionStore::Impl::BatchedAttemptOutcome
PostgreSQLProgramTransitionStore::Impl::publish_batched_attempt(
    const PublishArgs& call, const std::string& run_id,
    std::optional<detail::OwnHeadHints::HintAndVouched>& previous_entry) {
    const auto& publication = call.publication;
    const auto  test_hooks  = current_hooks();
    auto        lease       = acquire_slot();
    auto&       slot        = lease.slot();
    const auto  old_session = slot.session_identity;
    const std::uint64_t write_epoch = gc_invalidation_epoch.load(std::memory_order_acquire);
    Transaction transaction(slot.connection, Transaction::BegunByBatch{}, &slot.session_identity);
    ValidatedAttempt validated;
    try {
        validated = read_and_validate_batched(slot, call, run_id, previous_entry, write_epoch, test_hooks.get());
    } catch (const PgError& error) {
        if (!(test_hooks && test_hooks->skip_owner_lock) &&
            is_server_statement_error(slot.connection, error) && error.sqlstate() == SERIALIZATION_FAILURE) {
            return BatchedAttemptOutcome{std::nullopt, true};
        }
        throw;
    }
    switch (validated.verdict) {
    case detail::transition::TransitionVerdict::Conflict:
        transaction.commit();
        return BatchedAttemptOutcome{ProgramTransitionPublishResult::Conflict, false};
    case detail::transition::TransitionVerdict::AlreadyPresent:
        transaction.commit();
        return BatchedAttemptOutcome{ProgramTransitionPublishResult::AlreadyPresent, false};
    case detail::transition::TransitionVerdict::Proceed:
        break;
    }
    if (test_hooks && test_hooks->before_write) test_hooks->before_write();

    const auto&               current          = validated.current;
    const auto&               plan             = validated.plan;
    const std::string         run_record_bytes(detail::RunRecordAccess::canonical_bytes(publication.run_record));
    std::vector<SqlStatement> writes;
    if (const auto parts = single_write_parts(call, current, plan))
        writes.push_back(single_write_statement(*parts, call, run_id, run_record_bytes, current, plan));
    else
        writes = publication_write_statements(call, run_id, run_record_bytes, current, plan);
    if (test_hooks && test_hooks->fail_write)
        writes.insert(writes.begin() + 1,
                      SqlStatement{"INSERT INTO neograph_program_transition_run_heads_v2(owner_scope, run_id) "
                                   "VALUES(NULL, NULL)",
                                   {}, {}, {}});
    if (test_hooks && !test_hooks->extra_write_statements.empty()) {
        std::vector<SqlStatement> prefix;
        prefix.reserve(test_hooks->extra_write_statements.size() + writes.size());
        for (const auto& sql : test_hooks->extra_write_statements) prefix.push_back(SqlStatement{sql, {}, {}, {}});
        for (auto& statement : writes) prefix.push_back(std::move(statement));
        writes = std::move(prefix);
    }
    if (test_hooks && test_hooks->before_commit) test_hooks->before_commit();
    transaction.require_active_for_commit();
    writes.push_back({"COMMIT", {}, {}, "COMMIT"});
    const bool inserts_absent_rows =
        !current || (publication.run_lineage && (!plan.lineage_head_exists || !plan.run_lineage_recorded));
    try {
        (void)run_statements(slot.connection, writes, pipeline_enabled, test_hooks.get(),
                             test_hooks ? &test_hooks->after_send : nullptr,
                             test_hooks && test_hooks->fail_commit_send);
    } catch (const detail::postgres_v3::PostgresV3Error&) {
        throw;
    } catch (const PgError& error) {
        if (is_server_statement_error(slot.connection, error)) {
            if (inserts_absent_rows && error.sqlstate() == UNIQUE_VIOLATION) {
                return BatchedAttemptOutcome{std::nullopt, false};
            }
            throw;
        }
        transaction.ended_by_reset();
        if (const auto outcome = recheck_after_lost_commit(slot, call, run_id, run_record_bytes, previous_entry,
                                                           current.has_value(), old_session, write_epoch,
                                                           test_hooks.get()))
            return BatchedAttemptOutcome{*outcome, false};
        throw;
    } catch (...) {
        transaction.ended_by_reset();
        if (const auto outcome = recheck_after_lost_commit(slot, call, run_id, run_record_bytes, previous_entry,
                                                           current.has_value(), old_session, write_epoch,
                                                           test_hooks.get()))
            return BatchedAttemptOutcome{*outcome, false};
        throw;
    }
    transaction.committed_by_batch();
    note_published(call, run_id, run_record_bytes, std::move(previous_entry), current.has_value(), write_epoch);
    return BatchedAttemptOutcome{ProgramTransitionPublishResult::Published, false};
}

namespace {

class BatchOverlayLayout;

class OverlaySegmentSource final : public detail::record_v3::SegmentSource {
public:
    OverlaySegmentSource(const BatchOverlayLayout&                  layout,
                         std::unique_ptr<detail::record_v3::SegmentSource> inner) noexcept
        : layout_(layout), inner_(std::move(inner)) {}

    std::vector<std::optional<detail::record_v3::StoredSegment>> fetch(
        std::span<const detail::record_v3::SegmentKey> keys) override;

    [[nodiscard]] std::uint64_t stream_first_sequence(detail::record_v3::StreamKind kind,
                                                      std::uint64_t                 subject) const override;

private:
    const BatchOverlayLayout&                         layout_;
    std::unique_ptr<detail::record_v3::SegmentSource> inner_;
};

class BatchOverlayLayout final : public detail::memory_v3::V3LayoutSource {
public:
    explicit BatchOverlayLayout(const detail::postgres_v3::PostgresSeededLayout& base) noexcept : base_(base) {}

    void note_owner(std::string_view scope, std::uint64_t ordinal) {
        owner_scope_ = std::string(scope);
        owner_ord_   = ordinal;
        owner_ordinals_.insert(ordinal);
        if (ordinal > max_owner_ord_) max_owner_ord_ = ordinal;
    }

    void note_run(std::uint64_t owner, std::string_view run_id, std::uint64_t ordinal) {
        runs_by_id_.insert_or_assign(detail::memory_v3::V3OwnerIdKey{owner, std::string(run_id)}, ordinal);
        run_owners_[ordinal] = owner;
        if (ordinal > max_run_ord_) max_run_ord_ = ordinal;
    }

    void note_lineage(std::uint64_t owner, std::string_view lineage_id, std::uint64_t ordinal) {
        lineages_by_id_.insert_or_assign(detail::memory_v3::V3OwnerIdKey{owner, std::string(lineage_id)}, ordinal);
        lineage_owners_[ordinal] = owner;
        if (ordinal > max_lineage_ord_) max_lineage_ord_ = ordinal;
    }

    void fold_stage(const detail::postgres_v3::PostgresStageState& state) {
        for (const auto& owner : state.owners) {
            owner_ordinals_.insert(owner);
            if (owner > max_owner_ord_) max_owner_ord_ = owner;
        }
        for (const auto& [ord, owner] : state.run_owners) {
            run_owners_[ord] = owner;
            if (ord > max_run_ord_) max_run_ord_ = ord;
        }
        for (const auto& [ord, owner] : state.lineage_owners) {
            lineage_owners_[ord] = owner;
            if (ord > max_lineage_ord_) max_lineage_ord_ = ord;
        }
        for (const auto& [run, lin] : state.staged.lineage_sets) {
            run_lineages_[run] = lin;
        }
        for (const auto& [id, append] : state.staged.appends) {
            segments_[append.key] = append.record;
            head_sequences_[id]   = append.key.sequence;
            if (append.key.sequence == 1) {
                first_sequences_.try_emplace(id, 1);
            }
        }
        for (const auto& [key, seq] : state.staged.effects) effects_[key] = seq;
        for (const auto& [key, seq] : state.staged.capsules) capsules_[key] = seq;
        for (const auto& [key, seq] : state.staged.synthesis) synthesis_[key] = seq;
        for (const auto& [key, loc] : state.staged.generations) generations_[key] = loc;
        for (const auto& key : state.staged.children) {
            children_.insert(key);
            const auto mk = std::tuple{key.owner, key.parent, key.child};
            auto       it = child_max_seq_.find(mk);
            if (it == child_max_seq_.end() || key.sequence > it->second) {
                child_max_seq_[mk] = key.sequence;
            }
        }
        for (const auto& [bkey, blob] : state.staged.shared_blobs) {
            const auto [it, inserted] = shared_blobs_.emplace(bkey, blob);
            if (!inserted) {
                if (it->second.codec != blob.codec || it->second.raw_bytes_len != blob.raw_bytes_len ||
                    it->second.max_rel_depth != blob.max_rel_depth || *it->second.body != *blob.body) {
                    throw std::invalid_argument("conflicting shared_blob rows staged across batch overlay");
                }
            }
        }
        for (const auto& edge : state.staged.segment_blob_edges) {
            segment_blob_edges_.insert(edge);
        }
        for (const auto& move : state.staged.run_moves) run_refs_[move.subject] = move.next;
        for (const auto& move : state.staged.lineage_moves) lineage_refs_[move.subject] = move.next;
        for (const auto& move : state.staged.relation_moves) relation_refs_[move.subject] = move.next;
    }

    [[nodiscard]] std::optional<detail::record_v3::StoredSegment> overlaid_segment(
        const detail::record_v3::SegmentKey& key) const {
        const auto it = segments_.find(key);
        if (it == segments_.end() || !it->second) return std::nullopt;
        return detail::record_v3::StoredSegment{key, it->second->segment, it->second->peers_column};
    }

    [[nodiscard]] std::optional<std::uint64_t> overlaid_first_sequence(detail::record_v3::StreamKind kind,
                                                                       std::uint64_t                 subject) const {
        const auto it = first_sequences_.find(detail::memory_v3::StreamId{kind, subject});
        if (it != first_sequences_.end()) return it->second;
        return std::nullopt;
    }

    [[nodiscard]] std::uint64_t serial() const noexcept override { return base_.serial(); }
    [[nodiscard]] bool          has_external_writers() const noexcept override { return true; }
    [[nodiscard]] bool          validates_external_segment_existence() const noexcept override { return false; }
    [[nodiscard]] bool          has_complete_ordinal_table() const noexcept override { return false; }
    [[nodiscard]] bool          has_data_version() const noexcept override { return false; }

    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const override {
        if (owner_ord_ && owner_scope_ && owner_scope == *owner_scope_) return owner_ord_;
        return base_.find_owner(owner_scope);
    }

    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner, std::string_view run_id) const override {
        if (const auto it = runs_by_id_.find(detail::memory_v3::V3OwnerIdKey{owner, std::string(run_id)});
            it != runs_by_id_.end()) {
            return it->second;
        }
        return base_.find_run(owner, run_id);
    }

    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t    owner,
                                                            std::string_view lineage_id) const override {
        if (const auto it = lineages_by_id_.find(detail::memory_v3::V3OwnerIdKey{owner, std::string(lineage_id)});
            it != lineages_by_id_.end()) {
            return it->second;
        }
        return base_.find_lineage(owner, lineage_id);
    }

    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const override {
        if (const auto it = run_owners_.find(run_ordinal); it != run_owners_.end()) return it->second;
        return base_.run_owner(run_ordinal);
    }

    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const override {
        if (const auto it = lineage_owners_.find(lineage_ordinal); it != lineage_owners_.end()) return it->second;
        return base_.lineage_owner(lineage_ordinal);
    }

    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const override {
        if (const auto it = run_lineages_.find(run_ordinal); it != run_lineages_.end()) return it->second;
        return base_.run_lineage(run_ordinal);
    }

    [[nodiscard]] bool has_owner(std::uint64_t owner_ordinal) const override {
        return owner_ordinals_.count(owner_ordinal) != 0 || base_.has_owner(owner_ordinal);
    }

    [[nodiscard]] std::uint64_t next_ordinal(detail::memory_v3::OrdinalSpace space) const override {
        const std::uint64_t base_next = base_.next_ordinal(space);
        std::uint64_t       max_seen  = 0;
        switch (space) {
            case detail::memory_v3::OrdinalSpace::Owner:
                max_seen = max_owner_ord_;
                break;
            case detail::memory_v3::OrdinalSpace::Run:
                max_seen = max_run_ord_;
                break;
            case detail::memory_v3::OrdinalSpace::Lineage:
                max_seen = max_lineage_ord_;
                break;
        }
        return std::max(base_next, max_seen + 1);
    }

    [[nodiscard]] std::optional<detail::memory_v3::RunRef> run_ref(std::uint64_t run_ordinal) const override {
        if (const auto it = run_refs_.find(run_ordinal); it != run_refs_.end()) return it->second;
        return base_.run_ref(run_ordinal);
    }

    [[nodiscard]] std::optional<detail::memory_v3::RelationRef> relation_ref(
        detail::memory_v3::RelationSubject subject) const override {
        if (const auto it = relation_refs_.find(subject.ordinal); it != relation_refs_.end()) return it->second;
        return base_.relation_ref(subject);
    }

    [[nodiscard]] std::optional<detail::memory_v3::LineageRef> lineage_ref(
        std::uint64_t lineage_ordinal) const override {
        if (const auto it = lineage_refs_.find(lineage_ordinal); it != lineage_refs_.end()) return it->second;
        return base_.lineage_ref(lineage_ordinal);
    }

    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t    owner,
                                                                 std::uint64_t    run,
                                                                 std::string_view effect_id_digest) const override {
        if (const auto it =
                effects_.find(detail::memory_v3::V3RunDigestKey{owner, run, std::string(effect_id_digest)});
            it != effects_.end()) {
            return it->second;
        }
        return base_.effect_id_segment(owner, run, effect_id_digest);
    }

    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(
        std::uint64_t owner, std::uint64_t source_run, std::string_view lineage_head_digest) const override {
        if (const auto it =
                capsules_.find(detail::memory_v3::V3RunDigestKey{owner, source_run, std::string(lineage_head_digest)});
            it != capsules_.end()) {
            return it->second;
        }
        return base_.capsule_segment(owner, source_run, lineage_head_digest);
    }

    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(
        std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest) const override {
        if (const auto it =
                synthesis_.find(detail::memory_v3::V3RunDigestKey{owner, run, std::string(head_id_digest)});
            it != synthesis_.end()) {
            return it->second;
        }
        return base_.synthesis_head_segment(owner, run, head_id_digest);
    }

    [[nodiscard]] std::optional<detail::memory_v3::GenerationLocator> generation(
        std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal) const override {
        if (const auto it =
                generations_.find(detail::memory_v3::V3GenerationKey{owner, lineage, generation_ordinal});
            it != generations_.end()) {
            return it->second;
        }
        return base_.generation(owner, lineage, generation_ordinal);
    }

    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t                      owner,
                                                             detail::memory_v3::RelationSubject parent,
                                                             std::uint64_t child_run) const override {
        std::optional<std::uint64_t> out = base_.child_segment(owner, parent, child_run);
        if (const auto it = child_max_seq_.find(std::tuple{owner, parent.ordinal, child_run});
            it != child_max_seq_.end()) {
            if (!out || it->second > *out) out = it->second;
        }
        return out;
    }

    [[nodiscard]] bool has_child_row(std::uint64_t                      owner,
                                     detail::memory_v3::RelationSubject parent,
                                     std::uint64_t                      child_run,
                                     std::uint64_t                      relation_segment_sequence) const override {
        if (children_.count(
                detail::memory_v3::V3ChildKey{owner, parent.ordinal, child_run, relation_segment_sequence}) != 0) {
            return true;
        }
        return base_.has_child_row(owner, parent, child_run, relation_segment_sequence);
    }

    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
        std::uint64_t owner, detail::memory_v3::RelationSubject parent) const override {
        std::map<std::uint64_t, std::uint64_t> by_child;
        for (const auto& [child, seq] : base_.children_of(owner, parent)) by_child[child] = seq;
        for (const auto& key : children_) {
            if (key.owner != owner || key.parent != parent.ordinal) continue;
            auto it = by_child.find(key.child);
            if (it == by_child.end() || key.sequence > it->second) by_child[key.child] = key.sequence;
        }
        std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
        out.reserve(by_child.size());
        for (const auto& [child, seq] : by_child) out.emplace_back(child, seq);
        return out;
    }

    [[nodiscard]] std::optional<detail::memory_v3::StoredSegmentColumns> segment_columns(
        const detail::record_v3::SegmentKey& key) const override {
        if (const auto it = segments_.find(key); it != segments_.end() && it->second) {
            return detail::memory_v3::StoredSegmentColumns{it->second->child_run_ordinal,
                                                           it->second->generation_ordinal};
        }
        return base_.segment_columns(key);
    }

    [[nodiscard]] std::optional<std::uint64_t> first_sequence(detail::record_v3::StreamKind kind,
                                                              std::uint64_t                 subject) const override {
        if (const auto it = first_sequences_.find(detail::memory_v3::StreamId{kind, subject});
            it != first_sequences_.end()) {
            return it->second;
        }
        return base_.first_sequence(kind, subject);
    }

    [[nodiscard]] std::optional<std::uint64_t> head_sequence(detail::record_v3::StreamKind kind,
                                                             std::uint64_t                 subject) const override {
        if (const auto it = head_sequences_.find(detail::memory_v3::StreamId{kind, subject});
            it != head_sequences_.end()) {
            return it->second;
        }
        return base_.head_sequence(kind, subject);
    }

    [[nodiscard]] std::optional<detail::record_v3::StreamHead> head(detail::record_v3::StreamKind kind,
                                                                    std::uint64_t                 subject) const override {
        if (const auto seq_it = head_sequences_.find(detail::memory_v3::StreamId{kind, subject});
            seq_it != head_sequences_.end()) {
            const detail::record_v3::SegmentKey key{kind, subject, seq_it->second};
            const auto seg_it = segments_.find(key);
            if (seg_it != segments_.end() && seg_it->second) {
                return detail::record_v3::StreamHead{
                    seq_it->second, detail::record_v3::decode_segment_header(seg_it->second->segment.header)};
            }
        }
        return base_.head(kind, subject);
    }

    [[nodiscard]] std::unique_ptr<detail::record_v3::SegmentSource> open_write_source(
        std::span<const detail::memory_v3::StreamId> streams) const override {
        return std::make_unique<OverlaySegmentSource>(*this, base_.open_write_source(streams));
    }

    [[nodiscard]] std::unique_ptr<detail::record_v3::SegmentSource> open_point_read_source(
        const detail::record_v3::SegmentKey& target) const override {
        return std::make_unique<OverlaySegmentSource>(*this, base_.open_point_read_source(target));
    }

    [[nodiscard]] std::unique_ptr<detail::record_v3::SegmentSource> open_replay_source(
        detail::memory_v3::StreamId stream) const override {
        return std::make_unique<OverlaySegmentSource>(*this, base_.open_replay_source(stream));
    }

    [[nodiscard]] std::optional<detail::memory_v3::ReencodedStreamInfo> reencoded_stream_info(
        detail::memory_v3::StreamId stream) const override {
        return base_.reencoded_stream_info(stream);
    }

    [[nodiscard]] std::optional<detail::memory_v3::SharedBlobRow> find_shared_blob(
        std::uint64_t owner_ordinal, std::string_view digest) const override {
        if (const auto it =
                shared_blobs_.find(detail::memory_v3::SharedBlobKey{owner_ordinal, std::string(digest)});
            it != shared_blobs_.end()) {
            return it->second;
        }
        return base_.find_shared_blob(owner_ordinal, digest);
    }

    [[nodiscard]] bool has_segment_blob_edge(std::uint64_t               owner_ordinal,
                                             detail::record_v3::StreamKind src_stream_kind,
                                             std::uint64_t               src_subject_ordinal,
                                             std::uint64_t               src_sequence,
                                             std::string_view            blob_digest) const override {
        if (segment_blob_edges_.count(detail::memory_v3::SegmentBlobEdge{
                owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, std::string(blob_digest)}) != 0) {
            return true;
        }
        return base_.has_segment_blob_edge(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence,
                                           blob_digest);
    }

private:
    const detail::postgres_v3::PostgresSeededLayout&                                    base_;
    std::optional<std::string>                                                          owner_scope_;
    std::optional<std::uint64_t>                                                        owner_ord_;
    std::set<std::uint64_t>                                                             owner_ordinals_;
    std::map<detail::memory_v3::V3OwnerIdKey, std::uint64_t, detail::memory_v3::V3KeyLess> runs_by_id_;
    std::map<detail::memory_v3::V3OwnerIdKey, std::uint64_t, detail::memory_v3::V3KeyLess> lineages_by_id_;
    std::map<std::uint64_t, std::uint64_t>                                              run_owners_;
    std::map<std::uint64_t, std::uint64_t>                                              lineage_owners_;
    std::map<std::uint64_t, std::uint64_t>                                              run_lineages_;
    std::map<std::uint64_t, detail::memory_v3::RunRef>                                  run_refs_;
    std::map<std::uint64_t, detail::memory_v3::LineageRef>                              lineage_refs_;
    std::map<std::uint64_t, detail::memory_v3::RelationRef>                             relation_refs_;
    std::map<detail::record_v3::SegmentKey, std::shared_ptr<const detail::memory_v3::SegmentRecord>> segments_;
    std::map<detail::memory_v3::StreamId, std::uint64_t>                                first_sequences_;
    std::map<detail::memory_v3::StreamId, std::uint64_t>                                head_sequences_;
    std::map<detail::memory_v3::V3RunDigestKey, std::uint64_t, detail::memory_v3::V3KeyLess> effects_;
    std::map<detail::memory_v3::V3RunDigestKey, std::uint64_t, detail::memory_v3::V3KeyLess> capsules_;
    std::map<detail::memory_v3::V3RunDigestKey, std::uint64_t, detail::memory_v3::V3KeyLess> synthesis_;
    std::map<detail::memory_v3::V3GenerationKey, detail::memory_v3::GenerationLocator, detail::memory_v3::V3KeyLess>
        generations_;
    std::set<detail::memory_v3::V3ChildKey, detail::memory_v3::V3KeyLess>               children_;
    std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>, std::uint64_t>    child_max_seq_;
    std::map<detail::memory_v3::SharedBlobKey, detail::memory_v3::SharedBlobRow>        shared_blobs_;
    std::set<detail::memory_v3::SegmentBlobEdge>                                        segment_blob_edges_;
    std::uint64_t                                                                       max_owner_ord_   = 0;
    std::uint64_t                                                                       max_run_ord_     = 0;
    std::uint64_t                                                                       max_lineage_ord_ = 0;
};

std::vector<std::optional<detail::record_v3::StoredSegment>> OverlaySegmentSource::fetch(
    std::span<const detail::record_v3::SegmentKey> keys) {
    std::vector<std::optional<detail::record_v3::StoredSegment>> out(keys.size());
    std::vector<detail::record_v3::SegmentKey>                   missing_keys;
    std::vector<std::size_t>                                     missing_indices;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (auto found = layout_.overlaid_segment(keys[i])) {
            out[i] = std::move(found);
        } else {
            missing_keys.push_back(keys[i]);
            missing_indices.push_back(i);
        }
    }
    if (!missing_keys.empty() && inner_) {
        auto fetched = inner_->fetch(missing_keys);
        for (std::size_t j = 0; j < missing_indices.size() && j < fetched.size(); ++j) {
            out[missing_indices[j]] = std::move(fetched[j]);
        }
    }
    return out;
}

std::uint64_t OverlaySegmentSource::stream_first_sequence(detail::record_v3::StreamKind kind,
                                                          std::uint64_t                 subject) const {
    if (const auto first = layout_.overlaid_first_sequence(kind, subject)) return *first;
    return inner_ ? inner_->stream_first_sequence(kind, subject) : 0;
}

template <class Map, class Key>
void batch_stage_unique_row(Map& rows, std::optional<detail::memory_v3::IndexKind>& duplicate,
                            detail::memory_v3::IndexKind kind, Key key, std::uint64_t value) {
    if (!rows.emplace(std::move(key), value).second && !duplicate) duplicate = kind;
}

template <class Move, class Next>
void batch_stage_ref_move(std::vector<Move>& moves, std::uint64_t subject,
                          std::optional<detail::memory_v3::RefTuple> expected, Next next, bool has_fence) {
    if (expected && expected->fence.has_value() != has_fence) {
        throw std::invalid_argument(has_fence ? "a run ref's expected tuple has a fence" : "only a run ref has a fence");
    }
    for (const Move& existing : moves) {
        if (existing.subject == subject) throw std::invalid_argument("a ref takes one move per stage");
    }
    moves.push_back(Move{subject, std::move(expected), std::move(next)});
}

void batch_stage_ref_read(std::vector<detail::memory_v3::V3ReadRef>& reads, detail::record_v3::StreamKind kind,
                          std::uint64_t subject, std::optional<detail::memory_v3::RefTuple> expected, bool has_fence) {
    if (expected && expected->fence.has_value() != has_fence) {
        throw std::invalid_argument(has_fence ? "a run ref's expected tuple has a fence" : "only a run ref has a fence");
    }
    reads.push_back(detail::memory_v3::V3ReadRef{kind, subject, std::move(expected)});
}

class BatchMemberStage final : public detail::memory_v3::V3Stage {
public:
    BatchMemberStage(detail::postgres_v3::PostgresStage& tx_stage, BatchOverlayLayout& overlay) noexcept
        : tx_stage_(tx_stage), overlay_(overlay) {
        state.layout_serial = tx_stage_.layout_serial();
    }

    detail::postgres_v3::PostgresStageState state;

    std::uint64_t owner_ordinal(std::string_view owner_scope) override {
        const std::uint64_t ord = tx_stage_.owner_ordinal(owner_scope);
        state.owners.insert(ord);
        overlay_.note_owner(owner_scope, ord);
        return ord;
    }

    std::uint64_t run_ordinal(std::uint64_t owner, std::string_view run_id) override {
        const std::uint64_t ord = tx_stage_.run_ordinal(owner, run_id);
        state.run_owners[ord]   = owner;
        overlay_.note_run(owner, run_id, ord);
        return ord;
    }

    std::uint64_t lineage_ordinal(std::uint64_t owner, std::string_view lineage_id) override {
        const std::uint64_t ord   = tx_stage_.lineage_ordinal(owner, lineage_id);
        state.lineage_owners[ord] = owner;
        overlay_.note_lineage(owner, lineage_id, ord);
        return ord;
    }

    detail::memory_v3::RelationSubject relation_subject(std::uint64_t owner, std::string_view run_id,
                                                        std::optional<std::string_view> logical_run_id) override {
        return detail::memory_v3::RelationSubject{run_ordinal(owner, logical_run_id ? *logical_run_id : run_id)};
    }

    void set_run_lineage(std::uint64_t run_ordinal, std::uint64_t lineage_ordinal) override {
        const auto [found, inserted] = state.staged.lineage_sets.emplace(run_ordinal, lineage_ordinal);
        if (!inserted && found->second != lineage_ordinal) {
            throw std::invalid_argument("the run's lineage ordinal is set once");
        }
    }

    void append_segment(const detail::record_v3::SegmentKey& key, detail::record_v3::Segment segment,
                        detail::memory_v3::SegmentColumns columns) override {
        if (key.kind != detail::record_v3::StreamKind::Run &&
            key.kind != detail::record_v3::StreamKind::Relation &&
            key.kind != detail::record_v3::StreamKind::Lineage) {
            throw std::invalid_argument("invalid stream kind for v3 segment");
        }
        if (key.sequence == 0) throw std::invalid_argument("a segment sequence is at least 1");
        const detail::memory_v3::StreamId id{key.kind, key.subject};
        if (state.staged.appends.count(id) != 0) throw std::invalid_argument("a stream takes one append per stage");
        if (columns.child_run_ordinal && key.kind != detail::record_v3::StreamKind::Relation) {
            throw std::invalid_argument("the child run ordinal column belongs to relation segments");
        }
        if (columns.generation_ordinal && key.kind != detail::record_v3::StreamKind::Lineage) {
            throw std::invalid_argument("the generation ordinal column belongs to lineage segments");
        }
        (void)detail::record_v3::decode_segment_header(segment.header);
        std::optional<std::string>                         peers_column;
        std::vector<detail::record_v3::TransactionPeer>    peers;
        if (!columns.peers.empty()) {
            peers_column = detail::record_v3::encode_transaction_peers(columns.peers);
            peers        = detail::record_v3::decode_transaction_peers(*peers_column);
        }
        auto record                = std::make_shared<detail::memory_v3::SegmentRecord>();
        record->segment            = std::move(segment);
        record->child_run_ordinal  = columns.child_run_ordinal;
        record->generation_ordinal = columns.generation_ordinal;
        record->peers              = std::move(peers);
        record->peers_column       = std::move(peers_column);
        state.staged.appends.emplace(id, detail::memory_v3::V3StagedAppend{key, std::move(record)});
    }

    void add_effect_id(std::uint64_t owner, std::uint64_t run, std::string_view effect_id_digest,
                       std::uint64_t run_segment_sequence) override {
        batch_stage_unique_row(state.staged.effects, state.staged.duplicate_key, detail::memory_v3::IndexKind::EffectId,
                               detail::memory_v3::V3RunDigestKey{owner, run, std::string(effect_id_digest)},
                               run_segment_sequence);
    }

    void add_capsule(std::uint64_t owner, std::uint64_t source_run, std::string_view lineage_head_digest,
                     std::uint64_t run_segment_sequence) override {
        batch_stage_unique_row(state.staged.capsules, state.staged.duplicate_key, detail::memory_v3::IndexKind::Capsule,
                               detail::memory_v3::V3RunDigestKey{owner, source_run, std::string(lineage_head_digest)},
                               run_segment_sequence);
    }

    void add_synthesis_head(std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest,
                            std::uint64_t run_segment_sequence) override {
        batch_stage_unique_row(state.staged.synthesis, state.staged.duplicate_key,
                               detail::memory_v3::IndexKind::SynthesisHead,
                               detail::memory_v3::V3RunDigestKey{owner, run, std::string(head_id_digest)},
                               run_segment_sequence);
    }

    void add_generation(std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal,
                        const detail::memory_v3::GenerationLocator& locator) override {
        if (!state.staged.generations
                 .emplace(detail::memory_v3::V3GenerationKey{owner, lineage, generation_ordinal}, locator)
                 .second &&
            !state.staged.duplicate_key) {
            state.staged.duplicate_key = detail::memory_v3::IndexKind::Generation;
        }
    }

    void add_child(std::uint64_t owner, detail::memory_v3::RelationSubject parent, std::uint64_t child_run,
                   std::uint64_t relation_segment_sequence) override {
        if (!state.staged.children
                 .insert(detail::memory_v3::V3ChildKey{owner, parent.ordinal, child_run, relation_segment_sequence})
                 .second &&
            !state.staged.duplicate_key) {
            state.staged.duplicate_key = detail::memory_v3::IndexKind::Child;
        }
    }

    void add_segment_edge(const detail::memory_v3::SegmentEdge& edge) override {
        if (edge.owner == 0 || edge.src.kind == detail::record_v3::StreamKind::CoreThread ||
            edge.dst.kind == detail::record_v3::StreamKind::CoreThread || edge.src.subject == 0 ||
            edge.src.sequence == 0 || edge.dst.subject == 0 || edge.dst.sequence == 0) {
            throw std::invalid_argument("segment edge has invalid owner or endpoint");
        }
        state.staged.edges.insert(edge);
    }

    void upsert_shared_blob(const detail::memory_v3::SharedBlobRow& blob) override {
        if (blob.owner_ordinal == 0 || blob.digest.size() != detail::postgres_v3::schema::kDigestBytes ||
            blob.codec != 0 || blob.raw_bytes_len == 0 || !blob.body || blob.body->size() != blob.raw_bytes_len) {
            throw std::invalid_argument("shared_blob row violates schema constraints");
        }
        const detail::memory_v3::SharedBlobKey key{blob.owner_ordinal, blob.digest};
        const auto existing = state.staged.shared_blobs.find(key);
        if (existing != state.staged.shared_blobs.end()) {
            if (existing->second.raw_bytes_len != blob.raw_bytes_len ||
                existing->second.max_rel_depth != blob.max_rel_depth || *existing->second.body != *blob.body) {
                throw std::invalid_argument("conflicting shared_blob rows staged for same key");
            }
            return;
        }
        state.staged.shared_blobs.emplace(key, blob);
    }

    void add_segment_blob_edge(const detail::memory_v3::SegmentBlobEdge& edge) override {
        if (edge.owner_ordinal == 0 || edge.src_stream_kind == detail::record_v3::StreamKind::CoreThread ||
            edge.src_subject_ordinal == 0 || edge.src_sequence == 0 ||
            edge.blob_digest.size() != detail::postgres_v3::schema::kDigestBytes) {
            throw std::invalid_argument("segment_blob_edge violates schema constraints");
        }
        state.staged.segment_blob_edges.insert(edge);
    }

    void move_run_ref(std::uint64_t run_ordinal, std::optional<detail::memory_v3::RefTuple> expected,
                      detail::memory_v3::RunRef next) override {
        const bool from_v2 = next.from_v2;
        batch_stage_ref_move(state.staged.run_moves, run_ordinal, std::move(expected), std::move(next), true);
        note_v2_stream(detail::record_v3::StreamKind::Run, run_ordinal, from_v2);
    }

    void move_relation_ref(detail::memory_v3::RelationSubject subject,
                           std::optional<detail::memory_v3::RefTuple> expected,
                           detail::memory_v3::RelationRef next) override {
        const bool from_v2 = next.from_v2;
        batch_stage_ref_move(state.staged.relation_moves, subject.ordinal, std::move(expected), std::move(next), false);
        note_v2_stream(detail::record_v3::StreamKind::Relation, subject.ordinal, from_v2);
    }

    void move_lineage_ref(std::uint64_t lineage_ordinal, std::optional<detail::memory_v3::RefTuple> expected,
                          detail::memory_v3::LineageRef next) override {
        const bool from_v2 = next.from_v2;
        batch_stage_ref_move(state.staged.lineage_moves, lineage_ordinal, std::move(expected), std::move(next), false);
        note_v2_stream(detail::record_v3::StreamKind::Lineage, lineage_ordinal, from_v2);
    }

    void expect_run_ref(std::uint64_t run_ordinal, std::optional<detail::memory_v3::RefTuple> expected) override {
        batch_stage_ref_read(state.staged.read_refs, detail::record_v3::StreamKind::Run, run_ordinal,
                             std::move(expected), true);
    }

    void expect_relation_ref(detail::memory_v3::RelationSubject subject,
                             std::optional<detail::memory_v3::RefTuple> expected) override {
        batch_stage_ref_read(state.staged.read_refs, detail::record_v3::StreamKind::Relation, subject.ordinal,
                             std::move(expected), false);
    }

    void expect_lineage_ref(std::uint64_t lineage_ordinal,
                            std::optional<detail::memory_v3::RefTuple> expected) override {
        batch_stage_ref_read(state.staged.read_refs, detail::record_v3::StreamKind::Lineage, lineage_ordinal,
                             std::move(expected), false);
    }

    void after_commit(std::shared_ptr<const detail::memory_v3::CommitAction> action) override {
        if (action == nullptr) throw std::invalid_argument("a stage takes no null action");
        state.after_commit.push_back(std::move(action));
    }

    [[nodiscard]] std::uint64_t layout_serial() const noexcept override { return state.layout_serial; }

private:
    void note_v2_stream(detail::record_v3::StreamKind kind, std::uint64_t subject, bool from_v2) {
        if (!from_v2) return;
        const detail::memory_v3::StreamId id{kind, subject};
        state.ref_from_v2[id] = true;
        if (const auto fs = overlay_.first_sequence(kind, subject)) {
            state.first_sequences[id] = *fs;
        }
    }

    detail::postgres_v3::PostgresStage& tx_stage_;
    BatchOverlayLayout&                 overlay_;
};

struct BatchReadCache {
    std::unordered_map<std::string, std::optional<neograph::program::ProgramRunRecord>>          run_records;
    std::unordered_map<std::string, std::optional<neograph::program::ProgramRunLineage>>         lineage_heads;
    std::map<std::pair<std::string, std::uint64_t>, std::optional<neograph::program::ProgramRunGeneration>> generations;
    std::unordered_map<std::string, std::optional<neograph::program::ProgramChildRelationHead>>  relation_heads;
    std::map<std::pair<std::string, std::string>, std::optional<neograph::program::ProgramChildRelation>> relation_rows;
};

class BatchVouchedReads final : public detail::transition::TransitionReads {
public:
    BatchVouchedReads(detail::transition::TransitionReads&                       inner,
                      const detail::OwnHeadHints::VouchedRunHistory*             vouched,
                      std::string_view                                           run_id,
                      BatchReadCache*                                            cache                  = nullptr,
                      const std::optional<ProgramJavaScriptCommandJournalEntry>* vouched_latest_command = nullptr) noexcept
        : inner_(inner),
          vouched_(vouched),
          run_id_(run_id),
          cache_(cache),
          vouched_latest_command_(vouched_latest_command) {}

    std::optional<GraphMigrationCapsule> graph_migration_capsule(std::string_view run_id,
                                                                 std::string_view lineage_head_id) override {
        return inner_.graph_migration_capsule(run_id, lineage_head_id);
    }
    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
        return inner_.effect_id_published(run_id, effect_id);
    }
    Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(std::string_view run_id) override {
        return inner_.command_log(run_id);
    }
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view run_id) override {
        if (vouched_latest_command_ && run_id == run_id_) return *vouched_latest_command_;
        return inner_.latest_command(run_id);
    }
    std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock lock) override {
        if (!cache_) return inner_.run_record(run_id, lock);
        std::string key(run_id);
        if (const auto it = cache_->run_records.find(key); it != cache_->run_records.end()) return it->second;
        auto out = inner_.run_record(run_id, lock);
        cache_->run_records.emplace(std::move(key), out);
        return out;
    }
    std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock lock) override {
        if (!cache_) return inner_.lineage_head(lineage_id, lock);
        std::string key(lineage_id);
        if (const auto it = cache_->lineage_heads.find(key); it != cache_->lineage_heads.end()) return it->second;
        auto out = inner_.lineage_head(lineage_id, lock);
        cache_->lineage_heads.emplace(std::move(key), out);
        return out;
    }
    std::optional<ProgramRunGeneration> generation(std::string_view lineage_id, std::uint64_t ordinal) override {
        if (!cache_) return inner_.generation(lineage_id, ordinal);
        std::pair<std::string, std::uint64_t> key{std::string(lineage_id), ordinal};
        if (const auto it = cache_->generations.find(key); it != cache_->generations.end()) return it->second;
        auto out = inner_.generation(lineage_id, ordinal);
        cache_->generations.emplace(std::move(key), out);
        return out;
    }
    std::optional<std::string> run_lineage_id(std::string_view run_id) override {
        return inner_.run_lineage_id(run_id);
    }
    Borrowed<std::vector<ProgramContextPublication>> context_history(std::string_view run_id) override {
        return inner_.context_history(run_id);
    }
    LatestContextPublication latest_context_publication(std::string_view run_id) override {
        if (vouched_ && run_id == run_id_ && vouched_->context_known) {
            return {true, vouched_->latest_context};
        }
        return inner_.latest_context_publication(run_id);
    }
    bool context_history_is_intact(const std::vector<ProgramContextPublication>& history) override {
        return inner_.context_history_is_intact(history);
    }
    Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(std::string_view run_id) override {
        return inner_.synthesis_heads(run_id);
    }
    Borrowed<std::vector<HookOutboxEntry>> hook_heads(std::string_view run_id, const ProgramRunRecord& run) override {
        return inner_.hook_heads(run_id, run);
    }
    std::optional<HookOutboxEntry> hook_head_for_invocation(
        std::string_view run_id, std::string_view invocation_id, const ProgramRunRecord& run) override {
        std::optional<HookOutboxEntry> entry;
        if (vouched_ && run_id == run_id_ && vouched_->hooks_known) {
            const auto found = vouched_->hook_heads.find(std::string(invocation_id));
            if (found == vouched_->hook_heads.end()) return std::nullopt;
            entry = found->second;
        } else {
            entry = inner_.hook_head_for_invocation(run_id, invocation_id, run);
        }
        if (entry) validate_program_hook_outbox_entry(*entry, run);
        return entry;
    }
    std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock lock) override {
        return inner_.journal_record(run_id, lock);
    }
    std::optional<ProgramChildRelationHead> relation_head(std::string_view parent_run_id, Lock lock) override {
        if (!cache_) return inner_.relation_head(parent_run_id, lock);
        std::string key(parent_run_id);
        if (const auto it = cache_->relation_heads.find(key); it != cache_->relation_heads.end()) return it->second;
        auto out = inner_.relation_head(parent_run_id, lock);
        cache_->relation_heads.emplace(std::move(key), out);
        return out;
    }
    std::optional<ProgramChildRelation> relation_row(std::string_view parent_run_id,
                                                     std::string_view child_run_id,
                                                     Lock             lock) override {
        if (!cache_) return inner_.relation_row(parent_run_id, child_run_id, lock);
        std::pair<std::string, std::string> key{std::string(parent_run_id), std::string(child_run_id)};
        if (const auto it = cache_->relation_rows.find(key); it != cache_->relation_rows.end()) return it->second;
        auto out = inner_.relation_row(parent_run_id, child_run_id, lock);
        cache_->relation_rows.emplace(std::move(key), out);
        return out;
    }

private:
    detail::transition::TransitionReads&                       inner_;
    const detail::OwnHeadHints::VouchedRunHistory*             vouched_;
    std::string_view                                           run_id_;
    BatchReadCache*                                            cache_                  = nullptr;
    const std::optional<ProgramJavaScriptCommandJournalEntry>* vouched_latest_command_ = nullptr;
};

}  // namespace

std::optional<std::vector<ProgramPublicationMemberResult>> PostgreSQLProgramTransitionStore::Impl::
    compare_publish_batch_v3(std::vector<ProgramPublicationCall>& calls) {
    return compare_publish_batch_v3_impl(
        calls,
        [](const ProgramPublicationCall& item) -> const ProgramPublicationCall& { return item; },
        [](ProgramPublicationCall& item, detail::record_v3::VouchedText*& out_vouched,
           std::optional<detail::record_v3::VouchedText>& owned_vouched, ProgramPublicationMemberResult& out_res)
            -> bool {
            try {
                auto vouched = detail::transition::prepare_vouched_transition(
                    item.owner_scope, item.expected_journal_head, item.expected_fence, item.publication, nullptr,
                    nullptr, item.expected_lease ? &*item.expected_lease : nullptr,
                    item.next_lease ? &*item.next_lease : nullptr);
                if (!vouched) {
                    out_res.result = ProgramTransitionPublishResult::Conflict;
                    return false;
                }
                owned_vouched.emplace(std::move(*vouched));
                out_vouched = &*owned_vouched;
                return true;
            } catch (...) {
                out_res.error = std::current_exception();
                return false;
            }
        });
}

std::optional<ProgramPublicationMemberResult> PostgreSQLProgramTransitionStore::Impl::
    compare_publish_v3_prepared_single(detail::PreparedPublicationCall& prepared) {
    check_process();
    if (!is_v3_format()) {
        return std::nullopt;
    }
    const auto& call = prepared.call;
    detail::note_store_method((call.expected_lease || call.next_lease) ? detail::StoreMethod::ComparePublishExecution
                                                                       : detail::StoreMethod::ComparePublish);
    if (prepared.error) {
        return ProgramPublicationMemberResult{ProgramTransitionPublishResult::Conflict, prepared.error};
    }
    if (!prepared.vouched) {
        return ProgramPublicationMemberResult{ProgramTransitionPublishResult::Conflict, {}};
    }
    ProgramPublicationMemberResult out;
    try {
        out.result = publish_v3(
            call.owner_scope, call.expected_journal_head, call.expected_fence, call.publication, nullptr, nullptr,
            call.expected_lease ? &*call.expected_lease : nullptr, call.next_lease ? &*call.next_lease : nullptr,
            &*prepared.vouched);
    } catch (...) {
        out.error = std::current_exception();
    }
    return out;
}

std::optional<std::vector<ProgramPublicationMemberResult>> PostgreSQLProgramTransitionStore::Impl::
    compare_publish_batch_v3_prepared(std::vector<detail::PreparedPublicationCall>& prepared) {
    return compare_publish_batch_v3_impl(
        prepared,
        [](const detail::PreparedPublicationCall& item) -> const ProgramPublicationCall& { return item.call; },
        [](detail::PreparedPublicationCall& item, detail::record_v3::VouchedText*& out_vouched,
           std::optional<detail::record_v3::VouchedText>&, ProgramPublicationMemberResult& out_res) -> bool {
            if (item.error) {
                out_res.error = item.error;
                return false;
            }
            if (!item.vouched) {
                out_res.result = ProgramTransitionPublishResult::Conflict;
                return false;
            }
            out_vouched = &*item.vouched;
            return true;
        });
}

template <typename Item, typename CallOfFn, typename AcquireVouchedFn>
std::optional<std::vector<ProgramPublicationMemberResult>> PostgreSQLProgramTransitionStore::Impl::
    compare_publish_batch_v3_impl(std::vector<Item>& items, CallOfFn&& call_of, AcquireVouchedFn&& acquire_vouched) {
    namespace pv3 = detail::postgres_v3;
    namespace mv3 = detail::memory_v3;

    check_process();
    if (items.size() < 2 || !is_v3_format() || !pipeline_enabled || !detail::pipeline_mode_supported()) {
        return std::nullopt;
    }
    if (current_hooks() != nullptr || has_armed_v3_fault()) {
        return std::nullopt;
    }
    const std::string& batch_owner = call_of(items.front()).owner_scope;
    std::set<std::string> unique_runs;
    for (const auto& item : items) {
        const auto& call = call_of(item);
        if (call.owner_scope != batch_owner) return std::nullopt;
        if (!unique_runs.insert(call.publication.run_record.run_id()).second) return std::nullopt;
    }

    struct MemberPrep {
        std::size_t                                   call_index = 0;
        std::string                                   run_id;
        std::optional<detail::record_v3::VouchedText> owned_vouched;
        detail::record_v3::VouchedText*               vouched = nullptr;
        detail::transition::PublicationLockPlan       lock_plan;
        std::set<std::string>                         relation_parents;
        std::set<std::string>                         run_ids;
        std::string_view                              run_record_bytes;
    };

    std::vector<ProgramPublicationMemberResult> results(items.size());
    std::vector<MemberPrep>                     valid;
    valid.reserve(items.size());

    for (std::size_t i = 0; i < items.size(); ++i) {
        auto&       item = items[i];
        const auto& call = call_of(item);
        try {
            MemberPrep                      prep;
            detail::record_v3::VouchedText* vouched_ptr = nullptr;
            if (!acquire_vouched(item, vouched_ptr, prep.owned_vouched, results[i])) {
                continue;
            }
            prep.call_index                  = i;
            prep.run_id                      = call.publication.run_record.run_id();
            const std::string_view pub_bytes = vouched_ptr->text();
            prep.lock_plan                   = detail::transition::plan_publication_locks(
                detail::transition::TransitionRequest{
                    call.owner_scope,
                    call.expected_journal_head,
                    call.expected_fence,
                    call.publication,
                    pub_bytes,
                    nullptr,
                    nullptr,
                    call.expected_lease ? &*call.expected_lease : nullptr,
                    call.next_lease ? &*call.next_lease : nullptr,
                    false,
                    vouched_ptr});
            prep.relation_parents.insert(prep.lock_plan.relation_parent_ids.begin(),
                                         prep.lock_plan.relation_parent_ids.end());
            for (const auto& [parent, child] : prep.lock_plan.relation_rows) prep.relation_parents.insert(parent);
            prep.run_ids.insert(prep.lock_plan.run_ids.begin(), prep.lock_plan.run_ids.end());
            prep.run_ids.insert(prep.run_id);
            if (!call.publication.run_record.terminal_result() && !call.publication.run_record.has_runtime_overlay()) {
                prep.run_record_bytes = detail::RunRecordAccess::canonical_bytes(call.publication.run_record);
            }
            valid.push_back(std::move(prep));
            valid.back().vouched = valid.back().owned_vouched ? &*valid.back().owned_vouched : vouched_ptr;
        } catch (...) {
            results[i].error = std::current_exception();
        }
    }

    if (valid.size() < 2) {
        return std::nullopt;
    }

    using HintEntryOpt = decltype(own_heads.take_with_vouched(std::string_view{}, std::string_view{}));
    std::vector<HintEntryOpt> previous_entries;
    previous_entries.reserve(valid.size());
    for (const auto& prep : valid) {
        previous_entries.push_back(own_heads.take_with_vouched(batch_owner, prep.run_id));
    }

    pv3::PostgresSeedRequest merged_seed;
    merged_seed.ordinal_cache = &v3_ordinal_cache;
    std::map<std::string, std::set<std::string>> merged_effects_by_run;
    std::map<std::string, std::set<std::string>> merged_rel_filter;
    for (const auto& prep : valid) {
        const auto& call = call_of(items[prep.call_index]);
        merged_seed.lineages.insert(merged_seed.lineages.end(), prep.lock_plan.lineage_ids.begin(),
                                    prep.lock_plan.lineage_ids.end());
        merged_seed.runs.insert(merged_seed.runs.end(), prep.run_ids.begin(), prep.run_ids.end());
        merged_seed.relation_parents.insert(merged_seed.relation_parents.end(), prep.relation_parents.begin(),
                                            prep.relation_parents.end());
        for (const auto& p : prep.relation_parents) merged_rel_filter[p];
        for (const auto& [parent, child] : prep.lock_plan.relation_rows) {
            merged_rel_filter[parent].insert(child);
        }
        merged_seed.lineage_locks.insert(merged_seed.lineage_locks.end(), prep.lock_plan.lineage_locks.begin(),
                                         prep.lock_plan.lineage_locks.end());
        merged_seed.run_locks.insert(merged_seed.run_locks.end(), prep.lock_plan.run_locks.begin(),
                                     prep.lock_plan.run_locks.end());
        merged_seed.relation_locks.insert(merged_seed.relation_locks.end(), prep.lock_plan.relation_locks.begin(),
                                          prep.lock_plan.relation_locks.end());
        merged_seed.generation_runs.insert(merged_seed.generation_runs.end(), prep.lock_plan.generation_runs.begin(),
                                           prep.lock_plan.generation_runs.end());
        merged_seed.needs_active_generation_runs =
            merged_seed.needs_active_generation_runs || prep.lock_plan.needs_active_generation_runs;
        merged_seed.needs_source_logical_run =
            merged_seed.needs_source_logical_run || prep.lock_plan.needs_source_logical_run;
        merged_seed.new_runs.push_back(prep.run_id);
        for (const auto& p : prep.relation_parents) merged_seed.new_runs.push_back(p);
        if (call.publication.run_lineage) merged_seed.new_lineages.push_back(call.publication.run_lineage->lineage_id());
        if (call.publication.fork_source_lineage) {
            merged_seed.new_lineages.push_back(call.publication.fork_source_lineage->lineage_id());
        }
        if (call.publication.recorded_replay_source_lineage) {
            merged_seed.new_lineages.push_back(call.publication.recorded_replay_source_lineage->lineage_id());
        }
        if (!call.publication.effects.empty()) {
            auto& effs = merged_effects_by_run[prep.run_id];
            for (const auto& effect : call.publication.effects) effs.insert(effect.effect().effect_id());
        }
    }
    detail::transition::plan_detail::sort_unique(merged_seed.lineages);
    detail::transition::plan_detail::sort_unique(merged_seed.runs);
    detail::transition::plan_detail::sort_unique(merged_seed.relation_parents);
    detail::transition::plan_detail::sort_unique(merged_seed.generation_runs);
    detail::transition::plan_detail::sort_unique(merged_seed.new_runs);
    detail::transition::plan_detail::sort_unique(merged_seed.new_lineages);
    detail::transition::plan_detail::sort_merge_locks(merged_seed.lineage_locks);
    detail::transition::plan_detail::sort_merge_locks(merged_seed.run_locks);
    detail::transition::plan_detail::sort_merge_locks(merged_seed.relation_locks);
    for (const auto& [parent, children] : merged_rel_filter) {
        merged_seed.relation_children_filter[parent].assign(children.begin(), children.end());
    }
    for (const auto& [rid, effs] : merged_effects_by_run) {
        merged_seed.effect_ids.emplace_back(rid, std::vector<std::string>(effs.begin(), effs.end()));
    }

    auto lease = acquire_slot(false);
    auto& slot = lease.slot();

    bool                        connection_replaced = false;
    std::size_t                 seed_retries        = 0;
    constexpr std::size_t       kMaxBatchAttempts   = 8;

    for (std::size_t attempt = 0; attempt < kMaxBatchAttempts; ++attempt) {
        if (PQstatus(slot.connection) != CONNECTION_OK) reset_slot_connection(slot);
        const std::uint64_t            write_epoch     = gc_invalidation_epoch.load(std::memory_order_acquire);
        const SessionIdentity          attempt_session = slot.session_identity;
        std::string                    transaction_id;
        detail::PgConnectionResetScope attempt_resets(slot.connection);

        const auto retry_on_session_loss = [&]() -> bool {
            if (!connection_replaced && (attempt_resets.was_reset() || PQstatus(slot.connection) != CONNECTION_OK)) {
                connection_replaced = true;
                v3_retries.fetch_add(1, std::memory_order_relaxed);
                reset_slot_connection(slot);
                return true;
            }
            if (PQstatus(slot.connection) != CONNECTION_OK) reset_slot_connection(slot);
            return false;
        };

        try {
            pv3::PostgresSeededLayout seeded(
                *slot.v3_layout, batch_owner, v3_seeding.load(std::memory_order_relaxed));
            pv3::PostgresStage tx_stage(slot.connection, *slot.v3_codec, pv3::PostgresStage::BegunByBatch{});
            const auto count_seed = [&] {
                v3_seed_misses.fetch_add(seeded.misses(), std::memory_order_relaxed);
                v3_history_reads.fetch_add(seeded.history_reads(), std::memory_order_relaxed);
                if (seeded.misses() > 0) {
                    std::lock_guard stats_lock(stats_mutex);
                    v3_last_seed_miss = seeded.last_miss();
                }
            };
            struct SeedCountGuard {
                decltype(count_seed)& fn;
                ~SeedCountGuard() { fn(); }
            } const seed_count{count_seed};

            seeded.read_first_batch(slot.connection, *slot.v3_codec, merged_seed, pv3::PostgresOwnerLock::SharedXact,
                                    pipeline_enabled);
            transaction_id = seeded.transaction_id();
            seeded.read_second_batch(slot.connection, *slot.v3_codec, merged_seed, pipeline_enabled);
            slot.active_seed = &seeded;
            struct SeedScopeGuard {
                const pv3::PostgresSeededLayout*& ptr;
                ~SeedScopeGuard() { ptr = nullptr; }
            } const seed_scope{slot.active_seed};

            for (const auto& lin : merged_seed.lineages) {
                if (pv3::route_stream(write_presence(slot, detail::record_v3::StreamKind::Lineage, batch_owner, lin)) ==
                    pv3::PostgresStreamLayout::V2) {
                    tx_stage.rollback();
                    return std::nullopt;
                }
            }
            for (const auto& r : merged_seed.runs) {
                if (pv3::route_stream(write_presence(slot, detail::record_v3::StreamKind::Run, batch_owner, r)) ==
                    pv3::PostgresStreamLayout::V2) {
                    tx_stage.rollback();
                    return std::nullopt;
                }
            }
            for (const auto& rel : merged_seed.relation_parents) {
                if (pv3::route_stream(write_presence(slot, detail::record_v3::StreamKind::Relation, batch_owner, rel)) ==
                    pv3::PostgresStreamLayout::V2) {
                    tx_stage.rollback();
                    return std::nullopt;
                }
            }

            seeded.hand_ordinals_to(tx_stage);
            BatchOverlayLayout overlay(seeded);
            if (const auto own = seeded.owner_ordinal()) overlay.note_owner(batch_owner, *own);

            BatchReadCache batch_cache;
            mv3::BatchKeptOverlay batch_kept;
            if (const auto owner_ord = overlay.find_owner(batch_owner)) {
                struct ParentRelPreload {
                    std::uint64_t                                     parent_ord = 0;
                    std::vector<std::pair<std::uint64_t, std::string>> items;
                };
                std::map<std::string, ParentRelPreload>        by_parent;
                std::set<std::pair<std::string, std::string>> seen_pairs;
                for (const auto& prep : valid) {
                    for (const auto& [parent_id, child_id] : prep.lock_plan.relation_rows) {
                        if (!seen_pairs.emplace(parent_id, child_id).second) continue;
                        const auto parent_ord = overlay.find_run(*owner_ord, parent_id);
                        const auto child_ord  = overlay.find_run(*owner_ord, child_id);
                        if (!parent_ord || !child_ord) continue;
                        const auto seq = overlay.child_segment(
                            *owner_ord, mv3::RelationSubject{*parent_ord}, *child_ord);
                        if (!seq) continue;
                        auto& entry      = by_parent[parent_id];
                        entry.parent_ord = *parent_ord;
                        entry.items.emplace_back(*seq, child_id);
                    }
                }
                for (auto& [parent_id, preload] : by_parent) {
                    if (preload.items.size() < 2) continue;
                    std::sort(preload.items.begin(), preload.items.end(),
                              [](const auto& a, const auto& b) { return a.first < b.first; });
                    std::vector<std::uint64_t> seqs;
                    seqs.reserve(preload.items.size());
                    for (const auto& [seq, child_id] : preload.items) {
                        (void)child_id;
                        seqs.push_back(seq);
                    }
                    const mv3::RelationSubject subject{preload.parent_ord};
                    const auto segments = mv3::with_v3_read_scope(overlay, [&](mv3::V3ScopedLayout scoped) {
                        return mv3::read_v3_relation_segments(
                            scoped, slot.v3_codec->read_env(false), subject, seqs, overlay.relation_ref(subject));
                    });
                    for (std::size_t idx = 0; idx < preload.items.size() && idx < segments.size(); ++idx) {
                        if (segments[idx].row) {
                            batch_cache.relation_rows.insert_or_assign(
                                std::pair{parent_id, preload.items[idx].second}, segments[idx].row);
                        }
                    }
                }
            }

            struct AdmittedMember {
                std::size_t                                 prep_index = 0;
                bool                                        run_existed = false;
                std::unique_ptr<BatchMemberStage>           stage;
            };
            std::vector<AdmittedMember>                         admitted;
            std::vector<ProgramTransitionPublishResult>         attempt_verdicts(valid.size(),
                                                                                 ProgramTransitionPublishResult::Conflict);
            std::vector<detail::record_v3::StoredSegment>       all_planned_segments;
            std::vector<std::pair<std::uint64_t, std::uint64_t>> all_planned_run_lineages;

            for (std::size_t k = 0; k < valid.size(); ++k) {
                const auto& prep = valid[k];
                const auto& call = call_of(items[prep.call_index]);

                mv3::V3CodecEnv member_read_env = slot.v3_codec->read_env(false);
                member_read_env.batch_kept      = &batch_kept;
                mv3::V3Reads        v3_reads(member_read_env, overlay, batch_owner);
                const mv3::V3Reader v3_reader(member_read_env, overlay);
                if (v3_reader.writer_is_stale(batch_owner, prep.run_id, call.expected_fence)) {
                    if (prep.vouched != nullptr) prep.vouched->clear_parsed();
                    attempt_verdicts[k] = ProgramTransitionPublishResult::Stale;
                    continue;
                }
                const auto current = v3_reader.current_run(
                    batch_owner, prep.run_id, call.publication.journal_record.id,
                    call.publication.migration_plan.has_value());
                std::optional<detail::transition::CurrentHead> head;
                if (current) head.emplace(current->head());
                const bool stored_history_vouched =
                    current && previous_entries[k] &&
                    previous_entries[k]->hint.journal_record.id == current->journal_record.id;
                BatchVouchedReads vouched_reads(
                    v3_reads, (stored_history_vouched && previous_entries[k]) ? previous_entries[k]->vouched.get() : nullptr,
                    prep.run_id, &batch_cache,
                    (stored_history_vouched && previous_entries[k] && previous_entries[k]->hint.latest_command_known)
                        ? &previous_entries[k]->hint.latest_command
                        : nullptr);

                const detail::transition::TransitionRequest request{
                    call.owner_scope,
                    call.expected_journal_head,
                    call.expected_fence,
                    call.publication,
                    prep.vouched->text(),
                    nullptr,
                    nullptr,
                    call.expected_lease ? &*call.expected_lease : nullptr,
                    call.next_lease ? &*call.next_lease : nullptr,
                    stored_history_vouched,
                    prep.vouched};

                detail::transition::TransitionPlan plan;
                const auto verdict = detail::transition::validate_transition(
                    request, head ? &*head : nullptr, (current && current->lease) ? &*current->lease : nullptr,
                    vouched_reads, plan);
                if (verdict == detail::transition::TransitionVerdict::Conflict) {
                    if (prep.vouched != nullptr) prep.vouched->clear_parsed();
                    attempt_verdicts[k] = ProgramTransitionPublishResult::Conflict;
                    continue;
                }
                if (verdict == detail::transition::TransitionVerdict::AlreadyPresent) {
                    if (prep.vouched != nullptr) prep.vouched->clear_parsed();
                    attempt_verdicts[k] = ProgramTransitionPublishResult::AlreadyPresent;
                    continue;
                }

                std::optional<ProgramChildRelationHead> parent_before;
                std::optional<ProgramChildRelationHead> own_before;
                if (plan.relation_head) {
                    parent_before = vouched_reads.relation_head(
                        plan.relation_head->data().parent_run_id,
                        detail::transition::TransitionReads::Lock::Update);
                }
                if (plan.closed_relation_head) {
                    own_before = vouched_reads.relation_head(
                        plan.closed_relation_head->data().parent_run_id,
                        detail::transition::TransitionReads::Lock::Update);
                }

                auto member_stage = std::make_unique<BatchMemberStage>(tx_stage, overlay);
                mv3::V3CodecEnv member_write_env = slot.v3_codec->write_env();
                member_write_env.batch_kept      = &batch_kept;
                const mv3::WritePlan write_plan = mv3::with_v3_read_scope(overlay, [&](mv3::V3ScopedLayout layout) {
                    return mv3::plan_v3_publication(
                        *member_stage, layout, member_write_env,
                        mv3::PublicationWrite{request, plan, parent_before, own_before, false, false, false, false,
                                              false, false, std::nullopt});
                });
                if (prep.vouched != nullptr) prep.vouched->clear_parsed();
                mv3::apply_v3_write_plan(*member_stage, write_plan);
                if (!mv3::validate_v3_stage_expectations(member_stage->state.staged).ok()) {
                    tx_stage.rollback();
                    return std::nullopt;
                }
                overlay.fold_stage(member_stage->state);
                batch_kept.fold_actions(member_stage->state.after_commit);
                batch_cache.run_records.erase(prep.run_id);
                if (call.publication.run_lineage) {
                    batch_cache.lineage_heads.erase(call.publication.run_lineage->lineage_id());
                }
                if (call.publication.fork_source_lineage) {
                    batch_cache.lineage_heads.erase(call.publication.fork_source_lineage->lineage_id());
                }
                if (call.publication.recorded_replay_source_lineage) {
                    batch_cache.lineage_heads.erase(call.publication.recorded_replay_source_lineage->lineage_id());
                }
                if (call.publication.run_generation) {
                    batch_cache.generations.erase(
                        {call.publication.run_generation->lineage_id(), call.publication.run_generation->generation()});
                }
                if (plan.relation_head) {
                    batch_cache.relation_heads[plan.relation_head->data().parent_run_id] = *plan.relation_head;
                }
                if (plan.closed_relation_head) {
                    batch_cache.relation_heads[plan.closed_relation_head->data().parent_run_id] =
                        *plan.closed_relation_head;
                }
                if (plan.relation_row) {
                    batch_cache.relation_rows[{plan.relation_row->parent_run_id(), plan.relation_row->child_run_id()}] =
                        *plan.relation_row;
                }

                for (const auto& segment : write_plan.segments) {
                    detail::record_v3::StoredSegment stored;
                    stored.key     = segment.key;
                    stored.segment = segment.segment;
                    all_planned_segments.push_back(std::move(stored));
                }
                all_planned_run_lineages.insert(all_planned_run_lineages.end(), write_plan.run_lineages.begin(),
                                                write_plan.run_lineages.end());
                attempt_verdicts[k] = ProgramTransitionPublishResult::Published;
                admitted.push_back(AdmittedMember{k, current.has_value(), std::move(member_stage)});
            }

            if (admitted.empty()) {
                tx_stage.rollback();
                for (std::size_t k = 0; k < valid.size(); ++k) {
                    results[valid[k].call_index].result = attempt_verdicts[k];
                    run_record_cache.erase(batch_owner, valid[k].run_id);
                }
                return results;
            }

            std::vector<const pv3::PostgresStageState*> stage_ptrs;
            stage_ptrs.reserve(admitted.size());
            for (const auto& m : admitted) stage_ptrs.push_back(&m.stage->state);

            pv3::PostgresWriteOptions write_options;
            write_options.raise_store_write_format =
                v3_stored_write_format.load(std::memory_order_relaxed) != pv3::schema::kV3WriteFormat;
            write_options.use_pipeline = pipeline_enabled;

            bool                     lost_commit = false;
            pv3::PostgresCommitResult commit_res;
            try {
                commit_res = pv3::commit_postgres_batch(slot.connection, stage_ptrs, write_options);
            } catch (const pv3::PostgresV3Error& error) {
                if (error.reason() == pv3::PostgresV3ErrorReason::CommitOutcomeUnknown) {
                    lost_commit = true;
                } else if (error.reason() == pv3::PostgresV3ErrorReason::TransactionNotActive &&
                           (attempt_resets.was_reset() || PQstatus(slot.connection) != CONNECTION_OK)) {
                    tx_stage.rollback();
                    if (retry_on_session_loss()) continue;
                    return std::nullopt;
                } else {
                    tx_stage.rollback();
                    throw;
                }
            }

            const auto apply_committed = [&]() {
                for (auto& m : admitted) {
                    for (auto& action : m.stage->state.after_commit) {
                        tx_stage.after_commit(std::move(action));
                    }
                }
                tx_stage.complete_commit();
                v3_stored_write_format.store(pv3::schema::kV3WriteFormat, std::memory_order_relaxed);
                {
                    std::lock_guard cache_lock(cache_fence_mutex);
                    const bool      cache_fresh =
                        (gc_invalidation_epoch.load(std::memory_order_acquire) == write_epoch);
                    if (cache_fresh) {
                        record_committed_ordinals(seeded.committed_ordinals(), all_planned_run_lineages);
                        for (const auto& m : admitted) {
                            const auto& prep = valid[m.prep_index];
                            const auto& call = call_of(items[prep.call_index]);
                            if (call.publication.run_generation) {
                                generations.erase(batch_owner, call.publication.run_generation->lineage_id(),
                                                  call.publication.run_generation->generation());
                            }
                            if (call.publication.run_record.terminal_result() ||
                                call.publication.run_record.has_runtime_overlay()) {
                                run_record_cache.erase(batch_owner, prep.run_id);
                            } else {
                                run_record_cache.put(batch_owner, prep.run_id, prep.run_record_bytes,
                                                     call.publication.run_record);
                            }
                            auto& prev = previous_entries[m.prep_index];
                            const std::optional<ProgramOwnHeadHint> previous_hint =
                                prev ? std::optional<ProgramOwnHeadHint>(prev->hint) : std::nullopt;
                            detail::record_published_head(
                                own_heads, batch_owner, prep.run_id, call.expected_journal_head, previous_hint,
                                call.publication, m.run_existed, prev ? std::move(prev->vouched) : nullptr, true);
                            if (call.publication.run_lineage) {
                                if (call.publication.run_generation &&
                                    call.publication.run_lineage->active_generation() ==
                                        call.publication.run_generation->generation()) {
                                    v3_ordinal_cache.record_lineage_active_run_by_scope(
                                        batch_owner, call.publication.run_lineage->lineage_id(), prep.run_id,
                                        call.publication.run_generation->generation());
                                } else {
                                    v3_ordinal_cache.erase_lineage_active_run_if_generation_differs(
                                        batch_owner, call.publication.run_lineage->lineage_id(),
                                        call.publication.run_lineage->active_generation());
                                }
                            }
                        }
                    } else {
                        if (slot.v3_codec) slot.v3_codec->drop_kept_scopes();
                        for (const auto& m : admitted) {
                            run_record_cache.erase(batch_owner, valid[m.prep_index].run_id);
                        }
                    }
                }
                for (std::size_t k = 0; k < valid.size(); ++k) {
                    results[valid[k].call_index].result = attempt_verdicts[k];
                    if (attempt_verdicts[k] != ProgramTransitionPublishResult::Published) {
                        run_record_cache.erase(batch_owner, valid[k].run_id);
                    }
                }
                return results;
            };

            if (lost_commit) {
                std::vector<V3MovedRef> moved;
                std::map<std::pair<detail::record_v3::StreamKind, std::uint64_t>, std::size_t> moved_index;
                const auto push_moved = [&](detail::record_v3::StreamKind kind, std::uint64_t subject,
                                            std::optional<mv3::RefTuple> expected, mv3::RefTuple next) {
                    const auto key = std::pair{kind, subject};
                    const auto it  = moved_index.find(key);
                    if (it == moved_index.end()) {
                        moved_index.emplace(key, moved.size());
                        moved.push_back(V3MovedRef{kind, subject, std::move(expected), std::move(next)});
                    } else {
                        moved[it->second].after = std::move(next);
                    }
                };
                for (const auto& m : admitted) {
                    const auto& st = m.stage->state.staged;
                    for (const auto& mv : st.run_moves) {
                        push_moved(detail::record_v3::StreamKind::Run, mv.subject, mv.expected,
                                   mv3::RefTuple{mv.next.sequence, mv.next.fence, mv.next.head_id});
                    }
                    for (const auto& mv : st.relation_moves) {
                        push_moved(detail::record_v3::StreamKind::Relation, mv.subject, mv.expected,
                                   mv3::RefTuple{mv.next.sequence, std::nullopt, mv.next.head_id});
                    }
                    for (const auto& mv : st.lineage_moves) {
                        push_moved(detail::record_v3::StreamKind::Lineage, mv.subject, mv.expected,
                                   mv3::RefTuple{mv.next.sequence, std::nullopt, mv.next.head_id});
                    }
                }
                const LostCommit decision = decide_lost_commit(
                    slot, batch_owner, attempt_session, nullptr, transaction_id, moved, all_planned_segments);
                {
                    std::lock_guard stats_lock(stats_mutex);
                    v3_last_lost_commit_status = decision == LostCommit::Stored      ? "stored"
                                                 : decision == LostCommit::NotStored ? "not stored"
                                                 : decision == LostCommit::InProgress ? "in progress"
                                                                                      : "unknown";
                }
                if (decision == LostCommit::Stored) {
                    return apply_committed();
                }
                if (decision == LostCommit::NotStored && !connection_replaced) {
                    connection_replaced = true;
                    v3_retries.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                const auto unknown_err = std::make_exception_ptr(ProgramTransitionOutcomeUnknown(
                    "PostgreSQL Program transition batch lost its COMMIT answer and the stored heads are neither the "
                    "ones it wrote nor the ones it started from"));
                for (std::size_t k = 0; k < valid.size(); ++k) {
                    if (attempt_verdicts[k] == ProgramTransitionPublishResult::Published) {
                        results[valid[k].call_index].error = unknown_err;
                    } else {
                        results[valid[k].call_index].result = attempt_verdicts[k];
                    }
                }
                return results;
            }

            if (commit_res.ok()) {
                return apply_committed();
            }
            tx_stage.rollback();
            if (commit_res.verdict.kind == mv3::VerdictKind::TargetCollected) {
                invalidate_caches_for_gc(batch_owner);
                return std::nullopt;
            }
            if (commit_res.verdict.kind == mv3::VerdictKind::RetryableConflict) {
                invalidate_caches_for_gc(batch_owner);
                if (attempt + 1 < kMaxBatchAttempts) {
                    v3_retries.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                return std::nullopt;
            }
            if (commit_res.concurrent && attempt + 1 < kMaxBatchAttempts) {
                v3_retries.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            return std::nullopt;
        } catch (const pv3::PostgresV3StatementError& error) {
            if (error.sqlstate() == pv3::schema::kSerializationFailureSqlState &&
                is_clean_idle_connection(slot.connection)) {
                v3_retries.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (retry_on_session_loss()) continue;
            return std::nullopt;
        } catch (const PgError& error) {
            if (error.sqlstate() == pv3::schema::kSerializationFailureSqlState &&
                is_clean_idle_connection(slot.connection)) {
                v3_retries.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (retry_on_session_loss()) continue;
            return std::nullopt;
        } catch (const pv3::PostgresSeedRetryRequired&) {
            if (seed_retries++ >= 64U) return std::nullopt;
            if (!is_clean_idle_connection(slot.connection)) reset_slot_connection(slot);
            v3_retries.fetch_add(1, std::memory_order_relaxed);
            continue;
        } catch (const std::runtime_error&) {
            if (retry_on_session_loss()) continue;
            return std::nullopt;
        }
    }

    return std::nullopt;
}

}  // namespace neograph::program
