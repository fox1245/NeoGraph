#include "postgres_v3_source.h"
#include "postgres_pipeline.h"
#include "postgres_v3_error.h"
#include "postgres_v3_open_internal.h"

#include <postgres_v3_schema_generated.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace neograph::program::detail::postgres_v3 {
namespace {

static_assert(schema::kDigestBytes == record_v3::kOwnIdBytes);
static_assert(schema::kMaxParamBytes == detail::kMaxPgParamBytes);

struct PgResultCloser {
    void operator()(PGresult* res) const noexcept {
        if (res) PQclear(res);
    }
};
using PgResultPtr = std::unique_ptr<PGresult, PgResultCloser>;

void check_pg_raw_result(PGconn* connection, PGresult* res, std::string_view operation) {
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

void check_pg_result(PGconn* connection, const PgResultPtr& res, std::string_view operation) {
    check_pg_raw_result(connection, res.get(), operation);
}

void check_commit_result(PGconn* connection, PGresult* res) {
    check_pg_raw_result(connection, res, "PostgreSQL v3 commit");
    const char* tag = PQcmdStatus(res);
    if (!tag || std::string_view(tag) != "COMMIT") {
        throw std::runtime_error("PostgreSQL v3 transaction did not commit");
    }
}

PgResultPtr exec_sql(PGconn* connection, std::string_view sql) {
    const std::string copy(sql);
    detail::note_pg_sync_query(connection);
    PgResultPtr res(PQexec(connection, copy.c_str()));
    check_pg_result(connection, res, "PostgreSQL v3 bootstrap command");
    return res;
}

PgResultPtr exec_params(PGconn* connection, std::string_view sql,
                        const std::vector<std::optional<std::string>>& params) {
    const auto  wire_params = detail::text_params(params);
    PgResultPtr res(detail::exec_params_formatted(connection, sql, wire_params).release());
    check_pg_result(connection, res, "PostgreSQL v3 bootstrap query");
    return res;
}

class TxGuard final {
public:
    explicit TxGuard(PGconn* connection) : connection_(connection), reset_scope_(connection) {}
    TxGuard(const TxGuard&) = delete;
    TxGuard& operator=(const TxGuard&) = delete;

    ~TxGuard() {
        if (committed_ || !connection_) return;
#ifdef LIBPQ_HAS_PIPELINING
        if (PQpipelineStatus(connection_) != PQ_PIPELINE_OFF) {
            detail::reset_pg_connection(connection_);
            return;
        }
#endif
        if (PQstatus(connection_) == CONNECTION_OK && PQtransactionStatus(connection_) != PQTRANS_IDLE) {
            const std::string rb(schema::kRollbackSql);
            detail::note_pg_sync_query(connection_);
            PgResultPtr res(PQexec(connection_, rb.c_str()));
            (void)res;
        }
        if (PQstatus(connection_) != CONNECTION_OK || PQtransactionStatus(connection_) != PQTRANS_IDLE ||
            PQisnonblocking(connection_) != 0) {
            detail::reset_pg_connection(connection_);
        }
    }

    void mark_committed() noexcept { committed_ = true; }

    void commit() {
        if (reset_scope_.was_reset()) {
            throw detail::PgTransactionError(
                detail::PgTransactionErrorReason::ConnectionReset,
                "PostgreSQL v3 transaction cannot commit because its connection was reset");
        }
        const auto tx_status = PQtransactionStatus(connection_);
        if (!connection_ || (tx_status != PQTRANS_INTRANS && tx_status != PQTRANS_INERROR)) {
            throw detail::PgTransactionError(
                detail::PgTransactionErrorReason::NotInTransaction,
                "PostgreSQL v3 transaction cannot commit when no transaction is active");
        }
        const auto res = exec_sql(connection_, schema::kCommitSql);
        check_commit_result(connection_, res.get());
        committed_ = true;
    }

private:
    PGconn*                        connection_ = nullptr;
    detail::PgConnectionResetScope reset_scope_;
    bool                           committed_  = false;
};

std::string_view cell_sv(PGresult* res, int row, int col) {
    return std::string_view(PQgetvalue(res, row, col), static_cast<std::size_t>(PQgetlength(res, row, col)));
}

std::string_view cell_sv(const PgResultPtr& res, int row, int col) {
    return cell_sv(res.get(), row, col);
}

std::int64_t parse_i64_strict(std::string_view text, PostgresV3ErrorReason reason, std::string_view field) {
    if (text.empty()) {
        throw PostgresV3Error(reason, "PostgreSQL v3 " + std::string(field) + " is empty");
    }
    std::int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        throw PostgresV3Error(reason, "PostgreSQL v3 " + std::string(field) + " has invalid integer syntax");
    }
    return value;
}

std::string format_u64(std::uint64_t value, std::string_view field) {
    if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw PostgresV3Error(PostgresV3ErrorReason::IntegerOutOfRange,
                              "PostgreSQL v3 " + std::string(field) + " exceeds signed 64-bit range");
    }
    return std::to_string(static_cast<std::int64_t>(value));
}

std::optional<std::string> try_format_positive_i64(std::uint64_t value) {
    if (value == 0 || value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return std::nullopt;
    }
    return std::to_string(static_cast<std::int64_t>(value));
}

void require_v3_bind_length(std::string_view value, std::string_view field) {
    if (value.size() > schema::kMaxParamBytes) {
        throw PostgresV3Error(PostgresV3ErrorReason::BindLengthExceeded,
                              "PostgreSQL v3 " + std::string(field) + " exceeds server bind length limit");
    }
}

void require_idle_connection(PGconn* connection, std::string_view op) {
    if (!connection) {
        throw std::invalid_argument("PostgreSQL v3 " + std::string(op) + " requires a non-null connection");
    }
    if (PQstatus(connection) != CONNECTION_OK) {
        const char* detail = PQerrorMessage(connection);
        throw std::runtime_error("PostgreSQL v3 " + std::string(op) + " connection is not ready: " +
                                 (detail ? detail : ""));
    }
#ifdef LIBPQ_HAS_PIPELINING
    if (PQpipelineStatus(connection) != PQ_PIPELINE_OFF) {
        throw std::runtime_error("PostgreSQL v3 " + std::string(op) + " requires pipeline mode to be off");
    }
#endif
    if (PQtransactionStatus(connection) != PQTRANS_IDLE) {
        throw PostgresV3Error(PostgresV3ErrorReason::TransactionAlreadyActive,
                              "PostgreSQL v3 " + std::string(op) + " requires an idle connection");
    }
}

struct OpenPresence {
    bool had_header                  = false;
    bool had_profiles                = false;
    bool legacy_v2_complete          = false;
    bool v3_tables_readable          = true;
    bool v2_v3_stream_guard_complete = false;
};

OpenPresence parse_open_presence(PGresult* res) {
    if (!res || PQntuples(res) != 1 || PQnfields(res) != 5) {
        throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader,
                              "PostgreSQL v3 catalog open presence probe returned unexpected shape");
    }
    for (int column = 0; column < 5; ++column) {
        if (PQgetisnull(res, 0, column)) {
            throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader,
                                  "PostgreSQL v3 catalog open presence probe returned unexpected shape");
        }
    }
    return OpenPresence{cell_sv(res, 0, 0) == "t", cell_sv(res, 0, 1) == "t", cell_sv(res, 0, 2) == "t",
                        cell_sv(res, 0, 3) == "t", cell_sv(res, 0, 4) == "t"};
}

// The SQLSTATE the server answers for a statement the role may not run (insufficient_privilege).
constexpr std::string_view kInsufficientPrivilegeSqlState = "42501";

[[noreturn]] void throw_missing_v3_read_privilege() {
    throw PostgresV3Error(PostgresV3ErrorReason::MissingPrivilege,
                          "PostgreSQL role lacks SELECT on " + std::string(schema::kStoreHeaderTableName) + " and " +
                              std::string(schema::kCodecProfileTableName) +
                              ", which every store needs to open a database that holds v3 tables");
}

// A read of the v3 header or profiles that the server refused for lack of a privilege is a typed refusal.
void check_v3_metadata_result(PGconn* connection, PGresult* res, std::string_view operation) {
    if (res && PQresultStatus(res) == PGRES_FATAL_ERROR) {
        const char* sqlstate = PQresultErrorField(res, PG_DIAG_SQLSTATE);
        if (sqlstate && std::string_view(sqlstate) == kInsufficientPrivilegeSqlState) throw_missing_v3_read_privilege();
    }
    check_pg_raw_result(connection, res, operation);
}

PgResultPtr exec_v3_metadata_sql(PGconn* connection, std::string_view sql) {
    const std::string copy(sql);
    detail::note_pg_sync_query(connection);
    PgResultPtr res(PQexec(connection, copy.c_str()));
    check_v3_metadata_result(connection, res.get(), "PostgreSQL v3 metadata query");
    return res;
}

std::pair<bool, bool> parse_presence_pair(PGresult* res) {
    if (!res || PQntuples(res) != 1 || PQnfields(res) != 2 || PQgetisnull(res, 0, 0) || PQgetisnull(res, 0, 1)) {
        throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader,
                              "PostgreSQL v3 catalog table probe returned unexpected shape");
    }
    return {cell_sv(res, 0, 0) == "t", cell_sv(res, 0, 1) == "t"};
}

std::int64_t parse_and_verify_store_header(PGresult* hdr) {
    if (PQnfields(hdr) != static_cast<int>(schema::kStoreHeaderColumnCount)) {
        throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader,
                              "PostgreSQL v3 store_header column count is unexpected");
    }
    const int rows = PQntuples(hdr);
    if (rows == 0) {
        throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader, "PostgreSQL v3 store_header table is empty");
    }
    if (rows != 1) {
        throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader,
                              "PostgreSQL v3 store_header contains multiple rows");
    }
    for (int c = 0; c < static_cast<int>(schema::kStoreHeaderColumnCount); ++c) {
        if (PQgetisnull(hdr, 0, c)) {
            throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader,
                                  "PostgreSQL v3 store_header column is null");
        }
    }
    const std::int64_t id =
        parse_i64_strict(cell_sv(hdr, 0, 0), PostgresV3ErrorReason::CorruptStoreHeader, "store_header.id");
    const std::int64_t format_version =
        parse_i64_strict(cell_sv(hdr, 0, 1), PostgresV3ErrorReason::CorruptStoreHeader, "store_header.format_version");
    const std::int64_t stored_write_format =
        parse_i64_strict(cell_sv(hdr, 0, 2), PostgresV3ErrorReason::CorruptStoreHeader, "store_header.write_format");
    const std::int64_t metadata_version = parse_i64_strict(cell_sv(hdr, 0, 3), PostgresV3ErrorReason::CorruptStoreHeader,
                                                           "store_header.metadata_version");

    if (id != schema::kStoreHeaderRowId) {
        throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader,
                              "PostgreSQL v3 store_header id must equal " + std::to_string(schema::kStoreHeaderRowId));
    }
    if (format_version != schema::kFormatVersion) {
        throw PostgresV3Error(PostgresV3ErrorReason::UnknownFormatVersion,
                              "Unsupported PostgreSQL v3 store format_version: " + std::to_string(format_version));
    }
    if (metadata_version != schema::kMetadataVersion) {
        throw PostgresV3Error(PostgresV3ErrorReason::UnknownMetadataVersion,
                              "Unsupported PostgreSQL v3 store metadata_version: " +
                                  std::to_string(metadata_version));
    }
    if (!record_v3::is_allowed_write_format(stored_write_format)) {
        throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader,
                              "PostgreSQL v3 store_header write_format is not declared: " +
                                  std::to_string(stored_write_format));
    }
    return stored_write_format;
}

record_v3::CodecProfileTable parse_and_verify_codec_profiles(PGresult*                         prof,
                                                             const record_v3::ContainerRules& rules) {
    if (PQnfields(prof) != static_cast<int>(schema::kCodecProfileColumnCount)) {
        throw PostgresV3Error(PostgresV3ErrorReason::CodecProfileMismatch,
                              "PostgreSQL v3 codec_profile column count is unexpected");
    }
    const auto read_opt_u64 = [&](int row, int col) -> std::optional<std::uint64_t> {
        if (PQgetisnull(prof, row, col)) return std::nullopt;
        const std::int64_t v =
            parse_i64_strict(cell_sv(prof, row, col), PostgresV3ErrorReason::CodecProfileMismatch, "codec_profile");
        if (v < 0) {
            throw PostgresV3Error(PostgresV3ErrorReason::CodecProfileMismatch,
                                  "PostgreSQL v3 codec_profile unsigned column is negative");
        }
        return static_cast<std::uint64_t>(v);
    };
    const auto read_opt_i64 = [&](int row, int col) -> std::optional<std::int64_t> {
        if (PQgetisnull(prof, row, col)) return std::nullopt;
        return parse_i64_strict(cell_sv(prof, row, col), PostgresV3ErrorReason::CodecProfileMismatch,
                                "codec_profile.level");
    };

    const int                            rows = PQntuples(prof);
    std::vector<record_v3::CodecProfile> stored;
    stored.reserve(static_cast<std::size_t>(rows));
    for (int r = 0; r < rows; ++r) {
        const auto pid_opt  = read_opt_u64(r, 0);
        const auto cver_opt = read_opt_u64(r, 1);
        const auto ft_opt   = read_opt_u64(r, 2);
        const auto cid_opt  = read_opt_u64(r, 3);
        if (!pid_opt || !cver_opt || !ft_opt || !cid_opt || *pid_opt != stored.size()) {
            throw PostgresV3Error(PostgresV3ErrorReason::CodecProfileMismatch,
                                  "PostgreSQL v3 codec_profile ids must be dense from 0");
        }
        record_v3::CodecProfile entry;
        entry.container_version   = *cver_opt;
        entry.field_table_version = *ft_opt;
        entry.codec_id            = *cid_opt;
        entry.dictionary_id       = read_opt_u64(r, 4);
        entry.window_log          = read_opt_u64(r, 5);
        entry.level               = read_opt_i64(r, 6);
        entry.restart_frame_k     = read_opt_u64(r, 7);
        stored.push_back(std::move(entry));
    }

    try {
        return record_v3::CodecProfileTable::restore(std::move(stored), rules);
    } catch (const record_v3::RecordV3Error& err) {
        throw PostgresV3Error(PostgresV3ErrorReason::CodecProfileMismatch,
                              std::string("PostgreSQL v3 codec_profile validation failed: ") + err.what());
    }
}

std::optional<std::uint64_t> find_profile_id(const record_v3::CodecProfileTable& table,
                                             const record_v3::CodecProfile&      wp) noexcept {
    const auto profiles = table.profiles();
    for (std::size_t i = 0; i < profiles.size(); ++i) {
        if (profiles[i] == wp) return static_cast<std::uint64_t>(i);
    }
    return std::nullopt;
}

}  // namespace

std::string_view to_string(PostgresV3ErrorReason reason) noexcept {
    switch (reason) {
    case PostgresV3ErrorReason::InvalidWriteFormat:
        return "InvalidWriteFormat";
    case PostgresV3ErrorReason::UnknownFormatVersion:
        return "UnknownFormatVersion";
    case PostgresV3ErrorReason::UnknownMetadataVersion:
        return "UnknownMetadataVersion";
    case PostgresV3ErrorReason::CorruptStoreHeader:
        return "CorruptStoreHeader";
    case PostgresV3ErrorReason::CodecProfileMismatch:
        return "CodecProfileMismatch";
    case PostgresV3ErrorReason::DualStreamLayout:
        return "DualStreamLayout";
    case PostgresV3ErrorReason::V3StreamUnderWriteFormat2:
        return "V3StreamUnderWriteFormat2";
    case PostgresV3ErrorReason::StageRefused:
        return "StageRefused";
    case PostgresV3ErrorReason::IntegerOutOfRange:
        return "IntegerOutOfRange";
    case PostgresV3ErrorReason::BindLengthExceeded:
        return "BindLengthExceeded";
    case PostgresV3ErrorReason::UncapturedSnapshotStream:
        return "UncapturedSnapshotStream";
    case PostgresV3ErrorReason::TransactionAlreadyActive:
        return "TransactionAlreadyActive";
    case PostgresV3ErrorReason::TransactionNotActive:
        return "TransactionNotActive";
    case PostgresV3ErrorReason::OrdinalAssignedByDatabase:
        return "OrdinalAssignedByDatabase";
    case PostgresV3ErrorReason::MissingPrivilege:
        return "MissingPrivilege";
    case PostgresV3ErrorReason::CommitOutcomeUnknown:
        return "CommitOutcomeUnknown";
    case PostgresV3ErrorReason::UnsupportedTestHook:
        return "UnsupportedTestHook";
    }
    return "Unknown";
}

namespace {

struct PreparedStatementCatalog {
    struct LiteralEntry {
        std::size_t                  size = 0;
        detail::PgPreparedDescriptor desc;
    };

    PreparedStatementCatalog() {
        for (const auto& entry : schema::kPreparableStatements) {
            auto existing = by_content.find(entry.sql);
            detail::PgPreparedDescriptor desc{};
            if (existing == by_content.end()) {
                if (names.size() >= static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::max())) {
                    throw std::logic_error("PostgreSQL v3 prepared statement catalog exceeds uint16_t slots");
                }
                const auto id = static_cast<std::uint16_t>(names.size());
                names.push_back("ng_v3_p_" + std::to_string(id));
                desc = detail::PgPreparedDescriptor{id, names.back().c_str(), entry.sql.data()};
                by_content.emplace(entry.sql, desc);
            } else {
                desc = existing->second;
            }
            by_literal_ptr.emplace(entry.sql.data(), LiteralEntry{entry.sql.size(), desc});
        }
    }

    std::deque<std::string>                                          names;
    std::unordered_map<std::string_view, detail::PgPreparedDescriptor> by_content;
    std::unordered_map<const char*, LiteralEntry>                    by_literal_ptr;
};

const PreparedStatementCatalog& v3_prepared_catalog() {
    static const PreparedStatementCatalog& catalog = *new PreparedStatementCatalog();
    return catalog;
}

}  // namespace

