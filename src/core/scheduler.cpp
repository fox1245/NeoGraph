#include <neograph/graph/loader.h>
#include <neograph/graph/registry.h>
#include <neograph/graph/scheduler.h>
#include <neograph/graph/state.h>

#include "routing_policy.h"

#include <algorithm>
#include <array>
#include <memory>
#include <set>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace neograph::graph {

struct Scheduler::AdjacencyIndex {
    struct IndexedConditional {
        std::size_t                  edge_index = 0;
        bool                         has_cached = false;
        ConditionFn                  cached_fn;
        std::optional<ConditionSpec> cached_spec;
    };

    std::unordered_map<std::string, std::vector<std::string>>       direct_targets;
    std::vector<std::pair<std::string, std::vector<std::string>>>   small_direct_targets;
    std::unordered_map<std::string, IndexedConditional>             conditionals_by_source;
    std::unordered_set<std::string>                                 has_outgoing;
    std::vector<std::string>                                        start_targets;

    static std::shared_ptr<const AdjacencyIndex> build(
        const std::vector<Edge>&                    edges,
        const std::vector<ConditionalEdge>&         conditional_edges,
        const std::shared_ptr<const GraphRegistry>& registry) {
        auto idx = std::make_shared<AdjacencyIndex>();
        idx->has_outgoing.reserve(edges.size() + conditional_edges.size());
        idx->conditionals_by_source.reserve(conditional_edges.size());

        for (std::size_t i = 0; i < conditional_edges.size(); ++i) {
            const auto& ce = conditional_edges[i];
            idx->has_outgoing.insert(ce.from);
            if (idx->conditionals_by_source.contains(ce.from)) continue;
            IndexedConditional entry;
            entry.edge_index = i;
            if (registry) {
                try {
                    entry.cached_fn =
                        (registry->has_condition_factory(ce.condition) || ce.config.has_value())
                            ? registry->create_condition(ce.condition, ce.config)
                            : registry->condition(ce.condition);
                    entry.cached_spec = registry->condition_spec(ce.condition);
                    entry.has_cached  = static_cast<bool>(entry.cached_fn);
                } catch (...) {
                    entry.cached_fn   = {};
                    entry.cached_spec = std::nullopt;
                    entry.has_cached  = false;
                }
            }
            idx->conditionals_by_source.emplace(ce.from, std::move(entry));
        }

        for (const auto& e : edges) {
            idx->has_outgoing.insert(e.from);
            idx->direct_targets[e.from].push_back(e.to);
            if (e.from == START_NODE && e.to != END_NODE) {
                idx->start_targets.push_back(e.to);
            }
        }
        if (!idx->direct_targets.empty() && idx->direct_targets.size() <= 8) {
            idx->small_direct_targets.reserve(idx->direct_targets.size());
            for (const auto& kv : idx->direct_targets) {
                idx->small_direct_targets.emplace_back(kv.first, kv.second);
            }
        }
        return idx;
    }
};

Scheduler::Scheduler(const std::vector<Edge>&            edges,
                     const std::vector<ConditionalEdge>& conditional_edges,
                     BarrierSpecs                        barrier_specs)
    : Scheduler(edges, conditional_edges, std::move(barrier_specs), nullptr) {}

Scheduler::Scheduler(const std::vector<Edge>&             edges,
                     const std::vector<ConditionalEdge>&  conditional_edges,
                     BarrierSpecs                         barrier_specs,
                     std::shared_ptr<const GraphRegistry> registry)
    : Scheduler(edges, conditional_edges, std::move(barrier_specs), JoinSpecs{},
                std::move(registry)) {}

Scheduler::Scheduler(const std::vector<Edge>&             edges,
                     const std::vector<ConditionalEdge>&  conditional_edges,
                     BarrierSpecs                         barrier_specs,
                     JoinSpecs                            join_specs,
                     std::shared_ptr<const GraphRegistry> registry)
    : Scheduler(edges, conditional_edges, std::move(barrier_specs), std::move(join_specs), {},
                std::move(registry)) {}

