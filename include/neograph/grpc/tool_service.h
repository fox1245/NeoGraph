// neograph::grpc — single-tool-call gRPC service + remote-tool client.
//
// Two mirror halves of the same `ToolService.CallTool` RPC:
//
//   * run_tool_server  — SERVE local C++ functions over gRPC (requires
//     -DNEOGRAPH_BUILD_GRPC=ON / libgrpc++).
//   * GrpcRemoteTool   — CONSUME a remote ToolService method as an
//     ordinary neograph::Tool, backed by SchemaProvider::grpc
//     (neograph::grpc_client; zero libgrpc++/libprotobuf dependency).
//
// Client declarations are available whenever NEOGRAPH_HAVE_GRPC_CLIENT or
// NEOGRAPH_HAVE_GRPC is defined; server declarations remain behind
// NEOGRAPH_HAVE_GRPC.

#pragma once

#if defined(NEOGRAPH_HAVE_GRPC_CLIENT) || defined(NEOGRAPH_HAVE_GRPC)

#include <chrono>
#include <memory>
#include <string>

#include <neograph/api.h>
#include <neograph/grpc/client_options.h>
#include <neograph/tool.h>

#include <asio/awaitable.hpp>

#ifdef NEOGRAPH_HAVE_GRPC
#include <functional>
#include <unordered_map>

// ::grpc::Service, complete for the destructor of the returned unique_ptr.
#if __has_include(<grpcpp/impl/service_type.h>)
#include <grpcpp/impl/service_type.h>
#else
#include <grpcpp/impl/codegen/service_type.h>
#endif

#include <neograph/grpc/serve_options.h>
#endif  // NEOGRAPH_HAVE_GRPC

namespace neograph::grpc {

#ifdef NEOGRAPH_HAVE_GRPC
/// name → fn(arguments_json) → result_json. A failure the fn throws is a
/// tool error in the payload, like MCP's isError: ToolCallResponse.error holds
/// its public message (never what()) and error_code its stable code
/// ("NG.TaskFailed", "NG.Timeout", an author code, ...). A run control signal
/// is a status instead: CANCELLED, or FAILED_PRECONDITION (DEADLINE_EXCEEDED
/// for a timed-out Hook) with ErrorInfo NG.HookBlocked or NG.Interrupted. An
/// unknown tool is NOT_FOUND, arguments that are not a JSON object
/// INVALID_ARGUMENT. See the reference, "Protocol failure mapping".
using ToolFn = std::function<std::string(const std::string&)>;

/// Build the ToolService as a generated service base, so embedders can
/// register it with their own grpc::ServerBuilder (auth, more services, ports).
NEOGRAPH_API std::unique_ptr<::grpc::Service> make_tool_service(
    std::unordered_map<std::string, ToolFn> tools);

/// Build + run a blocking gRPC ToolService on `address`
/// ("127.0.0.1:50091") serving `tools`, until the process is signalled.
/// Insecure credentials, with the standard health service; on an address
/// other than loopback, one warning goes to stderr. For TLS or message size
/// limits use the overload with ServeOptions.
NEOGRAPH_API void run_tool_server(
    const std::string& address,
    std::unordered_map<std::string, ToolFn> tools);
/// The same, until `options.stop` is requested, with the credentials and the
/// message size limits of `options` (see ServeOptions).
NEOGRAPH_API void run_tool_server(
    const std::string& address,
    std::unordered_map<std::string, ToolFn> tools,
    const ServeOptions& options);
#endif  // NEOGRAPH_HAVE_GRPC

/// A neograph::Tool whose execute() round-trips to a remote
/// ToolService.CallTool over gRPC. Drop it into an Agent's tool list
/// like any local Tool — the agent never knows the work runs in
/// another process.
class NEOGRAPH_GRPC_CLIENT_API GrpcRemoteTool : public neograph::Tool,
                                                public neograph::ContextualAsyncTool {
public:
    /// target e.g. "127.0.0.1:50091" / "localhost:50091" (h2c on loopback) or
    /// "tool-host:443" / "https://tool-host:443" (TLS on remote hosts).
    GrpcRemoteTool(const std::string& target,
                   std::string name,
                   std::string description,
                   neograph::json parameters);
    /// Full client configuration (TLS CA file, GrpcWeb mode, timeouts, metadata).
    GrpcRemoteTool(GrpcClientOptions options,
                   std::string name,
                   std::string description,
                   neograph::json parameters);
    ~GrpcRemoteTool() override;

    GrpcRemoteTool(const GrpcRemoteTool&) = delete;
    GrpcRemoteTool& operator=(const GrpcRemoteTool&) = delete;

    ChatTool get_definition() const override;
    std::string execute(const neograph::json& arguments) override;
    /// What every dispatcher calls: the run's cancel token cancels the RPC in
    /// flight (graph::CancelledException) and its deadline becomes the RPC
    /// deadline (asio::system_error(asio::error::timed_out)), as for MCPTool.
    asio::awaitable<std::string> execute_async(
        const neograph::json& arguments, neograph::ToolExecutionContext context) override;
    std::string get_name() const override;

    /// Every call's deadline: this long from the call (60 s by default), and
    /// no later than the run's deadline. The run's cancel token cancels the
    /// RPC in flight. Throws std::invalid_argument for a non-positive value.
    void set_call_timeout(std::chrono::milliseconds timeout);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace neograph::grpc

#endif  // NEOGRAPH_HAVE_GRPC_CLIENT || NEOGRAPH_HAVE_GRPC
