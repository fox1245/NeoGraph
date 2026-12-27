#include <neograph/async/run_sync.h>
#include <neograph/neograph.h>
#include <neograph/plugin.h>
#include <neograph/plugin_abi.h>
#include <neograph/tool_execution.h>

#ifdef NEOGRAPH_TEST_HAS_PROGRAM
#include <neograph/program/native_plugin.h>
#include <neograph/program/program.h>
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

extern "C" int neograph_plugin_abi_c_smoke(void);

namespace {

using namespace neograph;
using namespace neograph::graph;
using namespace std::chrono_literals;

std::filesystem::path good_plugin_path() {
    return std::filesystem::path(NEOGRAPH_TEST_NATIVE_PLUGIN_PATH);
}

std::filesystem::path bad_plugin_path() {
    return std::filesystem::path(NEOGRAPH_TEST_BAD_NATIVE_PLUGIN_PATH);
}

std::string upper_copy(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    return s;
}

std::filesystem::path unique_marker_path(const std::string& prefix) {
    static std::atomic<std::uint64_t> seq{0};
    const auto                        stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::filesystem::temp_directory_path() /
           (prefix + "-" + std::to_string(stamp) + "-" +
            std::to_string(seq.fetch_add(1, std::memory_order_relaxed)) + ".marker");
}

struct TempFileCleanup {
    std::filesystem::path path;
    ~TempFileCleanup() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

std::string read_file_text(const std::filesystem::path& path) {
    std::ifstream in(path);
    if (!in) return {};
    std::ostringstream oss;
    oss << in.rdbuf();
    return oss.str();
}

TEST(NativePluginTest, C11LayoutSmokeAndLoadMetadata) {
    EXPECT_EQ(neograph_plugin_abi_c_smoke(), 0);
    EXPECT_TRUE(NATIVE_PLUGINS_AVAILABLE);

    auto plugin = NativePlugin::load(good_plugin_path());
    ASSERT_TRUE(plugin.valid());
    EXPECT_EQ(plugin.info().name, "neograph.test.native_plugin");
    EXPECT_EQ(plugin.info().version, "1.0.0");
    EXPECT_EQ(plugin.info().abi_version, NEOGRAPH_PLUGIN_ABI_V1);
    EXPECT_EQ(plugin.sha256_hex().size(), 64u);
    EXPECT_EQ(plugin.sha256_digest(), "sha256:" + plugin.sha256_hex());
    EXPECT_GE(plugin.info().nodes.size(), 6u);
    EXPECT_GE(plugin.info().tools.size(), 2u);
    ASSERT_EQ(plugin.info().program_controls.size(), 2u);
    EXPECT_EQ(plugin.info().program_controls[0], "c_program_double");
    EXPECT_EQ(plugin.info().program_controls[1], "c_program_double_async");
}

TEST(NativePluginTest, FailClosedValidationAndSha256PinBeforeLoad) {
    auto unpinned = NativePlugin::load(good_plugin_path());
    const std::string hex = unpinned.sha256_hex();

    // Exact lowercase hex and prefixed uppercase digest both succeed.
    NativePluginOptions ok_hex;
    ok_hex.expected_sha256 = hex;
    ok_hex.require_sha256  = true;
    EXPECT_EQ(NativePlugin::load(good_plugin_path(), ok_hex).sha256_hex(), hex);

    NativePluginOptions ok_prefixed;
    ok_prefixed.expected_sha256 = "SHA256:" + upper_copy(hex);
    ok_prefixed.require_sha256  = true;
    EXPECT_EQ(NativePlugin::load(good_plugin_path(), ok_prefixed).sha256_hex(), hex);

    // Mismatched digest on bad plugin must reject BEFORE invoking neograph_plugin_entry_v1.
    NativePluginOptions bad_sha;
    bad_sha.expected_sha256 = std::string(64, 'f');
    bad_sha.require_sha256  = true;
    try {
        static_cast<void>(NativePlugin::load(bad_plugin_path(), bad_sha));
        FAIL() << "Expected SHA-256 verification failure";
    } catch (const std::runtime_error& err) {
        const std::string msg = err.what();
        EXPECT_NE(msg.find("SHA-256 verification failed"), std::string::npos) << msg;
        EXPECT_EQ(msg.find("intentional bad plugin failure"), std::string::npos) << msg;
    }

    // Without SHA-256 mismatch, bad plugin entry fails cleanly with error release.
    try {
        static_cast<void>(NativePlugin::load(bad_plugin_path()));
        FAIL() << "Expected bad plugin entry failure";
    } catch (const std::runtime_error& err) {
        EXPECT_NE(std::string(err.what()).find("intentional bad plugin failure"), std::string::npos)
            << err.what();
    }

    NativePluginOptions missing_required;
    missing_required.require_sha256 = true;
    EXPECT_THROW(static_cast<void>(NativePlugin::load(good_plugin_path(), missing_required)),
                 std::invalid_argument);

    NativePluginOptions bad_hex;
    bad_hex.expected_sha256 = "not-hex";
    EXPECT_THROW(static_cast<void>(NativePlugin::load(good_plugin_path(), bad_hex)),
                 std::invalid_argument);

    EXPECT_THROW(
        static_cast<void>(NativePlugin::load(good_plugin_path().parent_path())),
        std::runtime_error);
    EXPECT_THROW(
        static_cast<void>(NativePlugin::load(std::filesystem::path(std::string("bad\0path", 8)))),
        std::invalid_argument);
}

TEST(NativePluginTest, ScopedRegistryNodesInlineCommandSendInterruptAndAuthorFailure) {
    auto plugin   = NativePlugin::load(good_plugin_path());
    auto registry = std::make_shared<GraphRegistry>(GraphRegistry::Fallback::BuiltinsOnly);
    plugin.register_nodes(*registry);
    registry->register_reducer("sum", [](const json& cur, const json& inc) {
        return (cur.is_number_integer() ? cur.get<int>() : 0) + inc.get<int>();
    });

    // Global NodeFactory must stay untouched when registered only into scoped GraphRegistry.
    const auto global_schema = NodeFactory::instance().export_schema();
    EXPECT_FALSE(global_schema.at("node_types").contains("c_counter"));

    const auto scoped_schema = registry->export_effective_schema();
    EXPECT_TRUE(scoped_schema.at("node_types").contains("c_counter"));
    EXPECT_TRUE(scoped_schema.at("node_effects").contains("c_counter"));
    EXPECT_TRUE(scoped_schema.at("node_effects").contains("c_router"));
    const auto& router_effects = scoped_schema.at("node_effects").at("c_router");
    ASSERT_TRUE(router_effects.contains("control"));
    EXPECT_EQ(router_effects.at("control"), json::array({"goto", "send"}));

    // 1. Command routing + inline execution check.
    const json cmd_graph = {
        {"schema_version", 1},
        {"name", "plugin_cmd_inline"},
        {"channels",
         {
             {"fanout", {{"reducer", "overwrite"}}},
             {"routed", {{"reducer", "overwrite"}}},
             {"msg", {{"reducer", "overwrite"}}},
             {"out", {{"reducer", "overwrite"}}},
         }},
        {"nodes",
         {
             {"router", {{"type", "c_router"}}},
             {"branch_b", {{"type", "c_inline_echo"}}},
         }},
        {"edges", json::array({
                      {{"from", "__start__"}, {"to", "router"}},
                      {{"from", "branch_b"}, {"to", "__end__"}},
                  })},
    };
    EngineConfig cmd_cfg;
    cmd_cfg.stderr_notices = false;
    EngineResources cmd_res;
    cmd_res.registry = registry;
    auto cmd_engine  = GraphEngine::build(cmd_graph, std::move(cmd_cfg), std::move(cmd_res));

    RunConfig cmd_run;
    cmd_run.thread_id = "tid-inline";
    cmd_run.input     = {{"fanout", false}, {"msg", "hello"}};
    const auto cmd_out = cmd_engine->run(cmd_run);
    EXPECT_TRUE(cmd_out.channel<bool>("routed"));
    EXPECT_EQ(cmd_out.channel<std::string>("out"), "inline:hello:tid-inline");

    RunConfig esc_run;
    esc_run.thread_id = "tid-\"q\"\\1";
    esc_run.input     = {{"fanout", false}, {"msg", "hi \"world\"\\x"}};
    const auto esc_out = cmd_engine->run(esc_run);
    EXPECT_EQ(esc_out.channel<std::string>("out"), "inline:hi \"world\"\\x:tid-\"q\"\\1");

    // 2. Dynamic Send fan-out across concurrent workers + scoped "sum" reducer + custom delta config.
    const json send_graph = {
        {"schema_version", 1},
        {"name", "plugin_send_fanout"},
        {"channels",
         {
             {"fanout", {{"reducer", "overwrite"}}},
             {"routed", {{"reducer", "overwrite"}}},
             {"item", {{"reducer", "overwrite"}}},
             {"count", {{"reducer", "sum"}}},
         }},
        {"nodes",
         {
             {"router", {{"type", "c_router"}}},
             {"c_worker", {{"type", "c_counter"}, {"delta", 2}}},
         }},
        {"edges", json::array({
                      {{"from", "__start__"}, {"to", "router"}},
                      {{"from", "c_worker"}, {"to", "__end__"}},
                  })},
    };
    EngineConfig send_cfg;
    send_cfg.worker_count   = 2;
    send_cfg.stderr_notices = false;
    EngineResources send_res;
    send_res.registry = registry;
    auto send_engine  = GraphEngine::build(send_graph, std::move(send_cfg), std::move(send_res));

    RunConfig send_run;
    send_run.thread_id = "tid-send";
    send_run.input     = {{"fanout", true}, {"count", 0}};
    const auto send_out = send_engine->run(send_run);
    EXPECT_EQ(send_out.channel<int>("count"), 34);  // (10+2) + (20+2)

    // 3. Interrupt and checkpoint resume (small ASCII + large UTF-8 payload > 4 KiB).
    const json hitl_graph = {
        {"schema_version", 1},
        {"name", "plugin_hitl"},
        {"channels",
         {
             {"approved", {{"reducer", "overwrite"}}},
             {"large_utf8", {{"reducer", "overwrite"}}},
         }},
        {"nodes", {{"gate", {{"type", "c_interrupt"}}}}},
        {"edges", json::array({
                      {{"from", "__start__"}, {"to", "gate"}},
                      {{"from", "gate"}, {"to", "__end__"}},
                  })},
    };
    EngineConfig hitl_cfg;
    hitl_cfg.checkpoint_store = std::make_shared<InMemoryCheckpointStore>();
    EngineResources hitl_res;
    hitl_res.registry = registry;
    auto hitl_engine  = GraphEngine::build(hitl_graph, std::move(hitl_cfg), std::move(hitl_res));

    RunConfig hitl_run;
    hitl_run.thread_id = "tid-hitl";
    const auto paused  = hitl_engine->run(hitl_run);
    ASSERT_TRUE(paused.interrupted);
    EXPECT_EQ(paused.interrupt_node, "gate");
    EXPECT_EQ(paused.interrupt_value.at("reason"), "need_approval");
    EXPECT_EQ(paused.interrupt_value.at("value").at("step"), 1);

    const auto resumed = hitl_engine->resume("tid-hitl", json{{"approved", true}});
    EXPECT_FALSE(resumed.interrupted);
    EXPECT_TRUE(resumed.channel<bool>("approved"));

    RunConfig utf8_hitl_run;
    utf8_hitl_run.thread_id = "tid-hitl-utf8";
    utf8_hitl_run.input     = {{"large_utf8", true}};
    const auto paused_utf8  = hitl_engine->run(utf8_hitl_run);
    ASSERT_TRUE(paused_utf8.interrupted);
    EXPECT_EQ(paused_utf8.interrupt_node, "gate");
    EXPECT_EQ(paused_utf8.interrupt_value.at("reason"),
              "\xec\x8a\xb9\xec\x9d\xb8_\xed\x95\x84\xec\x9a\x94_\xe6\x89\xbf\xe8\xaa\x8d");
    EXPECT_EQ(paused_utf8.interrupt_value.at("value").at("note"),
              "\xed\x95\x9c\xea\xb8\x80\xe3\x83\x86\xe3\x82\xb9\xe3\x83\x88");
    const auto blob = paused_utf8.interrupt_value.at("value").at("blob").get<std::string>();
    EXPECT_GT(blob.size(), 5000u);
    EXPECT_EQ(blob, std::string(5500u, 'A'));

    // 4. Structured author failure maps to NodeExecutionError + typed NodeFailure.
    const json fail_graph = {
        {"schema_version", 1},
        {"name", "plugin_author_fail"},
        {"channels", {{"x", {{"reducer", "overwrite"}}}}},
        {"nodes", {{"bad", {{"type", "c_author_fail"}}}}},
        {"edges", json::array({
                      {{"from", "__start__"}, {"to", "bad"}},
                      {{"from", "bad"}, {"to", "__end__"}},
                  })},
    };
    EngineConfig fail_cfg;
    EngineResources fail_res;
    fail_res.registry = registry;
    auto fail_engine  = GraphEngine::build(fail_graph, std::move(fail_cfg), std::move(fail_res));

    RunConfig fail_run;
    fail_run.thread_id = "tid-fail";
    try {
        static_cast<void>(fail_engine->run(fail_run));
        FAIL() << "Expected NodeExecutionError";
    } catch (const NodeExecutionError& err) {
        const NodeFailure* info = node_failure_of(err);
        ASSERT_NE(info, nullptr);
        EXPECT_EQ(info->code, "plugin.validation_error");
        EXPECT_EQ(info->public_message, "invalid field");
        EXPECT_FALSE(info->retryable);
    }

    // 5. Reject duplicate JSON keys and non-object send.input payloads.
    const json malformed_graph = {
        {"schema_version", 1},
        {"name", "plugin_malformed_json"},
        {"channels",
         {
             {"fanout", {{"reducer", "overwrite"}}},
             {"routed", {{"reducer", "overwrite"}}},
             {"malformed_dup_key", {{"reducer", "overwrite"}}},
             {"malformed_send", {{"reducer", "overwrite"}}},
         }},
        {"nodes", {{"router", {{"type", "c_router"}}}}},
        {"edges", json::array({
                      {{"from", "__start__"}, {"to", "router"}},
                      {{"from", "router"}, {"to", "__end__"}},
                  })},
    };
    EngineConfig malformed_cfg;
    malformed_cfg.stderr_notices = false;
    EngineResources malformed_res;
    malformed_res.registry = registry;
    auto malformed_engine  =
        GraphEngine::build(malformed_graph, std::move(malformed_cfg), std::move(malformed_res));

    RunConfig dup_run;
    dup_run.thread_id = "tid-dup-key";
    dup_run.input     = {{"malformed_dup_key", true}};
    EXPECT_THROW(static_cast<void>(malformed_engine->run(dup_run)), std::runtime_error);

    RunConfig bad_send_run;
    bad_send_run.thread_id = "tid-bad-send";
    bad_send_run.input     = {{"malformed_send", true}};
    try {
        static_cast<void>(malformed_engine->run(bad_send_run));
        FAIL() << "Expected non-object send.input rejection";
    } catch (const std::runtime_error& err) {
        EXPECT_NE(std::string(err.what()).find("'input' must be a JSON object"), std::string::npos)
            << err.what();
    }
}

TEST(NativePluginTest, CooperativeCancellationAndTeardownQuiescenceLease) {
    TempFileCleanup marker{unique_marker_path("neograph-plugin-teardown")};
    std::string     marker_escaped = marker.path.string();
    std::replace(marker_escaped.begin(), marker_escaped.end(), '\\', '/');

    auto plugin   = NativePlugin::load(good_plugin_path());
    auto registry = std::make_shared<GraphRegistry>(GraphRegistry::Fallback::BuiltinsOnly);
    plugin.register_nodes(*registry);

    // 1. Cooperative mid-flight node cancellation.
    const json wait_graph = {
        {"schema_version", 1},
        {"name", "plugin_wait"},
        {"channels", {{"waited", {{"reducer", "overwrite"}}}}},
        {"nodes",
         {{"waiter",
           {{"type", "c_cancellable_wait"},
            {"sleep_ms", 80},
            {"destroy_marker", marker_escaped}}}}},
        {"edges", json::array({
                      {{"from", "__start__"}, {"to", "waiter"}},
                      {{"from", "waiter"}, {"to", "__end__"}},
                  })},
    };
    EngineConfig cancel_cfg;
    EngineResources cancel_res;
    cancel_res.registry = registry;
    {
        auto engine = GraphEngine::build(wait_graph, std::move(cancel_cfg), std::move(cancel_res));
        auto token  = std::make_shared<CancelToken>();
        std::thread canceller([token]() {
            std::this_thread::sleep_for(15ms);
            token->cancel();
        });
        RunConfig run;
        run.thread_id    = "tid-cancel";
        run.cancel_token = token;
        EXPECT_THROW(static_cast<void>(engine->run(run)), CancelledException);
        canceller.join();
    }
    // Clear previous marker lines before testing module lease quiescence below.
    {
        std::ofstream trunc(marker.path, std::ios::trunc);
    }

    // 2. Dropping caller's NativePlugin and GraphRegistry mid-flight must NOT unload the shared
    // library until both the in-flight run and the compiled GraphEngine finish teardown.
    EngineConfig lease_cfg;
    EngineResources lease_res;
    lease_res.registry = registry;
    auto lease_engine  = GraphEngine::build(wait_graph, std::move(lease_cfg), std::move(lease_res));

    RunResult lease_result;
    std::exception_ptr thread_err;
    std::thread runner([&]() {
        try {
            RunConfig run;
            run.thread_id = "tid-lease";
            lease_result  = lease_engine->run(run);
        } catch (...) {
            thread_err = std::current_exception();
        }
    });

    std::this_thread::sleep_for(15ms);
    plugin = NativePlugin{};
    registry.reset();

    runner.join();
    if (thread_err) std::rethrow_exception(thread_err);
    EXPECT_TRUE(lease_result.channel<bool>("waited"));

    // Engine still owns its node instance and module lease until destroyed.
    const std::string before_reset = read_file_text(marker.path);
    EXPECT_EQ(before_reset.find("plugin_destroy"), std::string::npos) << before_reset;

    lease_engine.reset();
    const std::string after_reset = read_file_text(marker.path);
    const auto        node_pos    = after_reset.find("node_destroy");
    const auto        plugin_pos  = after_reset.find("plugin_destroy");
    ASSERT_NE(node_pos, std::string::npos) << after_reset;
    ASSERT_NE(plugin_pos, std::string::npos) << after_reset;
    EXPECT_LT(node_pos, plugin_pos) << after_reset;
}

TEST(NativePluginTest, NativePluginToolExecutionDispatchAndCancellation) {
    auto plugin = NativePlugin::load(good_plugin_path());
    auto tools  = plugin.tools();
    ASSERT_EQ(tools.size(), 2u);

    auto add_tool  = plugin.tool("c_add");
    auto wait_tool = plugin.tool("c_cancellable_tool");
    ASSERT_TRUE(add_tool);
    ASSERT_TRUE(wait_tool);
    EXPECT_EQ(add_tool->get_name(), "c_add");
    EXPECT_EQ(add_tool->plugin_sha256(), plugin.sha256_hex());
    EXPECT_EQ(add_tool->get_definition().strict, std::optional<bool>(true));
    EXPECT_EQ(wait_tool->get_definition().strict, std::nullopt);

    // Drop original NativePlugin handle; tools retain module lease independently.
    plugin = NativePlugin{};
    EXPECT_EQ(add_tool->execute(json{{"a", 19}, {"b", 23}}), R"({"sum":42})");

    const auto msgs = neograph::async::run_sync(dispatch_tool_calls(
        {{"call-1", "c_add", R"({"a":7,"b":8})"}}, {add_tool.get()}, {}, {},
        ToolExecutionContext{}));
    ASSERT_EQ(msgs.size(), 1u);
    EXPECT_EQ(msgs[0].tool_status, "succeeded");
    EXPECT_EQ(msgs[0].content, R"({"sum":15})");

    auto                 token = std::make_shared<CancelToken>();
    ToolExecutionContext cancel_ctx;
    cancel_ctx.cancel_token = token;
    std::thread canceller([token]() {
        std::this_thread::sleep_for(15ms);
        token->cancel();
    });
    EXPECT_THROW(
        static_cast<void>(neograph::async::run_sync(
            wait_tool->execute_async(json{{"sleep_ms", 400}}, cancel_ctx))),
        CancelledException);
    canceller.join();

    // Deadline enforcement on ToolExecutionContext::deadline (short deadline stops 400ms call early).
    ToolExecutionContext deadline_ctx;
    deadline_ctx.deadline = std::chrono::steady_clock::now() + 30ms;
    const auto t_dl_start = std::chrono::steady_clock::now();
    try {
        static_cast<void>(neograph::async::run_sync(
            wait_tool->execute_async(json{{"sleep_ms", 400}}, deadline_ctx)));
        FAIL() << "Expected asio::system_error timed_out";
    } catch (const asio::system_error& err) {
        EXPECT_EQ(err.code(), asio::error::timed_out) << err.what();
    }
    EXPECT_LT(std::chrono::steady_clock::now() - t_dl_start, 250ms);

    // Cancellation token must still interrupt promptly even when a distant deadline is armed.
    auto                 fast_cancel = std::make_shared<CancelToken>();
    ToolExecutionContext combo_ctx;
    combo_ctx.cancel_token = fast_cancel;
    combo_ctx.deadline     = std::chrono::steady_clock::now() + 5000ms;
    const auto t_cn_start  = std::chrono::steady_clock::now();
    std::thread combo_canceller([fast_cancel]() {
        std::this_thread::sleep_for(15ms);
        fast_cancel->cancel();
    });
    EXPECT_THROW(
        static_cast<void>(neograph::async::run_sync(
            wait_tool->execute_async(json{{"sleep_ms", 400}}, combo_ctx))),
        CancelledException);
    combo_canceller.join();
    EXPECT_LT(std::chrono::steady_clock::now() - t_cn_start, 300ms);

    // ToolExecutionPolicy::execution_timeout via ToolExecutionController.
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy timeout_policy;
    timeout_policy.execution_timeout = 30ms;
    timeout_policy.cancellable       = true;
    policies->upsert("c_cancellable_tool", timeout_policy);
    ToolExecutionController controller(ToolExecutionControllerConfig{policies, nullptr, nullptr});
    const auto t_pol_start   = std::chrono::steady_clock::now();
    const auto timed_out_res = neograph::async::run_sync(
        controller.execute_result_async(*wait_tool, json{{"sleep_ms", 400}}, ToolExecutionContext{}));
    EXPECT_EQ(timed_out_res.status, ToolTerminalStatus::TimedOut);
    EXPECT_LT(std::chrono::steady_clock::now() - t_pol_start, 250ms);
}

#ifdef NEOGRAPH_TEST_HAS_PROGRAM
TEST(NativePluginTest, ProgramBridgeRegistersAndSurvivesPluginHandleDrop) {
    using namespace neograph::program;

    auto plugin = NativePlugin::load(good_plugin_path());

    NativeControlMetadata meta;
    meta.input_contract.schema = {
        {"type", "object"},
        {"required", json::array({"value"})},
        {"properties", {{"value", {{"type", "integer"}}}}},
        {"additionalProperties", false},
    };
    meta.output_contract.schema = {
        {"type", "object"},
        {"required", json::array({"result"})},
        {"properties", {{"result", {{"type", "integer"}}}}},
        {"additionalProperties", false},
    };
    meta.idempotency          = NativeIdempotency::Idempotent;
    meta.replay_behavior      = NativeReplayBehavior::Deterministic;
    meta.resource_declaration = {4096, 4096, 1000, 1024 * 1024};

    auto manifest = make_plugin_native_manifest(
        plugin, "plugin.double", "1.0.0", "test-native-plugin-attestation",
        {"native.execute"}, {"plugin.compute"}, ExecutionGuarantee::Strict);
    auto binding = load_plugin_native_control(plugin, "c_program_double", std::move(meta));

    auto snapshot =
        std::move(RegistrySnapshotBuilder()).add_native(std::move(manifest), std::move(binding)).build();

    // Drop caller's NativePlugin handle before invoking via Program registry snapshot.
    plugin = NativePlugin{};

    const auto loaded_manifest = snapshot.find(ExecutableKind::Imported, "plugin.double");
    ASSERT_TRUE(loaded_manifest.has_value());
    const auto found_binding = snapshot.find_native("plugin.double");
    ASSERT_TRUE(found_binding.has_value());

    auto inv = found_binding->invoke(7, json{{"value", 21}});
    ASSERT_TRUE(inv.wait_for(1000ms));
    const auto res = inv.result();
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->status, NativeInvocationStatus::Success);
    EXPECT_EQ(res->value, json({{"result", 42}}));
}

TEST(NativePluginTest, ProgramBridgeAsyncCompletionSurvivesImmediateHostTeardown) {
    using namespace neograph::program;

    for (int iter = 0; iter < 6; ++iter) {
        NativeControlMetadata meta;
        meta.input_contract.schema = {
            {"type", "object"},
            {"required", json::array({"value"})},
            {"properties", {{"value", {{"type", "integer"}}}}},
            {"additionalProperties", false},
        };
        meta.output_contract.schema = {
            {"type", "object"},
            {"required", json::array({"result"})},
            {"properties", {{"result", {{"type", "integer"}}}}},
            {"additionalProperties", false},
        };
        meta.idempotency          = NativeIdempotency::Idempotent;
        meta.replay_behavior      = NativeReplayBehavior::Deterministic;
        meta.resource_declaration = {4096, 4096, 2000, 1024 * 1024};

        std::optional<NativePlugin> plugin(NativePlugin::load(good_plugin_path()));
        auto manifest = make_plugin_native_manifest(
            *plugin, "plugin.double.async", "1.0.0", "test-native-plugin-attestation",
            {"native.execute"}, {"plugin.compute"}, ExecutionGuarantee::Strict);
        std::optional<NativeControlBinding> binding(
            load_plugin_native_control(*plugin, "c_program_double_async", std::move(meta)));

        std::optional<RegistrySnapshot> snapshot(
            std::move(RegistrySnapshotBuilder())
                .add_native(std::move(manifest), std::move(*binding))
                .build());
        binding.reset();

        auto found_binding = snapshot->find_native("plugin.double.async");
        ASSERT_TRUE(found_binding.has_value());

        std::optional<NativeInvocation> inv(
            found_binding->invoke(static_cast<std::uint64_t>(iter + 1), json{{"value", 21}}));
        const int mode = iter % 3;
        if (mode == 1) {
            // Drop host references while async plugin thread is still sleeping in-flight.
            found_binding.reset();
            snapshot.reset();
            plugin.reset();
        } else if (mode == 2) {
            // Fire-and-forget: drop even the NativeInvocation before completion fires so
            // native_completion releases the final binding keepalive and triggers teardown offload.
            found_binding.reset();
            snapshot.reset();
            plugin.reset();
            inv.reset();
            continue;
        }
        ASSERT_TRUE(inv->wait_for(2000ms));
        const auto res = inv->result();
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->status, NativeInvocationStatus::Success);
        EXPECT_EQ(res->value, json({{"result", 42}}));

        inv.reset();
        found_binding.reset();
        snapshot.reset();
        plugin.reset();
    }
    std::this_thread::sleep_for(80ms);
}

