#pragma once

// Canonical little-endian binary wire framing shared by the WASM v3 JS store bridge and fixture builders.
// Avoids JSON and base64 conversion for segment headers, compressed/uncompressed segment bodies, and peers columns.

#include "memory_v3_layout.h"
#include "record_v3_segment.h"
#include "record_v3_stream.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::wasm::v3_wire {

inline constexpr std::uint8_t kWireMagic[4] = {'N', 'G', 'V', '3'};
inline constexpr std::uint8_t kWireVersion  = 1;

enum class WireMessageKind : std::uint8_t {
    HeaderAndProfilesRes = 1,
    LayoutReq            = 2,
    LayoutRes            = 3,
    SegmentsReq          = 4,
    SegmentsRes          = 5,
    CommitBatchReq       = 6,
    CommitBatchRes       = 7,
    DictionaryReq        = 8,
    DictionaryRes        = 9,
};

enum class LayoutOp : std::uint8_t {
    FindOwner            = 1,
    HasOwner             = 2,
    FindRun              = 3,
    RunMeta              = 4,
    FindLineage          = 5,
    LineageMeta          = 6,
    RelationMeta         = 7,
    EffectIdSegment      = 8,
    CapsuleSegment       = 9,
    SynthesisHeadSegment = 10,
    Generation           = 11,
    ChildSegment         = 12,
    HasChildRow          = 13,
    ChildrenOf           = 14,
    SegmentColumns       = 15,
    HasV2Run             = 16,
    HasV2Lineage         = 17,
    HasV2Relation        = 18,
    LineageIdByOrdinal   = 19,
    FindSharedBlob       = 20,
    HasSegmentBlobEdge   = 21,
};

[[nodiscard]] inline std::uint8_t wire_stream_kind(program::detail::record_v3::StreamKind kind) {
    using SK = program::detail::record_v3::StreamKind;
    switch (kind) {
    case SK::Run: return 1;
    case SK::Relation: return 2;
    case SK::Lineage: return 3;
    case SK::CoreThread: break;
    }
    throw std::invalid_argument("unsupported v3 wire stream kind");
}

[[nodiscard]] inline program::detail::record_v3::StreamKind parse_wire_stream_kind(std::uint8_t code) {
    using SK = program::detail::record_v3::StreamKind;
    switch (code) {
    case 1: return SK::Run;
    case 2: return SK::Relation;
    case 3: return SK::Lineage;
    default: throw std::invalid_argument("invalid v3 wire stream kind code");
    }
}

class BinaryWriter {
public:
    explicit BinaryWriter(WireMessageKind kind) {
        buf_.insert(buf_.end(), std::begin(kWireMagic), std::end(kWireMagic));
        write_u8(kWireVersion);
        write_u8(static_cast<std::uint8_t>(kind));
    }

    void write_u8(std::uint8_t v) { buf_.push_back(v); }
    void write_bool(bool v) { write_u8(v ? 1u : 0u); }

    void write_u32(std::uint32_t v) {
        for (int i = 0; i < 4; ++i) buf_.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
    }

    void write_u64(std::uint64_t v) {
        for (int i = 0; i < 8; ++i) buf_.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
    }

    void write_i64(std::int64_t v) { write_u64(static_cast<std::uint64_t>(v)); }

    void write_bytes(std::string_view bytes) {
        if (bytes.size() > 0xFFFFFFFFULL) throw std::invalid_argument("v3 wire bytes field too large");
        write_u32(static_cast<std::uint32_t>(bytes.size()));
        const auto* ptr = reinterpret_cast<const std::uint8_t*>(bytes.data());
        buf_.insert(buf_.end(), ptr, ptr + bytes.size());
    }

    void write_opt_u64(const std::optional<std::uint64_t>& v) {
        write_bool(v.has_value());
        if (v) write_u64(*v);
    }

    void write_opt_i64(const std::optional<std::int64_t>& v) {
        write_bool(v.has_value());
        if (v) write_i64(*v);
    }

    void write_opt_bytes(const std::optional<std::string>& v) {
        write_bool(v.has_value());
        if (v) write_bytes(*v);
    }

    [[nodiscard]] std::vector<std::uint8_t> finish() && { return std::move(buf_); }

private:
    std::vector<std::uint8_t> buf_;
};

