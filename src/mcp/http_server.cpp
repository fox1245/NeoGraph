#include <neograph/mcp/http_server.h>

#include "../core/http_request_guard.h"
#include "../core/text_safety.h"

#include <neomcp/http/headers.h>
#include <neomcp/http/listener.h>
#include <neomcp/http/media_type.h>
#include <neomcp/http/message.h>
#include <neomcp/http/random.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace neograph::mcp {

namespace {

using neograph::detail::HttpRequestGuard;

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

// An HTTP error body is a JSON-RPC error response with the request's id when
// it was read and no id otherwise, never a null id (MCP-S-07).
json rpc_error(int code, std::string message, json id = nullptr) {
    json response = {
        {"jsonrpc", "2.0"},
        {"error", {{"code", code}, {"message", std::move(message)}}},
    };
    if (!id.is_null()) response["id"] = std::move(id);
    return response;
}

std::string fresh_session_id() {
    const auto entropy = neomcp::http::random_hex(32);
    if (!entropy) {
        throw std::runtime_error("OS entropy source failed while allocating MCP HTTP session id");
    }
    return "ng_" + *entropy;
}

neomcp::http::Response make_rpc_error_response(
    int status, int rpc_code, std::string message, json id = nullptr) {
    return neomcp::http::make_response(
        status, "application/json", safe_dump(rpc_error(rpc_code, std::move(message), std::move(id))));
}

void complete_error(const neomcp::http::Responder& responder,
                    int                          status,
                    int                          rpc_code,
                    std::string                  message,
                    json                         id = nullptr) {
    (void)responder.complete(
        make_rpc_error_response(status, rpc_code, std::move(message), std::move(id)));
}

void complete_error_with_header(const neomcp::http::Responder& responder,
                                int                          status,
                                int                          rpc_code,
                                std::string                  message,
                                std::string                  header_name,
                                std::string                  header_value,
                                json                         id = nullptr) {
    auto response = make_rpc_error_response(status, rpc_code, std::move(message), std::move(id));
    response.headers.set(std::move(header_name), std::move(header_value));
    (void)responder.complete(std::move(response));
}

bool request_accepts_mcp_media(const neomcp::http::Headers& headers) {
    const auto values = headers.get_all("Accept");
    if (values.empty()) return false;
    std::string combined;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i > 0) combined += ", ";
        combined.append(values[i].data(), values[i].size());
    }
    const auto ranges = neomcp::http::parse_accept(combined);
    return ranges.has_value() && neomcp::http::accepts(*ranges, "application", "json") &&
           neomcp::http::accepts(*ranges, "text", "event-stream");
}

struct PostWaitState {
    std::mutex          mutex;
    std::condition_variable cv;
    bool                has_outcome = false;
    bool                stopped     = false;
    std::optional<json> outcome;
};

// Wrapped outside MCPHttpServer::Impl so internal lambda RTTI does not become
// exported weak symbols on default-visibility NeoGraph ABI types.
neomcp::http::Handler make_metadata_handler_helper(std::string metadata_body) {
    return [body = std::move(metadata_body)](neomcp::http::Request, neomcp::http::Responder responder) {
        try {
            (void)responder.complete(neomcp::http::make_response(200, "application/json", body));
        } catch (...) {
            complete_error(responder, 500, -32603, "Internal server error");
        }
    };
}

using MainHandlerFn = void (*)(void*, neomcp::http::Request, neomcp::http::Responder);

neomcp::http::Handler make_main_handler_helper(MainHandlerFn fn, void* ctx) {
    return [fn, ctx](neomcp::http::Request request, neomcp::http::Responder responder) {
        fn(ctx, std::move(request), std::move(responder));
    };
}

MCPServer::Reply make_post_sink_helper(std::shared_ptr<PostWaitState> state) {
    return [state = std::move(state)](std::optional<json> outcome) {
        {
            std::lock_guard lock(state->mutex);
            if (!state->has_outcome) {
                state->outcome     = std::move(outcome);
                state->has_outcome = true;
            }
        }
        state->cv.notify_all();
    };
}

}  // namespace

struct MCPHttpServer::Impl {
    using Clock = std::chrono::steady_clock;

    struct Session {
        std::string                scope;
        std::shared_ptr<void>      owner;
        std::unique_ptr<MCPServer> server;
        std::mutex                 dispatch_mutex;
        /// When a request for this session last started or ended.
        std::atomic<Clock::rep> last_used{Clock::now().time_since_epoch().count()};
        /// Requests being handled now. A busy session never expires.
        std::atomic<int> in_flight{0};
        /// A request named another supported MCP-Protocol-Version, and
        /// stderr said so.
        std::atomic<bool> reported_other_revision{false};

