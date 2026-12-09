#pragma once

#include "sqlite_v3_corpus_pointer_mutations.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3::corpus {

/// Envelope metadata identifying a stored segment entry: `(table, format_code, version, own_id)`.
using SegmentEntryEnvelope =
    std::tuple<std::string, std::uint64_t, std::uint64_t, std::optional<std::string>>;

namespace detail_enc {

using namespace detail_ref_seg;

inline std::uint64_t read_raw_uint_arg(std::string_view buf, std::size_t& pos, std::uint8_t info) {
    if (info < 24) {
        return info;
    }
    std::size_t width = 0;
    if (info == 24) {
        width = 1;
    } else if (info == 25) {
        width = 2;
    } else if (info == 26) {
        width = 4;
    } else if (info == 27) {
        width = 8;
    } else {
        throw std::runtime_error("unexpected CBOR additional info in raw scanner");
    }
    if (buf.size() - pos < width) {
        throw std::runtime_error("truncated CBOR integer argument in raw scanner");
    }
    std::uint64_t arg = 0;
    for (std::size_t i = 0; i < width; ++i) {
        arg = (arg << 8U) | static_cast<std::uint8_t>(buf[pos++]);
    }
    return arg;
}

inline void skip_any_cbor_item(std::string_view buf, std::size_t& pos) {
    if (pos >= buf.size()) {
        throw std::runtime_error("truncated CBOR item in raw scanner");
    }
    const auto initial = static_cast<std::uint8_t>(buf[pos++]);
    const auto major   = static_cast<std::uint8_t>(initial >> 5U);
    const auto info    = static_cast<std::uint8_t>(initial & 0x1fU);

    if (major == 7) {
        std::size_t extra = 0;
        if (info == 24) {
            extra = 1;
        } else if (info == 25) {
            extra = 2;
        } else if (info == 26) {
            extra = 4;
        } else if (info == 27) {
            extra = 8;
        } else if (info > 23) {
            throw std::runtime_error("unexpected CBOR major 7 info in raw scanner");
        }
        if (buf.size() - pos < extra) {
            throw std::runtime_error("truncated CBOR float or simple value in raw scanner");
        }
        pos += extra;
        return;
    }

    if (info == 31) {
        if (major == 2 || major == 3 || major == 4) {
            while (pos < buf.size() && static_cast<std::uint8_t>(buf[pos]) != 0xffU) {
                skip_any_cbor_item(buf, pos);
            }
            if (pos >= buf.size()) {
                throw std::runtime_error("unterminated indefinite-length CBOR item");
            }
            ++pos;
            return;
        }
        if (major == 5) {
            while (pos < buf.size() && static_cast<std::uint8_t>(buf[pos]) != 0xffU) {
                skip_any_cbor_item(buf, pos);
                skip_any_cbor_item(buf, pos);
            }
            if (pos >= buf.size()) {
                throw std::runtime_error("unterminated indefinite-length CBOR map");
            }
            ++pos;
            return;
        }
        throw std::runtime_error("unexpected indefinite-length CBOR major type");
    }

    const std::uint64_t arg = read_raw_uint_arg(buf, pos, info);
    switch (major) {
        case 0:
        case 1:
            return;
        case 2:
        case 3:
            if (arg > buf.size() - pos) {
                throw std::runtime_error("truncated CBOR byte/text string in raw scanner");
            }
            pos += static_cast<std::size_t>(arg);
            return;
        case 4:
            for (std::uint64_t i = 0; i < arg; ++i) {
                skip_any_cbor_item(buf, pos);
            }
            return;
        case 5:
            for (std::uint64_t i = 0; i < arg; ++i) {
                skip_any_cbor_item(buf, pos);
                skip_any_cbor_item(buf, pos);
            }
            return;
        case 6:
            skip_any_cbor_item(buf, pos);
            return;
        default:
            throw std::runtime_error("unexpected CBOR major type in raw scanner");
    }
}

inline void add_encoding_case(std::vector<CorpusCaseDescriptor>& out,
                              std::string_view                   case_id,
                              std::string_view                   op_name,
                              std::string_view                   inv_id) {
    add_inv_case(out, inv_id, op_name);
    out.back().case_id = std::string(case_id);
}

inline void cbor_append_head_with_info(std::string&  out,
                                       std::uint8_t  major,
                                       std::uint8_t  info,
                                       std::uint64_t arg) {
    out.push_back(static_cast<char>(((major & 0x07U) << 5U) | (info & 0x1fU)));
    std::size_t width = 0;
    if (info == 24) {
        width = 1;
    } else if (info == 25) {
        width = 2;
    } else if (info == 26) {
        width = 4;
    } else if (info == 27) {
        width = 8;
    }
    for (std::size_t i = width; i > 0; --i) {
        const unsigned shift = static_cast<unsigned>((i - 1) * 8U);
        out.push_back(static_cast<char>(static_cast<std::uint8_t>((arg >> shift) & 0xffU)));
    }
}

inline void cbor_append_float16_bits(std::string& out, std::uint16_t bits) {
    out.push_back(static_cast<char>(0xf9U));
    out.push_back(static_cast<char>(static_cast<std::uint8_t>((bits >> 8U) & 0xffU)));
    out.push_back(static_cast<char>(static_cast<std::uint8_t>(bits & 0xffU)));
}

inline void cbor_append_float32(std::string& out, float value) {
    out.push_back(static_cast<char>(0xfaU));
    const auto bits = std::bit_cast<std::uint32_t>(value);
    for (int shift = 24; shift >= 0; shift -= 8) {
        out.push_back(static_cast<char>(static_cast<std::uint8_t>((bits >> shift) & 0xffU)));
    }
}

inline std::string encode_event_value_map(double              half_val,
                                          std::uint64_t       num_val,
                                          bool                num_as_float,
                                          bool                num_wider_uint,
                                          std::string_view    text_bytes,
                                          bool                text_wider_head,
                                          std::uint64_t       zero_val,
                                          bool                zero_as_float,
                                          double              zero_float_val,
                                          bool                zero_float16_neg,
                                          bool                half_float16,
                                          bool                half_float32,
                                          std::string_view    key_order_mode) {
    auto emit_kv = [&](std::string& out, std::string_view k) {
        record_v3::cbor_append_text(out, k);
        if (k == "half") {
            if (half_float16) {
                cbor_append_float16_bits(out, 0x3800U);
            } else if (half_float32) {
                cbor_append_float32(out, static_cast<float>(half_val));
            } else {
                record_v3::cbor_append_float64(out, half_val);
            }
        } else if (k == "num") {
            if (num_as_float) {
                record_v3::cbor_append_float64(out, static_cast<double>(num_val));
            } else if (num_wider_uint) {
                cbor_append_head_with_info(out, 0U, 27U, num_val);
            } else {
                record_v3::cbor_append_uint(out, num_val);
            }
        } else if (k == "text") {
            if (text_wider_head) {
                cbor_append_head_with_info(out, 3U, 25U, text_bytes.size());
                out.append(text_bytes);
            } else {
                record_v3::cbor_append_text(out, text_bytes);
            }
        } else {
            if (zero_float16_neg) {
                cbor_append_float16_bits(out, 0x8000U);
            } else if (zero_as_float) {
                record_v3::cbor_append_float64(out, zero_float_val);
            } else {
                record_v3::cbor_append_uint(out, zero_val);
            }
        }
    };

    std::string out;
    if (key_order_mode == "reversed") {
        record_v3::cbor_append_map_head(out, 4U);
        for (std::string_view k : {"zero", "text", "num", "half"}) {
            emit_kv(out, k);
        }
    } else if (key_order_mode == "dup_adjacent") {
        record_v3::cbor_append_map_head(out, 5U);
        for (std::string_view k : {"half", "half", "num", "text", "zero"}) {
            emit_kv(out, k);
        }
    } else if (key_order_mode == "dup_nonadjacent") {
        record_v3::cbor_append_map_head(out, 5U);
        for (std::string_view k : {"half", "num", "text", "zero", "half"}) {
            emit_kv(out, k);
        }
    } else {
        record_v3::cbor_append_map_head(out, 4U);
        for (std::string_view k : {"half", "num", "text", "zero"}) {
            emit_kv(out, k);
        }
    }
    return out;
}

inline std::vector<std::string> split_clean_tuple_items(std::string_view tuple_bytes, std::size_t max_depth) {
    record_v3::CborReader    reader(tuple_bytes);
    const std::uint64_t      count = reader.read_array();
    std::vector<std::string> items;
    items.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        items.emplace_back(reader.read_item(max_depth));
    }
    return items;
}

