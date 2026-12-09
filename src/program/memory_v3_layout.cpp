#include "memory_v3_layout.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace neograph::program::detail::memory_v3 {

namespace {

// The ordering of every map and set of the layout. It is declared noexcept because every key it compares is a pair of
// integers or a byte string, whose comparison cannot throw; commit() merges map nodes under this ordering and relies on
// that.
using KeyLess = V3KeyLess;
using OwnerIdKey = V3OwnerIdKey;
using RunDigestKey = V3RunDigestKey;
using GenerationKey = V3GenerationKey;
using ChildKey = V3ChildKey;
using RunRow = V3RunRow;
using LineageRow = V3LineageRow;

static_assert(std::is_nothrow_move_assignable_v<RunRef> && std::is_nothrow_move_assignable_v<RelationRef> &&
                  std::is_nothrow_move_assignable_v<LineageRef> && std::is_nothrow_move_assignable_v<StreamHandle>,
              "committing a ref or a stream handle moves it over the stored one");
static_assert(std::is_nothrow_move_assignable_v<std::optional<std::uint64_t>>);

void check_stream_kind(StreamKind kind) {
    switch (kind) {
        case StreamKind::Run:
        case StreamKind::Relation:
        case StreamKind::Lineage:
            return;
        case StreamKind::CoreThread:
            break;
    }
    throw std::invalid_argument("the v3 in-memory layout does not hold the Core thread streams");
}

std::string hex(std::string_view bytes) {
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

// The stream kind's name as the record schema data declares it, for messages.
std::string kind_name(StreamKind kind) {
    const record_v3::StreamKindEntry* entry = record_v3::find_stream_kind(kind);
    return entry != nullptr ? std::string(entry->name) : std::string("stream");
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// Streams.
// ---------------------------------------------------------------------------------------------------------------------

struct SegmentChunk {
    std::shared_ptr<const SegmentChunk>               previous;
    std::uint64_t                                      first_sequence = 0;  // the sequence of segments[0]
    std::vector<std::shared_ptr<const SegmentRecord>> segments;

    SegmentChunk() = default;
    SegmentChunk(const SegmentChunk&) = delete;
    SegmentChunk& operator=(const SegmentChunk&) = delete;
    // A long chain is released in a loop, not by one destructor call per chunk.
    ~SegmentChunk() {
        std::shared_ptr<const SegmentChunk> next = std::move(previous);
        while (next && next.use_count() == 1) {
            std::shared_ptr<const SegmentChunk> following = std::move(const_cast<SegmentChunk&>(*next).previous);
            next = std::move(following);
        }
    }
};

std::uint64_t StreamHandle::first_sequence() const noexcept {
    return first_sequence_;
}

std::uint64_t StreamHandle::length() const noexcept {
    return tail_ ? tail_->first_sequence + tail_->segments.size() - 1 : 0;
}

std::shared_ptr<const SegmentRecord> StreamHandle::at(std::uint64_t sequence) const {
    if (sequence == 0 || !tail_ || sequence < first_sequence_ || sequence > length()) {
        return nullptr;
    }
    if (sequence == first_sequence_) {
        return first_;
    }
    const SegmentChunk* chunk = tail_.get();
    while (chunk != nullptr && sequence < chunk->first_sequence) {
        chunk = chunk->previous.get();
    }
    if (chunk == nullptr) {
        return nullptr;
    }
    const std::uint64_t index = sequence - chunk->first_sequence;
    return index < chunk->segments.size() ? chunk->segments[static_cast<std::size_t>(index)] : nullptr;
}

StreamHandle StreamHandle::appended(std::shared_ptr<const SegmentRecord> record, std::size_t chunk_segments,
                                      std::uint64_t initial_sequence) const {
    if (!record || chunk_segments == 0 || (!tail_ && initial_sequence == 0)) {
        throw std::invalid_argument("a stream takes a record, in chunks of at least one segment, at a positive sequence");
    }
    auto chunk = std::make_shared<SegmentChunk>();
    if (tail_ && tail_->segments.size() < chunk_segments) {
        chunk->previous = tail_->previous;
        chunk->first_sequence = tail_->first_sequence;
        chunk->segments = tail_->segments;
    } else {
        chunk->previous = tail_;
        chunk->first_sequence = tail_ ? length() + 1 : initial_sequence;
    }
    chunk->segments.push_back(record);
    StreamHandle next;
    next.first_ = first_ ? first_ : std::move(record);
    next.first_sequence_ = tail_ ? first_sequence_ : initial_sequence;
    next.tail_ = std::move(chunk);
    return next;
}

StreamHandle StreamHandle::from_surviving(
    const std::vector<std::pair<std::uint64_t, std::shared_ptr<const SegmentRecord>>>& sorted_pairs,
    std::size_t                                                                        chunk_segments) {
    if (chunk_segments == 0) {
        throw std::invalid_argument("a stream chunk holds at least one segment");
    }
    if (sorted_pairs.empty()) {
        return StreamHandle{};
    }
    std::shared_ptr<SegmentChunk> cur;
    std::uint64_t                 prev_seq = 0;
    for (const auto& [seq, record] : sorted_pairs) {
        if (!record || seq == 0 || (cur != nullptr && seq <= prev_seq)) {
            throw std::invalid_argument("surviving segments must be non-null with strictly increasing positive sequences");
        }
        if (!cur || seq != prev_seq + 1 || cur->segments.size() >= chunk_segments) {
            auto next = std::make_shared<SegmentChunk>();
            next->previous       = std::move(cur);
            next->first_sequence = seq;
            cur                  = std::move(next);
        }
        cur->segments.push_back(record);
        prev_seq = seq;
    }
    StreamHandle handle;
    handle.first_          = sorted_pairs.front().second;
    handle.first_sequence_ = sorted_pairs.front().first;
    handle.tail_           = std::move(cur);
    return handle;
}

// ---------------------------------------------------------------------------------------------------------------------
// The layout's state.
// ---------------------------------------------------------------------------------------------------------------------

namespace {
std::uint64_t next_layout_serial() noexcept {
    static std::atomic<std::uint64_t> counter{0};
    return counter.fetch_add(1, std::memory_order_relaxed) + 1;
}
}  // namespace

struct MemoryV3Layout::State {
    explicit State(LayoutOptions o) : serial(next_layout_serial()), options(o) {}

    std::uint64_t serial;

    LayoutOptions options;
    FaultHook     hook;
    // Ordinals are store-wide; each counter holds the ordinal the next new row takes. Only a commit advances one.
    std::uint64_t next_owner = 1;
    std::uint64_t next_run = 1;
    std::uint64_t next_lineage = 1;
    // Changes with every commit, so that a stage commits only against the layout it was checked against.
    std::uint64_t version = 0;
    // Incremented only on non-monotonic mutations (GC retirements/sweeps, drop_caches, test storage edits).
    std::atomic<std::uint64_t> invalidation_version{1};

    std::map<std::string, std::uint64_t, KeyLess>      owners;
    std::map<OwnerIdKey, std::uint64_t, KeyLess>       run_keys;
    std::map<OwnerIdKey, std::uint64_t, KeyLess>       lineage_keys;
    std::map<std::uint64_t, RunRow, KeyLess>           runs;
    std::map<std::uint64_t, LineageRow, KeyLess>       lineages;
    std::map<std::uint64_t, RunRef, KeyLess>           run_refs;
    std::map<std::uint64_t, RelationRef, KeyLess>      relation_refs;
    std::map<std::uint64_t, LineageRef, KeyLess>       lineage_refs;
    std::map<StreamId, StreamHandle, KeyLess>          streams;
    std::map<RunDigestKey, std::uint64_t, KeyLess>     effects;
    std::map<RunDigestKey, std::uint64_t, KeyLess>     capsules;
    std::map<RunDigestKey, std::uint64_t, KeyLess>     synthesis;
    std::map<GenerationKey, GenerationLocator, KeyLess> generations;
    std::set<ChildKey, KeyLess>                        children;
    std::set<SegmentEdge, KeyLess>                     edges;
    std::map<SharedBlobKey, SharedBlobRow, KeyLess>    shared_blobs;
    std::set<SegmentBlobEdge, KeyLess>                 segment_blob_edges;
    std::map<std::uint64_t, GcState, KeyLess>          gc_states;

    void fault(FaultStep step) const {
        if (hook) {
            hook(step);
        }
    }
};

MemoryV3Layout::MemoryV3Layout(LayoutOptions options) {
    if (options.chunk_segments == 0) {
        throw std::invalid_argument("a stream chunk holds at least one segment");
    }
    state_ = std::make_unique<State>(options);
}
MemoryV3Layout::~MemoryV3Layout() = default;

void MemoryV3Layout::set_fault_hook(FaultHook hook) { state_->hook = std::move(hook); }

std::uint64_t MemoryV3Layout::serial() const noexcept { return state_->serial; }
LayoutOptions MemoryV3Layout::options() const noexcept { return state_->options; }
std::uint64_t MemoryV3Layout::data_version() const noexcept {
    return state_->invalidation_version.load(std::memory_order_acquire);
}
void MemoryV3Layout::bump_data_version() noexcept {
    state_->invalidation_version.fetch_add(1, std::memory_order_acq_rel);
}
bool MemoryV3Layout::has_fault_hook() const noexcept {
    return static_cast<bool>(state_->hook);
}

std::optional<std::uint64_t> MemoryV3Layout::find_owner(std::string_view owner_scope) const {
    const auto found = state_->owners.find(std::string(owner_scope));
    return found == state_->owners.end() ? std::nullopt : std::optional<std::uint64_t>(found->second);
}
std::optional<std::uint64_t> MemoryV3Layout::find_run(std::uint64_t owner, std::string_view run_id) const {
    const auto found = state_->run_keys.find(OwnerIdKey{owner, std::string(run_id)});
    return found == state_->run_keys.end() ? std::nullopt : std::optional<std::uint64_t>(found->second);
}
std::optional<std::uint64_t> MemoryV3Layout::find_lineage(std::uint64_t owner, std::string_view lineage_id) const {
    const auto found = state_->lineage_keys.find(OwnerIdKey{owner, std::string(lineage_id)});
    return found == state_->lineage_keys.end() ? std::nullopt : std::optional<std::uint64_t>(found->second);
}
std::optional<std::uint64_t> MemoryV3Layout::run_owner(std::uint64_t run_ordinal) const {
    const auto found = state_->runs.find(run_ordinal);
    return found == state_->runs.end() ? std::nullopt : std::optional<std::uint64_t>(found->second.owner);
}
std::optional<std::uint64_t> MemoryV3Layout::lineage_owner(std::uint64_t lineage_ordinal) const {
    const auto found = state_->lineages.find(lineage_ordinal);
    return found == state_->lineages.end() ? std::nullopt : std::optional<std::uint64_t>(found->second.owner);
}
std::optional<std::uint64_t> MemoryV3Layout::run_lineage(std::uint64_t run_ordinal) const {
    const auto found = state_->runs.find(run_ordinal);
    return found == state_->runs.end() ? std::nullopt : found->second.lineage;
}
bool MemoryV3Layout::has_owner(std::uint64_t owner_ordinal) const {
    return owner_ordinal != 0 && owner_ordinal < state_->next_owner;
}
std::uint64_t MemoryV3Layout::next_ordinal(OrdinalSpace space) const {
    switch (space) {
        case OrdinalSpace::Owner: return state_->next_owner;
        case OrdinalSpace::Run: return state_->next_run;
        case OrdinalSpace::Lineage: return state_->next_lineage;
    }
    throw std::invalid_argument("unknown ordinal space");
}

std::optional<RunRef> MemoryV3Layout::run_ref(std::uint64_t run_ordinal) const {
    const auto found = state_->run_refs.find(run_ordinal);
    return found == state_->run_refs.end() ? std::nullopt : std::optional<RunRef>(found->second);
}
std::optional<RelationRef> MemoryV3Layout::relation_ref(RelationSubject subject) const {
    const auto found = state_->relation_refs.find(subject.ordinal);
    return found == state_->relation_refs.end() ? std::nullopt : std::optional<RelationRef>(found->second);
}
std::optional<LineageRef> MemoryV3Layout::lineage_ref(std::uint64_t lineage_ordinal) const {
    const auto found = state_->lineage_refs.find(lineage_ordinal);
    return found == state_->lineage_refs.end() ? std::nullopt : std::optional<LineageRef>(found->second);
}

std::optional<std::uint64_t> MemoryV3Layout::effect_id_segment(std::uint64_t owner, std::uint64_t run,
                                                               std::string_view digest) const {
    const auto found = state_->effects.find(RunDigestKey{owner, run, std::string(digest)});
    return found == state_->effects.end() ? std::nullopt : std::optional<std::uint64_t>(found->second);
}
std::optional<std::uint64_t> MemoryV3Layout::capsule_segment(std::uint64_t owner, std::uint64_t source_run,
                                                             std::string_view digest) const {
    const auto found = state_->capsules.find(RunDigestKey{owner, source_run, std::string(digest)});
    return found == state_->capsules.end() ? std::nullopt : std::optional<std::uint64_t>(found->second);
}
std::optional<std::uint64_t> MemoryV3Layout::synthesis_head_segment(std::uint64_t owner, std::uint64_t run,
                                                                    std::string_view digest) const {
    const auto found = state_->synthesis.find(RunDigestKey{owner, run, std::string(digest)});
    return found == state_->synthesis.end() ? std::nullopt : std::optional<std::uint64_t>(found->second);
}
std::optional<GenerationLocator> MemoryV3Layout::generation(std::uint64_t owner, std::uint64_t lineage,
                                                            std::uint64_t generation_ordinal) const {
    const auto found = state_->generations.find(GenerationKey{owner, lineage, generation_ordinal});
    return found == state_->generations.end() ? std::nullopt : std::optional<GenerationLocator>(found->second);
}
std::optional<std::uint64_t> MemoryV3Layout::child_segment(std::uint64_t owner, RelationSubject parent,
                                                           std::uint64_t child_run) const {
    // The rows of one child are ascending by relation segment sequence: the last one is the latest.
    auto after = state_->children.upper_bound(
        ChildKey{owner, parent.ordinal, child_run, std::numeric_limits<std::uint64_t>::max()});
    if (after == state_->children.begin()) {
        return std::nullopt;
    }
    --after;
    if (after->owner != owner || after->parent != parent.ordinal || after->child != child_run) {
        return std::nullopt;
    }
    return after->sequence;
}
bool MemoryV3Layout::has_child_row(std::uint64_t owner, RelationSubject parent, std::uint64_t child_run,
                                   std::uint64_t relation_segment_sequence) const {
    return state_->children.count(ChildKey{owner, parent.ordinal, child_run, relation_segment_sequence}) != 0;
}
std::vector<std::pair<std::uint64_t, std::uint64_t>> MemoryV3Layout::children_of(std::uint64_t owner,
                                                                                RelationSubject parent) const {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
    for (auto row = state_->children.lower_bound(ChildKey{owner, parent.ordinal, 0, 0});
         row != state_->children.end() && row->owner == owner && row->parent == parent.ordinal; ++row) {
        if (!out.empty() && out.back().first == row->child) {
            out.back().second = row->sequence;
        } else {
            out.emplace_back(row->child, row->sequence);
        }
    }
    return out;
}

StreamHandle MemoryV3Layout::stream(StreamKind kind, std::uint64_t subject) const {
    check_stream_kind(kind);
    const auto found = state_->streams.find(StreamId{kind, subject});
    return found == state_->streams.end() ? StreamHandle{} : found->second;
}

std::optional<std::uint64_t> MemoryV3Layout::first_sequence(StreamKind kind, std::uint64_t subject) const {
    const StreamHandle handle = stream(kind, subject);
    return handle.empty() ? std::nullopt : std::optional<std::uint64_t>(handle.first_sequence());
}

std::optional<std::uint64_t> MemoryV3Layout::head_sequence(StreamKind kind, std::uint64_t subject) const {
    switch (kind) {
        case StreamKind::Run: {
            const auto found = state_->run_refs.find(subject);
            return found == state_->run_refs.end() ? std::nullopt : std::optional<std::uint64_t>(found->second.sequence);
        }
        case StreamKind::Relation: {
            const auto found = state_->relation_refs.find(subject);
            return found == state_->relation_refs.end() ? std::nullopt
                                                        : std::optional<std::uint64_t>(found->second.sequence);
        }
        case StreamKind::Lineage: {
            const auto found = state_->lineage_refs.find(subject);
            return found == state_->lineage_refs.end() ? std::nullopt
                                                       : std::optional<std::uint64_t>(found->second.sequence);
        }
        case StreamKind::CoreThread:
            break;
    }
    check_stream_kind(kind);
    return std::nullopt;
}

namespace {
std::optional<StreamHead> head_of(const StreamHandle& handle, std::optional<std::uint64_t> sequence) {
    if (!sequence) {
        return std::nullopt;
    }
    const auto record = handle.at(*sequence);
    if (!record) {
        throw std::logic_error("a stream's ref names a segment the stream does not hold");
    }
    return StreamHead{*sequence, record_v3::decode_segment_header(record->segment.header)};
}
}  // namespace

std::optional<StreamHead> MemoryV3Layout::head(StreamKind kind, std::uint64_t subject) const {
    return head_of(stream(kind, subject), head_sequence(kind, subject));
}

StreamSnapshotSource MemoryV3Layout::capture(const std::vector<StreamId>& streams) const {
    StreamSnapshotSource source;
    for (const StreamId& id : streams) {
        check_stream_kind(id.kind);
        if (source.captured(id.kind, id.subject)) {
            continue;
        }
        source.streams_.push_back(
            StreamSnapshotSource::Captured{id, head_sequence(id.kind, id.subject), stream(id.kind, id.subject)});
    }
    return source;
}
StreamSnapshotSource MemoryV3Layout::capture(std::initializer_list<StreamId> streams) const {
    return capture(std::vector<StreamId>(streams));
}
StreamSnapshotSource MemoryV3Layout::capture_point_read(const SegmentKey& target) const {
    std::vector<StreamId> ids{StreamId{target.kind, target.subject}};
    if (const auto record = stream(target.kind, target.subject).at(target.sequence)) {
        for (const TransactionPeer& peer : record->peers) {
            ids.push_back(StreamId{peer.kind, peer.subject});
        }
    }
    return capture(ids);
}

const StreamSnapshotSource::Captured& StreamSnapshotSource::find(StreamKind kind, std::uint64_t subject) const {
    for (const Captured& captured : streams_) {
        if (captured.id.kind == kind && captured.id.subject == subject) {
            return captured;
        }
    }
    throw SnapshotSourceError(
        SnapshotErrorReason::UncapturedStream,
        "the snapshot did not capture the " + kind_name(kind) + " stream " + std::to_string(subject));
}
bool StreamSnapshotSource::captured(StreamKind kind, std::uint64_t subject) const {
    return std::any_of(streams_.begin(), streams_.end(), [&](const Captured& captured) {
        return captured.id.kind == kind && captured.id.subject == subject;
    });
}
std::optional<std::uint64_t> StreamSnapshotSource::head_sequence(StreamKind kind, std::uint64_t subject) const {
    return find(kind, subject).head_sequence;
}
std::optional<StreamHead> StreamSnapshotSource::head(StreamKind kind, std::uint64_t subject) const {
    const Captured& captured = find(kind, subject);
    return head_of(captured.handle, captured.head_sequence);
}
std::uint64_t StreamSnapshotSource::stream_first_sequence(StreamKind kind, std::uint64_t subject) const {
    const Captured& captured = find(kind, subject);
    return captured.handle.empty() ? 1 : captured.handle.first_sequence();
}
std::vector<std::optional<StoredSegment>> StreamSnapshotSource::fetch(std::span<const SegmentKey> keys) {
    std::vector<std::optional<StoredSegment>> out;
    out.reserve(keys.size());
    for (const SegmentKey& key : keys) {
        const Captured& captured = find(key.kind, key.subject);
        const auto      record = captured.handle.at(key.sequence);
        if (!record) {
            out.emplace_back(std::nullopt);
        } else {
            out.emplace_back(StoredSegment{key, record->segment, record->peers_column});
        }
    }
    return out;
}

std::string MemoryV3Layout::describe() const {
    const State&       st = *state_;
    std::ostringstream out;
    out << "counters owner=" << st.next_owner << " run=" << st.next_run << " lineage=" << st.next_lineage << '\n';
    for (const auto& [name, ordinal] : st.owners) {
        out << "owner " << ordinal << ' ' << hex(name) << '\n';
    }
    for (const auto& [key, ordinal] : st.run_keys) {
        out << "run_key " << key.owner << ' ' << hex(key.id) << " -> " << ordinal << '\n';
    }
    for (const auto& [key, ordinal] : st.lineage_keys) {
        out << "lineage_key " << key.owner << ' ' << hex(key.id) << " -> " << ordinal << '\n';
    }
    for (const auto& [ordinal, row] : st.runs) {
        out << "run " << ordinal << " owner=" << row.owner << " lineage=";
        if (row.lineage) {
            out << *row.lineage;
        } else {
            out << '-';
        }
        out << '\n';
    }
    for (const auto& [ordinal, row] : st.lineages) {
        out << "lineage " << ordinal << " owner=" << row.owner << '\n';
    }
    const auto optional_text = [](const std::optional<std::uint64_t>& value) {
        return value ? std::to_string(*value) : std::string("-");
    };
    for (const auto& [ordinal, ref] : st.run_refs) {
        out << "run_ref " << ordinal << " seq=" << ref.sequence << " fence=" << ref.fence << " head=" << hex(ref.head_id)
            << " lease=" << (ref.lease_id ? hex(*ref.lease_id) : std::string("-"))
            << " lease_seq=" << optional_text(ref.lease_segment_sequence)
            << " command=" << optional_text(ref.latest_command_sequence) << " v2=" << ref.from_v2 << '\n';
    }
    for (const auto& [ordinal, ref] : st.relation_refs) {
        out << "relation_ref " << ordinal << " seq=" << ref.sequence << " head=" << hex(ref.head_id)
            << " v2=" << ref.from_v2 << '\n';
    }
    for (const auto& [ordinal, ref] : st.lineage_refs) {
        out << "lineage_ref " << ordinal << " seq=" << ref.sequence << " head=" << hex(ref.head_id)
            << " v2=" << ref.from_v2 << '\n';
    }
    for (const auto& [id, handle] : st.streams) {
        out << "stream " << kind_name(id.kind) << ' ' << id.subject << " length=" << handle.length() << '\n';
        if (handle.empty()) continue;
        for (std::uint64_t sequence = handle.first_sequence(); sequence <= handle.length(); ++sequence) {
            const auto record = handle.at(sequence);
            if (!record) continue;
            out << "  segment " << sequence << " header=" << hex(record->segment.header)
                << " body=" << hex(record->segment.body) << " child=" << optional_text(record->child_run_ordinal)
                << " generation=" << optional_text(record->generation_ordinal)
                << " peers=" << (record->peers_column ? hex(*record->peers_column) : std::string("-")) << '\n';
        }
    }
    const auto digest_rows = [&out](const char* name, const std::map<RunDigestKey, std::uint64_t, KeyLess>& rows) {
        for (const auto& [key, sequence] : rows) {
            out << name << ' ' << key.owner << ' ' << key.run << ' ' << hex(key.digest) << " -> " << sequence << '\n';
        }
    };
    digest_rows("effect", st.effects);
    digest_rows("capsule", st.capsules);
    digest_rows("synthesis", st.synthesis);
    for (const auto& [key, locator] : st.generations) {
        out << "generation " << key.owner << ' ' << key.lineage << ' ' << key.generation << " -> "
            << locator.lineage_segment_sequence << ' ' << locator.run_ordinal << ' ' << locator.run_segment_sequence
            << '\n';
    }
    for (const ChildKey& key : st.children) {
        out << "child " << key.owner << ' ' << key.parent << ' ' << key.child << ' ' << key.sequence << '\n';
    }
    for (const auto& [bkey, blob] : st.shared_blobs) {
        out << "shared_blob " << bkey.owner_ordinal << ' ' << hex(bkey.digest) << " codec=" << blob.codec
            << " len=" << blob.raw_bytes_len << " depth=" << blob.max_rel_depth
            << " body=" << (blob.body ? hex(*blob.body) : std::string("-")) << '\n';
    }
    for (const SegmentBlobEdge& edge : st.segment_blob_edges) {
        out << "segment_blob_edge " << edge.owner_ordinal << ' ' << kind_name(edge.src_stream_kind) << ' '
            << edge.src_subject_ordinal << ' ' << edge.src_sequence << ' ' << hex(edge.blob_digest) << '\n';
    }
    return out.str();
}

Stage MemoryV3Layout::begin_stage() { return Stage(std::make_unique<Stage::Impl>(*this)); }

// ---------------------------------------------------------------------------------------------------------------------
// The stage.
// ---------------------------------------------------------------------------------------------------------------------

struct Stage::Impl {
    explicit Impl(MemoryV3Layout& owner_layout) : layout(owner_layout), st(*owner_layout.state_) {
        staged.base_owner = st.next_owner;
        staged.base_run = st.next_run;
        staged.base_lineage = st.next_lineage;
    }

    // What check() allocates so that commit() allocates nothing.
    struct Prepared {
        std::uint64_t                                       version = 0;
        std::vector<std::pair<RunRow*, std::uint64_t>>      lineage_sets;
        std::vector<std::pair<StreamHandle*, StreamHandle>> stream_updates;
        std::map<StreamId, StreamHandle, KeyLess>           stream_inserts;
        std::vector<std::pair<RunRef*, RunRef>>             run_updates;
        std::map<std::uint64_t, RunRef, KeyLess>            run_inserts;
        std::vector<std::pair<RelationRef*, RelationRef>>   relation_updates;
        std::map<std::uint64_t, RelationRef, KeyLess>       relation_inserts;
        std::vector<std::pair<LineageRef*, LineageRef>>     lineage_updates;
        std::map<std::uint64_t, LineageRef, KeyLess>        lineage_inserts;
        std::map<std::uint64_t, GcState, KeyLess>           owner_gc_inserts;

        void clear() noexcept {
            version = 0;
            lineage_sets.clear();
            stream_updates.clear();
            stream_inserts.clear();
            run_updates.clear();
            run_inserts.clear();
            relation_updates.clear();
            relation_inserts.clear();
            lineage_updates.clear();
            lineage_inserts.clear();
            owner_gc_inserts.clear();
        }
    };

    MemoryV3Layout&        layout;
    MemoryV3Layout::State& st;
    V3StageState           staged;

    Prepared prepared;
    bool     checked = false;
    bool     committed = false;
    std::vector<std::shared_ptr<const CommitAction>> after_commit;

    void invalidate() noexcept {
        checked = false;
        prepared.clear();
    }
    // A committed stage is closed: its staging calls and check() are caller errors.
    void require_open() const {
        if (committed) {
            throw std::invalid_argument("the stage was committed; a committed stage takes no further call");
        }
    }

    StageVerdict validate() const;
    void         prepare();
};

namespace {

StageVerdict refuse(VerdictKind kind, std::string detail) {
    StageVerdict verdict;
    verdict.kind = kind;
    verdict.detail = std::move(detail);
    return verdict;
}
StageVerdict refuse_ordinal(VerdictKind kind, OrdinalSpace space, std::uint64_t ordinal, std::string detail) {
    StageVerdict verdict = refuse(kind, std::move(detail));
    verdict.ordinal_space = space;
    verdict.ordinal = ordinal;
    return verdict;
}
StageVerdict refuse_segment(VerdictKind kind, const SegmentKey& key, std::string detail) {
    StageVerdict verdict = refuse(kind, std::move(detail));
    verdict.segment = key;
    return verdict;
}
StageVerdict refuse_index(VerdictKind kind, IndexKind index, std::string detail) {
    StageVerdict verdict = refuse(kind, std::move(detail));
    verdict.index = index;
    return verdict;
}
std::string describe_key(const SegmentKey& key) {
    return kind_name(key.kind) + " " + std::to_string(key.subject) + " segment " + std::to_string(key.sequence);
}

void collect_mismatch(std::vector<RefMismatch>& out, StreamKind kind, std::uint64_t subject,
                      const std::optional<RefTuple>& expected, const std::optional<RefTuple>& actual) {
    if (expected == actual) {
        return;
    }
    RefMismatch mismatch;
    mismatch.kind = kind;
    mismatch.subject = subject;
    mismatch.expected = expected;
    mismatch.actual = actual;
    mismatch.presence_differs = expected.has_value() != actual.has_value();
    if (expected && actual) {
        mismatch.sequence_differs = expected->sequence != actual->sequence;
        mismatch.fence_differs = expected->fence != actual->fence;
        mismatch.head_id_differs = expected->head_id != actual->head_id;
    }
    out.push_back(std::move(mismatch));
}

std::optional<std::optional<RefTuple>> moved_expected_tuple(const V3StageState& staged, StreamKind kind,
                                                            std::uint64_t subject) noexcept {
    switch (kind) {
        case StreamKind::Run:
            for (const auto& move : staged.run_moves) {
                if (move.subject == subject) return std::optional<std::optional<RefTuple>>(move.expected);
            }
            return std::nullopt;
        case StreamKind::Relation:
            for (const auto& move : staged.relation_moves) {
                if (move.subject == subject) return std::optional<std::optional<RefTuple>>(move.expected);
            }
            return std::nullopt;
        case StreamKind::Lineage:
            for (const auto& move : staged.lineage_moves) {
                if (move.subject == subject) return std::optional<std::optional<RefTuple>>(move.expected);
            }
            return std::nullopt;
        case StreamKind::CoreThread:
            return std::nullopt;
    }
    return std::nullopt;
}

OrdinalSpace ordinal_space_for_ref(StreamKind kind) noexcept {
    switch (kind) {
        case StreamKind::Run:
        case StreamKind::Relation:
            return OrdinalSpace::Run;
        case StreamKind::Lineage:
            return OrdinalSpace::Lineage;
        case StreamKind::CoreThread:
            return OrdinalSpace::Run;
    }
    return OrdinalSpace::Run;
}

}  // namespace

bool stage_moves_ref(const V3StageState& staged, StreamKind kind, std::uint64_t subject) noexcept {
    return moved_expected_tuple(staged, kind, subject).has_value();
}

StageVerdict validate_v3_stage_expectations(const V3StageState& staged) {
    for (const auto& read : staged.read_refs) {
        const auto moved_expected = moved_expected_tuple(staged, read.kind, read.subject);
        if (moved_expected && *moved_expected != read.expected) {
            return refuse_ordinal(VerdictKind::ConflictingRefExpectation, ordinal_space_for_ref(read.kind),
                                  read.subject,
                                  "staged expectation for " + kind_name(read.kind) + " " +
                                      std::to_string(read.subject) + " disagrees with the staged move");
        }
    }
    return StageVerdict{};
}

StageVerdict validate_v3_stage(const V3LayoutSource& source, const V3StageState& staged) {
    if (StageVerdict expectation_verdict = validate_v3_stage_expectations(staged); !expectation_verdict.ok()) {
        return expectation_verdict;
    }
    auto         read_scope = source.open_read_scope();
    StageVerdict verdict    = [&]() -> StageVerdict {
        const auto current_tuple = [&](StreamKind kind, std::uint64_t subject) -> std::optional<RefTuple> {
        switch (kind) {
            case StreamKind::Run: {
                const auto found = source.run_ref(subject);
                if (!found) return std::nullopt;
                return RefTuple{found->sequence, found->fence, found->head_id};
            }
            case StreamKind::Relation: {
                const auto found = source.relation_ref(RelationSubject{subject});
                if (!found) return std::nullopt;
                return RefTuple{found->sequence, std::nullopt, found->head_id};
            }
            case StreamKind::Lineage: {
                const auto found = source.lineage_ref(subject);
                if (!found) return std::nullopt;
                return RefTuple{found->sequence, std::nullopt, found->head_id};
            }
            case StreamKind::CoreThread: break;
        }
        return std::nullopt;
    };

    const auto current_from_v2 = [&](StreamKind kind, std::uint64_t subject) -> std::optional<bool> {
        switch (kind) {
            case StreamKind::Run: {
                const auto found = source.run_ref(subject);
                return found ? std::optional<bool>(found->from_v2) : std::nullopt;
            }
            case StreamKind::Relation: {
                const auto found = source.relation_ref(RelationSubject{subject});
                return found ? std::optional<bool>(found->from_v2) : std::nullopt;
            }
            case StreamKind::Lineage: {
                const auto found = source.lineage_ref(subject);
                return found ? std::optional<bool>(found->from_v2) : std::nullopt;
            }
            case StreamKind::CoreThread: break;
        }
        return std::nullopt;
    };

    const auto owner_known = [&](std::uint64_t ordinal) -> bool {
        return ordinal != 0 &&
               (source.has_owner(ordinal) ||
                (ordinal >= staged.base_owner && ordinal < staged.base_owner + staged.new_owners.size()));
    };

    const auto run_owner_of = [&](std::uint64_t ordinal) -> std::optional<std::uint64_t> {
        if (const auto held = source.run_owner(ordinal)) {
            return held;
        }
        if (const auto found = staged.new_runs.find(ordinal); found != staged.new_runs.end()) {
            return found->second.owner;
        }
        return std::nullopt;
    };

    const auto lineage_owner_of = [&](std::uint64_t ordinal) -> std::optional<std::uint64_t> {
        if (const auto held = source.lineage_owner(ordinal)) {
            return held;
        }
        if (const auto found = staged.new_lineages.find(ordinal); found != staged.new_lineages.end()) {
            return found->second.owner;
        }
        return std::nullopt;
    };

    const auto subject_known = [&](StreamKind kind, std::uint64_t subject) -> bool {
        return kind == StreamKind::Lineage ? lineage_owner_of(subject).has_value() : run_owner_of(subject).has_value();
    };

    struct MovedRefInfo {
        std::uint64_t sequence = 0;
        bool          from_v2  = false;
    };
    const auto moved_info = [&](const StreamId& id) -> std::optional<MovedRefInfo> {
        const auto find = [&](const auto& moves) -> std::optional<MovedRefInfo> {
            for (const auto& move : moves) {
                if (move.subject == id.subject) {
                    return MovedRefInfo{move.next.sequence, move.next.from_v2};
                }
            }
            return std::nullopt;
        };
        switch (id.kind) {
            case StreamKind::Run: return find(staged.run_moves);
            case StreamKind::Relation: return find(staged.relation_moves);
            case StreamKind::Lineage: return find(staged.lineage_moves);
            case StreamKind::CoreThread: break;
        }
        return std::nullopt;
    };

    // 1. The compare-and-swap of every moved ref. Every mismatch is collected, and none of the other checks runs while
    //    one exists, so that the caller sees the whole tuple of each ref it was planned against.
    StageVerdict mismatches;
    mismatches.kind = VerdictKind::RefMismatch;
    for (const auto& move : staged.run_moves) {
        collect_mismatch(mismatches.refs, StreamKind::Run, move.subject, move.expected,
                         current_tuple(StreamKind::Run, move.subject));
    }
    for (const auto& move : staged.relation_moves) {
        collect_mismatch(mismatches.refs, StreamKind::Relation, move.subject, move.expected,
                         current_tuple(StreamKind::Relation, move.subject));
    }
    for (const auto& move : staged.lineage_moves) {
        collect_mismatch(mismatches.refs, StreamKind::Lineage, move.subject, move.expected,
                         current_tuple(StreamKind::Lineage, move.subject));
    }
    for (const auto& read : staged.read_refs) {
        if (stage_moves_ref(staged, read.kind, read.subject)) {
            continue;
        }
        collect_mismatch(mismatches.refs, read.kind, read.subject, read.expected, current_tuple(read.kind, read.subject));
    }
    if (!mismatches.refs.empty()) {
        if (source.validates_external_segment_existence() &&
            std::any_of(mismatches.refs.begin(), mismatches.refs.end(), [](const RefMismatch& m) {
                return m.expected.has_value() && !m.actual.has_value();
            })) {
            for (const SegmentEdge& edge : staged.edges) {
                const auto found = staged.appends.find(StreamId{edge.dst.kind, edge.dst.subject});
                const bool staged_dst =
                    found != staged.appends.end() && found->second.key.sequence == edge.dst.sequence;
                if (!staged_dst && !source.segment_columns(edge.dst).has_value()) {
                    return refuse_segment(VerdictKind::TargetCollected, edge.dst,
                                          describe_key(edge.dst) + " target segment was collected");
                }
            }
        }
        mismatches.detail = std::to_string(mismatches.refs.size()) + " ref(s) are not at the planned tuple";
        return mismatches;
    }

    // 2. The new ordinals: their keys are still free and the counters are where the stage found them.
    for (const auto& [name, ordinal] : staged.new_owners) {
        if (source.find_owner(name).has_value()) {
            return refuse_ordinal(VerdictKind::OrdinalKeyTaken, OrdinalSpace::Owner, ordinal, "an owner was named since");
        }
    }
    for (const auto& [key, ordinal] : staged.new_run_keys) {
        if (source.find_run(key.owner, key.id).has_value()) {
            return refuse_ordinal(VerdictKind::OrdinalKeyTaken, OrdinalSpace::Run, ordinal, "a run was named since");
        }
    }
    for (const auto& [key, ordinal] : staged.new_lineage_keys) {
        if (source.find_lineage(key.owner, key.id).has_value()) {
            return refuse_ordinal(VerdictKind::OrdinalKeyTaken, OrdinalSpace::Lineage, ordinal,
                                  "a lineage was named since");
        }
    }
    if (!staged.new_owners.empty()) {
        const std::uint64_t next_owner = source.next_ordinal(OrdinalSpace::Owner);
        if (next_owner != staged.base_owner) {
            return refuse_ordinal(VerdictKind::OrdinalCounterMoved, OrdinalSpace::Owner, next_owner,
                                  "the owner counter moved");
        }
    }
    if (!staged.new_runs.empty()) {
        const std::uint64_t next_run = source.next_ordinal(OrdinalSpace::Run);
        if (next_run != staged.base_run) {
            return refuse_ordinal(VerdictKind::OrdinalCounterMoved, OrdinalSpace::Run, next_run,
                                  "the run counter moved");
        }
    }
    if (!staged.new_lineages.empty()) {
        const std::uint64_t next_lineage = source.next_ordinal(OrdinalSpace::Lineage);
        if (next_lineage != staged.base_lineage) {
            return refuse_ordinal(VerdictKind::OrdinalCounterMoved, OrdinalSpace::Lineage, next_lineage,
                                  "the lineage counter moved");
        }
    }
    for (const auto& [ordinal, row] : staged.new_runs) {
        (void)ordinal;
        if (!owner_known(row.owner)) {
            return refuse_ordinal(VerdictKind::UnknownOrdinal, OrdinalSpace::Owner, row.owner,
                                  "a new run names an owner no table holds");
        }
    }
    for (const auto& [ordinal, row] : staged.new_lineages) {
        (void)ordinal;
        if (!owner_known(row.owner)) {
            return refuse_ordinal(VerdictKind::UnknownOrdinal, OrdinalSpace::Owner, row.owner,
                                  "a new lineage names an owner no table holds");
        }
    }

    // 3. The set-once lineage ordinal of each run.
    const auto check_lineage_of = [&](std::uint64_t run, std::uint64_t lineage,
                                      const std::optional<std::uint64_t>& held) -> std::optional<StageVerdict> {
        const auto run_owner = run_owner_of(run);
        const auto lineage_owner = lineage_owner_of(lineage);
        if (!run_owner) {
            return refuse_ordinal(VerdictKind::UnknownOrdinal, OrdinalSpace::Run, run, "the run has no row");
        }
        if (!lineage_owner) {
            return refuse_ordinal(VerdictKind::UnknownOrdinal, OrdinalSpace::Lineage, lineage,
                                  "the lineage has no row");
        }
        if (*run_owner != *lineage_owner) {
            return refuse_ordinal(VerdictKind::OwnerMismatch, OrdinalSpace::Lineage, lineage,
                                  "the run and its lineage are under different owners");
        }
        if (held && *held != lineage) {
            return refuse_ordinal(VerdictKind::RunLineageOrdinalSet, OrdinalSpace::Run, run,
                                  "the run's lineage ordinal is set to " + std::to_string(*held));
        }
        return std::nullopt;
    };
    for (const auto& [run, lineage] : staged.lineage_sets) {
        if (const auto verdict = check_lineage_of(run, lineage, source.run_lineage(run))) {
            return *verdict;
        }
    }
    for (const auto& [run, row] : staged.new_runs) {
        if (row.lineage) {
            if (const auto verdict = check_lineage_of(run, *row.lineage, std::nullopt)) {
                return *verdict;
            }
        }
    }

    // 4. The appends: a known subject and column, a free segment key, and the next sequence.
    for (const auto& [id, append] : staged.appends) {
        if (!subject_known(id.kind, id.subject)) {
            return refuse_ordinal(VerdictKind::UnknownOrdinal,
                                  id.kind == StreamKind::Lineage ? OrdinalSpace::Lineage : OrdinalSpace::Run,
                                  id.subject, "the subject of " + describe_key(append.key) + " has no row");
        }
        if (append.record->child_run_ordinal && !run_owner_of(*append.record->child_run_ordinal)) {
            return refuse_ordinal(VerdictKind::UnknownOrdinal, OrdinalSpace::Run, *append.record->child_run_ordinal,
                                  "the child run of " + describe_key(append.key) + " has no row");
        }
        if (source.segment_columns(append.key).has_value()) {
            return refuse_segment(VerdictKind::SegmentKeyTaken, append.key, describe_key(append.key) + " is held");
        }
        const std::optional<RefTuple> current = current_tuple(id.kind, id.subject);
        std::uint64_t                 next    = current ? current->sequence + 1 : 1;
        if (!current) {
            if (const auto moved = moved_info(id);
                moved && moved->from_v2 &&
                append.key.sequence >= (id.kind == StreamKind::Lineage ? 1u : 2u) &&
                append.key.sequence == moved->sequence) {
                if (source.first_sequence(id.kind, id.subject).has_value()) {
                    return refuse_segment(VerdictKind::SegmentKeyTaken, append.key,
                                          describe_key(append.key) + " stream already holds segments");
                }
                next = append.key.sequence;
            }
        }
        if (append.key.sequence != next) {
            StageVerdict verdict = refuse_segment(VerdictKind::NotDense, append.key,
                                                  describe_key(append.key) + " is not at the ref's sequence + 1");
            verdict.expected_sequence = next;
            return verdict;
        }
    }

    // 5. Every append has its ref move to the appended sequence, and every ref move has its append.
    for (const auto& [id, append] : staged.appends) {
        const auto moved = moved_info(id);
        if (!moved || moved->sequence != append.key.sequence) {
            return refuse_segment(VerdictKind::AppendRefMismatch, append.key,
                                  describe_key(append.key) + " has no ref move to its sequence");
        }
    }
    const auto check_moves = [&](StreamKind kind, const auto& moves) -> std::optional<StageVerdict> {
        for (const auto& move : moves) {
            if (!subject_known(kind, move.subject)) {
                return refuse_ordinal(VerdictKind::UnknownOrdinal,
                                      kind == StreamKind::Lineage ? OrdinalSpace::Lineage : OrdinalSpace::Run,
                                      move.subject, "a ref move names a subject no table holds");
            }
            const auto found = staged.appends.find(StreamId{kind, move.subject});
            if (found == staged.appends.end() || found->second.key.sequence != move.next.sequence) {
                return refuse_segment(VerdictKind::AppendRefMismatch,
                                      SegmentKey{kind, move.subject, move.next.sequence},
                                      "a ref move has no append of its sequence");
            }
            const std::optional<bool> cur_fv2 = current_from_v2(kind, move.subject);
            if (cur_fv2.has_value()) {
                if (move.next.from_v2 != *cur_fv2) {
                    return refuse_segment(VerdictKind::BadRefColumns,
                                          SegmentKey{kind, move.subject, move.next.sequence},
                                          "from_v2 flag cannot change once set");
                }
            } else if (move.next.from_v2 && move.next.sequence < (kind == StreamKind::Lineage ? 1u : 2u)) {
                return refuse_segment(VerdictKind::BadRefColumns,
                                      SegmentKey{kind, move.subject, move.next.sequence},
                                      "seeded v3 run or relation stream must start at sequence >= 2");
            }
        }
        return std::nullopt;
    };
    if (const auto verdict = check_moves(StreamKind::Run, staged.run_moves)) return *verdict;
    if (const auto verdict = check_moves(StreamKind::Relation, staged.relation_moves)) return *verdict;
    if (const auto verdict = check_moves(StreamKind::Lineage, staged.lineage_moves)) return *verdict;

    // 6. The columns of a run ref.
    for (const auto& move : staged.run_moves) {
        const RunRef& next = move.next;
        const SegmentKey key{StreamKind::Run, move.subject, next.sequence};
        if (next.lease_id.has_value() != next.lease_segment_sequence.has_value()) {
            return refuse_segment(VerdictKind::BadRefColumns, key, "the lease id and its segment sequence are set apart");
        }
        const std::uint64_t min_seq =
            next.from_v2 ? source.first_sequence(StreamKind::Run, move.subject).value_or(next.sequence) : 1;
        for (const auto& column : {next.lease_segment_sequence, next.latest_command_sequence}) {
            if (column && (*column < min_seq || *column > next.sequence)) {
                return refuse_segment(VerdictKind::BadRefColumns, key,
                                      "a segment sequence column is outside the run stream");
            }
        }
    }

    // 7. Peers are other segments of this transaction.
    for (const auto& [id, append] : staged.appends) {
        for (const TransactionPeer& peer : append.record->peers) {
            const StreamId peer_id{peer.kind, peer.subject};
            const auto     found = staged.appends.find(peer_id);
            if (peer_id == id || found == staged.appends.end() || found->second.key.sequence != peer.sequence) {
                return refuse_segment(VerdictKind::BadPeer, append.key,
                                      describe_key(append.key) + " lists a peer that is not another segment of the stage");
            }
        }
    }

    // 8. Index rows: unique keys first, then each row against the segment it names.
    if (staged.duplicate_key) {
        return refuse_index(VerdictKind::UniqueKeyTaken, *staged.duplicate_key,
                            "an index key is named twice in the stage");
    }
    const auto check_digest_rows = [&](IndexKind kind, const std::map<RunDigestKey, std::uint64_t, KeyLess>& rows,
                                       auto held_lookup) -> std::optional<StageVerdict> {
        for (const auto& [key, sequence] : rows) {
            if (held_lookup(key).has_value()) {
                return refuse_index(VerdictKind::UniqueKeyTaken, kind, "the index key is held");
            }
            const auto run_owner = run_owner_of(key.run);
            if (!run_owner) {
                return refuse_ordinal(VerdictKind::UnknownOrdinal, OrdinalSpace::Run, key.run,
                                      "an index row names a run no table holds");
            }
            if (*run_owner != key.owner) {
                return refuse_ordinal(VerdictKind::OwnerMismatch, OrdinalSpace::Run, key.run,
                                      "an index row names a run under another owner");
            }
            const auto found = staged.appends.find(StreamId{StreamKind::Run, key.run});
            if (found == staged.appends.end() || found->second.key.sequence != sequence) {
                return refuse_index(VerdictKind::DanglingIndexRow, kind,
                                    "the row names a run segment the stage does not append");
            }
        }
        return std::nullopt;
    };
    if (const auto verdict = check_digest_rows(IndexKind::EffectId, staged.effects, [&](const RunDigestKey& key) {
            return source.effect_id_segment(key.owner, key.run, key.digest);
        })) {
        return *verdict;
    }
    if (const auto verdict = check_digest_rows(IndexKind::Capsule, staged.capsules, [&](const RunDigestKey& key) {
            return source.capsule_segment(key.owner, key.run, key.digest);
        })) {
        return *verdict;
    }
    if (const auto verdict = check_digest_rows(IndexKind::SynthesisHead, staged.synthesis, [&](const RunDigestKey& key) {
            return source.synthesis_head_segment(key.owner, key.run, key.digest);
        })) {
        return *verdict;
    }

    for (const auto& [key, locator] : staged.generations) {
        if (source.generation(key.owner, key.lineage, key.generation).has_value()) {
            return refuse_index(VerdictKind::UniqueKeyTaken, IndexKind::Generation, "the generation is held");
        }
        const auto lineage_owner = lineage_owner_of(key.lineage);
        const auto run_owner = run_owner_of(locator.run_ordinal);
        if (!lineage_owner) {
            return refuse_ordinal(VerdictKind::UnknownOrdinal, OrdinalSpace::Lineage, key.lineage,
                                  "a generation row names a lineage no table holds");
        }
        if (!run_owner) {
            return refuse_ordinal(VerdictKind::UnknownOrdinal, OrdinalSpace::Run, locator.run_ordinal,
                                  "a generation row names a run no table holds");
        }
        if (*lineage_owner != key.owner || *run_owner != key.owner) {
            return refuse_ordinal(VerdictKind::OwnerMismatch, OrdinalSpace::Lineage, key.lineage,
                                  "a generation row names a lineage or run under another owner");
        }
        const auto lineage_append = staged.appends.find(StreamId{StreamKind::Lineage, key.lineage});
        const auto run_append = staged.appends.find(StreamId{StreamKind::Run, locator.run_ordinal});
        if (lineage_append == staged.appends.end() ||
            lineage_append->second.key.sequence != locator.lineage_segment_sequence ||
            lineage_append->second.record->generation_ordinal != std::optional<std::uint64_t>(key.generation) ||
            run_append == staged.appends.end() || run_append->second.key.sequence != locator.run_segment_sequence) {
            return refuse_index(VerdictKind::DanglingIndexRow, IndexKind::Generation,
                                "the row's segments are not appended with its generation");
        }
    }
    for (const auto& [id, append] : staged.appends) {
        if (id.kind != StreamKind::Lineage || !append.record->generation_ordinal) {
            continue;
        }
        const bool has_row = std::any_of(staged.generations.begin(), staged.generations.end(), [&](const auto& row) {
            return row.first.lineage == id.subject && row.first.generation == *append.record->generation_ordinal &&
                   row.second.lineage_segment_sequence == append.key.sequence;
        });
        if (!has_row) {
            return refuse_index(VerdictKind::DanglingIndexRow, IndexKind::Generation,
                                "a lineage segment adds a generation no index row names");
        }
    }

    for (const ChildKey& key : staged.children) {
        if (source.has_child_row(key.owner, RelationSubject{key.parent}, key.child, key.sequence)) {
            return refuse_index(VerdictKind::UniqueKeyTaken, IndexKind::Child, "the child row is held");
        }
        const auto parent_owner = run_owner_of(key.parent);
        const auto child_owner = run_owner_of(key.child);
        if (!parent_owner || !child_owner) {
            return refuse_ordinal(VerdictKind::UnknownOrdinal, OrdinalSpace::Run,
                                  parent_owner ? key.child : key.parent,
                                  "a child row names a run no table holds");
        }
        if (*parent_owner != key.owner || *child_owner != key.owner) {
            return refuse_ordinal(VerdictKind::OwnerMismatch, OrdinalSpace::Run, key.parent,
                                  "a child row names a run under another owner");
        }
        const auto found = staged.appends.find(StreamId{StreamKind::Relation, key.parent});
        if (found == staged.appends.end() || found->second.key.sequence != key.sequence ||
            found->second.record->child_run_ordinal != std::optional<std::uint64_t>(key.child)) {
            return refuse_index(VerdictKind::DanglingIndexRow, IndexKind::Child,
                                "the row names a relation segment that does not hold the child");
        }
    }
    for (const auto& [id, append] : staged.appends) {
        if (id.kind != StreamKind::Relation || !append.record->child_run_ordinal) {
            continue;
        }
        const bool has_row = std::any_of(staged.children.begin(), staged.children.end(), [&](const ChildKey& row) {
            return row.parent == id.subject && row.child == *append.record->child_run_ordinal &&
                   row.sequence == append.key.sequence;
        });
        if (!has_row) {
            return refuse_index(VerdictKind::DanglingIndexRow, IndexKind::Child,
                                "a relation segment holds a child no index row names");
        }
    }

    // 9. Segment edges and external segment existence guards.
    const auto staged_segment_present = [&](const SegmentKey& key) -> bool {
        const auto found = staged.appends.find(StreamId{key.kind, key.subject});
        return found != staged.appends.end() && found->second.key.sequence == key.sequence;
    };
    const auto check_edge_endpoint = [&](std::uint64_t owner, const SegmentKey& key, bool check_external,
                                         bool allow_external_ordinal) -> std::optional<StageVerdict> {
        if (key.kind == StreamKind::CoreThread || key.subject == 0 || key.sequence == 0) {
            return refuse_segment(VerdictKind::TargetCollected, key,
                                  "segment edge names an invalid segment endpoint");
        }
        const auto sub_owner =
            key.kind == StreamKind::Lineage ? lineage_owner_of(key.subject) : run_owner_of(key.subject);
        if (!sub_owner) {
            if (!allow_external_ordinal || staged_segment_present(key)) {
                return refuse_ordinal(VerdictKind::UnknownOrdinal,
                                      key.kind == StreamKind::Lineage ? OrdinalSpace::Lineage : OrdinalSpace::Run,
                                      key.subject, "a segment edge names a subject no table holds");
            }
        } else if (*sub_owner != owner) {
            return refuse_ordinal(VerdictKind::OwnerMismatch,
                                  key.kind == StreamKind::Lineage ? OrdinalSpace::Lineage : OrdinalSpace::Run,
                                  key.subject, "a segment edge names a subject under another owner");
        }
        if (staged_segment_present(key)) {
            return std::nullopt;
        }
        if (check_external && !source.segment_columns(key).has_value()) {
            return refuse_segment(VerdictKind::TargetCollected, key,
                                  describe_key(key) + " target segment was collected");
        }
        return std::nullopt;
    };

    for (const SegmentEdge& edge : staged.edges) {
        if (!owner_known(edge.owner)) {
            return refuse_ordinal(VerdictKind::UnknownOrdinal, OrdinalSpace::Owner, edge.owner,
                                  "a segment edge names an owner no table holds");
        }
        if (const auto verdict = check_edge_endpoint(edge.owner, edge.src,
                                                     source.validates_external_segment_existence(), false)) {
            return *verdict;
        }
        if (const auto verdict = check_edge_endpoint(edge.owner, edge.dst,
                                                     source.validates_external_segment_existence(),
                                                     !source.has_complete_ordinal_table())) {
            return *verdict;
        }
    }

    if (source.validates_external_segment_existence()) {
        for (const auto& move : staged.run_moves) {
            for (const auto& col : {move.next.lease_segment_sequence, move.next.latest_command_sequence}) {
                if (!col || *col == move.next.sequence) continue;
                const SegmentKey key{StreamKind::Run, move.subject, *col};
                if (!staged_segment_present(key) && !source.segment_columns(key).has_value()) {
                    return refuse_segment(VerdictKind::TargetCollected, key,
                                          describe_key(key) + " referenced by run_ref was collected");
                }
            }
        }
    }

    // 10. Shared blobs and immediate-FK segment_blob_edge checks.
    for (const auto& [bkey, blob] : staged.shared_blobs) {
        (void)bkey;
        if (!owner_known(blob.owner_ordinal)) {
            return refuse_ordinal(VerdictKind::UnknownOrdinal, OrdinalSpace::Owner, blob.owner_ordinal,
                                  "a shared blob names an owner no table holds");
        }
    }
    for (const SegmentBlobEdge& edge : staged.segment_blob_edges) {
        if (!owner_known(edge.owner_ordinal)) {
            return refuse_ordinal(VerdictKind::UnknownOrdinal, OrdinalSpace::Owner, edge.owner_ordinal,
                                  "a segment blob edge names an owner no table holds");
        }
        const SegmentKey src_key{edge.src_stream_kind, edge.src_subject_ordinal, edge.src_sequence};
        if (const auto verdict =
                check_edge_endpoint(edge.owner_ordinal, src_key, source.validates_external_segment_existence(), false)) {
            return *verdict;
        }
        const SharedBlobKey bkey{edge.owner_ordinal, edge.blob_digest};
        if (staged.shared_blobs.find(bkey) == staged.shared_blobs.end() &&
            source.validates_external_segment_existence() &&
            !source.find_shared_blob(edge.owner_ordinal, edge.blob_digest).has_value()) {
            return refuse_segment(VerdictKind::RetryableConflict, src_key,
                                  "segment blob edge references missing shared blob");
        }
    }
    return StageVerdict{};
    }();
    if (read_scope) {
        read_scope->finish();
    }
    return verdict;
}

StageVerdict Stage::Impl::validate() const {
    const MemoryV3LayoutAdapter source(layout);
    return validate_v3_stage(source, staged);
}

void Stage::Impl::prepare() {
    st.fault(FaultStep::PrepareOrdinals);
    for (const auto& [run, lineage] : staged.lineage_sets) {
        const auto held = st.runs.find(run);
        if (held != st.runs.end()) {
            prepared.lineage_sets.emplace_back(&held->second, lineage);
        }
    }

    st.fault(FaultStep::PrepareStreams);
    for (const auto& [id, append] : staged.appends) {
        const auto held = st.streams.find(id);
        if (held == st.streams.end()) {
            prepared.stream_inserts.emplace(
                id, StreamHandle{}.appended(append.record, st.options.chunk_segments, append.key.sequence));
        } else {
            prepared.stream_updates.emplace_back(&held->second,
                                                 held->second.appended(append.record, st.options.chunk_segments));
        }
    }

    st.fault(FaultStep::PrepareRefs);
    const auto prepare_moves = [](auto& stored, const auto& moves, auto& updates, auto& inserts) {
        for (const auto& move : moves) {
            const auto held = stored.find(move.subject);
            if (held == stored.end()) {
                inserts.emplace(move.subject, move.next);
            } else {
                updates.emplace_back(&held->second, move.next);
            }
        }
    };
    prepare_moves(st.run_refs, staged.run_moves, prepared.run_updates, prepared.run_inserts);
    prepare_moves(st.relation_refs, staged.relation_moves, prepared.relation_updates, prepared.relation_inserts);
    prepare_moves(st.lineage_refs, staged.lineage_moves, prepared.lineage_updates, prepared.lineage_inserts);
    for (const auto& [scope, ordinal] : staged.new_owners) {
        (void)scope;
        prepared.owner_gc_inserts.emplace(ordinal, GcState{0, true});
    }
}

Stage::Stage(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Stage::~Stage() = default;
Stage::Stage(Stage&&) noexcept = default;
Stage& Stage::operator=(Stage&&) noexcept = default;

std::uint64_t Stage::owner_ordinal(std::string_view owner_scope) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    std::string name(owner_scope);
    if (const auto found = i.st.owners.find(name); found != i.st.owners.end()) {
        return found->second;
    }
    if (const auto found = i.staged.new_owners.find(name); found != i.staged.new_owners.end()) {
        return found->second;
    }
    i.st.fault(FaultStep::NewOrdinal);
    const std::uint64_t ordinal = i.staged.base_owner + i.staged.new_owners.size();
    i.staged.new_owners.emplace(std::move(name), ordinal);
    return ordinal;
}

std::uint64_t Stage::run_ordinal(std::uint64_t owner, std::string_view run_id) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    OwnerIdKey key{owner, std::string(run_id)};
    if (const auto found = i.st.run_keys.find(key); found != i.st.run_keys.end()) {
        return found->second;
    }
    if (const auto found = i.staged.new_run_keys.find(key); found != i.staged.new_run_keys.end()) {
        return found->second;
    }
    i.st.fault(FaultStep::NewOrdinal);
    const std::uint64_t ordinal = i.staged.base_run + i.staged.new_runs.size();
    // A lineage ordinal that set_run_lineage() was given for this ordinal before the run existed becomes the run's.
    const auto pending = i.staged.lineage_sets.find(ordinal);
    RunRow     row{owner, pending != i.staged.lineage_sets.end() ? std::optional<std::uint64_t>(pending->second)
                                                               : std::nullopt};
    // The row and its key go in together: when the second allocation fails the first is taken back, so the stage is as
    // it was and the ordinal is not used up.
    i.staged.new_runs.emplace(ordinal, row);
    try {
        i.staged.new_run_keys.emplace(std::move(key), ordinal);
    } catch (...) {
        i.staged.new_runs.erase(ordinal);
        throw;
    }
    if (pending != i.staged.lineage_sets.end()) {
        i.staged.lineage_sets.erase(pending);
    }
    return ordinal;
}

std::uint64_t Stage::lineage_ordinal(std::uint64_t owner, std::string_view lineage_id) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    OwnerIdKey key{owner, std::string(lineage_id)};
    if (const auto found = i.st.lineage_keys.find(key); found != i.st.lineage_keys.end()) {
        return found->second;
    }
    if (const auto found = i.staged.new_lineage_keys.find(key); found != i.staged.new_lineage_keys.end()) {
        return found->second;
    }
    i.st.fault(FaultStep::NewOrdinal);
    const std::uint64_t ordinal = i.staged.base_lineage + i.staged.new_lineages.size();
    i.staged.new_lineages.emplace(ordinal, LineageRow{owner});
    try {
        i.staged.new_lineage_keys.emplace(std::move(key), ordinal);
    } catch (...) {
        i.staged.new_lineages.erase(ordinal);  // the stage is as it was, and the ordinal is not used up
        throw;
    }
    return ordinal;
}

RelationSubject Stage::relation_subject(std::uint64_t owner, std::string_view run_id,
                                        std::optional<std::string_view> logical_run_id) {
    return RelationSubject{run_ordinal(owner, logical_run_id ? *logical_run_id : run_id)};
}

void Stage::set_run_lineage(std::uint64_t run_ordinal, std::uint64_t lineage_ordinal) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::SetRunLineage);
    if (const auto fresh = i.staged.new_runs.find(run_ordinal); fresh != i.staged.new_runs.end()) {
        if (fresh->second.lineage && *fresh->second.lineage != lineage_ordinal) {
            throw std::invalid_argument("the run's lineage ordinal is set once");
        }
        fresh->second.lineage = lineage_ordinal;
        return;
    }
    const auto staged = i.staged.lineage_sets.find(run_ordinal);
    if (staged != i.staged.lineage_sets.end()) {
        if (staged->second != lineage_ordinal) {
            throw std::invalid_argument("the run's lineage ordinal is set once");
        }
        return;
    }
    i.staged.lineage_sets.emplace(run_ordinal, lineage_ordinal);
}

