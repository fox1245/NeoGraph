// neograph::grpc_client GraphService client backed by SchemaProvider::grpc
// (zero libgrpc++ / libprotobuf dependency).

#ifdef NEOGRAPH_HAVE_GRPC_CLIENT

#include <neograph/grpc/graph_client.h>
#include <neograph/graph/types.h>

#include "../core/text_safety.h"
#include "sp_grpc_bridge.h"

#include <asio/error.hpp>
#include <asio/system_error.hpp>

#include <chrono>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace neograph::grpc {
namespace {

sp::grpc::GrpcMessage make_run_graph_request(const GrpcRunGraphRequest& req) {
    sp::grpc::GrpcMessage msg;
    detail::set_string(msg, 1u, req.graph_def_json);
    detail::set_string(msg, 2u, req.thread_id);
    detail::set_string(msg, 3u, req.input_json);
    detail::set_u32(msg, 4u, req.max_steps);
    detail::set_u32(msg, 5u, req.stream_mode);
    detail::set_bool(msg, 6u, req.resume_if_exists);
    return msg;
}

GrpcRunGraphResponse parse_run_graph_response(const sp::grpc::GrpcMessage& msg) {
    GrpcRunGraphResponse out;
    out.output_json = detail::get_string(msg, 1u);
    out.interrupted = detail::get_bool(msg, 2u);
    out.interrupt_node = detail::get_string(msg, 3u);
    out.interrupt_value_json = detail::get_string(msg, 4u);
    out.checkpoint_id = detail::get_string(msg, 5u);
    out.execution_trace = detail::get_string_list(msg, 6u);
    out.error = detail::get_string(msg, 7u);
    out.max_steps_exhausted = detail::get_bool(msg, 8u);
    return out;
}

std::string event_kind_name(const sp::grpc::ValidatedGrpcDescriptor& descriptor,
                            std::int32_t kind_number) {
    for (const auto& ed : descriptor.enums()) {
        if (ed.name == "neograph.v1.GraphEvent.Kind") {
            if (const auto name = ed.find_name(kind_number)) {
                return std::string(*name);
            }
            break;
        }
    }
    switch (kind_number) {
        case 0: return "KIND_UNSPECIFIED";
        case 1: return "TOKEN";
        case 2: return "NODE_START";
        case 3: return "NODE_END";
        case 4: return "VALUES";
        case 5: return "UPDATES";
        case 6: return "DEBUG";
        case 7: return "FINAL";
        default: return "UNKNOWN(" + std::to_string(kind_number) + ")";
    }
}

[[noreturn]] void throw_graph_failure(const sp::grpc::GrpcFailure& failure,
                                      std::string_view operation) {
    const std::string remote_code = detail::extract_neograph_error_code(failure);
    if (remote_code == "NG.HookBlocked" || remote_code == "NG.Interrupted") {
        throw neograph::graph::RemoteControlFailure(
            remote_code, ::neograph::detail::valid_utf8(failure.grpc_message));
    }
    if (failure.grpc_status == sp::grpc::StatusCode::DeadlineExceeded) {
        throw asio::system_error(asio::error::timed_out,
                                 std::string(operation) + " deadline exceeded");
    }
    std::string message = std::string(operation) + " failed with status " +
                          std::to_string(static_cast<int>(failure.grpc_status));
    if (!remote_code.empty()) {
        message += " (" + remote_code + ")";
    } else if (const auto* info = detail::find_error_info(failure)) {
        if (!info->reason.empty()) message += " (" + info->reason + ")";
    }
    message += ": " + failure.grpc_message;
    throw std::runtime_error(message);
}

}  // namespace

struct GrpcGraphClient::Impl {
    const sp::grpc::ValidatedGrpcDescriptor& descriptor;
    std::shared_ptr<sp::grpc::GrpcClient> client;
    mutable std::mutex timeout_mu;
    std::chrono::milliseconds rpc_timeout{std::chrono::seconds(30)};

