// neograph::grpc_client generic external .proto bundle GrpcTool backed by
// SchemaProvider::grpc (zero protoc / libgrpc++ / libprotobuf dependency).

#ifdef NEOGRAPH_HAVE_GRPC_CLIENT

#include <neograph/grpc/grpc_tool.h>
#include <neograph/graph/types.h>

#include "../core/text_safety.h"
#include "sp_grpc_bridge.h"

#include <json/json.h>

#include <asio/error.hpp>
#include <asio/system_error.hpp>

#include <chrono>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace neograph::grpc {
namespace {

neograph::json synthesize_message_schema(const sp::grpc::ValidatedGrpcDescriptor& desc,
                                         std::size_t message_index,
                                         const GrpcToolJsonOptions& json_opts,
                                         int depth);

neograph::json synthesize_field_scalar_schema(const sp::grpc::ValidatedGrpcDescriptor& desc,
                                              const sp::grpc::FieldDef& field,
                                              const GrpcToolJsonOptions& json_opts,
                                              int depth) {
    using sp::grpc::FieldType;
    switch (field.type) {
        case FieldType::Bool:
            return {{"type", "boolean"}};
        case FieldType::Float:
        case FieldType::Double:
            return {{"type", "number"}};
        case FieldType::Int32:
        case FieldType::Sint32:
        case FieldType::Sfixed32:
        case FieldType::Uint32:
        case FieldType::Fixed32:
            return {{"type", "integer"}};
        case FieldType::Int64:
        case FieldType::Sint64:
        case FieldType::Sfixed64:
        case FieldType::Uint64:
        case FieldType::Fixed64:
            return json_opts.int64_as_string ? neograph::json{{"type", "string"}}
                                             : neograph::json{{"type", "integer"}};
        case FieldType::String:
        case FieldType::Bytes:
            return {{"type", "string"}};
        case FieldType::Enum: {
            if (!json_opts.enums_as_strings) {
                return {{"type", "integer"}};
            }
            neograph::json schema = {{"type", "string"}};
            if (field.type_index >= 0) {
                if (const auto* ed = desc.enum_def(static_cast<std::size_t>(field.type_index))) {
                    neograph::json values = neograph::json::array();
                    for (const auto& ev : ed->values) {
                        values.push_back(ev.name);
                    }
                    if (!values.empty()) {
                        schema["enum"] = std::move(values);
                    }
                }
            }
            return schema;
        }
        case FieldType::Message: {
            if (depth >= 8 || field.type_index < 0) {
                return {{"type", "object"}};
            }
            return synthesize_message_schema(
                desc, static_cast<std::size_t>(field.type_index), json_opts, depth + 1);
        }
    }
    return {{"type", "object"}};
}

neograph::json synthesize_message_schema(const sp::grpc::ValidatedGrpcDescriptor& desc,
                                         std::size_t message_index,
                                         const GrpcToolJsonOptions& json_opts,
                                         int depth) {
    const auto* msg = desc.message_def(message_index);
    if (!msg) {
        return {{"type", "object"}, {"properties", neograph::json::object()}};
    }
    neograph::json properties = neograph::json::object();
    neograph::json required = neograph::json::array();

    for (const auto& field : msg->fields) {
        const std::string& prop_name =
            json_opts.use_proto_names || field.json_name.empty() ? field.name : field.json_name;
        neograph::json field_schema;
        if (field.cardinality == sp::grpc::Cardinality::Map) {
            field_schema = {{"type", "object"}};
            if (depth < 8 && field.type == sp::grpc::FieldType::Message && field.type_index >= 0) {
                if (const auto* entry = desc.message_def(static_cast<std::size_t>(field.type_index))) {
                    if (const auto* val_field = entry->find_field_by_number(2u)) {
                        field_schema["additionalProperties"] =
                            synthesize_field_scalar_schema(desc, *val_field, json_opts, depth + 1);
                    }
                }
            }
        } else {
            auto scalar = synthesize_field_scalar_schema(desc, field, json_opts, depth);
            if (field.cardinality == sp::grpc::Cardinality::Repeated) {
                field_schema = {{"type", "array"}, {"items", std::move(scalar)}};
            } else {
                field_schema = std::move(scalar);
            }
        }
        properties[prop_name] = std::move(field_schema);
        if (field.presence == sp::grpc::Presence::Required) {
            required.push_back(prop_name);
        }
    }

    neograph::json out = {{"type", "object"}, {"properties", std::move(properties)}};
    if (!required.empty()) {
        out["required"] = std::move(required);
    }
    return out;
}

sp::grpc::GrpcMessage encode_arguments(const sp::grpc::ValidatedGrpcDescriptor& descriptor,
                                       std::size_t input_index,
                                       const sp::grpc::CodecLimits& limits,
                                       const neograph::json& arguments) {
    std::string dumped;
    if (arguments.is_null()) {
        dumped = "{}";
    } else if (arguments.is_object()) {
        dumped = arguments.dump();
    } else {
        throw neograph::ToolRequestRejected("gRPC tool arguments must be a JSON object", false);
    }

    sp::json::Limits json_limits;
    json_limits.max_bytes = limits.max_message_bytes;
    auto parsed = sp::json::parse(dumped, json_limits);
    if (const auto* perr = std::get_if<sp::json::ParseError>(&parsed)) {
        throw neograph::ToolRequestRejected(
            "Invalid JSON arguments for gRPC tool: " + perr->message, false);
    }
    const auto& doc = std::get<sp::json::Document>(parsed);
    auto encoded = sp::grpc::message_from_json(descriptor, input_index, doc.root(), limits);
    if (const auto* cerr = std::get_if<sp::grpc::CodecError>(&encoded)) {
        throw neograph::ToolRequestRejected(
            "Invalid arguments for gRPC input schema: " + cerr->message, false);
    }
    return std::get<sp::grpc::GrpcMessage>(std::move(encoded));
}

sp::grpc::JsonOptions to_sp_json_options(const GrpcToolJsonOptions& opts) {
    sp::grpc::JsonOptions out;
    out.int64_as_string = opts.int64_as_string;
    out.emit_defaults = opts.emit_defaults;
    out.use_proto_names = opts.use_proto_names;
    out.enums_as_strings = opts.enums_as_strings;
    out.max_json_bytes = opts.max_json_bytes;
    return out;
}

std::string decode_outcome(
    const sp::grpc::ValidatedGrpcDescriptor& descriptor,
    std::size_t output_index,
    const sp::grpc::JsonOptions& json_options,
    const std::string& method_path,
    const sp::grpc::GrpcUnaryOutcome& outcome,
    const std::shared_ptr<neograph::graph::CancelToken>& cancel_token) {
    if (const auto* failure = std::get_if<sp::grpc::GrpcFailure>(&outcome)) {
        if (cancel_token && cancel_token->is_cancelled()) {
            throw neograph::graph::CancelledException("gRPC tool call cancelled");
        }
        const std::string remote_code = detail::extract_neograph_error_code(*failure);
        if (remote_code == "NG.HookBlocked" || remote_code == "NG.Interrupted") {
            throw neograph::graph::RemoteControlFailure(
                remote_code, ::neograph::detail::valid_utf8(failure->grpc_message));
        }
        if (failure->grpc_status == sp::grpc::StatusCode::DeadlineExceeded) {
            throw asio::system_error(
                asio::error::timed_out, "gRPC call to " + method_path + " deadline exceeded");
        }
        std::string message = "gRPC call " + method_path + " failed with status " +
                              std::to_string(static_cast<int>(failure->grpc_status));
        if (!remote_code.empty()) {
            message += " (" + remote_code + ")";
        } else if (const auto* info = detail::find_error_info(*failure)) {
            if (!info->reason.empty()) message += " (" + info->reason + ")";
        }
        message += ": " + failure->grpc_message;
        if (failure->grpc_status == sp::grpc::StatusCode::NotFound ||
            failure->grpc_status == sp::grpc::StatusCode::InvalidArgument) {
            throw neograph::ToolRequestRejected(message, false);
        }
        throw std::runtime_error(message);
    }

    const auto& ok = std::get<sp::grpc::GrpcUnaryCompletion>(outcome);
    auto serialized = sp::grpc::message_to_json(
        descriptor, output_index, ok.message, json_options);
    if (const auto* cerr = std::get_if<sp::grpc::CodecError>(&serialized)) {
        throw std::runtime_error(
            "Failed to encode gRPC response from " + method_path + " as JSON: " + cerr->message);
    }
    return std::get<std::string>(std::move(serialized));
}

sp::grpc::ValidatedGrpcDescriptor load_checked_descriptor(const GrpcToolConfig& config) {
    if (config.schema_bundle_json.empty() == config.schema_bundle_path.empty()) {
        throw std::invalid_argument(
            "GrpcToolConfig requires exactly one of schema_bundle_json or schema_bundle_path");
    }
    auto loaded = config.schema_bundle_json.empty()
                      ? sp::grpc::load_schema_bundle_file(
                            config.schema_bundle_path, config.expected_sha256_hex)
                      : sp::grpc::load_schema_bundle(
                            config.schema_bundle_json, config.expected_sha256_hex);
    if (const auto* err = std::get_if<sp::descriptor::ConfigError>(&loaded)) {
        throw std::invalid_argument("Invalid gRPC schema bundle: " + err->message);
    }
    return std::get<sp::grpc::ValidatedGrpcDescriptor>(std::move(loaded));
}

}  // namespace