std::optional<detail::PgPreparedDescriptor> lookup_v3_prepared_statement(std::string_view sql) noexcept {
    try {
        const auto& catalog = v3_prepared_catalog();
        if (const auto lit = catalog.by_literal_ptr.find(sql.data());
            lit != catalog.by_literal_ptr.end() && lit->second.size == sql.size()) {
            return lit->second.desc;
        }
        if (const auto hit = catalog.by_content.find(sql); hit != catalog.by_content.end()) {
            return hit->second;
        }
        return std::nullopt;
    } catch (...) {
        return std::nullopt;
    }
}

void enable_v3_prepared_statements(PGconn* connection) {
    if (!connection) return;
    detail::set_pg_prepared_statement_resolver(connection, &lookup_v3_prepared_statement);
}

void prewarm_v3_prepared_statements(PGconn* connection) noexcept {
#ifdef LIBPQ_HAS_PIPELINING
    if (!connection || PQstatus(connection) != CONNECTION_OK ||
        PQtransactionStatus(connection) != PQTRANS_IDLE ||
        !detail::pipeline_mode_supported() ||
        PQpipelineStatus(connection) != PQ_PIPELINE_OFF) {
        return;
    }
    try {
        enable_v3_prepared_statements(connection);
        auto* const state = detail::pg_conn_detail::find_reset_state(connection);
        if (!state || !state->prepared_resolver) return;

        static constexpr std::array<std::string_view, 103> kHotV3Sqls{{
            schema::kLockOwnerSharedTransactionSql,
            schema::kSelectCodecProfilesSql,
            schema::kSelectCurrentXactIdSql,
            schema::kLockLineageRefShareSql,
            schema::kLockLineageRefUpdateSql,
            schema::kLockRunRefShareSql,
            schema::kLockRunRefUpdateSql,
            schema::kLockRelationRefShareSql,
            schema::kLockRelationRefUpdateSql,
            schema::kLockLineageRefsBatchShareSql,
            schema::kLockLineageRefsBatchUpdateSql,
            schema::kLockRunRefsBatchShareSql,
            schema::kLockRunRefsBatchUpdateSql,
            schema::kLockRelationRefsBatchShareSql,
            schema::kLockRelationRefsBatchUpdateSql,
            schema::kSeedRunSql,
            schema::kSeedRunsBatchSql,
            schema::kSeedRunIndexRowsSql,
            schema::kSeedRunIndexRowsBatchSql,
            schema::kSeedLineageSql,
            schema::kSeedLineagesBatchSql,
            schema::kSeedGenerationsSql,
            schema::kSeedGenerationsBatchSql,
            schema::kSeedRelationSql,
            schema::kSeedRelationsBatchSql,
            schema::kSeedChildrenForChildrenSql,
            schema::kSeedChildrenSql,
            schema::kSeedEffectIdsSql,
            schema::kSeedRunLineageSql,
            schema::kSeedRunLineageGenerationsSql,
            schema::kInsertOwnerWithGcStateSql,
            schema::kInsertOwnerSql,
            schema::kInsertGcStateIfAbsentSql,
            schema::kInsertRunSql,
            schema::kInsertLineageSql,
            schema::kInsertRunByScopeSql,
            schema::kInsertRunsByScopeBatchSql,
            schema::kInsertLineageByScopeSql,
            schema::kInsertLineagesByScopeBatchSql,
            schema::kReadRunSql,
            schema::kReadRelationHeadSql,
            schema::kReadRelationRowSql,
            schema::kReadGenerationSql,
            schema::kFetchSegmentsSql,
            schema::kSelectOwnerOrdinalByScopeSql,
            schema::kSelectLineageOrdinalByScopeAndIdSql,
            schema::kSelectRunOrdinalByScopeAndIdSql,
            schema::kSelectRunLineageIdByScopeSql,
            schema::kSelectRunRefByOrdinalSql,
            schema::kSelectLineageRefByOrdinalSql,
            schema::kSelectRelationRefByOrdinalSql,
            schema::kReadRunRefByOrdinalSql,
            schema::kReadLineageRefByOrdinalSql,
            schema::kReadRelationRefByOrdinalSql,
            schema::kSelectRunSegmentMetaSql,
            schema::kSelectLineageSegmentMetaSql,
            schema::kSelectRelationSegmentMetaSql,
            schema::kSelectGenerationIndexSql,
            schema::kSelectEffectIdSegmentSql,
            schema::kSelectCapsuleSegmentSql,
            schema::kSelectSynthesisHeadSegmentSql,
            schema::kSelectChildSegmentSql,
            schema::kSelectReencodedStreamSql,
            schema::kSelectRunStreamPresenceSql,
            schema::kSelectLineageStreamPresenceSql,
            schema::kSelectRelationStreamPresenceSql,
            schema::kInsertRunSegmentSql,
            schema::kInsertLineageSegmentSql,
            schema::kInsertRelationSegmentSql,
            schema::kInsertSegmentEdgeSql,
            schema::kInsertSegmentEdgesBatchSql,
            schema::kInsertRunSegmentsBatchSql,
            schema::kInsertLineageSegmentsBatchSql,
            schema::kInsertRelationSegmentsBatchSql,
            schema::kInsertGenerationIndexSql,
            schema::kInsertGenerationIndexBatchSql,
            schema::kInsertChildIndexSql,
            schema::kInsertChildIndexBatchSql,
            schema::kInsertEffectIdIndexSql,
            schema::kInsertCapsuleIndexSql,
            schema::kInsertSynthesisHeadIndexSql,
            schema::kInsertRunRefGuardedSql,
            schema::kInsertRunRefsGuardedBatchSql,
            schema::kUpdateRunRefCasGuardedSql,
            schema::kUpdateRunRefsCasGuardedBatchSql,
            schema::kInsertLineageRefGuardedSql,
            schema::kInsertLineageRefsGuardedBatchSql,
            schema::kUpdateLineageRefCasGuardedSql,
            schema::kUpdateLineageRefsCasGuardedBatchSql,
            schema::kInsertRelationRefGuardedSql,
            schema::kUpdateRelationRefCasGuardedSql,
            schema::kSetRunLineageGuardedSql,
            schema::kSetRunLineagesGuardedBatchSql,
            schema::kRaiseStoreHeaderWriteFormatSql,
            schema::kExpectRunRefGuardedSql,
            schema::kExpectRunRefAbsentGuardedSql,
            schema::kExpectRunRefsAbsentGuardedBatchSql,
            schema::kExpectLineageRefGuardedSql,
            schema::kExpectLineageRefAbsentGuardedSql,
            schema::kExpectLineageRefsAbsentGuardedBatchSql,
            schema::kExpectRelationRefGuardedSql,
            schema::kExpectRelationRefAbsentGuardedSql,
            schema::kExpectRelationRefsAbsentGuardedBatchSql,
        }};

        std::vector<detail::PgPreparedDescriptor> to_prepare;
        to_prepare.reserve(kHotV3Sqls.size());
        std::set<std::uint16_t> queued_ids;
        for (const std::string_view sql : kHotV3Sqls) {
            if (const auto desc = state->prepared_resolver(sql);
                desc && desc->wire_name && desc->sql_cstr && !state->is_prepared(desc->id) &&
                queued_ids.insert(desc->id).second) {
                state->reserve_prepared_slot(desc->id);
                to_prepare.push_back(*desc);
            }
        }
        if (to_prepare.empty()) return;

        auto flush_pipeline = [&]() -> bool {
            for (;;) {
                const int flushed = PQflush(connection);
                if (flushed == 0) return true;
                if (flushed < 0) return false;
                const auto sock = PQsocket(connection);
                if (sock < 0) return false;
#ifdef _WIN32
                WSAPOLLFD wait{static_cast<SOCKET>(sock), POLLRDNORM | POLLWRNORM, 0};
                const int  ready    = WSAPoll(&wait, 1, -1);
                const bool readable = ready > 0 && (wait.revents & (POLLRDNORM | POLLERR | POLLHUP));
#else
                pollfd wait{sock, POLLIN | POLLOUT, 0};
                const int ready = ::poll(&wait, 1, -1);
                if (ready < 0 && errno == EINTR) continue;
                const bool readable = ready > 0 && (wait.revents & (POLLIN | POLLERR | POLLHUP));
#endif
                if (ready < 0 || (readable && PQconsumeInput(connection) != 1)) return false;
            }
        };

        auto drain_pipeline = [&](std::size_t expected, auto&& on_result) -> bool {
            for (std::size_t i = 0; i < expected; ++i) {
                detail::PipelineResult res(PQgetResult(connection));
                on_result(i, res.get());
                while (PGresult* tail = PQgetResult(connection)) PQclear(tail);
            }
            while (PGresult* sync_res = PQgetResult(connection)) {
                const bool is_sync = PQresultStatus(sync_res) == PGRES_PIPELINE_SYNC;
                PQclear(sync_res);
                if (is_sync) return true;
            }
            return false;
        };

        if (PQenterPipelineMode(connection) != 1) return;
        const bool nonblocking_set = (PQsetnonblocking(connection, 1) == 0);
        std::size_t queued         = 0;
        if (nonblocking_set) {
            for (const auto& desc : to_prepare) {
                if (PQsendPrepare(connection, desc.wire_name, desc.sql_cstr, 0, nullptr) != 1) break;
                ++queued;
            }
        }
        bool synced = nonblocking_set && (queued == to_prepare.size()) && (PQpipelineSync(connection) == 1) &&
                      flush_pipeline();
        if (synced) {
            synced = drain_pipeline(queued, [&](std::size_t i, PGresult* res) {
                if (res != nullptr && PQresultStatus(res) == PGRES_COMMAND_OK) {
                    state->mark_prepared(to_prepare[i].id, to_prepare[i].wire_name);
                }
            });
        }
        if (synced) {
            // Execute one zero-row SELECT pass so force_generic_plan builds cached generic plans before timed calls.
            struct WarmSelect {
                std::string_view           sql;
                int                        n_params;
                std::array<const char*, 6> params;
            };
            static constexpr const char* kAbsent = "__ng_prewarm_absent__";
            static constexpr std::array<WarmSelect, 43> kWarmSelects{{
                {schema::kSelectCodecProfilesSql, 0, {}},
                {schema::kSelectOwnerOrdinalByScopeSql, 1, {kAbsent}},
                {schema::kSelectLineageOrdinalByScopeAndIdSql, 2, {kAbsent, kAbsent}},
                {schema::kSelectRunOrdinalByScopeAndIdSql, 2, {kAbsent, kAbsent}},
                {schema::kSelectRunLineageIdByScopeSql, 2, {kAbsent, kAbsent}},
                {schema::kSelectRunRefByOrdinalSql, 1, {"0"}},
                {schema::kSelectLineageRefByOrdinalSql, 1, {"0"}},
                {schema::kSelectRelationRefByOrdinalSql, 1, {"0"}},
                {schema::kReadRunRefByOrdinalSql, 1, {"0"}},
                {schema::kReadLineageRefByOrdinalSql, 1, {"0"}},
                {schema::kReadRelationRefByOrdinalSql, 1, {"0"}},
                {schema::kSelectRunSegmentMetaSql, 3, {"0", "0", "0"}},
                {schema::kSelectLineageSegmentMetaSql, 3, {"0", "0", "0"}},
                {schema::kSelectRelationSegmentMetaSql, 3, {"0", "0", "0"}},
                {schema::kFetchSegmentsSql, 4, {"0", "{}", "{}", "{}"}},
                {schema::kSeedRunSql, 4, {kAbsent, kAbsent, "1", "{}"}},
                {schema::kSeedRunsBatchSql, 4, {kAbsent, "{}", "1", "{}"}},
                {schema::kSeedRunIndexRowsSql, 3, {kAbsent, kAbsent, "1"}},
                {schema::kSeedRunIndexRowsBatchSql, 3, {kAbsent, "{}", "1"}},
                {schema::kSeedLineageSql, 3, {kAbsent, kAbsent, "1"}},
                {schema::kSeedLineagesBatchSql, 3, {kAbsent, "{}", "1"}},
                {schema::kSeedRunLineageSql, 3, {kAbsent, kAbsent, "1"}},
                {schema::kSeedRelationSql, 5, {kAbsent, kAbsent, "1", "{}", "{}"}},
                {schema::kSeedRelationsBatchSql, 5, {kAbsent, "{}", "1", "{}", "{}"}},
                {schema::kSeedGenerationsSql, 2, {kAbsent, kAbsent}},
                {schema::kSeedGenerationsBatchSql, 2, {kAbsent, "{}"}},
                {schema::kSeedRunLineageGenerationsSql, 2, {kAbsent, kAbsent}},
                {schema::kSeedChildrenSql, 2, {kAbsent, kAbsent}},
                {schema::kSeedChildrenForChildrenSql, 6, {kAbsent, kAbsent, "{}", "1", "{}", "{}"}},
                {schema::kSeedEffectIdsSql, 3, {kAbsent, kAbsent, "{}"}},
                {schema::kReadRunSql, 3, {kAbsent, kAbsent, "1"}},
                {schema::kReadRelationHeadSql, 3, {kAbsent, kAbsent, "1"}},
                {schema::kReadRelationRowSql, 4, {kAbsent, kAbsent, kAbsent, "1"}},
                {schema::kReadGenerationSql, 4, {kAbsent, kAbsent, "0", "1"}},
                {schema::kSelectGenerationIndexSql, 3, {"0", "0", "0"}},
                {schema::kSelectEffectIdSegmentSql, 3, {"0", "0", "\\x00"}},
                {schema::kSelectCapsuleSegmentSql, 3, {"0", "0", "\\x00"}},
                {schema::kSelectSynthesisHeadSegmentSql, 3, {"0", "0", "\\x00"}},
                {schema::kSelectChildSegmentSql, 3, {"0", "0", "0"}},
                {schema::kSelectReencodedStreamSql, 3, {"0", "1", "0"}},
                {schema::kSelectRunStreamPresenceSql, 2, {kAbsent, kAbsent}},
                {schema::kSelectLineageStreamPresenceSql, 2, {kAbsent, kAbsent}},
                {schema::kSelectRelationStreamPresenceSql, 2, {kAbsent, kAbsent}},
            }};
            std::size_t             warm_queued = 0;
            bool                    warm_ok     = true;
            std::set<std::uint16_t> warmed_select_ids;
            for (const auto& warm : kWarmSelects) {
                const auto desc = state->prepared_resolver(warm.sql);
                if (!desc || !state->is_prepared(desc->id) || !warmed_select_ids.insert(desc->id).second) continue;
                if (PQsendQueryPrepared(connection, desc->wire_name, warm.n_params,
                                        warm.n_params > 0 ? warm.params.data() : nullptr, nullptr, nullptr, 1) != 1) {
                    warm_ok = false;
                    break;
                }
                ++warm_queued;
            }
            if (warm_ok) {
                struct WarmExplain {
                    std::string_view sql;
                    int              n_params;
                };
                static constexpr std::array<WarmExplain, 56> kWarmWrites{{
                    {schema::kLockOwnerSharedTransactionSql, 1},
                    {schema::kSelectCurrentXactIdSql, 0},
                    {schema::kLockLineageRefShareSql, 2},
                    {schema::kLockLineageRefUpdateSql, 2},
                    {schema::kLockRunRefShareSql, 2},
                    {schema::kLockRunRefUpdateSql, 2},
                    {schema::kLockRelationRefShareSql, 2},
                    {schema::kLockRelationRefUpdateSql, 2},
                    {schema::kLockLineageRefsBatchShareSql, 2},
                    {schema::kLockLineageRefsBatchUpdateSql, 2},
                    {schema::kLockRunRefsBatchShareSql, 2},
                    {schema::kLockRunRefsBatchUpdateSql, 2},
                    {schema::kLockRelationRefsBatchShareSql, 2},
                    {schema::kLockRelationRefsBatchUpdateSql, 2},
                    {schema::kInsertOwnerWithGcStateSql, 1},
                    {schema::kInsertRunByScopeSql, 2},
                    {schema::kInsertRunsByScopeBatchSql, 2},
                    {schema::kInsertLineageByScopeSql, 2},
                    {schema::kInsertLineagesByScopeBatchSql, 2},
                    {schema::kInsertRunSegmentSql, 6},
                    {schema::kInsertRunSegmentsBatchSql, 6},
                    {schema::kInsertLineageSegmentSql, 7},
                    {schema::kInsertLineageSegmentsBatchSql, 7},
                    {schema::kInsertRelationSegmentSql, 7},
                    {schema::kInsertRelationSegmentsBatchSql, 7},
                    {schema::kInsertSegmentEdgeSql, 14},
                    {schema::kInsertSegmentEdgesBatchSql, 14},
                    {schema::kInsertGenerationIndexSql, 6},
                    {schema::kInsertGenerationIndexBatchSql, 6},
                    {schema::kInsertChildIndexSql, 4},
                    {schema::kInsertChildIndexBatchSql, 4},
                    {schema::kInsertEffectIdIndexSql, 4},
                    {schema::kInsertCapsuleIndexSql, 4},
                    {schema::kInsertSynthesisHeadIndexSql, 4},
                    {schema::kInsertRunRefGuardedSql, 9},
                    {schema::kInsertRunRefsGuardedBatchSql, 9},
                    {schema::kUpdateRunRefCasGuardedSql, 12},
                    {schema::kUpdateRunRefsCasGuardedBatchSql, 12},
                    {schema::kInsertLineageRefGuardedSql, 5},
                    {schema::kInsertLineageRefsGuardedBatchSql, 5},
                    {schema::kUpdateLineageRefCasGuardedSql, 7},
                    {schema::kUpdateLineageRefsCasGuardedBatchSql, 7},
                    {schema::kInsertRelationRefGuardedSql, 5},
                    {schema::kUpdateRelationRefCasGuardedSql, 7},
                    {schema::kSetRunLineageGuardedSql, 2},
                    {schema::kSetRunLineagesGuardedBatchSql, 2},
                    {schema::kExpectRunRefGuardedSql, 5},
                    {schema::kExpectRunRefAbsentGuardedSql, 2},
                    {schema::kExpectRunRefsAbsentGuardedBatchSql, 2},
                    {schema::kExpectLineageRefGuardedSql, 4},
                    {schema::kExpectLineageRefAbsentGuardedSql, 2},
                    {schema::kExpectLineageRefsAbsentGuardedBatchSql, 2},
                    {schema::kExpectRelationRefGuardedSql, 4},
                    {schema::kExpectRelationRefAbsentGuardedSql, 2},
                    {schema::kExpectRelationRefsAbsentGuardedBatchSql, 2},
                    {schema::kRaiseStoreHeaderWriteFormatSql, 1},
                }};
                std::set<std::uint16_t> warmed_write_ids;
                for (const auto& w : kWarmWrites) {
                    const auto desc = state->prepared_resolver(w.sql);
                    if (!desc || !state->is_prepared(desc->id) || !warmed_write_ids.insert(desc->id).second) continue;
                    std::string explain_sql = "EXPLAIN (COSTS OFF) EXECUTE ";
                    explain_sql += desc->wire_name;
                    if (w.n_params > 0) {
                        explain_sql.push_back('(');
                        for (int p = 0; p < w.n_params; ++p) {
                            if (p > 0) explain_sql.push_back(',');
                            explain_sql += "NULL";
                        }
                        explain_sql.push_back(')');
                    }
                    if (PQsendQueryParams(connection, explain_sql.c_str(), 0, nullptr, nullptr, nullptr, nullptr, 0) !=
                        1) {
                        warm_ok = false;
                        break;
                    }
                    ++warm_queued;
                }
            }
            if (warm_queued > 0) {
                synced = warm_ok && (PQpipelineSync(connection) == 1) && flush_pipeline() &&
                         drain_pipeline(warm_queued, [](std::size_t, PGresult*) {});
            }
        }
        const bool exit_ok = (PQexitPipelineMode(connection) == 1);
        if (!exit_ok) {
            while (PGresult* extra = PQgetResult(connection)) PQclear(extra);
        }
        if ((!synced || (!exit_ok && PQexitPipelineMode(connection) != 1)) ||
            PQsetnonblocking(connection, 0) != 0 ||
            PQstatus(connection) != CONNECTION_OK ||
            PQpipelineStatus(connection) != PQ_PIPELINE_OFF ||
            PQisnonblocking(connection) != 0) {
            detail::reset_pg_connection(connection);
        }
    } catch (...) {
        if (connection && PQstatus(connection) == CONNECTION_OK &&
            PQpipelineStatus(connection) != PQ_PIPELINE_OFF) {
            detail::reset_pg_connection(connection);
        }
    }
#else
    (void)connection;
#endif
}

