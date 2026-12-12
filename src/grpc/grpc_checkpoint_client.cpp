// neograph::grpc_client CheckpointStore implementation backed by
// SchemaProvider::grpc (zero libgrpc++ / libprotobuf dependency).

#ifdef NEOGRAPH_HAVE_GRPC_CLIENT

#include <neograph/grpc/grpc_checkpoint.h>
#include <neograph/json.h>

#include "checkpoint_json_helpers.h"
#include "sp_grpc_bridge.h"

#include <charconv>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::grpc {

using neograph::graph::Checkpoint;
using neograph::graph::CheckpointWriteFence;
using neograph::graph::CheckpointWriteFenceError;
using neograph::graph::CheckpointWriteFenceRefusal;
using neograph::graph::ManagedBudgetEffectReceipt;
using neograph::graph::ManagedBudgetLeaseScope;
using neograph::graph::OwnedManagedBudgetLease;
using neograph::graph::PendingWrite;
using neograph::graph::detail::ManagedBudgetJournalAccess;

// ── Checkpoint ⇄ JSON ────────────────────────────────────────────────

std::string checkpoint_to_json(const Checkpoint& cp) {
    neograph::json j;
    j["id"]               = cp.id;
    j["thread_id"]        = cp.thread_id;
    j["channel_values"]   = cp.channel_values;
    j["channel_versions"] = cp.channel_versions;
    j["parent_id"]        = cp.parent_id;
    j["current_node"]     = cp.current_node;

    neograph::json nn = neograph::json::array();
    for (const auto& n : cp.next_nodes) nn.push_back(n);
    j["next_nodes"] = std::move(nn);

    j["interrupt_phase"] = neograph::graph::to_string(cp.interrupt_phase);

    neograph::json bs = neograph::json::object();
    for (const auto& [barrier, ups] : cp.barrier_state) {
        neograph::json arr = neograph::json::array();
        for (const auto& u : ups) arr.push_back(u);
        bs[barrier] = std::move(arr);
    }
    j["barrier_state"] = std::move(bs);

    j["metadata"]       = cp.metadata;
    j["step"]           = cp.step;
    j["timestamp"]      = cp.timestamp;
    j["schema_version"] = cp.schema_version;
    return j.dump();
}

Checkpoint checkpoint_from_json(const std::string& s) {
    neograph::json j = neograph::json::parse(s.empty() ? "{}" : s);
    Checkpoint cp;
    cp.id            = j.value("id", std::string{});
    cp.thread_id     = j.value("thread_id", std::string{});
    cp.channel_values = j.contains("channel_values")
        ? j["channel_values"] : neograph::json::object();
    cp.channel_versions = j.contains("channel_versions")
        ? j["channel_versions"] : neograph::json::object();
    cp.parent_id     = j.value("parent_id", std::string{});
    cp.current_node  = j.value("current_node", std::string{});

    if (j.contains("next_nodes") && j["next_nodes"].is_array())
        for (const auto& n : j["next_nodes"])
            cp.next_nodes.push_back(n.get<std::string>());

    cp.interrupt_phase = neograph::graph::parse_checkpoint_phase(
        j.value("interrupt_phase", std::string{"completed"}));

    if (j.contains("barrier_state") && j["barrier_state"].is_object()) {
        for (auto [barrier, arr] : j["barrier_state"].items()) {
            std::set<std::string> ups;
            if (arr.is_array())
                for (const auto& u : arr) ups.insert(u.get<std::string>());
            cp.barrier_state[barrier] = std::move(ups);
        }
    }

    cp.metadata = j.contains("metadata") ? j["metadata"]
                                         : neograph::json::object();
    cp.step      = j.value("step", static_cast<int64_t>(0));
    cp.timestamp = j.value("timestamp", static_cast<int64_t>(0));
    cp.schema_version = j.value(
        "schema_version",
        static_cast<std::uint32_t>(neograph::graph::CHECKPOINT_SCHEMA_VERSION));
    return cp;
}

