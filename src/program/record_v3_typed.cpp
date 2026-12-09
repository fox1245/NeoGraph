#include "record_v3_typed.h"

#include "canonical_json.h"

#include "child_record_shape.h"

#include "../core/context_json_access.h"
#include "../core/hook_outbox_json_access.h"

#include "../core/sha256.h"

#include <array>
#include <atomic>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#if defined(NEOGRAPH_PROGRAM_TESTING)
#include "../core/v3_layer_work_counts.h"
#define NEOGRAPH_V3_LAYER_WORK_SCOPE() ::neograph::detail::V3LayerWorkScope v3_layer_work_scope_guard_

namespace neograph::program::detail {
namespace {

thread_local std::uint64_t g_record_json_parse_count = 0;
thread_local V3WorkCounts  g_v3_work_counts{};

}  // namespace

json parse_json_strict_v3_layer(std::string_view bytes) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    ++g_v3_work_counts.strict_parses;
    json value = neograph::detail::parse_json_strict(bytes);
    ++g_v3_work_counts.canonicalisations;
    return value;
}

json parse_vouched_json_v3_layer(std::string_view bytes) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    ++g_v3_work_counts.strict_parses;
    return neograph::detail::parse_vouched_json(bytes);
}

json parse_json_strict(std::string_view bytes) {
    ++g_record_json_parse_count;
    ++g_v3_work_counts.strict_parses;
    json value = neograph::detail::parse_json_strict(bytes);
    ++g_v3_work_counts.canonicalisations;
    return value;
}

std::string canonical_json_bytes(const json& value) {
    ++g_v3_work_counts.canonicalisations;
    return neograph::detail::canonical_json_bytes(value);
}

std::string canonical_json_bytes_unchecked(const json& value) {
    ++g_v3_work_counts.canonicalisations;
    return neograph::detail::canonical_json_bytes_unchecked(value);
}

std::string sha256_identity(std::string_view preamble, std::string_view domain, std::string_view bytes) {
    ++g_v3_work_counts.identity_hashes;
    return neograph::detail::sha256_identity(preamble, domain, bytes);
}

std::string sha256_identity(std::string_view domain, std::string_view bytes) {
    return sha256_identity("NeoGraph Program identity v1", domain, bytes);
}

std::uint64_t record_json_parse_count() noexcept {
    return g_record_json_parse_count;
}

void reset_record_json_parse_count() noexcept {
    g_record_json_parse_count = 0;
}

V3WorkCounts v3_work_counts() noexcept {
    return g_v3_work_counts;
}

std::uint64_t v3_strict_parse_count() noexcept {
    return g_v3_work_counts.strict_parses;
}

std::uint64_t v3_canonicalisation_count() noexcept {
    return g_v3_work_counts.canonicalisations;
}

std::uint64_t v3_identity_hash_count() noexcept {
    return g_v3_work_counts.identity_hashes;
}

V3EncoderWorkCounts v3_encoder_work_counts() noexcept {
    const auto counts = neograph::detail::v3_layer_work_counts();
    return V3EncoderWorkCounts{
        counts.json_deep_copies,
        counts.strict_tree_validations,
        counts.member_lookups,
    };
}

std::uint64_t v3_json_deep_copy_count() noexcept {
    return v3_encoder_work_counts().json_deep_copies;
}

std::uint64_t v3_strict_tree_validation_count() noexcept {
    return v3_encoder_work_counts().strict_tree_validations;
}

std::uint64_t v3_member_lookup_count() noexcept {
    return v3_encoder_work_counts().member_lookups;
}

void reset_v3_work_counts() noexcept {
    g_v3_work_counts = {};
    neograph::detail::reset_v3_layer_work_counts();
}

void note_v3_canonicalisation_for_testing() noexcept {
    ++g_v3_work_counts.canonicalisations;
}

}  // namespace neograph::program::detail
#else
#define NEOGRAPH_V3_LAYER_WORK_SCOPE() ((void)0)
#endif

namespace neograph::program::detail::record_v3 {
namespace {

#if defined(NEOGRAPH_PROGRAM_TESTING)
std::mutex& typed_command_builds_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::map<std::string, std::uint64_t, std::less<>>& typed_command_builds() {
    static std::map<std::string, std::uint64_t, std::less<>> builds;
    return builds;
}

void note_typed_command_entry_build(std::string_view entry_id) {
    const std::lock_guard<std::mutex> lock(typed_command_builds_mutex());
    auto& builds = typed_command_builds();
    const auto found = builds.find(entry_id);
    if (found == builds.end()) {
        builds.emplace(std::string(entry_id), 1);
    } else {
        ++found->second;
    }
}
#endif

constexpr bool is_envelope_field_kind(FieldKind kind) noexcept {
    return kind == FieldKind::Format || kind == FieldKind::Version || kind == FieldKind::SelfId;
}

std::size_t declared_tuple_slot_count(const FieldTable& table) noexcept {
    std::size_t count = 0;
    for (const FieldDecl& field : fields_of(table)) {
        if (!is_envelope_field_kind(type_of(field).kind)) {
            ++count;
        }
    }
    return count;
}

const FormatEntry& require_registered_format(std::string_view format_name) {
    const FormatEntry* fmt = find_format(format_name);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "format missing from schema");
    }
    return *fmt;
}

const FieldDecl& member_of(const StructDecl& decl, std::string_view name) {
    for (const FieldDecl& field : fields_of(decl)) {
        if (field.name == name) return field;
    }
    throw RecordV3Error(RecordV3ErrorCode::TypeMismatch, "struct lacks a declared field");
}

// Whether the slot at the reader stands for none. A null slot stands for none only where the declaration lets the
// member be none: the null slot of a required member is a presence mismatch, except that of a JSON member, whose
// null is its value. A member that requires a sibling is checked against the sibling by the SlotPresence of its list.
bool slot_is_none(CborReader& reader, const FieldDecl& field) {
    if (!reader.next_is_null()) {
        return false;
    }
    if (field.requires_field == kNoIndex && field.presence == Presence::Required) {
        if (type_of(field).kind == FieldKind::Json) {
            return false;
        }
        throw RecordV3Error(RecordV3ErrorCode::PresenceMismatch, "required field cannot be null");
    }
    reader.read_null();
    return true;
}

// Which members of one list of declarations stood for none, to check the members that require a sibling: such a
// member is set exactly when its sibling is, and a required or absent-unless-set member cannot be none beside a
// sibling that is set.
class SlotPresence {
public:
    explicit SlotPresence(std::span<const FieldDecl> fields) : fields_(fields) {}

    bool is_none(CborReader& reader, const FieldDecl& field) {
        const bool none = slot_is_none(reader, field);
        read_.emplace_back(&field, none);
        return none;
    }

    void check() const {
        for (const auto& [field, none] : read_) {
            if (field->requires_field == kNoIndex) {
                continue;
            }
            const FieldDecl* sibling = &fields_[field->requires_field];
            for (const auto& [other, sibling_none] : read_) {
                if (other != sibling) {
                    continue;
                }
                if (sibling_none && !none) {
                    throw RecordV3Error(RecordV3ErrorCode::PresenceMismatch,
                                        "field is present when requires_field sibling is absent");
                }
                if (!sibling_none && none &&
                    (field->presence == Presence::Required ||
                     field->presence == Presence::AbsentUnlessSet)) {
                    throw RecordV3Error(RecordV3ErrorCode::PresenceMismatch,
                                        "required field is none when sibling is present");
                }
            }
        }
    }

private:
    std::span<const FieldDecl>                      fields_;
    std::vector<std::pair<const FieldDecl*, bool>> read_;
};

std::string read_text_slot(CborReader& reader) {
    return std::string(reader.read_text());
}

std::string read_empty_means_none_text_slot(CborReader& reader, const FieldDecl& field) {
    if (slot_is_none(reader, field)) {
        return {};
    }
    std::string value = read_text_slot(reader);
    if (field.presence == Presence::EmptyMeansNone && value.empty()) {
        throw RecordV3Error(RecordV3ErrorCode::PresenceMismatch,
                            "empty-means-none field encoded as empty string instead of null");
    }
    return value;
}

std::string read_digest_slot(CborReader& reader) {
    return own_id_text(reader.read_bytes());
}

std::uint64_t read_u64_slot(CborReader& reader) {
    return reader.read_uint();
}

std::uint32_t read_u32_slot(CborReader& reader) {
    const std::uint64_t value = reader.read_uint();
    if (value > std::numeric_limits<std::uint32_t>::max()) {
        throw RecordV3Error(RecordV3ErrorCode::IntegerOutOfRange, "CBOR uint exceeds uint32");
    }
    return static_cast<std::uint32_t>(value);
}

const FormatEntry* find_entry_format(const SegmentEntry& entry) {
    if (entry.format_code > std::numeric_limits<std::uint32_t>::max()) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "format_code exceeds uint32");
    }
    return find_format_code(static_cast<std::uint32_t>(entry.format_code));
}

bool read_bool_slot(CborReader& reader) {
    return reader.read_bool();
}

std::optional<std::uint64_t> read_optional_u64_slot(CborReader& reader, const FieldDecl& field) {
    if (slot_is_none(reader, field)) {
        return std::nullopt;
    }
    return reader.read_uint();
}

std::int64_t read_i64_slot(CborReader& reader) {
    return reader.read_int();
}

std::optional<std::string> read_optional_digest_slot(CborReader& reader, const FieldDecl& field) {
    if (slot_is_none(reader, field)) {
        return std::nullopt;
    }
    return read_digest_slot(reader);
}

json read_json_slot(CborReader&                          reader,
                    const RecordLimits&                  limits,
                    const record_v3::JsonBlobDecodeContext& blob_ctx,
                    std::size_t                          tuple_depth = 1) {
    const std::size_t rem_depth =
        (tuple_depth <= limits.max_depth) ? (limits.max_depth - tuple_depth) : 0;
    return decode_json_slot_value(reader, rem_depth, blob_ctx);
}

std::optional<json> read_optional_json_slot(CborReader&                          reader,
                                            const FieldDecl&                     field,
                                            const RecordLimits&                  limits,
                                            const record_v3::JsonBlobDecodeContext& blob_ctx,
                                            std::size_t                          tuple_depth = 1) {
    if (slot_is_none(reader, field)) {
        return std::nullopt;
    }
    return read_json_slot(reader, limits, blob_ctx, tuple_depth);
}

std::vector<std::string> read_text_list_slot(CborReader& reader) {
    const std::uint64_t count = reader.read_array();
    std::vector<std::string> out;
    out.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        out.emplace_back(reader.read_text());
    }
    return out;
}

