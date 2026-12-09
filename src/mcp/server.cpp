#include <neograph/mcp/server.h>
#include <neograph/graph/types.h>
#include <neograph/hook_outbox.h>

#include "server_stdio_internal.h"
#include "tool_spec_cache_internal.h"
#include "../core/text_safety.h"
#include "../core/tool_failure.h"

#include <neomcp/json.h>
#include <neomcp/json_schema.h>
#include <neomcp/model.h>
#include <neomcp/profile.h>
#include <neomcp/server.h>
#include <neomcp/server/context.h>
#include <neomcp/session.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <initializer_list>
#include <iomanip>
#include <iostream>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

namespace neograph::mcp {
namespace {

constexpr int         kServerError               = -32000;
constexpr int         kHookBlocked               = -32010;
constexpr int         kInterrupted               = -32011;
constexpr int         kInvalidRequest            = -32600;
constexpr int         kInternalError             = -32603;
constexpr int         kParseError                = -32700;
constexpr int         kSentinelOverrideCode      = -32099;
constexpr std::size_t kStdioReadBufferBytes      = 64 * 1024;
constexpr std::size_t kSafeDumpExpansionFactor   = 6;
constexpr std::size_t kBackendMetaHeadroomBytes  = 512;

enum class LineStatus {
    Complete,
    Oversized,
};

// Cuts a byte stream into '\n'-delimited frames without buffering more than
// max_bytes + 1 bytes per frame (the +1 allows a trailing '\r' on exact-limit CRLF).
class BoundedLineSplitter {
  public:
    explicit BoundedLineSplitter(std::size_t max_bytes) : max_bytes_(max_bytes) {}

    template <class Callback>
    void feed(std::string_view chunk, Callback&& on_line) {
        while (!chunk.empty()) {
            const std::size_t      nl    = chunk.find('\n');
            const std::string_view piece = nl == std::string_view::npos ? chunk : chunk.substr(0, nl);
            append_piece(piece);
            if (nl == std::string_view::npos) return;
            const bool keep_going = emit_line(on_line);
            if (!keep_going) return;
            chunk.remove_prefix(nl + 1);
        }
    }

    template <class Callback>
    void finish(Callback&& on_line) {
        if (!buffer_.empty() || oversized_) {
            (void)emit_line(on_line);
        }
    }

  private:
    void append_piece(std::string_view piece) {
        if (oversized_ || piece.empty()) return;
        constexpr std::size_t kMaxSize = (std::numeric_limits<std::size_t>::max)();
        const std::size_t     cap      = max_bytes_ == kMaxSize ? kMaxSize : max_bytes_ + 1;
        const std::size_t     room     = cap > buffer_.size() ? cap - buffer_.size() : 0;
        if (piece.size() > room) {
            oversized_ = true;
            buffer_.clear();
            return;
        }
        buffer_.append(piece.data(), piece.size());
    }

    template <class Callback>
    bool emit_line(Callback&& on_line) {
        if (oversized_) {
            oversized_ = false;
            buffer_.clear();
            return on_line(std::string_view{}, LineStatus::Oversized);
        }
        if (!buffer_.empty() && buffer_.back() == '\r') {
            buffer_.pop_back();
        }
        if (buffer_.size() > max_bytes_) {
            buffer_.clear();
            return on_line(std::string_view{}, LineStatus::Oversized);
        }
        if (buffer_.empty()) {
            return true;
        }
        const bool keep_going = on_line(std::string_view(buffer_), LineStatus::Complete);
        buffer_.clear();
        return keep_going;
    }

    std::size_t max_bytes_;
    std::string buffer_;
    bool        oversized_ = false;
};

#ifdef _WIN32
class BinaryModeGuard {
  public:
    explicit BinaryModeGuard(int fd) : fd_(fd), previous_(fd >= 0 ? ::_setmode(fd, _O_BINARY) : -1) {}
    ~BinaryModeGuard() {
        if (fd_ >= 0 && previous_ != -1) ::_setmode(fd_, previous_);
    }
    BinaryModeGuard(const BinaryModeGuard&)            = delete;
    BinaryModeGuard& operator=(const BinaryModeGuard&) = delete;

  private:
    int fd_;
    int previous_;
};
#else
class FdWakePipeGuard {
  public:
    FdWakePipeGuard(std::mutex& wake_mu, int& stop_wake_fd)
        : wake_mu_(wake_mu), stop_wake_fd_(stop_wake_fd) {
        int ends[2] = {-1, -1};
#ifdef __linux__
        if (::pipe2(ends, O_CLOEXEC | O_NONBLOCK) != 0) return;
#else
        if (::pipe(ends) != 0) return;
        for (const int end : ends) {
            const int fd_flags = ::fcntl(end, F_GETFD);
            if (fd_flags >= 0) ::fcntl(end, F_SETFD, fd_flags | FD_CLOEXEC);
            const int fl_flags = ::fcntl(end, F_GETFL);
            if (fl_flags >= 0) ::fcntl(end, F_SETFL, fl_flags | O_NONBLOCK);
        }
#endif
        if (!relocate_above_stdio(ends[0]) || !relocate_above_stdio(ends[1])) {
            ::close(ends[0]);
            ::close(ends[1]);
            return;
        }
        read_fd_  = ends[0];
        write_fd_ = ends[1];
        std::lock_guard lk(wake_mu_);
        stop_wake_fd_ = write_fd_;
    }

    ~FdWakePipeGuard() {
        {
            std::lock_guard lk(wake_mu_);
            if (stop_wake_fd_ == write_fd_) {
                stop_wake_fd_ = -1;
            }
        }
        if (read_fd_ >= 0) ::close(read_fd_);
        if (write_fd_ >= 0) ::close(write_fd_);
    }

    FdWakePipeGuard(const FdWakePipeGuard&)            = delete;
    FdWakePipeGuard& operator=(const FdWakePipeGuard&) = delete;

    int read_fd() const noexcept { return read_fd_; }

  private:
    static bool relocate_above_stdio(int& fd) noexcept {
        if (fd < 0 || fd > STDERR_FILENO) return true;
#ifdef F_DUPFD_CLOEXEC
        const int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
#else
        const int moved = ::fcntl(fd, F_DUPFD, STDERR_FILENO + 1);
        if (moved >= 0) {
            const int flags = ::fcntl(moved, F_GETFD);
            if (flags >= 0) ::fcntl(moved, F_SETFD, flags | FD_CLOEXEC);
        }
#endif
        if (moved < 0) return false;
        ::close(fd);
        fd = moved;
        return true;
    }

    std::mutex& wake_mu_;
    int&        stop_wake_fd_;
    int         read_fd_  = -1;
    int         write_fd_ = -1;
};
#endif

bool json_needs_sanitize(const json& value) {
    if (value.is_string()) {
        return !::neograph::detail::is_valid_utf8(value.get<std::string>());
    }
    if (value.is_number_float()) {
        return !std::isfinite(value.get<double>());
    }
    if (value.is_array()) {
        for (std::size_t i = 0; i < value.size(); ++i) {
            if (json_needs_sanitize(value[i])) return true;
        }
        return false;
    }
    if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (!::neograph::detail::is_valid_utf8(it.key()) || json_needs_sanitize(it.value())) {
                return true;
            }
        }
        return false;
    }
    return false;
}

json sanitize_json_utf8(const json& value) {
    if (value.is_string()) {
        return ::neograph::detail::valid_utf8(value.get<std::string>());
    }
    if (value.is_number_float() && !std::isfinite(value.get<double>())) {
        return json(nullptr);
    }
    if (value.is_array()) {
        json out = json::array();
        for (std::size_t i = 0; i < value.size(); ++i) {
            out.push_back(sanitize_json_utf8(value[i]));
        }
        return out;
    }
    if (value.is_object()) {
        json out = json::object();
        for (auto it = value.begin(); it != value.end(); ++it) {
            out[::neograph::detail::valid_utf8(it.key())] = sanitize_json_utf8(it.value());
        }
        return out;
    }
    return value;
}

std::string safe_dump(const json& value) {
    std::string dumped = value.dump();
    if (!dumped.empty()) return dumped;
    return sanitize_json_utf8(value).dump();
}

json ensure_valid_utf8_json(json value) {
    return json_needs_sanitize(value) ? sanitize_json_utf8(value) : std::move(value);
}

json rpc_result(json result, const json& id) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

// An error response carries the request's id when it could be read, and no id
// otherwise: the 2025-11-25 schema allows a string, an integer or no id, never
// null (MCP-S-05, MCP-S-07).
json rpc_error(int code, std::string message, const json& id, json data = nullptr) {
    json error = {{"code", code}, {"message", std::move(message)}};
    if (!data.is_null()) error["data"] = std::move(data);
    json response = {{"jsonrpc", "2.0"}, {"error", std::move(error)}};
    if (!id.is_null()) response["id"] = id;
    return response;
}

CallToolResult tool_error(std::string message) {
    CallToolResult result;
    result.content  = json::array({{{"type", "text"}, {"text", ::neograph::detail::valid_utf8(std::move(message))}}});
    result.is_error = true;
    return result;
}

neomcp::json to_neomcp_json(const json& value) {
    if (value.is_null()) return nullptr;
    const std::string dumped = safe_dump(value);
    auto              parsed = neomcp::json::parse(dumped, nullptr, false);
    if (parsed.is_discarded()) {
        throw std::invalid_argument("Failed to serialize JSON payload for MCP server");
    }
    return parsed;
}

json to_neograph_json(const neomcp::json& value) {
    if (value.is_null()) return json(nullptr);
    try {
        return json::parse(neomcp::serialize(value));
    } catch (const std::exception& error) {
        throw std::runtime_error(std::string("Invalid JSON payload from MCP server: ") + error.what());
    }
}

std::string format_schema_issue(std::string_view subject, const neomcp::json_schema::Issue& issue) {
    std::string message = issue.message;
    constexpr std::string_view kMissingPrefix = "is missing required property ";
    if (message.rfind(kMissingPrefix, 0) == 0) {
        std::string_view tail(message.data() + kMissingPrefix.size(), message.size() - kMissingPrefix.size());
        if (tail.size() >= 2 && tail.front() == '"' && tail.back() == '"') {
            auto unquoted = neomcp::json::parse(tail, nullptr, false);
            if (unquoted.is_string()) {
                message = std::string(kMissingPrefix) + unquoted.get<std::string>();
            }
        }
    }
    std::string out(subject);
    if (!issue.instance_pointer.empty()) {
        out += " at $";
        out += issue.instance_pointer;
    }
    out += ' ';
    out += message;
    return out;
}

