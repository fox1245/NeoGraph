// neograph::grpc CheckpointService server implementation.
//
// Client side (GrpcCheckpointStore, checkpoint_to_json, checkpoint_from_json)
// lives in neograph_grpc_client (src/grpc/grpc_checkpoint_client.cpp).
//
// Built only with -DNEOGRAPH_BUILD_GRPC=ON.

#ifdef NEOGRAPH_HAVE_GRPC

#include <neograph/grpc/grpc_checkpoint.h>
#include <neograph/json.h>

#include "neograph.grpc.pb.h"
#include "checkpoint_json_helpers.h"
#include "error_details.h"
#include "serve.h"
#include "../core/text_safety.h"

#include <grpcpp/grpcpp.h>
#include <grpcpp/server_builder.h>

#include <algorithm>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace neograph::grpc {

using neograph::graph::Checkpoint;
using neograph::graph::CheckpointStore;
using neograph::graph::CheckpointWriteFence;
using neograph::graph::CheckpointWriteFenceError;
using neograph::graph::PendingWrite;
namespace pb = neograph::v1;
using neograph::graph::ManagedBudgetLeaseScope;
using neograph::graph::detail::ManagedBudgetJournalAccess;

namespace {

void to_blob(const Checkpoint& cp, pb::CheckpointBlob* b) {
    b->set_id(cp.id);
    b->set_thread_id(cp.thread_id);
    b->set_checkpoint_json(checkpoint_to_json(cp));
}

Checkpoint from_blob(const pb::CheckpointBlob& b) {
    return checkpoint_from_json(b.checkpoint_json());
}

void to_write_fence(const CheckpointWriteFence& wf, pb::WriteFenceProto* out) {
    wf.validate();
    if (!wf.active()) return;
    out->set_owner_scope(wf.owner_scope);
    out->set_run_id(wf.run_id);
    out->set_fence(wf.fence);
}

CheckpointWriteFence from_write_fence(
    bool has_wf, const pb::WriteFenceProto& proto, bool require_fence = false) {
    if (!has_wf) {
        if (require_fence) {
            throw std::invalid_argument(
                "write_fence is required by fencing CheckpointService");
        }
        return CheckpointWriteFence{};
    }
    CheckpointWriteFence wf{proto.owner_scope(), proto.run_id(), proto.fence()};
    wf.validate();
    if (!wf.active() && require_fence) {
        throw std::invalid_argument(
            "write_fence requires non-empty run_id and positive fence");
    }
    return wf;
}

void to_pending_write(const PendingWrite& pw, pb::PendingWriteProto* out) {
    if (pw.native_result)
        throw std::invalid_argument("Native pending writes require explicit archive serialization");
    out->set_task_id(pw.task_id);
    out->set_task_path(pw.task_path);
    out->set_node_name(pw.node_name);
    out->set_writes_json(pw.writes.dump());
    out->set_command_json(pw.command.dump());
    out->set_sends_json(pw.sends.dump());
    out->set_step(pw.step);
    out->set_timestamp(pw.timestamp);
}

PendingWrite from_pending_write(const pb::PendingWriteProto& proto) {
    PendingWrite pw;
    pw.task_id = proto.task_id();
    pw.task_path = proto.task_path();
    pw.node_name = proto.node_name();
    pw.writes = neograph::json::parse(proto.writes_json().empty() ? "null" : proto.writes_json());
    pw.command = neograph::json::parse(proto.command_json().empty() ? "null" : proto.command_json());
    pw.sends = neograph::json::parse(proto.sends_json().empty() ? "null" : proto.sends_json());
    pw.step = proto.step();
    pw.timestamp = proto.timestamp();
    return pw;
}

::grpc::Status fence_refusal_status(const CheckpointWriteFenceError& err) {
    detail::ErrorInfo info;
    info.reason = "CHECKPOINT_WRITE_FENCE_STALE";
    info.domain = std::string(detail::kErrorDomain);
    info.metadata["code"] = std::string(CheckpointWriteFenceError::kErrorCode);
    info.metadata["owner_scope"] = err.refusal().owner_scope;
    info.metadata["run_id"] = err.refusal().run_id;
    info.metadata["writer_fence"] =
        std::to_string(static_cast<unsigned long long>(err.refusal().writer_fence));
    info.metadata["stored_fence"] =
        std::to_string(static_cast<unsigned long long>(err.refusal().stored_fence));
    return ::grpc::Status(
        ::grpc::StatusCode::FAILED_PRECONDITION,
        err.what(),
        detail::status_details(::grpc::StatusCode::FAILED_PRECONDITION, err.what(), info));
}

ManagedBudgetLeaseScope from_scope(const pb::ManagedBudgetLeaseScope& value) {
    ManagedBudgetLeaseScope scope;
    scope.owner_scope = value.owner_scope();
    scope.thread_id = value.thread_id();
    scope.storage_thread_id = value.storage_thread_id();
    scope.graph_identity = value.graph_identity();
    scope.original_ceiling = value.original_ceiling();
    if (value.has_original_deadline())
        scope.original_deadline_ticks = value.original_deadline_ticks();
    else if (value.original_deadline_ticks() != 0)
        throw std::invalid_argument("Managed-budget deadline lacks presence");
    scope.deadline_clock_identity = value.deadline_clock_identity();
    return scope;
}

template<class Operation>
::grpc::Status journal_status(Operation&& operation) {
    try {
        operation();
        return ::grpc::Status::OK;
    } catch (const CheckpointWriteFenceError& err) {
        return fence_refusal_status(err);
    } catch (const std::invalid_argument& error) {
        return ::grpc::Status(::grpc::StatusCode::FAILED_PRECONDITION, error.what());
    } catch (...) {
        // Backend exception text never crosses the wire.
        return ::grpc::Status(::grpc::StatusCode::INTERNAL, "Managed-budget backend failure");
    }
}

// The members checkpoint_to_json writes. channel_values and metadata hold
// free JSON and are kept as they are; anything else at the top level would
// be lost, because the backend stores a Checkpoint, not the JSON.
constexpr std::string_view kCheckpointMembers[] = {
    "id", "thread_id", "channel_values", "channel_versions", "parent_id",
    "current_node", "next_nodes", "interrupt_phase", "barrier_state",
    "metadata", "step", "timestamp", "schema_version"};

// Why this server cannot store `checkpoint_json` whole (a member it does not
// know, a layout newer than its own), or nothing when it can. A record it
// cannot parse is left to checkpoint_from_json.
std::optional<std::string> unstorable(const std::string& checkpoint_json) {
    neograph::json record;
    try {
        record = neograph::json::parse(checkpoint_json.empty() ? "{}" : checkpoint_json);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!record.is_object()) return std::nullopt;
    for (const auto& [key, value] : record.items()) {
        (void)value;
        if (std::find(std::begin(kCheckpointMembers), std::end(kCheckpointMembers), key) ==
            std::end(kCheckpointMembers))
            return "checkpoint_json member '" +
                   neograph::detail::sanitize_untrusted_text(key, 64) +
                   "' is not one this server stores";
    }
    if (record.contains("schema_version") && record["schema_version"].is_number_integer()) {
        const auto version = record["schema_version"].get<std::int64_t>();
        if (version > static_cast<std::int64_t>(neograph::graph::CHECKPOINT_SCHEMA_VERSION))
            return "checkpoint schema_version " + std::to_string(version) +
                   " is newer than this server's " +
                   std::to_string(neograph::graph::CHECKPOINT_SCHEMA_VERSION);
    }
    return std::nullopt;
}

::grpc::Status invalid_request(std::string message) {
    return detail::request_failure(::grpc::StatusCode::INVALID_ARGUMENT, "NG.InvalidRequest",
                                   std::move(message))
        .status();
}

::grpc::Status backend_failure() {
    return detail::request_failure(::grpc::StatusCode::UNAVAILABLE, "NG.BackendUnavailable",
                                   "checkpoint backend failed")
        .status();
}

}  // namespace