void Stage::append_segment(const SegmentKey& key, Segment segment, SegmentColumns columns) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    check_stream_kind(key.kind);
    if (key.sequence == 0) {
        throw std::invalid_argument("a segment sequence is at least 1");
    }
    const StreamId id{key.kind, key.subject};
    if (i.staged.appends.count(id) != 0) {
        throw std::invalid_argument("a stream takes one append per stage");
    }
    if (columns.child_run_ordinal && key.kind != StreamKind::Relation) {
        throw std::invalid_argument("the child run ordinal column belongs to relation segments");
    }
    if (columns.generation_ordinal && key.kind != StreamKind::Lineage) {
        throw std::invalid_argument("the generation ordinal column belongs to lineage segments");
    }
    (void)record_v3::decode_segment_header(segment.header);  // a header that does not decode is refused here
    std::optional<std::string>   peers_column;
    std::vector<TransactionPeer> peers;
    if (!columns.peers.empty()) {
        peers_column = record_v3::encode_transaction_peers(columns.peers);
        peers = record_v3::decode_transaction_peers(*peers_column);
    }
    i.st.fault(FaultStep::AppendSegment);
    auto record = std::make_shared<SegmentRecord>();
    record->segment = std::move(segment);
    record->child_run_ordinal = columns.child_run_ordinal;
    record->generation_ordinal = columns.generation_ordinal;
    record->peers = std::move(peers);
    record->peers_column = std::move(peers_column);
    i.staged.appends.emplace(id, V3StagedAppend{key, std::move(record)});
}