OlderFormatOpenInspection inspect_open_schema_for_older_format(PGconn*                         connection,
                                                               const record_v3::Configuration& configuration,
                                                               bool                            use_pipeline) {
    require_idle_connection(connection, "metadata check");
    if (!record_v3::is_allowed_write_format(configuration.write_format)) {
        throw PostgresV3Error(PostgresV3ErrorReason::InvalidWriteFormat,
                              "Unsupported PostgreSQL v3 write_format: " +
                                  std::to_string(configuration.write_format));
    }
    enable_v3_prepared_statements(connection);

    const auto pres = exec_params(connection, schema::kSelectOpenTablePresenceSql,
                                  {std::string(schema::kStoreHeaderTableName),
                                   std::string(schema::kCodecProfileTableName)});
    const auto [had_header, had_profiles, legacy_v2_complete, v3_tables_readable, v2_v3_stream_guard_complete] =
        parse_open_presence(pres.get());
    if (!had_header && !had_profiles) {
        return OlderFormatOpenInspection{std::nullopt, legacy_v2_complete, v2_v3_stream_guard_complete};
    }
    if (had_header != had_profiles) {
        throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader,
                              "PostgreSQL v3 store has inconsistent store_header and codec_profile presence");
    }
    if (!v3_tables_readable) throw_missing_v3_read_privilege();

    const memory_v3::MemoryV3Codec base_codec(configuration, memory_v3::KeptScopeOptions{0});
    TxGuard                        tx_guard(connection);
    std::int64_t                   stored_write_format = 0;
    record_v3::CodecProfileTable   restored;

#ifdef LIBPQ_HAS_PIPELINING
    if (use_pipeline && detail::pipeline_mode_supported()) {
        std::vector<detail::PipelineResult> results;
        {
            detail::PgPipeline pipeline(connection);
            pipeline.send(std::string(schema::kBeginRepeatableReadOnlySql), {});
            pipeline.send(std::string(schema::kSelectStoreHeaderSql), {});
            pipeline.send(std::string(schema::kSelectCodecProfilesSql), {});
            pipeline.send(std::string(schema::kCommitSql), {});
            results = pipeline.finish();
        }
        if (results.size() != 4u) {
            throw std::runtime_error("PostgreSQL v3 metadata check returned unexpected pipeline result count");
        }
        check_pg_raw_result(connection, results[0].get(), "PostgreSQL v3 metadata transaction begin");
        check_v3_metadata_result(connection, results[1].get(), "PostgreSQL v3 store_header query");
        check_v3_metadata_result(connection, results[2].get(), "PostgreSQL v3 codec_profile query");
        check_commit_result(connection, results[3].get());
        tx_guard.mark_committed();
        stored_write_format = parse_and_verify_store_header(results[1].get());
        restored            = parse_and_verify_codec_profiles(results[2].get(), base_codec.rules());
        const auto write_profile_id = find_profile_id(restored, base_codec.write_profile());
        return OlderFormatOpenInspection{
            BootstrapV3Result{stored_write_format, std::move(restored), write_profile_id},
            legacy_v2_complete, v2_v3_stream_guard_complete};
    }
#else
    (void)use_pipeline;
#endif

    (void)exec_sql(connection, schema::kBeginRepeatableReadOnlySql);
    const auto hdr      = exec_v3_metadata_sql(connection, schema::kSelectStoreHeaderSql);
    const auto prof     = exec_v3_metadata_sql(connection, schema::kSelectCodecProfilesSql);
    stored_write_format = parse_and_verify_store_header(hdr.get());
    restored            = parse_and_verify_codec_profiles(prof.get(), base_codec.rules());
    tx_guard.commit();
    const auto write_profile_id = find_profile_id(restored, base_codec.write_profile());
    return OlderFormatOpenInspection{
        BootstrapV3Result{stored_write_format, std::move(restored), write_profile_id},
        legacy_v2_complete, v2_v3_stream_guard_complete};
}

std::optional<BootstrapV3Result> inspect_v3_schema_if_present(PGconn*                         connection,
                                                              const record_v3::Configuration& configuration,
                                                              bool                            use_pipeline) {
    return inspect_open_schema_for_older_format(connection, configuration, use_pipeline).v3_bootstrap;
}

BootstrapV3Result ensure_v3_schema(PGconn*                         connection,
                                   const record_v3::Configuration& configuration,
                                   bool                            register_write_profile,
                                   bool                            use_pipeline) {
    require_idle_connection(connection, "bootstrap");
    if (!record_v3::is_allowed_write_format(configuration.write_format)) {
        throw PostgresV3Error(PostgresV3ErrorReason::InvalidWriteFormat,
                              "Unsupported PostgreSQL v3 write_format: " +
                                  std::to_string(configuration.write_format));
    }
    // Discard any cached server plans before DDL or schema checks in case tables were dropped outside the store.
    detail::deallocate_pg_prepared_statements(connection);
    enable_v3_prepared_statements(connection);

    const memory_v3::MemoryV3Codec base_codec(configuration, memory_v3::KeptScopeOptions{0});
    TxGuard                        tx_guard(connection);
    bool                           had_header          = false;
    std::int64_t                   stored_write_format = 0;
    record_v3::CodecProfileTable   restored;

#ifdef LIBPQ_HAS_PIPELINING
    if (use_pipeline && detail::pipeline_mode_supported()) {
        std::vector<detail::PipelineResult> batch1;
        {
            detail::PgPipeline pipeline(connection);
            pipeline.send(std::string(schema::kBeginReadCommittedSql), {});
            const std::string lock_ns(schema::kTablePrefix);
            const std::string lock_key(schema::kSchemaLockKey);
            pipeline.send(schema::kAcquireSchemaLockSql,
                          std::array<detail::PgParam, 2>{detail::PgParam::text(lock_ns), detail::PgParam::text(lock_key)});
            const std::string hdr_name(schema::kStoreHeaderTableName);
            const std::string prof_name(schema::kCodecProfileTableName);
            pipeline.send(schema::kSelectV3HeaderAndProfilePresenceSql,
                          std::array<detail::PgParam, 2>{detail::PgParam::text(hdr_name), detail::PgParam::text(prof_name)});
            pipeline.send(std::string(schema::kCreateCasGuardTableSql), {});
            for (const auto ddl : schema::kCreateTableStatements) {
                pipeline.send(std::string(ddl), {});
            }
            for (const auto ddl : schema::kCreateIndexStatements) {
                pipeline.send(std::string(ddl), {});
            }
            pipeline.send(std::string(schema::kInstallV2V3StreamGuardSql), {});
            pipeline.send(std::string(schema::kSelectStoreHeaderSql), {});
            pipeline.send(std::string(schema::kSelectCodecProfilesSql), {});
            batch1 = pipeline.finish();
        }
        const std::size_t expected_batch1 =
            7u + schema::kCreateTableStatements.size() + schema::kCreateIndexStatements.size();
        if (batch1.size() != expected_batch1) {
            throw std::runtime_error("PostgreSQL v3 bootstrap returned unexpected pipeline result count");
        }
        for (std::size_t i = 0; i < batch1.size(); ++i) {
            check_pg_raw_result(connection, batch1[i].get(), "PostgreSQL v3 bootstrap command");
        }
        const auto [hdr_present, prof_present] = parse_presence_pair(batch1[2].get());
        if (hdr_present != prof_present) {
            throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader,
                                  "PostgreSQL v3 store has inconsistent store_header and codec_profile presence");
        }
        had_header = hdr_present;
        PGresult* hdr_res  = batch1[batch1.size() - 2].get();
        PGresult* prof_res = batch1[batch1.size() - 1].get();
        if (had_header) {
            stored_write_format = parse_and_verify_store_header(hdr_res);
        } else {
            if (PQntuples(hdr_res) != 0) {
                throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader,
                                      "PostgreSQL v3 store_header is present despite absent table check");
            }
            stored_write_format = static_cast<std::int64_t>(configuration.write_format);
        }
        restored = parse_and_verify_codec_profiles(prof_res, base_codec.rules());
    } else
#endif
    {
#ifndef LIBPQ_HAS_PIPELINING
        (void)use_pipeline;
#endif
        (void)exec_sql(connection, schema::kBeginReadCommittedSql);
        (void)exec_params(connection, schema::kAcquireSchemaLockSql,
                          {std::string(schema::kTablePrefix), std::string(schema::kSchemaLockKey)});
        const auto pres = exec_params(connection, schema::kSelectV3HeaderAndProfilePresenceSql,
                                      {std::string(schema::kStoreHeaderTableName),
                                       std::string(schema::kCodecProfileTableName)});
        const auto [hdr_present, prof_present] = parse_presence_pair(pres.get());
        if (hdr_present != prof_present) {
            throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader,
                                  "PostgreSQL v3 store has inconsistent store_header and codec_profile presence");
        }
        had_header = hdr_present;
        (void)exec_sql(connection, schema::kCreateCasGuardTableSql);
        for (const auto ddl : schema::kCreateTableStatements) {
            (void)exec_sql(connection, ddl);
        }
        for (const auto ddl : schema::kCreateIndexStatements) {
            (void)exec_sql(connection, ddl);
        }
        (void)exec_sql(connection, schema::kInstallV2V3StreamGuardSql);
        const auto hdr_res  = exec_sql(connection, schema::kSelectStoreHeaderSql);
        const auto prof_res = exec_sql(connection, schema::kSelectCodecProfilesSql);
        if (had_header) {
            stored_write_format = parse_and_verify_store_header(hdr_res.get());
        } else {
            if (PQntuples(hdr_res.get()) != 0) {
                throw PostgresV3Error(PostgresV3ErrorReason::CorruptStoreHeader,
                                      "PostgreSQL v3 store_header is present despite absent table check");
            }
            stored_write_format = static_cast<std::int64_t>(configuration.write_format);
        }
        restored = parse_and_verify_codec_profiles(prof_res.get(), base_codec.rules());
    }

    const record_v3::CodecProfile& wp               = base_codec.write_profile();
    std::optional<std::uint64_t>   write_profile_id = find_profile_id(restored, wp);
    std::optional<std::uint64_t>   inserted_profile_id;
    if (!write_profile_id && register_write_profile) {
        try {
            inserted_profile_id = restored.intern(wp, base_codec.rules());
        } catch (const record_v3::RecordV3Error& err) {
            throw PostgresV3Error(PostgresV3ErrorReason::CodecProfileMismatch,
                                  std::string("PostgreSQL v3 write profile registration failed: ") + err.what());
        }
        write_profile_id = inserted_profile_id;
    }

    struct WriteStmt {
        std::string_view                        sql;
        std::vector<std::optional<std::string>> params;
    };
    std::vector<WriteStmt> writes;
    if (!had_header) {
        writes.push_back({schema::kInsertStoreHeaderIfAbsentSql,
                          {std::to_string(schema::kFormatVersion),
                           std::to_string(configuration.write_format),
                           std::to_string(schema::kMetadataVersion)}});
    }
    if (inserted_profile_id) {
        auto opt_u64_param = [](const std::optional<std::uint64_t>& v,
                                std::string_view field) -> std::optional<std::string> {
            if (!v) return std::nullopt;
            return format_u64(*v, field);
        };
        std::optional<std::string> level_param;
        if (wp.level) level_param = std::to_string(*wp.level);
        writes.push_back({schema::kInsertCodecProfileSql,
                          {format_u64(*inserted_profile_id, "profile_id"),
                           format_u64(wp.container_version, "container_version"),
                           format_u64(wp.field_table_version, "field_table_version"),
                           format_u64(wp.codec_id, "codec_id"),
                           opt_u64_param(wp.dictionary_id, "dictionary_id"),
                           opt_u64_param(wp.window_log, "window_log"),
                           std::move(level_param),
                           opt_u64_param(wp.restart_frame_k, "restart_frame_k")}});
    }

#ifdef LIBPQ_HAS_PIPELINING
    if (!writes.empty() && use_pipeline && detail::pipeline_mode_supported()) {
        std::vector<detail::PipelineResult> batch2;
        {
            detail::PgPipeline pipeline(connection);
            for (const auto& w : writes) {
                const auto wire_params = detail::text_params(w.params);
                pipeline.send(w.sql, wire_params);
            }
            pipeline.send(std::string(schema::kCommitSql), {});
            batch2 = pipeline.finish();
        }
        if (batch2.size() != writes.size() + 1u) {
            throw std::runtime_error("PostgreSQL v3 bootstrap commit returned unexpected pipeline result count");
        }
        for (std::size_t i = 0; i < writes.size(); ++i) {
            check_pg_raw_result(connection, batch2[i].get(), "PostgreSQL v3 bootstrap insert");
        }
        check_commit_result(connection, batch2.back().get());
        tx_guard.mark_committed();
        return BootstrapV3Result{stored_write_format, std::move(restored), write_profile_id};
    }
#endif

    for (const auto& w : writes) {
        (void)exec_params(connection, w.sql, w.params);
    }
    tx_guard.commit();
    return BootstrapV3Result{stored_write_format, std::move(restored), write_profile_id};
}

void drop_v3_tables(PGconn* connection) {
    if (!connection) {
        throw std::invalid_argument("PostgreSQL v3 table drop requires a non-null connection");
    }
    if (PQstatus(connection) != CONNECTION_OK) {
        const char* detail = PQerrorMessage(connection);
        throw std::runtime_error(std::string("PostgreSQL v3 table drop connection is not ready: ") +
                                 (detail ? detail : ""));
    }
    detail::deallocate_pg_prepared_statements(connection);
#ifdef LIBPQ_HAS_PIPELINING
    if (detail::pipeline_mode_supported() && PQtransactionStatus(connection) == PQTRANS_IDLE &&
        PQpipelineStatus(connection) == PQ_PIPELINE_OFF) {
        std::vector<detail::PipelineResult> results;
        {
            detail::PgPipeline pipeline(connection);
            for (const auto drop_sql : schema::kDropTableStatements) {
                pipeline.send(std::string(drop_sql), {});
            }
            pipeline.send(std::string(schema::kDropV2V3StreamGuardFunctionSql), {});
            results = pipeline.finish();
        }
        for (const auto& res : results) {
            check_pg_raw_result(connection, res.get(), "PostgreSQL v3 table drop");
        }
        detail::deallocate_pg_prepared_statements(connection);
        return;
    }
#endif
    for (const auto drop_sql : schema::kDropTableStatements) {
        (void)exec_sql(connection, drop_sql);
    }
    (void)exec_sql(connection, schema::kDropV2V3StreamGuardFunctionSql);
    detail::deallocate_pg_prepared_statements(connection);
}

PostgresSegmentSource::PostgresSegmentSource(PGconn* connection, std::int64_t owner_ordinal, bool use_pipeline)
    : connection_(connection), owner_ordinal_(owner_ordinal), use_pipeline_(use_pipeline) {
    if (!connection_) {
        throw std::invalid_argument("PostgresSegmentSource requires a non-null PostgreSQL connection");
    }
    enable_v3_prepared_statements(connection_);
}

namespace {

enum FetchCol : int {
    Ord = 0,
    Kind,
    Subject,
    Sequence,
    Header,
    Body,
    Peers,
    Count,
};

const record_v3::StreamKindEntry& validate_segment_stream_kind(record_v3::StreamKind kind) {
    if (kind == record_v3::StreamKind::CoreThread) {
        throw std::invalid_argument("PostgreSQL v3 layout does not hold CoreThread segments");
    }
    const auto* entry = record_v3::find_stream_kind(kind);
    if (!entry || entry->code > static_cast<std::uint32_t>(std::numeric_limits<std::int16_t>::max())) {
        throw std::invalid_argument("Unknown record_v3::StreamKind in PostgresSegmentSource");
    }
    const bool declared = std::any_of(
        schema::kStreamSegmentTables.begin(), schema::kStreamSegmentTables.end(),
        [code = entry->code](const schema::StreamSegmentTable& tbl) { return tbl.kind_code == code; });
    if (!declared) {
        throw std::invalid_argument("Unsupported record_v3::StreamKind in PostgresSegmentSource");
    }
    return *entry;
}

std::int16_t read_binary_i16(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0 || PQgetlength(res, row, col) != 2) {
        throw std::runtime_error("PostgreSQL fetch segments returned unexpected int2 column for " +
                                 std::string(field));
    }
    const auto* raw = reinterpret_cast<const unsigned char*>(PQgetvalue(res, row, col));
    const auto  val = static_cast<std::uint16_t>((static_cast<std::uint16_t>(raw[0]) << 8U) |
                                                static_cast<std::uint16_t>(raw[1]));
    return static_cast<std::int16_t>(val);
}