        void touch() noexcept { last_used.store(Clock::now().time_since_epoch().count()); }
        Clock::time_point used_at() const noexcept {
            return Clock::time_point(Clock::duration(last_used.load()));
        }

        ~Session() {
            if (server) server->stop();
        }
    };

    // Marks a session busy for the duration of one request.
    struct SessionUse {
        explicit SessionUse(std::shared_ptr<Session> value, bool already_marked = false)
            : session(std::move(value)) {
            if (session && !already_marked) {
                session->in_flight.fetch_add(1);
                session->touch();
            }
        }
        ~SessionUse() {
            if (session) {
                session->touch();
                session->in_flight.fetch_sub(1);
            }
        }
        SessionUse(const SessionUse&)            = delete;
        SessionUse& operator=(const SessionUse&) = delete;
        std::shared_ptr<Session> session;
    };

    struct WaitRegistration {
        Impl*          owner = nullptr;
        PostWaitState* wait  = nullptr;

        ~WaitRegistration() {
            if (!owner || !wait) return;
            std::lock_guard lock(owner->waits_mutex);
            owner->active_waits.erase(wait);
        }
        WaitRegistration(const WaitRegistration&)            = delete;
        WaitRegistration& operator=(const WaitRegistration&) = delete;
        WaitRegistration()                                   = default;
    };

    Impl(ServerFactory value_factory, MCPHttpServerConfig value_config)
        : factory(std::move(value_factory)), config(std::move(value_config)) {
        if (!factory) throw std::invalid_argument("MCPHttpServer factory is required");
        if (config.endpoint.empty() || config.endpoint.front() != '/' ||
            config.endpoint.find_first_of("\r\n?#") != std::string::npos) {
            throw std::invalid_argument("MCP HTTP endpoint must be an absolute path");
        }
        if (config.port < 0 || config.port > 65535 || config.max_sessions == 0 ||
            config.max_payload_bytes == 0 || config.http_threads == 0 ||
            config.max_http_threads < config.http_threads ||
            config.max_queued_requests == 0 || config.response_timeout.count() <= 0 ||
            config.session_idle_timeout.count() < 0) {
            throw std::invalid_argument("MCP HTTP limits and port must be valid");
        }
        if (!HttpRequestGuard::is_loopback_bind(config.host) && !config.bearer_authorizer) {
            throw std::invalid_argument("remote MCP HTTP binds require a bearer authorizer");
        }
        HttpRequestGuard::require_host_names(
            config.allowed_hosts,
            "MCP HTTP allowed_hosts entries are host names without a port, "
            "IPv6 addresses in brackets, or *");
        guard.allowed_hosts   = config.allowed_hosts;
        guard.allowed_origins = config.allowed_origins;
        if (!config.protected_resource_metadata.is_null()) {
            metadata_url  = metadata_url_of(config.protected_resource_metadata);
            metadata_body = safe_dump(config.protected_resource_metadata);
            const auto& metadata = config.protected_resource_metadata;
            if (metadata.contains("scopes_supported") && metadata["scopes_supported"].is_array()) {
                const json scopes = metadata["scopes_supported"];
                for (std::size_t i = 0; i < scopes.size(); ++i) {
                    if (!scopes[i].is_string()) continue;
                    if (!challenge_scope.empty()) challenge_scope.push_back(' ');
                    challenge_scope += scopes[i].get<std::string>();
                }
            }
        }
    }

    ServerFactory       factory;
    MCPHttpServerConfig config;
    /// RFC 9728 metadata URL and serialized body, plus scopes for 401 challenges;
    /// empty without protected_resource_metadata.
    std::string metadata_url;
    std::string metadata_body;
    std::string challenge_scope;

