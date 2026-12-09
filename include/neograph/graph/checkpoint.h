/**
 * @file graph/checkpoint.h
 * @brief Checkpoint system for graph execution state persistence and time-travel.
 *
 * Provides the Checkpoint data structure and the CheckpointStore interface
 * for saving and loading execution state snapshots. Used for HITL (Human-in-the-Loop)
 * interrupt/resume, time-travel debugging, and thread forking.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/graph/configuration_failure.h>
#include <neograph/graph/types.h>

#include <asio/awaitable.hpp>

#include <cstdint>

#include <memory>
#include <optional>
#include <mutex>
#include <stdexcept>
#include <map>
#include <set>
#include <vector>
#include <unordered_set>
#include <unordered_map>
#include <string_view>
#include <chrono>
#include <functional>

namespace neograph::graph {
class NativeGraphCheckpoint;
struct NodeResult;
struct ChannelWrite;
namespace detail {
class ManagedBudgetJournalAccess;
struct InMemoryCheckpointStoreTestAccess;
struct CheckpointDeltaAccess;
struct CheckpointSaveDelta;
/// How many operations of a synchronous checkpoint store have been handed to the pool of worker threads so far.
/// A diagnostic for tests: an operation that runs on the calling thread does not count.
NEOGRAPH_API std::uint64_t blocking_checkpoint_hops() noexcept;
/// Runs `work` on a thread of the bounded pool that serves the synchronous checkpoint stores, and resumes the awaiting
/// coroutine on its own executor (#556). Throws SynchronousCheckpointStoreUnavailable in a build without threads.
NEOGRAPH_API asio::awaitable<void> run_on_blocking_pool(std::function<void()> work);
}  // namespace detail

/// A managed model-token budget with a deadline binds the deadline to the clock it counts on, so that a restart can
/// tell whether it is still the same clock. A host without such a clock identity (WebAssembly; only Linux has one
/// today) refuses the combination before the run starts, and a stored scope that carries a deadline cannot resume
/// there. A managed budget without a deadline is not affected. It is also a ConfigurationFailure: running it again
/// reproduces it, so it is never retried and never routed to a failure handler.
class NEOGRAPH_API ManagedBudgetDeadlineClockUnavailable final : public std::runtime_error,
                                                                public ConfigurationFailure {
public:
    ManagedBudgetDeadlineClockUnavailable();
};

/// A checkpoint store that is not asynchronous (it implements CheckpointStoreCore, or a CheckpointStore operation
/// without an async form) runs each operation on a pool of worker threads and resumes the run on its executor. A
/// single-thread build has no workers, so the operation is refused with this type instead of waiting for a thread
/// that never starts. Implement AsyncCheckpointStore to use a store there. It is also a ConfigurationFailure:
/// running it again reproduces it.
class NEOGRAPH_API SynchronousCheckpointStoreUnavailable final : public std::runtime_error,
                                                                 public ConfigurationFailure {
public:
    SynchronousCheckpointStoreUnavailable();
};

class NEOGRAPH_API CheckpointException : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

inline constexpr std::uint64_t kInitialCheckpointWriteFence = 1;

/// Monotonic write fence carried by Program attempts when mutating CheckpointStore.
/// An empty run_id and zero fence means unfenced (standalone GraphEngine calls).
struct NEOGRAPH_API CheckpointWriteFence {
    static constexpr std::uint64_t kInitialFence = kInitialCheckpointWriteFence;

    std::string owner_scope;
    std::string run_id;
    std::uint64_t fence = 0;

    bool active() const noexcept { return !run_id.empty() && fence > 0; }
    void validate() const {
        if (run_id.empty() != (fence == 0) || (!owner_scope.empty() && run_id.empty())) {
            throw std::invalid_argument(
                "CheckpointWriteFence must either be empty or specify both run_id and positive fence");
        }
    }
    friend bool operator==(const CheckpointWriteFence&,
                           const CheckpointWriteFence&) noexcept = default;
};

/// Diagnostic payload when a checkpoint store refuses a write from a stale fence.
struct NEOGRAPH_API CheckpointWriteFenceRefusal {
    std::string owner_scope;
    std::string run_id;
    std::uint64_t writer_fence = 0;
    std::uint64_t stored_fence = 0;
};

/// Exception thrown by CheckpointStore when a fenced mutation or fence raise is refused.
class NEOGRAPH_API CheckpointWriteFenceError final : public CheckpointException {
public:
    static constexpr const char* kErrorCode = "G_CHECKPOINT_WRITE_FENCE";

    explicit CheckpointWriteFenceError(CheckpointWriteFenceRefusal refusal);
    CheckpointWriteFenceError(CheckpointWriteFenceRefusal refusal, std::string message);

    const char* code() const noexcept { return kErrorCode; }
    const CheckpointWriteFenceRefusal& refusal() const noexcept { return refusal_; }

private:
    CheckpointWriteFenceRefusal refusal_;
};

/// A save of SqliteCheckpointStore or PostgresCheckpointStore found that the text the store keeps for a channel
/// value at the key the save writes to, (thread, channel, version), is not JSON text: the row was damaged after the
/// store wrote it. The save stores nothing and the row is left as it is; a save that meets the row again fails the
/// same way, and a checkpoint that reads the row fails to load, until the row is repaired.
class NEOGRAPH_API CheckpointStoredValueDamaged final : public CheckpointException {
public:
    CheckpointStoredValueDamaged(std::string thread_id, std::string channel, std::int64_t version);

    const std::string& thread_id() const noexcept { return thread_id_; }
    const std::string& channel() const noexcept { return channel_; }
    std::int64_t       version() const noexcept { return version_; }

private:
    std::string  thread_id_;
    std::string  channel_;
    std::int64_t version_;
};

NEOGRAPH_API CheckpointWriteFence resolve_store_write_fence(
    bool supports_fence, const CheckpointWriteFence& fence);

struct ManagedBudgetLeaseScope {
    std::string owner_scope;
    std::string thread_id;
    std::string storage_thread_id;
    std::string graph_identity;
    std::uint64_t original_ceiling = 0;
    std::optional<std::int64_t> original_deadline_ticks;
    std::string deadline_clock_identity;
};

/// Store-issued ownership; JSON or an archived observation cannot create it.
class NEOGRAPH_API OwnedManagedBudgetLease final {
public:
    const ManagedBudgetLeaseScope& scope() const noexcept;
    const std::string& actor_id() const noexcept;
    const std::string& bank_generation() const noexcept;
    std::uint64_t revision() const noexcept;
    std::string head_checkpoint_id() const;
    std::string head_commitment() const;
    const std::string& execution_thread_id() const noexcept;
    const std::string& execution_storage_thread_id() const noexcept;
private:
    struct Impl;
    explicit OwnedManagedBudgetLease(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;
    friend class detail::ManagedBudgetJournalAccess;
};

/// Actual write-ahead claim, bound to one original generation and owned actor.
class NEOGRAPH_API ManagedBudgetEffectReceipt final {
public:
    ManagedBudgetEffectReceipt() = default;
    bool active() const noexcept;
    const std::string& effect_id() const;
    std::uint64_t claim_amount() const;
    const std::string& request_digest() const;
private:
    struct Impl;
    explicit ManagedBudgetEffectReceipt(std::shared_ptr<const Impl> impl);
    std::shared_ptr<const Impl> impl_;
    friend class detail::ManagedBudgetJournalAccess;
};

/// Current Checkpoint layout version. Bump whenever the on-wire schema
/// changes in a way that would break a naive load of an older blob.
///
/// Version log:
///   1 — first versioned format. `next_nodes` is `vector<string>`
///       (previously a single `next_node` string; the string form is
///       unversioned and predates this constant).
///   2 — added `barrier_state`: per-barrier accumulator of upstream
///       signals received so far. v1 blobs deserialize with an empty
///       map, which is safe — a barrier that had partial signals under
///       v1 would have lost them anyway (the pre-v2 contract), so the
///       v2 engine simply resumes with zero accumulated signals and
///       waits for the full set again.
// Unsigned + fixed-width: schema versions are non-negative and a
// platform-variable `int` width is wrong for a value persisted to
// disk and round-tripped through JSON. Old `int` left the door open
// to a `-1` sentinel value that wasn't documented anywhere.
// v3 (#91): pending-write records may carry a "mode" field ("overwrite").
// Absent means Reduce, so a v2 blob loads unchanged — same tolerant shape as the
// v1 -> v2 barrier_state addition.
// v4 (#235): child checkpoints may carry the cumulative subgraph write journal
// in metadata. Standalone checkpoints remain readable as before; resuming a
// captured subgraph from an older checkpoint fails explicitly because an
// arbitrary custom reducer cannot reconstruct its historical deltas.
//
// Reading is tolerant; resuming is exact. A store saves, loads and lists a
// checkpoint of any version, and a field an older writer did not know takes
// its default (above). The engine resumes a checkpoint of another version only
// where nothing looks at the number: a resume of the latest checkpoint of the
// Completed, Before, After or Updated phase. It refuses the number where a
// resume depends on the exact layout: an exact-checkpoint resume (resume_from),
// a resume of a NodeInterrupt checkpoint when the checkpoint itself, or any
// checkpoint of the walk that replays its pending writes, has another version,
// a graph safe point, and the Program fork, graph migration, recovery and
// reconciliation paths that pin a Core checkpoint. Raising the constant therefore makes the
// checkpoints of every earlier version unresumable on those paths, and nothing
// migrates them. tests/test_released_data_compat.cpp resumes the checkpoints
// that released versions wrote and fails when a change of the constant breaks
// one.
constexpr std::uint32_t CHECKPOINT_SCHEMA_VERSION = 4;

/// Phase at which a Checkpoint was produced. Drives resume semantics —
/// `Before` means "re-enter before the target node runs", `After` /
/// `Completed` means "routing has already happened, advance from the
/// stored next_nodes", `NodeInterrupt` means "a node threw
/// NodeInterrupt mid-execution", `Updated` means "user patched state
/// out-of-band via update_state()".
enum class CheckpointPhase {
    Before,         ///< Saved just before an interrupt_before node fires.
    After,          ///< Saved just after an interrupt_after node completed.
    Completed,      ///< Saved at end of super-step (normal cadence).
    NodeInterrupt,  ///< Saved when a node threw NodeInterrupt.
    Updated         ///< Saved by update_state() injecting state externally.
};

/// Controls when CheckpointStore ensures step commits are durable on disk.
enum class CheckpointDurability : std::uint8_t {
    PerStep,    ///< Every step commit is durable before returning (default).
    AtBarriers  ///< Interior step commits may defer sync until sync_barrier().
};

/// @brief Canonical wire / log string for a CheckpointPhase.
///
/// The returned value is the same as the legacy stringly-typed phase
/// so persistent stores serializing with to_string() produce identical
/// blobs to pre-enum NeoGraph.
NEOGRAPH_API const char* to_string(CheckpointPhase phase);

/// `current_node` of the `Before` checkpoint that roots a managed token budget.
/// It is not a node name and not a gate: a run resumed from it re-enters its
/// first step.
inline constexpr const char* kManagedBankRootNode = "__managed_bank_root__";

/// `current_node` of the `Before` anchor checkpoint that a thread's first
/// super-step saves when it has no parent checkpoint and runs several tasks.
/// It is not a node name and not a gate: a run resumed from it re-enters the
/// same step, and each finished task replays from its pending write.
inline constexpr const char* kFirstStepAnchorNode = "__first_step_anchor__";

/// @brief Parse a phase string back to the enum.
///
/// Useful for deserializing checkpoints from persistent stores. Unknown
/// strings throw std::invalid_argument — deliberate, because silent
/// fallback would mask wire-format drift.
NEOGRAPH_API CheckpointPhase parse_checkpoint_phase(std::string_view s);

/**
 * @brief Serialized snapshot of graph execution state at a single super-step.
 *
 * Each checkpoint captures the complete state of a graph execution,
 * including all channel values, the active node, and the next node
 * to execute. Checkpoints form a linked list via parent_id for
 * time-travel navigation.
 */
