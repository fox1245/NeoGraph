#include <neograph/plugin.h>

#include <neograph/graph/cancel.h>
#include <neograph/graph/node.h>
#include <neograph/graph/run_context.h>
#include <neograph/graph/state.h>
#include <neograph/graph/types.h>

#include "json_tree.h"
#include "runtime_clock.h"
#include "sha256.h"
#include "text_safety.h"

#if NEOGRAPH_BUILD_THREADS
#include <neograph/async/host_loop.h>

#include "host_timer.h"
#include "loop_handoff.h"
#include "process_owned.h"

#include <asio/associated_cancellation_slot.hpp>
#include <asio/async_result.hpp>
#include <asio/bind_executor.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/post.hpp>
#include <asio/this_coro.hpp>
#include <asio/thread_pool.hpp>
#include <asio/use_awaitable.hpp>

#include <atomic>
#include <thread>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif !defined(__wasm32__) && !defined(__EMSCRIPTEN__) && !defined(__wasi__)
#include <cerrno>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace neograph {
namespace {

constexpr std::size_t kMaxPluginErrorBytes = 4096;
constexpr std::size_t kMaxDescriptorItems  = 4096;

constexpr std::size_t kMinCancellationSize =
    offsetof(neograph_plugin_cancellation_v1, is_cancel_requested) +
    sizeof(((neograph_plugin_cancellation_v1*)nullptr)->is_cancel_requested);
constexpr std::size_t kMinNodeRequestSize =
    offsetof(neograph_plugin_node_request_v1, cancellation) +
    sizeof(((neograph_plugin_node_request_v1*)nullptr)->cancellation);
constexpr std::size_t kMinNodeDescriptorSize =
    offsetof(neograph_plugin_node_descriptor_v1, destroy) +
    sizeof(((neograph_plugin_node_descriptor_v1*)nullptr)->destroy);
constexpr std::size_t kMinToolRequestSize =
    offsetof(neograph_plugin_tool_request_v1, cancellation) +
    sizeof(((neograph_plugin_tool_request_v1*)nullptr)->cancellation);
constexpr std::size_t kMinToolDescriptorSize =
    offsetof(neograph_plugin_tool_descriptor_v1, destroy) +
    sizeof(((neograph_plugin_tool_descriptor_v1*)nullptr)->destroy);
constexpr std::size_t kMinProgramControlDescriptorSize =
    offsetof(neograph_plugin_program_control_descriptor_v1, create_binding) +
    sizeof(((neograph_plugin_program_control_descriptor_v1*)nullptr)->create_binding);
constexpr std::size_t kMinPluginDescriptorSize =
    offsetof(neograph_plugin_descriptor_v1, program_control_count) +
    sizeof(((neograph_plugin_descriptor_v1*)nullptr)->program_control_count);
constexpr std::size_t kPluginDescriptorWasmHostPacksSize =
    offsetof(neograph_plugin_resources_v1, wasm_host_pack_count) +
    sizeof(((neograph_plugin_resources_v1*)nullptr)->wasm_host_pack_count);
constexpr std::size_t kMinArtifactViewSize =
    offsetof(neograph_plugin_artifact_view_v1, opaque_handle) +
    sizeof(((neograph_plugin_artifact_view_v1*)nullptr)->opaque_handle);
constexpr std::size_t kMinOwnedArtifactSize =
    offsetof(neograph_plugin_owned_artifact_v1, release) +
    sizeof(((neograph_plugin_owned_artifact_v1*)nullptr)->release);
constexpr std::size_t kMinWasmHostArenaSize =
    offsetof(neograph_plugin_wasm_host_arena_v1, adopt_artifact) +
    sizeof(((neograph_plugin_wasm_host_arena_v1*)nullptr)->adopt_artifact);
constexpr std::size_t kMinWasmHostOpRequestSize =
    offsetof(neograph_plugin_wasm_host_op_request_v1, cancellation) +
    sizeof(((neograph_plugin_wasm_host_op_request_v1*)nullptr)->cancellation);
constexpr std::size_t kMinWasmHostPackDescriptorSize =
    offsetof(neograph_plugin_wasm_host_pack_descriptor_v1, destroy) +
    sizeof(((neograph_plugin_wasm_host_pack_descriptor_v1*)nullptr)->destroy);

#if !defined(__wasm32__) && !defined(__EMSCRIPTEN__) && !defined(__wasi__)
static_assert(kMinCancellationSize == sizeof(neograph_plugin_cancellation_v1));
static_assert(kMinNodeRequestSize == sizeof(neograph_plugin_node_request_v1));
static_assert(kMinNodeDescriptorSize == sizeof(neograph_plugin_node_descriptor_v1));
static_assert(kMinToolRequestSize == sizeof(neograph_plugin_tool_request_v1));
static_assert(kMinToolDescriptorSize == sizeof(neograph_plugin_tool_descriptor_v1));
static_assert(kMinProgramControlDescriptorSize ==
              sizeof(neograph_plugin_program_control_descriptor_v1));
static_assert(kMinPluginDescriptorSize == sizeof(neograph_plugin_descriptor_v1));
static_assert(kPluginDescriptorWasmHostPacksSize == sizeof(neograph_plugin_resources_v1));
static_assert(kMinArtifactViewSize == sizeof(neograph_plugin_artifact_view_v1));
static_assert(kMinOwnedArtifactSize == sizeof(neograph_plugin_owned_artifact_v1));
static_assert(kMinWasmHostArenaSize == sizeof(neograph_plugin_wasm_host_arena_v1));
static_assert(kMinWasmHostOpRequestSize == sizeof(neograph_plugin_wasm_host_op_request_v1));
static_assert(kMinWasmHostPackDescriptorSize ==
              sizeof(neograph_plugin_wasm_host_pack_descriptor_v1));
#endif

bool is_valid_utf8_no_nul(std::string_view text) noexcept {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto b0 = static_cast<unsigned char>(text[i]);
        if (b0 == 0x00) return false;
        if (b0 <= 0x7F) {
            ++i;
            continue;
        }
        std::size_t len = 0;
        std::uint32_t cp = 0;
        if ((b0 & 0xE0) == 0xC0) {
            len = 2;
            cp = b0 & 0x1F;
            if (cp < 2) return false;  // overlong
        } else if ((b0 & 0xF0) == 0xE0) {
            len = 3;
            cp = b0 & 0x0F;
        } else if ((b0 & 0xF8) == 0xF0) {
            len = 4;
            cp = b0 & 0x07;
        } else {
            return false;
        }
        if (i + len > text.size()) return false;
        for (std::size_t k = 1; k < len; ++k) {
            const auto bk = static_cast<unsigned char>(text[i + k]);
            if ((bk & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (bk & 0x3F);
        }
        if (len == 3 && cp < 0x800) return false;
        if (cp >= 0xD800 && cp <= 0xDFFF) return false;
        if (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) return false;
        i += len;
    }
    return true;
}

std::string sanitize_error_text(std::string_view raw) {
    if (raw.empty()) return {};
    const std::size_t nul_pos = raw.find('\0');
    if (nul_pos != std::string_view::npos) {
        raw.remove_suffix(raw.size() - nul_pos);
    }
    if (raw.empty()) return {};
    const std::size_t scan_limit = std::min(raw.size(), kMaxPluginErrorBytes + 4);
    std::string       cleaned;
    cleaned.reserve(scan_limit);
    for (std::size_t i = 0; i < scan_limit; ++i) {
        const auto ch = static_cast<unsigned char>(raw[i]);
        if (ch == '\n' || ch == '\r' || ch == '\t') {
            cleaned.push_back(' ');
        } else if (ch == 0x7F) {
            cleaned.push_back('?');
        } else {
            cleaned.push_back(static_cast<char>(ch));
        }
    }
    return detail::sanitize_untrusted_text(cleaned, kMaxPluginErrorBytes,
                                           detail::InvalidUtf8Policy::Replace);
}

std::string decode_span_utf8(const neograph_plugin_byte_span_v1& span,
                             const char*                         field_name,
                             bool                                allow_empty) {
    if (span.size == 0) {
        if (span.data != nullptr) {
            throw std::runtime_error(std::string(field_name) +
                                     " has zero size with non-null data pointer");
        }
        if (!allow_empty) {
            throw std::runtime_error(std::string(field_name) + " must not be empty");
        }
        return {};
    }
    if (!span.data) {
        throw std::runtime_error(std::string(field_name) + " has null data pointer");
    }
    std::string value(reinterpret_cast<const char*>(span.data), span.size);
    if (!is_valid_utf8_no_nul(value)) {
        throw std::runtime_error(std::string(field_name) + " is not valid UTF-8");
    }
    return value;
}

bool valid_owned_bytes(const neograph_plugin_owned_bytes_v1& value) noexcept {
    if (value.size == 0) {
        return value.data == nullptr && value.release_userdata == nullptr &&
               value.release == nullptr;
    }
    return value.data != nullptr && value.release != nullptr;
}

class OwnedBytesGuard final {
public:
    explicit OwnedBytesGuard(neograph_plugin_owned_bytes_v1& value) noexcept : value_(value) {}
    OwnedBytesGuard(const OwnedBytesGuard&)            = delete;
    OwnedBytesGuard& operator=(const OwnedBytesGuard&) = delete;

    ~OwnedBytesGuard() noexcept {
        if (released_) return;
        released_ = true;
        if (!value_.data || !value_.release) return;
        try {
            value_.release(value_.release_userdata, value_.data, value_.size);
        } catch (...) {
            // C ABI release hooks must never throw.
        }
    }

    std::string copy_and_release(std::size_t max_bytes, const char* subject) {
        if (!valid_owned_bytes(value_)) {
            release_now();
            throw std::runtime_error(std::string(subject) + " returned malformed owned byte buffer");
        }
        if (value_.size > max_bytes) {
            release_now();
            throw std::runtime_error(std::string(subject) + " output exceeds max_output_bytes");
        }
        std::string out;
        if (value_.size > 0) {
            out.assign(reinterpret_cast<const char*>(value_.data), value_.size);
        }
        release_now();
        return out;
    }

    std::string copy_best_effort_error(std::size_t max_bytes) noexcept {
        if (!valid_owned_bytes(value_)) {
            release_now();
            return "plugin returned malformed error buffer";
        }
        std::string text;
        try {
            const std::size_t bounded = std::min(value_.size, std::min(max_bytes, kMaxPluginErrorBytes));
            if (bounded > 0) {
                text = sanitize_error_text(
                    std::string_view(reinterpret_cast<const char*>(value_.data), bounded));
            }
        } catch (...) {
            text.clear();
        }
        release_now();
        return text;
    }

private:
    void release_now() noexcept {
        if (released_) return;
        released_ = true;
        if (!value_.data || !value_.release) return;
        try {
            value_.release(value_.release_userdata, value_.data, value_.size);
        } catch (...) {
        }
    }

    neograph_plugin_owned_bytes_v1& value_;
    bool                            released_ = false;
};

neograph_plugin_byte_span_v1 to_span(std::string_view text) noexcept {
    if (text.empty()) return {nullptr, 0};
    return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

std::string normalize_sha256_hex(std::string_view raw) {
    if (raw.empty()) return {};
    constexpr std::string_view kPrefix = "sha256:";
    if (raw.size() > kPrefix.size()) {
        bool match_prefix = true;
        for (std::size_t i = 0; i < kPrefix.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(raw[i])) != kPrefix[i]) {
                match_prefix = false;
                break;
            }
        }
        if (match_prefix) raw.remove_prefix(kPrefix.size());
    }
    if (raw.size() != detail::SHA256_DIGEST_BYTES * 2) {
        throw std::invalid_argument(
            "expected_sha256 must be 64 hexadecimal characters (with optional 'sha256:' prefix)");
    }
    std::string normalized;
    normalized.reserve(raw.size());
    for (char ch : raw) {
        const auto uch = static_cast<unsigned char>(ch);
        if (!std::isxdigit(uch)) {
            throw std::invalid_argument("expected_sha256 contains non-hexadecimal characters");
        }
        normalized.push_back(static_cast<char>(std::tolower(uch)));
    }
    return normalized;
}

std::string hex_encode_digest(const std::array<std::uint8_t, detail::SHA256_DIGEST_BYTES>& digest) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string           out;
    out.resize(digest.size() * 2);
    for (std::size_t i = 0; i < digest.size(); ++i) {
        out[i * 2]     = kHex[(digest[i] >> 4) & 0x0F];
        out[i * 2 + 1] = kHex[digest[i] & 0x0F];
    }
    return out;
}

