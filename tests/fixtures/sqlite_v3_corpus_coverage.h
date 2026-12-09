#pragma once

#include "sqlite_v3_corpus_encoding_matrix_data.h"
#include "sqlite_v3_corpus_encoding_mutations.h"
#include "sqlite_v3_corpus_pointer_matrix_data.h"
#include "sqlite_v3_corpus_ref_segment_matrix_data.h"
#include "sqlite_v3_corpus_sql_matrix_data.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3::corpus {

/// Descriptor of an enumerator value that no valid or corrupt stored SQLite database state can trigger.
struct UnreachableReasonEntry {
    TypedReason      enumerator;
    std::string_view why_unreachable_from_stored_state;
};

/// Aggregate outcome counts across all corpus suites and entry points.
struct CorpusOutcomeSummary {
    std::size_t total_cases = 0;
    std::size_t refused_by_database_cases = 0;
    std::size_t stored_state_cases = 0;
    std::size_t total_cells = 0;
    std::size_t refused_expected_cells = 0;
    std::size_t refused_other_reason_cells = 0;
    std::size_t not_looked_at_cells = 0;
    std::size_t accepted_cells = 0;
    std::size_t cases_reaching_expected_reason = 0;
    std::size_t cases_refused_other_reason_only = 0;
    std::size_t cases_accepted_without_refusal = 0;
    std::size_t cases_not_looked_at_only = 0;
    std::size_t known_gap_cases = 0;
    std::size_t real_gap_cases = 0;
    std::size_t product_question_cases = 0;
};

namespace detail_cov {

using namespace detail_ref_seg;

inline void add_cov_case(std::vector<CorpusCaseDescriptor>& out,
                         std::string_view                   case_id,
                         std::string_view                   op_name,
                         std::string_view                   inv_id) {
    add_inv_case(out, inv_id, op_name);
    out.back().case_id = std::string(case_id);
}

inline void record_reached_reason(std::set<std::size_t>& verdict_reached,
                                  std::set<std::size_t>& corrupt_reached,
                                  std::set<std::size_t>& sqlite_reached,
                                  std::set<std::size_t>& record_reached,
                                  const TypedReason&     reason) {
    if (const auto* v = std::get_if<memory_v3::VerdictKind>(&reason)) {
        verdict_reached.insert(enum_list_position(*v));
    } else if (const auto* c = std::get_if<memory_v3::CorruptReason>(&reason)) {
        corrupt_reached.insert(enum_list_position(*c));
    } else if (const auto* s = std::get_if<SqliteV3ErrorReason>(&reason)) {
        sqlite_reached.insert(enum_list_position(*s));
    } else if (const auto* r = std::get_if<record_v3::RecordV3ErrorCode>(&reason)) {
        record_reached.insert(enum_list_position(*r));
    }
}

}  // namespace detail_cov

/// Deterministic supplement of stored-state fault operators targeting distinct reason enumerators not
/// already triggered as primary or secondary outcomes by the main schema, structural, pointer, and
/// encoding suites.
inline const std::vector<CorpusCaseDescriptor>& coverage_supplement_cases() {
    static const std::vector<CorpusCaseDescriptor> kCases = [] {
        std::vector<CorpusCaseDescriptor> out;
        detail_cov::add_cov_case(
            out, "coverage.corrupt.MissingEntry", "clear_relation_head_segment_entries", "corrupt.MissingEntry");
        detail_cov::add_cov_case(
            out, "coverage.corrupt.GenerationRecord", "append_mismatched_generation_to_lineage_segment",
            "corrupt.GenerationRecord");
        detail_cov::add_cov_case(
            out, "coverage.corrupt.IndexRowRecord", "point_capsule_index_and_ref_to_non_capsule_segment",
            "corrupt.IndexRowRecord");
        detail_cov::add_cov_case(
            out, "coverage.record_error.BadToken", "set_event_operation_id_token_empty", "record_error.BadToken");
        detail_cov::add_cov_case(
            out, "coverage.record_error.DuplicateEntry", "append_upcoming_takeover_journal_entry_to_first_segment",
            "record_error.DuplicateEntry");
        detail_cov::add_cov_case(
            out, "coverage.sqlite_error.IntegerOutOfRange", "set_peers_subject_above_int64_max",
            "sqlite_error.IntegerOutOfRange");
        return out;
    }();
    return kCases;
}