// ── Server: CheckpointServiceImpl ────────────────────────────────────

namespace {

class CheckpointServiceImpl final : public pb::CheckpointService::Service {
public:
    CheckpointServiceImpl(std::shared_ptr<CheckpointStore> backend,
                          std::shared_ptr<sp::NativeArchive> native_archive)
        : backend_(std::move(backend)), native_archive_(std::move(native_archive)) {
        if (!backend_)
            throw std::invalid_argument("CheckpointService requires a real backend");
    }

    ::grpc::Status GetCheckpointCapabilities(
            ::grpc::ServerContext*,
            const pb::CheckpointCapabilitiesRequest*,
            pb::CheckpointCapabilitiesResponse* resp) override {
        try {
            resp->set_supports_write_fence(backend_->supports_write_fence());
            return ::grpc::Status::OK;
        } catch (...) {
            return backend_failure();
        }
    }

    ::grpc::Status RaiseCheckpointFence(
            ::grpc::ServerContext*,
            const pb::RaiseCheckpointFenceRequest* req,
            pb::RaiseCheckpointFenceResponse* resp) override {
        CheckpointWriteFence wf;
        if (req->has_write_fence()) {
            try {
                wf = from_write_fence(true, req->write_fence(), true);
            } catch (const std::invalid_argument& e) {
                return invalid_request(e.what());
            }
        } else {
            if (req->run_id().empty() || req->new_fence() == 0) {
                return invalid_request(
                    "RaiseCheckpointFence requires non-empty run_id and positive new_fence");
            }
            wf.owner_scope = req->owner_scope();
            wf.run_id = req->run_id();
            wf.fence = req->new_fence();
        }
        try {
            const auto stored = backend_->raise_fence(wf.owner_scope, wf.run_id, wf.fence);
            resp->set_ok(true);
            resp->set_stored_fence(stored);
            return ::grpc::Status::OK;
        } catch (const CheckpointWriteFenceError& err) {
            return fence_refusal_status(err);
        } catch (const std::invalid_argument& err) {
            return invalid_request(err.what());
        } catch (...) {
            return backend_failure();
        }
    }