Scheduler::Scheduler(const std::vector<Edge>&             edges,
                     const std::vector<ConditionalEdge>&  conditional_edges,
                     BarrierSpecs                         barrier_specs,
                     JoinSpecs                            join_specs,
                     std::map<std::string, std::string>   failure_targets,
                     std::shared_ptr<const GraphRegistry> registry)
    : edges_(edges),
      conditional_edges_(conditional_edges),
      barrier_specs_(std::move(barrier_specs)),
      join_specs_(std::move(join_specs)),
      registry_(std::move(registry)),
      failure_targets_(std::move(failure_targets)),
      adjacency_(AdjacencyIndex::build(edges_, conditional_edges_, registry_)) {}

const std::string* Scheduler::failure_target(const std::string& node) const {
    const auto found = failure_targets_.find(node);
    return found == failure_targets_.end() ? nullptr : &found->second;
}

std::vector<std::string> Scheduler::resolve_next_nodes(
    const std::string& current, const GraphState& state) const {

    if (!adjacency_->conditionals_by_source.empty()) {
        if (const auto cit = adjacency_->conditionals_by_source.find(current);
            cit != adjacency_->conditionals_by_source.end()) {
            const auto& indexed = cit->second;
            const auto& ce      = conditional_edges_[indexed.edge_index];
            ConditionFn cond_fn;
            if (indexed.has_cached) {
                cond_fn = indexed.cached_fn;
            } else if (registry_) {
                cond_fn = (registry_->has_condition_factory(ce.condition) || ce.config.has_value())
                              ? registry_->create_condition(ce.condition, ce.config)
                              : registry_->condition(ce.condition);
            } else if (ce.config.has_value()) {
                throw std::runtime_error("Configured condition '" + ce.condition +
                                         "' requires an engine registry");
            } else {
                cond_fn = ConditionRegistry::instance().get(ce.condition);
            }
            std::string result = cond_fn(state);
            const std::optional<ConditionSpec> spec = indexed.has_cached
                ? indexed.cached_spec
                : (registry_ ? registry_->condition_spec(ce.condition)
                             : ConditionRegistry::instance().condition_spec(ce.condition));
            const bool outside_closed_contract = spec && !spec->open
                && std::find(spec->labels.begin(), spec->labels.end(), result)
                    == spec->labels.end();
            if (!outside_closed_contract) {
                auto it = ce.routes.find(result);
                if (it != ce.routes.end()) return {it->second};
            }

            // Schema-v0 graphs keep their historical target through a hidden
            // compiler marker. New graphs never receive this marker.
            auto legacy = ce.routes.find(detail::kLegacyDefaultRoute);
            if (legacy != ce.routes.end()) return {legacy->second};

            // A closed condition has an exhaustive output contract. If its
            // implementation violates that contract, fail instead of hiding
            // the error behind a default route.
            auto fallback = ce.routes.find(DEFAULT_ROUTE);
            if (!outside_closed_contract && fallback != ce.routes.end()
                && (!spec || spec->open)) {
                return {fallback->second};
            }

            std::string keys;
            for (const auto& [key, target] : ce.routes) {
                (void)target;
                if (key == detail::kLegacyDefaultRoute) continue;
                if (!keys.empty()) keys += ", ";
                keys += "'" + key + "'";
            }
            throw std::runtime_error(
                "Conditional routing failed at source node '" + current
                + "': condition '" + ce.condition + "' returned label '"
                + result + "', "
                + (outside_closed_contract
                    ? "which is outside the condition's declared closed label set"
                    : "which has no exact route; add an explicit 'default' route "
                      "to handle unknown labels")
                + ". Declared route keys: [" + keys + "]");
        }
    }

    if (!adjacency_->small_direct_targets.empty()) {
        for (const auto& [src, targets] : adjacency_->small_direct_targets) {
            if (src == current && !targets.empty()) return targets;
        }
    } else if (const auto dit = adjacency_->direct_targets.find(current);
               dit != adjacency_->direct_targets.end() && !dit->second.empty()) {
        return dit->second;
    }
    return {std::string(END_NODE)};
}

