#include "postgres_v3_writer.h"

#include "postgres_pipeline.h"
#include "postgres_v3_error.h"
#include "record_v3_schema.h"

#include <postgres_v3_schema_generated.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neograph::program::detail::postgres_v3 {
namespace {

// What a statement of the write stands for: what a server refusal of it means.
enum class Role : std::uint8_t {
    SharedBlob,
    LineageSet,
    Segment,
    IndexRow,
    SegmentEdge,
    SegmentBlobEdge,
    RefMove,
    ReadRef,
    RaiseWriteFormat,
    Commit,
};

struct Statement {
    std::string_view                        sql;
    std::vector<std::optional<std::string>> values;
    std::vector<detail::PgWireFormat>       formats;
    Role                                    role = Role::Commit;
    record_v3::SegmentKey                   segment;                         // Segment
    memory_v3::IndexKind                    index = memory_v3::IndexKind::EffectId;  // IndexRow
    record_v3::StreamKind                   kind  = record_v3::StreamKind::Run;      // RefMove, ReadRef
    std::uint64_t                           subject = 0;                     // LineageSet (the run), RefMove, ReadRef
    std::vector<std::uint64_t>              batch_subjects;                  // ReadRef (batched absent checks)
    std::optional<memory_v3::RefTuple>      expected;                        // RefMove, ReadRef

    void text(std::string value) {
        values.emplace_back(std::move(value));
        formats.push_back(detail::PgWireFormat::Text);
    }
    void bytes(std::string value) {
        values.emplace_back(std::move(value));
        formats.push_back(detail::PgWireFormat::Binary);
    }
    void null(detail::PgWireFormat format = detail::PgWireFormat::Text) {
        values.emplace_back(std::nullopt);
        formats.push_back(format);
    }
};

std::string integer(std::uint64_t value, std::string_view field) {
    if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw PostgresV3Error(PostgresV3ErrorReason::IntegerOutOfRange,
                              "PostgreSQL v3 " + std::string(field) + " exceeds signed 64-bit range");
    }
    return std::to_string(value);
}

void add_integer(Statement& s, std::uint64_t value, std::string_view field) { s.text(integer(value, field)); }
void add_integer(Statement& s, const std::optional<std::uint64_t>& value, std::string_view field) {
    if (value) {
        s.text(integer(*value, field));
    } else {
        s.null();
    }
}

std::uint64_t stream_kind_pg_code(record_v3::StreamKind kind) {
    const auto* entry = record_v3::find_stream_kind(kind);
    if (!entry) throw std::invalid_argument("unknown StreamKind");
    return entry->code;
}
void add_text(Statement& s, const std::string& value) { s.text(value); }
void add_text(Statement& s, const std::optional<std::string>& value) {
    if (value) {
        s.text(*value);
    } else {
        s.null();
    }
}
void add_bytes(Statement& s, const std::string& value) { s.bytes(value); }
void add_bytes(Statement& s, const std::optional<std::string>& value) {
    if (value) {
        s.bytes(*value);
    } else {
        s.null(detail::PgWireFormat::Binary);
    }
}

void append_int_array_elem(std::string& dst, bool first, std::uint64_t value, std::string_view field) {
    if (!first) dst.push_back(',');
    dst += integer(value, field);
}

void append_opt_int_array_elem(std::string& dst, bool first, const std::optional<std::uint64_t>& value,
                               std::string_view field) {
    if (!first) dst.push_back(',');
    if (value) dst += integer(*value, field);
    else dst += "NULL";
}

void append_be32(std::string& dst, std::uint32_t v) {
    const char buf[4] = {
        static_cast<char>((v >> 24U) & 0xFFU),
        static_cast<char>((v >> 16U) & 0xFFU),
        static_cast<char>((v >> 8U) & 0xFFU),
        static_cast<char>(v & 0xFFU),
    };
    dst.append(buf, 4);
}

template <typename AccessorFn>
std::string encode_binary_bytea_array(std::size_t count, std::size_t total_payload_bytes, AccessorFn&& elem_at) {
    constexpr std::uint32_t kByteaOid = 17U;
    if (count > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        throw std::overflow_error("PostgreSQL binary bytea[] element count exceeds int32 range");
    }
    bool has_null = false;
    for (std::size_t i = 0; i < count; ++i) {
        if (!elem_at(i).has_value()) {
            has_null = true;
            break;
        }
    }
    std::string out;
    if (count == 0) {
        out.reserve(12);
        append_be32(out, 0U);
        append_be32(out, 0U);
        append_be32(out, kByteaOid);
        return out;
    }
    out.reserve(20 + count * 4 + total_payload_bytes);
    append_be32(out, 1U);
    append_be32(out, has_null ? 1U : 0U);
    append_be32(out, kByteaOid);
    append_be32(out, static_cast<std::uint32_t>(count));
    append_be32(out, 1U);
    for (std::size_t i = 0; i < count; ++i) {
        const std::optional<std::string_view> elem = elem_at(i);
        if (!elem.has_value()) {
            append_be32(out, 0xFFFFFFFFU);
            continue;
        }
        if (elem->size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
            throw std::overflow_error("PostgreSQL binary bytea element exceeds int32 range");
        }
        append_be32(out, static_cast<std::uint32_t>(elem->size()));
        if (!elem->empty()) out.append(elem->data(), elem->size());
    }
    return out;
}

void append_text_array_elem(std::string& dst, bool first, std::string_view value) {
    if (!first) dst.push_back(',');
    dst.push_back('"');
    for (char ch : value) {
        if (ch == '\\' || ch == '"') dst.push_back('\\');
        dst.push_back(ch);
    }
    dst.push_back('"');
}

void append_opt_text_array_elem(std::string& dst, bool first, const std::optional<std::string>& value) {
    if (value) {
        append_text_array_elem(dst, first, *value);
    } else {
        if (!first) dst.push_back(',');
        dst += "NULL";
    }
}

std::uint64_t owner_of(const std::map<std::uint64_t, std::uint64_t>& owners, std::uint64_t ordinal) {
    const auto found = owners.find(ordinal);
    if (found == owners.end()) throw std::logic_error("the stage names a subject it holds no owner for");
    return found->second;
}

// The stage's own answers to the shared stage rules: the refs it moves or read are at the tuples it expects (the
// guarded statements hold them there on the server), the subjects it named are under the owners it named them under,
// and no key it writes is held (the primary keys refuse a held one on the server).
class StagedLayout final : public memory_v3::V3LayoutSource {
public:
    explicit StagedLayout(const PostgresStageState& state) noexcept : state_(state) {}

    [[nodiscard]] std::uint64_t serial() const noexcept override { return state_.layout_serial; }
    [[nodiscard]] bool          validates_external_segment_existence() const noexcept override { return false; }
    [[nodiscard]] bool          has_complete_ordinal_table() const noexcept override { return false; }
    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view) const override { return std::nullopt; }
    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t, std::string_view) const override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t, std::string_view) const override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run) const override {
        return held(state_.run_owners, run);
    }
    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage) const override {
        return held(state_.lineage_owners, lineage);
    }
    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t) const override { return std::nullopt; }
    [[nodiscard]] bool has_owner(std::uint64_t owner) const override { return state_.owners.count(owner) != 0; }
    [[nodiscard]] std::uint64_t next_ordinal(memory_v3::OrdinalSpace) const override {
        throw PostgresV3Error(PostgresV3ErrorReason::OrdinalAssignedByDatabase,
                              "PostgreSQL v3 ordinals are assigned by the database at insert");
    }
    [[nodiscard]] std::optional<memory_v3::RunRef> run_ref(std::uint64_t run) const override {
        const auto tuple = expected_tuple(record_v3::StreamKind::Run, run);
        if (!tuple) return std::nullopt;
        memory_v3::RunRef ref;
        ref.sequence = tuple->sequence;
        ref.fence    = tuple->fence.value_or(0);
        ref.head_id  = tuple->head_id;
        ref.from_v2  = expected_from_v2(record_v3::StreamKind::Run, run);
        return ref;
    }
    [[nodiscard]] std::optional<memory_v3::RelationRef> relation_ref(memory_v3::RelationSubject subject) const override {
        const auto tuple = expected_tuple(record_v3::StreamKind::Relation, subject.ordinal);
        if (!tuple) return std::nullopt;
        memory_v3::RelationRef ref;
        ref.sequence = tuple->sequence;
        ref.head_id  = tuple->head_id;
        ref.from_v2  = expected_from_v2(record_v3::StreamKind::Relation, subject.ordinal);
        return ref;
    }
    [[nodiscard]] std::optional<memory_v3::LineageRef> lineage_ref(std::uint64_t lineage) const override {
        const auto tuple = expected_tuple(record_v3::StreamKind::Lineage, lineage);
        if (!tuple) return std::nullopt;
        memory_v3::LineageRef ref;
        ref.sequence = tuple->sequence;
        ref.head_id  = tuple->head_id;
        ref.from_v2  = expected_from_v2(record_v3::StreamKind::Lineage, lineage);
        return ref;
    }
    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t, std::uint64_t,
                                                                 std::string_view) const override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(std::uint64_t, std::uint64_t,
                                                               std::string_view) const override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(std::uint64_t, std::uint64_t,
                                                                      std::string_view) const override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<memory_v3::GenerationLocator> generation(std::uint64_t, std::uint64_t,
                                                                         std::uint64_t) const override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<memory_v3::ReencodedStreamInfo> reencoded_stream_info(
        memory_v3::StreamId) const override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<memory_v3::SharedBlobRow> find_shared_blob(std::uint64_t    owner_ordinal,
                                                                           std::string_view digest) const override {
        const auto found =
            state_.staged.shared_blobs.find(memory_v3::SharedBlobKey{owner_ordinal, std::string(digest)});
        if (found != state_.staged.shared_blobs.end()) {
            return found->second;
        }
        return std::nullopt;
    }
    [[nodiscard]] bool has_segment_blob_edge(std::uint64_t       owner_ordinal,
                                             record_v3::StreamKind src_stream_kind,
                                             std::uint64_t       src_subject_ordinal,
                                             std::uint64_t       src_sequence,
                                             std::string_view    blob_digest) const override {
        return state_.staged.segment_blob_edges.count(memory_v3::SegmentBlobEdge{
                   owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, std::string(blob_digest)}) != 0;
    }
    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t, memory_v3::RelationSubject,
                                                             std::uint64_t) const override {
        return std::nullopt;
    }
    [[nodiscard]] bool has_child_row(std::uint64_t, memory_v3::RelationSubject, std::uint64_t,
                                     std::uint64_t) const override {
        return false;
    }
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
        std::uint64_t, memory_v3::RelationSubject) const override {
        return {};
    }
    [[nodiscard]] std::optional<memory_v3::StoredSegmentColumns> segment_columns(
        const record_v3::SegmentKey&) const override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<std::uint64_t> first_sequence(record_v3::StreamKind kind,
                                                              std::uint64_t         subject) const override {
        if (!expected_tuple(kind, subject)) return std::nullopt;
        if (const auto it = state_.first_sequences.find(memory_v3::StreamId{kind, subject});
            it != state_.first_sequences.end()) {
            return it->second;
        }
        return std::uint64_t{1};
    }
    [[nodiscard]] std::optional<std::uint64_t> head_sequence(record_v3::StreamKind kind,
                                                             std::uint64_t subject) const override {
        const auto tuple = expected_tuple(kind, subject);
        return tuple ? std::optional<std::uint64_t>(tuple->sequence) : std::nullopt;
    }
    [[nodiscard]] std::optional<record_v3::StreamHead> head(record_v3::StreamKind, std::uint64_t) const override {
        throw std::logic_error("the stage rules do not read a stream head");
    }
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_write_source(
        std::span<const memory_v3::StreamId>) const override {
        throw std::logic_error("the stage rules do not read segments");
    }
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_point_read_source(
        const record_v3::SegmentKey&) const override {
        throw std::logic_error("the stage rules do not read segments");
    }

