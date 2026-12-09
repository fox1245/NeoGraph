// Wire-protocol coverage for MCPClient HTTP transport after Stage 3 /
// Semester 2.6.
//
// MCPClient now drives the HTTP path through neograph::async::async_post
// behind both the existing sync rpc_call() and the new rpc_call_async().
// httplib::Client is gone from this file. These tests stand up a local
// httplib::Server speaking minimal MCP JSON-RPC and check that:
//   1. rpc_call_async() resolves to the parsed `result` field.
//   2. The sync rpc_call() returns the same shape via run_sync.
//   3. SSE-framed responses (event: message\ndata: {...}) are parsed.
//   4. JSON-RPC errors surface as runtime_error with the server's message.
//
// The MCP repo had no automated MCP tests prior to this — the examples
// covered the happy path manually. The async migration is the natural
// moment to add a regression net.

#include <gtest/gtest.h>
#include <neograph/mcp/client.h>
#include <neograph/async/run_sync.h>
#include <neograph/graph/cancel.h>
#include <neograph/tool_dispatch.h>
#include <neograph/graph/types.h>
#include <neograph/tool_execution.h>

#ifdef NEOGRAPH_TESTS_HAVE_OPENSSL
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif
#include <httplib.h>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>
#include <string>
#include <thread>

using namespace neograph;

namespace {

struct MockMcpServer {
    httplib::Server svr;
    std::thread     t;
    int             port = 0;
    std::atomic<int> request_count{0};

    // Per-request control surface.
    std::string     content_type = "application/json";
    int             status = 200;
    std::string     body_template = R"({"jsonrpc":"2.0","id":%ID%,"result":{"echo":"%METHOD%"}})";