/// Applies one coverage-supplement operator to `db_path`.
inline AppliedCorpusMutation apply_coverage_supplement_mutation(const CleanCorpusStore&      baseline,
                                                                const CorpusCaseDescriptor&  desc,
                                                                const std::filesystem::path& db_path) {
    using namespace detail_cov;
    RawRwDb rw(db_path);
    sqlite3* db = rw.get();
    exec_sql(db, "PRAGMA foreign_keys = OFF;");
    const SqliteV3Codec      codec(db, record_v3::schema_data().configuration, false);
    const SqliteLayoutSource source(db);
    const auto&              sdata = record_v3::schema_data();

    const std::uint64_t main_owner_ord = find_owner_ord(db, baseline.owner_scope);
    const std::uint64_t main_run_ord   = find_run_ord(db, main_owner_ord, baseline.main_run_id);
    const std::uint64_t main_lin_ord   = find_lineage_ord(db, main_owner_ord, baseline.main_lineage_id);
    const std::uint64_t main_head_seq  = static_cast<std::uint64_t>(
        query_scalar(db, "SELECT sequence FROM run_ref WHERE run_ordinal = ?;",
                     {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))})
            .i64);
    const std::uint64_t main_rel_head_seq = static_cast<std::uint64_t>(
        query_scalar(db, "SELECT sequence FROM relation_ref WHERE parent_run_ordinal = ?;",
                     {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord))})
            .i64);

    AppliedCorpusMutation out;
    const std::string&    cid = desc.case_id;

    if (cid == "coverage.corrupt.MissingEntry") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(main_rel_head_seq))};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "relation_segment", "parent_run_ordinal = ? AND sequence = ?", args);
        const auto               hdr      = record_v3::decode_segment_header(orig.header);
        const record_v3::Segment next_seg = encode_raw_segment_bypass(hdr, {});
        update_segment_blobs_recorded(
            db, "relation_segment",
            "parent=" + baseline.main_run_id + ",seq=" + std::to_string(main_rel_head_seq),
            "parent_run_ordinal = ? AND sequence = ?", args, next_seg.header, next_seg.body, false, std::nullopt,
            out.records);
        update_scalar_col_recorded(
            db, "relation_segment",
            "parent=" + baseline.main_run_id + ",seq=" + std::to_string(main_rel_head_seq), "child_run_ordinal",
            SqlValue::null_val(), "parent_run_ordinal = ? AND sequence = ?", args, out.records);
        out.poison_hook = make_segment_header_poison(
            "relation_segment", "parent_run_ordinal = ? AND sequence = ?", std::vector<SqlValue>(args));
        return out;
    }

    if (cid == "coverage.corrupt.GenerationRecord") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_lin_ord)), SqlValue::int_val(2)};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "lineage_segment", "lineage_ordinal = ? AND sequence = ?", args);
        const auto dec = record_v3::decode_segment(orig, codec.profiles(), codec.rules());

        const auto mismatched_gen = ProgramRunGeneration::create(ProgramRunGenerationData{
            baseline.owner_scope,
            baseline.peer_lineage_id,
            2U,
            baseline.main_run_id,
            memory_v3::digest('1'),
            memory_v3::digest('2'),
            memory_v3::digest('3'),
            memory_v3::digest('4'),
            memory_v3::digest('5'),
            10,
            0});
        const record_v3::Segment gen_seg = encode_standalone_record(
            codec, record_v3::StreamKind::Lineage, dec.header.profile_id, 0U, mismatched_gen.serialize_canonical());
        const auto gen_dec = record_v3::decode_segment(gen_seg, codec.profiles(), codec.rules());

        auto entries = dec.entries;
        entries.push_back(gen_dec.entries.at(0));
        const record_v3::Segment next_seg = encode_raw_segment_bypass(dec.header, entries);
        update_segment_blobs_recorded(
            db, "lineage_segment", "lineage=" + baseline.main_lineage_id + ",seq=2",
            "lineage_ordinal = ? AND sequence = ?", args, next_seg.header, next_seg.body, false, std::nullopt,
            out.records);
        update_scalar_col_recorded(
            db, "lineage_segment", "lineage=" + baseline.main_lineage_id + ",seq=2", "generation_ordinal",
            SqlValue::int_val(2), "lineage_ordinal = ? AND sequence = ?", args, out.records);
        out.poison_hook = make_segment_header_poison(
            "lineage_segment", "lineage_ordinal = ? AND sequence = ?", std::vector<SqlValue>(args));
        return out;
    }

    if (cid == "coverage.corrupt.IndexRowRecord") {
        std::string       cap_owner;
        const std::string cap_run_id  = find_capsule_run_id(db, cap_owner);
        const std::uint64_t cap_run_ord = find_run_ord(db, find_owner_ord(db, cap_owner), cap_run_id);
        const auto        seg1        = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
            return memory_v3::read_v3_run_segment(scoped_layout, codec.env(), cap_run_ord, 1U);
        });
        const std::string j1_id       = seg1.journal().id;

        delete_rows_recorded(
            db, "run_segment", "sequence", "run_ordinal = ? AND sequence = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord)), SqlValue::int_val(2)}, out.records);
        update_scalar_col_recorded(
            db, "run_ref", "run=" + cap_run_id, "sequence", SqlValue::int_val(1), "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord))}, out.records);
        update_scalar_col_recorded(
            db, "run_ref", "run=" + cap_run_id, "head_id", SqlValue::text_val(j1_id), "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord))}, out.records);
        update_scalar_col_recorded(
            db, "capsule_index", "run=" + cap_run_id, "sequence", SqlValue::int_val(1), "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord))}, out.records);
        out.poison_hook = detail_ptr::make_index_col_poison(
            "capsule_index", "sequence", -99, "run_ordinal = ?",
            {SqlValue::int_val(static_cast<std::int64_t>(cap_run_ord))});
        return out;
    }

    if (cid == "coverage.record_error.BadToken") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(main_head_seq))};
        const record_v3::Segment orig =
            read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", args);
        const auto        dec     = record_v3::decode_segment(orig, codec.profiles(), codec.rules());
        auto              entries = dec.entries;
        const std::size_t ei      = find_entry_index_by_format(entries, detail::kEventFormat);
        const std::size_t slot    = find_non_envelope_slot(
            sdata, static_cast<std::uint32_t>(entries[ei].format_code),
            static_cast<std::uint32_t>(entries[ei].storage_schema_version), "operation_id");

        std::string empty_token;
        record_v3::cbor_append_text(empty_token, "");
        entries[ei].tuple = replace_tuple_slot(entries[ei].tuple, slot, empty_token, codec.rules().max_depth);
        const record_v3::Segment next_seg = encode_raw_segment_bypass(dec.header, entries);
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + baseline.main_run_id + ",seq=" + std::to_string(main_head_seq),
            "run_ordinal = ? AND sequence = ?", args, next_seg.header, next_seg.body, false, std::nullopt,
            out.records);
        out.poison_hook = make_segment_header_poison(
            "run_segment", "run_ordinal = ? AND sequence = ?", std::vector<SqlValue>(args));
        return out;
    }

    if (cid == "coverage.record_error.DuplicateEntry") {
        const auto tk_it = std::find_if(baseline.runs.begin(), baseline.runs.end(), [](const CorpusRunInfo& r) {
            return !r.is_main && !r.is_lease_run && r.head_publication.has_value();
        });
        if (tk_it == baseline.runs.end()) {
            throw std::runtime_error("no takeover candidate run in baseline");
        }
        const CorpusRunInfo& tk_run      = *tk_it;
        const auto           tk_prepared = transition::prepare_takeover(
            tk_run.owner_scope, tk_run.run_id, tk_run.head_journal_id, tk_run.fence,
            tk_run.head_publication->run_record, tk_run.head_publication->journal_record, tk_run.head_lineage);
        if (!tk_prepared.has_value()) {
            throw std::runtime_error("prepare_takeover failed for candidate run");
        }
        const std::uint64_t      tk_owner_ord = find_owner_ord(db, tk_run.owner_scope);
        const std::uint64_t      tk_run_ord   = find_run_ord(db, tk_owner_ord, tk_run.run_id);
        const auto               seg1_args = {SqlValue::int_val(static_cast<std::int64_t>(tk_run_ord)), SqlValue::int_val(1)};
        const record_v3::Segment orig_seg1 =
            read_segment_row_blobs(db, "run_segment", "run_ordinal = ? AND sequence = ?", seg1_args);
        const auto seg1_dec = record_v3::decode_segment(orig_seg1, codec.profiles(), codec.rules());

        const record_v3::Segment dup_j_seg = encode_standalone_record(
            codec, record_v3::StreamKind::Run, seg1_dec.header.profile_id, 0U,
            tk_prepared->journal_record.serialize_canonical());
        const auto dup_j_dec = record_v3::decode_segment(dup_j_seg, codec.profiles(), codec.rules());

        auto entries = seg1_dec.entries;
        entries.push_back(dup_j_dec.entries.at(0));
        const record_v3::Segment next_seg1 = encode_raw_segment_bypass(seg1_dec.header, entries);
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + tk_run.run_id + ",seq=1", "run_ordinal = ? AND sequence = ?", seg1_args,
            next_seg1.header, next_seg1.body, false, std::nullopt, out.records);
        out.poison_hook = make_segment_header_poison(
            "run_segment", "run_ordinal = ? AND sequence = ?", std::vector<SqlValue>(seg1_args));
        return out;
    }

    if (cid == "coverage.sqlite_error.IntegerOutOfRange") {
        const auto args = {SqlValue::int_val(static_cast<std::int64_t>(main_run_ord)),
                           SqlValue::int_val(static_cast<std::int64_t>(main_head_seq))};
        const std::string bad_peers = record_v3::encode_transaction_peers(std::vector<record_v3::TransactionPeer>{
            {record_v3::StreamKind::Lineage, 9223372036854775808ULL, 1U}});
        update_segment_blobs_recorded(
            db, "run_segment", "run=" + baseline.main_run_id + ",seq=" + std::to_string(main_head_seq),
            "run_ordinal = ? AND sequence = ?", args, std::nullopt, std::nullopt, true, bad_peers, out.records);
        out.poison_hook = make_segment_header_poison(
            "run_segment", "run_ordinal = ? AND sequence = ?", std::vector<SqlValue>(args));
        return out;
    }

    throw std::runtime_error("unhandled coverage supplement corpus case: " + cid);
}

