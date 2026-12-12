// Private SchemaProvider::grpc helpers shared across neograph::grpc_client
// translation units. Never installed publicly.
#pragma once

#ifdef NEOGRAPH_HAVE_GRPC_CLIENT

#include <neograph/grpc/client_options.h>
#include <neograph/graph/cancel.h>

#include "neograph_proto_bundle.h"

#include <asio/associated_cancellation_slot.hpp>
#include <asio/async_result.hpp>
#include <asio/awaitable.hpp>
#include <asio/bind_executor.hpp>
#include <asio/cancellation_type.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/post.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#if defined(_WIN32)
// <asio/...> pulls <windows.h>/<winuser.h>, which defines MessageBox ->
// MessageBoxA/W and renames sp::grpc::MessageBox on MSVC.
#ifdef MessageBox
#undef MessageBox
#endif
#endif

#include <grpc/client.h>
#include <grpc/descriptor.h>
#include <grpc/status.h>
#include <grpc/value.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::grpc::detail {

inline constexpr std::string_view kErrorDomain = "neograph";

inline const sp::grpc::ValidatedGrpcDescriptor& load_neograph_proto_descriptor() {
    static const sp::grpc::ValidatedGrpcDescriptor descriptor = [] {
        auto result = sp::grpc::load_schema_bundle(
            neograph_proto_bundle_json(), kNeographProtoBundleSha256);
        if (const auto* err = std::get_if<sp::descriptor::ConfigError>(&result)) {
            throw std::runtime_error(
                "Failed to load embedded NeoGraph gRPC schema bundle: " + err->message);
        }
        return std::get<sp::grpc::ValidatedGrpcDescriptor>(std::move(result));
    }();
    return descriptor;
}

inline void validate_stall_timeout(const std::optional<std::chrono::milliseconds>& timeout,
                                   const char* field_name) {
    if (timeout && timeout->count() < 0) {
        throw std::invalid_argument(
            std::string("GrpcClientOptions ") + field_name + " must be non-negative");
    }
}

inline bool valid_grpc_metadata_header(const GrpcHeader& header) noexcept {
    if (header.name.empty() || header.name.front() == ':') return false;
    for (const unsigned char uc : header.name) {
        const bool ok = (uc >= 'a' && uc <= 'z') || (uc >= '0' && uc <= '9') ||
                        uc == '.' || uc == '_' || uc == '-';
        if (!ok) return false;
    }
    for (const char ch : header.value) {
        if (ch == '\r' || ch == '\n' || ch == '\0') return false;
    }
    return true;
}

inline sp::grpc::ClientOptions to_sp_client_options(const GrpcClientOptions& opts) {
    if (opts.default_timeout <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("GrpcClientOptions default_timeout must be positive");
    }
    validate_stall_timeout(opts.connect_timeout, "connect_timeout");
    validate_stall_timeout(opts.first_byte_timeout, "first_byte_timeout");
    validate_stall_timeout(opts.idle_timeout, "idle_timeout");

    sp::grpc::ClientOptions out;
    out.base_url = normalize_grpc_target(opts.target);
    if (!opts.allow_cleartext_h2_loopback && out.base_url.starts_with("http://")) {
        throw std::invalid_argument(
            "Cleartext http:// gRPC target rejected when allow_cleartext_h2_loopback is false");
    }
    out.wire_mode = opts.wire_mode == GrpcWireMode::GrpcWeb
                        ? sp::transport::GrpcWireMode::GrpcWeb
                        : sp::transport::GrpcWireMode::NativeGrpc;
    out.ca_file = opts.ca_file;
    out.allow_cleartext_h2_loopback = opts.allow_cleartext_h2_loopback;
    out.default_timeout = opts.default_timeout;
    out.connect_timeout = opts.connect_timeout;
    out.first_byte_timeout = opts.first_byte_timeout;
    out.idle_timeout = opts.idle_timeout;
    out.limits.max_frame_bytes = opts.max_frame_bytes;
    out.limits.max_stream_bytes = opts.max_stream_bytes;
    out.limits.codec.max_message_bytes = opts.max_message_bytes;
    out.default_metadata.reserve(opts.default_metadata.size());
    for (const auto& header : opts.default_metadata) {
        if (!valid_grpc_metadata_header(header)) {
            throw std::invalid_argument("GrpcClientOptions contains invalid metadata header");
        }
        out.default_metadata.push_back(sp::transport::Header{header.name, header.value});
    }
    return out;
}