    // RFC 9728 section 3.1: the metadata of resource https://host/path lives
    // at https://host/.well-known/oauth-protected-resource/path. MCP
    // authorization requires at least one authorization server.
    static std::string metadata_url_of(const json& metadata) {
        if (!metadata.is_object() || !metadata.contains("resource") ||
            !metadata["resource"].is_string()) {
            throw std::invalid_argument(
                "MCP protected_resource_metadata needs a string \"resource\"");
        }
        if (!metadata.contains("authorization_servers") ||
            !metadata["authorization_servers"].is_array() ||
            metadata["authorization_servers"].size() == 0) {
            throw std::invalid_argument(
                "MCP protected_resource_metadata needs at least one authorization server");
        }
        const auto resource = metadata["resource"].get<std::string>();
        const auto scheme   = resource.find("://");
        if (scheme == std::string::npos ||
            (resource.compare(0, scheme, "https") != 0 && resource.compare(0, scheme, "http") != 0) ||
            resource.find_first_of("\r\n\" #?") != std::string::npos) {
            throw std::invalid_argument(
                "MCP protected_resource_metadata resource must be an http(s) URL without "
                "query or fragment");
        }
        const auto path   = resource.find('/', scheme + 3);
        const auto origin = resource.substr(0, path);
        const auto tail   = path == std::string::npos ? std::string() : resource.substr(path);
        return origin + "/.well-known/oauth-protected-resource" + (tail == "/" ? std::string() : tail);
    }

    std::string bearer_challenge(const char* error) const {
        std::string challenge = "Bearer";
        std::string separator = " ";
        if (error) {
            challenge += separator + "error=\"" + error + "\"";
            separator = ", ";
        }
        if (!metadata_url.empty()) {
            challenge += separator + "resource_metadata=\"" + metadata_url + "\"";
            separator = ", ";
        }
        if (!challenge_scope.empty()) challenge += separator + "scope=\"" + challenge_scope + "\"";
        return challenge;
    }

    std::mutex                             lifecycle_mutex;
    bool                                   started             = false;
    bool                                   stopped_permanently = false;
    std::unique_ptr<neomcp::http::Listener> listener;
    std::atomic<bool>                      running{false};
    std::atomic<int>                       bound_port{0};

    std::mutex              start_gate_mutex;
    std::condition_variable start_gate_cv;
    std::atomic<bool>       bound_ready{false};
    bool                    gate_stopping = false;

    std::mutex              stop_mutex;
    std::condition_variable stop_cv;
    bool                    stop_requested = false;

    std::mutex                          waits_mutex;
    std::unordered_set<PostWaitState*>  active_waits;
    bool                                waits_stopping = false;

    /// The Host and Origin checks (DNS rebinding).
    HttpRequestGuard guard{"MCP HTTP server"};

    std::mutex                                      sessions_mutex;
    std::map<std::string, std::shared_ptr<Session>> sessions;
    std::size_t                                     creating_sessions = 0;

    // Closes idle sessions in the background (MCP-S-02).
    std::mutex              reaper_mutex;
    std::condition_variable reaper_cv;
    bool                    reaper_stop = false;
    std::thread             reaper;

    static void dispatch_main_void(void*                   ctx,
                                   neomcp::http::Request   request,
                                   neomcp::http::Responder responder) {
        static_cast<Impl*>(ctx)->handle_request(std::move(request), std::move(responder));
    }

    static void reaper_loop_thunk(Impl* self, std::chrono::milliseconds period) {
        std::unique_lock lock(self->reaper_mutex);
        while (!self->reaper_cv.wait_for(lock, period, [self] { return self->reaper_stop; })) {
            lock.unlock();
            self->reap_idle_sessions();
            lock.lock();
        }
    }

    neomcp::http::ListenerOptions make_listener_options() const {
        neomcp::http::ListenerOptions options;
        options.bind_address           = config.host;
        options.port                   = static_cast<std::uint16_t>(config.port);
        options.path                   = config.endpoint;
        options.max_body_bytes         = config.max_payload_bytes;
        options.worker_threads         = config.http_threads;
        options.max_worker_threads     = config.max_http_threads;
        options.max_queued_connections = config.max_queued_requests;
        if (!config.protected_resource_metadata.is_null()) {
            const auto path = metadata_url.substr(metadata_url.find("/.well-known/"));
            if (path != config.endpoint) {
                options.routes.push_back(neomcp::http::Route{
                    path,
                    make_metadata_handler_helper(metadata_body),
                });
            }
            constexpr std::string_view root_metadata_path = "/.well-known/oauth-protected-resource";
            if (path != root_metadata_path && config.endpoint != root_metadata_path) {
                options.routes.push_back(neomcp::http::Route{
                    std::string(root_metadata_path),
                    make_metadata_handler_helper(metadata_body),
                });
            }
        }
        return options;
    }

