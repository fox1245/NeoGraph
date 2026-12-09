#include "postgres_v3_gc.h"

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "postgres_pipeline.h"
#include "postgres_v3_error.h"
#include "record_v3_error.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"

#include <postgres_v3_schema_generated.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::detail::postgres_v3 {
namespace {

struct PgGcResultCloser {
    void operator()(PGresult* res) const noexcept {
        if (res) PQclear(res);
    }
};
using PgGcResultPtr = std::unique_ptr<PGresult, PgGcResultCloser>;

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

PgGcResultPtr exec_sql(PGconn* connection, std::string_view sql) {
    const std::string copy(sql);
    detail::note_pg_sync_query(connection);
    PgGcResultPtr res(PQexec(connection, copy.c_str()));
    check_raw_result(connection, res.get(), "PostgreSQL v3 GC SQL");
    return res;
}

PgGcResultPtr exec_params_res(PGconn* connection, std::string_view sql, std::span<const detail::PgParam> params,
                              detail::PgWireFormat result_format = detail::PgWireFormat::Text) {
    auto          res = detail::exec_params_formatted(connection, sql, params, result_format);
    PgGcResultPtr out(res.release());
    check_raw_result(connection, out.get(), "PostgreSQL v3 GC query");
    return out;
}

std::string format_u64(std::uint64_t value, std::string_view field) {
    if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw PostgresV3Error(PostgresV3ErrorReason::IntegerOutOfRange,
                              "PostgreSQL GC " + std::string(field) + " exceeds signed 64-bit range");
    }
    return std::to_string(static_cast<std::int64_t>(value));
}

std::uint64_t parse_text_u64(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0) {
        throw std::runtime_error("PostgreSQL GC read unexpected NULL for " + std::string(field));
    }
    const std::string_view text  = cell_sv(res, row, col);
    std::int64_t           value = 0;
    const auto [ptr, ec]         = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value < 0) {
        throw std::runtime_error("PostgreSQL GC read invalid integer for " + std::string(field));
    }
    return static_cast<std::uint64_t>(value);
}

std::optional<std::uint64_t> parse_text_opt_u64(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0) return std::nullopt;
    return parse_text_u64(res, row, col, field);
}

std::string parse_text_required(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0) {
        throw std::runtime_error("PostgreSQL GC read unexpected NULL text for " + std::string(field));
    }
    return std::string(cell_sv(res, row, col));
}

std::optional<std::string> parse_text_opt(PGresult* res, int row, int col) {
    if (PQgetisnull(res, row, col) != 0) return std::nullopt;
    return std::string(cell_sv(res, row, col));
}

bool parse_text_bool(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0) {
        throw std::runtime_error("PostgreSQL GC read unexpected NULL bool for " + std::string(field));
    }
    const std::string_view v = cell_sv(res, row, col);
    if (v == "t") return true;
    if (v == "f") return false;
    throw std::runtime_error("PostgreSQL GC read unexpected boolean representation for " + std::string(field));
}

std::uint64_t read_binary_u64(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0 || PQfformat(res, col) != static_cast<int>(detail::PgWireFormat::Binary) ||
        PQgetlength(res, row, col) != 8) {
        throw std::runtime_error("PostgreSQL GC read invalid binary int8 for " + std::string(field));
    }
    const auto*   raw = reinterpret_cast<const unsigned char*>(PQgetvalue(res, row, col));
    std::uint64_t val = 0;
    for (int i = 0; i < 8; ++i) {
        val = (val << 8U) | static_cast<std::uint64_t>(raw[i]);
    }
    const auto signed_val = static_cast<std::int64_t>(val);
    if (signed_val < 0) {
        throw std::runtime_error("PostgreSQL GC read negative binary int8 for " + std::string(field));
    }
    return val;
}

std::string read_binary_bytea(PGresult* res, int row, int col, std::string_view field) {
    if (PQgetisnull(res, row, col) != 0 || PQfformat(res, col) != static_cast<int>(detail::PgWireFormat::Binary)) {
        throw std::runtime_error("PostgreSQL GC read invalid binary bytea for " + std::string(field));
    }
    const int   len = PQgetlength(res, row, col);
    const char* ptr = PQgetvalue(res, row, col);
    if (len < 0 || (!ptr && len > 0)) {
        throw std::runtime_error("PostgreSQL GC read corrupt bytea slice for " + std::string(field));
    }
    return std::string(ptr ? ptr : "", static_cast<std::size_t>(len));
}

std::uint64_t parse_cmd_tuples(PGresult* res) {
    const char* raw = PQcmdTuples(res);
    if (!raw || !*raw) return 0;
    const std::string_view sv(raw);
    std::uint64_t          count = 0;
    const auto [ptr, ec]         = std::from_chars(sv.data(), sv.data() + sv.size(), count);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        throw std::runtime_error("PostgreSQL GC failed to parse command tuple count");
    }
    return count;
}

record_v3::StreamKind stream_kind_from_code(std::uint64_t code) {
    const auto* entry = record_v3::find_stream_kind_code(static_cast<std::uint32_t>(code));
    if (!entry || entry->code != code || entry->kind == record_v3::StreamKind::CoreThread) {
        throw std::runtime_error("PostgreSQL GC read unknown stream_kind code");
    }
    return entry->kind;
}

std::uint64_t stream_kind_code(record_v3::StreamKind kind) {
    const auto* entry = record_v3::find_stream_kind(kind);
    if (!entry) {
        throw std::invalid_argument("unknown StreamKind");
    }
    return entry->code;
}

bool has_shared_blob_tables(PGconn* connection) {
    const std::string                    sb(schema::kSharedBlobTableName);
    const std::string                    sbe(schema::kSegmentBlobEdgeTableName);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(sb), detail::PgParam::text(sbe)};
    const auto res = exec_params_res(connection, schema::kSelectV3HeaderAndProfilePresenceSql, params);
    return PQntuples(res.get()) == 1 && PQnfields(res.get()) == 2 &&
           parse_text_bool(res.get(), 0, 0, "shared_blob.exists") &&
           parse_text_bool(res.get(), 0, 1, "segment_blob_edge.exists");
}