neomcp::profile::ProfilePtr build_server_compat_profile(std::string_view revision, bool enable_array_batch) {
    const std::string_view base_text = neomcp::profile::builtin_text(revision);
    auto                   doc       = neomcp::json::parse(base_text, nullptr, false);
    if (!doc.is_object()) {
        return neomcp::profile::builtin(revision);
    }
    if (enable_array_batch) {
        doc["mechanisms"]["batch"] = "array";
    }
    auto loaded = neomcp::profile::load(neomcp::serialize(doc));
    if (auto* profile = std::get_if<neomcp::profile::ProfilePtr>(&loaded)) {
        return *profile;
    }
    return neomcp::profile::builtin(revision);
}

// Serve the four revisions NeoGraph advertises in MCP_SUPPORTED_PROTOCOL_VERSIONS (2026-07-28 intentionally excluded).
const std::vector<neomcp::profile::ProfilePtr>& facade_server_profiles() {
    static const std::vector<neomcp::profile::ProfilePtr> profiles = [] {
        std::vector<neomcp::profile::ProfilePtr> list;
        if (auto p = neomcp::profile::builtin("2025-11-25")) list.push_back(std::move(p));
        if (auto p = neomcp::profile::builtin("2025-06-18")) list.push_back(std::move(p));
        if (auto p = neomcp::profile::builtin("2025-03-26")) list.push_back(std::move(p));
        if (auto p = build_server_compat_profile("2024-11-05", true)) list.push_back(std::move(p));
        return list;
    }();
    return profiles;
}

// A copy of an object without the named members (json has no erase).
json without(const json& object, std::initializer_list<std::string_view> names) {
    json copy = json::object();
    for (auto it = object.begin(); it != object.end(); ++it) {
        const std::string key = it.key();
        if (std::find(names.begin(), names.end(), key) == names.end()) copy[key] = it.value();
    }
    return copy;
}

bool before_2025_06_18(std::string_view version) noexcept {
    return version == "2025-03-26" || version == "2024-11-05";
}

bool has_content_type(std::string_view version, std::string_view type) noexcept {
    if (type == "resource_link") return !before_2025_06_18(version);
    if (type == "audio") return version != "2024-11-05";
    return true;
}

// Downgrade unsupported content blocks as JSON text and add the JSON text fallback when a structured
// result has no text block on pre-2025-06-18 revisions. Keep `structuredContent` on the result so
// neomcp::Server output-schema settlement sees it; neomcp::to_wire strips it for older revisions.
json shaped_call_result(const json& result, std::string_view version, bool strip_structured = false) {
    if (!before_2025_06_18(version) || !result.is_object()) return result;
    json shaped = result;
    if (result.contains("content") && result["content"].is_array()) {
        json       content = json::array();
        const json blocks  = result["content"];
        for (std::size_t i = 0; i < blocks.size(); ++i) {
            json block = blocks[i];
            if (block.is_object() && !has_content_type(version, block.value("type", ""))) {
                block = json{{"type", "text"}, {"text", safe_dump(block)}};
            }
            content.push_back(std::move(block));
        }
        shaped["content"] = std::move(content);
    }
    if (!result.contains("structuredContent")) return shaped;
    json content = shaped.contains("content") && shaped["content"].is_array() ? shaped["content"] : json::array();
    bool has_text = false;
    for (std::size_t i = 0; i < content.size() && !has_text; ++i) {
        has_text = content[i].is_object() && content[i].value("type", "") == "text";
    }
    if (!has_text) {
        content.push_back({{"type", "text"}, {"text", safe_dump(result["structuredContent"])}});
        shaped["content"] = std::move(content);
    }
    if (strip_structured) {
        shaped = without(shaped, {"structuredContent"});
    }
    return shaped;
}

bool valid_request_id(const json& id) {
    return id.is_string() || id.is_number_integer() || id.is_number_unsigned();
}

json readable_id(const json& envelope) {
    if (envelope.is_object() && envelope.contains("id") && valid_request_id(envelope["id"])) {
        return envelope["id"];
    }
    return nullptr;
}

// MCP 2025-11-25 server/tools: a tool name SHOULD be 1 to 128 characters of
// A-Z, a-z, 0-9, '_', '-' and '.' (SEP-986).
bool valid_tool_name(const std::string& name) {
    if (name.empty() || name.size() > 128) return false;
    return std::all_of(name.begin(), name.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.';
    });
}

void require_object_schema(const json& schema, const char* field) {
    if (!schema.is_object() || !schema.contains("type") || schema["type"] != json("object")) {
        throw std::invalid_argument(std::string("MCP tool ") + field +
                                    " must be a JSON Schema with \"type\": \"object\"");
    }
}

neomcp::json_schema::Validator compile_object_schema(const json& schema, const char* field) {
    require_object_schema(schema, field);
    auto compiled = neomcp::json_schema::Validator::compile(to_neomcp_json(schema));
    if (const auto* issue = std::get_if<neomcp::json_schema::Issue>(&compiled)) {
        throw std::invalid_argument(std::string("MCP tool ") + field + " is invalid at \"" +
                                    issue->schema_pointer + "\": " + issue->message);
    }
    return std::get<neomcp::json_schema::Validator>(std::move(compiled));
}

std::vector<neomcp::Icon> to_neomcp_icons(const json& icons_json) {
    std::vector<neomcp::Icon> out;
    if (!icons_json.is_array()) return out;
    for (std::size_t i = 0; i < icons_json.size(); ++i) {
        const auto& item = icons_json[i];
        if (!item.is_object() || !item.contains("src") || !item["src"].is_string()) continue;
        neomcp::Icon icon;
        icon.src = item["src"].get<std::string>();
        if (item.contains("mimeType") && item["mimeType"].is_string()) {
            icon.mime_type = item["mimeType"].get<std::string>();
        }
        if (item.contains("sizes") && item["sizes"].is_array()) {
            for (std::size_t j = 0; j < item["sizes"].size(); ++j) {
                if (item["sizes"][j].is_string()) icon.sizes.push_back(item["sizes"][j].get<std::string>());
            }
        }
        if (item.contains("theme") && item["theme"].is_string()) {
            const auto theme = item["theme"].get<std::string>();
            if (theme == "light") icon.theme = neomcp::IconTheme::light;
            else if (theme == "dark") icon.theme = neomcp::IconTheme::dark;
        }
        out.push_back(std::move(icon));
    }
    return out;
}

neomcp::ToolDefinition to_neomcp_tool_definition(const ToolDefinition& def) {
    neomcp::ToolDefinition out;
    out.name = def.name;
    if (!def.title.empty()) out.title = def.title;
    if (!def.description.empty()) out.description = def.description;
    out.input_schema = to_neomcp_json(def.input_schema);
    if (!def.output_schema.is_null()) out.output_schema = to_neomcp_json(def.output_schema);
    if (def.annotations.is_object() && !def.annotations.empty()) {
        neomcp::ToolAnnotations ann;
        if (def.annotations.contains("title") && def.annotations["title"].is_string()) {
            ann.title = def.annotations["title"].get<std::string>();
        }
        if (def.annotations.contains("readOnlyHint") && def.annotations["readOnlyHint"].is_boolean()) {
            ann.read_only_hint = def.annotations["readOnlyHint"].get<bool>();
        }
        if (def.annotations.contains("destructiveHint") && def.annotations["destructiveHint"].is_boolean()) {
            ann.destructive_hint = def.annotations["destructiveHint"].get<bool>();
        }
        if (def.annotations.contains("idempotentHint") && def.annotations["idempotentHint"].is_boolean()) {
            ann.idempotent_hint = def.annotations["idempotentHint"].get<bool>();
        }
        if (def.annotations.contains("openWorldHint") && def.annotations["openWorldHint"].is_boolean()) {
            ann.open_world_hint = def.annotations["openWorldHint"].get<bool>();
        }
        out.annotations = std::move(ann);
    }
    if (def.execution.is_object() && def.execution.contains("taskSupport") &&
        def.execution["taskSupport"].is_string()) {
        const auto mode = def.execution["taskSupport"].get<std::string>();
        if (mode == "forbidden") out.task_support = neomcp::TaskSupport::forbidden;
        else if (mode == "optional") out.task_support = neomcp::TaskSupport::optional;
        else if (mode == "required") out.task_support = neomcp::TaskSupport::required;
    }
    out.icons = to_neomcp_icons(def.icons);
    if (def.meta.is_object() && !def.meta.empty()) {
        out.meta = to_neomcp_json(def.meta);
    }
    return out;
}

template <typename ValuePtr>
class BoundedMcpLruCache {
public:
    explicit BoundedMcpLruCache(std::size_t max_entries) noexcept : max_entries_(max_entries) {}

    ValuePtr find(const std::string& key) {
        std::lock_guard lock(mutex_);
        const auto      it = index_.find(key);
        if (it == index_.end()) return {};
        lru_.splice(lru_.begin(), lru_, it->second);
        return it->second->second;
    }

    ValuePtr insert(std::string key, ValuePtr value) {
        std::lock_guard lock(mutex_);
        if (const auto it = index_.find(key); it != index_.end()) {
            it->second->second = value;
            lru_.splice(lru_.begin(), lru_, it->second);
            return value;
        }
        if (lru_.size() >= max_entries_) {
            index_.erase(lru_.back().first);
            lru_.pop_back();
        }
        lru_.emplace_front(key, value);
        index_.emplace(std::move(key), lru_.begin());
        return value;
    }

    void clear() noexcept {
        std::lock_guard lock(mutex_);
        index_.clear();
        lru_.clear();
    }

private:
    using Entry = std::pair<std::string, ValuePtr>;
    std::size_t                                                      max_entries_;
    std::mutex                                                       mutex_;
    std::list<Entry>                                                 lru_;
    std::unordered_map<std::string, typename std::list<Entry>::iterator> index_;
};

struct ValidatedToolSpec {
    ToolDefinition                                        definition;
    std::shared_ptr<const neomcp::json_schema::Validator> input_validator;
    std::shared_ptr<const neomcp::json_schema::Validator> output_validator;
    neomcp::ToolDefinition                                neomcp_definition;
};

constexpr std::size_t kMaxMcpCacheEntries = 512;