const std::vector<std::string>* Scheduler::direct_targets_if_unconditional(
    const std::string& node, bool& has_conditional) const noexcept {
    const auto& idx = *adjacency_;
    has_conditional = !idx.conditionals_by_source.empty() && idx.conditionals_by_source.contains(node);
    if (has_conditional) return nullptr;
    if (!idx.small_direct_targets.empty()) {
        for (const auto& [src, targets] : idx.small_direct_targets) {
            if (src == node) return targets.empty() ? nullptr : &targets;
        }
        return nullptr;
    }
    const auto dit = idx.direct_targets.find(node);
    return (dit != idx.direct_targets.end() && !dit->second.empty()) ? &dit->second : nullptr;
}

bool Scheduler::ends_implicitly(const std::string& node) const {
    return !adjacency_->has_outgoing.contains(node);
}

std::vector<std::string> Scheduler::plan_start_step() const {
    return adjacency_->start_targets;
}

namespace {

// Deduplicate identical (node_name, is_failed) routings per super-step so fan-out
// batches do not re-evaluate the same condition function on the same state.
struct RoutingDedup {
    static constexpr std::size_t kSmallCap = 16;
    struct LargeSets {
        std::unordered_set<std::string_view> ok;
        std::unordered_set<std::string_view> fail;
    };
    std::size_t                                              inline_count = 0;
    std::array<std::pair<std::string_view, bool>, kSmallCap> inline_seen;
    std::unique_ptr<LargeSets>                               large;

    bool seen_before(std::size_t routing_count, std::string_view node_name, bool is_failed) {
        if (routing_count <= 1) return false;
        if (routing_count <= kSmallCap) {
            for (std::size_t k = 0; k < inline_count; ++k) {
                if (inline_seen[k].first == node_name && inline_seen[k].second == is_failed) {
                    return true;
                }
            }
            inline_seen[inline_count++] = {node_name, is_failed};
            return false;
        }
        if (!large) {
            large = std::make_unique<LargeSets>();
            large->ok.reserve(routing_count);
        }
        auto& bucket = is_failed ? large->fail : large->ok;
        return !bucket.insert(node_name).second;
    }
};

}  // namespace

struct SchedulerPlanAccess {
    static const std::vector<std::string>* direct_targets_if_unconditional(
        const Scheduler& sch, const std::string& node, bool& has_conditional) noexcept {
        return sch.direct_targets_if_unconditional(node, has_conditional);
    }
};

