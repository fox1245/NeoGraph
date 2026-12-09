#pragma once

#include <neograph/api.h>
#include <neograph/json.h>

#include "sha256.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace neograph::detail {

// The limits one canonical JSON document is checked against: its byte length and its nesting depth.
inline constexpr std::size_t MAX_JSON_BYTES = 16u * 1024u * 1024u;
inline constexpr std::size_t MAX_JSON_DEPTH = 256;
inline constexpr std::size_t MATERIALIZED_NUMBER_BYTES = 32;

// Which limit a document exceeded: its nesting depth, or its size in bytes.
enum class JsonLimit : std::uint8_t { Depth, Bytes };

// A JSON document that exceeds a limit above. It derives from std::invalid_argument, so a caller that treats a
// malformed document and an oversized one alike is unchanged; a caller that must tell an oversized document from a
// lost race or a malformed one reads limit().
class NEOGRAPH_API JsonLimitExceeded : public std::invalid_argument {
public:
    JsonLimitExceeded(JsonLimit limit, const std::string& message)
        : std::invalid_argument(message), limit_(limit) {}
    [[nodiscard]] JsonLimit limit() const noexcept { return limit_; }

private:
    JsonLimit limit_;
};

// The work of the canonical writer and of the strict checks below, counted on the calling thread only while that
// thread is inside a V3LayerWorkScope (v3_layer_work_counts.h), as the v3 layer's own work counts are.
struct CanonicalJsonWorkCounts {
    std::uint64_t object_sorts       = 0;  // objects whose members the writer sorted
    std::uint64_t member_name_sets   = 0;  // objects whose member names the duplicate check kept in a set
    std::uint64_t string_byte_passes = 0;  // passes over the bytes of a string value or a member name
    std::uint64_t text_byte_passes   = 0;  // passes over a JSON text besides the reader's own
    std::uint64_t text_measures         = 0;  // measures of a whole canonical text (canonical_json_text_measure)
    std::uint64_t text_measure_bytes    = 0;  // the bytes of the texts measured
    std::uint64_t identities_hashed     = 0;  // identities computed by hashing (sha256_identity)
    std::uint64_t identity_bytes_hashed = 0;  // the bytes of the documents those identities were hashed from
    std::uint64_t strict_reads          = 0;  // texts read into a document within the limits of the strict parsers
    std::uint64_t strict_read_bytes     = 0;  // the bytes of the texts read
    std::uint64_t canonical_writes      = 0;  // documents the canonical writer wrote
    std::uint64_t canonical_write_bytes = 0;  // the bytes it wrote
};
NEOGRAPH_API CanonicalJsonWorkCounts canonical_json_work_counts() noexcept;
NEOGRAPH_API void                    reset_canonical_json_work_counts() noexcept;

