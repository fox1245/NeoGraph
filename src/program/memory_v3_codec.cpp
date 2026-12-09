#include "memory_v3_codec.h"

#include "../core/sha256.h"
#include "../core/context_json_access.h"
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
#include "record_v3_codec.h"
#endif
#include "record_v3_typed.h"
#include "vouched_text.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <span>
#include <stdexcept>
#include <tuple>

namespace neograph::program::detail::memory_v3 {

using namespace record_v3;

struct ClosedFrameKey {
    std::uint64_t layout_serial = 0;
    StreamId      stream;
    std::uint64_t frame_start = 0;
    std::uint64_t profile_id  = 0;
    auto operator<=>(const ClosedFrameKey&) const = default;
};

struct ContentDigestProof {
    std::uint64_t                                   head_sequence = 0;
    std::string                                     head_id;
    std::optional<std::string>                      target_peers;
    std::vector<std::pair<SegmentKey, std::string>> peer_frame_digests;
    std::optional<std::uint64_t>                    column_ordinal;

    void fit() {
        head_id.shrink_to_fit();
        if (target_peers.has_value()) target_peers->shrink_to_fit();
        peer_frame_digests.shrink_to_fit();
        for (auto& [key, digest] : peer_frame_digests) {
            (void)key;
            digest.shrink_to_fit();
        }
    }
};

struct ChildRelationKey {
    std::uint64_t layout_serial  = 0;
    std::uint64_t parent_ordinal = 0;
    std::uint64_t child_ordinal  = 0;
    auto          operator<=>(const ChildRelationKey&) const = default;
};

struct KeptChildRelationContent {
    ChildRelationKey                            key;
    std::uint64_t                               segment_sequence = 0;
    std::string                                 head_id;
    std::optional<std::uint64_t>                data_version;
    std::shared_ptr<const ProgramChildRelation> row;
    std::size_t                                 text_bytes = 0;
    std::size_t                                 bytes      = 0;
};

struct PendingKeepOp {
    enum class Kind : std::uint8_t {
        Put,                   // make `entry` the kept entry of its stream
        Touch,                 // make the held entry with `entry`'s key the most recently used
        AttachContent,         // put `entry`'s head content beside the held entry that names the same head
        TouchClosed,           // refresh closed-frame recency and optional data_version
        AttachLineageContent,  // put `lineage_content` beside the held lineage entry in the side-map
        AttachChildRelation,   // put `kept_child_relation` in the child-relation LRU side-map
    };
    Kind                                      kind = Kind::Put;
    KeptStream                                entry;
    ClosedFrameKey                            closed_key;
    std::optional<std::uint64_t>              closed_data_version;
    std::shared_ptr<const LineageHeadContent> lineage_content;
    std::optional<LineageRef>                 lineage_ref;
    std::optional<std::uint64_t>              lineage_data_version;
    std::optional<ContentDigestProof>         digest_proof;
    std::optional<KeptChildRelationContent>   kept_child_relation;
};

struct PendingKeepBatch {
    std::vector<PendingKeepOp>                                    ops;
    bool                                                          data_version_known = false;
    std::optional<std::uint64_t>                                  data_version;
    std::map<std::pair<std::uint64_t, StreamId>, ContentDigestProof> proofs;
};

// The head of a stream as its ref says it: the sequence, the head id, and whether it was seeded from v2.
struct RefHead {
    std::uint64_t sequence = 0;
    std::string   head_id;
    bool          from_v2  = false;
};

inline std::optional<RefHead> ref_head(const V3LayoutSource& layout, StreamKind kind, std::uint64_t subject) {
    switch (kind) {
        case StreamKind::Run:
            if (const auto ref = layout.run_ref(subject)) return RefHead{ref->sequence, ref->head_id, ref->from_v2};
            return std::nullopt;
        case StreamKind::Relation:
            if (const auto ref = layout.relation_ref(RelationSubject{subject})) {
                return RefHead{ref->sequence, ref->head_id, ref->from_v2};
            }
            return std::nullopt;
        case StreamKind::Lineage:
            if (const auto ref = layout.lineage_ref(subject)) return RefHead{ref->sequence, ref->head_id, ref->from_v2};
            return std::nullopt;
        case StreamKind::CoreThread:
            break;
    }
    return std::nullopt;
}

namespace {

[[noreturn]] void corrupt(CorruptReason reason, const std::string& what) {
    throw StoredSegmentCorrupt(reason, "Stored v3 segment is corrupt: " + what);
}
[[noreturn]] void refuse(RefusalReason reason, const std::string& what) {
    throw WriteRefused(reason, "Cannot write the v3 transaction: " + what);
}

std::string digest_bytes(std::string_view id) {
    const auto digest = neograph::detail::sha256_digest(id);
    return std::string(reinterpret_cast<const char*>(digest.data()), digest.size());
}

std::optional<RefTuple> tuple_of(const std::optional<RunRef>& ref) {
    if (!ref) return std::nullopt;
    return RefTuple{ref->sequence, ref->fence, ref->head_id};
}
std::optional<RefTuple> tuple_of(const std::optional<RelationRef>& ref) {
    if (!ref) return std::nullopt;
    return RefTuple{ref->sequence, std::nullopt, ref->head_id};
}

// ---------------------------------------------------------------------------------------------------------------------
// The kept scopes.
// ---------------------------------------------------------------------------------------------------------------------

struct ScopeCounters {
    std::atomic<std::uint64_t> checks{0};
    std::atomic<std::uint64_t> kept{0};
    std::atomic<std::uint64_t> cold{0};
    std::atomic<std::uint64_t> digest_checks{0};
    std::atomic<std::uint64_t> digest_kept{0};
    std::atomic<std::uint64_t> content_hits{0};
    std::atomic<std::uint64_t> content_decoded{0};
    std::atomic<std::uint64_t> relation_content_hits{0};
    std::atomic<std::uint64_t> relation_content_decoded{0};
};

template <typename T>
class KeptMapAllocator {
public:
    using value_type = T;

    KeptMapAllocator() noexcept = default;
    explicit KeptMapAllocator(std::atomic<bool>* fail_next) noexcept : fail_next_(fail_next) {}

    template <typename U>
    KeptMapAllocator(const KeptMapAllocator<U>& other) noexcept : fail_next_(other.fail_next_) {}

    [[nodiscard]] T* allocate(std::size_t n) {
        if (fail_next_ != nullptr && fail_next_->exchange(false, std::memory_order_relaxed)) {
            throw std::bad_alloc();
        }
        if (n > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
            throw std::bad_array_new_length();
        }
        return static_cast<T*>(::operator new(n * sizeof(T)));
    }

    void deallocate(T* p, std::size_t) noexcept { ::operator delete(p); }

    template <typename U>
    friend bool operator==(const KeptMapAllocator& lhs, const KeptMapAllocator<U>& rhs) noexcept {
        return lhs.fail_next_ == rhs.fail_next_;
    }
    template <typename U>
    friend bool operator!=(const KeptMapAllocator& lhs, const KeptMapAllocator<U>& rhs) noexcept {
        return !(lhs == rhs);
    }

private:
    template <typename>
    friend class KeptMapAllocator;

    std::atomic<bool>* fail_next_ = nullptr;
};

// The kept frames of the streams, least recently used out first. The lock is this table's own: held for one lookup or
// one update, and never while anything else is called.
class KeptTable {
    struct Slot {
        std::uint64_t layout_serial = 0;
        StreamId      stream;
        auto operator<=>(const Slot&) const = default;
    };
    using MapValue = std::pair<const Slot, std::list<KeptStream>::iterator>;

public:
    struct TableStats {
        std::size_t   streams = 0;
        std::size_t   bytes = 0;
        std::uint64_t evicted = 0;
        std::uint64_t released = 0;
        std::size_t   content_streams = 0;
        std::size_t   content_bytes = 0;
    };

    struct ClosedEntry {
        ClosedFrameKey                               key;
        std::shared_ptr<const record_v3::CheckedFrame> frame;
        std::vector<record_v3::FrameSegmentDigest>   frame_digests;
        std::optional<std::uint64_t>                 data_version;
        std::size_t                                  bytes = 0;
    };

    struct KeptLineageContent {
        Slot                                      slot;
        std::uint64_t                             head_sequence = 0;
        std::string                               head_id;
        std::shared_ptr<const LineageHeadContent> content;
        LineageRef                                ref;
        std::optional<std::uint64_t>              data_version;
        std::size_t                               bytes = 0;
    };

    struct GenerationKey {
        std::uint64_t layout_serial      = 0;
        std::uint64_t lineage_ordinal    = 0;
        std::uint64_t generation_ordinal = 0;
        auto          operator<=>(const GenerationKey&) const = default;
    };

    struct KeptGenerationContent {
        GenerationKey                               key;
        std::uint64_t                               segment_sequence = 0;
        std::string                                 head_id;
        std::uint64_t                               profile_id       = 0;
        std::uint64_t                               index_in_frame   = 0;
        std::uint64_t                               first_sequence   = 1;
        std::vector<record_v3::FrameSegmentDigest>  frame_digests;
        std::optional<std::uint64_t>                data_version;
        std::optional<ContentDigestProof>           digest_proof;
        std::shared_ptr<const ProgramRunGeneration> generation;
        std::size_t                                 text_bytes = 0;
        std::size_t                                 bytes      = 0;
    };

    explicit KeptTable(std::size_t budget_bytes)
        : budget_(budget_bytes),
          closed_budget_(std::min<std::size_t>(budget_bytes / 16U, 4U * 1024U * 1024U)),
          lineage_content_budget_(std::min<std::size_t>(budget_bytes / 16U, 4U * 1024U * 1024U)),
          generation_content_budget_(std::min<std::size_t>(budget_bytes / 16U, 2U * 1024U * 1024U)),
          child_relation_budget_(std::min<std::size_t>(budget_bytes / 16U, 4U * 1024U * 1024U)),
          by_stream_(std::less<Slot>{}, KeptMapAllocator<MapValue>(&fail_next_map_alloc_)) {}

    void arm_next_map_bad_alloc() noexcept { fail_next_map_alloc_.store(true, std::memory_order_relaxed); }

    [[nodiscard]] std::size_t budget() const noexcept { return budget_; }

    // The frame kept for the head `want` names, or null. A lookup that finds one makes it the most recently used.
    std::shared_ptr<const record_v3::CheckedFrame> find(const KeptStream& want) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = by_stream_.find(Slot{want.layout_serial, want.stream});
        if (found == by_stream_.end() || !same_key(*found->second, want)) return nullptr;
        order_.splice(order_.begin(), order_, found->second);
        return found->second->frame;
    }

    // Same lookup without updating recency order, used by writes and deferred read keeps so failed/uncommitted work
    // cannot mutate eviction order.
    std::shared_ptr<const record_v3::CheckedFrame> peek(const KeptStream& want) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = by_stream_.find(Slot{want.layout_serial, want.stream});
        if (found == by_stream_.end() || !same_key(*found->second, want)) return nullptr;
        return found->second->frame;
    }

    std::optional<KeptStream> peek_entry(const KeptStream& want) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = by_stream_.find(Slot{want.layout_serial, want.stream});
        if (found == by_stream_.end() || !same_key(*found->second, want)) return std::nullopt;
        return *found->second;
    }

    std::optional<KeptStream> peek_stream_entry(std::uint64_t layout_serial, StreamId stream) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = by_stream_.find(Slot{layout_serial, stream});
        if (found == by_stream_.end()) return std::nullopt;
        return *found->second;
    }

    std::optional<ClosedEntry> peek_closed(const ClosedFrameKey& key) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = closed_by_frame_.find(key);
        if (found == closed_by_frame_.end()) return std::nullopt;
        return *found->second;
    }

    void touch_closed(const ClosedFrameKey& key, std::optional<std::uint64_t> data_version) noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = closed_by_frame_.find(key);
        if (found == closed_by_frame_.end()) return;
        if (data_version.has_value()) {
            found->second->data_version = data_version;
        }
        closed_order_.splice(closed_order_.begin(), closed_order_, found->second);
    }

    // Promotes `want` to most-recently-used only if the same head key is still held.
    void touch(const KeptStream& want) noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        const Slot slot{want.layout_serial, want.stream};
        const auto found = by_stream_.find(slot);
        if (found == by_stream_.end() || !same_key(*found->second, want)) return;
        if (want.data_version.has_value()) {
            found->second->data_version = want.data_version;
        }
        order_.splice(order_.begin(), order_, found->second);
        if (const auto lit = lineage_by_stream_.find(slot); lit != lineage_by_stream_.end()) {
            lineage_order_.splice(lineage_order_.begin(), lineage_order_, lit->second);
        }
    }

    // Makes `entry` the kept entry of its stream, the most recently used; replaces any prior entry for that stream and
    // subtracts its bytes first, refuses a single frame larger than the budget, and evicts the least recently used
    // entries until the total byte size is within the budget.
    void put(KeptStream entry) {
        put_with_lineage(std::move(entry), std::nullopt, nullptr, std::nullopt, std::nullopt);
    }

    // As `put()`, and attaches `lineage_content` under `lineage_ref` and `lineage_dv` inside the private side-map
    // when the entry is accepted into the table, along with any digest proof in `digest_proof`.
    void put_with_lineage(KeptStream entry, std::optional<LineageRef> lineage_ref,
                          std::shared_ptr<const LineageHeadContent> lineage_content,
                          std::optional<std::uint64_t> lineage_dv,
                          std::optional<ContentDigestProof> digest_proof = std::nullopt,
                          std::optional<KeptGenerationContent> kept_generation = std::nullopt,
                          std::optional<KeptChildRelationContent> kept_child_relation = std::nullopt) {
        if (entry.frame == nullptr) return;
        entry.fit();
        const std::size_t entry_bytes = entry.byte_size();
        const Slot        slot{entry.layout_serial, entry.stream};
        if (budget_ == 0 || entry_bytes > budget_) {
            const std::lock_guard<std::mutex> lock(mutex_);
            erase_lineage_locked(slot);
            erase_proof_locked(slot);
            if (slot.stream.kind == StreamKind::Lineage) {
                erase_versioned_lineage_generations_locked(slot.layout_serial, slot.stream.subject);
            } else if (slot.stream.kind == StreamKind::Relation) {
                erase_relation_children_locked(slot.layout_serial, slot.stream.subject, true);
            }
            if (const auto found = by_stream_.find(slot); found != by_stream_.end()) {
                forget_bytes(*found->second);
                order_.erase(found->second);
                by_stream_.erase(found);
            }
            return;
        }
        std::list<KeptStream> staged_node;
        const std::uint64_t   entry_frame_start = entry.frame->frame_start;
        staged_node.push_back(std::move(entry));
        const std::lock_guard<std::mutex> lock(mutex_);
        auto                              found = by_stream_.find(slot);
        bool                              erase_versioned_generations =
            (slot.stream.kind == StreamKind::Lineage && !lineage_ref.has_value());
        bool                              erase_versioned_children = false;
        if (found == by_stream_.end()) {
            found = by_stream_.emplace(slot, order_.end()).first;
        } else {
            if (found->second->data_version.has_value() && staged_node.front().data_version.has_value() &&
                *found->second->data_version == *staged_node.front().data_version &&
                staged_node.front().head_sequence < found->second->head_sequence) {
                return;
            }
            if (slot.stream.kind == StreamKind::Lineage) {
                const bool is_monotonic_advance =
                    lineage_ref.has_value() &&
                    staged_node.front().head_sequence == found->second->head_sequence + 1 &&
                    (!staged_node.front().data_version.has_value() ||
                     found->second->data_version == staged_node.front().data_version);
                erase_versioned_generations = !is_monotonic_advance;
            } else if (slot.stream.kind == StreamKind::Relation) {
                const bool is_monotonic_relation =
                    (!staged_node.front().relation_content_ref.has_value()
                         ? (staged_node.front().head_sequence >= found->second->head_sequence &&
                            (staged_node.front().head_sequence != found->second->head_sequence ||
                             staged_node.front().head_id == found->second->head_id))
                         : (staged_node.front().head_sequence == found->second->head_sequence + 1)) &&
                    (!staged_node.front().data_version.has_value() ||
                     found->second->data_version == staged_node.front().data_version);
                erase_versioned_children = !is_monotonic_relation;
            }
            erase_lineage_locked(slot);
            erase_proof_locked(slot);
            forget_bytes(*found->second);
            KeptStream old = std::move(*found->second);
            order_.erase(found->second);
            found->second = order_.end();
            if (old.frame != nullptr && old.frame->frame_start < entry_frame_start) {
                demote_closed_locked(std::move(old));
            }
        }
        if (erase_versioned_generations) {
            erase_versioned_lineage_generations_locked(slot.layout_serial, slot.stream.subject);
        }
        if (erase_versioned_children) {
            erase_relation_children_locked(slot.layout_serial, slot.stream.subject, true);
        }
        while (!order_.empty() && entry_bytes > budget_ - bytes_) {
            const KeptStream& last = order_.back();
            const Slot        victim_slot{last.layout_serial, last.stream};
            erase_lineage_locked(victim_slot);
            erase_proof_locked(victim_slot);
            if (victim_slot.stream.kind == StreamKind::Lineage) {
                erase_versioned_lineage_generations_locked(victim_slot.layout_serial, victim_slot.stream.subject);
            }
            forget_bytes(last);
            by_stream_.erase(victim_slot);
            order_.pop_back();
            ++evicted_;
        }
        order_.splice(order_.begin(), staged_node);
        found->second = order_.begin();
        count_bytes(*found->second);
        const bool keep_lineage =
            lineage_content != nullptr && lineage_ref.has_value() && (lineage_dv.has_value() || digest_proof.has_value());
        const bool lineage_kept =
            keep_lineage && put_lineage_locked(slot, found->second->head_sequence, found->second->head_id,
                                               std::move(*lineage_ref), std::move(lineage_content), lineage_dv);
        const bool hold_proof =
            digest_proof.has_value() &&
            (lineage_kept ||
             (found->second->has_content() && !found->second->content_data_version.has_value()));
        if (hold_proof) {
            put_proof_locked(slot, std::move(*digest_proof));
        }
        if (kept_generation.has_value()) {
            put_generation_locked(std::move(*kept_generation));
        }
        if (kept_child_relation.has_value()) {
            put_child_relation_locked(std::move(*kept_child_relation));
        }
    }

    // Puts the head content `with` carries (with its ref and data version or digest proof) beside the held entry of its
    // slot when that entry names the same head (sequence and head id); otherwise nothing.
    void attach_content(const KeptStream& with, std::optional<ContentDigestProof> digest_proof = std::nullopt) {
        if (!with.content_data_version.has_value() && !digest_proof.has_value()) return;
        std::shared_ptr<const RunHeadContent>      content      = with.head_content;
        std::optional<RunRef>                      ref          = with.content_ref;
        std::shared_ptr<const RelationHeadContent> relation     = with.relation_content;
        std::optional<RelationRef>                 relation_ref = with.relation_content_ref;
        std::optional<std::uint64_t>               dv           = with.content_data_version;
        if (ref.has_value()) {
            ref->head_id.shrink_to_fit();
            if (ref->lease_id.has_value()) ref->lease_id->shrink_to_fit();
        }
        if (relation_ref.has_value()) relation_ref->head_id.shrink_to_fit();
        const Slot                        slot{with.layout_serial, with.stream};
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto                        found = by_stream_.find(slot);
        if (found == by_stream_.end()) return;
        KeptStream& held = *found->second;
        if (held.head_sequence != with.head_sequence || held.head_id != with.head_id) return;
        forget_bytes(held);
        const auto exchange = [&] {
            held.head_content.swap(content);
            held.content_ref.swap(ref);
            held.relation_content.swap(relation);
            held.relation_content_ref.swap(relation_ref);
            held.content_data_version.swap(dv);
        };
        exchange();
        if (held.byte_size() > budget_) {
            exchange();
            count_bytes(held);
            return;
        }
        if (!held.content_data_version.has_value() && digest_proof.has_value()) {
            put_proof_locked(slot, std::move(*digest_proof));
        } else {
            erase_proof_locked(slot);
        }
        count_bytes(held);
        order_.splice(order_.begin(), order_, found->second);
        while (bytes_ > budget_ && order_.size() > 1) {
            const KeptStream& last = order_.back();
            const Slot        victim_slot{last.layout_serial, last.stream};
            erase_lineage_locked(victim_slot);
            erase_proof_locked(victim_slot);
            if (victim_slot.stream.kind == StreamKind::Lineage) {
                erase_versioned_lineage_generations_locked(victim_slot.layout_serial, victim_slot.stream.subject);
            }
            forget_bytes(last);
            by_stream_.erase(victim_slot);
            order_.pop_back();
            ++evicted_;
        }
    }

    // Attaches `content` in the private lineage content side-map when `stream` still names the same head.
    void attach_lineage_content(std::uint64_t layout_serial, StreamId stream, std::uint64_t head_sequence,
                                const std::string& head_id, LineageRef ref,
                                std::shared_ptr<const LineageHeadContent> content,
                                std::optional<std::uint64_t> data_version,
                                std::optional<ContentDigestProof> digest_proof = std::nullopt) noexcept {
        if (content == nullptr || (!data_version.has_value() && !digest_proof.has_value())) return;
        const std::lock_guard<std::mutex> lock(mutex_);
        const Slot                        slot{layout_serial, stream};
        const auto                        found = by_stream_.find(slot);
        if (found == by_stream_.end()) return;
        const KeptStream& held = *found->second;
        if (held.head_sequence != head_sequence || held.head_id != head_id) return;
        order_.splice(order_.begin(), order_, found->second);
        const bool kept = put_lineage_locked(
            slot, held.head_sequence, held.head_id, std::move(ref), std::move(content), data_version);
        if (kept && !data_version.has_value() && digest_proof.has_value()) {
            put_proof_locked(slot, std::move(*digest_proof));
        } else {
            erase_proof_locked(slot);
        }
    }

    // The key of the held entry of `stream` and its head content, when the entry names `ref`'s sequence and head id and
    // holds a content verified or written under `ref` (all fields) and under `data_version`; none otherwise.
    std::optional<KeptStream> find_content(std::uint64_t layout_serial, StreamId stream, const RunRef& ref,
                                           std::uint64_t data_version) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = by_stream_.find(Slot{layout_serial, stream});
        if (found == by_stream_.end()) return std::nullopt;
        const KeptStream& held = *found->second;
        if (held.head_sequence != ref.sequence || held.head_id != ref.head_id || held.head_content == nullptr ||
            held.content_ref != std::optional<RunRef>(ref) ||
            held.content_data_version != std::optional<std::uint64_t>(data_version)) {
            return std::nullopt;
        }
        KeptStream key;
        key.layout_serial  = held.layout_serial;
        key.stream         = held.stream;
        key.head_sequence  = held.head_sequence;
        key.head_id        = held.head_id;
        key.profile_id     = held.profile_id;
        key.index_in_frame = held.index_in_frame;
        key.head_content   = held.head_content;
        return key;
    }

    // The key of the held entry of relation stream `stream` and its head record, under the conditions of find_content
    // with the whole relation ref.
    std::optional<KeptStream> find_relation_content(std::uint64_t layout_serial, StreamId stream, const RelationRef& ref,
                                                    std::uint64_t data_version) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = by_stream_.find(Slot{layout_serial, stream});
        if (found == by_stream_.end()) return std::nullopt;
        const KeptStream& held = *found->second;
        if (held.head_sequence != ref.sequence || held.head_id != ref.head_id || held.relation_content == nullptr ||
            held.relation_content_ref != std::optional<RelationRef>(ref) ||
            held.content_data_version != std::optional<std::uint64_t>(data_version)) {
            return std::nullopt;
        }
        KeptStream key;
        key.layout_serial    = held.layout_serial;
        key.stream           = held.stream;
        key.head_sequence    = held.head_sequence;
        key.head_id          = held.head_id;
        key.profile_id       = held.profile_id;
        key.index_in_frame   = held.index_in_frame;
        key.relation_content = held.relation_content;
        return key;
    }

    // The key of the held entry of lineage stream `stream` and its head record, under the conditions of
    // find_relation_content with the whole lineage ref.
    std::optional<std::pair<KeptStream, std::shared_ptr<const LineageHeadContent>>> find_lineage_content(
        std::uint64_t layout_serial, StreamId stream, const LineageRef& ref, std::uint64_t data_version) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        const Slot                        slot{layout_serial, stream};
        const auto                        found  = by_stream_.find(slot);
        const auto                        lfound = lineage_by_stream_.find(slot);
        if (found == by_stream_.end() || lfound == lineage_by_stream_.end()) return std::nullopt;
        const KeptStream&         held = *found->second;
        const KeptLineageContent& lc   = *lfound->second;
        if (held.head_sequence != ref.sequence || held.head_id != ref.head_id ||
            lc.head_sequence != ref.sequence || lc.head_id != ref.head_id || lc.content == nullptr ||
            lc.ref != ref || lc.data_version != std::optional<std::uint64_t>(data_version)) {
            return std::nullopt;
        }
        return std::pair{content_key_of(held), lc.content};
    }

    // Proof-backed lookups for stores without a data version (`!layout.has_data_version()`).
    std::optional<std::pair<KeptStream, ContentDigestProof>> find_content_with_proof(
        std::uint64_t layout_serial, StreamId stream, const RunRef& ref) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        const Slot                        slot{layout_serial, stream};
        const auto                        found  = by_stream_.find(slot);
        const auto                        pfound = digest_proofs_.find(slot);
        if (found == by_stream_.end() || pfound == digest_proofs_.end()) return std::nullopt;
        const KeptStream& held = *found->second;
        if (held.head_sequence != ref.sequence || held.head_id != ref.head_id || held.head_content == nullptr ||
            held.content_ref != std::optional<RunRef>(ref) || held.content_data_version.has_value() ||
            pfound->second.head_sequence != ref.sequence || pfound->second.head_id != ref.head_id) {
            return std::nullopt;
        }
        KeptStream key     = content_key_of(held);
        key.frame          = held.frame;
        key.frame_digests  = held.frame_digests;
        key.head_content   = held.head_content;
        return std::pair{std::move(key), pfound->second};
    }

    std::optional<std::pair<KeptStream, ContentDigestProof>> find_relation_content_with_proof(
        std::uint64_t layout_serial, StreamId stream, const RelationRef& ref) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        const Slot                        slot{layout_serial, stream};
        const auto                        found  = by_stream_.find(slot);
        const auto                        pfound = digest_proofs_.find(slot);
        if (found == by_stream_.end() || pfound == digest_proofs_.end()) return std::nullopt;
        const KeptStream& held = *found->second;
        if (held.head_sequence != ref.sequence || held.head_id != ref.head_id || held.relation_content == nullptr ||
            held.relation_content_ref != std::optional<RelationRef>(ref) || held.content_data_version.has_value() ||
            pfound->second.head_sequence != ref.sequence || pfound->second.head_id != ref.head_id) {
            return std::nullopt;
        }
        KeptStream key       = content_key_of(held);
        key.frame            = held.frame;
        key.frame_digests    = held.frame_digests;
        key.relation_content = held.relation_content;
        return std::pair{std::move(key), pfound->second};
    }

    std::optional<std::tuple<KeptStream, std::shared_ptr<const LineageHeadContent>, ContentDigestProof>>
    find_lineage_content_with_proof(std::uint64_t layout_serial, StreamId stream, const LineageRef& ref) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        const Slot                        slot{layout_serial, stream};
        const auto                        found  = by_stream_.find(slot);
        const auto                        lfound = lineage_by_stream_.find(slot);
        const auto                        pfound = digest_proofs_.find(slot);
        if (found == by_stream_.end() || lfound == lineage_by_stream_.end() || pfound == digest_proofs_.end()) {
            return std::nullopt;
        }
        const KeptStream&         held = *found->second;
        const KeptLineageContent& lc   = *lfound->second;
        if (held.head_sequence != ref.sequence || held.head_id != ref.head_id ||
            lc.head_sequence != ref.sequence || lc.head_id != ref.head_id || lc.content == nullptr ||
            lc.ref != ref || lc.data_version.has_value() ||
            pfound->second.head_sequence != ref.sequence || pfound->second.head_id != ref.head_id) {
            return std::nullopt;
        }
        KeptStream key    = content_key_of(held);
        key.frame         = held.frame;
        key.frame_digests = held.frame_digests;
        return std::tuple{std::move(key), lc.content, pfound->second};
    }

    std::shared_ptr<const ProgramRunGeneration> find_generation_versioned(
        std::uint64_t layout_serial, std::uint64_t lineage_ordinal, const LineageRef& ref,
        std::uint64_t generation_ordinal, std::uint64_t segment_sequence, std::uint64_t data_version) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const Slot                        slot{layout_serial, StreamId{StreamKind::Lineage, lineage_ordinal}};
        const auto                        sfound = by_stream_.find(slot);
        const auto                        lfound = lineage_by_stream_.find(slot);
        if (sfound == by_stream_.end() || lfound == lineage_by_stream_.end()) return nullptr;
        const KeptStream&         held = *sfound->second;
        const KeptLineageContent& lc   = *lfound->second;
        if (held.head_sequence != ref.sequence || held.head_id != ref.head_id ||
            lc.head_sequence != ref.sequence || lc.head_id != ref.head_id || lc.ref != ref ||
            lc.data_version != std::optional<std::uint64_t>(data_version)) {
            return nullptr;
        }
        const auto found =
            generation_by_key_.find(GenerationKey{layout_serial, lineage_ordinal, generation_ordinal});
        if (found == generation_by_key_.end()) return nullptr;
        const KeptGenerationContent& entry = *found->second;
        if (entry.segment_sequence != segment_sequence || entry.generation == nullptr ||
            entry.data_version != std::optional<std::uint64_t>(data_version) ||
            (segment_sequence == ref.sequence && entry.head_id != ref.head_id)) {
            return nullptr;
        }
        generation_order_.splice(generation_order_.begin(), generation_order_, found->second);
        return entry.generation;
    }

    std::optional<KeptGenerationContent> find_generation_with_proof(
        std::uint64_t layout_serial, std::uint64_t lineage_ordinal, std::uint64_t generation_ordinal,
        std::uint64_t segment_sequence) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found =
            generation_by_key_.find(GenerationKey{layout_serial, lineage_ordinal, generation_ordinal});
        if (found == generation_by_key_.end()) return std::nullopt;
        const KeptGenerationContent& entry = *found->second;
        if (entry.segment_sequence != segment_sequence || entry.generation == nullptr ||
            entry.data_version.has_value() || !entry.digest_proof.has_value()) {
            return std::nullopt;
        }
        generation_order_.splice(generation_order_.begin(), generation_order_, found->second);
        return entry;
    }

    void attach_child_relation(KeptChildRelationContent entry) noexcept {
        if (!entry.data_version.has_value() || entry.row == nullptr) return;
        const std::lock_guard<std::mutex> lock(mutex_);
        put_child_relation_locked(std::move(entry));
    }

    std::shared_ptr<const ProgramChildRelation> find_child_relation_versioned(
        std::uint64_t layout_serial, std::uint64_t parent_ordinal, const RelationRef& ref, std::uint64_t child_ordinal,
        std::uint64_t segment_sequence, std::uint64_t data_version) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = child_relation_by_key_.find(ChildRelationKey{layout_serial, parent_ordinal, child_ordinal});
        if (found == child_relation_by_key_.end()) return nullptr;
        const KeptChildRelationContent& entry = *found->second;
        if (entry.segment_sequence != segment_sequence || entry.row == nullptr ||
            entry.data_version != std::optional<std::uint64_t>(data_version) ||
            (segment_sequence == ref.sequence && entry.head_id != ref.head_id)) {
            return nullptr;
        }
        child_relation_order_.splice(child_relation_order_.begin(), child_relation_order_, found->second);
        return entry.row;
    }

    // Removes the kept entry of `stream` on `layout_serial`, if one is held, and counts it as released.
    void release(std::uint64_t layout_serial, StreamId stream) noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        const Slot                        slot{layout_serial, stream};
        erase_lineage_locked(slot);
        erase_proof_locked(slot);
        if (stream.kind == StreamKind::Lineage) {
            for (auto it = generation_by_key_.lower_bound(GenerationKey{layout_serial, stream.subject, 0});
                 it != generation_by_key_.end() && it->first.layout_serial == layout_serial &&
                 it->first.lineage_ordinal == stream.subject;) {
                generation_bytes_ -= it->second->bytes;
                generation_order_.erase(it->second);
                it = generation_by_key_.erase(it);
            }
        } else if (stream.kind == StreamKind::Relation) {
            erase_relation_children_locked(layout_serial, stream.subject, false);
        }
        for (auto it = closed_by_frame_.lower_bound(ClosedFrameKey{layout_serial, stream, 0, 0});
             it != closed_by_frame_.end() && it->first.layout_serial == layout_serial &&
             it->first.stream == stream;) {
            closed_bytes_ -= it->second->bytes;
            closed_order_.erase(it->second);
            it = closed_by_frame_.erase(it);
        }
        const auto found = by_stream_.find(slot);
        if (found == by_stream_.end()) return;
        forget_bytes(*found->second);
        order_.erase(found->second);
        by_stream_.erase(found);
        ++released_;
    }

    void clear() noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        by_stream_.clear();
        order_.clear();
        bytes_           = 0;
        content_streams_ = 0;
        content_bytes_   = 0;
        closed_by_frame_.clear();
        closed_order_.clear();
        closed_bytes_ = 0;
        lineage_by_stream_.clear();
        lineage_order_.clear();
        lineage_bytes_ = 0;
        generation_by_key_.clear();
        generation_order_.clear();
        generation_bytes_ = 0;
        child_relation_by_key_.clear();
        child_relation_order_.clear();
        child_relation_bytes_ = 0;
        digest_proofs_.clear();
    }

    TableStats stats() const noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        return TableStats{order_.size(), bytes_, evicted_, released_, content_streams_, content_bytes_};
    }

    std::vector<KeptStream> list() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return std::vector<KeptStream>(order_.begin(), order_.end());
    }

private:
    static KeptStream content_key_of(const KeptStream& held) {
        KeptStream key;
        key.layout_serial  = held.layout_serial;
        key.stream         = held.stream;
        key.head_sequence  = held.head_sequence;
        key.head_id        = held.head_id;
        key.profile_id     = held.profile_id;
        key.index_in_frame = held.index_in_frame;
        return key;
    }

    void erase_proof_locked(const Slot& slot) noexcept { digest_proofs_.erase(slot); }

    void put_proof_locked(const Slot& slot, ContentDigestProof proof) noexcept {
        try {
            proof.fit();
            digest_proofs_.insert_or_assign(slot, std::move(proof));
        } catch (...) {
            erase_proof_locked(slot);
        }
    }

    static bool same_key(const KeptStream& lhs, const KeptStream& rhs) noexcept {
        return lhs.head_sequence == rhs.head_sequence && lhs.head_id == rhs.head_id &&
               lhs.profile_id == rhs.profile_id && lhs.index_in_frame == rhs.index_in_frame;
    }

    // The table's totals with `entry` held (count) or no longer held (forget); the caller holds the lock.
    void count_bytes(const KeptStream& entry) noexcept {
        bytes_ += entry.byte_size();
        if (entry.has_content()) {
            ++content_streams_;
            content_bytes_ += entry.content_byte_size();
        }
    }
    void forget_bytes(const KeptStream& entry) noexcept {
        bytes_ -= entry.byte_size();
        if (entry.has_content()) {
            --content_streams_;
            content_bytes_ -= entry.content_byte_size();
        }
    }

    [[nodiscard]] static std::size_t closed_entry_bytes(const ClosedEntry& entry) noexcept {
        std::size_t bytes = sizeof(ClosedEntry) +
                            entry.frame_digests.capacity() * sizeof(record_v3::FrameSegmentDigest);
        for (const record_v3::FrameSegmentDigest& digest : entry.frame_digests) {
            bytes += KeptStream::heap_bytes_of(digest.digest);
        }
        return bytes + (entry.frame != nullptr ? entry.frame->byte_size() : 0);
    }

    // Best-effort closed-frame demotion under `mutex_`. Never mutates active-head stats/order and never throws.
    void demote_closed_locked(KeptStream&& old) noexcept {
        if (closed_budget_ == 0 || old.frame == nullptr) return;
        try {
            ClosedEntry ce;
            ce.key           = ClosedFrameKey{old.layout_serial, old.stream, old.frame->frame_start, old.profile_id};
            ce.frame         = std::move(old.frame);
            ce.frame_digests = std::move(old.frame_digests);
            ce.frame_digests.shrink_to_fit();
            for (record_v3::FrameSegmentDigest& digest : ce.frame_digests) {
                digest.digest.shrink_to_fit();
            }
            ce.data_version = old.data_version;
            ce.bytes        = closed_entry_bytes(ce);
            if (ce.bytes > closed_budget_) return;

            if (const auto existing = closed_by_frame_.find(ce.key); existing != closed_by_frame_.end()) {
                closed_bytes_ -= existing->second->bytes;
                closed_order_.erase(existing->second);
                closed_by_frame_.erase(existing);
            }
            while (!closed_order_.empty() && ce.bytes > closed_budget_ - closed_bytes_) {
                const ClosedEntry& victim = closed_order_.back();
                closed_bytes_ -= victim.bytes;
                closed_by_frame_.erase(victim.key);
                closed_order_.pop_back();
            }
            std::list<ClosedEntry> staged;
            staged.push_back(std::move(ce));
            auto [it, inserted] = closed_by_frame_.emplace(staged.front().key, closed_order_.end());
            (void)inserted;
            closed_order_.splice(closed_order_.begin(), staged);
            it->second = closed_order_.begin();
            closed_bytes_ += it->second->bytes;
        } catch (...) {
        }
    }

    [[nodiscard]] static std::size_t lineage_entry_bytes(const KeptLineageContent& entry) noexcept {
        std::size_t bytes = sizeof(KeptLineageContent) +
                            KeptStream::heap_bytes_of(entry.head_id) +
                            KeptStream::heap_bytes_of(entry.ref.head_id);
        if (entry.content != nullptr) {
            bytes += sizeof(LineageHeadContent) + entry.content->text_bytes;
        }
        return bytes;
    }

    void erase_lineage_locked(const Slot& slot) noexcept {
        const auto it = lineage_by_stream_.find(slot);
        if (it == lineage_by_stream_.end()) return;
        lineage_bytes_ -= it->second->bytes;
        lineage_order_.erase(it->second);
        lineage_by_stream_.erase(it);
    }

    bool put_lineage_locked(Slot slot, std::uint64_t head_sequence, std::string head_id, LineageRef ref,
                            std::shared_ptr<const LineageHeadContent> content,
                            std::optional<std::uint64_t> data_version) noexcept {
        if (lineage_content_budget_ == 0 || content == nullptr) {
            erase_lineage_locked(slot);
            return false;
        }
        try {
            head_id.shrink_to_fit();
            ref.head_id.shrink_to_fit();
            KeptLineageContent entry;
            entry.slot          = slot;
            entry.head_sequence = head_sequence;
            entry.head_id       = std::move(head_id);
            entry.content       = std::move(content);
            entry.ref           = std::move(ref);
            entry.data_version  = data_version;
            entry.bytes         = lineage_entry_bytes(entry);
            erase_lineage_locked(slot);
            if (entry.bytes > lineage_content_budget_) return false;
            while (!lineage_order_.empty() && entry.bytes > lineage_content_budget_ - lineage_bytes_) {
                const KeptLineageContent& victim = lineage_order_.back();
                erase_proof_locked(victim.slot);
                lineage_bytes_ -= victim.bytes;
                lineage_by_stream_.erase(victim.slot);
                lineage_order_.pop_back();
            }
            std::list<KeptLineageContent> staged;
            staged.push_back(std::move(entry));
            auto [it, inserted] = lineage_by_stream_.emplace(slot, lineage_order_.end());
            (void)inserted;
            lineage_order_.splice(lineage_order_.begin(), staged);
            it->second = lineage_order_.begin();
            lineage_bytes_ += it->second->bytes;
            return true;
        } catch (...) {
            return false;
        }
    }

    [[nodiscard]] static std::size_t generation_entry_bytes(const KeptGenerationContent& entry) noexcept {
        std::size_t bytes = sizeof(KeptGenerationContent) + KeptStream::heap_bytes_of(entry.head_id) +
                            entry.frame_digests.capacity() * sizeof(record_v3::FrameSegmentDigest);
        for (const record_v3::FrameSegmentDigest& digest : entry.frame_digests) {
            bytes += KeptStream::heap_bytes_of(digest.digest);
        }
        if (entry.digest_proof.has_value()) {
            bytes += KeptStream::heap_bytes_of(entry.digest_proof->head_id);
            if (entry.digest_proof->target_peers.has_value()) {
                bytes += KeptStream::heap_bytes_of(*entry.digest_proof->target_peers);
            }
            bytes += entry.digest_proof->peer_frame_digests.capacity() *
                     sizeof(std::pair<record_v3::SegmentKey, std::string>);
            for (const auto& [k, d] : entry.digest_proof->peer_frame_digests) {
                (void)k;
                bytes += KeptStream::heap_bytes_of(d);
            }
        }
        if (entry.generation != nullptr) {
            bytes += sizeof(ProgramRunGeneration) + entry.text_bytes;
        }
        return bytes;
    }

    void erase_generation_locked(const GenerationKey& key) noexcept {
        const auto it = generation_by_key_.find(key);
        if (it == generation_by_key_.end()) return;
        generation_bytes_ -= it->second->bytes;
        generation_order_.erase(it->second);
        generation_by_key_.erase(it);
    }

    void erase_versioned_lineage_generations_locked(std::uint64_t layout_serial,
                                                    std::uint64_t lineage_ordinal) noexcept {
        for (auto it = generation_by_key_.lower_bound(GenerationKey{layout_serial, lineage_ordinal, 0});
             it != generation_by_key_.end() && it->first.layout_serial == layout_serial &&
             it->first.lineage_ordinal == lineage_ordinal;) {
            if (it->second->data_version.has_value()) {
                generation_bytes_ -= it->second->bytes;
                generation_order_.erase(it->second);
                it = generation_by_key_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void put_generation_locked(KeptGenerationContent entry) noexcept {
        if (generation_content_budget_ == 0 || entry.generation == nullptr) return;
        if (!entry.data_version.has_value() && !entry.digest_proof.has_value()) return;
        try {
            entry.head_id.shrink_to_fit();
            entry.frame_digests.shrink_to_fit();
            for (record_v3::FrameSegmentDigest& d : entry.frame_digests) d.digest.shrink_to_fit();
            if (entry.digest_proof.has_value()) entry.digest_proof->fit();
            entry.bytes = generation_entry_bytes(entry);
            erase_generation_locked(entry.key);
            if (entry.bytes > generation_content_budget_) return;
            while (!generation_order_.empty() && entry.bytes > generation_content_budget_ - generation_bytes_) {
                const KeptGenerationContent& victim = generation_order_.back();
                generation_bytes_ -= victim.bytes;
                generation_by_key_.erase(victim.key);
                generation_order_.pop_back();
            }
            std::list<KeptGenerationContent> staged;
            staged.push_back(std::move(entry));
            auto [it, inserted] = generation_by_key_.emplace(staged.front().key, generation_order_.end());
            (void)inserted;
            generation_order_.splice(generation_order_.begin(), staged);
            it->second = generation_order_.begin();
            generation_bytes_ += it->second->bytes;
        } catch (...) {
        }
    }

    [[nodiscard]] static std::size_t child_relation_entry_bytes(const KeptChildRelationContent& entry) noexcept {
        std::size_t bytes = sizeof(KeptChildRelationContent) + KeptStream::heap_bytes_of(entry.head_id);
        if (entry.row != nullptr) {
            bytes += sizeof(ProgramChildRelation) + entry.text_bytes;
        }
        return bytes;
    }

    void erase_child_relation_locked(const ChildRelationKey& key) noexcept {
        const auto it = child_relation_by_key_.find(key);
        if (it == child_relation_by_key_.end()) return;
        child_relation_bytes_ -= it->second->bytes;
        child_relation_order_.erase(it->second);
        child_relation_by_key_.erase(it);
    }

    void erase_relation_children_locked(std::uint64_t layout_serial, std::uint64_t parent_ordinal,
                                        bool versioned_only) noexcept {
        if (child_relation_by_key_.empty()) return;
        for (auto it = child_relation_by_key_.lower_bound(ChildRelationKey{layout_serial, parent_ordinal, 0});
             it != child_relation_by_key_.end() && it->first.layout_serial == layout_serial &&
             it->first.parent_ordinal == parent_ordinal;) {
            if (!versioned_only || it->second->data_version.has_value()) {
                child_relation_bytes_ -= it->second->bytes;
                child_relation_order_.erase(it->second);
                it = child_relation_by_key_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void put_child_relation_locked(KeptChildRelationContent entry) noexcept {
        if (child_relation_budget_ == 0 || entry.row == nullptr || !entry.data_version.has_value()) return;
        try {
            entry.head_id.shrink_to_fit();
            entry.bytes = child_relation_entry_bytes(entry);
            erase_child_relation_locked(entry.key);
            if (entry.bytes > child_relation_budget_) return;
            while (!child_relation_order_.empty() &&
                   entry.bytes > child_relation_budget_ - child_relation_bytes_) {
                const KeptChildRelationContent& victim = child_relation_order_.back();
                child_relation_bytes_ -= victim.bytes;
                child_relation_by_key_.erase(victim.key);
                child_relation_order_.pop_back();
            }
            std::list<KeptChildRelationContent> staged;
            staged.push_back(std::move(entry));
            auto [it, inserted] = child_relation_by_key_.emplace(staged.front().key, child_relation_order_.end());
            (void)inserted;
            child_relation_order_.splice(child_relation_order_.begin(), staged);
            it->second = child_relation_order_.begin();
            child_relation_bytes_ += it->second->bytes;
        } catch (...) {
        }
    }

    std::size_t                                                                    budget_ = 0;
    std::size_t                                                                    closed_budget_ = 0;
    std::size_t                                                                    lineage_content_budget_ = 0;
    std::size_t                                                                    generation_content_budget_ = 0;
    std::size_t                                                                    child_relation_budget_ = 0;
    mutable std::mutex                                                             mutex_;
    std::list<KeptStream>                                                          order_;  // most recently used first
    std::atomic<bool>                                                              fail_next_map_alloc_{false};
    std::map<Slot, std::list<KeptStream>::iterator, std::less<Slot>, KeptMapAllocator<MapValue>> by_stream_;
    std::list<ClosedEntry>                                                         closed_order_;
    std::map<ClosedFrameKey, std::list<ClosedEntry>::iterator>                     closed_by_frame_;
    std::size_t                                                                    closed_bytes_ = 0;
    std::list<KeptLineageContent>                                                  lineage_order_;
    std::map<Slot, std::list<KeptLineageContent>::iterator>                        lineage_by_stream_;
    std::list<KeptGenerationContent>                                               generation_order_;
    std::map<GenerationKey, std::list<KeptGenerationContent>::iterator>            generation_by_key_;
    std::list<KeptChildRelationContent>                                            child_relation_order_;
    std::map<ChildRelationKey, std::list<KeptChildRelationContent>::iterator>      child_relation_by_key_;
    std::map<Slot, ContentDigestProof>                                             digest_proofs_;
    std::size_t                                                                    lineage_bytes_ = 0;
    std::size_t                                                                    generation_bytes_ = 0;
    std::size_t                                                                    child_relation_bytes_ = 0;
    std::size_t                                                                    bytes_ = 0;
    std::uint64_t                                                                  evicted_ = 0;
    std::uint64_t                                                                  released_ = 0;
    std::size_t                                                                    content_streams_ = 0;
    std::size_t                                                                    content_bytes_ = 0;
};

std::vector<std::uint64_t> expected_frame_sequences(const SegmentKey& head, const SegmentHeader& header,
                                                    std::uint64_t first_sequence = 1) {
    const std::uint64_t        frame_start = head.sequence - header.index_in_frame;
    std::vector<std::uint64_t> seqs;
    seqs.reserve(static_cast<std::size_t>(header.index_in_frame) + (frame_start != first_sequence ? 2U : 1U));
    if (frame_start != first_sequence) {
        seqs.push_back(first_sequence);
    }
    for (std::uint64_t seq = frame_start; seq <= head.sequence; ++seq) {
        seqs.push_back(seq);
    }
    return seqs;
}

bool digests_cover_prefix(const std::vector<FrameSegmentDigest>& digests,
                          const std::vector<std::uint64_t>&      expected) noexcept {
    if (digests.size() < expected.size()) {
        return false;
    }
    for (std::size_t i = 0; i < expected.size(); ++i) {
        if (digests[i].sequence != expected[i] || digests[i].digest.empty()) {
            return false;
        }
    }
    return true;
}

bool digests_cover_sequences(const std::vector<FrameSegmentDigest>& digests,
                             const std::vector<std::uint64_t>&      expected) noexcept {
    return digests.size() == expected.size() && digests_cover_prefix(digests, expected);
}

std::uint64_t expected_stream_first_sequence_for_kept(const V3LayoutSource& layout,
                                                        StreamId              id,
                                                        bool                  from_v2,
                                                        std::uint64_t         ref_sequence,
                                                        std::uint64_t         observed_first_sequence) {
    if (from_v2) {
        return layout.first_sequence(id.kind, id.subject).value_or(1);
    }
    if (observed_first_sequence == 1) {
        return 1;
    }
    if (id.kind != StreamKind::Run && id.kind != StreamKind::Relation) {
        return 1;
    }
    const auto reenc = layout.reencoded_stream_info(id);
    if (reenc && reenc->head_sequence == ref_sequence &&
        (id.kind != StreamKind::Relation || !reenc->initial_sequence.has_value()) &&
        reenc->initial_sequence.value_or(reenc->head_sequence) == observed_first_sequence) {
        return observed_first_sequence;
    }
    return 1;
}

inline std::optional<std::uint64_t> effective_data_version(const V3LayoutSource& layout) {
    return layout.has_external_writers() ? layout.data_version() : layout.local_invalidation_version();
}

// What a write or a read asks for the frame of a stream's head: the table, keyed by the ref snapshot carried by the read.
class CodecKept final : public KeptFrames {
public:
    CodecKept(const V3LayoutSource& layout, KeptTable& table, ScopeCounters& counters, bool mutate_table = true,
              std::optional<StreamId> target_stream = std::nullopt,
              std::optional<RefHead> target_ref = std::nullopt, PendingKeepBatch* pending_keeps = nullptr,
              std::optional<std::optional<std::uint64_t>> preloaded_data_version = std::nullopt,
              const BatchKeptOverlay* batch_kept = nullptr, bool keep_head_content = false)
        : layout_(layout),
          table_(table),
          counters_(counters),
          mutate_table_(mutate_table),
          target_stream_(target_stream),
          target_ref_(std::move(target_ref)),
          pending_keeps_(pending_keeps),
          data_version_known_(preloaded_data_version.has_value()),
          data_version_(preloaded_data_version.value_or(std::nullopt)),
          batch_kept_(batch_kept),
          keep_head_content_(keep_head_content) {}

    [[nodiscard]] bool uses_data_version() const noexcept {
        return (layout_.has_external_writers() || keep_head_content_) && layout_.has_data_version();
    }

    std::shared_ptr<const CheckedFrame> find(const SegmentKey& head, const SegmentHeader& header) const override {
        return find_verified(head, header, nullptr, nullptr, nullptr, nullptr);
    }

    std::shared_ptr<const CheckedFrame> find_verified(
        const SegmentKey&                head,
        const SegmentHeader&             header,
        const Segment*                   stored_head,
        SegmentSource*                   source,
        std::vector<StoredSegment>*      prefetched_out      = nullptr,
        std::vector<FrameSegmentDigest>* matched_digests_out = nullptr) const override {
        const bool active = layout_.serial() != 0 && table_.budget() != 0;
        // Other writers (or in-memory keep_head_content with invalidation data_version) use data_version to detect
        // non-monotonic mutations. External writers without data_version verify dependency segment digests on each use.
        const bool versioned = uses_data_version();
        std::optional<std::uint64_t> cur_dv;
        if (active && versioned) {
            cur_dv = current_data_version();
        }
        std::optional<KeptStream> held;
        KeptStream                want;
        if (active) {
            const std::optional<RefHead>& ref = ref_for_stream(head.kind, head.subject);
            if (ref && ref->sequence == head.sequence) {
                want = want_of(head, header, *ref);
                if (batch_kept_ != nullptr) {
                    const auto overlay = batch_kept_->find(layout_.serial(), StreamId{head.kind, head.subject});
                    if (overlay.state == BatchKeptOverlay::LookupState::Released) {
                        counters_.cold.fetch_add(1, std::memory_order_relaxed);
                        return nullptr;
                    }
                    if (overlay.state == BatchKeptOverlay::LookupState::Present) {
                        const KeptStream* const entry = overlay.entry;
                        const std::uint64_t first_seq = expected_stream_first_sequence_for_kept(
                            layout_, StreamId{head.kind, head.subject}, ref->from_v2, ref->sequence,
                            (entry != nullptr && entry->frame != nullptr) ? entry->frame->first_sequence : 1);
                        const bool stored_matches =
                            stored_head == nullptr ||
                            (entry != nullptr && !entry->frame_digests.empty() &&
                             entry->frame_digests.back().sequence == head.sequence &&
                             segment_digest(*stored_head) == entry->frame_digests.back().digest);
                        if (entry != nullptr && entry->head_sequence == want.head_sequence &&
                            entry->head_id == want.head_id && entry->profile_id == want.profile_id &&
                            entry->index_in_frame == want.index_in_frame && entry->frame != nullptr &&
                            entry->frame->first_sequence == first_seq &&
                            frame_covers_head(*entry->frame, head, header) &&
                            (!layout_.has_external_writers() ||
                             digests_cover_sequences(entry->frame_digests,
                                                     expected_frame_sequences(head, header, first_seq))) &&
                            stored_matches) {
                            if (matched_digests_out != nullptr) *matched_digests_out = entry->frame_digests;
                            counters_.kept.fetch_add(1, std::memory_order_relaxed);
                            return entry->frame;
                        }
                        counters_.cold.fetch_add(1, std::memory_order_relaxed);
                        return nullptr;
                    }
                }
                held = table_.peek_entry(want);
                if (held) {
                    const std::uint64_t first_seq = expected_stream_first_sequence_for_kept(
                        layout_, StreamId{head.kind, head.subject}, ref->from_v2, ref->sequence,
                        (held->frame != nullptr) ? held->frame->first_sequence : 1);
                    if (held->frame == nullptr || held->frame->first_sequence != first_seq ||
                        !frame_covers_head(*held->frame, head, header)) {
                        held.reset();
                    } else {
                        auto accepted = verify_and_accept_frame(
                            head, header, stored_head, source, held->frame, held->frame_digests, held->data_version,
                            cur_dv, versioned, false, first_seq, prefetched_out, matched_digests_out, nullptr);
                        if (accepted && mutate_table_) {
                            want.data_version = cur_dv;
                            if (pending_keeps_ != nullptr) {
                                pending_keeps_->ops.push_back(PendingKeepOp{PendingKeepOp::Kind::Touch, want});
                            } else {
                                table_.touch(want);
                            }
                        }
                        return accepted;
                    }
                }
            }
        }
        counters_.cold.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }

    std::shared_ptr<const CheckedFrame> find_verified_scope(
        const SegmentKey&                target,
        const SegmentHeader&             header,
        const Segment*                   stored_target,
        SegmentSource*                   source,
        std::vector<StoredSegment>*      prefetched_out      = nullptr,
        std::vector<FrameSegmentDigest>* matched_digests_out = nullptr) const override {
        const bool active = layout_.serial() != 0 && table_.budget() != 0;
        if (!active || target.sequence == 0 || header.index_in_frame >= target.sequence) {
            counters_.cold.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        const std::optional<RefHead>& ref = ref_for_stream(target.kind, target.subject);
        if (ref && ref->sequence == target.sequence) {
            return find_verified(target, header, stored_target, source, prefetched_out, matched_digests_out);
        }
        const StreamId stream{target.kind, target.subject};
        if (batch_kept_ != nullptr) {
            const auto overlay = batch_kept_->find(layout_.serial(), stream);
            if (overlay.state == BatchKeptOverlay::LookupState::Released) {
                counters_.cold.fetch_add(1, std::memory_order_relaxed);
                return nullptr;
            }
            if (overlay.state == BatchKeptOverlay::LookupState::Present) {
                const KeptStream* const entry = overlay.entry;
                if (!ref || entry == nullptr || entry->head_sequence != ref->sequence ||
                    entry->head_id != ref->head_id) {
                    counters_.cold.fetch_add(1, std::memory_order_relaxed);
                    return nullptr;
                }
                const std::uint64_t first_seq = expected_stream_first_sequence_for_kept(
                    layout_, stream, ref->from_v2, ref->sequence,
                    (entry != nullptr && entry->frame != nullptr) ? entry->frame->first_sequence : 1);
                if (entry->profile_id == header.profile_id && entry->frame != nullptr &&
                    entry->frame->first_sequence == first_seq &&
                    frame_covers_scope(*entry->frame, target, header)) {
                    const std::vector<std::uint64_t> expected =
                        expected_frame_sequences(target, header, first_seq);
                    const bool stored_matches =
                        stored_target == nullptr || !layout_.has_external_writers() ||
                        (!expected.empty() && expected.size() <= entry->frame_digests.size() &&
                         entry->frame_digests[expected.size() - 1U].sequence == target.sequence &&
                         segment_digest(*stored_target) == entry->frame_digests[expected.size() - 1U].digest);
                    if (stored_matches && (!layout_.has_external_writers() ||
                                           digests_cover_prefix(entry->frame_digests, expected))) {
                        if (matched_digests_out != nullptr) {
                            if (expected.size() < entry->frame_digests.size()) {
                                matched_digests_out->assign(
                                    entry->frame_digests.begin(),
                                    entry->frame_digests.begin() + static_cast<std::ptrdiff_t>(expected.size()));
                            } else {
                                *matched_digests_out = entry->frame_digests;
                            }
                        }
                        counters_.kept.fetch_add(1, std::memory_order_relaxed);
                        return entry->frame;
                    }
                }
                // Target may live in a previously closed restart frame held in `table_`.
                const bool                         versioned = uses_data_version();
                const std::optional<std::uint64_t> cur_dv    = versioned ? current_data_version() : std::nullopt;
                const std::uint64_t                frame_start = frame_start_sequence(target.sequence, header.index_in_frame);
                const ClosedFrameKey               closed_key{layout_.serial(), stream, frame_start, header.profile_id};
                const auto                         closed = table_.peek_closed(closed_key);
                if (!closed || closed->frame == nullptr || closed->frame->first_sequence != first_seq ||
                    !frame_covers_scope(*closed->frame, target, header)) {
                    counters_.cold.fetch_add(1, std::memory_order_relaxed);
                    return nullptr;
                }
                bool verified_all_digests = false;
                auto accepted             = verify_and_accept_frame(
                    target, header, stored_target, source, closed->frame, closed->frame_digests, closed->data_version,
                    cur_dv, versioned, true, first_seq, prefetched_out, matched_digests_out, &verified_all_digests);
                if (accepted && mutate_table_) {
                    const std::optional<std::uint64_t> touch_dv = verified_all_digests ? cur_dv : std::nullopt;
                    if (pending_keeps_ != nullptr) {
                        PendingKeepOp op;
                        op.kind                = PendingKeepOp::Kind::TouchClosed;
                        op.closed_key          = closed_key;
                        op.closed_data_version = touch_dv;
                        pending_keeps_->ops.push_back(std::move(op));
                    } else {
                        table_.touch_closed(closed_key, touch_dv);
                    }
                }
                return accepted;
            }
        }
        const auto active_entry = table_.peek_stream_entry(layout_.serial(), stream);
        if (!ref || !active_entry || active_entry->head_sequence != ref->sequence ||
            active_entry->head_id != ref->head_id) {
            counters_.cold.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        const std::uint64_t first_seq = expected_stream_first_sequence_for_kept(
            layout_, stream, ref->from_v2, ref->sequence,
            (active_entry->frame != nullptr) ? active_entry->frame->first_sequence : 1);
        const bool                         versioned = uses_data_version();
        const std::optional<std::uint64_t> cur_dv    = versioned ? current_data_version() : std::nullopt;

        // Check active entry first for an earlier segment inside the currently open restart frame.
        if (active_entry->profile_id == header.profile_id && active_entry->frame != nullptr &&
            active_entry->frame->first_sequence == first_seq &&
            frame_covers_scope(*active_entry->frame, target, header)) {
            return verify_and_accept_frame(
                target, header, stored_target, source, active_entry->frame, active_entry->frame_digests,
                active_entry->data_version, cur_dv, versioned, true, first_seq, prefetched_out, matched_digests_out,
                nullptr);
        }

        const std::uint64_t frame_start = frame_start_sequence(target.sequence, header.index_in_frame);
        const ClosedFrameKey closed_key{layout_.serial(), stream, frame_start, header.profile_id};
        const auto           closed = table_.peek_closed(closed_key);
        if (!closed || closed->frame == nullptr || closed->frame->first_sequence != first_seq ||
            !frame_covers_scope(*closed->frame, target, header)) {
            counters_.cold.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        bool verified_all_digests = false;
        auto accepted             = verify_and_accept_frame(
            target, header, stored_target, source, closed->frame, closed->frame_digests, closed->data_version,
            cur_dv, versioned, true, first_seq, prefetched_out, matched_digests_out, &verified_all_digests);
        if (accepted && mutate_table_) {
            const std::optional<std::uint64_t> touch_dv = verified_all_digests ? cur_dv : std::nullopt;
            if (pending_keeps_ != nullptr) {
                PendingKeepOp op;
                op.kind                = PendingKeepOp::Kind::TouchClosed;
                op.closed_key          = closed_key;
                op.closed_data_version = touch_dv;
                pending_keeps_->ops.push_back(std::move(op));
            } else {
                table_.touch_closed(closed_key, touch_dv);
            }
        }
        return accepted;
    }

    // The point read that built a head from the stored segments asks for its frame, so that it is kept.
    bool wants_frame(const SegmentKey& head, const SegmentHeader&) const override {
        try {
            if (!mutate_table_ || layout_.serial() == 0 || table_.budget() == 0) return false;
            const std::optional<RefHead>& ref = ref_for_stream(head.kind, head.subject);
            return ref && ref->sequence == head.sequence;
        } catch (...) {
            return false;
        }
    }

    // Stages the frame a point read of the stream's head built. Nothing in it may fail the read, and when attached to a
    // read scope it is committed only after every check of that read passes.
    void keep_after_cold_read(const SegmentKey& key, const SegmentHeader& header,
                              const std::shared_ptr<const CheckedFrame>& frame,
                              std::vector<FrameSegmentDigest> frame_digests) const noexcept {
        try {
            if (!mutate_table_ || layout_.serial() == 0 || table_.budget() == 0 || frame == nullptr ||
                !frame_covers_head(*frame, key, header)) {
                return;
            }
            if (layout_.has_external_writers() &&
                !digests_cover_sequences(frame_digests, expected_frame_sequences(key, header, frame->first_sequence))) {
                return;
            }
            const std::optional<RefHead>& ref = ref_for_stream(key.kind, key.subject);
            if (!ref || ref->sequence != key.sequence) return;
            const std::optional<std::uint64_t> dv = current_data_version();
            if (uses_data_version() && !dv.has_value()) return;
            KeptStream entry    = want_of(key, header, *ref);
            entry.data_version  = dv;
            entry.frame_digests = std::move(frame_digests);
            entry.frame         = frame;
            entry.fit();
            if (entry.byte_size() > table_.budget()) return;
            if (pending_keeps_ != nullptr) {
                pending_keeps_->ops.push_back(PendingKeepOp{PendingKeepOp::Kind::Put, std::move(entry)});
            } else {
                table_.put(std::move(entry));
            }
        } catch (...) {
        }
    }

private:
    std::shared_ptr<const CheckedFrame> verify_and_accept_frame(
        const SegmentKey&                          target,
        const SegmentHeader&                       header,
        const Segment*                             stored_target,
        SegmentSource*                             source,
        const std::shared_ptr<const CheckedFrame>& frame,
        const std::vector<FrameSegmentDigest>&     frame_digests,
        std::optional<std::uint64_t>               entry_data_version,
        std::optional<std::uint64_t>               cur_dv,
        bool                                       versioned,
        bool                                       allow_prefix_digests,
        std::uint64_t                              first_sequence,
        std::vector<StoredSegment>*                prefetched_out,
        std::vector<FrameSegmentDigest>*           matched_digests_out,
        bool*                                      verified_all_digests_out = nullptr) const {
        if (versioned && !cur_dv.has_value()) {
            counters_.cold.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        const bool data_version_unchanged =
            (!layout_.has_external_writers() && !versioned) ||
            (versioned && cur_dv.has_value() && entry_data_version.has_value() && *cur_dv == *entry_data_version);
        if (data_version_unchanged) {
            if (matched_digests_out != nullptr) {
                if (allow_prefix_digests) {
                    const std::vector<std::uint64_t> expected =
                        expected_frame_sequences(target, header, first_sequence);
                    if (expected.size() < frame_digests.size()) {
                        matched_digests_out->assign(
                            frame_digests.begin(),
                            frame_digests.begin() + static_cast<std::ptrdiff_t>(expected.size()));
                    } else {
                        *matched_digests_out = frame_digests;
                    }
                } else {
                    *matched_digests_out = frame_digests;
                }
            }
            if (verified_all_digests_out != nullptr) {
                *verified_all_digests_out = true;
            }
            counters_.kept.fetch_add(1, std::memory_order_relaxed);
            return frame;
        }
        const std::vector<std::uint64_t> expected   = expected_frame_sequences(target, header, first_sequence);
        const bool                       digests_ok = allow_prefix_digests
                                                          ? digests_cover_prefix(frame_digests, expected)
                                                          : digests_cover_sequences(frame_digests, expected);
        if (!digests_ok) {
            counters_.cold.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        const auto accept_verified = [&]() {
            if (matched_digests_out != nullptr) {
                if (expected.size() < frame_digests.size()) {
                    matched_digests_out->assign(
                        frame_digests.begin(), frame_digests.begin() + static_cast<std::ptrdiff_t>(expected.size()));
                } else {
                    *matched_digests_out = frame_digests;
                }
            }
            if (verified_all_digests_out != nullptr) {
                *verified_all_digests_out = (expected.size() == frame_digests.size());
            }
            counters_.digest_kept.fetch_add(1, std::memory_order_relaxed);
            counters_.kept.fetch_add(1, std::memory_order_relaxed);
            return frame;
        };
        std::optional<bool> stored_target_matches;
        const auto          check_stored_target = [&]() -> bool {
            if (!stored_target_matches.has_value()) {
                counters_.digest_checks.fetch_add(1, std::memory_order_relaxed);
                stored_target_matches =
                    (segment_digest(*stored_target) == frame_digests[expected.size() - 1U].digest);
            }
            return *stored_target_matches;
        };
        const std::size_t fetch_count = (stored_target != nullptr) ? (expected.size() - 1U) : expected.size();
        std::vector<SegmentKey> keys_to_fetch;
        keys_to_fetch.reserve(fetch_count);
        for (std::size_t i = 0; i < fetch_count; ++i) {
            keys_to_fetch.push_back(SegmentKey{target.kind, target.subject, expected[i]});
        }
        std::vector<std::optional<StoredSegment>> fetched;
        if (!keys_to_fetch.empty()) {
            if (source == nullptr) {
                counters_.cold.fetch_add(1, std::memory_order_relaxed);
                return nullptr;
            }
            if (batch_kept_ != nullptr) {
                bool all_cached = true;
                const BatchKeptOverlay::VerifiedSegmentMeta* last_meta = nullptr;
                for (std::size_t i = 0; i < keys_to_fetch.size(); ++i) {
                    const auto* meta = batch_kept_->find_segment_meta(keys_to_fetch[i]);
                    if (meta == nullptr || meta->digest != frame_digests[i].digest) {
                        all_cached = false;
                        break;
                    }
                    last_meta = meta;
                }
                if (all_cached && stored_target == nullptr) {
                    try {
                        if (last_meta == nullptr || decode_segment_header(last_meta->header) != header) {
                            all_cached = false;
                        }
                    } catch (...) {
                        all_cached = false;
                    }
                }
                if (all_cached && (stored_target == nullptr || check_stored_target())) {
                    return accept_verified();
                }
            }
            fetched = source->fetch(keys_to_fetch);
            if (fetched.size() != keys_to_fetch.size()) {
                throw RecordV3Error(RecordV3ErrorCode::BadScope,
                                    "BadScope: the source answered another number of segments than it was asked for");
            }
            for (std::size_t i = 0; i < keys_to_fetch.size(); ++i) {
                if (fetched[i].has_value() && fetched[i]->key != keys_to_fetch[i]) {
                    throw RecordV3Error(RecordV3ErrorCode::BadScope,
                                        "BadScope: the segment is stored under another key than the one asked for");
                }
            }
            if (stored_target == nullptr && fetched.back().has_value() &&
                decode_segment_header(fetched.back()->segment.header) != header) {
                throw RecordV3Error(RecordV3ErrorCode::BadScope,
                                    "BadScope: the head's header differs from the one stored");
            }
        }
        const auto flush_prefetched = [&]() {
            if (prefetched_out != nullptr) {
                for (auto& item : fetched) {
                    if (item.has_value()) {
                        prefetched_out->push_back(std::move(*item));
                    }
                }
            }
        };
        for (const auto& item : fetched) {
            if (!item.has_value()) {
                flush_prefetched();
                counters_.cold.fetch_add(1, std::memory_order_relaxed);
                return nullptr;
            }
        }
        for (std::size_t i = 0; i < expected.size(); ++i) {
            if (i == expected.size() - 1U && stored_target != nullptr) {
                if (!check_stored_target()) {
                    flush_prefetched();
                    counters_.cold.fetch_add(1, std::memory_order_relaxed);
                    return nullptr;
                }
                continue;
            }
            counters_.digest_checks.fetch_add(1, std::memory_order_relaxed);
            std::string computed = segment_digest(fetched[i]->segment);
            if (batch_kept_ != nullptr) {
                batch_kept_->record_segment_meta(keys_to_fetch[i], fetched[i]->segment.header,
                                                 fetched[i]->peers, computed);
            }
            if (computed != frame_digests[i].digest) {
                flush_prefetched();
                counters_.cold.fetch_add(1, std::memory_order_relaxed);
                return nullptr;
            }
        }
        return accept_verified();
    }

    [[nodiscard]] std::optional<std::uint64_t> current_data_version() const {
        if (layout_.serial() == 0 || table_.budget() == 0 || !uses_data_version()) {
            return std::nullopt;
        }
        if (pending_keeps_ != nullptr) {
            if (!pending_keeps_->data_version_known) {
                pending_keeps_->data_version       = effective_data_version(layout_);
                pending_keeps_->data_version_known = true;
            }
            return pending_keeps_->data_version;
        }
        if (!data_version_known_) {
            data_version_       = effective_data_version(layout_);
            data_version_known_ = true;
        }
        return data_version_;
    }

    const std::optional<RefHead>& ref_for_stream(StreamKind kind, std::uint64_t subject) const {
        const StreamId stream{kind, subject};
        if (target_stream_ && *target_stream_ == stream) return target_ref_;
        const auto [it, inserted] = peer_refs_.emplace(stream, std::nullopt);
        if (inserted) it->second = ref_head(layout_, kind, subject);
        return it->second;
    }

    KeptStream want_of(const SegmentKey& head, const SegmentHeader& header, const RefHead& ref) const {
        KeptStream want;
        want.layout_serial  = layout_.serial();
        want.stream         = StreamId{head.kind, head.subject};
        want.head_sequence  = head.sequence;
        want.head_id        = ref.head_id;
        want.profile_id     = header.profile_id;
        want.index_in_frame = header.index_in_frame;
        return want;
    }

    const V3LayoutSource&                               layout_;
    KeptTable&                                          table_;
    ScopeCounters&                                      counters_;
    bool                                                mutate_table_ = true;
    std::optional<StreamId>                             target_stream_;
    std::optional<RefHead>                              target_ref_;
    PendingKeepBatch*                                   pending_keeps_ = nullptr;
    mutable bool                                        data_version_known_ = false;
    mutable std::optional<std::uint64_t>                data_version_;
    const BatchKeptOverlay*                             batch_kept_ = nullptr;
    bool                                                keep_head_content_ = false;
    mutable std::map<StreamId, std::optional<RefHead>>  peer_refs_;
};

// Moves the kept entry of a stream to a newer head, when the stage that holds the write commits. Made for one segment: a
// plan whose segment bytes were changed after it was made does not run it.
class AdvanceKept final : public KeptAdvance {
public:
    AdvanceKept(std::shared_ptr<KeptTable> table, KeptStream entry, Segment segment,
                std::optional<LineageRef> lineage_ref = std::nullopt,
                std::shared_ptr<const LineageHeadContent> lineage_content = nullptr,
                std::optional<std::uint64_t> lineage_data_version = std::nullopt,
                std::optional<ContentDigestProof> digest_proof = std::nullopt,
                std::optional<KeptTable::KeptGenerationContent> kept_generation = std::nullopt,
                std::optional<KeptChildRelationContent> kept_child_relation = std::nullopt)
        : table_(std::move(table)),
          entry_(std::move(entry)),
          segment_(std::move(segment)),
          lineage_ref_(std::move(lineage_ref)),
          lineage_content_(std::move(lineage_content)),
          lineage_data_version_(lineage_data_version),
          digest_proof_(std::move(digest_proof)),
          kept_generation_(std::move(kept_generation)),
          kept_child_relation_(std::move(kept_child_relation)) {}
    void run() const noexcept override {
        try {
            table_->put_with_lineage(entry_, lineage_ref_, lineage_content_, lineage_data_version_, digest_proof_,
                                     kept_generation_, kept_child_relation_);
        } catch (...) {
            // The old entry names an older head than the layout's and is not used.
        }
    }
    bool made_for(const Segment& segment, std::uint64_t layout_serial) const noexcept override {
        return entry_.layout_serial == layout_serial && segment.header == segment_.header && segment.body == segment_.body;
    }
    std::uint64_t     layout_serial() const noexcept override { return entry_.layout_serial; }
    const KeptStream& entry() const noexcept { return entry_; }

private:
    std::shared_ptr<KeptTable>                      table_;
    KeptStream                                      entry_;
    Segment                                         segment_;
    std::optional<LineageRef>                       lineage_ref_;
    std::shared_ptr<const LineageHeadContent>       lineage_content_;
    std::optional<std::uint64_t>                    lineage_data_version_;
    std::optional<ContentDigestProof>               digest_proof_;
    std::optional<KeptTable::KeptGenerationContent> kept_generation_;
    std::optional<KeptChildRelationContent>         kept_child_relation_;
};

// Removes the kept entry of a stream when the stage that ends the run commits. Made for one segment: a plan whose
// segment bytes were changed after it was made does not run it.
class ReleaseKept final : public KeptAdvance {
public:
    ReleaseKept(std::shared_ptr<KeptTable> table, std::uint64_t layout_serial, StreamId stream, Segment segment)
        : table_(std::move(table)), layout_serial_(layout_serial), stream_(stream), segment_(std::move(segment)) {}
    void run() const noexcept override {
        try {
            table_->release(layout_serial_, stream_);
        } catch (...) {
        }
    }
    bool made_for(const Segment& segment, std::uint64_t layout_serial) const noexcept override {
        return layout_serial_ == layout_serial && segment.header == segment_.header && segment.body == segment_.body;
    }
    std::uint64_t layout_serial() const noexcept override { return layout_serial_; }
    StreamId      stream() const noexcept { return stream_; }

private:
    std::shared_ptr<KeptTable> table_;
    std::uint64_t              layout_serial_ = 0;
    StreamId                   stream_;
    Segment                    segment_;
};

PlannedSegment& planned_at(WritePlan& plan, StreamKind kind, std::uint64_t subject) {
    for (PlannedSegment& segment : plan.segments) {
        if (segment.key.kind == kind && segment.key.subject == subject) return segment;
    }
    throw std::logic_error("the plan holds no segment of the stream");
}

class Transaction;

}  // namespace

void BatchKeptOverlay::fold_action(const CommitAction& action) noexcept {
    try {
        if (const auto* adv = dynamic_cast<const AdvanceKept*>(&action)) {
            const KeptStream& entry = adv->entry();
            entries_[{entry.layout_serial, entry.stream}] = entry;
            segment_meta_.erase(record_v3::SegmentKey{entry.stream.kind, entry.stream.subject, entry.head_sequence});
        } else if (const auto* rel = dynamic_cast<const ReleaseKept*>(&action)) {
            entries_[{rel->layout_serial(), rel->stream()}] = std::nullopt;
        }
    } catch (...) {
    }
}

void BatchKeptOverlay::fold_actions(const std::vector<std::shared_ptr<const CommitAction>>& actions) noexcept {
    for (const auto& action : actions) {
        if (action != nullptr) fold_action(*action);
    }
}

BatchKeptOverlay::LookupResult BatchKeptOverlay::find(std::uint64_t layout_serial, StreamId stream) const noexcept {
    const auto it = entries_.find({layout_serial, stream});
    if (it == entries_.end()) return {LookupState::Absent, nullptr};
    if (!it->second.has_value()) return {LookupState::Released, nullptr};
    return {LookupState::Present, &*it->second};
}

const BatchKeptOverlay::VerifiedSegmentMeta* BatchKeptOverlay::find_segment_meta(
    const record_v3::SegmentKey& key) const noexcept {
    const auto it = segment_meta_.find(key);
    return it == segment_meta_.end() ? nullptr : &it->second;
}

void BatchKeptOverlay::record_segment_meta(const record_v3::SegmentKey& key, std::string header,
                                           std::optional<std::string> peers, std::string digest) const noexcept {
    try {
        segment_meta_.insert_or_assign(
            key, VerifiedSegmentMeta{std::move(header), std::move(peers), std::move(digest)});
    } catch (...) {
    }
}

std::string index_digest(std::string_view id) { return digest_bytes(id); }

const ProgramJournalRecord& RunSegmentContent::journal() const {
    if (publication) return publication->journal_record;
    if (takeover) return takeover->journal_record;
    throw std::logic_error("a run segment content holds neither a publication nor a takeover");
}
const ProgramRunRecord& RunSegmentContent::run() const {
    if (publication) return publication->run_record;
    if (takeover) return takeover->run_record;
    throw std::logic_error("a run segment content holds neither a publication nor a takeover");
}

#if defined(NEOGRAPH_PROGRAM_TESTING)
namespace {
std::atomic<bool> g_default_vouched_planning{true};
std::atomic<bool> g_default_decode_memo{true};
}  // namespace
#endif

namespace {

class LayoutSharedBlobResolver final : public record_v3::SharedBlobResolver {
public:
    LayoutSharedBlobResolver(const V3LayoutSource&          layout,
                             std::uint64_t                  owner_ordinal,
                             std::shared_ptr<SharedBlobCache> cache,
                             std::size_t                    max_depth,
                             bool                           force_bypass_cache) noexcept
        : layout_(&layout),
          owner_ordinal_(owner_ordinal),
          cache_(std::move(cache)),
          max_depth_(max_depth),
          force_bypass_cache_(force_bypass_cache) {}

    [[nodiscard]] std::optional<record_v3::ResolvedSharedBlob> resolve(std::string_view digest_32,
                                                                       bool             record_slot,
                                                                       bool             bypass_cache) override {
        const bool          bypass        = force_bypass_cache_ || bypass_cache;
        const std::uint64_t layout_serial = layout_->serial();
        if (!bypass && cache_ != nullptr && cache_->budget_bytes() > 0 && layout_serial != 0) {
            if (auto hit = cache_->find(layout_serial, owner_ordinal_, digest_32); hit.has_value()) {
                if (record_slot && !hit->verified_slot) {
                    record_v3::verify_frozen_json_slot_reals(*hit->frozen_json);
                    cache_->upgrade_verified_slot(layout_serial, owner_ordinal_, digest_32);
                    hit->verified_slot = true;
                }
                return hit;
            }
        }
        const std::optional<SharedBlobRow> row = layout_->find_shared_blob(owner_ordinal_, digest_32);
        if (!row.has_value() || !row->body) {
            corrupt(CorruptReason::NoTableRow, "missing shared blob referenced by v3 segment");
        }
        record_v3::ResolvedSharedBlob verified = record_v3::verify_and_decode_shared_blob(
            digest_32, row->codec, row->raw_bytes_len, row->max_rel_depth, *row->body, max_depth_, record_slot);
        verified.raw_cbor = row->body;
        if (!bypass && cache_ != nullptr && cache_->budget_bytes() > 0 && layout_serial != 0) {
            cache_->put(layout_serial, owner_ordinal_, std::string(digest_32), verified);
        }
        return verified;
    }

private:
    const V3LayoutSource*            layout_;
    std::uint64_t                    owner_ordinal_ = 0;
    std::shared_ptr<SharedBlobCache> cache_;
    std::size_t                      max_depth_          = 0;
    bool                             force_bypass_cache_ = false;
};

[[nodiscard]] std::optional<std::uint64_t> stream_owner(const V3LayoutSource& layout, StreamKind kind,
                                                        std::uint64_t subject) {
    switch (kind) {
        case StreamKind::Run:
        case StreamKind::Relation:
            return layout.run_owner(subject);
        case StreamKind::Lineage:
            return layout.lineage_owner(subject);
        case StreamKind::CoreThread:
            return std::nullopt;
    }
    return std::nullopt;
}

[[nodiscard]] StreamReadEnv read_env_for_stream(const V3CodecEnv& env, const V3LayoutSource& layout, StreamKind kind,
                                                std::uint64_t subject) {
    const std::optional<std::uint64_t> owner = stream_owner(layout, kind, subject);
    if (!owner.has_value()) {
        return env.read_env;
    }
    auto resolver = std::make_shared<LayoutSharedBlobResolver>(
        layout, *owner, env.verify_shared_blobs_uncached ? nullptr : env.shared_blob_cache, env.rules.max_depth,
        env.verify_shared_blobs_uncached);
    return env.read_env.with_shared_blob_resolver(std::move(resolver), env.verify_shared_blobs_uncached);
}

void bind_plan_shared_blobs(WritePlan& plan, std::uint64_t owner) {
    plan.shared_blobs.clear();
    plan.shared_blobs.reserve(plan.staged_blobs.size());
    for (const record_v3::StagedSharedBlob& staged : plan.staged_blobs) {
        plan.shared_blobs.push_back(SharedBlobRow{owner, staged.digest, staged.codec, staged.raw_bytes_len,
                                                  staged.max_rel_depth, staged.body});
    }
    std::sort(plan.shared_blobs.begin(), plan.shared_blobs.end(), [](const SharedBlobRow& a, const SharedBlobRow& b) {
        if (a.owner_ordinal != b.owner_ordinal) return a.owner_ordinal < b.owner_ordinal;
        return a.digest < b.digest;
    });
    plan.shared_blobs.erase(
        std::unique(plan.shared_blobs.begin(), plan.shared_blobs.end(),
                    [](const SharedBlobRow& a, const SharedBlobRow& b) {
                        return a.owner_ordinal == b.owner_ordinal && a.digest == b.digest;
                    }),
        plan.shared_blobs.end());

    plan.segment_blob_edges.clear();
    for (const PlannedSegment& seg : plan.segments) {
        for (const std::string& digest : seg.blob_digests) {
            plan.segment_blob_edges.push_back(
                SegmentBlobEdge{owner, seg.key.kind, seg.key.subject, seg.key.sequence, digest});
        }
    }
    std::sort(plan.segment_blob_edges.begin(), plan.segment_blob_edges.end(),
              [](const SegmentBlobEdge& a, const SegmentBlobEdge& b) {
                  return std::tie(a.owner_ordinal, a.blob_digest, a.src_stream_kind, a.src_subject_ordinal,
                                  a.src_sequence) <
                         std::tie(b.owner_ordinal, b.blob_digest, b.src_stream_kind, b.src_subject_ordinal,
                                  b.src_sequence);
              });
    plan.segment_blob_edges.erase(std::unique(plan.segment_blob_edges.begin(), plan.segment_blob_edges.end()),
                                  plan.segment_blob_edges.end());
}

}  // namespace

struct SharedBlobCache::Impl {
    struct Key {
        std::uint64_t layout_serial = 0;
        std::uint64_t owner_ordinal = 0;
        std::string   digest;
    };
    struct KeyView {
        std::uint64_t    layout_serial = 0;
        std::uint64_t    owner_ordinal = 0;
        std::string_view digest;
    };
    struct KeyLess {
        using is_transparent = void;
        template <class A, class B>
        bool operator()(const A& a, const B& b) const noexcept {
            if (a.layout_serial != b.layout_serial) return a.layout_serial < b.layout_serial;
            if (a.owner_ordinal != b.owner_ordinal) return a.owner_ordinal < b.owner_ordinal;
            return std::string_view(a.digest) < std::string_view(b.digest);
        }
    };
    struct Entry {
        Key                           key;
        record_v3::ResolvedSharedBlob value;
        std::size_t                   bytes = 0;
    };

    explicit Impl(std::size_t budget) noexcept : budget_bytes(budget) {}

    [[nodiscard]] static std::size_t measure(std::string_view digest,
                                             const record_v3::ResolvedSharedBlob& value) noexcept {
        std::size_t bytes = digest.size() + value.raw_bytes_len;
        if (value.frozen_json.has_value()) {
            bytes += record_v3::document_bytes(*value.frozen_json);
        }
        return bytes;
    }

    const std::size_t                                                       budget_bytes = 0;
    mutable std::mutex                                                      mutex;
    std::size_t                                                             used_bytes = 0;
    std::list<Entry>                                                        lru;
    std::map<Key, std::list<Entry>::iterator, KeyLess>                      by_key;
};

SharedBlobCache::SharedBlobCache(std::size_t budget_bytes)
    : impl_(std::make_unique<Impl>(budget_bytes)) {}
SharedBlobCache::~SharedBlobCache() = default;

std::size_t SharedBlobCache::budget_bytes() const noexcept { return impl_->budget_bytes; }

std::size_t SharedBlobCache::current_bytes() const noexcept {
    std::lock_guard lock(impl_->mutex);
    return impl_->used_bytes;
}

std::size_t SharedBlobCache::entry_count() const noexcept {
    std::lock_guard lock(impl_->mutex);
    return impl_->by_key.size();
}

void SharedBlobCache::clear() noexcept {
    std::list<Impl::Entry> dropped;
    {
        std::lock_guard lock(impl_->mutex);
        impl_->by_key.clear();
        dropped.splice(dropped.end(), impl_->lru);
        impl_->used_bytes = 0;
    }
}

std::optional<record_v3::ResolvedSharedBlob> SharedBlobCache::find(std::uint64_t    layout_serial,
                                                                 std::uint64_t    owner_ordinal,
                                                                 std::string_view digest_32) {
    if (impl_->budget_bytes == 0 || layout_serial == 0) {
        return std::nullopt;
    }
    std::lock_guard lock(impl_->mutex);
    const auto      it = impl_->by_key.find(Impl::KeyView{layout_serial, owner_ordinal, digest_32});
    if (it == impl_->by_key.end()) {
        return std::nullopt;
    }
    impl_->lru.splice(impl_->lru.begin(), impl_->lru, it->second);
    return it->second->value;
}

void SharedBlobCache::upgrade_verified_slot(std::uint64_t layout_serial, std::uint64_t owner_ordinal,
                                            std::string_view digest_32) {
    if (impl_->budget_bytes == 0 || layout_serial == 0) {
        return;
    }
    std::lock_guard lock(impl_->mutex);
    const auto      it = impl_->by_key.find(Impl::KeyView{layout_serial, owner_ordinal, digest_32});
    if (it != impl_->by_key.end()) {
        it->second->value.verified_slot = true;
    }
}

void SharedBlobCache::put(std::uint64_t layout_serial, std::uint64_t owner_ordinal, std::string digest_32,
                          record_v3::ResolvedSharedBlob value) {
    if (impl_->budget_bytes == 0 || layout_serial == 0 || !value.frozen_json.has_value()) {
        return;
    }
    const std::size_t entry_bytes = Impl::measure(digest_32, value);
    if (entry_bytes > impl_->budget_bytes) {
        return;
    }
    std::vector<record_v3::ResolvedSharedBlob> evicted;
    {
        std::lock_guard lock(impl_->mutex);
        const auto      it = impl_->by_key.find(Impl::KeyView{layout_serial, owner_ordinal, digest_32});
        if (it != impl_->by_key.end()) {
            if (value.verified_slot) {
                it->second->value.verified_slot = true;
            }
            impl_->lru.splice(impl_->lru.begin(), impl_->lru, it->second);
            return;
        }
        while (impl_->used_bytes > impl_->budget_bytes - entry_bytes && !impl_->lru.empty()) {
            auto back_it = std::prev(impl_->lru.end());
            evicted.push_back(std::move(back_it->value));
            impl_->used_bytes -= back_it->bytes;
            impl_->by_key.erase(back_it->key);
            impl_->lru.erase(back_it);
        }
        impl_->lru.push_front(
            Impl::Entry{Impl::Key{layout_serial, owner_ordinal, digest_32}, std::move(value), entry_bytes});
        impl_->by_key.emplace(Impl::Key{layout_serial, owner_ordinal, std::move(digest_32)}, impl_->lru.begin());
        impl_->used_bytes += entry_bytes;
    }
}

struct SharedV3CodecCache::Impl {
    explicit Impl(KeptScopeOptions scopes)
        : table(std::make_shared<KeptTable>(scopes.budget_bytes)),
          decode_memo(std::make_shared<record_v3::CommandEntryMemo>(scopes.decode_memo_budget_bytes)),
          shared_blob_cache(std::make_shared<SharedBlobCache>(scopes.shared_blob_cache_budget_bytes.value_or(0))),
          shared_blob_write_memo(std::make_shared<record_v3::SharedBlobWriteMemo>(
              scopes.shared_blob_cache_budget_bytes.value_or(0) == 0
                  ? 0
                  : std::min<std::size_t>(*scopes.shared_blob_cache_budget_bytes, 8u * 1024u * 1024u))),
          keep_head_content(scopes.keep_head_content) {}

    std::shared_ptr<KeptTable>                        table;
    mutable ScopeCounters                             counters;
    std::shared_ptr<record_v3::CommandEntryMemo>      decode_memo;
    std::shared_ptr<SharedBlobCache>                  shared_blob_cache;
    std::shared_ptr<record_v3::SharedBlobWriteMemo>   shared_blob_write_memo;
    bool                                              keep_head_content = false;
};

SharedV3CodecCache::SharedV3CodecCache(KeptScopeOptions scopes)
    : impl_(std::make_unique<Impl>(scopes)) {}
SharedV3CodecCache::~SharedV3CodecCache() = default;

std::size_t SharedV3CodecCache::kept_budget_bytes() const noexcept {
    return impl_->table->budget();
}

std::size_t SharedV3CodecCache::decode_memo_budget_bytes() const noexcept {
    return impl_->decode_memo->budget_bytes();
}

ScopeStats SharedV3CodecCache::scope_stats() const noexcept {
    const KeptTable::TableStats kept = impl_->table->stats();
    return ScopeStats{impl_->counters.checks.load(std::memory_order_relaxed),
                      impl_->counters.kept.load(std::memory_order_relaxed),
                      impl_->counters.cold.load(std::memory_order_relaxed),
                      kept.streams,
                      kept.bytes,
                      kept.evicted,
                      kept.released,
                      impl_->counters.digest_checks.load(std::memory_order_relaxed),
                      impl_->counters.digest_kept.load(std::memory_order_relaxed),
                      impl_->counters.content_hits.load(std::memory_order_relaxed),
                      impl_->counters.content_decoded.load(std::memory_order_relaxed),
                      kept.content_streams,
                      kept.content_bytes,
                      impl_->counters.relation_content_hits.load(std::memory_order_relaxed),
                      impl_->counters.relation_content_decoded.load(std::memory_order_relaxed)};
}

std::vector<KeptStream> SharedV3CodecCache::kept_streams() const {
    return impl_->table->list();
}

void SharedV3CodecCache::drop_kept_scopes() const noexcept {
    impl_->table->clear();
    impl_->shared_blob_cache->clear();
    impl_->shared_blob_write_memo->clear();
}

struct MemoryV3Codec::Impl {
    ContainerRules                      rules;
    CodecProfileTable                   profiles;
    CodecProfile                        profile;
    std::uint64_t                       profile_id                  = 0;
    std::size_t                         shared_blob_threshold_bytes = 0;
    std::shared_ptr<SharedV3CodecCache> shared_cache;
    std::shared_ptr<KeptTable>          table;
    /// The typed command journal entries the reads through this codec decoded, by content, bounded by its own budget
    /// (KeptScopeOptions::decode_memo_budget_bytes).
    /// It has a lock of its own (record_v3_typed.h), taken only by a decode that consults it.
    std::shared_ptr<record_v3::CommandEntryMemo> decode_memo;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    bool                       vouched_planning = g_default_vouched_planning.load(std::memory_order_relaxed);
    bool                       use_decode_memo  = g_default_decode_memo.load(std::memory_order_relaxed);
#endif
};

struct CodecKeptAccess {
    static const MemoryV3Codec::Impl& get(const MemoryV3Codec& codec) noexcept { return *codec.impl_; }
    static ScopeCounters& counters(const MemoryV3Codec& codec) noexcept {
        return codec.impl_->shared_cache->impl_->counters;
    }
    static const std::shared_ptr<SharedBlobCache>& shared_blob_cache(const MemoryV3Codec& codec) noexcept {
        return codec.impl_->shared_cache->impl_->shared_blob_cache;
    }
    static const std::shared_ptr<record_v3::SharedBlobWriteMemo>& shared_blob_write_memo(
        const MemoryV3Codec& codec) noexcept {
        return codec.impl_->shared_cache->impl_->shared_blob_write_memo;
    }
};

namespace {

// The memo of the codec `env` names as its kept owner, which every read through the env shares; null without an owner.
record_v3::CommandEntryMemo* command_entry_memo_of(const V3CodecEnv& env) noexcept {
    if (env.kept_owner == nullptr) return nullptr;
    const auto& impl = CodecKeptAccess::get(*env.kept_owner);
#if defined(NEOGRAPH_PROGRAM_TESTING)
    if (!impl.use_decode_memo) return nullptr;
#endif
    return impl.decode_memo.get();
}

}  // namespace

#if defined(NEOGRAPH_PROGRAM_TESTING)
void MemoryV3Codec::set_decode_memo_for_testing(bool enabled) noexcept {
    impl_->use_decode_memo = enabled;
}

void MemoryV3Codec::set_default_decode_memo_for_testing(bool enabled) noexcept {
    g_default_decode_memo.store(enabled, std::memory_order_relaxed);
}

bool MemoryV3Codec::default_decode_memo_for_testing() noexcept {
    return g_default_decode_memo.load(std::memory_order_relaxed);
}

record_v3::CommandEntryMemo::Stats MemoryV3Codec::decode_memo_stats_for_testing() const {
    return impl_->decode_memo->stats_for_testing();
}

void MemoryV3Codec::set_vouched_planning_for_testing(bool enabled) noexcept {
    impl_->vouched_planning = enabled;
}

bool MemoryV3Codec::vouched_planning_for_testing() const noexcept {
    return impl_->vouched_planning;
}

void MemoryV3Codec::set_default_vouched_planning_for_testing(bool enabled) noexcept {
    g_default_vouched_planning.store(enabled, std::memory_order_relaxed);
}

bool MemoryV3Codec::default_vouched_planning_for_testing() noexcept {
    return g_default_vouched_planning.load(std::memory_order_relaxed);
}
#endif

V3ReadKeepScope::V3ReadKeepScope(const V3CodecEnv& env) : env_(env) {
    if (env_.pending_keeps == nullptr && env_.kept_owner != nullptr && env_.can_keep_cold_reads()) {
        owned_             = std::make_unique<PendingKeepBatch>();
        env_.pending_keeps = owned_.get();
    }
}

V3ReadKeepScope::~V3ReadKeepScope() noexcept = default;

void V3ReadKeepScope::commit() noexcept {
    commit_excluding({});
}

void V3ReadKeepScope::commit_excluding(std::span<const StreamId> excluded) noexcept {
    if (committed_ || !owned_) return;
    committed_ = true;
    try {
        if (!env_.can_keep_cold_reads() || env_.kept_owner == nullptr) return;
        const auto& owner_impl = CodecKeptAccess::get(*env_.kept_owner);
        if (owner_impl.table == nullptr || owner_impl.table->budget() == 0) return;
        const auto is_excluded = [&](const StreamId& stream) {
            return std::find(excluded.begin(), excluded.end(), stream) != excluded.end();
        };
        for (PendingKeepOp& op : owned_->ops) {
            const StreamId stream =
                (op.kind == PendingKeepOp::Kind::TouchClosed) ? op.closed_key.stream : op.entry.stream;
            if (is_excluded(stream)) continue;
            switch (op.kind) {
                case PendingKeepOp::Kind::Touch: owner_impl.table->touch(op.entry); break;
                case PendingKeepOp::Kind::Put: owner_impl.table->put(std::move(op.entry)); break;
                case PendingKeepOp::Kind::AttachContent:
                    owner_impl.table->attach_content(op.entry, std::move(op.digest_proof));
                    break;
                case PendingKeepOp::Kind::TouchClosed:
                    owner_impl.table->touch_closed(op.closed_key, op.closed_data_version);
                    break;
                case PendingKeepOp::Kind::AttachLineageContent:
                    if (op.lineage_ref.has_value() &&
                        (op.lineage_data_version.has_value() || op.digest_proof.has_value())) {
                        owner_impl.table->attach_lineage_content(
                            op.entry.layout_serial, op.entry.stream, op.entry.head_sequence, op.entry.head_id,
                            std::move(*op.lineage_ref), std::move(op.lineage_content), op.lineage_data_version,
                            std::move(op.digest_proof));
                    }
                    break;
                case PendingKeepOp::Kind::AttachChildRelation:
                    if (op.kept_child_relation.has_value()) {
                        owner_impl.table->attach_child_relation(std::move(*op.kept_child_relation));
                    }
                    break;
            }
        }
    } catch (...) {
    }
}

V3CodecEnv make_v3_codec_env(const MemoryV3Codec& codec) noexcept {
    const auto& impl = CodecKeptAccess::get(codec);
    return V3CodecEnv{
        codec.write_profile_id(),
        codec.write_profile(),
        codec.profiles(),
        codec.rules(),
        codec.read_env(),
        &codec,
#if defined(NEOGRAPH_PROGRAM_TESTING)
        codec.vouched_planning_for_testing(),
#else
        true,
#endif
        true,
        nullptr,
        nullptr,
        nullptr,
        codec.kept_scope_options().keep_head_content,
        nullptr,
        {},
        nullptr,
        CodecKeptAccess::shared_blob_cache(codec),
        CodecKeptAccess::shared_blob_write_memo(codec),
        impl.shared_blob_threshold_bytes,
        impl.shared_blob_threshold_bytes > 0,
        false,
    };
}

void arm_v3_kept_map_bad_alloc(const V3CodecEnv& env) noexcept {
    if (env.kept_owner == nullptr) return;
    const auto& impl = CodecKeptAccess::get(*env.kept_owner);
    if (impl.table != nullptr) impl.table->arm_next_map_bad_alloc();
}

namespace {

// The table a call uses for head contents, or null when the call may neither use nor keep one: the env keeps head
// contents, the codec's table has a budget, and the layout has a non-zero serial with either external writers or a
// data version tracking invalidations.
KeptTable* head_content_table(const V3LayoutSource& layout, const V3CodecEnv& env) {
    if (!env.keep_head_content || env.kept_owner == nullptr) return nullptr;
    const auto& impl = CodecKeptAccess::get(*env.kept_owner);
    if (impl.table == nullptr || impl.table->budget() == 0 || layout.serial() == 0 ||
        (!layout.has_external_writers() && !layout.has_data_version())) {
        return nullptr;
    }
    return impl.table.get();
}

// The data version of the call: the one its keep batch read (so the frame's lookup and the content's agree), else the
// layout's, which the call's view reads once.
std::optional<std::uint64_t> call_data_version(const V3LayoutSource& layout, const V3CodecEnv& env) {
    if (env.pending_keeps != nullptr) {
        if (!env.pending_keeps->data_version_known) {
            env.pending_keeps->data_version       = effective_data_version(layout);
            env.pending_keeps->data_version_known = true;
        }
        return env.pending_keeps->data_version;
    }
    return effective_data_version(layout);
}

std::size_t canonical_length(const ProgramRunRecord& record) {
    return detail::RunRecordAccess::canonical_bytes(record).size();
}

// What a relation head read hands out after a write commits: the head the write encodes, measured by the length of the
// text the encoder took for it (as the read measures it). None when the env keeps no head contents.
std::shared_ptr<const RelationHeadContent> written_relation_head(const V3CodecEnv& env,
                                                                 const ProgramChildRelationHead& head,
                                                                 std::size_t text_bytes) {
    if (!env.keep_head_content) return nullptr;
    return std::make_shared<const RelationHeadContent>(RelationHeadContent{head, text_bytes});
}

std::shared_ptr<const ProgramChildRelation> written_child_relation(const V3CodecEnv& env,
                                                                   const ProgramChildRelation& row) {
    if (!env.keep_head_content) return nullptr;
    return std::make_shared<const ProgramChildRelation>(row);
}

// What a lineage head read hands out after a write commits: the head the write encodes, measured by the length of the
// text the encoder took for it (as the read measures it). None when the env keeps no head contents.
std::shared_ptr<const LineageHeadContent> written_lineage_head(const V3CodecEnv& env,
                                                               const ProgramRunLineage& head,
                                                               std::size_t text_bytes) {
    if (!env.keep_head_content) return nullptr;
    return std::make_shared<const LineageHeadContent>(LineageHeadContent{head, text_bytes});
}

RunHeadContent project_run_head(const RunSegmentContent& head, bool measure) {
    RunHeadContent out{head.run(), head.journal(), head.lease, std::nullopt, head.publication.has_value(), std::nullopt, 0};
    if (head.publication) {
        out.holds_publication = true;
        if (!head.publication->commands.empty()) out.last_command = head.publication->commands.back();
        if (head.sequence == 1) out.migration_plan = head.publication->migration_plan;
    }
    if (head.is_reencoded_head) {
        out.is_reencoded_head = true;
        for (const auto& cmd : head.archived_commands) {
            if (!out.last_command || cmd.sequence() > out.last_command->sequence()) {
                out.last_command = cmd;
            }
        }
        if (head.archived_migration_plan) {
            out.migration_plan = head.archived_migration_plan;
        } else if (head.publication && head.publication->migration_plan) {
            out.migration_plan = head.publication->migration_plan;
        }
    }
    if (measure) {
        // The texts the content was made from: the head publication's, which holds the run record, the journal record,
        // the last command and the migration plan (a takeover head has none: its two records' own texts), and the
        // lease's.
        out.text_bytes = head.publication_text.has_value()
                             ? head.publication_text->size()
                             : canonical_length(out.run_record) + out.journal_record.serialize_canonical().size();
        if (out.lease) out.text_bytes += out.lease->serialize_canonical().size();
        if (head.is_reencoded_head) {
            if (head.archived_migration_plan) {
                out.text_bytes += head.archived_migration_plan->serialize_canonical().size();
            }
            if (out.last_command &&
                (!head.publication || head.publication->commands.empty() ||
                 out.last_command->sequence() != head.publication->commands.back().sequence())) {
                out.text_bytes += detail::CommandJournalEntryAccess::canonical_bytes(*out.last_command).size();
            }
        }
    }
    return out;
}

bool verify_segment_digest_proof(const V3LayoutSource& layout, ScopeCounters& counters, const SegmentKey& head_key,
                                 bool from_v2, std::uint64_t profile_id, std::uint64_t index_in_frame,
                                 std::uint64_t first_sequence,
                                 const std::vector<FrameSegmentDigest>& frame_digests,
                                 const ContentDigestProof& proof, const BatchKeptOverlay* batch_kept = nullptr,
                                 std::optional<std::uint64_t> expected_column_ordinal = std::nullopt) {
    if (frame_digests.empty() || proof.head_sequence != head_key.sequence ||
        frame_digests.back().sequence != head_key.sequence) {
        return false;
    }
    const std::uint64_t first_seq =
        expected_stream_first_sequence_for_kept(layout, StreamId{head_key.kind, head_key.subject}, from_v2,
                                                head_key.sequence, first_sequence);
    if (first_sequence != first_seq) return false;
    const std::vector<std::uint64_t> expected_self = expected_frame_sequences(
        head_key, SegmentHeader{profile_id, index_in_frame, 0, 0}, first_seq);
    if (!digests_cover_sequences(frame_digests, expected_self)) return false;

    if (head_key.kind == StreamKind::Relation || head_key.kind == StreamKind::Lineage) {
        const auto cols = layout.segment_columns(head_key);
        if (!cols.has_value()) return false;
        if (head_key.kind == StreamKind::Relation && cols->child_run_ordinal != proof.column_ordinal) return false;
        if (head_key.kind == StreamKind::Lineage && cols->generation_ordinal != proof.column_ordinal) return false;
    }
    if (expected_column_ordinal.has_value() && proof.column_ordinal != expected_column_ordinal) return false;

    std::vector<SegmentKey>  keys_to_fetch;
    std::vector<std::string> expected_digests;
    keys_to_fetch.reserve(frame_digests.size() + proof.peer_frame_digests.size());
    expected_digests.reserve(frame_digests.size() + proof.peer_frame_digests.size());
    for (const FrameSegmentDigest& d : frame_digests) {
        keys_to_fetch.push_back(SegmentKey{head_key.kind, head_key.subject, d.sequence});
        expected_digests.push_back(d.digest);
    }
    const std::size_t head_idx = frame_digests.size() - 1U;
    if (keys_to_fetch[head_idx] != head_key) return false;
    for (const auto& [peer_key, peer_digest] : proof.peer_frame_digests) {
        keys_to_fetch.push_back(peer_key);
        expected_digests.push_back(peer_digest);
    }

    if (batch_kept != nullptr) {
        std::vector<const BatchKeptOverlay::VerifiedSegmentMeta*> metas(keys_to_fetch.size(), nullptr);
        std::vector<SegmentKey>                                   missing_keys;
        std::vector<std::size_t>                                  missing_indices;
        for (std::size_t i = 0; i < keys_to_fetch.size(); ++i) {
            if (const auto* cached = batch_kept->find_segment_meta(keys_to_fetch[i])) {
                metas[i] = cached;
            } else {
                missing_keys.push_back(keys_to_fetch[i]);
                missing_indices.push_back(i);
            }
        }
        std::vector<std::optional<StoredSegment>> fetched;
        std::vector<std::string>                  computed_digests;
        std::vector<std::optional<std::size_t>>   miss_slot(keys_to_fetch.size());
        if (!missing_keys.empty()) {
            std::unique_ptr<SegmentSource> source = layout.open_point_read_source(head_key);
            if (!source) return false;
            fetched = source->fetch(missing_keys);
            if (fetched.size() != missing_keys.size()) return false;
            computed_digests.resize(fetched.size());
            for (std::size_t j = 0; j < fetched.size(); ++j) {
                if (!fetched[j].has_value() || fetched[j]->key != missing_keys[j]) return false;
                counters.digest_checks.fetch_add(1, std::memory_order_relaxed);
                computed_digests[j] = segment_digest(fetched[j]->segment);
                batch_kept->record_segment_meta(missing_keys[j], fetched[j]->segment.header,
                                                fetched[j]->peers, computed_digests[j]);
                metas[missing_indices[j]]     = batch_kept->find_segment_meta(missing_keys[j]);
                miss_slot[missing_indices[j]] = j;
            }
        }
        const auto meta_at = [&](std::size_t i, auto field_fn, auto fallback_fn) -> std::string_view {
            if (metas[i] != nullptr) return field_fn(*metas[i]);
            return fallback_fn(*miss_slot[i]);
        };
        const auto head_peers = [&]() -> std::optional<std::string_view> {
            const auto& peers_opt = (metas[head_idx] != nullptr) ? metas[head_idx]->peers : fetched[*miss_slot[head_idx]]->peers;
            return peers_opt ? std::optional<std::string_view>(*peers_opt) : std::nullopt;
        }();
        const std::optional<std::string_view> expected_peers =
            proof.target_peers ? std::optional<std::string_view>(*proof.target_peers) : std::nullopt;
        if (head_peers != expected_peers) return false;
        const std::string_view head_header =
            meta_at(head_idx, [](const auto& m) -> std::string_view { return m.header; },
                    [&](std::size_t j) -> std::string_view { return fetched[j]->segment.header; });
        try {
            const SegmentHeader hdr = decode_segment_header(head_header);
            if (hdr.profile_id != profile_id || hdr.index_in_frame != index_in_frame) return false;
        } catch (...) {
            return false;
        }
        for (std::size_t i = 0; i < keys_to_fetch.size(); ++i) {
            const std::string_view actual_digest =
                meta_at(i, [](const auto& m) -> std::string_view { return m.digest; },
                        [&](std::size_t j) -> std::string_view { return computed_digests[j]; });
            if (actual_digest != expected_digests[i]) return false;
        }
        counters.digest_kept.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    std::unique_ptr<SegmentSource> source = layout.open_point_read_source(head_key);
    if (!source) return false;
    std::vector<std::optional<StoredSegment>> fetched = source->fetch(keys_to_fetch);
    if (fetched.size() != keys_to_fetch.size()) return false;
    for (std::size_t i = 0; i < fetched.size(); ++i) {
        if (!fetched[i].has_value() || fetched[i]->key != keys_to_fetch[i]) return false;
    }
    if (fetched[head_idx]->peers != proof.target_peers) return false;
    try {
        const SegmentHeader hdr = decode_segment_header(fetched[head_idx]->segment.header);
        if (hdr.profile_id != profile_id || hdr.index_in_frame != index_in_frame) return false;
    } catch (...) {
        return false;
    }
    for (std::size_t i = 0; i < fetched.size(); ++i) {
        counters.digest_checks.fetch_add(1, std::memory_order_relaxed);
        if (segment_digest(fetched[i]->segment) != expected_digests[i]) return false;
    }
    counters.digest_kept.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool verify_content_digest_proof(const V3LayoutSource& layout, ScopeCounters& counters, const SegmentKey& head_key,
                                 bool from_v2, const KeptStream& held, const ContentDigestProof& proof,
                                 const BatchKeptOverlay* batch_kept = nullptr) {
    if (held.frame == nullptr || proof.head_sequence != held.head_sequence || proof.head_id != held.head_id) {
        return false;
    }
    return verify_segment_digest_proof(layout, counters, head_key, from_v2, held.profile_id, held.index_in_frame,
                                       held.frame->first_sequence, held.frame_digests, proof, batch_kept);
}

void stage_content_touch(const V3CodecEnv& env, KeptStream touch_key) noexcept {
    if (env.pending_keeps == nullptr || !env.can_keep_cold_reads()) return;
    try {
        // Recency only: the touch leaves the entry's data version as it is.
        touch_key.head_content.reset();
        touch_key.relation_content.reset();
        touch_key.frame.reset();
        touch_key.frame_digests.clear();
        env.pending_keeps->ops.push_back(PendingKeepOp{PendingKeepOp::Kind::Touch, std::move(touch_key)});
    } catch (...) {
    }
}

std::optional<ContentDigestProof> take_pending_digest_proof(
    const V3CodecEnv& env, std::uint64_t layout_serial, StreamId stream, std::uint64_t seq,
    std::string_view head_id) {
    if (env.pending_keeps == nullptr) return std::nullopt;
    const auto it = env.pending_keeps->proofs.find(std::pair{layout_serial, stream});
    if (it == env.pending_keeps->proofs.end() || it->second.head_sequence != seq || it->second.head_id != head_id) {
        return std::nullopt;
    }
    ContentDigestProof proof = std::move(it->second);
    env.pending_keeps->proofs.erase(it);
    return proof;
}

}  // namespace

bool run_record_is_its_stored_bytes(const ProgramRunRecord& record) {
    return !record.has_runtime_overlay() && !record.terminal_result().has_value();
}

std::shared_ptr<const RunHeadContent> find_v3_run_head_content(const V3LayoutSource& layout, const V3CodecEnv& env,
                                                               std::uint64_t run, const RunRef& ref) {
    KeptTable* const table = head_content_table(layout, env);
    if (table == nullptr) return nullptr;
    ScopeCounters& counters = CodecKeptAccess::counters(*env.kept_owner);
    const StreamId stream{StreamKind::Run, run};
    if (layout.has_data_version()) {
        const std::optional<std::uint64_t> dv = call_data_version(layout, env);
        // A use compares the held entry's sequence and head id with the ref, and NOT its profile id or index in frame:
        // those come from the head's stored header, which a use does not fetch.
        std::optional<KeptStream> found;
        if (dv.has_value()) found = table->find_content(layout.serial(), stream, ref, *dv);
        if (!found.has_value()) {
            counters.content_decoded.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        counters.content_hits.fetch_add(1, std::memory_order_relaxed);
        counters.kept.fetch_add(1, std::memory_order_relaxed);
        std::shared_ptr<const RunHeadContent> content = std::move(found->head_content);
        stage_content_touch(env, std::move(*found));
        return content;
    }
    auto found = table->find_content_with_proof(layout.serial(), stream, ref);
    if (!found.has_value() ||
        !verify_content_digest_proof(layout, counters, SegmentKey{StreamKind::Run, run, ref.sequence}, ref.from_v2,
                                     found->first, found->second, env.batch_kept)) {
        counters.content_decoded.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    counters.content_hits.fetch_add(1, std::memory_order_relaxed);
    counters.kept.fetch_add(1, std::memory_order_relaxed);
    std::shared_ptr<const RunHeadContent> content = std::move(found->first.head_content);
    stage_content_touch(env, std::move(found->first));
    return content;
}

std::shared_ptr<const RelationHeadContent> find_v3_relation_head_content(const V3LayoutSource& layout,
                                                                         const V3CodecEnv& env, RelationSubject parent,
                                                                         const RelationRef& ref) {
    KeptTable* const table = head_content_table(layout, env);
    if (table == nullptr) return nullptr;
    ScopeCounters& counters = CodecKeptAccess::counters(*env.kept_owner);
    const StreamId stream{StreamKind::Relation, parent.ordinal};
    if (layout.has_data_version()) {
        const std::optional<std::uint64_t> dv = call_data_version(layout, env);
        // A use compares what a run head's use compares (find_v3_run_head_content), with the whole relation ref: this
        // store's commits move it whenever they append to the relation stream, and rewrite none of the rows the head's
        // checks read.
        std::optional<KeptStream> found;
        if (dv.has_value()) found = table->find_relation_content(layout.serial(), stream, ref, *dv);
        if (!found.has_value()) {
            counters.relation_content_decoded.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        counters.relation_content_hits.fetch_add(1, std::memory_order_relaxed);
        counters.kept.fetch_add(1, std::memory_order_relaxed);
        std::shared_ptr<const RelationHeadContent> content = std::move(found->relation_content);
        stage_content_touch(env, std::move(*found));
        return content;
    }
    auto found = table->find_relation_content_with_proof(layout.serial(), stream, ref);
    if (!found.has_value() ||
        !verify_content_digest_proof(layout, counters, SegmentKey{StreamKind::Relation, parent.ordinal, ref.sequence},
                                     ref.from_v2, found->first, found->second, env.batch_kept)) {
        counters.relation_content_decoded.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    counters.relation_content_hits.fetch_add(1, std::memory_order_relaxed);
    counters.kept.fetch_add(1, std::memory_order_relaxed);
    std::shared_ptr<const RelationHeadContent> content = std::move(found->first.relation_content);
    stage_content_touch(env, std::move(found->first));
    return content;
}

std::shared_ptr<const RelationHeadContent> project_and_keep_v3_relation_head(const V3LayoutSource& layout,
                                                                             const V3CodecEnv& env,
                                                                             RelationSubject parent,
                                                                             const RelationRef& ref,
                                                                             const ProgramChildRelationHead& head) {
    const bool keep =
        head_content_table(layout, env) != nullptr && env.pending_keeps != nullptr && env.can_keep_cold_reads();
    auto content =
        std::make_shared<const RelationHeadContent>(RelationHeadContent{
            head, keep ? detail::ChildRelationHeadAccess::canonical_bytes(head).size() : 0});
    if (!keep) return content;
    try {
        const StreamId stream{StreamKind::Relation, parent.ordinal};
        std::optional<std::uint64_t>      dv;
        std::optional<ContentDigestProof> proof;
        if (layout.has_data_version()) {
            dv = call_data_version(layout, env);
            if (!dv.has_value()) return content;
        } else {
            proof = take_pending_digest_proof(env, layout.serial(), stream, ref.sequence, ref.head_id);
            if (!proof.has_value()) return content;
        }
        PendingKeepOp op;
        op.kind                        = PendingKeepOp::Kind::AttachContent;
        op.entry.layout_serial         = layout.serial();
        op.entry.stream                = stream;
        op.entry.head_sequence         = ref.sequence;
        op.entry.head_id               = ref.head_id;
        op.entry.relation_content      = content;
        op.entry.relation_content_ref  = ref;
        op.entry.content_data_version  = dv;
        op.digest_proof                = std::move(proof);
        env.pending_keeps->ops.push_back(std::move(op));
    } catch (...) {
    }
    return content;
}

std::shared_ptr<const LineageHeadContent> find_v3_lineage_head_content(const V3LayoutSource& layout,
                                                                       const V3CodecEnv& env,
                                                                       std::uint64_t lineage,
                                                                       const LineageRef& ref) {
    KeptTable* const table = head_content_table(layout, env);
    if (table == nullptr) return nullptr;
    ScopeCounters& counters = CodecKeptAccess::counters(*env.kept_owner);
    const StreamId stream{StreamKind::Lineage, lineage};
    if (layout.has_data_version()) {
        const std::optional<std::uint64_t> dv = call_data_version(layout, env);
        std::optional<std::pair<KeptStream, std::shared_ptr<const LineageHeadContent>>> found;
        if (dv.has_value()) found = table->find_lineage_content(layout.serial(), stream, ref, *dv);
        if (!found.has_value()) return nullptr;
        counters.kept.fetch_add(1, std::memory_order_relaxed);
        std::shared_ptr<const LineageHeadContent> content = std::move(found->second);
        stage_content_touch(env, std::move(found->first));
        return content;
    }
    auto found = table->find_lineage_content_with_proof(layout.serial(), stream, ref);
    if (!found.has_value() ||
        !verify_content_digest_proof(layout, counters, SegmentKey{StreamKind::Lineage, lineage, ref.sequence},
                                     ref.from_v2, std::get<0>(*found), std::get<2>(*found), env.batch_kept)) {
        return nullptr;
    }
    counters.kept.fetch_add(1, std::memory_order_relaxed);
    std::shared_ptr<const LineageHeadContent> content = std::move(std::get<1>(*found));
    stage_content_touch(env, std::move(std::get<0>(*found)));
    return content;
}

std::shared_ptr<const LineageHeadContent> project_and_keep_v3_lineage_head(const V3LayoutSource& layout,
                                                                           const V3CodecEnv& env,
                                                                           std::uint64_t lineage,
                                                                           const LineageRef& ref,
                                                                           const ProgramRunLineage& head) {
    const bool keep =
        head_content_table(layout, env) != nullptr && env.pending_keeps != nullptr && env.can_keep_cold_reads();
    auto content = std::make_shared<const LineageHeadContent>(
        LineageHeadContent{head, keep ? detail::RunLineageAccess::canonical_bytes(head).size() : 0});
    if (!keep) return content;
    try {
        const StreamId stream{StreamKind::Lineage, lineage};
        std::optional<std::uint64_t>      dv;
        std::optional<ContentDigestProof> proof;
        if (layout.has_data_version()) {
            dv = call_data_version(layout, env);
            if (!dv.has_value()) return content;
        } else {
            proof = take_pending_digest_proof(env, layout.serial(), stream, ref.sequence, ref.head_id);
            if (!proof.has_value()) return content;
        }
        PendingKeepOp op;
        op.kind                 = PendingKeepOp::Kind::AttachLineageContent;
        op.entry.layout_serial  = layout.serial();
        op.entry.stream         = stream;
        op.entry.head_sequence  = ref.sequence;
        op.entry.head_id        = ref.head_id;
        op.lineage_content      = content;
        op.lineage_ref          = ref;
        op.lineage_data_version = dv;
        op.digest_proof         = std::move(proof);
        env.pending_keeps->ops.push_back(std::move(op));
    } catch (...) {
    }
    return content;
}

std::shared_ptr<const RunHeadContent> project_and_keep_v3_run_head(const V3LayoutSource& layout, const V3CodecEnv& env,
                                                                  std::uint64_t run, const RunRef& ref,
                                                                  const RunSegmentContent& head) {
    const bool keep =
        head_content_table(layout, env) != nullptr && env.pending_keeps != nullptr && env.can_keep_cold_reads();
    auto content = std::make_shared<const RunHeadContent>(project_run_head(head, keep));
    if (!keep) return content;
    try {
        const StreamId stream{StreamKind::Run, run};
        std::optional<std::uint64_t>      dv;
        std::optional<ContentDigestProof> proof;
        if (layout.has_data_version()) {
            dv = call_data_version(layout, env);
            if (!dv.has_value()) return content;
        } else {
            proof = take_pending_digest_proof(env, layout.serial(), stream, ref.sequence, ref.head_id);
            if (!proof.has_value()) return content;
        }
        PendingKeepOp op;
        op.kind                       = PendingKeepOp::Kind::AttachContent;
        op.entry.layout_serial        = layout.serial();
        op.entry.stream               = stream;
        op.entry.head_sequence        = ref.sequence;
        op.entry.head_id              = ref.head_id;
        op.entry.head_content         = content;
        op.entry.content_ref          = ref;
        op.entry.content_data_version = dv;
        op.digest_proof               = std::move(proof);
        env.pending_keeps->ops.push_back(std::move(op));
    } catch (...) {
    }
    return content;
}

std::shared_ptr<const RunHeadContent> project_v3_run_head_unkept(const RunSegmentContent& head) {
    return std::make_shared<const RunHeadContent>(project_run_head(head, false));
}

void discard_pending_keeps_for_stream(const V3CodecEnv& env, StreamId stream) noexcept {
    if (env.pending_keeps == nullptr) return;
    const auto op_stream = [](const PendingKeepOp& op) noexcept -> StreamId {
        if (op.kind == PendingKeepOp::Kind::TouchClosed) return op.closed_key.stream;
        if (op.kind == PendingKeepOp::Kind::AttachChildRelation && op.kept_child_relation.has_value()) {
            return StreamId{StreamKind::Relation, op.kept_child_relation->key.parent_ordinal};
        }
        return op.entry.stream;
    };
    auto& ops = env.pending_keeps->ops;
    ops.erase(
        std::remove_if(ops.begin(), ops.end(), [&](const PendingKeepOp& op) { return op_stream(op) == stream; }),
        ops.end());
    auto& proofs = env.pending_keeps->proofs;
    for (auto it = proofs.begin(); it != proofs.end();) {
        if (it->first.second == stream) {
            it = proofs.erase(it);
        } else {
            ++it;
        }
    }
}

std::shared_ptr<const ProgramRunGeneration> find_v3_generation_content(
    const V3LayoutSource& layout, const V3CodecEnv& env, std::uint64_t lineage, const LineageRef& ref,
    std::uint64_t generation, std::uint64_t segment_sequence) {
    if (segment_sequence > ref.sequence) return nullptr;
    KeptTable* const table = head_content_table(layout, env);
    if (table == nullptr) return nullptr;
    const auto owner = layout.lineage_owner(lineage);
    if (!owner) return nullptr;
    ScopeCounters& counters = CodecKeptAccess::counters(*env.kept_owner);
    if (layout.has_data_version()) {
        const std::optional<std::uint64_t> dv = call_data_version(layout, env);
        if (!dv.has_value()) return nullptr;
        std::shared_ptr<const ProgramRunGeneration> found =
            table->find_generation_versioned(layout.serial(), lineage, ref, generation, segment_sequence, *dv);
        if (found == nullptr || layout.find_lineage(*owner, found->lineage_id()) != std::optional<std::uint64_t>(lineage)) {
            return nullptr;
        }
        counters.kept.fetch_add(1, std::memory_order_relaxed);
        return found;
    }
    std::optional<KeptTable::KeptGenerationContent> found =
        table->find_generation_with_proof(layout.serial(), lineage, generation, segment_sequence);
    if (!found.has_value() ||
        (segment_sequence == ref.sequence && found->digest_proof->head_id != ref.head_id) ||
        layout.find_lineage(*owner, found->generation->lineage_id()) != std::optional<std::uint64_t>(lineage) ||
        !verify_segment_digest_proof(
            layout, counters, SegmentKey{StreamKind::Lineage, lineage, segment_sequence}, ref.from_v2,
            found->profile_id, found->index_in_frame, found->first_sequence, found->frame_digests,
            *found->digest_proof, env.batch_kept, generation)) {
        return nullptr;
    }
    counters.kept.fetch_add(1, std::memory_order_relaxed);
    return std::move(found->generation);
}

std::shared_ptr<const ProgramChildRelation> find_v3_child_relation_content(
    const V3LayoutSource& layout, const V3CodecEnv& env, RelationSubject parent, const RelationRef& ref,
    std::uint64_t child_run, std::uint64_t segment_sequence) {
    if (layout.has_external_writers() || segment_sequence == 0 || segment_sequence > ref.sequence ||
        !layout.has_data_version()) {
        return nullptr;
    }
    KeptTable* const table = head_content_table(layout, env);
    if (table == nullptr) return nullptr;
    const std::optional<std::uint64_t> dv = call_data_version(layout, env);
    if (!dv.has_value()) return nullptr;
    std::shared_ptr<const ProgramChildRelation> found =
        table->find_child_relation_versioned(layout.serial(), parent.ordinal, ref, child_run, segment_sequence, *dv);
    if (found == nullptr) return nullptr;
    const auto owner = layout.run_owner(parent.ordinal);
    if (!owner ||
        layout.find_run(*owner, found->child_run_id()) != std::optional<std::uint64_t>(child_run) ||
        !layout.has_child_row(*owner, parent, child_run, segment_sequence)) {
        return nullptr;
    }
    CodecKeptAccess::counters(*env.kept_owner).kept.fetch_add(1, std::memory_order_relaxed);
    return found;
}

void keep_v3_child_relation_content(const V3LayoutSource& layout, const V3CodecEnv& env, RelationSubject parent,
                                    const RelationRef& ref, std::uint64_t child_run, std::uint64_t segment_sequence,
                                    const ProgramChildRelation& row) {
    if (layout.has_external_writers() || segment_sequence == 0 || segment_sequence > ref.sequence ||
        !layout.has_data_version()) {
        return;
    }
    if (head_content_table(layout, env) == nullptr || env.pending_keeps == nullptr || !env.can_keep_cold_reads()) {
        return;
    }
    try {
        const std::optional<std::uint64_t> dv = call_data_version(layout, env);
        if (!dv.has_value()) return;
        KeptChildRelationContent kc;
        kc.key              = ChildRelationKey{layout.serial(), parent.ordinal, child_run};
        kc.segment_sequence = segment_sequence;
        if (segment_sequence == ref.sequence) kc.head_id = ref.head_id;
        kc.data_version     = dv;
        kc.row              = std::make_shared<const ProgramChildRelation>(row);
        kc.text_bytes       = detail::ChildRelationAccess::canonical_bytes(row).size();
        PendingKeepOp op;
        op.kind                = PendingKeepOp::Kind::AttachChildRelation;
        op.entry.layout_serial = layout.serial();
        op.entry.stream        = StreamId{StreamKind::Relation, parent.ordinal};
        op.entry.head_sequence = ref.sequence;
        op.entry.head_id       = ref.head_id;
        op.kept_child_relation = std::move(kc);
        env.pending_keeps->ops.push_back(std::move(op));
    } catch (...) {
    }
}

namespace {

// ---------------------------------------------------------------------------------------------------------------------
// One transaction being encoded: a snapshot of the touched streams, one encoder segment per stream in the scope the
// stream's next segment is written in, and what is needed to turn the encoder's entries into stored segments.
// ---------------------------------------------------------------------------------------------------------------------

[[nodiscard]] std::uint64_t require_write_profile_id(const V3CodecEnv& codec_env) {
    if (!codec_env.write_profile_id.has_value()) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownProfile,
                            "V3CodecEnv does not hold an interned write profile id");
    }
    return *codec_env.write_profile_id;
}

#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
class PromoteStreamAction final : public CommitAction {
public:
    PromoteStreamAction(std::shared_ptr<StreamWriteHandle> handle, std::uint64_t sequence, std::string head_id)
        : handle_(std::move(handle)), sequence_(sequence), head_id_(std::move(head_id)) {}
    void run() const noexcept override {
        try {
            if (handle_) handle_->promote(StreamPosition{sequence_, head_id_});
        } catch (...) {
        }
    }

private:
    std::shared_ptr<StreamWriteHandle> handle_;
    std::uint64_t                      sequence_ = 0;
    std::string                        head_id_;
};
#endif

class NullSegmentSource final : public SegmentSource {
public:
    std::vector<std::optional<StoredSegment>> fetch(std::span<const SegmentKey>) override {
        throw std::logic_error("unexpected segment fetch on new empty stream");
    }
    [[nodiscard]] std::uint64_t stream_first_sequence(StreamKind, std::uint64_t) const override { return 1; }
};

class Transaction {
    struct Slot {
        StreamId                        id;
        std::size_t                     segment = 0;
        std::uint64_t                   sequence = 0;
        std::uint64_t                   index_in_frame = 0;
        std::uint64_t                   first_sequence = 1;
        CheckedFrame                    frame;  // what the scope was made from: see record_v3::CheckedWriteScope
        std::vector<FrameSegmentDigest> frame_digests;
        std::optional<StreamHead>       committed_head;
        std::string                     committed_head_id;
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
        std::shared_ptr<StreamWriteHandle> stream_handle;
#else
        std::shared_ptr<void>              stream_handle;
#endif
    };

public:
    struct SplitTag {};
    struct PhaseStreamSpec {
        StreamId      id;
        bool          exists_in_layout = true;
        std::uint64_t initial_sequence = 1;
    };

    Transaction(const V3CodecEnv& codec_env, const V3LayoutSource& layout, const std::vector<StreamId>& streams,
                const std::map<StreamId, std::uint64_t>& initial_sequences = {})
        : rules_(codec_env.rules),
          profiles_(codec_env.profiles),
          profile_id_(require_write_profile_id(codec_env)),
          env_(codec_env.read_env),
          layout_serial_(layout.serial()),
          has_external_writers_(layout.has_external_writers()),
          keep_head_content_(codec_env.keep_head_content),
          has_data_version_(layout.has_data_version()),
          table_(codec_env.kept_owner != nullptr ? CodecKeptAccess::get(*codec_env.kept_owner).table : nullptr),
          stream_cache_(codec_env.stream_cache),
          stream_cache_key_(codec_env.stream_cache_key),
          source_(layout.open_write_source(streams)),
          encoder_(RecordLimits{codec_env.rules.max_depth}) {
        if (!source_) {
            throw std::logic_error("layout.open_write_source returned null");
        }
        if (codec_env.enable_shared_blobs && codec_env.shared_blob_threshold_bytes > 0) {
            blob_stager_.emplace(codec_env.shared_blob_threshold_bytes, codec_env.shared_blob_write_memo.get());
            encoder_.set_shared_blob_stager(profiles_.at(profile_id_).container_version, &*blob_stager_);
        }
        refresh_data_version(layout);
        std::vector<PhaseStreamSpec> specs;
        specs.reserve(streams.size());
        for (const StreamId& id : streams) {
            const auto          init_it  = initial_sequences.find(id);
            const std::uint64_t init_seq = (init_it != initial_sequences.end()) ? init_it->second : 1;
            specs.push_back(PhaseStreamSpec{id, true, init_seq});
        }
        append_streams(codec_env, layout, *source_, specs);
    }

    Transaction(SplitTag, const V3CodecEnv& codec_env, const V3LayoutSource& layout)
        : rules_(codec_env.rules),
          profiles_(codec_env.profiles),
          profile_id_(require_write_profile_id(codec_env)),
          env_(codec_env.read_env),
          layout_serial_(layout.serial()),
          has_external_writers_(layout.has_external_writers()),
          keep_head_content_(codec_env.keep_head_content),
          has_data_version_(layout.has_data_version()),
          table_(codec_env.kept_owner != nullptr ? CodecKeptAccess::get(*codec_env.kept_owner).table : nullptr),
          stream_cache_(codec_env.stream_cache),
          stream_cache_key_(codec_env.stream_cache_key),
          encoder_(RecordLimits{codec_env.rules.max_depth}) {
        if (codec_env.enable_shared_blobs && codec_env.shared_blob_threshold_bytes > 0) {
            blob_stager_.emplace(codec_env.shared_blob_threshold_bytes, codec_env.shared_blob_write_memo.get());
            encoder_.set_shared_blob_stager(profiles_.at(profile_id_).container_version, &*blob_stager_);
        }
        refresh_data_version(layout);
    }

    void refresh_data_version(const V3LayoutSource& layout) {
        if (table_ != nullptr && layout_serial_ != 0 && table_->budget() != 0 &&
            (has_external_writers_ || keep_head_content_) && has_data_version_) {
            data_version_ = effective_data_version(layout);
        }
    }

    std::vector<std::size_t> add_phase_streams(const V3CodecEnv& codec_env, const V3LayoutSource& layout,
                                               std::span<const PhaseStreamSpec> specs) {
        if (codec_construction(profiles_.at(profile_id_).codec_id, rules_) == CodecConstruction::StreamedZstd) {
            throw RecordV3Error(RecordV3ErrorCode::CodecUnavailable,
                                "split-phase transaction does not support streamed zstd");
        }
        std::vector<StreamId> existing;
        for (const PhaseStreamSpec& spec : specs) {
            if (spec.exists_in_layout) existing.push_back(spec.id);
        }
        std::unique_ptr<SegmentSource> phase_source;
        if (!existing.empty()) {
            phase_source = layout.open_write_source(existing);
            if (!phase_source) {
                throw std::logic_error("layout.open_write_source returned null");
            }
        }
        NullSegmentSource        empty_source;
        SegmentSource&           seg_source = phase_source ? *phase_source : empty_source;
        const std::size_t        start_idx  = slots_.size();
        append_streams(codec_env, layout, seg_source, specs);
        std::vector<std::size_t> added(slots_.size() - start_idx);
        for (std::size_t i = 0; i < added.size(); ++i) added[i] = start_idx + i;
        return added;
    }

    void bind_slot_subject(std::size_t slot_index, std::uint64_t subject) {
        slots_.at(slot_index).id.subject = subject;
    }

    [[nodiscard]] std::size_t segment_at(std::size_t slot_index) const { return slots_.at(slot_index).segment; }

    [[nodiscard]] std::size_t segment(StreamKind kind, std::uint64_t subject) const { return slot(kind, subject).segment; }
    [[nodiscard]] std::uint64_t sequence(StreamKind kind, std::uint64_t subject) const {
        return slot(kind, subject).sequence;
    }
    [[nodiscard]] std::uint64_t first_sequence(StreamKind kind, std::uint64_t subject) const {
        return slot(kind, subject).first_sequence;
    }
    [[nodiscard]] bool has_committed_head(StreamKind kind, std::uint64_t subject) const {
        return slot(kind, subject).committed_head.has_value();
    }
    [[nodiscard]] TransactionEncoder& encoder() noexcept { return encoder_; }

    /// The segment of the one stream of `kind` the transaction touches; none when it touches no one or several: the store
    /// names the segment of each stream, and the encoder never chooses a subject.
    [[nodiscard]] SegmentRouter router() const {
        return [this](StreamKind kind) -> std::optional<std::size_t> {
            std::optional<std::size_t> found;
            for (const Slot& candidate : slots_) {
                if (candidate.id.kind != kind) continue;
                if (found) return std::nullopt;
                found = candidate.segment;
            }
            return found;
        };
    }

    /// Makes the planned segment of the stream advance the stream's kept scope when its stage commits: the new head is
    /// the record `head_id` names, and the segment's visible entries are the encoder's own. Call after emit(). The entry
    /// holds the frame only.
    void keep(WritePlan& plan, StreamKind kind, std::uint64_t subject, std::string head_id) const {
        keep_entry(plan, kind, subject, std::move(head_id), [](KeptStream&) {});
    }

    /// As keep() for run stream `run`, and `content` (made from what the write holds; null for none) is kept beside the
    /// frame under `content_ref` (the ref the write moves to) and the data version the write read, when the env keeps
    /// head contents and the entry with it fits the budget; the frame is kept without it otherwise.
    void keep_run(WritePlan& plan, std::uint64_t run, std::string head_id, RunRef content_ref,
                  std::shared_ptr<const RunHeadContent> content) const {
        keep_entry(plan, StreamKind::Run, run, std::move(head_id), [&](KeptStream& entry) {
            if (content == nullptr) return;
            entry.head_content = std::move(content);
            entry.content_ref  = std::move(content_ref);
        });
    }

    /// As keep_run() for relation stream `subject`: `content` is the head record the write encodes, kept under
    /// `content_ref` (the relation ref the write moves to).
    void keep_relation(WritePlan& plan, std::uint64_t subject, std::string head_id, RelationRef content_ref,
                       std::shared_ptr<const RelationHeadContent> content,
                       std::optional<std::uint64_t>               child_ordinal    = std::nullopt,
                       std::shared_ptr<const ProgramChildRelation> child_row       = nullptr,
                       std::size_t                                child_text_bytes = 0) const {
        keep_entry(
            plan, StreamKind::Relation, subject, std::move(head_id),
            [&](KeptStream& entry) {
                if (content == nullptr) return;
                entry.relation_content     = std::move(content);
                entry.relation_content_ref = std::move(content_ref);
            },
            std::nullopt, nullptr, nullptr, 0, child_ordinal, std::move(child_row), child_text_bytes);
    }

    /// As keep_relation() for lineage stream `subject`: `content` is the head record the write encodes, kept under
    /// `content_ref` (the lineage ref the write moves to).
    void keep_lineage(WritePlan& plan, std::uint64_t subject, std::string head_id, LineageRef content_ref,
                      std::shared_ptr<const LineageHeadContent> content,
                      std::shared_ptr<const ProgramRunGeneration> generation = nullptr,
                      std::size_t generation_text_bytes = 0) const {
        keep_entry(
            plan, StreamKind::Lineage, subject, std::move(head_id), [](KeptStream&) {}, std::move(content_ref),
            std::move(content), std::move(generation), generation_text_bytes);
    }

private:
    // The body of keep(), keep_run(), keep_relation() and keep_lineage(): `attach` puts the one content of the
    // stream's kind on the entry when the env keeps head contents; the entry's content is then stamped with the data
    // version the write read.
    template <typename Attach>
    void keep_entry(WritePlan& plan, StreamKind kind, std::uint64_t subject, std::string head_id, Attach&& attach,
                    std::optional<LineageRef>                   lineage_ref           = std::nullopt,
                    std::shared_ptr<const LineageHeadContent>   lineage_content       = nullptr,
                    std::shared_ptr<const ProgramRunGeneration> generation            = nullptr,
                    std::size_t                                 generation_text_bytes = 0,
                    std::optional<std::uint64_t>                child_ordinal         = std::nullopt,
                    std::shared_ptr<const ProgramChildRelation> child_row             = nullptr,
                    std::size_t                                 child_text_bytes      = 0) const {
        const bool track_data_version = (has_external_writers_ || keep_head_content_) && has_data_version_;
        if (table_ == nullptr || layout_serial_ == 0 || table_->budget() == 0 ||
            (track_data_version && !data_version_.has_value()) ||
            codec_construction(profiles_.at(profile_id_).codec_id, rules_) == CodecConstruction::StreamedZstd) {
            return;
        }
        const Slot&                held = slot(kind, subject);
        CheckedRunPtr              run = encoder_.visible_run(held.segment);
        CheckedRunPtr              first_run = held.sequence == held.first_sequence ? run : held.frame.first;
        std::vector<CheckedRunPtr> runs;
        std::uint64_t              frame_start = held.sequence;
        if (held.index_in_frame != 0) {
            runs = held.frame.runs;
            frame_start = held.frame.frame_start;
        }
        runs.push_back(std::move(run));
        PlannedSegment& planned = planned_at(plan, kind, subject);
        KeptStream      entry;
        entry.layout_serial = layout_serial_;
        entry.stream = held.id;
        entry.head_sequence = held.sequence;
        entry.head_id = std::move(head_id);
        entry.profile_id = profile_id_;
        entry.index_in_frame = held.index_in_frame;
        entry.data_version   = data_version_;
        if (has_external_writers_) {
            std::vector<FrameSegmentDigest> digests = held.frame_digests;
            digests.push_back(FrameSegmentDigest{held.sequence, segment_digest(planned.segment)});
            if (!digests_cover_sequences(
                    digests, expected_frame_sequences(planned.key, SegmentHeader{profile_id_, held.index_in_frame, 0, 0},
                                                      held.first_sequence))) {
                return;
            }
            entry.frame_digests = std::move(digests);
        }
        const bool keep_side_content =
            keep_head_content_ && (has_external_writers_ || has_data_version_) &&
            (!has_data_version_ || data_version_.has_value());
        std::optional<ContentDigestProof>               digest_proof;
        std::optional<KeptTable::KeptGenerationContent> kept_generation;
        std::optional<KeptChildRelationContent>         kept_child_relation;
        if (keep_side_content) {
            attach(entry);
            if (has_data_version_) {
                if (entry.has_content()) entry.content_data_version = data_version_;
            } else if (entry.has_content() || lineage_content != nullptr || generation != nullptr) {
                digest_proof = build_write_digest_proof(plan, kind, planned, held, entry.head_id);
                if (!digest_proof.has_value()) {
                    entry.head_content.reset();
                    entry.content_ref.reset();
                    entry.relation_content.reset();
                    entry.relation_content_ref.reset();
                    lineage_ref.reset();
                    lineage_content.reset();
                    generation.reset();
                }
            }
            if (generation != nullptr && (has_data_version_ ? data_version_.has_value() : digest_proof.has_value())) {
                KeptTable::KeptGenerationContent kg;
                kg.key              = KeptTable::GenerationKey{layout_serial_, subject, generation->generation()};
                kg.segment_sequence = held.sequence;
                kg.head_id          = entry.head_id;
                kg.profile_id       = profile_id_;
                kg.index_in_frame   = held.index_in_frame;
                kg.first_sequence   = held.first_sequence;
                kg.frame_digests    = entry.frame_digests;
                kg.data_version     = data_version_;
                kg.digest_proof     = digest_proof;
                kg.generation       = std::move(generation);
                kg.text_bytes       = generation_text_bytes;
                kept_generation     = std::move(kg);
            }
            if (!has_external_writers_ && has_data_version_ && data_version_.has_value() && child_ordinal.has_value() &&
                child_row != nullptr) {
                KeptChildRelationContent kc;
                kc.key              = ChildRelationKey{layout_serial_, subject, *child_ordinal};
                kc.segment_sequence = held.sequence;
                kc.head_id          = entry.head_id;
                kc.data_version     = data_version_;
                kc.row              = std::move(child_row);
                kc.text_bytes       = child_text_bytes;
                kept_child_relation = std::move(kc);
            }
        } else {
            lineage_ref.reset();
            lineage_content.reset();
            generation.reset();
            child_row.reset();
        }
        entry.fit();
        entry.frame          = CheckedFrame::make(std::move(first_run), std::move(runs), frame_start, held.first_sequence);
        if (entry.has_content() && entry.byte_size() > table_->budget()) {
            entry.head_content.reset();
            entry.content_ref.reset();
            entry.relation_content.reset();
            entry.relation_content_ref.reset();
            entry.content_data_version.reset();
            if (lineage_content == nullptr && !kept_generation.has_value()) digest_proof.reset();
        }
        planned.kept = std::make_shared<const AdvanceKept>(
            table_, std::move(entry), planned.segment, std::move(lineage_ref), std::move(lineage_content),
            data_version_, std::move(digest_proof), std::move(kept_generation), std::move(kept_child_relation));
    }

    std::optional<ContentDigestProof> build_write_digest_proof(const WritePlan& plan, StreamKind kind,
                                                               const PlannedSegment& planned, const Slot& held,
                                                               const std::string& head_id) const {
        try {
            ContentDigestProof proof;
            proof.head_sequence = held.sequence;
            proof.head_id       = head_id;
            if (!planned.columns.peers.empty()) {
                proof.target_peers = encode_transaction_peers(env_.schema(), planned.columns.peers);
            }
            if (kind == StreamKind::Relation) {
                proof.column_ordinal = planned.columns.child_run_ordinal;
            } else if (kind == StreamKind::Lineage) {
                proof.column_ordinal = planned.columns.generation_ordinal;
            }
            std::vector<std::pair<SegmentKey, std::string>> peer_digests;
            for (const TransactionPeer& peer : planned.columns.peers) {
                const Slot&           peer_slot    = slot(peer.kind, peer.subject);
                const PlannedSegment& peer_planned = planned_at(const_cast<WritePlan&>(plan), peer.kind, peer.subject);
                if (peer_slot.sequence != peer.sequence) return std::nullopt;
                std::vector<FrameSegmentDigest> pd = peer_slot.frame_digests;
                pd.push_back(FrameSegmentDigest{peer_slot.sequence, segment_digest(peer_planned.segment)});
                if (!digests_cover_sequences(
                        pd, expected_frame_sequences(
                                peer_planned.key, SegmentHeader{profile_id_, peer_slot.index_in_frame, 0, 0},
                                peer_slot.first_sequence))) {
                    return std::nullopt;
                }
                for (FrameSegmentDigest& d : pd) {
                    peer_digests.emplace_back(SegmentKey{peer.kind, peer.subject, d.sequence}, std::move(d.digest));
                }
            }
            if (!peer_digests.empty()) {
                std::sort(peer_digests.begin(), peer_digests.end(),
                          [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
                for (auto& entry : peer_digests) {
                    if (!proof.peer_frame_digests.empty() && proof.peer_frame_digests.back().first == entry.first) {
                        if (proof.peer_frame_digests.back().second != entry.second) return std::nullopt;
                    } else {
                        proof.peer_frame_digests.push_back(std::move(entry));
                    }
                }
            }
            return proof;
        } catch (...) {
            return std::nullopt;
        }
    }

public:
    /// Attaches a post-commit ContextCache promotion action for a streamed segment; no-op for codec 0.
    void bind_stream_promote(WritePlan& plan, StreamKind kind, std::uint64_t subject, std::string head_id) const {
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
        const Slot& held = slot(kind, subject);
        if (!held.stream_handle) return;
        PlannedSegment& planned = planned_at(plan, kind, subject);
        planned.stream_promote  = std::make_shared<PromoteStreamAction>(
            held.stream_handle, held.sequence, std::move(head_id));
#else
        (void)plan;
        (void)kind;
        (void)subject;
        (void)head_id;
#endif
    }

    /// Makes the planned segment of the stream remove the stream's kept entry when its stage commits. Call after emit().
    void release(WritePlan& plan, StreamKind kind, std::uint64_t subject) const {
        if (table_ == nullptr || layout_serial_ == 0) {
            return;
        }
        const Slot&     held = slot(kind, subject);
        PlannedSegment& planned = planned_at(plan, kind, subject);
        planned.kept = std::make_shared<const ReleaseKept>(table_, layout_serial_, held.id, planned.segment);
    }

    /// The stored segments, with the peers column of each.
    void emit(WritePlan& plan) {
        auto entries      = encoder_.take_entries();
        auto blob_digests = encoder_.take_segment_blob_digests();
        if (blob_stager_.has_value()) {
            std::vector<std::vector<std::string>> surviving;
            surviving.reserve(slots_.size());
            for (const Slot& candidate : slots_) {
                surviving.push_back(blob_digests.at(candidate.segment));
            }
            plan.staged_blobs = blob_stager_->take_staged_blobs(surviving);
        }
        const CodecConstruction construction = codec_construction(profiles_.at(profile_id_).codec_id, rules_);
        for (Slot& candidate : slots_) {
            PlannedSegment planned;
            planned.key          = SegmentKey{candidate.id.kind, candidate.id.subject, candidate.sequence};
            planned.entries      = std::move(entries.at(candidate.segment));
            planned.blob_digests = std::move(blob_digests.at(candidate.segment));
            if (construction == CodecConstruction::None) {
                planned.segment = encode_segment(profile_id_, candidate.index_in_frame, planned.entries, profiles_, rules_);
            } else {
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
                if (stream_cache_ == nullptr) {
                    throw RecordV3Error(RecordV3ErrorCode::CodecUnavailable,
                                        "this writer has no streamed context cache");
                }
                const std::string stream_key =
                    stream_cache_key_ ? stream_cache_key_(candidate.id.kind, candidate.id.subject)
                                      : (std::to_string(static_cast<int>(candidate.id.kind)) + ":" +
                                         std::to_string(candidate.id.subject));
                const std::string                  head_id = candidate.committed_head_id;
                const std::optional<StreamHead>&   ch      = candidate.committed_head;
                const std::optional<std::uint64_t> c_seq   = ch ? std::optional(ch->sequence) : std::nullopt;
                const std::optional<std::uint64_t> c_idx =
                    ch ? std::optional(ch->header.index_in_frame) : std::nullopt;
                const std::optional<std::uint64_t> c_prof =
                    ch ? std::optional(ch->header.profile_id) : std::nullopt;
                const auto load_committed = [&]() -> std::vector<std::string> {
                    if (!ch.has_value()) return {};
                    if (env_.dictionaries() == nullptr) {
                        throw RecordV3Error(RecordV3ErrorCode::UnknownProfile,
                                            "no dictionary set to re-feed a streamed frame");
                    }
                    const std::uint64_t fs = frame_start_sequence(ch->sequence, ch->header.index_in_frame);
                    std::vector<SegmentKey> keys;
                    keys.reserve(static_cast<std::size_t>(ch->sequence - fs + 1));
                    for (std::uint64_t seq = fs; seq <= ch->sequence; ++seq) {
                        keys.push_back(SegmentKey{candidate.id.kind, candidate.id.subject, seq});
                    }
                    const std::vector<std::optional<StoredSegment>> fetched = source_->fetch(keys);
                    if (fetched.size() != keys.size()) {
                        throw RecordV3Error(RecordV3ErrorCode::BadScope,
                                            "source returned unexpected segment count during re-feed");
                    }
                    std::vector<SegmentHeader>     headers;
                    std::vector<FrameSegmentBytes> seg_bytes;
                    headers.reserve(fetched.size());
                    seg_bytes.reserve(fetched.size());
                    for (std::size_t i = 0; i < fetched.size(); ++i) {
                        if (!fetched[i].has_value() || fetched[i]->key != keys[i]) {
                            throw RecordV3Error(RecordV3ErrorCode::FrameBroken,
                                                "missing or mismatched segment during streamed re-feed");
                        }
                        headers.push_back(decode_segment_header(fetched[i]->segment.header));
                        if (headers.back().profile_id != ch->header.profile_id) {
                            throw RecordV3Error(RecordV3ErrorCode::BadProfile,
                                                "open streamed frame has inconsistent profiles");
                        }
                        seg_bytes.push_back(FrameSegmentBytes{
                            headers.back().body_length, fetched[i]->segment.body, headers.back().index_in_frame});
                    }
                    return read_frame(*env_.dictionaries(), profiles_.at(ch->header.profile_id),
                                      rules_.max_body_bytes, seg_bytes, ch->header.index_in_frame);
                };
                StreamWriteHandle handle = write_streamed_segment_for_sequence(
                    *stream_cache_, profiles_, rules_, stream_key, head_id, candidate.sequence, c_seq, c_idx, c_prof,
                    profile_id_, load_committed, planned.entries);
                planned.segment         = handle.segment();
                candidate.stream_handle = std::make_shared<StreamWriteHandle>(std::move(handle));
#else
                (void)stream_cache_key_;
                throw RecordV3Error(RecordV3ErrorCode::CodecUnavailable,
                                    "this build has no encoder for streamed zstd");
#endif
            }
            std::vector<TransactionPeer> peers;
            for (const std::size_t peer : encoder_.peers(candidate.segment)) {
                const Slot& named = slot_of_segment(peer);
                peers.push_back(TransactionPeer{named.id.kind, named.id.subject, named.sequence});
            }
            // The order the stored column holds them in: the layout encodes the column with the same function.
            planned.columns.peers = sorted_transaction_peers(peers);
            plan.segments.push_back(std::move(planned));
        }
        plan.vouched = encoder_.all_vouched();
    }

private:
    void append_streams(const V3CodecEnv& codec_env, const V3LayoutSource& layout, SegmentSource& seg_source,
                        std::span<const PhaseStreamSpec> specs) {
        std::optional<CodecKept> kept;
        if (codec_env.kept_owner != nullptr) {
            std::optional<std::optional<std::uint64_t>> preloaded_dv;
            if (layout_serial_ != 0 && table_->budget() != 0) {
                preloaded_dv = data_version_;
            }
            kept.emplace(layout, *table_, CodecKeptAccess::counters(*codec_env.kept_owner), false,
                         std::nullopt, std::nullopt, nullptr, preloaded_dv, codec_env.batch_kept,
                         keep_head_content_);
        }
        const KeptFrames* kept_ptr = kept ? &*kept : nullptr;
        const bool is_streamed_write =
            codec_construction(profiles_.at(profile_id_).codec_id, rules_) == CodecConstruction::StreamedZstd;
        for (const PhaseStreamSpec& spec : specs) {
            const StreamId&                 id   = spec.id;
            const std::optional<StreamHead> head = spec.exists_in_layout ? layout.head(id.kind, id.subject) : std::nullopt;
            std::string                     head_id;
            if (is_streamed_write && stream_cache_ != nullptr && head.has_value()) {
                const std::optional<RefHead> rh = ref_head(layout, id.kind, id.subject);
                if (!rh.has_value() || rh->sequence != head->sequence) {
                    throw RecordV3Error(RecordV3ErrorCode::BadScope,
                                        "stream ref does not match the stream's head segment");
                }
                head_id = rh->head_id;
            }
            const StreamReadEnv stream_read_env = read_env_for_stream(codec_env, layout, id.kind, id.subject);
            CheckedWriteScope scope =
                build_write_state(stream_read_env, seg_source, id.kind, id.subject, head,
                                  profile_id_, false, kept_ptr, spec.initial_sequence);
            const std::size_t segment = encoder_.add_segment(std::move(scope.scope));
            slots_.push_back(Slot{id, segment, scope.sequence, scope.index_in_frame, scope.frame.first_sequence,
                                  std::move(scope.frame), std::move(scope.frame_digests), head, std::move(head_id), {}});
        }
    }

    [[nodiscard]] const Slot& slot(StreamKind kind, std::uint64_t subject) const {
        for (const Slot& candidate : slots_) {
            if (candidate.id.kind == kind && candidate.id.subject == subject) return candidate;
        }
        throw std::logic_error("the transaction does not touch the stream");
    }
    [[nodiscard]] const Slot& slot_of_segment(std::size_t segment) const {
        for (const Slot& candidate : slots_) {
            if (candidate.segment == segment) return candidate;
        }
        throw std::logic_error("the encoder names a segment the transaction does not hold");
    }

    const ContainerRules&                                 rules_;
    const CodecProfileTable&                              profiles_;
    std::uint64_t                                         profile_id_;
    StreamReadEnv                                         env_;
    std::uint64_t                                         layout_serial_;
    bool                                                  has_external_writers_ = false;
    bool                                                  keep_head_content_    = false;
    bool                                                  has_data_version_     = true;
    std::shared_ptr<KeptTable>                            table_;
    ContextCache*                                         stream_cache_ = nullptr;
    std::function<std::string(StreamKind, std::uint64_t)> stream_cache_key_;
    std::optional<std::uint64_t>                          data_version_;
    std::unique_ptr<SegmentSource>                        source_;
    TransactionEncoder                                    encoder_;
    std::optional<record_v3::SharedBlobStager>            blob_stager_;
    std::vector<Slot>                                     slots_;
};

// The lineage ref move of a lineage head the transaction writes: the layout's ref must be the head the new head names as
// its predecessor. The sequence is the lineage stream's own counter, which only the layout holds, so nothing the
// transaction was validated against can be compared with it; the stage's compare-and-swap holds it to the ref.
PlannedLineageMove lineage_move(const V3LayoutSource& layout, const Transaction& tx, std::uint64_t lineage,
                                const ProgramRunLineage& head, bool seed_from_v2 = false) {
    const std::optional<LineageRef>           current     = layout.lineage_ref(lineage);
    const std::optional<std::string>&         predecessor = head.predecessor_head_id();
    if (seed_from_v2) {
        if (current.has_value() || !predecessor.has_value()) {
            refuse(RefusalReason::LineageExistenceDisagrees,
                   "seeding a lineage from v2 requires an absent v3 lineage ref and a predecessor head id");
        }
    } else {
        if (current.has_value() != predecessor.has_value()) {
            refuse(RefusalReason::LineageExistenceDisagrees, "the lineage head's predecessor and the layout's lineage ref disagree about whether the lineage exists");
        }
        if (current && current->head_id != *predecessor) {
            refuse(RefusalReason::LineageRefDisagrees, "the layout's lineage ref is not the head the new lineage head names as its predecessor");
        }
    }
    const std::uint64_t sequence = tx.sequence(StreamKind::Lineage, lineage);
    PlannedLineageMove move;
    move.lineage = lineage;
    if (current) move.expected = RefTuple{current->sequence, std::nullopt, *predecessor};
    move.next.sequence = sequence;
    move.next.head_id  = head.id();
    move.next.from_v2  = current ? current->from_v2 : seed_from_v2;
    return move;
}

// The relation ref move of a relation head the transaction writes: the sequence is the head's epoch, the expected tuple
// the head the plan was made from.
PlannedRelationMove relation_move(const V3LayoutSource& layout, const Transaction& tx, RelationSubject subject,
                                  const ProgramChildRelationHead&                 head,
                                  const std::optional<ProgramChildRelationHead>& before,
                                  bool                                           seed_from_v2 = false) {
    const std::uint64_t epoch = head.epoch();
    if (before ? epoch != before->epoch() + 1 : epoch != 1) {
        refuse(RefusalReason::RelationEpoch, "a relation head's epoch is not its predecessor's + 1");
    }
    if (tx.sequence(StreamKind::Relation, subject.ordinal) != epoch) {
        refuse(RefusalReason::RelationSequence, "the relation stream's next sequence is not the head's epoch");
    }
    const std::optional<RelationRef> current = layout.relation_ref(subject);
    PlannedRelationMove move;
    move.subject = subject;
    if (seed_from_v2) {
        if (current.has_value() || !before.has_value()) {
            refuse(RefusalReason::RelationRefDisagrees,
                   "seeding a relation stream from v2 requires an absent v3 relation ref and a v2 head");
        }
    } else {
        if (before) move.expected = RefTuple{before->epoch(), std::nullopt, before->id()};
        if (tuple_of(current) != move.expected) {
            refuse(RefusalReason::RelationRefDisagrees, "the layout's relation ref is not the head the relation write was planned from");
        }
    }
    move.next.sequence = epoch;
    move.next.head_id  = head.id();
    move.next.from_v2  = current ? current->from_v2 : seed_from_v2;
    return move;
}

class WriteEdgeBuilder final {
public:
    WriteEdgeBuilder(std::uint64_t owner, const V3LayoutSource& layout, const Transaction& tx, const WritePlan& plan)
        : owner_(owner), layout_(layout), tx_(tx), plan_(plan) {}

    void add_frame_and_peer_edges() {
        for (const PlannedSegment& ps : plan_.segments) {
            const SegmentHeader hdr = decode_segment_header(ps.segment.header);
            if (hdr.index_in_frame > 0 && ps.key.sequence > 1) {
                add(ps.key, SegmentKey{ps.key.kind, ps.key.subject, ps.key.sequence - 1}, EdgeKind::FramePrefix);
            } else if (hdr.index_in_frame == 0 && tx_.has_committed_head(ps.key.kind, ps.key.subject)) {
                const std::uint64_t first_seq = tx_.first_sequence(ps.key.kind, ps.key.subject);
                if (first_seq >= 1 && first_seq < ps.key.sequence) {
                    add(ps.key, SegmentKey{ps.key.kind, ps.key.subject, first_seq}, EdgeKind::FramePrefix);
                }
            }
            for (const TransactionPeer& peer : ps.columns.peers) {
                add(ps.key, SegmentKey{peer.kind, peer.subject, peer.sequence}, EdgeKind::TransactionPeer);
            }
        }
    }

    void add_cross_run(const SegmentKey& src, std::string_view target_run_id, std::string_view self_run_id = {}) {
        if (target_run_id.empty() || target_run_id == self_run_id) {
            return;
        }
        const auto target_ord = layout_.find_run(owner_, target_run_id);
        if (!target_ord) {
            return;
        }
        const auto target_ref = layout_.run_ref(*target_ord);
        if (!target_ref) {
            return;
        }
        add(src, SegmentKey{StreamKind::Run, *target_ord, target_ref->sequence}, EdgeKind::CrossTxRef);
    }

    void add_cross_run_ordinal(const SegmentKey& src, std::uint64_t target_run_ord) {
        const auto target_ref = layout_.run_ref(target_run_ord);
        if (!target_ref) {
            return;
        }
        add(src, SegmentKey{StreamKind::Run, target_run_ord, target_ref->sequence}, EdgeKind::CrossTxRef);
    }

    void add_previous_generation(std::uint64_t lineage_ord, std::uint64_t lineage_seq, std::uint64_t gen,
                                 const SegmentKey& run_src) {
        if (gen <= 1) {
            return;
        }
        const auto prev = layout_.generation(owner_, lineage_ord, gen - 1);
        if (!prev) {
            return;
        }
        const SegmentKey prev_lin{StreamKind::Lineage, lineage_ord, prev->lineage_segment_sequence};
        const SegmentKey prev_run{StreamKind::Run, prev->run_ordinal, prev->run_segment_sequence};
        if (lineage_seq > 0) {
            add(SegmentKey{StreamKind::Lineage, lineage_ord, lineage_seq}, prev_lin, EdgeKind::CrossTxRef);
        }
        add(run_src, prev_lin, EdgeKind::CrossTxRef);
        add(run_src, prev_run, EdgeKind::CrossTxRef);
    }

    [[nodiscard]] std::vector<SegmentEdge> finish() const {
        return std::vector<SegmentEdge>(edges_.begin(), edges_.end());
    }

private:
    void add(const SegmentKey& src, const SegmentKey& dst, EdgeKind kind) {
        if (src == dst || src.kind == StreamKind::CoreThread || dst.kind == StreamKind::CoreThread ||
            src.subject == 0 || src.sequence == 0 || dst.subject == 0 || dst.sequence == 0) {
            return;
        }
        if (kind == EdgeKind::CrossTxRef) {
            for (const PlannedSegment& ps : plan_.segments) {
                if (ps.key == dst) {
                    return;
                }
            }
        }
        edges_.insert(SegmentEdge{owner_, src, dst, kind});
    }

    std::uint64_t         owner_ = 0;
    const V3LayoutSource& layout_;
    const Transaction&    tx_;
    const WritePlan&      plan_;
    std::set<SegmentEdge> edges_;
};

struct CheckedPublicationMeta {
    const ProgramRunLineage* source_head = nullptr;
    bool                     keeps_lease = false;
};

struct EncodedPublicationSizes {
    std::size_t own_lineage_text_bytes    = 0;
    std::size_t own_generation_text_bytes = 0;
    std::size_t source_lineage_text_bytes = 0;
    std::size_t lease_text_bytes          = 0;
};

struct EncodedRelationSizes {
    std::size_t parent_head_text_bytes = 0;
    std::size_t parent_row_text_bytes  = 0;
    std::size_t own_head_text_bytes    = 0;
};

CheckedPublicationMeta validate_publication_request_core(const transition::TransitionRequest& request,
                                                         std::string_view                     publication_text) {
    const ProgramTransitionPublication& pub        = request.publication;
    const ProgramRunRecord&             run_record = pub.run_record;
    const ProgramJournalRecord&         journal    = pub.journal_record;
    if (request.owner_scope != run_record.owner_scope()) {
        refuse(RefusalReason::OwnerMismatch, "the request's owner is not the run record's");
    }
    if (publication_text.empty()) {
        refuse(RefusalReason::NoCanonicalPublication, "the request holds no canonical publication");
    }
    if (request.vouched_publication &&
        request.vouched_publication->publication_journal_record_id() != std::optional<std::string_view>(journal.id)) {
        refuse(RefusalReason::PublicationJournalMismatch,
               "the vouched publication text names another journal record than the typed publication");
    }
    if (pub.run_generation && !pub.run_lineage) {
        refuse(RefusalReason::GenerationWithoutLineage, "a generation without a lineage head");
    }
    if (pub.run_generation && pub.run_lineage && pub.run_generation->lineage_id() != pub.run_lineage->lineage_id()) {
        refuse(RefusalReason::GenerationLineageMismatch, "the generation names another lineage than the lineage head");
    }
    if (pub.fork_source_lineage && pub.recorded_replay_source_lineage) {
        refuse(RefusalReason::ForkAndReplay, "a fork and a recorded replay never occur in one transaction");
    }
    const ProgramRunLineage* source_head = pub.fork_source_lineage ? &*pub.fork_source_lineage
                                           : pub.recorded_replay_source_lineage ? &*pub.recorded_replay_source_lineage
                                                                                 : nullptr;
    if (source_head != nullptr) {
        if (!pub.run_lineage) {
            refuse(RefusalReason::SourceWithoutOwnLineage, "a source lineage without the run's own lineage");
        }
        if (source_head->lineage_id() == pub.run_lineage->lineage_id()) {
            refuse(RefusalReason::SourceIsOwnLineage, "the source lineage is the run's own");
        }
    }
    // A publication that names the lease the run holds as both its expected and its next lease keeps it: the lease is not
    // written again. The ids are content addresses, so the same id with another text cannot come from a lease.
    const bool keeps_lease =
        request.next_lease && request.expected_lease && request.next_lease->id() == request.expected_lease->id();
    if (keeps_lease && request.next_lease->serialize_canonical() != request.expected_lease->serialize_canonical()) {
        refuse(RefusalReason::KeptLeaseDiffers, "the next lease has the id of the expected lease and another content");
    }
    if (request.safe_point_capsule && request.safe_point_capsule->source_run_id() != run_record.run_id()) {
        refuse(RefusalReason::CapsuleRunMismatch, "the capsule's source run is not the run");
    }
    return CheckedPublicationMeta{source_head, keeps_lease};
}

void validate_publication_relation_plan(const transition::TransitionRequest& request,
                                        const transition::TransitionPlan&    plan) {
    const ProgramRunRecord& run_record = request.publication.run_record;
    if (plan.relation_row.has_value() != plan.relation_head.has_value()) {
        refuse(RefusalReason::RelationRowWithoutHead, "a relation row without its head");
    }
    if (plan.relation_row) {
        const ProgramChildRelation&     row  = *plan.relation_row;
        const ProgramChildRelationHead& head = *plan.relation_head;
        if (row.parent_run_id() != head.data().parent_run_id || row.owner_scope() != request.owner_scope ||
            head.data().owner_scope != request.owner_scope) {
            refuse(RefusalReason::RelationNamesOtherParent, "the relation row and its head name another parent or owner");
        }
    }
    if (plan.closed_relation_head) {
        const ProgramChildRelationHead& head = *plan.closed_relation_head;
        if (head.data().parent_run_id != run_record.logical_run_id() || head.data().owner_scope != request.owner_scope) {
            refuse(RefusalReason::ClosedHeadNotOwn, "the closed relation head is not the run's own");
        }
        if (plan.relation_head && plan.relation_head->data().parent_run_id == head.data().parent_run_id) {
            refuse(RefusalReason::TwoRelationWritesToOneSet, "two relation writes to one set");
        }
    }
}

EncodedPublicationSizes encode_lineage_and_run_segments(Transaction&                         tx,
                                                        const V3CodecEnv&                    env,
                                                        const transition::TransitionRequest& request,
                                                        std::string_view                     publication_text,
                                                        bool                                 write_lease,
                                                        std::optional<std::size_t>           own_slot_idx,
                                                        const ProgramRunLineage*             source_head,
                                                        std::optional<std::size_t>           source_slot_idx,
                                                        std::size_t                          run_slot_idx,
                                                        bool                                 seed_run_from_v2,
                                                        const ProgramResult*                 v2_head_terminal_result) {
    const ProgramTransitionPublication& pub        = request.publication;
    const ProgramRunRecord&             run_record = pub.run_record;
    TransactionEncoder&                 encoder    = tx.encoder();
    EncodedPublicationSizes             sizes;

    // Placement by subject (design 6.0 rule 6): the lineage records go into their own segments first, so that the
    // publication's embedded copies are found there; then the publication; then the relation records.
    const bool            vouched     = env.vouched_planning_for_testing && request.vouched_publication != nullptr;
    const neograph::json* vouched_doc = vouched ? request.vouched_publication->parsed() : nullptr;
    neograph::detail::JsonNode run_generation_node;
    neograph::detail::JsonNode run_lineage_node;
    neograph::detail::JsonNode fork_source_lineage_node;
    neograph::detail::JsonNode replay_source_lineage_node;
    if (vouched_doc != nullptr) {
        const auto root = neograph::detail::JsonTree::root(*vouched_doc);
        if (root.is_object()) {
            for (const auto member : root.members()) {
                const auto name = member.name();
                if (name == "run_generation") {
                    run_generation_node = member.value();
                } else if (name == "run_lineage") {
                    run_lineage_node = member.value();
                } else if (name == "fork_source_lineage") {
                    fork_source_lineage_node = member.value();
                } else if (name == "recorded_replay_source_lineage") {
                    replay_source_lineage_node = member.value();
                }
            }
        }
    }
    const auto add_vouched_lineage_or_fallback =
        [&](std::size_t segment, neograph::detail::JsonNode node, std::string_view canonical, auto&& fallback_vouch) {
            if (vouched_doc != nullptr && node.is_object()) {
                (void)encoder.add_vouched_parsed_record(segment, *vouched_doc, node, canonical);
                return canonical.size();
            }
            const VouchedText text = fallback_vouch();
            const std::size_t len  = text.text().size();
            (void)encoder.add_record(segment, text);
            return len;
        };
    if (pub.run_lineage && own_slot_idx) {
        const std::size_t segment = tx.segment_at(*own_slot_idx);
        if (pub.run_generation) {
            const std::string_view gen_text = detail::RunGenerationAccess::canonical_bytes(*pub.run_generation);
            if (vouched) {
                sizes.own_generation_text_bytes = add_vouched_lineage_or_fallback(
                    segment, run_generation_node, gen_text, [&] { return vouch_run_generation(*pub.run_generation); });
            } else {
                sizes.own_generation_text_bytes = gen_text.size();
                (void)encoder.add_record(segment, gen_text);
            }
        }
        const std::string_view text = detail::RunLineageAccess::canonical_bytes(*pub.run_lineage);
        if (vouched) {
            sizes.own_lineage_text_bytes = add_vouched_lineage_or_fallback(
                segment, run_lineage_node, text, [&] { return vouch_run_lineage(*pub.run_lineage); });
        } else {
            sizes.own_lineage_text_bytes = text.size();
            (void)encoder.add_record(segment, text);
        }
    }
    if (source_head != nullptr && source_slot_idx) {
        const std::size_t      segment = tx.segment_at(*source_slot_idx);
        const std::string_view text    = detail::RunLineageAccess::canonical_bytes(*source_head);
        if (vouched) {
            const auto source_node =
                pub.fork_source_lineage ? fork_source_lineage_node : replay_source_lineage_node;
            sizes.source_lineage_text_bytes = add_vouched_lineage_or_fallback(
                segment, source_node, text, [&] { return vouch_run_lineage(*source_head); });
        } else {
            sizes.source_lineage_text_bytes = text.size();
            (void)encoder.add_record(segment, text);
        }
    }
    const std::size_t run_segment = tx.segment_at(run_slot_idx);
    if (write_lease) {
        if (vouched) {
            const VouchedText lease_text = vouch_execution_lease(*request.next_lease);
            sizes.lease_text_bytes       = lease_text.text().size();
            (void)encoder.add_record(run_segment, lease_text);
        } else {
            const std::string lease_text = request.next_lease->serialize_canonical();
            sizes.lease_text_bytes       = lease_text.size();
            (void)encoder.add_record(run_segment, lease_text);
        }
    }
    if (seed_run_from_v2 && v2_head_terminal_result != nullptr &&
        (!run_record.terminal_result() || run_record.terminal_result()->id() != v2_head_terminal_result->id())) {
        (void)encoder.add_record(run_segment, v2_head_terminal_result->serialize_canonical());
    }
    if (request.safe_point_capsule) {
        if (vouched) {
            (void)encoder.add_record(run_segment, vouch_safe_point_capsule(*request.safe_point_capsule));
        } else {
            (void)encoder.add_record(run_segment,
                                     detail::GraphMigrationAccess::canonical_bytes(*request.safe_point_capsule));
        }
    }
    if (vouched) {
        (void)encoder.add_record_tree(run_segment, *request.vouched_publication, tx.router());
    } else {
        (void)encoder.add_record_tree(run_segment, publication_text, tx.router());
    }
    return sizes;
}

EncodedRelationSizes encode_relation_segments(Transaction&                         tx,
                                              const V3CodecEnv&                    env,
                                              const transition::TransitionRequest& request,
                                              const transition::TransitionPlan&    plan,
                                              std::optional<RelationSubject>       parent_set,
                                              std::optional<RelationSubject>       own_set) {
    EncodedRelationSizes sizes;
    const bool           vouched = env.vouched_planning_for_testing && request.vouched_publication != nullptr;
    TransactionEncoder&  encoder = tx.encoder();
    if (parent_set) {
        const std::size_t segment = tx.segment(StreamKind::Relation, parent_set->ordinal);
        if (vouched) {
            const VouchedText row_text  = vouch_child_relation(*plan.relation_row);
            sizes.parent_row_text_bytes = row_text.text().size();
            (void)encoder.add_record(segment, row_text);
            const VouchedText head_text  = vouch_child_relation_head(*plan.relation_head);
            sizes.parent_head_text_bytes = head_text.text().size();
            (void)encoder.add_record(segment, head_text);
        } else {
            const std::string_view row_text = detail::ChildRelationAccess::canonical_bytes(*plan.relation_row);
            sizes.parent_row_text_bytes     = row_text.size();
            (void)encoder.add_record(segment, row_text);
            const std::string_view head_text = detail::ChildRelationHeadAccess::canonical_bytes(*plan.relation_head);
            sizes.parent_head_text_bytes     = head_text.size();
            (void)encoder.add_record(segment, head_text);
        }
    }
    if (own_set) {
        const std::size_t segment = tx.segment(StreamKind::Relation, own_set->ordinal);
        if (vouched) {
            const VouchedText head_text = vouch_child_relation_head(*plan.closed_relation_head);
            sizes.own_head_text_bytes   = head_text.text().size();
            (void)encoder.add_record(segment, head_text);
        } else {
            const std::string_view head_text =
                detail::ChildRelationHeadAccess::canonical_bytes(*plan.closed_relation_head);
            sizes.own_head_text_bytes = head_text.size();
            (void)encoder.add_record(segment, head_text);
        }
    }
    return sizes;
}

WritePlan finalize_publication_plan(Transaction&                         tx,
                                    const V3LayoutSource&                layout,
                                    const V3CodecEnv&                    env,
                                    const PublicationWrite&              write,
                                    std::string_view                     publication_text,
                                    std::uint64_t                        owner,
                                    std::uint64_t                        run,
                                    std::optional<std::uint64_t>         own_lineage_ord,
                                    std::optional<std::uint64_t>         source_lineage_ord,
                                    std::optional<RelationSubject>       parent_set,
                                    std::optional<RelationSubject>       own_set,
                                    std::uint64_t                        child_ordinal,
                                    std::optional<PlannedReadRef>        own_relation_read,
                                    bool                                 keeps_lease,
                                    bool                                 write_lease,
                                    const EncodedPublicationSizes&       pub_sizes,
                                    const EncodedRelationSizes&          rel_sizes) {
    const transition::TransitionRequest& request     = write.request;
    const ProgramTransitionPublication&  pub         = request.publication;
    const transition::TransitionPlan&    plan        = write.plan;
    const ProgramRunRecord&              run_record  = pub.run_record;
    const ProgramJournalRecord&          journal     = pub.journal_record;
    const ProgramRunLineage*             source_head = pub.fork_source_lineage ? &*pub.fork_source_lineage
                                           : pub.recorded_replay_source_lineage ? &*pub.recorded_replay_source_lineage
                                                                                 : nullptr;

    WritePlan out;
    tx.emit(out);

    // The run: its sequence is the journal record's, and the expected tuple is the head the request was validated against.
    const std::uint64_t run_sequence = tx.sequence(StreamKind::Run, run);
    if (run_sequence != journal.sequence) {
        refuse(RefusalReason::RunSequenceMismatch,
               "the run stream's next sequence is not the journal record's sequence");
    }
    if (write.seed_run_from_v2 && request.expected_journal_head.empty()) {
        refuse(RefusalReason::RunRefDisagrees, "a seeded v2 run must name its expected v2 journal head");
    }
    PlannedRunMove run_move;
    run_move.run = run;
    const std::optional<RunRef> current = layout.run_ref(run);
    if (write.seed_run_from_v2) {
        if (current.has_value()) {
            refuse(RefusalReason::RunRefDisagrees, "cannot seed a run from v2 when a v3 run ref already exists");
        }
    } else {
        if (!request.expected_journal_head.empty()) {
            run_move.expected =
                RefTuple{journal.sequence - 1, request.expected_fence, std::string(request.expected_journal_head)};
        }
        if (tuple_of(current) != run_move.expected) {
            refuse(RefusalReason::RunRefDisagrees,
                   "the layout's run ref is not the head the publication was validated against");
        }
        const std::optional<std::string> held = current ? current->lease_id : std::nullopt;
        if (request.expected_lease ? held != std::optional<std::string>(request.expected_lease->id()) : held.has_value()) {
            refuse(RefusalReason::LeaseDisagrees, "the layout's lease is not the lease the publication was validated against");
        }
    }
    run_move.next.sequence = run_sequence;
    run_move.next.fence    = journal.continuation.fence;
    run_move.next.head_id  = journal.id;
    run_move.next.from_v2  = current ? current->from_v2 : write.seed_run_from_v2;
    if (keeps_lease) {
        if (write.seed_run_from_v2) {
            run_move.next.lease_id               = request.next_lease->id();
            run_move.next.lease_segment_sequence = run_sequence;
        } else {
            // The columns keep naming the segment that took the lease.
            if (!current || !current->lease_id || !current->lease_segment_sequence) {
                refuse(RefusalReason::LeaseDisagrees,
                       "the layout holds no lease columns for the lease the publication keeps");
            }
            run_move.next.lease_id               = current->lease_id;
            run_move.next.lease_segment_sequence = current->lease_segment_sequence;
        }
    } else if (request.next_lease) {
        run_move.next.lease_id               = request.next_lease->id();
        run_move.next.lease_segment_sequence = run_sequence;
    }
    run_move.next.latest_command_sequence =
        !pub.commands.empty() ? std::optional<std::uint64_t>(run_sequence)
                              : (current ? current->latest_command_sequence : std::nullopt);
    if (transition::is_final(run_record.continuation().state)) {
        tx.release(out, StreamKind::Run, run);
    } else {
        // What a head read of this head hands out, made from what the write holds (see RunHeadContent); the cold read of
        // the stored bytes builds the same, which the store's tests hold it to.
        std::shared_ptr<const RunHeadContent> head_content;
        if (env.keep_head_content && run_record_is_its_stored_bytes(run_record)) {
            RunHeadContent made{run_record,
                                journal,
                                write_lease ? std::optional<ProgramExecutionLease>(*request.next_lease) : std::nullopt,
                                pub.commands.empty()
                                    ? std::nullopt
                                    : std::optional<ProgramJavaScriptCommandJournalEntry>(pub.commands.back()),
                                true,
                                (!run_move.next.from_v2 && run_sequence == 1) ? pub.migration_plan : std::nullopt,
                                0};
            // Measured by the texts the write holds: the publication's and the lease's (as the read measures them).
            made.text_bytes = publication_text.size() + pub_sizes.lease_text_bytes;
            head_content    = std::make_shared<const RunHeadContent>(std::move(made));
        }
        tx.keep_run(out, run, journal.id, run_move.next, std::move(head_content));
        tx.bind_stream_promote(out, StreamKind::Run, run, journal.id);
    }
    out.run_moves.push_back(std::move(run_move));
    if (own_lineage_ord) {
        const auto existing_lineage = layout.run_lineage(run);
        if (!existing_lineage || *existing_lineage != *own_lineage_ord) {
            out.run_lineages.emplace_back(run, *own_lineage_ord);
        }
    }
    if (own_relation_read) out.read_refs.push_back(std::move(*own_relation_read));

    // The lineages.
    if (own_lineage_ord && pub.run_lineage) {
        out.lineage_moves.push_back(
            lineage_move(layout, tx, *own_lineage_ord, *pub.run_lineage, write.seed_own_lineage_from_v2));
        if (pub.run_generation) {
            const std::uint64_t lineage_sequence = tx.sequence(StreamKind::Lineage, *own_lineage_ord);
            planned_at(out, StreamKind::Lineage, *own_lineage_ord).columns.generation_ordinal =
                pub.run_generation->generation();
            out.generation_rows.push_back(PlannedGenerationRow{
                owner, *own_lineage_ord, pub.run_generation->generation(),
                GenerationLocator{lineage_sequence, run, run_sequence}});
        }
        std::shared_ptr<const ProgramRunGeneration> own_generation;
        if (env.keep_head_content && pub.run_generation) {
            own_generation = std::make_shared<const ProgramRunGeneration>(*pub.run_generation);
        }
        tx.keep_lineage(out, *own_lineage_ord, pub.run_lineage->id(), out.lineage_moves.back().next,
                        written_lineage_head(env, *pub.run_lineage, pub_sizes.own_lineage_text_bytes),
                        std::move(own_generation), pub_sizes.own_generation_text_bytes);
        tx.bind_stream_promote(out, StreamKind::Lineage, *own_lineage_ord, pub.run_lineage->id());
    }
    if (source_lineage_ord && source_head != nullptr) {
        out.lineage_moves.push_back(
            lineage_move(layout, tx, *source_lineage_ord, *source_head, write.seed_source_lineage_from_v2));
        tx.keep_lineage(out, *source_lineage_ord, source_head->id(), out.lineage_moves.back().next,
                        written_lineage_head(env, *source_head, pub_sizes.source_lineage_text_bytes));
        tx.bind_stream_promote(out, StreamKind::Lineage, *source_lineage_ord, source_head->id());
    }

    // The relation sets: each keeps the head the write encodes under the ref it moves to (see RelationHeadContent).
    if (parent_set) {
        out.relation_moves.push_back(relation_move(layout, tx, *parent_set, *plan.relation_head,
                                                   write.parent_relation_before, write.seed_parent_relation_from_v2));
        planned_at(out, StreamKind::Relation, parent_set->ordinal).columns.child_run_ordinal = child_ordinal;
        tx.keep_relation(out, parent_set->ordinal, plan.relation_head->id(), out.relation_moves.back().next,
                         written_relation_head(env, *plan.relation_head, rel_sizes.parent_head_text_bytes), child_ordinal,
                         !layout.has_external_writers() ? written_child_relation(env, *plan.relation_row) : nullptr,
                         rel_sizes.parent_row_text_bytes);
        tx.bind_stream_promote(out, StreamKind::Relation, parent_set->ordinal, plan.relation_head->id());
        out.child_rows.push_back(PlannedChildRow{owner, *parent_set, child_ordinal,
                                                 tx.sequence(StreamKind::Relation, parent_set->ordinal)});
    }
    if (own_set) {
        out.relation_moves.push_back(relation_move(layout, tx, *own_set, *plan.closed_relation_head,
                                                   write.own_relation_before, write.seed_own_relation_from_v2));
        tx.keep_relation(out, own_set->ordinal, plan.closed_relation_head->id(), out.relation_moves.back().next,
                         written_relation_head(env, *plan.closed_relation_head, rel_sizes.own_head_text_bytes));
    }

    // The index rows: all of them name the run segment that holds the record.
    for (const ProgramEffectOutboxEntry& effect : pub.effects) {
        out.effect_rows.push_back(PlannedDigestRow{owner, run, digest_bytes(effect.effect().effect_id()), run_sequence});
    }
    for (const ProgramChildSynthesisRecord& record : pub.child_synthesis_records) {
        out.synthesis_rows.push_back(PlannedDigestRow{owner, run, digest_bytes(record.id()), run_sequence});
    }
    if (request.safe_point_capsule) {
        out.capsule_rows.push_back(PlannedDigestRow{
            owner, run, digest_bytes(request.safe_point_capsule->source_lineage_head_id()), run_sequence});
    }

    WriteEdgeBuilder edge_builder(owner, layout, tx, out);
    edge_builder.add_frame_and_peer_edges();
    const SegmentKey run_key{StreamKind::Run, run, run_sequence};
    if (const auto fsrc = run_record.fork_source_run_id()) {
        edge_builder.add_cross_run(run_key, *fsrc, run_record.run_id());
    }
    if (pub.recorded_replay_source) {
        edge_builder.add_cross_run(run_key, pub.recorded_replay_source->run_id, run_record.run_id());
    }
    if (own_lineage_ord && pub.run_generation) {
        const std::uint64_t lin_seq = tx.sequence(StreamKind::Lineage, *own_lineage_ord);
        edge_builder.add_previous_generation(*own_lineage_ord, lin_seq, pub.run_generation->generation(), run_key);
        if (const auto rep = pub.run_generation->replacement_receipt()) {
            edge_builder.add_cross_run(run_key, rep->source_run_id(), run_record.run_id());
        }
        if (const auto gm = pub.run_generation->graph_migration_receipt()) {
            edge_builder.add_cross_run(run_key, gm->capsule().source_run_id(), run_record.run_id());
        }
        if (const auto rst = pub.run_generation->runtime_state_transfer_receipt()) {
            edge_builder.add_cross_run(run_key, rst->source_run_id(), run_record.run_id());
        }
    }
    if (parent_set) {
        const SegmentKey rel_key{StreamKind::Relation, parent_set->ordinal,
                                 tx.sequence(StreamKind::Relation, parent_set->ordinal)};
        edge_builder.add_cross_run(rel_key, plan.relation_head->data().parent_run_id);
        if (pub.child_relations && pub.child_relations->completion) {
            edge_builder.add_cross_run_ordinal(rel_key, child_ordinal);
        }
    }
    out.edges = edge_builder.finish();
    bind_plan_shared_blobs(out, owner);
    return out;
}

bool same_stream_head(const std::optional<StreamHead>& lhs, const std::optional<StreamHead>& rhs) noexcept {
    if (lhs.has_value() != rhs.has_value()) return false;
    if (!lhs.has_value()) return true;
    return lhs->sequence == rhs->sequence && lhs->header == rhs->header;
}

}  // namespace

struct PreEncodedPublication::Impl {
    Impl(const V3CodecEnv& codec_env, const V3LayoutSource& layout) : tx(Transaction::SplitTag{}, codec_env, layout) {}

    std::uint64_t                layout_serial       = 0;
    std::uint64_t                phase1_data_version = 0;
    std::optional<std::uint64_t> observed_owner;
    std::optional<std::uint64_t> observed_run;
    std::optional<RunRef>        observed_run_ref;
    std::optional<StreamHead>    observed_run_head;
    std::optional<std::uint64_t> observed_run_lineage;
    std::optional<std::uint64_t> observed_own_lineage;
    std::optional<LineageRef>    observed_own_lineage_ref;
    std::optional<StreamHead>    observed_own_lineage_head;
    std::string                  owner_scope;
    std::string                  run_id;
    std::string                  journal_id;
    std::string                  own_lineage_id;
    bool                         has_own_lineage = false;
    bool                         keeps_lease     = false;
    bool                         write_lease     = false;
    bool                         has_next_lease  = false;
    std::string                  next_lease_id;
    std::optional<std::size_t>   own_slot_index;
    std::size_t                  run_slot_index = 0;
    EncodedPublicationSizes      pub_sizes;
    Transaction                  tx;
};

PreEncodedPublication::PreEncodedPublication() noexcept                                  = default;
PreEncodedPublication::~PreEncodedPublication()                                          = default;
PreEncodedPublication::PreEncodedPublication(PreEncodedPublication&&) noexcept         = default;
PreEncodedPublication& PreEncodedPublication::operator=(PreEncodedPublication&&) noexcept = default;
PreEncodedPublication::operator bool() const noexcept { return impl_ != nullptr; }

std::size_t checked_kept_scopes_budget_bytes(const Configuration& configuration) {
    if (configuration.kept_scopes_budget_bytes < 0 ||
        static_cast<std::uint64_t>(configuration.kept_scopes_budget_bytes) > std::numeric_limits<std::size_t>::max()) {
        throw std::invalid_argument("the kept scopes budget must be a non-negative byte size");
    }
    return static_cast<std::size_t>(configuration.kept_scopes_budget_bytes);
}

std::size_t checked_shared_blob_cache_budget_bytes(const Configuration& configuration) {
    if (configuration.shared_blob_cache_budget_bytes < 0 ||
        static_cast<std::uint64_t>(configuration.shared_blob_cache_budget_bytes) >
            std::numeric_limits<std::size_t>::max()) {
        throw std::invalid_argument("the shared blob cache budget must be a non-negative byte size");
    }
    return static_cast<std::size_t>(configuration.shared_blob_cache_budget_bytes);
}

std::size_t checked_shared_blob_threshold_bytes(const Configuration& configuration) {
    if (configuration.shared_blob_threshold_bytes < 0 ||
        static_cast<std::uint64_t>(configuration.shared_blob_threshold_bytes) >
            std::numeric_limits<std::size_t>::max()) {
        throw std::invalid_argument("the shared blob threshold must be a non-negative byte size");
    }
    return static_cast<std::size_t>(configuration.shared_blob_threshold_bytes);
}

KeptScopeOptions checked_kept_scope_options(const Configuration& configuration) {
    const std::size_t budget      = checked_kept_scopes_budget_bytes(configuration);
    const std::size_t blob_budget = checked_shared_blob_cache_budget_bytes(configuration);
    return KeptScopeOptions{budget, budget, false, blob_budget};
}

MemoryV3Codec::MemoryV3Codec(const Configuration& configuration, KeptScopeOptions scopes)
    : MemoryV3Codec(configuration, [&] {
          if (!scopes.shared_blob_cache_budget_bytes.has_value()) {
              scopes.shared_blob_cache_budget_bytes = checked_shared_blob_cache_budget_bytes(configuration);
          }
          return std::make_shared<SharedV3CodecCache>(scopes);
      }()) {}

MemoryV3Codec::MemoryV3Codec(const Configuration& configuration, std::shared_ptr<SharedV3CodecCache> shared_cache)
    : impl_(std::make_unique<Impl>()) {
    const std::size_t threshold_bytes = checked_shared_blob_threshold_bytes(configuration);
    (void)checked_shared_blob_cache_budget_bytes(configuration);
    if (!shared_cache) {
        shared_cache = std::make_shared<SharedV3CodecCache>(checked_kept_scope_options(configuration));
    }
    impl_->shared_blob_threshold_bytes = threshold_bytes;
    impl_->shared_cache                = std::move(shared_cache);
    impl_->table                       = impl_->shared_cache->impl_->table;
    impl_->decode_memo                 = impl_->shared_cache->impl_->decode_memo;
    if (configuration.decoder_max_body_bytes <= 0 || configuration.decoder_max_depth <= 0 ||
        configuration.decoder_max_restart_frame_k <= 0) {
        throw std::invalid_argument("the declared decoder limits must be positive");
    }
    if (static_cast<std::uint64_t>(configuration.decoder_max_depth) > std::numeric_limits<std::size_t>::max()) {
        throw std::invalid_argument("the declared decoder depth does not fit the size type of this build");
    }
    Impl& impl = *impl_;
    impl.rules = container_rules(static_cast<std::uint64_t>(configuration.decoder_max_body_bytes),
                                 static_cast<std::size_t>(configuration.decoder_max_depth),
                                 static_cast<std::uint64_t>(configuration.decoder_max_restart_frame_k));
    if (impl.rules.write_container_version == 0) {
        throw std::logic_error("the schema data declares no write container version");
    }
    if (configuration.write_codec < 0 ||
        configuration.write_codec > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownCodec, "the declared write codec is not a codec id");
    }
    const auto codec_id = static_cast<std::uint64_t>(configuration.write_codec);
    if (codec_construction(codec_id, impl.rules) != CodecConstruction::None) {
        throw RecordV3Error(RecordV3ErrorCode::CodecUnavailable,
                            "the in-memory v3 writer writes the uncompressed construction only");
    }
    if (configuration.restart_frame_k <= 0) {
        throw RecordV3Error(RecordV3ErrorCode::BadProfile, "the declared restart frame size must be positive");
    }
    impl.profile = CodecProfile{impl.rules.write_container_version, impl.rules.write_field_table_version, codec_id,
                                std::nullopt, std::nullopt, std::nullopt,
                                static_cast<std::uint64_t>(configuration.restart_frame_k)};
    impl.profile_id = impl.profiles.intern(impl.profile, impl.rules);
}
MemoryV3Codec::~MemoryV3Codec() = default;

const std::shared_ptr<SharedV3CodecCache>& MemoryV3Codec::shared_cache() const noexcept { return impl_->shared_cache; }
std::uint64_t                     MemoryV3Codec::write_profile_id() const noexcept { return impl_->profile_id; }
const CodecProfile&               MemoryV3Codec::write_profile() const { return impl_->profile; }
const CodecProfileTable&          MemoryV3Codec::profiles() const noexcept { return impl_->profiles; }
const ContainerRules&             MemoryV3Codec::rules() const noexcept { return impl_->rules; }
StreamReadEnv                     MemoryV3Codec::read_env() const noexcept {
    return StreamReadEnv(impl_->profiles, impl_->rules)
        .counting_checks(impl_->shared_cache->impl_->counters.checks);
}

KeptScopeOptions MemoryV3Codec::kept_scope_options() const noexcept {
    return KeptScopeOptions{impl_->table->budget(), impl_->decode_memo->budget_bytes(),
                            impl_->shared_cache->impl_->keep_head_content};
}
ScopeStats MemoryV3Codec::scope_stats() const noexcept {
    return impl_->shared_cache->scope_stats();
}
void MemoryV3Codec::drop_kept_scopes() const noexcept { impl_->shared_cache->drop_kept_scopes(); }
std::vector<KeptStream> MemoryV3Codec::kept_streams() const { return impl_->table->list(); }
void MemoryV3Codec::keep_stream(KeptStream entry) const { impl_->table->put(std::move(entry)); }

namespace {
// Thrown by the source below when a kept frame did not stand for the walk: the one thing kept_scope absorbs.
struct FrameDidNotStand {};
// A source that holds no segment: asking it for one means the kept frame did not stand for the fetch.
class NoSegments final : public SegmentSource {
public:
    explicit NoSegments(std::uint64_t first_sequence) noexcept : first_sequence_(first_sequence) {}
    std::vector<std::optional<StoredSegment>> fetch(std::span<const SegmentKey>) override { throw FrameDidNotStand{}; }
    [[nodiscard]] std::uint64_t stream_first_sequence(StreamKind, std::uint64_t) const override {
        return first_sequence_;
    }

private:
    std::uint64_t first_sequence_ = 1;
};
class OneFrame final : public KeptFrames {
public:
    explicit OneFrame(std::shared_ptr<const CheckedFrame> frame) : frame_(std::move(frame)) {}
    std::shared_ptr<const CheckedFrame> find(const SegmentKey&, const SegmentHeader&) const override { return frame_; }

private:
    std::shared_ptr<const CheckedFrame> frame_;
};
}  // namespace

std::optional<StreamScope> MemoryV3Codec::kept_scope(const KeptStream& entry) const {
    if (entry.frame == nullptr) return std::nullopt;
    const StreamReadEnv env = read_env();
    NoSegments          none(entry.frame->first_sequence);
    const OneFrame      frame(entry.frame);
    const StreamHead    head{entry.head_sequence, SegmentHeader{entry.profile_id, entry.index_in_frame, 0, 0}};
    try {
        const CheckedWriteScope state = build_write_state(env, none, entry.stream.kind, entry.stream.subject, head,
                                                          impl_->profile_id, false, &frame,
                                                          entry.frame->first_sequence);
        return flatten(state.scope);
    } catch (const FrameDidNotStand&) {
        return std::nullopt;  // the frame did not stand for the walk; every refusal of the walk goes through
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// The writer.
// ---------------------------------------------------------------------------------------------------------------------

WritePlan plan_v3_publication(V3OrdinalStage& stage, V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                              const PublicationWrite& write) {
    const V3LayoutSource&                layout     = scoped_layout.source();
    const transition::TransitionRequest& request    = write.request;
    const ProgramTransitionPublication&  pub        = request.publication;
    const transition::TransitionPlan&    plan       = write.plan;
    const ProgramRunRecord&              run_record = pub.run_record;
    const ProgramJournalRecord&          journal    = pub.journal_record;

    // Everything the request and the typed state decide alone is checked before the stage is touched, so that a plan
    // refused for these reasons leaves the stage as it was.
    const std::string_view publication_text =
        request.vouched_publication ? request.vouched_publication->text() : request.publication_bytes;
    const CheckedPublicationMeta meta = validate_publication_request_core(request, publication_text);
    validate_publication_relation_plan(request, plan);

    // The subjects of the transaction are named in the stage from here on.
    const std::uint64_t owner = stage.owner_ordinal(request.owner_scope);
    const std::uint64_t run   = stage.run_ordinal(owner, run_record.run_id());

    std::optional<std::uint64_t> own_lineage_ord;
    std::optional<std::uint64_t> source_lineage_ord;
    if (pub.run_lineage) {
        own_lineage_ord = stage.lineage_ordinal(owner, pub.run_lineage->lineage_id());
    }
    if (meta.source_head != nullptr) {
        source_lineage_ord = stage.lineage_ordinal(owner, meta.source_head->lineage_id());
    }

    // The relation sets: the parent's (a spawn or a completion row and its head) and the run's own (its close).
    std::optional<RelationSubject> parent_set;
    std::optional<RelationSubject> own_set;
    std::uint64_t                  child_ordinal = 0;
    if (plan.relation_row) {
        parent_set    = stage.relation_subject(owner, plan.relation_head->data().parent_run_id, std::nullopt);
        child_ordinal = stage.run_ordinal(owner, plan.relation_row->child_run_id());
    }
    if (plan.closed_relation_head) {
        own_set = stage.relation_subject(owner, plan.closed_relation_head->data().parent_run_id, std::nullopt);
    }

    // The run's own relation set, when validation read its head and the write does not close it: the layout's ref must be
    // the head validation read.
    std::optional<PlannedReadRef> own_relation_read;
    if (plan.own_relation_read && !own_set) {
        const RelationSubject                          set  = stage.relation_subject(owner, run_record.logical_run_id(), std::nullopt);
        const std::optional<ProgramChildRelationHead>& head = plan.own_relation_read->head;
        if (write.own_relation_read_is_v2) {
            if (layout.relation_ref(set).has_value()) {
                refuse(RefusalReason::OwnRelationRefDisagrees,
                       "the layout's ref of the run's own relation set disagrees with v2 relation read");
            }
            own_relation_read = PlannedReadRef{StreamKind::Relation, set.ordinal, std::nullopt};
        } else {
            std::optional<RefTuple> expected;
            if (head) expected = RefTuple{head->epoch(), std::nullopt, head->id()};
            if (tuple_of(layout.relation_ref(set)) != expected) {
                refuse(RefusalReason::OwnRelationRefDisagrees,
                       "the layout's ref of the run's own relation set is not the head the publication was validated against");
            }
            own_relation_read = PlannedReadRef{StreamKind::Relation, set.ordinal, std::move(expected)};
        }
    }

    std::vector<StreamId>      streams;
    std::optional<std::size_t> own_slot_idx;
    std::optional<std::size_t> source_slot_idx;
    if (own_lineage_ord) {
        own_slot_idx = streams.size();
        streams.push_back(StreamId{StreamKind::Lineage, *own_lineage_ord});
    }
    if (source_lineage_ord) {
        source_slot_idx = streams.size();
        streams.push_back(StreamId{StreamKind::Lineage, *source_lineage_ord});
    }
    const std::size_t run_slot_idx = streams.size();
    streams.push_back(StreamId{StreamKind::Run, run});
    if (parent_set) streams.push_back(StreamId{StreamKind::Relation, parent_set->ordinal});
    if (own_set) streams.push_back(StreamId{StreamKind::Relation, own_set->ordinal});

    std::map<StreamId, std::uint64_t> initial_sequences;
    if (write.seed_run_from_v2) {
        initial_sequences.emplace(StreamId{StreamKind::Run, run}, journal.sequence);
    }
    if (parent_set && write.seed_parent_relation_from_v2) {
        initial_sequences.emplace(StreamId{StreamKind::Relation, parent_set->ordinal}, plan.relation_head->epoch());
    }
    if (own_set && write.seed_own_relation_from_v2) {
        initial_sequences.emplace(StreamId{StreamKind::Relation, own_set->ordinal},
                                  plan.closed_relation_head->epoch());
    }

    Transaction tx(env, layout, streams, initial_sequences);
    const bool  write_lease = request.next_lease && (!meta.keeps_lease || write.seed_run_from_v2);
    const EncodedPublicationSizes pub_sizes = encode_lineage_and_run_segments(
        tx, env, request, publication_text, write_lease, own_slot_idx, meta.source_head, source_slot_idx,
        run_slot_idx, write.seed_run_from_v2, write.v2_head_terminal_result ? &*write.v2_head_terminal_result : nullptr);
    const EncodedRelationSizes rel_sizes =
        encode_relation_segments(tx, env, request, plan, parent_set, own_set);
    return finalize_publication_plan(tx, layout, env, write, publication_text, owner, run, own_lineage_ord,
                                     source_lineage_ord, parent_set, own_set, child_ordinal,
                                     std::move(own_relation_read), meta.keeps_lease, write_lease, pub_sizes, rel_sizes);
}

WritePlan plan_v3_takeover(V3OrdinalStage& stage, V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                           const TakeoverWrite& write) {
    const V3LayoutSource& layout = scoped_layout.source();
    const ProgramRunRecord&     run_record = write.takeover.run_record;
    const ProgramJournalRecord& journal    = write.takeover.journal_record;
    if (write.owner_scope != run_record.owner_scope()) refuse(RefusalReason::OwnerMismatch, "the takeover's owner is not the run record's");

    const std::uint64_t owner = stage.owner_ordinal(write.owner_scope);
    const std::uint64_t run   = stage.run_ordinal(owner, run_record.run_id());
    std::optional<std::uint64_t> lineage;
    if (write.takeover.run_lineage) {
        lineage = stage.lineage_ordinal(owner, write.takeover.run_lineage->lineage_id());
    }

    // The takeover was prepared with the run's lineage head or without one: the layout's lineage of the run must be that.
    const std::optional<RunRef>        current       = layout.run_ref(run);
    const std::optional<std::uint64_t> existing_lin  = layout.run_lineage(run);
    const bool                         allow_unbound_v2_lineage =
        lineage.has_value() && !existing_lin.has_value() &&
        (write.seed_run_from_v2 || (current && current->from_v2));
    if (existing_lin != lineage && !allow_unbound_v2_lineage) {
        refuse(RefusalReason::RunLineageDisagrees, "the layout's lineage of the run is not the lineage the takeover was prepared with");
    }

    std::vector<StreamId> streams;
    if (lineage) streams.push_back(StreamId{StreamKind::Lineage, *lineage});
    streams.push_back(StreamId{StreamKind::Run, run});
    std::map<StreamId, std::uint64_t> initial_sequences;
    if (write.seed_run_from_v2) {
        initial_sequences.emplace(StreamId{StreamKind::Run, run}, journal.sequence);
    }
    Transaction         tx(env, layout, streams, initial_sequences);
    TransactionEncoder& encoder = tx.encoder();
    std::size_t lineage_text_bytes = 0;
    if (lineage) {
        const std::size_t segment = tx.segment(StreamKind::Lineage, *lineage);
        if (env.vouched_planning_for_testing) {
            const VouchedText text = vouch_run_lineage(*write.takeover.run_lineage);
            lineage_text_bytes     = text.text().size();
            (void)encoder.add_record(segment, text);
        } else {
            const std::string_view text =
                detail::RunLineageAccess::canonical_bytes(*write.takeover.run_lineage);
            lineage_text_bytes = text.size();
            (void)encoder.add_record(segment, text);
        }
    }
    const std::size_t run_segment = tx.segment(StreamKind::Run, run);
    if (write.seed_run_from_v2 && write.v2_head_terminal_result &&
        (!run_record.terminal_result() ||
         run_record.terminal_result()->id() != write.v2_head_terminal_result->id())) {
        (void)encoder.add_record(run_segment, write.v2_head_terminal_result->serialize_canonical());
    }
    if (env.vouched_planning_for_testing) {
        (void)encoder.add_record_tree(run_segment, vouch_run_record(run_record), tx.router());
        (void)encoder.add_record(run_segment, vouch_journal_record(journal));
    } else {
        (void)encoder.add_record_tree(run_segment, detail::RunRecordAccess::canonical_bytes(run_record), tx.router());
        (void)encoder.add_record(run_segment, journal.serialize_canonical());
    }

    WritePlan out;
    tx.emit(out);
    tx.keep(out, StreamKind::Run, run, journal.id);
    tx.bind_stream_promote(out, StreamKind::Run, run, journal.id);

    const std::uint64_t run_sequence = tx.sequence(StreamKind::Run, run);
    if (run_sequence != journal.sequence) refuse(RefusalReason::RunSequenceMismatch, "the run stream's next sequence is not the takeover's journal sequence");
    PlannedRunMove move;
    move.run = run;
    if (write.seed_run_from_v2) {
        if (current.has_value()) {
            refuse(RefusalReason::RunRefDisagrees, "cannot seed a run from v2 when a v3 run ref already exists");
        }
    } else {
        move.expected = RefTuple{journal.sequence - 1, write.expected_fence, std::string(write.expected_journal_head)};
        if (tuple_of(current) != move.expected) refuse(RefusalReason::RunRefDisagrees, "the layout's run ref is not the head the takeover was validated against");
        const std::optional<std::string> held = current ? current->lease_id : std::nullopt;
        if (write.expected_lease ? held != std::optional<std::string>(write.expected_lease->id()) : held.has_value()) {
            refuse(RefusalReason::LeaseDisagrees, "the layout's lease is not the lease the takeover was validated against");
        }
    }
    move.next.sequence                = run_sequence;
    move.next.fence                   = journal.continuation.fence;
    move.next.head_id                 = journal.id;
    move.next.latest_command_sequence = current ? current->latest_command_sequence : std::nullopt;
    move.next.from_v2                 = current ? current->from_v2 : write.seed_run_from_v2;
    out.run_moves.push_back(std::move(move));
    if (lineage) {
        out.run_lineages.emplace_back(run, *lineage);
        out.lineage_moves.push_back(
            lineage_move(layout, tx, *lineage, *write.takeover.run_lineage, write.seed_lineage_from_v2));
        tx.keep_lineage(out, *lineage, write.takeover.run_lineage->id(), out.lineage_moves.back().next,
                        written_lineage_head(env, *write.takeover.run_lineage, lineage_text_bytes));
        tx.bind_stream_promote(out, StreamKind::Lineage, *lineage, write.takeover.run_lineage->id());
    }
    WriteEdgeBuilder edge_builder(owner, layout, tx, out);
    edge_builder.add_frame_and_peer_edges();
    if (lineage && write.takeover.run_lineage) {
        edge_builder.add_previous_generation(*lineage, tx.sequence(StreamKind::Lineage, *lineage),
                                             write.takeover.run_lineage->active_generation(),
                                             SegmentKey{StreamKind::Run, run, run_sequence});
    }
    out.edges = edge_builder.finish();
    bind_plan_shared_blobs(out, owner);
    return out;
}

WritePlan plan_v3_relation(V3OrdinalStage& stage, V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                           const RelationWrite& write) {
    const V3LayoutSource& layout = scoped_layout.source();
    if (write.row.parent_run_id() != write.head.data().parent_run_id || write.row.owner_scope() != write.owner_scope ||
        write.head.data().owner_scope != write.owner_scope) {
        refuse(RefusalReason::RelationNamesOtherParent, "the relation row and its head name another parent or owner");
    }
    const std::uint64_t   owner  = stage.owner_ordinal(write.owner_scope);
    const RelationSubject set    = stage.relation_subject(owner, write.head.data().parent_run_id, std::nullopt);
    const std::uint64_t   child  = stage.run_ordinal(owner, write.row.child_run_id());
    // The parent's run head validation read and the write does not move: the layout's ref must be that head.
    std::optional<PlannedReadRef> parent_read;
    if (write.parent_run) {
        const std::uint64_t parent = stage.run_ordinal(owner, write.parent_run->run_id);
        if (write.parent_run_is_v2) {
            if (layout.run_ref(parent).has_value()) {
                refuse(RefusalReason::ParentRunRefDisagrees,
                       "the layout's ref of the parent run disagrees with v2 parent run read");
            }
            parent_read = PlannedReadRef{StreamKind::Run, parent, std::nullopt};
        } else {
            const std::optional<RefTuple> expected =
                RefTuple{write.parent_run->sequence, write.parent_run->fence, write.parent_run->head_id};
            if (tuple_of(layout.run_ref(parent)) != expected) {
                refuse(RefusalReason::ParentRunRefDisagrees, "the layout's ref of the parent run is not the head the relation write was validated against");
            }
            parent_read = PlannedReadRef{StreamKind::Run, parent, expected};
        }
    }
    std::map<StreamId, std::uint64_t> initial_sequences;
    if (write.seed_relation_from_v2) {
        initial_sequences.emplace(StreamId{StreamKind::Relation, set.ordinal}, write.head.epoch());
    }
    Transaction       tx(env, layout, {StreamId{StreamKind::Relation, set.ordinal}}, initial_sequences);
    const std::size_t segment = tx.segment(StreamKind::Relation, set.ordinal);
    std::size_t       head_text_bytes = 0;  // the length of the head's text as encoded
    std::size_t       row_text_bytes  = 0;
    if (env.vouched_planning_for_testing) {
        const VouchedText row_text  = vouch_child_relation(write.row);
        row_text_bytes              = row_text.text().size();
        (void)tx.encoder().add_record(segment, row_text);
        const VouchedText head_text = vouch_child_relation_head(write.head);
        head_text_bytes             = head_text.text().size();
        (void)tx.encoder().add_record(segment, head_text);
    } else {
        const std::string_view row_text  = detail::ChildRelationAccess::canonical_bytes(write.row);
        row_text_bytes                   = row_text.size();
        (void)tx.encoder().add_record(segment, row_text);
        const std::string_view head_text = detail::ChildRelationHeadAccess::canonical_bytes(write.head);
        head_text_bytes                  = head_text.size();
        (void)tx.encoder().add_record(segment, head_text);
    }

    WritePlan out;
    tx.emit(out);
    out.relation_moves.push_back(
        relation_move(layout, tx, set, write.head, write.head_before, write.seed_relation_from_v2));
    planned_at(out, StreamKind::Relation, set.ordinal).columns.child_run_ordinal = child;
    tx.keep_relation(out, set.ordinal, write.head.id(), out.relation_moves.back().next,
                     written_relation_head(env, write.head, head_text_bytes), child,
                     !layout.has_external_writers() ? written_child_relation(env, write.row) : nullptr, row_text_bytes);
    tx.bind_stream_promote(out, StreamKind::Relation, set.ordinal, write.head.id());
    out.child_rows.push_back(PlannedChildRow{owner, set, child, tx.sequence(StreamKind::Relation, set.ordinal)});
    if (parent_read) out.read_refs.push_back(std::move(*parent_read));

    WriteEdgeBuilder edge_builder(owner, layout, tx, out);
    edge_builder.add_frame_and_peer_edges();
    const SegmentKey rel_key{StreamKind::Relation, set.ordinal, tx.sequence(StreamKind::Relation, set.ordinal)};
    edge_builder.add_cross_run(rel_key, write.head.data().parent_run_id);
    edge_builder.add_cross_run_ordinal(rel_key, child);
    out.edges = edge_builder.finish();
    bind_plan_shared_blobs(out, owner);
    return out;
}

void apply_v3_write_plan(V3Stage& stage, const WritePlan& plan) {
    for (const SharedBlobRow& blob : plan.shared_blobs) {
        stage.upsert_shared_blob(blob);
    }
    for (const auto& [run, lineage] : plan.run_lineages) stage.set_run_lineage(run, lineage);
    for (const PlannedSegment& segment : plan.segments) {
        stage.append_segment(segment.key, segment.segment, segment.columns);
        if (segment.kept != nullptr && segment.kept->made_for(segment.segment, stage.layout_serial())) stage.after_commit(segment.kept);
        if (segment.stream_promote != nullptr) stage.after_commit(segment.stream_promote);
    }
    for (const SegmentBlobEdge& edge : plan.segment_blob_edges) {
        stage.add_segment_blob_edge(edge);
    }
    for (const PlannedDigestRow& row : plan.effect_rows) {
        stage.add_effect_id(row.owner, row.run, row.digest, row.run_segment_sequence);
    }
    for (const PlannedDigestRow& row : plan.capsule_rows) {
        stage.add_capsule(row.owner, row.run, row.digest, row.run_segment_sequence);
    }
    for (const PlannedDigestRow& row : plan.synthesis_rows) {
        stage.add_synthesis_head(row.owner, row.run, row.digest, row.run_segment_sequence);
    }
    for (const PlannedGenerationRow& row : plan.generation_rows) {
        stage.add_generation(row.owner, row.lineage, row.generation, row.locator);
    }
    for (const PlannedChildRow& row : plan.child_rows) {
        stage.add_child(row.owner, row.parent, row.child_run, row.relation_segment_sequence);
    }
    for (const SegmentEdge& edge : plan.edges) {
        stage.add_segment_edge(edge);
    }
    for (const PlannedRunMove& move : plan.run_moves) stage.move_run_ref(move.run, move.expected, move.next);
    for (const PlannedRelationMove& move : plan.relation_moves) stage.move_relation_ref(move.subject, move.expected, move.next);
    for (const PlannedLineageMove& move : plan.lineage_moves) stage.move_lineage_ref(move.lineage, move.expected, move.next);
    for (const PlannedReadRef& read : plan.read_refs) {
        switch (read.kind) {
            case StreamKind::Run: stage.expect_run_ref(read.subject, read.expected); break;
            case StreamKind::Relation: stage.expect_relation_ref(RelationSubject{read.subject}, read.expected); break;
            case StreamKind::Lineage: stage.expect_lineage_ref(read.subject, read.expected); break;
            case StreamKind::CoreThread: throw std::invalid_argument("a core thread stream has no ref");
        }
    }
}

WritePlan MemoryV3Codec::plan_publication(Stage& stage, const MemoryV3Layout& layout,
                                          const PublicationWrite& write) const {
    MemoryV3StageAdapter  stage_adapter(stage);
    MemoryV3LayoutAdapter layout_adapter(layout);
    return with_v3_read_scope(layout_adapter, [&](V3ScopedLayout scoped_layout) {
        return plan_v3_publication(stage_adapter, scoped_layout, make_v3_codec_env(*this), write);
    });
}

PreEncodedPublication MemoryV3Codec::pre_encode_publication(const MemoryV3Layout&              layout,
                                                            const transition::TransitionRequest& request) const {
    if (codec_construction(impl_->profile.codec_id, impl_->rules) != CodecConstruction::None) {
        throw std::logic_error("split publication encoding requires uncompressed write codec");
    }
    const ProgramTransitionPublication& pub = request.publication;
    if (pub.fork_source_lineage || pub.recorded_replay_source_lineage) {
        throw std::logic_error("split publication encoding does not support fork or replay source lineages");
    }
    const std::string_view publication_text =
        request.vouched_publication ? request.vouched_publication->text() : request.publication_bytes;
    const CheckedPublicationMeta meta = validate_publication_request_core(request, publication_text);
    const V3CodecEnv             env  = make_v3_codec_env(*this);
    const bool                   write_lease = request.next_lease && !meta.keeps_lease;

    PreEncodedPublication out;
    MemoryV3LayoutAdapter layout_adapter(layout);
    with_v3_read_scope(layout_adapter, [&](V3ScopedLayout scoped_layout) {
        const V3LayoutSource& src = scoped_layout.source();
        out.impl_                 = std::make_unique<PreEncodedPublication::Impl>(env, src);
        auto& p                   = *out.impl_;
        p.layout_serial           = layout.serial();
        p.phase1_data_version     = layout.data_version();
        p.owner_scope             = std::string(request.owner_scope);
        p.run_id                  = pub.run_record.run_id();
        p.journal_id              = pub.journal_record.id;
        p.keeps_lease             = meta.keeps_lease;
        p.write_lease             = write_lease;
        p.has_next_lease          = request.next_lease != nullptr;
        if (request.next_lease) p.next_lease_id = request.next_lease->id();
        p.observed_owner = layout.find_owner(request.owner_scope);
        if (p.observed_owner) {
            p.observed_run = layout.find_run(*p.observed_owner, p.run_id);
            if (p.observed_run) {
                p.observed_run_ref     = layout.run_ref(*p.observed_run);
                p.observed_run_head    = layout.head(StreamKind::Run, *p.observed_run);
                p.observed_run_lineage = layout.run_lineage(*p.observed_run);
            }
        }
        std::vector<Transaction::PhaseStreamSpec> specs;
        if (pub.run_lineage) {
            p.has_own_lineage = true;
            p.own_lineage_id  = pub.run_lineage->lineage_id();
            if (p.observed_owner) {
                p.observed_own_lineage = layout.find_lineage(*p.observed_owner, p.own_lineage_id);
                if (p.observed_own_lineage) {
                    p.observed_own_lineage_ref  = layout.lineage_ref(*p.observed_own_lineage);
                    p.observed_own_lineage_head = layout.head(StreamKind::Lineage, *p.observed_own_lineage);
                }
            }
            specs.push_back(Transaction::PhaseStreamSpec{StreamId{StreamKind::Lineage, p.observed_own_lineage.value_or(0)},
                                                         p.observed_own_lineage.has_value(), 1});
        }
        specs.push_back(Transaction::PhaseStreamSpec{StreamId{StreamKind::Run, p.observed_run.value_or(0)},
                                                     p.observed_run.has_value(), 1});
        const std::vector<std::size_t> added = p.tx.add_phase_streams(env, src, specs);
        if (p.has_own_lineage) {
            p.own_slot_index = added[0];
            p.run_slot_index = added[1];
        } else {
            p.run_slot_index = added[0];
        }
        p.pub_sizes = encode_lineage_and_run_segments(p.tx, env, request, publication_text, write_lease, p.own_slot_index,
                                                      nullptr, std::nullopt, p.run_slot_index, false, nullptr);
    });
    return out;
}

bool MemoryV3Codec::pre_encoded_refs_match(const MemoryV3Layout&        layout,
                                           const PreEncodedPublication& pre) const noexcept {
    if (!pre.impl_) return false;
    const auto& p = *pre.impl_;
    if (layout.serial() != p.layout_serial || layout.data_version() != p.phase1_data_version) {
        return false;
    }
    try {
        const std::optional<std::uint64_t> now_owner = layout.find_owner(p.owner_scope);
        if (now_owner != p.observed_owner) return false;
        const std::optional<std::uint64_t> now_run =
            now_owner ? layout.find_run(*now_owner, p.run_id) : std::nullopt;
        if (now_run != p.observed_run) return false;
        if (now_run.has_value()) {
            if (layout.run_ref(*now_run) != p.observed_run_ref ||
                !same_stream_head(layout.head(StreamKind::Run, *now_run), p.observed_run_head) ||
                layout.run_lineage(*now_run) != p.observed_run_lineage) {
                return false;
            }
        }
        if (p.has_own_lineage) {
            const std::optional<std::uint64_t> now_lin =
                now_owner ? layout.find_lineage(*now_owner, p.own_lineage_id) : std::nullopt;
            if (now_lin != p.observed_own_lineage) return false;
            if (now_lin.has_value()) {
                if (layout.lineage_ref(*now_lin) != p.observed_own_lineage_ref ||
                    !same_stream_head(layout.head(StreamKind::Lineage, *now_lin), p.observed_own_lineage_head)) {
                    return false;
                }
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

WritePlan MemoryV3Codec::finish_pre_encoded_publication(Stage& stage, const MemoryV3Layout& layout,
                                                        PreEncodedPublication&& pre,
                                                        const PublicationWrite& write) const {
    if (!pre.impl_) {
        throw std::invalid_argument("pre-encoded publication is empty");
    }
    auto                                 impl             = std::move(pre.impl_);
    const transition::TransitionRequest& request          = write.request;
    const ProgramTransitionPublication&  pub              = request.publication;
    const transition::TransitionPlan&    plan             = write.plan;
    const ProgramRunRecord&              run_record       = pub.run_record;
    const ProgramJournalRecord&          journal          = pub.journal_record;
    const std::string_view               publication_text =
        request.vouched_publication ? request.vouched_publication->text() : request.publication_bytes;

    if (write.seed_run_from_v2 || write.seed_own_lineage_from_v2 || write.seed_source_lineage_from_v2 ||
        write.seed_parent_relation_from_v2 || write.seed_own_relation_from_v2 || write.own_relation_read_is_v2 ||
        write.v2_head_terminal_result.has_value()) {
        throw std::logic_error("split publication encoding does not support v2 seeding");
    }
    if (pub.fork_source_lineage || pub.recorded_replay_source_lineage) {
        throw std::logic_error("split publication encoding does not support fork or replay source lineages");
    }
    if (request.owner_scope != impl->owner_scope || run_record.run_id() != impl->run_id ||
        journal.id != impl->journal_id || pub.run_lineage.has_value() != impl->has_own_lineage ||
        (impl->has_own_lineage && pub.run_lineage->lineage_id() != impl->own_lineage_id) ||
        (request.next_lease != nullptr) != impl->has_next_lease ||
        (impl->has_next_lease && request.next_lease->id() != impl->next_lease_id)) {
        throw std::invalid_argument("pre-encoded publication does not match write request");
    }
    validate_publication_relation_plan(request, plan);

    MemoryV3StageAdapter  stage_adapter(stage);
    MemoryV3LayoutAdapter layout_adapter(layout);
    const V3CodecEnv      env = make_v3_codec_env(*this);
    return with_v3_read_scope(layout_adapter, [&](V3ScopedLayout scoped_layout) {
        const V3LayoutSource& src   = scoped_layout.source();
        const std::uint64_t   owner = stage_adapter.owner_ordinal(request.owner_scope);
        const std::uint64_t   run   = stage_adapter.run_ordinal(owner, run_record.run_id());

        std::optional<std::uint64_t> own_lineage_ord;
        if (pub.run_lineage) {
            own_lineage_ord = stage_adapter.lineage_ordinal(owner, pub.run_lineage->lineage_id());
        }

        std::optional<RelationSubject> parent_set;
        std::optional<RelationSubject> own_set;
        std::uint64_t                  child_ordinal = 0;
        if (plan.relation_row) {
            parent_set    = stage_adapter.relation_subject(owner, plan.relation_head->data().parent_run_id, std::nullopt);
            child_ordinal = stage_adapter.run_ordinal(owner, plan.relation_row->child_run_id());
        }
        if (plan.closed_relation_head) {
            own_set = stage_adapter.relation_subject(owner, plan.closed_relation_head->data().parent_run_id, std::nullopt);
        }

        std::optional<PlannedReadRef> own_relation_read;
        if (plan.own_relation_read && !own_set) {
            const RelationSubject                          set  = stage_adapter.relation_subject(owner, run_record.logical_run_id(), std::nullopt);
            const std::optional<ProgramChildRelationHead>& head = plan.own_relation_read->head;
            std::optional<RefTuple>                        expected;
            if (head) expected = RefTuple{head->epoch(), std::nullopt, head->id()};
            if (tuple_of(src.relation_ref(set)) != expected) {
                refuse(RefusalReason::OwnRelationRefDisagrees,
                       "the layout's ref of the run's own relation set is not the head the publication was validated against");
            }
            own_relation_read = PlannedReadRef{StreamKind::Relation, set.ordinal, std::move(expected)};
        }

        if (impl->own_slot_index) {
            impl->tx.bind_slot_subject(*impl->own_slot_index, *own_lineage_ord);
        }
        impl->tx.bind_slot_subject(impl->run_slot_index, run);
        impl->tx.refresh_data_version(src);

        std::vector<Transaction::PhaseStreamSpec> rel_specs;
        if (parent_set) {
            rel_specs.push_back(Transaction::PhaseStreamSpec{StreamId{StreamKind::Relation, parent_set->ordinal}, true, 1});
        }
        if (own_set) {
            rel_specs.push_back(Transaction::PhaseStreamSpec{StreamId{StreamKind::Relation, own_set->ordinal}, true, 1});
        }
        if (!rel_specs.empty()) {
            (void)impl->tx.add_phase_streams(env, src, rel_specs);
        }

        const EncodedRelationSizes rel_sizes =
            encode_relation_segments(impl->tx, env, request, plan, parent_set, own_set);
        return finalize_publication_plan(impl->tx, src, env, write, publication_text, owner, run, own_lineage_ord,
                                         std::nullopt, parent_set, own_set, child_ordinal,
                                         std::move(own_relation_read), impl->keeps_lease, impl->write_lease,
                                         impl->pub_sizes, rel_sizes);
    });
}

WritePlan MemoryV3Codec::plan_takeover(Stage& stage, const MemoryV3Layout& layout, const TakeoverWrite& write) const {
    MemoryV3StageAdapter  stage_adapter(stage);
    MemoryV3LayoutAdapter layout_adapter(layout);
    return with_v3_read_scope(layout_adapter, [&](V3ScopedLayout scoped_layout) {
        return plan_v3_takeover(stage_adapter, scoped_layout, make_v3_codec_env(*this), write);
    });
}

WritePlan MemoryV3Codec::plan_relation(Stage& stage, const MemoryV3Layout& layout, const RelationWrite& write) const {
    MemoryV3StageAdapter  stage_adapter(stage);
    MemoryV3LayoutAdapter layout_adapter(layout);
    return with_v3_read_scope(layout_adapter, [&](V3ScopedLayout scoped_layout) {
        return plan_v3_relation(stage_adapter, scoped_layout, make_v3_codec_env(*this), write);
    });
}

void MemoryV3Codec::apply_write_plan(Stage& stage, const WritePlan& plan) {
    MemoryV3StageAdapter stage_adapter(stage);
    apply_v3_write_plan(stage_adapter, plan);
}

Stage MemoryV3Codec::write_publication(MemoryV3Layout& layout, const PublicationWrite& write) const {
    Stage stage = layout.begin_stage();
    apply_write_plan(stage, plan_publication(stage, layout, write));
    return stage;
}
Stage MemoryV3Codec::write_takeover(MemoryV3Layout& layout, const TakeoverWrite& write) const {
    Stage stage = layout.begin_stage();
    apply_write_plan(stage, plan_takeover(stage, layout, write));
    return stage;
}
Stage MemoryV3Codec::write_relation(MemoryV3Layout& layout, const RelationWrite& write) const {
    Stage stage = layout.begin_stage();
    apply_write_plan(stage, plan_relation(stage, layout, write));
    return stage;
}

// ---------------------------------------------------------------------------------------------------------------------
// The reader.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

struct Decoded {
    SegmentKey           key;
    StoredSegmentColumns columns;
    PointRead            read;
    bool                 is_reencoded_head = false;
};

class ReencodedFirstSeqSource final : public SegmentSource {
public:
    ReencodedFirstSeqSource(SegmentSource& inner, StreamKind kind, std::uint64_t subject,
                            std::uint64_t first_sequence) noexcept
        : inner_(inner), kind_(kind), subject_(subject), first_sequence_(first_sequence) {}

    std::vector<std::optional<StoredSegment>> fetch(std::span<const SegmentKey> keys) override {
        return inner_.fetch(keys);
    }

    [[nodiscard]] std::uint64_t stream_first_sequence(StreamKind kind, std::uint64_t subject) const override {
        if (kind == kind_ && subject == subject_) {
            return first_sequence_;
        }
        return inner_.stream_first_sequence(kind, subject);
    }

private:
    SegmentSource& inner_;
    StreamKind     kind_;
    std::uint64_t  subject_        = 0;
    std::uint64_t  first_sequence_ = 1;
};

Decoded decode_segment_at(const V3CodecEnv& codec_env, const V3LayoutSource& layout, const SegmentKey& key,
                          const StoredSegmentColumns& columns, const std::optional<RefHead>& target_ref) {
    std::unique_ptr<SegmentSource> source = layout.open_point_read_source(key);
    if (!source) throw std::logic_error("layout.open_point_read_source returned null");
    std::optional<CodecKept> kept;
    if (codec_env.kept_owner != nullptr) {
        const auto& owner_impl = CodecKeptAccess::get(*codec_env.kept_owner);
        kept.emplace(layout, *owner_impl.table, CodecKeptAccess::counters(*codec_env.kept_owner),
                     codec_env.can_keep_cold_reads(), StreamId{key.kind, key.subject}, target_ref,
                     codec_env.pending_keeps, std::nullopt, codec_env.batch_kept, codec_env.keep_head_content);
    }
    const auto is_valid_reencoded = [&](const std::optional<ReencodedStreamInfo>& reenc) -> bool {
        if (!reenc.has_value() || !target_ref || reenc->head_sequence != target_ref->sequence) {
            return false;
        }
        if (key.kind == StreamKind::Run) {
            if (reenc->initial_sequence &&
                (*reenc->initial_sequence < 1 || *reenc->initial_sequence >= reenc->head_sequence)) {
                return false;
            }
            return key.sequence == reenc->head_sequence ||
                   (reenc->initial_sequence && key.sequence == *reenc->initial_sequence);
        }
        if (key.kind == StreamKind::Relation) {
            return !reenc->initial_sequence.has_value() && key.sequence == reenc->head_sequence;
        }
        return false;
    };

    bool                     used_reencoded_fallback = false;
    bool                     known_reencoded_head    = false;
    const StreamReadEnv      stream_read_env = read_env_for_stream(codec_env, layout, key.kind, key.subject);
    std::optional<PointRead> read_opt;
    try {
        read_opt.emplace(assemble_point_read(stream_read_env, *source, key, kept ? &*kept : nullptr));
    } catch (const RecordV3Error& err) {
        const bool retryable =
            (err.code() == RecordV3ErrorCode::MissingReference || err.code() == RecordV3ErrorCode::FrameBroken) &&
            (key.kind == StreamKind::Run || key.kind == StreamKind::Relation) &&
            target_ref && !target_ref->from_v2;
        if (!retryable) {
            throw;
        }
        const auto reenc = layout.reencoded_stream_info(StreamId{key.kind, key.subject});
        if (!is_valid_reencoded(reenc)) {
            throw;
        }
        ReencodedFirstSeqSource reenc_source(*source, key.kind, key.subject,
                                             reenc->initial_sequence.value_or(reenc->head_sequence));
        read_opt.emplace(assemble_point_read(stream_read_env, reenc_source, key, kept ? &*kept : nullptr));
        used_reencoded_fallback = true;
        known_reencoded_head    = (key.sequence == reenc->head_sequence);
    }
    PointRead& read = *read_opt;
    if (!used_reencoded_fallback && target_ref && !target_ref->from_v2 &&
        (key.kind == StreamKind::Run || key.kind == StreamKind::Relation)) {
        const std::uint64_t observed_first =
            read.head_frame != nullptr ? read.head_frame->first_sequence
                                       : source->stream_first_sequence(key.kind, key.subject);
        if (observed_first > 1) {
            const auto reenc = layout.reencoded_stream_info(StreamId{key.kind, key.subject});
            if (!is_valid_reencoded(reenc) ||
                reenc->initial_sequence.value_or(reenc->head_sequence) != observed_first) {
                corrupt(CorruptReason::SegmentNotHeld, "missing initial segment on non-reencoded stream");
            }
            known_reencoded_head = (key.sequence == reenc->head_sequence);
        }
    }
    read.decoder.rebuild_segment_verify_peers(read.target);
    if (kept) kept->keep_after_cold_read(key, read.header, read.head_frame, read.frame_digests);
    if (codec_env.keep_head_content && codec_env.pending_keeps != nullptr && codec_env.can_keep_cold_reads() &&
        layout.has_external_writers() && !layout.has_data_version() && target_ref &&
        target_ref->sequence == key.sequence && read.peer_digests_complete && !read.frame_digests.empty()) {
        try {
            ContentDigestProof proof;
            proof.head_sequence      = key.sequence;
            proof.head_id            = target_ref->head_id;
            proof.target_peers       = read.target_peers_bytes;
            proof.peer_frame_digests = read.peer_frame_digests;
            if (key.kind == StreamKind::Relation) {
                proof.column_ordinal = columns.child_run_ordinal;
            } else if (key.kind == StreamKind::Lineage) {
                proof.column_ordinal = columns.generation_ordinal;
            }
            codec_env.pending_keeps->proofs.insert_or_assign(
                std::pair{layout.serial(), StreamId{key.kind, key.subject}}, std::move(proof));
        } catch (...) {
        }
    }
    return Decoded{key, columns, std::move(read), known_reencoded_head};
}

const FormatEntry& format_of(const SegmentEntry& entry) {
    const FormatEntry* format = find_format_code(static_cast<std::uint32_t>(entry.format_code));
    if (format == nullptr || format->code != entry.format_code) corrupt(CorruptReason::UnknownFormat, "an entry names a format the schema does not declare");
    return *format;
}

// The entries a reader does not parse are rebuilt and their own ids verified all the same: a full-segment rebuild does
// not check an id.
void verify_unparsed(PointRead& read, const std::vector<bool>& parsed) {
    for (std::size_t i = 0; i < parsed.size(); ++i) {
        if (!parsed[i]) (void)read.decoder.rebuild_and_verify_ref(read.target, i);
    }
}

// Formats permitted as standalone archival entries inside a verified re-encoded run head segment.
constexpr std::uint32_t kFormatCodeEvent                = 1;
constexpr std::uint32_t kFormatCodeCommandJournalEntry  = 11;
constexpr std::uint32_t kFormatCodeEffectOutboxEntry    = 13;
constexpr std::uint32_t kFormatCodeMigrationCapsule     = 18;
constexpr std::uint32_t kFormatCodeChildSynthesisRecord = 20;
constexpr std::uint32_t kFormatCodeMigrationPlan        = 23;
constexpr std::uint32_t kFormatCodeHookOutboxEntry      = 24;
constexpr std::uint32_t kFormatCodeContextArtifact      = 25;
constexpr std::uint32_t kFormatCodeContextEpoch         = 26;
constexpr std::uint32_t kFormatCodeContextReceipt       = 27;

bool is_archival_only_format_code(std::uint32_t code) noexcept {
    switch (code) {
        case kFormatCodeEffectOutboxEntry:
        case kFormatCodeChildSynthesisRecord:
        case kFormatCodeMigrationPlan:
        case kFormatCodeHookOutboxEntry:
        case kFormatCodeContextArtifact:
        case kFormatCodeContextEpoch:
        case kFormatCodeContextReceipt:
            return true;
        default:
            return false;
    }
}

std::optional<ReencodedStreamInfo> verified_reencoded_run_info(const V3LayoutSource&        layout,
                                                               std::uint64_t                run,
                                                               const std::optional<RunRef>& ref) {
    if (!ref || ref->from_v2) return std::nullopt;
    const auto info = layout.reencoded_stream_info(StreamId{StreamKind::Run, run});
    if (!info) return std::nullopt;
    if (info->head_sequence != ref->sequence) {
        corrupt(CorruptReason::BeyondRef, "the re-encoded run head sequence disagrees with the run ref");
    }
    if (info->initial_sequence && (*info->initial_sequence < 1 || *info->initial_sequence >= info->head_sequence)) {
        corrupt(CorruptReason::JournalSequence, "the re-encoded run initial sequence is invalid");
    }
    return info;
}

std::optional<ReencodedStreamInfo> verified_reencoded_relation_info(const V3LayoutSource&             layout,
                                                                    RelationSubject                   parent,
                                                                    const std::optional<RelationRef>& ref) {
    if (!ref || ref->from_v2) return std::nullopt;
    const auto info = layout.reencoded_stream_info(StreamId{StreamKind::Relation, parent.ordinal});
    if (!info) return std::nullopt;
    if (info->head_sequence != ref->sequence || info->initial_sequence.has_value()) {
        corrupt(CorruptReason::BeyondRef, "the re-encoded relation metadata disagrees with the relation ref");
    }
    return info;
}

bool is_reencodable_run_head_state(V3ScopedLayout                              scoped_layout,
                                   const V3CodecEnv&                           env,
                                   std::uint64_t                               run,
                                   const std::optional<RunRef>&                ref,
                                   const ProgramRunRecord&                     run_record,
                                   const std::optional<ProgramExecutionLease>& lease) {
    if (lease.has_value() || (ref && ref->lease_id.has_value())) {
        return false;
    }
    if (transition::is_final(run_record.continuation().state)) {
        return true;
    }
    const V3LayoutSource& layout  = scoped_layout.source();
    const auto            owner   = layout.run_owner(run);
    const auto            lineage = layout.run_lineage(run);
    if (!owner || !lineage) {
        return false;
    }
    const auto lin_ref = layout.lineage_ref(*lineage);
    if (!lin_ref || lin_ref->from_v2 || lin_ref->sequence == 0) {
        return false;
    }
    const LineageSegmentContent head_seg =
        read_v3_lineage_segment_with_ref(scoped_layout, env, *lineage, lin_ref->sequence, lin_ref);
    const std::uint64_t active_gen = head_seg.head ? head_seg.head->active_generation() : 0;
    if (active_gen <= 1 || active_gen > lin_ref->sequence) {
        return false;
    }
    if (head_seg.head->active_run_record_id() == run_record.id() ||
        head_seg.head->active_journal_head() == run_record.journal_head()) {
        return false;
    }
    const auto active_gen_loc = layout.generation(*owner, *lineage, active_gen);
    if (!active_gen_loc.has_value() || active_gen_loc->run_ordinal == run) {
        return false;
    }
    std::optional<std::uint64_t>     gen_num;
    std::optional<GenerationLocator> gen_loc;
    for (std::uint64_t g = 1; g < active_gen; ++g) {
        const auto cand = layout.generation(*owner, *lineage, g);
        if (cand && cand->run_ordinal == run) {
            gen_num = g;
            gen_loc = *cand;
            break;
        }
    }
    if (!gen_num || !gen_loc || gen_loc->lineage_segment_sequence == 0 ||
        gen_loc->lineage_segment_sequence >= lin_ref->sequence) {
        return false;
    }
    const LineageSegmentContent prev_lin_seg =
        read_v3_lineage_segment_with_ref(scoped_layout, env, *lineage, gen_loc->lineage_segment_sequence, lin_ref);
    if (!prev_lin_seg.generation || prev_lin_seg.generation->generation() != *gen_num ||
        prev_lin_seg.generation->run_id() != run_record.run_id()) {
        return false;
    }
    const auto next_gen_loc = layout.generation(*owner, *lineage, *gen_num + 1);
    if (!next_gen_loc || next_gen_loc->lineage_segment_sequence <= gen_loc->lineage_segment_sequence ||
        next_gen_loc->lineage_segment_sequence > lin_ref->sequence) {
        return false;
    }
    const LineageSegmentContent next_lin_seg =
        read_v3_lineage_segment_with_ref(scoped_layout, env, *lineage, next_gen_loc->lineage_segment_sequence, lin_ref);
    if (!next_lin_seg.generation || next_lin_seg.generation->generation() != *gen_num + 1 ||
        next_lin_seg.generation->predecessor_generation_id() != prev_lin_seg.generation->id()) {
        return false;
    }
    if (const auto rep = next_lin_seg.generation->replacement_receipt()) {
        if (rep->source_run_id() == run_record.run_id() &&
            rep->source_run_record_id() == run_record.id() &&
            rep->source_journal_head() == run_record.journal_head()) {
            return true;
        }
    }
    if (const auto gm = next_lin_seg.generation->graph_migration_receipt()) {
        if (gm->capsule().source_run_id() == run_record.run_id()) {
            for (std::uint64_t seq = next_gen_loc->lineage_segment_sequence;
                 seq > gen_loc->lineage_segment_sequence;) {
                --seq;
                const LineageSegmentContent src_seg =
                    (seq == gen_loc->lineage_segment_sequence)
                        ? prev_lin_seg
                        : read_v3_lineage_segment_with_ref(scoped_layout, env, *lineage, seq, lin_ref);
                if (src_seg.head && src_seg.head->id() == gm->capsule().source_lineage_head_id()) {
                    return src_seg.head->active_generation() == *gen_num &&
                           src_seg.head->active_run_record_id() == run_record.id() &&
                           src_seg.head->active_journal_head() == run_record.journal_head();
                }
            }
        }
    }
    return false;
}

RunSegmentContent build_run_segment_content(
    V3ScopedLayout scoped_layout,
    const V3CodecEnv&                                                           env,
    std::uint64_t                                                               run,
    std::uint64_t                                                               sequence,
    PointRead&                                                                  read,
    const std::optional<std::optional<ProgramExecutionLease>>&                  known_lease_at_ref_seq,
    std::map<std::uint64_t, std::set<std::pair<std::string, std::string>>>*     lineage_bindings,
    const std::optional<RunRef>&                                                ref,
    bool                                                                        allow_retired_without_ref = false,
    bool                                                                        for_backfill              = false,
    bool                                                                        known_reencoded_head      = false) {
    const V3LayoutSource& layout = scoped_layout.source();
    RunSegmentContent content;
    content.sequence = sequence;
    content.peers    = read.peers;
    std::optional<std::size_t> root;
    std::size_t                archival_only_count = 0;
    std::vector<std::size_t>   event_indices;
    std::vector<std::size_t>   command_indices;
    std::vector<std::size_t>   capsule_indices;
    std::vector<std::size_t>   extra_indices;
    for (std::size_t i = 0; i < read.header.entry_count; ++i) {
        const FormatEntry& format = format_of(read.decoder.entry(read.target, i));
        if (format.transaction_root) {
            if (root) corrupt(CorruptReason::DuplicateEntry, "a run segment holds two publication entries");
            root = i;
        } else if (format.code == kFormatCodeEvent) {
            event_indices.push_back(i);
        } else if (format.code == kFormatCodeCommandJournalEntry) {
            command_indices.push_back(i);
        } else if (format.code == kFormatCodeMigrationCapsule) {
            capsule_indices.push_back(i);
        } else if (is_archival_only_format_code(format.code)) {
            ++archival_only_count;
            extra_indices.push_back(i);
        }
    }
    if (ref) {
        if (sequence > ref->sequence) corrupt(CorruptReason::BeyondRef, "the segment is above the run's ref");
    } else if (!allow_retired_without_ref) {
        corrupt(CorruptReason::BeyondRef, "the segment is above the run's ref");
    }
    std::vector<bool>                   parsed(read.header.entry_count, false);
    std::optional<ProgramRunRecord>     takeover_run;
    std::optional<ProgramJournalRecord> takeover_journal;
    for (std::size_t i = 0; i < read.header.entry_count; ++i) {
        const SegmentEntry& entry  = read.decoder.entry(read.target, i);
        const FormatEntry&  format = format_of(entry);
        if (root && i == *root) {
            content.publication_text = read.decoder.rebuild_and_verify(read.target, i);
            content.publication =
                decode_typed_transition_publication(read.decoder, read.target, i, command_entry_memo_of(env));
            parsed[i]                = true;
        } else if (!root && format.format == kRunRecordFormat) {
            if (takeover_run) corrupt(CorruptReason::DuplicateEntry, "a takeover segment holds two run records");
            takeover_run = decode_typed_run_record(read.decoder, read.target, i);
            parsed[i]    = true;
        } else if (!root && format.format == kJournalRecordFormat) {
            if (takeover_journal) corrupt(CorruptReason::DuplicateEntry, "a takeover segment holds two journal records");
            takeover_journal = decode_typed_journal_record(read.decoder, read.target, i);
            parsed[i]        = true;
        } else if (format.format == ProgramExecutionLease::format_name()) {
            if (content.lease) corrupt(CorruptReason::DuplicateEntry, "a run segment holds two leases");
            content.lease = ProgramExecutionLease::parse(read.decoder.rebuild_and_verify_ref(read.target, i));
            parsed[i]     = true;
        } else if (format.format == GraphMigrationCapsule::format_name()) {
            if (!content.capsule) {
                content.capsule = GraphMigrationCapsule::parse(read.decoder.rebuild_and_verify_ref(read.target, i));
                parsed[i]       = true;
            }
        }
    }
    if (!root) {
        if (!takeover_run || !takeover_journal) corrupt(CorruptReason::MissingEntry, "a run segment holds neither a publication nor a takeover");
        content.takeover = TakeoverContent{std::move(*takeover_run), std::move(*takeover_journal)};
    }
    const bool has_extra_events =
        content.publication && event_indices.size() > content.publication->events.size();
    const bool has_extra_commands =
        content.publication && command_indices.size() > content.publication->commands.size();
    const bool needs_archival_decode =
        archival_only_count > 0 || capsule_indices.size() > 1 || has_extra_events || has_extra_commands;
    std::optional<ReencodedStreamInfo> reenc;
    if (needs_archival_decode) {
        if (!content.publication) {
            corrupt(CorruptReason::DuplicateEntry, "a takeover segment cannot hold archival entries");
        }
        reenc = verified_reencoded_run_info(layout, run, ref);
        if (!reenc || sequence != reenc->head_sequence ||
            !is_reencodable_run_head_state(scoped_layout, env, run, ref, content.run(), content.lease)) {
            if (capsule_indices.size() > 1) {
                corrupt(CorruptReason::DuplicateEntry, "a run segment holds two capsules");
            }
            corrupt(CorruptReason::DuplicateEntry,
                    "a non-reencoded run segment cannot hold standalone archival entries");
        }
        content.is_reencoded_head = true;
        if (has_extra_events) {
            std::set<std::string, std::less<>> pub_event_ids;
            for (const auto& ev : content.publication->events) {
                pub_event_ids.insert(ev.id);
            }
            for (const std::size_t idx : event_indices) {
                ProgramEvent ev = decode_typed_event(read.decoder, read.target, idx);
                if (pub_event_ids.count(ev.id) == 0) {
                    content.archived_events.push_back(std::move(ev));
                    parsed[idx] = true;
                }
            }
        }
        if (has_extra_commands) {
            std::set<std::string, std::less<>> pub_cmd_ids;
            for (const auto& cmd : content.publication->commands) {
                pub_cmd_ids.insert(cmd.id());
            }
            for (const std::size_t idx : command_indices) {
                ProgramJavaScriptCommandJournalEntry cmd =
                    decode_typed_command_journal_entry(read.decoder, read.target, idx, command_entry_memo_of(env));
                if (pub_cmd_ids.count(cmd.id()) == 0) {
                    content.archived_commands.push_back(std::move(cmd));
                    parsed[idx] = true;
                }
            }
        }
        for (std::size_t c = 1; c < capsule_indices.size(); ++c) {
            const std::size_t idx = capsule_indices[c];
            content.archived_capsules.push_back(
                GraphMigrationCapsule::parse(read.decoder.rebuild_and_verify_ref(read.target, idx)));
            parsed[idx] = true;
        }
        std::map<std::string, ContextArtifact, std::less<>> context_artifacts;
        std::vector<ContextEpoch>                           context_epochs;
        std::map<std::string, json, std::less<>>            context_receipts;
        for (const std::size_t idx : extra_indices) {
            const SegmentEntry& entry  = read.decoder.entry(read.target, idx);
            const FormatEntry&  format = format_of(entry);
            const std::string&  text   = read.decoder.rebuild_and_verify_ref(read.target, idx);
            if (format.code == kFormatCodeEffectOutboxEntry) {
                content.archived_effects.push_back(
                    ProgramEffectOutboxEntryAccess::parse_json(neograph::detail::parse_json_strict(text)));
            } else if (format.code == kFormatCodeChildSynthesisRecord) {
                content.archived_child_synthesis_records.push_back(
                    ProgramChildSynthesisRecordAccess::parse_json(neograph::detail::parse_json_strict(text)));
            } else if (format.code == kFormatCodeMigrationPlan) {
                if (content.archived_migration_plan) {
                    corrupt(CorruptReason::DuplicateEntry, "a re-encoded run segment holds two migration plans");
                }
                content.archived_migration_plan =
                    MigrationPlanAccess::parse_json(neograph::detail::parse_json_strict(text));
            } else if (format.code == kFormatCodeHookOutboxEntry) {
                content.archived_hook_outbox_entries.push_back(HookOutboxEntry::parse(text));
            } else if (format.code == kFormatCodeContextArtifact) {
                ContextArtifact art = ContextArtifact::parse(text);
                auto [it, inserted] = context_artifacts.emplace(art.id(), art);
                if (!inserted && it->second.serialize_canonical() != art.serialize_canonical()) {
                    corrupt(CorruptReason::DuplicateEntry, "conflicting duplicate context artifacts");
                }
            } else if (format.code == kFormatCodeContextEpoch) {
                context_epochs.push_back(ContextEpoch::parse(text));
            } else if (format.code == kFormatCodeContextReceipt) {
                json doc = neograph::detail::parse_json_strict(text);
                if (!doc.is_object() || !doc.contains("context_epoch_id") ||
                    !doc.at("context_epoch_id").is_string()) {
                    corrupt(CorruptReason::MissingEntry, "archival context receipt lacks context_epoch_id");
                }
                const std::string ep_id = doc.at("context_epoch_id").get<std::string>();
                if (!context_receipts.emplace(ep_id, std::move(doc)).second) {
                    corrupt(CorruptReason::DuplicateEntry, "duplicate archival context receipt for epoch");
                }
            }
            parsed[idx] = true;
        }
        if (context_epochs.size() != context_receipts.size()) {
            corrupt(CorruptReason::MissingEntry, "archival context epochs and receipts count mismatch");
        }
        std::sort(context_epochs.begin(), context_epochs.end(), [](const ContextEpoch& lhs, const ContextEpoch& rhs) {
            return lhs.sequence() < rhs.sequence();
        });
        std::set<std::string, std::less<>> used_artifact_ids;
        std::optional<std::uint64_t>       prev_ep_seq;
        for (const ContextEpoch& ep : context_epochs) {
            if (prev_ep_seq && ep.sequence() == *prev_ep_seq) {
                corrupt(CorruptReason::DuplicateEntry, "duplicate archival context epoch sequence");
            }
            if (content.publication->context_publication &&
                ep.sequence() == content.publication->context_publication->epoch.sequence()) {
                corrupt(CorruptReason::DuplicateEntry,
                        "archival context epoch collides with head publication context epoch");
            }
            prev_ep_seq = ep.sequence();
            const auto rec_it = context_receipts.find(ep.id());
            if (rec_it == context_receipts.end()) {
                corrupt(CorruptReason::MissingEntry, "archival context epoch lacks its assembly receipt");
            }
            const auto&                  id_order = ep.ordered_artifact_ids() ? *ep.ordered_artifact_ids()
                                                                              : ep.artifact_ids();
            std::vector<ContextArtifact> ep_artifacts;
            ep_artifacts.reserve(id_order.size());
            for (const std::string& aid : id_order) {
                const auto art_it = context_artifacts.find(aid);
                if (art_it == context_artifacts.end()) {
                    corrupt(CorruptReason::MissingEntry, "archival context epoch names missing artifact");
                }
                ep_artifacts.push_back(art_it->second);
                used_artifact_ids.insert(aid);
            }
            ContextAssemblyReceipt receipt =
                neograph::detail::ContextAssemblyReceiptAccess::parse_json(rec_it->second, ep, ep_artifacts);
            content.archived_context_publications.push_back(
                ProgramContextPublication{ep, std::move(ep_artifacts), std::move(receipt)});
        }
        if (used_artifact_ids.size() != context_artifacts.size()) {
            corrupt(CorruptReason::DuplicateEntry, "re-encoded segment holds unreferenced context artifact");
        }
    } else if (known_reencoded_head && content.publication) {
        if (!is_reencodable_run_head_state(scoped_layout, env, run, ref, content.run(), content.lease)) {
            corrupt(CorruptReason::JournalSequence, "a re-encoded run head must be in a final or superseded state");
        }
        content.is_reencoded_head = true;
    }
    verify_unparsed(read, parsed);

    // Columns against bodies (design 3.5 item 4).
    const auto owner = layout.run_owner(run);
    if (!owner) corrupt(CorruptReason::NoTableRow, "the run has no row in the tables");
    const ProgramJournalRecord& journal    = content.journal();
    const ProgramRunRecord&     run_record = content.run();
    if (journal.sequence != sequence) corrupt(CorruptReason::JournalSequence, "the journal record's sequence is not the segment's");
    if (run_record.journal_head() != journal.id) corrupt(CorruptReason::JournalHead, "the run record's journal head is not the journal record");
    if (layout.find_owner(run_record.owner_scope()) != owner) corrupt(CorruptReason::OwnerMismatch, "the run record's owner is not the run's owner");
    if (layout.find_run(*owner, run_record.run_id()) != std::optional<std::uint64_t>(run)) {
        corrupt(CorruptReason::SubjectMismatch, "the run record's run id is not the run's");
    }
    if (content.lease) {
        if (layout.find_owner(content.lease->owner_scope()) != owner) {
            corrupt(CorruptReason::OwnerMismatch, "the lease's owner is not the run's owner");
        }
        if (layout.find_run(*owner, content.lease->run_id()) != std::optional<std::uint64_t>(run)) {
            corrupt(CorruptReason::SubjectMismatch, "the lease's run id is not the run's");
        }
    }
    if (ref) {
        if (sequence == ref->sequence) {
            if (journal.id != ref->head_id) corrupt(CorruptReason::RefHeadId, "the ref's head id is not the journal record's");
            if (journal.continuation.fence != ref->fence) corrupt(CorruptReason::RefFence, "the ref's fence is not the journal record's");
        }
        if (sequence == ref->sequence) {
            if (content.lease) {
                const bool names_this = ref->lease_id && ref->lease_segment_sequence == std::optional<std::uint64_t>(sequence);
                if (!(names_this && *ref->lease_id == content.lease->id())) {
                    corrupt(CorruptReason::LeaseColumns, "the ref's lease columns are not the lease the head segment took");
                }
            } else if (ref->lease_id.has_value() || ref->lease_segment_sequence.has_value()) {
                const std::uint64_t run_first =
                    ref->from_v2 ? layout.first_sequence(StreamKind::Run, run).value_or(1) : 1;
                if (!ref->lease_id || !ref->lease_segment_sequence || *ref->lease_segment_sequence < run_first ||
                    *ref->lease_segment_sequence >= sequence || !content.publication) {
                    corrupt(CorruptReason::LeaseColumns, "the ref's lease columns do not name a lease an earlier segment took");
                }
                const std::optional<ProgramExecutionLease>* taken_ptr = nullptr;
                std::optional<RunSegmentContent>            fallback_taken;
                if (known_lease_at_ref_seq.has_value()) {
                    taken_ptr = &*known_lease_at_ref_seq;
                } else {
                    fallback_taken.emplace(read_v3_run_segment_with_ref(scoped_layout, env, run, *ref->lease_segment_sequence, ref));
                    taken_ptr = &fallback_taken->lease;
                }
                if (!*taken_ptr || (*taken_ptr)->id() != *ref->lease_id) {
                    corrupt(CorruptReason::LeaseColumns, "the ref's lease columns name a segment that does not hold the lease");
                }
            }
        } else if (ref->lease_segment_sequence == std::optional<std::uint64_t>(sequence)) {
            if (!content.lease || !ref->lease_id || content.lease->id() != *ref->lease_id) {
                corrupt(CorruptReason::LeaseColumns, "the ref's lease columns name a segment that does not hold the lease");
            }
        }
        const bool has_commands =
            (content.publication && !content.publication->commands.empty()) || !content.archived_commands.empty();
        if (has_commands) {
            const auto& latest = ref->latest_command_sequence;
            if (!latest || *latest < sequence || (sequence == ref->sequence && *latest != sequence)) {
                corrupt(CorruptReason::CommandColumn, "the ref's latest command column does not name the segment's commands");
            }
        } else if (ref->latest_command_sequence == std::optional<std::uint64_t>(sequence)) {
            corrupt(CorruptReason::CommandColumn, "the ref's latest command column names a segment without a command");
        }
    }
    if (content.publication) {
        const ProgramTransitionPublication& pub = *content.publication;
        std::vector<std::uint64_t> head_lineages;
        for (const std::optional<ProgramRunLineage>* head :
             {&pub.run_lineage, &pub.fork_source_lineage, &pub.recorded_replay_source_lineage}) {
            if (!head->has_value()) continue;
            if (const auto found = layout.find_lineage(*owner, (*head)->lineage_id())) head_lineages.push_back(*found);
        }
        for (const TransactionPeer& peer : content.peers) {
            if (peer.kind == StreamKind::Lineage &&
                std::find(head_lineages.begin(), head_lineages.end(), peer.subject) == head_lineages.end()) {
                corrupt(CorruptReason::PeerSubject, "a lineage peer is not the lineage of any lineage head of the publication");
            }
        }
        const bool skip_retired_run_indexes = allow_retired_without_ref && !ref.has_value();
        if (!skip_retired_run_indexes) {
            for (const ProgramEffectOutboxEntry& effect : pub.effects) {
                if (layout.effect_id_segment(*owner, run, digest_bytes(effect.effect().effect_id())) !=
                    std::optional<std::uint64_t>(sequence)) {
                    corrupt(CorruptReason::EffectRow, "an effect id's index row does not name the segment");
                }
            }
            for (const ProgramChildSynthesisRecord& record : pub.child_synthesis_records) {
                if (layout.synthesis_head_segment(*owner, run, digest_bytes(record.id())) != std::optional<std::uint64_t>(sequence)) {
                    corrupt(CorruptReason::SynthesisRow, "a synthesis head's index row does not name the segment");
                }
            }
            for (const ProgramEffectOutboxEntry& effect : content.archived_effects) {
                const auto seg = layout.effect_id_segment(*owner, run, digest_bytes(effect.effect().effect_id()));
                const bool ok  = (seg == std::optional<std::uint64_t>(sequence)) ||
                                 (reenc && reenc->initial_sequence && seg == reenc->initial_sequence);
                if (!ok) corrupt(CorruptReason::EffectRow, "an archived effect id's index row does not name the segment");
            }
            for (const ProgramChildSynthesisRecord& record : content.archived_child_synthesis_records) {
                const auto seg = layout.synthesis_head_segment(*owner, run, digest_bytes(record.id()));
                const bool ok  = (seg == std::optional<std::uint64_t>(sequence)) ||
                                 (reenc && reenc->initial_sequence && seg == reenc->initial_sequence);
                if (!ok) corrupt(CorruptReason::SynthesisRow, "an archived synthesis head's index row does not name the segment");
            }
        }
        if (!(for_backfill && !ref.has_value()) && pub.run_lineage) {
            const auto lineage = layout.find_lineage(*owner, pub.run_lineage->lineage_id());
            if (!lineage || layout.run_lineage(run) != lineage) corrupt(CorruptReason::RunLineageColumn, "the run's lineage ordinal is not its lineage head's lineage");
            if (pub.run_generation) {
                const auto locator = layout.generation(*owner, *lineage, pub.run_generation->generation());
                if (!locator || locator->run_ordinal != run || locator->run_segment_sequence != sequence) {
                    corrupt(CorruptReason::GenerationRow, "the generation index row does not name this segment");
                }
                const TransactionPeer peer{StreamKind::Lineage, *lineage, locator->lineage_segment_sequence};
                if (std::find(content.peers.begin(), content.peers.end(), peer) == content.peers.end()) {
                    corrupt(CorruptReason::GenerationPeer, "the generation index row names a lineage segment that is not a peer");
                }
            }
        }
    }
    if (content.capsule) {
        const bool skip_retired_capsule_index = allow_retired_without_ref && !ref.has_value();
        if (content.capsule->source_run_id() != run_record.run_id() ||
            (!skip_retired_capsule_index &&
             layout.capsule_segment(*owner, run, digest_bytes(content.capsule->source_lineage_head_id())) !=
                 std::optional<std::uint64_t>(sequence))) {
            corrupt(CorruptReason::CapsuleRow, "the capsule index row does not name this segment");
        }
    }
    for (const GraphMigrationCapsule& cap : content.archived_capsules) {
        const bool skip_retired_capsule_index = allow_retired_without_ref && !ref.has_value();
        if (cap.source_run_id() != run_record.run_id() ||
            (!skip_retired_capsule_index &&
             layout.capsule_segment(*owner, run, digest_bytes(cap.source_lineage_head_id())) !=
                 std::optional<std::uint64_t>(sequence))) {
            corrupt(CorruptReason::CapsuleRow, "an archived capsule index row does not name this segment");
        }
    }
    if (content.takeover && !(for_backfill && !ref.has_value())) {
        if (const auto lineage = layout.run_lineage(run)) {
            const auto              initial   = layout.generation(*owner, *lineage, 1);
            constexpr std::uint64_t lin_first = 1;
            const bool adopted_later =
                initial && initial->lineage_segment_sequence == lin_first && initial->run_ordinal == run &&
                initial->run_segment_sequence > sequence && ref && initial->run_segment_sequence <= ref->sequence &&
                std::none_of(content.peers.begin(), content.peers.end(),
                             [](const TransactionPeer& peer) { return peer.kind == StreamKind::Lineage; });
            if (adopted_later) {
                const auto adopted = read_v3_generation_initial(scoped_layout, env, *owner, *lineage, 1);
                if (!adopted || !adopted->publication || !adopted->publication->run_lineage ||
                    !adopted->publication->run_generation ||
                    !is_valid_program_run_lineage_initial(*adopted->publication->run_lineage,
                                                          *adopted->publication->run_generation)) {
                    corrupt(CorruptReason::TakeoverLineage, "no lineage head binds the takeover");
                }
            } else {
                bool bound = false;
                if (lineage_bindings != nullptr) {
                    auto cached = lineage_bindings->find(*lineage);
                    if (cached == lineage_bindings->end()) {
                        std::set<std::pair<std::string, std::string>> pairs;
                        replay_v3_lineage_stream_each(scoped_layout, env, *lineage, [&](const LineageSegmentContent& lc) {
                            pairs.emplace(lc.head->active_run_record_id(), lc.head->active_journal_head());
                        });
                        cached = lineage_bindings->emplace(*lineage, std::move(pairs)).first;
                    }
                    bound = cached->second.count(std::make_pair(run_record.id(), journal.id)) != 0;
                } else if (const auto lineage_ref = layout.lineage_ref(*lineage)) {
                    for (std::uint64_t at = lineage_ref->sequence; at >= lin_first && !bound; --at) {
                        const LineageSegmentContent held =
                            read_v3_lineage_segment_with_ref(scoped_layout, env, *lineage, at, lineage_ref);
                        bound = held.head->active_run_record_id() == run_record.id() &&
                                held.head->active_journal_head() == journal.id;
                    }
                }
                if (!bound) corrupt(CorruptReason::TakeoverLineage, "no lineage head binds the takeover");
            }
        }
    }
    return content;
}

LineageSegmentContent build_lineage_segment_content(V3ScopedLayout scoped_layout,
                                                    std::uint64_t                    lineage,
                                                    std::uint64_t                    sequence,
                                                    const StoredSegmentColumns&      columns,
                                                    PointRead&                       read,
                                                    const std::optional<LineageRef>& ref) {
    const V3LayoutSource& layout = scoped_layout.source();
    LineageSegmentContent content;
    content.sequence = sequence;
    std::vector<bool> parsed(read.header.entry_count, false);
    for (std::size_t i = 0; i < read.header.entry_count; ++i) {
        const FormatEntry& format = format_of(read.decoder.entry(read.target, i));
        if (format.format == kRunLineageFormat) {
            if (content.head) corrupt(CorruptReason::DuplicateEntry, "a lineage segment holds two lineage heads");
            content.head = decode_typed_run_lineage(read.decoder, read.target, i);
            parsed[i]    = true;
        } else if (format.format == kRunGenerationFormat) {
            if (content.generation) corrupt(CorruptReason::DuplicateEntry, "a lineage segment holds two generations");
            content.generation = decode_typed_run_generation(read.decoder, read.target, i);
            parsed[i]          = true;
        }
    }
    verify_unparsed(read, parsed);
    if (!content.head) corrupt(CorruptReason::MissingEntry, "a lineage segment holds no lineage head");

    const auto owner = layout.lineage_owner(lineage);
    if (!owner) corrupt(CorruptReason::NoTableRow, "the lineage has no row in the tables");
    const ProgramRunLineage& head = *content.head;
    if (layout.find_owner(head.owner_scope()) != owner) corrupt(CorruptReason::OwnerMismatch, "the lineage head's owner is not the lineage's owner");
    if (layout.find_lineage(*owner, head.lineage_id()) != std::optional<std::uint64_t>(lineage)) {
        corrupt(CorruptReason::SubjectMismatch, "the lineage head's lineage id is not the segment's subject");
    }
    const std::optional<std::uint64_t> column = columns.generation_ordinal;
    if (column.has_value() != content.generation.has_value() ||
        (content.generation && *column != content.generation->generation())) {
        corrupt(CorruptReason::GenerationColumn, "the generation ordinal column is not the generation's");
    }
    if (content.generation) {
        if (content.generation->lineage_id() != head.lineage_id()) corrupt(CorruptReason::GenerationRecord, "the generation names another lineage than the head");
        const auto locator = layout.generation(*owner, lineage, *column);
        if (!locator || locator->lineage_segment_sequence != sequence) {
            corrupt(CorruptReason::GenerationRow, "the generation index row does not name this segment");
        }
    }
    if (!ref || sequence > ref->sequence) corrupt(CorruptReason::BeyondRef, "the segment is above the lineage's ref");
    if (sequence == ref->sequence && head.id() != ref->head_id) corrupt(CorruptReason::RefHeadId, "the ref's head id is not the lineage head's");
    return content;
}

RelationSegmentContent build_relation_segment_content(V3ScopedLayout scoped_layout,
                                                      RelationSubject                   parent,
                                                      std::uint64_t                     sequence,
                                                      const StoredSegmentColumns&       columns,
                                                      PointRead&                        read,
                                                      const std::optional<RelationRef>& ref) {
    const V3LayoutSource& layout = scoped_layout.source();
    RelationSegmentContent content;
    content.sequence = sequence;
    content.peers    = read.peers;
    std::vector<bool>                 parsed(read.header.entry_count, false);
    std::vector<ProgramChildRelation> decoded_rows;
    for (std::size_t i = 0; i < read.header.entry_count; ++i) {
        const FormatEntry& format = format_of(read.decoder.entry(read.target, i));
        if (format.format == kChildRelationHeadFormat) {
            if (content.head) corrupt(CorruptReason::DuplicateEntry, "a relation segment holds two heads");
            content.head = decode_typed_child_relation_head(read.decoder, read.target, i);
            parsed[i]    = true;
        } else if (format.format == kChildRelationFormat) {
            decoded_rows.push_back(decode_typed_child_relation(read.decoder, read.target, i));
            parsed[i] = true;
        }
    }
    verify_unparsed(read, parsed);
    if (!content.head) corrupt(CorruptReason::MissingEntry, "a relation segment holds no head");

    const auto owner = layout.run_owner(parent.ordinal);
    if (!owner) corrupt(CorruptReason::NoTableRow, "the parent has no row in the tables");
    const ProgramChildRelationHead& head = *content.head;
    if (head.epoch() != sequence) corrupt(CorruptReason::RelationEpoch, "the head's epoch is not the segment's sequence");
    if (layout.find_owner(head.data().owner_scope) != owner) corrupt(CorruptReason::OwnerMismatch, "the head's owner is not the parent's owner");
    if (layout.find_run(*owner, head.data().parent_run_id) != std::optional<std::uint64_t>(parent.ordinal)) {
        corrupt(CorruptReason::SubjectMismatch, "the head's parent run id is not the segment's subject");
    }
    if (!ref || sequence > ref->sequence) corrupt(CorruptReason::BeyondRef, "the segment is above the relation's ref");
    if (sequence == ref->sequence && head.id() != ref->head_id) corrupt(CorruptReason::RefHeadId, "the ref's head id is not the relation head's");

    const std::optional<std::uint64_t> column = columns.child_run_ordinal;
    if (decoded_rows.size() == 1 && column.has_value()) {
        content.row = std::move(decoded_rows.front());
        const ProgramChildRelation& row = *content.row;
        if (row.parent_run_id() != head.data().parent_run_id || row.owner_scope() != head.data().owner_scope) {
            corrupt(CorruptReason::RowParent, "the row names another parent than the head");
        }
        if (layout.find_run(*owner, row.child_run_id()) != column) corrupt(CorruptReason::ChildColumn, "the child run ordinal column is not the row's child");
        if (!layout.has_child_row(*owner, parent, *column, sequence)) {
            corrupt(CorruptReason::ChildRow, "the child index holds no row for this segment");
        }
    } else if (decoded_rows.empty()) {
        if (column.has_value()) {
            corrupt(CorruptReason::ChildColumn, "the child run ordinal column and the row disagree");
        }
    } else {
        const auto reenc = verified_reencoded_relation_info(layout, parent, ref);
        if (!reenc || sequence != reenc->head_sequence) {
            if (decoded_rows.size() >= 2) {
                corrupt(CorruptReason::DuplicateEntry, "a relation segment holds two rows");
            }
            corrupt(CorruptReason::ChildColumn, "the child run ordinal column and the row disagree");
        }
        if (column.has_value()) {
            corrupt(CorruptReason::ChildColumn, "a multi-child re-encoded relation segment must have null child_run_ordinal");
        }
        std::set<std::string, std::less<>> seen_children;
        for (const ProgramChildRelation& row : decoded_rows) {
            if (row.is_open()) {
                corrupt(CorruptReason::ChildRow, "a re-encoded relation segment cannot hold an open child row");
            }
            if (row.parent_run_id() != head.data().parent_run_id || row.owner_scope() != head.data().owner_scope) {
                corrupt(CorruptReason::RowParent, "the row names another parent than the head");
            }
            if (!seen_children.insert(row.child_run_id()).second) {
                corrupt(CorruptReason::DuplicateEntry, "a re-encoded relation segment holds duplicate child rows");
            }
            const auto child_ord = layout.find_run(*owner, row.child_run_id());
            if (!child_ord || !layout.has_child_row(*owner, parent, *child_ord, sequence)) {
                corrupt(CorruptReason::ChildRow, "the child index holds no row for this segment");
            }
        }
        std::sort(decoded_rows.begin(), decoded_rows.end(),
                  [](const ProgramChildRelation& lhs, const ProgramChildRelation& rhs) {
                      return lhs.ordinal() < rhs.ordinal();
                  });
        content.rows = std::move(decoded_rows);
        if (content.rows.size() == 1) {
            content.row = content.rows.front();
        }
    }
    return content;
}

class CachingLayoutView final : public V3LayoutSource {
public:
    explicit CachingLayoutView(const V3LayoutSource& inner) noexcept : inner_(inner) {}

    [[nodiscard]] std::uint64_t serial() const noexcept override { return inner_.serial(); }
    [[nodiscard]] bool          has_external_writers() const noexcept override { return inner_.has_external_writers(); }
    [[nodiscard]] bool          has_data_version() const noexcept override { return inner_.has_data_version(); }

    [[nodiscard]] std::optional<std::uint64_t> data_version() const override {
        if (!data_version_known_) {
            data_version_       = inner_.data_version();
            data_version_known_ = true;
        }
        return data_version_;
    }

    [[nodiscard]] std::optional<std::uint64_t> local_invalidation_version() const override {
        if (!local_invalidation_version_known_) {
            local_invalidation_version_       = inner_.local_invalidation_version();
            local_invalidation_version_known_ = true;
        }
        return local_invalidation_version_;
    }

    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const override {
        const std::string key(owner_scope);
        if (const auto it = owners_.find(key); it != owners_.end()) return it->second;
        return owners_.emplace(key, inner_.find_owner(owner_scope)).first->second;
    }

    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner, std::string_view run_id) const override {
        const std::pair<std::uint64_t, std::string> key{owner, std::string(run_id)};
        if (const auto it = runs_.find(key); it != runs_.end()) return it->second;
        return runs_.emplace(key, inner_.find_run(owner, run_id)).first->second;
    }

    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t owner,
                                                            std::string_view lineage_id) const override {
        const std::pair<std::uint64_t, std::string> key{owner, std::string(lineage_id)};
        if (const auto it = lineages_.find(key); it != lineages_.end()) return it->second;
        return lineages_.emplace(key, inner_.find_lineage(owner, lineage_id)).first->second;
    }

    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const override {
        if (const auto it = run_owners_.find(run_ordinal); it != run_owners_.end()) return it->second;
        return run_owners_.emplace(run_ordinal, inner_.run_owner(run_ordinal)).first->second;
    }

    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const override {
        if (const auto it = lineage_owners_.find(lineage_ordinal); it != lineage_owners_.end()) return it->second;
        return lineage_owners_.emplace(lineage_ordinal, inner_.lineage_owner(lineage_ordinal)).first->second;
    }

    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const override {
        if (const auto it = run_lineages_.find(run_ordinal); it != run_lineages_.end()) return it->second;
        return run_lineages_.emplace(run_ordinal, inner_.run_lineage(run_ordinal)).first->second;
    }

    [[nodiscard]] bool has_owner(std::uint64_t owner_ordinal) const override { return inner_.has_owner(owner_ordinal); }
    [[nodiscard]] std::uint64_t next_ordinal(OrdinalSpace space) const override { return inner_.next_ordinal(space); }

    [[nodiscard]] std::optional<RunRef> run_ref(std::uint64_t run_ordinal) const override {
        if (const auto it = run_refs_.find(run_ordinal); it != run_refs_.end()) return it->second;
        return run_refs_.emplace(run_ordinal, inner_.run_ref(run_ordinal)).first->second;
    }

    [[nodiscard]] std::optional<RelationRef> relation_ref(RelationSubject subject) const override {
        if (const auto it = relation_refs_.find(subject.ordinal); it != relation_refs_.end()) return it->second;
        return relation_refs_.emplace(subject.ordinal, inner_.relation_ref(subject)).first->second;
    }

    [[nodiscard]] std::optional<LineageRef> lineage_ref(std::uint64_t lineage_ordinal) const override {
        if (const auto it = lineage_refs_.find(lineage_ordinal); it != lineage_refs_.end()) return it->second;
        return lineage_refs_.emplace(lineage_ordinal, inner_.lineage_ref(lineage_ordinal)).first->second;
    }

    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t owner, std::uint64_t run,
                                                                 std::string_view effect_id_digest) const override {
        return inner_.effect_id_segment(owner, run, effect_id_digest);
    }

    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(std::uint64_t owner, std::uint64_t source_run,
                                                               std::string_view lineage_head_digest) const override {
        return inner_.capsule_segment(owner, source_run, lineage_head_digest);
    }

    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(
        std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest) const override {
        return inner_.synthesis_head_segment(owner, run, head_id_digest);
    }

    [[nodiscard]] std::optional<GenerationLocator> generation(std::uint64_t owner, std::uint64_t lineage,
                                                              std::uint64_t generation_ordinal) const override {
        const std::tuple<std::uint64_t, std::uint64_t, std::uint64_t> key{owner, lineage, generation_ordinal};
        if (const auto it = generations_.find(key); it != generations_.end()) return it->second;
        return generations_.emplace(key, inner_.generation(owner, lineage, generation_ordinal)).first->second;
    }

    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t owner, RelationSubject parent,
                                                             std::uint64_t child_run) const override {
        return inner_.child_segment(owner, parent, child_run);
    }

    [[nodiscard]] bool has_child_row(std::uint64_t owner, RelationSubject parent, std::uint64_t child_run,
                                     std::uint64_t relation_segment_sequence) const override {
        return inner_.has_child_row(owner, parent, child_run, relation_segment_sequence);
    }

    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
        std::uint64_t owner, RelationSubject parent) const override {
        return inner_.children_of(owner, parent);
    }

    [[nodiscard]] std::optional<StoredSegmentColumns> segment_columns(const SegmentKey& key) const override {
        return inner_.segment_columns(key);
    }

    [[nodiscard]] std::optional<std::uint64_t> first_sequence(StreamKind kind, std::uint64_t subject) const override {
        const StreamId id{kind, subject};
        if (const auto it = first_sequences_.find(id); it != first_sequences_.end()) return it->second;
        return first_sequences_.emplace(id, inner_.first_sequence(kind, subject)).first->second;
    }

    [[nodiscard]] std::optional<std::uint64_t> head_sequence(StreamKind kind, std::uint64_t subject) const override {
        switch (kind) {
            case StreamKind::Run: {
                const auto ref = run_ref(subject);
                return ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt;
            }
            case StreamKind::Relation: {
                const auto ref = relation_ref(RelationSubject{subject});
                return ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt;
            }
            case StreamKind::Lineage: {
                const auto ref = lineage_ref(subject);
                return ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt;
            }
            case StreamKind::CoreThread:
                break;
        }
        return inner_.head_sequence(kind, subject);
    }

    [[nodiscard]] std::optional<StreamHead> head(StreamKind kind, std::uint64_t subject) const override {
        return inner_.head(kind, subject);
    }

    [[nodiscard]] std::unique_ptr<SegmentSource> open_write_source(std::span<const StreamId> streams) const override {
        return inner_.open_write_source(streams);
    }

    [[nodiscard]] std::unique_ptr<SegmentSource> open_point_read_source(const SegmentKey& target) const override {
        return inner_.open_point_read_source(target);
    }

    [[nodiscard]] std::unique_ptr<SegmentSource> open_replay_source(StreamId stream) const override {
        return inner_.open_replay_source(stream);
    }

    [[nodiscard]] std::optional<ReencodedStreamInfo> reencoded_stream_info(StreamId stream) const override {
        if (const auto it = reencoded_streams_.find(stream); it != reencoded_streams_.end()) return it->second;
        return reencoded_streams_.emplace(stream, inner_.reencoded_stream_info(stream)).first->second;
    }

    [[nodiscard]] std::optional<SharedBlobRow> find_shared_blob(std::uint64_t    owner_ordinal,
                                                                std::string_view digest) const override {
        return inner_.find_shared_blob(owner_ordinal, digest);
    }

    [[nodiscard]] bool has_segment_blob_edge(std::uint64_t owner_ordinal, StreamKind src_stream_kind,
                                             std::uint64_t src_subject_ordinal, std::uint64_t src_sequence,
                                             std::string_view blob_digest) const override {
        return inner_.has_segment_blob_edge(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence,
                                             blob_digest);
    }

private:
    const V3LayoutSource&                                                              inner_;
    mutable bool                                                                       data_version_known_ = false;
    mutable std::optional<std::uint64_t>                                               data_version_;
    mutable bool                                                                       local_invalidation_version_known_ = false;
    mutable std::optional<std::uint64_t>                                               local_invalidation_version_;
    mutable std::map<std::string, std::optional<std::uint64_t>>                        owners_;
    mutable std::map<std::pair<std::uint64_t, std::string>, std::optional<std::uint64_t>> runs_;
    mutable std::map<std::pair<std::uint64_t, std::string>, std::optional<std::uint64_t>> lineages_;
    mutable std::map<std::uint64_t, std::optional<std::uint64_t>>                      run_owners_;
    mutable std::map<std::uint64_t, std::optional<std::uint64_t>>                      lineage_owners_;
    mutable std::map<std::uint64_t, std::optional<std::uint64_t>>                      run_lineages_;
    mutable std::map<std::uint64_t, std::optional<RunRef>>                             run_refs_;
    mutable std::map<std::uint64_t, std::optional<RelationRef>>                        relation_refs_;
    mutable std::map<std::uint64_t, std::optional<LineageRef>>                         lineage_refs_;
    mutable std::map<StreamId, std::optional<std::uint64_t>>                           first_sequences_;
    mutable std::map<StreamId, std::optional<ReencodedStreamInfo>>                     reencoded_streams_;
    mutable std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>, std::optional<GenerationLocator>>
        generations_;
};

PointRead assemble_replayed_point_read(const V3CodecEnv&                             env,
                                       const V3LayoutSource&                         layout,
                                       StreamKind                                    kind,
                                       std::uint64_t                                 subject,
                                       CheckedReplayedSegment                        seg,
                                       std::span<const CheckedReplayedSegment* const> peer_segments,
                                       std::vector<std::string>*                     observed_blob_digests = nullptr);

class PeerReplayCache final {
public:
    PeerReplayCache(const V3CodecEnv& env, const V3LayoutSource& layout) noexcept : env_(env), layout_(layout) {}

    PointRead decode(StreamKind kind, std::uint64_t subject, CheckedReplayedSegment seg,
                     std::vector<std::string>* observed_blob_digests = nullptr) {
        if (seg.peers.empty()) {
            return assemble_replayed_point_read(env_, layout_, kind, subject, std::move(seg), {},
                                                observed_blob_digests);
        }
        for (std::size_t i = 0; i < seg.peers.size(); ++i) {
            const TransactionPeer& peer = seg.peers[i];
            if (peer.kind == kind && peer.subject == subject) {
                throw RecordV3Error(RecordV3ErrorCode::BadPeers,
                                    "the column names a segment of the segment's own stream");
            }
            for (std::size_t j = 0; j < i; ++j) {
                if (seg.peers[j].kind == peer.kind && seg.peers[j].subject == peer.subject &&
                    seg.peers[j].sequence != peer.sequence) {
                    return fallback_point_read(SegmentKey{kind, subject, seg.sequence}, observed_blob_digests);
                }
            }
        }
        std::vector<const CheckedReplayedSegment*> peer_segments;
        peer_segments.reserve(seg.peers.size());
        for (const TransactionPeer& peer : seg.peers) {
            PeerStream& ps = ensure_stream(StreamId{peer.kind, peer.subject});
            if (!ps.exists || peer.sequence == 0 || peer.sequence > ps.head || ps.replay_failed ||
                peer.sequence < ps.current_sequence) {
                return fallback_point_read(SegmentKey{kind, subject, seg.sequence}, observed_blob_digests);
            }
            while (ps.current_sequence < peer.sequence) {
                std::optional<CheckedReplayedSegment> next;
                try {
                    next = ps.replay->next_checked();
                } catch (const RecordV3Error&) {
                    ps.replay_failed = true;
                    return fallback_point_read(SegmentKey{kind, subject, seg.sequence}, observed_blob_digests);
                }
                if (!next) {
                    return fallback_point_read(SegmentKey{kind, subject, seg.sequence}, observed_blob_digests);
                }
                ps.current_sequence = next->sequence;
                ps.current          = std::move(next);
            }
            if (!ps.current.has_value() || ps.current_sequence != peer.sequence) {
                return fallback_point_read(SegmentKey{kind, subject, seg.sequence}, observed_blob_digests);
            }
            peer_segments.push_back(&*ps.current);
        }

        return assemble_replayed_point_read(env_, layout_, kind, subject, std::move(seg), peer_segments,
                                            observed_blob_digests);
    }

private:
    struct PeerStream {
        std::unique_ptr<SegmentSource>        source;
        std::unique_ptr<StreamReplay>         replay;
        std::optional<CheckedReplayedSegment> current;
        std::uint64_t                         current_sequence = 0;
        std::uint64_t                         head             = 0;
        bool                                  exists           = false;
        bool                                  replay_failed    = false;
    };

    PeerStream& ensure_stream(StreamId id) {
        if (const auto it = streams_.find(id); it != streams_.end()) return it->second;
        PeerStream ps;
        if (const auto ref = ref_head(layout_, id.kind, id.subject); ref && ref->sequence >= 1) {
            ps.source = layout_.open_replay_source(id);
            if (!ps.source) throw std::logic_error("layout.open_replay_source returned null");
            ps.head   = ref->sequence;
            ps.exists = true;
            ps.replay = std::make_unique<StreamReplay>(
                read_env_for_stream(env_, layout_, id.kind, id.subject), *ps.source, id.kind, id.subject, ps.head,
                ref->from_v2 ? layout_.first_sequence(id.kind, id.subject) : std::optional<std::uint64_t>(1));
        }
        return streams_.emplace(id, std::move(ps)).first->second;
    }

    PointRead fallback_point_read(const SegmentKey& key, std::vector<std::string>* observed_blob_digests = nullptr) {
        std::unique_ptr<SegmentSource> source = layout_.open_point_read_source(key);
        if (!source) throw std::logic_error("layout.open_point_read_source returned null");
        PointRead read = assemble_point_read(read_env_for_stream(env_, layout_, key.kind, key.subject), *source, key,
                                             nullptr);
        if (observed_blob_digests != nullptr) {
            read.decoder.set_observed_blob_digests(read.target, observed_blob_digests);
        }
        read.decoder.rebuild_segment_verify_peers(read.target);
        return read;
    }

    const V3CodecEnv&              env_;
    const V3LayoutSource&          layout_;
    std::map<StreamId, PeerStream> streams_;
};

PointRead assemble_replayed_point_read(const V3CodecEnv&                             env,
                                       const V3LayoutSource&                         layout,
                                       StreamKind                                    kind,
                                       std::uint64_t                                 subject,
                                       CheckedReplayedSegment                        seg,
                                       std::span<const CheckedReplayedSegment* const> peer_segments,
                                       std::vector<std::string>*                     observed_blob_digests) {
    const StreamReadEnv stream_read_env = read_env_for_stream(env, layout, kind, subject);
    PointRead           read{TransactionDecoder(stream_read_env.limits(), stream_read_env.schema()),
                   0,
                   seg.header,
                   {},
                   {},
                   nullptr,
                   {},
                   std::nullopt,
                   {},
                   false,
                   stream_read_env.shared_blob_resolver_ptr()};
    read.decoder.set_shared_blob_resolver(read.blob_resolver.get(), stream_read_env.bypass_blob_cache());
    const std::uint64_t target_cv = env.profiles.at(read.header.profile_id).container_version;
    if (peer_segments.empty()) {
        read.target = read.decoder.add_segment(std::move(seg.scope), std::move(seg.entries), {}, target_cv);
        if (observed_blob_digests != nullptr) {
            read.decoder.set_observed_blob_digests(read.target, observed_blob_digests);
        }
        read.decoder.rebuild_segment_verify_peers(read.target);
        return read;
    }
    read.peers = std::move(seg.peers);
    read.peer_segments.reserve(peer_segments.size());
    for (std::size_t i = 0; i < peer_segments.size(); ++i) {
        read.peer_segments.push_back(i + 1);
    }
    read.target = read.decoder.add_segment(std::move(seg.scope), std::move(seg.entries), read.peer_segments, target_cv);
    if (observed_blob_digests != nullptr) {
        read.decoder.set_observed_blob_digests(read.target, observed_blob_digests);
    }
    for (std::size_t i = 0; i < peer_segments.size(); ++i) {
        const std::uint64_t peer_cv = env.profiles.at(peer_segments[i]->header.profile_id).container_version;
        const std::size_t   added =
            read.decoder.add_segment(peer_segments[i]->scope, peer_segments[i]->entries, {}, peer_cv);
        if (added != read.peer_segments[i]) {
            throw RecordV3Error(RecordV3ErrorCode::BadScope,
                                "a peer was added at another decoder index than the one listed");
        }
    }
    read.decoder.rebuild_segment_verify_peers(read.target);
    return read;
}

class BackwardPeerCache final {
public:
    BackwardPeerCache(const V3CodecEnv& env, const V3LayoutSource& layout) noexcept : env_(env), layout_(layout) {}

    PointRead decode(StreamKind kind, std::uint64_t subject, CheckedReplayedSegment seg,
                     std::vector<std::string>* observed_blob_digests = nullptr) {
        if (seg.peers.empty()) {
            return assemble_replayed_point_read(env_, layout_, kind, subject, std::move(seg), {},
                                                observed_blob_digests);
        }
        for (const TransactionPeer& peer : seg.peers) {
            if (peer.kind == kind && peer.subject == subject) {
                throw RecordV3Error(RecordV3ErrorCode::BadPeers,
                                    "the column names a segment of the segment's own stream");
            }
        }
        std::vector<CheckedReplayedSegment>        owned_peers;
        std::vector<const CheckedReplayedSegment*> peer_ptrs;
        owned_peers.reserve(seg.peers.size());
        peer_ptrs.reserve(seg.peers.size());
        for (const TransactionPeer& peer : seg.peers) {
            if (peer.sequence == 0) {
                throw RecordV3Error(RecordV3ErrorCode::BadPeers, "a transaction peers column names sequence 0");
            }
            PeerFrameStream& ps = ensure_stream(StreamId{peer.kind, peer.subject});
            owned_peers.push_back(ps.reader->read(peer.sequence));
        }
        for (const CheckedReplayedSegment& p : owned_peers) {
            peer_ptrs.push_back(&p);
        }
        return assemble_replayed_point_read(env_, layout_, kind, subject, std::move(seg), peer_ptrs,
                                            observed_blob_digests);
    }

private:
    struct PeerFrameStream {
        std::unique_ptr<SegmentSource>     source;
        std::unique_ptr<StreamFrameReader> reader;
    };

    PeerFrameStream& ensure_stream(StreamId id) {
        if (const auto it = streams_.find(id); it != streams_.end()) return it->second;
        PeerFrameStream ps;
        ps.source = layout_.open_replay_source(id);
        if (!ps.source) throw std::logic_error("layout.open_replay_source returned null");
        ps.reader = std::make_unique<StreamFrameReader>(read_env_for_stream(env_, layout_, id.kind, id.subject),
                                                        *ps.source, id.kind, id.subject, true, std::nullopt);
        return streams_.emplace(id, std::move(ps)).first->second;
    }

    const V3CodecEnv&                   env_;
    const V3LayoutSource&               layout_;
    std::map<StreamId, PeerFrameStream> streams_;
};

class MissingTrackingSource final : public SegmentSource {
public:
    explicit MissingTrackingSource(SegmentSource& inner) noexcept : inner_(inner) {}

    std::vector<std::optional<StoredSegment>> fetch(std::span<const SegmentKey> keys) override {
        std::vector<std::optional<StoredSegment>> answers = inner_.fetch(keys);
        for (const auto& ans : answers) {
            if (!ans.has_value()) {
                saw_missing_ = true;
                break;
            }
        }
        return answers;
    }

    [[nodiscard]] std::uint64_t stream_first_sequence(StreamKind kind, std::uint64_t subject) const override {
        return inner_.stream_first_sequence(kind, subject);
    }

    [[nodiscard]] bool saw_missing() const noexcept { return saw_missing_; }
    void               reset_missing() noexcept { saw_missing_ = false; }

private:
    SegmentSource& inner_;
    bool           saw_missing_ = false;
};

[[noreturn]] void throw_frame_or_missing_segment(const MissingTrackingSource& source,
                                                 const StreamFrameReader*     reader,
                                                 const RecordV3Error&         err) {
    // A reader that walks back from the head knows whether the segment it was asked for is absent; a missing segment
    // that only the target's frame needs is the FrameBroken a point read of that target gives. A replay from the first
    // segment reads every segment it covers as a target, so a missing one there is a segment the layout does not hold.
    const bool absent = reader != nullptr
                            ? reader->last_target_absent()
                            : (source.saw_missing() && err.code() == RecordV3ErrorCode::FrameBroken);
    if (absent) {
        corrupt(CorruptReason::SegmentNotHeld, "the layout holds no such segment");
    }
    throw err;
}

StoredSegmentColumns require_segment_columns(const V3LayoutSource& layout, const SegmentKey& key) {
    const std::optional<StoredSegmentColumns> columns = layout.segment_columns(key);
    if (!columns) corrupt(CorruptReason::SegmentNotHeld, "the layout holds no such segment");
    return *columns;
}

template <typename Ref>
std::optional<RefHead> to_ref_head(const std::optional<Ref>& ref) {
    if (!ref) return std::nullopt;
    return RefHead{ref->sequence, ref->head_id, ref->from_v2};
}

}  // namespace

RunSegmentContent read_v3_run_segment(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                      std::uint64_t run, std::uint64_t sequence) {
    const V3LayoutSource& layout = scoped_layout.source();
    return read_v3_run_segment_with_ref(scoped_layout, env, run, sequence, std::nullopt);
}

RunSegmentContent read_v3_run_segment_with_ref(V3ScopedLayout scoped_layout, const V3CodecEnv& env, std::uint64_t run,
                                               std::uint64_t sequence, const std::optional<RunRef>& known_ref) {
    const V3LayoutSource& layout = scoped_layout.source();
    V3ReadKeepScope            keep_scope(env);
    const SegmentKey           key{StreamKind::Run, run, sequence};
    const StoredSegmentColumns columns   = require_segment_columns(layout, key);
    const std::optional<RunRef> owned_ref = known_ref.has_value() ? std::optional<RunRef>{} : layout.run_ref(run);
    const std::optional<RunRef>& ref     = known_ref.has_value() ? known_ref : owned_ref;
    Decoded decoded = decode_segment_at(keep_scope.env(), layout, key, columns, to_ref_head(ref));
    RunSegmentContent content = build_run_segment_content(
        scoped_layout, keep_scope.env(), run, sequence, decoded.read, std::nullopt, nullptr, ref, false, false,
        decoded.is_reencoded_head);
    keep_scope.commit();
    return content;
}

RunSegmentContent read_v3_run_segment_for_backfill(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                                   std::uint64_t run, std::uint64_t sequence) {
    const V3LayoutSource&       layout        = scoped_layout.source();
    V3ReadKeepScope             keep_scope(env);
    const SegmentKey            key{StreamKind::Run, run, sequence};
    const StoredSegmentColumns  columns       = require_segment_columns(layout, key);
    const std::optional<RunRef> ref           = layout.run_ref(run);
    const std::optional<RunRef> effective_ref = (ref && sequence <= ref->sequence) ? ref : std::optional<RunRef>{};
    Decoded                     decoded = decode_segment_at(keep_scope.env(), layout, key, columns, to_ref_head(effective_ref));
    RunSegmentContent           content = build_run_segment_content(
        scoped_layout, keep_scope.env(), run, sequence, decoded.read, std::nullopt, nullptr, effective_ref,
        !effective_ref.has_value(), true, decoded.is_reencoded_head);
    keep_scope.commit();
    return content;
}

LineageSegmentContent read_v3_lineage_segment(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                              std::uint64_t lineage, std::uint64_t sequence) {
    const V3LayoutSource& layout = scoped_layout.source();
    return read_v3_lineage_segment_with_ref(scoped_layout, env, lineage, sequence, std::nullopt);
}

LineageSegmentContent read_v3_lineage_segment_with_ref(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                                       std::uint64_t lineage, std::uint64_t sequence,
                                                       const std::optional<LineageRef>& known_ref) {
    const V3LayoutSource& layout = scoped_layout.source();
    V3ReadKeepScope                keep_scope(env);
    const SegmentKey               key{StreamKind::Lineage, lineage, sequence};
    const StoredSegmentColumns     columns   = require_segment_columns(layout, key);
    const std::optional<LineageRef> owned_ref =
        known_ref.has_value() ? std::optional<LineageRef>{} : layout.lineage_ref(lineage);
    const std::optional<LineageRef>& ref = known_ref.has_value() ? known_ref : owned_ref;
    Decoded decoded = decode_segment_at(keep_scope.env(), layout, key, columns, to_ref_head(ref));
    LineageSegmentContent content =
        build_lineage_segment_content(scoped_layout, lineage, sequence, decoded.columns, decoded.read, ref);
    keep_scope.commit();
    return content;
}

RelationSegmentContent read_v3_relation_segment(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                                RelationSubject parent, std::uint64_t sequence) {
    const V3LayoutSource& layout = scoped_layout.source();
    return read_v3_relation_segment_with_ref(scoped_layout, env, parent, sequence, std::nullopt);
}

RelationSegmentContent read_v3_relation_segment_with_ref(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                                         RelationSubject parent, std::uint64_t sequence,
                                                         const std::optional<RelationRef>& known_ref) {
    const V3LayoutSource& layout = scoped_layout.source();
    V3ReadKeepScope                 keep_scope(env);
    const SegmentKey                key{StreamKind::Relation, parent.ordinal, sequence};
    const StoredSegmentColumns      columns   = require_segment_columns(layout, key);
    const std::optional<RelationRef> owned_ref =
        known_ref.has_value() ? std::optional<RelationRef>{} : layout.relation_ref(parent);
    const std::optional<RelationRef>& ref = known_ref.has_value() ? known_ref : owned_ref;
    Decoded decoded = decode_segment_at(keep_scope.env(), layout, key, columns, to_ref_head(ref));
    RelationSegmentContent content =
        build_relation_segment_content(scoped_layout, parent, sequence, decoded.columns, decoded.read, ref);
    keep_scope.commit();
    return content;
}

std::optional<RunSegmentContent> read_v3_by_effect_id(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                                      std::uint64_t owner, std::uint64_t run,
                                                      std::string_view effect_id) {
    const V3LayoutSource& layout = scoped_layout.source();
    V3ReadKeepScope keep_scope(env);
    const auto      sequence = layout.effect_id_segment(owner, run, digest_bytes(effect_id));
    if (!sequence) return std::nullopt;
    RunSegmentContent content = read_v3_run_segment(scoped_layout, keep_scope.env(), run, *sequence);
    const auto by_id = [&](const ProgramEffectOutboxEntry& effect) {
        return effect.effect().effect_id() == effect_id;
    };
    const bool holds =
        (content.publication &&
         std::any_of(content.publication->effects.begin(), content.publication->effects.end(), by_id)) ||
        std::any_of(content.archived_effects.begin(), content.archived_effects.end(), by_id);
    if (!holds) corrupt(CorruptReason::IndexRowRecord, "the effect id's row names a segment that does not hold the effect");
    keep_scope.commit();
    return content;
}

std::optional<RunSegmentContent> read_v3_by_synthesis_head(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                                          std::uint64_t owner, std::uint64_t run,
                                                          std::string_view head_id) {
    const V3LayoutSource& layout = scoped_layout.source();
    V3ReadKeepScope keep_scope(env);
    const auto      sequence = layout.synthesis_head_segment(owner, run, digest_bytes(head_id));
    if (!sequence) return std::nullopt;
    RunSegmentContent content = read_v3_run_segment(scoped_layout, keep_scope.env(), run, *sequence);
    const auto by_id = [&](const ProgramChildSynthesisRecord& record) { return record.id() == head_id; };
    const bool holds =
        (content.publication && std::any_of(content.publication->child_synthesis_records.begin(),
                                            content.publication->child_synthesis_records.end(), by_id)) ||
        std::any_of(content.archived_child_synthesis_records.begin(), content.archived_child_synthesis_records.end(),
                    by_id);
    if (!holds) corrupt(CorruptReason::IndexRowRecord, "the synthesis head's row names a segment that does not hold the record");
    keep_scope.commit();
    return content;
}

std::optional<RunSegmentContent> read_v3_by_capsule(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                                    std::uint64_t owner, std::uint64_t run,
                                                    std::string_view source_lineage_head_id) {
    const V3LayoutSource& layout = scoped_layout.source();
    V3ReadKeepScope keep_scope(env);
    const auto      sequence = layout.capsule_segment(owner, run, digest_bytes(source_lineage_head_id));
    if (!sequence) return std::nullopt;
    RunSegmentContent content = read_v3_run_segment(scoped_layout, keep_scope.env(), run, *sequence);
    bool              matched =
        content.capsule.has_value() && content.capsule->source_lineage_head_id() == source_lineage_head_id;
    if (!matched) {
        for (const GraphMigrationCapsule& cap : content.archived_capsules) {
            if (cap.source_lineage_head_id() == source_lineage_head_id) {
                content.capsule = cap;
                matched         = true;
                break;
            }
        }
    }
    if (!matched) {
        corrupt(CorruptReason::IndexRowRecord, "the capsule's row names a segment that does not hold the capsule");
    }
    keep_scope.commit();
    return content;
}

std::optional<RunSegmentContent> read_v3_generation_initial(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                                            std::uint64_t owner, std::uint64_t lineage,
                                                            std::uint64_t generation) {
    const V3LayoutSource& layout = scoped_layout.source();
    V3ReadKeepScope keep_scope(env);
    const auto      locator = layout.generation(owner, lineage, generation);
    if (!locator) return std::nullopt;
    const std::optional<RunRef>      run_ref = layout.run_ref(locator->run_ordinal);
    std::optional<RunSegmentContent> content;
    if (run_ref.has_value()) {
        content.emplace(read_v3_run_segment_with_ref(
            scoped_layout, keep_scope.env(), locator->run_ordinal, locator->run_segment_sequence, run_ref));
    } else {
        const SegmentKey           key{StreamKind::Run, locator->run_ordinal, locator->run_segment_sequence};
        const StoredSegmentColumns columns = require_segment_columns(layout, key);
        if (generation == std::numeric_limits<std::uint64_t>::max() ||
            !layout.generation(owner, lineage, generation + 1).has_value()) {
            corrupt(CorruptReason::BeyondRef, "the segment is above the run's ref");
        }
        Decoded decoded = decode_segment_at(keep_scope.env(), layout, key, columns, std::nullopt);
        content.emplace(build_run_segment_content(
            scoped_layout, keep_scope.env(), locator->run_ordinal, locator->run_segment_sequence, decoded.read,
            std::nullopt, nullptr, std::nullopt, true));
    }
    const LineageSegmentContent held =
        read_v3_lineage_segment(scoped_layout, keep_scope.env(), lineage, locator->lineage_segment_sequence);
    if (!content->publication || !content->publication->run_generation || !held.generation ||
        content->publication->run_generation->generation() != generation ||
        content->publication->run_generation->id() != held.generation->id() ||
        content->publication->run_record.run_id() != held.generation->run_id()) {
        corrupt(CorruptReason::IndexRowRecord, "the generation's row names segments that do not hold the generation");
    }
    keep_scope.commit();
    return std::move(*content);
}

std::optional<RelationSegmentContent> read_v3_by_child(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                                       std::uint64_t owner, RelationSubject parent,
                                                       std::uint64_t child_run) {
    const V3LayoutSource& layout = scoped_layout.source();
    V3ReadKeepScope keep_scope(env);
    const auto      sequence = layout.child_segment(owner, parent, child_run);
    if (!sequence) return std::nullopt;
    RelationSegmentContent content = read_v3_relation_segment(scoped_layout, keep_scope.env(), parent, *sequence);
    bool                   matched =
        content.row.has_value() && layout.find_run(owner, content.row->child_run_id()) == std::optional<std::uint64_t>(child_run);
    if (!matched) {
        for (const ProgramChildRelation& r : content.rows) {
            if (layout.find_run(owner, r.child_run_id()) == std::optional<std::uint64_t>(child_run)) {
                content.row = r;
                matched     = true;
                break;
            }
        }
    }
    if (!matched) {
        corrupt(CorruptReason::IndexRowRecord, "the child's row names a segment that does not hold the child");
    }
    keep_scope.commit();
    return content;
}

void replay_v3_run_stream_each(V3ScopedLayout scoped_layout,
                               const V3CodecEnv&                             env,
                               std::uint64_t                                 run,
                               const std::function<void(RunSegmentContent)>& visit) {
    const V3LayoutSource& layout = scoped_layout.source();
    V3ReadKeepScope                                     keep_scope(env);
    CachingLayoutView                                   cached_layout(layout);
    // The caching view forwards no read scope of its own: the caller's scope over `layout` is the snapshot.
    const V3LayoutReadScope cached_scope(cached_layout);
    const std::uint64_t                                 head = cached_layout.head_sequence(StreamKind::Run, run).value_or(0);
    const std::optional<RunRef>                         ref  = cached_layout.run_ref(run);
    std::optional<std::uint64_t>                        latest_command;
    std::optional<ProgramJournalRecord>                 previous_journal;
    std::optional<std::optional<ProgramExecutionLease>> lease_at_ref_seq;
    if (head != 0) {
        if (const auto reenc = verified_reencoded_run_info(cached_layout, run, ref)) {
            std::vector<std::uint64_t> remaining;
            if (reenc->initial_sequence) {
                remaining.push_back(*reenc->initial_sequence);
            }
            remaining.push_back(reenc->head_sequence);
            for (const std::uint64_t target_seq : remaining) {
                RunSegmentContent content = read_v3_run_segment_with_ref(
                    cached_scope.layout(), keep_scope.env(), run, target_seq, ref);
                if (target_seq == reenc->head_sequence) {
                    content.is_reencoded_head = true;
                }
                const ProgramJournalRecord& journal = content.journal();
                if (target_seq == 1 && !journal.previous_id.empty()) {
                    corrupt(CorruptReason::JournalChain, "the first journal record names a predecessor");
                } else if (target_seq > 1 && journal.previous_id.empty()) {
                    corrupt(CorruptReason::JournalChain,
                            "non-initial re-encoded journal record lacks a predecessor");
                }
                if (previous_journal.has_value()) {
                    if (journal.sequence <= previous_journal->sequence) {
                        corrupt(CorruptReason::JournalSequence,
                                "re-encoded run segments are out of sequence order");
                    }
                    if (journal.sequence == previous_journal->sequence + 1 &&
                        journal.previous_id != previous_journal->id) {
                        corrupt(CorruptReason::JournalChain,
                                "a journal record does not name the one before it");
                    }
                    if (journal.continuation.fence < previous_journal->continuation.fence) {
                        corrupt(CorruptReason::FenceDecreased, "a fence went down along the stream");
                    }
                }
                previous_journal = journal;
                if (ref && ref->lease_segment_sequence && target_seq == *ref->lease_segment_sequence) {
                    lease_at_ref_seq.emplace(content.lease);
                }
                if ((content.publication && !content.publication->commands.empty()) ||
                    !content.archived_commands.empty()) {
                    latest_command = target_seq;
                }
                visit(std::move(content));
            }
        } else {
            std::unique_ptr<SegmentSource> raw_source = cached_layout.open_replay_source(StreamId{StreamKind::Run, run});
            if (!raw_source) throw std::logic_error("layout.open_replay_source returned null");
            MissingTrackingSource                                                  source(*raw_source);
            const auto run_first =
                (ref && !ref->from_v2) ? std::optional<std::uint64_t>(1)
                                       : (ref ? cached_layout.first_sequence(StreamKind::Run, run) : std::nullopt);
            StreamReplay replay(read_env_for_stream(keep_scope.env(), cached_layout, StreamKind::Run, run), source,
                                StreamKind::Run, run, head, run_first);
            PeerReplayCache                                                        peers(keep_scope.env(), cached_layout);
            std::map<std::uint64_t, std::set<std::pair<std::string, std::string>>> lineage_bindings;
            while (true) {
                source.reset_missing();
                std::optional<CheckedReplayedSegment> seg;
                try {
                    seg = replay.next_checked();
                } catch (const RecordV3Error& err) {
                    throw_frame_or_missing_segment(source, nullptr, err);
                }
                if (!seg) break;
                const std::uint64_t sequence = seg->sequence;
                PointRead           read     = peers.decode(StreamKind::Run, run, std::move(*seg));
                const std::optional<std::optional<ProgramExecutionLease>> known_lease =
                    (ref && sequence == ref->sequence && lease_at_ref_seq.has_value()) ? lease_at_ref_seq : std::nullopt;
                RunSegmentContent content = build_run_segment_content(
                    cached_scope.layout(), keep_scope.env(), run, sequence, read, known_lease, &lineage_bindings, ref);
                const ProgramJournalRecord& journal = content.journal();
                if (!previous_journal.has_value()) {
                    if (ref && ref->from_v2) {
                        if (journal.previous_id.empty()) {
                            corrupt(CorruptReason::JournalChain,
                                    "the first v3 journal record of a v2-seeded run must name its v2 predecessor");
                        }
                    } else if (!journal.previous_id.empty()) {
                        corrupt(CorruptReason::JournalChain, "the first journal record names a predecessor");
                    }
                } else {
                    if (journal.previous_id != previous_journal->id) {
                        corrupt(CorruptReason::JournalChain, "a journal record does not name the one before it");
                    }
                    if (journal.continuation.fence < previous_journal->continuation.fence) {
                        corrupt(CorruptReason::FenceDecreased, "a fence went down along the stream");
                    }
                }
                previous_journal = journal;
                if (ref && ref->lease_segment_sequence && sequence == *ref->lease_segment_sequence) {
                    lease_at_ref_seq.emplace(content.lease);
                }
                if ((content.publication && !content.publication->commands.empty()) ||
                    !content.archived_commands.empty()) {
                    latest_command = sequence;
                }
                visit(std::move(content));
            }
        }
    }
    if (ref && ref->latest_command_sequence != latest_command) {
        corrupt(CorruptReason::CommandColumn, "the ref's latest command column is not the last segment with commands");
    }
    keep_scope.commit();
}

std::vector<RunSegmentContent> replay_v3_run_stream(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                                    std::uint64_t run) {
    const V3LayoutSource& layout = scoped_layout.source();
    std::vector<RunSegmentContent> out;
    if (const auto ref = layout.run_ref(run); ref && ref->sequence >= 1) {
        const auto first = ref->from_v2 ? layout.first_sequence(StreamKind::Run, run) : std::optional<std::uint64_t>(1);
        if (first && ref->sequence >= *first) {
            out.reserve(static_cast<std::size_t>(ref->sequence - *first + 1));
        }
    }
    replay_v3_run_stream_each(scoped_layout, env, run, [&](RunSegmentContent content) { out.push_back(std::move(content)); });
    return out;
}

void replay_v3_lineage_stream_each(V3ScopedLayout scoped_layout,
                                   const V3CodecEnv&                                 env,
                                   std::uint64_t                                     lineage,
                                   const std::function<void(LineageSegmentContent)>& visit) {
    const V3LayoutSource& layout = scoped_layout.source();
    V3ReadKeepScope   keep_scope(env);
    CachingLayoutView cached_layout(layout);
    // The caching view forwards no read scope of its own: the caller's scope over `layout` is the snapshot.
    const V3LayoutReadScope cached_scope(cached_layout);
    const std::uint64_t head = cached_layout.head_sequence(StreamKind::Lineage, lineage).value_or(0);
    if (head == 0) return;
    std::unique_ptr<SegmentSource> raw_source = cached_layout.open_replay_source(StreamId{StreamKind::Lineage, lineage});
    if (!raw_source) throw std::logic_error("layout.open_replay_source returned null");
    MissingTrackingSource source(*raw_source);
    const auto            ref = cached_layout.lineage_ref(lineage);
    const auto            lin_first =
        (ref && !ref->from_v2) ? std::optional<std::uint64_t>(1)
                               : (ref ? cached_layout.first_sequence(StreamKind::Lineage, lineage) : std::nullopt);
    StreamReplay          replay(read_env_for_stream(keep_scope.env(), cached_layout, StreamKind::Lineage, lineage),
                                 source, StreamKind::Lineage, lineage, head, lin_first);
    PeerReplayCache       peers(keep_scope.env(), cached_layout);
    while (true) {
        source.reset_missing();
        std::optional<CheckedReplayedSegment> seg;
        try {
            seg = replay.next_checked();
        } catch (const RecordV3Error& err) {
            throw_frame_or_missing_segment(source, nullptr, err);
        }
        if (!seg) break;
        const SegmentKey                         key{StreamKind::Lineage, lineage, seg->sequence};
        const std::optional<StoredSegmentColumns> columns = cached_layout.segment_columns(key);
        if (!columns) corrupt(CorruptReason::SegmentNotHeld, "the layout holds no such segment");
        PointRead read = peers.decode(StreamKind::Lineage, lineage, std::move(*seg));
        visit(build_lineage_segment_content(cached_scope.layout(), lineage, key.sequence, *columns, read, ref));
    }
    keep_scope.commit();
}

std::vector<LineageSegmentContent> replay_v3_lineage_stream(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                                            std::uint64_t lineage) {
    const V3LayoutSource& layout = scoped_layout.source();
    std::vector<LineageSegmentContent> out;
    if (const auto ref = layout.lineage_ref(lineage); ref && ref->sequence >= 1) {
        const auto first =
            ref->from_v2 ? layout.first_sequence(StreamKind::Lineage, lineage) : std::optional<std::uint64_t>(1);
        if (first && ref->sequence >= *first) {
            out.reserve(static_cast<std::size_t>(ref->sequence - *first + 1));
        }
    }
    replay_v3_lineage_stream_each(
        scoped_layout, env, lineage, [&](LineageSegmentContent content) { out.push_back(std::move(content)); });
    return out;
}

void replay_v3_relation_stream_each(V3ScopedLayout scoped_layout,
                                    const V3CodecEnv&                                  env,
                                    RelationSubject                                    parent,
                                    const std::function<void(RelationSegmentContent)>& visit) {
    const V3LayoutSource& layout = scoped_layout.source();
    V3ReadKeepScope   keep_scope(env);
    CachingLayoutView cached_layout(layout);
    // The caching view forwards no read scope of its own: the caller's scope over `layout` is the snapshot.
    const V3LayoutReadScope cached_scope(cached_layout);
    const std::uint64_t head = cached_layout.head_sequence(StreamKind::Relation, parent.ordinal).value_or(0);
    if (head == 0) return;
    const auto            ref = cached_layout.relation_ref(parent);
    if (const auto reenc = verified_reencoded_relation_info(cached_layout, parent, ref)) {
        visit(read_v3_relation_segment_with_ref(
            cached_scope.layout(), keep_scope.env(), parent, reenc->head_sequence, ref));
        keep_scope.commit();
        return;
    }
    std::unique_ptr<SegmentSource> raw_source =
        cached_layout.open_replay_source(StreamId{StreamKind::Relation, parent.ordinal});
    if (!raw_source) throw std::logic_error("layout.open_replay_source returned null");
    MissingTrackingSource source(*raw_source);
    const auto            rel_first =
        (ref && !ref->from_v2) ? std::optional<std::uint64_t>(1)
                               : (ref ? cached_layout.first_sequence(StreamKind::Relation, parent.ordinal) : std::nullopt);
    StreamReplay          replay(
        read_env_for_stream(keep_scope.env(), cached_layout, StreamKind::Relation, parent.ordinal), source,
        StreamKind::Relation, parent.ordinal, head, rel_first);
    PeerReplayCache       peers(keep_scope.env(), cached_layout);
    while (true) {
        source.reset_missing();
        std::optional<CheckedReplayedSegment> seg;
        try {
            seg = replay.next_checked();
        } catch (const RecordV3Error& err) {
            throw_frame_or_missing_segment(source, nullptr, err);
        }
        if (!seg) break;
        const SegmentKey                          key{StreamKind::Relation, parent.ordinal, seg->sequence};
        const std::optional<StoredSegmentColumns> columns = cached_layout.segment_columns(key);
        if (!columns) corrupt(CorruptReason::SegmentNotHeld, "the layout holds no such segment");
        PointRead read = peers.decode(StreamKind::Relation, parent.ordinal, std::move(*seg));
        visit(build_relation_segment_content(cached_scope.layout(), parent, key.sequence, *columns, read, ref));
    }
    keep_scope.commit();
}

std::vector<RelationSegmentContent> replay_v3_relation_stream(V3ScopedLayout scoped_layout, const V3CodecEnv& env,
                                                              RelationSubject parent) {
    const V3LayoutSource& layout = scoped_layout.source();
    std::vector<RelationSegmentContent> out;
    if (const auto ref = layout.relation_ref(parent); ref && ref->sequence >= 1) {
        const auto first = ref->from_v2 ? layout.first_sequence(StreamKind::Relation, parent.ordinal)
                                        : std::optional<std::uint64_t>(1);
        if (first && ref->sequence >= *first) {
            out.reserve(static_cast<std::size_t>(ref->sequence - *first + 1));
        }
    }
    replay_v3_relation_stream_each(
        scoped_layout, env, parent, [&](RelationSegmentContent content) { out.push_back(std::move(content)); });
    return out;
}

void walk_v3_run_segments_backward(V3ScopedLayout scoped_layout,
                                   const V3CodecEnv&                             env,
                                   std::uint64_t                                 run,
                                   std::uint64_t                                 from_sequence,
                                   const std::optional<RunRef>&                  known_ref,
                                   const std::function<bool(RunSegmentContent)>& visit) {
    const V3LayoutSource& layout = scoped_layout.source();
    if (from_sequence == 0) return;
    V3ReadKeepScope                keep_scope(env);
    CachingLayoutView              cached_layout(layout);
    // The caching view forwards no read scope of its own: the caller's scope over `layout` is the snapshot.
    const V3LayoutReadScope cached_scope(cached_layout);
    const std::optional<RunRef>    owned_ref = known_ref.has_value() ? std::optional<RunRef>{} : cached_layout.run_ref(run);
    const std::optional<RunRef>&   ref       = known_ref.has_value() ? known_ref : owned_ref;
    if (const auto reenc = verified_reencoded_run_info(cached_layout, run, ref)) {
        if (from_sequence != reenc->head_sequence &&
            (!reenc->initial_sequence || from_sequence != *reenc->initial_sequence)) {
            corrupt(CorruptReason::SegmentNotHeld, "the layout holds no such segment");
        }
        std::vector<std::uint64_t> seqs_desc;
        if (reenc->head_sequence <= from_sequence) {
            seqs_desc.push_back(reenc->head_sequence);
        }
        if (reenc->initial_sequence && *reenc->initial_sequence <= from_sequence) {
            seqs_desc.push_back(*reenc->initial_sequence);
        }
        std::unique_ptr<SegmentSource> raw_source =
            cached_layout.open_replay_source(StreamId{StreamKind::Run, run});
        if (!raw_source) throw std::logic_error("layout.open_replay_source returned null");
        MissingTrackingSource source(*raw_source);
        const std::uint64_t   reenc_first = reenc->initial_sequence.value_or(reenc->head_sequence);
        StreamFrameReader     reenc_reader(
            read_env_for_stream(keep_scope.env(), cached_layout, StreamKind::Run, run), source, StreamKind::Run, run,
            false, reenc_first);
        BackwardPeerCache                   peers(keep_scope.env(), cached_layout);
        std::optional<ProgramJournalRecord> newer_journal;
        for (const std::uint64_t rseq : seqs_desc) {
            source.reset_missing();
            CheckedReplayedSegment rseg = [&] {
                try {
                    return reenc_reader.read(rseq);
                } catch (const RecordV3Error& rerr) {
                    throw_frame_or_missing_segment(source, &reenc_reader, rerr);
                }
            }();
            PointRead         rread    = peers.decode(StreamKind::Run, run, std::move(rseg));
            RunSegmentContent rcontent = build_run_segment_content(
                cached_scope.layout(), keep_scope.env(), run, rseq, rread, std::nullopt, nullptr, ref,
                false, false, rseq == reenc->head_sequence);
            if (rseq == reenc->head_sequence) {
                rcontent.is_reencoded_head = true;
            }
            const ProgramJournalRecord rjournal = rcontent.journal();
            if (rseq == 1 && !rjournal.previous_id.empty()) {
                corrupt(CorruptReason::JournalChain, "the first journal record names a predecessor");
            } else if (rseq > 1 && rjournal.previous_id.empty()) {
                corrupt(CorruptReason::JournalChain,
                        "non-initial re-encoded journal record lacks a predecessor");
            }
            if (newer_journal.has_value()) {
                if (newer_journal->sequence <= rjournal.sequence) {
                    corrupt(CorruptReason::JournalSequence,
                            "re-encoded run segments are out of sequence order");
                }
                if (newer_journal->sequence == rjournal.sequence + 1 &&
                    newer_journal->previous_id != rjournal.id) {
                    corrupt(CorruptReason::JournalChain,
                            "a journal record does not name the one before it");
                }
                if (newer_journal->continuation.fence < rjournal.continuation.fence) {
                    corrupt(CorruptReason::FenceDecreased, "a fence went down along the stream");
                }
            }
            newer_journal = rjournal;
            if (!visit(std::move(rcontent))) break;
        }
        keep_scope.commit();
        return;
    }
    const std::uint64_t            first_seq =
        (ref && !ref->from_v2) ? 1 : cached_layout.first_sequence(StreamKind::Run, run).value_or(1);
    if (first_seq == 0 || from_sequence < first_seq) {
        keep_scope.commit();
        return;
    }
    std::unique_ptr<SegmentSource> raw_source =
        cached_layout.open_replay_source(StreamId{StreamKind::Run, run});
    if (!raw_source) throw std::logic_error("layout.open_replay_source returned null");
    MissingTrackingSource source(*raw_source);
    StreamFrameReader     reader(read_env_for_stream(keep_scope.env(), cached_layout, StreamKind::Run, run), source,
                                 StreamKind::Run, run, false, first_seq);
    BackwardPeerCache     peers(keep_scope.env(), cached_layout);

    std::optional<ProgramJournalRecord> newer_journal;
    for (std::uint64_t seq = from_sequence; seq >= first_seq; --seq) {
        source.reset_missing();
        CheckedReplayedSegment seg = [&] {
            try {
                return reader.read(seq);
            } catch (const RecordV3Error& err) {
                throw_frame_or_missing_segment(source, &reader, err);
            }
        }();
        PointRead         read    = peers.decode(StreamKind::Run, run, std::move(seg));
        RunSegmentContent content = build_run_segment_content(
            cached_scope.layout(), keep_scope.env(), run, seq, read, std::nullopt, nullptr, ref);
        const ProgramJournalRecord journal = content.journal();
        if (seq == first_seq) {
            if (ref && ref->from_v2) {
                if (journal.previous_id.empty()) {
                    corrupt(CorruptReason::JournalChain,
                            "the first v3 journal record of a v2-seeded run must name its v2 predecessor");
                }
            } else if (!journal.previous_id.empty()) {
                corrupt(CorruptReason::JournalChain, "the first journal record names a predecessor");
            }
        }
        if (newer_journal.has_value()) {
            if (newer_journal->previous_id != journal.id) {
                corrupt(CorruptReason::JournalChain, "a journal record does not name the one before it");
            }
            if (newer_journal->continuation.fence < journal.continuation.fence) {
                corrupt(CorruptReason::FenceDecreased, "a fence went down along the stream");
            }
        }
        newer_journal = journal;
        if (!visit(std::move(content))) break;
    }
    keep_scope.commit();
}

void walk_v3_lineage_segments_backward(V3ScopedLayout scoped_layout,
                                       const V3CodecEnv&                                 env,
                                       std::uint64_t                                     lineage,
                                       std::uint64_t                                     from_sequence,
                                       const std::optional<LineageRef>&                  known_ref,
                                       const std::function<bool(LineageSegmentContent)>& visit) {
    const V3LayoutSource& layout = scoped_layout.source();
    if (from_sequence == 0) return;
    V3ReadKeepScope                   keep_scope(env);
    CachingLayoutView                 cached_layout(layout);
    // The caching view forwards no read scope of its own: the caller's scope over `layout` is the snapshot.
    const V3LayoutReadScope cached_scope(cached_layout);
    const std::optional<LineageRef>   owned_ref =
        known_ref.has_value() ? std::optional<LineageRef>{} : cached_layout.lineage_ref(lineage);
    const std::optional<LineageRef>&  ref        = known_ref.has_value() ? known_ref : owned_ref;
    const std::uint64_t               first_seq  =
        (ref && !ref->from_v2) ? 1 : cached_layout.first_sequence(StreamKind::Lineage, lineage).value_or(1);
    if (first_seq == 0 || from_sequence < first_seq) {
        keep_scope.commit();
        return;
    }
    std::unique_ptr<SegmentSource>    raw_source =
        cached_layout.open_replay_source(StreamId{StreamKind::Lineage, lineage});
    if (!raw_source) throw std::logic_error("layout.open_replay_source returned null");
    MissingTrackingSource source(*raw_source);
    StreamFrameReader     reader(read_env_for_stream(keep_scope.env(), cached_layout, StreamKind::Lineage, lineage),
                                 source, StreamKind::Lineage, lineage, false, first_seq);
    BackwardPeerCache     peers(keep_scope.env(), cached_layout);

    for (std::uint64_t seq = from_sequence; seq >= first_seq; --seq) {
        source.reset_missing();
        CheckedReplayedSegment seg = [&] {
            try {
                return reader.read(seq);
            } catch (const RecordV3Error& err) {
                throw_frame_or_missing_segment(source, &reader, err);
            }
        }();
        const SegmentKey                          key{StreamKind::Lineage, lineage, seq};
        const std::optional<StoredSegmentColumns> columns = cached_layout.segment_columns(key);
        if (!columns) corrupt(CorruptReason::SegmentNotHeld, "the layout holds no such segment");
        PointRead             read    = peers.decode(StreamKind::Lineage, lineage, std::move(seg));
        LineageSegmentContent content = build_lineage_segment_content(cached_scope.layout(), lineage, seq, *columns, read, ref);
        if (!visit(std::move(content))) break;
    }
    keep_scope.commit();
}

std::vector<RelationSegmentContent> read_v3_relation_segments(V3ScopedLayout scoped_layout,
                                                              const V3CodecEnv&                 env,
                                                              RelationSubject                   parent,
                                                              std::span<const std::uint64_t>    sequences,
                                                              const std::optional<RelationRef>& known_ref) {
    const V3LayoutSource& layout = scoped_layout.source();
    if (sequences.empty()) return {};
    V3ReadKeepScope                    keep_scope(env);
    CachingLayoutView                  cached_layout(layout);
    // The caching view forwards no read scope of its own: the caller's scope over `layout` is the snapshot.
    const V3LayoutReadScope cached_scope(cached_layout);
    const std::optional<RelationRef>   owned_ref =
        known_ref.has_value() ? std::optional<RelationRef>{} : cached_layout.relation_ref(parent);
    const std::optional<RelationRef>&  ref        = known_ref.has_value() ? known_ref : owned_ref;
    std::unique_ptr<SegmentSource>     raw_source =
        cached_layout.open_replay_source(StreamId{StreamKind::Relation, parent.ordinal});
    if (!raw_source) throw std::logic_error("layout.open_replay_source returned null");
    MissingTrackingSource source(*raw_source);
    const auto            rel_first =
        (ref && !ref->from_v2) ? std::optional<std::uint64_t>(1)
                               : (ref ? cached_layout.first_sequence(StreamKind::Relation, parent.ordinal) : std::nullopt);
    StreamFrameReader     reader(
        read_env_for_stream(keep_scope.env(), cached_layout, StreamKind::Relation, parent.ordinal), source,
        StreamKind::Relation, parent.ordinal, false, rel_first);
    BackwardPeerCache     peers(keep_scope.env(), cached_layout);

    std::vector<std::uint64_t> sorted_seqs(sequences.begin(), sequences.end());
    std::sort(sorted_seqs.rbegin(), sorted_seqs.rend());
    sorted_seqs.erase(std::unique(sorted_seqs.begin(), sorted_seqs.end()), sorted_seqs.end());

    std::map<std::uint64_t, RelationSegmentContent> decoded_by_seq;
    for (const std::uint64_t seq : sorted_seqs) {
        source.reset_missing();
        CheckedReplayedSegment seg = [&] {
            try {
                return reader.read(seq);
            } catch (const RecordV3Error& err) {
                if (source.saw_missing() || reader.last_target_absent()) {
                    if (const auto reenc = verified_reencoded_relation_info(cached_layout, parent, ref)) {
                        for (const std::uint64_t req_seq : sorted_seqs) {
                            if (req_seq != reenc->head_sequence) {
                                corrupt(CorruptReason::SegmentNotHeld, "the layout holds no such segment");
                            }
                        }
                        StreamFrameReader reenc_reader(
                            read_env_for_stream(keep_scope.env(), cached_layout, StreamKind::Relation, parent.ordinal),
                            source, StreamKind::Relation, parent.ordinal, false, reenc->head_sequence);
                        source.reset_missing();
                        try {
                            return reenc_reader.read(seq);
                        } catch (const RecordV3Error& rerr) {
                            throw_frame_or_missing_segment(source, &reenc_reader, rerr);
                        }
                    }
                }
                throw_frame_or_missing_segment(source, &reader, err);
            }
        }();
        const SegmentKey                          key{StreamKind::Relation, parent.ordinal, seq};
        const std::optional<StoredSegmentColumns> columns = cached_layout.segment_columns(key);
        if (!columns) corrupt(CorruptReason::SegmentNotHeld, "the layout holds no such segment");
        PointRead read = peers.decode(StreamKind::Relation, parent.ordinal, std::move(seg));
        decoded_by_seq.emplace(
            seq, build_relation_segment_content(cached_scope.layout(), parent, seq, *columns, read, ref));
    }

    std::vector<RelationSegmentContent> out;
    out.reserve(sequences.size());
    for (const std::uint64_t seq : sequences) {
        out.push_back(decoded_by_seq.at(seq));
    }
    keep_scope.commit();
    return out;
}

RunSegmentContent MemoryV3Codec::read_run_segment(const MemoryV3Layout& layout, std::uint64_t run,
                                                  std::uint64_t sequence) const {
    MemoryV3LayoutAdapter adapter(layout);
    return with_v3_read_scope(adapter, [&](V3ScopedLayout scoped_layout) {
        return read_v3_run_segment(scoped_layout, make_v3_codec_env(*this), run, sequence);
    });
}

LineageSegmentContent MemoryV3Codec::read_lineage_segment(const MemoryV3Layout& layout, std::uint64_t lineage,
                                                          std::uint64_t sequence) const {
    MemoryV3LayoutAdapter adapter(layout);
    return with_v3_read_scope(adapter, [&](V3ScopedLayout scoped_layout) {
        return read_v3_lineage_segment(scoped_layout, make_v3_codec_env(*this), lineage, sequence);
    });
}

RelationSegmentContent MemoryV3Codec::read_relation_segment(const MemoryV3Layout& layout, RelationSubject parent,
                                                            std::uint64_t sequence) const {
    MemoryV3LayoutAdapter adapter(layout);
    return with_v3_read_scope(adapter, [&](V3ScopedLayout scoped_layout) {
        return read_v3_relation_segment(scoped_layout, make_v3_codec_env(*this), parent, sequence);
    });
}

std::optional<RunSegmentContent> MemoryV3Codec::read_by_effect_id(const MemoryV3Layout& layout, std::uint64_t owner,
                                                                   std::uint64_t run, std::string_view effect_id) const {
    MemoryV3LayoutAdapter adapter(layout);
    return with_v3_read_scope(adapter, [&](V3ScopedLayout scoped_layout) {
        return read_v3_by_effect_id(scoped_layout, make_v3_codec_env(*this), owner, run, effect_id);
    });
}

std::optional<RunSegmentContent> MemoryV3Codec::read_by_synthesis_head(const MemoryV3Layout& layout, std::uint64_t owner,
                                                                       std::uint64_t run, std::string_view head_id) const {
    MemoryV3LayoutAdapter adapter(layout);
    return with_v3_read_scope(adapter, [&](V3ScopedLayout scoped_layout) {
        return read_v3_by_synthesis_head(scoped_layout, make_v3_codec_env(*this), owner, run, head_id);
    });
}

std::optional<RunSegmentContent> MemoryV3Codec::read_by_capsule(const MemoryV3Layout& layout, std::uint64_t owner,
                                                                std::uint64_t run,
                                                                std::string_view source_lineage_head_id) const {
    MemoryV3LayoutAdapter adapter(layout);
    return with_v3_read_scope(adapter, [&](V3ScopedLayout scoped_layout) {
        return read_v3_by_capsule(scoped_layout, make_v3_codec_env(*this), owner, run, source_lineage_head_id);
    });
}

std::optional<RunSegmentContent> MemoryV3Codec::read_generation_initial(const MemoryV3Layout& layout, std::uint64_t owner,
                                                                        std::uint64_t lineage,
                                                                        std::uint64_t generation) const {
    MemoryV3LayoutAdapter adapter(layout);
    return with_v3_read_scope(adapter, [&](V3ScopedLayout scoped_layout) {
        return read_v3_generation_initial(scoped_layout, make_v3_codec_env(*this), owner, lineage, generation);
    });
}

std::optional<RelationSegmentContent> MemoryV3Codec::read_by_child(const MemoryV3Layout& layout, std::uint64_t owner,
                                                                   RelationSubject parent, std::uint64_t child_run) const {
    MemoryV3LayoutAdapter adapter(layout);
    return with_v3_read_scope(adapter, [&](V3ScopedLayout scoped_layout) {
        return read_v3_by_child(scoped_layout, make_v3_codec_env(*this), owner, parent, child_run);
    });
}

std::vector<RunSegmentContent> MemoryV3Codec::replay_run_stream(const MemoryV3Layout& layout, std::uint64_t run) const {
    MemoryV3LayoutAdapter adapter(layout);
    return with_v3_read_scope(adapter, [&](V3ScopedLayout scoped_layout) {
        return replay_v3_run_stream(scoped_layout, make_v3_codec_env(*this), run);
    });
}

std::vector<LineageSegmentContent> MemoryV3Codec::replay_lineage_stream(const MemoryV3Layout& layout,
                                                                        std::uint64_t         lineage) const {
    MemoryV3LayoutAdapter adapter(layout);
    return with_v3_read_scope(adapter, [&](V3ScopedLayout scoped_layout) {
        return replay_v3_lineage_stream(scoped_layout, make_v3_codec_env(*this), lineage);
    });
}

std::vector<RelationSegmentContent> MemoryV3Codec::replay_relation_stream(const MemoryV3Layout& layout,
                                                                          RelationSubject       parent) const {
    MemoryV3LayoutAdapter adapter(layout);
    return with_v3_read_scope(adapter, [&](V3ScopedLayout scoped_layout) {
        return replay_v3_relation_stream(scoped_layout, make_v3_codec_env(*this), parent);
    });
}

ProgramTransitionGcResult collect_v3_memory_garbage(const MemoryV3Codec&              codec,
                                                    MemoryV3Layout&                   layout,
                                                    std::uint64_t                     owner,
                                                    const ProgramTransitionGcOptions& options,
                                                    const MemoryV3GcHooks&            hooks) {
    MemoryV3GcHooks effective_hooks = hooks;
    if (!effective_hooks.extract_run_cross_edges) {
        effective_hooks.extract_run_cross_edges = [&codec, &layout](std::uint64_t               hook_owner,
                                                                    std::vector<SegmentEdge>& out_edges) -> bool {
            V3CodecEnv env      = make_v3_codec_env(codec);
            env.keep_cold_reads = false;
            const auto resolve_target_seq = [&](std::uint64_t target_ord) -> std::optional<std::uint64_t> {
                if (const auto ref = layout.run_ref(target_ord)) {
                    return ref->sequence;
                }
                const StreamHandle sh = layout.stream(StreamKind::Run, target_ord);
                if (sh.empty()) return std::nullopt;
                const std::uint64_t first = sh.first_sequence();
                for (std::uint64_t s = sh.length();; --s) {
                    if (sh.at(s) != nullptr) return s;
                    if (s <= first) break;
                }
                return std::nullopt;
            };
            try {
                MemoryV3LayoutAdapter adapter(layout);
                with_v3_read_scope(adapter, [&](V3ScopedLayout scoped_layout) {
                    for (const SegmentKey& key : layout.owner_run_segments(hook_owner)) {
                        const RunSegmentContent content =
                            read_v3_run_segment_for_backfill(scoped_layout, env, key.subject, key.sequence);
                        const auto add_target_run = [&](const std::optional<std::string>& target_id) {
                            if (!target_id || target_id->empty()) return;
                            const auto target_ord = layout.find_run(hook_owner, *target_id);
                            if (!target_ord || *target_ord == key.subject) return;
                            const auto target_seq = resolve_target_seq(*target_ord);
                            if (!target_seq) return;
                            out_edges.push_back(SegmentEdge{hook_owner, key,
                                                            SegmentKey{StreamKind::Run, *target_ord, *target_seq},
                                                            EdgeKind::CrossTxRef});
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
                    }
                });
                return true;
            } catch (...) {
                return false;
            }
        };
    }
    return layout.collect_garbage(owner, options, effective_hooks);
}

void verify_v3_run_shared_blobs(const V3CodecEnv&       env,
                                const V3LayoutSource&   layout,
                                std::string_view        owner_scope,
                                std::string_view        run_id,
                                const ProgramRunRecord* head_run_record) {
    const std::optional<std::uint64_t> owner = layout.find_owner(owner_scope);
    if (!owner.has_value()) return;
    const std::optional<std::uint64_t> run = layout.find_run(*owner, run_id);
    if (!run.has_value()) return;

    V3CodecEnv verify_env                   = env;
    verify_env.kept_owner                   = nullptr;
    verify_env.shared_blob_cache            = nullptr;
    verify_env.verify_shared_blobs_uncached = true;

    with_v3_read_scope(layout, [&](V3ScopedLayout scoped_layout) {
        const V3LayoutSource& src = scoped_layout.source();
        std::set<StreamId>    visited_streams;
        std::vector<StreamId> pending_streams;
        const auto            enqueue_stream = [&](StreamId id) {
            if (visited_streams.insert(id).second) {
                pending_streams.push_back(id);
            }
        };
        if (src.run_ref(*run).has_value() || src.head_sequence(StreamKind::Run, *run).value_or(0) > 0) {
            enqueue_stream(StreamId{StreamKind::Run, *run});
        }
        const auto maybe_add_relation = [&](std::uint64_t subject) {
            const RelationSubject rel{subject};
            if (src.relation_ref(rel).has_value() ||
                src.head_sequence(StreamKind::Relation, subject).value_or(0) > 0) {
                enqueue_stream(StreamId{StreamKind::Relation, subject});
            }
        };
        maybe_add_relation(*run);
        if (head_run_record != nullptr) {
            if (!head_run_record->logical_run_id().empty() && head_run_record->logical_run_id() != run_id) {
                if (const auto logical_ord = src.find_run(*owner, head_run_record->logical_run_id())) {
                    maybe_add_relation(*logical_ord);
                }
            }
            if (const std::string& parent_id = head_run_record->invocation().parent_run_id; !parent_id.empty()) {
                if (const auto parent_ord = src.find_run(*owner, parent_id)) {
                    maybe_add_relation(*parent_ord);
                }
            }
        }
        if (const auto run_lin = src.run_lineage(*run)) {
            enqueue_stream(StreamId{StreamKind::Lineage, *run_lin});
        }

        const auto verify_segment = [&](StreamId id, CheckedReplayedSegment seg, auto& peers) {
            for (const record_v3::TransactionPeer& peer : seg.peers) {
                enqueue_stream(StreamId{peer.kind, peer.subject});
            }
            const std::uint64_t      seq = seg.sequence;
            std::vector<std::string> observed;
            PointRead                pr = peers.decode(id.kind, id.subject, std::move(seg), &observed);
            (void)pr;
            std::sort(observed.begin(), observed.end());
            observed.erase(std::unique(observed.begin(), observed.end()), observed.end());
            for (const std::string& digest : observed) {
                if (!src.has_segment_blob_edge(*owner, id.kind, id.subject, seq, digest)) {
                    corrupt(CorruptReason::NoTableRow,
                            "live v3 segment references a shared blob without a segment_blob_edge row");
                }
            }
        };

        for (std::size_t idx = 0; idx < pending_streams.size(); ++idx) {
            const StreamId      id   = pending_streams[idx];
            const std::uint64_t head = src.head_sequence(id.kind, id.subject).value_or(0);
            if (head == 0) continue;
            std::unique_ptr<SegmentSource> raw_source = src.open_replay_source(id);
            if (!raw_source) throw std::logic_error("layout.open_replay_source returned null");
            MissingTrackingSource source(*raw_source);
            const StreamReadEnv   stream_env = read_env_for_stream(verify_env, src, id.kind, id.subject);

            std::optional<ReencodedStreamInfo> reenc;
            if (id.kind == StreamKind::Run) {
                reenc = verified_reencoded_run_info(src, id.subject, src.run_ref(id.subject));
            } else if (id.kind == StreamKind::Relation) {
                reenc = verified_reencoded_relation_info(src, RelationSubject{id.subject},
                                                         src.relation_ref(RelationSubject{id.subject}));
            }
            if (reenc.has_value()) {
                const std::uint64_t reenc_first = reenc->initial_sequence.value_or(reenc->head_sequence);
                StreamFrameReader   reader(stream_env, source, id.kind, id.subject, false, reenc_first);
                BackwardPeerCache   peers(verify_env, src);
                std::vector<std::uint64_t> seqs;
                if (reenc->initial_sequence.has_value()) seqs.push_back(*reenc->initial_sequence);
                seqs.push_back(reenc->head_sequence);
                for (const std::uint64_t rseq : seqs) {
                    source.reset_missing();
                    CheckedReplayedSegment rseg = [&] {
                        try {
                            return reader.read(rseq);
                        } catch (const RecordV3Error& rerr) {
                            throw_frame_or_missing_segment(source, &reader, rerr);
                        }
                    }();
                    verify_segment(id, std::move(rseg), peers);
                }
                continue;
            }

            std::optional<std::uint64_t> first_seq;
            if (const auto ref = ref_head(src, id.kind, id.subject)) {
                first_seq = ref->from_v2 ? src.first_sequence(id.kind, id.subject) : std::optional<std::uint64_t>(1);
            }
            StreamReplay    replay(stream_env, source, id.kind, id.subject, head, first_seq);
            PeerReplayCache peers(verify_env, src);
            while (true) {
                source.reset_missing();
                std::optional<CheckedReplayedSegment> seg;
                try {
                    seg = replay.next_checked();
                } catch (const RecordV3Error& err) {
                    throw_frame_or_missing_segment(source, nullptr, err);
                }
                if (!seg) break;
                verify_segment(id, std::move(*seg), peers);
            }
        }
    });
}

void verify_v3_run_shared_blobs(const MemoryV3Codec&    codec,
                                const MemoryV3Layout&   layout,
                                std::string_view        owner_scope,
                                std::string_view        run_id,
                                const ProgramRunRecord* head_run_record) {
    MemoryV3LayoutAdapter adapter(layout);
    verify_v3_run_shared_blobs(make_v3_codec_env(codec), adapter, owner_scope, run_id, head_run_record);
}

}  // namespace neograph::program::detail::memory_v3