std::uint64_t sweep_unreferenced_shared_blobs(PGconn* connection, std::uint64_t owner_ord) {
    if (!has_shared_blob_tables(connection)) {
        return 0;
    }
    const std::string                    owner_s = format_u64(owner_ord, "owner_ordinal");
    const std::array<detail::PgParam, 1> sel_params{detail::PgParam::text(owner_s)};
    const auto cand_res = exec_params_res(
        connection, schema::kSelectUnreferencedSharedBlobDigestsSql, sel_params, detail::PgWireFormat::Binary);
    const int n_cands = PQntuples(cand_res.get());
    if (n_cands <= 0) {
        return 0;
    }
    std::vector<std::string> digests;
    digests.reserve(static_cast<std::size_t>(n_cands));
    for (int r = 0; r < n_cands; ++r) {
        digests.push_back(read_binary_bytea(cand_res.get(), r, 0, "shared_blob.digest"));
    }

    std::uint64_t deleted_blobs = 0;
    for (const std::string& digest : digests) {
        (void)exec_sql(connection, schema::kSavepointGcBlobDeleteSql);
        const std::array<detail::PgParam, 2> del_params{detail::PgParam::text(owner_s), detail::PgParam::binary(digest)};
        auto          raw = detail::exec_params_formatted(connection, schema::kDeleteSharedBlobIfUnreferencedSql, del_params);
        PgGcResultPtr res(raw.release());
        if (!res) {
            const char* detail = PQerrorMessage(connection);
            throw std::runtime_error(std::string("PostgreSQL v3 GC shared_blob delete: ") +
                                     (detail && *detail ? detail : "null result"));
        }
        if (PQresultStatus(res.get()) == PGRES_COMMAND_OK) {
            deleted_blobs += parse_cmd_tuples(res.get());
            (void)exec_sql(connection, schema::kReleaseSavepointGcBlobDeleteSql);
            continue;
        }
        const char*            raw_state = PQresultErrorField(res.get(), PG_DIAG_SQLSTATE);
        const std::string_view sqlstate  = raw_state ? std::string_view(raw_state) : std::string_view{};
        if (sqlstate == schema::kForeignKeyViolationSqlState) {
            // Concurrent writer acquired FOR KEY SHARE and committed a referencing segment_blob_edge; rollback subtx only.
            (void)exec_sql(connection, schema::kRollbackToSavepointGcBlobDeleteSql);
            (void)exec_sql(connection, schema::kReleaseSavepointGcBlobDeleteSql);
            continue;
        }
        const char* detail = PQresultErrorMessage(res.get());
        throw PostgresV3StatementError(std::string("PostgreSQL v3 GC shared_blob delete failed: ") +
                                           (detail && *detail ? detail : "command failed"),
                                       std::string(sqlstate));
    }
    return deleted_blobs;
}

class PgGcTxGuard final {
public:
    PgGcTxGuard(PGconn* connection, std::string_view begin_sql)
        : connection_(connection), reset_scope_(connection) {
        (void)exec_sql(connection_, begin_sql);
        active_ = true;
    }

