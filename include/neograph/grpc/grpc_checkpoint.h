// neograph::grpc — remote CheckpointStore over gRPC.
//
// Two halves, both built on neograph::graph::CheckpointStore:
//
//   * GrpcCheckpointStore  — a CheckpointStore the engine SETS; every
//     save/load round-trips to a remote gRPC CheckpointService instead
//     of a local DB. Backed by SchemaProvider::grpc (neograph::grpc_client),
//     which requires no libgrpc++ / libprotobuf dependency.
//   * CheckpointServiceImpl + run_checkpoint_server — the SERVER side:
//     wraps any real CheckpointStore (InMemory/Sqlite/Postgres) and
//     exposes it over gRPC (requires -DNEOGRAPH_BUILD_GRPC=ON / libgrpc++).
//
// Client declarations are available whenever NEOGRAPH_HAVE_GRPC_CLIENT or
// NEOGRAPH_HAVE_GRPC is defined; server declarations remain behind
// NEOGRAPH_HAVE_GRPC.

#pragma once

#if defined(NEOGRAPH_HAVE_GRPC_CLIENT) || defined(NEOGRAPH_HAVE_GRPC)

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <neograph/api.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/grpc/client_options.h>

#ifdef NEOGRAPH_HAVE_GRPC
// ::grpc::Service, complete for the destructor of the returned unique_ptr.
#if __has_include(<grpcpp/impl/service_type.h>)
#include <grpcpp/impl/service_type.h>
#else
#include <grpcpp/impl/codegen/service_type.h>
#endif

#include <neograph/grpc/serve_options.h>
#endif  // NEOGRAPH_HAVE_GRPC

namespace neograph::grpc {

// ── Client side ──────────────────────────────────────────────────────
//
// Set this on the engine just like SqliteCheckpointStore:
//   auto store = std::make_shared<neograph::grpc::GrpcCheckpointStore>(
//       "checkpoint-host:50071");
//   auto engine = GraphEngine::compile(def, ctx, store);
//
// Every checkpoint then save/loads over gRPC. The sync checkpoint
// operations, managed-budget denial query, and owned journal operations are
// overridden; async peers inherit the base facade (run_sync over the sync
// impl).
class NEOGRAPH_GRPC_CLIENT_API GrpcCheckpointStore : public neograph::graph::CheckpointStore {
public:
    /// target e.g. "localhost:50071" / "127.0.0.1:50071" (h2c on loopback) or
    /// "cp-host:443" / "https://cp-host:443" (TLS on remote hosts).
    explicit GrpcCheckpointStore(const std::string& target);
    /// Settlement requires actual shared trusted archive custody reachable
    /// from both endpoints. Portable outcome JSON cannot authorize a refund.
    GrpcCheckpointStore(const std::string& target,
                        std::shared_ptr<sp::NativeArchive> native_archive);
    /// Full client configuration (TLS CA file, GrpcWeb mode, timeouts, metadata).
    explicit GrpcCheckpointStore(GrpcClientOptions options,
                                 std::shared_ptr<sp::NativeArchive> native_archive = {});
    ~GrpcCheckpointStore() override;

    GrpcCheckpointStore(const GrpcCheckpointStore&) = delete;
    GrpcCheckpointStore& operator=(const GrpcCheckpointStore&) = delete;

    /// Every RPC's deadline (30 s by default), so a stalled server cannot hold
    /// a run. Throws std::invalid_argument for a non-positive value.
    void set_rpc_timeout(std::chrono::milliseconds timeout);

    bool supports_write_fence() const override;
    std::uint64_t raise_fence(const std::string& owner_scope,
                              const std::string& run_id,
                              std::uint64_t min_fence) override;
    std::uint64_t load_fence(
        const std::string& owner_scope, const std::string& run_id) override;