inline std::shared_ptr<sp::grpc::GrpcClient> make_sp_client(
    const sp::grpc::ValidatedGrpcDescriptor& descriptor,
    const GrpcClientOptions& opts) {
    auto sp_opts = to_sp_client_options(opts);
    return sp::grpc::make_client(descriptor, std::move(sp_opts));
}

inline const sp::grpc::ErrorInfo* find_error_info(
    const sp::grpc::GrpcFailure& failure,
    std::string_view domain = kErrorDomain) noexcept {
    if (!failure.details) return nullptr;
    for (const auto& info : failure.details->error_infos) {
        if (info.domain == domain) return &info;
    }
    return nullptr;
}

inline std::string extract_neograph_error_code(const sp::grpc::GrpcFailure& failure) {
    if (const auto* info = find_error_info(failure)) {
        if (const auto it = info->metadata.find("code"); it != info->metadata.end()) {
            return it->second;
        }
        if (info->reason.starts_with("NG.")) {
            return info->reason;
        }
    }
    return {};
}

// ── Typed sp::grpc::GrpcMessage helpers ──────────────────────────────

inline void set_string(sp::grpc::GrpcMessage& msg, std::uint32_t field, std::string value) {
    msg.fields.insert_or_assign(field, sp::grpc::GrpcScalar{std::move(value)});
}

inline void set_bool(sp::grpc::GrpcMessage& msg, std::uint32_t field, bool value) {
    msg.fields.insert_or_assign(field, sp::grpc::GrpcScalar{value});
}

inline void set_u32(sp::grpc::GrpcMessage& msg, std::uint32_t field, std::uint32_t value) {
    msg.fields.insert_or_assign(field, sp::grpc::GrpcScalar{value});
}

inline void set_i32(sp::grpc::GrpcMessage& msg, std::uint32_t field, std::int32_t value) {
    msg.fields.insert_or_assign(field, sp::grpc::GrpcScalar{value});
}

inline void set_i64(sp::grpc::GrpcMessage& msg, std::uint32_t field, std::int64_t value) {
    msg.fields.insert_or_assign(field, sp::grpc::GrpcScalar{value});
}

inline void set_u64(sp::grpc::GrpcMessage& msg, std::uint32_t field, std::uint64_t value) {
    msg.fields.insert_or_assign(field, sp::grpc::GrpcScalar{value});
}

inline void set_message(sp::grpc::GrpcMessage& msg,
                        std::uint32_t field,
                        sp::grpc::GrpcMessage sub) {
    msg.fields.insert_or_assign(
        field, sp::grpc::GrpcScalar{sp::grpc::MessageBox(std::move(sub))});
}

inline bool has_field(const sp::grpc::GrpcMessage& msg, std::uint32_t field) noexcept {
    return msg.fields.find(field) != msg.fields.end();
}

template <typename T>
inline const T* get_scalar(const sp::grpc::GrpcMessage& msg, std::uint32_t field) noexcept {
    const auto it = msg.fields.find(field);
    if (it == msg.fields.end()) return nullptr;
    const auto* scalar = std::get_if<sp::grpc::GrpcScalar>(&it->second);
    if (!scalar) return nullptr;
    return std::get_if<T>(scalar);
}

inline std::string get_string(const sp::grpc::GrpcMessage& msg, std::uint32_t field) {
    if (const auto* v = get_scalar<std::string>(msg, field)) return *v;
    return {};
}