namespace {

sp::grpc::GrpcMessage make_blob(const Checkpoint& cp) {
    sp::grpc::GrpcMessage b;
    detail::set_string(b, 1u, cp.id);
    detail::set_string(b, 2u, cp.thread_id);
    detail::set_string(b, 3u, checkpoint_to_json(cp));
    return b;
}

Checkpoint parse_blob(const sp::grpc::GrpcMessage& b) {
    return checkpoint_from_json(detail::get_string(b, 3u));
}

sp::grpc::GrpcMessage make_write_fence(const CheckpointWriteFence& wf) {
    wf.validate();
    sp::grpc::GrpcMessage out;
    if (!wf.active()) return out;
    detail::set_string(out, 1u, wf.owner_scope);
    detail::set_string(out, 2u, wf.run_id);
    detail::set_u64(out, 3u, wf.fence);
    return out;
}

sp::grpc::GrpcMessage make_pending_write(const PendingWrite& pw) {
    if (pw.native_result) {
        throw std::invalid_argument("Native pending writes require explicit archive serialization");
    }
    sp::grpc::GrpcMessage out;
    detail::set_string(out, 1u, pw.task_id);
    detail::set_string(out, 2u, pw.task_path);
    detail::set_string(out, 3u, pw.node_name);
    detail::set_string(out, 4u, pw.writes.dump());
    detail::set_string(out, 5u, pw.command.dump());
    detail::set_string(out, 6u, pw.sends.dump());
    detail::set_i64(out, 7u, pw.step);
    detail::set_i64(out, 8u, pw.timestamp);
    return out;
}

PendingWrite parse_pending_write(const sp::grpc::GrpcMessage& msg) {
    PendingWrite pw;
    pw.task_id = detail::get_string(msg, 1u);
    pw.task_path = detail::get_string(msg, 2u);
    pw.node_name = detail::get_string(msg, 3u);
    const auto writes_json = detail::get_string(msg, 4u);
    const auto command_json = detail::get_string(msg, 5u);
    const auto sends_json = detail::get_string(msg, 6u);
    pw.writes = neograph::json::parse(writes_json.empty() ? "null" : writes_json);
    pw.command = neograph::json::parse(command_json.empty() ? "null" : command_json);
    pw.sends = neograph::json::parse(sends_json.empty() ? "null" : sends_json);
    pw.step = detail::get_i64(msg, 7u);
    pw.timestamp = detail::get_i64(msg, 8u);
    return pw;
}

sp::grpc::GrpcMessage make_scope(const ManagedBudgetLeaseScope& scope) {
    sp::grpc::GrpcMessage out;
    detail::set_string(out, 1u, scope.owner_scope);
    detail::set_string(out, 2u, scope.thread_id);
    detail::set_string(out, 3u, scope.storage_thread_id);
    detail::set_string(out, 4u, scope.graph_identity);
    detail::set_u64(out, 5u, scope.original_ceiling);
    detail::set_bool(out, 6u, scope.original_deadline_ticks.has_value());
    if (scope.original_deadline_ticks) {
        detail::set_i64(out, 7u, *scope.original_deadline_ticks);
    }
    detail::set_string(out, 8u, scope.deadline_clock_identity);
    return out;
}

std::optional<std::uint64_t> parse_positive_u64_decimal(std::string_view text) noexcept {
    if (text.empty()) return std::nullopt;
    std::uint64_t value = 0;
    const auto res = std::from_chars(text.data(), text.data() + text.size(), value);
    if (res.ec != std::errc{} || res.ptr != text.data() + text.size() || value == 0) {
        return std::nullopt;
    }
    return value;
}

void rethrow_if_fence_refusal(const sp::grpc::GrpcFailure& failure,
                              const CheckpointWriteFence& fallback = {}) {
    if (failure.grpc_status != sp::grpc::StatusCode::FailedPrecondition || !failure.details) {
        return;
    }
    const sp::grpc::ErrorInfo* matched = nullptr;
    for (const auto& info : failure.details->error_infos) {
        if (info.domain != detail::kErrorDomain ||
            info.reason != "CHECKPOINT_WRITE_FENCE_STALE") {
            continue;
        }
        const auto code_it = info.metadata.find("code");
        if (code_it != info.metadata.end() &&
            code_it->second == CheckpointWriteFenceError::kErrorCode) {
            matched = &info;
            break;
        }
    }
    if (!matched) {
        return;
    }

    const auto find_meta = [&](std::string_view key) -> std::optional<std::string_view> {
        for (const auto& [k, v] : matched->metadata) {
            if (k == key) return v;
        }
        return std::nullopt;
    };
    const auto writer_fence = parse_positive_u64_decimal(
        find_meta("writer_fence").value_or(std::string_view{}));
    const auto stored_fence = parse_positive_u64_decimal(
        find_meta("stored_fence").value_or(std::string_view{}));
    const auto run_id = find_meta("run_id").value_or(std::string_view{});
    if (!writer_fence || !stored_fence || run_id.empty()) {
        throw std::runtime_error(
            "Malformed checkpoint write fence refusal from gRPC server: "
            "missing run_id or fence values");
    }
    if (*writer_fence >= *stored_fence) {
        throw std::runtime_error(
            "Malformed checkpoint write fence refusal from gRPC server: "
            "writer_fence must be less than stored_fence");
    }

    CheckpointWriteFenceRefusal refusal;
    const auto owner_scope = find_meta("owner_scope");
    refusal.owner_scope = owner_scope ? std::string(*owner_scope) : fallback.owner_scope;
    refusal.run_id = std::string(run_id);
    refusal.writer_fence = *writer_fence;
    refusal.stored_fence = *stored_fence;
    throw CheckpointWriteFenceError(std::move(refusal));
}

}  // namespace

