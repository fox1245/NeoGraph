#pragma once

#include "memory_v3_reads.h"
#include "record_v3_schema.h"
#include "sqlite_v3_corpus_enums.h"

#include <neograph/json.h>
#include <neograph/program/child_relation.h>
#include <neograph/program/transition_store.h>
#include <sqlite_v3_schema_generated.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace neograph::program::detail::sqlite_v3::corpus {

/// Marker for an untyped std::exception raised by a store or reader instead of a typed reason.
struct UntypedException {
    friend constexpr bool operator==(UntypedException, UntypedException) noexcept = default;
};

/// Structured reason reported by any v3 store, codec, layout, or record-layer entry point.
using TypedReason = std::variant<
    std::monostate,
    UntypedException,
    memory_v3::VerdictKind,
    memory_v3::CorruptReason,
    SqliteV3ErrorReason,
    record_v3::RecordV3ErrorCode,
    memory_v3::HistoryReason,
    memory_v3::RefusalReason,
    ProgramTransitionPublishResult,
    ProgramChildRelationRefusal>;

inline bool is_corpus_reason_enum(const TypedReason& reason) noexcept {
    return std::holds_alternative<memory_v3::VerdictKind>(reason) ||
           std::holds_alternative<memory_v3::CorruptReason>(reason) ||
           std::holds_alternative<SqliteV3ErrorReason>(reason) ||
           std::holds_alternative<record_v3::RecordV3ErrorCode>(reason);
}

inline std::string_view history_reason_name(memory_v3::HistoryReason reason) noexcept {
    switch (reason) {
        case memory_v3::HistoryReason::EventSequence: return "EventSequence";
        case memory_v3::HistoryReason::EffectSequence: return "EffectSequence";
        case memory_v3::HistoryReason::CommandSequence: return "CommandSequence";
    }
    return "Unknown";
}

inline std::string_view refusal_reason_name(memory_v3::RefusalReason reason) noexcept {
    switch (reason) {
        case memory_v3::RefusalReason::OwnerMismatch: return "OwnerMismatch";
        case memory_v3::RefusalReason::NoCanonicalPublication: return "NoCanonicalPublication";
        case memory_v3::RefusalReason::PublicationJournalMismatch: return "PublicationJournalMismatch";
        case memory_v3::RefusalReason::GenerationWithoutLineage: return "GenerationWithoutLineage";
        case memory_v3::RefusalReason::GenerationLineageMismatch: return "GenerationLineageMismatch";
        case memory_v3::RefusalReason::ForkAndReplay: return "ForkAndReplay";
        case memory_v3::RefusalReason::SourceWithoutOwnLineage: return "SourceWithoutOwnLineage";
        case memory_v3::RefusalReason::SourceIsOwnLineage: return "SourceIsOwnLineage";
        case memory_v3::RefusalReason::RelationRowWithoutHead: return "RelationRowWithoutHead";
        case memory_v3::RefusalReason::RelationNamesOtherParent: return "RelationNamesOtherParent";
        case memory_v3::RefusalReason::ClosedHeadNotOwn: return "ClosedHeadNotOwn";
        case memory_v3::RefusalReason::TwoRelationWritesToOneSet: return "TwoRelationWritesToOneSet";
        case memory_v3::RefusalReason::CapsuleRunMismatch: return "CapsuleRunMismatch";
        case memory_v3::RefusalReason::RunSequenceMismatch: return "RunSequenceMismatch";
        case memory_v3::RefusalReason::RunRefDisagrees: return "RunRefDisagrees";
        case memory_v3::RefusalReason::LeaseDisagrees: return "LeaseDisagrees";
        case memory_v3::RefusalReason::LineageExistenceDisagrees: return "LineageExistenceDisagrees";
        case memory_v3::RefusalReason::LineageRefDisagrees: return "LineageRefDisagrees";
        case memory_v3::RefusalReason::RelationEpoch: return "RelationEpoch";
        case memory_v3::RefusalReason::RelationSequence: return "RelationSequence";
        case memory_v3::RefusalReason::RelationRefDisagrees: return "RelationRefDisagrees";
        case memory_v3::RefusalReason::KeptLeaseDiffers: return "KeptLeaseDiffers";
        case memory_v3::RefusalReason::OwnRelationRefDisagrees: return "OwnRelationRefDisagrees";
        case memory_v3::RefusalReason::RunLineageDisagrees: return "RunLineageDisagrees";
        case memory_v3::RefusalReason::ParentRunRefDisagrees: return "ParentRunRefDisagrees";
    }
    return "Unknown";
}

inline std::string_view publish_result_name(ProgramTransitionPublishResult result) noexcept {
    switch (result) {
        case ProgramTransitionPublishResult::Published: return "Published";
        case ProgramTransitionPublishResult::AlreadyPresent: return "AlreadyPresent";
        case ProgramTransitionPublishResult::Conflict: return "Conflict";
        case ProgramTransitionPublishResult::Stale: return "Stale";
        case ProgramTransitionPublishResult::Unknown: return "Unknown";
        case ProgramTransitionPublishResult::Collected: return "Collected";
        case ProgramTransitionPublishResult::RetryableConflict: return "RetryableConflict";
    }
    return "Unknown";
}

