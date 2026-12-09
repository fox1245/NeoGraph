#pragma once

#include "../core/sha256.h"
#include "record_v3_error.h"

#include <neograph/api.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace neograph::program::detail::record_v3 {

enum class CodecConstruction : std::uint8_t { None, StreamedZstd };

/// One codec the record schema data declares: its id and how it builds a body, and whether this build can write and
/// read a body of that construction.
struct CodecDeclaration {
    std::uint64_t     id = 0;
    CodecConstruction construction = CodecConstruction::None;
    bool              encodes = false;  // this build writes the construction
    bool              decodes = false;  // this build reads the construction
};

/// What a build can do with a codec construction.
struct BuildCapability {
    bool encodes = false;
    bool decodes = false;
};

/// The one place that says whether this build can encode and decode a construction: the uncompressed one always,
/// the streamed one when the build has the compression library.
NEOGRAPH_PROGRAM_API BuildCapability build_capability(CodecConstruction construction) noexcept;

/// The declared inputs of the container. Every value comes from the record schema data or the store's
/// configuration.
struct ContainerRules {
    std::vector<std::uint64_t>    container_versions;  // the container versions this code reads and writes
    std::vector<CodecDeclaration> codecs;              // the declared codec registry
    std::uint64_t                 max_body_bytes = 0;  // the decoder maximum of a decompressed body
    std::size_t                   max_depth = 0;       // the nesting bound of one entry's tuple item
    std::vector<std::uint64_t>    field_table_versions;  // the field table versions this code reads
    std::uint64_t                 write_field_table_version = 0;  // the one version this code writes
    std::uint64_t                 write_container_version = 0;    // the container version this code writes
    std::uint64_t                 max_restart_frame_k = 0;  // the largest restart frame size a profile may declare;
                                                            // 0 accepts none
};

/// One row of a store's append-only codec profile table.
struct CodecProfile {
    std::uint64_t                container_version = 0;
    std::uint64_t                field_table_version = 0;
    std::uint64_t                codec_id = 0;
    std::optional<std::uint64_t> dictionary_id;   // none for a construction without a dictionary
    std::optional<std::uint64_t> window_log;      // none for a construction without a window
    std::optional<std::int64_t>  level;           // the frames' compression level; none for a construction without one
    std::optional<std::uint64_t> restart_frame_k; // the segments one frame holds; every construction declares it
    bool operator==(const CodecProfile&) const = default;
};

class NEOGRAPH_PROGRAM_API CodecProfileTable {
public:
    /// The profile is checked; then the id of an equal profile when the table has one, otherwise the profile is
    /// appended and its id is the table's size before the append. Ids are dense from 0 and never reused. The check
    /// refuses with UnknownContainerVersion, UnknownCodec and UnknownFieldTableVersion (a version the rules do not
    /// read) as restore does, and with BadProfile: a profile of the None construction that declares a dictionary, a
    /// window or a level, or lacks a restart frame size; a profile of the streamed construction that lacks one of them;
    /// a profile of either construction whose restart frame size is 0 or above rules.max_restart_frame_k; or, in a build
    /// with the compression library, a streamed profile whose level is outside the bounds the library reports. It refuses with CodecUnavailable a construction the rules do not declare as encoded by
    /// this build, and with UnknownFieldTableVersion a profile whose field table version is not the one the rules
    /// write: a profile of an older readable version is never handed to a writer, whether the table holds an equal
    /// profile or not.
    std::uint64_t intern(const CodecProfile& profile, const ContainerRules& rules);
    /// A table read back from a store, checked in order: the container version and the codec are declared, the
    /// field table version is one the rules read, a profile declares exactly the parameters its construction takes,
    /// the rules declare the construction as decoded by this build (CodecUnavailable), and two equal profiles are
    /// refused with BadProfile, and so is a restart frame size above rules.max_restart_frame_k. The values a frame is
    /// written with (the level's bounds, a restart frame size of 0) and the write version are not checked, since
    /// decoding reads neither; intern and the writer check them.
    static CodecProfileTable restore(std::vector<CodecProfile> stored, const ContainerRules& rules);
    /// UnknownProfile when no profile has the id.
    [[nodiscard]] const CodecProfile& at(std::uint64_t profile_id) const;
    [[nodiscard]] std::span<const CodecProfile> profiles() const noexcept;

private:
    std::vector<CodecProfile> profiles_;
};