struct GrpcCheckpointStore::Impl {
    enum class FenceCapabilityState : std::uint8_t { Unknown, Supported, Unsupported };

    std::shared_ptr<sp::grpc::GrpcClient> client;
    std::shared_ptr<sp::NativeArchive> native_archive;
    mutable std::mutex timeout_mu;
    std::chrono::milliseconds rpc_timeout{std::chrono::seconds(30)};
    mutable std::mutex cap_mu;
    mutable FenceCapabilityState fence_capability_state = FenceCapabilityState::Unknown;

    std::chrono::milliseconds current_timeout() const {
        std::lock_guard<std::mutex> lock(timeout_mu);
        return rpc_timeout;
    }

    sp::grpc::CallOptions make_call_options() const {
        sp::grpc::CallOptions call;
        call.timeout = current_timeout();
        return call;
    }

    sp::grpc::GrpcMessage invoke_unary(std::string_view method_path,
                                       const sp::grpc::GrpcMessage& request,
                                       const char* operation,
                                       const CheckpointWriteFence& fallback = {}) const {
        const auto outcome = client->unary(method_path, request, make_call_options());
        if (const auto* failure = std::get_if<sp::grpc::GrpcFailure>(&outcome)) {
            rethrow_if_fence_refusal(*failure, fallback);
            throw std::runtime_error(std::string(operation) + " RPC failed: " +
                                     failure->grpc_message);
        }
        return std::get<sp::grpc::GrpcUnaryCompletion>(outcome).message;
    }

    void invoke_status(std::string_view method_path,
                       const sp::grpc::GrpcMessage& request,
                       const char* operation,
                       const CheckpointWriteFence& fallback = {}) const {
        const auto resp = invoke_unary(method_path, request, operation, fallback);
        if (!detail::get_bool(resp, 1u)) {
            throw std::runtime_error(std::string(operation) + " engine error: " +
                                     detail::get_string(resp, 2u));
        }
    }