struct Checkpoint {
    std::string id;                ///< Unique checkpoint ID (UUID v4).
    std::string thread_id;         ///< Conversation/session identifier.
    json        channel_values;    ///< Serialized channel data.
    /// The engine does not set this field. Its checkpoints hold each channel's
    /// version at channel_values["channels"][name]["version"] and the shared
    /// write counter at channel_values["global_version"].
    json        channel_versions;
    std::string parent_id;         ///< Previous checkpoint ID (for time-travel chain).
    std::string current_node;      ///< Node that was active at checkpoint time.
    /// Nodes to execute on resume. With signal dispatch, a super-step can
    /// end with multiple nodes ready simultaneously (parallel fan-out,
    /// multiple conditional branches activating together); storing only
    /// one would silently drop siblings.
    std::vector<std::string> next_nodes;
    CheckpointPhase interrupt_phase = CheckpointPhase::Completed;  ///< Phase at which this cp was produced.
    /// Per-barrier accumulator: each entry maps a declared barrier node
    /// to the set of upstreams that have signaled it so far. Persists
    /// across super-steps for barriers that haven't yet reached their
    /// `wait_for` set. The Scheduler clears an entry when its barrier
    /// fires, so this map only ever contains in-flight (partial) state.
    ///
    /// Shape matches `BarrierState` from scheduler.h; kept as raw map
    /// here to avoid pulling the scheduler header into every checkpoint
    /// consumer.
    std::map<std::string, std::set<std::string>> barrier_state;
    json        metadata;          ///< User-defined metadata.
    /// Original trusted C++ custody only; never reconstructed from checkpoint JSON.
    std::shared_ptr<const NativeGraphCheckpoint> native_history;
    std::shared_ptr<const std::vector<ChannelWrite>> native_subgraph_writes;
    int64_t     step;              ///< Super-step number.
    int64_t     timestamp;         ///< Unix epoch milliseconds.
    /// Layout version of this record. Persistent CheckpointStore impls
    /// should write it and inspect it on load: a value of 0 on a
    /// deserialized blob means "pre-versioned format" and may require
    /// migration (e.g. promoting a single next_node field into a one-
    /// element next_nodes vector). In-memory checkpoints created
    /// through the engine always carry CHECKPOINT_SCHEMA_VERSION.
    std::uint32_t schema_version = CHECKPOINT_SCHEMA_VERSION;

    /**
     * @brief Generate a new UUID v4 string.
     * @return A random UUID v4 string (e.g., "550e8400-e29b-41d4-a716-446655440000").
     */
    static NEOGRAPH_API std::string generate_id();
};

NEOGRAPH_API std::string managed_budget_checkpoint_commitment(const Checkpoint& checkpoint);
NEOGRAPH_API bool checkpoint_channel_blob_eligible(const json& channel);
NEOGRAPH_API json checkpoint_storage_shape(const Checkpoint& checkpoint);
NEOGRAPH_API void restore_checkpoint_storage_shape(Checkpoint& checkpoint, const json& shape,
    const std::map<std::string, json>& blobs);

/**
 * @brief Successful node writes recorded within an in-progress super-step.
 *
 * PendingWrite is the fine-grained progress log that lets NeoGraph resume
 * a partially completed super-step after a crash without re-executing
 * nodes that already succeeded. One PendingWrite corresponds to one
 * successful node execution; the engine records it immediately after the
 * node returns, before applying the writes to the shared GraphState.
 *
 * On resume, the engine loads all pending writes attached to the parent
 * checkpoint, replays them into GraphState, and skips any task whose
 * deterministic `task_id` is already present — so partial fan-out failures
 * only cost the failed node's re-execution, not its successful siblings. When
 * a task id has several rows, the newest one is replayed.
 *
 * @see CheckpointStore::put_writes, CheckpointStore::get_writes
 */
