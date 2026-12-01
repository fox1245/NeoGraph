/**
 * @file server_stdio_internal.h
 * @brief Internal MCP stdio descriptor-loop entry point for testing.
 */
#pragma once

#include <neograph/api.h>

#include <ostream>

namespace neograph::mcp {

class MCPServer;

namespace detail {

struct MCPServerStdioAccess {
    NEOGRAPH_MCP_SERVER_API static void run_on_fd(MCPServer& server, int in_fd, std::ostream& out);
};

} // namespace detail

} // namespace neograph::mcp