    ::grpc::Status LoadCheckpointFence(
            ::grpc::ServerContext*,
            const pb::LoadCheckpointFenceRequest* req,
            pb::LoadCheckpointFenceResponse* resp) override {
        if (req->run_id().empty())
            return invalid_request("LoadCheckpointFence requires run_id");
        try {
            const auto f = backend_->load_fence(req->owner_scope(), req->run_id());
            if (f > 0) {
                resp->set_found(true);
                resp->set_fence(f);
            } else {
                resp->set_found(false);
                resp->set_fence(0);
            }
            return ::grpc::Status::OK;
        } catch (const std::invalid_argument& err) {
            return invalid_request(err.what());
        } catch (...) {
            return backend_failure();
        }
    }

    ::grpc::Status SaveCheckpoint(
            ::grpc::ServerContext*,
            const pb::SaveCheckpointRequest* req,
            pb::StatusResponse* resp) override {
        // A malformed record is INVALID_ARGUMENT; a backend failure is a
        // status too, never an OK response (reference, "Protocol failure
        // mapping"). No backend exception text crosses the wire.
        if (!req->has_checkpoint())
            return invalid_request("SaveCheckpoint requires a checkpoint");
        if (auto reason = unstorable(req->checkpoint().checkpoint_json()))
            return invalid_request(std::move(*reason));
        Checkpoint checkpoint;
        try {
            checkpoint = checkpoint_from_json(req->checkpoint().checkpoint_json());
        } catch (const std::exception&) {
            return invalid_request("checkpoint_json is not a valid checkpoint");
        }
        if (checkpoint.id.empty() || checkpoint.thread_id.empty())
            return invalid_request("checkpoint requires an id and a thread_id");
        if (req->checkpoint().id() != checkpoint.id ||
            req->checkpoint().thread_id() != checkpoint.thread_id)
            return invalid_request("indexed id and thread_id must equal the checkpoint's");
        CheckpointWriteFence wf;
        try {
            wf = from_write_fence(
                req->has_write_fence(), req->write_fence(), backend_->supports_write_fence());
        } catch (const std::invalid_argument& e) {
            return invalid_request(e.what());
        } catch (...) {
            return backend_failure();
        }
        try {
            backend_->save(checkpoint, wf);
            resp->set_ok(true);
            return ::grpc::Status::OK;
        } catch (const CheckpointWriteFenceError& err) {
            return fence_refusal_status(err);
        } catch (...) {
            return backend_failure();
        }
    }

