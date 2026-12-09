#pragma once

#include <neograph/api.h>
#include <neograph/hook_outbox.h>
#include <neograph/program/child_relation.h>
#include <neograph/program/child_synthesis.h>
#include <neograph/program/command_journal.h>
#include <neograph/program/event.h>
#include <neograph/program/graph_migration.h>
#include <neograph/program/lineage.h>
#include <neograph/program/migration.h>
#include <neograph/program/transition_store.h>

#include "memory_v3_codec.h"
#include "record_v3_segment.h"
#include "record_v3_stream.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::detail::memory_v3 {

struct PlannedReencodedStream {
    std::uint64_t                owner            = 0;
    record_v3::StreamKind        kind             = record_v3::StreamKind::Run;
    std::uint64_t                subject          = 0;
    std::uint64_t                head_sequence    = 0;
    std::optional<std::uint64_t> initial_sequence = std::nullopt;
};

struct ExistingLineageHead {
    std::uint64_t lineage_ordinal  = 0;
    std::uint64_t segment_sequence = 0;
    std::string   canonical_bytes;
};

struct ExistingRunHead {
    std::uint64_t run_ordinal   = 0;
    std::uint64_t head_sequence = 0;
};

struct V2RunSnapshot {
    std::string                                        run_id;
    ProgramRunRecord                                   run_record;
    ProgramJournalRecord                               journal_record;
    std::optional<MigrationPlan>                       migration_plan;
    std::string                                        last_publication_bytes;
    bool                                               has_active_lease = false;
    std::optional<std::string>                         lineage_id;
    std::vector<ProgramEvent>                          events;
    std::vector<ProgramEffectOutboxEntry>              effects;
    std::vector<ProgramJavaScriptCommandJournalEntry>  commands;
    std::vector<ProgramContextPublication>             contexts;
    std::vector<ProgramChildSynthesisRecord>           syntheses;
    std::vector<HookOutboxEntry>                       hooks;
    std::vector<GraphMigrationCapsule>                 capsules;
};

struct V2LineageSnapshot {
    std::string                                    lineage_id;
    ProgramRunLineage                              head;
    std::vector<ProgramRunLineage>                 history;
    std::vector<ProgramRunGeneration>              generations;
    std::map<std::uint64_t, ProgramTransitionPublication> generation_initial_publications;
    std::vector<std::string>                       member_run_ids;
};

struct V2RelationSnapshot {
    std::string                       parent_run_id;
    ProgramChildRelationHead          head;
    std::vector<ProgramChildRelation> rows;
};

struct ExistingV3State {
    std::set<std::string, std::less<>> native_v3_runs;
    std::set<std::string, std::less<>> seeded_v3_runs;
    std::set<std::string, std::less<>> native_v3_lineages;
    std::set<std::string, std::less<>> seeded_v3_lineages;
    std::set<std::string, std::less<>> native_v3_relations;
    std::set<std::string, std::less<>> seeded_v3_relations;
};

struct ReencodeOwnerInventory {
    std::string                                             owner_scope;
    std::map<std::string, V2RunSnapshot, std::less<>>       v2_runs;
    std::map<std::string, V2LineageSnapshot, std::less<>>   v2_lineages;
    std::map<std::string, V2RelationSnapshot, std::less<>>  v2_relations;
    ExistingV3State                                         existing_v3;
};

enum class PlannedReencodeUnitKind : std::uint8_t {
    Lineage  = 0,
    SoloRun  = 1,
    Relation = 2,
};

struct SelectedReencodeUnit {
    PlannedReencodeUnitKind  kind = PlannedReencodeUnitKind::SoloRun;
    std::string              id;  // lineage_id for Lineage, run_id for SoloRun, parent_run_id for Relation
    std::vector<std::string> member_run_ids;
};

struct ReencodeSelectionResult {
    std::vector<SelectedReencodeUnit> ordered_units;
    std::uint64_t                     skipped_live_runs      = 0;
    std::uint64_t                     skipped_live_lineages  = 0;
    std::uint64_t                     skipped_open_relations = 0;
    std::uint64_t                     skipped_seeded_streams = 0;
};

struct PlannedReencodeUnit {
    WritePlan                                                       write_plan;
    std::vector<PlannedReencodedStream>                             reencoded_streams;
    std::map<std::pair<std::string, std::string>, ExistingLineageHead> produced_lineage_heads;
    std::map<std::string, ExistingRunHead, std::less<>>             produced_run_heads;
};

using LineageHeadLookup =
    std::function<std::optional<ExistingLineageHead>(std::string_view lineage_id, std::string_view head_id)>;