    MockMcpServer() {
        svr.Post("/mcp", [this](const httplib::Request& req,
                                httplib::Response& res) {
            request_count.fetch_add(1, std::memory_order_relaxed);
            res.status = status;
            // Pull id + method out of the request body and substitute
            // them into the response template — keeps the mock generic
            // across rpc_call_async/rpc_call without per-test handlers.
            int id = 0;
            std::string method;
            try {
                auto parsed = json::parse(req.body);
                if (parsed.is_object()) {
                    id = parsed.value("id", 0);
                    method = parsed.value("method", std::string{});
                }
            } catch (...) {
                // unparseable body -> id stays 0, method stays empty
            }
            if (status == 200 && method == "initialize") {
                res.set_content(
                    R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                        R"(,"result":{"protocolVersion":"2025-11-25","capabilities":{"tools":{}},"serverInfo":{"name":"mock","version":"1"}}})",
                    "application/json");
                return;
            }
            if (status == 200 && method == "notifications/initialized") {
                res.status = 204;
                return;
            }
            std::string body = body_template;
            auto replace_all = [&](const std::string& from, const std::string& to) {
                size_t p = 0;
                while ((p = body.find(from, p)) != std::string::npos) {
                    body.replace(p, from.size(), to);
                    p += to.size();
                }
            };
            replace_all("%ID%", std::to_string(id));
            replace_all("%METHOD%", method);
            res.set_content(body, content_type.c_str());
        });

        port = svr.bind_to_any_port("127.0.0.1");
        t = std::thread([this] { svr.listen_after_bind(); });
        for (int i = 0; i < 200 && !svr.is_running(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    ~MockMcpServer() {
        svr.stop();
        if (t.joinable()) t.join();
    }

    // The endpoint URL, as given to the client (MCP-C-04).
    std::string url() const {
        return "http://127.0.0.1:" + std::to_string(port) + "/mcp";
    }
};

struct ServerGuard {
    explicit ServerGuard(httplib::Server& server)
      : svr(server)
      , port(svr.bind_to_any_port("127.0.0.1"))
      , thread([this] { svr.listen_after_bind(); })
    {
        for (int i = 0; i < 200 && !svr.is_running(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    ~ServerGuard() {
        svr.stop();
        if (thread.joinable()) thread.join();
    }

    httplib::Server& svr;
    int port;
    std::thread thread;
};

// Answer the MCP handshake for a mock that tests something else: the client
// shakes hands before its first request (MCP-C-15). True when it answered.
bool answer_handshake(const json& request, httplib::Response& res) {
    const auto method = request.value("method", std::string{});
    if (method == "notifications/initialized") {
        res.status = 202;
        return true;
    }
    if (method != "initialize") return false;
    res.set_content(json{{"jsonrpc", "2.0"}, {"id", request.at("id")},
                         {"result", {{"protocolVersion", "2025-11-25"},
                                     {"capabilities", json::object()},
                                     {"serverInfo", {{"name", "mock"}, {"version", "1"}}}}}}
                        .dump(),
                    "application/json");
    return true;
}

} // namespace

TEST(MCPClientAsync, RpcCallAsyncReturnsResultField) {
    MockMcpServer mock;
    ASSERT_GT(mock.port, 0);

    mcp::MCPClient client(mock.url());

    asio::io_context io;
    json result;
    asio::co_spawn(
        io,
        [&]() -> asio::awaitable<void> {
            result = co_await client.rpc_call_async("ping", json::object());
        },
        asio::detached);
    io.run();

    EXPECT_TRUE(result.is_object());
    EXPECT_EQ(result.value("echo", ""), "ping");
    // initialize and notifications/initialized come first (MCP-C-15).
    EXPECT_EQ(mock.request_count.load(), 3);
}

TEST(MCPClientAsync, SyncRpcCallBridgesThroughAsync) {
    MockMcpServer mock;
    mcp::MCPClient client(mock.url());

    auto result = client.call_tool("greet", json{{"name", "world"}});

    EXPECT_TRUE(result.is_object());
    EXPECT_EQ(result.value("echo", ""), "tools/call");
    EXPECT_EQ(mock.request_count.load(), 3);
}

TEST(MCPClientAsync, ParsesSseFramedResponse) {
    MockMcpServer mock;
    mock.content_type = "text/event-stream";
    mock.body_template =
        "event: message\n"
        "data: {\"jsonrpc\":\"2.0\",\"id\":%ID%,\"result\":{\"sse\":true}}\n"
        "\n";

    mcp::MCPClient client(mock.url());

    auto result = client.call_tool("any", json::object());
    EXPECT_TRUE(result.is_object());
    EXPECT_EQ(result.value("sse", false), true);
}

TEST(MCPClientAsync, JsonRpcErrorPreservesServerCode) {
    MockMcpServer mock;
    mock.body_template =
        R"({"jsonrpc":"2.0","id":%ID%,"error":{"code":-32601,"message":"method not found"}})";

    mcp::MCPClient client(mock.url());

    try {
        client.call_tool("missing", json::object());
        FAIL() << "expected MCPError";
    } catch (const mcp::MCPError& e) {
        EXPECT_EQ(e.code(), -32601);
        EXPECT_NE(std::string(e.what()).find("method not found"),
                  std::string::npos);
    }
}

TEST(MCPClientAsync, RejectsMismatchedJsonRpcResponseId) {
    MockMcpServer mock;
    mock.body_template =
        R"({"jsonrpc":"2.0","id":999999,"result":{"ok":true}})";

    mcp::MCPClient client(mock.url());
    try {
        client.call_tool("mismatched", json::object());
        FAIL() << "expected mismatched response id to fail";
    } catch (const mcp::MCPTransportError& e) {
        EXPECT_EQ(e.failure(), mcp::MCPFailure::protocol);
        EXPECT_NE(std::string(e.what()).find("id does not match"),
                  std::string::npos);
    }
}

TEST(MCPClientAsync, NonOkHttpStatusSurfacesAsRuntimeError) {
    MockMcpServer mock;
    mock.status = 500;
    mock.body_template = R"({"error":"server boom"})";

    mcp::MCPClient client(mock.url());

    try {
        client.call_tool("x", json::object());
        FAIL() << "expected HTTP status error";
    } catch (const mcp::MCPTransportError& e) {
        EXPECT_EQ(e.failure(), mcp::MCPFailure::http_status);
        EXPECT_EQ(e.http_status(), 500);
    }
}

TEST(MCPClientAsync, NotFoundDoesNotTerminateAndThrowsRuntimeError) {
    // Regression for issue #65: a 404 from the MCP HTTP path used to escape
    // the sync call as an exception that callers could (and an example
    // didn't) catch. Here we assert the library surfaces a *catchable*
    // std::runtime_error rather than aborting the process — and that the
    // message carries the request URL so a misconfigured path is obvious
    // (issue #66 friendly-error half).
    httplib::Server svr;
    // Register nothing on the MCP path → httplib answers 404 for any POST.
    int port = svr.bind_to_any_port("127.0.0.1");
    std::thread t([&] { svr.listen_after_bind(); });
    for (int i = 0; i < 200 && !svr.is_running(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(svr.is_running());

    mcp::MCPClient client("http://127.0.0.1:" + std::to_string(port) + "/mcp");

    bool threw_runtime_error = false;
    try {
        client.call_tool("x", json::object());
    } catch (const std::runtime_error& e) {
        threw_runtime_error = true;
        std::string what = e.what();
        // HTTP status and the request URL must both appear.
        EXPECT_NE(what.find("404"), std::string::npos);
        EXPECT_NE(what.find("127.0.0.1"), std::string::npos);
    }
    EXPECT_TRUE(threw_runtime_error);

    svr.stop();
    if (t.joinable()) t.join();
}

TEST(MCPClientAsync, UrlWithMcpSuffixIsNotDoubled) {
    // Regression for issue #66: a user-supplied URL that already ends in
    // `/mcp` must resolve to `/mcp`, not `/mcp/mcp`. We register a handler
    // ONLY at `/mcp`; if the client doubled the suffix it would request
    // `/mcp/mcp` and httplib would 404 (which call_tool turns into a throw).
    std::atomic<int> hits_mcp{0};
    httplib::Server svr;
    svr.Post("/mcp", [&](const httplib::Request& req, httplib::Response& res) {
        hits_mcp.fetch_add(1, std::memory_order_relaxed);
        int id = 0;
        std::string method;
        try {
            auto parsed = json::parse(req.body);
            if (parsed.is_object()) {
                id = parsed.value("id", 0);
                method = parsed.value("method", std::string{});
            }
        } catch (...) { }
        if (method == "notifications/initialized") {
            res.status = 204;
            return;
        }
        if (method == "initialize") {
            res.set_content(
                R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                    R"(,"result":{"protocolVersion":"2025-11-25","capabilities":{},"serverInfo":{"name":"url-test","version":"1"}}})",
                "application/json");
            return;
        }
        res.set_content(
            R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                R"(,"result":{"ok":true}})",
            "application/json");
    });
    int port = svr.bind_to_any_port("127.0.0.1");
    std::thread t([&] { svr.listen_after_bind(); });
    for (int i = 0; i < 200 && !svr.is_running(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(svr.is_running());

    // URL already carries the `/mcp` path the spec endpoint uses.
    mcp::MCPClient client(
        "http://127.0.0.1:" + std::to_string(port) + "/mcp");
    auto result = client.call_tool("ping", json::object());

    EXPECT_TRUE(result.is_object());
    EXPECT_EQ(result.value("ok", false), true);
    // initialize + initialized notification + tools/call all reached /mcp.
    EXPECT_EQ(hits_mcp.load(), 3);

    svr.stop();
    if (t.joinable()) t.join();
}

TEST(MCPClientAsync, SessionIdHeaderRoundTrips) {
    // Regression for the Mcp-Session-Id tracking that was lost in the
    // Sem 2.6 httplib → async_post migration and restored in the
    // follow-up commit. The server sends Mcp-Session-Id on the first
    // response; subsequent requests must echo it back verbatim, so
    // server-side session state stays routable.
    std::atomic<int> seen_session_echoes{0};
    std::string assigned_sid = "sess-abc123";

    httplib::Server svr;
    svr.Post("/mcp", [&](const httplib::Request& req, httplib::Response& res) {
        // If the client already carries a session id, it must be the
        // one we issued. Count those echoes.
        auto client_sid = req.get_header_value("Mcp-Session-Id");
        if (!client_sid.empty()) {
            EXPECT_EQ(client_sid, assigned_sid);
            seen_session_echoes.fetch_add(1, std::memory_order_relaxed);
        }

        // Always reply with the assigned session id so the client's
        // tracking stays refreshed.
        res.set_header("Mcp-Session-Id", assigned_sid);
        int id = 0;
        std::string method;
        try {
            auto parsed = json::parse(req.body);
            if (parsed.is_object()) {
                id = parsed.value("id", 0);
                method = parsed.value("method", std::string{});
            }
        } catch (...) { }
        if (method == "notifications/initialized") {
            res.status = 204;
            return;
        }
        if (method == "initialize") {
            std::string body = R"({"jsonrpc":"2.0","id":)"
                + std::to_string(id)
                + R"(,"result":{"protocolVersion":"2025-11-25","capabilities":{},"serverInfo":{"name":"session-test","version":"1"}}})";
            res.set_content(body, "application/json");
            return;
        }
        std::string body = R"({"jsonrpc":"2.0","id":)"
            + std::to_string(id) + R"(,"result":{"ok":true}})";
        res.set_content(body, "application/json");
    });

    int port = svr.bind_to_any_port("127.0.0.1");
    std::thread t([&] { svr.listen_after_bind(); });
    for (int i = 0; i < 200 && !svr.is_running(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(svr.is_running());

    mcp::MCPClient client("http://127.0.0.1:" + std::to_string(port) + "/mcp");
    // First call: no session id yet — server assigns one.
    client.call_tool("first", json::object());
    // Subsequent calls: must carry the assigned id back.
    client.call_tool("second", json::object());
    client.call_tool("third",  json::object());

    svr.stop();
    if (t.joinable()) t.join();

    // initialize assigns the id; the notification and three tool calls echo it.
    EXPECT_EQ(seen_session_echoes.load(), 4);
}

TEST(MCPClientAsync, StrictLifecyclePaginationAndRichResults) {
    std::atomic<int> initialize_count{0};
    std::atomic<int> notification_count{0};
    std::atomic<int> list_count{0};
    std::atomic<int> call_count{0};
    std::atomic<int> violations{0};
    std::atomic<bool> initialized{false};
    const std::string sid = "strict-session";

    httplib::Server svr;
    svr.Post("/mcp", [&](const httplib::Request& req, httplib::Response& res) {
        json request = json::parse(req.body);
        const auto method = request.value("method", std::string{});
        const int id = request.value("id", 0);

        auto reply = [&](json result) {
            res.set_content(json{{"jsonrpc", "2.0"}, {"id", id},
                                 {"result", std::move(result)}}.dump(),
                            "application/json");
        };
        auto rpc_error = [&](int code, const std::string& message, json data) {
            res.set_content(json{{"jsonrpc", "2.0"}, {"id", id},
                                 {"error", {{"code", code},
                                            {"message", message},
                                            {"data", std::move(data)}}}}.dump(),
                            "application/json");
        };

        if (req.get_header_value("X-Static") != "static-value"
            || req.get_header_value("Authorization") != "Bearer dynamic-token") {
            violations.fetch_add(1, std::memory_order_relaxed);
        }

        if (method == "initialize") {
            if (initialize_count.fetch_add(1, std::memory_order_relaxed) != 0) {
                rpc_error(-32001, "repeated initialize", nullptr);
                return;
            }
            res.set_header("Mcp-Session-Id", sid);
            reply({{"protocolVersion", "2025-11-25"},
                   {"capabilities", {{"tools", {{"listChanged", true}}}}},
                   {"serverInfo", {{"name", "strict"}, {"version", "1.2.3"}}},
                   {"instructions", "Use typed results."}});
            return;
        }

        if (req.get_header_value("Mcp-Session-Id") != sid
            || req.get_header_value("MCP-Protocol-Version") != "2025-11-25") {
            violations.fetch_add(1, std::memory_order_relaxed);
        }
        if (method == "notifications/initialized") {
            notification_count.fetch_add(1, std::memory_order_relaxed);
            initialized.store(true, std::memory_order_release);
            res.status = 204;
            return;
        }
        if (!initialized.load(std::memory_order_acquire)) {
            violations.fetch_add(1, std::memory_order_relaxed);
            rpc_error(-32002, "not initialized", nullptr);
            return;
        }

        if (method == "tools/list") {
            list_count.fetch_add(1, std::memory_order_relaxed);
            const auto& params = request.value("params", json::object());
            if (!params.contains("cursor")) {
                reply({
                    {"tools", json::array({{
                        {"name", "rich"},
                        {"title", "Rich result"},
                        {"description", "Returns every supported result shape"},
                        {"icons", json::array({{{"src", "data:image/png;base64,AA=="},
                                                {"mimeType", "image/png"}}})},
                        {"inputSchema", {{"type", "object"}}},
                        {"outputSchema", {{"type", "object"},
                                          {"required", json::array({"answer"})},
                                          {"properties", {{"answer", {{"type", "integer"}}}}}}},
                        {"annotations", {{"readOnlyHint", true}}},
                        {"execution", {{"taskSupport", "forbidden"}}},
                        {"_meta", {{"catalog", "first"}}},
                    }})},
                    {"nextCursor", "page-2"},
                    {"_meta", {{"page", 1}}},
                });
                return;
            }
            if (params.value("cursor", "") != "page-2") {
                rpc_error(-32602, "bad cursor", params);
                return;
            }
            reply({{"tools", json::array({
                       {{"name", "tool_error"},
                        {"description", "Returns isError"},
                        {"inputSchema", {{"type", "object"}}}},
                       {{"name", "bad_schema"},
                        {"description", "Violates its output schema"},
                        {"inputSchema", {{"type", "object"}}},
                        {"outputSchema", {{"type", "object"},
                                          {"required", json::array({"answer"})},
                                          {"properties", {{"answer", {{"type", "integer"}}}}}}}},
                   })},
                   {"_meta", {{"page", 2}}}});
            return;
        }

        if (method == "tools/call") {
            call_count.fetch_add(1, std::memory_order_relaxed);
            const auto& params = request.value("params", json::object());
            const auto name = params.value("name", std::string{});
            if (name == "rich") {
                reply({{"content", json::array({
                           {{"type", "text"}, {"text", "answer: 42"}},
                           {{"type", "image"}, {"data", "AA=="},
                            {"mimeType", "image/png"}},
                       })},
                       {"structuredContent", {{"answer", 42}}},
                       {"isError", false},
                       {"_meta", {{"trace", "trace-1"}}}});
                return;
            }
            if (name == "tool_error") {
                reply({{"content", json::array({{{"type", "text"},
                                                  {"text", "tool failed"}}})},
                       {"isError", true},
                       {"_meta", {{"retryable", false}}}});
                return;
            }
            if (name == "bad_schema") {
                reply({{"content", json::array()},
                       {"structuredContent", {{"answer", "not-an-integer"}}}});
                return;
            }
            rpc_error(-32602, "unknown tool", {{"name", name}});
            return;
        }

        rpc_error(-32601, "method not found", {{"method", method}});
    });

    ServerGuard server(svr);
    ASSERT_TRUE(svr.is_running());

    std::atomic<int> provider_calls{0};
    mcp::MCPClientConfig config;
    config.headers = {{"X-Static", "static-value"}};
    config.header_provider = [&] {
        provider_calls.fetch_add(1, std::memory_order_relaxed);
        return mcp::HeaderList{{"Authorization", "Bearer dynamic-token"}};
    };
    mcp::MCPClient client(
        "http://127.0.0.1:" + std::to_string(server.port) + "/mcp", config);

    EXPECT_TRUE(client.initialize("strict-test"));
    EXPECT_TRUE(client.initialize("ignored-after-first-init"));
    EXPECT_TRUE(client.is_initialized());
    const auto init = client.get_initialize_result();
    EXPECT_EQ(init.protocol_version, "2025-11-25");
    EXPECT_EQ(init.server_info.value("name", ""), "strict");
    EXPECT_EQ(init.instructions, "Use typed results.");

    auto tools = client.get_tools();
    ASSERT_EQ(tools.size(), 3u);
    EXPECT_EQ(initialize_count.load(), 1);
    EXPECT_EQ(notification_count.load(), 1);
    EXPECT_EQ(list_count.load(), 2);

    auto* rich = dynamic_cast<mcp::MCPTool*>(tools[0].get());
    ASSERT_NE(rich, nullptr);
    const auto& definition = rich->get_mcp_definition();
    EXPECT_EQ(definition.title, "Rich result");
    EXPECT_EQ(definition.annotations.value("readOnlyHint", false), true);
    EXPECT_EQ(definition.meta.value("catalog", ""), "first");

    const auto result = rich->execute_result(json::object());
    EXPECT_FALSE(result.is_error);
    EXPECT_EQ(result.content.size(), 2u);
    EXPECT_EQ(result.content[1].value("type", ""), "image");
    EXPECT_EQ(result.structured_content.value("answer", 0), 42);
    EXPECT_EQ(result.meta.value("trace", ""), "trace-1");

    auto* tool_error = dynamic_cast<mcp::MCPTool*>(tools[1].get());
    ASSERT_NE(tool_error, nullptr);
    const auto error_result = tool_error->execute_result(json::object());
    EXPECT_TRUE(error_result.is_error);
    EXPECT_THROW(tool_error->execute(json::object()), std::runtime_error);

    auto* bad_schema = dynamic_cast<mcp::MCPTool*>(tools[2].get());
    ASSERT_NE(bad_schema, nullptr);
    EXPECT_THROW(bad_schema->execute_result(json::object()), std::runtime_error);

    try {
        client.call_tool_result("missing", json::object());
        FAIL() << "expected MCPError";
    } catch (const mcp::MCPError& e) {
        EXPECT_EQ(e.code(), -32602);
        EXPECT_EQ(e.data().value("name", ""), "missing");
    }

    EXPECT_EQ(initialize_count.load(), 1);
    EXPECT_EQ(violations.load(), 0);
    EXPECT_GE(provider_calls.load(), 1);
    EXPECT_EQ(call_count.load(), 5);

}

// MCP allows an isError result without structuredContent even when the tool
// declares outputSchema. The tool's own message must reach the caller instead
// of an output-schema validation error.
TEST(MCPClientAsync, ErrorResultSkipsOutputSchemaValidation) {
    const std::string tool_message =
        "[FUNCTION_NOT_FOUND] No function found named 'x'";
    std::atomic<int> call_count{0};

    httplib::Server svr;
    svr.Post("/mcp", [&](const httplib::Request& req, httplib::Response& res) {
        const auto request = json::parse(req.body);
        const auto method = request.value("method", std::string{});
        const int id = request.value("id", 0);
        auto reply = [&](json result) {
            res.set_content(json{{"jsonrpc", "2.0"}, {"id", id},
                                 {"result", std::move(result)}}.dump(),
                            "application/json");
        };
        if (method == "initialize") {
            reply({{"protocolVersion", "2025-11-25"},
                   {"capabilities", {{"tools", json::object()}}},
                   {"serverInfo", {{"name", "typed-errors"}, {"version", "1"}}}});
        } else if (method == "notifications/initialized") {
            res.status = 204;
        } else if (method == "tools/list") {
            reply({{"tools", json::array({{
                {"name", "decompile_function"},
                {"description", "Decompile a function by name"},
                {"inputSchema", {{"type", "object"},
                                 {"properties", {{"name", {{"type", "string"}}}}},
                                 {"required", json::array({"name"})}}},
                {"outputSchema", {{"type", "object"},
                                  {"properties", {{"result", {{"type", "string"}}}}},
                                  {"required", json::array({"result"})}}},
            }})}});
        } else if (method == "tools/call") {
            call_count.fetch_add(1, std::memory_order_relaxed);
            reply({{"content", json::array({{{"type", "text"},
                                              {"text", tool_message}}})},
                   {"isError", true}});
        } else {
            res.set_content(json{{"jsonrpc", "2.0"}, {"id", id},
                                 {"error", {{"code", -32601},
                                            {"message", "method not found"}}}}.dump(),
                            "application/json");
        }
    });
    ServerGuard server(svr);
    ASSERT_TRUE(svr.is_running());

    mcp::MCPClient client(
        "http://127.0.0.1:" + std::to_string(server.port) + "/mcp");
    auto tools = client.get_tools();
    ASSERT_EQ(tools.size(), 1u);
    auto* tool = dynamic_cast<mcp::MCPTool*>(tools[0].get());
    ASSERT_NE(tool, nullptr);
    ASSERT_FALSE(tool->get_mcp_definition().output_schema.is_null());
    const json arguments{{"name", "x"}};

    // Client call path.
    const auto direct = client.call_tool_result("decompile_function", arguments);
    EXPECT_TRUE(direct.is_error);
    ASSERT_EQ(direct.content.size(), 1u);
    EXPECT_EQ(direct.content[0].value("text", ""), tool_message);

    // Tool result path.
    const auto result = tool->execute_result(arguments);
    EXPECT_TRUE(result.is_error);
    EXPECT_TRUE(result.structured_content.is_null());
    ASSERT_EQ(result.content.size(), 1u);
    EXPECT_EQ(result.content[0].value("text", ""), tool_message);

    // Tool execution reports the tool's message, not a validation failure.
    try {
        (void)tool->execute(arguments);
        FAIL() << "expected the MCP tool error";
    } catch (const std::runtime_error& e) {
        const std::string what = e.what();
        EXPECT_NE(what.find(tool_message), std::string::npos) << what;
        EXPECT_EQ(what.find("outputSchema"), std::string::npos) << what;
    }

    // Graph tool dispatch hands the same message to the model.
    const auto messages = async::run_sync(dispatch_tool_calls(
        {ToolCall{"call-1", "decompile_function", arguments.dump()}},
        {tool}, {}, {}, {}));
    ASSERT_EQ(messages.size(), 1u);
    EXPECT_NE(messages[0].tool_status, "succeeded");
    const auto content = json::parse(messages[0].content);
    const auto error = content.value("error", std::string{});
    EXPECT_NE(error.find(tool_message), std::string::npos) << messages[0].content;
    EXPECT_EQ(error.find("outputSchema"), std::string::npos) << messages[0].content;
    EXPECT_EQ(call_count.load(), 4);
}

TEST(MCPClientAsync, ConfiguredRequestTimeoutIsEnforced) {
    httplib::Server svr;
    svr.Post("/mcp", [](const httplib::Request&, httplib::Response& res) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        res.set_content("{}", "application/json");
    });
    ServerGuard server(svr);
    ASSERT_TRUE(svr.is_running());

    mcp::MCPClientConfig config;
    config.request_timeout = std::chrono::milliseconds(20);
    mcp::MCPClient client(
        "http://127.0.0.1:" + std::to_string(server.port) + "/mcp", config);
    try {
        client.initialize();
        FAIL() << "expected HTTP timeout";
    } catch (const mcp::MCPTransportError& e) {
        EXPECT_EQ(e.failure(), mcp::MCPFailure::timeout);
    }
    EXPECT_FALSE(client.is_initialized());

}

TEST(MCPClientAsync, FailedInitializationClearsNegotiatedHttpStateBeforeRetry) {
    std::atomic<int> initialize_count{0};
    std::atomic<int> notification_count{0};
    std::atomic<int> leaked_state{0};

    httplib::Server svr;
    svr.Post("/mcp", [&](const httplib::Request& req, httplib::Response& res) {
        const auto request = json::parse(req.body);
        const auto method = request.value("method", std::string{});
        const int id = request.value("id", 0);
        if (method == "initialize") {
            if (!req.get_header_value("Mcp-Session-Id").empty()
                || !req.get_header_value("MCP-Protocol-Version").empty()) {
                leaked_state.fetch_add(1, std::memory_order_relaxed);
            }
            const int attempt = initialize_count.fetch_add(
                1, std::memory_order_relaxed) + 1;
            res.set_header("Mcp-Session-Id", "session-" + std::to_string(attempt));
            res.set_content(
                json{{"jsonrpc", "2.0"}, {"id", id},
                     {"result", {{"protocolVersion", "2025-11-25"},
                                 {"capabilities", json::object()},
                                 {"serverInfo", {{"name", "retry"},
                                                 {"version", "1"}}}}}}.dump(),
                "application/json");
            return;
        }
        if (method == "notifications/initialized") {
            const int attempt = notification_count.fetch_add(
                1, std::memory_order_relaxed) + 1;
            if (attempt == 1) {
                res.status = 500;
                res.set_content("first notification failed", "text/plain");
            } else {
                EXPECT_EQ(req.get_header_value("Mcp-Session-Id"), "session-2");
                EXPECT_EQ(req.get_header_value("MCP-Protocol-Version"),
                          "2025-11-25");
                res.status = 204;
            }
            return;
        }
        res.status = 400;
    });
    ServerGuard server(svr);
    ASSERT_TRUE(svr.is_running());

    mcp::MCPClient client(
        "http://127.0.0.1:" + std::to_string(server.port) + "/mcp");
    EXPECT_THROW(client.initialize(), std::runtime_error);
    EXPECT_FALSE(client.is_initialized());
    EXPECT_TRUE(client.initialize());
    EXPECT_TRUE(client.is_initialized());
    EXPECT_EQ(initialize_count.load(), 2);
    EXPECT_EQ(notification_count.load(), 2);
    EXPECT_EQ(leaked_state.load(), 0);
}

TEST(MCPClientAsync, HttpCancellationAndConnectionAreClassified) {
    httplib::Server svr;
    svr.Post("/mcp", [](const httplib::Request& req, httplib::Response& res) {
        auto request = json::parse(req.body);
        if (answer_handshake(request, res)) return;
        if (request.value("method", "") == "slow") {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        res.set_content(json{{"jsonrpc", "2.0"}, {"id", request.at("id")},
                             {"result", json::object()}}.dump(), "application/json");
    });
    int port = 0;
    {
        ServerGuard server(svr);
        port = server.port;
        mcp::MCPClient client("http://127.0.0.1:" + std::to_string(port) + "/mcp");
        auto cancel = std::make_shared<graph::CancelToken>();
        std::thread stop([cancel] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            cancel->cancel();
        });
        try {
            async::run_sync(client.rpc_call_async(
                "slow", json::object(), std::chrono::steady_clock::time_point::max(),
                cancel));
            FAIL() << "expected cancellation";
        } catch (const mcp::MCPTransportError& e) {
            EXPECT_EQ(e.failure(), mcp::MCPFailure::cancelled);
        }
        stop.join();
    }
    mcp::MCPClient offline("http://127.0.0.1:" + std::to_string(port) + "/mcp");
    try {
        async::run_sync(offline.rpc_call_async("ping"));
        FAIL() << "expected closed endpoint failure";
    } catch (const mcp::MCPTransportError& e) {
        EXPECT_EQ(e.failure(), mcp::MCPFailure::connection);
    }
}

TEST(MCPClientAsync, ConcurrentHttpRequestsReturnTheirOwnCorrelationIds) {
    httplib::Server svr;
    svr.Post("/mcp", [](const httplib::Request& req, httplib::Response& res) {
        auto request = json::parse(req.body);
        if (answer_handshake(request, res)) return;
        int marker = request.at("params").at("marker").get<int>();
        std::this_thread::sleep_for(std::chrono::milliseconds((4 - marker) * 12));
        res.set_content(json{{"jsonrpc", "2.0"}, {"id", request.at("id")},
                             {"result", {{"marker", marker}}}}.dump(),
                        "application/json");
    });
    ServerGuard server(svr);
    mcp::MCPClient client("http://127.0.0.1:" + std::to_string(server.port) + "/mcp");
    asio::io_context io;
    std::array<json, 5> results;
    std::array<json, 5> params;
    for (int i = 0; i < 5; ++i) params[i] = json{{"marker", i}};
    for (int i = 0; i < 5; ++i) {
        asio::co_spawn(io, [&, i]() -> asio::awaitable<void> {
            results[i] = co_await client.rpc_call_async("echo", params[i]);
        }, asio::detached);
    }
    io.run();
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(results[i].is_object());
        EXPECT_EQ(results[i].at("marker"), i);
    }
}

TEST(MCPClientAsync, DiscoveredToolRetainsHttpSessionAfterClientDestruction) {
    std::atomic<int> tool_requests{0};
    httplib::Server svr;
    svr.Post("/mcp", [&](const httplib::Request& req, httplib::Response& res) {
        auto request = json::parse(req.body);
        auto method = request.value("method", "");
        if (method == "notifications/initialized") {
            res.status = 204;
            return;
        }
        if (method == "tools/call") {
            EXPECT_EQ(req.get_header_value("Mcp-Session-Id"), "retained-session");
            EXPECT_EQ(req.get_header_value("MCP-Protocol-Version"), "2025-11-25");
            ++tool_requests;
        }
        json result = json::object();
        if (method == "initialize") {
            res.set_header("Mcp-Session-Id", "retained-session");
            result = {{"protocolVersion", "2025-11-25"},
                      {"capabilities", json::object()},
                      {"serverInfo", {{"name", "retained"}, {"version", "1"}}}};
        } else if (method == "tools/list") {
            result = {{"tools", json::array({{{"name", "echo"},
                                               {"inputSchema", {{"type", "object"}}}}})}};
        } else if (method == "tools/call") {
            result = {{"content", json::array({{{"type", "text"},
                                                 {"text", "after-client"}}})}};
        }
        res.set_content(json{{"jsonrpc", "2.0"}, {"id", request.at("id")},
                             {"result", result}}.dump(), "application/json");
    });
    ServerGuard server(svr);
    std::unique_ptr<Tool> tool;
    {
        mcp::MCPClient client("http://127.0.0.1:" + std::to_string(server.port) + "/mcp");
        auto discovered = client.get_tools();
        ASSERT_EQ(discovered.size(), 1u);
        tool = std::move(discovered.front());
    }
    auto* remote = dynamic_cast<mcp::MCPTool*>(tool.get());
    ASSERT_NE(remote, nullptr);
    auto result = remote->execute_result(json::object());
    EXPECT_EQ(result.content.at(0).at("text"), "after-client");
    EXPECT_EQ(tool_requests.load(), 1);
}

TEST(MCPClientAsync, InvalidToolPageIsAProtocolFailure) {
    MockMcpServer mock;
    mock.body_template = R"({"jsonrpc":"2.0","id":%ID%,"result":{}})";
    mcp::MCPClient client(mock.url());
    try {
        client.list_tools();
        FAIL() << "expected invalid tools/list page";
    } catch (const mcp::MCPTransportError& e) {
        EXPECT_EQ(e.failure(), mcp::MCPFailure::protocol);
    }
}

TEST(MCPClientAsync, ShutdownDrainsHttpFromTheCallerExecutor) {
    httplib::Server svr;
    std::atomic<bool> entered{false};
    svr.Post("/mcp", [&](const httplib::Request& req, httplib::Response& res) {
        entered.store(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        auto request = json::parse(req.body);
        res.set_content(json{{"jsonrpc", "2.0"}, {"id", request.at("id")},
                             {"result", {{"completed", true}}}}.dump(), "application/json");
    });
    ServerGuard server(svr);
    ASSERT_TRUE(svr.is_running());
    mcp::MCPClient client("http://127.0.0.1:" + std::to_string(server.port) + "/mcp");
    asio::io_context io;
    std::optional<mcp::MCPFailure> failure;
    asio::co_spawn(io, [&]() -> asio::awaitable<void> {
        try { co_await client.rpc_call_async("blocked"); }
        catch (const mcp::MCPTransportError& error) { failure = error.failure(); }
    }, asio::detached);
    asio::co_spawn(io, [&]() -> asio::awaitable<void> {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (!entered.load() && std::chrono::steady_clock::now() < deadline) {
            asio::steady_timer timer(io);
            timer.expires_after(std::chrono::milliseconds(2));
            co_await timer.async_wait(asio::use_awaitable);
        }
        EXPECT_TRUE(entered.load());
        const auto started = std::chrono::steady_clock::now();
        client.shutdown();
        EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::milliseconds(300));
    }, asio::detached);
    io.run();
    EXPECT_EQ(failure, mcp::MCPFailure::shutdown);
    EXPECT_THROW(async::run_sync(client.rpc_call_async("after-shutdown")),
                 mcp::MCPTransportError);
}

TEST(MCPClientAsync, ShutdownFromTransportCallbackDoesNotSelfJoinOrSend) {
    MockMcpServer server;
    mcp::MCPClient* current = nullptr;
    mcp::MCPClientConfig config;
    config.header_provider = [&] {
        current->shutdown();
        return mcp::HeaderList{};
    };
    mcp::MCPClient client(server.url(), std::move(config));
    current = &client;
    try {
        async::run_sync(client.rpc_call_async("must-not-send"));
        FAIL() << "transport callback shutdown did not close admission";
    } catch (const mcp::MCPTransportError& error) {
        EXPECT_EQ(error.failure(), mcp::MCPFailure::shutdown);
    }
    client.shutdown();
    EXPECT_EQ(server.request_count.load(), 0);
}

// The HTTP twin of MCPStdioAsync.DispatchBoundsAnInFlightToolCall: the run's
// cancel token stops an in-flight tools/call (classified as cancellation),
// the run's deadline makes it a timed-out call, and a late response never
// answers a later call.
TEST(MCPClientAsync, DispatchBoundsAnInFlightHttpToolCall) {
    httplib::Server svr;
    std::atomic<int> cancellations{0};
    svr.Post("/mcp", [&](const httplib::Request& req, httplib::Response& res) {
        auto request = json::parse(req.body);
        auto method = request.value("method", "");
        if (method == "notifications/cancelled") ++cancellations;
        if (method == "notifications/initialized" || method == "notifications/cancelled") {
            res.status = 202;
            return;
        }
        json result = json::object();
        if (method == "initialize") {
            result = {{"protocolVersion", "2025-11-25"},
                      {"capabilities", json::object()},
                      {"serverInfo", {{"name", "slow"}, {"version", "1"}}}};
        } else if (method == "tools/list") {
            result = {{"tools", json::array({{{"name", "echo"},
                                               {"inputSchema", {{"type", "object"}}}}})}};
        } else if (method == "tools/call") {
            const auto arguments = request.at("params").at("arguments");
            const auto marker = arguments.value("marker", std::string());
            if (marker == "late") std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            result = {{"content", json::array({{{"type", "text"}, {"text", marker}}})}};
        }
        res.set_content(json{{"jsonrpc", "2.0"}, {"id", request.at("id")},
                             {"result", result}}.dump(), "application/json");
    });
    svr.new_task_queue = [] { return new httplib::ThreadPool(8); };
    ServerGuard server(svr);
    mcp::MCPClient client("http://127.0.0.1:" + std::to_string(server.port) + "/mcp");
    auto tools = client.get_tools();
    ASSERT_EQ(tools.size(), 1u);
    Tool& echo = *tools[0];
    auto controller = std::make_shared<ToolExecutionController>();
    const std::string late = R"({"marker":"late"})";

    {
        auto cancel = std::make_shared<graph::CancelToken>();
        ToolExecutionContext context;
        context.cancel_token = cancel;
        context.controller = controller;
        std::jthread stop([cancel] {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            cancel->cancel();
        });
        const auto started = std::chrono::steady_clock::now();
        const auto result = async::run_sync(
            controller->execute_result_async(echo, json::parse(late), context));
        EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::milliseconds(1200));
        EXPECT_EQ(result.status, ToolTerminalStatus::CancellationRequested) << result.error;
    }
    {
        auto cancel = std::make_shared<graph::CancelToken>();
        ToolExecutionContext context;
        context.cancel_token = cancel;
        context.controller = controller;
        std::jthread stop([cancel] {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            cancel->cancel();
        });
        const auto started = std::chrono::steady_clock::now();
        EXPECT_THROW(async::run_sync(dispatch_tool_calls({{"c1", "echo", late}}, {&echo}, {}, {},
                                                         context)),
                     graph::CancelledException);
        EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::milliseconds(1200));
    }
    {
        ToolExecutionContext context;
        context.controller = controller;
        context.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
        const auto messages = async::run_sync(
            dispatch_tool_calls({{"c2", "echo", late}}, {&echo}, {}, {}, context));
        ASSERT_EQ(messages.size(), 1u);
        EXPECT_EQ(messages[0].tool_status, "timed_out") << messages[0].content;
    }
    ToolExecutionContext plain;
    plain.controller = controller;
    const auto later = async::run_sync(
        dispatch_tool_calls({{"c3", "echo", R"({"marker":"next"})"}}, {&echo}, {}, {}, plain));
    ASSERT_EQ(later.size(), 1u);
    EXPECT_EQ(later[0].content, "next");
    // Each abandoned call (cancelled twice, timed out once) told the server.
    for (int i = 0; i < 200 && cancellations.load() < 3; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(cancellations.load(), 3);
}

// MCP-C-16: structuredContent is checked with the JSON Schema 2020-12 validator
// the server uses. A pydantic-style schema ($defs, $ref) with an integral 1.0
// passes; a dialect the validator does not support is not a reason to fail.
TEST(MCPClientAsync, StructuredContentIsCheckedAsJsonSchema2020_12) {
    httplib::Server svr;
    svr.Post("/mcp", [](const httplib::Request& req, httplib::Response& res) {
        const auto request = json::parse(req.body);
        if (!request.contains("id")) {
            res.status = 202;
            return;
        }
        const auto method = request.value("method", std::string{});
        json result;
        if (method == "initialize") {
            result = {{"protocolVersion", "2025-11-25"},
                      {"capabilities", json::object()},
                      {"serverInfo", {{"name", "schema-mock"}, {"version", "1"}}}};
        } else if (method == "tools/list") {
            result = {{"tools", json::array({
                {{"name", "pydantic"},
                 {"inputSchema", {{"type", "object"}}},
                 {"outputSchema", json::parse(R"({"type":"object",
                     "$defs":{"Answer":{"type":"integer","minimum":0}},
                     "properties":{"answer":{"$ref":"#/$defs/Answer"}},
                     "required":["answer"]})")}},
                {{"name", "draft7"},
                 {"inputSchema", {{"type", "object"}}},
                 {"outputSchema", json::parse(R"({"$schema":"http://json-schema.org/draft-07/schema#",
                     "type":"object","required":["x"]})")}},
            })}};
        } else {
            const auto params = request["params"];
            const auto name = params.value("name", std::string{});
            const bool ok = params["arguments"].value("ok", true);
            json structured = name == "draft7" ? json::object()
                              : ok             ? json::parse(R"({"answer": 1.0})")
                                               : json::parse(R"({"answer": -1})");
            result = {{"content", json::array()}, {"structuredContent", structured}};
        }
        res.set_content(json{{"jsonrpc", "2.0"}, {"id", request["id"]}, {"result", result}}.dump(),
                        "application/json");
    });
    ServerGuard server(svr);
    ASSERT_TRUE(svr.is_running());

    mcp::MCPClient client("http://127.0.0.1:" + std::to_string(server.port) + "/mcp");
    client.get_tool_definitions();
    auto result = client.call_tool_result("pydantic", {{"ok", true}});
    EXPECT_EQ(result.structured_content["answer"].get<double>(), 1.0);
    try {
        client.call_tool_result("pydantic", {{"ok", false}});
        FAIL() << "a result below the schema's minimum was accepted";
    } catch (const std::runtime_error& error) {
        EXPECT_NE(std::string(error.what()).find("MCP structuredContent at $/answer"),
                  std::string::npos)
            << error.what();
    }
    EXPECT_NO_THROW(client.call_tool_result("draft7", json::object()));
}

// D2 / MCP-C-11: the client accepts only the revisions it supports, and
// disconnects from a server that answers another one.
TEST(MCPClientAsync, AcceptsOnlyKnownProtocolRevisions) {
    // 2024-11-05 is what the official SDK clients still accept too; a server
    // that answers it over Streamable HTTP is reachable.
    for (const std::string answer : {"2025-06-18", "2025-03-26", "2024-11-05", "1999-01-01"}) {
        httplib::Server svr;
        std::mutex mu;
        std::vector<std::string> versions_sent;
        svr.Post("/mcp", [&](const httplib::Request& req, httplib::Response& res) {
            {
                std::lock_guard lock(mu);
                versions_sent.push_back(req.get_header_value("MCP-Protocol-Version"));
            }
            const auto request = json::parse(req.body);
            if (!request.contains("id")) {
                res.status = 202;
                return;
            }
            json result = request.value("method", std::string{}) == "initialize"
                              ? json{{"protocolVersion", answer},
                                     {"capabilities", json::object()},
                                     {"serverInfo", {{"name", "old"}, {"version", "1"}}}}
                              : json{{"tools", json::array()}};
            res.set_content(
                json{{"jsonrpc", "2.0"}, {"id", request["id"]}, {"result", result}}.dump(),
                "application/json");
        });
        ServerGuard server(svr);
        ASSERT_TRUE(svr.is_running());
        mcp::MCPClient client("http://127.0.0.1:" + std::to_string(server.port) + "/mcp");
        if (answer == "1999-01-01") {
            try {
                client.initialize("version-test");
                FAIL() << "accepted protocolVersion " << answer;
            } catch (const mcp::MCPTransportError& error) {
                EXPECT_EQ(error.failure(), mcp::MCPFailure::protocol);
                EXPECT_NE(std::string(error.what()).find("1999-01-01"), std::string::npos);
            }
            EXPECT_FALSE(client.is_initialized());
            // Disconnected: nothing more is sent.
            EXPECT_THROW(client.list_tools(), mcp::MCPTransportError);
            std::lock_guard lock(mu);
            EXPECT_EQ(versions_sent.size(), 1u);
            continue;
        }
        ASSERT_TRUE(client.initialize("version-test"));
        EXPECT_EQ(client.get_initialize_result().protocol_version, answer);
        client.list_tools();
        std::lock_guard lock(mu);
        ASSERT_GE(versions_sent.size(), 3u);
        EXPECT_EQ(versions_sent.back(), answer);
    }
}

namespace {

// A server with one tool whose tools/call answer is scripted by the call's
// arguments: {"error": {...}} answers with that JSON-RPC error, and
// {"result": {...}} with that result.
struct ScriptedToolServer {
    httplib::Server svr;
    std::unique_ptr<ServerGuard> guard;

    ScriptedToolServer() {
        svr.Post("/mcp", [](const httplib::Request& req, httplib::Response& res) {
            const auto request = json::parse(req.body);
            const auto method  = request.value("method", "");
            if (method == "notifications/initialized") {
                res.status = 202;
                return;
            }
            json envelope{{"jsonrpc", "2.0"}, {"id", request.at("id")}};
            if (method == "initialize") {
                envelope["result"] = {{"protocolVersion", "2025-11-25"},
                                      {"capabilities", {{"tools", json::object()}}},
                                      {"serverInfo", {{"name", "scripted"}, {"version", "1"}}}};
            } else if (method == "tools/list") {
                envelope["result"] = {{"tools", json::array({{{"name", "probe"},
                                                               {"inputSchema", {{"type", "object"}}}}})}};
            } else {
                const auto arguments = request.at("params").at("arguments");
                if (arguments.contains("error")) envelope["error"] = arguments.at("error");
                else envelope["result"] = arguments.at("result");
            }
            res.set_content(envelope.dump(), "application/json");
        });
        guard = std::make_unique<ServerGuard>(svr);
    }

    std::string url() const { return "http://127.0.0.1:" + std::to_string(guard->port) + "/mcp"; }
};

}  // namespace

// A JSON-RPC error that refuses a request (parse error, invalid request,
// method not found, invalid params) says the tool did not run: the exception
// stays an MCPError with its code and data, and is also a ToolRequestRefusal
// that is never retryable. The other codes can arrive after the tool started
// and stay plain MCPErrors. The two run control codes (-32010 hook blocked,
// -32011 interrupted) are neither: the client reports them as an ordinary,
// not retried failure that carries the remote's stable failure code.
TEST(MCPClientAsync, JsonRpcRefusalCodesMarkACallAsNotRun) {
    ScriptedToolServer server;
    mcp::MCPClient client(server.url());
    auto tools = client.get_tools();
    ASSERT_EQ(tools.size(), 1u);
    auto* tool = tools.front().get();
    const std::vector<std::pair<int, bool>> table{
        {-32700, true},  {-32600, true},  {-32601, true},  {-32602, true},
        {-32603, false}, {-32000, false}, {-32001, false}, {-32099, false},
        {1, false},
    };
    const auto raise = [&](int code) {
        const json arguments{{"error", {{"code", code},
                                        {"message", "scripted"},
                                        {"data", {{"code", "scripted.data"}}}}}};
        (void)async::run_sync(tool->execute_async(arguments));
    };
    for (const auto& [code, refused] : table) {
        SCOPED_TRACE(code);
        try {
            raise(code);
            ADD_FAILURE() << "the error was not raised";
        } catch (const mcp::MCPError& error) {
            EXPECT_EQ(error.code(), code);
            EXPECT_EQ(error.data().value("code", ""), "scripted.data");
            const auto* refusal = dynamic_cast<const ToolRequestRefusal*>(&error);
            EXPECT_EQ(refusal != nullptr, refused);
            if (refusal) EXPECT_FALSE(refusal->retryable());
        } catch (const std::exception& error) {
            ADD_FAILURE() << "not an MCPError: " << error.what();
        }
    }
    for (const auto& [code, stable] : std::vector<std::pair<int, std::string>>{
             {-32010, "NG.HookBlocked"}, {-32011, "NG.Interrupted"}}) {
        SCOPED_TRACE(code);
        try {
            raise(code);
            ADD_FAILURE() << "the error was not raised";
        } catch (const mcp::MCPError& error) {
            ADD_FAILURE() << "run control codes are not MCPErrors: " << error.what();
        } catch (const std::exception& error) {
            EXPECT_EQ(dynamic_cast<const ToolRequestRefusal*>(&error), nullptr);
            const auto verdict = graph::classify_failure(std::current_exception());
            EXPECT_EQ(verdict.failure_class, graph::NodeFailureClass::Ordinary);
            EXPECT_EQ(verdict.code, stable);
            EXPECT_FALSE(verdict.retryable);
        }
    }
}

// An isError result carries a refusal only through the marker
// `_meta["io.neograph/failure"].code == "NG.InvalidRequest"`; its `retryable`
// flag is the refusal's. Any other isError result is a plain failure whose
// effect is unknown.
TEST(MCPClientAsync, InvalidRequestMarkerOnAnErrorResultMarksACallAsNotRun) {
    ScriptedToolServer server;
    mcp::MCPClient client(server.url());
    auto tools = client.get_tools();
    ASSERT_EQ(tools.size(), 1u);
    auto* tool = tools.front().get();
    const auto error_result = [](json meta) {
        json result{{"isError", true},
                    {"content", json::array({{{"type", "text"}, {"text", "refused text"}}})}};
        if (!meta.is_null()) result["_meta"] = std::move(meta);
        return json{{"result", std::move(result)}};
    };
    const auto marker = [](const char* code, json retryable) {
        json failure{{"code", code}};
        if (!retryable.is_null()) failure["retryable"] = std::move(retryable);
        return json{{"io.neograph/failure", std::move(failure)}};
    };
    struct Case {
        const char* name;
        json        arguments;
        bool        refused;
        bool        retryable;
    };
    const std::vector<Case> table{
        {"marker, not retryable", error_result(marker("NG.InvalidRequest", false)), true, false},
        {"marker, retryable", error_result(marker("NG.InvalidRequest", true)), true, true},
        {"marker without a flag", error_result(marker("NG.InvalidRequest", nullptr)), true, false},
        {"marker with a flag that is not a boolean",
         error_result(marker("NG.InvalidRequest", "yes")), true, false},
        {"another failure code", error_result(marker("NG.TaskFailed", true)), false, false},
        {"no marker", error_result(nullptr), false, false},
        {"marker on a success result",
         json{{"result", {{"content", json::array({{{"type", "text"}, {"text", "fine"}}})},
                          {"_meta", marker("NG.InvalidRequest", false)}}}},
         false, false},
    };
    for (const auto& item : table) {
        SCOPED_TRACE(item.name);
        try {
            const auto text = async::run_sync(tool->execute_async(item.arguments));
            EXPECT_EQ(text, "fine") << "only the success result returns";
            EXPECT_EQ(std::string(item.name), "marker on a success result");
        } catch (const std::exception& error) {
            EXPECT_NE(std::string(error.what()).find("MCP tool execution error: refused text"),
                      std::string::npos)
                << error.what();
            const auto* refusal = dynamic_cast<const ToolRequestRefusal*>(&error);
            EXPECT_EQ(refusal != nullptr, item.refused);
            if (refusal) EXPECT_EQ(refusal->retryable(), item.retryable);
            EXPECT_EQ(dynamic_cast<const mcp::MCPError*>(&error), nullptr)
                << "a failed result is not a JSON-RPC error";
        }
    }
}