    ::grpc::Status LoadLatestCheckpoint(
            ::grpc::ServerContext*,
            const pb::LoadLatestRequest* req,
            pb::CheckpointResponse* resp) override {
        // A backend outage is a status, not "no checkpoint": a resumed run
        // must not silently start over.
        try {
            auto cp = backend_->load_latest(req->thread_id());
            if (cp) { resp->set_found(true);
                      to_blob(*cp, resp->mutable_checkpoint()); }
            else      resp->set_found(false);
        } catch (...) { return backend_failure(); }
        return ::grpc::Status::OK;
    }

    ::grpc::Status LoadCheckpointById(
            ::grpc::ServerContext*,
            const pb::LoadByIdRequest* req,
            pb::CheckpointResponse* resp) override {
        try {
            auto cp = backend_->load_by_id(req->id());
            if (cp) { resp->set_found(true);
                      to_blob(*cp, resp->mutable_checkpoint()); }
            else      resp->set_found(false);
        } catch (...) { return backend_failure(); }
        return ::grpc::Status::OK;
    }

    ::grpc::Status ListCheckpoints(
            ::grpc::ServerContext*,
            const pb::ListCheckpointsRequest* req,
            pb::ListCheckpointsResponse* resp) override {
        try {
            int limit = req->limit() > 0 ? req->limit() : 100;
            for (const auto& cp : backend_->list(req->thread_id(), limit))
                to_blob(cp, resp->add_checkpoints());
        } catch (...) { return backend_failure(); }
        return ::grpc::Status::OK;
    }

    ::grpc::Status DeleteThreadCheckpoints(
            ::grpc::ServerContext*,
            const pb::DeleteThreadRequest* req,
            pb::StatusResponse* resp) override {
        CheckpointWriteFence wf;
        try {
            wf = from_write_fence(
                req->has_write_fence(), req->write_fence(), backend_->supports_write_fence());
        } catch (const std::invalid_argument& e) {
            return invalid_request(e.what());
        } catch (...) {
            return backend_failure();
        }
        try {
            backend_->delete_thread(req->thread_id(), wf);
            resp->set_ok(true);
        } catch (const CheckpointWriteFenceError& err) {
            return fence_refusal_status(err);
        } catch (...) {
            return backend_failure();
        }
        return ::grpc::Status::OK;
    }

    ::grpc::Status PutCheckpointWrites(
            ::grpc::ServerContext*,
            const pb::PutCheckpointWritesRequest* req,
            pb::StatusResponse* resp) override {
        if (!req->has_write())
            return invalid_request("PutCheckpointWrites requires write");
        CheckpointWriteFence wf;
        PendingWrite pw;
        try {
            pw = from_pending_write(req->write());
            wf = from_write_fence(
                req->has_write_fence(), req->write_fence(), backend_->supports_write_fence());
        } catch (const std::invalid_argument& e) {
            return invalid_request(e.what());
        } catch (const neograph::json::exception& e) {
            return invalid_request(e.what());
        } catch (...) {
            return backend_failure();
        }
        try {
            backend_->put_writes(req->thread_id(), req->parent_checkpoint_id(), pw, wf);
            resp->set_ok(true);
            return ::grpc::Status::OK;
        } catch (const CheckpointWriteFenceError& err) {
            return fence_refusal_status(err);
        } catch (...) {
            return backend_failure();
        }
    }

    ::grpc::Status GetCheckpointWrites(
            ::grpc::ServerContext*,
            const pb::GetCheckpointWritesRequest* req,
            pb::GetCheckpointWritesResponse* resp) override {
        try {
            for (const auto& pw : backend_->get_writes(req->thread_id(), req->parent_checkpoint_id()))
                to_pending_write(pw, resp->add_writes());
            return ::grpc::Status::OK;
        } catch (...) {
            return backend_failure();
        }
    }

    ::grpc::Status ClearCheckpointWrites(
            ::grpc::ServerContext*,
            const pb::ClearCheckpointWritesRequest* req,
            pb::StatusResponse* resp) override {
        CheckpointWriteFence wf;
        try {
            wf = from_write_fence(
                req->has_write_fence(), req->write_fence(), backend_->supports_write_fence());
        } catch (const std::invalid_argument& e) {
            return invalid_request(e.what());
        } catch (...) {
            return backend_failure();
        }
        try {
            backend_->clear_writes(req->thread_id(), req->parent_checkpoint_id(), wf);
            resp->set_ok(true);
            return ::grpc::Status::OK;
        } catch (const CheckpointWriteFenceError& err) {
            return fence_refusal_status(err);
        } catch (...) {
            return backend_failure();
        }
    }

