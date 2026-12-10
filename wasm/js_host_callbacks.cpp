#include "js_host_callbacks.h"

#include "module_host.h"

#include <neograph/graph/cancel.h>
#include <neograph/graph/state.h>
#include <neograph/hook.h>
#include <neograph/hook_outbox.h>
#include <neograph/tool_execution.h>

#include <asio/error.hpp>
#include <asio/post.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include <emscripten.h>

#include <chrono>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using neograph::json;
namespace graph = neograph::graph;
using neograph::wasm::loop;

EM_JS(int, ng_js_cb_invoke,
      (int bundle, const char* kind, const char* name, const char* payload_json, int call), {
  if (typeof Module.ngCbInvoke !== 'function') return -3;
  return Module.ngCbInvoke(bundle, UTF8ToString(kind), UTF8ToString(name), UTF8ToString(payload_json), call);
});

EM_JS(void, ng_js_cb_release, (int bundle), {
  if (bundle !== 0 && typeof Module.ngCbRelease === 'function') {
    Module.ngCbRelease(bundle);
  }
});

EM_JS(char*, ng_js_cb_reply, (), {
  const text = Module.ngCbReply ?? "";
  Module.ngCbReply = "";
  const size = lengthBytesUTF8(text) + 1;
  const ptr = _ng_cb_alloc(size);
  stringToUTF8(text, ptr, size);
  return ptr;
});

EM_JS_DEPS(ng_js_cb_deps, "$UTF8ToString,$lengthBytesUTF8,$stringToUTF8");

std::string take_cb_reply() {
    char* raw = ng_js_cb_reply();
    std::string out = raw ? raw : "";
    ::operator delete(raw);
    return out;
}

struct CbOutcome {
    bool ok = true;
    std::string result_json;
    std::string kind;
    std::string message;
    std::string detail_json;
};

struct PendingCbCall {
    std::optional<CbOutcome> outcome;
    asio::steady_timer* wait = nullptr;
    asio::any_io_executor home;
};

struct CbRegistry {
    std::unordered_map<int, std::weak_ptr<PendingCbCall>> calls;
    int last_call = 0;
};

CbRegistry& cb_registry() {
    static auto* reg = new CbRegistry;
    return *reg;
}

[[noreturn]] void throw_cb_error(const std::string& kind, const std::string& message,
                                 const std::string& detail_json) {
    json detail = nullptr;
    if (!detail_json.empty()) {
        try {
            detail = json::parse(detail_json);
        } catch (...) {
            detail = detail_json;
        }
    }
    if (kind == "interrupt") {
        const std::string reason = message.empty() ? "interrupted" : message;
        if (detail.is_null()) throw graph::NodeInterrupt(reason);
        throw graph::NodeInterrupt(reason, std::move(detail));
    }
    if (kind == "cancelled") {
        throw graph::CancelledException(message.empty() ? "cancelled" : message);
    }
    if (kind == "rejected") {
        throw neograph::ToolRequestRejected(message.empty() ? "tool request rejected" : message);
    }
    if (kind == "node_failure" && detail.is_object() && detail.contains("code") &&
        detail["code"].is_string()) {
        std::optional<bool> retryable;
        if (detail.contains("retryable") && detail["retryable"].is_boolean()) {
            retryable = detail["retryable"].get<bool>();
        }
        throw graph::NodeFailureError(detail["code"].get<std::string>(), message, retryable);
    }
    throw std::runtime_error(message.empty() ? "JavaScript callback failed" : message);
}

[[noreturn]] void throw_sync_error_reply(const std::string& reply_text) {
    json parsed = json::object();
    try {
        parsed = json::parse(reply_text);
    } catch (...) {
        throw std::runtime_error(reply_text.empty() ? "JavaScript callback failed" : reply_text);
    }
    const std::string kind = parsed.value("kind", "error");
    const std::string message = parsed.value("message", "JavaScript callback failed");
    std::string detail_json;
    if (parsed.contains("detail")) detail_json = parsed["detail"].dump();
    throw_cb_error(kind, message, detail_json);
}

