// neograph::grpc_client — schema-driven client for NeoGraph's GraphService
// (`Health`, `RunGraph`, `RunGraphStream`) backed by SchemaProvider::grpc.
//
// Requires no libgrpc++ / libprotobuf dependency; works in default C++ builds
// and distributed Python wheels.

#pragma once

#if defined(NEOGRAPH_HAVE_GRPC_CLIENT) || defined(NEOGRAPH_HAVE_GRPC)

#include <neograph/api.h>
#include <neograph/grpc/client_options.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace neograph::grpc {

struct NEOGRAPH_GRPC_CLIENT_API GrpcHealthResult {
    bool ok = false;
    std::string version;
    bool has_default_graph = false;
};

struct NEOGRAPH_GRPC_CLIENT_API GrpcRunGraphRequest {
    std::string graph_def_json;
    std::string thread_id;
    std::string input_json;
    std::uint32_t max_steps = 0;
    std::uint32_t stream_mode = 0;
    bool resume_if_exists = false;
};

struct NEOGRAPH_GRPC_CLIENT_API GrpcRunGraphResponse {
    std::string output_json;
    bool interrupted = false;
    std::string interrupt_node;
    std::string interrupt_value_json;
    std::string checkpoint_id;
    std::vector<std::string> execution_trace;
    std::string error;
    bool max_steps_exhausted = false;
};

struct NEOGRAPH_GRPC_CLIENT_API GrpcGraphEvent {
    std::string kind;
    std::int32_t kind_number = 0;
    std::string node;
    std::string payload_json;
};

/// Client for `/neograph.v1.GraphService` (`Health`, `RunGraph`, `RunGraphStream`).
class NEOGRAPH_GRPC_CLIENT_API GrpcGraphClient {
public:
    explicit GrpcGraphClient(const std::string& target);
    explicit GrpcGraphClient(GrpcClientOptions options);
    ~GrpcGraphClient();

    GrpcGraphClient(const GrpcGraphClient&) = delete;
    GrpcGraphClient& operator=(const GrpcGraphClient&) = delete;

    void set_rpc_timeout(std::chrono::milliseconds timeout);

    GrpcHealthResult health(std::optional<std::chrono::milliseconds> timeout = std::nullopt);

    GrpcRunGraphResponse run_graph(
        const GrpcRunGraphRequest& request,
        std::optional<std::chrono::milliseconds> timeout = std::nullopt);

    /// Stream GraphEvents from RunGraphStream. Returning `false` from
    /// `on_event` cancels the stream cleanly and ends the call without error.
    void run_graph_stream(
        const GrpcRunGraphRequest& request,
        std::function<bool(const GrpcGraphEvent&)> on_event,
        std::optional<std::chrono::milliseconds> timeout = std::nullopt);

    std::vector<GrpcGraphEvent> run_graph_stream_collect(
        const GrpcRunGraphRequest& request,
        std::optional<std::chrono::milliseconds> timeout = std::nullopt);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace neograph::grpc

#endif  // NEOGRAPH_HAVE_GRPC_CLIENT || NEOGRAPH_HAVE_GRPC