    ::grpc::Status RequiresManagedBudget(
            ::grpc::ServerContext*,
            const pb::RequiresManagedBudgetRequest* req,
            pb::RequiresManagedBudgetResponse* resp) override {
        try {
            resp->set_required(backend_->requires_managed_budget(req->thread_id()));
            return ::grpc::Status::OK;
        } catch (...) {
            return backend_failure();
        }
    }

    ::grpc::Status AcquireManagedBudgetLease(
        ::grpc::ServerContext*, const pb::AcquireManagedBudgetLeaseRequest* request,
        pb::ManagedBudgetLeaseResponse* response) override {
        CheckpointWriteFence wf;
        try {
            wf = from_write_fence(
                request->has_write_fence(), request->write_fence(), backend_->supports_write_fence());
        } catch (const std::invalid_argument& e) {
            return invalid_request(e.what());
        } catch (...) {
            return backend_failure();
        }
        return journal_status([&] {
            if (!request->has_scope())
                throw std::invalid_argument("Managed-budget acquire lacks scope");
            auto scope = from_scope(request->scope());
            if (native_archive_ && native_archive_->owner_scope() != scope.owner_scope)
                throw std::invalid_argument("Managed-budget server archive owner differs from original scope");
            auto lease = backend_->acquire_managed_budget_lease(
                scope, request->expected_checkpoint_id(),
                request->expected_checkpoint_commitment(), wf);
            if (!lease)
                throw std::runtime_error("Managed-budget backend returned no owned lease");
            if (native_archive_)
                ManagedBudgetJournalAccess::bind_native_archive(lease, native_archive_);
            response->set_lease_json(ManagedBudgetJournalAccess::lease_transport(lease).dump());
        });
    }

    ::grpc::Status BeginManagedBudgetEffect(
        ::grpc::ServerContext*, const pb::BeginManagedBudgetEffectRequest* request,
        pb::ManagedBudgetEffectResponse* response) override {
        CheckpointWriteFence wf;
        try {
            wf = from_write_fence(
                request->has_write_fence(), request->write_fence(), backend_->supports_write_fence());
        } catch (const std::invalid_argument& e) {
            return invalid_request(e.what());
        } catch (...) {
            return backend_failure();
        }
        return journal_status([&] {
            auto lease = ManagedBudgetJournalAccess::lease_from_transport(
                detail::parse_journal_payload(request->lease_json()));
            if (!native_archive_)
                throw std::invalid_argument("Remote managed-budget effects require actual server archive activation");
            ManagedBudgetJournalAccess::bind_native_archive(lease, native_archive_);
            auto effect = backend_->begin_managed_budget_effect(
                lease, request->effect_id(), request->exact_claim_amount(),
                request->prepared_request_digest(), wf);
            response->set_effect_json(ManagedBudgetJournalAccess::effect_transport(effect).dump());
            response->set_lease_json(ManagedBudgetJournalAccess::lease_transport(lease).dump());
        });
    }

    ::grpc::Status SettleManagedBudgetEffect(
        ::grpc::ServerContext*, const pb::SettleManagedBudgetEffectRequest* request,
        pb::ManagedBudgetLeaseResponse* response) override {
        CheckpointWriteFence wf;
        try {
            wf = from_write_fence(
                request->has_write_fence(), request->write_fence(), backend_->supports_write_fence());
        } catch (const std::invalid_argument& e) {
            return invalid_request(e.what());
        } catch (...) {
            return backend_failure();
        }
        return journal_status([&] {
            const auto lease_claim = detail::parse_journal_payload(request->lease_json());
            const auto effect_claim = detail::parse_journal_payload(request->effect_json());
            const auto snapshot = detail::parse_journal_payload(request->authority_json());
            auto lease = ManagedBudgetJournalAccess::lease_from_transport(lease_claim);
            auto effect = ManagedBudgetJournalAccess::effect_from_transport(effect_claim);
            auto outcome = detail::authenticated_outcome(
                detail::parse_journal_payload(request->outcome_json()), native_archive_,
                detail::settlement_binding(lease_claim, effect_claim, snapshot));
            ManagedBudgetJournalAccess::bind_native_archive(lease, native_archive_);
            const auto authority = detail::decode_authority(snapshot);
            backend_->settle_managed_budget_effect(lease, effect, std::move(outcome), authority, wf);
            response->set_lease_json(ManagedBudgetJournalAccess::lease_transport(lease).dump());
        });
    }