TEST(NativePluginTest, WasmHostPacksZeroCopyDeviceHandlesAndModuleLeaseSafety) {
    using namespace neograph::program;

    std::optional<WasmArtifactArena> arena(std::in_place);
    std::uint64_t                    img_handle_id = 0;
    std::uint64_t                    dev_handle_id = 0;
    {
        auto plugin = NativePlugin::load(good_plugin_path());
        EXPECT_EQ(plugin.resources().manifest.at("schema_version"), 1);
        EXPECT_EQ(plugin.resources().skill_markdown, "Inspect the fixture.");
        ASSERT_EQ(plugin.info().wasm_host_packs.size(), 2u);
        EXPECT_EQ(plugin.info().wasm_host_packs[0].pack_name, "vision.imgproc");
        EXPECT_EQ(plugin.info().wasm_host_packs[0].capability_name, "vision.imgproc");
        EXPECT_EQ(plugin.info().wasm_host_packs[1].pack_name, "vision.restricted");
        EXPECT_EQ(plugin.info().wasm_host_packs[1].capability_name, "vision.restricted");

        auto pack = load_plugin_wasm_host_pack(plugin, "vision.imgproc");
        auto manifest = make_plugin_wasm_host_pack_manifest(
            plugin, "vision.imgproc", "1.0.0", "test-vision-pack", {}, {"vision.compute"},
            ExecutionGuarantee::Recorded);
        EXPECT_EQ(manifest.identity.name, "vision.imgproc");
        EXPECT_EQ(manifest.identity.implementation_digest, plugin.sha256_digest());
        EXPECT_EQ(manifest.effect_mode, EffectMode::TrustedNative);
        EXPECT_NE(std::find(manifest.required_capabilities.begin(),
                            manifest.required_capabilities.end(), "vision.imgproc"),
                  manifest.required_capabilities.end());

        auto created =
            pack.invoke("create_image", json{{"width", 8}, {"height", 4}, {"seed", 200}}, *arena,
                        nullptr, 4096);
        ASSERT_TRUE(created.ok) << created.error_message;
        img_handle_id = created.result_json.at("handle").get<std::uint64_t>();
        EXPECT_EQ(created.result_json.at("byte_length").get<std::uint64_t>(), 32u);

        auto desc = arena->describe(WasmArtifactHandle{img_handle_id});
        ASSERT_TRUE(desc.has_value());
        EXPECT_EQ(desc->kind, WasmArtifactKind::Image);
        EXPECT_EQ(desc->media_type, "image/x-raw-u8");
        EXPECT_TRUE(desc->host_readable);
        EXPECT_FALSE(desc->device_only);

        auto counted = pack.invoke(
            "threshold_count", json{{"handle", img_handle_id}, {"threshold", 210}}, *arena, nullptr,
            4096);
        ASSERT_TRUE(counted.ok) << counted.error_message;
        EXPECT_TRUE(counted.result_json.at("same_ptr").get<bool>());
        EXPECT_EQ(counted.result_json.at("ptr").get<std::uint64_t>(),
                  created.result_json.at("ptr").get<std::uint64_t>());

        auto dev = pack.invoke("create_device_tensor", json{{"base", 1}}, *arena, nullptr, 4096);
        ASSERT_TRUE(dev.ok) << dev.error_message;
        dev_handle_id = dev.result_json.at("handle").get<std::uint64_t>();
        auto dev_desc = arena->describe(WasmArtifactHandle{dev_handle_id});
        ASSERT_TRUE(dev_desc.has_value());
        EXPECT_EQ(dev_desc->kind, WasmArtifactKind::Tensor);
        EXPECT_TRUE(dev_desc->device_only);
        EXPECT_FALSE(dev_desc->host_readable);
        EXPECT_FALSE(arena->read_slice(WasmArtifactHandle{dev_handle_id}, 0, 4).has_value());

        auto summed = pack.invoke("sum_device_tensor", json{{"handle", dev_handle_id}}, *arena,
                                  nullptr, 4096);
        ASSERT_TRUE(summed.ok) << summed.error_message;
        EXPECT_DOUBLE_EQ(summed.result_json.at("sum").get<double>(), 10.0);

        const std::size_t live_before_bad = arena->live_count();
        auto bad_meta = pack.invoke("adopt_bad_metadata", json::object(), *arena, nullptr, 4096);
        ASSERT_TRUE(bad_meta.ok) << bad_meta.error_message;
        EXPECT_EQ(bad_meta.result_json.at("rc").get<std::int32_t>(),
                  NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT);
        EXPECT_EQ(arena->live_count(), live_before_bad);
    }

    // Both `NativePlugin` and `WasmHostCapabilityPack` have been destroyed, yet `arena` still
    // owns adopted artifacts whose `release` callbacks live in the `.so`. Module `dlclose` must
    // remain deferred until `arena` releases every handle cleanly.
    ASSERT_TRUE(arena->describe(WasmArtifactHandle{img_handle_id}).has_value());
    ASSERT_TRUE(arena->describe(WasmArtifactHandle{dev_handle_id}).has_value());
    EXPECT_TRUE(arena->release(WasmArtifactHandle{img_handle_id}));
    EXPECT_TRUE(arena->release(WasmArtifactHandle{dev_handle_id}));
    EXPECT_EQ(arena->live_count(), 0u);
    arena.reset();
}
#endif

}  // namespace
