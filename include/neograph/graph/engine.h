/**
 * @file graph/engine.h
 * @brief Main graph execution engine with super-step loop and HITL support.
 *
 * GraphEngine is the central orchestrator that compiles JSON graph definitions,
 * executes them using the Pregel BSP (Bulk Synchronous Parallel) model,
 * and provides checkpointing, state management, and Human-in-the-Loop APIs.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/graph/admin.h>
#include <neograph/graph/cancel.h>
#include <neograph/graph/channel_key.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/graph/compiler.h>
#include <neograph/graph/coordinator.h>
#include <neograph/graph/executor.h>
#include <neograph/graph/node.h>
#include <neograph/graph/node_cache.h>
#include <neograph/graph/provider_call_broker.h>
#include <neograph/tool_effect_broker.h>
#include <neograph/graph/registry.h>
#include <neograph/graph/run_context.h>
#include <neograph/graph/safe_point.h>
#include <neograph/graph/scheduler.h>
#include <neograph/graph/state.h>
#include <neograph/graph/store.h>
#include <neograph/graph/types.h>
#include <neograph/graph/validator.h>
#include <neograph/tool_dispatch.h>   // ToolGate (issue #89)
#include <neograph/tool_set.h>
#include <neograph/provider.h>

#include <asio/awaitable.hpp>
#include <asio/thread_pool.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace neograph {
class HookRuntime;
class RuntimeInterpositionController;
}
namespace neograph::graph {

class ValidatedTopology;
namespace detail {
struct SubgraphWriteJournal;
struct FailureRouting;
struct RecordedReplayAuthority;
struct StepDurabilityBarrier;
}  // namespace detail

/// Both execution evidence and the failed durable disposition remain visible.
class NEOGRAPH_API ManagedBudgetLeaseReleaseError final : public ProviderOutcomeError {
public:
    ManagedBudgetLeaseReleaseError(sp::runtime::Result outcome, std::exception_ptr execution_error,
                                  std::exception_ptr release_error)
        : ProviderOutcomeError("Managed budget lease release failed", std::move(outcome),
                               std::move(execution_error)),
          release_error_(std::move(release_error)) {}
    const std::exception_ptr& release_error() const noexcept { return release_error_; }
private:
    std::exception_ptr release_error_;
};

/**
 * @brief Construction-time configuration for a GraphEngine.
 *
 * This is the canonical path for new code: collect runtime dependencies and
 * policies first, then hand the complete configuration to GraphEngine::build().
 * The resulting engine is ready to run without a sequence of post-compile
 * setter calls.
 *
 * Existing GraphEngine::compile() and configuration setters remain supported.
 * compile() is a compatibility facade over build(), and the setters update the
 * same internal state represented here.
 */
struct EngineConfig {
    /// Provider, tools, model, and instructions used while factories create nodes.
    NodeContext node_context;

    /// Optional durable execution-state backend.
    std::shared_ptr<CheckpointStore> checkpoint_store;

    /// Optional cross-thread long-term memory exposed as RunContext::store.
    std::shared_ptr<Store> store;

    /// Optional override for the topology's default retry policy.
    std::optional<RetryPolicy> retry_policy;

    /// Per-node retry overrides applied before the first run. build() and
    /// link() throw std::invalid_argument for a name the graph has no node for.
    /// For a node whose definition declares a per-node policy
    /// (node_retry_policies, #364), an override may only tighten each field;
    /// see GraphEngine::set_node_retry_policy().
    std::map<std::string, RetryPolicy> node_retry_policies;

    /// Engine-wide tool policy, preserved across run() and resume().
    ToolGate tool_gate;

    /// Shared host admission boundary for every tool call made by this engine.
    /// Empty uses the conservative process-default controller.
    std::shared_ptr<ToolExecutionController> tool_execution_controller;

    /// Optional host-owned lifecycle runtime retained across every run and
    /// resume: checkpoint Hooks, and the tool Hooks of every tool call its
    /// nodes dispatch (see GraphEngine::set_hook_runtime).
    std::shared_ptr<::neograph::HookRuntime> hook_runtime;

    /// Fan-out worker count. One preserves the historical no-pool fast path.
    std::size_t worker_count = 1;

    /// Rules build() and link() validate the topology with. Program admission
    /// links with ValidationOptions::original_rules, the rules its bundles were
    /// sealed under.
    ValidationOptions validation;

    /// Print engine notices to stderr: validation lint from build() and link(),
    /// and the one-time "fan-out is executing serially" notice. Hosts that
    /// report through their own diagnostics, such as Program admission and
    /// runs, turn this off; validation errors still throw. A graph with a node
    /// that only Send or Command.goto starts gets lint E7 for it, because a
    /// definition declares no dynamic targets; turn this off there as well.
    bool stderr_notices = true;

    /// Pure, context-independent nodes whose results may be reused across
    /// executions. This is an explicit CacheScope::Reusable opt-in; use the
    /// two-argument set_node_cache_enabled() API for execution-local caching.
    /// Like every per-node setting, each name must be a node of the graph.
    std::set<std::string> cached_nodes;

    /// Global NodeCache entry bound. Zero preserves unbounded behavior.
    std::size_t node_cache_max_entries = 0;

    /// Explicit per-node cache policy. Unlike cached_nodes, this may opt
    /// into execution-local caching or a reusable context partition.
    /// Entries here take precedence over cached_nodes for the same node.
    /// Each key must be a node of the graph.
    std::map<std::string, CacheKeyPolicy> node_cache_policies;

    /// Controlled provider dispatch for built-in LLMCallNode instances.
    std::shared_ptr<::neograph::RuntimeInterpositionController> runtime_interposition;
    std::shared_ptr<sp::NativeArchive> native_history_archive;
    bool portable_provider_history_without_archive = false;

    /// #364: the free text a failure record may carry, for nodes whose retry
    /// policy opts in with `error_text: true`. Empty writes no text. See
    /// FailureTextRedactor.
    FailureTextRedactor failure_text_redactor;
};

/**
 * @brief Owned construction resources layered beside EngineConfig.
 *
 * Kept as a sibling type so ToolSet ownership and registry selection stay
 * separate from execution policy and NodeContext's borrowed input. Empty
 * resources preserve the legacy raw-tool and process-global registry behavior.
 * Supplying a GraphRegistry selects its built-in + engine-local palette instead;
 * this registry is snapshotted before compilation, so later registration cannot
 * affect the resulting engine. The ToolSet is selected when NodeContext::tools
 * is empty; supplying both nonempty collections is ambiguous and rejected.
 * ToolSet ownership transfers to the resulting engine, and the compiled graph
 * and engine retain ownership independently of these temporary resources.
 */
struct EngineResources {
    ToolSet                              tools;
    std::shared_ptr<const GraphRegistry> registry;
};

/**
 * @brief Optional persistence resources scoped to one run or resume call.
 *
 * Non-null members override the engine's configured persistence instance for
 * this operation only. Tools, registries, nodes, and engine configuration are
 * never changed.
 */
struct RunResources {
    std::shared_ptr<CheckpointStore> checkpoint_store;
    std::shared_ptr<Store> store;
    /// Optional invocation-scoped gate composed before the engine gate.
    std::optional<ToolGate> tool_gate;
    /// Optional invocation-scoped execution policy, including resume calls.
    /// Applies to mediated dispatch_tool_calls, not direct Tool::execute by native nodes.
    std::shared_ptr<ToolExecutionController> tool_execution_controller;
    /// Host broker for built-in provider calls in this invocation and subgraphs.
    /// Brokered calls require a nonempty thread_id to scope replay identity.
    /// Never mutates provider nodes on the shared engine.
    std::shared_ptr<ProviderCallBroker> provider_call_broker;
    /// Host broker for mediated Tool effects in this invocation and subgraphs.
    std::shared_ptr<ToolEffectBroker> tool_effect_broker;
    /// Exact grant identity attached to this invocation's mediated Tool calls.
    ToolEffectGrantIdentity tool_effect_grant;
    /// Optional lifecycle runtime for the tool Hooks of this invocation and
    /// its subgraphs. Replaces the engine's HookRuntime for tool calls, as a
    /// ToolExecutionContext::hook_runtime replaces llm::Agent's; checkpoint
    /// Hooks keep the engine's.
    std::shared_ptr<::neograph::HookRuntime> hook_runtime;
    /// Host-internal marker for observation-only recorded replays; callers leave this null.
    std::shared_ptr<const detail::RecordedReplayAuthority> recorded_replay_authority;
    /// Optional host-owned run-scoped artifact arena shared across WASM nodes/conditions.
    std::shared_ptr<void> artifact_arena;
};