class BinaryReader {
public:
    BinaryReader(std::span<const std::uint8_t> data, WireMessageKind expected_kind) : data_(data) {
        if (data_.size() < 6) throw std::invalid_argument("v3 binary frame truncated before header");
        if (std::memcmp(data_.data(), kWireMagic, 4) != 0) throw std::invalid_argument("v3 binary frame bad magic");
        pos_ = 4;
        const auto version = read_u8();
        if (version != kWireVersion) {
            throw std::invalid_argument("unsupported v3 binary wire version: " + std::to_string(version));
        }
        const auto kind = read_u8();
        if (kind != static_cast<std::uint8_t>(expected_kind)) {
            throw std::invalid_argument("unexpected v3 binary frame kind: " + std::to_string(kind));
        }
    }

    [[nodiscard]] std::size_t remaining() const noexcept { return data_.size() - pos_; }

    void require_end() const {
        if (pos_ != data_.size()) throw std::invalid_argument("v3 binary frame has trailing bytes");
    }

    [[nodiscard]] std::uint8_t read_u8() {
        require_bytes(1);
        return data_[pos_++];
    }

    [[nodiscard]] bool read_bool() {
        const std::uint8_t b = read_u8();
        if (b == 0) return false;
        if (b == 1) return true;
        throw std::invalid_argument("v3 binary frame invalid boolean byte");
    }

    [[nodiscard]] std::uint32_t read_u32() {
        require_bytes(4);
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(data_[pos_ + i]) << (8 * i);
        pos_ += 4;
        return v;
    }

    [[nodiscard]] std::uint64_t read_u64() {
        require_bytes(8);
        std::uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(data_[pos_ + i]) << (8 * i);
        pos_ += 8;
        return v;
    }

    [[nodiscard]] std::int64_t read_i64() { return static_cast<std::int64_t>(read_u64()); }

    [[nodiscard]] std::string read_bytes() {
        const std::uint32_t len = read_u32();
        require_bytes(len);
        std::string out(reinterpret_cast<const char*>(data_.data() + pos_), len);
        pos_ += len;
        return out;
    }

    [[nodiscard]] std::optional<std::uint64_t> read_opt_u64() {
        if (!read_bool()) return std::nullopt;
        return read_u64();
    }

    [[nodiscard]] std::optional<std::int64_t> read_opt_i64() {
        if (!read_bool()) return std::nullopt;
        return read_i64();
    }

    [[nodiscard]] std::optional<std::string> read_opt_bytes() {
        if (!read_bool()) return std::nullopt;
        return read_bytes();
    }

    [[nodiscard]] std::uint32_t read_bounded_count(std::size_t min_bytes_per_item = 1) {
        const std::uint32_t count = read_u32();
        if (min_bytes_per_item > 0 && static_cast<std::size_t>(count) > remaining() / min_bytes_per_item) {
            throw std::invalid_argument("v3 binary frame count exceeds remaining bytes");
        }
        return count;
    }

private:
    void require_bytes(std::size_t n) const {
        if (n > remaining()) throw std::invalid_argument("v3 binary frame truncated");
    }

    std::span<const std::uint8_t> data_;
    std::size_t                   pos_ = 0;
};

struct WireProfileRow {
    std::uint64_t                            profile_id = 0;
    program::detail::record_v3::CodecProfile profile;
};

struct WireHeaderAndProfiles {
    std::int64_t                   id               = 1;
    std::int64_t                   format_version   = 3;
    std::int64_t                   write_format     = 3;
    std::int64_t                   metadata_version = 1;
    std::optional<std::uint64_t>   data_version;
    std::vector<WireProfileRow>    profiles;
};

