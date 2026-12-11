#include <neograph/grpc/client_options.h>
#include <neograph/grpc/graph_client.h>
#include <neograph/grpc/grpc_checkpoint.h>
#include <neograph/grpc/grpc_tool.h>
#include <neograph/grpc/tool_service.h>

#include <neograph/async/run_sync.h>
#include <neograph/graph/cancel.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/graph/registry.h>
#include <neograph/hook_outbox.h>
#include <neograph/json.h>
#include <neograph/tool_dispatch.h>

#ifdef NEOGRAPH_TEST_HAS_GRPC_SERVER
#include <neograph/grpc/graph_service.h>
#include <grpcpp/grpcpp.h>
#endif

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace std::chrono_literals;

namespace {

constexpr const char* kExpectedBundleSha256 =
    "e01abc6d7a9547722ebdc01f4c42f5f68c7168d21c532f988fb20b40acfef39b";

std::string bundle_path() {
    return (std::filesystem::path(NEOGRAPH_SOURCE_DIR) / "proto" / "neograph.grpc-bundle.json")
        .string();
}

std::string read_bundle_json() {
    std::ifstream in(bundle_path(), std::ios::binary);
    EXPECT_TRUE(in.is_open()) << "missing " << bundle_path();
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

TEST(GrpcClientUnit, TargetNormalizationEnforcesSecurityAndOriginRules) {
    using neograph::grpc::normalize_grpc_target;

    EXPECT_EQ(normalize_grpc_target("127.0.0.1:50051"), "http://127.0.0.1:50051");
    EXPECT_EQ(normalize_grpc_target("127.0.1.5:8080"), "http://127.0.1.5:8080");
    EXPECT_EQ(normalize_grpc_target("localhost:50051"), "http://localhost:50051");
    EXPECT_EQ(normalize_grpc_target("LOCALHOST:50051"), "http://LOCALHOST:50051");
    EXPECT_EQ(normalize_grpc_target("[::1]:50051"), "http://[::1]:50051");
    EXPECT_EQ(normalize_grpc_target("::1"), "http://[::1]");
    EXPECT_EQ(normalize_grpc_target("[0::1]:50051"), "http://[0::1]:50051");
    EXPECT_EQ(normalize_grpc_target("[::0001]:50051"), "http://[::0001]:50051");
    EXPECT_EQ(normalize_grpc_target("0:0:0:0:0:0:0:1"), "http://[0:0:0:0:0:0:0:1]");
    EXPECT_EQ(normalize_grpc_target("[0000:0000:0000:0000:0000:0000:0000:0001]:50051"),
              "http://[0000:0000:0000:0000:0000:0000:0000:0001]:50051");
    EXPECT_EQ(normalize_grpc_target("dns:///127.0.0.1:50051"), "http://127.0.0.1:50051");
    EXPECT_EQ(normalize_grpc_target("http://127.0.0.1:50051/"), "http://127.0.0.1:50051");
    EXPECT_EQ(normalize_grpc_target("api.example.com:443"), "https://api.example.com:443");
    EXPECT_EQ(normalize_grpc_target("https://api.example.com:8443/"),
              "https://api.example.com:8443");

    EXPECT_THROW(normalize_grpc_target(""), std::invalid_argument);
    EXPECT_THROW(normalize_grpc_target("127.0.0.1:50051 "), std::invalid_argument);
    EXPECT_THROW(normalize_grpc_target("127.0.0.1:50051\n"), std::invalid_argument);
    EXPECT_THROW(normalize_grpc_target("http://api.example.com:50051"), std::invalid_argument);
    EXPECT_THROW(normalize_grpc_target("unix:///tmp/grpc.sock"), std::invalid_argument);
}

TEST(GrpcClientUnit, ClientOptionsFailClosedOnCleartextStallTimeoutsAndBadMetadata) {
    // allow_cleartext_h2_loopback=false must fail closed for both NativeGrpc and GrpcWeb.
    for (const auto mode :
         {neograph::grpc::GrpcWireMode::NativeGrpc, neograph::grpc::GrpcWireMode::GrpcWeb}) {
        neograph::grpc::GrpcClientOptions cleartext;
        cleartext.target = "127.0.0.1:50051";
        cleartext.wire_mode = mode;
        cleartext.allow_cleartext_h2_loopback = false;
        EXPECT_THROW((void)neograph::grpc::GrpcGraphClient(cleartext), std::invalid_argument);
        EXPECT_THROW((void)neograph::grpc::GrpcCheckpointStore(cleartext), std::invalid_argument);
        EXPECT_THROW((void)neograph::grpc::GrpcRemoteTool(cleartext, "t", "d", neograph::json::object()),
                     std::invalid_argument);

        neograph::grpc::GrpcClientOptions explicit_http = cleartext;
        explicit_http.target = "http://localhost:50051";
        EXPECT_THROW((void)neograph::grpc::GrpcGraphClient(explicit_http), std::invalid_argument);
    }

    // TLS origin still permitted with allow_cleartext_h2_loopback=false.
    neograph::grpc::GrpcClientOptions tls_opts;
    tls_opts.target = "https://api.example.com:443";
    tls_opts.allow_cleartext_h2_loopback = false;
    EXPECT_NO_THROW((void)neograph::grpc::GrpcGraphClient(tls_opts));

    // Negative optional stall timeouts fail closed eagerly.
    neograph::grpc::GrpcClientOptions bad_timeout;
    bad_timeout.target = "127.0.0.1:50051";
    bad_timeout.connect_timeout = -1ms;
    EXPECT_THROW((void)neograph::grpc::GrpcGraphClient(bad_timeout), std::invalid_argument);

    // Invalid metadata header names / values fail closed at construction time.
    for (const auto& header : std::vector<neograph::grpc::GrpcHeader>{
             {"", "v"},
             {":authority", "evil"},
             {"X-Upper", "v"},
             {"bad\r\nheader", "v"},
             {"x-ok", "line1\nline2"},
         }) {
        neograph::grpc::GrpcClientOptions bad_meta;
        bad_meta.target = "127.0.0.1:50051";
        bad_meta.default_metadata = {header};
        EXPECT_THROW((void)neograph::grpc::GrpcGraphClient(bad_meta), std::invalid_argument);
    }
}

TEST(GrpcClientUnit, TimeoutValidationRejectsNonPositiveValues) {
    neograph::grpc::GrpcCheckpointStore store("127.0.0.1:50071");
    EXPECT_THROW(store.set_rpc_timeout(0ms), std::invalid_argument);
    EXPECT_THROW(store.set_rpc_timeout(-1s), std::invalid_argument);

    neograph::grpc::GrpcGraphClient client("127.0.0.1:50051");
    EXPECT_THROW(client.set_rpc_timeout(0ms), std::invalid_argument);

    neograph::grpc::GrpcRemoteTool remote("127.0.0.1:50091", "echo", "echo",
                                          neograph::json::object());
    EXPECT_THROW(remote.set_call_timeout(0ms), std::invalid_argument);
}

TEST(GrpcClientUnit, CheckpointJsonRoundTripWithoutLibGrpcxx) {
    neograph::graph::Checkpoint cp;
    cp.id = "cp-client-unit";
    cp.thread_id = "thread-unit";
    cp.channel_values = neograph::json{{"count", 7}, {"tags", {"a", "b"}}};
    cp.channel_versions = neograph::json{{"count", 2}};
    cp.parent_id = "cp-prev";
    cp.current_node = "worker";
    cp.next_nodes = {"join", "tail"};
    cp.interrupt_phase = neograph::graph::CheckpointPhase::Before;
    cp.barrier_state["join"] = {"worker"};
    cp.metadata = neograph::json{{"step_kind", "unit"}};
    cp.step = 3;
    cp.timestamp = 123456;

    const auto dumped = neograph::grpc::checkpoint_to_json(cp);
    const auto restored = neograph::grpc::checkpoint_from_json(dumped);
    EXPECT_EQ(restored.id, cp.id);
    EXPECT_EQ(restored.thread_id, cp.thread_id);
    EXPECT_EQ(restored.channel_values, cp.channel_values);
    EXPECT_EQ(restored.next_nodes, cp.next_nodes);
    EXPECT_EQ(restored.interrupt_phase, cp.interrupt_phase);
    EXPECT_EQ(restored.barrier_state, cp.barrier_state);
    EXPECT_EQ(restored.step, cp.step);
    EXPECT_EQ(restored.timestamp, cp.timestamp);
}

TEST(GrpcClientUnit, GrpcToolEnforcesBundlePinUnaryOnlyAndSynthesizesSchema) {
    using neograph::grpc::GrpcTool;
    using neograph::grpc::GrpcToolConfig;

    GrpcToolConfig ok_cfg;
    ok_cfg.client.target = "127.0.0.1:50091";
    ok_cfg.schema_bundle_path = bundle_path();
    ok_cfg.expected_sha256_hex = kExpectedBundleSha256;
    ok_cfg.method_path = "/neograph.v1.ToolService/CallTool";
    ok_cfg.name = "remote_call_tool";
    ok_cfg.description = "Invoke ToolService.CallTool via external bundle";

    GrpcTool tool(ok_cfg);
    EXPECT_EQ(tool.get_name(), "remote_call_tool");
    EXPECT_EQ(tool.bundle_sha256(), kExpectedBundleSha256);
    EXPECT_EQ(tool.method_path(), "/neograph.v1.ToolService/CallTool");
    EXPECT_THROW(tool.set_call_timeout(0ms), std::invalid_argument);

    const auto def = tool.get_definition();
    EXPECT_EQ(def.name, "remote_call_tool");
    EXPECT_TRUE(def.parameters.is_object());
    EXPECT_EQ(def.parameters["type"], "object");
    EXPECT_TRUE(def.parameters["properties"].contains("name"));
    EXPECT_TRUE(def.parameters["properties"].contains("argumentsJson"));

    // Invalid local arguments fail closed before transport as ToolRequestRejected.
    EXPECT_THROW(tool.execute(neograph::json::array({1, 2})), neograph::ToolRequestRejected);
    EXPECT_THROW(tool.execute(neograph::json{{"name", 123}}), neograph::ToolRequestRejected);

    // Inline JSON source also works.
    GrpcToolConfig inline_cfg = ok_cfg;
    inline_cfg.schema_bundle_path.clear();
    inline_cfg.schema_bundle_json = read_bundle_json();
    GrpcTool inline_tool(inline_cfg);
    EXPECT_EQ(inline_tool.bundle_sha256(), kExpectedBundleSha256);

    // Wrong SHA-256 fails closed.
    GrpcToolConfig bad_sha = ok_cfg;
    bad_sha.expected_sha256_hex = std::string(64, '0');
    EXPECT_THROW((void)GrpcTool(bad_sha), std::invalid_argument);

    // Streaming RPC refused by Unary-only GrpcTool.
    GrpcToolConfig stream_cfg = ok_cfg;
    stream_cfg.method_path = "/neograph.v1.GraphService/RunGraphStream";
    EXPECT_THROW((void)GrpcTool(stream_cfg), std::invalid_argument);

    // Unknown method refused.
    GrpcToolConfig missing_cfg = ok_cfg;
    missing_cfg.method_path = "/neograph.v1.GraphService/DoesNotExist";
    EXPECT_THROW((void)GrpcTool(missing_cfg), std::invalid_argument);

    // Both or neither bundle source refused.
    GrpcToolConfig both_cfg = ok_cfg;
    both_cfg.schema_bundle_json = "{}";
    EXPECT_THROW((void)GrpcTool(both_cfg), std::invalid_argument);
}

#ifdef NEOGRAPH_TEST_HAS_GRPC_SERVER

namespace {

class EchoStepNode : public neograph::graph::GraphNode {
public:
    EchoStepNode(std::string name, neograph::json) : name_(std::move(name)) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<neograph::graph::NodeOutput> run(neograph::graph::NodeInput input) override {
        const auto raw = input.state.get("msg");
        const auto text = raw.is_string() ? raw.get<std::string>() : std::string{};
        neograph::graph::NodeOutput res;
        res.writes.push_back(
            neograph::graph::ChannelWrite{"msg", neograph::json(text + "+grpc")});
        co_return res;
    }

private:
    std::string name_;
};

neograph::json simple_echo_graph() {
    return neograph::json{
        {"name", "grpc_client_test_echo"},
        {"channels", {{"msg", {{"reducer", "overwrite"}}}}},
        {"nodes", {{"echo", {{"type", "grpc_client_test_echo"}}}}},
        {"edges", neograph::json::array({
            {{"from", "__start__"}, {"to", "echo"}},
            {{"from", "echo"}, {"to", "__end__"}},
        })},
    };
}

}  // namespace

TEST(GrpcClientInterop, GraphServiceHealthRunAndStreamPlusEarlyStop) {
    neograph::graph::NodeFactory::instance().register_type(
        "grpc_client_test_echo",
        [](const std::string& name, const neograph::json& cfg, const neograph::graph::NodeContext&) {
            return std::make_unique<EchoStepNode>(name, cfg);
        });

    auto service = neograph::grpc::make_graph_service(
        neograph::graph::NodeContext{}, simple_echo_graph().dump());
    ::grpc::ServerBuilder builder;
    int port = 0;
    builder.AddListeningPort("127.0.0.1:0", ::grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(service.get());
    auto server = builder.BuildAndStart();
    ASSERT_NE(server, nullptr);

    neograph::grpc::GrpcGraphClient client("127.0.0.1:" + std::to_string(port));
    const auto h = client.health();
    EXPECT_TRUE(h.ok);
    EXPECT_EQ(h.version, NEOGRAPH_EXPECTED_VERSION);
    EXPECT_TRUE(h.has_default_graph);

    neograph::grpc::GrpcRunGraphRequest req;
    req.thread_id = "grpc-client-run-1";
    req.input_json = R"({"msg":"hi"})";
    const auto resp = client.run_graph(req);
    EXPECT_FALSE(resp.interrupted);
    const auto parsed_out = neograph::json::parse(resp.output_json);
    EXPECT_EQ(parsed_out["channels"]["msg"]["value"], "hi+grpc");
    ASSERT_EQ(resp.execution_trace.size(), 1u);
    EXPECT_EQ(resp.execution_trace[0], "echo");

    const auto all_events = client.run_graph_stream_collect(req);
    ASSERT_GE(all_events.size(), 3u);
    EXPECT_EQ(all_events.back().kind, "FINAL");

    // Returning false cleanly cancels stream without raising an error, and the
    // caller's callback object has zero live copies left when run_graph_stream returns.
    struct LiveTracker {
        std::atomic<int>* count = nullptr;
        explicit LiveTracker(std::atomic<int>* c) : count(c) {
            if (count) count->fetch_add(1, std::memory_order_relaxed);
        }
        LiveTracker(const LiveTracker& o) : count(o.count) {
            if (count) count->fetch_add(1, std::memory_order_relaxed);
        }
        LiveTracker(LiveTracker&& o) noexcept : count(o.count) {
            if (count) count->fetch_add(1, std::memory_order_relaxed);
        }
        LiveTracker& operator=(const LiveTracker&) = default;
        LiveTracker& operator=(LiveTracker&&) noexcept = default;
        ~LiveTracker() {
            if (count) count->fetch_sub(1, std::memory_order_relaxed);
        }
    };

    std::atomic<int> live_callbacks{0};
    std::vector<neograph::grpc::GrpcGraphEvent> early;
    EXPECT_NO_THROW(client.run_graph_stream(
        req,
        [&early, tracker = LiveTracker(&live_callbacks)](
            const neograph::grpc::GrpcGraphEvent& ev) {
            (void)tracker;
            early.push_back(ev);
            return false;
        }));
    EXPECT_EQ(early.size(), 1u);
    EXPECT_EQ(live_callbacks.load(std::memory_order_relaxed), 0);

    // Invalid request (empty thread_id) surfaces server failure message.
    neograph::grpc::GrpcRunGraphRequest bad_req;
    bad_req.thread_id = "";
    EXPECT_THROW((void)client.run_graph(bad_req), std::runtime_error);

    server->Shutdown(std::chrono::system_clock::now() + 2s);
    server->Wait();
}

TEST(GrpcClientInterop, GenericGrpcToolInvokesRealGraphAndToolServices) {
    std::unordered_map<std::string, neograph::grpc::ToolFn> tools;
    tools["echo"] = [](const std::string& args) {
        auto parsed = neograph::json::parse(args.empty() ? "{}" : args);
        return neograph::json{{"echoed", parsed.value("x", 0)}}.dump();
    };
    tools["block"] = [](const std::string&) -> std::string {
        throw neograph::HookBoundaryBlocked("inv-1", neograph::HookExecutionState::Failed, "blocked");
    };

    auto tool_service = neograph::grpc::make_tool_service(std::move(tools));
    auto graph_service = neograph::grpc::make_graph_service(neograph::graph::NodeContext{}, "");
    ::grpc::ServerBuilder builder;
    int port = 0;
    builder.AddListeningPort("127.0.0.1:0", ::grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(tool_service.get());
    builder.RegisterService(graph_service.get());
    auto server = builder.BuildAndStart();
    ASSERT_NE(server, nullptr);

    const std::string target = "127.0.0.1:" + std::to_string(port);

    // 1. Call GraphService.Health via generic GrpcTool + proto/neograph.grpc-bundle.json.
    neograph::grpc::GrpcToolConfig health_cfg;
    health_cfg.client.target = target;
    health_cfg.schema_bundle_path = bundle_path();
    health_cfg.expected_sha256_hex = kExpectedBundleSha256;
    health_cfg.method_path = "/neograph.v1.GraphService/Health";
    health_cfg.name = "graph_health";
    health_cfg.description = "Probe GraphService health";

    neograph::grpc::GrpcTool health_tool(health_cfg);
    const auto health_reply = neograph::json::parse(health_tool.execute(neograph::json::object()));
    EXPECT_TRUE(health_reply.value("ok", false));
    EXPECT_EQ(health_reply.value("version", std::string{}), NEOGRAPH_EXPECTED_VERSION);

    // 2. Call ToolService.CallTool synchronously and asynchronously via generic GrpcTool.
    neograph::grpc::GrpcToolConfig call_cfg = health_cfg;
    call_cfg.method_path = "/neograph.v1.ToolService/CallTool";
    call_cfg.name = "call_tool_raw";
    call_cfg.json_options.use_proto_names = true;

    neograph::grpc::GrpcTool call_tool(call_cfg);
    const auto sync_reply = neograph::json::parse(call_tool.execute(neograph::json{
        {"name", "echo"},
        {"arguments_json", R"({"x":42})"},
    }));
    const auto inner_sync = neograph::json::parse(sync_reply.at("result_json").get<std::string>());
    EXPECT_EQ(inner_sync["echoed"], 42);

    neograph::ToolExecutionContext ctx;
    ctx.controller = std::make_shared<neograph::ToolExecutionController>();
    const auto async_str = neograph::async::run_sync(call_tool.execute_async(
        neograph::json{{"name", "echo"}, {"arguments_json", R"({"x":99})"}}, ctx));
    const auto async_reply = neograph::json::parse(async_str);
    const auto inner_async = neograph::json::parse(async_reply.at("result_json").get<std::string>());
    EXPECT_EQ(inner_async["echoed"], 99);

    // 3. Control-signal translation on GrpcTool.
    EXPECT_THROW(
        call_tool.execute(neograph::json{{"name", "block"}, {"arguments_json", "{}"}}),
        neograph::graph::RemoteControlFailure);

    // 4. Unknown tool -> ToolRequestRejected.
    EXPECT_THROW(
        call_tool.execute(neograph::json{{"name", "missing"}, {"arguments_json", "{}"}}),
        neograph::ToolRequestRejected);

    server->Shutdown(std::chrono::system_clock::now() + 2s);
    server->Wait();
}

#endif  // NEOGRAPH_TEST_HAS_GRPC_SERVER