bool constant_time_equal(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.size() != rhs.size()) return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        diff |= static_cast<unsigned char>(lhs[i] ^ rhs[i]);
    }
    return diff == 0;
}

std::string path_to_utf8(const std::filesystem::path& path) {
    const std::u8string u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

json parse_json_strict_plugin(std::string_view text, const char* subject) {
    try {
        return detail::JsonTree::parse_checked(text, json::max_parse_depth,
                                               /*check_duplicates=*/true);
    } catch (const std::exception& err) {
        throw std::runtime_error(std::string(subject) + " returned invalid JSON: " + err.what());
    }
}

void validate_effects_object(const json& effects, std::string_view type_name) {
    if (!effects.is_object()) {
        throw std::runtime_error("Plugin node '" + std::string(type_name) +
                                 "' effects_json must be a JSON object or null");
    }
    for (const auto& [key, val] : effects.items()) {
        if (key != "reads" && key != "writes" && key != "exports" && key != "control") {
            throw std::runtime_error("Plugin node '" + std::string(type_name) +
                                     "' effects_json contains unsupported key: " + key);
        }
        if (!val.is_array()) {
            throw std::runtime_error("Plugin node '" + std::string(type_name) + "' effects_json." +
                                     key + " must be an array of strings");
        }
        for (const auto& item : val) {
            if (!item.is_string()) {
                throw std::runtime_error("Plugin node '" + std::string(type_name) +
                                         "' effects_json." + key +
                                         " entries must be non-empty strings");
            }
            const std::string entry = item.get<std::string>();
            if (entry.empty()) {
                throw std::runtime_error("Plugin node '" + std::string(type_name) +
                                         "' effects_json." + key +
                                         " entries must be non-empty strings");
            }
            if (key == "control" && entry != "goto" && entry != "send") {
                throw std::runtime_error("Plugin node '" + std::string(type_name) +
                                         "' effects_json.control contains unsupported value: " +
                                         entry);
            }
        }
    }
}

json build_node_state_json(const graph::GraphState& state) {
    json snapshot = json::object();
    for (const auto& channel : state.channel_names()) {
        snapshot[channel] = state.get(channel);
    }
    return snapshot;
}

json build_node_context_json(const std::string& node_name, const graph::NodeInput& in) {
    json ctx = {
        {"node_name", node_name},
        {"thread_id", in.ctx.thread_id},
        {"run_id", in.ctx.run_id},
        {"trace_id", in.ctx.trace_id},
        {"step", in.ctx.step},
        {"stream_mode", static_cast<std::uint8_t>(in.ctx.stream_mode)},
        {"global_version", in.state.global_version()},
        {"resume_value", in.ctx.resume_value ? *in.ctx.resume_value : json(nullptr)},
        {"resume_interrupt_id", in.ctx.resume_interrupt_id},
    };
    if (in.ctx.deadline) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   *in.ctx.deadline - async::RuntimeClock::now())
                                   .count();
        ctx["deadline_remaining_ms"] = std::max<std::int64_t>(0, remaining);
    }
    return ctx;
}

struct CancellationBridge {
    std::shared_ptr<graph::CancelToken> run_token;
    std::shared_ptr<graph::CancelToken> budget_token;
    neograph_plugin_cancellation_v1     view{};

    static int32_t check_cancel(void* userdata) noexcept {
        if (!userdata) return 0;
        const auto* self = static_cast<const CancellationBridge*>(userdata);
        if (self->run_token && self->run_token->is_cancelled()) return 1;
        if (self->budget_token && self->budget_token->is_cancelled()) return 1;
        return 0;
    }

    void bind() noexcept {
        view.abi_version         = NEOGRAPH_PLUGIN_ABI_V1;
        view.struct_size         = sizeof(neograph_plugin_cancellation_v1);
        view.userdata            = this;
        view.is_cancel_requested = &CancellationBridge::check_cancel;
    }

    bool cancelled_now() const noexcept { return check_cancel(const_cast<CancellationBridge*>(this)) != 0; }
};

graph::ChannelWrite parse_channel_write(const json& item, const char* context_label) {
    if (!item.is_object()) {
        throw std::runtime_error(std::string(context_label) + " write entry must be a JSON object");
    }
    for (const auto& [key, _] : item.items()) {
        if (key != "channel" && key != "value" && key != "mode") {
            throw std::runtime_error(std::string(context_label) +
                                     " write entry contains unsupported key: " + key);
        }
    }
    if (!item.contains("channel") || !item.at("channel").is_string()) {
        throw std::runtime_error(std::string(context_label) +
                                 " write entry requires a non-empty 'channel' string");
    }
    graph::ChannelWrite write;
    write.channel = item.at("channel").get<std::string>();
    if (write.channel.empty()) {
        throw std::runtime_error(std::string(context_label) +
                                 " write entry requires a non-empty 'channel' string");
    }
    write.value   = item.contains("value") ? item.at("value") : json(nullptr);
    if (item.contains("mode")) {
        if (!item.at("mode").is_string()) {
            throw std::runtime_error(std::string(context_label) +
                                     " write entry 'mode' must be a string");
        }
        const std::string mode = item.at("mode").get<std::string>();
        if (mode == "reduce") {
            write.mode = graph::ChannelWrite::Mode::Reduce;
        } else if (mode == "overwrite") {
            write.mode = graph::ChannelWrite::Mode::Overwrite;
        } else {
            throw std::runtime_error(std::string(context_label) +
                                     " write entry has unsupported mode: " + mode);
        }
    }
    return write;
}

