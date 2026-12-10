// The JavaScript module (#535): a graph engine whose model calls go through the host's `fetch`, for Node, a browser
// or a Worker. wasm/neograph.mjs is its JavaScript side; this file is the C API it calls.
//
//   ng_compile(graph, provider)           -> handle (0 on failure; ng_error() says why)
//   ng_compile_v2(graph, provider, opts, cbBundle, jsStores, sqliteStores)
//   ng_run(handle, run, input, stream, timeoutMs)
//   ng_run_v2(handle, run, input, opts, stream, timeoutMs)
//   ng_resume(handle, run, opts, stream, timeoutMs)
//   ng_graph_get_state(handle, call, threadId)
//   ng_graph_get_state_history(handle, call, threadId, limit)
//   ng_graph_fork(handle, call, opts)
//   ng_cancel(run), ng_release(handle)
//
// Results come back through Module.ngOnDone(run, json) and, for a streamed run, Module.ngOnEvent(run, json), always
// from a later turn of the host's event loop. Nothing here waits: the engine's coroutines run on an Asio io_context
// that async::HostLoop pumps from that event loop, and the SDK sends over fetch (sp_js_host) on the same executor.
// The API key comes in with the provider description at run time; it is not in the binary.
#include <neograph/async/host_loop.h>
#include <neograph/graph/cancel.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/graph/coordinator.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/loader.h>
#include <neograph/graph/registry.h>
#include <neograph/graph/types.h>
#include <neograph/hook_outbox.h>
#include <neograph/json.h>
#include <neograph/llm/schema_provider.h>

#include <descriptor/catalogue.h>
#include <descriptor/descriptor.h>
#include <descriptor/policy.h>
#include <runtime/js_host.h>

#include "canonical_json.h"
#include "js_host_callbacks.h"
#include "module_host.h"
#include "sha256.h"

#ifdef NEOGRAPH_JS_STORES
#include "js_stores.h"
#endif
#if defined(NEOGRAPH_BUILD_SQLITE) && NEOGRAPH_BUILD_SQLITE
#include "sqlite_stores.h"
#endif

#include <emscripten.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using neograph::json;
namespace graph = neograph::graph;

EM_JS(void, ng_js_event, (int run, const char* text), { Module.ngOnEvent(run, UTF8ToString(text)); });
EM_JS(void, ng_js_done, (int run, const char* text), { Module.ngOnDone(run, UTF8ToString(text)); });
#ifdef NEOGRAPH_JS_STORES
EM_JS(void, ng_js_graph_stores_free, (int handle), { if (Module.ngProgramsStoresFree) Module.ngProgramsStoresFree(handle); });
#endif
EM_JS_DEPS(ng_js_deps, "$UTF8ToString");

struct Compiled {
    std::unique_ptr<graph::GraphEngine> engine;
    std::shared_ptr<neograph::Provider> provider;
    std::shared_ptr<graph::CheckpointStore> checkpoint_store;
    std::shared_ptr<const void> cb_lease;
    std::shared_ptr<const void> store_lease;
};
struct Run {
    std::shared_ptr<graph::CancelToken> cancel;
};

std::map<int, std::shared_ptr<Compiled>> compiled;
std::map<int, Run> runs;
int last_handle = 0;
std::string last_error;
std::string cached_builtin_bundle;
std::string last_bundle_sha256;
std::string cached_capabilities;

using neograph::wasm::loop;

const char* const error_kinds[] = {
    "invalid_config", "invalid_request", "unsupported", "transport", "protocol_corrupt", "truncated",
    "remote_failure", "cancelled", "deadline_exceeded", "resource_limit", "misuse", "replay_ineligible",
    "authentication", "permission", "not_found", "rate_limited", "quota_exhausted", "limit_unknown", "overloaded"};

const char* kind_name(sp::ErrorKind kind) {
    const auto index = static_cast<std::size_t>(kind);
    return index < sizeof(error_kinds) / sizeof(*error_kinds) ? error_kinds[index] : "unknown";
}

const char* status_name(graph::RunStatus status) {
    switch (status) {
    case graph::RunStatus::Completed: return "completed";
    case graph::RunStatus::Interrupted: return "interrupted";
    case graph::RunStatus::SafePoint: return "safe_point";
    case graph::RunStatus::StepLimit: return "step_limit";
    case graph::RunStatus::FailureExit: return "failure_exit";
    case graph::RunStatus::BarrierStalled: return "barrier_stalled";
    }
    return "unknown";
}

const char* event_name(graph::GraphEvent::Type type) {
    switch (type) {
    case graph::GraphEvent::Type::NODE_START: return "node_start";
    case graph::GraphEvent::Type::NODE_END: return "node_end";
    case graph::GraphEvent::Type::LLM_TOKEN: return "llm_token";
    case graph::GraphEvent::Type::CHANNEL_WRITE: return "channel_write";
    case graph::GraphEvent::Type::INTERRUPT: return "interrupt";
    case graph::GraphEvent::Type::ERROR: return "error";
    }
    return "unknown";
}

