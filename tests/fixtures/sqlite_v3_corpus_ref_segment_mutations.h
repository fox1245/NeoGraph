#pragma once

#include "sqlite_v3_corpus_sql_mutations.h"

#include "record_v3_cbor.h"
#include "record_v3_peers.h"
#include "record_v3_tuple.h"
#include "record_v3_typed.h"

#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3::corpus {

/// Descriptor of one targeted corpus test case mapped to a declared invariant or coupled fault.
struct CorpusCaseDescriptor {
    std::string           case_id;
    std::string           operator_name;
    TypedReason           expected_reason;
    const InvariantEntry* inventory_entry = nullptr;
};

/// Result of applying an operator that may modify one or more related database rows and columns.
struct AppliedCorpusMutation {
    std::vector<MutationRecord>    records;
    PoisonProbeHook                poison_hook;
    std::optional<DatabaseRefusal> refused_by_db;
};

namespace detail_ref_seg {

using detail_sql_mut::RawRwDb;
using detail_sql_mut::StmtHandle;
using detail_sql_mut::SqlValue;
using detail_sql_mut::bind_sql_value;
using detail_sql_mut::describe_sql_value;
using detail_sql_mut::exec_sql;
using detail_sql_mut::hex_encode;
using detail_sql_mut::quote_ident;
using detail_sql_mut::read_sql_value;

inline const InvariantEntry& require_inventory_entry(std::string_view id) {
    for (const auto& entry : corpus_inventory()) {
        if (entry.id == id) {
            return entry;
        }
    }
    throw std::runtime_error("missing corpus inventory entry: " + std::string(id));
}

inline std::string sha256_identity_from_label(std::string_view label) {
    return record_v3::own_id_text(SqliteStoreShadowAccess::sha256_bytes(label));
}

inline SqlValue query_scalar(sqlite3* db, std::string_view sql, std::initializer_list<SqlValue> args = {}) {
    StmtHandle stmt(db, sql);
    int        idx = 1;
    for (const auto& arg : args) {
        bind_sql_value(db, stmt.get(), idx++, arg);
    }
    if (!stmt.step_row()) {
        throw std::runtime_error("query_scalar returned no row for SQL: " + std::string(sql));
    }
    return read_sql_value(stmt.get(), 0);
}

inline std::vector<SqlValue> query_row_values(sqlite3*                        db,
                                              std::string_view                sql,
                                              int                             col_count,
                                              std::initializer_list<SqlValue> args = {}) {
    StmtHandle stmt(db, sql);
    int        idx = 1;
    for (const auto& arg : args) {
        bind_sql_value(db, stmt.get(), idx++, arg);
    }
    if (!stmt.step_row()) {
        throw std::runtime_error("query_row_values returned no row for SQL: " + std::string(sql));
    }
    std::vector<SqlValue> out;
    out.reserve(static_cast<std::size_t>(col_count));
    for (int c = 0; c < col_count; ++c) {
        out.push_back(read_sql_value(stmt.get(), c));
    }
    return out;
}

inline void exec_bound(sqlite3* db, std::string_view sql, std::initializer_list<SqlValue> args = {}) {
    StmtHandle stmt(db, sql);
    int        idx = 1;
    for (const auto& arg : args) {
        bind_sql_value(db, stmt.get(), idx++, arg);
    }
    stmt.step_done();
}

inline std::uint64_t find_owner_ord(sqlite3* db, std::string_view owner_scope) {
    return static_cast<std::uint64_t>(
        query_scalar(db, "SELECT ordinal FROM owner WHERE owner_scope = ?;",
                     {SqlValue::text_val(std::string(owner_scope))})
            .i64);
}

inline std::uint64_t find_run_ord(sqlite3* db, std::uint64_t owner_ord, std::string_view run_id) {
    return static_cast<std::uint64_t>(
        query_scalar(db, "SELECT ordinal FROM run WHERE owner_ordinal = ? AND run_id = ?;",
                     {SqlValue::int_val(static_cast<std::int64_t>(owner_ord)),
                      SqlValue::text_val(std::string(run_id))})
            .i64);
}

inline std::uint64_t find_lineage_ord(sqlite3* db, std::uint64_t owner_ord, std::string_view lineage_id) {
    return static_cast<std::uint64_t>(
        query_scalar(db, "SELECT ordinal FROM lineage WHERE owner_ordinal = ? AND lineage_id = ?;",
                     {SqlValue::int_val(static_cast<std::int64_t>(owner_ord)),
                      SqlValue::text_val(std::string(lineage_id))})
            .i64);
}

inline std::string find_capsule_run_id(sqlite3* db, std::string& owner_out) {
    const auto row = query_row_values(
        db,
        "SELECT o.owner_scope, r.run_id FROM capsule_index c "
        "JOIN owner o ON o.ordinal = c.owner_ordinal "
        "JOIN run r ON r.ordinal = c.run_ordinal ORDER BY c.run_ordinal LIMIT 1;",
        2);
    owner_out = row[0].bytes;
    return row[1].bytes;
}

inline std::string find_synthesis_run_id(sqlite3* db, std::string& owner_out) {
    const auto row = query_row_values(
        db,
        "SELECT o.owner_scope, r.run_id FROM synthesis_head_index s "
        "JOIN owner o ON o.ordinal = s.owner_ordinal "
        "JOIN run r ON r.ordinal = s.run_ordinal ORDER BY s.run_ordinal LIMIT 1;",
        2);
    owner_out = row[0].bytes;
    return row[1].bytes;
}

inline std::string find_effect_run_id(sqlite3* db, std::string& owner_out) {
    const auto row = query_row_values(
        db,
        "SELECT o.owner_scope, r.run_id FROM effect_id_index e "
        "JOIN owner o ON o.ordinal = e.owner_ordinal "
        "JOIN run r ON r.ordinal = e.run_ordinal ORDER BY e.run_ordinal LIMIT 1;",
        2);
    owner_out = row[0].bytes;
    return row[1].bytes;
}

inline record_v3::Segment read_segment_row_blobs(sqlite3*                        db,
                                                 std::string_view                table,
                                                 std::string_view                where_sql,
                                                 std::initializer_list<SqlValue> args,
                                                 std::optional<std::string>*     peers_out = nullptr) {
    const auto row = query_row_values(
        db, "SELECT header, body, peers FROM " + quote_ident(table) + " WHERE " + std::string(where_sql) + ";", 3,
        args);
    if (peers_out != nullptr) {
        if (row[2].type == SQLITE_NULL) {
            peers_out->reset();
        } else {
            *peers_out = row[2].bytes;
        }
    }
    return record_v3::Segment{row[0].bytes, row[1].bytes};
}

inline void update_segment_blobs_recorded(sqlite3*                                   db,
                                          std::string_view                           table,
                                          std::string_view                           key_label,
                                          std::string_view                           where_sql,
                                          std::initializer_list<SqlValue>            where_args,
                                          const std::optional<std::string>&          new_header,
                                          const std::optional<std::string>&          new_body,
                                          bool                                       update_peers,
                                          const std::optional<std::string>&          new_peers,
                                          std::vector<MutationRecord>&               out_records) {
    const auto old_row = query_row_values(
        db, "SELECT header, body, peers FROM " + quote_ident(table) + " WHERE " + std::string(where_sql) + ";", 3,
        where_args);

    auto bind_where = [&](StmtHandle& stmt, int start_idx) {
        int i = start_idx;
        for (const auto& a : where_args) {
            bind_sql_value(db, stmt.get(), i++, a);
        }
    };

    if (new_header.has_value()) {
        const SqlValue nv = SqlValue::blob_val(*new_header);
        if (!(old_row[0] == nv)) {
            StmtHandle up(
                db, "UPDATE " + quote_ident(table) + " SET header = ? WHERE " + std::string(where_sql) + ";");
            bind_sql_value(db, up.get(), 1, nv);
            bind_where(up, 2);
            up.step_done();
            out_records.push_back(MutationRecord{
                std::string(table), std::string(key_label), "header", describe_sql_value(old_row[0]),
                describe_sql_value(nv)});
        }
    }
    if (new_body.has_value()) {
        const SqlValue nv = SqlValue::blob_val(*new_body);
        if (!(old_row[1] == nv)) {
            StmtHandle up(
                db, "UPDATE " + quote_ident(table) + " SET body = ? WHERE " + std::string(where_sql) + ";");
            bind_sql_value(db, up.get(), 1, nv);
            bind_where(up, 2);
            up.step_done();
            out_records.push_back(MutationRecord{
                std::string(table), std::string(key_label), "body", describe_sql_value(old_row[1]),
                describe_sql_value(nv)});
        }
    }
    if (update_peers) {
        const SqlValue nv = new_peers.has_value() ? SqlValue::blob_val(*new_peers) : SqlValue::null_val();
        if (!(old_row[2] == nv)) {
            StmtHandle up(
                db, "UPDATE " + quote_ident(table) + " SET peers = ? WHERE " + std::string(where_sql) + ";");
            bind_sql_value(db, up.get(), 1, nv);
            bind_where(up, 2);
            up.step_done();
            out_records.push_back(MutationRecord{
                std::string(table), std::string(key_label), "peers", describe_sql_value(old_row[2]),
                describe_sql_value(nv)});
        }
    }
}

inline void update_scalar_col_recorded(sqlite3*                        db,
                                       std::string_view                table,
                                       std::string_view                key_label,
                                       std::string_view                column,
                                       const SqlValue&                 new_val,
                                       std::string_view                where_sql,
                                       std::initializer_list<SqlValue> where_args,
                                       std::vector<MutationRecord>&    out_records) {
    const SqlValue old_val = query_scalar(
        db, "SELECT " + quote_ident(column) + " FROM " + quote_ident(table) + " WHERE " + std::string(where_sql) + ";",
        where_args);
    out_records.push_back(MutationRecord{
        std::string(table), std::string(key_label), std::string(column), describe_sql_value(old_val),
        describe_sql_value(new_val)});
    StmtHandle up(
        db, "UPDATE " + quote_ident(table) + " SET " + quote_ident(column) + " = ? WHERE " +
                std::string(where_sql) + ";");
    bind_sql_value(db, up.get(), 1, new_val);
    int idx = 2;
    for (const auto& a : where_args) {
        bind_sql_value(db, up.get(), idx++, a);
    }
    up.step_done();
}

inline void delete_rows_recorded(sqlite3*                        db,
                                 std::string_view                table,
                                 std::string_view                key_col,
                                 std::string_view                where_sql,
                                 std::initializer_list<SqlValue> where_args,
                                 std::vector<MutationRecord>&    out_records) {
    const std::string count_sql =
        "SELECT COUNT(*) FROM " + quote_ident(table) + " WHERE " + std::string(where_sql) + ";";
    const std::int64_t cnt = query_scalar(db, count_sql, where_args).i64;
    if (cnt <= 0) {
        throw std::runtime_error("delete_rows_recorded matched 0 rows on " + std::string(table));
    }
    exec_bound(db, "DELETE FROM " + quote_ident(table) + " WHERE " + std::string(where_sql) + ";", where_args);
    out_records.push_back(MutationRecord{
        std::string(table), std::string(where_sql), std::string(key_col),
        "rows:" + std::to_string(cnt), "deleted:0"});
}

inline PoisonProbeHook make_segment_header_poison(std::string_view table,
                                                  std::string_view where_sql,
                                                  std::vector<SqlValue> args) {
    PoisonProbeHook hook;
    hook.table        = std::string(table);
    hook.apply_poison = [t = std::string(table), w = std::string(where_sql), a = std::move(args)](
                            const std::filesystem::path& db_path) {
        RawRwDb    rw(db_path);
        StmtHandle stmt(rw.get(), "UPDATE " + quote_ident(t) + " SET header = ? WHERE " + w + ";");
        bind_sql_value(rw.get(), stmt.get(), 1, SqlValue::blob_val(std::string("\x84", 1)));
        int idx = 2;
        for (const auto& arg : a) {
            bind_sql_value(rw.get(), stmt.get(), idx++, arg);
        }
        stmt.step_done();
    };
    return hook;
}

inline PoisonProbeHook make_ref_head_poison(std::string_view table,
                                            std::string_view where_sql,
                                            std::vector<SqlValue> args) {
    PoisonProbeHook hook;
    hook.table        = std::string(table);
    hook.apply_poison = [t = std::string(table), w = std::string(where_sql), a = std::move(args)](
                            const std::filesystem::path& db_path) {
        RawRwDb    rw(db_path);
        StmtHandle stmt(rw.get(), "UPDATE " + quote_ident(t) + " SET head_id = ? WHERE " + w + ";");
        bind_sql_value(rw.get(), stmt.get(), 1, SqlValue::text_val("corpus-poisoned-head"));
        int idx = 2;
        for (const auto& arg : a) {
            bind_sql_value(rw.get(), stmt.get(), idx++, arg);
        }
        stmt.step_done();
    };
    return hook;
}

inline record_v3::Segment encode_raw_segment_bypass(const record_v3::SegmentHeader&          base_hdr,
                                                    const std::vector<record_v3::SegmentEntry>& entries) {
    std::string body;
    for (const auto& entry : entries) {
        record_v3::cbor_append_array_head(body, 4);
        record_v3::cbor_append_uint(body, entry.format_code);
        record_v3::cbor_append_uint(body, entry.storage_schema_version);
        if (entry.own_id.has_value()) {
            record_v3::cbor_append_bytes(body, *entry.own_id);
        } else {
            record_v3::cbor_append_null(body);
        }
        body.append(entry.tuple);
    }
    record_v3::SegmentHeader next_hdr = base_hdr;
    next_hdr.entry_count              = entries.size();
    next_hdr.body_length              = body.size();
    return record_v3::Segment{record_v3::encode_segment_header(next_hdr), std::move(body)};
}

inline std::size_t find_non_envelope_slot(const record_v3::SchemaData& data,
                                          std::uint32_t                format_code,
                                          std::uint32_t                version,
                                          std::string_view             field_name) {
    const auto* table = record_v3::find_table(data, format_code, version);
    if (table == nullptr) {
        throw std::runtime_error("missing FieldTable for format=" + std::to_string(format_code) +
                                 " version=" + std::to_string(version));
    }
    std::size_t slot = 0;
    for (const auto& fld : record_v3::fields_of(data, *table)) {
        const auto k = record_v3::type_of(data, fld).kind;
        if (k == record_v3::FieldKind::Format || k == record_v3::FieldKind::Version ||
            k == record_v3::FieldKind::SelfId) {
            continue;
        }
        if (fld.name == field_name) {
            return slot;
        }
        ++slot;
    }
    throw std::runtime_error("missing non-envelope field: " + std::string(field_name));
}

inline std::string replace_tuple_slot(std::string_view tuple_bytes,
                                      std::size_t      slot,
                                      std::string_view replacement_cbor_item,
                                      std::size_t      max_depth) {
    record_v3::CborReader    reader(tuple_bytes);
    const std::uint64_t      count = reader.read_array();
    std::vector<std::string> items;
    items.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        items.emplace_back(reader.read_item(max_depth));
    }
    if (slot >= items.size()) {
        throw std::runtime_error("tuple slot out of range");
    }
    items[slot] = std::string(replacement_cbor_item);
    std::string out;
    record_v3::cbor_append_array_head(out, items.size());
    for (const auto& item : items) {
        out.append(item);
    }
    return out;
}