json invoke_sync(int bundle, std::string_view kind, std::string_view name, const json& payload) {
    if (bundle <= 0) {
        throw std::runtime_error("missing JavaScript callback bundle");
    }
    const std::string kind_str(kind);
    const std::string name_str(name);
    const std::string payload_str = payload.dump();
    const int status = ng_js_cb_invoke(bundle, kind_str.c_str(), name_str.c_str(), payload_str.c_str(), 0);
    if (status == -3) {
        throw std::runtime_error("JavaScript callback bridge is not installed on Module");
    }
    if (status == 2) {
        throw std::runtime_error("JavaScript " + kind_str + " '" + name_str +
                                 "' must be synchronous and cannot return a Promise");
    }
    const std::string reply = take_cb_reply();
    if (status == 1) {
        throw_sync_error_reply(reply);
    }
    if (status != 0) {
        throw std::runtime_error("unexpected JavaScript callback status: " + std::to_string(status));
    }
    return reply.empty() ? json(nullptr) : json::parse(reply);
}

asio::awaitable<json> invoke_async(int bundle, std::string kind, std::string name, json payload,
                                   std::shared_ptr<graph::CancelToken> cancel = {}) {
    if (cancel && cancel->is_cancelled()) {
        throw graph::CancelledException("cancelled before JavaScript callback");
    }
    if (bundle <= 0) {
        throw std::runtime_error("missing JavaScript callback bundle");
    }
    auto& reg = cb_registry();
    const int call_id = ++reg.last_call;
    const std::string payload_str = payload.dump();
    const int status = ng_js_cb_invoke(bundle, kind.c_str(), name.c_str(), payload_str.c_str(), call_id);
    if (status == -3) {
        throw std::runtime_error("JavaScript callback bridge is not installed on Module");
    }
    if (status == 0) {
        const std::string reply = take_cb_reply();
        co_return reply.empty() ? json(nullptr) : json::parse(reply);
    }
    if (status == 1) {
        throw_sync_error_reply(take_cb_reply());
    }
    if (status != 2) {
        throw std::runtime_error("unexpected JavaScript callback status: " + std::to_string(status));
    }

    const auto home = co_await asio::this_coro::executor;
    auto pending = std::make_shared<PendingCbCall>();
    pending->home = home;
    asio::steady_timer wait(home, std::chrono::steady_clock::time_point::max());
    pending->wait = &wait;
    reg.calls.emplace(call_id, pending);

    struct EntryGuard {
        CbRegistry& reg;
        int call_id;
        std::shared_ptr<PendingCbCall> pending;
        ~EntryGuard() {
            pending->wait = nullptr;
            reg.calls.erase(call_id);
        }
    } guard{reg, call_id, pending};

    struct CancelHook {
        std::weak_ptr<PendingCbCall> weak;
        void operator()() const noexcept {
            if (auto locked = weak.lock()) {
                asio::post(locked->home, [weak = this->weak]() {
                    if (auto item = weak.lock(); item && item->wait) {
                        if (!item->outcome) {
                            item->outcome = CbOutcome{false, "", "cancelled", "cancelled", ""};
                        }
                        item->wait->cancel();
                    }
                });
                loop().wake();
            }
        }
    };
    std::optional<std::stop_callback<CancelHook>> cancel_sub;
    if (cancel) {
        cancel_sub.emplace(cancel->stop_token(), CancelHook{pending});
    }

    asio::error_code ec;
    co_await wait.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    pending->wait = nullptr;

    if ((cancel && cancel->is_cancelled()) ||
        (ec == asio::error::operation_aborted && !pending->outcome)) {
        throw graph::CancelledException("cancelled while awaiting JavaScript callback");
    }
    if (!pending->outcome) {
        throw std::runtime_error("JavaScript callback ended without outcome");
    }
    auto outcome = std::move(*pending->outcome);
    if (!outcome.ok) {
        throw_cb_error(outcome.kind, outcome.message, outcome.detail_json);
    }
    co_return outcome.result_json.empty() ? json(nullptr) : json::parse(outcome.result_json);
}