namespace {
template <class Map, class Key>
void stage_unique_row(Map& rows, std::optional<IndexKind>& duplicate, IndexKind kind, Key key,
                      std::uint64_t value) {
    if (!rows.emplace(std::move(key), value).second && !duplicate) {
        duplicate = kind;
    }
}
}  // namespace

void Stage::add_effect_id(std::uint64_t owner, std::uint64_t run, std::string_view digest,
                          std::uint64_t run_segment_sequence) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::IndexRow);
    stage_unique_row(i.staged.effects, i.staged.duplicate_key, IndexKind::EffectId,
                     RunDigestKey{owner, run, std::string(digest)}, run_segment_sequence);
}
void Stage::add_capsule(std::uint64_t owner, std::uint64_t source_run, std::string_view digest,
                        std::uint64_t run_segment_sequence) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::IndexRow);
    stage_unique_row(i.staged.capsules, i.staged.duplicate_key, IndexKind::Capsule,
                     RunDigestKey{owner, source_run, std::string(digest)}, run_segment_sequence);
}
void Stage::add_synthesis_head(std::uint64_t owner, std::uint64_t run, std::string_view digest,
                               std::uint64_t run_segment_sequence) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::IndexRow);
    stage_unique_row(i.staged.synthesis, i.staged.duplicate_key, IndexKind::SynthesisHead,
                     RunDigestKey{owner, run, std::string(digest)}, run_segment_sequence);
}
void Stage::add_generation(std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal,
                           const GenerationLocator& locator) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::IndexRow);
    if (!i.staged.generations.emplace(GenerationKey{owner, lineage, generation_ordinal}, locator).second &&
        !i.staged.duplicate_key) {
        i.staged.duplicate_key = IndexKind::Generation;
    }
}
void Stage::add_child(std::uint64_t owner, RelationSubject parent, std::uint64_t child_run,
                      std::uint64_t relation_segment_sequence) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::IndexRow);
    if (!i.staged.children.insert(ChildKey{owner, parent.ordinal, child_run, relation_segment_sequence}).second &&
        !i.staged.duplicate_key) {
        i.staged.duplicate_key = IndexKind::Child;
    }
}
void Stage::add_segment_edge(const SegmentEdge& edge) {
    if (edge.owner == 0 || edge.src.kind == StreamKind::CoreThread || edge.dst.kind == StreamKind::CoreThread ||
        edge.src.subject == 0 || edge.src.sequence == 0 || edge.dst.subject == 0 || edge.dst.sequence == 0) {
        throw std::invalid_argument("segment edge has invalid owner or endpoint");
    }
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::IndexRow);
    i.staged.edges.insert(edge);
}
void Stage::upsert_shared_blob(const SharedBlobRow& blob) {
    if (blob.owner_ordinal == 0 || blob.digest.size() != 32 || blob.codec != 0 || blob.raw_bytes_len == 0 ||
        !blob.body || blob.body->size() != blob.raw_bytes_len) {
        throw std::invalid_argument("shared_blob row violates schema constraints");
    }
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::IndexRow);
    const SharedBlobKey key{blob.owner_ordinal, blob.digest};
    const auto          existing = i.staged.shared_blobs.find(key);
    if (existing != i.staged.shared_blobs.end()) {
        if (existing->second.raw_bytes_len != blob.raw_bytes_len ||
            existing->second.max_rel_depth != blob.max_rel_depth ||
            *existing->second.body != *blob.body) {
            throw std::invalid_argument("conflicting shared_blob rows staged for same key");
        }
        return;
    }
    i.staged.shared_blobs.emplace(key, blob);
}
void Stage::add_segment_blob_edge(const SegmentBlobEdge& edge) {
    if (edge.owner_ordinal == 0 || edge.src_stream_kind == StreamKind::CoreThread ||
        edge.src_subject_ordinal == 0 || edge.src_sequence == 0 || edge.blob_digest.size() != 32) {
        throw std::invalid_argument("segment_blob_edge violates schema constraints");
    }
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::IndexRow);
    i.staged.segment_blob_edges.insert(edge);
}