inline std::size_t find_entry_index_by_format(const std::vector<record_v3::SegmentEntry>& entries,
                                              std::string_view                          format_name) {
    const auto* fmt = record_v3::find_format(format_name);
    if (fmt == nullptr) {
        throw std::runtime_error("unknown format name: " + std::string(format_name));
    }
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].format_code == fmt->code) {
            return i;
        }
    }
    throw std::runtime_error("segment contains no entry of format " + std::string(format_name));
}

inline record_v3::Segment encode_standalone_record(const SqliteV3Codec&    codec,
                                                   record_v3::StreamKind   kind,
                                                   std::uint64_t           profile_id,
                                                   std::uint64_t           index_in_frame,
                                                   const std::string&      canonical_text,
                                                   bool                    as_tree = false) {
    record_v3::StreamScope scope;
    scope.kind     = kind;
    scope.sequence = 1;
    record_v3::TransactionEncoder encoder(record_v3::RecordLimits{codec.rules().max_depth});
    const std::size_t             seg = encoder.add_segment(std::move(scope));
    if (as_tree) {
        (void)encoder.add_record_tree(
            seg, canonical_text, [seg](record_v3::StreamKind) -> std::optional<std::size_t> { return seg; });
    } else {
        (void)encoder.add_record(seg, canonical_text);
    }
    const auto all = encoder.finish();
    return record_v3::encode_segment(profile_id, index_in_frame, all.at(seg), codec.profiles(), codec.rules());
}

inline record_v3::StreamScope scope_for_existing_segment(sqlite3*                        db,
                                                         const SqliteV3Codec&            codec,
                                                         record_v3::StreamKind           kind,
                                                         std::uint64_t                   subject_ord,
                                                         std::uint64_t                   target_seq) {
    const SqliteLayoutSource source(db);
    auto                     point_src = source.open_point_read_source(record_v3::SegmentKey{kind, subject_ord, target_seq});
    return record_v3::build_scope(codec.read_env(), *point_src, record_v3::SegmentKey{kind, subject_ord, target_seq});
}

inline record_v3::Segment encode_takeover_style_run_segment(sqlite3*                             db,
                                                            const SqliteV3Codec&                 codec,
                                                            std::uint64_t                        run_ord,
                                                            std::uint64_t                        target_seq,
                                                            std::uint64_t                        profile_id,
                                                            std::uint64_t                        index_in_frame,
                                                            const ProgramRunRecord&              run_rec,
                                                            const ProgramJournalRecord&          journal_rec,
                                                            const std::vector<record_v3::SegmentEntry>& extra_entries = {}) {
    record_v3::StreamScope scope;
    if (target_seq == 1) {
        scope.kind     = record_v3::StreamKind::Run;
        scope.sequence = 1;
    } else {
        scope = scope_for_existing_segment(db, codec, record_v3::StreamKind::Run, run_ord, target_seq);
    }
    record_v3::TransactionEncoder encoder(record_v3::RecordLimits{codec.rules().max_depth});
    const std::size_t             seg = encoder.add_segment(std::move(scope));
    (void)encoder.add_record_tree(
        seg, run_rec.serialize_canonical(), [seg](record_v3::StreamKind s) -> std::optional<std::size_t> {
            return s == record_v3::StreamKind::Run ? std::optional<std::size_t>(seg) : std::nullopt;
        });
    (void)encoder.add_record(seg, journal_rec.serialize_canonical());
    auto encoded_entries = encoder.finish().at(seg);
    for (const auto& extra : extra_entries) {
        encoded_entries.push_back(extra);
    }
    return record_v3::encode_segment(profile_id, index_in_frame, encoded_entries, codec.profiles(), codec.rules());
}

inline void add_inv_case(std::vector<CorpusCaseDescriptor>& out, std::string_view inv_id, std::string_view op_name) {
    const auto& inv = require_inventory_entry(inv_id);
    out.push_back(CorpusCaseDescriptor{std::string(inv_id), std::string(op_name), inv.expected_reason, &inv});
}

inline void add_case_from_inv(std::vector<CorpusCaseDescriptor>& out,
                              std::string_view                   case_id,
                              std::string_view                   op_name,
                              std::string_view                   inv_id) {
    const auto& inv = require_inventory_entry(inv_id);
    out.push_back(CorpusCaseDescriptor{std::string(case_id), std::string(op_name), inv.expected_reason, &inv});
}

}  // namespace detail_ref_seg

/// Deterministic list of ref, segment, index-row, container, and store-layout single-invariant cases.
inline const std::vector<CorpusCaseDescriptor>& ref_segment_index_cases() {
    static const std::vector<CorpusCaseDescriptor> kCases = [] {
        std::vector<CorpusCaseDescriptor> out;
        // ReaderCorruptReason cases (31)
        detail_ref_seg::add_inv_case(out, "corrupt.SegmentNotHeld", "advance_run_ref_past_segments");
        detail_ref_seg::add_inv_case(out, "corrupt.UnknownFormat", "set_lineage_entry_unknown_format");
        detail_ref_seg::add_inv_case(out, "corrupt.DuplicateEntry", "append_duplicate_lease_entry");
        detail_ref_seg::add_inv_case(out, "corrupt.MissingEntry", "clear_lineage_segment_entries");
        detail_ref_seg::add_inv_case(out, "corrupt.BeyondRef", "rewind_run_ref_behind_capsule_segment");
        detail_ref_seg::add_inv_case(out, "corrupt.NoTableRow", "point_run_lineage_to_row_without_ref");
        detail_ref_seg::add_inv_case(out, "corrupt.JournalSequence", "mismatch_segment_journal_sequence");
        detail_ref_seg::add_inv_case(out, "corrupt.JournalHead", "mismatch_run_record_journal_head");
        detail_ref_seg::add_inv_case(out, "corrupt.OwnerMismatch", "mismatch_run_record_owner_scope");
        detail_ref_seg::add_inv_case(out, "corrupt.SubjectMismatch", "mismatch_run_record_run_id");
        detail_ref_seg::add_inv_case(out, "corrupt.RefHeadId", "point_run_ref_head_id_to_earlier_journal");
        detail_ref_seg::add_inv_case(out, "corrupt.RefFence", "increment_run_ref_fence_without_segment");
        detail_ref_seg::add_inv_case(out, "corrupt.LeaseColumns", "point_lease_segment_seq_to_head");
        detail_ref_seg::add_inv_case(out, "corrupt.CommandColumn", "clear_latest_command_sequence");
        detail_ref_seg::add_inv_case(out, "corrupt.EffectRow", "delete_effect_id_index_rows");
        detail_ref_seg::add_inv_case(out, "corrupt.SynthesisRow", "delete_synthesis_head_index_rows");
        detail_ref_seg::add_inv_case(out, "corrupt.CapsuleRow", "delete_capsule_index_rows");
        detail_ref_seg::add_inv_case(out, "corrupt.RunLineageColumn", "clear_run_lineage_ordinal");
        detail_ref_seg::add_inv_case(out, "corrupt.GenerationRow", "delete_generation_index_for_main");
        detail_ref_seg::add_inv_case(out, "corrupt.GenerationPeer", "point_generation_index_to_non_peer_segment");
        detail_ref_seg::add_inv_case(out, "corrupt.GenerationColumn", "increment_lineage_segment_generation_ordinal");
        detail_ref_seg::add_inv_case(out, "corrupt.GenerationRecord", "rewrite_generation_with_peer_lineage_id");
        detail_ref_seg::add_inv_case(out, "corrupt.RelationEpoch", "increment_relation_head_epoch");
        detail_ref_seg::add_inv_case(out, "corrupt.ChildColumn", "clear_relation_segment_child_run_ordinal");
        detail_ref_seg::add_inv_case(out, "corrupt.ChildRow", "delete_child_index_row_for_dispatched_child");
        detail_ref_seg::add_inv_case(out, "corrupt.RowParent", "rewrite_child_relation_row_other_parent");
        detail_ref_seg::add_inv_case(out, "corrupt.JournalChain", "set_second_journal_predecessor_mismatched");
        detail_ref_seg::add_inv_case(out, "corrupt.FenceDecreased", "decrease_fence_across_two_run_segments");
        detail_ref_seg::add_inv_case(out, "corrupt.TakeoverLineage", "write_takeover_without_binding_lineage");
        detail_ref_seg::add_inv_case(out, "corrupt.IndexRowRecord", "point_capsule_index_to_non_capsule_segment");
        detail_ref_seg::add_inv_case(out, "corrupt.PeerSubject", "link_run_to_lineage_peer_with_unknown_lineage_id");

        // StoreSqliteV3ErrorReason layout cases (6)
        detail_ref_seg::add_inv_case(out, "sqlite_error.UnknownFormatVersion", "increment_store_header_format_version");
        detail_ref_seg::add_inv_case(out, "sqlite_error.UnknownMetadataVersion", "increment_store_header_metadata_version");
        detail_ref_seg::add_inv_case(out, "sqlite_error.CorruptStoreHeader", "delete_store_header_row");
        detail_ref_seg::add_inv_case(out, "sqlite_error.CodecProfileMismatch", "create_gap_in_codec_profile_ids");
        detail_ref_seg::add_inv_case(out, "sqlite_error.DualStreamLayout", "insert_v2_run_head_alongside_v3_ref");
        detail_ref_seg::add_inv_case(out, "sqlite_error.StageRefused", "insert_orphan_lease_run_segment_for_stage_refusal");

        // Stage verdict cases reachable from stored SQL rows (3)
        detail_ref_seg::add_inv_case(
            out, "verdict.RunLineageOrdinalSet", "set_lineage_ordinal_on_unstarted_publishing_child");
        detail_ref_seg::add_inv_case(out, "verdict.SegmentKeyTaken", "insert_orphan_run_segment_ahead_of_ref");
        detail_ref_seg::add_inv_case(out, "verdict.UniqueKeyTaken", "insert_held_generation_index_for_unstarted_child");

        // Record container / CBOR / tuple / peers invariants (33)
        detail_ref_seg::add_inv_case(out, "record_error.Truncated", "truncate_segment_header_bytes");
        detail_ref_seg::add_inv_case(out, "record_error.NonMinimalHead", "encode_non_minimal_header_slot");
        detail_ref_seg::add_inv_case(out, "record_error.IndefiniteLength", "encode_indefinite_length_header");
        detail_ref_seg::add_inv_case(out, "record_error.ReservedAdditionalInfo", "encode_reserved_cbor_info_in_header");
        detail_ref_seg::add_inv_case(out, "record_error.UnsupportedSimpleValue", "encode_unsupported_cbor_simple_in_header");
        detail_ref_seg::add_inv_case(out, "record_error.UnsupportedTag", "prepend_cbor_tag_to_header");
        detail_ref_seg::add_inv_case(out, "record_error.WrongMajorType", "replace_tuple_array_with_cbor_uint");
        detail_ref_seg::add_inv_case(out, "record_error.IntegerOutOfRange", "put_negative_int_in_uint_field");
        detail_ref_seg::add_inv_case(out, "record_error.DepthExceeded", "nest_arrays_past_max_depth_in_json_field");
        detail_ref_seg::add_inv_case(out, "record_error.TrailingBytes", "append_trailing_byte_to_segment_header");
        detail_ref_seg::add_inv_case(out, "record_error.BadHeader", "set_header_to_three_element_array");
        detail_ref_seg::add_inv_case(out, "record_error.UnknownProfile", "set_header_profile_id_unknown");
        detail_ref_seg::add_inv_case(out, "record_error.UnknownContainerVersion", "set_profile_container_version_unknown");
        detail_ref_seg::add_inv_case(out, "record_error.UnknownCodec", "set_profile_codec_id_unknown");
        detail_ref_seg::add_inv_case(out, "record_error.UnknownFieldTableVersion", "set_profile_field_table_version_unknown");
        detail_ref_seg::add_inv_case(out, "record_error.BadProfile", "mix_profile_id_inside_open_frame");
        detail_ref_seg::add_inv_case(out, "record_error.BodyTooLarge", "set_header_body_length_above_limit");
        detail_ref_seg::add_inv_case(out, "record_error.BodyLengthMismatch", "increment_header_body_length_without_body");
        detail_ref_seg::add_inv_case(out, "record_error.EntryCountMismatch", "increment_header_entry_count_without_entry");
        detail_ref_seg::add_inv_case(out, "record_error.BadEntry", "set_entry_to_three_element_array");
        detail_ref_seg::add_inv_case(out, "record_error.BadOwnId", "set_entry_own_id_to_short_byte_string");
        detail_ref_seg::add_inv_case(out, "record_error.BadFramePosition", "set_header_index_in_frame_past_k");
        detail_ref_seg::add_inv_case(out, "record_error.FrameBroken", "delete_frame_start_segment_of_open_frame");
        detail_ref_seg::add_inv_case(out, "record_error.UnknownFormat", "set_run_entry_unknown_format");
        detail_ref_seg::add_inv_case(out, "record_error.UnknownTable", "set_lineage_entry_unknown_table_version");
        detail_ref_seg::add_inv_case(out, "record_error.TupleLengthMismatch", "truncate_tuple_cbor_array_elements");
        detail_ref_seg::add_inv_case(out, "record_error.PresenceMismatch", "set_required_field_null_in_tuple");
        detail_ref_seg::add_inv_case(out, "record_error.TypeMismatch", "put_uint_in_text_field_in_tuple");
        detail_ref_seg::add_inv_case(out, "record_error.BadToken", "put_invalid_token_in_token_field");
        detail_ref_seg::add_inv_case(out, "record_error.BadDigest", "put_short_bytes_in_digest_field");
        detail_ref_seg::add_inv_case(out, "record_error.BadUtf8", "put_invalid_utf8_in_text_field");
        detail_ref_seg::add_inv_case(out, "record_error.UnsortedMapKeys", "write_unsorted_map_keys_in_json_field");
        detail_ref_seg::add_inv_case(out, "record_error.UnsupportedFloat", "write_nan_float64_in_json_field");
        detail_ref_seg::add_inv_case(out, "record_error.WrongTargetFormat", "point_embedded_field_to_journal_record_id");
        detail_ref_seg::add_inv_case(out, "record_error.MissingReference", "clear_peers_on_run_segment_with_lineage");
        detail_ref_seg::add_inv_case(out, "record_error.AmbiguousReference", "duplicate_lineage_entry_across_two_listed_peers");
        detail_ref_seg::add_inv_case(out, "record_error.DuplicateEntry", "alter_omitted_idempotency_key_preserving_own_id");
        detail_ref_seg::add_inv_case(out, "record_error.BadReference", "put_short_bytes_in_embedded_reference_slot");
        detail_ref_seg::add_inv_case(out, "record_error.IdMismatch", "flip_bit_in_entry_own_id");
        detail_ref_seg::add_inv_case(out, "record_error.BadPeers", "set_peers_column_to_empty_cbor_array");
        detail_ref_seg::add_inv_case(out, "record_error.UnusedPeer", "set_unused_peer_on_capsule_segment");

        // Record schema declaration cases in stored segments (3)
        detail_ref_seg::add_inv_case(out, "record_schema.format.neograph-program-event.owning_stream",
                                     "copy_event_entry_into_lineage_segment");
        detail_ref_seg::add_inv_case(out, "record_schema.format.neograph-program-run-lineage.own_id",
                                     "flip_own_id_byte_of_lineage_entry");
        detail_ref_seg::add_inv_case(out, "record_schema.table.neograph-program-run-lineage.v1",
                                     "bump_lineage_entry_schema_version");

        // Digests that name nothing in the store (3)
        detail_ref_seg::add_case_from_inv(
            out, "digest.effect_id_index.names_nothing", "set_effect_id_digest_to_absent_sha256",
            "corrupt.EffectRow");
        detail_ref_seg::add_case_from_inv(
            out, "digest.synthesis_head_index.names_nothing", "set_synthesis_head_digest_to_absent_sha256",
            "corrupt.SynthesisRow");
        detail_ref_seg::add_case_from_inv(
            out, "digest.capsule_index.names_nothing", "set_capsule_digest_to_absent_sha256",
            "corrupt.CapsuleRow");

        return out;
    }();
    return kCases;
}