/// One edge in a nested checkpoint lookup. Task IDs are the engine's stable
/// static/Send invocation IDs (for example, "s0:child").
struct SubgraphPathStep {
    std::string node_name;
    int parent_step = 0;
    std::string task_id;
    /// Pin a historical parent checkpoint rather than its latest checkpoint.
    std::string parent_checkpoint_id;
};

struct NestedCheckpoint {
    std::vector<std::string> graph_path;
    std::string thread_id;
    Checkpoint checkpoint;
};

/**
 * @brief Configuration for a graph execution run.
 */
struct RunConfig {
    std::string thread_id;                          ///< Thread ID for checkpoint association.
    json        input;                              ///< Initial channel writes (e.g., {"messages": [...]}).
    int         max_steps  = 50;                    ///< Safety limit for maximum super-steps per run.
    StreamMode  stream_mode = StreamMode::ALL;      ///< Which event types to emit during streaming.
    /// Full history input; when set, replaces only the messages channel.
    std::optional<std::vector<sp::Message>> provider_messages;
    std::shared_ptr<sp::NativeArchive> native_history_archive;
    bool portable_provider_history_without_archive = false;
    std::function<void(const sp::Event&)> on_provider_event;
    std::shared_ptr<ProviderOutcomes> provider_outcomes;
    std::shared_ptr<ProviderLoopHistory> provider_loop_history;

    /**
     * @brief Optional cooperative cancel handle (v0.3+).
     *
     * When set, the engine super-step loop polls
     * ``cancel_token->is_cancelled()`` between steps and bails with
     * ``CancelledException``. Each engine entry point forks an operation
     * child and binds only that child's ``cancellation_slot`` to its internal
     * work, so an in-flight LLM HTTP request gets aborted at the socket layer
     * without sharing one slot across concurrent runs.
     *
     * Default ``nullptr`` → no cancellation; existing behaviour
     * unchanged for callers that haven't opted in.
     */
    std::shared_ptr<CancelToken> cancel_token;

    /// Token accounting for this run (issue #88). Leave null and the engine
    /// makes one; pass your own to accumulate across several runs — e.g. a
    /// per-tenant budget that spans a whole conversation rather than one turn.
    /// Whatever ends up here is what ``RunResult::usage`` reports.
    std::shared_ptr<UsageAccumulator> usage;

    /// Optional hard model-token ceiling enforced by budget-aware nodes.
    std::uint64_t model_token_budget = 0;
    /// Enforce `model_token_budget` even when it is 0, so that a run granted no tokens sends no model call. Left
    /// false, 0 means no ceiling, as for every generic Core run. A Program run sets it to its grant's meaning.
    bool model_token_budget_bounded = false;
    /// Set by a node that crossed model_token_budget so the enclosing runtime can classify it.
    std::shared_ptr<std::atomic_bool> budget_exhausted;

    /**
     * @brief Auto-resume from latest checkpoint for ``thread_id`` (v0.3.1+).
     *
     * Default ``false`` keeps the historical behaviour: every run
     * starts from a fresh ``GraphState`` initialized by reducers and
     * overwritten by ``input``. Multi-turn callers carrying prior
     * conversation state through the input dict themselves see no
     * change.
     *
     * When ``true``:
     *
     * 1. The engine loads the latest checkpoint for ``thread_id`` (if
     *    one exists). The checkpoint's channel values seed
     *    ``GraphState`` instead of the per-channel initial values.
     * 2. ``input`` is then applied on top via the same reducer pipeline
     *    as a fresh run — so e.g. an APPEND ``messages`` channel grows
     *    by the new turn instead of being clobbered.
     * 3. The super-step loop starts at the entry node (``plan_start_step``)
     *    — this flag is for the multi-turn-chat use case where the
     *    previous run completed at ``__end__`` and the caller wants to
     *    add a new user message and re-run. For HITL resume from an
     *    interrupted run, use ``resume()`` / ``resume_async()`` instead.
     * 4. If no checkpoint exists for ``thread_id``, behaves as if the
     *    flag were unset (fresh run from ``input``). No error.
     * 5. If the latest checkpoint is a ``NodeInterrupt`` pause, the run
     *    does not resume it: the pause stays in the store, unanswered, and
     *    the run goes on from the state the paused step started from, one
     *    step later. A pause of this run is resumed on its own, with the
     *    pending writes of its own step (#600).
     *
     * Requires a configured ``CheckpointStore`` — without one the flag
     * is a no-op.
     */
    bool resume_if_exists = false;

};

/**
 * @brief A run-level ceiling on node retries (#364).
 *
 * One object is shared by every node, fan-out branch, Send and subgraph of
 * the runs it is passed to through RunMetadata::node_retry_ceiling. Before
 * each retry the executor takes one unit; when none is left, it stops
 * retrying that node with kind `ceiling`, and the node is routed along its
 * failure edge or fails the run. The Program runtime passes one per attempt
 * for RunBudget::max_node_retries and reports used() as
 * ProgramUsage::node_retries. A resumed attempt is not a retry and takes
 * nothing.
 */
class NodeRetryCeiling {
public:
    explicit NodeRetryCeiling(std::uint64_t limit) noexcept : limit_(limit) {}
    NodeRetryCeiling(const NodeRetryCeiling&) = delete;
    NodeRetryCeiling& operator=(const NodeRetryCeiling&) = delete;

    /// Take one retry. False, and nothing taken, when the ceiling is reached.
    bool try_take() noexcept {
        auto used = used_.load(std::memory_order_relaxed);
        while (used < limit_) {
            if (used_.compare_exchange_weak(used, used + 1, std::memory_order_acq_rel,
                                            std::memory_order_relaxed))
                return true;
        }
        return false;
    }
    std::uint64_t used() const noexcept { return used_.load(std::memory_order_acquire); }
    std::uint64_t limit() const noexcept { return limit_; }

private:
    std::uint64_t              limit_;
    std::atomic<std::uint64_t> used_{0};
};

/**
 * @brief Optional per-run metadata without changing the stable RunConfig ABI.
 *
 * The engine copies this metadata into RunContext and preserves it through
 * subgraphs. Python takes it as `neograph_engine.RunMetadata` on every run,
 * stream and resume entry point: the deadline (as `timeout_ms`), `trace_id`,
 * `run_id`, `owner_scope`, `budget_cancel_token` and `resume_interrupt_id`.
 * The scheduler, executor and retry-ceiling fields serve the Program runtime
 * and are not exposed.
 */
