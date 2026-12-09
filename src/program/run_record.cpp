#include <neograph/program/run_record.h>
#include <neograph/program/child_relation.h>

#include "canonical_emit.h"
#include "canonical_json.h"
#include "../core/json_builder.h"
#include "../core/json_tree.h"
#include "child_record_shape.h"
#include "node_retry_budget.h"
#include "record_v3_schema.h"
#include "record_v3_typed.h"

#include <algorithm>
#include <limits>
#include <atomic>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>
namespace neograph::program {
namespace {
constexpr std::string_view FORMAT                    = "neograph-program-run-record";
// A stored child of a record below this version cannot carry a result generation.
constexpr std::uint32_t kSchemaChildGenerationProof = 4;

struct RunTableIdentity {
    std::uint32_t               schema_version = 0;
    detail::record_v3::HashRule rule           = detail::record_v3::HashRule::Text;
    std::string_view            preamble;
    std::string_view            domain;
};

RunTableIdentity resolve_run_table_identity(std::uint32_t schema_version) {
    const auto& schema = detail::record_v3::schema_data();
    const auto* fmt    = detail::record_v3::find_format(schema, FORMAT);
    if (fmt == nullptr || !fmt->own_id || fmt->preamble.empty()) {
        throw std::logic_error("ProgramRunRecord schema lacks own_id metadata");
    }
    const auto* table = detail::record_v3::find_table(schema, fmt->code, schema_version);
    if (table == nullptr) {
        throw std::invalid_argument("Stored ProgramRunRecord schema version is unsupported");
    }
    return {schema_version, table->rule, fmt->preamble, table->domain};
}

RunTableIdentity resolve_shallow_run_table_identity() {
    const auto& schema = detail::record_v3::schema_data();
    const auto* fmt    = detail::record_v3::find_format(schema, FORMAT);
    if (fmt == nullptr || !fmt->own_id || fmt->preamble.empty()) {
        throw std::logic_error("ProgramRunRecord schema lacks own_id metadata");
    }
    // The shallow table is the one of the version the class declares; a format with two shallow tables is refused, not
    // read by whichever comes first.
    const detail::record_v3::FieldTable* shallow = nullptr;
    for (const auto& table : schema.tables) {
        if (table.format_code == fmt->code && table.rule == detail::record_v3::HashRule::Shallow) {
            if (shallow != nullptr) {
                throw std::logic_error("ProgramRunRecord schema declares more than one shallow table");
            }
            shallow = &table;
        }
    }
    if (shallow == nullptr) {
        throw std::logic_error("ProgramRunRecord schema lacks a shallow table");
    }
    if (shallow->storage_schema_version != ProgramRunRecord::STORAGE_SCHEMA_VERSION) {
        throw std::logic_error("ProgramRunRecord shallow table is not the version the class declares");
    }
    return {shallow->storage_schema_version, shallow->rule, fmt->preamble, shallow->domain};
}
std::string                rs(const json& v, std::string_view key) {
    std::string k(key);
    if (!v.contains(k) || !v[k].is_string())
        throw std::invalid_argument("Program run record field '" + k + "' must be a string");
    return v[k].get<std::string>();
}
std::uint64_t ru(const json& v, std::string_view key) {
    std::string k(key);
    if (!v.contains(k) || !v[k].is_number_unsigned())
        throw std::invalid_argument("Program run record field '" + k + "' must be unsigned");
    return v[k].get<std::uint64_t>();
}
std::uint32_t r32(const json& v, std::string_view key) {
    auto n = ru(v, key);
    if (n > std::numeric_limits<std::uint32_t>::max())
        throw std::invalid_argument("Program run record integer exceeds uint32 range");
    return static_cast<std::uint32_t>(n);
}
std::int64_t ri(const json& v, std::string_view key) {
    std::string k(key);
    if (!v.contains(k) || !v[k].is_number_integer())
        throw std::invalid_argument("Program run record field '" + k + "' must be an integer");
    if (v[k].is_number_unsigned()) {
        auto n = v[k].get<std::uint64_t>();
        if (n > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
            throw std::invalid_argument("Program run record integer exceeds int64 range");
        return static_cast<std::int64_t>(n);
    }
    return v[k].get<std::int64_t>();
}
json rv(const json& v, std::string_view key) {
    std::string k(key);
    if (!v.contains(k))
        throw std::invalid_argument("Program run record requires field '" + k + "'");
    return v[k];
}
// Decode/child helpers for ProgramRunRecord.
using Builder = ::neograph::detail::JsonBuilder;
RunBudget db(const json& v) {
    if (!v.is_object()) throw std::invalid_argument("Program run budget must be an object");
    detail::reject_unknown_fields(
        v, "Program run budget",
        {"wall_time_ms", "model_tokens", "monetary_microunits", "max_concurrency",
         "max_program_operations", "max_core_steps", "max_dynamic_compiles", "max_child_depth",
         "max_total_children", "max_node_retries"});
    RunBudget budget{ru(v, "wall_time_ms"),           ru(v, "model_tokens"),
                     ru(v, "monetary_microunits"),    r32(v, "max_concurrency"),
                     ru(v, "max_program_operations"), ru(v, "max_core_steps"),
                     ru(v, "max_dynamic_compiles"),   r32(v, "max_child_depth"),
                     ru(v, "max_total_children")};
    budget.max_node_retries = detail::decode_node_retries(v);
    return budget;
}
ProgramPersistedInvocation parse_invocation(const json& value, std::string_view label) {
    if (!value.is_object())
        throw std::invalid_argument(std::string(label) + " must be an object");
    detail::reject_unknown_fields(value,
                                  label,
                                  {"input", "granted_budget", "trace_id", "parent_run_id",
                                   "child_depth"});
    ProgramPersistedInvocation invocation{
        rv(value, "input"), db(rv(value, "granted_budget")), rs(value, "trace_id")};
    if (value.contains("parent_run_id"))
        invocation.parent_run_id = rs(value, "parent_run_id");
    if (value.contains("child_depth"))
        invocation.child_depth = r32(value, "child_depth");
    return invocation;
}

std::string_view child_state_string(ProgramChildState state) noexcept {
    switch (state) {
        case ProgramChildState::Publishing:
            return "publishing";
        case ProgramChildState::Dispatched:
            return "dispatched";
        case ProgramChildState::Completed:
            return "completed";
        case ProgramChildState::Cancelled:
            return "cancelled";
        case ProgramChildState::Failed:
            return "failed";
    }
    return "unknown";
}

ProgramChildState child_state_from_string(std::string_view value) {
    if (value == "publishing") return ProgramChildState::Publishing;
    if (value == "dispatched") return ProgramChildState::Dispatched;
    if (value == "completed") return ProgramChildState::Completed;
    if (value == "cancelled") return ProgramChildState::Cancelled;
    if (value == "failed") return ProgramChildState::Failed;
    throw std::invalid_argument("Unknown Program child state: " + std::string(value));
}

ProgramChildRecord parse_child(const json& value, bool forbid_null_absent = false) {
    if (!value.is_object())
        throw std::invalid_argument("Program child record must be an object");
    detail::reject_unknown_fields(value, "Program child record",
                                  {"child_run_id", "link_id", "link_receipt", "invocation", "state",
                                   "terminal_result", "terminal_generation"});
    ProgramChildRecord result{rs(value, "child_run_id"),
                              rs(value, "link_id"),
                              rs(value, "link_receipt"),
                              parse_invocation(rv(value, "invocation"), "Program child invocation"),
                              child_state_from_string(rs(value, "state"))};
    if (value.contains("terminal_generation"))
        result.terminal_generation = ru(value, "terminal_generation");
    if (value.contains("terminal_result")) {
        const auto& terminal_result = value.at("terminal_result");
        if (terminal_result.is_null()) {
            if (forbid_null_absent) {
                throw std::invalid_argument(
                    "Program child record field 'terminal_result' must not be null");
            }
        } else {
            result.terminal_result = detail::ProgramResultAccess::parse_json(terminal_result);
        }
    }
    return result;
}
CoreCheckpointIdentity dc(const json& v) {
    if (!v.is_object()) throw std::invalid_argument("Program run checkpoint must be an object");
    detail::reject_unknown_fields(v, "Program run checkpoint",
                                  {"core_name", "core_generation_id", "core_thread_id",
                                   "checkpoint_id", "checkpoint_schema_version"});
    return {rs(v, "core_name"), rs(v, "core_generation_id"), rs(v, "core_thread_id"),
            rs(v, "checkpoint_id"), r32(v, "checkpoint_schema_version")};
}
template <class T>
std::optional<T> opt(const json& v) {
    if (v.is_null()) return std::nullopt;
    return T::parse(detail::canonical_json_bytes(v));
}
std::optional<std::string> os(const json& v) {
    if (v.is_null()) return std::nullopt;
    if (!v.is_string())
        throw std::invalid_argument("Program fork lineage must be a string or null");
    return v.get<std::string>();
}
bool terminal(ContinuationState s) {
    return s != ContinuationState::Running && s != ContinuationState::Interrupted &&
           s != ContinuationState::AmbiguousEffect;
}
void validate_continuation_state(const ProgramRunRecordData& d) {
    const auto state = d.continuation.state;
    if (state == ContinuationState::Interrupted) {
        const bool awaiting_input =
            d.pending_input && d.pending_input->state() == ProgramPendingState::Awaiting;
        const bool awaiting_effect =
            d.pending_effect && d.pending_effect->state() == ProgramPendingState::Awaiting;
        if (awaiting_input == awaiting_effect || !d.terminal_result ||
            d.terminal_result->status() != ProgramTerminalStatus::Interrupted) {
            throw std::invalid_argument(
                "Interrupted Program run requires one awaiting value and result");
        }
        return;
    }
    if (state == ContinuationState::AmbiguousEffect) {
        if (d.pending_input || !d.pending_effect ||
            d.pending_effect->state() != ProgramPendingState::Ambiguous || !d.terminal_result ||
            d.terminal_result->status() != ProgramTerminalStatus::AmbiguousEffect) {
            throw std::invalid_argument(
                "Ambiguous Program run requires one ambiguous effect and result");
        }
        return;
    }
    if (state == ContinuationState::Running) {
        if (d.terminal_result) {
            throw std::invalid_argument("Running Program run cannot contain a terminal result");
        }
        if ((d.pending_input && d.pending_input->state() != ProgramPendingState::Consumed) ||
            (d.pending_effect && d.pending_effect->state() != ProgramPendingState::Consumed)) {
            throw std::invalid_argument(
                "Running Program run may retain only consumed pending values");
        }
    }
}
void validate_result_state(const ProgramRunRecordData& d) {
    if (!d.terminal_result) return;
    ContinuationState expected = ContinuationState::Failed;
    switch (d.terminal_result->status()) {
        case ProgramTerminalStatus::Completed:
            expected = ContinuationState::Completed;
            break;
        case ProgramTerminalStatus::Interrupted:
            expected = ContinuationState::Interrupted;
            break;
        case ProgramTerminalStatus::Cancelled:
            expected = ContinuationState::Cancelled;
            break;
        case ProgramTerminalStatus::BudgetExhausted:
            expected = ContinuationState::BudgetExhausted;
            break;
        case ProgramTerminalStatus::TimedOut:
            expected = ContinuationState::TimedOut;
            break;
        case ProgramTerminalStatus::Failed:
            expected = ContinuationState::Failed;
            break;
        case ProgramTerminalStatus::AmbiguousEffect:
            expected = ContinuationState::AmbiguousEffect;
            break;
        case ProgramTerminalStatus::CheckpointIncompatible:
            expected = ContinuationState::CheckpointIncompatible;
    }
    if (d.continuation.state != expected) {
        throw std::invalid_argument("Program result status does not match continuation state");
    }
    if (!detail::ProgramResultAccess::is_persistable(*d.terminal_result)) {
        throw std::runtime_error("Program provider evidence lacks durable native custody");
    }
}

// What a child record must satisfy by itself, wherever it is stored: a run record's child list or a relation row.
void validate_child_shape(const ProgramChildRecord& child) {
    detail::validate_token(child.child_run_id, "Program child run_id");
    if (!detail::is_sha256_identity(child.link_id))
        throw std::invalid_argument("Program run child link identity must be a sha256 value");
    if (child.link_receipt.empty())
        throw std::invalid_argument("Program child link receipt must not be empty");
    detail::validate_utf8(child.link_receipt);
    if ((child.state == ProgramChildState::Publishing && child.terminal_result) ||
        ((child.state == ProgramChildState::Completed ||
          child.state == ProgramChildState::Failed) &&
         !child.terminal_result)) {
        throw std::invalid_argument(
            "Program child terminal result does not match its lifecycle state");
    }
    if (child.terminal_generation && !child.terminal_result)
        throw std::invalid_argument("Child generation requires a result");
    if (child.terminal_result) {
        const auto& result = *child.terminal_result;
        const bool failed_status =
            result.status() == ProgramTerminalStatus::Failed ||
            result.status() == ProgramTerminalStatus::BudgetExhausted ||
            result.status() == ProgramTerminalStatus::TimedOut ||
            result.status() == ProgramTerminalStatus::CheckpointIncompatible;
        if ((result.run_id() != child.child_run_id && child.terminal_generation < 2) ||
            (result.run_id() == child.child_run_id && child.terminal_generation != 0) ||
            result.program_version_id().empty() || result.attempt() == 0 ||
            (child.state == ProgramChildState::Completed &&
             result.status() != ProgramTerminalStatus::Completed) ||
            (child.state == ProgramChildState::Cancelled &&
             result.status() != ProgramTerminalStatus::Cancelled) ||
            (child.state == ProgramChildState::Failed && !failed_status) ||
            (child.state == ProgramChildState::Dispatched &&
             result.status() != ProgramTerminalStatus::Interrupted &&
             result.status() != ProgramTerminalStatus::AmbiguousEffect)) {
            throw std::invalid_argument("Program child terminal result does not bind its state");
        }
        if (!detail::ProgramResultAccess::is_persistable(result)) {
            throw std::runtime_error("Program provider evidence lacks durable native custody");
        }
    }
    detail::validate_utf8(child.invocation.trace_id);
    if (!child.invocation.parent_run_id.empty()) {
        detail::validate_utf8(child.invocation.parent_run_id);
    }
    (void)neograph::detail::canonical_json_value_charge(child.invocation.input);
}

void validate(const ProgramRunRecordData& d, bool validate_invocation = true) {
    // Nested values are validated by stored_body(); keep this pass structural
    // so serialization does not repeat their canonical work.
    if (d.owner_scope.empty()) {
        throw std::invalid_argument("Program run owner_scope must not be empty");
    }
    detail::validate_utf8(d.owner_scope);
    detail::validate_token(d.run_id, "Program run run_id");
    if (!detail::is_sha256_identity(d.program_version_id) ||
        !detail::is_sha256_identity(d.bundle_id) ||
        !detail::is_sha256_identity(d.binding_fingerprint) ||
        !detail::is_sha256_identity(d.journal_head)) {
        throw std::invalid_argument("Program run identities must be sha256 identities");
    }
    if (d.exact_checkpoint_content_id &&
        (!d.exact_checkpoint ||
         !detail::is_sha256_identity(*d.exact_checkpoint_content_id))) {
        throw std::invalid_argument(
            "Program run checkpoint content identity requires an exact checkpoint");
    }
    detail::validate_token(d.continuation.operation_id, "Program run operation_id");
    if (!d.continuation.attempt) {
        throw std::invalid_argument("Program run attempt must be positive");
    }
    if (!d.continuation.fence) {
        throw std::invalid_argument("Program run fence must be positive");
    }
    if (validate_invocation) {
        d.invocation.validate();
    } else {
        detail::RunInvocationAccess::validate_fields(d.invocation);
    }
    if (d.invocation.owner_scope != d.owner_scope || d.invocation.run_id != d.run_id ||
        d.invocation.program_version_id != d.program_version_id) {
        throw std::invalid_argument("Program run invocation does not bind run identity");
    }
    if (!d.invocation.parent_run_id.empty()) {
        if (d.invocation.parent_run_id == d.run_id || d.child_depth == 0) {
            throw std::invalid_argument("Child Program run has invalid parent topology");
        }
    } else if (d.child_depth != 0) {
        throw std::invalid_argument("Root Program run cannot record a child depth");
    }
    if (d.pending_input && d.pending_effect) {
        throw std::invalid_argument("Program run cannot await input and effect simultaneously");
    }
    if (d.created_at_ms < 0 || d.updated_at_ms < d.created_at_ms) {
        throw std::invalid_argument("Program run timestamps are invalid");
    }
    if (d.terminal_result) {
        const auto& result = *d.terminal_result;
        if (result.run_id() != d.run_id || result.program_version_id() != d.program_version_id ||
            result.bundle_id() != d.bundle_id ||
            result.operation_id() != d.continuation.operation_id ||
            result.attempt() != d.continuation.attempt ||
            result.checkpoint() != d.exact_checkpoint) {
            throw std::invalid_argument("Program terminal result does not bind the run snapshot");
        }
    } else if (terminal(d.continuation.state)) {
        throw std::invalid_argument("Terminal run snapshot requires ProgramResult");
    }
    const bool has_fork_lineage =
        d.fork_source_run_id || d.fork_source_program_version_id || d.fork_source_checkpoint_id;
    if (static_cast<bool>(d.fork_receipt) != has_fork_lineage) {
        throw std::invalid_argument("Program fork lineage must be complete");
    }
    if (d.fork_receipt) {
        const auto& receipt = *d.fork_receipt;
        if (!receipt.compatible() || receipt.owner_scope() != d.owner_scope ||
            receipt.target_program_version_id() != d.program_version_id ||
            receipt.source_run_id() != *d.fork_source_run_id ||
            receipt.source_program_version_id() != *d.fork_source_program_version_id ||
            receipt.source_checkpoint_id() != *d.fork_source_checkpoint_id) {
            throw std::invalid_argument("Program fork receipt does not bind target lineage");
        }
        if (receipt.storage_schema_version() >= ForkCompatibilityReceipt::STORAGE_SCHEMA_VERSION &&
            !receipt.initial_resume_binding()) {
            throw std::invalid_argument("Program fork receipt has no initial resume binding");
        }
    }
    if (!d.logical_run_id.empty()) detail::validate_token(d.logical_run_id, "Program logical run");
    if (d.attempt_resume &&
        (d.continuation.state != ContinuationState::Running || !d.exact_checkpoint ||
         d.attempt_resume->checkpoint_id != d.exact_checkpoint->checkpoint_id)) {
        throw std::invalid_argument(
            "Program attempt resume value must bind the running attempt's exact checkpoint");
    }
    if (d.settled_branches &&
        (!d.settled_branches->is_object() || d.settled_branches->empty() ||
         !d.exact_checkpoint ||
         (d.continuation.state != ContinuationState::Running &&
          d.continuation.state != ContinuationState::Interrupted &&
          d.continuation.state != ContinuationState::AmbiguousEffect))) {
        throw std::invalid_argument(
            "Program settled branches belong to a paused or resumed run's exact checkpoint");
    }
    if (d.recorded_binding_set_fingerprint &&
        !detail::is_sha256_identity(*d.recorded_binding_set_fingerprint)) {
        throw std::invalid_argument("Recorded binding set fingerprint must be a sha256 identity");
    }
}
// The children a stored record of an earlier version carries: what the record itself used to check of them.
void validate_legacy_children(const ProgramRunRecordData& d, const std::vector<ProgramChildRecord>& children) {
    std::set<std::string, std::less<>> child_ids;
    for (const auto& child : children) {
        detail::validate_token(child.child_run_id, "Program child run_id");
        if (child.child_run_id == d.run_id || !child_ids.insert(child.child_run_id).second)
            throw std::invalid_argument("Program run child identities must be unique");
        if (child.invocation.parent_run_id !=
                (d.logical_run_id.empty() ? d.run_id : d.logical_run_id) ||
            d.child_depth == std::numeric_limits<std::uint32_t>::max() ||
            child.invocation.child_depth != d.child_depth + 1) {
            throw std::invalid_argument("Program child invocation does not bind its parent");
        }
        validate_child_shape(child);
    }
}
void append_persisted_invocation_json(detail::MeasuredCanonicalJsonWriter& w,
                                    const ProgramPersistedInvocation&     inv) {
    w.open_object();
    bool first = true;
    if (inv.child_depth != 0) {
        w.key("child_depth");
        w.u64(inv.child_depth);
        first = false;
    }
    if (first) {
        w.key("granted_budget");
        first = false;
    } else {
        w.comma_key("granted_budget");
    }
    detail::append_canonical_budget(w, inv.granted_budget);
    w.comma_key("input");
    w.subvalue(inv.input);
    if (!inv.parent_run_id.empty()) {
        w.comma_key("parent_run_id");
        w.str(inv.parent_run_id);
    }
    w.comma_key("trace_id");
    w.str(inv.trace_id);
    w.close_object();
}

void append_child_record_json(detail::MeasuredCanonicalJsonWriter& w,
                              const ProgramChildRecord&           child,
                              bool                                shallow) {
    w.open_object();
    w.key("child_run_id");
    w.str(child.child_run_id);
    w.comma_key("invocation");
    append_persisted_invocation_json(w, child.invocation);
    w.comma_key("link_id");
    w.str(child.link_id);
    w.comma_key("link_receipt");
    w.str(child.link_receipt);
    w.comma_key("state");
    w.ascii_str(child_state_string(child.state));
    if (child.terminal_generation != 0) {
        w.comma_key("terminal_generation");
        w.u64(child.terminal_generation);
    }
    if (child.terminal_result) {
        w.comma_key("terminal_result");
        if (shallow) {
            w.str(detail::ProgramResultAccess::content_digest(*child.terminal_result));
        } else {
            w.splice_canonical_text(child.terminal_result->serialize_canonical());
        }
    }
    w.close_object();
}

void append_run_record_body(detail::MeasuredCanonicalJsonWriter&    w,
                            const ProgramRunRecordData&             d,
                            std::uint32_t                           schema_version,
                            const std::vector<ProgramChildRecord>&  legacy_children,
                            std::string_view                        format_name,
                            bool                                    shallow,
                            std::string_view                        invocation_bytes_or_digest,
                            neograph::detail::CanonicalTextMeasure  invocation_measure,
                            std::size_t&                            out_id_insert_pos) {
    w.open_object();
    bool       first  = true;
    const auto member = [&](std::string_view key) {
        if (first) {
            w.key(key);
            first = false;
        } else {
            w.comma_key(key);
        }
    };
    if (d.attempt_resume) {
        member("attempt_resume");
        w.open_object();
        w.key("checkpoint_id");
        w.str(d.attempt_resume->checkpoint_id);
        w.comma_key("value");
        w.subvalue(d.attempt_resume->value);
        w.close_object();
    }
    member("binding_fingerprint");
    w.str(d.binding_fingerprint);
    member("bundle_id");
    w.str(d.bundle_id);
    member("child_depth");
    w.u64(d.child_depth);
    if (!legacy_children.empty()) {
        member("children");
        w.open_array();
        for (std::size_t i = 0; i < legacy_children.size(); ++i) {
            if (i != 0) w.comma();
            append_child_record_json(w, legacy_children[i], shallow);
        }
        w.close_array();
    }
    member("continuation");
    w.open_object();
    w.key("attempt");
    w.u64(d.continuation.attempt);
    if (schema_version >= 7) {
        w.comma_key("fence");
        w.u64(d.continuation.fence);
    }
    w.comma_key("operation_id");
    w.str(d.continuation.operation_id);
    w.comma_key("state");
    w.ascii_str(to_string(d.continuation.state));
    w.close_object();
    member("created_at_ms");
    w.i64(d.created_at_ms);
    member("effect_sequence");
    w.u64(d.effect_sequence);
    member("event_sequence");
    w.u64(d.event_sequence);
    member("exact_checkpoint");
    if (d.exact_checkpoint) detail::append_canonical_checkpoint(w, *d.exact_checkpoint);
    else w.null_val();
    if (schema_version >= 3) {
        member("exact_checkpoint_content_id");
        if (d.exact_checkpoint_content_id) w.str(*d.exact_checkpoint_content_id);
        else w.null_val();
    }
    member("fork_receipt");
    if (d.fork_receipt) w.splice_canonical_text(d.fork_receipt->serialize_canonical());
    else w.null_val();
    member("fork_source_checkpoint_id");
    if (d.fork_source_checkpoint_id) w.str(*d.fork_source_checkpoint_id);
    else w.null_val();
    member("fork_source_program_version_id");
    if (d.fork_source_program_version_id) w.str(*d.fork_source_program_version_id);
    else w.null_val();
    member("fork_source_run_id");
    if (d.fork_source_run_id) w.str(*d.fork_source_run_id);
    else w.null_val();
    member("format");
    w.ascii_str(format_name);
    out_id_insert_pos = w.out.size();
    member("invocation");
    if (shallow) w.str(invocation_bytes_or_digest);
    else w.splice_canonical(invocation_bytes_or_digest, invocation_measure);
    member("journal_head");
    w.str(d.journal_head);
    if (!d.logical_run_id.empty()) {
        member("logical_run_id");
        w.str(d.logical_run_id);
    }
    member("owner_scope");
    w.str(d.owner_scope);
    member("pending_effect");
    if (d.pending_effect) w.splice_canonical_text(d.pending_effect->serialize_canonical());
    else w.null_val();
    member("pending_input");
    if (d.pending_input) w.splice_canonical_text(d.pending_input->serialize_canonical());
    else w.null_val();
    member("program_version_id");
    w.str(d.program_version_id);
    member("recorded_binding_set_fingerprint");
    if (d.recorded_binding_set_fingerprint) w.str(*d.recorded_binding_set_fingerprint);
    else w.null_val();
    member("remaining_budget");
    detail::append_canonical_budget(w, d.remaining_budget);
    member("run_id");
    w.str(d.run_id);
    if (d.settled_branches) {
        member("settled_branches");
        w.subvalue(*d.settled_branches);
    }
    member("storage_schema_version");
    w.u64(schema_version);
    member("terminal_result");
    if (d.terminal_result) {
        if (shallow) w.str(detail::ProgramResultAccess::content_digest(*d.terminal_result));
        else w.splice_canonical_text(d.terminal_result->serialize_canonical());
    } else {
        w.null_val();
    }
    member("updated_at_ms");
    w.i64(d.updated_at_ms);
    w.close_object();
}

// A record of a shallow table has exactly one text: the parsed members are those, and only those, that the record
// writes. A text that carries a member at its default (a zero generation, an empty list) is another text of the same
// record, so it is refused instead of read.
void require_canonical_members(const json& parsed, const std::string& canonical_text, std::string_view what) {
    if (detail::canonical_json_bytes(parsed) != canonical_text) {
        throw std::invalid_argument(std::string(what) + " is not the canonical text of the record it holds");
    }
}

// What insert_canonical_id_member adds to the charge of a body: a separator, "id", colon, and the id as a string.
std::size_t inserted_id_charge(std::string_view id) {
    return 2 * ::neograph::detail::CANONICAL_JSON_SEPARATOR_CHARGE +
           ::neograph::detail::canonical_json_string_charge("id") +
           ::neograph::detail::canonical_json_string_charge(id);
}

#if defined(NEOGRAPH_PROGRAM_TESTING)
std::atomic<std::uint64_t> text_measure_walks{0};
#endif

// The measure of a record's canonical text, and the charge of the run's input in it.
struct RecordTextMeasure {
    ::neograph::detail::CanonicalTextMeasure text;
    std::size_t                              input_charge = 0;
};

bool same_invocation_for_derived(const RunInvocation& a, const RunInvocation& b) {
    if (a.protocol_revision != b.protocol_revision ||
        a.owner_scope != b.owner_scope ||
        a.agent_id != b.agent_id ||
        a.program_version_id != b.program_version_id ||
        a.run_id != b.run_id ||
        a.parent_run_id != b.parent_run_id ||
        a.message_sequence != b.message_sequence ||
        a.idempotency_key != b.idempotency_key ||
        a.correlation_id != b.correlation_id ||
        a.budget != b.budget ||
        a.artifact != b.artifact ||
        a.selected_activation.has_value() != b.selected_activation.has_value()) {
        return false;
    }
    if (a.selected_activation && a.selected_activation->id() != b.selected_activation->id()) {
        return false;
    }
    if (neograph::detail::JsonTree::same_immutable_root(a.input, b.input)) {
        return true;
    }
    const bool a_container = (a.input.is_object() || a.input.is_array()) && !a.input.empty();
    const bool b_container = (b.input.is_object() || b.input.is_array()) && !b.input.empty();
    return !a_container && !b_container && neograph::detail::JsonTree::equal(a.input, b.input);
}

std::pair<std::string, RecordTextMeasure> emit_full_run_record_body(
    const ProgramRunRecordData&            d,
    std::uint32_t                          schema_version,
    const std::vector<ProgramChildRecord>& legacy_children,
    const detail::CachedRunInvocation&     cached_inv,
    std::size_t&                           out_id_insert_pos) {
    detail::RunInvocationAccess::ensure_canonical(d.invocation, cached_inv);
    detail::MeasuredCanonicalJsonWriter w(cached_inv.canonical_bytes.size() + 1024);
    append_run_record_body(w, d, schema_version, legacy_children, FORMAT, false,
                           cached_inv.canonical_bytes, cached_inv.measure, out_id_insert_pos);
    return {std::move(w.out), RecordTextMeasure{w.measure(), cached_inv.input_charge}};
}

std::string emit_shallow_run_record_body(const ProgramRunRecordData&            d,
                                         std::uint32_t                          schema_version,
                                         const std::vector<ProgramChildRecord>& legacy_children,
                                         const detail::CachedRunInvocation&     cached_inv) {
    const auto& schema = detail::record_v3::schema_data();
    const auto* fmt    = detail::record_v3::find_format(schema, FORMAT);
    if (fmt == nullptr || schema.format_member.empty() || fmt->version_member.empty()) {
        throw std::logic_error("ProgramRunRecord schema lacks envelope metadata");
    }
    detail::RunInvocationAccess::ensure_content_digest(d.invocation, cached_inv);
    if (schema.format_member == "format" && fmt->version_member == "storage_schema_version") {
        detail::MeasuredCanonicalJsonWriter w(1024);
        std::size_t                         unused_pos = 0;
        append_run_record_body(w, d, schema_version, legacy_children, fmt->format, true,
                               cached_inv.content_digest, {}, unused_pos);
        return std::move(w.out);
    }
    Builder j;
    auto*   continuation = j.object({{"operation_id", j.make(d.continuation.operation_id)},
                                   {"state", j.make(std::string(to_string(d.continuation.state)))},
                                   {"attempt", j.make(d.continuation.attempt)},
                                   {"fence", j.make(d.continuation.fence)}});
    detail::CanonicalJsonWriter bbuf(256);
    detail::append_canonical_budget(bbuf, d.remaining_budget);
    auto* value = j.object(
        {{schema.format_member, j.make(fmt->format)},
         {fmt->version_member, j.make(schema_version)},
         {"owner_scope", j.make(d.owner_scope)},
         {"run_id", j.make(d.run_id)},
         {"program_version_id", j.make(d.program_version_id)},
         {"bundle_id", j.make(d.bundle_id)},
         {"binding_fingerprint", j.make(d.binding_fingerprint)},
         {"invocation", j.make(cached_inv.content_digest)},
         {"child_depth", j.make(d.child_depth)},
         {"continuation", continuation},
         {"remaining_budget", j.make(detail::parse_json_strict(bbuf.out))},
         {"exact_checkpoint", d.exact_checkpoint
                                  ? j.make(detail::parse_json_strict([&]() {
                                        detail::CanonicalJsonWriter cbuf(256);
                                        detail::append_canonical_checkpoint(cbuf, *d.exact_checkpoint);
                                        return cbuf.out;
                                    }()))
                                  : j.null()},
         {"exact_checkpoint_content_id",
          d.exact_checkpoint_content_id ? j.make(*d.exact_checkpoint_content_id) : j.null()},
         {"pending_input",
          d.pending_input ? j.make(detail::parse_json_strict(d.pending_input->serialize_canonical()))
                          : j.null()},
         {"pending_effect",
          d.pending_effect ? j.make(detail::parse_json_strict(d.pending_effect->serialize_canonical()))
                           : j.null()},
         {"terminal_result",
          d.terminal_result
              ? j.make(detail::ProgramResultAccess::content_digest(*d.terminal_result))
              : j.null()},
         {"fork_receipt",
          d.fork_receipt ? j.make(detail::parse_json_strict(d.fork_receipt->serialize_canonical()))
                         : j.null()},
         {"fork_source_run_id", d.fork_source_run_id ? j.make(*d.fork_source_run_id) : j.null()},
         {"fork_source_program_version_id",
          d.fork_source_program_version_id ? j.make(*d.fork_source_program_version_id) : j.null()},
         {"fork_source_checkpoint_id",
          d.fork_source_checkpoint_id ? j.make(*d.fork_source_checkpoint_id) : j.null()},
         {"recorded_binding_set_fingerprint",
          d.recorded_binding_set_fingerprint ? j.make(*d.recorded_binding_set_fingerprint)
                                             : j.null()},
         {"journal_head", j.make(d.journal_head)},
         {"event_sequence", j.make(d.event_sequence)},
         {"effect_sequence", j.make(d.effect_sequence)},
         {"created_at_ms", j.make(d.created_at_ms)},
         {"updated_at_ms", j.make(d.updated_at_ms)}});
    if (!d.logical_run_id.empty()) j.set(value, "logical_run_id", j.make(d.logical_run_id));
    if (d.attempt_resume) {
        j.set(value, "attempt_resume",
              j.object({{"checkpoint_id", j.make(d.attempt_resume->checkpoint_id)},
                        {"value", j.make(d.attempt_resume->value)}}));
    }
    if (d.settled_branches) j.set(value, "settled_branches", j.make(*d.settled_branches));
    if (!legacy_children.empty()) {
        auto* children = j.array();
        for (const auto& child : legacy_children) {
            detail::MeasuredCanonicalJsonWriter cw(256);
            append_child_record_json(cw, child, true);
            j.push(children, j.make(detail::parse_json_strict(cw.out)));
        }
        j.set(value, "children", children);
    }
    return detail::canonical_json_bytes(std::move(j).finish(value));
}
}  // namespace

namespace detail {
void validate_program_child_shape(const ProgramChildRecord& child) {
    validate_child_shape(child);
}
}  // namespace detail

bool ProgramPersistedInvocation::operator==(const ProgramPersistedInvocation& other) const {
    return granted_budget == other.granted_budget && trace_id == other.trace_id &&
           parent_run_id == other.parent_run_id && child_depth == other.child_depth &&
           detail::canonical_json_bytes(input) == detail::canonical_json_bytes(other.input);
}
bool ProgramAttemptResume::operator==(const ProgramAttemptResume& other) const {
    return checkpoint_id == other.checkpoint_id &&
           detail::canonical_json_bytes(value) == detail::canonical_json_bytes(other.value);
}
bool ProgramChildRecord::operator==(const ProgramChildRecord& other) const {
    return serialize_program_child_record(*this) == serialize_program_child_record(other);
}
std::string_view to_string(ProgramChildState state) noexcept {
    return child_state_string(state);
}

ProgramChildState program_child_state_from_string(std::string_view value) {
    return child_state_from_string(value);
}
struct ProgramRunRecord::Impl {
    Impl(ProgramRunRecordData                            value,
         std::uint32_t                                   version,
         std::vector<ProgramChildRecord>                 legacy,
         const RunTableIdentity&                         identity,
         std::shared_ptr<const detail::CachedRunInvocation> cached_inv = {},
         bool                                            measured_write = false)
        : data(std::move(value)),
          schema_version(version),
          legacy_children(std::move(legacy)),
          cached_invocation_ready(true),
          cached_invocation(std::move(cached_inv)),
          measured(measured_write) {
        neograph::detail::JsonTree::freeze_immutable(data.invocation.input);
        if (!cached_invocation) {
            cached_invocation = detail::RunInvocationAccess::build_cached(
                data.invocation,
                identity.rule == detail::record_v3::HashRule::Text,
                identity.rule == detail::record_v3::HashRule::Shallow);
        }
        if (identity.rule == detail::record_v3::HashRule::Shallow) {
            const auto body_bytes = emit_shallow_run_record_body(
                data, schema_version, legacy_children, *cached_invocation);
            id = detail::sha256_identity(identity.preamble, identity.domain, body_bytes);
            return;
        }
        std::size_t id_pos = 0;
        auto [body_bytes, body_measure] = emit_full_run_record_body(
            data, schema_version, legacy_children, *cached_invocation, id_pos);
        id = detail::sha256_identity(identity.preamble, identity.domain, body_bytes);
        detail::insert_canonical_id_member(body_bytes, id_pos, id);
        if (body_bytes.capacity() - body_bytes.size() > body_bytes.size()) {
            body_bytes.shrink_to_fit();
        }
        canonical_bytes = std::move(body_bytes);
        measure         = with_id(body_measure);
    }