/// Deterministic list of coupled multi-table fault operators.
inline const std::vector<CorpusCaseDescriptor>& coupled_corpus_cases() {
    static const std::vector<CorpusCaseDescriptor> kCases = [] {
        std::vector<CorpusCaseDescriptor> out;
        // 1. Segment and its index rows damaged together (5)
        detail_ref_seg::add_case_from_inv(
            out, "coupled.segment_and_index.effect_id", "delete_effect_head_segment_and_effect_index",
            "corrupt.SegmentNotHeld");
        detail_ref_seg::add_case_from_inv(
            out, "coupled.segment_and_index.synthesis_head", "delete_synthesis_first_segment_and_synthesis_index",
            "record_error.FrameBroken");
        detail_ref_seg::add_case_from_inv(
            out, "coupled.segment_and_index.capsule", "delete_capsule_head_segment_and_capsule_index",
            "corrupt.SegmentNotHeld");
        detail_ref_seg::add_case_from_inv(
            out, "coupled.segment_and_index.generation", "delete_lineage_first_segment_and_generation_index",
            "record_error.FrameBroken");
        detail_ref_seg::add_case_from_inv(
            out, "coupled.segment_and_index.child", "delete_relation_head_segment_and_child_index",
            "corrupt.SegmentNotHeld");

        // 2. Every row of one stream damaged/removed together (4)
        detail_ref_seg::add_case_from_inv(
            out, "coupled.stream_rows.child_run", "delete_all_stream_rows_of_child_run",
            "corrupt.NoTableRow");
        detail_ref_seg::add_case_from_inv(
            out, "coupled.stream_rows.main_lineage", "delete_all_stream_rows_of_main_lineage",
            "record_error.MissingReference");
        detail_ref_seg::add_case_from_inv(
            out, "coupled.stream_rows.main_relation", "delete_all_stream_rows_of_main_relation",
            "record_error.MissingReference");
        detail_ref_seg::add_case_from_inv(
            out, "coupled.stream_rows.effect_run", "delete_all_stream_rows_of_effect_run",
            "corrupt.EffectRow");

        // 3. A ref and its lineage damaged/moved together (3)
        detail_ref_seg::add_case_from_inv(
            out, "coupled.ref_and_lineage.rollback_refs_keep_segments",
            "rewind_run_ref_and_lineage_ref_together_to_seq_1", "corrupt.BeyondRef");
        detail_ref_seg::add_case_from_inv(
            out, "coupled.ref_and_lineage.split_run_ref_and_lineage_ref",
            "advance_run_ref_and_rewind_lineage_ref", "corrupt.SegmentNotHeld");
        detail_ref_seg::add_case_from_inv(
            out, "coupled.ref_and_lineage.sever_run_lineage_and_lineage_ref",
            "clear_run_lineage_column_and_delete_lineage_ref", "corrupt.RunLineageColumn");
        return out;
    }();
    return kCases;
}

