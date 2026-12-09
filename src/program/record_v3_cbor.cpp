#include "record_v3_cbor.h"

#include <bit>
#include <limits>
#include <string>
#include <vector>

namespace neograph::program::detail::record_v3 {
namespace {

[[noreturn]] void fail(RecordV3ErrorCode code, std::string_view detail) {
    std::string message(to_string(code));
    message.append(": ");
    message.append(detail);
    throw RecordV3Error(code, message);
}

CborHead read_head_from(std::string_view input, std::size_t& pos) {
    if (pos >= input.size()) {
        fail(RecordV3ErrorCode::Truncated, "unexpected end of CBOR input");
    }
    const auto initial = static_cast<std::uint8_t>(input[pos++]);
    const auto major = static_cast<std::uint8_t>(initial >> 5u);
    const auto info = static_cast<std::uint8_t>(initial & 0x1fu);

    if (major == 6) {
        fail(RecordV3ErrorCode::UnsupportedTag, "CBOR tags are not supported");
    }
    if (info == 31) {
        fail(RecordV3ErrorCode::IndefiniteLength, "indefinite-length CBOR items are not supported");
    }
    if (info >= 28 && info <= 30) {
        fail(RecordV3ErrorCode::ReservedAdditionalInfo, "reserved CBOR additional information");
    }
    if (major == 7) {
        if (info == 20 || info == 21 || info == 22) {
            return CborHead{major, info, info};
        }
        if (info == 27) {
            if (input.size() - pos < 8) {
                fail(RecordV3ErrorCode::Truncated, "truncated CBOR float64");
            }
            std::uint64_t bits = 0;
            for (std::size_t i = 0; i < 8; ++i) {
                bits = (bits << 8u) | static_cast<std::uint8_t>(input[pos++]);
            }
            return CborHead{major, info, bits};
        }
        fail(RecordV3ErrorCode::UnsupportedSimpleValue, "unsupported CBOR major 7 value");
    }
    if (info < 24) {
        return CborHead{major, info, info};
    }

    std::size_t width = 0;
    std::uint64_t min_value = 0;
    switch (info) {
        case 24:
            width = 1;
            min_value = 24ull;
            break;
        case 25:
            width = 2;
            min_value = 0x100ull;
            break;
        case 26:
            width = 4;
            min_value = 0x10000ull;
            break;
        case 27:
            width = 8;
            min_value = 0x100000000ull;
            break;
        default:
            break;
    }
    if (input.size() - pos < width) {
        fail(RecordV3ErrorCode::Truncated, "truncated CBOR head argument");
    }
    std::uint64_t argument = 0;
    for (std::size_t i = 0; i < width; ++i) {
        argument = (argument << 8u) | static_cast<std::uint8_t>(input[pos++]);
    }
    if (argument < min_value) {
        fail(RecordV3ErrorCode::NonMinimalHead, "non-minimal CBOR head argument");
    }
    return CborHead{major, info, argument};
}

}  // namespace

std::string_view to_string(RecordV3ErrorCode code) noexcept {
    switch (code) {
        case RecordV3ErrorCode::Truncated:
            return "Truncated";
        case RecordV3ErrorCode::NonMinimalHead:
            return "NonMinimalHead";
        case RecordV3ErrorCode::IndefiniteLength:
            return "IndefiniteLength";
        case RecordV3ErrorCode::ReservedAdditionalInfo:
            return "ReservedAdditionalInfo";
        case RecordV3ErrorCode::UnsupportedSimpleValue:
            return "UnsupportedSimpleValue";
        case RecordV3ErrorCode::UnsupportedTag:
            return "UnsupportedTag";
        case RecordV3ErrorCode::WrongMajorType:
            return "WrongMajorType";
        case RecordV3ErrorCode::IntegerOutOfRange:
            return "IntegerOutOfRange";
        case RecordV3ErrorCode::DepthExceeded:
            return "DepthExceeded";
        case RecordV3ErrorCode::TrailingBytes:
            return "TrailingBytes";
        case RecordV3ErrorCode::BadHeader:
            return "BadHeader";
        case RecordV3ErrorCode::UnknownProfile:
            return "UnknownProfile";
        case RecordV3ErrorCode::UnknownContainerVersion:
            return "UnknownContainerVersion";
        case RecordV3ErrorCode::UnknownCodec:
            return "UnknownCodec";
        case RecordV3ErrorCode::CodecUnavailable:
            return "CodecUnavailable";
        case RecordV3ErrorCode::BadProfile:
            return "BadProfile";
        case RecordV3ErrorCode::BodyTooLarge:
            return "BodyTooLarge";
        case RecordV3ErrorCode::BodyLengthMismatch:
            return "BodyLengthMismatch";
        case RecordV3ErrorCode::EntryCountMismatch:
            return "EntryCountMismatch";
        case RecordV3ErrorCode::BadEntry:
            return "BadEntry";
        case RecordV3ErrorCode::BadOwnId:
            return "BadOwnId";
        case RecordV3ErrorCode::BadFramePosition:
            return "BadFramePosition";
        case RecordV3ErrorCode::FrameBroken:
            return "FrameBroken";
        case RecordV3ErrorCode::BadRecordText:
            return "BadRecordText";
        case RecordV3ErrorCode::NotCanonical:
            return "NotCanonical";
        case RecordV3ErrorCode::UnknownFormat:
            return "UnknownFormat";
        case RecordV3ErrorCode::UnknownTable:
            return "UnknownTable";
        case RecordV3ErrorCode::WrongStream:
            return "WrongStream";
        case RecordV3ErrorCode::UndeclaredMember:
            return "UndeclaredMember";
        case RecordV3ErrorCode::PresenceMismatch:
            return "PresenceMismatch";
        case RecordV3ErrorCode::TypeMismatch:
            return "TypeMismatch";
        case RecordV3ErrorCode::BadToken:
            return "BadToken";
        case RecordV3ErrorCode::BadDigest:
            return "BadDigest";
        case RecordV3ErrorCode::BadUtf8:
            return "BadUtf8";
        case RecordV3ErrorCode::UnsortedMapKeys:
            return "UnsortedMapKeys";
        case RecordV3ErrorCode::UnsupportedFloat:
            return "UnsupportedFloat";
        case RecordV3ErrorCode::TupleLengthMismatch:
            return "TupleLengthMismatch";
        case RecordV3ErrorCode::WrongTargetFormat:
            return "WrongTargetFormat";
        case RecordV3ErrorCode::MissingReference:
            return "MissingReference";
        case RecordV3ErrorCode::AmbiguousReference:
            return "AmbiguousReference";
        case RecordV3ErrorCode::ReferenceMismatch:
            return "ReferenceMismatch";
        case RecordV3ErrorCode::ReferenceCycle:
            return "ReferenceCycle";
        case RecordV3ErrorCode::DuplicateEntry:
            return "DuplicateEntry";
        case RecordV3ErrorCode::BadScope:
            return "BadScope";
        case RecordV3ErrorCode::BadReference:
            return "BadReference";
        case RecordV3ErrorCode::IdMismatch:
            return "IdMismatch";
        case RecordV3ErrorCode::CorruptBody:
            return "CorruptBody";
        case RecordV3ErrorCode::AllocationFailed:
            return "AllocationFailed";
        case RecordV3ErrorCode::UnknownFieldTableVersion:
            return "UnknownFieldTableVersion";
        case RecordV3ErrorCode::NoSegmentForStream:
            return "NoSegmentForStream";
        case RecordV3ErrorCode::BadPeers:
            return "BadPeers";
        case RecordV3ErrorCode::UnusedPeer:
            return "UnusedPeer";
    }
    return "Unknown";
}

void cbor_append_head(std::string& out, std::uint8_t major, std::uint64_t argument) {
    const auto prefix = static_cast<std::uint8_t>((major & 0x07u) << 5u);
    if (argument < 24) {
        out.push_back(static_cast<char>(prefix | static_cast<std::uint8_t>(argument)));
    } else if (argument <= 0xFFu) {
        out.push_back(static_cast<char>(prefix | 24u));
        out.push_back(static_cast<char>(static_cast<std::uint8_t>(argument)));
    } else if (argument <= 0xFFFFu) {
        out.push_back(static_cast<char>(prefix | 25u));
        out.push_back(static_cast<char>(static_cast<std::uint8_t>((argument >> 8u) & 0xFFu)));
        out.push_back(static_cast<char>(static_cast<std::uint8_t>(argument & 0xFFu)));
    } else if (argument <= 0xFFFFFFFFull) {
        out.push_back(static_cast<char>(prefix | 26u));
        for (int shift = 24; shift >= 0; shift -= 8) {
            out.push_back(static_cast<char>(static_cast<std::uint8_t>((argument >> shift) & 0xFFu)));
        }
    } else {
        out.push_back(static_cast<char>(prefix | 27u));
        for (int shift = 56; shift >= 0; shift -= 8) {
            out.push_back(static_cast<char>(static_cast<std::uint8_t>((argument >> shift) & 0xFFu)));
        }
    }
}

void cbor_append_uint(std::string& out, std::uint64_t value) {
    cbor_append_head(out, 0, value);
}

void cbor_append_int(std::string& out, std::int64_t value) {
    if (value >= 0) {
        cbor_append_head(out, 0, static_cast<std::uint64_t>(value));
    } else {
        cbor_append_head(out, 1, static_cast<std::uint64_t>(-(value + 1)));
    }
}

void cbor_append_bytes(std::string& out, std::string_view bytes) {
    cbor_append_head(out, 2, bytes.size());
    out.append(bytes);
}

void cbor_append_text(std::string& out, std::string_view utf8) {
    cbor_append_head(out, 3, utf8.size());
    out.append(utf8);
}

void cbor_append_array_head(std::string& out, std::uint64_t count) {
    cbor_append_head(out, 4, count);
}

void cbor_append_map_head(std::string& out, std::uint64_t count) {
    cbor_append_head(out, 5, count);
}

void cbor_append_bool(std::string& out, bool value) {
    out.push_back(static_cast<char>(value ? 0xf5u : 0xf4u));
}

void cbor_append_null(std::string& out) {
    out.push_back(static_cast<char>(0xf6u));
}

void cbor_append_float64(std::string& out, double value) {
    out.push_back(static_cast<char>(0xfbu));
    const auto bits = std::bit_cast<std::uint64_t>(value);
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<char>(static_cast<std::uint8_t>((bits >> shift) & 0xFFu)));
    }
}