    explicit Impl(const GrpcClientOptions& opts)
        : descriptor(detail::load_neograph_proto_descriptor()),
          client(detail::make_sp_client(descriptor, opts)),
          rpc_timeout(opts.default_timeout) {}

    sp::grpc::CallOptions make_call_options(
        std::optional<std::chrono::milliseconds> timeout) const {
        std::chrono::milliseconds effective;
        if (timeout) {
            if (*timeout <= std::chrono::milliseconds::zero()) {
                throw std::invalid_argument("GrpcGraphClient RPC timeout must be positive");
            }
            effective = *timeout;
        } else {
            std::lock_guard<std::mutex> lock(timeout_mu);
            effective = rpc_timeout;
        }
        sp::grpc::CallOptions call;
        call.timeout = effective;
        return call;
    }
};

GrpcGraphClient::GrpcGraphClient(const std::string& target)
    : GrpcGraphClient([&] {
          GrpcClientOptions opts;
          opts.target = target;
          return opts;
      }()) {}

GrpcGraphClient::GrpcGraphClient(GrpcClientOptions options)
    : impl_(std::make_unique<Impl>(options)) {}

GrpcGraphClient::~GrpcGraphClient() = default;

void GrpcGraphClient::set_rpc_timeout(std::chrono::milliseconds timeout) {
    if (timeout <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("GrpcGraphClient RPC timeout must be positive");
    }
    std::lock_guard<std::mutex> lock(impl_->timeout_mu);
    impl_->rpc_timeout = timeout;
}

GrpcHealthResult GrpcGraphClient::health(std::optional<std::chrono::milliseconds> timeout) {
    sp::grpc::GrpcMessage req;
    const auto outcome = impl_->client->unary(
        "/neograph.v1.GraphService/Health", req, impl_->make_call_options(timeout));
    if (const auto* failure = std::get_if<sp::grpc::GrpcFailure>(&outcome)) {
        throw_graph_failure(*failure, "GraphService.Health");
    }
    const auto& msg = std::get<sp::grpc::GrpcUnaryCompletion>(outcome).message;
    GrpcHealthResult res;
    res.ok = detail::get_bool(msg, 1u);
    res.version = detail::get_string(msg, 2u);
    res.has_default_graph = detail::get_bool(msg, 3u);
    return res;
}

GrpcRunGraphResponse GrpcGraphClient::run_graph(
    const GrpcRunGraphRequest& request,
    std::optional<std::chrono::milliseconds> timeout) {
    const auto outcome = impl_->client->unary(
        "/neograph.v1.GraphService/RunGraph",
        make_run_graph_request(request),
        impl_->make_call_options(timeout));
    if (const auto* failure = std::get_if<sp::grpc::GrpcFailure>(&outcome)) {
        throw_graph_failure(*failure, "GraphService.RunGraph");
    }
    return parse_run_graph_response(
        std::get<sp::grpc::GrpcUnaryCompletion>(outcome).message);
}