graph::ChannelWrite parse_channel_write(const json& item) {
    if (!item.is_object() || !item.contains("channel") || !item.at("channel").is_string()) {
        throw std::invalid_argument("channel write must be { channel: string, value: any, mode?: 'reduce'|'overwrite' }");
    }
    graph::ChannelWrite write;
    write.channel = item.at("channel").get<std::string>();
    write.value = item.value("value", json(nullptr));
    const std::string mode = item.value("mode", std::string("reduce"));
    if (mode == "reduce") {
        write.mode = graph::ChannelWrite::Mode::Reduce;
    } else if (mode == "overwrite") {
        write.mode = graph::ChannelWrite::Mode::Overwrite;
    } else {
        throw std::invalid_argument("channel write mode must be 'reduce' or 'overwrite', got: " + mode);
    }
    return write;
}

graph::NodeOutput parse_node_output(const json& raw) {
    graph::NodeOutput out;
    if (raw.is_null()) return out;
    if (raw.is_array()) {
        for (const auto& item : raw) {
            out.writes.push_back(parse_channel_write(item));
        }
        return out;
    }
    if (!raw.is_object()) {
        throw std::invalid_argument("JS node must return null/undefined, channel writes array, or result object");
    }
    const bool explicit_envelope = raw.value("$neographResult", false) ||
                                   raw.contains("writes") || raw.contains("command") || raw.contains("sends");
    if (!explicit_envelope) {
        for (const auto& [key, val] : raw.items()) {
            out.writes.push_back(graph::ChannelWrite{key, val, graph::ChannelWrite::Mode::Reduce, {}});
        }
        return out;
    }
    if (raw.contains("writes") && !raw["writes"].is_null()) {
        if (!raw["writes"].is_array()) {
            throw std::invalid_argument("JS node result.writes must be an array");
        }
        for (const auto& item : raw["writes"]) {
            out.writes.push_back(parse_channel_write(item));
        }
    }
    if (raw.contains("command") && !raw["command"].is_null()) {
        const auto& cmd_json = raw["command"];
        if (!cmd_json.is_object() || !cmd_json.contains("goto") || !cmd_json.at("goto").is_string()) {
            throw std::invalid_argument("JS node result.command must be { goto: string, updates?: [...] }");
        }
        graph::Command cmd;
        cmd.goto_node = cmd_json.at("goto").get<std::string>();
        if (cmd_json.contains("updates") && !cmd_json["updates"].is_null()) {
            const auto& updates = cmd_json.at("updates");
            if (updates.is_array()) {
                for (const auto& item : updates) {
                    cmd.updates.push_back(parse_channel_write(item));
                }
            } else if (updates.is_object()) {
                for (const auto& [key, val] : updates.items()) {
                    cmd.updates.push_back(graph::ChannelWrite{key, val, graph::ChannelWrite::Mode::Reduce, {}});
                }
            } else {
                throw std::invalid_argument("JS node command.updates must be an array or object");
            }
        }
        out.command = std::move(cmd);
    }
    if (raw.contains("sends") && !raw["sends"].is_null()) {
        if (!raw["sends"].is_array()) {
            throw std::invalid_argument("JS node result.sends must be an array");
        }
        for (const auto& item : raw["sends"]) {
            if (!item.is_object() || !item.contains("node") || !item.at("node").is_string()) {
                throw std::invalid_argument("JS node send must be { node: string, input?: object }");
            }
            out.sends.push_back(graph::Send{item.at("node").get<std::string>(), item.value("input", json::object()), {}});
        }
    }
    return out;
}

class JsGraphNode final : public graph::GraphNode {
public:
    JsGraphNode(int bundle, std::string name, std::string node_type, json config, std::shared_ptr<const void> lease)
        : bundle_(bundle),
          name_(std::move(name)),
          node_type_(std::move(node_type)),
          config_(std::move(config)),
          lease_(std::move(lease)) {}

