#pragma once
#include <neograph/api.h>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace neograph::program::detail::record_v3 {

enum class RecordV3ErrorCode : std::uint8_t {
    Truncated = 1,           // the input ends inside an item
    NonMinimalHead,          // an argument not in its shortest head
    IndefiniteLength,        // additional information 31
    ReservedAdditionalInfo,  // additional information 28, 29 or 30
    UnsupportedSimpleValue,  // major type 7 other than false, true, null and float64
    UnsupportedTag,          // major type 6
    WrongMajorType,          // the item is not of the type the caller reads
    IntegerOutOfRange,       // read_int: the value does not fit int64
    DepthExceeded,           // arrays and maps nested deeper than the declared bound
    TrailingBytes,           // bytes after the last expected item
    BadHeader,               // the header is not an array of four unsigned integers
    UnknownProfile,          // no codec profile has the id
    UnknownContainerVersion, // the profile's container version is not declared
    UnknownCodec,            // the profile's codec id is not declared
    CodecUnavailable,        // the codec is declared but this build does not implement it
    BadProfile,              // the profile's dictionary or window does not fit its codec, or a duplicate on restore
    BodyTooLarge,            // the body length is above the declared maximum
    BodyLengthMismatch,      // the stored body length differs from the header
    EntryCountMismatch,      // the body holds more or fewer entries than the header says
    BadEntry,                // an entry is not [uint, uint, bytes or null, one item]
    BadOwnId,                // an own id is not exactly the digest length
    BadFramePosition,        // K is zero, or an index is above its sequence
    FrameBroken,             // the indexes from a frame start are not 0, 1, 2, ...
    BadRecordText,
    NotCanonical,
    UnknownFormat,
    UnknownTable,
    WrongStream,
    UndeclaredMember,
    PresenceMismatch,
    TypeMismatch,
    BadToken,
    BadDigest,
    BadUtf8,
    UnsortedMapKeys,
    UnsupportedFloat,
    TupleLengthMismatch,
    WrongTargetFormat,
    MissingReference,
    AmbiguousReference,
    ReferenceMismatch,
    ReferenceCycle,
    DuplicateEntry,
    BadScope,
    BadReference,
    IdMismatch,
    CorruptBody,             // the library refused a codec's stored bytes
    AllocationFailed,        // the library could not allocate the memory a codec call needs
    UnknownFieldTableVersion, // the profile's field table version is not one this build reads, or not the one it writes
    NoSegmentForStream,      // a record that is not reference-only belongs to a stream the transaction has no unique segment of
    BadPeers,                // a transaction peers column is empty, malformed, unsorted, repeats a peer or names sequence 0
    UnusedPeer,              // a segment lists a peer that none of its tags names
};

/// A refused encode or decode.
class NEOGRAPH_PROGRAM_API RecordV3Error : public std::invalid_argument {
public:
    RecordV3Error(RecordV3ErrorCode code, const std::string& message)
        : std::invalid_argument(message), code_(code) {}
    [[nodiscard]] RecordV3ErrorCode code() const noexcept { return code_; }

private:
    RecordV3ErrorCode code_;
};

/// The enumerator's name, for messages ("Truncated", "NonMinimalHead", ...).
NEOGRAPH_PROGRAM_API std::string_view to_string(RecordV3ErrorCode code) noexcept;

}  // namespace neograph::program::detail::record_v3
