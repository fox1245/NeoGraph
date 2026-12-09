#pragma once

#include "sqlite_v3_corpus_matrix.h"

#include <vector>

namespace neograph::program::detail::sqlite_v3::corpus {

inline const std::vector<ExpectedCaseMatrixRow> kRefSegmentIndexExpectedMatrix = {
    ExpectedCaseMatrixRow{
        "corrupt.SegmentNotHeld",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.UnknownFormat",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.DuplicateEntry",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.MissingEntry",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.BeyondRef",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedOtherReason, record_v3::RecordV3ErrorCode::FrameBroken},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.NoTableRow",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedOtherReason, ProgramTransitionPublishResult::Conflict},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.JournalSequence",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.JournalHead",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.OwnerMismatch",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.SubjectMismatch",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.RefHeadId",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.RefFence",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.LeaseColumns",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.CommandColumn",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.EffectRow",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.SynthesisRow",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.CapsuleRow",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.RunLineageColumn",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.GenerationRow",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.GenerationPeer",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.GenerationColumn",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.GenerationRecord",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.RelationEpoch",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.ChildColumn",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::Accepted, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.ChildRow",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.RowParent",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.JournalChain",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::Accepted, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.FenceDecreased",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.TakeoverLineage",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.IndexRowRecord",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedOtherReason, record_v3::RecordV3ErrorCode::FrameBroken},
        }},
    },
    ExpectedCaseMatrixRow{
        "corrupt.PeerSubject",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "sqlite_error.UnknownFormatVersion",
        {{
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "sqlite_error.UnknownMetadataVersion",
        {{
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "sqlite_error.CorruptStoreHeader",
        {{
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "sqlite_error.CodecProfileMismatch",
        {{
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "sqlite_error.DualStreamLayout",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "sqlite_error.StageRefused",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "verdict.RunLineageOrdinalSet",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "verdict.SegmentKeyTaken",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "verdict.UniqueKeyTaken",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.Truncated",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.NonMinimalHead",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.IndefiniteLength",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.ReservedAdditionalInfo",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.UnsupportedSimpleValue",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.UnsupportedTag",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.WrongMajorType",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.IntegerOutOfRange",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.DepthExceeded",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.TrailingBytes",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.BadHeader",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.UnknownProfile",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.UnknownContainerVersion",
        {{
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.UnknownCodec",
        {{
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.UnknownFieldTableVersion",
        {{
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.BadProfile",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.BodyTooLarge",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.BodyLengthMismatch",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.EntryCountMismatch",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.BadEntry",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.BadOwnId",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.BadFramePosition",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.FrameBroken",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedOtherReason, memory_v3::CorruptReason::SegmentNotHeld},
            {MatrixOutcomeKind::RefusedOtherReason, memory_v3::CorruptReason::SegmentNotHeld},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.UnknownFormat",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.UnknownTable",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.TupleLengthMismatch",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.PresenceMismatch",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.TypeMismatch",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.BadToken",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.BadDigest",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.BadUtf8",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.UnsortedMapKeys",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.UnsupportedFloat",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.WrongTargetFormat",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.MissingReference",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.AmbiguousReference",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedOtherReason, record_v3::RecordV3ErrorCode::MissingReference},
            {MatrixOutcomeKind::RefusedOtherReason, record_v3::RecordV3ErrorCode::MissingReference},
            {MatrixOutcomeKind::RefusedOtherReason, record_v3::RecordV3ErrorCode::MissingReference},
        }},
    },
    ExpectedCaseMatrixRow{
        // Two entries of one id whose omitted member differs: every read that reaches the entry refuses it.
        "record_error.DuplicateEntry",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.BadReference",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.IdMismatch",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.BadPeers",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_error.UnusedPeer",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_schema.format.neograph-program-event.owning_stream",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_schema.format.neograph-program-run-lineage.own_id",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "record_schema.table.neograph-program-run-lineage.v1",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "digest.effect_id_index.names_nothing",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "digest.synthesis_head_index.names_nothing",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "digest.capsule_index.names_nothing",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
};

inline const std::vector<KnownGapRow> kRefSegmentIndexKnownGaps = {
};

inline const std::vector<ExpectedCaseMatrixRow> kCoupledExpectedMatrix = {
    ExpectedCaseMatrixRow{
        "coupled.segment_and_index.effect_id",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "coupled.segment_and_index.synthesis_head",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedOtherReason, memory_v3::CorruptReason::SegmentNotHeld},
            {MatrixOutcomeKind::RefusedOtherReason, memory_v3::CorruptReason::SegmentNotHeld},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "coupled.segment_and_index.capsule",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "coupled.segment_and_index.generation",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedOtherReason, record_v3::RecordV3ErrorCode::MissingReference},
            {MatrixOutcomeKind::RefusedOtherReason, record_v3::RecordV3ErrorCode::MissingReference},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "coupled.segment_and_index.child",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "coupled.stream_rows.child_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedOtherReason, ProgramTransitionPublishResult::Conflict},
        }},
    },
    ExpectedCaseMatrixRow{
        "coupled.stream_rows.main_lineage",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "coupled.stream_rows.main_relation",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedOtherReason, ProgramChildRelationRefusal::RowMissing},
        }},
    },
    ExpectedCaseMatrixRow{
        "coupled.stream_rows.effect_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedOtherReason, ProgramTransitionPublishResult::Conflict},
        }},
    },
    ExpectedCaseMatrixRow{
        "coupled.ref_and_lineage.rollback_refs_keep_segments",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedOtherReason, memory_v3::VerdictKind::SegmentKeyTaken},
        }},
    },
    ExpectedCaseMatrixRow{
        "coupled.ref_and_lineage.split_run_ref_and_lineage_ref",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "coupled.ref_and_lineage.sever_run_lineage_and_lineage_ref",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
};

inline const std::vector<KnownGapRow> kCoupledKnownGaps = {
    KnownGapRow{"coupled.stream_rows.child_run", "delete_all_stream_rows_of_child_run", "PointReadHead,Replay,VerifyStoredHistory,WriteOnStream", "PointReadHead:Accepted, Replay:Accepted, VerifyStoredHistory:Accepted, WriteOnStream:Conflict"},
    KnownGapRow{"coupled.stream_rows.main_relation", "delete_all_stream_rows_of_main_relation", "PointReadHead,Replay,WriteOnStream", "PointReadHead:Accepted, Replay:Accepted, WriteOnStream:RowMissing"},
    KnownGapRow{"coupled.stream_rows.effect_run", "delete_all_stream_rows_of_effect_run", "PointReadHead,Replay,VerifyStoredHistory,WriteOnStream", "PointReadHead:Accepted, Replay:Accepted, VerifyStoredHistory:Accepted, WriteOnStream:Conflict"},
    KnownGapRow{"coupled.ref_and_lineage.rollback_refs_keep_segments", "rewind_run_ref_and_lineage_ref_together_to_seq_1", "PointReadHead,Replay,VerifyStoredHistory,WriteOnStream", "PointReadHead:Accepted, Replay:Accepted, VerifyStoredHistory:Accepted, WriteOnStream:SegmentKeyTaken"},
};

}  // namespace neograph::program::detail::sqlite_v3::corpus