[[nodiscard]] inline std::vector<std::uint8_t> encode_header_and_profiles(const WireHeaderAndProfiles& msg) {
    BinaryWriter w(WireMessageKind::HeaderAndProfilesRes);
    w.write_i64(msg.id);
    w.write_i64(msg.format_version);
    w.write_i64(msg.write_format);
    w.write_i64(msg.metadata_version);
    w.write_opt_u64(msg.data_version);
    if (msg.profiles.size() > 0xFFFFFFFFULL) throw std::invalid_argument("too many codec profiles");
    w.write_u32(static_cast<std::uint32_t>(msg.profiles.size()));
    for (const auto& row : msg.profiles) {
        w.write_u64(row.profile_id);
        w.write_u64(row.profile.container_version);
        w.write_u64(row.profile.field_table_version);
        w.write_u64(row.profile.codec_id);
        w.write_opt_u64(row.profile.dictionary_id);
        w.write_opt_u64(row.profile.window_log);
        w.write_opt_i64(row.profile.level);
        w.write_opt_u64(row.profile.restart_frame_k);
    }
    return std::move(w).finish();
}

[[nodiscard]] inline WireHeaderAndProfiles decode_header_and_profiles(std::span<const std::uint8_t> data) {
    BinaryReader          r(data, WireMessageKind::HeaderAndProfilesRes);
    WireHeaderAndProfiles msg;
    msg.id               = r.read_i64();
    msg.format_version   = r.read_i64();
    msg.write_format     = r.read_i64();
    msg.metadata_version = r.read_i64();
    msg.data_version     = r.read_opt_u64();
    const std::uint32_t count = r.read_bounded_count(36);
    msg.profiles.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        WireProfileRow row;
        row.profile_id                  = r.read_u64();
        row.profile.container_version   = r.read_u64();
        row.profile.field_table_version = r.read_u64();
        row.profile.codec_id            = r.read_u64();
        row.profile.dictionary_id       = r.read_opt_u64();
        row.profile.window_log          = r.read_opt_u64();
        row.profile.level               = r.read_opt_i64();
        row.profile.restart_frame_k     = r.read_opt_u64();
        msg.profiles.push_back(std::move(row));
    }
    r.require_end();
    return msg;
}

struct WireLayoutQuery {
    LayoutOp                               op   = LayoutOp::FindOwner;
    std::uint64_t                          a    = 0;
    std::uint64_t                          b    = 0;
    std::uint64_t                          c    = 0;
    std::uint64_t                          d    = 0;
    program::detail::record_v3::StreamKind kind = program::detail::record_v3::StreamKind::Run;
    std::string                            s1;
    std::string                            s2;

    bool operator==(const WireLayoutQuery&) const = default;
    auto operator<=>(const WireLayoutQuery&) const = default;
};

struct WireRunMeta {
    std::optional<std::uint64_t>               owner_ordinal;
    std::optional<std::uint64_t>               lineage_ordinal;
    std::optional<program::detail::memory_v3::RunRef> ref;
    std::optional<std::uint64_t>               first_sequence;
};

struct WireLineageMeta {
    std::optional<std::uint64_t>                   owner_ordinal;
    std::optional<program::detail::memory_v3::LineageRef> ref;
    std::optional<std::uint64_t>                   first_sequence;
};

struct WireRelationMeta {
    std::optional<program::detail::memory_v3::RelationRef> ref;
    std::optional<std::uint64_t>                    first_sequence;
};

struct WireLayoutAnswer {
    LayoutOp                                                       op = LayoutOp::FindOwner;
    std::optional<std::uint64_t>                                   opt_u64;
    bool                                                           flag = false;
    WireRunMeta                                                    run_meta;
    WireLineageMeta                                                lineage_meta;
    WireRelationMeta                                               relation_meta;
    std::optional<program::detail::memory_v3::GenerationLocator>   generation;
    std::vector<std::pair<std::uint64_t, std::uint64_t>>           children;
    std::optional<program::detail::memory_v3::StoredSegmentColumns> segment_columns;
    std::optional<std::string>                                     opt_str;
    std::optional<program::detail::memory_v3::SharedBlobRow>       shared_blob;
};