CborReader::CborReader(std::string_view input) noexcept : input_(input), offset_(0) {}

std::size_t CborReader::offset() const noexcept {
    return offset_;
}

bool CborReader::at_end() const noexcept {
    return offset_ >= input_.size();
}

CborHead CborReader::peek_head() const {
    std::size_t pos = offset_;
    return read_head_from(input_, pos);
}

CborHead CborReader::read_head() {
    return read_head_from(input_, offset_);
}

std::uint64_t CborReader::read_uint() {
    const CborHead head = read_head();
    if (head.major != 0) {
        fail(RecordV3ErrorCode::WrongMajorType, "expected CBOR unsigned integer");
    }
    return head.argument;
}

std::int64_t CborReader::read_int() {
    const CborHead head = read_head();
    constexpr auto kMaxInt64 = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (head.major == 0) {
        if (head.argument > kMaxInt64) {
            fail(RecordV3ErrorCode::IntegerOutOfRange, "CBOR unsigned integer exceeds int64");
        }
        return static_cast<std::int64_t>(head.argument);
    }
    if (head.major == 1) {
        if (head.argument > kMaxInt64) {
            fail(RecordV3ErrorCode::IntegerOutOfRange, "CBOR negative integer exceeds int64");
        }
        return -1 - static_cast<std::int64_t>(head.argument);
    }
    fail(RecordV3ErrorCode::WrongMajorType, "expected CBOR integer");
}