graph::NodeOutput parse_node_response(std::string_view raw, std::string_view type_name) {
    graph::NodeOutput out;
    if (raw.empty()) return out;
    const json doc = parse_json_strict_plugin(raw, "Native plugin node");
    if (doc.is_null()) return out;
    if (!doc.is_object()) {
        throw std::runtime_error("Native plugin node '" + std::string(type_name) +
                                 "' response must be a JSON object");
    }
    for (const auto& [key, _] : doc.items()) {
        if (key != "writes" && key != "command" && key != "sends") {
            throw std::runtime_error("Native plugin node '" + std::string(type_name) +
                                     "' response contains unsupported key: " + key);
        }
    }
    if (doc.contains("writes")) {
        const auto& writes = doc.at("writes");
        if (!writes.is_array()) {
            throw std::runtime_error("Native plugin node response 'writes' must be an array");
        }
        out.writes.reserve(writes.size());
        for (const auto& item : writes) {
            out.writes.push_back(parse_channel_write(item, "Native plugin node"));
        }
    }
    if (doc.contains("command") && !doc.at("command").is_null()) {
        const auto& cmd_json = doc.at("command");
        if (!cmd_json.is_object()) {
            throw std::runtime_error("Native plugin node response 'command' must be an object");
        }
        for (const auto& [key, _] : cmd_json.items()) {
            if (key != "goto" && key != "updates") {
                throw std::runtime_error("Native plugin node command contains unsupported key: " +
                                         key);
            }
        }
        if (!cmd_json.contains("goto") || !cmd_json.at("goto").is_string()) {
            throw std::runtime_error(
                "Native plugin node response 'command.goto' must be a non-empty string");
        }
        graph::Command cmd;
        cmd.goto_node = cmd_json.at("goto").get<std::string>();
        if (cmd.goto_node.empty()) {
            throw std::runtime_error(
                "Native plugin node response 'command.goto' must be a non-empty string");
        }
        if (cmd_json.contains("updates")) {
            const auto& updates = cmd_json.at("updates");
            if (!updates.is_array()) {
                throw std::runtime_error(
                    "Native plugin node response 'command.updates' must be an array");
            }
            cmd.updates.reserve(updates.size());
            for (const auto& item : updates) {
                cmd.updates.push_back(parse_channel_write(item, "Native plugin node command"));
            }
        }
        out.command = std::move(cmd);
    }
    if (doc.contains("sends")) {
        const auto& sends = doc.at("sends");
        if (!sends.is_array()) {
            throw std::runtime_error("Native plugin node response 'sends' must be an array");
        }
        out.sends.reserve(sends.size());
        for (const auto& item : sends) {
            if (!item.is_object()) {
                throw std::runtime_error("Native plugin node send entry must be an object");
            }
            for (const auto& [key, _] : item.items()) {
                if (key != "target" && key != "input") {
                    throw std::runtime_error("Native plugin node send entry contains unsupported key: " +
                                             key);
                }
            }
            if (!item.contains("target") || !item.at("target").is_string()) {
                throw std::runtime_error(
                    "Native plugin node send entry requires non-empty 'target'");
            }
            graph::Send send;
            send.target_node = item.at("target").get<std::string>();
            if (send.target_node.empty()) {
                throw std::runtime_error(
                    "Native plugin node send entry requires non-empty 'target'");
            }
            if (item.contains("input")) {
                if (!item.at("input").is_object()) {
                    throw std::runtime_error(
                        "Native plugin node send entry 'input' must be a JSON object");
                }
                send.input = item.at("input");
            } else {
                send.input = json::object();
            }
            out.sends.push_back(std::move(send));
        }
    }
    return out;
}

std::optional<json> try_parse_json(std::string_view text) noexcept {
    try {
        return detail::JsonTree::parse_checked(text, json::max_parse_depth,
                                               /*check_duplicates=*/true);
    } catch (...) {
        return std::nullopt;
    }
}

[[noreturn]] void throw_plugin_node_error(std::int32_t     rc,
                                          std::string_view err_text,
                                          std::string_view type_name) {
    if (rc == NEOGRAPH_PLUGIN_ERR_CANCELLED) {
        throw graph::CancelledException(
            err_text.empty() ? "cancelled by native plugin" : std::string(err_text));
    }
    if (rc == NEOGRAPH_PLUGIN_ERR_INTERRUPT) {
        std::string reason = "native plugin interrupt";
        json        value;
        if (!err_text.empty()) {
            if (err_text.front() == '{') {
                if (const auto doc = try_parse_json(err_text); doc && doc->is_object()) {
                    if (doc->contains("reason") && doc->at("reason").is_string()) {
                        reason = doc->at("reason").get<std::string>();
                    }
                    if (doc->contains("value")) {
                        value = doc->at("value");
                    }
                } else {
                    reason = std::string(err_text);
                }
            } else {
                reason = std::string(err_text);
            }
        }
        if (value.is_null()) throw graph::NodeInterrupt(reason);
        throw graph::NodeInterrupt(reason, std::move(value));
    }
    if (rc == NEOGRAPH_PLUGIN_ERR_AUTHOR_FAILURE) {
        const auto  doc = try_parse_json(err_text);
        std::string code;
        if (doc && doc->is_object() && doc->contains("code") && doc->at("code").is_string()) {
            code = doc->at("code").get<std::string>();
        }
        if (code.empty() || !graph::is_author_failure_code(code)) {
            throw std::runtime_error("Native plugin node '" + std::string(type_name) +
                                     "' reported invalid author failure payload");
        }
        std::string         public_message;
        std::optional<bool> retryable;
        if (doc->contains("public_message") && doc->at("public_message").is_string()) {
            public_message = doc->at("public_message").get<std::string>();
        }
        if (doc->contains("retryable") && doc->at("retryable").is_boolean()) {
            retryable = doc->at("retryable").get<bool>();
        }
        throw graph::NodeFailureError(std::move(code), std::move(public_message), retryable);
    }
    std::string msg = "Native plugin node '" + std::string(type_name) + "' failed (status=" +
                      std::to_string(rc) + ")";
    if (!err_text.empty()) {
        msg += ": ";
        msg.append(err_text);
    }
    throw std::runtime_error(msg);
}

#if NEOGRAPH_BUILD_THREADS
std::atomic_bool& plugin_pool_closed() noexcept {
    static std::atomic_bool closed{false};
    return closed;
}

detail::ProcessOwned<asio::thread_pool>& plugin_worker_pool_owner() {
    static auto* const holder = new detail::ProcessOwned<asio::thread_pool>();
    return *holder;
}

asio::thread_pool& plugin_worker_pool() {
    return plugin_worker_pool_owner().get([] {
        std::size_t threads = 0;
        if (const char* env = std::getenv("NEOGRAPH_PLUGIN_THREADS")) {
            char*      end = nullptr;
            const long val = std::strtol(env, &end, 10);
            if (end != env && val > 0 && val <= 1024) {
                threads = static_cast<std::size_t>(val);
            }
        }
        if (threads == 0) {
            const auto hw = std::thread::hardware_concurrency();
            threads       = std::max<std::size_t>(4, std::min<std::size_t>(hw == 0 ? 4 : hw, 32));
        }
        return std::make_unique<asio::thread_pool>(threads);
    });
}
#endif

void* open_native_library(const std::filesystem::path& canonical_path) {
#if defined(_WIN32)
    HMODULE handle = LoadLibraryExW(
        canonical_path.wstring().c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!handle) {
        const DWORD err = GetLastError();
        throw std::runtime_error("Failed to load native plugin '" + path_to_utf8(canonical_path) +
                                 "' (Win32 error=" + std::to_string(err) + ")");
    }
    return static_cast<void*>(handle);
#elif !defined(__wasm32__) && !defined(__EMSCRIPTEN__) && !defined(__wasi__)
    (void)dlerror();
    void* handle = dlopen(canonical_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char* err = dlerror();
        throw std::runtime_error("Failed to load native plugin '" + path_to_utf8(canonical_path) +
                                 "': " + (err ? err : "unknown dlopen failure"));
    }
    return handle;
#else
    (void)canonical_path;
    throw NativePluginUnavailable();
#endif
}

void* resolve_native_symbol(void* handle, const std::string& symbol, bool optional = false);
void  close_native_library(void* handle) noexcept;

void* verify_and_open_native_library(const std::filesystem::path& canonical,
                                     std::string_view             expected_hex,
                                     std::string&                 out_hex,
                                     std::string&                 out_digest) {
#if defined(_WIN32)
    struct WinHandleGuard {
        HANDLE handle = INVALID_HANDLE_VALUE;
        ~WinHandleGuard() noexcept {
            if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
                CloseHandle(handle);
            }
        }
    };
    WinHandleGuard file{CreateFileW(canonical.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.handle == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        throw std::runtime_error("Native plugin path cannot be opened for hashing '" +
                                 path_to_utf8(canonical) + "' (Win32 error=" +
                                 std::to_string(err) + ")");
    }
    BY_HANDLE_FILE_INFORMATION file_info{};
    if (!GetFileInformationByHandle(file.handle, &file_info) ||
        GetFileType(file.handle) != FILE_TYPE_DISK ||
        (file_info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        throw std::runtime_error("Native plugin path is not a regular file: " +
                                 path_to_utf8(canonical));
    }

    detail::Sha256Stream                  stream;
    std::array<unsigned char, 64u * 1024u> buffer{};
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(file.handle, buffer.data(), static_cast<DWORD>(buffer.size()), &got,
                      nullptr)) {
            const DWORD err = GetLastError();
            throw std::runtime_error("I/O error while reading native plugin file '" +
                                     path_to_utf8(canonical) + "' (Win32 error=" +
                                     std::to_string(err) + ")");
        }
        if (got == 0) break;
        stream.update(
            std::string_view(reinterpret_cast<const char*>(buffer.data()), static_cast<std::size_t>(got)));
    }
    out_hex    = hex_encode_digest(stream.finish());
    out_digest = "sha256:" + out_hex;
    if (!expected_hex.empty() && !constant_time_equal(out_hex, expected_hex)) {
        throw std::runtime_error("SHA-256 verification failed for native plugin '" +
                                 path_to_utf8(canonical) + "': expected sha256:" +
                                 std::string(expected_hex) + ", got " + out_digest);
    }
    // Keep the FILE_SHARE_READ handle open across LoadLibraryExW to prevent modification/swap.
    return open_native_library(canonical);
