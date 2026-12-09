#pragma once

#include "memory_store_shadow.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_error.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_writer.h"

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3::test_reads_helper {

namespace mv3 = neograph::program::detail::memory_v3;
namespace rv3 = neograph::program::detail::record_v3;

struct SqliteReadsDb {
    sqlite3* db = nullptr;

    SqliteReadsDb() {
        if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
            const std::string msg = db ? sqlite3_errmsg(db) : "sqlite3_open_v2 failed";
            if (db) sqlite3_close(db);
            db = nullptr;
            throw std::runtime_error(msg);
        }
        exec(schema::kEnableForeignKeysSql);
        for (const auto stmt_sql : schema::kCreateTableStatements) {
            exec(stmt_sql);
        }
        for (const auto stmt_sql : schema::kCreateIndexStatements) {
            exec(stmt_sql);
        }
        sqlite3_stmt* stmt = nullptr;
        const std::string insert_sql(schema::kInsertStoreHeaderSql);
        if (sqlite3_prepare_v2(db, insert_sql.c_str(), static_cast<int>(insert_sql.size()), &stmt, nullptr) !=
            SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        sqlite3_bind_int64(stmt, 1, schema::kFormatVersion);
        sqlite3_bind_int64(stmt, 2, schema::kFormatVersion);
        sqlite3_bind_int64(stmt, 3, schema::kMetadataVersion);
        const int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
    }

    ~SqliteReadsDb() {
        if (db != nullptr) {
            sqlite3_close(db);
        }
    }

    SqliteReadsDb(const SqliteReadsDb&)            = delete;
    SqliteReadsDb& operator=(const SqliteReadsDb&) = delete;

    void exec(std::string_view sql) const {
        char* err = nullptr;
        const std::string copy(sql);
        if (sqlite3_exec(db, copy.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
            const std::string msg = err ? err : sqlite3_errmsg(db);
            sqlite3_free(err);
            throw std::runtime_error(msg);
        }
    }

    void exec_blob_param(std::string_view sql, std::string_view blob) const {
        sqlite3_stmt* stmt = nullptr;
        const std::string copy(sql);
        if (sqlite3_prepare_v2(db, copy.c_str(), static_cast<int>(copy.size()), &stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        const char* ptr = blob.empty() ? "" : blob.data();
        if (sqlite3_bind_blob(stmt, 1, ptr, static_cast<int>(blob.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
            sqlite3_finalize(stmt);
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        const int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
    }
};

class QueryStmt final {
public:
    QueryStmt(sqlite3* db, std::string_view sql) : db_(db) {
        if (sqlite3_prepare_v2(db_, sql.data(), static_cast<int>(sql.size()), &stmt_, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db_));
        }
    }
    ~QueryStmt() {
        if (stmt_ != nullptr) sqlite3_finalize(stmt_);
    }
    QueryStmt(const QueryStmt&)            = delete;
    QueryStmt& operator=(const QueryStmt&) = delete;

    [[nodiscard]] bool step() const {
        const int rc = sqlite3_step(stmt_);
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        throw std::runtime_error(sqlite3_errmsg(db_));
    }

    [[nodiscard]] std::uint64_t u64(int col) const {
        return static_cast<std::uint64_t>(sqlite3_column_int64(stmt_, col));
    }

    [[nodiscard]] std::optional<std::uint64_t> opt_u64(int col) const {
        if (sqlite3_column_type(stmt_, col) == SQLITE_NULL) return std::nullopt;
        return u64(col);
    }

    [[nodiscard]] std::string text(int col) const {
        const auto* ptr = reinterpret_cast<const char*>(sqlite3_column_text(stmt_, col));
        const int   len = sqlite3_column_bytes(stmt_, col);
        return std::string(ptr ? ptr : "", static_cast<std::size_t>(std::max(0, len)));
    }

    [[nodiscard]] std::optional<std::string> opt_text(int col) const {
        if (sqlite3_column_type(stmt_, col) == SQLITE_NULL) return std::nullopt;
        return text(col);
    }

    [[nodiscard]] std::string blob(int col) const {
        const auto* ptr = static_cast<const char*>(sqlite3_column_blob(stmt_, col));
        const int   len = sqlite3_column_bytes(stmt_, col);
        return std::string(ptr ? ptr : "", static_cast<std::size_t>(std::max(0, len)));
    }

    [[nodiscard]] std::optional<std::string> opt_blob(int col) const {
        if (sqlite3_column_type(stmt_, col) == SQLITE_NULL) return std::nullopt;
        return blob(col);
    }

private:
    sqlite3*      db_   = nullptr;
    sqlite3_stmt* stmt_ = nullptr;
};

inline std::string encode_hex(std::string_view bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string           out;
    out.reserve(bytes.size() * 2);
    for (const char c : bytes) {
        const auto byte = static_cast<unsigned char>(c);
        out.push_back(kDigits[byte >> 4u]);
        out.push_back(kDigits[byte & 0x0fu]);
    }
    return out;
}

inline std::string decode_hex(std::string_view hex_str) {
    if (hex_str.size() % 2 != 0) {
        throw std::invalid_argument("odd hex length");
    }
    auto nibble = [](char c) -> unsigned {
        if (c >= '0' && c <= '9') return static_cast<unsigned>(c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<unsigned>(c - 'a' + 10);
        if (c >= 'A' && c <= 'F') return static_cast<unsigned>(c - 'A' + 10);
        throw std::invalid_argument("invalid hex character");
    };
    std::string out;
    out.reserve(hex_str.size() / 2);
    for (std::size_t i = 0; i < hex_str.size(); i += 2) {
        const unsigned hi = nibble(hex_str[i]);
        const unsigned lo = nibble(hex_str[i + 1]);
        out.push_back(static_cast<char>((hi << 4u) | lo));
    }
    return out;
}

inline std::uint64_t parse_u64_token(std::string_view tok) {
    std::uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), val);
    if (ec != std::errc{} || ptr != tok.data() + tok.size()) {
        throw std::invalid_argument("invalid u64 token: " + std::string(tok));
    }
    return val;
}

inline std::optional<std::uint64_t> parse_opt_u64_token(std::string_view tok) {
    if (tok == "-") return std::nullopt;
    return parse_u64_token(tok);
}

inline std::optional<std::string> parse_opt_hex_token(std::string_view tok) {
    if (tok == "-") return std::nullopt;
    return decode_hex(tok);
}

inline std::string describe_sqlite_v3_layout(sqlite3* db) {
    const SqliteLayoutSource source(db);
    const std::uint64_t next_owner   = source.next_ordinal(mv3::OrdinalSpace::Owner);
    const std::uint64_t next_run     = source.next_ordinal(mv3::OrdinalSpace::Run);
    const std::uint64_t next_lineage = source.next_ordinal(mv3::OrdinalSpace::Lineage);

    std::map<std::string, std::uint64_t>                     owners;
    std::map<std::pair<std::uint64_t, std::string>, std::uint64_t> run_keys;
    std::map<std::pair<std::uint64_t, std::string>, std::uint64_t> lineage_keys;
    std::map<std::uint64_t, std::pair<std::uint64_t, std::optional<std::uint64_t>>> runs;
    std::map<std::uint64_t, std::uint64_t>                   lineages;
    std::map<std::uint64_t, mv3::RunRef>                     run_refs;
    std::map<std::uint64_t, mv3::RelationRef>                relation_refs;
    std::map<std::uint64_t, mv3::LineageRef>                 lineage_refs;

    struct SegmentRow {
        std::string                  header;
        std::string                  body;
        std::optional<std::uint64_t> child;
        std::optional<std::uint64_t> generation;
        std::optional<std::string>   peers;
    };
    std::map<mv3::StreamId, std::map<std::uint64_t, SegmentRow>> streams;

    using DigestKey     = std::tuple<std::uint64_t, std::uint64_t, std::string>;
    using GenerationKey = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;
    using ChildKey      = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t>;
    std::map<DigestKey, std::uint64_t>              effects;
    std::map<DigestKey, std::uint64_t>              capsules;
    std::map<DigestKey, std::uint64_t>              synthesis;
    std::map<GenerationKey, mv3::GenerationLocator> generations;
    std::set<ChildKey>                              children;
    struct SharedBlobDesc {
        std::uint64_t codec         = 0;
        std::uint64_t raw_bytes_len = 0;
        std::uint64_t max_rel_depth = 0;
        std::string   body;
    };
    using SharedBlobKey = std::pair<std::uint64_t, std::string>;
    using BlobEdgeKey =
        std::tuple<std::uint64_t, rv3::StreamKind, std::uint64_t, std::uint64_t, std::string>;
    std::map<SharedBlobKey, SharedBlobDesc> shared_blobs;
    std::set<BlobEdgeKey>                   segment_blob_edges;

    {
        QueryStmt q(db, "SELECT ordinal, owner_scope FROM owner;");
        while (q.step()) {
            owners.emplace(q.text(1), q.u64(0));
        }
    }
    {
        QueryStmt q(db, "SELECT ordinal, owner_ordinal, lineage_ordinal, run_id FROM run;");
        while (q.step()) {
            const std::uint64_t ord = q.u64(0);
            const std::uint64_t own = q.u64(1);
            runs.emplace(ord, std::make_pair(own, q.opt_u64(2)));
            run_keys.emplace(std::make_pair(own, q.text(3)), ord);
        }
    }
    {
        QueryStmt q(db, "SELECT ordinal, owner_ordinal, lineage_id FROM lineage;");
        while (q.step()) {
            const std::uint64_t ord = q.u64(0);
            const std::uint64_t own = q.u64(1);
            lineages.emplace(ord, own);
            lineage_keys.emplace(std::make_pair(own, q.text(2)), ord);
        }
    }
    {
        QueryStmt q(db, "SELECT run_ordinal, sequence, fence, head_id, lease_id, lease_segment_sequence, "
                        "latest_command_sequence, from_v2 FROM run_ref;");
        while (q.step()) {
            mv3::RunRef ref;
            ref.sequence                = q.u64(1);
            ref.fence                   = q.u64(2);
            ref.head_id                 = q.text(3);
            ref.lease_id                = q.opt_text(4);
            ref.lease_segment_sequence  = q.opt_u64(5);
            ref.latest_command_sequence = q.opt_u64(6);
            ref.from_v2                 = q.u64(7) != 0;
            run_refs.emplace(q.u64(0), std::move(ref));
        }
    }
    {
        QueryStmt q(db, "SELECT parent_run_ordinal, sequence, head_id, from_v2 FROM relation_ref;");
        while (q.step()) {
            mv3::RelationRef ref;
            ref.sequence = q.u64(1);
            ref.head_id  = q.text(2);
            ref.from_v2  = q.u64(3) != 0;
            relation_refs.emplace(q.u64(0), std::move(ref));
        }
    }
    {
        QueryStmt q(db, "SELECT lineage_ordinal, sequence, head_id, from_v2 FROM lineage_ref;");
        while (q.step()) {
            mv3::LineageRef ref;
            ref.sequence = q.u64(1);
            ref.head_id  = q.text(2);
            ref.from_v2  = q.u64(3) != 0;
            lineage_refs.emplace(q.u64(0), std::move(ref));
        }
    }
    {
        QueryStmt q(db, "SELECT run_ordinal, sequence, header, body, peers FROM run_segment;");
        while (q.step()) {
            streams[mv3::StreamId{rv3::StreamKind::Run, q.u64(0)}][q.u64(1)] =
                SegmentRow{q.blob(2), q.blob(3), std::nullopt, std::nullopt, q.opt_blob(4)};
        }
    }
    {
        QueryStmt q(db, "SELECT parent_run_ordinal, sequence, child_run_ordinal, header, body, peers FROM relation_segment;");
        while (q.step()) {
            streams[mv3::StreamId{rv3::StreamKind::Relation, q.u64(0)}][q.u64(1)] =
                SegmentRow{q.blob(3), q.blob(4), q.opt_u64(2), std::nullopt, q.opt_blob(5)};
        }
    }
    {
        QueryStmt q(db, "SELECT lineage_ordinal, sequence, generation_ordinal, header, body, peers FROM lineage_segment;");
        while (q.step()) {
            streams[mv3::StreamId{rv3::StreamKind::Lineage, q.u64(0)}][q.u64(1)] =
                SegmentRow{q.blob(3), q.blob(4), std::nullopt, q.opt_u64(2), q.opt_blob(5)};
        }
    }
    {
        QueryStmt q(db, "SELECT owner_ordinal, run_ordinal, digest, sequence FROM effect_id_index;");
        while (q.step()) {
            effects.emplace(DigestKey{q.u64(0), q.u64(1), q.blob(2)}, q.u64(3));
        }
    }
    {
        QueryStmt q(db, "SELECT owner_ordinal, run_ordinal, digest, sequence FROM capsule_index;");
        while (q.step()) {
            capsules.emplace(DigestKey{q.u64(0), q.u64(1), q.blob(2)}, q.u64(3));
        }
    }
    {
        QueryStmt q(db, "SELECT owner_ordinal, run_ordinal, digest, sequence FROM synthesis_head_index;");
        while (q.step()) {
            synthesis.emplace(DigestKey{q.u64(0), q.u64(1), q.blob(2)}, q.u64(3));
        }
    }
    {
        QueryStmt q(db, "SELECT owner_ordinal, lineage_ordinal, generation_ordinal, "
                        "lineage_segment_sequence, run_ordinal, run_segment_sequence FROM generation_index;");
        while (q.step()) {
            generations.emplace(
                GenerationKey{q.u64(0), q.u64(1), q.u64(2)},
                mv3::GenerationLocator{q.u64(3), q.u64(4), q.u64(5)});
        }
    }
    {
        QueryStmt q(db, "SELECT owner_ordinal, parent_run_ordinal, child_run_ordinal, sequence FROM child_index;");
        while (q.step()) {
            children.emplace(q.u64(0), q.u64(1), q.u64(2), q.u64(3));
        }
    }
    {
        QueryStmt q(db,
                    "SELECT owner_ordinal, digest, codec, raw_bytes_len, max_rel_depth, body "
                    "FROM shared_blob ORDER BY owner_ordinal ASC, digest ASC;");
        while (q.step()) {
            shared_blobs.emplace(
                SharedBlobKey{q.u64(0), q.blob(1)},
                SharedBlobDesc{q.u64(2), q.u64(3), q.u64(4), q.blob(5)});
        }
    }
    {
        QueryStmt q(db,
                    "SELECT owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, blob_digest "
                    "FROM segment_blob_edge "
                    "ORDER BY owner_ordinal ASC, src_stream_kind ASC, src_subject_ordinal ASC, "
                    "src_sequence ASC, blob_digest ASC;");
        while (q.step()) {
            const auto* kentry = rv3::find_stream_kind_code(static_cast<std::uint32_t>(q.u64(1)));
            if (kentry == nullptr) {
                throw std::runtime_error("unknown src_stream_kind in segment_blob_edge");
            }
            segment_blob_edges.emplace(q.u64(0), kentry->kind, q.u64(2), q.u64(3), q.blob(4));
        }
    }

    const auto opt_text = [](const std::optional<std::uint64_t>& v) {
        return v ? std::to_string(*v) : std::string("-");
    };
    const auto kind_name = [](rv3::StreamKind kind) {
        const rv3::StreamKindEntry* entry = rv3::find_stream_kind(kind);
        return entry != nullptr ? std::string(entry->name) : std::string("stream");
    };

    std::ostringstream out;
    out << "counters owner=" << next_owner << " run=" << next_run << " lineage=" << next_lineage << '\n';
    for (const auto& [name, ord] : owners) {
        out << "owner " << ord << ' ' << encode_hex(name) << '\n';
    }
    for (const auto& [key, ord] : run_keys) {
        out << "run_key " << key.first << ' ' << encode_hex(key.second) << " -> " << ord << '\n';
    }
    for (const auto& [key, ord] : lineage_keys) {
        out << "lineage_key " << key.first << ' ' << encode_hex(key.second) << " -> " << ord << '\n';
    }
    for (const auto& [ord, row] : runs) {
        out << "run " << ord << " owner=" << row.first << " lineage=" << opt_text(row.second) << '\n';
    }
    for (const auto& [ord, own] : lineages) {
        out << "lineage " << ord << " owner=" << own << '\n';
    }
    for (const auto& [ord, ref] : run_refs) {
        out << "run_ref " << ord << " seq=" << ref.sequence << " fence=" << ref.fence
            << " head=" << encode_hex(ref.head_id)
            << " lease=" << (ref.lease_id ? encode_hex(*ref.lease_id) : std::string("-"))
            << " lease_seq=" << opt_text(ref.lease_segment_sequence)
            << " command=" << opt_text(ref.latest_command_sequence) << " v2=" << ref.from_v2 << '\n';
    }
    for (const auto& [ord, ref] : relation_refs) {
        out << "relation_ref " << ord << " seq=" << ref.sequence << " head=" << encode_hex(ref.head_id)
            << " v2=" << ref.from_v2 << '\n';
    }
    for (const auto& [ord, ref] : lineage_refs) {
        out << "lineage_ref " << ord << " seq=" << ref.sequence << " head=" << encode_hex(ref.head_id)
            << " v2=" << ref.from_v2 << '\n';
    }
    for (const auto& [id, segs] : streams) {
        const std::uint64_t first  = segs.empty() ? 0 : segs.begin()->first;
        const std::uint64_t length = segs.empty() ? 0 : segs.rbegin()->first;
        out << "stream " << kind_name(id.kind) << ' ' << id.subject << " length=" << length;
        if (first > 1) out << " first=" << first;
        out << '\n';
        for (std::uint64_t seq = first; !segs.empty() && seq <= length; ++seq) {
            const SegmentRow& seg = segs.at(seq);
            out << "  segment " << seq << " header=" << encode_hex(seg.header)
                << " body=" << encode_hex(seg.body) << " child=" << opt_text(seg.child)
                << " generation=" << opt_text(seg.generation)
                << " peers=" << (seg.peers ? encode_hex(*seg.peers) : std::string("-")) << '\n';
        }
    }
    const auto emit_digests = [&](const char* name, const std::map<DigestKey, std::uint64_t>& rows) {
        for (const auto& [key, seq] : rows) {
            out << name << ' ' << std::get<0>(key) << ' ' << std::get<1>(key) << ' '
                << encode_hex(std::get<2>(key)) << " -> " << seq << '\n';
        }
    };
    emit_digests("effect", effects);
    emit_digests("capsule", capsules);
    emit_digests("synthesis", synthesis);
    for (const auto& [key, loc] : generations) {
        out << "generation " << std::get<0>(key) << ' ' << std::get<1>(key) << ' ' << std::get<2>(key) << " -> "
            << loc.lineage_segment_sequence << ' ' << loc.run_ordinal << ' ' << loc.run_segment_sequence << '\n';
    }
    for (const ChildKey& key : children) {
        out << "child " << std::get<0>(key) << ' ' << std::get<1>(key) << ' ' << std::get<2>(key) << ' '
            << std::get<3>(key) << '\n';
    }
    for (const auto& [bkey, blob] : shared_blobs) {
        out << "shared_blob " << bkey.first << ' ' << encode_hex(bkey.second) << " codec=" << blob.codec
            << " len=" << blob.raw_bytes_len << " depth=" << blob.max_rel_depth
            << " body=" << encode_hex(blob.body) << '\n';
    }
    for (const BlobEdgeKey& edge : segment_blob_edges) {
        out << "segment_blob_edge " << std::get<0>(edge) << ' ' << kind_name(std::get<1>(edge)) << ' '
            << std::get<2>(edge) << ' ' << std::get<3>(edge) << ' ' << encode_hex(std::get<4>(edge)) << '\n';
    }
    return out.str();
}

struct ParsedSegment {
    std::string                  header;
    std::string                  body;
    std::optional<std::uint64_t> child;
    std::optional<std::uint64_t> generation;
    std::optional<std::string>   peers_blob;
};

struct ParsedLayout {
    std::string                                        raw_text;
    std::uint64_t                                      next_owner   = 1;
    std::uint64_t                                      next_run     = 1;
    std::uint64_t                                      next_lineage = 1;
    std::map<std::uint64_t, std::string>               owners_by_ord;
    std::map<std::uint64_t, std::pair<std::uint64_t, std::string>> runs_by_ord;
    std::map<std::uint64_t, std::pair<std::uint64_t, std::string>> lineages_by_ord;
    std::map<std::uint64_t, std::optional<std::uint64_t>> run_lineages;
    std::map<std::uint64_t, mv3::RunRef>               run_refs;
    std::map<std::uint64_t, mv3::RelationRef>          relation_refs;
    std::map<std::uint64_t, mv3::LineageRef>           lineage_refs;
    std::map<mv3::StreamId, std::vector<ParsedSegment>> streams;

    using DigestKey     = std::tuple<std::uint64_t, std::uint64_t, std::string>;
    using GenerationKey = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;
    using ChildKey      = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t>;
    std::map<DigestKey, std::uint64_t>              effects;
    std::map<DigestKey, std::uint64_t>              capsules;
    std::map<DigestKey, std::uint64_t>              synthesis;
    std::map<GenerationKey, mv3::GenerationLocator> generations;
    std::set<ChildKey>                              children;
    struct ParsedSharedBlob {
        std::uint64_t                      codec         = 0;
        std::uint64_t                      raw_bytes_len = 0;
        std::uint64_t                      max_rel_depth = 0;
        std::shared_ptr<const std::string> body;
    };
    using SharedBlobKey = std::pair<std::uint64_t, std::string>;
    using BlobEdgeKey =
        std::tuple<std::uint64_t, rv3::StreamKind, std::uint64_t, std::uint64_t, std::string>;
    std::map<SharedBlobKey, ParsedSharedBlob> shared_blobs;
    std::set<BlobEdgeKey>                     segment_blob_edges;
};

inline std::vector<std::string_view> split_spaces_exact(std::string_view line) {
    std::vector<std::string_view> parts;
    std::size_t pos = 0;
    while (pos <= line.size()) {
        const std::size_t next = line.find(' ', pos);
        if (next == std::string_view::npos) {
            parts.push_back(line.substr(pos));
            break;
        }
        parts.push_back(line.substr(pos, next - pos));
        pos = next + 1;
    }
    return parts;
}

inline std::string_view strip_key(std::string_view tok, std::string_view prefix) {
    if (tok.substr(0, prefix.size()) != prefix) {
        throw std::invalid_argument("expected token prefix '" + std::string(prefix) + "' in '" + std::string(tok) + "'");
    }
    return tok.substr(prefix.size());
}

inline rv3::StreamKind parse_stream_kind_name(std::string_view name) {
    for (const rv3::StreamKind k : {rv3::StreamKind::Run, rv3::StreamKind::Relation, rv3::StreamKind::Lineage}) {
        const auto* entry = rv3::find_stream_kind(k);
        if (entry != nullptr && entry->name == name) return k;
    }
    throw std::invalid_argument("unknown stream kind name: " + std::string(name));
}

inline ParsedLayout parse_layout_description(std::string_view desc) {
    ParsedLayout out;
    out.raw_text = std::string(desc);
    std::optional<mv3::StreamId> active_stream;

    std::size_t pos = 0;
    while (pos < desc.size()) {
        std::size_t eol = desc.find('\n', pos);
        if (eol == std::string_view::npos) eol = desc.size();
        const std::string_view line = desc.substr(pos, eol - pos);
        pos = eol + 1;
        if (line.empty()) continue;

        if (line.substr(0, 2) == "  ") {
            const auto t = split_spaces_exact(line.substr(2));
            if (t.size() != 7 || t[0] != "segment" || !active_stream) {
                throw std::invalid_argument("malformed segment line");
            }
            ParsedSegment seg;
            seg.header     = decode_hex(strip_key(t[2], "header="));
            seg.body       = decode_hex(strip_key(t[3], "body="));
            seg.child      = parse_opt_u64_token(strip_key(t[4], "child="));
            seg.generation = parse_opt_u64_token(strip_key(t[5], "generation="));
            seg.peers_blob = parse_opt_hex_token(strip_key(t[6], "peers="));
            out.streams[*active_stream].push_back(std::move(seg));
            continue;
        }
        active_stream.reset();

        const auto t = split_spaces_exact(line);
        if (t[0] == "counters") {
            out.next_owner   = parse_u64_token(strip_key(t[1], "owner="));
            out.next_run     = parse_u64_token(strip_key(t[2], "run="));
            out.next_lineage = parse_u64_token(strip_key(t[3], "lineage="));
        } else if (t[0] == "owner") {
            out.owners_by_ord[parse_u64_token(t[1])] = decode_hex(t[2]);
        } else if (t[0] == "run_key") {
            out.runs_by_ord[parse_u64_token(t[4])] = {parse_u64_token(t[1]), decode_hex(t[2])};
        } else if (t[0] == "lineage_key") {
            out.lineages_by_ord[parse_u64_token(t[4])] = {parse_u64_token(t[1]), decode_hex(t[2])};
        } else if (t[0] == "run") {
            out.run_lineages[parse_u64_token(t[1])] = parse_opt_u64_token(strip_key(t[3], "lineage="));
        } else if (t[0] == "lineage") {
            continue;
        } else if (t[0] == "run_ref") {
            mv3::RunRef ref;
            ref.sequence                = parse_u64_token(strip_key(t[2], "seq="));
            ref.fence                   = parse_u64_token(strip_key(t[3], "fence="));
            ref.head_id                 = decode_hex(strip_key(t[4], "head="));
            ref.lease_id                = parse_opt_hex_token(strip_key(t[5], "lease="));
            ref.lease_segment_sequence  = parse_opt_u64_token(strip_key(t[6], "lease_seq="));
            ref.latest_command_sequence = parse_opt_u64_token(strip_key(t[7], "command="));
            ref.from_v2                 = parse_u64_token(strip_key(t[8], "v2=")) != 0;
            out.run_refs[parse_u64_token(t[1])] = std::move(ref);
        } else if (t[0] == "relation_ref") {
            mv3::RelationRef ref;
            ref.sequence = parse_u64_token(strip_key(t[2], "seq="));
            ref.head_id  = decode_hex(strip_key(t[3], "head="));
            ref.from_v2  = parse_u64_token(strip_key(t[4], "v2=")) != 0;
            out.relation_refs[parse_u64_token(t[1])] = std::move(ref);
        } else if (t[0] == "lineage_ref") {
            mv3::LineageRef ref;
            ref.sequence = parse_u64_token(strip_key(t[2], "seq="));
            ref.head_id  = decode_hex(strip_key(t[3], "head="));
            ref.from_v2  = parse_u64_token(strip_key(t[4], "v2=")) != 0;
            out.lineage_refs[parse_u64_token(t[1])] = std::move(ref);
        } else if (t[0] == "stream") {
            active_stream = mv3::StreamId{parse_stream_kind_name(t[1]), parse_u64_token(t[2])};
            (void)out.streams[*active_stream];
        } else if (t[0] == "effect") {
            out.effects[{parse_u64_token(t[1]), parse_u64_token(t[2]), decode_hex(t[3])}] = parse_u64_token(t[5]);
        } else if (t[0] == "capsule") {
            out.capsules[{parse_u64_token(t[1]), parse_u64_token(t[2]), decode_hex(t[3])}] = parse_u64_token(t[5]);
        } else if (t[0] == "synthesis") {
            out.synthesis[{parse_u64_token(t[1]), parse_u64_token(t[2]), decode_hex(t[3])}] = parse_u64_token(t[5]);
        } else if (t[0] == "generation") {
            out.generations[{parse_u64_token(t[1]), parse_u64_token(t[2]), parse_u64_token(t[3])}] =
                mv3::GenerationLocator{parse_u64_token(t[5]), parse_u64_token(t[6]), parse_u64_token(t[7])};
        } else if (t[0] == "child") {
            out.children.emplace(parse_u64_token(t[1]), parse_u64_token(t[2]), parse_u64_token(t[3]),
                                 parse_u64_token(t[4]));
        } else if (t[0] == "shared_blob") {
            ParsedLayout::ParsedSharedBlob blob;
            blob.codec                   = parse_u64_token(strip_key(t[3], "codec="));
            blob.raw_bytes_len           = parse_u64_token(strip_key(t[4], "len="));
            blob.max_rel_depth           = parse_u64_token(strip_key(t[5], "depth="));
            const auto body_opt          = parse_opt_hex_token(strip_key(t[6], "body="));
            if (body_opt) {
                blob.body = std::make_shared<const std::string>(*body_opt);
            }
            out.shared_blobs.emplace(
                ParsedLayout::SharedBlobKey{parse_u64_token(t[1]), decode_hex(t[2])}, std::move(blob));
        } else if (t[0] == "segment_blob_edge") {
            out.segment_blob_edges.emplace(
                parse_u64_token(t[1]), parse_stream_kind_name(t[2]), parse_u64_token(t[3]), parse_u64_token(t[4]),
                decode_hex(t[5]));
        }
    }
    return out;
}

inline void sync_layout_delta_to_sqlite(sqlite3* db, const ParsedLayout& prev, const ParsedLayout& cur) {
    if (prev.raw_text == cur.raw_text) return;

    // 1. Allocate new ordinals in exact ascending order and record any newly assigned run->lineage associations.
    const bool need_ordinals =
        cur.next_owner > prev.next_owner || cur.next_run > prev.next_run || cur.next_lineage > prev.next_lineage;
    bool need_run_lineages = false;
    for (const auto& [run_ord, lin_opt] : cur.run_lineages) {
        if (!lin_opt) continue;
        const auto it = prev.run_lineages.find(run_ord);
        if (it == prev.run_lineages.end() || it->second != lin_opt) {
            need_run_lineages = true;
            break;
        }
    }
    if (need_ordinals || need_run_lineages) {
        SqliteStage ord_stage(db);
        for (std::uint64_t o = prev.next_owner; o < cur.next_owner; ++o) {
            ASSERT_EQ(ord_stage.owner_ordinal(cur.owners_by_ord.at(o)), o);
        }
        for (std::uint64_t l = prev.next_lineage; l < cur.next_lineage; ++l) {
            const auto& [own, id] = cur.lineages_by_ord.at(l);
            ASSERT_EQ(ord_stage.lineage_ordinal(own, id), l);
        }
        for (std::uint64_t r = prev.next_run; r < cur.next_run; ++r) {
            const auto& [own, id] = cur.runs_by_ord.at(r);
            ASSERT_EQ(ord_stage.run_ordinal(own, id), r);
        }
        for (const auto& [run_ord, lin_opt] : cur.run_lineages) {
            if (!lin_opt) continue;
            const auto it = prev.run_lineages.find(run_ord);
            if (it == prev.run_lineages.end() || it->second != lin_opt) {
                ord_stage.set_run_lineage(run_ord, *lin_opt);
            }
        }
        const auto res = commit_sqlite_stage(db, ord_stage);
        ASSERT_TRUE(res.ok()) << res.verdict.detail;
    }

    // 2. Partition all newly appended segments into atomic peer/generation transaction components.
    struct NewSeg {
        rv3::SegmentKey               key;
        ParsedSegment                 parsed;
        std::vector<rv3::TransactionPeer> peers;
    };
    std::vector<NewSeg>                   new_segs;
    std::map<rv3::SegmentKey, std::size_t> seg_index;
    std::map<mv3::StreamId, std::uint64_t> committed_seq;

    for (const auto& [id, segs] : cur.streams) {
        const auto prev_it = prev.streams.find(id);
        const std::uint64_t prev_len = prev_it == prev.streams.end() ? 0 : prev_it->second.size();
        committed_seq[id] = prev_len;
        for (std::uint64_t seq = prev_len + 1; seq <= segs.size(); ++seq) {
            const ParsedSegment& ps = segs[static_cast<std::size_t>(seq - 1)];
            std::vector<rv3::TransactionPeer> decoded_peers;
            if (ps.peers_blob) {
                decoded_peers = rv3::decode_transaction_peers(*ps.peers_blob);
            }
            const rv3::SegmentKey key{id.kind, id.subject, seq};
            const std::size_t     idx = new_segs.size();
            seg_index.emplace(key, idx);
            new_segs.push_back(NewSeg{key, ps, std::move(decoded_peers)});
        }
    }
    if (new_segs.empty()) return;

    std::vector<std::size_t> uf(new_segs.size());
    std::iota(uf.begin(), uf.end(), 0);
    std::function<std::size_t(std::size_t)> find_root = [&](std::size_t x) -> std::size_t {
        return uf[x] == x ? x : (uf[x] = find_root(uf[x]));
    };
    const auto unite = [&](std::size_t a, std::size_t b) {
        a = find_root(a);
        b = find_root(b);
        if (a != b) uf[b] = a;
    };

    for (std::size_t i = 0; i < new_segs.size(); ++i) {
        for (const rv3::TransactionPeer& peer : new_segs[i].peers) {
            const rv3::SegmentKey pkey{peer.kind, peer.subject, peer.sequence};
            const auto found = seg_index.find(pkey);
            if (found != seg_index.end()) {
                unite(i, found->second);
            }
        }
    }
    for (const auto& [gkey, loc] : cur.generations) {
        if (prev.generations.count(gkey) != 0) continue;
        const auto l_it = seg_index.find(rv3::SegmentKey{rv3::StreamKind::Lineage, std::get<1>(gkey), loc.lineage_segment_sequence});
        const auto r_it = seg_index.find(rv3::SegmentKey{rv3::StreamKind::Run, loc.run_ordinal, loc.run_segment_sequence});
        if (l_it != seg_index.end() && r_it != seg_index.end()) {
            unite(l_it->second, r_it->second);
        }
    }

    std::map<std::size_t, std::vector<std::size_t>> components;
    for (std::size_t i = 0; i < new_segs.size(); ++i) {
        components[find_root(i)].push_back(i);
    }

    const SqliteLayoutSource source(db);
    std::set<std::size_t>    pending_comps;
    for (const auto& [root, _] : components) pending_comps.insert(root);

    while (!pending_comps.empty()) {
        std::optional<std::size_t> ready_root;
        for (const std::size_t root : pending_comps) {
            bool ok = true;
            for (const std::size_t idx : components.at(root)) {
                const auto& key = new_segs[idx].key;
                if (key.sequence != committed_seq.at(mv3::StreamId{key.kind, key.subject}) + 1) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                ready_root = root;
                break;
            }
        }
        ASSERT_TRUE(ready_root.has_value()) << "could not find ready transaction component while syncing SQLite layout";
        const auto& seg_indices = components.at(*ready_root);

        mv3::WritePlan plan;
        std::map<rv3::SegmentKey, std::size_t> in_comp;
        for (const std::size_t idx : seg_indices) {
            const NewSeg& ns = new_segs[idx];
            in_comp.emplace(ns.key, idx);

            mv3::PlannedSegment ps;
            ps.key                        = ns.key;
            ps.segment.header             = ns.parsed.header;
            ps.segment.body               = ns.parsed.body;
            ps.columns.child_run_ordinal  = ns.parsed.child;
            ps.columns.generation_ordinal = ns.parsed.generation;
            ps.columns.peers              = ns.peers;
            plan.segments.push_back(std::move(ps));
        }

        const auto add_digests = [&](const auto& cur_map, const auto& prev_map, auto& out_vec) {
            for (const auto& [dkey, seq] : cur_map) {
                if (prev_map.count(dkey) != 0) continue;
                const rv3::SegmentKey target{rv3::StreamKind::Run, std::get<1>(dkey), seq};
                if (in_comp.count(target) != 0) {
                    out_vec.push_back(mv3::PlannedDigestRow{
                        std::get<0>(dkey), std::get<1>(dkey), std::get<2>(dkey), seq});
                }
            }
        };
        add_digests(cur.effects, prev.effects, plan.effect_rows);
        add_digests(cur.capsules, prev.capsules, plan.capsule_rows);
        add_digests(cur.synthesis, prev.synthesis, plan.synthesis_rows);

        for (const auto& [gkey, loc] : cur.generations) {
            if (prev.generations.count(gkey) != 0) continue;
            if (in_comp.count(rv3::SegmentKey{rv3::StreamKind::Lineage, std::get<1>(gkey), loc.lineage_segment_sequence}) != 0) {
                plan.generation_rows.push_back(mv3::PlannedGenerationRow{
                    std::get<0>(gkey), std::get<1>(gkey), std::get<2>(gkey), loc});
            }
        }
        for (const auto& ckey : cur.children) {
            if (prev.children.count(ckey) != 0) continue;
            if (in_comp.count(rv3::SegmentKey{rv3::StreamKind::Relation, std::get<1>(ckey), std::get<3>(ckey)}) != 0) {
                plan.child_rows.push_back(mv3::PlannedChildRow{
                    std::get<0>(ckey), mv3::RelationSubject{std::get<1>(ckey)}, std::get<2>(ckey), std::get<3>(ckey)});
            }
        }
        std::set<ParsedLayout::SharedBlobKey> comp_blob_keys;
        for (const auto& ekey : cur.segment_blob_edges) {
            if (prev.segment_blob_edges.count(ekey) != 0) continue;
            const rv3::SegmentKey src_key{std::get<1>(ekey), std::get<2>(ekey), std::get<3>(ekey)};
            if (in_comp.count(src_key) == 0) continue;
            plan.segment_blob_edges.push_back(mv3::SegmentBlobEdge{
                std::get<0>(ekey), std::get<1>(ekey), std::get<2>(ekey), std::get<3>(ekey), std::get<4>(ekey)});
            const ParsedLayout::SharedBlobKey bkey{std::get<0>(ekey), std::get<4>(ekey)};
            if (comp_blob_keys.insert(bkey).second) {
                const auto& b = cur.shared_blobs.at(bkey);
                plan.shared_blobs.push_back(mv3::SharedBlobRow{
                    bkey.first, bkey.second, b.codec, b.raw_bytes_len, b.max_rel_depth, b.body});
            }
        }

        for (const std::size_t idx : seg_indices) {
            const rv3::SegmentKey& key = new_segs[idx].key;
            if (key.kind == rv3::StreamKind::Run) {
                const auto cur_ref = source.run_ref(key.subject);
                const auto& final_ref = cur.run_refs.at(key.subject);
                mv3::PlannedRunMove mv;
                mv.run = key.subject;
                if (cur_ref) mv.expected = mv3::RefTuple{cur_ref->sequence, cur_ref->fence, cur_ref->head_id};
                if (key.sequence == final_ref.sequence) {
                    mv.next = final_ref;
                } else {
                    mv.next.sequence = key.sequence;
                    mv.next.fence    = 0;
                    mv.next.head_id  = "pending-head-" + std::to_string(key.sequence);
                }
                plan.run_moves.push_back(std::move(mv));
            } else if (key.kind == rv3::StreamKind::Relation) {
                const auto cur_ref = source.relation_ref(mv3::RelationSubject{key.subject});
                const auto& final_ref = cur.relation_refs.at(key.subject);
                mv3::PlannedRelationMove mv;
                mv.subject = mv3::RelationSubject{key.subject};
                if (cur_ref) mv.expected = mv3::RefTuple{cur_ref->sequence, std::nullopt, cur_ref->head_id};
                if (key.sequence == final_ref.sequence) {
                    mv.next = final_ref;
                } else {
                    mv.next.sequence = key.sequence;
                    mv.next.head_id  = "pending-head-" + std::to_string(key.sequence);
                }
                plan.relation_moves.push_back(std::move(mv));
            } else if (key.kind == rv3::StreamKind::Lineage) {
                const auto cur_ref = source.lineage_ref(key.subject);
                const auto& final_ref = cur.lineage_refs.at(key.subject);
                mv3::PlannedLineageMove mv;
                mv.lineage = key.subject;
                if (cur_ref) mv.expected = mv3::RefTuple{cur_ref->sequence, std::nullopt, cur_ref->head_id};
                if (key.sequence == final_ref.sequence) {
                    mv.next = final_ref;
                } else {
                    mv.next.sequence = key.sequence;
                    mv.next.head_id  = "pending-head-" + std::to_string(key.sequence);
                }
                plan.lineage_moves.push_back(std::move(mv));
            }
        }

        SqliteStage stage(db);
        mv3::apply_v3_write_plan(stage, plan);
        const auto res = commit_sqlite_stage(db, stage);
        ASSERT_TRUE(res.ok()) << res.verdict.detail;

        for (const std::size_t idx : seg_indices) {
            const rv3::SegmentKey& key = new_segs[idx].key;
            committed_seq[mv3::StreamId{key.kind, key.subject}] = key.sequence;
        }
        pending_comps.erase(*ready_root);
    }
}

struct ReadSubjects {
    std::set<std::string>                        owners;
    std::set<std::string>                        runs;
    std::set<std::string>                        children;
    std::set<std::string>                        lineages;
    std::map<std::string, std::set<std::string>> lineage_heads;
    std::set<std::string>                        effect_ids;
};

inline ReadSubjects collect_read_subjects(const ParsedLayout&                   parsed,
                                          const test_support::ShadowSubjects* extra = nullptr) {
    ReadSubjects out;
    for (const auto& [_, name] : parsed.owners_by_ord) out.owners.insert(name);
    for (const auto& [_, pair] : parsed.runs_by_ord) out.runs.insert(pair.second);
    for (const auto& [_, pair] : parsed.lineages_by_ord) out.lineages.insert(pair.second);
    for (const auto& [_, ref] : parsed.lineage_refs) {
        if (!ref.head_id.empty()) {
            for (const auto& l : out.lineages) out.lineage_heads[l].insert(ref.head_id);
        }
    }
    if (extra != nullptr) {
        if (!extra->owner.empty()) out.owners.insert(extra->owner);
        out.runs.insert(extra->runs.begin(), extra->runs.end());
        out.children.insert(extra->children.begin(), extra->children.end());
        out.lineages.insert(extra->lineages.begin(), extra->lineages.end());
        for (const auto& [l, heads] : extra->lineage_heads) {
            out.lineage_heads[l].insert(heads.begin(), heads.end());
        }
        out.effect_ids.insert(extra->effect_ids.begin(), extra->effect_ids.end());
    }
    out.owners.insert("");
    out.owners.insert("absent-owner");
    out.runs.insert("");
    out.runs.insert("absent-run");
    out.children.insert("");
    out.children.insert("absent-child");
    out.children.insert(out.runs.begin(), out.runs.end());
    out.lineages.insert("");
    out.lineages.insert("absent-lineage");
    out.effect_ids.insert("");
    out.effect_ids.insert("absent-effect");
    return out;
}

template <class Fn>
std::string capture_outcome_tag(Fn&& fn) {
    try {
        fn();
        return "ok";
    } catch (const mv3::StoredSegmentCorrupt& e) {
        return "corrupt:" + std::to_string(static_cast<unsigned>(e.reason()));
    } catch (const mv3::HistoryCorrupt& e) {
        return "history:" + std::to_string(static_cast<unsigned>(e.reason()));
    } catch (const rv3::RecordV3Error& e) {
        return "record:" + std::to_string(static_cast<unsigned>(e.code()));
    }
}

template <class FnMem, class FnSql>
void compare_optional_outcome(test_support::Diff& diff, std::string_view label, FnMem&& fn_mem, FnSql&& fn_sql) {
    decltype(fn_mem()) m_val;
    decltype(fn_sql()) s_val;
    const std::string m_tag = capture_outcome_tag([&] { m_val = fn_mem(); });
    const std::string s_tag = capture_outcome_tag([&] { s_val = fn_sql(); });
    diff.check(m_tag == s_tag, std::string(label) + " outcome mismatch: mem=" + m_tag + " sql=" + s_tag);
    if (m_tag == "ok" && s_tag == "ok") {
        diff.same(m_val, s_val, std::string(label));
    }
}

template <class FnMem, class FnSql>
void compare_vector_outcome(test_support::Diff& diff, std::string_view label, FnMem&& fn_mem, FnSql&& fn_sql) {
    compare_optional_outcome(diff, label, std::forward<FnMem>(fn_mem), std::forward<FnSql>(fn_sql));
}

inline void compare_sqlite_and_memory_all_reads(const mv3::MemoryV3Storage&         mem_v3,
                                                const SqliteV3Codec&                sql_codec,
                                                const SqliteLayoutSource&           sql_source,
                                                const ParsedLayout&                 parsed,
                                                const test_support::ShadowSubjects* extra_subjects,
                                                const std::string&                  step_label) {
    SCOPED_TRACE("SQLite vs Memory reads after: " + step_label);
    const ReadSubjects         subjects = collect_read_subjects(parsed, extra_subjects);
    test_support::Differences  found;
    test_support::Diff         diff(found);
    const mv3::MemoryV3Reader  m_reader(mem_v3);
    const mv3::V3Reader        s_reader(sql_codec.env(), sql_source);

    const std::array<std::uint64_t, 6> afters      = {0, 1, 2, 3, 4, 1000};
    const std::array<std::uint64_t, 5> generations = {0, 1, 2, 3, 4};
    const std::array<std::uint64_t, 5> fences      = {0, 1, 2, 3, 100};

    for (const std::string& owner : subjects.owners) {
        mv3::MemoryV3Reads m_reads(mem_v3, owner);
        mv3::V3Reads       s_reads(sql_codec.env(), sql_source, owner);
        using Lock = transition::TransitionReads::Lock;

        for (const std::string& r : subjects.runs) {
            diff.set_context("owner '" + owner + "', run '" + r + "': ");
            diff.guarded("public and validator reads of run", [&] {
                {
                    std::optional<ProgramRunPublicationHead> mv;
                    std::optional<ProgramRunPublicationHead> sv;
                    const std::string m_t = capture_outcome_tag([&] { mv = m_reader.run_publication_head(owner, r); });
                    const std::string s_t = capture_outcome_tag([&] { sv = s_reader.run_publication_head(owner, r); });
                    diff.check(m_t == s_t, "run_publication_head outcome mismatch: mem=" + m_t + " sql=" + s_t);
                    if (m_t == "ok" && s_t == "ok") {
                        diff.check(mv.has_value() == sv.has_value(), "run_publication_head presence");
                        if (mv && sv) {
                            diff.same(std::optional<ProgramRunRecord>(mv->run_record),
                                      std::optional<ProgramRunRecord>(sv->run_record), "run_publication_head run_record");
                            diff.same(std::optional<ProgramJournalRecord>(mv->journal_record),
                                      std::optional<ProgramJournalRecord>(sv->journal_record),
                                      "run_publication_head journal_record");
                        }
                    }
                }
                {
                    std::optional<ProgramCommandPublicationHead> mv;
                    std::optional<ProgramCommandPublicationHead> sv;
                    const std::string m_t =
                        capture_outcome_tag([&] { mv = m_reader.command_publication_head(owner, r); });
                    const std::string s_t =
                        capture_outcome_tag([&] { sv = s_reader.command_publication_head(owner, r); });
                    diff.check(m_t == s_t, "command_publication_head outcome mismatch: mem=" + m_t + " sql=" + s_t);
                    if (m_t == "ok" && s_t == "ok") {
                        diff.check(mv.has_value() == sv.has_value(), "command_publication_head presence");
                        if (mv && sv) {
                            diff.same(std::optional<ProgramRunRecord>(mv->run_record),
                                      std::optional<ProgramRunRecord>(sv->run_record),
                                      "command_publication_head run_record");
                            diff.same(mv->latest_command, sv->latest_command,
                                      "command_publication_head latest_command");
                        }
                    }
                }
                compare_optional_outcome(diff, "run", [&] { return m_reader.run(owner, r); },
                                         [&] { return s_reader.run(owner, r); });
                compare_optional_outcome(diff, "latest", [&] { return m_reader.latest(owner, r); },
                                         [&] { return s_reader.latest(owner, r); });

                for (const std::uint64_t after : afters) {
                    const std::string suffix = " after " + std::to_string(after);
                    compare_vector_outcome(diff, "events" + suffix,
                                           [&] { return m_reader.events(owner, r, after); },
                                           [&] { return s_reader.events(owner, r, after); });
                    compare_vector_outcome(diff, "effects" + suffix,
                                           [&] { return m_reader.effects(owner, r, after); },
                                           [&] { return s_reader.effects(owner, r, after); });
                    compare_vector_outcome(diff, "javascript_commands" + suffix,
                                           [&] { return m_reader.javascript_commands(owner, r, after); },
                                           [&] { return s_reader.javascript_commands(owner, r, after); });
                    compare_vector_outcome(diff, "context_publications" + suffix,
                                           [&] { return m_reader.context_publications(owner, r, after); },
                                           [&] { return s_reader.context_publications(owner, r, after); });
                }
                compare_vector_outcome(diff, "child_syntheses",
                                       [&] { return m_reader.child_syntheses(owner, r); },
                                       [&] { return s_reader.child_syntheses(owner, r); });
                compare_vector_outcome(diff, "hook_outbox_entries",
                                       [&] { return m_reader.hook_outbox_entries(owner, r); },
                                       [&] { return s_reader.hook_outbox_entries(owner, r); });
                compare_optional_outcome(diff, "migration_plan",
                                         [&] { return m_reader.migration_plan(owner, r); },
                                         [&] { return s_reader.migration_plan(owner, r); });
                compare_optional_outcome(diff, "run_lineage",
                                         [&] { return m_reader.run_lineage(owner, r); },
                                         [&] { return s_reader.run_lineage(owner, r); });
                compare_optional_outcome(diff, "execution_lease",
                                         [&] { return m_reader.execution_lease(owner, r); },
                                         [&] { return s_reader.execution_lease(owner, r); });
                compare_optional_outcome(diff, "child_relation_head",
                                         [&] { return m_reader.child_relation_head(owner, r); },
                                         [&] { return s_reader.child_relation_head(owner, r); });
                compare_vector_outcome(diff, "child_relations(all)",
                                       [&] { return m_reader.child_relations(owner, r, false); },
                                       [&] { return s_reader.child_relations(owner, r, false); });
                compare_vector_outcome(diff, "child_relations(open)",
                                       [&] { return m_reader.child_relations(owner, r, true); },
                                       [&] { return s_reader.child_relations(owner, r, true); });
                for (const std::string& c : subjects.children) {
                    compare_optional_outcome(diff, "child_relation(" + c + ")",
                                             [&] { return m_reader.child_relation(owner, r, c); },
                                             [&] { return s_reader.child_relation(owner, r, c); });
                    compare_optional_outcome(diff, "V3Reads::relation_row(" + c + ")",
                                             [&] { return m_reads.relation_row(r, c, Lock::None); },
                                             [&] { return s_reads.relation_row(r, c, Lock::None); });
                }
                for (const std::uint64_t f : fences) {
                    diff.check(m_reader.writer_is_stale(owner, r, f) == s_reader.writer_is_stale(owner, r, f),
                               "writer_is_stale(" + std::to_string(f) + ")");
                }

                // current_run(with_migration_plan = true and false, matching head and non-head id)
                std::string head_id = "absent-head";
                if (const auto j = m_reader.latest(owner, r)) head_id = j->id;
                for (const std::string& probe : {head_id, std::string("not-the-head")}) {
                    for (const bool with_plan : {true, false}) {
                        const std::string tag = "current_run(probe=" + probe + ", plan=" + std::to_string(with_plan) + ")";
                        std::optional<mv3::CurrentRun> mc;
                        std::optional<mv3::CurrentRun> sc;
                        const std::string m_t = capture_outcome_tag([&] { mc = m_reader.current_run(owner, r, probe, with_plan); });
                        const std::string s_t = capture_outcome_tag([&] { sc = s_reader.current_run(owner, r, probe, with_plan); });
                        diff.check(m_t == s_t, tag + " outcome mismatch");
                        if (m_t == "ok" && s_t == "ok") {
                            diff.check(mc.has_value() == sc.has_value(), tag + " presence");
                            if (mc && sc) {
                                diff.same(std::optional<ProgramRunRecord>(mc->run_record),
                                          std::optional<ProgramRunRecord>(sc->run_record), tag + " run_record");
                                diff.same(std::optional<ProgramJournalRecord>(mc->journal_record),
                                          std::optional<ProgramJournalRecord>(sc->journal_record), tag + " journal");
                                diff.same(mc->migration_plan, sc->migration_plan, tag + " migration_plan");
                                diff.same(mc->lease, sc->lease, tag + " lease");
                                diff.check(mc->last_publication_bytes == sc->last_publication_bytes,
                                           tag + " last_publication_bytes");
                            }
                        }
                    }
                }

                // Validator V3Reads methods on the run
                compare_optional_outcome(diff, "V3Reads::run_record(None)",
                                         [&] { return m_reads.run_record(r, Lock::None); },
                                         [&] { return s_reads.run_record(r, Lock::None); });
                compare_optional_outcome(diff, "V3Reads::run_record(Update)",
                                         [&] { return m_reads.run_record(r, Lock::Update); },
                                         [&] { return s_reads.run_record(r, Lock::Update); });
                compare_optional_outcome(diff, "V3Reads::journal_record(None)",
                                         [&] { return m_reads.journal_record(r, Lock::None); },
                                         [&] { return s_reads.journal_record(r, Lock::None); });
                compare_optional_outcome(diff, "V3Reads::latest_command",
                                         [&] { return m_reads.latest_command(r); },
                                         [&] { return s_reads.latest_command(r); });
                compare_vector_outcome(diff, "V3Reads::command_log",
                                       [&] { return m_reads.command_log(r).get(); },
                                       [&] { return s_reads.command_log(r).get(); });
                compare_optional_outcome(diff, "V3Reads::run_lineage_id",
                                         [&] { return m_reads.run_lineage_id(r); },
                                         [&] { return s_reads.run_lineage_id(r); });
                compare_vector_outcome(diff, "V3Reads::context_history",
                                       [&] { return m_reads.context_history(r).get(); },
                                       [&] { return s_reads.context_history(r).get(); });
                {
                    const auto m_hist = m_reads.context_history(r).get();
                    const auto s_hist = s_reads.context_history(r).get();
                    diff.check(m_reads.context_history_is_intact(m_hist) == s_reads.context_history_is_intact(s_hist),
                               "V3Reads::context_history_is_intact");
                }
                compare_vector_outcome(diff, "V3Reads::synthesis_heads",
                                       [&] { return m_reads.synthesis_heads(r).get(); },
                                       [&] { return s_reads.synthesis_heads(r).get(); });
                if (const auto rec = m_reader.run(owner, r)) {
                    compare_vector_outcome(diff, "V3Reads::hook_heads",
                                           [&] { return m_reads.hook_heads(r, *rec).get(); },
                                           [&] { return s_reads.hook_heads(r, *rec).get(); });
                }
                for (const std::string& eid : subjects.effect_ids) {
                    bool              mb = false;
                    bool              sb = false;
                    const std::string mt = capture_outcome_tag([&] { mb = m_reads.effect_id_published(r, eid); });
                    const std::string st = capture_outcome_tag([&] { sb = s_reads.effect_id_published(r, eid); });
                    diff.check(mt == st && (mt != "ok" || mb == sb),
                               "V3Reads::effect_id_published(" + eid + ")");
                }
                compare_optional_outcome(diff, "V3Reads::relation_head(Update)",
                                         [&] { return m_reads.relation_head(r, Lock::Update); },
                                         [&] { return s_reads.relation_head(r, Lock::Update); });
                for (const auto& [lin, heads] : subjects.lineage_heads) {
                    (void)lin;
                    for (const std::string& h : heads) {
                        compare_optional_outcome(diff, "graph_migration_capsule(" + h + ")",
                                                 [&] { return m_reader.graph_migration_capsule(owner, r, h); },
                                                 [&] { return s_reader.graph_migration_capsule(owner, r, h); });
                        compare_optional_outcome(diff, "V3Reads::graph_migration_capsule(" + h + ")",
                                                 [&] { return m_reads.graph_migration_capsule(r, h); },
                                                 [&] { return s_reads.graph_migration_capsule(r, h); });
                    }
                }
            });
        }

        for (const std::string& l : subjects.lineages) {
            diff.set_context("owner '" + owner + "', lineage '" + l + "': ");
            diff.guarded("public and validator reads of lineage", [&] {
                compare_optional_outcome(diff, "lineage", [&] { return m_reader.lineage(owner, l); },
                                         [&] { return s_reader.lineage(owner, l); });
                compare_optional_outcome(diff, "V3Reads::lineage_head",
                                         [&] { return m_reads.lineage_head(l, Lock::Update); },
                                         [&] { return s_reads.lineage_head(l, Lock::Update); });
                std::set<std::string> heads;
                if (const auto it = subjects.lineage_heads.find(l); it != subjects.lineage_heads.end()) {
                    heads = it->second;
                }
                heads.insert("");
                heads.insert("sha256:not-a-head");
                for (const std::string& h : heads) {
                    compare_optional_outcome(diff, "lineage_head(" + h + ")",
                                             [&] { return m_reader.lineage_head(owner, l, h); },
                                             [&] { return s_reader.lineage_head(owner, l, h); });
                }
                for (const std::uint64_t g : generations) {
                    compare_optional_outcome(diff, "generation(" + std::to_string(g) + ")",
                                             [&] { return m_reader.generation(owner, l, g); },
                                             [&] { return s_reader.generation(owner, l, g); });
                    compare_optional_outcome(diff, "generation_initial_publication(" + std::to_string(g) + ")",
                                             [&] { return m_reader.generation_initial_publication(owner, l, g); },
                                             [&] { return s_reader.generation_initial_publication(owner, l, g); });
                    compare_optional_outcome(diff, "V3Reads::generation(" + std::to_string(g) + ")",
                                             [&] { return m_reads.generation(l, g); },
                                             [&] { return s_reads.generation(l, g); });
                }
            });
        }
    }

    for (const std::string& entry : found) {
        ADD_FAILURE() << entry;
    }
}

}  // namespace neograph::program::detail::sqlite_v3::test_reads_helper