// Shared implementation — `barrier_state` is nullptr when barriers
// are disabled for this call (2-arg overloads). With nullptr, every
// candidate fires regardless of barrier_specs_; with a non-null
// pointer the caller owns the accumulation across super-steps.
static NextStepPlan plan_impl(
    const Scheduler& sch,
    const std::vector<StepRouting>& routings,
    const GraphState& state,
    const BarrierSpecs& barrier_specs,
    const JoinSpecs& join_specs,
    BarrierState* barrier_state,
    const std::vector<bool>* failed = nullptr) {

    NextStepPlan plan;
    if (failed && !failed->empty() && failed->size() != routings.size()) {
        throw std::invalid_argument(
            "Scheduler::plan_next_step: failed and routings size mismatch");
    }
    // A handled failure (#364) routes along its failure edge only.
    const auto is_failed_at = [&](std::size_t index) noexcept -> bool {
        return failed && !failed->empty() && (*failed)[index];
    };
    const auto successors_of = [&](std::size_t index, bool is_failed) -> std::vector<std::string> {
        const auto& node = routings[index].node_name;
        if (is_failed) {
            const auto* target = sch.failure_target(node);
            if (!target)
                throw std::logic_error("Node '" + node +
                                       "' failed as handled but has no failure edge");
            return {*target};
        }
        return sch.resolve_next_nodes(node, state);
    };

    // Pass 1: Command.goto override — preempts everything, including
    // barriers. Last-writer-wins follows the supplied routing order; callers
    // must not rely on parallel branch completion order as a stable contract.
    std::optional<std::string> command_goto;
    for (const auto& r : routings) {
        if (r.command_goto) command_goto = r.command_goto;
    }

    if (command_goto) {
        plan.winning_command_goto = command_goto;
        if (*command_goto == std::string(END_NODE)) {
            plan.hit_end          = true;
            plan.hit_explicit_end = true;
        } else {
            plan.ready.push_back(*command_goto);
        }
        return plan;
    }

    RoutingDedup dedup;

    // Without barrier gating every successor fires, so the plan is the sorted,
    // de-duplicated successor set. Skip the signaler map and the ordered sets,
    // which only barrier gating needs: they cost a node allocation per entry on
    // every super-step of every graph, barriers or not.
    if (barrier_state == nullptr || (barrier_specs.empty() && join_specs.empty())) {
        for (std::size_t index = 0; index < routings.size(); ++index) {
            const auto& r         = routings[index];
            const bool  is_failed = is_failed_at(index);
            if (dedup.seen_before(routings.size(), r.node_name, is_failed)) continue;
            bool has_conditional = false;
            const auto* direct   = is_failed
                ? nullptr
                : SchedulerPlanAccess::direct_targets_if_unconditional(sch, r.node_name, has_conditional);
            if (!is_failed && !has_conditional) {
                if (direct != nullptr && !direct->empty()) {
                    for (const auto& next : *direct) {
                        if (next == END_NODE) {
                            plan.hit_end          = true;
                            plan.hit_explicit_end = true;
                        } else {
                            plan.ready.push_back(next);
                        }
                    }
                } else {
                    plan.hit_end = true;
                }
                continue;
            }
            for (auto& next : successors_of(index, is_failed)) {
                if (next == END_NODE) {
                    plan.hit_end = true;
                    if (!sch.ends_implicitly(r.node_name)) plan.hit_explicit_end = true;
                } else {
                    plan.ready.push_back(std::move(next));
                }
            }
        }
        if (plan.ready.size() > 1) {
            std::sort(plan.ready.begin(), plan.ready.end());
            plan.ready.erase(std::unique(plan.ready.begin(), plan.ready.end()), plan.ready.end());
        }
        return plan;
    }

    // Pass 2: build signaler → target map so barrier gating can see
    // WHICH upstreams fired this super-step. Non-barrier targets are
    // still just deduped via std::set semantics.
    std::map<std::string, std::set<std::string>> signals;
    for (std::size_t index = 0; index < routings.size(); ++index) {
        const auto& r         = routings[index];
        const bool  is_failed = is_failed_at(index);
        if (dedup.seen_before(routings.size(), r.node_name, is_failed)) continue;
        bool has_conditional = false;
        const auto* direct   = is_failed
            ? nullptr
            : SchedulerPlanAccess::direct_targets_if_unconditional(sch, r.node_name, has_conditional);
        if (!is_failed && !has_conditional) {
            if (direct != nullptr && !direct->empty()) {
                for (const auto& next : *direct) {
                    if (next == END_NODE) {
                        plan.hit_end          = true;
                        plan.hit_explicit_end = true;
                    } else {
                        signals[next].insert(r.node_name);
                    }
                }
            } else {
                plan.hit_end = true;
            }
            continue;
        }
        for (const auto& next : successors_of(index, is_failed)) {
            if (next == std::string(END_NODE)) {
                plan.hit_end = true;
                if (!sch.ends_implicitly(r.node_name)) plan.hit_explicit_end = true;
            } else {
                signals[next].insert(r.node_name);
            }
        }
    }

    // Pass 3: apply barrier gating. For non-barrier targets or calls
    // without caller-owned state, fire normally.
    std::set<std::string> ready_set;
    for (const auto& [target, signalers] : signals) {
        auto spec_it = barrier_specs.find(target);
        auto join_it = join_specs.find(target);
        const bool is_barrier =
            spec_it != barrier_specs.end() || join_it != join_specs.end();

        if (!is_barrier || barrier_state == nullptr) {
            ready_set.insert(target);
            continue;
        }

        // Accumulate received signals. Persists across plan_next_step
        // calls because the caller owns the map.
        auto& accum = (*barrier_state)[target];
        for (const auto& s : signalers) accum.insert(s);

        // Fire iff every required upstream has signaled at least once; for an
        // any_of join (#363), iff every slot holds at least one alternative.
        bool satisfied = true;
        if (spec_it != barrier_specs.end()) {
            satisfied = std::includes(accum.begin(), accum.end(),
                                      spec_it->second.begin(), spec_it->second.end());
        } else {
            for (const auto& slot : join_it->second.slots) {
                const bool filled = std::any_of(slot.begin(), slot.end(),
                    [&](const std::string& source) { return accum.count(source) > 0; });
                if (!filled) {
                    satisfied = false;
                    break;
                }
            }
        }
        if (satisfied) {
            ready_set.insert(target);
            accum.clear();  // reset for future loops through the barrier
        }
        // else: deferred — target stays out of ready, accum retained.
    }

    plan.ready.reserve(ready_set.size());
    for (const auto& c : ready_set) plan.ready.push_back(c);
    return plan;
}