void GrpcGraphClient::run_graph_stream(
    const GrpcRunGraphRequest& request,
    std::function<bool(const GrpcGraphEvent&)> on_event,
    std::optional<std::chrono::milliseconds> timeout) {
    if (!on_event) {
        throw std::invalid_argument("run_graph_stream requires a non-null event callback");
    }

    struct StreamState {
        // Keep `callback_mu` and `mu` strictly un-nested. Keeping `on_event`
        // on the caller stack and guarding dispatch under `callback_mu`
        // ensures the caller's functor is never destroyed on transport I/O
        // threads after run_graph_stream returns.
        std::mutex callback_mu;
        bool accepting_events = true;
        const std::function<bool(const GrpcGraphEvent&)>* on_event_ptr = nullptr;

        std::mutex mu;
        std::condition_variable cv;
        std::optional<sp::grpc::GrpcCallHandle> handle;
        bool done = false;
        bool cancel_needed = false;
        bool stopped_by_caller = false;
        std::exception_ptr callback_error;
        std::optional<sp::grpc::GrpcStreamOutcome> outcome;
    };

    auto state = std::make_shared<StreamState>();
    state->on_event_ptr = &on_event;
    const auto* desc = &impl_->descriptor;

    sp::grpc::ServerStreamCallbacks callbacks;
    callbacks.on_message = [state, desc](
                               const sp::grpc::GrpcMessage& msg) -> bool {
        GrpcGraphEvent ev;
        ev.kind_number = detail::get_enum(msg, 1u);
        ev.kind = event_kind_name(*desc, ev.kind_number);
        ev.node = detail::get_string(msg, 2u);
        ev.payload_json = detail::get_string(msg, 3u);

        bool keep_going = true;
        std::exception_ptr err;
        {
            std::lock_guard<std::mutex> cb_lock(state->callback_mu);
            if (!state->accepting_events || !state->on_event_ptr) {
                return false;
            }
            try {
                keep_going = (*state->on_event_ptr)(ev);
            } catch (...) {
                err = std::current_exception();
                keep_going = false;
            }
        }
        if (!keep_going) {
            std::lock_guard<std::mutex> lock(state->mu);
            if (err && !state->callback_error) {
                state->callback_error = std::move(err);
            } else if (!err) {
                state->stopped_by_caller = true;
            }
            state->cancel_needed = true;
            state->cv.notify_all();
            return false;
        }
        return true;
    };

    callbacks.on_done = [state](const sp::grpc::GrpcStreamOutcome& outcome) {
        {
            std::lock_guard<std::mutex> cb_lock(state->callback_mu);
            state->accepting_events = false;
            state->on_event_ptr = nullptr;
        }
        std::optional<sp::grpc::GrpcCallHandle> finished;
        {
            std::lock_guard<std::mutex> lock(state->mu);
            state->outcome = outcome;
            state->done = true;
            finished = std::move(state->handle);
            state->handle.reset();
            state->cv.notify_all();
        }
        if (finished) {
            finished->detach();
        }
    };

    auto handle = impl_->client->server_stream(
        "/neograph.v1.GraphService/RunGraphStream",
        make_run_graph_request(request),
        std::move(callbacks),
        impl_->make_call_options(timeout));

    {
        std::lock_guard<std::mutex> lock(state->mu);
        if (!state->done) {
            state->handle.emplace(std::move(handle));
        } else {
            handle.detach();
        }
    }

    bool cancelled_by_waiter = false;
    {
        std::unique_lock<std::mutex> lock(state->mu);
        while (!state->done) {
            if (state->cancel_needed) {
                auto to_cancel = std::move(state->handle);
                state->handle.reset();
                state->cancel_needed = false;
                cancelled_by_waiter = true;
                lock.unlock();
                if (to_cancel) {
                    to_cancel->cancel();
                }
                lock.lock();
                continue;
            }
            state->cv.wait(lock);
        }
    }

    // Drain any callback still active on another thread before `on_event`
    // goes out of scope when this function returns.
    {
        std::lock_guard<std::mutex> cb_lock(state->callback_mu);
        state->accepting_events = false;
        state->on_event_ptr = nullptr;
    }

    if (state->callback_error) {
        std::rethrow_exception(state->callback_error);
    }
    const auto& outcome = *state->outcome;
    if (const auto* failure = std::get_if<sp::grpc::GrpcFailure>(&outcome)) {
        if (cancelled_by_waiter && state->stopped_by_caller &&
            failure->grpc_status == sp::grpc::StatusCode::Cancelled) {
            return;
        }
        throw_graph_failure(*failure, "GraphService.RunGraphStream");
    }
}

std::vector<GrpcGraphEvent> GrpcGraphClient::run_graph_stream_collect(
    const GrpcRunGraphRequest& request,
    std::optional<std::chrono::milliseconds> timeout) {
    std::vector<GrpcGraphEvent> events;
    run_graph_stream(
        request,
        [&events](const GrpcGraphEvent& ev) {
            events.push_back(ev);
            return true;
        },
        timeout);
    return events;
}

}  // namespace neograph::grpc

#endif  // NEOGRAPH_HAVE_GRPC_CLIENT