private:
    static std::optional<std::uint64_t> held(const std::map<std::uint64_t, std::uint64_t>& owners, std::uint64_t key) {
        const auto found = owners.find(key);
        return found == owners.end() ? std::nullopt : std::optional<std::uint64_t>(found->second);
    }

    [[nodiscard]] std::optional<memory_v3::RefTuple> expected_tuple(record_v3::StreamKind kind,
                                                                    std::uint64_t        subject) const {
        const memory_v3::V3StageState& staged = state_.staged;
        const auto                     moved  = [&](const auto& moves) -> std::optional<std::optional<memory_v3::RefTuple>> {
            for (const auto& move : moves) {
                if (move.subject == subject) return move.expected;
            }
            return std::nullopt;
        };
        std::optional<std::optional<memory_v3::RefTuple>> found;
        switch (kind) {
            case record_v3::StreamKind::Run: found = moved(staged.run_moves); break;
            case record_v3::StreamKind::Relation: found = moved(staged.relation_moves); break;
            case record_v3::StreamKind::Lineage: found = moved(staged.lineage_moves); break;
            case record_v3::StreamKind::CoreThread: break;
        }
        if (found) return *found;
        for (const memory_v3::V3ReadRef& read : staged.read_refs) {
            if (read.kind == kind && read.subject == subject) return read.expected;
        }
        return std::nullopt;
    }

    [[nodiscard]] bool expected_from_v2(record_v3::StreamKind kind, std::uint64_t subject) const {
        const memory_v3::StreamId id{kind, subject};
        if (const auto it = state_.ref_from_v2.find(id); it != state_.ref_from_v2.end()) {
            return it->second;
        }
        if (const auto it = state_.first_sequences.find(id); it != state_.first_sequences.end() && it->second > 1) {
            return true;
        }
        const memory_v3::V3StageState& staged = state_.staged;
        const auto                     find   = [&](const auto& moves) -> bool {
            for (const auto& move : moves) {
                if (move.subject == subject) return move.expected.has_value() && move.next.from_v2;
            }
            return false;
        };
        switch (kind) {
            case record_v3::StreamKind::Run: return find(staged.run_moves);
            case record_v3::StreamKind::Relation: return find(staged.relation_moves);
            case record_v3::StreamKind::Lineage: return find(staged.lineage_moves);
            case record_v3::StreamKind::CoreThread: break;
        }
        return false;
    }

    const PostgresStageState& state_;
};

memory_v3::StageVerdict ordinal_verdict(memory_v3::VerdictKind kind, memory_v3::OrdinalSpace space,
                                        std::uint64_t ordinal, std::string detail) {
    memory_v3::StageVerdict verdict;
    verdict.kind          = kind;
    verdict.ordinal_space = space;
    verdict.ordinal       = ordinal;
    verdict.detail        = std::move(detail);
    return verdict;
}

// The current tuple of a ref, read after the refusal was rolled back: what the refusal's verdict reports as `actual`.
std::optional<memory_v3::RefTuple> current_tuple(PGconn* connection, record_v3::StreamKind kind, std::uint64_t subject) {
    const PostgresLayoutSource layout(connection);
    switch (kind) {
        case record_v3::StreamKind::Run:
            if (const auto ref = layout.run_ref(subject)) return memory_v3::RefTuple{ref->sequence, ref->fence, ref->head_id};
            return std::nullopt;
        case record_v3::StreamKind::Relation:
            if (const auto ref = layout.relation_ref(memory_v3::RelationSubject{subject})) {
                return memory_v3::RefTuple{ref->sequence, std::nullopt, ref->head_id};
            }
            return std::nullopt;
        case record_v3::StreamKind::Lineage:
            if (const auto ref = layout.lineage_ref(subject)) {
                return memory_v3::RefTuple{ref->sequence, std::nullopt, ref->head_id};
            }
            return std::nullopt;
        case record_v3::StreamKind::CoreThread: break;
    }
    return std::nullopt;
}

memory_v3::StageVerdict ref_verdict(PGconn* connection, const Statement& statement) {
    memory_v3::StageVerdict verdict;
    verdict.kind   = memory_v3::VerdictKind::RefMismatch;
    verdict.detail = statement.role == Role::ReadRef ? "a ref the write read moved before the commit"
                                                     : "a compare-and-set of a moved ref changed no row";
    if (!statement.batch_subjects.empty()) {
        for (const std::uint64_t subj : statement.batch_subjects) {
            std::optional<memory_v3::RefTuple> actual = current_tuple(connection, statement.kind, subj);
            if (!statement.expected.has_value() && actual.has_value()) {
                memory_v3::RefMismatch mismatch;
                mismatch.kind             = statement.kind;
                mismatch.subject          = subj;
                mismatch.expected         = std::nullopt;
                mismatch.actual           = std::move(actual);
                mismatch.presence_differs = true;
                verdict.refs.push_back(std::move(mismatch));
            }
        }
        if (!verdict.refs.empty()) return verdict;
        memory_v3::RefMismatch fallback;
        fallback.kind             = statement.kind;
        fallback.subject          = statement.subject;
        fallback.expected         = statement.expected;
        fallback.actual           = current_tuple(connection, statement.kind, statement.subject);
        fallback.presence_differs = fallback.expected.has_value() != fallback.actual.has_value();
        verdict.refs.push_back(std::move(fallback));
        return verdict;
    }
    memory_v3::RefMismatch mismatch;
    mismatch.kind     = statement.kind;
    mismatch.subject  = statement.subject;
    mismatch.expected = statement.expected;
    mismatch.actual   = current_tuple(connection, statement.kind, statement.subject);
    if (!mismatch.expected || !mismatch.actual) {
        mismatch.presence_differs = mismatch.expected.has_value() != mismatch.actual.has_value();
    } else {
        mismatch.sequence_differs = mismatch.expected->sequence != mismatch.actual->sequence;
        mismatch.fence_differs    = mismatch.expected->fence != mismatch.actual->fence;
        mismatch.head_id_differs  = mismatch.expected->head_id != mismatch.actual->head_id;
    }
    verdict.refs.push_back(std::move(mismatch));
    return verdict;
}

// The statements of the stage, in the order they are sent, and the steps that follow their groups.
struct Batch {
    std::vector<Statement>                                    statements;
    std::vector<std::pair<std::size_t, PostgresWriteStep>>    steps;  // fired after the statement count reaches .first

    void step(PostgresWriteStep at) { steps.emplace_back(statements.size(), at); }
};

void emit_shared_blobs(std::vector<Statement>& out, std::span<const PostgresStageState* const> stages) {
    std::map<memory_v3::SharedBlobKey, const memory_v3::SharedBlobRow*> deduped;
    for (const PostgresStageState* state : stages) {
        if (!state) throw std::invalid_argument("null stage state in batch");
        for (const auto& [bkey, blob] : state->staged.shared_blobs) {
            if (blob.owner_ordinal == 0 || blob.digest.size() != schema::kDigestBytes || blob.codec != 0 ||
                blob.raw_bytes_len == 0 || !blob.body || blob.body->size() != blob.raw_bytes_len) {
                throw std::invalid_argument("shared_blob row violates schema constraints");
            }
            const auto [it, inserted] = deduped.emplace(bkey, &blob);
            if (!inserted) {
                const memory_v3::SharedBlobRow* prev = it->second;
                if (prev->codec != blob.codec || prev->raw_bytes_len != blob.raw_bytes_len ||
                    prev->max_rel_depth != blob.max_rel_depth || *prev->body != *blob.body) {
                    throw std::invalid_argument("conflicting shared_blob rows staged across batch");
                }
            }
        }
    }
    if (deduped.empty()) return;
    std::vector<const memory_v3::SharedBlobRow*> items;
    items.reserve(deduped.size());
    for (const auto& [bkey, ptr] : deduped) {
        (void)bkey;
        items.push_back(ptr);
    }
    std::sort(items.begin(), items.end(), [](const memory_v3::SharedBlobRow* a, const memory_v3::SharedBlobRow* b) {
        return std::tie(a->owner_ordinal, a->digest) < std::tie(b->owner_ordinal, b->digest);
    });
    if (items.size() == 1U) {
        const memory_v3::SharedBlobRow* blob = items.front();
        Statement                       s;
        s.role = Role::SharedBlob;
        s.sql  = schema::kUpsertSharedBlobSql;
        add_integer(s, blob->owner_ordinal, "shared_blob.owner_ordinal");
        add_bytes(s, blob->digest);
        add_integer(s, blob->codec, "shared_blob.codec");
        add_integer(s, blob->raw_bytes_len, "shared_blob.raw_bytes_len");
        add_integer(s, blob->max_rel_depth, "shared_blob.max_rel_depth");
        add_bytes(s, *blob->body);
        out.push_back(std::move(s));
        return;
    }
    std::string owners_arr = "{";
    std::string codec_arr  = "{";
    std::string raw_arr    = "{";
    std::string depth_arr  = "{";
    std::size_t digest_bytes = 0;
    std::size_t body_bytes   = 0;
    bool        first        = true;
    for (const memory_v3::SharedBlobRow* blob : items) {
        digest_bytes += blob->digest.size();
        body_bytes += blob->body->size();
        append_int_array_elem(owners_arr, first, blob->owner_ordinal, "shared_blob.owner_ordinal");
        append_int_array_elem(codec_arr, first, blob->codec, "shared_blob.codec");
        append_int_array_elem(raw_arr, first, blob->raw_bytes_len, "shared_blob.raw_bytes_len");
        append_int_array_elem(depth_arr, first, blob->max_rel_depth, "shared_blob.max_rel_depth");
        first = false;
    }
    owners_arr.push_back('}');
    codec_arr.push_back('}');
    raw_arr.push_back('}');
    depth_arr.push_back('}');
    Statement s;
    s.role = Role::SharedBlob;
    s.sql  = schema::kUpsertSharedBlobsBatchSql;
    s.text(std::move(owners_arr));
    s.bytes(encode_binary_bytea_array(items.size(), digest_bytes, [&](std::size_t idx) -> std::optional<std::string_view> {
        return std::string_view(items[idx]->digest);
    }));
    s.text(std::move(codec_arr));
    s.text(std::move(raw_arr));
    s.text(std::move(depth_arr));
    s.bytes(encode_binary_bytea_array(items.size(), body_bytes, [&](std::size_t idx) -> std::optional<std::string_view> {
        return std::string_view(*items[idx]->body);
    }));
    out.push_back(std::move(s));
}