struct RunMetadata {
    std::optional<std::chrono::steady_clock::time_point> deadline;
    std::string trace_id;
    /// Durable Program run identity copied into RunContext for host journaling.
    std::string run_id;
    /// Stable owner/tenant scope copied into ToolExecutionContext identity.
    std::string owner_scope;
    /// Shared sibling-cancellation scope for budget-aware nodes.
    std::shared_ptr<CancelToken> budget_cancel_token;
    /// The host runs this graph on a scheduler it shares with other runs and
    /// its own timers (the Program runtime). Node bodies that block their
    /// thread should run elsewhere; the Python binding does. Copied into
    /// RunContext::shared_scheduler.
    bool shared_scheduler = false;
    /// #557: the executor a node attempt that needs its own worker runs on, on a strand of it (shared_scheduler, or
    /// an attempt timeout). The Program runtime sets it when the host gave it an executor, so that no node attempt
    /// needs the process-wide attempt pool, which is made of threads. A node body then runs on a thread of that
    /// executor and must not block it. Empty: the pool, as before. Copied into RunContext::dispatch_executor and
    /// inherited by subgraphs.
    asio::any_io_executor dispatch_executor;
    /// #364: the run-level retry ceiling; null means none. Subgraphs share
    /// their parent's.
    std::shared_ptr<NodeRetryCeiling> node_retry_ceiling;
    /// #388: on a resume from a NodeInterrupt checkpoint, the interrupt this
    /// resume answers: a PendingInterrupt::id of the paused step
    /// (RunResult::interrupt_id or one of RunResult::interrupts). Only that
    /// invocation receives the resume value; every other invocation of the
    /// step that paused runs without it and asks again with its own payload.
    /// Empty answers the step's single pending interrupt, or its first one
    /// when several are pending. A resume that names an interrupt that is not
    /// pending, or names one on a checkpoint that is not a NodeInterrupt
    /// pause, throws std::invalid_argument before anything runs. Subgraphs do
    /// not inherit it.
    std::string resume_interrupt_id;
};

/// @brief Normal, paused, or step-limited outcome of a successful run call.
enum class RunStatus {
    Completed,
    Interrupted,
    StepLimit,
    SafePoint,
    /// Nothing was ready, __end__ was never reached, and a barrier still held
    /// partial signals: the join can no longer fire (issue #357).
    BarrierStalled,
    /// A failure-exit node completed (#364): the run ended as failed with the
    /// node's declared code, at output["_neograph"]["failure_exit"].
    FailureExit,
};

/**
 * @brief Result of a graph execution run.
 *
 * ## ``output`` shape (issue #25)
 *
 * The canonical shape of ``output`` is **channels-wrapped**: each
 * channel value lives at ``output["channels"][<name>]["value"]``,
 * with sibling metadata such as ``["version"]``.
 *
 * ## ``version`` and ``global_version``
 *
 * A run has one write counter, shared by all its channels, that starts
 * at 0. Every channel write adds 1 to it and stamps the written channel
 * with the new value: the writes of the run input (one per input key that
 * names a declared channel), of the nodes and of a ``Command``'s updates
 * all count, and a write that leaves the value unchanged counts too.
 * ``output["channels"][<name>]["version"]`` is the counter's value at that
 * channel's last write, and ``output["global_version"]`` is its value
 * after the run's last write. So versions rise with every write and no two
 * channels share one, but a version is neither the number of writes the
 * channel received nor a super-step number (``Checkpoint::step`` is the
 * super-step). A channel that was never written has version 0, even when
 * it has an ``initial`` value. Checkpoints keep both numbers: a resumed
 * or forked run restores them and goes on counting from there, so the
 * numbers continue across a pause instead of starting over.
 *
 * Some compiled flows project additional **flat top-level keys** for
 * ergonomic access — e.g. ``react_graph`` exposes a synthetic
 * ``output["final_response"]`` so the README quickstart can read the
 * model's last reply with one bracket. These projections coexist with
 * the channels wrapper; the wrapper is always present and is the
 * source of truth.
 *
 * Use the ``channel<T>(name)`` accessor below to read a channel value
 * without committing to either shape — it checks the channels wrapper
 * first, then falls back to a flat top-level key with the same name.
 * That way the same call site works against ``GraphEngine::build``-
 * built graphs (channels-wrapped only) and ``react_graph``-built
 * graphs (channels-wrapped + flat-key projections) alike.
 */
struct RunResult {
    json        output;                             ///< Final serialized graph state. See struct docstring for shape details.
    bool        interrupted       = false;          ///< True if execution was interrupted (HITL).
    std::string interrupt_node;                     ///< Name of the node that triggered the interrupt.
    json        interrupt_value;                    ///< Value associated with the interrupt.
    std::string checkpoint_id;                      ///< ID of the last checkpoint saved.
    /// One entry per node execution that completed, in the order the engine
    /// applied the results. Super-steps come in order; within a step the ready
    /// nodes come in ready order, then the Sends in the order they were emitted
    /// (the ready nodes' order, then each node's own), whatever order the
    /// executions finished in. A Send execution is listed as "<target>[send]".
    /// A step that paused lists nothing. A resumed run lists the steps after
    /// its checkpoint, the re-entered step whole with its replayed executions.
    /// A subgraph is one entry; its inner nodes are not listed.
    std::vector<std::string> execution_trace;

    /// Token usage for the whole run, subgraphs included (issue #88). Zero for
    /// a graph that made no LLM calls — not an error, just nothing to count.
    ///
    /// A graph-managed bank spans checkpoint/resume operations; its actual
    /// nullable reports remain cumulative and never include conservative holds.
    /// Caller-supplied banks retain the caller's own lifetime/accounting scope.
    ///
    /// For cost accounting that survives retries, hand the engine your own
    /// accumulator via ``RunConfig::usage``: it outlives the failed attempt
    /// because it is yours and the engine only borrows it.
    ///
    /// @see UsageAccounting.ACrashedAttemptIsInvisibleToRunResult
    /// @see UsageAccounting.ACallerSuppliedAccumulatorSeesTheCrashedAttempt
    sp::Usage usage;
    std::vector<sp::Message> native_messages;
    std::vector<sp::runtime::Result> provider_outcomes;

    /// #388: the id of the NodeInterrupt this result reports (interrupt_node,
    /// interrupt_value): the first pending interrupt of the paused step, and
    /// the one a resume answers unless it names another. Empty for an
    /// interrupt_before or interrupt_after pause.
    std::string interrupt_id;
    /// #388: every NodeInterrupt of the paused step, in ready order and then
    /// Send order; the first is the one this result reports. Empty unless
    /// the run paused on a NodeInterrupt.
    std::vector<PendingInterrupt> interrupts;

    /// True only when execution stopped at RunConfig::max_steps while work
    /// remained ready. The status is stored in output rather than as a data
    /// member so adding this query does not change RunResult's binary layout.
    inline bool max_steps_exhausted() const noexcept {
        if (!output.is_object()) return false;
        const auto metadata = output["_neograph"];
        return metadata.is_object() && metadata.value("max_steps_exhausted", false);
    }

    /// True only when a host-owned request stopped the run at a durable boundary.
    inline bool safe_point_reached() const noexcept {
        if (!output.is_object()) return false;
        const auto metadata = output["_neograph"];
        return metadata.is_object() && metadata.value("safe_point", false);
    }

    /// True when the run stopped with nothing ready and __end__ never reached
    /// while a barrier still held partial signals. The stalled joins are listed
    /// at output["_neograph"]["barrier_stalled"] as {node, wait_for, received,
    /// missing} objects.
    inline bool barrier_stalled() const noexcept {
        if (!output.is_object()) return false;
        const auto metadata = output["_neograph"];
        return metadata.is_object() && metadata.contains("barrier_stalled");
    }

    /// True when a failure-exit node completed (#364). The node and its
    /// declared code are at output["_neograph"]["failure_exit"] as
    /// {"node", "code"}; the code is NG.Aborted when the node declares none.
    inline bool failure_exited() const noexcept {
        if (!output.is_object()) return false;
        const auto metadata = output["_neograph"];
        return metadata.is_object() && metadata.contains("failure_exit");
    }

    /// @brief Return a typed outcome without changing the legacy result layout.
    RunStatus status() const noexcept {
        if (interrupted) return RunStatus::Interrupted;
        if (safe_point_reached()) return RunStatus::SafePoint;
        if (max_steps_exhausted()) return RunStatus::StepLimit;
        if (failure_exited()) return RunStatus::FailureExit;
        if (barrier_stalled()) return RunStatus::BarrierStalled;
        return RunStatus::Completed;
    }