    bool ensure_write_fence_capability() const {
        {
            std::lock_guard<std::mutex> lock(cap_mu);
            if (fence_capability_state == FenceCapabilityState::Supported) return true;
            if (fence_capability_state == FenceCapabilityState::Unsupported) return false;
        }

        sp::grpc::GrpcMessage req;
        const auto outcome = client->unary(
            "/neograph.v1.CheckpointService/GetCheckpointCapabilities",
            req, make_call_options());
        bool supported = false;
        if (const auto* ok = std::get_if<sp::grpc::GrpcUnaryCompletion>(&outcome)) {
            supported = detail::get_bool(ok->message, 1u);
        } else {
            const auto& failure = std::get<sp::grpc::GrpcFailure>(outcome);
            if (failure.grpc_status == sp::grpc::StatusCode::Unimplemented) {
                supported = false;
            } else {
                throw std::runtime_error(
                    "gRPC GetCheckpointCapabilities failed: " + failure.grpc_message);
            }
        }
        std::lock_guard<std::mutex> lock(cap_mu);
        if (fence_capability_state == FenceCapabilityState::Unknown) {
            fence_capability_state =
                supported ? FenceCapabilityState::Supported : FenceCapabilityState::Unsupported;
        }
        return fence_capability_state == FenceCapabilityState::Supported;
    }

    CheckpointWriteFence resolve_fenced_write_capability(
        const CheckpointWriteFence& write_fence) const {
        write_fence.validate();
        if (!write_fence.active()) return {};
        return neograph::graph::resolve_store_write_fence(
            ensure_write_fence_capability(), write_fence);
    }

    std::shared_ptr<OwnedManagedBudgetLease> invoke_lease_rpc(
        std::string_view method_path,
        const sp::grpc::GrpcMessage& request,
        const char* operation,
        const CheckpointWriteFence& fallback = {}) const {
        const auto resp = invoke_unary(method_path, request, operation, fallback);
        return ManagedBudgetJournalAccess::lease_from_transport(
            detail::parse_journal_payload(detail::get_string(resp, 1u)));
    }
};

GrpcCheckpointStore::GrpcCheckpointStore(const std::string& target)
    : GrpcCheckpointStore(target, {}) {}

GrpcCheckpointStore::GrpcCheckpointStore(
    const std::string& target, std::shared_ptr<sp::NativeArchive> native_archive)
    : GrpcCheckpointStore([&] {
          GrpcClientOptions opts;
          opts.target = target;
          return opts;
      }(),
      std::move(native_archive)) {}

GrpcCheckpointStore::GrpcCheckpointStore(
    GrpcClientOptions options, std::shared_ptr<sp::NativeArchive> native_archive)
    : impl_(std::make_unique<Impl>()) {
    if (options.default_timeout <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("GrpcCheckpointStore RPC timeout must be positive");
    }
    impl_->rpc_timeout = options.default_timeout;
    impl_->native_archive = std::move(native_archive);
    impl_->client = detail::make_sp_client(detail::load_neograph_proto_descriptor(), options);
}

GrpcCheckpointStore::~GrpcCheckpointStore() = default;

bool GrpcCheckpointStore::supports_write_fence() const {
    return impl_->ensure_write_fence_capability();
}

std::uint64_t GrpcCheckpointStore::raise_fence(
    const std::string& owner_scope,
    const std::string& run_id,
    std::uint64_t min_fence) {
    if (run_id.empty() || min_fence == 0) {
        throw std::invalid_argument(
            "raise_fence requires non-empty run_id and positive min_fence");
    }
    if (!impl_->ensure_write_fence_capability()) {
        throw neograph::graph::CheckpointException(
            "CheckpointStore does not support write fencing");
    }
    CheckpointWriteFence fence{owner_scope, run_id, min_fence};
    sp::grpc::GrpcMessage req;
    detail::set_message(req, 1u, make_write_fence(fence));
    detail::set_string(req, 2u, owner_scope);
    detail::set_string(req, 3u, run_id);
    detail::set_u64(req, 4u, min_fence);
    const auto resp = impl_->invoke_unary(
        "/neograph.v1.CheckpointService/RaiseCheckpointFence",
        req, "RaiseCheckpointFence", fence);
    if (!detail::get_bool(resp, 1u)) {
        throw std::runtime_error("RaiseCheckpointFence engine error: " +
                                 detail::get_string(resp, 2u));
    }
    const auto stored_fence = detail::get_u64(resp, 3u);
    if (stored_fence == 0) {
        throw std::runtime_error("RaiseCheckpointFence returned invalid stored_fence 0");
    }
    return stored_fence;
}