inline neograph::json decode_clean_json_slot(std::string_view slot_bytes, std::size_t max_depth) {
    record_v3::CborReader reader(slot_bytes);
    return record_v3::decode_json_value(reader, max_depth);
}

inline AppliedCorpusMutation apply_raw_segment_mutation(sqlite3*                           db,
                                                        std::string_view                   table,
                                                        std::string_view                   key_label,
                                                        std::string_view                   where_sql,
                                                        std::initializer_list<SqlValue>    where_args,
                                                        const record_v3::SegmentHeader&    base_hdr,
                                                        const std::vector<record_v3::SegmentEntry>& entries) {
    AppliedCorpusMutation out;
    const record_v3::Segment next_seg = encode_raw_segment_bypass(base_hdr, entries);
    update_segment_blobs_recorded(
        db, table, key_label, where_sql, where_args, next_seg.header, next_seg.body, false, std::nullopt,
        out.records);
    out.poison_hook = make_segment_header_poison(table, where_sql, std::vector<SqlValue>(where_args));
    return out;
}

}  // namespace detail_enc

/// Builds a clean v3 SQLite store including a head event carrying float, zero, int, and escaped text fields.
inline CleanCorpusStore build_encoding_corpus_store(const std::filesystem::path& db_path) {
    CleanCorpusStore out = build_clean_corpus_store(db_path);
    memory_v3::ScopedSimulatedClock clock;

    SQLiteProgramTransitionStore store(db_path.string(), v3_store_options());
    sqlite3_exec(
        SqliteStoreShadowAccess::database_handle(store), "PRAGMA synchronous = OFF;", nullptr, nullptr, nullptr);
    SqliteStoreShadowAccess::reconfigure_write_codec(store, memory_v3::config_with_k(8), true);

    const std::int64_t time_ms = out.main_head_publication->run_record.updated_at_ms() + 10;
    const std::string  expected_head = out.main_head_publication->journal_record.id;
    auto next = memory_v3::with_run_data(
        memory_v3::next_pub(*out.main_head_publication, time_ms),
        [](ProgramRunRecordData& data) { data.event_sequence += 1; });
    next.events = {memory_v3::make_event(
        out.main_run_id,
        next.run_record.event_sequence(),
        ProgramEventKind::Emit,
        ProgramEmitEvent{
            "root",
            neograph::json{{"half", 0.5}, {"num", 42}, {"text", "a/b\n\"q\""}, {"zero", 0}},
        },
        time_ms)};
    memory_v3::attach_same_generation_lineage(next, *out.main_head_lineage);
    detail_support::publish_checked(store, out.owner_scope, expected_head, out.main_fence, next, "encoding-emit");

    out.main_head_lineage = *next.run_lineage;
    out.main_head_publication = next;
    out.expected_main_run_segments += 1;
    out.expected_main_events += 1;
    out.expected_main_lineage_segments += 1;
    out.expected_total_lineage_segments += 1;
    for (auto& run : out.runs) {
        if (run.run_id == out.main_run_id) {
            run.head_journal_id  = next.journal_record.id;
            run.head_publication = next;
            run.head_lineage     = next.run_lineage;
            break;
        }
    }
    return out;
}