[[nodiscard]] inline std::vector<std::uint8_t> encode_layout_request(std::span<const WireLayoutQuery> queries) {
    BinaryWriter w(WireMessageKind::LayoutReq);
    if (queries.size() > 0xFFFFFFFFULL) throw std::invalid_argument("too many layout queries");
    w.write_u32(static_cast<std::uint32_t>(queries.size()));
    for (const auto& q : queries) {
        w.write_u8(static_cast<std::uint8_t>(q.op));
        switch (q.op) {
        case LayoutOp::FindOwner:
            w.write_bytes(q.s1);
            break;
        case LayoutOp::HasOwner:
        case LayoutOp::RunMeta:
        case LayoutOp::LineageMeta:
        case LayoutOp::RelationMeta:
        case LayoutOp::LineageIdByOrdinal:
            w.write_u64(q.a);
            break;
        case LayoutOp::FindRun:
        case LayoutOp::FindLineage:
            w.write_u64(q.a);
            w.write_bytes(q.s1);
            break;
        case LayoutOp::EffectIdSegment:
        case LayoutOp::CapsuleSegment:
        case LayoutOp::SynthesisHeadSegment:
            w.write_u64(q.a);
            w.write_u64(q.b);
            w.write_bytes(q.s1);
            break;
        case LayoutOp::Generation:
        case LayoutOp::ChildSegment:
            w.write_u64(q.a);
            w.write_u64(q.b);
            w.write_u64(q.c);
            break;
        case LayoutOp::HasChildRow:
            w.write_u64(q.a);
            w.write_u64(q.b);
            w.write_u64(q.c);
            w.write_u64(q.d);
            break;
        case LayoutOp::ChildrenOf:
            w.write_u64(q.a);
            w.write_u64(q.b);
            break;
        case LayoutOp::SegmentColumns:
            w.write_u8(wire_stream_kind(q.kind));
            w.write_u64(q.a);
            w.write_u64(q.b);
            break;
        case LayoutOp::HasV2Run:
        case LayoutOp::HasV2Lineage:
        case LayoutOp::HasV2Relation:
            w.write_bytes(q.s1);
            w.write_bytes(q.s2);
            break;
        case LayoutOp::FindSharedBlob:
            w.write_u64(q.a);
            w.write_bytes(q.s1);
            break;
        case LayoutOp::HasSegmentBlobEdge:
            w.write_u64(q.a);
            w.write_u8(wire_stream_kind(q.kind));
            w.write_u64(q.b);
            w.write_u64(q.c);
            w.write_bytes(q.s1);
            break;
        }
    }
    return std::move(w).finish();
}