    std::optional<std::string> authorize(const neomcp::http::Request&   request,
                                         const neomcp::http::Responder& responder) const {
        if (!validate_host(request, responder) || !validate_origin(request, responder)) {
            return std::nullopt;
        }

        if (!config.bearer_authorizer) return std::string{};
        if (request.headers.count("Authorization") != 1) {
            complete_error_with_header(responder,
                                       401,
                                       -32001,
                                       "Bearer authentication is required",
                                       "WWW-Authenticate",
                                       bearer_challenge(nullptr));
            return std::nullopt;
        }
        const auto                 authorization = *request.headers.get("Authorization");
        constexpr std::string_view prefix        = "Bearer ";
        if (authorization.size() <= prefix.size() ||
            authorization.compare(0, prefix.size(), prefix) != 0) {
            complete_error_with_header(responder,
                                       401,
                                       -32001,
                                       "Bearer authentication is required",
                                       "WWW-Authenticate",
                                       bearer_challenge(nullptr));
            return std::nullopt;
        }
        std::optional<std::string> scope;
        try {
            scope = config.bearer_authorizer(authorization.substr(prefix.size()));
        } catch (...) {
            complete_error(responder, 503, -32000, "Bearer authorization is unavailable");
            return std::nullopt;
        }
        if (!scope || scope->empty()) {
            complete_error_with_header(responder,
                                       401,
                                       -32001,
                                       "Bearer token is invalid",
                                       "WWW-Authenticate",
                                       bearer_challenge("invalid_token"));
            return std::nullopt;
        }
        return scope;
    }

    // A page whose name resolves to this machine sends that name in Host,
    // with or without an Origin (#499). A loopback bind answers the loopback
    // names and the listed ones; a remote bind checks Host only when
    // allowed_hosts lists names.
    bool validate_host(const neomcp::http::Request&   request,
                       const neomcp::http::Responder& responder) const {
        const auto count = request.headers.count("Host");
        std::optional<std::string> host_value;
        if (count == 1) {
            host_value = std::string(*request.headers.get("Host"));
        }
        // When count == 0 or count > 1, pass nullopt so guard returns Allowed
        // when Host is unrestricted (* or un-listed remote bind) and
        // HostMissingOrInvalid otherwise.
        switch (guard.check_host(host_value)) {
            case HttpRequestGuard::Verdict::Allowed:
                return true;
            case HttpRequestGuard::Verdict::HostMissingOrInvalid:
                complete_error(responder, 400, -32600, "Host header is missing or invalid");
                return false;
            default:
                complete_error(responder, 403, -32003, "Host is not allowed");
                return false;
        }
    }

    // On a loopback bind a page with the server's own loopback origin needs
    // no listing (#491); the guard knows the rule.
    bool validate_origin(const neomcp::http::Request&   request,
                         const neomcp::http::Responder& responder) const {
        const auto count = request.headers.count("Origin");
        if (count > 1) {
            complete_error(responder, 403, -32003, "Origin is not allowed");
            return false;
        }
        const std::optional<std::string> origin =
            count == 1 ? std::optional<std::string>(*request.headers.get("Origin")) : std::nullopt;
        if (guard.check_origin(origin) == HttpRequestGuard::Verdict::Allowed) {
            return true;
        }
        complete_error(responder, 403, -32003, "Origin is not allowed");
        return false;
    }

    bool expired(const Session& session, Clock::time_point now) const {
        return config.session_idle_timeout.count() > 0 && session.in_flight.load() == 0 &&
               now - session.used_at() >= config.session_idle_timeout;
    }

    // A session the server closed answers 404, which tells the client to
    // initialize a new one (MCP transports, "Session Management").
    std::shared_ptr<Session> find_session(const std::string& id, bool mark_in_flight = false) {
        std::shared_ptr<Session> stale;
        {
            std::lock_guard lock(sessions_mutex);
            auto            it = sessions.find(id);
            if (it == sessions.end()) return nullptr;
            if (!expired(*it->second, Clock::now())) {
                if (mark_in_flight) {
                    it->second->in_flight.fetch_add(1);
                    it->second->touch();
                }
                return it->second;
            }
            stale = std::move(it->second);
            sessions.erase(it);
        }
        stale->server->stop();
        return nullptr;
    }