std::string to_lower_hex(const std::array<std::uint8_t, neograph::detail::SHA256_DIGEST_BYTES>& digest) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest.size() * 2);
    for (const auto byte : digest) {
        out.push_back(kHex[(byte >> 4) & 0x0f]);
        out.push_back(kHex[byte & 0x0f]);
    }
    return out;
}

std::string canonical_sha256_hex(const json& obj) {
    const std::string canonical = neograph::detail::canonical_json_bytes(obj);
    return to_lower_hex(neograph::detail::sha256_digest(canonical));
}

json parse_bundle_section(const json& bundle, const char* key, std::string_view fallback_json) {
    if (!bundle.contains(key) || bundle.at(key).is_null()) {
        return json::parse(fallback_json);
    }
    const auto& value = bundle.at(key);
    if (value.is_string()) {
        return json::parse(value.get<std::string>());
    }
    if (value.is_object()) {
        return value;
    }
    throw std::invalid_argument(std::string("provider.policyBundle.") + key + " must be an object or JSON string");
}

json normalize_policy_bundle(const json& input) {
    if (!input.is_object()) {
        throw std::invalid_argument("policyBundle must be an object");
    }
    for (const auto& [key, _] : input.items()) {
        if (key != "families" && key != "resources" && key != "catalogue" && key != "sha256") {
            throw std::invalid_argument("unknown policyBundle field: " + key);
        }
    }
    return json{
        {"families", parse_bundle_section(input, "families", sp::config_defaults::descriptor_policy_json)},
        {"resources", parse_bundle_section(input, "resources", sp::config_defaults::codec_defaults_json)},
        {"catalogue", parse_bundle_section(input, "catalogue", sp::descriptor::builtin_catalogue_json())},
    };
}

std::string normalize_sha256_digest(std::string value) {
    constexpr std::string_view kPrefix = "sha256:";
    if (value.rfind(kPrefix, 0) == 0) value.erase(0, kPrefix.size());
    if (value.size() != 64) {
        throw std::invalid_argument("policyBundleSha256 must be 64 hexadecimal characters");
    }
    for (char& ch : value) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (!std::isxdigit(u)) {
            throw std::invalid_argument("policyBundleSha256 must contain only hexadecimal characters");
        }
        ch = static_cast<char>(std::tolower(u));
    }
    return value;
}

sp::descriptor::CatalogueSnapshot merge_catalogue_json(const sp::descriptor::CatalogueSnapshot& base,
                                                       const json& overlay,
                                                       const char* field_name) {
    auto parsed = sp::descriptor::load_catalogue(overlay.dump());
    if (const auto* error = std::get_if<sp::descriptor::ConfigError>(&parsed))
        throw std::invalid_argument(std::string(field_name) + " rejected at " + error->pointer + ": " + error->message);
    const std::array<sp::descriptor::CatalogueSnapshot, 2> layers{
        base, std::get<sp::descriptor::CatalogueSnapshot>(parsed)};
    auto merged = sp::descriptor::merge_catalogues(layers);
    if (const auto* error = std::get_if<sp::descriptor::ConfigError>(&merged))
        throw std::invalid_argument(std::string(field_name) + " rejected at " + error->pointer + ": " + error->message);
    return std::get<sp::descriptor::CatalogueSnapshot>(std::move(merged));
}

// The embedded policy with `catalogue` (the SDK's model catalogue format, from the host) layered over the embedded
// catalogue: what the host states about its models (their limits, prices) replaces what the embedded one says.
sp::descriptor::PolicySnapshot policy_with_catalogue(const json& catalogue) {
    auto merged = merge_catalogue_json(sp::descriptor::builtin_catalogue(), catalogue, "provider.catalogue");
    auto policy = sp::descriptor::builtin_policy()->with_catalogue(merged);
    if (const auto* error = std::get_if<sp::descriptor::ConfigError>(&policy))
        throw std::invalid_argument("provider.catalogue rejected at " + error->pointer + ": " + error->message);
    return std::get<sp::descriptor::PolicySnapshot>(std::move(policy));
}

