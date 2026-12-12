// neograph::grpc_client — target options and URL normalization for
// schema-driven gRPC clients (SchemaProvider::grpc).
//
// Public header: intentionally avoids pulling SchemaProvider::grpc or grpcpp
// headers so downstream translation units stay lightweight.

#pragma once

#if defined(NEOGRAPH_HAVE_GRPC_CLIENT) || defined(NEOGRAPH_HAVE_GRPC)

#include <neograph/api.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::grpc {

/// Wire framing mode for SchemaProvider::grpc transport.
enum class GrpcWireMode : std::uint8_t {
    NativeGrpc = 0,
    GrpcWeb = 1,
};

/// Single outgoing HTTP/2 metadata header sent on gRPC calls.
struct GrpcHeader {
    std::string name;
    std::string value;
};

/// Shared configuration for dependency-free gRPC clients.
struct NEOGRAPH_GRPC_CLIENT_API GrpcClientOptions {
    /// Target authority or URL:
    ///   - "127.0.0.1:50051", "localhost:50051", "[::1]:50051" -> "http://..."
    ///   - "dns:///127.0.0.1:50051" -> "http://127.0.0.1:50051"
    ///   - "api.example.com:443" -> "https://api.example.com:443"
    ///   - Explicit "http://..." (loopback only) or "https://..." preserved
    std::string target;
    GrpcWireMode wire_mode = GrpcWireMode::NativeGrpc;
    std::string ca_file;
    bool allow_cleartext_h2_loopback = true;
    std::chrono::milliseconds default_timeout{std::chrono::seconds(30)};
    std::optional<std::chrono::milliseconds> connect_timeout;
    std::optional<std::chrono::milliseconds> first_byte_timeout;
    std::optional<std::chrono::milliseconds> idle_timeout;
    std::size_t max_frame_bytes = 4u * 1024u * 1024u;
    std::size_t max_message_bytes = 4u * 1024u * 1024u;
    std::size_t max_stream_bytes = 64u * 1024u * 1024u;
    std::vector<GrpcHeader> default_metadata;
};

/// Normalize a gRPC target string ("host:port", "dns:///host:port",
/// "http://...", or "https://...") into a SchemaProvider origin URL.
/// Loopback bare authorities default to cleartext HTTP/2 (h2c); remote bare
/// authorities default to HTTPS. Rejects empty, malformed, or cleartext
/// non-loopback targets with std::invalid_argument.
NEOGRAPH_GRPC_CLIENT_API std::string normalize_grpc_target(std::string_view target);

}  // namespace neograph::grpc

#endif  // NEOGRAPH_HAVE_GRPC_CLIENT || NEOGRAPH_HAVE_GRPC