    // Remove the sessions idle past session_idle_timeout and, when `room` is
    // needed and none is left, the least recently used session with no
    // request in flight. Callers stop the returned sessions outside the lock.
    std::vector<std::shared_ptr<Session>> reclaim_locked(bool room) {
        std::vector<std::shared_ptr<Session>> removed;
        const auto now = Clock::now();
        for (auto it = sessions.begin(); it != sessions.end();) {
            if (expired(*it->second, now)) {
                removed.push_back(std::move(it->second));
                it = sessions.erase(it);
            } else {
                ++it;
            }
        }
        if (room && sessions.size() + creating_sessions >= config.max_sessions) {
            auto oldest = sessions.end();
            for (auto it = sessions.begin(); it != sessions.end(); ++it) {
                if (it->second->in_flight.load() != 0) continue;
                if (oldest == sessions.end() ||
                    it->second->used_at() < oldest->second->used_at())
                    oldest = it;
            }
            if (oldest != sessions.end()) {
                removed.push_back(std::move(oldest->second));
                sessions.erase(oldest);
            }
        }
        return removed;
    }

    void reap_idle_sessions() {
        std::vector<std::shared_ptr<Session>> removed;
        {
            std::lock_guard lock(sessions_mutex);
            removed = reclaim_locked(false);
        }
        for (const auto& session : removed) session->server->stop();
    }

    void start_reaper() {
        if (config.session_idle_timeout.count() <= 0 || reaper.joinable()) return;
        {
            std::lock_guard lock(reaper_mutex);
            reaper_stop = false;
        }
        const auto period = std::clamp<std::chrono::milliseconds>(
            config.session_idle_timeout / 4, std::chrono::milliseconds(250),
            std::chrono::milliseconds(60000));
        reaper = std::thread(reaper_loop_thunk, this, period);
    }

    void stop_reaper() {
        {
            std::lock_guard lock(reaper_mutex);
            reaper_stop = true;
        }
        reaper_cv.notify_all();
        if (reaper.joinable()) reaper.join();
    }

    std::pair<std::string, std::shared_ptr<Session>> create_session(std::string scope) {
        std::vector<std::shared_ptr<Session>> reclaimed;
        {
            std::lock_guard lock(sessions_mutex);
            if (sessions.size() + creating_sessions >= config.max_sessions)
                reclaimed = reclaim_locked(true);
            if (sessions.size() + creating_sessions >= config.max_sessions) {
                throw std::runtime_error("MCP HTTP session capacity is exhausted");
            }
            ++creating_sessions;
        }
        for (const auto& session : reclaimed) session->server->stop();

        bool reserved = true;
        try {
            auto built   = factory(scope);
            auto session = std::make_shared<Session>();
            // Busy until its initialize is answered, so it cannot be evicted
            // for another client before it was used.
            session->in_flight.store(1);
            session->scope  = std::move(scope);
            session->server = std::move(built.server);
            session->owner  = std::move(built.owner);
            if (!session->server) {
                throw std::runtime_error("MCP HTTP server factory returned null");
            }

            std::lock_guard lock(sessions_mutex);
            std::string     id;
            do {
                id = fresh_session_id();
            } while (sessions.find(id) != sessions.end());
            sessions.emplace(id, session);
            --creating_sessions;
            reserved = false;
            return {std::move(id), std::move(session)};
        } catch (...) {
            if (reserved) {
                std::lock_guard lock(sessions_mutex);
                --creating_sessions;
            }
            throw;
        }
    }

    bool erase_session(const std::string& id) {
        std::shared_ptr<Session> removed;
        {
            std::lock_guard lock(sessions_mutex);
            auto            it = sessions.find(id);
            if (it == sessions.end()) return false;
            removed = std::move(it->second);
            sessions.erase(it);
        }
        removed->server->stop();
        return true;
    }

    // MCP transports, "Protocol Version Header": a request after initialize
    // carries the negotiated revision, and an invalid or unsupported one is
    // 400 Bad Request. A missing header means the negotiated one (MCP-S-08;
    // 2025-03-26 clients never send it). Another supported revision is served
    // as the negotiated one, as the official TypeScript server does (#490);
    // the first such request of a session is reported on stderr.
    bool validate_protocol_header(const neomcp::http::Request&   request,
                                  const neomcp::http::Responder& responder,
                                  Session&                       session) const {
        const auto count = request.headers.count("MCP-Protocol-Version");
        if (count == 0) return true;
        if (count > 1) {
            complete_error(responder, 400, -32600, "MCP-Protocol-Version is not a supported revision");
            return false;
        }
        const std::string header(*request.headers.get("MCP-Protocol-Version"));
        if (!is_supported_protocol_version(header)) {
            complete_error(responder, 400, -32600, "MCP-Protocol-Version is not a supported revision");
            return false;
        }
        auto negotiated = session.server->protocol_version();
        if (negotiated.empty()) negotiated = MCP_PROTOCOL_VERSION;
        if (header != negotiated && !session.reported_other_revision.exchange(true)) {
            // FILE* stderr: see graph_executor.cpp.
            std::fprintf(stderr,
                         "[neograph] warning: an MCP HTTP session negotiated %s, and a request "
                         "carried MCP-Protocol-Version %s; it is served as %s. Later requests "
                         "of this session are not reported.\n",
                         negotiated.c_str(), header.c_str(), negotiated.c_str());
            std::fflush(stderr);
        }
        return true;
    }