inline bool get_bool(const sp::grpc::GrpcMessage& msg, std::uint32_t field) noexcept {
    if (const auto* v = get_scalar<bool>(msg, field)) return *v;
    return false;
}

inline std::uint32_t get_u32(const sp::grpc::GrpcMessage& msg, std::uint32_t field) noexcept {
    if (const auto* v = get_scalar<std::uint32_t>(msg, field)) return *v;
    return 0;
}

inline std::int32_t get_i32(const sp::grpc::GrpcMessage& msg, std::uint32_t field) noexcept {
    if (const auto* v = get_scalar<std::int32_t>(msg, field)) return *v;
    return 0;
}

inline std::int64_t get_i64(const sp::grpc::GrpcMessage& msg, std::uint32_t field) noexcept {
    if (const auto* v = get_scalar<std::int64_t>(msg, field)) return *v;
    return 0;
}

inline std::uint64_t get_u64(const sp::grpc::GrpcMessage& msg, std::uint32_t field) noexcept {
    if (const auto* v = get_scalar<std::uint64_t>(msg, field)) return *v;
    return 0;
}

inline std::int32_t get_enum(const sp::grpc::GrpcMessage& msg, std::uint32_t field) noexcept {
    if (const auto* v = get_scalar<sp::grpc::GrpcEnumValue>(msg, field)) return v->number;
    return 0;
}

inline std::vector<std::string> get_string_list(
    const sp::grpc::GrpcMessage& msg, std::uint32_t field) {
    std::vector<std::string> out;
    const auto it = msg.fields.find(field);
    if (it == msg.fields.end()) return out;
    const auto* list = std::get_if<std::vector<sp::grpc::GrpcScalar>>(&it->second);
    if (!list) return out;
    out.reserve(list->size());
    for (const auto& elem : *list) {
        if (const auto* s = std::get_if<std::string>(&elem)) {
            out.push_back(*s);
        }
    }
    return out;
}

inline const sp::grpc::GrpcMessage* get_message(
    const sp::grpc::GrpcMessage& msg, std::uint32_t field) noexcept {
    if (const auto* box = get_scalar<sp::grpc::MessageBox>(msg, field)) {
        return &box->get();
    }
    return nullptr;
}

inline std::vector<const sp::grpc::GrpcMessage*> get_message_list(
    const sp::grpc::GrpcMessage& msg, std::uint32_t field) {
    std::vector<const sp::grpc::GrpcMessage*> out;
    const auto it = msg.fields.find(field);
    if (it == msg.fields.end()) return out;
    const auto* list = std::get_if<std::vector<sp::grpc::GrpcScalar>>(&it->second);
    if (!list) return out;
    out.reserve(list->size());
    for (const auto& elem : *list) {
        if (const auto* box = std::get_if<sp::grpc::MessageBox>(&elem)) {
            out.push_back(&box->get());
        }
    }
    return out;
}

inline sp::grpc::CallOptions make_call_options(
    std::chrono::milliseconds call_timeout,
    const std::shared_ptr<neograph::graph::CancelToken>& cancel_token,
    std::optional<std::chrono::steady_clock::time_point> run_deadline) {
    sp::grpc::CallOptions call_options;
    const auto now = std::chrono::steady_clock::now();
    auto deadline = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                              call_timeout);
    if (run_deadline) {
        deadline = std::min(deadline, *run_deadline);
    }
    call_options.deadline = deadline;
    if (cancel_token) {
        call_options.stop_token = cancel_token->stop_token();
    }
    return call_options;
}

