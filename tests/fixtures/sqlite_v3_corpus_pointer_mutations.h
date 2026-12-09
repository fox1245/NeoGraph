#pragma once

#include "sqlite_v3_corpus_ref_segment_mutations.h"

#include <set>
#include <tuple>

namespace neograph::program::detail::sqlite_v3::corpus {

/// Tuple identifying every hashed segment entry: `(table, format_code, version, own_id, tuple_bytes)`.
using HashedRecordFingerprint =
    std::tuple<std::string, std::uint64_t, std::uint64_t, std::string, std::string>;

/// Collects every record entry carrying an `own_id` across all three segment tables so pointer operators
/// can prove every hashed record in the store remained byte-for-byte intact.
inline std::multiset<HashedRecordFingerprint> collect_hashed_record_fingerprints(
    const std::filesystem::path& db_path) {
    using namespace detail_ref_seg;
    RawRwDb           rw(db_path);
    sqlite3*          db = rw.get();
    const SqliteV3Codec codec(db, record_v3::schema_data().configuration, false);

    std::multiset<HashedRecordFingerprint> out;
    for (const std::string_view tbl : {"run_segment", "lineage_segment", "relation_segment"}) {
        const std::string sql = "SELECT header, body FROM " + quote_ident(tbl) + ";";
        StmtHandle        stmt(db, sql);
        while (stmt.step_row()) {
            const SqlValue          hval = read_sql_value(stmt.get(), 0);
            const SqlValue          bval = read_sql_value(stmt.get(), 1);
            const record_v3::Segment seg{hval.bytes, bval.bytes};
            const auto              dec = record_v3::decode_segment(seg, codec.profiles(), codec.rules());
            for (const auto& entry : dec.entries) {
                if (entry.own_id.has_value()) {
                    out.emplace(std::string(tbl), entry.format_code, entry.storage_schema_version,
                                *entry.own_id, entry.tuple);
                }
            }
        }
    }
    return out;
}

namespace detail_ptr {

using namespace detail_ref_seg;

inline void add_pointer_case(std::vector<CorpusCaseDescriptor>& out,
                             std::string_view                   case_id,
                             std::string_view                   op_name,
                             std::string_view                   inv_id) {
    add_inv_case(out, inv_id, op_name);
    out.back().case_id = std::string(case_id);
}

inline PoisonProbeHook make_index_col_poison(std::string_view      table,
                                             std::string_view      col,
                                             std::int64_t          poison_val,
                                             std::string_view      where_sql,
                                             std::vector<SqlValue> args) {
    PoisonProbeHook hook;
    hook.table        = std::string(table);
    hook.apply_poison = [t = std::string(table), c = std::string(col), poison_val, w = std::string(where_sql),
                         a = std::move(args)](const std::filesystem::path& db_path) {
        RawRwDb    rw(db_path);
        exec_sql(rw.get(), "PRAGMA foreign_keys = OFF;");
        StmtHandle stmt(rw.get(), "UPDATE " + quote_ident(t) + " SET " + quote_ident(c) + " = ? WHERE " + w + ";");
        bind_sql_value(rw.get(), stmt.get(), 1, SqlValue::int_val(poison_val));
        int idx = 2;
        for (const auto& arg : a) {
            bind_sql_value(rw.get(), stmt.get(), idx++, arg);
        }
        stmt.step_done();
    };
    return hook;
}

inline std::string encode_tagged_ref(const record_v3::SchemaData& data,
                                     record_v3::StreamKind        kind,
                                     std::uint64_t                seq,
                                     std::string_view             own_id_bytes) {
    const auto* sk = record_v3::find_stream_kind(data, kind);
    if (sk == nullptr) {
        throw std::runtime_error("missing StreamKindEntry in schema_data");
    }
    std::string out;
    record_v3::cbor_append_array_head(out, 3U);
    record_v3::cbor_append_uint(out, sk->code);
    record_v3::cbor_append_uint(out, seq);
    record_v3::cbor_append_bytes(out, own_id_bytes);
    return out;
}

inline AppliedCorpusMutation apply_ref_head_misdirection(sqlite3*                     db,
                                                       const std::string&           table,
                                                       const std::string&           key_label,
                                                       const std::string&           where_sql,
                                                       std::vector<SqlValue>        where_args,
                                                       const std::string&           new_head_id) {
    AppliedCorpusMutation out;
    const std::string     sel =
        "SELECT head_id FROM " + quote_ident(table) + " WHERE " + where_sql + ";";
    StmtHandle q(db, sel);
    int        qi = 1;
    for (const auto& a : where_args) {
        bind_sql_value(db, q.get(), qi++, a);
    }
    if (!q.step_row()) {
        throw std::runtime_error("ref_head query returned no row on " + table);
    }
    const SqlValue old_val = read_sql_value(q.get(), 0);
    const SqlValue new_val = SqlValue::text_val(new_head_id);

    StmtHandle up(db, "UPDATE " + quote_ident(table) + " SET head_id = ? WHERE " + where_sql + ";");
    bind_sql_value(db, up.get(), 1, new_val);
    int ui = 2;
    for (const auto& a : where_args) {
        bind_sql_value(db, up.get(), ui++, a);
    }
    up.step_done();

    out.records.push_back(MutationRecord{
        table, key_label, "head_id", describe_sql_value(old_val), describe_sql_value(new_val)});
    out.poison_hook = make_ref_head_poison(table, where_sql, std::move(where_args));
    return out;
}

inline AppliedCorpusMutation rewrite_pub_slot_and_peers(sqlite3*                         db,
                                                        const SqliteV3Codec&             codec,
                                                        std::uint64_t                    run_ord,
                                                        std::string_view                 run_id,
                                                        std::uint64_t                    seq,
                                                        std::string_view                 slot_field,
                                                        std::string_view                 replacement_cbor,
                                                        bool                             update_peers,
                                                        const std::optional<std::string>& next_peers) {
    AppliedCorpusMutation out;
    const auto            args = {SqlValue::int_val(static_cast<std::int64_t>(run_ord)),
                                  SqlValue::int_val(static_cast<std::int64_t>(seq))};
    const record_v3::Segment orig =
        read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
    const auto  dec     = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
    auto        entries = dec.entries;
    const auto& sdata   = record_v3::schema_data();

    const std::size_t pub_ei = find_entry_index_by_format(entries, detail::kTransitionPublicationFormat);
    const std::size_t slot   = find_non_envelope_slot(
        sdata, static_cast<std::uint32_t>(entries[pub_ei].format_code),
        static_cast<std::uint32_t>(entries[pub_ei].storage_schema_version), slot_field);
    entries[pub_ei].tuple = replace_tuple_slot(
        entries[pub_ei].tuple, slot, replacement_cbor, codec.rules().max_depth);

    const record_v3::Segment next_seg = record_v3::encode_segment(
        dec.header.profile_id, dec.header.index_in_frame, entries, codec.profiles(), codec.rules());
    update_segment_blobs_recorded(
        db, "run_segment", "run=" + std::string(run_id) + ",seq=" + std::to_string(seq),
        "run_ordinal = ? AND sequence = ?", args, next_seg.header, next_seg.body, update_peers, next_peers,
        out.records);
    out.poison_hook = make_segment_header_poison(
        "run_segment", "run_ordinal = ? AND sequence = ?", std::vector<SqlValue>(args));
    return out;
}

}  // namespace detail_ptr

/// Deterministic list of pointer-misdirection operators across refs, index rows, tuple references, and peer tags.
inline const std::vector<CorpusCaseDescriptor>& pointer_misdirection_cases() {
    static const std::vector<CorpusCaseDescriptor> kCases = [] {
        std::vector<CorpusCaseDescriptor> out;
        const std::string pub_ver = std::to_string(ProgramTransitionPublication::STORAGE_SCHEMA_VERSION);
        const std::string j_tgt =
            "record_schema.field.neograph-program-transition-publication.v" + pub_ver + ".journal_record.targets";
        const std::string r_tgt =
            "record_schema.field.neograph-program-transition-publication.v" + pub_ver + ".run_record.targets";
        const std::string l_tgt =
            "record_schema.field.neograph-program-transition-publication.v" + pub_ver + ".run_lineage.targets";

        // 1. Ref head_id misdirection (run_ref, lineage_ref, relation_ref x 4 targets = 12)
        detail_ptr::add_pointer_case(
            out, "pointer.ref_head.run_ref.nothing", "point_run_ref_head_id_to_absent_digest", "corrupt.RefHeadId");
        detail_ptr::add_pointer_case(
            out, "pointer.ref_head.run_ref.other_format", "point_run_ref_head_id_to_run_record_id",
            "corrupt.RefHeadId");
        detail_ptr::add_pointer_case(
            out, "pointer.ref_head.run_ref.older_same_run", "point_run_ref_head_id_to_older_journal_same_run",
            "corrupt.RefHeadId");
        detail_ptr::add_pointer_case(
            out, "pointer.ref_head.run_ref.other_run", "point_run_ref_head_id_to_other_run_journal",
            "corrupt.RefHeadId");

        detail_ptr::add_pointer_case(
            out, "pointer.ref_head.lineage_ref.nothing", "point_lineage_ref_head_id_to_absent_digest",
            "corrupt.RefHeadId");
        detail_ptr::add_pointer_case(
            out, "pointer.ref_head.lineage_ref.other_format", "point_lineage_ref_head_id_to_generation_id",
            "corrupt.RefHeadId");
        detail_ptr::add_pointer_case(
            out, "pointer.ref_head.lineage_ref.older_same_run", "point_lineage_ref_head_id_to_older_head_same_run",
            "corrupt.RefHeadId");
        detail_ptr::add_pointer_case(
            out, "pointer.ref_head.lineage_ref.other_run", "point_lineage_ref_head_id_to_other_run_lineage_head",
            "corrupt.RefHeadId");

        detail_ptr::add_pointer_case(
            out, "pointer.ref_head.relation_ref.nothing", "point_relation_ref_head_id_to_absent_digest",
            "corrupt.RefHeadId");
        detail_ptr::add_pointer_case(
            out, "pointer.ref_head.relation_ref.other_format", "point_relation_ref_head_id_to_relation_row_id",
            "corrupt.RefHeadId");
        detail_ptr::add_pointer_case(
            out, "pointer.ref_head.relation_ref.older_same_run", "point_relation_ref_head_id_to_older_head_same_run",
            "corrupt.RefHeadId");
        detail_ptr::add_pointer_case(
            out, "pointer.ref_head.relation_ref.other_run", "point_relation_ref_head_id_to_other_run_relation_head",
            "corrupt.RefHeadId");

        // 2. Index row sequence & ordinal misdirection (4 uniform targets)
        detail_ptr::add_pointer_case(
            out, "pointer.index.nothing", "point_child_index_sequence_to_absent_segment",
            "sql.fk.child_index.0.relation_segment");
        detail_ptr::add_pointer_case(
            out, "pointer.index.other_format", "point_generation_index_sequence_to_lineage_head_only_segment",
            "sql.fk.generation_index.0.lineage_segment");
        detail_ptr::add_pointer_case(
            out, "pointer.index.older_same_run", "point_child_index_sequence_to_older_relation_segment_same_run",
            "sql.fk.child_index.0.relation_segment");
        detail_ptr::add_pointer_case(
            out, "pointer.index.other_run", "point_generation_index_run_ordinal_to_other_run",
            "sql.fk.generation_index.1.run_segment");

        // 3. Reference inside a tuple (journal_record, run_record x 4 targets = 8)
        detail_ptr::add_pointer_case(
            out, "pointer.tuple_ref.journal_record.nothing", "point_tuple_journal_ref_to_absent_digest",
            "record_error.MissingReference");
        detail_ptr::add_pointer_case(
            out, "pointer.tuple_ref.journal_record.other_format", "point_tuple_journal_ref_to_event_entry", j_tgt);
        detail_ptr::add_pointer_case(
            out, "pointer.tuple_ref.journal_record.older_same_run", "point_tuple_journal_ref_to_older_journal_same_run",
            "record_error.BadReference");
        detail_ptr::add_pointer_case(
            out, "pointer.tuple_ref.journal_record.other_run", "point_tuple_journal_ref_to_other_run_journal",
            "record_error.MissingReference");

        detail_ptr::add_pointer_case(
            out, "pointer.tuple_ref.run_record.nothing", "point_tuple_run_ref_to_absent_digest",
            "record_error.MissingReference");
        detail_ptr::add_pointer_case(
            out, "pointer.tuple_ref.run_record.other_format", "point_tuple_run_ref_to_journal_entry", r_tgt);
        detail_ptr::add_pointer_case(
            out, "pointer.tuple_ref.run_record.older_same_run", "point_tuple_run_ref_to_older_run_same_run",
            "record_error.BadReference");
        detail_ptr::add_pointer_case(
            out, "pointer.tuple_ref.run_record.other_run", "point_tuple_run_ref_to_other_run_record",
            "record_error.MissingReference");

        // 4. Peer tag & peers column misdirection (8)
        detail_ptr::add_pointer_case(
            out, "pointer.peer_tag.nothing", "point_peer_tag_to_absent_lineage_digest",
            "record_error.MissingReference");
        detail_ptr::add_pointer_case(
            out, "pointer.peer_tag.other_format", "point_peer_tag_to_generation_entry_in_peer", l_tgt);
        detail_ptr::add_pointer_case(
            out, "pointer.peer_tag.older_same_run", "point_peer_tag_to_older_lineage_head_same_run",
            "corrupt.RunLineageColumn");
        detail_ptr::add_pointer_case(
            out, "pointer.peer_tag.other_run", "point_peer_tag_to_other_run_lineage_head",
            "corrupt.RunLineageColumn");

        detail_ptr::add_pointer_case(
            out, "pointer.peers_column.nothing", "point_peers_column_to_absent_lineage_segment",
            "record_error.MissingReference");
        detail_ptr::add_pointer_case(
            out, "pointer.peers_column.other_format", "point_peers_column_to_relation_segment",
            "record_error.MissingReference");
        detail_ptr::add_pointer_case(
            out, "pointer.peers_column.older_same_run", "point_peers_column_to_older_lineage_segment_same_run",
            "record_error.MissingReference");
        detail_ptr::add_pointer_case(
            out, "pointer.peers_column.other_run",
            "point_peers_column_and_tag_to_other_run_lineage_segment_same_seq", "corrupt.RunLineageColumn");

        return out;
    }();
    return kCases;
}

/// Applies one pointer-misdirection mutation to `db_path`, leaving all hashed records intact.
inline AppliedCorpusMutation apply_pointer_misdirection_mutation(const CleanCorpusStore&      baseline,
                                                                 const CorpusCaseDescriptor&  desc,
                                                                 const std::filesystem::path& db_path) {
    using namespace detail_ptr;
    RawRwDb           rw(db_path);
    sqlite3*          db = rw.get();
    exec_sql(db, "PRAGMA foreign_keys = OFF;");
    const SqliteV3Codec      codec(db, record_v3::schema_data().configuration, false);
    const SqliteLayoutSource source(db);

    const std::uint64_t main_owner_ord = find_owner_ord(db, baseline.owner_scope);
    const std::uint64_t main_run_ord   = find_run_ord(db, main_owner_ord, baseline.main_run_id);
    const std::uint64_t main_lin_ord   = find_lineage_ord(db, main_owner_ord, baseline.main_lineage_id);
    const std::uint64_t child_run_ord  = find_run_ord(db, main_owner_ord, baseline.child_run_id);
    const std::uint64_t peer_run_ord   = find_run_ord(db, main_owner_ord, baseline.peer_run_id);
    const std::uint64_t peer_lin_ord   = find_lineage_ord(db, main_owner_ord, baseline.peer_lineage_id);

    const std::uint64_t main_head_seq = static_cast<std::uint64_t>(
        query_scalar(db, "SELECT sequence FROM run_ref WHERE run_ordinal = ?;",
                     {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))})
            .i64);
    const std::uint64_t main_lin_head_seq = static_cast<std::uint64_t>(
        query_scalar(db, "SELECT sequence FROM lineage_ref WHERE lineage_ordinal = ?;",
                     {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))})
            .i64);
    const std::uint64_t main_rel_head_seq = static_cast<std::uint64_t>(
        query_scalar(db, "SELECT sequence FROM relation_ref WHERE parent_run_ordinal = ?;",
                     {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))})
            .i64);
    const std::uint64_t peer_head_seq = static_cast<std::uint64_t>(
        query_scalar(db, "SELECT sequence FROM run_ref WHERE run_ordinal = ?;",
                     {SqlValue::int_val(static_cast<std::int64_t>(peer_run_ord))})
            .i64);
    const std::uint64_t peer_lin_head_seq = static_cast<std::uint64_t>(
        query_scalar(db, "SELECT sequence FROM lineage_ref WHERE lineage_ordinal = ?;",
                     {SqlValue::int_val(static_cast<std::int64_t>(peer_lin_ord))})
            .i64);
    const std::uint64_t peer_rel_head_seq = static_cast<std::uint64_t>(
        query_scalar(db, "SELECT sequence FROM relation_ref WHERE parent_run_ordinal = ?;",
                     {SqlValue::int_val(static_cast<std::int64_t>(peer_run_ord))})
            .i64);

    const std::string& cid = desc.case_id;

    // 1. Ref head_id misdirection
    if (cid.rfind("pointer.ref_head.run_ref.", 0) == 0) {
        std::string target_id;
        if (cid == "pointer.ref_head.run_ref.nothing") {
            target_id = sha256_identity_from_label("corpus-pointer-absent-run-head");
        } else if (cid == "pointer.ref_head.run_ref.other_format") {
            const auto main_head = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
                return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), main_run_ord, main_head_seq);
            });
            target_id            = main_head.run().id();
        } else if (cid == "pointer.ref_head.run_ref.older_same_run") {
            const auto main_seg1 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
                return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), main_run_ord, 1U);
            });
            target_id            = main_seg1.journal().id;
        } else {
            const auto peer_head = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
                return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), peer_run_ord, peer_head_seq);
            });
            target_id            = peer_head.journal().id;
        }
        return apply_ref_head_misdirection(
            db, "run_ref", "run=" + baseline.main_run_id, "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, target_id);
    }

    if (cid.rfind("pointer.ref_head.lineage_ref.", 0) == 0) {
        std::string target_id;
        if (cid == "pointer.ref_head.lineage_ref.nothing") {
            target_id = sha256_identity_from_label("corpus-pointer-absent-lineage-head");
        } else if (cid == "pointer.ref_head.lineage_ref.other_format") {
            const auto lin1 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
                return memory_v3::read_v3_lineage_segment(scoped_layout, codec.env(), main_lin_ord, 1U);
            });
            target_id       = lin1.generation->id();
        } else if (cid == "pointer.ref_head.lineage_ref.older_same_run") {
            const auto lin1 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
                return memory_v3::read_v3_lineage_segment(scoped_layout, codec.env(), main_lin_ord, 1U);
            });
            target_id       = lin1.head->id();
        } else {
            const auto plin =
                memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
                return memory_v3::read_v3_lineage_segment(scoped_layout, codec.env(), peer_lin_ord, peer_lin_head_seq);
            });
            target_id = plin.head->id();
        }
        return apply_ref_head_misdirection(
            db, "lineage_ref", "lineage=" + baseline.main_lineage_id, "lineage_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord))}, target_id);
    }

    if (cid.rfind("pointer.ref_head.relation_ref.", 0) == 0) {
        std::string target_id;
        if (cid == "pointer.ref_head.relation_ref.nothing") {
            target_id = sha256_identity_from_label("corpus-pointer-absent-relation-head");
        } else if (cid == "pointer.ref_head.relation_ref.other_format") {
            const auto rel_head = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
                return memory_v3::read_v3_relation_segment(scoped_layout, codec.env(), memory_v3::RelationSubject{main_run_ord}, main_rel_head_seq);
            });
            target_id = rel_head.row->id();
        } else if (cid == "pointer.ref_head.relation_ref.older_same_run") {
            const auto rel1 = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
                return memory_v3::read_v3_relation_segment(scoped_layout, codec.env(), memory_v3::RelationSubject{main_run_ord}, 1U);
            });
            target_id = rel1.head->id();
        } else {
            const auto peer_rel = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
                return memory_v3::read_v3_relation_segment(scoped_layout, codec.env(), memory_v3::RelationSubject{peer_run_ord}, peer_rel_head_seq);
            });
            target_id = peer_rel.head->id();
        }
        return apply_ref_head_misdirection(
            db, "relation_ref", "parent=" + baseline.main_run_id, "parent_run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))}, target_id);
    }

    // 2. Index row sequence & ordinal misdirection
    AppliedCorpusMutation out;
    if (cid == "pointer.index.nothing" || cid == "pointer.index.older_same_run") {
        const bool is_older = (cid == "pointer.index.older_same_run");
        const std::int64_t next_seq =
            is_older ? 1 : static_cast<std::int64_t>(main_rel_head_seq + 10U);
        const std::vector<SqlValue> where_args = {
            SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
            SqlValue::int_val(static_cast<std::int64_t>(child_run_ord)),
            SqlValue::int_val(static_cast<std::int64_t>(main_rel_head_seq))};
        try {
            update_scalar_col_recorded(
                db, "child_index",
                "parent=" + baseline.main_run_id + ",child=" + baseline.child_run_id + ",seq=" +
                    std::to_string(main_rel_head_seq),
                "sequence", SqlValue::int_val(next_seq),
                "parent_run_ordinal = ? AND child_run_ordinal = ? AND sequence = ?",
                {where_args[0], where_args[1], where_args[2]}, out.records);
        } catch (const detail_sql_mut::SqliteStatementRefused& err) {
            out.refused_by_db = DatabaseRefusal{err.extended_errcode, err.sqlite_message};
            return out;
        }
        out.poison_hook = make_index_col_poison(
            "child_index", "sequence", -99, "parent_run_ordinal = ? AND child_run_ordinal = ?",
            {where_args[0], where_args[1]});
        return out;
    }

    if (cid == "pointer.index.other_format") {
        const std::vector<SqlValue> where_args = {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord)),
                                                  SqlValue::int_val(1)};
        update_scalar_col_recorded(
            db, "generation_index", "lineage=" + baseline.main_lineage_id + ",gen=1", "lineage_segment_sequence",
            SqlValue::int_val(2), "lineage_ordinal = ? AND generation_ordinal = ?",
            {where_args[0], where_args[1]}, out.records);
        out.poison_hook = make_index_col_poison(
            "generation_index", "lineage_segment_sequence", -99,
            "lineage_ordinal = ? AND generation_ordinal = ?", where_args);
        return out;
    }

    if (cid == "pointer.index.other_run") {
        const std::vector<SqlValue> where_args = {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord)),
                                                  SqlValue::int_val(1)};
        update_scalar_col_recorded(
            db, "generation_index", "lineage=" + baseline.main_lineage_id + ",gen=1", "run_ordinal",
            SqlValue::int_val(static_cast<std::int64_t>(peer_run_ord)),
            "lineage_ordinal = ? AND generation_ordinal = ?", {where_args[0], where_args[1]}, out.records);
        out.poison_hook = make_index_col_poison(
            "generation_index", "run_ordinal", -99, "lineage_ordinal = ? AND generation_ordinal = ?", where_args);
        return out;
    }

    // 3. Reference inside a tuple (journal_record, run_record)
    if (cid.rfind("pointer.tuple_ref.", 0) == 0) {
        const auto main_head_blob = read_segment_row_blobs(
            db, "run_segment", "run_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
             SqlValue::int_val(static_cast<std::int64_t>(main_head_seq))});
        const auto main_head_dec = record_v3::decode_segment(main_head_blob, codec.profiles(), codec.rules());

        std::string target_digest_bytes;
        std::string slot_field;
        if (cid.rfind("pointer.tuple_ref.journal_record.", 0) == 0) {
            slot_field = "journal_record";
            if (cid == "pointer.tuple_ref.journal_record.nothing") {
                target_digest_bytes = SqliteStoreShadowAccess::sha256_bytes("corpus-pointer-absent-journal");
            } else if (cid == "pointer.tuple_ref.journal_record.other_format") {
                const std::size_t ev_ei = find_entry_index_by_format(main_head_dec.entries, detail::kEventFormat);
                target_digest_bytes     = *main_head_dec.entries[ev_ei].own_id;
            } else if (cid == "pointer.tuple_ref.journal_record.older_same_run") {
                const auto seg1_blob = read_segment_row_blobs(
                    db, "run_segment", "run_ordinal = ? AND sequence = ?",
                    {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)), SqlValue::int_val(1)});
                const auto        seg1_dec = record_v3::decode_segment(seg1_blob, codec.profiles(), codec.rules());
                const std::size_t j1_ei    = find_entry_index_by_format(seg1_dec.entries, detail::kJournalRecordFormat);
                target_digest_bytes        = *seg1_dec.entries[j1_ei].own_id;
            } else {
                const auto peer_blob = read_segment_row_blobs(
                    db, "run_segment", "run_ordinal = ? AND sequence = ?",
                    {SqlValue::int_val(static_cast<std::int64_t>(peer_run_ord)),
                     SqlValue::int_val(static_cast<std::int64_t>(peer_head_seq))});
                const auto        peer_dec = record_v3::decode_segment(peer_blob, codec.profiles(), codec.rules());
                const std::size_t pj_ei    = find_entry_index_by_format(peer_dec.entries, detail::kJournalRecordFormat);
                target_digest_bytes        = *peer_dec.entries[pj_ei].own_id;
            }
        } else {
            slot_field = "run_record";
            if (cid == "pointer.tuple_ref.run_record.nothing") {
                target_digest_bytes = SqliteStoreShadowAccess::sha256_bytes("corpus-pointer-absent-run");
            } else if (cid == "pointer.tuple_ref.run_record.other_format") {
                const std::size_t j_ei =
                    find_entry_index_by_format(main_head_dec.entries, detail::kJournalRecordFormat);
                target_digest_bytes = *main_head_dec.entries[j_ei].own_id;
            } else if (cid == "pointer.tuple_ref.run_record.older_same_run") {
                const auto seg1_blob = read_segment_row_blobs(
                    db, "run_segment", "run_ordinal = ? AND sequence = ?",
                    {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)), SqlValue::int_val(1)});
                const auto        seg1_dec = record_v3::decode_segment(seg1_blob, codec.profiles(), codec.rules());
                const std::size_t r1_ei    = find_entry_index_by_format(seg1_dec.entries, detail::kRunRecordFormat);
                target_digest_bytes        = *seg1_dec.entries[r1_ei].own_id;
            } else {
                const auto peer_blob = read_segment_row_blobs(
                    db, "run_segment", "run_ordinal = ? AND sequence = ?",
                    {SqlValue::int_val(static_cast<std::int64_t>(peer_run_ord)),
                     SqlValue::int_val(static_cast<std::int64_t>(peer_head_seq))});
                const auto        peer_dec = record_v3::decode_segment(peer_blob, codec.profiles(), codec.rules());
                const std::size_t pr_ei    = find_entry_index_by_format(peer_dec.entries, detail::kRunRecordFormat);
                target_digest_bytes        = *peer_dec.entries[pr_ei].own_id;
            }
        }

        std::string cbor_ref;
        record_v3::cbor_append_bytes(cbor_ref, target_digest_bytes);
        return rewrite_pub_slot_and_peers(
            db, codec, main_run_ord, baseline.main_run_id, main_head_seq, slot_field, cbor_ref, false, std::nullopt);
    }

    // 4. Peer tag & peers column misdirection
    if (cid.rfind("pointer.peer_tag.", 0) == 0) {
        const auto&               sdata = record_v3::schema_data();
        std::string               tag_cbor;
        bool                      update_peers = false;
        std::optional<std::string> next_peers;

        if (cid == "pointer.peer_tag.nothing") {
            tag_cbor = encode_tagged_ref(
                sdata, record_v3::StreamKind::Lineage, main_lin_head_seq,
                SqliteStoreShadowAccess::sha256_bytes("corpus-pointer-absent-peer-tag"));
        } else if (cid == "pointer.peer_tag.other_format") {
            const auto lin1_blob = read_segment_row_blobs(
                db, "lineage_segment", "lineage_ordinal = ? AND sequence = ?",
                {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord)), SqlValue::int_val(1)});
            const auto        lin1_dec = record_v3::decode_segment(lin1_blob, codec.profiles(), codec.rules());
            const std::size_t gen_ei   = find_entry_index_by_format(lin1_dec.entries, detail::kRunGenerationFormat);
            tag_cbor = encode_tagged_ref(
                sdata, record_v3::StreamKind::Lineage, 1U, *lin1_dec.entries[gen_ei].own_id);
            update_peers = true;
            next_peers   = record_v3::encode_transaction_peers(
                std::vector<record_v3::TransactionPeer>{{record_v3::StreamKind::Lineage, main_lin_ord, 1U}});
        } else if (cid == "pointer.peer_tag.older_same_run") {
            const auto lin1_blob = read_segment_row_blobs(
                db, "lineage_segment", "lineage_ordinal = ? AND sequence = ?",
                {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord)), SqlValue::int_val(1)});
            const auto        lin1_dec = record_v3::decode_segment(lin1_blob, codec.profiles(), codec.rules());
            const std::size_t lin1_ei  = find_entry_index_by_format(lin1_dec.entries, detail::kRunLineageFormat);
            tag_cbor = encode_tagged_ref(
                sdata, record_v3::StreamKind::Lineage, 1U, *lin1_dec.entries[lin1_ei].own_id);
            update_peers = true;
            next_peers   = record_v3::encode_transaction_peers(
                std::vector<record_v3::TransactionPeer>{{record_v3::StreamKind::Lineage, main_lin_ord, 1U}});
        } else {
            const auto plin_blob = read_segment_row_blobs(
                db, "lineage_segment", "lineage_ordinal = ? AND sequence = ?",
                {SqlValue::int_val(static_cast<std::int64_t>(peer_lin_ord)),
                 SqlValue::int_val(static_cast<std::int64_t>(peer_lin_head_seq))});
            const auto        plin_dec = record_v3::decode_segment(plin_blob, codec.profiles(), codec.rules());
            const std::size_t plin_ei  = find_entry_index_by_format(plin_dec.entries, detail::kRunLineageFormat);
            tag_cbor = encode_tagged_ref(
                sdata, record_v3::StreamKind::Lineage, peer_lin_head_seq, *plin_dec.entries[plin_ei].own_id);
            update_peers = true;
            next_peers   = record_v3::encode_transaction_peers(
                std::vector<record_v3::TransactionPeer>{
                    {record_v3::StreamKind::Lineage, peer_lin_ord, peer_lin_head_seq}});
        }

        return rewrite_pub_slot_and_peers(
            db, codec, main_run_ord, baseline.main_run_id, main_head_seq, "run_lineage", tag_cbor, update_peers,
            next_peers);
    }

    if (cid.rfind("pointer.peers_column.", 0) == 0) {
        if (cid == "pointer.peers_column.other_run") {
            const auto&      sdata     = record_v3::schema_data();
            const auto       mlin_blob = read_segment_row_blobs(
                db, "lineage_segment", "lineage_ordinal = ? AND sequence = ?",
                {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord)),
                       SqlValue::int_val(static_cast<std::int64_t>(peer_head_seq))});
            const auto        mlin_dec = record_v3::decode_segment(mlin_blob, codec.profiles(), codec.rules());
            const std::size_t mlin_ei  = find_entry_index_by_format(mlin_dec.entries, detail::kRunLineageFormat);
            const std::string tag_cbor = encode_tagged_ref(
                sdata, record_v3::StreamKind::Lineage, peer_head_seq, *mlin_dec.entries[mlin_ei].own_id);
            const std::string next_peers = record_v3::encode_transaction_peers(std::vector<record_v3::TransactionPeer>{
                {record_v3::StreamKind::Lineage, main_lin_ord, peer_head_seq}});
            return rewrite_pub_slot_and_peers(
                db, codec, peer_run_ord, baseline.peer_run_id, peer_head_seq, "run_lineage", tag_cbor, true,
                next_peers);
        }

        const std::uint64_t target_run_ord = main_run_ord;
        const std::string&  target_run_id  = baseline.main_run_id;
        const std::uint64_t target_seq     = main_head_seq;
        std::string         next_peers;

        if (cid == "pointer.peers_column.nothing") {
            next_peers = record_v3::encode_transaction_peers(std::vector<record_v3::TransactionPeer>{
                {record_v3::StreamKind::Lineage, main_lin_ord, main_lin_head_seq + 10U}});
        } else if (cid == "pointer.peers_column.other_format") {
            next_peers = record_v3::encode_transaction_peers(std::vector<record_v3::TransactionPeer>{
                {record_v3::StreamKind::Relation, main_run_ord, main_rel_head_seq}});
        } else {
            next_peers = record_v3::encode_transaction_peers(std::vector<record_v3::TransactionPeer>{
                {record_v3::StreamKind::Lineage, main_lin_ord, 1U}});
        }

        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(target_run_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(target_seq))};
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + target_run_id + ",seq=" + std::to_string(target_seq),
            "run_ordinal = ? AND sequence = ?", args, std::nullopt, std::nullopt, true, next_peers, out.records);
        out.poison_hook = make_segment_header_poison(
            "run_segment", "run_ordinal = ? AND sequence = ?", std::vector<SqlValue>(args));
        return out;
    }

    throw std::runtime_error("unhandled pointer misdirection corpus case: " + cid);
}

}  // namespace neograph::program::detail::sqlite_v3::corpus
