#pragma once

#include "sqlite_v3_api.h"

#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::program::detail::sqlite_v3 {

inline constexpr std::size_t kMaxSqliteV3TablePrefixLength = 64;

enum class LegacyV2KeyEncoding : std::uint8_t {
    Direct,
    HarnessProgramStorageRunId,
};

struct LegacyV2HeadTableSpec {
    std::string         table;
    std::string         owner_column;
    std::string         key_column;
    std::string         required_column;
    LegacyV2KeyEncoding key_encoding       = LegacyV2KeyEncoding::Direct;
    bool                required_non_empty = false;
};

struct LegacyV2HeadConfig {
    bool                  enabled = true;
    LegacyV2HeadTableSpec run;
    LegacyV2HeadTableSpec lineage;
    LegacyV2HeadTableSpec relation;

    [[nodiscard]] static NEOGRAPH_SQLITE_V3_API LegacyV2HeadConfig program_store_defaults();
    [[nodiscard]] static NEOGRAPH_SQLITE_V3_API LegacyV2HeadConfig harness_store_defaults();
    [[nodiscard]] static NEOGRAPH_SQLITE_V3_API LegacyV2HeadConfig none();
};

struct SqliteV3TableConfig {
    std::string        table_prefix;
    LegacyV2HeadConfig legacy_v2 = LegacyV2HeadConfig::program_store_defaults();
};

NEOGRAPH_SQLITE_V3_API void validate_sqlite_v3_table_prefix(std::string_view prefix);
NEOGRAPH_SQLITE_V3_API void validate_sqlite_identifier(std::string_view name, std::string_view label);

[[nodiscard]] NEOGRAPH_SQLITE_V3_API std::vector<std::string> build_older_binary_guard_trigger_statements(
    std::string_view                  trigger_prefix,
    std::span<const std::string_view> guarded_tables);

[[nodiscard]] NEOGRAPH_SQLITE_V3_API std::vector<std::string> build_older_binary_guard_trigger_statements(
    std::string_view                  trigger_prefix,
    std::span<const std::string_view> guarded_tables,
    std::string_view                  error_message);

struct NEOGRAPH_SQLITE_V3_API SqliteV3Statements {
    std::string              table_prefix;
    bool                     legacy_v2_enabled = true;
    std::string              store_header_table;
    std::string              codec_profile_table;
    std::string              shared_blob_table;
    std::string              segment_blob_edge_table;
    std::vector<std::string> v3_table_names;
    std::vector<std::string> create_table_statements;
    std::vector<std::string> create_index_statements;

    // Header and codec profile statements.
    std::string select_store_header;
    std::string insert_store_header;
    std::string raise_store_header_write_format;
    std::string select_codec_profiles;
    std::string insert_codec_profile;

    // Ordinal table statements.
    std::string select_owner_ordinal_by_scope;
    std::string select_owner_scope_by_ordinal;
    std::string select_owner_exists_by_ordinal;
    std::string select_next_owner_ordinal;
    std::string insert_owner;
    std::string select_lineage_ordinal_by_id;
    std::string select_lineage_ordinal_and_ref_by_id;
    std::string select_lineage_owner_by_ordinal;
    std::string select_next_lineage_ordinal;
    std::string insert_lineage;
    std::string select_run_ordinal_by_id;
    std::string select_run_ordinal_and_ref_by_id;
    std::string select_run_owner_by_ordinal;
    std::string select_run_lineage_by_ordinal;
    std::string select_next_run_ordinal;
    std::string insert_run;
    std::string update_run_lineage;
    std::string select_run_id_by_ordinal;
    std::string select_lineage_id_by_ordinal;

    // Ref CAS and stream metadata statements.
    std::string select_run_ref;
    std::string select_run_first_sequence;
    std::string insert_run_ref_if_absent;
    std::string update_run_ref_cas;
    std::string select_lineage_ref;
    std::string select_lineage_first_sequence;
    std::string insert_lineage_ref_if_absent;
    std::string update_lineage_ref_cas;
    std::string select_relation_ref;
    std::string select_relation_first_sequence;
    std::string select_relation_ordinal_and_ref_by_id;
    std::string insert_relation_ref_if_absent;
    std::string update_relation_ref_cas;