    /// @brief Read a channel value as type ``T`` (issue #25).
    ///
    /// Looks up the value in ``output``. Tries the canonical
    /// channels-wrapped path first
    /// (``output["channels"][name]["value"]``); falls back to a flat
    /// top-level key (``output[name]``) for graphs that project flat
    /// keys such as ``react_graph``'s ``final_response``.
    ///
    /// @throws json::out_of_range if no channel with that name exists
    /// in either shape.
    /// @throws json::type_error if the channel exists but its value
    /// cannot be converted to ``T`` (delegated to ``json::get<T>``).
    ///
    /// @tparam T One of the types ``json::get<T>`` is specialised for
    ///         — ``int``, ``long``, ``double``, ``std::string``,
    ///         ``bool``, ``json``, etc. See ``json.h``.
    template <typename T>
    T channel(const std::string& name) const {
        return channel_raw(name).get<T>();
    }

    /// @brief Read a channel using a reusable typed key.
    template <typename T>
    T channel(const ChannelKey<T>& key) const {
        return channel<T>(key.name());
    }

    /// @brief Read a typed channel when present, preserving conversion errors.
    template <typename T>
    std::optional<T> try_channel(const ChannelKey<T>& key) const {
        if (!has_channel(key.name())) return std::nullopt;
        return channel(key);
    }

    /// @brief Read a channel value as a raw ``json`` node (issue #25).
    ///
    /// Same lookup rules as ``channel<T>`` — channels-wrapped first,
    /// flat top-level key as fallback. Returns the underlying json so
    /// the caller can walk arrays / objects without committing to a
    /// scalar conversion.
    ///
    /// @throws json::out_of_range if no channel with that name exists
    /// in either shape.
    json channel_raw(const std::string& name) const {
        if (output.contains("channels") && output["channels"].contains(name)) {
            const auto wrapped = output["channels"][name];
            if (wrapped.contains("value")) return wrapped["value"];
        }
        if (output.contains(name)) return output[name];
        throw json::out_of_range(
            "RunResult::channel: no such channel '" + name + "' in output "
            "(checked output[\"channels\"][\"" + name + "\"][\"value\"] and output[\"" + name + "\"])");
    }

    /// @brief Test whether a channel value exists in either shape.
    ///
    /// True if either the channels-wrapped path or a flat top-level
    /// key with the same name resolves. Useful as a guard before
    /// ``channel<T>`` when the graph may or may not have written the
    /// channel (e.g. early HITL interrupt before a node ran).
    bool has_channel(const std::string& name) const noexcept {
        if (output.contains("channels") && output["channels"].contains(name)
            && output["channels"][name].contains("value")) {
            return true;
        }
        return output.contains(name);
    }
};

/**
 * @brief Super-step loop execution engine for graph-based agent workflows.
 *
 * GraphEngine compiles a JSON graph definition into an executable workflow,
 * then runs it using the Pregel BSP model. Key capabilities:
 *
 * - **Parallel execution**: Multiple independent nodes run concurrently on an
 *   engine-owned `asio::thread_pool`; sync and async entry points share it.
 * - **Checkpointing**: Full state snapshots at every super-step for time-travel.
 * - **HITL**: interrupt_before/after + resume() for human-in-the-loop workflows.
 * - **Send/Command**: Dynamic fan-out and routing overrides from nodes.
 * - **Retry policies**: Per-node exponential backoff on failure.
 *
 * ## Thread safety
 *
 * After `build()` or `link()` returns, the graph definition (nodes, edges, channels)
 * is treated as immutable. A single GraphEngine instance is therefore safe
 * to share across user threads that invoke `run()` / `run_stream()` /
 * `resume()` concurrently with **distinct `thread_id`s** — each call
 * constructs its own GraphState and the bundled InMemoryCheckpointStore
 * is mutex-guarded. This lets you host multi-tenant agent workloads on a
 * shared engine without an external async runtime; just dispatch onto
 * `std::async`, a thread pool, or your existing event loop's worker.
 *
 * Caveats:
 * - Configuration setters (`set_*`, `own_tools`) are construction-time only:
 *   call them before publishing the engine to any execution or admin thread.
 * - On this engine, administration (state/history reads, update, fork)
 *   and execution are mutually exclusive. An admin operation rejects with
 *   `std::logic_error` while any run/resume is in flight; a run/resume rejects
 *   while administration is in progress. This conservative engine-wide
 *   policy prevents same-thread checkpoint races without a mutex on each
 *   super-step. Drain/cancel and await a run before retrying administration.
 * - Concurrent executions on the **same** `thread_id` still produce
 *   unspecified checkpoint interleaving. Different engines using the
 *   same CheckpointStore are outside this engine's admission boundary;
 *   serialize those at the host.
 * - Custom `GraphNode` subclasses must be stateless or self-synchronized.
 *   Node instances are owned by the engine and shared across all runs.
 * - User-provided `CheckpointStore` / `Store` / `Provider` / `Tool`
 *   implementations must be thread-safe.
 *
 * @code
 * EngineConfig engine_config;
 * engine_config.node_context = context;
 * engine_config.checkpoint_store = checkpoint_store;
 * auto engine = GraphEngine::build(graph_json, std::move(engine_config));
 * RunConfig config;
 * config.thread_id = "session-1";
 * config.input = {{"messages", json::array({{{"role","user"},{"content","Hello"}}})}};
 * auto result = engine->run(config);
 * @endcode
 *
 * @see RunConfig, RunResult, GraphNode
 *
 * @note New code can obtain state-administration operations through admin().
 * The corresponding methods remain on GraphEngine for compatibility. Pass all
 * construction policy through EngineConfig and EngineResources; setters remain
 * supported but are configuration, not runtime control.
 */
class NEOGRAPH_API GraphEngine {
public:
    /// A node attempt that ignored its cancellation past its stop deadline
    /// (#364) can outlive its run and this engine; it keeps the node it runs,
    /// and the tools the engine owns, until it finishes. The destructor does
    /// not wait for it.
    ~GraphEngine();

    void set_native_history_archive(std::shared_ptr<sp::NativeArchive> archive) {
        native_history_archive_ = std::move(archive);
    }
    void set_portable_provider_history_without_archive(bool enabled) noexcept {
        portable_provider_history_without_archive_ = enabled;
    }
    /**
     * @brief Link an already compiled graph into a configured runtime.
     *
     * This is the canonical runtime boundary for callers that explicitly run
     * GraphCompiler and inspect or transform the resulting CompiledGraph. It
     * performs semantic validation, consumes the graph by move, and applies
     * every EngineConfig option without parsing the source JSON again.
     *
     * Translation round-trip verification requires the original JSON and is
     * therefore performed by build() before it delegates here. Callers using
     * link() directly are responsible for calling GraphCompiler::verify_roundtrip
     * when they need that source-to-IR guarantee.
     *
     * EngineConfig::node_context is ignored because CompiledGraph already owns
     * its instantiated nodes. The remaining runtime configuration is applied.
     *
     * @param graph Compiled graph to consume.
     * @param config Runtime configuration applied before the engine is returned.
     * @return A configured GraphEngine ready for execution.
     * @throws std::runtime_error If semantic validation fails in strict mode.
     */
    static std::unique_ptr<GraphEngine> link(CompiledGraph graph, EngineConfig config = {});

    /**
     * @brief Link with owned tools and a per-engine registry overlay.
     *
     * Directly compiled graphs already retain their NodeContext ToolSet.
     * The canonical build() overload also binds the registry automatically.
     */
    static std::unique_ptr<GraphEngine> link(CompiledGraph   graph,
                                             EngineConfig    config,
                                             EngineResources resources);

    /** Link an engine permanently bound to one exact host generation. */
    static std::unique_ptr<GraphEngine> link(
        CompiledGraph graph,
        EngineConfig config,
        EngineResources resources,
        GraphGenerationIdentity generation);