struct PendingWrite {
    std::string task_id;        ///< Deterministic per-execution ID (survives replay).
    std::string task_path;      ///< Human-readable path, e.g. "s3:executor_2" or "s3:send[0]:searcher".
    std::string node_name;      ///< Node that produced these writes.
    json        writes;         ///< Serialized ChannelWrite vector (json array of {channel, value}).
    json        command;        ///< Serialized optional Command, or null if the node didn't emit one.
    json        sends;          ///< Serialized Send vector (json array of {target_node, input}); empty if none.
    int64_t     step;           ///< Super-step number this write belongs to.
    int64_t     timestamp;      ///< Unix epoch milliseconds at record time.
    std::shared_ptr<const NodeResult> native_result;
};

/// Preserve the complete durable provider-state envelope without changing store schemas.
NEOGRAPH_API json checkpoint_storage_metadata(const Checkpoint& checkpoint);
NEOGRAPH_API void restore_checkpoint_storage_envelope(Checkpoint& checkpoint);

/**
 * @brief Mandatory synchronous operations for a sync-only backend.
 *
 * Adapt this pure contract with adapt_checkpoint_store() to offload blocking
 * I/O outside the engine executor. The legacy CheckpointStore remains an ABI
 * compatibility facade for existing backends and consumers.
 */
class NEOGRAPH_API CheckpointStoreCore {
public:
    virtual ~CheckpointStoreCore() = default;

    virtual bool supports_write_fence() const { return false; }

    virtual void save(const Checkpoint& cp) = 0;
    virtual void save(const Checkpoint& cp, const CheckpointWriteFence& fence);
    virtual std::optional<Checkpoint> load_latest(const std::string& thread_id) = 0;
    virtual std::optional<Checkpoint> load_by_id(const std::string& id) = 0;
    virtual std::vector<Checkpoint> list(const std::string& thread_id,
                                         int limit = 100) = 0;
    virtual void delete_thread(const std::string& thread_id) = 0;
    virtual void delete_thread(const std::string& thread_id,
                               const CheckpointWriteFence& fence);

    virtual std::uint64_t raise_fence(const std::string& owner_scope,
                                      const std::string& run_id,
                                      std::uint64_t min_fence);
    virtual std::uint64_t load_fence(const std::string& owner_scope,
                                     const std::string& run_id);

    /// A persistent denial obligation, never authority to spend or restore.
    /// Unsupported backends fail explicitly; absence must not be guessed.
    virtual bool requires_managed_budget(const std::string& thread_id);
    virtual std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
        const std::string& expected_checkpoint_commitment);
    virtual std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
        const std::string& expected_checkpoint_commitment, const CheckpointWriteFence& fence);
    virtual ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
        std::uint64_t exact_claim_amount, const std::string& prepared_request_digest);
    virtual ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
        std::uint64_t exact_claim_amount, const std::string& prepared_request_digest,
        const CheckpointWriteFence& fence);
    virtual void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt& effect, sp::runtime::Result genuine_outcome,
        const UsageAccumulator::AuthoritySnapshot& authority);
    virtual void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt& effect, sp::runtime::Result genuine_outcome,
        const UsageAccumulator::AuthoritySnapshot& authority, const CheckpointWriteFence& fence);
    virtual void publish_managed_budget_checkpoint(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint);
    virtual void publish_managed_budget_checkpoint(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint,
        const CheckpointWriteFence& fence);
    virtual void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease);
    virtual void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const CheckpointWriteFence& fence);
    /// Storage retention only; never currency or native replay authority.
    virtual bool retains_native_checkpoint() const noexcept { return false; }
    virtual void publish_managed_budget_fork(
        const Checkpoint& authenticated_source, const Checkpoint& genuine_shared_bank_fork);
    virtual void publish_managed_budget_fork(
        const Checkpoint& authenticated_source, const Checkpoint& genuine_shared_bank_fork,
        const CheckpointWriteFence& fence);
};

/**
 * @brief Canonical coroutine contract for a native async backend.
 *
 * Implement all five operations and pass it through
 * adapt_async_checkpoint_store() for synchronous administration.
 */
class NEOGRAPH_API AsyncCheckpointStore {
public:
    virtual ~AsyncCheckpointStore() = default;

    virtual bool supports_write_fence() const { return false; }

    virtual asio::awaitable<void> save_async(const Checkpoint& cp) = 0;
    virtual asio::awaitable<void> save_async(const Checkpoint& cp,
                                             CheckpointWriteFence fence);
    virtual asio::awaitable<std::optional<Checkpoint>>
    load_latest_async(const std::string& thread_id) = 0;
    virtual asio::awaitable<std::optional<Checkpoint>>
    load_by_id_async(const std::string& id) = 0;
    virtual asio::awaitable<std::vector<Checkpoint>>
    list_async(const std::string& thread_id, int limit = 100) = 0;
    virtual asio::awaitable<void>
    delete_thread_async(const std::string& thread_id) = 0;
    virtual asio::awaitable<void>
    delete_thread_async(const std::string& thread_id, CheckpointWriteFence fence);

    virtual asio::awaitable<std::uint64_t> raise_fence_async(
        std::string owner_scope, std::string run_id, std::uint64_t min_fence);
    virtual asio::awaitable<std::uint64_t> load_fence_async(
        std::string owner_scope, std::string run_id);

    virtual asio::awaitable<bool> requires_managed_budget_async(std::string thread_id);
    virtual asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
        std::string expected_checkpoint_commitment);
    virtual asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
        std::string expected_checkpoint_commitment, CheckpointWriteFence fence);
    virtual asio::awaitable<ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
        std::uint64_t exact_claim_amount, std::string prepared_request_digest);
    virtual asio::awaitable<ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
        std::uint64_t exact_claim_amount, std::string prepared_request_digest,
        CheckpointWriteFence fence);
    virtual asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
        sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority);
    virtual asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
        sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority,
        CheckpointWriteFence fence);
    virtual asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint);
    virtual asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint,
        CheckpointWriteFence fence);
    virtual asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease);
    virtual asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, CheckpointWriteFence fence);
    virtual bool retains_native_checkpoint() const noexcept { return false; }
    virtual asio::awaitable<void> publish_managed_budget_fork_async(
        Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork);
    virtual asio::awaitable<void> publish_managed_budget_fork_async(
        Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork,
        CheckpointWriteFence fence);
};

/**
 * @brief Optional fine-grained pending-writes capability.
 */
class NEOGRAPH_API PendingWritesCheckpointStore {
public:
    virtual ~PendingWritesCheckpointStore() = default;

    virtual void put_writes(const std::string& thread_id,
                            const std::string& parent_checkpoint_id,
                            const PendingWrite& write) = 0;
    virtual void put_writes(const std::string& thread_id,
                            const std::string& parent_checkpoint_id,
                            const PendingWrite& write,
                            const CheckpointWriteFence& fence);
    virtual std::vector<PendingWrite> get_writes(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id) = 0;
    virtual void clear_writes(const std::string& thread_id,
                              const std::string& parent_checkpoint_id) = 0;
    virtual void clear_writes(const std::string& thread_id,
                              const std::string& parent_checkpoint_id,
                              const CheckpointWriteFence& fence);
};