namespace {
template <class Move>
void stage_move(std::vector<Move>& moves, std::uint64_t subject, std::optional<RefTuple> expected,
                decltype(Move::next) next, bool has_fence) {
    if (expected && expected->fence.has_value() != has_fence) {
        throw std::invalid_argument(has_fence ? "a run ref's expected tuple has a fence"
                                              : "only a run ref has a fence");
    }
    for (const Move& existing : moves) {
        if (existing.subject == subject) {
            throw std::invalid_argument("a ref takes one move per stage");
        }
    }
    moves.push_back(Move{subject, std::move(expected), std::move(next)});
}
}  // namespace

void Stage::move_run_ref(std::uint64_t run_ordinal, std::optional<RefTuple> expected, RunRef next) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::RefMove);
    stage_move(i.staged.run_moves, run_ordinal, std::move(expected), std::move(next), true);
}
void Stage::move_relation_ref(RelationSubject subject, std::optional<RefTuple> expected, RelationRef next) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::RefMove);
    stage_move(i.staged.relation_moves, subject.ordinal, std::move(expected), std::move(next), false);
}
void Stage::move_lineage_ref(std::uint64_t lineage_ordinal, std::optional<RefTuple> expected, LineageRef next) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::RefMove);
    stage_move(i.staged.lineage_moves, lineage_ordinal, std::move(expected), std::move(next), false);
}

