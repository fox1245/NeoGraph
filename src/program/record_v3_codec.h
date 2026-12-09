#pragma once

#include "record_v3_dictionary.h"
#include "record_v3_error.h"
#include "record_v3_segment.h"

#include <neograph/api.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::program::detail::record_v3 {

/// The inputs a frame compressor is started with: the compression level, the window log and the restart frame K,
/// the number of segments one zstd frame holds. A frame can be continued only by a context built with the same
/// level, window and dictionary as its earlier segments, and it ends at its K's last position, so a streamed profile
/// declares the level, the window and K.
struct CodecSettings {
    int           level = 0;
    std::uint64_t window_log = 0;
    std::uint64_t restart_frame_k = 0;
    bool operator==(const CodecSettings&) const = default;
};

/// Refuses a level or a window log outside the bounds the library reports, and a K of zero, with BadProfile.
NEOGRAPH_PROGRAM_API void validate_codec_settings(const CodecSettings& settings);

/// One zstd frame of a stream. At construction the context is created with the window log set, the frame is
/// started (a session-only reset) and the level's digested compression dictionary is referenced. That dictionary is
/// owned by the DictionarySet passed in, so a compressor constructed directly needs that set to outlive it; a
/// compressor the writer's entry point builds, and one a cache holds or hands out, shares ownership of the cache's
/// set. The constructor refuses as validate_codec_settings does, UnknownProfile when the set holds no dictionary of
/// the id, AllocationFailed when the library cannot create the context, and BadProfile when the library reports
/// another error. When a compression call fails the context cannot continue: every later append and memory_bytes
/// refuse FrameBroken and the cache does not keep it. A moved-from compressor has no position, reports ended(), a
/// zero dictionary id, default settings, no frame profile and zero memory, and its append refuses FrameBroken.
class NEOGRAPH_PROGRAM_API FrameCompressor {
public:
    FrameCompressor(const DictionarySet& dictionaries, std::uint32_t dictionary_id,
                    const CodecSettings& settings);
    ~FrameCompressor();
    FrameCompressor(const FrameCompressor&) = delete;
    FrameCompressor& operator=(const FrameCompressor&) = delete;
    FrameCompressor(FrameCompressor&& other) noexcept;
    FrameCompressor& operator=(FrameCompressor&& other) noexcept;

    /// The stored bytes of the segment at `index_in_frame`, which must be the position the frame has reached:
    /// one compression call sequence with a flush, and with the end at the frame's last position. FrameBroken when
    /// the index is not the next position, the frame has ended, the compressor was moved from, or an earlier
    /// compression call failed. BodyTooLarge when the library gives no compression bound for the body or the output
    /// does not fit the addressable size. AllocationFailed when the library cannot allocate for a compression call,
    /// and BadProfile when it reports another error; the compressor then cannot continue.
    std::string append(std::uint64_t index_in_frame, std::string_view raw_body);

    /// The index the frame's next segment takes; zero for a moved-from compressor.
    [[nodiscard]] std::uint64_t position() const noexcept;
    /// Whether the frame's last position has been compressed; true for a moved-from compressor.
    [[nodiscard]] bool ended() const noexcept;
    /// The id of the digested compression dictionary the frame references; zero for a moved-from compressor.
    [[nodiscard]] std::uint32_t dictionary_id() const noexcept;
    /// The settings the frame was started with; default settings for a moved-from compressor.
    [[nodiscard]] CodecSettings settings() const noexcept;
    /// The profile the frame's segments are written under: the profile of the frame's first segment that
    /// encode_streamed_segment encoded, or the profile the writer's entry point gave a re-fed or cached frame. None
    /// for a frame that has neither, and for a moved-from compressor.
    [[nodiscard]] std::optional<std::uint64_t> frame_profile() const noexcept;
    /// The memory the context holds, as the library reports it. The referenced dictionary's memory is not counted.
    /// Zero for a moved-from compressor. FrameBroken when an earlier compression call failed. BadProfile when the
    /// library reports an error.
    [[nodiscard]] std::uint64_t memory_bytes() const;
    /// Whether the context can continue. False after a compression call failed and for a moved-from compressor.
    [[nodiscard]] bool usable() const noexcept;