inline AppliedCorpusMutation apply_ref_segment_index_mutation(const CleanCorpusStore&      baseline,
                                                              const CorpusCaseDescriptor&  desc,
                                                              const std::filesystem::path& db_path) {
    using namespace detail_ref_seg;
    RawRwDb           rw(db_path);
    sqlite3*          db = rw.get();
    const SqliteV3Codec codec(db, record_v3::schema_data().configuration, false);
    const SqliteLayoutSource source(db);
    AppliedCorpusMutation    out;

    const std::uint64_t main_owner_ord = find_owner_ord(db, baseline.owner_scope);
    const std::uint64_t main_run_ord   = find_run_ord(db, main_owner_ord, baseline.main_run_id);
    const std::uint64_t main_lin_ord   = find_lineage_ord(db, main_owner_ord, baseline.main_lineage_id);
    const std::uint64_t peer_run_ord   = find_run_ord(db, main_owner_ord, baseline.peer_run_id);
    const std::uint64_t peer_lin_ord   = find_lineage_ord(db, main_owner_ord, baseline.peer_lineage_id);

    const std::uint64_t main_head_seq =
        static_cast<std::uint64_t>(query_scalar(db, "SELECT sequence FROM run_ref WHERE run_ordinal = ?;",
                                                {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))})
                                       .i64);
    const std::uint64_t main_lin_head_seq =
        static_cast<std::uint64_t>(query_scalar(db, "SELECT sequence FROM lineage_ref WHERE lineage_ordinal = ?;",
                                                {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))})
                                       .i64);

    std::string cap_owner;
    const std::string cap_run_id  = find_capsule_run_id(db, cap_owner);
    const std::uint64_t cap_owner_ord = find_owner_ord(db, cap_owner);
    const std::uint64_t cap_run_ord   = find_run_ord(db, cap_owner_ord, cap_run_id);

    std::string eff_owner;
    const std::string eff_run_id  = find_effect_run_id(db, eff_owner);
    const std::uint64_t eff_owner_ord = find_owner_ord(db, eff_owner);
    const std::uint64_t eff_run_ord   = find_run_ord(db, eff_owner_ord, eff_run_id);

    const std::uint64_t lease_run_ord = static_cast<std::uint64_t>(
        query_scalar(db, "SELECT run_ordinal FROM run_ref WHERE lease_id IS NOT NULL ORDER BY run_ordinal LIMIT 1;")
            .i64);

    const std::string& cid = desc.case_id;

    if (cid == "corrupt.SegmentNotHeld") {
        update_scalar_col_recorded(
            db, "run_ref", "run=" + baseline.main_run_id, "sequence",
            SqlValue::int_val(static_cast<std::int64_t>(main_head_seq + 1)), "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        out.poison_hook.table = "run_ref";
        return out;
    }

    if (cid == "record_error.UnknownTable" || cid == "record_schema.table.neograph-program-run-lineage.v1" ||
        cid == "record_error.WrongMajorType" || cid == "record_error.IntegerOutOfRange" ||
        cid == "record_error.TupleLengthMismatch" || cid == "record_error.PresenceMismatch" ||
        cid == "record_error.TypeMismatch" || cid == "record_error.BadDigest" || cid == "record_error.BadUtf8" ||
        cid == "record_error.BadOwnId" || cid == "record_schema.format.neograph-program-event.owning_stream") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(main_lin_head_seq))};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "lineage_segment", "lineage_ordinal = ? AND sequence = ?", args);
        const record_v3::DecodedSegment dec     = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        auto                            entries = dec.entries;
        const std::size_t               max_d   = codec.rules().max_depth;
        const auto                      fc      = static_cast<std::uint32_t>(entries.at(0).format_code);
        const auto                      ver     = static_cast<std::uint32_t>(entries.at(0).storage_schema_version);
        const auto&                     sdata   = record_v3::schema_data();

        bool bypass_entry_check = false;
        if (cid == "record_error.UnknownTable" || cid == "record_schema.table.neograph-program-run-lineage.v1") {
            entries[0].storage_schema_version += 100;
        } else if (cid == "record_error.WrongMajorType") {
            entries[0].tuple.clear();
            record_v3::cbor_append_uint(entries[0].tuple, 0);
        } else if (cid == "record_error.IntegerOutOfRange") {
            const std::size_t slot = find_non_envelope_slot(sdata, fc, ver, "active_generation");
            std::string       neg;
            record_v3::cbor_append_int(neg, -1);
            entries[0].tuple = replace_tuple_slot(entries[0].tuple, slot, neg, max_d);
        } else if (cid == "record_error.TupleLengthMismatch") {
            entries[0].tuple.clear();
            record_v3::cbor_append_array_head(entries[0].tuple, 0);
        } else if (cid == "record_error.PresenceMismatch") {
            const std::size_t slot = find_non_envelope_slot(sdata, fc, ver, "owner_scope");
            std::string       null_item;
            record_v3::cbor_append_null(null_item);
            entries[0].tuple = replace_tuple_slot(entries[0].tuple, slot, null_item, max_d);
        } else if (cid == "record_error.TypeMismatch") {
            const std::size_t slot = find_non_envelope_slot(sdata, fc, ver, "owner_scope");
            std::string       u_item;
            record_v3::cbor_append_uint(u_item, 0);
            entries[0].tuple = replace_tuple_slot(entries[0].tuple, slot, u_item, max_d);
        } else if (cid == "record_error.BadDigest") {
            const std::size_t slot = find_non_envelope_slot(sdata, fc, ver, "lineage_id");
            std::string       b_item;
            record_v3::cbor_append_bytes(b_item, std::string(16, '\xab'));
            entries[0].tuple = replace_tuple_slot(entries[0].tuple, slot, b_item, max_d);
        } else if (cid == "record_error.BadUtf8") {
            const std::size_t slot = find_non_envelope_slot(sdata, fc, ver, "owner_scope");
            std::string       u8_item;
            record_v3::cbor_append_text(u8_item, "\xff\xfe");
            entries[0].tuple = replace_tuple_slot(entries[0].tuple, slot, u8_item, max_d);
        } else if (cid == "record_error.BadOwnId") {
            entries[0].own_id  = std::string(16, '\x11');
            bypass_entry_check = true;
        } else if (cid == "record_schema.format.neograph-program-event.owning_stream") {
            const record_v3::Segment run_orig = read_segment_row_blobs(
                db, "run_segment", "run_ordinal = ? AND sequence = ?",
                {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                 SqlValue::int_val(static_cast<std::int64_t>(main_head_seq))});
            const auto        run_dec = record_v3::decode_segment(run_orig, codec.profiles(), codec.rules());
            const std::size_t ev_idx  = find_entry_index_by_format(run_dec.entries, detail::kEventFormat);
            entries.push_back(run_dec.entries[ev_idx]);
        }

        const record_v3::Segment next_seg =
            bypass_entry_check ? encode_raw_segment_bypass(dec.header, entries)
                               : record_v3::encode_segment(
                                     dec.header.profile_id, dec.header.index_in_frame, entries, codec.profiles(),
                                     codec.rules());
        update_segment_blobs_recorded(
            db, "lineage_segment", "lineage=" + baseline.main_lineage_id + ",seq=" + std::to_string(main_lin_head_seq),
            "lineage_ordinal = ? AND sequence = ?", args, next_seg.header, next_seg.body, false, std::nullopt,
            out.records);
        out.poison_hook = make_segment_header_poison(
            "lineage_segment", "lineage_ordinal = ? AND sequence = ?", std::vector<SqlValue>(args));
        return out;
    }

    if (cid == "corrupt.UnknownFormat" || cid == "corrupt.MissingEntry" ||
        cid == "record_schema.format.neograph-program-run-lineage.own_id") {
        const auto head_args = {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord)),
                                SqlValue::int_val(static_cast<std::int64_t>(main_lin_head_seq))};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "lineage_segment", "lineage_ordinal = ? AND sequence = ?", head_args);
        const record_v3::DecodedSegment dec     = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        auto                            entries = dec.entries;
        record_v3::SegmentHeader        hdr     = dec.header;
        hdr.index_in_frame                      = 0;

        if (cid == "corrupt.UnknownFormat") {
            entries.at(0).format_code = 999;
        } else if (cid == "corrupt.MissingEntry") {
            entries.clear();
        } else {
            if (!entries.at(0).own_id.has_value() || entries.at(0).own_id->empty()) {
                throw std::runtime_error("lineage entry has no own_id");
            }
            (*entries.at(0).own_id)[0] = static_cast<char>((*entries.at(0).own_id)[0] ^ 0x01);
        }

        const std::uint64_t      next_seq = main_lin_head_seq + 1;
        const record_v3::Segment next_seg = encode_raw_segment_bypass(hdr, entries);
        exec_bound(
            db, schema::kInsertLineageSegmentSql,
            {SqlValue::int_val(static_cast<std::int64_t>(main_owner_ord)),
             SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord)),
             SqlValue::int_val(static_cast<std::int64_t>(next_seq)), SqlValue::null_val(),
             SqlValue::blob_val(next_seg.header), SqlValue::blob_val(next_seg.body), SqlValue::null_val()});
        out.records.push_back(MutationRecord{
            "lineage_segment", "lineage=" + baseline.main_lineage_id + ",seq=" + std::to_string(next_seq), "sequence",
            "absent", std::to_string(next_seq)});
        update_scalar_col_recorded(
            db, "lineage_ref", "lineage=" + baseline.main_lineage_id, "sequence",
            SqlValue::int_val(static_cast<std::int64_t>(next_seq)), "lineage_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        if (cid == "record_schema.format.neograph-program-run-lineage.own_id") {
            update_scalar_col_recorded(
                db, "lineage_ref", "lineage=" + baseline.main_lineage_id, "head_id",
                SqlValue::text_val(record_v3::own_id_text(*entries.at(0).own_id)), "lineage_ordinal = ?",
                {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        }
        out.poison_hook = make_segment_header_poison(
            "lineage_segment", "lineage_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord)),
             SqlValue::int_val(static_cast<std::int64_t>(next_seq))});
        return out;
    }

    if (cid == "record_error.BadToken") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(main_head_seq))};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
        const record_v3::DecodedSegment dec     = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        auto                            entries = dec.entries;
        const std::size_t               max_d   = codec.rules().max_depth;
        const auto&                     sdata   = record_v3::schema_data();

        const std::size_t ei   = find_entry_index_by_format(entries, detail::kEventFormat);
        const auto        fc   = static_cast<std::uint32_t>(entries[ei].format_code);
        const auto        ver  = static_cast<std::uint32_t>(entries[ei].storage_schema_version);
        const std::size_t slot = find_non_envelope_slot(sdata, fc, ver, "operation_id");
        std::string       t_item;
        record_v3::cbor_append_text(t_item, " bad-token ");
        entries[ei].tuple = replace_tuple_slot(entries[ei].tuple, slot, t_item, max_d);

        const record_v3::Segment next_seg = encode_raw_segment_bypass(dec.header, entries);
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + baseline.main_run_id + ",seq=" + std::to_string(main_head_seq),
            "run_ordinal = ? AND sequence = ?", args, next_seg.header, next_seg.body, false, std::nullopt,
            out.records);
        out.poison_hook = make_segment_header_poison(
            "run_segment", "run_ordinal = ? AND sequence = ?", std::vector<SqlValue>(args));
        return out;
    }

    if (cid == "record_error.IdMismatch") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(lease_run_ord)), SqlValue::int_val(1)};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
        const record_v3::DecodedSegment dec     = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        auto                            entries = dec.entries;
        const std::size_t               ei =
            find_entry_index_by_format(entries, ProgramExecutionLease::format_name());
        if (!entries[ei].own_id.has_value() || entries[ei].own_id->empty()) {
            throw std::runtime_error("execution lease entry has no own_id");
        }
        (*entries[ei].own_id)[0] = static_cast<char>((*entries[ei].own_id)[0] ^ 0x01);

        const record_v3::Segment next_seg = encode_raw_segment_bypass(dec.header, entries);
        update_segment_blobs_recorded(
            db, "run_segment", "run_ord=" + std::to_string(lease_run_ord) + ",seq=1",
            "run_ordinal = ? AND sequence = ?", args, next_seg.header, next_seg.body, false, std::nullopt,
            out.records);
        out.poison_hook = make_segment_header_poison(
            "run_segment", "run_ordinal = ? AND sequence = ?", std::vector<SqlValue>(args));
        return out;
    }

    if (cid == "corrupt.DuplicateEntry") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(lease_run_ord)), SqlValue::int_val(1)};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
        const auto dec = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        const auto cur_lease =
            memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), lease_run_ord, 1);
        }).lease;
        if (!cur_lease.has_value()) {
            throw std::runtime_error("corpus-lease segment 1 missing lease");
        }
        const ProgramExecutionLease alt_lease(ProgramExecutionLeaseData{
            cur_lease->owner_scope(),
            cur_lease->run_id(),
            cur_lease->attempt(),
            cur_lease->program_version_id(),
            cur_lease->bundle_id(),
            cur_lease->core_name(),
            cur_lease->core_generation_id(),
            cur_lease->core_thread_id(),
            sha256_identity_from_label("corpus-alt-holder"),
            cur_lease->acquired_at_ms(),
            cur_lease->expires_at_ms(),
        });
        const record_v3::Segment alt_seg = encode_standalone_record(
            codec, record_v3::StreamKind::Run, dec.header.profile_id, 0, alt_lease.serialize_canonical());
        const auto alt_dec = record_v3::decode_segment(alt_seg, codec.profiles(), codec.rules());
        auto       entries = dec.entries;
        entries.push_back(alt_dec.entries.at(0));
        const record_v3::Segment next_seg = record_v3::encode_segment(
            dec.header.profile_id, dec.header.index_in_frame, entries, codec.profiles(), codec.rules());
        update_segment_blobs_recorded(
            db, "run_segment", "run_ord=" + std::to_string(lease_run_ord) + ",seq=1",
            "run_ordinal = ? AND sequence = ?", args, next_seg.header, next_seg.body, false, std::nullopt,
            out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "corrupt.BeyondRef") {
        const auto seg1 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), cap_run_ord, 1);
        });
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord))};
        update_scalar_col_recorded(
            db, "run_ref", "run=" + cap_run_id, "sequence", SqlValue::int_val(1), "run_ordinal = ?", args,
            out.records);
        update_scalar_col_recorded(
            db, "run_ref", "run=" + cap_run_id, "head_id", SqlValue::text_val(seg1.journal().id), "run_ordinal = ?",
            args, out.records);
        out.poison_hook = make_segment_header_poison(
            "run_segment", "run_ordinal = ? AND sequence = 2", std::vector<SqlValue>(args));
        return out;
    }

    if (cid == "corrupt.NoTableRow") {
        const std::int64_t new_lin_ord = query_scalar(db, "SELECT MAX(ordinal) + 1 FROM lineage;").i64;
        exec_bound(
            db, "INSERT INTO lineage(ordinal, owner_ordinal, lineage_id) VALUES(?, ?, ?);",
            {SqlValue::int_val(new_lin_ord), SqlValue::int_val(static_cast<std::int64_t>(eff_owner_ord)),
             SqlValue::text_val("corpus-lin-without-ref")});
        out.records.push_back(MutationRecord{
            "lineage", "ordinal=" + std::to_string(new_lin_ord), "lineage_id", "absent", "corpus-lin-without-ref"});
        update_scalar_col_recorded(
            db, "run", "run=" + eff_run_id, "lineage_ordinal", SqlValue::int_val(new_lin_ord),
            "ordinal = ?", {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord))}, out.records);
        out.poison_hook.table     = "lineage_ref";
        out.poison_hook.cache_key = "no_table_row:lineage:" + std::to_string(new_lin_ord);
        out.poison_hook.apply_poison = [eff_owner_ord, new_lin_ord](const std::filesystem::path& pdb) {
            RawRwDb prw(pdb);
            exec_bound(
                prw.get(),
                "INSERT INTO lineage_ref(owner_ordinal, lineage_ordinal, sequence, head_id, from_v2) "
                "VALUES(?, ?, ?, ?, ?);",
                {SqlValue::int_val(static_cast<std::int64_t>(eff_owner_ord)), SqlValue::int_val(new_lin_ord),
                 SqlValue::int_val(999999), SqlValue::text_val("corpus-poisoned-head"), SqlValue::int_val(0)});
        };
        return out;
    }

    if (cid == "corrupt.JournalSequence" || cid == "corrupt.JournalHead" || cid == "corrupt.OwnerMismatch" ||
        cid == "corrupt.SubjectMismatch") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord)), SqlValue::int_val(2)};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
        const auto dec  = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        const auto seg1 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), eff_run_ord, 1);
        });
        const auto seg2 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), eff_run_ord, 2);
        });

        ProgramRunRecordData rdata = memory_v3::copy_run_record_data(seg2.run());
        ProgramJournalRecord jrec  = seg2.journal();

        if (cid == "corrupt.JournalSequence") {
            jrec = ProgramJournalRecord::create(ProgramJournalRecordData{
                seg1.journal().id, jrec.run_id, jrec.program_version_id, jrec.bundle_id, 3, jrec.continuation,
                jrec.remaining_budget, jrec.inflight_reservation, jrec.core_checkpoint, jrec.timestamp_ms});
            rdata.journal_head = jrec.id;
        } else if (cid == "corrupt.JournalHead") {
            rdata.journal_head = seg1.journal().id;
        } else if (cid == "corrupt.OwnerMismatch") {
            const std::string other_owner =
                query_scalar(db, "SELECT owner_scope FROM owner WHERE ordinal != ? ORDER BY ordinal LIMIT 1;",
                             {SqlValue::int_val(static_cast<std::int64_t>(eff_owner_ord))})
                    .bytes;
            rdata.owner_scope            = other_owner;
            rdata.invocation.owner_scope = other_owner;
        } else if (cid == "corrupt.SubjectMismatch") {
            const std::string other_run =
                query_scalar(
                    db,
                    "SELECT run_id FROM run WHERE owner_ordinal = ? AND ordinal != ? ORDER BY ordinal LIMIT 1;",
                    {SqlValue::int_val(static_cast<std::int64_t>(eff_owner_ord)),
                     SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord))})
                    .bytes;
            rdata.run_id            = other_run;
            rdata.invocation.run_id = other_run;
            rdata.continuation.state = ContinuationState::Running;
            rdata.pending_effect.reset();
            rdata.terminal_result.reset();
            rdata.exact_checkpoint.reset();
        }
        const auto bad_run = ProgramRunRecord::create(std::move(rdata));
        const record_v3::Segment next_seg = encode_takeover_style_run_segment(
            db, codec, eff_run_ord, 2, dec.header.profile_id, dec.header.index_in_frame, bad_run, jrec);
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + eff_run_id + ",seq=2", "run_ordinal = ? AND sequence = ?", args,
            next_seg.header, next_seg.body, true, std::nullopt, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "corrupt.RefHeadId") {
        const auto seg1 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), main_run_ord, 1);
        });
        update_scalar_col_recorded(
            db, "run_ref", "run=" + baseline.main_run_id, "head_id", SqlValue::text_val(seg1.journal().id),
            "run_ordinal = ?", {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        out.poison_hook.table = "run_ref";
        return out;
    }

    if (cid == "corrupt.RefFence") {
        update_scalar_col_recorded(
            db, "run_ref", "run=" + baseline.main_run_id, "fence",
            SqlValue::int_val(static_cast<std::int64_t>(baseline.main_fence + 1)), "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        out.poison_hook.table = "run_ref";
        return out;
    }

    if (cid == "corrupt.LeaseColumns") {
        const std::int64_t lease_head_seq =
            query_scalar(db, "SELECT sequence FROM run_ref WHERE run_ordinal = ?;",
                         {SqlValue::int_val(static_cast<std::int64_t>(lease_run_ord))})
                .i64;
        update_scalar_col_recorded(
            db, "run_ref", "run_ord=" + std::to_string(lease_run_ord), "lease_segment_sequence",
            SqlValue::int_val(lease_head_seq), "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(lease_run_ord))}, out.records);
        out.poison_hook.table = "run_ref";
        return out;
    }

    if (cid == "corrupt.CommandColumn") {
        update_scalar_col_recorded(
            db, "run_ref", "run_ord=" + std::to_string(lease_run_ord), "latest_command_sequence",
            SqlValue::null_val(), "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(lease_run_ord))}, out.records);
        out.poison_hook.table = "run_ref";
        return out;
    }

    if (cid == "corrupt.EffectRow") {
        delete_rows_recorded(
            db, "effect_id_index", "digest", "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord))}, out.records);
        out.poison_hook.table = "effect_id_index";
        return out;
    }

    if (cid == "corrupt.SynthesisRow") {
        std::string        syn_owner;
        const std::string  syn_run_id  = find_synthesis_run_id(db, syn_owner);
        const std::uint64_t syn_run_ord = find_run_ord(db, find_owner_ord(db, syn_owner), syn_run_id);
        delete_rows_recorded(
            db, "synthesis_head_index", "digest", "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(syn_run_ord))}, out.records);
        out.poison_hook.table = "synthesis_head_index";
        return out;
    }

    if (cid == "corrupt.CapsuleRow") {
        delete_rows_recorded(
            db, "capsule_index", "digest", "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord))}, out.records);
        out.poison_hook.table = "capsule_index";
        return out;
    }

    if (cid == "corrupt.RunLineageColumn") {
        update_scalar_col_recorded(
            db, "run", "run=" + baseline.main_run_id, "lineage_ordinal", SqlValue::null_val(), "ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        out.poison_hook.table = "run";
        return out;
    }

    if (cid == "corrupt.GenerationRow") {
        delete_rows_recorded(
            db, "generation_index", "generation_ordinal", "lineage_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        out.poison_hook.table = "generation_index";
        return out;
    }

    if (cid == "corrupt.GenerationPeer") {
        update_scalar_col_recorded(
            db, "generation_index", "lineage=" + baseline.main_lineage_id + ",gen=1", "lineage_segment_sequence",
            SqlValue::int_val(2), "lineage_ordinal = ? AND generation_ordinal = 1",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        out.poison_hook.table = "generation_index";
        return out;
    }

    if (cid == "corrupt.GenerationColumn") {
        update_scalar_col_recorded(
            db, "lineage_segment", "lineage=" + baseline.main_lineage_id + ",seq=1", "generation_ordinal",
            SqlValue::int_val(2), "lineage_ordinal = ? AND sequence = 1",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        out.poison_hook.table = "lineage_segment";
        return out;
    }

    if (cid == "corrupt.GenerationRecord") {
        const auto head_args = {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord)),
                                SqlValue::int_val(static_cast<std::int64_t>(main_lin_head_seq))};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "lineage_segment", "lineage_ordinal = ? AND sequence = ?", head_args);
        const auto dec       = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        const auto lseg1     = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_lineage_segment(scoped_layout, codec.env(), main_lin_ord, 1);
        });
        const auto lseg_head = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_lineage_segment(scoped_layout, codec.env(), main_lin_ord, main_lin_head_seq);
        });
        if (!lseg1.generation.has_value() || !lseg_head.head.has_value()) {
            throw std::runtime_error("main lineage missing initial generation or head");
        }
        const auto& g = *lseg1.generation;
        const auto bad_gen = ProgramRunGeneration::create(ProgramRunGenerationData{
            g.owner_scope(), baseline.peer_lineage_id, 2, g.run_id(), g.program_version_id(), g.bundle_id(),
            lseg_head.head->active_run_record_id(), lseg_head.head->active_journal_head(), g.id(),
            lseg_head.head->updated_at_ms(), g.child_depth(), g.replacement_receipt(), g.graph_migration_receipt(),
            g.runtime_state_transfer_receipt()});
        const record_v3::Segment gen_seg = encode_standalone_record(
            codec, record_v3::StreamKind::Lineage, dec.header.profile_id, 0, bad_gen.serialize_canonical());
        const auto gen_dec = record_v3::decode_segment(gen_seg, codec.profiles(), codec.rules());
        auto       entries = dec.entries;
        entries.push_back(gen_dec.entries.at(0));
        const record_v3::Segment next_seg = record_v3::encode_segment(
            dec.header.profile_id, dec.header.index_in_frame, entries, codec.profiles(), codec.rules());
        update_segment_blobs_recorded(
            db, "lineage_segment", "lineage=" + baseline.main_lineage_id + ",seq=" + std::to_string(main_lin_head_seq),
            "lineage_ordinal = ? AND sequence = ?", head_args, next_seg.header, next_seg.body, false, std::nullopt,
            out.records);
        update_scalar_col_recorded(
            db, "lineage_segment", "lineage=" + baseline.main_lineage_id + ",seq=" + std::to_string(main_lin_head_seq),
            "generation_ordinal", SqlValue::int_val(2), "lineage_ordinal = ? AND sequence = ?", head_args,
            out.records);
        out.poison_hook = make_segment_header_poison(
            "lineage_segment", "lineage_ordinal = ? AND sequence = ?", std::vector<SqlValue>(head_args));
        return out;
    }

    if (cid == "corrupt.RelationEpoch" || cid == "corrupt.RowParent") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(peer_run_ord)), SqlValue::int_val(2)};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "relation_segment", "parent_run_ordinal = ? AND sequence = ?", args);
        const auto dec  = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        const auto rseg = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_relation_segment(scoped_layout, codec.env(), memory_v3::RelationSubject{peer_run_ord}, 2);
        });
        if (!rseg.head.has_value() || !rseg.row.has_value()) {
            throw std::runtime_error("peer relation segment 2 missing head or row");
        }
        auto scope = scope_for_existing_segment(db, codec, record_v3::StreamKind::Relation, peer_run_ord, 2);
        record_v3::TransactionEncoder enc(record_v3::RecordLimits{codec.rules().max_depth});
        const std::size_t             seg = enc.add_segment(std::move(scope));
        if (cid == "corrupt.RelationEpoch") {
            auto hdata = rseg.head->data();
            hdata.epoch += 1;
            const auto bad_head = ProgramChildRelationHead::create(std::move(hdata));
            (void)enc.add_record(seg, rseg.row->serialize_canonical());
            (void)enc.add_record(seg, bad_head.serialize_canonical());
        } else {
            auto rdata                          = rseg.row->data();
            rdata.parent_run_id                 = baseline.main_run_id;
            rdata.child.invocation.parent_run_id = baseline.main_run_id;
            const auto bad_row                  = ProgramChildRelation::create(std::move(rdata));
            (void)enc.add_record(seg, bad_row.serialize_canonical());
            (void)enc.add_record(seg, rseg.head->serialize_canonical());
        }
        const auto next_seg = record_v3::encode_segment(
            dec.header.profile_id, dec.header.index_in_frame, enc.finish().at(seg), codec.profiles(), codec.rules());
        update_segment_blobs_recorded(
            db, "relation_segment", "parent=" + baseline.peer_run_id + ",seq=2",
            "parent_run_ordinal = ? AND sequence = ?", args, next_seg.header, next_seg.body, false, std::nullopt,
            out.records);
        out.poison_hook.table = "relation_segment";
        return out;
    }

    if (cid == "corrupt.ChildColumn") {
        update_scalar_col_recorded(
            db, "relation_segment", "parent=" + baseline.main_run_id + ",seq=1", "child_run_ordinal",
            SqlValue::null_val(), "parent_run_ordinal = ? AND sequence = 1",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        out.poison_hook.table = "relation_segment";
        return out;
    }

    if (cid == "corrupt.ChildRow") {
        delete_rows_recorded(
            db, "child_index", "sequence", "parent_run_ordinal = ? AND sequence = 2",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        out.poison_hook.table = "child_index";
        return out;
    }

    if (cid == "corrupt.JournalChain") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord)), SqlValue::int_val(2)};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
        const auto dec  = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        const auto seg2 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), eff_run_ord, 2);
        });

        const auto& j2     = seg2.journal();
        const auto  bad_j2 = ProgramJournalRecord::create(ProgramJournalRecordData{
            sha256_identity_from_label("corpus-broken-journal-prev"), j2.run_id, j2.program_version_id, j2.bundle_id,
            2, j2.continuation, j2.remaining_budget, j2.inflight_reservation, j2.core_checkpoint, j2.timestamp_ms});
        auto rdata2         = memory_v3::copy_run_record_data(seg2.run());
        rdata2.journal_head = bad_j2.id;
        auto pub2           = *seg2.publication;
        pub2.run_record     = ProgramRunRecord::create(std::move(rdata2));
        pub2.journal_record = bad_j2;

        auto scope = scope_for_existing_segment(db, codec, record_v3::StreamKind::Run, eff_run_ord, 2);
        record_v3::TransactionEncoder enc(record_v3::RecordLimits{codec.rules().max_depth});
        const std::size_t             seg = enc.add_segment(std::move(scope));
        (void)enc.add_record_tree(
            seg, pub2.serialize_canonical(), [seg](record_v3::StreamKind s) -> std::optional<std::size_t> {
                return s == record_v3::StreamKind::Run ? std::optional<std::size_t>(seg) : std::nullopt;
            });
        const auto next_seg = record_v3::encode_segment(
            dec.header.profile_id, dec.header.index_in_frame, enc.finish().at(seg), codec.profiles(), codec.rules());
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + eff_run_id + ",seq=2", "run_ordinal = ? AND sequence = ?", args,
            next_seg.header, next_seg.body, false, std::nullopt, out.records);
        update_scalar_col_recorded(
            db, "run_ref", "run=" + eff_run_id, "head_id", SqlValue::text_val(bad_j2.id), "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord))}, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "corrupt.FenceDecreased") {
        const std::uint64_t prev_seq  = main_head_seq - 1;
        const auto          seg_prev  = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), main_run_ord, prev_seq);
        });
        const auto          seg_head  = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), main_run_ord, main_head_seq);
        });
        const auto          args_prev = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                                         SqlValue::int_val(static_cast<std::int64_t>(prev_seq))};
        const auto          args_head = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                                         SqlValue::int_val(static_cast<std::int64_t>(main_head_seq))};
        const auto orig_prev = read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args_prev);
        const auto orig_head = read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args_head);
        const auto dec_prev  = record_v3::decode_segment(orig_prev, codec.profiles(), codec.rules());
        const auto dec_head  = record_v3::decode_segment(orig_head, codec.profiles(), codec.rules());

        auto cont_prev  = seg_prev.journal().continuation;
        cont_prev.fence = 2;
        const auto j_prev = ProgramJournalRecord::create(ProgramJournalRecordData{
            seg_prev.journal().previous_id, seg_prev.journal().run_id, seg_prev.journal().program_version_id,
            seg_prev.journal().bundle_id, prev_seq, cont_prev, seg_prev.journal().remaining_budget,
            seg_prev.journal().inflight_reservation, seg_prev.journal().core_checkpoint,
            seg_prev.journal().timestamp_ms});
        auto r_prev_data         = memory_v3::copy_run_record_data(seg_prev.run());
        r_prev_data.continuation = cont_prev;
        r_prev_data.journal_head = j_prev.id;
        auto pub_prev            = *seg_prev.publication;
        pub_prev.run_record      = ProgramRunRecord::create(std::move(r_prev_data));
        pub_prev.journal_record  = j_prev;
        pub_prev.run_lineage.reset();

        auto scope_prev = scope_for_existing_segment(db, codec, record_v3::StreamKind::Run, main_run_ord, prev_seq);
        record_v3::TransactionEncoder enc_prev(record_v3::RecordLimits{codec.rules().max_depth});
        const std::size_t             s_prev = enc_prev.add_segment(std::move(scope_prev));
        (void)enc_prev.add_record_tree(
            s_prev, pub_prev.serialize_canonical(), [s_prev](record_v3::StreamKind k) -> std::optional<std::size_t> {
                return k == record_v3::StreamKind::Run ? std::optional<std::size_t>(s_prev) : std::nullopt;
            });
        const auto new_seg_prev = record_v3::encode_segment(
            dec_prev.header.profile_id, dec_prev.header.index_in_frame, enc_prev.finish().at(s_prev), codec.profiles(),
            codec.rules());
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + baseline.main_run_id + ",seq=" + std::to_string(prev_seq),
            "run_ordinal = ? AND sequence = ?", args_prev, new_seg_prev.header, new_seg_prev.body, true, std::nullopt,
            out.records);

        auto cont_head  = seg_head.journal().continuation;
        cont_head.fence = 1;
        const auto j_head = ProgramJournalRecord::create(ProgramJournalRecordData{
            j_prev.id, seg_head.journal().run_id, seg_head.journal().program_version_id,
            seg_head.journal().bundle_id, main_head_seq, cont_head, seg_head.journal().remaining_budget,
            seg_head.journal().inflight_reservation, seg_head.journal().core_checkpoint,
            seg_head.journal().timestamp_ms});
        auto r_head_data         = memory_v3::copy_run_record_data(seg_head.run());
        r_head_data.continuation = cont_head;
        r_head_data.journal_head = j_head.id;
        auto pub_head            = *seg_head.publication;
        pub_head.run_record      = ProgramRunRecord::create(std::move(r_head_data));
        pub_head.journal_record  = j_head;
        pub_head.run_lineage.reset();

        auto scope_head = scope_for_existing_segment(db, codec, record_v3::StreamKind::Run, main_run_ord, main_head_seq);
        record_v3::TransactionEncoder enc_head(record_v3::RecordLimits{codec.rules().max_depth});
        const std::size_t             s_head = enc_head.add_segment(std::move(scope_head));
        (void)enc_head.add_record_tree(
            s_head, pub_head.serialize_canonical(), [s_head](record_v3::StreamKind k) -> std::optional<std::size_t> {
                return k == record_v3::StreamKind::Run ? std::optional<std::size_t>(s_head) : std::nullopt;
            });
        const auto new_seg_head = record_v3::encode_segment(
            dec_head.header.profile_id, dec_head.header.index_in_frame, enc_head.finish().at(s_head), codec.profiles(),
            codec.rules());
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + baseline.main_run_id + ",seq=" + std::to_string(main_head_seq),
            "run_ordinal = ? AND sequence = ?", args_head, new_seg_head.header, new_seg_head.body, true, std::nullopt,
            out.records);
        update_scalar_col_recorded(
            db, "run_ref", "run=" + baseline.main_run_id, "head_id", SqlValue::text_val(j_head.id), "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "corrupt.TakeoverLineage") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(peer_run_ord)), SqlValue::int_val(2)};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
        const auto dec  = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        const auto seg1 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), peer_run_ord, 1);
        });

        const auto tk = transition::prepare_takeover(
            baseline.owner_scope, baseline.peer_run_id, seg1.journal().id, seg1.journal().continuation.fence,
            seg1.run(), seg1.journal(), std::nullopt);
        if (!tk.has_value()) {
            throw std::runtime_error("prepare_takeover failed on corpus-peer");
        }
        const auto next_seg = encode_takeover_style_run_segment(
            db, codec, peer_run_ord, 2, dec.header.profile_id, dec.header.index_in_frame, tk->run_record,
            tk->journal_record);
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + baseline.peer_run_id + ",seq=2", "run_ordinal = ? AND sequence = ?", args,
            next_seg.header, next_seg.body, true, std::nullopt, out.records);
        update_scalar_col_recorded(
            db, "run_ref", "run=" + baseline.peer_run_id, "head_id", SqlValue::text_val(tk->journal_record.id),
            "run_ordinal = ?", {SqlValue::int_val(static_cast<std::int64_t>(peer_run_ord))}, out.records);
        update_scalar_col_recorded(
            db, "run_ref", "run=" + baseline.peer_run_id, "fence",
            SqlValue::int_val(static_cast<std::int64_t>(tk->journal_record.continuation.fence)), "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(peer_run_ord))}, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "corrupt.IndexRowRecord") {
        const auto seg1     = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), cap_run_ord, 1);
        });
        const auto cap_args = {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord))};
        update_scalar_col_recorded(
            db, "capsule_index", "run=" + cap_run_id, "sequence", SqlValue::int_val(1), "run_ordinal = ?", cap_args,
            out.records);
        update_scalar_col_recorded(
            db, "run_ref", "run=" + cap_run_id, "sequence", SqlValue::int_val(1), "run_ordinal = ?", cap_args,
            out.records);
        update_scalar_col_recorded(
            db, "run_ref", "run=" + cap_run_id, "head_id", SqlValue::text_val(seg1.journal().id), "run_ordinal = ?",
            cap_args, out.records);
        delete_rows_recorded(
            db, "run_segment", "sequence", "owner_ordinal = ? AND run_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(cap_owner_ord)),
             SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord)), SqlValue::int_val(2)},
            out.records);
        out.poison_hook.table = "capsule_index";
        return out;
    }

    if (cid == "corrupt.PeerSubject") {
        const auto peer_r_args = {SqlValue::int_val(static_cast<std::int64_t>(peer_run_ord)), SqlValue::int_val(2)};
        const auto peer_l_args = {SqlValue::int_val(static_cast<std::int64_t>(peer_lin_ord)), SqlValue::int_val(2)};
        const auto r_orig = read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", peer_r_args);
        const auto l_orig =
            read_segment_row_blobs(db, "lineage_segment", "lineage_ordinal = ? AND sequence = ?", peer_l_args);
        const auto r_dec = record_v3::decode_segment(r_orig, codec.profiles(), codec.rules());
        const auto l_dec = record_v3::decode_segment(l_orig, codec.profiles(), codec.rules());

        const auto r_seg2 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), peer_run_ord, 2);
        });
        const auto l_seg1 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_lineage_segment(scoped_layout, codec.env(), peer_lin_ord, 1);
        });
        const auto& prev_h = *l_seg1.head;
        const std::string fake_root = "corpus-unregistered-root";
        const auto        bad_lin   = ProgramRunLineage::create(ProgramRunLineageData{
            baseline.owner_scope, program_run_lineage_id(baseline.owner_scope, fake_root), fake_root,
            prev_h.active_generation(), prev_h.active_generation_id(), r_seg2.run().id(), r_seg2.journal().id,
            r_seg2.journal().remaining_budget, r_seg2.journal().inflight_reservation, prev_h.id(),
            prev_h.created_at_ms(), r_seg2.run().updated_at_ms()});

        auto pub_copy        = *r_seg2.publication;
        pub_copy.run_lineage = bad_lin;

        record_v3::StreamScope l_scope =
            scope_for_existing_segment(db, codec, record_v3::StreamKind::Lineage, peer_lin_ord, 2);
        record_v3::StreamScope r_scope =
            scope_for_existing_segment(db, codec, record_v3::StreamKind::Run, peer_run_ord, 2);
        record_v3::TransactionEncoder enc(record_v3::RecordLimits{codec.rules().max_depth});
        const std::size_t             l_idx = enc.add_segment(std::move(l_scope));
        const std::size_t             r_idx = enc.add_segment(std::move(r_scope));
        (void)enc.add_record_tree(
            r_idx, pub_copy.serialize_canonical(), [&](record_v3::StreamKind kind) -> std::optional<std::size_t> {
                if (kind == record_v3::StreamKind::Run) return r_idx;
                if (kind == record_v3::StreamKind::Lineage) return l_idx;
                return std::nullopt;
            });
        const auto encoded_all = enc.finish();
        const auto next_l_seg  = record_v3::encode_segment(
            l_dec.header.profile_id, l_dec.header.index_in_frame, encoded_all.at(l_idx), codec.profiles(),
            codec.rules());
        const auto next_r_seg = record_v3::encode_segment(
            r_dec.header.profile_id, r_dec.header.index_in_frame, encoded_all.at(r_idx), codec.profiles(),
            codec.rules());
        const std::string new_peers = record_v3::encode_transaction_peers(
            std::vector<record_v3::TransactionPeer>{{record_v3::StreamKind::Lineage, peer_lin_ord, 2}});

        update_segment_blobs_recorded(
            db, "lineage_segment", "lineage=" + baseline.peer_lineage_id + ",seq=2",
            "lineage_ordinal = ? AND sequence = ?", peer_l_args, next_l_seg.header, next_l_seg.body, false,
            std::nullopt, out.records);
        update_scalar_col_recorded(
            db, "lineage_ref", "lineage=" + baseline.peer_lineage_id, "head_id", SqlValue::text_val(bad_lin.id()),
            "lineage_ordinal = ?", {SqlValue::int_val(static_cast<std::int64_t>(peer_lin_ord))}, out.records);
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + baseline.peer_run_id + ",seq=2", "run_ordinal = ? AND sequence = ?",
            peer_r_args, next_r_seg.header, next_r_seg.body, true, new_peers, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "sqlite_error.UnknownFormatVersion") {
        update_scalar_col_recorded(
            db, "store_header", "id=1", "format_version", SqlValue::int_val(schema::kFormatVersion + 1), "id = ?",
            {SqlValue::int_val(schema::kStoreHeaderRowId)}, out.records);
        out.poison_hook.table = "store_header";
        return out;
    }

    if (cid == "sqlite_error.UnknownMetadataVersion") {
        update_scalar_col_recorded(
            db, "store_header", "id=1", "metadata_version", SqlValue::int_val(schema::kMetadataVersion + 1), "id = ?",
            {SqlValue::int_val(schema::kStoreHeaderRowId)}, out.records);
        out.poison_hook.table = "store_header";
        return out;
    }

    if (cid == "sqlite_error.CorruptStoreHeader") {
        delete_rows_recorded(
            db, "store_header", "id", "id = ?", {SqlValue::int_val(schema::kStoreHeaderRowId)}, out.records);
        out.poison_hook.table = "store_header";
        return out;
    }

    if (cid == "sqlite_error.CodecProfileMismatch") {
        const std::int64_t max_pid = query_scalar(db, "SELECT MAX(profile_id) FROM codec_profile;").i64;
        update_scalar_col_recorded(
            db, "codec_profile", "profile_id=" + std::to_string(max_pid), "profile_id",
            SqlValue::int_val(max_pid + 10), "profile_id = ?", {SqlValue::int_val(max_pid)}, out.records);
        out.poison_hook.table = "codec_profile";
        return out;
    }

    if (cid == "sqlite_error.DualStreamLayout") {
        const std::string j_text = baseline.main_head_publication->journal_record.serialize_canonical();
        const std::string r_text = baseline.main_head_publication->run_record.serialize_canonical();
        const std::string p_text = baseline.main_head_publication->serialize_canonical();
        exec_bound(
            db,
            "INSERT INTO program_transition_run_heads_v2("
            "owner_scope, run_id, run_record_bytes, journal_record_bytes, migration_plan_bytes, last_publication_bytes) "
            "VALUES(?, ?, ?, ?, NULL, ?);",
            {SqlValue::text_val(baseline.owner_scope), SqlValue::text_val(baseline.main_run_id),
             SqlValue::blob_val(r_text), SqlValue::blob_val(j_text), SqlValue::blob_val(p_text)});
        out.records.push_back(MutationRecord{
            "program_transition_run_heads_v2", "owner=" + baseline.owner_scope + ",run=" + baseline.main_run_id,
            "run_id", "absent", baseline.main_run_id});
        out.poison_hook.table = "run_ref";
        return out;
    }

    if (cid == "sqlite_error.StageRefused") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(lease_run_ord)), SqlValue::int_val(2)};
        std::optional<std::string> peers;
        const record_v3::Segment   head_seg =
            read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args, &peers);
        exec_bound(
            db,
            "INSERT INTO run_segment(owner_ordinal, run_ordinal, sequence, header, body, peers) "
            "VALUES(?, ?, ?, ?, ?, ?);",
            {SqlValue::int_val(static_cast<std::int64_t>(main_owner_ord)),
             SqlValue::int_val(static_cast<std::int64_t>(lease_run_ord)), SqlValue::int_val(3),
             SqlValue::blob_val(head_seg.header), SqlValue::blob_val(head_seg.body),
             peers.has_value() ? SqlValue::blob_val(*peers) : SqlValue::null_val()});
        out.records.push_back(MutationRecord{
            "run_segment", "run_ord=" + std::to_string(lease_run_ord) + ",seq=3", "sequence", "absent", "3"});
        out.poison_hook = make_segment_header_poison(
            "run_segment", "run_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(lease_run_ord)), SqlValue::int_val(3)});
        return out;
    }

    if (cid == "verdict.RunLineageOrdinalSet") {
        const std::uint64_t unstarted_run_ord = find_run_ord(db, main_owner_ord, baseline.unstarted_child_run_id);
        update_scalar_col_recorded(
            db, "run", "run=" + baseline.unstarted_child_run_id, "lineage_ordinal",
            SqlValue::int_val(static_cast<std::int64_t>(peer_lin_ord)), "ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(unstarted_run_ord))}, out.records);
        out.poison_hook.table     = "run";
        out.poison_hook.cache_key = "run_lineage_ord_set:" + std::to_string(unstarted_run_ord);
        out.poison_hook.apply_poison = [unstarted_run_ord](const std::filesystem::path& pdb) {
            RawRwDb prw(pdb);
            exec_sql(prw.get(), "PRAGMA foreign_keys = OFF;");
            exec_bound(
                prw.get(), "UPDATE run SET lineage_ordinal = -99 WHERE ordinal = ?;",
                {SqlValue::int_val(static_cast<std::int64_t>(unstarted_run_ord))});
        };
        return out;
    }

    if (cid == "verdict.SegmentKeyTaken") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(main_head_seq))};
        std::optional<std::string> peers;
        const record_v3::Segment   head_seg =
            read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args, &peers);
        exec_bound(
            db,
            "INSERT INTO run_segment(owner_ordinal, run_ordinal, sequence, header, body, peers) "
            "VALUES(?, ?, ?, ?, ?, ?);",
            {SqlValue::int_val(static_cast<std::int64_t>(main_owner_ord)),
             SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
             SqlValue::int_val(static_cast<std::int64_t>(main_head_seq + 1)), SqlValue::blob_val(head_seg.header),
             SqlValue::blob_val(head_seg.body),
             peers.has_value() ? SqlValue::blob_val(*peers) : SqlValue::null_val()});
        out.records.push_back(MutationRecord{
            "run_segment", "run=" + baseline.main_run_id + ",seq=" + std::to_string(main_head_seq + 1), "sequence",
            "absent", std::to_string(main_head_seq + 1)});
        out.poison_hook = make_segment_header_poison(
            "run_segment", "run_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
             SqlValue::int_val(static_cast<std::int64_t>(main_head_seq + 1))});
        return out;
    }

    if (cid == "verdict.UniqueKeyTaken") {
        const std::string unstarted_lin_id =
            program_run_lineage_id(baseline.owner_scope, baseline.unstarted_child_run_id);
        const std::int64_t new_lin_ord = query_scalar(db, "SELECT MAX(ordinal) + 1 FROM lineage;").i64;
        exec_bound(
            db, "INSERT INTO lineage(ordinal, owner_ordinal, lineage_id) VALUES(?, ?, ?);",
            {SqlValue::int_val(new_lin_ord), SqlValue::int_val(static_cast<std::int64_t>(main_owner_ord)),
             SqlValue::text_val(unstarted_lin_id)});
        const record_v3::Segment src_seg = read_segment_row_blobs(
            db, "lineage_segment", "lineage_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord)), SqlValue::int_val(1)});
        exec_bound(
            db, schema::kInsertLineageSegmentSql,
            {SqlValue::int_val(static_cast<std::int64_t>(main_owner_ord)), SqlValue::int_val(new_lin_ord),
             SqlValue::int_val(2), SqlValue::null_val(), SqlValue::blob_val(src_seg.header),
             SqlValue::blob_val(src_seg.body), SqlValue::null_val()});
        exec_bound(
            db, schema::kInsertGenerationIndexSql,
            {SqlValue::int_val(static_cast<std::int64_t>(main_owner_ord)), SqlValue::int_val(new_lin_ord),
             SqlValue::int_val(1), SqlValue::int_val(2), SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
             SqlValue::int_val(1)});
        out.records.push_back(MutationRecord{
            "generation_index", "lineage=" + unstarted_lin_id + ",gen=1", "generation", "absent", "1"});
        out.poison_hook.table     = "generation_index";
        out.poison_hook.cache_key = "unique_key_taken:generation:" + std::to_string(new_lin_ord);
        out.poison_hook.apply_poison = [main_owner_ord, new_lin_ord](const std::filesystem::path& pdb) {
            RawRwDb prw(pdb);
            exec_sql(prw.get(), "PRAGMA foreign_keys = OFF;");
            exec_bound(
                prw.get(),
                "UPDATE generation_index SET run_segment_sequence = ? "
                "WHERE owner_ordinal = ? AND lineage_ordinal = ? AND generation_ordinal = 1;",
                {SqlValue::int_val(999999), SqlValue::int_val(static_cast<std::int64_t>(main_owner_ord)),
                 SqlValue::int_val(new_lin_ord)});
        };
        return out;
    }

    // Header-level & segment-frame operators on corpus-main run_segment
    if (cid == "record_error.Truncated" || cid == "record_error.NonMinimalHead" ||
        cid == "record_error.IndefiniteLength" || cid == "record_error.ReservedAdditionalInfo" ||
        cid == "record_error.UnsupportedSimpleValue" || cid == "record_error.UnsupportedTag" ||
        cid == "record_error.TrailingBytes" || cid == "record_error.BadHeader" ||
        cid == "record_error.UnknownProfile" || cid == "record_error.BodyTooLarge" ||
        cid == "record_error.BodyLengthMismatch" || cid == "record_error.EntryCountMismatch" ||
        cid == "record_error.BadFramePosition") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(main_head_seq))};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
        record_v3::SegmentHeader hdr = record_v3::decode_segment_header(orig.header);
        std::string              new_hdr;
        if (cid == "record_error.Truncated") {
            new_hdr = std::string("\x84", 1);
        } else if (cid == "record_error.NonMinimalHead") {
            new_hdr = std::string("\x84\x18\x00\x00\x00\x00", 6);
        } else if (cid == "record_error.IndefiniteLength") {
            new_hdr = std::string("\x9f\xff", 2);
        } else if (cid == "record_error.ReservedAdditionalInfo") {
            new_hdr = std::string("\x84\x1c\x00\x00\x00", 5);
        } else if (cid == "record_error.UnsupportedSimpleValue") {
            new_hdr = std::string("\x84\xf0\x00\x00\x00", 5);
        } else if (cid == "record_error.UnsupportedTag") {
            new_hdr = std::string("\xc0", 1) + orig.header;
        } else if (cid == "record_error.TrailingBytes") {
            new_hdr = orig.header + std::string("\x00", 1);
        } else if (cid == "record_error.BadHeader") {
            record_v3::cbor_append_array_head(new_hdr, 3);
            record_v3::cbor_append_uint(new_hdr, hdr.profile_id);
            record_v3::cbor_append_uint(new_hdr, hdr.index_in_frame);
            record_v3::cbor_append_uint(new_hdr, hdr.entry_count);
        } else if (cid == "record_error.UnknownProfile") {
            hdr.profile_id = 99;
            new_hdr        = record_v3::encode_segment_header(hdr);
        } else if (cid == "record_error.BodyTooLarge") {
            hdr.body_length = codec.rules().max_body_bytes + 1;
            new_hdr         = record_v3::encode_segment_header(hdr);
        } else if (cid == "record_error.BodyLengthMismatch") {
            hdr.body_length += 1;
            new_hdr = record_v3::encode_segment_header(hdr);
        } else if (cid == "record_error.EntryCountMismatch") {
            hdr.entry_count += 1;
            new_hdr = record_v3::encode_segment_header(hdr);
        } else if (cid == "record_error.BadFramePosition") {
            hdr.index_in_frame = 99;
            new_hdr            = record_v3::encode_segment_header(hdr);
        }
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + baseline.main_run_id + ",seq=" + std::to_string(main_head_seq),
            "run_ordinal = ? AND sequence = ?", args, new_hdr, std::nullopt, false, std::nullopt, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "record_error.UnknownContainerVersion" || cid == "record_error.UnknownCodec" ||
        cid == "record_error.UnknownFieldTableVersion") {
        const std::string col = (cid == "record_error.UnknownContainerVersion") ? "container_version"
                              : (cid == "record_error.UnknownCodec")            ? "codec_id"
                                                                                : "field_table_version";
        update_scalar_col_recorded(
            db, "codec_profile", "profile_id=0", col, SqlValue::int_val(99), "profile_id = 0", {}, out.records);
        out.poison_hook.table = "codec_profile";
        return out;
    }

    if (cid == "record_error.BadProfile") {
        const std::uint64_t frame_start_seq = main_head_seq - 1;
        const auto          args = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                                    SqlValue::int_val(static_cast<std::int64_t>(frame_start_seq))};
        const auto          orig = read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
        record_v3::SegmentHeader hdr     = record_v3::decode_segment_header(orig.header);
        const std::uint64_t      alt_pid = static_cast<std::uint64_t>(
            query_scalar(db, "SELECT profile_id FROM codec_profile WHERE profile_id != ? ORDER BY profile_id LIMIT 1;",
                         {SqlValue::int_val(static_cast<std::int64_t>(hdr.profile_id))})
                .i64);
        hdr.profile_id = alt_pid;
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + baseline.main_run_id + ",seq=" + std::to_string(frame_start_seq),
            "run_ordinal = ? AND sequence = ?", args, record_v3::encode_segment_header(hdr), std::nullopt, false,
            std::nullopt, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "record_error.BadEntry") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(main_head_seq))};
        const auto orig = read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
        record_v3::SegmentHeader hdr = record_v3::decode_segment_header(orig.header);
        std::string              bad_body;
        record_v3::cbor_append_array_head(bad_body, 3);
        record_v3::cbor_append_uint(bad_body, 1);
        record_v3::cbor_append_uint(bad_body, 1);
        record_v3::cbor_append_null(bad_body);
        hdr.entry_count = 1;
        hdr.body_length = bad_body.size();
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + baseline.main_run_id + ",seq=" + std::to_string(main_head_seq),
            "run_ordinal = ? AND sequence = ?", args, record_v3::encode_segment_header(hdr), bad_body, false,
            std::nullopt, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "record_error.FrameBroken") {
        const std::uint64_t frame_start_seq = main_head_seq - 1;
        delete_rows_recorded(
            db, "run_segment", "sequence", "run_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
             SqlValue::int_val(static_cast<std::int64_t>(frame_start_seq))},
            out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "record_error.UnknownFormat" || cid == "record_error.DepthExceeded" ||
        cid == "record_error.UnsortedMapKeys" || cid == "record_error.UnsupportedFloat" ||
        cid == "record_error.WrongTargetFormat" || cid == "record_error.BadReference") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(main_head_seq))};
        const auto orig = read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
        const auto dec  = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        auto       entries = dec.entries;
        const auto& sdata  = record_v3::schema_data();
        const std::size_t max_d = codec.rules().max_depth;

        if (cid == "record_error.UnknownFormat") {
            const std::size_t ei = find_entry_index_by_format(entries, detail::kEventFormat);
            entries[ei].format_code = 888;
        } else if (cid == "record_error.DepthExceeded" || cid == "record_error.UnsortedMapKeys" ||
                   cid == "record_error.UnsupportedFloat") {
            const std::size_t ei  = find_entry_index_by_format(entries, detail::kEventFormat);
            const auto        fc  = static_cast<std::uint32_t>(entries[ei].format_code);
            const auto        ver = static_cast<std::uint32_t>(entries[ei].storage_schema_version);
            const std::size_t slot = find_non_envelope_slot(sdata, fc, ver, "payload");
            std::string       bad_item;
            if (cid == "record_error.DepthExceeded") {
                for (std::size_t d = 0; d <= max_d + 1; ++d) {
                    record_v3::cbor_append_array_head(bad_item, 1);
                }
                record_v3::cbor_append_null(bad_item);
            } else if (cid == "record_error.UnsortedMapKeys") {
                record_v3::cbor_append_map_head(bad_item, 2);
                record_v3::cbor_append_text(bad_item, "b");
                record_v3::cbor_append_uint(bad_item, 1);
                record_v3::cbor_append_text(bad_item, "a");
                record_v3::cbor_append_uint(bad_item, 2);
            } else {
                record_v3::cbor_append_float64(bad_item, std::numeric_limits<double>::quiet_NaN());
            }
            entries[ei].tuple = replace_tuple_slot(entries[ei].tuple, slot, bad_item, max_d + 4);
        } else {
            const std::size_t pub_ei = find_entry_index_by_format(entries, detail::kTransitionPublicationFormat);
            const std::size_t j_ei   = find_entry_index_by_format(entries, detail::kJournalRecordFormat);
            const auto        fc     = static_cast<std::uint32_t>(entries[pub_ei].format_code);
            const auto        ver    = static_cast<std::uint32_t>(entries[pub_ei].storage_schema_version);
            const std::size_t slot   = find_non_envelope_slot(sdata, fc, ver, "run_record");
            std::string       bad_ref;
            if (cid == "record_error.WrongTargetFormat") {
                record_v3::cbor_append_bytes(bad_ref, *entries[j_ei].own_id);
            } else {
                record_v3::cbor_append_bytes(bad_ref, std::string(16, '\x22'));
            }
            entries[pub_ei].tuple = replace_tuple_slot(entries[pub_ei].tuple, slot, bad_ref, max_d);
        }

        const auto next_seg =
            (cid == "record_error.DepthExceeded")
                ? encode_raw_segment_bypass(dec.header, entries)
                : record_v3::encode_segment(
                      dec.header.profile_id, dec.header.index_in_frame, entries, codec.profiles(), codec.rules());
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + baseline.main_run_id + ",seq=" + std::to_string(main_head_seq),
            "run_ordinal = ? AND sequence = ?", args, next_seg.header, next_seg.body, false, std::nullopt,
            out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "record_error.MissingReference" || cid == "record_error.BadPeers") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(main_head_seq))};
        std::optional<std::string> next_peers;
        if (cid == "record_error.BadPeers") {
            std::string empty_arr;
            record_v3::cbor_append_array_head(empty_arr, 0);
            next_peers = std::move(empty_arr);
        }
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + baseline.main_run_id + ",seq=" + std::to_string(main_head_seq),
            "run_ordinal = ? AND sequence = ?", args, std::nullopt, std::nullopt, true, next_peers, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "record_error.AmbiguousReference") {
        const auto peer_l_args = {SqlValue::int_val(static_cast<std::int64_t>(peer_lin_ord)), SqlValue::int_val(2)};
        const auto main_l_args = {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord)), SqlValue::int_val(2)};
        const auto peer_r_args = {SqlValue::int_val(static_cast<std::int64_t>(peer_run_ord)), SqlValue::int_val(2)};
        const auto src_lin_seg =
            read_segment_row_blobs(db, "lineage_segment", "lineage_ordinal = ? AND sequence = ?", peer_l_args);
        const auto src_lin_dec = record_v3::decode_segment(src_lin_seg, codec.profiles(), codec.rules());
        const auto dst_lin_seg =
            read_segment_row_blobs(db, "lineage_segment", "lineage_ordinal = ? AND sequence = ?", main_l_args);
        const auto dst_lin_dec = record_v3::decode_segment(dst_lin_seg, codec.profiles(), codec.rules());

        const auto cloned_lin = record_v3::encode_segment(
            dst_lin_dec.header.profile_id, dst_lin_dec.header.index_in_frame, src_lin_dec.entries, codec.profiles(),
            codec.rules());
        const std::string ambig_peers = record_v3::encode_transaction_peers(std::vector<record_v3::TransactionPeer>{
            {record_v3::StreamKind::Lineage, main_lin_ord, 2},
            {record_v3::StreamKind::Lineage, peer_lin_ord, 2},
        });
        update_segment_blobs_recorded(
            db, "lineage_segment", "lineage=" + baseline.main_lineage_id + ",seq=2",
            "lineage_ordinal = ? AND sequence = ?", main_l_args, cloned_lin.header, cloned_lin.body, false,
            std::nullopt, out.records);
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + baseline.peer_run_id + ",seq=2", "run_ordinal = ? AND sequence = ?",
            peer_r_args, std::nullopt, std::nullopt, true, ambig_peers, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "record_error.DuplicateEntry") {
        const auto args1 = {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord)), SqlValue::int_val(1)};
        const auto args2 = {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord)), SqlValue::int_val(2)};
        const auto orig1 = read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args1);
        const auto orig2 = read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args2);
        const auto dec1  = record_v3::decode_segment(orig1, codec.profiles(), codec.rules());
        const auto dec2  = record_v3::decode_segment(orig2, codec.profiles(), codec.rules());
        const auto seg1  = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), eff_run_ord, 1);
        });
        if (!seg1.publication.has_value()) {
            throw std::runtime_error("effect run segment 1 missing publication");
        }
        auto pub1_alt = memory_v3::with_run_data(*seg1.publication, [](ProgramRunRecordData& data) {
            data.invocation.idempotency_key = "altered-idem-key";
        });
        record_v3::StreamScope scope1;
        scope1.kind     = record_v3::StreamKind::Run;
        scope1.sequence = 1;
        record_v3::TransactionEncoder enc1(record_v3::RecordLimits{codec.rules().max_depth});
        const std::size_t             s1_idx = enc1.add_segment(std::move(scope1));
        (void)enc1.add_record_tree(
            s1_idx, pub1_alt.serialize_canonical(), [s1_idx](record_v3::StreamKind s) -> std::optional<std::size_t> {
                return s == record_v3::StreamKind::Run ? std::optional<std::size_t>(s1_idx) : std::nullopt;
            });
        const auto next_seg1 = record_v3::encode_segment(
            dec1.header.profile_id, 0, enc1.finish().at(s1_idx), codec.profiles(), codec.rules());

        auto              entries2 = dec2.entries;
        const std::size_t inv_ei   = find_entry_index_by_format(dec1.entries, detail::kRunInvocationFormat);
        entries2.push_back(dec1.entries[inv_ei]);
        const auto next_seg2 = record_v3::encode_segment(
            dec2.header.profile_id, dec2.header.index_in_frame, entries2, codec.profiles(), codec.rules());

        update_segment_blobs_recorded(
            db, "run_segment", "run=" + eff_run_id + ",seq=1", "run_ordinal = ? AND sequence = ?", args1,
            next_seg1.header, next_seg1.body, false, std::nullopt, out.records);
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + eff_run_id + ",seq=2", "run_ordinal = ? AND sequence = ?", args2,
            next_seg2.header, next_seg2.body, false, std::nullopt, out.records);
        out.poison_hook = make_segment_header_poison(
            "run_segment", "run_ordinal = ? AND sequence = ?", std::vector<SqlValue>(args1));
        return out;
    }

    if (cid == "record_error.UnusedPeer") {
        const std::uint64_t cap_head_seq =
            static_cast<std::uint64_t>(query_scalar(db, "SELECT sequence FROM run_ref WHERE run_ordinal = ?;",
                                                    {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord))})
                                           .i64);
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(cap_head_seq))};
        const std::string unused_peers = record_v3::encode_transaction_peers(
            std::vector<record_v3::TransactionPeer>{{record_v3::StreamKind::Lineage, main_lin_ord, 1}});
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + cap_run_id + ",seq=" + std::to_string(cap_head_seq),
            "run_ordinal = ? AND sequence = ?", args, std::nullopt, std::nullopt, true, unused_peers, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "digest.effect_id_index.names_nothing") {
        const std::string absent_digest = SqliteStoreShadowAccess::sha256_bytes("corpus-absent-effect-digest");
        update_scalar_col_recorded(
            db, "effect_id_index", "run=" + eff_run_id, "digest", SqlValue::blob_val(absent_digest),
            "run_ordinal = ?", {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord))}, out.records);
        out.poison_hook.table = "effect_id_index";
        return out;
    }

    if (cid == "digest.synthesis_head_index.names_nothing") {
        std::string        syn_owner;
        const std::string  syn_run_id  = find_synthesis_run_id(db, syn_owner);
        const std::uint64_t syn_run_ord = find_run_ord(db, find_owner_ord(db, syn_owner), syn_run_id);
        const std::string  absent_digest = SqliteStoreShadowAccess::sha256_bytes("corpus-absent-synth-digest");
        update_scalar_col_recorded(
            db, "synthesis_head_index", "run=" + syn_run_id, "digest", SqlValue::blob_val(absent_digest),
            "run_ordinal = ?", {SqlValue::int_val(static_cast<std::int64_t>(syn_run_ord))}, out.records);
        out.poison_hook.table = "synthesis_head_index";
        return out;
    }

    if (cid == "digest.capsule_index.names_nothing") {
        const std::string absent_digest = SqliteStoreShadowAccess::sha256_bytes("corpus-absent-capsule-digest");
        update_scalar_col_recorded(
            db, "capsule_index", "run=" + cap_run_id, "digest", SqlValue::blob_val(absent_digest), "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord))}, out.records);
        out.poison_hook.table = "capsule_index";
        return out;
    }

    throw std::runtime_error("unhandled ref/segment/index corpus case: " + cid);
}

