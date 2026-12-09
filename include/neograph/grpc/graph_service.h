// neograph::grpc — expose a compiled GraphEngine over gRPC.
//
// Opt-in component (NEOGRAPH_BUILD_GRPC=ON, default OFF). The whole
// header is behind NEOGRAPH_HAVE_GRPC so a default build that includes
// <neograph/neograph.h> umbrella never pulls grpc++ headers.
//
// This is a NeoGraph-native gRPC API, independent of the still-
// unratified MCP-over-gRPC transport (modelcontextprotocol #966).

#pragma once

#ifdef NEOGRAPH_HAVE_GRPC

#include <cstddef>
#include <neograph.grpc.pb.h>
#include <memory>
#include <string>

#include <neograph/graph/engine.h>
#include <neograph/graph/types.h>
#include <neograph/grpc/serve_options.h>

namespace neograph::grpc {

inline constexpr std::size_t DEFAULT_MAX_CACHED_ENGINES = 128;

/// Build a concrete GraphService as a complete generated service base, so
/// embedders can register it with grpc::ServerBuilder.
/// A nonempty `default_graph_json` selects the default graph. An optional
/// `default_engine` must be compiled from those same bytes and is reused
/// instead of compiling another engine (for example, when a host configures
/// Store and ToolGate before accepting requests). The default engine is kept
/// separately and never evicted. Non-default graph definitions compile lazily
/// and are held in a bounded LRU cache keyed by canonical JSON SHA-256 identity
/// (DEFAULT_MAX_CACHED_ENGINES entries by default; 0 disables caching of
/// non-default definitions). `max_inflight_runs` is the concurrent RPC admission
/// cap; zero preserves the existing unbounded default.
std::unique_ptr<neograph::v1::GraphService::Service> make_graph_service(
    neograph::graph::NodeContext ctx,
    std::string default_graph_json = "",
    std::shared_ptr<neograph::graph::GraphEngine> default_engine = {},
    std::size_t max_inflight_runs = 0);

std::unique_ptr<neograph::v1::GraphService::Service> make_graph_service(
    neograph::graph::NodeContext ctx,
    std::string default_graph_json,
    std::shared_ptr<neograph::graph::GraphEngine> default_engine,
    std::size_t max_inflight_runs,
    std::size_t max_cached_engines);

/// Convenience: build + run a blocking gRPC server on `address`
/// (e.g. "127.0.0.1:50051") with insecure credentials and the standard
/// health service until the process is signalled. On an address other than
/// loopback, one warning goes to stderr. For TLS or message size limits use
/// the overload with ServeOptions; for authentication wire your own
/// `grpc::ServerBuilder` against `make_graph_service()`.
void run_server(const std::string& address,
                neograph::graph::NodeContext ctx,
                std::string default_graph_json = "");

/// The same, until `options.stop` is requested, with the credentials and the
/// message size limits of `options` (see ServeOptions).
void run_server(const std::string& address,
                neograph::graph::NodeContext ctx,
                std::string default_graph_json,
                const ServeOptions& options);

}  // namespace neograph::grpc

#endif  // NEOGRAPH_HAVE_GRPC