    /// The number of compression calls this compressor made into the library; zero for a moved-from compressor.
    [[nodiscard]] std::size_t compression_call_count() const noexcept;
    /// Makes the next compression call report a library error before it reaches the library, so the compressor
    /// cannot continue. A moved-from compressor is unchanged.
    void fail_next_compression() noexcept;

private:
    friend class ContextCache;
    friend struct CodecAccess;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// A frame compressor positioned after `committed_raw_bodies`: a fresh frame with the given dictionary and settings,
/// re-fed those bodies at positions 0, 1, ... in order, their emitted bytes discarded. The segment appended next at
/// position committed_raw_bodies.size() emits the bytes a compressor that held the frame through those bodies emits.
/// The returned compressor references the set's digested dictionary, so the DictionarySet must outlive it. Its frame
/// has no profile.
/// UnknownProfile, AllocationFailed and BadProfile: as the constructor and append. FrameBroken: the bodies fill or
/// overfill the frame.
NEOGRAPH_PROGRAM_API FrameCompressor refeed_frame(const DictionarySet& dictionaries, std::uint32_t dictionary_id,
                                                  const CodecSettings& settings,
                                                  std::span<const std::string> committed_raw_bodies);

/// The committed position of a stream: the sequence of the stream's last committed segment and an opaque token of
/// the stream's head after that commit, which the caller gives. A stream without a committed segment has no
/// position.
struct StreamPosition {
    std::uint64_t committed_sequence = 0;
    std::string   head_id;
    bool operator==(const StreamPosition& other) const = default;
};

/// The key of a cached frame context: the stream key and the committed position the context ends at. The cache
/// keeps one entry per stream key; a take at another position of that stream is a miss and destroys the entry.
struct StreamContextKey {
    std::string    key;
    StreamPosition position;
    bool operator==(const StreamContextKey& other) const = default;
};

/// A bounded cache of frame contexts, one per stream key. The cache is constructed with the dictionary set every
/// context in it is built from and keeps the set alive; the constructor refuses a null set with BadProfile. The
/// writer takes the set from the cache. A context the cache keeps shares ownership of the set, so a context taken
/// out of the cache keeps the set alive after the cache is gone. A caller takes a context out for a key and owns
/// it; the caller then promotes it back at the committed position the segment ends at, or drops it. A promote
/// replaces the stream's entry. The cache is safe for concurrent callers. The budget is the total memory the held
/// contexts may use: a promote that exceeds the budget evicts the least recently promoted contexts first, in a
/// deterministic order; a context whose memory alone exceeds the budget is not retained. A take is a hit or a
/// miss; a drop and a clear are not evictions. The cache counts hits, misses and evictions. A moved-from cache
/// holds nothing: its size, bytes, budget and counters are zero, take returns no context, promote, drop and clear
/// are no-ops, and dictionaries() refuses FrameBroken.
class NEOGRAPH_PROGRAM_API ContextCache {
public:
    ContextCache(std::shared_ptr<const DictionarySet> dictionaries, std::uint64_t budget_bytes);
    ~ContextCache();
    ContextCache(const ContextCache&) = delete;
    ContextCache& operator=(const ContextCache&) = delete;
    ContextCache(ContextCache&& other) noexcept;
    ContextCache& operator=(ContextCache&& other) noexcept;

    /// The dictionary set the cache holds and the contexts in it were built from. FrameBroken when the cache was
    /// moved from.
    [[nodiscard]] const DictionarySet& dictionaries() const;

    /// The context at the key, removed from the cache. An entry for the same stream at another position is
    /// destroyed and the take is a miss. A hit counts; a miss returns nullopt. A moved-from cache returns no
    /// context.
    std::optional<FrameCompressor> take(const StreamContextKey& key);