/// Collects every segment entry envelope `(table, format_code, version, own_id)` across all segment tables,
/// tolerating non-canonical CBOR inside tuple bytes so encoding tests can verify all ids remained unchanged.
inline std::vector<SegmentEntryEnvelope> collect_segment_entry_envelopes(
    const std::filesystem::path& db_path,
    std::vector<std::string>*    all_tuples_out = nullptr) {
    using namespace detail_enc;
    RawRwDb rw(db_path);
    sqlite3* db = rw.get();

    if (all_tuples_out != nullptr) {
        all_tuples_out->clear();
    }

    struct TableOrder {
        std::string_view table;
        std::string_view key_col;
    };
    const TableOrder tables[] = {
        {"run_segment", "run_ordinal"},
        {"lineage_segment", "lineage_ordinal"},
        {"relation_segment", "parent_run_ordinal"},
    };

    std::vector<SegmentEntryEnvelope> out;
    for (const auto& t : tables) {
        const std::string sql = "SELECT header, body FROM " + quote_ident(t.table) + " ORDER BY " +
                                quote_ident(t.key_col) + ", sequence;";
        StmtHandle stmt(db, sql);
        while (stmt.step_row()) {
            const SqlValue                 hval = read_sql_value(stmt.get(), 0);
            const SqlValue                 bval = read_sql_value(stmt.get(), 1);
            const record_v3::SegmentHeader hdr  = record_v3::decode_segment_header(hval.bytes);
            const std::string_view         body = bval.bytes;
            std::size_t                    pos  = 0;

            for (std::uint64_t i = 0; i < hdr.entry_count; ++i) {
                record_v3::CborReader reader(body.substr(pos));
                const std::uint64_t   slots = reader.read_array();
                if (slots != 4U) {
                    throw std::runtime_error("unexpected entry slot count in envelope scan");
                }
                const std::uint64_t fmt = reader.read_uint();
                const std::uint64_t ver = reader.read_uint();
                std::optional<std::string> own_id;
                if (reader.next_is_null()) {
                    reader.read_null();
                } else {
                    own_id = std::string(reader.read_bytes());
                }
                pos += reader.offset();
                const std::size_t tuple_start = pos;
                skip_any_cbor_item(body, pos);
                if (all_tuples_out != nullptr) {
                    all_tuples_out->emplace_back(body.substr(tuple_start, pos - tuple_start));
                }
                out.emplace_back(std::string(t.table), fmt, ver, std::move(own_id));
            }
        }
    }
    return out;
}

