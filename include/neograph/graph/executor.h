/**
 * @file graph/executor.h
 * @brief NodeExecutor — owns per-super-step node invocation.
 *
 * Extracted from GraphEngine::execute_graph so the three invocation
 * paths that used to be open-coded inside the super-step loop sit
 * behind named methods with their own invariants:
 *
 *   * run_one_async — single-node path. Handles replay lookup, retry,
 *     pending-write recording, state.apply_writes, trace append, and
 *     (on NodeInterrupt) a phase=NodeInterrupt checkpoint save via the
 *     coordinator. Rethrows the interrupt after the save.
 *   * run_parallel_async — fan-out via
 *     `asio::experimental::make_parallel_group`. Records per-worker
 *     pending writes, captures the first worker exception, and
 *     rethrows after every branch has finished. After the barrier,
 *     applies each result's writes + Command.updates to the shared
 *     state.
 *   * run_sends_async — dynamic fan-out. Every Send, one or many, runs
 *     on an isolated state copy (fresh init + restore + input apply) with
 *     retry, so a payload is visible only to its own Send (#389); several
 *     Sends run as a parallel group.
 *
 * The executor owns `execute_node_with_retry_async` — the innermost
 * retry loop with exponential backoff + NodeInterrupt pass-through.
 * Retry policies are resolved per node via a lookup callback supplied
 * by GraphEngine at construction; the executor itself is agnostic
 * about where the policy came from.
 *
 * Thread safety: all fan-out runs on whichever executor `co_await
 * asio::this_coro::executor` yields — typically GraphEngine's owned
 * thread_pool. Multiple concurrent executions against the same
 * NodeExecutor instance are safe iff the underlying GraphNode
 * subclasses are safe.
 *
 * 3.0 removed the sync `run_one`/`run_parallel`/`run_sends` twins and the
 * former process-wide executor. Sync callers drive the Asio coroutine peers
 * inline by default or through GraphEngine's opt-in thread_pool (see
 * graph_engine.cpp).
 */
#pragma once

#include <neograph/api.h>
#include <neograph/graph/types.h>
#include <neograph/graph/node.h>
#include <neograph/graph/compiler.h>
#include <neograph/graph/coordinator.h>
#include <neograph/graph/node_cache.h>
#include <neograph/graph/scheduler.h>

#include <asio/thread_pool.hpp>

#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace neograph::graph {

class GraphState;
class GraphRegistry;

/// Per-run metadata carried alongside ``GraphState`` through every
/// dispatch path. Defined in ``neograph/graph/engine.h``; forward-
/// declared here because ``executor.h`` is included by ``engine.h``
/// (a full ``#include`` would loop). The translation unit
/// (``graph_executor.cpp``) pulls in ``engine.h`` to see the layout.
struct RunContext;

namespace detail {
/// Where one node invocation sits in a super-step: its task id plus what the
/// retry loop needs to give every attempt its own effect namespace and to
/// record that an attempt started. Defined in graph_executor.cpp.
struct InvocationSlot;
/// #364 failure routing of one linked engine. Defined in failure_routing.h.
struct FailureRouting;
/// Node attempts dispatched off the orchestrator that are still running.
/// Defined in run_context_runtime.h.
class AttemptQuiescence;
/// #385: the super-step a batch of Sends belongs to. Defined in
/// run_context_runtime.h.
struct SendStep;
/// The mediated Tool effects of one node attempt (#364). Defined in
/// run_context_runtime.h.
class AttemptEffectLog;
/// The retry loop shared by run_one_async and the fan-out paths. Defined in
/// graph_executor.cpp.
struct AttemptsAccess;
}  // namespace detail

/**
 * @brief Stateless-per-call node invocation dispatcher.
 *
 * Holds only static configuration: the node map, the channel-def
 * layout (needed to re-init isolated Send states), and a retry-policy
 * lookup. Every dynamic concern — GraphState, CheckpointCoordinator,
 * replay map, step index, streaming callback — flows in through method
 * parameters so tests can drive individual invocations without
 * reconstructing the surrounding super-step.
 */
