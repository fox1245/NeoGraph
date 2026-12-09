#include <neograph/mcp/client.h>
#include <neograph/mcp/json_schema.h>

#include <neograph/async/endpoint.h>
#include <neograph/async/run_sync.h>
#include <neograph/graph/cancel.h>
#include <neograph/graph/types.h>
#include <neograph/tool_execution.h>

#include <neomcp/client.h>
#include <neomcp/client/http.h>
#include <neomcp/client/stdio.h>
#include <neomcp/client/transport.h>
#include <neomcp/json.h>
#include <neomcp/profile.h>

#include <asio/associated_executor.hpp>
#include <asio/async_result.hpp>
#include <asio/bind_cancellation_slot.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/error.hpp>
#include <asio/post.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>
#include <asio/system_error.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#else
#  include <unistd.h>
#  if defined(__APPLE__)
#    include <crt_externs.h>
#  else
extern char** environ;
#  endif
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace neograph::mcp {

namespace {

constexpr std::chrono::milliseconds kStdioExitGrace{200};
constexpr std::chrono::milliseconds kStdioTermGrace{200};
constexpr std::size_t kHttpDefaultMaxResponseBytes = 16u * 1024u * 1024u;
constexpr neomcp::UnitId kCustomUnitBase = 0x8000'0000'0000'0000ULL;
constexpr std::string_view kCustomIdPrefix = "ng-ext-";

[[noreturn]] void throw_shutdown() {
    throw MCPTransportError(MCPFailure::shutdown, "MCP client has been shut down");
}

template <typename T>
T decode_protocol_result(const json& raw) {
    try {
        return T::from_json(raw);
    } catch (const std::exception& error) {
        throw MCPTransportError(MCPFailure::protocol,
                                std::string("Invalid MCP protocol payload: ") + error.what());
    }
}

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string ascii_lower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool is_http_token_char(unsigned char c) noexcept {
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
        return true;
    }
    constexpr std::string_view kOthers = "!#$%&'*+-.^_`|~";
    return kOthers.find(static_cast<char>(c)) != std::string_view::npos;
}

bool is_valid_header_name(std::string_view name) noexcept {
    if (name.empty()) return false;
    for (unsigned char c : name) {
        if (!is_http_token_char(c)) return false;
    }
    return true;
}

bool is_valid_header_value(std::string_view value) noexcept {
    for (unsigned char c : value) {
        if (c == '\r' || c == '\n' || c == '\0') return false;
    }
    return true;
}

neomcp::json to_neomcp_json(const json& value) {
    if (value.is_null()) return nullptr;
    const std::string dumped = value.dump();
    auto parsed = neomcp::json::parse(dumped, nullptr, false);
    if (parsed.is_discarded()) {
        throw MCPTransportError(MCPFailure::protocol, "Failed to encode JSON payload for MCP transport");
    }
    return parsed;
}

json to_neograph_json(const neomcp::json& value) {
    if (value.is_null()) return json(nullptr);
    try {
        return json::parse(neomcp::serialize(value));
    } catch (const std::exception& error) {
        throw MCPTransportError(MCPFailure::protocol,
                                std::string("Invalid JSON payload from MCP transport: ") + error.what());
    }
}

void validate_http_config(const std::string& server_url, const MCPClientConfig& config) {
    if (server_url.find('#') != std::string::npos) {
        throw std::invalid_argument("MCP server URL must not contain a fragment");
    }
    if (server_url.find_first_of(" \t\r\n") != std::string::npos) {
        throw std::invalid_argument("MCP server URL contains whitespace");
    }
    const auto query = server_url.find('?');
    auto endpoint = async::split_async_endpoint(server_url.substr(0, query));
    if (endpoint.host.empty()) {
        throw std::invalid_argument("MCP server URL has no host");
    }
    if (config.request_timeout.count() <= 0) {
        throw std::invalid_argument("MCP request_timeout must be positive");
    }
    for (const auto& [name, value] : config.headers) {
        if (!is_valid_header_name(name) || !is_valid_header_value(value)) {
            throw std::invalid_argument("MCP HTTP header contains invalid characters");
        }
    }
}

void validate_stdio_config(const StdioClientConfig& config) {
    if (config.argv.empty() || config.argv.front().empty()) {
        throw std::invalid_argument("MCP stdio executable is empty");
    }
    for (const auto& arg : config.argv) {
        if (arg.find('\0') != std::string::npos) {
            throw std::invalid_argument("MCP stdio argv contains NUL");
        }
    }
    if (config.cwd.native().find(std::filesystem::path::value_type{}) !=
        std::filesystem::path::string_type::npos) {
        throw std::invalid_argument("MCP stdio cwd contains NUL");
    }
    for (std::size_t i = 0; i < config.environment.size(); ++i) {
        const auto& [key, value] = config.environment[i];
        if (key.empty() || key.find('=') != std::string::npos ||
            key.find('\0') != std::string::npos || value.find('\0') != std::string::npos) {
            throw std::invalid_argument("MCP stdio environment contains an invalid entry");
        }
        for (std::size_t j = 0; j < i; ++j) {
#ifdef _WIN32
            if (ascii_iequals(config.environment[j].first, key)) {
#else
            if (config.environment[j].first == key) {
#endif
                throw std::invalid_argument("MCP stdio environment contains a duplicate key");
            }
        }
    }
    if (!config.max_frame_bytes || config.startup_timeout.count() <= 0 ||
        config.request_timeout.count() <= 0 || config.cancel_grace.count() < 0) {
        throw std::invalid_argument("MCP stdio bounds must be positive");
    }
}

std::vector<std::string> collect_parent_env_names() {
    std::vector<std::string> names;
#ifdef _WIN32
    wchar_t* block = ::GetEnvironmentStringsW();
    if (block == nullptr) return names;
    struct BlockGuard {
        wchar_t* ptr;
        ~BlockGuard() { ::FreeEnvironmentStringsW(ptr); }
    } guard{block};
    for (const wchar_t* cur = block; *cur != L'\0'; cur += std::wcslen(cur) + 1) {
        const wchar_t* eq = std::wcschr(cur, L'=');
        if (eq == nullptr || eq == cur) continue;  // skip per-drive '=C:' entries
        const int len = static_cast<int>(eq - cur);
        const int utf8_len = ::WideCharToMultiByte(CP_UTF8, 0, cur, len, nullptr, 0, nullptr, nullptr);
        if (utf8_len <= 0) continue;
        std::string key(static_cast<std::size_t>(utf8_len), '\0');
        ::WideCharToMultiByte(CP_UTF8, 0, cur, len, key.data(), utf8_len, nullptr, nullptr);
        if (key.find('=') == std::string::npos && key.find('\0') == std::string::npos) {
            names.push_back(std::move(key));
        }
    }
#else
#  if defined(__APPLE__)
    char*** env_ptr = ::_NSGetEnviron();
    char** env = env_ptr != nullptr ? *env_ptr : nullptr;
#  else
    char** env = environ;
#  endif
    if (env == nullptr) return names;
    for (char** entry = env; *entry != nullptr; ++entry) {
        const std::string_view sv(*entry);
        const auto eq = sv.find('=');
        if (eq == std::string_view::npos || eq == 0) continue;
        std::string key(sv.substr(0, eq));
        if (key.find('\0') == std::string::npos) {
            names.push_back(std::move(key));
        }
    }
#endif
    return names;
}

neomcp::profile::ProfilePtr build_compat_profile(
    std::string_view revision, bool copy_streamable_from_2025_03) {
    const std::string_view base_text = neomcp::profile::builtin_text(revision);
    auto doc = neomcp::json::parse(base_text, nullptr, false);
    if (!doc.is_object()) {
        return neomcp::profile::builtin(revision);
    }
    if (copy_streamable_from_2025_03) {
        const std::string_view text_2025_03 = neomcp::profile::builtin_text("2025-03-26");
        auto doc_2025_03 = neomcp::json::parse(text_2025_03, nullptr, false);
        if (!doc_2025_03.is_object() || !doc_2025_03.contains("transports") ||
            !doc_2025_03["transports"].contains("streamable_http")) {
            return neomcp::profile::builtin(revision);
        }
        doc["transports"]["streamable_http"] = doc_2025_03["transports"]["streamable_http"];
    }
    if (doc.contains("transports") && doc["transports"].is_object() &&
        doc["transports"].contains("streamable_http") &&
        doc["transports"]["streamable_http"].is_object()) {
        doc["transports"]["streamable_http"]["version_header"] = {
            {"name", "MCP-Protocol-Version"},
            {"absent_means", "2025-03-26"},
        };
    }
    auto loaded = neomcp::profile::load(neomcp::serialize(doc));
    if (auto* profile = std::get_if<neomcp::profile::ProfilePtr>(&loaded)) {
        return *profile;
    }
    return neomcp::profile::builtin(revision);
}

const std::vector<neomcp::profile::ProfilePtr>& facade_profiles() {
    static const std::vector<neomcp::profile::ProfilePtr> profiles = [] {
        std::vector<neomcp::profile::ProfilePtr> list;
        if (auto p = neomcp::profile::builtin("2025-11-25")) list.push_back(std::move(p));
        if (auto p = neomcp::profile::builtin("2025-06-18")) list.push_back(std::move(p));
        if (auto p = build_compat_profile("2025-03-26", false)) list.push_back(std::move(p));
        if (auto p = build_compat_profile("2024-11-05", true)) list.push_back(std::move(p));
        return list;
    }();
    return profiles;
}

neomcp::profile::ProfilePtr find_profile_by_revision(std::string_view revision) {
    for (const auto& p : facade_profiles()) {
        if (p && p->revision() == revision) return p;
    }
    return nullptr;
}

bool may_be_damaged_message(std::string_view line) {
    constexpr std::string_view blanks = " \t";
    const auto first = line.find_first_not_of(blanks);
    if (first == std::string_view::npos) return false;
    if (line[first] == '{') return true;
    if (line[first] == '[') {
        const auto next = line.find_first_not_of(blanks, first + 1);
        if (next == std::string_view::npos || line[next] == '{') return true;
    }
    return line.find("\"jsonrpc\"") != std::string_view::npos;
}

bool valid_rpc_code(const neomcp::json& code_val, int& out_code) noexcept {
    if (!code_val.is_number_integer()) return false;
    if (code_val.is_number_unsigned()) {
        const auto v = code_val.get<std::uint64_t>();
        if (v > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) return false;
        out_code = static_cast<int>(v);
        return true;
    }
    const auto v = code_val.get<std::int64_t>();
    if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) return false;
    out_code = static_cast<int>(v);
    return true;
}

struct ObservedRpcError {
    std::uint64_t seq = 0;
    neomcp::UnitId unit = 0;
    int status = 0;
    int code = 0;
    std::string message;
    neomcp::json raw_data = nullptr;
};

struct ObservedHttpStatus {
    std::uint64_t seq = 0;
    neomcp::UnitId unit = 0;
    int status = 0;
};

struct ObservedUnknownId {
    std::uint64_t seq = 0;
    neomcp::UnitId unit = 0;
};

struct StrandWakeBox {
    std::mutex mu;
    bool alive = true;
    asio::any_io_executor ex;
    std::shared_ptr<asio::steady_timer> timer;
    std::function<void()> extra;

    void wake() noexcept {
        std::lock_guard lk(mu);
        if (!alive || !timer) return;
        try {
            asio::post(ex, [t = timer, cb = extra] {
                if (cb) {
                    try { cb(); } catch (...) {}
                }
                if (t) {
                    try { t->cancel(); } catch (...) {}
                }
            });
        } catch (...) {
        }
    }

    void disarm() noexcept {
        std::lock_guard lk(mu);
        alive = false;
        timer.reset();
        extra = nullptr;
        ex = asio::any_io_executor{};
    }
};

struct PendingCustomCall {
    neomcp::UnitId unit = 0;
    std::string wire_id;
    std::optional<int> http_status;
    bool completed = false;
    bool succeeded = false;
    bool session_expired = false;
    bool coro_cancelled = false;
    neomcp::json result = nullptr;
    std::optional<ObservedRpcError> rpc_error;
    std::optional<MCPTransportError> transport_error;
    std::shared_ptr<StrandWakeBox> wake_box;
};

struct ActiveWaiter {
    std::stop_source stop_source;
    std::atomic<bool> deadline_fired{false};
    std::shared_ptr<StrandWakeBox> wake_box;
};

struct ObservationState {
    static constexpr std::size_t kMaxRecentErrors = 64;
    static constexpr std::size_t kMaxTrackedIds = 512;

    explicit ObservationState(bool stdio_mode,
                              std::size_t max_frame_bytes,
                              std::size_t max_stdout_text_lines,
                              std::size_t max_stdout_text_bytes)
        : is_stdio(stdio_mode),
          max_frame_bytes(max_frame_bytes),
          max_stdout_text_lines(max_stdout_text_lines),
          max_stdout_text_bytes(max_stdout_text_bytes) {}

    const bool is_stdio;
    const std::size_t max_frame_bytes;
    const std::size_t max_stdout_text_lines;
    const std::size_t max_stdout_text_bytes;

    std::atomic<bool> stopped{false};
    std::atomic<bool> started{false};

    mutable std::mutex mu;
    std::optional<std::thread::id> client_thread_id;
    asio::any_io_executor client_executor;
    neomcp::Transport* raw_inner = nullptr;

    // Authorization header coordination between header_fields_for and DynamicHeaderAuthorizer.
    std::optional<std::string> static_auth;
    std::optional<std::string> dynamic_auth;

    // Observed HTTP & JSON-RPC error details for faithful exception translation.
    std::uint64_t next_obs_seq = 1;
    std::unordered_map<neomcp::UnitId, int> unit_statuses;
    std::optional<int> last_open_status;
    std::optional<ObservedRpcError> last_open_rpc_error;
    std::deque<ObservedHttpStatus> recent_call_http_statuses;
    std::deque<ObservedRpcError> recent_call_rpc_errors;
    std::optional<neomcp::json> raw_initialize_result;
    bool initializing = false;

    // Track HTTP POST / notifications/initialized outcome before completing initialize().
    std::optional<neomcp::UnitId> init_notif_unit;
    bool init_notif_done = false;
    bool init_notif_failed = false;
    int init_notif_status = 0;
    std::string init_notif_error;
    std::shared_ptr<StrandWakeBox> init_notif_wake_box;

    // Stdio & wire protocol tracking.
    std::optional<std::string> stdio_protocol_error;
    std::optional<std::string> stdio_connection_error;
    std::unordered_map<std::string, neomcp::UnitId> wire_id_to_unit;
    std::deque<std::string> wire_id_order;
    std::unordered_set<std::string> abandoned_wire_ids;
    std::deque<std::string> abandoned_wire_id_order;
    std::unordered_set<neomcp::UnitId> abandoned_units;
    bool allow_unknown_id_diag = false;
    std::deque<ObservedUnknownId> recent_unknown_ids;
    bool warned_stdout_text = false;
    std::size_t stdout_text_lines = 0;
    std::size_t stdout_text_bytes = 0;

    // 2025-03-26 incoming server request batch ids so replies go back in an array.
    std::set<std::string> batch_server_request_ids;

    // Synchronous list_changed notification callback and schema cache invalidator.
    std::function<void()> on_tool_list_changed;
    std::function<void()> on_invalidate_schemas;

    // Pending non-profile JSON-RPC calls routed on the custom side-channel.
    std::uint64_t next_custom_seq = 1;
    std::unordered_map<neomcp::UnitId, std::shared_ptr<PendingCustomCall>> custom_by_unit;
    std::unordered_map<std::string, std::shared_ptr<PendingCustomCall>> custom_by_id;

    // Active cancellation / shutdown handles.
    std::uint64_t next_waiter_id = 1;
    std::unordered_map<std::uint64_t, std::shared_ptr<ActiveWaiter>> active_waiters;

    std::uint64_t current_seq() const {
        std::lock_guard lk(mu);
        return next_obs_seq;
    }

    void record_wire_unit_locked(std::string serialized_id, neomcp::UnitId unit) {
        if (wire_id_to_unit.emplace(serialized_id, unit).second) {
            wire_id_order.push_back(std::move(serialized_id));
            while (wire_id_order.size() > kMaxTrackedIds) {
                wire_id_to_unit.erase(wire_id_order.front());
                wire_id_order.pop_front();
            }
        } else {
            wire_id_to_unit[serialized_id] = unit;
        }
    }

    void record_call_http_status_locked(neomcp::UnitId unit, int status) {
        if (status == 0 || (status >= 200 && status < 300)) return;
        for (auto& entry : recent_call_http_statuses) {
            if (entry.unit == unit) {
                entry.status = status;
                entry.seq = next_obs_seq++;
                return;
            }
        }
        if (recent_call_http_statuses.size() >= kMaxRecentErrors) {
            recent_call_http_statuses.pop_front();
        }
        recent_call_http_statuses.push_back(ObservedHttpStatus{next_obs_seq++, unit, status});
    }

    void erase_call_http_status_locked(neomcp::UnitId unit) {
        for (auto it = recent_call_http_statuses.begin(); it != recent_call_http_statuses.end(); ++it) {
            if (it->unit == unit) {
                recent_call_http_statuses.erase(it);
                return;
            }
        }
    }

    void erase_call_http_status_by_code_locked(int status) {
        for (auto it = recent_call_http_statuses.begin(); it != recent_call_http_statuses.end();) {
            if (it->status == status) {
                it = recent_call_http_statuses.erase(it);
            } else {
                ++it;
            }
        }
    }

    void record_call_rpc_error_locked(ObservedRpcError err) {
        err.seq = next_obs_seq++;
        if (recent_call_rpc_errors.size() >= kMaxRecentErrors) {
            recent_call_rpc_errors.pop_front();
        }
        recent_call_rpc_errors.push_back(std::move(err));
    }

    void record_unknown_id_locked(neomcp::UnitId unit) {
        if (recent_unknown_ids.size() >= kMaxRecentErrors) {
            recent_unknown_ids.pop_front();
        }
        recent_unknown_ids.push_back(ObservedUnknownId{next_obs_seq++, unit});
    }

    void mark_abandoned_request_locked(std::string serialized_id) {
        if (abandoned_wire_ids.insert(serialized_id).second) {
            abandoned_wire_id_order.push_back(serialized_id);
            while (abandoned_wire_id_order.size() > kMaxTrackedIds) {
                abandoned_wire_ids.erase(abandoned_wire_id_order.front());
                abandoned_wire_id_order.pop_front();
            }
        }
        auto unit_it = wire_id_to_unit.find(serialized_id);
        if (unit_it != wire_id_to_unit.end()) {
            const neomcp::UnitId unit = unit_it->second;
            wire_id_to_unit.erase(unit_it);
            if (!is_stdio && unit != neomcp::connection_unit) {
                abandoned_units.insert(unit);
                erase_call_http_status_locked(unit);
                for (auto it = recent_call_rpc_errors.begin(); it != recent_call_rpc_errors.end();) {
                    if (it->unit == unit) {
                        it = recent_call_rpc_errors.erase(it);
                    } else {
                        ++it;
                    }
                }
                for (auto it = recent_unknown_ids.begin(); it != recent_unknown_ids.end();) {
                    if (it->unit == unit) {
                        it = recent_unknown_ids.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }
    }

    bool consume_abandoned_wire_id_locked(const std::string& serialized_id) {
        auto it = abandoned_wire_ids.find(serialized_id);
        if (it == abandoned_wire_ids.end()) return false;
        abandoned_wire_ids.erase(it);
        wire_id_to_unit.erase(serialized_id);
        return true;
    }

    std::vector<std::shared_ptr<StrandWakeBox>> fail_all_custom_locked(
        MCPFailure failure, const std::string& msg, int http_status = 0) {
        std::vector<std::shared_ptr<StrandWakeBox>> boxes;
        boxes.reserve(custom_by_id.size());
        for (auto& [id, call] : custom_by_id) {
            if (!call || call->completed) continue;
            call->completed = true;
            call->transport_error = MCPTransportError(failure, msg, http_status);
            if (call->wake_box) boxes.push_back(call->wake_box);
        }
        custom_by_id.clear();
        custom_by_unit.clear();
        return boxes;
    }

    void request_stop_all() noexcept {
        std::vector<std::shared_ptr<StrandWakeBox>> boxes;
        {
            std::lock_guard lk(mu);
            boxes.reserve(active_waiters.size() + custom_by_id.size() + 1);
            for (const auto& [id, w] : active_waiters) {
                if (w) {
                    w->stop_source.request_stop();
                    if (w->wake_box) boxes.push_back(w->wake_box);
                }
            }
            if (init_notif_wake_box) {
                boxes.push_back(init_notif_wake_box);
            }
            auto custom_boxes = fail_all_custom_locked(
                MCPFailure::shutdown, "MCP client has been shut down");
            boxes.insert(boxes.end(),
                         std::make_move_iterator(custom_boxes.begin()),
                         std::make_move_iterator(custom_boxes.end()));
        }
        for (const auto& box : boxes) {
            if (box) box->wake();
        }
    }
};

class DynamicHeaderAuthorizer final : public neomcp::HttpAuthorizer {
public:
    explicit DynamicHeaderAuthorizer(std::shared_ptr<ObservationState> obs)
        : obs_(std::move(obs)) {}

    neomcp::Credential authorization(const neomcp::HttpRequestInfo&) override {
        std::lock_guard lk(obs_->mu);
        if (obs_->dynamic_auth) {
            std::string auth = std::move(*obs_->dynamic_auth);
            obs_->dynamic_auth.reset();
            return neomcp::Credential{std::move(auth), generation_};
        }
        if (obs_->static_auth) {
            return neomcp::Credential{*obs_->static_auth, generation_};
        }
        return neomcp::Credential{{}, generation_};
    }

    void challenge(const neomcp::HttpRequestInfo& request, int status,
                   std::span<const std::string>, std::uint64_t,
                   neomcp::ChallengeReply reply) override {
        {
            std::lock_guard lk(obs_->mu);
            if (!obs_->abandoned_units.count(request.unit)) {
                obs_->unit_statuses[request.unit] = status;
                if (obs_->initializing) {
                    obs_->last_open_status = status;
                } else {
                    obs_->record_call_http_status_locked(request.unit, status);
                }
            }
        }
        neomcp::ClientError err;
        err.kind = neomcp::ClientErrorKind::authorization_required;
        err.message = "HTTP " + std::to_string(status) + " authorization required";
        reply.fail(std::move(err));
    }

private:
    std::shared_ptr<ObservationState> obs_;
    std::uint64_t generation_ = 1;
};

class ObservingTransport final : public neomcp::Transport, private neomcp::TransportEvents {
public:
    ObservingTransport(std::unique_ptr<neomcp::Transport> inner,
                       std::shared_ptr<ObservationState> obs,
                       neomcp::ConnectionStreamMode stream_mode)
        : inner_(std::move(inner)), obs_(std::move(obs)), stream_mode_(stream_mode) {
        std::lock_guard lk(obs_->mu);
        obs_->raw_inner = inner_.get();
    }

    ~ObservingTransport() override {
        std::lock_guard lk(obs_->mu);
        if (obs_->raw_inner == inner_.get()) {
            obs_->raw_inner = nullptr;
            obs_->client_executor = asio::any_io_executor{};
        }
    }

    neomcp::profile::Transport kind() const noexcept override { return inner_->kind(); }

    neomcp::ConnectionStreamMode connection_stream() const noexcept override {
        return stream_mode_;
    }

    std::optional<std::size_t> max_message_bytes() const noexcept override {
        return inner_->max_message_bytes();
    }

    std::optional<std::string> start(neomcp::TransportEvents& events) override {
        downstream_ = &events;
        {
            std::lock_guard lk(obs_->mu);
            obs_->client_thread_id = std::this_thread::get_id();
            obs_->client_executor = events.executor();
        }
        obs_->started.store(true);
        auto err = inner_->start(*this);
        if (err) return err;
        return std::nullopt;
    }

    void send(neomcp::Outgoing outgoing) override {
        if (outgoing.kind == neomcp::OutgoingKind::request && !outgoing.line.empty()) {
            const auto parsed = neomcp::json::parse(outgoing.line, nullptr, false);
            if (parsed.is_object() && parsed.contains("id")) {
                std::lock_guard lk(obs_->mu);
                obs_->record_wire_unit_locked(neomcp::serialize(parsed.at("id")), outgoing.unit);
            }
        }
        if (outgoing.kind == neomcp::OutgoingKind::notification && !outgoing.line.empty()) {
            const auto parsed = neomcp::json::parse(outgoing.line, nullptr, false);
            if (parsed.is_object() && parsed.contains("method") &&
                parsed.at("method").is_string()) {
                const auto& m = parsed.at("method").get_ref<const std::string&>();
                if (m == "notifications/initialized" && !obs_->is_stdio) {
                    std::lock_guard lk(obs_->mu);
                    if (obs_->initializing) {
                        obs_->init_notif_unit = outgoing.unit;
                        obs_->init_notif_done = false;
                        obs_->init_notif_failed = false;
                        obs_->init_notif_status = 0;
                        obs_->init_notif_error.clear();
                    }
                } else if (m == "notifications/cancelled" && parsed.contains("params") &&
                           parsed.at("params").is_object() &&
                           parsed.at("params").contains("requestId")) {
                    std::lock_guard lk(obs_->mu);
                    obs_->mark_abandoned_request_locked(
                        neomcp::serialize(parsed.at("params").at("requestId")));
                }
            }
        }
        if (outgoing.kind == neomcp::OutgoingKind::response && !outgoing.line.empty()) {
            const auto parsed = neomcp::json::parse(outgoing.line, nullptr, false);
            if (parsed.is_object() && parsed.contains("id")) {
                const std::string key = neomcp::serialize(parsed.at("id"));
                bool wrap_array = false;
                {
                    std::lock_guard lk(obs_->mu);
                    auto it = obs_->batch_server_request_ids.find(key);
                    if (it != obs_->batch_server_request_ids.end()) {
                        obs_->batch_server_request_ids.erase(it);
                        wrap_array = true;
                    }
                }
                if (wrap_array) {
                    outgoing.line = "[" + outgoing.line + "]";
                }
            }
        }
        if (outgoing.kind == neomcp::OutgoingKind::end_unit &&
            !obs_->is_stdio && outgoing.unit != neomcp::connection_unit) {
            std::lock_guard lk(obs_->mu);
            obs_->unit_statuses.erase(outgoing.unit);
            obs_->abandoned_units.erase(outgoing.unit);
        }
        inner_->send(std::move(outgoing));
    }

    asio::awaitable<void> close(neomcp::CloseCause cause) override {
        std::shared_ptr<StrandWakeBox> init_box;
        std::vector<std::shared_ptr<StrandWakeBox>> custom_boxes;
        {
            std::lock_guard lk(obs_->mu);
            if (obs_->raw_inner == inner_.get()) {
                obs_->raw_inner = nullptr;
                obs_->client_executor = asio::any_io_executor{};
                custom_boxes = obs_->fail_all_custom_locked(
                    obs_->stopped.load() ? MCPFailure::shutdown : MCPFailure::connection,
                    "MCP transport closed");
                if (obs_->init_notif_unit && !obs_->init_notif_done) {
                    obs_->init_notif_done = true;
                    obs_->init_notif_failed = true;
                    init_box = obs_->init_notif_wake_box;
                }
            }
        }
        if (init_box) init_box->wake();
        for (const auto& box : custom_boxes) {
            if (box) box->wake();
        }
        co_await inner_->close(cause);
    }

private:
    asio::any_io_executor executor() const noexcept override {
        return downstream_->executor();
    }

    static bool is_jsonrpc_error_object(const neomcp::json& msg) {
        if (!msg.is_object() || !msg.contains("error")) return false;
        const auto& err = msg.at("error");
        int code = 0;
        return err.is_object() && err.contains("code") && valid_rpc_code(err.at("code"), code) &&
               err.contains("message") && err.at("message").is_string();
    }

    void inspect_notifications_and_batch(const neomcp::json& value, bool& saw_list_changed) {
        auto inspect_one = [&](const neomcp::json& elem, bool in_batch) {
            if (!elem.is_object()) return;
            if (elem.contains("method") && elem.at("method").is_string()) {
                const auto& m = elem.at("method").get_ref<const std::string&>();
                if (!elem.contains("id")) {
                    if (m == "notifications/tools/list_changed") {
                        saw_list_changed = true;
                    }
                } else if (in_batch) {
                    std::lock_guard lk(obs_->mu);
                    if (obs_->batch_server_request_ids.size() < ObservationState::kMaxTrackedIds) {
                        obs_->batch_server_request_ids.insert(neomcp::serialize(elem.at("id")));
                    }
                }
            }
        };
        if (value.is_array()) {
            for (const auto& elem : value) inspect_one(elem, true);
        } else {
            inspect_one(value, false);
        }
    }

    void trigger_tool_list_changed() noexcept {
        std::function<void()> cb;
        std::function<void()> inv;
        {
            std::lock_guard lk(obs_->mu);
            cb = obs_->on_tool_list_changed;
            inv = obs_->on_invalidate_schemas;
        }
        if (inv) {
            try { inv(); } catch (...) {}
        }
        if (cb) {
            try { cb(); } catch (...) {}
        }
    }

    void abort_stdio_protocol(const std::string& reason) {
        std::vector<std::shared_ptr<StrandWakeBox>> boxes;
        {
            std::lock_guard lk(obs_->mu);
            if (!obs_->stdio_protocol_error) obs_->stdio_protocol_error = reason;
            boxes = obs_->fail_all_custom_locked(MCPFailure::protocol, reason);
        }
        for (const auto& box : boxes) {
            if (box) box->wake();
        }
        downstream_->stream_event(neomcp::connection_unit, neomcp::StreamLost{reason});
    }

    std::optional<neomcp::Reception> handle_stdio_hygiene(std::string_view message) {
        if (message.size() > obs_->max_frame_bytes) {
            abort_stdio_protocol("MCP stdio frame exceeds configured max_frame_bytes");
            return neomcp::Reception::too_large;
        }
        const auto parsed = neomcp::json::parse(message, nullptr, false);
        if (parsed.is_discarded()) {
            if (may_be_damaged_message(message)) {
                abort_stdio_protocol("MCP stdio damaged JSON-RPC message on stdout");
                return neomcp::Reception::not_message;
            }
            const std::size_t bytes = message.size() + 1;
            std::size_t max_lines = obs_->max_stdout_text_lines;
            std::size_t max_bytes = obs_->max_stdout_text_bytes;
            bool warn = false;
            bool exceeded = false;
            {
                std::lock_guard lk(obs_->mu);
                const bool lines_used_up = obs_->stdout_text_lines >= max_lines;
                const bool bytes_used_up =
                    bytes > max_bytes || obs_->stdout_text_bytes > max_bytes - bytes;
                if (lines_used_up || bytes_used_up) {
                    exceeded = true;
                } else {
                    if (!obs_->warned_stdout_text && obs_->stdout_text_lines == 0) {
                        obs_->warned_stdout_text = true;
                        warn = true;
                    }
                    ++obs_->stdout_text_lines;
                    obs_->stdout_text_bytes += bytes;
                }
            }
            if (exceeded) {
                abort_stdio_protocol(
                    "MCP stdio server wrote more than " + std::to_string(max_lines) +
                    " lines or " + std::to_string(max_bytes) +
                    " bytes of text that is not JSON-RPC to stdout");
                return neomcp::Reception::not_json;
            }
            if (warn) {
                std::fprintf(
                    stderr,
                    "[neograph] warning: an MCP stdio server wrote text that is not JSON-RPC "
                    "to stdout, where only messages belong. Such lines are skipped, up to %zu "
                    "lines or %zu bytes in this session, and not reported again. Log output "
                    "belongs on the server's stderr.\n",
                    max_lines, max_bytes);
                std::fflush(stderr);
            }
            return neomcp::Reception::accepted;
        }
        if (!parsed.is_object() && !parsed.is_array()) {
            abort_stdio_protocol("MCP stdio frame must be a JSON object or a batch");
            return neomcp::Reception::not_message;
        }
        return std::nullopt;
    }

    neomcp::Reception received(neomcp::UnitId unit, std::string_view message) override {
        if (obs_->is_stdio) {
            if (auto r = handle_stdio_hygiene(message)) {
                return *r;
            }
        }

        const auto parsed = neomcp::json::parse(message, nullptr, false);
        std::optional<std::string> stdio_filtered_msg;
        std::string_view forward_message = message;
        bool allow_unknown = false;

        // Check custom HTTP side-channel response first (including malformed/non-object payloads).
        if (!obs_->is_stdio && unit >= kCustomUnitBase) {
            std::shared_ptr<PendingCustomCall> pending;
            bool superseded = false;
            {
                std::lock_guard lk(obs_->mu);
                superseded = (obs_->raw_inner != nullptr && obs_->raw_inner != inner_.get());
                if (!superseded) {
                    auto it = obs_->custom_by_unit.find(unit);
                    if (it != obs_->custom_by_unit.end()) pending = it->second;
                }
            }
            if (superseded) {
                return neomcp::Reception::accepted;
            }
            if (parsed.is_discarded() || (!parsed.is_object() && !parsed.is_array())) {
                std::shared_ptr<StrandWakeBox> wake_box;
                {
                    std::lock_guard lk(obs_->mu);
                    if (pending && !pending->completed) {
                        pending->completed = true;
                        pending->transport_error = MCPTransportError(
                            MCPFailure::protocol, "MCP server sent malformed JSON on HTTP response");
                        wake_box = pending->wake_box;
                    }
                }
                if (wake_box) wake_box->wake();
                return neomcp::Reception::accepted;
            }
            if (parsed.is_object() && parsed.contains("method")) {
                bool saw_list_changed = false;
                inspect_notifications_and_batch(parsed, saw_list_changed);
                if (saw_list_changed) {
                    trigger_tool_list_changed();
                }
                if (parsed.contains("id")) {
                    // Custom SSE units are not registered in ClientEngineCore::exchanges_,
                    // so route server requests on connection_unit.
                    return downstream_->received(neomcp::connection_unit, message);
                }
                return neomcp::Reception::accepted;
            }
            if (parsed.is_array()) {
                bool saw_list_changed = false;
                inspect_notifications_and_batch(parsed, saw_list_changed);
                if (saw_list_changed) {
                    trigger_tool_list_changed();
                }
                neomcp::json server_reqs = neomcp::json::array();
                for (const auto& elem : parsed) {
                    if (elem.is_object() && elem.contains("method") && elem.contains("id")) {
                        server_reqs.push_back(elem);
                        continue;
                    }
                    if (pending && elem.is_object() && !elem.contains("method") &&
                        elem.contains("id") && elem.at("id").is_string() &&
                        elem.at("id").get_ref<const std::string&>() == pending->wire_id) {
                        resolve_custom_message(pending, elem);
                    }
                }
                if (!server_reqs.empty()) {
                    const std::string req_str = neomcp::serialize(server_reqs);
                    return downstream_->received(neomcp::connection_unit, req_str);
                }
                return neomcp::Reception::accepted;
            }
            if (pending && parsed.is_object()) {
                resolve_custom_message(pending, parsed);
            }
            return neomcp::Reception::accepted;
        }

        if (!parsed.is_discarded()) {
            // Check custom stdio side-channel response (object or batch entries with kCustomIdPrefix).

            if (obs_->is_stdio && parsed.is_object() && !parsed.contains("method") &&
                parsed.contains("id") && parsed.at("id").is_string()) {
                const auto& id_str = parsed.at("id").get_ref<const std::string&>();
                if (id_str.rfind(kCustomIdPrefix, 0) == 0) {
                    std::shared_ptr<PendingCustomCall> pending;
                    {
                        std::lock_guard lk(obs_->mu);
                        auto it = obs_->custom_by_id.find(id_str);
                        if (it != obs_->custom_by_id.end()) {
                            pending = it->second;
                            obs_->custom_by_id.erase(it);
                        }
                    }
                    if (pending) {
                        resolve_custom_message(pending, parsed);
                    }
                    return neomcp::Reception::accepted;
                }
            }

            bool response_present = false;
            if (obs_->is_stdio && parsed.is_array()) {
                bool filtered = false;
                neomcp::json remaining = neomcp::json::array();
                for (const auto& elem : parsed) {
                    if (elem.is_object() && !elem.contains("method") && elem.contains("id")) {
                        if (elem.at("id").is_string()) {
                            const auto& id_str = elem.at("id").get_ref<const std::string&>();
                            if (id_str.rfind(kCustomIdPrefix, 0) == 0) {
                                filtered = true;
                                std::shared_ptr<PendingCustomCall> pending;
                                {
                                    std::lock_guard lk(obs_->mu);
                                    auto it = obs_->custom_by_id.find(id_str);
                                    if (it != obs_->custom_by_id.end()) {
                                        pending = it->second;
                                        obs_->custom_by_id.erase(it);
                                    }
                                }
                                if (pending) {
                                    resolve_custom_message(pending, elem);
                                }
                                continue;
                            }
                        }
                        const std::string key = neomcp::serialize(elem.at("id"));
                        bool is_abandoned = false;
                        {
                            std::lock_guard lk(obs_->mu);
                            is_abandoned = obs_->consume_abandoned_wire_id_locked(key);
                        }
                        if (is_abandoned) {
                            filtered = true;
                            continue;
                        }
                        response_present = true;
                    }
                    remaining.push_back(elem);
                }
                if (filtered) {
                    if (remaining.empty()) {
                        return neomcp::Reception::accepted;
                    }
                    bool saw_list_changed = false;
                    inspect_notifications_and_batch(remaining, saw_list_changed);
                    if (saw_list_changed) {
                        trigger_tool_list_changed();
                    }
                    stdio_filtered_msg = neomcp::serialize(remaining);
                    forward_message = *stdio_filtered_msg;
                }
            }

            // Capture HTTP-status + JSON-RPC error body and raw initialize result.
            if (parsed.is_object()) {
                if (is_jsonrpc_error_object(parsed)) {
                    const auto& err = parsed.at("error");
                    int rpc_code = 0;
                    if (valid_rpc_code(err.at("code"), rpc_code)) {
                        std::lock_guard lk(obs_->mu);
                        if (!obs_->abandoned_units.count(unit)) {
                            int status = 0;
                            auto st_it = obs_->unit_statuses.find(unit);
                            if (st_it != obs_->unit_statuses.end()) status = st_it->second;
                            if (status != 0 && (status < 200 || status >= 300)) {
                                ObservedRpcError obs_err;
                                obs_err.unit = unit;
                                obs_err.status = status;
                                obs_err.code = rpc_code;
                                obs_err.message = err.at("message").get<std::string>();
                                if (err.contains("data")) {
                                    obs_err.raw_data = err.at("data");
                                }
                                obs_->erase_call_http_status_locked(unit);
                                if (obs_->initializing) {
                                    obs_->last_open_rpc_error = obs_err;
                                } else {
                                    obs_->record_call_rpc_error_locked(std::move(obs_err));
                                }
                            }
                        }
                    }
                } else if (parsed.contains("result") && parsed.at("result").is_object()) {
                    const auto& res_obj = parsed.at("result");
                    if (res_obj.contains("protocolVersion") &&
                        res_obj.contains("capabilities") && res_obj.contains("serverInfo")) {
                        std::lock_guard lk(obs_->mu);
                        if (obs_->initializing && !obs_->raw_initialize_result) {
                            obs_->raw_initialize_result = res_obj;
                        }
                    }
                }
                if (!parsed.contains("method") && parsed.contains("id")) {
                    const std::string key = neomcp::serialize(parsed.at("id"));
                    std::lock_guard lk(obs_->mu);
                    if (!obs_->consume_abandoned_wire_id_locked(key) &&
                        !obs_->abandoned_units.count(unit)) {
                        allow_unknown = true;
                    }
                }
            } else if (parsed.is_array()) {
                if (!obs_->is_stdio) {
                    for (const auto& elem : parsed) {
                        if (elem.is_object() && !elem.contains("method") && elem.contains("id")) {
                            const std::string key = neomcp::serialize(elem.at("id"));
                            std::lock_guard lk(obs_->mu);
                            if (!obs_->consume_abandoned_wire_id_locked(key) &&
                                !obs_->abandoned_units.count(unit)) {
                                allow_unknown = true;
                            }
                        }
                    }
                } else if (response_present) {
                    allow_unknown = true;
                }
            }

            if (!stdio_filtered_msg) {
                bool saw_list_changed = false;
                inspect_notifications_and_batch(parsed, saw_list_changed);
                if (saw_list_changed) {
                    trigger_tool_list_changed();
                }
            }
        }

        if (allow_unknown) {
            std::lock_guard lk(obs_->mu);
            obs_->allow_unknown_id_diag = true;
        }
        struct AllowReset {
            std::shared_ptr<ObservationState> obs;
            bool active;
            ~AllowReset() {
                if (!active) return;
                std::lock_guard lk(obs->mu);
                obs->allow_unknown_id_diag = false;
            }
        } reset_guard{obs_, allow_unknown};
        return downstream_->received(unit, forward_message);
    }

    void resolve_custom_message(const std::shared_ptr<PendingCustomCall>& call,
                                const neomcp::json& parsed) {
        std::shared_ptr<StrandWakeBox> wake_box;
        {
            std::lock_guard lk(obs_->mu);
            if (call->completed) return;
            if (!parsed.contains("jsonrpc") || !parsed.at("jsonrpc").is_string() ||
                parsed.at("jsonrpc") != "2.0") {
                call->completed = true;
                call->transport_error = MCPTransportError(
                    MCPFailure::protocol, "MCP JSON-RPC response is not a JSON-RPC 2.0 object");
            } else if (!parsed.contains("id") ||
                       !parsed.at("id").is_string() ||
                       parsed.at("id").get_ref<const std::string&>() != call->wire_id) {
                call->completed = true;
                call->transport_error = MCPTransportError(
                    MCPFailure::protocol, "MCP JSON-RPC response id does not match the request");
            } else if (parsed.contains("error") && !parsed.contains("result")) {
                const auto& err = parsed.at("error");
                int rpc_code = 0;
                if (!err.is_object() || !err.contains("code") ||
                    !valid_rpc_code(err.at("code"), rpc_code) ||
                    !err.contains("message") || !err.at("message").is_string()) {
                    call->completed = true;
                    call->transport_error = MCPTransportError(
                        MCPFailure::protocol,
                        "MCP JSON-RPC error must contain integer code and string message");
                } else {
                    ObservedRpcError rpc;
                    rpc.status = call->http_status.value_or(0);
                    if (rpc.status >= 200 && rpc.status < 300) rpc.status = 0;
                    rpc.code = rpc_code;
                    rpc.message = err.at("message").get<std::string>();
                    if (err.contains("data")) rpc.raw_data = err.at("data");
                    call->completed = true;
                    call->rpc_error = std::move(rpc);
                }
            } else if (parsed.contains("result") && !parsed.contains("error")) {
                call->completed = true;
                call->succeeded = true;
                call->result = parsed.at("result");
            } else {
                call->completed = true;
                call->transport_error = MCPTransportError(
                    MCPFailure::protocol,
                    "MCP JSON-RPC response must contain exactly one of result or error");
            }
            wake_box = call->wake_box;
        }
        if (wake_box) wake_box->wake();
    }

    void stream_event(neomcp::UnitId unit, neomcp::StreamEvent event) override {
        // Intercept events belonging to custom HTTP exchanges first.
        if (!obs_->is_stdio && unit >= kCustomUnitBase) {
            handle_custom_http_stream_event(unit, std::move(event));
            return;
        }

        // Capture HTTP status / SessionExpired / AuthorizationDenied / notifications/initialized.
        bool forward = true;
        std::shared_ptr<StrandWakeBox> init_box;
        std::vector<std::shared_ptr<StrandWakeBox>> custom_boxes;
        {
            std::lock_guard lk(obs_->mu);
            const bool superseded = (obs_->raw_inner != nullptr && obs_->raw_inner != inner_.get());
            if (!superseded) {
                const bool is_abandoned = obs_->abandoned_units.count(unit) > 0;
                const bool is_init_notif =
                    !obs_->is_stdio && obs_->init_notif_unit && *obs_->init_notif_unit == unit;
                if (const auto* head = std::get_if<neomcp::ResponseHead>(&event)) {
                    if (!is_abandoned) {
                        obs_->unit_statuses[unit] = head->status;
                        if (is_init_notif) {
                            obs_->init_notif_status = head->status;
                        } else if (head->status < 200 || head->status >= 300) {
                            if (obs_->initializing) {
                                obs_->last_open_status = head->status;
                            } else {
                                obs_->record_call_http_status_locked(unit, head->status);
                            }
                        }
                    }
                } else if (const auto* denied = std::get_if<neomcp::AuthorizationDenied>(&event)) {
                    if (!is_abandoned) {
                        obs_->unit_statuses[unit] = denied->status;
                        if (is_init_notif) {
                            obs_->init_notif_status = denied->status;
                            obs_->init_notif_failed = true;
                            obs_->init_notif_done = true;
                            obs_->init_notif_error = denied->failure.message;
                            init_box = obs_->init_notif_wake_box;
                        } else if (obs_->initializing) {
                            obs_->last_open_status = denied->status;
                        } else {
                            obs_->record_call_http_status_locked(unit, denied->status);
                        }
                    }
                } else if (const auto* expired = std::get_if<neomcp::SessionExpired>(&event)) {
                    obs_->unit_statuses.erase(unit);
                    obs_->abandoned_units.erase(unit);
                    if (!is_abandoned) {
                        if (is_init_notif) {
                            obs_->init_notif_status = 404;
                            obs_->init_notif_failed = true;
                            obs_->init_notif_done = true;
                            obs_->init_notif_error =
                                "HTTP 404 session expired during notifications/initialized";
                            init_box = obs_->init_notif_wake_box;
                        } else if (obs_->initializing) {
                            obs_->last_open_status = 404;
                        } else if (expired->current) {
                            obs_->record_call_http_status_locked(unit, 404);
                        }
                    }
                } else if (std::holds_alternative<neomcp::StreamEnded>(event)) {
                    if (is_init_notif && !obs_->init_notif_done) {
                        const int st = obs_->init_notif_status;
                        obs_->init_notif_failed = (st != 0 && (st < 200 || st >= 300));
                        obs_->init_notif_done = true;
                        init_box = obs_->init_notif_wake_box;
                    }
                    if (obs_->is_stdio && unit == neomcp::connection_unit) {
                        if (!obs_->stdio_connection_error) {
                            obs_->stdio_connection_error = "MCP stdio transport ended";
                        }
                        const MCPFailure f = obs_->stopped.load() ? MCPFailure::shutdown : MCPFailure::connection;
                        custom_boxes = obs_->fail_all_custom_locked(f, "MCP stdio transport ended");
                    }
                    if (!obs_->is_stdio && unit != neomcp::connection_unit) {
                        obs_->unit_statuses.erase(unit);
                        obs_->abandoned_units.erase(unit);
                    }
                } else if (const auto* lost = std::get_if<neomcp::StreamLost>(&event)) {
                    if (is_init_notif && !obs_->init_notif_done) {
                        obs_->init_notif_failed = true;
                        obs_->init_notif_done = true;
                        obs_->init_notif_error = lost->cause;
                        init_box = obs_->init_notif_wake_box;
                    }
                    if (obs_->is_stdio && unit == neomcp::connection_unit) {
                        if (!obs_->stdio_connection_error) {
                            obs_->stdio_connection_error = "MCP stdio transport ended";
                        }
                        const MCPFailure f = obs_->stopped.load() ? MCPFailure::shutdown : MCPFailure::connection;
                        custom_boxes = obs_->fail_all_custom_locked(f, "MCP stdio transport ended");
                    }
                    if (!obs_->is_stdio && unit != neomcp::connection_unit) {
                        obs_->unit_statuses.erase(unit);
                        obs_->abandoned_units.erase(unit);
                    }
                } else if (const auto* failed = std::get_if<neomcp::SendFailed>(&event)) {
                    if (is_init_notif && !obs_->init_notif_done) {
                        obs_->init_notif_failed = true;
                        obs_->init_notif_done = true;
                        obs_->init_notif_error = failed->cause;
                        init_box = obs_->init_notif_wake_box;
                    }
                    if (obs_->is_stdio && unit == neomcp::connection_unit) {
                        if (!obs_->stdio_connection_error) {
                            obs_->stdio_connection_error = "MCP stdio transport ended";
                        }
                        const MCPFailure f = obs_->stopped.load() ? MCPFailure::shutdown : MCPFailure::connection;
                        custom_boxes = obs_->fail_all_custom_locked(f, "MCP stdio transport ended");
                    }
                    if (!obs_->is_stdio && unit != neomcp::connection_unit) {
                        obs_->unit_statuses.erase(unit);
                        obs_->abandoned_units.erase(unit);
                    }
                } else if (std::holds_alternative<neomcp::ProcessExited>(event)) {
                    if (!obs_->stdio_connection_error) {
                        obs_->stdio_connection_error = "MCP stdio server process exited";
                    }
                    const MCPFailure f = obs_->stopped.load() ? MCPFailure::shutdown : MCPFailure::connection;
                    custom_boxes = obs_->fail_all_custom_locked(f, "MCP stdio server process exited");
                }
            }
        }
        if (init_box) init_box->wake();
        for (const auto& box : custom_boxes) {
            if (box) box->wake();
        }
        if (forward) {
            downstream_->stream_event(unit, std::move(event));
        }
    }

    void handle_custom_http_stream_event(neomcp::UnitId unit, neomcp::StreamEvent event) {
        std::shared_ptr<StrandWakeBox> wake_box;
        {
            std::lock_guard lk(obs_->mu);
            if (obs_->raw_inner != nullptr && obs_->raw_inner != inner_.get()) return;
            auto it = obs_->custom_by_unit.find(unit);
            if (it == obs_->custom_by_unit.end()) return;
            auto call = it->second;
            if (const auto* head = std::get_if<neomcp::ResponseHead>(&event)) {
                call->http_status = head->status;
                return;
            }
            if (std::holds_alternative<neomcp::StreamEventId>(event) ||
                std::holds_alternative<neomcp::StreamRetryAdvice>(event) ||
                std::holds_alternative<neomcp::AuthorizationHold>(event)) {
                return;
            }
            if (call->completed) {
                obs_->custom_by_unit.erase(unit);
                obs_->custom_by_id.erase(call->wire_id);
                return;
            }
            if (const auto* denied = std::get_if<neomcp::AuthorizationDenied>(&event)) {
                call->completed = true;
                call->transport_error = MCPTransportError(
                    MCPFailure::http_status,
                    "MCP server returned HTTP " + std::to_string(denied->status),
                    denied->status);
            } else if (std::holds_alternative<neomcp::SessionExpired>(event)) {
                call->http_status = 404;
                call->completed = true;
                call->session_expired = true;
            } else if (std::holds_alternative<neomcp::StreamEnded>(event)) {
                const int st = call->http_status.value_or(0);
                call->completed = true;
                if (st != 0 && (st < 200 || st >= 300)) {
                    call->transport_error = MCPTransportError(
                        MCPFailure::http_status,
                        "MCP HTTP error " + std::to_string(st), st);
                } else {
                    call->transport_error = MCPTransportError(
                        obs_->stopped.load() ? MCPFailure::shutdown : MCPFailure::connection,
                        "MCP HTTP stream ended without a response");
                }
            } else if (const auto* lost = std::get_if<neomcp::StreamLost>(&event)) {
                call->completed = true;
                call->transport_error = MCPTransportError(
                    obs_->stopped.load() ? MCPFailure::shutdown : MCPFailure::connection,
                    lost->cause);
            } else if (const auto* failed = std::get_if<neomcp::SendFailed>(&event)) {
                call->completed = true;
                call->transport_error = MCPTransportError(
                    obs_->stopped.load() ? MCPFailure::shutdown : MCPFailure::connection,
                    failed->cause);
            }
            wake_box = call->wake_box;
            obs_->custom_by_unit.erase(unit);
            obs_->custom_by_id.erase(call->wire_id);
        }
        if (wake_box) wake_box->wake();
    }

    void restarted() override { downstream_->restarted(); }

    void diagnostic(neomcp::Diagnostic d) override {
        downstream_->diagnostic(std::move(d));
    }

    std::unique_ptr<neomcp::Transport> inner_;
    std::shared_ptr<ObservationState> obs_;
    neomcp::ConnectionStreamMode stream_mode_;
    neomcp::TransportEvents* downstream_ = nullptr;
};

MCPFailure map_client_error_kind(neomcp::ClientErrorKind kind,
                                 bool is_stdio,
                                 bool has_stdio_protocol_error,
                                 std::optional<int> status,
                                 bool during_open,
                                 bool was_stopped) {
    if (was_stopped) return MCPFailure::shutdown;
    if (has_stdio_protocol_error) return MCPFailure::protocol;

    switch (kind) {
        case neomcp::ClientErrorKind::closed:
            return was_stopped ? MCPFailure::shutdown : MCPFailure::connection;
        case neomcp::ClientErrorKind::cancelled:
            return MCPFailure::cancelled;
        case neomcp::ClientErrorKind::timed_out:
        case neomcp::ClientErrorKind::handshake_timed_out:
        case neomcp::ClientErrorKind::input_timed_out:
            return MCPFailure::timeout;
        case neomcp::ClientErrorKind::http_status:
        case neomcp::ClientErrorKind::authorization_required:
        case neomcp::ClientErrorKind::authorization_failed:
            if (status && (*status < 200 || *status >= 300)) return MCPFailure::http_status;
            return MCPFailure::connection;
        case neomcp::ClientErrorKind::malformed_answer:
        case neomcp::ClientErrorKind::message_too_large:
        case neomcp::ClientErrorKind::bad_content_type:
        case neomcp::ClientErrorKind::unserved_revision:
        case neomcp::ClientErrorKind::version_refused:
        case neomcp::ClientErrorKind::no_common_revision:
        case neomcp::ClientErrorKind::unsupported_method:
        case neomcp::ClientErrorKind::header_value:
        case neomcp::ClientErrorKind::cursor_not_echoable:
        case neomcp::ClientErrorKind::no_structured_results:
            return MCPFailure::protocol;
        case neomcp::ClientErrorKind::too_many_restarts:
            if (!is_stdio && status && (*status < 200 || *status >= 300)) {
                return MCPFailure::http_status;
            }
            return MCPFailure::connection;
        case neomcp::ClientErrorKind::transport:
        case neomcp::ClientErrorKind::server_exited:
        case neomcp::ClientErrorKind::stream_lost:
        case neomcp::ClientErrorKind::send_failed:
            if (during_open && status && (*status < 200 || *status >= 300)) {
                return MCPFailure::http_status;
            }
            return MCPFailure::connection;
        case neomcp::ClientErrorKind::handshake_refused:
            if (status && (*status < 200 || *status >= 300)) return MCPFailure::http_status;
            return MCPFailure::protocol;
        case neomcp::ClientErrorKind::server_error:
            return MCPFailure::protocol;
        default:
            return MCPFailure::connection;
    }
}

[[noreturn]] void throw_translated_error(const neomcp::ClientError& err,
                                         const std::shared_ptr<ObservationState>& obs,
                                         bool during_open,
                                         const std::string& server_url,
                                         bool was_stopped,
                                         std::uint64_t call_start_seq = 0) {
    if (was_stopped) {
        throw_shutdown();
    }

    if (err.kind == neomcp::ClientErrorKind::server_error && err.code) {
        int http_status = 0;
        if (obs) {
            std::lock_guard lk(obs->mu);
            if (during_open) {
                if (obs->last_open_rpc_error && obs->last_open_rpc_error->code == *err.code &&
                    obs->last_open_rpc_error->message == err.message) {
                    http_status = obs->last_open_rpc_error->status;
                    obs->last_open_rpc_error.reset();
                }
            } else {
                for (auto it = obs->recent_call_rpc_errors.begin();
                     it != obs->recent_call_rpc_errors.end(); ++it) {
                    if (it->seq >= call_start_seq &&
                        it->code == *err.code && it->message == err.message) {
                        http_status = it->status;
                        obs->recent_call_rpc_errors.erase(it);
                        break;
                    }
                }
            }
        }
        json data = to_neograph_json(err.data);
        throw MCPError(*err.code, "MCP JSON-RPC error: " + err.message, std::move(data), http_status);
    }

    std::optional<int> status;
    std::optional<ObservedRpcError> obs_rpc;
    std::optional<std::string> stdio_proto;
    bool unknown_id = false;
    bool is_stdio = false;
    const bool may_consume_http_status =
        during_open ||
        err.kind == neomcp::ClientErrorKind::http_status ||
        err.kind == neomcp::ClientErrorKind::authorization_required ||
        err.kind == neomcp::ClientErrorKind::authorization_failed ||
        err.kind == neomcp::ClientErrorKind::too_many_restarts ||
        err.kind == neomcp::ClientErrorKind::handshake_refused;
    const bool may_consume_unknown_id =
        err.kind == neomcp::ClientErrorKind::stream_lost ||
        err.kind == neomcp::ClientErrorKind::malformed_answer ||
        err.kind == neomcp::ClientErrorKind::handshake_refused;
    const bool may_consume_obs_rpc =
        during_open ||
        err.kind == neomcp::ClientErrorKind::http_status ||
        err.kind == neomcp::ClientErrorKind::handshake_refused;

    if (obs) {
        std::lock_guard lk(obs->mu);
        is_stdio = obs->is_stdio;
        if (may_consume_http_status) {
            if (during_open) {
                status = obs->last_open_status;
            } else {
                for (auto it = obs->recent_call_http_statuses.begin();
                     it != obs->recent_call_http_statuses.end(); ++it) {
                    if (it->seq >= call_start_seq) {
                        status = it->status;
                        obs->recent_call_http_statuses.erase(it);
                        break;
                    }
                }
            }
        }
        if (may_consume_obs_rpc) {
            if (during_open && obs->last_open_rpc_error) {
                obs_rpc = std::move(*obs->last_open_rpc_error);
                obs->last_open_rpc_error.reset();
            } else if (!during_open) {
                for (auto it = obs->recent_call_rpc_errors.begin();
                     it != obs->recent_call_rpc_errors.end(); ++it) {
                    if (it->seq >= call_start_seq) {
                        obs_rpc = std::move(*it);
                        obs->recent_call_rpc_errors.erase(it);
                        break;
                    }
                }
            }
        }
        stdio_proto = obs->stdio_protocol_error;
        if (may_consume_unknown_id) {
            for (auto it = obs->recent_unknown_ids.begin();
                 it != obs->recent_unknown_ids.end(); ++it) {
                if (it->seq >= call_start_seq) {
                    obs->recent_unknown_ids.erase(it);
                    unknown_id = true;
                    break;
                }
            }
        }
    }

    if (obs_rpc) {
        json data = to_neograph_json(obs_rpc->raw_data);
        throw MCPError(obs_rpc->code,
                       "MCP JSON-RPC error: " + obs_rpc->message,
                       std::move(data),
                       obs_rpc->status);
    }

    if (stdio_proto) {
        throw MCPTransportError(MCPFailure::protocol, *stdio_proto);
    }
    if (unknown_id) {
        throw MCPTransportError(MCPFailure::protocol,
                                "MCP JSON-RPC response id does not match the request");
    }

    const MCPFailure failure = map_client_error_kind(
        err.kind, is_stdio, stdio_proto.has_value(), status, during_open, was_stopped);
    const int http_st = (failure == MCPFailure::http_status && status) ? *status : 0;
    std::string msg = err.message.empty() ? std::string(neomcp::to_string(err.kind)) : err.message;
    if (err.kind == neomcp::ClientErrorKind::unserved_revision && !err.server_revisions.empty()) {
        msg += " (server answered: " + err.server_revisions.front() + ")";
    }
    if (http_st != 0) {
        msg = "MCP HTTP " + std::to_string(http_st) +
              (server_url.empty() ? "" : " (" + server_url + ")") +
              ": " + msg;
    }
    throw MCPTransportError(failure, std::move(msg), http_st);
}

[[noreturn]] void throw_rpc_bound(std::chrono::steady_clock::time_point deadline,
                                  const std::shared_ptr<graph::CancelToken>& cancel_token,
                                  const ObservationState& obs) {
    if (obs.stopped.load()) throw_shutdown();
    if (cancel_token && cancel_token->is_cancelled()) {
        throw MCPTransportError(MCPFailure::cancelled, "MCP RPC cancelled");
    }
    if (deadline <= std::chrono::steady_clock::now()) {
        throw MCPTransportError(MCPFailure::timeout, "MCP RPC deadline elapsed");
    }
    throw_shutdown();
}

void validate_tool_result(const CallToolResult& result,
                          const json& output_schema) {
    if (output_schema.is_null() || result.is_error) return;
    try {
        validate_json_schema(output_schema, "outputSchema");
    } catch (const std::invalid_argument&) {
        return;
    }
    if (result.structured_content.is_null()) {
        throw std::runtime_error(
            "MCP tool advertised outputSchema but returned no structuredContent");
    }
    try {
        validate_json_value(result.structured_content, output_schema,
                            "MCP structuredContent", "$");
    } catch (const std::invalid_argument& error) {
        throw std::runtime_error(error.what());
    }
}

}  // namespace

namespace detail {

class ProtocolSession : public std::enable_shared_from_this<ProtocolSession> {
public:
    ProtocolSession(std::string server_url, MCPClientConfig config)
        : mode_(Mode::http),
          server_url_(std::move(server_url)),
          http_config_(std::move(config)),
          obs_(std::make_shared<ObservationState>(false, kHttpDefaultMaxResponseBytes, 0, 0)) {
        // Store validated static Authorization separately so dynamic overrides stay clean.
        for (const auto& [name, value] : http_config_.headers) {
            if (ascii_iequals(name, "Authorization")) {
                std::lock_guard lk(obs_->mu);
                obs_->static_auth = value;
            }
        }
    }

    ProtocolSession(StdioClientConfig config, bool hardened)
        : mode_(Mode::stdio),
          hardened_stdio_(hardened),
          stdio_config_(std::move(config)),
          obs_(std::make_shared<ObservationState>(
              true,
              stdio_config_.max_frame_bytes,
              stdio_config_.max_stdout_text_lines,
              stdio_config_.max_stdout_text_bytes)) {}

    ~ProtocolSession() {
        shutdown();
    }

    void finish_closing_client(std::unique_ptr<neomcp::Client> owned_client,
                               std::shared_ptr<std::promise<void>> shutdown_promise,
                               bool on_client_thread,
                               const asio::any_io_executor& client_ex) noexcept {
        if (!owned_client) return;
        struct PromiseGuard {
            std::shared_ptr<std::promise<void>> promise;
            ~PromiseGuard() {
                if (promise) {
                    try { promise->set_value(); } catch (...) {}
                }
            }
        };
        auto promise_guard = std::make_shared<PromiseGuard>(PromiseGuard{std::move(shutdown_promise)});
        if (!on_client_thread) {
            try { static_cast<void>(owned_client->close()); } catch (...) {}
            owned_client.reset();
        } else {
            auto held = std::make_shared<std::unique_ptr<neomcp::Client>>(std::move(owned_client));
            try {
                asio::post(client_ex, [held, promise_guard]() mutable {
                    held.reset();
                    promise_guard.reset();
                });
            } catch (...) {
                held.reset();
            }
        }
    }

    void shutdown() noexcept {
        obs_->stopped.store(true);
        bool on_client_thread = false;
        asio::any_io_executor client_ex;
        {
            std::lock_guard lk(obs_->mu);
            if (obs_->client_thread_id && *obs_->client_thread_id == std::this_thread::get_id()) {
                on_client_thread = true;
            }
            client_ex = obs_->client_executor;
        }
        std::unique_ptr<neomcp::Client> owned_client;
        std::shared_ptr<std::promise<void>> shutdown_promise;
        std::shared_future<void> wait_future;
        {
            std::lock_guard lk(mu_);
            lifecycle_ = Lifecycle::shutdown;
            owned_client = std::move(client_);
            governing_profile_.reset();
            if (owned_client) {
                try {
                    shutdown_promise = std::make_shared<std::promise<void>>();
                    shutdown_future_ = shutdown_promise->get_future().share();
                } catch (...) {
                }
            } else if (shutdown_future_.valid()) {
                wait_future = shutdown_future_;
            }
        }
        obs_->request_stop_all();
        if (owned_client) {
            finish_closing_client(
                std::move(owned_client), std::move(shutdown_promise), on_client_thread, client_ex);
        } else if (!on_client_thread && wait_future.valid()) {
            try { wait_future.wait(); } catch (...) {}
        }
    }

    bool initialize(const std::string& client_name,
                    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max(),
                    std::shared_ptr<graph::CancelToken> cancel_token = {}) {
        return async::run_sync(initialize_async(client_name, deadline, std::move(cancel_token)));
    }

    asio::awaitable<std::unique_ptr<neomcp::Client>> initialize_on_strand(
        neomcp::ClientOptions options,
        std::unique_ptr<neomcp::Transport> transport,
        std::chrono::steady_clock::time_point deadline,
        std::shared_ptr<graph::CancelToken> cancel_token) {
        auto strand_ex = co_await asio::this_coro::executor;
        auto open_sig = std::make_shared<asio::cancellation_signal>();
        auto init_wake = std::make_shared<asio::steady_timer>(strand_ex);
        init_wake->expires_at(deadline);

        auto wake_box = std::make_shared<StrandWakeBox>();
        wake_box->ex = strand_ex;
        wake_box->timer = init_wake;
        wake_box->extra = [open_sig]() {
            open_sig->emit(asio::cancellation_type::all);
        };
        {
            std::lock_guard lk(obs_->mu);
            obs_->init_notif_wake_box = wake_box;
        }
        auto waiter = std::make_shared<ActiveWaiter>();
        waiter->wake_box = wake_box;
        const std::uint64_t waiter_id = register_waiter(waiter);

        std::optional<std::stop_callback<std::function<void()>>> cancel_cb;
        if (cancel_token) {
            cancel_cb.emplace(cancel_token->stop_token(), [wake_box]() {
                wake_box->wake();
            });
        }

        std::shared_ptr<asio::steady_timer> deadline_timer;
        if (deadline != std::chrono::steady_clock::time_point::max()) {
            deadline_timer = std::make_shared<asio::steady_timer>(strand_ex);
            deadline_timer->expires_at(deadline);
            deadline_timer->async_wait([waiter, wake_box](const std::error_code& ec) {
                if (!ec) {
                    waiter->deadline_fired.store(true);
                    wake_box->wake();
                }
            });
        }

        auto reset_initializing = [this] {
            std::lock_guard lk(obs_->mu);
            obs_->initializing = false;
            obs_->init_notif_wake_box.reset();
        };

        auto cleanup_waiter = [&]() {
            if (deadline_timer) {
                try { deadline_timer->cancel(); } catch (...) {}
            }
            cancel_cb.reset();
            unregister_waiter(waiter_id);
        };

        struct InitStrandCleanup {
            std::function<void()> on_exit;
            std::shared_ptr<StrandWakeBox> box;
            ~InitStrandCleanup() {
                if (on_exit) {
                    try { on_exit(); } catch (...) {}
                }
                if (box) box->disarm();
            }
        } strand_cleanup{[&]() {
            cleanup_waiter();
            reset_initializing();
        }, wake_box};

        // Check bounds again right before spawning open.
        if (obs_->stopped.load() || (cancel_token && cancel_token->is_cancelled()) ||
            deadline <= std::chrono::steady_clock::now()) {
            cleanup_waiter();
            reset_initializing();
            throw_rpc_bound(deadline, cancel_token, *obs_);
        }

        auto cs = co_await asio::this_coro::cancellation_state;
        if (cs.cancelled() != asio::cancellation_type::none) {
            cleanup_waiter();
            reset_initializing();
            throw MCPTransportError(MCPFailure::cancelled, "MCP initialize cancelled");
        }

        std::optional<neomcp::Result<neomcp::Client>> opened_opt;
        {
            struct CoroSlotForwarder {
                asio::cancellation_slot slot;
                ~CoroSlotForwarder() {
                    if (slot.is_connected()) slot.clear();
                }
            } slot_forwarder{cs.slot()};
            if (slot_forwarder.slot.is_connected()) {
                slot_forwarder.slot.assign([wake_box](asio::cancellation_type) {
                    wake_box->wake();
                });
            }
            auto open_op = neomcp::Client::async_open(std::move(options), std::move(transport));
            opened_opt.emplace(co_await asio::co_spawn(
                strand_ex,
                std::move(open_op),
                asio::bind_cancellation_slot(open_sig->slot(), asio::use_awaitable)));
        }
        auto& opened = *opened_opt;
        const bool coro_cancelled_open =
            (co_await asio::this_coro::cancellation_state).cancelled() != asio::cancellation_type::none;

        if (!opened) {
            const bool was_stopped = obs_->stopped.load();
            const bool was_deadline = waiter->deadline_fired.load();
            cleanup_waiter();
            reset_initializing();
            const auto& err = opened.error();
            if (was_stopped) {
                throw_shutdown();
            }
            if (coro_cancelled_open || (cancel_token && cancel_token->is_cancelled())) {
                if (mode_ == Mode::stdio && hardened_stdio_) shutdown();
                throw MCPTransportError(MCPFailure::cancelled, "MCP initialize cancelled");
            }
            if (was_deadline || deadline <= std::chrono::steady_clock::now() ||
                err.kind == neomcp::ClientErrorKind::handshake_timed_out ||
                err.kind == neomcp::ClientErrorKind::timed_out) {
                if (deadline != std::chrono::steady_clock::time_point::max() &&
                    std::chrono::steady_clock::now() < deadline &&
                    (deadline - std::chrono::steady_clock::now()) <= std::chrono::milliseconds(10)) {
                    asio::steady_timer settle(strand_ex);
                    settle.expires_at(deadline);
                    std::error_code sec;
                    co_await settle.async_wait(asio::redirect_error(asio::use_awaitable, sec));
                }
                if (mode_ == Mode::stdio && hardened_stdio_) shutdown();
                throw MCPTransportError(MCPFailure::timeout, "MCP initialize timed out");
            }
            if (err.kind == neomcp::ClientErrorKind::cancelled) {
                if (mode_ == Mode::stdio && hardened_stdio_) shutdown();
                throw MCPTransportError(MCPFailure::cancelled, "MCP initialize cancelled");
            }
            if (err.kind == neomcp::ClientErrorKind::unserved_revision ||
                (mode_ == Mode::stdio && hardened_stdio_)) {
                shutdown();
            }
            throw_translated_error(err, obs_, true, server_url_, was_stopped);
        }

        auto opened_client = std::make_unique<neomcp::Client>(std::move(*opened));
        if (obs_->stopped.load() || coro_cancelled_open ||
            (cancel_token && cancel_token->is_cancelled())) {
            const bool was_stopped = obs_->stopped.load();
            cleanup_waiter();
            reset_initializing();
            try { static_cast<void>(opened_client->close()); } catch (...) {}
            opened_client.reset();
            if (was_stopped) throw_shutdown();
            if (mode_ == Mode::stdio && hardened_stdio_) shutdown();
            throw MCPTransportError(MCPFailure::cancelled, "MCP initialize cancelled");
        }

        // On HTTP, await notifications/initialized HTTP completion before marking initialized.
        if (mode_ == Mode::http) {
            bool need_wait = false;
            bool coro_cancelled = false;
            {
                std::lock_guard lk(obs_->mu);
                need_wait = obs_->init_notif_unit.has_value() && !obs_->init_notif_done;
            }
            if (need_wait) {
                const auto notif_deadline = std::min(
                    deadline,
                    std::chrono::steady_clock::now() + base_request_timeout());
                init_wake->expires_at(notif_deadline);
                for (;;) {
                    {
                        std::lock_guard lk(obs_->mu);
                        if (obs_->init_notif_done || obs_->stopped.load() ||
                            (cancel_token && cancel_token->is_cancelled()) ||
                            std::chrono::steady_clock::now() >= notif_deadline) {
                            break;
                        }
                    }
                    if ((co_await asio::this_coro::cancellation_state).cancelled() !=
                        asio::cancellation_type::none) {
                        coro_cancelled = true;
                        break;
                    }
                    std::error_code wec;
                    co_await init_wake->async_wait(asio::redirect_error(asio::use_awaitable, wec));
                }
            }
            bool notif_done = false;
            bool notif_failed = false;
            int notif_status = 0;
            std::string notif_error;
            {
                std::lock_guard lk(obs_->mu);
                notif_done = !obs_->init_notif_unit.has_value() || obs_->init_notif_done;
                notif_failed = obs_->init_notif_failed;
                notif_status = obs_->init_notif_status;
                notif_error = obs_->init_notif_error;
            }
            if (!notif_done || notif_failed || obs_->stopped.load() || coro_cancelled ||
                (cancel_token && cancel_token->is_cancelled())) {
                const bool was_stopped = obs_->stopped.load();
                cleanup_waiter();
                reset_initializing();
                try { static_cast<void>(opened_client->close()); } catch (...) {}
                opened_client.reset();
                if (was_stopped) throw_shutdown();
                if (coro_cancelled || (cancel_token && cancel_token->is_cancelled())) {
                    throw MCPTransportError(MCPFailure::cancelled, "MCP initialize cancelled");
                }
                if (!notif_done || deadline <= std::chrono::steady_clock::now()) {
                    throw MCPTransportError(MCPFailure::timeout, "MCP initialize timed out");
                }
                if (notif_status != 0 && (notif_status < 200 || notif_status >= 300)) {
                    throw MCPTransportError(
                        MCPFailure::http_status,
                        "MCP HTTP " + std::to_string(notif_status) +
                            (server_url_.empty() ? "" : " (" + server_url_ + ")") +
                            ": notifications/initialized rejected",
                        notif_status);
                }
                throw MCPTransportError(
                    MCPFailure::connection,
                    notif_error.empty() ? "MCP notifications/initialized failed" : notif_error);
            }
        }

        if ((co_await asio::this_coro::cancellation_state).cancelled() !=
            asio::cancellation_type::none) {
            cleanup_waiter();
            reset_initializing();
            try { static_cast<void>(opened_client->close()); } catch (...) {}
            opened_client.reset();
            if (mode_ == Mode::stdio && hardened_stdio_) shutdown();
            throw MCPTransportError(MCPFailure::cancelled, "MCP initialize cancelled");
        }
        cleanup_waiter();
        reset_initializing();
        co_return opened_client;
    }

    asio::awaitable<bool> initialize_async(
        const std::string& client_name,
        std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max(),
        std::shared_ptr<graph::CancelToken> cancel_token = {}) {
        auto self = shared_from_this();
        for (;;) {
            if (obs_->stopped.load()) throw_shutdown();
            if ((co_await asio::this_coro::cancellation_state).cancelled() !=
                asio::cancellation_type::none) {
                throw MCPTransportError(MCPFailure::cancelled, "MCP initialize cancelled");
            }
            if ((cancel_token && cancel_token->is_cancelled()) ||
                deadline <= std::chrono::steady_clock::now()) {
                throw_rpc_bound(deadline, cancel_token, *obs_);
            }
            {
                std::lock_guard lk(mu_);
                if (lifecycle_ == Lifecycle::shutdown) throw_shutdown();
                if (lifecycle_ == Lifecycle::initialized && client_) {
                    co_return true;
                }
                if (lifecycle_ == Lifecycle::created) {
                    lifecycle_ = Lifecycle::initializing;
                    client_name_ = client_name;
                    break;
                }
            }
            asio::steady_timer wait_timer(co_await asio::this_coro::executor);
            wait_timer.expires_after(std::chrono::milliseconds(1));
            std::error_code ec;
            co_await wait_timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        }

        // Guard ensures lifecycle resets on unexpected coroutine unwinding.
        struct InitResetGuard {
            ProtocolSession* self;
            bool committed = false;
            ~InitResetGuard() {
                if (committed) return;
                std::lock_guard lk(self->mu_);
                if (self->lifecycle_ == Lifecycle::initializing) {
                    self->lifecycle_ = self->obs_->stopped.load() ? Lifecycle::shutdown : Lifecycle::created;
                }
            }
        } init_guard{this, false};

        {
            std::lock_guard lk(obs_->mu);
            obs_->initializing = true;
            obs_->last_open_status.reset();
            obs_->last_open_rpc_error.reset();
            obs_->recent_call_http_statuses.clear();
            obs_->recent_call_rpc_errors.clear();
            obs_->unit_statuses.clear();
            obs_->batch_server_request_ids.clear();
            obs_->raw_initialize_result.reset();
            obs_->stdio_protocol_error.reset();
            obs_->stdio_connection_error.reset();
            obs_->wire_id_to_unit.clear();
            obs_->wire_id_order.clear();
            obs_->abandoned_wire_ids.clear();
            obs_->abandoned_wire_id_order.clear();
            obs_->abandoned_units.clear();
            obs_->allow_unknown_id_diag = false;
            obs_->recent_unknown_ids.clear();
            obs_->init_notif_unit.reset();
            obs_->init_notif_done = false;
            obs_->init_notif_failed = false;
            obs_->init_notif_status = 0;
            obs_->init_notif_error.clear();
            obs_->init_notif_wake_box.reset();
            obs_->on_invalidate_schemas = [weak = weak_from_this()] {
                if (auto s = weak.lock()) {
                    std::lock_guard lk(s->mu_);
                    s->output_schemas_.clear();
                }
            };
        }

        auto reset_initializing = [this] {
            std::lock_guard lk(obs_->mu);
            obs_->initializing = false;
            obs_->init_notif_wake_box.reset();
        };

        auto options = build_client_options(client_name, deadline);
        auto transport_or_err = make_observing_transport();
        if (!transport_or_err) {
            reset_initializing();
            throw_translated_error(transport_or_err.error(), obs_, true, server_url_, obs_->stopped.load());
        }

        auto caller_ex = co_await asio::this_coro::executor;
        auto strand_ex = asio::make_strand(caller_ex);
        auto opened_client = co_await asio::co_spawn(
            strand_ex,
            initialize_on_strand(std::move(options), std::move(*transport_or_err), deadline, cancel_token),
            asio::use_awaitable);

        const auto desc = opened_client->server();
        InitializeResult init_res = build_initialize_result(desc);
        if (!is_supported_protocol_version(init_res.protocol_version)) {
            try { static_cast<void>(opened_client->close()); } catch (...) {}
            opened_client.reset();
            shutdown();
            throw MCPTransportError(
                MCPFailure::protocol,
                "MCP server answered unsupported protocolVersion: " + init_res.protocol_version);
        }

        {
            std::unique_lock lk(mu_);
            if (obs_->stopped.load() || lifecycle_ == Lifecycle::shutdown) {
                lk.unlock();
                try { static_cast<void>(opened_client->close()); } catch (...) {}
                opened_client.reset();
                throw_shutdown();
            }
            client_ = std::move(opened_client);
            initialize_result_ = std::move(init_res);
            governing_profile_ = find_profile_by_revision(desc.revision);
            ++session_epoch_;
            lifecycle_ = Lifecycle::initialized;
            init_guard.committed = true;
        }
        co_return true;
    }

    json rpc_call(const std::string& method, const json& params) {
        return async::run_sync(rpc_call_async(method, params));
    }

    asio::awaitable<json> rpc_call_async(
        const std::string& method,
        const json& params = json::object(),
        std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max(),
        std::shared_ptr<graph::CancelToken> cancel_token = {}) {
        auto self = shared_from_this();
        if (obs_->stopped.load()) throw_shutdown();
        if ((cancel_token && cancel_token->is_cancelled()) ||
            deadline <= std::chrono::steady_clock::now()) {
            throw_rpc_bound(deadline, cancel_token, *obs_);
        }

        std::shared_ptr<neomcp::profile::Profile const> gov_profile;
        std::uint64_t call_epoch = 0;
        for (;;) {
            co_await initialize_async("neograph", deadline, cancel_token);
            std::lock_guard lk(mu_);
            if (obs_->stopped.load() || lifecycle_ == Lifecycle::shutdown) {
                throw_shutdown();
            }
            if (lifecycle_ == Lifecycle::initialized && client_) {
                gov_profile = governing_profile_;
                call_epoch = session_epoch_;
                break;
            }
        }

        const bool is_standard = gov_profile && [&]() {
            const auto* req = gov_profile->request(method);
            return req != nullptr && req->from_client;
        }();

        if (!is_standard) {
            co_return co_await custom_rpc_call_async(
                method, params, std::move(gov_profile), call_epoch, deadline, std::move(cancel_token));
        }

        co_return co_await standard_rpc_call_async(
            method, params, deadline, std::move(cancel_token));
    }

    void set_tool_list_changed_handler(std::function<void()> handler) {
        std::lock_guard lk(obs_->mu);
        obs_->on_tool_list_changed = std::move(handler);
    }

    bool is_initialized() const noexcept {
        std::lock_guard lk(mu_);
        return lifecycle_ == Lifecycle::initialized && !obs_->stopped.load();
    }

    InitializeResult get_initialize_result() const {
        std::lock_guard lk(mu_);
        if (lifecycle_ != Lifecycle::initialized) {
            throw std::logic_error("MCP client has not been initialized");
        }
        return initialize_result_;
    }

    ListToolsPage list_tools(const std::optional<std::string>& cursor) {
        initialize("neograph");
        json params = json::object();
        if (cursor) params["cursor"] = *cursor;
        auto page = decode_protocol_result<ListToolsPage>(rpc_call("tools/list", params));
        cache_output_schemas(page);
        return page;
    }

    asio::awaitable<ListToolsPage> list_tools_async(const std::optional<std::string>& cursor) {
        auto self = shared_from_this();
        co_await initialize_async("neograph");
        json params = json::object();
        if (cursor) params["cursor"] = *cursor;
        auto raw = co_await rpc_call_async("tools/list", params);
        auto page = decode_protocol_result<ListToolsPage>(raw);
        cache_output_schemas(page);
        co_return page;
    }

    std::vector<ToolDefinition> get_tool_definitions() {
        std::vector<ToolDefinition> definitions;
        std::optional<std::string> cursor;
        do {
            auto page = list_tools(cursor);
            definitions.insert(definitions.end(),
                               std::make_move_iterator(page.tools.begin()),
                               std::make_move_iterator(page.tools.end()));
            if (page.next_cursor == cursor && cursor) {
                throw std::runtime_error("MCP tools/list returned the same nextCursor repeatedly");
            }
            cursor = std::move(page.next_cursor);
        } while (cursor);
        return definitions;
    }

    json call_tool(const std::string& name, const json& arguments) {
        initialize("neograph");
        json params;
        params["name"] = name;
        params["arguments"] = arguments;
        return rpc_call("tools/call", params);
    }

    CallToolResult call_tool_result(const std::string& name, const json& arguments) {
        auto result = decode_protocol_result<CallToolResult>(call_tool(name, arguments));
        validate_cached_output(name, result);
        return result;
    }

    asio::awaitable<json> call_tool_async(
        const std::string& name,
        const json& arguments,
        std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max(),
        std::shared_ptr<graph::CancelToken> cancel_token = {}) {
        auto self = shared_from_this();
        // MCP never cancels initialization; the call bounds apply to tools/call only.
        co_await initialize_async("neograph");
        json params;
        params["name"] = name;
        params["arguments"] = arguments;
        co_return co_await rpc_call_async("tools/call", params, deadline, std::move(cancel_token));
    }

    asio::awaitable<CallToolResult> call_tool_result_async(
        const std::string& name,
        const json& arguments,
        std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max(),
        std::shared_ptr<graph::CancelToken> cancel_token = {}) {
        auto self = shared_from_this();
        auto raw = co_await call_tool_async(name, arguments, deadline, std::move(cancel_token));
        auto result = decode_protocol_result<CallToolResult>(raw);
        validate_cached_output(name, result);
        co_return result;
    }

private:
    enum class Mode { http, stdio };
    enum class Lifecycle { created, initializing, initialized, renewing, shutdown };

    void cache_output_schemas(const ListToolsPage& page) {
        std::lock_guard lk(mu_);
        for (const auto& tool : page.tools) {
            output_schemas_[tool.name] = tool.output_schema;
        }
    }

    void validate_cached_output(const std::string& name, const CallToolResult& result) {
        json output_schema;
        bool has_output_schema = false;
        {
            std::lock_guard lk(mu_);
            auto it = output_schemas_.find(name);
            if (it != output_schemas_.end()) {
                output_schema = it->second;
                has_output_schema = true;
            }
        }
        if (has_output_schema) validate_tool_result(result, output_schema);
    }

    std::uint64_t register_waiter(const std::shared_ptr<ActiveWaiter>& w) {
        std::lock_guard lk(obs_->mu);
        const auto id = obs_->next_waiter_id++;
        obs_->active_waiters.emplace(id, w);
        return id;
    }

    void unregister_waiter(std::uint64_t id) {
        std::lock_guard lk(obs_->mu);
        auto it = obs_->active_waiters.find(id);
        if (it != obs_->active_waiters.end()) {
            if (it->second) {
                it->second->wake_box.reset();
            }
            obs_->active_waiters.erase(it);
        }
    }

    std::chrono::milliseconds base_request_timeout() const noexcept {
        return mode_ == Mode::http ? http_config_.request_timeout : stdio_config_.request_timeout;
    }

    std::chrono::milliseconds bounded_timeout(
        std::chrono::milliseconds base,
        std::chrono::steady_clock::time_point deadline) const noexcept {
        if (deadline == std::chrono::steady_clock::time_point::max()) return base;
        const auto now = std::chrono::steady_clock::now();
        if (deadline <= now) return std::chrono::milliseconds(1);
        const auto rem = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
        if (rem <= base) {
            // Give neomcp's ms timer a small margin so deadline_timer fires at exact deadline.
            return rem + std::chrono::milliseconds(5);
        }
        return std::max(std::chrono::milliseconds(1), base);
    }

    neomcp::ClientOptions build_client_options(
        const std::string& client_name,
        std::chrono::steady_clock::time_point deadline) const {
        neomcp::ClientOptions opts;
        opts.client_info.name = client_name;
        opts.client_info.version = NEOGRAPH_VERSION_STR;
        opts.profiles = facade_profiles();
        opts.max_message_bytes =
            mode_ == Mode::stdio ? stdio_config_.max_frame_bytes : kHttpDefaultMaxResponseBytes;
        // Disable neomcp's transparent resend of reads/lists on stream/process loss so
        // broken transports surface deterministically as MCPFailure::connection.
        opts.resent_methods.clear();
        // Stdio never auto-restarts a dead subprocess; HTTP allows one session renewal (404).
        opts.max_restarts = (mode_ == Mode::stdio) ? 0u : 1u;

        const auto open_base =
            (mode_ == Mode::stdio && hardened_stdio_)
                ? stdio_config_.startup_timeout
                : base_request_timeout();
        opts.request_timeout = bounded_timeout(open_base, deadline);

        std::weak_ptr<ObservationState> weak_obs = obs_;
        opts.on_diagnostic = [weak_obs](const neomcp::ClientDiagnostic& diag) {
            auto o = weak_obs.lock();
            if (!o) return;
            if (const auto* d = std::get_if<neomcp::Diagnostic>(&diag)) {
                if (d->kind == neomcp::DiagnosticKind::session_renewed) {
                    std::lock_guard lk(o->mu);
                    o->erase_call_http_status_by_code_locked(404);
                } else if (d->kind == neomcp::DiagnosticKind::unknown_id) {
                    std::lock_guard lk(o->mu);
                    const neomcp::UnitId u = d->unit.value_or(neomcp::connection_unit);
                    if (o->allow_unknown_id_diag && !o->abandoned_units.count(u)) {
                        o->record_unknown_id_locked(u);
                    }
                }
            }
        };
        return opts;
    }

    neomcp::Result<std::unique_ptr<neomcp::Transport>> make_observing_transport() {
        if (mode_ == Mode::stdio) {
            neomcp::ChildProcess proc;
            proc.program = stdio_config_.argv.front();
            if (stdio_config_.argv.size() > 1) {
                proc.arguments.assign(stdio_config_.argv.begin() + 1, stdio_config_.argv.end());
            }
            if (!stdio_config_.cwd.empty()) {
                proc.working_directory = stdio_config_.cwd;
            }
            if (stdio_config_.replace_environment) {
                proc.inherited = std::vector<std::string>{};
            } else {
                proc.inherited = collect_parent_env_names();
            }
            proc.environment = stdio_config_.environment;
            proc.stderr_mode = hardened_stdio_ ? neomcp::StderrMode::capture
                                               : neomcp::StderrMode::inherit;
            proc.stderr_tail_bytes = stdio_config_.max_stderr_bytes;
            // Stdio text/damage limits are enforced strictly in ObservingTransport; raise
            // ChildProcess's internal cap only when higher than neomcp defaults.
            proc.max_ignored_stdout_lines = std::max<std::size_t>(
                stdio_config_.max_stdout_text_lines,
                neomcp::ChildProcessDefaults::max_ignored_stdout_lines);
            proc.max_ignored_stdout_bytes = std::max<std::size_t>(
                stdio_config_.max_stdout_text_bytes,
                neomcp::ChildProcessDefaults::max_ignored_stdout_bytes);
            proc.exit_grace = kStdioExitGrace;
            proc.term_grace = kStdioTermGrace;

            neomcp::ChildProcessTransportOptions transport_opts;
            const std::size_t strict_ceiling =
                stdio_config_.max_frame_bytes < std::numeric_limits<std::size_t>::max()
                    ? stdio_config_.max_frame_bytes + 1
                    : stdio_config_.max_frame_bytes;
            transport_opts.max_message_bytes = std::max<std::size_t>(
                strict_ceiling, neomcp::ClientDefaults::max_message_bytes);
            auto raw = neomcp::make_transport(std::move(proc), std::move(transport_opts));
            if (!raw) return std::move(raw).error();
            return std::unique_ptr<neomcp::Transport>(
                std::make_unique<ObservingTransport>(
                    std::move(*raw), obs_, neomcp::ConnectionStreamMode::when_needed));
        }

        neomcp::HttpEndpoint endpoint;
        endpoint.url = server_url_;
        endpoint.allow_blocking_resolver = true;
        endpoint.connection_stream = neomcp::ConnectionStreamMode::always;

        bool has_static_auth = false;
        {
            std::lock_guard lk(obs_->mu);
            has_static_auth = obs_->static_auth.has_value();
        }
        if (has_static_auth || http_config_.header_provider) {
            endpoint.authorizer = std::make_shared<DynamicHeaderAuthorizer>(obs_);
        }

        if (!http_config_.header_provider) {
            for (const auto& [name, value] : http_config_.headers) {
                if (ascii_iequals(name, "Authorization")) continue;
                endpoint.header_fields.push_back(neomcp::HttpHeader{name, value});
            }
        } else {
            HeaderList static_headers = http_config_.headers;
            HeaderProvider provider = http_config_.header_provider;
            std::weak_ptr<ObservationState> weak_obs = obs_;
            endpoint.header_fields_for =
                [static_headers = std::move(static_headers),
                 provider = std::move(provider),
                 weak_obs](neomcp::HttpRequestKind) -> std::vector<neomcp::HttpHeader> {
                auto o = weak_obs.lock();
                if (!o || o->stopped.load()) {
                    throw std::runtime_error("MCP client has been shut down");
                }
                HeaderList dynamic = provider();
                if (o->stopped.load()) {
                    throw std::runtime_error("MCP client has been shut down");
                }

                // Merge static + dynamic (dynamic overrides case-insensitively), splitting Authorization.
                std::vector<std::pair<std::string, std::string>> merged;
                std::optional<std::string> pending_dynamic_auth;
                const auto upsert = [&](const std::string& k, const std::string& v) {
                    if (!is_valid_header_name(k) || !is_valid_header_value(v)) {
                        throw std::invalid_argument("MCP HTTP header contains invalid characters");
                    }
                    if (ascii_iequals(k, "Authorization")) {
                        pending_dynamic_auth = v;
                        return;
                    }
                    for (auto& existing : merged) {
                        if (ascii_iequals(existing.first, k)) {
                            existing.first = k;
                            existing.second = v;
                            return;
                        }
                    }
                    merged.emplace_back(k, v);
                };
                for (const auto& [k, v] : static_headers) upsert(k, v);
                for (const auto& [k, v] : dynamic) upsert(k, v);
                {
                    std::lock_guard lk(o->mu);
                    o->dynamic_auth = std::move(pending_dynamic_auth);
                }

                std::vector<neomcp::HttpHeader> out;
                out.reserve(merged.size());
                for (auto& [k, v] : merged) {
                    out.push_back(neomcp::HttpHeader{std::move(k), std::move(v)});
                }
                return out;
            };
        }

        auto raw = neomcp::make_transport(std::move(endpoint));
        if (!raw) return std::move(raw).error();
        return std::unique_ptr<neomcp::Transport>(
            std::make_unique<ObservingTransport>(
                std::move(*raw), obs_, neomcp::ConnectionStreamMode::always));
    }

    InitializeResult build_initialize_result(const neomcp::ServerDescription& desc) {
        std::optional<neomcp::json> captured;
        {
            std::lock_guard lk(obs_->mu);
            captured = obs_->raw_initialize_result;
        }
        if (captured && captured->is_object()) {
            try {
                return InitializeResult::from_json(to_neograph_json(*captured));
            } catch (const std::exception&) {
            }
        }
        json synth = {
            {"protocolVersion", desc.revision},
            {"capabilities", to_neograph_json(desc.capabilities)},
            {"serverInfo", desc.info_wire.is_null() ? json::object() : to_neograph_json(desc.info_wire)},
        };
        if (desc.instructions) synth["instructions"] = *desc.instructions;
        return InitializeResult::from_json(synth);
    }

    asio::awaitable<void> enforce_hardened_stdio_termination() {
        obs_->stopped.store(true);
        struct ShutdownGuard {
            ProtocolSession* self;
            ~ShutdownGuard() { self->shutdown(); }
        } guard{this};
        co_await asio::this_coro::throw_if_cancelled(false);
        const auto grace = stdio_config_.cancel_grace;
        if (grace.count() > 0) {
            asio::steady_timer timer(co_await asio::this_coro::executor);
            timer.expires_after(grace);
            std::error_code ec;
            co_await timer.async_wait(
                asio::bind_cancellation_slot(
                    asio::cancellation_slot(),
                    asio::redirect_error(asio::use_awaitable, ec)));
        }
    }

    asio::awaitable<json> standard_rpc_call_async(
        const std::string& method,
        const json& params,
        std::chrono::steady_clock::time_point deadline,
        std::shared_ptr<graph::CancelToken> cancel_token) {
        neomcp::json wire_params = params.is_null() ? neomcp::json(nullptr) : to_neomcp_json(params);
        std::uint64_t call_start_seq = obs_->current_seq();

        auto caller_ex = co_await asio::this_coro::executor;
        auto strand_ex = asio::make_strand(caller_ex);
        auto waiter = std::make_shared<ActiveWaiter>();
        const std::uint64_t waiter_id = register_waiter(waiter);

        std::optional<std::stop_callback<std::function<void()>>> cancel_cb;
        if (cancel_token) {
            cancel_cb.emplace(cancel_token->stop_token(), [waiter]() {
                waiter->stop_source.request_stop();
            });
        }

        std::shared_ptr<asio::steady_timer> deadline_timer;
        if (deadline != std::chrono::steady_clock::time_point::max()) {
            deadline_timer = std::make_shared<asio::steady_timer>(strand_ex);
            deadline_timer->expires_at(deadline);
            deadline_timer->async_wait([waiter](const std::error_code& ec) {
                if (!ec) {
                    waiter->deadline_fired.store(true);
                    waiter->stop_source.request_stop();
                }
            });
        }

        auto cleanup = [&]() {
            if (deadline_timer) {
                try {
                    asio::post(strand_ex, [deadline_timer] {
                        try { deadline_timer->cancel(); } catch (...) {}
                    });
                } catch (...) {
                }
                deadline_timer.reset();
            }
            cancel_cb.reset();
            unregister_waiter(waiter_id);
        };
        struct StandardCallGuard {
            std::function<void()> on_exit;
            ~StandardCallGuard() {
                if (on_exit) {
                    try { on_exit(); } catch (...) {}
                }
            }
        } call_guard{cleanup};

        neomcp::Result<neomcp::json> res;
        std::exception_ptr thrown_err;
        bool thrown_cancelled = false;
        for (;;) {
            std::string renew_name = "neograph";
            std::unique_lock lk(mu_);
            if (obs_->stopped.load() || lifecycle_ == Lifecycle::shutdown) {
                lk.unlock();
                cleanup();
                throw_shutdown();
            }
            if (lifecycle_ == Lifecycle::initialized && client_) {
                call_start_seq = obs_->current_seq();
                neomcp::RequestOptions req_opts;
                req_opts.timeout = bounded_timeout(base_request_timeout(), deadline);
                req_opts.stop = waiter->stop_source.get_token();
                auto awaitable = client_->async_request(method, std::move(wire_params), std::move(req_opts));
                lk.unlock();
                try {
                    res = co_await std::move(awaitable);
                } catch (const std::exception&) {
                    if (cancel_token && cancel_token->is_cancelled()) {
                        thrown_cancelled = true;
                    } else {
                        thrown_err = std::current_exception();
                    }
                }
                break;
            }
            renew_name = client_name_;
            lk.unlock();
            co_await initialize_async(renew_name, deadline, cancel_token);
        }

        if (thrown_cancelled || thrown_err) {
            const bool was_stopped = obs_->stopped.load();
            const bool was_deadline = waiter->deadline_fired.load();
            cleanup();
            if (was_stopped) throw_shutdown();
            if (thrown_cancelled) {
                if (mode_ == Mode::stdio && hardened_stdio_) {
                    co_await enforce_hardened_stdio_termination();
                }
                throw MCPTransportError(MCPFailure::cancelled, "MCP RPC cancelled");
            }
            if (was_deadline || deadline <= std::chrono::steady_clock::now()) {
                if (mode_ == Mode::stdio && hardened_stdio_) {
                    co_await enforce_hardened_stdio_termination();
                }
                throw MCPTransportError(MCPFailure::timeout, "MCP RPC timed out");
            }
            if (mode_ == Mode::stdio && hardened_stdio_) shutdown();
            std::rethrow_exception(thrown_err);
        }

        const bool was_deadline = waiter->deadline_fired.load();
        cleanup();

        if (!res) {
            const bool was_stopped = obs_->stopped.load();
            const auto& err = res.error();
            if (was_stopped) throw_shutdown();

            if (cancel_token && cancel_token->is_cancelled()) {
                if (mode_ == Mode::stdio && hardened_stdio_) {
                    co_await enforce_hardened_stdio_termination();
                }
                throw MCPTransportError(MCPFailure::cancelled, "MCP RPC cancelled");
            }
            if (was_deadline ||
                err.kind == neomcp::ClientErrorKind::timed_out ||
                deadline <= std::chrono::steady_clock::now()) {
                if (deadline != std::chrono::steady_clock::time_point::max() &&
                    std::chrono::steady_clock::now() < deadline &&
                    (deadline - std::chrono::steady_clock::now()) <= std::chrono::milliseconds(10)) {
                    asio::steady_timer settle(caller_ex);
                    settle.expires_at(deadline);
                    std::error_code sec;
                    co_await settle.async_wait(asio::redirect_error(asio::use_awaitable, sec));
                }
                if (mode_ == Mode::stdio && hardened_stdio_) {
                    co_await enforce_hardened_stdio_termination();
                }
                throw MCPTransportError(MCPFailure::timeout, "MCP RPC timed out");
            }
            if (err.kind == neomcp::ClientErrorKind::cancelled) {
                if (mode_ == Mode::stdio && hardened_stdio_) {
                    co_await enforce_hardened_stdio_termination();
                }
                throw MCPTransportError(MCPFailure::cancelled, "MCP RPC cancelled");
            }

            // Hardened stdio terminates on transport/protocol failures too.
            if (mode_ == Mode::stdio && hardened_stdio_ &&
                err.kind != neomcp::ClientErrorKind::server_error) {
                shutdown();
            }
            throw_translated_error(err, obs_, false, server_url_, was_stopped, call_start_seq);
        }

        co_return to_neograph_json(*res);
    }

    asio::awaitable<std::shared_ptr<PendingCustomCall>> custom_exchange_on_strand(
        std::string method,
        neomcp::json req_params,
        std::shared_ptr<neomcp::profile::Profile const> gov_profile,
        std::chrono::steady_clock::time_point deadline,
        std::shared_ptr<graph::CancelToken> cancel_token) {
        auto strand_ex = co_await asio::this_coro::executor;
        auto wake_timer = std::make_shared<asio::steady_timer>(strand_ex);
        auto wake_box = std::make_shared<StrandWakeBox>();
        wake_box->ex = strand_ex;
        wake_box->timer = wake_timer;

        auto call = std::make_shared<PendingCustomCall>();
        call->wake_box = wake_box;

        const auto timeout = bounded_timeout(base_request_timeout(), deadline);
        const auto call_deadline =
            deadline == std::chrono::steady_clock::time_point::max()
                ? std::chrono::steady_clock::now() + timeout
                : std::min(deadline, std::chrono::steady_clock::now() + timeout);
        wake_timer->expires_at(call_deadline);

        bool stopped = false;
        bool no_transport = false;
        std::optional<MCPTransportError> early_err;
        {
            std::lock_guard lk(obs_->mu);
            if (obs_->stopped.load()) {
                stopped = true;
            } else if (obs_->is_stdio && obs_->stdio_protocol_error) {
                early_err = MCPTransportError(MCPFailure::protocol, *obs_->stdio_protocol_error);
            } else if (obs_->is_stdio && obs_->stdio_connection_error) {
                early_err = MCPTransportError(MCPFailure::connection, *obs_->stdio_connection_error);
            } else if (obs_->raw_inner == nullptr) {
                no_transport = true;
            } else {
                const std::uint64_t seq = obs_->next_custom_seq++;
                call->unit = obs_->is_stdio ? neomcp::connection_unit : (kCustomUnitBase + seq);
                call->wire_id = std::string(kCustomIdPrefix) + std::to_string(seq);
                if (!obs_->is_stdio) {
                    obs_->custom_by_unit[call->unit] = call;
                }
                obs_->custom_by_id[call->wire_id] = call;
            }
        }
        if (stopped) {
            wake_box->disarm();
            throw_shutdown();
        }
        if (early_err) {
            wake_box->disarm();
            call->completed = true;
            call->transport_error = std::move(*early_err);
            co_return call;
        }
        if (no_transport) {
            wake_box->disarm();
            call->completed = true;
            if (mode_ == Mode::http) {
                call->session_expired = true;
            } else {
                call->transport_error = MCPTransportError(MCPFailure::connection, "MCP transport closed");
            }
            co_return call;
        }

        neomcp::json req_json = neomcp::json::object();
        req_json["jsonrpc"] = "2.0";
        req_json["id"] = call->wire_id;
        req_json["method"] = std::move(method);
        if (!req_params.is_null()) req_json["params"] = std::move(req_params);

        std::vector<neomcp::HttpHeader> headers;
        if (mode_ == Mode::http && gov_profile && gov_profile->streamable_http() &&
            gov_profile->streamable_http()->version_header) {
            headers.push_back(neomcp::HttpHeader{
                gov_profile->streamable_http()->version_header->name,
                gov_profile->revision()});
        }

        auto waiter = std::make_shared<ActiveWaiter>();
        waiter->wake_box = wake_box;
        const std::uint64_t waiter_id = register_waiter(waiter);

        std::optional<std::stop_callback<std::function<void()>>> cancel_cb;
        if (cancel_token) {
            cancel_cb.emplace(cancel_token->stop_token(), [wake_box]() {
                wake_box->wake();
            });
        }

        struct CustomStrandGuard {
            std::shared_ptr<ObservationState> obs;
            std::shared_ptr<PendingCustomCall> call;
            std::shared_ptr<StrandWakeBox> wake_box;
            std::optional<std::stop_callback<std::function<void()>>>& cancel_cb;
            ProtocolSession* session;
            std::uint64_t waiter_id;
            bool returned = false;
            ~CustomStrandGuard() {
                cancel_cb.reset();
                session->unregister_waiter(waiter_id);
                {
                    std::lock_guard lk(obs->mu);
                    if (!returned) {
                        if (!obs->is_stdio) obs->custom_by_unit.erase(call->unit);
                        obs->custom_by_id.erase(call->wire_id);
                    }
                    call->wake_box.reset();
                }
                if (wake_box) wake_box->disarm();
            }
        } custom_guard{obs_, call, wake_box, cancel_cb, this, waiter_id, false};

        neomcp::Outgoing out;
        out.line = neomcp::serialize(req_json);
        out.unit = call->unit;
        out.headers = std::move(headers);
        out.kind = neomcp::OutgoingKind::request;
        out.profile = gov_profile;

        bool posted = false;
        bool post_stopped = false;
        {
            std::lock_guard lk(obs_->mu);
            if (obs_->stopped.load()) {
                post_stopped = true;
            } else if (obs_->is_stdio && obs_->stdio_protocol_error) {
                call->completed = true;
                call->transport_error =
                    MCPTransportError(MCPFailure::protocol, *obs_->stdio_protocol_error);
            } else if (obs_->is_stdio && obs_->stdio_connection_error) {
                call->completed = true;
                call->transport_error =
                    MCPTransportError(MCPFailure::connection, *obs_->stdio_connection_error);
            } else if (obs_->raw_inner != nullptr && obs_->client_executor) {
                asio::post(obs_->client_executor, [obs = obs_, out = std::move(out)]() mutable {
                    neomcp::Transport* target = nullptr;
                    {
                        std::lock_guard lk2(obs->mu);
                        if (!obs->stopped.load()) {
                            target = obs->raw_inner;
                        }
                    }
                    if (target != nullptr) {
                        target->send(std::move(out));
                    }
                });
                posted = true;
            } else {
                call->completed = true;
                call->transport_error.reset();
                if (mode_ == Mode::http) {
                    call->session_expired = true;
                } else {
                    call->transport_error = MCPTransportError(MCPFailure::connection, "MCP transport closed");
                }
            }
        }
        if (post_stopped) {
            throw_shutdown();
        }
        if (!posted) {
            co_return call;
        }

        std::error_code wait_ec;
        while (true) {
            {
                std::lock_guard lk(obs_->mu);
                if (call->completed || obs_->stopped.load() ||
                    (cancel_token && cancel_token->is_cancelled()) ||
                    std::chrono::steady_clock::now() >= call_deadline) {
                    break;
                }
            }
            if ((co_await asio::this_coro::cancellation_state).cancelled() !=
                asio::cancellation_type::none) {
                call->coro_cancelled = true;
                break;
            }
            co_await wake_timer->async_wait(asio::redirect_error(asio::use_awaitable, wait_ec));
        }

        custom_guard.returned = true;
        co_return call;
    }

    asio::awaitable<json> custom_rpc_call_async(
        const std::string& method,
        const json& params,
        std::shared_ptr<neomcp::profile::Profile const> gov_profile,
        std::uint64_t initial_epoch,
        std::chrono::steady_clock::time_point deadline,
        std::shared_ptr<graph::CancelToken> cancel_token) {
        if (!params.is_null() && !params.is_object()) {
            throw MCPTransportError(MCPFailure::protocol, "MCP request params must be an object or null");
        }
        neomcp::json wire_params = params.is_null() ? neomcp::json(nullptr) : to_neomcp_json(params);
        std::uint64_t current_epoch = initial_epoch;

        for (int attempt = 0; attempt < 2; ++attempt) {
            if (obs_->stopped.load()) throw_shutdown();
            if ((cancel_token && cancel_token->is_cancelled()) ||
                deadline <= std::chrono::steady_clock::now()) {
                throw_rpc_bound(deadline, cancel_token, *obs_);
            }

            if (attempt > 0) {
                std::string renew_client_name = "neograph";
                std::unique_ptr<neomcp::Client> old_client;
                std::shared_ptr<std::promise<void>> close_promise;
                bool already_renewed = false;
                bool on_client_thread = false;
                asio::any_io_executor client_ex;
                {
                    std::lock_guard lk(obs_->mu);
                    if (obs_->client_thread_id && *obs_->client_thread_id == std::this_thread::get_id()) {
                        on_client_thread = true;
                    }
                    client_ex = obs_->client_executor;
                }
                {
                    std::lock_guard lk(mu_);
                    renew_client_name = client_name_;
                    if (obs_->stopped.load() || lifecycle_ == Lifecycle::shutdown) {
                        throw_shutdown();
                    }
                    if (lifecycle_ == Lifecycle::initialized && client_) {
                        if (session_epoch_ != current_epoch) {
                            already_renewed = true;
                            gov_profile = governing_profile_;
                            current_epoch = session_epoch_;
                        } else {
                            lifecycle_ = Lifecycle::renewing;
                            old_client = std::move(client_);
                            governing_profile_.reset();
                            try {
                                close_promise = std::make_shared<std::promise<void>>();
                                shutdown_future_ = close_promise->get_future().share();
                            } catch (...) {
                            }
                        }
                    }
                }
                if (!already_renewed) {
                    struct RenewGuard {
                        ProtocolSession* self;
                        bool active = false;
                        ~RenewGuard() {
                            if (!active) return;
                            std::lock_guard lk(self->mu_);
                            if (self->lifecycle_ == Lifecycle::renewing) {
                                self->lifecycle_ = self->obs_->stopped.load()
                                    ? Lifecycle::shutdown
                                    : Lifecycle::created;
                            }
                        }
                    } renew_guard{this, old_client != nullptr};

                    if (old_client) {
                        finish_closing_client(
                            std::move(old_client), std::move(close_promise), on_client_thread, client_ex);
                        {
                            std::lock_guard lk(mu_);
                            if (lifecycle_ == Lifecycle::renewing) {
                                lifecycle_ = obs_->stopped.load()
                                    ? Lifecycle::shutdown
                                    : Lifecycle::created;
                            }
                            renew_guard.active = false;
                        }
                    }
                    for (;;) {
                        co_await initialize_async(renew_client_name, deadline, cancel_token);
                        std::lock_guard lk(mu_);
                        if (obs_->stopped.load() || lifecycle_ == Lifecycle::shutdown) {
                            throw_shutdown();
                        }
                        if (lifecycle_ == Lifecycle::initialized && client_) {
                            gov_profile = governing_profile_;
                            current_epoch = session_epoch_;
                            break;
                        }
                    }
                }
            }

            auto caller_ex = co_await asio::this_coro::executor;
            auto strand_ex = asio::make_strand(caller_ex);
            auto call = co_await asio::co_spawn(
                strand_ex,
                custom_exchange_on_strand(method, wire_params, gov_profile, deadline, cancel_token),
                asio::use_awaitable);

            bool completed = false;
            bool succeeded = false;
            bool session_expired = false;
            neomcp::json result;
            std::optional<ObservedRpcError> rpc_error;
            std::optional<MCPTransportError> transport_error;
            {
                std::lock_guard lk(obs_->mu);
                if (!obs_->is_stdio) obs_->custom_by_unit.erase(call->unit);
                obs_->custom_by_id.erase(call->wire_id);
                completed = call->completed;
                succeeded = call->succeeded;
                session_expired = call->session_expired;
                result = std::move(call->result);
                rpc_error = std::move(call->rpc_error);
                transport_error = std::move(call->transport_error);
            }

            if (obs_->stopped.load()) throw_shutdown();

            if (!completed) {
                const bool is_cancelled =
                    call->coro_cancelled || (cancel_token && cancel_token->is_cancelled());
                const std::string reason =
                    is_cancelled ? "cancelled by the caller" : "request timed out";

                // Send notifications/cancelled & close HTTP exchange while obs->mu keeps Runtime alive.
                neomcp::json notif = neomcp::json::object();
                notif["jsonrpc"] = "2.0";
                notif["method"] = "notifications/cancelled";
                notif["params"] = {{"requestId", call->wire_id}, {"reason", reason}};
                neomcp::Outgoing cancel_out;
                cancel_out.line = neomcp::serialize(notif);
                cancel_out.kind = neomcp::OutgoingKind::notification;
                cancel_out.profile = gov_profile;
                const bool allow_while_stopping = (mode_ == Mode::stdio && hardened_stdio_);
                {
                    std::lock_guard lk(obs_->mu);
                    if (obs_->raw_inner != nullptr && obs_->client_executor &&
                        (allow_while_stopping || !obs_->stopped.load())) {
                        cancel_out.unit = (mode_ == Mode::http)
                            ? (kCustomUnitBase + obs_->next_custom_seq++)
                            : neomcp::connection_unit;
                        try {
                            asio::post(obs_->client_executor, [obs = obs_, mode = mode_, unit = call->unit,
                                                               allow_while_stopping,
                                                               cancel_out = std::move(cancel_out)]() mutable {
                                neomcp::Transport* target = nullptr;
                                {
                                    std::lock_guard lk2(obs->mu);
                                    if (allow_while_stopping || !obs->stopped.load()) {
                                        target = obs->raw_inner;
                                    }
                                }
                                if (target != nullptr) {
                                    target->send(std::move(cancel_out));
                                    if (mode == Mode::http) {
                                        neomcp::Transport* end_target = nullptr;
                                        {
                                            std::lock_guard lk2(obs->mu);
                                            if (!obs->stopped.load()) {
                                                end_target = obs->raw_inner;
                                            }
                                        }
                                        if (end_target != nullptr) {
                                            neomcp::Outgoing end_out;
                                            end_out.unit = unit;
                                            end_out.kind = neomcp::OutgoingKind::end_unit;
                                            end_target->send(std::move(end_out));
                                        }
                                    }
                                }
                            });
                        } catch (...) {
                        }
                    }
                }

                if (mode_ == Mode::stdio && hardened_stdio_) {
                    co_await enforce_hardened_stdio_termination();
                }
                if (is_cancelled) {
                    throw MCPTransportError(MCPFailure::cancelled, "MCP RPC cancelled");
                }
                throw MCPTransportError(MCPFailure::timeout, "MCP RPC timed out");
            }

            if (session_expired && mode_ == Mode::http && attempt == 0) {
                continue;
            }
            if (session_expired) {
                throw MCPTransportError(MCPFailure::http_status, "MCP HTTP 404: session expired", 404);
            }
            if (rpc_error) {
                json err_data = to_neograph_json(rpc_error->raw_data);
                throw MCPError(rpc_error->code,
                               "MCP JSON-RPC error: " + rpc_error->message,
                               std::move(err_data),
                               rpc_error->status);
            }
            if (transport_error) {
                if (mode_ == Mode::stdio && hardened_stdio_) {
                    shutdown();
                }
                throw *transport_error;
            }
            if (succeeded) {
                co_return to_neograph_json(result);
            }
        }
        throw_shutdown();
    }

    Mode mode_;
    bool hardened_stdio_ = false;
    std::string server_url_;
    MCPClientConfig http_config_;
    StdioClientConfig stdio_config_;

    std::shared_ptr<ObservationState> obs_;

    mutable std::mutex mu_;
    std::shared_future<void> shutdown_future_;
    Lifecycle lifecycle_ = Lifecycle::created;
    std::uint64_t session_epoch_ = 0;
    std::string client_name_ = "neograph";
    std::unique_ptr<neomcp::Client> client_;
    neomcp::profile::ProfilePtr governing_profile_;
    InitializeResult initialize_result_;
    std::unordered_map<std::string, json> output_schemas_;
};

}  // namespace detail

// ===========================================================================
// Shared helper — shape an MCP tools/call result into a string for the LLM.
// ===========================================================================
namespace {
// An MCPError of a request the server refused before running anything: still
// an MCPError, so callers keep its code and data, and for the tool failure
// contract a known outcome (reference, "Tool failure contract"). The JSON-RPC
// errors that refuse a request are parse error, invalid request, method not
// found and invalid params; the others (-32603 internal error, the
// server-defined range) can come after the tool started.
class MCPRequestRefused final : public MCPError, public ToolRequestRefusal {
public:
    explicit MCPRequestRefused(const MCPError& error) : MCPError(error) {}
    bool retryable() const noexcept override { return false; }
};

bool request_refused_before_running(int code) {
    return code == -32700 || code == -32600 || code == -32601 || code == -32602;
}

// Whether an isError result carries the marker that says the server refused the
// request (NeoGraph's MCPServer marks arguments that fail the input schema),
// and the marker's retryable flag.
struct RefusalMarker {
    bool found     = false;
    bool retryable = false;
};

RefusalMarker refusal_marker(const CallToolResult& result) {
    if (!result.meta.is_object() || !result.meta.contains("io.neograph/failure")) return {};
    const json marker = result.meta["io.neograph/failure"];
    if (!marker.is_object() || !marker.contains("code")) return {};
    const json code = marker["code"];
    if (!code.is_string() || code.get<std::string>() != "NG.InvalidRequest") return {};
    bool retryable = false;
    if (marker.contains("retryable")) {
        const json flag = marker["retryable"];
        retryable       = flag.is_boolean() && flag.get<bool>();
    }
    return {true, retryable};
}

std::string format_tool_result(const CallToolResult& result) {
    if (result.content.is_array()) {
        std::string output;
        for (const auto& item : result.content) {
            if (item.value("type", "") == "text") {
                if (!output.empty()) output += "\n";
                output += item.value("text", "");
            }
        }
        if (!output.empty()) return output;
    }
    if (!result.structured_content.is_null()) {
        return result.structured_content.dump();
    }
    if (!result.content.empty()) return result.content.dump();
    return result.raw.dump();
}

ToolDefinition legacy_definition(const std::string& name,
                                 const std::string& description,
                                 const json& input_schema) {
    ToolDefinition definition;
    definition.name = name;
    definition.description = description;
    definition.input_schema = input_schema;
    definition.raw = {
        {"name", name},
        {"description", description},
        {"inputSchema", input_schema},
    };
    return definition;
}

StdioClientConfig legacy_stdio_config(std::vector<std::string> argv) {
    StdioClientConfig config;
    config.argv = std::move(argv);
    config.replace_environment = false;
    // Legacy argv constructor never fails permanently after timeout/cancellation,
    // and keeps unbounded-style generous stdio text allowance matching defaults.
    return config;
}
}  // namespace

// ===========================================================================
// MCPTool
// ===========================================================================

MCPTool::MCPTool(const std::string& server_url,
                 const std::string& name,
                 const std::string& description,
                 const json& input_schema)
  : server_url_(server_url)
  , definition_(legacy_definition(name, description, input_schema))
{
}

MCPTool::MCPTool(std::shared_ptr<detail::ProtocolSession> session,
                 ToolDefinition definition)
  : session_(std::move(session))
  , definition_(std::move(definition))
{
}

std::shared_ptr<detail::ProtocolSession> MCPTool::protocol_session() {
    static std::mutex lazy_session;
    std::lock_guard lock(lazy_session);
    if (!session_) {
        validate_http_config(server_url_, MCPClientConfig{});
        session_ = std::make_shared<detail::ProtocolSession>(server_url_, MCPClientConfig{});
    }
    return session_;
}

ChatTool MCPTool::get_definition() const {
    return { definition_.name, definition_.description,
             definition_.input_schema };
}

CallToolResult MCPTool::execute_result(const json& arguments) {
    return async::run_sync(execute_result_async(arguments));
}

asio::awaitable<CallToolResult>
MCPTool::execute_result_async(const json& arguments) {
    co_return co_await execute_result_async(arguments, ToolExecutionContext{});
}

asio::awaitable<CallToolResult>
MCPTool::execute_result_async(const json& arguments, ToolExecutionContext context) {
    const auto deadline = context.deadline.value_or(std::chrono::steady_clock::time_point::max());
    std::exception_ptr bounded;
    try {
        auto session = protocol_session();
        auto result = co_await session->call_tool_result_async(
            definition_.name, arguments, deadline, context.cancel_token);
        co_return result;
    } catch (const MCPTransportError& error) {
        if (error.failure() != MCPFailure::cancelled && error.failure() != MCPFailure::timeout)
            throw;
        bounded = std::current_exception();
    } catch (const MCPError& error) {
        if (error.code() != -32010 && error.code() != -32011) throw;
        constexpr std::string_view prefix = "MCP JSON-RPC error: ";
        std::string_view message = error.what();
        if (message.substr(0, prefix.size()) == prefix) message.remove_prefix(prefix.size());
        throw graph::RemoteControlFailure(error.code() == -32010 ? "NG.HookBlocked"
                                                                 : "NG.Interrupted",
                                          std::string(message));
    }
    try {
        std::rethrow_exception(bounded);
    } catch (const MCPTransportError& error) {
        if (error.failure() == MCPFailure::cancelled) throw graph::CancelledException(error.what());
        throw asio::system_error(asio::error::timed_out, error.what());
    }
}

asio::awaitable<std::string> MCPTool::execute_async(const json& arguments) {
    co_return co_await execute_async(arguments, ToolExecutionContext{});
}

asio::awaitable<std::string> MCPTool::execute_async(const json& arguments,
                                                    ToolExecutionContext context) {
    CallToolResult result;
    try {
        result = co_await execute_result_async(arguments, std::move(context));
    } catch (const MCPError& error) {
        if (!request_refused_before_running(error.code())) throw;
        throw MCPRequestRefused(error);
    }
    std::string text = format_tool_result(result);
    if (result.is_error) {
        auto message = "MCP tool execution error: " + text;
        if (const auto marker = refusal_marker(result); marker.found)
            throw ToolRequestRejected(message, marker.retryable);
        throw std::runtime_error(std::move(message));
    }
    co_return text;
}

// ===========================================================================
// MCPClient
// ===========================================================================

MCPClient::MCPClient(const std::string& server_url)
  : MCPClient(server_url, MCPClientConfig{}) {}

MCPClient::MCPClient(const std::string& server_url, MCPClientConfig config) {
    validate_http_config(server_url, config);
    session_ = std::make_shared<detail::ProtocolSession>(server_url, std::move(config));
}

MCPClient::MCPClient(std::vector<std::string> argv) {
    auto config = legacy_stdio_config(std::move(argv));
    validate_stdio_config(config);
    session_ = std::make_shared<detail::ProtocolSession>(std::move(config), false);
}

MCPClient::MCPClient(StdioClientConfig config) {
    validate_stdio_config(config);
    session_ = std::make_shared<detail::ProtocolSession>(std::move(config), true);
}

void MCPClient::shutdown() noexcept { session_->shutdown(); }

asio::awaitable<json> MCPClient::rpc_call_async(
    const std::string& method,
    const json& params,
    std::chrono::steady_clock::time_point deadline,
    std::shared_ptr<graph::CancelToken> cancel_token) {
    auto session = session_;
    co_return co_await session->rpc_call_async(
        method, params, deadline, std::move(cancel_token));
}

bool MCPClient::initialize(const std::string& client_name) {
    return session_->initialize(client_name);
}

asio::awaitable<bool> MCPClient::initialize_async(const std::string& client_name) {
    auto session = session_;
    co_return co_await session->initialize_async(client_name);
}

bool MCPClient::initialize(const std::string& client_name,
                           std::chrono::steady_clock::time_point deadline,
                           std::shared_ptr<graph::CancelToken> cancel_token) {
    return session_->initialize(client_name, deadline, std::move(cancel_token));
}

asio::awaitable<bool> MCPClient::initialize_async(
    const std::string& client_name,
    std::chrono::steady_clock::time_point deadline,
    std::shared_ptr<graph::CancelToken> cancel_token) {
    auto session = session_;
    co_return co_await session->initialize_async(client_name, deadline, std::move(cancel_token));
}

void MCPClient::set_tool_list_changed_handler(std::function<void()> handler) {
    session_->set_tool_list_changed_handler(std::move(handler));
}

bool MCPClient::is_initialized() const noexcept {
    return session_->is_initialized();
}

InitializeResult MCPClient::get_initialize_result() const {
    return session_->get_initialize_result();
}

std::vector<std::unique_ptr<Tool>> MCPClient::get_tools() {
    auto definitions = session_->get_tool_definitions();
    std::vector<std::unique_ptr<Tool>> tools;
    tools.reserve(definitions.size());
    for (auto& definition : definitions) {
        tools.push_back(std::unique_ptr<Tool>(
            new MCPTool(session_, std::move(definition))));
    }
    return tools;
}

ListToolsPage MCPClient::list_tools(const std::optional<std::string>& cursor) {
    return session_->list_tools(cursor);
}

asio::awaitable<ListToolsPage> MCPClient::list_tools_async(
    const std::optional<std::string>& cursor) {
    auto session = session_;
    co_return co_await session->list_tools_async(cursor);
}

std::vector<ToolDefinition> MCPClient::get_tool_definitions() {
    return session_->get_tool_definitions();
}

json MCPClient::call_tool(const std::string& name, const json& arguments) {
    return session_->call_tool(name, arguments);
}

CallToolResult MCPClient::call_tool_result(const std::string& name, const json& arguments) {
    return session_->call_tool_result(name, arguments);
}

asio::awaitable<json> MCPClient::call_tool_async(const std::string& name, const json& arguments) {
    auto session = session_;
    co_return co_await session->call_tool_async(name, arguments);
}

asio::awaitable<CallToolResult> MCPClient::call_tool_result_async(
    const std::string& name, const json& arguments) {
    auto session = session_;
    co_return co_await session->call_tool_result_async(name, arguments);
}

asio::awaitable<CallToolResult> MCPClient::call_tool_result_async(
    const std::string& name,
    const json& arguments,
    std::chrono::steady_clock::time_point deadline,
    std::shared_ptr<graph::CancelToken> cancel_token) {
    auto session = session_;
    co_return co_await session->call_tool_result_async(
        name, arguments, deadline, std::move(cancel_token));
}

}  // namespace neograph::mcp