#elif !defined(__wasm32__) && !defined(__EMSCRIPTEN__) && !defined(__wasi__)
    struct FdGuard {
        int fd = -1;
        ~FdGuard() noexcept {
            if (fd >= 0) ::close(fd);
        }
    };
    FdGuard file{::open(canonical.c_str(), O_RDONLY | O_CLOEXEC)};
    if (file.fd < 0) {
        throw std::runtime_error("Cannot open native plugin file for hashing: " +
                                 path_to_utf8(canonical));
    }
    struct stat pre{};
    if (::fstat(file.fd, &pre) != 0 || !S_ISREG(pre.st_mode)) {
        throw std::runtime_error("Native plugin path is not a regular file: " +
                                 path_to_utf8(canonical));
    }
    detail::Sha256Stream           stream;
    std::array<char, 64u * 1024u>  buffer{};
    for (;;) {
        const ssize_t got = ::read(file.fd, buffer.data(), buffer.size());
        if (got == 0) break;
        if (got < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("I/O error while reading native plugin file: " +
                                     path_to_utf8(canonical));
        }
        stream.update(std::string_view(buffer.data(), static_cast<std::size_t>(got)));
    }
    out_hex    = hex_encode_digest(stream.finish());
    out_digest = "sha256:" + out_hex;
    if (!expected_hex.empty() && !constant_time_equal(out_hex, expected_hex)) {
        throw std::runtime_error("SHA-256 verification failed for native plugin '" +
                                 path_to_utf8(canonical) + "': expected sha256:" +
                                 std::string(expected_hex) + ", got " + out_digest);
    }
    void*       handle = open_native_library(canonical);
    struct stat post{};
    bool        same_file = false;
    if (::stat(canonical.c_str(), &post) == 0 && S_ISREG(post.st_mode)) {
#if defined(__APPLE__)
        const bool same_mtime = post.st_mtimespec.tv_sec == pre.st_mtimespec.tv_sec &&
                                post.st_mtimespec.tv_nsec == pre.st_mtimespec.tv_nsec;
        const bool same_ctime = post.st_ctimespec.tv_sec == pre.st_ctimespec.tv_sec &&
                                post.st_ctimespec.tv_nsec == pre.st_ctimespec.tv_nsec;
#else
        const bool same_mtime = post.st_mtim.tv_sec == pre.st_mtim.tv_sec &&
                                post.st_mtim.tv_nsec == pre.st_mtim.tv_nsec;
        const bool same_ctime = post.st_ctim.tv_sec == pre.st_ctim.tv_sec &&
                                post.st_ctim.tv_nsec == pre.st_ctim.tv_nsec;
#endif
        same_file = post.st_dev == pre.st_dev && post.st_ino == pre.st_ino &&
                    post.st_size == pre.st_size && same_mtime && same_ctime;
    }
    if (!same_file) {
        close_native_library(handle);
        throw std::runtime_error(
            "Native plugin file changed on disk during verification/load: " +
            path_to_utf8(canonical));
    }
    return handle;
#else
    (void)canonical;
    (void)expected_hex;
    (void)out_hex;
    (void)out_digest;
    throw NativePluginUnavailable();
#endif
}

void* resolve_native_symbol(void* handle, const std::string& symbol, bool optional) {
#if defined(_WIN32)
    FARPROC proc = GetProcAddress(static_cast<HMODULE>(handle), symbol.c_str());
    if (!proc) {
        if (optional) return nullptr;
        const DWORD err = GetLastError();
        throw std::runtime_error("Native plugin is missing required symbol '" + symbol +
                                 "' (Win32 error=" + std::to_string(err) + ")");
    }
    return reinterpret_cast<void*>(proc);
#elif !defined(__wasm32__) && !defined(__EMSCRIPTEN__) && !defined(__wasi__)
    (void)dlerror();
    void*       sym = dlsym(handle, symbol.c_str());
    const char* err = dlerror();
    if (!sym || err != nullptr) {
        if (optional) return nullptr;
        throw std::runtime_error("Native plugin is missing required symbol '" + symbol + "': " +
                                 (err ? err : "null symbol"));
    }
    return sym;
#else
    (void)handle;
    (void)symbol;
    (void)optional;
    throw NativePluginUnavailable();
#endif
}

void close_native_library(void* handle) noexcept {
    if (!handle) return;
#if defined(_WIN32)
    FreeLibrary(static_cast<HMODULE>(handle));
#elif !defined(__wasm32__) && !defined(__EMSCRIPTEN__) && !defined(__wasi__)
    (void)dlclose(handle);
#endif
}

struct NodeEntryRecord {
    std::string                    type_name;
    json                           config_schema;
    json                           effects;
    bool                           inline_execution = false;
    void*                          factory_userdata = nullptr;
    neograph_plugin_node_create_v1 create           = nullptr;
    neograph_plugin_node_run_v1    run              = nullptr;
    neograph_plugin_node_destroy_v1 destroy         = nullptr;
};

struct ToolEntryRecord {
    std::string                     name;
    std::string                     description;
    json                            parameters_schema;
    std::optional<bool>             strict;
    void*                           userdata = nullptr;
    neograph_plugin_tool_execute_v1 execute  = nullptr;
    neograph_plugin_tool_destroy_v1 destroy  = nullptr;
};

struct ProgramControlEntryRecord {
    std::string                                name;
    void*                                      userdata       = nullptr;
    neograph_plugin_program_control_create_v1  create_binding = nullptr;
};

struct WasmHostPackEntryRecord {
    std::string                                pack_name;
    std::string                                capability_name;
    void*                                      userdata  = nullptr;
    neograph_plugin_wasm_host_op_invoke_v1     invoke_op = nullptr;
    neograph_plugin_wasm_host_pack_destroy_v1  destroy   = nullptr;
};

}  // namespace

namespace detail {

struct LoadedPluginModule {
    void*                                  library_handle  = nullptr;
    bool                                   unload_on_destroy = true;
    void*                                  plugin_userdata = nullptr;
    neograph_plugin_destroy_v1             plugin_destroy  = nullptr;
    std::size_t                            max_input_bytes = 0;
    std::size_t                            max_output_bytes = 0;
    NativePluginInfo                       info;
    NativePluginResources                  resources;
    std::vector<NodeEntryRecord>           nodes;
    std::vector<ToolEntryRecord>           tools;
    std::vector<ProgramControlEntryRecord> program_controls;
    std::vector<WasmHostPackEntryRecord>   wasm_host_packs;

    ~LoadedPluginModule() noexcept {
        for (const auto& tool : tools) {
            if (!tool.destroy) continue;
            try {
                tool.destroy(tool.userdata);
            } catch (...) {
            }
        }
        for (const auto& pack : wasm_host_packs) {
            if (!pack.destroy) continue;
            try {
                pack.destroy(pack.userdata);
            } catch (...) {
            }
        }
        if (plugin_destroy) {
            try {
                plugin_destroy(plugin_userdata);
            } catch (...) {
            }
        }
        if (unload_on_destroy && library_handle) {
            close_native_library(library_handle);
        }
        library_handle = nullptr;
    }
};

void quiesce_plugin_worker_pool() noexcept {
#if NEOGRAPH_BUILD_THREADS
    plugin_pool_closed().store(true, std::memory_order_release);
    if (auto* pool = plugin_worker_pool_owner().current()) {
        try {
            pool->stop();
            pool->join();
        } catch (...) {
        }
    }
#endif
}

}  // namespace detail

namespace {

struct NativePluginNodeInstance {
    std::shared_ptr<detail::LoadedPluginModule> module;
    NodeEntryRecord                             entry;
    void*                                       instance_userdata = nullptr;

    ~NativePluginNodeInstance() noexcept {
        if (entry.destroy) {
            try {
                entry.destroy(instance_userdata);
            } catch (...) {
            }
        }
        instance_userdata = nullptr;
    }
};

graph::NodeOutput invoke_node_instance_sync(NativePluginNodeInstance&           instance,
                                            const std::string&                  node_name,
                                            const std::string&                  state_bytes,
                                            const std::string&                  context_bytes,
                                            std::shared_ptr<graph::CancelToken> cancel_token,
                                            std::shared_ptr<graph::CancelToken> budget_token) {
    CancellationBridge cancel_bridge{std::move(cancel_token), std::move(budget_token), {}};
    cancel_bridge.bind();
    if (cancel_bridge.cancelled_now()) {
        throw graph::CancelledException();
    }

    const neograph_plugin_node_request_v1 req{
        NEOGRAPH_PLUGIN_ABI_V1,
        sizeof(neograph_plugin_node_request_v1),
        to_span(node_name),
        to_span(state_bytes),
        to_span(context_bytes),
        &cancel_bridge.view,
    };
    neograph_plugin_owned_bytes_v1 resp_bytes{};
    neograph_plugin_owned_bytes_v1 err_bytes{};
    OwnedBytesGuard                resp_guard(resp_bytes);
    OwnedBytesGuard                err_guard(err_bytes);

    std::int32_t rc = NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    try {
        rc = instance.entry.run(instance.instance_userdata, &req, &resp_bytes, &err_bytes);
    } catch (const std::exception& err) {
        throw std::runtime_error("Native plugin node '" + instance.entry.type_name +
                                 "' threw across C ABI boundary: " + err.what());
    } catch (...) {
        throw std::runtime_error("Native plugin node '" + instance.entry.type_name +
                                 "' threw unknown exception across C ABI boundary");
    }

    const std::size_t max_out = instance.module->max_output_bytes;
    if (rc != NEOGRAPH_PLUGIN_OK) {
        if (rc == NEOGRAPH_PLUGIN_ERR_INTERRUPT || rc == NEOGRAPH_PLUGIN_ERR_AUTHOR_FAILURE) {
            const std::string err_text =
                err_guard.copy_and_release(max_out, "Native plugin node error");
            if (!is_valid_utf8_no_nul(err_text)) {
                throw std::runtime_error("Native plugin node '" + instance.entry.type_name +
                                         "' error payload is not valid UTF-8");
            }
            throw_plugin_node_error(rc, err_text, instance.entry.type_name);
        }
        const std::string err_text = err_guard.copy_best_effort_error(max_out);
        throw_plugin_node_error(rc, err_text, instance.entry.type_name);
    }
    const std::string response_str = resp_guard.copy_and_release(max_out, "Native plugin node");
    return parse_node_response(response_str, instance.entry.type_name);
}

class NativePluginNode final : public graph::GraphNode {
public:
    NativePluginNode(std::string name, std::shared_ptr<NativePluginNodeInstance> instance)
        : name_(std::move(name)), instance_(std::move(instance)) {}

