#pragma once

#include "record_v3_error.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_tuple.h"

#include <neograph/api.h>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace neograph::program::detail::record_v3 {

// The dictionaries of the streamed codec. Only a build that has the compression library defines the class; a build
// without it never names a dictionary set.
class NEOGRAPH_PROGRAM_API DictionarySet;

/// The address of one stored segment: its stream's kind, the store's ordinal of the stream's subject, and its sequence
/// in that stream (at least 1).
struct SegmentKey {
    StreamKind    kind = StreamKind::Run;
    std::uint64_t subject = 0;
    std::uint64_t sequence = 0;
    std::strong_ordering operator<=>(const SegmentKey&) const = default;
    bool                 operator==(const SegmentKey&) const = default;
};

/// What a store holds for one segment: the key columns, the header and the stored body, and the uncompressed peers
/// column (design §4.2), absent for a segment without a tagged reference.
struct StoredSegment {
    SegmentKey                 key;       // the segment's key as the store holds it
    Segment                    segment;   // the stored header and body
    std::optional<std::string> peers;     // the peers column's bytes
};

/// How the stream readers reach stored segments; a store implements it. One call is one round trip: the answers are in
/// the order of the keys, and a segment the store does not hold is nullopt. An answer carries the key it was stored
/// under, which the readers compare with the key they asked for.
class NEOGRAPH_PROGRAM_API SegmentSource {
public:
    virtual ~SegmentSource() = default;
    virtual std::vector<std::optional<StoredSegment>> fetch(std::span<const SegmentKey> keys) = 0;
    /// First sequence of a stream stored in v3 format (`1` for v3-born streams; `>= 1` for streams seeded from v2).
    [[nodiscard]] virtual std::uint64_t stream_first_sequence(StreamKind kind, std::uint64_t subject) const {
        (void)kind;
        (void)subject;
        return 1;
    }
};

/// The declared inputs the readers decode with. Every value comes from the store's codec profile table, the container
/// rules and the record schema data. The environment holds pointers: the profile table, the rules, the dictionary set
/// and the schema data must outlive it and every reader made from it, which keep their own copy of the environment.
/// The readers verify no own id: a caller that needs the id check runs `rebuild_and_verify` on the decoder a point read
/// returns, or `verify_own_id` on a replayed segment.
class NEOGRAPH_PROGRAM_API StreamReadEnv {
public:
    /// `dictionaries` is needed to read a segment of the streamed construction; without it such a segment is refused
    /// with UnknownProfile. `schema` defaults to schema_data(). The nesting bound of a tuple is rules.max_depth.
    StreamReadEnv(const CodecProfileTable& profiles, const ContainerRules& rules,
                  const DictionarySet* dictionaries = nullptr, const SchemaData* schema = nullptr) noexcept;

    [[nodiscard]] const CodecProfileTable& profiles() const noexcept { return *profiles_; }
    [[nodiscard]] const ContainerRules&    rules() const noexcept { return *rules_; }
    [[nodiscard]] const DictionarySet*     dictionaries() const noexcept { return dictionaries_; }
    [[nodiscard]] const SchemaData&        schema() const noexcept;
    [[nodiscard]] RecordLimits             limits() const noexcept { return RecordLimits{rules_->max_depth}; }

    /// A copy of the environment whose walks raise `counter` once for every visible entry they check. The counter must
    /// outlive the copy and every reader made from it.
    [[nodiscard]] StreamReadEnv counting_checks(CheckCounter& counter) const noexcept {
        StreamReadEnv out = *this;
        out.counter_ = &counter;
        return out;
    }
    [[nodiscard]] CheckCounter* check_counter() const noexcept { return counter_; }