    void handle_request(neomcp::http::Request request, neomcp::http::Responder responder) {
        try {
            if (!bound_ready.load(std::memory_order_acquire)) {
                std::unique_lock gate_lock(start_gate_mutex);
                start_gate_cv.wait(gate_lock, [this] {
                    return bound_ready.load(std::memory_order_acquire) || gate_stopping;
                });
                if (gate_stopping) {
                    complete_error(responder, 503, -32000, "MCP HTTP server is stopping");
                    return;
                }
            }

            if (request.method == "POST") {
                handle_post(request, responder);
            } else if (request.method == "DELETE") {
                handle_delete(request, responder);
            } else {
                handle_unsupported_method(request, responder);
            }
        } catch (...) {
            complete_error(responder, 500, -32603, "Internal server error");
        }
    }

    void handle_post(const neomcp::http::Request&   request,
                     const neomcp::http::Responder& responder) {
        auto scope = authorize(request, responder);
        if (!scope) return;

        if (request.headers.count("Content-Type") != 1 ||
            !neomcp::http::is_media_type(*request.headers.get("Content-Type"),
                                         "application",
                                         "json")) {
            complete_error(responder, 415, -32600, "Content-Type must be application/json");
            return;
        }
        if (!request_accepts_mcp_media(request.headers)) {
            complete_error(responder,
                           406,
                           -32600,
                           "Accept must include application/json and text/event-stream");
            return;
        }

        const auto session_id_count = request.headers.count("Mcp-Session-Id");
        if (session_id_count > 1) {
            complete_error(responder, 400, -32600, "Mcp-Session-Id must not appear more than once");
            return;
        }

        json envelope;
        try {
            envelope = json::parse(request.body);
        } catch (const std::exception&) {
            complete_error(responder, 400, -32700, "Parse error");
            return;
        }
        // MCP 2025-03-26 also allows a JSON-RPC batch; MCPServer answers or
        // refuses it by the session's revision.
        const bool batch = envelope.is_array();
        if (!envelope.is_object() && !batch) {
            complete_error(responder, 400, -32600, "JSON-RPC body must be an object or a batch");
            return;
        }

        const bool has_method =
            !batch && envelope.contains("method") && envelope["method"].is_string();
        const bool initialize = has_method && envelope["method"] == "initialize";
        const std::string session_id = session_id_count == 1
                                           ? std::string(*request.headers.get("Mcp-Session-Id"))
                                           : std::string();
        std::shared_ptr<Session> session;
        std::string              response_session_id;

        if (initialize && !session_id.empty()) {
            complete_error(responder, 400, -32600, "initialize must not include Mcp-Session-Id");
            return;
        }
        if (session_id.empty()) {
            if (!initialize) {
                complete_error(
                    responder, 400, -32600, "Mcp-Session-Id is required after initialization");
                return;
            }
            try {
                auto created        = create_session(*scope);
                response_session_id = std::move(created.first);
                session             = std::move(created.second);
            } catch (const std::exception& error) {
                // Every session is busy with a request.
                complete_error_with_header(
                    responder, 503, -32000, error.what(), "Retry-After", "1");
                return;
            }
        } else {
            session = find_session(session_id, /*mark_in_flight=*/true);
            if (!session) {
                complete_error(responder, 404, -32004, "MCP session was not found");
                return;
            }
        }
        // Session has in_flight already incremented by create_session or find_session;
        // SessionUse owns that increment on every subsequent early return.
        const SessionUse use(session, /*already_marked=*/true);
        if (response_session_id.empty()) {
            if (session->scope != *scope) {
                complete_error(responder,
                               403,
                               -32003,
                               "MCP session belongs to a different authorization scope");
                return;
            }
            if (!validate_protocol_header(request, responder, *session)) return;
        }
        if (!batch && !has_method) {
            (void)responder.complete(neomcp::http::make_response(202));
            return;
        }

        // The request ids the POST answers: its own, or a batch's.
        std::vector<json> request_ids;
        if (batch) {
            for (std::size_t i = 0; i < envelope.size(); ++i) {
                const json element = envelope[i];
                if (element.is_object() && element.contains("method") && element.contains("id"))
                    request_ids.push_back(element["id"]);
            }
        } else if (envelope.contains("id")) {
            request_ids.push_back(envelope["id"]);
        }

        auto state = std::make_shared<PostWaitState>();
        WaitRegistration registration;
        {
            std::lock_guard waits_lock(waits_mutex);
            if (waits_stopping) {
                if (!response_session_id.empty()) erase_session(response_session_id);
                complete_error(responder, 503, -32000, "MCP HTTP server is stopping");
                return;
            }
            active_waits.insert(state.get());
            registration.owner = this;
            registration.wait  = state.get();
        }

        // The server passes the outcome to this POST alone: at once, or from
        // a worker when a tool call ends (MCPServer::handle_message).
        {
            std::lock_guard lock(session->dispatch_mutex);
            session->server->handle_message(envelope, make_post_sink_helper(state));
        }
        if (!response_session_id.empty()) {
            std::optional<json> answer;
            bool                stopped_early = false;
            {
                std::lock_guard lock(state->mutex);
                if (state->has_outcome) answer = state->outcome;
                stopped_early = state->stopped;
            }
            if (!answer || !answer->contains("result")) {
                erase_session(response_session_id);
            }
            if (stopped_early && !answer) {
                complete_error(responder, 503, -32000, "MCP HTTP server is stopping");
                return;
            }
            auto response = build_post_response(answer, !request_ids.empty(), batch);
            if (answer && answer->contains("result")) {
                response.headers.set("Mcp-Session-Id", response_session_id);
            }
            (void)responder.complete(std::move(response));
            return;
        }

        std::optional<json> answer;
        {
            std::unique_lock lock(state->mutex);
            const bool settled = state->cv.wait_for(
                lock, config.response_timeout, [&] { return state->has_outcome || state->stopped; });
            if (state->stopped && !state->has_outcome) {
                lock.unlock();
                complete_error(responder, 503, -32000, "MCP HTTP server is stopping");
                return;
            }
            if (!settled) {
                lock.unlock();
                // Nobody waits for the answer any more: stop the tools too, as
                // the client would with notifications/cancelled (MCP-S-16).
                {
                    std::lock_guard dispatch_lock(session->dispatch_mutex);
                    for (const auto& id : request_ids) {
                        session->server->handle_message(
                            {{"jsonrpc", "2.0"},
                             {"method", "notifications/cancelled"},
                             {"params", {{"requestId", id}, {"reason", "response timed out"}}}});
                    }
                }
                complete_error(responder,
                               504,
                               -32001,
                               "MCP tool response timed out",
                               batch || request_ids.empty() ? json() : request_ids.front());
                return;
            }
            answer = std::move(state->outcome);
        }
        (void)responder.complete(build_post_response(answer, !request_ids.empty(), batch));
    }

