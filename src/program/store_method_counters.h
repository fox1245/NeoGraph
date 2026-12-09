/**
 * @file store_method_counters.h
 * @brief Internal transition-store method call counters for tests and benchmarks.
 */
#pragma once

#include <neograph/api.h>

#include <cstdint>

namespace neograph::program::detail {

enum class StoreMethod : std::uint8_t {
    Load = 0,
    Latest,
    LoadRunPublicationHead,
    LoadEvents,
    LoadEffects,
    LoadJavaScriptCommands,
    LoadCommandPublicationHead,
    LoadContextPublications,
    LoadHookOutboxEntries,
    VerifyStoredHistory,
    LoadEffectiveRuntimeState,
    LoadChildSyntheses,
    LoadMigrationPlan,
    LoadLineage,
    LoadRunLineage,
    LoadLineageHead,
    LoadGeneration,
    LoadGenerationInitialPublication,
    LoadGraphMigrationCapsule,
    LoadExecutionLease,
    LoadChildRelationHead,
    LoadChildRelation,
    LoadChildRelations,
    InsertChildRelation,
    UpdateChildRelation,
    ComparePublish,
    ComparePublishExecution,
    ComparePublishGraphSafePoint,
    ComparePublishTakeover,
    ComparePublishTakeoverExecution,
    ComparePublishBatch,
    Count
};

struct NEOGRAPH_PROGRAM_API StoreMethodCounts {
    std::uint64_t load = 0;
    std::uint64_t latest = 0;
    std::uint64_t load_run_publication_head = 0;
    std::uint64_t load_events = 0;
    std::uint64_t load_effects = 0;
    std::uint64_t load_javascript_commands = 0;
    std::uint64_t load_command_publication_head = 0;
    std::uint64_t load_context_publications = 0;
    std::uint64_t load_hook_outbox_entries = 0;
    std::uint64_t verify_stored_history = 0;
    std::uint64_t load_effective_runtime_state = 0;
    std::uint64_t load_child_syntheses = 0;
    std::uint64_t load_migration_plan = 0;
    std::uint64_t load_lineage = 0;
    std::uint64_t load_run_lineage = 0;
    std::uint64_t load_lineage_head = 0;
    std::uint64_t load_generation = 0;
    std::uint64_t load_generation_initial_publication = 0;
    std::uint64_t load_graph_migration_capsule = 0;
    std::uint64_t load_execution_lease = 0;
    std::uint64_t load_child_relation_head = 0;
    std::uint64_t load_child_relation = 0;
    std::uint64_t load_child_relations = 0;
    std::uint64_t insert_child_relation = 0;
    std::uint64_t update_child_relation = 0;
    std::uint64_t compare_publish = 0;
    std::uint64_t compare_publish_execution = 0;
    std::uint64_t compare_publish_graph_safe_point = 0;
    std::uint64_t compare_publish_takeover = 0;
    std::uint64_t compare_publish_takeover_execution = 0;
    std::uint64_t compare_publish_batch = 0;

    [[nodiscard]] std::uint64_t total() const noexcept;
    StoreMethodCounts&          operator+=(const StoreMethodCounts& rhs) noexcept;
};

[[nodiscard]] NEOGRAPH_PROGRAM_API StoreMethodCounts operator-(const StoreMethodCounts& lhs,
                                                                 const StoreMethodCounts& rhs) noexcept;

/** Fast-exit recording hook; returns immediately when no counting scope is active. */
NEOGRAPH_PROGRAM_API void note_store_method(StoreMethod method) noexcept;

/** Snapshots the cumulative counts accumulated while any counting scope is active. */
NEOGRAPH_PROGRAM_API StoreMethodCounts snapshot_store_method_counts() noexcept;

/** Enables store-method counting across all threads while alive and reports the delta since construction. */
class NEOGRAPH_PROGRAM_API StoreMethodCountScope {
public:
    StoreMethodCountScope() noexcept;
    ~StoreMethodCountScope();

    StoreMethodCountScope(const StoreMethodCountScope&)            = delete;
    StoreMethodCountScope& operator=(const StoreMethodCountScope&) = delete;
    StoreMethodCountScope(StoreMethodCountScope&&)                 = delete;
    StoreMethodCountScope& operator=(StoreMethodCountScope&&)      = delete;

    [[nodiscard]] StoreMethodCounts elapsed() const noexcept;
    void                            reset() noexcept;

private:
    StoreMethodCounts baseline_{};
};

}  // namespace neograph::program::detail