    /// A copy of the environment carrying a shared-blob resolver that outlives every reader/decoder built from it.
    [[nodiscard]] StreamReadEnv with_shared_blob_resolver(
        std::shared_ptr<record_v3::SharedBlobResolver> resolver, bool bypass_cache = false) const noexcept {
        StreamReadEnv out       = *this;
        out.blob_resolver_      = std::move(resolver);
        out.bypass_blob_cache_  = bypass_cache;
        return out;
    }
    [[nodiscard]] record_v3::SharedBlobResolver* shared_blob_resolver() const noexcept { return blob_resolver_.get(); }
    [[nodiscard]] const std::shared_ptr<record_v3::SharedBlobResolver>& shared_blob_resolver_ptr() const noexcept {
        return blob_resolver_;
    }
    [[nodiscard]] bool bypass_blob_cache() const noexcept { return bypass_blob_cache_; }

private:
    const CodecProfileTable*                       profiles_;
    const ContainerRules*                          rules_;
    const DictionarySet*                           dictionaries_;
    const SchemaData*                              schema_;
    CheckCounter*                                  counter_           = nullptr;
    std::shared_ptr<record_v3::SharedBlobResolver> blob_resolver_;
    bool                                           bypass_blob_cache_ = false;
};

/// The checked visible entries a stream's walk gives: the stream's first v3 segment, and one run per segment of a
/// restart frame, from the frame's start. A scope of any segment of the frame is made of pointers into it.
struct NEOGRAPH_PROGRAM_API CheckedFrame {
    CheckedRunPtr              first;               // the visible entries of first_sequence; null when the walk did not reach it
    std::vector<CheckedRunPtr> runs;                // one per segment from frame_start, in order
    std::uint64_t              frame_start = 0;     // the sequence of runs[0]
    std::size_t                bytes = 0;           // computed once when the frame is made
    std::uint64_t              first_sequence = 1;  // first v3 sequence of the stream (`>= 1`)

    /// The size in bytes of this frame and what it holds.
    [[nodiscard]] std::size_t byte_size() const noexcept { return bytes; }
    /// Makes a frame and computes its byte size once from its container and runs.
    [[nodiscard]] static std::shared_ptr<const CheckedFrame> make(CheckedRunPtr              first_run,
                                                                  std::vector<CheckedRunPtr> frame_runs,
                                                                  std::uint64_t              start_sequence,
                                                                  std::uint64_t              stream_first_sequence = 1);

    /// The scope of the segment at `sequence` whose frame starts at `target_frame_start`: the first segment (unless the
    /// segment is it) and the runs of the frame's segments before it. Nothing when this frame does not hold them.
    [[nodiscard]] std::optional<CheckedScope> scope_for(StreamKind kind, std::uint64_t sequence,
                                                        std::uint64_t target_frame_start) const;
};

/// A holder of checked frames that a writer or a reader may use instead of walking stored segments. A holder answers
/// only for a segment that is the head of its stream.
class NEOGRAPH_PROGRAM_API KeptFrames {
public:
    virtual ~KeptFrames() = default;
    /// The frame through `head`, a segment of the stream, when the holder keeps the one that the stored segments up to
    /// that head give: one run for each segment of the head's restart frame (frame_start is `head.sequence` minus
    /// `header.index_in_frame`), and the first segment's. Null when the holder keeps none, or `head` is not the
    /// stream's head. It must never answer a frame the stored segments do not give.
    virtual std::shared_ptr<const CheckedFrame> find(const SegmentKey& head, const SegmentHeader& header) const = 0;
    virtual std::shared_ptr<const CheckedFrame> find_verified(
        const SegmentKey&                head,
        const SegmentHeader&             header,
        const Segment*                   stored_head,
        SegmentSource*                   source,
        std::vector<StoredSegment>*      prefetched_out      = nullptr,
        std::vector<FrameSegmentDigest>* matched_digests_out = nullptr) const {
        (void)stored_head;
        (void)source;
        (void)prefetched_out;
        (void)matched_digests_out;
        return find(head, header);
    }
    virtual std::shared_ptr<const CheckedFrame> find_verified_scope(
        const SegmentKey&                target,
        const SegmentHeader&             header,
        const Segment*                   stored_target,
        SegmentSource*                   source,
        std::vector<StoredSegment>*      prefetched_out      = nullptr,
        std::vector<FrameSegmentDigest>* matched_digests_out = nullptr) const {
        return find_verified(target, header, stored_target, source, prefetched_out, matched_digests_out);
    }
    /// Whether the holder wants the frame of `head` when a point read has to build it from the stored segments (find
    /// answered none): the read then hands it out in PointRead::head_frame, built by the one walk the read makes.
    [[nodiscard]] virtual bool wants_frame(const SegmentKey& head, const SegmentHeader& header) const {
        (void)head;
        (void)header;
        return false;
    }
};