BoundedMcpLruCache<std::shared_ptr<const neomcp::json_schema::Validator>>&
schema_validator_cache() noexcept {
    static auto* const cache =
        new BoundedMcpLruCache<std::shared_ptr<const neomcp::json_schema::Validator>>(
            kMaxMcpCacheEntries);
    return *cache;
}

BoundedMcpLruCache<std::shared_ptr<const ValidatedToolSpec>>& validated_tool_spec_cache() noexcept {
    static auto* const cache =
        new BoundedMcpLruCache<std::shared_ptr<const ValidatedToolSpec>>(kMaxMcpCacheEntries);
    return *cache;
}

std::atomic<std::uint64_t> g_mcp_schema_validator_cache_misses{0};
std::atomic<std::uint64_t> g_mcp_tool_spec_cache_misses{0};

std::optional<std::string> strict_cache_key(const json& value) {
    if (json_needs_sanitize(value)) return std::nullopt;
    try {
        std::string dumped = value.dump();
        if (dumped.empty()) return std::nullopt;
        return dumped;
    } catch (const json::type_error&) {
        return std::nullopt;
    }
}

std::shared_ptr<const neomcp::json_schema::Validator>
cached_compile_object_schema(const json& schema, const char* field) {
    require_object_schema(schema, field);
    std::optional<std::string> cache_key = strict_cache_key(schema);
    if (cache_key) {
        if (auto cached = schema_validator_cache().find(*cache_key)) {
            return cached;
        }
        g_mcp_schema_validator_cache_misses.fetch_add(1, std::memory_order_relaxed);
    }
    auto compiled =
        std::make_shared<const neomcp::json_schema::Validator>(compile_object_schema(schema, field));
    if (cache_key) {
        return schema_validator_cache().insert(std::move(*cache_key), std::move(compiled));
    }
    return compiled;
}

std::shared_ptr<const ValidatedToolSpec> cached_validated_tool_spec(ToolDefinition definition) {
    if (!valid_tool_name(definition.name)) {
        throw std::invalid_argument(
            "MCP tool name must be 1 to 128 characters of A-Z, a-z, 0-9, '_', '-' and '.': " +
            json(definition.name).dump());
    }
    if (definition.input_schema.is_object() && definition.input_schema.empty()) {
        definition.input_schema = json{{"type", "object"}};
    }
    const json                 normalized_json = definition.to_json();
    std::optional<std::string> spec_key        = strict_cache_key(normalized_json);
    if (spec_key) {
        if (auto cached = validated_tool_spec_cache().find(*spec_key)) {
            return cached;
        }
        g_mcp_tool_spec_cache_misses.fetch_add(1, std::memory_order_relaxed);
    }
    definition           = ToolDefinition::from_json(normalized_json);
    auto input_validator = cached_compile_object_schema(definition.input_schema, "inputSchema");
    std::shared_ptr<const neomcp::json_schema::Validator> output_validator;
    if (!definition.output_schema.is_null()) {
        output_validator = cached_compile_object_schema(definition.output_schema, "outputSchema");
    }
    auto neomcp_definition = to_neomcp_tool_definition(definition);
    auto spec              = std::make_shared<const ValidatedToolSpec>(ValidatedToolSpec{
        std::move(definition),
        std::move(input_validator),
        std::move(output_validator),
        std::move(neomcp_definition),
    });
    if (spec_key) {
        return validated_tool_spec_cache().insert(std::move(*spec_key), std::move(spec));
    }
    return spec;
}

std::optional<neomcp::ContentAnnotations> to_neomcp_content_annotations(const json& obj) {
    if (!obj.contains("annotations") || !obj["annotations"].is_object()) return std::nullopt;
    const auto& src = obj["annotations"];
    neomcp::ContentAnnotations ann;
    if (src.contains("audience") && src["audience"].is_array()) {
        for (std::size_t i = 0; i < src["audience"].size(); ++i) {
            if (!src["audience"][i].is_string()) continue;
            const auto role = src["audience"][i].get<std::string>();
            if (role == "user") ann.audience.push_back(neomcp::Role::user);
            else if (role == "assistant") ann.audience.push_back(neomcp::Role::assistant);
        }
    }
    if (src.contains("priority") && src["priority"].is_number()) {
        ann.priority = src["priority"].get<double>();
    }
    if (src.contains("lastModified") && src["lastModified"].is_string()) {
        ann.last_modified = src["lastModified"].get<std::string>();
    }
    return ann;
}

neomcp::json copy_extra_members(const json& block, std::initializer_list<std::string_view> known) {
    neomcp::json extra = neomcp::json::object();
    for (auto it = block.begin(); it != block.end(); ++it) {
        const std::string key = it.key();
        if (std::find(known.begin(), known.end(), key) == known.end()) {
            extra[key] = to_neomcp_json(it.value());
        }
    }
    return extra;
}

neomcp::ContentBlock to_neomcp_content_block(const json& block) {
    if (!block.is_object()) {
        neomcp::TextContent text;
        text.text = safe_dump(block);
        return text;
    }
    const auto type        = block.value("type", "");
    auto       annotations = to_neomcp_content_annotations(block);
    std::optional<neomcp::json> meta;
    if (block.contains("_meta") && block["_meta"].is_object()) {
        meta = to_neomcp_json(block["_meta"]);
    }

    if (type == "image") {
        neomcp::ImageContent img;
        img.data        = block.value("data", "");
        img.mime_type   = block.value("mimeType", "");
        img.annotations = std::move(annotations);
        img.meta        = std::move(meta);
        img.extra       = copy_extra_members(block, {"type", "data", "mimeType", "annotations", "_meta"});
        return img;
    }
    if (type == "audio") {
        neomcp::AudioContent audio;
        audio.data        = block.value("data", "");
        audio.mime_type   = block.value("mimeType", "");
        audio.annotations = std::move(annotations);
        audio.meta        = std::move(meta);
        audio.extra       = copy_extra_members(block, {"type", "data", "mimeType", "annotations", "_meta"});
        return audio;
    }
    if (type == "resource_link") {
        neomcp::ResourceLink link;
        link.uri  = block.value("uri", "");
        link.name = block.value("name", "");
        if (block.contains("title") && block["title"].is_string()) link.title = block["title"].get<std::string>();
        if (block.contains("description") && block["description"].is_string()) {
            link.description = block["description"].get<std::string>();
        }
        if (block.contains("mimeType") && block["mimeType"].is_string()) {
            link.mime_type = block["mimeType"].get<std::string>();
        }
        if (block.contains("size") && block["size"].is_number_unsigned()) {
            link.size = block["size"].get<std::uint64_t>();
        } else if (block.contains("size") && block["size"].is_number_integer() &&
                   block["size"].get<std::int64_t>() >= 0) {
            link.size = static_cast<std::uint64_t>(block["size"].get<std::int64_t>());
        }
        if (block.contains("icons")) link.icons = to_neomcp_icons(block["icons"]);
        link.annotations = std::move(annotations);
        link.meta        = std::move(meta);
        link.extra       = copy_extra_members(
            block, {"type", "uri", "name", "title", "description", "mimeType", "size", "icons", "annotations", "_meta"});
        return link;
    }
    if (type == "resource" && block.contains("resource") && block["resource"].is_object()) {
        const auto&              res = block["resource"];
        neomcp::EmbeddedResource embedded;
        std::optional<neomcp::json> res_meta;
        if (res.contains("_meta") && res["_meta"].is_object()) res_meta = to_neomcp_json(res["_meta"]);
        std::optional<std::string> mime;
        if (res.contains("mimeType") && res["mimeType"].is_string()) mime = res["mimeType"].get<std::string>();
        if (res.contains("blob") && res["blob"].is_string()) {
            neomcp::BlobResourceContents blob;
            blob.uri       = res.value("uri", "");
            blob.mime_type = std::move(mime);
            blob.blob      = res["blob"].get<std::string>();
            blob.meta      = std::move(res_meta);
            embedded.resource = std::move(blob);
        } else {
            neomcp::TextResourceContents text;
            text.uri       = res.value("uri", "");
            text.mime_type = std::move(mime);
            text.text      = ::neograph::detail::valid_utf8(res.value("text", ""));
            text.meta      = std::move(res_meta);
            embedded.resource = std::move(text);
        }
        embedded.annotations = std::move(annotations);
        embedded.meta        = std::move(meta);
        embedded.extra       = copy_extra_members(block, {"type", "resource", "annotations", "_meta"});
        return embedded;
    }

    neomcp::TextContent text;
    if (type == "text" && block.contains("text") && block["text"].is_string()) {
        text.text = ::neograph::detail::valid_utf8(block["text"].get<std::string>());
    } else {
        text.text = safe_dump(block);
    }
    text.annotations = std::move(annotations);
    text.meta        = std::move(meta);
    if (type == "text") {
        text.extra = copy_extra_members(block, {"type", "text", "annotations", "_meta"});
    }
    return text;
}

neomcp::ToolResult to_neomcp_tool_result(const json& res_json) {
    neomcp::ToolResult out;
    if (res_json.contains("content") && res_json["content"].is_array()) {
        const auto& arr = res_json["content"];
        out.content.reserve(arr.size());
        for (std::size_t i = 0; i < arr.size(); ++i) {
            out.content.push_back(to_neomcp_content_block(arr[i]));
        }
    }
    if (res_json.contains("structuredContent") && !res_json["structuredContent"].is_null()) {
        out.structured_content = to_neomcp_json(res_json["structuredContent"]);
    }
    out.is_error = res_json.value("isError", false);
    if (res_json.contains("_meta") && res_json["_meta"].is_object() && !res_json["_meta"].empty()) {
        out.meta = to_neomcp_json(res_json["_meta"]);
    }
    return out;
}

neomcp::ToolResult to_neomcp_failure_result(std::string message, const graph::FailureVerdict& verdict) {
    neomcp::ToolResult result;
    neomcp::TextContent block;
    block.text = ::neograph::detail::valid_utf8(std::move(message));
    result.content.push_back(std::move(block));
    result.is_error = true;
    result.meta     = neomcp::json{{"io.neograph/failure",
                                {{"code", verdict.code},
                                 {"retryable", verdict.retryable},
                                 {"retryable_by_class", verdict.retryable_by_class}}}};
    return result;
}

