#include "postgres_v3_seed.h"

#include "postgres_pipeline.h"
#include "postgres_v3_error.h"
#include "memory_v3_codec.h"
#include "memory_v3_reads.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"

#include <postgres_v3_schema_generated.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <stdexcept>
#include <tuple>

namespace neograph::program::detail::postgres_v3 {
namespace {

using record_v3::SegmentKey;
using record_v3::StreamKind;

// Binary columns of the seed statements.
bool is_null(PGresult* res, int row, int col) { return PQgetisnull(res, row, col) != 0; }

std::uint64_t binary_u64(PGresult* res, int row, int col) {
    if (is_null(res, row, col) || PQgetlength(res, row, col) != 8) {
        throw std::runtime_error("PostgreSQL v3 seed returned an unexpected int8 column");
    }
    const auto*   raw = reinterpret_cast<const unsigned char*>(PQgetvalue(res, row, col));
    std::uint64_t val = 0;
    for (int i = 0; i < 8; ++i) val = (val << 8U) | static_cast<std::uint64_t>(raw[i]);
    if (val > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw std::runtime_error("PostgreSQL v3 seed returned a negative ordinal or sequence");
    }
    return val;
}

std::optional<std::uint64_t> binary_opt_u64(PGresult* res, int row, int col) {
    if (is_null(res, row, col)) return std::nullopt;
    return binary_u64(res, row, col);
}

std::string binary_bytes(PGresult* res, int row, int col) {
    if (is_null(res, row, col)) throw std::runtime_error("PostgreSQL v3 seed returned an unexpected NULL");
    return std::string(PQgetvalue(res, row, col), static_cast<std::size_t>(PQgetlength(res, row, col)));
}

std::optional<std::string> binary_opt_bytes(PGresult* res, int row, int col) {
    if (is_null(res, row, col)) return std::nullopt;
    return binary_bytes(res, row, col);
}

bool binary_bool(PGresult* res, int row, int col) {
    if (is_null(res, row, col) || PQgetlength(res, row, col) != 1) {
        throw std::runtime_error("PostgreSQL v3 seed returned an unexpected boolean column");
    }
    return PQgetvalue(res, row, col)[0] != 0;
}

std::uint64_t text_u64(PGresult* res, int row, int col) {
    const char*   text = PQgetvalue(res, row, col);
    const int     len  = PQgetlength(res, row, col);
    std::uint64_t val  = 0;
    const auto [end, ec] = std::from_chars(text, text + len, val);
    if (ec != std::errc() || end != text + len) throw std::runtime_error("PostgreSQL v3 seed returned a bad ordinal");
    return val;
}

std::optional<std::uint64_t> text_opt_u64(PGresult* res, int row, int col) {
    if (is_null(res, row, col)) return std::nullopt;
    return text_u64(res, row, col);
}

// A statement the server refused, with its SQLSTATE; `what` names the batch it was sent in (a write's seed or a read).
void require_answer(PGconn* connection, PGresult* res, std::string_view what) {
    const auto status = res ? PQresultStatus(res) : PGRES_FATAL_ERROR;
    if (status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK) return;
    const char* detail   = res ? PQresultErrorMessage(res) : PQerrorMessage(connection);
    const char* sqlstate = res ? PQresultErrorField(res, PG_DIAG_SQLSTATE) : nullptr;
    throw PostgresV3StatementError(std::string(what) + ": " + (detail ? detail : ""), sqlstate ? sqlstate : "");
}

bool answered(PGresult* res) noexcept {
    const auto status = res ? PQresultStatus(res) : PGRES_FATAL_ERROR;
    return status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK;
}

void rollback_quietly(PGconn* connection) noexcept {
    try {
        if (PQstatus(connection) == CONNECTION_OK && PQtransactionStatus(connection) != PQTRANS_IDLE) {
            const auto rolled = detail::exec_params_formatted(connection, schema::kRollbackSql,
                                                              std::span<const detail::PgParam>{});
            if (!answered(rolled.get())) detail::reset_pg_connection(connection);
        }
    } catch (...) {
        detail::reset_pg_connection(connection);
    }
}

[[noreturn]] void rollback_and_retry(PGconn* connection, std::string_view reason) {
    rollback_quietly(connection);
    throw PostgresSeedRetryRequired(std::string(reason));
}

std::string_view lock_ref_sql(StreamKind kind, transition::LockMode mode) {
    const bool update = mode == transition::LockMode::Update;
    switch (kind) {
        case StreamKind::Lineage: return update ? schema::kLockLineageRefUpdateSql : schema::kLockLineageRefShareSql;
        case StreamKind::Run: return update ? schema::kLockRunRefUpdateSql : schema::kLockRunRefShareSql;
        case StreamKind::Relation: return update ? schema::kLockRelationRefUpdateSql : schema::kLockRelationRefShareSql;
        case StreamKind::CoreThread: break;
    }
    throw std::invalid_argument("PostgreSQL v3 layout does not hold CoreThread streams");
}

std::string_view lock_refs_batch_sql(StreamKind kind, transition::LockMode mode) {
    const bool update = mode == transition::LockMode::Update;
    switch (kind) {
        case StreamKind::Lineage:
            return update ? schema::kLockLineageRefsBatchUpdateSql : schema::kLockLineageRefsBatchShareSql;
        case StreamKind::Run:
            return update ? schema::kLockRunRefsBatchUpdateSql : schema::kLockRunRefsBatchShareSql;
        case StreamKind::Relation:
            return update ? schema::kLockRelationRefsBatchUpdateSql : schema::kLockRelationRefsBatchShareSql;
        case StreamKind::CoreThread: break;
    }
    throw std::invalid_argument("PostgreSQL v3 layout does not hold CoreThread streams");
}

std::pair<std::string, std::vector<std::string>> encode_effect_digests(const std::vector<std::string>& ids) {
    static constexpr char    kHex[] = "0123456789abcdef";
    std::string              array  = "{";
    std::vector<std::string> raw;
    raw.reserve(ids.size());
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const std::string digest = memory_v3::index_digest(ids[i]);
        std::string       hex;
        hex.reserve(digest.size() * 2U);
        for (const unsigned char ch : digest) {
            hex.push_back(kHex[ch >> 4U]);
            hex.push_back(kHex[ch & 0x0FU]);
        }
        array += (i == 0 ? "\"\\\\x" : ",\"\\\\x") + hex + "\"";
        raw.push_back(digest);
    }
    array += "}";
    return {std::move(array), std::move(raw)};
}

std::string encode_text_array(const std::vector<std::string>& items) {
    std::string out = "{";
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.push_back(',');
        out.push_back('"');
        for (const char ch : items[i]) {
            if (ch == '\\' || ch == '"') out.push_back('\\');
            out.push_back(ch);
        }
        out.push_back('"');
    }
    out.push_back('}');
    return out;
}

// The keys of the frame window that ends at `end`: the stream's first segment and the segments up to `end` within
// `span`. The number of keys is fixed before the loop and is never above `span`, whatever `end` holds.
void insert_frame_window(std::set<SegmentKey>& keys, const SegmentKey& end, std::uint64_t span,
                         std::uint64_t first_seq = 1) {
    const std::uint64_t anchor = std::max<std::uint64_t>(1, first_seq);
    keys.insert(SegmentKey{end.kind, end.subject, anchor});
    if (end.sequence < anchor) {
        if (end.sequence > 0) keys.insert(end);
        return;
    }
    const std::uint64_t count = std::min(span, end.sequence - anchor + 1);
    const std::uint64_t first = end.sequence - count + 1;
    for (std::uint64_t offset = 0; offset < count; ++offset) {
        keys.insert(SegmentKey{end.kind, end.subject, first + offset});
    }
}

// The peers a stored peers column names. A peer naming a subject or a sequence no row of this layout can hold
// (`kMaxStoredInteger`) is damaged data: refused, never looked up.
std::vector<record_v3::TransactionPeer> stored_peers(const std::string& column) {
    std::vector<record_v3::TransactionPeer> peers = record_v3::decode_transaction_peers(column);
    for (const auto& peer : peers) {
        if (peer.subject > kMaxStoredInteger || peer.sequence > kMaxStoredInteger) {
            throw PostgresV3Error(PostgresV3ErrorReason::IntegerOutOfRange,
                                  "PostgreSQL v3 stored peers name a segment outside the range the layout holds");
        }
    }
    return peers;
}

// The statement that reads a stream's ref by the ordinal of its entity, with the owner the entity's row names.
std::string_view ref_by_ordinal_sql(StreamKind kind) {
    switch (kind) {
        case StreamKind::Run: return schema::kReadRunRefByOrdinalSql;
        case StreamKind::Relation: return schema::kReadRelationRefByOrdinalSql;
        case StreamKind::Lineage: return schema::kReadLineageRefByOrdinalSql;
        case StreamKind::CoreThread: break;
    }
    throw std::invalid_argument("PostgreSQL v3 layout does not hold CoreThread streams");
}

// The generation list of a run's lineage, as a read sends it (the statement a write's first batch sends: its plan reads
// no table more than once whatever the planner's statistics).
constexpr std::string_view kRunLineageGenerationsOfARead = schema::kSeedRunLineageGenerationsSql;

using OwnerId = std::pair<std::uint64_t, std::string>;

int hex_nibble(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

std::string decode_hex(std::string_view hex) {
    if (hex.size() % 2 != 0) {
        throw std::runtime_error("PostgreSQL v3 peer bundle returned odd-length hex");
    }
    std::string out;
    out.resize(hex.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i) {
        const int hi = hex_nibble(hex[i * 2]);
        const int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            throw std::runtime_error("PostgreSQL v3 peer bundle returned non-hex byte");
        }
        out[i] = static_cast<char>((hi << 4) | lo);
    }
    return out;
}

std::vector<std::string_view> split_pipe_fields(std::string_view line) {
    std::vector<std::string_view> fields;
    std::size_t                   pos = 0;
    for (;;) {
        const std::size_t sep = line.find('|', pos);
        if (sep == std::string_view::npos) {
            fields.push_back(line.substr(pos));
            break;
        }
        fields.push_back(line.substr(pos, sep - pos));
        pos = sep + 1;
    }
    return fields;
}

std::uint64_t parse_u64_sv(std::string_view sv) {
    if (sv.empty()) throw std::runtime_error("PostgreSQL v3 peer bundle returned empty integer");
    std::uint64_t val    = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc() || ptr != sv.data() + sv.size()) {
        throw std::runtime_error("PostgreSQL v3 peer bundle returned malformed integer");
    }
    return val;
}

std::uint64_t parse_stored_u64_sv(std::string_view sv) {
    const std::uint64_t val = parse_u64_sv(sv);
    if (val > kMaxStoredInteger) {
        throw PostgresV3Error(PostgresV3ErrorReason::IntegerOutOfRange,
                              "PostgreSQL v3 peer bundle integer outside stored range");
    }
    return val;
}

std::optional<std::uint64_t> parse_opt_stored_u64_sv(std::string_view sv) {
    if (sv == "-") return std::nullopt;
    return parse_stored_u64_sv(sv);
}

void append_lower_hex(std::string& dst, std::string_view bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    dst.reserve(dst.size() + bytes.size() * 2U);
    for (unsigned char c : bytes) {
        dst.push_back(kHex[(c >> 4U) & 0x0FU]);
        dst.push_back(kHex[c & 0x0FU]);
    }
}

}  // namespace

struct PostgresSeededLayout::Impl {
    const PostgresLayoutSource& base;
    std::string                 owner_scope;
    bool                        seeding    = true;
    PGconn*                     connection = nullptr;

    // What the seed read, and what misses read since (memoized for the rest of the write).
    std::optional<std::optional<std::uint64_t>>                                    owner;
    std::map<OwnerId, std::optional<std::uint64_t>, std::less<>>                   runs_by_id;
    std::map<OwnerId, std::optional<std::uint64_t>, std::less<>>                   lineages_by_id;
    std::map<std::uint64_t, std::optional<std::uint64_t>>                          run_owners;
    std::map<std::uint64_t, std::optional<std::uint64_t>>                          lineage_owners;
    std::map<std::uint64_t, std::optional<std::uint64_t>>                          run_lineages;
    std::map<std::uint64_t, std::optional<memory_v3::RunRef>>                      run_refs;
    std::map<std::uint64_t, std::optional<memory_v3::LineageRef>>                  lineage_refs;
    std::map<std::uint64_t, std::optional<memory_v3::RelationRef>>                 relation_refs;
    std::map<memory_v3::StreamId, std::optional<std::uint64_t>>                    first_sequences;
    std::map<memory_v3::StreamId, std::optional<memory_v3::ReencodedStreamInfo>>    reencoded_streams;
    std::map<std::pair<std::uint64_t, std::string>, std::optional<memory_v3::SharedBlobRow>> shared_blobs;
    std::map<SegmentKey, std::optional<record_v3::StoredSegment>>                  segments;
    std::map<SegmentKey, std::optional<memory_v3::StoredSegmentColumns>>           columns;
    std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>,
             std::optional<memory_v3::GenerationLocator>>                          generations;
    std::set<std::uint64_t>                                                        generations_complete;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::vector<std::uint64_t>>  child_rows;  // complete pairs
    std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>, bool>        child_row_at;  // (parent, child, seq)
    std::set<std::pair<std::uint64_t, std::uint64_t>>                              complete_child_rows_at_seq;  // (parent, seq)
    std::set<std::uint64_t> complete_children;  // parents all of whose child index rows are held
    std::map<std::tuple<std::uint64_t, std::uint64_t, std::string>, std::optional<std::uint64_t>, std::less<>> effects;
    std::map<std::tuple<std::uint64_t, std::uint64_t, std::string>, std::optional<std::uint64_t>, std::less<>> capsules;
    std::map<std::tuple<std::uint64_t, std::uint64_t, std::string>, std::optional<std::uint64_t>, std::less<>> syntheses;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::vector<std::pair<std::uint64_t, std::uint64_t>>> children;
    std::map<std::pair<StreamKind, std::string>, StreamPresence, std::less<>>      presences;
    // Entities with no streams: inserted by this write.
    std::set<std::uint64_t> fresh_runs;
    std::set<std::uint64_t> fresh_lineages;

    // A read's newest child index row of a child, by (parent, child): none when the child has no row.
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::optional<std::uint64_t>> newest_child_rows;

    // Active/target generation runs discovered or verified during `read_first_batch`, exported by `committed_ordinals()`.
    std::vector<std::tuple<std::string, std::string, std::uint64_t, std::uint64_t>> discovered_active_runs;
    std::vector<std::tuple<std::string, std::uint64_t, std::string, std::uint64_t>> discovered_generation_runs;

    std::string   transaction_id;
    std::uint64_t misses = 0;
    std::string   last_miss;
    std::uint64_t history_reads = 0;
    // A closed read (`PostgresReadForm::Closed`): its transaction ended in its pipeline, so a lookup its rows do not
    // hold is never answered (by another snapshot); it is noted in `wants` and thrown.
    bool                 closed = false;
    PostgresReadWidening wants;
    PostgresOwnerLock    lock_mode  = PostgresOwnerLock::BeforeSnapshot;
    PostgresOrdinalCache* last_cache = nullptr;
    std::map<std::pair<StreamKind, std::string>, transition::LockMode, std::less<>> locked_streams;

    using Widen = std::function<void(PostgresReadWidening&)>;

#if defined(NEOGRAPH_PROGRAM_TESTING)
    // In a build for tests: the lookups made of the seed's rows, and, when a test asks, the last pipeline's statements.
    bool                                                                   recording = false;
    std::vector<PostgresSeedStatement>                                     sent_statements;
    std::vector<std::string_view>                                          sent_sql;
    std::array<std::uint64_t, static_cast<std::size_t>(PostgresSeedLookup::Presence) + 1> lookup_counts{};
#endif
    // A lookup of the reader, counted in a build for tests.
    void note(PostgresSeedLookup lookup, std::uint64_t count = 1) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
        lookup_counts[static_cast<std::size_t>(lookup)] += count;
#else
        (void)lookup;
        (void)count;
#endif
    }
    void clear_sent() {
#if defined(NEOGRAPH_PROGRAM_TESTING)
        if (!recording) return;
        sent_statements.clear();
        sent_sql.clear();
        lookup_counts.fill(0);
#endif
    }
    template <class Batch>
    void append_sent(const Batch& batch) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
        if (!recording) return;
        for (const auto& st : batch) {
            if constexpr (requires { st.record_in_log; }) {
                if (!st.record_in_log) continue;
            }
            sent_statements.push_back(st.what);
            sent_sql.push_back(st.sql);
        }
#else
        (void)batch;