namespace {
void stage_read(std::vector<V3ReadRef>& reads, StreamKind kind, std::uint64_t subject,
                std::optional<RefTuple> expected, bool has_fence) {
    if (expected && expected->fence.has_value() != has_fence) {
        throw std::invalid_argument(has_fence ? "a run ref's expected tuple has a fence" : "only a run ref has a fence");
    }
    reads.push_back(V3ReadRef{kind, subject, std::move(expected)});
}
}  // namespace

void Stage::expect_run_ref(std::uint64_t run_ordinal, std::optional<RefTuple> expected) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::RefMove);
    stage_read(i.staged.read_refs, StreamKind::Run, run_ordinal, std::move(expected), true);
}
void Stage::expect_relation_ref(RelationSubject subject, std::optional<RefTuple> expected) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::RefMove);
    stage_read(i.staged.read_refs, StreamKind::Relation, subject.ordinal, std::move(expected), false);
}
void Stage::expect_lineage_ref(std::uint64_t lineage_ordinal, std::optional<RefTuple> expected) {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    i.st.fault(FaultStep::RefMove);
    stage_read(i.staged.read_refs, StreamKind::Lineage, lineage_ordinal, std::move(expected), false);
}

StageVerdict Stage::check() {
    Impl& i = *impl_;
    i.require_open();
    i.invalidate();
    StageVerdict verdict = i.validate();
    if (!verdict.ok()) {
        return verdict;
    }
    i.prepare();
    i.prepared.version = i.st.version;
    i.checked = true;
    return verdict;
}