    // The HTTP answer to a POST's outcome. Nothing to answer: 202 for
    // notifications and responses, and for requests the client cancelled an
    // event stream that ends without a response (the POST still needs an
    // answer). A batch the server refused as a whole is one error object.
    static neomcp::http::Response build_post_response(const std::optional<json>& outcome,
                                                      bool                       has_requests,
                                                      bool                       batch) {
        if (!outcome) {
            if (!has_requests) {
                return neomcp::http::make_response(202);
            }
            return neomcp::http::make_response(200, "text/event-stream", std::string());
        }
        const int status = batch && outcome->is_object() ? 400 : 200;
        return neomcp::http::make_response(status, "application/json", safe_dump(*outcome));
    }

    void handle_unsupported_method(const neomcp::http::Request&   request,
                                   const neomcp::http::Responder& responder) const {
        if (!validate_host(request, responder) || !validate_origin(request, responder)) return;
        neomcp::http::Response response;
        response.status = 405;
        response.headers.set("Allow", "POST, DELETE");
        (void)responder.complete(std::move(response));
    }

    void handle_delete(const neomcp::http::Request&   request,
                       const neomcp::http::Responder& responder) {
        auto scope = authorize(request, responder);
        if (!scope) return;

        const auto session_id_count = request.headers.count("Mcp-Session-Id");
        if (session_id_count > 1) {
            complete_error(responder, 400, -32600, "Mcp-Session-Id must not appear more than once");
            return;
        }
        const std::string session_id = session_id_count == 1
                                           ? std::string(*request.headers.get("Mcp-Session-Id"))
                                           : std::string();
        auto session = find_session(session_id);
        if (!session) {
            complete_error(responder, 404, -32004, "MCP session was not found");
            return;
        }
        if (session->scope != *scope) {
            complete_error(responder,
                           403,
                           -32003,
                           "MCP session belongs to a different authorization scope");
            return;
        }
        if (!validate_protocol_header(request, responder, *session)) return;
        erase_session(session_id);

        neomcp::http::Response response;
        response.status = 204;
        // A DELETE may arrive with Content-Type but no body (the official
        // Python client sends one); closing keeps the next request from being
        // read as its body (MCP-S-17).
        response.headers.set("Connection", "close");
        (void)responder.complete(std::move(response));
    }