#endif
    }
    // The statements of a pipeline about to be sent, recorded in a build for tests when a test asks.
    template <class Batch>
    void note_sent(const Batch& batch) {
        clear_sent();
        append_sent(batch);
    }

    Impl(const PostgresLayoutSource& b, std::string scope, bool seed)
        : base(b), owner_scope(std::move(scope)), seeding(seed) {}

    // A lookup the seed does not hold: counted. In a closed read it is noted as what the next read of the request
    // must hold (`widen`; none: a lookup only the open form answers) and thrown.
    void miss(std::string what, const Widen& widen = {}) {
        ++misses;
        last_miss = std::move(what);
        if (!closed) return;
        if (widen) {
            widen(wants);
        } else {
            wants.open = true;
        }
        throw PostgresReadMiss("PostgreSQL v3 read did not hold the " + last_miss);
    }

    [[nodiscard]] bool fresh(StreamKind kind, std::uint64_t subject) const {
        if (kind == StreamKind::Lineage) return fresh_lineages.count(subject) != 0;
        return fresh_runs.count(subject) != 0;  // a run's stream and the relation set it parents
    }

    template <class Map, class Key, class Query>
    auto memo(Map& table, const Key& key, std::string_view what, Query&& query, const Widen& widen = {})
        -> typename Map::mapped_type {
        if (const auto found = table.find(key); found != table.end()) return found->second;
        miss(std::string(what), widen);
        auto value = query();
        table.emplace(key, value);
        return value;
    }

    // ---- the seed rows -----------------------------------------------------------------------------------------
    void note_owner(PGresult* res, int row_begin = 0) {
        if (owner.has_value() && owner->has_value()) return;
        if (row_begin < PQntuples(res)) owner = binary_opt_u64(res, row_begin, 0);
    }

    void add_segment(StreamKind kind, std::uint64_t subject, PGresult* res, int row, int seq_col, int header_col,
                     std::optional<int> column_col) {
        if (is_null(res, row, seq_col)) return;
        const SegmentKey         key{kind, subject, binary_u64(res, row, seq_col)};
        record_v3::StoredSegment stored;
        stored.key            = key;
        stored.segment.header = binary_bytes(res, row, header_col);
        stored.segment.body   = binary_bytes(res, row, header_col + 1);
        stored.peers          = binary_opt_bytes(res, row, header_col + 2);
        segments[key]         = std::move(stored);
        memory_v3::StoredSegmentColumns cols;
        if (column_col && kind == StreamKind::Relation) cols.child_run_ordinal = binary_opt_u64(res, row, *column_col);
        if (column_col && kind == StreamKind::Lineage) cols.generation_ordinal = binary_opt_u64(res, row, *column_col);
        columns[key] = cols;
    }

    void take_peer_bundle(std::uint64_t owner_ord, std::string_view bundle,
                          const std::optional<std::string>& row_peers) {
        if (!row_peers.has_value()) return;
        const auto declared = stored_peers(*row_peers);
        if (declared.empty()) return;

        std::map<memory_v3::StreamId, std::optional<std::uint64_t>>     staged_first_sequences;
        std::vector<std::pair<std::uint64_t, std::uint64_t>>            staged_run_owners;
        std::vector<std::pair<std::uint64_t, std::uint64_t>>            staged_lineage_owners;
        std::map<std::uint64_t, std::optional<memory_v3::RunRef>>       staged_run_refs;
        std::map<std::uint64_t, std::optional<memory_v3::RelationRef>>  staged_relation_refs;
        std::map<std::uint64_t, std::optional<memory_v3::LineageRef>>   staged_lineage_refs;
        std::map<SegmentKey, std::optional<record_v3::StoredSegment>>   staged_segments;
        std::map<SegmentKey, memory_v3::StoredSegmentColumns>           staged_columns;

        std::size_t pos = 0;
        while (pos <= bundle.size()) {
            const std::size_t nl   = bundle.find('\n', pos);
            std::string_view  line = (nl == std::string_view::npos) ? bundle.substr(pos) : bundle.substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (!line.empty()) {
                const auto fields = split_pipe_fields(line);
                if (fields.empty()) {
                    throw std::runtime_error("PostgreSQL v3 peer bundle returned empty record");
                }
                if (fields[0] == "R") {
                    if (fields.size() < 7) {
                        throw std::runtime_error("PostgreSQL v3 peer bundle returned short R record");
                    }
                    const std::uint64_t code       = parse_u64_sv(fields[1]);
                    const auto*         kind_entry = code <= std::numeric_limits<std::uint32_t>::max()
                                                         ? record_v3::find_stream_kind_code(static_cast<std::uint32_t>(code))
                                                         : nullptr;
                    if (!kind_entry || kind_entry->kind == StreamKind::CoreThread) {
                        throw std::runtime_error("PostgreSQL v3 peer bundle R record has unknown stream kind");
                    }
                    const StreamKind    kind      = kind_entry->kind;
                    const std::uint64_t subj      = parse_stored_u64_sv(fields[2]);
                    const std::uint64_t first_seq = parse_stored_u64_sv(fields[3]);
                    staged_first_sequences.emplace(memory_v3::StreamId{kind, subj}, first_seq);
                    if (kind == StreamKind::Run) {
                        if (fields.size() != 11) {
                            throw std::runtime_error("PostgreSQL v3 peer bundle Run R record has wrong arity");
                        }
                        staged_run_owners.emplace_back(subj, owner_ord);
                        memory_v3::RunRef rr;
                        rr.sequence                = parse_stored_u64_sv(fields[4]);
                        rr.fence                   = parse_u64_sv(fields[5]);
                        rr.head_id                 = decode_hex(fields[6]);
                        if (fields[7] != "-") rr.lease_id = decode_hex(fields[7]);
                        rr.lease_segment_sequence  = parse_opt_stored_u64_sv(fields[8]);
                        rr.latest_command_sequence = parse_opt_stored_u64_sv(fields[9]);
                        rr.from_v2                 = parse_u64_sv(fields[10]) != 0;
                        staged_run_refs.emplace(subj, std::move(rr));
                    } else if (kind == StreamKind::Relation) {
                        if (fields.size() != 7) {
                            throw std::runtime_error("PostgreSQL v3 peer bundle Relation R record has wrong arity");
                        }
                        staged_run_owners.emplace_back(subj, owner_ord);
                        memory_v3::RelationRef rel;
                        rel.sequence = parse_stored_u64_sv(fields[4]);
                        rel.head_id  = decode_hex(fields[5]);
                        rel.from_v2  = parse_u64_sv(fields[6]) != 0;
                        staged_relation_refs.emplace(subj, std::move(rel));
                    } else {
                        if (fields.size() != 7) {
                            throw std::runtime_error("PostgreSQL v3 peer bundle Lineage R record has wrong arity");
                        }
                        staged_lineage_owners.emplace_back(subj, owner_ord);
                        memory_v3::LineageRef lin;
                        lin.sequence = parse_stored_u64_sv(fields[4]);
                        lin.head_id  = decode_hex(fields[5]);
                        lin.from_v2  = parse_u64_sv(fields[6]) != 0;
                        staged_lineage_refs.emplace(subj, std::move(lin));
                    }
                } else if (fields[0] == "S") {
                    if (fields.size() != 8) {
                        throw std::runtime_error("PostgreSQL v3 peer bundle S record has wrong arity");
                    }
                    const std::uint64_t code       = parse_u64_sv(fields[1]);
                    const auto*         kind_entry = code <= std::numeric_limits<std::uint32_t>::max()
                                                         ? record_v3::find_stream_kind_code(static_cast<std::uint32_t>(code))
                                                         : nullptr;
                    if (!kind_entry || kind_entry->kind == StreamKind::CoreThread) {
                        throw std::runtime_error("PostgreSQL v3 peer bundle S record has unknown stream kind");
                    }
                    const StreamKind    kind = kind_entry->kind;
                    const std::uint64_t subj = parse_stored_u64_sv(fields[2]);
                    const std::uint64_t seq  = parse_stored_u64_sv(fields[3]);
                    const SegmentKey    key{kind, subj, seq};
                    record_v3::StoredSegment stored;
                    stored.key            = key;
                    stored.segment.header = decode_hex(fields[5]);
                    stored.segment.body   = decode_hex(fields[6]);
                    if (fields[7] != "-") stored.peers = decode_hex(fields[7]);
                    staged_segments.emplace(key, std::move(stored));
                    memory_v3::StoredSegmentColumns cols;
                    if (fields[4] != "-") {
                        const std::uint64_t extra = parse_stored_u64_sv(fields[4]);
                        if (kind == StreamKind::Relation) cols.child_run_ordinal = extra;
                        else if (kind == StreamKind::Lineage) cols.generation_ordinal = extra;
                    }
                    staged_columns.emplace(key, cols);
                } else {
                    throw std::runtime_error("PostgreSQL v3 peer bundle returned unknown record kind");
                }
            }
            if (nl == std::string_view::npos) break;
            pos = nl + 1;
        }

        const auto has_seg = [&](const SegmentKey& key) {
            if (const auto it = staged_segments.find(key); it != staged_segments.end() && it->second.has_value()) {
                return true;
            }
            const auto existing = segments.find(key);
            return existing != segments.end() && existing->second.has_value();
        };
        const auto has_ref = [&](StreamKind kind, std::uint64_t subj) {
            switch (kind) {
                case StreamKind::Run:
                    if (const auto it = staged_run_refs.find(subj); it != staged_run_refs.end() && it->second.has_value()) {
                        return true;
                    }
                    if (const auto it = run_refs.find(subj); it != run_refs.end() && it->second.has_value()) {
                        return true;
                    }
                    return false;
                case StreamKind::Relation:
                    if (const auto it = staged_relation_refs.find(subj);
                        it != staged_relation_refs.end() && it->second.has_value()) {
                        return true;
                    }
                    if (const auto it = relation_refs.find(subj); it != relation_refs.end() && it->second.has_value()) {
                        return true;
                    }
                    return false;
                case StreamKind::Lineage:
                    if (const auto it = staged_lineage_refs.find(subj);
                        it != staged_lineage_refs.end() && it->second.has_value()) {
                        return true;
                    }
                    if (const auto it = lineage_refs.find(subj); it != lineage_refs.end() && it->second.has_value()) {
                        return true;
                    }
                    return false;
                case StreamKind::CoreThread:
                    return false;
            }
            return false;
        };
        for (const auto& peer : declared) {
            const SegmentKey pkey{peer.kind, peer.subject, peer.sequence};
            if (!has_seg(pkey) || !has_ref(peer.kind, peer.subject)) {
                return;
            }
        }

        for (auto& [k, v] : staged_first_sequences) first_sequences.emplace(k, v);
        for (const auto& [subj, own] : staged_run_owners) run_owners.emplace(subj, own);
        for (const auto& [subj, own] : staged_lineage_owners) lineage_owners.emplace(subj, own);
        for (auto& [subj, ref] : staged_run_refs) run_refs.emplace(subj, std::move(ref));
        for (auto& [subj, ref] : staged_relation_refs) relation_refs.emplace(subj, std::move(ref));
        for (auto& [subj, ref] : staged_lineage_refs) lineage_refs.emplace(subj, std::move(ref));
        for (auto& [key, seg] : staged_segments) segments.emplace(key, std::move(seg));
        for (auto& [key, col] : staged_columns) columns.emplace(key, col);
    }

    void validate_unbundled_row_peers_range(PGresult* res, int row_begin, int row_end, int seq_col, int peers_col,
                                            int peer_col) const {
        for (int row = row_begin; row < row_end; ++row) {
            if (!is_null(res, row, seq_col) && is_null(res, row, peer_col) && !is_null(res, row, peers_col)) {
                (void)stored_peers(binary_bytes(res, row, peers_col));
            }
        }
    }

    void validate_unbundled_row_peers(PGresult* res, int seq_col, int peers_col, int peer_col) const {
        validate_unbundled_row_peers_range(res, 0, PQntuples(res), seq_col, peers_col, peer_col);
    }

    void take_run_range(const std::string& run_id, PGresult* res, int row_begin, int row_end, int first_seq_col = 15,
                        std::optional<int> reencoded_col = std::nullopt) {
        note_owner(res, row_begin);
        if (row_begin >= row_end) return;
        if (is_null(res, row_begin, 0)) {
            presences[{StreamKind::Run, run_id}] = StreamPresence{binary_bool(res, row_begin, 10), false, false};
            return;
        }
        const std::uint64_t                owner_ord = binary_u64(res, row_begin, 0);
        const std::optional<std::uint64_t> run       = binary_opt_u64(res, row_begin, 1);
        runs_by_id[OwnerId{owner_ord, run_id}] = run;
        std::optional<memory_v3::RunRef> ref;
        if (!is_null(res, row_begin, 3)) {
            memory_v3::RunRef r;
            r.sequence                = binary_u64(res, row_begin, 3);
            r.fence                   = binary_u64(res, row_begin, 4);
            r.head_id                 = binary_bytes(res, row_begin, 5);
            r.lease_id                = binary_opt_bytes(res, row_begin, 6);
            r.lease_segment_sequence  = binary_opt_u64(res, row_begin, 7);
            r.latest_command_sequence = binary_opt_u64(res, row_begin, 8);
            r.from_v2                 = binary_u64(res, row_begin, 9) != 0;
            ref                       = std::move(r);
        }
        presences[{StreamKind::Run, run_id}] =
            StreamPresence{binary_bool(res, row_begin, 10), ref.has_value(), ref && ref->from_v2};
        if (!run) return;
        run_owners[*run]   = owner_ord;
        run_lineages[*run] = binary_opt_u64(res, row_begin, 2);
        run_refs[*run]     = ref;
        if (PQnfields(res) > first_seq_col) {
            first_sequences[{StreamKind::Run, *run}] = binary_opt_u64(res, row_begin, first_seq_col);
        }
        if (reencoded_col && PQnfields(res) > *reencoded_col + 1) {
            if (!is_null(res, row_begin, *reencoded_col)) {
                reencoded_streams.insert_or_assign(
                    memory_v3::StreamId{StreamKind::Run, *run},
                    memory_v3::ReencodedStreamInfo{binary_u64(res, row_begin, *reencoded_col),
                                                   binary_opt_u64(res, row_begin, *reencoded_col + 1)});
            } else {
                reencoded_streams.insert_or_assign(memory_v3::StreamId{StreamKind::Run, *run}, std::nullopt);
            }
        }
        for (int row = row_begin; row < row_end; ++row) add_segment(StreamKind::Run, *run, res, row, 11, 12, std::nullopt);
        const int peer_col = first_seq_col + 1;
        if (PQnfields(res) > peer_col) {
            bool saw_peer_bundle = false;
            for (int row = row_begin; row < row_end; ++row) {
                if (!is_null(res, row, peer_col)) {
                    saw_peer_bundle = true;
                    take_peer_bundle(owner_ord, binary_bytes(res, row, peer_col), binary_opt_bytes(res, row, 14));
                }
            }
            if (saw_peer_bundle) validate_unbundled_row_peers_range(res, row_begin, row_end, 11, 14, peer_col);
        }
    }

    void take_run(const std::string& run_id, PGresult* res, int first_seq_col = 15,
                  std::optional<int> reencoded_col = std::nullopt) {
        take_run_range(run_id, res, 0, PQntuples(res), first_seq_col, reencoded_col);
    }

    // The lineage seeds (by id, and the lineage a run names) share their columns. Returns the lineage's ordinal.
    std::optional<std::uint64_t> take_lineage_range(PGresult* res, int row_begin, int row_end,
                                                    int first_seq_col = 12) {
        note_owner(res, row_begin);
        if (row_begin >= row_end || is_null(res, row_begin, 2)) return std::nullopt;
        if (is_null(res, row_begin, 0)) {
            presences[{StreamKind::Lineage, binary_bytes(res, row_begin, 2)}] =
                StreamPresence{binary_bool(res, row_begin, 6), false, false};
            return std::nullopt;
        }
        const std::uint64_t                owner_ord  = binary_u64(res, row_begin, 0);
        const std::optional<std::uint64_t> lineage    = binary_opt_u64(res, row_begin, 1);
        const std::string                  lineage_id = binary_bytes(res, row_begin, 2);
        lineages_by_id[OwnerId{owner_ord, lineage_id}] = lineage;
        std::optional<memory_v3::LineageRef> ref;
        if (!is_null(res, row_begin, 3)) {
            memory_v3::LineageRef r;
            r.sequence = binary_u64(res, row_begin, 3);
            r.head_id  = binary_bytes(res, row_begin, 4);
            r.from_v2  = binary_u64(res, row_begin, 5) != 0;
            ref        = std::move(r);
        }
        presences[{StreamKind::Lineage, lineage_id}] =
            StreamPresence{binary_bool(res, row_begin, 6), ref.has_value(), ref && ref->from_v2};
        if (!lineage) return std::nullopt;
        lineage_owners[*lineage] = owner_ord;
        lineage_refs[*lineage]   = ref;
        if (PQnfields(res) > first_seq_col) {
            first_sequences[{StreamKind::Lineage, *lineage}] = binary_opt_u64(res, row_begin, first_seq_col);
        }
        for (int row = row_begin; row < row_end; ++row) {
            add_segment(StreamKind::Lineage, *lineage, res, row, 7, 9, 8);
        }
        const int peer_col = first_seq_col + 1;
        if (PQnfields(res) > peer_col) {
            bool saw_peer_bundle = false;
            for (int row = row_begin; row < row_end; ++row) {
                if (!is_null(res, row, peer_col)) {
                    saw_peer_bundle = true;
                    take_peer_bundle(owner_ord, binary_bytes(res, row, peer_col), binary_opt_bytes(res, row, 11));
                }
            }
            if (saw_peer_bundle) validate_unbundled_row_peers_range(res, row_begin, row_end, 7, 11, peer_col);
        }
        return lineage;
    }

    std::optional<std::uint64_t> take_lineage(PGresult* res, int first_seq_col = 12) {
        return take_lineage_range(res, 0, PQntuples(res), first_seq_col);
    }

    // The columns a relation statement has after the seed's: none (the seed), the run id of each segment's child (a
    // relation head's read), or a child's ordinal and newest child index row (a child row's read).
    enum class RelationColumns : std::uint8_t { Seed, ChildIds, ChildRow };

    void take_relation_range(const std::string& parent_id, PGresult* res, int row_begin, int row_end,
                             RelationColumns extra = RelationColumns::Seed, const std::string& child_id = {},
                             std::optional<int> reencoded_col = std::nullopt) {
        note_owner(res, row_begin);
        if (row_begin >= row_end) return;
        if (is_null(res, row_begin, 0)) {
            presences[{StreamKind::Relation, parent_id}] = StreamPresence{binary_bool(res, row_begin, 5), false, false};
            return;
        }
        const std::uint64_t                owner_ord = binary_u64(res, row_begin, 0);
        const std::optional<std::uint64_t> parent    = binary_opt_u64(res, row_begin, 1);
        runs_by_id.emplace(OwnerId{owner_ord, parent_id}, parent);
        std::optional<memory_v3::RelationRef> ref;
        if (!is_null(res, row_begin, 2)) {
            memory_v3::RelationRef r;
            r.sequence = binary_u64(res, row_begin, 2);
            r.head_id  = binary_bytes(res, row_begin, 3);
            r.from_v2  = binary_u64(res, row_begin, 4) != 0;
            ref        = std::move(r);
        }
        presences[{StreamKind::Relation, parent_id}] =
            StreamPresence{binary_bool(res, row_begin, 5), ref.has_value(), ref && ref->from_v2};
        if (!parent) return;
        run_owners.emplace(*parent, owner_ord);
        relation_refs[*parent] = ref;
        const int first_seq_col = extra == RelationColumns::Seed     ? 12
                                : extra == RelationColumns::ChildIds ? 13
                                                                     : 14;
        if (PQnfields(res) > first_seq_col) {
            first_sequences[{StreamKind::Relation, *parent}] = binary_opt_u64(res, row_begin, first_seq_col);
        }
        std::optional<memory_v3::ReencodedStreamInfo> reenc_info;
        if (reencoded_col && PQnfields(res) > *reencoded_col + 1) {
            if (!is_null(res, row_begin, *reencoded_col)) {
                reenc_info = memory_v3::ReencodedStreamInfo{binary_u64(res, row_begin, *reencoded_col),
                                                            binary_opt_u64(res, row_begin, *reencoded_col + 1)};
                reencoded_streams.insert_or_assign(
                    memory_v3::StreamId{StreamKind::Relation, *parent}, reenc_info);
            } else {
                reencoded_streams.insert_or_assign(memory_v3::StreamId{StreamKind::Relation, *parent}, std::nullopt);
            }
        }
        const auto take_reencoded_children_bundle = [&](std::uint64_t parent_ord, std::uint64_t seq,
                                                        std::string_view bundle) {
            std::size_t pos = 0;
            while (pos <= bundle.size()) {
                const std::size_t nl   = bundle.find('\n', pos);
                std::string_view  line = (nl == std::string_view::npos) ? bundle.substr(pos)
                                                                        : bundle.substr(pos, nl - pos);
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                if (!line.empty()) {
                    const auto fields = split_pipe_fields(line);
                    if (fields.size() != 2) {
                        throw std::runtime_error("PostgreSQL v3 reencoded children bundle has wrong arity");
                    }
                    const std::uint64_t child_ord = parse_stored_u64_sv(fields[0]);
                    child_row_at[{parent_ord, child_ord, seq}] = true;
                    if (fields[1] != "-") {
                        const std::string child_run_id = decode_hex(fields[1]);
                        runs_by_id.emplace(OwnerId{owner_ord, child_run_id}, child_ord);
                        run_owners.emplace(child_ord, owner_ord);
                    }
                }
                if (nl == std::string_view::npos) break;
                pos = nl + 1;
            }
        };
        for (int row = row_begin; row < row_end; ++row) {
            add_segment(StreamKind::Relation, *parent, res, row, 6, 8, 7);
            if (!is_null(res, row, 6)) {
                const std::uint64_t row_seq = binary_u64(res, row, 6);
                if (!is_null(res, row, 7)) {
                    child_row_at[{*parent, binary_u64(res, row, 7), row_seq}] = binary_bool(res, row, 11);
                    if (extra == RelationColumns::ChildIds && !is_null(res, row, 12)) {
                        runs_by_id.emplace(OwnerId{owner_ord, binary_bytes(res, row, 12)}, binary_u64(res, row, 7));
                        run_owners.emplace(binary_u64(res, row, 7), owner_ord);
                    }
                } else if (reencoded_col && reenc_info && reenc_info->head_sequence == row_seq &&
                           PQnfields(res) > *reencoded_col + 2) {
                    complete_child_rows_at_seq.insert({*parent, row_seq});
                    if (!is_null(res, row, *reencoded_col + 2)) {
                        take_reencoded_children_bundle(*parent, row_seq,
                                                       binary_bytes(res, row, *reencoded_col + 2));
                    }
                }
            }
        }
        if (extra == RelationColumns::ChildRow) {
            const std::optional<std::uint64_t> child = binary_opt_u64(res, row_begin, 12);
            runs_by_id.emplace(OwnerId{owner_ord, child_id}, child);
            if (child) {
                run_owners.emplace(*child, owner_ord);
                newest_child_rows[{*parent, *child}] = binary_opt_u64(res, row_begin, 13);
            }
        }
        const int peer_col = first_seq_col + 1;
        if (PQnfields(res) > peer_col) {
            bool saw_peer_bundle = false;
            for (int row = row_begin; row < row_end; ++row) {
                if (!is_null(res, row, peer_col)) {
                    saw_peer_bundle = true;
                    take_peer_bundle(owner_ord, binary_bytes(res, row, peer_col), binary_opt_bytes(res, row, 10));
                }
            }
            if (saw_peer_bundle) validate_unbundled_row_peers_range(res, row_begin, row_end, 6, 10, peer_col);
        }
    }

    void take_relation(const std::string& parent_id, PGresult* res, RelationColumns extra = RelationColumns::Seed,
                       const std::string& child_id = {}, std::optional<int> reencoded_col = std::nullopt) {
        take_relation_range(parent_id, res, 0, PQntuples(res), extra, child_id, reencoded_col);
    }

    void take_generations(std::optional<std::uint64_t> lineage, PGresult* res) {
        if (!lineage || !owner || !owner->has_value()) return;
        for (int row = 0; row < PQntuples(res); ++row) {
            memory_v3::GenerationLocator locator;
            locator.lineage_segment_sequence = binary_u64(res, row, 1);
            locator.run_ordinal              = binary_u64(res, row, 2);
            locator.run_segment_sequence     = binary_u64(res, row, 3);
            generations[{**owner, *lineage, binary_u64(res, row, 0)}] = locator;
        }
        generations_complete.insert(*lineage);
    }

    // The effect and synthesis index rows of the segments a run's seed read: the stored segments name them.
    void take_run_index_rows(const std::string& run_id, PGresult* res) {
        if (!owner || !owner->has_value()) return;
        const auto run = runs_by_id.find(OwnerId{**owner, run_id});
        if (run == runs_by_id.end() || !run->second) return;
        for (int row = 0; row < PQntuples(res); ++row) {
            auto& table = binary_u64(res, row, 0) == 0 ? effects : syntheses;
            table[{**owner, *run->second, binary_bytes(res, row, 1)}] = binary_u64(res, row, 2);
        }
    }

    // The publication's effect ids that its run holds; the others it does not.
    void take_effect_ids(const std::string& run_id, const std::vector<std::string>& digests, PGresult* res) {
        if (!owner || !owner->has_value()) return;
        const auto run = runs_by_id.find(OwnerId{**owner, run_id});
        if (run == runs_by_id.end() || !run->second) return;
        for (const auto& digest : digests) effects[{**owner, *run->second, digest}] = std::nullopt;
        for (int row = 0; row < PQntuples(res); ++row) {
            effects[{**owner, *run->second, binary_bytes(res, row, 0)}] = binary_u64(res, row, 1);
        }
    }

    // Every child index row of a seeded parent: the children's ordinals by id, each child's rows, and the listing.
    void take_children(const std::string& parent_id, PGresult* res) {
        if (!owner || !owner->has_value()) return;
        const auto parent = runs_by_id.find(OwnerId{**owner, parent_id});
        if (parent == runs_by_id.end() || !parent->second) return;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> listing;  // (child, latest sequence), by child
        for (int row = 0; row < PQntuples(res); ++row) {
            const std::uint64_t child = binary_u64(res, row, 0);
            const std::uint64_t seq   = binary_u64(res, row, 2);
            runs_by_id.emplace(OwnerId{**owner, binary_bytes(res, row, 1)}, child);
            run_owners.emplace(child, **owner);
            child_rows[{*parent->second, child}].push_back(seq);
            if (!listing.empty() && listing.back().first == child) {
                listing.back().second = std::max(listing.back().second, seq);
            } else {
                listing.emplace_back(child, seq);
            }
        }
        children[{**owner, *parent->second}] = std::move(listing);
        complete_children.insert(*parent->second);
    }

    // Filtered child index rows for a seeded parent (`kSeedChildrenForChildrenSql` with LEFT JOIN): ensures every
    // existing requested child has a `child_rows` entry (empty when 0 rows) without marking `complete_children`, and
    // ingests any older relation segment frame + peer bundle returned outside `kSeedRelationSql`'s head window.
    void take_filtered_children(const std::string& parent_id, PGresult* res) {
        if (!owner || !owner->has_value()) return;
        const auto parent = runs_by_id.find(OwnerId{**owner, parent_id});
        if (parent == runs_by_id.end() || !parent->second) return;
        const int nfields         = PQnfields(res);
        bool      saw_peer_bundle = false;
        for (int row = 0; row < PQntuples(res); ++row) {
            const std::uint64_t child = binary_u64(res, row, 0);
            runs_by_id.emplace(OwnerId{**owner, binary_bytes(res, row, 1)}, child);
            run_owners.emplace(child, **owner);
            auto& seqs = child_rows[{*parent->second, child}];
            if (!is_null(res, row, 2)) {
                const std::uint64_t seq = binary_u64(res, row, 2);
                if (std::find(seqs.begin(), seqs.end(), seq) == seqs.end()) seqs.push_back(seq);
            }
            if (nfields >= 11 && !is_null(res, row, 3)) {
                add_segment(StreamKind::Relation, *parent->second, res, row, 3, 5, 4);
                if (!is_null(res, row, 4)) {
                    const std::uint64_t seg_child = binary_u64(res, row, 4);
                    const std::uint64_t seg_seq   = binary_u64(res, row, 3);
                    child_row_at[{*parent->second, seg_child, seg_seq}] = binary_bool(res, row, 8);
                    if (!is_null(res, row, 9)) {
                        runs_by_id.emplace(OwnerId{**owner, binary_bytes(res, row, 9)}, seg_child);
                        run_owners.emplace(seg_child, **owner);
                    }
                }
                if (!is_null(res, row, 10)) {
                    saw_peer_bundle = true;
                    take_peer_bundle(**owner, binary_bytes(res, row, 10), binary_opt_bytes(res, row, 7));
                }
            }
        }
        if (saw_peer_bundle) validate_unbundled_row_peers(res, 3, 7, 10);
    }

    // ---- the rows of a read ------------------------------------------------------------------------------------
    // A run's read: the seed's columns, then the id of the lineage the run names.
    void take_read_run(const std::string& run_id, PGresult* res) {
        take_run(run_id, res, 16, 18);
        if (PQntuples(res) == 0 || is_null(res, 0, 0) || is_null(res, 0, 1) || is_null(res, 0, 2) || is_null(res, 0, 15)) {
            return;
        }
        const std::uint64_t owner_ord = binary_u64(res, 0, 0);
        const std::uint64_t lineage   = binary_u64(res, 0, 2);
        lineages_by_id.emplace(OwnerId{owner_ord, binary_bytes(res, 0, 15)}, lineage);
        lineage_owners.emplace(lineage, owner_ord);
    }

    void take_reencoded_stream(const std::pair<StreamKind, std::uint64_t>& stream, PGresult* res) {
        const memory_v3::StreamId id{stream.first, stream.second};
        if (PQntuples(res) == 0) {
            reencoded_streams.insert_or_assign(id, std::nullopt);
            return;
        }
        memory_v3::ReencodedStreamInfo info;
        info.head_sequence    = text_u64(res, 0, 0);
        info.initial_sequence = text_opt_u64(res, 0, 1);
        reencoded_streams.insert_or_assign(id, info);
    }

    void take_shared_blobs(std::uint64_t owner_ord, std::span<const std::string> digests, PGresult* res) {
        for (const std::string& digest : digests) {
            shared_blobs.insert_or_assign({owner_ord, digest}, std::nullopt);
        }
        const int rows = PQntuples(res);
        for (int row = 0; row < rows; ++row) {
            std::string        digest    = binary_bytes(res, row, 0);
            const std::uint64_t codec    = binary_u64(res, row, 1);
            const std::uint64_t raw_len  = binary_u64(res, row, 2);
            const std::uint64_t max_dep  = binary_u64(res, row, 3);
            std::string        body      = binary_bytes(res, row, 4);
            if (digest.size() != schema::kDigestBytes || raw_len == 0 ||
                body.size() != static_cast<std::size_t>(raw_len)) {
                throw std::runtime_error("PostgreSQL v3 seed returned invalid shared_blob row");
            }
            memory_v3::SharedBlobRow item;
            item.owner_ordinal = owner_ord;
            item.digest        = digest;
            item.codec         = codec;
            item.raw_bytes_len = raw_len;
            item.max_rel_depth = max_dep;
            item.body          = std::make_shared<const std::string>(std::move(body));
            shared_blobs.insert_or_assign({owner_ord, std::move(digest)}, std::move(item));
        }
    }

    // One generation's read: the lineage's columns, then the generation's index row (none: the lineage holds no such
    // generation).
    void take_generation_row(std::uint64_t generation_ordinal, PGresult* res) {
        const auto lineage = take_lineage(res, 15);
        if (!lineage || !owner || !owner->has_value()) return;
        std::optional<memory_v3::GenerationLocator> locator;
        if (!is_null(res, 0, 12)) {
            locator = memory_v3::GenerationLocator{binary_u64(res, 0, 12), binary_u64(res, 0, 13), binary_u64(res, 0, 14)};
        }
        generations[{**owner, *lineage, generation_ordinal}] = locator;
    }

    // The segments a fetch by key read (`schema::kFetchSegmentsSql`), checked as the base fetch checks them: each key
    // holds the row of its position, and a key with no row is held as absent.
    void take_fetched_segments(std::span<const SegmentKey> keys, PGresult* res) {
        auto rows = parse_fetched_segments(connection, res, keys.size());
        for (std::size_t i = 0; i < keys.size(); ++i) {
            if (rows[i]) {
                segments[keys[i]] = std::move(rows[i]);
            } else {
                segments.emplace(keys[i], std::nullopt);
            }
        }
    }

    // A stream's ref read by the ordinal of its entity (`ref_by_ordinal_sql`, text columns): the entity is held as the
    // owner its row names, and its ref when it has one; no row: no entity has the ordinal. The columns are checked as
    // the layout's own reads of a ref check them.
    void take_ref(const std::pair<StreamKind, std::uint64_t>& stream, PGresult* res) {
        if (stream.first == StreamKind::CoreThread) {
            throw std::invalid_argument("PostgreSQL v3 layout does not hold CoreThread streams");
        }
        const std::uint64_t                subject = stream.second;
        const bool                         row     = PQntuples(res) > 0;
        const std::optional<std::uint64_t> owner_of =
            row ? read_text_opt_ordinal(res, 0, 0, "owner_ordinal") : std::optional<std::uint64_t>{};
        const bool has_ref = row && !is_null(res, 0, 1);
        const int  first_col = stream.first == StreamKind::Run ? 8 : 4;
        if (PQnfields(res) > first_col) {
            first_sequences.emplace(memory_v3::StreamId{stream.first, subject},
                                    has_ref ? read_text_opt_ordinal(res, 0, first_col, "first_sequence")
                                            : std::optional<std::uint64_t>{});
        }
        switch (stream.first) {
            case StreamKind::Run:
                run_owners.emplace(subject, owner_of);
                run_refs.emplace(subject, has_ref ? std::optional(read_run_ref_columns(res, 1)) : std::nullopt);
                return;
            case StreamKind::Relation:
                run_owners.emplace(subject, owner_of);
                relation_refs.emplace(subject, has_ref ? std::optional(read_relation_ref_columns(res, 1)) : std::nullopt);
                return;
            case StreamKind::Lineage:
                lineage_owners.emplace(subject, owner_of);
                lineage_refs.emplace(subject, has_ref ? std::optional(read_lineage_ref_columns(res, 1)) : std::nullopt);
                return;
            case StreamKind::CoreThread: break;
        }
    }

    // A stream whose entity ordinal no row of this layout holds: held without a ref and without an owner, as the
    // layout's own reads answer it, without a statement.
    void hold_absent_stream(const std::pair<StreamKind, std::uint64_t>& stream) {
        first_sequences.emplace(memory_v3::StreamId{stream.first, stream.second}, std::nullopt);
        switch (stream.first) {
            case StreamKind::Run:
                run_owners.emplace(stream.second, std::nullopt);
                run_refs.emplace(stream.second, std::nullopt);
                return;
            case StreamKind::Relation:
                run_owners.emplace(stream.second, std::nullopt);
                relation_refs.emplace(stream.second, std::nullopt);
                return;
            case StreamKind::Lineage:
                lineage_owners.emplace(stream.second, std::nullopt);
                lineage_refs.emplace(stream.second, std::nullopt);
                return;
            case StreamKind::CoreThread: break;
        }
        throw std::invalid_argument("PostgreSQL v3 layout does not hold CoreThread streams");
    }
};