void throw_mapped_failure(const std::exception_ptr& error, const graph::CancelToken& cancel, bool stopping) {
    auto verdict = graph::classify_failure(error, &cancel);
    if (stopping && cancel.is_cancelled()) {
        throw neomcp::ApplicationError(kServerError, "MCP server is stopping",
                                       neomcp::json{{"code", "NG.Cancelled"}});
    }
    const auto message = ::neograph::detail::valid_utf8(::neograph::detail::public_failure_message(verdict));
    switch (verdict.failure_class) {
    case graph::NodeFailureClass::Cancelled: {
        // neomcp forbids -32603 in ApplicationError; emit a private sentinel and restore in OutputSink.
        throw neomcp::ApplicationError(
            kSentinelOverrideCode, message,
            neomcp::json{{"__ng_override_code", kInternalError},
                         {"__ng_override_data", {{"code", verdict.code}}}});
    }
    case graph::NodeFailureClass::HookBlocked: {
        neomcp::json data{{"code", verdict.code}};
        try {
            if (verdict.signal) std::rethrow_exception(verdict.signal);
        } catch (const HookBoundaryBlocked& blocked) {
            data["invocation_id"] = blocked.invocation_id();
            data["state"]         = std::string(to_string(blocked.state()));
        } catch (...) {
        }
        throw neomcp::ApplicationError(kHookBlocked, message, std::move(data));
    }
    case graph::NodeFailureClass::Interrupted: {
        neomcp::json data{{"code", verdict.code}};
        try {
            if (verdict.signal) std::rethrow_exception(verdict.signal);
        } catch (const graph::NodeInterrupt& interrupt) {
            data["reason"] = ::neograph::detail::valid_utf8(interrupt.reason());
            data["value"]  = to_neomcp_json(interrupt.value());
        } catch (...) {
        }
        throw neomcp::ApplicationError(kInterrupted, message, std::move(data));
    }
    default:
        return;
    }
}

thread_local const void* g_active_worker_impl = nullptr;

struct ActiveWorkerScope {
    const void* prev;
    explicit ActiveWorkerScope(const void* current) noexcept : prev(g_active_worker_impl) {
        g_active_worker_impl = current;
    }
    ~ActiveWorkerScope() { g_active_worker_impl = prev; }
};

std::function<void(neomcp::Output)> make_output_sink_helper(void* ctx, void (*thunk)(void*, neomcp::Output)) {
    return [ctx, thunk](neomcp::Output out) { thunk(ctx, std::move(out)); };
}

std::function<void()> make_delivery_task(std::function<void(std::optional<json>)> deliver,
                                       std::optional<json> payload) {
    return [deliver = std::move(deliver), payload = std::move(payload)]() mutable {
        try {
            deliver(std::move(payload));
        } catch (...) {
        }
    };
}

std::thread spawn_stop_thread_helper(void* ctx, void (*thunk)(void*)) {
    return std::thread([ctx, thunk] { thunk(ctx); });
}

} // namespace

struct MCPServer::Impl {
    struct RegisteredTool {
        std::shared_ptr<const ValidatedToolSpec> spec;
        ToolHandler                              handler;
        RawToolHandler                           raw_handler;
    };

    /// Where a deferred outcome goes: a response, or nullopt for none.
    using Deliver = std::function<void(std::optional<json>)>;

    /// What process() knows when it returns: the response (null for none), or
    /// that the outcome reaches its Deliver later.
    struct Outcome {
        bool deferred = false;
        json response;
    };

    /// A JSON-RPC batch whose tool calls run: one array once every message
    /// has its outcome. `outstanding` counts the messages still to settle and
    /// the dispatch itself until every message was given to the server.
    struct Batch {
        std::mutex              mu;
        json                    responses   = json::array();
        std::size_t             outstanding = 1;
        Deliver                 deliver;

        bool add(std::optional<json> response) {
            std::lock_guard lk(mu);
            if (response && !response->is_null()) responses.push_back(std::move(*response));
            return --outstanding == 0;
        }
        std::optional<json> answer() {
            std::lock_guard lk(mu);
            if (responses.empty()) return std::nullopt;
            return responses;
        }
    };

    struct CallSlot {
        bool                  entered = false;
        bool                  exited  = false;
        std::function<void()> deferred_end_deliver;
    };

    struct PendingUnit {
        Deliver              deliver;
        bool                 is_tool_call = false;
        bool                 in_receive   = false;
        std::thread::id      reader_thread;
        std::uint64_t        call_seq        = 0;
        bool                 inline_captured = false;
        std::optional<json>  inline_response;
    };

    struct RawResultEntry {
        json                                payload;
        std::shared_ptr<graph::CancelToken> cancel;
    };

    explicit Impl(MCPServerConfig value) : config(std::move(value)) {
        std::random_device rd;
        std::uint64_t      seed = (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd());
        seed ^= static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        seed ^= reinterpret_cast<std::uintptr_t>(this);
        std::ostringstream oss;
        oss << "__ng_raw_result:" << std::hex << std::setw(16) << std::setfill('0') << seed << ":";
        raw_result_prefix = oss.str();
    }

    MCPServerConfig config;

    mutable std::mutex version_mu;
    std::string        negotiated_version;
    std::string        raw_result_prefix;
    std::atomic<bool>  initialize_seen{false};
    std::atomic<bool>  initialize_completed{false};
    std::atomic<bool>  operational{false};
    std::atomic<bool>  running{false};
    std::atomic<bool>  stopping{false};

    std::mutex                        tools_mu;
    std::map<std::string, RegisteredTool> tools;
    std::map<std::string, MethodHandler>  methods;
    json                              extensions        = json::object();
    json                              client_extensions = json::object();

    struct Sinks {
        ResponseSink   response;
        NoResponseSink no_response;
    };
    std::shared_ptr<const Sinks> sinks;

    // Lifecycle & backend ownership. Lock order (never nest in reverse):
    //   session_receive_mu -> lifecycle_mu -> units_mu / tools_mu / raw_results_mu.
    // Deliver / user callbacks NEVER execute while holding any of these mutexes.
    std::mutex                       session_receive_mu;
    std::mutex                       run_wake_mu;
    int                              stop_wake_fd = -1;
    std::mutex                       stop_join_mu;
    std::mutex                       stop_mu;
    std::condition_variable          stop_cv;
    bool                             stop_in_progress = false;
    bool                             stop_done        = false;
    std::thread::id                  stop_owner{};
    std::thread                      async_stop_thread;
    std::mutex                       lifecycle_mu;
    std::unique_ptr<neomcp::Server>  backend_server;
    std::shared_ptr<neomcp::Session> backend_session;

    // Guarded by units_mu: allows synchronous deliveries triggered inside receive()/close()
    // on the receiving thread to run after session_receive_mu is released.
    std::mutex                                                      units_mu;
    std::thread::id                                                 receiving_thread;
    std::vector<std::function<void()>>                              deferred_callbacks;
    neomcp::UnitId                                                  next_unit_id = 1;
    std::unordered_map<neomcp::UnitId, std::shared_ptr<PendingUnit>> pending_units;

    std::mutex                                         raw_results_mu;
    std::uint64_t                                      next_raw_token = 1;
    std::unordered_map<std::string, RawResultEntry>    raw_results;

    std::mutex                                                call_slots_mu;
    std::uint64_t                                             next_call_seq = 1;
    std::unordered_map<std::uint64_t, std::shared_ptr<CallSlot>> call_slots;

    std::string protocol_version() const {
        std::lock_guard lk(version_mu);
        return negotiated_version;
    }

    void emit(const json& envelope) noexcept {
        try {
            auto current = std::atomic_load_explicit(&sinks, std::memory_order_acquire);
            if (current && current->response) current->response(envelope);
        } catch (...) {
            // A transport failure cannot safely be reported through itself.
        }
    }

    void end_without_response(const json& id) noexcept {
        try {
            auto current = std::atomic_load_explicit(&sinks, std::memory_order_acquire);
            if (current && current->no_response) current->no_response(id);
        } catch (...) {
        }
    }

    Deliver to_sinks(const json& message) {
        const json id = message.is_object() && message.contains("id") ? message["id"] : json();
        return [this, id](std::optional<json> outcome) {
            if (outcome) emit(*outcome);
            else if (!id.is_null()) end_without_response(id);
        };
    }

    static bool has_batches(const std::string& version) {
        return version == "2025-03-26" || version == "2024-11-05";
    }

    static RegisteredTool validated_definition(ToolDefinition definition) {
        RegisteredTool reg;
        reg.spec = cached_validated_tool_spec(std::move(definition));
        return reg;
    }