class NEOGRAPH_API NodeExecutor {
public:
    using RetryPolicyLookup = std::function<RetryPolicy(const std::string&)>;
    /// #364: a node's resolved attempt timeout in milliseconds, or none.
    using AttemptTimeoutLookup = std::function<std::optional<int>(const std::string&)>;

    /// @param nodes Map of node_name → GraphNode owned by the engine.
    ///              Must outlive this executor (engine owns both).
    /// @param channel_defs Channel layout used to initialize isolated
    ///                     states for Send execution.
    /// @param retry_policy_for Lookup called for each retry run; the
    ///                         executor has no opinion about fallback
    ///                         behavior — the callback is free to
    ///                         return a default policy.
    /// @param fan_out_pool Optional non-owning pool used for parallel
    ///                    fan-out (run_parallel_async and multi-Send
    ///                    run_sends_async). If nullptr, branches run
    ///                    on the current coroutine's executor — fine
    ///                    for single-thread async callers, but
    ///                    serializes CPU-bound fan-out.
    NodeExecutor(
        const std::map<std::string, std::unique_ptr<GraphNode>>& nodes,
        const std::vector<ChannelDef>& channel_defs,
        RetryPolicyLookup retry_policy_for,
        asio::thread_pool* fan_out_pool = nullptr,
        NodeCache* node_cache = nullptr);

    /// @brief Construct with a per-engine registry overlay.
    NodeExecutor(const std::map<std::string, std::unique_ptr<GraphNode>>& nodes,
                 const std::vector<ChannelDef>&                           channel_defs,
                 RetryPolicyLookup                                        retry_policy_for,
                 std::shared_ptr<const GraphRegistry>                     registry,
                 asio::thread_pool*                                       fan_out_pool = nullptr,
                 NodeCache*                                               node_cache   = nullptr);

    /**
     * @brief Execute a single node in the current super-step.
     *
     * On success: applies writes + command.updates to state, appends
     * node_name to trace, returns the NodeResult. Records a pending
     * write via coord BEFORE state.apply_writes, so a crash between
     * record and apply still leaves a replayable log.
     *
     * On NodeInterrupt: saves a phase=NodeInterrupt checkpoint with
     * barrier_state via coord, then rethrows.
     * On any other exception: propagates after the retry policy is
     * exhausted (execute_node_with_retry_async handles the retry loop
     * internally). Node dispatch and checkpoint I/O flow through
     * co_await so other coroutines on the same executor keep moving.
     */
    asio::awaitable<NodeResult> run_one_async(
        const std::string& node_name,
        int step,
        GraphState& state,
        const std::unordered_map<std::string, NodeResult>& replay,
        CheckpointCoordinator& coord,
        const std::string& parent_cp_id,
        const BarrierState& barrier_state,
        std::vector<std::string>& trace,
        const GraphStreamCallback& cb,
        StreamMode stream_mode,
        const RunContext& ctx);

    /// Inner retry loop with exponential backoff + NodeInterrupt
    /// short-circuit. Drives node->run(NodeInput) via co_await and uses
    /// asio::steady_timer.async_wait for backoff so
    /// the executor is not frozen during retry waits. NodeInterrupt +
    /// exception semantics preserved bit-for-bit; GCC-13-safe (catch
    /// block captures the exception via std::optional, co_await
    /// happens outside).
    ///
    /// Public so regression tests can drive it directly without
    /// reconstructing a full super-step.
    asio::awaitable<NodeResult> execute_node_with_retry_async(
        const std::string& node_name,
        GraphState& state,
        const GraphStreamCallback& cb,
        StreamMode stream_mode,
        const RunContext& ctx);