PostgresSeededLayout::PostgresSeededLayout(const PostgresLayoutSource& base, std::string owner_scope, bool seeding)
    : impl_(std::make_unique<Impl>(base, std::move(owner_scope), seeding)) {}

PostgresSeededLayout::~PostgresSeededLayout() = default;

void PostgresSeededLayout::read_first_batch(PGconn* connection, PostgresV3Codec& codec,
                                            const PostgresSeedRequest& request, PostgresOwnerLock lock,
                                            bool use_pipeline, std::span<const std::string> after_session_hold) {
    enable_v3_prepared_statements(connection);
    Impl& s       = *impl_;
    s.base.clear_shared_blob_presence_cache();
    s.connection  = connection;
    s.lock_mode   = lock;
    s.last_cache  = request.ordinal_cache;
    s.locked_streams.clear();
    s.clear_sent();
    using What = PostgresSeedStatement;

    if (lock == PostgresOwnerLock::SharedXact || lock == PostgresOwnerLock::ExclusiveXact ||
        lock == PostgresOwnerLock::None) {
        enum class SeedStmtOp : std::uint8_t { Seed, InsertOwner, InsertRun, InsertRunsBatch, InsertLineage, InsertLineagesBatch };
        struct SeedStmt {
            What                                              what;
            std::string_view                                  sql;
            std::vector<std::string>                          params;
            detail::PgWireFormat                              format        = detail::PgWireFormat::Binary;
            std::vector<std::string>                          extra         = {};
            std::string                                       subject_id    = {};
            bool                                              record_in_log = true;
            SeedStmtOp                                        op            = SeedStmtOp::Seed;
            std::vector<std::pair<std::uint64_t, std::string>> batch_lock_ids = {};
        };
        const std::string  frame = std::to_string(std::max<std::uint64_t>(1, codec.longest_frame()));
        const std::string& owner = s.owner_scope;

        const auto send_batch = [&](const std::vector<SeedStmt>& batch) -> std::vector<detail::PipelineResult> {
            std::vector<std::vector<detail::PgParam>> wire;
            wire.reserve(batch.size());
            for (const auto& st : batch) {
                std::vector<detail::PgParam> params;
                params.reserve(st.params.size());
                for (const auto& p : st.params) params.push_back(detail::PgParam::text(p));
                wire.push_back(std::move(params));
            }
            s.append_sent(batch);
            std::vector<detail::PipelineResult> results;
#ifdef LIBPQ_HAS_PIPELINING
            if (use_pipeline && detail::pipeline_mode_supported()) {
                detail::PgPipeline pipeline(connection);
                for (std::size_t i = 0; i < batch.size(); ++i) pipeline.send(batch[i].sql, wire[i], batch[i].format);
                results = pipeline.finish();
            } else
#endif
            {
                for (std::size_t i = 0; i < batch.size(); ++i) {
                    results.push_back(detail::exec_params_formatted(connection, batch[i].sql, wire[i], batch[i].format));
                    if (!answered(results.back().get())) break;
                }
            }
            for (std::size_t i = 0; i < batch.size(); ++i) {
                if (i >= results.size() || !answered(results[i].get())) {
                    rollback_quietly(connection);
                    require_answer(connection, i < results.size() ? results[i].get() : nullptr,
                                   "PostgreSQL v3 write seed (first batch)");
                    throw std::runtime_error("PostgreSQL v3 write seed was answered for fewer statements than it sent");
                }
            }
            return results;
        };

        const bool            skip_locks = lock == PostgresOwnerLock::None;
        std::vector<SeedStmt> preamble;
        preamble.push_back({What::Begin, schema::kBeginReadCommittedSql, {}, detail::PgWireFormat::Text});
        if (!skip_locks) {
            const std::string_view owner_lock_sql = lock == PostgresOwnerLock::SharedXact
                                                        ? schema::kLockOwnerSharedTransactionSql
                                                        : schema::kLockOwnerTransactionSql;
            preamble.push_back({What::LockTransaction, owner_lock_sql, {owner}, detail::PgWireFormat::Text});
        }
        for (const auto& sql : after_session_hold) {
            preamble.push_back({What::AfterSessionHold, sql, {}, detail::PgWireFormat::Text});
        }
        preamble.push_back({What::Profiles, schema::kSelectCodecProfilesSql, {}, detail::PgWireFormat::Text});
        preamble.push_back({What::TransactionId, schema::kSelectCurrentXactIdSql, {}, detail::PgWireFormat::Text});

        if (!s.seeding) {
            const auto results = send_batch(preamble);
            for (std::size_t i = 0; i < preamble.size(); ++i) {
                PGresult* const res = results[i].get();
                if (preamble[i].what == What::Profiles) {
                    codec.reload_profiles_from(res);
                } else if (preamble[i].what == What::TransactionId) {
                    if (PQntuples(res) != 1 || is_null(res, 0, 0)) {
                        throw std::runtime_error("PostgreSQL v3 write seed returned no transaction id");
                    }
                    s.transaction_id.assign(PQgetvalue(res, 0, 0), static_cast<std::size_t>(PQgetlength(res, 0, 0)));
                }
            }
            return;
        }

        std::vector<transition::StreamLock> lineages = request.lineage_locks;
        for (const auto& id : request.lineages) {
            transition::plan_detail::add_lock(lineages, id, transition::LockMode::Share);
        }
        transition::plan_detail::sort_merge_locks(lineages);

        std::vector<transition::StreamLock> runs = request.run_locks;
        for (const auto& id : request.runs) {
            transition::plan_detail::add_lock(runs, id, transition::LockMode::Share);
        }
        transition::plan_detail::sort_merge_locks(runs);

        std::vector<transition::StreamLock> relations = request.relation_locks;
        for (const auto& id : request.relation_parents) {
            transition::plan_detail::add_lock(relations, id, transition::LockMode::Share);
        }
        transition::plan_detail::sort_merge_locks(relations);

        std::map<std::string, std::vector<std::string>, std::less<>> effect_map;
        for (const auto& [run_id, ids] : request.effect_ids) {
            auto& dst = effect_map[run_id];
            dst.insert(dst.end(), ids.begin(), ids.end());
        }

        std::optional<std::uint64_t>                                   owner_ord;
        std::map<std::string, std::optional<std::uint64_t>, std::less<>> lineage_ords;
        std::map<std::string, std::optional<std::uint64_t>, std::less<>> run_ords;
        std::map<std::string, std::optional<std::uint64_t>, std::less<>> expected_run_lineage;
        std::map<std::string, std::string, std::less<>>                via_run_lineage_to_run;
        std::map<std::pair<StreamKind, std::string>, bool, std::less<>> ref_locked;
        PostgresOrdinalCache* const                                    cache      = request.ordinal_cache;
        bool                                                           used_cache = false;
        bool                                                           all_cached = cache != nullptr;
        std::map<std::string, std::pair<std::string, std::uint64_t>, std::less<>>
            expected_active_gen_runs;
        std::map<std::pair<std::string, std::uint64_t>, std::pair<std::string, std::uint64_t>> expected_gen_runs;

        std::set<std::string, std::less<>> new_run_set(request.new_runs.begin(), request.new_runs.end());
        std::set<std::string, std::less<>> new_lineage_set(request.new_lineages.begin(), request.new_lineages.end());
        std::set<std::string, std::less<>> run_lineage_req_set(request.run_lineages.begin(), request.run_lineages.end());
        std::set<std::string, std::less<>> gen_run_lineage_set;
        for (const auto& [lin_id, gen_ord] : request.generation_runs) {
            (void)gen_ord;
            gen_run_lineage_set.insert(lin_id);
        }

        if (cache) {
            std::shared_lock cache_lock(cache->mutex);
            if (const auto o_it = cache->owners.find(owner); o_it != cache->owners.end()) {
                owner_ord = o_it->second;
                s.owner   = owner_ord;
                used_cache = true;
                for (const auto& l : lineages) {
                    if (const auto it = cache->lineages.find({*owner_ord, l.id}); it != cache->lineages.end()) {
                        lineage_ords[l.id] = it->second;
                    } else if (new_lineage_set.count(l.id) != 0 && gen_run_lineage_set.count(l.id) == 0) {
                        lineage_ords[l.id] = std::nullopt;
                    } else {
                        all_cached = false;
                    }
                }
                for (const auto& r : runs) {
                    if (const auto it = cache->runs.find({*owner_ord, r.id}); it != cache->runs.end()) {
                        run_ords[r.id] = it->second;
                    } else if (new_run_set.count(r.id) != 0 && run_lineage_req_set.count(r.id) == 0) {
                        run_ords[r.id] = std::nullopt;
                    } else {
                        all_cached = false;
                    }
                }
                for (const auto& rel : relations) {
                    if (const auto it = cache->runs.find({*owner_ord, rel.id}); it != cache->runs.end()) {
                        run_ords[rel.id] = it->second;
                    } else if (new_run_set.count(rel.id) != 0 && run_lineage_req_set.count(rel.id) == 0) {
                        run_ords[rel.id] = std::nullopt;
                    } else {
                        all_cached = false;
                    }
                }
                for (const auto& rl_run_id : request.run_lineages) {
                    if (run_ords.find(rl_run_id) == run_ords.end()) {
                        if (const auto it = cache->runs.find({*owner_ord, rl_run_id}); it != cache->runs.end()) {
                            run_ords[rl_run_id] = it->second;
                        } else {
                            all_cached = false;
                        }
                    }
                    if (const auto it = cache->run_lineages.find({*owner_ord, rl_run_id});
                        it != cache->run_lineages.end()) {
                        const auto& [lin_ord, lin_id]     = it->second;
                        expected_run_lineage[rl_run_id]   = lin_ord;
                        lineage_ords[lin_id]              = lin_ord;
                        via_run_lineage_to_run[lin_id]    = rl_run_id;
                        transition::plan_detail::add_lock(lineages, lin_id, transition::LockMode::Update);
                    } else {
                        all_cached = false;
                    }
                }
                if (!request.needs_source_logical_run) {
                    if (request.needs_active_generation_runs) {
                        for (const auto& lin : lineages) {
                            if (const auto lit = lineage_ords.find(lin.id);
                                lit != lineage_ords.end() && !lit->second.has_value()) {
                                continue;
                            }
                            if (const auto it = cache->lineage_active_runs.find({*owner_ord, lin.id});
                                it != cache->lineage_active_runs.end()) {
                                expected_active_gen_runs[lin.id] = it->second;
                                transition::plan_detail::add_lock(runs, it->second.first, transition::LockMode::Share);
                                run_ords[it->second.first] = it->second.second;
                            } else {
                                all_cached = false;
                            }
                        }
                    }
                    for (const auto& [lin_id, gen_ord] : request.generation_runs) {
                        if (const auto it = cache->lineage_generation_runs.find({*owner_ord, lin_id, gen_ord});
                            it != cache->lineage_generation_runs.end()) {
                            expected_gen_runs[{lin_id, gen_ord}] = it->second;
                            transition::plan_detail::add_lock(runs, it->second.first, transition::LockMode::Share);
                            run_ords[it->second.first] = it->second.second;
                        } else {
                            all_cached = false;
                        }
                    }
                    transition::plan_detail::sort_merge_locks(runs);
                }
                transition::plan_detail::sort_merge_locks(lineages);
            } else {
                all_cached = false;
            }
        }

        const auto parse_results = [&](const std::vector<SeedStmt>& batch,
                                       const std::vector<detail::PipelineResult>& results) {
            for (std::size_t i = 0; i < batch.size(); ++i) {
                const SeedStmt& st  = batch[i];
                PGresult* const res = results[i].get();
                if (st.op == SeedStmtOp::InsertOwner) {
                    if (PQntuples(res) == 0) {
                        if (cache) cache->invalidate_owner(owner);
                        rollback_and_retry(connection, "concurrent identity row creation: " + owner);
                    }
                    const std::uint64_t ord = text_u64(res, 0, 0);
                    owner_ord               = ord;
                    s.owner                 = ord;
                    continue;
                }
                if (st.op == SeedStmtOp::InsertRun) {
                    if (!owner_ord) continue;
                    if (PQntuples(res) == 0) {
                        if (cache) cache->invalidate_owner(owner);
                        rollback_and_retry(connection, "concurrent identity row creation: " + st.subject_id);
                    }
                    const std::uint64_t ord = text_u64(res, 0, 0);
                    const OwnerId       key{*owner_ord, st.subject_id};
                    run_ords[st.subject_id] = ord;
                    s.runs_by_id[key]       = ord;
                    s.run_owners[ord]       = *owner_ord;
                    s.run_lineages[ord]     = std::nullopt;
                    s.fresh_runs.insert(ord);
                    continue;
                }
                if (st.op == SeedStmtOp::InsertRunsBatch) {
                    if (!owner_ord) continue;
                    const int n = PQntuples(res);
                    if (n != static_cast<int>(st.extra.size())) {
                        if (cache) cache->invalidate_owner(owner);
                        rollback_and_retry(connection, "concurrent batch run creation mismatch");
                    }
                    for (int r = 0; r < n; ++r) {
                        const std::string& rid = st.extra[static_cast<std::size_t>(r)];
                        if (is_null(res, r, 1)) {
                            if (cache) cache->invalidate_owner(owner);
                            rollback_and_retry(connection, "concurrent identity row creation: " + rid);
                        }
                        const std::uint64_t ord = text_u64(res, r, 1);
                        const OwnerId       key{*owner_ord, rid};
                        run_ords[rid]       = ord;
                        s.runs_by_id[key]   = ord;
                        s.run_owners[ord]   = *owner_ord;
                        s.run_lineages[ord] = std::nullopt;
                        s.fresh_runs.insert(ord);
                    }
                    continue;
                }
                if (st.op == SeedStmtOp::InsertLineage) {
                    if (!owner_ord) continue;
                    if (PQntuples(res) == 0) {
                        if (cache) cache->invalidate_owner(owner);
                        rollback_and_retry(connection, "concurrent identity row creation: " + st.subject_id);
                    }
                    const std::uint64_t ord = text_u64(res, 0, 0);
                    const OwnerId       key{*owner_ord, st.subject_id};
                    lineage_ords[st.subject_id] = ord;
                    s.lineages_by_id[key]       = ord;
                    s.lineage_owners[ord]       = *owner_ord;
                    s.fresh_lineages.insert(ord);
                    continue;
                }
                if (st.op == SeedStmtOp::InsertLineagesBatch) {
                    if (!owner_ord) continue;
                    const int n = PQntuples(res);
                    if (n != static_cast<int>(st.extra.size())) {
                        if (cache) cache->invalidate_owner(owner);
                        rollback_and_retry(connection, "concurrent batch lineage creation mismatch");
                    }
                    for (int r = 0; r < n; ++r) {
                        const std::string& lid = st.extra[static_cast<std::size_t>(r)];
                        if (is_null(res, r, 1)) {
                            if (cache) cache->invalidate_owner(owner);
                            rollback_and_retry(connection, "concurrent identity row creation: " + lid);
                        }
                        const std::uint64_t ord = text_u64(res, r, 1);
                        const OwnerId       key{*owner_ord, lid};
                        lineage_ords[lid]     = ord;
                        s.lineages_by_id[key] = ord;
                        s.lineage_owners[ord] = *owner_ord;
                        s.fresh_lineages.insert(ord);
                    }
                    continue;
                }
                switch (st.what) {
                    case What::Profiles:
                        codec.reload_profiles_from(res);
                        break;
                    case What::TransactionId:
                        if (PQntuples(res) != 1 || is_null(res, 0, 0)) {
                            throw std::runtime_error("PostgreSQL v3 write seed returned no transaction id");
                        }
                        s.transaction_id.assign(PQgetvalue(res, 0, 0),
                                                static_cast<std::size_t>(PQgetlength(res, 0, 0)));
                        break;
                    case What::ResolveOwner:
                        if (PQntuples(res) > 0) {
                            owner_ord = text_u64(res, 0, 0);
                            s.owner   = owner_ord;
                        } else {
                            owner_ord = std::nullopt;
                            s.owner   = std::optional<std::uint64_t>{std::nullopt};
                        }
                        break;
                    case What::ResolveLineage:
                        lineage_ords[st.subject_id] = PQntuples(res) > 0 ? text_opt_u64(res, 0, 0) : std::nullopt;
                        break;
                    case What::ResolveRun:
                        run_ords[st.subject_id] = PQntuples(res) > 0 ? text_opt_u64(res, 0, 0) : std::nullopt;
                        break;
                    case What::ResolveRunLineage: {
                        if (PQntuples(res) == 0) {
                            run_ords[st.subject_id]             = std::nullopt;
                            expected_run_lineage[st.subject_id] = std::nullopt;
                            break;
                        }
                        run_ords[st.subject_id] = text_opt_u64(res, 0, 0);
                        const auto lin_ord      = text_opt_u64(res, 0, 1);
                        expected_run_lineage[st.subject_id] = lin_ord;
                        if (lin_ord && !is_null(res, 0, 2)) {
                            const std::string lin_id(PQgetvalue(res, 0, 2),
                                                     static_cast<std::size_t>(PQgetlength(res, 0, 2)));
                            lineage_ords[lin_id]           = *lin_ord;
                            via_run_lineage_to_run[lin_id] = st.subject_id;
                            transition::plan_detail::add_lock(lineages, lin_id, transition::LockMode::Update);
                        }
                        break;
                    }
                    case What::LockLineageRef:
                    case What::LockRunRef:
                    case What::LockRelationRef: {
                        const StreamKind kind = st.what == What::LockLineageRef ? StreamKind::Lineage
                                              : st.what == What::LockRunRef     ? StreamKind::Run
                                                                                : StreamKind::Relation;
                        if (st.batch_lock_ids.empty()) {
                            ref_locked[{kind, st.subject_id}] = PQntuples(res) > 0;
                        } else {
                            for (const auto& [ord, id] : st.batch_lock_ids) {
                                (void)ord;
                                ref_locked[{kind, id}] = false;
                            }
                            const int n = PQntuples(res);
                            for (int r = 0; r < n; ++r) {
                                if (is_null(res, r, 0)) continue;
                                const std::uint64_t got_ord = text_u64(res, r, 0);
                                auto it = std::lower_bound(
                                    st.batch_lock_ids.begin(), st.batch_lock_ids.end(), got_ord,
                                    [](const auto& entry, std::uint64_t val) { return entry.first < val; });
                                for (; it != st.batch_lock_ids.end() && it->first == got_ord; ++it) {
                                    ref_locked[{kind, it->second}] = true;
                                }
                            }
                        }
                        break;
                    }
                    case What::Lineage: {
                        if (st.sql == schema::kSeedLineagesBatchSql) {
                            const int n   = PQntuples(res);
                            int       row = 0;
                            for (const std::string& req_id : st.extra) {
                                const int row_begin = row;
                                while (row < n && !is_null(res, row, 2) && binary_bytes(res, row, 2) == req_id) ++row;
                                if (row == row_begin) {
                                    rollback_and_retry(connection, "lineage batch seed missing requested row: " + req_id);
                                }
                                const auto got_owner = binary_opt_u64(res, row_begin, 0);
                                const auto got_ord   = binary_opt_u64(res, row_begin, 1);
                                const auto exp_it    = lineage_ords.find(req_id);
                                const auto exp_ord   = exp_it != lineage_ords.end() ? exp_it->second : std::nullopt;
                                if ((owner_ord && got_owner != owner_ord) || got_ord != exp_ord) {
                                    if (used_cache && cache) cache->invalidate_owner(owner);
                                    rollback_and_retry(connection, "lineage ordinal changed before lock");
                                }
                                const auto lin = s.take_lineage_range(res, row_begin, row);
                                if (!skip_locks && lin && s.lineage_refs[*lin].has_value() &&
                                    !ref_locked[{StreamKind::Lineage, req_id}]) {
                                    rollback_and_retry(connection, "lineage ref created concurrently before lock");
                                }
                            }
                        } else {
                            const auto got_owner = PQntuples(res) > 0 ? binary_opt_u64(res, 0, 0) : std::nullopt;
                            const auto got_ord   = PQntuples(res) > 0 ? binary_opt_u64(res, 0, 1) : std::nullopt;
                            const auto exp_it    = lineage_ords.find(st.subject_id);
                            const auto exp_ord   = exp_it != lineage_ords.end() ? exp_it->second : std::nullopt;
                            if ((owner_ord && got_owner != owner_ord) || got_ord != exp_ord) {
                                if (used_cache && cache) cache->invalidate_owner(owner);
                                rollback_and_retry(connection, "lineage ordinal changed before lock");
                            }
                            const auto lin = s.take_lineage(res);
                            if (!skip_locks && lin && s.lineage_refs[*lin].has_value() &&
                                !ref_locked[{StreamKind::Lineage, st.subject_id}]) {
                                rollback_and_retry(connection, "lineage ref created concurrently before lock");
                            }
                        }
                        break;
                    }
                    case What::Generations:
                    case What::RunLineageGenerations: {
                        const std::optional<std::uint64_t> eff_owner =
                            owner_ord ? owner_ord : (s.owner ? *s.owner : std::nullopt);
                        if (st.sql == schema::kSeedGenerationsBatchSql) {
                            const int n = PQntuples(res);
                            for (int r = 0; r < n; ++r) {
                                const std::string lin_id = binary_bytes(res, r, 0);
                                if (!skip_locks && !ref_locked[{StreamKind::Lineage, lin_id}]) {
                                    rollback_and_retry(connection,
                                                       "generation rows appeared without locked lineage ref");
                                }
                                if (eff_owner) {
                                    if (const auto lin_it = s.lineages_by_id.find(OwnerId{*eff_owner, lin_id});
                                        lin_it != s.lineages_by_id.end() && lin_it->second) {
                                        memory_v3::GenerationLocator locator;
                                        locator.lineage_segment_sequence = binary_u64(res, r, 2);
                                        locator.run_ordinal              = binary_u64(res, r, 3);
                                        locator.run_segment_sequence     = binary_u64(res, r, 4);
                                        s.generations[{*eff_owner, *lin_it->second, binary_u64(res, r, 1)}] = locator;
                                    }
                                }
                            }
                            if (eff_owner) {
                                for (const std::string& req_id : st.extra) {
                                    if (const auto lin_it = s.lineages_by_id.find(OwnerId{*eff_owner, req_id});
                                        lin_it != s.lineages_by_id.end() && lin_it->second) {
                                        s.generations_complete.insert(*lin_it->second);
                                    }
                                }
                            }
                        } else {
                            if (!skip_locks && PQntuples(res) > 0 &&
                                !ref_locked[{StreamKind::Lineage, st.subject_id}]) {
                                rollback_and_retry(connection, "generation rows appeared without locked lineage ref");
                            }
                            std::optional<std::uint64_t> lin;
                            if (eff_owner) {
                                if (const auto it = s.lineages_by_id.find(OwnerId{*eff_owner, st.subject_id});
                                    it != s.lineages_by_id.end()) {
                                    lin = it->second;
                                }
                            }
                            s.take_generations(lin, res);
                        }
                        break;
                    }
                    case What::Run: {
                        if (st.sql == schema::kSeedRunsBatchSql) {
                            const int n   = PQntuples(res);
                            int       row = 0;
                            for (const std::string& req_id : st.extra) {
                                const int row_begin = row;
                                while (row < n && !is_null(res, row, 17) && binary_bytes(res, row, 17) == req_id) {
                                    ++row;
                                }
                                if (row == row_begin) {
                                    rollback_and_retry(connection, "run batch seed missing requested row: " + req_id);
                                }
                                const auto got_owner = binary_opt_u64(res, row_begin, 0);
                                const auto got_ord   = binary_opt_u64(res, row_begin, 1);
                                const auto exp_it    = run_ords.find(req_id);
                                const auto exp_ord   = exp_it != run_ords.end() ? exp_it->second : std::nullopt;
                                if ((owner_ord && got_owner != owner_ord) || got_ord != exp_ord) {
                                    if (used_cache && cache) cache->invalidate_owner(owner);
                                    rollback_and_retry(connection, "run ordinal changed before lock");
                                }
                                s.take_run_range(req_id, res, row_begin, row, 15, 18);
                                if (!skip_locks && got_ord && s.run_refs[*got_ord].has_value() &&
                                    !ref_locked[{StreamKind::Run, req_id}]) {
                                    rollback_and_retry(connection, "run ref created concurrently before lock");
                                }
                                if (const auto erl = expected_run_lineage.find(req_id);
                                    erl != expected_run_lineage.end()) {
                                    const auto got_rl = got_ord ? s.run_lineages[*got_ord] : std::nullopt;
                                    if (got_rl != erl->second) {
                                        if (used_cache && cache) cache->invalidate_owner(owner);
                                        rollback_and_retry(connection, "run lineage ordinal changed before run lock");
                                    }
                                }
                            }
                        } else {
                            const auto got_owner = PQntuples(res) > 0 ? binary_opt_u64(res, 0, 0) : std::nullopt;
                            const auto got_ord   = PQntuples(res) > 0 ? binary_opt_u64(res, 0, 1) : std::nullopt;
                            const auto exp_it    = run_ords.find(st.subject_id);
                            const auto exp_ord   = exp_it != run_ords.end() ? exp_it->second : std::nullopt;
                            if ((owner_ord && got_owner != owner_ord) || got_ord != exp_ord) {
                                if (used_cache && cache) cache->invalidate_owner(owner);
                                rollback_and_retry(connection, "run ordinal changed before lock");
                            }
                            s.take_run(st.subject_id, res, 15, 17);
                            if (!skip_locks && got_ord && s.run_refs[*got_ord].has_value() &&
                                !ref_locked[{StreamKind::Run, st.subject_id}]) {
                                rollback_and_retry(connection, "run ref created concurrently before lock");
                            }
                            if (const auto erl = expected_run_lineage.find(st.subject_id);
                                erl != expected_run_lineage.end()) {
                                const auto got_rl = got_ord ? s.run_lineages[*got_ord] : std::nullopt;
                                if (got_rl != erl->second) {
                                    if (used_cache && cache) cache->invalidate_owner(owner);
                                    rollback_and_retry(connection, "run lineage ordinal changed before run lock");
                                }
                            }
                        }
                        break;
                    }
                    case What::RunIndexRows: {
                        if (st.sql == schema::kSeedRunIndexRowsBatchSql) {
                            const std::optional<std::uint64_t> eff_owner =
                                owner_ord ? owner_ord : (s.owner ? *s.owner : std::nullopt);
                            const int n = PQntuples(res);
                            for (int r = 0; r < n; ++r) {
                                const std::string rid = binary_bytes(res, r, 0);
                                if (!skip_locks && !ref_locked[{StreamKind::Run, rid}]) {
                                    rollback_and_retry(connection, "run index rows appeared without locked run ref");
                                }
                                if (eff_owner) {
                                    const auto run_it = s.runs_by_id.find(OwnerId{*eff_owner, rid});
                                    if (run_it != s.runs_by_id.end() && run_it->second) {
                                        auto& table = binary_u64(res, r, 1) == 0 ? s.effects : s.syntheses;
                                        table[{*eff_owner, *run_it->second, binary_bytes(res, r, 2)}] =
                                            binary_u64(res, r, 3);
                                    }
                                }
                            }
                        } else {
                            if (!skip_locks && PQntuples(res) > 0 && !ref_locked[{StreamKind::Run, st.subject_id}]) {
                                rollback_and_retry(connection, "run index rows appeared without locked run ref");
                            }
                            s.take_run_index_rows(st.subject_id, res);
                        }
                        break;
                    }
                    case What::EffectIds:
                        if (!skip_locks && PQntuples(res) > 0 && !ref_locked[{StreamKind::Run, st.subject_id}]) {
                            rollback_and_retry(connection, "effect index rows appeared without locked run ref");
                        }
                        s.take_effect_ids(st.subject_id, st.extra, res);
                        break;
                    case What::Relation: {
                        if (st.sql == schema::kSeedRelationsBatchSql) {
                            const int n   = PQntuples(res);
                            int       row = 0;
                            for (const std::string& req_id : st.extra) {
                                const int row_begin = row;
                                while (row < n && !is_null(res, row, 15) && binary_bytes(res, row, 15) == req_id) {
                                    ++row;
                                }
                                if (row == row_begin) {
                                    rollback_and_retry(connection,
                                                       "relation batch seed missing requested row: " + req_id);
                                }
                                const auto got_owner = binary_opt_u64(res, row_begin, 0);
                                const auto got_ord   = binary_opt_u64(res, row_begin, 1);
                                const auto exp_it    = run_ords.find(req_id);
                                const auto exp_ord   = exp_it != run_ords.end() ? exp_it->second : std::nullopt;
                                if ((owner_ord && got_owner != owner_ord) || got_ord != exp_ord) {
                                    if (used_cache && cache) cache->invalidate_owner(owner);
                                    rollback_and_retry(connection, "relation parent ordinal changed before lock");
                                }
                                s.take_relation_range(req_id, res, row_begin, row, Impl::RelationColumns::ChildIds, {},
                                                      16);
                                if (!skip_locks && got_ord && s.relation_refs[*got_ord].has_value() &&
                                    !ref_locked[{StreamKind::Relation, req_id}]) {
                                    rollback_and_retry(connection, "relation ref created concurrently before lock");
                                }
                            }
                        } else {
                            const auto got_owner = PQntuples(res) > 0 ? binary_opt_u64(res, 0, 0) : std::nullopt;
                            const auto got_ord   = PQntuples(res) > 0 ? binary_opt_u64(res, 0, 1) : std::nullopt;
                            const auto exp_it    = run_ords.find(st.subject_id);
                            const auto exp_ord   = exp_it != run_ords.end() ? exp_it->second : std::nullopt;
                            if ((owner_ord && got_owner != owner_ord) || got_ord != exp_ord) {
                                if (used_cache && cache) cache->invalidate_owner(owner);
                                rollback_and_retry(connection, "relation parent ordinal changed before lock");
                            }
                            s.take_relation(st.subject_id, res, Impl::RelationColumns::ChildIds, {}, 15);
                            if (!skip_locks && got_ord && s.relation_refs[*got_ord].has_value() &&
                                !ref_locked[{StreamKind::Relation, st.subject_id}]) {
                                rollback_and_retry(connection, "relation ref created concurrently before lock");
                            }
                        }
                        break;
                    }
                    case What::Children: {
                        const bool filtered            = (st.sql == schema::kSeedChildrenForChildrenSql);
                        bool       has_child_index_row = !filtered && PQntuples(res) > 0;
                        if (filtered) {
                            for (int row = 0; row < PQntuples(res); ++row) {
                                if (!is_null(res, row, 2)) {
                                    has_child_index_row = true;
                                    break;
                                }
                            }
                        }
                        if (!skip_locks && has_child_index_row &&
                            !ref_locked[{StreamKind::Relation, st.subject_id}]) {
                            rollback_and_retry(connection, "child index rows created without locked relation ref");
                        }
                        if (filtered) s.take_filtered_children(st.subject_id, res);
                        else s.take_children(st.subject_id, res);
                        break;
                    }
                    default:
                        break;
                }
            }
        };

        const auto append_locks = [&](std::vector<SeedStmt>& dst, StreamKind kind,
                                      const std::vector<transition::StreamLock>& items,
                                      const std::map<std::string, std::optional<std::uint64_t>, std::less<>>& ords) {
            if (!owner_ord || skip_locks) return;
            struct OrderedItem {
                std::uint64_t        ord;
                std::string          id;
                transition::LockMode mode;
            };
            std::vector<OrderedItem> sorted;
            sorted.reserve(items.size());
            for (const auto& item : items) {
                if (const auto it = ords.find(item.id); it != ords.end() && it->second) {
                    sorted.push_back({*it->second, item.id, item.mode});
                }
            }
            std::sort(sorted.begin(), sorted.end(), [](const OrderedItem& a, const OrderedItem& b) {
                if (a.ord != b.ord) return a.ord < b.ord;
                return a.id < b.id;
            });
            const What what = kind == StreamKind::Lineage ? What::LockLineageRef
                            : kind == StreamKind::Run     ? What::LockRunRef
                                                          : What::LockRelationRef;
            const std::string owner_text = std::to_string(*owner_ord);
            std::size_t       idx        = 0;
            while (idx < sorted.size()) {
                std::size_t run_end = idx + 1;
                while (run_end < sorted.size() && sorted[run_end].mode == sorted[idx].mode) ++run_end;
                if (run_end - idx == 1) {
                    const auto& item = sorted[idx];
                    dst.push_back({what, lock_ref_sql(kind, item.mode), {owner_text, std::to_string(item.ord)},
                                   detail::PgWireFormat::Text, {}, item.id});
                } else {
                    std::string                                       ord_array = "{";
                    std::vector<std::pair<std::uint64_t, std::string>> batch_ids;
                    batch_ids.reserve(run_end - idx);
                    for (std::size_t k = idx; k < run_end; ++k) {
                        if (k > idx) ord_array.push_back(',');
                        ord_array += std::to_string(sorted[k].ord);
                        batch_ids.emplace_back(sorted[k].ord, sorted[k].id);
                    }
                    ord_array.push_back('}');
                    dst.push_back({what, lock_refs_batch_sql(kind, sorted[idx].mode),
                                   {owner_text, std::move(ord_array)}, detail::PgWireFormat::Text, {}, {}, true,
                                   SeedStmtOp::Seed, std::move(batch_ids)});
                }
                idx = run_end;
            }
        };

        const auto append_group1_seeds = [&](std::vector<SeedStmt>& dst) {
            if (lineages.size() == 1) {
                const auto& lin = lineages.front();
                dst.push_back({What::Lineage, schema::kSeedLineageSql, {owner, lin.id, frame},
                               detail::PgWireFormat::Binary, {}, lin.id});
                if (const auto via = via_run_lineage_to_run.find(lin.id); via != via_run_lineage_to_run.end()) {
                    dst.push_back({What::RunLineageGenerations, schema::kSeedRunLineageGenerationsSql,
                                   {owner, via->second}, detail::PgWireFormat::Binary, {}, lin.id});
                } else {
                    dst.push_back({What::Generations, schema::kSeedGenerationsSql, {owner, lin.id},
                                   detail::PgWireFormat::Binary, {}, lin.id});
                }
            } else if (lineages.size() >= 2) {
                std::vector<std::string>                         all_ids;
                std::vector<std::string>                         plain_ids;
                std::vector<std::pair<std::string, std::string>> via_entries;
                all_ids.reserve(lineages.size());
                plain_ids.reserve(lineages.size());
                for (const auto& lin : lineages) {
                    all_ids.push_back(lin.id);
                    if (const auto via = via_run_lineage_to_run.find(lin.id); via != via_run_lineage_to_run.end()) {
                        via_entries.emplace_back(lin.id, via->second);
                    } else {
                        plain_ids.push_back(lin.id);
                    }
                }
                std::string all_arr = encode_text_array(all_ids);
                dst.push_back({What::Lineage, schema::kSeedLineagesBatchSql, {owner, std::move(all_arr), frame},
                               detail::PgWireFormat::Binary, std::move(all_ids)});
                if (plain_ids.size() >= 2) {
                    std::string plain_arr = encode_text_array(plain_ids);
                    dst.push_back({What::Generations, schema::kSeedGenerationsBatchSql, {owner, std::move(plain_arr)},
                                   detail::PgWireFormat::Binary, std::move(plain_ids)});
                } else if (plain_ids.size() == 1) {
                    dst.push_back({What::Generations, schema::kSeedGenerationsSql, {owner, plain_ids.front()},
                                   detail::PgWireFormat::Binary, {}, plain_ids.front()});
                }
                for (const auto& [lin_id, via_run_id] : via_entries) {
                    dst.push_back({What::RunLineageGenerations, schema::kSeedRunLineageGenerationsSql,
                                   {owner, via_run_id}, detail::PgWireFormat::Binary, {}, lin_id});
                }
            }
        };

        const auto encode_seeded_ordinals =
            [](const std::vector<transition::StreamLock>&                                items,
               const std::map<std::string, std::optional<std::uint64_t>, std::less<>>& ords) {
                std::string out = "{";
                bool        first = true;
                for (const auto& item : items) {
                    const auto it = ords.find(item.id);
                    if (it == ords.end() || !it->second) continue;
                    if (!first) out.push_back(',');
                    out += std::to_string(*it->second);
                    first = false;
                }
                out.push_back('}');
                return out;
            };

        const auto append_group2_seeds = [&](std::vector<SeedStmt>& dst) {
            const std::string seeded_lin_arr = encode_seeded_ordinals(lineages, lineage_ords);
            if (runs.size() == 1) {
                const auto& r = runs.front();
                dst.push_back({What::Run, schema::kSeedRunSql, {owner, r.id, frame, seeded_lin_arr},
                               detail::PgWireFormat::Binary, {}, r.id});
                dst.push_back({What::RunIndexRows, schema::kSeedRunIndexRowsSql, {owner, r.id, frame},
                               detail::PgWireFormat::Binary, {}, r.id});
            } else if (runs.size() >= 2) {
                std::vector<std::string> run_ids;
                run_ids.reserve(runs.size());
                for (const auto& r : runs) run_ids.push_back(r.id);
                std::string arr = encode_text_array(run_ids);
                dst.push_back({What::Run, schema::kSeedRunsBatchSql, {owner, arr, frame, seeded_lin_arr},
                               detail::PgWireFormat::Binary, run_ids});
                dst.push_back({What::RunIndexRows, schema::kSeedRunIndexRowsBatchSql, {owner, std::move(arr), frame},
                               detail::PgWireFormat::Binary, std::move(run_ids)});
            }
            for (const auto& r : runs) {
                if (const auto eff = effect_map.find(r.id); eff != effect_map.end() && !eff->second.empty()) {
                    auto [digests, raw] = encode_effect_digests(eff->second);
                    dst.push_back({What::EffectIds, schema::kSeedEffectIdsSql, {owner, r.id, std::move(digests)},
                                   detail::PgWireFormat::Binary, std::move(raw), r.id});
                }
            }
        };

        const auto append_group3_seeds = [&](std::vector<SeedStmt>& dst) {
            const std::string seeded_run_arr = encode_seeded_ordinals(runs, run_ords);
            const std::string seeded_lin_arr = encode_seeded_ordinals(lineages, lineage_ords);
            if (relations.size() == 1) {
                const auto& rel = relations.front();
                dst.push_back({What::Relation, schema::kSeedRelationSql,
                               {owner, rel.id, frame, seeded_run_arr, seeded_lin_arr},
                               detail::PgWireFormat::Binary, {}, rel.id});
            } else if (relations.size() >= 2) {
                std::vector<std::string> rel_ids;
                rel_ids.reserve(relations.size());
                for (const auto& rel : relations) rel_ids.push_back(rel.id);
                std::string arr = encode_text_array(rel_ids);
                dst.push_back({What::Relation, schema::kSeedRelationsBatchSql,
                               {owner, std::move(arr), frame, seeded_run_arr, seeded_lin_arr},
                               detail::PgWireFormat::Binary, std::move(rel_ids)});
            }
            for (const auto& rel : relations) {
                if (const auto fit = request.relation_children_filter.find(rel.id);
                    fit != request.relation_children_filter.end()) {
                    if (!fit->second.empty()) {
                        dst.push_back({What::Children, schema::kSeedChildrenForChildrenSql,
                                       {owner, rel.id, encode_text_array(fit->second), frame, seeded_run_arr,
                                        seeded_lin_arr},
                                       detail::PgWireFormat::Binary, {}, rel.id});
                    }
                } else {
                    dst.push_back({What::Children, schema::kSeedChildrenSql, {owner, rel.id},
                                   detail::PgWireFormat::Binary, {}, rel.id});
                }
            }
        };

        const auto append_spec_identity_inserts = [&](std::vector<SeedStmt>& dst, bool ensure_owner) {
            if (skip_locks || !s.seeding) return;
            if (!ensure_owner && !owner_ord) return;
            std::vector<std::string> absent_runs;
            std::vector<std::string> absent_lineages;
            std::set<std::string>    spec_named;
            for (const auto& id : request.new_runs) {
                const auto it        = run_ords.find(id);
                const bool is_absent = (it == run_ords.end()) ? ensure_owner : !it->second.has_value();
                if (is_absent && spec_named.insert("r" + id).second) absent_runs.push_back(id);
            }
            for (const auto& id : request.new_lineages) {
                const auto it        = lineage_ords.find(id);
                const bool is_absent = (it == lineage_ords.end()) ? ensure_owner : !it->second.has_value();
                if (is_absent && spec_named.insert("l" + id).second) absent_lineages.push_back(id);
            }
            if (absent_runs.empty() && absent_lineages.empty()) return;
            if (ensure_owner && !owner_ord) {
                dst.push_back({What::Commit, schema::kInsertOwnerWithGcStateSql, {owner},
                               detail::PgWireFormat::Text, {}, {}, false, SeedStmtOp::InsertOwner});
            }
            if (absent_runs.size() == 1) {
                dst.push_back({What::Commit, schema::kInsertRunByScopeSql, {owner, absent_runs.front()},
                               detail::PgWireFormat::Text, {}, absent_runs.front(), false, SeedStmtOp::InsertRun});
            } else if (absent_runs.size() >= 2) {
                std::string arr = encode_text_array(absent_runs);
                dst.push_back({What::Commit, schema::kInsertRunsByScopeBatchSql, {owner, std::move(arr)},
                               detail::PgWireFormat::Text, std::move(absent_runs), {}, false,
                               SeedStmtOp::InsertRunsBatch});
            }
            if (absent_lineages.size() == 1) {
                dst.push_back({What::Commit, schema::kInsertLineageByScopeSql, {owner, absent_lineages.front()},
                               detail::PgWireFormat::Text, {}, absent_lineages.front(), false,
                               SeedStmtOp::InsertLineage});
            } else if (absent_lineages.size() >= 2) {
                std::string arr = encode_text_array(absent_lineages);
                dst.push_back({What::Commit, schema::kInsertLineagesByScopeBatchSql, {owner, std::move(arr)},
                               detail::PgWireFormat::Text, std::move(absent_lineages), {}, false,
                               SeedStmtOp::InsertLineagesBatch});
            }
        };

        const bool warm_fast_path = all_cached && !request.needs_source_logical_run;

        if (warm_fast_path) {
            std::vector<SeedStmt> batch = std::move(preamble);
            append_locks(batch, StreamKind::Lineage, lineages, lineage_ords);
            append_locks(batch, StreamKind::Run, runs, run_ords);
            append_locks(batch, StreamKind::Relation, relations, run_ords);
            append_group1_seeds(batch);
            append_group2_seeds(batch);
            append_group3_seeds(batch);
            append_spec_identity_inserts(batch, false);
            const auto results = send_batch(batch);
            parse_results(batch, results);
            if (owner_ord && (request.needs_active_generation_runs || !request.generation_runs.empty())) {
                try {
                    const memory_v3::V3Reader reader(codec.read_env(false), *this);
                    if (request.needs_active_generation_runs) {
                        for (const auto& lin : lineages) {
                            const auto exp_it = expected_active_gen_runs.find(lin.id);
                            if (exp_it == expected_active_gen_runs.end()) continue;
                            const auto lin_it = lineage_ords.find(lin.id);
                            const auto ref_it = (lin_it != lineage_ords.end() && lin_it->second)
                                                    ? s.lineage_refs.find(*lin_it->second)
                                                    : s.lineage_refs.end();
                            if (ref_it == s.lineage_refs.end() || !ref_it->second.has_value()) {
                                cache->erase_lineage_active_run(*owner_ord, lin.id);
                                rollback_and_retry(connection, "cached active generation lineage disappeared");
                            }
                            const auto head = reader.lineage(owner, lin.id);
                            const auto loc  = head ? s.generations.find({*owner_ord, *lin_it->second,
                                                                         head->active_generation()})
                                                   : s.generations.end();
                            if (!head || loc == s.generations.end() || !loc->second.has_value() ||
                                loc->second->run_ordinal != exp_it->second.second) {
                                cache->erase_lineage_active_run(*owner_ord, lin.id);
                                rollback_and_retry(connection, "cached active generation run changed");
                            }
                            s.discovered_active_runs.emplace_back(lin.id, exp_it->second.first, exp_it->second.second,
                                                                  head->active_generation());
                            s.discovered_generation_runs.emplace_back(lin.id, head->active_generation(),
                                                                      exp_it->second.first, exp_it->second.second);
                        }
                    }
                    for (const auto& [lin_id, gen_ord] : request.generation_runs) {
                        const auto exp_it = expected_gen_runs.find({lin_id, gen_ord});
                        if (exp_it == expected_gen_runs.end()) continue;
                        const auto lin_it = lineage_ords.find(lin_id);
                        const auto ref_it = (lin_it != lineage_ords.end() && lin_it->second)
                                                ? s.lineage_refs.find(*lin_it->second)
                                                : s.lineage_refs.end();
                        if (ref_it == s.lineage_refs.end() || !ref_it->second.has_value()) {
                            cache->erase_lineage_generation_run(*owner_ord, lin_id, gen_ord);
                            rollback_and_retry(connection, "cached generation lineage disappeared");
                        }
                        const auto loc = s.generations.find({*owner_ord, *lin_it->second, gen_ord});
                        if (loc == s.generations.end() || !loc->second.has_value() ||
                            loc->second->run_ordinal != exp_it->second.second) {
                            cache->erase_lineage_generation_run(*owner_ord, lin_id, gen_ord);
                            rollback_and_retry(connection, "cached generation run changed");
                        }
                        s.discovered_generation_runs.emplace_back(lin_id, gen_ord, exp_it->second.first,
                                                                  exp_it->second.second);
                    }
                } catch (const PostgresSeedRetryRequired&) {
                    throw;
                } catch (const record_v3::RecordV3Error& e) {
                    if (e.code() == record_v3::RecordV3ErrorCode::UnknownProfile) {
                        rollback_and_retry(connection, "codec profile updated concurrently");
                    }
                    rollback_quietly(connection);
                    throw;
                } catch (...) {
                    rollback_quietly(connection);
                    throw;
                }
            }
        } else {
            // Round 0: transaction start + uncached ordinal resolution.
            std::vector<SeedStmt> resolves;
            if (!owner_ord) {
                resolves.push_back(
                    {What::ResolveOwner, schema::kSelectOwnerOrdinalByScopeSql, {owner}, detail::PgWireFormat::Text});
            }
            for (const auto& lin : lineages) {
                if (lineage_ords.find(lin.id) == lineage_ords.end()) {
                    resolves.push_back({What::ResolveLineage, schema::kSelectLineageOrdinalByScopeAndIdSql,
                                        {owner, lin.id}, detail::PgWireFormat::Text, {}, lin.id});
                }
            }
            std::set<std::string> resolved_run_set;
            for (const auto& rl_run_id : request.run_lineages) {
                if (expected_run_lineage.find(rl_run_id) == expected_run_lineage.end() &&
                    resolved_run_set.insert(rl_run_id).second) {
                    resolves.push_back({What::ResolveRunLineage, schema::kSelectRunLineageIdByScopeSql,
                                        {owner, rl_run_id}, detail::PgWireFormat::Text, {}, rl_run_id});
                }
            }
            for (const auto& r : runs) {
                if (run_ords.find(r.id) == run_ords.end() && resolved_run_set.insert(r.id).second) {
                    resolves.push_back({What::ResolveRun, schema::kSelectRunOrdinalByScopeAndIdSql,
                                        {owner, r.id}, detail::PgWireFormat::Text, {}, r.id});
                }
            }
            for (const auto& rel : relations) {
                if (run_ords.find(rel.id) == run_ords.end() && resolved_run_set.insert(rel.id).second) {
                    resolves.push_back({What::ResolveRun, schema::kSelectRunOrdinalByScopeAndIdSql,
                                        {owner, rel.id}, detail::PgWireFormat::Text, {}, rel.id});
                }
            }
            std::optional<std::vector<SeedStmt>> pending_preamble;
            if (!resolves.empty()) {
                std::vector<SeedStmt> round0 = std::move(preamble);
                round0.insert(round0.end(), std::make_move_iterator(resolves.begin()),
                              std::make_move_iterator(resolves.end()));
                const auto r0_results = send_batch(round0);
                parse_results(round0, r0_results);
                transition::plan_detail::sort_merge_locks(lineages);
            } else {
                pending_preamble = std::move(preamble);
            }

            bool any_group1_lineage_exists = false;
            for (const auto& lin : lineages) {
                if (const auto it = lineage_ords.find(lin.id); it != lineage_ords.end() && it->second.has_value()) {
                    any_group1_lineage_exists = true;
                    break;
                }
            }
            const bool need_two_rounds =
                (request.needs_active_generation_runs || !request.generation_runs.empty()) && any_group1_lineage_exists;

            if (!need_two_rounds) {
                std::vector<SeedStmt> round1;
                if (pending_preamble) {
                    round1 = std::move(*pending_preamble);
                    pending_preamble.reset();
                }
                append_locks(round1, StreamKind::Lineage, lineages, lineage_ords);
                append_locks(round1, StreamKind::Run, runs, run_ords);
                append_locks(round1, StreamKind::Relation, relations, run_ords);
                append_group1_seeds(round1);
                append_group2_seeds(round1);
                append_group3_seeds(round1);
                append_spec_identity_inserts(round1, true);
                if (!round1.empty()) {
                    const auto r1_results = send_batch(round1);
                    parse_results(round1, r1_results);
                }
            } else {
                // Round 1a: lock and seed Group 1 (Lineage).
                std::vector<SeedStmt> round1a;
                if (pending_preamble) {
                    round1a = std::move(*pending_preamble);
                    pending_preamble.reset();
                }
                append_locks(round1a, StreamKind::Lineage, lineages, lineage_ords);
                append_group1_seeds(round1a);
                if (!round1a.empty()) {
                    const auto r1a_results = send_batch(round1a);
                    parse_results(round1a, r1a_results);
                }

                // Local inspection of Group 1 to discover active/target generation runs before locking Group 2.
                std::vector<std::string> source_run_ids;
                try {
                    const memory_v3::V3Reader reader(codec.read_env(false), *this);
                    const auto discover_gen_run = [&](std::string_view lin_id, std::uint64_t lin_ord,
                                                      std::uint64_t gen_ord, bool track_source, bool is_active) {
                        if (!owner_ord) return;
                        const auto loc_it = s.generations.find({*owner_ord, lin_ord, gen_ord});
                        if (loc_it == s.generations.end() || !loc_it->second.has_value()) return;
                        const std::uint64_t gen_run_ord = loc_it->second->run_ordinal;
                        for (const auto& existing : runs) {
                            const auto o = run_ords.find(existing.id);
                            if (o != run_ords.end() && o->second && *o->second == gen_run_ord) {
                                s.discovered_generation_runs.emplace_back(std::string(lin_id), gen_ord, existing.id,
                                                                          gen_run_ord);
                                if (is_active) {
                                    s.discovered_active_runs.emplace_back(std::string(lin_id), existing.id, gen_run_ord,
                                                                          gen_ord);
                                }
                                if (track_source) source_run_ids.push_back(existing.id);
                                return;
                            }
                        }
                        if (const auto gen = reader.generation(owner, lin_id, gen_ord)) {
                            transition::plan_detail::add_lock(runs, gen->run_id(), transition::LockMode::Share);
                            run_ords[gen->run_id()] = gen_run_ord;
                            s.discovered_generation_runs.emplace_back(std::string(lin_id), gen_ord, gen->run_id(),
                                                                      gen_run_ord);
                            if (is_active) {
                                s.discovered_active_runs.emplace_back(std::string(lin_id), gen->run_id(), gen_run_ord,
                                                                      gen_ord);
                            }
                            if (track_source) source_run_ids.push_back(gen->run_id());
                        }
                    };
                    if (request.needs_active_generation_runs) {
                        for (const auto& lin : lineages) {
                            const auto it = lineage_ords.find(lin.id);
                            if (it == lineage_ords.end() || !it->second) continue;
                            if (s.lineage_refs.find(*it->second) == s.lineage_refs.end() ||
                                !s.lineage_refs[*it->second].has_value()) {
                                continue;
                            }
                            if (const auto head = reader.lineage(owner, lin.id)) {
                                discover_gen_run(lin.id, *it->second, head->active_generation(),
                                                 request.needs_source_logical_run, true);
                            }
                        }
                    }
                    for (const auto& [lin_id, gen_ord] : request.generation_runs) {
                        const auto it = lineage_ords.find(lin_id);
                        if (it == lineage_ords.end() || !it->second) continue;
                        if (s.lineage_refs.find(*it->second) == s.lineage_refs.end() ||
                            !s.lineage_refs[*it->second].has_value()) {
                            continue;
                        }
                        discover_gen_run(lin_id, *it->second, gen_ord, false, false);
                    }
                } catch (const record_v3::RecordV3Error& e) {
                    if (e.code() == record_v3::RecordV3ErrorCode::UnknownProfile) {
                        rollback_and_retry(connection, "codec profile updated concurrently");
                    }
                    rollback_quietly(connection);
                    throw;
                } catch (...) {
                    rollback_quietly(connection);
                    throw;
                }
                transition::plan_detail::sort_merge_locks(runs);

                if (!request.needs_source_logical_run) {
                    // Round 1b: Group 2 + Group 3 together.
                    std::vector<SeedStmt> round1b;
                    append_locks(round1b, StreamKind::Run, runs, run_ords);
                    append_locks(round1b, StreamKind::Relation, relations, run_ords);
                    append_group2_seeds(round1b);
                    append_group3_seeds(round1b);
                    if (!round1b.empty()) {
                        const auto r1b_results = send_batch(round1b);
                        parse_results(round1b, r1b_results);
                    }
                } else {
                    // Round 1b: Group 2 only, then resolve any distinct logical_run_id of source run before Group 3.
                    std::vector<SeedStmt> round1b;
                    append_locks(round1b, StreamKind::Run, runs, run_ords);
                    append_group2_seeds(round1b);
                    if (!round1b.empty()) {
                        const auto r1b_results = send_batch(round1b);
                        parse_results(round1b, r1b_results);
                    }
                    std::vector<std::string> logical_to_resolve;
                    try {
                        const memory_v3::V3Reader reader(codec.read_env(false), *this);
                        for (const auto& src_id : source_run_ids) {
                            const auto o = run_ords.find(src_id);
                            if (o == run_ords.end() || !o->second) continue;
                            if (s.run_refs.find(*o->second) == s.run_refs.end() ||
                                !s.run_refs[*o->second].has_value()) {
                                continue;
                            }
                            if (const auto src_rec = reader.run(owner, src_id)) {
                                const std::string logical_id(src_rec->logical_run_id());
                                transition::plan_detail::add_lock(relations, logical_id, transition::LockMode::Share);
                                if (run_ords.find(logical_id) == run_ords.end()) {
                                    if (cache && owner_ord) {
                                        std::shared_lock cache_lock(cache->mutex);
                                        if (const auto c_it = cache->runs.find({*owner_ord, logical_id});
                                            c_it != cache->runs.end()) {
                                            run_ords[logical_id] = c_it->second;
                                            continue;
                                        }
                                    }
                                    logical_to_resolve.push_back(logical_id);
                                }
                            }
                        }
                    } catch (const record_v3::RecordV3Error& e) {
                        if (e.code() == record_v3::RecordV3ErrorCode::UnknownProfile) {
                            rollback_and_retry(connection, "codec profile updated concurrently");
                        }
                        rollback_quietly(connection);
                        throw;
                    } catch (...) {
                        rollback_quietly(connection);
                        throw;
                    }
                    transition::plan_detail::sort_merge_locks(relations);
                    if (!logical_to_resolve.empty()) {
                        std::vector<SeedStmt> resolve_rel;
                        for (const auto& id : logical_to_resolve) {
                            resolve_rel.push_back({What::ResolveRun, schema::kSelectRunOrdinalByScopeAndIdSql,
                                                   {owner, id}, detail::PgWireFormat::Text, {}, id});
                        }
                        const auto rel_res = send_batch(resolve_rel);
                        parse_results(resolve_rel, rel_res);
                    }
                    std::vector<SeedStmt> round1c;
                    append_locks(round1c, StreamKind::Relation, relations, run_ords);
                    append_group3_seeds(round1c);
                    if (!round1c.empty()) {
                        const auto r1c_results = send_batch(round1c);
                        parse_results(round1c, r1c_results);
                    }
                }
            }
        }

        for (const auto& l : lineages) s.locked_streams[{StreamKind::Lineage, l.id}] = l.mode;
        for (const auto& r : runs) s.locked_streams[{StreamKind::Run, r.id}] = r.mode;
        for (const auto& rel : relations) s.locked_streams[{StreamKind::Relation, rel.id}] = rel.mode;
        return;
    }

    struct Statement {
        What                     what;
        std::string_view         sql;
        std::vector<std::string> params;
        detail::PgWireFormat     format = detail::PgWireFormat::Binary;
        std::vector<std::string> extra  = {};  // the effect ids' digests a statement asks for
    };
    const std::string      frame = std::to_string(std::max<std::uint64_t>(1, codec.longest_frame()));
    const std::string&     owner = s.owner_scope;
    std::vector<Statement> before;  // the session hold, alone before its synchronization point
    std::vector<Statement> batch;
    if (lock == PostgresOwnerLock::BeforeSnapshot) {
        before.push_back({What::LockSession, schema::kLockOwnerSessionSql, {owner}, detail::PgWireFormat::Text});
    }
    if (lock == PostgresOwnerLock::BeforeSnapshot) {
        for (const auto& sql : after_session_hold) {
            batch.push_back({What::AfterSessionHold, sql, {}, detail::PgWireFormat::Text});
        }
    }
    batch.push_back({What::Begin, schema::kBeginRepeatableReadSql, {}, detail::PgWireFormat::Text});
    if (lock == PostgresOwnerLock::BeforeSnapshot) {
        batch.push_back({What::LockTransaction, schema::kLockOwnerTransactionSql, {owner}, detail::PgWireFormat::Text});
        batch.push_back({What::UnlockSession, schema::kUnlockOwnerSessionSql, {owner}, detail::PgWireFormat::Text});
    }
    batch.push_back({What::Profiles, schema::kSelectCodecProfilesSql, {}, detail::PgWireFormat::Text});
    if (lock == PostgresOwnerLock::AfterSnapshot) {
        batch.push_back({What::LockTransaction, schema::kLockOwnerTransactionSql, {owner}, detail::PgWireFormat::Text});
    }
    batch.push_back({What::TransactionId, schema::kSelectCurrentXactIdSql, {}, detail::PgWireFormat::Text});
    if (s.seeding) {
        for (const auto& id : request.lineages) {
            batch.push_back({What::Lineage, schema::kSeedLineageSql, {owner, id, frame}});
            batch.push_back({What::Generations, schema::kSeedGenerationsSql, {owner, id}});
        }
        for (const auto& id : request.runs) {
            batch.push_back({What::Run, schema::kSeedRunSql, {owner, id, frame, "{}"}});
            batch.push_back({What::RunIndexRows, schema::kSeedRunIndexRowsSql, {owner, id, frame}});
        }
        for (const auto& id : request.run_lineages) {
            batch.push_back({What::RunLineage, schema::kSeedRunLineageSql, {owner, id, frame}});
            batch.push_back({What::RunLineageGenerations, schema::kSeedRunLineageGenerationsSql, {owner, id}});
        }
        for (const auto& id : request.relation_parents) {
            batch.push_back({What::Relation, schema::kSeedRelationSql, {owner, id, frame, "{}", "{}"}});
            if (const auto fit = request.relation_children_filter.find(id);
                fit != request.relation_children_filter.end()) {
                if (!fit->second.empty()) {
                    batch.push_back({What::Children, schema::kSeedChildrenForChildrenSql,
                                     {owner, id, encode_text_array(fit->second), frame, "{}", "{}"}});
                }
            } else {
                batch.push_back({What::Children, schema::kSeedChildrenSql, {owner, id}});
            }
        }
        for (const auto& [run_id, ids] : request.effect_ids) {
            if (ids.empty()) continue;
            auto [digests, raw] = encode_effect_digests(ids);
            batch.push_back({What::EffectIds, schema::kSeedEffectIdsSql, {owner, run_id, std::move(digests)},
                             detail::PgWireFormat::Binary, std::move(raw)});
        }
    }

    const auto params_of = [](const Statement& st) {
        std::vector<detail::PgParam> out;
        out.reserve(st.params.size());
        for (const auto& p : st.params) out.push_back(detail::PgParam::text(p));
        return out;
    };
    s.note_sent(batch);
    std::vector<detail::PipelineResult> results;
#ifdef LIBPQ_HAS_PIPELINING
    if (use_pipeline && detail::pipeline_mode_supported()) {
        detail::PgPipeline pipeline(connection);
        for (const auto& st : before) pipeline.send(st.sql, params_of(st), st.format);
        if (!before.empty()) pipeline.sync_point();
        for (const auto& st : batch) pipeline.send(st.sql, params_of(st), st.format);
        results = pipeline.finish();
    } else
#endif
    {
        for (const auto* group : {&before, &batch}) {
            for (const auto& st : *group) {
                results.push_back(detail::exec_params_formatted(connection, st.sql, params_of(st), st.format));
                if (!answered(results.back().get())) break;
            }
            if (!results.empty() && !answered(results.back().get())) break;
        }
    }

    // A session hold that its release did not follow is released here (after the transaction is rolled back), or the
    // session is ended, before the failure is reported.
    const auto release_and_throw = [&](std::size_t failed, std::string_view what) {
        const bool session_held = !before.empty() && !results.empty() && answered(results.front().get());
        bool       released     = false;
        for (std::size_t i = 0; i < batch.size(); ++i) {
            const std::size_t at = before.size() + i;
            if (batch[i].what == What::UnlockSession && at < results.size() && answered(results[at].get())) released = true;
        }
        try {
            if (PQtransactionStatus(connection) != PQTRANS_IDLE) {
                (void)detail::exec_params_formatted(connection, schema::kRollbackSql, std::span<const detail::PgParam>{});
            }
            if (session_held && !released) {
                const std::array<detail::PgParam, 1> p{detail::PgParam::text(owner)};
                const auto unlocked = detail::exec_params_formatted(connection, schema::kUnlockOwnerSessionSql, p);
                if (!answered(unlocked.get())) detail::reset_pg_connection(connection);
            }
        } catch (...) {
            detail::reset_pg_connection(connection);
        }
        require_answer(connection, failed < results.size() ? results[failed].get() : nullptr,
                       "PostgreSQL v3 write seed (" + std::string(what) + ")");
        throw std::runtime_error("PostgreSQL v3 write seed was answered for fewer statements than it sent");
    };
    const std::size_t sent = before.size() + batch.size();
    for (std::size_t i = 0; i < sent; ++i) {
        if (i >= results.size() || !answered(results[i].get())) release_and_throw(i, "first batch");
    }

    std::optional<std::uint64_t> last_run_lineage;
    for (std::size_t i = 0; i < batch.size(); ++i) {
        const Statement& st  = batch[i];
        PGresult* const  res = results[before.size() + i].get();
        switch (st.what) {
            case What::Profiles:
                codec.reload_profiles_from(res);
                break;
            case What::TransactionId:
                if (PQntuples(res) != 1 || is_null(res, 0, 0)) {
                    throw std::runtime_error("PostgreSQL v3 write seed returned no transaction id");
                }
                s.transaction_id.assign(PQgetvalue(res, 0, 0), static_cast<std::size_t>(PQgetlength(res, 0, 0)));
                break;
            case What::Lineage: {
                const auto lineage = s.take_lineage(res);
                // the generation seed that follows is this lineage's
                if (i + 1 < batch.size() && batch[i + 1].what == What::Generations) {
                    s.take_generations(lineage, results[before.size() + i + 1].get());
                }
                break;
            }
            case What::Run:
                s.take_run(st.params[1], res, 15, 17);
                break;
            case What::RunLineage:
                last_run_lineage = s.take_lineage(res);
                if (i + 1 < batch.size() && batch[i + 1].what == What::RunLineageGenerations) {
                    s.take_generations(last_run_lineage, results[before.size() + i + 1].get());
                }
                break;
            case What::Relation:
                s.take_relation(st.params[1], res, Impl::RelationColumns::ChildIds, {}, 15);
                break;
            case What::Children:
                if (st.sql == schema::kSeedChildrenForChildrenSql) s.take_filtered_children(st.params[1], res);
                else s.take_children(st.params[1], res);
                break;
            case What::EffectIds:
                s.take_effect_ids(st.params[1], st.extra, res);
                break;
            case What::RunIndexRows:
                s.take_run_index_rows(st.params[1], res);
                break;
            case What::LockSession:
            case What::AfterSessionHold:
            case What::Begin:
            case What::LockTransaction:
            case What::UnlockSession:
            case What::ResolveOwner:
            case What::ResolveLineage:
            case What::ResolveRun:
            case What::ResolveRunLineage:
            case What::LockLineageRef:
            case What::LockRunRef:
            case What::LockRelationRef:
            case What::Generations:
            case What::RunLineageGenerations:
            case What::Injected:
            case What::Generation:
            case What::RelationHead:
            case What::RelationRow:
            case What::Segments:
            case What::Ref:
            case What::ReencodedStream:
            case What::Commit:
                break;
        }
    }
}