[[nodiscard]] inline std::vector<WireLayoutAnswer> decode_layout_response(
    std::span<const std::uint8_t> data, std::span<const WireLayoutQuery> expected_queries) {
    BinaryReader                 r(data, WireMessageKind::LayoutRes);
    const std::uint32_t          count = r.read_bounded_count(2);
    if (count != expected_queries.size()) {
        throw std::invalid_argument("v3 layout response count mismatch");
    }
    std::vector<WireLayoutAnswer> out;
    out.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto raw_op = r.read_u8();
        if (raw_op != static_cast<std::uint8_t>(expected_queries[i].op)) {
            throw std::invalid_argument("v3 layout response opcode mismatch at index " + std::to_string(i));
        }
        WireLayoutAnswer ans;
        ans.op = expected_queries[i].op;
        switch (ans.op) {
        case LayoutOp::FindOwner:
        case LayoutOp::FindRun:
        case LayoutOp::FindLineage:
        case LayoutOp::EffectIdSegment:
        case LayoutOp::CapsuleSegment:
        case LayoutOp::SynthesisHeadSegment:
        case LayoutOp::ChildSegment:
            ans.opt_u64 = r.read_opt_u64();
            break;
        case LayoutOp::HasOwner:
        case LayoutOp::HasChildRow:
        case LayoutOp::HasV2Run:
        case LayoutOp::HasV2Lineage:
        case LayoutOp::HasV2Relation:
            ans.flag = r.read_bool();
            break;
        case LayoutOp::RunMeta: {
            ans.run_meta.owner_ordinal   = r.read_opt_u64();
            ans.run_meta.lineage_ordinal = r.read_opt_u64();
            if (r.read_bool()) {
                program::detail::memory_v3::RunRef ref;
                ref.sequence                = r.read_u64();
                ref.fence                   = r.read_u64();
                ref.head_id                 = r.read_bytes();
                ref.lease_id                = r.read_opt_bytes();
                ref.lease_segment_sequence  = r.read_opt_u64();
                ref.latest_command_sequence = r.read_opt_u64();
                ref.from_v2                 = r.read_bool();
                ans.run_meta.ref            = std::move(ref);
            }
            ans.run_meta.first_sequence = r.read_opt_u64();
            break;
        }
        case LayoutOp::LineageMeta: {
            ans.lineage_meta.owner_ordinal = r.read_opt_u64();
            if (r.read_bool()) {
                program::detail::memory_v3::LineageRef ref;
                ref.sequence         = r.read_u64();
                ref.head_id          = r.read_bytes();
                ref.from_v2          = r.read_bool();
                ans.lineage_meta.ref = std::move(ref);
            }
            ans.lineage_meta.first_sequence = r.read_opt_u64();
            break;
        }
        case LayoutOp::RelationMeta: {
            if (r.read_bool()) {
                program::detail::memory_v3::RelationRef ref;
                ref.sequence          = r.read_u64();
                ref.head_id           = r.read_bytes();
                ref.from_v2           = r.read_bool();
                ans.relation_meta.ref = std::move(ref);
            }
            ans.relation_meta.first_sequence = r.read_opt_u64();
            break;
        }
        case LayoutOp::Generation:
            if (r.read_bool()) {
                program::detail::memory_v3::GenerationLocator loc;
                loc.lineage_segment_sequence = r.read_u64();
                loc.run_ordinal              = r.read_u64();
                loc.run_segment_sequence     = r.read_u64();
                ans.generation               = loc;
            }
            break;
        case LayoutOp::ChildrenOf: {
            const std::uint32_t child_count = r.read_bounded_count(16);
            ans.children.reserve(child_count);
            for (std::uint32_t j = 0; j < child_count; ++j) {
                const auto child_ord = r.read_u64();
                const auto rel_seq   = r.read_u64();
                ans.children.emplace_back(child_ord, rel_seq);
            }
            break;
        }
        case LayoutOp::SegmentColumns:
            if (r.read_bool()) {
                program::detail::memory_v3::StoredSegmentColumns cols;
                cols.child_run_ordinal  = r.read_opt_u64();
                cols.generation_ordinal = r.read_opt_u64();
                ans.segment_columns     = cols;
            }
            break;
        case LayoutOp::LineageIdByOrdinal:
            ans.opt_str = r.read_opt_bytes();
            break;
        case LayoutOp::FindSharedBlob:
            if (r.read_bool()) {
                program::detail::memory_v3::SharedBlobRow row;
                row.owner_ordinal = expected_queries[i].a;
                row.digest        = expected_queries[i].s1;
                row.codec         = r.read_u64();
                row.raw_bytes_len = r.read_u64();
                row.max_rel_depth = r.read_u64();
                auto body         = r.read_bytes();
                if (row.digest.size() != 32 || row.raw_bytes_len == 0 || body.size() != row.raw_bytes_len) {
                    throw std::invalid_argument("v3 shared_blob response violates length invariant");
                }
                row.body        = std::make_shared<const std::string>(std::move(body));
                ans.shared_blob = std::move(row);
            }
            break;
        case LayoutOp::HasSegmentBlobEdge:
            ans.flag = r.read_bool();
            break;
        }
        out.push_back(std::move(ans));
    }
    r.require_end();
    return out;
}

struct WireFetchedSegment {
    bool                                               present = false;
    program::detail::record_v3::StoredSegment          stored;
    std::optional<std::uint64_t>                       child_run_ordinal;
    std::optional<std::uint64_t>                       generation_ordinal;
};

[[nodiscard]] inline std::vector<std::uint8_t> encode_segments_request(
    std::span<const program::detail::record_v3::SegmentKey> keys) {
    BinaryWriter w(WireMessageKind::SegmentsReq);
    if (keys.size() > 0xFFFFFFFFULL) throw std::invalid_argument("too many segment keys");
    w.write_u32(static_cast<std::uint32_t>(keys.size()));
    for (const auto& k : keys) {
        w.write_u8(wire_stream_kind(k.kind));
        w.write_u64(k.subject);
        w.write_u64(k.sequence);
    }
    return std::move(w).finish();
}

