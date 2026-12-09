#pragma once

#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "own_head_hints.h"
#include "run_record_cache.h"
#include "sqlite_v3_api.h"
#include "sqlite_v3_source.h"
#include "transition_validator.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct sqlite3;

namespace neograph::program::detail::sqlite_v3 {

/// Physical layout detected for an individual stream in SQLite.
enum class SqliteStreamLayout : std::uint8_t {
    Absent,
    V2,
    V3,
    V3Seeded,
};

/// Decides which layout owns a run stream; throws `SqliteV3ErrorReason::DualStreamLayout` if a
/// non-v2-seeded `run_ref` coexists with a legacy run head, or a `from_v2` `run_ref` lacks one.
[[nodiscard]] NEOGRAPH_SQLITE_V3_API SqliteStreamLayout route_run_stream(
    sqlite3*                                  db,
    const memory_v3::V3LayoutSource&          v3_layout,
    std::string_view                          owner_scope,
    std::string_view                          run_id,
    const EmptyV2Cache*                       empty_v2_cache     = nullptr,
    std::optional<std::uint64_t>              known_data_version = std::nullopt,
    std::shared_ptr<const SqliteV3Statements> sql                = {});

/// Decides which layout owns a lineage stream; throws `DualStreamLayout` if both exist.
[[nodiscard]] NEOGRAPH_SQLITE_V3_API SqliteStreamLayout route_lineage_stream(
    sqlite3*                                  db,
    const memory_v3::V3LayoutSource&          v3_layout,
    std::string_view                          owner_scope,
    std::string_view                          lineage_id,
    const EmptyV2Cache*                       empty_v2_cache     = nullptr,
    std::optional<std::uint64_t>              known_data_version = std::nullopt,
    std::shared_ptr<const SqliteV3Statements> sql                = {});

/// Decides which layout owns a parent's child-relation stream; throws `DualStreamLayout` if both exist.
[[nodiscard]] NEOGRAPH_SQLITE_V3_API SqliteStreamLayout route_relation_stream(
    sqlite3*                                  db,
    const memory_v3::V3LayoutSource&          v3_layout,
    std::string_view                          owner_scope,
    std::string_view                          parent_run_id,
    const EmptyV2Cache*                       empty_v2_cache     = nullptr,
    std::optional<std::uint64_t>              known_data_version = std::nullopt,
    std::shared_ptr<const SqliteV3Statements> sql                = {});

/// Looks up the stored string identifier for a `run` ordinal, or nullopt if absent.
[[nodiscard]] NEOGRAPH_SQLITE_V3_API std::optional<std::string> lookup_run_id_by_ordinal(
    sqlite3*                                  db,
    std::uint64_t                             run_ordinal,
    std::shared_ptr<const SqliteV3Statements> sql = default_sqlite_v3_statements());

/// Looks up the stored string identifier for a `lineage` ordinal, or nullopt if absent.
[[nodiscard]] NEOGRAPH_SQLITE_V3_API std::optional<std::string> lookup_lineage_id_by_ordinal(
    sqlite3*                                  db,
    std::uint64_t                             lineage_ordinal,
    std::shared_ptr<const SqliteV3Statements> sql = default_sqlite_v3_statements());

template <typename T>
struct V2OnlyRead {
    bool has_v3_stream = false;
    T    value{};
};

struct V2OnlyVoidRead {
    bool has_v3_stream = false;
};

/// Legacy table read backend supplied by `SQLiteProgramTransitionStore`.
class NEOGRAPH_SQLITE_V3_API SqliteV2ReadBackend {
public:
    virtual ~SqliteV2ReadBackend() = default;