    ~PgGcTxGuard() {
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
            PgGcResultPtr res(PQexec(connection_, rb.c_str()));
            (void)res;
        }
        if (PQstatus(connection_) != CONNECTION_OK || PQtransactionStatus(connection_) != PQTRANS_IDLE ||
            PQisnonblocking(connection_) != 0) {
            detail::reset_pg_connection(connection_);
        }
    }

    PgGcTxGuard(const PgGcTxGuard&)            = delete;
    PgGcTxGuard& operator=(const PgGcTxGuard&) = delete;

    void commit() {
        if (!active_) return;
        if (reset_scope_.was_reset()) {
            throw std::runtime_error("PostgreSQL GC transaction connection was reset before commit");
        }
        const auto res = exec_sql(connection_, schema::kCommitSql);
        const char* tag = PQcmdStatus(res.get());
        if (!tag || std::string_view(tag) != "COMMIT") {
            throw std::runtime_error("PostgreSQL GC transaction did not commit");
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

void require_idle_gc_connection(PGconn* connection) {
    if (!connection) {
        throw std::invalid_argument("run_postgres_v3_gc requires a non-null PGconn");
    }
    if (PQstatus(connection) != CONNECTION_OK) {
        const char* msg = PQerrorMessage(connection);
        throw std::runtime_error(std::string("PostgreSQL v3 GC connection is not ready: ") + (msg ? msg : ""));
    }
#ifdef LIBPQ_HAS_PIPELINING
    if (PQpipelineStatus(connection) != PQ_PIPELINE_OFF) {
        throw std::runtime_error("PostgreSQL v3 GC requires pipeline mode to be off");
    }
#endif
    if (PQtransactionStatus(connection) != PQTRANS_IDLE) {
        throw PostgresV3Error(PostgresV3ErrorReason::TransactionAlreadyActive,
                              "PostgreSQL v3 GC requires an idle connection");
    }
}

void acquire_owner_xact_lock(PGconn* connection, std::string_view owner_scope) {
    const std::string                    scope(owner_scope);
    const std::array<detail::PgParam, 1> params{detail::PgParam::text(scope)};
    (void)exec_params_res(connection, schema::kLockOwnerTransactionSql, params);
}

std::optional<std::uint64_t> find_owner_ordinal(PGconn* connection, std::string_view owner_scope) {
    if (owner_scope.size() > schema::kMaxParamBytes || owner_scope.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }
    const std::string                    scope(owner_scope);
    const std::array<detail::PgParam, 1> params{detail::PgParam::text(scope)};
    const auto res = exec_params_res(connection, schema::kSelectOwnerOrdinalByScopeSql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return parse_text_u64(res.get(), 0, 0, "owner.ordinal");
}

std::optional<memory_v3::GcState> query_gc_state(PGconn* connection, std::uint64_t owner_ord, bool for_update) {
    const std::string                    owner_s = format_u64(owner_ord, "owner_ordinal");
    const std::array<detail::PgParam, 1> params{detail::PgParam::text(owner_s)};
    const std::string_view               sql = for_update ? schema::kSelectGcStateForUpdateSql : schema::kSelectGcStateSql;
    const auto                           res = exec_params_res(connection, sql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return memory_v3::GcState{
        parse_text_u64(res.get(), 0, 0, "gc_state.gc_epoch"),
        parse_text_u64(res.get(), 0, 1, "gc_state.edges_checked") != 0,
    };
}

bool owner_has_live_v2(PGconn* connection, std::uint64_t owner_ord, const PostgresV3GcHooks& hooks) {
    {
        const auto hdr = exec_sql(connection, schema::kSelectStoreHeaderSql);
        if (PQntuples(hdr.get()) != 1) {
            return true;
        }
        const std::uint64_t wf = parse_text_u64(hdr.get(), 0, 2, "store_header.write_format");
        if (wf != static_cast<std::uint64_t>(schema::kV3WriteFormat)) {
            return true;
        }
    }
    {
        const std::string                    owner_s = format_u64(owner_ord, "owner_ordinal");
        const std::array<detail::PgParam, 1> params{detail::PgParam::text(owner_s)};
        const auto                           fv2 = exec_params_res(connection, schema::kSelectOwnerHasFromV2Sql, params);
        if (PQntuples(fv2.get()) != 1 || parse_text_bool(fv2.get(), 0, 0, "owner_has_from_v2")) {
            return true;
        }
    }
    {
        const auto pres = exec_sql(connection, schema::kSelectV2HeadTablesPresenceSql);
        if (PQntuples(pres.get()) != 1 || PQnfields(pres.get()) != 3) {
            return true;
        }
        const std::array<std::string_view, 3> queries{
            schema::kSelectAnyV2RunHeadSql,
            schema::kSelectAnyV2LineageHeadSql,
            schema::kSelectAnyV2RelationHeadSql,
        };
        for (int col = 0; col < 3; ++col) {
            if (!parse_text_bool(pres.get(), 0, col, "v2_table_present")) continue;
            const auto any_res = exec_sql(connection, queries[static_cast<std::size_t>(col)]);
            if (PQntuples(any_res.get()) != 1 || parse_text_bool(any_res.get(), 0, 0, "any_v2_head")) {
                return true;
            }
        }
    }
    if (hooks.live_v2_writer_check && hooks.live_v2_writer_check(connection)) {
        return true;
    }
    return false;
}

struct ScannedGenRow {
    std::uint64_t                lineage    = 0;
    std::uint64_t                generation = 0;
    memory_v3::GenerationLocator locator;
};

struct ScannedChildRow {
    std::uint64_t parent   = 0;
    std::uint64_t child    = 0;
    std::uint64_t sequence = 0;
};

struct OwnerScan {
    std::vector<memory_v3::GcSegmentSnapshot>              segments;
    std::set<record_v3::SegmentKey>                        dur_set;
    std::set<memory_v3::SegmentEdge, memory_v3::V3KeyLess> edges;
    std::vector<record_v3::SegmentKey>                     live_roots;
    std::map<std::string, std::uint64_t, std::less<>>      run_id_to_ord;
    std::map<std::uint64_t, memory_v3::RunRef>             live_run_refs;
    std::map<std::uint64_t, std::uint64_t>                 max_run_seq;
    std::vector<ScannedGenRow>                             generations;
    std::vector<ScannedChildRow>                           children;
    bool                                                   has_corrupt_metadata = false;
};

OwnerScan scan_owner_state(PGconn* connection, std::uint64_t owner_ord) {
    OwnerScan                            out;
    const std::string                    owner_s = format_u64(owner_ord, "owner_ordinal");
    const std::array<detail::PgParam, 1> owner_params{detail::PgParam::text(owner_s)};

    std::map<std::uint64_t, std::vector<std::uint64_t>> run_seqs;
    std::map<std::uint64_t, std::vector<std::uint64_t>> lin_seqs;
    std::map<std::uint64_t, std::vector<std::uint64_t>> rel_seqs;

    const auto scan_seg_table = [&](std::string_view sql, record_v3::StreamKind kind, auto& seq_index) {
        const auto res  = exec_params_res(connection, sql, owner_params, detail::PgWireFormat::Binary);
        const int  rows = PQntuples(res.get());
        for (int r = 0; r < rows; ++r) {
            const std::uint64_t         subject = read_binary_u64(res.get(), r, 0, "segment.subject");
            const std::uint64_t         seq     = read_binary_u64(res.get(), r, 1, "segment.sequence");
            const std::string           hdr     = read_binary_bytea(res.get(), r, 2, "segment.header");
            const record_v3::SegmentKey key{kind, subject, seq};

            std::uint64_t frame_start = seq;
            try {
                const record_v3::SegmentHeader decoded_hdr = record_v3::decode_segment_header(hdr);
                frame_start = decoded_hdr.index_in_frame < seq ? (seq - decoded_hdr.index_in_frame) : seq;
            } catch (...) {
                out.live_roots.push_back(key);
                out.has_corrupt_metadata = true;
            }

            std::vector<record_v3::TransactionPeer> peers;
            if (PQgetisnull(res.get(), r, 3) == 0) {
                try {
                    peers = record_v3::decode_transaction_peers(read_binary_bytea(res.get(), r, 3, "segment.peers"));
                } catch (...) {
                    out.live_roots.push_back(key);
                    out.has_corrupt_metadata = true;
                }
            }
            out.segments.push_back(memory_v3::GcSegmentSnapshot{key, frame_start, std::move(peers)});
            out.dur_set.insert(key);
            if (kind == record_v3::StreamKind::Run) {
                auto& m = out.max_run_seq[subject];
                m       = std::max(m, seq);
            }
            seq_index[subject].push_back(seq);
        }
    };
    scan_seg_table(schema::kSelectOwnerRunSegmentsSql, record_v3::StreamKind::Run, run_seqs);
    scan_seg_table(schema::kSelectOwnerLineageSegmentsSql, record_v3::StreamKind::Lineage, lin_seqs);
    scan_seg_table(schema::kSelectOwnerRelationSegmentsSql, record_v3::StreamKind::Relation, rel_seqs);

    {
        const auto res  = exec_params_res(connection, schema::kSelectSegmentEdgesByOwnerSql, owner_params);
        const int  rows = PQntuples(res.get());
        for (int r = 0; r < rows; ++r) {
            const std::uint64_t ek = parse_text_u64(res.get(), r, 6, "segment_edge.edge_kind");
            if (ek < 1 || ek > 3) {
                throw std::runtime_error("PostgreSQL GC read invalid segment_edge.edge_kind");
            }
            out.edges.insert(memory_v3::SegmentEdge{
                owner_ord,
                record_v3::SegmentKey{
                    stream_kind_from_code(parse_text_u64(res.get(), r, 0, "segment_edge.src_stream_kind")),
                    parse_text_u64(res.get(), r, 1, "segment_edge.src_subject_ordinal"),
                    parse_text_u64(res.get(), r, 2, "segment_edge.src_sequence"),
                },
                record_v3::SegmentKey{
                    stream_kind_from_code(parse_text_u64(res.get(), r, 3, "segment_edge.dst_stream_kind")),
                    parse_text_u64(res.get(), r, 4, "segment_edge.dst_subject_ordinal"),
                    parse_text_u64(res.get(), r, 5, "segment_edge.dst_sequence"),
                },
                static_cast<memory_v3::EdgeKind>(ek),
            });
        }
    }

    const auto root_prefix = [&](record_v3::StreamKind kind, std::uint64_t subject, std::uint64_t limit,
                                 const std::map<std::uint64_t, std::vector<std::uint64_t>>& seq_map) {
        const auto it = seq_map.find(subject);
        if (it == seq_map.end()) return;
        for (const std::uint64_t s : it->second) {
            if (s <= limit) {
                out.live_roots.push_back(record_v3::SegmentKey{kind, subject, s});
            }
        }
    };

    {
        const auto res  = exec_params_res(connection, schema::kSelectOwnerRunRefsSql, owner_params);
        const int  rows = PQntuples(res.get());
        for (int r = 0; r < rows; ++r) {
            const std::string   run_id   = parse_text_required(res.get(), r, 0, "run.run_id");
            const std::uint64_t run_ord  = parse_text_u64(res.get(), r, 1, "run_ref.run_ordinal");
            const std::uint64_t seq      = parse_text_u64(res.get(), r, 2, "run_ref.sequence");
            const auto          lease_sq = parse_text_opt_u64(res.get(), r, 6, "run_ref.lease_segment_sequence");
            const auto          cmd_sq   = parse_text_opt_u64(res.get(), r, 7, "run_ref.latest_command_sequence");
            memory_v3::RunRef   rr;
            rr.sequence                = seq;
            rr.fence                   = parse_text_u64(res.get(), r, 3, "run_ref.fence");
            rr.head_id                 = parse_text_required(res.get(), r, 4, "run_ref.head_id");
            rr.lease_id                = parse_text_opt(res.get(), r, 5);
            rr.lease_segment_sequence  = lease_sq;
            rr.latest_command_sequence = cmd_sq;
            rr.from_v2                 = parse_text_u64(res.get(), r, 8, "run_ref.from_v2") != 0;
            out.run_id_to_ord.emplace(run_id, run_ord);
            out.live_run_refs.emplace(run_ord, rr);

            root_prefix(record_v3::StreamKind::Run, run_ord, seq, run_seqs);
            if (lease_sq) out.live_roots.push_back(record_v3::SegmentKey{record_v3::StreamKind::Run, run_ord, *lease_sq});
            if (cmd_sq) out.live_roots.push_back(record_v3::SegmentKey{record_v3::StreamKind::Run, run_ord, *cmd_sq});
        }
    }
    {
        const auto res  = exec_params_res(connection, schema::kSelectOwnerLineageRefsSql, owner_params);
        const int  rows = PQntuples(res.get());
        for (int r = 0; r < rows; ++r) {
            root_prefix(record_v3::StreamKind::Lineage, parse_text_u64(res.get(), r, 1, "lineage_ref.lineage_ordinal"),
                        parse_text_u64(res.get(), r, 2, "lineage_ref.sequence"), lin_seqs);
        }
    }
    {
        const auto res  = exec_params_res(connection, schema::kSelectOwnerRelationRefsSql, owner_params);
        const int  rows = PQntuples(res.get());
        for (int r = 0; r < rows; ++r) {
            root_prefix(record_v3::StreamKind::Relation,
                        parse_text_u64(res.get(), r, 1, "relation_ref.parent_run_ordinal"),
                        parse_text_u64(res.get(), r, 2, "relation_ref.sequence"), rel_seqs);
        }
    }

    const auto scan_digest_roots = [&](std::string_view sql) {
        const auto res  = exec_params_res(connection, sql, owner_params);
        const int  rows = PQntuples(res.get());
        for (int r = 0; r < rows; ++r) {
            out.live_roots.push_back(record_v3::SegmentKey{
                record_v3::StreamKind::Run,
                parse_text_u64(res.get(), r, 0, "index.run_ordinal"),
                parse_text_u64(res.get(), r, 1, "index.sequence"),
            });
        }
    };
    scan_digest_roots(schema::kSelectOwnerEffectIndexesSql);
    scan_digest_roots(schema::kSelectOwnerCapsuleIndexesSql);
    scan_digest_roots(schema::kSelectOwnerSynthesisIndexesSql);

    {
        const auto res  = exec_params_res(connection, schema::kSelectOwnerGenerationIndexesSql, owner_params);
        const int  rows = PQntuples(res.get());
        for (int r = 0; r < rows; ++r) {
            ScannedGenRow row;
            row.lineage                          = parse_text_u64(res.get(), r, 0, "generation.lineage_ordinal");
            row.generation                       = parse_text_u64(res.get(), r, 1, "generation.generation_ordinal");
            row.locator.lineage_segment_sequence = parse_text_u64(res.get(), r, 2, "generation.lineage_seg_seq");
            row.locator.run_ordinal              = parse_text_u64(res.get(), r, 3, "generation.run_ordinal");
            row.locator.run_segment_sequence     = parse_text_u64(res.get(), r, 4, "generation.run_seg_seq");
            out.live_roots.push_back(record_v3::SegmentKey{record_v3::StreamKind::Lineage, row.lineage,
                                                           row.locator.lineage_segment_sequence});
            out.live_roots.push_back(record_v3::SegmentKey{record_v3::StreamKind::Run, row.locator.run_ordinal,
                                                           row.locator.run_segment_sequence});
            out.generations.push_back(row);
        }
    }
    {
        const auto res  = exec_params_res(connection, schema::kSelectOwnerChildIndexesSql, owner_params);
        const int  rows = PQntuples(res.get());
        for (int r = 0; r < rows; ++r) {
            ScannedChildRow row{
                parse_text_u64(res.get(), r, 0, "child_index.parent_run_ordinal"),
                parse_text_u64(res.get(), r, 1, "child_index.child_run_ordinal"),
                parse_text_u64(res.get(), r, 2, "child_index.sequence"),
            };
            out.live_roots.push_back(record_v3::SegmentKey{record_v3::StreamKind::Relation, row.parent, row.sequence});
            out.children.push_back(row);
        }
    }
    return out;
}

void exec_owner_subject_delete(PGconn* connection, std::string_view sql, std::uint64_t owner_ord,
                               std::uint64_t subject_ord) {
    const std::string                    p1 = format_u64(owner_ord, "owner_ordinal");
    const std::string                    p2 = format_u64(subject_ord, "subject_ordinal");
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};
    (void)exec_params_res(connection, sql, params);
}

void exec_delete_reencoded_stream(PGconn* connection, std::uint64_t owner_ord, record_v3::StreamKind kind,
                                  std::uint64_t subject_ord) {
    const std::string                    p1 = format_u64(owner_ord, "owner_ordinal");
    const std::string                    p2 = format_u64(stream_kind_code(kind), "stream_kind");
    const std::string                    p3 = format_u64(subject_ord, "subject_ordinal");
    const std::array<detail::PgParam, 3> params{
        detail::PgParam::text(p1),
        detail::PgParam::text(p2),
        detail::PgParam::text(p3),
    };
    (void)exec_params_res(connection, schema::kDeleteReencodedStreamSql, params);
}

std::optional<std::uint64_t> find_run_ordinal(PGconn* connection, std::uint64_t owner_ord, std::string_view run_id) {
    if (run_id.size() > schema::kMaxParamBytes || run_id.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }
    const std::string                    p1 = format_u64(owner_ord, "owner_ordinal");
    const std::string                    p2(run_id);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};
    const auto res = exec_params_res(connection, schema::kSelectRunOrdinalByIdSql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return parse_text_u64(res.get(), 0, 0, "run.ordinal");
}

std::optional<std::uint64_t> find_lineage_ordinal(PGconn* connection, std::uint64_t owner_ord,
                                                  std::string_view lineage_id) {
    if (lineage_id.size() > schema::kMaxParamBytes || lineage_id.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }
    const std::string                    p1 = format_u64(owner_ord, "owner_ordinal");
    const std::string                    p2(lineage_id);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(p1), detail::PgParam::text(p2)};
    const auto res = exec_params_res(connection, schema::kSelectLineageOrdinalByIdSql, params);
    if (PQntuples(res.get()) == 0) return std::nullopt;
    return parse_text_u64(res.get(), 0, 0, "lineage.ordinal");
}

struct EdgeBindStorage {
    std::array<std::string, 8>            req;
    std::array<std::optional<std::string>, 6> opt;
    std::vector<detail::PgParam>          params;

    static EdgeBindStorage from_edge(const memory_v3::SegmentEdge& edge) {
        EdgeBindStorage s;
        s.req[0] = format_u64(edge.owner, "edge.owner_ordinal");
        s.req[1] = format_u64(stream_kind_code(edge.src.kind), "edge.src_stream_kind");
        s.req[2] = format_u64(edge.src.subject, "edge.src_subject_ordinal");
        s.req[3] = format_u64(edge.src.sequence, "edge.src_sequence");
        s.req[4] = format_u64(stream_kind_code(edge.dst.kind), "edge.dst_stream_kind");
        s.req[5] = format_u64(edge.dst.subject, "edge.dst_subject_ordinal");
        s.req[6] = format_u64(edge.dst.sequence, "edge.dst_sequence");
        s.req[7] = format_u64(static_cast<std::uint64_t>(edge.kind), "edge.edge_kind");

        const std::string subj_s = format_u64(edge.dst.subject, "edge.dst_subject_ordinal");
        const std::string seq_s  = format_u64(edge.dst.sequence, "edge.dst_sequence");
        if (edge.dst.kind == record_v3::StreamKind::Run) {
            s.opt[0] = subj_s;
            s.opt[1] = seq_s;
        } else if (edge.dst.kind == record_v3::StreamKind::Relation) {
            s.opt[2] = subj_s;
            s.opt[3] = seq_s;
        } else if (edge.dst.kind == record_v3::StreamKind::Lineage) {
            s.opt[4] = subj_s;
            s.opt[5] = seq_s;
        }
        return s;
    }

    std::span<const detail::PgParam> build_params() {
        params.clear();
        params.reserve(14);
        for (const auto& v : req) params.push_back(detail::PgParam::text(v));
        for (const auto& v : opt) params.push_back(v ? detail::PgParam::text(*v) : detail::PgParam::null());
        return params;
    }
};

std::optional<std::uint64_t> backfill_owner_edges(PGconn* connection, PostgresV3Codec& codec, std::uint64_t owner_ord,
                                                  bool use_pipeline) {
    codec.reload_profiles();
    const OwnerScan scan = scan_owner_state(connection, owner_ord);
    if (scan.has_corrupt_metadata) {
        return std::nullopt;
    }

    std::set<memory_v3::SegmentEdge, memory_v3::V3KeyLess> to_insert;
    const auto maybe_add = [&](const record_v3::SegmentKey& src, const record_v3::SegmentKey& dst,
                               memory_v3::EdgeKind kind) {
        if (src == dst || scan.dur_set.count(src) == 0 || scan.dur_set.count(dst) == 0) {
            return;
        }
        const memory_v3::SegmentEdge edge{owner_ord, src, dst, kind};
        if (scan.edges.count(edge) == 0) {
            to_insert.insert(edge);
        }
    };
    const auto resolve_run_seq = [&](std::uint64_t run_ord) -> std::optional<std::uint64_t> {
        if (const auto it = scan.live_run_refs.find(run_ord); it != scan.live_run_refs.end()) {
            return it->second.sequence;
        }
        if (const auto it = scan.max_run_seq.find(run_ord); it != scan.max_run_seq.end()) {
            return it->second;
        }
        return std::nullopt;
    };

    std::map<memory_v3::StreamId, std::vector<const memory_v3::GcSegmentSnapshot*>> by_stream;
    for (const auto& seg : scan.segments) {
        by_stream[memory_v3::StreamId{seg.key.kind, seg.key.subject}].push_back(&seg);
    }
    for (auto& [sid, ptrs] : by_stream) {
        std::sort(ptrs.begin(), ptrs.end(),
                  [](const auto* a, const auto* b) { return a->key.sequence < b->key.sequence; });
        const std::uint64_t first_seq = ptrs.front()->key.sequence;
        for (const auto* seg : ptrs) {
            const std::uint64_t seq = seg->key.sequence;
            if (seg->frame_start < seq && seq > 1) {
                maybe_add(seg->key, record_v3::SegmentKey{sid.kind, sid.subject, seq - 1},
                          memory_v3::EdgeKind::FramePrefix);
            } else if (seg->frame_start == seq && seq > first_seq) {
                maybe_add(seg->key, record_v3::SegmentKey{sid.kind, sid.subject, first_seq},
                          memory_v3::EdgeKind::FramePrefix);
            }
            for (const record_v3::TransactionPeer& peer : seg->peers) {
                maybe_add(seg->key, record_v3::SegmentKey{peer.kind, peer.subject, peer.sequence},
                          memory_v3::EdgeKind::TransactionPeer);
            }
        }
    }

    std::map<std::pair<std::uint64_t, std::uint64_t>, memory_v3::GenerationLocator> gen_map;
    for (const auto& g : scan.generations) {
        gen_map[{g.lineage, g.generation}] = g.locator;
    }
    for (const auto& g : scan.generations) {
        if (g.generation <= 1) continue;
        const auto prev = gen_map.find({g.lineage, g.generation - 1});
        if (prev == gen_map.end()) continue;
        const record_v3::SegmentKey cur_lin{record_v3::StreamKind::Lineage, g.lineage,
                                            g.locator.lineage_segment_sequence};
        const record_v3::SegmentKey cur_run{record_v3::StreamKind::Run, g.locator.run_ordinal,
                                            g.locator.run_segment_sequence};
        const record_v3::SegmentKey prev_lin{record_v3::StreamKind::Lineage, g.lineage,
                                             prev->second.lineage_segment_sequence};
        const record_v3::SegmentKey prev_run{record_v3::StreamKind::Run, prev->second.run_ordinal,
                                             prev->second.run_segment_sequence};
        maybe_add(cur_lin, prev_lin, memory_v3::EdgeKind::CrossTxRef);
        maybe_add(cur_run, prev_lin, memory_v3::EdgeKind::CrossTxRef);
        maybe_add(cur_run, prev_run, memory_v3::EdgeKind::CrossTxRef);
    }

    for (const auto& c : scan.children) {
        const record_v3::SegmentKey rel_key{record_v3::StreamKind::Relation, c.parent, c.sequence};
        if (const auto pseq = resolve_run_seq(c.parent)) {
            maybe_add(rel_key, record_v3::SegmentKey{record_v3::StreamKind::Run, c.parent, *pseq},
                      memory_v3::EdgeKind::CrossTxRef);
        }
        if (const auto cseq = resolve_run_seq(c.child)) {
            maybe_add(rel_key, record_v3::SegmentKey{record_v3::StreamKind::Run, c.child, *cseq},
                      memory_v3::EdgeKind::CrossTxRef);
        }
    }

    std::map<std::string, std::optional<std::uint64_t>, std::less<>> resolved_run_ordinals;
    const auto resolve_run_ordinal = [&](std::string_view rid) -> std::optional<std::uint64_t> {
        if (const auto it = scan.run_id_to_ord.find(rid); it != scan.run_id_to_ord.end()) {
            return it->second;
        }
        if (const auto it = resolved_run_ordinals.find(rid); it != resolved_run_ordinals.end()) {
            return it->second;
        }
        const std::optional<std::uint64_t> ord = find_run_ordinal(connection, owner_ord, rid);
        resolved_run_ordinals.emplace(std::string(rid), ord);
        return ord;
    };

    const PostgresLayoutSource    source(connection, 0, use_pipeline);
    const memory_v3::V3CodecEnv read_env      = codec.read_env(false);
    bool                        decode_failed = false;
    memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
        for (const auto& seg : scan.segments) {
            if (seg.key.kind != record_v3::StreamKind::Run) continue;
            try {
                const memory_v3::RunSegmentContent content = memory_v3::read_v3_run_segment_for_backfill(
                    scoped_layout, read_env, seg.key.subject, seg.key.sequence);
                const auto add_target_run = [&](const std::optional<std::string>& target_id) {
                    if (!target_id || target_id->empty()) return;
                    const auto target_ord = resolve_run_ordinal(*target_id);
                    if (!target_ord || *target_ord == seg.key.subject) return;
                    const auto target_seq = resolve_run_seq(*target_ord);
                    if (!target_seq) return;
                    maybe_add(seg.key,
                              record_v3::SegmentKey{record_v3::StreamKind::Run, *target_ord, *target_seq},
                              memory_v3::EdgeKind::CrossTxRef);
                };
                add_target_run(content.run().fork_source_run_id());
                if (content.publication) {
                    if (content.publication->recorded_replay_source) {
                        add_target_run(content.publication->recorded_replay_source->run_id);
                    }
                    if (const auto& gen = content.publication->run_generation) {
                        if (const auto rep = gen->replacement_receipt()) add_target_run(rep->source_run_id());
                        if (const auto gm = gen->graph_migration_receipt())
                            add_target_run(gm->capsule().source_run_id());
                        if (const auto rst = gen->runtime_state_transfer_receipt())
                            add_target_run(rst->source_run_id());
                    }
                }
            } catch (const PostgresV3StatementError&) {
                throw;
            } catch (const record_v3::RecordV3Error&) {
                decode_failed = true;
                break;
            } catch (const memory_v3::StoredSegmentCorrupt&) {
                decode_failed = true;
                break;
            } catch (const PostgresV3Error& err) {
                if (err.reason() == PostgresV3ErrorReason::CodecProfileMismatch ||
                    err.reason() == PostgresV3ErrorReason::CorruptStoreHeader) {
                    decode_failed = true;
                    break;
                }
                throw;
            } catch (const std::invalid_argument&) {
                decode_failed = true;
                break;
            }
        }
    });
    if (decode_failed) {
        return std::nullopt;
    }

    const std::string owner_s = format_u64(owner_ord, "owner_ordinal");
    const std::string zero_s  = "0";
    const std::string one_s   = "1";

    std::vector<EdgeBindStorage> edge_binds;
    edge_binds.reserve(to_insert.size());
    for (const memory_v3::SegmentEdge& edge : to_insert) {
        edge_binds.push_back(EdgeBindStorage::from_edge(edge));
    }

#ifdef LIBPQ_HAS_PIPELINING
    if (use_pipeline && detail::pipeline_mode_supported()) {
        std::vector<detail::PipelineResult> results;
        {
            detail::PgPipeline pipeline(connection);
            const std::array<detail::PgParam, 3> gs_params{
                detail::PgParam::text(owner_s), detail::PgParam::text(zero_s), detail::PgParam::text(zero_s)};
            pipeline.send(schema::kInsertGcStateIfAbsentSql, gs_params);
            for (EdgeBindStorage& eb : edge_binds) {
                pipeline.send(schema::kInsertSegmentEdgeSql, eb.build_params());
            }
            const std::array<detail::PgParam, 2> upd_params{detail::PgParam::text(owner_s),
                                                            detail::PgParam::text(one_s)};
            pipeline.send(schema::kSetGcEdgesCheckedSql, upd_params);
            results = pipeline.finish();
        }
        const std::size_t expected = 2u + edge_binds.size();
        if (results.size() != expected) {
            throw std::runtime_error("PostgreSQL GC edge backfill returned unexpected pipeline count");
        }
        for (const auto& res : results) {
            check_raw_result(connection, res.get(), "PostgreSQL GC edge backfill");
        }
        if (parse_cmd_tuples(results.back().get()) != 1u) {
            throw std::runtime_error("PostgreSQL GC failed to set edges_checked=1");
        }
        return to_insert.size();
    }
#else
    (void)use_pipeline;
#endif

    {
        const std::array<detail::PgParam, 3> gs_params{
            detail::PgParam::text(owner_s), detail::PgParam::text(zero_s), detail::PgParam::text(zero_s)};
        (void)exec_params_res(connection, schema::kInsertGcStateIfAbsentSql, gs_params);
    }
    for (EdgeBindStorage& eb : edge_binds) {
        (void)exec_params_res(connection, schema::kInsertSegmentEdgeSql, eb.build_params());
    }
    {
        const std::array<detail::PgParam, 2> upd_params{detail::PgParam::text(owner_s), detail::PgParam::text(one_s)};
        const auto                           upd = exec_params_res(connection, schema::kSetGcEdgesCheckedSql, upd_params);
        if (parse_cmd_tuples(upd.get()) != 1u) {
            throw std::runtime_error("PostgreSQL GC failed to set edges_checked=1");
        }
    }
    return to_insert.size();
}

}  // namespace

