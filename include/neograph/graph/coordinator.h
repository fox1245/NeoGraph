/**
 * @file graph/coordinator.h
 * @brief CheckpointCoordinator — owns the super-step checkpoint lifecycle.
 *
 * Pulled out of GraphEngine::execute_graph so the three intertwined
 * concerns that used to live there — snapshot write, resume-context
 * load, and pending-writes log — each sit behind named methods with
 * their own invariants. The coordinator is a thin, per-run wrapper
 * over a CheckpointStore + thread_id pair:
 *
 *   * save_super_step: build a Checkpoint, write it, return its id.
 *   * load_for_resume: pull the latest cp plus every pending write, and
 *     return a ResumeContext the engine can apply wholesale.
 *   * record_pending_write / clear_pending_writes: fine-grained progress
 *     log for partial-failure recovery.
 *
 * When the backing store is nullptr or the thread_id is empty, every
 * method is a safe no-op (save returns "", load returns an empty
 * ResumeContext). Callers no longer need to guard on both conditions at
 * every call site.
 *
 * The coordinator does NOT touch admin APIs (get_state, update_state,
 * fork) — those don't have a super-step boundary and continue to use
 * CheckpointStore directly on GraphEngine.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/graph/types.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/graph/scheduler.h>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace neograph { class HookRuntime; }
namespace sp { class NativeArchive; }

namespace neograph::graph {

class GraphState;
class CancelToken;
namespace detail {
struct SubgraphWriteJournal;
struct CoordinatorDeltaState;
struct CoordinatorDeltaAccess;
}

/// Per-attempt host identity and control inherited by checkpoint hook delivery.
struct CheckpointHookContext {
    std::string owner_scope;
    std::string run_id;
    std::string trace_id;
    std::shared_ptr<CancelToken> cancellation;
    std::optional<std::chrono::system_clock::time_point> parent_deadline;
};

/**
 * @brief Context needed to resume execution from the last saved snapshot.
 *
 * Populated by CheckpointCoordinator::load_for_resume(). When `have_cp`
 * is false, the caller should treat this as a "nothing to resume from"
 * signal and fall through to a fresh run.
 */
struct ResumeContext {
    bool have_cp = false;

    std::string checkpoint_id;
    json channel_values;         ///< Serialized GraphState at cp time.
    std::shared_ptr<const NativeGraphCheckpoint> native_history;
    json metadata;               ///< Checkpoint metadata including lifecycle guard.
    int start_step = 0;          ///< Phase-adjusted step to re-enter at.
    CheckpointPhase phase = CheckpointPhase::Completed;
    /// The checkpoint's current_node: for a Before checkpoint, the node whose
    /// interrupt_before gate saved it.
    std::string current_node;
    std::vector<std::string> next_nodes;

    /// Partially-completed super-step writes, keyed by task_id. The
    /// engine replays any task whose id is in this map instead of
    /// re-executing the node.
    std::unordered_map<std::string, NodeResult> replay_results;

    /// Barrier accumulators for in-flight AND-joins. Present since
    /// schema v2; empty for v1 blobs.
    BarrierState barrier_state;
    /// Exact loaded source retained for the standalone bank head commitment.
    std::shared_ptr<const Checkpoint> managed_budget_source;
};

/**
 * @brief The pending writes that resuming `checkpoint` replays (#390).
 *
 * The writes recorded under the checkpoint and, for a NodeInterrupt
 * checkpoint, the writes of its super-step recorded under its ancestors (the
 * step's parent checkpoint, an earlier interrupt of the same step), stopping
 * at a fork or migration boundary. The walk ends at the first ancestor that is
 * not an interrupt of the checkpoint's own step, such as the interrupt of an
 * earlier step that a later run on the thread started after (#600): the writes
 * recorded under it for the checkpoint's step are read, and the ones that
 * carry its own step are not. One per task id: the nearest checkpoint first,
 * and within a checkpoint the newest row of a task id (a step started again
 * from the same checkpoint leaves a row for every attempt). What
 * CheckpointCoordinator::load_for_resume() replays.
 */
NEOGRAPH_API std::vector<PendingWrite> resume_pending_writes(CheckpointStore& store,
                                                             const Checkpoint& checkpoint);