inline const std::vector<ExpectedCaseMatrixRow> kCoverageSupplementExpectedMatrix = {
    ExpectedCaseMatrixRow{
        "coverage.corrupt.MissingEntry",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "coverage.corrupt.GenerationRecord",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::Accepted, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "coverage.corrupt.IndexRowRecord",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedOtherReason, record_v3::RecordV3ErrorCode::FrameBroken},
        }},
    },
    ExpectedCaseMatrixRow{
        "coverage.record_error.BadToken",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "coverage.record_error.DuplicateEntry",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::Accepted, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
    ExpectedCaseMatrixRow{
        "coverage.sqlite_error.IntegerOutOfRange",
        {{
            {MatrixOutcomeKind::NotLookedAt, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
            {MatrixOutcomeKind::RefusedExpected, {}},
        }},
    },
};

inline const std::vector<KnownGapRow> kCoverageSupplementKnownGaps = {};

/// Complete table of reason enumerators that no stored SQLite database state can trigger through store
/// open, point read, replay, history verification, or write-on-stream entries, paired with the reason.
inline const std::vector<UnreachableReasonEntry> kUnreachableReasonEnumerators = {
    // VerdictKind (13 unreachable; RunLineageOrdinalSet, SegmentKeyTaken, and UniqueKeyTaken reached via WriteOnStream)
    {memory_v3::VerdictKind::Ok,
     "Success sentinel returned when a write stage validates and commits; never reported as a refusal finding."},
    {memory_v3::VerdictKind::RefMismatch,
     "Concurrent CAS failure between planning and SQLite commit; a single-writer call against a stored database "
     "without an injected write hook always matches the ref it just read."},
    {memory_v3::VerdictKind::OrdinalKeyTaken,
     "Live writer race where an owner, run, or lineage unique key is inserted between plan and stage commit; "
     "cannot be triggered statically without an inter-transaction write hook or fault injection."},
    {memory_v3::VerdictKind::OrdinalCounterMoved,
     "Live writer race where next_ordinal advances between planning and commit; single-connection SQLite reads "
     "MAX(ordinal)+1 directly via SqliteLayoutSource::next_ordinal inside the write lock."},
    {memory_v3::VerdictKind::UnknownOrdinal,
     "Stage builder self-consistency check that every referenced owner, run, or lineage ordinal was allocated; "
     "no stored row absent from tables can pass planning unless deleted concurrently by a write hook."},
    {memory_v3::VerdictKind::OwnerMismatch,
     "In-memory stage cross-owner guard checked during validate_v3_stage; SQLite planning only looks up ordinals "
     "within the target owner_scope, and cross-owner corruption is caught earlier by CorruptReason::OwnerMismatch."},
    {memory_v3::VerdictKind::NotDense,
     "Stage append sequence guard requiring ref.sequence + 1; reader validation first rejects extra segments above "
     "ref with CorruptReason::BeyondRef before planning an append."},
    {memory_v3::VerdictKind::AppendRefMismatch,
     "Internal write-plan invariant requiring every staged segment append and ref move to pair identically; "
     "store planners always construct matching pairs."},
    {memory_v3::VerdictKind::DanglingIndexRow,
     "Internal write-plan invariant linking staged index rows to staged appends in the same transaction; store "
     "planners never omit or mismatch index rows relative to their own appends."},
    {memory_v3::VerdictKind::BadPeer,
     "Internal write-plan invariant requiring segment peers to name other segments of the same stage; transaction "
     "encoders only emit valid intra-transaction peer coordinates."},
    {memory_v3::VerdictKind::BadRefColumns,
     "Internal stage check on proposed next run_ref columns (lease pairing and command sequence bounds); writers "
     "construct valid next columns before staging."},
    {memory_v3::VerdictKind::ConflictingRefExpectation,
     "Stage invariant forbidding two conflicting read expectations for one ref in one transaction; a single-store "
     "writer never reads two different tuples for the same stream key."},
    {memory_v3::VerdictKind::TargetCollected,
     "Stage write refusal triggered when concurrent v3 garbage collection collects a referenced segment or edge target "
     "between planning and stage validation/commit; single-store mutations without concurrent GC cannot create this race."},
    {memory_v3::VerdictKind::RetryableConflict,
     "Stage write refusal triggered when an immediate shared_blob foreign key or concurrent PG serialization race "
     "evicts or conflicts with a staged shared_blob edge; single-store Step 2a SQLite mutations without shared_blob "
     "eviction cannot trigger this race."},

    // CorruptReason (1 unreachable; 30 reached)
    {memory_v3::CorruptReason::UnknownFormat,
     "decode_segment_at rebuilds all entries in TransactionDecoder (throwing RecordV3ErrorCode::UnknownFormat) "
     "before read_v3_run_segment/lineage/relation inspects format_of(), making CorruptReason::UnknownFormat "
     "unreachable from stored segment bytes."},

    // SqliteV3ErrorReason (9 unreachable; 8 reached including StageRefused via WriteOnStream)
    {SqliteV3ErrorReason::InvalidWriteFormat,
     "Thrown only when opening a store with Options::write_format other than 2 or 3; all store entries open "
     "stores with the schema write_format constant."},
    {SqliteV3ErrorReason::ForeignKeysOff,
     "Opening SQLiteProgramTransitionStore runs PRAGMA foreign_keys = ON before checking it; a stored DB file "
     "cannot disable connection PRAGMA foreign_keys persistently."},
    {SqliteV3ErrorReason::V3StreamUnderWriteFormat2,
     "Thrown only when opening a v3-populated store with Options::write_format == 2; the v3 corpus store entries "
     "always open with schema::kV3WriteFormat (3)."},
    {SqliteV3ErrorReason::BindLengthExceeded,
     "Requires binding a SQLite blob/text parameter larger than std::numeric_limits<int>::max() (2 GiB), while "
     "record/segment size limits refuse oversized inputs earlier."},
    {SqliteV3ErrorReason::UncapturedSnapshotStream,
     "Guarded internal lookup when a write planner queries a stream not listed in its open_write_source capture "
     "set; all v3 writers pre-declare every stream they inspect."},
    {SqliteV3ErrorReason::TransactionAlreadyActive,
     "Programming-contract error when SqlTransactionGuard::begin_immediate is called twice on one active guard; "
     "unreachable from stored state."},
    {SqliteV3ErrorReason::TransactionNotActive,
     "Programming-contract error when SqlTransactionGuard::commit or rollback is called with no active "
     "transaction; unreachable from stored state."},
    {SqliteV3ErrorReason::DataVersionUnavailable,
     "Thrown only when the connection's PRAGMA data_version cannot be prepared, stepped or read as an integer "
     "(or when a test seam withholds it); a stored database file cannot make the pragma fail."},
    {SqliteV3ErrorReason::ReentrantStoreCall,
     "Programming-contract error when a callback made under the store's lock calls back into the same store; "
     "only the test-only lock-order observer calls out, and no stored state can make it do so."},

    // RecordV3ErrorCode (14 unreachable; 38 reached)
    {record_v3::RecordV3ErrorCode::UnknownContainerVersion,
     "In stored SQLite v3 databases, codec_profile rows are validated by SqliteV3Codec::reload_profiles at store "
     "open and wrap container_version errors into SqliteV3ErrorReason::CodecProfileMismatch before segment reads."},
    {record_v3::RecordV3ErrorCode::UnknownCodec,
     "Validated at codec_profile restore (wrapped into SqliteV3ErrorReason::CodecProfileMismatch) and store "
     "configuration construction; stored segment headers reference profile_id rather than codec_id directly."},
    {record_v3::RecordV3ErrorCode::CodecUnavailable,
     "This build compiles with streamed-zstd enabled and codec_profile validates codec availability at open, "
     "wrapping any mismatch into SqliteV3ErrorReason::CodecProfileMismatch."},
    {record_v3::RecordV3ErrorCode::BadRecordText,
     "Text-ingestion refusal on JSON record text passed into TransactionEncoder or visible_entry_of; stored SQLite "
     "segments hold CBOR tuples whose rebuilt output is valid JSON unless CorruptReason fires earlier."},
    {record_v3::RecordV3ErrorCode::UndeclaredMember,
     "Encoder-front-door refusal on raw JSON text containing an unknown key; stored SQLite tuples are positional "
     "CBOR arrays without key names."},
    {record_v3::RecordV3ErrorCode::ReferenceMismatch,
     "Encoder check during add_record_tree when two occurrences of the same id supply conflicting text; stored "
     "tuples encode own_id references without inline candidate text."},
    {record_v3::RecordV3ErrorCode::ReferenceCycle,
     "The record schema reference graph among declared formats is strictly acyclic (publication -> run/journal/"
     "event/command/lineage/generation -> invocation/result), so stored reference fields cannot form a cycle."},
    {record_v3::RecordV3ErrorCode::BadScope,
     "Encoder/decoder API contract guard for empty scope sequences, out-of-range segment indices, or visible "
     "entry versions mismatching text; SQLite layout always constructs valid non-zero SegmentKey scopes."},
    {record_v3::RecordV3ErrorCode::CorruptBody,
     "Streamed zstd decompression failure inside read_frame; SqliteV3Codec::read_env and env construct StreamReadEnv "
     "with dictionaries = nullptr (and dictionaries.json has none), so decode_frame rejects any streamed-zstd "
     "profile with RecordV3ErrorCode::UnknownProfile before read_frame inspects body bytes."},
    {record_v3::RecordV3ErrorCode::AllocationFailed,
     "Returned only on host out-of-memory or zstd decompression context allocation failure; not a stored "
     "invariant violation."},
    {record_v3::RecordV3ErrorCode::UnknownFieldTableVersion,
     "Validated at codec_profile restore during store open and converted to "
     "SqliteV3ErrorReason::CodecProfileMismatch before any stored segment is decoded."},
    {record_v3::RecordV3ErrorCode::NoSegmentForStream,
     "TransactionEncoder::add_record_tree routing error when a writer supplies no unique target segment for an "
     "embedded record stream; store writers route every stream explicitly."},
};

/// Unified collection of all known gaps recorded across every suite.
inline std::vector<KnownGapRow> collect_all_known_gaps() {
    std::vector<KnownGapRow> gaps;
    for (const KnownGapRow& row : kSqlSchemaKnownGaps) {
        gaps.push_back(row);
    }
    for (const KnownGapRow& row : kRefSegmentIndexKnownGaps) {
        gaps.push_back(row);
    }
    for (const KnownGapRow& row : kCoupledKnownGaps) {
        gaps.push_back(row);
    }
    for (const KnownGapRow& row : kPointerMisdirectionKnownGaps) {
        gaps.push_back(row);
    }
    for (const KnownGapRow& row : kEquivalentEncodingKnownGaps) {
        gaps.push_back(row);
    }
    for (const KnownGapRow& row : kCoverageSupplementKnownGaps) {
        gaps.push_back(row);
    }
    return gaps;
}

/// Filters `collect_all_known_gaps()` to cases where all reader entries accept the damaged state.
inline std::vector<KnownGapRow> collect_real_gaps() {
    std::vector<KnownGapRow> out;
    for (const KnownGapRow& row : collect_all_known_gaps()) {
        if (row.kind == KnownGapKind::RealGap) {
            out.push_back(row);
        }
    }
    return out;
}

/// Filters `collect_all_known_gaps()` to cases where readers refuse with another reason than the inventory's.
inline std::vector<KnownGapRow> collect_product_questions() {
    std::vector<KnownGapRow> out;
    for (const KnownGapRow& row : collect_all_known_gaps()) {
        if (row.kind == KnownGapKind::ProductQuestion) {
            out.push_back(row);
        }
    }
    return out;
}

/// Unified collection of all mutations refused by the unmodified SQLite schema.
inline std::vector<RefusedByDatabaseRow> collect_all_refused_by_database() {
    std::vector<RefusedByDatabaseRow> refused;
    for (const RefusedByDatabaseRow& row : kSqlSchemaRefusedByDatabase) {
        refused.push_back(row);
    }
    for (const RefusedByDatabaseRow& row : kPointerMisdirectionRefusedByDatabase) {
        refused.push_back(row);
    }
    return refused;
}

/// Computes outcome counts and reached-enumerator sets across all suites from the outcome matrices.
template <std::size_t SqlN, std::size_t SqlRefN>
inline CorpusOutcomeSummary compute_corpus_summary_and_reached(
    const std::array<ExpectedCaseMatrixRow, SqlN>&   sql_matrix,
    const std::array<RefusedByDatabaseRow, SqlRefN>& sql_refused,
    std::set<std::size_t>&                           verdict_reached,
    std::set<std::size_t>&                           corrupt_reached,
    std::set<std::size_t>&                           sqlite_reached,
    std::set<std::size_t>&                           record_reached,
    std::vector<std::string_view>*                   all_observed_gap_ids_out = nullptr,
    std::vector<std::string_view>*                   real_gap_ids_out = nullptr,
    std::vector<std::string_view>*                   product_question_ids_out = nullptr) {
    verdict_reached.clear();
    corrupt_reached.clear();
    sqlite_reached.clear();
    record_reached.clear();
    if (all_observed_gap_ids_out != nullptr) {
        all_observed_gap_ids_out->clear();
    }
    if (real_gap_ids_out != nullptr) {
        real_gap_ids_out->clear();
    }
    if (product_question_ids_out != nullptr) {
        product_question_ids_out->clear();
    }

    std::vector<const InvariantEntry*> sql_invariants;
    for (const auto& entry : corpus_inventory()) {
        if (entry.source == InvariantSource::SqlSchema) {
            sql_invariants.push_back(&entry);
        }
    }
    if (sql_invariants.size() != sql_matrix.size() + sql_refused.size()) {
        throw std::runtime_error("SQL matrix + database-refused count differs from SQL inventory count");
    }

    CorpusOutcomeSummary summary;
    const auto accumulate_row = [&](std::string_view             case_id,
                                    const TypedReason&           expected_reason,
                                    const ExpectedCaseMatrixRow& row) {
        if (row.case_id != case_id) {
            throw std::runtime_error("matrix case_id mismatch: " + std::string(row.case_id) +
                                     " vs " + std::string(case_id));
        }
        ++summary.total_cases;
        ++summary.stored_state_cases;
        bool any_expected = false;
        bool any_other    = false;
        bool any_accepted = false;
        for (std::size_t ei = 0; ei < kAllCorpusEntries.size(); ++ei) {
            const MatrixCell& cell = row.cells[ei];
            ++summary.total_cells;
            switch (cell.kind) {
                case MatrixOutcomeKind::RefusedExpected:
                    ++summary.refused_expected_cells;
                    any_expected = true;
                    detail_cov::record_reached_reason(
                        verdict_reached, corrupt_reached, sqlite_reached, record_reached, expected_reason);
                    break;
                case MatrixOutcomeKind::RefusedOtherReason:
                    ++summary.refused_other_reason_cells;
                    any_other = true;
                    detail_cov::record_reached_reason(
                        verdict_reached, corrupt_reached, sqlite_reached, record_reached, cell.other_reason);
                    break;
                case MatrixOutcomeKind::NotLookedAt:
                    ++summary.not_looked_at_cells;
                    break;
                case MatrixOutcomeKind::Accepted:
                    ++summary.accepted_cells;
                    any_accepted = true;
                    break;
            }
        }
        if (any_expected) {
            ++summary.cases_reaching_expected_reason;
        } else {
            ++summary.known_gap_cases;
            if (all_observed_gap_ids_out != nullptr) {
                all_observed_gap_ids_out->push_back(row.case_id);
            }
            bool any_reader_refused_other = false;
            for (std::size_t ei = 0; ei < 4U && ei < kAllCorpusEntries.size(); ++ei) {
                if (row.cells[ei].kind == MatrixOutcomeKind::RefusedOtherReason) {
                    any_reader_refused_other = true;
                    break;
                }
            }
            if (any_reader_refused_other) {
                ++summary.product_question_cases;
                if (product_question_ids_out != nullptr) {
                    product_question_ids_out->push_back(row.case_id);
                }
            } else {
                ++summary.real_gap_cases;
                if (real_gap_ids_out != nullptr) {
                    real_gap_ids_out->push_back(row.case_id);
                }
            }
            if (any_other) {
                ++summary.cases_refused_other_reason_only;
            } else if (any_accepted) {
                ++summary.cases_accepted_without_refusal;
            } else {
                ++summary.cases_not_looked_at_only;
            }
        }
    };

    const auto accumulate_partitioned = [&](std::size_t count,
                                            auto&&      case_id_at,
                                            auto&&      reason_at,
                                            const auto& stored_rows,
                                            const auto& refused_rows) {
        std::size_t mat_idx = 0;
        std::size_t ref_idx = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const std::string_view cid         = case_id_at(i);
            const bool             matches_ref = ref_idx < refused_rows.size() && refused_rows[ref_idx].case_id == cid;
            const bool             matches_mat = mat_idx < stored_rows.size() && stored_rows[mat_idx].case_id == cid;
            if (matches_ref == matches_mat) {
                throw std::runtime_error(
                    matches_ref ? "case present in both stored matrix and database-refused table: " + std::string(cid)
                                : "case missing from both stored matrix and database-refused table: " + std::string(cid));
            }
            if (matches_ref) {
                ++summary.total_cases;
                ++summary.refused_by_database_cases;
                ++ref_idx;
            } else {
                accumulate_row(cid, reason_at(i), stored_rows[mat_idx]);
                ++mat_idx;
            }
        }
        if (mat_idx != stored_rows.size() || ref_idx != refused_rows.size()) {
            throw std::runtime_error("unconsumed rows in suite matrix or database-refused table");
        }
    };

    accumulate_partitioned(
        sql_invariants.size(),
        [&](std::size_t i) -> std::string_view { return sql_invariants[i]->id; },
        [&](std::size_t i) -> const TypedReason& { return sql_invariants[i]->expected_reason; },
        sql_matrix, sql_refused);

    const std::vector<RefusedByDatabaseRow> kNoRefused;
    const auto accumulate_suite = [&](const std::vector<CorpusCaseDescriptor>& cases,
                                      const std::vector<ExpectedCaseMatrixRow>& rows,
                                      const std::vector<RefusedByDatabaseRow>&  refused) {
        if (cases.size() != rows.size() + refused.size()) {
            throw std::runtime_error("suite matrix + database-refused size differs from descriptor count");
        }
        accumulate_partitioned(
            cases.size(),
            [&](std::size_t i) -> std::string_view { return cases[i].case_id; },
            [&](std::size_t i) -> const TypedReason& { return cases[i].expected_reason; },
            rows, refused);
    };

    accumulate_suite(ref_segment_index_cases(), kRefSegmentIndexExpectedMatrix, kNoRefused);
    accumulate_suite(coupled_corpus_cases(), kCoupledExpectedMatrix, kNoRefused);
    accumulate_suite(
        pointer_misdirection_cases(), kPointerMisdirectionExpectedMatrix, kPointerMisdirectionRefusedByDatabase);
    accumulate_suite(equivalent_encoding_cases(), kEquivalentEncodingExpectedMatrix, kNoRefused);
    accumulate_suite(coverage_supplement_cases(), kCoverageSupplementExpectedMatrix, kNoRefused);

    return summary;
}