    /// Promotes a context to the stream's entry at the key's position, replacing any entry for the stream. Before
    /// the context is kept its output scratch is released and the cache charges the memory the library reports at
    /// that moment. A context whose frame ended, that cannot continue after a failed compression call, or that was
    /// built from another dictionary set than the cache's is not kept: the stream's entry is replaced with nothing
    /// and no eviction is counted. The cache evicts least recently promoted contexts until the budget holds; a
    /// context whose memory alone exceeds the budget is not retained and counts as an eviction. A moved-from cache
    /// is not changed.
    void promote(const StreamContextKey& key, FrameCompressor context);

    /// Drops the stream's entry, if any. A drop is not an eviction.
    bool drop(std::string_view stream_key);

    /// Removes every context. A clear is not an eviction.
    void clear();

    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] std::uint64_t bytes() const;
    [[nodiscard]] std::uint64_t budget_bytes() const;
    [[nodiscard]] std::size_t hit_count() const;
    [[nodiscard]] std::size_t miss_count() const;
    [[nodiscard]] std::size_t eviction_count() const;

private:
    friend struct CodecAccess;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// A handle from a streamed segment write: the stored segment, its sequence and the frame compressor positioned
/// after it, which shares ownership of the cache's dictionary set. The caller promotes the context into the cache
/// after the commit is Published, and drops it on every other exit. Dropping the handle discards the context. A
/// handle that is destroyed unresolved discards its context; the write took the stream's entry out of the cache
/// or, at a frame start, destroyed it, so no entry of the stream is left behind. The cache object must outlive a
/// promote call; when it was reassigned meanwhile, its new set is not the context's, and the promote keeps nothing.
/// A moved-from handle reports index zero, sequence zero and no next position, an empty segment, and its promote
/// and drop are no-ops.
class NEOGRAPH_PROGRAM_API StreamWriteHandle {
public:
    StreamWriteHandle(ContextCache& cache, std::string stream_key, std::uint64_t sequence, FrameCompressor compressor,
                      Segment segment, std::uint64_t index_in_frame, bool frame_ended);
    ~StreamWriteHandle();
    StreamWriteHandle(const StreamWriteHandle&) = delete;
    StreamWriteHandle& operator=(const StreamWriteHandle&) = delete;
    StreamWriteHandle(StreamWriteHandle&& other) noexcept;
    StreamWriteHandle& operator=(StreamWriteHandle&& other) noexcept;

    /// The stored segment; an empty segment for a moved-from handle.
    [[nodiscard]] const Segment& segment() const noexcept;
    /// The segment's position in its frame; zero for a moved-from handle.
    [[nodiscard]] std::uint64_t index_in_frame() const noexcept;
    /// The sequence of the segment: the stated committed sequence plus one, or zero for a stream's first segment;
    /// zero for a moved-from handle.
    [[nodiscard]] std::uint64_t sequence() const noexcept;
    /// Whether the frame has a position after this segment; false for a moved-from handle.
    [[nodiscard]] bool has_next_position() const noexcept;