    /**
     * @brief Instantiate and link a topology already proven semantically valid.
     */
    static std::unique_ptr<GraphEngine> link(ValidatedTopology topology,
                                             EngineConfig config = {});

    /// @brief Validated topology link with owned resources and local registry.
    static std::unique_ptr<GraphEngine> link(ValidatedTopology topology,
                                             EngineConfig config,
                                             EngineResources resources);

    /**
     * @brief Build a ready-to-run engine from one construction-time config.
     *
     * New code should prefer this entry point when it needs runtime Store,
     * retry, worker, cache, or tool-gate configuration. It applies every option
     * before returning the engine, avoiding a partially configured interval.
     *
     * @param definition JSON graph definition.
     * @param config Node construction context and engine runtime configuration.
     * @return A configured GraphEngine ready for execution.
     * @throws std::runtime_error If the graph definition is invalid.
     */
    static std::unique_ptr<GraphEngine> build(const json& definition, EngineConfig config);

    /**
     * @brief Build with owned tools and a local-first registry.
     *
     * resources.tools is selected when NodeContext::tools is empty.
     * Supplying both nonempty ToolSets is rejected as ambiguous.
     */
    static std::unique_ptr<GraphEngine> build(const json&     definition,
                                               EngineConfig    config,
                                               EngineResources resources);

    /**
     * @brief Build using strict topology validation when schema_version is
     *        missing or zero.
     *
     * The caller's JSON is not mutated. Existing malformed or unsupported
     * schema_version values are preserved so the compiler reports them rather
     * than silently replacing them.
     */
    static std::unique_ptr<GraphEngine> build_strict(const json& definition,
                                                      EngineConfig config);

    /// @brief Strict build overload with owned tools and a local registry.
    static std::unique_ptr<GraphEngine> build_strict(const json&     definition,
                                                      EngineConfig    config,
                                                      EngineResources resources);

    /**
     * @brief Compile a graph from a JSON definition.
     *
     * Parses the JSON graph definition, creates nodes via NodeFactory,
     * resolves edges and conditions, and returns a ready-to-run engine.
     *
     * @param definition JSON graph definition (nodes, edges, channels, etc.).
     * @param default_context Default NodeContext providing provider, tools, model.
     * @param store Optional checkpoint store for persistence (nullptr = no checkpointing).
     * @return A compiled GraphEngine ready for execution.
     * @throws std::runtime_error If the graph definition is invalid.
     *
     * @note Compatibility facade. This overload retains its original signature
     *       and behavior and delegates to build().
     */
    static std::unique_ptr<GraphEngine> compile(
        const json& definition,
        const NodeContext& default_context,
        std::shared_ptr<CheckpointStore> store = nullptr);

    /**
     * @brief Execute the graph synchronously (blocking).
     *
     * Thread-safe across distinct `thread_id`s on a shared engine instance:
     * dispatch via `std::async`, a thread pool, or any executor. See the
     * class-level "Thread safety" notes for caveats.
     *
     * @param config Run configuration with thread ID, input, and limits.
     * @return Execution result with final state and metadata.
     */
    RunResult run(const RunConfig& config);

    /// Execute with optional C++ deadline and trace metadata. RunMetadata is
    /// separate from RunConfig to preserve the latter's stable ABI.
    RunResult run(const RunConfig& config, const RunMetadata& metadata);

    /**
     * @brief Async peer of run() — returns an awaitable yielding the result.
     *
     * Callers driving an io_context can `co_await engine->run_async(cfg)`
     * alongside other coroutines (typically multiple concurrent agents).
     * The super-step loop, node dispatch, checkpoint I/O, parallel
     * fan-out, and retry backoff are all coroutine-native (3.0) — the
     * caller's executor is never blocked by engine work.
     *
     * The config is taken **by value** so the awaitable owns its own
     * copy in the coroutine frame. This makes the common
     * `asio::co_spawn(io.get_executor(), engine->run_async(stack_cfg),
     * use_future)` shape safe — `stack_cfg` may go out of scope before
     * the awaitable resolves without dangling-referencing the config.
     *
     * @param config Run configuration (moved into the coroutine frame).
     * @return Awaitable yielding the execution result.
     */
    asio::awaitable<RunResult> run_async(RunConfig config);

    /// Async peer that preserves the supplied C++ run metadata.
    asio::awaitable<RunResult> run_async(RunConfig config, RunMetadata metadata);

    /// Async non-streaming run with invocation-scoped persistence and provider policy.
    asio::awaitable<RunResult> run_async(
        RunConfig config, RunMetadata metadata, RunResources resources);

    /**
     * @brief Execute the graph with streaming event callbacks.
     * @param config Run configuration.
     * @param cb Callback invoked for each graph event (filtered by config.stream_mode).
     * @return Execution result.
     */
    RunResult run_stream(const RunConfig& config,
                         const GraphStreamCallback& cb);

    /// Streaming execution with optional C++ deadline and trace metadata.
    RunResult run_stream(const RunConfig& config,
                         const GraphStreamCallback& cb,
                         const RunMetadata& metadata);

    /// Async peer of run_stream — non-blocking coroutine surface.
    /// `config` and `cb` are taken by value for the same reason as
    /// run_async() — see that overload's docstring.
    asio::awaitable<RunResult> run_stream_async(
        RunConfig config, GraphStreamCallback cb);

    /// Async streaming peer that preserves the supplied C++ run metadata.
    asio::awaitable<RunResult> run_stream_async(
        RunConfig config, GraphStreamCallback cb, RunMetadata metadata);

    /// Async streaming peer with per-operation persistence overrides.
    asio::awaitable<RunResult> run_stream_async(
        RunConfig config,
        GraphStreamCallback cb,
        RunMetadata metadata,
        RunResources resources);

    /** Execute normally until a one-shot host request captures a safe point. */
    asio::awaitable<RunResult> run_until_safe_point_async(
        RunConfig config,
        std::shared_ptr<GraphSafePointRequest> request,
        GraphStreamCallback cb = {},
        RunMetadata metadata = {},
        RunResources resources = {});

    /**
     * @brief Resume execution from a HITL interrupt.
     *
     * Loads the last checkpoint for the given thread, applies the resume
     * value, and continues execution from the interrupted node.
     *
     * @param thread_id Thread ID of the interrupted session.
     * @param resume_value Optional value to inject before resuming (e.g.,
     *        human input). It reaches RunContext::resume_value of the one
     *        invocation the resume answers, in the step it re-enters: the
     *        node or Send that raised NodeInterrupt, or the node an
     *        interrupt_before gate held. No other node sees it (#393).
     * @param cb Optional streaming callback.
     * @return Execution result after resumption.
     */
    RunResult resume(const std::string& thread_id,
                     const json& resume_value = json(),
                     const GraphStreamCallback& cb = nullptr);

    /**
     * @brief Resume while preserving caller cancellation settings.
     *
     * `config.thread_id` identifies the interrupted session. Input is ignored;
     * the latest checkpoint remains the source of resumed graph state.
     */
    RunResult resume(const RunConfig&           config,
                     const json&                resume_value = json(),
                     const GraphStreamCallback& cb           = nullptr);

    /// Resume with metadata for this new execution attempt. Deadlines are not
    /// checkpointed because an absolute deadline from a previous attempt may be
    /// stale; callers intentionally provide a fresh RunMetadata value.
    RunResult resume(const RunConfig&           config,
                     const json&                resume_value,
                     const GraphStreamCallback& cb,
                     const RunMetadata&         metadata);

    /// Async peer of resume — non-blocking coroutine surface.
    /// All arguments are copied before this function returns, so the returned
    /// awaitable does not borrow the caller's strings, JSON, or callback object.
    /// Objects referenced by the callback's captures remain caller-owned.
    asio::awaitable<RunResult> resume_async(
        const std::string& thread_id,
        const json& resume_value = json(),
        const GraphStreamCallback& cb = nullptr);