void Stage::after_commit(std::shared_ptr<const CommitAction> action) {
    Impl& i = *impl_;
    i.require_open();
    if (action == nullptr) {
        throw std::invalid_argument("a stage takes no null action");
    }
    i.after_commit.push_back(std::move(action));
}

std::uint64_t Stage::layout_serial() const noexcept { return impl_->st.serial; }

bool Stage::commit() noexcept {
    Impl& i = *impl_;
    if (!i.checked || i.committed || i.prepared.version != i.st.version) {
        return false;
    }
    MemoryV3Layout::State& st = i.st;
    Impl::Prepared&        p = i.prepared;

    // Everything below moves, swaps or merges nodes the stage and check() already allocated.
    st.next_owner += i.staged.new_owners.size();
    st.next_run += i.staged.new_runs.size();
    st.next_lineage += i.staged.new_lineages.size();
    st.owners.merge(i.staged.new_owners);
    st.run_keys.merge(i.staged.new_run_keys);
    st.lineage_keys.merge(i.staged.new_lineage_keys);
    st.runs.merge(i.staged.new_runs);
    st.lineages.merge(i.staged.new_lineages);
    for (auto& [row, lineage] : p.lineage_sets) {
        row->lineage = lineage;
    }

    for (auto& [handle, next] : p.stream_updates) {
        *handle = std::move(next);
    }
    st.streams.merge(p.stream_inserts);

    st.effects.merge(i.staged.effects);
    st.capsules.merge(i.staged.capsules);
    st.synthesis.merge(i.staged.synthesis);
    st.generations.merge(i.staged.generations);
    st.children.merge(i.staged.children);
    st.edges.merge(i.staged.edges);
    st.shared_blobs.merge(i.staged.shared_blobs);
    st.segment_blob_edges.merge(i.staged.segment_blob_edges);
    st.gc_states.merge(p.owner_gc_inserts);

    for (auto& [ref, next] : p.run_updates) {
        *ref = std::move(next);
    }
    st.run_refs.merge(p.run_inserts);
    for (auto& [ref, next] : p.relation_updates) {
        *ref = std::move(next);
    }
    st.relation_refs.merge(p.relation_inserts);
    for (auto& [ref, next] : p.lineage_updates) {
        *ref = std::move(next);
    }
    st.lineage_refs.merge(p.lineage_inserts);

    ++st.version;
    i.committed = true;
    i.checked = false;
    for (const auto& action : i.after_commit) {
        action->run();
    }
    i.after_commit.clear();
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// MemoryV3StageAdapter & MemoryV3LayoutAdapter.
// ---------------------------------------------------------------------------------------------------------------------

std::uint64_t MemoryV3StageAdapter::owner_ordinal(std::string_view owner_scope) {
    return stage_->owner_ordinal(owner_scope);
}
std::uint64_t MemoryV3StageAdapter::run_ordinal(std::uint64_t owner, std::string_view run_id) {
    return stage_->run_ordinal(owner, run_id);
}
std::uint64_t MemoryV3StageAdapter::lineage_ordinal(std::uint64_t owner, std::string_view lineage_id) {
    return stage_->lineage_ordinal(owner, lineage_id);
}
RelationSubject MemoryV3StageAdapter::relation_subject(std::uint64_t owner, std::string_view run_id,
                                                       std::optional<std::string_view> logical_run_id) {
    return stage_->relation_subject(owner, run_id, logical_run_id);
}
void MemoryV3StageAdapter::set_run_lineage(std::uint64_t run_ordinal, std::uint64_t lineage_ordinal) {
    stage_->set_run_lineage(run_ordinal, lineage_ordinal);
}
void MemoryV3StageAdapter::append_segment(const SegmentKey& key, Segment segment, SegmentColumns columns) {
    stage_->append_segment(key, std::move(segment), std::move(columns));
}
void MemoryV3StageAdapter::add_effect_id(std::uint64_t owner, std::uint64_t run, std::string_view effect_id_digest,
                                         std::uint64_t run_segment_sequence) {
    stage_->add_effect_id(owner, run, effect_id_digest, run_segment_sequence);
}
void MemoryV3StageAdapter::add_capsule(std::uint64_t owner, std::uint64_t source_run,
                                       std::string_view lineage_head_digest, std::uint64_t run_segment_sequence) {
    stage_->add_capsule(owner, source_run, lineage_head_digest, run_segment_sequence);
}
void MemoryV3StageAdapter::add_synthesis_head(std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest,
                                              std::uint64_t run_segment_sequence) {
    stage_->add_synthesis_head(owner, run, head_id_digest, run_segment_sequence);
}
void MemoryV3StageAdapter::add_generation(std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal,
                                          const GenerationLocator& locator) {
    stage_->add_generation(owner, lineage, generation_ordinal, locator);
}
void MemoryV3StageAdapter::add_child(std::uint64_t owner, RelationSubject parent, std::uint64_t child_run,
                                     std::uint64_t relation_segment_sequence) {
    stage_->add_child(owner, parent, child_run, relation_segment_sequence);
}
void MemoryV3StageAdapter::add_segment_edge(const SegmentEdge& edge) {
    stage_->add_segment_edge(edge);
}
void MemoryV3StageAdapter::upsert_shared_blob(const SharedBlobRow& blob) {
    stage_->upsert_shared_blob(blob);
}
void MemoryV3StageAdapter::add_segment_blob_edge(const SegmentBlobEdge& edge) {
    stage_->add_segment_blob_edge(edge);
}
void MemoryV3StageAdapter::move_run_ref(std::uint64_t run_ordinal, std::optional<RefTuple> expected, RunRef next) {
    stage_->move_run_ref(run_ordinal, std::move(expected), std::move(next));
}
void MemoryV3StageAdapter::move_relation_ref(RelationSubject subject, std::optional<RefTuple> expected,
                                             RelationRef next) {
    stage_->move_relation_ref(subject, std::move(expected), std::move(next));
}
void MemoryV3StageAdapter::move_lineage_ref(std::uint64_t lineage_ordinal, std::optional<RefTuple> expected,
                                            LineageRef next) {
    stage_->move_lineage_ref(lineage_ordinal, std::move(expected), std::move(next));
}
void MemoryV3StageAdapter::expect_run_ref(std::uint64_t run_ordinal, std::optional<RefTuple> expected) {
    stage_->expect_run_ref(run_ordinal, std::move(expected));
}
void MemoryV3StageAdapter::expect_relation_ref(RelationSubject subject, std::optional<RefTuple> expected) {
    stage_->expect_relation_ref(subject, std::move(expected));
}
void MemoryV3StageAdapter::expect_lineage_ref(std::uint64_t lineage_ordinal, std::optional<RefTuple> expected) {
    stage_->expect_lineage_ref(lineage_ordinal, std::move(expected));
}
void MemoryV3StageAdapter::after_commit(std::shared_ptr<const CommitAction> action) {
    stage_->after_commit(std::move(action));
}
std::uint64_t MemoryV3StageAdapter::layout_serial() const noexcept {
    return stage_->layout_serial();
}

std::uint64_t MemoryV3LayoutAdapter::serial() const noexcept {
    return layout_->serial();
}
std::optional<std::uint64_t> MemoryV3LayoutAdapter::local_invalidation_version() const {
    return layout_->data_version();
}
std::optional<std::uint64_t> MemoryV3LayoutAdapter::find_owner(std::string_view owner_scope) const {
    return layout_->find_owner(owner_scope);
}
std::optional<std::uint64_t> MemoryV3LayoutAdapter::find_run(std::uint64_t owner, std::string_view run_id) const {
    return layout_->find_run(owner, run_id);
}
std::optional<std::uint64_t> MemoryV3LayoutAdapter::find_lineage(std::uint64_t owner,
                                                                 std::string_view lineage_id) const {
    return layout_->find_lineage(owner, lineage_id);
}
std::optional<std::uint64_t> MemoryV3LayoutAdapter::run_owner(std::uint64_t run_ordinal) const {
    return layout_->run_owner(run_ordinal);
}
std::optional<std::uint64_t> MemoryV3LayoutAdapter::lineage_owner(std::uint64_t lineage_ordinal) const {
    return layout_->lineage_owner(lineage_ordinal);
}
std::optional<std::uint64_t> MemoryV3LayoutAdapter::run_lineage(std::uint64_t run_ordinal) const {
    return layout_->run_lineage(run_ordinal);
}
bool MemoryV3LayoutAdapter::has_owner(std::uint64_t owner_ordinal) const {
    return layout_->has_owner(owner_ordinal);
}
std::uint64_t MemoryV3LayoutAdapter::next_ordinal(OrdinalSpace space) const {
    return layout_->next_ordinal(space);
}
std::optional<RunRef> MemoryV3LayoutAdapter::run_ref(std::uint64_t run_ordinal) const {
    return layout_->run_ref(run_ordinal);
}
std::optional<RelationRef> MemoryV3LayoutAdapter::relation_ref(RelationSubject subject) const {
    return layout_->relation_ref(subject);
}
std::optional<LineageRef> MemoryV3LayoutAdapter::lineage_ref(std::uint64_t lineage_ordinal) const {
    return layout_->lineage_ref(lineage_ordinal);
}
std::optional<std::uint64_t> MemoryV3LayoutAdapter::effect_id_segment(std::uint64_t owner, std::uint64_t run,
                                                                      std::string_view effect_id_digest) const {
    return layout_->effect_id_segment(owner, run, effect_id_digest);
}
std::optional<std::uint64_t> MemoryV3LayoutAdapter::capsule_segment(std::uint64_t owner, std::uint64_t source_run,
                                                                    std::string_view lineage_head_digest) const {
    return layout_->capsule_segment(owner, source_run, lineage_head_digest);
}
std::optional<std::uint64_t> MemoryV3LayoutAdapter::synthesis_head_segment(std::uint64_t owner, std::uint64_t run,
                                                                           std::string_view head_id_digest) const {
    return layout_->synthesis_head_segment(owner, run, head_id_digest);
}
std::optional<GenerationLocator> MemoryV3LayoutAdapter::generation(std::uint64_t owner, std::uint64_t lineage,
                                                                   std::uint64_t generation_ordinal) const {
    return layout_->generation(owner, lineage, generation_ordinal);
}
std::optional<std::uint64_t> MemoryV3LayoutAdapter::child_segment(std::uint64_t owner, RelationSubject parent,
                                                                  std::uint64_t child_run) const {
    return layout_->child_segment(owner, parent, child_run);
}
bool MemoryV3LayoutAdapter::has_child_row(std::uint64_t owner, RelationSubject parent, std::uint64_t child_run,
                                          std::uint64_t relation_segment_sequence) const {
    return layout_->has_child_row(owner, parent, child_run, relation_segment_sequence);
}
std::vector<std::pair<std::uint64_t, std::uint64_t>> MemoryV3LayoutAdapter::children_of(std::uint64_t owner,
                                                                                        RelationSubject parent) const {
    return layout_->children_of(owner, parent);
}
std::optional<StoredSegmentColumns> MemoryV3LayoutAdapter::segment_columns(const SegmentKey& key) const {
    const auto record = layout_->stream(key.kind, key.subject).at(key.sequence);
    if (!record) return std::nullopt;
    return StoredSegmentColumns{record->child_run_ordinal, record->generation_ordinal};
}
std::optional<std::uint64_t> V3LayoutSource::first_sequence(StreamKind kind, std::uint64_t subject) const {
    return head_sequence(kind, subject).has_value() ? std::optional<std::uint64_t>(1) : std::nullopt;
}
std::optional<std::uint64_t> MemoryV3LayoutAdapter::first_sequence(StreamKind kind, std::uint64_t subject) const {
    return layout_->first_sequence(kind, subject);
}
std::optional<std::uint64_t> MemoryV3LayoutAdapter::head_sequence(StreamKind kind, std::uint64_t subject) const {
    return layout_->head_sequence(kind, subject);
}
std::optional<StreamHead> MemoryV3LayoutAdapter::head(StreamKind kind, std::uint64_t subject) const {
    return layout_->head(kind, subject);
}
std::unique_ptr<record_v3::SegmentSource> MemoryV3LayoutAdapter::open_write_source(
    std::span<const StreamId> streams) const {
    std::vector<StreamId> list(streams.begin(), streams.end());
    return std::make_unique<StreamSnapshotSource>(layout_->capture(list));
}
std::unique_ptr<record_v3::SegmentSource> V3LayoutSource::open_replay_source(StreamId stream) const {
    return open_write_source(std::span<const StreamId>(&stream, 1));
}
std::unique_ptr<record_v3::SegmentSource> MemoryV3LayoutAdapter::open_point_read_source(
    const SegmentKey& target) const {
    return std::make_unique<StreamSnapshotSource>(layout_->capture_point_read(target));
}
std::unique_ptr<record_v3::SegmentSource> MemoryV3LayoutAdapter::open_replay_source(StreamId stream) const {
    return std::make_unique<StreamSnapshotSource>(layout_->capture({stream}));
}
std::optional<SharedBlobRow> MemoryV3LayoutAdapter::find_shared_blob(std::uint64_t    owner_ordinal,
                                                                     std::string_view digest) const {
    return layout_->find_shared_blob(owner_ordinal, digest);
}
bool MemoryV3LayoutAdapter::has_segment_blob_edge(std::uint64_t    owner_ordinal,
                                                  StreamKind       src_stream_kind,
                                                  std::uint64_t    src_subject_ordinal,
                                                  std::uint64_t    src_sequence,
                                                  std::string_view blob_digest) const {
    return layout_->has_segment_blob_edge(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence,
                                          blob_digest);
}

// ---------------------------------------------------------------------------------------------------------------------
// Garbage collection: shared whole-frame / incoming-edge reachability + in-memory durable-fence GC.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

struct GcFrameKey {
    StreamKind    kind        = StreamKind::Run;
    std::uint64_t subject     = 0;
    std::uint64_t frame_start = 0;

    auto operator<=>(const GcFrameKey&) const = default;
};

struct GcGraphIndex {
    std::map<SegmentKey, std::size_t>         key_to_idx;
    std::map<GcFrameKey, std::vector<std::size_t>> frames;
    std::vector<std::vector<std::size_t>>     outgoing;
};

GcGraphIndex build_gc_graph_index(std::span<const GcSegmentSnapshot>      segments,
                                  const std::set<SegmentEdge, V3KeyLess>& edges) {
    GcGraphIndex idx;
    idx.outgoing.resize(segments.size());
    for (std::size_t i = 0; i < segments.size(); ++i) {
        const SegmentKey& key = segments[i].key;
        idx.key_to_idx.emplace(key, i);
        idx.frames[GcFrameKey{key.kind, key.subject, segments[i].frame_start}].push_back(i);
    }
    for (const SegmentEdge& edge : edges) {
        const auto s_it = idx.key_to_idx.find(edge.src);
        const auto d_it = idx.key_to_idx.find(edge.dst);
        if (s_it != idx.key_to_idx.end() && d_it != idx.key_to_idx.end()) {
            idx.outgoing[s_it->second].push_back(d_it->second);
        }
    }
    for (std::size_t i = 0; i < segments.size(); ++i) {
        for (const TransactionPeer& peer : segments[i].peers) {
            const auto p_it = idx.key_to_idx.find(SegmentKey{peer.kind, peer.subject, peer.sequence});
            if (p_it != idx.key_to_idx.end()) {
                idx.outgoing[i].push_back(p_it->second);
            }
        }
    }
    return idx;
}

std::optional<std::uint64_t> decode_frame_start_or_null(const SegmentKey& key, std::string_view header_bytes) {
    try {
        const record_v3::SegmentHeader hdr = record_v3::decode_segment_header(header_bytes);
        return hdr.index_in_frame < key.sequence ? (key.sequence - hdr.index_in_frame) : key.sequence;
    } catch (...) {
        return std::nullopt;
    }
}

}  // namespace