sp::descriptor::PolicySnapshot policy_from_bundle(const json& raw_bundle, const std::string* expected_sha256,
                                                  const json* catalogue_overlay) {
    const json normalized = normalize_policy_bundle(raw_bundle);
    if (expected_sha256) {
        const std::string want = normalize_sha256_digest(*expected_sha256);
        const std::string got = canonical_sha256_hex(normalized);
        if (got != want) {
            throw std::invalid_argument("provider.policyBundleSha256 mismatch: expected " + want + ", got " + got);
        }
    }
    auto catalogue = merge_catalogue_json(sp::descriptor::builtin_catalogue(), normalized.at("catalogue"),
                                          "provider.policyBundle.catalogue");
    if (catalogue_overlay) {
        catalogue = merge_catalogue_json(catalogue, *catalogue_overlay, "provider.catalogue");
    }
    auto policy = sp::descriptor::load_policy(
        normalized.at("families").dump(), normalized.at("resources").dump(), std::move(catalogue));
    if (const auto* error = std::get_if<sp::descriptor::ConfigError>(&policy))
        throw std::invalid_argument("provider.policyBundle rejected at " + error->pointer + ": " + error->message);
    return std::get<sp::descriptor::PolicySnapshot>(std::move(policy));
}

sp::descriptor::ValidatedDescriptor load_descriptor(const json& description,
                                                    const json* catalogue = nullptr,
                                                    const json* policy_bundle = nullptr,
                                                    const std::string* expected_sha256 = nullptr) {
    if (expected_sha256 && !policy_bundle) {
        throw std::invalid_argument("provider.policyBundleSha256 requires provider.policyBundle");
    }
    auto loaded = policy_bundle
        ? sp::descriptor::load(description.dump(), policy_from_bundle(*policy_bundle, expected_sha256, catalogue))
        : (catalogue ? sp::descriptor::load(description.dump(), policy_with_catalogue(*catalogue))
                     : sp::descriptor::load(description.dump()));
    if (const auto* error = std::get_if<sp::descriptor::ConfigError>(&loaded))
        throw std::invalid_argument("provider.descriptor rejected at " + error->pointer + ": " + error->message);
    return std::get<sp::descriptor::ValidatedDescriptor>(std::move(loaded));
}

json failure_json(const std::exception_ptr& error) {
    return json{{"ok", false}, {"error", neograph::wasm::describe_exception(error)}};
}

std::string assistant_text(const graph::RunResult& result) {
    for (auto it = result.native_messages.rbegin(); it != result.native_messages.rend(); ++it) {
        if (it->role != sp::Role::Assistant) continue;
        std::string text;
        for (const auto& part : it->parts)
            if (const auto* value = std::get_if<sp::Text>(&part)) text += value->value;
        if (!text.empty()) return text;
    }
    return {};
}

json result_json(const graph::RunResult& result, const std::string& thread_id) {
    json out = json::object();
    out["ok"] = true;
    json body = json::object();
    body["status"] = status_name(result.status());
    body["threadId"] = thread_id;
    if (!result.checkpoint_id.empty()) body["checkpointId"] = result.checkpoint_id;
    body["text"] = assistant_text(result);
    body["output"] = result.output;
    json trace = json::array();
    for (const auto& step : result.execution_trace) trace.push_back(step);
    body["trace"] = std::move(trace);
    json usage = json::object();
    if (const auto value = result.usage.input_total_value()) usage["input_tokens"] = *value;
    if (const auto value = result.usage.output_total_value()) usage["output_tokens"] = *value;
    if (const auto value = result.usage.total_tokens_value()) usage["total_tokens"] = *value;
    body["usage"] = std::move(usage);
    if (result.interrupted) {
        body["interrupt"] = json{{"node", result.interrupt_node}, {"value", result.interrupt_value}};
        if (!result.interrupt_id.empty()) body["interruptId"] = result.interrupt_id;
    }
    if (!result.interrupts.empty()) {
        json pending = json::array();
        for (const auto& item : result.interrupts) {
            pending.push_back(json{{"id", item.id}, {"node", item.node}, {"value", item.value}});
        }
        body["pendingInterrupts"] = std::move(pending);
    }
    out["result"] = std::move(body);
    return out;
}

json checkpoint_summary_json(const graph::Checkpoint& cp) {
    return json{
        {"checkpointId", cp.id},
        {"parentId", cp.parent_id},
        {"threadId", cp.thread_id},
        {"step", cp.step},
        {"phase", std::string(graph::to_string(cp.interrupt_phase))},
        {"currentNode", cp.current_node},
        {"nextNodes", cp.next_nodes},
        {"values", cp.channel_values},
        {"metadata", cp.metadata},
        {"timestamp", cp.timestamp},
    };
}

graph::GraphStreamCallback make_stream_callback(int run) {
    return [run](const graph::GraphEvent& event) {
        json item = json::object();
        item["type"] = event_name(event.type);
        item["node"] = event.node_name;
        item["data"] = event.data;
        ng_js_event(run, item.dump().c_str());
    };
}

asio::awaitable<graph::RunResult> drive_run(std::shared_ptr<Compiled> graph_handle, graph::RunConfig config,
                                            graph::RunMetadata metadata, int run, bool stream) {
    // The shared pointer keeps the engine alive for the run, whatever the host does with its handle.
    if (!stream) co_return co_await graph_handle->engine->run_async(std::move(config), std::move(metadata));
    co_return co_await graph_handle->engine->run_stream_async(
        std::move(config), make_stream_callback(run), std::move(metadata));
}

