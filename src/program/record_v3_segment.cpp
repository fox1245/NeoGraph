#include "record_v3_segment.h"

#include "record_v3_cbor.h"

#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
#include <zstd.h>
#endif

#include <algorithm>
#include <utility>

namespace neograph::program::detail::record_v3 {
namespace {

constexpr std::uint64_t kHeaderSlotCount = 4;
constexpr std::uint64_t kEntrySlotCount = 4;

[[noreturn]] void fail(RecordV3ErrorCode code, std::string_view detail) {
    std::string message(to_string(code));
    message.append(": ");
    message.append(detail);
    throw RecordV3Error(code, message);
}

bool has_container_version(const ContainerRules& rules, std::uint64_t version) noexcept {
    return std::find(rules.container_versions.begin(), rules.container_versions.end(), version) !=
           rules.container_versions.end();
}

bool has_field_table_version(const ContainerRules& rules, std::uint64_t version) noexcept {
    return std::find(rules.field_table_versions.begin(), rules.field_table_versions.end(), version) !=
           rules.field_table_versions.end();
}

const CodecDeclaration& find_codec(std::uint64_t codec_id, const ContainerRules& rules) {
    for (const CodecDeclaration& declaration : rules.codecs) {
        if (declaration.id == codec_id) {
            return declaration;
        }
    }
    fail(RecordV3ErrorCode::UnknownCodec, "undeclared codec id");
}

// Whether this build has the compression library, which the streamed construction needs on both sides.
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
constexpr bool kBuildHasCompressionLibrary = true;
#else
constexpr bool kBuildHasCompressionLibrary = false;
#endif

/// What every profile is checked for, on intern and on restore: its container version and codec are declared, its
/// field table version is one the rules read, it declares exactly the parameters its construction takes, and its restart
/// frame size, which every construction declares, is not above the largest one the rules accept.
CodecConstruction validate_profile_shape(const CodecProfile& profile, const ContainerRules& rules) {
    if (!has_container_version(rules, profile.container_version)) {
        fail(RecordV3ErrorCode::UnknownContainerVersion, "undeclared container version");
    }
    const CodecConstruction construction = codec_construction(profile.codec_id, rules);
    if (!has_field_table_version(rules, profile.field_table_version)) {
        fail(RecordV3ErrorCode::UnknownFieldTableVersion, "undeclared field table version");
    }
    switch (construction) {
        case CodecConstruction::None:
            if (profile.dictionary_id.has_value() || profile.window_log.has_value() || profile.level.has_value()) {
                fail(RecordV3ErrorCode::BadProfile,
                     "uncompressed profile cannot declare a dictionary, a window or a level");
            }
            if (!profile.restart_frame_k.has_value()) {
                fail(RecordV3ErrorCode::BadProfile, "uncompressed profile requires a restart frame size");
            }
            break;
        case CodecConstruction::StreamedZstd:
            if (!profile.dictionary_id.has_value() || !profile.window_log.has_value()) {
                fail(RecordV3ErrorCode::BadProfile,
                     "streamed profile requires both a dictionary and a window");
            }
            if (!profile.level.has_value()) {
                fail(RecordV3ErrorCode::BadProfile, "streamed profile requires a compression level");
            }
            if (!profile.restart_frame_k.has_value()) {
                fail(RecordV3ErrorCode::BadProfile, "streamed profile requires a restart frame size");
            }
            break;
    }
    if (*profile.restart_frame_k > rules.max_restart_frame_k) {
        fail(RecordV3ErrorCode::BadProfile, "the restart frame size is above the largest one the rules accept");
    }
    return construction;
}

/// The rules declare the profile's construction as encoded (to write under the profile) or as decoded (to read under
/// it) by this build. The declaration is the rules'; a build fills it from build_capability.
void require_codec_available(const CodecProfile& profile, const ContainerRules& rules, bool for_writing) {
    const CodecDeclaration& declaration = find_codec(profile.codec_id, rules);
    if (for_writing ? !declaration.encodes : !declaration.decodes) {
        fail(RecordV3ErrorCode::CodecUnavailable,
             for_writing ? "this build has no encoder for the profile's codec construction"
                         : "this build has no decoder for the profile's codec construction");
    }
}

/// The values frames are written with, checked when a profile is interned: the restart frame size of either construction
/// is not 0, and a streamed profile's level is inside the bounds the compression library reports. Decoding reads
/// neither, so a table read back is not checked for them.
void validate_profile_values(const CodecProfile& profile, CodecConstruction construction) {
    if (*profile.restart_frame_k == 0) {
        fail(RecordV3ErrorCode::BadProfile, "the restart frame size must be non-zero");
    }
    if (construction != CodecConstruction::StreamedZstd) {
        return;
    }
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
    // A build without the library has no streamed encoder or decoder, so it checks only that a level is declared.
    const ZSTD_bounds level_bounds = ZSTD_cParam_getBounds(ZSTD_c_compressionLevel);
    if (ZSTD_isError(level_bounds.error)) {
        fail(RecordV3ErrorCode::BadProfile, "the library reports no compression level bounds");
    }
    if (*profile.level < level_bounds.lowerBound || *profile.level > level_bounds.upperBound) {
        fail(RecordV3ErrorCode::BadProfile, "the compression level is outside the library's bounds");
    }
#endif
}

/// BadFramePosition unless `index_in_frame` is a position of the frame the profile declares: below its restart frame size,
/// which every profile declares (BadProfile for a profile that declares none).
void check_position_in_frame(const CodecProfile& profile, std::uint64_t index_in_frame) {
    if (!profile.restart_frame_k.has_value()) {
        fail(RecordV3ErrorCode::BadProfile, "the profile declares no restart frame size");
    }
    if (index_in_frame >= *profile.restart_frame_k) {
        fail(RecordV3ErrorCode::BadFramePosition, "index_in_frame is not a position of the profile's restart frame");
    }
}

}  // namespace

BuildCapability build_capability(CodecConstruction construction) noexcept {
    switch (construction) {
        case CodecConstruction::None:
            return BuildCapability{true, true};
        case CodecConstruction::StreamedZstd:
            return BuildCapability{kBuildHasCompressionLibrary, kBuildHasCompressionLibrary};
    }
    return BuildCapability{};
}

CodecConstruction codec_construction(std::uint64_t codec_id, const ContainerRules& rules) {
    return find_codec(codec_id, rules).construction;
}

void require_writable_profile(const CodecProfile& profile, const ContainerRules& rules) {
    if (!has_container_version(rules, profile.container_version)) {
        fail(RecordV3ErrorCode::UnknownContainerVersion, "undeclared container version");
    }
    require_codec_available(profile, rules, true);
    if (profile.field_table_version != rules.write_field_table_version) {
        fail(RecordV3ErrorCode::UnknownFieldTableVersion,
             "the profile's field table version is not the one this build writes");
    }
}

std::uint64_t CodecProfileTable::intern(const CodecProfile& profile, const ContainerRules& rules) {
    // Checked before the table is searched, so a stored profile that was read back unchecked, or one of an older
    // readable field table version, is not handed out.
    const CodecConstruction construction = validate_profile_shape(profile, rules);
    require_codec_available(profile, rules, true);
    validate_profile_values(profile, construction);
    // The container version, the codec and the encoder were checked above, so only the field table version can be
    // refused here: this keeps the order of the refusals.
    require_writable_profile(profile, rules);
    for (std::size_t i = 0; i < profiles_.size(); ++i) {
        if (profiles_[i] == profile) {
            return static_cast<std::uint64_t>(i);
        }
    }
    const auto id = static_cast<std::uint64_t>(profiles_.size());
    profiles_.push_back(profile);
    return id;
}

CodecProfileTable CodecProfileTable::restore(std::vector<CodecProfile> stored, const ContainerRules& rules) {
    CodecProfileTable table;
    table.profiles_.reserve(stored.size());
    for (const CodecProfile& profile : stored) {
        (void)validate_profile_shape(profile, rules);
        require_codec_available(profile, rules, false);
        for (const CodecProfile& existing : table.profiles_) {
            if (existing == profile) {
                fail(RecordV3ErrorCode::BadProfile, "duplicate codec profile on restore");
            }
        }
        table.profiles_.push_back(profile);
    }
    return table;
}

const CodecProfile& CodecProfileTable::at(std::uint64_t profile_id) const {
    if (profile_id >= profiles_.size()) {
        fail(RecordV3ErrorCode::UnknownProfile, "unknown codec profile id");
    }
    return profiles_[static_cast<std::size_t>(profile_id)];
}

std::span<const CodecProfile> CodecProfileTable::profiles() const noexcept {
    return profiles_;
}

std::string encode_segment_header(const SegmentHeader& header) {
    std::string out;
    cbor_append_array_head(out, kHeaderSlotCount);
    cbor_append_uint(out, header.profile_id);
    cbor_append_uint(out, header.index_in_frame);
    cbor_append_uint(out, header.entry_count);
    cbor_append_uint(out, header.body_length);
    return out;
}

SegmentHeader decode_segment_header(std::string_view bytes) {
    CborReader reader(bytes);
    std::uint64_t count = 0;
    try {
        count = reader.read_array();
    } catch (const RecordV3Error& err) {
        if (err.code() == RecordV3ErrorCode::WrongMajorType) {
            fail(RecordV3ErrorCode::BadHeader, "segment header is not a CBOR array");
        }
        throw;
    }
    if (count != kHeaderSlotCount) {
        fail(RecordV3ErrorCode::BadHeader, "segment header array does not have four slots");
    }
    const auto read_slot = [&reader]() -> std::uint64_t {
        try {
            return reader.read_uint();
        } catch (const RecordV3Error& err) {
            if (err.code() == RecordV3ErrorCode::WrongMajorType) {
                fail(RecordV3ErrorCode::BadHeader, "segment header slot is not an unsigned integer");
            }
            throw;
        }
    };
    SegmentHeader header;
    header.profile_id = read_slot();
    header.index_in_frame = read_slot();
    header.entry_count = read_slot();
    header.body_length = read_slot();
    if (!reader.at_end()) {
        fail(RecordV3ErrorCode::TrailingBytes, "trailing bytes after segment header");
    }
    return header;
}

void append_segment_entry(std::string& body, const SegmentEntry& entry, const ContainerRules& rules) {
    if (entry.own_id.has_value() && entry.own_id->size() != kOwnIdBytes) {
        fail(RecordV3ErrorCode::BadOwnId, "entry own_id length differs from digest size");
    }
    if (entry.tuple.empty()) {
        fail(RecordV3ErrorCode::BadEntry, "entry tuple is empty");
    }
    CborReader tuple_reader(entry.tuple);
    (void)tuple_reader.read_item(rules.max_depth);
    if (!tuple_reader.at_end()) {
        fail(RecordV3ErrorCode::BadEntry, "entry tuple has trailing bytes after one CBOR item");
    }
    cbor_append_array_head(body, kEntrySlotCount);
    cbor_append_uint(body, entry.format_code);
    cbor_append_uint(body, entry.storage_schema_version);
    if (entry.own_id.has_value()) {
        cbor_append_bytes(body, *entry.own_id);
    } else {
        cbor_append_null(body);
    }
    body.append(entry.tuple);
}

std::vector<SegmentEntry> decode_segment_entries(std::string_view body,
                                                 std::uint64_t entry_count,
                                                 const ContainerRules& rules) {
    // The vector grows only as entries are parsed, so its memory follows the bytes read, never the declared count.
    std::vector<SegmentEntry> entries;
    CborReader reader(body);
    for (std::uint64_t i = 0; i < entry_count; ++i) {
        if (reader.at_end()) {
            fail(RecordV3ErrorCode::EntryCountMismatch, "segment body ends before declared entry count");
        }
        std::uint64_t slot_count = 0;
        try {
            slot_count = reader.read_array();
        } catch (const RecordV3Error& err) {
            if (err.code() == RecordV3ErrorCode::WrongMajorType) {
                fail(RecordV3ErrorCode::BadEntry, "segment entry is not a CBOR array");
            }
            throw;
        }
        if (slot_count != kEntrySlotCount) {
            fail(RecordV3ErrorCode::BadEntry, "segment entry array does not have four elements");
        }
        const auto read_uint_slot = [&reader]() -> std::uint64_t {
            try {
                return reader.read_uint();
            } catch (const RecordV3Error& err) {
                if (err.code() == RecordV3ErrorCode::WrongMajorType) {
                    fail(RecordV3ErrorCode::BadEntry, "segment entry integer slot has wrong major type");
                }
                throw;
            }
        };
        SegmentEntry entry;
        entry.format_code = read_uint_slot();
        entry.storage_schema_version = read_uint_slot();
        if (reader.next_is_null()) {
            reader.read_null();
        } else {
            std::string_view own_id_bytes;
            try {
                own_id_bytes = reader.read_bytes();
            } catch (const RecordV3Error& err) {
                if (err.code() == RecordV3ErrorCode::WrongMajorType) {
                    fail(RecordV3ErrorCode::BadEntry, "segment entry own_id is neither bytes nor null");
                }
                throw;
            }
            if (own_id_bytes.size() != kOwnIdBytes) {
                fail(RecordV3ErrorCode::BadOwnId, "segment entry own_id length differs from digest size");
            }
            entry.own_id = std::string(own_id_bytes);
        }
        entry.tuple = std::string(reader.read_item(rules.max_depth));
        entries.push_back(std::move(entry));
    }
    if (!reader.at_end()) {
        fail(RecordV3ErrorCode::EntryCountMismatch, "segment body has bytes after declared entry count");
    }
    return entries;
}

Segment encode_segment(std::uint64_t profile_id, std::uint64_t index_in_frame,
                       const std::vector<SegmentEntry>& entries,
                       const CodecProfileTable& profiles, const ContainerRules& rules) {
    const CodecProfile& profile = profiles.at(profile_id);
    require_writable_profile(profile, rules);
    if (codec_construction(profile.codec_id, rules) != CodecConstruction::None) {
        fail(RecordV3ErrorCode::CodecUnavailable, "this build has no encoder for the profile's codec construction");
    }
    check_position_in_frame(profile, index_in_frame);
    std::string body;
    for (const SegmentEntry& entry : entries) {
        append_segment_entry(body, entry, rules);
    }
    if (body.size() > rules.max_body_bytes) {
        fail(RecordV3ErrorCode::BodyTooLarge, "encoded segment body exceeds max_body_bytes");
    }
    const SegmentHeader header{profile_id, index_in_frame, entries.size(), body.size()};
    return Segment{encode_segment_header(header), std::move(body)};
}

DecodedSegment decode_segment(const Segment& segment, const CodecProfileTable& profiles,
                              const ContainerRules& rules) {
    const SegmentHeader header = decode_segment_header(segment.header);
    const CodecProfile& profile = profiles.at(header.profile_id);
    if (!has_container_version(rules, profile.container_version)) {
        fail(RecordV3ErrorCode::UnknownContainerVersion, "undeclared container version");
    }
    if (codec_construction(profile.codec_id, rules) != CodecConstruction::None) {
        fail(RecordV3ErrorCode::CodecUnavailable, "this build has no decoder for the profile's codec construction");
    }
    check_position_in_frame(profile, header.index_in_frame);
    if (header.body_length > rules.max_body_bytes) {
        fail(RecordV3ErrorCode::BodyTooLarge, "segment header body_length exceeds max_body_bytes");
    }
    if (segment.body.size() != header.body_length) {
        fail(RecordV3ErrorCode::BodyLengthMismatch, "segment body size differs from header body_length");
    }
    std::vector<SegmentEntry> entries = decode_segment_entries(segment.body, header.entry_count, rules);
    return DecodedSegment{header, profile, std::move(entries)};
}

std::uint64_t next_index_in_frame(std::optional<std::uint64_t> previous,
                                  std::uint64_t restart_frame_k, bool starts_frame) {
    if (restart_frame_k == 0) {
        fail(RecordV3ErrorCode::BadFramePosition, "restart_frame_k must be non-zero");
    }
    if (!previous.has_value() || starts_frame) {
        return 0;
    }
    if (*previous < restart_frame_k - 1) {
        return *previous + 1;
    }
    return 0;
}

std::uint64_t frame_start_sequence(std::uint64_t sequence, std::uint64_t index_in_frame) {
    if (index_in_frame > sequence) {
        fail(RecordV3ErrorCode::BadFramePosition, "index_in_frame exceeds segment sequence");
    }
    return sequence - index_in_frame;
}

void check_frame_chain(std::span<const SegmentHeader> from_frame_start) {
    if (from_frame_start.empty()) {
        fail(RecordV3ErrorCode::FrameBroken, "restart frame header span is empty");
    }
    for (std::size_t i = 0; i < from_frame_start.size(); ++i) {
        if (from_frame_start[i].index_in_frame != static_cast<std::uint64_t>(i)) {
            fail(RecordV3ErrorCode::FrameBroken, "restart frame headers do not have contiguous indexes from 0");
        }
    }
}

std::string segment_digest(const Segment& segment) {
    neograph::detail::Sha256Stream hasher;
    const std::uint64_t            header_len = static_cast<std::uint64_t>(segment.header.size());
    char                           len_bytes[sizeof(header_len)];
    for (std::size_t i = 0; i < sizeof(header_len); ++i) {
        len_bytes[i] = static_cast<char>((header_len >> (8U * i)) & 0xffU);
    }
    hasher.update(std::string_view(len_bytes, sizeof(len_bytes)));
    hasher.update(segment.header);
    hasher.update(segment.body);
    const auto digest = hasher.finish();
    return std::string(reinterpret_cast<const char*>(digest.data()), digest.size());
}

}  // namespace neograph::program::detail::record_v3
