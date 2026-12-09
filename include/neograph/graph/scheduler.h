/**
 * @file graph/scheduler.h
 * @brief Pure routing / next-step-planning logic extracted from GraphEngine.
 *
 * Scheduler owns the graph topology (edges + conditional edges) and
 * answers two questions:
 *   1. Given the current state, what are the successors of a given node?
 *   2. Given the nodes that just ran (and their routing signals), what
 *      is the next super-step's ready set?
 *
 * It has NO knowledge of threading, checkpointing, retries, or HITL —
 * every one of those concerns stays in GraphEngine. The upside is that
 * routing-correctness tests (signal dispatch rules, Command/Send
 * override semantics, END_NODE termination) can be written against
 * Scheduler alone, without spinning up an engine or a graph of real
 * nodes. That matters because the scheduling rules are where the
 * predecessor-map → signal-dispatch refactor lived, and the class of
 * bug we hit today (XOR/AND conflation, dropped siblings) is best
 * caught by pure routing tests rather than by end-to-end runs.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/graph/types.h>

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace neograph::graph {

class GraphState;
class GraphRegistry;

/**
 * @brief Per-node routing signal emitted by this super-step.
 *
 * One StepRouting per node that just executed. `command_goto` is set
 * iff the node returned a `Command` with a non-empty goto_node; the
 * Scheduler uses it to override regular edge routing. `command_goto`
 * == `END_NODE` terminates the graph.
 */
struct StepRouting {
    std::string node_name;
    std::optional<std::string> command_goto;
};

/**
 * @brief Plan for the next super-step.
 *
 * `ready` is the deduped list of nodes to execute (insertion-ordered
 * through std::set so parallel fan-in joins only once). `hit_end` is
 * set when any routing signal reached `END_NODE`. `winning_command_goto`
 * records the Command.goto_node that took over (if any) — purely for
 * debug streaming; the Scheduler itself does not use it downstream.
 */
struct NextStepPlan {
    std::vector<std::string> ready;
    bool hit_end = false;
    /// `END_NODE` was reached explicitly: an edge or route to it, or a
    /// Command.goto. A node that ends only because it has no successors
    /// sets `hit_end` but not this.
    bool hit_explicit_end = false;
    std::optional<std::string> winning_command_goto;
};

/// Per-barrier signal bookkeeping. Maps barrier node name → set of
/// upstream node names that have signaled it so far. The caller (engine)
/// owns this map and threads it through successive plan_next_step calls
/// so partial signal counts accumulate across super-steps.
///
/// Entries are cleared by the Scheduler when a barrier fires (so the
/// next round of signals starts fresh), and created lazily on first
/// signal.
using BarrierState = std::map<std::string, std::set<std::string>>;

/// Static barrier declarations extracted at graph-compile time. Maps
/// barrier node name → set of upstream node names that must ALL signal
/// before the barrier fires. Immutable after construction.
using BarrierSpecs = std::map<std::string, std::set<std::string>>;

/**
 * @brief An AND join whose wait_for slots may each list alternatives (#363).
 *
 * A slot is filled when any of its alternatives signals the join; the join
 * fires when every slot is filled, and then all accumulated signals clear
 * (the same clearing rule as a barrier). Signals from non-members are
 * recorded in BarrierState and never count. Slots are disjoint and kept in
 * canonical order: alternatives sorted by UTF-8 bytes, slots by their
 * smallest source. A spec whose slots are all singletons is a legacy barrier
 * and lives in BarrierSpecs instead, so its bytes never change.
 */
struct JoinSpec {
    std::vector<std::set<std::string>> slots;

    bool operator==(const JoinSpec&) const = default;
};

/// Joins with at least one multi-alternative slot, by join node name.
using JoinSpecs = std::map<std::string, JoinSpec>;

/**
 * @brief Immutable routing oracle for a compiled graph.
 *
 * Scheduler is constructed once per engine compile and shared across
 * all runs on that engine. It reads (but never mutates) the edge
 * vectors passed at construction, so it is inherently thread-safe for
 * concurrent `plan_next_step` / `resolve_next_nodes` calls — provided
 * the caller-supplied `GraphState` is read-thread-safe (which
 * `GraphState` guarantees via its shared_mutex).
 */