NEOGRAPH_API json        owned_json_copy(const json& value);
NEOGRAPH_API std::string canonical_json_bytes(const json& value);
// Checks a text the canonical writer produced, or one assembled from canonical texts without whitespace, against the
// limits parse_json_strict applies to the whole of it, without parsing it: its byte length, the depth of every value in
// it, and the materialized size of its values. A text that passes is one parse_json_strict accepts as to these limits.
NEOGRAPH_API void        validate_canonical_json_text_limits(std::string_view bytes);
// The materialized size validate_canonical_json_text_limits charges `bytes` (each number at its fixed charge), after the
// same checks; a text over a limit throws as there.
NEOGRAPH_API std::size_t canonical_json_text_charge(std::string_view bytes);
// What the limits count of a canonical text: its materialized size (its charge, which is never less than its length)
// and the depth of its deepest value (the root is at depth 1).
struct CanonicalTextMeasure {
    std::size_t charge = 0;
    std::size_t depth  = 0;
};
// The measure of `bytes`, after the checks of validate_canonical_json_text_limits; a text over a limit throws as there.
NEOGRAPH_API CanonicalTextMeasure canonical_json_text_measure(std::string_view bytes);
// Same walk and refusal checks without incrementing CanonicalJsonWorkCounts::text_measures.
NEOGRAPH_API CanonicalTextMeasure canonical_json_text_measure_uncounted(std::string_view bytes);
// The charge of a string with the value `value` in a canonical text: its quotes and its escapes as the limits count them.
NEOGRAPH_API std::size_t canonical_json_string_charge(std::string_view value);
// The charge of `value` in a canonical text, as the limits count it, without writing it.
NEOGRAPH_API std::size_t canonical_json_value_charge(const json& value);
// The charge of the separator between two values of an array or two members of an object (and of a member's colon).
inline constexpr std::size_t CANONICAL_JSON_SEPARATOR_CHARGE = 1;
// The most a canonical text of at most `bytes` bytes is charged.
NEOGRAPH_API std::size_t canonical_json_text_charge_bound(std::size_t bytes) noexcept;
// The most a string whose value is at most `bytes` bytes and holds no control character is charged in a canonical text.
NEOGRAPH_API std::size_t canonical_json_string_charge_bound(std::size_t bytes) noexcept;
// The most a canonical text of at most `bytes` bytes is charged when it holds only arrays, objects and strings, and no
// control character in a string: its length.
NEOGRAPH_API std::size_t canonical_json_string_text_charge_bound(std::size_t bytes) noexcept;
// The canonical text of `value` (canonical_json_bytes) with its measure (what canonical_json_text_measure gives of that
// text), and the charge of `part`, a value inside `value` found by identity (nothing when `value` holds no such value),
// all taken in the writer's own limit walk: no second pass over the text.
struct MeasuredCanonicalText {
    std::string                text;
    CanonicalTextMeasure       measure;
    std::optional<std::size_t> part_charge;
};
NEOGRAPH_API MeasuredCanonicalText canonical_json_bytes_measured(const json& value, const void* part);
NEOGRAPH_API std::string canonical_json_bytes_unchecked(const json& value);
NEOGRAPH_API std::size_t canonical_json_append_string(std::string&     out,
                                                      std::string_view value,
                                                      std::size_t      current_charge = 0);
struct CanonicalSubvalueAppendResult {
    std::size_t charge  = 0;
    std::size_t deepest = 0;
};
NEOGRAPH_API std::size_t canonical_json_append_subvalue(std::string& out,
                                                        const json&  value,
                                                        std::size_t  parent_depth,
                                                        std::size_t  current_charge);
NEOGRAPH_API CanonicalSubvalueAppendResult canonical_json_append_subvalue_measured(
    std::string& out,
    const json&  value,
    std::size_t  parent_depth,
    std::size_t  current_charge);
NEOGRAPH_API json        parse_json_strict(std::string_view bytes);
NEOGRAPH_API json        parse_json_strict_without_canonicalizing(std::string_view bytes);
NEOGRAPH_API json        parse_vouched_json(std::string_view bytes);
NEOGRAPH_API std::string sha256_identity(std::string_view preamble,
                                         std::string_view domain,
                                         std::string_view bytes);
NEOGRAPH_API bool        is_sha256_identity(std::string_view value) noexcept;
// The form of an identity sha256_identity gives and is_sha256_identity accepts: this prefix, then the digest in lowercase
// hexadecimal, two digits to a byte.
inline constexpr std::string_view SHA256_IDENTITY_PREFIX = "sha256:";
inline constexpr std::size_t      SHA256_IDENTITY_LENGTH = SHA256_IDENTITY_PREFIX.size() + 2 * SHA256_DIGEST_BYTES;

NEOGRAPH_API bool        is_semantic_version(std::string_view value) noexcept;
NEOGRAPH_API void        validate_utf8(std::string_view value);
NEOGRAPH_API void        validate_token(std::string_view value, std::string_view field);
NEOGRAPH_API void        validate_json_pointer(std::string_view value);
NEOGRAPH_API void        reject_unknown_fields(
    const json& value,
    std::string_view object_name,
    std::initializer_list<std::string_view> allowed_fields);

}  // namespace neograph::detail