/// Deterministic list of equivalent-encoding operators covering map order/duplicates, numeric forms, and text forms.
inline const std::vector<CorpusCaseDescriptor>& equivalent_encoding_cases() {
    static const std::vector<CorpusCaseDescriptor> kCases = [] {
        std::vector<CorpusCaseDescriptor> out;

        // Map members out of order inside json (3)
        detail_enc::add_encoding_case(
            out, "encoding.json_map.out_of_order_outer", "reverse_event_payload_outer_map_keys",
            "record_error.UnsortedMapKeys");
        detail_enc::add_encoding_case(
            out, "encoding.json_map.out_of_order_nested", "reverse_event_payload_nested_map_keys",
            "record_error.UnsortedMapKeys");
        detail_enc::add_encoding_case(
            out, "encoding.json_map.out_of_order_length_tie", "order_pending_effect_schema_keys_by_length",
            "record_error.UnsortedMapKeys");

        // Map members duplicated inside json (3)
        detail_enc::add_encoding_case(
            out, "encoding.json_map.duplicated_identical_member", "duplicate_event_payload_identical_map_member",
            "record_error.UnsortedMapKeys");
        detail_enc::add_encoding_case(
            out, "encoding.json_map.duplicated_overwritten_member", "duplicate_invocation_input_overwritten_map_member",
            "record_error.UnsortedMapKeys");
        detail_enc::add_encoding_case(
            out, "encoding.json_map.duplicated_nonadjacent_member",
            "duplicate_event_payload_nonadjacent_map_member", "record_error.UnsortedMapKeys");

        // Float holding an integer inside json (3)
        detail_enc::add_encoding_case(
            out, "encoding.float_int.positive_int_as_float64", "encode_event_payload_positive_int_as_float64",
            "record_error.NotCanonical");
        detail_enc::add_encoding_case(
            out, "encoding.float_int.zero_int_as_float64", "encode_event_payload_zero_int_as_float64",
            "record_error.NotCanonical");
        detail_enc::add_encoding_case(
            out, "encoding.float_int.invocation_int_as_float64", "encode_invocation_input_int_as_float64",
            "record_error.NotCanonical");

        // Negative zero inside json (2)
        detail_enc::add_encoding_case(
            out, "encoding.neg_zero.float64_in_json", "encode_event_payload_zero_as_negative_zero_float64",
            "record_error.NotCanonical");
        detail_enc::add_encoding_case(
            out, "encoding.neg_zero.float16_in_json", "encode_event_payload_zero_as_negative_zero_float16",
            "record_error.UnsupportedSimpleValue");

        // Float/number width variants inside json (3)
        detail_enc::add_encoding_case(
            out, "encoding.wider_float.float32_for_exact_half", "encode_event_payload_half_as_cbor_float32",
            "record_error.UnsupportedSimpleValue");
        detail_enc::add_encoding_case(
            out, "encoding.wider_float.float16_for_exact_half", "encode_event_payload_half_as_cbor_float16",
            "record_error.UnsupportedSimpleValue");
        detail_enc::add_encoding_case(
            out, "encoding.wider_float.non_minimal_uint_width_in_json", "encode_event_payload_uint_with_wider_cbor_head",
            "record_error.NonMinimalHead");

        // Text not in its shortest escape or CBOR length form (4)
        detail_enc::add_encoding_case(
            out, "encoding.text_escape.overlong_utf8_slash_in_json", "encode_json_text_slash_as_overlong_utf8",
            "record_error.BadUtf8");
        detail_enc::add_encoding_case(
            out, "encoding.text_escape.overlong_utf8_newline_in_json", "encode_json_text_newline_as_overlong_utf8",
            "record_error.BadUtf8");
        detail_enc::add_encoding_case(
            out, "encoding.text_escape.non_minimal_cbor_text_head_in_json",
            "encode_json_text_with_non_minimal_cbor_length", "record_error.NonMinimalHead");
        detail_enc::add_encoding_case(
            out, "encoding.text_escape.indefinite_chunked_cbor_text_in_slot",
            "encode_relation_text_slot_as_indefinite_cbor_chunks", "record_error.IndefiniteLength");

        return out;
    }();
    return kCases;
}

