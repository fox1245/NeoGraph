#include <gtest/gtest.h>

#include <neomcp/json.h>
#include <neomcp/json_schema.h>
#include <neomcp/profile.h>

#ifdef NEOGRAPH_TEST_HAS_NEOMCP_CLIENT
#include <neomcp/client.h>
#include <neomcp/client/http.h>
#include <neomcp/client/options.h>
#ifdef NEOGRAPH_TEST_HAS_NEOMCP_CLIENT_STDIO
#include <neomcp/client/stdio.h>
#endif
#include <neograph/mcp/client.h>
#endif

#ifdef NEOGRAPH_TEST_HAS_NEOMCP_SERVER
#include <neomcp/server.h>
#include <neomcp/stdio.h>
#include <neograph/mcp/server.h>
#endif

#ifdef NEOGRAPH_TEST_HAS_NEOMCP_HTTP
#include <neomcp/http_server.h>
#include <neograph/mcp/http_server.h>
#endif

#include <neograph/json.h>

#include <algorithm>
#include <string>
#include <variant>

namespace {

TEST(NeomcpWiring, BuiltinProfilesAndSchemaRegexCompileAndRun) {
    const auto revisions = neomcp::profile::builtin_revisions();
    EXPECT_FALSE(revisions.empty());
    EXPECT_NE(std::find(revisions.begin(), revisions.end(), "2026-07-28"), revisions.end());
    EXPECT_NE(std::find(revisions.begin(), revisions.end(), "2025-11-25"), revisions.end());

    const auto prof = neomcp::profile::builtin("2026-07-28");
    ASSERT_NE(prof, nullptr);
    EXPECT_EQ(prof->revision(), "2026-07-28");

    // Verify shared neojson ABI between NeoGraph and neomcp::json.
    const neomcp::json schema = neomcp::json::parse(
        R"({"type":"object","properties":{"id":{"type":"string","pattern":"^[a-z0-9_-]{3,16}$"}},"required":["id"]})");
    const auto compiled = neomcp::json_schema::Validator::compile(schema);
    ASSERT_TRUE(std::holds_alternative<neomcp::json_schema::Validator>(compiled));
    const auto& validator = std::get<neomcp::json_schema::Validator>(compiled);

    EXPECT_FALSE(validator.validate(neomcp::json::parse(R"({"id":"abc_123"})")).has_value());
    EXPECT_TRUE(validator.validate(neomcp::json::parse(R"({"id":"INVALID!"})")).has_value());

    const neograph::json ng_val = neograph::json::parse(R"({"id":"wire_ok"})");
    EXPECT_EQ(ng_val["id"].get<std::string>(), "wire_ok");
}

#ifdef NEOGRAPH_TEST_HAS_NEOMCP_CLIENT
TEST(NeomcpWiring, ClientTargetsAndHeadersCoexist) {
    neomcp::ClientOptions opts;
    opts.client_info.name = "neograph-wiring-test";
    opts.client_info.version = "0.1.0";
    EXPECT_EQ(opts.client_info.name, "neograph-wiring-test");

    neomcp::HttpEndpoint endpoint;
    endpoint.url = "http://127.0.0.1:8000/mcp";
    EXPECT_EQ(endpoint.url, "http://127.0.0.1:8000/mcp");

#ifdef NEOGRAPH_TEST_HAS_NEOMCP_CLIENT_STDIO
    neomcp::ChildProcess child;
    child.program = "mcp-server";
    EXPECT_FALSE(neomcp::inherited_environment().empty());
#endif

    neograph::mcp::MCPClientConfig ng_cfg;
    ng_cfg.request_timeout = std::chrono::milliseconds(5000);
    EXPECT_EQ(ng_cfg.request_timeout, std::chrono::milliseconds(5000));
}
#endif

#ifdef NEOGRAPH_TEST_HAS_NEOMCP_SERVER
TEST(NeomcpWiring, ServerAndStdioTargetsConstructCleanly) {
    neomcp::ServerOptions opts;
    opts.name = "neograph-wiring-server";
    opts.version = "0.1.0";
    neomcp::Server server(opts);
    auto ping_handle = server.tool(
        "ping",
        "Return pong",
        []() -> std::string { return "pong"; });
    (void)ping_handle;

    neomcp::StdioOptions stdio_opts;
    EXPECT_GT(stdio_opts.read_chunk_bytes, 0u);

    neograph::mcp::MCPServerConfig ng_server_cfg;
    ng_server_cfg.server_info = neograph::json{{"name", "ng-wiring"}, {"version", "0.1.0"}};
    neograph::mcp::MCPServer ng_server(std::move(ng_server_cfg));
    (void)ng_server;
}
#endif

#ifdef NEOGRAPH_TEST_HAS_NEOMCP_HTTP
TEST(NeomcpWiring, HttpServerTargetCoexistsWithHttplibAndAsio) {
    neomcp::HttpServerOptions http_opts;
    http_opts.path = "/mcp";
    EXPECT_EQ(http_opts.path, "/mcp");

    neograph::mcp::MCPHttpServerConfig ng_http_cfg;
    EXPECT_EQ(ng_http_cfg.endpoint, "/mcp");
}
#endif

}  // namespace