BudgetLimits read_module_link_budget_slot(CborReader& reader) {
    const StructDecl* decl = find_struct("ModuleLinkBudget");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "ModuleLinkBudget length differs from declared field count");
    }
    BudgetLimits budget;
    budget.wall_time_ms           = read_u64_slot(reader);
    budget.model_tokens           = read_u64_slot(reader);
    budget.monetary_microunits    = read_u64_slot(reader);
    budget.max_concurrency        = read_u32_slot(reader);
    budget.max_program_operations = read_u64_slot(reader);
    budget.max_core_steps         = read_u64_slot(reader);
    budget.max_dynamic_compiles   = read_u32_slot(reader);
    budget.max_child_depth        = read_u32_slot(reader);
    budget.max_total_children     = read_u64_slot(reader);
    return budget;
}

std::string read_empty_means_none_link_slot(CborReader& reader, const FieldDecl& field) {
    if (slot_is_none(reader, field)) {
        return {};
    }
    return read_digest_slot(reader);
}

std::optional<std::string> read_optional_text_slot(CborReader& reader, const FieldDecl& field) {
    if (slot_is_none(reader, field)) {
        return std::nullopt;
    }
    return read_text_slot(reader);
}

RunBudget read_run_budget_slot(CborReader& reader) {
    const StructDecl* decl = find_struct("RunBudget");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "RunBudget length differs from declared field count");
    }
    RunBudget budget;
    budget.wall_time_ms           = read_u64_slot(reader);
    budget.model_tokens           = read_u64_slot(reader);
    budget.monetary_microunits    = read_u64_slot(reader);
    budget.max_concurrency        = read_u32_slot(reader);
    budget.max_program_operations = read_u64_slot(reader);
    budget.max_core_steps         = read_u64_slot(reader);
    budget.max_dynamic_compiles   = read_u64_slot(reader);
    budget.max_child_depth        = read_u32_slot(reader);
    budget.max_total_children     = read_u64_slot(reader);
    budget.max_node_retries       = read_optional_u64_slot(reader, member_of(*decl, "max_node_retries"));
    return budget;
}

ProgramContinuation read_journal_continuation_slot(CborReader&         reader,
                                                   std::uint32_t       storage_schema_version) {
    const bool   fenced = storage_schema_version != ProgramJournalRecord::MIN_STORAGE_SCHEMA_VERSION;
    const StructDecl* decl =
        find_struct(fenced ? "ContinuationFenced" : "ContinuationUnfenced");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "continuation length differs from declared field count");
    }
    ProgramContinuation continuation;
    continuation.operation_id = read_text_slot(reader);
    continuation.state = continuation_state_from_string(read_text_slot(reader));
    continuation.attempt = read_u64_slot(reader);
    // A record written before the ownership fence reads as the initial fence.
    continuation.fence = fenced ? read_u64_slot(reader) : ProgramContinuation::kInitialFence;
    return continuation;
}

const FieldDecl* find_declared_field(const FieldTable& table, std::string_view name) {
    for (const FieldDecl& field : fields_of(table)) {
        if (field.name == name) return &field;
    }
    return nullptr;
}

const FieldDecl& require_declared_field(const FieldTable& table, std::string_view name) {
    const FieldDecl* field = find_declared_field(table, name);
    if (field == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::TypeMismatch,
                            "field table lacks a declared field");
    }
    return *field;
}

ProgramContinuation read_run_continuation_slot(CborReader&      reader,
                                                 const FieldDecl& field,
                                                 HashRule         rule) {
    const StructDecl& decl    = struct_of(type_of(field));
    const std::uint64_t count = reader.read_array();
    if (count != fields_of(decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "continuation length differs from declared field count");
    }
    ProgramContinuation continuation;
    continuation.operation_id = read_text_slot(reader);
    continuation.state        = continuation_state_from_string(read_text_slot(reader));
    continuation.attempt      = read_u64_slot(reader);
    if (decl.name == "ContinuationFenced") {
        continuation.fence = read_u64_slot(reader);
        if (rule == HashRule::Text && continuation.fence == 1) {
            throw std::invalid_argument(
                "Program run record version 7 carries a fence other than 1");
        }
    } else {
        continuation.fence = ProgramContinuation::kInitialFence;
    }
    return continuation;
}

std::optional<CoreCheckpointIdentity> read_optional_run_checkpoint_slot(CborReader&      reader,
                                                                        const FieldDecl& field) {
    if (slot_is_none(reader, field)) {
        return std::nullopt;
    }
    const StructDecl& decl    = struct_of(type_of(field));
    const std::uint64_t count = reader.read_array();
    if (count != fields_of(decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "checkpoint length differs from declared field count");
    }
    CoreCheckpointIdentity checkpoint{};
    checkpoint.core_name                 = read_text_slot(reader);
    checkpoint.core_generation_id        = read_text_slot(reader);
    checkpoint.core_thread_id            = read_text_slot(reader);
    checkpoint.checkpoint_id             = read_text_slot(reader);
    checkpoint.checkpoint_schema_version = read_u32_slot(reader);
    return checkpoint;
}

std::optional<ProgramAttemptResume> read_optional_attempt_resume_slot(
    CborReader&                              reader,
    const FieldDecl&                         field,
    const RecordLimits&                      limits,
    const record_v3::JsonBlobDecodeContext&  blob_ctx) {
    if (slot_is_none(reader, field)) {
        return std::nullopt;
    }
    const StructDecl& decl    = struct_of(type_of(field));
    const std::uint64_t count = reader.read_array();
    if (count != fields_of(decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "attempt resume length differs from declared field count");
    }
    ProgramAttemptResume resume;
    resume.checkpoint_id = read_text_slot(reader);
    resume.value         = read_json_slot(reader, limits, blob_ctx, 2);
    return resume;
}

ProgramPersistedInvocation read_persisted_invocation_slot(
    CborReader&                              reader,
    const RecordLimits&                      limits,
    const record_v3::JsonBlobDecodeContext&  blob_ctx,
    std::size_t                              json_depth) {
    const StructDecl* decl = find_struct("PersistedInvocation");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "PersistedInvocation length differs from declared field count");
    }
    ProgramPersistedInvocation invocation;
    invocation.input          = read_json_slot(reader, limits, blob_ctx, json_depth);
    invocation.granted_budget = read_run_budget_slot(reader);
    invocation.trace_id       = read_text_slot(reader);
    if (!slot_is_none(reader, member_of(*decl, "parent_run_id"))) {
        invocation.parent_run_id = read_text_slot(reader);
    }
    invocation.child_depth =
        read_optional_u64_slot(reader, member_of(*decl, "child_depth")).value_or(0);
    return invocation;
}

// A reference-only record that a segment names is an entry of its transaction, or a visible entry of its stream (the first
// segment, the restart frame's earlier segments) held as the stored text the resolved reference carries. The text is the
// record the scope admitted, and the record's parser checks its id.
ProgramResult result_of_target(TransactionDecoder& decoder, const ResolvedReference& target) {
    if (target.in_transaction) return decode_typed_result(decoder, target.segment, target.index);
    return ProgramResult::parse(target.text);
}
RunInvocation invocation_of_target(TransactionDecoder& decoder, const ResolvedReference& target) {
    if (target.in_transaction) return decode_typed_run_invocation(decoder, target.segment, target.index);
    return RunInvocation::parse(target.text);
}

ProgramChildRecord read_child_record_slot(CborReader&          reader,
                                          TransactionDecoder&  decoder,
                                          const RecordLimits&  limits,
                                          std::size_t          segment,
                                          std::size_t          index,
                                          std::size_t          json_depth,
                                          HashRule             rule) {
    const StructDecl* decl = find_struct("ChildRecord");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "ChildRecord length differs from declared field count");
    }
    const TypeNode* terminal_result_type = nullptr;
    for (const FieldDecl& field : fields_of(*decl)) {
        if (field.name == "terminal_result") {
            terminal_result_type = &type_of(field);
            break;
        }
    }

    ProgramChildRecord child;
    child.child_run_id = read_text_slot(reader);
    child.link_id      = read_digest_slot(reader);
    child.link_receipt = read_text_slot(reader);
    child.invocation   = read_persisted_invocation_slot(reader, limits, decoder.blob_decode_context(segment),
                                                        json_depth);
    child.state        = program_child_state_from_string(read_text_slot(reader));
    if (!slot_is_none(reader, member_of(*decl, "terminal_result"))) {
        if (terminal_result_type == nullptr) {
            throw RecordV3Error(RecordV3ErrorCode::TypeMismatch,
                                "ChildRecord declares no terminal_result field");
        }
        const ResolvedReference target =
            decoder.resolve_reference(reader, segment, index, *terminal_result_type);
        child.terminal_result = result_of_target(decoder, target);
    }
    const std::optional<std::uint64_t> generation =
        read_optional_u64_slot(reader, member_of(*decl, "terminal_generation"));
    // A record of a shallow table has one text: the generation member is set exactly when it is not zero.
    if (rule == HashRule::Shallow && generation.has_value() && *generation == 0) {
        throw std::invalid_argument("Program child record carries a zero result generation");
    }
    child.terminal_generation = generation.value_or(0);
    return child;
}

std::vector<ProgramChildRecord> read_run_record_children_slot(CborReader&          reader,
                                                              TransactionDecoder&  decoder,
                                                              const RecordLimits&  limits,
                                                              std::size_t          segment,
                                                              std::size_t          index,
                                                              HashRule             rule) {
    const std::uint64_t count = reader.read_array();
    // A record of a shallow table has one text: the children member is set exactly when the list is not empty.
    if (rule == HashRule::Shallow && count == 0) {
        throw std::invalid_argument("Program run record carries an empty children list");
    }
    std::vector<ProgramChildRecord> children;
    children.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        children.push_back(read_child_record_slot(reader, decoder, limits, segment, index, 4, rule));
    }
    return children;
}

std::optional<InvocationArtifactReference> read_optional_invocation_artifact_slot(
    CborReader& reader, const FieldDecl& field) {
    if (slot_is_none(reader, field)) {
        return std::nullopt;
    }
    const StructDecl* decl    = find_struct("InvocationArtifact");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "InvocationArtifact length differs from declared field count");
    }
    InvocationArtifactReference artifact;
    artifact.artifact_identity = read_text_slot(reader);
    artifact.uri               = read_text_slot(reader);
    artifact.media_type        = read_text_slot(reader);
    artifact.size_bytes        = read_u64_slot(reader);
    return artifact;
}

ProgramUsage read_result_usage_slot(CborReader& reader) {
    const StructDecl* decl    = find_struct("ResultUsage");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "ResultUsage length differs from declared field count");
    }
    ProgramUsage usage;
    usage.wall_time_ms        = read_u64_slot(reader);
    usage.model_tokens        = read_u64_slot(reader);
    usage.monetary_microunits = read_u64_slot(reader);
    usage.program_operations  = read_u64_slot(reader);
    usage.core_steps          = read_u64_slot(reader);
    usage.peak_concurrency    = read_u32_slot(reader);
    usage.node_retries        = read_optional_u64_slot(reader, member_of(*decl, "node_retries")).value_or(0);
    return usage;
}