/**
 * @brief Record under `target` the pending writes that resuming `source`
 * replays (#390).
 *
 * `target` is a saved copy of `source` on another thread, such as a fork: it
 * has the same super-step and does not reach `source`'s ancestry. Resuming it
 * then replays the nodes and Sends that finished in the paused step, exactly
 * as resuming `source` does, instead of running them again. `source` keeps
 * its own writes.
 */
NEOGRAPH_API void copy_resume_pending_writes(CheckpointStore& store, const Checkpoint& source,
                                             const Checkpoint& target);

/// The awaitable form of copy_resume_pending_writes: the same rows, read and written through the store's
/// asynchronous calls, so that a coroutine does not hold its thread while the store works.
NEOGRAPH_API asio::awaitable<void> copy_resume_pending_writes_async(
    std::shared_ptr<CheckpointStore> store, Checkpoint source, Checkpoint target);

/**
 * @brief Per-run coordinator for checkpoint lifecycle operations.
 *
 * Value type; construct one at the top of execute_graph and let it go
 * out of scope when the run ends. Holds no state beyond the store
 * handle + thread_id.
 */
class NEOGRAPH_API CheckpointCoordinator {
public:
    /// @param store Checkpoint store (may be nullptr — everything is a no-op).
    /// @param thread_id Per-run thread identifier (may be empty — same effect).
    CheckpointCoordinator(std::shared_ptr<CheckpointStore> store,
                          std::string thread_id,
                          std::shared_ptr<::neograph::HookRuntime> hook_runtime = {},
                          CheckpointHookContext hook_context = {},
                          std::shared_ptr<sp::NativeArchive> native_archive = {},
                          std::shared_ptr<detail::SubgraphWriteJournal> native_journal = {},
                          bool portable_provider_history_without_archive = false);

    void set_managed_budget_lease(std::shared_ptr<OwnedManagedBudgetLease> lease);

    /// @return True iff a non-null store is wired up AND thread_id is non-empty.
    bool enabled() const noexcept { return store_ != nullptr && !thread_id_.empty(); }

    /**
     * @brief True when record_pending_write[_async] would store something: the
     * coordinator is enabled and the step is anchored to a committed parent
     * checkpoint. Hot callers test this first, so a run without checkpointing
     * does not build a coroutine frame per node just to return.
     */
    bool records_pending_writes(const std::string& parent_cp_id) const noexcept {
        return enabled() && !parent_cp_id.empty();
    }

    const std::shared_ptr<CheckpointStore>& store() const noexcept { return store_; }
    const std::string& thread_id() const noexcept { return thread_id_; }

    /**
     * @brief Write a super-step snapshot.
     * @return The new checkpoint id, or empty string when disabled.
     */
    std::string save_super_step(const GraphState& state,
                                const std::string& current_node,
                                const std::vector<std::string>& next_nodes,
                                CheckpointPhase phase,
                                int step,
                                const std::string& parent_id,
                                const BarrierState& barrier_state) const;

    /**
     * @brief Load the latest checkpoint + all pending writes attached to it.
     *
     * Computes the phase-adjusted start step: `before` / `node_interrupt`
     * re-enter AT cp.step (the node hadn't finished yet), `after` /
     * `completed` advance by +1 (routing already happened).
     */
    ResumeContext load_for_resume() const;

    /// Async peer of load_for_resume (Sem 3.7.5). Uses
    /// `load_latest_async` + `get_writes_async` on the store so the
    /// resume path doesn't block the io_context's worker.
    asio::awaitable<ResumeContext> load_for_resume_async() const;
    /**
     * @brief Load one exact checkpoint and its pending writes by ID.
     *
     * Unlike load_for_resume_async(), this never consults the latest
     * checkpoint. A found checkpoint must belong to this coordinator's
     * thread; a mismatch is rejected before a ResumeContext is returned.
     */
    asio::awaitable<ResumeContext> load_for_resume_by_id_async(
        std::string checkpoint_id) const;

    /**
     * @brief Durably record a completed node's writes under parent_cp_id.
     *
     * Must be called BEFORE the writes are applied to GraphState — a
     * crash between record and apply leaves a replayable log that
     * makes resume idempotent.
     */
    void record_pending_write(const std::string& parent_cp_id,
                              const std::string& task_id,
                              const std::string& task_path,
                              const std::string& node_name,
                              const NodeResult& nr,
                              int step) const;