    Impl(ProgramRunRecordData            value,
         std::uint32_t                   version,
         std::vector<ProgramChildRecord> legacy,
         std::string                     verified_id,
         std::string                     verified_canonical_bytes)
        : data(std::move(value)),
          schema_version(version),
          legacy_children(std::move(legacy)),
          id(std::move(verified_id)),
          canonical_bytes(std::move(verified_canonical_bytes)) {
        neograph::detail::JsonTree::freeze_immutable(data.invocation.input);
    }

    const std::shared_ptr<const detail::CachedRunInvocation>& get_or_build_cached_invocation(
        bool need_canonical, bool need_digest) const {
        if (!cached_invocation_ready) {
            std::call_once(cached_invocation_once, [this]() {
                cached_invocation = detail::RunInvocationAccess::build_cached(
                    data.invocation, false, false);
            });
        }
        if (need_canonical) {
            detail::RunInvocationAccess::ensure_canonical(data.invocation, *cached_invocation);
        }
        if (need_digest) {
            detail::RunInvocationAccess::ensure_content_digest(data.invocation, *cached_invocation);
        }
        return cached_invocation;
    }

    const std::string& canonical_bytes_ref() const {
        static_assert(std::is_reference_v<decltype(canonical_text())>,
                      "ProgramRunRecord::Impl::canonical_text must return const std::string&");
        return canonical_text();
    }
    std::string serialize_canonical() const { return canonical_text(); }