class NEOGRAPH_API Scheduler {
public:
    /**
     * @brief Bind the scheduler to the graph's edge topology.
     * @param edges Regular (unconditional) edges.
     * @param conditional_edges Edges that route on a runtime condition.
     * @param barrier_specs Optional declaration of barrier nodes and
     *        their required upstream signal sets. Copied by value so
     *        caller ownership is simple.
     *
     * `edges` and `conditional_edges` must out-live the Scheduler —
     * typical usage has GraphEngine own them and pass references.
     */
    Scheduler(const std::vector<Edge>& edges,
              const std::vector<ConditionalEdge>& conditional_edges,
              BarrierSpecs barrier_specs = {});

    /// @brief Bind routing to a per-engine registry overlay.
    Scheduler(const std::vector<Edge>&             edges,
              const std::vector<ConditionalEdge>&  conditional_edges,
              BarrierSpecs                         barrier_specs,
              std::shared_ptr<const GraphRegistry> registry);

    /// @brief Bind routing with legacy barriers and any_of joins (#363).
    Scheduler(const std::vector<Edge>&             edges,
              const std::vector<ConditionalEdge>&  conditional_edges,
              BarrierSpecs                         barrier_specs,
              JoinSpecs                            join_specs,
              std::shared_ptr<const GraphRegistry> registry);

    /// @brief Also bind failure edges (#364): failing node -> failure target.
    Scheduler(const std::vector<Edge>&             edges,
              const std::vector<ConditionalEdge>&  conditional_edges,
              BarrierSpecs                         barrier_specs,
              JoinSpecs                            join_specs,
              std::map<std::string, std::string>   failure_targets,
              std::shared_ptr<const GraphRegistry> registry);

    /**
     * @brief Resolve the direct successors of a node.
     *
     * If a conditional edge originates from `current`, the condition
     * is evaluated against `state` and the matching route is returned
     * as a single-element vector. An open condition with no exact match uses
     * the reserved `default` route when present. Otherwise resolution throws
     * with the source node, condition, and returned label. Closed conditions
     * always throw when their implementation returns an undeclared label.
     * Schema-v0 graphs retain their historical fallback target internally.
     *
     * Otherwise, every regular edge with `from == current` contributes
     * its `to` to the result. If no edge matches at all, `{END_NODE}`
     * is returned so callers can uniformly check for termination.
     *
     * @param current Node whose successors to resolve.
     * @param state Snapshot used to evaluate any conditional-edge
     *              predicate originating from `current`.
     * @return Vector of direct successor node names, or `{END_NODE}`.
     */
    std::vector<std::string> resolve_next_nodes(
        const std::string& current, const GraphState& state) const;

    /**
     * @brief Nodes directly routed from `__start__` at step 0.
     * @return All `e.to` for edges with `from == START_NODE`, excluding
     *         any that target `END_NODE`.
     */
    std::vector<std::string> plan_start_step() const;

    /**
     * @brief Decide the next ready set from this super-step's routing.
     *
     * Rules:
     *   1. If any StepRouting carries a `command_goto`, that node wins —
     *      ALL regular edge routing from this super-step is discarded.
     *      When multiple Commands fire in the same super-step the LAST
     *      iteration's value wins. Parallel branch completion order is not a
     *      stable routing contract, so graphs should not emit competing
     *      Commands in one super-step.
     *   2. Otherwise, union `resolve_next_nodes(n, state)` for every n
     *      in `routings`. Any `END_NODE` occurrence trips `hit_end` and
     *      is excluded from `ready`.
     *   3. Deduplicate via std::set so parallel fan-in (two upstream
     *      nodes routing to the same downstream in the same super-step)
     *      executes that downstream exactly once.
     *
     * Note: this does NOT implement an implicit AND-join. A downstream
     * that is signalled across super-steps (asymmetric path lengths)
     * will fire once per reaching super-step — that is the documented
     * contract of signal dispatch.
     *
     * @param routings Signals from nodes that just executed.
     * @param state State snapshot to evaluate conditional edges against.
     */
    NextStepPlan plan_next_step(const std::vector<StepRouting>& routings,
                                const GraphState& state) const;