    void save(const neograph::graph::Checkpoint& cp) override;
    void save(const neograph::graph::Checkpoint& cp,
              const neograph::graph::CheckpointWriteFence& write_fence) override;
    std::optional<neograph::graph::Checkpoint>
        load_latest(const std::string& thread_id) override;
    std::optional<neograph::graph::Checkpoint>
        load_by_id(const std::string& id) override;
    std::vector<neograph::graph::Checkpoint>
        list(const std::string& thread_id, int limit = 100) override;
    void delete_thread(const std::string& thread_id) override;
    void delete_thread(const std::string& thread_id,
                       const neograph::graph::CheckpointWriteFence& write_fence) override;
    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const neograph::graph::PendingWrite& write) override;
    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const neograph::graph::PendingWrite& write,
                    const neograph::graph::CheckpointWriteFence& write_fence) override;
    std::vector<neograph::graph::PendingWrite> get_writes(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id) override;
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id) override;
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id,
                      const neograph::graph::CheckpointWriteFence& write_fence) override;
    bool requires_managed_budget(const std::string& thread_id) override;
    std::shared_ptr<neograph::graph::OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const neograph::graph::ManagedBudgetLeaseScope& scope,
        const std::string& expected_checkpoint_id,
        const std::string& expected_checkpoint_commitment) override;
    std::shared_ptr<neograph::graph::OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const neograph::graph::ManagedBudgetLeaseScope& scope,
        const std::string& expected_checkpoint_id,
        const std::string& expected_checkpoint_commitment,
        const neograph::graph::CheckpointWriteFence& write_fence) override;
    neograph::graph::ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<neograph::graph::OwnedManagedBudgetLease>& lease,
        const std::string& effect_id, std::uint64_t exact_claim_amount,
        const std::string& prepared_request_digest) override;
    neograph::graph::ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<neograph::graph::OwnedManagedBudgetLease>& lease,
        const std::string& effect_id, std::uint64_t exact_claim_amount,
        const std::string& prepared_request_digest,
        const neograph::graph::CheckpointWriteFence& write_fence) override;
    void settle_managed_budget_effect(
        const std::shared_ptr<neograph::graph::OwnedManagedBudgetLease>& lease,
        const neograph::graph::ManagedBudgetEffectReceipt& effect,
        sp::runtime::Result genuine_outcome,
        const neograph::UsageAccumulator::AuthoritySnapshot& authority) override;
    void settle_managed_budget_effect(
        const std::shared_ptr<neograph::graph::OwnedManagedBudgetLease>& lease,
        const neograph::graph::ManagedBudgetEffectReceipt& effect,
        sp::runtime::Result genuine_outcome,
        const neograph::UsageAccumulator::AuthoritySnapshot& authority,
        const neograph::graph::CheckpointWriteFence& write_fence) override;
    void publish_managed_budget_checkpoint(
        const std::shared_ptr<neograph::graph::OwnedManagedBudgetLease>& lease,
        const neograph::graph::Checkpoint& checkpoint) override;
    void publish_managed_budget_checkpoint(
        const std::shared_ptr<neograph::graph::OwnedManagedBudgetLease>& lease,
        const neograph::graph::Checkpoint& checkpoint,
        const neograph::graph::CheckpointWriteFence& write_fence) override;
    void release_managed_budget_lease(
        const std::shared_ptr<neograph::graph::OwnedManagedBudgetLease>& lease) override;
    void release_managed_budget_lease(
        const std::shared_ptr<neograph::graph::OwnedManagedBudgetLease>& lease,
        const neograph::graph::CheckpointWriteFence& write_fence) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#ifdef NEOGRAPH_HAVE_GRPC
// ── Server side ──────────────────────────────────────────────────────
//
// Build + run a blocking gRPC CheckpointService backed by `backend`
// (e.g. a SqliteCheckpointStore) on `address` ("127.0.0.1:50071"), until
// the process is signalled. Insecure credentials, and on an address other
// than loopback one warning on stderr — pass TLS or mTLS credentials in the
// ServeOptions overload below, or front it with your own ServerBuilder.
NEOGRAPH_API void run_checkpoint_server(
    const std::string& address,
    std::shared_ptr<neograph::graph::CheckpointStore> backend);
/// The CheckpointService as a generated service base, for an embedder's own
/// grpc::ServerBuilder (auth, more services, ports). A backend failure is a non-OK
/// status (UNAVAILABLE), never "no checkpoint" or an empty list; a malformed
/// SaveCheckpoint is INVALID_ARGUMENT. No backend exception text crosses the
/// wire.
NEOGRAPH_API std::unique_ptr<::grpc::Service> make_checkpoint_service(
    std::shared_ptr<neograph::graph::CheckpointStore> backend,
    std::shared_ptr<sp::NativeArchive> native_archive = {});
/// This overload resolves settlement references using real trusted native
/// custody shared with clients. Missing/unverifiable custody fails closed.
NEOGRAPH_API void run_checkpoint_server(
    const std::string& address,
    std::shared_ptr<neograph::graph::CheckpointStore> backend,
    std::shared_ptr<sp::NativeArchive> native_archive);
/// The same, until `options.stop` is requested, with the credentials and the
/// message size limits of `options` (see ServeOptions). Every built-in server
/// also answers the standard health service.
NEOGRAPH_API void run_checkpoint_server(
    const std::string& address,
    std::shared_ptr<neograph::graph::CheckpointStore> backend,
    std::shared_ptr<sp::NativeArchive> native_archive,
    const ServeOptions& options);
#endif  // NEOGRAPH_HAVE_GRPC

// ── Serialization (exposed for tests / payload-size measurement) ─────
//
// Full Checkpoint ⇄ JSON. Handles the fields a flat field-per-column
// mapping cannot: next_nodes (vector), interrupt_phase (enum via to_string /
// parse_checkpoint_phase), barrier_state (nested map), schema_version.
NEOGRAPH_GRPC_CLIENT_API std::string checkpoint_to_json(
    const neograph::graph::Checkpoint& cp);
NEOGRAPH_GRPC_CLIENT_API neograph::graph::Checkpoint checkpoint_from_json(
    const std::string& s);

}  // namespace neograph::grpc

#endif  // NEOGRAPH_HAVE_GRPC_CLIENT || NEOGRAPH_HAVE_GRPC