void emit_segment_blob_edges(std::vector<Statement>& out, std::span<const PostgresStageState* const> stages) {
    std::vector<const memory_v3::SegmentBlobEdge*> items;
    for (const PostgresStageState* state : stages) {
        for (const memory_v3::SegmentBlobEdge& edge : state->staged.segment_blob_edges) {
            if (edge.owner_ordinal == 0 || edge.src_stream_kind == record_v3::StreamKind::CoreThread ||
                edge.src_subject_ordinal == 0 || edge.src_sequence == 0 ||
                edge.blob_digest.size() != schema::kDigestBytes) {
                throw std::invalid_argument("segment_blob_edge violates schema constraints");
            }
            items.push_back(&edge);
        }
    }
    if (items.empty()) return;
    std::sort(items.begin(), items.end(), [](const memory_v3::SegmentBlobEdge* a, const memory_v3::SegmentBlobEdge* b) {
        return std::tie(a->owner_ordinal, a->blob_digest, a->src_stream_kind, a->src_subject_ordinal,
                        a->src_sequence) < std::tie(b->owner_ordinal, b->blob_digest, b->src_stream_kind,
                                                    b->src_subject_ordinal, b->src_sequence);
    });
    items.erase(std::unique(items.begin(), items.end(),
                            [](const memory_v3::SegmentBlobEdge* a, const memory_v3::SegmentBlobEdge* b) {
                                return *a == *b;
                            }),
                items.end());
    const memory_v3::SegmentBlobEdge* first_edge = items.front();
    if (items.size() == 1U) {
        Statement s;
        s.role    = Role::SegmentBlobEdge;
        s.sql     = schema::kInsertSegmentBlobEdgeSql;
        s.segment = record_v3::SegmentKey{first_edge->src_stream_kind, first_edge->src_subject_ordinal,
                                          first_edge->src_sequence};
        add_integer(s, first_edge->owner_ordinal, "segment_blob_edge.owner_ordinal");
        add_integer(s, stream_kind_pg_code(first_edge->src_stream_kind), "segment_blob_edge.src_stream_kind");
        add_integer(s, first_edge->src_subject_ordinal, "segment_blob_edge.src_subject_ordinal");
        add_integer(s, first_edge->src_sequence, "segment_blob_edge.src_sequence");
        add_bytes(s, first_edge->blob_digest);
        out.push_back(std::move(s));
        return;
    }
    std::array<std::string, 4> cols;
    for (std::string& col : cols) col = "{";
    std::size_t digest_bytes = 0;
    bool        first        = true;
    for (const memory_v3::SegmentBlobEdge* edge : items) {
        digest_bytes += edge->blob_digest.size();
        append_int_array_elem(cols[0], first, edge->owner_ordinal, "segment_blob_edge.owner_ordinal");
        append_int_array_elem(cols[1], first, stream_kind_pg_code(edge->src_stream_kind),
                              "segment_blob_edge.src_stream_kind");
        append_int_array_elem(cols[2], first, edge->src_subject_ordinal, "segment_blob_edge.src_subject_ordinal");
        append_int_array_elem(cols[3], first, edge->src_sequence, "segment_blob_edge.src_sequence");
        first = false;
    }
    Statement s;
    s.role    = Role::SegmentBlobEdge;
    s.sql     = schema::kInsertSegmentBlobEdgesBatchSql;
    s.segment = record_v3::SegmentKey{first_edge->src_stream_kind, first_edge->src_subject_ordinal,
                                      first_edge->src_sequence};
    for (std::string& col : cols) {
        col.push_back('}');
        s.text(std::move(col));
    }
    s.bytes(encode_binary_bytea_array(items.size(), digest_bytes, [&](std::size_t idx) -> std::optional<std::string_view> {
        return std::string_view(items[idx]->blob_digest);
    }));
    out.push_back(std::move(s));
}

Batch build_batch(const PostgresStageState& state, const PostgresWriteOptions& options) {
    const memory_v3::V3StageState&     staged = state.staged;
    Batch                              batch;
    auto&                              out = batch.statements;
    const std::array<const PostgresStageState*, 1> single_stage{&state};
    emit_shared_blobs(out, single_stage);

    for (const auto& [run, lineage] : staged.lineage_sets) {
        Statement s;
        s.sql     = schema::kSetRunLineageGuardedSql;
        s.role    = Role::LineageSet;
        s.subject = run;
        add_integer(s, lineage, "lineage_ordinal");
        add_integer(s, run, "run_ordinal");
        out.push_back(std::move(s));
    }

    const auto segments = [&](record_v3::StreamKind kind, std::string_view sql, PostgresWriteStep step) {
        bool any = false;
        for (const auto& [id, append] : staged.appends) {
            if (id.kind != kind) continue;
            any = true;
            const memory_v3::SegmentRecord& record = *append.record;
            Statement                       s;
            s.sql     = sql;
            s.role    = Role::Segment;
            s.segment = append.key;
            const std::uint64_t owner = kind == record_v3::StreamKind::Lineage ? owner_of(state.lineage_owners, id.subject)
                                                                               : owner_of(state.run_owners, id.subject);
            add_integer(s, owner, "owner_ordinal");
            add_integer(s, append.key.subject, "segment subject");
            add_integer(s, append.key.sequence, "segment sequence");
            if (kind == record_v3::StreamKind::Lineage) add_integer(s, record.generation_ordinal, "generation_ordinal");
            if (kind == record_v3::StreamKind::Relation) add_integer(s, record.child_run_ordinal, "child_run_ordinal");
            add_bytes(s, record.segment.header);
            add_bytes(s, record.segment.body);
            add_bytes(s, record.peers_column);
            out.push_back(std::move(s));
        }
        if (any) batch.step(step);
    };
    segments(record_v3::StreamKind::Run, schema::kInsertRunSegmentSql, PostgresWriteStep::AfterRunSegment);
    segments(record_v3::StreamKind::Lineage, schema::kInsertLineageSegmentSql, PostgresWriteStep::AfterLineageSegment);
    segments(record_v3::StreamKind::Relation, schema::kInsertRelationSegmentSql, PostgresWriteStep::AfterRelationSegment);

    const auto digest_rows = [&](const auto& rows, std::string_view sql, memory_v3::IndexKind index) {
        for (const auto& [key, sequence] : rows) {
            Statement s;
            s.sql   = sql;
            s.role  = Role::IndexRow;
            s.index = index;
            add_integer(s, key.owner, "owner_ordinal");
            add_integer(s, key.run, "run_ordinal");
            add_bytes(s, key.digest);
            add_integer(s, sequence, "index sequence");
            out.push_back(std::move(s));
        }
    };
    digest_rows(staged.effects, schema::kInsertEffectIdIndexSql, memory_v3::IndexKind::EffectId);
    digest_rows(staged.capsules, schema::kInsertCapsuleIndexSql, memory_v3::IndexKind::Capsule);
    digest_rows(staged.synthesis, schema::kInsertSynthesisHeadIndexSql, memory_v3::IndexKind::SynthesisHead);
    for (const auto& [key, locator] : staged.generations) {
        Statement s;
        s.sql   = schema::kInsertGenerationIndexSql;
        s.role  = Role::IndexRow;
        s.index = memory_v3::IndexKind::Generation;
        add_integer(s, key.owner, "owner_ordinal");
        add_integer(s, key.lineage, "lineage_ordinal");
        add_integer(s, key.generation, "generation_ordinal");
        add_integer(s, locator.lineage_segment_sequence, "lineage_segment_sequence");
        add_integer(s, locator.run_ordinal, "run_ordinal");
        add_integer(s, locator.run_segment_sequence, "run_segment_sequence");
        out.push_back(std::move(s));
    }
    for (const auto& key : staged.children) {
        Statement s;
        s.sql   = schema::kInsertChildIndexSql;
        s.role  = Role::IndexRow;
        s.index = memory_v3::IndexKind::Child;
        add_integer(s, key.owner, "owner_ordinal");
        add_integer(s, key.parent, "parent_run_ordinal");
        add_integer(s, key.child, "child_run_ordinal");
        add_integer(s, key.sequence, "child sequence");
        out.push_back(std::move(s));
    }
    batch.step(PostgresWriteStep::AfterIndexRows);
    if (staged.edges.size() == 1) {
        const memory_v3::SegmentEdge& edge = *staged.edges.begin();
        Statement                      s;
        s.role    = Role::SegmentEdge;
        s.sql     = schema::kInsertSegmentEdgeSql;
        s.segment = edge.dst;
        add_integer(s, edge.owner, "edge.owner_ordinal");
        add_integer(s, stream_kind_pg_code(edge.src.kind), "edge.src_stream_kind");
        add_integer(s, edge.src.subject, "edge.src_subject_ordinal");
        add_integer(s, edge.src.sequence, "edge.src_sequence");
        add_integer(s, stream_kind_pg_code(edge.dst.kind), "edge.dst_stream_kind");
        add_integer(s, edge.dst.subject, "edge.dst_subject_ordinal");
        add_integer(s, edge.dst.sequence, "edge.dst_sequence");
        add_integer(s, static_cast<std::uint64_t>(edge.kind), "edge.edge_kind");
        const std::optional<std::uint64_t> dst_subj = edge.dst.subject;
        const std::optional<std::uint64_t> dst_seq  = edge.dst.sequence;
        add_integer(s, edge.dst.kind == record_v3::StreamKind::Run ? dst_subj : std::nullopt, "edge.dst_run_ordinal");
        add_integer(s, edge.dst.kind == record_v3::StreamKind::Run ? dst_seq : std::nullopt, "edge.dst_run_sequence");
        add_integer(s, edge.dst.kind == record_v3::StreamKind::Relation ? dst_subj : std::nullopt,
                    "edge.dst_relation_parent_ordinal");
        add_integer(s, edge.dst.kind == record_v3::StreamKind::Relation ? dst_seq : std::nullopt,
                    "edge.dst_relation_sequence");
        add_integer(s, edge.dst.kind == record_v3::StreamKind::Lineage ? dst_subj : std::nullopt,
                    "edge.dst_lineage_ordinal");
        add_integer(s, edge.dst.kind == record_v3::StreamKind::Lineage ? dst_seq : std::nullopt,
                    "edge.dst_lineage_sequence");
        out.push_back(std::move(s));
    } else if (!staged.edges.empty()) {
        std::array<std::string, 14> cols;
        for (std::string& col : cols) col = "{";
        const auto append_int = [](std::string& dst, bool first, std::uint64_t val, std::string_view field) {
            if (!first) dst.push_back(',');
            dst += integer(val, field);
        };
        const auto append_opt_int = [](std::string& dst, bool first, const std::optional<std::uint64_t>& val,
                                       std::string_view field) {
            if (!first) dst.push_back(',');
            if (val) dst += integer(*val, field);
            else dst += "NULL";
        };
        bool first = true;
        for (const memory_v3::SegmentEdge& edge : staged.edges) {
            const std::optional<std::uint64_t> dst_subj = edge.dst.subject;
            const std::optional<std::uint64_t> dst_seq  = edge.dst.sequence;
            append_int(cols[0], first, edge.owner, "edge.owner_ordinal");
            append_int(cols[1], first, stream_kind_pg_code(edge.src.kind), "edge.src_stream_kind");
            append_int(cols[2], first, edge.src.subject, "edge.src_subject_ordinal");
            append_int(cols[3], first, edge.src.sequence, "edge.src_sequence");
            append_int(cols[4], first, stream_kind_pg_code(edge.dst.kind), "edge.dst_stream_kind");
            append_int(cols[5], first, edge.dst.subject, "edge.dst_subject_ordinal");
            append_int(cols[6], first, edge.dst.sequence, "edge.dst_sequence");
            append_int(cols[7], first, static_cast<std::uint64_t>(edge.kind), "edge.edge_kind");
            append_opt_int(cols[8], first, edge.dst.kind == record_v3::StreamKind::Run ? dst_subj : std::nullopt,
                           "edge.dst_run_ordinal");
            append_opt_int(cols[9], first, edge.dst.kind == record_v3::StreamKind::Run ? dst_seq : std::nullopt,
                           "edge.dst_run_sequence");
            append_opt_int(cols[10], first, edge.dst.kind == record_v3::StreamKind::Relation ? dst_subj : std::nullopt,
                           "edge.dst_relation_parent_ordinal");
            append_opt_int(cols[11], first, edge.dst.kind == record_v3::StreamKind::Relation ? dst_seq : std::nullopt,
                           "edge.dst_relation_sequence");
            append_opt_int(cols[12], first, edge.dst.kind == record_v3::StreamKind::Lineage ? dst_subj : std::nullopt,
                           "edge.dst_lineage_ordinal");
            append_opt_int(cols[13], first, edge.dst.kind == record_v3::StreamKind::Lineage ? dst_seq : std::nullopt,
                           "edge.dst_lineage_sequence");
            first = false;
        }
        Statement s;
        s.role    = Role::SegmentEdge;
        s.sql     = schema::kInsertSegmentEdgesBatchSql;
        s.segment = staged.edges.begin()->dst;
        for (std::string& col : cols) {
            col.push_back('}');
            s.text(std::move(col));
        }
        out.push_back(std::move(s));
    }
    emit_segment_blob_edges(out, single_stage);

    // A move that must change no row (a test's forced miss) expects a sequence no ref has: refs start at 1.
    constexpr std::uint64_t kNoRefSequence = 0;
    for (const auto& move : staged.run_moves) {
        Statement s;
        s.role     = Role::RefMove;
        s.segment  = record_v3::SegmentKey{record_v3::StreamKind::Run, move.subject, move.next.sequence};
        s.kind     = record_v3::StreamKind::Run;
        s.subject  = move.subject;
        s.expected = move.expected;
        const bool update = move.expected.has_value() || options.force_zero_row_cas;
        s.sql             = update ? schema::kUpdateRunRefCasGuardedSql : schema::kInsertRunRefGuardedSql;
        add_integer(s, owner_of(state.run_owners, move.subject), "owner_ordinal");
        add_integer(s, move.subject, "run_ordinal");
        add_integer(s, move.next.sequence, "run_ref.sequence");
        add_integer(s, move.next.fence, "run_ref.fence");
        add_text(s, move.next.head_id);
        add_text(s, move.next.lease_id);
        add_integer(s, move.next.lease_segment_sequence, "run_ref.lease_segment_sequence");
        add_integer(s, move.next.latest_command_sequence, "run_ref.latest_command_sequence");
        add_integer(s, std::uint64_t{move.next.from_v2 ? 1U : 0U}, "run_ref.from_v2");
        if (update) {
            add_integer(s, options.force_zero_row_cas ? kNoRefSequence : move.expected->sequence, "expected sequence");
            add_integer(s, move.expected ? move.expected->fence.value_or(0) : move.next.fence, "expected fence");
            add_text(s, move.expected ? move.expected->head_id : move.next.head_id);
        }
        out.push_back(std::move(s));
    }
    if (!staged.run_moves.empty()) batch.step(PostgresWriteStep::AfterRunRefMove);

    const auto simple_moves = [&](const auto& moves, record_v3::StreamKind kind, std::string_view insert_sql,
                                  std::string_view update_sql, const std::map<std::uint64_t, std::uint64_t>& owners,
                                  PostgresWriteStep step) {
        for (const auto& move : moves) {
            Statement s;
            s.role            = Role::RefMove;
            s.segment         = record_v3::SegmentKey{kind, move.subject, move.next.sequence};
            s.kind            = kind;
            s.subject         = move.subject;
            s.expected        = move.expected;
            const bool update = move.expected.has_value() || options.force_zero_row_cas;
            s.sql             = update ? update_sql : insert_sql;
            add_integer(s, owner_of(owners, move.subject), "owner_ordinal");
            add_integer(s, move.subject, "ref subject");
            add_integer(s, move.next.sequence, "ref sequence");
            add_text(s, move.next.head_id);
            add_integer(s, std::uint64_t{move.next.from_v2 ? 1U : 0U}, "ref from_v2");
            if (update) {
                add_integer(s, options.force_zero_row_cas ? kNoRefSequence : move.expected->sequence,
                            "expected sequence");
                add_text(s, move.expected ? move.expected->head_id : move.next.head_id);
            }
            out.push_back(std::move(s));
        }
        if (!moves.empty()) batch.step(step);
    };
    simple_moves(staged.lineage_moves, record_v3::StreamKind::Lineage, schema::kInsertLineageRefGuardedSql,
                 schema::kUpdateLineageRefCasGuardedSql, state.lineage_owners, PostgresWriteStep::AfterLineageRefMove);
    simple_moves(staged.relation_moves, record_v3::StreamKind::Relation, schema::kInsertRelationRefGuardedSql,
                 schema::kUpdateRelationRefCasGuardedSql, state.run_owners, PostgresWriteStep::AfterRelationRefMove);

    for (const memory_v3::V3ReadRef& read : staged.read_refs) {
        if (memory_v3::stage_moves_ref(staged, read.kind, read.subject)) continue;
        Statement s;
        s.role     = Role::ReadRef;
        s.kind     = read.kind;
        s.subject  = read.subject;
        s.expected = read.expected;
        const bool lineage = read.kind == record_v3::StreamKind::Lineage;
        switch (read.kind) {
            case record_v3::StreamKind::Run:
                s.sql = read.expected ? schema::kExpectRunRefGuardedSql : schema::kExpectRunRefAbsentGuardedSql;
                break;
            case record_v3::StreamKind::Lineage:
                s.sql = read.expected ? schema::kExpectLineageRefGuardedSql : schema::kExpectLineageRefAbsentGuardedSql;
                break;
            case record_v3::StreamKind::Relation:
                s.sql = read.expected ? schema::kExpectRelationRefGuardedSql : schema::kExpectRelationRefAbsentGuardedSql;
                break;
            case record_v3::StreamKind::CoreThread:
                throw std::invalid_argument("a core thread stream has no ref");
        }
        add_integer(s, owner_of(lineage ? state.lineage_owners : state.run_owners, read.subject), "owner_ordinal");
        add_integer(s, read.subject, "ref subject");
        if (read.expected) {
            add_integer(s, read.expected->sequence, "expected sequence");
            if (read.kind == record_v3::StreamKind::Run) add_integer(s, read.expected->fence.value_or(0), "expected fence");
            add_text(s, read.expected->head_id);
        }
        out.push_back(std::move(s));
    }

    if (options.raise_store_write_format) {
        Statement s;
        s.sql  = schema::kRaiseStoreHeaderWriteFormatSql;
        s.role = Role::RaiseWriteFormat;
        add_integer(s, static_cast<std::uint64_t>(schema::kV3WriteFormat), "write_format");
        out.push_back(std::move(s));
    }
    batch.step(PostgresWriteStep::BeforeCommit);
    Statement commit;
    commit.sql  = schema::kCommitSql;
    commit.role = Role::Commit;
    out.push_back(std::move(commit));
    return batch;
}