    ::grpc::Status PublishManagedBudgetCheckpoint(
        ::grpc::ServerContext*, const pb::PublishManagedBudgetCheckpointRequest* request,
        pb::ManagedBudgetLeaseResponse* response) override {
        CheckpointWriteFence wf;
        try {
            wf = from_write_fence(
                request->has_write_fence(), request->write_fence(), backend_->supports_write_fence());
        } catch (const std::invalid_argument& e) {
            return invalid_request(e.what());
        } catch (...) {
            return backend_failure();
        }
        return journal_status([&] {
            auto lease = ManagedBudgetJournalAccess::lease_from_transport(
                detail::parse_journal_payload(request->lease_json()));
            if (!request->has_checkpoint())
                throw std::invalid_argument("Managed-budget publication lacks checkpoint");
            if (auto reason = unstorable(request->checkpoint().checkpoint_json()))
                throw std::invalid_argument(*reason);
            auto checkpoint = from_blob(request->checkpoint());
            if (checkpoint.id != request->checkpoint().id() ||
                checkpoint.thread_id != request->checkpoint().thread_id())
                throw std::invalid_argument("Managed-budget checkpoint indexed identity mismatch");
            detail::require_transportable_checkpoint(checkpoint);
            backend_->publish_managed_budget_checkpoint(lease, checkpoint, wf);
            response->set_lease_json(ManagedBudgetJournalAccess::lease_transport(lease).dump());
        });
    }

    ::grpc::Status ReleaseManagedBudgetLease(
        ::grpc::ServerContext*, const pb::ReleaseManagedBudgetLeaseRequest* request,
        pb::ManagedBudgetLeaseResponse* response) override {
        CheckpointWriteFence wf;
        try {
            wf = from_write_fence(
                request->has_write_fence(), request->write_fence(), backend_->supports_write_fence());
        } catch (const std::invalid_argument& e) {
            return invalid_request(e.what());
        } catch (...) {
            return backend_failure();
        }
        return journal_status([&] {
            auto lease = ManagedBudgetJournalAccess::lease_from_transport(
                detail::parse_journal_payload(request->lease_json()));
            backend_->release_managed_budget_lease(lease, wf);
            response->set_lease_json(ManagedBudgetJournalAccess::lease_transport(lease).dump());
        });
    }

private:
    std::shared_ptr<CheckpointStore> backend_;
    std::shared_ptr<sp::NativeArchive> native_archive_;
};

}  // namespace

std::unique_ptr<::grpc::Service> make_checkpoint_service(
    std::shared_ptr<CheckpointStore> backend, std::shared_ptr<sp::NativeArchive> native_archive) {
    return std::make_unique<CheckpointServiceImpl>(std::move(backend), std::move(native_archive));
}

void run_checkpoint_server(const std::string& address,
                           std::shared_ptr<CheckpointStore> backend) {
    run_checkpoint_server(address, std::move(backend), {});
}

void run_checkpoint_server(const std::string& address,
                           std::shared_ptr<CheckpointStore> backend,
                           std::shared_ptr<sp::NativeArchive> native_archive) {
    run_checkpoint_server(address, std::move(backend), std::move(native_archive),
                          ServeOptions{});
}

void run_checkpoint_server(const std::string& address,
                           std::shared_ptr<CheckpointStore> backend,
                           std::shared_ptr<sp::NativeArchive> native_archive,
                           const ServeOptions& options) {
    CheckpointServiceImpl svc(std::move(backend), std::move(native_archive));
    detail::serve(address, svc, pb::CheckpointService::service_full_name(), options,
                  "CheckpointService");
}

}  // namespace neograph::grpc

#endif  // NEOGRAPH_HAVE_GRPC
