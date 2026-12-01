#include <neograph/mcp/json_schema.h>
#include <neograph/mcp/server.h>
#include <neograph/graph/types.h>
#include <neograph/hook_outbox.h>

#include "server_stdio_internal.h"
#include "../core/tool_failure.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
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
    result.content = json::array({{{"type", "text"}, {"text", std::move(message)}}});
    result.is_error = true;
    return result;
}

// JSON-RPC error codes of the run control signals (reference, "Protocol
// failure mapping"). They never become a tool result a model could read.
constexpr int         kServerError          = -32000;
constexpr int         kInvalidRequest       = -32600;
constexpr int         kInternalError        = -32603;
constexpr int         kParseError           = -32700;
constexpr int         kHookBlocked          = -32010;
constexpr int         kInterrupted          = -32011;
constexpr std::size_t kStdioReadBufferBytes = 64 * 1024;

thread_local const void* g_active_worker_impl = nullptr;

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

// The response to a tools/call whose handler failed. Run control signals are
// JSON-RPC errors with distinct codes; every other failure is a tool result
// with isError and its stable code in `_meta["io.neograph/failure"]`. Only the
// public message crosses the wire, never what(): exception text can carry
// paths, payloads or secrets.
json failure_response(const std::exception_ptr& error, const graph::CancelToken& cancel,
                      bool stopping, const json& id) {
    auto verdict = graph::classify_failure(error, &cancel);
    if (stopping && cancel.is_cancelled())
        return rpc_error(kServerError, "MCP server is stopping", id, {{"code", "NG.Cancelled"}});
    const auto message = ::neograph::detail::public_failure_message(verdict);
    switch (verdict.failure_class) {
    case graph::NodeFailureClass::Cancelled:
        // The handler's own work was cancelled: a server-side condition.
        return rpc_error(kInternalError, message, id, {{"code", verdict.code}});
    case graph::NodeFailureClass::HookBlocked: {
        json data{{"code", verdict.code}};
        try {
            if (verdict.signal) std::rethrow_exception(verdict.signal);
        } catch (const HookBoundaryBlocked& blocked) {
            data["invocation_id"] = blocked.invocation_id();
            data["state"] = std::string(to_string(blocked.state()));
        } catch (...) {
        }
        return rpc_error(kHookBlocked, message, id, std::move(data));
    }
    case graph::NodeFailureClass::Interrupted: {
        json data{{"code", verdict.code}};
        try {
            if (verdict.signal) std::rethrow_exception(verdict.signal);
        } catch (const graph::NodeInterrupt& interrupt) {
            // What the interrupt's author meant a human to read.
            data["reason"] = interrupt.reason();
            data["value"] = interrupt.value();
        } catch (...) {
        }
        return rpc_error(kInterrupted, message, id, std::move(data));
    }
    default: {
        auto result = tool_error(message);
        result.meta = json{{"io.neograph/failure",
                            {{"code", verdict.code},
                             {"retryable", verdict.retryable},
                             {"retryable_by_class", verdict.retryable_by_class}}}};
        return rpc_result(result.to_json(), id);
    }
    }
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

// A client that negotiated an older revision gets the fields that revision
// defines (D2): 2025-06-18 has no Tool.icons or Tool.execution; 2025-03-26 also
// no Tool.title, Tool.outputSchema, Tool._meta, CallToolResult.structuredContent
// or resource_link content; 2024-11-05 also no Tool.annotations or audio
// content. Other members a revision lacks are allowed by its schema and kept.
bool before_2025_06_18(const std::string& version) {
    return version == "2025-03-26" || version == "2024-11-05";
}

json shaped_tool(const json& tool, const std::string& version) {
    if (version.empty() || version == MCP_PROTOCOL_VERSION) return tool;
    if (version == "2025-06-18") return without(tool, {"icons", "execution"});
    if (version == "2025-03-26")
        return without(tool, {"icons", "execution", "title", "outputSchema", "_meta"});
    return without(tool, {"icons", "execution", "title", "outputSchema", "_meta", "annotations"});
}

// Whether @p version defines content blocks of @p type.
bool has_content_type(const std::string& version, const std::string& type) {
    if (type == "resource_link") return !before_2025_06_18(version);
    if (type == "audio") return version != "2024-11-05";
    return true;
}

json shaped_call_result(const json& result, const std::string& version) {
    if (!before_2025_06_18(version) || !result.is_object()) return result;
    json shaped = result;
    // A content block whose type the revision lacks would fail its schema: it
    // is sent as a text block holding its JSON, so nothing is lost.
    if (result.contains("content") && result["content"].is_array()) {
        json content = json::array();
        const json blocks = result["content"];
        for (std::size_t i = 0; i < blocks.size(); ++i) {
            json block = blocks[i];
            if (block.is_object() && !has_content_type(version, block.value("type", "")))
                block = json{{"type", "text"}, {"text", block.dump()}};
            content.push_back(std::move(block));
        }
        shaped["content"] = std::move(content);
    }
    if (!result.contains("structuredContent")) return shaped;
    shaped = without(shaped, {"structuredContent"});
    // Keep the data: a result without a text block carries it as text, as
    // MCP asks of structured results for clients that cannot read them.
    json content = shaped.contains("content") && shaped["content"].is_array() ? shaped["content"]
                                                                               : json::array();
    bool has_text = false;
    for (std::size_t i = 0; i < content.size() && !has_text; ++i)
        has_text = content[i].is_object() && content[i].value("type", "") == "text";
    if (!has_text) {
        content.push_back({{"type", "text"}, {"text", result["structuredContent"].dump()}});
        shaped["content"] = std::move(content);
    }
    return shaped;
}

bool valid_request_id(const json& id) {
    return id.is_string() || id.is_number_integer() || id.is_number_unsigned();
}

// The id of an envelope that is otherwise invalid, when it is a valid id.
json readable_id(const json& envelope) {
    if (envelope.is_object() && envelope.contains("id") && valid_request_id(envelope["id"]))
        return envelope["id"];
    return nullptr;
}

std::string request_key(const json& id) {
    if (id.is_string()) return "s:" + id.get<std::string>();
    return "n:" + id.dump();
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

// Every listed tool must survive the official clients' result schemas: one
// tool with `inputSchema: {}` made pydantic and zod reject the whole
// tools/list (MCP-S-01). An empty object, the old ToolDefinition default, is
// read as {"type": "object"}; any other schema must say "type": "object"
// itself, and so must an outputSchema.
ToolDefinition validated_definition(ToolDefinition definition) {
    if (!valid_tool_name(definition.name)) {
        throw std::invalid_argument(
            "MCP tool name must be 1 to 128 characters of A-Z, a-z, 0-9, '_', '-' and '.': " +
            json(definition.name).dump());
    }
    if (definition.input_schema.is_object() && definition.input_schema.empty())
        definition.input_schema = json{{"type", "object"}};
    ToolDefinition::from_json(definition.to_json());
    require_object_schema(definition.input_schema, "inputSchema");
    validate_json_schema(definition.input_schema, "inputSchema");
    if (!definition.output_schema.is_null()) {
        require_object_schema(definition.output_schema, "outputSchema");
        validate_json_schema(definition.output_schema, "outputSchema");
    }
    return definition;
}

} // namespace

struct MCPServer::Impl {
    struct RegisteredTool {
        ToolDefinition definition;
        ToolHandler handler;
        RawToolHandler raw_handler;
    };

    /// Where a deferred outcome goes: a response, or nullopt for none.
    using Deliver = std::function<void(std::optional<json>)>;

    struct CallTask {
        json id;
        std::string key;
        json arguments;
        json                                meta;
        RegisteredTool tool;
        std::shared_ptr<graph::CancelToken> cancel;
        /// Set by notifications/cancelled before the token is cancelled.
        std::atomic<bool> client_cancelled{false};
        Deliver deliver;
    };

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
        std::mutex mu;
        json responses = json::array();
        std::size_t outstanding = 1;
        Deliver deliver;

        /// Adds one message's outcome; true for the last one.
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

    explicit Impl(MCPServerConfig value) : config(std::move(value)) {}

    MCPServerConfig config;
    mutable std::mutex version_mu;
    std::string negotiated_version;
    std::atomic<bool> initialize_seen{false};
    std::atomic<bool> operational{false};
    std::atomic<bool> running{false};
    std::atomic<bool> stopping{false};

    std::mutex tools_mu;
    std::map<std::string, RegisteredTool> tools;
    std::map<std::string, MethodHandler>  methods;
    json                                  extensions        = json::object();
    json                                  client_extensions = json::object();

    /// Where asynchronous outcomes go: a response, or the id of a call that
    /// ends without one. Replaced together, read without a lock.
    struct Sinks {
        ResponseSink   response;
        NoResponseSink no_response;
    };
    std::shared_ptr<const Sinks> sinks;

    std::mutex calls_mu;
    std::condition_variable calls_cv;
    std::deque<std::shared_ptr<CallTask>> queue;
    std::unordered_map<std::string, std::shared_ptr<CallTask>> active;
    std::vector<std::thread> workers;

#ifndef _WIN32
    std::mutex run_wake_mu;
    int        stop_wake_fd = -1;
#endif
    std::mutex              stop_mu;
    std::condition_variable stop_cv;
    bool                    stop_in_progress = false;
    bool                    stop_done        = false;
    std::thread::id         stop_owner{};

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

    // A call the client cancelled: MCP asks the receiver of
    // notifications/cancelled not to respond, and the official clients
    // report a response to an id they gave up as an error. No transport
    // answers it; one that holds the request open is told it ended.
    void end_without_response(const json& id) noexcept {
        try {
            auto current = std::atomic_load_explicit(&sinks, std::memory_order_acquire);
            if (current && current->no_response) current->no_response(id);
        } catch (...) {
        }
    }

    static void deliver(CallTask& task, std::optional<json> outcome) noexcept {
        try {
            if (task.deliver) task.deliver(std::move(outcome));
        } catch (...) {
            // A transport failure cannot safely be reported through itself.
        }
    }

    /// The Deliver of the one-argument handle_message: a response goes to the
    /// response sink, a call that ends without one to the no-response sink.
    Deliver to_sinks(const json& message) {
        const json id = message.is_object() && message.contains("id") ? message["id"] : json();
        return [this, id](std::optional<json> outcome) {
            if (outcome) emit(*outcome);
            else if (!id.is_null()) end_without_response(id);
        };
    }

    // MCP 2025-03-26 (basic, "Batching") makes receiving JSON-RPC batches a
    // MUST, and 2025-06-18 removed them. 2024-11-05 defined none; its peers
    // are answered as 2025-03-26 ones. Before initialize no revision is
    // negotiated, and initialize itself is never part of a batch.
    static bool has_batches(const std::string& version) {
        return version == "2025-03-26" || version == "2024-11-05";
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
        auto batch = std::make_shared<Batch>();
        batch->deliver = std::move(deliver);
        bool any_deferred = false;
        for (std::size_t i = 0; i < message.size(); ++i) {
            const json element = message[i];
            {
                std::lock_guard lk(batch->mu);
                ++batch->outstanding;
            }
            Outcome outcome;
            if (element.is_array()) {
                outcome.response = rpc_error(-32600, "a JSON-RPC batch cannot hold a batch", nullptr);
            } else {
                outcome = process_single(element, [batch](std::optional<json> response) {
                    if (batch->add(std::move(response))) batch->deliver(batch->answer());
                });
            }
            if (outcome.deferred) any_deferred = true;
            else batch->add(std::move(outcome.response));
        }
        // Every message was given to the server. A batch without a deferred
        // call is answered now. One with a tool call is always answered
        // through deliver, by whichever finishes last (this thread too, when
        // the calls were quick), so the way it is answered never depends on
        // timing.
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
            // The server currently sends no requests, so inbound responses
            // have no waiter. Valid response envelopes are ignored rather than
            // answered.
            if (envelope.contains("id") &&
                (envelope.contains("result") || envelope.contains("error"))) {
                return {};
            }
            return {false, rpc_error(-32600, "JSON-RPC request is missing method",
                                     readable_id(envelope))};
        }
        if (!envelope["method"].is_string()) {
            return {false, rpc_error(-32600, "JSON-RPC method must be a string",
                                     readable_id(envelope))};
        }

        const bool notification = !envelope.contains("id");
        json id = notification ? json(nullptr) : envelope["id"];
        if (!notification && !valid_request_id(id)) {
            return {false, rpc_error(-32600, "JSON-RPC id must be a string or integer", nullptr)};
        }
        const auto method = envelope["method"].get<std::string>();
        const json params = envelope.value("params", json(nullptr));

        if (notification) {
            if (method == "notifications/initialized") {
                if (initialize_seen.load(std::memory_order_acquire)) {
                    operational.store(true, std::memory_order_release);
                }
            } else if (method == "notifications/cancelled") {
                handle_cancel(params);
            }
            return {};
        }

        if (method == "ping") return {false, rpc_result(json::object(), id)};
        if (method == "initialize") return {false, handle_initialize(params, id)};
        if (!operational.load(std::memory_order_acquire)) {
            return {false, rpc_error(-32002, "MCP server is not initialized", id)};
        }
        if (method == "tools/list") return {false, handle_tools_list(params, id)};
        if (method == "tools/call") {
            auto response = handle_tools_call(params, id, std::move(deliver));
            return {response.is_null(), std::move(response)};
        }
        MCPServer::MethodHandler extension_handler;
        {
            std::lock_guard lk(tools_mu);
            auto            it = methods.find(method);
            if (it != methods.end()) extension_handler = it->second;
        }
        if (extension_handler) {
            try {
                json context = {{"extensions", client_extensions}};
                return {false, rpc_result(extension_handler(params, context), id)};
            } catch (const std::invalid_argument& error) {
                return {false, rpc_error(-32602, error.what(), id)};
            } catch (...) {
                // Exception text never crosses the wire (MCP-S-20).
                return {false, rpc_error(-32603, "Internal error", id)};
            }
        }
        return {false, rpc_error(-32601, "Method not found: " + method, id)};
    }

    void start_workers() {
        workers.reserve(config.max_concurrent_calls);
        try {
            for (std::size_t i = 0; i < config.max_concurrent_calls; ++i) {
                workers.emplace_back([this] { worker_loop(); });
            }
        } catch (...) {
            stopping.store(true, std::memory_order_release);
            calls_cv.notify_all();
            for (auto& worker : workers) {
                if (worker.joinable()) worker.join();
            }
            workers.clear();
            throw;
        }
    }

    void worker_loop() {
        struct WorkerThreadScope {
            const void* previous;
            explicit WorkerThreadScope(const void* self) noexcept : previous(g_active_worker_impl) {
                g_active_worker_impl = self;
            }
            ~WorkerThreadScope() { g_active_worker_impl = previous; }
        } worker_scope{this};

        while (true) {
            std::shared_ptr<CallTask> task;
            {
                std::unique_lock lk(calls_mu);
                calls_cv.wait(lk, [this] {
                    return stopping.load(std::memory_order_acquire) || !queue.empty();
                });
                if (queue.empty()) return;
                task = std::move(queue.front());
                queue.pop_front();
            }

            json result_json;
            std::exception_ptr failure;
            try {
                task->cancel->throw_if_cancelled("before tool execution");
                if (task->tool.raw_handler) {
                    result_json = task->tool.raw_handler(task->arguments, task->cancel, task->meta);
                    if (!result_json.is_object()) {
                        throw std::invalid_argument("raw MCP tool handler must return an object");
                    }
                } else {
                    auto result = task->tool.handler(task->arguments, task->cancel);
                    result      = CallToolResult::from_json(result.to_json());
                    if (!result.is_error && !task->tool.definition.output_schema.is_null()) {
                        // A result that breaks the tool's own outputSchema is
                        // a tool error the client may read: the validator's
                        // diagnostic names the schema path, not handler text.
                        std::string problem;
                        if (result.structured_content.is_null()) {
                            problem = "tool advertised outputSchema but returned no "
                                      "structuredContent";
                        } else {
                            try {
                                validate_json_value(result.structured_content,
                                                    task->tool.definition.output_schema,
                                                    "MCP tool structuredContent", "$");
                            } catch (const std::invalid_argument& error) {
                                problem = error.what();
                            }
                        }
                        if (!problem.empty()) {
                            result = tool_error("Tool result does not match its outputSchema: " +
                                                problem);
                            result.meta = json{{"io.neograph/failure",
                                                {{"code", "NG.LogicError"},
                                                 {"retryable", false},
                                                 {"retryable_by_class", false}}}};
                        }
                    }
                    result_json = result.to_json();
                }
                task->cancel->throw_if_cancelled("after tool execution");
            } catch (...) {
                failure = std::current_exception();
            }

            {
                std::lock_guard lk(calls_mu);
                active.erase(task->key);
            }
            if (failure && task->client_cancelled.load(std::memory_order_acquire)) {
                deliver(*task, std::nullopt);
                continue;
            }
            deliver(*task,
                    failure ? failure_response(failure, *task->cancel,
                                               stopping.load(std::memory_order_acquire), task->id)
                            : rpc_result(shaped_call_result(result_json, protocol_version()),
                                         task->id));
        }
    }

    json handle_initialize(const json& params, const json& id) {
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

        // D2: answer the revision the client asks for when this server
        // supports it, and the newest one otherwise (MCP lifecycle, "Version
        // Negotiation").
        const auto requested = params["protocolVersion"].get<std::string>();
        const std::string version =
            is_supported_protocol_version(requested) ? requested : MCP_PROTOCOL_VERSION;
        {
            std::lock_guard lk(version_mu);
            negotiated_version = version;
        }
        json result = {
            {"protocolVersion", version},
            {"capabilities", {{"tools", {{"listChanged", false}}}}},
            {"serverInfo", config.server_info},
        };
        const auto client_capabilities = params.value("capabilities", json::object());
        client_extensions              = client_capabilities.value("extensions", json::object());
        if (!extensions.empty()) {
            result["capabilities"]["extensions"] = extensions;
        }
        if (!config.instructions.empty()) {
            result["instructions"] = config.instructions;
        }
        return rpc_result(std::move(result), id);
    }

    json handle_tools_list(const json& params, const json& id) {
        if (!params.is_null() && !params.is_object()) {
            return rpc_error(-32602, "tools/list params must be an object", id);
        }
        if (params.is_object() && params.contains("cursor")) {
            return rpc_error(-32602, "tools/list cursor is invalid: this catalogue is unpaged", id);
        }

        const auto version = protocol_version();
        json listed = json::array();
        {
            std::lock_guard lk(tools_mu);
            for (const auto& [name, tool] : tools) {
                (void)name;
                listed.push_back(shaped_tool(tool.definition.to_json(), version));
            }
        }
        return rpc_result({{"tools", std::move(listed)}}, id);
    }

    json handle_tools_call(const json& params, const json& id, Deliver deliver) {
        if (!params.is_object() || !params.contains("name") || !params["name"].is_string() ||
            params["name"].get<std::string>().empty()) {
            return rpc_error(-32602, "tools/call requires a non-empty name", id);
        }
        json arguments = params.value("arguments", json::object());
        if (!arguments.is_object()) {
            return rpc_error(-32602, "tools/call arguments must be an object", id);
        }
        json meta = params.value("_meta", json::object());
        if (!meta.is_object()) {
            return rpc_error(-32602, "tools/call _meta must be an object", id);
        }

        RegisteredTool tool;
        const auto name = params["name"].get<std::string>();
        {
            std::lock_guard lk(tools_mu);
            auto it = tools.find(name);
            if (it == tools.end()) {
                // MCP 2025-11-25 server/tools, "Error Handling": an unknown tool
                // is a protocol error (MCP-S-06).
                return rpc_error(-32602, "Unknown tool: " + name, id,
                                 {{"code", "NG.ToolNotFound"}});
            }
            tool = it->second;
        }
        try {
            validate_json_value(arguments, tool.definition.input_schema, "MCP tool arguments", "$");
        } catch (const std::exception& e) {
            // The handler never ran, and the same arguments are refused
            // again: the marker tells a NeoGraph client that nothing happened.
            auto refused = tool_error(e.what());
            refused.meta = json{{"io.neograph/failure",
                                 {{"code", "NG.InvalidRequest"},
                                  {"retryable", false},
                                  {"retryable_by_class", false}}}};
            return rpc_result(refused.to_json(), id);
        }

        auto task = std::make_shared<CallTask>();
        task->id = id;
        task->key = request_key(id);
        task->arguments = std::move(arguments);
        task->meta                                     = std::move(meta);
        task->meta["io.neograph/negotiatedExtensions"] = client_extensions;
        task->tool = std::move(tool);
        task->cancel = std::make_shared<graph::CancelToken>();
        task->deliver = std::move(deliver);

        {
            std::lock_guard lk(calls_mu);
            if (stopping.load(std::memory_order_acquire)) {
                return rpc_error(-32000, "MCP server is stopping", id);
            }
            if (active.contains(task->key)) {
                return rpc_error(-32600, "duplicate in-flight request id", id);
            }
            const auto capacity = config.max_concurrent_calls + config.max_pending_calls;
            if (active.size() >= capacity) {
                return rpc_error(-32000, "MCP tool queue is full", id, {{"capacity", capacity}});
            }
            active.emplace(task->key, task);
            queue.push_back(task);
        }
        calls_cv.notify_one();
        return nullptr;
    }

    void handle_cancel(const json& params) {
        if (!params.is_object() || !params.contains("requestId") ||
            !valid_request_id(params["requestId"])) {
            return;
        }
        std::shared_ptr<CallTask> task;
        {
            std::lock_guard lk(calls_mu);
            auto it = active.find(request_key(params["requestId"]));
            if (it != active.end()) task = it->second;
        }
        if (task) {
            task->client_cancelled.store(true, std::memory_order_release);
            task->cancel->cancel();
        }
    }

    struct StdioOutputSink {
        std::ostream& out;
        std::mutex    mu;
        void          write(const json& message) {
            std::lock_guard lk(mu);
            out << message.dump() << '\n';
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
        // Every outcome is written as it comes: at once, or from a worker
        // when a tool call (or a batch holding one) completes. stop() below
        // waits for the workers, so none writes after this returns.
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
    impl_->start_workers();
}

MCPServer::~MCPServer() {
    stop();
}

void MCPServer::register_tool(ToolDefinition definition, ToolHandler handler) {
    if (!handler) throw std::invalid_argument("MCP tool handler must be callable");
    if (impl_->initialize_seen.load(std::memory_order_acquire)) {
        throw std::logic_error("MCP tools must be registered before initialize");
    }
    definition = validated_definition(std::move(definition));
    const auto name = definition.name;
    std::lock_guard lk(impl_->tools_mu);
    auto [it, inserted] = impl_->tools.emplace(
        name, Impl::RegisteredTool{std::move(definition), std::move(handler), {}});
    if (!inserted) {
        throw std::invalid_argument("duplicate MCP tool name: " + it->first);
    }
}

void MCPServer::register_raw_tool(ToolDefinition definition, RawToolHandler handler) {
    if (!handler) throw std::invalid_argument("MCP raw tool handler must be callable");
    if (impl_->initialize_seen.load(std::memory_order_acquire)) {
        throw std::logic_error("MCP tools must be registered before initialize");
    }
    definition = validated_definition(std::move(definition));
    const auto      name = definition.name;
    std::lock_guard lk(impl_->tools_mu);
    auto [it, inserted] = impl_->tools.emplace(
        name, Impl::RegisteredTool{std::move(definition), {}, std::move(handler)});
    if (!inserted) {
        throw std::invalid_argument("duplicate MCP tool name: " + it->first);
    }
}

void MCPServer::register_method(std::string method, MethodHandler handler) {
    if (method.empty() || !handler) {
        throw std::invalid_argument("MCP extension method requires a name and callable handler");
    }
    if (impl_->initialize_seen.load(std::memory_order_acquire)) {
        throw std::logic_error("MCP methods must be registered before initialize");
    }
    std::lock_guard lk(impl_->tools_mu);
    auto [it, inserted] = impl_->methods.emplace(std::move(method), std::move(handler));
    if (!inserted) {
        throw std::invalid_argument("duplicate MCP method name: " + it->first);
    }
}

void MCPServer::register_extension(std::string identifier, json settings) {
    if (identifier.empty() || !settings.is_object()) {
        throw std::invalid_argument("MCP extension requires an identifier and object settings");
    }
    if (impl_->initialize_seen.load(std::memory_order_acquire)) {
        throw std::logic_error("MCP extensions must be registered before initialize");
    }
    std::lock_guard lk(impl_->tools_mu);
    if (impl_->extensions.contains(identifier)) {
        throw std::invalid_argument("duplicate MCP extension: " + identifier);
    }
    impl_->extensions[identifier] = std::move(settings);
}

json MCPServer::handle_message(const json& envelope) {
    auto outcome = impl_->process(envelope, impl_->to_sinks(envelope));
    return outcome.deferred ? json(nullptr) : std::move(outcome.response);
}

void MCPServer::handle_message(const json& message, Reply reply) {
    auto shared = std::make_shared<Reply>(std::move(reply));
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
    const bool on_worker = (g_active_worker_impl == static_cast<const void*>(impl_.get()));

    bool do_join = false;
    {
        std::unique_lock lk(impl_->stop_mu);
        if (impl_->stop_done) {
            return;
        }
        if (impl_->stop_in_progress) {
            if (on_worker || impl_->stop_owner == std::this_thread::get_id()) return;
            impl_->stop_cv.wait(lk, [&] { return impl_->stop_done; });
            return;
        }
        if (!on_worker) {
            impl_->stop_in_progress = true;
            impl_->stop_owner       = std::this_thread::get_id();
            do_join                 = true;
        }
    }

    {
        std::lock_guard lk(impl_->calls_mu);
        for (auto& [key, task] : impl_->active) {
            (void)key;
            task->cancel->cancel();
        }
    }
    impl_->calls_cv.notify_all();

    if (!do_join) {
        return;
    }

    struct StopFinishGuard {
        Impl& impl;
        ~StopFinishGuard() {
            std::lock_guard lk(impl.stop_mu);
            impl.stop_in_progress = false;
            impl.stop_done        = true;
            impl.stop_cv.notify_all();
        }
    } finish_guard{*impl_};

    for (auto& worker : impl_->workers) {
        if (worker.joinable()) worker.join();
    }
    impl_->workers.clear();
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

void MCPServerStdioAccess::run_on_fd(MCPServer& server, int in_fd, std::ostream& out) {
    server.impl_->run_fd(server, in_fd, out);
}

} // namespace detail

} // namespace neograph::mcp