GcReachabilityResult compute_gc_reachability(std::span<const GcSegmentSnapshot>      segments,
                                             const std::set<SegmentEdge, V3KeyLess>& edges,
                                             std::span<const SegmentKey>             live_roots,
                                             const std::set<SegmentKey>&             quarantined) {
    GcReachabilityResult result;
    if (segments.empty()) {
        return result;
    }
    const GcGraphIndex   graph = build_gc_graph_index(segments, edges);
    std::vector<bool>    visited(segments.size(), false);
    std::vector<std::size_t> queue;
    const auto               enqueue = [&](std::size_t i) {
        if (!visited[i]) {
            visited[i] = true;
            queue.push_back(i);
        }
    };
    for (const SegmentKey& root : live_roots) {
        if (const auto it = graph.key_to_idx.find(root); it != graph.key_to_idx.end()) {
            enqueue(it->second);
        }
    }
    for (const SegmentKey& q : quarantined) {
        if (const auto it = graph.key_to_idx.find(q); it != graph.key_to_idx.end()) {
            enqueue(it->second);
        }
    }
    for (std::size_t head = 0; head < queue.size(); ++head) {
        const std::size_t cur = queue[head];
        const SegmentKey& ck  = segments[cur].key;
        if (const auto f_it = graph.frames.find(GcFrameKey{ck.kind, ck.subject, segments[cur].frame_start});
            f_it != graph.frames.end()) {
            for (const std::size_t m : f_it->second) {
                enqueue(m);
            }
        }
        for (const std::size_t nbr : graph.outgoing[cur]) {
            enqueue(nbr);
        }
    }
    for (std::size_t i = 0; i < segments.size(); ++i) {
        result.durable.insert(segments[i].key);
        if (visited[i]) {
            result.live_reach.insert(segments[i].key);
        }
    }
    return result;
}

std::vector<SegmentKey> compute_safe_gc_victims(std::span<const GcSegmentSnapshot>      segments,
                                                const std::set<SegmentEdge, V3KeyLess>& edges,
                                                const GcReachabilityResult&             live,
                                                const std::set<SegmentKey>&             candidates) {
    if (segments.empty() || candidates.empty()) {
        return {};
    }
    const GcGraphIndex graph = build_gc_graph_index(segments, edges);
    std::vector<bool>  in_victim(segments.size(), false);
    for (std::size_t i = 0; i < segments.size(); ++i) {
        const SegmentKey& key = segments[i].key;
        if (candidates.count(key) != 0 && live.live_reach.count(key) == 0) {
            in_victim[i] = true;
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (const auto& [fk, members] : graph.frames) {
            (void)fk;
            bool any_victim = false;
            bool any_live   = false;
            for (const std::size_t m : members) {
                any_victim = any_victim || in_victim[m];
                any_live   = any_live || !in_victim[m];
            }
            if (any_victim && any_live) {
                for (const std::size_t m : members) {
                    if (in_victim[m]) {
                        in_victim[m] = false;
                        changed      = true;
                    }
                }
            }
        }
        for (std::size_t u = 0; u < segments.size(); ++u) {
            if (in_victim[u]) {
                continue;
            }
            for (const std::size_t dst : graph.outgoing[u]) {
                if (in_victim[dst]) {
                    in_victim[dst] = false;
                    changed        = true;
                }
            }
        }
    }
    std::vector<SegmentKey> victims;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        if (in_victim[i]) {
            victims.push_back(segments[i].key);
        }
    }
    return victims;
}

std::optional<GcState> MemoryV3Layout::gc_state(std::uint64_t owner) const {
    const auto it = state_->gc_states.find(owner);
    return it == state_->gc_states.end() ? std::nullopt : std::optional<GcState>(it->second);
}

std::vector<SegmentKey> MemoryV3Layout::owner_run_segments(std::uint64_t owner) const {
    std::vector<SegmentKey> out;
    if (!has_owner(owner)) return out;
    for (const auto& [id, handle] : state_->streams) {
        if (id.kind != StreamKind::Run || run_owner(id.subject) != std::optional(owner) || handle.empty()) continue;
        for (std::uint64_t seq = handle.first_sequence(); seq <= handle.length(); ++seq) {
            if (handle.at(seq) != nullptr) {
                out.push_back(SegmentKey{StreamKind::Run, id.subject, seq});
            }
        }
    }
    return out;
}

void MemoryV3Layout::set_gc_edges_checked_for_testing(std::uint64_t owner, bool checked) {
    GcState& gs      = state_->gc_states[owner];
    gs.edges_checked = checked;
    ++state_->version;
}

std::optional<SharedBlobRow> MemoryV3Layout::find_shared_blob(std::uint64_t    owner_ordinal,
                                                              std::string_view digest) const {
    const auto it = state_->shared_blobs.find(SharedBlobKey{owner_ordinal, std::string(digest)});
    if (it == state_->shared_blobs.end()) {
        return std::nullopt;
    }
    return it->second;
}

bool MemoryV3Layout::has_segment_blob_edge(std::uint64_t    owner_ordinal,
                                           StreamKind       src_stream_kind,
                                           std::uint64_t    src_subject_ordinal,
                                           std::uint64_t    src_sequence,
                                           std::string_view blob_digest) const {
    return state_->segment_blob_edges.find(SegmentBlobEdge{owner_ordinal, src_stream_kind, src_subject_ordinal,
                                                           src_sequence, std::string(blob_digest)}) !=
           state_->segment_blob_edges.end();
}

std::vector<SharedBlobRow> MemoryV3Layout::shared_blobs_for_testing(std::uint64_t owner_ordinal) const {
    std::vector<SharedBlobRow> out;
    for (auto it = state_->shared_blobs.lower_bound(SharedBlobKey{owner_ordinal, ""});
         it != state_->shared_blobs.end() && it->first.owner_ordinal == owner_ordinal; ++it) {
        out.push_back(it->second);
    }
    return out;
}

std::vector<SegmentBlobEdge> MemoryV3Layout::segment_blob_edges_for_testing(std::uint64_t owner_ordinal) const {
    std::vector<SegmentBlobEdge> out;
    for (auto it = state_->segment_blob_edges.lower_bound(SegmentBlobEdge{owner_ordinal, StreamKind::Run, 0, 0, ""});
         it != state_->segment_blob_edges.end() && it->owner_ordinal == owner_ordinal; ++it) {
        out.push_back(*it);
    }
    return out;
}

void MemoryV3Layout::tamper_shared_blob_body_for_testing(std::uint64_t    owner_ordinal,
                                                          std::string_view digest,
                                                          std::string      new_body) {
    const auto it = state_->shared_blobs.find(SharedBlobKey{owner_ordinal, std::string(digest)});
    if (it == state_->shared_blobs.end()) {
        return;
    }
    it->second.raw_bytes_len = new_body.size();
    it->second.body          = std::make_shared<const std::string>(std::move(new_body));
    ++state_->version;
    state_->invalidation_version.fetch_add(1, std::memory_order_acq_rel);
}

void MemoryV3Layout::erase_segment_blob_edge_for_testing(const SegmentBlobEdge& edge) {
    state_->segment_blob_edges.erase(edge);
    ++state_->version;
    state_->invalidation_version.fetch_add(1, std::memory_order_acq_rel);
}

void MemoryV3Layout::clear_edges_for_testing(std::uint64_t owner) {
    for (auto it = state_->edges.begin(); it != state_->edges.end();) {
        if (it->owner == owner) {
            it = state_->edges.erase(it);
        } else {
            ++it;
        }
    }
    ++state_->version;
}