asio::awaitable<graph::RunResult> drive_resume(std::shared_ptr<Compiled> graph_handle, graph::RunConfig config,
                                               std::string checkpoint_id, json resume_value,
                                               graph::RunMetadata metadata, int run, bool stream) {
    graph::GraphStreamCallback emit = stream ? make_stream_callback(run) : graph::GraphStreamCallback{};
    if (!checkpoint_id.empty()) {
        co_return co_await graph_handle->engine->resume_from_async(
            std::move(config), std::move(checkpoint_id), std::move(resume_value), std::move(emit), std::move(metadata));
    }
    co_return co_await graph_handle->engine->resume_async(
        std::move(config), std::move(resume_value), std::move(emit), std::move(metadata));
}

asio::awaitable<json> get_state_op(std::shared_ptr<Compiled> graph_handle, std::string thread_id) {
    if (!graph_handle->checkpoint_store) {
        throw std::invalid_argument("graph was compiled without a checkpointStore");
    }
    const auto cp_opt = co_await graph_handle->checkpoint_store->load_latest_async(thread_id);
    if (!cp_opt) co_return json(nullptr);
    co_return checkpoint_summary_json(*cp_opt);
}

asio::awaitable<json> get_state_history_op(std::shared_ptr<Compiled> graph_handle, std::string thread_id, int limit) {
    if (!graph_handle->checkpoint_store) {
        throw std::invalid_argument("graph was compiled without a checkpointStore");
    }
    const auto list = co_await graph_handle->checkpoint_store->list_async(thread_id, limit);
    json out = json::array();
    for (const auto& cp : list) out.push_back(checkpoint_summary_json(cp));
    co_return out;
}

asio::awaitable<json> fork_op(std::shared_ptr<Compiled> graph_handle, json options) {
    if (!graph_handle->checkpoint_store) {
        throw std::invalid_argument("graph was compiled without a checkpointStore");
    }
    const auto source_thread = options.at("sourceThreadId").get<std::string>();
    const auto new_thread = options.at("newThreadId").get<std::string>();
    const auto checkpoint_id = options.value("checkpointId", std::string{});
    if (source_thread.empty() || new_thread.empty()) {
        throw std::invalid_argument("fork requires non-empty sourceThreadId and newThreadId");
    }

    auto& store = *graph_handle->checkpoint_store;
    const auto cp_opt = checkpoint_id.empty()
        ? co_await store.load_latest_async(source_thread)
        : co_await store.load_by_id_async(checkpoint_id);
    if (!cp_opt) {
        throw std::out_of_range("no checkpoint found for fork source");
    }
    if (cp_opt->thread_id != source_thread) {
        throw std::invalid_argument("checkpoint does not belong to sourceThreadId: " + source_thread);
    }

    graph::Checkpoint forked = *cp_opt;
    forked.id = graph::Checkpoint::generate_id();
    forked.thread_id = new_thread;
    forked.parent_id = cp_opt->id;
    if (!forked.metadata.is_object()) forked.metadata = json::object();
    forked.metadata["forked_from"] = json{{"thread_id", source_thread}, {"checkpoint_id", cp_opt->id}};
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    forked.timestamp = std::max<std::int64_t>(now_ms, cp_opt->timestamp + 1);

    co_await store.save_async(forked);
    co_await graph::copy_resume_pending_writes_async(graph_handle->checkpoint_store, *cp_opt, forked);
    co_return json{
        {"threadId", new_thread},
        {"checkpointId", forked.id},
        {"sourceThreadId", source_thread},
        {"sourceCheckpointId", cp_opt->id},
    };
}

graph::RunConfig run_config_from_input(json input, const std::string& thread_id) {
    graph::RunConfig config;
    config.thread_id = thread_id;
    config.stream_mode = graph::StreamMode::EVENTS | graph::StreamMode::TOKENS;
    config.cancel_token = std::make_shared<graph::CancelToken>();
    if (input.contains("messages")) {
        std::vector<sp::Message> messages;
        for (const auto& item : input["messages"])
            messages.push_back(neograph::portable_message(
                neograph::ChatMessage{item.value("role", "user"), item.value("content", "")}));
        config.provider_messages = std::move(messages);
        json rest = json::object();
        for (const auto& [key, value] : input.items())
            if (key != "messages") rest[key] = value;
        input = std::move(rest);
    }
    config.input = std::move(input);
    return config;
}