StreamPresence PostgresSeededLayout::presence(record_v3::StreamKind kind, std::string_view id) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::Presence);
    return s.memo(s.presences, std::pair<StreamKind, std::string>{kind, std::string(id)}, "stream presence", [&] {
        switch (kind) {
            case StreamKind::Run: return run_stream_presence(s.connection, s.owner_scope, id);
            case StreamKind::Lineage: return lineage_stream_presence(s.connection, s.owner_scope, id);
            case StreamKind::Relation: return relation_stream_presence(s.connection, s.owner_scope, id);
            case StreamKind::CoreThread: break;
        }
        throw std::invalid_argument("PostgreSQL v3 layout does not hold CoreThread streams");
    });
}

void PostgresSeededLayout::validate_loaded_presences() const {
    const Impl& s = *impl_;
    for (const auto& [stream, stream_presence] : s.presences) {
        (void)stream;
        (void)route_stream(stream_presence);
    }
}

// ---- the second batch -----------------------------------------------------------------------------------------

void PostgresSeededLayout::read_second_batch(PGconn* connection, const PostgresV3Codec& codec,
                                             const PostgresSeedRequest& request, bool use_pipeline) {
    enable_v3_prepared_statements(connection);
    Impl& s = *impl_;
    if (!s.seeding) return;
    // The identity rows to insert: the owner, then each entity the write creates that the seed found absent.
    const bool owner_absent = !s.owner || !s.owner->has_value();
    const auto absent = [&](const auto& by_id, const std::string& id) {
        if (owner_absent) return true;
        const auto found = by_id.find(OwnerId{**s.owner, id});
        return found == by_id.end() || !found->second;
    };
    struct Insert {
        std::string_view sql;
        std::string      id;
        bool             run   = false;
        bool             owner = false;
    };
    std::vector<Insert> inserts;
    std::set<std::string> named;
    for (const auto& id : request.new_runs) {
        if (absent(s.runs_by_id, id) && named.insert("r" + id).second) inserts.push_back({schema::kInsertRunByScopeSql, id, true});
    }
    for (const auto& id : request.new_lineages) {
        if (absent(s.lineages_by_id, id) && named.insert("l" + id).second)
            inserts.push_back({schema::kInsertLineageByScopeSql, id, false});
    }
    if (owner_absent && !inserts.empty()) inserts.insert(inserts.begin(), Insert{schema::kInsertOwnerWithGcStateSql, {}, false, true});

    // The peers of the write-time point-read target segments, with the segments of each peer's frame and first seq.
    std::vector<SegmentKey> wanted;
    if (!owner_absent) {
        const std::uint64_t  span = std::max<std::uint64_t>(1, codec.longest_frame());
        std::set<SegmentKey> peer_targets;
        for (const auto& [run_ord, ref] : s.run_refs) {
            if (!ref) continue;
            peer_targets.insert(SegmentKey{StreamKind::Run, run_ord, ref->sequence});
            if (ref->lease_segment_sequence) {
                peer_targets.insert(SegmentKey{StreamKind::Run, run_ord, *ref->lease_segment_sequence});
            }
            if (ref->latest_command_sequence) {
                peer_targets.insert(SegmentKey{StreamKind::Run, run_ord, *ref->latest_command_sequence});
            }
        }
        for (const auto& [lin_ord, ref] : s.lineage_refs) {
            if (ref) peer_targets.insert(SegmentKey{StreamKind::Lineage, lin_ord, ref->sequence});
        }
        for (const auto& [parent_ord, ref] : s.relation_refs) {
            if (ref) peer_targets.insert(SegmentKey{StreamKind::Relation, parent_ord, ref->sequence});
        }
        for (const auto& [key, loc] : s.generations) {
            if (!loc) continue;
            peer_targets.insert(SegmentKey{StreamKind::Lineage, std::get<1>(key), loc->lineage_segment_sequence});
            peer_targets.insert(SegmentKey{StreamKind::Run, loc->run_ordinal, loc->run_segment_sequence});
        }
        for (const auto& [key, seq] : s.effects) {
            if (seq) peer_targets.insert(SegmentKey{StreamKind::Run, std::get<1>(key), *seq});
        }
        for (const auto& [key, seq] : s.capsules) {
            if (seq) peer_targets.insert(SegmentKey{StreamKind::Run, std::get<1>(key), *seq});
        }
        for (const auto& [key, seq] : s.syntheses) {
            if (seq) peer_targets.insert(SegmentKey{StreamKind::Run, std::get<1>(key), *seq});
        }
        for (const auto& [rel_key, seqs] : s.child_rows) {
            for (const std::uint64_t seq : seqs) {
                peer_targets.insert(SegmentKey{StreamKind::Relation, rel_key.first, seq});
            }
        }
        for (const auto& [rel_key, seq] : s.newest_child_rows) {
            if (seq) peer_targets.insert(SegmentKey{StreamKind::Relation, rel_key.first, *seq});
        }

        std::set<SegmentKey> keys;
        for (const SegmentKey& target : peer_targets) {
            if (s.segments.find(target) == s.segments.end() && !s.fresh(target.kind, target.subject)) {
                std::uint64_t target_first = 1;
                if (const auto it = s.first_sequences.find(memory_v3::StreamId{target.kind, target.subject});
                    it != s.first_sequences.end() && it->second && *it->second > 0) {
                    target_first = *it->second;
                }
                insert_frame_window(keys, target, span, target_first);
                continue;
            }
            const auto seg_it = s.segments.find(target);
            if (seg_it == s.segments.end() || !seg_it->second || !seg_it->second->peers) continue;
            for (const auto& peer : stored_peers(*seg_it->second->peers)) {
                std::uint64_t peer_first = 1;
                if (const auto it = s.first_sequences.find(memory_v3::StreamId{peer.kind, peer.subject});
                    it != s.first_sequences.end() && it->second && *it->second > 0) {
                    peer_first = *it->second;
                }
                insert_frame_window(keys, SegmentKey{peer.kind, peer.subject, peer.sequence}, span, peer_first);
            }
        }
        for (const auto& key : keys) {
            if (s.segments.find(key) == s.segments.end() && !s.fresh(key.kind, key.subject)) wanted.push_back(key);
        }
    }
    // The refs of the peers' streams that the seed does not hold; a stream whose ordinal no row holds is held absent
    // without a statement.
    std::vector<std::pair<StreamKind, std::uint64_t>> peer_refs;
    std::vector<std::string>                          ref_ordinals;
    for (const auto& key : wanted) {
        const bool held = key.kind == StreamKind::Run        ? s.run_refs.count(key.subject) != 0
                          : key.kind == StreamKind::Relation ? s.relation_refs.count(key.subject) != 0
                                                             : s.lineage_refs.count(key.subject) != 0;
        const std::pair<StreamKind, std::uint64_t> stream{key.kind, key.subject};
        if (held || std::find(peer_refs.begin(), peer_refs.end(), stream) != peer_refs.end()) continue;
        (void)ref_by_ordinal_sql(stream.first);  // refuses a kind this layout does not hold, before anything is sent
        auto ordinal = format_stored_ordinal(stream.second);
        if (!ordinal) {
            s.hold_absent_stream(stream);
            continue;
        }
        peer_refs.push_back(stream);
        ref_ordinals.push_back(std::move(*ordinal));
    }
    if (inserts.empty() && wanted.empty()) return;

    std::vector<std::vector<detail::PgParam>> params;
    for (const auto& in : inserts) {
        std::vector<detail::PgParam> p{detail::PgParam::text(s.owner_scope)};
        if (!in.owner) p.push_back(detail::PgParam::text(in.id));
        params.push_back(std::move(p));
    }
    std::string        owner_text;
    SegmentFetchArrays arrays;
    if (!wanted.empty()) {
        owner_text = std::to_string(**s.owner);
        arrays     = segment_fetch_arrays(wanted);
    }
    const std::array<detail::PgParam, 4> fetch_params{detail::PgParam::text(owner_text), detail::PgParam::text(arrays.kinds),
                                                      detail::PgParam::text(arrays.subjects),
                                                      detail::PgParam::text(arrays.sequences)};
    std::vector<detail::PipelineResult> results;
    const auto                          ref_sql = ref_by_ordinal_sql;
#ifdef LIBPQ_HAS_PIPELINING
    if (use_pipeline && detail::pipeline_mode_supported()) {
        detail::PgPipeline pipeline(connection);
        for (std::size_t i = 0; i < inserts.size(); ++i) pipeline.send(inserts[i].sql, params[i]);
        if (!wanted.empty()) pipeline.send(schema::kFetchSegmentsSql, fetch_params, detail::PgWireFormat::Binary);
        for (std::size_t i = 0; i < peer_refs.size(); ++i) {
            const std::array<detail::PgParam, 1> p{detail::PgParam::text(ref_ordinals[i])};
            pipeline.send(ref_sql(peer_refs[i].first), p);
        }
        results = pipeline.finish();
    } else
#endif
    {
        for (std::size_t i = 0; i < inserts.size(); ++i) {
            results.push_back(detail::exec_params_formatted(connection, inserts[i].sql, params[i]));
            if (!answered(results.back().get())) break;
        }
        if (!wanted.empty() && (results.empty() || answered(results.back().get()))) {
            results.push_back(detail::exec_params_formatted(connection, schema::kFetchSegmentsSql, fetch_params,
                                                            detail::PgWireFormat::Binary));
        }
        for (std::size_t i = 0; i < peer_refs.size() && (results.empty() || answered(results.back().get())); ++i) {
            const std::array<detail::PgParam, 1> p{detail::PgParam::text(ref_ordinals[i])};
            results.push_back(detail::exec_params_formatted(connection, ref_sql(peer_refs[i].first), p));
        }
    }
    const std::size_t sent = inserts.size() + (wanted.empty() ? 0U : 1U) + peer_refs.size();
    for (std::size_t i = 0; i < sent; ++i) {
        require_answer(connection, i < results.size() ? results[i].get() : nullptr, "PostgreSQL v3 write seed (second batch)");
    }
    for (std::size_t i = 0; i < inserts.size(); ++i) {
        PGresult* const res = results[i].get();
        // A row the insert did not return exists already in the write's snapshot although the seed found it absent:
        // a defect of the seed, counted; the stage finds the row with a statement.
        if (PQntuples(res) == 0) {
            if (s.lock_mode == PostgresOwnerLock::SharedXact || s.lock_mode == PostgresOwnerLock::ExclusiveXact) {
                if (s.last_cache) s.last_cache->invalidate_owner(s.owner_scope);
                rollback_and_retry(connection, "concurrent identity row creation: " +
                                                   (inserts[i].owner ? s.owner_scope : inserts[i].id));
            }
            s.miss("identity row of " + (inserts[i].owner ? s.owner_scope : inserts[i].id));
            continue;
        }
        const std::uint64_t ordinal = text_u64(res, 0, 0);
        if (inserts[i].owner) {
            s.owner = ordinal;
            continue;
        }
        if (!s.owner || !s.owner->has_value()) continue;
        const OwnerId key{**s.owner, inserts[i].id};
        if (inserts[i].run) {
            s.runs_by_id[key]       = ordinal;
            s.run_owners[ordinal]   = **s.owner;
            s.run_lineages[ordinal] = std::nullopt;
            s.fresh_runs.insert(ordinal);
        } else {
            s.lineages_by_id[key]     = ordinal;
            s.lineage_owners[ordinal] = **s.owner;
            s.fresh_lineages.insert(ordinal);
        }
    }
    // The peers' segments and their streams' refs, read as a read's widened statements read them.
    if (!wanted.empty()) s.take_fetched_segments(wanted, results[inserts.size()].get());
    const std::size_t refs_at = inserts.size() + (wanted.empty() ? 0U : 1U);
    for (std::size_t i = 0; i < peer_refs.size(); ++i) s.take_ref(peer_refs[i], results[refs_at + i].get());
}