NextStepPlan Scheduler::plan_next_step(
    const std::vector<StepRouting>& routings,
    const GraphState& state) const {
    return plan_impl(*this, routings, state, barrier_specs_, join_specs_, nullptr);
}

NextStepPlan Scheduler::plan_next_step(
    const std::vector<StepRouting>& routings,
    const GraphState& state,
    BarrierState& barrier_state) const {
    return plan_impl(*this, routings, state, barrier_specs_, join_specs_, &barrier_state);
}

NextStepPlan Scheduler::plan_next_step(
    const std::vector<StepRouting>& routings,
    const GraphState& state,
    BarrierState& barrier_state,
    const std::vector<bool>& failed) const {
    return plan_impl(*this, routings, state, barrier_specs_, join_specs_, &barrier_state, &failed);
}

// Shared zip helper used by both NodeResult overloads.
static std::vector<StepRouting> zip_routings(
    const std::vector<std::string>& just_ran,
    const std::vector<NodeResult>& results) {

    if (just_ran.size() != results.size()) {
        throw std::invalid_argument(
            "Scheduler::plan_next_step: just_ran and results size mismatch");
    }

    std::vector<StepRouting> routings;
    routings.reserve(just_ran.size());
    for (size_t i = 0; i < just_ran.size(); ++i) {
        StepRouting r;
        r.node_name = just_ran[i];
        if (results[i].command && !results[i].command->goto_node.empty()) {
            r.command_goto = results[i].command->goto_node;
        }
        routings.push_back(std::move(r));
    }
    return routings;
}

NextStepPlan Scheduler::plan_next_step(
    const std::vector<std::string>& just_ran,
    const std::vector<NodeResult>& results,
    const GraphState& state) const {
    return plan_next_step(zip_routings(just_ran, results), state);
}

NextStepPlan Scheduler::plan_next_step(
    const std::vector<std::string>& just_ran,
    const std::vector<NodeResult>& results,
    const GraphState& state,
    BarrierState& barrier_state) const {
    return plan_next_step(zip_routings(just_ran, results), state, barrier_state);
}

} // namespace neograph::graph