std::optional<CoreCheckpointIdentity> read_optional_checkpoint_identity_slot(CborReader&      reader,
                                                                             const FieldDecl& field) {
    if (slot_is_none(reader, field)) {
        return std::nullopt;
    }
    const StructDecl* decl    = find_struct("CoreCheckpointIdentity");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "CoreCheckpointIdentity length differs from declared field count");
    }
    CoreCheckpointIdentity checkpoint{};
    checkpoint.core_name                 = read_text_slot(reader);
    checkpoint.core_generation_id        = read_digest_slot(reader);
    checkpoint.core_thread_id            = read_text_slot(reader);
    checkpoint.checkpoint_id             = read_text_slot(reader);
    checkpoint.checkpoint_schema_version = read_u32_slot(reader);
    return checkpoint;
}

std::optional<ProgramFailure> read_optional_result_failure_slot(
    CborReader&                              reader,
    const FieldDecl&                         field,
    const RecordLimits&                      limits,
    const record_v3::JsonBlobDecodeContext&  blob_ctx) {
    if (slot_is_none(reader, field)) {
        return std::nullopt;
    }
    const StructDecl* decl    = find_struct("ResultFailure");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "ResultFailure length differs from declared field count");
    }
    ProgramFailure failure;
    failure.code         = read_text_slot(reader);
    failure.message      = read_text_slot(reader);
    failure.operation_id = read_text_slot(reader);
    failure.core_node    = read_text_slot(reader);
    failure.attempts     = read_u32_slot(reader);
    failure.witness      = read_json_slot(reader, limits, blob_ctx, 2);
    return failure;
}

std::optional<ParsedProviderBudgetAuthority> read_optional_provider_budget_authority_slot(
    CborReader&                              reader,
    const FieldDecl&                         field,
    const RecordLimits&                      limits,
    const record_v3::JsonBlobDecodeContext&  blob_ctx) {
    if (slot_is_none(reader, field)) {
        return std::nullopt;
    }
    const StructDecl* decl    = find_struct("ProviderBudgetAuthority");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "ProviderBudgetAuthority length differs from declared field count");
    }
    ParsedProviderBudgetAuthority authority;
    authority.charged          = read_u64_slot(reader);
    authority.reserved         = read_u64_slot(reader);
    authority.provider_effects = read_text_list_slot(reader);
    authority.reports          = read_json_slot(reader, limits, blob_ctx, 2);
    authority.has_report       = read_bool_slot(reader);
    return authority;
}

JavaScriptCommand read_javascript_command_slot(CborReader&                              reader,
                                               const RecordLimits&                      limits,
                                               const record_v3::JsonBlobDecodeContext&  blob_ctx) {
    const StructDecl* decl    = find_struct("JavaScriptCommand");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "JavaScriptCommand length differs from declared field count");
    }
    const std::uint32_t protocol_version = read_u32_slot(reader);
    std::string         kind_text        = read_text_slot(reader);
    const std::uint32_t import_slot      = read_u32_slot(reader);
    std::string         source_site      = read_text_slot(reader);
    json                arguments        = read_json_slot(reader, limits, blob_ctx, 2);

    if (kind_text.empty()) {
        throw std::invalid_argument("JavaScript command field 'kind' must be a nonempty string");
    }
    const auto kind = javascript_command_kind_from_string(kind_text);
    if (source_site.empty()) {
        throw std::invalid_argument("JavaScript command field 'source_site' must be a nonempty string");
    }
    return JavaScriptCommand::make(protocol_version, kind, import_slot, std::move(source_site),
                                   std::move(arguments));
}

ModuleLinkReceipt read_verified_module_link_entry(const SegmentEntry& entry,
                                                  const FormatEntry&  fmt) {
    if (fmt.format != kModuleLinkReceiptFormat) {
        throw std::invalid_argument("Stored ModuleLinkReceipt has unknown format");
    }
    if (entry.storage_schema_version != ModuleLinkReceipt::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored ModuleLinkReceipt schema version is unsupported");
    }
    const auto version = static_cast<std::uint32_t>(entry.storage_schema_version);
    const FieldTable* table = find_table(fmt.code, version);
    if (table == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownTable,
                            "no field table for format_code and storage_schema_version");
    }
    if (!entry.own_id.has_value()) {
        throw RecordV3Error(RecordV3ErrorCode::BadOwnId,
                            "table has SelfId field, but entry has no own_id");
    }
    const std::string stored_id = own_id_text(*entry.own_id);

    CborReader reader(entry.tuple);
    const std::uint64_t tuple_len = reader.read_array();
    if (tuple_len != declared_tuple_slot_count(*table)) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "tuple length differs from declared field count");
    }

    ModuleLinkReceiptData data;
    data.owner_scope                       = read_text_slot(reader);
    data.parent_module_id                  = read_digest_slot(reader);
    data.dependency_merkle_root            = read_digest_slot(reader);
    data.child_name                        = read_text_slot(reader);
    data.child_program_version_id          = read_digest_slot(reader);
    data.child_bundle_id                   = read_digest_slot(reader);
    data.child_input_contract_fingerprint  = read_digest_slot(reader);
    data.child_output_contract_fingerprint = read_digest_slot(reader);
    data.granted_capabilities              = read_text_list_slot(reader);
    data.granted_effects                   = read_text_list_slot(reader);
    data.budget                            = read_module_link_budget_slot(reader);
    const std::string minimum_guarantee    = read_text_slot(reader);

    if (!reader.at_end()) {
        throw RecordV3Error(RecordV3ErrorCode::TrailingBytes, "trailing bytes after tuple");
    }

    return ModuleLinkReceiptAccess::seal_parsed(version, stored_id, std::move(data),
                                                minimum_guarantee);
}

ProgramChildRelationHead read_verified_child_relation_head_entry(const SegmentEntry& entry,
                                                                 const FormatEntry&  fmt,
                                                                 std::string         rebuilt) {
    if (fmt.format != kChildRelationHeadFormat) {
        throw std::invalid_argument("Stored ProgramChildRelationHead has unknown format");
    }
    if (entry.storage_schema_version != ProgramChildRelationHead::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored ProgramChildRelationHead schema version is unsupported");
    }
    const auto version = static_cast<std::uint32_t>(entry.storage_schema_version);
    const FieldTable* table = find_table(fmt.code, version);
    if (table == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownTable,
                            "no field table for format_code and storage_schema_version");
    }
    if (!entry.own_id.has_value()) {
        throw RecordV3Error(RecordV3ErrorCode::BadOwnId,
                            "table has SelfId field, but entry has no own_id");
    }
    const std::string stored_id = own_id_text(*entry.own_id);

    CborReader reader(entry.tuple);
    const std::uint64_t tuple_len = reader.read_array();
    if (tuple_len != declared_tuple_slot_count(*table)) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "tuple length differs from declared field count");
    }

    ProgramChildRelationHeadData data;
    data.owner_scope      = read_text_slot(reader);
    data.parent_run_id    = read_text_slot(reader);
    data.epoch            = read_u64_slot(reader);
    data.count            = read_u64_slot(reader);
    data.open_count       = read_u64_slot(reader);
    data.committed_budget = read_run_budget_slot(reader);
    data.closed           = read_bool_slot(reader);
    data.closed_by        = read_text_slot(reader);

    if (!reader.at_end()) {
        throw RecordV3Error(RecordV3ErrorCode::TrailingBytes, "trailing bytes after tuple");
    }

    return ChildRelationHeadAccess::seal_parsed(version, std::move(data), stored_id,
                                                std::move(rebuilt));
}

ProgramRunLineage read_verified_run_lineage_entry(const SegmentEntry& entry,
                                                  const FormatEntry&  fmt,
                                                  std::string         rebuilt) {
    if (fmt.format != kRunLineageFormat) {
        throw std::invalid_argument("Stored Program run lineage has unknown format");
    }
    if (entry.storage_schema_version != ProgramRunLineage::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored Program run lineage schema is unsupported");
    }
    const auto version = static_cast<std::uint32_t>(entry.storage_schema_version);
    const FieldTable* table = find_table(fmt.code, version);
    if (table == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownTable,
                            "no field table for format_code and storage_schema_version");
    }
    if (!entry.own_id.has_value()) {
        throw RecordV3Error(RecordV3ErrorCode::BadOwnId,
                            "table has SelfId field, but entry has no own_id");
    }
    const std::string stored_id = own_id_text(*entry.own_id);

    CborReader reader(entry.tuple);
    const std::uint64_t tuple_len = reader.read_array();
    if (tuple_len != declared_tuple_slot_count(*table)) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "tuple length differs from declared field count");
    }

    ProgramRunLineageData data;
    data.owner_scope                 = read_text_slot(reader);
    data.lineage_id                  = read_digest_slot(reader);
    data.root_run_id                 = read_text_slot(reader);
    data.active_generation           = read_u64_slot(reader);
    data.active_generation_id        = read_digest_slot(reader);
    data.active_run_record_id        = read_digest_slot(reader);
    data.active_journal_head         = read_digest_slot(reader);
    data.remaining_budget            = read_run_budget_slot(reader);
    data.inflight_reservation        = read_run_budget_slot(reader);
    data.predecessor_head_id         =
        read_optional_digest_slot(reader, require_declared_field(*table, "predecessor_head_id"));
    data.created_at_ms               = read_i64_slot(reader);
    data.updated_at_ms               = read_i64_slot(reader);
    data.committed_descendant_budget = read_run_budget_slot(reader);

    if (!reader.at_end()) {
        throw RecordV3Error(RecordV3ErrorCode::TrailingBytes, "trailing bytes after tuple");
    }

    return RunLineageAccess::seal_parsed(version, std::move(data), stored_id, std::move(rebuilt));
}

