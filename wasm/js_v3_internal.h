#pragma once

// Shared internal state, layout snapshot, profile/dictionary management, and async demand loop
// for WASM Format v3 read and write adapters (wasm/js_v3_reads.cpp and wasm/js_v3_writes.cpp).

#include "command_publication_head.h"
#include "js_stores.h"
#include "js_v3_reads.h"
#include "js_v3_wire.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
#include "record_v3_codec.h"
#include "record_v3_dictionary.h"
#endif
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_stream.h"
#include "transition_history_fold.h"

#include <algorithm>
#include <asio/awaitable.hpp>
#include <cstdint>
#include <functional>
#include <iterator>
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
#include <type_traits>
#include <utility>
#include <vector>

namespace neograph::wasm::detail {

namespace memory_v3 = program::detail::memory_v3;
namespace record_v3 = program::detail::record_v3;
namespace transition = program::detail::transition;

inline constexpr std::int64_t  kStoreHeaderRowId      = 1;
inline constexpr std::int64_t  kStoreFormatVersion    = 3;
inline constexpr std::int64_t  kStoreMetadataVersion  = 1;
inline constexpr std::size_t   kMaxDemandRounds       = std::size_t{1} << 20;
// Provisional symbolic ordinals stay well within IEEE-754 exact integer precision (2^53 - 1).
inline constexpr std::uint64_t kSymbolicOrdinalBase   = std::uint64_t{1} << 47;

[[nodiscard]] inline bool is_symbolic_ordinal(std::uint64_t ordinal) noexcept {
    return ordinal >= kSymbolicOrdinalBase;
}

// Control-flow tag raised when a synchronous v3 pass hits uncached layout, segment, or v2 data.
// Intentionally does NOT inherit from std::exception so internal catch blocks cannot mask or swallow it,
// and only uncaught paths in StreamReplay rethrow it cleanly out to the async demand loop.
struct NeedAsyncFetch {};

enum class StreamLayout : std::uint8_t { Absent, V2, V3, V3Seeded };

[[nodiscard]] inline StreamLayout choose_layout(bool has_v2, bool has_v3_ref, bool from_v2, std::string_view kind,
                                                std::string_view id) {
    if (has_v2 && has_v3_ref && !from_v2) {
        throw std::invalid_argument("WASM v3 store dual layout: both legacy v2 and unseeded v3 exist for " +
                                    std::string(kind) + " '" + std::string(id) + "'");
    }
    if (!has_v2 && has_v3_ref && from_v2) {
        throw std::invalid_argument("WASM v3 store dual layout: v2-seeded v3 ref is missing its legacy v2 head for " +
                                    std::string(kind) + " '" + std::string(id) + "'");
    }
    if (has_v3_ref) return from_v2 ? StreamLayout::V3Seeded : StreamLayout::V3;
    if (has_v2) return StreamLayout::V2;
    return StreamLayout::Absent;
}

struct LoadedProfiles {
    std::optional<std::uint64_t> data_version;
    record_v3::ContainerRules    rules;
    record_v3::CodecProfile      write_profile;
    record_v3::CodecProfileTable profiles;
};

struct WriteCodecSetup {
    std::uint64_t                         write_profile_id = 0;
    record_v3::CodecProfile               write_profile;
    record_v3::CodecProfileTable          profiles;
    std::optional<v3_wire::WireProfileRow> new_profile;
};

[[nodiscard]] inline record_v3::CodecProfile build_write_profile(const JsStoreAdaptOptions& options,
                                                                 const record_v3::CodecProfile& default_profile) {
    if (!options.v3_write_profile.has_value()) {
        return default_profile;
    }
    record_v3::CodecProfile p;
    p.container_version   = default_profile.container_version;
    p.field_table_version = default_profile.field_table_version;
    p.codec_id            = options.v3_write_profile->codec_id;
    p.dictionary_id       = options.v3_write_profile->dictionary_id;
    p.window_log          = options.v3_write_profile->window_log;
    p.level               = options.v3_write_profile->level;
    p.restart_frame_k     = options.v3_write_profile->restart_frame_k;
    return p;
}

class JsV3LayoutSnapshot;

class JsV3SegmentSource final : public record_v3::SegmentSource {
public:
    explicit JsV3SegmentSource(const JsV3LayoutSnapshot& snapshot) noexcept : snapshot_(snapshot) {}

    std::vector<std::optional<record_v3::StoredSegment>> fetch(
        std::span<const record_v3::SegmentKey> keys) override;
    [[nodiscard]] std::uint64_t stream_first_sequence(record_v3::StreamKind kind,
                                                      std::uint64_t         subject) const override;

private:
    const JsV3LayoutSnapshot& snapshot_;
};

class JsV3LayoutSnapshot final : public memory_v3::V3LayoutSource {
public:
    explicit JsV3LayoutSnapshot(std::optional<std::uint64_t> data_version = std::nullopt) noexcept
        : data_version_(data_version) {}