void PostgresSeededLayout::hand_ordinals_to(PostgresStage& stage) const {
    const Impl& s = *impl_;
    if (!s.owner || !s.owner->has_value()) return;
    stage.know_owner(s.owner_scope, **s.owner);
    for (const auto& [key, ordinal] : s.runs_by_id) {
        if (ordinal && key.first == **s.owner) stage.know_run(key.first, key.second, *ordinal);
    }
    for (const auto& [key, ordinal] : s.lineages_by_id) {
        if (ordinal && key.first == **s.owner) stage.know_lineage(key.first, key.second, *ordinal);
    }
    for (const auto& [stream, seq] : s.first_sequences) {
        if (seq && *seq > 0) stage.know_first_sequence(stream.kind, stream.subject, *seq);
    }
    for (const auto& [subject, ref] : s.run_refs) {
        if (ref) stage.know_from_v2(StreamKind::Run, subject, ref->from_v2);
    }
    for (const auto& [subject, ref] : s.lineage_refs) {
        if (ref) stage.know_from_v2(StreamKind::Lineage, subject, ref->from_v2);
    }
    for (const auto& [subject, ref] : s.relation_refs) {
        if (ref) stage.know_from_v2(StreamKind::Relation, subject, ref->from_v2);
    }
}

// ---- the reads of the store -----------------------------------------------------------------------------------