/**
 * @brief Abstract interface for checkpoint persistence backends.
 *
 * Implement this to store checkpoints in databases, files, or other
 * storage systems. The engine uses this interface for save/load operations.
 *
 * ## Pending writes (fine-grained progress log)
 *
 * The `put_writes` / `get_writes` / `clear_writes` family lets the engine
 * record each successful node execution *within* a super-step, so partial
 * fan-out failures can be resumed without re-running siblings. Custom
 * stores MAY leave the default no-op implementations in place — the engine
 * degrades gracefully to "full super-step replay" semantics, matching the
 * behavior of NeoGraph before this feature existed.
 *
 * Durability requirement: `put_writes` must be durable by the time it
 * returns (flushed to whatever backend the store wraps), because the
 * engine calls `state.apply_writes` only *after* `put_writes` succeeds.
 *
 * ## Thread safety
 *
 * **Individual ops are atomic; cross-op sequencing is the caller's
 * responsibility.** Every backend in-tree (`InMemoryCheckpointStore`
 * mutex-guards each call; `PostgresCheckpointStore` /
 * `SqliteCheckpointStore` use per-call transactions) guarantees that
 * a single `save_checkpoint` / `load_latest` / `put_writes` /
 * `delete_thread` call observes a consistent snapshot — no torn
 * reads, no half-applied writes. They do NOT serialize *sequences*
 * of calls for the same `thread_id`. Concurrent runs against the same
 * `thread_id` therefore exhibit last-writer-wins on `save_checkpoint`
 * and last-saver visibility on subsequent `load_latest` — see
 * `GraphEngine`'s class-level Thread safety section for the engine-
 * side contract. Backend authors implementing this interface MUST
 * preserve the per-call-atomic invariant; callers needing
 * cross-op atomicity (e.g. compare-and-set on the latest checkpoint)
 * must wrap the relevant call sequence behind their own external
 * mutex, or use the engine's `cancel_token` to drain in-flight runs
 * before issuing an admin op.
 *
 * @see InMemoryCheckpointStore for a reference implementation.
 */
/// @note This legacy interface is retained through the pre-v1 ABI window.
///       New sync backends implement CheckpointStoreCore and call
///       adapt_checkpoint_store(); native async backends implement
///       AsyncCheckpointStore and call adapt_async_checkpoint_store().
///       Legacy sync defaults fail explicitly, while async defaults offload
///       sync operations. No sync default calls its async peer.
class NEOGRAPH_API CheckpointStore {
public:
    virtual ~CheckpointStore() = default;

    /**
     * @brief Whether this backend enforces durable checkpoint write fences.
     *
     * True for all in-tree stores and fenced remote stores; false by default
     * for custom out-of-tree CheckpointStore implementations.
     */
    virtual bool supports_write_fence() const { return false; }

    // ── Sync API ────────────────────────────────────────────────────────
    //
    // Legacy sync facade. Override sync operations or explicitly adapt a
    // native AsyncCheckpointStore. Missing sync operations fail explicitly;
    // async defaults offload sync-only backends to a bounded worker pool.

    /**
     * @brief Save a checkpoint.
     *
     * Saving an ID the thread already holds replaces that checkpoint and
     * makes it the thread's latest, as if it were saved for the first time.
     * A checkpoint reads back as it was saved, whatever else its thread
     * holds; a store that keeps channel values apart from the checkpoint row
     * meets this as described at InMemoryCheckpointStore.
     * @param cp The checkpoint to persist.
     */
    virtual void save(const Checkpoint& cp);
    virtual void save(const Checkpoint& cp, const CheckpointWriteFence& fence);

    /**
     * @brief Load the most recently saved checkpoint for a thread.
     *
     * "Latest" is save order, not `timestamp` or `step`: a later run on a
     * thread restarts at step 0, and saves can share a millisecond.
     * @param thread_id Thread identifier.
     * @return The latest checkpoint, or std::nullopt if none exists.
     */
    virtual std::optional<Checkpoint> load_latest(const std::string& thread_id);

    /**
     * @brief Load a checkpoint by its unique ID.
     * @param id Checkpoint UUID.
     * @return The checkpoint, or std::nullopt if not found.
     */
    virtual std::optional<Checkpoint> load_by_id(const std::string& id);

    /**
     * @brief List checkpoints for a thread, most recently saved first, one
     *        entry per ID; the first entry is load_latest().
     * @param thread_id Thread identifier.
     * @param limit Maximum number of checkpoints to return (default: 100).
     * @return Vector of checkpoints.
     */
    virtual std::vector<Checkpoint> list(const std::string& thread_id,
                                          int limit = 100);

    /**
     * @brief Delete all checkpoints for a thread.
     * @param thread_id Thread identifier to delete.
     */
    virtual void delete_thread(const std::string& thread_id);
    virtual void delete_thread(const std::string& thread_id,
                               const CheckpointWriteFence& fence);

    // Async defaults offload the matching synchronous operation instead of
    // blocking the caller's Asio executor. Async-native stores should override
    // these methods to avoid the blocking pool entirely.

    virtual asio::awaitable<void> save_async(const Checkpoint& cp);
    virtual asio::awaitable<void> save_async(const Checkpoint& cp,
                                             CheckpointWriteFence fence);
    virtual asio::awaitable<std::optional<Checkpoint>>
    load_latest_async(const std::string& thread_id);
    virtual asio::awaitable<std::optional<Checkpoint>>
    load_by_id_async(const std::string& id);
    virtual asio::awaitable<std::vector<Checkpoint>>
    list_async(const std::string& thread_id, int limit = 100);
    virtual asio::awaitable<void>
    delete_thread_async(const std::string& thread_id);
    virtual asio::awaitable<void>
    delete_thread_async(const std::string& thread_id,
                        CheckpointWriteFence fence);

    // ── Pending writes (fine-grained progress log) ──────────────────────

    /**
     * @brief Record a successful node execution within an in-progress super-step.
     *
     * Called by the engine immediately after a node returns successfully
     * and *before* its writes are applied to the shared GraphState. The
     * parent_checkpoint_id anchors the pending write to the super-step
     * boundary it was produced under.
     *
     * Default implementation is a no-op so custom stores keep working;
     * such stores fall back to "full super-step replay" on resume.
     *
     * @param thread_id Thread identifier.
     * @param parent_checkpoint_id Checkpoint marking the start of the in-progress super-step.
     * @param write The pending write record to persist.
     */
    virtual void put_writes(const std::string& /*thread_id*/,
                            const std::string& /*parent_checkpoint_id*/,
                            const PendingWrite& /*write*/) {}
    virtual void put_writes(const std::string& thread_id,
                            const std::string& parent_checkpoint_id,
                            const PendingWrite& write,
                            const CheckpointWriteFence& fence);

    /**
     * @brief Load all pending writes attached to a parent checkpoint.
     *
     * Called by the engine on resume to skip already-completed tasks.
     * Default implementation returns an empty vector.
     *
     * A step that is started again from the same checkpoint (an earlier
     * attempt failed or was cancelled before it saved its pause) records its
     * rows under that checkpoint beside those of the earlier attempt, with the
     * same task ids. A resume replays the newest row of a task id, which is
     * the row of the attempt being resumed. A store that keeps one row per
     * task id must keep the newest.
     *
     * @param thread_id Thread identifier.
     * @param parent_checkpoint_id Checkpoint whose pending writes to load.
     * @return Vector of pending writes, in insertion order.
     */
    virtual std::vector<PendingWrite> get_writes(
        const std::string& /*thread_id*/,
        const std::string& /*parent_checkpoint_id*/) { return {}; }

    /**
     * @brief Discard pending writes for a parent checkpoint once its
     *        successor super-step has been fully committed.
     *
     * Called by the engine *after* the new super-step checkpoint has been
     * durably saved, so pending writes are never cleared while still being
     * the only record of a node's output.
     *
     * @param thread_id Thread identifier.
     * @param parent_checkpoint_id Checkpoint whose pending writes to clear.
     */
    virtual void clear_writes(const std::string& /*thread_id*/,
                              const std::string& /*parent_checkpoint_id*/) {}
    virtual void clear_writes(const std::string& thread_id,
                              const std::string& parent_checkpoint_id,
                              const CheckpointWriteFence& fence);