struct GrpcTool::Impl {
    sp::grpc::ValidatedGrpcDescriptor descriptor;
    std::string bundle_sha256;
    std::string method_path;
    std::size_t input_index = 0;
    std::size_t output_index = 0;
    std::string name;
    std::string description;
    neograph::json parameters;
    sp::grpc::JsonOptions json_options;
    sp::grpc::CodecLimits codec_limits;
    std::shared_ptr<sp::grpc::GrpcClient> client;
    mutable std::mutex timeout_mu;
    std::chrono::milliseconds call_timeout{std::chrono::seconds(60)};

    explicit Impl(GrpcToolConfig config)
        : descriptor(load_checked_descriptor(config)) {
        if (config.name.empty()) {
            throw std::invalid_argument("GrpcToolConfig name must not be empty");
        }
        if (config.method_path.empty()) {
            throw std::invalid_argument("GrpcToolConfig method_path must not be empty");
        }
        if (config.client.default_timeout <= std::chrono::milliseconds::zero()) {
            throw std::invalid_argument("GrpcTool call timeout must be positive");
        }
        const auto* method = descriptor.find_method(config.method_path);
        if (!method) {
            throw std::invalid_argument(
                "Method not found in gRPC schema bundle: " + config.method_path);
        }
        if (method->kind() != sp::grpc::RpcKind::Unary) {
            throw std::invalid_argument(
                "GrpcTool supports Unary RPCs only (got streaming method): " + config.method_path);
        }

        bundle_sha256 = descriptor.content_digest_hex();
        method_path = method->path;
        input_index = method->input_index;
        output_index = method->output_index;
        name = std::move(config.name);
        description = std::move(config.description);
        json_options = to_sp_json_options(config.json_options);
        if (config.parameters.is_null() ||
            (config.parameters.is_object() && config.parameters.empty())) {
            parameters = synthesize_message_schema(
                descriptor, input_index, config.json_options, 0);
        } else {
            parameters = std::move(config.parameters);
        }
        codec_limits.max_message_bytes = config.client.max_message_bytes;
        call_timeout = config.client.default_timeout;
        client = detail::make_sp_client(descriptor, config.client);
    }