template <class ExpectedRef, class NextRef>
bool same_ref_tuple_for_continuity(const std::optional<memory_v3::RefTuple>& expected,
                                   const NextRef&                           prev_next,
                                   bool                                     is_run) noexcept {
    if (!expected) return false;
    if (expected->sequence != prev_next.sequence || expected->head_id != prev_next.head_id) return false;
    if (is_run) return expected->fence.has_value() && *expected->fence == prev_next.fence;
    return !expected->fence.has_value();
}

Batch build_merged_batch(std::span<const PostgresStageState* const> stages, const PostgresWriteOptions& options) {
    Batch batch;
    auto& out = batch.statements;

    emit_shared_blobs(out, stages);

    std::map<std::uint64_t, std::uint64_t> seen_lineage_sets;
    for (const PostgresStageState* state : stages) {
        if (!state) throw std::invalid_argument("null stage state in batch");
        for (const auto& [run, lineage] : state->staged.lineage_sets) {
            const auto [it, inserted] = seen_lineage_sets.emplace(run, lineage);
            if (!inserted && it->second != lineage) {
                throw std::invalid_argument("conflicting run lineage assignments in batch");
            }
        }
    }
    if (seen_lineage_sets.size() == 1) {
        const auto& [run, lineage] = *seen_lineage_sets.begin();
        Statement s;
        s.sql     = schema::kSetRunLineageGuardedSql;
        s.role    = Role::LineageSet;
        s.subject = run;
        add_integer(s, lineage, "lineage_ordinal");
        add_integer(s, run, "run_ordinal");
        out.push_back(std::move(s));
    } else if (seen_lineage_sets.size() >= 2) {
        std::string lin_ords = "{";
        std::string run_ords = "{";
        bool        first    = true;
        for (const auto& [run, lineage] : seen_lineage_sets) {
            append_int_array_elem(lin_ords, first, lineage, "lineage_ordinal");
            append_int_array_elem(run_ords, first, run, "run_ordinal");
            first = false;
        }
        lin_ords.push_back('}');
        run_ords.push_back('}');
        Statement s;
        s.sql     = schema::kSetRunLineagesGuardedBatchSql;
        s.role    = Role::LineageSet;
        s.subject = seen_lineage_sets.begin()->first;
        s.text(std::move(lin_ords));
        s.text(std::move(run_ords));
        out.push_back(std::move(s));
    }

    const auto segments = [&](record_v3::StreamKind kind, std::string_view single_sql, std::string_view batch_sql,
                              PostgresWriteStep step) {
        struct PendingSegment {
            std::uint64_t                   owner = 0;
            record_v3::SegmentKey           key;
            const memory_v3::SegmentRecord* record = nullptr;
        };
        std::vector<PendingSegment> items;
        for (const PostgresStageState* state : stages) {
            for (const auto& [id, append] : state->staged.appends) {
                if (id.kind != kind) continue;
                const std::uint64_t owner = kind == record_v3::StreamKind::Lineage
                                                ? owner_of(state->lineage_owners, id.subject)
                                                : owner_of(state->run_owners, id.subject);
                items.push_back(PendingSegment{owner, append.key, append.record.get()});
            }
        }
        if (items.empty()) return;
        if (items.size() == 1) {
            const auto&                     item   = items.front();
            const memory_v3::SegmentRecord& record = *item.record;
            Statement                       s;
            s.sql     = single_sql;
            s.role    = Role::Segment;
            s.segment = item.key;
            add_integer(s, item.owner, "owner_ordinal");
            add_integer(s, item.key.subject, "segment subject");
            add_integer(s, item.key.sequence, "segment sequence");
            if (kind == record_v3::StreamKind::Lineage) add_integer(s, record.generation_ordinal, "generation_ordinal");
            if (kind == record_v3::StreamKind::Relation) add_integer(s, record.child_run_ordinal, "child_run_ordinal");
            add_bytes(s, record.segment.header);
            add_bytes(s, record.segment.body);
            add_bytes(s, record.peers_column);
            out.push_back(std::move(s));
        } else {
            const bool has_extra_col =
                kind == record_v3::StreamKind::Lineage || kind == record_v3::StreamKind::Relation;
            const std::size_t          int_cols = has_extra_col ? 4 : 3;
            std::array<std::string, 4> cols;
            for (std::size_t c = 0; c < int_cols; ++c) cols[c] = "{";
            std::size_t hdr_bytes = 0, body_bytes = 0, peer_bytes = 0;
            bool        first      = true;
            for (const auto& item : items) {
                const memory_v3::SegmentRecord& record = *item.record;
                hdr_bytes += record.segment.header.size();
                body_bytes += record.segment.body.size();
                if (record.peers_column) peer_bytes += record.peers_column->size();
                append_int_array_elem(cols[0], first, item.owner, "owner_ordinal");
                append_int_array_elem(cols[1], first, item.key.subject, "segment subject");
                append_int_array_elem(cols[2], first, item.key.sequence, "segment sequence");
                if (kind == record_v3::StreamKind::Lineage) {
                    append_opt_int_array_elem(cols[3], first, record.generation_ordinal, "generation_ordinal");
                } else if (kind == record_v3::StreamKind::Relation) {
                    append_opt_int_array_elem(cols[3], first, record.child_run_ordinal, "child_run_ordinal");
                }
                first = false;
            }
            Statement s;
            s.sql     = batch_sql;
            s.role    = Role::Segment;
            s.segment = items.front().key;
            for (std::size_t c = 0; c < int_cols; ++c) {
                cols[c].push_back('}');
                s.text(std::move(cols[c]));
            }
            s.bytes(encode_binary_bytea_array(items.size(), hdr_bytes, [&](std::size_t idx) -> std::optional<std::string_view> {
                return std::string_view(items[idx].record->segment.header);
            }));
            s.bytes(encode_binary_bytea_array(items.size(), body_bytes, [&](std::size_t idx) -> std::optional<std::string_view> {
                return std::string_view(items[idx].record->segment.body);
            }));
            s.bytes(encode_binary_bytea_array(items.size(), peer_bytes, [&](std::size_t idx) -> std::optional<std::string_view> {
                const auto& p = items[idx].record->peers_column;
                if (!p.has_value()) return std::nullopt;
                return std::string_view(*p);
            }));
            out.push_back(std::move(s));
        }
        batch.step(step);
    };
    segments(record_v3::StreamKind::Run, schema::kInsertRunSegmentSql, schema::kInsertRunSegmentsBatchSql,
             PostgresWriteStep::AfterRunSegment);
    segments(record_v3::StreamKind::Lineage, schema::kInsertLineageSegmentSql, schema::kInsertLineageSegmentsBatchSql,
             PostgresWriteStep::AfterLineageSegment);
    segments(record_v3::StreamKind::Relation, schema::kInsertRelationSegmentSql, schema::kInsertRelationSegmentsBatchSql,
             PostgresWriteStep::AfterRelationSegment);

    const auto digest_rows = [&](const auto& rows, std::string_view sql, memory_v3::IndexKind index) {
        for (const auto& [key, sequence] : rows) {
            Statement s;
            s.sql   = sql;
            s.role  = Role::IndexRow;
            s.index = index;
            add_integer(s, key.owner, "owner_ordinal");
            add_integer(s, key.run, "run_ordinal");
            add_bytes(s, key.digest);
            add_integer(s, sequence, "index sequence");
            out.push_back(std::move(s));
        }
    };
    std::vector<std::pair<memory_v3::V3GenerationKey, memory_v3::GenerationLocator>> gen_items;
    std::vector<memory_v3::V3ChildKey>                                             child_items;
    for (const PostgresStageState* state : stages) {
        digest_rows(state->staged.effects, schema::kInsertEffectIdIndexSql, memory_v3::IndexKind::EffectId);
        digest_rows(state->staged.capsules, schema::kInsertCapsuleIndexSql, memory_v3::IndexKind::Capsule);
        digest_rows(state->staged.synthesis, schema::kInsertSynthesisHeadIndexSql, memory_v3::IndexKind::SynthesisHead);
        for (const auto& entry : state->staged.generations) gen_items.push_back(entry);
        for (const auto& key : state->staged.children) child_items.push_back(key);
    }
    if (gen_items.size() == 1) {
        const auto& [key, locator] = gen_items.front();
        Statement s;
        s.sql   = schema::kInsertGenerationIndexSql;
        s.role  = Role::IndexRow;
        s.index = memory_v3::IndexKind::Generation;
        add_integer(s, key.owner, "owner_ordinal");
        add_integer(s, key.lineage, "lineage_ordinal");
        add_integer(s, key.generation, "generation_ordinal");
        add_integer(s, locator.lineage_segment_sequence, "lineage_segment_sequence");
        add_integer(s, locator.run_ordinal, "run_ordinal");
        add_integer(s, locator.run_segment_sequence, "run_segment_sequence");
        out.push_back(std::move(s));
    } else if (!gen_items.empty()) {
        std::array<std::string, 6> cols;
        for (std::string& col : cols) col = "{";
        bool first = true;
        for (const auto& [key, locator] : gen_items) {
            append_int_array_elem(cols[0], first, key.owner, "owner_ordinal");
            append_int_array_elem(cols[1], first, key.lineage, "lineage_ordinal");
            append_int_array_elem(cols[2], first, key.generation, "generation_ordinal");
            append_int_array_elem(cols[3], first, locator.lineage_segment_sequence, "lineage_segment_sequence");
            append_int_array_elem(cols[4], first, locator.run_ordinal, "run_ordinal");
            append_int_array_elem(cols[5], first, locator.run_segment_sequence, "run_segment_sequence");
            first = false;
        }
        Statement s;
        s.sql   = schema::kInsertGenerationIndexBatchSql;
        s.role  = Role::IndexRow;
        s.index = memory_v3::IndexKind::Generation;
        for (std::string& col : cols) {
            col.push_back('}');
            s.text(std::move(col));
        }
        out.push_back(std::move(s));
    }
    if (child_items.size() == 1) {
        const auto& key = child_items.front();
        Statement   s;
        s.sql   = schema::kInsertChildIndexSql;
        s.role  = Role::IndexRow;
        s.index = memory_v3::IndexKind::Child;
        add_integer(s, key.owner, "owner_ordinal");
        add_integer(s, key.parent, "parent_run_ordinal");
        add_integer(s, key.child, "child_run_ordinal");
        add_integer(s, key.sequence, "child sequence");
        out.push_back(std::move(s));
    } else if (!child_items.empty()) {
        std::array<std::string, 4> cols;
        for (std::string& col : cols) col = "{";
        bool first = true;
        for (const auto& key : child_items) {
            append_int_array_elem(cols[0], first, key.owner, "owner_ordinal");
            append_int_array_elem(cols[1], first, key.parent, "parent_run_ordinal");
            append_int_array_elem(cols[2], first, key.child, "child_run_ordinal");
            append_int_array_elem(cols[3], first, key.sequence, "child sequence");
            first = false;
        }
        Statement s;
        s.sql   = schema::kInsertChildIndexBatchSql;
        s.role  = Role::IndexRow;
        s.index = memory_v3::IndexKind::Child;
        for (std::string& col : cols) {
            col.push_back('}');
            s.text(std::move(col));
        }
        out.push_back(std::move(s));
    }
    batch.step(PostgresWriteStep::AfterIndexRows);

    std::set<memory_v3::SegmentEdge> merged_edges;
    for (const PostgresStageState* state : stages) {
        merged_edges.insert(state->staged.edges.begin(), state->staged.edges.end());
    }
    if (merged_edges.size() == 1) {
        const memory_v3::SegmentEdge& edge = *merged_edges.begin();
        Statement                      s;
        s.role    = Role::SegmentEdge;
        s.sql     = schema::kInsertSegmentEdgeSql;
        s.segment = edge.dst;
        add_integer(s, edge.owner, "edge.owner_ordinal");
        add_integer(s, stream_kind_pg_code(edge.src.kind), "edge.src_stream_kind");
        add_integer(s, edge.src.subject, "edge.src_subject_ordinal");
        add_integer(s, edge.src.sequence, "edge.src_sequence");
        add_integer(s, stream_kind_pg_code(edge.dst.kind), "edge.dst_stream_kind");
        add_integer(s, edge.dst.subject, "edge.dst_subject_ordinal");
        add_integer(s, edge.dst.sequence, "edge.dst_sequence");
        add_integer(s, static_cast<std::uint64_t>(edge.kind), "edge.edge_kind");
        const std::optional<std::uint64_t> dst_subj = edge.dst.subject;
        const std::optional<std::uint64_t> dst_seq  = edge.dst.sequence;
        add_integer(s, edge.dst.kind == record_v3::StreamKind::Run ? dst_subj : std::nullopt, "edge.dst_run_ordinal");
        add_integer(s, edge.dst.kind == record_v3::StreamKind::Run ? dst_seq : std::nullopt, "edge.dst_run_sequence");
        add_integer(s, edge.dst.kind == record_v3::StreamKind::Relation ? dst_subj : std::nullopt,
                    "edge.dst_relation_parent_ordinal");
        add_integer(s, edge.dst.kind == record_v3::StreamKind::Relation ? dst_seq : std::nullopt,
                    "edge.dst_relation_sequence");
        add_integer(s, edge.dst.kind == record_v3::StreamKind::Lineage ? dst_subj : std::nullopt,
                    "edge.dst_lineage_ordinal");
        add_integer(s, edge.dst.kind == record_v3::StreamKind::Lineage ? dst_seq : std::nullopt,
                    "edge.dst_lineage_sequence");
        out.push_back(std::move(s));
    } else if (!merged_edges.empty()) {
        std::array<std::string, 14> cols;
        for (std::string& col : cols) col = "{";
        bool first = true;
        for (const memory_v3::SegmentEdge& edge : merged_edges) {
            const std::optional<std::uint64_t> dst_subj = edge.dst.subject;
            const std::optional<std::uint64_t> dst_seq  = edge.dst.sequence;
            append_int_array_elem(cols[0], first, edge.owner, "edge.owner_ordinal");
            append_int_array_elem(cols[1], first, stream_kind_pg_code(edge.src.kind), "edge.src_stream_kind");
            append_int_array_elem(cols[2], first, edge.src.subject, "edge.src_subject_ordinal");
            append_int_array_elem(cols[3], first, edge.src.sequence, "edge.src_sequence");
            append_int_array_elem(cols[4], first, stream_kind_pg_code(edge.dst.kind), "edge.dst_stream_kind");
            append_int_array_elem(cols[5], first, edge.dst.subject, "edge.dst_subject_ordinal");
            append_int_array_elem(cols[6], first, edge.dst.sequence, "edge.dst_sequence");
            append_int_array_elem(cols[7], first, static_cast<std::uint64_t>(edge.kind), "edge.edge_kind");
            append_opt_int_array_elem(cols[8], first,
                                      edge.dst.kind == record_v3::StreamKind::Run ? dst_subj : std::nullopt,
                                      "edge.dst_run_ordinal");
            append_opt_int_array_elem(cols[9], first,
                                      edge.dst.kind == record_v3::StreamKind::Run ? dst_seq : std::nullopt,
                                      "edge.dst_run_sequence");
            append_opt_int_array_elem(cols[10], first,
                                      edge.dst.kind == record_v3::StreamKind::Relation ? dst_subj : std::nullopt,
                                      "edge.dst_relation_parent_ordinal");
            append_opt_int_array_elem(cols[11], first,
                                      edge.dst.kind == record_v3::StreamKind::Relation ? dst_seq : std::nullopt,
                                      "edge.dst_relation_sequence");
            append_opt_int_array_elem(cols[12], first,
                                      edge.dst.kind == record_v3::StreamKind::Lineage ? dst_subj : std::nullopt,
                                      "edge.dst_lineage_ordinal");
            append_opt_int_array_elem(cols[13], first,
                                      edge.dst.kind == record_v3::StreamKind::Lineage ? dst_seq : std::nullopt,
                                      "edge.dst_lineage_sequence");
            first = false;
        }
        Statement s;
        s.role    = Role::SegmentEdge;
        s.sql     = schema::kInsertSegmentEdgesBatchSql;
        s.segment = merged_edges.begin()->dst;
        for (std::string& col : cols) {
            col.push_back('}');
            s.text(std::move(col));
        }
        out.push_back(std::move(s));
    }
    emit_segment_blob_edges(out, stages);

    constexpr std::uint64_t kNoRefSequence = 0;

    struct MergedRunMove {
        std::uint64_t                      owner = 0;
        std::uint64_t                      subject = 0;
        std::optional<memory_v3::RefTuple> expected;
        memory_v3::RunRef                  next;
    };
    std::vector<MergedRunMove>         run_moves;
    std::map<std::uint64_t, std::size_t> run_move_index;
    for (const PostgresStageState* state : stages) {
        for (const auto& move : state->staged.run_moves) {
            const std::uint64_t owner = owner_of(state->run_owners, move.subject);
            const auto          found = run_move_index.find(move.subject);
            if (found == run_move_index.end()) {
                run_move_index.emplace(move.subject, run_moves.size());
                run_moves.push_back(MergedRunMove{owner, move.subject, move.expected, move.next});
            } else {
                MergedRunMove& existing = run_moves[found->second];
                if (existing.owner != owner ||
                    !same_ref_tuple_for_continuity<memory_v3::RefTuple>(move.expected, existing.next, true) ||
                    move.next.from_v2 != existing.next.from_v2) {
                    throw std::invalid_argument("non-continuous coalesced run ref move in batch");
                }
                existing.next = move.next;
            }
        }
    }
    const auto emit_single_run_move = [&](const MergedRunMove& move) {
        Statement s;
        s.role            = Role::RefMove;
        s.segment         = record_v3::SegmentKey{record_v3::StreamKind::Run, move.subject, move.next.sequence};
        s.kind            = record_v3::StreamKind::Run;
        s.subject         = move.subject;
        s.expected        = move.expected;
        const bool update = move.expected.has_value() || options.force_zero_row_cas;
        s.sql             = update ? schema::kUpdateRunRefCasGuardedSql : schema::kInsertRunRefGuardedSql;
        add_integer(s, move.owner, "owner_ordinal");
        add_integer(s, move.subject, "run_ordinal");
        add_integer(s, move.next.sequence, "run_ref.sequence");
        add_integer(s, move.next.fence, "run_ref.fence");
        add_text(s, move.next.head_id);
        add_text(s, move.next.lease_id);
        add_integer(s, move.next.lease_segment_sequence, "run_ref.lease_segment_sequence");
        add_integer(s, move.next.latest_command_sequence, "run_ref.latest_command_sequence");
        add_integer(s, std::uint64_t{move.next.from_v2 ? 1U : 0U}, "run_ref.from_v2");
        if (update) {
            add_integer(s, options.force_zero_row_cas ? kNoRefSequence : move.expected->sequence, "expected sequence");
            add_integer(s, move.expected ? move.expected->fence.value_or(0) : move.next.fence, "expected fence");
            add_text(s, move.expected ? move.expected->head_id : move.next.head_id);
        }
        out.push_back(std::move(s));
    };
    if (options.force_zero_row_cas) {
        for (const auto& move : run_moves) emit_single_run_move(move);
    } else {
        std::vector<const MergedRunMove*> run_inserts;
        std::vector<const MergedRunMove*> run_updates;
        for (const auto& move : run_moves) {
            if (move.expected.has_value()) run_updates.push_back(&move);
            else run_inserts.push_back(&move);
        }
        const auto emit_run_move_batch = [&](const std::vector<const MergedRunMove*>& group, std::string_view sql,
                                             bool with_expected) {
            const std::size_t             ncols = with_expected ? 12U : 9U;
            std::array<std::string, 12>   cols;
            for (std::size_t c = 0; c < ncols; ++c) cols[c] = "{";
            bool first = true;
            for (const MergedRunMove* m : group) {
                append_int_array_elem(cols[0], first, m->owner, "owner_ordinal");
                append_int_array_elem(cols[1], first, m->subject, "run_ordinal");
                append_int_array_elem(cols[2], first, m->next.sequence, "run_ref.sequence");
                append_int_array_elem(cols[3], first, m->next.fence, "run_ref.fence");
                append_text_array_elem(cols[4], first, m->next.head_id);
                append_opt_text_array_elem(cols[5], first, m->next.lease_id);
                append_opt_int_array_elem(cols[6], first, m->next.lease_segment_sequence,
                                          "run_ref.lease_segment_sequence");
                append_opt_int_array_elem(cols[7], first, m->next.latest_command_sequence,
                                          "run_ref.latest_command_sequence");
                append_int_array_elem(cols[8], first, std::uint64_t{m->next.from_v2 ? 1U : 0U}, "run_ref.from_v2");
                if (with_expected) {
                    append_int_array_elem(cols[9], first, m->expected->sequence, "expected sequence");
                    append_int_array_elem(cols[10], first, m->expected->fence.value_or(0), "expected fence");
                    append_text_array_elem(cols[11], first, m->expected->head_id);
                }
                first = false;
            }
            const MergedRunMove& rep = *group.front();
            Statement            s;
            s.role     = Role::RefMove;
            s.sql      = sql;
            s.kind     = record_v3::StreamKind::Run;
            s.subject  = rep.subject;
            s.segment  = record_v3::SegmentKey{record_v3::StreamKind::Run, rep.subject, rep.next.sequence};
            s.expected = rep.expected;
            for (std::size_t c = 0; c < ncols; ++c) {
                cols[c].push_back('}');
                s.text(std::move(cols[c]));
            }
            out.push_back(std::move(s));
        };
        if (run_inserts.size() == 1) emit_single_run_move(*run_inserts.front());
        else if (run_inserts.size() >= 2) emit_run_move_batch(run_inserts, schema::kInsertRunRefsGuardedBatchSql, false);
        if (run_updates.size() == 1) emit_single_run_move(*run_updates.front());
        else if (run_updates.size() >= 2) {
            emit_run_move_batch(run_updates, schema::kUpdateRunRefsCasGuardedBatchSql, true);
        }
    }
    if (!run_moves.empty()) batch.step(PostgresWriteStep::AfterRunRefMove);

    const auto merge_simple_moves = [&](record_v3::StreamKind kind, std::string_view insert_sql,
                                        std::string_view insert_batch_sql, std::string_view update_sql,
                                        std::string_view update_batch_sql, PostgresWriteStep step,
                                        auto&& extract_moves, auto&& extract_owners) {
        struct MergedSimpleMove {
            std::uint64_t                      owner = 0;
            std::uint64_t                      subject = 0;
            std::optional<memory_v3::RefTuple> expected;
            std::uint64_t                      sequence = 0;
            std::string                        head_id;
            bool                               from_v2 = false;
        };
        std::vector<MergedSimpleMove>        moves;
        std::map<std::uint64_t, std::size_t> move_index;
        for (const PostgresStageState* state : stages) {
            const auto& owners = extract_owners(*state);
            for (const auto& move : extract_moves(state->staged)) {
                const std::uint64_t owner = owner_of(owners, move.subject);
                const auto          found = move_index.find(move.subject);
                if (found == move_index.end()) {
                    move_index.emplace(move.subject, moves.size());
                    moves.push_back(MergedSimpleMove{owner, move.subject, move.expected, move.next.sequence,
                                                     move.next.head_id, move.next.from_v2});
                } else {
                    MergedSimpleMove& existing = moves[found->second];
                    if (existing.owner != owner || !move.expected ||
                        move.expected->fence.has_value() ||
                        move.expected->sequence != existing.sequence ||
                        move.expected->head_id != existing.head_id ||
                        move.next.from_v2 != existing.from_v2) {
                        throw std::invalid_argument("non-continuous coalesced stream ref move in batch");
                    }
                    existing.sequence = move.next.sequence;
                    existing.head_id  = move.next.head_id;
                }
            }
        }
        const auto emit_single_simple_move = [&](const MergedSimpleMove& move) {
            Statement s;
            s.role            = Role::RefMove;
            s.segment         = record_v3::SegmentKey{kind, move.subject, move.sequence};
            s.kind            = kind;
            s.subject         = move.subject;
            s.expected        = move.expected;
            const bool update = move.expected.has_value() || options.force_zero_row_cas;
            s.sql             = update ? update_sql : insert_sql;
            add_integer(s, move.owner, "owner_ordinal");
            add_integer(s, move.subject, "ref subject");
            add_integer(s, move.sequence, "ref sequence");
            add_text(s, move.head_id);
            add_integer(s, std::uint64_t{move.from_v2 ? 1U : 0U}, "ref from_v2");
            if (update) {
                add_integer(s, options.force_zero_row_cas ? kNoRefSequence : move.expected->sequence,
                            "expected sequence");
                add_text(s, move.expected ? move.expected->head_id : move.head_id);
            }
            out.push_back(std::move(s));
        };
        const auto emit_simple_batch = [&](const std::vector<const MergedSimpleMove*>& group, std::string_view sql,
                                           bool with_expected) {
            const std::size_t           ncols = with_expected ? 7U : 5U;
            std::array<std::string, 7>  cols;
            for (std::size_t c = 0; c < ncols; ++c) cols[c] = "{";
            bool first = true;
            for (const MergedSimpleMove* m : group) {
                append_int_array_elem(cols[0], first, m->owner, "owner_ordinal");
                append_int_array_elem(cols[1], first, m->subject, "ref subject");
                append_int_array_elem(cols[2], first, m->sequence, "ref sequence");
                append_text_array_elem(cols[3], first, m->head_id);
                append_int_array_elem(cols[4], first, std::uint64_t{m->from_v2 ? 1U : 0U}, "ref from_v2");
                if (with_expected) {
                    append_int_array_elem(cols[5], first, m->expected->sequence, "expected sequence");
                    append_text_array_elem(cols[6], first, m->expected->head_id);
                }
                first = false;
            }
            const MergedSimpleMove& rep = *group.front();
            Statement               s;
            s.role     = Role::RefMove;
            s.sql      = sql;
            s.segment  = record_v3::SegmentKey{kind, rep.subject, rep.sequence};
            s.kind     = kind;
            s.subject  = rep.subject;
            s.expected = rep.expected;
            for (std::size_t c = 0; c < ncols; ++c) {
                cols[c].push_back('}');
                s.text(std::move(cols[c]));
            }
            out.push_back(std::move(s));
        };
        if (options.force_zero_row_cas || (insert_batch_sql.empty() && update_batch_sql.empty())) {
            for (const auto& move : moves) emit_single_simple_move(move);
        } else {
            std::vector<const MergedSimpleMove*> inserts;
            std::vector<const MergedSimpleMove*> updates;
            for (const auto& move : moves) {
                if (move.expected.has_value()) updates.push_back(&move);
                else inserts.push_back(&move);
            }
            if (!insert_batch_sql.empty() && inserts.size() >= 2) {
                emit_simple_batch(inserts, insert_batch_sql, false);
            } else {
                for (const MergedSimpleMove* m : inserts) emit_single_simple_move(*m);
            }
            if (!update_batch_sql.empty() && updates.size() >= 2) {
                emit_simple_batch(updates, update_batch_sql, true);
            } else {
                for (const MergedSimpleMove* m : updates) emit_single_simple_move(*m);
            }
        }
        if (!moves.empty()) batch.step(step);
        return move_index;
    };

    const auto lineage_move_index = merge_simple_moves(
        record_v3::StreamKind::Lineage, schema::kInsertLineageRefGuardedSql, schema::kInsertLineageRefsGuardedBatchSql,
        schema::kUpdateLineageRefCasGuardedSql, schema::kUpdateLineageRefsCasGuardedBatchSql,
        PostgresWriteStep::AfterLineageRefMove, [](const memory_v3::V3StageState& s) -> const auto& { return s.lineage_moves; },
        [](const PostgresStageState& s) -> const auto& { return s.lineage_owners; });
    const auto relation_move_index = merge_simple_moves(
        record_v3::StreamKind::Relation, schema::kInsertRelationRefGuardedSql, {}, schema::kUpdateRelationRefCasGuardedSql,
        {}, PostgresWriteStep::AfterRelationRefMove,
        [](const memory_v3::V3StageState& s) -> const auto& { return s.relation_moves; },
        [](const PostgresStageState& s) -> const auto& { return s.run_owners; });

    const auto is_moved = [&](record_v3::StreamKind kind, std::uint64_t subject) noexcept -> bool {
        switch (kind) {
            case record_v3::StreamKind::Run:
                return run_move_index.count(subject) != 0;
            case record_v3::StreamKind::Lineage:
                return lineage_move_index.count(subject) != 0;
            case record_v3::StreamKind::Relation:
                return relation_move_index.count(subject) != 0;
            case record_v3::StreamKind::CoreThread:
                return false;
        }
        return false;
    };

    struct DedupRead {
        record_v3::StreamKind              kind{};
        std::uint64_t                      owner = 0;
        std::uint64_t                      subject = 0;
        std::optional<memory_v3::RefTuple> expected;
    };
    std::vector<DedupRead>                                                       dedup_reads;
    std::map<std::pair<record_v3::StreamKind, std::uint64_t>, std::size_t>       dedup_read_index;
    for (const PostgresStageState* state : stages) {
        for (const memory_v3::V3ReadRef& read : state->staged.read_refs) {
            if (read.kind == record_v3::StreamKind::CoreThread) {
                throw std::invalid_argument("a core thread stream has no ref");
            }
            if (is_moved(read.kind, read.subject)) continue;
            const std::uint64_t owner = read.kind == record_v3::StreamKind::Lineage
                                            ? owner_of(state->lineage_owners, read.subject)
                                            : owner_of(state->run_owners, read.subject);
            const auto key            = std::pair{read.kind, read.subject};
            const auto found          = dedup_read_index.find(key);
            if (found == dedup_read_index.end()) {
                dedup_read_index.emplace(key, dedup_reads.size());
                dedup_reads.push_back(DedupRead{read.kind, owner, read.subject, read.expected});
            } else {
                const DedupRead& existing = dedup_reads[found->second];
                const bool       same_exp =
                    (existing.expected.has_value() == read.expected.has_value()) &&
                    (!existing.expected || (existing.expected->sequence == read.expected->sequence &&
                                            existing.expected->fence == read.expected->fence &&
                                            existing.expected->head_id == read.expected->head_id));
                if (existing.owner != owner || !same_exp) {
                    throw std::invalid_argument("conflicting unmoved read_ref expectations in batch");
                }
            }
        }
    }
    const auto emit_single_read = [&](const DedupRead& read) {
        Statement s;
        s.role     = Role::ReadRef;
        s.kind     = read.kind;
        s.subject  = read.subject;
        s.expected = read.expected;
        switch (read.kind) {
            case record_v3::StreamKind::Run:
                s.sql = read.expected ? schema::kExpectRunRefGuardedSql : schema::kExpectRunRefAbsentGuardedSql;
                break;
            case record_v3::StreamKind::Lineage:
                s.sql = read.expected ? schema::kExpectLineageRefGuardedSql : schema::kExpectLineageRefAbsentGuardedSql;
                break;
            case record_v3::StreamKind::Relation:
                s.sql = read.expected ? schema::kExpectRelationRefGuardedSql : schema::kExpectRelationRefAbsentGuardedSql;
                break;
            case record_v3::StreamKind::CoreThread:
                throw std::invalid_argument("a core thread stream has no ref");
        }
        add_integer(s, read.owner, "owner_ordinal");
        add_integer(s, read.subject, "ref subject");
        if (read.expected) {
            add_integer(s, read.expected->sequence, "expected sequence");
            if (read.kind == record_v3::StreamKind::Run) add_integer(s, read.expected->fence.value_or(0), "expected fence");
            add_text(s, read.expected->head_id);
        }
        out.push_back(std::move(s));
    };

    std::array<std::vector<const DedupRead*>, 3> absent_by_kind;
    for (const DedupRead& read : dedup_reads) {
        if (read.expected) {
            emit_single_read(read);
            continue;
        }
        switch (read.kind) {
            case record_v3::StreamKind::Run:
                absent_by_kind[0].push_back(&read);
                break;
            case record_v3::StreamKind::Lineage:
                absent_by_kind[1].push_back(&read);
                break;
            case record_v3::StreamKind::Relation:
                absent_by_kind[2].push_back(&read);
                break;
            case record_v3::StreamKind::CoreThread:
                throw std::invalid_argument("a core thread stream has no ref");
        }
    }
    const std::array<std::string_view, 3> absent_batch_sqls{{
        schema::kExpectRunRefsAbsentGuardedBatchSql,
        schema::kExpectLineageRefsAbsentGuardedBatchSql,
        schema::kExpectRelationRefsAbsentGuardedBatchSql,
    }};
    for (std::size_t k = 0; k < absent_by_kind.size(); ++k) {
        const auto& group = absent_by_kind[k];
        if (group.empty()) continue;
        if (group.size() < 2U || options.force_zero_row_cas) {
            for (const DedupRead* r : group) emit_single_read(*r);
            continue;
        }
        std::string owners_arr   = "{";
        std::string subjects_arr = "{";
        Statement   s;
        s.role     = Role::ReadRef;
        s.kind     = group.front()->kind;
        s.subject  = group.front()->subject;
        s.expected = std::nullopt;
        s.sql      = absent_batch_sqls[k];
        s.batch_subjects.reserve(group.size());
        bool first = true;
        for (const DedupRead* r : group) {
            append_int_array_elem(owners_arr, first, r->owner, "owner_ordinal");
            append_int_array_elem(subjects_arr, first, r->subject, "ref subject");
            s.batch_subjects.push_back(r->subject);
            first = false;
        }
        owners_arr.push_back('}');
        subjects_arr.push_back('}');
        s.text(std::move(owners_arr));
        s.text(std::move(subjects_arr));
        out.push_back(std::move(s));
    }

    if (options.raise_store_write_format) {
        Statement s;
        s.sql  = schema::kRaiseStoreHeaderWriteFormatSql;
        s.role = Role::RaiseWriteFormat;
        add_integer(s, static_cast<std::uint64_t>(schema::kV3WriteFormat), "write_format");
        out.push_back(std::move(s));
    }
    batch.step(PostgresWriteStep::BeforeCommit);
    Statement commit;
    commit.sql  = schema::kCommitSql;
    commit.role = Role::Commit;
    out.push_back(std::move(commit));
    return batch;
}