std::string_view CborReader::read_bytes() {
    const CborHead head = read_head();
    if (head.major != 2) {
        fail(RecordV3ErrorCode::WrongMajorType, "expected CBOR byte string");
    }
    if (head.argument > input_.size() - offset_) {
        fail(RecordV3ErrorCode::Truncated, "truncated CBOR byte string");
    }
    const auto length = static_cast<std::size_t>(head.argument);
    const std::string_view slice = input_.substr(offset_, length);
    offset_ += length;
    return slice;
}

std::string_view CborReader::read_text() {
    const CborHead head = read_head();
    if (head.major != 3) {
        fail(RecordV3ErrorCode::WrongMajorType, "expected CBOR text string");
    }
    if (head.argument > input_.size() - offset_) {
        fail(RecordV3ErrorCode::Truncated, "truncated CBOR text string");
    }
    const auto length = static_cast<std::size_t>(head.argument);
    const std::string_view slice = input_.substr(offset_, length);
    offset_ += length;
    return slice;
}

std::uint64_t CborReader::read_array() {
    const CborHead head = read_head();
    if (head.major != 4) {
        fail(RecordV3ErrorCode::WrongMajorType, "expected CBOR array");
    }
    if (head.argument > input_.size() - offset_) {
        fail(RecordV3ErrorCode::Truncated, "CBOR array count exceeds remaining bytes");
    }
    return head.argument;
}

