#pragma once

// Internal; not installed. Trusted coordinator/store delta save protocol ([8.O-K1]).
//
// Direct callers of CheckpointStore::save / commit_step may save a child checkpoint
// whose channel versions match its parent while carrying different values (#604).
// This internal protocol lets CheckpointCoordinator transmit verified parent lineage
// and unchanged-channel sets produced from GraphState mutations ONLY after receiving
// a store-issued parent token, allowing InMemoryCheckpointStore,
// SqliteCheckpointStore, and PostgresCheckpointStore to skip unchanged channel
// blobs and redundant serialization without altering direct-store semantics.

#include <neograph/api.h>
#include <neograph/graph/checkpoint.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <unordered_set>
#include <utility>

namespace neograph::graph::detail {

struct CheckpointSaveDelta {
    std::string                     parent_id;
    std::uint64_t                   parent_token = 0;
    std::unordered_set<std::string> inherited_channels;
};

struct CheckpointIdentityMetadata {
    std::string   thread_id;
    std::string   id;
    std::uint32_t schema_version = 0;
};

// Internal; not installed. Wraps transient storage exceptions raised by a
// fenced checkpoint store write so callers can leave runs recoverable.
class NEOGRAPH_API CheckpointWriteStoreError final : public std::runtime_error {
public:
    explicit CheckpointWriteStoreError(const std::string& message)
        : std::runtime_error(message) {}
    ~CheckpointWriteStoreError() noexcept override;
};

[[noreturn]] void rethrow_as_checkpoint_write_store_error_if_transient(const CheckpointStore* store);

struct NEOGRAPH_API CheckpointDeltaOps {
    std::pair<std::optional<Checkpoint>, std::uint64_t> (*load_latest)(
        CheckpointStore& store, const std::string& thread_id) = nullptr;
    std::pair<std::optional<Checkpoint>, std::uint64_t> (*load_by_id)(
        CheckpointStore& store, const std::string& id) = nullptr;
    asio::awaitable<std::pair<std::optional<Checkpoint>, std::uint64_t>> (*load_latest_async)(
        std::shared_ptr<CheckpointStore> store, std::string thread_id) = nullptr;
    asio::awaitable<std::pair<std::optional<Checkpoint>, std::uint64_t>> (*load_by_id_async)(
        std::shared_ptr<CheckpointStore> store, std::string id) = nullptr;

    std::uint64_t (*save)(
        CheckpointStore& store,
        const Checkpoint& cp,
        const CheckpointWriteFence& fence,
        const CheckpointSaveDelta* delta) = nullptr;
    asio::awaitable<std::uint64_t> (*save_async)(
        std::shared_ptr<CheckpointStore> store,
        Checkpoint cp,
        CheckpointWriteFence fence,
        std::shared_ptr<const CheckpointSaveDelta> delta) = nullptr;

    std::uint64_t (*commit_step)(
        CheckpointStore& store,
        const Checkpoint& cp,
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const std::string& clear_writes_parent_id,
        const CheckpointWriteFence& fence,
        const CheckpointSaveDelta* delta,
        bool barrier) = nullptr;
    asio::awaitable<std::uint64_t> (*commit_step_async)(
        std::shared_ptr<CheckpointStore> store,
        Checkpoint cp,
        std::shared_ptr<OwnedManagedBudgetLease> lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence,
        std::shared_ptr<const CheckpointSaveDelta> delta,
        bool barrier) = nullptr;

    std::uint64_t (*publish_managed_budget)(
        CheckpointStore& store,
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const Checkpoint& cp,
        const CheckpointWriteFence& fence,
        const CheckpointSaveDelta* delta) = nullptr;
    asio::awaitable<std::uint64_t> (*publish_managed_budget_async)(
        std::shared_ptr<CheckpointStore> store,
        std::shared_ptr<OwnedManagedBudgetLease> lease,
        Checkpoint cp,
        CheckpointWriteFence fence,
        std::shared_ptr<const CheckpointSaveDelta> delta) = nullptr;