using RunHeadLookup = std::function<std::optional<ExistingRunHead>(std::string_view run_id)>;

[[nodiscard]] NEOGRAPH_PROGRAM_API ReencodeSelectionResult
select_and_order_reencode_units(const ReencodeOwnerInventory& inventory);

[[nodiscard]] NEOGRAPH_PROGRAM_API PlannedReencodeUnit plan_reencoded_lineage_unit(
    std::uint64_t                                     owner_ordinal,
    std::uint64_t                                     lineage_ordinal,
    const V2LineageSnapshot&                          lineage,
    const std::map<std::string, V2RunSnapshot, std::less<>>& runs,
    const std::function<std::uint64_t(std::string_view)>& run_ordinal_of,
    const LineageHeadLookup&                          lookup_lineage_head,
    const RunHeadLookup&                              lookup_run_head,
    const record_v3::CodecProfileTable&               profiles,
    const record_v3::ContainerRules&                  rules,
    std::uint64_t                                     profile_id,
    const record_v3::DictionarySet*                   dictionaries = nullptr,
    std::size_t                                       shared_blob_threshold_bytes = 0,
    record_v3::SharedBlobWriteMemo*                   blob_write_memo = nullptr);

[[nodiscard]] NEOGRAPH_PROGRAM_API PlannedReencodeUnit plan_reencoded_solo_run_unit(
    std::uint64_t                       owner_ordinal,
    std::uint64_t                       run_ordinal,
    const V2RunSnapshot&                run,
    const LineageHeadLookup&            lookup_lineage_head,
    const RunHeadLookup&                lookup_run_head,
    const record_v3::CodecProfileTable& profiles,
    const record_v3::ContainerRules&    rules,
    std::uint64_t                       profile_id,
    const record_v3::DictionarySet*     dictionaries = nullptr,
    std::size_t                         shared_blob_threshold_bytes = 0,
    record_v3::SharedBlobWriteMemo*     blob_write_memo = nullptr);

[[nodiscard]] NEOGRAPH_PROGRAM_API PlannedReencodeUnit plan_reencoded_relation_unit(
    std::uint64_t                                     owner_ordinal,
    std::uint64_t                                     parent_run_ordinal,
    const V2RelationSnapshot&                         relation,
    const std::function<std::uint64_t(std::string_view)>& run_ordinal_of,
    const RunHeadLookup&                              lookup_run_head,
    const record_v3::CodecProfileTable&               profiles,
    const record_v3::ContainerRules&                  rules,
    std::uint64_t                                     profile_id,
    const record_v3::DictionarySet*                   dictionaries = nullptr,
    std::size_t                                       shared_blob_threshold_bytes = 0,
    record_v3::SharedBlobWriteMemo*                   blob_write_memo = nullptr);

[[nodiscard]] NEOGRAPH_PROGRAM_API ProgramContextPublication parse_v2_context_publication_bytes(
    std::string_view        bytes,
    const ProgramRunRecord& run);

NEOGRAPH_PROGRAM_API void populate_native_v3_lineage_heads(
    const V3LayoutSource&                                          layout,
    const V3CodecEnv&                                              env,
    std::uint64_t                                                  owner_ordinal,
    std::string_view                                               lineage_id,
    std::map<std::pair<std::string, std::string>, ExistingLineageHead>& cache,
    std::set<std::string, std::less<>>&                            loaded_lineages);

[[nodiscard]] NEOGRAPH_PROGRAM_API std::optional<ExistingRunHead> lookup_native_v3_run_head(
    const V3LayoutSource&                            layout,
    std::uint64_t                                    owner_ordinal,
    std::string_view                                 run_id,
    std::map<std::string, ExistingRunHead, std::less<>>& cache);

[[nodiscard]] NEOGRAPH_PROGRAM_API ProgramTransitionLegacyReencodeStatus compute_reencode_result_status(
    std::uint64_t reencoded_units,
    std::uint64_t remaining_units,
    std::uint64_t total_skipped) noexcept;

[[nodiscard]] NEOGRAPH_PROGRAM_API std::string format_reencode_detail(
    ProgramTransitionLegacyReencodeStatus status,
    std::uint64_t                     reencoded_runs,
    std::uint64_t                     reencoded_lineages,
    std::uint64_t                     reencoded_relations,
    std::uint64_t                     skipped_live,
    std::uint64_t                     skipped_seeded,
    std::uint64_t                     remaining_units);

}  // namespace neograph::program::detail::memory_v3