    std::chrono::milliseconds current_timeout() const {
        std::lock_guard<std::mutex> lock(timeout_mu);
        return call_timeout;
    }
};

GrpcTool::GrpcTool(GrpcToolConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

GrpcTool::~GrpcTool() = default;

ChatTool GrpcTool::get_definition() const {
    return ChatTool{impl_->name, impl_->description, impl_->parameters};
}

std::string GrpcTool::get_name() const { return impl_->name; }

void GrpcTool::set_call_timeout(std::chrono::milliseconds timeout) {
    if (timeout <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("GrpcTool call timeout must be positive");
    }
    std::lock_guard<std::mutex> lock(impl_->timeout_mu);
    impl_->call_timeout = timeout;
}

const std::string& GrpcTool::bundle_sha256() const noexcept { return impl_->bundle_sha256; }
const std::string& GrpcTool::method_path() const noexcept { return impl_->method_path; }

std::string GrpcTool::execute(const neograph::json& arguments) {
    auto request = encode_arguments(
        impl_->descriptor, impl_->input_index, impl_->codec_limits, arguments);
    sp::grpc::CallOptions call_options;
    call_options.timeout = impl_->current_timeout();
    const auto outcome = impl_->client->unary(
        impl_->method_path, request, std::move(call_options));
    return decode_outcome(
        impl_->descriptor, impl_->output_index, impl_->json_options,
        impl_->method_path, outcome, nullptr);
}

asio::awaitable<std::string> GrpcTool::execute_async(
    const neograph::json& arguments, neograph::ToolExecutionContext context) {
    if (context.cancel_token) {
        context.cancel_token->throw_if_cancelled("before gRPC tool call");
    }
    if (context.deadline && *context.deadline <= std::chrono::steady_clock::now()) {
        throw asio::system_error(
            asio::error::timed_out, "gRPC call to " + impl_->method_path + " deadline exceeded");
    }
    auto request = encode_arguments(
        impl_->descriptor, impl_->input_index, impl_->codec_limits, arguments);
    auto call_options = detail::make_call_options(
        impl_->current_timeout(), context.cancel_token, context.deadline);
    const auto outcome = co_await detail::await_unary_async(
        impl_->client, impl_->method_path, std::move(request), std::move(call_options));
    co_return decode_outcome(
        impl_->descriptor, impl_->output_index, impl_->json_options,
        impl_->method_path, outcome, context.cancel_token);
}

}  // namespace neograph::grpc

#endif  // NEOGRAPH_HAVE_GRPC_CLIENT