/// Whether `frame` holds what find's contract says for the head `head` with the stored header `header`.
[[nodiscard]] NEOGRAPH_PROGRAM_API bool frame_covers_head(const CheckedFrame& frame, const SegmentKey& head,
                                                          const SegmentHeader& header) noexcept;
/// Whether `frame` holds every run needed to scope `target` (either a closed frame containing `target` or its prefix).
[[nodiscard]] NEOGRAPH_PROGRAM_API bool frame_covers_scope(const CheckedFrame& frame, const SegmentKey& target,
                                                           const SegmentHeader& header) noexcept;

/// The scope a stored segment is decoded in (design §3.3 rule 3): the entries of its stream's first segment, unless it
/// is that segment, and the entries of the earlier segments of its restart frame. The segment's header says where its
/// frame starts (frame_start_sequence); the segments of the frame and the first segment are fetched and decoded
/// through their own profiles, the frame once, without any cache.
///
/// An entry is visible when it can be rebuilt without a peer. An entry that holds a tagged reference (a publication's
/// root, a relation row that names a result) names a segment of the transaction that wrote it, which a scope does not
/// carry, so it is not visible to later segments; a reference to it from a later segment is MissingReference when that
/// segment is rebuilt.
///
/// Refusals: MissingReference when the target is not held; FrameBroken when a segment between the frame start and the
/// target, or the first segment, is not held, or the headers of the frame do not run 0, 1, 2, ..., or the target's
/// sequence has no successor; BadFramePosition when the target's index is above its sequence (the frame would start
/// before sequence 1) or is not below the restart frame size K that the profile its header names declares, for both
/// constructions, checked before any other segment is asked for (a profile without a size is BadProfile); BadProfile when a segment of the frame names another profile than the target; UnknownProfile, UnknownContainerVersion, UnknownCodec and
/// CodecUnavailable as the profile table and the build give them; BadScope when the source answers another number of
/// segments than asked or another key than asked; and the refusals of the segment, frame and tuple decoders.
NEOGRAPH_PROGRAM_API StreamScope build_scope(const StreamReadEnv& env, SegmentSource& source,
                                             const SegmentKey& target);
/// build_scope with the scope as checked runs. Every visible entry of the walk is checked once, when it is produced from
/// its stored segment.
NEOGRAPH_PROGRAM_API CheckedScope build_checked_scope(const StreamReadEnv& env, SegmentSource& source,
                                                      const SegmentKey& target);

/// One point read: a decoder holding the target segment and exactly the peers its column lists.
struct PointRead {
    TransactionDecoder           decoder;
    std::size_t                  target = 0;      // the target's index in the decoder
    SegmentHeader                header;          // the target's stored header
    std::vector<TransactionPeer> peers;           // the target's column, in column order
    std::vector<std::size_t>     peer_segments;   // the decoder index of each peer, in column order
    /// The frame through the target, when the target was built from the stored segments and the KeptFrames asked for it
    /// (wants_frame): one run for each segment of the target's frame, the target's own included (one check for each of
    /// its visible entries, made once, with the walk that built the scope), and the first segment's. Null otherwise, and
    /// when making it failed: the read does not depend on it.
    std::shared_ptr<const CheckedFrame>             head_frame;
    std::vector<FrameSegmentDigest>                 frame_digests;
    std::optional<std::string>                      target_peers_bytes;
    std::vector<std::pair<SegmentKey, std::string>> peer_frame_digests;
    bool                                            peer_digests_complete = false;
    std::shared_ptr<record_v3::SharedBlobResolver>  blob_resolver;
};