std::uint64_t GrpcCheckpointStore::load_fence(
    const std::string& owner_scope, const std::string& run_id) {
    if (run_id.empty()) {
        throw std::invalid_argument("load_fence requires non-empty run_id");
    }
    sp::grpc::GrpcMessage req;
    detail::set_string(req, 1u, owner_scope);
    detail::set_string(req, 2u, run_id);
    const auto resp = impl_->invoke_unary(
        "/neograph.v1.CheckpointService/LoadCheckpointFence", req, "LoadCheckpointFence");
    if (!detail::get_bool(resp, 1u)) return 0;
    return detail::get_u64(resp, 2u);
}

void GrpcCheckpointStore::save(const Checkpoint& cp) {
    save(cp, CheckpointWriteFence{});
}

void GrpcCheckpointStore::save(const Checkpoint& cp, const CheckpointWriteFence& write_fence) {
    const auto effective_fence = impl_->resolve_fenced_write_capability(write_fence);
    sp::grpc::GrpcMessage req;
    detail::set_message(req, 1u, make_blob(cp));
    if (effective_fence.active()) {
        detail::set_message(req, 2u, make_write_fence(effective_fence));
    }
    impl_->invoke_status(
        "/neograph.v1.CheckpointService/SaveCheckpoint", req, "SaveCheckpoint", effective_fence);
}

std::optional<Checkpoint> GrpcCheckpointStore::load_latest(const std::string& thread_id) {
    sp::grpc::GrpcMessage req;
    detail::set_string(req, 1u, thread_id);
    const auto resp = impl_->invoke_unary(
        "/neograph.v1.CheckpointService/LoadLatestCheckpoint", req, "LoadLatestCheckpoint");
    if (!detail::get_bool(resp, 1u)) return std::nullopt;
    const auto* blob = detail::get_message(resp, 2u);
    if (!blob) {
        throw std::runtime_error(
            "Malformed LoadLatestCheckpoint response from gRPC server: "
            "found=true without checkpoint payload");
    }
    return parse_blob(*blob);
}

std::optional<Checkpoint> GrpcCheckpointStore::load_by_id(const std::string& id) {
    sp::grpc::GrpcMessage req;
    detail::set_string(req, 1u, id);
    const auto resp = impl_->invoke_unary(
        "/neograph.v1.CheckpointService/LoadCheckpointById", req, "LoadCheckpointById");
    if (!detail::get_bool(resp, 1u)) return std::nullopt;
    const auto* blob = detail::get_message(resp, 2u);
    if (!blob) {
        throw std::runtime_error(
            "Malformed LoadCheckpointById response from gRPC server: "
            "found=true without checkpoint payload");
    }
    return parse_blob(*blob);
}

std::vector<Checkpoint> GrpcCheckpointStore::list(const std::string& thread_id, int limit) {
    sp::grpc::GrpcMessage req;
    detail::set_string(req, 1u, thread_id);
    detail::set_i32(req, 2u, limit);
    const auto resp = impl_->invoke_unary(
        "/neograph.v1.CheckpointService/ListCheckpoints", req, "ListCheckpoints");
    const auto blobs = detail::get_message_list(resp, 1u);
    std::vector<Checkpoint> out;
    out.reserve(blobs.size());
    for (const auto* blob : blobs) {
        if (blob) out.push_back(parse_blob(*blob));
    }
    return out;
}

void GrpcCheckpointStore::delete_thread(const std::string& thread_id) {
    delete_thread(thread_id, CheckpointWriteFence{});
}

void GrpcCheckpointStore::delete_thread(
    const std::string& thread_id, const CheckpointWriteFence& write_fence) {
    const auto effective_fence = impl_->resolve_fenced_write_capability(write_fence);
    sp::grpc::GrpcMessage req;
    detail::set_string(req, 1u, thread_id);
    if (effective_fence.active()) {
        detail::set_message(req, 2u, make_write_fence(effective_fence));
    }
    impl_->invoke_status(
        "/neograph.v1.CheckpointService/DeleteThreadCheckpoints",
        req, "DeleteThreadCheckpoints", effective_fence);
}