ProgramRunGeneration read_verified_run_generation_entry(
    const SegmentEntry&                      entry,
    const FormatEntry&                       fmt,
    const RecordLimits&                      limits,
    const record_v3::JsonBlobDecodeContext&  blob_ctx,
    std::string                              rebuilt) {
    if (fmt.format != kRunGenerationFormat) {
        throw std::invalid_argument("Stored Program run generation has unknown format");
    }
    if (entry.storage_schema_version < ProgramRunGeneration::MIN_STORAGE_SCHEMA_VERSION ||
        entry.storage_schema_version > ProgramRunGeneration::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored Program run generation schema is unsupported");
    }
    const auto version = static_cast<std::uint32_t>(entry.storage_schema_version);
    const FieldTable* table = find_table(fmt.code, version);
    if (table == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownTable,
                            "no field table for format_code and storage_schema_version");
    }
    if (!entry.own_id.has_value()) {
        throw RecordV3Error(RecordV3ErrorCode::BadOwnId,
                            "table has SelfId field, but entry has no own_id");
    }
    const std::string stored_id = own_id_text(*entry.own_id);

    CborReader reader(entry.tuple);
    const std::uint64_t tuple_len = reader.read_array();
    if (tuple_len != declared_tuple_slot_count(*table)) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "tuple length differs from declared field count");
    }

    ProgramRunGenerationData data;
    data.owner_scope               = read_text_slot(reader);
    data.lineage_id                = read_digest_slot(reader);
    data.generation                = read_u64_slot(reader);
    data.run_id                    = read_text_slot(reader);
    data.program_version_id        = read_digest_slot(reader);
    data.bundle_id                 = read_digest_slot(reader);
    data.initial_run_record_id     = read_digest_slot(reader);
    data.initial_journal_head      = read_digest_slot(reader);
    data.predecessor_generation_id =
        read_optional_digest_slot(reader, require_declared_field(*table, "predecessor_generation_id"));
    data.created_at_ms             = read_i64_slot(reader);
    data.child_depth               = read_u32_slot(reader);
    if (version >= 2) {
        if (const auto raw = read_optional_json_slot(
                reader, require_declared_field(*table, "replacement_receipt"), limits, blob_ctx)) {
            data.replacement_receipt = ReplacementReceiptAccess::parse_json(*raw);
        }
    }
    if (version >= 3) {
        if (const auto raw = read_optional_json_slot(
                reader, require_declared_field(*table, "graph_migration_receipt"), limits, blob_ctx)) {
            data.graph_migration_receipt = GraphMigrationAccess::parse_receipt_json(*raw);
        }
    }
    if (version >= 4) {
        if (const auto raw = read_optional_json_slot(
                reader, require_declared_field(*table, "runtime_state_transfer_receipt"), limits, blob_ctx)) {
            data.runtime_state_transfer_receipt =
                RuntimeStateTransferReceiptAccess::parse_json(*raw);
        }
    }

    if (!reader.at_end()) {
        throw RecordV3Error(RecordV3ErrorCode::TrailingBytes, "trailing bytes after tuple");
    }

    return RunGenerationAccess::seal_parsed(version, std::move(data), stored_id,
                                            std::move(rebuilt));
}

ProgramEvent read_verified_event_entry(const SegmentEntry&                      entry,
                                       const FormatEntry&                       fmt,
                                       const RecordLimits&                      limits,
                                       const record_v3::JsonBlobDecodeContext&  blob_ctx) {
    if (fmt.format != kEventFormat) {
        throw std::invalid_argument("Stored ProgramEvent format invalid");
    }
    if (entry.storage_schema_version != ProgramEvent::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored ProgramEvent schema unsupported");
    }
    const auto version = static_cast<std::uint32_t>(entry.storage_schema_version);
    const FieldTable* table = find_table(fmt.code, version);
    if (table == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownTable,
                            "no field table for format_code and storage_schema_version");
    }
    if (!entry.own_id.has_value()) {
        throw RecordV3Error(RecordV3ErrorCode::BadOwnId,
                            "table has SelfId field, but entry has no own_id");
    }

    CborReader reader(entry.tuple);
    const std::uint64_t tuple_len = reader.read_array();
    if (tuple_len != declared_tuple_slot_count(*table)) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "tuple length differs from declared field count");
    }

    ProgramEvent event;
    event.id                 = own_id_text(*entry.own_id);
    event.sequence           = read_u64_slot(reader);
    event.timestamp_ms       = read_i64_slot(reader);
    event.run_id             = read_text_slot(reader);
    event.program_version_id = read_digest_slot(reader);
    event.bundle_id          = read_digest_slot(reader);
    event.operation_id       = read_text_slot(reader);
    event.core_generation_id = read_digest_slot(reader);
    event.core_run_id        = read_text_slot(reader);
    event.trace_id           = read_text_slot(reader);
    event.attempt            = read_u64_slot(reader);
    const std::string raw_kind = read_text_slot(reader);
    const json raw_payload     = read_json_slot(reader, limits, blob_ctx);

    if (!reader.at_end()) {
        throw RecordV3Error(RecordV3ErrorCode::TrailingBytes, "trailing bytes after tuple");
    }

    return ProgramEventAccess::seal_parsed(version, std::move(event), raw_kind, raw_payload);
}

RunInvocation read_verified_run_invocation_entry(const SegmentEntry&                      entry,
                                                 const FormatEntry&                       fmt,
                                                 const RecordLimits&                      limits,
                                                 const record_v3::JsonBlobDecodeContext&  blob_ctx) {
    if (fmt.format != kRunInvocationFormat ||
        entry.storage_schema_version != RunInvocation::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument(
            "Invalid stored RunInvocation JSON: Unsupported RunInvocation format or schema version");
    }
    const auto version = static_cast<std::uint32_t>(entry.storage_schema_version);
    const FieldTable* table = find_table(fmt.code, version);
    if (table == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownTable,
                            "no field table for format_code and storage_schema_version");
    }
    if (!entry.own_id.has_value()) {
        throw RecordV3Error(RecordV3ErrorCode::BadOwnId,
                            "table has SelfId field, but entry has no own_id");
    }
    const std::string stored_id = own_id_text(*entry.own_id);

    CborReader reader(entry.tuple);
    const std::uint64_t tuple_len = reader.read_array();
    if (tuple_len != declared_tuple_slot_count(*table)) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "tuple length differs from declared field count");
    }

    RunInvocation invocation;
    invocation.protocol_revision            = read_u32_slot(reader);
    invocation.owner_scope                  = read_text_slot(reader);
    invocation.agent_id                     = read_text_slot(reader);
    invocation.program_version_id           = read_text_slot(reader);
    invocation.run_id                       = read_text_slot(reader);
    invocation.parent_run_id                =
        read_empty_means_none_text_slot(reader, require_declared_field(*table, "parent_run_id"));
    invocation.budget                       = read_run_budget_slot(reader);
    invocation.input                        = read_json_slot(reader, limits, blob_ctx);
    invocation.message_sequence             = read_u64_slot(reader);
    invocation.idempotency_key              = read_text_slot(reader);
    invocation.correlation_id               = read_text_slot(reader);
    invocation.artifact =
        read_optional_invocation_artifact_slot(reader, require_declared_field(*table, "artifact"));
    const std::optional<json> raw_activation =
        read_optional_json_slot(reader, require_declared_field(*table, "selected_activation"), limits, blob_ctx);

    if (!reader.at_end()) {
        throw RecordV3Error(RecordV3ErrorCode::TrailingBytes, "trailing bytes after tuple");
    }

    return RunInvocationAccess::seal_parsed(version, std::move(invocation), raw_activation,
                                            stored_id);
}

ProgramResult read_verified_result_entry(const SegmentEntry&                      entry,
                                         const FormatEntry&                       fmt,
                                         const RecordLimits&                      limits,
                                         const record_v3::JsonBlobDecodeContext&  blob_ctx,
                                         std::string                              rebuilt) {
    if (fmt.format != kResultFormat) {
        throw std::invalid_argument("Stored ProgramResult has unknown format");
    }
    if (entry.storage_schema_version != ProgramResult::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored ProgramResult schema version is unsupported");
    }
    const auto version = static_cast<std::uint32_t>(entry.storage_schema_version);
    const FieldTable* table = find_table(fmt.code, version);
    if (table == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownTable,
                            "no field table for format_code and storage_schema_version");
    }
    if (!entry.own_id.has_value()) {
        throw RecordV3Error(RecordV3ErrorCode::BadOwnId,
                            "table has SelfId field, but entry has no own_id");
    }

    CborReader reader(entry.tuple);
    const std::uint64_t tuple_len = reader.read_array();
    if (tuple_len != declared_tuple_slot_count(*table)) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "tuple length differs from declared field count");
    }

    ParsedResultFields fields;
    fields.storage_schema_version   = version;
    fields.stored_id                = own_id_text(*entry.own_id);
    fields.raw_status               = read_text_slot(reader);
    fields.data.run_id              = read_text_slot(reader);
    fields.data.program_version_id  = read_digest_slot(reader);
    fields.data.bundle_id           = read_digest_slot(reader);
    fields.data.operation_id        = read_text_slot(reader);
    fields.data.attempt             = read_u64_slot(reader);
    fields.data.output              = read_json_slot(reader, limits, blob_ctx);
    fields.data.usage               = read_result_usage_slot(reader);
    fields.data.remaining_budget    = read_run_budget_slot(reader);
    fields.data.checkpoint =
        read_optional_checkpoint_identity_slot(reader, require_declared_field(*table, "checkpoint"));
    fields.raw_interrupt =
        read_optional_json_slot(reader, require_declared_field(*table, "interrupt"), limits, blob_ctx);
    fields.data.failure = read_optional_result_failure_slot(
        reader, require_declared_field(*table, "failure"), limits, blob_ctx);
    fields.data.execution_trace = read_text_list_slot(reader);
    fields.raw_authority        = read_optional_provider_budget_authority_slot(
        reader, require_declared_field(*table, "provider_budget_authority"), limits, blob_ctx);
    fields.raw_monetary_records =
        read_optional_json_slot(reader, require_declared_field(*table, "monetary_records"), limits, blob_ctx);

    if (!reader.at_end()) {
        throw RecordV3Error(RecordV3ErrorCode::TrailingBytes, "trailing bytes after tuple");
    }

    return ProgramResultAccess::seal_parsed(std::move(fields), std::move(rebuilt));
}

ProgramJavaScriptCommandJournalEntry read_verified_command_journal_entry(
    const SegmentEntry&                      entry,
    const FormatEntry&                       fmt,
    const RecordLimits&                      limits,
    const record_v3::JsonBlobDecodeContext&  blob_ctx,
    std::string                              rebuilt) {
    if (fmt.format != kCommandJournalEntryFormat) {
        throw std::invalid_argument("Stored JavaScript command journal entry has unknown format");
    }
    if (entry.storage_schema_version <
            ProgramJavaScriptCommandJournalEntry::MIN_STORAGE_SCHEMA_VERSION ||
        entry.storage_schema_version >
            ProgramJavaScriptCommandJournalEntry::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored JavaScript command journal schema unsupported");
    }
    const auto version = static_cast<std::uint32_t>(entry.storage_schema_version);
    const FieldTable* table = find_table(fmt.code, version);
    if (table == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownTable,
                            "no field table for format_code and storage_schema_version");
    }
    if (!entry.own_id.has_value()) {
        throw RecordV3Error(RecordV3ErrorCode::BadOwnId,
                            "table has SelfId field, but entry has no own_id");
    }
    const std::string stored_id = own_id_text(*entry.own_id);
#if defined(NEOGRAPH_PROGRAM_TESTING)
    note_typed_command_entry_build(stored_id);
