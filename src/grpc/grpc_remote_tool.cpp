// neograph::grpc_client GrpcRemoteTool implementation backed by
// SchemaProvider::grpc (zero libgrpc++ / libprotobuf dependency).

#ifdef NEOGRAPH_HAVE_GRPC_CLIENT

#include <neograph/grpc/tool_service.h>
#include <neograph/graph/types.h>

#include "../core/text_safety.h"
#include "sp_grpc_bridge.h"

#include <asio/error.hpp>
#include <asio/system_error.hpp>

#include <chrono>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

namespace neograph::grpc {

namespace {

sp::grpc::GrpcMessage make_call_tool_request(const std::string& name,
                                             const neograph::json& arguments) {
    sp::grpc::GrpcMessage req;
    detail::set_string(req, 1u, name);
    detail::set_string(req, 2u, arguments.dump());
    return req;
}

std::string handle_call_tool_outcome(
    const sp::grpc::GrpcUnaryOutcome& outcome,
    const std::shared_ptr<neograph::graph::CancelToken>& cancel_token) {
    if (const auto* failure = std::get_if<sp::grpc::GrpcFailure>(&outcome)) {
        if (cancel_token && cancel_token->is_cancelled()) {
            throw neograph::graph::CancelledException("gRPC CallTool cancelled");
        }
        const std::string remote_code = detail::extract_neograph_error_code(*failure);
        if (remote_code == "NG.HookBlocked" || remote_code == "NG.Interrupted") {
            throw neograph::graph::RemoteControlFailure(
                remote_code, ::neograph::detail::valid_utf8(failure->grpc_message));
        }
        if (failure->grpc_status == sp::grpc::StatusCode::DeadlineExceeded) {
            throw asio::system_error(asio::error::timed_out, "gRPC CallTool deadline exceeded");
        }
        std::string message = "gRPC CallTool failed with status " +
                              std::to_string(static_cast<int>(failure->grpc_status));
        if (!remote_code.empty()) {
            message += " (" + remote_code + ")";
        } else if (const auto* info = detail::find_error_info(*failure)) {
            if (!info->reason.empty()) message += " (" + info->reason + ")";
        } else if (failure->details && !failure->details->error_infos.empty() &&
                   !failure->details->error_infos.front().reason.empty()) {
            message += " (" + failure->details->error_infos.front().reason + ")";
        }
        message += ": " + failure->grpc_message;
        if (failure->grpc_status == sp::grpc::StatusCode::NotFound ||
            failure->grpc_status == sp::grpc::StatusCode::InvalidArgument) {
            throw neograph::ToolRequestRejected(message, false);
        }
        throw std::runtime_error(message);
    }

    const auto& resp = std::get<sp::grpc::GrpcUnaryCompletion>(outcome).message;
    const std::string err = detail::get_string(resp, 2u);
    const std::string err_code = detail::get_string(resp, 3u);
    if (!err.empty()) {
        if (err_code == "NG.HookBlocked" || err_code == "NG.Interrupted") {
            throw neograph::graph::RemoteControlFailure(err_code, err);
        }
        throw std::runtime_error(err_code.empty() ? err : err + " (" + err_code + ")");
    }
    return detail::get_string(resp, 1u);
}

}  // namespace

struct GrpcRemoteTool::Impl {
    std::string name;
    std::string description;
    neograph::json parameters;
    std::shared_ptr<sp::grpc::GrpcClient> client;
    mutable std::mutex timeout_mu;
    std::chrono::milliseconds call_timeout{std::chrono::seconds(60)};

    std::chrono::milliseconds current_timeout() const {
        std::lock_guard<std::mutex> lock(timeout_mu);
        return call_timeout;
    }
};

GrpcRemoteTool::GrpcRemoteTool(const std::string& target,
                               std::string name,
                               std::string description,
                               neograph::json parameters)
    : GrpcRemoteTool([&] {
          GrpcClientOptions opts;
          opts.target = target;
          opts.default_timeout = std::chrono::seconds(60);
          return opts;
      }(),
      std::move(name),
      std::move(description),
      std::move(parameters)) {}

GrpcRemoteTool::GrpcRemoteTool(GrpcClientOptions options,
                               std::string name,
                               std::string description,
                               neograph::json parameters)
    : impl_(std::make_unique<Impl>()) {
    if (options.default_timeout <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("GrpcRemoteTool call timeout must be positive");
    }
    impl_->name = std::move(name);
    impl_->description = std::move(description);
    impl_->parameters = std::move(parameters);
    impl_->call_timeout = options.default_timeout;
    impl_->client = detail::make_sp_client(detail::load_neograph_proto_descriptor(), options);
}

GrpcRemoteTool::~GrpcRemoteTool() = default;

ChatTool GrpcRemoteTool::get_definition() const {
    return ChatTool{impl_->name, impl_->description, impl_->parameters};
}

std::string GrpcRemoteTool::get_name() const { return impl_->name; }

void GrpcRemoteTool::set_call_timeout(std::chrono::milliseconds timeout) {
    if (timeout <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("GrpcRemoteTool call timeout must be positive");
    }
    std::lock_guard<std::mutex> lock(impl_->timeout_mu);
    impl_->call_timeout = timeout;
}

std::string GrpcRemoteTool::execute(const neograph::json& arguments) {
    sp::grpc::CallOptions call_options;
    call_options.timeout = impl_->current_timeout();
    const auto outcome = impl_->client->unary(
        "/neograph.v1.ToolService/CallTool",
        make_call_tool_request(impl_->name, arguments),
        std::move(call_options));
    return handle_call_tool_outcome(outcome, nullptr);
}

asio::awaitable<std::string> GrpcRemoteTool::execute_async(
    const neograph::json& arguments, neograph::ToolExecutionContext context) {
    if (context.cancel_token) {
        context.cancel_token->throw_if_cancelled("before gRPC CallTool");
    }
    if (context.deadline && *context.deadline <= std::chrono::steady_clock::now()) {
        throw asio::system_error(asio::error::timed_out, "gRPC CallTool deadline exceeded");
    }
    auto call_options = detail::make_call_options(
        impl_->current_timeout(), context.cancel_token, context.deadline);
    const auto outcome = co_await detail::await_unary_async(
        impl_->client,
        "/neograph.v1.ToolService/CallTool",
        make_call_tool_request(impl_->name, arguments),
        std::move(call_options));
    co_return handle_call_tool_outcome(outcome, context.cancel_token);
}

}  // namespace neograph::grpc

#endif  // NEOGRAPH_HAVE_GRPC_CLIENT