[[nodiscard]] inline std::vector<WireFetchedSegment> decode_segments_response(
    std::span<const std::uint8_t> data, std::size_t expected_count) {
    BinaryReader                  r(data, WireMessageKind::SegmentsRes);
    const std::uint32_t           count = r.read_bounded_count(1);
    if (count != expected_count) throw std::invalid_argument("v3 segments response count mismatch");
    std::vector<WireFetchedSegment> out;
    out.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        WireFetchedSegment item;
        item.present = r.read_bool();
        if (item.present) {
            item.stored.key.kind        = parse_wire_stream_kind(r.read_u8());
            item.stored.key.subject     = r.read_u64();
            item.stored.key.sequence    = r.read_u64();
            item.stored.segment.header  = r.read_bytes();
            item.stored.segment.body    = r.read_bytes();
            item.stored.peers           = r.read_opt_bytes();
            item.child_run_ordinal      = r.read_opt_u64();
            item.generation_ordinal     = r.read_opt_u64();
        }
        out.push_back(std::move(item));
    }
    r.require_end();
    return out;
}

[[nodiscard]] inline std::vector<WireLayoutQuery> decode_layout_request(std::span<const std::uint8_t> data) {
    BinaryReader        r(data, WireMessageKind::LayoutReq);
    const std::uint32_t count = r.read_bounded_count(5);
    std::vector<WireLayoutQuery> out;
    out.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto      raw_op = r.read_u8();
        WireLayoutQuery q;
        q.op = static_cast<LayoutOp>(raw_op);
        switch (q.op) {
        case LayoutOp::FindOwner:
            q.s1 = r.read_bytes();
            break;
        case LayoutOp::HasOwner:
        case LayoutOp::RunMeta:
        case LayoutOp::LineageMeta:
        case LayoutOp::RelationMeta:
        case LayoutOp::LineageIdByOrdinal:
            q.a = r.read_u64();
            break;
        case LayoutOp::FindRun:
        case LayoutOp::FindLineage:
            q.a  = r.read_u64();
            q.s1 = r.read_bytes();
            break;
        case LayoutOp::EffectIdSegment:
        case LayoutOp::CapsuleSegment:
        case LayoutOp::SynthesisHeadSegment:
            q.a  = r.read_u64();
            q.b  = r.read_u64();
            q.s1 = r.read_bytes();
            break;
        case LayoutOp::Generation:
        case LayoutOp::ChildSegment:
            q.a = r.read_u64();
            q.b = r.read_u64();
            q.c = r.read_u64();
            break;
        case LayoutOp::HasChildRow:
            q.a = r.read_u64();
            q.b = r.read_u64();
            q.c = r.read_u64();
            q.d = r.read_u64();
            break;
        case LayoutOp::ChildrenOf:
            q.a = r.read_u64();
            q.b = r.read_u64();
            break;
        case LayoutOp::SegmentColumns:
            q.kind = parse_wire_stream_kind(r.read_u8());
            q.a    = r.read_u64();
            q.b    = r.read_u64();
            break;
        case LayoutOp::HasV2Run:
        case LayoutOp::HasV2Lineage:
        case LayoutOp::HasV2Relation:
            q.s1 = r.read_bytes();
            q.s2 = r.read_bytes();
            break;
        case LayoutOp::FindSharedBlob:
            q.a  = r.read_u64();
            q.s1 = r.read_bytes();
            break;
        case LayoutOp::HasSegmentBlobEdge:
            q.a    = r.read_u64();
            q.kind = parse_wire_stream_kind(r.read_u8());
            q.b    = r.read_u64();
            q.c    = r.read_u64();
            q.s1   = r.read_bytes();
            break;
        default:
            throw std::invalid_argument("unknown v3 layout request opcode: " + std::to_string(raw_op));
        }
        out.push_back(std::move(q));
    }
    r.require_end();
    return out;
}