#endif

    CborReader reader(entry.tuple);
    const std::uint64_t tuple_len = reader.read_array();
    if (tuple_len != declared_tuple_slot_count(*table)) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "tuple length differs from declared field count");
    }

    ProgramJavaScriptCommandJournalEntryData data;
    data.sequence        = read_u64_slot(reader);
    data.bundle_id       = read_digest_slot(reader);
    data.command_ordinal = read_u64_slot(reader);
    data.command         = read_javascript_command_slot(reader, limits, blob_ctx);
    data.effect_identity =
        read_optional_digest_slot(reader, require_declared_field(*table, "effect_identity"));
    data.terminal_result =
        read_optional_json_slot(reader, require_declared_field(*table, "terminal_result"), limits, blob_ctx);
    if (version == 2) {
        data.settled_members = read_json_slot(reader, limits, blob_ctx);
    } else if (version == 3) {
        data.settled_members  = read_optional_json_slot(
            reader, require_declared_field(*table, "settled_members"), limits, blob_ctx);
        data.await_started_at = read_json_slot(reader, limits, blob_ctx);
    }

    if (!reader.at_end()) {
        throw RecordV3Error(RecordV3ErrorCode::TrailingBytes, "trailing bytes after tuple");
    }

    return CommandJournalEntryAccess::seal_parsed(version, std::move(data), true, stored_id,
                                                  std::move(rebuilt));
}

ProgramJournalRecord read_verified_journal_record_entry(const SegmentEntry& entry,
                                                        const FormatEntry&  fmt) {
    if (fmt.format != kJournalRecordFormat) {
        throw std::invalid_argument("Stored ProgramJournalRecord has unknown format");
    }
    if (entry.storage_schema_version < ProgramJournalRecord::MIN_STORAGE_SCHEMA_VERSION ||
        entry.storage_schema_version > ProgramJournalRecord::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored ProgramJournalRecord schema version is unsupported");
    }
    const auto version = static_cast<std::uint32_t>(entry.storage_schema_version);
    const FieldTable* table = find_table(fmt.code, version);
    if (table == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownTable,
                            "no field table for format_code and storage_schema_version");
    }
    if (!entry.own_id.has_value()) {
        throw RecordV3Error(RecordV3ErrorCode::BadOwnId,
                            "table has SelfId field, but entry has no own_id");
    }
    const std::string stored_id = own_id_text(*entry.own_id);

    CborReader reader(entry.tuple);
    const std::uint64_t tuple_len = reader.read_array();
    if (tuple_len != declared_tuple_slot_count(*table)) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "tuple length differs from declared field count");
    }

    ProgramJournalRecord record;
    record.previous_id          =
        read_empty_means_none_link_slot(reader, require_declared_field(*table, "previous_id"));
    record.run_id               = read_text_slot(reader);
    record.program_version_id   = read_digest_slot(reader);
    record.bundle_id            = read_digest_slot(reader);
    record.sequence             = read_u64_slot(reader);
    record.continuation         = read_journal_continuation_slot(reader, version);
    record.remaining_budget     = read_run_budget_slot(reader);
    record.inflight_reservation = read_run_budget_slot(reader);
    record.core_checkpoint =
        read_optional_checkpoint_identity_slot(reader, require_declared_field(*table, "core_checkpoint"));
    record.timestamp_ms         = read_i64_slot(reader);

    if (!reader.at_end()) {
        throw RecordV3Error(RecordV3ErrorCode::TrailingBytes, "trailing bytes after tuple");
    }

    return ProgramJournalRecordAccess::seal_parsed(version, std::move(record), stored_id);
}

ProgramChildRelation read_verified_child_relation_entry(TransactionDecoder& decoder,
                                                        std::size_t         segment,
                                                        std::size_t         index,
                                                        std::string         rebuilt) {
    const SegmentEntry& entry = decoder.entry(segment, index);
    const FormatEntry* fmt = find_entry_format(entry);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    if (fmt->format != kChildRelationFormat) {
        throw std::invalid_argument("Stored ProgramChildRelation has unknown format");
    }
    if (entry.storage_schema_version < ProgramChildRelation::MIN_STORAGE_SCHEMA_VERSION ||
        entry.storage_schema_version > ProgramChildRelation::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored ProgramChildRelation schema version is unsupported");
    }
    const auto version = static_cast<std::uint32_t>(entry.storage_schema_version);
    const FieldTable* table = find_table(fmt->code, version);
    if (table == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownTable,
                            "no field table for format_code and storage_schema_version");
    }
    if (!entry.own_id.has_value()) {
        throw RecordV3Error(RecordV3ErrorCode::BadOwnId,
                            "table has SelfId field, but entry has no own_id");
    }
    const std::string stored_id = own_id_text(*entry.own_id);

    CborReader reader(entry.tuple);
    const std::uint64_t tuple_len = reader.read_array();
    if (tuple_len != declared_tuple_slot_count(*table)) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "tuple length differs from declared field count");
    }

    ProgramChildRelationData data;
    data.owner_scope   = read_text_slot(reader);
    data.parent_run_id = read_text_slot(reader);
    data.ordinal       = read_u64_slot(reader);
    data.row_version   = read_u64_slot(reader);
    data.child         = read_child_record_slot(reader, decoder, decoder.limits(), segment, index, 3, table->rule);

    if (!reader.at_end()) {
        throw RecordV3Error(RecordV3ErrorCode::TrailingBytes, "trailing bytes after tuple");
    }

    return ChildRelationAccess::seal_parsed(version, std::move(data), stored_id,
                                            std::move(rebuilt));
}

ProgramRunRecord read_verified_run_record_entry(TransactionDecoder& decoder,
                                                std::size_t         segment,
                                                std::size_t         index,
                                                std::string         rebuilt) {
    const SegmentEntry& entry = decoder.entry(segment, index);
    const FormatEntry* fmt = find_entry_format(entry);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    if (fmt->format != kRunRecordFormat) {
        throw std::invalid_argument("Stored ProgramRunRecord has unknown format");
    }
    if (entry.storage_schema_version < ProgramRunRecord::MIN_STORAGE_SCHEMA_VERSION ||
        entry.storage_schema_version > ProgramRunRecord::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored ProgramRunRecord schema version is unsupported");
    }
    const auto version = static_cast<std::uint32_t>(entry.storage_schema_version);
    const FieldTable* table = find_table(fmt->code, version);
    if (table == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownTable,
                            "no field table for format_code and storage_schema_version");
    }
    if (!entry.own_id.has_value()) {
        throw RecordV3Error(RecordV3ErrorCode::BadOwnId,
                            "table has SelfId field, but entry has no own_id");
    }
    const std::string stored_id = own_id_text(*entry.own_id);

    const RecordLimits limits = decoder.limits();
    CborReader reader(entry.tuple);
    const std::uint64_t tuple_len = reader.read_array();
    if (tuple_len != declared_tuple_slot_count(*table)) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "tuple length differs from declared field count");
    }

    ProgramRunRecordData data;
    data.owner_scope         = read_text_slot(reader);
    data.run_id              = read_text_slot(reader);
    data.program_version_id  = read_digest_slot(reader);
    data.bundle_id           = read_digest_slot(reader);
    data.binding_fingerprint = read_digest_slot(reader);
    {
        const FieldDecl* invocation_field = find_declared_field(*table, "invocation");
        if (invocation_field == nullptr) {
            throw RecordV3Error(RecordV3ErrorCode::TypeMismatch,
                                "run record declares no invocation field");
        }
        const ResolvedReference target =
            decoder.resolve_reference(reader, segment, index, type_of(*invocation_field));
        data.invocation = invocation_of_target(decoder, target);
    }
    data.child_depth = read_u32_slot(reader);
    data.continuation = read_run_continuation_slot(
        reader, require_declared_field(*table, "continuation"), table->rule);
    data.remaining_budget = read_run_budget_slot(reader);
    data.exact_checkpoint = read_optional_run_checkpoint_slot(
        reader, require_declared_field(*table, "exact_checkpoint"));
    if (const FieldDecl* content_field = find_declared_field(*table, "exact_checkpoint_content_id")) {
        data.exact_checkpoint_content_id = read_optional_digest_slot(reader, *content_field);
    }
    const auto blob_ctx = decoder.blob_decode_context(segment);
    if (const auto raw = read_optional_json_slot(
            reader, require_declared_field(*table, "pending_input"), limits, blob_ctx)) {
        data.pending_input = ProgramPendingAccess::parse_input_json(*raw);
    }
    if (const auto raw = read_optional_json_slot(
            reader, require_declared_field(*table, "pending_effect"), limits, blob_ctx)) {
        data.pending_effect = ProgramPendingAccess::parse_effect_json(*raw);
    }
    {
        const FieldDecl& terminal_field = require_declared_field(*table, "terminal_result");
        if (!slot_is_none(reader, terminal_field)) {
            const ResolvedReference target =
                decoder.resolve_reference(reader, segment, index, type_of(terminal_field));
            data.terminal_result = result_of_target(decoder, target);
        }
    }
    if (const auto raw = read_optional_json_slot(
            reader, require_declared_field(*table, "fork_receipt"), limits, blob_ctx)) {
        data.fork_receipt = ForkCompatibilityAccess::parse_json(*raw);
    }
    data.fork_source_run_id =
        read_optional_text_slot(reader, require_declared_field(*table, "fork_source_run_id"));
    data.fork_source_program_version_id = read_optional_digest_slot(
        reader, require_declared_field(*table, "fork_source_program_version_id"));
    data.fork_source_checkpoint_id =
        read_optional_text_slot(reader, require_declared_field(*table, "fork_source_checkpoint_id"));
    data.recorded_binding_set_fingerprint = read_optional_digest_slot(
        reader, require_declared_field(*table, "recorded_binding_set_fingerprint"));
    data.journal_head                     = read_digest_slot(reader);
    data.event_sequence                   = read_u64_slot(reader);
    data.effect_sequence                  = read_u64_slot(reader);
    data.created_at_ms                    = read_i64_slot(reader);
    data.updated_at_ms                    = read_i64_slot(reader);
    std::vector<ProgramChildRecord> legacy_children;
    if (!slot_is_none(reader, require_declared_field(*table, "children"))) {
        legacy_children = read_run_record_children_slot(reader, decoder, limits, segment, index, table->rule);
    }
    if (const FieldDecl* logical_field = find_declared_field(*table, "logical_run_id")) {
        if (!slot_is_none(reader, *logical_field)) {
            data.logical_run_id = read_text_slot(reader);
        }
    }
    if (const FieldDecl* resume_field = find_declared_field(*table, "attempt_resume")) {
        data.attempt_resume = read_optional_attempt_resume_slot(reader, *resume_field, limits, blob_ctx);
    }
    if (const FieldDecl* settled_field = find_declared_field(*table, "settled_branches")) {
        if (!slot_is_none(reader, *settled_field)) {
            data.settled_branches = read_json_slot(reader, limits, blob_ctx);
        }
    }

    if (!reader.at_end()) {
        throw RecordV3Error(RecordV3ErrorCode::TrailingBytes, "trailing bytes after tuple");
    }

    return RunRecordAccess::seal_parsed(version, std::move(data), std::move(legacy_children),
                                        stored_id, std::move(rebuilt));
}