    /**
     * @brief Drop the pending-writes log for a parent cp after its
     *        super-step has been successfully committed.
     *
     * Ordering matters: callers must have called save_super_step for a
     * fresh cp BEFORE invoking this. Clearing before saving would lose
     * data if a crash landed between the two calls.
     */
    void clear_pending_writes(const std::string& parent_cp_id) const;

    // ── Async peers (Stage 3 / Sem 3.6 incremental) ─────────────────────
    //
    // Each routes to the matching CheckpointStore::*_async so the
    // coroutine engine path doesn't block the io_context on
    // checkpoint I/O. Behaviour identical to the sync versions.

    asio::awaitable<std::string> save_super_step_async(
        const GraphState& state,
        const std::string& current_node,
        const std::vector<std::string>& next_nodes,
        CheckpointPhase phase,
        int step,
        const std::string& parent_id,
        const BarrierState& barrier_state) const;

    /// Internal extension used by subgraph execution to persist its cumulative
    /// write journal without changing CheckpointCoordinator's object layout.
    asio::awaitable<std::string> save_super_step_async(
        const GraphState& state,
        const std::string& current_node,
        const std::vector<std::string>& next_nodes,
        CheckpointPhase phase,
        int step,
        const std::string& parent_id,
        const BarrierState& barrier_state,
        const json& metadata,
        bool* store_committed = nullptr) const;

    /**
     * Persist one completed super-step, settle the prior pending-write bucket,
     * and return the exact deeply owned checkpoint only after both succeed.
     *
     * When `store_committed` is given it is set to true the moment the store's
     * commit has returned (before the checkpoint-published Hook starts), so a
     * caller that sees an exception knows whether the step was committed.
     * When `barrier` is false (interior step), stores configured with
     * `CheckpointDurability::AtBarriers` may defer the durability sync unless a
     * `CheckpointPublished` Hook forces a barrier.
     */
    asio::awaitable<Checkpoint> commit_super_step_async(
        const GraphState& state,
        const std::string& current_node,
        const std::vector<std::string>& next_nodes,
        int step,
        const std::string& parent_id,
        const BarrierState& barrier_state,
        const json& metadata = json(),
        bool* store_committed = nullptr,
        bool barrier = true) const;

    /**
     * commit_super_step_async for a caller that needs only the committed checkpoint's id: the checkpoint is
     * handed to the store as it is built, and no copy of it is made unless the checkpoint-published Hook or
     * `retained` needs it after the commit. `checkpoint_id` is assigned the id of the checkpoint this call
     * builds, before the store sees it (a caller that keeps one string across steps pays no allocation for
     * it); it names a committed checkpoint only when the call returns normally. When `retained` is given it
     * receives the exact checkpoint that was committed. `checkpoint_id` must not be the string passed as
     * `parent_id` (std::logic_error). When `barrier` is false, stores configured with
     * `CheckpointDurability::AtBarriers` may defer the durability sync unless a `CheckpointPublished` Hook
     * forces a barrier.
     */
    asio::awaitable<void> commit_super_step_id_async(
        const GraphState& state,
        const std::string& current_node,
        const std::vector<std::string>& next_nodes,
        int step,
        const std::string& parent_id,
        const BarrierState& barrier_state,
        const json& metadata,
        bool* store_committed,
        std::string& checkpoint_id,
        Checkpoint* retained = nullptr,
        bool barrier = true) const;

    asio::awaitable<void> record_pending_write_async(
        const std::string& parent_cp_id,
        const std::string& task_id,
        const std::string& task_path,
        const std::string& node_name,
        const NodeResult& nr,
        int step) const;

    asio::awaitable<void> clear_pending_writes_async(
        const std::string& parent_cp_id) const;

private:
    asio::awaitable<void> publish_checkpoint_async(const Checkpoint& checkpoint) const;
    void capture_state(Checkpoint& checkpoint, const GraphState& state) const;

    std::shared_ptr<CheckpointStore> store_;
    std::string thread_id_;
    std::shared_ptr<::neograph::HookRuntime> hook_runtime_;
    CheckpointHookContext hook_context_;
    std::shared_ptr<sp::NativeArchive> native_archive_;
    bool portable_provider_history_without_archive_ = false;
    std::shared_ptr<detail::SubgraphWriteJournal> native_journal_;
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease_;
    mutable std::shared_ptr<detail::CoordinatorDeltaState> delta_state_;
    bool native_memory_ = false;

    friend struct detail::CoordinatorDeltaAccess;
};

} // namespace neograph::graph
