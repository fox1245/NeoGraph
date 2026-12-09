#pragma once

#include "sqlite_v3_corpus_matrix.h"

#include <sqlite3.h>

#include <vector>

namespace neograph::program::detail::sqlite_v3::corpus {

inline const std::vector<ExpectedCaseMatrixRow> kPointerMisdirectionExpectedMatrix = {
    ExpectedCaseMatrixRow{
        "pointer.ref_head.run_ref.nothing",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.ref_head.run_ref.other_format",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.ref_head.run_ref.older_same_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.ref_head.run_ref.other_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.ref_head.lineage_ref.nothing",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.ref_head.lineage_ref.other_format",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.ref_head.lineage_ref.older_same_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.ref_head.lineage_ref.other_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.ref_head.relation_ref.nothing",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.ref_head.relation_ref.other_format",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.ref_head.relation_ref.older_same_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.ref_head.relation_ref.other_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.index.nothing",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedOtherReason, memory_v3::CorruptReason::SegmentNotHeld},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedOtherReason, memory_v3::CorruptReason::SegmentNotHeld},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.index.other_format",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.index.other_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.tuple_ref.journal_record.nothing",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.tuple_ref.journal_record.other_format",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.tuple_ref.journal_record.older_same_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.tuple_ref.journal_record.other_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.tuple_ref.run_record.nothing",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.tuple_ref.run_record.other_format",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.tuple_ref.run_record.older_same_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.tuple_ref.run_record.other_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.peer_tag.nothing",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.peer_tag.other_format",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.peer_tag.older_same_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedOtherReason, UntypedException{}},
            {MatrixOutcomeKind::RefusedOtherReason, UntypedException{}},
            {MatrixOutcomeKind::RefusedOtherReason, UntypedException{}},
            {MatrixOutcomeKind::RefusedOtherReason, UntypedException{}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.peer_tag.other_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedOtherReason, UntypedException{}},
            {MatrixOutcomeKind::RefusedOtherReason, UntypedException{}},
            {MatrixOutcomeKind::RefusedOtherReason, UntypedException{}},
            {MatrixOutcomeKind::RefusedOtherReason, UntypedException{}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.peers_column.nothing",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.peers_column.other_format",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.peers_column.older_same_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "pointer.peers_column.other_run",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedOtherReason, UntypedException{}},
            {MatrixOutcomeKind::RefusedOtherReason, UntypedException{}},
            {MatrixOutcomeKind::RefusedOtherReason, UntypedException{}},
            {MatrixOutcomeKind::RefusedOtherReason, UntypedException{}},
        }},
    },
};

inline const std::vector<RefusedByDatabaseRow> kPointerMisdirectionRefusedByDatabase = {
    RefusedByDatabaseRow{
        "pointer.index.older_same_run",
        "point_child_index_sequence_to_older_relation_segment_same_run",
        SQLITE_CONSTRAINT_PRIMARYKEY,
        "UNIQUE constraint failed: child_index.owner_ordinal, child_index.parent_run_ordinal, child_index.child_run_ordinal, child_index.sequence"},
};

inline const std::vector<KnownGapRow> kPointerMisdirectionKnownGaps = {
    KnownGapRow{"pointer.peer_tag.older_same_run", "point_peer_tag_to_older_lineage_head_same_run", "PointReadHead,Replay,VerifyStoredHistory,WriteOnStream", "PointReadHead:UntypedException, Replay:UntypedException, VerifyStoredHistory:UntypedException, WriteOnStream:UntypedException", KnownGapKind::ProductQuestion},
    KnownGapRow{"pointer.peer_tag.other_run", "point_peer_tag_to_other_run_lineage_head", "PointReadHead,Replay,VerifyStoredHistory,WriteOnStream", "PointReadHead:UntypedException, Replay:UntypedException, VerifyStoredHistory:UntypedException, WriteOnStream:UntypedException", KnownGapKind::ProductQuestion},
    KnownGapRow{"pointer.peers_column.other_run", "point_peers_column_and_tag_to_other_run_lineage_segment_same_seq", "PointReadHead,Replay,VerifyStoredHistory,WriteOnStream", "PointReadHead:UntypedException, Replay:UntypedException, VerifyStoredHistory:UntypedException, WriteOnStream:UntypedException", KnownGapKind::ProductQuestion},
};

}  // namespace neograph::program::detail::sqlite_v3::corpus