    /// Async peer of the RunConfig-preserving resume overload.
    asio::awaitable<RunResult> resume_async(RunConfig           config,
                                             json                resume_value = json(),
                                             GraphStreamCallback cb           = nullptr);

    /// Async resume peer with caller-supplied execution metadata.
    asio::awaitable<RunResult> resume_async(RunConfig           config,
                                             json                resume_value,
                                             GraphStreamCallback cb,
                                             RunMetadata          metadata);

    /// Async resume peer with metadata and invocation-scoped resources.
    asio::awaitable<RunResult> resume_async(RunConfig           config,
                                             json                resume_value,
                                             GraphStreamCallback cb,
                                             RunMetadata          metadata,
                                             RunResources        resources);


    /**
     * @brief Resume from one exact checkpoint ID.
     *
     * The requested checkpoint must exist and belong to config.thread_id.
     * This path never substitutes a newer checkpoint.
     */
    RunResult resume_from(
        RunConfig config,
        std::string checkpoint_id,
        json resume_value = {},
        GraphStreamCallback cb = {},
        RunMetadata metadata = {},
        RunResources resources = {});

    /// Async exact-checkpoint resume. Every argument is owned by its coroutine.
    asio::awaitable<RunResult> resume_from_async(
        RunConfig config,
        std::string checkpoint_id,
        json resume_value = {},
        GraphStreamCallback cb = {},
        RunMetadata metadata = {},
        RunResources resources = {});

    /** Exact resume peer that may stop at the next requested safe point. */
    asio::awaitable<RunResult> resume_from_until_safe_point_async(
        RunConfig config,
        std::string checkpoint_id,
        std::shared_ptr<GraphSafePointRequest> request,
        json resume_value = {},
        GraphStreamCallback cb = {},
        RunMetadata metadata = {},
        RunResources resources = {});

    /// @brief Borrow the state-administration facade for this engine.
    GraphAdmin admin() noexcept;

    // ── State inspection & manipulation (LangGraph Checkpointer API) ──

    /**
     * @brief Get the current state for a thread.
     * @param thread_id Thread ID to look up.
     * @return Serialized state JSON, or std::nullopt if no checkpoint exists.
     */
    std::optional<json> get_state(const std::string& thread_id) const;

    /**
     * @brief Get the checkpoint history for a thread (time-travel).
     * @param thread_id Thread ID to look up.
     * @param limit Maximum number of checkpoints to return (default: 100).
     * @return Vector of Checkpoint objects, newest first.
     */
    std::vector<Checkpoint> get_state_history(const std::string& thread_id,
                                              int limit = 100) const;

    /// Inspect a descendant's checkpoint by graph path and exact node invocation.
    /// Pass the run-scoped root store if it overrode the engine's configured store.
    /// Returns nullopt for an absent checkpoint; rejects stateless paths and
    /// mismatched checkpoint IDs instead of reading another thread's state.
    std::optional<NestedCheckpoint> inspect_nested_checkpoint(
        const std::string& root_thread_id,
        const std::vector<SubgraphPathStep>& path,
        std::shared_ptr<CheckpointStore> run_checkpoint_store = {}) const;

    /**
     * @brief Update the state for a thread by applying channel writes.
     *
     * Loads the latest checkpoint, applies the writes, and saves a new checkpoint.
     * Useful for injecting state externally (e.g., from a UI).
     *
     * @param thread_id Thread ID to update.
     * @param channel_writes JSON object of channel_name -> value pairs to write.
     * @param as_node Optional node name to attribute the update to (for tracing).
     */
    void update_state(const std::string& thread_id,
                      const json& channel_writes,
                      const std::string& as_node = "");

    /**
     * @brief Update state with ordered writes that preserve ChannelWrite modes.
     *
     * Unlike the JSON keyed form, this overload applies repeated channel writes
     * in order and honors explicit overwrite intent.
     */
    void update_state_writes(const std::string& thread_id,
                             const std::vector<ChannelWrite>& channel_writes,
                             const std::string& as_node = "");

    /**
     * @brief Fork a thread, creating a new thread from an existing checkpoint.
     *
     * Copies the specified checkpoint (or the latest) to a new thread ID,
     * enabling branching execution paths.
     * resume(new_thread_id) continues the copied checkpoint's pending nodes.
     * A completed __end__ continuation executes nothing when resumed; editing
     * its state does not schedule new work. To re-execute pending work, fork an
     * exact earlier checkpoint from get_state_history() that still has nodes.
     * A new user turn instead requires run() with resume_if_exists enabled.
     * In-memory branches share the original live managed bank and pinned ceiling.
     * A bounded durable managed-bank branch requires a real shared host bank or
     * Program journal supplied at the original invocation; otherwise fork refuses
     * before creating a checkpoint or effect. Unbounded durable forks are unchanged.
     *
     * @param source_thread_id Thread to fork from.
     * @param new_thread_id Thread ID for the new fork.
     * @param checkpoint_id Specific checkpoint to fork from (empty = latest).
     * @return The checkpoint ID of the forked state.
     */
    std::string fork(const std::string& source_thread_id,
                     const std::string& new_thread_id,
                     const std::string& checkpoint_id = "");

    // ── Configuration ──


    /**
     * @brief Set the checkpoint persistence store.
     * @param store Checkpoint store implementation.
     */
    void set_checkpoint_store(std::shared_ptr<CheckpointStore> store);

    /**
     * @brief Set the cross-thread shared memory store.
     * @param store Store implementation for cross-thread data sharing.
     * @see Store, InMemoryStore
     */
    void set_store(std::shared_ptr<Store> store);

    /**
     * @brief Intercept every tool call before it runs (issue #89).
     *
     * A gate returns Allow (optionally rewriting the arguments), Deny (the
     * model is told why) or Interrupt (pause and ask a human). It is consulted
     * for every call in a batch **before any tool runs**, so an Interrupt has
     * no side effects to undo and the resumed node cannot double-apply a
     * sibling's effects. Reaches both dispatch paths — graph nodes and
     * llm::Agent — because they share one dispatcher (issue #87).
     *
     * **It lives on the engine, not on RunConfig, and that is deliberate.**
     * `resume()` builds its own RunConfig internally, so a per-run gate would
     * vanish the moment a human answered the very prompt it raised — the
     * dangerous tool would then run unchecked, with the caller believing they
     * had a permission system. A policy that disappears exactly when it is
     * being exercised is worse than no policy. Set it once, here, and it holds
     * for every run and every resume on this engine.
     *
     * @code
     * engine->set_tool_gate([](ToolCall call, ToolGateContext gctx)
     *         -> asio::awaitable<ToolDecision> {
     *     if (call.name != "shell") co_return ToolDecision::allow();
     *     if (!gctx.resume_value)
     *         co_return ToolDecision::interrupt("shell needs approval",
     *                                           json::parse(call.arguments));
     *     if (gctx.resume_value->value("approved", false))
     *         co_return ToolDecision::allow();
     *     co_return ToolDecision::deny("the human said no");
     * });
     * @endcode
     */
    void set_tool_gate(ToolGate gate) { tool_gate_ = std::move(gate); }

    /// Set the shared host resource-admission boundary for tools. Like the
    /// gate, this survives run() and resume(); configure before concurrent use.
    void set_tool_execution_controller(
        std::shared_ptr<ToolExecutionController> controller) {
        tool_execution_controller_ = std::move(controller);
    }

    /// Set the host-owned lifecycle runtime: checkpoint publication, and the
    /// BeforeToolExecution/AfterToolExecution Hooks of every tool call a node
    /// makes through dispatch_tool_calls (tool_dispatch, the plan-and-execute
    /// executor, the deep-research researcher, host nodes using
    /// make_tool_execution_context). RunResources::hook_runtime replaces it for
    /// the tool calls of one run. Configure before concurrent run() or resume()
    /// calls.
    void set_hook_runtime(std::shared_ptr<::neograph::HookRuntime> runtime) {
        hook_runtime_ = std::move(runtime);
    }