    std::string get_name() const override { return name_; }

    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        json ctx_json = json::object();
        ctx_json["threadId"] = in.ctx.thread_id;
        ctx_json["step"] = in.ctx.step;
        if (in.ctx.resume_value) {
            ctx_json["resumeValue"] = *in.ctx.resume_value;
        }
        json payload = json::object();
        payload["nodeName"] = name_;
        payload["nodeType"] = node_type_;
        payload["config"] = config_;
        payload["state"] = in.state.serialize();
        payload["context"] = std::move(ctx_json);
        const auto result = co_await invoke_async(
            bundle_, "node", node_type_, std::move(payload), in.ctx.cancel_token);
        co_return parse_node_output(result);
    }

private:
    int bundle_;
    std::string name_;
    std::string node_type_;
    json config_;
    std::shared_ptr<const void> lease_;
};

class JsAsyncTool final : public neograph::AsyncTool, public neograph::ContextualAsyncTool {
public:
    JsAsyncTool(int bundle, neograph::ChatTool definition, std::shared_ptr<const void> lease)
        : bundle_(bundle), definition_(std::move(definition)), lease_(std::move(lease)) {}

    neograph::ChatTool get_definition() const override { return definition_; }
    std::string get_name() const override { return definition_.name; }

    asio::awaitable<std::string> execute_async(const json& arguments) override {
        co_return co_await execute_async(arguments, neograph::ToolExecutionContext{});
    }

    asio::awaitable<std::string> execute_async(const json& arguments,
                                               neograph::ToolExecutionContext context) override {
        json ctx_json = json::object();
        ctx_json["ownerScope"] = context.identity.owner_scope;
        ctx_json["rootRunId"] = context.identity.root_run_id;
        ctx_json["threadId"] = context.identity.thread_id;
        ctx_json["requestId"] = context.identity.request_id;
        if (!context.effect_task_id.empty()) ctx_json["taskId"] = context.effect_task_id;
        if (!context.effect_grant.grant_id.empty()) ctx_json["grantId"] = context.effect_grant.grant_id;

        json payload = json::object();
        payload["name"] = definition_.name;
        payload["args"] = arguments;
        payload["context"] = std::move(ctx_json);
        const auto raw = co_await invoke_async(
            bundle_, "tool", definition_.name, std::move(payload), context.cancel_token);
        if (raw.is_string()) co_return raw.get<std::string>();
        if (raw.is_null()) co_return "";
        co_return raw.dump();
    }

private:
    int bundle_;
    neograph::ChatTool definition_;
    std::shared_ptr<const void> lease_;
};