inline AppliedCorpusMutation apply_coupled_mutation(const CleanCorpusStore&      baseline,
                                                    const CorpusCaseDescriptor&  desc,
                                                    const std::filesystem::path& db_path) {
    using namespace detail_ref_seg;
    RawRwDb           rw(db_path);
    sqlite3*          db = rw.get();
    const SqliteV3Codec codec(db, record_v3::schema_data().configuration, false);
    const SqliteLayoutSource source(db);
    AppliedCorpusMutation    out;

    const std::uint64_t main_owner_ord = find_owner_ord(db, baseline.owner_scope);
    const std::uint64_t main_run_ord   = find_run_ord(db, main_owner_ord, baseline.main_run_id);
    const std::uint64_t main_lin_ord   = find_lineage_ord(db, main_owner_ord, baseline.main_lineage_id);
    const std::uint64_t child_run_ord  = find_run_ord(db, main_owner_ord, baseline.child_run_id);
    const std::uint64_t child_lin_ord  = find_lineage_ord(db, main_owner_ord, baseline.child_lineage_id);

    const std::string& cid = desc.case_id;

    if (cid == "coupled.segment_and_index.effect_id") {
        std::string        eff_owner;
        const std::string  eff_run_id  = find_effect_run_id(db, eff_owner);
        const std::uint64_t eff_run_ord = find_run_ord(db, find_owner_ord(db, eff_owner), eff_run_id);
        const std::int64_t  head_seq =
            query_scalar(db, "SELECT sequence FROM run_ref WHERE run_ordinal = ?;",
                         {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord))})
                .i64;
        delete_rows_recorded(
            db, "run_segment", "sequence", "run_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord)), SqlValue::int_val(head_seq)}, out.records);
        delete_rows_recorded(
            db, "effect_id_index", "digest", "run_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord)), SqlValue::int_val(head_seq)}, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "coupled.segment_and_index.synthesis_head") {
        std::string        syn_owner;
        const std::string  syn_run_id  = find_synthesis_run_id(db, syn_owner);
        const std::uint64_t syn_run_ord = find_run_ord(db, find_owner_ord(db, syn_owner), syn_run_id);
        delete_rows_recorded(
            db, "run_segment", "sequence", "run_ordinal = ? AND sequence = 1",
            {SqlValue::int_val(static_cast<std::int64_t>(syn_run_ord))}, out.records);
        delete_rows_recorded(
            db, "synthesis_head_index", "digest", "run_ordinal = ? AND sequence = 1",
            {SqlValue::int_val(static_cast<std::int64_t>(syn_run_ord))}, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "coupled.segment_and_index.capsule") {
        std::string        cap_owner;
        const std::string  cap_run_id  = find_capsule_run_id(db, cap_owner);
        const std::uint64_t cap_run_ord = find_run_ord(db, find_owner_ord(db, cap_owner), cap_run_id);
        const std::int64_t  head_seq =
            query_scalar(db, "SELECT sequence FROM run_ref WHERE run_ordinal = ?;",
                         {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord))})
                .i64;
        delete_rows_recorded(
            db, "run_segment", "sequence", "run_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord)), SqlValue::int_val(head_seq)}, out.records);
        delete_rows_recorded(
            db, "capsule_index", "digest", "run_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord)), SqlValue::int_val(head_seq)}, out.records);
        out.poison_hook.table = "run_segment";
        return out;
    }

    if (cid == "coupled.segment_and_index.generation") {
        delete_rows_recorded(
            db, "lineage_segment", "sequence", "lineage_ordinal = ? AND sequence = 1",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        delete_rows_recorded(
            db, "generation_index", "generation_ordinal", "lineage_ordinal = ? AND generation_ordinal = 1",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        out.poison_hook.table = "lineage_segment";
        return out;
    }

    if (cid == "coupled.segment_and_index.child") {
        const std::int64_t rel_head_seq =
            query_scalar(db, "SELECT sequence FROM relation_ref WHERE parent_run_ordinal = ?;",
                         {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))})
                .i64;
        delete_rows_recorded(
            db, "relation_segment", "sequence", "parent_run_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)), SqlValue::int_val(rel_head_seq)}, out.records);
        delete_rows_recorded(
            db, "child_index", "sequence", "parent_run_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)), SqlValue::int_val(rel_head_seq)}, out.records);
        out.poison_hook.table = "relation_segment";
        return out;
    }

    if (cid == "coupled.stream_rows.child_run") {
        delete_rows_recorded(
            db, "run_segment", "sequence", "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(child_run_ord))}, out.records);
        delete_rows_recorded(
            db, "run_ref", "run_ordinal", "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(child_run_ord))}, out.records);
        delete_rows_recorded(
            db, "lineage_segment", "sequence", "lineage_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(child_lin_ord))}, out.records);
        delete_rows_recorded(
            db, "lineage_ref", "lineage_ordinal", "lineage_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(child_lin_ord))}, out.records);
        delete_rows_recorded(
            db, "generation_index", "generation_ordinal", "lineage_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(child_lin_ord))}, out.records);
        out.poison_hook.table = "run_ref";
        return out;
    }

    if (cid == "coupled.stream_rows.main_lineage") {
        delete_rows_recorded(
            db, "lineage_segment", "sequence", "lineage_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        delete_rows_recorded(
            db, "lineage_ref", "lineage_ordinal", "lineage_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        delete_rows_recorded(
            db, "generation_index", "generation_ordinal", "lineage_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        out.poison_hook.table = "lineage_ref";
        return out;
    }

    if (cid == "coupled.stream_rows.main_relation") {
        delete_rows_recorded(
            db, "relation_segment", "sequence", "parent_run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        delete_rows_recorded(
            db, "relation_ref", "parent_run_ordinal", "parent_run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        delete_rows_recorded(
            db, "child_index", "sequence", "parent_run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        out.poison_hook.table = "relation_ref";
        return out;
    }

    if (cid == "coupled.stream_rows.effect_run") {
        std::string        eff_owner;
        const std::string  eff_run_id  = find_effect_run_id(db, eff_owner);
        const std::uint64_t eff_run_ord = find_run_ord(db, find_owner_ord(db, eff_owner), eff_run_id);
        delete_rows_recorded(
            db, "run_segment", "sequence", "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord))}, out.records);
        delete_rows_recorded(
            db, "run_ref", "run_ordinal", "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord))}, out.records);
        delete_rows_recorded(
            db, "effect_id_index", "digest", "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord))}, out.records);
        out.poison_hook.table = "run_ref";
        return out;
    }

    if (cid == "coupled.ref_and_lineage.rollback_refs_keep_segments") {
        const auto run1 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), main_run_ord, 1);
        });
        const auto lin1 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_lineage_segment(scoped_layout, codec.env(), main_lin_ord, 1);
        });
        update_scalar_col_recorded(
            db, "run_ref", "run=" + baseline.main_run_id, "sequence", SqlValue::int_val(1), "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        update_scalar_col_recorded(
            db, "run_ref", "run=" + baseline.main_run_id, "head_id", SqlValue::text_val(run1.journal().id),
            "run_ordinal = ?", {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        update_scalar_col_recorded(
            db, "lineage_ref", "lineage=" + baseline.main_lineage_id, "sequence", SqlValue::int_val(1),
            "lineage_ordinal = ?", {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        update_scalar_col_recorded(
            db, "lineage_ref", "lineage=" + baseline.main_lineage_id, "head_id",
            SqlValue::text_val(lin1.head->id()), "lineage_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        out.poison_hook.table = "run_ref";
        return out;
    }

    if (cid == "coupled.ref_and_lineage.split_run_ref_and_lineage_ref") {
        const std::int64_t main_head_seq =
            query_scalar(db, "SELECT sequence FROM run_ref WHERE run_ordinal = ?;",
                         {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))})
                .i64;
        const auto lin1 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_lineage_segment(scoped_layout, codec.env(), main_lin_ord, 1);
        });
        update_scalar_col_recorded(
            db, "run_ref", "run=" + baseline.main_run_id, "sequence", SqlValue::int_val(main_head_seq + 1),
            "run_ordinal = ?", {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        update_scalar_col_recorded(
            db, "lineage_ref", "lineage=" + baseline.main_lineage_id, "sequence", SqlValue::int_val(1),
            "lineage_ordinal = ?", {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        update_scalar_col_recorded(
            db, "lineage_ref", "lineage=" + baseline.main_lineage_id, "head_id",
            SqlValue::text_val(lin1.head->id()), "lineage_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        out.poison_hook.table = "run_ref";
        return out;
    }

    if (cid == "coupled.ref_and_lineage.sever_run_lineage_and_lineage_ref") {
        update_scalar_col_recorded(
            db, "run", "run=" + baseline.main_run_id, "lineage_ordinal", SqlValue::null_val(), "ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, out.records);
        delete_rows_recorded(
            db, "lineage_ref", "lineage_ordinal", "lineage_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, out.records);
        out.poison_hook.table = "run";
        return out;
    }

    throw std::runtime_error("unhandled coupled corpus case: " + cid);
}

}  // namespace neograph::program::detail::sqlite_v3::corpus