    // Async peers for the pending-writes API. Each defaults to calling
    // the matching sync method (which itself is a no-op for stores that
    // don't override it), so existing custom stores keep working.

    virtual asio::awaitable<void> put_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id,
        const PendingWrite& write);
    virtual asio::awaitable<void> put_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id,
        const PendingWrite& write,
        CheckpointWriteFence fence);
    virtual asio::awaitable<std::vector<PendingWrite>> get_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id);
    virtual asio::awaitable<void> clear_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id);
    virtual asio::awaitable<void> clear_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id,
        CheckpointWriteFence fence);

    // Persist a step checkpoint (or publish it under a bound managed-budget
    // lease) and clear pending writes recorded under clear_writes_parent_id when
    // non-empty. The default implementation delegates to save/publish followed by
    // clear_writes in order so custom stores keep their existing call sequence.
    virtual void commit_step(
        const Checkpoint& checkpoint,
        const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease = {},
        const std::string& clear_writes_parent_id = {});
    virtual void commit_step(
        const Checkpoint& checkpoint,
        const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
        const std::string& clear_writes_parent_id,
        const CheckpointWriteFence& fence);
    virtual asio::awaitable<void> commit_step_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease = {},
        std::string clear_writes_parent_id = {});
    virtual asio::awaitable<void> commit_step_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence);

    // True when commit_step makes the step's checkpoint and the clearing of the
    // parent's pending writes ONE durable commit. The engine then writes no
    // separate pending write for a step of one task: the step's commit is that
    // step's first durable record. A wrapper must never report this without
    // forwarding commit_step to the store it reports for.
    virtual bool commits_step_atomically() const noexcept { return false; }

    /// Declared durability contract of this checkpoint store.
    virtual CheckpointDurability durability() const noexcept {
        return CheckpointDurability::PerStep;
    }

    /// Commit an interior step without requiring an immediate durability sync.
    /// Defaults to commit_step().
    virtual void commit_step_interior(
        const Checkpoint& checkpoint,
        const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease = {},
        const std::string& clear_writes_parent_id = {});
    virtual void commit_step_interior(
        const Checkpoint& checkpoint,
        const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
        const std::string& clear_writes_parent_id,
        const CheckpointWriteFence& fence);
    virtual asio::awaitable<void> commit_step_interior_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease = {},
        std::string clear_writes_parent_id = {});
    virtual asio::awaitable<void> commit_step_interior_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence);

    /// Flush durability for any prior deferred interior step commits.
    /// Immediate no-op when durability() == CheckpointDurability::PerStep.
    virtual void sync_barrier();
    virtual asio::awaitable<void> sync_barrier_async();

    // ── Write fence management ──────────────────────────────────────────

    /**
     * @brief Atomically ensure the stored fence for (owner_scope, run_id) is
     *        at least min_fence, returning the resulting stored fence.
     *
     * `raise_fence` is a monotonic max (`std::max(stored_fence, min_fence)`)
     * and does not throw when `stored_fence > min_fence`.
     *
     * @throws std::invalid_argument if run_id is empty or min_fence == 0.
     */
    virtual std::uint64_t raise_fence(const std::string& owner_scope,
                                      const std::string& run_id,
                                      std::uint64_t min_fence);
    virtual asio::awaitable<std::uint64_t> raise_fence_async(
        std::string owner_scope,
        std::string run_id,
        std::uint64_t min_fence);

    /**
     * @brief Read the currently stored fence for (owner_scope, run_id), or 0
     *        if no fence has been recorded yet.
     */
    virtual std::uint64_t load_fence(const std::string& owner_scope,
                                     const std::string& run_id);
    virtual asio::awaitable<std::uint64_t> load_fence_async(
        std::string owner_scope,
        std::string run_id);

    /// Whether this trusted checkpoint namespace/thread has ever held an
    /// active standalone managed bank. Saving stripped state or deleting
    /// checkpoints must not clear the obligation. This flag grants no currency;
    /// the original complete bank must still authenticate before restoration.
    /// Unsupported backends throw rather than authorize an absent bank.
    virtual bool requires_managed_budget(const std::string& thread_id);
    virtual asio::awaitable<bool> requires_managed_budget_async(std::string thread_id);

    virtual std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
        const std::string& expected_checkpoint_commitment);
    virtual std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
        const std::string& expected_checkpoint_commitment, const CheckpointWriteFence& fence);
    virtual asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
        std::string expected_checkpoint_commitment);
    virtual asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
        std::string expected_checkpoint_commitment, CheckpointWriteFence fence);
    virtual ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
        std::uint64_t exact_claim_amount, const std::string& prepared_request_digest);
    virtual ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
        std::uint64_t exact_claim_amount, const std::string& prepared_request_digest,
        const CheckpointWriteFence& fence);
    virtual asio::awaitable<ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
        std::uint64_t exact_claim_amount, std::string prepared_request_digest);
    virtual asio::awaitable<ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
        std::uint64_t exact_claim_amount, std::string prepared_request_digest,
        CheckpointWriteFence fence);
    virtual void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt& effect, sp::runtime::Result genuine_outcome,
        const UsageAccumulator::AuthoritySnapshot& authority);
    virtual void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt& effect, sp::runtime::Result genuine_outcome,
        const UsageAccumulator::AuthoritySnapshot& authority, const CheckpointWriteFence& fence);
    virtual asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
        sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority);
    virtual asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
        sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority,
        CheckpointWriteFence fence);
    virtual void publish_managed_budget_checkpoint(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint);
    virtual void publish_managed_budget_checkpoint(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint,
        const CheckpointWriteFence& fence);
    virtual asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint);
    virtual asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint,
        CheckpointWriteFence fence);
    virtual void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease);
    virtual void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const CheckpointWriteFence& fence);
    virtual asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease);
    virtual asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, CheckpointWriteFence fence);
    /// Describes real local C++ custody, not a financial admission/grant.
    virtual bool retains_native_checkpoint() const noexcept { return false; }
    virtual void publish_managed_budget_fork(
        const Checkpoint& authenticated_source, const Checkpoint& genuine_shared_bank_fork);
    virtual void publish_managed_budget_fork(
        const Checkpoint& authenticated_source, const Checkpoint& genuine_shared_bank_fork,
        const CheckpointWriteFence& fence);
    virtual asio::awaitable<void> publish_managed_budget_fork_async(
        Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork);
    virtual asio::awaitable<void> publish_managed_budget_fork_async(
        Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork,
        CheckpointWriteFence fence);
};

/**
 * @brief CheckpointStore decorator that binds a fixed CheckpointWriteFence to
 *        every mutation while passing reads through unchanged.
 */
class NEOGRAPH_API FencedCheckpointStore final : public CheckpointStore {
public:
    FencedCheckpointStore(std::shared_ptr<CheckpointStore> inner,
                          std::string owner_scope,
                          std::string run_id,
                          std::uint64_t fence);
    FencedCheckpointStore(std::shared_ptr<CheckpointStore> inner,
                          CheckpointWriteFence fence);

    const CheckpointWriteFence& fence() const noexcept { return fence_; }
    const std::shared_ptr<CheckpointStore>& inner() const noexcept { return inner_; }

    bool supports_write_fence() const override;

    void save(const Checkpoint& cp) override;
    void save(const Checkpoint& cp, const CheckpointWriteFence& fence) override;
    std::optional<Checkpoint> load_latest(const std::string& thread_id) override;
    std::optional<Checkpoint> load_by_id(const std::string& id) override;
    std::vector<Checkpoint> list(const std::string& thread_id, int limit = 100) override;
    void delete_thread(const std::string& thread_id) override;
    void delete_thread(const std::string& thread_id, const CheckpointWriteFence& fence) override;