void GrpcCheckpointStore::put_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write) {
    put_writes(thread_id, parent_checkpoint_id, write, CheckpointWriteFence{});
}

void GrpcCheckpointStore::put_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write,
    const CheckpointWriteFence& write_fence) {
    const auto effective_fence = impl_->resolve_fenced_write_capability(write_fence);
    sp::grpc::GrpcMessage req;
    detail::set_string(req, 1u, thread_id);
    detail::set_string(req, 2u, parent_checkpoint_id);
    detail::set_message(req, 3u, make_pending_write(write));
    if (effective_fence.active()) {
        detail::set_message(req, 4u, make_write_fence(effective_fence));
    }
    impl_->invoke_status(
        "/neograph.v1.CheckpointService/PutCheckpointWrites",
        req, "PutCheckpointWrites", effective_fence);
}

std::vector<PendingWrite> GrpcCheckpointStore::get_writes(
    const std::string& thread_id, const std::string& parent_checkpoint_id) {
    sp::grpc::GrpcMessage req;
    detail::set_string(req, 1u, thread_id);
    detail::set_string(req, 2u, parent_checkpoint_id);
    const auto resp = impl_->invoke_unary(
        "/neograph.v1.CheckpointService/GetCheckpointWrites", req, "GetCheckpointWrites");
    const auto items = detail::get_message_list(resp, 1u);
    std::vector<PendingWrite> out;
    out.reserve(items.size());
    for (const auto* w : items) {
        if (w) out.push_back(parse_pending_write(*w));
    }
    return out;
}

void GrpcCheckpointStore::clear_writes(
    const std::string& thread_id, const std::string& parent_checkpoint_id) {
    clear_writes(thread_id, parent_checkpoint_id, CheckpointWriteFence{});
}

void GrpcCheckpointStore::clear_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const CheckpointWriteFence& write_fence) {
    const auto effective_fence = impl_->resolve_fenced_write_capability(write_fence);
    sp::grpc::GrpcMessage req;
    detail::set_string(req, 1u, thread_id);
    detail::set_string(req, 2u, parent_checkpoint_id);
    if (effective_fence.active()) {
        detail::set_message(req, 3u, make_write_fence(effective_fence));
    }
    impl_->invoke_status(
        "/neograph.v1.CheckpointService/ClearCheckpointWrites",
        req, "ClearCheckpointWrites", effective_fence);
}

void GrpcCheckpointStore::set_rpc_timeout(std::chrono::milliseconds timeout) {
    if (timeout <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("GrpcCheckpointStore RPC timeout must be positive");
    }
    std::lock_guard<std::mutex> lock(impl_->timeout_mu);
    impl_->rpc_timeout = timeout;
}

bool GrpcCheckpointStore::requires_managed_budget(const std::string& thread_id) {
    sp::grpc::GrpcMessage req;
    detail::set_string(req, 1u, thread_id);
    const auto resp = impl_->invoke_unary(
        "/neograph.v1.CheckpointService/RequiresManagedBudget", req, "RequiresManagedBudget");
    return detail::get_bool(resp, 1u);
}

std::shared_ptr<OwnedManagedBudgetLease> GrpcCheckpointStore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope& scope,
    const std::string& expected_checkpoint_id,
    const std::string& expected_checkpoint_commitment) {
    return acquire_managed_budget_lease(
        scope, expected_checkpoint_id, expected_checkpoint_commitment, CheckpointWriteFence{});
}