json require_json_member(const json& value, std::string_view name) {
    const std::string key(name);
    if (!value.contains(key)) {
        throw std::invalid_argument("Program transition requires field '" + key + "'");
    }
    return value.at(key);
}

ProgramContextPublication read_context_publication_json(const json& encoded_context) {
    if (!encoded_context.is_object()) {
        throw std::invalid_argument("Program context publication must be object or null");
    }
    reject_unknown_fields(encoded_context, "Stored Program context publication",
                          {"epoch", "artifacts", "assembly_receipt"});
    const json encoded_epoch = require_json_member(encoded_context, "epoch");
    const ContextEpoch epoch =
        ::neograph::detail::ContextEpochAccess::parse_json(encoded_epoch);
    const json encoded_artifacts = require_json_member(encoded_context, "artifacts");
    if (!encoded_artifacts.is_array()) {
        throw std::invalid_argument("Program context artifacts must be array");
    }
    std::vector<ContextArtifact> artifacts;
    artifacts.reserve(encoded_artifacts.size());
    for (const json artifact : encoded_artifacts) {
        artifacts.push_back(::neograph::detail::ContextArtifactAccess::parse_json(artifact));
    }
    const json encoded_receipt = require_json_member(encoded_context, "assembly_receipt");
    auto       receipt         = ::neograph::detail::ContextAssemblyReceiptAccess::parse_json(
        encoded_receipt, epoch, artifacts);
    return ProgramContextPublication{epoch, std::move(artifacts), std::move(receipt)};
}

ProgramRecordedReplaySource read_recorded_replay_source_slot(CborReader& reader) {
    const StructDecl*   decl  = find_struct("RecordedReplaySource");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "RecordedReplaySource length differs from declared field count");
    }
    ProgramRecordedReplaySource source;
    source.run_id          = read_text_slot(reader);
    source.run_record_id   = read_digest_slot(reader);
    source.journal_head    = read_digest_slot(reader);
    source.lineage_head_id = read_digest_slot(reader);
    return source;
}

ProgramChildRelationSpawn read_relation_spawn_slot(CborReader&         reader,
                                                   TransactionDecoder& decoder,
                                                   std::size_t         segment,
                                                   std::size_t         index) {
    const StructDecl*   decl  = find_struct("RelationSpawn");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "RelationSpawn length differs from declared field count");
    }
    ProgramChildRelationSpawn spawn;
    spawn.parent_run_id = read_text_slot(reader);
    spawn.parent_fence  = read_u64_slot(reader);
    spawn.child = read_child_record_slot(reader, decoder, decoder.limits(), segment, index, 5, HashRule::Text);
    ::neograph::program::detail::validate_program_child_shape(spawn.child);
    return spawn;
}

ProgramChildRelationCompletion read_relation_completion_slot(CborReader&         reader,
                                                             TransactionDecoder& decoder,
                                                             std::size_t         segment,
                                                             std::size_t         index) {
    const StructDecl*   decl  = find_struct("RelationCompletion");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "RelationCompletion length differs from declared field count");
    }
    ProgramChildRelationCompletion completion;
    completion.parent_run_id = read_text_slot(reader);
    completion.child_fence   = read_u64_slot(reader);
    completion.child =
        read_child_record_slot(reader, decoder, decoder.limits(), segment, index, 5, HashRule::Text);
    completion.expected_row_version =
        read_optional_u64_slot(reader, member_of(*decl, "expected_row_version"));
    ::neograph::program::detail::validate_program_child_shape(completion.child);
    return completion;
}

ProgramChildRelationPart read_relation_part_slot(CborReader&         reader,
                                                 TransactionDecoder& decoder,
                                                 std::size_t         segment,
                                                 std::size_t         index) {
    const StructDecl*   decl  = find_struct("RelationPart");
    const std::uint64_t count = reader.read_array();
    if (decl == nullptr || count != fields_of(*decl).size()) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "RelationPart length differs from declared field count");
    }
    ProgramChildRelationPart part;
    part.expected_epoch = read_optional_u64_slot(reader, member_of(*decl, "expected_epoch"));
    if (!slot_is_none(reader, member_of(*decl, "spawn"))) {
        part.spawn = read_relation_spawn_slot(reader, decoder, segment, index);
    }
    if (!slot_is_none(reader, member_of(*decl, "completion"))) {
        part.completion = read_relation_completion_slot(reader, decoder, segment, index);
    }
    return part;
}

ProgramTransitionPublication read_verified_transition_publication_entry(
    TransactionDecoder& decoder,
    std::size_t         segment,
    std::size_t         index,
    CommandEntryMemo*   memo) {
    const SegmentEntry& entry = decoder.entry(segment, index);
    const FormatEntry*  fmt = find_entry_format(entry);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    if (fmt->format != kTransitionPublicationFormat) {
        throw std::invalid_argument("Stored Program publication has unknown format");
    }
    if (entry.storage_schema_version < ProgramTransitionPublication::MIN_STORAGE_SCHEMA_VERSION ||
        entry.storage_schema_version > ProgramTransitionPublication::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored Program publication schema unsupported");
    }
    const auto version = static_cast<std::uint32_t>(entry.storage_schema_version);
    const FieldTable* table = find_table(fmt->code, version);
    if (table == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownTable,
                            "no field table for format_code and storage_schema_version");
    }

    const RecordLimits limits = decoder.limits();
    CborReader         reader(entry.tuple);
    const std::uint64_t tuple_len = reader.read_array();
    if (tuple_len != declared_tuple_slot_count(*table)) {
        throw RecordV3Error(RecordV3ErrorCode::TupleLengthMismatch,
                            "tuple length differs from declared field count");
    }

    const auto read_reference = [&](const TypeNode& type) {
        const ResolvedReference target = decoder.resolve_reference(reader, segment, index, type);
        if (!target.in_transaction) {
            throw RecordV3Error(RecordV3ErrorCode::BadReference,
                                "embedded record target is not present in the transaction");
        }
        return target;
    };

    const ResolvedReference run_target =
        read_reference(type_of(require_declared_field(*table, "run_record")));
    ProgramRunRecord run = decode_typed_run_record(decoder, run_target.segment, run_target.index);
    const ResolvedReference journal_target =
        read_reference(type_of(require_declared_field(*table, "journal_record")));
    ProgramJournalRecord journal =
        decode_typed_journal_record(decoder, journal_target.segment, journal_target.index);

    std::vector<ProgramEvent> events;
    {
        const TypeNode&     event_type = element_of(type_of(require_declared_field(*table, "events")));
        const std::uint64_t count      = reader.read_array();
        events.reserve(static_cast<std::size_t>(count));
        for (std::uint64_t i = 0; i < count; ++i) {
            const ResolvedReference target = read_reference(event_type);
            events.push_back(decode_typed_event(decoder, target.segment, target.index));
        }
    }

    const auto blob_ctx = decoder.blob_decode_context(segment);
    std::vector<ProgramEffectOutboxEntry> effects;
    {
        const std::uint64_t count = reader.read_array();
        effects.reserve(static_cast<std::size_t>(count));
        for (std::uint64_t i = 0; i < count; ++i) {
            effects.push_back(
                ProgramEffectOutboxEntryAccess::parse_json(read_json_slot(reader, limits, blob_ctx, 2)));
        }
    }

    std::vector<ProgramJavaScriptCommandJournalEntry> commands;
    {
        const TypeNode& command_type =
            element_of(type_of(require_declared_field(*table, "commands")));
        const std::uint64_t count = reader.read_array();
        commands.reserve(static_cast<std::size_t>(count));
        for (std::uint64_t i = 0; i < count; ++i) {
            const ResolvedReference target = read_reference(command_type);
            commands.push_back(
                decode_typed_command_journal_entry(decoder, target.segment, target.index, memo));
        }
    }

    // The members that may stand for none are read through `presence`, which checks the members that require a
    // sibling against the sibling once the tuple is read.
    SlotPresence presence(fields_of(*table));

    std::optional<MigrationPlan> migration_plan;
    if (!presence.is_none(reader, require_declared_field(*table, "migration_plan"))) {
        migration_plan = MigrationPlanAccess::parse_json(read_json_slot(reader, limits, blob_ctx));
    }

    std::optional<ProgramRunGeneration> run_generation;
    if (const FieldDecl* field = find_declared_field(*table, "run_generation")) {
        if (!presence.is_none(reader, *field)) {
            const ResolvedReference target = read_reference(type_of(*field));
            run_generation = decode_typed_run_generation(decoder, target.segment, target.index);
        }
    }

    std::optional<ProgramRunLineage> run_lineage;
    if (const FieldDecl* field = find_declared_field(*table, "run_lineage")) {
        if (!presence.is_none(reader, *field)) {
            const ResolvedReference target = read_reference(type_of(*field));
            run_lineage = decode_typed_run_lineage(decoder, target.segment, target.index);
        }
    }

    std::optional<ProgramRunLineage> fork_source_lineage;
    if (const FieldDecl* field = find_declared_field(*table, "fork_source_lineage")) {
        if (!presence.is_none(reader, *field)) {
            const ResolvedReference target = read_reference(type_of(*field));
            fork_source_lineage =
                decode_typed_run_lineage(decoder, target.segment, target.index);
        }
    }

    std::optional<ProgramContextPublication> context_publication;
    if (const FieldDecl* field = find_declared_field(*table, "context_publication")) {
        if (!presence.is_none(reader, *field)) {
            context_publication = read_context_publication_json(read_json_slot(reader, limits, blob_ctx));
        }
    }

    std::vector<HookOutboxEntry> hook_outbox_entries;
    if (find_declared_field(*table, "hook_outbox_entries") != nullptr) {
        const std::uint64_t count = reader.read_array();
        hook_outbox_entries.reserve(static_cast<std::size_t>(count));
        for (std::uint64_t i = 0; i < count; ++i) {
            hook_outbox_entries.push_back(::neograph::detail::HookOutboxEntryAccess::parse_json(
                read_json_slot(reader, limits, blob_ctx, 2)));
        }
    }

    ProgramTransitionPublication out{std::move(run),
                                     std::move(journal),
                                     std::move(events),
                                     std::move(effects),
                                     std::move(migration_plan),
                                     std::move(commands),
                                     std::move(run_generation),
                                     std::move(run_lineage),
                                     std::move(fork_source_lineage),
                                     std::move(context_publication),
                                     std::move(hook_outbox_entries)};

    if (const FieldDecl* field = find_declared_field(*table, "child_synthesis_records")) {
        if (!presence.is_none(reader, *field)) {
            const std::uint64_t count = reader.read_array();
            if (count != 1) {
                throw std::invalid_argument("Program synthesis publication requires one record");
            }
            out.child_synthesis_records.push_back(ProgramChildSynthesisRecordAccess::parse_json(
                read_json_slot(reader, limits, blob_ctx, 2)));
        }
    }

    if (const FieldDecl* field = find_declared_field(*table, "recorded_replay_source")) {
        if (!presence.is_none(reader, *field)) {
            out.recorded_replay_source = read_recorded_replay_source_slot(reader);
        }
    }

    if (const FieldDecl* field = find_declared_field(*table, "recorded_replay_source_lineage")) {
        if (!presence.is_none(reader, *field)) {
            const ResolvedReference target = read_reference(type_of(*field));
            out.recorded_replay_source_lineage =
                decode_typed_run_lineage(decoder, target.segment, target.index);
        }
    }

    if (const FieldDecl* field = find_declared_field(*table, "child_relations")) {
        if (!presence.is_none(reader, *field)) {
            out.child_relations = read_relation_part_slot(reader, decoder, segment, index);
        }
    }

    if (!reader.at_end()) {
        throw RecordV3Error(RecordV3ErrorCode::TrailingBytes, "trailing bytes after tuple");
    }
    presence.check();

    return TransitionPublicationAccess::seal_parsed(std::move(out));
}

}  // namespace

