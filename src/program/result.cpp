#include <neograph/program/result.h>
#include <neograph/provider_outcome_codec.h>

#include "canonical_json.h"
#include "monetary.h"
#include "node_retry_budget.h"
#include "provider_failure.h"
#include "record_v3_schema.h"
#include "record_v3_typed.h"
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace neograph::program {
namespace {
constexpr std::string_view RESULT_FORMAT = "neograph-program-result";
constexpr std::uint32_t RESULT_SCHEMA_VERSION = ProgramResult::STORAGE_SCHEMA_VERSION;

std::string require_string(const json& v, std::string_view key) {
    const std::string k(key);
    if (!v.contains(k) || !v[k].is_string()) throw std::invalid_argument("Program result field '" + k + "' must be a string");
    return v[k].get<std::string>();
}
std::uint64_t require_u64(const json& v, std::string_view key) {
    const std::string k(key);
    if (!v.contains(k) || !v[k].is_number_unsigned()) throw std::invalid_argument("Program result field '" + k + "' must be unsigned");
    return v[k].get<std::uint64_t>();
}
bool operation_id_matches_result(std::string_view result_operation,
                                 std::string_view failure_operation) noexcept {
    if (failure_operation == result_operation) return true;
    return failure_operation.size() > result_operation.size() + 1 &&
           failure_operation.compare(0, result_operation.size(), result_operation) == 0 &&
           failure_operation[result_operation.size()] == '.';
}
std::uint32_t require_u32(const json& v, std::string_view key) {
    const auto n = require_u64(v, key);
    if (n > std::numeric_limits<std::uint32_t>::max()) throw std::invalid_argument("Program result integer exceeds uint32 range");
    return static_cast<std::uint32_t>(n);
}
json require_value(const json& v, std::string_view key) {
    const std::string k(key);
    if (!v.contains(k)) throw std::invalid_argument("Program result requires field '" + k + "'");
    return v[k];
}
json encode_budget(const RunBudget& b) {
    auto encoded = json{{"wall_time_ms", b.wall_time_ms}, {"model_tokens", b.model_tokens}, {"monetary_microunits", b.monetary_microunits}, {"max_concurrency", b.max_concurrency}, {"max_program_operations", b.max_program_operations}, {"max_core_steps", b.max_core_steps}, {"max_dynamic_compiles", b.max_dynamic_compiles}, {"max_child_depth", b.max_child_depth}, {"max_total_children", b.max_total_children}};
    detail::encode_node_retries(encoded, b);
    return encoded;
}
RunBudget parse_budget(const json& v) {
    if (!v.is_object()) throw std::invalid_argument("Program result budget must be an object");
    detail::reject_unknown_fields(v, "Program result budget", {"wall_time_ms", "model_tokens", "monetary_microunits", "max_concurrency", "max_program_operations", "max_core_steps", "max_dynamic_compiles", "max_child_depth", "max_total_children", "max_node_retries"});
    RunBudget budget{require_u64(v,"wall_time_ms"), require_u64(v,"model_tokens"), require_u64(v,"monetary_microunits"), require_u32(v,"max_concurrency"), require_u64(v,"max_program_operations"), require_u64(v,"max_core_steps"), require_u64(v,"max_dynamic_compiles"), require_u32(v,"max_child_depth"), require_u64(v,"max_total_children")};
    budget.max_node_retries = detail::decode_node_retries(v);
    return budget;
}
json encode_usage(const ProgramUsage& u) {
    auto encoded = json{{"wall_time_ms",u.wall_time_ms},{"model_tokens",u.model_tokens},{"monetary_microunits",u.monetary_microunits},{"program_operations",u.program_operations},{"core_steps",u.core_steps},{"peak_concurrency",u.peak_concurrency}};
    detail::encode_node_retry_usage(encoded, u);
    return encoded;
}
ProgramUsage parse_usage(const json& v) {
    if (!v.is_object()) throw std::invalid_argument("Program result usage must be an object");
    detail::reject_unknown_fields(v,"Program result usage",{"wall_time_ms","model_tokens","monetary_microunits","program_operations","core_steps","peak_concurrency","node_retries"});
    ProgramUsage usage{require_u64(v,"wall_time_ms"),require_u64(v,"model_tokens"),require_u64(v,"monetary_microunits"),require_u64(v,"program_operations"),require_u64(v,"core_steps"),require_u32(v,"peak_concurrency")};
    usage.node_retries = detail::decode_node_retry_usage(v);
    return usage;
}
json encode_provider_authority(const UsageAccumulator::AuthoritySnapshot& authority) {
    return json{{"charged", authority.charged}, {"reserved", authority.reserved},
                {"provider_effects", authority.provider_effects},
                {"reports", provider_codec::encode_usage(authority.reports)},
                {"has_report", authority.has_report}};
}
detail::ParsedProviderBudgetAuthority parse_raw_provider_authority(const json& value) {
    if (!value.is_object())
        throw std::invalid_argument("Program provider budget authority must be an object");
    detail::reject_unknown_fields(value, "Program provider budget authority",
                                  {"charged", "reserved", "provider_effects", "reports", "has_report"});
    detail::ParsedProviderBudgetAuthority authority;
    authority.charged = require_u64(value, "charged");
    authority.reserved = require_u64(value, "reserved");
    const auto& effects = require_value(value, "provider_effects");
    const auto& has_report = require_value(value, "has_report");
    if (!effects.is_array() || !has_report.is_boolean())
        throw std::invalid_argument("Program provider budget authority field types are invalid");
    for (const auto& effect : effects) {
        if (!effect.is_string())
            throw std::invalid_argument("Program provider effect identity must be a string");
        authority.provider_effects.push_back(effect.get<std::string>());
    }
    authority.reports = require_value(value, "reports");
    authority.has_report = has_report.get<bool>();
    return authority;
}
json encode_checkpoint(const CoreCheckpointIdentity& c) { return json{{"core_name",c.core_name},{"core_generation_id",c.core_generation_id},{"core_thread_id",c.core_thread_id},{"checkpoint_id",c.checkpoint_id},{"checkpoint_schema_version",c.checkpoint_schema_version}}; }
CoreCheckpointIdentity parse_checkpoint(const json& v) {
    if (!v.is_object()) throw std::invalid_argument("Program result checkpoint must be an object");
    detail::reject_unknown_fields(v,"Program result checkpoint",{"core_name","core_generation_id","core_thread_id","checkpoint_id","checkpoint_schema_version"});
    return {require_string(v,"core_name"),require_string(v,"core_generation_id"),require_string(v,"core_thread_id"),require_string(v,"checkpoint_id"),require_u32(v,"checkpoint_schema_version")};
}
json encode_interrupt(const ProgramInterrupt& i) {
    return json{{"core_node", i.core_node},
                {"value", i.value},
                {"pending_input",
                 i.pending_input
                     ? detail::ProgramPendingAccess::input_to_json(*i.pending_input)
                     : json(nullptr)},
                {"pending_effect",
                 i.pending_effect
                     ? detail::ProgramPendingAccess::effect_to_json(*i.pending_effect)
                     : json(nullptr)}};
}
ProgramInterrupt parse_interrupt(const json& v) {
    if (!v.is_object()) throw std::invalid_argument("Program result interrupt must be an object");
    detail::reject_unknown_fields(
        v, "Program result interrupt",
        {"core_node", "value", "pending_input", "pending_effect"});
    ProgramInterrupt parsed{require_string(v, "core_node"), require_value(v, "value")};
    const auto& pending_input  = require_value(v, "pending_input");
    const auto& pending_effect = require_value(v, "pending_effect");
    if (!pending_input.is_null()) {
        parsed.pending_input = detail::ProgramPendingAccess::parse_input_json(pending_input);
    }
    if (!pending_effect.is_null()) {
        parsed.pending_effect = detail::ProgramPendingAccess::parse_effect_json(pending_effect);
    }
    return parsed;
}
json encode_failure(const ProgramFailure& f) { return json{{"code",f.code},{"message",f.message},{"operation_id",f.operation_id},{"core_node",f.core_node},{"attempts",f.attempts},{"witness",f.witness}}; }
ProgramFailure parse_failure(const json& v) { if (!v.is_object()) throw std::invalid_argument("Program result failure must be an object"); detail::reject_unknown_fields(v,"Program result failure",{"code","message","operation_id","core_node","attempts","witness"}); return {require_string(v,"code"),require_string(v,"message"),require_string(v,"operation_id"),require_string(v,"core_node"),require_u32(v,"attempts"),require_value(v,"witness")}; }

json provider_failure_custody(const ProgramResultData& data, std::string_view owner) {
    return detail::provider_failure_custody(owner, data.run_id, data.program_version_id,
                                          data.bundle_id, data.failure->operation_id, data.attempt);
}

bool has_stored_provider_outcome(const ProgramFailure& failure) {
    return failure.witness.is_object() && failure.witness.contains("provider_outcome");
}
void validate_checkpoint(const CoreCheckpointIdentity& c) {
    detail::validate_token(c.core_name,"Program result checkpoint core_name");
    if (!detail::is_sha256_identity(c.core_generation_id)) throw std::invalid_argument("Program result checkpoint core_generation_id must be a sha256 identity");
    detail::validate_token(c.core_thread_id,"Program result checkpoint core_thread_id"); detail::validate_token(c.checkpoint_id,"Program result checkpoint checkpoint_id");
    if (c.checkpoint_schema_version == 0) throw std::invalid_argument("Program result checkpoint schema version must be positive");
}
void validate_data(const ProgramResultData& d) {
    detail::validate_token(d.run_id,"Program result run_id");
    if (!detail::is_sha256_identity(d.program_version_id) || !detail::is_sha256_identity(d.bundle_id)) throw std::invalid_argument("Program result version and bundle ids must be sha256 identities");
    detail::validate_token(d.operation_id,"Program result operation_id"); if (d.attempt == 0) throw std::invalid_argument("Program result attempt must be positive"); if (d.checkpoint) validate_checkpoint(*d.checkpoint);
    if (d.interrupt) {
        detail::validate_token(d.interrupt->core_node, "Program result interrupt core_node");
        if (d.interrupt->pending_input && d.interrupt->pending_effect) {
            throw std::invalid_argument(
                "Program result interrupt cannot contain both pending input and effect");
        }
        if (d.interrupt->pending_input) {
            if (d.interrupt->core_node != d.interrupt->pending_input->core_node() ||
                d.interrupt->value !=
                    d.interrupt->pending_input->core_interrupt_value()) {
                throw std::invalid_argument(
                    "Program interrupt projection disagrees with pending input");
            }
        }
        if (d.interrupt->pending_effect) {
            if (d.interrupt->core_node != d.interrupt->pending_effect->core_node() ||
                d.interrupt->value !=
                    d.interrupt->pending_effect->core_interrupt_value()) {
                throw std::invalid_argument(
                    "Program interrupt projection disagrees with pending effect");
            }
        }
    }
    if (d.status == ProgramTerminalStatus::Interrupted) {
        const bool awaiting_input =
            d.interrupt && d.interrupt->pending_input &&
            d.interrupt->pending_input->state() == ProgramPendingState::Awaiting;
        const bool awaiting_effect =
            d.interrupt && d.interrupt->pending_effect &&
            d.interrupt->pending_effect->state() == ProgramPendingState::Awaiting;
        if (awaiting_input == awaiting_effect) {
            throw std::invalid_argument(
                "Interrupted Program result requires exactly one awaiting pending value");
        }
    } else if (d.status == ProgramTerminalStatus::AmbiguousEffect) {
        if (!d.interrupt || d.interrupt->pending_input ||
            !d.interrupt->pending_effect ||
            d.interrupt->pending_effect->state() != ProgramPendingState::Ambiguous) {
            throw std::invalid_argument(
                "Ambiguous Program result requires one ambiguous pending effect");
        }
    } else if (d.interrupt) {
        throw std::invalid_argument(
            "Only interrupted or ambiguous Program results may contain an interrupt");
    }
    if (d.failure) {
        detail::validate_token(d.failure->code, "Program result failure code");
        detail::validate_token(d.failure->operation_id, "Program result failure operation_id");
        if (!operation_id_matches_result(d.operation_id, d.failure->operation_id))
            throw std::invalid_argument("Program result failure operation_id does not match result");
        if (has_stored_provider_outcome(*d.failure) && d.failure->provider_outcome) {
            const auto encoded = d.failure->witness.at("provider_outcome");
            const auto observed = provider_codec::observe_outcome(*d.failure->provider_outcome);
            if (!encoded.contains("native_archive_reference") || encoded.size() != observed.size() + 1)
                throw std::invalid_argument("Program provider failure evidence differs from its outcome");
            for (const auto& [key, field] : observed.items())
                if (!encoded.contains(key) || encoded.at(key) != field)
                    throw std::invalid_argument("Program provider failure evidence differs from its outcome");
        }
    }
    for (const auto& node : d.execution_trace) detail::validate_token(node,"Program result execution trace node");
    for (const auto& record : d.monetary_records) detail::validate_monetary_record(record);
    if (d.provider_budget_authority) {
        const auto& authority = *d.provider_budget_authority;
        const auto maximum = std::numeric_limits<std::uint64_t>::max();
        const auto committed = authority.reserved > maximum - authority.charged
            ? maximum : authority.charged + authority.reserved;
        if (committed != d.usage.model_tokens)
            throw std::invalid_argument("Program provider authority differs from committed model usage");
        if (!std::is_sorted(authority.provider_effects.begin(), authority.provider_effects.end()) ||
            std::adjacent_find(authority.provider_effects.begin(), authority.provider_effects.end()) !=
                authority.provider_effects.end())
            throw std::invalid_argument("Program provider authority effect identities are not canonical");
        for (const auto& effect : authority.provider_effects)
            detail::validate_token(effect, "Program provider effect identity");
    }
}
json result_body(const ProgramResultData& d) {
    auto body = json{{"format",std::string(RESULT_FORMAT)},{"storage_schema_version",RESULT_SCHEMA_VERSION},{"status",std::string(to_string(d.status))},{"run_id",d.run_id},{"program_version_id",d.program_version_id},{"bundle_id",d.bundle_id},{"operation_id",d.operation_id},{"attempt",d.attempt},{"output",d.output},{"usage",encode_usage(d.usage)},{"remaining_budget",encode_budget(d.remaining_budget)},{"checkpoint",d.checkpoint ? encode_checkpoint(*d.checkpoint) : json(nullptr)},{"interrupt",d.interrupt ? encode_interrupt(*d.interrupt) : json(nullptr)},{"failure",d.failure ? encode_failure(*d.failure) : json(nullptr)},{"execution_trace",d.execution_trace},
                {"provider_budget_authority", d.provider_budget_authority
                    ? encode_provider_authority(*d.provider_budget_authority) : json(nullptr)}};
    // Absent unless a call was priced, so results without priced calls keep
    // their bytes and ids (#372).
    if (!d.monetary_records.empty()) {
        json records = json::array();
        for (const auto& record : d.monetary_records)
            records.push_back(detail::encode_monetary_record(record));
        body["monetary_records"] = std::move(records);
    }
    return body;
}
}  // namespace

std::string_view to_string(ProgramTerminalStatus s) noexcept { switch (s) { case ProgramTerminalStatus::Completed:return "completed"; case ProgramTerminalStatus::Interrupted:return "interrupted"; case ProgramTerminalStatus::Cancelled:return "cancelled"; case ProgramTerminalStatus::BudgetExhausted:return "budget_exhausted"; case ProgramTerminalStatus::TimedOut:return "timed_out"; case ProgramTerminalStatus::Failed:return "failed"; case ProgramTerminalStatus::AmbiguousEffect:return "ambiguous_effect"; case ProgramTerminalStatus::CheckpointIncompatible:return "checkpoint_incompatible"; } return "unknown"; }
ProgramTerminalStatus program_terminal_status_from_string(std::string_view v) { if(v=="completed")return ProgramTerminalStatus::Completed; if(v=="interrupted")return ProgramTerminalStatus::Interrupted; if(v=="cancelled")return ProgramTerminalStatus::Cancelled; if(v=="budget_exhausted")return ProgramTerminalStatus::BudgetExhausted; if(v=="timed_out")return ProgramTerminalStatus::TimedOut; if(v=="failed")return ProgramTerminalStatus::Failed; if(v=="ambiguous_effect")return ProgramTerminalStatus::AmbiguousEffect; if(v=="checkpoint_incompatible")return ProgramTerminalStatus::CheckpointIncompatible; throw std::invalid_argument("Unknown Program terminal status: "+std::string(v)); }

struct ProgramResult::Impl {
    Impl(ProgramResultData value, bool cache_canonical, bool durable = true,
         std::optional<std::string> verified_canonical = std::nullopt)
        : data(std::move(value)), persistable(durable) {
        auto body             = result_body(data);
        if (!persistable) {
            // Full observations bind the transient identity only. This value
            // can never serialize or restore a projected native authority.
            body["failure"]["witness"]["unpublished_provider_outcome"] =
                provider_codec::observe_outcome(*data.failure->provider_outcome);
            id = detail::sha256_identity(
                "program-result-unpublished/v1", detail::canonical_json_bytes(body));
            return;
        }
        const auto body_bytes = detail::canonical_json_bytes(body);
        id = detail::sha256_identity("program-result/v2", body_bytes);
        if (verified_canonical) {
            canonical_bytes = std::move(verified_canonical);
        } else if (cache_canonical) {
            body["id"] = id;
            canonical_bytes = detail::canonical_json_bytes(body);
        }
    }

    const std::string& canonical_bytes_ref() const {
        if (!persistable) {
            throw std::runtime_error("Program provider evidence lacks durable native custody");
        }
        if (!canonical_bytes) {
            throw std::logic_error("ProgramResult lacks cached canonical bytes");
        }
        return *canonical_bytes;
    }

    ProgramResultData          data;
    std::string                id;
    std::optional<std::string> canonical_bytes;
    bool                       persistable = true;
};

ProgramResult::ProgramResult(std::shared_ptr<const Impl> impl) : impl_(std::move(impl)) {}

ProgramResult::ProgramResult()
    : impl_(std::make_shared<const Impl>(
          ConstructionData{ProgramTerminalStatus::Failed,
                           "",
                           "",
                           "",
                           "root",
                           0,
                           json::object(),
                           {},
                           {},
                           std::nullopt,
                           std::nullopt,
                           ProgramFailure{"P_RESULT_EMPTY",
                                          "Empty Program result",
                                          "root",
                                          "",
                                          0,
                                          json::object()},
                           {}},
          false)) {}
ProgramResult::ProgramResult(ConstructionData d, bool persistable)
    : impl_(std::make_shared<const Impl>(std::move(d), persistable, persistable)) {}
ProgramResult ProgramResult::create(ProgramResultData d) {
    if (d.failure && d.failure->provider_outcome) {
        if (!d.failure->witness.is_object())
            throw std::invalid_argument("Provider failure witness must be an object");
        // Public creation admits portable owned data only. A supplied witness
        // never substitutes for authenticating the actual native outcome.
        d.failure->witness["provider_outcome"] =
            provider_codec::encode_outcome(*d.failure->provider_outcome);
        if (d.failure->witness.contains("provider_outcome_custody"))
            throw std::invalid_argument("Public provider evidence cannot claim host custody");
    } else if (d.failure && has_stored_provider_outcome(*d.failure)) {
        const auto& encoded = d.failure->witness.at("provider_outcome");
        if (!encoded.at("native_archive_reference").is_null())
            throw std::invalid_argument("Native provider evidence requires host archive materialization");
        d.failure->provider_outcome = provider_codec::decode_outcome(encoded);
    }
    validate_data(d);
    return ProgramResult(std::move(d));
}

namespace detail {

ProgramResult ProgramResultAccess::seal_parsed(
    ParsedResultFields raw, std::optional<std::string> verified_canonical) {
    if (raw.storage_schema_version != RESULT_SCHEMA_VERSION)
        throw std::invalid_argument("Stored ProgramResult schema version is unsupported");
    ProgramResultData d = std::move(raw.data);
    d.status            = program_terminal_status_from_string(raw.raw_status);
    if (raw.raw_interrupt) d.interrupt = parse_interrupt(*raw.raw_interrupt);
    if (d.failure && has_stored_provider_outcome(*d.failure)) {
        const auto& encoded = d.failure->witness.at("provider_outcome");
        if (encoded.at("native_archive_reference").is_null())
            d.failure->provider_outcome = provider_codec::decode_outcome(encoded);
    }
    if (raw.raw_authority) {
        UsageAccumulator::AuthoritySnapshot authority;
        authority.charged          = raw.raw_authority->charged;
        authority.reserved         = raw.raw_authority->reserved;
        authority.provider_effects = std::move(raw.raw_authority->provider_effects);
        authority.reports          = provider_codec::decode_usage(raw.raw_authority->reports);
        authority.has_report       = raw.raw_authority->has_report;
        d.provider_budget_authority = std::move(authority);
    }
    if (raw.raw_monetary_records) {
        const auto& records = *raw.raw_monetary_records;
        if (!records.is_array() || records.empty())
            throw std::invalid_argument("Program result monetary_records must be a non-empty array");
        for (const auto& record : records)
            d.monetary_records.push_back(detail::decode_monetary_record(record));
    }
    validate_data(d);
    auto impl = std::make_shared<const ProgramResult::Impl>(
        std::move(d), true, true, std::move(verified_canonical));
    if (!raw.stored_id)
        throw std::invalid_argument("Program result field 'id' must be a string");
    if (impl->id != *raw.stored_id)
        throw std::invalid_argument("Stored ProgramResult id does not match its canonical body");
    return ProgramResult(std::move(impl));
}

bool ProgramResultAccess::is_persistable(const ProgramResult& result) noexcept {
    return result.impl_ != nullptr && result.impl_->persistable;
}

const std::string& ProgramResultAccess::content_digest(const ProgramResult& result) {
    if (!is_persistable(result)) {
        throw std::runtime_error("Program provider evidence lacks durable native custody");
    }
    validate_data(result.impl_->data);
    const auto& schema = record_v3::schema_data();
    const auto* fmt    = record_v3::find_format(schema, kResultFormat);
    const auto* table  = (fmt != nullptr)
                             ? record_v3::find_table(schema, fmt->code, RESULT_SCHEMA_VERSION)
                             : nullptr;
    if (fmt == nullptr || table == nullptr || !fmt->own_id || table->omitted_count != 0 ||
        table->self_id != record_v3::SelfIdInHash::Absent) {
        throw std::logic_error("ProgramResult schema does not equate id and content digest");
    }
    if (!result.impl_->canonical_bytes) {
        const auto body_bytes = detail::canonical_json_bytes(result_body(result.impl_->data));
        if (result.impl_->id != detail::sha256_identity(fmt->preamble, table->domain, body_bytes)) {
            throw std::invalid_argument("Program result id does not match canonical body");
        }
    }
    return result.impl_->id;
}

ProgramResult ProgramResultAccess::create_for_runtime(
    ProgramResultData                         data,
    std::string_view                          owner_scope,
    const std::shared_ptr<sp::NativeArchive>& archive) {
    return ProgramResult::create_for_runtime(std::move(data), owner_scope, archive);
}

std::string_view ProgramResultAccess::canonical_bytes(const ProgramResult& result) {
    return result.impl_->canonical_bytes_ref();
}

}  // namespace detail

ProgramResult ProgramResult::parse(std::string_view bytes) {
    json v; try { v=detail::parse_json_strict(bytes); } catch(const std::exception& e){throw std::invalid_argument(std::string("Invalid stored ProgramResult JSON: ")+e.what());}
    return parse_json(v);
}
ProgramResult ProgramResult::parse_json(const json& v) {
    if(!v.is_object()||require_string(v,"format")!=RESULT_FORMAT)throw std::invalid_argument("Stored ProgramResult has unknown format");
    detail::reject_unknown_fields(v,"Stored ProgramResult",{"format","storage_schema_version","id","status","run_id","program_version_id","bundle_id","operation_id","attempt","output","usage","remaining_budget","checkpoint","interrupt","failure","execution_trace","provider_budget_authority","monetary_records"});
    const auto schema_version = require_u32(v, "storage_schema_version");
    if (schema_version != RESULT_SCHEMA_VERSION)
        throw std::invalid_argument("Stored ProgramResult schema version is unsupported");
    detail::ParsedResultFields raw;
    raw.storage_schema_version = schema_version;
    if (v.contains("id") && v["id"].is_string()) raw.stored_id = v["id"].get<std::string>();
    raw.raw_status              = require_string(v, "status");
    raw.data.run_id             = require_string(v, "run_id");
    raw.data.program_version_id = require_string(v, "program_version_id");
    raw.data.bundle_id          = require_string(v, "bundle_id");
    raw.data.operation_id       = require_string(v, "operation_id");
    raw.data.attempt            = require_u64(v, "attempt");
    raw.data.output             = require_value(v, "output");
    raw.data.usage              = parse_usage(require_value(v, "usage"));
    raw.data.remaining_budget   = parse_budget(require_value(v, "remaining_budget"));
    const auto& c = require_value(v, "checkpoint");
    const auto& i = require_value(v, "interrupt");
    const auto& f = require_value(v, "failure");
    if (!c.is_null()) raw.data.checkpoint = parse_checkpoint(c);
    if (!i.is_null()) raw.raw_interrupt = i;
    if (!f.is_null()) raw.data.failure = parse_failure(f);
    const auto& trace = require_value(v, "execution_trace");
    if (!trace.is_array())
        throw std::invalid_argument("Program result execution_trace must be an array");
    for (const auto& n : trace) {
        if (!n.is_string())
            throw std::invalid_argument("Program result execution trace entries must be strings");
        raw.data.execution_trace.push_back(n.get<std::string>());
    }
    const auto& authority = require_value(v, "provider_budget_authority");
    if (!authority.is_null()) raw.raw_authority = parse_raw_provider_authority(authority);
    if (v.contains("monetary_records")) raw.raw_monetary_records = v.at("monetary_records");
    return detail::ProgramResultAccess::seal_parsed(std::move(raw));
}
ProgramResult detail::ProgramResultAccess::parse_json(const json& value) {
    return ProgramResult::parse_json(value);
}
std::string ProgramResult::serialize_canonical() const {
    if (!impl_->persistable)
        throw std::runtime_error("Program provider evidence lacks durable native custody");
    validate_data(impl_->data);
    return impl_->canonical_bytes_ref();
}

ProgramResult ProgramResult::create_for_runtime(
    ConstructionData data, std::string_view owner,
    const std::shared_ptr<sp::NativeArchive>& archive) {
    if (data.failure && data.failure->provider_outcome) {
        try {
            detail::persist_provider_failure(
                *data.failure, provider_failure_custody(data, owner), archive);
        } catch (const std::exception& error) {
            data.status = ProgramTerminalStatus::Failed;
            data.failure->witness["provider_outcome_persistence_failure"] = error.what();
            validate_data(data);
            return ProgramResult(std::move(data), false);
        }
    }
    validate_data(data);
    return ProgramResult(std::move(data));
}

ProgramResult ProgramResult::restore_provider_failure(
    std::string_view owner, const std::shared_ptr<sp::NativeArchive>& archive) const {
    if (!impl_->data.failure || !has_stored_provider_outcome(*impl_->data.failure) ||
        impl_->data.failure->provider_outcome)
        return *this;
    auto data = impl_->data;
    detail::restore_provider_failure(
        *data.failure, provider_failure_custody(data, owner), archive);
    return ProgramResult(std::move(data));
}
const std::string& ProgramResult::id()const noexcept{return impl_->id;} ProgramTerminalStatus ProgramResult::status()const noexcept{return impl_->data.status;} const std::string& ProgramResult::run_id()const noexcept{return impl_->data.run_id;} const std::string& ProgramResult::program_version_id()const noexcept{return impl_->data.program_version_id;} const std::string& ProgramResult::bundle_id()const noexcept{return impl_->data.bundle_id;} const std::string& ProgramResult::operation_id()const noexcept{return impl_->data.operation_id;} std::uint64_t ProgramResult::attempt()const noexcept{return impl_->data.attempt;} json ProgramResult::output()const{return impl_->data.output;} ProgramUsage ProgramResult::usage()const noexcept{return impl_->data.usage;} RunBudget ProgramResult::remaining_budget()const noexcept{return impl_->data.remaining_budget;} std::optional<CoreCheckpointIdentity> ProgramResult::checkpoint()const{return impl_->data.checkpoint;} std::optional<ProgramInterrupt> ProgramResult::interrupt()const{return impl_->data.interrupt;} std::optional<ProgramFailure> ProgramResult::failure() const {
    if (impl_->data.failure && has_stored_provider_outcome(*impl_->data.failure) &&
        !impl_->data.failure->provider_outcome)
        throw std::invalid_argument("Stored Program provider failure requires authenticated outcome restoration");
    return impl_->data.failure;
} std::vector<std::string> ProgramResult::execution_trace()const{return impl_->data.execution_trace;}
}  // namespace neograph::program
const std::optional<neograph::UsageAccumulator::AuthoritySnapshot>&
neograph::program::ProgramResult::provider_budget_authority() const noexcept {
    return impl_->data.provider_budget_authority;
}
const std::vector<neograph::program::ProgramMonetaryRecord>&
neograph::program::ProgramResult::monetary_records() const noexcept {
    return impl_->data.monetary_records;
}