std::shared_ptr<OwnedManagedBudgetLease> GrpcCheckpointStore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope& scope,
    const std::string& expected_checkpoint_id,
    const std::string& expected_checkpoint_commitment,
    const CheckpointWriteFence& write_fence) {
    const auto effective_fence = impl_->resolve_fenced_write_capability(write_fence);
    if (impl_->native_archive && impl_->native_archive->owner_scope() != scope.owner_scope) {
        throw std::invalid_argument(
            "Remote managed-budget archive owner differs from original scope");
    }
    sp::grpc::GrpcMessage request;
    detail::set_message(request, 1u, make_scope(scope));
    detail::set_string(request, 2u, expected_checkpoint_id);
    detail::set_string(request, 3u, expected_checkpoint_commitment);
    if (effective_fence.active()) {
        detail::set_message(request, 4u, make_write_fence(effective_fence));
    }
    auto lease = impl_->invoke_lease_rpc(
        "/neograph.v1.CheckpointService/AcquireManagedBudgetLease",
        request, "AcquireManagedBudgetLease", effective_fence);
    if (!lease) {
        throw std::runtime_error("AcquireManagedBudgetLease returned no owned receipt");
    }
    const auto& actual = lease->scope();
    const auto storage_key = [](const ManagedBudgetLeaseScope& value) -> const std::string& {
        return value.storage_thread_id.empty() ? value.thread_id : value.storage_thread_id;
    };
    if (actual.owner_scope != scope.owner_scope || actual.thread_id != scope.thread_id ||
        storage_key(actual) != storage_key(scope) || actual.graph_identity != scope.graph_identity ||
        actual.original_ceiling != scope.original_ceiling ||
        actual.original_deadline_ticks != scope.original_deadline_ticks ||
        actual.deadline_clock_identity != scope.deadline_clock_identity ||
        lease->head_checkpoint_id() != expected_checkpoint_id ||
        lease->head_commitment() != expected_checkpoint_commitment) {
        throw std::runtime_error("AcquireManagedBudgetLease returned a different source or scope");
    }
    if (impl_->native_archive) {
        ManagedBudgetJournalAccess::bind_native_archive(lease, impl_->native_archive);
    }
    return lease;
}

ManagedBudgetEffectReceipt GrpcCheckpointStore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const std::string& effect_id,
    std::uint64_t exact_claim_amount,
    const std::string& prepared_request_digest) {
    return begin_managed_budget_effect(
        lease, effect_id, exact_claim_amount, prepared_request_digest, CheckpointWriteFence{});
}

ManagedBudgetEffectReceipt GrpcCheckpointStore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const std::string& effect_id,
    std::uint64_t exact_claim_amount,
    const std::string& prepared_request_digest,
    const CheckpointWriteFence& write_fence) {
    const auto effective_fence = impl_->resolve_fenced_write_capability(write_fence);
    if (!impl_->native_archive) {
        throw std::invalid_argument(
            "Remote managed-budget effects require actual client archive activation");
    }
    ManagedBudgetJournalAccess::bind_native_archive(lease, impl_->native_archive);
    sp::grpc::GrpcMessage request;
    detail::set_string(request, 1u, ManagedBudgetJournalAccess::lease_transport(lease).dump());
    detail::set_string(request, 2u, effect_id);
    detail::set_u64(request, 3u, exact_claim_amount);
    detail::set_string(request, 4u, prepared_request_digest);
    if (effective_fence.active()) {
        detail::set_message(request, 5u, make_write_fence(effective_fence));
    }
    const auto resp = impl_->invoke_unary(
        "/neograph.v1.CheckpointService/BeginManagedBudgetEffect",
        request, "BeginManagedBudgetEffect", effective_fence);
    auto effect = ManagedBudgetJournalAccess::effect_from_transport(
        detail::parse_journal_payload(detail::get_string(resp, 2u)));
    if (!effect.active() || effect.effect_id() != effect_id ||
        effect.claim_amount() != exact_claim_amount ||
        effect.request_digest() != prepared_request_digest) {
        throw std::runtime_error("BeginManagedBudgetEffect returned a different claim");
    }
    ManagedBudgetJournalAccess::refresh_transport(
        lease, detail::parse_journal_payload(detail::get_string(resp, 1u)));
    return effect;
}