inline std::string describe_typed_reason(const TypedReason& reason) {
    if (std::holds_alternative<std::monostate>(reason)) {
        return "None";
    }
    if (std::holds_alternative<UntypedException>(reason)) {
        return "UntypedException";
    }
    if (const auto* v = std::get_if<memory_v3::VerdictKind>(&reason)) {
        return "VerdictKind::" + std::string(enum_name(*v));
    }
    if (const auto* v = std::get_if<memory_v3::CorruptReason>(&reason)) {
        return "CorruptReason::" + std::string(enum_name(*v));
    }
    if (const auto* v = std::get_if<SqliteV3ErrorReason>(&reason)) {
        return "SqliteV3ErrorReason::" + std::string(enum_name(*v));
    }
    if (const auto* v = std::get_if<record_v3::RecordV3ErrorCode>(&reason)) {
        return "RecordV3ErrorCode::" + std::string(enum_name(*v));
    }
    if (const auto* v = std::get_if<memory_v3::HistoryReason>(&reason)) {
        return "HistoryReason::" + std::string(history_reason_name(*v));
    }
    if (const auto* v = std::get_if<memory_v3::RefusalReason>(&reason)) {
        return "RefusalReason::" + std::string(refusal_reason_name(*v));
    }
    if (const auto* v = std::get_if<ProgramTransitionPublishResult>(&reason)) {
        return "ProgramTransitionPublishResult::" + std::string(publish_result_name(*v));
    }
    if (const auto* v = std::get_if<ProgramChildRelationRefusal>(&reason)) {
        return "ProgramChildRelationRefusal::" + std::string(to_string(*v));
    }
    return "Unknown";
}

enum class InvariantSource : std::uint8_t {
    SqlSchema,
    RecordSchema,
    StageVerdictKind,
    ReaderCorruptReason,
    StoreSqliteV3ErrorReason,
};

enum class SqlConstraintKind : std::uint8_t {
    RowPresent,
    ColumnType,
    ColumnNotNull,
    ColumnUnique,
    ColumnCheck,
    PrimaryKey,
    CompositeUnique,
    ForeignKey,
    TableCheck,
};

struct SqlConstraintTarget {
    SqlConstraintKind        kind = SqlConstraintKind::RowPresent;
    std::string              table;
    std::string              column;
    std::string              declared_type;
    std::vector<std::string> key_columns;
    std::string              ref_table;
    std::vector<std::string> ref_columns;
    std::string              check_expr;
    bool                     strict = true;
    bool                     without_rowid = false;
};

enum class RecordConstraintKind : std::uint8_t {
    ContainerVersion,
    FieldTableVersion,
    CodecEntry,
    StreamKindEntry,
    FormatOwningStream,
    FormatOwnId,
    TableSchemaVersion,
    FieldPresence,
    FieldType,
    FieldRequires,
    FieldTargets,
    ErrorCodeRule,
};

struct RecordConstraintTarget {
    RecordConstraintKind kind = RecordConstraintKind::ContainerVersion;
    std::uint32_t        format_code = 0;
    std::string          format_name;
    std::uint32_t        storage_schema_version = 0;
    std::string          field_name;
    record_v3::FieldKind field_kind = record_v3::FieldKind::Format;
    record_v3::Presence  presence = record_v3::Presence::Required;
};

struct InvariantEntry {
    std::string                           id;
    InvariantSource                       source = InvariantSource::SqlSchema;
    TypedReason                           expected_reason;
    std::optional<SqlConstraintTarget>    sql;
    std::optional<RecordConstraintTarget> record;
};