    /// Promotes the context into the cache at the committed position the segment's commit produced: the segment's
    /// sequence and the token of the stream's head after that commit. The cache entry records that position. A
    /// handle whose segment ended the frame keeps nothing: the stream's entry is replaced with nothing and promote
    /// does not throw. FrameBroken when the position's sequence is not the segment's sequence. An already resolved
    /// handle and a moved-from handle are no-ops. A promote that throws leaves the handle resolved with its context
    /// discarded.
    void promote(const StreamPosition& committed);
    /// Drops the context without caching it. An already resolved handle and a moved-from handle are no-ops.
    void drop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// The writer's one entry point for a streamed segment. The cache supplies the dictionary set and holds the
/// contexts; the profile supplies the level, the window log, the dictionary and K. The entry point takes the stream
/// key, the token of the stream's head the caller read with the committed position, the committed position's
/// sequence, its index in the frame and its profile (all three from the committed segment, or none for a stream
/// without one), and a callback that returns the frame's committed raw bodies. The committed segment's profile's K
/// says whether the committed segment ended its frame: then the segment starts a frame, under any profile;
/// otherwise it continues the frame and must name the committed segment's profile, since a frame has one profile.
/// A committed segment whose profile is not of the streamed construction (codec 0) has no frame: the segment starts
/// one, under any streamed profile, whatever index the committed segment states.
/// A segment at a frame start destroys the stream's cache entry and starts a fresh frame. Otherwise a context is
/// taken for the committed position. A taken context is continued only when it is usable and has the profile's
/// dictionary and settings, the stated position and, when it has one, the frame profile; any other taken context
/// is destroyed, and the take still counts as a hit. On a miss or a destroyed context, and only then, the callback
/// supplies the bodies for a re-feed. So a held context and a re-feed give the same outcome. The entries are
/// encoded at the next index and returned with a handle that promotes the context at the segment's sequence or
/// drops it. The head token is used only for the take.
/// UnknownProfile: no profile or dictionary has the id, or no profile has the committed profile id.
/// The profile is written under only when require_writable_profile accepts it, checked before the cache is touched:
/// UnknownContainerVersion (the profile's version is not declared), UnknownCodec, CodecUnavailable (the rules do not
/// declare the construction as encoded) and UnknownFieldTableVersion (a version other than the one the rules write).
/// A profile of a restored table that fails it is read and never written under. The committed segment's profile is
/// only read. CodecUnavailable: also the profile's construction is not the streamed one. BadProfile: the profile
/// lacks a dictionary, a window, a level or a non-zero K, the level or the window is outside the library's bounds,
/// or the committed segment's profile is of the streamed construction and declares no non-zero K.
/// FrameBroken: the committed sequence, index and profile are not all stated or all absent, the committed sequence
/// has no successor, the committed index is not a position of the committed profile's frame, a segment that is not
/// a frame start names another profile than the committed segment's, the callback's bodies do not fill the stated
/// position, or the cache was moved from. BodyTooLarge: the raw body is above max_body_bytes. AllocationFailed: as
/// FrameCompressor.
NEOGRAPH_PROGRAM_API StreamWriteHandle write_streamed_segment(
    ContextCache& cache, const CodecProfileTable& profiles, const ContainerRules& rules,
    std::string_view stream_key, std::string_view head_id, std::optional<std::uint64_t> committed_sequence,
    std::optional<std::uint64_t> committed_index_in_frame, std::optional<std::uint64_t> committed_profile_id,
    std::uint64_t profile_id, const std::function<std::vector<std::string>()>& committed_raw_bodies,
    const std::vector<SegmentEntry>& entries);

/// Same as `write_streamed_segment`, recording explicit `next_sequence` on the returned handle when starting a fresh
/// 1-based or v2-seeded stream (`committed_sequence` absent), and verifying `next_sequence == *committed_sequence + 1`
/// when `committed_sequence` is present.
NEOGRAPH_PROGRAM_API StreamWriteHandle write_streamed_segment_for_sequence(
    ContextCache& cache, const CodecProfileTable& profiles, const ContainerRules& rules,
    std::string_view stream_key, std::string_view head_id, std::uint64_t next_sequence,
    std::optional<std::uint64_t> committed_sequence, std::optional<std::uint64_t> committed_index_in_frame,
    std::optional<std::uint64_t> committed_profile_id, std::uint64_t profile_id,
    const std::function<std::vector<std::string>()>& committed_raw_bodies,
    const std::vector<SegmentEntry>& entries);

/// A segment's stored bytes, the decompressed length its header states, and the position in its frame.
struct FrameSegmentBytes {
    std::uint64_t    raw_length = 0;
    std::string_view stored;
    std::uint64_t    index_in_frame = 0;
};

/// The raw bodies of the segments from position 0 through `target`, in order. The profile names the dictionary the
/// frame references and the largest window it may need; no level and no restart frame size are inputs, and the
/// profile's level and K are not read. The context references the digested decompression dictionary once and
/// decompresses from the frame's start. Each segment is decoded into its own buffer of the stated length, so the
/// body memory follows the segments actually decoded, and a segment is refused before anything is allocated for it
/// when its stored bytes are empty and its stated length is not 0. The context also holds the library's window
/// buffer, sized from the frame header: for a frame whose header states no content size, which is every frame the
/// writer starts with a K above 1, the window the header declares plus two blocks, and the profile's window log is
/// the only bound on that window; for a frame whose header states its content size, no more than that size. That
/// memory does not depend on the stated lengths or max_body_bytes. A segment whose stored bytes are empty holds an
/// empty body;
/// such a frame has the frame header in its first segment that has bytes. A segment whose stated length is 0 and
/// whose stored bytes are not empty must hold the frame's end. Exactly one zstd frame spans the segments, and it
/// ends only at the target segment's end.
/// UnknownProfile: the set holds no dictionary of the profile's id. BadProfile: the profile lacks a dictionary or a
/// window, the window is outside the bounds the library accepts, or a frame needs a larger window than the
/// profile's. FrameBroken: fewer segments than the target needs, a stated position is not its slot, or the zstd frame
/// ends before the last byte of a segment, whatever its stated length, or at a segment before the target.
/// CorruptBody: the library refused the bytes. AllocationFailed: the library could not allocate the context or its
/// buffers, whatever the bytes. IdMismatch: the frame names another dictionary id. BodyTooLarge: a
/// stated length is above `max_body_bytes`. BodyLengthMismatch: a body's decompressed length differs from its
/// stated length, a segment with no stored bytes states a length other than 0, or a segment that states a length
/// of 0 holds bytes but not the frame's end.
NEOGRAPH_PROGRAM_API std::vector<std::string> read_frame(const DictionarySet& dictionaries,
                                                         const CodecProfile& profile,
                                                         std::uint64_t max_body_bytes,
                                                         std::span<const FrameSegmentBytes> segments,
                                                         std::uint64_t target);

/// The stored segment at `index_in_frame` of a codec 1 stream: the entries' raw body compressed into the frame
/// the compressor holds. The header's body_length is the raw body's length; Segment::body is what the segment's
/// compression call emitted. A segment at index 0 gives the frame its profile; a later segment must name it.
/// UnknownProfile: no profile has the id, or the profile's dictionary id is above the 32-bit range.
/// The profile is written under only when require_writable_profile accepts it, checked before the frame is touched:
/// UnknownContainerVersion, UnknownCodec, CodecUnavailable (the rules do not declare the construction as encoded) and
/// UnknownFieldTableVersion (a version other than the one the rules write). CodecUnavailable: also the profile's
/// construction is not the streamed one. BadProfile: the profile lacks a dictionary, a window, a level or K, the
/// compressor's dictionary, window, level or K is not the profile's, or the library reports an error for the
/// compression call.
/// AllocationFailed: as FrameCompressor::append. BodyTooLarge: the raw body is above max_body_bytes. FrameBroken:
/// the index is not the compressor's next position, the compressor cannot continue after a failed compression
/// call, or the index is not 0 and the frame has no profile or another one.
NEOGRAPH_PROGRAM_API Segment encode_streamed_segment(FrameCompressor& frame, std::uint64_t profile_id,
                                                     std::uint64_t index_in_frame,
                                                     const std::vector<SegmentEntry>& entries,
                                                     const CodecProfileTable& profiles,
                                                     const ContainerRules& rules);

/// The segment at `target`, decoded from the frame's stored segments at positions 0 through target in order.
/// The frame chain is checked with check_frame_chain, every header from position 0 through the target must name the
/// target's profile, and the frame's stored bytes are read through read_frame with that profile's dictionary id and
/// window log. No level and no restart frame size are inputs, and the profile's level and K are not read.
NEOGRAPH_PROGRAM_API DecodedSegment decode_streamed_segment(const DictionarySet& dictionaries,
                                                            std::span<const Segment> frame_segments,
                                                            std::uint64_t target,
                                                            const CodecProfileTable& profiles,
                                                            const ContainerRules& rules);

}  // namespace neograph::program::detail::record_v3