void PostgresSeededLayout::read_snapshot(PGconn* connection, PostgresV3Codec& codec, const PostgresReadRequest& request,
                                         PostgresReadForm form, const PostgresReadWidening& widen, bool use_pipeline,
                                         std::span<const std::string> after_snapshot, bool* fail_pipeline_leave) {
    enable_v3_prepared_statements(connection);
    Impl& s      = *impl_;
    s.base.clear_shared_blob_presence_cache();
    s.connection = connection;
    using What   = PostgresSeedStatement;
    struct Statement {
        What                                     what;
        std::string_view                         sql;
        std::vector<std::string>                 params;
        detail::PgWireFormat                     format = detail::PgWireFormat::Binary;
        std::vector<SegmentKey>                  keys   = {};  // the keys a segment fetch asks for
        std::pair<StreamKind, std::uint64_t>     stream = {};  // the stream a ref statement reads
        std::uint64_t                            generation = 0;  // the generation a generation's read names
        std::vector<std::string>                 digests = {};    // the shared-blob digests a widened read asks for
    };
    const std::string      frame = std::to_string(std::max<std::uint64_t>(1, codec.longest_frame()));
    const std::string&     owner = s.owner_scope;
    std::vector<Statement> batch;
    batch.push_back({What::Begin, schema::kBeginRepeatableReadOnlySql, {}, detail::PgWireFormat::Text});
    // The profile statement is the first that is not a transaction control statement: it takes the snapshot.
    batch.push_back({What::Profiles, schema::kSelectCodecProfilesSql, {}, detail::PgWireFormat::Text});
    for (const auto& sql : after_snapshot) batch.push_back({What::Injected, sql, {}, detail::PgWireFormat::Text});
    std::set<std::string> runs(request.runs.begin(), request.runs.end());
    runs.insert(widen.run_ids.begin(), widen.run_ids.end());
    const std::set<std::string> index_rows(request.run_index_rows.begin(), request.run_index_rows.end());
    const std::set<std::string> lineage_generations(request.run_lineage_generations.begin(),
                                                    request.run_lineage_generations.end());
    for (const auto& id : runs) {
        // A run the read names because a closed read lacked its ordinal is asked for whole, as a read that names it does.
        const bool lacked = widen.run_ids.count(id) != 0;
        batch.push_back({What::Run, schema::kReadRunSql, {owner, id, frame}});
        if (lacked || index_rows.count(id) != 0) {
            batch.push_back({What::RunIndexRows, schema::kSeedRunIndexRowsSql, {owner, id, frame}});
        }
        if (lacked || lineage_generations.count(id) != 0) {
            batch.push_back({What::RunLineageGenerations, kRunLineageGenerationsOfARead, {owner, id}});
        }
    }
    for (const auto& id : request.run_lineages) {
        batch.push_back({What::RunLineage, schema::kSeedRunLineageSql, {owner, id, frame}});
    }
    std::set<std::string> lineages(request.lineages.begin(), request.lineages.end());
    lineages.insert(widen.lineage_ids.begin(), widen.lineage_ids.end());
    for (const auto& g : request.generations) {
        if (!format_stored_ordinal(g.generation)) lineages.insert(g.lineage_id);
    }
    for (const auto& id : lineages) {
        batch.push_back({What::Lineage, schema::kSeedLineageSql, {owner, id, frame}});
        batch.push_back({What::Generations, schema::kSeedGenerationsSql, {owner, id}});
    }
    for (const auto& g : request.generations) {
        auto ordinal = format_stored_ordinal(g.generation);
        if (!ordinal) continue;
        Statement st{What::Generation, schema::kReadGenerationSql,
                     {owner, g.lineage_id, std::move(*ordinal), frame}};
        st.generation = g.generation;
        batch.push_back(std::move(st));
    }
    for (const auto& id : request.relation_heads) {
        batch.push_back({What::RelationHead, schema::kReadRelationHeadSql, {owner, id, frame}});
    }
    for (const auto& row : request.relation_rows) {
        batch.push_back({What::RelationRow, schema::kReadRelationRowSql, {owner, row.parent_run_id, row.child_run_id, frame}});
    }
    // What a closed read of the same request lacked: the segments with their windows, in fetches of the declared size,
    // and the refs of their streams, each with the owner its row names. The keys and refs are checked as the base layout
    // checks them, before anything is sent: a kind it holds no segments of is refused, a key no row can hold is asked
    // as one no row has, and a ref whose ordinal no row can hold is held absent without a statement.
    if (widen.owner) {
        const std::string owner_text = std::to_string(*widen.owner);
        std::vector<SegmentKey> keys(widen.segments.begin(), widen.segments.end());
        const std::size_t chunk = std::max<std::size_t>(1U, schema::kFetchBatchKeys);
        for (std::size_t at = 0; at < keys.size(); at += chunk) {
            Statement st{What::Segments, schema::kFetchSegmentsSql, {}, detail::PgWireFormat::Binary};
            st.keys.assign(keys.begin() + static_cast<std::ptrdiff_t>(at),
                           keys.begin() + static_cast<std::ptrdiff_t>(std::min(keys.size(), at + chunk)));
            SegmentFetchArrays arrays = segment_fetch_arrays(st.keys);
            st.params = {owner_text, std::move(arrays.kinds), std::move(arrays.subjects), std::move(arrays.sequences)};
            batch.push_back(std::move(st));
        }
        for (const auto& stream : widen.refs) {
            const std::string_view sql     = ref_by_ordinal_sql(stream.first);
            auto                   ordinal = format_stored_ordinal(stream.second);
            if (!ordinal) {
                s.hold_absent_stream(stream);
                continue;
            }
            batch.push_back({What::Ref, sql, {std::move(*ordinal)}, detail::PgWireFormat::Text, {}, stream});
        }
        for (const auto& stream : widen.reencoded_streams) {
            if (stream.kind != StreamKind::Run && stream.kind != StreamKind::Relation) {
                s.reencoded_streams.emplace(stream, std::nullopt);
                continue;
            }
            const auto* kind_entry = record_v3::find_stream_kind(stream.kind);
            auto        ordinal    = format_stored_ordinal(stream.subject);
            if (kind_entry == nullptr || !ordinal) {
                s.reencoded_streams.emplace(stream, std::nullopt);
                continue;
            }
            batch.push_back({What::ReencodedStream,
                             schema::kSelectReencodedStreamSql,
                             {owner_text, std::to_string(kind_entry->code), std::move(*ordinal)},
                             detail::PgWireFormat::Text,
                             {},
                             {stream.kind, stream.subject}});
        }
        if (!widen.shared_blobs.empty()) {
            std::vector<std::string> digests(widen.shared_blobs.begin(), widen.shared_blobs.end());
            std::string              bytea_array = "{";
            for (std::size_t idx = 0; idx < digests.size(); ++idx) {
                if (idx > 0) bytea_array.push_back(',');
                bytea_array += "\"\\\\x";
                append_lower_hex(bytea_array, digests[idx]);
                bytea_array.push_back('"');
            }
            bytea_array.push_back('}');
            Statement st{What::SharedBlobs,
                         schema::kSelectSharedBlobsBatchSql,
                         {owner_text, std::move(bytea_array)},
                         detail::PgWireFormat::Binary};
            st.digests = std::move(digests);
            batch.push_back(std::move(st));
        }
    }
    if (form == PostgresReadForm::Closed) {
        batch.push_back({What::Commit, schema::kCommitSql, {}, detail::PgWireFormat::Text});
    }

    // Every parameter of the read is made before anything is sent (the batch no longer changes, so the parameters'
    // views of its strings stay valid): a value the protocol cannot carry, a zero byte or a length above its bind limit,
    // is refused here with nothing sent and the session as it was.
    std::vector<std::vector<detail::PgParam>> wire;
    wire.reserve(batch.size());
    for (const auto& st : batch) {
        std::vector<detail::PgParam> params;
        params.reserve(st.params.size());
        for (const auto& p : st.params) params.push_back(detail::PgParam::text(p));
        wire.push_back(std::move(params));
    }
    s.note_sent(batch);
    std::vector<detail::PipelineResult> results;
#ifdef LIBPQ_HAS_PIPELINING
    if (use_pipeline && detail::pipeline_mode_supported()) {
        detail::PgPipeline pipeline(connection, fail_pipeline_leave);
        for (std::size_t i = 0; i < batch.size(); ++i) pipeline.send(batch[i].sql, wire[i], batch[i].format);
        results = pipeline.finish();
    } else
#endif
    {
        (void)fail_pipeline_leave;
        for (std::size_t i = 0; i < batch.size(); ++i) {
            results.push_back(detail::exec_params_formatted(connection, batch[i].sql, wire[i], batch[i].format));
            if (!answered(results.back().get())) break;
        }
    }
    for (std::size_t i = 0; i < batch.size(); ++i) {
        if (i < results.size() && answered(results[i].get())) continue;
        // The transaction a refused statement leaves open (or in a failed state) is rolled back before the refusal
        // is reported; a rollback that fails ends the session.
        try {
            if (PQtransactionStatus(connection) != PQTRANS_IDLE) {
                const auto rolled = detail::exec_params_formatted(connection, schema::kRollbackSql, std::span<const detail::PgParam>{});
                if (!answered(rolled.get())) detail::reset_pg_connection(connection);
            }
        } catch (...) {
            detail::reset_pg_connection(connection);
        }
        require_answer(connection, i < results.size() ? results[i].get() : nullptr, "PostgreSQL v3 read");
        throw std::runtime_error("PostgreSQL v3 read was answered for fewer statements than it sent");
    }

    s.closed = form == PostgresReadForm::Closed;
    for (std::size_t i = 0; i < batch.size(); ++i) {
        const Statement& st  = batch[i];
        PGresult* const  res = results[i].get();
        switch (st.what) {
            case What::Profiles: codec.reload_profiles_from(res); break;
            case What::Run: s.take_read_run(st.params[1], res); break;
            case What::RunIndexRows: s.take_run_index_rows(st.params[1], res); break;
            case What::RunLineageGenerations: {
                std::optional<std::uint64_t> lineage;
                if (s.owner && s.owner->has_value()) {
                    if (const auto run = s.runs_by_id.find(OwnerId{**s.owner, st.params[1]});
                        run != s.runs_by_id.end() && run->second) {
                        if (const auto l = s.run_lineages.find(*run->second); l != s.run_lineages.end()) lineage = l->second;
                    }
                }
                s.take_generations(lineage, res);
                break;
            }
            case What::RunLineage: (void)s.take_lineage(res); break;
            case What::Lineage: {
                const auto lineage = s.take_lineage(res);
                if (i + 1 < batch.size() && batch[i + 1].what == What::Generations) {
                    s.take_generations(lineage, results[i + 1].get());
                }
                break;
            }
            case What::Generation: s.take_generation_row(st.generation, res); break;
            case What::RelationHead: s.take_relation(st.params[1], res, Impl::RelationColumns::ChildIds, {}, 15); break;
            case What::RelationRow: s.take_relation(st.params[1], res, Impl::RelationColumns::ChildRow, st.params[2], 16); break;
            case What::Segments: s.take_fetched_segments(st.keys, res); break;
            case What::Ref: s.take_ref(st.stream, res); break;
            case What::ReencodedStream: s.take_reencoded_stream(st.stream, res); break;
            case What::SharedBlobs:
                if (widen.owner) s.take_shared_blobs(*widen.owner, st.digests, res);
                break;
            case What::Begin:
            case What::Injected:
            case What::Generations:
            case What::Commit:
            case What::LockSession:
            case What::AfterSessionHold:
            case What::LockTransaction:
            case What::UnlockSession:
            case What::ResolveOwner:
            case What::ResolveLineage:
            case What::ResolveRun:
            case What::ResolveRunLineage:
            case What::LockLineageRef:
            case What::LockRunRef:
            case What::LockRelationRef:
            case What::TransactionId:
            case What::Relation:
            case What::Children:
            case What::EffectIds: break;
        }
    }
    // The refs the read's statements read by id, to an observer of the layout's ref reads (each read inside the read's
    // transaction). Refs a widened read reads by ordinal carry no id and are not reported.
    if (!s.base.has_active_ref_read_observer() || !s.owner || !s.owner->has_value()) return;
    using Observation  = PostgresLayoutSource::RefReadObservation;
    using Kind         = PostgresLayoutSource::RefReadKind;
    const auto ordinal = [&](const auto& by_id, const std::string& id) -> std::optional<std::uint64_t> {
        const auto found = by_id.find(OwnerId{**s.owner, id});
        return found == by_id.end() ? std::nullopt : found->second;
    };
    const auto simple = [&](const auto& refs, std::optional<std::uint64_t> subject, Kind kind, const std::string& id) {
        Observation o{kind, owner, id, {}, std::nullopt, std::nullopt, {}, true};
        if (subject) {
            if (const auto ref = refs.find(*subject); ref != refs.end() && ref->second) {
                o.sequence = ref->second->sequence;
                o.head_id  = ref->second->head_id;
            }
        }
        s.base.emit_ref_read_as_read(std::move(o));
    };
    for (std::size_t i = 0; i < batch.size(); ++i) {
        const Statement& st = batch[i];
        switch (st.what) {
            case What::Run: {
                Observation o{Kind::Run, owner, st.params[1], {}, std::nullopt, std::nullopt, {}, true};
                if (const auto run = ordinal(s.runs_by_id, st.params[1])) {
                    if (const auto ref = s.run_refs.find(*run); ref != s.run_refs.end() && ref->second) {
                        o.sequence = ref->second->sequence;
                        o.fence    = ref->second->fence;
                        o.head_id  = ref->second->head_id;
                    }
                }
                s.base.emit_ref_read_as_read(std::move(o));
                break;
            }
            case What::Lineage:
            case What::Generation:
                simple(s.lineage_refs, ordinal(s.lineages_by_id, st.params[1]), Kind::Lineage, st.params[1]);
                break;
            case What::RunLineage: {
                PGresult* const res = results[i].get();
                if (PQntuples(res) == 0 || is_null(res, 0, 2)) break;
                const std::string id = binary_bytes(res, 0, 2);
                simple(s.lineage_refs, ordinal(s.lineages_by_id, id), Kind::Lineage, id);
                break;
            }
            case What::RelationHead:
                simple(s.relation_refs, ordinal(s.runs_by_id, st.params[1]), Kind::RelationParent, st.params[1]);
                break;
            case What::RelationRow: {
                const auto parent = ordinal(s.runs_by_id, st.params[1]);
                simple(s.relation_refs, parent, Kind::RelationParent, st.params[1]);
                Observation o{Kind::RelationRow, owner, st.params[1], st.params[2], std::nullopt, std::nullopt, {}, true};
                if (const auto child = ordinal(s.runs_by_id, st.params[2]); parent && child) {
                    if (const auto row = s.newest_child_rows.find({*parent, *child}); row != s.newest_child_rows.end()) {
                        o.sequence = row->second;
                    }
                }
                s.base.emit_ref_read_as_read(std::move(o));
                break;
            }
            default: break;
        }
    }
}