bool is_typed_format_code(std::uint32_t format_code) noexcept {
    const FormatEntry* fmt = find_format_code(format_code);
    if (fmt == nullptr) {
        return false;
    }
    const FormatEntry* module_link         = find_format(kModuleLinkReceiptFormat);
    const FormatEntry* child_relation_head = find_format(kChildRelationHeadFormat);
    const FormatEntry* run_lineage         = find_format(kRunLineageFormat);
    const FormatEntry* run_generation      = find_format(kRunGenerationFormat);
    const FormatEntry* event_fmt           = find_format(kEventFormat);
    const FormatEntry* run_invocation      = find_format(kRunInvocationFormat);
    const FormatEntry* result_fmt          = find_format(kResultFormat);
    const FormatEntry* command_journal     = find_format(kCommandJournalEntryFormat);
    const FormatEntry* journal_record      = find_format(kJournalRecordFormat);
    const FormatEntry* child_relation      = find_format(kChildRelationFormat);
    const FormatEntry* run_record          = find_format(kRunRecordFormat);
    const FormatEntry* publication         = find_format(kTransitionPublicationFormat);
    return (module_link != nullptr && fmt->code == module_link->code) ||
           (child_relation_head != nullptr && fmt->code == child_relation_head->code) ||
           (run_lineage != nullptr && fmt->code == run_lineage->code) ||
           (run_generation != nullptr && fmt->code == run_generation->code) ||
           (event_fmt != nullptr && fmt->code == event_fmt->code) ||
           (run_invocation != nullptr && fmt->code == run_invocation->code) ||
           (result_fmt != nullptr && fmt->code == result_fmt->code) ||
           (command_journal != nullptr && fmt->code == command_journal->code) ||
           (journal_record != nullptr && fmt->code == journal_record->code) ||
           (child_relation != nullptr && fmt->code == child_relation->code) ||
           (run_record != nullptr && fmt->code == run_record->code) ||
           (publication != nullptr && fmt->code == publication->code);
}

TypedRecord decode_typed(TransactionDecoder& decoder, std::size_t segment, std::size_t index) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    const std::string& rebuilt = decoder.rebuild_and_verify_ref(segment, index);
    const SegmentEntry& entry  = decoder.entry(segment, index);
    const FormatEntry* fmt = find_entry_format(entry);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    const FormatEntry& module_link = require_registered_format(kModuleLinkReceiptFormat);
    if (fmt->code == module_link.code) {
        return read_verified_module_link_entry(entry, *fmt);
    }
    const FormatEntry& child_relation_head = require_registered_format(kChildRelationHeadFormat);
    if (fmt->code == child_relation_head.code) {
        return read_verified_child_relation_head_entry(entry, *fmt, std::string(rebuilt));
    }
    const FormatEntry& run_lineage = require_registered_format(kRunLineageFormat);
    if (fmt->code == run_lineage.code) {
        return read_verified_run_lineage_entry(entry, *fmt, std::string(rebuilt));
    }
    const FormatEntry& run_generation = require_registered_format(kRunGenerationFormat);
    if (fmt->code == run_generation.code) {
        return read_verified_run_generation_entry(entry, *fmt, decoder.limits(),
                                                  decoder.blob_decode_context(segment), std::string(rebuilt));
    }
    const FormatEntry& event_fmt = require_registered_format(kEventFormat);
    if (fmt->code == event_fmt.code) {
        return read_verified_event_entry(entry, *fmt, decoder.limits(), decoder.blob_decode_context(segment));
    }
    const FormatEntry& run_invocation = require_registered_format(kRunInvocationFormat);
    if (fmt->code == run_invocation.code) {
        return read_verified_run_invocation_entry(entry, *fmt, decoder.limits(),
                                                  decoder.blob_decode_context(segment));
    }
    const FormatEntry& result_fmt = require_registered_format(kResultFormat);
    if (fmt->code == result_fmt.code) {
        return read_verified_result_entry(entry, *fmt, decoder.limits(), decoder.blob_decode_context(segment),
                                          std::string(rebuilt));
    }
    const FormatEntry& command_journal = require_registered_format(kCommandJournalEntryFormat);
    if (fmt->code == command_journal.code) {
        return read_verified_command_journal_entry(entry, *fmt, decoder.limits(),
                                                   decoder.blob_decode_context(segment), std::string(rebuilt));
    }
    const FormatEntry& journal_record = require_registered_format(kJournalRecordFormat);
    if (fmt->code == journal_record.code) {
        return read_verified_journal_record_entry(entry, *fmt);
    }
    const FormatEntry& child_relation = require_registered_format(kChildRelationFormat);
    if (fmt->code == child_relation.code) {
        return read_verified_child_relation_entry(decoder, segment, index, std::string(rebuilt));
    }
    const FormatEntry& run_record = require_registered_format(kRunRecordFormat);
    if (fmt->code == run_record.code) {
        return read_verified_run_record_entry(decoder, segment, index, std::string(rebuilt));
    }
    const FormatEntry& publication = require_registered_format(kTransitionPublicationFormat);
    if (fmt->code == publication.code) {
        return read_verified_transition_publication_entry(decoder, segment, index, nullptr);
    }
    if (entry.storage_schema_version > std::numeric_limits<std::uint32_t>::max()) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownTable, "storage_schema_version exceeds uint32");
    }
    return NotYetTyped{
        fmt->code,
        fmt->format,
        static_cast<std::uint32_t>(entry.storage_schema_version),
    };
}

ModuleLinkReceipt decode_typed_module_link(TransactionDecoder& decoder,
                                           std::size_t         segment,
                                           std::size_t         index) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    (void)decoder.rebuild_and_verify_ref(segment, index);
    const SegmentEntry& entry = decoder.entry(segment, index);
    const FormatEntry* fmt = find_entry_format(entry);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    return read_verified_module_link_entry(entry, *fmt);
}

ProgramChildRelationHead decode_typed_child_relation_head(TransactionDecoder& decoder,
                                                          std::size_t         segment,
                                                          std::size_t         index) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    std::string rebuilt       = decoder.rebuild_and_verify(segment, index);
    const SegmentEntry& entry = decoder.entry(segment, index);
    const FormatEntry* fmt = find_entry_format(entry);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    return read_verified_child_relation_head_entry(entry, *fmt, std::move(rebuilt));
}

ProgramRunLineage decode_typed_run_lineage(TransactionDecoder& decoder,
                                           std::size_t         segment,
                                           std::size_t         index) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    std::string rebuilt       = decoder.rebuild_and_verify(segment, index);
    const SegmentEntry& entry = decoder.entry(segment, index);
    const FormatEntry* fmt = find_entry_format(entry);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    return read_verified_run_lineage_entry(entry, *fmt, std::move(rebuilt));
}

ProgramRunGeneration decode_typed_run_generation(TransactionDecoder& decoder,
                                                 std::size_t         segment,
                                                 std::size_t         index) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    std::string rebuilt       = decoder.rebuild_and_verify(segment, index);
    const SegmentEntry& entry = decoder.entry(segment, index);
    const FormatEntry* fmt = find_entry_format(entry);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    return read_verified_run_generation_entry(entry, *fmt, decoder.limits(),
                                              decoder.blob_decode_context(segment), std::move(rebuilt));
}

ProgramEvent decode_typed_event(TransactionDecoder& decoder,
                                std::size_t         segment,
                                std::size_t         index) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    (void)decoder.rebuild_and_verify_ref(segment, index);
    const SegmentEntry& entry = decoder.entry(segment, index);
    const FormatEntry* fmt = find_entry_format(entry);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    return read_verified_event_entry(entry, *fmt, decoder.limits(), decoder.blob_decode_context(segment));
}

RunInvocation decode_typed_run_invocation(TransactionDecoder& decoder,
                                          std::size_t         segment,
                                          std::size_t         index) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    (void)decoder.rebuild_and_verify_ref(segment, index);
    const SegmentEntry& entry = decoder.entry(segment, index);
    const FormatEntry* fmt = find_entry_format(entry);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    return read_verified_run_invocation_entry(entry, *fmt, decoder.limits(), decoder.blob_decode_context(segment));
}

ProgramResult decode_typed_result(TransactionDecoder& decoder,
                                  std::size_t         segment,
                                  std::size_t         index) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    std::string rebuilt       = decoder.rebuild_and_verify(segment, index);
    const SegmentEntry& entry = decoder.entry(segment, index);
    const FormatEntry* fmt = find_entry_format(entry);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    return read_verified_result_entry(entry, *fmt, decoder.limits(), decoder.blob_decode_context(segment),
                                      std::move(rebuilt));
}

namespace {

#if defined(NEOGRAPH_PROGRAM_TESTING)
// Whether the calling thread holds a memo's lock, and how many held entries it released while it did.
thread_local bool          t_holds_memo_lock          = false;
thread_local std::uint64_t t_released_under_memo_lock = 0;

// Counts the release of the node it is a member of while the releasing thread holds a memo's lock.
struct MemoNodeRelease {
    MemoNodeRelease() = default;
    MemoNodeRelease(const MemoNodeRelease&) = delete;
    MemoNodeRelease& operator=(const MemoNodeRelease&) = delete;
    ~MemoNodeRelease() {
        if (t_holds_memo_lock) ++t_released_under_memo_lock;
    }
};
#endif

// The lock of one memo, held for the scope of the object.
class MemoLock {
public:
    explicit MemoLock(std::mutex& mutex) : lock_(mutex) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
        t_holds_memo_lock = true;
#endif
    }
    ~MemoLock() {
#if defined(NEOGRAPH_PROGRAM_TESTING)
        t_holds_memo_lock = false;
#endif
    }
    MemoLock(const MemoLock&)            = delete;
    MemoLock& operator=(const MemoLock&) = delete;

private:
    std::lock_guard<std::mutex> lock_;
};

}  // namespace

