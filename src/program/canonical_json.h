#pragma once

#include "../core/canonical_json.h"

#include <neograph/api.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace neograph::program::detail {

using neograph::detail::is_semantic_version;
using neograph::detail::is_sha256_identity;
using neograph::detail::owned_json_copy;
using neograph::detail::reject_unknown_fields;
using neograph::detail::validate_json_pointer;
using neograph::detail::validate_token;
using neograph::detail::validate_utf8;

#if defined(NEOGRAPH_PROGRAM_TESTING)
struct V3WorkCounts {
    std::uint64_t strict_parses     = 0;
    std::uint64_t canonicalisations = 0;
    std::uint64_t identity_hashes   = 0;

    friend constexpr bool operator==(const V3WorkCounts&, const V3WorkCounts&) noexcept = default;
};

struct V3EncoderWorkCounts {
    std::uint64_t json_deep_copies        = 0;
    std::uint64_t strict_tree_validations = 0;
    std::uint64_t member_lookups          = 0;

    friend constexpr bool operator==(const V3EncoderWorkCounts&, const V3EncoderWorkCounts&) noexcept = default;
};

NEOGRAPH_PROGRAM_API json          parse_json_strict(std::string_view bytes);
NEOGRAPH_PROGRAM_API json          parse_json_strict_v3_layer(std::string_view bytes);
NEOGRAPH_PROGRAM_API json          parse_vouched_json_v3_layer(std::string_view bytes);
NEOGRAPH_PROGRAM_API std::string   canonical_json_bytes(const json& value);
NEOGRAPH_PROGRAM_API std::string   canonical_json_bytes_unchecked(const json& value);
NEOGRAPH_PROGRAM_API std::string   sha256_identity(std::string_view preamble,
                                                   std::string_view domain,
                                                   std::string_view bytes);
NEOGRAPH_PROGRAM_API std::string   sha256_identity(std::string_view domain,
                                                   std::string_view bytes);
NEOGRAPH_PROGRAM_API std::uint64_t record_json_parse_count() noexcept;
NEOGRAPH_PROGRAM_API void          reset_record_json_parse_count() noexcept;
NEOGRAPH_PROGRAM_API V3WorkCounts  v3_work_counts() noexcept;
NEOGRAPH_PROGRAM_API std::uint64_t v3_strict_parse_count() noexcept;
NEOGRAPH_PROGRAM_API std::uint64_t v3_canonicalisation_count() noexcept;
NEOGRAPH_PROGRAM_API std::uint64_t v3_identity_hash_count() noexcept;
NEOGRAPH_PROGRAM_API V3EncoderWorkCounts v3_encoder_work_counts() noexcept;
NEOGRAPH_PROGRAM_API std::uint64_t       v3_json_deep_copy_count() noexcept;
NEOGRAPH_PROGRAM_API std::uint64_t       v3_strict_tree_validation_count() noexcept;
NEOGRAPH_PROGRAM_API std::uint64_t       v3_member_lookup_count() noexcept;
NEOGRAPH_PROGRAM_API void          reset_v3_work_counts() noexcept;
NEOGRAPH_PROGRAM_API void          note_v3_canonicalisation_for_testing() noexcept;
#else
inline void note_v3_canonicalisation_for_testing() noexcept {}
using neograph::detail::canonical_json_bytes;
using neograph::detail::canonical_json_bytes_unchecked;
using neograph::detail::parse_json_strict;

inline json parse_json_strict_v3_layer(std::string_view bytes) {
    return neograph::detail::parse_json_strict(bytes);
}

inline json parse_vouched_json_v3_layer(std::string_view bytes) {
    return neograph::detail::parse_vouched_json(bytes);
}

inline std::string sha256_identity(std::string_view preamble,
                                   std::string_view domain,
                                   std::string_view bytes) {
    return neograph::detail::sha256_identity(preamble, domain, bytes);
}

inline std::string sha256_identity(std::string_view domain, std::string_view bytes) {
    return neograph::detail::sha256_identity(
        "NeoGraph Program identity v1", domain, bytes);
}
#endif

}  // namespace neograph::program::detail