std::int64_t read_binary_i64(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0 || PQgetlength(res, row, col) != 8) {
        throw std::runtime_error("PostgreSQL fetch segments returned unexpected int8 column for " +
                                 std::string(field));
    }
    const auto*   raw = reinterpret_cast<const unsigned char*>(PQgetvalue(res, row, col));
    std::uint64_t val = 0;
    for (int i = 0; i < 8; ++i) {
        val = (val << 8U) | static_cast<std::uint64_t>(raw[i]);
    }
    return static_cast<std::int64_t>(val);
}

std::string read_binary_bytea(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0) {
        throw std::runtime_error("PostgreSQL fetch segments returned unexpected NULL bytea for " +
                                 std::string(field));
    }
    const int   len = PQgetlength(res, row, col);
    const char* ptr = PQgetvalue(res, row, col);
    if (len < 0 || (!ptr && len > 0)) {
        throw std::runtime_error("PostgreSQL fetch segments returned invalid bytea for " + std::string(field));
    }
    return std::string(ptr ? ptr : "", static_cast<std::size_t>(len));
}

}  // namespace

const record_v3::StreamKindEntry& require_segment_stream_kind(record_v3::StreamKind kind) {
    return validate_segment_stream_kind(kind);
}

SegmentFetchArrays segment_fetch_arrays(std::span<const record_v3::SegmentKey> keys) {
    SegmentFetchArrays arrays;
    arrays.kinds.reserve(keys.size() * 4U + 2U);
    arrays.subjects.reserve(keys.size() * 8U + 2U);
    arrays.sequences.reserve(keys.size() * 8U + 2U);
    arrays.kinds.push_back('{');
    arrays.subjects.push_back('{');
    arrays.sequences.push_back('{');
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (i != 0) {
            arrays.kinds.push_back(',');
            arrays.subjects.push_back(',');
            arrays.sequences.push_back(',');
        }
        const auto& key = keys[i];
        arrays.kinds.append(std::to_string(validate_segment_stream_kind(key.kind).code));
        if (key.subject > kMaxStoredInteger || key.sequence > kMaxStoredInteger) {
            arrays.subjects.append("-1");
            arrays.sequences.append("-1");
        } else {
            arrays.subjects.append(std::to_string(static_cast<std::int64_t>(key.subject)));
            arrays.sequences.append(std::to_string(static_cast<std::int64_t>(key.sequence)));
        }
    }
    arrays.kinds.push_back('}');
    arrays.subjects.push_back('}');
    arrays.sequences.push_back('}');
    return arrays;
}

std::vector<std::optional<record_v3::StoredSegment>> parse_fetched_segments(PGconn* connection, PGresult* res,
                                                                           std::size_t count) {
    if (!res) {
        const char* detail = connection ? PQerrorMessage(connection) : nullptr;
        throw std::runtime_error(std::string("PostgreSQL fetch segments query failed: ") +
                                 (detail && *detail ? detail : "null result"));
    }
    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        const char* detail = PQresultErrorMessage(res);
        throw std::runtime_error(std::string("PostgreSQL fetch segments query failed: ") +
                                 (detail && *detail ? detail : "unexpected result status"));
    }
    if (PQnfields(res) != FetchCol::Count) {
        throw std::runtime_error("PostgreSQL fetch segments returned unexpected column count");
    }
    for (int col = 0; col < FetchCol::Count; ++col) {
        if (PQfformat(res, col) != static_cast<int>(detail::PgWireFormat::Binary)) {
            throw std::runtime_error("PostgreSQL fetch segments returned non-binary column format");
        }
    }
    const int row_count = PQntuples(res);
    if (row_count < 0 || static_cast<std::size_t>(row_count) != count) {
        throw std::runtime_error("PostgreSQL fetch segments returned unexpected row count");
    }

    std::vector<std::optional<record_v3::StoredSegment>> result(count);
    std::vector<bool>                                    seen(count, false);
    for (int row = 0; row < row_count; ++row) {
        const std::int64_t ord_i64 = read_binary_i64(res, row, FetchCol::Ord, "ord");
        if (ord_i64 < 0 || static_cast<std::uint64_t>(ord_i64) >= count) {
            throw std::runtime_error("PostgreSQL fetch segments returned out-of-range ordinal");
        }
        const auto ord = static_cast<std::size_t>(ord_i64);
        if (seen[ord]) {
            throw std::runtime_error("PostgreSQL fetch segments returned duplicate ordinal");
        }
        seen[ord] = true;

        if (PQgetisnull(res, row, FetchCol::Kind) != 0) {
            result[ord] = std::nullopt;
            continue;
        }

        const std::int16_t kind_code = read_binary_i16(res, row, FetchCol::Kind, "kind");
        const std::int64_t subject   = read_binary_i64(res, row, FetchCol::Subject, "subject");
        const std::int64_t sequence  = read_binary_i64(res, row, FetchCol::Sequence, "sequence");
        if (kind_code < 0 || subject < 0 || sequence <= 0) {
            throw std::runtime_error("PostgreSQL fetch segments returned corrupt key columns");
        }
        const auto* kind_entry = record_v3::find_stream_kind_code(static_cast<std::uint32_t>(kind_code));
        if (!kind_entry || kind_entry->code != static_cast<std::uint32_t>(kind_code) ||
            kind_entry->kind == record_v3::StreamKind::CoreThread) {
            throw std::runtime_error("PostgreSQL fetch segments returned unknown stream kind code");
        }

        record_v3::StoredSegment stored;
        stored.key            = record_v3::SegmentKey{kind_entry->kind, static_cast<std::uint64_t>(subject),
                                                      static_cast<std::uint64_t>(sequence)};
        stored.segment.header = read_binary_bytea(res, row, FetchCol::Header, "header");
        stored.segment.body   = read_binary_bytea(res, row, FetchCol::Body, "body");
        if (PQgetisnull(res, row, FetchCol::Peers) == 0) {
            stored.peers = read_binary_bytea(res, row, FetchCol::Peers, "peers");
        }
        result[ord] = std::move(stored);
    }
    return result;
}

std::vector<std::optional<record_v3::StoredSegment>> PostgresSegmentSource::fetch(
    std::span<const record_v3::SegmentKey> keys) {
    for (const auto& key : keys) {
        (void)validate_segment_stream_kind(key.kind);
    }
    if (keys.empty()) {
        return {};
    }

    const std::size_t chunk_cap   = std::max<std::size_t>(1u, schema::kFetchBatchKeys);
    const std::size_t chunk_count = (keys.size() + chunk_cap - 1u) / chunk_cap;
    const std::string owner_str   = std::to_string(owner_ordinal_);

    struct ChunkQuery {
        std::size_t offset = 0;
        std::size_t count  = 0;
        std::string kinds_arr;
        std::string subjects_arr;
        std::string seqs_arr;
    };

    const auto build_chunk = [&](std::size_t offset, std::size_t count) {
        SegmentFetchArrays arrays = segment_fetch_arrays(keys.subspan(offset, count));
        return ChunkQuery{offset, count, std::move(arrays.kinds), std::move(arrays.subjects),
                          std::move(arrays.sequences)};
    };

    std::vector<std::optional<record_v3::StoredSegment>> result(keys.size());
    const auto consume_chunk_result = [&](std::size_t offset, std::size_t count, const detail::PipelineResult& res) {
        auto rows = parse_fetched_segments(connection_, res.get(), count);
        for (std::size_t i = 0; i < count; ++i) result[offset + i] = std::move(rows[i]);
    };

#ifdef LIBPQ_HAS_PIPELINING
    if (use_pipeline_ && detail::pipeline_mode_supported()) {
        std::vector<ChunkQuery>             chunks;
        std::vector<detail::PipelineResult> results;
        chunks.reserve(chunk_count);
        {
            detail::PgPipeline pipeline(connection_);
            for (std::size_t c = 0; c < chunk_count; ++c) {
                const std::size_t offset = c * chunk_cap;
                const std::size_t count  = std::min(chunk_cap, keys.size() - offset);
                chunks.push_back(build_chunk(offset, count));
                const ChunkQuery&                    ch = chunks.back();
                const std::array<detail::PgParam, 4> params{
                    detail::PgParam::text(owner_str),
                    detail::PgParam::text(ch.kinds_arr),
                    detail::PgParam::text(ch.subjects_arr),
                    detail::PgParam::text(ch.seqs_arr),
                };
                pipeline.send(schema::kFetchSegmentsSql, params, detail::PgWireFormat::Binary);
                ++statements_sent_;
            }
            results = pipeline.finish();
            pipeline_syncs_sent_ += static_cast<std::uint64_t>(pipeline.syncs_sent());
        }
        if (results.size() != chunks.size()) {
            throw std::runtime_error("PostgreSQL fetch segments pipeline returned unexpected result count");
        }
        for (std::size_t c = 0; c < chunks.size(); ++c) {
            consume_chunk_result(chunks[c].offset, chunks[c].count, results[c]);
        }
        return result;
    }
#endif

    for (std::size_t c = 0; c < chunk_count; ++c) {
        const std::size_t                    offset = c * chunk_cap;
        const std::size_t                    count  = std::min(chunk_cap, keys.size() - offset);
        const ChunkQuery                     ch     = build_chunk(offset, count);
        const std::array<detail::PgParam, 4> params{
            detail::PgParam::text(owner_str),
            detail::PgParam::text(ch.kinds_arr),
            detail::PgParam::text(ch.subjects_arr),
            detail::PgParam::text(ch.seqs_arr),
        };
        ++statements_sent_;
        const auto res = detail::exec_params_formatted(connection_, schema::kFetchSegmentsSql, params,
                                                       detail::PgWireFormat::Binary);
        consume_chunk_result(ch.offset, ch.count, res);
    }

    return result;
}

namespace {

detail::PipelineResult run_layout_query(PGconn* connection, std::string_view sql,
                                        std::span<const detail::PgParam> params,
                                        detail::PgWireFormat result_format = detail::PgWireFormat::Text) {
    auto res = detail::exec_params_formatted(connection, sql, params, result_format);
    if (!res) {
        const char* detail = PQerrorMessage(connection);
        throw std::runtime_error(std::string("PostgreSQL layout query failed: ") +
                                 (detail && *detail ? detail : "null result"));
    }
    if (PQresultStatus(res.get()) != PGRES_TUPLES_OK) {
        const char* detail = PQresultErrorMessage(res.get());
        throw std::runtime_error(std::string("PostgreSQL layout query failed: ") +
                                 (detail && *detail ? detail : "unexpected status"));
    }
    return res;
}

std::string_view layout_cell_sv(PGresult* res, int row, int col) {
    return std::string_view(PQgetvalue(res, row, col), static_cast<std::size_t>(PQgetlength(res, row, col)));
}

std::uint64_t read_text_u64(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0) {
        throw std::runtime_error("PostgreSQL layout query returned unexpected NULL for " + std::string(field));
    }
    const std::int64_t val =
        parse_i64_strict(layout_cell_sv(res, row, col), PostgresV3ErrorReason::CorruptStoreHeader, field);
    if (val < 0) {
        throw std::runtime_error("PostgreSQL layout query returned negative unsigned column for " +
                                 std::string(field));
    }
    return static_cast<std::uint64_t>(val);
}

std::optional<std::uint64_t> read_text_opt_u64(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0) return std::nullopt;
    return read_text_u64(res, row, col, field);
}

std::string read_text_required(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0) {
        throw std::runtime_error("PostgreSQL layout query returned unexpected NULL for " + std::string(field));
    }
    return std::string(layout_cell_sv(res, row, col));
}

std::optional<std::string> read_text_opt(PGresult* res, int row, int col) {
    if (PQgetisnull(res, row, col) != 0) return std::nullopt;
    return std::string(layout_cell_sv(res, row, col));
}

std::optional<std::uint64_t> read_binary_opt_u64(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0) return std::nullopt;
    if (PQfformat(res, col) != static_cast<int>(detail::PgWireFormat::Binary)) {
        throw std::runtime_error("PostgreSQL layout query expected binary format for " + std::string(field));
    }
    const std::int64_t val = read_binary_i64(res, row, col, field);
    if (val < 0) {
        throw std::runtime_error("PostgreSQL layout query returned negative binary unsigned column for " +
                                 std::string(field));
    }
    return static_cast<std::uint64_t>(val);
}

memory_v3::RunRef read_run_ref_cols(PGresult* res, int base) {
    memory_v3::RunRef ref;
    ref.sequence                = read_text_u64(res, 0, base + 0, "run_ref.sequence");
    ref.fence                   = read_text_u64(res, 0, base + 1, "run_ref.fence");
    ref.head_id                 = read_text_required(res, 0, base + 2, "run_ref.head_id");
    ref.lease_id                = read_text_opt(res, 0, base + 3);
    ref.lease_segment_sequence  = read_text_opt_u64(res, 0, base + 4, "run_ref.lease_segment_sequence");
    ref.latest_command_sequence = read_text_opt_u64(res, 0, base + 5, "run_ref.latest_command_sequence");
    ref.from_v2                 = read_text_u64(res, 0, base + 6, "run_ref.from_v2") != 0;
    return ref;
}

template <class Ref>
Ref read_simple_ref_cols(PGresult* res, int base, std::string_view table_name) {
    Ref ref;
    ref.sequence = read_text_u64(res, 0, base + 0, std::string(table_name) + ".sequence");
    ref.head_id  = read_text_required(res, 0, base + 1, std::string(table_name) + ".head_id");
    ref.from_v2  = read_text_u64(res, 0, base + 2, std::string(table_name) + ".from_v2") != 0;
    return ref;
}

bool contains_zero_byte(std::string_view text) noexcept {
    return text.find('\0') != std::string_view::npos;
}