void describe(const std::exception_ptr& error, json& detail, int depth) {
    try {
        std::rethrow_exception(error);
    } catch (const graph::NodeExecutionError& failure) {
        detail["node"] = failure.node_name();
        detail["message"] = std::string(failure.what());
        if (failure.cause() && depth < 8) describe(failure.cause(), detail, depth + 1);
    } catch (const neograph::ProviderFailure& failure) {
        const auto& cause = std::get<sp::Failure>(*failure.outcome()).error;
        detail["type"] = "provider";
        if (!detail.contains("message")) detail["message"] = std::string(failure.what());
        detail["kind"] = kind_name(cause.kind);
        detail["reason"] = cause.reason;
        detail["http_status"] = cause.http_status;
    } catch (const neograph::HookBoundaryBlocked& failure) {
        detail["type"] = "hook_blocked";
        detail["invocationId"] = failure.invocation_id();
        detail["state"] = std::string(neograph::to_string(failure.state()));
        if (!detail.contains("message")) detail["message"] = std::string(failure.what());
    } catch (const graph::CancelledException& failure) {
        detail["type"] = "cancelled";
        if (!detail.contains("message")) detail["message"] = std::string(failure.what());
    } catch (const std::exception& failure) {
        detail["type"] = "error";
        if (!detail.contains("message")) detail["message"] = std::string(failure.what());
    } catch (...) {
        detail["type"] = "error";
        if (!detail.contains("message")) detail["message"] = "unknown failure";
    }
}

}  // namespace

namespace neograph::wasm {

async::HostLoop& loop() {
    static async::HostLoop instance{sp::runtime::js::make_executor()};
    return instance;
}

void set_error(std::string message) { last_error = std::move(message); }

json describe_exception(const std::exception_ptr& error) {
    json detail = json::object();
    describe(error, detail, 0);
    return detail;
}

graph::NodeContext node_context_from(const json& provider) {
    sp::runtime::Options options = sp::runtime::Options::with_api_key(provider.value("api_key", ""));
    // The SDK's host seam for this provider: its executor, and the transport that sends over fetch on it.
    auto executor = sp::runtime::js::make_executor();
    auto transport = sp::runtime::js::make_fetch_transport(executor);
    std::optional<json> catalogue;
    if (provider.contains("catalogue") && !provider.at("catalogue").is_null()) {
        catalogue = provider.at("catalogue");
    }
    std::optional<json> policy_bundle;
    if (provider.contains("policy_bundle") && !provider.at("policy_bundle").is_null()) {
        policy_bundle = provider.at("policy_bundle");
    }
    std::optional<std::string> policy_bundle_sha256;
    if (provider.contains("policy_bundle_sha256") && !provider.at("policy_bundle_sha256").is_null()) {
        policy_bundle_sha256 = provider.at("policy_bundle_sha256").get<std::string>();
    }
    graph::NodeContext context;
    context.provider = neograph::llm::SchemaProvider::create(
        load_descriptor(provider.at("descriptor"),
                        catalogue ? &*catalogue : nullptr,
                        policy_bundle ? &*policy_bundle : nullptr,
                        policy_bundle_sha256 ? &*policy_bundle_sha256 : nullptr),
        std::move(options), std::move(executor), std::move(transport));
    context.model = provider.value("model", "");
    context.instructions = provider.value("instructions", "");
    if (provider.contains("max_output_tokens"))
        context.provider_controls.max_output_tokens = provider["max_output_tokens"].get<unsigned long long>();
    if (provider.contains("temperature"))
        context.provider_controls.temperature = provider["temperature"].get<double>();
    return context;
}

}  // namespace neograph::wasm

extern "C" EMSCRIPTEN_KEEPALIVE const char* ng_capabilities() {
    if (cached_capabilities.empty()) {
        json caps = json::object();
#if defined(NEOGRAPH_BUILD_SQLITE) && NEOGRAPH_BUILD_SQLITE
        caps["sqlite"] = true;
#else
        caps["sqlite"] = false;
#endif
#if defined(NEOGRAPH_WASM_JS_PROGRAMS) || defined(NEOGRAPH_JS_STORES)
        caps["programs"] = true;
#else
        caps["programs"] = false;
#endif
#ifdef NEOGRAPH_JS_STORES
        caps["jsStores"] = true;
#else
        caps["jsStores"] = false;
#endif
        cached_capabilities = caps.dump();
    }
    return cached_capabilities.c_str();
}

extern "C" EMSCRIPTEN_KEEPALIVE const char* ng_builtin_policy_bundle() {
    if (cached_builtin_bundle.empty()) {
        json out = normalize_policy_bundle(json::object());
        out["sha256"] = canonical_sha256_hex(out);
        cached_builtin_bundle = out.dump();
    }
    return cached_builtin_bundle.c_str();
}

extern "C" EMSCRIPTEN_KEEPALIVE const char* ng_policy_bundle_sha256(const char* bundle_json) {
    try {
        const auto normalized = normalize_policy_bundle(json::parse(bundle_json ? bundle_json : "{}"));
        last_bundle_sha256 = canonical_sha256_hex(normalized);
        return last_bundle_sha256.c_str();
    } catch (const std::exception& error) {
        last_error = error.what();
    } catch (...) {
        last_error = "unknown failure";
    }
    return "";
}