    [[nodiscard]] std::uint64_t                serial() const noexcept override { return 0; }
    [[nodiscard]] bool                         has_external_writers() const noexcept override { return true; }
    [[nodiscard]] bool                         has_data_version() const noexcept override {
        return data_version_.has_value();
    }
    [[nodiscard]] std::optional<std::uint64_t> data_version() const override { return data_version_; }
    void set_data_version(std::optional<std::uint64_t> data_version) noexcept { data_version_ = data_version; }

    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const override {
        if (const auto it = find_owner_cache_.find(owner_scope); it != find_owner_cache_.end()) return it->second;
        demand_find_owner(owner_scope);
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner, std::string_view run_id) const override {
        if (is_symbolic_ordinal(owner)) return std::nullopt;
        const auto key = std::make_pair(owner, std::string(run_id));
        if (const auto it = find_run_cache_.find(key); it != find_run_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::FindRun;
        q.a  = owner;
        q.s1 = std::string(run_id);
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t    owner,
                                                            std::string_view lineage_id) const override {
        if (is_symbolic_ordinal(owner)) return std::nullopt;
        const auto key = std::make_pair(owner, std::string(lineage_id));
        if (const auto it = find_lineage_cache_.find(key); it != find_lineage_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::FindLineage;
        q.a  = owner;
        q.s1 = std::string(lineage_id);
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const override {
        if (is_symbolic_ordinal(run_ordinal)) return std::nullopt;
        return require_run_meta(run_ordinal).owner_ordinal;
    }

    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const override {
        if (is_symbolic_ordinal(lineage_ordinal)) return std::nullopt;
        return require_lineage_meta(lineage_ordinal).owner_ordinal;
    }

    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const override {
        if (is_symbolic_ordinal(run_ordinal)) return std::nullopt;
        return require_run_meta(run_ordinal).lineage_ordinal;
    }

    [[nodiscard]] bool has_owner(std::uint64_t owner_ordinal) const override {
        if (is_symbolic_ordinal(owner_ordinal)) return false;
        if (const auto it = has_owner_cache_.find(owner_ordinal); it != has_owner_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::HasOwner;
        q.a  = owner_ordinal;
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] std::uint64_t next_ordinal(memory_v3::OrdinalSpace) const override { return 0; }

    [[nodiscard]] std::optional<memory_v3::RunRef> run_ref(std::uint64_t run_ordinal) const override {
        if (is_symbolic_ordinal(run_ordinal)) return std::nullopt;
        return require_run_meta(run_ordinal).ref;
    }

    [[nodiscard]] std::optional<memory_v3::RelationRef> relation_ref(
        memory_v3::RelationSubject subject) const override {
        if (is_symbolic_ordinal(subject.ordinal)) return std::nullopt;
        return require_relation_meta(subject.ordinal).ref;
    }

    [[nodiscard]] std::optional<memory_v3::LineageRef> lineage_ref(std::uint64_t lineage_ordinal) const override {
        if (is_symbolic_ordinal(lineage_ordinal)) return std::nullopt;
        return require_lineage_meta(lineage_ordinal).ref;
    }

    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t    owner,
                                                                 std::uint64_t    run,
                                                                 std::string_view effect_id_digest) const override {
        if (is_symbolic_ordinal(owner) || is_symbolic_ordinal(run)) return std::nullopt;
        const Tuple3Key key(owner, run, std::string(effect_id_digest));
        if (const auto it = effect_id_cache_.find(key); it != effect_id_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::EffectIdSegment;
        q.a  = owner;
        q.b  = run;
        q.s1 = std::string(effect_id_digest);
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(
        std::uint64_t owner, std::uint64_t source_run, std::string_view lineage_head_digest) const override {
        if (is_symbolic_ordinal(owner) || is_symbolic_ordinal(source_run)) return std::nullopt;
        const Tuple3Key key(owner, source_run, std::string(lineage_head_digest));
        if (const auto it = capsule_cache_.find(key); it != capsule_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::CapsuleSegment;
        q.a  = owner;
        q.b  = source_run;
        q.s1 = std::string(lineage_head_digest);
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(std::uint64_t    owner,
                                                                      std::uint64_t    run,
                                                                      std::string_view head_id_digest) const override {
        if (is_symbolic_ordinal(owner) || is_symbolic_ordinal(run)) return std::nullopt;
        const Tuple3Key key(owner, run, std::string(head_id_digest));
        if (const auto it = synthesis_head_cache_.find(key); it != synthesis_head_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::SynthesisHeadSegment;
        q.a  = owner;
        q.b  = run;
        q.s1 = std::string(head_id_digest);
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] std::optional<memory_v3::GenerationLocator> generation(
        std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal) const override {
        if (is_symbolic_ordinal(owner) || is_symbolic_ordinal(lineage)) return std::nullopt;
        const Tuple3U64 key(owner, lineage, generation_ordinal);
        if (const auto it = generation_cache_.find(key); it != generation_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::Generation;
        q.a  = owner;
        q.b  = lineage;
        q.c  = generation_ordinal;
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t                owner,
                                                             memory_v3::RelationSubject parent,
                                                             std::uint64_t child_run) const override {
        if (is_symbolic_ordinal(owner) || is_symbolic_ordinal(parent.ordinal) || is_symbolic_ordinal(child_run)) {
            return std::nullopt;
        }
        const Tuple3U64 key(owner, parent.ordinal, child_run);
        if (const auto it = child_segment_cache_.find(key); it != child_segment_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::ChildSegment;
        q.a  = owner;
        q.b  = parent.ordinal;
        q.c  = child_run;
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] bool has_child_row(std::uint64_t owner, memory_v3::RelationSubject parent, std::uint64_t child_run,
                                     std::uint64_t relation_segment_sequence) const override {
        if (is_symbolic_ordinal(owner) || is_symbolic_ordinal(parent.ordinal) || is_symbolic_ordinal(child_run)) {
            return false;
        }
        const Tuple4U64 key(owner, parent.ordinal, child_run, relation_segment_sequence);
        if (const auto it = has_child_row_cache_.find(key); it != has_child_row_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::HasChildRow;
        q.a  = owner;
        q.b  = parent.ordinal;
        q.c  = child_run;
        q.d  = relation_segment_sequence;
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
        std::uint64_t owner, memory_v3::RelationSubject parent) const override {
        if (is_symbolic_ordinal(owner) || is_symbolic_ordinal(parent.ordinal)) return {};
        const auto key = std::make_pair(owner, parent.ordinal);
        if (const auto it = children_of_cache_.find(key); it != children_of_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::ChildrenOf;
        q.a  = owner;
        q.b  = parent.ordinal;
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] std::optional<memory_v3::StoredSegmentColumns> segment_columns(
        const record_v3::SegmentKey& key) const override {
        if (is_symbolic_ordinal(key.subject)) return std::nullopt;
        if (const auto it = segment_columns_cache_.find(key); it != segment_columns_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op   = v3_wire::LayoutOp::SegmentColumns;
        q.kind = key.kind;
        q.a    = key.subject;
        q.b    = key.sequence;
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] std::optional<std::uint64_t> first_sequence(record_v3::StreamKind kind,
                                                              std::uint64_t         subject) const override {
        if (is_symbolic_ordinal(subject)) return std::nullopt;
        switch (kind) {
        case record_v3::StreamKind::Run:
            return require_run_meta(subject).first_sequence;
        case record_v3::StreamKind::Lineage:
            return require_lineage_meta(subject).first_sequence;
        case record_v3::StreamKind::Relation:
            return require_relation_meta(subject).first_sequence;
        case record_v3::StreamKind::CoreThread:
            return std::nullopt;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<std::uint64_t> head_sequence(record_v3::StreamKind kind,
                                                             std::uint64_t         subject) const override {
        if (is_symbolic_ordinal(subject)) return std::nullopt;
        switch (kind) {
        case record_v3::StreamKind::Run: {
            const auto r = run_ref(subject);
            return r ? std::optional<std::uint64_t>(r->sequence) : std::nullopt;
        }
        case record_v3::StreamKind::Lineage: {
            const auto r = lineage_ref(subject);
            return r ? std::optional<std::uint64_t>(r->sequence) : std::nullopt;
        }
        case record_v3::StreamKind::Relation: {
            const auto r = relation_ref(memory_v3::RelationSubject{subject});
            return r ? std::optional<std::uint64_t>(r->sequence) : std::nullopt;
        }
        case record_v3::StreamKind::CoreThread:
            return std::nullopt;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<record_v3::StreamHead> head(record_v3::StreamKind kind,
                                                            std::uint64_t         subject) const override {
        const auto seq = head_sequence(kind, subject);
        if (!seq) return std::nullopt;
        const record_v3::SegmentKey key{kind, subject, *seq};
        const auto it = segments_cache_.find(key);
        if (it == segments_cache_.end()) {
            demand_segment(key);
            throw NeedAsyncFetch{};
        }
        if (!it->second.present) return std::nullopt;
        return record_v3::StreamHead{*seq, record_v3::decode_segment_header(it->second.stored.segment.header)};
    }

    [[nodiscard]] std::optional<memory_v3::SharedBlobRow> find_shared_blob(std::uint64_t    owner_ordinal,
                                                                         std::string_view digest) const override {
        if (owner_ordinal == 0 || is_symbolic_ordinal(owner_ordinal) || digest.size() != 32) return std::nullopt;
        const auto key = std::make_pair(owner_ordinal, std::string(digest));
        if (const auto it = shared_blob_cache_.find(key); it != shared_blob_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::FindSharedBlob;
        q.a  = owner_ordinal;
        q.s1 = std::string(digest);
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] bool has_segment_blob_edge(std::uint64_t         owner_ordinal,
                                             record_v3::StreamKind src_stream_kind,
                                             std::uint64_t         src_subject_ordinal,
                                             std::uint64_t         src_sequence,
                                             std::string_view      blob_digest) const override {
        if (owner_ordinal == 0 || is_symbolic_ordinal(owner_ordinal) ||
            src_stream_kind == record_v3::StreamKind::CoreThread || src_subject_ordinal == 0 ||
            is_symbolic_ordinal(src_subject_ordinal) || src_sequence == 0 || blob_digest.size() != 32) {
            return false;
        }
        const auto key = std::make_tuple(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence,
                                         std::string(blob_digest));
        if (const auto it = segment_blob_edge_cache_.find(key); it != segment_blob_edge_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op   = v3_wire::LayoutOp::HasSegmentBlobEdge;
        q.a    = owner_ordinal;
        q.kind = src_stream_kind;
        q.b    = src_subject_ordinal;
        q.c    = src_sequence;
        q.s1   = std::string(blob_digest);
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_write_source(
        std::span<const memory_v3::StreamId>) const override {
        return std::make_unique<JsV3SegmentSource>(*this);
    }

    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_point_read_source(
        const record_v3::SegmentKey&) const override {
        return std::make_unique<JsV3SegmentSource>(*this);
    }

    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_replay_source(
        memory_v3::StreamId) const override {
        return std::make_unique<JsV3SegmentSource>(*this);
    }

    // Batch-friendly helpers for routing and mixed write planning passes.
    [[nodiscard]] bool has_cached_owner(std::string_view owner_scope) const {
        return find_owner_cache_.find(owner_scope) != find_owner_cache_.end();
    }

    void demand_find_owner(std::string_view owner_scope) const {
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::FindOwner;
        q.s1 = std::string(owner_scope);
        demand_layout(std::move(q));
    }

    [[nodiscard]] bool has_cached_v2_run(std::string_view owner, std::string_view run_id) const {
        return has_v2_run_cache_.find(std::make_pair(std::string(owner), std::string(run_id))) !=
               has_v2_run_cache_.end();
    }

    void demand_has_v2_run(std::string_view owner, std::string_view run_id) const {
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::HasV2Run;
        q.s1 = std::string(owner);
        q.s2 = std::string(run_id);
        demand_layout(std::move(q));
    }

    [[nodiscard]] bool has_v2_run(std::string_view owner, std::string_view run_id) const {
        const auto key = std::make_pair(std::string(owner), std::string(run_id));
        if (const auto it = has_v2_run_cache_.find(key); it != has_v2_run_cache_.end()) return it->second;
        demand_has_v2_run(owner, run_id);
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] bool has_cached_v2_lineage(std::string_view owner, std::string_view lineage_id) const {
        return has_v2_lineage_cache_.find(std::make_pair(std::string(owner), std::string(lineage_id))) !=
               has_v2_lineage_cache_.end();
    }

    void demand_has_v2_lineage(std::string_view owner, std::string_view lineage_id) const {
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::HasV2Lineage;
        q.s1 = std::string(owner);
        q.s2 = std::string(lineage_id);
        demand_layout(std::move(q));
    }

    [[nodiscard]] bool has_v2_lineage(std::string_view owner, std::string_view lineage_id) const {
        const auto key = std::make_pair(std::string(owner), std::string(lineage_id));
        if (const auto it = has_v2_lineage_cache_.find(key); it != has_v2_lineage_cache_.end()) return it->second;
        demand_has_v2_lineage(owner, lineage_id);
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] bool has_cached_v2_relation(std::string_view owner, std::string_view parent_run_id) const {
        return has_v2_relation_cache_.find(std::make_pair(std::string(owner), std::string(parent_run_id))) !=
               has_v2_relation_cache_.end();
    }

    void demand_has_v2_relation(std::string_view owner, std::string_view parent_run_id) const {
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::HasV2Relation;
        q.s1 = std::string(owner);
        q.s2 = std::string(parent_run_id);
        demand_layout(std::move(q));
    }

    [[nodiscard]] bool has_v2_relation(std::string_view owner, std::string_view parent_run_id) const {
        const auto key = std::make_pair(std::string(owner), std::string(parent_run_id));
        if (const auto it = has_v2_relation_cache_.find(key); it != has_v2_relation_cache_.end()) return it->second;
        demand_has_v2_relation(owner, parent_run_id);
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] std::optional<std::string> lineage_id_by_ordinal(std::uint64_t lineage_ordinal) const {
        if (const auto it = lineage_id_by_ord_cache_.find(lineage_ordinal); it != lineage_id_by_ord_cache_.end()) {
            return it->second;
        }
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::LineageIdByOrdinal;
        q.a  = lineage_ordinal;
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] bool has_cached_run_meta(std::uint64_t run_ordinal) const {
        return run_meta_cache_.find(run_ordinal) != run_meta_cache_.end();
    }

    [[nodiscard]] bool has_cached_lineage_meta(std::uint64_t lineage_ordinal) const {
        return lineage_meta_cache_.find(lineage_ordinal) != lineage_meta_cache_.end();
    }

    [[nodiscard]] bool has_layout_cached(const v3_wire::WireLayoutQuery& q) const {
        switch (q.op) {
        case v3_wire::LayoutOp::FindOwner:
            return find_owner_cache_.find(q.s1) != find_owner_cache_.end();
        case v3_wire::LayoutOp::HasOwner:
            return has_owner_cache_.find(q.a) != has_owner_cache_.end();
        case v3_wire::LayoutOp::FindRun:
            return find_run_cache_.find(std::make_pair(q.a, q.s1)) != find_run_cache_.end();
        case v3_wire::LayoutOp::RunMeta:
            return run_meta_cache_.find(q.a) != run_meta_cache_.end();
        case v3_wire::LayoutOp::FindLineage:
            return find_lineage_cache_.find(std::make_pair(q.a, q.s1)) != find_lineage_cache_.end();
        case v3_wire::LayoutOp::LineageMeta:
            return lineage_meta_cache_.find(q.a) != lineage_meta_cache_.end();
        case v3_wire::LayoutOp::RelationMeta:
            return relation_meta_cache_.find(q.a) != relation_meta_cache_.end();
        case v3_wire::LayoutOp::EffectIdSegment:
            return effect_id_cache_.find(std::make_tuple(q.a, q.b, q.s1)) != effect_id_cache_.end();
        case v3_wire::LayoutOp::CapsuleSegment:
            return capsule_cache_.find(std::make_tuple(q.a, q.b, q.s1)) != capsule_cache_.end();
        case v3_wire::LayoutOp::SynthesisHeadSegment:
            return synthesis_head_cache_.find(std::make_tuple(q.a, q.b, q.s1)) != synthesis_head_cache_.end();
        case v3_wire::LayoutOp::Generation:
            return generation_cache_.find(std::make_tuple(q.a, q.b, q.c)) != generation_cache_.end();
        case v3_wire::LayoutOp::ChildSegment:
            return child_segment_cache_.find(std::make_tuple(q.a, q.b, q.c)) != child_segment_cache_.end();
        case v3_wire::LayoutOp::HasChildRow:
            return has_child_row_cache_.find(std::make_tuple(q.a, q.b, q.c, q.d)) != has_child_row_cache_.end();
        case v3_wire::LayoutOp::ChildrenOf:
            return children_of_cache_.find(std::make_pair(q.a, q.b)) != children_of_cache_.end();
        case v3_wire::LayoutOp::SegmentColumns:
            return segment_columns_cache_.find(record_v3::SegmentKey{q.kind, q.a, q.b}) !=
                   segment_columns_cache_.end();
        case v3_wire::LayoutOp::HasV2Run:
            return has_v2_run_cache_.find(std::make_pair(q.s1, q.s2)) != has_v2_run_cache_.end();
        case v3_wire::LayoutOp::HasV2Lineage:
            return has_v2_lineage_cache_.find(std::make_pair(q.s1, q.s2)) != has_v2_lineage_cache_.end();
        case v3_wire::LayoutOp::HasV2Relation:
            return has_v2_relation_cache_.find(std::make_pair(q.s1, q.s2)) != has_v2_relation_cache_.end();
        case v3_wire::LayoutOp::LineageIdByOrdinal:
            return lineage_id_by_ord_cache_.find(q.a) != lineage_id_by_ord_cache_.end();
        case v3_wire::LayoutOp::FindSharedBlob:
            return shared_blob_cache_.find(std::make_pair(q.a, q.s1)) != shared_blob_cache_.end();
        case v3_wire::LayoutOp::HasSegmentBlobEdge:
            return segment_blob_edge_cache_.find(std::make_tuple(q.a, q.kind, q.b, q.c, q.s1)) !=
                   segment_blob_edge_cache_.end();
        }
        return false;
    }

    void demand_layout(v3_wire::WireLayoutQuery q) const {
        if (has_layout_cached(q)) {
            throw std::logic_error("WASM v3 demanded already-cached layout entry");
        }
        if (pending_layout_seen_.insert(q).second) {
            pending_layout_.push_back(std::move(q));
        }
    }

    void demand_segment(const record_v3::SegmentKey& k) const {
        if (has_segment_cached(k)) {
            throw std::logic_error("WASM v3 demanded already-cached segment entry");
        }
        if (pending_segments_seen_.insert(k).second) {
            pending_segments_.push_back(k);
        }
    }

    [[nodiscard]] bool has_segment_cached(const record_v3::SegmentKey& k) const noexcept {
        return segments_cache_.find(k) != segments_cache_.end();
    }

    [[nodiscard]] std::size_t cached_entry_count() const noexcept {
        return find_owner_cache_.size() + has_owner_cache_.size() + find_run_cache_.size() + run_meta_cache_.size() +
               find_lineage_cache_.size() + lineage_meta_cache_.size() + relation_meta_cache_.size() +
               effect_id_cache_.size() + capsule_cache_.size() + synthesis_head_cache_.size() +
               generation_cache_.size() + child_segment_cache_.size() + has_child_row_cache_.size() +
               children_of_cache_.size() + segment_columns_cache_.size() + lineage_id_by_ord_cache_.size() +
               segments_cache_.size() + has_v2_run_cache_.size() + has_v2_lineage_cache_.size() +
               has_v2_relation_cache_.size() + shared_blob_cache_.size() + segment_blob_edge_cache_.size();
    }

    [[nodiscard]] std::optional<record_v3::StoredSegment> cached_segment(const record_v3::SegmentKey& k) const {
        const auto it = segments_cache_.find(k);
        if (it == segments_cache_.end() || !it->second.present) return std::nullopt;
        return it->second.stored;
    }

    [[nodiscard]] bool has_pending_demand() const noexcept {
        return !pending_layout_.empty() || !pending_segments_.empty();
    }

    [[nodiscard]] std::vector<v3_wire::WireLayoutQuery> take_layout_demand() {
        pending_layout_seen_.clear();
        return std::exchange(pending_layout_, {});
    }

    [[nodiscard]] std::vector<record_v3::SegmentKey> take_segment_demand() {
        pending_segments_seen_.clear();
        return std::exchange(pending_segments_, {});
    }

    void clear_pending_demand() noexcept {
        pending_layout_.clear();
        pending_layout_seen_.clear();
        pending_segments_.clear();
        pending_segments_seen_.clear();
    }

    void reset_all() noexcept {
        find_owner_cache_.clear();
        has_owner_cache_.clear();
        find_run_cache_.clear();
        run_meta_cache_.clear();
        find_lineage_cache_.clear();
        lineage_meta_cache_.clear();
        relation_meta_cache_.clear();
        effect_id_cache_.clear();
        capsule_cache_.clear();
        synthesis_head_cache_.clear();
        generation_cache_.clear();
        child_segment_cache_.clear();
        has_child_row_cache_.clear();
        children_of_cache_.clear();
        segment_columns_cache_.clear();
        lineage_id_by_ord_cache_.clear();
        segments_cache_.clear();
        has_v2_run_cache_.clear();
        has_v2_lineage_cache_.clear();
        has_v2_relation_cache_.clear();
        shared_blob_cache_.clear();
        segment_blob_edge_cache_.clear();
        stream_cache_keys_.clear();
        clear_pending_demand();
    }

    void register_stream_cache_key(record_v3::StreamKind kind, std::uint64_t subject, std::string key) const {
        stream_cache_keys_.insert_or_assign(std::make_pair(kind, subject), std::move(key));
    }

    [[nodiscard]] std::string lookup_stream_cache_key(record_v3::StreamKind kind, std::uint64_t subject) const {
        if (const auto it = stream_cache_keys_.find(std::make_pair(kind, subject)); it != stream_cache_keys_.end()) {
            return it->second;
        }
        return std::to_string(static_cast<unsigned>(kind)) + ":" + std::to_string(subject);
    }

    void apply_layout_answers(std::span<const v3_wire::WireLayoutQuery>  queries,
                              std::span<const v3_wire::WireLayoutAnswer> answers) {
        if (queries.size() != answers.size()) {
            throw std::invalid_argument("v3 layout response count mismatch");
        }
        for (std::size_t i = 0; i < queries.size(); ++i) {
            const auto& q   = queries[i];
            const auto& ans = answers[i];
            switch (q.op) {
            case v3_wire::LayoutOp::FindOwner:
                find_owner_cache_.insert_or_assign(q.s1, ans.opt_u64);
                break;
            case v3_wire::LayoutOp::HasOwner:
                has_owner_cache_.insert_or_assign(q.a, ans.flag);
                break;
            case v3_wire::LayoutOp::FindRun:
                find_run_cache_.insert_or_assign(std::make_pair(q.a, q.s1), ans.opt_u64);
                break;
            case v3_wire::LayoutOp::RunMeta:
                run_meta_cache_.insert_or_assign(q.a, ans.run_meta);
                break;
            case v3_wire::LayoutOp::FindLineage:
                find_lineage_cache_.insert_or_assign(std::make_pair(q.a, q.s1), ans.opt_u64);
                break;
            case v3_wire::LayoutOp::LineageMeta:
                lineage_meta_cache_.insert_or_assign(q.a, ans.lineage_meta);
                break;
            case v3_wire::LayoutOp::RelationMeta:
                relation_meta_cache_.insert_or_assign(q.a, ans.relation_meta);
                break;
            case v3_wire::LayoutOp::EffectIdSegment:
                effect_id_cache_.insert_or_assign(std::make_tuple(q.a, q.b, q.s1), ans.opt_u64);
                break;
            case v3_wire::LayoutOp::CapsuleSegment:
                capsule_cache_.insert_or_assign(std::make_tuple(q.a, q.b, q.s1), ans.opt_u64);
                break;
            case v3_wire::LayoutOp::SynthesisHeadSegment:
                synthesis_head_cache_.insert_or_assign(std::make_tuple(q.a, q.b, q.s1), ans.opt_u64);
                break;
            case v3_wire::LayoutOp::Generation:
                generation_cache_.insert_or_assign(std::make_tuple(q.a, q.b, q.c), ans.generation);
                break;
            case v3_wire::LayoutOp::ChildSegment:
                child_segment_cache_.insert_or_assign(std::make_tuple(q.a, q.b, q.c), ans.opt_u64);
                break;
            case v3_wire::LayoutOp::HasChildRow:
                has_child_row_cache_.insert_or_assign(std::make_tuple(q.a, q.b, q.c, q.d), ans.flag);
                break;
            case v3_wire::LayoutOp::ChildrenOf:
                children_of_cache_.insert_or_assign(std::make_pair(q.a, q.b), ans.children);
                break;
            case v3_wire::LayoutOp::SegmentColumns:
                segment_columns_cache_.insert_or_assign(record_v3::SegmentKey{q.kind, q.a, q.b}, ans.segment_columns);
                break;
            case v3_wire::LayoutOp::HasV2Run:
                has_v2_run_cache_.insert_or_assign(std::make_pair(q.s1, q.s2), ans.flag);
                break;
            case v3_wire::LayoutOp::HasV2Lineage:
                has_v2_lineage_cache_.insert_or_assign(std::make_pair(q.s1, q.s2), ans.flag);
                break;
            case v3_wire::LayoutOp::HasV2Relation:
                has_v2_relation_cache_.insert_or_assign(std::make_pair(q.s1, q.s2), ans.flag);
                break;
            case v3_wire::LayoutOp::LineageIdByOrdinal:
                lineage_id_by_ord_cache_.insert_or_assign(q.a, ans.opt_str);
                break;
            case v3_wire::LayoutOp::FindSharedBlob:
                shared_blob_cache_.insert_or_assign(std::make_pair(q.a, q.s1), ans.shared_blob);
                break;
            case v3_wire::LayoutOp::HasSegmentBlobEdge:
                segment_blob_edge_cache_.insert_or_assign(
                    std::make_tuple(q.a, q.kind, q.b, q.c, q.s1), ans.flag);
                break;
            }
        }
    }

    void apply_segments_answers(std::span<const record_v3::SegmentKey>       keys,
                                std::span<const v3_wire::WireFetchedSegment> items) {
        if (keys.size() != items.size()) {
            throw std::invalid_argument("v3 segments response count mismatch");
        }
        for (std::size_t i = 0; i < keys.size(); ++i) {
            const auto& k    = keys[i];
            const auto& item = items[i];
            CachedSegment entry;
            entry.present = item.present;
            if (item.present) {
                entry.stored = item.stored;
                if (item.stored.key == k) {
                    segment_columns_cache_.insert_or_assign(
                        k, memory_v3::StoredSegmentColumns{item.child_run_ordinal, item.generation_ordinal});
                }
            } else {
                segment_columns_cache_.insert_or_assign(k, std::nullopt);
            }
            segments_cache_.insert_or_assign(k, std::move(entry));
        }
    }

private:
    [[nodiscard]] const v3_wire::WireRunMeta& require_run_meta(std::uint64_t run_ordinal) const {
        if (const auto it = run_meta_cache_.find(run_ordinal); it != run_meta_cache_.end()) return it->second;
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::RunMeta;
        q.a  = run_ordinal;
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const v3_wire::WireLineageMeta& require_lineage_meta(std::uint64_t lineage_ordinal) const {
        if (const auto it = lineage_meta_cache_.find(lineage_ordinal); it != lineage_meta_cache_.end()) {
            return it->second;
        }
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::LineageMeta;
        q.a  = lineage_ordinal;
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const v3_wire::WireRelationMeta& require_relation_meta(std::uint64_t parent_run_ordinal) const {
        if (const auto it = relation_meta_cache_.find(parent_run_ordinal); it != relation_meta_cache_.end()) {
            return it->second;
        }
        v3_wire::WireLayoutQuery q;
        q.op = v3_wire::LayoutOp::RelationMeta;
        q.a  = parent_run_ordinal;
        demand_layout(std::move(q));
        throw NeedAsyncFetch{};
    }

    std::optional<std::uint64_t> data_version_;

    struct CachedSegment {
        bool                     present = false;
        record_v3::StoredSegment stored;
    };

    using Tuple3Key = std::tuple<std::uint64_t, std::uint64_t, std::string>;
    using Tuple3U64 = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;
    using Tuple4U64 = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t>;

    std::map<std::string, std::optional<std::uint64_t>, std::less<>>             find_owner_cache_;
    std::map<std::uint64_t, bool>                                                has_owner_cache_;
    std::map<std::pair<std::uint64_t, std::string>, std::optional<std::uint64_t>> find_run_cache_;
    std::map<std::uint64_t, v3_wire::WireRunMeta>                                run_meta_cache_;
    std::map<std::pair<std::uint64_t, std::string>, std::optional<std::uint64_t>> find_lineage_cache_;
    std::map<std::uint64_t, v3_wire::WireLineageMeta>                            lineage_meta_cache_;
    std::map<std::uint64_t, v3_wire::WireRelationMeta>                           relation_meta_cache_;
    std::map<Tuple3Key, std::optional<std::uint64_t>>                            effect_id_cache_;
    std::map<Tuple3Key, std::optional<std::uint64_t>>                            capsule_cache_;
    std::map<Tuple3Key, std::optional<std::uint64_t>>                            synthesis_head_cache_;
    std::map<Tuple3U64, std::optional<memory_v3::GenerationLocator>>             generation_cache_;
    std::map<Tuple3U64, std::optional<std::uint64_t>>                            child_segment_cache_;
    std::map<Tuple4U64, bool>                                                    has_child_row_cache_;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::vector<std::pair<std::uint64_t, std::uint64_t>>>
                                                                                 children_of_cache_;
    std::map<record_v3::SegmentKey, std::optional<memory_v3::StoredSegmentColumns>> segment_columns_cache_;
    std::map<std::uint64_t, std::optional<std::string>>                          lineage_id_by_ord_cache_;
    std::map<record_v3::SegmentKey, CachedSegment>                               segments_cache_;
    std::map<std::pair<std::string, std::string>, bool>                          has_v2_run_cache_;
    std::map<std::pair<std::string, std::string>, bool>                          has_v2_lineage_cache_;
    std::map<std::pair<std::string, std::string>, bool>                          has_v2_relation_cache_;
    std::map<std::pair<std::uint64_t, std::string>, std::optional<memory_v3::SharedBlobRow>> shared_blob_cache_;
    using BlobEdgeCacheKey =
        std::tuple<std::uint64_t, record_v3::StreamKind, std::uint64_t, std::uint64_t, std::string>;
    std::map<BlobEdgeCacheKey, bool>                                             segment_blob_edge_cache_;

    mutable std::map<std::pair<record_v3::StreamKind, std::uint64_t>, std::string> stream_cache_keys_;
    mutable std::vector<v3_wire::WireLayoutQuery> pending_layout_;
    mutable std::set<v3_wire::WireLayoutQuery>    pending_layout_seen_;
    mutable std::vector<record_v3::SegmentKey>    pending_segments_;
    mutable std::set<record_v3::SegmentKey>       pending_segments_seen_;
};

inline std::vector<std::optional<record_v3::StoredSegment>> JsV3SegmentSource::fetch(
    std::span<const record_v3::SegmentKey> keys) {
    bool missing = false;
    for (const auto& k : keys) {
        if (!snapshot_.has_segment_cached(k)) {
            snapshot_.demand_segment(k);
            missing = true;
        }
    }
    if (missing) throw NeedAsyncFetch{};
    std::vector<std::optional<record_v3::StoredSegment>> out;
    out.reserve(keys.size());
    for (const auto& k : keys) out.push_back(snapshot_.cached_segment(k));
    return out;
}

inline std::uint64_t JsV3SegmentSource::stream_first_sequence(record_v3::StreamKind kind, std::uint64_t subject) const {
    return snapshot_.first_sequence(kind, subject).value_or(1);
}

struct SeededV2Base {
    program::ProgramJournalRecord                            v2_head_journal;
    std::vector<program::ProgramContextPublication>            contexts;
    std::vector<program::ProgramChildSynthesisRecord>          syntheses;
    transition::HookHeadFold                                   hooks_fold;
    std::vector<program::ProgramJavaScriptCommandJournalEntry> commands;
};

struct SplicedHistories {
    program::ProgramRunRecord                         run_record;
    std::vector<program::ProgramContextPublication>   contexts;
    std::vector<program::ProgramChildSynthesisRecord> syntheses;
    std::vector<HookOutboxEntry>                      hooks;
    std::set<std::string, std::less<>>                invalid_hook_invocations;
};

template <typename Entry, typename BoundaryFn, typename RunCountFn, typename SeqFn>
[[nodiscard]] inline std::vector<Entry> splice_counted_tail_from_v2(
    std::uint64_t                                   after_sequence,
    memory_v3::HistoryReason                        reason,
    std::string_view                                label,
    BoundaryFn&&                                    boundary_fn,
    const std::optional<program::ProgramRunRecord>& v2_run,
    RunCountFn&&                                    run_count_fn,
    std::vector<Entry>                              v2_entries,
    SeqFn&&                                         seq_fn) {
    auto v3_tail = boundary_fn();
    if (!v3_tail.reached_first_v3) return std::move(v3_tail.entries);
    if (!v2_run || !v3_tail.earliest_before || run_count_fn(*v2_run) != *v3_tail.earliest_before) {
        throw memory_v3::HistoryCorrupt(
            reason, "v2 run head " + std::string(label) + " count does not match the first v3 segment boundary");
    }
    if (*v3_tail.earliest_before <= after_sequence) return std::move(v3_tail.entries);
    const std::uint64_t expected_count = *v3_tail.earliest_before - after_sequence;
    if (v2_entries.size() != expected_count) {
        throw memory_v3::HistoryCorrupt(
            reason, "v2 " + std::string(label) + " before v3 seam do not match the expected sequence range");
    }
    for (std::size_t i = 0; i < v2_entries.size(); ++i) {
        if (seq_fn(v2_entries[i]) != after_sequence + i + 1) {
            throw memory_v3::HistoryCorrupt(reason, "v2 " + std::string(label) + " before v3 seam are not contiguous");
        }
    }
    v2_entries.insert(v2_entries.end(),
                      std::make_move_iterator(v3_tail.entries.begin()),
                      std::make_move_iterator(v3_tail.entries.end()));
    return v2_entries;
}

[[nodiscard]] inline std::vector<program::ProgramContextPublication> verified_v3_context_publications(
    const memory_v3::V3Reader& reader, std::string_view owner, std::string_view run_id,
    std::uint64_t after_sequence) {
    if (after_sequence == 0) {
        auto all = reader.context_publications(owner, run_id, 0);
        if (!transition::context_chain_is_intact(all)) {
            throw std::invalid_argument("Stored Program context history is not contiguous");
        }
        return all;
    }
    auto tail = reader.context_publications_tail(owner, run_id, after_sequence);
    std::vector<program::ProgramContextPublication> previous;
    if (tail.before) previous.push_back(*tail.before);
    for (const auto& context : tail.publications) {
        if (!program::is_valid_program_context_history_append(previous, context)) {
            throw std::invalid_argument("Stored Program context history is not contiguous");
        }
        previous.assign(1, context);
    }
    return std::move(tail.publications);
}

[[nodiscard]] inline std::vector<HookOutboxEntry> verified_v3_hook_outbox_entries(
    const memory_v3::V3Reader& reader, std::string_view owner, std::string_view run_id) {
    const auto history = reader.histories_with_head(owner, run_id);
    if (!history) return {};
    if (!program::is_valid_program_hook_history_append({}, history->hooks, history->run_record)) {
        throw std::invalid_argument("Stored Program hook outbox history is corrupt");
    }
    return history->hooks;
}

class JsV3State final {
public:
    JsV3State(JsBinaryCallFn call_fn, JsV2Fallback v2_fallback, bool has_v2, bool has_commit, bool has_dict_loader,
              JsStoreAdaptOptions adapt_options)
        : binary_call(std::move(call_fn)),
          v2(std::move(v2_fallback)),
          has_v2_data(has_v2),
          has_v3_commit(has_commit),
          has_v3_load_dictionary(has_dict_loader),
          options(std::move(adapt_options)),
          base_codec(record_v3::schema_data().configuration, memory_v3::KeptScopeOptions{})
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
          ,
          dictionaries(std::make_shared<record_v3::DictionarySet>()),
          stream_cache(std::make_shared<record_v3::ContextCache>(dictionaries, options.v3_context_cache_budget_bytes))
#endif
    {
    }

    JsBinaryCallFn                        binary_call;
    JsV2Fallback                          v2;
    bool                                  has_v2_data = true;
    bool                                  has_v3_commit = false;
    bool                                  has_v3_load_dictionary = false;
    JsStoreAdaptOptions                   options;
    memory_v3::MemoryV3Codec              base_codec;
    std::shared_ptr<const LoadedProfiles> loaded_profiles;

#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
    std::shared_ptr<record_v3::DictionarySet> dictionaries;
    std::shared_ptr<record_v3::ContextCache>  stream_cache;
    std::set<std::uint32_t>                   loaded_dict_ids;
#endif

    [[nodiscard]] const record_v3::DictionarySet* dictionaries_ptr() const noexcept {
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
        return dictionaries.get();
#else
        return nullptr;
#endif
    }

    [[nodiscard]] record_v3::ContextCache* stream_cache_ptr() const noexcept {
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
        return stream_cache.get();
#else
        return nullptr;
#endif
    }

    [[nodiscard]] memory_v3::V3CodecEnv read_codec_env(const LoadedProfiles& loaded,
                                                       bool                  use_shared_blob_cache = true) const noexcept {
        const auto base_env = memory_v3::make_v3_codec_env(base_codec);
        return memory_v3::V3CodecEnv{
            std::nullopt,
            loaded.write_profile,
            loaded.profiles,
            loaded.rules,
            record_v3::StreamReadEnv(loaded.profiles, loaded.rules, dictionaries_ptr(), &record_v3::schema_data()),
            nullptr,
            false,
            false,
            nullptr,
            nullptr,
            nullptr,
            false,
            nullptr,
            {},
            nullptr,
            use_shared_blob_cache ? base_env.shared_blob_cache : nullptr,
            nullptr,
            base_env.shared_blob_threshold_bytes,
            base_env.enable_shared_blobs,
            !use_shared_blob_cache,
        };
    }

    [[nodiscard]] memory_v3::V3CodecEnv write_codec_env(const WriteCodecSetup& write_setup,
                                                        const LoadedProfiles& loaded,
                                                        const JsV3LayoutSnapshot& snapshot) const noexcept {
        const auto base_env = memory_v3::make_v3_codec_env(base_codec);
        return memory_v3::V3CodecEnv{
            write_setup.write_profile_id,
            write_setup.write_profile,
            write_setup.profiles,
            loaded.rules,
            record_v3::StreamReadEnv(write_setup.profiles, loaded.rules, dictionaries_ptr(), &record_v3::schema_data()),
            nullptr,
            true,
            false,
            nullptr,
            nullptr,
            nullptr,
            false,
            stream_cache_ptr(),
            [&snapshot](record_v3::StreamKind kind, std::uint64_t subject) {
                return snapshot.lookup_stream_cache_key(kind, subject);
            },
            nullptr,
            base_env.shared_blob_cache,
            base_env.shared_blob_write_memo,
            base_env.shared_blob_threshold_bytes,
            base_env.enable_shared_blobs,
            false,
        };
    }

    [[nodiscard]] WriteCodecSetup prepare_write_codec(const LoadedProfiles& loaded) const {
        WriteCodecSetup setup;
        setup.write_profile = loaded.write_profile;
        std::vector<record_v3::CodecProfile> copy(loaded.profiles.profiles().begin(), loaded.profiles.profiles().end());
        setup.profiles = record_v3::CodecProfileTable::restore(std::move(copy), loaded.rules);
        const std::size_t before = setup.profiles.profiles().size();
        setup.write_profile_id   = setup.profiles.intern(setup.write_profile, loaded.rules);
        if (setup.write_profile_id >= before) {
            setup.new_profile = v3_wire::WireProfileRow{
                setup.write_profile_id, setup.profiles.at(setup.write_profile_id)};
        }
        return setup;
    }

#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
    void add_dictionary_into(std::uint32_t dict_id, std::string_view bytes) {
        if (options.v3_test_dictionary_manifest.has_value()) {
            const JsV3DictionaryManifestEntry* found = nullptr;
            for (const auto& entry : *options.v3_test_dictionary_manifest) {
                if (entry.id == dict_id) {
                    found = &entry;
                    break;
                }
            }
            if (found == nullptr) {
                throw record_v3::RecordV3Error(
                    record_v3::RecordV3ErrorCode::UnknownProfile,
                    "no dictionary manifest entry has id " + std::to_string(dict_id));
            }
            dictionaries->add(record_v3::DictionaryEntry{found->id, found->sha256, found->byte_length}, bytes);
            return;
        }
        record_v3::add_manifest_dictionary(*dictionaries, dict_id, bytes);
    }

    asio::awaitable<void> ensure_dictionary_loaded(std::uint32_t dict_id) {
        if (loaded_dict_ids.find(dict_id) != loaded_dict_ids.end()) co_return;
        if (!has_v3_load_dictionary) {
            throw record_v3::RecordV3Error(
                record_v3::RecordV3ErrorCode::UnknownProfile,
                "stores.transitions.loadDictionary is unavailable for dictionary " + std::to_string(dict_id));
        }
        const auto req   = v3_wire::encode_dictionary_request(dict_id);
        const auto res   = co_await binary_call("loadDictionary", req, true);
        const auto bytes = v3_wire::decode_dictionary_response(res);
        if (!bytes.has_value()) {
            throw record_v3::RecordV3Error(
                record_v3::RecordV3ErrorCode::UnknownProfile,
                "host dictionary is absent for id " + std::to_string(dict_id));
        }
        add_dictionary_into(dict_id, *bytes);
        loaded_dict_ids.insert(dict_id);
    }
#else
    asio::awaitable<void> ensure_dictionary_loaded(std::uint32_t) {
        throw record_v3::RecordV3Error(
            record_v3::RecordV3ErrorCode::CodecUnavailable,
            "this build has no dictionary compression decoder");
        co_return;
    }
#endif

    asio::awaitable<void> ensure_write_dictionary(const record_v3::CodecProfile& wp) {
        if (!wp.dictionary_id.has_value()) co_return;
        if (*wp.dictionary_id > std::numeric_limits<std::uint32_t>::max()) {
            throw record_v3::RecordV3Error(
                record_v3::RecordV3ErrorCode::UnknownProfile,
                "write profile dictionary id exceeds uint32 range");
        }
        co_await ensure_dictionary_loaded(static_cast<std::uint32_t>(*wp.dictionary_id));
    }

    asio::awaitable<void> ensure_segment_dictionaries(std::shared_ptr<const LoadedProfiles>& profiles,
                                                      JsV3LayoutSnapshot&                    snapshot,
                                                      std::span<const v3_wire::WireFetchedSegment> items,
                                                      bool&                                  refresh_exhausted) {
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
        if (!profiles) profiles = co_await ensure_profiles(false);
        std::set<std::uint64_t> profile_ids;
        for (const auto& item : items) {
            if (!item.present) continue;
            try {
                const auto hdr = record_v3::decode_segment_header(item.stored.segment.header);
                profile_ids.insert(hdr.profile_id);
            } catch (const record_v3::RecordV3Error&) {
                // Corrupt segment header is left for V3Reader / build_write_state to diagnose.
            }
        }
        for (const std::uint64_t pid : profile_ids) {
            if (pid >= profiles->profiles.profiles().size()) {
                co_await refresh_profiles_if_growing(profiles, snapshot, refresh_exhausted);
            }
            if (pid < profiles->profiles.profiles().size()) {
                const auto& prof = profiles->profiles.at(pid);
                if (prof.dictionary_id.has_value()) {
                    if (*prof.dictionary_id > std::numeric_limits<std::uint32_t>::max()) {
                        throw record_v3::RecordV3Error(
                            record_v3::RecordV3ErrorCode::UnknownProfile,
                            "profile dictionary id exceeds uint32 range");
                    }
                    co_await ensure_dictionary_loaded(static_cast<std::uint32_t>(*prof.dictionary_id));
                }
            }
        }
#else
        (void)profiles;
        (void)snapshot;
        (void)items;
        (void)refresh_exhausted;
#endif
        co_return;
    }

    asio::awaitable<bool> refresh_profiles_if_growing(
        std::shared_ptr<const LoadedProfiles>& profiles,
        JsV3LayoutSnapshot&                    snapshot,
        bool&                                  refresh_exhausted) {
        if (refresh_exhausted) co_return false;
        const std::size_t prev_count = profiles ? profiles->profiles.profiles().size() : 0;
        profiles                     = co_await ensure_profiles(true);
        snapshot.set_data_version(profiles->data_version);
        if (profiles->profiles.profiles().size() <= prev_count) {
            refresh_exhausted = true;
        }
        co_return true;
    }

    asio::awaitable<std::shared_ptr<const LoadedProfiles>> ensure_profiles(bool force_refresh) {
        if (!force_refresh && loaded_profiles) co_return loaded_profiles;
        const auto bytes = co_await binary_call("readHeaderAndProfiles", {}, false);
        auto       msg   = v3_wire::decode_header_and_profiles(bytes);
        if (msg.id != kStoreHeaderRowId) {
            throw std::invalid_argument("WASM v3 store_header id must equal " + std::to_string(kStoreHeaderRowId));
        }
        if (msg.format_version != kStoreFormatVersion) {
            throw std::invalid_argument("Unsupported WASM v3 store format_version: " +
                                        std::to_string(msg.format_version));
        }
        if (msg.metadata_version != kStoreMetadataVersion) {
            throw std::invalid_argument("Unsupported WASM v3 store metadata_version: " +
                                        std::to_string(msg.metadata_version));
        }
        if (!record_v3::is_allowed_write_format(msg.write_format)) {
            throw std::invalid_argument("WASM v3 store_header write_format is not declared: " +
                                        std::to_string(msg.write_format));
        }
        std::vector<record_v3::CodecProfile> stored;
        stored.reserve(msg.profiles.size());
        for (std::size_t i = 0; i < msg.profiles.size(); ++i) {
            if (msg.profiles[i].profile_id != i) {
                throw std::invalid_argument("WASM v3 codec_profile ids must be dense from 0");
            }
            stored.push_back(msg.profiles[i].profile);
        }
        auto next           = std::make_shared<LoadedProfiles>();
        next->data_version  = msg.data_version;
        next->rules         = base_codec.rules();
        next->write_profile = build_write_profile(options, base_codec.write_profile());
        next->profiles      = record_v3::CodecProfileTable::restore(std::move(stored), next->rules);
        loaded_profiles     = next;
        co_return next;
    }

    asio::awaitable<void> fulfill_demand(std::shared_ptr<const LoadedProfiles>& profiles, JsV3LayoutSnapshot& snapshot,
                                         bool& refresh_exhausted) {
        if (!snapshot.has_pending_demand()) {
            throw std::runtime_error("WASM v3 async demand loop requested fetch with empty demand");
        }
        auto layout_queries = snapshot.take_layout_demand();
        auto segment_keys   = snapshot.take_segment_demand();
        if (!layout_queries.empty()) {
            const auto req     = v3_wire::encode_layout_request(layout_queries);
            const auto res     = co_await binary_call("fetchLayout", req, true);
            const auto answers = v3_wire::decode_layout_response(res, layout_queries);
            snapshot.apply_layout_answers(layout_queries, answers);
            for (const auto& q : layout_queries) {
                if (!snapshot.has_layout_cached(q)) {
                    throw std::runtime_error("WASM v3 demand loop failed to populate layout query");
                }
            }
        }
        if (!segment_keys.empty()) {
            const auto req   = v3_wire::encode_segments_request(segment_keys);
            const auto res   = co_await binary_call("fetchSegments", req, true);
            const auto items = v3_wire::decode_segments_response(res, segment_keys.size());
            snapshot.apply_segments_answers(segment_keys, items);
            for (const auto& k : segment_keys) {
                if (!snapshot.has_segment_cached(k)) {
                    throw std::runtime_error("WASM v3 demand loop failed to populate segment key");
                }
            }
            co_await ensure_segment_dictionaries(profiles, snapshot, items, refresh_exhausted);
        }
    }

    template <typename Fn>
    auto run_v3_sync(std::shared_ptr<const LoadedProfiles>& profiles, JsV3LayoutSnapshot& snapshot, Fn&& fn,
                     bool use_shared_blob_cache = true)
        -> asio::awaitable<decltype(fn(std::declval<const memory_v3::V3Reader&>()))> {
        using Result = decltype(fn(std::declval<const memory_v3::V3Reader&>()));
        bool refresh_exhausted = false;
        for (std::size_t round = 0; round < kMaxDemandRounds; ++round) {
            snapshot.clear_pending_demand();
            bool need_fetch   = false;
            bool need_refresh = false;
            try {
                const memory_v3::V3CodecEnv env = read_codec_env(*profiles, use_shared_blob_cache);
                const memory_v3::V3Reader   reader(env, snapshot);
                if constexpr (std::is_void_v<Result>) {
                    fn(reader);
                    co_return;
                } else {
                    co_return fn(reader);
                }
            } catch (const NeedAsyncFetch&) {
                if (!snapshot.has_pending_demand()) {
                    throw std::runtime_error("WASM v3 demand loop threw NeedAsyncFetch without queuing demand");
                }
                need_fetch = true;
            } catch (const record_v3::RecordV3Error& err) {
                if (!refresh_exhausted && err.code() == record_v3::RecordV3ErrorCode::UnknownProfile) {
                    need_refresh = true;
                } else {
                    throw;
                }
            }
            if (need_fetch) {
                const std::size_t before = snapshot.cached_entry_count();
                co_await fulfill_demand(profiles, snapshot, refresh_exhausted);
                if (snapshot.cached_entry_count() <= before) {
                    throw std::runtime_error("WASM v3 async demand loop made no progress");
                }
            } else if (need_refresh) {
                co_await refresh_profiles_if_growing(profiles, snapshot, refresh_exhausted);
            }
        }
        throw std::runtime_error("WASM v3 async demand loop exceeded maximum round limit");
    }

    template <typename Fn>
    auto run_snapshot(JsV3LayoutSnapshot& snapshot, Fn&& fn) -> asio::awaitable<decltype(fn(snapshot))> {
        using Result = decltype(fn(snapshot));
        bool refresh_exhausted = false;
        for (std::size_t round = 0; round < kMaxDemandRounds; ++round) {
            snapshot.clear_pending_demand();
            bool need_fetch = false;
            try {
                if constexpr (std::is_void_v<Result>) {
                    fn(snapshot);
                    co_return;
                } else {
                    co_return fn(snapshot);
                }
            } catch (const NeedAsyncFetch&) {
                if (!snapshot.has_pending_demand()) {
                    throw std::runtime_error("WASM v3 router threw NeedAsyncFetch without queuing demand");
                }
                need_fetch = true;
            }
            if (need_fetch) {
                const std::size_t before = snapshot.cached_entry_count();
                co_await fulfill_demand(loaded_profiles, snapshot, refresh_exhausted);
                if (snapshot.cached_entry_count() <= before) {
                    throw std::runtime_error("WASM v3 async demand loop made no progress");
                }
            }
        }
        throw std::runtime_error("WASM v3 router exceeded maximum demand rounds");
    }

    asio::awaitable<StreamLayout> route_run(JsV3LayoutSnapshot& snapshot, std::string_view owner,
                                            std::string_view run_id) {
        co_return co_await run_snapshot(snapshot, [&](JsV3LayoutSnapshot& s) {
            if (!s.has_cached_owner(owner)) s.demand_find_owner(owner);
            if (has_v2_data && !s.has_cached_v2_run(owner, run_id)) s.demand_has_v2_run(owner, run_id);
            if (s.has_pending_demand()) throw NeedAsyncFetch{};
            const bool has_v2 = has_v2_data ? s.has_v2_run(owner, run_id) : false;
            std::optional<memory_v3::RunRef> ref;
            if (const auto owner_ord = s.find_owner(owner)) {
                if (const auto run_ord = s.find_run(*owner_ord, run_id)) {
                    ref = s.run_ref(*run_ord);
                }
            }
            return choose_layout(has_v2, ref.has_value(), ref ? ref->from_v2 : false, "run", run_id);
        });
    }

    asio::awaitable<StreamLayout> route_lineage(JsV3LayoutSnapshot& snapshot, std::string_view owner,
                                                std::string_view lineage_id) {
        co_return co_await run_snapshot(snapshot, [&](JsV3LayoutSnapshot& s) {
            if (!s.has_cached_owner(owner)) s.demand_find_owner(owner);
            if (has_v2_data && !s.has_cached_v2_lineage(owner, lineage_id)) {
                s.demand_has_v2_lineage(owner, lineage_id);
            }
            if (s.has_pending_demand()) throw NeedAsyncFetch{};
            const bool has_v2 = has_v2_data ? s.has_v2_lineage(owner, lineage_id) : false;
            std::optional<memory_v3::LineageRef> ref;
            if (const auto owner_ord = s.find_owner(owner)) {
                if (const auto lin_ord = s.find_lineage(*owner_ord, lineage_id)) {
                    ref = s.lineage_ref(*lin_ord);
                }
            }
            return choose_layout(has_v2, ref.has_value(), ref ? ref->from_v2 : false, "lineage", lineage_id);
        });
    }

    asio::awaitable<StreamLayout> route_relation(JsV3LayoutSnapshot& snapshot, std::string_view owner,
                                                 std::string_view parent_run_id) {
        co_return co_await run_snapshot(snapshot, [&](JsV3LayoutSnapshot& s) {
            if (!s.has_cached_owner(owner)) s.demand_find_owner(owner);
            if (has_v2_data && !s.has_cached_v2_relation(owner, parent_run_id)) {
                s.demand_has_v2_relation(owner, parent_run_id);
            }
            if (s.has_pending_demand()) throw NeedAsyncFetch{};
            const bool has_v2 = has_v2_data ? s.has_v2_relation(owner, parent_run_id) : false;
            std::optional<memory_v3::RelationRef> ref;
            if (const auto owner_ord = s.find_owner(owner)) {
                if (const auto parent_ord = s.find_run(*owner_ord, parent_run_id)) {
                    ref = s.relation_ref(memory_v3::RelationSubject{*parent_ord});
                }
            }
            return choose_layout(has_v2, ref.has_value(), ref ? ref->from_v2 : false, "relation", parent_run_id);
        });
    }

    asio::awaitable<SeededV2Base> fetch_seeded_v2_base(std::string_view owner, std::string_view run_id) {
        const auto v2_head = co_await v2.load_run_publication_head(owner, run_id);
        if (!v2_head) {
            throw memory_v3::StoredSegmentCorrupt(
                memory_v3::CorruptReason::NoTableRow, "seeded v3 run is missing its v2 head");
        }
        SeededV2Base base;
        base.v2_head_journal = v2_head->journal_record;
        base.contexts        = co_await v2.load_context_publications(owner, run_id, 0);
        base.syntheses       = co_await v2.load_child_syntheses(owner, run_id);
        base.commands        = co_await v2.load_javascript_commands(owner, run_id, 0);
        for (const auto& entry : co_await v2.load_hook_outbox_entries(owner, run_id)) {
            base.hooks_fold.append(entry);
        }
        co_return base;
    }

    asio::awaitable<SplicedHistories> load_seeded_histories(std::shared_ptr<const LoadedProfiles>& profiles,
                                                            JsV3LayoutSnapshot&                    snapshot,
                                                            std::string_view                       owner,
                                                            std::string_view                       run_id,
                                                            bool check_hook_transitions) {
        const auto base = co_await fetch_seeded_v2_base(owner, run_id);
        co_return co_await run_v3_sync(profiles, snapshot, [&](const memory_v3::V3Reader& r) {
            auto                               contexts      = base.contexts;
            auto                               syntheses     = base.syntheses;
            transition::HookHeadFold           fold          = base.hooks_fold;
            auto                               commands      = base.commands;
            std::set<std::string, std::less<>> invalid_hooks;
            const auto head_run = r.splice_seeded_histories(
                owner, run_id, base.v2_head_journal, check_hook_transitions, contexts, syntheses, fold,
                commands, invalid_hooks);
            if (!head_run) {
                throw memory_v3::StoredSegmentCorrupt(
                    memory_v3::CorruptReason::NoTableRow, "seeded v3 run has no head segment");
            }
            return SplicedHistories{
                *head_run,
                std::move(contexts),
                std::move(syntheses),
                std::move(fold).heads(),
                std::move(invalid_hooks),
            };
        });
    }
};

}  // namespace neograph::wasm::detail