    /// Opt into controlled LLM dispatch for built-in LLMCallNode instances.
    /// Custom nodes and direct Provider calls remain explicitly unmanaged.
    void set_runtime_interposition(
        std::shared_ptr<::neograph::RuntimeInterpositionController> controller);

    /**
     * @brief Get the cross-thread shared memory store.
     * @return Shared pointer to the Store, or nullptr if not set.
     */
    std::shared_ptr<Store> get_store() const { return store_; }

    /**
     * @brief Set the default retry policy for all nodes.
     * @param policy Retry policy with backoff configuration.
     */
    void set_retry_policy(const RetryPolicy& policy);

    /**
     * @brief Set a retry policy for a specific node (overrides default).
     *
     * The timing a node runs with is resolved per field (#364): the default
     * (set_retry_policy / EngineConfig::retry_policy, else the definition's
     * retry_policy, else RetryPolicy{}), then the fields of the definition's
     * per-node policy (node_retry_policies). For a node without such a
     * policy, this host policy replaces the result, as before. For a node
     * with one, the host may only tighten: max_retries takes the minimum,
     * the delays and the multiplier the maximum, and jitter_pct is the
     * host's; max_retries never exceeds 10 for such a node.
     *
     * @param node_name Name of the node.
     * @param policy Retry policy for this specific node.
     * @throws std::invalid_argument if the graph has no node named node_name.
     */
    void set_node_retry_policy(const std::string& node_name, const RetryPolicy& policy);

    /// The retry timing `node_name` runs with after the per-field resolution
    /// described at set_node_retry_policy().
    RetryPolicy resolved_retry_policy(const std::string& node_name) const {
        return get_retry_policy(node_name);
    }

    /**
     * @brief Set or clear a host attempt timeout for one node (#364).
     *
     * Each attempt of the node may run this long. A timed-out attempt is
     * cancelled through its own CancelToken, its late completion is
     * discarded, and it fails with NG.Timeout, which the node's retry policy
     * retries and a failure edge can route. The next attempt starts only
     * after the cancelled one has stopped; one that does not stop by its stop
     * deadline (the timeout again, at least one second) fails the run with
     * NG.EffectUncertain.
     *
     * The timeout a node runs with is the shorter of the definition's
     * node_retry_policies[node].attempt_timeout_ms and this host value, when
     * either is set: like the other fields of a definition's per-node policy,
     * the host may only tighten it, never lengthen or remove it. For a node
     * without a definition timeout the host value applies as is.
     *
     * @param node_name Name of the node.
     * @param timeout_ms 100 to 3 600 000 milliseconds; std::nullopt clears
     *        the host value.
     * @throws std::invalid_argument for an unknown node or a value out of range.
     */
    void set_node_attempt_timeout_ms(const std::string& node_name, std::optional<int> timeout_ms);

    /// The attempt timeout `node_name` runs with, in milliseconds, after the
    /// resolution described at set_node_attempt_timeout_ms(); none when the
    /// node has no timeout.
    std::optional<int> resolved_attempt_timeout_ms(const std::string& node_name) const;

    /**
     * @brief Resize (or install) the engine-owned worker pool for
     *        parallel fan-out.
     *
     * **`compile()` default is `set_worker_count(1)`** — no
     * engine-owned thread pool, fan-out branches dispatch inline on
     * the coroutine's own executor. That keeps sequential and
     * single-`Send` workloads off the ~6-7 µs cross-thread submit
     * path, and avoids silently exposing nodes that hold
     * non-thread-safe state to concurrent execution. See
     * `docs/migration-v0.4-to-v1.0.md` (Migration 3) for the full
     * rationale.
     *
     * Call this with `n >= 2` to opt into a real engine-owned
     * `asio::thread_pool` for multi-`Send` fan-out or multi-outgoing
     * edges (e.g. `set_worker_count(4)` for a 4-way `Send`). For
     * `hardware_concurrency()` sizing, see `set_worker_count_auto()`.
     *
     * Must be called before any concurrent `run()`; resizing rebuilds
     * both the pool and the internal executor and is a hard error
     * against in-flight runs. Values < 1 are clamped to 1.
     *
     * @param n Number of worker threads in the fan-out pool.
     * @see set_worker_count_auto()
     */
    void set_worker_count(std::size_t n);

    /**
     * @brief Opt into a `hardware_concurrency()`-sized worker pool.
     *
     * Equivalent to
     * `set_worker_count(std::thread::hardware_concurrency())`, with a
     * fallback of 4 if the runtime cannot detect. **`compile()` does
     * NOT call this — its default is `set_worker_count(1)`.** Use
     * this once after `compile()` (and before any `run()`) to enable
     * real parallel fan-out for multi-`Send` / multi-outgoing-edge
     * workloads.
     */
    void set_worker_count_auto();

    /**
     * @brief Enable or disable per-node result caching.
     *
     * When enabled for a node, the executor hashes the input state and
     * looks up an execution-local `(node_name, scope, hash)` key in the
     * engine's NodeCache. On hit,
     * the cached NodeResult is replayed without invoking the node — no
     * LLM call, no tool execution. On miss, the node runs and the
     * result is stored.
     *
     * Cache is OFF by default. Only opt in for nodes that are pure
     * (deterministic, no external side effects, no time dependence).
     * The default CacheScope::Execution never reuses a result across
     * `run()` or `resume()` calls, so it cannot cross tenant, Store,
     * ToolGate, provider/model, or resume boundaries. Pass
     * CacheScope::Reusable only for a node proven independent of all such
     * context, optionally with a CacheKeyPolicy context key that declares
     * stable, non-secret context partitions.
     * Streaming runs (`run_stream`) bypass the cache for the affected
     * nodes because cached hits cannot replay LLM_TOKEN events.
     *
     * @param node_name Name of the node to enable / disable.
     * @param enabled   True to enable caching; false to disable.
     * @throws std::invalid_argument if the graph has no node named node_name.
     */
    void set_node_cache_enabled(const std::string& node_name, bool enabled);

    /// Enable or disable caching with an explicit identity policy.
    void set_node_cache_enabled(const std::string& node_name,
                                bool enabled,
                                CacheKeyPolicy policy);

    /**
     * @brief Drop all cached entries (per-node enable state preserved).
     */
    void clear_node_cache();

    /// Set the global NodeCache entry bound. Zero means unbounded. Safe during
    /// active runs; lowering the value may evict entries immediately.
    void set_node_cache_max_entries(std::size_t max_entries);

    /// @brief Borrow the engine's NodeCache for stats inspection.
    const NodeCache& node_cache() const { return node_cache_; }

    /**
     * @brief Get the graph name (from the JSON definition).
     * @return Graph name string.
     */
    const std::string& get_graph_name() const { return name_; }

private:
    friend class SubgraphNode;

    struct SubgraphRunResult {
        RunResult result;
        std::vector<ChannelWrite> writes;
    };

    struct RuntimeResources {
        std::optional<std::shared_ptr<CheckpointStore>> checkpoint_store;
        std::optional<std::shared_ptr<Store>> store;
        std::optional<ToolGate> parent_tool_gate;
        std::shared_ptr<ToolExecutionController> tool_execution_controller;
        std::shared_ptr<ProviderCallBroker> provider_call_broker;
        std::shared_ptr<ToolEffectBroker> tool_effect_broker;
        ToolEffectGrantIdentity tool_effect_grant;
        std::shared_ptr<::neograph::HookRuntime> hook_runtime;
        /// A subgraph run's parent run's tool HookRuntime, applied before
        /// this engine's own (HookRuntime::compose).
        std::shared_ptr<::neograph::HookRuntime> parent_hook_runtime;
        std::shared_ptr<detail::SubgraphWriteJournal> subgraph_write_journal;
        std::shared_ptr<detail::StepDurabilityBarrier> parent_step_durability_barrier;
        std::shared_ptr<GraphSafePointRequest> safe_point_request;
        std::string loaded_checkpoint_id;
        std::uint64_t loaded_checkpoint_token = 0;
        std::shared_ptr<const detail::RecordedReplayAuthority> recorded_replay_authority;
        std::shared_ptr<void> artifact_arena;
    };

