// neograph::grpc_client — generic schema-driven external gRPC Unary tool
// backed by SchemaProvider::grpc. Invokes any unary RPC described by a
// validated GrpcSchemaBundle JSON (optionally SHA-256 pinned) with zero
// codegen, protoc, libgrpc++, or libprotobuf dependency.

#pragma once

#if defined(NEOGRAPH_HAVE_GRPC_CLIENT) || defined(NEOGRAPH_HAVE_GRPC)

#include <neograph/api.h>
#include <neograph/grpc/client_options.h>
#include <neograph/tool.h>

#include <asio/awaitable.hpp>

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>

namespace neograph::grpc {

struct NEOGRAPH_GRPC_CLIENT_API GrpcToolJsonOptions {
    bool int64_as_string = true;
    bool emit_defaults = false;
    bool use_proto_names = false;
    bool enums_as_strings = true;
    std::size_t max_json_bytes = 8u * 1024u * 1024u;
};

struct NEOGRAPH_GRPC_CLIENT_API GrpcToolConfig {
    GrpcClientOptions client;
    /// Exactly one of `schema_bundle_json` or `schema_bundle_path` must be set.
    std::string schema_bundle_json;
    std::string schema_bundle_path;
    /// Optional lowercase hex SHA-256 integrity pin of canonical bundle bytes.
    std::string expected_sha256_hex;
    /// Fully-qualified gRPC method path, e.g. "/pkg.Service/Method".
    std::string method_path;
    /// Tool name exposed to agents/LLMs.
    std::string name;
    std::string description;
    /// Optional explicit JSON Schema. When null or empty, synthesized
    /// automatically from the RPC's input message descriptor.
    neograph::json parameters;
    GrpcToolJsonOptions json_options;
};

/// A neograph::Tool & ContextualAsyncTool that calls any unary RPC from an
/// arbitrary external GrpcSchemaBundle JSON over SchemaProvider::grpc.
class NEOGRAPH_GRPC_CLIENT_API GrpcTool : public neograph::Tool,
                                          public neograph::ContextualAsyncTool {
public:
    explicit GrpcTool(GrpcToolConfig config);
    ~GrpcTool() override;

    GrpcTool(const GrpcTool&) = delete;
    GrpcTool& operator=(const GrpcTool&) = delete;

    ChatTool get_definition() const override;
    std::string execute(const neograph::json& arguments) override;
    asio::awaitable<std::string> execute_async(
        const neograph::json& arguments, neograph::ToolExecutionContext context) override;
    std::string get_name() const override;

    void set_call_timeout(std::chrono::milliseconds timeout);
    const std::string& bundle_sha256() const noexcept;
    const std::string& method_path() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace neograph::grpc

#endif  // NEOGRAPH_HAVE_GRPC_CLIENT || NEOGRAPH_HAVE_GRPC