    void stop_sessions() {
        std::vector<std::shared_ptr<Session>> active;
        {
            std::lock_guard lock(sessions_mutex);
            for (auto& [id, session] : sessions) {
                (void)id;
                active.push_back(std::move(session));
            }
            sessions.clear();
        }
        for (const auto& session : active)
            session->server->stop();
    }

    bool start_locked();

    void shutdown() {
        std::lock_guard lifecycle(lifecycle_mutex);
        stopped_permanently = true;
        {
            std::lock_guard gate_lock(start_gate_mutex);
            gate_stopping = true;
        }
        start_gate_cv.notify_all();

        {
            std::lock_guard waits_lock(waits_mutex);
            waits_stopping = true;
            for (PostWaitState* wait : active_waits) {
                std::lock_guard lock(wait->mutex);
                wait->stopped = true;
                wait->cv.notify_all();
            }
        }
        std::unique_ptr<neomcp::http::Listener> active_listener = std::move(listener);
        started                                                 = false;
        if (active_listener) active_listener->stop();
        running.store(false, std::memory_order_release);
        stop_reaper();
        stop_sessions();
    }
};

bool MCPHttpServer::Impl::start_locked() {
    if (started || stopped_permanently) return false;
    if (config.port != 0) {
        guard.bind(config.host, config.port);
    }
    {
        std::lock_guard gate_lock(start_gate_mutex);
        bound_ready.store(false, std::memory_order_release);
        gate_stopping = false;
    }
    {
        std::lock_guard waits_lock(waits_mutex);
        waits_stopping = false;
    }

    auto candidate = std::make_unique<neomcp::http::Listener>(
        make_listener_options(), make_main_handler_helper(&Impl::dispatch_main_void, this));
    const auto outcome = candidate->start();
    if (!outcome) {
        return false;
    }

    const int port_value = static_cast<int>(*outcome.value);
    guard.bind(config.host, port_value);
    {
        std::lock_guard gate_lock(start_gate_mutex);
        bound_port.store(port_value, std::memory_order_release);
        bound_ready.store(true, std::memory_order_release);
    }
    start_gate_cv.notify_all();

    listener = std::move(candidate);
    started  = true;
    running.store(true, std::memory_order_release);
    start_reaper();
    return true;
}

MCPHttpServer::MCPHttpServer(ServerFactory factory, MCPHttpServerConfig config)
    : impl_(std::make_unique<Impl>(std::move(factory), std::move(config))) {}

MCPHttpServer::~MCPHttpServer() {
    stop();
}

bool MCPHttpServer::start() {
    {
        std::lock_guard lifecycle(impl_->lifecycle_mutex);
        if (!impl_->start_locked()) return false;
    }
    {
        std::unique_lock stop_lock(impl_->stop_mutex);
        impl_->stop_cv.wait(stop_lock, [this] { return impl_->stop_requested; });
    }
    impl_->shutdown();
    return true;
}

bool MCPHttpServer::start_async() {
    std::lock_guard lifecycle(impl_->lifecycle_mutex);
    return impl_->start_locked();
}

void MCPHttpServer::stop() {
    {
        std::lock_guard stop_lock(impl_->stop_mutex);
        impl_->stop_requested = true;
    }
    impl_->stop_cv.notify_all();
    impl_->shutdown();
}

bool MCPHttpServer::is_running() const {
    return impl_->running.load(std::memory_order_acquire);
}

int MCPHttpServer::port() const {
    return impl_->bound_port.load(std::memory_order_acquire);
}

}  // namespace neograph::mcp