// The parameters of each statement, made before anything is sent: a value the wire cannot carry is refused here.
std::vector<std::vector<detail::PgParam>> wire_params(const std::vector<Statement>& statements) {
    std::vector<std::vector<detail::PgParam>> out;
    out.reserve(statements.size());
    for (const Statement& s : statements) {
        std::vector<detail::PgParam> params;
        params.reserve(s.values.size());
        for (std::size_t i = 0; i < s.values.size(); ++i) {
            if (!s.values[i]) {
                params.push_back(detail::PgParam::null(s.formats[i]));
            } else if (s.formats[i] == detail::PgWireFormat::Binary) {
                params.push_back(detail::PgParam::binary(*s.values[i]));
            } else {
                params.push_back(detail::PgParam::text(*s.values[i]));
            }
        }
        out.push_back(std::move(params));
    }
    return out;
}

bool succeeded(PGresult* result) noexcept {
    const auto status = result ? PQresultStatus(result) : PGRES_FATAL_ERROR;
    return status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK;
}

std::string_view error_field(PGresult* result, int field) noexcept {
    const char* value = result ? PQresultErrorField(result, field) : nullptr;
    return value ? std::string_view(value) : std::string_view();
}

// The verdict a refused statement stands for, or none when its error is not a refusal of the stage.
std::optional<memory_v3::StageVerdict> refusal_of(PGconn* connection, const Statement& statement, PGresult* result) {
    const std::string_view sqlstate = error_field(result, PG_DIAG_SQLSTATE);
    const bool             guard    = error_field(result, PG_DIAG_CONSTRAINT_NAME) == schema::kCasGuardConstraintName;
    const bool             unique   = sqlstate == schema::kUniqueViolationSqlState;
    const bool             fk       = sqlstate == schema::kForeignKeyViolationSqlState;
    // At repeatable read a row another transaction changed after the stage's snapshot is not changed again: the
    // statement fails with a serialization failure, which is a moved ref (or a taken key) as much as a guard miss is.
    const bool concurrent = sqlstate == schema::kSerializationFailureSqlState;
    switch (statement.role) {
        case Role::SharedBlob:
            if (concurrent || sqlstate == schema::kDeadlockDetectedSqlState) {
                memory_v3::StageVerdict verdict;
                verdict.kind   = memory_v3::VerdictKind::RetryableConflict;
                verdict.detail = "shared blob upsert hit concurrent serialization or deadlock conflict";
                return verdict;
            }
            break;
        case Role::LineageSet:
            if (guard || concurrent) {
                return ordinal_verdict(memory_v3::VerdictKind::RunLineageOrdinalSet, memory_v3::OrdinalSpace::Run,
                                       statement.subject, "the run's lineage ordinal is set to another lineage");
            }
            break;
        case Role::Segment:
            if (unique || concurrent) {
                memory_v3::StageVerdict verdict;
                verdict.kind    = memory_v3::VerdictKind::SegmentKeyTaken;
                verdict.segment = statement.segment;
                verdict.detail  = "the segment key is held";
                return verdict;
            }
            break;
        case Role::IndexRow:
            if (fk) {
                memory_v3::StageVerdict verdict;
                verdict.kind   = memory_v3::VerdictKind::TargetCollected;
                verdict.index  = statement.index;
                verdict.detail = "index target segment was collected";
                return verdict;
            }
            if (unique || concurrent) {
                memory_v3::StageVerdict verdict;
                verdict.kind   = memory_v3::VerdictKind::UniqueKeyTaken;
                verdict.index  = statement.index;
                verdict.detail = "the index key is held";
                return verdict;
            }
            break;
        case Role::SegmentEdge:
            if (fk) {
                memory_v3::StageVerdict verdict;
                verdict.kind    = memory_v3::VerdictKind::TargetCollected;
                verdict.segment = statement.segment;
                verdict.detail  = "segment edge target was collected";
                return verdict;
            }
            break;
        case Role::SegmentBlobEdge:
            if (fk) {
                const std::string_view constraint = error_field(result, PG_DIAG_CONSTRAINT_NAME);
                if (constraint.empty() || constraint == schema::kSegmentBlobEdgeBlobFkName) {
                    memory_v3::StageVerdict verdict;
                    verdict.kind    = memory_v3::VerdictKind::RetryableConflict;
                    verdict.segment = statement.segment;
                    verdict.detail  = "shared blob referenced by segment_blob_edge was collected";
                    return verdict;
                }
            }
            if (concurrent || sqlstate == schema::kDeadlockDetectedSqlState) {
                memory_v3::StageVerdict verdict;
                verdict.kind    = memory_v3::VerdictKind::RetryableConflict;
                verdict.segment = statement.segment;
                verdict.detail  = "segment_blob_edge insert hit concurrent serialization or deadlock conflict";
                return verdict;
            }
            break;
        case Role::RefMove:
            if (fk) {
                memory_v3::StageVerdict verdict;
                verdict.kind    = memory_v3::VerdictKind::TargetCollected;
                verdict.segment = statement.segment;
                verdict.detail  = "ref target segment was collected";
                return verdict;
            }
            if (guard || concurrent) return ref_verdict(connection, statement);
            break;
        case Role::ReadRef:
            if (guard || concurrent) return ref_verdict(connection, statement);
            break;
        case Role::RaiseWriteFormat:
        case Role::Commit:
            break;
    }
    return std::nullopt;
}