/// Everything needed to rebuild one stored segment, in two rounds of up to two round trips each. Round one fetches the
/// target (one call), and then its frame from the frame start and its stream's first segment (a second call, omitted
/// when the target is the first segment of its stream, or starts the frame that the first segment is not in, and there
/// is nothing else to fetch; the header names the frame, so the two cannot be one call). Round two fetches exactly the
/// segments the target's column lists (one call), and then each one's own frame and its own stream's first segment
/// (one call). That is up to four calls, and two for a segment without a peer; a peer's peers are never read. The decoder holds the target at index `target`, with the peers' decoder indexes in the order of the
/// column, and each peer in its own scope, so rebuild_segment(target) gives the stored texts and refuses an unused peer.
///
/// The key a peer is stored under must be the key the column names: BadPeers otherwise. A column that names the target's
/// own stream, or the target itself, is BadPeers too. A column that names a segment the source does not hold is
/// MissingReference. The column's own refusals (BadPeers, TrailingBytes, the container's) pass through. The refusals of
/// build_scope apply to the target and to each peer.
/// `kept`, when given, is asked for the frame of a target that is the head of its stream (and of each peer): a frame it
/// answers replaces the fetch and the walk of that segment's frame and first segment.
NEOGRAPH_PROGRAM_API PointRead assemble_point_read(const StreamReadEnv& env, SegmentSource& source,
                                                   const SegmentKey& target, const KeptFrames* kept = nullptr);

/// The latest committed segment of a stream: its sequence and its stored header.
struct StreamHead {
    std::uint64_t sequence = 0;
    SegmentHeader header;
};

/// The segment about to be written: its sequence, the index it takes in its frame, and the scope it is encoded in.
struct WriteScope {
    std::uint64_t sequence = 0;
    std::uint64_t index_in_frame = 0;
    StreamScope   scope;
};

/// Whether a segment at `sequence` can be read: a sequence has a successor unless it is the largest one, whose frame
/// position the reads refuse (FrameBroken). The writes refuse to plan a segment this is false for.
NEOGRAPH_PROGRAM_API bool sequence_has_successor(std::uint64_t sequence) noexcept;

/// The scope of the next segment of a stream, built by the walk build_scope makes, so that the writer and the readers
/// agree by construction on what a segment may name by id. `head` is the stream's latest committed segment, or none for
/// a stream without one; `profile_id` is the profile the next segment will be written under; `starts_frame` is a declared
/// cause that starts a frame. The index is 0 for the first segment, when a frame is started, and when the head's profile
/// is of another construction than the profile (a frame never spans two constructions); otherwise it follows the head's
/// index in the restart frame size of the head's profile. A segment that is not at a frame start must be written under the
/// head's profile (a frame has one profile): FrameBroken otherwise. The frame from its start through the head, and the
/// stream's first segment, are fetched in one call (none when there is nothing to fetch), and the fetched head header
/// must equal the given one (BadScope otherwise). FrameBroken when the head's sequence has no successor or a segment is
/// not held; BadFramePosition when the head's index is not a position of its profile's frame; the refusals of
/// build_scope otherwise.
NEOGRAPH_PROGRAM_API WriteScope build_write_scope(const StreamReadEnv& env, SegmentSource& source, StreamKind kind,
                                                  std::uint64_t subject, const std::optional<StreamHead>& head,
                                                  std::uint64_t profile_id, bool starts_frame,
                                                  std::uint64_t initial_sequence = 1);

/// The segment about to be written, as checked runs, with the frame the scope was made from: the stream's first segment
/// and, when index_in_frame is not 0, the segments of the open frame through the head. Writing the segment with visible
/// run R makes the frame {first (or R for first_sequence), runs + R} when index_in_frame is not 0, and {first, {R}}
/// at a frame start; that is what a holder keeps for the new head.
struct CheckedWriteScope {
    std::uint64_t                   sequence = 0;
    std::uint64_t                   index_in_frame = 0;
    CheckedScope                    scope;
    CheckedFrame                    frame;
    std::vector<FrameSegmentDigest> frame_digests;
};