std::optional<std::uint64_t> query_opt_u64(PGconn* connection, std::string_view sql, std::uint64_t param1,
                                           std::string_view field) {
    const auto p1 = try_format_positive_i64(param1);
    if (!p1) return std::nullopt;
    const std::array<detail::PgParam, 1> params{detail::PgParam::text(*p1)};
    const auto                           res = run_layout_query(connection, sql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return read_text_opt_u64(res.get(), 0, 0, field);
}

std::optional<std::uint64_t> query_opt_u64(PGconn* connection, std::string_view sql, std::uint64_t param1,
                                           std::string_view param2, std::string_view field) {
    require_v3_bind_length(param2, field);
    if (contains_zero_byte(param2)) return std::nullopt;
    const auto p1 = try_format_positive_i64(param1);
    if (!p1) return std::nullopt;
    const std::string                    p2(param2);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(*p1), detail::PgParam::text(p2)};
    const auto                           res = run_layout_query(connection, sql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return read_text_opt_u64(res.get(), 0, 0, field);
}

std::optional<std::string> query_opt_text(PGconn* connection, std::string_view sql, std::uint64_t param1,
                                          std::string_view /*field*/) {
    const auto p1 = try_format_positive_i64(param1);
    if (!p1) return std::nullopt;
    const std::array<detail::PgParam, 1> params{detail::PgParam::text(*p1)};
    const auto                           res = run_layout_query(connection, sql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return read_text_opt(res.get(), 0, 0);
}

std::pair<bool, bool> probe_shared_blob_tables(PGconn*                                connection,
                                               std::optional<std::pair<bool, bool>>&  cache) {
    if (PQtransactionStatus(connection) == PQTRANS_IDLE) {
        cache.reset();
    }
    if (cache) {
        return *cache;
    }
    const std::string                    sb_name(schema::kSharedBlobTableName);
    const std::string                    sbe_name(schema::kSegmentBlobEdgeTableName);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(sb_name), detail::PgParam::text(sbe_name)};
    const auto res  = run_layout_query(connection, schema::kSelectV3HeaderAndProfilePresenceSql, params);
    const auto pair = parse_presence_pair(res.get());
    if (PQtransactionStatus(connection) == PQTRANS_INTRANS) {
        cache = pair;
    }
    return pair;
}

std::optional<std::uint64_t> query_digest_segment(PGconn* connection, std::string_view sql, std::uint64_t owner,
                                                  std::uint64_t run, std::string_view digest, std::string_view field) {
    if (digest.size() != schema::kDigestBytes) return std::nullopt;
    const auto p1 = try_format_positive_i64(owner);
    const auto p2 = try_format_positive_i64(run);
    if (!p1 || !p2) return std::nullopt;
    const std::string                    digest_bytes(digest);  // the parameter points into an owned copy
    const std::array<detail::PgParam, 3> params{
        detail::PgParam::text(*p1),
        detail::PgParam::text(*p2),
        detail::PgParam::binary(digest_bytes),
    };
    const auto res = run_layout_query(connection, sql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return read_text_u64(res.get(), 0, 0, field);
}

std::string_view first_sequence_sql(record_v3::StreamKind kind) {
    switch (kind) {
        case record_v3::StreamKind::Run:
            return schema::kSelectRunFirstSequenceSql;
        case record_v3::StreamKind::Lineage:
            return schema::kSelectLineageFirstSequenceSql;
        case record_v3::StreamKind::Relation:
            return schema::kSelectRelationFirstSequenceSql;
        case record_v3::StreamKind::CoreThread:
            break;
    }
    (void)validate_segment_stream_kind(kind);
    return {};
}

std::string_view segment_meta_sql(record_v3::StreamKind kind) {
    switch (kind) {
        case record_v3::StreamKind::Run:
            return schema::kSelectRunSegmentMetaSql;
        case record_v3::StreamKind::Lineage:
            return schema::kSelectLineageSegmentMetaSql;
        case record_v3::StreamKind::Relation:
            return schema::kSelectRelationSegmentMetaSql;
        case record_v3::StreamKind::CoreThread:
            break;
    }
    (void)validate_segment_stream_kind(kind);
    return {};
}

std::optional<std::uint64_t> owner_for_subject(const PostgresLayoutSource& source, record_v3::StreamKind kind,
                                               std::uint64_t subject) {
    switch (kind) {
        case record_v3::StreamKind::Run:
        case record_v3::StreamKind::Relation:
            return source.run_owner(subject);
        case record_v3::StreamKind::Lineage:
            return source.lineage_owner(subject);
        case record_v3::StreamKind::CoreThread:
            break;
    }
    (void)validate_segment_stream_kind(kind);
    return std::nullopt;
}

class PostgresReadScope final : public memory_v3::V3ReadScope {
public:
    explicit PostgresReadScope(PGconn* connection, std::optional<std::pair<bool, bool>>& table_cache)
        : tx_guard_(connection), table_cache_(table_cache) {
        table_cache_.reset();
        (void)exec_sql(connection, schema::kBeginRepeatableReadOnlySql);
    }

    ~PostgresReadScope() override { table_cache_.reset(); }

    void finish() override {
        if (!finished_) {
            tx_guard_.commit();
            table_cache_.reset();
            finished_ = true;
        }
    }

private:
    TxGuard                                 tx_guard_;
    std::optional<std::pair<bool, bool>>&   table_cache_;
    bool                                    finished_ = false;
};

template <typename Fn>
auto with_layout_read_scope(const PostgresLayoutSource& source, Fn&& fn) {
    auto read_scope = source.open_read_scope();
    auto result     = fn();
    if (read_scope) {
        read_scope->finish();
    }
    return result;
}

class PostgresCapturedSegmentSource final : public record_v3::SegmentSource {
public:
    PostgresCapturedSegmentSource(PGconn* connection, bool use_pipeline, std::set<memory_v3::StreamId> allowed)
        : connection_(connection), use_pipeline_(use_pipeline), allowed_(std::move(allowed)) {}

    [[nodiscard]] std::uint64_t stream_first_sequence(record_v3::StreamKind kind,
                                                      std::uint64_t           subject) const override {
        (void)validate_segment_stream_kind(kind);
        const memory_v3::StreamId id{kind, subject};
        if (allowed_.count(id) == 0) {
            throw PostgresV3Error(PostgresV3ErrorReason::UncapturedSnapshotStream,
                                  "PostgreSQL v3 snapshot did not capture the requested stream");
        }
        if (const auto it = first_sequences_.find(id); it != first_sequences_.end()) {
            return it->second;
        }
        const auto p2 = try_format_positive_i64(subject);
        if (!p2) return 1;
        const PostgresLayoutSource layout(connection_, use_pipeline_);
        return with_layout_read_scope(layout, [&]() -> std::uint64_t {
            auto owner_it = owner_cache_.find(id);
            if (owner_it == owner_cache_.end()) {
                owner_it = owner_cache_.emplace(id, owner_for_subject(layout, kind, subject)).first;
            }
            if (!owner_it->second) return 1;
            const auto p1 = try_format_positive_i64(*owner_it->second);
            if (!p1) return 1;
            const std::array<detail::PgParam, 2> params{detail::PgParam::text(*p1), detail::PgParam::text(*p2)};
            const auto                           res = run_layout_query(connection_, first_sequence_sql(kind), params);
            if (PQntuples(res.get()) == 0) return 1;
            const auto first = read_text_opt_u64(res.get(), 0, 0, "first_sequence");
            if (!first || *first == 0) return 1;
            first_sequences_.emplace(id, *first);
            return *first;
        });
    }

    std::vector<std::optional<record_v3::StoredSegment>> fetch(
        std::span<const record_v3::SegmentKey> keys) override {
        for (const record_v3::SegmentKey& key : keys) {
            (void)validate_segment_stream_kind(key.kind);
            const memory_v3::StreamId id{key.kind, key.subject};
            if (allowed_.count(id) == 0) {
                throw PostgresV3Error(PostgresV3ErrorReason::UncapturedSnapshotStream,
                                      "PostgreSQL v3 snapshot did not capture the requested stream");
            }
        }
        std::vector<std::optional<record_v3::StoredSegment>> out(keys.size());
        if (keys.empty()) return out;

        const PostgresLayoutSource layout(connection_, use_pipeline_);
        return with_layout_read_scope(layout, [&]() -> std::vector<std::optional<record_v3::StoredSegment>> {
            std::map<std::uint64_t, std::vector<std::size_t>> by_owner;
            for (std::size_t idx = 0; idx < keys.size(); ++idx) {
                const memory_v3::StreamId id{keys[idx].kind, keys[idx].subject};
                auto [it, inserted] = owner_cache_.emplace(id, std::nullopt);
                if (inserted) {
                    it->second = owner_for_subject(layout, keys[idx].kind, keys[idx].subject);
                }
                if (it->second) {
                    by_owner[*it->second].push_back(idx);
                }
            }
            if (by_owner.empty()) return out;

            if (by_owner.size() == 1 && by_owner.begin()->second.size() == keys.size()) {
                const std::uint64_t owner = by_owner.begin()->first;
                if (owner > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                    throw PostgresV3Error(PostgresV3ErrorReason::IntegerOutOfRange,
                                          "PostgreSQL v3 owner_ordinal exceeds signed 64-bit range");
                }
                PostgresSegmentSource seg_source(connection_, static_cast<std::int64_t>(owner), use_pipeline_);
                return seg_source.fetch(keys);
            }

            for (const auto& [owner, indices] : by_owner) {
                if (owner > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                    throw PostgresV3Error(PostgresV3ErrorReason::IntegerOutOfRange,
                                          "PostgreSQL v3 owner_ordinal exceeds signed 64-bit range");
                }
                std::vector<record_v3::SegmentKey> sub_keys;
                sub_keys.reserve(indices.size());
                for (const std::size_t idx : indices) {
                    sub_keys.push_back(keys[idx]);
                }
                PostgresSegmentSource seg_source(connection_, static_cast<std::int64_t>(owner), use_pipeline_);
                auto                  sub_res = seg_source.fetch(sub_keys);
                for (std::size_t i = 0; i < indices.size(); ++i) {
                    out[indices[i]] = std::move(sub_res[i]);
                }
            }
            return out;
        });
    }

private:
    PGconn*                                                  connection_   = nullptr;
    bool                                                     use_pipeline_ = true;
    std::set<memory_v3::StreamId>                            allowed_;
    mutable std::map<memory_v3::StreamId, std::optional<std::uint64_t>> owner_cache_;
    mutable std::map<memory_v3::StreamId, std::uint64_t>                first_sequences_;
};

// The source of one stream's replay. A replay asks for one segment after another; a segment that is not held yet is
// fetched together with the ones after it, up to the chunk, in one statement, and the chunk replaces the one before (the
// source holds at most one chunk). A segment past the stream's head is answered absent, as the plain source answers it.
class PostgresReplaySource final : public record_v3::SegmentSource {
public:
    PostgresReplaySource(PGconn* connection, bool use_pipeline, memory_v3::StreamId stream, std::size_t chunk,
                         std::atomic<std::uint64_t>& fetches)
        : inner_(connection, use_pipeline, std::set<memory_v3::StreamId>{stream}),
          stream_(stream),
          chunk_(chunk),
          fetches_(fetches) {}

    [[nodiscard]] std::uint64_t stream_first_sequence(record_v3::StreamKind kind,
                                                      std::uint64_t           subject) const override {
        return inner_.stream_first_sequence(kind, subject);
    }

    std::vector<std::optional<record_v3::StoredSegment>> fetch(
        std::span<const record_v3::SegmentKey> keys) override {
        std::vector<record_v3::SegmentKey> missing;
        for (const record_v3::SegmentKey& key : keys) {
            if (held_.find(key) == held_.end()) missing.push_back(key);
        }
        std::map<record_v3::SegmentKey, std::optional<record_v3::StoredSegment>> fetched_chunk;
        if (!missing.empty()) {
            std::vector<record_v3::SegmentKey> ask = missing;
            const record_v3::SegmentKey        first = missing.front();
            if (missing.size() == 1 && first.kind == stream_.kind && first.subject == stream_.subject) {
                for (std::size_t i = 1; i < chunk_ && i <= std::numeric_limits<std::uint64_t>::max() - first.sequence;
                     ++i) {
                    ask.push_back(record_v3::SegmentKey{first.kind, first.subject, first.sequence + i});
                }
            }
            auto answered = inner_.fetch(ask);
            fetches_.fetch_add(1, std::memory_order_relaxed);
            for (std::size_t i = 0; i < ask.size(); ++i) fetched_chunk.emplace(ask[i], std::move(answered[i]));
        }
        std::vector<std::optional<record_v3::StoredSegment>> out;
        out.reserve(keys.size());
        for (const record_v3::SegmentKey& key : keys) {
            const auto fresh = fetched_chunk.find(key);
            out.push_back(fresh != fetched_chunk.end() ? fresh->second : held_.at(key));
        }
        if (!missing.empty()) held_ = std::move(fetched_chunk);
        return out;
    }

private:
    PostgresCapturedSegmentSource                                             inner_;
    memory_v3::StreamId                                                       stream_;
    std::size_t                                                               chunk_ = 0;
    std::atomic<std::uint64_t>&                                               fetches_;
    std::map<record_v3::SegmentKey, std::optional<record_v3::StoredSegment>> held_;
};

}  // namespace

memory_v3::RunRef read_run_ref_columns(PGresult* answer, int first) { return read_run_ref_cols(answer, first); }

memory_v3::LineageRef read_lineage_ref_columns(PGresult* answer, int first) {
    return read_simple_ref_cols<memory_v3::LineageRef>(answer, first, "lineage_ref");
}

memory_v3::RelationRef read_relation_ref_columns(PGresult* answer, int first) {
    return read_simple_ref_cols<memory_v3::RelationRef>(answer, first, "relation_ref");
}

std::optional<std::uint64_t> read_text_opt_ordinal(PGresult* answer, int row, int col, std::string_view field) {
    return read_text_opt_u64(answer, row, col, field);
}

std::optional<std::string> format_stored_ordinal(std::uint64_t value) { return try_format_positive_i64(value); }

std::uint64_t PostgresSegmentSource::stream_first_sequence(record_v3::StreamKind kind,
                                                           std::uint64_t           subject) const {
    (void)validate_segment_stream_kind(kind);
    const memory_v3::StreamId id{kind, subject};
    if (const auto it = first_sequences_.find(id); it != first_sequences_.end()) {
        return it->second;
    }
    if (owner_ordinal_ <= 0) return 1;
    const auto p1 = try_format_positive_i64(static_cast<std::uint64_t>(owner_ordinal_));
    const auto p2 = try_format_positive_i64(subject);
    if (!p1 || !p2) return 1;
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(*p1), detail::PgParam::text(*p2)};
    const auto                           res = run_layout_query(connection_, first_sequence_sql(kind), params);
    if (PQntuples(res.get()) == 0) return 1;
    const auto first = read_text_opt_u64(res.get(), 0, 0, "first_sequence");
    if (!first || *first == 0) return 1;
    first_sequences_.emplace(id, *first);
    return *first;
}

PostgresLayoutSource::PostgresLayoutSource(PGconn* connection, bool use_pipeline)
    : connection_(connection), use_pipeline_(use_pipeline) {
    if (!connection_) {
        throw std::invalid_argument("PostgresLayoutSource requires a non-null PostgreSQL connection");
    }
    enable_v3_prepared_statements(connection_);
    const auto chunk = record_v3::schema_data().configuration.history_chunk_entries;
    if (chunk <= 0) throw std::invalid_argument("the declared history_chunk_entries must be positive");
    replay_chunk_ = static_cast<std::size_t>(chunk);
}

PostgresLayoutSource::~PostgresLayoutSource() = default;

void PostgresLayoutSource::set_ref_read_observer(RefReadObserver observer) {
    std::lock_guard lock(observer_mutex_);
    ref_read_observer_ = std::move(observer);
}

void PostgresLayoutSource::clear_ref_read_observer() noexcept {
    std::lock_guard lock(observer_mutex_);
    ref_read_observer_ = nullptr;
}

bool PostgresLayoutSource::set_ref_read_observer_enabled(bool enabled) noexcept {
    std::lock_guard lock(observer_mutex_);
    const bool      prev = observer_enabled_;
    observer_enabled_    = enabled;
    return prev;
}

bool PostgresLayoutSource::has_active_ref_read_observer() const noexcept {
    std::lock_guard lock(observer_mutex_);
    return observer_enabled_ && static_cast<bool>(ref_read_observer_);
}

void PostgresLayoutSource::emit_ref_read_as_read(RefReadObservation observation) const {
    RefReadObserver observer;
    {
        std::lock_guard lock(observer_mutex_);
        if (!observer_enabled_ || !ref_read_observer_) return;
        observer = ref_read_observer_;
    }
    observer(observation);
}

void PostgresLayoutSource::emit_ref_read(RefReadObservation observation) const {
    RefReadObserver observer;
    {
        std::lock_guard lock(observer_mutex_);
        if (!observer_enabled_ || !ref_read_observer_) return;
        observer = ref_read_observer_;
    }
    observation.in_transaction = (PQtransactionStatus(connection_) == PQTRANS_INTRANS);
    observer(observation);
}

PostgresLayoutSource::LineageByIdRead PostgresLayoutSource::read_lineage_by_id(std::string_view owner_scope,
                                                                               std::string_view lineage_id) const {
    require_v3_bind_length(owner_scope, "owner_scope");
    require_v3_bind_length(lineage_id, "lineage_id");
    LineageByIdRead result;
    if (!contains_zero_byte(owner_scope) && !contains_zero_byte(lineage_id)) {
        const std::string                    p1(owner_scope);
        const std::string                    p2(lineage_id);
        const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};
        const auto                           res =
            run_layout_query(connection_, schema::kSelectLineageOrdinalAndRefByIdSql, params);
        if (PQntuples(res.get()) > 0) {
            result.ordinal = read_text_u64(res.get(), 0, 0, "lineage.ordinal");
            if (PQgetisnull(res.get(), 0, 1) == 0) {
                result.ref = read_simple_ref_cols<memory_v3::LineageRef>(res.get(), 1, "lineage_ref");
            }
        }
    }
    if (has_active_ref_read_observer()) {
        emit_ref_read(RefReadObservation{
            RefReadKind::Lineage,
            std::string(owner_scope),
            std::string(lineage_id),
            {},
            result.ref ? std::optional<std::uint64_t>(result.ref->sequence) : std::nullopt,
            std::nullopt,
            result.ref ? result.ref->head_id : std::string{},
            false,
        });
    }
    return result;
}

PostgresLayoutSource::RunByIdRead PostgresLayoutSource::read_run_by_id(std::string_view owner_scope,
                                                                       std::string_view run_id) const {
    require_v3_bind_length(owner_scope, "owner_scope");
    require_v3_bind_length(run_id, "run_id");
    RunByIdRead result;
    if (!contains_zero_byte(owner_scope) && !contains_zero_byte(run_id)) {
        const std::string                    p1(owner_scope);
        const std::string                    p2(run_id);
        const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};
        const auto res = run_layout_query(connection_, schema::kSelectRunOrdinalAndRefByIdSql, params);
        if (PQntuples(res.get()) > 0) {
            result.ordinal         = read_text_u64(res.get(), 0, 0, "run.ordinal");
            result.lineage_ordinal = read_text_opt_u64(res.get(), 0, 1, "run.lineage_ordinal");
            if (PQgetisnull(res.get(), 0, 2) == 0) {
                result.ref = read_run_ref_cols(res.get(), 2);
            }
        }
    }
    if (has_active_ref_read_observer()) {
        emit_ref_read(RefReadObservation{
            RefReadKind::Run,
            std::string(owner_scope),
            std::string(run_id),
            {},
            result.ref ? std::optional<std::uint64_t>(result.ref->sequence) : std::nullopt,
            result.ref ? std::optional<std::uint64_t>(result.ref->fence) : std::nullopt,
            result.ref ? result.ref->head_id : std::string{},
            false,
        });
    }
    return result;
}

PostgresLayoutSource::RelationByIdRead PostgresLayoutSource::read_relation_by_id(std::string_view owner_scope,
                                                                                 std::string_view parent_run_id) const {
    require_v3_bind_length(owner_scope, "owner_scope");
    require_v3_bind_length(parent_run_id, "parent_run_id");
    RelationByIdRead result;
    if (!contains_zero_byte(owner_scope) && !contains_zero_byte(parent_run_id)) {
        const std::string                    p1(owner_scope);
        const std::string                    p2(parent_run_id);
        const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};
        const auto                           res =
            run_layout_query(connection_, schema::kSelectRelationOrdinalAndRefByIdSql, params);
        if (PQntuples(res.get()) > 0) {
            result.parent_run_ordinal = read_text_u64(res.get(), 0, 0, "run.ordinal");
            if (PQgetisnull(res.get(), 0, 1) == 0) {
                result.ref = read_simple_ref_cols<memory_v3::RelationRef>(res.get(), 1, "relation_ref");
            }
        }
    }
    if (has_active_ref_read_observer()) {
        emit_ref_read(RefReadObservation{
            RefReadKind::RelationParent,
            std::string(owner_scope),
            std::string(parent_run_id),
            {},
            result.ref ? std::optional<std::uint64_t>(result.ref->sequence) : std::nullopt,
            std::nullopt,
            result.ref ? result.ref->head_id : std::string{},
            false,
        });
    }
    return result;
}