[[noreturn]] void throw_statement_error(const Statement& statement, PGresult* result) {
    const char* detail = result ? PQresultErrorMessage(result) : nullptr;
    throw PostgresV3StatementError(std::string("PostgreSQL v3 write statement failed (") +
                                       std::to_string(static_cast<int>(statement.role)) +
                                       "): " + (detail && *detail ? detail : "no answer"),
                                   std::string(error_field(result, PG_DIAG_SQLSTATE)));
}

template <class BuildBatchFn, class RollbackFn, class CommitFn>
PostgresCommitResult execute_commit_batch(PGconn*                    connection,
                                          const PostgresWriteOptions& options,
                                          BuildBatchFn&&             build_fn,
                                          RollbackFn&&               rollback_fn,
                                          CommitFn&&                 commit_fn) {
    Batch                                     batch;
    std::vector<std::vector<detail::PgParam>> params;
    try {
        batch  = build_fn();
        params = wire_params(batch.statements);
    } catch (...) {
        rollback_fn();
        throw;
    }
    const std::vector<Statement>& statements = batch.statements;

    std::size_t next_step = 0;
    const auto  fire_steps = [&](std::size_t sent) {
        while (next_step < batch.steps.size() && batch.steps[next_step].first == sent) {
            if (options.on_step) options.on_step(batch.steps[next_step].second);
            ++next_step;
        }
    };

    detail::PgConnectionResetScope      reset_scope(connection);
    std::vector<detail::PipelineResult> results;
    bool                                commit_sent = false;
    try {
#ifdef LIBPQ_HAS_PIPELINING
        if (options.use_pipeline && detail::pipeline_mode_supported()) {
            detail::PgPipeline pipeline(connection);
            fire_steps(0);
            for (std::size_t i = 0; i < statements.size(); ++i) {
                pipeline.send(statements[i].sql, params[i]);
                commit_sent = statements[i].role == Role::Commit;
                fire_steps(i + 1);
            }
            const std::function<void(int)> after_send = options.after_commit_send;
            results = pipeline.finish(after_send ? &after_send : nullptr);
        } else
#endif
        {
            fire_steps(0);
            for (std::size_t i = 0; i < statements.size(); ++i) {
                commit_sent = statements[i].role == Role::Commit;
                results.push_back(detail::exec_params_formatted(connection, statements[i].sql, params[i]));
                if (!succeeded(results.back().get())) break;
                fire_steps(i + 1);
            }
        }
    } catch (...) {
        const bool lost = reset_scope.was_reset() || PQstatus(connection) != CONNECTION_OK;
        rollback_fn();
        if (commit_sent && lost) {
            throw PostgresV3Error(PostgresV3ErrorReason::CommitOutcomeUnknown,
                                  "PostgreSQL v3 write lost the answer to its COMMIT: it committed whole or not at all");
        }
        throw;
    }

    if (commit_sent && !(results.size() == statements.size() && succeeded(results.back().get())) &&
        (reset_scope.was_reset() || PQstatus(connection) != CONNECTION_OK)) {
        rollback_fn();
        if (PQstatus(connection) != CONNECTION_OK) detail::reset_pg_connection(connection);
        throw PostgresV3Error(PostgresV3ErrorReason::CommitOutcomeUnknown,
                              "PostgreSQL v3 write lost the answer to its COMMIT: it committed whole or not at all");
    }
    for (std::size_t i = 0; i < results.size(); ++i) {
        PGresult* const result = results[i].get();
        if (succeeded(result)) continue;
#ifdef LIBPQ_HAS_PIPELINING
        if (result && PQresultStatus(result) == PGRES_PIPELINE_ABORTED) continue;
#endif
        rollback_fn();
        if (std::optional<memory_v3::StageVerdict> verdict = refusal_of(connection, statements[i], result)) {
            const std::string_view sqlstate = error_field(result, PG_DIAG_SQLSTATE);
            const bool guard = error_field(result, PG_DIAG_CONSTRAINT_NAME) == schema::kCasGuardConstraintName;
            PostgresCommitResult   refused{std::move(*verdict)};
            const bool             insert_ref_raced =
                !options.force_zero_row_cas && statements[i].role == Role::RefMove &&
                !statements[i].expected.has_value() && !refused.verdict.refs.empty() &&
                refused.verdict.refs.front().actual.has_value();
            const bool guard_raced =
                !options.force_zero_row_cas && guard &&
                (statements[i].role == Role::LineageSet || statements[i].role == Role::RefMove ||
                 statements[i].role == Role::ReadRef);
            refused.concurrent = sqlstate == schema::kSerializationFailureSqlState ||
                                 sqlstate == schema::kUniqueViolationSqlState || insert_ref_raced || guard_raced ||
                                 refused.verdict.kind == memory_v3::VerdictKind::RetryableConflict;
            return refused;
        }
        throw_statement_error(statements[i], result);
    }
    if (results.size() != statements.size()) {
        rollback_fn();
        throw std::runtime_error("PostgreSQL v3 write was answered for fewer statements than it sent");
    }
    const char* tag = PQcmdStatus(results.back().get());
    if (tag == nullptr || std::string_view(tag) != "COMMIT") {
        rollback_fn();
        throw std::runtime_error("PostgreSQL v3 write transaction did not commit");
    }
    commit_fn();
    return PostgresCommitResult{};
}

}  // namespace