namespace detail_inventory {

struct SqlReaderOrderRule {
    std::string_view                  table;
    std::string_view                  column;
    std::optional<SqlConstraintKind>  kind;
    TypedReason                       reason;
};

inline constexpr std::array<SqlReaderOrderRule, 49> kSqlReaderCheckOrder = {{
    // StoreOpen: profile and header metadata checks
    {"codec_profile", {}, SqlConstraintKind::RowPresent, SqliteV3ErrorReason::CodecProfileMismatch},
    {"codec_profile", {}, SqlConstraintKind::PrimaryKey, SqliteV3ErrorReason::CodecProfileMismatch},
    {"codec_profile", "*", std::nullopt, SqliteV3ErrorReason::CodecProfileMismatch},
    {"store_header", {}, SqlConstraintKind::RowPresent, SqliteV3ErrorReason::CorruptStoreHeader},
    {"store_header", "format_version", std::nullopt, SqliteV3ErrorReason::UnknownFormatVersion},
    {"store_header", "metadata_version", std::nullopt, SqliteV3ErrorReason::UnknownMetadataVersion},
    {"store_header", "*", std::nullopt, SqliteV3ErrorReason::CorruptStoreHeader},

    // Stage ordinal / unique checks
    {"owner", {}, SqlConstraintKind::ColumnUnique, memory_v3::VerdictKind::OrdinalKeyTaken},
    {"owner", {}, SqlConstraintKind::RowPresent, memory_v3::CorruptReason::NoTableRow},
    {"owner", "*", std::nullopt, memory_v3::CorruptReason::NoTableRow},
    {"lineage", {}, SqlConstraintKind::CompositeUnique, memory_v3::VerdictKind::OrdinalKeyTaken},
    {"lineage", {}, SqlConstraintKind::RowPresent, record_v3::RecordV3ErrorCode::MissingReference},
    {"lineage", {}, SqlConstraintKind::ForeignKey, memory_v3::CorruptReason::OwnerMismatch},
    {"lineage", "*", std::nullopt, memory_v3::CorruptReason::NoTableRow},
    {"run", {}, SqlConstraintKind::CompositeUnique, memory_v3::VerdictKind::OrdinalKeyTaken},
    {"run", "lineage_ordinal", std::nullopt, memory_v3::CorruptReason::RunLineageColumn},
    {"run", {}, SqlConstraintKind::RowPresent, memory_v3::CorruptReason::ChildColumn},
    {"run", {}, SqlConstraintKind::ForeignKey, memory_v3::CorruptReason::OwnerMismatch},
    {"run", "*", std::nullopt, memory_v3::CorruptReason::NoTableRow},

    // Run head and stream checks (load_sync, read_v3_run_segment, load_run_lineage_sync, load_child_relation_head_sync)
    {"run_ref", "owner_ordinal", std::nullopt, memory_v3::CorruptReason::NoTableRow},
    {"run_ref", "run_ordinal", std::nullopt, memory_v3::CorruptReason::NoTableRow},
    {"run_ref", "sequence", std::nullopt, memory_v3::CorruptReason::JournalSequence},
    {"run_ref", "fence", std::nullopt, memory_v3::CorruptReason::RefFence},
    {"run_ref", "head_id", std::nullopt, memory_v3::CorruptReason::RefHeadId},
    {"run_ref", "lease_id", std::nullopt, memory_v3::CorruptReason::LeaseColumns},
    {"run_ref", "lease_segment_sequence", std::nullopt, memory_v3::CorruptReason::LeaseColumns},
    {"run_ref", "latest_command_sequence", std::nullopt, memory_v3::CorruptReason::CommandColumn},
    {"run_ref", "from_v2", std::nullopt, SqliteV3ErrorReason::DualStreamLayout},
    {"run_ref", "*", std::nullopt, memory_v3::CorruptReason::BeyondRef},

    {"lineage_ref", "owner_ordinal", std::nullopt, memory_v3::CorruptReason::NoTableRow},
    {"lineage_ref", "lineage_ordinal", std::nullopt, memory_v3::CorruptReason::NoTableRow},
    {"lineage_ref", {}, SqlConstraintKind::RowPresent, memory_v3::CorruptReason::NoTableRow},
    {"lineage_ref", "head_id", std::nullopt, memory_v3::CorruptReason::RefHeadId},
    {"lineage_ref", "from_v2", std::nullopt, SqliteV3ErrorReason::DualStreamLayout},
    {"lineage_ref", "*", std::nullopt, memory_v3::CorruptReason::BeyondRef},

    {"relation_ref", "owner_ordinal", std::nullopt, memory_v3::CorruptReason::NoTableRow},
    {"relation_ref", "parent_run_ordinal", std::nullopt, memory_v3::CorruptReason::BeyondRef},
    {"relation_ref", "sequence", std::nullopt, memory_v3::CorruptReason::RelationEpoch},
    {"relation_ref", "head_id", std::nullopt, memory_v3::CorruptReason::RefHeadId},
    {"relation_ref", "from_v2", std::nullopt, SqliteV3ErrorReason::DualStreamLayout},
    {"relation_ref", "*", std::nullopt, memory_v3::CorruptReason::BeyondRef},

    // Generation index checks inside read_v3_run_segment before reverse index lookup
    {"generation_index", "lineage_segment_sequence", std::nullopt, memory_v3::CorruptReason::GenerationPeer},
    {"generation_index", "*", std::nullopt, memory_v3::CorruptReason::GenerationRow},

    // Relation segment column check before FK/generic segment check
    {"relation_segment", "child_run_ordinal", std::nullopt, memory_v3::CorruptReason::ChildColumn},
    {"lineage_segment", "generation_ordinal", std::nullopt, memory_v3::CorruptReason::GenerationColumn},
    {"run_segment", "child_run_ordinal", std::nullopt, memory_v3::CorruptReason::ChildColumn},

    // Non-head segment checks answered on the restart-frame chain
    {"lineage_segment", {}, SqlConstraintKind::RowPresent, record_v3::RecordV3ErrorCode::MissingReference},
    {"lineage_segment", "lineage_ordinal", SqlConstraintKind::ForeignKey, record_v3::RecordV3ErrorCode::MissingReference},
    {"relation_segment", {}, SqlConstraintKind::RowPresent, record_v3::RecordV3ErrorCode::FrameBroken},
}};

inline TypedReason expected_sql_constraint_reason(std::string_view table,
                                                  std::string_view column,
                                                  SqlConstraintKind kind) {
    for (const SqlReaderOrderRule& rule : kSqlReaderCheckOrder) {
        if (rule.table != table) {
            continue;
        }
        if (rule.kind.has_value() && *rule.kind != kind) {
            continue;
        }
        if (!rule.column.empty() && rule.column != "*" && rule.column != column) {
            continue;
        }
        if (rule.column.empty() && !rule.kind.has_value()) {
            continue;
        }
        return rule.reason;
    }
    if (table == "run_segment" || table == "lineage_segment" || table == "relation_segment") {
        if (kind == SqlConstraintKind::ForeignKey || kind == SqlConstraintKind::RowPresent) {
            return memory_v3::CorruptReason::SegmentNotHeld;
        }
        if (column == "sequence") return memory_v3::CorruptReason::BeyondRef;
        if (column == "generation_ordinal") return memory_v3::CorruptReason::GenerationColumn;
        if (column == "child_run_ordinal") return memory_v3::CorruptReason::ChildColumn;
        if (column == "header") return record_v3::RecordV3ErrorCode::BadHeader;
        if (column == "body") return record_v3::RecordV3ErrorCode::Truncated;
        if (column == "peers") return record_v3::RecordV3ErrorCode::BadPeers;
        return memory_v3::CorruptReason::SegmentNotHeld;
    }
    if (table == "effect_id_index") return memory_v3::CorruptReason::EffectRow;
    if (table == "capsule_index") return memory_v3::CorruptReason::CapsuleRow;
    if (table == "synthesis_head_index") return memory_v3::CorruptReason::SynthesisRow;
    if (table == "child_index") return memory_v3::CorruptReason::ChildRow;
    if (table == "gc_state") return memory_v3::CorruptReason::NoTableRow;
    if (table == "segment_edge") return memory_v3::CorruptReason::SegmentNotHeld;
    if (table == "migration_state") return memory_v3::CorruptReason::NoTableRow;
    if (table == "reencoded_stream") return memory_v3::CorruptReason::SegmentNotHeld;
    if (table == "shared_blob" || table == "segment_blob_edge") return memory_v3::CorruptReason::SegmentNotHeld;
    throw std::runtime_error("unknown SQL constraint target: " + std::string(table) + "." + std::string(column));
}

inline TypedReason expected_sql_row_reason(std::string_view table) {
    return expected_sql_constraint_reason(table, {}, SqlConstraintKind::RowPresent);
}

inline TypedReason expected_sql_column_reason(std::string_view table,
                                              std::string_view column,
                                              SqlConstraintKind kind) {
    return expected_sql_constraint_reason(table, column, kind);
}

inline TypedReason expected_sql_table_check_reason(std::string_view table, std::string_view expr) {
    if (table == "run_ref") {
        if (expr.find("lease") != std::string_view::npos) {
            return memory_v3::CorruptReason::LeaseColumns;
        }
        if (expr.find("latest_command_sequence") != std::string_view::npos) {
            return memory_v3::CorruptReason::CommandColumn;
        }
        return memory_v3::CorruptReason::BeyondRef;
    }
    return expected_sql_row_reason(table);
}

inline TypedReason expected_record_field_type_reason(record_v3::FieldKind kind) noexcept {
    switch (kind) {
        case record_v3::FieldKind::Format: return record_v3::RecordV3ErrorCode::UnknownFormat;
        case record_v3::FieldKind::Version: return record_v3::RecordV3ErrorCode::UnknownTable;
        case record_v3::FieldKind::SelfId: return record_v3::RecordV3ErrorCode::IdMismatch;
        case record_v3::FieldKind::Token: return record_v3::RecordV3ErrorCode::BadToken;
        case record_v3::FieldKind::Digest: return record_v3::RecordV3ErrorCode::BadDigest;
        case record_v3::FieldKind::Text: return record_v3::RecordV3ErrorCode::BadUtf8;
        case record_v3::FieldKind::Link: return record_v3::RecordV3ErrorCode::BadReference;
        case record_v3::FieldKind::Bool:
        case record_v3::FieldKind::Json:
        case record_v3::FieldKind::UInt:
        case record_v3::FieldKind::Int:
        case record_v3::FieldKind::Embedded:
        case record_v3::FieldKind::EmbeddedText:
        case record_v3::FieldKind::Struct:
        case record_v3::FieldKind::List:
            return record_v3::RecordV3ErrorCode::TypeMismatch;
    }
    return record_v3::RecordV3ErrorCode::TypeMismatch;
}

inline void append_sql_schema_invariants(std::vector<InvariantEntry>& out) {
#if !defined(NEOGRAPH_SOURCE_DIR)
#error "NEOGRAPH_SOURCE_DIR must be defined for corpus inventory tests"
#endif
    const std::filesystem::path schema_path =
        std::filesystem::path(NEOGRAPH_SOURCE_DIR) / "src" / "program" / "sqlite_v3_schema" / "sqlite_v3_schema.json";
    std::ifstream in(schema_path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot open SQLite v3 schema JSON: " + schema_path.string());
    }
    const json doc = json::parse(in);
    const auto& tables = doc.at("tables");
    if (!tables.is_array() || tables.size() != schema::kTables.size()) {
        throw std::runtime_error("SQLite v3 schema JSON table count disagrees with generated kTables");
    }

    std::set<std::string_view> generated_names;
    for (const auto& td : schema::kTables) {
        generated_names.insert(td.name);
    }

    for (std::size_t ti = 0; ti < tables.size(); ++ti) {
        const json& tbl = tables.at(ti);
        const std::string tname = tbl.at("name").get<std::string>();
        if (generated_names.count(tname) == 0) {
            throw std::runtime_error("SQLite v3 schema JSON table missing from generated kTables: " + tname);
        }
        const bool strict = tbl.at("strict").get<bool>();
        const bool without_rowid = tbl.at("without_rowid").get<bool>();

        {
            SqlConstraintTarget target;
            target.kind = SqlConstraintKind::RowPresent;
            target.table = tname;
            target.strict = strict;
            target.without_rowid = without_rowid;
            out.push_back(InvariantEntry{
                "sql.table." + tname + ".row_present",
                InvariantSource::SqlSchema,
                expected_sql_row_reason(tname),
                std::move(target),
                std::nullopt,
            });
        }

        std::vector<std::string> pk_cols;
        for (const auto& item : tbl.at("primary_key")) {
            pk_cols.push_back(item.get<std::string>());
        }
        {
            SqlConstraintTarget target;
            target.kind = SqlConstraintKind::PrimaryKey;
            target.table = tname;
            target.key_columns = pk_cols;
            target.strict = strict;
            target.without_rowid = without_rowid;
            out.push_back(InvariantEntry{
                "sql.pk." + tname,
                InvariantSource::SqlSchema,
                expected_sql_column_reason(tname, pk_cols.empty() ? std::string_view{} : pk_cols.front(),
                                           SqlConstraintKind::PrimaryKey),
                std::move(target),
                std::nullopt,
            });
        }

        for (const auto& col : tbl.at("columns")) {
            const std::string cname = col.at("name").get<std::string>();
            const std::string ctype = col.at("type").get<std::string>();
            {
                SqlConstraintTarget target;
                target.kind = SqlConstraintKind::ColumnType;
                target.table = tname;
                target.column = cname;
                target.declared_type = ctype;
                target.strict = strict;
                target.without_rowid = without_rowid;
                out.push_back(InvariantEntry{
                    "sql.col_type." + tname + "." + cname,
                    InvariantSource::SqlSchema,
                    expected_sql_column_reason(tname, cname, SqlConstraintKind::ColumnType),
                    std::move(target),
                    std::nullopt,
                });
            }
            if (col.value("not_null", false)) {
                SqlConstraintTarget target;
                target.kind = SqlConstraintKind::ColumnNotNull;
                target.table = tname;
                target.column = cname;
                target.declared_type = ctype;
                target.strict = strict;
                target.without_rowid = without_rowid;
                out.push_back(InvariantEntry{
                    "sql.not_null." + tname + "." + cname,
                    InvariantSource::SqlSchema,
                    expected_sql_column_reason(tname, cname, SqlConstraintKind::ColumnNotNull),
                    std::move(target),
                    std::nullopt,
                });
            }
            if (col.value("unique", false)) {
                SqlConstraintTarget target;
                target.kind = SqlConstraintKind::ColumnUnique;
                target.table = tname;
                target.column = cname;
                target.declared_type = ctype;
                target.key_columns = {cname};
                target.strict = strict;
                target.without_rowid = without_rowid;
                out.push_back(InvariantEntry{
                    "sql.unique_col." + tname + "." + cname,
                    InvariantSource::SqlSchema,
                    expected_sql_column_reason(tname, cname, SqlConstraintKind::ColumnUnique),
                    std::move(target),
                    std::nullopt,
                });
            }
            if (col.contains("check") && col.at("check").is_string()) {
                SqlConstraintTarget target;
                target.kind = SqlConstraintKind::ColumnCheck;
                target.table = tname;
                target.column = cname;
                target.declared_type = ctype;
                target.check_expr = col.at("check").get<std::string>();
                target.strict = strict;
                target.without_rowid = without_rowid;
                out.push_back(InvariantEntry{
                    "sql.col_check." + tname + "." + cname,
                    InvariantSource::SqlSchema,
                    expected_sql_column_reason(tname, cname, SqlConstraintKind::ColumnCheck),
                    std::move(target),
                    std::nullopt,
                });
            }
        }

        const auto& uniques = tbl.at("unique");
        for (std::size_t ui = 0; ui < uniques.size(); ++ui) {
            std::vector<std::string> cols;
            for (const auto& c : uniques.at(ui)) {
                cols.push_back(c.get<std::string>());
            }
            SqlConstraintTarget target;
            target.kind = SqlConstraintKind::CompositeUnique;
            target.table = tname;
            target.key_columns = std::move(cols);
            target.strict = strict;
            target.without_rowid = without_rowid;
            out.push_back(InvariantEntry{
                "sql.unique." + tname + "." + std::to_string(ui),
                InvariantSource::SqlSchema,
                expected_sql_column_reason(tname, {}, SqlConstraintKind::CompositeUnique),
                std::move(target),
                std::nullopt,
            });
        }

        const auto& fks = tbl.at("foreign_keys");
        for (std::size_t fi = 0; fi < fks.size(); ++fi) {
            const auto& fk = fks.at(fi);
            std::vector<std::string> cols;
            std::vector<std::string> rcols;
            for (const auto& c : fk.at("columns")) cols.push_back(c.get<std::string>());
            for (const auto& c : fk.at("ref_columns")) rcols.push_back(c.get<std::string>());
            const std::string ref_table = fk.at("ref_table").get<std::string>();
            const std::string mutated_col = cols.empty() ? std::string{} : cols.back();
            SqlConstraintTarget target;
            target.kind = SqlConstraintKind::ForeignKey;
            target.table = tname;
            target.key_columns = std::move(cols);
            target.ref_table = ref_table;
            target.ref_columns = std::move(rcols);
            target.strict = strict;
            target.without_rowid = without_rowid;
            out.push_back(InvariantEntry{
                "sql.fk." + tname + "." + std::to_string(fi) + "." + ref_table,
                InvariantSource::SqlSchema,
                expected_sql_column_reason(tname, mutated_col, SqlConstraintKind::ForeignKey),
                std::move(target),
                std::nullopt,
            });
        }

        const auto& checks = tbl.at("table_checks");
        for (std::size_t ci = 0; ci < checks.size(); ++ci) {
            const std::string expr = checks.at(ci).get<std::string>();
            SqlConstraintTarget target;
            target.kind = SqlConstraintKind::TableCheck;
            target.table = tname;
            target.check_expr = expr;
            target.strict = strict;
            target.without_rowid = without_rowid;
            out.push_back(InvariantEntry{
                "sql.table_check." + tname + "." + std::to_string(ci),
                InvariantSource::SqlSchema,
                expected_sql_table_check_reason(tname, expr),
                std::move(target),
                std::nullopt,
            });
        }
    }
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wswitch"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(error : 4062)
#endif

inline void append_record_schema_invariants(std::vector<InvariantEntry>& out) {
    const record_v3::SchemaData& data = record_v3::schema_data();

    for (const std::uint32_t ver : data.container_versions) {
        RecordConstraintTarget target;
        target.kind = RecordConstraintKind::ContainerVersion;
        target.storage_schema_version = ver;
        out.push_back(InvariantEntry{
            "record_schema.container_version." + std::to_string(ver),
            InvariantSource::RecordSchema,
            record_v3::RecordV3ErrorCode::UnknownContainerVersion,
            std::nullopt,
            std::move(target),
        });
    }

    {
        RecordConstraintTarget target;
        target.kind = RecordConstraintKind::FieldTableVersion;
        target.storage_schema_version = data.field_table_version;
        out.push_back(InvariantEntry{
            "record_schema.field_table_version." + std::to_string(data.field_table_version),
            InvariantSource::RecordSchema,
            record_v3::RecordV3ErrorCode::UnknownFieldTableVersion,
            std::nullopt,
            std::move(target),
        });
    }

    for (const auto& codec : data.codecs) {
        RecordConstraintTarget target;
        target.kind = RecordConstraintKind::CodecEntry;
        target.format_code = codec.id;
        target.format_name = std::string(codec.name);
        out.push_back(InvariantEntry{
            "record_schema.codec." + std::to_string(codec.id) + "." + std::string(codec.name),
            InvariantSource::RecordSchema,
            record_v3::RecordV3ErrorCode::UnknownCodec,
            std::nullopt,
            std::move(target),
        });
    }

    for (const auto& sk : data.stream_kinds) {
        RecordConstraintTarget target;
        target.kind = RecordConstraintKind::StreamKindEntry;
        target.format_code = sk.code;
        target.format_name = std::string(sk.name);
        out.push_back(InvariantEntry{
            "record_schema.stream_kind." + std::to_string(sk.code) + "." + std::string(sk.name),
            InvariantSource::RecordSchema,
            record_v3::RecordV3ErrorCode::BadReference,
            std::nullopt,
            std::move(target),
        });
    }

    for (const auto& fmt : data.formats) {
        {
            RecordConstraintTarget target;
            target.kind = RecordConstraintKind::FormatOwningStream;
            target.format_code = fmt.code;
            target.format_name = std::string(fmt.format);
            out.push_back(InvariantEntry{
                "record_schema.format." + std::string(fmt.format) + ".owning_stream",
                InvariantSource::RecordSchema,
                record_v3::RecordV3ErrorCode::WrongStream,
                std::nullopt,
                std::move(target),
            });
        }
        if (fmt.own_id) {
            RecordConstraintTarget target;
            target.kind = RecordConstraintKind::FormatOwnId;
            target.format_code = fmt.code;
            target.format_name = std::string(fmt.format);
            out.push_back(InvariantEntry{
                "record_schema.format." + std::string(fmt.format) + ".own_id",
                InvariantSource::RecordSchema,
                record_v3::RecordV3ErrorCode::IdMismatch,
                std::nullopt,
                std::move(target),
            });
        }
    }

    for (const auto& tbl : data.tables) {
        const auto* fmt = record_v3::find_format_code(data, tbl.format_code);
        const std::string fmt_name =
            fmt != nullptr ? std::string(fmt->format) : ("format_" + std::to_string(tbl.format_code));
        {
            RecordConstraintTarget target;
            target.kind = RecordConstraintKind::TableSchemaVersion;
            target.format_code = tbl.format_code;
            target.format_name = fmt_name;
            target.storage_schema_version = tbl.storage_schema_version;
            out.push_back(InvariantEntry{
                "record_schema.table." + fmt_name + ".v" + std::to_string(tbl.storage_schema_version),
                InvariantSource::RecordSchema,
                record_v3::RecordV3ErrorCode::UnknownTable,
                std::nullopt,
                std::move(target),
            });
        }
        for (const auto& field : record_v3::fields_of(data, tbl)) {
            const auto& type = record_v3::type_of(data, field);
            {
                RecordConstraintTarget target;
                target.kind = RecordConstraintKind::FieldPresence;
                target.format_code = tbl.format_code;
                target.format_name = fmt_name;
                target.storage_schema_version = tbl.storage_schema_version;
                target.field_name = std::string(field.name);
                target.field_kind = type.kind;
                target.presence = field.presence;
                out.push_back(InvariantEntry{
                    "record_schema.field." + fmt_name + ".v" + std::to_string(tbl.storage_schema_version) + "." +
                        std::string(field.name) + ".presence",
                    InvariantSource::RecordSchema,
                    record_v3::RecordV3ErrorCode::PresenceMismatch,
                    std::nullopt,
                    std::move(target),
                });
            }
            {
                RecordConstraintTarget target;
                target.kind = RecordConstraintKind::FieldType;
                target.format_code = tbl.format_code;
                target.format_name = fmt_name;
                target.storage_schema_version = tbl.storage_schema_version;
                target.field_name = std::string(field.name);
                target.field_kind = type.kind;
                target.presence = field.presence;
                out.push_back(InvariantEntry{
                    "record_schema.field." + fmt_name + ".v" + std::to_string(tbl.storage_schema_version) + "." +
                        std::string(field.name) + ".type",
                    InvariantSource::RecordSchema,
                    expected_record_field_type_reason(type.kind),
                    std::nullopt,
                    std::move(target),
                });
            }
            if (field.requires_field != record_v3::kNoIndex) {
                RecordConstraintTarget target;
                target.kind = RecordConstraintKind::FieldRequires;
                target.format_code = tbl.format_code;
                target.format_name = fmt_name;
                target.storage_schema_version = tbl.storage_schema_version;
                target.field_name = std::string(field.name);
                target.field_kind = type.kind;
                target.presence = field.presence;
                out.push_back(InvariantEntry{
                    "record_schema.field." + fmt_name + ".v" + std::to_string(tbl.storage_schema_version) + "." +
                        std::string(field.name) + ".requires",
                    InvariantSource::RecordSchema,
                    record_v3::RecordV3ErrorCode::PresenceMismatch,
                    std::nullopt,
                    std::move(target),
                });
            }
            if (!record_v3::targets_of(data, type).empty()) {
                RecordConstraintTarget target;
                target.kind = RecordConstraintKind::FieldTargets;
                target.format_code = tbl.format_code;
                target.format_name = fmt_name;
                target.storage_schema_version = tbl.storage_schema_version;
                target.field_name = std::string(field.name);
                target.field_kind = type.kind;
                target.presence = field.presence;
                out.push_back(InvariantEntry{
                    "record_schema.field." + fmt_name + ".v" + std::to_string(tbl.storage_schema_version) + "." +
                        std::string(field.name) + ".targets",
                    InvariantSource::RecordSchema,
                    record_v3::RecordV3ErrorCode::WrongTargetFormat,
                    std::nullopt,
                    std::move(target),
                });
            }
        }
    }

    for (const record_v3::RecordV3ErrorCode code : kAllRecordV3ErrorCodes) {
        switch (code) {
            case record_v3::RecordV3ErrorCode::Truncated:
            case record_v3::RecordV3ErrorCode::NonMinimalHead:
            case record_v3::RecordV3ErrorCode::IndefiniteLength:
            case record_v3::RecordV3ErrorCode::ReservedAdditionalInfo:
            case record_v3::RecordV3ErrorCode::UnsupportedSimpleValue:
            case record_v3::RecordV3ErrorCode::UnsupportedTag:
            case record_v3::RecordV3ErrorCode::WrongMajorType:
            case record_v3::RecordV3ErrorCode::IntegerOutOfRange:
            case record_v3::RecordV3ErrorCode::DepthExceeded:
            case record_v3::RecordV3ErrorCode::TrailingBytes:
            case record_v3::RecordV3ErrorCode::BadHeader:
            case record_v3::RecordV3ErrorCode::UnknownProfile:
            case record_v3::RecordV3ErrorCode::UnknownContainerVersion:
            case record_v3::RecordV3ErrorCode::UnknownCodec:
            case record_v3::RecordV3ErrorCode::CodecUnavailable:
            case record_v3::RecordV3ErrorCode::BadProfile:
            case record_v3::RecordV3ErrorCode::BodyTooLarge:
            case record_v3::RecordV3ErrorCode::BodyLengthMismatch:
            case record_v3::RecordV3ErrorCode::EntryCountMismatch:
            case record_v3::RecordV3ErrorCode::BadEntry:
            case record_v3::RecordV3ErrorCode::BadOwnId:
            case record_v3::RecordV3ErrorCode::BadFramePosition:
            case record_v3::RecordV3ErrorCode::FrameBroken:
            case record_v3::RecordV3ErrorCode::BadRecordText:
            case record_v3::RecordV3ErrorCode::NotCanonical:
            case record_v3::RecordV3ErrorCode::UnknownFormat:
            case record_v3::RecordV3ErrorCode::UnknownTable:
            case record_v3::RecordV3ErrorCode::WrongStream:
            case record_v3::RecordV3ErrorCode::UndeclaredMember:
            case record_v3::RecordV3ErrorCode::PresenceMismatch:
            case record_v3::RecordV3ErrorCode::TypeMismatch:
            case record_v3::RecordV3ErrorCode::BadToken:
            case record_v3::RecordV3ErrorCode::BadDigest:
            case record_v3::RecordV3ErrorCode::BadUtf8:
            case record_v3::RecordV3ErrorCode::UnsortedMapKeys:
            case record_v3::RecordV3ErrorCode::UnsupportedFloat:
            case record_v3::RecordV3ErrorCode::TupleLengthMismatch:
            case record_v3::RecordV3ErrorCode::WrongTargetFormat:
            case record_v3::RecordV3ErrorCode::MissingReference:
            case record_v3::RecordV3ErrorCode::AmbiguousReference:
            case record_v3::RecordV3ErrorCode::ReferenceMismatch:
            case record_v3::RecordV3ErrorCode::ReferenceCycle:
            case record_v3::RecordV3ErrorCode::DuplicateEntry:
            case record_v3::RecordV3ErrorCode::BadScope:
            case record_v3::RecordV3ErrorCode::BadReference:
            case record_v3::RecordV3ErrorCode::IdMismatch:
            case record_v3::RecordV3ErrorCode::CorruptBody:
            case record_v3::RecordV3ErrorCode::AllocationFailed:
            case record_v3::RecordV3ErrorCode::UnknownFieldTableVersion:
            case record_v3::RecordV3ErrorCode::NoSegmentForStream:
            case record_v3::RecordV3ErrorCode::BadPeers:
            case record_v3::RecordV3ErrorCode::UnusedPeer: {
                RecordConstraintTarget target;
                target.kind = RecordConstraintKind::ErrorCodeRule;
                target.format_name = std::string(enum_name(code));
                TypedReason expected = code;
                if (code == record_v3::RecordV3ErrorCode::UnknownContainerVersion ||
                    code == record_v3::RecordV3ErrorCode::UnknownCodec ||
                    code == record_v3::RecordV3ErrorCode::UnknownFieldTableVersion) {
                    expected = SqliteV3ErrorReason::CodecProfileMismatch;
                }
                out.push_back(InvariantEntry{
                    "record_error." + std::string(enum_name(code)),
                    InvariantSource::RecordSchema,
                    expected,
                    std::nullopt,
                    std::move(target),
                });
                break;
            }
        }
    }
}

inline void append_verdict_kind_invariants(std::vector<InvariantEntry>& out) {
    for (const memory_v3::VerdictKind kind : kAllVerdictKinds) {
        switch (kind) {
            case memory_v3::VerdictKind::Ok:
                continue;
            case memory_v3::VerdictKind::RefMismatch:
            case memory_v3::VerdictKind::OrdinalKeyTaken:
            case memory_v3::VerdictKind::OrdinalCounterMoved:
            case memory_v3::VerdictKind::RunLineageOrdinalSet:
            case memory_v3::VerdictKind::UnknownOrdinal:
            case memory_v3::VerdictKind::OwnerMismatch:
            case memory_v3::VerdictKind::SegmentKeyTaken:
            case memory_v3::VerdictKind::NotDense:
            case memory_v3::VerdictKind::AppendRefMismatch:
            case memory_v3::VerdictKind::UniqueKeyTaken:
            case memory_v3::VerdictKind::DanglingIndexRow:
            case memory_v3::VerdictKind::BadPeer:
            case memory_v3::VerdictKind::BadRefColumns:
            case memory_v3::VerdictKind::ConflictingRefExpectation:
            case memory_v3::VerdictKind::TargetCollected:
            case memory_v3::VerdictKind::RetryableConflict:
                out.push_back(InvariantEntry{
                    "verdict." + std::string(enum_name(kind)),
                    InvariantSource::StageVerdictKind,
                    kind,
                    std::nullopt,
                    std::nullopt,
                });
                break;
        }
    }
}

inline void append_corrupt_reason_invariants(std::vector<InvariantEntry>& out) {
    for (const memory_v3::CorruptReason reason : kAllCorruptReasons) {
        switch (reason) {
            case memory_v3::CorruptReason::SegmentNotHeld:
            case memory_v3::CorruptReason::UnknownFormat:
            case memory_v3::CorruptReason::DuplicateEntry:
            case memory_v3::CorruptReason::MissingEntry:
            case memory_v3::CorruptReason::BeyondRef:
            case memory_v3::CorruptReason::NoTableRow:
            case memory_v3::CorruptReason::JournalSequence:
            case memory_v3::CorruptReason::JournalHead:
            case memory_v3::CorruptReason::OwnerMismatch:
            case memory_v3::CorruptReason::SubjectMismatch:
            case memory_v3::CorruptReason::RefHeadId:
            case memory_v3::CorruptReason::RefFence:
            case memory_v3::CorruptReason::LeaseColumns:
            case memory_v3::CorruptReason::CommandColumn:
            case memory_v3::CorruptReason::EffectRow:
            case memory_v3::CorruptReason::SynthesisRow:
            case memory_v3::CorruptReason::CapsuleRow:
            case memory_v3::CorruptReason::RunLineageColumn:
            case memory_v3::CorruptReason::GenerationRow:
            case memory_v3::CorruptReason::GenerationPeer:
            case memory_v3::CorruptReason::GenerationColumn:
            case memory_v3::CorruptReason::GenerationRecord:
            case memory_v3::CorruptReason::RelationEpoch:
            case memory_v3::CorruptReason::ChildColumn:
            case memory_v3::CorruptReason::ChildRow:
            case memory_v3::CorruptReason::RowParent:
            case memory_v3::CorruptReason::JournalChain:
            case memory_v3::CorruptReason::FenceDecreased:
            case memory_v3::CorruptReason::TakeoverLineage:
            case memory_v3::CorruptReason::IndexRowRecord:
            case memory_v3::CorruptReason::PeerSubject: {
                TypedReason expected = reason;
                if (reason == memory_v3::CorruptReason::UnknownFormat) {
                    expected = record_v3::RecordV3ErrorCode::UnknownFormat;
                }
                out.push_back(InvariantEntry{
                    "corrupt." + std::string(enum_name(reason)),
                    InvariantSource::ReaderCorruptReason,
                    expected,
                    std::nullopt,
                    std::nullopt,
                });
                break;
            }
        }
    }
}

inline void append_sqlite_error_invariants(std::vector<InvariantEntry>& out) {
    for (const SqliteV3ErrorReason reason : kAllSqliteV3ErrorReasons) {
        switch (reason) {
            case SqliteV3ErrorReason::InvalidWriteFormat:
            case SqliteV3ErrorReason::ForeignKeysOff:
            case SqliteV3ErrorReason::UnknownFormatVersion:
            case SqliteV3ErrorReason::UnknownMetadataVersion:
            case SqliteV3ErrorReason::CorruptStoreHeader:
            case SqliteV3ErrorReason::CodecProfileMismatch:
            case SqliteV3ErrorReason::DualStreamLayout:
            case SqliteV3ErrorReason::V3StreamUnderWriteFormat2:
            case SqliteV3ErrorReason::StageRefused:
            case SqliteV3ErrorReason::IntegerOutOfRange:
            case SqliteV3ErrorReason::BindLengthExceeded:
            case SqliteV3ErrorReason::UncapturedSnapshotStream:
            case SqliteV3ErrorReason::TransactionAlreadyActive:
            case SqliteV3ErrorReason::TransactionNotActive:
            case SqliteV3ErrorReason::DataVersionUnavailable:
            case SqliteV3ErrorReason::ReentrantStoreCall:
                out.push_back(InvariantEntry{
                    "sqlite_error." + std::string(enum_name(reason)),
                    InvariantSource::StoreSqliteV3ErrorReason,
                    reason,
                    std::nullopt,
                    std::nullopt,
                });
                break;
        }
    }
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace detail_inventory

/// Complete deterministic table of v3 SQLite store and record invariants derived from declared sources.
inline const std::vector<InvariantEntry>& corpus_inventory() {
    static const std::vector<InvariantEntry> kInventory = [] {
        std::vector<InvariantEntry> entries;
        detail_inventory::append_sql_schema_invariants(entries);
        detail_inventory::append_record_schema_invariants(entries);
        detail_inventory::append_verdict_kind_invariants(entries);
        detail_inventory::append_corrupt_reason_invariants(entries);
        detail_inventory::append_sqlite_error_invariants(entries);
        return entries;
    }();
    return kInventory;
}

}  // namespace neograph::program::detail::sqlite_v3::corpus