std::uint64_t CborReader::read_map() {
    const CborHead head = read_head();
    if (head.major != 5) {
        fail(RecordV3ErrorCode::WrongMajorType, "expected CBOR map");
    }
    if (head.argument > (input_.size() - offset_) / 2) {
        fail(RecordV3ErrorCode::Truncated, "CBOR map count exceeds remaining bytes");
    }
    return head.argument;
}

bool CborReader::read_bool() {
    const CborHead head = read_head();
    if (head.major != 7 || (head.info != 20 && head.info != 21)) {
        fail(RecordV3ErrorCode::WrongMajorType, "expected CBOR boolean");
    }
    return head.info == 21;
}

void CborReader::read_null() {
    const CborHead head = read_head();
    if (head.major != 7 || head.info != 22) {
        fail(RecordV3ErrorCode::WrongMajorType, "expected CBOR null");
    }
}

bool CborReader::next_is_null() const noexcept {
    return offset_ < input_.size() && static_cast<std::uint8_t>(input_[offset_]) == 0xf6u;
}

double CborReader::read_float64() {
    const CborHead head = read_head();
    if (head.major != 7 || head.info != 27) {
        fail(RecordV3ErrorCode::WrongMajorType, "expected CBOR float64");
    }
    return std::bit_cast<double>(head.argument);
}

std::string_view CborReader::read_item(std::size_t max_depth) {
    const std::size_t start = offset_;
    std::vector<std::uint64_t> remaining;
    while (true) {
        const CborHead head = read_head();
        bool item_complete = true;
        switch (head.major) {
            case 0:
            case 1:
            case 7:
                break;
            case 2:
            case 3:
                if (head.argument > input_.size() - offset_) {
                    fail(RecordV3ErrorCode::Truncated, "truncated CBOR string payload");
                }
                offset_ += static_cast<std::size_t>(head.argument);
                break;
            case 4: {
                const std::size_t next_depth = remaining.size() + 1;
                if (next_depth > max_depth) {
                    fail(RecordV3ErrorCode::DepthExceeded, "CBOR array nesting exceeds max_depth");
                }
                if (head.argument > input_.size() - offset_) {
                    fail(RecordV3ErrorCode::Truncated, "CBOR array count exceeds remaining bytes");
                }
                if (head.argument > 0) {
                    remaining.push_back(head.argument);
                    item_complete = false;
                }
                break;
            }
            case 5: {
                const std::size_t next_depth = remaining.size() + 1;
                if (next_depth > max_depth) {
                    fail(RecordV3ErrorCode::DepthExceeded, "CBOR map nesting exceeds max_depth");
                }
                if (head.argument > (input_.size() - offset_) / 2) {
                    fail(RecordV3ErrorCode::Truncated, "CBOR map count exceeds remaining bytes");
                }
                if (head.argument > 0) {
                    remaining.push_back(head.argument * 2);
                    item_complete = false;
                }
                break;
            }
            default:
                break;
        }
        if (item_complete) {
            while (!remaining.empty()) {
                --remaining.back();
                if (remaining.back() == 0) {
                    remaining.pop_back();
                } else {
                    break;
                }
            }
            if (remaining.empty()) {
                break;
            }
        }
    }
    return input_.substr(start, offset_ - start);
}

}  // namespace neograph::program::detail::record_v3