PostgresReadWidening PostgresSeededLayout::widening(const PostgresV3Codec& codec) const {
    const Impl&          s = *impl_;
    PostgresReadWidening w = s.wants;
    if (s.owner && s.owner->has_value()) w.owner = **s.owner;
    if (!w.owner && (!w.reencoded_streams.empty() || !w.shared_blobs.empty())) w.open = true;
    if (w.segments.empty() && w.refs.empty()) return w;
    // Each missed segment with the frame window that ends at it, and the peers of every segment the read held, each
    // with its window, plus the refs of their streams (the write seed's second batch reads peers the same way).
    const std::uint64_t span = std::max<std::uint64_t>(1, codec.longest_frame());
    std::set<SegmentKey> keys;
    const auto add_window = [&](const SegmentKey& end) {
        std::uint64_t first_seq = 1;
        if (const auto it = s.first_sequences.find(memory_v3::StreamId{end.kind, end.subject});
            it != s.first_sequences.end() && it->second && *it->second > 0) {
            first_seq = *it->second;
        }
        insert_frame_window(keys, end, span, first_seq);
        w.refs.insert({end.kind, end.subject});
    };
    for (const auto& key : s.wants.segments) add_window(key);
    for (const auto& [key, stored] : s.segments) {
        if (!stored || !stored->peers) continue;
        for (const auto& peer : stored_peers(*stored->peers)) add_window(SegmentKey{peer.kind, peer.subject, peer.sequence});
    }
    w.segments = std::move(keys);
    return w;
}

const std::string& PostgresSeededLayout::transaction_id() const noexcept { return impl_->transaction_id; }

bool PostgresSeededLayout::covers_lock(record_v3::StreamKind kind, std::string_view id,
                                       transition::TransitionReads::Lock lock) const noexcept {
    if (lock == transition::TransitionReads::Lock::None) return true;
    const Impl& s  = *impl_;
    const auto  it = s.locked_streams.find(std::pair<StreamKind, std::string>{kind, std::string(id)});
    if (it == s.locked_streams.end()) return false;
    if (lock == transition::TransitionReads::Lock::Update) return it->second == transition::LockMode::Update;
    return true;
}

