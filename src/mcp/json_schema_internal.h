#pragma once

#include <neograph/api.h>
#include <neograph/json.h>

#include <string>
#include <string_view>

namespace neograph::mcp::detail {

/// Validate @p value against the schema produced by @p schema_factory, caching
/// the compiled schema validator under (@p cache_key, @p path).
NEOGRAPH_API void validate_json_value_with_cached_schema(
    const json&        value,
    std::string_view   cache_key,
    const json&      (*schema_factory)(),
    const std::string& subject = "JSON value",
    const std::string& path    = "$");

}  // namespace neograph::mcp::detail