class JsHookTargetTool final : public neograph::Tool {
public:
    explicit JsHookTargetTool(std::string name) : name_(std::move(name)) {}
    neograph::ChatTool get_definition() const override {
        neograph::ChatTool tool;
        tool.name = name_;
        tool.description = "JavaScript lifecycle Hook target";
        tool.parameters = json{{"type", "object"}};
        return tool;
    }
    std::string execute(const json&) override {
        throw std::logic_error("JavaScript Hook targets execute only through HookExecutionBackend");
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

struct JsHookRuntimeOwner {
    std::vector<std::unique_ptr<JsHookTargetTool>> targets;
    std::shared_ptr<const void> lease;
    std::shared_ptr<neograph::HookRuntime> runtime;
};

neograph::HookPhase parse_hook_phase(std::string_view value) {
    if (value == "MessageAdmitted") return neograph::HookPhase::MessageAdmitted;
    if (value == "BeforeProviderRequest") return neograph::HookPhase::BeforeProviderRequest;
    if (value == "AfterProviderResponse") return neograph::HookPhase::AfterProviderResponse;
    if (value == "BeforeToolExecution") return neograph::HookPhase::BeforeToolExecution;
    if (value == "AfterToolExecution") return neograph::HookPhase::AfterToolExecution;
    if (value == "CheckpointPublished") return neograph::HookPhase::CheckpointPublished;
    if (value == "BeforeTerminalPublication") return neograph::HookPhase::BeforeTerminalPublication;
    if (value == "RunFailed") return neograph::HookPhase::RunFailed;
    if (value == "RunCancelled") return neograph::HookPhase::RunCancelled;
    return neograph::hook_phase_from_string(value);
}

neograph::ToolEffectClass parse_effect_class(std::string_view value) {
    if (value == "read_only" || value == "ReadOnly") return neograph::ToolEffectClass::ReadOnly;
    if (value == "external_read" || value == "ExternalRead") return neograph::ToolEffectClass::ExternalRead;
    if (value == "workspace_write" || value == "WorkspaceWrite") return neograph::ToolEffectClass::WorkspaceWrite;
    if (value == "external_write" || value == "ExternalWrite") return neograph::ToolEffectClass::ExternalWrite;
    throw std::invalid_argument("unknown hook effect class: " + std::string(value));
}

}  // namespace

namespace neograph::wasm {

std::shared_ptr<const void> make_callback_bundle_lease(int bundle_handle) {
    if (bundle_handle == 0) return {};
    return std::shared_ptr<const void>(new int(bundle_handle), [](const void* held) {
        const int* ptr = static_cast<const int*>(held);
        ng_js_cb_release(*ptr);
        delete ptr;
    });
}

graph::ReducerFn make_js_reducer(int bundle_handle, std::string name, std::shared_ptr<const void> lease) {
    return [bundle_handle, name = std::move(name), lease = std::move(lease)](const json& current,
                                                                            const json& incoming) -> json {
        (void)lease;
        json payload = json::object();
        payload["current"] = current;
        payload["incoming"] = incoming;
        return invoke_sync(bundle_handle, "reducer", name, payload);
    };
}

graph::ConditionFn make_js_condition(int bundle_handle, std::string name, std::shared_ptr<const void> lease) {
    return [bundle_handle, name = std::move(name), lease = std::move(lease)](const graph::GraphState& state) -> std::string {
        (void)lease;
        json payload = json::object();
        payload["state"] = state.serialize();
        const json res = invoke_sync(bundle_handle, "condition", name, payload);
        if (res.is_string()) return res.get<std::string>();
        if (res.is_null()) return "";
        throw std::invalid_argument("JS condition '" + name + "' must return a string");
    };
}

graph::NodeFactoryFn make_js_node_factory(int bundle_handle, std::string node_type, std::shared_ptr<const void> lease) {
    return [bundle_handle, node_type = std::move(node_type), lease = std::move(lease)](
               const std::string& name, const json& config, const graph::NodeContext&) -> std::unique_ptr<graph::GraphNode> {
        return std::make_unique<JsGraphNode>(bundle_handle, name, node_type, config, lease);
    };
}

std::shared_ptr<AsyncTool> make_js_tool(int bundle_handle, const json& spec, std::shared_ptr<const void> lease) {
    if (!spec.is_object() || !spec.contains("name") || !spec.at("name").is_string()) {
        throw std::invalid_argument("JS tool spec must have a string 'name'");
    }
    ChatTool def;
    def.name = spec.at("name").get<std::string>();
    def.description = spec.value("description", "");
    def.parameters = spec.contains("parameters") ? spec.at("parameters") : json{{"type", "object"}};
    if (spec.contains("strict") && spec.at("strict").is_boolean()) {
        def.strict = spec.at("strict").get<bool>();
    }
    return std::make_shared<JsAsyncTool>(bundle_handle, std::move(def), std::move(lease));
}

ToolGate make_js_tool_gate(int bundle_handle, std::shared_ptr<const void> lease) {
    return [bundle_handle, lease = std::move(lease)](ToolCall call, ToolGateContext context)
               -> asio::awaitable<ToolDecision> {
        (void)lease;
        json payload = json::object();
        json call_json = json::object();
        call_json["id"] = call.id;
        call_json["name"] = call.name;
        call_json["arguments"] = call.arguments;
        try {
            call_json["parsedArguments"] = json::parse(call.arguments);
        } catch (...) {
            call_json["parsedArguments"] = nullptr;
        }
        payload["call"] = std::move(call_json);
        json ctx_json = json::object();
        ctx_json["threadId"] = context.thread_id;
        ctx_json["step"] = context.step;
        if (context.resume_value) ctx_json["resumeValue"] = *context.resume_value;
        payload["context"] = std::move(ctx_json);

        const json res = co_await invoke_async(bundle_handle, "tool_gate", "default", std::move(payload));
        if (res.is_null() || res.is_boolean()) {
            if (res.is_boolean() && !res.get<bool>()) {
                co_return ToolDecision::deny("denied by toolGate");
            }
            co_return ToolDecision::allow();
        }
        if (!res.is_object()) {
            throw std::invalid_argument("JS toolGate must return an object verdict");
        }
        const std::string decision = res.value("decision", std::string("allow"));
        if (decision == "allow") {
            if (res.contains("rewrittenArguments") && !res["rewrittenArguments"].is_null()) {
                co_return ToolDecision::allow(res.at("rewrittenArguments"));
            }
            if (res.contains("args") && !res["args"].is_null()) {
                co_return ToolDecision::allow(res.at("args"));
            }
            co_return ToolDecision::allow();
        }
        if (decision == "deny") {
            co_return ToolDecision::deny(res.value("reason", std::string("denied by toolGate")));
        }
        if (decision == "interrupt") {
            const std::string reason = res.value("reason", std::string("tool requires approval"));
            if (res.contains("payload") && !res["payload"].is_null()) {
                co_return ToolDecision::interrupt(reason, res.at("payload"));
            }
            if (res.contains("value") && !res["value"].is_null()) {
                co_return ToolDecision::interrupt(reason, res.at("value"));
            }
            co_return ToolDecision::interrupt(reason);
        }
        throw std::invalid_argument("JS toolGate returned unknown decision: " + decision);
    };
}

std::shared_ptr<HookRuntime> make_js_hook_runtime(int bundle_handle, const json& hooks_spec,
                                                  std::shared_ptr<const void> lease) {
    if (!hooks_spec.is_array() || hooks_spec.empty()) return {};

    auto owner = std::make_shared<JsHookRuntimeOwner>();
    owner->lease = lease;
    auto contracts = std::make_shared<std::map<std::string, HookTargetContract, std::less<>>>();

    std::vector<HookDefinition> definitions;
    std::optional<std::uint64_t> configured_timeout_ms;

    std::size_t idx = 0;
    for (const auto& entry : hooks_spec) {
        if (!entry.is_object()) throw std::invalid_argument("hook entry must be an object");
        HookDefinitionData data;
        data.phase = parse_hook_phase(entry.at("phase").get<std::string>());
        data.target_id = entry.value("target", entry.value("id", "hook_" + std::to_string(idx)));
        data.priority = entry.value("priority", 0u);
        const bool blocking = entry.value("blocking", true);
        if (blocking) {
            data.delivery = HookDelivery::BlockingMandatory;
            data.failure_mode = HookFailureMode::FailClosed;
        } else {
            data.delivery = HookDelivery::DurableObservational;
            const std::string fm = entry.value("failureMode", std::string("continue"));
            if (fm == "fail_closed" || fm == "FailClosed") data.failure_mode = HookFailureMode::FailClosed;
            else if (fm == "continue" || fm == "Continue") data.failure_mode = HookFailureMode::Continue;
            else throw std::invalid_argument("unknown hook failureMode: " + fm);
        }
        data.effect = parse_effect_class(entry.value("effect", std::string("read_only")));
        if (entry.contains("timeoutMs")) {
            if (!entry["timeoutMs"].is_number_unsigned()) {
                throw std::invalid_argument("hook timeoutMs must be a positive integer");
            }
            const auto t = entry["timeoutMs"].get<std::uint64_t>();
            if (t == 0) throw std::invalid_argument("hook timeoutMs must be positive");
            configured_timeout_ms = std::max(configured_timeout_ms.value_or(0), t);
        }

        if (!contracts->contains(data.target_id)) {
            owner->targets.push_back(std::make_unique<JsHookTargetTool>(data.target_id));
            (*contracts)[data.target_id] = HookTargetContract{
                owner->targets.back().get(), {}, ToolEffectClass::ExternalWrite};
        }

        definitions.push_back(HookDefinition::create(std::move(data)));
        ++idx;
    }

    const std::uint64_t timeout_ms = configured_timeout_ms.value_or(30'000);
    HookTargetResolver resolver = [contracts](std::string_view target) -> std::optional<HookTargetContract> {
        const auto found = contracts->find(std::string(target));
        if (found == contracts->end()) return std::nullopt;
        return found->second;
    };
    auto registry = std::make_shared<HookRegistry>(resolver);
    for (auto& def : definitions) registry->admit(std::move(def));

    auto journal = std::make_shared<InMemoryHookJournal>();
    HookExecutionBackend backend =
        [bundle_handle, lease](const HookInvocation& invocation,
                               const RuntimeEvent& event,
                               std::uint32_t attempt,
                               ToolExecutionContext ctx) -> asio::awaitable<HookExecutionAttempt> {
        (void)lease;
        HookExecutionState state = HookExecutionState::Succeeded;
        std::string error;
        try {
            json payload = json::object();
            payload["hookTarget"] = invocation.data().target_id;
            payload["definitionId"] = invocation.data().definition_id;
            payload["invocationId"] = invocation.id();
            payload["attempt"] = attempt;
            payload["phase"] = std::string(neograph::to_string(invocation.data().phase));
            payload["eventType"] = event.type();
            payload["runId"] = event.run_id();
            payload["ownerScope"] = event.owner_scope();
            payload["arguments"] = invocation.data().arguments;
            payload["data"] = event.data();
            (void)co_await invoke_async(
                bundle_handle, "hook", invocation.data().target_id, std::move(payload), ctx.cancel_token);
        } catch (const graph::CancelledException&) {
            throw;
        } catch (const std::exception& exc) {
            state = HookExecutionState::Failed;
            error = exc.what();
        } catch (...) {
            state = HookExecutionState::Failed;
            error = "unknown JavaScript hook failure";
        }
        const bool succeeded = state == HookExecutionState::Succeeded;
        auto receipt = HookExecutionReceipt::create({
            invocation.id(),
            attempt,
            state,
            ExternalEffectReceipt{invocation.id(), true, succeeded, succeeded ? "js hook completed" : error},
            error,
        });
        co_return HookExecutionAttempt{std::move(receipt), {}};
    };

    auto runner = std::make_shared<MandatoryHookRunner>(
        std::move(journal), std::move(registry), std::move(backend));
    owner->runtime = std::make_shared<HookRuntime>(
        std::move(runner), std::chrono::milliseconds(timeout_ms));
    return std::shared_ptr<HookRuntime>(owner, owner->runtime.get());
}

}  // namespace neograph::wasm

extern "C" {

EMSCRIPTEN_KEEPALIVE void* ng_cb_alloc(int size) {
    return ::operator new(static_cast<std::size_t>(size));
}

EMSCRIPTEN_KEEPALIVE void ng_cb_resolve(int call_id, const char* result_json) {
    auto& reg = cb_registry();
    const auto found = reg.calls.find(call_id);
    if (found == reg.calls.end()) return;
    auto locked = found->second.lock();
    if (!locked) return;
    std::string payload = result_json ? result_json : "null";
    asio::post(locked->home, [weak = std::weak_ptr<PendingCbCall>(locked), payload = std::move(payload)]() mutable {
        if (auto item = weak.lock()) {
            if (!item->outcome) {
                item->outcome = CbOutcome{true, std::move(payload), "", "", ""};
            }
            if (item->wait) item->wait->cancel();
        }
    });
    loop().wake();
}

EMSCRIPTEN_KEEPALIVE void ng_cb_reject(int call_id, const char* kind, const char* message, const char* detail_json) {
    auto& reg = cb_registry();
    const auto found = reg.calls.find(call_id);
    if (found == reg.calls.end()) return;
    auto locked = found->second.lock();
    if (!locked) return;
    CbOutcome outcome{false, "", kind ? kind : "error", message ? message : "JavaScript callback rejected",
                      detail_json ? detail_json : ""};
    asio::post(locked->home, [weak = std::weak_ptr<PendingCbCall>(locked), outcome = std::move(outcome)]() mutable {
        if (auto item = weak.lock()) {
            if (!item->outcome) {
                item->outcome = std::move(outcome);
            }
            if (item->wait) item->wait->cancel();
        }
    });
    loop().wake();
}

}  // extern "C"
