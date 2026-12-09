#include "sqlite_v3_gc.h"

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "sqlite_statement_cache.h"
#include "sqlite_v3_writer.h"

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
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3 {
namespace {

class GcStmt final {
public:
    GcStmt(sqlite3* db, std::string_view sql) : db_(db), stmt_(db, sql) {}
    GcStmt(const GcStmt&)            = delete;
    GcStmt& operator=(const GcStmt&) = delete;

    [[nodiscard]] sqlite3_stmt* get() const noexcept { return stmt_.get(); }

    [[nodiscard]] bool step_row() const {
        const int rc = sqlite3_step(stmt_.get());
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        throw std::runtime_error(sqlite3_errmsg(db_));
    }

    void step_done() const {
        const int rc = sqlite3_step(stmt_.get());
        if (rc != SQLITE_DONE) {
            throw std::runtime_error(sqlite3_errmsg(db_));
        }
    }

    [[nodiscard]] bool step_done_or_fk_conflict() const {
        const int rc = sqlite3_step(stmt_.get());
        if (rc == SQLITE_DONE) return true;
        const int ext = sqlite3_extended_errcode(db_);
        if (rc == SQLITE_CONSTRAINT && ext == SQLITE_CONSTRAINT_FOREIGNKEY) {
            return false;
        }
        throw std::runtime_error(sqlite3_errmsg(db_));
    }

private:
    sqlite3*        db_ = nullptr;
    PooledStatement stmt_;
};

class ReadTxGuard final {
public:
    explicit ReadTxGuard(sqlite3* db) : db_(db) {
        GcStmt(db_, schema::kBeginDeferredSql).step_done();
        active_ = true;
    }
    ~ReadTxGuard() {
        if (active_) {
            const std::string copy(schema::kRollbackSql);
            char*             err = nullptr;
            (void)sqlite3_exec(db_, copy.c_str(), nullptr, nullptr, &err);
            sqlite3_free(err);
        }
    }
    ReadTxGuard(const ReadTxGuard&)            = delete;
    ReadTxGuard& operator=(const ReadTxGuard&) = delete;

    void close() {
        if (active_) {
            GcStmt(db_, schema::kRollbackSql).step_done();
            active_ = false;
        }
    }

private:
    sqlite3* db_     = nullptr;
    bool     active_ = false;
};

sqlite3_int64 to_i64(std::uint64_t value) {
    if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw std::runtime_error("SQLite GC integer exceeds signed 64-bit SQLite range");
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
        throw std::runtime_error("SQLite GC text exceeds bind limit");
    }
    const char* ptr = text.empty() ? "" : text.data();
    if (sqlite3_bind_text(stmt, idx, ptr, static_cast<int>(text.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

void bind_blob(sqlite3* db, sqlite3_stmt* stmt, int idx, std::string_view blob) {
    if (blob.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw std::runtime_error("SQLite GC blob exceeds bind limit");
    }
    const char* ptr = blob.empty() ? "" : blob.data();
    if (sqlite3_bind_blob(stmt, idx, ptr, static_cast<int>(blob.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

std::uint64_t read_u64(sqlite3_stmt* stmt, int col) {
    const sqlite3_int64 v = sqlite3_column_int64(stmt, col);
    if (v < 0) {
        throw std::runtime_error("SQLite GC read negative integer column");
    }
    return static_cast<std::uint64_t>(v);
}

std::optional<std::uint64_t> read_opt_u64(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) return std::nullopt;
    return read_u64(stmt, col);
}

std::string read_blob_or_text(sqlite3_stmt* stmt, int col, bool is_blob) {
    const void* raw = is_blob ? sqlite3_column_blob(stmt, col) : sqlite3_column_text(stmt, col);
    const int   len = sqlite3_column_bytes(stmt, col);
    if ((!raw && len != 0) || len < 0) {
        throw std::runtime_error("SQLite GC read invalid string/blob column");
    }
    return std::string(static_cast<const char*>(raw ? raw : ""), static_cast<std::size_t>(len));
}

bool sqlite_table_exists(sqlite3* db, std::string_view table_name) {
    const GcStmt stmt(db, "SELECT 1 FROM main.sqlite_master WHERE type = 'table' AND name = ?1 LIMIT 1;");
    bind_text(db, stmt.get(), 1, table_name);
    return stmt.step_row();
}

bool has_shared_blob_tables(sqlite3* db, const SqliteV3Statements& sql) {
    return !sql.shared_blob_table.empty() && !sql.segment_blob_edge_table.empty() &&
           sqlite_table_exists(db, sql.shared_blob_table) &&
           sqlite_table_exists(db, sql.segment_blob_edge_table);
}

std::uint64_t sweep_unreferenced_shared_blobs(sqlite3* db, const SqliteV3Statements& sql, std::uint64_t owner_ord) {
    if (!has_shared_blob_tables(db, sql)) return 0;
    std::vector<std::string> orphan_digests;
    {
        const GcStmt sel(db, sql.select_unreferenced_shared_blob_digests);
        bind_i64(db, sel.get(), 1, owner_ord);
        while (sel.step_row()) {
            orphan_digests.push_back(read_blob_or_text(sel.get(), 0, true));
        }
    }
    if (orphan_digests.empty()) return 0;
    std::uint64_t deleted = 0;
    const GcStmt  del(db, sql.delete_shared_blob_if_unreferenced);
    for (const std::string& digest : orphan_digests) {
        sqlite3_reset(del.get());
        sqlite3_clear_bindings(del.get());
        bind_i64(db, del.get(), 1, owner_ord);
        bind_blob(db, del.get(), 2, digest);
        del.step_done();
        deleted += static_cast<std::uint64_t>(sqlite3_changes(db));
    }
    return deleted;
}

record_v3::StreamKind stream_kind_from_code(std::uint64_t code) {
    const auto* entry = record_v3::find_stream_kind_code(static_cast<std::uint32_t>(code));
    if (!entry) {
        throw std::runtime_error("SQLite GC read unknown stream_kind code");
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

std::optional<std::uint64_t> find_owner_ordinal(sqlite3* db, const SqliteV3Statements& sql,
                                                std::string_view owner_scope) {
    const GcStmt stmt(db, sql.select_owner_ordinal_by_scope);
    bind_text(db, stmt.get(), 1, owner_scope);
    if (!stmt.step_row()) return std::nullopt;
    return read_u64(stmt.get(), 0);
}

std::optional<memory_v3::GcState> query_gc_state(sqlite3* db, const SqliteV3Statements& sql, std::uint64_t owner_ord) {
    const GcStmt stmt(db, sql.select_gc_state);
    bind_i64(db, stmt.get(), 1, owner_ord);
    if (!stmt.step_row()) return std::nullopt;
    return memory_v3::GcState{read_u64(stmt.get(), 0), read_u64(stmt.get(), 1) != 0};
}

bool owner_has_live_v2(sqlite3* db, const SqliteV3Statements& sql, std::uint64_t owner_ord,
                       const SqliteV3GcHooks& hooks) {
    {
        const GcStmt hdr(db, sql.select_store_header);
        if (!hdr.step_row()) {
            return true;
        }
        const sqlite3_int64 wf = sqlite3_column_int64(hdr.get(), 2);
        if (wf != schema::kV3WriteFormat) {
            return true;
        }
    }
    {
        const GcStmt fv2(db, sql.select_owner_has_from_v2);
        bind_i64(db, fv2.get(), 1, owner_ord);
        if (!fv2.step_row() || sqlite3_column_int64(fv2.get(), 0) != 0) {
            return true;
        }
    }
    if (sql.legacy_v2_enabled && !sql.probe_v2_tables_empty.empty()) {
        const GcStmt probe(db, sql.probe_v2_tables_empty);
        if (!probe.step_row() || sqlite3_column_int64(probe.get(), 0) == 0) {
            return true;
        }
    }
    if (hooks.live_v2_writer_check && hooks.live_v2_writer_check(db)) {
        return true;
    }
    return false;
}

struct ScannedGenRow {
    std::uint64_t                lineage = 0;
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

OwnerScan scan_owner_state(sqlite3* db, const SqliteV3Statements& sql, std::uint64_t owner_ord) {
    OwnerScan out;
    std::map<std::uint64_t, std::vector<std::uint64_t>> run_seqs;
    std::map<std::uint64_t, std::vector<std::uint64_t>> lin_seqs;
    std::map<std::uint64_t, std::vector<std::uint64_t>> rel_seqs;

    const auto scan_seg_table = [&](std::string_view sql_str, record_v3::StreamKind kind, auto& seq_index) {
        const GcStmt stmt(db, sql_str);
        bind_i64(db, stmt.get(), 1, owner_ord);
        while (stmt.step_row()) {
            const std::uint64_t subject = read_u64(stmt.get(), 0);
            const std::uint64_t seq     = read_u64(stmt.get(), 1);
            const std::string   hdr     = read_blob_or_text(stmt.get(), 2, true);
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
            if (sqlite3_column_type(stmt.get(), 3) != SQLITE_NULL) {
                try {
                    peers = record_v3::decode_transaction_peers(read_blob_or_text(stmt.get(), 3, true));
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
    scan_seg_table(sql.select_owner_run_segments, record_v3::StreamKind::Run, run_seqs);
    scan_seg_table(sql.select_owner_lineage_segments, record_v3::StreamKind::Lineage, lin_seqs);
    scan_seg_table(sql.select_owner_relation_segments, record_v3::StreamKind::Relation, rel_seqs);

    {
        const GcStmt stmt(db, sql.select_segment_edges_by_owner);
        bind_i64(db, stmt.get(), 1, owner_ord);
        while (stmt.step_row()) {
            const std::uint64_t ek = read_u64(stmt.get(), 6);
            if (ek < 1 || ek > 3) {
                throw std::runtime_error("SQLite GC read invalid segment_edge.edge_kind");
            }
            out.edges.insert(memory_v3::SegmentEdge{
                owner_ord,
                record_v3::SegmentKey{stream_kind_from_code(read_u64(stmt.get(), 0)), read_u64(stmt.get(), 1),
                                      read_u64(stmt.get(), 2)},
                record_v3::SegmentKey{stream_kind_from_code(read_u64(stmt.get(), 3)), read_u64(stmt.get(), 4),
                                      read_u64(stmt.get(), 5)},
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
        const GcStmt stmt(db, sql.select_owner_run_refs);
        bind_i64(db, stmt.get(), 1, owner_ord);
        while (stmt.step_row()) {
            const std::string   run_id   = read_blob_or_text(stmt.get(), 0, false);
            const std::uint64_t run_ord  = read_u64(stmt.get(), 1);
            const std::uint64_t seq      = read_u64(stmt.get(), 2);
            const auto          lease_sq = read_opt_u64(stmt.get(), 6);
            const auto          cmd_sq   = read_opt_u64(stmt.get(), 7);
            memory_v3::RunRef   rr;
            rr.sequence                = seq;
            rr.fence                   = read_u64(stmt.get(), 3);
            rr.head_id                 = read_blob_or_text(stmt.get(), 4, false);
            if (sqlite3_column_type(stmt.get(), 5) != SQLITE_NULL) {
                rr.lease_id = read_blob_or_text(stmt.get(), 5, false);
            }
            rr.lease_segment_sequence  = lease_sq;
            rr.latest_command_sequence = cmd_sq;
            rr.from_v2                 = read_u64(stmt.get(), 8) != 0;
            out.run_id_to_ord.emplace(run_id, run_ord);
            out.live_run_refs.emplace(run_ord, rr);

            root_prefix(record_v3::StreamKind::Run, run_ord, seq, run_seqs);
            if (lease_sq) out.live_roots.push_back(record_v3::SegmentKey{record_v3::StreamKind::Run, run_ord, *lease_sq});
            if (cmd_sq) out.live_roots.push_back(record_v3::SegmentKey{record_v3::StreamKind::Run, run_ord, *cmd_sq});
        }
    }
    {
        const GcStmt stmt(db, sql.select_owner_lineage_refs);
        bind_i64(db, stmt.get(), 1, owner_ord);
        while (stmt.step_row()) {
            root_prefix(record_v3::StreamKind::Lineage, read_u64(stmt.get(), 1), read_u64(stmt.get(), 2), lin_seqs);
        }
    }
    {
        const GcStmt stmt(db, sql.select_owner_relation_refs);
        bind_i64(db, stmt.get(), 1, owner_ord);
        while (stmt.step_row()) {
            root_prefix(record_v3::StreamKind::Relation, read_u64(stmt.get(), 1), read_u64(stmt.get(), 2), rel_seqs);
        }
    }

    const auto scan_digest_roots = [&](std::string_view sql_str) {
        const GcStmt stmt(db, sql_str);
        bind_i64(db, stmt.get(), 1, owner_ord);
        while (stmt.step_row()) {
            out.live_roots.push_back(
                record_v3::SegmentKey{record_v3::StreamKind::Run, read_u64(stmt.get(), 0), read_u64(stmt.get(), 1)});
        }
    };
    scan_digest_roots(sql.select_owner_effect_indexes);
    scan_digest_roots(sql.select_owner_capsule_indexes);
    scan_digest_roots(sql.select_owner_synthesis_indexes);

    {
        const GcStmt stmt(db, sql.select_owner_generation_indexes);
        bind_i64(db, stmt.get(), 1, owner_ord);
        while (stmt.step_row()) {
            ScannedGenRow row;
            row.lineage                          = read_u64(stmt.get(), 0);
            row.generation                       = read_u64(stmt.get(), 1);
            row.locator.lineage_segment_sequence = read_u64(stmt.get(), 2);
            row.locator.run_ordinal              = read_u64(stmt.get(), 3);
            row.locator.run_segment_sequence     = read_u64(stmt.get(), 4);
            out.live_roots.push_back(record_v3::SegmentKey{record_v3::StreamKind::Lineage, row.lineage,
                                                           row.locator.lineage_segment_sequence});
            out.live_roots.push_back(record_v3::SegmentKey{record_v3::StreamKind::Run, row.locator.run_ordinal,
                                                           row.locator.run_segment_sequence});
            out.generations.push_back(row);
        }
    }
    {
        const GcStmt stmt(db, sql.select_owner_child_indexes);
        bind_i64(db, stmt.get(), 1, owner_ord);
        while (stmt.step_row()) {
            ScannedChildRow row{read_u64(stmt.get(), 0), read_u64(stmt.get(), 1), read_u64(stmt.get(), 2)};
            out.live_roots.push_back(record_v3::SegmentKey{record_v3::StreamKind::Relation, row.parent, row.sequence});
            out.children.push_back(row);
        }
    }
    return out;
}

void exec_owner_subject(sqlite3* db, std::string_view sql_str, std::uint64_t owner_ord, std::uint64_t subject_ord) {
    const GcStmt stmt(db, sql_str);
    bind_i64(db, stmt.get(), 1, owner_ord);
    bind_i64(db, stmt.get(), 2, subject_ord);
    stmt.step_done();
}

void insert_edge_row(sqlite3* db, const SqliteV3Statements& sql, const memory_v3::SegmentEdge& edge) {
    const GcStmt stmt(db, sql.insert_segment_edge);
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
                 edge.dst.kind == record_v3::StreamKind::Relation ? std::optional(edge.dst.subject) : std::nullopt);
    bind_opt_i64(db, stmt.get(), 12,
                 edge.dst.kind == record_v3::StreamKind::Relation ? std::optional(edge.dst.sequence) : std::nullopt);
    bind_opt_i64(db, stmt.get(), 13,
                 edge.dst.kind == record_v3::StreamKind::Lineage ? std::optional(edge.dst.subject) : std::nullopt);
    bind_opt_i64(db, stmt.get(), 14,
                 edge.dst.kind == record_v3::StreamKind::Lineage ? std::optional(edge.dst.sequence) : std::nullopt);
    stmt.step_done();
}

std::optional<std::uint64_t> backfill_owner_edges(sqlite3*                                         db,
                                                  const std::shared_ptr<const SqliteV3Statements>& sql,
                                                  const SqliteV3Codec&                             codec,
                                                  std::uint64_t                                    owner_ord) {
    const OwnerScan scan = scan_owner_state(db, *sql, owner_ord);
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
        const GcStmt sel(db, sql->select_run_ordinal_by_id);
        bind_i64(db, sel.get(), 1, owner_ord);
        bind_text(db, sel.get(), 2, rid);
        std::optional<std::uint64_t> ord;
        if (sel.step_row()) {
            ord = read_u64(sel.get(), 0);
        }
        resolved_run_ordinals.emplace(std::string(rid), ord);
        return ord;
    };

    const SqliteLayoutSource    source(db, 0, sql);
    const memory_v3::V3CodecEnv read_env = codec.env(false);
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
            } catch (...) {
                decode_failed = true;
                break;
            }
        }
    });
    if (decode_failed) {
        return std::nullopt;
    }

    {
        const GcStmt ins_gs(db, sql->insert_gc_state_if_absent);
        bind_i64(db, ins_gs.get(), 1, owner_ord);
        bind_i64(db, ins_gs.get(), 2, 0);
        bind_i64(db, ins_gs.get(), 3, 0);
        ins_gs.step_done();
    }
    for (const memory_v3::SegmentEdge& edge : to_insert) {
        insert_edge_row(db, *sql, edge);
    }
    {
        const GcStmt upd(db, sql->set_gc_edges_checked);
        bind_i64(db, upd.get(), 1, owner_ord);
        bind_i64(db, upd.get(), 2, 1);
        upd.step_done();
        if (sqlite3_changes(db) != 1) {
            throw std::runtime_error("SQLite GC failed to set edges_checked=1");
        }
    }
    return to_insert.size();
}

}  // namespace

ProgramTransitionGcResult run_sqlite_v3_gc(sqlite3*                                         db,
                                           const std::shared_ptr<const SqliteV3Statements>& sql,
                                           const SqliteV3Codec&                             codec,
                                           std::string_view                                 owner_scope,
                                           const ProgramTransitionGcOptions&                options,
                                           const SqliteV3GcHooks&                           hooks,
                                           bool*                                            out_mutated_state) {
    if (out_mutated_state) *out_mutated_state = false;
    if (db == nullptr || sql == nullptr) {
        throw std::invalid_argument("run_sqlite_v3_gc requires non-null SQLite handle and statement bundle");
    }
    ProgramTransitionGcResult result;
    if (owner_scope.empty()) {
        result.status = ProgramTransitionGcStatus::NothingToCollect;
        return result;
    }

    std::uint64_t owner_ord = 0;
    std::uint64_t my_epoch  = 0;
    bool          mutated   = false;

    // -----------------------------------------------------------------------------------------------------------------
    // Tx 1 (BEGIN IMMEDIATE): live-v2 gate, edge-checked gate/backfill, stream retirements, durable fence bump.
    // -----------------------------------------------------------------------------------------------------------------
    {
        SqlTransactionGuard tx1(db, true);
        const auto          maybe_owner = find_owner_ordinal(db, *sql, owner_scope);
        if (!maybe_owner) {
            tx1.rollback();
            result.status = ProgramTransitionGcStatus::NothingToCollect;
            return result;
        }
        owner_ord = *maybe_owner;

        const auto gs_before = query_gc_state(db, *sql, owner_ord);
        if (owner_has_live_v2(db, *sql, owner_ord, hooks)) {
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
            const auto backfilled = backfill_owner_edges(db, sql, codec, owner_ord);
            if (!backfilled.has_value()) {
                tx1.rollback();
                result.status   = ProgramTransitionGcStatus::BlockedByUncheckedEdges;
                result.gc_epoch = gs_before ? gs_before->gc_epoch : 0;
                result.detail   = "GC blocked until owner segment edges can be safely backfilled";
                return result;
            }
            result.backfilled_edges = *backfilled;
            mutated                 = true;
        }

        for (const std::string& rid : options.retire_run_ids) {
            const GcStmt sel(db, sql->select_run_ordinal_by_id);
            bind_i64(db, sel.get(), 1, owner_ord);
            bind_text(db, sel.get(), 2, rid);
            if (!sel.step_row()) continue;
            const std::uint64_t r_ord = read_u64(sel.get(), 0);
            exec_owner_subject(db, sql->delete_owner_run_effect_indexes, owner_ord, r_ord);
            exec_owner_subject(db, sql->delete_owner_run_capsule_indexes, owner_ord, r_ord);
            exec_owner_subject(db, sql->delete_owner_run_synthesis_indexes, owner_ord, r_ord);
            exec_owner_subject(db, sql->delete_run_ref, owner_ord, r_ord);
            {
                const GcStmt del_reenc(db, sql->delete_reencoded_stream);
                bind_i64(db, del_reenc.get(), 1, owner_ord);
                bind_i64(db, del_reenc.get(), 2, stream_kind_code(record_v3::StreamKind::Run));
                bind_i64(db, del_reenc.get(), 3, r_ord);
                del_reenc.step_done();
            }
            mutated = true;
        }
        for (const std::string& lid : options.retire_lineage_ids) {
            const GcStmt sel(db, sql->select_lineage_ordinal_by_id);
            bind_i64(db, sel.get(), 1, owner_ord);
            bind_text(db, sel.get(), 2, lid);
            if (!sel.step_row()) continue;
            const std::uint64_t l_ord = read_u64(sel.get(), 0);
            exec_owner_subject(db, sql->delete_owner_lineage_generations, owner_ord, l_ord);
            exec_owner_subject(db, sql->delete_lineage_ref, owner_ord, l_ord);
            mutated = true;
        }
        for (const std::string& pid : options.retire_relation_parent_run_ids) {
            const GcStmt sel(db, sql->select_run_ordinal_by_id);
            bind_i64(db, sel.get(), 1, owner_ord);
            bind_text(db, sel.get(), 2, pid);
            if (!sel.step_row()) continue;
            const std::uint64_t p_ord = read_u64(sel.get(), 0);
            exec_owner_subject(db, sql->delete_owner_parent_child_indexes, owner_ord, p_ord);
            exec_owner_subject(db, sql->delete_relation_ref, owner_ord, p_ord);
            {
                const GcStmt del_reenc(db, sql->delete_reencoded_stream);
                bind_i64(db, del_reenc.get(), 1, owner_ord);
                bind_i64(db, del_reenc.get(), 2, stream_kind_code(record_v3::StreamKind::Relation));
                bind_i64(db, del_reenc.get(), 3, p_ord);
                del_reenc.step_done();
            }
            mutated = true;
        }

        {
            const GcStmt bump(db, sql->bump_gc_epoch);
            bind_i64(db, bump.get(), 1, owner_ord);
            bump.step_done();
            if (sqlite3_changes(db) != 1) {
                throw std::runtime_error("SQLite GC failed to bump gc_epoch");
            }
        }
        const auto gs_after = query_gc_state(db, *sql, owner_ord);
        if (!gs_after || !gs_after->edges_checked) {
            throw std::runtime_error("SQLite GC missing checked gc_state row after Tx 1 bump");
        }
        my_epoch = gs_after->gc_epoch;
        tx1.commit();
        if (out_mutated_state) *out_mutated_state = mutated;
    }

    if (hooks.after_fence_before_mark) {
        hooks.after_fence_before_mark(my_epoch);
    }

    // -----------------------------------------------------------------------------------------------------------------
    // Phase 2 (Mark, BEGIN DEFERRED): whole-frame, peer, and edge reachability snapshot.
    // -----------------------------------------------------------------------------------------------------------------
    std::set<record_v3::SegmentKey> snap_unreach;
    {
        ReadTxGuard  read_tx(db);
        const OwnerScan mark_scan = scan_owner_state(db, *sql, owner_ord);
        read_tx.close();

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
    // Tx 3 (BEGIN IMMEDIATE): re-verify gates & gc_epoch, fixed-point SafeVictimSet, guarded whole-frame deletes.
    // -----------------------------------------------------------------------------------------------------------------
    SqlTransactionGuard tx3(db, true);
    const auto          sweep_gs = query_gc_state(db, *sql, owner_ord);
    if (owner_has_live_v2(db, *sql, owner_ord, hooks)) {
        tx3.rollback();
        result.status   = ProgramTransitionGcStatus::BlockedByLegacyWriter;
        result.gc_epoch = sweep_gs ? sweep_gs->gc_epoch : 0;
        result.detail   = "GC blocked by live v2 writer at sweep";
        return result;
    }
    if (!sweep_gs || !sweep_gs->edges_checked || sweep_gs->gc_epoch != my_epoch || hooks.force_stale_epoch_on_sweep) {
        tx3.rollback();
        result.status   = ProgramTransitionGcStatus::RetryableConflict;
        result.gc_epoch = sweep_gs ? sweep_gs->gc_epoch : 0;
        result.detail   = "GC epoch or edge state changed between mark and sweep";
        return result;
    }

    const OwnerScan                 sweep_scan = scan_owner_state(db, *sql, owner_ord);
    std::set<record_v3::SegmentKey> cands;
    for (const auto& seg : sweep_scan.segments) {
        if (snap_unreach.count(seg.key) != 0) {
            cands.insert(seg.key);
        }
    }
    if (cands.empty()) {
        if (sweep_unreferenced_shared_blobs(db, *sql, owner_ord) > 0) {
            mutated = true;
        }
        tx3.commit();
        if (out_mutated_state) *out_mutated_state = mutated;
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

    std::uint64_t deleted_edges = 0;
    {
        const GcStmt del_edge(db, sql->delete_outgoing_segment_edges_by_src);
        for (const record_v3::SegmentKey& vk : victims) {
            sqlite3_reset(del_edge.get());
            bind_i64(db, del_edge.get(), 1, owner_ord);
            bind_i64(db, del_edge.get(), 2, stream_kind_code(vk.kind));
            bind_i64(db, del_edge.get(), 3, vk.subject);
            bind_i64(db, del_edge.get(), 4, vk.sequence);
            del_edge.step_done();
            deleted_edges += static_cast<std::uint64_t>(sqlite3_changes(db));
        }
    }
    if (has_shared_blob_tables(db, *sql)) {
        const GcStmt del_blob_edge(db, sql->delete_segment_blob_edges_by_src);
        for (const record_v3::SegmentKey& vk : victims) {
            sqlite3_reset(del_blob_edge.get());
            bind_i64(db, del_blob_edge.get(), 1, owner_ord);
            bind_i64(db, del_blob_edge.get(), 2, stream_kind_code(vk.kind));
            bind_i64(db, del_blob_edge.get(), 3, vk.subject);
            bind_i64(db, del_blob_edge.get(), 4, vk.sequence);
            del_blob_edge.step_done();
        }
    }

    std::uint64_t deleted_run = 0;
    std::uint64_t deleted_lin = 0;
    std::uint64_t deleted_rel = 0;
    const auto    exec_guarded_delete = [&](std::string_view del_sql, const record_v3::SegmentKey& vk,
                                            std::uint64_t& counter) -> bool {
        const GcStmt stmt(db, del_sql);
        bind_i64(db, stmt.get(), 1, owner_ord);
        bind_i64(db, stmt.get(), 2, vk.subject);
        bind_i64(db, stmt.get(), 3, vk.sequence);
        bind_i64(db, stmt.get(), 4, my_epoch);
        bind_i64(db, stmt.get(), 5, static_cast<std::uint64_t>(schema::kV3WriteFormat));
        if (!stmt.step_done_or_fk_conflict() || sqlite3_changes(db) != 1) {
            return false;
        }
        ++counter;
        return true;
    };

    for (const record_v3::SegmentKey& vk : victims) {
        bool ok = false;
        switch (vk.kind) {
            case record_v3::StreamKind::Run:
                ok = exec_guarded_delete(sql->delete_run_segment_guarded, vk, deleted_run);
                break;
            case record_v3::StreamKind::Lineage:
                ok = exec_guarded_delete(sql->delete_lineage_segment_guarded, vk, deleted_lin);
                break;
            case record_v3::StreamKind::Relation:
                ok = exec_guarded_delete(sql->delete_relation_segment_guarded, vk, deleted_rel);
                break;
            case record_v3::StreamKind::CoreThread:
                break;
        }
        if (!ok) {
            tx3.rollback();
            result.status                  = ProgramTransitionGcStatus::RetryableConflict;
            result.gc_epoch                = my_epoch;
            result.deleted_edges           = 0;
            result.deleted_run_segments    = 0;
            result.deleted_lineage_segments = 0;
            result.deleted_relation_segments = 0;
            result.detail                  = "guarded segment delete aborted due to live reference or epoch change";
            return result;
        }
    }

    (void)sweep_unreferenced_shared_blobs(db, *sql, owner_ord);

    tx3.commit();
    mutated = true;
    if (out_mutated_state) *out_mutated_state = mutated;

    result.status                    = ProgramTransitionGcStatus::Collected;
    result.gc_epoch                  = my_epoch;
    result.deleted_edges             = deleted_edges;
    result.deleted_run_segments      = deleted_run;
    result.deleted_lineage_segments  = deleted_lin;
    result.deleted_relation_segments = deleted_rel;
    return result;
}

}  // namespace neograph::program::detail::sqlite_v3