[[nodiscard]] inline std::vector<std::uint8_t> encode_layout_response(std::span<const WireLayoutAnswer> answers) {
    BinaryWriter w(WireMessageKind::LayoutRes);
    if (answers.size() > 0xFFFFFFFFULL) throw std::invalid_argument("too many layout answers");
    w.write_u32(static_cast<std::uint32_t>(answers.size()));
    for (const auto& ans : answers) {
        w.write_u8(static_cast<std::uint8_t>(ans.op));
        switch (ans.op) {
        case LayoutOp::FindOwner:
        case LayoutOp::FindRun:
        case LayoutOp::FindLineage:
        case LayoutOp::EffectIdSegment:
        case LayoutOp::CapsuleSegment:
        case LayoutOp::SynthesisHeadSegment:
        case LayoutOp::ChildSegment:
            w.write_opt_u64(ans.opt_u64);
            break;
        case LayoutOp::HasOwner:
        case LayoutOp::HasChildRow:
        case LayoutOp::HasV2Run:
        case LayoutOp::HasV2Lineage:
        case LayoutOp::HasV2Relation:
            w.write_bool(ans.flag);
            break;
        case LayoutOp::RunMeta:
            w.write_opt_u64(ans.run_meta.owner_ordinal);
            w.write_opt_u64(ans.run_meta.lineage_ordinal);
            w.write_bool(ans.run_meta.ref.has_value());
            if (ans.run_meta.ref) {
                w.write_u64(ans.run_meta.ref->sequence);
                w.write_u64(ans.run_meta.ref->fence);
                w.write_bytes(ans.run_meta.ref->head_id);
                w.write_opt_bytes(ans.run_meta.ref->lease_id);
                w.write_opt_u64(ans.run_meta.ref->lease_segment_sequence);
                w.write_opt_u64(ans.run_meta.ref->latest_command_sequence);
                w.write_bool(ans.run_meta.ref->from_v2);
            }
            w.write_opt_u64(ans.run_meta.first_sequence);
            break;
        case LayoutOp::LineageMeta:
            w.write_opt_u64(ans.lineage_meta.owner_ordinal);
            w.write_bool(ans.lineage_meta.ref.has_value());
            if (ans.lineage_meta.ref) {
                w.write_u64(ans.lineage_meta.ref->sequence);
                w.write_bytes(ans.lineage_meta.ref->head_id);
                w.write_bool(ans.lineage_meta.ref->from_v2);
            }
            w.write_opt_u64(ans.lineage_meta.first_sequence);
            break;
        case LayoutOp::RelationMeta:
            w.write_bool(ans.relation_meta.ref.has_value());
            if (ans.relation_meta.ref) {
                w.write_u64(ans.relation_meta.ref->sequence);
                w.write_bytes(ans.relation_meta.ref->head_id);
                w.write_bool(ans.relation_meta.ref->from_v2);
            }
            w.write_opt_u64(ans.relation_meta.first_sequence);
            break;
        case LayoutOp::Generation:
            w.write_bool(ans.generation.has_value());
            if (ans.generation) {
                w.write_u64(ans.generation->lineage_segment_sequence);
                w.write_u64(ans.generation->run_ordinal);
                w.write_u64(ans.generation->run_segment_sequence);
            }
            break;
        case LayoutOp::ChildrenOf:
            if (ans.children.size() > 0xFFFFFFFFULL) throw std::invalid_argument("too many children");
            w.write_u32(static_cast<std::uint32_t>(ans.children.size()));
            for (const auto& [child_ord, rel_seq] : ans.children) {
                w.write_u64(child_ord);
                w.write_u64(rel_seq);
            }
            break;
        case LayoutOp::SegmentColumns:
            w.write_bool(ans.segment_columns.has_value());
            if (ans.segment_columns) {
                w.write_opt_u64(ans.segment_columns->child_run_ordinal);
                w.write_opt_u64(ans.segment_columns->generation_ordinal);
            }
            break;
        case LayoutOp::LineageIdByOrdinal:
            w.write_opt_bytes(ans.opt_str);
            break;
        case LayoutOp::FindSharedBlob:
            w.write_bool(ans.shared_blob.has_value());
            if (ans.shared_blob) {
                w.write_u64(ans.shared_blob->codec);
                w.write_u64(ans.shared_blob->raw_bytes_len);
                w.write_u64(ans.shared_blob->max_rel_depth);
                w.write_bytes(ans.shared_blob->body ? std::string_view(*ans.shared_blob->body)
                                                    : std::string_view{});
            }
            break;
        case LayoutOp::HasSegmentBlobEdge:
            w.write_bool(ans.flag);
            break;
        }
    }
    return std::move(w).finish();
}

