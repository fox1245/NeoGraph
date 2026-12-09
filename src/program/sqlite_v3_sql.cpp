#include "sqlite_v3_sql.h"

#include "record_v3_schema.h"

#include <sqlite_v3_schema_generated.h>

#include <array>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3 {
namespace {

[[nodiscard]] constexpr char to_ascii_lower(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

[[nodiscard]] constexpr bool starts_with_ascii_icase(std::string_view value, std::string_view prefix) noexcept {
    if (value.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (to_ascii_lower(value[i]) != to_ascii_lower(prefix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool is_ascii_ident_start(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_';
}

[[nodiscard]] constexpr bool is_ascii_ident_char(char ch) noexcept {
    return is_ascii_ident_start(ch) || (ch >= '0' && ch <= '9');
}

void validate_sqlite_object_identifier(std::string_view name, std::string_view label) {
    validate_sqlite_identifier(name, label);
    if (starts_with_ascii_icase(name, "sqlite_")) {
        throw std::invalid_argument("SQLite object identifier must not start with reserved sqlite_ prefix: " +
                                    std::string(label));
    }
}

[[nodiscard]] std::string expand_prefix_template(std::string_view tmpl, std::string_view prefix) {
    constexpr std::string_view kToken = schema::templates::kPrefixToken;
    std::string                out;
    out.reserve(tmpl.size() + prefix.size() * 4);
    std::size_t pos = 0;
    while (pos < tmpl.size()) {
        const std::size_t hit = tmpl.find(kToken, pos);
        if (hit == std::string_view::npos) {
            out.append(tmpl.substr(pos));
            break;
        }
        out.append(tmpl.substr(pos, hit - pos));
        out.append(prefix);
        pos = hit + kToken.size();
    }
    return out;
}

[[nodiscard]] std::string qualified_table(std::string_view prefix, std::string_view base_table) {
    std::string out;
    out.reserve(5 + prefix.size() + base_table.size());
    out.append("main.");
    out.append(prefix);
    out.append(base_table);
    return out;
}

void validate_v2_spec(const LegacyV2HeadTableSpec& spec, std::string_view label) {
    validate_sqlite_object_identifier(spec.table, std::string(label) + ".table");
    validate_sqlite_identifier(spec.owner_column, std::string(label) + ".owner_column");
    validate_sqlite_identifier(spec.key_column, std::string(label) + ".key_column");
    if (!spec.required_column.empty()) {
        validate_sqlite_identifier(spec.required_column, std::string(label) + ".required_column");
    } else if (spec.required_non_empty) {
        throw std::invalid_argument("Legacy v2 required_non_empty requires a non-empty required_column for " +
                                    std::string(label));
    }
    switch (spec.key_encoding) {
        case LegacyV2KeyEncoding::Direct:
        case LegacyV2KeyEncoding::HarnessProgramStorageRunId:
            break;
        default:
            throw std::invalid_argument("Unknown LegacyV2KeyEncoding for " + std::string(label));
    }
}

[[nodiscard]] std::string build_v2_key_expr(const LegacyV2HeadTableSpec& spec, std::string_view key_expr) {
    switch (spec.key_encoding) {
        case LegacyV2KeyEncoding::Direct:
            return std::string(key_expr);
        case LegacyV2KeyEncoding::HarnessProgramStorageRunId:
            return "('program/' || length(CAST(?1 AS BLOB)) || '/' || ?1 || '/' || length(CAST(" +
                   std::string(key_expr) + " AS BLOB)) || '/' || " + std::string(key_expr) + ")";
    }
    throw std::invalid_argument("Unknown LegacyV2KeyEncoding");
}

[[nodiscard]] std::string build_v2_required_predicate(const LegacyV2HeadTableSpec& spec) {
    if (spec.required_column.empty()) {
        return {};
    }
    if (spec.required_non_empty) {
        return spec.required_column + " IS NOT NULL AND " + spec.required_column + " <> ''";
    }
    return spec.required_column + " IS NOT NULL";
}

[[nodiscard]] std::string build_v2_exists_expr(const LegacyV2HeadTableSpec& spec, std::string_view key_expr) {
    std::string sql = "EXISTS(SELECT 1 FROM main." + spec.table + " WHERE " + spec.owner_column + " = ?1 AND " +
                      spec.key_column + " = " + build_v2_key_expr(spec, key_expr);
    if (const std::string req = build_v2_required_predicate(spec); !req.empty()) {
        sql += " AND " + req;
    }
    sql += ")";
    return sql;
}

[[nodiscard]] std::string build_v2_not_exists_term(const LegacyV2HeadTableSpec& spec) {
    std::string sql = "NOT EXISTS(SELECT 1 FROM main." + spec.table;
    if (const std::string req = build_v2_required_predicate(spec); !req.empty()) {
        sql += " WHERE " + req;
    }
    sql += ")";
    return sql;
}

[[nodiscard]] std::string build_v2_head_exists_sql(const LegacyV2HeadTableSpec& spec) {
    std::string sql = "SELECT 1 FROM main." + spec.table + " WHERE " + spec.owner_column + " = ?1 AND " +
                      spec.key_column + " = " + build_v2_key_expr(spec, "?2");
    if (const std::string req = build_v2_required_predicate(spec); !req.empty()) {
        sql += " AND " + req;
    }
    sql += ";";
    return sql;
}

[[nodiscard]] std::string build_fetch_segment_rows_sql(std::string_view prefix) {
    const auto* run_entry = record_v3::find_stream_kind(record_v3::StreamKind::Run);
    const auto* rel_entry = record_v3::find_stream_kind(record_v3::StreamKind::Relation);
    const auto* lin_entry = record_v3::find_stream_kind(record_v3::StreamKind::Lineage);
    if (run_entry == nullptr || rel_entry == nullptr || lin_entry == nullptr) {
        throw std::logic_error("Missing record_v3 stream kind definition");
    }
    const std::string rc = std::to_string(run_entry->code);
    const std::string lc = std::to_string(lin_entry->code);
    const std::string xc = std::to_string(rel_entry->code);

    const std::string t_child_index      = qualified_table(prefix, "child_index");
    const std::string t_run_segment      = qualified_table(prefix, "run_segment");
    const std::string t_relation_segment = qualified_table(prefix, "relation_segment");
    const std::string t_lineage_segment  = qualified_table(prefix, "lineage_segment");
    const std::string t_run              = qualified_table(prefix, "run");

    return "WITH RECURSIVE split(idx, rest, tok) AS ("
           " SELECT -1, ?2, ''"
           " UNION ALL"
           " SELECT idx + 1, substr(rest, instr(rest, ';') + 1), substr(rest, 1, instr(rest, ';') - 1)"
           " FROM split WHERE instr(rest, ';') > 0"
           "), parts AS ("
           " SELECT idx, substr(tok, 1, instr(tok, ':') - 1) AS k_str, substr(tok, instr(tok, ':') + 1) AS tail1 FROM split WHERE idx >= 0"
           "), asked AS ("
           " SELECT idx AS ord, CAST(k_str AS INTEGER) AS kind,"
           " CAST(substr(tail1, 1, instr(tail1, ':') - 1) AS INTEGER) AS subject,"
           " CAST(substr(tail1, instr(tail1, ':') + 1) AS INTEGER) AS seq FROM parts"
           ") SELECT a.ord,"
           " CASE WHEN a.kind = " + rc + " AND s1.sequence IS NOT NULL THEN " + rc +
           "      WHEN a.kind = " + xc + " AND s2.sequence IS NOT NULL THEN " + xc +
           "      WHEN a.kind = " + lc + " AND s3.sequence IS NOT NULL THEN " + lc + " ELSE NULL END,"
           " CASE WHEN a.kind = " + rc + " AND s1.sequence IS NOT NULL THEN s1.run_ordinal"
           "      WHEN a.kind = " + xc + " AND s2.sequence IS NOT NULL THEN s2.parent_run_ordinal"
           "      WHEN a.kind = " + lc + " AND s3.sequence IS NOT NULL THEN s3.lineage_ordinal ELSE NULL END,"
           " COALESCE(s1.sequence, s2.sequence, s3.sequence),"
           " COALESCE(s1.header, s2.header, s3.header),"
           " COALESCE(s1.body, s2.body, s3.body),"
           " CASE a.kind WHEN " + rc + " THEN s1.peers WHEN " + xc + " THEN s2.peers WHEN " + lc +
           " THEN s3.peers ELSE NULL END,"
           " s2.child_run_ordinal, s3.generation_ordinal, cr.run_id,"
           " CASE WHEN s2.child_run_ordinal IS NOT NULL THEN EXISTS("
           "  SELECT 1 FROM " + t_child_index +
           " ci WHERE ci.owner_ordinal = ?1 AND ci.parent_run_ordinal = s2.parent_run_ordinal"
           "   AND ci.child_run_ordinal = s2.child_run_ordinal AND ci.sequence = s2.sequence"
           " ) ELSE 0 END"
           " FROM asked a"
           " LEFT JOIN " + t_run_segment + " s1 ON a.kind = " + rc +
           " AND s1.owner_ordinal = ?1 AND s1.run_ordinal = a.subject AND s1.sequence = a.seq"
           " LEFT JOIN " + t_relation_segment + " s2 ON a.kind = " + xc +
           " AND s2.owner_ordinal = ?1 AND s2.parent_run_ordinal = a.subject AND s2.sequence = a.seq"
           " LEFT JOIN " + t_lineage_segment + " s3 ON a.kind = " + lc +
           " AND s3.owner_ordinal = ?1 AND s3.lineage_ordinal = a.subject AND s3.sequence = a.seq"
           " LEFT JOIN " + t_run + " cr ON cr.owner_ordinal = ?1 AND cr.ordinal = s2.child_run_ordinal"
           " ORDER BY a.ord ASC;";
}

}  // namespace

LegacyV2HeadConfig LegacyV2HeadConfig::program_store_defaults() {
    LegacyV2HeadConfig cfg;
    cfg.enabled  = true;
    cfg.run      = {"program_transition_run_heads_v2", "owner_scope", "run_id", ""};
    cfg.lineage  = {"program_run_lineage_heads_v1", "owner_scope", "lineage_id", ""};
    cfg.relation = {"program_child_relation_heads_v1", "owner_scope", "parent_run_id", ""};
    return cfg;
}

LegacyV2HeadConfig LegacyV2HeadConfig::harness_store_defaults() {
    LegacyV2HeadConfig cfg;
    cfg.enabled = true;
    cfg.run     = {"neograph_harness_runs",
                   "owner_scope",
                   "run_id",
                   "journal_head",
                   LegacyV2KeyEncoding::HarnessProgramStorageRunId,
                   true};
    cfg.lineage = {"neograph_harness_program_lineage_heads", "owner_scope", "lineage_id", ""};
    cfg.relation = {"neograph_harness_program_child_relation_heads", "owner_scope", "parent_run_id", ""};
    return cfg;
}

LegacyV2HeadConfig LegacyV2HeadConfig::none() {
    LegacyV2HeadConfig cfg;
    cfg.enabled = false;
    return cfg;
}

void validate_sqlite_v3_table_prefix(std::string_view prefix) {
    if (prefix.empty()) {
        return;
    }
    if (prefix.size() > kMaxSqliteV3TablePrefixLength) {
        throw std::invalid_argument("SQLite v3 table prefix exceeds maximum length of 64 characters");
    }
    if (!is_ascii_ident_start(prefix.front())) {
        throw std::invalid_argument("SQLite v3 table prefix must start with [A-Za-z_]");
    }
    for (std::size_t i = 1; i < prefix.size(); ++i) {
        if (!is_ascii_ident_char(prefix[i])) {
            throw std::invalid_argument("SQLite v3 table prefix must match [A-Za-z_][A-Za-z0-9_]*");
        }
    }
    if (starts_with_ascii_icase(prefix, "sqlite_")) {
        throw std::invalid_argument("SQLite v3 table prefix must not start with reserved sqlite_ prefix");
    }
}

void validate_sqlite_identifier(std::string_view name, std::string_view label) {
    constexpr std::size_t kMaxIdentifierLength = 128;
    if (name.empty() || name.size() > kMaxIdentifierLength || !is_ascii_ident_start(name.front())) {
        throw std::invalid_argument("Invalid SQLite identifier for " + std::string(label));
    }
    for (std::size_t i = 1; i < name.size(); ++i) {
        if (!is_ascii_ident_char(name[i])) {
            throw std::invalid_argument("Invalid SQLite identifier character in " + std::string(label));
        }
    }
}

std::vector<std::string> build_older_binary_guard_trigger_statements(
    std::string_view                  trigger_prefix,
    std::span<const std::string_view> guarded_tables) {
    return build_older_binary_guard_trigger_statements(
        trigger_prefix, guarded_tables, schema::templates::kOlderBinaryGuardErrorMessage);
}

std::vector<std::string> build_older_binary_guard_trigger_statements(
    std::string_view                  trigger_prefix,
    std::span<const std::string_view> guarded_tables,
    std::string_view                  error_message) {
    validate_sqlite_object_identifier(trigger_prefix, "trigger_prefix");
    if (error_message.empty() || error_message.find('\'') != std::string_view::npos ||
        error_message.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("Invalid SQLite older-binary guard trigger error message");
    }

    std::set<std::string_view> seen;
    for (const std::string_view tbl : guarded_tables) {
        validate_sqlite_object_identifier(tbl, "guarded_tables");
        if (!seen.insert(tbl).second) {
            throw std::invalid_argument("Duplicate table in older-binary guard trigger list: " + std::string(tbl));
        }
    }

    struct TriggerOp {
        std::string_view suffix;
        std::string_view sql_op;
    };
    static constexpr std::array<TriggerOp, 3> kOps = {{
        {"ins", "INSERT"},
        {"upd", "UPDATE"},
        {"del", "DELETE"},
    }};

    const std::string fn(schema::kWriterGenerationFunctionName);
    const std::string gen = std::to_string(schema::kWriterGeneration);

    std::vector<std::string> out;
    out.reserve(guarded_tables.size() * kOps.size());
    for (const std::string_view tbl : guarded_tables) {
        for (const auto& op : kOps) {
            std::string stmt;
            stmt.reserve(160 + trigger_prefix.size() + tbl.size() * 2 + error_message.size());
            stmt.append("CREATE TRIGGER IF NOT EXISTS main.");
            stmt.append(trigger_prefix);
            stmt.append(tbl);
            stmt.push_back('_');
            stmt.append(op.suffix);
            stmt.append(" BEFORE ");
            stmt.append(op.sql_op);
            stmt.append(" ON ");
            stmt.append(tbl);
            stmt.append(" BEGIN SELECT RAISE(ABORT, '");
            stmt.append(error_message);
            stmt.append("') WHERE COALESCE(");
            stmt.append(fn);
            stmt.append("(), 0) < ");
            stmt.append(gen);
            stmt.append("; END;");
            out.push_back(std::move(stmt));
        }
    }
    return out;
}

void require_compatible_sqlite_v3_statements(
    const SqliteV3Statements& lhs,
    const SqliteV3Statements& rhs,
    std::string_view          context) {
    if (&lhs == &rhs) {
        return;
    }
    if (lhs.table_prefix != rhs.table_prefix) {
        throw std::invalid_argument(std::string(context) + ": SQLite v3 statements table_prefix mismatch");
    }
    if (lhs.legacy_v2_enabled != rhs.legacy_v2_enabled) {
        throw std::invalid_argument(std::string(context) + ": SQLite v3 statements legacy_v2_enabled mismatch");
    }
    if (lhs.store_header_table != rhs.store_header_table ||
        lhs.codec_profile_table != rhs.codec_profile_table ||
        lhs.shared_blob_table != rhs.shared_blob_table ||
        lhs.segment_blob_edge_table != rhs.segment_blob_edge_table ||
        lhs.v3_table_names != rhs.v3_table_names ||
        lhs.create_table_statements != rhs.create_table_statements ||
        lhs.create_index_statements != rhs.create_index_statements ||
        lhs.probe_v2_tables_empty != rhs.probe_v2_tables_empty ||
        lhs.select_v2_run_head_exists != rhs.select_v2_run_head_exists ||
        lhs.select_v2_lineage_head_exists != rhs.select_v2_lineage_head_exists ||
        lhs.select_v2_relation_head_exists != rhs.select_v2_relation_head_exists ||
        lhs.select_routed_run_head != rhs.select_routed_run_head ||
        lhs.select_routed_lineage_head != rhs.select_routed_lineage_head ||
        lhs.select_routed_relation_head != rhs.select_routed_relation_head) {
        throw std::invalid_argument(std::string(context) + ": SQLite v3 statements schema configuration mismatch");
    }
}

std::shared_ptr<const SqliteV3Statements> SqliteV3Statements::create(const SqliteV3TableConfig& config) {
    validate_sqlite_v3_table_prefix(config.table_prefix);
    if (config.legacy_v2.enabled) {
        validate_v2_spec(config.legacy_v2.run, "legacy_v2.run");
        validate_v2_spec(config.legacy_v2.lineage, "legacy_v2.lineage");
        validate_v2_spec(config.legacy_v2.relation, "legacy_v2.relation");
    }

    auto                   s = std::make_shared<SqliteV3Statements>();
    const std::string_view p = config.table_prefix;
    s->table_prefix          = std::string(p);
    s->legacy_v2_enabled     = config.legacy_v2.enabled;
    s->store_header_table    = std::string(p) + std::string(schema::templates::kStoreHeaderTableBaseName);
    s->codec_profile_table   = std::string(p) + std::string(schema::templates::kCodecProfileTableBaseName);
    s->shared_blob_table     = std::string(p) + std::string(schema::templates::kSharedBlobTableBaseName);
    s->segment_blob_edge_table = std::string(p) + std::string(schema::templates::kSegmentBlobEdgeTableBaseName);

    s->v3_table_names.reserve(schema::templates::kV3TableBaseNames.size());
    for (const std::string_view base : schema::templates::kV3TableBaseNames) {
        s->v3_table_names.push_back(std::string(p) + std::string(base));
    }

    s->create_table_statements.reserve(schema::templates::kCreateTableTemplates.size());
    for (const std::string_view tmpl : schema::templates::kCreateTableTemplates) {
        s->create_table_statements.push_back(expand_prefix_template(tmpl, p));
    }

    s->create_index_statements.reserve(schema::templates::kCreateIndexTemplates.size());
    for (const std::string_view tmpl : schema::templates::kCreateIndexTemplates) {
        s->create_index_statements.push_back(expand_prefix_template(tmpl, p));
    }

    namespace T = schema::templates;

    s->select_store_header            = expand_prefix_template(T::kSelectStoreHeaderSqlTemplate, p);
    s->insert_store_header            = expand_prefix_template(T::kInsertStoreHeaderSqlTemplate, p);
    s->raise_store_header_write_format = expand_prefix_template(T::kRaiseStoreHeaderWriteFormatSqlTemplate, p);
    s->select_codec_profiles          = expand_prefix_template(T::kSelectCodecProfilesSqlTemplate, p);
    s->insert_codec_profile           = expand_prefix_template(T::kInsertCodecProfileSqlTemplate, p);

    s->select_owner_ordinal_by_scope    = expand_prefix_template(T::kSelectOwnerOrdinalByScopeSqlTemplate, p);
    s->select_owner_scope_by_ordinal    = expand_prefix_template(T::kSelectOwnerScopeByOrdinalSqlTemplate, p);
    s->select_owner_exists_by_ordinal   = expand_prefix_template(T::kSelectOwnerExistsByOrdinalSqlTemplate, p);
    s->select_next_owner_ordinal        = expand_prefix_template(T::kSelectNextOwnerOrdinalSqlTemplate, p);
    s->insert_owner                     = expand_prefix_template(T::kInsertOwnerSqlTemplate, p);
    s->select_lineage_ordinal_by_id     = expand_prefix_template(T::kSelectLineageOrdinalByIdSqlTemplate, p);
    s->select_lineage_ordinal_and_ref_by_id =
        expand_prefix_template(T::kSelectLineageOrdinalAndRefByIdSqlTemplate, p);
    s->select_lineage_owner_by_ordinal  = expand_prefix_template(T::kSelectLineageOwnerByOrdinalSqlTemplate, p);
    s->select_next_lineage_ordinal      = expand_prefix_template(T::kSelectNextLineageOrdinalSqlTemplate, p);
    s->insert_lineage                   = expand_prefix_template(T::kInsertLineageSqlTemplate, p);
    s->select_run_ordinal_by_id         = expand_prefix_template(T::kSelectRunOrdinalByIdSqlTemplate, p);
    s->select_run_ordinal_and_ref_by_id = expand_prefix_template(T::kSelectRunOrdinalAndRefByIdSqlTemplate, p);
    s->select_run_owner_by_ordinal      = expand_prefix_template(T::kSelectRunOwnerByOrdinalSqlTemplate, p);
    s->select_run_lineage_by_ordinal    = expand_prefix_template(T::kSelectRunLineageByOrdinalSqlTemplate, p);
    s->select_next_run_ordinal          = expand_prefix_template(T::kSelectNextRunOrdinalSqlTemplate, p);
    s->insert_run                       = expand_prefix_template(T::kInsertRunSqlTemplate, p);
    s->update_run_lineage               = expand_prefix_template(T::kUpdateRunLineageSqlTemplate, p);
    s->select_run_id_by_ordinal         = expand_prefix_template(T::kSelectRunIdByOrdinalSqlTemplate, p);
    s->select_lineage_id_by_ordinal     = expand_prefix_template(T::kSelectLineageIdByOrdinalSqlTemplate, p);

    s->select_run_ref                 = expand_prefix_template(T::kSelectRunRefSqlTemplate, p);
    s->select_run_first_sequence      = expand_prefix_template(T::kSelectRunFirstSequenceSqlTemplate, p);
    s->insert_run_ref_if_absent       = expand_prefix_template(T::kInsertRunRefIfAbsentSqlTemplate, p);
    s->update_run_ref_cas             = expand_prefix_template(T::kUpdateRunRefCasSqlTemplate, p);
    s->select_lineage_ref             = expand_prefix_template(T::kSelectLineageRefSqlTemplate, p);
    s->select_lineage_first_sequence  = expand_prefix_template(T::kSelectLineageFirstSequenceSqlTemplate, p);
    s->insert_lineage_ref_if_absent   = expand_prefix_template(T::kInsertLineageRefIfAbsentSqlTemplate, p);
    s->update_lineage_ref_cas         = expand_prefix_template(T::kUpdateLineageRefCasSqlTemplate, p);
    s->select_relation_ref            = expand_prefix_template(T::kSelectRelationRefSqlTemplate, p);
    s->select_relation_first_sequence = expand_prefix_template(T::kSelectRelationFirstSequenceSqlTemplate, p);
    s->select_relation_ordinal_and_ref_by_id =
        expand_prefix_template(T::kSelectRelationOrdinalAndRefByIdSqlTemplate, p);
    s->insert_relation_ref_if_absent = expand_prefix_template(T::kInsertRelationRefIfAbsentSqlTemplate, p);
    s->update_relation_ref_cas       = expand_prefix_template(T::kUpdateRelationRefCasSqlTemplate, p);

    s->select_run_segment_meta      = expand_prefix_template(T::kSelectRunSegmentMetaSqlTemplate, p);
    s->insert_run_segment           = expand_prefix_template(T::kInsertRunSegmentSqlTemplate, p);
    s->select_lineage_segment_meta  = expand_prefix_template(T::kSelectLineageSegmentMetaSqlTemplate, p);
    s->insert_lineage_segment       = expand_prefix_template(T::kInsertLineageSegmentSqlTemplate, p);
    s->select_relation_segment_meta = expand_prefix_template(T::kSelectRelationSegmentMetaSqlTemplate, p);
    s->insert_relation_segment      = expand_prefix_template(T::kInsertRelationSegmentSqlTemplate, p);
    s->fetch_segments               = "\n" + expand_prefix_template(T::kFetchSegmentsSqlTemplate, p) + "\n";

    s->select_effect_id_segment      = expand_prefix_template(T::kSelectEffectIdSegmentSqlTemplate, p);
    s->insert_effect_id_index        = expand_prefix_template(T::kInsertEffectIdIndexSqlTemplate, p);
    s->select_capsule_segment        = expand_prefix_template(T::kSelectCapsuleSegmentSqlTemplate, p);
    s->insert_capsule_index          = expand_prefix_template(T::kInsertCapsuleIndexSqlTemplate, p);
    s->select_synthesis_head_segment = expand_prefix_template(T::kSelectSynthesisHeadSegmentSqlTemplate, p);
    s->insert_synthesis_head_index   = expand_prefix_template(T::kInsertSynthesisHeadIndexSqlTemplate, p);
    s->select_generation_index       = expand_prefix_template(T::kSelectGenerationIndexSqlTemplate, p);
    s->insert_generation_index       = expand_prefix_template(T::kInsertGenerationIndexSqlTemplate, p);
    s->select_child_segment          = expand_prefix_template(T::kSelectChildSegmentSqlTemplate, p);
    s->select_child_segment_by_ids   = expand_prefix_template(T::kSelectChildSegmentByIdsSqlTemplate, p);
    s->select_has_child_row          = expand_prefix_template(T::kSelectHasChildRowSqlTemplate, p);
    s->select_children_of            = expand_prefix_template(T::kSelectChildrenOfSqlTemplate, p);
    s->insert_child_index            = expand_prefix_template(T::kInsertChildIndexSqlTemplate, p);
    s->select_has_any_v3_stream      = expand_prefix_template(T::kSelectHasAnyV3StreamSqlTemplate, p);

    s->select_gc_state                    = expand_prefix_template(T::kSelectGcStateSqlTemplate, p);
    s->insert_gc_state_if_absent          = expand_prefix_template(T::kInsertGcStateIfAbsentSqlTemplate, p);
    s->bump_gc_epoch                      = expand_prefix_template(T::kBumpGcEpochSqlTemplate, p);
    s->set_gc_edges_checked               = expand_prefix_template(T::kSetGcEdgesCheckedSqlTemplate, p);
    s->insert_segment_edge                = expand_prefix_template(T::kInsertSegmentEdgeSqlTemplate, p);
    s->select_segment_edges_by_owner      = expand_prefix_template(T::kSelectSegmentEdgesByOwnerSqlTemplate, p);
    s->delete_outgoing_segment_edges_by_src =
        expand_prefix_template(T::kDeleteOutgoingSegmentEdgesBySrcSqlTemplate, p);
    s->select_owner_run_segments          = expand_prefix_template(T::kSelectOwnerRunSegmentsSqlTemplate, p);
    s->select_owner_lineage_segments      = expand_prefix_template(T::kSelectOwnerLineageSegmentsSqlTemplate, p);
    s->select_owner_relation_segments     = expand_prefix_template(T::kSelectOwnerRelationSegmentsSqlTemplate, p);
    s->select_owner_run_refs              = expand_prefix_template(T::kSelectOwnerRunRefsSqlTemplate, p);
    s->select_owner_lineage_refs          = expand_prefix_template(T::kSelectOwnerLineageRefsSqlTemplate, p);
    s->select_owner_relation_refs         = expand_prefix_template(T::kSelectOwnerRelationRefsSqlTemplate, p);
    s->select_owner_generation_indexes    = expand_prefix_template(T::kSelectOwnerGenerationIndexesSqlTemplate, p);
    s->select_owner_effect_indexes        = expand_prefix_template(T::kSelectOwnerEffectIndexesSqlTemplate, p);
    s->select_owner_capsule_indexes       = expand_prefix_template(T::kSelectOwnerCapsuleIndexesSqlTemplate, p);
    s->select_owner_synthesis_indexes     = expand_prefix_template(T::kSelectOwnerSynthesisIndexesSqlTemplate, p);
    s->select_owner_child_indexes         = expand_prefix_template(T::kSelectOwnerChildIndexesSqlTemplate, p);
    s->select_owner_has_from_v2           = expand_prefix_template(T::kSelectOwnerHasFromV2SqlTemplate, p);
    s->delete_owner_run_effect_indexes    = expand_prefix_template(T::kDeleteOwnerRunEffectIndexesSqlTemplate, p);
    s->delete_owner_run_capsule_indexes   = expand_prefix_template(T::kDeleteOwnerRunCapsuleIndexesSqlTemplate, p);
    s->delete_owner_run_synthesis_indexes = expand_prefix_template(T::kDeleteOwnerRunSynthesisIndexesSqlTemplate, p);
    s->delete_run_ref                     = expand_prefix_template(T::kDeleteRunRefSqlTemplate, p);
    s->delete_owner_lineage_generations   = expand_prefix_template(T::kDeleteOwnerLineageGenerationsSqlTemplate, p);
    s->delete_lineage_ref                 = expand_prefix_template(T::kDeleteLineageRefSqlTemplate, p);
    s->delete_owner_parent_child_indexes  = expand_prefix_template(T::kDeleteOwnerParentChildIndexesSqlTemplate, p);
    s->delete_relation_ref                = expand_prefix_template(T::kDeleteRelationRefSqlTemplate, p);
    s->delete_run_segment_guarded         = expand_prefix_template(T::kDeleteRunSegmentGuardedSqlTemplate, p);
    s->delete_lineage_segment_guarded     = expand_prefix_template(T::kDeleteLineageSegmentGuardedSqlTemplate, p);
    s->delete_relation_segment_guarded    = expand_prefix_template(T::kDeleteRelationSegmentGuardedSqlTemplate, p);
    s->select_migration_state             = expand_prefix_template(T::kSelectMigrationStateSqlTemplate, p);
    s->upsert_migration_state             = expand_prefix_template(T::kUpsertMigrationStateSqlTemplate, p);
    s->select_has_any_reencoded_stream    = expand_prefix_template(T::kSelectHasAnyReencodedStreamSqlTemplate, p);
    s->select_reencoded_stream            = expand_prefix_template(T::kSelectReencodedStreamSqlTemplate, p);
    s->insert_reencoded_stream            = expand_prefix_template(T::kInsertReencodedStreamSqlTemplate, p);
    s->delete_reencoded_stream            = expand_prefix_template(T::kDeleteReencodedStreamSqlTemplate, p);
    s->select_shared_blob                 = expand_prefix_template(T::kSelectSharedBlobSqlTemplate, p);
    s->upsert_shared_blob                 = expand_prefix_template(T::kUpsertSharedBlobSqlTemplate, p);
    s->insert_segment_blob_edge           = expand_prefix_template(T::kInsertSegmentBlobEdgeSqlTemplate, p);
    s->select_has_segment_blob_edge       = expand_prefix_template(T::kSelectHasSegmentBlobEdgeSqlTemplate, p);
    s->delete_segment_blob_edges_by_src   = expand_prefix_template(T::kDeleteSegmentBlobEdgesBySrcSqlTemplate, p);
    s->select_unreferenced_shared_blob_digests =
        expand_prefix_template(T::kSelectUnreferencedSharedBlobDigestsSqlTemplate, p);
    s->delete_shared_blob_if_unreferenced =
        expand_prefix_template(T::kDeleteSharedBlobIfUnreferencedSqlTemplate, p);

    const auto* run_entry = record_v3::find_stream_kind(record_v3::StreamKind::Run);
    const auto* rel_entry = record_v3::find_stream_kind(record_v3::StreamKind::Relation);
    if (run_entry == nullptr || rel_entry == nullptr) {
        throw std::logic_error("Missing record_v3 stream kind definition");
    }
    const std::string run_code_str = std::to_string(run_entry->code);
    const std::string rel_code_str = std::to_string(rel_entry->code);

    const std::string t_owner            = qualified_table(p, "owner");
    const std::string t_lineage          = qualified_table(p, "lineage");
    const std::string t_run              = qualified_table(p, "run");
    const std::string t_run_ref          = qualified_table(p, "run_ref");
    const std::string t_lineage_ref      = qualified_table(p, "lineage_ref");
    const std::string t_relation_ref     = qualified_table(p, "relation_ref");
    const std::string t_run_segment      = qualified_table(p, "run_segment");
    const std::string t_lineage_segment  = qualified_table(p, "lineage_segment");
    const std::string t_relation_segment = qualified_table(p, "relation_segment");
    const std::string t_generation_index = qualified_table(p, "generation_index");
    const std::string t_child_index      = qualified_table(p, "child_index");
    const std::string t_reencoded_stream = qualified_table(p, "reencoded_stream");
    const std::string run_unseeded_first =
        "COALESCE((SELECT COALESCE(re.initial_sequence, re.head_sequence) FROM " + t_reencoded_stream +
        " re WHERE re.owner_ordinal = o.ordinal AND re.stream_kind = " + run_code_str +
        " AND re.subject_ordinal = r.ordinal), 1)";
    const std::string rel_unseeded_first =
        "COALESCE((SELECT COALESCE(re.initial_sequence, re.head_sequence) FROM " + t_reencoded_stream +
        " re WHERE re.owner_ordinal = o.ordinal AND re.stream_kind = " + rel_code_str +
        " AND re.subject_ordinal = r.ordinal), 1)";

    s->fetch_segment_rows = build_fetch_segment_rows_sql(p);

    s->fetch_run_segment =
        "SELECT header, body, peers FROM " + t_run_segment +
        " WHERE owner_ordinal = ?1 AND run_ordinal = ?2 AND sequence = ?3;";
    s->fetch_relation_segment =
        "SELECT header, body, peers FROM " + t_relation_segment +
        " WHERE owner_ordinal = ?1 AND parent_run_ordinal = ?2 AND sequence = ?3;";
    s->fetch_lineage_segment =
        "SELECT header, body, peers FROM " + t_lineage_segment +
        " WHERE owner_ordinal = ?1 AND lineage_ordinal = ?2 AND sequence = ?3;";

    s->fetch_col_run_segment = s->fetch_run_segment;
    s->fetch_col_lineage_segment =
        "SELECT header, body, peers, generation_ordinal FROM " + t_lineage_segment +
        " WHERE owner_ordinal = ?1 AND lineage_ordinal = ?2 AND sequence = ?3;";
    s->fetch_col_relation_segment =
        "SELECT s2.header, s2.body, s2.peers, s2.child_run_ordinal, cr.run_id, "
        "CASE WHEN s2.child_run_ordinal IS NOT NULL THEN EXISTS("
        " SELECT 1 FROM " + t_child_index +
        " ci WHERE ci.owner_ordinal = ?1"
        "  AND ci.parent_run_ordinal = s2.parent_run_ordinal"
        "  AND ci.child_run_ordinal = s2.child_run_ordinal AND ci.sequence = s2.sequence"
        ") ELSE 0 END "
        "FROM " + t_relation_segment + " s2 "
        "LEFT JOIN " + t_run + " cr ON cr.owner_ordinal = ?1 AND cr.ordinal = s2.child_run_ordinal "
        "WHERE s2.owner_ordinal = ?1 AND s2.parent_run_ordinal = ?2 AND s2.sequence = ?3;";

    s->select_lineage_by_id =
        "SELECT o.ordinal, l.ordinal, lr.sequence, lr.head_id, lr.from_v2, "
        "(SELECT gi.generation_ordinal FROM " + t_generation_index + " gi "
        " WHERE gi.owner_ordinal = o.ordinal AND gi.lineage_ordinal = l.ordinal "
        "   AND gi.lineage_segment_sequence = lr.sequence LIMIT 1), "
        "(SELECT gi.run_ordinal FROM " + t_generation_index + " gi "
        " WHERE gi.owner_ordinal = o.ordinal AND gi.lineage_ordinal = l.ordinal "
        "   AND gi.lineage_segment_sequence = lr.sequence LIMIT 1), "
        "(SELECT gi.run_segment_sequence FROM " + t_generation_index + " gi "
        " WHERE gi.owner_ordinal = o.ordinal AND gi.lineage_ordinal = l.ordinal "
        "   AND gi.lineage_segment_sequence = lr.sequence LIMIT 1), "
        "CASE WHEN o.ordinal IS NULL THEN COALESCE((SELECT MAX(ordinal) FROM " + t_owner + "), 0) ELSE NULL END, "
        "CASE WHEN l.ordinal IS NULL THEN COALESCE((SELECT MAX(ordinal) FROM " + t_lineage + "), 0) ELSE NULL END, "
        "CASE WHEN lr.from_v2 IS NULL THEN NULL WHEN lr.from_v2 = 0 THEN 1 ELSE "
        " (SELECT MIN(ls.sequence) FROM " + t_lineage_segment + " ls "
        "  WHERE ls.owner_ordinal = o.ordinal AND ls.lineage_ordinal = l.ordinal) END "
        "FROM (SELECT 1) "
        "LEFT JOIN " + t_owner + " o ON o.owner_scope = ?1 "
        "LEFT JOIN " + t_lineage + " l ON l.owner_ordinal = o.ordinal AND l.lineage_id = ?2 "
        "LEFT JOIN " + t_lineage_ref + " lr ON lr.owner_ordinal = o.ordinal AND lr.lineage_ordinal = l.ordinal;";

    s->select_run_by_id =
        "SELECT o.ordinal, r.ordinal, r.lineage_ordinal, lin.lineage_id, "
        "rr.sequence, rr.fence, rr.head_id, rr.lease_id, rr.lease_segment_sequence, rr.latest_command_sequence, rr.from_v2, "
        "CASE WHEN o.ordinal IS NULL THEN COALESCE((SELECT MAX(ordinal) FROM " + t_owner + "), 0) ELSE NULL END, "
        "CASE WHEN r.ordinal IS NULL THEN COALESCE((SELECT MAX(ordinal) FROM " + t_run + "), 0) ELSE NULL END, "
        "CASE WHEN rr.from_v2 IS NULL THEN NULL WHEN rr.from_v2 = 0 THEN " + run_unseeded_first + " ELSE "
        " (SELECT MIN(rs.sequence) FROM " + t_run_segment + " rs "
        "  WHERE rs.owner_ordinal = o.ordinal AND rs.run_ordinal = r.ordinal) END "
        "FROM (SELECT 1) "
        "LEFT JOIN " + t_owner + " o ON o.owner_scope = ?1 "
        "LEFT JOIN " + t_run + " r ON r.owner_ordinal = o.ordinal AND r.run_id = ?2 "
        "LEFT JOIN " + t_lineage + " lin ON lin.owner_ordinal = o.ordinal AND lin.ordinal = r.lineage_ordinal "
        "LEFT JOIN " + t_run_ref + " rr ON rr.owner_ordinal = o.ordinal AND rr.run_ordinal = r.ordinal;";

    s->select_relation_by_id =
        "SELECT o.ordinal, r.ordinal, rl.sequence, rl.head_id, rl.from_v2, "
        "CASE WHEN o.ordinal IS NULL THEN COALESCE((SELECT MAX(ordinal) FROM " + t_owner + "), 0) ELSE NULL END, "
        "CASE WHEN r.ordinal IS NULL THEN COALESCE((SELECT MAX(ordinal) FROM " + t_run + "), 0) ELSE NULL END, "
        "CASE WHEN rl.from_v2 IS NULL THEN NULL WHEN rl.from_v2 = 0 THEN " + rel_unseeded_first + " ELSE "
        " (SELECT MIN(rs.sequence) FROM " + t_relation_segment + " rs "
        "  WHERE rs.owner_ordinal = o.ordinal AND rs.parent_run_ordinal = r.ordinal) END "
        "FROM (SELECT 1) "
        "LEFT JOIN " + t_owner + " o ON o.owner_scope = ?1 "
        "LEFT JOIN " + t_run + " r ON r.owner_ordinal = o.ordinal AND r.run_id = ?2 "
        "LEFT JOIN " + t_relation_ref + " rl ON rl.owner_ordinal = o.ordinal AND rl.parent_run_ordinal = r.ordinal;";

    s->select_child_by_ids =
        "SELECT o.ordinal, p.ordinal, c.ordinal, "
        "(SELECT ci.sequence FROM " + t_child_index + " ci "
        " WHERE ci.owner_ordinal = o.ordinal AND ci.parent_run_ordinal = p.ordinal AND ci.child_run_ordinal = c.ordinal "
        " ORDER BY ci.sequence DESC LIMIT 1), "
        "CASE WHEN o.ordinal IS NULL THEN COALESCE((SELECT MAX(ordinal) FROM " + t_owner + "), 0) ELSE NULL END, "
        "CASE WHEN p.ordinal IS NULL OR c.ordinal IS NULL THEN COALESCE((SELECT MAX(ordinal) FROM " + t_run + "), 0) ELSE NULL END "
        "FROM (SELECT 1) "
        "LEFT JOIN " + t_owner + " o ON o.owner_scope = ?1 "
        "LEFT JOIN " + t_run + " p ON p.owner_ordinal = o.ordinal AND p.run_id = ?2 "
        "LEFT JOIN " + t_run + " c ON c.owner_ordinal = o.ordinal AND c.run_id = ?3;";

    const std::string run_v2_expr = config.legacy_v2.enabled
                                        ? build_v2_exists_expr(config.legacy_v2.run, "?2")
                                        : std::string("0");
    const std::string lineage_v2_by_id_expr = config.legacy_v2.enabled
                                                  ? build_v2_exists_expr(config.legacy_v2.lineage, "?2")
                                                  : std::string("0");
    const std::string lineage_v2_by_join_expr =
        config.legacy_v2.enabled
            ? ("CASE WHEN lin.lineage_id IS NOT NULL THEN " +
               build_v2_exists_expr(config.legacy_v2.lineage, "lin.lineage_id") + " ELSE 0 END")
            : std::string("0");
    const std::string relation_v2_expr = config.legacy_v2.enabled
                                             ? build_v2_exists_expr(config.legacy_v2.relation, "?2")
                                             : std::string("0");

    s->select_routed_run_head =
        "SELECT " + run_v2_expr + ", "
        "o.ordinal, r.ordinal, r.lineage_ordinal, lin.lineage_id, "
        "rr.sequence, rr.fence, rr.head_id, rr.lease_id, rr.lease_segment_sequence, rr.latest_command_sequence, rr.from_v2, "
        "lr.sequence, lr.head_id, lr.from_v2, "
        "(SELECT gi.generation_ordinal FROM " + t_generation_index + " gi "
        " WHERE gi.owner_ordinal = o.ordinal AND gi.lineage_ordinal = r.lineage_ordinal "
        "   AND gi.run_ordinal = r.ordinal AND gi.run_segment_sequence = rr.sequence LIMIT 1), "
        "(SELECT gi.lineage_segment_sequence FROM " + t_generation_index + " gi "
        " WHERE gi.owner_ordinal = o.ordinal AND gi.lineage_ordinal = r.lineage_ordinal "
        "   AND gi.run_ordinal = r.ordinal AND gi.run_segment_sequence = rr.sequence LIMIT 1), " +
        lineage_v2_by_join_expr + ", "
        "CASE WHEN rr.from_v2 IS NULL THEN NULL WHEN rr.from_v2 = 0 THEN " + run_unseeded_first + " ELSE "
        " (SELECT MIN(rs.sequence) FROM " + t_run_segment + " rs "
        "  WHERE rs.owner_ordinal = o.ordinal AND rs.run_ordinal = r.ordinal) END, "
        "CASE WHEN lr.from_v2 IS NULL THEN NULL WHEN lr.from_v2 = 0 THEN 1 ELSE "
        " (SELECT MIN(ls.sequence) FROM " + t_lineage_segment + " ls "
        "  WHERE ls.owner_ordinal = o.ordinal AND ls.lineage_ordinal = r.lineage_ordinal) END "
        "FROM (SELECT 1) "
        "LEFT JOIN " + t_owner + " o ON o.owner_scope = ?1 "
        "LEFT JOIN " + t_run + " r ON r.owner_ordinal = o.ordinal AND r.run_id = ?2 "
        "LEFT JOIN " + t_lineage + " lin ON lin.owner_ordinal = o.ordinal AND lin.ordinal = r.lineage_ordinal "
        "LEFT JOIN " + t_run_ref + " rr ON rr.owner_ordinal = o.ordinal AND rr.run_ordinal = r.ordinal "
        "LEFT JOIN " + t_lineage_ref + " lr ON lr.owner_ordinal = o.ordinal AND lr.lineage_ordinal = r.lineage_ordinal;";

    s->select_routed_lineage_head =
        "SELECT " + lineage_v2_by_id_expr + ", "
        "o.ordinal, l.ordinal, lr.sequence, lr.head_id, lr.from_v2, "
        "(SELECT gi.generation_ordinal FROM " + t_generation_index + " gi "
        " WHERE gi.owner_ordinal = o.ordinal AND gi.lineage_ordinal = l.ordinal "
        "   AND gi.lineage_segment_sequence = lr.sequence LIMIT 1), "
        "(SELECT gi.run_ordinal FROM " + t_generation_index + " gi "
        " WHERE gi.owner_ordinal = o.ordinal AND gi.lineage_ordinal = l.ordinal "
        "   AND gi.lineage_segment_sequence = lr.sequence LIMIT 1), "
        "(SELECT gi.run_segment_sequence FROM " + t_generation_index + " gi "
        " WHERE gi.owner_ordinal = o.ordinal AND gi.lineage_ordinal = l.ordinal "
        "   AND gi.lineage_segment_sequence = lr.sequence LIMIT 1), "
        "CASE WHEN lr.from_v2 IS NULL THEN NULL WHEN lr.from_v2 = 0 THEN 1 ELSE "
        " (SELECT MIN(ls.sequence) FROM " + t_lineage_segment + " ls "
        "  WHERE ls.owner_ordinal = o.ordinal AND ls.lineage_ordinal = l.ordinal) END "
        "FROM (SELECT 1) "
        "LEFT JOIN " + t_owner + " o ON o.owner_scope = ?1 "
        "LEFT JOIN " + t_lineage + " l ON l.owner_ordinal = o.ordinal AND l.lineage_id = ?2 "
        "LEFT JOIN " + t_lineage_ref + " lr ON lr.owner_ordinal = o.ordinal AND lr.lineage_ordinal = l.ordinal;";

    s->select_routed_relation_head =
        "SELECT " + relation_v2_expr + ", "
        "o.ordinal, r.ordinal, rl.sequence, rl.head_id, rl.from_v2, "
        "CASE WHEN rl.from_v2 IS NULL THEN NULL WHEN rl.from_v2 = 0 THEN " + rel_unseeded_first + " ELSE "
        " (SELECT MIN(rs.sequence) FROM " + t_relation_segment + " rs "
        "  WHERE rs.owner_ordinal = o.ordinal AND rs.parent_run_ordinal = r.ordinal) END "
        "FROM (SELECT 1) "
        "LEFT JOIN " + t_owner + " o ON o.owner_scope = ?1 "
        "LEFT JOIN " + t_run + " r ON r.owner_ordinal = o.ordinal AND r.run_id = ?2 "
        "LEFT JOIN " + t_relation_ref + " rl ON rl.owner_ordinal = o.ordinal AND rl.parent_run_ordinal = r.ordinal;";

    if (config.legacy_v2.enabled) {
        s->probe_v2_tables_empty =
            "SELECT " + build_v2_not_exists_term(config.legacy_v2.run) + " AND " +
            build_v2_not_exists_term(config.legacy_v2.lineage) + " AND " +
            build_v2_not_exists_term(config.legacy_v2.relation) + ";";
        s->select_v2_run_head_exists      = build_v2_head_exists_sql(config.legacy_v2.run);
        s->select_v2_lineage_head_exists  = build_v2_head_exists_sql(config.legacy_v2.lineage);
        s->select_v2_relation_head_exists = build_v2_head_exists_sql(config.legacy_v2.relation);
    } else {
        // Safe queries that never reference legacy tables and bind ?1/?2 if called directly.
        static constexpr std::string_view kDisabledV2RowExists =
            "SELECT 1 WHERE 0 AND ?1 IS NOT NULL AND ?2 IS NOT NULL;";
        s->probe_v2_tables_empty          = "SELECT 1;";
        s->select_v2_run_head_exists      = std::string(kDisabledV2RowExists);
        s->select_v2_lineage_head_exists  = std::string(kDisabledV2RowExists);
        s->select_v2_relation_head_exists = std::string(kDisabledV2RowExists);
    }

    return s;
}

std::shared_ptr<const SqliteV3Statements> default_sqlite_v3_statements() {
    static const std::shared_ptr<const SqliteV3Statements> kDefault =
        SqliteV3Statements::create(SqliteV3TableConfig{});
    return kDefault;
}

}  // namespace neograph::program::detail::sqlite_v3