template <typename UnreachableRange>
[[nodiscard]] inline std::string format_corpus_summary_report(
    const CorpusOutcomeSummary& summary,
    const std::vector<KnownGapRow>& real_gaps,
    const std::vector<KnownGapRow>& product_questions,
    const UnreachableRange& unreachable_reasons) {
    std::string report = "SQLite v3 Corruption Corpus Summary\n";
    report += "cases generated: " + std::to_string(summary.total_cases) + "\n";
    report += "refused by the database: " + std::to_string(summary.refused_by_database_cases) + "\n";
    report += "detected with the inventory's reason: " +
              std::to_string(summary.cases_reaching_expected_reason) + "\n";
    report += "real gaps (" + std::to_string(real_gaps.size()) + "):\n";
    for (const KnownGapRow& gap : real_gaps) {
        report += "  - ";
        report.append(gap.case_id);
        report += "\n";
    }
    report += "questions for the product (" + std::to_string(product_questions.size()) + "):\n";
    for (const KnownGapRow& question : product_questions) {
        report += "  - ";
        report.append(question.case_id);
        report += "\n";
    }
    report += "unreachable reason values (" + std::to_string(unreachable_reasons.size()) + "):\n";
    for (const UnreachableReasonEntry& entry : unreachable_reasons) {
        report += "  - " + describe_typed_reason(entry.enumerator) + "\n";
    }
    return report;
}

}  // namespace neograph::program::detail::sqlite_v3::corpus