// The last error message of ng_compile or ng_run. Valid until the next call.
extern "C" EMSCRIPTEN_KEEPALIVE const char* ng_error() { return last_error.c_str(); }

extern "C" EMSCRIPTEN_KEEPALIVE void* ng_alloc(int size) { return ::operator new(static_cast<std::size_t>(size)); }
extern "C" EMSCRIPTEN_KEEPALIVE void ng_free(void* pointer) { ::operator delete(pointer); }

extern "C" EMSCRIPTEN_KEEPALIVE int ng_compile(const char* graph_json, const char* provider_json) {
    try {
        const auto definition = json::parse(graph_json);
        const auto provider = json::parse(provider_json);
        auto handle = std::make_shared<Compiled>();
        auto context = neograph::wasm::node_context_from(provider);
        handle->provider = context.provider;
        handle->engine = graph::GraphEngine::compile(definition, context);
        compiled.emplace(++last_handle, std::move(handle));
        return last_handle;
    } catch (const std::exception& error) {
        last_error = error.what();
    } catch (const sp::descriptor::ConfigError& error) {
        last_error = error.pointer + ": " + error.message;
    } catch (...) {
        last_error = "unknown failure";
    }
    return 0;
}

extern "C" EMSCRIPTEN_KEEPALIVE int ng_compile_v2(const char* graph_json, const char* provider_json,
                                                  const char* options_json, int cb_bundle_handle,
                                                  int js_stores_handle, int sqlite_stores_handle) {
    try {
        const auto definition = json::parse(graph_json);
        const auto provider = provider_json && *provider_json ? json::parse(provider_json) : json(nullptr);
        const auto options = options_json && *options_json ? json::parse(options_json) : json::object();

        auto handle = std::make_shared<Compiled>();
        handle->cb_lease = neograph::wasm::make_callback_bundle_lease(cb_bundle_handle);

        graph::EngineConfig cfg;
        if (!provider.is_null()) {
            cfg.node_context = neograph::wasm::node_context_from(provider);
            handle->provider = cfg.node_context.provider;
        }

        if (js_stores_handle != 0 && sqlite_stores_handle != 0) {
            throw std::invalid_argument("cannot combine sqlite_stores and JavaScript stores on one Graph");
        }
#if defined(NEOGRAPH_BUILD_SQLITE) && NEOGRAPH_BUILD_SQLITE
        if (sqlite_stores_handle != 0) {
            auto* sqlite_set = neograph::wasm::find_sqlite_stores(sqlite_stores_handle);
            if (!sqlite_set) {
                throw std::invalid_argument("no SQLite stores under id " + std::to_string(sqlite_stores_handle));
            }
            cfg.checkpoint_store = sqlite_set->checkpoints;
        }
#else
        if (sqlite_stores_handle != 0) {
            throw std::invalid_argument("this module was built without SQLite stores");
        }
#endif
#ifdef NEOGRAPH_JS_STORES
        if (js_stores_handle != 0) {
            std::shared_ptr<const void> lease(new int(js_stores_handle), [](const void* held) {
                ng_js_graph_stores_free(*static_cast<const int*>(held));
                delete static_cast<const int*>(held);
            });
            auto set = neograph::wasm::adapt_js_stores(js_stores_handle, std::move(lease));
            if (!set.checkpoints) {
                throw std::invalid_argument("supplied JS stores object has no checkpoints store");
            }
            cfg.checkpoint_store = std::move(set.checkpoints);
        }
#else
        if (js_stores_handle != 0) {
            throw std::invalid_argument("this module was built without JavaScript stores");
        }
#endif
        if (!cfg.checkpoint_store) {
            const std::string cp_mode = options.value("checkpointStore", std::string{});
            if (cp_mode == "memory" || options.value("checkpointing", false)) {
                cfg.checkpoint_store = std::make_shared<graph::InMemoryCheckpointStore>();
            }
        }
        handle->checkpoint_store = cfg.checkpoint_store;

        graph::GraphRegistry reg(graph::GraphRegistry::Fallback::BuiltinsOnly);
        if (options.contains("reducers") && options["reducers"].is_array()) {
            for (const auto& item : options["reducers"]) {
                const auto name = item.get<std::string>();
                reg.register_reducer(name, neograph::wasm::make_js_reducer(cb_bundle_handle, name, handle->cb_lease));
            }
        }
        if (options.contains("conditions") && options["conditions"].is_array()) {
            for (const auto& item : options["conditions"]) {
                const auto name = item.get<std::string>();
                reg.register_condition(name, neograph::wasm::make_js_condition(cb_bundle_handle, name, handle->cb_lease));
            }
        }
        if (options.contains("nodes") && options["nodes"].is_array()) {
            for (const auto& item : options["nodes"]) {
                const std::string type = item.is_string() ? item.get<std::string>() : item.at("name").get<std::string>();
                json config_schema = item.is_object() && item.contains("configSchema") ? item.at("configSchema") : json::object();
                json effects = item.is_object() && item.contains("declaredEffects") ? item.at("declaredEffects") : json::object();
                reg.register_type(type, neograph::wasm::make_js_node_factory(cb_bundle_handle, type, handle->cb_lease),
                                  std::move(config_schema), std::move(effects));
            }
        }

        std::vector<std::shared_ptr<neograph::Tool>> tools_vec;
        if (options.contains("tools") && options["tools"].is_array()) {
            for (const auto& spec : options["tools"]) {
                tools_vec.push_back(neograph::wasm::make_js_tool(cb_bundle_handle, spec, handle->cb_lease));
            }
        }
        if (options.value("hasToolGate", false)) {
            cfg.tool_gate = neograph::wasm::make_js_tool_gate(cb_bundle_handle, handle->cb_lease);
        }
        if (options.contains("hooks") && options["hooks"].is_array() && !options["hooks"].empty()) {
            cfg.hook_runtime = neograph::wasm::make_js_hook_runtime(cb_bundle_handle, options["hooks"], handle->cb_lease);
        }

        graph::EngineResources res;
        res.registry = reg.snapshot();
        if (!tools_vec.empty()) {
            res.tools = neograph::ToolSet(std::move(tools_vec));
        }

        handle->engine = graph::GraphEngine::build(definition, std::move(cfg), std::move(res));
        compiled.emplace(++last_handle, std::move(handle));
        return last_handle;
    } catch (const std::exception& error) {
        last_error = error.what();
    } catch (const sp::descriptor::ConfigError& error) {
        last_error = error.pointer + ": " + error.message;
    } catch (...) {
        last_error = "unknown failure";
    }
    return 0;
}