ProgramTransitionGcResult MemoryV3Layout::collect_garbage(std::uint64_t                     owner,
                                                          const ProgramTransitionGcOptions& options,
                                                          const MemoryV3GcHooks&            hooks) {
    ProgramTransitionGcResult result;
    if (!has_owner(owner)) {
        result.status = ProgramTransitionGcStatus::NothingToCollect;
        return result;
    }

    const auto current_epoch = [&]() -> std::uint64_t {
        const auto it = state_->gc_states.find(owner);
        return it == state_->gc_states.end() ? 0 : it->second.gc_epoch;
    };
    const auto owner_of_stream = [&](const StreamId& id) -> std::optional<std::uint64_t> {
        return id.kind == StreamKind::Lineage ? lineage_owner(id.subject) : run_owner(id.subject);
    };
    const auto owner_has_live_v2 = [&]() -> bool {
        if (hooks.live_v2_writer_override) {
            return true;
        }
        for (const auto& [r_ord, rr] : state_->run_refs) {
            if (rr.from_v2 && run_owner(r_ord) == std::optional(owner)) return true;
        }
        for (const auto& [l_ord, lr] : state_->lineage_refs) {
            if (lr.from_v2 && lineage_owner(l_ord) == std::optional(owner)) return true;
        }
        for (const auto& [p_ord, rl] : state_->relation_refs) {
            if (rl.from_v2 && run_owner(p_ord) == std::optional(owner)) return true;
        }
        return false;
    };

    if (owner_has_live_v2()) {
        result.status   = ProgramTransitionGcStatus::BlockedByLegacyWriter;
        result.gc_epoch = current_epoch();
        result.detail   = "GC blocked by live v2 writer or unpromoted from_v2 stream";
        return result;
    }

    const auto gs_it = state_->gc_states.find(owner);
    if (gs_it == state_->gc_states.end() || !gs_it->second.edges_checked) {
        if (!options.backfill_missing_edges) {
            result.status   = ProgramTransitionGcStatus::BlockedByUncheckedEdges;
            result.gc_epoch = current_epoch();
            result.detail   = "GC blocked until owner segment edges are checked or backfilled";
            return result;
        }
        std::set<SegmentKey>                 dur_set;
        std::map<std::uint64_t, std::uint64_t> max_run_seq;
        std::set<SegmentEdge, KeyLess>       pending_edges;
        bool                                 has_run_segments = false;
        for (const auto& [id, handle] : state_->streams) {
            if (owner_of_stream(id) != std::optional(owner) || handle.empty()) continue;
            for (std::uint64_t seq = handle.first_sequence(); seq <= handle.length(); ++seq) {
                if (handle.at(seq) != nullptr) {
                    dur_set.insert(SegmentKey{id.kind, id.subject, seq});
                    if (id.kind == StreamKind::Run) {
                        has_run_segments = true;
                        auto& m          = max_run_seq[id.subject];
                        m                = std::max(m, seq);
                    }
                }
            }
        }
        bool header_corrupt = false;
        for (const auto& [id, handle] : state_->streams) {
            if (owner_of_stream(id) != std::optional(owner) || handle.empty()) continue;
            std::optional<std::uint64_t> first_surviving;
            for (std::uint64_t seq = handle.first_sequence(); seq <= handle.length(); ++seq) {
                const auto rec = handle.at(seq);
                if (rec == nullptr) continue;
                if (!first_surviving) first_surviving = seq;
                const SegmentKey key{id.kind, id.subject, seq};
                try {
                    const record_v3::SegmentHeader hdr = record_v3::decode_segment_header(rec->segment.header);
                    if (hdr.index_in_frame > 0 && seq > 1) {
                        const SegmentKey prev{id.kind, id.subject, seq - 1};
                        if (dur_set.count(prev) != 0) {
                            pending_edges.insert(SegmentEdge{owner, key, prev, EdgeKind::FramePrefix});
                        }
                    } else if (hdr.index_in_frame == 0 && first_surviving && seq > *first_surviving) {
                        const SegmentKey root{id.kind, id.subject, *first_surviving};
                        pending_edges.insert(SegmentEdge{owner, key, root, EdgeKind::FramePrefix});
                    }
                } catch (...) {
                    header_corrupt = true;
                    break;
                }
                for (const TransactionPeer& peer : rec->peers) {
                    const SegmentKey peer_key{peer.kind, peer.subject, peer.sequence};
                    if (peer_key != key && dur_set.count(peer_key) != 0) {
                        pending_edges.insert(SegmentEdge{owner, key, peer_key, EdgeKind::TransactionPeer});
                    }
                }
            }
            if (header_corrupt) break;
        }
        if (header_corrupt) {
            result.status   = ProgramTransitionGcStatus::BlockedByUncheckedEdges;
            result.gc_epoch = current_epoch();
            result.detail   = "GC blocked: corrupt segment header prevented edge backfill";
            return result;
        }
        const auto try_add_cross = [&](const SegmentKey& src, const SegmentKey& dst) {
            if (src != dst && dur_set.count(src) != 0 && dur_set.count(dst) != 0) {
                pending_edges.insert(SegmentEdge{owner, src, dst, EdgeKind::CrossTxRef});
            }
        };
        const auto resolve_run_seq = [&](std::uint64_t run_ord) -> std::optional<std::uint64_t> {
            if (const auto it = state_->run_refs.find(run_ord); it != state_->run_refs.end()) {
                return it->second.sequence;
            }
            if (const auto it = max_run_seq.find(run_ord); it != max_run_seq.end()) {
                return it->second;
            }
            return std::nullopt;
        };
        for (const auto& [gkey, loc] : state_->generations) {
            if (gkey.owner != owner || gkey.generation <= 1) continue;
            const auto prev_it =
                state_->generations.find(GenerationKey{owner, gkey.lineage, gkey.generation - 1});
            if (prev_it == state_->generations.end()) continue;
            const SegmentKey cur_lin{StreamKind::Lineage, gkey.lineage, loc.lineage_segment_sequence};
            const SegmentKey cur_run{StreamKind::Run, loc.run_ordinal, loc.run_segment_sequence};
            const SegmentKey prev_lin{StreamKind::Lineage, gkey.lineage, prev_it->second.lineage_segment_sequence};
            const SegmentKey prev_run{StreamKind::Run, prev_it->second.run_ordinal,
                                      prev_it->second.run_segment_sequence};
            try_add_cross(cur_lin, prev_lin);
            try_add_cross(cur_run, prev_lin);
            try_add_cross(cur_run, prev_run);
        }
        for (const ChildKey& c : state_->children) {
            if (c.owner != owner) continue;
            const SegmentKey rel_key{StreamKind::Relation, c.parent, c.sequence};
            if (const auto pseq = resolve_run_seq(c.parent)) {
                try_add_cross(rel_key, SegmentKey{StreamKind::Run, c.parent, *pseq});
            }
            if (const auto cseq = resolve_run_seq(c.child)) {
                try_add_cross(rel_key, SegmentKey{StreamKind::Run, c.child, *cseq});
            }
        }
        if (has_run_segments) {
            if (!hooks.extract_run_cross_edges) {
                result.status   = ProgramTransitionGcStatus::BlockedByUncheckedEdges;
                result.gc_epoch = current_epoch();
                result.detail =
                    "GC blocked: run-segment edge backfill requires a codec extractor (use collect_v3_memory_garbage)";
                return result;
            }
            std::vector<SegmentEdge> extracted;
            bool                     ok = false;
            try {
                ok = hooks.extract_run_cross_edges(owner, extracted);
            } catch (...) {
                ok = false;
            }
            if (!ok) {
                result.status   = ProgramTransitionGcStatus::BlockedByUncheckedEdges;
                result.gc_epoch = current_epoch();
                result.detail   = "GC blocked: run-segment edge extraction failed during backfill";
                return result;
            }
            for (const SegmentEdge& edge : extracted) {
                if (edge.owner == owner && edge.src != edge.dst && dur_set.count(edge.src) != 0 &&
                    dur_set.count(edge.dst) != 0) {
                    pending_edges.insert(edge);
                }
            }
        }
        for (const SegmentEdge& edge : pending_edges) {
            if (state_->edges.insert(edge).second) {
                ++result.backfilled_edges;
            }
        }
        state_->gc_states[owner].edges_checked = true;
        ++state_->version;
    }

    // Apply requested stream retirements under Tx 1 semantics.
    bool retired_any = false;
    for (const std::string& rid : options.retire_run_ids) {
        const auto r_ord = find_run(owner, rid);
        if (!r_ord) continue;
        retired_any = true;
        state_->run_refs.erase(*r_ord);
        for (auto* map_ptr : {&state_->effects, &state_->capsules, &state_->synthesis}) {
            for (auto it = map_ptr->begin(); it != map_ptr->end();) {
                if (it->first.owner == owner && it->first.run == *r_ord) {
                    it = map_ptr->erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
    for (const std::string& lid : options.retire_lineage_ids) {
        const auto l_ord = find_lineage(owner, lid);
        if (!l_ord) continue;
        retired_any = true;
        state_->lineage_refs.erase(*l_ord);
        for (auto it = state_->generations.begin(); it != state_->generations.end();) {
            if (it->first.owner == owner && it->first.lineage == *l_ord) {
                it = state_->generations.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const std::string& pid : options.retire_relation_parent_run_ids) {
        const auto p_ord = find_run(owner, pid);
        if (!p_ord) continue;
        retired_any = true;
        state_->relation_refs.erase(*p_ord);
        for (auto it = state_->children.begin(); it != state_->children.end();) {
            if (it->owner == owner && it->parent == *p_ord) {
                it = state_->children.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (retired_any) {
        ++state_->version;
        state_->invalidation_version.fetch_add(1, std::memory_order_acq_rel);
    }

    const std::uint64_t my_epoch = ++state_->gc_states[owner].gc_epoch;
    ++state_->version;
    if (hooks.after_fence_before_mark) {
        hooks.after_fence_before_mark(my_epoch);
    }

    struct OwnerSnapshot {
        std::vector<GcSegmentSnapshot> segments;
        std::set<SegmentEdge, V3KeyLess> edges;
        std::vector<SegmentKey>        live_roots;
    };
    const auto snapshot_owner = [&]() -> OwnerSnapshot {
        OwnerSnapshot snap;
        for (const auto& [id, handle] : state_->streams) {
            if (owner_of_stream(id) != std::optional(owner) || handle.empty()) continue;
            std::optional<std::uint64_t> run_seq_limit;
            std::optional<std::uint64_t> lin_seq_limit;
            std::optional<std::uint64_t> rel_seq_limit;
            if (id.kind == StreamKind::Run) {
                if (const auto rr = run_ref(id.subject)) {
                    run_seq_limit = rr->sequence;
                    if (rr->lease_segment_sequence) {
                        snap.live_roots.push_back(SegmentKey{StreamKind::Run, id.subject, *rr->lease_segment_sequence});
                    }
                    if (rr->latest_command_sequence) {
                        snap.live_roots.push_back(SegmentKey{StreamKind::Run, id.subject, *rr->latest_command_sequence});
                    }
                }
            } else if (id.kind == StreamKind::Lineage) {
                if (const auto lr = lineage_ref(id.subject)) lin_seq_limit = lr->sequence;
            } else if (id.kind == StreamKind::Relation) {
                if (const auto rel = relation_ref(RelationSubject{id.subject})) rel_seq_limit = rel->sequence;
            }
            for (std::uint64_t seq = handle.first_sequence(); seq <= handle.length(); ++seq) {
                const auto rec = handle.at(seq);
                if (!rec) continue;
                const SegmentKey key{id.kind, id.subject, seq};
                const auto       frame_start = decode_frame_start_or_null(key, rec->segment.header);
                if (!frame_start) {
                    snap.live_roots.push_back(key);
                }
                snap.segments.push_back(GcSegmentSnapshot{key, frame_start.value_or(seq), rec->peers});
                const std::optional<std::uint64_t> limit =
                    id.kind == StreamKind::Run ? run_seq_limit
                    : id.kind == StreamKind::Lineage ? lin_seq_limit
                                                     : rel_seq_limit;
                if (limit && seq <= *limit) {
                    snap.live_roots.push_back(key);
                }
            }
        }
        for (const SegmentEdge& edge : state_->edges) {
            if (edge.owner == owner) {
                snap.edges.insert(edge);
            }
        }
        for (const auto& [k, seq] : state_->effects) {
            if (k.owner == owner) snap.live_roots.push_back(SegmentKey{StreamKind::Run, k.run, seq});
        }
        for (const auto& [k, seq] : state_->capsules) {
            if (k.owner == owner) snap.live_roots.push_back(SegmentKey{StreamKind::Run, k.run, seq});
        }
        for (const auto& [k, seq] : state_->synthesis) {
            if (k.owner == owner) snap.live_roots.push_back(SegmentKey{StreamKind::Run, k.run, seq});
        }
        for (const auto& [k, loc] : state_->generations) {
            if (k.owner == owner) {
                snap.live_roots.push_back(SegmentKey{StreamKind::Lineage, k.lineage, loc.lineage_segment_sequence});
                snap.live_roots.push_back(SegmentKey{StreamKind::Run, loc.run_ordinal, loc.run_segment_sequence});
            }
        }
        for (const ChildKey& ck : state_->children) {
            if (ck.owner == owner) {
                snap.live_roots.push_back(SegmentKey{StreamKind::Relation, ck.parent, ck.sequence});
            }
        }
        return snap;
    };

    const OwnerSnapshot        mark_snap = snapshot_owner();
    const GcReachabilityResult mark_reach =
        compute_gc_reachability(mark_snap.segments, mark_snap.edges, mark_snap.live_roots, hooks.quarantined_segments);
    std::set<SegmentKey> snap_unreach;
    for (const SegmentKey& k : mark_reach.durable) {
        if (mark_reach.live_reach.count(k) == 0) {
            snap_unreach.insert(k);
        }
    }
    if (hooks.after_mark_before_sweep) {
        hooks.after_mark_before_sweep(my_epoch);
    }

    if (owner_has_live_v2()) {
        result.status   = ProgramTransitionGcStatus::BlockedByLegacyWriter;
        result.gc_epoch = current_epoch();
        result.detail   = "GC blocked by live v2 writer at sweep";
        return result;
    }
    const auto sweep_gs = state_->gc_states.find(owner);
    if (sweep_gs == state_->gc_states.end() || !sweep_gs->second.edges_checked || sweep_gs->second.gc_epoch != my_epoch) {
        result.status   = ProgramTransitionGcStatus::RetryableConflict;
        result.gc_epoch = current_epoch();
        result.detail   = "GC epoch or edge state changed between mark and sweep";
        return result;
    }

    const OwnerSnapshot sweep_snap = snapshot_owner();
    std::set<SegmentKey> cands;
    for (const auto& seg : sweep_snap.segments) {
        if (snap_unreach.count(seg.key) != 0) {
            cands.insert(seg.key);
        }
    }
    if (cands.empty()) {
        result.status   = ProgramTransitionGcStatus::NothingToCollect;
        result.gc_epoch = my_epoch;
        return result;
    }

    const GcReachabilityResult sweep_reach = compute_gc_reachability(
        sweep_snap.segments, sweep_snap.edges, sweep_snap.live_roots, hooks.quarantined_segments);
    const std::vector<SegmentKey> victims =
        compute_safe_gc_victims(sweep_snap.segments, sweep_snap.edges, sweep_reach, cands);
    if (victims.empty()) {
        result.status                 = ProgramTransitionGcStatus::RetryableConflict;
        result.gc_epoch               = my_epoch;
        result.mark_to_sweep_conflicts = 1;
        result.detail                 = "candidate segments became reachable or framed with live segments before sweep";
        return result;
    }

    const std::set<SegmentKey> victim_set(victims.begin(), victims.end());
    for (auto it = state_->edges.begin(); it != state_->edges.end();) {
        if (it->owner == owner && victim_set.count(it->src) != 0) {
            it = state_->edges.erase(it);
            ++result.deleted_edges;
        } else {
            ++it;
        }
    }

    std::set<StreamId> affected_streams;
    for (const SegmentKey& vk : victims) {
        affected_streams.insert(StreamId{vk.kind, vk.subject});
        switch (vk.kind) {
            case StreamKind::Run: ++result.deleted_run_segments; break;
            case StreamKind::Lineage: ++result.deleted_lineage_segments; break;
            case StreamKind::Relation: ++result.deleted_relation_segments; break;
            case StreamKind::CoreThread: break;
        }
    }
    for (const StreamId& sid : affected_streams) {
        const auto s_it = state_->streams.find(sid);
        if (s_it == state_->streams.end()) continue;
        std::vector<std::pair<std::uint64_t, std::shared_ptr<const SegmentRecord>>> surviving;
        if (!s_it->second.empty()) {
            for (std::uint64_t seq = s_it->second.first_sequence(); seq <= s_it->second.length(); ++seq) {
                if (victim_set.count(SegmentKey{sid.kind, sid.subject, seq}) != 0) continue;
                if (auto rec = s_it->second.at(seq)) {
                    surviving.emplace_back(seq, std::move(rec));
                }
            }
        }
        if (surviving.empty()) {
            state_->streams.erase(s_it);
        } else {
            s_it->second = StreamHandle::from_surviving(surviving, state_->options.chunk_segments);
        }
    }
    for (auto it = state_->segment_blob_edges.lower_bound(SegmentBlobEdge{owner, StreamKind::Run, 0, 0, ""});
         it != state_->segment_blob_edges.end() && it->owner_ordinal == owner;) {
        if (victim_set.count(SegmentKey{it->src_stream_kind, it->src_subject_ordinal, it->src_sequence}) != 0) {
            it = state_->segment_blob_edges.erase(it);
        } else {
            ++it;
        }
    }
    std::set<std::string> live_blob_digests;
    for (auto it = state_->segment_blob_edges.lower_bound(SegmentBlobEdge{owner, StreamKind::Run, 0, 0, ""});
         it != state_->segment_blob_edges.end() && it->owner_ordinal == owner; ++it) {
        live_blob_digests.insert(it->blob_digest);
    }
    for (auto it = state_->shared_blobs.lower_bound(SharedBlobKey{owner, ""});
         it != state_->shared_blobs.end() && it->first.owner_ordinal == owner;) {
        if (live_blob_digests.count(it->first.digest) == 0) {
            it = state_->shared_blobs.erase(it);
        } else {
            ++it;
        }
    }
    ++state_->version;
    state_->invalidation_version.fetch_add(1, std::memory_order_acq_rel);
    result.status   = ProgramTransitionGcStatus::Collected;
    result.gc_epoch = my_epoch;
    return result;
}

}  // namespace neograph::program::detail::memory_v3