    // Segment statements.
    std::string select_run_segment_meta;
    std::string insert_run_segment;
    std::string select_lineage_segment_meta;
    std::string insert_lineage_segment;
    std::string select_relation_segment_meta;
    std::string insert_relation_segment;
    std::string fetch_segments;

    // Index and stream detection statements.
    std::string select_effect_id_segment;
    std::string insert_effect_id_index;
    std::string select_capsule_segment;
    std::string insert_capsule_index;
    std::string select_synthesis_head_segment;
    std::string insert_synthesis_head_index;
    std::string select_generation_index;
    std::string insert_generation_index;
    std::string select_child_segment;
    std::string select_child_segment_by_ids;
    std::string select_has_child_row;
    std::string select_children_of;
    std::string insert_child_index;
    std::string select_has_any_v3_stream;

    // GC state, segment edges, scans, retirements, and guarded segment deletes.
    std::string select_gc_state;
    std::string insert_gc_state_if_absent;
    std::string bump_gc_epoch;
    std::string set_gc_edges_checked;
    std::string insert_segment_edge;
    std::string select_segment_edges_by_owner;
    std::string delete_outgoing_segment_edges_by_src;
    std::string select_owner_run_segments;
    std::string select_owner_lineage_segments;
    std::string select_owner_relation_segments;
    std::string select_owner_run_refs;
    std::string select_owner_lineage_refs;
    std::string select_owner_relation_refs;
    std::string select_owner_generation_indexes;
    std::string select_owner_effect_indexes;
    std::string select_owner_capsule_indexes;
    std::string select_owner_synthesis_indexes;
    std::string select_owner_child_indexes;
    std::string select_owner_has_from_v2;
    std::string delete_owner_run_effect_indexes;
    std::string delete_owner_run_capsule_indexes;
    std::string delete_owner_run_synthesis_indexes;
    std::string delete_run_ref;
    std::string delete_owner_lineage_generations;
    std::string delete_lineage_ref;
    std::string delete_owner_parent_child_indexes;
    std::string delete_relation_ref;
    std::string delete_run_segment_guarded;
    std::string delete_lineage_segment_guarded;
    std::string delete_relation_segment_guarded;
    std::string select_migration_state;
    std::string upsert_migration_state;
    std::string select_has_any_reencoded_stream;
    std::string select_reencoded_stream;
    std::string insert_reencoded_stream;
    std::string delete_reencoded_stream;
    std::string select_shared_blob;
    std::string upsert_shared_blob;
    std::string insert_segment_blob_edge;
    std::string select_has_segment_blob_edge;
    std::string delete_segment_blob_edges_by_src;
    std::string select_unreferenced_shared_blob_digests;
    std::string delete_shared_blob_if_unreferenced;

    // Composite segment fetches and head queries.
    std::string fetch_segment_rows;
    std::string fetch_run_segment;
    std::string fetch_relation_segment;
    std::string fetch_lineage_segment;
    std::string fetch_col_run_segment;
    std::string fetch_col_lineage_segment;
    std::string fetch_col_relation_segment;
    std::string select_lineage_by_id;
    std::string select_run_by_id;
    std::string select_relation_by_id;
    std::string select_child_by_ids;
    std::string select_routed_run_head;
    std::string select_routed_lineage_head;
    std::string select_routed_relation_head;

    // Legacy v2 routing probes.
    std::string probe_v2_tables_empty;
    std::string select_v2_run_head_exists;
    std::string select_v2_lineage_head_exists;
    std::string select_v2_relation_head_exists;

    [[nodiscard]] static std::shared_ptr<const SqliteV3Statements> create(
        const SqliteV3TableConfig& config = {});
};

[[nodiscard]] NEOGRAPH_SQLITE_V3_API std::shared_ptr<const SqliteV3Statements> default_sqlite_v3_statements();

NEOGRAPH_SQLITE_V3_API void require_compatible_sqlite_v3_statements(
    const SqliteV3Statements& lhs,
    const SqliteV3Statements& rhs,
    std::string_view          context);

}  // namespace neograph::program::detail::sqlite_v3
