/**
 * @file tool_spec_cache_internal.h
 * @brief Internal MCP tool-spec and schema-validator cache hooks for tests.
 */
#pragma once

#include <neograph/api.h>

#include <cstdint>

namespace neograph::mcp::detail {

NEOGRAPH_MCP_SERVER_API std::uint64_t mcp_schema_validator_cache_misses_for_testing() noexcept;
NEOGRAPH_MCP_SERVER_API std::uint64_t mcp_tool_spec_cache_misses_for_testing() noexcept;
NEOGRAPH_MCP_SERVER_API void          clear_mcp_tool_spec_caches_for_testing() noexcept;

}  // namespace neograph::mcp::detail