    // The canonical text, written once and kept.
    const std::string& canonical_text() const {
        std::call_once(canonical_once, [this]() {
            if (!canonical_bytes.empty()) return;
            const auto& cached = get_or_build_cached_invocation(true, false);
            std::size_t id_pos = 0;
            auto [body_bytes, body_measure] = emit_full_run_record_body(
                data, schema_version, legacy_children, *cached, id_pos);
            detail::insert_canonical_id_member(body_bytes, id_pos, id);
            if (body_bytes.capacity() - body_bytes.size() > body_bytes.size()) {
                body_bytes.shrink_to_fit();
            }
            canonical_bytes = std::move(body_bytes);
            if (measured) measure = with_id(body_measure);
        });
        return canonical_bytes;
    }

    // The measure of the canonical text and the charge of the input in it: kept from the write of a record written
    // in Text mode, taken from the text and the input (one walk of each, once) for a parsed record.
    RecordTextMeasure text_measure() const {
        const auto& text = canonical_text();
        std::call_once(measure_once, [this, &text]() {
            if (measure) return;
#if defined(NEOGRAPH_PROGRAM_TESTING)
            text_measure_walks.fetch_add(1);
#endif
            measure = RecordTextMeasure{::neograph::detail::canonical_json_text_measure(text),
                                        ::neograph::detail::canonical_json_value_charge(data.invocation.input)};
        });
        return *measure;
    }

