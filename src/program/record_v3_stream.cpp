#include "record_v3_stream.h"

#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
#include "record_v3_codec.h"
#include "record_v3_dictionary.h"
#endif

#include <algorithm>
#include <deque>
#include <iterator>
#include <limits>
#include <map>
#include <new>
#include <stdexcept>
#include <set>
#include <string_view>
#include <utility>

namespace neograph::program::detail::record_v3 {

bool sequence_has_successor(std::uint64_t sequence) noexcept {
    return sequence != std::numeric_limits<std::uint64_t>::max();
}

namespace {

[[noreturn]] void fail(RecordV3ErrorCode code, std::string_view detail) {
    std::string message(to_string(code));
    message.append(": ");
    message.append(detail);
    throw RecordV3Error(code, message);
}

/// What a refused fetch is called: a segment the source does not hold, and a segment held under another key.
struct FetchRole {
    RecordV3ErrorCode absent;
    RecordV3ErrorCode mismatch;
    std::string_view  what;
};

constexpr FetchRole kTargetRole{RecordV3ErrorCode::MissingReference, RecordV3ErrorCode::BadScope,
                                "the segment is not held"};
constexpr FetchRole kPeerRole{RecordV3ErrorCode::MissingReference, RecordV3ErrorCode::BadPeers,
                              "a segment the peers column names is not held"};
constexpr FetchRole kChainRole{RecordV3ErrorCode::FrameBroken, RecordV3ErrorCode::BadScope,
                               "a segment of the frame or the stream's first segment is not held"};

/// One round trip: the answers to `keys`, each checked against the key it was asked for.
std::vector<StoredSegment> fetch_all(SegmentSource& source, std::span<const SegmentKey> keys, const FetchRole& role) {
    if (keys.empty()) {
        return {};
    }
    std::vector<std::optional<StoredSegment>> answers = source.fetch(keys);
    if (answers.size() != keys.size()) {
        fail(RecordV3ErrorCode::BadScope, "the source answered another number of segments than it was asked for");
    }
    std::vector<StoredSegment> out;
    out.reserve(answers.size());
    for (std::size_t i = 0; i < answers.size(); ++i) {
        if (!answers[i].has_value()) {
            fail(role.absent, role.what);
        }
        if (answers[i]->key != keys[i]) {
            fail(role.mismatch, "the segment is stored under another key than the one asked for");
        }
        out.push_back(std::move(*answers[i]));
    }
    return out;
}

bool is_streamed(const CodecProfile& profile, const ContainerRules& rules) {
    return codec_construction(profile.codec_id, rules) == CodecConstruction::StreamedZstd;
}

/// The sequence of the segment that starts the frame of the segment at `key`, from its header: FrameBroken when the
/// sequence has no successor, BadFramePosition when the index is not below the restart frame size the profile declares
/// (every construction declares one; BadProfile when the profile has none), when it is above the sequence, and when the
/// frame would start before `first_sequence`. Nothing but the header and the profile is read.
std::uint64_t frame_position(const SegmentKey& key, const SegmentHeader& header, const CodecProfile& profile,
                             std::uint64_t first_sequence = 1) {
    if (first_sequence == 0) {
        fail(RecordV3ErrorCode::BadFramePosition, "a stream cannot start at sequence 0");
    }
    if (!sequence_has_successor(key.sequence)) {
        fail(RecordV3ErrorCode::FrameBroken, "the segment's sequence has no successor");
    }
    if (!profile.restart_frame_k.has_value()) {
        fail(RecordV3ErrorCode::BadProfile, "the profile declares no restart frame size");
    }
    if (header.index_in_frame >= *profile.restart_frame_k) {
        fail(RecordV3ErrorCode::BadFramePosition, "index_in_frame is not a position of the profile's restart frame");
    }
    const std::uint64_t start = frame_start_sequence(key.sequence, header.index_in_frame);
    if (start < first_sequence) {
        fail(RecordV3ErrorCode::BadFramePosition,
             first_sequence == 1 ? "a restart frame cannot start before sequence 1"
                                 : "a restart frame cannot start before the stream's first sequence");
    }
    return start;
}

/// A stored segment with its header read and the place of its frame worked out.
struct Located {
    StoredSegment  stored;
    SegmentHeader  header;
    std::uint64_t  frame_start = 0;     // the sequence of the segment that starts its frame
    std::uint64_t  first_sequence = 1;  // first v3 sequence of this stream
};

Located locate(const StreamReadEnv& env, StoredSegment stored, std::uint64_t first_sequence = 1) {
    Located located;
    located.header = decode_segment_header(stored.segment.header);
    located.first_sequence = first_sequence;
    located.frame_start =
        frame_position(stored.key, located.header, env.profiles().at(located.header.profile_id), first_sequence);
    located.stored = std::move(stored);
    return located;
}

/// The entries of every segment of one frame, from its start through its last given segment, as stored in `frame`.
/// The headers are checked as a frame chain; the segments all name one profile. The streamed construction is decompressed
/// once for the whole span; the uncompressed one decodes each segment alone.
std::vector<std::vector<SegmentEntry>> decode_frame(const StreamReadEnv& env, std::span<const Segment> frame) {
    std::vector<SegmentHeader> headers;
    headers.reserve(frame.size());
    for (const Segment& segment : frame) {
        headers.push_back(decode_segment_header(segment.header));
    }
    check_frame_chain(headers);
    for (const SegmentHeader& header : headers) {
        if (header.profile_id != headers.back().profile_id) {
            fail(RecordV3ErrorCode::BadProfile, "a segment of the frame names another profile than the last one");
        }
    }
    const CodecProfile& profile = env.profiles().at(headers.back().profile_id);
    const ContainerRules& rules = env.rules();
    std::vector<std::vector<SegmentEntry>> out;
    out.reserve(frame.size());

    if (!is_streamed(profile, rules)) {
        for (const Segment& segment : frame) {
            out.push_back(decode_segment(segment, env.profiles(), rules).entries);
        }
        return out;
    }

    if (!build_capability(CodecConstruction::StreamedZstd).decodes) {
        fail(RecordV3ErrorCode::CodecUnavailable, "this build cannot read the streamed construction");
    }
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
    if (std::find(rules.container_versions.begin(), rules.container_versions.end(), profile.container_version) ==
        rules.container_versions.end()) {
        fail(RecordV3ErrorCode::UnknownContainerVersion, "undeclared container version");
    }
    if (!profile.dictionary_id.has_value() || !profile.window_log.has_value()) {
        fail(RecordV3ErrorCode::BadProfile, "streamed profile requires both a dictionary and a window");
    }
    if (env.dictionaries() == nullptr) {
        fail(RecordV3ErrorCode::UnknownProfile, "no dictionary set to read a streamed segment with");
    }
    std::vector<FrameSegmentBytes> stored;
    stored.reserve(frame.size());
    for (std::size_t i = 0; i < frame.size(); ++i) {
        stored.push_back(FrameSegmentBytes{headers[i].body_length, frame[i].body, headers[i].index_in_frame});
    }
    const std::vector<std::string> bodies =
        read_frame(*env.dictionaries(), profile, rules.max_body_bytes, stored, frame.size() - 1);
    for (std::size_t i = 0; i < frame.size(); ++i) {
        out.push_back(decode_segment_entries(bodies[i], headers[i].entry_count, rules));
    }
    return out;
#else
    fail(RecordV3ErrorCode::CodecUnavailable, "this build cannot read the streamed construction");
#endif
}

/// The visible entries of a segment, each checked once.
CheckedRunPtr checked_visible_run(const StreamReadEnv& env, const CheckedScope& scope,
                                  const std::vector<SegmentEntry>& entries, std::uint64_t container_version) {
    return check_segment_visible_run(env.schema(), scope, entries, env.limits(), env.check_counter(), nullptr,
                                     container_version, env.shared_blob_resolver(), env.bypass_blob_cache());
}

[[noreturn]] void frame_lacks_scope() {
    throw std::logic_error("a walked frame does not hold the scope of its segment");
}

/// The scope of the segment at `sequence` and, when `last_is_own`, its entries, from the segments of its frame as stored:
/// `frame` holds the sequences frame_start through the segment itself (last_is_own), or through the one before it, and
/// `first` is the stream's first segment, when it is not in the frame and the segment is not it. The one walk behind
/// every scope: a read and the writer-side scope each make one. Each visible entry is checked once, when it is
/// produced; the scope of a later segment holds the checked run, not a copy of its entries.
struct WalkResult {
    CheckedFrame              frame;    // the first segment's run and the runs of the frame's segments before `sequence`
    std::vector<SegmentEntry> entries;
};

WalkResult walk_frame(const StreamReadEnv& env, StreamKind kind, std::uint64_t frame_start, std::uint64_t sequence,
                      std::span<const Segment> frame, bool last_is_own, const Segment* first,
                      std::uint64_t first_sequence = 1) {
    std::vector<std::vector<SegmentEntry>> frame_entries;
    if (!frame.empty()) {
        frame_entries = decode_frame(env, frame);
    }
    CheckedFrame walk;
    walk.frame_start = frame_start;
    walk.first_sequence = first_sequence;
    // The scope of the earlier segment at `at`, from what the walk holds so far.
    const auto scope_of_earlier = [&](std::uint64_t at) {
        CheckedScope scope;
        scope.kind = kind;
        scope.sequence = at;
        if (at != first_sequence && walk.first != nullptr) {
            scope.first_segment.push_back(walk.first);
        }
        scope.frame_prefix = walk.runs;
        return scope;
    };
    if (first != nullptr) {
        const std::uint64_t first_cv =
            env.profiles().at(decode_segment_header(first->header).profile_id).container_version;
        const std::vector<std::vector<SegmentEntry>> first_entries = decode_frame(env, std::span<const Segment>(first, 1));
        const CheckedScope                           first_scope   = scope_of_earlier(first_sequence);
        check_segment_scope_uniqueness(env.schema(), first_scope, first_entries.front());
        walk.first = checked_visible_run(env, first_scope, first_entries.front(), first_cv);
    }
    const std::uint64_t frame_cv =
        frame.empty() ? 1 : env.profiles().at(decode_segment_header(frame.front().header).profile_id).container_version;
    const std::size_t earlier = frame_entries.size() - (last_is_own ? 1 : 0);
    for (std::size_t position = 0; position < earlier; ++position) {
        const std::uint64_t at            = frame_start + position;
        const CheckedScope  earlier_scope = scope_of_earlier(at);
        check_segment_scope_uniqueness(env.schema(), earlier_scope, frame_entries[position]);
        CheckedRunPtr run = checked_visible_run(env, earlier_scope, frame_entries[position], frame_cv);
        if (at == first_sequence) {
            walk.first = run;
        }
        walk.runs.push_back(std::move(run));
    }
    if (last_is_own) {
        check_segment_scope_uniqueness(env.schema(), scope_of_earlier(sequence), frame_entries.back());
    }
    WalkResult result;
    result.frame = std::move(walk);
    if (last_is_own) {
        result.entries = std::move(frame_entries.back());
    }
    return result;
}

struct SegmentView {
    SegmentKey                 key;
    SegmentHeader              header;
    CheckedScope               scope;
    std::vector<SegmentEntry>  entries;
    std::optional<std::string> peers;
    std::shared_ptr<const CheckedFrame> head_frame;  // see PointRead::head_frame
    std::vector<FrameSegmentDigest>     frame_digests;
};

/// The views of the segments `keys` name, in two round trips at most: the segments themselves, then every segment their
/// frames and first segments need. A segment that `kept` holds the frame of needs neither.
std::vector<SegmentView> read_views(const StreamReadEnv& env, SegmentSource& source,
                                    std::span<const SegmentKey> keys, const FetchRole& role, const KeptFrames* kept,
                                    bool frames_wanted) {
    for (const SegmentKey& key : keys) {
        if (!sequence_has_successor(key.sequence)) {
            fail(RecordV3ErrorCode::FrameBroken, "the sequence has no successor");
        }
    }
    std::vector<Located> targets;
    for (StoredSegment& stored : fetch_all(source, keys, role)) {
        const std::uint64_t first_seq = source.stream_first_sequence(stored.key.kind, stored.key.subject);
        targets.push_back(locate(env, std::move(stored), first_seq));
    }

    std::set<SegmentKey> held_keys;
    for (const Located& target : targets) {
        held_keys.insert(target.stored.key);
    }
    std::map<SegmentKey, StoredSegment> held;

    // The scope of a target whose frame is kept: the uncompressed construction only, since a kept frame is made of the
    // segments of that construction.
    std::vector<std::optional<CheckedScope>>       kept_scopes(targets.size());
    std::vector<std::vector<FrameSegmentDigest>>   kept_digests(targets.size());
    if (kept != nullptr) {
        for (std::size_t at = 0; at < targets.size(); ++at) {
            const Located& target = targets[at];
            if (is_streamed(env.profiles().at(target.header.profile_id), env.rules())) {
                continue;
            }
            std::vector<StoredSegment>                prefetched;
            const std::shared_ptr<const CheckedFrame> frame = kept->find_verified_scope(
                target.stored.key, target.header, &target.stored.segment, &source, &prefetched, &kept_digests[at]);
            for (StoredSegment& cached : prefetched) {
                const SegmentKey cached_key = cached.key;
                if (held_keys.insert(cached_key).second) {
                    held.emplace(cached_key, std::move(cached));
                }
            }
            if (frame == nullptr || frame->first_sequence != target.first_sequence ||
                !frame_covers_scope(*frame, target.stored.key, target.header)) {
                continue;
            }
            kept_scopes[at] = frame->scope_for(target.stored.key.kind, target.stored.key.sequence, target.frame_start);
        }
    }

    std::set<SegmentKey> wanted;  // ordered and without repeats
    const auto want = [&](const SegmentKey& key) {
        if (held_keys.count(key) == 0) {
            wanted.insert(key);
        }
    };
    for (std::size_t at = 0; at < targets.size(); ++at) {
        if (kept_scopes[at].has_value()) {
            continue;
        }
        const Located&    target = targets[at];
        const SegmentKey& key = target.stored.key;
        for (std::uint64_t sequence = target.frame_start; sequence < key.sequence; ++sequence) {
            want(SegmentKey{key.kind, key.subject, sequence});
        }
        if (key.sequence != target.first_sequence && target.frame_start != target.first_sequence) {
            want(SegmentKey{key.kind, key.subject, target.first_sequence});
        }
    }
    const std::vector<SegmentKey> wanted_keys(wanted.begin(), wanted.end());
    for (StoredSegment& stored : fetch_all(source, wanted_keys, kChainRole)) {
        const SegmentKey key = stored.key;
        held.emplace(key, std::move(stored));
    }
    const auto find_stored = [&](const SegmentKey& key) -> const StoredSegment& {
        const auto at = held.find(key);
        if (at != held.end()) {
            return at->second;
        }
        for (const Located& target : targets) {
            if (target.stored.key == key) {
                return target.stored;
            }
        }
        fail(RecordV3ErrorCode::FrameBroken, "a segment of the frame is not held");
    };

    std::vector<SegmentView> views;
    for (std::size_t at = 0; at < targets.size(); ++at) {
        const Located&    target = targets[at];
        const SegmentKey& key = target.stored.key;
        if (kept_scopes[at].has_value()) {
            std::vector<SegmentEntry> entries = decode_segment(target.stored.segment, env.profiles(), env.rules()).entries;
            check_segment_scope_uniqueness(env.schema(), *kept_scopes[at], entries);
            views.push_back(SegmentView{key, target.header, std::move(*kept_scopes[at]), std::move(entries),
                                        target.stored.peers, nullptr, std::move(kept_digests[at])});
            continue;
        }
        const std::uint64_t count = key.sequence - target.frame_start + 1;

        std::vector<Segment> frame;
        frame.reserve(static_cast<std::size_t>(count));
        for (std::uint64_t offset = 0; offset < count; ++offset) {
            frame.push_back(find_stored(SegmentKey{key.kind, key.subject, target.frame_start + offset}).segment);
        }
        const bool needs_first = key.sequence != target.first_sequence && target.frame_start != target.first_sequence;
        const Segment* first =
            needs_first ? &find_stored(SegmentKey{key.kind, key.subject, target.first_sequence}).segment : nullptr;
        WalkResult walked =
            walk_frame(env, key.kind, target.frame_start, key.sequence, frame, true, first, target.first_sequence);
        std::optional<CheckedScope> scope = walked.frame.scope_for(key.kind, key.sequence, target.frame_start);
        if (!scope.has_value()) {
            frame_lacks_scope();
        }
        // The frame through this segment, from the walk above and the segment's own visible entries; a holder that asked for
        // it keeps it (and unstreamed peer views collect their frame digests for content proof verification). Whatever goes
        // wrong here does not touch the read.
        const bool is_unstreamed   = !is_streamed(env.profiles().at(target.header.profile_id), env.rules());
        const bool want_head_frame = frames_wanted && kept != nullptr && is_unstreamed &&
                                     kept->wants_frame(key, target.header);
        const bool want_digests = want_head_frame || (!frames_wanted && kept != nullptr && is_unstreamed);
        std::shared_ptr<const CheckedFrame> head_frame;
        std::vector<FrameSegmentDigest>     frame_digests;
        if (want_digests) {
            try {
                if (want_head_frame) {
                    const std::uint64_t target_cv = env.profiles().at(target.header.profile_id).container_version;
                    CheckedRunPtr       run       = checked_visible_run(env, *scope, walked.entries, target_cv);
                    CheckedRunPtr              first_run = key.sequence == target.first_sequence ? run : walked.frame.first;
                    std::vector<CheckedRunPtr> runs = walked.frame.runs;
                    runs.push_back(std::move(run));
                    head_frame = CheckedFrame::make(std::move(first_run), std::move(runs), walked.frame.frame_start,
                                                    target.first_sequence);
                }
                if (!want_head_frame || head_frame != nullptr) {
                    frame_digests.reserve(frame.size() + (needs_first ? 1U : 0U));
                    if (needs_first) {
                        frame_digests.push_back(FrameSegmentDigest{target.first_sequence, segment_digest(*first)});
                    }
                    for (std::size_t offset = 0; offset < frame.size(); ++offset) {
                        frame_digests.push_back(
                            FrameSegmentDigest{target.frame_start + offset, segment_digest(frame[offset])});
                    }
                }
            } catch (...) {
                head_frame.reset();
                frame_digests.clear();
            }
        }
        views.push_back(SegmentView{key, target.header, std::move(*scope), std::move(walked.entries),
                                    target.stored.peers, std::move(head_frame), std::move(frame_digests)});
    }
    return views;
}

}  // namespace

StreamReadEnv::StreamReadEnv(const CodecProfileTable& profiles, const ContainerRules& rules,
                             const DictionarySet* dictionaries, const SchemaData* schema) noexcept
    : profiles_(&profiles), rules_(&rules), dictionaries_(dictionaries), schema_(schema) {}

const SchemaData& StreamReadEnv::schema() const noexcept {
    return schema_ != nullptr ? *schema_ : schema_data();
}

std::shared_ptr<const CheckedFrame> CheckedFrame::make(CheckedRunPtr              first_run,
                                                       std::vector<CheckedRunPtr> frame_runs,
                                                       std::uint64_t              start_sequence,
                                                       std::uint64_t              stream_first_sequence) {
    std::size_t total = sizeof(CheckedFrame) + frame_runs.size() * sizeof(CheckedRunPtr);
    if (first_run != nullptr && std::find(frame_runs.begin(), frame_runs.end(), first_run) == frame_runs.end()) {
        total += first_run->byte_size();
    }
    for (const CheckedRunPtr& run : frame_runs) {
        if (run != nullptr) {
            total += run->byte_size();
        }
    }
    return std::make_shared<const CheckedFrame>(
        CheckedFrame{std::move(first_run), std::move(frame_runs), start_sequence, total, stream_first_sequence});
}

std::optional<CheckedScope> CheckedFrame::scope_for(StreamKind kind, std::uint64_t sequence,
                                                    std::uint64_t target_frame_start) const {
    if (sequence == 0 || first_sequence == 0 || sequence < first_sequence || target_frame_start < first_sequence ||
        target_frame_start > sequence) {
        return std::nullopt;
    }
    CheckedScope scope;
    scope.kind = kind;
    scope.sequence = sequence;
    if (sequence != first_sequence) {
        if (first == nullptr) {
            return std::nullopt;
        }
        scope.first_segment.push_back(first);
    }
    const std::uint64_t count = sequence - target_frame_start;
    if (count != 0) {
        if (target_frame_start < frame_start || target_frame_start - frame_start + count > runs.size()) {
            return std::nullopt;
        }
        const auto begin = runs.begin() + static_cast<std::ptrdiff_t>(target_frame_start - frame_start);
        scope.frame_prefix.assign(begin, begin + static_cast<std::ptrdiff_t>(count));
    }
    return scope;
}

bool frame_covers_head(const CheckedFrame& frame, const SegmentKey& head, const SegmentHeader& header) noexcept {
    if (head.sequence == 0 || frame.first_sequence == 0 || head.sequence < frame.first_sequence ||
        header.index_in_frame > head.sequence - frame.first_sequence || frame.first == nullptr) {
        return false;
    }
    if (frame.frame_start != head.sequence - header.index_in_frame || frame.runs.size() != header.index_in_frame + 1) {
        return false;
    }
    return std::none_of(frame.runs.begin(), frame.runs.end(), [](const CheckedRunPtr& run) { return run == nullptr; });
}

bool frame_covers_scope(const CheckedFrame& frame, const SegmentKey& target, const SegmentHeader& header) noexcept {
    if (target.sequence == 0 || frame.first_sequence == 0 || target.sequence < frame.first_sequence ||
        header.index_in_frame > target.sequence - frame.first_sequence || frame.first == nullptr) {
        return false;
    }
    if (frame.frame_start != target.sequence - header.index_in_frame) {
        return false;
    }
    const std::size_t needed = static_cast<std::size_t>(header.index_in_frame) + 1U;
    if (frame.runs.size() < needed) {
        return false;
    }
    return std::none_of(frame.runs.begin(), frame.runs.begin() + static_cast<std::ptrdiff_t>(needed),
                        [](const CheckedRunPtr& run) { return run == nullptr; });
}

CheckedScope build_checked_scope(const StreamReadEnv& env, SegmentSource& source, const SegmentKey& target) {
    const SegmentKey keys[] = {target};
    return std::move(read_views(env, source, keys, kTargetRole, nullptr, false).front().scope);
}

StreamScope build_scope(const StreamReadEnv& env, SegmentSource& source, const SegmentKey& target) {
    return flatten(build_checked_scope(env, source, target));
}

CheckedWriteScope build_write_state(const StreamReadEnv& env, SegmentSource& source, StreamKind kind,
                                    std::uint64_t subject, const std::optional<StreamHead>& head,
                                    std::uint64_t profile_id, bool starts_frame, const KeptFrames* kept,
                                    std::uint64_t initial_sequence) {
    const CodecProfile& next_profile = env.profiles().at(profile_id);
    if (!head.has_value()) {
        if (initial_sequence == 0 || !sequence_has_successor(initial_sequence)) {
            fail(RecordV3ErrorCode::BadFramePosition, "initial sequence must be positive and have a successor");
        }
        CheckedWriteScope first;
        first.sequence = initial_sequence;
        first.index_in_frame = 0;
        first.scope.kind = kind;
        first.scope.sequence = initial_sequence;
        first.frame.frame_start = initial_sequence;
        first.frame.first_sequence = initial_sequence;
        return first;
    }
    const std::uint64_t first_seq = source.stream_first_sequence(kind, subject);
    const SegmentKey head_key{kind, subject, head->sequence};
    const CodecProfile& head_profile = env.profiles().at(head->header.profile_id);
    // The head's own position first: from its header and profile alone, before anything is asked for.
    (void)frame_position(head_key, head->header, head_profile, first_seq);

    const std::uint64_t sequence = head->sequence + 1;
    // A segment written at a sequence without a successor could never be read: the write refuses what the reads refuse.
    if (!sequence_has_successor(sequence)) {
        fail(RecordV3ErrorCode::FrameBroken, "the next segment's sequence has no successor");
    }
    std::uint64_t index = 0;
    if (!starts_frame && is_streamed(head_profile, env.rules()) == is_streamed(next_profile, env.rules())) {
        index = next_index_in_frame(head->header.index_in_frame, *head_profile.restart_frame_k, false);
    }
    if (index != 0 && head->header.profile_id != profile_id) {
        fail(RecordV3ErrorCode::FrameBroken, "the open frame was written under another profile");
    }
    const std::uint64_t frame_start = sequence - index;

    std::vector<StoredSegment>      prefetched;
    std::vector<FrameSegmentDigest> matched_digests;
    // A kept frame for this very head stands for the fetch and the walk below.
    if (kept != nullptr && !is_streamed(head_profile, env.rules())) {
        const std::shared_ptr<const CheckedFrame> frame =
            kept->find_verified(head_key, head->header, nullptr, &source, &prefetched, &matched_digests);
        if (frame != nullptr && frame->first_sequence == first_seq &&
            frame_covers_head(*frame, head_key, head->header)) {
            CheckedWriteScope out;
            out.sequence = sequence;
            out.index_in_frame = index;
            out.frame = index != 0 ? *frame : CheckedFrame{frame->first, {}, sequence, 0, first_seq};
            std::optional<CheckedScope> scope = out.frame.scope_for(kind, sequence, frame_start);
            if (scope.has_value()) {
                out.scope = std::move(*scope);
                if (index != 0) {
                    out.frame_digests = std::move(matched_digests);
                } else if (!matched_digests.empty() && matched_digests.front().sequence == first_seq) {
                    out.frame_digests.push_back(std::move(matched_digests.front()));
                }
                return out;
            }
        }
    }

    // The head's frame from its start through the head, and the first segment when the frame does not hold it, in one call.
    std::vector<SegmentKey> wanted;
    if (index != 0) {
        for (std::uint64_t at = frame_start; at <= head->sequence; ++at) {  // the head's sequence is below the maximum
            wanted.push_back(SegmentKey{kind, subject, at});
        }
    }
    const bool needs_first = frame_start != first_seq;
    if (needs_first) {
        wanted.push_back(SegmentKey{kind, subject, first_seq});
    }
    std::vector<StoredSegment> fetched;
    fetched.reserve(wanted.size());
    if (prefetched.empty()) {
        fetched = fetch_all(source, wanted, kChainRole);
    } else {
        std::map<SegmentKey, StoredSegment> cached_by_key;
        for (StoredSegment& cached : prefetched) {
            const SegmentKey k = cached.key;
            cached_by_key.emplace(k, std::move(cached));
        }
        std::vector<SegmentKey> to_fetch;
        to_fetch.reserve(wanted.size());
        for (const SegmentKey& key : wanted) {
            if (cached_by_key.find(key) == cached_by_key.end()) {
                to_fetch.push_back(key);
            }
        }
        std::vector<StoredSegment> rest     = fetch_all(source, to_fetch, kChainRole);
        std::size_t                rest_idx = 0;
        for (const SegmentKey& key : wanted) {
            if (const auto it = cached_by_key.find(key); it != cached_by_key.end()) {
                fetched.push_back(std::move(it->second));
            } else {
                fetched.push_back(std::move(rest[rest_idx++]));
            }
        }
    }

    std::vector<Segment> frame;
    const Segment*       first = nullptr;
    for (std::size_t at = 0; at < fetched.size(); ++at) {
        if (needs_first && at + 1 == fetched.size()) {
            first = &fetched[at].segment;
        } else {
            frame.push_back(fetched[at].segment);
        }
    }
    if (index != 0 && decode_segment_header(frame.back().header) != head->header) {
        fail(RecordV3ErrorCode::BadScope, "the head's header differs from the one stored");
    }
    WalkResult walked = walk_frame(env, kind, frame_start, sequence, frame, false, first, first_seq);
    std::optional<CheckedScope> scope = walked.frame.scope_for(kind, sequence, frame_start);
    if (!scope.has_value()) {
        frame_lacks_scope();
    }
    CheckedWriteScope out;
    out.sequence = sequence;
    out.index_in_frame = index;
    out.scope = std::move(*scope);
    out.frame = std::move(walked.frame);
    if (kept != nullptr && !is_streamed(next_profile, env.rules())) {
        if (needs_first) {
            out.frame_digests.push_back(FrameSegmentDigest{first_seq, segment_digest(*first)});
        }
        for (std::size_t offset = 0; offset < frame.size(); ++offset) {
            out.frame_digests.push_back(FrameSegmentDigest{frame_start + offset, segment_digest(frame[offset])});
        }
    }
    return out;
}

WriteScope build_write_scope(const StreamReadEnv& env, SegmentSource& source, StreamKind kind, std::uint64_t subject,
                             const std::optional<StreamHead>& head, std::uint64_t profile_id, bool starts_frame,
                             std::uint64_t initial_sequence) {
    CheckedWriteScope state =
        build_write_state(env, source, kind, subject, head, profile_id, starts_frame, nullptr, initial_sequence);
    return WriteScope{state.sequence, state.index_in_frame, flatten(state.scope)};
}

PointRead assemble_point_read(const StreamReadEnv& env, SegmentSource& source, const SegmentKey& target,
                              const KeptFrames* kept) {
    const SegmentKey target_keys[] = {target};
    SegmentView      view = std::move(read_views(env, source, target_keys, kTargetRole, kept, true).front());

    std::vector<TransactionPeer> peers;
    if (view.peers.has_value()) {
        peers = decode_transaction_peers(env.schema(), *view.peers);
    }
    std::vector<SegmentKey> peer_keys;
    peer_keys.reserve(peers.size());
    for (const TransactionPeer& peer : peers) {
        if (peer.kind == target.kind && peer.subject == target.subject) {
            fail(RecordV3ErrorCode::BadPeers, "the column names a segment of the segment's own stream");
        }
        peer_keys.push_back(SegmentKey{peer.kind, peer.subject, peer.sequence});
    }
    std::vector<SegmentView> peer_views = read_views(env, source, peer_keys, kPeerRole, kept, false);

    std::optional<std::string> target_peers_bytes = view.peers;
    PointRead read{TransactionDecoder(env.limits(), env.schema()), 0, view.header, std::move(peers), {}};
    read.blob_resolver = env.shared_blob_resolver_ptr();
    read.decoder.set_shared_blob_resolver(read.blob_resolver.get(), env.bypass_blob_cache());
    // The target is added first, so the peers take the next indexes in the order of the column; the stored column is
    // sorted by key, and a decoder index says nothing but the order of the adds.
    for (std::size_t i = 0; i < peer_views.size(); ++i) {
        read.peer_segments.push_back(i + 1);
    }
    const std::uint64_t target_cv = env.profiles().at(view.header.profile_id).container_version;
    read.target = read.decoder.add_segment(std::move(view.scope), std::move(view.entries), read.peer_segments,
                                           target_cv);
    for (std::size_t i = 0; i < peer_views.size(); ++i) {
        const std::uint64_t peer_cv = env.profiles().at(peer_views[i].header.profile_id).container_version;
        const std::size_t   added =
            read.decoder.add_segment(std::move(peer_views[i].scope), std::move(peer_views[i].entries), {}, peer_cv);
        if (added != read.peer_segments[i]) {
            fail(RecordV3ErrorCode::BadScope, "a peer was added at another decoder index than the one listed");
        }
    }
    read.head_frame         = std::move(view.head_frame);
    read.frame_digests      = std::move(view.frame_digests);
    read.target_peers_bytes = std::move(target_peers_bytes);
    if (peer_views.empty()) {
        read.peer_digests_complete = true;
    } else if (kept != nullptr) {
        bool                                            complete = true;
        std::vector<std::pair<SegmentKey, std::string>> peer_digests;
        for (std::size_t i = 0; i < peer_views.size(); ++i) {
            if (peer_views[i].frame_digests.empty()) {
                complete = false;
                break;
            }
            for (const FrameSegmentDigest& d : peer_views[i].frame_digests) {
                peer_digests.emplace_back(SegmentKey{peer_keys[i].kind, peer_keys[i].subject, d.sequence}, d.digest);
            }
        }
        if (complete) {
            std::sort(peer_digests.begin(), peer_digests.end(),
                      [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
            std::vector<std::pair<SegmentKey, std::string>> deduped;
            deduped.reserve(peer_digests.size());
            for (auto& entry : peer_digests) {
                if (!deduped.empty() && deduped.back().first == entry.first) {
                    if (deduped.back().second != entry.second) {
                        complete = false;
                        deduped.clear();
                        break;
                    }
                } else {
                    deduped.push_back(std::move(entry));
                }
            }
            if (complete) {
                read.peer_frame_digests    = std::move(deduped);
                read.peer_digests_complete = true;
            }
        }
    }
    return read;
}

struct StreamReplay::Impl {
    StreamReadEnv        env;
    SegmentSource&       source;
    StreamKind           kind;
    std::uint64_t        subject;
    std::uint64_t        head;
    std::uint64_t        first_sequence  = 1;
    std::uint64_t        next_sequence   = 1;
    std::uint64_t        fetched_through = 0;
    std::deque<StoredSegment> pending;  // fetched, not yet decoded

    struct Decoded {
        StoredSegment             stored;
        SegmentHeader             header;
        std::vector<SegmentEntry> entries;
    };
    std::deque<Decoded> ready;  // decoded, not yet returned

    /// What the replay has walked: the checked runs up to the segment before the last one produced. The last segment's
    /// visible entries are checked when it is produced and wait, as a checked run, in `last_run` until the next
    /// segment's scope admits them.
    CheckedFrame walk;
    struct LastRun {
        std::uint64_t sequence = 0;
        CheckedRunPtr run;
    };
    std::optional<LastRun>       last_run;
    std::optional<std::uint64_t> last_index;
    std::optional<std::uint64_t> frame_profile_id;
    std::optional<RecordV3Error> failure;  // the first refusal; every later call throws it again

    Impl(const StreamReadEnv& e, SegmentSource& s, StreamKind k, std::uint64_t sub, std::uint64_t h,
         std::optional<std::uint64_t> first_seq)
        : env(e),
          source(s),
          kind(k),
          subject(sub),
          head(h),
          first_sequence(first_seq.value_or(s.stream_first_sequence(k, sub))),
          next_sequence(first_sequence),
          fetched_through(first_sequence == 0 ? 0 : first_sequence - 1) {
        if (first_sequence == 0) {
            fail(RecordV3ErrorCode::BadFramePosition, "a stream cannot start at sequence 0");
        }
        if (!sequence_has_successor(h)) {
            fail(RecordV3ErrorCode::FrameBroken, "the head's sequence has no successor");
        }
        if (h != 0 && h < first_sequence) {
            fail(RecordV3ErrorCode::BadFramePosition, "replay head precedes the stream's first sequence");
        }
        walk.frame_start = first_sequence;
        walk.first_sequence = first_sequence;
    }

    /// Fetches the segments up to `through` that are not fetched yet, in one round trip.
    void fetch_through(std::uint64_t through) {
        std::vector<SegmentKey> keys;
        for (std::uint64_t sequence = fetched_through + 1; sequence <= through; ++sequence) {
            keys.push_back(SegmentKey{kind, subject, sequence});
        }
        for (StoredSegment& stored : fetch_all(source, keys, kChainRole)) {
            pending.push_back(std::move(stored));
        }
        fetched_through = std::max(fetched_through, through);
    }

    void check_continuation(const SegmentHeader& header) const {
        if (!last_index.has_value() || header.index_in_frame != *last_index + 1) {
            fail(RecordV3ErrorCode::FrameBroken, "the indexes of a restart frame are not 0, 1, 2, ...");
        }
        if (!frame_profile_id.has_value() || header.profile_id != *frame_profile_id) {
            fail(RecordV3ErrorCode::BadProfile, "a segment of the frame names another profile than the last one");
        }
    }

    /// Decodes the next frame: the uncompressed construction one segment, the streamed one as many segments as its frame
    /// holds and the pending ones continue it.
    void load_frame() {
        if (pending.empty()) {
            fetch_through(next_sequence);
        }
        const SegmentHeader first = decode_segment_header(pending.front().segment.header);
        const CodecProfile& profile = env.profiles().at(first.profile_id);
        (void)frame_position(pending.front().key, first, profile, first_sequence);
        if (first.index_in_frame != 0) {
            check_continuation(first);
        }
        const bool    streamed = is_streamed(profile, env.rules());
        std::uint64_t size = 1;
        if (streamed) {
            if (first.index_in_frame != 0) {
                fail(RecordV3ErrorCode::FrameBroken, "a streamed frame does not start at position 0");
            }
            const std::uint64_t k = *profile.restart_frame_k;
            size = std::min(k, head - next_sequence + 1);
            if (next_sequence + size - 1 > fetched_through) {
                fetch_through(next_sequence + size - 1);
            }
        }
        std::vector<Segment>       frame;
        std::vector<SegmentHeader> headers;
        for (std::uint64_t position = 0; position < size; ++position) {
            const SegmentHeader header = decode_segment_header(pending[static_cast<std::size_t>(position)].segment.header);
            if (position != 0 && header.index_in_frame == 0) {
                break;  // the frame ended early: the next one starts here
            }
            if (position != 0) {
                (void)frame_position(pending[static_cast<std::size_t>(position)].key, header,
                                     env.profiles().at(header.profile_id), first_sequence);
            }
            frame.push_back(pending[static_cast<std::size_t>(position)].segment);
            headers.push_back(header);
        }
        std::vector<std::vector<SegmentEntry>> entries;
        if (streamed) {
            entries = decode_frame(env, frame);
        } else {
            entries.push_back(decode_segment(frame.front(), env.profiles(), env.rules()).entries);
        }
        // Everything that can refuse has run: the queues change together.
        for (std::size_t i = 0; i < frame.size(); ++i) {
            ready.push_back(Decoded{std::move(pending.front()), headers[i], std::move(entries[i])});
            pending.pop_front();
        }
    }

    /// The next segment. The scope walk, the position and the counters change only after the segment is complete.
    std::optional<CheckedReplayedSegment> produce_checked() {
        if (next_sequence > head) {
            return std::nullopt;
        }
        if (ready.empty()) {
            load_frame();
        }
        const Decoded& decoded = ready.front();

        const std::uint64_t sequence = next_sequence;
        (void)frame_position(decoded.stored.key, decoded.header, env.profiles().at(decoded.header.profile_id),
                             first_sequence);
        const bool starts_frame = decoded.header.index_in_frame == 0;
        if (!starts_frame) {
            check_continuation(decoded.header);
        }

        CheckedReplayedSegment out;
        out.sequence = sequence;
        out.header = decoded.header;
        if (decoded.stored.peers.has_value()) {
            out.peers = decode_transaction_peers(env.schema(), *decoded.stored.peers);
        }
        // The scope of this segment admits the visible entries of the one before it, already checked: those of the
        // first segment always, those of a later one while the frame goes on. A frame start leaves the previous frame's
        // last segment out of its scope, as it leaves out the rest of that frame.
        CheckedFrame frame = walk;
        if (last_run.has_value() && (last_run->sequence == first_sequence || !starts_frame)) {
            if (last_run->sequence == first_sequence) {
                frame.first = last_run->run;
            }
            if (!starts_frame) {
                frame.runs.push_back(last_run->run);
            }
        }
        if (starts_frame) {
            frame.runs.clear();
            frame.frame_start = sequence;
        }
        std::optional<CheckedScope> scope = frame.scope_for(kind, sequence, frame.frame_start);
        if (!scope.has_value()) {
            frame_lacks_scope();
        }
        out.scope = std::move(*scope);
        check_segment_scope_uniqueness(env.schema(), out.scope, decoded.entries);
        // The visible entries of this segment are checked before the caller sees it, the last segment of a frame and the
        // head included, though no later scope of the replay may hold them.
        const std::uint64_t out_cv = env.profiles().at(out.header.profile_id).container_version;
        CheckedRunPtr       run    = checked_visible_run(env, out.scope, decoded.entries, out_cv);

        // Complete: commit.
        out.entries = std::move(ready.front().entries);
        ready.pop_front();
        walk = std::move(frame);
        last_run = LastRun{sequence, std::move(run)};
        if (starts_frame) {
            frame_profile_id = out.header.profile_id;
        }
        last_index = out.header.index_in_frame;
        ++next_sequence;
        return out;
    }

    std::optional<CheckedReplayedSegment> next_checked() {
        if (failure.has_value()) {
            throw *failure;
        }
        try {
            return produce_checked();
        } catch (const RecordV3Error& error) {
            failure.emplace(error);
            throw;
        } catch (const std::bad_alloc&) {
            failure.emplace(RecordV3ErrorCode::AllocationFailed, "AllocationFailed: a replay ran out of memory");
            throw;
        } catch (...) {
            failure.emplace(RecordV3ErrorCode::FrameBroken, "FrameBroken: a replay stopped after a failure");
            throw;
        }
    }

    std::optional<ReplayedSegment> next() {
        std::optional<CheckedReplayedSegment> checked = next_checked();
        if (!checked.has_value()) {
            return std::nullopt;
        }
        return ReplayedSegment{checked->sequence, checked->header, flatten(checked->scope), std::move(checked->entries),
                               std::move(checked->peers)};
    }
};

StreamReplay::StreamReplay(const StreamReadEnv& env, SegmentSource& source, StreamKind kind, std::uint64_t subject,
                           std::uint64_t head_sequence, std::optional<std::uint64_t> first_sequence)
    : impl_(std::make_unique<Impl>(env, source, kind, subject, head_sequence, first_sequence)) {}

StreamReplay::~StreamReplay() = default;
StreamReplay::StreamReplay(StreamReplay&&) noexcept = default;
StreamReplay& StreamReplay::operator=(StreamReplay&&) noexcept = default;

std::optional<ReplayedSegment> StreamReplay::next() {
    return impl_->next();
}

std::optional<CheckedReplayedSegment> StreamReplay::next_checked() {
    return impl_->next_checked();
}

struct StreamFrameReader::Impl {
    struct LoadedFrame {
        std::uint64_t                                frame_start = 0;
        std::vector<SegmentHeader>                   headers;
        std::vector<std::vector<SegmentEntry>>       entries;
        /// The stored `peers` column of each segment, not decoded: a segment's column is read when that segment is
        /// returned, as a point read reads the column of its target only, never that of a link in the chain.
        std::vector<std::optional<std::string>>      peers_columns;
        CheckedFrame                                 frame;
    };

    StreamReadEnv               env;
    SegmentSource&              source;
    StreamKind                  kind;
    std::uint64_t               subject;
    std::uint64_t               first_sequence = 1;
    bool                        as_peer       = false;
    bool                        target_absent = false;
    std::optional<StoredSegment> first_stored;
    CheckedRunPtr               first_run;
    std::optional<LoadedFrame>  current;

    Impl(const StreamReadEnv& e, SegmentSource& s, StreamKind k, std::uint64_t sub, bool peer_mode,
         std::optional<std::uint64_t> first_seq)
        : env(e),
          source(s),
          kind(k),
          subject(sub),
          first_sequence(first_seq.value_or(s.stream_first_sequence(k, sub))),
          as_peer(peer_mode) {
        if (first_sequence == 0) {
            fail(RecordV3ErrorCode::BadFramePosition, "a stream cannot start at sequence 0");
        }
    }

    [[nodiscard]] CheckedReplayedSegment make_segment(std::uint64_t sequence, const LoadedFrame& lf) const {
        const std::size_t idx = static_cast<std::size_t>(sequence - lf.frame_start);
        std::optional<CheckedScope> scope = lf.frame.scope_for(kind, sequence, lf.frame_start);
        if (!scope.has_value()) {
            frame_lacks_scope();
        }
        CheckedReplayedSegment out;
        out.sequence = sequence;
        out.header   = lf.headers[idx];
        out.scope    = std::move(*scope);
        out.entries  = lf.entries[idx];
        // A segment read as a peer is read for its entries; its own column names the peers of its own transaction, which
        // a point read of the peer does not look at either.
        if (!as_peer && lf.peers_columns[idx].has_value()) {
            out.peers = decode_transaction_peers(env.schema(), *lf.peers_columns[idx]);
        }
        return out;
    }

    CheckedReplayedSegment read(std::uint64_t sequence) {
        target_absent = false;
        if (!sequence_has_successor(sequence)) {
            fail(RecordV3ErrorCode::FrameBroken, "the segment's sequence has no successor");
        }
        if (sequence < first_sequence) {
            target_absent = !as_peer;
            fail(as_peer ? RecordV3ErrorCode::MissingReference : RecordV3ErrorCode::FrameBroken,
                 "the segment is not held");
        }
        if (current.has_value() && sequence >= current->frame_start &&
            sequence < current->frame_start + current->entries.size()) {
            return make_segment(sequence, *current);
        }

        const FetchRole& role       = as_peer ? kPeerRole : kTargetRole;
        const SegmentKey target_key = SegmentKey{kind, subject, sequence};
        StoredSegment    target_stored;
        if (sequence == first_sequence && first_stored.has_value()) {
            target_stored = *first_stored;
        } else {
            std::vector<std::optional<StoredSegment>> answers = source.fetch(std::span<const SegmentKey>(&target_key, 1));
            if (answers.size() != 1) {
                fail(RecordV3ErrorCode::BadScope,
                     "the source answered another number of segments than it was asked for");
            }
            if (!answers[0].has_value()) {
                target_absent = !as_peer;
                fail(role.absent, role.what);
            }
            if (answers[0]->key != target_key) {
                fail(role.mismatch, "the segment is stored under another key than the one asked for");
            }
            target_stored = std::move(*answers[0]);
        }

        Located                 target = locate(env, std::move(target_stored), first_sequence);
        std::vector<SegmentKey> wanted;
        for (std::uint64_t at = target.frame_start; at < sequence; ++at) {
            if (at == first_sequence && first_stored.has_value()) {
                continue;
            }
            wanted.push_back(SegmentKey{kind, subject, at});
        }
        const bool needs_separate_first =
            sequence != first_sequence && target.frame_start != first_sequence && !first_stored.has_value();
        if (needs_separate_first) {
            wanted.push_back(SegmentKey{kind, subject, first_sequence});
        }
        std::vector<StoredSegment> fetched = fetch_all(source, wanted, kChainRole);
        std::map<std::uint64_t, StoredSegment> by_seq;
        for (StoredSegment& s : fetched) {
            const std::uint64_t s_seq = s.key.sequence;
            by_seq.emplace(s_seq, std::move(s));
        }

        const std::uint64_t count = sequence - target.frame_start + 1;
        std::vector<Segment> frame_segments;
        frame_segments.reserve(static_cast<std::size_t>(count));

        LoadedFrame next;
        next.frame_start = target.frame_start;
        next.headers.reserve(static_cast<std::size_t>(count));
        next.peers_columns.reserve(static_cast<std::size_t>(count));

        const StoredSegment* first_candidate = nullptr;
        for (std::uint64_t at = target.frame_start; at <= sequence; ++at) {
            const StoredSegment* seg_ptr = nullptr;
            if (at == sequence) {
                seg_ptr = &target.stored;
            } else if (at == first_sequence && first_stored.has_value()) {
                seg_ptr = &*first_stored;
            } else {
                const auto it = by_seq.find(at);
                if (it == by_seq.end()) {
                    fail(RecordV3ErrorCode::FrameBroken, "a segment of the frame is not held");
                }
                seg_ptr = &it->second;
            }
            if (at == first_sequence) {
                first_candidate = seg_ptr;
            }
            next.headers.push_back(decode_segment_header(seg_ptr->segment.header));
            next.peers_columns.push_back(seg_ptr->peers);
            frame_segments.push_back(seg_ptr->segment);
        }

        const StoredSegment* sep_first_ptr = nullptr;
        if (sequence != first_sequence && target.frame_start != first_sequence) {
            if (first_stored.has_value()) {
                sep_first_ptr = &*first_stored;
            } else {
                const auto it = by_seq.find(first_sequence);
                if (it == by_seq.end()) {
                    fail(RecordV3ErrorCode::FrameBroken, "the stream's first segment is not held");
                }
                sep_first_ptr = &it->second;
            }
            first_candidate = sep_first_ptr;
        }

        CheckedRunPtr next_first = first_run;
        if (sep_first_ptr != nullptr && next_first == nullptr) {
            const std::vector<std::vector<SegmentEntry>> first_decoded =
                decode_frame(env, std::span<const Segment>(&sep_first_ptr->segment, 1));
            CheckedScope first_scope;
            first_scope.kind             = kind;
            first_scope.sequence         = first_sequence;
            const std::uint64_t first_cv = env.profiles().at(decode_segment_header(sep_first_ptr->segment.header).profile_id).container_version;
            next_first                   = checked_visible_run(env, first_scope, first_decoded.front(), first_cv);
        }

        next.entries = decode_frame(env, frame_segments);

        std::optional<StoredSegment> first_copy;
        if (!first_stored.has_value() && first_candidate != nullptr) {
            first_copy = *first_candidate;
        }

        next.frame.frame_start    = target.frame_start;
        next.frame.first_sequence = first_sequence;
        next.frame.first          = next_first;
        for (std::size_t pos = 0; pos + 1 < next.entries.size(); ++pos) {
            const std::uint64_t at = target.frame_start + pos;
            CheckedScope        scope_at;
            scope_at.kind     = kind;
            scope_at.sequence = at;
            if (at != first_sequence && next.frame.first != nullptr) {
                scope_at.first_segment.push_back(next.frame.first);
            }
            scope_at.frame_prefix = next.frame.runs;
            CheckedRunPtr run     = (at == first_sequence && next_first != nullptr)
                                        ? next_first
                                        : checked_visible_run(
                                              env, scope_at, next.entries[pos],
                                              env.profiles().at(next.headers[pos].profile_id).container_version);
            if (at == first_sequence) {
                next_first       = run;
                next.frame.first = run;
            }
            next.frame.runs.push_back(std::move(run));
        }

        if (!first_stored.has_value() && first_copy.has_value()) {
            first_stored = std::move(first_copy);
        }
        if (first_run == nullptr && next_first != nullptr) {
            first_run = next_first;
        }
        current = std::move(next);
        return make_segment(sequence, *current);
    }
};

StreamFrameReader::StreamFrameReader(const StreamReadEnv&        env,
                                     SegmentSource&              source,
                                     StreamKind                  kind,
                                     std::uint64_t               subject,
                                     bool                        as_peer,
                                     std::optional<std::uint64_t> first_sequence)
    : impl_(std::make_unique<Impl>(env, source, kind, subject, as_peer, first_sequence)) {}

StreamFrameReader::~StreamFrameReader()                                    = default;
StreamFrameReader::StreamFrameReader(StreamFrameReader&&) noexcept            = default;
StreamFrameReader& StreamFrameReader::operator=(StreamFrameReader&&) noexcept = default;

CheckedReplayedSegment StreamFrameReader::read(std::uint64_t sequence) {
    return impl_->read(sequence);
}

bool StreamFrameReader::last_target_absent() const noexcept {
    return impl_->target_absent;
}

}  // namespace neograph::program::detail::record_v3