    asio::awaitable<std::optional<CheckpointIdentityMetadata>> (*load_metadata_by_id_async)(
        std::shared_ptr<CheckpointStore> store, std::string id) = nullptr;
    std::optional<CheckpointIdentityMetadata> (*peek_saved_metadata)(
        CheckpointStore& store, const std::string& id, const std::string& expected_thread_id) = nullptr;
    void (*note_fresh_unmanaged_thread)(
        CheckpointStore& store, const std::string& thread_id) = nullptr;
};

struct NEOGRAPH_API CheckpointDeltaAccess {
    static void register_store_ops(const std::type_info& type,
                                   const CheckpointDeltaOps* ops) noexcept;

    static std::pair<std::optional<Checkpoint>, std::uint64_t> load_latest_with_token(
        CheckpointStore& store, const std::string& thread_id);
    static asio::awaitable<std::pair<std::optional<Checkpoint>, std::uint64_t>> load_latest_with_token_async(
        std::shared_ptr<CheckpointStore> store, std::string thread_id);
    static asio::awaitable<std::pair<std::optional<Checkpoint>, std::uint64_t>> load_by_id_with_token_async(
        std::shared_ptr<CheckpointStore> store, std::string checkpoint_id);
    static asio::awaitable<std::optional<CheckpointIdentityMetadata>> load_metadata_by_id_async(
        std::shared_ptr<CheckpointStore> store, std::string checkpoint_id);
    static std::optional<CheckpointIdentityMetadata> peek_saved_metadata(
        const std::shared_ptr<CheckpointStore>& store,
        const std::string& checkpoint_id,
        const std::string& expected_thread_id);
    static void note_fresh_unmanaged_thread(
        const std::shared_ptr<CheckpointStore>& store,
        const std::string& thread_id);

    static std::uint64_t save_with_delta(
        CheckpointStore& store, const Checkpoint& cp, const CheckpointSaveDelta* delta);
    static bool try_save_with_delta_inline(
        CheckpointStore& store,
        const Checkpoint& cp,
        const CheckpointSaveDelta* delta,
        std::uint64_t& out_token);
    static asio::awaitable<std::uint64_t> save_with_delta_async(
        std::shared_ptr<CheckpointStore> store,
        Checkpoint cp,
        std::shared_ptr<const CheckpointSaveDelta> delta);

    static std::uint64_t commit_step_with_delta(
        CheckpointStore& store,
        const Checkpoint& cp,
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const std::string& clear_writes_parent_id,
        const CheckpointSaveDelta* delta,
        bool barrier = true);
    static bool try_commit_step_with_delta_inline(
        CheckpointStore& store,
        const Checkpoint& cp,
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const std::string& clear_writes_parent_id,
        const CheckpointSaveDelta* delta,
        std::uint64_t& out_token);
    static asio::awaitable<std::uint64_t> commit_step_with_delta_async(
        std::shared_ptr<CheckpointStore> store,
        Checkpoint cp,
        std::shared_ptr<OwnedManagedBudgetLease> lease,
        std::string clear_writes_parent_id,
        std::shared_ptr<const CheckpointSaveDelta> delta,
        bool barrier = true);

    static std::uint64_t publish_managed_budget_with_delta(
        CheckpointStore& store,
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const Checkpoint& cp,
        const CheckpointSaveDelta* delta);
    static bool try_publish_managed_budget_with_delta_inline(
        CheckpointStore& store,
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const Checkpoint& cp,
        const CheckpointSaveDelta* delta,
        std::uint64_t& out_token);
    static asio::awaitable<std::uint64_t> publish_managed_budget_with_delta_async(
        std::shared_ptr<CheckpointStore> store,
        std::shared_ptr<OwnedManagedBudgetLease> lease,
        Checkpoint cp,
        std::shared_ptr<const CheckpointSaveDelta> delta);

private:
    static std::pair<CheckpointStore*, CheckpointWriteFence> unwrap_fenced_sync(
        CheckpointStore& store, CheckpointWriteFence fence);
    static std::pair<std::shared_ptr<CheckpointStore>, CheckpointWriteFence> unwrap_fenced_async(
        std::shared_ptr<CheckpointStore> store, CheckpointWriteFence fence);
    static InMemoryCheckpointStore* unwrap_in_memory_sync(
        CheckpointStore& store, std::optional<CheckpointWriteFence>& out_fence);
};

}  // namespace neograph::graph::detail