    GraphEngine() = default;
    std::shared_ptr<sp::NativeArchive> native_history_archive_;
    bool portable_provider_history_without_archive_ = false;

    static std::unique_ptr<GraphEngine> link_impl(CompiledGraph graph,
                                                   EngineConfig config,
                                                   EngineResources resources,
                                                   bool validate);

    /// #89 — set_tool_gate(). Lives on the engine rather than RunConfig so it
    /// survives resume(), which builds its own RunConfig internally.
    ToolGate tool_gate_;

    /// Host-shared resource admission for tool calls. Empty defers to the
    /// conservative process default in dispatch_tool_calls().
    std::shared_ptr<ToolExecutionController> tool_execution_controller_;

    /// Host-owned checkpoint lifecycle delivery boundary. Kept on the engine so
    /// resume paths use the same admitted runtime as their originating runs.
    std::shared_ptr<::neograph::HookRuntime> hook_runtime_;

    /// Retained so every built-in consumer shares one controller lifetime and
    /// subsequent assignment can repropagate the exact same instance.
    std::shared_ptr<::neograph::RuntimeInterpositionController> runtime_interposition_;
    // Admission state: -1 = exclusive administration; >=0 = active executions.
    // No heap allocation or lock on the execution fast path.
    void enter_execution();
    void leave_execution() noexcept;
    void enter_administration() const;
    void leave_administration() const noexcept;
    struct ExecutionGuard {
        explicit ExecutionGuard(GraphEngine& engine);
        ExecutionGuard(const ExecutionGuard&) = delete;
        ExecutionGuard& operator=(const ExecutionGuard&) = delete;
        ~ExecutionGuard();
        GraphEngine& engine;
    };
    struct AdministrationGuard {
        explicit AdministrationGuard(const GraphEngine& engine);
        AdministrationGuard(const AdministrationGuard&) = delete;
        AdministrationGuard& operator=(const AdministrationGuard&) = delete;
        ~AdministrationGuard();
        const GraphEngine& engine;
    };

    void init_state(GraphState& state) const;
    void apply_input(GraphState& state, const json& input) const;

    asio::awaitable<RunResult> resume_execute_async(
        RunConfig config,
        json resume_value,
        GraphStreamCallback cb,
        RunMetadata metadata,
        RuntimeResources resources,
        std::optional<std::string> checkpoint_id);

    asio::awaitable<RunResult> run_async_with_runtime(
        RunConfig config,
        GraphStreamCallback cb,
        RunMetadata metadata,
        RuntimeResources resources);

    asio::awaitable<RunResult> resume_async_with_runtime(
        RunConfig config,
        json resume_value,
        GraphStreamCallback cb,
        RunMetadata metadata,
        RuntimeResources resources,
        std::optional<std::string> checkpoint_id = std::nullopt);

    asio::awaitable<SubgraphRunResult> run_subgraph_async(
        RunConfig config,
        const RunContext& parent,
        GraphStreamCallback cb,
        SubgraphPersistence persistence);

    /// Super-step loop (coroutine). Owns: state init, interrupt
    /// gates, resume load, super-step commit, routing via Scheduler.
    /// Delegates: node invocation to NodeExecutor, checkpoint
    /// lifecycle to CheckpointCoordinator, routing decisions to
    /// Scheduler. All internal I/O is non-blocking via co_await.
    asio::awaitable<RunResult> execute_graph_async(
        const RunConfig& config,
        const GraphStreamCallback& cb,
        std::optional<ResumeContext> resume_context = std::nullopt,
        const json* resume_value = nullptr,
        const RunMetadata& metadata = {},
        const RuntimeResources* resources = nullptr);

    RetryPolicy get_retry_policy(const std::string& node_name) const;
    const GraphGenerationIdentity* bound_generation_identity() const noexcept;
    std::string managed_budget_graph_identity() const;

    // --- Graph definition ---
    std::string name_;
    std::string budget_graph_identity_;

    /// Populated by GraphCompiler during compile(); consumed at runtime
    /// by init_state() to construct GraphState channels.
    std::vector<ChannelDef> channel_defs_;

    ToolSet                             tools_;
    /// Host-generation identity carrier, separate from executable tools.
    std::vector<std::unique_ptr<Tool>> owned_tools_;
    std::map<std::string, std::unique_ptr<GraphNode>> nodes_;
    /// Opt-in stateful children need stable parent identity across resumes.
    bool has_stateful_subgraph_ = false;
    /// A stateless subgraph cannot be entered by a resumed run: its step records its
    /// result before the step commits.
    bool has_stateless_subgraph_ = false;
    std::vector<Edge>            edges_;
    std::vector<ConditionalEdge> conditional_edges_;

    /// Owns routing decisions. Constructed after edges_ /
    /// conditional_edges_ are populated in compile(); holds references
    /// to both, so it must be destroyed before them (trivially true:
    /// member order guarantees destruction is reverse of declaration).
    std::unique_ptr<Scheduler> scheduler_;

    /// Owns per-super-step node invocation (retry, replay, pending
    /// writes, parallel fan-out, Send dispatch). Holds references
    /// into nodes_ / channel_defs_ above, so must be declared after
    /// them — reverse destruction order keeps the references valid.
    std::unique_ptr<NodeExecutor> executor_;

    std::set<std::string> interrupt_before_;
    std::set<std::string> interrupt_after_;

    std::shared_ptr<CheckpointStore> checkpoint_store_;
    std::shared_ptr<Store>           store_;

    // Retry policies
    RetryPolicy default_retry_policy_;
    std::map<std::string, RetryPolicy> node_retry_policies_;
    /// #364: the definition's per-node retry policies (node_retry_policies).
    /// A host per-node policy may only tighten the timing of these nodes.
    std::map<std::string, NodeRetryPolicySpec> sealed_retry_policies_;
    /// #364: failure edges, failure exits and per-node failure policy. Never
    /// null after link; shared with the executor.
    std::shared_ptr<const detail::FailureRouting> failure_routing_;
    /// #364: host attempt timeouts (milliseconds) by node; a node with a
    /// definition timeout runs with the shorter of the two.
    std::map<std::string, int> node_attempt_timeouts_;

    /// Optional fan-out worker pool. Null by default; populated only
    /// when set_worker_count() is called. When present,
    /// NodeExecutor dispatches parallel-branch co_spawns onto this
    /// pool's executor so CPU-bound fan-out parallelizes across
    /// cores. Declared after executor_ so reverse-order destruction
    /// joins the pool workers *before* executor_ and its node refs
    /// are freed.
    std::unique_ptr<asio::thread_pool> pool_;

    /// EngineConfig::stderr_notices, reapplied whenever set_worker_count()
    /// rebuilds the executor.
    bool stderr_notices_ = true;

    /// Per-node result cache (opt-in via set_node_cache_enabled).
    /// Stored by value so the engine owns it; NodeExecutor holds a
    /// non-owning pointer threaded through set_worker_count() rebuilds.
    NodeCache node_cache_;
    std::atomic<std::uint64_t> next_cache_execution_id_{1};

    /// Execution/admin admission: administration rejects while any execution
    /// is in flight (including a resume checkpoint load), and execution
    /// rejects while an administration call is active. This conservative
    /// engine-wide policy also excludes same-thread races; distinct engines
    /// sharing one checkpoint store still require host-level coordination.
    mutable std::atomic<int> active_runs_{0};

    /// Node attempts dispatched off the orchestrator that are still running;
    /// shared with the executor. The destructor hands nodes_ to them.
    std::shared_ptr<detail::AttemptQuiescence> attempt_quiescence_;
};

} // namespace neograph::graph
