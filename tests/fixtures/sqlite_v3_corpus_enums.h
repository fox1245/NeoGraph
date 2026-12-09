#pragma once

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "record_v3_error.h"
#include "sqlite_v3_error.h"

#include <array>
#include <cstddef>
#include <string_view>

namespace neograph::program::detail::sqlite_v3::corpus {

inline constexpr std::array<memory_v3::VerdictKind, 17> kAllVerdictKinds = {
    memory_v3::VerdictKind::Ok,
    memory_v3::VerdictKind::RefMismatch,
    memory_v3::VerdictKind::OrdinalKeyTaken,
    memory_v3::VerdictKind::OrdinalCounterMoved,
    memory_v3::VerdictKind::RunLineageOrdinalSet,
    memory_v3::VerdictKind::UnknownOrdinal,
    memory_v3::VerdictKind::OwnerMismatch,
    memory_v3::VerdictKind::SegmentKeyTaken,
    memory_v3::VerdictKind::NotDense,
    memory_v3::VerdictKind::AppendRefMismatch,
    memory_v3::VerdictKind::UniqueKeyTaken,
    memory_v3::VerdictKind::DanglingIndexRow,
    memory_v3::VerdictKind::BadPeer,
    memory_v3::VerdictKind::BadRefColumns,
    memory_v3::VerdictKind::ConflictingRefExpectation,
    memory_v3::VerdictKind::TargetCollected,
    memory_v3::VerdictKind::RetryableConflict,
};

inline constexpr std::array<memory_v3::CorruptReason, 31> kAllCorruptReasons = {
    memory_v3::CorruptReason::SegmentNotHeld,
    memory_v3::CorruptReason::UnknownFormat,
    memory_v3::CorruptReason::DuplicateEntry,
    memory_v3::CorruptReason::MissingEntry,
    memory_v3::CorruptReason::BeyondRef,
    memory_v3::CorruptReason::NoTableRow,
    memory_v3::CorruptReason::JournalSequence,
    memory_v3::CorruptReason::JournalHead,
    memory_v3::CorruptReason::OwnerMismatch,
    memory_v3::CorruptReason::SubjectMismatch,
    memory_v3::CorruptReason::RefHeadId,
    memory_v3::CorruptReason::RefFence,
    memory_v3::CorruptReason::LeaseColumns,
    memory_v3::CorruptReason::CommandColumn,
    memory_v3::CorruptReason::EffectRow,
    memory_v3::CorruptReason::SynthesisRow,
    memory_v3::CorruptReason::CapsuleRow,
    memory_v3::CorruptReason::RunLineageColumn,
    memory_v3::CorruptReason::GenerationRow,
    memory_v3::CorruptReason::GenerationPeer,
    memory_v3::CorruptReason::GenerationColumn,
    memory_v3::CorruptReason::GenerationRecord,
    memory_v3::CorruptReason::RelationEpoch,
    memory_v3::CorruptReason::ChildColumn,
    memory_v3::CorruptReason::ChildRow,
    memory_v3::CorruptReason::RowParent,
    memory_v3::CorruptReason::JournalChain,
    memory_v3::CorruptReason::FenceDecreased,
    memory_v3::CorruptReason::TakeoverLineage,
    memory_v3::CorruptReason::IndexRowRecord,
    memory_v3::CorruptReason::PeerSubject,
};

inline constexpr std::array<SqliteV3ErrorReason, 16> kAllSqliteV3ErrorReasons = {
    SqliteV3ErrorReason::InvalidWriteFormat,
    SqliteV3ErrorReason::ForeignKeysOff,
    SqliteV3ErrorReason::UnknownFormatVersion,
    SqliteV3ErrorReason::UnknownMetadataVersion,
    SqliteV3ErrorReason::CorruptStoreHeader,
    SqliteV3ErrorReason::CodecProfileMismatch,
    SqliteV3ErrorReason::DualStreamLayout,
    SqliteV3ErrorReason::V3StreamUnderWriteFormat2,
    SqliteV3ErrorReason::StageRefused,
    SqliteV3ErrorReason::IntegerOutOfRange,
    SqliteV3ErrorReason::BindLengthExceeded,
    SqliteV3ErrorReason::UncapturedSnapshotStream,
    SqliteV3ErrorReason::TransactionAlreadyActive,
    SqliteV3ErrorReason::TransactionNotActive,
    SqliteV3ErrorReason::DataVersionUnavailable,
    SqliteV3ErrorReason::ReentrantStoreCall,
};

inline constexpr std::array<record_v3::RecordV3ErrorCode, 52> kAllRecordV3ErrorCodes = {
    record_v3::RecordV3ErrorCode::Truncated,
    record_v3::RecordV3ErrorCode::NonMinimalHead,
    record_v3::RecordV3ErrorCode::IndefiniteLength,
    record_v3::RecordV3ErrorCode::ReservedAdditionalInfo,
    record_v3::RecordV3ErrorCode::UnsupportedSimpleValue,
    record_v3::RecordV3ErrorCode::UnsupportedTag,
    record_v3::RecordV3ErrorCode::WrongMajorType,
    record_v3::RecordV3ErrorCode::IntegerOutOfRange,
    record_v3::RecordV3ErrorCode::DepthExceeded,
    record_v3::RecordV3ErrorCode::TrailingBytes,
    record_v3::RecordV3ErrorCode::BadHeader,
    record_v3::RecordV3ErrorCode::UnknownProfile,
    record_v3::RecordV3ErrorCode::UnknownContainerVersion,
    record_v3::RecordV3ErrorCode::UnknownCodec,
    record_v3::RecordV3ErrorCode::CodecUnavailable,
    record_v3::RecordV3ErrorCode::BadProfile,
    record_v3::RecordV3ErrorCode::BodyTooLarge,
    record_v3::RecordV3ErrorCode::BodyLengthMismatch,
    record_v3::RecordV3ErrorCode::EntryCountMismatch,
    record_v3::RecordV3ErrorCode::BadEntry,
    record_v3::RecordV3ErrorCode::BadOwnId,
    record_v3::RecordV3ErrorCode::BadFramePosition,
    record_v3::RecordV3ErrorCode::FrameBroken,
    record_v3::RecordV3ErrorCode::BadRecordText,
    record_v3::RecordV3ErrorCode::NotCanonical,
    record_v3::RecordV3ErrorCode::UnknownFormat,
    record_v3::RecordV3ErrorCode::UnknownTable,
    record_v3::RecordV3ErrorCode::WrongStream,
    record_v3::RecordV3ErrorCode::UndeclaredMember,
    record_v3::RecordV3ErrorCode::PresenceMismatch,
    record_v3::RecordV3ErrorCode::TypeMismatch,
    record_v3::RecordV3ErrorCode::BadToken,
    record_v3::RecordV3ErrorCode::BadDigest,
    record_v3::RecordV3ErrorCode::BadUtf8,
    record_v3::RecordV3ErrorCode::UnsortedMapKeys,
    record_v3::RecordV3ErrorCode::UnsupportedFloat,
    record_v3::RecordV3ErrorCode::TupleLengthMismatch,
    record_v3::RecordV3ErrorCode::WrongTargetFormat,
    record_v3::RecordV3ErrorCode::MissingReference,
    record_v3::RecordV3ErrorCode::AmbiguousReference,
    record_v3::RecordV3ErrorCode::ReferenceMismatch,
    record_v3::RecordV3ErrorCode::ReferenceCycle,
    record_v3::RecordV3ErrorCode::DuplicateEntry,
    record_v3::RecordV3ErrorCode::BadScope,
    record_v3::RecordV3ErrorCode::BadReference,
    record_v3::RecordV3ErrorCode::IdMismatch,
    record_v3::RecordV3ErrorCode::CorruptBody,
    record_v3::RecordV3ErrorCode::AllocationFailed,
    record_v3::RecordV3ErrorCode::UnknownFieldTableVersion,
    record_v3::RecordV3ErrorCode::NoSegmentForStream,
    record_v3::RecordV3ErrorCode::BadPeers,
    record_v3::RecordV3ErrorCode::UnusedPeer,
};

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wswitch"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(error : 4062)
#endif

/// Position of `value` in `kAllVerdictKinds`. Exhaustive switch without default so new enumerators fail the build.
constexpr std::size_t enum_list_position(memory_v3::VerdictKind value) noexcept {
    switch (value) {
        case memory_v3::VerdictKind::Ok: return 0;
        case memory_v3::VerdictKind::RefMismatch: return 1;
        case memory_v3::VerdictKind::OrdinalKeyTaken: return 2;
        case memory_v3::VerdictKind::OrdinalCounterMoved: return 3;
        case memory_v3::VerdictKind::RunLineageOrdinalSet: return 4;
        case memory_v3::VerdictKind::UnknownOrdinal: return 5;
        case memory_v3::VerdictKind::OwnerMismatch: return 6;
        case memory_v3::VerdictKind::SegmentKeyTaken: return 7;
        case memory_v3::VerdictKind::NotDense: return 8;
        case memory_v3::VerdictKind::AppendRefMismatch: return 9;
        case memory_v3::VerdictKind::UniqueKeyTaken: return 10;
        case memory_v3::VerdictKind::DanglingIndexRow: return 11;
        case memory_v3::VerdictKind::BadPeer: return 12;
        case memory_v3::VerdictKind::BadRefColumns: return 13;
        case memory_v3::VerdictKind::ConflictingRefExpectation: return 14;
        case memory_v3::VerdictKind::TargetCollected: return 15;
        case memory_v3::VerdictKind::RetryableConflict: return 16;
    }
    return static_cast<std::size_t>(-1);
}

/// Position of `value` in `kAllCorruptReasons`. Exhaustive switch without default so new enumerators fail the build.
constexpr std::size_t enum_list_position(memory_v3::CorruptReason value) noexcept {
    switch (value) {
        case memory_v3::CorruptReason::SegmentNotHeld: return 0;
        case memory_v3::CorruptReason::UnknownFormat: return 1;
        case memory_v3::CorruptReason::DuplicateEntry: return 2;
        case memory_v3::CorruptReason::MissingEntry: return 3;
        case memory_v3::CorruptReason::BeyondRef: return 4;
        case memory_v3::CorruptReason::NoTableRow: return 5;
        case memory_v3::CorruptReason::JournalSequence: return 6;
        case memory_v3::CorruptReason::JournalHead: return 7;
        case memory_v3::CorruptReason::OwnerMismatch: return 8;
        case memory_v3::CorruptReason::SubjectMismatch: return 9;
        case memory_v3::CorruptReason::RefHeadId: return 10;
        case memory_v3::CorruptReason::RefFence: return 11;
        case memory_v3::CorruptReason::LeaseColumns: return 12;
        case memory_v3::CorruptReason::CommandColumn: return 13;
        case memory_v3::CorruptReason::EffectRow: return 14;
        case memory_v3::CorruptReason::SynthesisRow: return 15;
        case memory_v3::CorruptReason::CapsuleRow: return 16;
        case memory_v3::CorruptReason::RunLineageColumn: return 17;
        case memory_v3::CorruptReason::GenerationRow: return 18;
        case memory_v3::CorruptReason::GenerationPeer: return 19;
        case memory_v3::CorruptReason::GenerationColumn: return 20;
        case memory_v3::CorruptReason::GenerationRecord: return 21;
        case memory_v3::CorruptReason::RelationEpoch: return 22;
        case memory_v3::CorruptReason::ChildColumn: return 23;
        case memory_v3::CorruptReason::ChildRow: return 24;
        case memory_v3::CorruptReason::RowParent: return 25;
        case memory_v3::CorruptReason::JournalChain: return 26;
        case memory_v3::CorruptReason::FenceDecreased: return 27;
        case memory_v3::CorruptReason::TakeoverLineage: return 28;
        case memory_v3::CorruptReason::IndexRowRecord: return 29;
        case memory_v3::CorruptReason::PeerSubject: return 30;
    }
    return static_cast<std::size_t>(-1);
}

/// Position of `value` in `kAllSqliteV3ErrorReasons`. Exhaustive switch without default so new enumerators fail the build.
constexpr std::size_t enum_list_position(SqliteV3ErrorReason value) noexcept {
    switch (value) {
        case SqliteV3ErrorReason::InvalidWriteFormat: return 0;
        case SqliteV3ErrorReason::ForeignKeysOff: return 1;
        case SqliteV3ErrorReason::UnknownFormatVersion: return 2;
        case SqliteV3ErrorReason::UnknownMetadataVersion: return 3;
        case SqliteV3ErrorReason::CorruptStoreHeader: return 4;
        case SqliteV3ErrorReason::CodecProfileMismatch: return 5;
        case SqliteV3ErrorReason::DualStreamLayout: return 6;
        case SqliteV3ErrorReason::V3StreamUnderWriteFormat2: return 7;
        case SqliteV3ErrorReason::StageRefused: return 8;
        case SqliteV3ErrorReason::IntegerOutOfRange: return 9;
        case SqliteV3ErrorReason::BindLengthExceeded: return 10;
        case SqliteV3ErrorReason::UncapturedSnapshotStream: return 11;
        case SqliteV3ErrorReason::TransactionAlreadyActive: return 12;
        case SqliteV3ErrorReason::TransactionNotActive: return 13;
        case SqliteV3ErrorReason::DataVersionUnavailable: return 14;
        case SqliteV3ErrorReason::ReentrantStoreCall: return 15;
    }
    return static_cast<std::size_t>(-1);
}

/// Position of `value` in `kAllRecordV3ErrorCodes`. Exhaustive switch without default so new enumerators fail the build.
constexpr std::size_t enum_list_position(record_v3::RecordV3ErrorCode value) noexcept {
    switch (value) {
        case record_v3::RecordV3ErrorCode::Truncated: return 0;
        case record_v3::RecordV3ErrorCode::NonMinimalHead: return 1;
        case record_v3::RecordV3ErrorCode::IndefiniteLength: return 2;
        case record_v3::RecordV3ErrorCode::ReservedAdditionalInfo: return 3;
        case record_v3::RecordV3ErrorCode::UnsupportedSimpleValue: return 4;
        case record_v3::RecordV3ErrorCode::UnsupportedTag: return 5;
        case record_v3::RecordV3ErrorCode::WrongMajorType: return 6;
        case record_v3::RecordV3ErrorCode::IntegerOutOfRange: return 7;
        case record_v3::RecordV3ErrorCode::DepthExceeded: return 8;
        case record_v3::RecordV3ErrorCode::TrailingBytes: return 9;
        case record_v3::RecordV3ErrorCode::BadHeader: return 10;
        case record_v3::RecordV3ErrorCode::UnknownProfile: return 11;
        case record_v3::RecordV3ErrorCode::UnknownContainerVersion: return 12;
        case record_v3::RecordV3ErrorCode::UnknownCodec: return 13;
        case record_v3::RecordV3ErrorCode::CodecUnavailable: return 14;
        case record_v3::RecordV3ErrorCode::BadProfile: return 15;
        case record_v3::RecordV3ErrorCode::BodyTooLarge: return 16;
        case record_v3::RecordV3ErrorCode::BodyLengthMismatch: return 17;
        case record_v3::RecordV3ErrorCode::EntryCountMismatch: return 18;
        case record_v3::RecordV3ErrorCode::BadEntry: return 19;
        case record_v3::RecordV3ErrorCode::BadOwnId: return 20;
        case record_v3::RecordV3ErrorCode::BadFramePosition: return 21;
        case record_v3::RecordV3ErrorCode::FrameBroken: return 22;
        case record_v3::RecordV3ErrorCode::BadRecordText: return 23;
        case record_v3::RecordV3ErrorCode::NotCanonical: return 24;
        case record_v3::RecordV3ErrorCode::UnknownFormat: return 25;
        case record_v3::RecordV3ErrorCode::UnknownTable: return 26;
        case record_v3::RecordV3ErrorCode::WrongStream: return 27;
        case record_v3::RecordV3ErrorCode::UndeclaredMember: return 28;
        case record_v3::RecordV3ErrorCode::PresenceMismatch: return 29;
        case record_v3::RecordV3ErrorCode::TypeMismatch: return 30;
        case record_v3::RecordV3ErrorCode::BadToken: return 31;
        case record_v3::RecordV3ErrorCode::BadDigest: return 32;
        case record_v3::RecordV3ErrorCode::BadUtf8: return 33;
        case record_v3::RecordV3ErrorCode::UnsortedMapKeys: return 34;
        case record_v3::RecordV3ErrorCode::UnsupportedFloat: return 35;
        case record_v3::RecordV3ErrorCode::TupleLengthMismatch: return 36;
        case record_v3::RecordV3ErrorCode::WrongTargetFormat: return 37;
        case record_v3::RecordV3ErrorCode::MissingReference: return 38;
        case record_v3::RecordV3ErrorCode::AmbiguousReference: return 39;
        case record_v3::RecordV3ErrorCode::ReferenceMismatch: return 40;
        case record_v3::RecordV3ErrorCode::ReferenceCycle: return 41;
        case record_v3::RecordV3ErrorCode::DuplicateEntry: return 42;
        case record_v3::RecordV3ErrorCode::BadScope: return 43;
        case record_v3::RecordV3ErrorCode::BadReference: return 44;
        case record_v3::RecordV3ErrorCode::IdMismatch: return 45;
        case record_v3::RecordV3ErrorCode::CorruptBody: return 46;
        case record_v3::RecordV3ErrorCode::AllocationFailed: return 47;
        case record_v3::RecordV3ErrorCode::UnknownFieldTableVersion: return 48;
        case record_v3::RecordV3ErrorCode::NoSegmentForStream: return 49;
        case record_v3::RecordV3ErrorCode::BadPeers: return 50;
        case record_v3::RecordV3ErrorCode::UnusedPeer: return 51;
    }
    return static_cast<std::size_t>(-1);
}

constexpr std::string_view enum_name(memory_v3::VerdictKind value) noexcept {
    switch (value) {
        case memory_v3::VerdictKind::Ok: return "Ok";
        case memory_v3::VerdictKind::RefMismatch: return "RefMismatch";
        case memory_v3::VerdictKind::OrdinalKeyTaken: return "OrdinalKeyTaken";
        case memory_v3::VerdictKind::OrdinalCounterMoved: return "OrdinalCounterMoved";
        case memory_v3::VerdictKind::RunLineageOrdinalSet: return "RunLineageOrdinalSet";
        case memory_v3::VerdictKind::UnknownOrdinal: return "UnknownOrdinal";
        case memory_v3::VerdictKind::OwnerMismatch: return "OwnerMismatch";
        case memory_v3::VerdictKind::SegmentKeyTaken: return "SegmentKeyTaken";
        case memory_v3::VerdictKind::NotDense: return "NotDense";
        case memory_v3::VerdictKind::AppendRefMismatch: return "AppendRefMismatch";
        case memory_v3::VerdictKind::UniqueKeyTaken: return "UniqueKeyTaken";
        case memory_v3::VerdictKind::DanglingIndexRow: return "DanglingIndexRow";
        case memory_v3::VerdictKind::BadPeer: return "BadPeer";
        case memory_v3::VerdictKind::BadRefColumns: return "BadRefColumns";
        case memory_v3::VerdictKind::ConflictingRefExpectation: return "ConflictingRefExpectation";
        case memory_v3::VerdictKind::TargetCollected: return "TargetCollected";
        case memory_v3::VerdictKind::RetryableConflict: return "RetryableConflict";
    }
    return "Unknown";
}

constexpr std::string_view enum_name(memory_v3::CorruptReason value) noexcept {
    switch (value) {
        case memory_v3::CorruptReason::SegmentNotHeld: return "SegmentNotHeld";
        case memory_v3::CorruptReason::UnknownFormat: return "UnknownFormat";
        case memory_v3::CorruptReason::DuplicateEntry: return "DuplicateEntry";
        case memory_v3::CorruptReason::MissingEntry: return "MissingEntry";
        case memory_v3::CorruptReason::BeyondRef: return "BeyondRef";
        case memory_v3::CorruptReason::NoTableRow: return "NoTableRow";
        case memory_v3::CorruptReason::JournalSequence: return "JournalSequence";
        case memory_v3::CorruptReason::JournalHead: return "JournalHead";
        case memory_v3::CorruptReason::OwnerMismatch: return "OwnerMismatch";
        case memory_v3::CorruptReason::SubjectMismatch: return "SubjectMismatch";
        case memory_v3::CorruptReason::RefHeadId: return "RefHeadId";
        case memory_v3::CorruptReason::RefFence: return "RefFence";
        case memory_v3::CorruptReason::LeaseColumns: return "LeaseColumns";
        case memory_v3::CorruptReason::CommandColumn: return "CommandColumn";
        case memory_v3::CorruptReason::EffectRow: return "EffectRow";
        case memory_v3::CorruptReason::SynthesisRow: return "SynthesisRow";
        case memory_v3::CorruptReason::CapsuleRow: return "CapsuleRow";
        case memory_v3::CorruptReason::RunLineageColumn: return "RunLineageColumn";
        case memory_v3::CorruptReason::GenerationRow: return "GenerationRow";
        case memory_v3::CorruptReason::GenerationPeer: return "GenerationPeer";
        case memory_v3::CorruptReason::GenerationColumn: return "GenerationColumn";
        case memory_v3::CorruptReason::GenerationRecord: return "GenerationRecord";
        case memory_v3::CorruptReason::RelationEpoch: return "RelationEpoch";
        case memory_v3::CorruptReason::ChildColumn: return "ChildColumn";
        case memory_v3::CorruptReason::ChildRow: return "ChildRow";
        case memory_v3::CorruptReason::RowParent: return "RowParent";
        case memory_v3::CorruptReason::JournalChain: return "JournalChain";
        case memory_v3::CorruptReason::FenceDecreased: return "FenceDecreased";
        case memory_v3::CorruptReason::TakeoverLineage: return "TakeoverLineage";
        case memory_v3::CorruptReason::IndexRowRecord: return "IndexRowRecord";
        case memory_v3::CorruptReason::PeerSubject: return "PeerSubject";
    }
    return "Unknown";
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

inline std::string_view enum_name(SqliteV3ErrorReason value) noexcept {
    return to_string(value);
}

inline std::string_view enum_name(record_v3::RecordV3ErrorCode value) noexcept {
    return record_v3::to_string(value);
}

/// True when `list` has no duplicates and `enum_list_position(list[i]) == i` for every index `i`.
template <class Enum, std::size_t N>
constexpr bool enum_list_is_bijective(const std::array<Enum, N>& list) noexcept {
    for (std::size_t i = 0; i < N; ++i) {
        if (enum_list_position(list[i]) != i) {
            return false;
        }
        for (std::size_t j = i + 1; j < N; ++j) {
            if (list[i] == list[j]) {
                return false;
            }
        }
    }
    return true;
}

static_assert(enum_list_is_bijective(kAllVerdictKinds));
static_assert(enum_list_is_bijective(kAllCorruptReasons));
static_assert(enum_list_is_bijective(kAllSqliteV3ErrorReasons));
static_assert(enum_list_is_bijective(kAllRecordV3ErrorCodes));

}  // namespace neograph::program::detail::sqlite_v3::corpus