void GrpcCheckpointStore::settle_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const ManagedBudgetEffectReceipt& effect,
    sp::runtime::Result genuine_outcome,
    const neograph::UsageAccumulator::AuthoritySnapshot& authority) {
    settle_managed_budget_effect(
        lease, effect, std::move(genuine_outcome), authority, CheckpointWriteFence{});
}

void GrpcCheckpointStore::settle_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const ManagedBudgetEffectReceipt& effect,
    sp::runtime::Result genuine_outcome,
    const neograph::UsageAccumulator::AuthoritySnapshot& authority,
    const CheckpointWriteFence& write_fence) {
    const auto effective_fence = impl_->resolve_fenced_write_capability(write_fence);
    if (!genuine_outcome || !impl_->native_archive) {
        throw std::invalid_argument(
            "Remote settlement requires owned SDK outcome and trusted NativeArchive");
    }
    const auto lease_claim = ManagedBudgetJournalAccess::lease_transport(lease);
    const auto effect_claim = ManagedBudgetJournalAccess::effect_transport(effect);
    const auto snapshot = detail::encode_authority(authority);
    const auto binding = detail::settlement_binding(lease_claim, effect_claim, snapshot);
    sp::grpc::GrpcMessage request;
    detail::set_string(request, 1u, lease_claim.dump());
    detail::set_string(request, 2u, effect_claim.dump());
    detail::set_string(
        request, 3u,
        neograph::provider_codec::encode_outcome(*genuine_outcome, impl_->native_archive, binding)
            .dump());
    detail::set_string(request, 4u, snapshot.dump());
    if (effective_fence.active()) {
        detail::set_message(request, 5u, make_write_fence(effective_fence));
    }
    const auto resp = impl_->invoke_unary(
        "/neograph.v1.CheckpointService/SettleManagedBudgetEffect",
        request, "SettleManagedBudgetEffect", effective_fence);
    ManagedBudgetJournalAccess::refresh_transport(
        lease, detail::parse_journal_payload(detail::get_string(resp, 1u)));
}

void GrpcCheckpointStore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint) {
    publish_managed_budget_checkpoint(lease, checkpoint, CheckpointWriteFence{});
}

void GrpcCheckpointStore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const Checkpoint& checkpoint,
    const CheckpointWriteFence& write_fence) {
    const auto effective_fence = impl_->resolve_fenced_write_capability(write_fence);
    detail::require_transportable_checkpoint(checkpoint);
    sp::grpc::GrpcMessage request;
    detail::set_string(request, 1u, ManagedBudgetJournalAccess::lease_transport(lease).dump());
    detail::set_message(request, 2u, make_blob(checkpoint));
    if (effective_fence.active()) {
        detail::set_message(request, 3u, make_write_fence(effective_fence));
    }
    const auto resp = impl_->invoke_unary(
        "/neograph.v1.CheckpointService/PublishManagedBudgetCheckpoint",
        request, "PublishManagedBudgetCheckpoint", effective_fence);
    ManagedBudgetJournalAccess::refresh_transport(
        lease, detail::parse_journal_payload(detail::get_string(resp, 1u)));
}

void GrpcCheckpointStore::release_managed_budget_lease(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease) {
    release_managed_budget_lease(lease, CheckpointWriteFence{});
}

void GrpcCheckpointStore::release_managed_budget_lease(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const CheckpointWriteFence& write_fence) {
    const auto effective_fence = impl_->resolve_fenced_write_capability(write_fence);
    sp::grpc::GrpcMessage request;
    detail::set_string(request, 1u, ManagedBudgetJournalAccess::lease_transport(lease).dump());
    if (effective_fence.active()) {
        detail::set_message(request, 2u, make_write_fence(effective_fence));
    }
    const auto resp = impl_->invoke_unary(
        "/neograph.v1.CheckpointService/ReleaseManagedBudgetLease",
        request, "ReleaseManagedBudgetLease", effective_fence);
    ManagedBudgetJournalAccess::refresh_transport(
        lease, detail::parse_journal_payload(detail::get_string(resp, 1u)));
}

}  // namespace neograph::grpc

#endif  // NEOGRAPH_HAVE_GRPC_CLIENT