    asio::awaitable<void> save_async(const Checkpoint& cp) override;
    asio::awaitable<void> save_async(const Checkpoint& cp, CheckpointWriteFence fence) override;
    asio::awaitable<std::optional<Checkpoint>> load_latest_async(const std::string& thread_id) override;
    asio::awaitable<std::optional<Checkpoint>> load_by_id_async(const std::string& id) override;
    asio::awaitable<std::vector<Checkpoint>> list_async(const std::string& thread_id, int limit = 100) override;
    asio::awaitable<void> delete_thread_async(const std::string& thread_id) override;
    asio::awaitable<void> delete_thread_async(const std::string& thread_id, CheckpointWriteFence fence) override;

    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const PendingWrite& write) override;
    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const PendingWrite& write,
                    const CheckpointWriteFence& fence) override;
    std::vector<PendingWrite> get_writes(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id) override;
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id) override;
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id,
                      const CheckpointWriteFence& fence) override;

    asio::awaitable<void> put_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id,
        const PendingWrite& write) override;
    asio::awaitable<void> put_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id,
        const PendingWrite& write,
        CheckpointWriteFence fence) override;
    asio::awaitable<std::vector<PendingWrite>> get_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id) override;
    asio::awaitable<void> clear_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id) override;
    asio::awaitable<void> clear_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id,
        CheckpointWriteFence fence) override;

    void commit_step(
        const Checkpoint& checkpoint,
        const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease = {},
        const std::string& clear_writes_parent_id = {}) override;
    void commit_step(
        const Checkpoint& checkpoint,
        const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
        const std::string& clear_writes_parent_id,
        const CheckpointWriteFence& fence) override;
    asio::awaitable<void> commit_step_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease = {},
        std::string clear_writes_parent_id = {}) override;
    asio::awaitable<void> commit_step_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence) override;
    bool commits_step_atomically() const noexcept override;
    CheckpointDurability durability() const noexcept override;
    void commit_step_interior(
        const Checkpoint& checkpoint,
        const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease = {},
        const std::string& clear_writes_parent_id = {}) override;
    void commit_step_interior(
        const Checkpoint& checkpoint,
        const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
        const std::string& clear_writes_parent_id,
        const CheckpointWriteFence& fence) override;
    asio::awaitable<void> commit_step_interior_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease = {},
        std::string clear_writes_parent_id = {}) override;
    asio::awaitable<void> commit_step_interior_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence) override;
    void sync_barrier() override;
    asio::awaitable<void> sync_barrier_async() override;

    std::uint64_t raise_fence(const std::string& owner_scope,
                              const std::string& run_id,
                              std::uint64_t min_fence) override;
    asio::awaitable<std::uint64_t> raise_fence_async(
        std::string owner_scope,
        std::string run_id,
        std::uint64_t min_fence) override;
    std::uint64_t load_fence(const std::string& owner_scope,
                             const std::string& run_id) override;
    asio::awaitable<std::uint64_t> load_fence_async(
        std::string owner_scope,
        std::string run_id) override;

    bool requires_managed_budget(const std::string& thread_id) override;
    asio::awaitable<bool> requires_managed_budget_async(std::string thread_id) override;

    std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
        const std::string& expected_checkpoint_commitment) override;
    std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
        const std::string& expected_checkpoint_commitment, const CheckpointWriteFence& fence) override;
    asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
        std::string expected_checkpoint_commitment) override;
    asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
        std::string expected_checkpoint_commitment, CheckpointWriteFence fence) override;
    ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
        std::uint64_t exact_claim_amount, const std::string& prepared_request_digest) override;
    ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
        std::uint64_t exact_claim_amount, const std::string& prepared_request_digest,
        const CheckpointWriteFence& fence) override;
    asio::awaitable<ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
        std::uint64_t exact_claim_amount, std::string prepared_request_digest) override;
    asio::awaitable<ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
        std::uint64_t exact_claim_amount, std::string prepared_request_digest,
        CheckpointWriteFence fence) override;
    void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt& effect, sp::runtime::Result genuine_outcome,
        const UsageAccumulator::AuthoritySnapshot& authority) override;
    void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt& effect, sp::runtime::Result genuine_outcome,
        const UsageAccumulator::AuthoritySnapshot& authority, const CheckpointWriteFence& fence) override;
    asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
        sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority) override;
    asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
        sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority,
        CheckpointWriteFence fence) override;
    void publish_managed_budget_checkpoint(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint) override;
    void publish_managed_budget_checkpoint(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint,
        const CheckpointWriteFence& fence) override;
    asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint) override;
    asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint,
        CheckpointWriteFence fence) override;
    void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease) override;
    void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const CheckpointWriteFence& fence) override;
    asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease) override;
    asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, CheckpointWriteFence fence) override;
    bool retains_native_checkpoint() const noexcept override;
    void publish_managed_budget_fork(
        const Checkpoint& authenticated_source, const Checkpoint& genuine_shared_bank_fork) override;
    void publish_managed_budget_fork(
        const Checkpoint& authenticated_source, const Checkpoint& genuine_shared_bank_fork,
        const CheckpointWriteFence& fence) override;
    asio::awaitable<void> publish_managed_budget_fork_async(
        Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork) override;
    asio::awaitable<void> publish_managed_budget_fork_async(
        Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork,
        CheckpointWriteFence fence) override;

private:
    friend struct detail::CheckpointDeltaAccess;
    CheckpointWriteFence effective_fence(const CheckpointWriteFence& explicit_fence = {}) const;

    std::shared_ptr<CheckpointStore> inner_;
    CheckpointWriteFence fence_;
};

/**
 * @brief Adapt split checkpoint capabilities to the legacy engine contract.
 *
 * The returned object keeps @p core alive. If the same implementation also
 * derives from AsyncCheckpointStore or PendingWritesCheckpointStore, the
 * adapter detects and delegates those optional capabilities. If it already
 * implements CheckpointStore, the original shared object is returned. Without
 * AsyncCheckpointStore, async calls run the synchronous core operation on the
 * shared bounded blocking pool and resume on the caller's executor;
 * I/O-bound backends should implement the async capability.
 *
 * @throws std::invalid_argument If core is null.
 */
NEOGRAPH_API std::shared_ptr<CheckpointStore>
adapt_checkpoint_store(std::shared_ptr<CheckpointStoreCore> core);

/** Explicit sync facade for an async-native backend. The adapter retains the
 * backend and forwards engine async operations without a blocking worker;
 * synchronous administration drives them via run_sync. Pending-write storage
 * is optional via PendingWritesCheckpointStore.
 */
NEOGRAPH_API std::shared_ptr<CheckpointStore>
adapt_async_checkpoint_store(std::shared_ptr<AsyncCheckpointStore> backend);