    std::string get_name() const override { return name_; }

    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        if (in.ctx.cancel_token && in.ctx.cancel_token->is_cancelled()) {
            throw graph::CancelledException();
        }
        if (in.ctx.budget_cancel_token && in.ctx.budget_cancel_token->is_cancelled()) {
            throw graph::CancelledException();
        }

        const std::string state_bytes = build_node_state_json(in.state).dump();
        const std::string context_bytes = build_node_context_json(name_, in).dump();
        const std::size_t max_input     = instance_->module->max_input_bytes;
        if (state_bytes.size() > max_input || context_bytes.size() > max_input - state_bytes.size()) {
            throw std::invalid_argument("Native plugin node '" + instance_->entry.type_name +
                                        "' input exceeds max_input_bytes");
        }

#if NEOGRAPH_BUILD_THREADS
        if (!instance_->entry.inline_execution &&
            !plugin_pool_closed().load(std::memory_order_acquire)) {
            struct AsyncResult {
                graph::NodeOutput  output;
                std::exception_ptr error;
            };

            auto instance         = instance_;
            auto node_name        = name_;
            auto effective_cancel = in.ctx.cancel_token ? in.ctx.cancel_token->fork()
                                                        : std::make_shared<graph::CancelToken>();
            auto budget_tok       = in.ctx.budget_cancel_token;
            const auto caller_executor = co_await asio::this_coro::executor;
            auto completion_token = asio::bind_executor(caller_executor, asio::use_awaitable);

            if (async::is_host_pumped(caller_executor)) {
                auto slot = std::make_shared<AsyncResult>();
                auto res  = co_await asio::async_initiate<decltype(completion_token), void(AsyncResult)>(
                    [instance = std::move(instance), node_name = std::move(node_name),
                     state_bytes, context_bytes, effective_cancel = std::move(effective_cancel),
                     budget_tok = std::move(budget_tok), caller_executor, slot](auto handler) mutable {
                        auto cslot = asio::get_associated_cancellation_slot(handler);
                        if (cslot.is_connected()) {
                            cslot.assign([cancel = effective_cancel](asio::cancellation_type) noexcept {
                                if (cancel) cancel->cancel();
                            });
                        }
                        auto handoff = async::detail::LoopHandoff::open(
                            caller_executor, [handler = std::move(handler), slot]() mutable {
                                handler(std::move(*slot));
                            });
                        asio::post(
                            plugin_worker_pool().get_executor(),
                            [instance = std::move(instance), node_name = std::move(node_name),
                             state_bytes = std::move(state_bytes),
                             context_bytes = std::move(context_bytes),
                             effective_cancel = std::move(effective_cancel),
                             budget_tok = std::move(budget_tok), slot,
                             handoff = std::move(handoff)]() mutable {
                                try {
                                    slot->output = invoke_node_instance_sync(
                                        *instance, node_name, state_bytes, context_bytes,
                                        std::move(effective_cancel), std::move(budget_tok));
                                } catch (...) {
                                    slot->error = std::current_exception();
                                }
                                handoff->finish();
                            });
                    },
                    completion_token);
                if (res.error) std::rethrow_exception(res.error);
                co_return std::move(res.output);
            }

            auto res = co_await asio::async_initiate<decltype(completion_token), void(AsyncResult)>(
                [instance = std::move(instance), node_name = std::move(node_name), state_bytes,
                 context_bytes, effective_cancel = std::move(effective_cancel),
                 budget_tok = std::move(budget_tok), caller_executor](auto handler) mutable {
                    auto cslot = asio::get_associated_cancellation_slot(handler);
                    if (cslot.is_connected()) {
                        cslot.assign([cancel = effective_cancel](asio::cancellation_type) noexcept {
                            if (cancel) cancel->cancel();
                        });
                    }
                    const auto completion_executor = caller_executor;
                    auto       work                = asio::make_work_guard(completion_executor);
                    asio::post(
                        plugin_worker_pool().get_executor(),
                        [instance = std::move(instance), node_name = std::move(node_name),
                         state_bytes = std::move(state_bytes),
                         context_bytes = std::move(context_bytes),
                         effective_cancel = std::move(effective_cancel),
                         budget_tok = std::move(budget_tok), completion = std::move(handler),
                         completion_executor, work = std::move(work)]() mutable {
                            AsyncResult out;
                            try {
                                out.output = invoke_node_instance_sync(
                                    *instance, node_name, state_bytes, context_bytes,
                                    std::move(effective_cancel), std::move(budget_tok));
                            } catch (...) {
                                out.error = std::current_exception();
                            }
                            asio::post(completion_executor,
                                       [completion = std::move(completion),
                                        out = std::move(out)]() mutable {
                                           completion(std::move(out));
                                       });
                        });
                },
                completion_token);

            if (res.error) std::rethrow_exception(res.error);
            co_return std::move(res.output);
        }
#endif
        co_return invoke_node_instance_sync(
            *instance_, name_, state_bytes, context_bytes, in.ctx.cancel_token,
            in.ctx.budget_cancel_token);
    }

private:
    std::string                              name_;
    std::shared_ptr<NativePluginNodeInstance> instance_;
};

graph::NodeFactoryFn make_node_factory(std::shared_ptr<detail::LoadedPluginModule> module,
                                       NodeEntryRecord                             entry) {
    return [module = std::move(module), entry = std::move(entry)](
               const std::string& name,
               const json&        config,
               const graph::NodeContext&) -> std::unique_ptr<graph::GraphNode> {
        const std::string config_bytes = (config.is_null() ? json::object() : config).dump();
        if (config_bytes.size() > module->max_input_bytes) {
            throw std::invalid_argument("Native plugin node '" + entry.type_name +
                                        "' config exceeds max_input_bytes");
        }
        void*                          instance_userdata = nullptr;
        neograph_plugin_owned_bytes_v1 err_bytes{};
        OwnedBytesGuard                err_guard(err_bytes);

        std::int32_t rc = NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
        try {
            rc = entry.create(entry.factory_userdata, to_span(name), to_span(config_bytes),
                              &instance_userdata, &err_bytes);
        } catch (const std::exception& err) {
            throw std::runtime_error("Native plugin node factory '" + entry.type_name +
                                     "' threw across C ABI boundary: " + err.what());
        } catch (...) {
            throw std::runtime_error("Native plugin node factory '" + entry.type_name +
                                     "' threw unknown exception across C ABI boundary");
        }
        if (rc != NEOGRAPH_PLUGIN_OK) {
            const std::string err_text = err_guard.copy_best_effort_error(module->max_output_bytes);
            std::string       msg = "Native plugin failed to create node '" + name + "' of type '" +
                              entry.type_name + "' (status=" + std::to_string(rc) + ")";
            if (!err_text.empty()) msg += ": " + err_text;
            throw std::runtime_error(msg);
        }

        auto instance               = std::make_shared<NativePluginNodeInstance>();
        instance->module            = module;
        instance->entry             = entry;
        instance->instance_userdata = instance_userdata;
        return std::make_unique<NativePluginNode>(name, std::move(instance));
    };
}

std::string invoke_plugin_tool_sync(const std::shared_ptr<detail::LoadedPluginModule>& module,
                                    const ToolEntryRecord&                             entry,
                                    const std::string&                                 args_bytes,
                                    std::shared_ptr<graph::CancelToken>                cancel_token) {
    CancellationBridge cancel_bridge{std::move(cancel_token), nullptr, {}};
    cancel_bridge.bind();
    if (cancel_bridge.cancelled_now()) {
        throw graph::CancelledException();
    }

    const neograph_plugin_tool_request_v1 req{
        NEOGRAPH_PLUGIN_ABI_V1,
        sizeof(neograph_plugin_tool_request_v1),
        to_span(args_bytes),
        &cancel_bridge.view,
    };
    neograph_plugin_owned_bytes_v1 out_bytes{};
    neograph_plugin_owned_bytes_v1 err_bytes{};
    OwnedBytesGuard                out_guard(out_bytes);
    OwnedBytesGuard                err_guard(err_bytes);

    std::int32_t rc = NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    try {
        rc = entry.execute(entry.userdata, &req, &out_bytes, &err_bytes);
    } catch (const std::exception& err) {
        throw std::runtime_error("Native plugin tool '" + entry.name +
                                 "' threw across C ABI boundary: " + err.what());
    } catch (...) {
        throw std::runtime_error("Native plugin tool '" + entry.name +
                                 "' threw unknown exception across C ABI boundary");
    }

    if (rc == NEOGRAPH_PLUGIN_ERR_CANCELLED) {
        const std::string err_text = err_guard.copy_best_effort_error(module->max_output_bytes);
        throw graph::CancelledException(
            err_text.empty() ? "cancelled by native plugin tool" : err_text);
    }
    if (rc != NEOGRAPH_PLUGIN_OK) {
        const std::string err_text = err_guard.copy_best_effort_error(module->max_output_bytes);
        std::string       msg =
            "Native plugin tool '" + entry.name + "' failed (status=" + std::to_string(rc) + ")";
        if (!err_text.empty()) msg += ": " + err_text;
        throw std::runtime_error(msg);
    }
    std::string result = out_guard.copy_and_release(module->max_output_bytes, "Native plugin tool");
    if (!is_valid_utf8_no_nul(result)) {
        throw std::runtime_error("Native plugin tool '" + entry.name + "' output is not valid UTF-8");
    }
    return result;
}

}  // namespace

struct NativePluginTool::Impl {
    std::shared_ptr<detail::LoadedPluginModule> module;
    ToolEntryRecord                             entry;
};