PostgresCommittedOrdinals PostgresSeededLayout::committed_ordinals() const {
    const Impl&               s = *impl_;
    PostgresCommittedOrdinals out;
    out.owner_scope = s.owner_scope;
    if (!s.owner || !s.owner->has_value()) return out;
    out.owner = **s.owner;
    std::map<std::uint64_t, std::string> lineage_id_by_ord;
    for (const auto& [key, ord] : s.lineages_by_id) {
        if (ord && key.first == **s.owner) {
            out.lineages.emplace_back(key.second, *ord);
            lineage_id_by_ord.emplace(*ord, key.second);
        }
    }
    for (const auto& [key, ord] : s.runs_by_id) {
        if (!ord || key.first != **s.owner) continue;
        out.runs.emplace_back(key.second, *ord);
        if (const auto rl = s.run_lineages.find(*ord); rl != s.run_lineages.end() && rl->second) {
            if (const auto lid = lineage_id_by_ord.find(*rl->second); lid != lineage_id_by_ord.end()) {
                out.run_lineages.emplace_back(key.second, *rl->second, lid->second);
            }
        }
    }
    out.lineage_active_runs     = s.discovered_active_runs;
    out.lineage_generation_runs = s.discovered_generation_runs;
    return out;
}

std::optional<std::uint64_t> PostgresSeededLayout::owner_ordinal() const noexcept {
    const Impl& s = *impl_;
    return (s.owner && s.owner->has_value()) ? *s.owner : std::nullopt;
}
std::uint64_t PostgresSeededLayout::misses() const noexcept { return impl_->misses; }
std::string   PostgresSeededLayout::last_miss() const { return impl_->last_miss; }
std::uint64_t PostgresSeededLayout::history_reads() const noexcept { return impl_->history_reads; }

// ---- V3LayoutSource -----------------------------------------------------------------------------------------------

std::uint64_t PostgresSeededLayout::serial() const noexcept { return impl_->base.serial(); }
bool PostgresSeededLayout::has_external_writers() const noexcept { return impl_->base.has_external_writers(); }
bool PostgresSeededLayout::has_data_version() const noexcept { return impl_->base.has_data_version(); }

std::optional<std::uint64_t> PostgresSeededLayout::find_owner(std::string_view owner_scope) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::Owner);
    if (owner_scope == s.owner_scope) {
        if (!s.owner) {
            s.miss("owner");
            s.owner = s.base.find_owner(owner_scope);
        }
        return *s.owner;
    }
    s.miss("another owner");
    return s.base.find_owner(owner_scope);
}

std::optional<std::uint64_t> PostgresSeededLayout::find_run(std::uint64_t owner, std::string_view run_id) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::RunOrdinal);
    return s.memo(s.runs_by_id, OwnerId{owner, std::string(run_id)}, "run ordinal of " + std::string(run_id),
                  [&] { return s.base.find_run(owner, run_id); },
                  [&](PostgresReadWidening& w) { w.run_ids.emplace(run_id); });
}

std::optional<std::uint64_t> PostgresSeededLayout::find_lineage(std::uint64_t owner, std::string_view lineage_id) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::LineageOrdinal);
    return s.memo(s.lineages_by_id, OwnerId{owner, std::string(lineage_id)}, "lineage ordinal of " + std::string(lineage_id),
                  [&] { return s.base.find_lineage(owner, lineage_id); },
                  [&](PostgresReadWidening& w) { w.lineage_ids.emplace(lineage_id); });
}

std::optional<std::uint64_t> PostgresSeededLayout::run_owner(std::uint64_t run_ordinal) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::RunOwner);
    return s.memo(s.run_owners, run_ordinal, "run owner", [&] { return s.base.run_owner(run_ordinal); });
}

std::optional<std::uint64_t> PostgresSeededLayout::lineage_owner(std::uint64_t lineage_ordinal) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::LineageOwner);
    return s.memo(s.lineage_owners, lineage_ordinal, "lineage owner",
                  [&] { return s.base.lineage_owner(lineage_ordinal); });
}

std::optional<std::uint64_t> PostgresSeededLayout::run_lineage(std::uint64_t run_ordinal) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::RunLineage);
    return s.memo(s.run_lineages, run_ordinal, "run lineage", [&] { return s.base.run_lineage(run_ordinal); });
}

bool PostgresSeededLayout::has_owner(std::uint64_t owner_ordinal) const {
    impl_->note(PostgresSeedLookup::Owner);
    const Impl& s = *impl_;
    if (s.owner && s.owner->has_value() && **s.owner == owner_ordinal) return true;
    impl_->miss("owner by ordinal");
    return s.base.has_owner(owner_ordinal);
}

std::uint64_t PostgresSeededLayout::next_ordinal(memory_v3::OrdinalSpace space) const {
    return impl_->base.next_ordinal(space);
}

std::optional<memory_v3::RunRef> PostgresSeededLayout::run_ref(std::uint64_t run_ordinal) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::RunRef);
    if (s.fresh_runs.count(run_ordinal)) return std::nullopt;
    return s.memo(s.run_refs, run_ordinal, "run ref", [&] { return s.base.run_ref(run_ordinal); },
                  [&](PostgresReadWidening& w) { w.refs.emplace(StreamKind::Run, run_ordinal); });
}

std::optional<memory_v3::RelationRef> PostgresSeededLayout::relation_ref(memory_v3::RelationSubject subject) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::RelationRef);
    if (s.fresh_runs.count(subject.ordinal)) return std::nullopt;
    return s.memo(s.relation_refs, subject.ordinal, "relation ref", [&] { return s.base.relation_ref(subject); },
                  [&](PostgresReadWidening& w) { w.refs.emplace(StreamKind::Relation, subject.ordinal); });
}

std::optional<memory_v3::LineageRef> PostgresSeededLayout::lineage_ref(std::uint64_t lineage_ordinal) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::LineageRef);
    if (s.fresh_lineages.count(lineage_ordinal)) return std::nullopt;
    return s.memo(s.lineage_refs, lineage_ordinal, "lineage ref", [&] { return s.base.lineage_ref(lineage_ordinal); },
                  [&](PostgresReadWidening& w) { w.refs.emplace(StreamKind::Lineage, lineage_ordinal); });
}

std::optional<std::uint64_t> PostgresSeededLayout::effect_id_segment(std::uint64_t owner, std::uint64_t run,
                                                                     std::string_view effect_id_digest) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::EffectRow);
    if (s.fresh_runs.count(run)) return std::nullopt;
    return s.memo(s.effects, std::tuple{owner, run, std::string(effect_id_digest)}, "effect id",
                  [&] { return s.base.effect_id_segment(owner, run, effect_id_digest); });
}

std::optional<std::uint64_t> PostgresSeededLayout::capsule_segment(std::uint64_t owner, std::uint64_t source_run,
                                                                   std::string_view lineage_head_digest) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::CapsuleRow);
    if (s.fresh_runs.count(source_run)) return std::nullopt;
    return s.memo(s.capsules, std::tuple{owner, source_run, std::string(lineage_head_digest)}, "capsule",
                  [&] { return s.base.capsule_segment(owner, source_run, lineage_head_digest); });
}

std::optional<std::uint64_t> PostgresSeededLayout::synthesis_head_segment(std::uint64_t owner, std::uint64_t run,
                                                                          std::string_view head_id_digest) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::SynthesisRow);
    if (s.fresh_runs.count(run)) return std::nullopt;
    return s.memo(s.syntheses, std::tuple{owner, run, std::string(head_id_digest)}, "synthesis head",
                  [&] { return s.base.synthesis_head_segment(owner, run, head_id_digest); });
}

std::optional<memory_v3::GenerationLocator> PostgresSeededLayout::generation(std::uint64_t owner, std::uint64_t lineage,
                                                                             std::uint64_t generation_ordinal) const {
    Impl&      s   = *impl_;
    s.note(PostgresSeedLookup::Generation);
    if (!format_stored_ordinal(generation_ordinal)) return std::nullopt;
    const auto key = std::tuple{owner, lineage, generation_ordinal};
    if (s.fresh_lineages.count(lineage)) return std::nullopt;
    if (s.generations_complete.count(lineage) && s.generations.find(key) == s.generations.end()) return std::nullopt;
    return s.memo(s.generations, key, "generation",
                  [&] { return s.base.generation(owner, lineage, generation_ordinal); });
}

std::optional<std::uint64_t> PostgresSeededLayout::child_segment(std::uint64_t owner, memory_v3::RelationSubject parent,
                                                                 std::uint64_t child_run) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::ChildRow);
    if (s.fresh_runs.count(parent.ordinal) || s.fresh_runs.count(child_run)) return std::nullopt;
    if (const auto newest = s.newest_child_rows.find({parent.ordinal, child_run}); newest != s.newest_child_rows.end()) {
        return newest->second;
    }
    if (const auto rows = s.child_rows.find({parent.ordinal, child_run}); rows != s.child_rows.end()) {
        if (rows->second.empty()) return std::nullopt;
        return *std::max_element(rows->second.begin(), rows->second.end());
    }
    if (s.complete_children.count(parent.ordinal)) return std::nullopt;
    s.miss("child row");
    return s.base.child_segment(owner, parent, child_run);
}

bool PostgresSeededLayout::has_child_row(std::uint64_t owner, memory_v3::RelationSubject parent, std::uint64_t child_run,
                                         std::uint64_t relation_segment_sequence) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::ChildRow);
    if (s.fresh_runs.count(parent.ordinal) || s.fresh_runs.count(child_run)) return false;
    if (const auto rows = s.child_rows.find({parent.ordinal, child_run}); rows != s.child_rows.end()) {
        return std::find(rows->second.begin(), rows->second.end(), relation_segment_sequence) != rows->second.end();
    }
    if (const auto at = s.child_row_at.find({parent.ordinal, child_run, relation_segment_sequence});
        at != s.child_row_at.end()) {
        return at->second;
    }
    if (s.complete_children.count(parent.ordinal) ||
        s.complete_child_rows_at_seq.count({parent.ordinal, relation_segment_sequence})) {
        return false;
    }
    s.miss("child row at a sequence");
    return s.base.has_child_row(owner, parent, child_run, relation_segment_sequence);
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> PostgresSeededLayout::children_of(
    std::uint64_t owner, memory_v3::RelationSubject parent) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::Children);
    if (s.fresh_runs.count(parent.ordinal)) return {};
    return s.memo(s.children, std::pair{owner, parent.ordinal}, "children",
                  [&] { return s.base.children_of(owner, parent); });
}

std::optional<memory_v3::StoredSegmentColumns> PostgresSeededLayout::segment_columns(
    const record_v3::SegmentKey& key) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::SegmentColumns);
    if (s.fresh(key.kind, key.subject)) return std::nullopt;
    return s.memo(s.columns, key, "segment columns", [&] { return s.base.segment_columns(key); },
                  [&](PostgresReadWidening& w) { w.segments.insert(key); });
}

std::optional<std::uint64_t> PostgresSeededLayout::first_sequence(record_v3::StreamKind kind,
                                                                  std::uint64_t         subject) const {
    Impl& s = *impl_;
    s.note(PostgresSeedLookup::FirstSequence);
    if (s.fresh(kind, subject)) return std::nullopt;
    return s.memo(s.first_sequences, memory_v3::StreamId{kind, subject}, "first sequence",
                  [&] { return s.base.first_sequence(kind, subject); },
                  [&](PostgresReadWidening& w) { w.refs.emplace(kind, subject); });
}

std::optional<std::uint64_t> PostgresSeededLayout::head_sequence(record_v3::StreamKind kind,
                                                                 std::uint64_t         subject) const {
    switch (kind) {
        case StreamKind::Run: {
            const auto r = run_ref(subject);
            return r ? std::optional<std::uint64_t>(r->sequence) : std::nullopt;
        }
        case StreamKind::Relation: {
            const auto r = relation_ref(memory_v3::RelationSubject{subject});
            return r ? std::optional<std::uint64_t>(r->sequence) : std::nullopt;
        }
        case StreamKind::Lineage: {
            const auto r = lineage_ref(subject);
            return r ? std::optional<std::uint64_t>(r->sequence) : std::nullopt;
        }
        case StreamKind::CoreThread:
            break;
    }
    return impl_->base.head_sequence(kind, subject);
}

std::optional<record_v3::StreamHead> PostgresSeededLayout::head(record_v3::StreamKind kind,
                                                                std::uint64_t         subject) const {
    Impl&      s   = *impl_;
    s.note(PostgresSeedLookup::Head);
    const auto seq = head_sequence(kind, subject);
    if (!seq) return std::nullopt;
    const SegmentKey key{kind, subject, *seq};
    if (const auto found = s.segments.find(key); found != s.segments.end() && found->second) {
        return record_v3::StreamHead{*seq, record_v3::decode_segment_header(found->second->segment.header)};
    }
    s.miss("head segment", [&](PostgresReadWidening& w) { w.segments.insert(key); });
    return s.base.head(kind, subject);
}

namespace {

// Segments from the seed; the ones it does not hold are fetched by the store's own source (a miss each).
class SeededSegmentSource final : public record_v3::SegmentSource {
public:
    SeededSegmentSource(PostgresSeededLayout::Impl& s, std::function<std::unique_ptr<record_v3::SegmentSource>()> make,
                        bool history)
        : s_(s), make_(std::move(make)), history_(history) {}

    [[nodiscard]] std::uint64_t stream_first_sequence(record_v3::StreamKind kind,
                                                      std::uint64_t         subject) const override {
        s_.note(PostgresSeedLookup::FirstSequence);
        if (s_.fresh(kind, subject)) return 1;
        const memory_v3::StreamId id{kind, subject};
        if (const auto it = s_.first_sequences.find(id); it != s_.first_sequences.end()) {
            return it->second && *it->second > 0 ? *it->second : 1;
        }
        s_.miss("first sequence", [&](PostgresReadWidening& w) { w.refs.emplace(kind, subject); });
        const auto first = s_.base.first_sequence(kind, subject);
        s_.first_sequences.emplace(id, first);
        return first && *first > 0 ? *first : 1;
    }

    std::vector<std::optional<record_v3::StoredSegment>> fetch(std::span<const SegmentKey> keys) override {
        std::vector<std::optional<record_v3::StoredSegment>> out(keys.size());
        for (const SegmentKey& key : keys) {
            s_.note(key.kind == StreamKind::Lineage    ? PostgresSeedLookup::LineageSegment
                    : key.kind == StreamKind::Relation ? PostgresSeedLookup::RelationSegment
                                                       : PostgresSeedLookup::RunSegment);
        }
        std::vector<SegmentKey>                               missing;
        std::vector<std::size_t>                              at;
        for (std::size_t i = 0; i < keys.size(); ++i) {
            if (const auto found = s_.segments.find(keys[i]); found != s_.segments.end()) {
                out[i] = found->second;
            } else if (s_.fresh(keys[i].kind, keys[i].subject)) {
                out[i] = std::nullopt;
            } else {
                missing.push_back(keys[i]);
                at.push_back(i);
            }
        }
        if (missing.empty()) return out;
        if (history_) {
            // A replay reads segments no statement of a read named ahead: a closed read is sent in the open form.
            if (s_.closed) s_.miss("history of a stream");
            ++s_.history_reads;
        } else {
            s_.miss("segment " + std::to_string(static_cast<int>(missing.front().kind)) + "/" +
                        std::to_string(missing.front().subject) + "/" + std::to_string(missing.front().sequence),
                    [&](PostgresReadWidening& w) { w.segments.insert(missing.begin(), missing.end()); });
        }
        if (!base_) base_ = make_();
        auto fetched = base_->fetch(missing);
        for (std::size_t j = 0; j < missing.size() && j < fetched.size(); ++j) {
            if (!history_) s_.segments[missing[j]] = fetched[j];
            out[at[j]] = std::move(fetched[j]);
        }
        return out;
    }

private:
    PostgresSeededLayout::Impl&                                    s_;
    std::function<std::unique_ptr<record_v3::SegmentSource>()>     make_;
    std::unique_ptr<record_v3::SegmentSource>                      base_;
    bool                                                           history_ = false;
};

}  // namespace

std::unique_ptr<record_v3::SegmentSource> PostgresSeededLayout::open_write_source(
    std::span<const memory_v3::StreamId> streams) const {
    std::vector<memory_v3::StreamId> ids(streams.begin(), streams.end());
    const PostgresLayoutSource&      base = impl_->base;
    return std::make_unique<SeededSegmentSource>(
        *impl_, [&base, ids]() { return base.open_write_source(ids); }, false);
}

std::unique_ptr<record_v3::SegmentSource> PostgresSeededLayout::open_point_read_source(
    const record_v3::SegmentKey& target) const {
    const PostgresLayoutSource& base = impl_->base;
    return std::make_unique<SeededSegmentSource>(
        *impl_, [&base, target]() { return base.open_point_read_source(target); }, false);
}

std::unique_ptr<record_v3::SegmentSource> PostgresSeededLayout::open_replay_source(memory_v3::StreamId stream) const {
    const PostgresLayoutSource& base = impl_->base;
    return std::make_unique<SeededSegmentSource>(
        *impl_, [&base, stream]() { return base.open_replay_source(stream); }, true);
}

std::optional<memory_v3::ReencodedStreamInfo> PostgresSeededLayout::reencoded_stream_info(
    memory_v3::StreamId stream) const {
    if (stream.kind != StreamKind::Run && stream.kind != StreamKind::Relation) {
        return std::nullopt;
    }
    Impl& s = *impl_;
    if (s.fresh(stream.kind, stream.subject)) return std::nullopt;
    return s.memo(s.reencoded_streams, stream, "reencoded stream",
                  [&] { return s.base.reencoded_stream_info(stream); },
                  [&](PostgresReadWidening& w) { w.reencoded_streams.insert(stream); });
}

std::optional<memory_v3::SharedBlobRow> PostgresSeededLayout::find_shared_blob(std::uint64_t    owner_ordinal,
                                                                               std::string_view digest) const {
    if (owner_ordinal == 0 || digest.size() != schema::kDigestBytes) {
        return std::nullopt;
    }
    Impl& s = *impl_;
    return s.memo(
        s.shared_blobs, std::pair<std::uint64_t, std::string>{owner_ordinal, std::string(digest)}, "shared blob",
        [&] { return s.base.find_shared_blob(owner_ordinal, digest); },
        [&](PostgresReadWidening& w) {
            if (s.owner && s.owner->has_value() && **s.owner == owner_ordinal) {
                w.shared_blobs.insert(std::string(digest));
            } else {
                w.open = true;
            }
        });
}

bool PostgresSeededLayout::has_segment_blob_edge(std::uint64_t    owner_ordinal,
                                                 StreamKind       src_stream_kind,
                                                 std::uint64_t    src_subject_ordinal,
                                                 std::uint64_t    src_sequence,
                                                 std::string_view blob_digest) const {
    Impl& s = *impl_;
    if (s.fresh(src_stream_kind, src_subject_ordinal)) {
        return false;
    }
    s.miss("segment blob edge", [](PostgresReadWidening& w) { w.open = true; });
    return s.base.has_segment_blob_edge(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence,
                                        blob_digest);
}

#if defined(NEOGRAPH_PROGRAM_TESTING)
void PostgresSeededLayoutTestAccess::take_fetched_segments(PostgresSeededLayout& seed, PGconn* connection,
                                                           std::span<const record_v3::SegmentKey> keys,
                                                           PGresult* answer) {
    seed.impl_->connection = connection;
    seed.impl_->take_fetched_segments(keys, answer);
}

void PostgresSeededLayoutTestAccess::take_ref(PostgresSeededLayout& seed, record_v3::StreamKind kind,
                                              std::uint64_t subject, PGresult* answer) {
    seed.impl_->take_ref({kind, subject}, answer);
}

void PostgresSeededLayoutTestAccess::record(PostgresSeededLayout& seed, bool recording) { seed.impl_->recording = recording; }

PostgresSeedLog PostgresSeededLayoutTestAccess::log_of(const PostgresSeededLayout& seed) {
    const auto&     s = *seed.impl_;
    PostgresSeedLog log{s.sent_statements, s.sent_sql, {}};
    for (std::size_t i = 0; i < s.lookup_counts.size(); ++i) {
        if (s.lookup_counts[i] != 0) log.lookups[static_cast<PostgresSeedLookup>(i)] = s.lookup_counts[i];
    }
    return log;
}

PostgresReadRequest ask_for_everything(PostgresReadRequest request) {
    std::set<std::string> index_rows(request.run_index_rows.begin(), request.run_index_rows.end());
    std::set<std::string> lineage_generations(request.run_lineage_generations.begin(),
                                              request.run_lineage_generations.end());
    index_rows.insert(request.runs.begin(), request.runs.end());
    lineage_generations.insert(request.runs.begin(), request.runs.end());
    request.run_index_rows.assign(index_rows.begin(), index_rows.end());
    request.run_lineage_generations.assign(lineage_generations.begin(), lineage_generations.end());
    return request;
}
#endif

}  // namespace neograph::program::detail::postgres_v3