/// build_write_scope with the result as checked runs, and `kept` asked for the head's frame (a frame it answers replaces
/// the fetch and the walk). The refusals of build_write_scope, in the same order, whether or not a frame is kept.
NEOGRAPH_PROGRAM_API CheckedWriteScope build_write_state(const StreamReadEnv& env, SegmentSource& source, StreamKind kind,
                                                         std::uint64_t subject, const std::optional<StreamHead>& head,
                                                         std::uint64_t profile_id, bool starts_frame,
                                                         const KeptFrames* kept = nullptr,
                                                         std::uint64_t     initial_sequence = 1);

/// One segment of a replay: what the decoder needs to add it, and the scope it was decoded in.
struct ReplayedSegment {
    std::uint64_t                sequence = 0;
    SegmentHeader                header;
    StreamScope                  scope;    // equal to build_scope's for the same segment
    std::vector<SegmentEntry>    entries;
    std::vector<TransactionPeer> peers;    // the segment's column; empty for a segment without one
};

/// One segment of a replay holding the checked scope directly so callers avoid re-checking visible entries.
struct CheckedReplayedSegment {
    std::uint64_t                sequence = 0;
    SegmentHeader                header;
    CheckedScope                 scope;
    std::vector<SegmentEntry>    entries;
    std::vector<TransactionPeer> peers;
};

/// The segments of one stream in sequence order from 1 through `head_sequence`, each decoded in the scope built from the
/// segments already read, so that a frame is fetched and decompressed once. A frame of the streamed construction is
/// fetched in one call after its first segment, as many segments as its profile's restart frame size says, fewer at the
/// stream's head; a segment of the uncompressed construction is fetched alone. A segment that is not held is
/// FrameBroken. A frame ends at its restart frame size or where the next header's index is 0. The refusals of
/// build_scope otherwise. A `next()` that throws changes nothing, and every later call throws the same refusal again
/// (a failure that is not a RecordV3Error is AllocationFailed for an allocation and FrameBroken otherwise): a replay
/// does not continue after a refusal. A head sequence with no successor is FrameBroken at construction. The replay
/// keeps a copy of the environment; the objects the environment points to, and the source, must outlive it.
class NEOGRAPH_PROGRAM_API StreamReplay {
public:
    StreamReplay(const StreamReadEnv& env, SegmentSource& source, StreamKind kind, std::uint64_t subject,
                 std::uint64_t head_sequence, std::optional<std::uint64_t> first_sequence = std::nullopt);
    ~StreamReplay();
    StreamReplay(const StreamReplay&) = delete;
    StreamReplay& operator=(const StreamReplay&) = delete;
    StreamReplay(StreamReplay&&) noexcept;
    StreamReplay& operator=(StreamReplay&&) noexcept;

    /// The next segment, or nothing after the head. The environment and the source must outlive the replay.
    std::optional<ReplayedSegment> next();
    /// As `next()`, keeping the checked scope so callers avoid re-checking visible entries.
    std::optional<CheckedReplayedSegment> next_checked();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Decodes arbitrary frames of one stream and keeps the most recently decoded frame (plus segment 1) so
/// sequential or backward scans fetch and verify each needed frame once.
class NEOGRAPH_PROGRAM_API StreamFrameReader {
public:
    StreamFrameReader(const StreamReadEnv& env, SegmentSource& source, StreamKind kind, std::uint64_t subject,
                      bool as_peer = false, std::optional<std::uint64_t> first_sequence = std::nullopt);
    ~StreamFrameReader();
    StreamFrameReader(const StreamFrameReader&) = delete;
    StreamFrameReader& operator=(const StreamFrameReader&) = delete;
    StreamFrameReader(StreamFrameReader&&) noexcept;
    StreamFrameReader& operator=(StreamFrameReader&&) noexcept;

    [[nodiscard]] CheckedReplayedSegment read(std::uint64_t sequence);
    [[nodiscard]] bool                   last_target_absent() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace neograph::program::detail::record_v3