/// Bridge SchemaProvider's callback-based GrpcClient::unary_async onto an Asio
/// coroutine executor cleanly without spawning a worker thread or polling timer.
/// GrpcCallHandle is kept alive inside shared state until `on_done` executes so
/// ~GrpcCallHandle() never cancels the RPC while it is still running.
inline asio::awaitable<sp::grpc::GrpcUnaryOutcome> await_unary_async(
    const std::shared_ptr<sp::grpc::GrpcClient>& client,
    std::string_view method_path,
    sp::grpc::GrpcMessage request,
    sp::grpc::CallOptions call_options) {
    const auto caller_executor = co_await asio::this_coro::executor;
    auto completion_token = asio::bind_executor(caller_executor, asio::use_awaitable);

    co_return co_await asio::async_initiate<
        decltype(completion_token), void(sp::grpc::GrpcUnaryOutcome)>(
        [&client, method_path, request = std::move(request),
         call_options = std::move(call_options), caller_executor](auto handler) mutable {
            using Handler = decltype(handler);
            using Executor = std::decay_t<decltype(caller_executor)>;
            using Work = asio::executor_work_guard<Executor>;

            struct AsyncSlot {
                std::mutex mu;
                std::optional<sp::grpc::GrpcCallHandle> handle;
                bool completed = false;
                bool dispatched = false;
                bool cancel_requested = false;
                std::optional<Handler> callback;
                std::optional<Work> work;
            };

            auto cancel_slot = asio::get_associated_cancellation_slot(handler);
            auto slot = std::make_shared<AsyncSlot>();
            slot->callback.emplace(std::move(handler));
            slot->work.emplace(asio::make_work_guard(caller_executor));

            if (cancel_slot.is_connected()) {
                std::weak_ptr<AsyncSlot> weak_slot = slot;
                cancel_slot.assign([weak_slot](asio::cancellation_type type) {
                    if (type == asio::cancellation_type::none) return;
                    auto locked = weak_slot.lock();
                    if (!locked) return;
                    std::optional<sp::grpc::GrpcCallHandle> to_cancel;
                    {
                        std::lock_guard<std::mutex> lock(locked->mu);
                        if (locked->completed || locked->cancel_requested) return;
                        locked->cancel_requested = true;
                        to_cancel = std::move(locked->handle);
                        locked->handle.reset();
                    }
                    if (to_cancel) {
                        to_cancel->cancel();
                    }
                });
            }

            // NOTE: do NOT hold slot->mu across unary_async because unary_async
            // may invoke on_done synchronously before returning (e.g. fail_immediate).
            auto handle = client->unary_async(
                method_path, request,
                [slot, caller_executor](const sp::grpc::GrpcUnaryOutcome& outcome) {
                    std::optional<sp::grpc::GrpcCallHandle> local_handle;
                    {
                        std::lock_guard<std::mutex> lock(slot->mu);
                        if (slot->dispatched) return;
                        slot->completed = true;
                        slot->dispatched = true;
                        local_handle = std::move(slot->handle);
                        slot->handle.reset();
                    }
                    if (local_handle) {
                        local_handle->detach();
                    }
                    asio::post(caller_executor, [slot, res = outcome]() mutable {
                        auto h = std::move(*slot->callback);
                        auto w = std::move(*slot->work);
                        slot->callback.reset();
                        slot->work.reset();
                        h(std::move(res));
                        (void)w;
                    });
                },
                std::move(call_options));

            std::optional<sp::grpc::GrpcCallHandle> redundant_handle;
            std::optional<sp::grpc::GrpcCallHandle> cancel_handle;
            {
                std::lock_guard<std::mutex> lock(slot->mu);
                if (slot->completed) {
                    redundant_handle.emplace(std::move(handle));
                } else if (slot->cancel_requested) {
                    cancel_handle.emplace(std::move(handle));
                } else {
                    slot->handle.emplace(std::move(handle));
                }
            }
            if (redundant_handle) {
                redundant_handle->detach();
            }
            if (cancel_handle) {
                cancel_handle->cancel();
            }
        },
        completion_token);
}

}  // namespace neograph::grpc::detail

#endif  // NEOGRAPH_HAVE_GRPC_CLIENT