std::optional<std::uint64_t> PostgresLayoutSource::read_child_segment_by_ids(std::string_view owner_scope,
                                                                             std::string_view parent_run_id,
                                                                             std::string_view child_run_id) const {
    require_v3_bind_length(owner_scope, "owner_scope");
    require_v3_bind_length(parent_run_id, "parent_run_id");
    require_v3_bind_length(child_run_id, "child_run_id");
    std::optional<std::uint64_t> result;
    if (!contains_zero_byte(owner_scope) && !contains_zero_byte(parent_run_id) && !contains_zero_byte(child_run_id)) {
        const std::string                    p1(owner_scope);
        const std::string                    p2(parent_run_id);
        const std::string                    p3(child_run_id);
        const std::array<detail::PgParam, 3> params{detail::PgParam::text(p1), detail::PgParam::text(p2),
                                                    detail::PgParam::text(p3)};
        const auto                           res = run_layout_query(connection_, schema::kSelectChildSegmentByIdsSql, params);
        if (PQntuples(res.get()) > 0) {
            result = read_text_u64(res.get(), 0, 0, "child_index.sequence");
        }
    }
    if (has_active_ref_read_observer()) {
        emit_ref_read(RefReadObservation{
            RefReadKind::RelationRow,
            std::string(owner_scope),
            std::string(parent_run_id),
            std::string(child_run_id),
            result,
            std::nullopt,
            {},
            false,
        });
    }
    return result;
}

std::optional<record_v3::SegmentHeader> PostgresLayoutSource::segment_header(const record_v3::SegmentKey& key) const {
    (void)validate_segment_stream_kind(key.kind);
    const auto p2 = try_format_positive_i64(key.subject);
    const auto p3 = try_format_positive_i64(key.sequence);
    if (!p2 || !p3) return std::nullopt;
    return with_layout_read_scope(*this, [&]() -> std::optional<record_v3::SegmentHeader> {
        const auto owner = owner_for_subject(*this, key.kind, key.subject);
        if (!owner) return std::nullopt;
        const auto p1 = try_format_positive_i64(*owner);
        if (!p1) return std::nullopt;
        const std::array<detail::PgParam, 3> params{detail::PgParam::text(*p1), detail::PgParam::text(*p2),
                                                    detail::PgParam::text(*p3)};
        const auto res = run_layout_query(connection_, segment_meta_sql(key.kind), params, detail::PgWireFormat::Binary);
        if (PQntuples(res.get()) == 0) return std::nullopt;
        const int         header_col   = (key.kind == record_v3::StreamKind::Run) ? 0 : 1;
        const std::string header_bytes = read_binary_bytea(res.get(), 0, header_col, "segment.header");
        return record_v3::decode_segment_header(header_bytes);
    });
}

std::uint64_t PostgresLayoutSource::serial() const noexcept {
    return layout_serial_;
}

std::unique_ptr<memory_v3::V3ReadScope> PostgresLayoutSource::open_read_scope() const {
    shared_blob_tables_cache_.reset();
    if (PQstatus(connection_) == CONNECTION_OK && PQtransactionStatus(connection_) == PQTRANS_IDLE
#ifdef LIBPQ_HAS_PIPELINING
        && PQpipelineStatus(connection_) == PQ_PIPELINE_OFF
#endif
    ) {
        return std::make_unique<PostgresReadScope>(connection_, shared_blob_tables_cache_);
    }
    return nullptr;
}