    /**
     * @brief Execute all `ready` nodes concurrently via
     * `asio::experimental::make_parallel_group` + wait_for_all.
     *
     * After every branch has finished: if any threw, the first
     * exception is rethrown; otherwise writes + command.updates from
     * each result are applied to the shared state in `ready` order,
     * trace is appended in `ready` order, and results are returned
     * in `ready` order so the caller can pair them with scheduler
     * routing decisions.
     *
     * If the first thrown exception is a NodeInterrupt, the offending
     * node's name is captured and a phase=NodeInterrupt checkpoint is
     * saved with `next_nodes={interrupted_node}` before rethrow —
     * matching run_one_async's behavior so resume re-enters on just
     * the interrupting node (replay skips the siblings that already
     * completed via pending_writes).
     */
    asio::awaitable<std::vector<NodeResult>> run_parallel_async(
        const std::vector<std::string>& ready,
        int step,
        GraphState& state,
        const std::unordered_map<std::string, NodeResult>& replay,
        CheckpointCoordinator& coord,
        const std::string& parent_cp_id,
        const BarrierState& barrier_state,
        std::vector<std::string>& trace,
        const GraphStreamCallback& cb,
        StreamMode stream_mode,
        const RunContext& ctx);

    /**
     * @brief Execute a list of Send requests accumulated this step.
     *
     * Every Send, whether the step dispatched one or several, runs its
     * target on an isolated state copy (fresh init + restore +
     * apply_input of its Send.input), with the target's retry policy:
     * each attempt has its own effect namespace (#364), and the payload
     * is visible only to that Send's attempts (#389). One Send runs
     * inline; several run via `asio::experimental::make_parallel_group`
     * on deferred workers. The returned writes are fanned back into the
     * shared state in Send order once every Send has finished; the
     * payloads themselves never reach it.
     *
     * Returns one StepRouting per Send-spawned task, in send order.
     * The caller merges these with the original ready-set's routings
     * before invoking the Scheduler so that per-task `Command.goto`
     * and the Send target's default outgoing edges flow into the next
     * super-step's routing decision (LangGraph parity).
     */
    asio::awaitable<std::vector<StepRouting>> run_sends_async(
        const std::vector<Send>& sends,
        int step,
        GraphState& state,
        const std::unordered_map<std::string, NodeResult>& replay,
        CheckpointCoordinator& coord,
        const std::string& parent_cp_id,
        std::vector<std::string>& trace,
        const GraphStreamCallback& cb,
        StreamMode stream_mode,
        const RunContext& ctx);

private:
    friend class GraphEngine;
    friend struct detail::AttemptsAccess;

    /// run_sends_async, also reporting which Sends failed as handled (#364):
    /// `failure_records[i]` is the failure record when Send i routes along
    /// its failure edge, and null otherwise. With `send_step`, a Send that
    /// interrupts saves a NodeInterrupt checkpoint that re-enters that step
    /// (#385); without it, the interrupt propagates without a checkpoint.
    asio::awaitable<std::vector<StepRouting>> run_sends_impl_async(
        const std::vector<Send>& sends,
        int step,
        GraphState& state,
        const std::unordered_map<std::string, NodeResult>& replay,
        CheckpointCoordinator& coord,
        const std::string& parent_cp_id,
        std::vector<std::string>& trace,
        const GraphStreamCallback& cb,
        StreamMode stream_mode,
        const RunContext& ctx,
        std::vector<json>* failure_records,
        const detail::SendStep* send_step = nullptr);

    /// Save the Before anchor checkpoint of a super-step that has no parent
    /// checkpoint and whose ready node returned Sends, and record the ready
    /// nodes' results as pending writes against it. The anchor re-enters the
    /// step, so its metadata carries the counters from before the step.
    asio::awaitable<std::string> save_send_step_anchor_async(
        const detail::SendStep& send_step,
        const std::string& anchor_node,
        int step,
        const GraphState& state,
        const CheckpointCoordinator& coord,
        const RunContext& ctx) const;

    /// Rebuild `step_state` holding the state the current super-step started
    /// from (`runtime->step_start->state`).
    void restore_step_start_state(
        GraphState& step_state,
        const GraphState& state,
        const RunContext& ctx,
        const char* missing_message) const;

    /// The retry loop. With a slot, every attempt runs under its own
    /// invocation scope and effect namespace and attempt k >= 1 first records
    /// that it started; without one, `ctx` is used as given.
    asio::awaitable<NodeResult> execute_attempts_async(
        const std::string& node_name,
        GraphState& state,
        const GraphStreamCallback& cb,
        StreamMode stream_mode,
        const RunContext& ctx,
        detail::InvocationSlot* slot);