ProgramTransitionGcResult run_postgres_v3_gc(PGconn*                           connection,
                                             PostgresV3Codec&                  codec,
                                             std::string_view                  owner_scope,
                                             const ProgramTransitionGcOptions& options,
                                             const PostgresV3GcHooks&          hooks,
                                             bool                              use_pipeline,
                                             bool*                             out_mutated_state,
                                             const std::function<void()>&      on_mutated) {
    if (out_mutated_state) *out_mutated_state = false;
    require_idle_gc_connection(connection);
    enable_v3_prepared_statements(connection);

    ProgramTransitionGcResult result;
    if (owner_scope.empty()) {
        result.status = ProgramTransitionGcStatus::NothingToCollect;
        return result;
    }

    std::uint64_t owner_ord = 0;
    std::uint64_t my_epoch  = 0;
    bool          mutated   = false;

    // -----------------------------------------------------------------------------------------------------------------
    // Tx 1 (READ COMMITTED + owner xact lock): live-v2 gate, edge-checked gate/backfill, retirements, fence bump.
    // -----------------------------------------------------------------------------------------------------------------
    {
        PgGcTxGuard tx1(connection, schema::kBeginReadCommittedSql);
        try {
            acquire_owner_xact_lock(connection, owner_scope);

            const auto maybe_owner = find_owner_ordinal(connection, owner_scope);
            if (!maybe_owner) {
                tx1.rollback();
                result.status = ProgramTransitionGcStatus::NothingToCollect;
                return result;
            }
            owner_ord = *maybe_owner;

            auto gs_before = query_gc_state(connection, owner_ord, true);
            if (owner_has_live_v2(connection, owner_ord, hooks)) {
                tx1.rollback();
                result.status   = ProgramTransitionGcStatus::BlockedByLegacyWriter;
                result.gc_epoch = gs_before ? gs_before->gc_epoch : 0;
                result.detail   = "GC blocked by live v2 writer or unpromoted from_v2 stream";
                return result;
            }

            if (!gs_before || !gs_before->edges_checked) {
                if (!options.backfill_missing_edges) {
                    tx1.rollback();
                    result.status   = ProgramTransitionGcStatus::BlockedByUncheckedEdges;
                    result.gc_epoch = gs_before ? gs_before->gc_epoch : 0;
                    result.detail   = "GC blocked until owner segment edges are checked or backfilled";
                    return result;
                }
                const auto backfilled = backfill_owner_edges(connection, codec, owner_ord, use_pipeline);
                if (!backfilled.has_value()) {
                    tx1.rollback();
                    result.status   = ProgramTransitionGcStatus::BlockedByUncheckedEdges;
                    result.gc_epoch = gs_before ? gs_before->gc_epoch : 0;
                    result.detail   = "GC blocked until owner segment edges can be safely backfilled";
                    return result;
                }
                result.backfilled_edges = *backfilled;
                mutated                 = true;
                gs_before               = query_gc_state(connection, owner_ord, true);
                if (!gs_before || !gs_before->edges_checked) {
                    throw std::runtime_error("PostgreSQL GC missing checked gc_state row after backfill");
                }
            }

            if (gs_before->gc_epoch >= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                throw PostgresV3Error(PostgresV3ErrorReason::IntegerOutOfRange,
                                      "PostgreSQL GC epoch exceeds signed 64-bit range");
            }

            for (const std::string& rid : options.retire_run_ids) {
                const auto r_ord = find_run_ordinal(connection, owner_ord, rid);
                if (!r_ord) continue;
                exec_owner_subject_delete(connection, schema::kDeleteOwnerRunEffectIndexesSql, owner_ord, *r_ord);
                exec_owner_subject_delete(connection, schema::kDeleteOwnerRunCapsuleIndexesSql, owner_ord, *r_ord);
                exec_owner_subject_delete(connection, schema::kDeleteOwnerRunSynthesisIndexesSql, owner_ord, *r_ord);
                exec_delete_reencoded_stream(connection, owner_ord, record_v3::StreamKind::Run, *r_ord);
                exec_owner_subject_delete(connection, schema::kDeleteRunRefSql, owner_ord, *r_ord);
                mutated = true;
            }
            for (const std::string& lid : options.retire_lineage_ids) {
                const auto l_ord = find_lineage_ordinal(connection, owner_ord, lid);
                if (!l_ord) continue;
                exec_owner_subject_delete(connection, schema::kDeleteOwnerLineageGenerationsSql, owner_ord, *l_ord);
                exec_owner_subject_delete(connection, schema::kDeleteLineageRefSql, owner_ord, *l_ord);
                mutated = true;
            }
            for (const std::string& pid : options.retire_relation_parent_run_ids) {
                const auto p_ord = find_run_ordinal(connection, owner_ord, pid);
                if (!p_ord) continue;
                exec_owner_subject_delete(connection, schema::kDeleteOwnerParentChildIndexesSql, owner_ord, *p_ord);
                exec_delete_reencoded_stream(connection, owner_ord, record_v3::StreamKind::Relation, *p_ord);
                exec_owner_subject_delete(connection, schema::kDeleteRelationRefSql, owner_ord, *p_ord);
                mutated = true;
            }

            {
                const std::string                    owner_s = format_u64(owner_ord, "owner_ordinal");
                const std::array<detail::PgParam, 1> params{detail::PgParam::text(owner_s)};
                const auto                           bump = exec_params_res(connection, schema::kBumpGcEpochSql, params);
                if (PQntuples(bump.get()) != 1) {
                    throw std::runtime_error("PostgreSQL GC failed to bump gc_epoch");
                }
                my_epoch = parse_text_u64(bump.get(), 0, 0, "gc_state.gc_epoch");
            }

            if (mutated && on_mutated) {
                on_mutated();
            }
            tx1.commit();
            if (mutated) {
                if (out_mutated_state) *out_mutated_state = true;
                if (on_mutated) on_mutated();
            }
        } catch (const PostgresV3StatementError& err) {
            if (err.sqlstate() == schema::kSerializationFailureSqlState ||
                err.sqlstate() == schema::kDeadlockDetectedSqlState) {
                tx1.rollback();
                result.status           = ProgramTransitionGcStatus::RetryableConflict;
                result.backfilled_edges = 0;
                result.detail           = "GC Tx 1 aborted due to concurrent lock or serialization conflict";
                return result;
            }
            throw;
        }
    }

    if (hooks.after_fence_before_mark) {
        hooks.after_fence_before_mark(my_epoch);
    }

    // -----------------------------------------------------------------------------------------------------------------
    // Phase 2 (Mark, REPEATABLE READ READ ONLY): lock-free MVCC snapshot reachability closure.
    // -----------------------------------------------------------------------------------------------------------------
    std::set<record_v3::SegmentKey> snap_unreach;
    {
        PgGcTxGuard     tx2(connection, schema::kBeginRepeatableReadOnlySql);
        const OwnerScan mark_scan = scan_owner_state(connection, owner_ord);
        tx2.commit();

        const memory_v3::GcReachabilityResult mark_reach = memory_v3::compute_gc_reachability(
            mark_scan.segments, mark_scan.edges, mark_scan.live_roots, hooks.quarantined_segments);
        for (const record_v3::SegmentKey& k : mark_reach.durable) {
            if (mark_reach.live_reach.count(k) == 0) {
                snap_unreach.insert(k);
            }
        }
    }

    if (hooks.after_mark_before_sweep) {
        hooks.after_mark_before_sweep(my_epoch);
    }

    // -----------------------------------------------------------------------------------------------------------------
    // Tx 3 (READ COMMITTED + owner xact lock): re-verify gates & gc_epoch, fixed-point SafeVictimSet, guarded deletes.
    // -----------------------------------------------------------------------------------------------------------------
    PgGcTxGuard tx3(connection, schema::kBeginReadCommittedSql);
    try {
        acquire_owner_xact_lock(connection, owner_scope);

        const auto sweep_gs = query_gc_state(connection, owner_ord, true);
        if (owner_has_live_v2(connection, owner_ord, hooks)) {
            tx3.rollback();
            result.status   = ProgramTransitionGcStatus::BlockedByLegacyWriter;
            result.gc_epoch = sweep_gs ? sweep_gs->gc_epoch : 0;
            result.detail   = "GC blocked by live v2 writer at sweep";
            return result;
        }
        if (!sweep_gs || !sweep_gs->edges_checked || sweep_gs->gc_epoch != my_epoch ||
            hooks.force_stale_epoch_on_sweep) {
            tx3.rollback();
            result.status   = ProgramTransitionGcStatus::RetryableConflict;
            result.gc_epoch = sweep_gs ? sweep_gs->gc_epoch : 0;
            result.detail   = "GC epoch or edge state changed between mark and sweep";
            return result;
        }

        const OwnerScan                 sweep_scan = scan_owner_state(connection, owner_ord);
        std::set<record_v3::SegmentKey> cands;
        for (const auto& seg : sweep_scan.segments) {
            if (snap_unreach.count(seg.key) != 0) {
                cands.insert(seg.key);
            }
        }
        if (cands.empty()) {
            const std::uint64_t swept = sweep_unreferenced_shared_blobs(connection, owner_ord);
            if (swept > 0 && on_mutated) {
                on_mutated();
            }
            tx3.commit();
            if (swept > 0) {
                mutated = true;
                if (out_mutated_state) *out_mutated_state = true;
                if (on_mutated) on_mutated();
            }
            result.status   = ProgramTransitionGcStatus::NothingToCollect;
            result.gc_epoch = my_epoch;
            return result;
        }

        const memory_v3::GcReachabilityResult sweep_reach = memory_v3::compute_gc_reachability(
            sweep_scan.segments, sweep_scan.edges, sweep_scan.live_roots, hooks.quarantined_segments);
        const std::vector<record_v3::SegmentKey> victims =
            memory_v3::compute_safe_gc_victims(sweep_scan.segments, sweep_scan.edges, sweep_reach, cands);
        if (victims.empty()) {
            tx3.rollback();
            result.status                  = ProgramTransitionGcStatus::RetryableConflict;
            result.gc_epoch                = my_epoch;
            result.mark_to_sweep_conflicts = 1;
            result.detail                  = "candidate segments became reachable or framed with live segments before sweep";
            return result;
        }

        std::uint64_t     deleted_edges = 0;
        const std::string owner_s       = format_u64(owner_ord, "owner_ordinal");
        const std::string epoch_s       = format_u64(my_epoch, "gc_epoch");
        const std::string wf_s          = format_u64(static_cast<std::uint64_t>(schema::kV3WriteFormat), "write_format");

        for (const record_v3::SegmentKey& vk : victims) {
            const std::string                    kind_s = format_u64(stream_kind_code(vk.kind), "src_stream_kind");
            const std::string                    subj_s = format_u64(vk.subject, "src_subject_ordinal");
            const std::string                    seq_s  = format_u64(vk.sequence, "src_sequence");
            const std::array<detail::PgParam, 4> params{detail::PgParam::text(owner_s), detail::PgParam::text(kind_s),
                                                        detail::PgParam::text(subj_s), detail::PgParam::text(seq_s)};
            const auto                           del = exec_params_res(connection, schema::kDeleteOutgoingSegmentEdgesBySrcSql, params);
            deleted_edges += parse_cmd_tuples(del.get());
        }
        if (has_shared_blob_tables(connection)) {
            for (const record_v3::SegmentKey& vk : victims) {
                const std::string                    kind_s = format_u64(stream_kind_code(vk.kind), "src_stream_kind");
                const std::string                    subj_s = format_u64(vk.subject, "src_subject_ordinal");
                const std::string                    seq_s  = format_u64(vk.sequence, "src_sequence");
                const std::array<detail::PgParam, 4> params{detail::PgParam::text(owner_s),
                                                            detail::PgParam::text(kind_s),
                                                            detail::PgParam::text(subj_s),
                                                            detail::PgParam::text(seq_s)};
                (void)exec_params_res(connection, schema::kDeleteSegmentBlobEdgesBySrcSql, params);
            }
        }

        std::uint64_t deleted_run = 0;
        std::uint64_t deleted_lin = 0;
        std::uint64_t deleted_rel = 0;
        const auto    exec_guarded_delete = [&](std::string_view del_sql, const record_v3::SegmentKey& vk,
                                                std::uint64_t& counter) -> bool {
            const std::string                    subj_s = format_u64(vk.subject, "subject_ordinal");
            const std::string                    seq_s  = format_u64(vk.sequence, "sequence");
            const std::array<detail::PgParam, 5> params{detail::PgParam::text(owner_s), detail::PgParam::text(subj_s),
                                                        detail::PgParam::text(seq_s), detail::PgParam::text(epoch_s),
                                                        detail::PgParam::text(wf_s)};
            auto                                 raw    = detail::exec_params_formatted(connection, del_sql, params);
            PgGcResultPtr                        res(raw.release());
            if (!res) {
                const char* detail = PQerrorMessage(connection);
                throw std::runtime_error(std::string("PostgreSQL v3 GC guarded delete: ") +
                                         (detail && *detail ? detail : "null result"));
            }
            const auto status = PQresultStatus(res.get());
            if (status == PGRES_COMMAND_OK) {
                if (parse_cmd_tuples(res.get()) != 1u) {
                    return false;
                }
                ++counter;
                return true;
            }
            const char*            raw_state = PQresultErrorField(res.get(), PG_DIAG_SQLSTATE);
            const std::string_view sqlstate  = raw_state ? std::string_view(raw_state) : std::string_view{};
            if (sqlstate == schema::kForeignKeyViolationSqlState ||
                sqlstate == schema::kSerializationFailureSqlState ||
                sqlstate == schema::kDeadlockDetectedSqlState) {
                return false;
            }
            const char* detail = PQresultErrorMessage(res.get());
            throw PostgresV3StatementError(std::string("PostgreSQL v3 GC guarded delete failed: ") +
                                               (detail && *detail ? detail : "command failed"),
                                           std::string(sqlstate));
        };

        for (const record_v3::SegmentKey& vk : victims) {
            bool ok = false;
            switch (vk.kind) {
                case record_v3::StreamKind::Run:
                    ok = exec_guarded_delete(schema::kDeleteRunSegmentGuardedSql, vk, deleted_run);
                    break;
                case record_v3::StreamKind::Lineage:
                    ok = exec_guarded_delete(schema::kDeleteLineageSegmentGuardedSql, vk, deleted_lin);
                    break;
                case record_v3::StreamKind::Relation:
                    ok = exec_guarded_delete(schema::kDeleteRelationSegmentGuardedSql, vk, deleted_rel);
                    break;
                case record_v3::StreamKind::CoreThread:
                    break;
            }
            if (!ok) {
                tx3.rollback();
                result.status                    = ProgramTransitionGcStatus::RetryableConflict;
                result.gc_epoch                  = my_epoch;
                result.deleted_edges             = 0;
                result.deleted_run_segments      = 0;
                result.deleted_lineage_segments  = 0;
                result.deleted_relation_segments = 0;
                result.detail                    = "guarded segment delete aborted due to live reference or epoch change";
                return result;
            }
        }

        (void)sweep_unreferenced_shared_blobs(connection, owner_ord);

        if (on_mutated) on_mutated();
        tx3.commit();
        mutated = true;
        if (out_mutated_state) *out_mutated_state = true;
        if (on_mutated) on_mutated();

        result.status                    = ProgramTransitionGcStatus::Collected;
        result.gc_epoch                  = my_epoch;
        result.deleted_edges             = deleted_edges;
        result.deleted_run_segments      = deleted_run;
        result.deleted_lineage_segments  = deleted_lin;
        result.deleted_relation_segments = deleted_rel;
        return result;
    } catch (const PostgresV3StatementError& err) {
        if (err.sqlstate() == schema::kForeignKeyViolationSqlState ||
            err.sqlstate() == schema::kSerializationFailureSqlState ||
            err.sqlstate() == schema::kDeadlockDetectedSqlState) {
            tx3.rollback();
            result.status                    = ProgramTransitionGcStatus::RetryableConflict;
            result.gc_epoch                  = my_epoch;
            result.deleted_edges             = 0;
            result.deleted_run_segments      = 0;
            result.deleted_lineage_segments  = 0;
            result.deleted_relation_segments = 0;
            result.detail                    = "GC Tx 3 aborted due to live reference, deadlock, or serialization conflict";
            return result;
        }
        throw;
    }
}

}  // namespace neograph::program::detail::postgres_v3