std::optional<std::uint64_t> PostgresLayoutSource::find_owner(std::string_view owner_scope) const {
    require_v3_bind_length(owner_scope, "owner_scope");
    if (contains_zero_byte(owner_scope)) return std::nullopt;
    const std::string                    p1(owner_scope);
    const std::array<detail::PgParam, 1> params{detail::PgParam::text(p1)};
    const auto                           res = run_layout_query(connection_, schema::kSelectOwnerOrdinalByScopeSql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return read_text_u64(res.get(), 0, 0, "owner.ordinal");
}

std::optional<std::uint64_t> PostgresLayoutSource::find_run(std::uint64_t owner, std::string_view run_id) const {
    return query_opt_u64(connection_, schema::kSelectRunOrdinalByIdSql, owner, run_id, "owner_ordinal");
}

std::optional<std::uint64_t> PostgresLayoutSource::find_lineage(std::uint64_t owner,
                                                                std::string_view lineage_id) const {
    return query_opt_u64(connection_, schema::kSelectLineageOrdinalByIdSql, owner, lineage_id, "owner_ordinal");
}

std::optional<std::uint64_t> PostgresLayoutSource::run_owner(std::uint64_t run_ordinal) const {
    return query_opt_u64(connection_, schema::kSelectRunOwnerByOrdinalSql, run_ordinal, "run_ordinal");
}

std::optional<std::uint64_t> PostgresLayoutSource::lineage_owner(std::uint64_t lineage_ordinal) const {
    return query_opt_u64(connection_, schema::kSelectLineageOwnerByOrdinalSql, lineage_ordinal, "lineage_ordinal");
}

std::optional<std::uint64_t> PostgresLayoutSource::run_lineage(std::uint64_t run_ordinal) const {
    return query_opt_u64(connection_, schema::kSelectRunLineageByOrdinalSql, run_ordinal, "run_ordinal");
}

bool PostgresLayoutSource::has_owner(std::uint64_t owner_ordinal) const {
    const auto p1 = try_format_positive_i64(owner_ordinal);
    if (!p1) return false;
    const std::array<detail::PgParam, 1> params{detail::PgParam::text(*p1)};
    const auto                           res = run_layout_query(connection_, schema::kSelectOwnerExistsByOrdinalSql, params);
    return PQntuples(res.get()) > 0;
}

// The database assigns an owner, lineage or run ordinal when the row is inserted (an identity column), so no ordinal
// is known before the write: the insert statement returns the one it was given. A counter read ahead of a write would
// be wrong after a rolled-back insert (the sequence has moved past it) and after a concurrent insert, and the sequence
// itself may be unreadable to the role, so this layout has no next ordinal to give.
std::uint64_t PostgresLayoutSource::next_ordinal(memory_v3::OrdinalSpace space) const {
    switch (space) {
        case memory_v3::OrdinalSpace::Owner:
        case memory_v3::OrdinalSpace::Run:
        case memory_v3::OrdinalSpace::Lineage:
            throw PostgresV3Error(PostgresV3ErrorReason::OrdinalAssignedByDatabase,
                                  "PostgreSQL v3 ordinals are assigned by the database at insert; read the ordinal the "
                                  "insert returns");
    }
    throw std::invalid_argument("unknown ordinal space");
}

std::optional<memory_v3::RunRef> PostgresLayoutSource::run_ref(std::uint64_t run_ordinal) const {
    const auto p1 = try_format_positive_i64(run_ordinal);
    if (!p1) return std::nullopt;
    const std::array<detail::PgParam, 1> params{detail::PgParam::text(*p1)};
    if (has_active_ref_read_observer()) {
        const auto res = run_layout_query(connection_, schema::kSelectRunRefObserverByOrdinalSql, params);
        if (PQntuples(res.get()) == 0) return std::nullopt;
        const std::string owner_scope = read_text_required(res.get(), 0, 0, "owner.owner_scope");
        const std::string run_id      = read_text_required(res.get(), 0, 1, "run.run_id");
        std::optional<memory_v3::RunRef> ref;
        if (PQgetisnull(res.get(), 0, 2) == 0) {
            ref = read_run_ref_cols(res.get(), 2);
        }
        emit_ref_read(RefReadObservation{
            RefReadKind::Run,
            owner_scope,
            run_id,
            {},
            ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt,
            ref ? std::optional<std::uint64_t>(ref->fence) : std::nullopt,
            ref ? ref->head_id : std::string{},
            false,
        });
        return ref;
    }
    const auto res = run_layout_query(connection_, schema::kSelectRunRefByOrdinalSql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return read_run_ref_cols(res.get(), 0);
}

std::optional<memory_v3::RelationRef> PostgresLayoutSource::relation_ref(memory_v3::RelationSubject subject) const {
    const auto p1 = try_format_positive_i64(subject.ordinal);
    if (!p1) return std::nullopt;
    const std::array<detail::PgParam, 1> params{detail::PgParam::text(*p1)};
    if (has_active_ref_read_observer()) {
        const auto res = run_layout_query(connection_, schema::kSelectRelationRefObserverByOrdinalSql, params);
        if (PQntuples(res.get()) == 0) return std::nullopt;
        const std::string owner_scope   = read_text_required(res.get(), 0, 0, "owner.owner_scope");
        const std::string parent_run_id = read_text_required(res.get(), 0, 1, "run.run_id");
        std::optional<memory_v3::RelationRef> ref;
        if (PQgetisnull(res.get(), 0, 2) == 0) {
            ref = read_simple_ref_cols<memory_v3::RelationRef>(res.get(), 2, "relation_ref");
        }
        emit_ref_read(RefReadObservation{
            RefReadKind::RelationParent,
            owner_scope,
            parent_run_id,
            {},
            ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt,
            std::nullopt,
            ref ? ref->head_id : std::string{},
            false,
        });
        return ref;
    }
    const auto res = run_layout_query(connection_, schema::kSelectRelationRefByOrdinalSql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return read_simple_ref_cols<memory_v3::RelationRef>(res.get(), 0, "relation_ref");
}

std::optional<memory_v3::LineageRef> PostgresLayoutSource::lineage_ref(std::uint64_t lineage_ordinal) const {
    const auto p1 = try_format_positive_i64(lineage_ordinal);
    if (!p1) return std::nullopt;
    const std::array<detail::PgParam, 1> params{detail::PgParam::text(*p1)};
    if (has_active_ref_read_observer()) {
        const auto res = run_layout_query(connection_, schema::kSelectLineageRefObserverByOrdinalSql, params);
        if (PQntuples(res.get()) == 0) return std::nullopt;
        const std::string owner_scope = read_text_required(res.get(), 0, 0, "owner.owner_scope");
        const std::string lineage_id  = read_text_required(res.get(), 0, 1, "lineage.lineage_id");
        std::optional<memory_v3::LineageRef> ref;
        if (PQgetisnull(res.get(), 0, 2) == 0) {
            ref = read_simple_ref_cols<memory_v3::LineageRef>(res.get(), 2, "lineage_ref");
        }
        emit_ref_read(RefReadObservation{
            RefReadKind::Lineage,
            owner_scope,
            lineage_id,
            {},
            ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt,
            std::nullopt,
            ref ? ref->head_id : std::string{},
            false,
        });
        return ref;
    }
    const auto res = run_layout_query(connection_, schema::kSelectLineageRefByOrdinalSql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return read_simple_ref_cols<memory_v3::LineageRef>(res.get(), 0, "lineage_ref");
}

std::optional<std::uint64_t> PostgresLayoutSource::effect_id_segment(std::uint64_t owner, std::uint64_t run,
                                                                     std::string_view effect_id_digest) const {
    return query_digest_segment(connection_, schema::kSelectEffectIdSegmentSql, owner, run, effect_id_digest,
                                "effect_id_index.sequence");
}

std::optional<std::uint64_t> PostgresLayoutSource::capsule_segment(std::uint64_t owner, std::uint64_t source_run,
                                                                   std::string_view lineage_head_digest) const {
    return query_digest_segment(connection_, schema::kSelectCapsuleSegmentSql, owner, source_run, lineage_head_digest,
                                "capsule_index.sequence");
}

std::optional<std::uint64_t> PostgresLayoutSource::synthesis_head_segment(std::uint64_t owner, std::uint64_t run,
                                                                          std::string_view head_id_digest) const {
    return query_digest_segment(connection_, schema::kSelectSynthesisHeadSegmentSql, owner, run, head_id_digest,
                                "synthesis_head_index.sequence");
}

std::optional<memory_v3::GenerationLocator> PostgresLayoutSource::generation(std::uint64_t owner,
                                                                             std::uint64_t lineage,
                                                                             std::uint64_t generation_ordinal) const {
    const auto p1 = try_format_positive_i64(owner);
    const auto p2 = try_format_positive_i64(lineage);
    const auto p3 = try_format_positive_i64(generation_ordinal);
    if (!p1 || !p2 || !p3) return std::nullopt;
    const std::array<detail::PgParam, 3> params{detail::PgParam::text(*p1), detail::PgParam::text(*p2),
                                                detail::PgParam::text(*p3)};
    const auto                           res = run_layout_query(connection_, schema::kSelectGenerationIndexSql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return memory_v3::GenerationLocator{
        read_text_u64(res.get(), 0, 0, "generation_index.lineage_segment_sequence"),
        read_text_u64(res.get(), 0, 1, "generation_index.run_ordinal"),
        read_text_u64(res.get(), 0, 2, "generation_index.run_segment_sequence"),
    };
}

std::optional<std::uint64_t> PostgresLayoutSource::child_segment(std::uint64_t owner,
                                                                 memory_v3::RelationSubject parent,
                                                                 std::uint64_t child_run) const {
    const auto p1 = try_format_positive_i64(owner);
    const auto p2 = try_format_positive_i64(parent.ordinal);
    const auto p3 = try_format_positive_i64(child_run);
    if (!p1 || !p2 || !p3) return std::nullopt;
    const std::array<detail::PgParam, 3> params{detail::PgParam::text(*p1), detail::PgParam::text(*p2),
                                                detail::PgParam::text(*p3)};
    if (has_active_ref_read_observer()) {
        const auto                   res = run_layout_query(connection_, schema::kSelectChildSegmentObserverSql, params);
        std::optional<std::uint64_t> result;
        if (PQntuples(res.get()) > 0) {
            result                   = read_text_opt_u64(res.get(), 0, 0, "child_index.sequence");
            const auto owner_scope   = read_text_opt(res.get(), 0, 1);
            const auto parent_run_id = read_text_opt(res.get(), 0, 2);
            const auto child_run_id  = read_text_opt(res.get(), 0, 3);
            if (owner_scope && parent_run_id && child_run_id) {
                emit_ref_read(RefReadObservation{
                    RefReadKind::RelationRow,
                    *owner_scope,
                    *parent_run_id,
                    *child_run_id,
                    result,
                    std::nullopt,
                    {},
                    false,
                });
            }
        }
        return result;
    }
    const auto res = run_layout_query(connection_, schema::kSelectChildSegmentSql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return read_text_u64(res.get(), 0, 0, "child_index.sequence");
}

bool PostgresLayoutSource::has_child_row(std::uint64_t owner, memory_v3::RelationSubject parent,
                                         std::uint64_t child_run, std::uint64_t relation_segment_sequence) const {
    const auto p1 = try_format_positive_i64(owner);
    const auto p2 = try_format_positive_i64(parent.ordinal);
    const auto p3 = try_format_positive_i64(child_run);
    const auto p4 = try_format_positive_i64(relation_segment_sequence);
    if (!p1 || !p2 || !p3 || !p4) return false;
    const std::array<detail::PgParam, 4> params{detail::PgParam::text(*p1), detail::PgParam::text(*p2),
                                                detail::PgParam::text(*p3), detail::PgParam::text(*p4)};
    const auto                           res = run_layout_query(connection_, schema::kSelectHasChildRowSql, params);
    return PQntuples(res.get()) > 0;
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> PostgresLayoutSource::children_of(
    std::uint64_t owner, memory_v3::RelationSubject parent) const {
    const auto p1 = try_format_positive_i64(owner);
    const auto p2 = try_format_positive_i64(parent.ordinal);
    if (!p1 || !p2) return {};
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(*p1), detail::PgParam::text(*p2)};
    const auto                           res = run_layout_query(connection_, schema::kSelectChildrenOfSql, params);
    const int                            rows = PQntuples(res.get());
    std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
    out.reserve(static_cast<std::size_t>(rows));
    for (int r = 0; r < rows; ++r) {
        out.emplace_back(read_text_u64(res.get(), r, 0, "child_index.child_run_ordinal"),
                         read_text_u64(res.get(), r, 1, "child_index.sequence"));
    }
    return out;
}

std::optional<memory_v3::StoredSegmentColumns> PostgresLayoutSource::segment_columns(
    const record_v3::SegmentKey& key) const {
    (void)validate_segment_stream_kind(key.kind);
    const auto p2 = try_format_positive_i64(key.subject);
    const auto p3 = try_format_positive_i64(key.sequence);
    if (!p2 || !p3) return std::nullopt;
    return with_layout_read_scope(*this, [&]() -> std::optional<memory_v3::StoredSegmentColumns> {
        const auto owner = owner_for_subject(*this, key.kind, key.subject);
        if (!owner) return std::nullopt;
        const auto p1 = try_format_positive_i64(*owner);
        if (!p1) return std::nullopt;
        const std::array<detail::PgParam, 3> params{detail::PgParam::text(*p1), detail::PgParam::text(*p2),
                                                    detail::PgParam::text(*p3)};
        const auto res = run_layout_query(connection_, segment_meta_sql(key.kind), params, detail::PgWireFormat::Binary);
        if (PQntuples(res.get()) == 0) return std::nullopt;
        memory_v3::StoredSegmentColumns cols;
        if (key.kind == record_v3::StreamKind::Relation) {
            cols.child_run_ordinal = read_binary_opt_u64(res.get(), 0, 0, "relation_segment.child_run_ordinal");
        } else if (key.kind == record_v3::StreamKind::Lineage) {
            cols.generation_ordinal = read_binary_opt_u64(res.get(), 0, 0, "lineage_segment.generation_ordinal");
        }
        return cols;
    });
}

std::optional<std::uint64_t> PostgresLayoutSource::first_sequence(record_v3::StreamKind kind,
                                                                  std::uint64_t           subject) const {
    (void)validate_segment_stream_kind(kind);
    const auto p2 = try_format_positive_i64(subject);
    if (!p2) return std::nullopt;
    return with_layout_read_scope(*this, [&]() -> std::optional<std::uint64_t> {
        const auto owner = owner_for_subject(*this, kind, subject);
        if (!owner) return std::nullopt;
        const auto p1 = try_format_positive_i64(*owner);
        if (!p1) return std::nullopt;
        const std::array<detail::PgParam, 2> params{detail::PgParam::text(*p1), detail::PgParam::text(*p2)};
        const auto                           res = run_layout_query(connection_, first_sequence_sql(kind), params);
        if (PQntuples(res.get()) == 0) return std::nullopt;
        return read_text_opt_u64(res.get(), 0, 0, "first_sequence");
    });
}

std::optional<std::uint64_t> PostgresLayoutSource::head_sequence(record_v3::StreamKind kind,
                                                                 std::uint64_t subject) const {
    (void)validate_segment_stream_kind(kind);
    switch (kind) {
        case record_v3::StreamKind::Run: {
            const auto r = run_ref(subject);
            return r ? std::optional<std::uint64_t>(r->sequence) : std::nullopt;
        }
        case record_v3::StreamKind::Relation: {
            const auto r = relation_ref(memory_v3::RelationSubject{subject});
            return r ? std::optional<std::uint64_t>(r->sequence) : std::nullopt;
        }
        case record_v3::StreamKind::Lineage: {
            const auto r = lineage_ref(subject);
            return r ? std::optional<std::uint64_t>(r->sequence) : std::nullopt;
        }
        case record_v3::StreamKind::CoreThread:
            break;
    }
    (void)validate_segment_stream_kind(kind);
    return std::nullopt;
}

std::optional<record_v3::StreamHead> PostgresLayoutSource::head(record_v3::StreamKind kind,
                                                              std::uint64_t subject) const {
    (void)validate_segment_stream_kind(kind);
    return with_layout_read_scope(*this, [&]() -> std::optional<record_v3::StreamHead> {
        const auto seq = head_sequence(kind, subject);
        if (!seq) return std::nullopt;
        const auto hdr = segment_header(record_v3::SegmentKey{kind, subject, *seq});
        if (!hdr) {
            throw std::logic_error("a stream's ref names a segment the stream does not hold");
        }
        return record_v3::StreamHead{*seq, *hdr};
    });
}

std::unique_ptr<record_v3::SegmentSource> PostgresLayoutSource::open_write_source(
    std::span<const memory_v3::StreamId> streams) const {
    std::set<memory_v3::StreamId> allowed;
    for (const memory_v3::StreamId& id : streams) {
        (void)validate_segment_stream_kind(id.kind);
        allowed.insert(id);
    }
    return std::make_unique<PostgresCapturedSegmentSource>(connection_, use_pipeline_, std::move(allowed));
}

std::unique_ptr<record_v3::SegmentSource> PostgresLayoutSource::open_replay_source(memory_v3::StreamId stream) const {
    (void)validate_segment_stream_kind(stream.kind);
    return std::make_unique<PostgresReplaySource>(connection_, use_pipeline_, stream, replay_chunk_, replay_fetches_);
}

std::uint64_t PostgresLayoutSource::replay_fetch_statements() const noexcept {
    return replay_fetches_.load(std::memory_order_relaxed);
}

std::optional<memory_v3::ReencodedStreamInfo> PostgresLayoutSource::reencoded_stream_info(
    memory_v3::StreamId stream) const {
    if (stream.kind != record_v3::StreamKind::Run && stream.kind != record_v3::StreamKind::Relation) {
        return std::nullopt;
    }
    const auto* kind_entry = record_v3::find_stream_kind(stream.kind);
    if (kind_entry == nullptr) {
        return std::nullopt;
    }
    const auto p_subj = try_format_positive_i64(stream.subject);
    if (!p_subj) {
        return std::nullopt;
    }
    return with_layout_read_scope(*this, [&]() -> std::optional<memory_v3::ReencodedStreamInfo> {
        const auto owner = owner_for_subject(*this, stream.kind, stream.subject);
        if (!owner) {
            return std::nullopt;
        }
        const auto p_owner = try_format_positive_i64(*owner);
        if (!p_owner) {
            return std::nullopt;
        }
        const std::string                    p_kind = std::to_string(kind_entry->code);
        const std::array<detail::PgParam, 3> params{detail::PgParam::text(*p_owner), detail::PgParam::text(p_kind),
                                                    detail::PgParam::text(*p_subj)};
        const auto                           res = run_layout_query(connection_, schema::kSelectReencodedStreamSql, params);
        if (PQntuples(res.get()) == 0) {
            return std::nullopt;
        }
        memory_v3::ReencodedStreamInfo info;
        info.head_sequence    = read_text_u64(res.get(), 0, 0, "reencoded_stream.head_sequence");
        info.initial_sequence = read_text_opt_u64(res.get(), 0, 1, "reencoded_stream.initial_sequence");
        return info;
    });
}

std::optional<memory_v3::SharedBlobRow> PostgresLayoutSource::find_shared_blob(std::uint64_t    owner_ordinal,
                                                                               std::string_view digest) const {
    if (owner_ordinal == 0 || digest.size() != schema::kDigestBytes) {
        return std::nullopt;
    }
    const auto p1 = try_format_positive_i64(owner_ordinal);
    if (!p1) {
        return std::nullopt;
    }
    const auto [sb_present, sbe_present] = probe_shared_blob_tables(connection_, shared_blob_tables_cache_);
    (void)sbe_present;
    if (!sb_present) {
        return std::nullopt;
    }
    const std::string                    digest_bytes(digest);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(*p1), detail::PgParam::binary(digest_bytes)};
    const auto                           res =
        run_layout_query(connection_, schema::kSelectSharedBlobSql, params, detail::PgWireFormat::Binary);
    if (PQntuples(res.get()) == 0) {
        return std::nullopt;
    }
    const std::int64_t codec_val  = read_binary_i64(res.get(), 0, 0, "shared_blob.codec");
    const std::int64_t raw_len    = read_binary_i64(res.get(), 0, 1, "shared_blob.raw_bytes_len");
    const std::int64_t max_depth  = read_binary_i64(res.get(), 0, 2, "shared_blob.max_rel_depth");
    std::string        body       = read_binary_bytea(res.get(), 0, 3, "shared_blob.body");
    if (codec_val < 0 || raw_len <= 0 || max_depth < 0 || body.size() != static_cast<std::size_t>(raw_len)) {
        throw std::runtime_error("PostgreSQL shared_blob row has invalid metadata or length mismatch");
    }
    memory_v3::SharedBlobRow row;
    row.owner_ordinal = owner_ordinal;
    row.digest        = std::string(digest);
    row.codec         = static_cast<std::uint64_t>(codec_val);
    row.raw_bytes_len = static_cast<std::uint64_t>(raw_len);
    row.max_rel_depth = static_cast<std::uint64_t>(max_depth);
    row.body          = std::make_shared<const std::string>(std::move(body));
    return row;
}

bool PostgresLayoutSource::has_segment_blob_edge(std::uint64_t         owner_ordinal,
                                                 record_v3::StreamKind src_stream_kind,
                                                 std::uint64_t         src_subject_ordinal,
                                                 std::uint64_t         src_sequence,
                                                 std::string_view      blob_digest) const {
    if (owner_ordinal == 0 || src_stream_kind == record_v3::StreamKind::CoreThread || src_subject_ordinal == 0 ||
        src_sequence == 0 || blob_digest.size() != schema::kDigestBytes) {
        return false;
    }
    const auto* kind_entry = record_v3::find_stream_kind(src_stream_kind);
    if (kind_entry == nullptr) {
        return false;
    }
    const auto p1 = try_format_positive_i64(owner_ordinal);
    const auto p3 = try_format_positive_i64(src_subject_ordinal);
    const auto p4 = try_format_positive_i64(src_sequence);
    if (!p1 || !p3 || !p4) {
        return false;
    }
    const auto [sb_present, sbe_present] = probe_shared_blob_tables(connection_, shared_blob_tables_cache_);
    (void)sb_present;
    if (!sbe_present) {
        return false;
    }
    const std::string                    p2 = std::to_string(kind_entry->code);
    const std::string                    digest_bytes(blob_digest);
    const std::array<detail::PgParam, 5> params{detail::PgParam::text(*p1), detail::PgParam::text(p2),
                                                detail::PgParam::text(*p3), detail::PgParam::text(*p4),
                                                detail::PgParam::binary(digest_bytes)};
    const auto                           res = run_layout_query(connection_, schema::kSelectHasSegmentBlobEdgeSql, params);
    return PQntuples(res.get()) > 0;
}

std::unique_ptr<record_v3::SegmentSource> PostgresLayoutSource::open_point_read_source(
    const record_v3::SegmentKey& target) const {
    (void)validate_segment_stream_kind(target.kind);
    std::set<memory_v3::StreamId> allowed = with_layout_read_scope(*this, [&]() {
        std::set<memory_v3::StreamId> ids{memory_v3::StreamId{target.kind, target.subject}};
        const auto p2 = try_format_positive_i64(target.subject);
        const auto p3 = try_format_positive_i64(target.sequence);
        if (p2 && p3) {
            if (const auto owner = owner_for_subject(*this, target.kind, target.subject)) {
                if (const auto p1 = try_format_positive_i64(*owner)) {
                    const std::array<detail::PgParam, 3> params{detail::PgParam::text(*p1), detail::PgParam::text(*p2),
                                                                detail::PgParam::text(*p3)};
                    const auto res = run_layout_query(connection_, segment_meta_sql(target.kind), params,
                                                      detail::PgWireFormat::Binary);
                    if (PQntuples(res.get()) > 0) {
                        const int peers_col = (target.kind == record_v3::StreamKind::Run) ? 1 : 2;
                        if (PQgetisnull(res.get(), 0, peers_col) == 0) {
                            const std::string peers_bytes = read_binary_bytea(res.get(), 0, peers_col, "segment.peers");
                            try {
                                for (const auto& peer : record_v3::decode_transaction_peers(peers_bytes)) {
                                    ids.insert(memory_v3::StreamId{peer.kind, peer.subject});
                                }
                            } catch (const record_v3::RecordV3Error&) {
                                // Corrupt peers CBOR is surfaced during assemble_point_read.
                            }
                        }
                    }
                }
            }
        }
        return ids;
    });
    return std::make_unique<PostgresCapturedSegmentSource>(connection_, use_pipeline_, std::move(allowed));
}


// ---------------------------------------------------------------------------------------------------------------------
// The stage and the codec of a write.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

// The kept table belongs to one codec, which belongs to one store object, so one serial names the layout of its store;
// a layout of serial 0 keeps nothing (memory_v3_codec.h, V3CodecEnv).
constexpr std::uint64_t kCodecLayoutSerial = 1;

std::optional<std::uint64_t> select_ordinal(PGconn* connection, std::string_view sql,
                                            std::span<const detail::PgParam> params, std::string_view field) {
    const auto res = run_layout_query(connection, sql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return read_text_u64(res.get(), 0, 0, field);
}

// The ordinal the insert was given, or none when a row with its key was there already (the insert did nothing).
std::optional<std::uint64_t> insert_ordinal(PGconn* connection, std::string_view sql,
                                            std::span<const detail::PgParam> params, std::string_view field) {
    auto res = detail::exec_params_formatted(connection, sql, params);
    check_pg_raw_result(connection, res.get(), "PostgreSQL v3 ordinal insert");
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return read_text_u64(res.get(), 0, 0, field);
}

// The ordinal of a key: the row's when it exists, else the one a new row is given. A row that another transaction
// inserted between the two statements is found by the third.
std::uint64_t find_or_insert_ordinal(PGconn* connection, std::string_view select_sql, std::string_view insert_sql,
                                     std::span<const detail::PgParam> select_params,
                                     std::span<const detail::PgParam> insert_params, std::string_view field) {
    if (const auto held = select_ordinal(connection, select_sql, select_params, field)) return *held;
    if (const auto made = insert_ordinal(connection, insert_sql, insert_params, field)) return *made;
    if (const auto held = select_ordinal(connection, select_sql, select_params, field)) return *held;
    throw std::runtime_error("PostgreSQL v3 " + std::string(field) + " row could neither be found nor inserted");
}

template <class Map, class Key>
void stage_unique_row(Map& rows, std::optional<memory_v3::IndexKind>& duplicate, memory_v3::IndexKind kind, Key key,
                      std::uint64_t value) {
    if (!rows.emplace(std::move(key), value).second && !duplicate) duplicate = kind;
}

template <class Move, class Next>
void stage_ref_move(std::vector<Move>& moves, std::uint64_t subject, std::optional<memory_v3::RefTuple> expected,
                    Next next, bool has_fence) {
    if (expected && expected->fence.has_value() != has_fence) {
        throw std::invalid_argument(has_fence ? "a run ref's expected tuple has a fence" : "only a run ref has a fence");
    }
    for (const Move& existing : moves) {
        if (existing.subject == subject) throw std::invalid_argument("a ref takes one move per stage");
    }
    moves.push_back(Move{subject, std::move(expected), std::move(next)});
}

void stage_ref_read(std::vector<memory_v3::V3ReadRef>& reads, record_v3::StreamKind kind, std::uint64_t subject,
                    std::optional<memory_v3::RefTuple> expected, bool has_fence) {
    if (expected && expected->fence.has_value() != has_fence) {
        throw std::invalid_argument(has_fence ? "a run ref's expected tuple has a fence" : "only a run ref has a fence");
    }
    reads.push_back(memory_v3::V3ReadRef{kind, subject, std::move(expected)});
}

}  // namespace

PostgresLayoutSource::PostgresLayoutSource(PGconn* connection, std::uint64_t layout_serial, bool use_pipeline)
    : PostgresLayoutSource(connection, use_pipeline) {
    layout_serial_ = layout_serial;
}

bool PostgresLayoutSource::has_external_writers() const noexcept {
    return true;
}

bool PostgresLayoutSource::has_data_version() const noexcept {
    return false;
}

PostgresStage::PostgresStage(PGconn* connection, PostgresV3Codec& codec) : connection_(connection) {
    state_.layout_serial = codec.layout_serial();
    require_idle_connection(connection_, "write stage");
    enable_v3_prepared_statements(connection_);
    (void)exec_sql(connection_, schema::kBeginRepeatableReadSql);
    transaction_open_ = true;
    codec_            = &codec;
    PostgresV3Codec::note_write_begun(codec);
    try {
        codec.reload_profiles();
    } catch (...) {
        rollback();
        throw;
    }
}

PostgresStage::PostgresStage(PGconn* connection, PostgresV3Codec& codec, BegunByBatch) : connection_(connection) {
    state_.layout_serial = codec.layout_serial();
    require_idle_connection(connection_, "write stage");
    enable_v3_prepared_statements(connection_);
    transaction_open_ = true;
    codec_            = &codec;
    PostgresV3Codec::note_write_begun(codec);
}

PostgresStage::~PostgresStage() {
    rollback();
}

void PostgresStage::know_owner(std::string_view owner_scope, std::uint64_t ordinal) {
    owner_by_scope_.insert_or_assign(std::string(owner_scope), ordinal);
    state_.owners.insert(ordinal);
}

void PostgresStage::know_run(std::uint64_t owner, std::string_view run_id, std::uint64_t ordinal) {
    run_by_id_.insert_or_assign(memory_v3::V3OwnerIdKey{owner, std::string(run_id)}, ordinal);
    state_.run_owners[ordinal] = owner;
}

void PostgresStage::know_lineage(std::uint64_t owner, std::string_view lineage_id, std::uint64_t ordinal) {
    lineage_by_id_.insert_or_assign(memory_v3::V3OwnerIdKey{owner, std::string(lineage_id)}, ordinal);
    state_.lineage_owners[ordinal] = owner;
}

void PostgresStage::know_first_sequence(record_v3::StreamKind kind, std::uint64_t subject, std::uint64_t sequence) {
    state_.first_sequences.insert_or_assign(memory_v3::StreamId{kind, subject}, sequence);
}

void PostgresStage::know_from_v2(record_v3::StreamKind kind, std::uint64_t subject, bool from_v2) {
    state_.ref_from_v2.insert_or_assign(memory_v3::StreamId{kind, subject}, from_v2);
}

void PostgresStage::require_open() const {
    if (state_.committed) {
        throw std::invalid_argument("the stage was committed; a committed stage takes no further call");
    }
    if (!transaction_open_) {
        throw PostgresV3Error(PostgresV3ErrorReason::TransactionNotActive,
                              "PostgreSQL v3 stage has no open transaction");
    }
}

std::uint64_t PostgresStage::owner_ordinal(std::string_view owner_scope) {
    require_open();
    if (const auto found = owner_by_scope_.find(owner_scope); found != owner_by_scope_.end()) return found->second;
    require_v3_bind_length(owner_scope, "owner_scope");
    const std::string                    scope(owner_scope);
    const std::array<detail::PgParam, 1> params{detail::PgParam::text(scope)};
    const std::uint64_t                  ordinal = find_or_insert_ordinal(
        connection_, schema::kSelectOwnerOrdinalByScopeSql, schema::kInsertOwnerWithGcStateSql, params, params,
        "owner.ordinal");
    owner_by_scope_.emplace(scope, ordinal);
    state_.owners.insert(ordinal);
    return ordinal;
}

std::uint64_t PostgresStage::run_ordinal(std::uint64_t owner, std::string_view run_id) {
    require_open();
    memory_v3::V3OwnerIdKey key{owner, std::string(run_id)};
    if (const auto found = run_by_id_.find(key); found != run_by_id_.end()) return found->second;
    require_v3_bind_length(run_id, "run_id");
    const std::string                    owner_text = format_u64(owner, "owner_ordinal");
    const std::array<detail::PgParam, 2> select_params{detail::PgParam::text(owner_text), detail::PgParam::text(key.id)};
    const std::array<detail::PgParam, 3> insert_params{detail::PgParam::text(owner_text), detail::PgParam::text(key.id),
                                                       detail::PgParam::null()};
    const std::uint64_t ordinal = find_or_insert_ordinal(connection_, schema::kSelectRunOrdinalByIdSql,
                                                         schema::kInsertRunSql, select_params, insert_params,
                                                         "run.ordinal");
    run_by_id_.emplace(std::move(key), ordinal);
    state_.run_owners[ordinal] = owner;
    return ordinal;
}

std::uint64_t PostgresStage::lineage_ordinal(std::uint64_t owner, std::string_view lineage_id) {
    require_open();
    memory_v3::V3OwnerIdKey key{owner, std::string(lineage_id)};
    if (const auto found = lineage_by_id_.find(key); found != lineage_by_id_.end()) return found->second;
    require_v3_bind_length(lineage_id, "lineage_id");
    const std::string                    owner_text = format_u64(owner, "owner_ordinal");
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(owner_text), detail::PgParam::text(key.id)};
    const std::uint64_t ordinal = find_or_insert_ordinal(connection_, schema::kSelectLineageOrdinalByIdSql,
                                                         schema::kInsertLineageSql, params, params, "lineage.ordinal");
    lineage_by_id_.emplace(std::move(key), ordinal);
    state_.lineage_owners[ordinal] = owner;
    return ordinal;
}

memory_v3::RelationSubject PostgresStage::relation_subject(std::uint64_t owner, std::string_view run_id,
                                                           std::optional<std::string_view> logical_run_id) {
    return memory_v3::RelationSubject{run_ordinal(owner, logical_run_id ? *logical_run_id : run_id)};
}

void PostgresStage::set_run_lineage(std::uint64_t run_ordinal, std::uint64_t lineage_ordinal) {
    require_open();
    const auto [found, inserted] = state_.staged.lineage_sets.emplace(run_ordinal, lineage_ordinal);
    if (!inserted && found->second != lineage_ordinal) {
        throw std::invalid_argument("the run's lineage ordinal is set once");
    }
}

void PostgresStage::append_segment(const record_v3::SegmentKey& key, record_v3::Segment segment,
                                   memory_v3::SegmentColumns columns) {
    require_open();
    (void)validate_segment_stream_kind(key.kind);
    if (key.sequence == 0) throw std::invalid_argument("a segment sequence is at least 1");
    const memory_v3::StreamId id{key.kind, key.subject};
    if (state_.staged.appends.count(id) != 0) throw std::invalid_argument("a stream takes one append per stage");
    if (columns.child_run_ordinal && key.kind != record_v3::StreamKind::Relation) {
        throw std::invalid_argument("the child run ordinal column belongs to relation segments");
    }
    if (columns.generation_ordinal && key.kind != record_v3::StreamKind::Lineage) {
        throw std::invalid_argument("the generation ordinal column belongs to lineage segments");
    }
    (void)record_v3::decode_segment_header(segment.header);
    std::optional<std::string>              peers_column;
    std::vector<record_v3::TransactionPeer> peers;
    if (!columns.peers.empty()) {
        peers_column = record_v3::encode_transaction_peers(columns.peers);
        peers        = record_v3::decode_transaction_peers(*peers_column);
    }
    auto record                = std::make_shared<memory_v3::SegmentRecord>();
    record->segment            = std::move(segment);
    record->child_run_ordinal  = columns.child_run_ordinal;
    record->generation_ordinal = columns.generation_ordinal;
    record->peers              = std::move(peers);
    record->peers_column       = std::move(peers_column);
    state_.staged.appends.emplace(id, memory_v3::V3StagedAppend{key, std::move(record)});
}

void PostgresStage::add_effect_id(std::uint64_t owner, std::uint64_t run, std::string_view effect_id_digest,
                                  std::uint64_t run_segment_sequence) {
    require_open();
    stage_unique_row(state_.staged.effects, state_.staged.duplicate_key, memory_v3::IndexKind::EffectId,
                     memory_v3::V3RunDigestKey{owner, run, std::string(effect_id_digest)}, run_segment_sequence);
}

void PostgresStage::add_capsule(std::uint64_t owner, std::uint64_t source_run, std::string_view lineage_head_digest,
                                std::uint64_t run_segment_sequence) {
    require_open();
    stage_unique_row(state_.staged.capsules, state_.staged.duplicate_key, memory_v3::IndexKind::Capsule,
                     memory_v3::V3RunDigestKey{owner, source_run, std::string(lineage_head_digest)},
                     run_segment_sequence);
}

void PostgresStage::add_synthesis_head(std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest,
                                       std::uint64_t run_segment_sequence) {
    require_open();
    stage_unique_row(state_.staged.synthesis, state_.staged.duplicate_key, memory_v3::IndexKind::SynthesisHead,
                     memory_v3::V3RunDigestKey{owner, run, std::string(head_id_digest)}, run_segment_sequence);
}

void PostgresStage::add_generation(std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal,
                                   const memory_v3::GenerationLocator& locator) {
    require_open();
    if (!state_.staged.generations.emplace(memory_v3::V3GenerationKey{owner, lineage, generation_ordinal}, locator)
             .second &&
        !state_.staged.duplicate_key) {
        state_.staged.duplicate_key = memory_v3::IndexKind::Generation;
    }
}

void PostgresStage::add_child(std::uint64_t owner, memory_v3::RelationSubject parent, std::uint64_t child_run,
                              std::uint64_t relation_segment_sequence) {
    require_open();
    if (!state_.staged.children
             .insert(memory_v3::V3ChildKey{owner, parent.ordinal, child_run, relation_segment_sequence})
             .second &&
        !state_.staged.duplicate_key) {
        state_.staged.duplicate_key = memory_v3::IndexKind::Child;
    }
}

void PostgresStage::add_segment_edge(const memory_v3::SegmentEdge& edge) {
    require_open();
    if (edge.owner == 0 || edge.src.kind == record_v3::StreamKind::CoreThread ||
        edge.dst.kind == record_v3::StreamKind::CoreThread || edge.src.subject == 0 || edge.src.sequence == 0 ||
        edge.dst.subject == 0 || edge.dst.sequence == 0) {
        throw std::invalid_argument("segment edge has invalid owner or endpoint");
    }
    state_.staged.edges.insert(edge);
}

void PostgresStage::upsert_shared_blob(const memory_v3::SharedBlobRow& blob) {
    require_open();
    if (blob.owner_ordinal == 0 || blob.digest.size() != schema::kDigestBytes || blob.codec != 0 ||
        blob.raw_bytes_len == 0 || !blob.body || blob.body->size() != blob.raw_bytes_len) {
        throw std::invalid_argument("shared_blob row violates schema constraints");
    }
    const memory_v3::SharedBlobKey key{blob.owner_ordinal, blob.digest};
    const auto                     existing = state_.staged.shared_blobs.find(key);
    if (existing != state_.staged.shared_blobs.end()) {
        if (existing->second.raw_bytes_len != blob.raw_bytes_len ||
            existing->second.max_rel_depth != blob.max_rel_depth || *existing->second.body != *blob.body) {
            throw std::invalid_argument("conflicting shared_blob rows staged for same key");
        }
        return;
    }
    state_.staged.shared_blobs.emplace(key, blob);
}

void PostgresStage::add_segment_blob_edge(const memory_v3::SegmentBlobEdge& edge) {
    require_open();
    if (edge.owner_ordinal == 0 || edge.src_stream_kind == record_v3::StreamKind::CoreThread ||
        edge.src_subject_ordinal == 0 || edge.src_sequence == 0 || edge.blob_digest.size() != schema::kDigestBytes) {
        throw std::invalid_argument("segment_blob_edge violates schema constraints");
    }
    state_.staged.segment_blob_edges.insert(edge);
}

void PostgresStage::move_run_ref(std::uint64_t run_ordinal, std::optional<memory_v3::RefTuple> expected,
                                 memory_v3::RunRef next) {
    require_open();
    stage_ref_move(state_.staged.run_moves, run_ordinal, std::move(expected), std::move(next), true);
}

void PostgresStage::move_relation_ref(memory_v3::RelationSubject subject, std::optional<memory_v3::RefTuple> expected,
                                      memory_v3::RelationRef next) {
    require_open();
    stage_ref_move(state_.staged.relation_moves, subject.ordinal, std::move(expected), std::move(next), false);
}

void PostgresStage::move_lineage_ref(std::uint64_t lineage_ordinal, std::optional<memory_v3::RefTuple> expected,
                                     memory_v3::LineageRef next) {
    require_open();
    stage_ref_move(state_.staged.lineage_moves, lineage_ordinal, std::move(expected), std::move(next), false);
}

void PostgresStage::expect_run_ref(std::uint64_t run_ordinal, std::optional<memory_v3::RefTuple> expected) {
    require_open();
    stage_ref_read(state_.staged.read_refs, record_v3::StreamKind::Run, run_ordinal, std::move(expected), true);
}

void PostgresStage::expect_relation_ref(memory_v3::RelationSubject subject, std::optional<memory_v3::RefTuple> expected) {
    require_open();
    stage_ref_read(state_.staged.read_refs, record_v3::StreamKind::Relation, subject.ordinal, std::move(expected), false);
}

void PostgresStage::expect_lineage_ref(std::uint64_t lineage_ordinal, std::optional<memory_v3::RefTuple> expected) {
    require_open();
    stage_ref_read(state_.staged.read_refs, record_v3::StreamKind::Lineage, lineage_ordinal, std::move(expected), false);
}

void PostgresStage::after_commit(std::shared_ptr<const memory_v3::CommitAction> action) {
    require_open();
    if (action == nullptr) throw std::invalid_argument("a stage takes no null action");
    state_.after_commit.push_back(std::move(action));
}

std::uint64_t PostgresStage::layout_serial() const noexcept {
    return state_.layout_serial;
}

PGconn* PostgresStage::connection() const noexcept {
    return connection_;
}

bool PostgresStage::committed() const noexcept {
    return state_.committed;
}

const PostgresStageState& PostgresStage::state() const noexcept {
    return state_;
}

void PostgresStage::end_write() noexcept {
    if (codec_ == nullptr) return;
    PostgresV3Codec::note_write_ended(*codec_);
    codec_ = nullptr;
}

void PostgresStage::complete_commit() noexcept {
    if (state_.committed) return;
    state_.committed  = true;
    transaction_open_ = false;
    end_write();
    for (const auto& action : state_.after_commit) action->run();
}

void PostgresStage::rollback() noexcept {
    if (!transaction_open_) return;
    transaction_open_ = false;
    end_write();
    if (!connection_ || PQstatus(connection_) != CONNECTION_OK) return;
#ifdef LIBPQ_HAS_PIPELINING
    if (PQpipelineStatus(connection_) != PQ_PIPELINE_OFF) {
        detail::reset_pg_connection(connection_);
        return;
    }
#endif
    if (PQtransactionStatus(connection_) != PQTRANS_IDLE) {
        detail::note_pg_sync_query(connection_);
        // The statement text is a literal of the generated header, so its view ends with the literal's terminator.
        const PgResultPtr res(PQexec(connection_, schema::kRollbackSql.data()));
    }
    if (PQtransactionStatus(connection_) != PQTRANS_IDLE || PQisnonblocking(connection_) != 0) {
        detail::reset_pg_connection(connection_);
    }
}

struct PostgresV3Codec::Impl {
    Impl(PGconn* handle, const record_v3::Configuration& configuration,
         memory_v3::KeptScopeOptions scopes,
         std::shared_ptr<memory_v3::SharedV3CodecCache> shared_cache)
        : connection(handle),
          base_codec(configuration,
                     shared_cache ? std::move(shared_cache)
                                  : std::make_shared<memory_v3::SharedV3CodecCache>(scopes)) {}

    PGconn*                      connection = nullptr;
    memory_v3::MemoryV3Codec     base_codec;
    record_v3::CodecProfileTable profiles;
    std::optional<std::uint64_t> write_profile_id;
    /// The write stages of this codec whose transaction is open: a read keeps nothing while one is.
    std::atomic<std::uint64_t>   open_writes{0};
};

PostgresV3Codec::PostgresV3Codec(PGconn* connection, const record_v3::Configuration& configuration, bool use_pipeline)
    : PostgresV3Codec(connection, configuration, memory_v3::checked_kept_scope_options(configuration), use_pipeline) {}

PostgresV3Codec::PostgresV3Codec(PGconn* connection, const record_v3::Configuration& configuration,
                                 memory_v3::KeptScopeOptions scopes, bool use_pipeline,
                                 std::shared_ptr<memory_v3::SharedV3CodecCache> shared_cache) {
    if (connection == nullptr) throw std::invalid_argument("PostgresV3Codec requires a non-null PostgreSQL connection");
    impl_ = std::make_unique<Impl>(connection, configuration, scopes, std::move(shared_cache));
    BootstrapV3Result boot  = ensure_v3_schema(connection, configuration, true, use_pipeline);
    impl_->profiles         = std::move(boot.profiles);
    impl_->write_profile_id = boot.write_profile_id;
}

PostgresV3Codec::PostgresV3Codec(PGconn* connection, const record_v3::Configuration& configuration,
                                 BootstrapV3Result bootstrap,
                                 std::shared_ptr<memory_v3::SharedV3CodecCache> shared_cache) {
    if (connection == nullptr) throw std::invalid_argument("PostgresV3Codec requires a non-null PostgreSQL connection");
    enable_v3_prepared_statements(connection);
    impl_ = std::make_unique<Impl>(connection, configuration,
                                   memory_v3::checked_kept_scope_options(configuration),
                                   std::move(shared_cache));
    impl_->profiles         = std::move(bootstrap.profiles);
    impl_->write_profile_id = bootstrap.write_profile_id;
}

PostgresV3Codec::~PostgresV3Codec() = default;

const std::shared_ptr<memory_v3::SharedV3CodecCache>& PostgresV3Codec::shared_cache() const noexcept {
    return impl_->base_codec.shared_cache();
}

void PostgresV3Codec::note_write_begun(PostgresV3Codec& codec) noexcept {
    codec.impl_->open_writes.fetch_add(1, std::memory_order_acq_rel);
}

void PostgresV3Codec::note_write_ended(PostgresV3Codec& codec) noexcept {
    codec.impl_->open_writes.fetch_sub(1, std::memory_order_acq_rel);
}

bool PostgresV3Codec::allows_keep(const void* impl) noexcept {
    return impl != nullptr &&
           static_cast<const Impl*>(impl)->open_writes.load(std::memory_order_acquire) == 0;
}

memory_v3::V3CodecEnv PostgresV3Codec::read_env(bool keep_cold_reads) const noexcept {
    const memory_v3::V3CodecEnv base_env = memory_v3::make_v3_codec_env(impl_->base_codec);
    memory_v3::V3CodecEnv       env{
        impl_->write_profile_id,
        impl_->base_codec.write_profile(),
        impl_->profiles,
        impl_->base_codec.rules(),
        record_v3::StreamReadEnv(impl_->profiles, impl_->base_codec.rules())
            .counting_checks(*impl_->base_codec.read_env().check_counter()),
        &impl_->base_codec,
#if defined(NEOGRAPH_PROGRAM_TESTING)
        memory_v3::MemoryV3Codec::default_vouched_planning_for_testing(),
#else
        true,
#endif
        keep_cold_reads && allows_keep(impl_.get()),
        &PostgresV3Codec::allows_keep,
        impl_.get(),
        nullptr,
        impl_->base_codec.kept_scope_options().budget_bytes > 0,
    };
    env.shared_blob_cache            = base_env.shared_blob_cache;
    env.shared_blob_write_memo       = base_env.shared_blob_write_memo;
    env.shared_blob_threshold_bytes  = base_env.shared_blob_threshold_bytes;
    env.enable_shared_blobs          = base_env.enable_shared_blobs;
    env.verify_shared_blobs_uncached = false;
    return env;
}

std::uint64_t PostgresV3Codec::layout_serial() const noexcept {
    return kCodecLayoutSerial;
}

void PostgresV3Codec::reload_profiles() {
    const auto res = exec_v3_metadata_sql(impl_->connection, schema::kSelectCodecProfilesSql);
    reload_profiles_from(res.get());
}

std::uint64_t PostgresV3Codec::longest_frame() const {
    std::uint64_t longest = 0;
    for (const auto& profile : impl_->profiles.profiles()) {
        longest = std::max(longest, profile.restart_frame_k.value_or(0));
    }
    return longest;
}

void PostgresV3Codec::reload_profiles_from(PGresult* answer) {
    record_v3::CodecProfileTable restored = parse_and_verify_codec_profiles(answer, impl_->base_codec.rules());
    // An id held under another definition than the table's now: every kept frame may have been decoded under the old one.
    const auto held = impl_->profiles.profiles();
    const auto now  = restored.profiles();
    for (std::size_t i = 0; i < held.size() && i < now.size(); ++i) {
        if (!(held[i] == now[i])) {
            impl_->base_codec.drop_kept_scopes();
            break;
        }
    }
    impl_->profiles         = std::move(restored);
    impl_->write_profile_id = find_profile_id(impl_->profiles, impl_->base_codec.write_profile());
}

memory_v3::V3CodecEnv PostgresV3Codec::write_env() const {
    if (!impl_->write_profile_id) {
        throw PostgresV3Error(PostgresV3ErrorReason::CodecProfileMismatch,
                              "PostgreSQL v3 codec_profile table does not hold the configured write profile");
    }
    const memory_v3::V3CodecEnv base_env = memory_v3::make_v3_codec_env(impl_->base_codec);
    memory_v3::V3CodecEnv       env{
        *impl_->write_profile_id,
        impl_->base_codec.write_profile(),
        impl_->profiles,
        impl_->base_codec.rules(),
        record_v3::StreamReadEnv(impl_->profiles, impl_->base_codec.rules())
            .counting_checks(*impl_->base_codec.read_env().check_counter()),
        &impl_->base_codec,
#if defined(NEOGRAPH_PROGRAM_TESTING)
        memory_v3::MemoryV3Codec::default_vouched_planning_for_testing(),
#else
        true,
#endif
        false,
        nullptr,
        nullptr,
        nullptr,
        impl_->base_codec.kept_scope_options().budget_bytes > 0,
    };
    env.shared_blob_cache            = base_env.shared_blob_cache;
    env.shared_blob_write_memo       = base_env.shared_blob_write_memo;
    env.shared_blob_threshold_bytes  = base_env.shared_blob_threshold_bytes;
    env.enable_shared_blobs          = base_env.enable_shared_blobs;
    env.verify_shared_blobs_uncached = false;
    return env;
}

std::optional<std::uint64_t> PostgresV3Codec::write_profile_id() const noexcept {
    return impl_->write_profile_id;
}

const record_v3::CodecProfileTable& PostgresV3Codec::profiles() const noexcept {
    return impl_->profiles;
}

std::size_t PostgresV3Codec::kept_budget_bytes() const noexcept {
    return impl_->base_codec.kept_scope_options().budget_bytes;
}

memory_v3::ScopeStats PostgresV3Codec::scope_stats() const noexcept {
    return impl_->base_codec.scope_stats();
}

std::vector<memory_v3::KeptStream> PostgresV3Codec::kept_streams() const {
    return impl_->base_codec.kept_streams();
}

void PostgresV3Codec::drop_kept_scopes() noexcept {
    impl_->base_codec.drop_kept_scopes();
}

}  // namespace neograph::program::detail::postgres_v3