    /// One attempt run as a dispatched unit (an attempt timeout, or a shared
    /// host scheduler): the body runs off the calling coroutine's executor. The
    /// attempt's outcome is left in the out parameters, which belong to the
    /// caller.
    asio::awaitable<void> run_dispatched_attempt_async(
        GraphNode* node,
        GraphState& state,
        const GraphStreamCallback& cb,
        const RunContext& ctx,
        detail::InvocationSlot* slot,
        std::string_view effect_namespace,
        const std::optional<int>& attempt_timeout,
        const std::string& node_name,
        int attempt,
        std::optional<NodeResult>& ok_result,
        std::exception_ptr& failure,
        std::shared_ptr<detail::AttemptEffectLog>& effects,
        bool& attempt_stopped,
        bool& attempt_timed_out);

    /// Initialize a clean GraphState using the engine's channel defs.
    /// Used by the Send path to build each target's isolated copy.
    void init_state(GraphState& state) const;

    /// Apply a JSON object of channel writes (by key) to an existing
    /// state. Silently skips unknown channel names.
    void apply_input(GraphState& state, const json& input) const;

    /// Emit a one-shot stderr warning the first time a fan-out of
    /// width >= 2 has run its branches one after another while no
    /// engine-owned worker pool is installed. `compile()` defaults to
    /// `set_worker_count(1)` for safety + sequential-path performance (see
    /// engine.h docs), so users who built a multi-Send / multi-edge graph of
    /// synchronous nodes and forgot to opt into a pool would silently see
    /// serial execution. Branches that suspend, such as coroutine nodes
    /// waiting on I/O, overlap on the one thread and are not reported: the
    /// caller asks only after the branches have run and found that their node
    /// bodies did not overlap. The flag
    /// is per-NodeExecutor — `set_worker_count(N>=2)` rebuilds the
    /// executor and resets the flag along with it. Suppress via env
    /// `NEOGRAPH_SUPPRESS_FANOUT_WARNING=1`.
    void maybe_warn_serial_fanout(std::size_t width) const;

    const std::map<std::string, std::unique_ptr<GraphNode>>& nodes_;
    const std::vector<ChannelDef>& channel_defs_;
    RetryPolicyLookup retry_policy_for_;
    std::shared_ptr<const GraphRegistry>                     registry_;
    asio::thread_pool* fan_out_pool_ = nullptr;
    NodeCache*         node_cache_   = nullptr;
    mutable std::atomic<bool> warned_serial_fanout_{false};
    /// #364: the engine's failure routing; null for an executor built
    /// outside an engine, and for a graph that has none (no per-node failure
    /// policy, failure edge or failure exit), whose runs then never read it.
    /// Owned by the engine, which outlives this executor.
    const detail::FailureRouting* failure_routing_ = nullptr;
    /// #364: each node's attempt timeout; empty means none for every node.
    AttemptTimeoutLookup attempt_timeout_for_;
    /// The engine's count of dispatched attempts still running; its
    /// destructor hands them its nodes. Null outside an engine.
    std::shared_ptr<detail::AttemptQuiescence> attempt_quiescence_;
    struct ResolvedChannels;
    std::shared_ptr<const ResolvedChannels> resolved_channels_;
};

/**
 * @brief Wait until no node attempt dispatched off its run's orchestrator is
 *        running anywhere in this process (#364, #367, #368).
 *
 * An attempt that ignored its cancellation past its stop deadline outlives the
 * run that timed it out (the run failed with NG.EffectUncertain). A host that
 * is about to exit, or to tear down what such a node uses, can wait for it
 * here. The Python binding does so at interpreter exit.
 *
 * @param timeout How long to wait; milliseconds::max() waits without a limit.
 * @return True when no dispatched attempt is running.
 */
NEOGRAPH_API bool wait_for_node_attempts(
    std::chrono::milliseconds timeout = std::chrono::milliseconds::max());

} // namespace neograph::graph