extern "C" int ng_run_v2(int handle, int run, const char* input_json, const char* options_json, int stream,
                         int timeout_ms);

extern "C" EMSCRIPTEN_KEEPALIVE int ng_run(int handle, int run, const char* input_json, int stream, int timeout_ms) {
    return ng_run_v2(handle, run, input_json, "{}", stream, timeout_ms);
}

extern "C" EMSCRIPTEN_KEEPALIVE int ng_run_v2(int handle, int run, const char* input_json, const char* options_json,
                                              int stream, int timeout_ms) {
    try {
        const auto found = compiled.find(handle);
        if (found == compiled.end()) throw std::invalid_argument("no such graph");
        if (runs.count(run)) throw std::invalid_argument("run id in use");
        auto input = json::parse(input_json && *input_json ? input_json : "{}");
        const auto opts = json::parse(options_json && *options_json ? options_json : "{}");

        const std::string thread_id = opts.contains("threadId") && opts["threadId"].is_string() && !opts["threadId"].get<std::string>().empty()
            ? opts["threadId"].get<std::string>()
            : ("run-" + std::to_string(run));
        graph::RunConfig config = run_config_from_input(std::move(input), thread_id);
        if (opts.value("resumeIfExists", false)) config.resume_if_exists = true;

        graph::RunMetadata metadata;
        const auto resolve_non_empty = [&](const char* key, const char* alt_key, const std::string& fallback) {
            if (opts.contains(key) && opts[key].is_string() && !opts[key].get<std::string>().empty()) {
                return opts[key].get<std::string>();
            }
            if (alt_key && opts.contains(alt_key) && opts[alt_key].is_string() &&
                !opts[alt_key].get<std::string>().empty()) {
                return opts[alt_key].get<std::string>();
            }
            return fallback;
        };
        metadata.owner_scope = resolve_non_empty("owner", "ownerScope", "js:graph");
        metadata.run_id = resolve_non_empty("runId", nullptr, thread_id);
        if (timeout_ms > 0) metadata.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        runs.emplace(run, Run{config.cancel_token});
        loop().spawn(drive_run(found->second, std::move(config), std::move(metadata), run, stream != 0),
                     [run, thread_id](std::exception_ptr error, graph::RunResult result) {
                         runs.erase(run);
                         ng_js_done(run, (error ? failure_json(error) : result_json(result, thread_id)).dump().c_str());
                     });
        return 0;
    } catch (const std::exception& error) {
        last_error = error.what();
    } catch (...) {
        last_error = "unknown failure";
    }
    return -1;
}