PostgresCommitResult commit_postgres_stage(PostgresStage& stage, const PostgresWriteOptions& options) {
    PGconn* const connection = stage.connection();
    if (stage.committed()) {
        throw std::invalid_argument("the stage was committed; a committed stage takes no further call");
    }
    if (connection == nullptr || PQstatus(connection) != CONNECTION_OK ||
        PQtransactionStatus(connection) != PQTRANS_INTRANS) {
        throw PostgresV3Error(PostgresV3ErrorReason::TransactionNotActive,
                              "PostgreSQL v3 write requires the stage's open transaction");
    }
    enable_v3_prepared_statements(connection);
    const PostgresStageState& state = stage.state();
    const auto                refuse = [&](memory_v3::StageVerdict verdict) {
        stage.rollback();
        return PostgresCommitResult{std::move(verdict)};
    };

    if (memory_v3::StageVerdict verdict = memory_v3::validate_v3_stage(StagedLayout(state), state.staged); !verdict.ok()) {
        return refuse(std::move(verdict));
    }

    return execute_commit_batch(
        connection, options,
        [&] { return build_batch(state, options); },
        [&] { stage.rollback(); },
        [&] { stage.complete_commit(); });
}

PostgresCommitResult commit_postgres_batch(PGconn*                                    connection,
                                           std::span<const PostgresStageState* const> stages,
                                           const PostgresWriteOptions&                options) {
    if (stages.empty()) {
        throw std::invalid_argument("PostgreSQL v3 batch commit requires at least one stage");
    }
    if (connection == nullptr || PQstatus(connection) != CONNECTION_OK ||
        PQtransactionStatus(connection) != PQTRANS_INTRANS) {
        throw PostgresV3Error(PostgresV3ErrorReason::TransactionNotActive,
                              "PostgreSQL v3 batch write requires an open transaction");
    }
    enable_v3_prepared_statements(connection);
    for (const PostgresStageState* state : stages) {
        if (!state) throw std::invalid_argument("null stage state in batch");
        if (state->committed) {
            throw std::invalid_argument("a committed stage takes no further call");
        }
        if (memory_v3::StageVerdict verdict = memory_v3::validate_v3_stage(StagedLayout(*state), state->staged);
            !verdict.ok()) {
            return PostgresCommitResult{std::move(verdict)};
        }
    }

    const auto rollback_conn = [connection]() noexcept {
        if (!connection || PQstatus(connection) != CONNECTION_OK) return;
#ifdef LIBPQ_HAS_PIPELINING
        if (PQpipelineStatus(connection) != PQ_PIPELINE_OFF) {
            detail::reset_pg_connection(connection);
            return;
        }
#endif
        if (PQtransactionStatus(connection) != PQTRANS_IDLE) {
            detail::note_pg_sync_query(connection);
            if (PGresult* res = PQexec(connection, schema::kRollbackSql.data())) {
                PQclear(res);
            }
        }
        if (PQtransactionStatus(connection) != PQTRANS_IDLE || PQisnonblocking(connection) != 0) {
            detail::reset_pg_connection(connection);
        }
    };

    return execute_commit_batch(
        connection, options,
        [&] { return build_merged_batch(stages, options); },
        rollback_conn,
        [] {});
}

PostgresCommitResult apply_postgres_write_plan(PostgresStage& stage, const memory_v3::WritePlan& plan,
                                               const PostgresWriteOptions& options) {
    memory_v3::apply_v3_write_plan(stage, plan);
    return commit_postgres_stage(stage, options);
}

}  // namespace neograph::program::detail::postgres_v3