/**
 * @brief In-memory checkpoint store for testing and single-process use.
 *
 * Stores checkpoints in memory using std::map. Thread-safe via mutex.
 * Not suitable for production use where persistence across restarts is needed.
 *
 * ## Incremental storage (channel-blob deduplication)
 *
 * Channel values are deduplicated internally by `(thread_id, channel,
 * version)`. A channel that a step does not write keeps its version, so
 * the same value at the same version across multiple checkpoints is stored
 * exactly once. In a typical run only one or two channels change per
 * super-step, so a 1000-step session pays roughly `(channels + steps) ×
 * value_size` instead of `channels × steps × value_size`.
 *
 * A key can hold more than one value. The version counter belongs to the
 * state a run was restored from, not to the thread, so a run that starts
 * again on a used thread, or that resumes an older checkpoint, counts from a
 * number that another line of the thread has used. A checkpoint reads back
 * the value it saved: the first value stored at a key keeps its place, and a
 * different value is stored beside it.
 *
 * The dedup is purely an internal storage optimization: callers always
 * receive (and pass in) Checkpoints whose `channel_values` carry full
 * inline data. Engine code, tests, and migration paths are unaffected.
 *
 * ## Contract for a store that keeps channel values apart from the row
 *
 * A persistent CheckpointStore may deduplicate channel values in the same
 * way (e.g. a `(channel, version) → value` table referenced from a
 * `(checkpoint_id, channel) → version` table) to get the same on-disk
 * savings. It then has to keep one condition: a checkpoint reads back as it
 * was saved, whatever else its thread holds, including another value at the
 * same `(channel, version)`, and a checkpoint saved again under the same ID
 * reads back the value of the last save. A key of `(channel, version)` alone
 * does not meet it. Three steps meet it, on any database:
 *
 *  1. Insert the value at the base key `(thread, channel, version)` when the
 *     key is free, and never overwrite it. Learn in the same operation
 *     whether the key holds another value (the in-tree SQL stores use an
 *     upsert whose conflict branch changes nothing and acts only when the
 *     stored value differs, and returns that row), so that a thread that
 *     only grows pays nothing more.
 *  2. If the key holds a value that is not the same value, store the new
 *     value at a second address: the base key plus an algorithm-tagged id of
 *     the exact text the store keeps for the new value. Write it once, never
 *     rewrite it, and record the id in the row of the checkpoint itself, so
 *     that the row names where its value is. A checkpoint whose row names
 *     none reads the base key.
 *  3. Read the address the row names.
 *
 * Also:
 *  - Two values are the same when the stored text and the new text are the
 *    same bytes, or when the values are equal under an ordered, typed
 *    comparison: null, booleans; numbers by kind and exact value (an integer
 *    and a real are other values even when the number is equal, two integers
 *    are the same when their value is, two reals when their bits are, so 0.0
 *    and -0.0 differ); strings by their bytes; arrays element by element and
 *    objects member by member, in order, repeated names included. Nothing
 *    else is the same, and a version alone decides nothing: a checkpoint may
 *    keep its parent's version for a channel and hold another value.
 *  - The comparison has no limit of depth, size or text encoding: whatever
 *    the store can save, it can compare, so the value at a key never makes a
 *    save fail. A stored text that is not JSON text is a damaged row, not a
 *    value: the save is refused with CheckpointStoredValueDamaged and stores
 *    nothing, and the row is not rewritten (the in-tree SQL stores).
 *  - The id is computed by the saving process from the text the row of the
 *    value stores (the text alone, with no version, thread, or checkpoint),
 *    never by the database. Two values that are not the same have different
 *    texts, so they never share an id. The in-tree stores use `sha256:` and
 *    the SHA-256 identity of that text.
 *  - Write the value before the checkpoint row. No transaction is needed for
 *    correctness: an interrupted save leaves a value that no row names,
 *    never a row that names a value that is missing.
 *  - Keep the raw payload as text or bytes. A database JSON type may
 *    normalise member order, number formats or repeated names, and a payload
 *    read back that way is not the value that was saved.
 *  - A store that keeps whole checkpoints inline needs nothing.
 *
 * The store-level cases of `neograph_linear_history_tests` and the behaviour
 * cases of `neograph_checkpoint_blob_variants_tests` read every checkpoint
 * back on each store in the list of `tests/fixtures/checkpoint_backends.h`;
 * a new backend runs them by being added there. The checks of how many
 * values a store keeps and of its stored rows apply to the in-tree stores
 * only, whose counts and tables the cases know.
 */
class NEOGRAPH_API InMemoryCheckpointStore : public CheckpointStore {
public:
    bool supports_write_fence() const override { return true; }

    void save(const Checkpoint& cp) override;
    void save(const Checkpoint& cp, const CheckpointWriteFence& fence) override;
    std::optional<Checkpoint> load_latest(const std::string& thread_id) override;
    std::optional<Checkpoint> load_by_id(const std::string& id) override;
    std::vector<Checkpoint> list(const std::string& thread_id,
                                 int limit = 100) override;
    void delete_thread(const std::string& thread_id) override;
    void delete_thread(const std::string& thread_id,
                       const CheckpointWriteFence& fence) override;

    // The exact in-memory concrete type has no I/O boundary, so its async
    // operations stay on the caller executor instead of paying a legacy
    // blocking-pool handoff for each mutex-protected map operation. Derived
    // stores retain the base fallback unless they explicitly override async.
    asio::awaitable<void> save_async(const Checkpoint& cp) override;
    asio::awaitable<void> save_async(const Checkpoint& cp,
                                     CheckpointWriteFence fence) override;
    asio::awaitable<std::optional<Checkpoint>>
    load_latest_async(const std::string& thread_id) override;
    asio::awaitable<std::optional<Checkpoint>>
    load_by_id_async(const std::string& id) override;
    asio::awaitable<std::vector<Checkpoint>>
    list_async(const std::string& thread_id, int limit = 100) override;
    asio::awaitable<void>
    delete_thread_async(const std::string& thread_id) override;
    asio::awaitable<void>
    delete_thread_async(const std::string& thread_id,
                        CheckpointWriteFence fence) override;

    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const PendingWrite& write) override;
    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const PendingWrite& write,
                    const CheckpointWriteFence& fence) override;
    std::vector<PendingWrite> get_writes(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id) override;
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id) override;
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id,
                      const CheckpointWriteFence& fence) override;

    asio::awaitable<void> put_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id,
        const PendingWrite& write) override;
    asio::awaitable<void> put_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id,
        const PendingWrite& write,
        CheckpointWriteFence fence) override;
    asio::awaitable<std::vector<PendingWrite>> get_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id) override;
    asio::awaitable<void> clear_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id) override;
    asio::awaitable<void> clear_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id,
        CheckpointWriteFence fence) override;

    // The exact in-memory type commits a step on the caller executor in one coroutine frame (its checkpoint save and
    // its clearing of the parent's pending writes are plain map operations, in the order the default delegation
    // calls them); a derived store keeps the default delegation.
    asio::awaitable<void> commit_step_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease = {},
        std::string clear_writes_parent_id = {}) override;
    asio::awaitable<void> commit_step_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence) override;
    asio::awaitable<void> commit_step_interior_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease = {},
        std::string clear_writes_parent_id = {}) override;
    asio::awaitable<void> commit_step_interior_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence) override;

    std::uint64_t raise_fence(const std::string& owner_scope,
                              const std::string& run_id,
                              std::uint64_t min_fence) override;
    asio::awaitable<std::uint64_t> raise_fence_async(
        std::string owner_scope,
        std::string run_id,
        std::uint64_t min_fence) override;
    std::uint64_t load_fence(const std::string& owner_scope,
                             const std::string& run_id) override;
    asio::awaitable<std::uint64_t> load_fence_async(
        std::string owner_scope,
        std::string run_id) override;

    bool requires_managed_budget(const std::string& thread_id) override;
    asio::awaitable<bool> requires_managed_budget_async(std::string thread_id) override;
    std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
        const std::string& expected_checkpoint_commitment) override;
    std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
        const std::string& expected_checkpoint_commitment, const CheckpointWriteFence& fence) override;
    ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
        std::uint64_t exact_claim_amount, const std::string& prepared_request_digest) override;
    ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
        std::uint64_t exact_claim_amount, const std::string& prepared_request_digest,
        const CheckpointWriteFence& fence) override;
    void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt& effect, sp::runtime::Result genuine_outcome,
        const UsageAccumulator::AuthoritySnapshot& authority) override;
    void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt& effect, sp::runtime::Result genuine_outcome,
        const UsageAccumulator::AuthoritySnapshot& authority, const CheckpointWriteFence& fence) override;
    void publish_managed_budget_checkpoint(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint) override;
    void publish_managed_budget_checkpoint(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint,
        const CheckpointWriteFence& fence) override;
    void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease) override;
    void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const CheckpointWriteFence& fence) override;
    bool retains_native_checkpoint() const noexcept override { return true; }
    void publish_managed_budget_fork(
        const Checkpoint& authenticated_source, const Checkpoint& genuine_shared_bank_fork) override;
    void publish_managed_budget_fork(
        const Checkpoint& authenticated_source, const Checkpoint& genuine_shared_bank_fork,
        const CheckpointWriteFence& fence) override;

    // The managed-budget operations run on the calling thread, as the checkpoint operations above do: this store
    // is memory, so there is nothing to wait for and no worker thread to hand them to. A single-thread build has
    // none, and the engine runs a budgeted graph on this store there.
    asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
        std::string expected_checkpoint_commitment) override;
    asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
        std::string expected_checkpoint_commitment, CheckpointWriteFence fence) override;
    asio::awaitable<ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
        std::uint64_t exact_claim_amount, std::string prepared_request_digest) override;
    asio::awaitable<ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
        std::uint64_t exact_claim_amount, std::string prepared_request_digest,
        CheckpointWriteFence fence) override;
    asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
        sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority) override;
    asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
        sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority,
        CheckpointWriteFence fence) override;
    asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint) override;
    asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint,
        CheckpointWriteFence fence) override;
    asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease) override;
    asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, CheckpointWriteFence fence) override;
    asio::awaitable<void> publish_managed_budget_fork_async(
        Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork) override;
    asio::awaitable<void> publish_managed_budget_fork_async(
        Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork,
        CheckpointWriteFence fence) override;

    /**
     * @brief Get the total number of stored checkpoints (test helper).
     * @return Total checkpoint count across all threads.
     */
    size_t size() const;

    /**
     * @brief Number of distinct channel-value blobs currently held (test helper).
     *
     * Use this to verify dedup: writing N identical-state checkpoints
     * leaves blob_count() at one entry per channel, not N × channels.
     */
    size_t blob_count() const;

    /// How many comparisons of a channel value with a value stored at its (thread, channel, version) this
    /// store has made, and how many pairs of values those comparisons walked (test helpers).
    std::uint64_t blob_comparisons_for_test() const;
    std::uint64_t blob_values_walked_for_test() const;

    /**
     * @brief Get the number of pending writes for a parent checkpoint (test helper).
     */
    size_t pending_writes_count(const std::string& thread_id,
                                const std::string& parent_checkpoint_id) const;

    using WriteGuard = std::function<void(const CheckpointWriteFence&)>;
    using RaiseGuard =
        std::function<void(const std::string&, const std::string&, std::uint64_t)>;
    using BeforeWriteHook = std::function<void(const CheckpointWriteFence&)>;

    /// @note The guard runs while the store's write lock (`write_mutex_` /
    ///       `mutex_`) is held and must not call back into the store.
    void set_write_guard(WriteGuard write_guard);
    /// @note The guard runs while the store's write lock (`write_mutex_` /
    ///       `mutex_`) is held and must not call back into the store.
    void set_raise_guard(RaiseGuard raise_guard);
    void set_before_write_hook(BeforeWriteHook before_write_hook);