/// The construction a declared codec id names. UnknownCodec when the rules do not declare it.
NEOGRAPH_PROGRAM_API CodecConstruction codec_construction(std::uint64_t codec_id, const ContainerRules& rules);

/// Whether a profile may be written under by these rules, checked in this order. The profile's container version is
/// one the rules declare (the rules name no separate write version: the versions they list are read and written),
/// else UnknownContainerVersion. Its codec is declared, else UnknownCodec, and the declaration says this build
/// encodes the construction, else CodecUnavailable. Its field table version is the one the rules write, else
/// UnknownFieldTableVersion. A profile a table restored from a store holds may fail this and still be read. Every
/// function that writes under a profile id calls this before it touches a cache or produces bytes.
NEOGRAPH_PROGRAM_API void require_writable_profile(const CodecProfile& profile, const ContainerRules& rules);

struct SegmentHeader {
    std::uint64_t profile_id = 0;      // slot 0: the codec profile id
    std::uint64_t index_in_frame = 0;  // slot 1: 0 starts a restart frame
    std::uint64_t entry_count = 0;     // slot 2
    std::uint64_t body_length = 0;     // slot 3: the decompressed body length in bytes
    bool operator==(const SegmentHeader&) const = default;
};

NEOGRAPH_PROGRAM_API std::string encode_segment_header(const SegmentHeader& header);
NEOGRAPH_PROGRAM_API SegmentHeader decode_segment_header(std::string_view bytes);

/// The length of an own id: the SHA-256 digest size in bytes.
inline constexpr std::size_t kOwnIdBytes =
    std::tuple_size_v<decltype(neograph::detail::sha256_digest(std::string_view{}))>;

struct SegmentEntry {
    std::uint64_t              format_code = 0;
    std::uint64_t              storage_schema_version = 0;
    std::optional<std::string> own_id;  // exactly kOwnIdBytes raw bytes, or none for a format without an own id
    std::string                tuple;   // the bytes of exactly one CBOR item
    bool operator==(const SegmentEntry&) const = default;
};

struct Segment {
    std::string header;  // encode_segment_header bytes
    std::string body;    // the codec's output; for codec construction None, the raw CBOR sequence
    bool operator==(const Segment&) const = default;
};

struct DecodedSegment {
    SegmentHeader             header;
    CodecProfile              profile;
    std::vector<SegmentEntry> entries;
};

NEOGRAPH_PROGRAM_API void append_segment_entry(std::string& body, const SegmentEntry& entry,
                                               const ContainerRules& rules);
NEOGRAPH_PROGRAM_API std::vector<SegmentEntry> decode_segment_entries(std::string_view body,
                                                                      std::uint64_t entry_count,
                                                                      const ContainerRules& rules);
/// encode_segment and decode_segment refuse an index_in_frame that is not below the restart frame size of the segment's
/// profile with BadFramePosition (after the checks of the profile and the construction), before they read an entry.
NEOGRAPH_PROGRAM_API Segment encode_segment(std::uint64_t profile_id, std::uint64_t index_in_frame,
                                            const std::vector<SegmentEntry>& entries,
                                            const CodecProfileTable& profiles, const ContainerRules& rules);
NEOGRAPH_PROGRAM_API DecodedSegment decode_segment(const Segment& segment, const CodecProfileTable& profiles,
                                                   const ContainerRules& rules);
[[nodiscard]] NEOGRAPH_PROGRAM_API std::string segment_digest(const Segment& segment);

struct FrameSegmentDigest {
    std::uint64_t sequence = 0;
    std::string   digest;
    bool          operator==(const FrameSegmentDigest&) const = default;
};

/// The index the next segment of a stream takes in its restart frame.
/// previous: the index of the stream's latest committed segment, or none for the stream's first segment.
/// starts_frame: a declared cause that starts a frame; the caller passes it.
NEOGRAPH_PROGRAM_API std::uint64_t next_index_in_frame(std::optional<std::uint64_t> previous,
                                                       std::uint64_t restart_frame_k, bool starts_frame);
/// The sequence of the segment that starts the frame of the segment at `sequence`: sequence - index_in_frame.
NEOGRAPH_PROGRAM_API std::uint64_t frame_start_sequence(std::uint64_t sequence, std::uint64_t index_in_frame);
/// Checks the headers of one frame, from its start to a target, in sequence order: the indexes are 0, 1, 2, ...
NEOGRAPH_PROGRAM_API void check_frame_chain(std::span<const SegmentHeader> from_frame_start);

}  // namespace neograph::program::detail::record_v3