    [[nodiscard]] virtual std::optional<ProgramRunPublicationHead> run_publication_head(
        std::string_view owner, std::string_view run_id) const = 0;
    [[nodiscard]] virtual std::optional<ProgramCommandPublicationHead> command_publication_head(
        std::string_view owner, std::string_view run_id) const = 0;
    [[nodiscard]] virtual std::optional<ProgramRunRecord> run(
        std::string_view owner, std::string_view run_id) const = 0;
    [[nodiscard]] virtual std::optional<ProgramJournalRecord> latest(
        std::string_view owner, std::string_view run_id) const = 0;
    [[nodiscard]] virtual std::vector<ProgramEvent> events(
        std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const = 0;
    [[nodiscard]] virtual std::vector<ProgramEffectOutboxEntry> effects(
        std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const = 0;
    [[nodiscard]] virtual std::vector<ProgramJavaScriptCommandJournalEntry> javascript_commands(
        std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const = 0;
    [[nodiscard]] virtual std::vector<ProgramContextPublication> context_publications(
        std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const = 0;
    [[nodiscard]] virtual std::vector<ProgramChildSynthesisRecord> child_syntheses(
        std::string_view owner, std::string_view run_id) const = 0;
    [[nodiscard]] virtual std::vector<HookOutboxEntry> hook_outbox_entries(
        std::string_view owner, std::string_view run_id) const = 0;
    virtual void verify_stored_history(std::string_view owner, std::string_view run_id) const = 0;
    [[nodiscard]] virtual std::optional<MigrationPlan> migration_plan(
        std::string_view owner, std::string_view run_id) const = 0;
    [[nodiscard]] virtual std::optional<ProgramRunLineage> lineage(
        std::string_view owner, std::string_view lineage_id) const = 0;
    [[nodiscard]] virtual std::optional<std::string> run_lineage_id(
        std::string_view owner, std::string_view run_id) const = 0;
    [[nodiscard]] virtual std::optional<ProgramRunLineage> run_lineage(
        std::string_view owner, std::string_view run_id) const = 0;
    [[nodiscard]] virtual std::optional<ProgramRunLineage> lineage_head(
        std::string_view owner, std::string_view lineage_id, std::string_view head_id) const = 0;
    [[nodiscard]] virtual std::optional<ProgramRunGeneration> generation(
        std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const = 0;
    [[nodiscard]] virtual std::optional<ProgramTransitionPublication> generation_initial_publication(
        std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const = 0;
    [[nodiscard]] virtual std::optional<GraphMigrationCapsule> graph_migration_capsule(
        std::string_view owner, std::string_view run_id, std::string_view source_lineage_head_id) const = 0;
    [[nodiscard]] virtual std::optional<ProgramExecutionLease> execution_lease(
        std::string_view owner, std::string_view run_id) const = 0;
    [[nodiscard]] virtual std::optional<ProgramChildRelationHead> child_relation_head(
        std::string_view owner, std::string_view parent_run_id) const = 0;
    [[nodiscard]] virtual std::optional<ProgramChildRelation> child_relation(
        std::string_view owner, std::string_view parent_run_id, std::string_view child_run_id) const = 0;
    [[nodiscard]] virtual std::vector<ProgramChildRelation> child_relations(
        std::string_view owner, std::string_view parent_run_id, bool open_only) const = 0;

    [[nodiscard]] virtual V2OnlyRead<std::optional<ProgramRunPublicationHead>> run_publication_head_if_no_v3(
        std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::optional<ProgramCommandPublicationHead>> command_publication_head_if_no_v3(
        std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::optional<ProgramRunRecord>> run_if_no_v3(
        std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::optional<ProgramJournalRecord>> latest_if_no_v3(
        std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::vector<ProgramEvent>> events_if_no_v3(
        std::string_view, std::string_view, std::uint64_t) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::vector<ProgramEffectOutboxEntry>> effects_if_no_v3(
        std::string_view, std::string_view, std::uint64_t) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::vector<ProgramJavaScriptCommandJournalEntry>> javascript_commands_if_no_v3(
        std::string_view, std::string_view, std::uint64_t) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::vector<ProgramContextPublication>> context_publications_if_no_v3(
        std::string_view, std::string_view, std::uint64_t) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::vector<ProgramChildSynthesisRecord>> child_syntheses_if_no_v3(
        std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::vector<HookOutboxEntry>> hook_outbox_entries_if_no_v3(
        std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyVoidRead verify_stored_history_if_no_v3(
        std::string_view, std::string_view) const {
        return {true};
    }
    [[nodiscard]] virtual V2OnlyRead<std::optional<MigrationPlan>> migration_plan_if_no_v3(
        std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::optional<ProgramRunLineage>> lineage_if_no_v3(
        std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::optional<ProgramRunLineage>> run_lineage_if_no_v3(
        std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::optional<ProgramRunLineage>> lineage_head_if_no_v3(
        std::string_view, std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::optional<ProgramRunGeneration>> generation_if_no_v3(
        std::string_view, std::string_view, std::uint64_t) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::optional<ProgramTransitionPublication>> generation_initial_publication_if_no_v3(
        std::string_view, std::string_view, std::uint64_t) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::optional<GraphMigrationCapsule>> graph_migration_capsule_if_no_v3(
        std::string_view, std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::optional<ProgramExecutionLease>> execution_lease_if_no_v3(
        std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::optional<ProgramChildRelationHead>> child_relation_head_if_no_v3(
        std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::optional<ProgramChildRelation>> child_relation_if_no_v3(
        std::string_view, std::string_view, std::string_view) const {
        return {true, {}};
    }
    [[nodiscard]] virtual V2OnlyRead<std::vector<ProgramChildRelation>> child_relations_if_no_v3(
        std::string_view, std::string_view, bool) const {
        return {true, {}};
    }
};

/// Combines all legacy and v3 child relations for one parent without throwing `DualStreamLayout`,
/// deduplicating by `child_run_id()` (v3 wins when `row_version` >= legacy), applying `open_only`,
/// and sorting ascending by `(ordinal(), child_run_id())`.
[[nodiscard]] NEOGRAPH_SQLITE_V3_API std::vector<ProgramChildRelation> union_child_relations(
    const SqliteV2ReadBackend&                v2,
    SqliteV3Codec&                            v3_codec,
    const memory_v3::V3LayoutSource&          v3_layout,
    std::string_view                          owner_scope,
    std::string_view                          parent_run_id,
    bool                                      open_only,
    std::shared_ptr<const SqliteV3Statements> sql = {});

class NEOGRAPH_SQLITE_V3_API SqliteStreamRouteCache {
public:
    virtual ~SqliteStreamRouteCache() = default;

    [[nodiscard]] virtual std::optional<SqliteStreamLayout> cached_run_route(
        std::string_view owner,
        std::string_view run_id) const = 0;

    [[nodiscard]] virtual std::optional<SqliteStreamLayout> cached_lineage_route(
        std::string_view owner,
        std::string_view lineage_id) const = 0;

    [[nodiscard]] virtual std::optional<SqliteStreamLayout> cached_relation_route(
        std::string_view owner,
        std::string_view parent_run_id) const = 0;

    [[nodiscard]] virtual std::optional<std::string> cached_lineage_id(
        std::uint64_t lineage_ordinal) const = 0;
};

/// Public and cross-stream SQLite store reader dispatching per stream between legacy and v3 layouts.
/// Caller holds the store mutex across every call.
class NEOGRAPH_SQLITE_V3_API SqliteMixedReader final {
public:
    SqliteMixedReader(sqlite3*                                  db,
                      const SqliteV2ReadBackend&                v2,
                      SqliteV3Codec&                            v3_codec,
                      const memory_v3::V3LayoutSource&          v3_layout,
                      detail::RunRecordCache*                   run_record_cache      = nullptr,
                      bool                                      keep_cold_reads       = true,
                      bool                                      reload_profiles_on_v3 = true,
                      bool                                      prefer_v3_routing     = false,
                      const SqliteStreamRouteCache*             route_cache           = nullptr,
                      const EmptyV2Cache*                       empty_v2_cache        = nullptr,
                      std::shared_ptr<const SqliteV3Statements> sql                   = {},
                      memory_v3::PendingKeepBatch*              deferred_keeps        = nullptr);

    [[nodiscard]] const std::shared_ptr<const SqliteV3Statements>& sql() const noexcept { return sql_; }

    [[nodiscard]] std::optional<ProgramRunPublicationHead>     run_publication_head(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<ProgramCommandPublicationHead> command_publication_head(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<ProgramRunRecord>              run(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<ProgramJournalRecord>          latest(std::string_view owner, std::string_view run_id) const;

    [[nodiscard]] std::vector<ProgramEvent>                        events(std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const;
    [[nodiscard]] std::vector<ProgramEffectOutboxEntry>            effects(std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const;
    [[nodiscard]] std::vector<ProgramJavaScriptCommandJournalEntry> javascript_commands(std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const;

    [[nodiscard]] std::vector<ProgramContextPublication> context_publications(std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const;
    [[nodiscard]] std::vector<ProgramChildSynthesisRecord> child_syntheses(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::vector<HookOutboxEntry>             hook_outbox_entries(std::string_view owner, std::string_view run_id) const;
    void                                                   verify_stored_history(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<MigrationPlan>             migration_plan(std::string_view owner, std::string_view run_id) const;

    [[nodiscard]] std::optional<ProgramRunLineage>            lineage(std::string_view owner, std::string_view lineage_id) const;
    [[nodiscard]] std::optional<ProgramRunLineage>            run_lineage(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<ProgramRunLineage>            lineage_head(std::string_view owner, std::string_view lineage_id, std::string_view head_id) const;
    [[nodiscard]] std::optional<ProgramRunGeneration>         generation(std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const;
    [[nodiscard]] std::optional<ProgramTransitionPublication> generation_initial_publication(std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const;
    [[nodiscard]] std::optional<GraphMigrationCapsule>        graph_migration_capsule(std::string_view owner, std::string_view run_id, std::string_view source_lineage_head_id) const;
    [[nodiscard]] std::optional<ProgramExecutionLease>        execution_lease(std::string_view owner, std::string_view run_id) const;

    [[nodiscard]] std::optional<ProgramChildRelationHead> child_relation_head(std::string_view owner, std::string_view parent_run_id) const;
    [[nodiscard]] std::optional<ProgramChildRelation>     child_relation(std::string_view owner, std::string_view parent_run_id, std::string_view child_run_id) const;
    [[nodiscard]] std::vector<ProgramChildRelation>       child_relations(std::string_view owner, std::string_view parent_run_id, bool open_only) const;

    [[nodiscard]] bool writer_is_stale(std::string_view owner, std::string_view run_id, std::uint64_t expected_fence) const;
    [[nodiscard]] std::optional<memory_v3::CurrentRun> v3_current_run(
        std::string_view owner, std::string_view run_id, std::string_view request_journal_id,
        bool with_migration_plan = true) const;

private:
    [[nodiscard]] bool                effective_keep_cold_reads() const noexcept;
    [[nodiscard]] memory_v3::V3CodecEnv make_v3_env() const noexcept;
    [[nodiscard]] memory_v3::V3Reader v3_reader() const;

    template <typename V3Fn, typename V2Fn>
    decltype(auto) dispatch_run(std::string_view owner, std::string_view run_id, V3Fn&& v3_fn, V2Fn&& v2_fn) const;

    template <typename V3Fn, typename V2Fn>
    decltype(auto) dispatch_lineage(std::string_view owner, std::string_view lineage_id, V3Fn&& v3_fn, V2Fn&& v2_fn) const;

    template <typename V3Fn, typename V2Fn>
    decltype(auto) dispatch_relation(std::string_view owner, std::string_view parent_run_id, V3Fn&& v3_fn, V2Fn&& v2_fn) const;

    sqlite3*                         db_ = nullptr;
    const SqliteV2ReadBackend&       v2_;
    SqliteV3Codec&                   v3_codec_;
    const memory_v3::V3LayoutSource& v3_layout_;
    detail::RunRecordCache*          run_record_cache_ = nullptr;
    bool                             keep_cold_reads_       = true;
    bool                             reload_profiles_on_v3_ = true;
    bool                             prefer_v3_routing_     = false;
    const SqliteStreamRouteCache*             route_cache_ = nullptr;
    const EmptyV2Cache*                       empty_v2_cache_ = nullptr;
    std::shared_ptr<const SqliteV3Statements> sql_;
    memory_v3::PendingKeepBatch*              deferred_keeps_ = nullptr;
};

#if defined(NEOGRAPH_PROGRAM_TESTING)
/// Test access (the testing build only): the reads of a run's stored histories made through one SqliteMixedReads, and
/// the latest commands it answered from a seed instead of the store.
struct HistoryReadCounts {
    std::uint64_t context_histories      = 0;
    std::uint64_t hook_heads             = 0;
    std::uint64_t latest_commands_read   = 0;
    std::uint64_t latest_commands_seeded = 0;
};

#endif
/// `TransitionReads` adapter routing each call per stream between legacy and v3 SQLite layouts.
/// Caller holds any required mutex for the lifetime of a call.
class NEOGRAPH_SQLITE_V3_API SqliteMixedReads final : public transition::TransitionReads {
public:
    SqliteMixedReads(sqlite3*                                  db,
                     std::string_view                          owner_scope,
                     transition::TransitionReads&              v2_reads,
                     SqliteV3Codec&                            v3_codec,
                     const memory_v3::V3LayoutSource&          v3_layout,
                     detail::GenerationCache*                  generations           = nullptr,
                     bool                                      keep_cold_reads       = true,
                     bool                                      reload_profiles_on_v3 = true,
                     const SqliteStreamRouteCache*             route_cache           = nullptr,
                     const EmptyV2Cache*                       empty_v2_cache        = nullptr,
                     std::shared_ptr<const SqliteV3Statements> sql                   = {},
                     memory_v3::PendingKeepBatch*              deferred_keeps        = nullptr);
    ~SqliteMixedReads() override;

    [[nodiscard]] const std::shared_ptr<const SqliteV3Statements>& sql() const noexcept { return sql_; }
    SqliteMixedReads(const SqliteMixedReads&)            = delete;
    SqliteMixedReads& operator=(const SqliteMixedReads&) = delete;

    void seed_latest_command(std::string_view run_id,
                             std::optional<ProgramJavaScriptCommandJournalEntry> command);
    void seed_vouched_history(std::string_view run_id,
                              std::shared_ptr<const detail::OwnHeadHints::VouchedRunHistory> vouched);
#if defined(NEOGRAPH_PROGRAM_TESTING)
    /// Counts the history reads of these reads into `counts` (null: none) from now on.
    void count_history_reads(HistoryReadCounts* counts) noexcept { history_reads_ = counts; }
#endif

    std::optional<GraphMigrationCapsule> graph_migration_capsule(
        std::string_view run_id, std::string_view lineage_head_id) override;
    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override;
    transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(
        std::string_view run_id) override;
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view run_id) override;
    std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock lock) override;
    std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock lock) override;
    std::optional<ProgramRunGeneration> generation(std::string_view lineage_id, std::uint64_t ordinal) override;
    std::optional<std::string> run_lineage_id(std::string_view run_id) override;
    transition::Borrowed<std::vector<ProgramContextPublication>> context_history(
        std::string_view run_id) override;
    transition::TransitionReads::LatestContextPublication latest_context_publication(
        std::string_view run_id) override;
    bool context_history_is_intact(const std::vector<ProgramContextPublication>& history) override;
    transition::Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(
        std::string_view run_id) override;
    transition::Borrowed<std::vector<HookOutboxEntry>> hook_heads(
        std::string_view run_id, const ProgramRunRecord& run) override;
    std::optional<HookOutboxEntry> hook_head_for_invocation(
        std::string_view run_id, std::string_view invocation_id, const ProgramRunRecord& run) override;
    std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock lock) override;
    std::optional<ProgramChildRelationHead> relation_head(std::string_view parent_run_id, Lock lock) override;
    std::optional<ProgramChildRelation> relation_row(
        std::string_view parent_run_id, std::string_view child_run_id, Lock lock) override;

private:
    struct SeededHistories {
        std::optional<ProgramRunRecord>                   run_record;
        std::vector<ProgramContextPublication>            contexts;
        std::vector<ProgramChildSynthesisRecord>          syntheses;
        std::vector<HookOutboxEntry>                      hooks;
        std::vector<ProgramJavaScriptCommandJournalEntry> commands;
        bool                                              context_intact = false;
        std::set<std::string, std::less<>>                invalid_hook_invocations;
    };

    [[nodiscard]] bool                   effective_keep_cold_reads() const noexcept;
    [[nodiscard]] memory_v3::V3CodecEnv  make_v3_env() const noexcept;
    [[nodiscard]] memory_v3::V3Reads&    ensure_v3_reads();
    [[nodiscard]] const SeededHistories& ensure_seeded_histories(std::string_view run_id);

    template <typename V3Fn, typename V2Fn>
    decltype(auto) dispatch_run(std::string_view run_id, V3Fn&& v3_fn, V2Fn&& v2_fn);

    template <typename V3Fn, typename V2Fn>
    decltype(auto) dispatch_lineage(std::string_view lineage_id, V3Fn&& v3_fn, V2Fn&& v2_fn);

    template <typename V3Fn, typename V2Fn>
    decltype(auto) dispatch_relation(std::string_view parent_run_id, V3Fn&& v3_fn, V2Fn&& v2_fn);

    sqlite3*                            db_ = nullptr;
    std::string                         owner_scope_;
    transition::TransitionReads&        v2_reads_;
    SqliteV3Codec&                      v3_codec_;
    const memory_v3::V3LayoutSource&    v3_layout_;
    detail::GenerationCache*            generations_     = nullptr;
    bool                                keep_cold_reads_       = true;
    bool                                reload_profiles_on_v3_ = true;
    const SqliteStreamRouteCache*             route_cache_    = nullptr;
    const EmptyV2Cache*                       empty_v2_cache_ = nullptr;
    std::shared_ptr<const SqliteV3Statements> sql_;
    memory_v3::PendingKeepBatch*              deferred_keeps_ = nullptr;
    std::map<std::string, std::optional<ProgramJavaScriptCommandJournalEntry>, std::less<>>
                                        seeded_latest_commands_;
    std::map<std::string, std::shared_ptr<const detail::OwnHeadHints::VouchedRunHistory>, std::less<>>
                                        seeded_vouched_;
    std::map<std::string, SeededHistories, std::less<>>
                                        seeded_histories_;
    std::unique_ptr<memory_v3::V3Reads> v3_reads_;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    HistoryReadCounts* history_reads_ = nullptr;
#endif
};

}  // namespace neograph::program::detail::sqlite_v3