private:
    friend struct detail::CheckpointDeltaAccess;
    friend struct detail::InMemoryCheckpointStoreTestAccess;

    /// Invoke `before_write_hook_` before acquiring `write_mutex_` when `fence.active()`.
    void invoke_before_write_hook(const CheckpointWriteFence& fence);

    /// Enforce and monotonically upsert the write fence under `mutex_`.
    void check_and_upsert_fence_locked(const CheckpointWriteFence& fence);

    /// Strip values out of `cp.channel_values["channels"][n]["value"]`,
    /// store them in `blobs_` keyed by (thread_id, channel, version),
    /// leave the rest of the cp shell intact. A value that is the same as the
    /// one at its key is stored once; another value is kept in
    /// `blob_variants_` and the shell names its place ("variant" n). A channel
    /// with a version and no value is held in the shell as it was saved, as
    /// the object its "variant" names.
    /// MUST be called with `mutex_` held.
    Checkpoint split_blobs_locked(Checkpoint cp, const detail::CheckpointSaveDelta* delta = nullptr);
    std::uint64_t save_with_delta_impl(const Checkpoint& cp,
                                       const CheckpointWriteFence* fence,
                                       const detail::CheckpointSaveDelta* delta);
    std::uint64_t publish_managed_budget_with_delta_impl(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const Checkpoint& checkpoint,
        const CheckpointWriteFence& fence,
        const detail::CheckpointSaveDelta* delta);
    /// Whether `stored` and `value` are the same value
    /// (detail::checkpoint_blob_values_equal), counted.
    /// MUST be called with `mutex_` held.
    bool same_blob_value_locked(const json& stored, const json& value);

    /// Inverse of split_blobs_locked: walk the cp's channel pointers
    /// and copy values back from `blobs_` so the returned Checkpoint
    /// looks identical to what the caller originally passed to save().
    /// Channels whose blob is missing get a null `value` (defensive —
    /// indicates either a v1/v2 legacy blob or store corruption).
    /// MUST be called with `mutex_` held.
    Checkpoint join_blobs_locked(Checkpoint cp) const;
    /// Removes every channel value of `thread_id`, first values and others.
    void erase_thread_blobs_locked(const std::string& thread_id);

    /// Serializes fenced mutations and `raise_fence` across both exact and derived
    /// `InMemoryCheckpointStore` instances. Acquired before `mutex_`.
    mutable std::mutex write_mutex_;
    mutable std::mutex mutex_;
    mutable std::mutex hook_mutex_;
    WriteGuard write_guard_;
    RaiseGuard raise_guard_;
    BeforeWriteHook before_write_hook_;
    std::map<std::pair<std::string, std::string>, std::uint64_t> fences_;
    struct StoredCheckpoint {
        Checkpoint    cp;
        std::uint64_t save_token = 0;
    };
    std::map<std::string, std::vector<Checkpoint>> by_thread_;  ///< holds shells (no inline values)
    std::map<std::string, StoredCheckpoint> by_id_;             ///< holds shells and save tokens
    /// Deduplicated channel values. Checkpoints that hold the same value at
    /// a (thread, channel, version) share one entry: the value stored first
    /// at the key.
    std::map<std::tuple<std::string, std::string, uint64_t>, json> blobs_;
    /// The other values stored at a key of blobs_, in the order they were
    /// stored. The shell of a checkpoint that holds one names its place:
    /// "variant" n is element n - 1; a shell that names none holds the
    /// value in blobs_. They are kept apart from the first values, rather
    /// than in a list per key, so that a thread that only grows makes the
    /// allocations it made before (a list per key costs one more for every
    /// key a step writes).
    std::map<std::tuple<std::string, std::string, uint64_t>, std::vector<json>> blob_variants_;
    /// The comparisons of a value with a value stored at its key, and the
    /// pairs of values they walked. Guarded by `mutex_`.
    std::uint64_t blob_comparisons_   = 0;
    std::uint64_t blob_values_walked_ = 0;
    // Keyed by (thread_id, parent_checkpoint_id) → ordered list of pending writes
    std::map<std::pair<std::string, std::string>, std::vector<PendingWrite>> pending_;
    std::unordered_set<std::string> managed_budget_obligations_;
    std::unordered_map<std::string, json> managed_budget_journals_;
    std::map<std::tuple<std::string, std::string, std::string>, json> managed_budget_effects_;
    std::map<std::tuple<std::string, std::string, std::string>, sp::runtime::Result> managed_budget_results_;
    struct ManagedBudgetBranchHead {
        std::string financial_storage_thread_id;
        std::string execution_thread_id;
        std::string checkpoint_id;
        std::string commitment;
        std::shared_ptr<const NativeGraphCheckpoint> native_history;
        bool valid = true;
    };
    const ManagedBudgetBranchHead& authenticate_managed_budget_branch_locked(
        const Checkpoint& source, const std::string& commitment) const;
    void validate_managed_budget_execution_locked(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const json& head) const;
    std::uint64_t next_save_token_ = 1;
    std::unordered_map<std::string, ManagedBudgetBranchHead> managed_budget_branch_heads_;
};

} // namespace neograph::graph