    /**
     * @brief Convenience overload: pair up ready[i] with results[i].
     *
     * The engine's super-step guarantees `results` is pushed in the
     * same order as `just_ran` in both the single- and parallel-node
     * paths. This overload bakes that pairing — plus the
     * `Command.goto_node` extraction — into the scheduler so the
     * engine doesn't have to restate the invariant at the call site
     * (where forgetting to zip correctly is the kind of mistake today's
     * multi-node checkpoint bug came from).
     *
     * `just_ran` and `results` must be the same size; mismatched
     * lengths throw std::invalid_argument rather than silently
     * truncating.
     *
     * @param just_ran Node names executed in this super-step, in order.
     * @param results NodeResults parallel to `just_ran`.
     * @param state State snapshot for conditional-edge evaluation.
     */
    NextStepPlan plan_next_step(const std::vector<std::string>& just_ran,
                                const std::vector<NodeResult>& results,
                                const GraphState& state) const;

    /**
     * @brief Barrier-aware planning.
     *
     * Identical to the 2-arg form, except any candidate listed in
     * `barrier_specs_` is gated on accumulated upstream signals. When
     * a candidate `b` would normally be added to `ready`, the scheduler:
     *
     *   1. Records every upstream node currently signaling `b` into
     *      `barrier_state[b]`.
     *   2. If `barrier_state[b] ⊇ barrier_specs_[b]`, the barrier has
     *      all required upstream signals → it fires this super-step
     *      (added to ready) and `barrier_state[b]` is CLEARED so the
     *      next round starts fresh (important for graphs that loop
     *      back through the barrier).
     *   3. Otherwise, the candidate is DEFERRED (not added to ready;
     *      signals remain in `barrier_state[b]` for the next call).
     *
     * Engines call this with a persistent `barrier_state` owned across
     * super-steps. Ephemeral callers (unit tests, single-shot routing
     * decisions) can use the 2-arg overload, which ignores
     * `barrier_specs_` entirely — there's no memory to gate against.
     *
     * GraphEngine stores this state in checkpoint schema v2. A checkpoint or
     * interrupt/resume round trip therefore preserves partial signals; the
     * barrier clears only after all required upstreams have arrived and it
     * fires.
     */
    NextStepPlan plan_next_step(const std::vector<StepRouting>& routings,
                                const GraphState& state,
                                BarrierState& barrier_state) const;

    /// NodeResult-taking barrier-aware overload.
    NextStepPlan plan_next_step(const std::vector<std::string>& just_ran,
                                const std::vector<NodeResult>& results,
                                const GraphState& state,
                                BarrierState& barrier_state) const;

    /**
     * @brief Barrier-aware planning with handled failures (#364).
     *
     * `failed[i]` marks `routings[i]` as a handled failure: that node routes
     * to its failure target only, and its edges and routes are not signaled.
     * A failure target is never `__end__` and never a join, so a failure
     * arrival never fills a slot. Everything else is the barrier-aware rule
     * above; in particular a Command.goto in the same super-step preempts
     * every route, failure routes included. `failed` must be empty or have
     * one entry per routing; a failed node without a failure edge throws
     * std::logic_error.
     */
    NextStepPlan plan_next_step(const std::vector<StepRouting>& routings,
                                const GraphState& state,
                                BarrierState& barrier_state,
                                const std::vector<bool>& failed) const;

    /// The failure target of `node`, or null when it has no failure edge.
    const std::string* failure_target(const std::string& node) const;

    /// True when `node` has neither a conditional edge nor a static edge, so
    /// it reaches `END_NODE` only implicitly.
    bool ends_implicitly(const std::string& node) const;

    /// Read-only view of declared barriers (mainly for tests).
    const BarrierSpecs& barrier_specs() const { return barrier_specs_; }

    /// Read-only view of declared any_of joins (#363).
    const JoinSpecs& join_specs() const { return join_specs_; }

private:
    struct AdjacencyIndex;
    friend struct SchedulerPlanAccess;
    const std::vector<std::string>* direct_targets_if_unconditional(
        const std::string& node, bool& has_conditional) const noexcept;

    const std::vector<Edge>& edges_;
    const std::vector<ConditionalEdge>& conditional_edges_;
    BarrierSpecs barrier_specs_;
    JoinSpecs join_specs_;
    std::shared_ptr<const GraphRegistry> registry_;
    std::map<std::string, std::string> failure_targets_;
    std::shared_ptr<const AdjacencyIndex> adjacency_;
};

} // namespace neograph::graph
