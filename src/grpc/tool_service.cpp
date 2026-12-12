// neograph::grpc ToolService server implementation.
//
// Client side (GrpcRemoteTool) lives in neograph_grpc_client
// (src/grpc/grpc_remote_tool.cpp).
//
// Built only with -DNEOGRAPH_BUILD_GRPC=ON.

#ifdef NEOGRAPH_HAVE_GRPC

#include <neograph/grpc/tool_service.h>

#include "neograph.grpc.pb.h"
#include "error_details.h"
#include "serve.h"
#include "../core/text_safety.h"
#include "../core/tool_failure.h"

#include <neograph/graph/types.h>
#include <neograph/hook_outbox.h>

#include <grpcpp/grpcpp.h>
#include <grpcpp/server_builder.h>

#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>

namespace neograph::grpc {

namespace pb = neograph::v1;

namespace {

class ToolServiceImpl final : public pb::ToolService::Service {
public:
    explicit ToolServiceImpl(std::unordered_map<std::string, ToolFn> tools)
        : tools_(std::move(tools)) {}

    ::grpc::Status CallTool(::grpc::ServerContext*,
                            const pb::ToolCallRequest* req,
                            pb::ToolCallResponse* resp) override {
        auto it = tools_.find(req->name());
        if (it == tools_.end())
            return detail::request_failure(::grpc::StatusCode::NOT_FOUND, "NG.ToolNotFound",
                                           "unknown tool")
                .status();
        if (!req->arguments_json().empty()) {
            bool object = false;
            try {
                object = neograph::json::parse(req->arguments_json()).is_object();
            } catch (const std::exception&) {
            }
            if (!object)
                return detail::request_failure(::grpc::StatusCode::INVALID_ARGUMENT,
                                               "NG.InvalidRequest",
                                               "arguments_json must be a JSON object")
                    .status();
        }
        std::exception_ptr failure;
        try {
            // proto3 strings must be UTF-8: the result crosses as such.
            resp->set_result_json(
                ::neograph::detail::valid_utf8(it->second(req->arguments_json())));
        } catch (...) {
            failure = std::current_exception();
        }
        if (!failure) return ::grpc::Status::OK;
        // A tool's own failure stays in the payload, like MCP's isError, with
        // its stable code and public message (never what()). A run control
        // signal from the tool is a status with ErrorInfo (reference,
        // "Protocol failure mapping").
        const auto verdict = neograph::graph::classify_failure(failure);
        using neograph::graph::NodeFailureClass;
        if (verdict.failure_class == NodeFailureClass::Cancelled ||
            verdict.failure_class == NodeFailureClass::HookBlocked ||
            verdict.failure_class == NodeFailureClass::Interrupted)
            return detail::wire_failure(verdict).status();
        resp->set_error(::neograph::detail::public_failure_message(verdict));
        resp->set_error_code(verdict.code);
        return ::grpc::Status::OK;
    }

private:
    std::unordered_map<std::string, ToolFn> tools_;
};

}  // namespace

std::unique_ptr<::grpc::Service> make_tool_service(
    std::unordered_map<std::string, ToolFn> tools) {
    return std::make_unique<ToolServiceImpl>(std::move(tools));
}

void run_tool_server(const std::string& address,
                     std::unordered_map<std::string, ToolFn> tools) {
    run_tool_server(address, std::move(tools), ServeOptions{});
}

void run_tool_server(const std::string& address,
                     std::unordered_map<std::string, ToolFn> tools,
                     const ServeOptions& options) {
    ToolServiceImpl svc(std::move(tools));
    detail::serve(address, svc, pb::ToolService::service_full_name(), options, "ToolService");
}

}  // namespace neograph::grpc

#endif  // NEOGRAPH_HAVE_GRPC