    void prune_cancelled_raw_results() {
        std::lock_guard lk(raw_results_mu);
        for (auto it = raw_results.begin(); it != raw_results.end();) {
            if (!it->second.cancel || it->second.cancel->is_cancelled()) {
                it = raw_results.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::string store_raw_result(json payload, std::shared_ptr<graph::CancelToken> cancel) {
        std::lock_guard lk(raw_results_mu);
        if (!cancel) {
            throw std::runtime_error("missing MCP tool cancellation token");
        }
        cancel->throw_if_cancelled("after tool execution");
        const std::string token = std::to_string(next_raw_token++);
        raw_results.emplace(token, RawResultEntry{std::move(payload), std::move(cancel)});
        return token;
    }

    std::optional<json> take_raw_result(const std::string& token) {
        std::lock_guard lk(raw_results_mu);
        auto            it = raw_results.find(token);
        if (it == raw_results.end()) return std::nullopt;
        json payload = std::move(it->second.payload);
        raw_results.erase(it);
        return payload;
    }

    void normalize_wire_response(json& msg) {
        if (!msg.is_object()) return;

        // MCP-S-07: an error response must never carry "id": null.
        if (msg.contains("error") && msg.contains("id") && msg["id"].is_null()) {
            msg = without(msg, {"id"});
        }

        // Unwrap raw tool results passed through the error-sentinel bridge.
        if (msg.contains("result") && msg["result"].is_object()) {
            const auto& result = msg["result"];
            if (result.value("isError", false) && result.contains("content") && result["content"].is_array() &&
                result["content"].size() == 1 && result["content"][0].is_object() &&
                result["content"][0].value("type", "") == "text") {
                const auto text = result["content"][0].value("text", "");
                if (text.rfind(raw_result_prefix, 0) == 0) {
                    const auto token = text.substr(raw_result_prefix.size());
                    if (auto raw = take_raw_result(token)) {
                        msg["result"] = std::move(*raw);
                    }
                }
            }
            return;
        }

        if (!msg.contains("error") || !msg["error"].is_object()) return;
        json      err  = msg["error"];
        const int code = err.value("code", 0);

        // Restore handler CancelledException (-32603 with {"code": "NG.Cancelled"}).
        if (code == kSentinelOverrideCode && err.contains("data") && err["data"].is_object() &&
            err["data"].contains("__ng_override_code")) {
            err["code"] = err["data"]["__ng_override_code"];
            if (err["data"].contains("__ng_override_data")) {
                err["data"] = err["data"]["__ng_override_data"];
            } else {
                err = without(err, {"data"});
            }
            msg["error"] = std::move(err);
            return;
        }

        if (code == kInternalError) {
            if (err.contains("data") && err["data"].is_object() &&
                err["data"].value("reason", "") == "busy") {
                const std::size_t capacity = config.max_concurrent_calls + config.max_pending_calls;
                err["code"]                = kServerError;
                err["message"]             = "MCP tool queue is full";
                err["data"]                = {{"capacity", capacity}};
                msg["error"]               = std::move(err);
                return;
            }
            if (stopping.load(std::memory_order_acquire)) {
                err["code"]    = kServerError;
                err["message"] = "MCP server is stopping";
                err["data"]    = {{"code", "NG.Cancelled"}};
                msg["error"]   = std::move(err);
                return;
            }
        }
    }

    static bool is_immediate_call_refusal(const json& msg) {
        if (!msg.is_object() || !msg.contains("error") || !msg["error"].is_object()) return false;
        const int code = msg["error"].value("code", 0);
        return code == -32600 || code == -32602 || code == kServerError;
    }

    static void on_output_thunk(void* ctx, neomcp::Output output) {
        static_cast<Impl*>(ctx)->handle_session_output(std::move(output));
    }

    void handle_session_output(neomcp::Output output) {
        if (!output.unit) return;
        if (output.kind == neomcp::OutputKind::notification || output.kind == neomcp::OutputKind::request) {
            return;
        }

        std::shared_ptr<PendingUnit> unit;
        std::optional<json>          parsed;
        if (output.kind == neomcp::OutputKind::response) {
            parsed = json::parse(output.line);
            normalize_wire_response(*parsed);
        }

        const auto this_thread = std::this_thread::get_id();
        std::function<void()> async_delivery;
        std::uint64_t         ended_call_seq  = 0;
        bool                  queued_deferred = false;
        {
            std::lock_guard lk(units_mu);
            auto            it = pending_units.find(*output.unit);
            if (it == pending_units.end()) return;
            unit = it->second;
            pending_units.erase(it);
            ended_call_seq = unit->is_tool_call ? unit->call_seq : 0;

            if (output.kind == neomcp::OutputKind::end) {
                if (unit->in_receive && !unit->is_tool_call && this_thread == unit->reader_thread) {
                    unit->inline_captured = true;
                    unit->inline_response = std::nullopt;
                    return;
                }
            } else {
                const bool capture_inline =
                    unit->in_receive && this_thread == unit->reader_thread &&
                    (!unit->is_tool_call || is_immediate_call_refusal(*parsed));
                if (capture_inline) {
                    unit->inline_captured = true;
                    unit->inline_response = std::move(parsed);
                    if (ended_call_seq != 0) {
                        std::lock_guard clk(call_slots_mu);
                        call_slots.erase(ended_call_seq);
                    }
                    return;
                }
            }
            if (unit->deliver) {
                async_delivery = make_delivery_task(std::move(unit->deliver), std::move(parsed));
            }
            if (output.kind == neomcp::OutputKind::end && ended_call_seq != 0) {
                bool held_by_handler = false;
                {
                    std::lock_guard clk(call_slots_mu);
                    if (auto cit = call_slots.find(ended_call_seq); cit != call_slots.end()) {
                        if (cit->second->entered && !cit->second->exited) {
                            cit->second->deferred_end_deliver = std::move(async_delivery);
                            held_by_handler                   = true;
                        } else {
                            call_slots.erase(cit);
                        }
                    }
                }
                if (held_by_handler) {
                    async_delivery = nullptr;
                }
            } else if (ended_call_seq != 0) {
                std::lock_guard clk(call_slots_mu);
                call_slots.erase(ended_call_seq);
            }
            if (async_delivery && this_thread == receiving_thread) {
                deferred_callbacks.push_back(std::move(async_delivery));
                queued_deferred = true;
            }
        }

        if (output.kind == neomcp::OutputKind::end) {
            prune_cancelled_raw_results();
        }
        if (queued_deferred || !async_delivery) return;
        ActiveWorkerScope worker_scope(this);
        async_delivery();
    }

    neomcp::ServerOptions build_server_options() const {
        neomcp::ServerOptions opts;
        opts.name    = config.server_info.at("name").get<std::string>();
        opts.version = config.server_info.at("version").get<std::string>();
        if (config.server_info.contains("title") && config.server_info["title"].is_string()) {
            opts.title = config.server_info["title"].get<std::string>();
        }
        if (config.server_info.contains("description") && config.server_info["description"].is_string()) {
            opts.description = config.server_info["description"].get<std::string>();
        }
        if (config.server_info.contains("websiteUrl") && config.server_info["websiteUrl"].is_string()) {
            opts.website_url = config.server_info["websiteUrl"].get<std::string>();
        }
        if (config.server_info.contains("icons")) {
            opts.icons = to_neomcp_icons(config.server_info["icons"]);
        }
        if (!config.instructions.empty()) {
            opts.instructions = config.instructions;
        }
        opts.profiles             = facade_server_profiles();
        opts.max_concurrent_calls = config.max_concurrent_calls;
        opts.max_pending_calls    = config.max_pending_calls;
        opts.max_coroutine_calls  = std::max<std::size_t>(64, config.max_concurrent_calls + config.max_pending_calls);
        // Align neomcp's internal message bound with max_frame_bytes plus headroom for
        // safe_dump() re-serialization expansion (e.g., compact ,1e20 (5B) -> fixed
        // ,100000000000000000000.0 (24B, 4.8x) in json.cpp for dot_ofs <= 21) and
        // NeoGraph's internal _meta sequence tag injected in dispatch_session().
        constexpr std::size_t kMaxSize = (std::numeric_limits<std::size_t>::max)();
        const std::size_t     expanded_limit =
            config.max_frame_bytes > (kMaxSize - kBackendMetaHeadroomBytes) / kSafeDumpExpansionFactor
                ? kMaxSize
                : (config.max_frame_bytes * kSafeDumpExpansionFactor) + kBackendMetaHeadroomBytes;
        opts.max_message_bytes    = (std::max)(opts.max_message_bytes, expanded_limit);
        opts.include_server_info  = false;
        opts.expose_error_details = false;
        return opts;
    }

    std::shared_ptr<neomcp::Session> create_backend(const json& client_ext) {
        auto server = std::make_unique<neomcp::Server>(build_server_options());

        std::map<std::string, RegisteredTool> tools_snapshot;
        {
            std::lock_guard lk(tools_mu);
            tools_snapshot = tools;
        }

        for (const auto& [name, reg] : tools_snapshot) {
            (void)name;
            auto nm_def = reg.spec->neomcp_definition;
            server->tool(
                std::move(nm_def),
                [this, reg, client_ext](const neomcp::json& nm_args, neomcp::Context& ctx) -> neomcp::ToolResult {
                    ActiveWorkerScope         worker_scope(this);
                    std::uint64_t             call_seq = 0;
                    std::shared_ptr<CallSlot> call_slot;
                    if (ctx.request_meta().is_object() && ctx.request_meta().contains("__ng_call_seq") &&
                        ctx.request_meta()["__ng_call_seq"].is_number_unsigned()) {
                        call_seq = ctx.request_meta()["__ng_call_seq"].get<std::uint64_t>();
                    }
                    if (call_seq != 0) {
                        std::lock_guard clk(call_slots_mu);
                        if (auto cit = call_slots.find(call_seq); cit != call_slots.end()) {
                            call_slot          = cit->second;
                            call_slot->entered = true;
                        }
                    }
                    struct CallExitGuard {
                        Impl&                     self;
                        std::uint64_t             seq;
                        std::shared_ptr<CallSlot> slot;
                        ~CallExitGuard() {
                            if (!slot) return;
                            std::function<void()> deferred_end;
                            {
                                std::lock_guard clk(self.call_slots_mu);
                                slot->exited = true;
                                deferred_end = std::move(slot->deferred_end_deliver);
                                self.call_slots.erase(seq);
                            }
                            if (deferred_end) deferred_end();
                        }
                    } exit_guard{*this, call_seq, call_slot};

                    auto               cancel = std::make_shared<graph::CancelToken>();
                    std::stop_callback stop_cb(ctx.stop_token(), [cancel] { cancel->cancel(); });
                    if (ctx.cancelled()) cancel->cancel();

                    std::exception_ptr failure;
                    try {
                        const json args = to_neograph_json(nm_args);
                        cancel->throw_if_cancelled("before tool execution");

                        if (reg.raw_handler) {
                            json meta = ctx.request_meta().is_object()
                                            ? without(to_neograph_json(ctx.request_meta()), {"__ng_call_seq"})
                                            : json::object();
                            meta["io.neograph/negotiatedExtensions"] = client_ext;
                            json raw_res = reg.raw_handler(args, cancel, meta);
                            if (!raw_res.is_object()) {
                                throw std::invalid_argument("raw MCP tool handler must return an object");
                            }
                            cancel->throw_if_cancelled("after tool execution");
                            const auto token = store_raw_result(
                                ensure_valid_utf8_json(shaped_call_result(raw_res, ctx.revision(), true)),
                                cancel);
                            neomcp::ToolResult  bridge;
                            neomcp::TextContent tag;
                            tag.text = raw_result_prefix + token;
                            bridge.content.push_back(std::move(tag));
                            bridge.is_error = true;
                            return bridge;
                        }

                        auto result = reg.handler(args, cancel);
                        result      = CallToolResult::from_json(result.to_json());
                        if (!result.is_error && reg.spec->output_validator) {
                            std::string problem;
                            if (result.structured_content.is_null()) {
                                problem = "tool advertised outputSchema but returned no structuredContent";
                            } else {
                                auto issue =
                                    reg.spec->output_validator->validate(to_neomcp_json(result.structured_content));
                                if (issue) {
                                    problem = format_schema_issue("MCP tool structuredContent", *issue);
                                }
                            }
                            if (!problem.empty()) {
                                result      = tool_error("Tool result does not match its outputSchema: " + problem);
                                result.meta = json{{"io.neograph/failure",
                                                    {{"code", "NG.LogicError"},
                                                     {"retryable", false},
                                                     {"retryable_by_class", false}}}};
                            }
                        }
                        cancel->throw_if_cancelled("after tool execution");
                        const json shaped = shaped_call_result(result.to_json(), ctx.revision());
                        return to_neomcp_tool_result(shaped);
                    } catch (...) {
                        failure = std::current_exception();
                    }

                    throw_mapped_failure(failure, *cancel, stopping.load(std::memory_order_acquire));
                    auto       verdict = graph::classify_failure(failure, cancel.get());
                    const auto message = ::neograph::detail::public_failure_message(verdict);
                    return to_neomcp_failure_result(message, verdict);
                });
        }

        auto connected = server->connect_tagged(neomcp::profile::Transport::stdio,
                                                make_output_sink_helper(this, &Impl::on_output_thunk));
        if (auto* err = std::get_if<neomcp::CreateError>(&connected)) {
            throw std::runtime_error("Failed to create neomcp server session: " + err->message);
        }
        std::shared_ptr<neomcp::Session> session = std::move(std::get<std::unique_ptr<neomcp::Session>>(connected));

        bool is_stopping = false;
        {
            std::lock_guard lk(lifecycle_mu);
            is_stopping = stopping.load(std::memory_order_acquire);
            if (!is_stopping) {
                backend_server  = std::move(server);
                backend_session = session;
            }
        }
        if (is_stopping) {
            server.reset();
            with_session_receive([&] { session->close(); });
            return nullptr;
        }
        return session;
    }

    std::shared_ptr<neomcp::Session> active_session() {
        std::lock_guard lk(lifecycle_mu);
        return backend_session;
    }

    template <class Fn>
    auto with_session_receive(Fn&& fn) -> decltype(fn()) {
        std::vector<std::function<void()>> to_flush;
        struct Scope {
            Impl& self;
            explicit Scope(Impl& s) : self(s) {
                std::lock_guard lk(self.units_mu);
                self.receiving_thread = std::this_thread::get_id();
            }
            void release(std::vector<std::function<void()>>& out) noexcept {
                std::lock_guard lk(self.units_mu);
                self.receiving_thread = std::thread::id{};
                out.swap(self.deferred_callbacks);
            }
            ~Scope() {
                std::lock_guard lk(self.units_mu);
                self.receiving_thread = std::thread::id{};
            }
        };

        auto flush = [](std::vector<std::function<void()>>& fns) {
            for (auto& fn_cb : fns) fn_cb();
        };

        if constexpr (std::is_void_v<decltype(fn())>) {
            try {
                std::lock_guard rlk(session_receive_mu);
                Scope           scope(*this);
                fn();
                scope.release(to_flush);
            } catch (...) {
                {
                    std::lock_guard lk(units_mu);
                    to_flush.swap(deferred_callbacks);
                }
                flush(to_flush);
                throw;
            }
            flush(to_flush);
        } else {
            decltype(fn()) result;
            try {
                std::lock_guard rlk(session_receive_mu);
                Scope           scope(*this);
                result = fn();
                scope.release(to_flush);
            } catch (...) {
                {
                    std::lock_guard lk(units_mu);
                    to_flush.swap(deferred_callbacks);
                }
                flush(to_flush);
                throw;
            }
            flush(to_flush);
            return result;
        }
    }

    Outcome dispatch_session(const std::shared_ptr<neomcp::Session>& session,
                             const json& message,
                             bool is_tool_call,
                             Deliver deliver,
                             std::uint64_t call_seq = 0) {
        if (!session || stopping.load(std::memory_order_acquire)) {
            if (call_seq != 0) {
                std::lock_guard clk(call_slots_mu);
                call_slots.erase(call_seq);
            }
            return {false, rpc_error(kServerError, "MCP server is stopping", readable_id(message))};
        }

        const std::string line = safe_dump(message);
        auto              unit = std::make_shared<PendingUnit>();
        unit->deliver          = std::move(deliver);
        unit->is_tool_call     = is_tool_call;
        unit->in_receive       = true;
        unit->reader_thread    = std::this_thread::get_id();
        unit->call_seq         = call_seq;

        neomcp::UnitId unit_id = 0;
        {
            std::lock_guard lk(units_mu);
            unit_id = next_unit_id++;
            pending_units.emplace(unit_id, unit);
        }

        bool awaited = false;
        try {
            awaited = with_session_receive([&] { return session->receive(unit_id, line); });
        } catch (...) {
            {
                std::lock_guard lk(units_mu);
                pending_units.erase(unit_id);
            }
            if (call_seq != 0) {
                std::lock_guard clk(call_slots_mu);
                call_slots.erase(call_seq);
            }
            throw;
        }

        bool                captured = false;
        std::optional<json> inline_resp;
        {
            std::lock_guard lk(units_mu);
            unit->in_receive = false;
            captured         = unit->inline_captured;
            inline_resp      = std::move(unit->inline_response);
            if (!awaited && !captured) {
                pending_units.erase(unit_id);
            }
        }

        if (captured) {
            return {false, inline_resp ? std::move(*inline_resp) : json()};
        }
        if (!awaited) {
            if (call_seq != 0) {
                std::lock_guard clk(call_slots_mu);
                call_slots.erase(call_seq);
            }
            if (is_tool_call) {
                return {false, rpc_error(kServerError, "MCP server is stopping", readable_id(message),
                                         {{"code", "NG.Cancelled"}})};
            }
            return {false, rpc_error(kServerError, "MCP server is stopping", readable_id(message))};
        }
        return {true, json()};
    }

    void dispatch_notification(const std::shared_ptr<neomcp::Session>& session, const json& message) {
        if (!session || stopping.load(std::memory_order_acquire)) return;
        const std::string line    = safe_dump(message);
        neomcp::UnitId    unit_id = 0;
        {
            std::lock_guard lk(units_mu);
            unit_id = next_unit_id++;
        }
        with_session_receive([&] { static_cast<void>(session->receive(unit_id, line)); });
    }

    Outcome process(const json& message, Deliver deliver) {
        if (!message.is_array()) return process_single(message, std::move(deliver));
        const auto version = protocol_version();
        if (!has_batches(version)) {
            return {false, rpc_error(-32600,
                                     version.empty()
                                         ? "a JSON-RPC batch cannot initialize an MCP session"
                                         : "MCP " + version + " has no JSON-RPC batches",
                                     nullptr)};
        }
        if (message.empty()) return {false, rpc_error(-32600, "empty JSON-RPC batch", nullptr)};
        auto batch     = std::make_shared<Batch>();
        batch->deliver = std::move(deliver);
        bool any_deferred = false;
        for (std::size_t i = 0; i < message.size(); ++i) {
            const json element = message[i];
            {
                std::lock_guard lk(batch->mu);
                ++batch->outstanding;
            }
            if (element.is_array()) {
                batch->add(rpc_error(-32600, "a JSON-RPC batch cannot hold a batch", nullptr));
                continue;
            }
            Outcome outcome;
            try {
                outcome = process_single(element, [batch](std::optional<json> response) {
                    if (batch->add(std::move(response))) batch->deliver(batch->answer());
                });
            } catch (...) {
                batch->add(rpc_error(kInternalError, "Internal error", readable_id(element)));
                continue;
            }
            if (outcome.deferred) any_deferred = true;
            else batch->add(std::move(outcome.response));
        }
        const bool last = batch->add(std::nullopt);
        if (!any_deferred) {
            auto answer = batch->answer();
            return {false, answer ? std::move(*answer) : json()};
        }
        if (last) batch->deliver(batch->answer());
        return {true, json()};
    }

    Outcome process_single(const json& envelope, Deliver deliver) {
        if (!envelope.is_object() || !envelope.contains("jsonrpc") ||
            envelope["jsonrpc"] != json("2.0")) {
            return {false, rpc_error(-32600, "Invalid JSON-RPC 2.0 request", readable_id(envelope))};
        }
        if (!envelope.contains("method")) {
            if (envelope.contains("id") &&
                (envelope.contains("result") || envelope.contains("error"))) {
                return {};
            }
            return {false, rpc_error(-32600, "JSON-RPC request is missing method", readable_id(envelope))};
        }
        if (!envelope["method"].is_string()) {
            return {false, rpc_error(-32600, "JSON-RPC method must be a string", readable_id(envelope))};
        }

        const bool notification = !envelope.contains("id");
        json       id           = notification ? json(nullptr) : envelope["id"];
        if (!notification && !valid_request_id(id)) {
            return {false, rpc_error(-32600, "JSON-RPC id must be a string or integer", nullptr)};
        }
        const auto method = envelope["method"].get<std::string>();
        const json params = envelope.value("params", json(nullptr));

        if (notification) {
            if (method == "notifications/initialized") {
                if (initialize_completed.load(std::memory_order_acquire)) {
                    if (auto session = active_session()) {
                        dispatch_notification(session, envelope);
                        operational.store(true, std::memory_order_release);
                    }
                }
            } else if (method == "notifications/cancelled") {
                if (params.is_object() && params.contains("requestId") && valid_request_id(params["requestId"])) {
                    dispatch_notification(active_session(), envelope);
                }
            }
            return {};
        }

        if (method == "ping") {
            if (auto session = active_session()) {
                return dispatch_session(session, envelope, false, std::move(deliver));
            }
            return {false, rpc_result(json::object(), id)};
        }
        if (method == "initialize") return {false, handle_initialize(envelope, params, id)};
        if (!operational.load(std::memory_order_acquire)) {
            return {false, rpc_error(-32002, "MCP server is not initialized", id)};
        }
        if (method == "tools/list") return handle_tools_list(envelope, params, id, std::move(deliver));
        if (method == "tools/call") return handle_tools_call(envelope, params, id, std::move(deliver));

        MCPServer::MethodHandler extension_handler;
        json                     ext_snapshot;
        {
            std::lock_guard lk(tools_mu);
            auto            it = methods.find(method);
            if (it != methods.end()) extension_handler = it->second;
            ext_snapshot = client_extensions;
        }
        if (extension_handler) {
            try {
                json context = {{"extensions", ext_snapshot}};
                return {false, rpc_result(ensure_valid_utf8_json(extension_handler(params, context)), id)};
            } catch (const std::invalid_argument& error) {
                return {false, rpc_error(-32602, error.what(), id)};
            } catch (...) {
                return {false, rpc_error(kInternalError, "Internal error", id)};
            }
        }
        if (auto session = active_session()) {
            return dispatch_session(session, envelope, false, std::move(deliver));
        }
        return {false, rpc_error(-32601, "Method not found: " + method, id)};
    }

    json handle_initialize(const json& envelope, const json& params, const json& id) {
        if (initialize_seen.exchange(true, std::memory_order_acq_rel)) {
            return rpc_error(-32600, "MCP initialize may only be sent once", id);
        }
        if (!params.is_object() || !params.contains("protocolVersion") ||
            !params["protocolVersion"].is_string() || !params.contains("capabilities") ||
            !params["capabilities"].is_object() || !params.contains("clientInfo") ||
            !params["clientInfo"].is_object()) {
            initialize_seen.store(false, std::memory_order_release);
            return rpc_error(
                -32602, "initialize requires protocolVersion, capabilities, and clientInfo", id);
        }

        const auto client_capabilities = params.value("capabilities", json::object());
        const json client_ext          = client_capabilities.contains("extensions") &&
                                                client_capabilities["extensions"].is_object()
                                            ? client_capabilities["extensions"]
                                            : json::object();

        std::shared_ptr<neomcp::Session> session;
        try {
            session = create_backend(client_ext);
        } catch (...) {
            initialize_seen.store(false, std::memory_order_release);
            throw;
        }
        if (!session) {
            return rpc_error(kServerError, "MCP server is stopping", id);
        }

        Outcome init_outcome = dispatch_session(session, envelope, false, {});
        json    response     = std::move(init_outcome.response);
        if (!response.contains("result") || !response["result"].is_object()) {
            std::unique_ptr<neomcp::Server>  server_to_reset;
            std::shared_ptr<neomcp::Session> session_to_close;
            {
                std::lock_guard lk(lifecycle_mu);
                server_to_reset  = std::move(backend_server);
                session_to_close = std::move(backend_session);
            }
            server_to_reset.reset();
            if (session_to_close) {
                with_session_receive([&] { session_to_close->close(); });
                session_to_close.reset();
            }
            initialize_seen.store(false, std::memory_order_release);
            return response;
        }

        const auto version = response["result"].value("protocolVersion", std::string(MCP_PROTOCOL_VERSION));
        {
            std::lock_guard lk(version_mu);
            negotiated_version = version;
        }
        if (!response["result"].contains("capabilities") || !response["result"]["capabilities"].is_object()) {
            response["result"]["capabilities"] = json::object();
        }
        response["result"]["capabilities"]["tools"]["listChanged"] = false;
        {
            std::lock_guard lk(tools_mu);
            client_extensions = client_ext;
            if (!extensions.empty()) {
                response["result"]["capabilities"]["extensions"] = extensions;
            }
        }
        initialize_completed.store(true, std::memory_order_release);
        return response;
    }

    Outcome handle_tools_list(const json& envelope, const json& params, const json& id, Deliver deliver) {
        if (!params.is_null() && !params.is_object()) {
            return {false, rpc_error(-32602, "tools/list params must be an object", id)};
        }
        if (params.is_object() && params.contains("cursor")) {
            return {false, rpc_error(-32602, "tools/list cursor is invalid: this catalogue is unpaged", id)};
        }
        if (auto session = active_session()) {
            return dispatch_session(session, envelope, false, std::move(deliver));
        }
        return {false, rpc_error(kServerError, "MCP server is stopping", id)};
    }

    Outcome handle_tools_call(const json& envelope, const json& params, const json& id, Deliver deliver) {
        if (!params.is_object() || !params.contains("name") || !params["name"].is_string() ||
            params["name"].get<std::string>().empty()) {
            return {false, rpc_error(-32602, "tools/call requires a non-empty name", id)};
        }
        json arguments = params.value("arguments", json::object());
        if (!arguments.is_object()) {
            return {false, rpc_error(-32602, "tools/call arguments must be an object", id)};
        }
        json meta = params.value("_meta", json::object());
        if (!meta.is_object()) {
            return {false, rpc_error(-32602, "tools/call _meta must be an object", id)};
        }

        std::shared_ptr<const neomcp::json_schema::Validator> input_validator;
        const auto                                            name = params["name"].get<std::string>();
        {
            std::lock_guard lk(tools_mu);
            auto            it = tools.find(name);
            if (it == tools.end()) {
                return {false, rpc_error(-32602, "Unknown tool: " + name, id,
                                         {{"code", "NG.ToolNotFound"}})};
            }
            input_validator = it->second.spec->input_validator;
        }
        try {
            if (auto issue = input_validator->validate(to_neomcp_json(arguments))) {
                auto refused = tool_error(format_schema_issue("MCP tool arguments", *issue));
                refused.meta = json{{"io.neograph/failure",
                                     {{"code", "NG.InvalidRequest"},
                                      {"retryable", false},
                                      {"retryable_by_class", false}}}};
                return {false, rpc_result(refused.to_json(), id)};
            }
        } catch (const std::exception& e) {
            auto refused = tool_error(e.what());
            refused.meta = json{{"io.neograph/failure",
                                 {{"code", "NG.InvalidRequest"},
                                  {"retryable", false},
                                  {"retryable_by_class", false}}}};
            return {false, rpc_result(refused.to_json(), id)};
        }

        if (stopping.load(std::memory_order_acquire)) {
            return {false, rpc_error(kServerError, "MCP server is stopping", id)};
        }

        std::uint64_t call_seq = 0;
        {
            std::lock_guard clk(call_slots_mu);
            call_seq = next_call_seq++;
            call_slots.emplace(call_seq, std::make_shared<CallSlot>());
        }
        json forwarded_envelope      = envelope;
        json forwarded_params        = params;
        meta["__ng_call_seq"]        = call_seq;
        forwarded_params["_meta"]    = std::move(meta);
        forwarded_envelope["params"] = std::move(forwarded_params);
        return dispatch_session(active_session(), forwarded_envelope, true, std::move(deliver), call_seq);
    }
    static void finish_stop_thunk(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        {
            std::lock_guard lk(self->stop_mu);
            self->stop_owner = std::this_thread::get_id();
        }
        self->finish_teardown();
    }

    void finish_teardown() {
        struct StopDoneGuard {
            Impl& self;
            ~StopDoneGuard() {
                {
                    std::lock_guard lk(self.stop_mu);
                    self.stop_in_progress = false;
                    self.stop_done        = true;
                    self.stop_owner       = {};
                }
                self.stop_cv.notify_all();
            }
        } stop_done_guard{*this};

        std::unique_ptr<neomcp::Server> server_to_stop;
        {
            std::lock_guard lk(lifecycle_mu);
            server_to_stop = std::move(backend_server);
        }
        // Destroy backend_server while backend_session stays open so ServerCore::shutdown() cancels
        // in-flight handlers, fails queued calls, and joins all worker threads through OutputSink.
        server_to_stop.reset();

        std::shared_ptr<neomcp::Session> session_to_close;
        {
            std::lock_guard lk(lifecycle_mu);
            session_to_close = std::move(backend_session);
        }
        if (session_to_close) {
            with_session_receive([&] { session_to_close->close(); });
        }
        session_to_close.reset();

        {
            std::lock_guard lk(raw_results_mu);
            raw_results.clear();
        }
        {
            std::lock_guard lk(call_slots_mu);
            call_slots.clear();
        }
    }

    struct StdioOutputSink {
        std::ostream& out;
        std::mutex    mu;
        void          write(const json& message) {
            std::lock_guard lk(mu);
            out << safe_dump(message) << '\n';
            out.flush();
        }
    };

    void process_stdio_frame(MCPServer&       server,
                             std::string_view line,
                             LineStatus       status,
                             StdioOutputSink& sink) const {
        if (status == LineStatus::Oversized) {
            std::cerr << "neograph MCP stdio frame limit exceeded (max " << config.max_frame_bytes << " bytes)\n";
            sink.write(rpc_error(kInvalidRequest, "Invalid Request: frame exceeds max_frame_bytes", nullptr));
            return;
        }
        json message;
        try {
            message = json::parse(line);
        } catch (const json::parse_error& e) {
            std::cerr << "neograph MCP stdio parse error: " << e.what() << '\n';
            sink.write(rpc_error(kParseError, "Parse error", nullptr));
            return;
        }
        try {
            server.handle_message(message, [&sink](std::optional<json> outcome) {
                if (outcome) sink.write(*outcome);
            });
        } catch (const std::exception& e) {
            std::cerr << "neograph MCP stdio internal error: " << e.what() << '\n';
            sink.write(rpc_error(kInternalError, "Internal error", nullptr));
        }
    }

    template <class PumpFn>
    void run_stdio_loop(MCPServer& server, std::ostream& out, PumpFn&& pump) {
        if (running.exchange(true, std::memory_order_acq_rel)) {
            throw std::logic_error("MCP server run loop is already active");
        }
        // Output sink is declared before loop_guard so workers drained by server.stop()
        // never reference a destroyed mutex or ostream during unwind.
        StdioOutputSink sink{out, {}};

        struct RunLoopGuard {
            MCPServer&         server;
            std::atomic<bool>& running_flag;
            ~RunLoopGuard() noexcept {
                try {
                    server.stop();
                } catch (...) {
                }
                running_flag.store(false, std::memory_order_release);
            }
        } loop_guard{server, running};

        BoundedLineSplitter splitter(config.max_frame_bytes);
        const auto          deliver = [&](std::string_view line, LineStatus status) -> bool {
            process_stdio_frame(server, line, status, sink);
            return !stopping.load(std::memory_order_acquire);
        };
        std::forward<PumpFn>(pump)(splitter, deliver);
    }

    void run_istream(MCPServer& server, std::istream& in, std::ostream& out) {
        run_stdio_loop(server, out, [&](BoundedLineSplitter& splitter, const auto& deliver) {
            std::streambuf* sb = in.rdbuf();
            if (!sb || in.fail() || stopping.load(std::memory_order_acquire)) {
                return;
            }
            std::vector<char> read_buf(kStdioReadBufferBytes);
            while (!stopping.load(std::memory_order_acquire)) {
                const std::streamsize avail = sb->in_avail();
                if (avail < 0) {
                    if (!stopping.load(std::memory_order_acquire)) {
                        splitter.finish(deliver);
                    }
                    break;
                }
                if (avail > 0) {
                    const std::size_t     want = (std::min)(static_cast<std::size_t>(avail), read_buf.size());
                    const std::streamsize got =
                        sb->sgetn(read_buf.data(), static_cast<std::streamsize>(want));
                    if (got <= 0) {
                        if (!stopping.load(std::memory_order_acquire)) {
                            splitter.finish(deliver);
                        }
                        break;
                    }
                    splitter.feed(std::string_view(read_buf.data(), static_cast<std::size_t>(got)), deliver);
                    continue;
                }
                const auto ch = sb->sbumpc();
                if (std::char_traits<char>::eq_int_type(ch, std::char_traits<char>::eof())) {
                    if (!stopping.load(std::memory_order_acquire)) {
                        splitter.finish(deliver);
                    }
                    break;
                }
                const char byte = std::char_traits<char>::to_char_type(ch);
                splitter.feed(std::string_view(&byte, 1), deliver);
            }
        });
    }

    void run_fd(MCPServer& server, int in_fd, std::ostream& out) {
        run_stdio_loop(server, out, [&](BoundedLineSplitter& splitter, const auto& deliver) {
            if (in_fd < 0) {
                return;
            }
#ifdef _WIN32
            BinaryModeGuard binary_mode(in_fd);
            if (stopping.load(std::memory_order_acquire)) {
                return;
            }
            std::vector<char> read_buf(kStdioReadBufferBytes);
            while (!stopping.load(std::memory_order_acquire)) {
                const int n = ::_read(in_fd, read_buf.data(), static_cast<unsigned int>(read_buf.size()));
                if (n > 0) {
                    splitter.feed(std::string_view(read_buf.data(), static_cast<std::size_t>(n)), deliver);
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                if (n == 0 && !stopping.load(std::memory_order_acquire)) {
                    splitter.finish(deliver);
                }
                break;
            }
#else
            if (::fcntl(in_fd, F_GETFD) == -1 && errno == EBADF) {
                return;
            }
            FdWakePipeGuard wake_pipe(run_wake_mu, stop_wake_fd);
            if (stopping.load(std::memory_order_acquire)) {
                return;
            }
            std::vector<char> read_buf(kStdioReadBufferBytes);
            const int         wake_fd = wake_pipe.read_fd();
            while (!stopping.load(std::memory_order_acquire)) {
                pollfd       fds[2] = {{in_fd, POLLIN, 0}, {wake_fd, POLLIN, 0}};
                const nfds_t nfds   = wake_fd >= 0 ? 2 : 1;
                if (::poll(fds, nfds, -1) < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (nfds == 2 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
                    break;
                }
                if (fds[0].revents == 0) continue;
                const ssize_t n = ::read(in_fd, read_buf.data(), read_buf.size());
                if (n > 0) {
                    splitter.feed(std::string_view(read_buf.data(), static_cast<std::size_t>(n)), deliver);
                    continue;
                }
                if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                    continue;
                }
                if (n == 0 && !stopping.load(std::memory_order_acquire)) {
                    splitter.finish(deliver);
                }
                break;
            }
#endif
        });
    }
};

MCPServer::MCPServer(MCPServerConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {
    if (!impl_->config.server_info.is_object() || !impl_->config.server_info.contains("name") ||
        !impl_->config.server_info["name"].is_string() ||
        !impl_->config.server_info.contains("version") ||
        !impl_->config.server_info["version"].is_string()) {
        throw std::invalid_argument("MCP server_info requires string name and version fields");
    }
    if (impl_->config.max_concurrent_calls == 0) {
        throw std::invalid_argument("MCP max_concurrent_calls must be positive");
    }
    if (impl_->config.max_frame_bytes == 0) {
        throw std::invalid_argument("MCP max_frame_bytes must be positive");
    }
}

MCPServer::~MCPServer() {
    stop();
}

void MCPServer::register_tool(ToolDefinition definition, ToolHandler handler) {
    if (!handler) throw std::invalid_argument("MCP tool handler must be callable");
    auto       reg  = Impl::validated_definition(std::move(definition));
    const auto name = reg.spec->definition.name;
    reg.handler     = std::move(handler);
    std::lock_guard lk(impl_->tools_mu);
    if (impl_->initialize_seen.load(std::memory_order_acquire)) {
        throw std::logic_error("MCP tools must be registered before initialize");
    }
    auto [it, inserted] = impl_->tools.emplace(name, std::move(reg));
    if (!inserted) {
        throw std::invalid_argument("duplicate MCP tool name: " + it->first);
    }
}

void MCPServer::register_raw_tool(ToolDefinition definition, RawToolHandler handler) {
    if (!handler) throw std::invalid_argument("MCP raw tool handler must be callable");
    auto       reg  = Impl::validated_definition(std::move(definition));
    const auto name = reg.spec->definition.name;
    reg.raw_handler = std::move(handler);
    std::lock_guard lk(impl_->tools_mu);
    if (impl_->initialize_seen.load(std::memory_order_acquire)) {
        throw std::logic_error("MCP tools must be registered before initialize");
    }
    auto [it, inserted] = impl_->tools.emplace(name, std::move(reg));
    if (!inserted) {
        throw std::invalid_argument("duplicate MCP tool name: " + it->first);
    }
}

void MCPServer::register_method(std::string method, MethodHandler handler) {
    if (method.empty() || !handler) {
        throw std::invalid_argument("MCP extension method requires a name and callable handler");
    }
    std::lock_guard lk(impl_->tools_mu);
    if (impl_->initialize_seen.load(std::memory_order_acquire)) {
        throw std::logic_error("MCP methods must be registered before initialize");
    }
    auto [it, inserted] = impl_->methods.emplace(std::move(method), std::move(handler));
    if (!inserted) {
        throw std::invalid_argument("duplicate MCP method name: " + it->first);
    }
}

void MCPServer::register_extension(std::string identifier, json settings) {
    if (identifier.empty() || !settings.is_object()) {
        throw std::invalid_argument("MCP extension requires an identifier and object settings");
    }
    std::lock_guard lk(impl_->tools_mu);
    if (impl_->initialize_seen.load(std::memory_order_acquire)) {
        throw std::logic_error("MCP extensions must be registered before initialize");
    }
    if (impl_->extensions.contains(identifier)) {
        throw std::invalid_argument("duplicate MCP extension: " + identifier);
    }
    impl_->extensions[identifier] = ensure_valid_utf8_json(std::move(settings));
}

json MCPServer::handle_message(const json& envelope) {
    auto outcome = impl_->process(envelope, impl_->to_sinks(envelope));
    return outcome.deferred ? json(nullptr) : std::move(outcome.response);
}

void MCPServer::handle_message(const json& message, Reply reply) {
    auto shared  = std::make_shared<Reply>(std::move(reply));
    auto outcome = impl_->process(message, [shared](std::optional<json> response) {
        (*shared)(std::move(response));
    });
    if (outcome.deferred) return;
    if (outcome.response.is_null()) (*shared)(std::nullopt);
    else (*shared)(std::move(outcome.response));
}

void MCPServer::run(std::istream& in, std::ostream& out) {
    impl_->run_istream(*this, in, out);
}

void MCPServer::run() {
#ifdef _WIN32
    const int in_fd = ::_fileno(stdin);
#else
    const int in_fd = STDIN_FILENO;
#endif
    impl_->run_fd(*this, in_fd, std::cout);
}

void MCPServer::set_response_sink(ResponseSink sink) {
    set_response_sink(std::move(sink), NoResponseSink{});
}

void MCPServer::set_response_sink(ResponseSink sink, NoResponseSink no_response) {
    std::atomic_store_explicit(
        &impl_->sinks,
        std::shared_ptr<const Impl::Sinks>(
            std::make_shared<Impl::Sinks>(Impl::Sinks{std::move(sink), std::move(no_response)})),
        std::memory_order_release);
}

void MCPServer::stop() {
    if (!impl_) return;
    impl_->stopping.store(true, std::memory_order_release);
#ifndef _WIN32
    {
        std::lock_guard lk(impl_->run_wake_mu);
        if (impl_->stop_wake_fd >= 0) {
            const char byte    = 1;
            ssize_t    written = 0;
            do {
                written = ::write(impl_->stop_wake_fd, &byte, 1);
            } while (written < 0 && errno == EINTR);
            (void)written;
        }
    }
#endif
    const bool on_worker = (g_active_worker_impl == impl_.get());

    bool do_inline_teardown = false;
    {
        std::unique_lock lk(impl_->stop_mu);
        if (impl_->stop_done) {
            if (on_worker) return;
        } else if (impl_->stop_in_progress) {
            if (on_worker || impl_->stop_owner == std::this_thread::get_id()) return;
            impl_->stop_cv.wait(lk, [&] { return impl_->stop_done; });
        } else if (on_worker) {
            impl_->stop_in_progress = true;
            impl_->stop_owner       = {};
            try {
                impl_->async_stop_thread = spawn_stop_thread_helper(impl_.get(), &Impl::finish_stop_thunk);
            } catch (...) {
                impl_->stop_in_progress = false;
                throw;
            }
            return;
        } else {
            impl_->stop_in_progress = true;
            impl_->stop_owner       = std::this_thread::get_id();
            do_inline_teardown      = true;
        }
    }

    if (do_inline_teardown) {
        impl_->finish_teardown();
        return;
    }

    std::lock_guard jlk(impl_->stop_join_mu);
    if (impl_->async_stop_thread.joinable() &&
        impl_->async_stop_thread.get_id() != std::this_thread::get_id()) {
        impl_->async_stop_thread.join();
    }
}

bool MCPServer::initialized() const {
    return impl_->operational.load(std::memory_order_acquire);
}

bool MCPServer::is_running() const {
    return impl_->running.load(std::memory_order_acquire);
}

std::string MCPServer::protocol_version() const {
    return impl_->protocol_version();
}

namespace detail {

std::uint64_t mcp_schema_validator_cache_misses_for_testing() noexcept {
    return g_mcp_schema_validator_cache_misses.load(std::memory_order_relaxed);
}

std::uint64_t mcp_tool_spec_cache_misses_for_testing() noexcept {
    return g_mcp_tool_spec_cache_misses.load(std::memory_order_relaxed);
}

void clear_mcp_tool_spec_caches_for_testing() noexcept {
    validated_tool_spec_cache().clear();
    schema_validator_cache().clear();
    g_mcp_schema_validator_cache_misses.store(0, std::memory_order_relaxed);
    g_mcp_tool_spec_cache_misses.store(0, std::memory_order_relaxed);
}

void MCPServerStdioAccess::run_on_fd(MCPServer& server, int in_fd, std::ostream& out) {
    server.impl_->run_fd(server, in_fd, out);
}

} // namespace detail

} // namespace neograph::mcp