extern "C" EMSCRIPTEN_KEEPALIVE int ng_resume(int handle, int run, const char* options_json,
                                              int stream, int timeout_ms) {
    try {
        const auto found = compiled.find(handle);
        if (found == compiled.end()) throw std::invalid_argument("no such graph");
        if (runs.count(run)) throw std::invalid_argument("run id in use");
        const auto opts = json::parse(options_json && *options_json ? options_json : "{}");
        const std::string thread_id = opts.at("threadId").get<std::string>();
        const std::string checkpoint_id = opts.value("checkpointId", std::string{});
        json resume_value = opts.contains("value") ? opts.at("value") : json();

        graph::RunConfig config;
        config.thread_id = thread_id;
        config.stream_mode = graph::StreamMode::EVENTS | graph::StreamMode::TOKENS;
        config.cancel_token = std::make_shared<graph::CancelToken>();

        graph::RunMetadata metadata;
        const auto resolve_non_empty = [&](const char* key, const char* alt_key, const std::string& fallback) {
            if (opts.contains(key) && opts[key].is_string() && !opts[key].get<std::string>().empty()) {
                return opts[key].get<std::string>();
            }
            if (alt_key && opts.contains(alt_key) && opts[alt_key].is_string() &&
                !opts[alt_key].get<std::string>().empty()) {
                return opts[alt_key].get<std::string>();
            }
            return fallback;
        };
        metadata.owner_scope = resolve_non_empty("owner", "ownerScope", "js:graph");
        metadata.run_id = resolve_non_empty("runId", nullptr, thread_id);
        if (opts.contains("interruptId") && opts["interruptId"].is_string()) {
            metadata.resume_interrupt_id = opts["interruptId"].get<std::string>();
        }
        if (timeout_ms > 0) metadata.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

        runs.emplace(run, Run{config.cancel_token});
        loop().spawn(drive_resume(found->second, std::move(config), checkpoint_id, std::move(resume_value),
                                  std::move(metadata), run, stream != 0),
                     [run, thread_id](std::exception_ptr error, graph::RunResult result) {
                         runs.erase(run);
                         ng_js_done(run, (error ? failure_json(error) : result_json(result, thread_id)).dump().c_str());
                     });
        return 0;
    } catch (const std::exception& error) {
        last_error = error.what();
    } catch (...) {
        last_error = "unknown failure";
    }
    return -1;
}

extern "C" EMSCRIPTEN_KEEPALIVE int ng_graph_get_state(int handle, int call, const char* thread_id) {
    try {
        const auto found = compiled.find(handle);
        if (found == compiled.end()) throw std::invalid_argument("no such graph");
        loop().spawn(get_state_op(found->second, thread_id ? thread_id : ""),
                     [call](std::exception_ptr error, json value) {
                         const std::string text = error ? failure_json(error).dump()
                                                        : json{{"ok", true}, {"result", std::move(value)}}.dump();
                         ng_js_done(call, text.c_str());
                     });
        return 0;
    } catch (const std::exception& error) {
        last_error = error.what();
    } catch (...) {
        last_error = "unknown failure";
    }
    return -1;
}

extern "C" EMSCRIPTEN_KEEPALIVE int ng_graph_get_state_history(int handle, int call,
                                                               const char* thread_id, int limit) {
    try {
        const auto found = compiled.find(handle);
        if (found == compiled.end()) throw std::invalid_argument("no such graph");
        loop().spawn(get_state_history_op(found->second, thread_id ? thread_id : "", limit > 0 ? limit : 100),
                     [call](std::exception_ptr error, json value) {
                         const std::string text = error ? failure_json(error).dump()
                                                        : json{{"ok", true}, {"result", std::move(value)}}.dump();
                         ng_js_done(call, text.c_str());
                     });
        return 0;
    } catch (const std::exception& error) {
        last_error = error.what();
    } catch (...) {
        last_error = "unknown failure";
    }
    return -1;
}

extern "C" EMSCRIPTEN_KEEPALIVE int ng_graph_fork(int handle, int call, const char* options_json) {
    try {
        const auto found = compiled.find(handle);
        if (found == compiled.end()) throw std::invalid_argument("no such graph");
        auto opts = json::parse(options_json && *options_json ? options_json : "{}");
        loop().spawn(fork_op(found->second, std::move(opts)),
                     [call](std::exception_ptr error, json value) {
                         const std::string text = error ? failure_json(error).dump()
                                                        : json{{"ok", true}, {"result", std::move(value)}}.dump();
                         ng_js_done(call, text.c_str());
                     });
        return 0;
    } catch (const std::exception& error) {
        last_error = error.what();
    } catch (...) {
        last_error = "unknown failure";
    }
    return -1;
}

extern "C" EMSCRIPTEN_KEEPALIVE void ng_cancel(int run) {
    const auto found = runs.find(run);
    if (found == runs.end()) return;
    found->second.cancel->cancel();
    loop().wake();
}

// A run in flight keeps the graph alive until it finishes.
extern "C" EMSCRIPTEN_KEEPALIVE void ng_release(int handle) { compiled.erase(handle); }