NativePluginUnavailable::NativePluginUnavailable()
    : std::runtime_error(
          "Dynamic native plugins are unavailable on this target platform") {}

NativePluginUnavailable::NativePluginUnavailable(const std::string& message)
    : std::runtime_error(message) {}

NativePluginTool::NativePluginTool(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
NativePluginTool::~NativePluginTool() = default;

ChatTool NativePluginTool::get_definition() const {
    return ChatTool{
        impl_->entry.name,
        impl_->entry.description,
        impl_->entry.parameters_schema,
        impl_->entry.strict,
    };
}

std::string NativePluginTool::get_name() const {
    return impl_->entry.name;
}

const std::string& NativePluginTool::plugin_sha256() const noexcept {
    return impl_->module->info.sha256_hex;
}

std::string NativePluginTool::execute(const json& arguments) {
    const std::string args_bytes = (arguments.is_null() ? json::object() : arguments).dump();
    if (args_bytes.size() > impl_->module->max_input_bytes) {
        throw std::invalid_argument("Native plugin tool '" + impl_->entry.name +
                                    "' arguments exceed max_input_bytes");
    }
    return invoke_plugin_tool_sync(impl_->module, impl_->entry, args_bytes, nullptr);
}

asio::awaitable<std::string> NativePluginTool::execute_async(const json& arguments) {
    co_return co_await execute_async(arguments, ToolExecutionContext{});
}

#if NEOGRAPH_BUILD_THREADS
namespace {

struct PluginToolOutcome {
    std::string        value;
    std::exception_ptr error;
};

asio::awaitable<PluginToolOutcome> run_plugin_tool_on_pool(
    std::shared_ptr<detail::LoadedPluginModule> module,
    ToolEntryRecord                             entry,
    std::string                                 args_bytes,
    std::shared_ptr<graph::CancelToken>         effective_cancel,
    asio::any_io_executor                       caller_executor) {

    auto completion_token = asio::bind_executor(caller_executor, asio::use_awaitable);
    if (async::is_host_pumped(caller_executor)) {
        auto slot = std::make_shared<PluginToolOutcome>();
        auto res  = co_await asio::async_initiate<decltype(completion_token), void(PluginToolOutcome)>(
            [module = std::move(module), entry = std::move(entry),
             args_bytes = std::move(args_bytes), effective_cancel = std::move(effective_cancel),
             caller_executor, slot](auto handler) mutable {
                auto cslot = asio::get_associated_cancellation_slot(handler);
                if (cslot.is_connected()) {
                    cslot.assign([cancel = effective_cancel](asio::cancellation_type) noexcept {
                        if (cancel) cancel->cancel();
                    });
                }
                auto handoff = async::detail::LoopHandoff::open(
                    caller_executor, [handler = std::move(handler), slot]() mutable {
                        handler(std::move(*slot));
                    });
                asio::post(plugin_worker_pool().get_executor(),
                           [module = std::move(module), entry = std::move(entry),
                            args_bytes = std::move(args_bytes),
                            effective_cancel = std::move(effective_cancel), slot,
                            handoff = std::move(handoff)]() mutable {
                               try {
                                   slot->value = invoke_plugin_tool_sync(
                                       module, entry, args_bytes, std::move(effective_cancel));
                               } catch (...) {
                                   slot->error = std::current_exception();
                               }
                               handoff->finish();
                           });
            },
            completion_token);
        co_return res;
    }

    auto res = co_await asio::async_initiate<decltype(completion_token), void(PluginToolOutcome)>(
        [module = std::move(module), entry = std::move(entry), args_bytes = std::move(args_bytes),
         effective_cancel = std::move(effective_cancel), caller_executor](auto handler) mutable {
            auto cslot = asio::get_associated_cancellation_slot(handler);
            if (cslot.is_connected()) {
                cslot.assign([cancel = effective_cancel](asio::cancellation_type) noexcept {
                    if (cancel) cancel->cancel();
                });
            }
            const auto completion_executor = caller_executor;
            auto       work                = asio::make_work_guard(completion_executor);
            asio::post(plugin_worker_pool().get_executor(),
                       [module = std::move(module), entry = std::move(entry),
                        args_bytes = std::move(args_bytes),
                        effective_cancel = std::move(effective_cancel),
                        completion = std::move(handler), completion_executor,
                        work = std::move(work)]() mutable {
                           PluginToolOutcome out;
                           try {
                               out.value = invoke_plugin_tool_sync(
                                   module, entry, args_bytes, std::move(effective_cancel));
                           } catch (...) {
                               out.error = std::current_exception();
                           }
                           asio::post(completion_executor,
                                      [completion = std::move(completion),
                                       out = std::move(out)]() mutable {
                                          completion(std::move(out));
                                      });
                       });
        },
        completion_token);

    co_return res;
}

}  // namespace
#endif

asio::awaitable<std::string> NativePluginTool::execute_async(const json&          arguments,
                                                             ToolExecutionContext context) {
    if (context.cancel_token && context.cancel_token->is_cancelled()) {
        throw graph::CancelledException();
    }
    if (context.deadline && async::RuntimeClock::now() >= *context.deadline) {
        throw asio::system_error(asio::error::timed_out, "tool execution deadline expired");
    }
    const std::string args_bytes = (arguments.is_null() ? json::object() : arguments).dump();
    if (args_bytes.size() > impl_->module->max_input_bytes) {
        throw std::invalid_argument("Native plugin tool '" + impl_->entry.name +
                                    "' arguments exceed max_input_bytes");
    }
#if !NEOGRAPH_BUILD_THREADS
    co_return invoke_plugin_tool_sync(impl_->module, impl_->entry, args_bytes,
                                       std::move(context.cancel_token));
#else
    if (plugin_pool_closed().load(std::memory_order_acquire)) {
        co_return invoke_plugin_tool_sync(impl_->module, impl_->entry, args_bytes,
                                           std::move(context.cancel_token));
    }

    auto effective_cancel =
        context.cancel_token ? context.cancel_token->fork() : std::make_shared<graph::CancelToken>();
    const auto caller_executor = co_await asio::this_coro::executor;
    auto       run_awaitable   = run_plugin_tool_on_pool(
        impl_->module, impl_->entry, std::move(args_bytes), effective_cancel, caller_executor);

    if (!context.deadline) {
        auto outcome = co_await std::move(run_awaitable);
        if (outcome.error) std::rethrow_exception(outcome.error);
        co_return std::move(outcome.value);
    }

    using asio::experimental::awaitable_operators::operator||;
    async::HostTimer timer(caller_executor);
    timer.arm_at(*context.deadline);
    auto result =
        co_await (std::move(run_awaitable) || timer.async_wait(asio::use_awaitable));
    if (result.index() == 1) {
        if (context.cancel_token && context.cancel_token->is_cancelled()) {
            throw graph::CancelledException();
        }
        throw asio::system_error(asio::error::timed_out, "tool execution deadline expired");
    }
    auto outcome = std::get<0>(std::move(result));
    if (outcome.error) std::rethrow_exception(outcome.error);
    co_return std::move(outcome.value);
#endif
}

NativePlugin::NativePlugin(std::shared_ptr<detail::LoadedPluginModule> impl)
    : impl_(std::move(impl)) {}

NativePlugin::~NativePlugin() = default;

bool NativePlugin::valid() const noexcept {
    return static_cast<bool>(impl_);
}

const NativePluginInfo& NativePlugin::info() const {
    if (!impl_) throw std::logic_error("NativePlugin handle is empty");
    return impl_->info;
}

const std::string& NativePlugin::sha256_hex() const {
    if (!impl_) throw std::logic_error("NativePlugin handle is empty");
    return impl_->info.sha256_hex;
}

const std::string& NativePlugin::sha256_digest() const {
    if (!impl_) throw std::logic_error("NativePlugin handle is empty");
    return impl_->info.sha256_digest;
}

NativePlugin NativePlugin::load(const std::filesystem::path& path, NativePluginOptions options) {
    if (!NATIVE_PLUGINS_AVAILABLE) {
        throw NativePluginUnavailable();
    }
    if (options.max_input_bytes == 0 || options.max_output_bytes == 0) {
        throw std::invalid_argument(
            "NativePluginOptions max_input_bytes and max_output_bytes must be positive");
    }
    if (options.entry_symbol.empty() ||
        options.entry_symbol.find('\0') != std::string::npos) {
        throw std::invalid_argument("NativePluginOptions entry_symbol must be non-empty");
    }
    const std::string expected_hex = normalize_sha256_hex(options.expected_sha256);
    if (options.require_sha256 && expected_hex.empty()) {
        throw std::invalid_argument(
            "NativePluginOptions requires expected_sha256 when require_sha256 is true");
    }
    if (path.empty() || path_to_utf8(path).find('\0') != std::string::npos) {
        throw std::invalid_argument(
            "Native plugin path must be non-empty and must not contain NUL bytes");
    }

    std::error_code ec;
    const auto      canonical = std::filesystem::canonical(path, ec);
    if (ec || canonical.empty()) {
        throw std::runtime_error("Native plugin path does not exist: " + path_to_utf8(path));
    }

    auto mod              = std::make_shared<detail::LoadedPluginModule>();
    mod->unload_on_destroy = options.unload_on_destroy;
    mod->max_input_bytes   = options.max_input_bytes;
    mod->max_output_bytes  = options.max_output_bytes;
    std::string actual_hex;
    std::string actual_digest;
    mod->library_handle =
        verify_and_open_native_library(canonical, expected_hex, actual_hex, actual_digest);

    auto* entry_fn = reinterpret_cast<neograph_plugin_entry_fn_v1>(
        resolve_native_symbol(mod->library_handle, options.entry_symbol));

    neograph_plugin_descriptor_v1  desc{};
    neograph_plugin_owned_bytes_v1 err_bytes{};
    OwnedBytesGuard                err_guard(err_bytes);

    std::int32_t rc = NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    try {
        rc = entry_fn(NEOGRAPH_PLUGIN_ABI_V1, &desc, &err_bytes);
    } catch (const std::exception& err) {
        throw std::runtime_error("Native plugin entry '" + options.entry_symbol +
                                 "' threw across C ABI boundary: " + err.what());
    } catch (...) {
        throw std::runtime_error("Native plugin entry '" + options.entry_symbol +
                                 "' threw unknown exception across C ABI boundary");
    }
    if (rc != NEOGRAPH_PLUGIN_OK) {
        const std::string err_text = err_guard.copy_best_effort_error(options.max_output_bytes);
        std::string       msg      = "Native plugin entry '" + options.entry_symbol +
                          "' failed (status=" + std::to_string(rc) + ")";
        if (!err_text.empty()) msg += ": " + err_text;
        throw std::runtime_error(msg);
    }
    static_cast<void>(err_guard.copy_best_effort_error(options.max_output_bytes));

    if (desc.abi_version != NEOGRAPH_PLUGIN_ABI_V1) {
        throw std::runtime_error("Native plugin returned unsupported ABI version");
    }
    if (desc.struct_size < kMinPluginDescriptorSize) {
        throw std::runtime_error("Native plugin descriptor struct_size is truncated");
    }

    mod->plugin_userdata = desc.plugin_userdata;
    mod->plugin_destroy  = desc.plugin_destroy;

    if (desc.tool_count > kMaxDescriptorItems || desc.node_count > kMaxDescriptorItems ||
        desc.program_control_count > kMaxDescriptorItems) {
        throw std::runtime_error("Native plugin descriptor array count exceeds safety limit");
    }
    if ((desc.tool_count > 0 && !desc.tools) || (desc.node_count > 0 && !desc.nodes) ||
        (desc.program_control_count > 0 && !desc.program_controls)) {
        throw std::runtime_error("Native plugin descriptor count > 0 with null array pointer");
    }

    // Snapshot tool destructors upfront so any validation failure below cleanly releases tool state
    // before plugin_destroy and dlclose.
    for (std::size_t i = 0; i < desc.tool_count; ++i) {
        const auto& t = desc.tools[i];
        if (t.abi_version == NEOGRAPH_PLUGIN_ABI_V1 && t.struct_size >= kMinToolDescriptorSize &&
            t.destroy) {
            ToolEntryRecord cleanup;
            cleanup.userdata = t.userdata;
            cleanup.destroy  = t.destroy;
            mod->tools.push_back(std::move(cleanup));
        }
    }

    mod->info.name          = decode_span_utf8(desc.plugin_name_utf8, "plugin_name_utf8", false);
    mod->info.version       = decode_span_utf8(desc.plugin_version_utf8, "plugin_version_utf8", true);
    mod->info.path          = path_to_utf8(canonical);
    mod->info.sha256_hex    = actual_hex;
    mod->info.sha256_digest = actual_digest;
    mod->info.abi_version   = desc.abi_version;

    std::unordered_set<std::string> seen_node_types;
    mod->nodes.reserve(desc.node_count);
    mod->info.nodes.reserve(desc.node_count);
    for (std::size_t i = 0; i < desc.node_count; ++i) {
        const auto& n = desc.nodes[i];
        if (n.abi_version != NEOGRAPH_PLUGIN_ABI_V1) {
            throw std::runtime_error("Native plugin node descriptor has unsupported abi_version");
        }
        if (n.struct_size < kMinNodeDescriptorSize) {
            throw std::runtime_error("Native plugin node descriptor struct_size is truncated");
        }
        if (n.reserved != 0 || (n.flags & ~NEOGRAPH_PLUGIN_NODE_FLAG_INLINE) != 0) {
            throw std::runtime_error("Native plugin node descriptor has unsupported flags/reserved bits");
        }
        if (!n.create || !n.run || !n.destroy) {
            throw std::runtime_error("Native plugin node descriptor requires create, run, and destroy");
        }
        std::string type_name = decode_span_utf8(n.type_name_utf8, "node.type_name_utf8", false);
        if (!seen_node_types.insert(type_name).second) {
            throw std::runtime_error("Native plugin exports duplicate node type: " + type_name);
        }
        const std::string cfg_text =
            decode_span_utf8(n.config_schema_json, "node.config_schema_json", true);
        json cfg_schema =
            cfg_text.empty()
                ? json{{"type", "object"}}
                : parse_json_strict_plugin(cfg_text, "node.config_schema_json");
        if (!cfg_schema.is_object()) {
            throw std::runtime_error("Native plugin node '" + type_name +
                                     "' config_schema_json must be a JSON object");
        }
        const std::string eff_text =
            decode_span_utf8(n.effects_json, "node.effects_json", true);
        json effects;
        if (!eff_text.empty()) {
            effects = parse_json_strict_plugin(eff_text, "node.effects_json");
            if (!effects.is_null()) {
                validate_effects_object(effects, type_name);
            }
        }

        const bool inline_exec = (n.flags & NEOGRAPH_PLUGIN_NODE_FLAG_INLINE) != 0;
        mod->info.nodes.push_back(NativePluginNodeInfo{
            type_name,
            cfg_schema,
            effects,
            inline_exec,
        });
        mod->nodes.push_back(NodeEntryRecord{
            std::move(type_name),
            std::move(cfg_schema),
            std::move(effects),
            inline_exec,
            n.factory_userdata,
            n.create,
            n.run,
            n.destroy,
        });
    }

    std::unordered_set<std::string> seen_tool_names;
    std::vector<ToolEntryRecord>    validated_tools;
    validated_tools.reserve(desc.tool_count);
    mod->info.tools.reserve(desc.tool_count);
    for (std::size_t i = 0; i < desc.tool_count; ++i) {
        const auto& t = desc.tools[i];
        if (t.abi_version != NEOGRAPH_PLUGIN_ABI_V1) {
            throw std::runtime_error("Native plugin tool descriptor has unsupported abi_version");
        }
        if (t.struct_size < kMinToolDescriptorSize) {
            throw std::runtime_error("Native plugin tool descriptor struct_size is truncated");
        }
        if (t.reserved_bytes[0] != 0 || t.reserved_bytes[1] != 0 || t.reserved_bytes[2] != 0 ||
            t.flags != 0 || t.strict > 1) {
            throw std::runtime_error(
                "Native plugin tool descriptor has invalid strict/reserved/flags fields");
        }
        if (!t.execute) {
            throw std::runtime_error("Native plugin tool descriptor requires execute callback");
        }
        std::string tool_name = decode_span_utf8(t.name_utf8, "tool.name_utf8", false);
        if (!seen_tool_names.insert(tool_name).second) {
            throw std::runtime_error("Native plugin exports duplicate tool name: " + tool_name);
        }
        std::string tool_desc =
            decode_span_utf8(t.description_utf8, "tool.description_utf8", true);
        const std::string params_text =
            decode_span_utf8(t.parameters_schema_json, "tool.parameters_schema_json", true);
        json params =
            params_text.empty()
                ? json{{"type", "object"}}
                : parse_json_strict_plugin(params_text, "tool.parameters_schema_json");
        if (!params.is_object()) {
            throw std::runtime_error("Native plugin tool '" + tool_name +
                                     "' parameters_schema_json must be a JSON object");
        }

        const bool               is_strict = (t.strict == 1);
        std::optional<bool>      strict_opt;
        if (is_strict) strict_opt = true;
        mod->info.tools.push_back(NativePluginToolInfo{
            tool_name,
            tool_desc,
            params,
            is_strict,
        });
        validated_tools.push_back(ToolEntryRecord{
            std::move(tool_name),
            std::move(tool_desc),
            std::move(params),
            strict_opt,
            t.userdata,
            t.execute,
            t.destroy,
        });
    }
    mod->tools = std::move(validated_tools);

    std::unordered_set<std::string> seen_controls;
    mod->program_controls.reserve(desc.program_control_count);
    mod->info.program_controls.reserve(desc.program_control_count);
    for (std::size_t i = 0; i < desc.program_control_count; ++i) {
        const auto& c = desc.program_controls[i];
        if (c.abi_version != NEOGRAPH_PLUGIN_ABI_V1) {
            throw std::runtime_error(
                "Native plugin program_control descriptor has unsupported abi_version");
        }
        if (c.struct_size < kMinProgramControlDescriptorSize) {
            throw std::runtime_error(
                "Native plugin program_control descriptor struct_size is truncated");
        }
        if (!c.create_binding) {
            throw std::runtime_error(
                "Native plugin program_control descriptor requires create_binding");
        }
        std::string ctrl_name = decode_span_utf8(c.name_utf8, "program_control.name_utf8", false);
        if (!seen_controls.insert(ctrl_name).second) {
            throw std::runtime_error("Native plugin exports duplicate program control: " +
                                     ctrl_name);
        }
        mod->info.program_controls.push_back(ctrl_name);
        mod->program_controls.push_back(ProgramControlEntryRecord{
            std::move(ctrl_name),
            c.userdata,
            c.create_binding,
        });
    }

    const auto query = reinterpret_cast<neograph_plugin_resources_fn_v1>(
        resolve_native_symbol(mod->library_handle, NEOGRAPH_PLUGIN_RESOURCES_SYMBOL, true));
    if (query) {
        neograph_plugin_resources_v1 ext{};
        if (query(NEOGRAPH_PLUGIN_ABI_V1, desc.plugin_userdata, &ext) != NEOGRAPH_PLUGIN_OK ||
            ext.abi_version != NEOGRAPH_PLUGIN_ABI_V1 ||
            ext.struct_size < kPluginDescriptorWasmHostPacksSize) {
            throw std::runtime_error("Native plugin resource query failed or returned invalid v1 layout");
        }
        if (ext.wasm_host_pack_count > kMaxDescriptorItems) {
            throw std::runtime_error("Native plugin wasm_host_pack_count exceeds safety limit");
        }
        if (ext.wasm_host_pack_count > 0 && !ext.wasm_host_packs) {
            throw std::runtime_error(
                "Native plugin descriptor wasm_host_pack_count > 0 with null array pointer");
        }
        for (std::size_t i = 0; i < ext.wasm_host_pack_count; ++i) {
            const auto& p = ext.wasm_host_packs[i];
            if (p.abi_version == NEOGRAPH_PLUGIN_ABI_V1 &&
                p.struct_size >= kMinWasmHostPackDescriptorSize && p.destroy) {
                WasmHostPackEntryRecord cleanup;
                cleanup.userdata = p.userdata;
                cleanup.destroy  = p.destroy;
                mod->wasm_host_packs.push_back(std::move(cleanup));
            }
        }

        std::size_t remaining = options.max_output_bytes;
        for (const auto& span : {ext.manifest_json, ext.skill_markdown, ext.wasm_module}) {
            if (span.size > remaining || (span.data == nullptr) != (span.size == 0)) {
                throw std::runtime_error("Invalid or oversized native plugin resources");
            }
            remaining -= span.size;
        }
        if (ext.manifest_json.size) {
            auto text = decode_span_utf8(ext.manifest_json, "manifest_json", false);
            mod->resources.manifest = parse_json_strict_plugin(text, "Plugin manifest");
            if (!mod->resources.manifest.is_object()) {
                throw std::runtime_error("Plugin manifest must be a JSON object");
            }
        }
        mod->resources.skill_markdown =
            decode_span_utf8(ext.skill_markdown, "skill_markdown", true);
        if (ext.wasm_module.size) {
            mod->resources.wasm_module.assign(
                reinterpret_cast<const char*>(ext.wasm_module.data), ext.wasm_module.size);
        }
        std::unordered_set<std::string>       seen_packs;
        std::unordered_set<std::string>       seen_caps;
        std::vector<WasmHostPackEntryRecord>  validated_packs;
        validated_packs.reserve(ext.wasm_host_pack_count);
        mod->info.wasm_host_packs.reserve(ext.wasm_host_pack_count);
        for (std::size_t i = 0; i < ext.wasm_host_pack_count; ++i) {
            const auto& p = ext.wasm_host_packs[i];
            if (p.abi_version != NEOGRAPH_PLUGIN_ABI_V1) {
                throw std::runtime_error(
                    "Native plugin wasm_host_pack descriptor has unsupported abi_version");
            }
            if (p.struct_size < kMinWasmHostPackDescriptorSize) {
                throw std::runtime_error(
                    "Native plugin wasm_host_pack descriptor struct_size is truncated");
            }
            if (p.flags != 0 || p.reserved != 0) {
                throw std::runtime_error(
                    "Native plugin wasm_host_pack descriptor has unsupported flags/reserved bits");
            }
            if (!p.invoke_op) {
                throw std::runtime_error(
                    "Native plugin wasm_host_pack descriptor requires invoke_op callback");
            }
            std::string pack_name =
                decode_span_utf8(p.pack_name_utf8, "wasm_host_pack.pack_name_utf8", false);
            std::string cap_name =
                decode_span_utf8(p.capability_name_utf8, "wasm_host_pack.capability_name_utf8", false);
            if (!seen_packs.insert(pack_name).second) {
                throw std::runtime_error("Native plugin exports duplicate wasm_host_pack: " +
                                         pack_name);
            }
            if (!seen_caps.insert(cap_name).second) {
                throw std::runtime_error(
                    "Native plugin exports duplicate wasm_host_pack capability: " + cap_name);
            }
            mod->info.wasm_host_packs.push_back(NativePluginWasmHostPackInfo{pack_name, cap_name});
            validated_packs.push_back(WasmHostPackEntryRecord{
                std::move(pack_name),
                std::move(cap_name),
                p.userdata,
                p.invoke_op,
                p.destroy,
            });
        }
        mod->wasm_host_packs = std::move(validated_packs);
    }

    return NativePlugin(std::move(mod));
}

const NativePluginResources& NativePlugin::resources() const {
    if (!impl_) throw std::logic_error("NativePlugin handle is empty");
    return impl_->resources;
}

void NativePlugin::register_nodes(graph::GraphRegistry& registry) const {
    if (!impl_) throw std::logic_error("NativePlugin handle is empty");
    for (const auto& node : impl_->nodes) {
        auto factory = make_node_factory(impl_, node);
        if (node.effects.is_object()) {
            registry.register_type(node.type_name, std::move(factory), node.config_schema,
                                   node.effects);
        } else {
            registry.register_type(node.type_name, std::move(factory), node.config_schema);
        }
    }
}

void NativePlugin::register_node(graph::GraphRegistry& registry, std::string_view type_name) const {
    if (!impl_) throw std::logic_error("NativePlugin handle is empty");
    for (const auto& node : impl_->nodes) {
        if (node.type_name != type_name) continue;
        auto factory = make_node_factory(impl_, node);
        if (node.effects.is_object()) {
            registry.register_type(node.type_name, std::move(factory), node.config_schema,
                                   node.effects);
        } else {
            registry.register_type(node.type_name, std::move(factory), node.config_schema);
        }
        return;
    }
    throw std::invalid_argument("Native plugin '" + impl_->info.name +
                                "' does not export node type '" + std::string(type_name) + "'");
}

void NativePlugin::register_nodes_global() const {
    if (!impl_) throw std::logic_error("NativePlugin handle is empty");
    auto& factory_reg = graph::NodeFactory::instance();
    for (const auto& node : impl_->nodes) {
        auto factory = make_node_factory(impl_, node);
        if (node.effects.is_object()) {
            factory_reg.register_type(node.type_name, std::move(factory), node.config_schema,
                                      node.effects);
        } else {
            factory_reg.register_type(node.type_name, std::move(factory), node.config_schema);
        }
    }
}

void NativePlugin::register_node_global(std::string_view type_name) const {
    if (!impl_) throw std::logic_error("NativePlugin handle is empty");
    auto& factory_reg = graph::NodeFactory::instance();
    for (const auto& node : impl_->nodes) {
        if (node.type_name != type_name) continue;
        auto factory = make_node_factory(impl_, node);
        if (node.effects.is_object()) {
            factory_reg.register_type(node.type_name, std::move(factory), node.config_schema,
                                      node.effects);
        } else {
            factory_reg.register_type(node.type_name, std::move(factory), node.config_schema);
        }
        return;
    }
    throw std::invalid_argument("Native plugin '" + impl_->info.name +
                                "' does not export node type '" + std::string(type_name) + "'");
}

std::vector<std::shared_ptr<Tool>> NativePlugin::tools() const {
    if (!impl_) throw std::logic_error("NativePlugin handle is empty");
    std::vector<std::shared_ptr<Tool>> out;
    out.reserve(impl_->tools.size());
    for (const auto& entry : impl_->tools) {
        auto impl    = std::make_shared<NativePluginTool::Impl>();
        impl->module = impl_;
        impl->entry  = entry;
        out.push_back(std::shared_ptr<NativePluginTool>(new NativePluginTool(std::move(impl))));
    }
    return out;
}

std::shared_ptr<NativePluginTool> NativePlugin::tool(std::string_view name) const {
    if (!impl_) throw std::logic_error("NativePlugin handle is empty");
    for (const auto& entry : impl_->tools) {
        if (entry.name != name) continue;
        auto impl    = std::make_shared<NativePluginTool::Impl>();
        impl->module = impl_;
        impl->entry  = entry;
        return std::shared_ptr<NativePluginTool>(new NativePluginTool(std::move(impl)));
    }
    throw std::invalid_argument("Native plugin '" + impl_->info.name +
                                "' does not export tool '" + std::string(name) + "'");
}

namespace program::detail {

neograph::detail::NativePluginProgramControlBinding NativePluginProgramAccess::resolve_control(
    const neograph::NativePlugin& plugin, std::string_view control_name) {
    if (!plugin.valid()) {
        throw std::logic_error("NativePlugin handle is empty");
    }
    for (const auto& entry : plugin.impl_->program_controls) {
        if (entry.name != control_name) continue;
        return neograph::detail::NativePluginProgramControlBinding{
            plugin.impl_,
            entry.create_binding,
            entry.userdata,
            plugin.impl_->max_output_bytes,
        };
    }
    throw std::invalid_argument("Native plugin '" + plugin.info().name +
                                "' does not export program control '" +
                                std::string(control_name) + "'");
}

neograph::detail::NativePluginWasmHostPackBinding
NativePluginProgramAccess::resolve_wasm_host_pack(const neograph::NativePlugin& plugin,
                                                  std::string_view              pack_name) {
    if (!plugin.valid()) {
        throw std::logic_error("NativePlugin handle is empty");
    }
    for (const auto& entry : plugin.impl_->wasm_host_packs) {
        if (entry.pack_name != pack_name) continue;
        return neograph::detail::NativePluginWasmHostPackBinding{
            plugin.impl_,
            entry.pack_name,
            entry.capability_name,
            plugin.impl_->info.sha256_digest,
            entry.userdata,
            entry.invoke_op,
            plugin.impl_->max_output_bytes,
        };
    }
    throw std::invalid_argument("Native plugin '" + plugin.info().name +
                                "' does not export wasm_host_pack '" +
                                std::string(pack_name) + "'");
}

}  // namespace program::detail

}  // namespace neograph