[[nodiscard]] inline std::vector<program::detail::record_v3::SegmentKey> decode_segments_request(
    std::span<const std::uint8_t> data) {
    BinaryReader        r(data, WireMessageKind::SegmentsReq);
    const std::uint32_t count = r.read_bounded_count(17);
    std::vector<program::detail::record_v3::SegmentKey> keys;
    keys.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        program::detail::record_v3::SegmentKey k;
        k.kind     = parse_wire_stream_kind(r.read_u8());
        k.subject  = r.read_u64();
        k.sequence = r.read_u64();
        keys.push_back(k);
    }
    r.require_end();
    return keys;
}

[[nodiscard]] inline std::vector<std::uint8_t> encode_segments_response(
    std::span<const WireFetchedSegment> items) {
    BinaryWriter w(WireMessageKind::SegmentsRes);
    if (items.size() > 0xFFFFFFFFULL) throw std::invalid_argument("too many segment items");
    w.write_u32(static_cast<std::uint32_t>(items.size()));
    for (const auto& item : items) {
        w.write_bool(item.present);
        if (item.present) {
            w.write_u8(wire_stream_kind(item.stored.key.kind));
            w.write_u64(item.stored.key.subject);
            w.write_u64(item.stored.key.sequence);
            w.write_bytes(item.stored.segment.header);
            w.write_bytes(item.stored.segment.body);
            w.write_opt_bytes(item.stored.peers);
            w.write_opt_u64(item.child_run_ordinal);
            w.write_opt_u64(item.generation_ordinal);
        }
    }
    return std::move(w).finish();
}

struct WireCommitBatchReq {
    std::string              metadata_json;
    std::vector<std::string> blobs;
};

[[nodiscard]] inline std::vector<std::uint8_t> encode_commit_batch_request(
    std::string_view metadata_json, std::span<const std::string_view> blobs) {
    BinaryWriter w(WireMessageKind::CommitBatchReq);
    w.write_bytes(metadata_json);
    if (blobs.size() > 0xFFFFFFFFULL) throw std::invalid_argument("too many commit batch blobs");
    w.write_u32(static_cast<std::uint32_t>(blobs.size()));
    for (const auto blob : blobs) w.write_bytes(blob);
    return std::move(w).finish();
}

[[nodiscard]] inline WireCommitBatchReq decode_commit_batch_request(std::span<const std::uint8_t> data) {
    BinaryReader       r(data, WireMessageKind::CommitBatchReq);
    WireCommitBatchReq req;
    req.metadata_json         = r.read_bytes();
    const std::uint32_t count = r.read_bounded_count(4);
    req.blobs.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) req.blobs.push_back(r.read_bytes());
    r.require_end();
    return req;
}

[[nodiscard]] inline std::vector<std::uint8_t> encode_commit_batch_response(std::string_view results_json) {
    BinaryWriter w(WireMessageKind::CommitBatchRes);
    w.write_bytes(results_json);
    return std::move(w).finish();
}

[[nodiscard]] inline std::string decode_commit_batch_response(std::span<const std::uint8_t> data) {
    BinaryReader r(data, WireMessageKind::CommitBatchRes);
    auto         json_text = r.read_bytes();
    r.require_end();
    return json_text;
}

[[nodiscard]] inline std::vector<std::uint8_t> encode_dictionary_request(std::uint32_t dictionary_id) {
    BinaryWriter w(WireMessageKind::DictionaryReq);
    w.write_u32(dictionary_id);
    return std::move(w).finish();
}

[[nodiscard]] inline std::uint32_t decode_dictionary_request(std::span<const std::uint8_t> data) {
    BinaryReader r(data, WireMessageKind::DictionaryReq);
    const auto   dict_id = r.read_u32();
    r.require_end();
    return dict_id;
}

[[nodiscard]] inline std::vector<std::uint8_t> encode_dictionary_response(
    bool found, std::string_view dictionary_bytes = {}) {
    BinaryWriter w(WireMessageKind::DictionaryRes);
    w.write_bool(found);
    if (found) w.write_bytes(dictionary_bytes);
    return std::move(w).finish();
}

[[nodiscard]] inline std::optional<std::string> decode_dictionary_response(std::span<const std::uint8_t> data) {
    BinaryReader r(data, WireMessageKind::DictionaryRes);
    if (!r.read_bool()) {
        r.require_end();
        return std::nullopt;
    }
    auto bytes = r.read_bytes();
    r.require_end();
    return bytes;
}

}  // namespace neograph::wasm::v3_wire