    // The measure of a body's text once the record's id is inserted into it.
    RecordTextMeasure with_id(RecordTextMeasure body) const {
        body.text.charge += inserted_id_charge(id);
        return body;
    }

    // The canonical text, built again at every call and kept nowhere.
    std::string canonical_text_uncached() const {
        if (!canonical_bytes.empty()) return canonical_bytes;
        const auto& cached = get_or_build_cached_invocation(true, false);
        std::size_t id_pos = 0;
        auto [body_bytes, body_measure] = emit_full_run_record_body(
            data, schema_version, legacy_children, *cached, id_pos);
        (void)body_measure;
        detail::insert_canonical_id_member(body_bytes, id_pos, id);
        if (body_bytes.capacity() - body_bytes.size() > body_bytes.size()) {
            body_bytes.shrink_to_fit();
        }
        return body_bytes;
    }

    ProgramRunRecordData            data;
    std::uint32_t                   schema_version;
    std::vector<ProgramChildRecord> legacy_children;
    std::string                     id;
    mutable std::once_flag          canonical_once;
    mutable std::string             canonical_bytes;
    bool                            cached_invocation_ready = false;
    mutable std::once_flag          cached_invocation_once;
    mutable std::shared_ptr<const detail::CachedRunInvocation> cached_invocation;
    // Whether the text is written measured (a run's first record: RunRecordAccess::create_measured), and its measure.
    bool                                     measured = false;
    mutable std::once_flag                   measure_once;
    mutable std::optional<RecordTextMeasure> measure;
};
ProgramRunRecord::ProgramRunRecord(std::shared_ptr<const Impl> p) : impl_(std::move(p)) {}

ProgramRunRecord ProgramRunRecord::with_hydrated_terminal(ProgramResult result) const {
    if (!impl_->data.terminal_result || impl_->data.terminal_result->id() != result.id())
        throw std::invalid_argument("Hydrated terminal result differs from its canonical record");
    auto record = *this;
    record.hydrated_terminal_ = std::move(result);
    return record;
}
ProgramRunRecord ProgramRunRecord::create(ProgramRunRecordData d, IdentityRule rule) {
    return detail::RunRecordAccess::create_with(std::move(d), rule, false);
}

ProgramRunRecord detail::RunRecordAccess::create_impl(
    ProgramRunRecordData    d,
    IdentityRule            rule,
    bool                    measured,
    const ProgramRunRecord* previous_opt) {
    if (rule != IdentityRule::Text && rule != IdentityRule::Shallow) {
        throw std::invalid_argument("Unsupported ProgramRunRecord identity rule");
    }
    if (d.logical_run_id == d.run_id) d.logical_run_id.clear();
    if (d.fork_receipt) {
        if (!d.fork_source_run_id) {
            d.fork_source_run_id = d.fork_receipt->source_run_id();
        }
        if (!d.fork_source_program_version_id) {
            d.fork_source_program_version_id = d.fork_receipt->source_program_version_id();
        }
        if (!d.fork_source_checkpoint_id) {
            d.fork_source_checkpoint_id = d.fork_receipt->source_checkpoint_id();
        }
    }
    std::shared_ptr<const detail::CachedRunInvocation> cached_inv;
    const bool need_canonical = (rule == IdentityRule::Text);
    const bool need_digest    = (rule == IdentityRule::Shallow);
    if (previous_opt != nullptr &&
        same_invocation_for_derived(d.invocation, previous_opt->invocation())) {
        ::neograph::program::validate(d, false);
        cached_inv = previous_opt->impl_ ? previous_opt->impl_->get_or_build_cached_invocation(
                                               need_canonical, need_digest)
                                         : detail::RunInvocationAccess::build_cached(
                                               d.invocation, need_canonical, need_digest);
    } else {
        ::neograph::program::validate(d, false);
        cached_inv = detail::RunInvocationAccess::build_cached(
            d.invocation, need_canonical, need_digest);
    }
    ::neograph::program::validate_continuation_state(d);
    ::neograph::program::validate_result_state(d);
    if (rule == IdentityRule::Shallow) {
        const auto identity = ::neograph::program::resolve_shallow_run_table_identity();
        return ProgramRunRecord(std::make_shared<const ProgramRunRecord::Impl>(
            std::move(d), identity.schema_version, std::vector<ProgramChildRecord>{}, identity,
            std::move(cached_inv), measured));
    }
    // Each version is used only by the records that need it, so the ids of all other records stay unchanged: a record
    // keeps the lowest version that can hold it. Version 7 carries continuation.fence and is written only for a run
    // that was taken over (fence other than 1); a record without the field reads as fence 1. A newer version holds
    // everything an older one does, so a taken-over record takes version 7 whatever else it carries.
    constexpr std::uint32_t kSchemaFenced          = 7;
    constexpr std::uint32_t kSchemaSettledBranches = 6;
    constexpr std::uint32_t kSchemaAttemptResume   = 5;
    constexpr std::uint32_t kSchemaLogicalRun      = 4;
    constexpr std::uint32_t kSchemaBase            = 3;
    const auto              schema =
        d.continuation.fence != 1 ? kSchemaFenced
        : d.settled_branches      ? kSchemaSettledBranches
        : d.attempt_resume        ? kSchemaAttemptResume
        : !d.logical_run_id.empty() ? kSchemaLogicalRun
                                    : kSchemaBase;
    const auto identity = ::neograph::program::resolve_run_table_identity(schema);
    return ProgramRunRecord(std::make_shared<const ProgramRunRecord::Impl>(
        std::move(d), schema, std::vector<ProgramChildRecord>{}, identity,
        std::move(cached_inv), measured));
}

ProgramRunRecord detail::RunRecordAccess::create_with(ProgramRunRecordData d, IdentityRule rule, bool measured) {
    return create_impl(std::move(d), rule, measured, nullptr);
}

ProgramRunRecord detail::RunRecordAccess::create_derived(
    const ProgramRunRecord& previous, ProgramRunRecordData d, IdentityRule rule) {
    if (d.owner_scope != previous.owner_scope() ||
        d.run_id != previous.run_id() ||
        d.program_version_id != previous.program_version_id()) {
        throw std::invalid_argument(
            "Derived ProgramRunRecord must keep owner_scope, run_id, and program_version_id");
    }
    return create_impl(std::move(d), rule, false, &previous);
}

#if defined(NEOGRAPH_PROGRAM_TESTING)
std::uint64_t detail::RunRecordAccess::text_measure_walks_for_testing() noexcept { return text_measure_walks.load(); }

bool detail::RunRecordAccess::shares_cached_invocation_for_testing(const ProgramRunRecord& a,
                                                                   const ProgramRunRecord& b) noexcept {
    return a.impl_ && b.impl_ && a.impl_->cached_invocation &&
           a.impl_->cached_invocation == b.impl_->cached_invocation;
}
#endif

detail::RunRecordAccess::TextMeasure detail::RunRecordAccess::text_measure(const ProgramRunRecord& record) {
    const auto measure = record.impl_->text_measure();
    return TextMeasure{measure.text.charge, measure.text.depth, measure.input_charge};
}
ProgramRunRecord ProgramRunRecord::seal_parsed(
    std::uint32_t                   storage_schema_version,
    ProgramRunRecordData            data,
    std::vector<ProgramChildRecord> legacy_children,
    std::optional<std::string_view> stored_id,
    std::string                     canonical_bytes) {
    if (storage_schema_version < MIN_STORAGE_SCHEMA_VERSION ||
        storage_schema_version > STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored ProgramRunRecord schema version is unsupported");
    }
    const auto identity = resolve_run_table_identity(storage_schema_version);
    if (identity.rule == detail::record_v3::HashRule::Text && storage_schema_version >= 7 &&
        data.continuation.fence == 1) {
        throw std::invalid_argument("Program run record version 7 carries a fence other than 1");
    }
    // create clears a logical run id that names the run itself; a shallow record keeps one id for one record.
    if (identity.rule == detail::record_v3::HashRule::Shallow && !data.logical_run_id.empty() &&
        data.logical_run_id == data.run_id) {
        throw std::invalid_argument("Program run record names its own run as its logical run");
    }
    if (storage_schema_version < kSchemaChildGenerationProof &&
        std::any_of(legacy_children.begin(), legacy_children.end(),
                    [](const auto& child) { return child.terminal_generation != 0; })) {
        throw std::invalid_argument("Legacy child result cannot carry generation proof");
    }
    validate(data);
    validate_legacy_children(data, legacy_children);
    validate_continuation_state(data);
    validate_result_state(data);
    if (!stored_id.has_value())
        throw std::invalid_argument("Program run record field 'id' must be a string");
    if (!canonical_bytes.empty()) {
        return ProgramRunRecord(std::make_shared<const Impl>(
            std::move(data), storage_schema_version, std::move(legacy_children),
            std::string(*stored_id), std::move(canonical_bytes)));
    }
    auto impl = std::make_shared<const Impl>(
        std::move(data), storage_schema_version, std::move(legacy_children), identity);
    if (impl->id != *stored_id)
        throw std::invalid_argument("Stored ProgramRunRecord id does not match canonical body");
    return ProgramRunRecord(std::move(impl));
}
ProgramRunRecord detail::RunRecordAccess::seal_parsed(
    std::uint32_t                   storage_schema_version,
    ProgramRunRecordData            data,
    std::vector<ProgramChildRecord> legacy_children,
    std::optional<std::string_view> stored_id,
    std::string                     canonical_bytes) {
    return ProgramRunRecord::seal_parsed(storage_schema_version, std::move(data),
                                         std::move(legacy_children), stored_id,
                                         std::move(canonical_bytes));
}
std::string_view detail::RunRecordAccess::canonical_bytes(const ProgramRunRecord& record) {
    return record.impl_->canonical_bytes_ref();
}
ProgramRunRecord detail::RunRecordAccess::parse_json(const json& value) {
    return ProgramRunRecord::parse_json(value);
}
ProgramRunRecord ProgramRunRecord::parse(std::string_view bytes) {
    json v;
    try {
        v = detail::parse_json_strict(bytes);
    } catch (const std::exception& e) {
        throw std::invalid_argument(std::string("Invalid stored ProgramRunRecord JSON: ") +
                                    e.what());
    }
    return parse_json(v);
}
ProgramRunRecord ProgramRunRecord::parse_json(const json& v) {
    if (!v.is_object() || rs(v, "format") != FORMAT) {
        throw std::invalid_argument("Stored ProgramRunRecord has unknown format");
    }
    const auto schema_version = r32(v, "storage_schema_version");
    if (schema_version < MIN_STORAGE_SCHEMA_VERSION || schema_version > STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored ProgramRunRecord schema version is unsupported");
    }
    const auto identity = resolve_run_table_identity(schema_version);
    if (schema_version < 4 && v.contains("logical_run_id"))
        throw std::invalid_argument("Legacy run cannot carry logical identity");
    if (schema_version < 5 && v.contains("attempt_resume"))
        throw std::invalid_argument("Legacy run cannot carry an attempt resume value");
    if (schema_version < 6 && v.contains("settled_branches"))
        throw std::invalid_argument("Legacy run cannot carry settled branches");
    if (schema_version == 2) {
        detail::reject_unknown_fields(
            v, "Stored ProgramRunRecord",
            {"format", "storage_schema_version", "id", "owner_scope", "run_id",
             "program_version_id", "bundle_id", "binding_fingerprint", "invocation",
             "child_depth", "continuation", "remaining_budget", "exact_checkpoint",
             "pending_input", "pending_effect", "terminal_result", "fork_receipt",
             "fork_source_run_id", "fork_source_program_version_id",
             "fork_source_checkpoint_id", "recorded_binding_set_fingerprint",
             "journal_head", "event_sequence", "effect_sequence", "created_at_ms",
             "updated_at_ms", "children"});
    } else {
        detail::reject_unknown_fields(v, "Stored ProgramRunRecord",
                                      {"format",
                                       "storage_schema_version",
                                       "id",
                                       "owner_scope",
                                       "run_id",
                                       "program_version_id",
                                       "bundle_id",
                                       "binding_fingerprint",
                                       "invocation",
                                       "child_depth",
                                       "continuation",
                                       "remaining_budget",
                                       "exact_checkpoint",
                                       "exact_checkpoint_content_id",
                                       "pending_input",
                                       "pending_effect",
                                       "terminal_result",
                                       "fork_receipt",
                                       "fork_source_run_id",
                                       "fork_source_program_version_id",
                                       "fork_source_checkpoint_id",
                                       "recorded_binding_set_fingerprint",
                                       "journal_head",
                                       "event_sequence",
                                       "effect_sequence",
                                       "created_at_ms",
                                       "updated_at_ms",
                                       "children",
                                       "logical_run_id",
                                       "attempt_resume",
                                       "settled_branches"});
    }
    ProgramRunRecordData d;
    d.owner_scope         = rs(v, "owner_scope");
    d.run_id              = rs(v, "run_id");
    d.program_version_id  = rs(v, "program_version_id");
    d.bundle_id           = rs(v, "bundle_id");
    d.binding_fingerprint = rs(v, "binding_fingerprint");
    d.invocation = detail::RunInvocationAccess::parse_json(rv(v, "invocation"));
    d.child_depth = r32(v, "child_depth");
    if (v.contains("logical_run_id")) d.logical_run_id = rs(v, "logical_run_id");
    if (v.contains("attempt_resume") || schema_version == 5) {
        const auto& resume = rv(v, "attempt_resume");
        if (!resume.is_object())
            throw std::invalid_argument("Program attempt resume must be an object");
        detail::reject_unknown_fields(resume, "Program attempt resume", {"checkpoint_id", "value"});
        d.attempt_resume = ProgramAttemptResume{rs(resume, "checkpoint_id"), rv(resume, "value")};
    }
    if (v.contains("settled_branches") || schema_version == 6)
        d.settled_branches = detail::owned_json_copy(rv(v, "settled_branches"));
    const auto& continuation = rv(v, "continuation");
    if (!continuation.is_object()) {
        throw std::invalid_argument("Program continuation must be an object");
    }
    if (schema_version >= 7) {
        detail::reject_unknown_fields(continuation, "Program continuation",
                                      {"operation_id", "state", "attempt", "fence"});
        d.continuation = {rs(continuation, "operation_id"),
                          continuation_state_from_string(rs(continuation, "state")),
                          ru(continuation, "attempt"),
                          ru(continuation, "fence")};
        // One record has one encoding: version 7 carries a fence other than 1 only.
        if (identity.rule == detail::record_v3::HashRule::Text && d.continuation.fence == 1)
            throw std::invalid_argument("Program run record version 7 carries a fence other than 1");
    } else {
        detail::reject_unknown_fields(continuation, "Program continuation",
                                      {"operation_id", "state", "attempt"});
        d.continuation = {rs(continuation, "operation_id"),
                          continuation_state_from_string(rs(continuation, "state")),
                          ru(continuation, "attempt"),
                          1};
    }
    d.remaining_budget     = db(rv(v, "remaining_budget"));
    const auto& checkpoint = rv(v, "exact_checkpoint");
    if (!checkpoint.is_null()) d.exact_checkpoint = dc(checkpoint);
    if (schema_version >= 3)
        d.exact_checkpoint_content_id = os(rv(v, "exact_checkpoint_content_id"));
    const auto& pending_input = rv(v, "pending_input");
    if (!pending_input.is_null())
        d.pending_input = detail::ProgramPendingAccess::parse_input_json(pending_input);
    const auto& pending_effect = rv(v, "pending_effect");
    if (!pending_effect.is_null())
        d.pending_effect = detail::ProgramPendingAccess::parse_effect_json(pending_effect);
    const auto& terminal_result = rv(v, "terminal_result");
    if (!terminal_result.is_null())
        d.terminal_result = detail::ProgramResultAccess::parse_json(terminal_result);
    const auto& fork_receipt = rv(v, "fork_receipt");
    if (!fork_receipt.is_null())
        d.fork_receipt = detail::ForkCompatibilityAccess::parse_json(fork_receipt);
    d.fork_source_run_id               = os(rv(v, "fork_source_run_id"));
    d.fork_source_program_version_id   = os(rv(v, "fork_source_program_version_id"));
    d.fork_source_checkpoint_id        = os(rv(v, "fork_source_checkpoint_id"));
    d.recorded_binding_set_fingerprint = os(rv(v, "recorded_binding_set_fingerprint"));
    std::vector<ProgramChildRecord> legacy_children;
    if (v.contains("children")) {
        const auto& children = rv(v, "children");
        if (!children.is_array())
            throw std::invalid_argument("Program run children must be an array");
        legacy_children.reserve(children.size());
        for (const auto& child : children)
            legacy_children.push_back(
                parse_child(child, identity.rule == detail::record_v3::HashRule::Shallow));
        if (schema_version < 4 &&
            std::any_of(
                legacy_children.begin(), legacy_children.end(),
                [](const auto& child) { return child.terminal_generation != 0; }))
            throw std::invalid_argument("Legacy child result cannot carry generation proof");
    }
    d.journal_head                     = rs(v, "journal_head");
    d.event_sequence                   = ru(v, "event_sequence");
    d.effect_sequence                  = ru(v, "effect_sequence");
    d.created_at_ms                    = ri(v, "created_at_ms");
    d.updated_at_ms                    = ri(v, "updated_at_ms");
    std::optional<std::string> stored_id;
    if (v.contains("id") && v["id"].is_string()) {
        stored_id = v["id"].get<std::string>();
    }
    auto record =
        seal_parsed(schema_version, std::move(d), std::move(legacy_children), stored_id, {});
    if (identity.rule == detail::record_v3::HashRule::Shallow) {
        require_canonical_members(v, record.impl_->canonical_text_uncached(), "Stored ProgramRunRecord");
    }
    return record;
}
const std::string& ProgramRunRecord::owner_scope() const noexcept {
    return impl_->data.owner_scope;
}
const std::string& ProgramRunRecord::run_id() const noexcept {
    return impl_->data.run_id;
}
const std::string& ProgramRunRecord::program_version_id() const noexcept {
    return impl_->data.program_version_id;
}
const std::string& ProgramRunRecord::bundle_id() const noexcept {
    return impl_->data.bundle_id;
}
const std::string& ProgramRunRecord::binding_fingerprint() const noexcept {
    return impl_->data.binding_fingerprint;
}
const RunInvocation& ProgramRunRecord::invocation() const noexcept {
    return impl_->data.invocation;
}
const std::string& ProgramRunRecord::logical_run_id() const noexcept {
    return impl_->data.logical_run_id.empty() ? impl_->data.run_id : impl_->data.logical_run_id;
}
std::uint32_t ProgramRunRecord::child_depth() const noexcept {
    return impl_->data.child_depth;
}
ProgramContinuation ProgramRunRecord::continuation() const noexcept {
    return impl_->data.continuation;
}
RunBudget ProgramRunRecord::remaining_budget() const noexcept {
    return impl_->data.remaining_budget;
}
std::optional<CoreCheckpointIdentity> ProgramRunRecord::exact_checkpoint() const {
    return impl_->data.exact_checkpoint;
}
const std::optional<std::string>&
ProgramRunRecord::exact_checkpoint_content_id() const noexcept {
    return impl_->data.exact_checkpoint_content_id;
}
const std::optional<ProgramAttemptResume>& ProgramRunRecord::attempt_resume() const noexcept {
    return impl_->data.attempt_resume;
}
std::optional<json> ProgramRunRecord::settled_branches() const {
    return impl_->data.settled_branches
               ? std::optional<json>(detail::owned_json_copy(*impl_->data.settled_branches))
               : std::nullopt;
}
std::optional<ProgramPendingInput> ProgramRunRecord::pending_input() const {
    return impl_->data.pending_input;
}
std::optional<ProgramPendingEffect> ProgramRunRecord::pending_effect() const {
    return impl_->data.pending_effect;
}
std::optional<ProgramResult> ProgramRunRecord::terminal_result() const {
    return hydrated_terminal_ ? hydrated_terminal_ : impl_->data.terminal_result;
}
std::optional<ForkCompatibilityReceipt> ProgramRunRecord::fork_receipt() const {
    return impl_->data.fork_receipt;
}
const std::string& ProgramRunRecord::journal_head() const noexcept {
    return impl_->data.journal_head;
}
std::uint64_t ProgramRunRecord::event_sequence() const noexcept {
    return impl_->data.event_sequence;
}
std::uint64_t ProgramRunRecord::effect_sequence() const noexcept {
    return impl_->data.effect_sequence;
}
const std::vector<ProgramChildRecord>& ProgramRunRecord::legacy_children_for_migration() const noexcept {
    return impl_->legacy_children;
}
std::vector<ProgramChildRecord> ProgramRunRecord::snapshot_children() const {
    return snapshot_children_ ? *snapshot_children_ : std::vector<ProgramChildRecord>{};
}
ProgramRunRecord ProgramRunRecord::with_snapshot_children(std::vector<ProgramChildRecord> children) const {
    auto record = *this;
    record.snapshot_children_ =
        std::make_shared<const std::vector<ProgramChildRecord>>(std::move(children));
    return record;
}
std::int64_t ProgramRunRecord::created_at_ms() const noexcept {
    return impl_->data.created_at_ms;
}
std::int64_t ProgramRunRecord::updated_at_ms() const noexcept {
    return impl_->data.updated_at_ms;
}
const std::string& ProgramRunRecord::id() const noexcept {
    return impl_->id;
}
std::optional<std::string> ProgramRunRecord::fork_source_run_id() const {
    return impl_->data.fork_source_run_id;
}
std::optional<std::string> ProgramRunRecord::fork_source_program_version_id() const {
    return impl_->data.fork_source_program_version_id;
}
std::optional<std::string> ProgramRunRecord::fork_source_checkpoint_id() const {
    return impl_->data.fork_source_checkpoint_id;
}
std::optional<std::string> ProgramRunRecord::recorded_binding_set_fingerprint() const {
    return impl_->data.recorded_binding_set_fingerprint;
}
std::string ProgramRunRecord::serialize_canonical() const { return impl_->serialize_canonical(); }

// ---- Child relation rows and heads (#661) ----

namespace {
constexpr std::string_view RELATION_FORMAT = "neograph-program-child-relation";

struct RelationTableIdentity {
    std::uint32_t               schema_version = 0;
    detail::record_v3::HashRule rule           = detail::record_v3::HashRule::Text;
    std::string_view            preamble;
    std::string_view            domain;
};

RelationTableIdentity resolve_relation_table_identity(std::uint32_t schema_version) {
    const auto& schema = detail::record_v3::schema_data();
    const auto* fmt    = detail::record_v3::find_format(schema, RELATION_FORMAT);
    if (fmt == nullptr || !fmt->own_id || fmt->preamble.empty()) {
        throw std::logic_error("ProgramChildRelation schema lacks own_id metadata");
    }
    const auto* table = detail::record_v3::find_table(schema, fmt->code, schema_version);
    if (table == nullptr) {
        throw std::invalid_argument("Stored ProgramChildRelation schema version is unsupported");
    }
    return {schema_version, table->rule, fmt->preamble, table->domain};
}

RelationTableIdentity resolve_shallow_relation_table_identity() {
    const auto& schema = detail::record_v3::schema_data();
    const auto* fmt    = detail::record_v3::find_format(schema, RELATION_FORMAT);
    if (fmt == nullptr || !fmt->own_id || fmt->preamble.empty()) {
        throw std::logic_error("ProgramChildRelation schema lacks own_id metadata");
    }
    const detail::record_v3::FieldTable* shallow = nullptr;
    for (const auto& table : schema.tables) {
        if (table.format_code == fmt->code && table.rule == detail::record_v3::HashRule::Shallow) {
            if (shallow != nullptr) {
                throw std::logic_error("ProgramChildRelation schema declares more than one shallow table");
            }
            shallow = &table;
        }
    }
    if (shallow == nullptr) {
        throw std::logic_error("ProgramChildRelation schema lacks a shallow table");
    }
    if (shallow->storage_schema_version != ProgramChildRelation::STORAGE_SCHEMA_VERSION) {
        throw std::logic_error("ProgramChildRelation shallow table is not the version the class declares");
    }
    return {shallow->storage_schema_version, shallow->rule, fmt->preamble, shallow->domain};
}

std::string emit_relation_body(const ProgramChildRelationData& data,
                               std::uint32_t                   schema_version,
                               std::string_view                format_name,
                               bool                            shallow,
                               std::size_t&                    out_id_insert_pos) {
    detail::MeasuredCanonicalJsonWriter w(512);
    w.open_object();
    w.key("child");
    append_child_record_json(w, data.child, shallow);
    w.comma_key("format");
    w.ascii_str(format_name);
    out_id_insert_pos = w.out.size();
    w.comma_key("ordinal");
    w.u64(data.ordinal);
    w.comma_key("owner_scope");
    w.str(data.owner_scope);
    w.comma_key("parent_run_id");
    w.str(data.parent_run_id);
    w.comma_key("row_version");
    w.u64(data.row_version);
    w.comma_key("storage_schema_version");
    w.u64(schema_version);
    w.close_object();
    return std::move(w.out);
}

std::string shallow_relation_body_bytes(const ProgramChildRelationData& data,
                                        std::uint32_t                   schema_version) {
    const auto& schema = detail::record_v3::schema_data();
    const auto* fmt    = detail::record_v3::find_format(schema, RELATION_FORMAT);
    if (fmt == nullptr || schema.format_member.empty() || fmt->version_member.empty()) {
        throw std::logic_error("ProgramChildRelation schema lacks envelope metadata");
    }
    if (schema.format_member == "format" && fmt->version_member == "storage_schema_version") {
        std::size_t unused = 0;
        return emit_relation_body(data, schema_version, fmt->format, true, unused);
    }
    Builder j;
    detail::MeasuredCanonicalJsonWriter cw(256);
    append_child_record_json(cw, data.child, true);
    auto* value = j.object({{schema.format_member, j.make(fmt->format)},
                            {fmt->version_member, j.make(schema_version)},
                            {"owner_scope", j.make(data.owner_scope)},
                            {"parent_run_id", j.make(data.parent_run_id)},
                            {"ordinal", j.make(data.ordinal)},
                            {"row_version", j.make(data.row_version)},
                            {"child", j.make(detail::parse_json_strict(cw.out))}});
    return detail::canonical_json_bytes(std::move(j).finish(value));
}

bool relation_child_is_open(ProgramChildState state) noexcept {
    return state == ProgramChildState::Publishing || state == ProgramChildState::Dispatched;
}

void validate_relation(const ProgramChildRelationData& d) {
    if (d.owner_scope.empty())
        throw std::invalid_argument("Program child relation owner_scope must not be empty");
    detail::validate_utf8(d.owner_scope);
    detail::validate_token(d.parent_run_id, "Program child relation parent run_id");
    if (d.row_version == 0)
        throw std::invalid_argument("Program child relation row version must be positive");
    if (d.child.child_run_id == d.parent_run_id)
        throw std::invalid_argument("Program child relation cannot name its parent as the child");
    if (d.child.invocation.parent_run_id != d.parent_run_id || d.child.invocation.child_depth == 0)
        throw std::invalid_argument("Program child relation invocation does not bind its parent");
    validate_child_shape(d.child);
}

void validate_relation_head(const ProgramChildRelationHeadData& d) {
    if (d.owner_scope.empty())
        throw std::invalid_argument("Program child relation head owner_scope must not be empty");
    detail::validate_utf8(d.owner_scope);
    detail::validate_token(d.parent_run_id, "Program child relation head parent run_id");
    if (d.open_count > d.count)
        throw std::invalid_argument("Program child relation head counts more open rows than rows");
    if (d.epoch < d.count)
        throw std::invalid_argument("Program child relation head epoch is below its row count");
    if (d.closed == d.closed_by.empty())
        throw std::invalid_argument("Program child relation head closed state and closer disagree");
    if (d.committed_budget.max_concurrency != 0 || d.committed_budget.max_child_depth != 0 ||
        d.committed_budget.max_node_retries)
        throw std::invalid_argument("Program child relation head holds only permanent budget");
    if (d.count == 0 && (d.open_count != 0 || d.committed_budget != RunBudget{}))
        throw std::invalid_argument("Program child relation head without rows commits nothing");
}
}  // namespace

struct ProgramChildRelation::Impl {
    Impl(ProgramChildRelationData     value,
         std::uint32_t                version,
         const RelationTableIdentity& identity)
        : data(std::move(value)), storage_schema_version(version) {
        if (identity.rule == detail::record_v3::HashRule::Shallow) {
            const auto body_bytes =
                shallow_relation_body_bytes(data, storage_schema_version);
            id = detail::sha256_identity(identity.preamble, identity.domain, body_bytes);
            return;
        }
        std::size_t id_pos = 0;
        auto        body   = emit_relation_body(
            data, storage_schema_version, RELATION_FORMAT, false, id_pos);
        id = detail::sha256_identity(identity.preamble, identity.domain, body);
        detail::insert_canonical_id_member(body, id_pos, id);
        if (body.capacity() - body.size() > body.size()) body.shrink_to_fit();
        canonical_bytes = std::move(body);
    }
    Impl(ProgramChildRelationData value,
         std::uint32_t            version,
         std::string              verified_id,
         std::string              verified_canonical_bytes)
        : data(std::move(value)),
          storage_schema_version(version),
          id(std::move(verified_id)),
          canonical_bytes(std::move(verified_canonical_bytes)) {}

