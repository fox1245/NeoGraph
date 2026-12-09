#pragma once

#include "sqlite_v3_corpus_matrix.h"

#include <vector>

namespace neograph::program::detail::sqlite_v3::corpus {

inline const std::vector<ExpectedCaseMatrixRow> kEquivalentEncodingExpectedMatrix = {
    ExpectedCaseMatrixRow{
        "encoding.json_map.out_of_order_outer",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.json_map.out_of_order_nested",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.json_map.out_of_order_length_tie",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.json_map.duplicated_identical_member",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.json_map.duplicated_overwritten_member",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.json_map.duplicated_nonadjacent_member",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.float_int.positive_int_as_float64",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.float_int.zero_int_as_float64",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.float_int.invocation_int_as_float64",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.neg_zero.float64_in_json",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.neg_zero.float16_in_json",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.wider_float.float32_for_exact_half",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.wider_float.float16_for_exact_half",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.wider_float.non_minimal_uint_width_in_json",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.text_escape.overlong_utf8_slash_in_json",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.text_escape.overlong_utf8_newline_in_json",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.text_escape.non_minimal_cbor_text_head_in_json",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "encoding.text_escape.indefinite_chunked_cbor_text_in_slot",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
};

inline const std::vector<KnownGapRow> kEquivalentEncodingKnownGaps = {
};

}  // namespace neograph::program::detail::sqlite_v3::corpus
