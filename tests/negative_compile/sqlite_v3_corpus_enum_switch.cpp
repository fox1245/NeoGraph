// Compile-only source of the NegativeCompile checks (tests/CMakeLists.txt); it is never linked or run.
//
// Switches over each corruption-corpus reason enumeration without a default arm. Under NEOGRAPH_NEGATIVE, the
// switch selected by NEOGRAPH_CASE omits one enumerator and must fail compilation under the missing-case error.

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "record_v3_error.h"
#include "sqlite_v3_error.h"

namespace neograph_negative_compile {

namespace mv3 = neograph::program::detail::memory_v3;
namespace rv3 = neograph::program::detail::record_v3;
namespace sv3 = neograph::program::detail::sqlite_v3;

int switch_verdict_kind(mv3::VerdictKind kind) {
    switch (kind) {
        case mv3::VerdictKind::Ok: return 0;
        case mv3::VerdictKind::RefMismatch: return 1;
        case mv3::VerdictKind::OrdinalKeyTaken: return 2;
        case mv3::VerdictKind::OrdinalCounterMoved: return 3;
        case mv3::VerdictKind::RunLineageOrdinalSet: return 4;
        case mv3::VerdictKind::UnknownOrdinal: return 5;
        case mv3::VerdictKind::OwnerMismatch: return 6;
        case mv3::VerdictKind::SegmentKeyTaken: return 7;
        case mv3::VerdictKind::NotDense: return 8;
        case mv3::VerdictKind::AppendRefMismatch: return 9;
        case mv3::VerdictKind::UniqueKeyTaken: return 10;
        case mv3::VerdictKind::DanglingIndexRow: return 11;
        case mv3::VerdictKind::BadPeer: return 12;
        case mv3::VerdictKind::BadRefColumns: return 13;
#if !(defined(NEOGRAPH_NEGATIVE) && NEOGRAPH_CASE == 1)
        case mv3::VerdictKind::ConflictingRefExpectation: return 14;
#endif
        case mv3::VerdictKind::TargetCollected: return 15;
        case mv3::VerdictKind::RetryableConflict: return 16;
    }
    return -1;
}

int switch_corrupt_reason(mv3::CorruptReason reason) {
    switch (reason) {
        case mv3::CorruptReason::SegmentNotHeld: return 0;
        case mv3::CorruptReason::UnknownFormat: return 1;
        case mv3::CorruptReason::DuplicateEntry: return 2;
        case mv3::CorruptReason::MissingEntry: return 3;
        case mv3::CorruptReason::BeyondRef: return 4;
        case mv3::CorruptReason::NoTableRow: return 5;
        case mv3::CorruptReason::JournalSequence: return 6;
        case mv3::CorruptReason::JournalHead: return 7;
        case mv3::CorruptReason::OwnerMismatch: return 8;
        case mv3::CorruptReason::SubjectMismatch: return 9;
        case mv3::CorruptReason::RefHeadId: return 10;
        case mv3::CorruptReason::RefFence: return 11;
        case mv3::CorruptReason::LeaseColumns: return 12;
        case mv3::CorruptReason::CommandColumn: return 13;
        case mv3::CorruptReason::EffectRow: return 14;
        case mv3::CorruptReason::SynthesisRow: return 15;
        case mv3::CorruptReason::CapsuleRow: return 16;
        case mv3::CorruptReason::RunLineageColumn: return 17;
        case mv3::CorruptReason::GenerationRow: return 18;
        case mv3::CorruptReason::GenerationPeer: return 19;
        case mv3::CorruptReason::GenerationColumn: return 20;
        case mv3::CorruptReason::GenerationRecord: return 21;
        case mv3::CorruptReason::RelationEpoch: return 22;
        case mv3::CorruptReason::ChildColumn: return 23;
        case mv3::CorruptReason::ChildRow: return 24;
        case mv3::CorruptReason::RowParent: return 25;
        case mv3::CorruptReason::JournalChain: return 26;
        case mv3::CorruptReason::FenceDecreased: return 27;
        case mv3::CorruptReason::TakeoverLineage: return 28;
        case mv3::CorruptReason::IndexRowRecord: return 29;
#if !(defined(NEOGRAPH_NEGATIVE) && NEOGRAPH_CASE == 2)
        case mv3::CorruptReason::PeerSubject: return 30;
#endif
    }
    return -1;
}

int switch_sqlite_v3_error_reason(sv3::SqliteV3ErrorReason reason) {
    switch (reason) {
        case sv3::SqliteV3ErrorReason::InvalidWriteFormat: return 0;
        case sv3::SqliteV3ErrorReason::ForeignKeysOff: return 1;
        case sv3::SqliteV3ErrorReason::UnknownFormatVersion: return 2;
        case sv3::SqliteV3ErrorReason::UnknownMetadataVersion: return 3;
        case sv3::SqliteV3ErrorReason::CorruptStoreHeader: return 4;
        case sv3::SqliteV3ErrorReason::CodecProfileMismatch: return 5;
        case sv3::SqliteV3ErrorReason::DualStreamLayout: return 6;
        case sv3::SqliteV3ErrorReason::V3StreamUnderWriteFormat2: return 7;
        case sv3::SqliteV3ErrorReason::StageRefused: return 8;
        case sv3::SqliteV3ErrorReason::IntegerOutOfRange: return 9;
        case sv3::SqliteV3ErrorReason::BindLengthExceeded: return 10;
        case sv3::SqliteV3ErrorReason::UncapturedSnapshotStream: return 11;
        case sv3::SqliteV3ErrorReason::TransactionAlreadyActive: return 12;
#if !(defined(NEOGRAPH_NEGATIVE) && NEOGRAPH_CASE == 3)
        case sv3::SqliteV3ErrorReason::TransactionNotActive: return 13;
#endif
        case sv3::SqliteV3ErrorReason::DataVersionUnavailable: return 14;
        case sv3::SqliteV3ErrorReason::ReentrantStoreCall: return 15;
    }
    return -1;
}

int switch_record_v3_error_code(rv3::RecordV3ErrorCode code) {
    switch (code) {
        case rv3::RecordV3ErrorCode::Truncated: return 0;
        case rv3::RecordV3ErrorCode::NonMinimalHead: return 1;
        case rv3::RecordV3ErrorCode::IndefiniteLength: return 2;
        case rv3::RecordV3ErrorCode::ReservedAdditionalInfo: return 3;
        case rv3::RecordV3ErrorCode::UnsupportedSimpleValue: return 4;
        case rv3::RecordV3ErrorCode::UnsupportedTag: return 5;
        case rv3::RecordV3ErrorCode::WrongMajorType: return 6;
        case rv3::RecordV3ErrorCode::IntegerOutOfRange: return 7;
        case rv3::RecordV3ErrorCode::DepthExceeded: return 8;
        case rv3::RecordV3ErrorCode::TrailingBytes: return 9;
        case rv3::RecordV3ErrorCode::BadHeader: return 10;
        case rv3::RecordV3ErrorCode::UnknownProfile: return 11;
        case rv3::RecordV3ErrorCode::UnknownContainerVersion: return 12;
        case rv3::RecordV3ErrorCode::UnknownCodec: return 13;
        case rv3::RecordV3ErrorCode::CodecUnavailable: return 14;
        case rv3::RecordV3ErrorCode::BadProfile: return 15;
        case rv3::RecordV3ErrorCode::BodyTooLarge: return 16;
        case rv3::RecordV3ErrorCode::BodyLengthMismatch: return 17;
        case rv3::RecordV3ErrorCode::EntryCountMismatch: return 18;
        case rv3::RecordV3ErrorCode::BadEntry: return 19;
        case rv3::RecordV3ErrorCode::BadOwnId: return 20;
        case rv3::RecordV3ErrorCode::BadFramePosition: return 21;
        case rv3::RecordV3ErrorCode::FrameBroken: return 22;
        case rv3::RecordV3ErrorCode::BadRecordText: return 23;
        case rv3::RecordV3ErrorCode::NotCanonical: return 24;
        case rv3::RecordV3ErrorCode::UnknownFormat: return 25;
        case rv3::RecordV3ErrorCode::UnknownTable: return 26;
        case rv3::RecordV3ErrorCode::WrongStream: return 27;
        case rv3::RecordV3ErrorCode::UndeclaredMember: return 28;
        case rv3::RecordV3ErrorCode::PresenceMismatch: return 29;
        case rv3::RecordV3ErrorCode::TypeMismatch: return 30;
        case rv3::RecordV3ErrorCode::BadToken: return 31;
        case rv3::RecordV3ErrorCode::BadDigest: return 32;
        case rv3::RecordV3ErrorCode::BadUtf8: return 33;
        case rv3::RecordV3ErrorCode::UnsortedMapKeys: return 34;
        case rv3::RecordV3ErrorCode::UnsupportedFloat: return 35;
        case rv3::RecordV3ErrorCode::TupleLengthMismatch: return 36;
        case rv3::RecordV3ErrorCode::WrongTargetFormat: return 37;
        case rv3::RecordV3ErrorCode::MissingReference: return 38;
        case rv3::RecordV3ErrorCode::AmbiguousReference: return 39;
        case rv3::RecordV3ErrorCode::ReferenceMismatch: return 40;
        case rv3::RecordV3ErrorCode::ReferenceCycle: return 41;
        case rv3::RecordV3ErrorCode::DuplicateEntry: return 42;
        case rv3::RecordV3ErrorCode::BadScope: return 43;
        case rv3::RecordV3ErrorCode::BadReference: return 44;
        case rv3::RecordV3ErrorCode::IdMismatch: return 45;
        case rv3::RecordV3ErrorCode::CorruptBody: return 46;
        case rv3::RecordV3ErrorCode::AllocationFailed: return 47;
        case rv3::RecordV3ErrorCode::UnknownFieldTableVersion: return 48;
        case rv3::RecordV3ErrorCode::NoSegmentForStream: return 49;
        case rv3::RecordV3ErrorCode::BadPeers: return 50;
#if !(defined(NEOGRAPH_NEGATIVE) && NEOGRAPH_CASE == 4)
        case rv3::RecordV3ErrorCode::UnusedPeer: return 51;
#endif
    }
    return -1;
}

}  // namespace neograph_negative_compile
