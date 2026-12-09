#include "store_method_counters.h"

#include <array>
#include <atomic>
#include <cstddef>

namespace neograph::program::detail {

namespace {

constexpr std::size_t kMethodCount = static_cast<std::size_t>(StoreMethod::Count);

std::atomic<std::uint32_t>                         g_active_scopes{0};
std::array<std::atomic<std::uint64_t>, kMethodCount> g_counts{};

std::uint64_t sub_clamped(std::uint64_t lhs, std::uint64_t rhs) noexcept {
    return lhs >= rhs ? lhs - rhs : 0U;
}

}  // namespace

std::uint64_t StoreMethodCounts::total() const noexcept {
    return load + latest + load_run_publication_head + load_events + load_effects + load_javascript_commands +
           load_command_publication_head + load_context_publications + load_hook_outbox_entries +
           verify_stored_history + load_effective_runtime_state + load_child_syntheses + load_migration_plan +
           load_lineage + load_run_lineage + load_lineage_head + load_generation +
           load_generation_initial_publication + load_graph_migration_capsule + load_execution_lease +
           load_child_relation_head + load_child_relation + load_child_relations + insert_child_relation +
           update_child_relation + compare_publish + compare_publish_execution + compare_publish_graph_safe_point +
           compare_publish_takeover + compare_publish_takeover_execution + compare_publish_batch;
}

StoreMethodCounts& StoreMethodCounts::operator+=(const StoreMethodCounts& rhs) noexcept {
    load += rhs.load;
    latest += rhs.latest;
    load_run_publication_head += rhs.load_run_publication_head;
    load_events += rhs.load_events;
    load_effects += rhs.load_effects;
    load_javascript_commands += rhs.load_javascript_commands;
    load_command_publication_head += rhs.load_command_publication_head;
    load_context_publications += rhs.load_context_publications;
    load_hook_outbox_entries += rhs.load_hook_outbox_entries;
    verify_stored_history += rhs.verify_stored_history;
    load_effective_runtime_state += rhs.load_effective_runtime_state;
    load_child_syntheses += rhs.load_child_syntheses;
    load_migration_plan += rhs.load_migration_plan;
    load_lineage += rhs.load_lineage;
    load_run_lineage += rhs.load_run_lineage;
    load_lineage_head += rhs.load_lineage_head;
    load_generation += rhs.load_generation;
    load_generation_initial_publication += rhs.load_generation_initial_publication;
    load_graph_migration_capsule += rhs.load_graph_migration_capsule;
    load_execution_lease += rhs.load_execution_lease;
    load_child_relation_head += rhs.load_child_relation_head;
    load_child_relation += rhs.load_child_relation;
    load_child_relations += rhs.load_child_relations;
    insert_child_relation += rhs.insert_child_relation;
    update_child_relation += rhs.update_child_relation;
    compare_publish += rhs.compare_publish;
    compare_publish_execution += rhs.compare_publish_execution;
    compare_publish_graph_safe_point += rhs.compare_publish_graph_safe_point;
    compare_publish_takeover += rhs.compare_publish_takeover;
    compare_publish_takeover_execution += rhs.compare_publish_takeover_execution;
    compare_publish_batch += rhs.compare_publish_batch;
    return *this;
}

StoreMethodCounts operator-(const StoreMethodCounts& lhs, const StoreMethodCounts& rhs) noexcept {
    StoreMethodCounts out;
    out.load = sub_clamped(lhs.load, rhs.load);
    out.latest = sub_clamped(lhs.latest, rhs.latest);
    out.load_run_publication_head = sub_clamped(lhs.load_run_publication_head, rhs.load_run_publication_head);
    out.load_events = sub_clamped(lhs.load_events, rhs.load_events);
    out.load_effects = sub_clamped(lhs.load_effects, rhs.load_effects);
    out.load_javascript_commands = sub_clamped(lhs.load_javascript_commands, rhs.load_javascript_commands);
    out.load_command_publication_head =
        sub_clamped(lhs.load_command_publication_head, rhs.load_command_publication_head);
    out.load_context_publications = sub_clamped(lhs.load_context_publications, rhs.load_context_publications);
    out.load_hook_outbox_entries = sub_clamped(lhs.load_hook_outbox_entries, rhs.load_hook_outbox_entries);
    out.verify_stored_history = sub_clamped(lhs.verify_stored_history, rhs.verify_stored_history);
    out.load_effective_runtime_state = sub_clamped(lhs.load_effective_runtime_state, rhs.load_effective_runtime_state);
    out.load_child_syntheses = sub_clamped(lhs.load_child_syntheses, rhs.load_child_syntheses);
    out.load_migration_plan = sub_clamped(lhs.load_migration_plan, rhs.load_migration_plan);
    out.load_lineage = sub_clamped(lhs.load_lineage, rhs.load_lineage);
    out.load_run_lineage = sub_clamped(lhs.load_run_lineage, rhs.load_run_lineage);
    out.load_lineage_head = sub_clamped(lhs.load_lineage_head, rhs.load_lineage_head);
    out.load_generation = sub_clamped(lhs.load_generation, rhs.load_generation);
    out.load_generation_initial_publication =
        sub_clamped(lhs.load_generation_initial_publication, rhs.load_generation_initial_publication);
    out.load_graph_migration_capsule =
        sub_clamped(lhs.load_graph_migration_capsule, rhs.load_graph_migration_capsule);
    out.load_execution_lease = sub_clamped(lhs.load_execution_lease, rhs.load_execution_lease);
    out.load_child_relation_head = sub_clamped(lhs.load_child_relation_head, rhs.load_child_relation_head);
    out.load_child_relation = sub_clamped(lhs.load_child_relation, rhs.load_child_relation);
    out.load_child_relations = sub_clamped(lhs.load_child_relations, rhs.load_child_relations);
    out.insert_child_relation = sub_clamped(lhs.insert_child_relation, rhs.insert_child_relation);
    out.update_child_relation = sub_clamped(lhs.update_child_relation, rhs.update_child_relation);
    out.compare_publish = sub_clamped(lhs.compare_publish, rhs.compare_publish);
    out.compare_publish_execution = sub_clamped(lhs.compare_publish_execution, rhs.compare_publish_execution);
    out.compare_publish_graph_safe_point =
        sub_clamped(lhs.compare_publish_graph_safe_point, rhs.compare_publish_graph_safe_point);
    out.compare_publish_takeover = sub_clamped(lhs.compare_publish_takeover, rhs.compare_publish_takeover);
    out.compare_publish_takeover_execution =
        sub_clamped(lhs.compare_publish_takeover_execution, rhs.compare_publish_takeover_execution);
    out.compare_publish_batch = sub_clamped(lhs.compare_publish_batch, rhs.compare_publish_batch);
    return out;
}

void note_store_method(StoreMethod method) noexcept {
    if (g_active_scopes.load(std::memory_order_relaxed) == 0) return;
    const auto idx = static_cast<std::size_t>(method);
    if (idx < kMethodCount) {
        g_counts[idx].fetch_add(1, std::memory_order_relaxed);
    }
}

StoreMethodCounts snapshot_store_method_counts() noexcept {
    StoreMethodCounts out;
    const auto        at = [](StoreMethod method) noexcept -> std::uint64_t {
        return g_counts[static_cast<std::size_t>(method)].load(std::memory_order_relaxed);
    };
    out.load = at(StoreMethod::Load);
    out.latest = at(StoreMethod::Latest);
    out.load_run_publication_head = at(StoreMethod::LoadRunPublicationHead);
    out.load_events = at(StoreMethod::LoadEvents);
    out.load_effects = at(StoreMethod::LoadEffects);
    out.load_javascript_commands = at(StoreMethod::LoadJavaScriptCommands);
    out.load_command_publication_head = at(StoreMethod::LoadCommandPublicationHead);
    out.load_context_publications = at(StoreMethod::LoadContextPublications);
    out.load_hook_outbox_entries = at(StoreMethod::LoadHookOutboxEntries);
    out.verify_stored_history = at(StoreMethod::VerifyStoredHistory);
    out.load_effective_runtime_state = at(StoreMethod::LoadEffectiveRuntimeState);
    out.load_child_syntheses = at(StoreMethod::LoadChildSyntheses);
    out.load_migration_plan = at(StoreMethod::LoadMigrationPlan);
    out.load_lineage = at(StoreMethod::LoadLineage);
    out.load_run_lineage = at(StoreMethod::LoadRunLineage);
    out.load_lineage_head = at(StoreMethod::LoadLineageHead);
    out.load_generation = at(StoreMethod::LoadGeneration);
    out.load_generation_initial_publication = at(StoreMethod::LoadGenerationInitialPublication);
    out.load_graph_migration_capsule = at(StoreMethod::LoadGraphMigrationCapsule);
    out.load_execution_lease = at(StoreMethod::LoadExecutionLease);
    out.load_child_relation_head = at(StoreMethod::LoadChildRelationHead);
    out.load_child_relation = at(StoreMethod::LoadChildRelation);
    out.load_child_relations = at(StoreMethod::LoadChildRelations);
    out.insert_child_relation = at(StoreMethod::InsertChildRelation);
    out.update_child_relation = at(StoreMethod::UpdateChildRelation);
    out.compare_publish = at(StoreMethod::ComparePublish);
    out.compare_publish_execution = at(StoreMethod::ComparePublishExecution);
    out.compare_publish_graph_safe_point = at(StoreMethod::ComparePublishGraphSafePoint);
    out.compare_publish_takeover = at(StoreMethod::ComparePublishTakeover);
    out.compare_publish_takeover_execution = at(StoreMethod::ComparePublishTakeoverExecution);
    out.compare_publish_batch = at(StoreMethod::ComparePublishBatch);
    return out;
}

StoreMethodCountScope::StoreMethodCountScope() noexcept {
    g_active_scopes.fetch_add(1, std::memory_order_acq_rel);
    baseline_ = snapshot_store_method_counts();
}

StoreMethodCountScope::~StoreMethodCountScope() {
    g_active_scopes.fetch_sub(1, std::memory_order_acq_rel);
}

StoreMethodCounts StoreMethodCountScope::elapsed() const noexcept {
    return snapshot_store_method_counts() - baseline_;
}

void StoreMethodCountScope::reset() noexcept {
    baseline_ = snapshot_store_method_counts();
}

}  // namespace neograph::program::detail