/// Applies one equivalent-encoding mutation to `db_path`, keeping every entry `own_id` untouched.
inline AppliedCorpusMutation apply_equivalent_encoding_mutation(const CleanCorpusStore&      baseline,
                                                                const CorpusCaseDescriptor&  desc,
                                                                const std::filesystem::path& db_path) {
    using namespace detail_enc;
    RawRwDb rw(db_path);
    sqlite3* db = rw.get();
    exec_sql(db, "PRAGMA foreign_keys = OFF;");
    const SqliteV3Codec codec(db, record_v3::schema_data().configuration, false);
    const auto&         sdata = record_v3::schema_data();

    const std::uint64_t main_owner_ord = find_owner_ord(db, baseline.owner_scope);
    const std::uint64_t main_run_ord   = find_run_ord(db, main_owner_ord, baseline.main_run_id);
    const std::uint64_t main_head_seq  = static_cast<std::uint64_t>(
        query_scalar(db, "SELECT sequence FROM run_ref WHERE run_ordinal = ?;",
                     {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))})
            .i64);
    const std::uint64_t main_rel_head_seq = static_cast<std::uint64_t>(
        query_scalar(db, "SELECT sequence FROM relation_ref WHERE parent_run_ordinal = ?;",
                     {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))})
            .i64);

    std::string eff_owner;
    const std::string   eff_run_id  = find_effect_run_id(db, eff_owner);
    const std::uint64_t eff_run_ord = find_run_ord(db, find_owner_ord(db, eff_owner), eff_run_id);
    const std::uint64_t eff_head_seq = static_cast<std::uint64_t>(
        query_scalar(db, "SELECT sequence FROM run_ref WHERE run_ordinal = ?;",
                     {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord))})
            .i64);

    const std::string& cid = desc.case_id;

    // 1. Cases mutating pending_effect inside corpus-effect run_record
    if (cid == "encoding.json_map.out_of_order_length_tie") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(eff_run_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(eff_head_seq))};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
        const auto dec     = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        auto       entries = dec.entries;
        const std::size_t ei = find_entry_index_by_format(entries, detail::kRunRecordFormat);
        const std::size_t slot = find_non_envelope_slot(
            sdata, static_cast<std::uint32_t>(entries[ei].format_code),
            static_cast<std::uint32_t>(entries[ei].storage_schema_version), "pending_effect");
        const auto items = split_clean_tuple_items(entries[ei].tuple, codec.rules().max_depth);
        neograph::json pending = decode_clean_json_slot(items.at(slot), codec.rules().max_depth);

        std::vector<std::pair<std::string, neograph::json>> ordered_members;
        for (auto it = pending.begin(); it != pending.end(); ++it) {
            ordered_members.emplace_back(it.key(), it.value());
        }
        std::sort(ordered_members.begin(), ordered_members.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });

        std::string replacement;
        record_v3::cbor_append_map_head(replacement, ordered_members.size());
        for (const auto& [k, v] : ordered_members) {
            record_v3::cbor_append_text(replacement, k);
            if (k == "result_schema") {
                record_v3::cbor_append_map_head(replacement, 2U);
                record_v3::cbor_append_text(replacement, "type");
                record_v3::encode_json_value(replacement, v.at("type"), codec.rules().max_depth);
                record_v3::cbor_append_text(replacement, "additionalProperties");
                record_v3::encode_json_value(replacement, v.at("additionalProperties"), codec.rules().max_depth);
            } else {
                record_v3::encode_json_value(replacement, v, codec.rules().max_depth);
            }
        }
        entries[ei].tuple = replace_tuple_slot(entries[ei].tuple, slot, replacement, codec.rules().max_depth);
        return apply_raw_segment_mutation(
            db, "run_segment", "run=" + eff_run_id + ",seq=" + std::to_string(eff_head_seq),
            "run_ordinal = ? AND sequence = ?", args, dec.header, entries);
    }

    // 2. Cases mutating RunInvocation.input on corpus-main seq=1
    if (cid == "encoding.json_map.duplicated_overwritten_member" ||
        cid == "encoding.float_int.invocation_int_as_float64") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)), SqlValue::int_val(1)};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
        const auto dec     = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        auto       entries = dec.entries;
        const std::size_t ei = find_entry_index_by_format(entries, detail::kRunInvocationFormat);
        const std::size_t slot = find_non_envelope_slot(
            sdata, static_cast<std::uint32_t>(entries[ei].format_code),
            static_cast<std::uint32_t>(entries[ei].storage_schema_version), "input");

        std::string replacement;
        if (cid == "encoding.json_map.duplicated_overwritten_member") {
            record_v3::cbor_append_map_head(replacement, 2U);
            record_v3::cbor_append_text(replacement, "input");
            record_v3::cbor_append_uint(replacement, 999U);
            record_v3::cbor_append_text(replacement, "input");
            record_v3::cbor_append_uint(replacement, 1U);
        } else {
            record_v3::cbor_append_map_head(replacement, 1U);
            record_v3::cbor_append_text(replacement, "input");
            record_v3::cbor_append_float64(replacement, 1.0);
        }
        entries[ei].tuple = replace_tuple_slot(entries[ei].tuple, slot, replacement, codec.rules().max_depth);
        return apply_raw_segment_mutation(
            db, "run_segment", "run=" + baseline.main_run_id + ",seq=1",
            "run_ordinal = ? AND sequence = ?", args, dec.header, entries);
    }

    // 3. Case mutating ProgramChildRelation.child.link_receipt on relation_segment
    if (cid == "encoding.text_escape.indefinite_chunked_cbor_text_in_slot") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(main_rel_head_seq))};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "relation_segment", "parent_run_ordinal = ? AND sequence = ?", args);
        const auto dec     = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        auto       entries = dec.entries;
        const std::size_t ei = find_entry_index_by_format(entries, detail::kChildRelationFormat);
        const std::size_t slot = find_non_envelope_slot(
            sdata, static_cast<std::uint32_t>(entries[ei].format_code),
            static_cast<std::uint32_t>(entries[ei].storage_schema_version), "child");
        const auto items = split_clean_tuple_items(entries[ei].tuple, codec.rules().max_depth);
        const auto child_items = split_clean_tuple_items(items.at(slot), codec.rules().max_depth);

        const std::string clean_link_receipt = [&] {
            record_v3::CborReader r(child_items.at(2));
            return std::string(r.read_text());
        }();
        const std::size_t split_at = clean_link_receipt.size() / 2U;
        std::string       chunked_text;
        chunked_text.push_back(static_cast<char>(0x7fU));
        record_v3::cbor_append_text(chunked_text, std::string_view(clean_link_receipt).substr(0U, split_at));
        record_v3::cbor_append_text(chunked_text, std::string_view(clean_link_receipt).substr(split_at));
        chunked_text.push_back(static_cast<char>(0xffU));

        std::string replacement_child;
        record_v3::cbor_append_array_head(replacement_child, child_items.size());
        for (std::size_t ci = 0; ci < child_items.size(); ++ci) {
            if (ci == 2U) {
                replacement_child.append(chunked_text);
            } else {
                replacement_child.append(child_items[ci]);
            }
        }
        entries[ei].tuple = replace_tuple_slot(entries[ei].tuple, slot, replacement_child, codec.rules().max_depth);
        return apply_raw_segment_mutation(
            db, "relation_segment",
            "parent=" + baseline.main_run_id + ",seq=" + std::to_string(main_rel_head_seq),
            "parent_run_ordinal = ? AND sequence = ?", args, dec.header, entries);
    }

    // 4. Cases mutating head ProgramEvent.payload on corpus-main head segment
    const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                       SqlValue::int_val(static_cast<std::int64_t>(main_head_seq))};
    const record_v3::Segment orig =
        read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
    const auto dec     = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
    auto       entries = dec.entries;
    const std::size_t ei = find_entry_index_by_format(entries, detail::kEventFormat);
    const std::size_t slot = find_non_envelope_slot(
        sdata, static_cast<std::uint32_t>(entries[ei].format_code),
        static_cast<std::uint32_t>(entries[ei].storage_schema_version), "payload");
    const auto           items       = split_clean_tuple_items(entries[ei].tuple, codec.rules().max_depth);
    const neograph::json clean_pl    = decode_clean_json_slot(items.at(slot), codec.rules().max_depth);
    const std::string    clean_op_id = clean_pl.at("operation_id").get<std::string>();
    const neograph::json clean_val   = clean_pl.at("value");

    const double      clean_half = clean_val.at("half").get<double>();
    const std::uint64_t clean_num = clean_val.at("num").get<std::uint64_t>();
    const std::string clean_text = clean_val.at("text").get<std::string>();
    const std::uint64_t clean_zero = clean_val.at("zero").get<std::uint64_t>();

    std::string replacement_value;
    if (cid == "encoding.json_map.out_of_order_outer") {
        std::string canonical_val;
        record_v3::encode_json_value(canonical_val, clean_val, codec.rules().max_depth);
        std::string outer;
        record_v3::cbor_append_map_head(outer, 2U);
        record_v3::cbor_append_text(outer, "value");
        outer.append(canonical_val);
        record_v3::cbor_append_text(outer, "operation_id");
        record_v3::cbor_append_text(outer, clean_op_id);
        entries[ei].tuple = replace_tuple_slot(entries[ei].tuple, slot, outer, codec.rules().max_depth);
        return apply_raw_segment_mutation(
            db, "run_segment", "run=" + baseline.main_run_id + ",seq=" + std::to_string(main_head_seq),
            "run_ordinal = ? AND sequence = ?", args, dec.header, entries);
    }

    if (cid == "encoding.json_map.out_of_order_nested") {
        replacement_value = encode_event_value_map(
            clean_half, clean_num, false, false, clean_text, false, clean_zero, false, 0.0, false, false, false,
            "reversed");
    } else if (cid == "encoding.json_map.duplicated_identical_member") {
        replacement_value = encode_event_value_map(
            clean_half, clean_num, false, false, clean_text, false, clean_zero, false, 0.0, false, false, false,
            "dup_adjacent");
    } else if (cid == "encoding.json_map.duplicated_nonadjacent_member") {
        replacement_value = encode_event_value_map(
            clean_half, clean_num, false, false, clean_text, false, clean_zero, false, 0.0, false, false, false,
            "dup_nonadjacent");
    } else if (cid == "encoding.float_int.positive_int_as_float64") {
        replacement_value = encode_event_value_map(
            clean_half, clean_num, true, false, clean_text, false, clean_zero, false, 0.0, false, false, false,
            "normal");
    } else if (cid == "encoding.float_int.zero_int_as_float64") {
        replacement_value = encode_event_value_map(
            clean_half, clean_num, false, false, clean_text, false, clean_zero, true, 0.0, false, false, false,
            "normal");
    } else if (cid == "encoding.neg_zero.float64_in_json") {
        const double neg_zero = std::bit_cast<double>(std::uint64_t{0x8000000000000000ULL});
        replacement_value = encode_event_value_map(
            clean_half, clean_num, false, false, clean_text, false, clean_zero, true, neg_zero, false, false, false,
            "normal");
    } else if (cid == "encoding.neg_zero.float16_in_json") {
        replacement_value = encode_event_value_map(
            clean_half, clean_num, false, false, clean_text, false, clean_zero, false, 0.0, true, false, false,
            "normal");
    } else if (cid == "encoding.wider_float.float32_for_exact_half") {
        replacement_value = encode_event_value_map(
            clean_half, clean_num, false, false, clean_text, false, clean_zero, false, 0.0, false, false, true,
            "normal");
    } else if (cid == "encoding.wider_float.float16_for_exact_half") {
        replacement_value = encode_event_value_map(
            clean_half, clean_num, false, false, clean_text, false, clean_zero, false, 0.0, false, true, false,
            "normal");
    } else if (cid == "encoding.wider_float.non_minimal_uint_width_in_json") {
        replacement_value = encode_event_value_map(
            clean_half, clean_num, false, true, clean_text, false, clean_zero, false, 0.0, false, false, false,
            "normal");
    } else if (cid == "encoding.text_escape.overlong_utf8_slash_in_json") {
        std::string overlong;
        for (const char ch : clean_text) {
            if (ch == '/') {
                overlong.push_back(static_cast<char>(0xc0U));
                overlong.push_back(static_cast<char>(0xafU));
            } else {
                overlong.push_back(ch);
            }
        }
        replacement_value = encode_event_value_map(
            clean_half, clean_num, false, false, overlong, false, clean_zero, false, 0.0, false, false, false,
            "normal");
    } else if (cid == "encoding.text_escape.overlong_utf8_newline_in_json") {
        std::string overlong;
        for (const char ch : clean_text) {
            if (ch == '\n') {
                overlong.push_back(static_cast<char>(0xc0U));
                overlong.push_back(static_cast<char>(0x8aU));
            } else {
                overlong.push_back(ch);
            }
        }
        replacement_value = encode_event_value_map(
            clean_half, clean_num, false, false, overlong, false, clean_zero, false, 0.0, false, false, false,
            "normal");
    } else if (cid == "encoding.text_escape.non_minimal_cbor_text_head_in_json") {
        replacement_value = encode_event_value_map(
            clean_half, clean_num, false, false, clean_text, true, clean_zero, false, 0.0, false, false, false,
            "normal");
    } else {
        throw std::runtime_error("unhandled equivalent encoding corpus case: " + cid);
    }

    std::string replacement_payload;
    record_v3::cbor_append_map_head(replacement_payload, 2U);
    record_v3::cbor_append_text(replacement_payload, "operation_id");
    record_v3::cbor_append_text(replacement_payload, clean_op_id);
    record_v3::cbor_append_text(replacement_payload, "value");
    replacement_payload.append(replacement_value);

    entries[ei].tuple = replace_tuple_slot(entries[ei].tuple, slot, replacement_payload, codec.rules().max_depth);
    return apply_raw_segment_mutation(
        db, "run_segment", "run=" + baseline.main_run_id + ",seq=" + std::to_string(main_head_seq),
        "run_ordinal = ? AND sequence = ?", args, dec.header, entries);
}

}  // namespace neograph::program::detail::sqlite_v3::corpus