    std::string build_full_canonical() const {
        std::size_t id_pos = 0;
        auto        body   = emit_relation_body(
            data, storage_schema_version, RELATION_FORMAT, false, id_pos);
        detail::insert_canonical_id_member(body, id_pos, id);
        if (body.capacity() - body.size() > body.size()) body.shrink_to_fit();
        return body;
    }

    const std::string& canonical_bytes_ref() const {
        std::call_once(canonical_once, [this]() {
            if (!canonical_bytes.empty()) return;
            canonical_bytes = build_full_canonical();
        });
        return canonical_bytes;
    }

    std::string serialize_canonical() const { return canonical_bytes_ref(); }

    // The canonical text, built again at every call and kept nowhere.
    std::string canonical_text_uncached() const {
        if (!canonical_bytes.empty()) return canonical_bytes;
        return build_full_canonical();
    }

    ProgramChildRelationData data;
    std::uint32_t            storage_schema_version = ProgramChildRelation::MIN_STORAGE_SCHEMA_VERSION;
    std::string              id;
    mutable std::once_flag   canonical_once;
    mutable std::string      canonical_bytes;
};

ProgramChildRelation::ProgramChildRelation(std::shared_ptr<const Impl> impl) : impl_(std::move(impl)) {}

std::string serialize_program_child_record(const ProgramChildRecord& child) {
    validate_child_shape(child);
    detail::MeasuredCanonicalJsonWriter w(256);
    append_child_record_json(w, child, false);
    if (w.out.capacity() - w.out.size() > w.out.size()) w.out.shrink_to_fit();
    return std::move(w.out);
}

ProgramChildRecord parse_program_child_record(std::string_view stored_bytes) {
    auto child = parse_child(detail::parse_json_strict(stored_bytes));
    validate_child_shape(child);
    return child;
}

ProgramChildRelation ProgramChildRelation::create(ProgramChildRelationData data,
                                                  IdentityRule             rule) {
    if (rule != IdentityRule::Text && rule != IdentityRule::Shallow) {
        throw std::invalid_argument("Unsupported ProgramChildRelation identity rule");
    }
    validate_relation(data);
    const auto identity = (rule == IdentityRule::Shallow)
                              ? resolve_shallow_relation_table_identity()
                              : resolve_relation_table_identity(MIN_STORAGE_SCHEMA_VERSION);
    return ProgramChildRelation(
        std::make_shared<const Impl>(std::move(data), identity.schema_version, identity));
}

ProgramChildRelation ProgramChildRelation::seal_parsed(
    std::uint32_t                   storage_schema_version,
    ProgramChildRelationData        data,
    std::optional<std::string_view> stored_id,
    std::string                     canonical_bytes) {
    if (storage_schema_version < MIN_STORAGE_SCHEMA_VERSION ||
        storage_schema_version > STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored ProgramChildRelation schema version is unsupported");
    }
    const auto identity = resolve_relation_table_identity(storage_schema_version);
    validate_relation(data);
    if (!stored_id.has_value())
        throw std::invalid_argument("Program run record field 'id' must be a string");
    if (!canonical_bytes.empty()) {
        return ProgramChildRelation(std::make_shared<const Impl>(
            std::move(data), storage_schema_version, std::string(*stored_id),
            std::move(canonical_bytes)));
    }
    auto impl = std::make_shared<const Impl>(std::move(data), storage_schema_version, identity);
    if (impl->id != *stored_id)
        throw std::invalid_argument("Stored ProgramChildRelation id does not match canonical body");
    return ProgramChildRelation(std::move(impl));
}

ProgramChildRelation ProgramChildRelation::parse(std::string_view stored_bytes) {
    json v;
    try {
        v = detail::parse_json_strict(stored_bytes);
    } catch (const std::exception& e) {
        throw std::invalid_argument(std::string("Invalid stored ProgramChildRelation JSON: ") + e.what());
    }
    if (!v.is_object() || rs(v, "format") != RELATION_FORMAT)
        throw std::invalid_argument("Stored ProgramChildRelation has unknown format");
    const auto schema_version = r32(v, "storage_schema_version");
    if (schema_version < MIN_STORAGE_SCHEMA_VERSION || schema_version > STORAGE_SCHEMA_VERSION)
        throw std::invalid_argument("Stored ProgramChildRelation schema version is unsupported");
    const auto identity = resolve_relation_table_identity(schema_version);
    detail::reject_unknown_fields(v, "Stored ProgramChildRelation",
                                  {"format", "storage_schema_version", "id", "owner_scope",
                                   "parent_run_id", "ordinal", "row_version", "child"});
    ProgramChildRelationData d;
    d.owner_scope   = rs(v, "owner_scope");
    d.parent_run_id = rs(v, "parent_run_id");
    d.ordinal       = ru(v, "ordinal");
    d.row_version   = ru(v, "row_version");
    d.child =
        parse_child(rv(v, "child"), identity.rule == detail::record_v3::HashRule::Shallow);
    std::optional<std::string> stored_id;
    if (v.contains("id") && v["id"].is_string()) {
        stored_id = v["id"].get<std::string>();
    }
    auto relation = seal_parsed(schema_version, std::move(d), stored_id, {});
    if (identity.rule == detail::record_v3::HashRule::Shallow) {
        require_canonical_members(v, relation.impl_->canonical_text_uncached(), "Stored ProgramChildRelation");
    }
    return relation;
}

ProgramChildRelation detail::ChildRelationAccess::seal_parsed(
    std::uint32_t                   storage_schema_version,
    ProgramChildRelationData        data,
    std::optional<std::string_view> stored_id,
    std::string                     canonical_bytes) {
    return ProgramChildRelation::seal_parsed(storage_schema_version, std::move(data), stored_id,
                                             std::move(canonical_bytes));
}
std::string_view detail::ChildRelationAccess::canonical_bytes(
    const ProgramChildRelation& relation) {
    return relation.impl_->canonical_bytes_ref();
}

const ProgramChildRelationData& ProgramChildRelation::data() const noexcept { return impl_->data; }
const std::string& ProgramChildRelation::owner_scope() const noexcept { return impl_->data.owner_scope; }
const std::string& ProgramChildRelation::parent_run_id() const noexcept { return impl_->data.parent_run_id; }
const std::string& ProgramChildRelation::child_run_id() const noexcept {
    return impl_->data.child.child_run_id;
}
std::uint64_t ProgramChildRelation::ordinal() const noexcept { return impl_->data.ordinal; }
std::uint64_t ProgramChildRelation::row_version() const noexcept { return impl_->data.row_version; }
const ProgramChildRecord& ProgramChildRelation::child() const noexcept { return impl_->data.child; }
ProgramRunRecord with_child_relations(const ProgramRunRecord& record, const std::vector<ProgramChildRelation>& rows) {
    std::vector<ProgramChildRecord> children;
    children.reserve(rows.size());
    for (const auto& row : rows) children.push_back(row.child());
    return record.with_snapshot_children(std::move(children));
}
bool ProgramChildRelation::is_open() const noexcept {
    return relation_child_is_open(impl_->data.child.state);
}
const std::string& ProgramChildRelation::id() const noexcept { return impl_->id; }
std::string ProgramChildRelation::serialize_canonical() const { return impl_->serialize_canonical(); }

struct ProgramChildRelationHead::Impl {
    explicit Impl(ProgramChildRelationHeadData value) : data(std::move(value)) {
        detail::MeasuredCanonicalJsonWriter w(512);
        w.open_object();
        w.key("closed");
        w.boolean(data.closed);
        w.comma_key("closed_by");
        w.str(data.closed_by);
        w.comma_key("committed_budget");
        detail::append_canonical_budget(w, data.committed_budget);
        w.comma_key("count");
        w.u64(data.count);
        w.comma_key("epoch");
        w.u64(data.epoch);
        w.comma_key("format");
        w.ascii_str(detail::kChildRelationHeadFormat);
        const std::size_t id_pos = w.out.size();
        w.comma_key("open_count");
        w.u64(data.open_count);
        w.comma_key("owner_scope");
        w.str(data.owner_scope);
        w.comma_key("parent_run_id");
        w.str(data.parent_run_id);
        w.comma_key("storage_schema_version");
        w.u64(STORAGE_SCHEMA_VERSION);
        w.close_object();

        id = detail::sha256_identity("program-child-relation-head/v1", w.out);
        detail::insert_canonical_id_member(w.out, id_pos, id);
        if (w.out.capacity() - w.out.size() > w.out.size()) w.out.shrink_to_fit();
        canonical_bytes = std::move(w.out);
    }
    Impl(ProgramChildRelationHeadData value,
         std::string                  verified_id,
         std::string                  verified_canonical_bytes)
        : data(std::move(value)),
          id(std::move(verified_id)),
          canonical_bytes(std::move(verified_canonical_bytes)) {}
    ProgramChildRelationHeadData data;
    std::string                  id;
    std::string                  canonical_bytes;
};

ProgramChildRelationHead::ProgramChildRelationHead(std::shared_ptr<const Impl> impl)
    : impl_(std::move(impl)) {}

ProgramChildRelationHead ProgramChildRelationHead::empty(std::string_view owner_scope,
                                                         std::string_view parent_run_id) {
    ProgramChildRelationHeadData data;
    data.owner_scope   = std::string(owner_scope);
    data.parent_run_id = std::string(parent_run_id);
    return create(std::move(data));
}

ProgramChildRelationHead ProgramChildRelationHead::create(ProgramChildRelationHeadData data) {
    validate_relation_head(data);
    return ProgramChildRelationHead(std::make_shared<const Impl>(std::move(data)));
}

ProgramChildRelationHead ProgramChildRelationHead::seal_parsed(
    std::uint32_t                   storage_schema_version,
    ProgramChildRelationHeadData    data,
    std::optional<std::string_view> stored_id,
    std::string                     canonical_bytes) {
    if (storage_schema_version != STORAGE_SCHEMA_VERSION)
        throw std::invalid_argument("Stored ProgramChildRelationHead schema version is unsupported");
    validate_relation_head(data);
    if (!stored_id.has_value())
        throw std::invalid_argument("Program run record field 'id' must be a string");
    if (!canonical_bytes.empty()) {
        return ProgramChildRelationHead(std::make_shared<const Impl>(
            std::move(data), std::string(*stored_id), std::move(canonical_bytes)));
    }
    auto impl = std::make_shared<const Impl>(std::move(data));
    if (impl->id != *stored_id)
        throw std::invalid_argument("Stored ProgramChildRelationHead id does not match canonical body");
    return ProgramChildRelationHead(std::move(impl));
}

ProgramChildRelationHead ProgramChildRelationHead::parse(std::string_view stored_bytes) {
    json v;
    try {
        v = detail::parse_json_strict(stored_bytes);
    } catch (const std::exception& e) {
        throw std::invalid_argument(std::string("Invalid stored ProgramChildRelationHead JSON: ") +
                                    e.what());
    }
    if (!v.is_object() || rs(v, "format") != detail::kChildRelationHeadFormat)
        throw std::invalid_argument("Stored ProgramChildRelationHead has unknown format");
    const auto storage_schema_version = r32(v, "storage_schema_version");
    if (storage_schema_version != STORAGE_SCHEMA_VERSION)
        throw std::invalid_argument("Stored ProgramChildRelationHead schema version is unsupported");
    detail::reject_unknown_fields(v, "Stored ProgramChildRelationHead",
                                  {"format", "storage_schema_version", "id", "owner_scope",
                                   "parent_run_id", "epoch", "count", "open_count",
                                   "committed_budget", "closed", "closed_by"});
    ProgramChildRelationHeadData d;
    d.owner_scope      = rs(v, "owner_scope");
    d.parent_run_id    = rs(v, "parent_run_id");
    d.epoch            = ru(v, "epoch");
    d.count            = ru(v, "count");
    d.open_count       = ru(v, "open_count");
    d.committed_budget = db(rv(v, "committed_budget"));
    if (!rv(v, "closed").is_boolean())
        throw std::invalid_argument("Program child relation head field 'closed' must be a boolean");
    d.closed    = rv(v, "closed").get<bool>();
    d.closed_by = rs(v, "closed_by");
    std::optional<std::string> stored_id;
    if (v.contains("id") && v["id"].is_string()) {
        stored_id = v["id"].get<std::string>();
    }
    return seal_parsed(storage_schema_version, std::move(d), stored_id, {});
}

ProgramChildRelationHead detail::ChildRelationHeadAccess::seal_parsed(
    std::uint32_t                   storage_schema_version,
    ProgramChildRelationHeadData    data,
    std::optional<std::string_view> stored_id,
    std::string                     canonical_bytes) {
    return ProgramChildRelationHead::seal_parsed(storage_schema_version, std::move(data),
                                                 stored_id, std::move(canonical_bytes));
}
std::string_view detail::ChildRelationHeadAccess::canonical_bytes(
    const ProgramChildRelationHead& head) noexcept {
    return head.impl_->canonical_bytes;
}

const ProgramChildRelationHeadData& ProgramChildRelationHead::data() const noexcept {
    return impl_->data;
}
std::uint64_t ProgramChildRelationHead::epoch() const noexcept { return impl_->data.epoch; }
std::uint64_t ProgramChildRelationHead::count() const noexcept { return impl_->data.count; }
std::uint64_t ProgramChildRelationHead::open_count() const noexcept { return impl_->data.open_count; }
const RunBudget& ProgramChildRelationHead::committed_budget() const noexcept {
    return impl_->data.committed_budget;
}
bool ProgramChildRelationHead::closed() const noexcept { return impl_->data.closed; }
const std::string& ProgramChildRelationHead::id() const noexcept { return impl_->id; }
std::string ProgramChildRelationHead::serialize_canonical() const { return impl_->canonical_bytes; }

std::string_view to_string(ProgramChildRelationRefusal refusal) noexcept {
    switch (refusal) {
        case ProgramChildRelationRefusal::None: return "none";
        case ProgramChildRelationRefusal::ParentAbsent: return "parent_absent";
        case ProgramChildRelationRefusal::ParentNotRunning: return "parent_not_running";
        case ProgramChildRelationRefusal::FenceMismatch: return "fence_mismatch";
        case ProgramChildRelationRefusal::Closed: return "closed";
        case ProgramChildRelationRefusal::RowConflict: return "row_conflict";
        case ProgramChildRelationRefusal::RowMissing: return "row_missing";
        case ProgramChildRelationRefusal::RowVersionMismatch: return "row_version_mismatch";
        case ProgramChildRelationRefusal::InvalidTransition: return "invalid_transition";
        case ProgramChildRelationRefusal::BudgetExceeded: return "budget_exceeded";
        case ProgramChildRelationRefusal::ResultUnbound: return "result_unbound";
        case ProgramChildRelationRefusal::Invalid: return "invalid";
    }
    return "unknown";
}

}  // namespace neograph::program