struct CommandEntryMemo::Impl {
    struct Key {
        std::array<std::uint8_t, 32> content{};
        std::size_t                  max_depth = 0;
        auto operator<=>(const Key&) const = default;
    };
    struct Node {
        Key                                  key;
        ProgramJavaScriptCommandJournalEntry value;
        std::size_t                          bytes = 0;
#if defined(NEOGRAPH_PROGRAM_TESTING)
        MemoNodeRelease release{};
#endif
    };
    using Order = std::list<Node>;

    explicit Impl(std::size_t budget_bytes) : budget(budget_bytes) {}

    const std::size_t                  budget;
    mutable std::mutex                 mutex;
    Order                              order;  // the most recently used first
    std::map<Key, Order::iterator>     by_key;
    std::size_t                        bytes = 0;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    std::uint64_t              hits    = 0;
    std::uint64_t              built   = 0;
    std::uint64_t              evicted = 0;
    std::atomic<std::uint64_t> digests{0};
#endif
};

struct CommandEntryMemoAccess {
    using Key  = CommandEntryMemo::Impl::Key;
    using Node = CommandEntryMemo::Impl::Node;

    static void add_u64(neograph::detail::Sha256Stream& hash, std::uint64_t value) {
        std::array<char, sizeof(std::uint64_t)> bytes{};
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            bytes[i] = static_cast<char>((value >> (8U * i)) & 0xFFU);
        }
        hash.update(std::string_view(bytes.data(), bytes.size()));
    }

    static void add_bytes(neograph::detail::Sha256Stream& hash, std::string_view bytes) {
        add_u64(hash, bytes.size());
        hash.update(bytes);
    }

    // Every byte the typed members are read from, each field preceded by its length, and the nesting bound beside.
    static Key key_of(CommandEntryMemo& memo, const SegmentEntry& entry, std::string_view rebuilt,
                      const RecordLimits& limits) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
        memo.impl_->digests.fetch_add(1, std::memory_order_relaxed);
#else
        (void)memo;
#endif
        // Every member of the two inputs, bound by name: a binding names exactly the members its type has
        // ([dcl.struct.bind]), so a member added to SegmentEntry or RecordLimits stops this from compiling until the key
        // takes it in.
        const auto& [format_code, storage_schema_version, own_id, tuple] = entry;
        const auto& [max_depth]                                          = limits;
        neograph::detail::Sha256Stream hash;
        add_u64(hash, format_code);
        add_u64(hash, storage_schema_version);
        add_u64(hash, own_id.has_value() ? 1U : 0U);
        add_bytes(hash, own_id.has_value() ? std::string_view(*own_id) : std::string_view());
        add_bytes(hash, tuple);
        add_bytes(hash, rebuilt);
        return Key{hash.finish(), max_depth};
    }

    // What every held entry is charged besides what its value keeps: its node in the order and its element in the map.
    static constexpr std::size_t kNodeBytes =
        sizeof(Node) + sizeof(std::pair<const Key, CommandEntryMemo::Impl::Order::iterator>);

    // The bytes a held value is charged: its node and what the value keeps.
    static std::size_t charge_of(const ProgramJavaScriptCommandJournalEntry& value) noexcept {
        return kNodeBytes + CommandJournalEntryAccess::held_bytes(value);
    }

    // Whether a value with a canonical text of `text_bytes` bytes exceeds the budget whatever else it keeps: it is charged
    // at least its node and the heap of its text (held_bytes counts that heap, which is at least string_heap_floor of
    // its length), so a value this refuses is one `keep` would refuse too.
    static bool exceeds_budget_alone(const CommandEntryMemo& memo, std::size_t text_bytes) noexcept {
        const std::size_t budget = memo.impl_->budget;
        return kNodeBytes > budget || string_heap_floor(text_bytes) > budget - kNodeBytes;
    }

    static std::optional<ProgramJavaScriptCommandJournalEntry> find(CommandEntryMemo& memo, const Key& key) {
        CommandEntryMemo::Impl& impl = *memo.impl_;
        const MemoLock          lock(impl.mutex);
        const auto              found = impl.by_key.find(key);
        if (found == impl.by_key.end()) return std::nullopt;
        impl.order.splice(impl.order.begin(), impl.order, found->second);
#if defined(NEOGRAPH_PROGRAM_TESTING)
        ++impl.hits;
#endif
        return found->second->value;
    }

    // Holds `value` under `key` as the most recently used, then lets the least recently used go until the memo is within
    // its budget. A value that alone exceeds the budget is not held. Keeping never fails the decode: whatever a step of
    // it throws, the entry is not held and the decode's value stands. The entries that leave are released after the
    // lock is let go, since releasing a value may free its documents.
    static void keep(CommandEntryMemo& memo, const Key& key, const ProgramJavaScriptCommandJournalEntry& value,
                     std::size_t charged) noexcept {
        CommandEntryMemo::Impl& impl = *memo.impl_;
        CommandEntryMemo::Impl::Order released;
        try {
            const MemoLock lock(impl.mutex);
#if defined(NEOGRAPH_PROGRAM_TESTING)
            ++impl.built;
#endif
            if (charged > impl.budget || impl.by_key.contains(key)) return;
            impl.order.emplace_front(key, value, charged);
            try {
                impl.by_key.emplace(key, impl.order.begin());
            } catch (...) {
                released.splice(released.begin(), impl.order, impl.order.begin());
                return;
            }
            impl.bytes += charged;
            while (impl.bytes > impl.budget) {
                const auto last = std::prev(impl.order.end());
                impl.bytes -= last->bytes;
                impl.by_key.erase(last->key);
                released.splice(released.begin(), impl.order, last);
#if defined(NEOGRAPH_PROGRAM_TESTING)
                ++impl.evicted;
#endif
            }
        } catch (...) {
        }
    }
};

CommandEntryMemo::CommandEntryMemo(std::size_t budget_bytes) : impl_(std::make_unique<Impl>(budget_bytes)) {}
CommandEntryMemo::~CommandEntryMemo() = default;

std::size_t CommandEntryMemo::budget_bytes() const noexcept { return impl_->budget; }

#if defined(NEOGRAPH_PROGRAM_TESTING)
CommandEntryMemo::Stats CommandEntryMemo::stats_for_testing() const {
    const MemoLock lock(impl_->mutex);
    return Stats{impl_->hits,  impl_->built, impl_->evicted, impl_->by_key.size(),
                 impl_->bytes, impl_->digests.load(std::memory_order_relaxed)};
}

std::uint64_t memo_entries_released_under_lock_for_testing() noexcept { return t_released_under_memo_lock; }

std::uint64_t typed_command_entry_builds_for_testing(std::string_view entry_id) {
    const std::lock_guard<std::mutex> lock(typed_command_builds_mutex());
    const auto&                       builds = typed_command_builds();
    const auto                        found  = builds.find(entry_id);
    return found == builds.end() ? 0 : found->second;
}

void reset_typed_command_entry_builds_for_testing() {
    const std::lock_guard<std::mutex> lock(typed_command_builds_mutex());
    typed_command_builds().clear();
}
#endif

ProgramJavaScriptCommandJournalEntry decode_typed_command_journal_entry(
    TransactionDecoder& decoder,
    std::size_t         segment,
    std::size_t         index) {
    return decode_typed_command_journal_entry(decoder, segment, index, nullptr);
}

ProgramJavaScriptCommandJournalEntry decode_typed_command_journal_entry(
    TransactionDecoder& decoder,
    std::size_t         segment,
    std::size_t         index,
    CommandEntryMemo*   memo) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    const std::string& rebuilt = decoder.rebuild_and_verify_ref(segment, index);
    const SegmentEntry& entry  = decoder.entry(segment, index);
    const FormatEntry* fmt = find_entry_format(entry);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    if (memo == nullptr || memo->budget_bytes() == 0) {
        return read_verified_command_journal_entry(entry, *fmt, decoder.limits(),
                                                   decoder.blob_decode_context(segment), std::string(rebuilt));
    }
    // A value the memo can never hold is decoded as without it, and costs no key.
    if (CommandEntryMemoAccess::exceeds_budget_alone(*memo, rebuilt.size())) {
        return read_verified_command_journal_entry(entry, *fmt, decoder.limits(),
                                                   decoder.blob_decode_context(segment), std::string(rebuilt));
    }
    // After the rebuild and the verification above, as without the memo: the key is the content they checked.
    const CommandEntryMemoAccess::Key key = CommandEntryMemoAccess::key_of(*memo, entry, rebuilt, decoder.limits());
    if (std::optional<ProgramJavaScriptCommandJournalEntry> held = CommandEntryMemoAccess::find(*memo, key)) {
        return std::move(*held);
    }
    ProgramJavaScriptCommandJournalEntry built =
        read_verified_command_journal_entry(entry, *fmt, decoder.limits(),
                                            decoder.blob_decode_context(segment), std::string(rebuilt));
    CommandEntryMemoAccess::keep(*memo, key, built, CommandEntryMemoAccess::charge_of(built));
    return built;
}

ProgramJournalRecord decode_typed_journal_record(TransactionDecoder& decoder,
                                                 std::size_t         segment,
                                                 std::size_t         index) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    (void)decoder.rebuild_and_verify_ref(segment, index);
    const SegmentEntry& entry = decoder.entry(segment, index);
    const FormatEntry* fmt = find_entry_format(entry);
    if (fmt == nullptr) {
        throw RecordV3Error(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    return read_verified_journal_record_entry(entry, *fmt);
}

ProgramChildRelation decode_typed_child_relation(TransactionDecoder& decoder,
                                                 std::size_t         segment,
                                                 std::size_t         index) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    std::string rebuilt       = decoder.rebuild_and_verify(segment, index);
    return read_verified_child_relation_entry(decoder, segment, index, std::move(rebuilt));
}

ProgramRunRecord decode_typed_run_record(TransactionDecoder& decoder,
                                         std::size_t         segment,
                                         std::size_t         index) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    std::string rebuilt       = decoder.rebuild_and_verify(segment, index);
    return read_verified_run_record_entry(decoder, segment, index, std::move(rebuilt));
}

ProgramTransitionPublication decode_typed_transition_publication(TransactionDecoder& decoder,
                                                                 std::size_t         segment,
                                                                 std::size_t         index) {
    return decode_typed_transition_publication(decoder, segment, index, nullptr);
}

ProgramTransitionPublication decode_typed_transition_publication(TransactionDecoder& decoder,
                                                                 std::size_t         segment,
                                                                 std::size_t         index,
                                                                 CommandEntryMemo*   memo) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    (void)decoder.rebuild_and_verify_ref(segment, index);
    return read_verified_transition_publication_entry(decoder, segment, index, memo);
}

}  // namespace neograph::program::detail::record_v3
