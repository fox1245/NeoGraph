#include <neograph/program/child_synthesis.h>
#include <neograph/program/synthesis.h>

#include "canonical_json.h"
#include "catalog_access.h"
#include "node_retry_budget.h"
#include "record_v3_typed.h"

#include <neograph/program/store_call.h>

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace neograph::program {
namespace {

void require_sha(std::string_view value, std::string_view field) {
    if (!detail::is_sha256_identity(value)) {
        throw std::invalid_argument(std::string(field) + " must be a sha256 identity");
    }
}

void require_token(std::string_view value, std::string_view field) {
    detail::validate_token(value, field);
}

void normalize_tokens(std::vector<std::string>& values, std::string_view field) {
    for (const auto& value : values) require_token(value, field);
    std::sort(values.begin(), values.end());
    if (std::adjacent_find(values.begin(), values.end()) != values.end()) {
        throw std::invalid_argument(std::string(field) + " contains a duplicate");
    }
}

json budget_json(const RunBudget& value) {
    json encoded{{"wall_time_ms", value.wall_time_ms},
            {"model_tokens", value.model_tokens},
            {"monetary_microunits", value.monetary_microunits},
            {"max_concurrency", value.max_concurrency},
            {"max_program_operations", value.max_program_operations},
            {"max_core_steps", value.max_core_steps},
            {"max_dynamic_compiles", value.max_dynamic_compiles},
            {"max_child_depth", value.max_child_depth},
            {"max_total_children", value.max_total_children}};
    detail::encode_node_retries(encoded, value);
    return encoded;
}

std::uint64_t required_unsigned(const json&      value,
                                std::string_view field,
                                std::uint64_t    maximum = UINT64_MAX) {
    const auto&   item = value.at(std::string(field));
    std::uint64_t result;
    if (item.is_number_unsigned()) {
        result = item.get<std::uint64_t>();
    } else if (item.is_number_integer() && item.get<std::int64_t>() >= 0) {
        result = static_cast<std::uint64_t>(item.get<std::int64_t>());
    } else {
        throw std::invalid_argument(std::string(field) + " must be an unsigned integer");
    }
    if (result > maximum) {
        throw std::invalid_argument(std::string(field) + " exceeds its integer range");
    }
    return result;
}

RunBudget budget_from(const json& value) {
    detail::reject_unknown_fields(
        value, "Stored synthesis budget",
        {"wall_time_ms", "model_tokens", "monetary_microunits",
         "max_concurrency", "max_program_operations", "max_core_steps",
         "max_dynamic_compiles", "max_child_depth", "max_total_children",
         "max_node_retries"});
    RunBudget result;
    result.wall_time_ms        = required_unsigned(value, "wall_time_ms");
    result.model_tokens        = required_unsigned(value, "model_tokens");
    result.monetary_microunits = required_unsigned(value, "monetary_microunits");
    result.max_concurrency =
        static_cast<std::uint32_t>(required_unsigned(value, "max_concurrency", UINT32_MAX));
    result.max_program_operations = required_unsigned(value, "max_program_operations");
    result.max_core_steps         = required_unsigned(value, "max_core_steps");
    result.max_dynamic_compiles   = required_unsigned(value, "max_dynamic_compiles");
    result.max_child_depth =
        static_cast<std::uint32_t>(required_unsigned(value, "max_child_depth", UINT32_MAX));
    result.max_total_children = required_unsigned(value, "max_total_children");
    result.max_node_retries   = detail::decode_node_retries(value);
    return result;
}

bool no_budget_increase(const RunBudget& before, const RunBudget& after) {
    return after.wall_time_ms <= before.wall_time_ms &&
           after.model_tokens <= before.model_tokens &&
           after.monetary_microunits <= before.monetary_microunits &&
           after.max_concurrency <= before.max_concurrency &&
           after.max_program_operations <= before.max_program_operations &&
           after.max_core_steps <= before.max_core_steps &&
           after.max_dynamic_compiles <= before.max_dynamic_compiles &&
           after.max_child_depth <= before.max_child_depth &&
           after.max_total_children <= before.max_total_children &&
           detail::node_retries_within(after.max_node_retries, before.max_node_retries);
}

bool budget_fits(const RunBudget& request, const RunBudget& available) {
    return request.wall_time_ms <= available.wall_time_ms &&
           request.model_tokens <= available.model_tokens &&
           request.monetary_microunits <= available.monetary_microunits &&
           request.max_concurrency <= available.max_concurrency &&
           request.max_program_operations <= available.max_program_operations &&
           request.max_core_steps <= available.max_core_steps &&
           request.max_dynamic_compiles <= available.max_dynamic_compiles &&
           request.max_child_depth <= available.max_child_depth &&
           request.max_total_children <= available.max_total_children;
}

ProgramBudgetBounds successor_budget_bounds(const RunBudget& reserved_remainder) {
    // A replacement must transfer the exact lineage remainder. These are the
    // smallest structural grants that can activate an ordinary JavaScript
    // Program; all consumable authority and child grants remain at the
    // reservation-derived ceiling. This never replenishes a debited unit.
    RunBudget structural_floor;
    structural_floor.wall_time_ms           = 1;
    structural_floor.max_concurrency        = 1;
    structural_floor.max_program_operations = 1;
    structural_floor.max_core_steps         = 1;
    return {structural_floor, reserved_remainder};
}

std::string required_string(const json& value, std::string_view name) {
    const std::string key(name);
    if (!value.contains(key) || !value.at(key).is_string()) {
        throw std::invalid_argument("Stored synthesis field '" + key +
                                    "' must be a string");
    }
    return value.at(key).get<std::string>();
}

std::vector<std::string> string_array(const json& value, std::string_view name) {
    const std::string key(name);
    if (!value.contains(key) || !value.at(key).is_array()) {
        throw std::invalid_argument("Stored synthesis field '" + key +
                                    "' must be an array");
    }
    std::vector<std::string> result;
    for (const auto& item : value.at(key)) {
        if (!item.is_string()) throw std::invalid_argument("Stored synthesis token is invalid");
        result.push_back(item.get<std::string>());
    }
    return result;
}

json proposal_body(const ProgramSynthesisProposalData& data) {
    return {{"format", "neograph-program-synthesis-proposal"},
            {"storage_schema_version", 1},
            {"owner_scope", data.owner_scope},
            {"lineage_id", data.lineage_id},
            {"parent_run_id", data.parent_run_id},
            {"instruction_id", data.instruction_id ? json(*data.instruction_id)
                                                    : json(nullptr)},
            {"source", data.source->serialize_canonical()},
            {"requested_capabilities", data.requested_capabilities},
            {"requested_effects", data.requested_effects},
            {"requested_budget", budget_json(data.requested_budget)},
            {"created_at_ms", data.created_at_ms}};
}

json reservation_body(const ProgramSynthesisReservationData& data) {
    return {{"format", "neograph-program-synthesis-reservation"},
            {"storage_schema_version", 1},
            {"proposal_id", data.proposal_id},
            {"lineage_id", data.lineage_id},
            {"source_lineage_head_id", data.source_lineage_head_id},
            {"reserved_lineage_head_id", data.reserved_lineage_head_id},
            {"source_remaining", budget_json(data.source_remaining)},
            {"remaining_after_reservation",
             budget_json(data.remaining_after_reservation)}};
}

json receipt_body(const ProgramSynthesisReceiptData& data) {
    return {{"format", "neograph-program-synthesis-receipt"},
            {"storage_schema_version", 1},
            {"proposal_id", data.proposal_id},
            {"reservation_id", data.reservation_id},
            {"bundle_id", data.bundle_id},
            {"program_version_id", data.program_version_id},
            {"policy_snapshot_fingerprint", data.policy_snapshot_fingerprint}};
}

json validation_receipt_body(const ProgramSynthesisValidationReceiptData& data) {
    return {{"format", "neograph-program-synthesis-validation-receipt"},
            {"storage_schema_version", 1},
            {"proposal_id", data.proposal_id},
            {"reservation_id", data.reservation_id},
            {"bundle_id", data.bundle_id},
            {"validator_identity", data.validator_identity},
            {"contract_identity", data.contract_identity},
            {"accepted", data.accepted},
            {"evidence_digest", data.evidence_digest}};
}

}  // namespace

struct ProgramSynthesisProposal::Impl {
    ProgramSynthesisProposalData data;
    std::string id;
    std::string canonical;
};

ProgramSynthesisProposal::ProgramSynthesisProposal(std::shared_ptr<const Impl> impl)
    : impl_(std::move(impl)) {}

ProgramSynthesisProposal ProgramSynthesisProposal::create(
    ProgramSynthesisProposalData data) {
    require_token(data.owner_scope, "Synthesis proposal owner_scope");
    require_sha(data.lineage_id, "Synthesis proposal lineage_id");
    require_token(data.parent_run_id, "Synthesis proposal parent_run_id");
    if (data.instruction_id) require_sha(*data.instruction_id, "Synthesis proposal instruction_id");
    if (!data.source || data.source->kind() != SourceKind::JavaScript ||
        data.created_at_ms < 0) {
        throw std::invalid_argument(
            "Synthesis proposal requires sealed JavaScript and valid time");
    }
    normalize_tokens(data.requested_capabilities,
                     "Synthesis proposal requested_capabilities");
    normalize_tokens(data.requested_effects,
                     "Synthesis proposal requested_effects");
    auto body = proposal_body(data);
    auto impl = std::make_shared<Impl>();
    impl->id = detail::sha256_identity("program-synthesis-proposal/v1",
                                       detail::canonical_json_bytes(body));
    body["id"] = impl->id;
    impl->data = std::move(data);
    impl->canonical = detail::canonical_json_bytes(body);
    return ProgramSynthesisProposal(std::move(impl));
}

ProgramSynthesisProposal ProgramSynthesisProposal::parse(std::string_view bytes) {
    return parse_json(detail::parse_json_strict(bytes));
}
ProgramSynthesisProposal ProgramSynthesisProposal::parse_json(const json& value) {
    detail::reject_unknown_fields(
        value, "Stored ProgramSynthesisProposal",
        {"format", "storage_schema_version", "id", "owner_scope", "lineage_id",
         "parent_run_id", "instruction_id", "source", "requested_capabilities",
         "requested_effects", "requested_budget", "created_at_ms"});
    if (required_string(value, "format") != "neograph-program-synthesis-proposal" ||
        value.at("storage_schema_version").get<std::uint32_t>() != STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored ProgramSynthesisProposal is unsupported");
    }
    const auto stored_id = required_string(value, "id");
    ProgramSynthesisProposalData data;
    data.owner_scope = required_string(value, "owner_scope");
    data.lineage_id = required_string(value, "lineage_id");
    data.parent_run_id = required_string(value, "parent_run_id");
    if (!value.at("instruction_id").is_null())
        data.instruction_id = value.at("instruction_id").get<std::string>();
    data.source = ProgramSource::parse(required_string(value, "source"));
    data.requested_capabilities = string_array(value, "requested_capabilities");
    data.requested_effects = string_array(value, "requested_effects");
    data.requested_budget = budget_from(value.at("requested_budget"));
    data.created_at_ms = value.at("created_at_ms").get<std::int64_t>();
    auto result = create(std::move(data));
    if (result.id() != stored_id) throw std::invalid_argument("Stored synthesis proposal id mismatch");
    return result;
}

const ProgramSynthesisProposalData& ProgramSynthesisProposal::data() const noexcept { return impl_->data; }
const ProgramSource& ProgramSynthesisProposal::source() const noexcept { return *impl_->data.source; }
const std::string& ProgramSynthesisProposal::id() const noexcept { return impl_->id; }
std::string ProgramSynthesisProposal::serialize_canonical() const { return impl_->canonical; }

struct ProgramSynthesisReservation::Impl {
    ProgramSynthesisReservationData data;
    std::string id;
    std::string canonical;
};

ProgramSynthesisReservation::ProgramSynthesisReservation(std::shared_ptr<const Impl> impl)
    : impl_(std::move(impl)) {}

ProgramSynthesisReservation ProgramSynthesisReservation::create(
    ProgramSynthesisReservationData data) {
    require_sha(data.proposal_id, "Synthesis reservation proposal_id");
    require_sha(data.lineage_id, "Synthesis reservation lineage_id");
    require_sha(data.source_lineage_head_id, "Synthesis reservation source head");
    require_sha(data.reserved_lineage_head_id, "Synthesis reservation target head");
    if (data.source_lineage_head_id == data.reserved_lineage_head_id ||
        !data.source_remaining.max_dynamic_compiles ||
        data.remaining_after_reservation.max_dynamic_compiles + 1 !=
            data.source_remaining.max_dynamic_compiles ||
        !no_budget_increase(data.source_remaining,
                            data.remaining_after_reservation)) {
        throw std::invalid_argument(
            "Synthesis reservation does not debit exactly one nonrenewable compile");
    }
    auto body = reservation_body(data);
    auto impl = std::make_shared<Impl>();
    impl->id = detail::sha256_identity("program-synthesis-reservation/v1",
                                       detail::canonical_json_bytes(body));
    body["id"] = impl->id;
    impl->data = std::move(data);
    impl->canonical = detail::canonical_json_bytes(body);
    return ProgramSynthesisReservation(std::move(impl));
}

ProgramSynthesisReservation ProgramSynthesisReservation::parse(std::string_view bytes) {
    return parse_json(detail::parse_json_strict(bytes));
}
ProgramSynthesisReservation ProgramSynthesisReservation::parse_json(const json& value) {
    detail::reject_unknown_fields(
        value, "Stored ProgramSynthesisReservation",
        {"format", "storage_schema_version", "id", "proposal_id", "lineage_id",
         "source_lineage_head_id", "reserved_lineage_head_id", "source_remaining",
         "remaining_after_reservation"});
    if (required_string(value, "format") != "neograph-program-synthesis-reservation" ||
        value.at("storage_schema_version").get<std::uint32_t>() != STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored ProgramSynthesisReservation is unsupported");
    }
    const auto stored_id = required_string(value, "id");
    ProgramSynthesisReservationData data;
    data.proposal_id = required_string(value, "proposal_id");
    data.lineage_id = required_string(value, "lineage_id");
    data.source_lineage_head_id = required_string(value, "source_lineage_head_id");
    data.reserved_lineage_head_id = required_string(value, "reserved_lineage_head_id");
    data.source_remaining = budget_from(value.at("source_remaining"));
    data.remaining_after_reservation = budget_from(value.at("remaining_after_reservation"));
    auto result = create(std::move(data));
    if (result.id() != stored_id) throw std::invalid_argument("Stored synthesis reservation id mismatch");
    return result;
}

const ProgramSynthesisReservationData& ProgramSynthesisReservation::data() const noexcept { return impl_->data; }
const std::string& ProgramSynthesisReservation::id() const noexcept { return impl_->id; }
std::string ProgramSynthesisReservation::serialize_canonical() const { return impl_->canonical; }

struct ProgramSynthesisReceipt::Impl {
    ProgramSynthesisReceiptData data;
    std::string id;
    std::string canonical;
};

ProgramSynthesisReceipt::ProgramSynthesisReceipt(std::shared_ptr<const Impl> impl)
    : impl_(std::move(impl)) {}

ProgramSynthesisReceipt ProgramSynthesisReceipt::create(ProgramSynthesisReceiptData data) {
    require_sha(data.proposal_id, "Synthesis receipt proposal_id");
    require_sha(data.reservation_id, "Synthesis receipt reservation_id");
    require_sha(data.bundle_id, "Synthesis receipt bundle_id");
    require_sha(data.program_version_id, "Synthesis receipt program_version_id");
    require_sha(data.policy_snapshot_fingerprint,
                "Synthesis receipt policy_snapshot_fingerprint");
    auto body = receipt_body(data);
    auto impl = std::make_shared<Impl>();
    impl->id = detail::sha256_identity("program-synthesis-receipt/v1",
                                       detail::canonical_json_bytes(body));
    body["id"] = impl->id;
    impl->data = std::move(data);
    impl->canonical = detail::canonical_json_bytes(body);
    return ProgramSynthesisReceipt(std::move(impl));
}

ProgramSynthesisReceipt ProgramSynthesisReceipt::parse(std::string_view bytes) {
    const auto value = detail::parse_json_strict(bytes);
    detail::reject_unknown_fields(
        value, "Stored ProgramSynthesisReceipt",
        {"format", "storage_schema_version", "id", "proposal_id", "reservation_id",
         "bundle_id", "program_version_id", "policy_snapshot_fingerprint"});
    if (required_string(value, "format") != "neograph-program-synthesis-receipt" ||
        value.at("storage_schema_version").get<std::uint32_t>() != STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored ProgramSynthesisReceipt is unsupported");
    }
    const auto stored_id = required_string(value, "id");
    ProgramSynthesisReceiptData data{required_string(value, "proposal_id"),
                                     required_string(value, "reservation_id"),
                                     required_string(value, "bundle_id"),
                                     required_string(value, "program_version_id"),
                                     required_string(value, "policy_snapshot_fingerprint")};
    auto result = create(std::move(data));
    if (result.id() != stored_id) throw std::invalid_argument("Stored synthesis receipt id mismatch");
    return result;
}

const ProgramSynthesisReceiptData& ProgramSynthesisReceipt::data() const noexcept { return impl_->data; }
const std::string& ProgramSynthesisReceipt::id() const noexcept { return impl_->id; }
std::string ProgramSynthesisReceipt::serialize_canonical() const { return impl_->canonical; }

struct ProgramSynthesisValidationReceipt::Impl {
    ProgramSynthesisValidationReceiptData data;
    std::string id;
    std::string canonical;
};

ProgramSynthesisValidationReceipt::ProgramSynthesisValidationReceipt(
    std::shared_ptr<const Impl> impl)
    : impl_(std::move(impl)) {}

ProgramSynthesisValidationReceipt ProgramSynthesisValidationReceipt::create(
    ProgramSynthesisValidationReceiptData data) {
    require_sha(data.proposal_id, "Synthesis validation proposal_id");
    require_sha(data.reservation_id, "Synthesis validation reservation_id");
    require_sha(data.bundle_id, "Synthesis validation bundle_id");
    require_sha(data.validator_identity, "Synthesis validation validator_identity");
    require_sha(data.contract_identity, "Synthesis validation contract_identity");
    require_sha(data.evidence_digest, "Synthesis validation evidence_digest");
    auto body = validation_receipt_body(data);
    auto impl = std::make_shared<Impl>();
    impl->id = detail::sha256_identity("program-synthesis-validation-receipt/v1",
                                       detail::canonical_json_bytes(body));
    body["id"] = impl->id;
    impl->data = std::move(data);
    impl->canonical = detail::canonical_json_bytes(body);
    return ProgramSynthesisValidationReceipt(std::move(impl));
}

ProgramSynthesisValidationReceipt ProgramSynthesisValidationReceipt::parse(
    std::string_view bytes) {
    const auto value = detail::parse_json_strict(bytes);
    detail::reject_unknown_fields(
        value, "Stored ProgramSynthesisValidationReceipt",
        {"format", "storage_schema_version", "id", "proposal_id", "reservation_id",
         "bundle_id", "validator_identity", "contract_identity", "accepted",
         "evidence_digest"});
    if (required_string(value, "format") !=
            "neograph-program-synthesis-validation-receipt" ||
        value.at("storage_schema_version").get<std::uint32_t>() != STORAGE_SCHEMA_VERSION ||
        !value.at("accepted").is_boolean()) {
        throw std::invalid_argument("Stored ProgramSynthesisValidationReceipt is unsupported");
    }
    const auto stored_id = required_string(value, "id");
    ProgramSynthesisValidationReceiptData data{
        required_string(value, "proposal_id"),
        required_string(value, "reservation_id"),
        required_string(value, "bundle_id"),
        required_string(value, "validator_identity"),
        required_string(value, "contract_identity"),
        value.at("accepted").get<bool>(),
        required_string(value, "evidence_digest")};
    auto result = create(std::move(data));
    if (result.id() != stored_id)
        throw std::invalid_argument("Stored synthesis validation receipt id mismatch");
    return result;
}

const ProgramSynthesisValidationReceiptData&
ProgramSynthesisValidationReceipt::data() const noexcept {
    return impl_->data;
}
const std::string& ProgramSynthesisValidationReceipt::id() const noexcept {
    return impl_->id;
}
std::string ProgramSynthesisValidationReceipt::serialize_canonical() const {
    return impl_->canonical;
}

void validate_program_synthesis_validation_evidence(
    const ProgramSynthesisValidationReceipt& receipt,
    const json& evidence) {
    const auto digest = detail::sha256_identity(
        "program-synthesis-semantic-evidence/v1",
        detail::canonical_json_bytes(evidence));
    if (receipt.data().evidence_digest != digest) {
        throw std::invalid_argument(
            "Program synthesis semantic evidence does not match its receipt");
    }
}

ProgramSynthesisValidationError::ProgramSynthesisValidationError(
    ProgramSynthesisValidationReceipt receipt, json evidence)
    : std::runtime_error("Compiled Program failed host semantic validation"),
      receipt_(std::move(receipt)),
      evidence_(detail::owned_json_copy(evidence)) {
    validate_program_synthesis_validation_evidence(receipt_, evidence_);
}

const ProgramSynthesisValidationReceipt&
ProgramSynthesisValidationError::receipt() const noexcept {
    return receipt_;
}
const json& ProgramSynthesisValidationError::evidence() const noexcept {
    return evidence_;
}

std::string program_synthesis_source_identity(const ProgramSource& source) {
    return detail::sha256_identity("program-synthesis-sealed-source/v1",
                                   source.serialize_canonical());
}

struct ProgramChildSynthesisGrant::Impl {
    ProgramChildSynthesisGrantData data;
    std::string                    id;
    std::string                    canonical;
};

ProgramChildSynthesisGrant::ProgramChildSynthesisGrant(std::shared_ptr<const Impl> impl)
    : impl_(std::move(impl)) {}

ProgramChildSynthesisGrant ProgramChildSynthesisGrant::create(ProgramChildSynthesisGrantData data) {
    require_token(data.owner_scope, "Child synthesis grant owner_scope");
    require_token(data.parent_run_id, "Child synthesis grant parent_run_id");
    for (const auto* identity :
         {&data.parent_program_version_id, &data.parent_policy_fingerprint, &data.lineage_id,
          &data.expected_lineage_head_id, &data.template_identity, &data.reviewed_source_identity,
          &data.semantic_validator_identity, &data.semantic_contract_identity}) {
        require_sha(*identity, "Child synthesis grant identity");
    }
    normalize_tokens(data.allowed_capabilities, "Child synthesis capabilities");
    normalize_tokens(data.allowed_effects, "Child synthesis effects");
    if (!data.max_source_bytes) {
        throw std::invalid_argument("Child synthesis grant source limit must be positive");
    }
    // Reject invalid enum values instead of persisting an unknown guarantee.
    if (data.minimum_execution_guarantee != ExecutionGuarantee::Strict &&
        data.minimum_execution_guarantee != ExecutionGuarantee::Recorded &&
        data.minimum_execution_guarantee != ExecutionGuarantee::Unmanaged) {
        throw std::invalid_argument("Child synthesis grant guarantee is invalid");
    }
    const auto guarantee = std::string(to_string(data.minimum_execution_guarantee));
    (void)execution_guarantee_from_string(guarantee);
    json body{{"format", "neograph-program-child-synthesis-grant"},
              {"storage_schema_version", STORAGE_SCHEMA_VERSION},
              {"owner_scope", data.owner_scope},
              {"parent_run_id", data.parent_run_id},
              {"parent_program_version_id", data.parent_program_version_id},
              {"parent_policy_fingerprint", data.parent_policy_fingerprint},
              {"lineage_id", data.lineage_id},
              {"expected_lineage_head_id", data.expected_lineage_head_id},
              {"template_identity", data.template_identity},
              {"reviewed_source_identity", data.reviewed_source_identity},
              {"semantic_validator_identity", data.semantic_validator_identity},
              {"semantic_contract_identity", data.semantic_contract_identity},
              {"allowed_capabilities", data.allowed_capabilities},
              {"allowed_effects", data.allowed_effects},
              {"child_budget_ceiling", budget_json(data.child_budget_ceiling)},
              {"minimum_execution_guarantee", guarantee},
              {"max_source_bytes", data.max_source_bytes},
              {"max_sealed_modules", data.max_sealed_modules}};
    auto impl       = std::make_shared<Impl>();
    impl->id        = detail::sha256_identity("program-child-synthesis-grant/v1",
                                              detail::canonical_json_bytes(body));
    body["id"]      = impl->id;
    impl->data      = std::move(data);
    impl->canonical = detail::canonical_json_bytes(body);
    return ProgramChildSynthesisGrant(std::move(impl));
}

ProgramChildSynthesisGrant ProgramChildSynthesisGrant::parse(std::string_view stored_bytes) {
    return parse_json(detail::parse_json_strict(stored_bytes));
}
ProgramChildSynthesisGrant ProgramChildSynthesisGrant::parse_json(const json& body) {
    detail::reject_unknown_fields(
        body, "Stored child synthesis grant",
        {"format", "storage_schema_version", "id", "owner_scope", "parent_run_id",
         "parent_program_version_id", "parent_policy_fingerprint", "lineage_id",
         "expected_lineage_head_id", "template_identity", "reviewed_source_identity",
         "allowed_capabilities", "allowed_effects", "child_budget_ceiling",
         "semantic_validator_identity", "semantic_contract_identity", "minimum_execution_guarantee",
         "max_source_bytes", "max_sealed_modules"});
    if (required_string(body, "format") != "neograph-program-child-synthesis-grant" ||
        required_unsigned(body, "storage_schema_version") != STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored child synthesis grant is unsupported");
    }
    ProgramChildSynthesisGrantData data;
    data.owner_scope                 = required_string(body, "owner_scope");
    data.parent_run_id               = required_string(body, "parent_run_id");
    data.parent_program_version_id   = required_string(body, "parent_program_version_id");
    data.parent_policy_fingerprint   = required_string(body, "parent_policy_fingerprint");
    data.lineage_id                  = required_string(body, "lineage_id");
    data.expected_lineage_head_id    = required_string(body, "expected_lineage_head_id");
    data.template_identity           = required_string(body, "template_identity");
    data.reviewed_source_identity    = required_string(body, "reviewed_source_identity");
    data.semantic_validator_identity = required_string(body, "semantic_validator_identity");
    data.semantic_contract_identity  = required_string(body, "semantic_contract_identity");
    data.allowed_capabilities        = string_array(body, "allowed_capabilities");
    data.allowed_effects             = string_array(body, "allowed_effects");
    data.child_budget_ceiling        = budget_from(body.at("child_budget_ceiling"));
    data.minimum_execution_guarantee =
        execution_guarantee_from_string(required_string(body, "minimum_execution_guarantee"));
    data.max_source_bytes = static_cast<std::size_t>(
        required_unsigned(body, "max_source_bytes", std::numeric_limits<std::size_t>::max()));
    data.max_sealed_modules = static_cast<std::size_t>(
        required_unsigned(body, "max_sealed_modules", std::numeric_limits<std::size_t>::max()));
    auto result = create(std::move(data));
    if (required_string(body, "id") != result.id()) {
        throw std::invalid_argument("Stored child synthesis grant identity mismatch");
    }
    return result;
}

const ProgramChildSynthesisGrantData& ProgramChildSynthesisGrant::data() const noexcept {
    return impl_->data;
}
const std::string& ProgramChildSynthesisGrant::id() const noexcept {
    return impl_->id;
}
std::string ProgramChildSynthesisGrant::serialize_canonical() const {
    return impl_->canonical;
}

ProgramSynthesisProposal detail::SynthesisAccess::parse_proposal_json(const json& value) {
    return ProgramSynthesisProposal::parse_json(value);
}
ProgramChildSynthesisGrant detail::SynthesisAccess::parse_grant_json(const json& value) {
    return ProgramChildSynthesisGrant::parse_json(value);
}
ProgramSynthesisReservation detail::SynthesisAccess::parse_reservation_json(const json& value) {
    return ProgramSynthesisReservation::parse_json(value);
}
std::string_view detail::SynthesisAccess::canonical_bytes(
    const ProgramSynthesisProposal& value) noexcept {
    return value.impl_->canonical;
}
std::string_view detail::SynthesisAccess::canonical_bytes(
    const ProgramChildSynthesisGrant& value) noexcept {
    return value.impl_->canonical;
}
std::string_view detail::SynthesisAccess::canonical_bytes(
    const ProgramSynthesisReservation& value) noexcept {
    return value.impl_->canonical;
}

struct ProgramChildSynthesisAuthorization::Impl {
    ProgramChildSynthesisAuthorizationData data;
    std::string                            id;
    std::string                            canonical;
};
ProgramChildSynthesisAuthorization::ProgramChildSynthesisAuthorization(
    std::shared_ptr<const Impl> impl)
    : impl_(std::move(impl)) {}
const ProgramChildSynthesisAuthorizationData& ProgramChildSynthesisAuthorization::data()
    const noexcept {
    return impl_->data;
}
const std::string& ProgramChildSynthesisAuthorization::id() const noexcept {
    return impl_->id;
}
std::string ProgramChildSynthesisAuthorization::serialize_canonical() const {
    return impl_->canonical;
}

ProgramChildSynthesisError::ProgramChildSynthesisError(std::string code, std::string message)
    : std::runtime_error(std::move(message)), code_(std::move(code)) {}
const std::string& ProgramChildSynthesisError::code() const noexcept {
    return code_;
}

ProgramChildSynthesisAuthorization authorize_program_child_synthesis(
    const ProgramSynthesisProposal&    proposal,
    const ProgramChildSynthesisGrant&  grant,
    const ProgramChildSynthesisParent& parent) {
    const auto& request = proposal.data();
    const auto& policy  = grant.data();
    if (request.owner_scope != policy.owner_scope ||
        parent.run.owner_scope() != policy.owner_scope ||
        parent.version.ownership_scope() != policy.owner_scope ||
        parent.lineage.owner_scope() != policy.owner_scope) {
        throw ProgramChildSynthesisError("P_CHILD_SYNTHESIS_OWNER",
                                         "Child synthesis owner does not match the host grant");
    }
    if (request.parent_run_id != policy.parent_run_id ||
        request.parent_run_id != parent.run.run_id() || request.lineage_id != policy.lineage_id ||
        request.lineage_id != parent.lineage.lineage_id() ||
        parent.version.id() != policy.parent_program_version_id ||
        parent.version.id() != parent.run.program_version_id() ||
        parent.version.bundle_id() != parent.run.bundle_id() ||
        policy.parent_policy_fingerprint != parent.version.policy_snapshot().fingerprint() ||
        policy.expected_lineage_head_id != parent.lineage.id() ||
        parent.run.id() != parent.lineage.active_run_record_id() ||
        parent.run.journal_head() != parent.lineage.active_journal_head() ||
        parent.run.remaining_budget() != parent.lineage.remaining_budget() ||
        parent.run.continuation().state != ContinuationState::Running ||
        parent.run.terminal_result().has_value() ||
        !does_program_run_generation_bind(parent.generation, parent.lineage, parent.run)) {
        throw ProgramChildSynthesisError("P_CHILD_SYNTHESIS_GENERATION",
                                         "Child synthesis requires the exact active parent head");
    }
    if (proposal.source().kind() != SourceKind::JavaScript ||
        proposal.source().serialize_canonical().size() > policy.max_source_bytes ||
        proposal.source().sealed_modules().size() > policy.max_sealed_modules ||
        program_synthesis_source_identity(proposal.source()) != policy.reviewed_source_identity) {
        throw ProgramChildSynthesisError("P_CHILD_SYNTHESIS_SOURCE",
                                         "Child source does not match its reviewed instantiation");
    }
    const auto includes = [](std::vector<std::string>        allowed,
                             const std::vector<std::string>& requested) {
        std::sort(allowed.begin(), allowed.end());
        return std::includes(allowed.begin(), allowed.end(), requested.begin(), requested.end());
    };
    const auto               parent_policy = parent.version.policy_snapshot();
    std::vector<std::string> requested_modules;
    for (const auto& import : proposal.source().imports()) {
        requested_modules.push_back(import.content_identity);
    }
    std::sort(requested_modules.begin(), requested_modules.end());
    requested_modules.erase(std::unique(requested_modules.begin(), requested_modules.end()),
                            requested_modules.end());
    if (!includes(policy.allowed_capabilities, request.requested_capabilities) ||
        !includes(policy.allowed_effects, request.requested_effects) ||
        !includes(parent_policy.allowed_capabilities(), request.requested_capabilities) ||
        !includes(parent_policy.allowed_effects(), request.requested_effects) ||
        !includes(parent_policy.allowed_module_digests(), requested_modules)) {
        throw ProgramChildSynthesisError("P_CHILD_SYNTHESIS_AUTHORITY",
                                         "Child request exceeds its parent or host authority");
    }
    if (execution_guarantee_rank(policy.minimum_execution_guarantee) <
        execution_guarantee_rank(parent.version.execution_guarantee())) {
        throw ProgramChildSynthesisError("P_CHILD_SYNTHESIS_GUARANTEE",
                                         "Child grant cannot lower the parent guarantee floor");
    }
    auto        available = parent.lineage.remaining_budget();
    const auto  committed = parent.committed_descendants;
    const auto  debit     = [](auto& remaining, auto allocated) {
        if (allocated > remaining)
            throw ProgramChildSynthesisError("P_CHILD_SYNTHESIS_BUDGET",
                                                  "Descendant grants exhaust the parent budget");
        remaining -= allocated;
    };
    debit(available.wall_time_ms, committed.wall_time_ms);
    debit(available.model_tokens, committed.model_tokens);
    debit(available.monetary_microunits, committed.monetary_microunits);
    debit(available.max_program_operations, committed.max_program_operations);
    debit(available.max_core_steps, committed.max_core_steps);
    debit(available.max_dynamic_compiles, committed.max_dynamic_compiles);
    debit(available.max_total_children, committed.max_total_children);
    const auto& requested = request.requested_budget;
    if (!available.max_dynamic_compiles || !available.max_child_depth ||
        !available.max_total_children || !requested.wall_time_ms || !requested.max_concurrency ||
        !requested.max_program_operations || !requested.max_core_steps ||
        ((requested.max_child_depth == 0) != (requested.max_total_children == 0))) {
        throw ProgramChildSynthesisError(
            "P_CHILD_SYNTHESIS_BUDGET",
            "Child synthesis lacks compile, child, or execution budget");
    }
    // Reserve room for this compilation and this child before considering the
    // candidate's descendant grant. This is a bound check, not a ledger debit.
    --available.max_dynamic_compiles;
    --available.max_child_depth;
    --available.max_total_children;
    if (!budget_fits(requested, available) ||
        !budget_fits(requested, policy.child_budget_ceiling)) {
        throw ProgramChildSynthesisError("P_CHILD_SYNTHESIS_BUDGET",
                                         "Child budget exceeds the attenuated parent/host ceiling");
    }
    auto impl        = std::make_shared<ProgramChildSynthesisAuthorization::Impl>();
    impl->data       = {proposal.id(),
                        grant.id(),
                        parent.run.id(),
                        parent.generation.id(),
                        parent_policy.registry_fingerprint(),
                        policy.semantic_validator_identity,
                        policy.semantic_contract_identity,
                        parent.lineage.lineage_id(),
                        parent.lineage.id(),
                        parent.lineage.remaining_budget(),
                        requested,
                        policy.minimum_execution_guarantee};
    const auto& data = impl->data;
    json        body{
               {"format", "neograph-program-child-synthesis-authorization"},
               {"storage_schema_version", ProgramChildSynthesisAuthorization::STORAGE_SCHEMA_VERSION},
               {"proposal_id", data.proposal_id},
               {"grant_id", data.grant_id},
               {"parent_run_record_id", data.parent_run_record_id},
               {"parent_generation_id", data.parent_generation_id},
               {"registry_fingerprint", data.registry_fingerprint},
               {"semantic_validator_identity", data.semantic_validator_identity},
               {"semantic_contract_identity", data.semantic_contract_identity},
               {"lineage_id", data.lineage_id},
               {"source_lineage_head_id", data.source_lineage_head_id},
               {"parent_remaining", budget_json(data.parent_remaining)},
               {"child_budget", budget_json(data.child_budget)},
               {"minimum_execution_guarantee", std::string(to_string(data.minimum_execution_guarantee))}};
    impl->id        = detail::sha256_identity("program-child-synthesis-authorization/v1",
                                              detail::canonical_json_bytes(body));
    body["id"]      = impl->id;
    impl->canonical = detail::canonical_json_bytes(body);
    return ProgramChildSynthesisAuthorization(std::move(impl));
}

void validate_program_child_synthesis_reservation(
    const ProgramChildSynthesisAuthorization& authorization,
    const ProgramSynthesisReservation&        reservation) {
    const auto& authorized = authorization.data();
    const auto& reserved   = reservation.data();
    if (reserved.proposal_id != authorized.proposal_id ||
        reserved.lineage_id != authorized.lineage_id ||
        reserved.source_lineage_head_id != authorized.source_lineage_head_id ||
        reserved.source_remaining != authorized.parent_remaining ||
        !reserved.remaining_after_reservation.max_child_depth ||
        !reserved.remaining_after_reservation.max_total_children ||
        authorized.child_budget.max_child_depth >
            reserved.remaining_after_reservation.max_child_depth - 1 ||
        authorized.child_budget.max_total_children >
            reserved.remaining_after_reservation.max_total_children - 1 ||
        !budget_fits(authorized.child_budget, reserved.remaining_after_reservation)) {
        throw ProgramChildSynthesisError(
            "P_CHILD_SYNTHESIS_RESERVATION",
            "Compile reservation does not bind the authorized parent head");
    }
}

ProgramSynthesisGateway::ProgramSynthesisGateway(ProgramSynthesisGatewayConfig config)
    : config_(std::move(config)) {
    if (!config_.compiler || !config_.catalog || !config_.admission || !config_.max_source_bytes ||
        (!config_.validate_semantics && !config_.validate_semantics_async) ||
        !config_.max_semantic_evidence_bytes) {
        throw std::invalid_argument(
            "Program synthesis gateway requires compiler, Catalog, semantic validation, admission, "
            "and limits");
    }
}

ProgramSynthesisResult ProgramSynthesisGateway::synthesize(
    const ProgramSynthesisProposal& proposal) const {
    if (!config_.reserve) {
        throw std::invalid_argument("Successor synthesis reservation is not configured");
    }
    return synthesize_impl(proposal, nullptr);
}

ProgramChildSynthesisResult ProgramSynthesisGateway::synthesize_child(
    const ProgramSynthesisProposal&    proposal,
    const ProgramChildSynthesisGrant&  grant,
    const ProgramChildSynthesisParent& parent) const {
    if (!config_.reserve_child) {
        throw std::invalid_argument("Child synthesis reservation is not configured");
    }
    auto authorization = authorize_program_child_synthesis(proposal, grant, parent);
    auto result        = synthesize_impl(proposal, &authorization);
    return {std::move(authorization), std::move(result)};
}

ProgramSynthesisResult ProgramSynthesisGateway::synthesize_impl(
    const ProgramSynthesisProposal&           proposal,
    const ProgramChildSynthesisAuthorization* child_authorization) const {
    if (!config_.validate_semantics) {
        throw std::invalid_argument(
            "Synchronous Program synthesis requires validate_semantics; use continue_child_async "
            "when only validate_semantics_async is configured");
    }
    if (proposal.source().serialize_canonical().size() > config_.max_source_bytes) {
        throw std::invalid_argument("Program synthesis source exceeds host byte limit");
    }
    auto reservation = child_authorization ? config_.reserve_child(proposal, *child_authorization)
                                           : config_.reserve(proposal);
    if (child_authorization) {
        validate_program_child_synthesis_reservation(*child_authorization, reservation);
    }
    if (reservation.data().proposal_id != proposal.id() ||
        reservation.data().lineage_id != proposal.data().lineage_id ||
        !budget_fits(proposal.data().requested_budget,
                     reservation.data().remaining_after_reservation)) {
        throw std::runtime_error(
            "Program synthesis reservation does not bind the proposal or budget");
    }
    auto bundle = config_.compiler->compile(
        proposal.source(),
        successor_budget_bounds(child_authorization
                                    ? child_authorization->data().child_budget
                                    : reservation.data().remaining_after_reservation));
    if (child_authorization && bundle.registry_snapshot_fingerprint() !=
                                   child_authorization->data().registry_fingerprint) {
        throw ProgramChildSynthesisError("P_CHILD_SYNTHESIS_REGISTRY",
                                         "Compiled child changed the authorized registry");
    }
    if (child_authorization &&
        execution_guarantee_rank(bundle.execution_guarantee()) <
            execution_guarantee_rank(child_authorization->data().minimum_execution_guarantee)) {
        throw ProgramChildSynthesisError(
            "P_CHILD_SYNTHESIS_GUARANTEE",
            "Compiled child falls below the authorized guarantee floor");
    }
    if (bundle.source_hash() != proposal.source().source_hash() ||
        !std::includes(proposal.data().requested_capabilities.begin(),
                       proposal.data().requested_capabilities.end(),
                       bundle.capability_effect_closure().capabilities.begin(),
                       bundle.capability_effect_closure().capabilities.end()) ||
        !std::includes(proposal.data().requested_effects.begin(),
                       proposal.data().requested_effects.end(),
                       bundle.capability_effect_closure().effects.begin(),
                       bundle.capability_effect_closure().effects.end())) {
        throw std::runtime_error(
            "Compiled Program exceeds its synthesis proposal closure");
    }
    auto semantic = config_.validate_semantics(proposal, bundle, reservation);
    require_sha(semantic.validator_identity,
                "Synthesis semantic validator_identity");
    require_sha(semantic.contract_identity,
                "Synthesis semantic contract_identity");
    if (child_authorization &&
        (semantic.validator_identity != child_authorization->data().semantic_validator_identity ||
         semantic.contract_identity != child_authorization->data().semantic_contract_identity)) {
        throw ProgramChildSynthesisError(
            "P_CHILD_SYNTHESIS_SEMANTICS",
            "Child semantic validation changed the authorized contract");
    }
    const auto semantic_evidence = detail::canonical_json_bytes(semantic.evidence);
    if (semantic_evidence.size() > config_.max_semantic_evidence_bytes) {
        throw std::runtime_error("Program synthesis semantic evidence exceeds host byte limit");
    }
    auto validation = ProgramSynthesisValidationReceipt::create(
        {proposal.id(), reservation.id(), bundle.id(), semantic.validator_identity,
         semantic.contract_identity, semantic.accepted,
         detail::sha256_identity("program-synthesis-semantic-evidence/v1",
                                 semantic_evidence)});
    if (!semantic.accepted) {
        throw ProgramSynthesisValidationError(std::move(validation),
                                              std::move(semantic.evidence));
    }
    auto admission = config_.admission(proposal, bundle, reservation);
    if (admission.owner_scope != proposal.data().owner_scope) {
        throw std::runtime_error("Program synthesis admission changed owner scope");
    }
    if (child_authorization) {
        auto                     capabilities = admission.policy.allowed_capabilities();
        auto                     effects      = admission.policy.allowed_effects();
        auto                     modules      = admission.policy.allowed_module_digests();
        std::vector<std::string> source_modules;
        for (const auto& import : proposal.source().imports()) {
            source_modules.push_back(import.content_identity);
        }
        std::sort(capabilities.begin(), capabilities.end());
        std::sort(effects.begin(), effects.end());
        std::sort(modules.begin(), modules.end());
        std::sort(source_modules.begin(), source_modules.end());
        const auto& requested = proposal.data();
        if (!std::includes(requested.requested_capabilities.begin(),
                           requested.requested_capabilities.end(), capabilities.begin(),
                           capabilities.end()) ||
            !std::includes(requested.requested_effects.begin(), requested.requested_effects.end(),
                           effects.begin(), effects.end()) ||
            !std::includes(source_modules.begin(), source_modules.end(), modules.begin(),
                           modules.end())) {
            throw ProgramChildSynthesisError(
                "P_CHILD_SYNTHESIS_AUTHORITY",
                "Child admission policy widens the authorized capability, effect, or module grant");
        }
    }
    auto version = config_.catalog->admit(bundle, std::move(admission));
    auto receipt = ProgramSynthesisReceipt::create(
        {proposal.id(), reservation.id(), bundle.id(), version.id(),
         version.policy_snapshot().fingerprint()});
    return {std::move(reservation), std::move(bundle), std::move(validation),
            std::move(semantic.evidence), std::move(version), std::move(receipt)};
}

ProgramChildSynthesisRecord ProgramSynthesisGateway::continue_child(
    ProgramChildSynthesisRecord                                    record,
    const std::function<void(const ProgramChildSynthesisRecord&)>& publish) const {
    if (!publish) throw std::invalid_argument("Child synthesis requires durable stage publication");
    // The stages are one coroutine body; this form runs it to completion on the calling thread. A catalog whose store
    // completes only in a later turn of a host's event loop would never finish that wait.
    detail::CatalogRuntimeAccess::require_blocking_allowed(*config_.catalog, "ProgramSynthesisGateway::continue_child");
    return detail::run_to_completion(
        continue_child_async(std::move(record),
                             [&publish](const ProgramChildSynthesisRecord& next) -> asio::awaitable<void> {
                                 publish(next);
                                 co_return;
                             }),
        "ProgramSynthesisGateway::continue_child");
}

asio::awaitable<ProgramChildSynthesisRecord> ProgramSynthesisGateway::continue_child_async(
    ProgramChildSynthesisRecord                                              record,
    std::function<asio::awaitable<void>(const ProgramChildSynthesisRecord&)> publish) const {
    using State = ProgramChildSynthesisState;
    if (!publish) throw std::invalid_argument("Child synthesis requires durable stage publication");
    const auto save = [&](State state, json artifacts, std::string error = {}) -> asio::awaitable<void> {
        auto data        = record.data();
        data.previous_id = record.id();
        ++data.revision;
        data.state      = state;
        data.artifacts  = std::move(artifacts);
        data.error_code = std::move(error);
        auto next       = ProgramChildSynthesisRecord::create(std::move(data));
        co_await publish(next);  // Never start a stage until its claim is durable.
        record = std::move(next);
    };
    const auto decode = [](const json& value) { return detail::canonical_json_bytes(value); };
    const auto encode = [](std::string_view value) { return detail::parse_json_strict(value); };
    // No process can prove whether an uncommitted external validator ran. Do not replay it.
    if (record.data().state == State::Compiling || record.data().state == State::Validating) {
        co_await save(State::ReconciliationRequired, record.data().artifacts, "P_CHILD_SYNTHESIS_UNCERTAIN");
        co_return record;
    }
    if (record.data().state >= State::Bound) co_return record;
    const auto& proposal    = record.data().proposal;
    const auto& reservation = record.data().reservation;
    // Copies survive record replacement by the durable stage callback.
    const auto request  = proposal;
    const auto reserved = reservation;
    if (request.source().serialize_canonical().size() > config_.max_source_bytes)
        throw std::invalid_argument("Program synthesis source exceeds host byte limit");
    if (record.data().state == State::Reserved) {
        co_await save(State::Compiling, record.data().artifacts);
        auto bundle = config_.compiler->compile(
            request.source(), successor_budget_bounds(request.data().requested_budget));
        auto artifacts      = record.data().artifacts;
        artifacts["bundle"] = encode(bundle.serialize_canonical());
        co_await save(State::Compiled, std::move(artifacts));
    }
    if (record.data().state == State::Compiled) {
        co_await save(State::Validating, record.data().artifacts);
        auto       bundle         = ProgramBundle::parse(decode(record.data().artifacts.at("bundle")));
        const auto validate_async = config_.validate_semantics_async;
        auto       semantic       = validate_async
                                        ? co_await validate_async(request, bundle, reserved)
                                        : config_.validate_semantics(request, bundle, reserved);
        // As synthesize_child(): a decision is the grant's only when it names the grant's validator and contract.
        const auto& grant_data = record.data().grant.data();
        if (semantic.validator_identity != grant_data.semantic_validator_identity ||
            semantic.contract_identity != grant_data.semantic_contract_identity) {
            co_await save(State::Failed, record.data().artifacts, "P_CHILD_SYNTHESIS_SEMANTICS");
            co_return record;
        }
        const auto evidence = decode(semantic.evidence);
        if (evidence.size() > config_.max_semantic_evidence_bytes)
            throw std::runtime_error("Program synthesis semantic evidence exceeds host byte limit");
        auto validation = ProgramSynthesisValidationReceipt::create(
            {request.id(), reserved.id(), bundle.id(), semantic.validator_identity,
             semantic.contract_identity, semantic.accepted,
             detail::sha256_identity("program-synthesis-semantic-evidence/v1", evidence)});
        auto artifacts          = record.data().artifacts;
        artifacts["validation"] = encode(validation.serialize_canonical());
        artifacts["evidence"]   = std::move(semantic.evidence);
        if (!semantic.accepted) {
            co_await save(State::Failed, std::move(artifacts), "P_CHILD_SYNTHESIS_REJECTED");
            co_return record;
        }
        co_await save(State::Validated, std::move(artifacts));
    }
    if (record.data().state == State::Validated) {
        auto bundle       = ProgramBundle::parse(decode(record.data().artifacts.at("bundle")));
        auto admission    = config_.admission(request, bundle, reserved);
        json dependencies = json::array();
        for (const auto& r : admission.dependency_receipts)
            dependencies.push_back(
                json{{"dependency_id", r.dependency_id}, {"content_identity", r.content_identity}});
        auto artifacts         = record.data().artifacts;
        artifacts["admission"] = json{{"owner_scope", admission.owner_scope},
                                      {"profile", encode(admission.profile.serialize_canonical())},
                                      {"policy", encode(admission.policy.serialize_canonical())},
                                      {"dependency_receipts", dependencies}};
        co_await save(State::Admitting, std::move(artifacts));
    }
    if (record.data().state == State::Admitting) {
        auto        bundle = ProgramBundle::parse(decode(record.data().artifacts.at("bundle")));
        const auto& a      = record.data().artifacts.at("admission");
        ProgramAdmission admission{a.at("owner_scope").get<std::string>(),
                                   AdmissionProfile::parse(decode(a.at("profile"))),
                                   PolicySnapshot::parse(decode(a.at("policy"))),
                                   {}};
        for (const auto& r : a.at("dependency_receipts"))
            admission.dependency_receipts.push_back({r.at("dependency_id").get<std::string>(),
                                                     r.at("content_identity").get<std::string>()});
        auto version = co_await config_.catalog->admit_async(bundle, std::move(admission));
        auto receipt =
            ProgramSynthesisReceipt::create({request.id(), reserved.id(), bundle.id(), version.id(),
                                             version.policy_snapshot().fingerprint()});
        auto artifacts       = record.data().artifacts;
        artifacts["version"] = encode(version.serialize_canonical());
        artifacts["receipt"] = encode(receipt.serialize_canonical());
        co_await save(State::Admitted, std::move(artifacts));
    }
    if (record.data().state == State::Admitted) {
        auto        bundle  = ProgramBundle::parse(decode(record.data().artifacts.at("bundle")));
        auto        version = ProgramVersion::parse(decode(record.data().artifacts.at("version")));
        const auto& b       = request.data().requested_budget;
        if (b.max_dynamic_compiles > UINT32_MAX)
            throw std::invalid_argument(
                "Synthesized child compile budget exceeds module link range");
        BudgetLimits      budget{b.wall_time_ms,
                            b.model_tokens,
                            b.monetary_microunits,
                            b.max_concurrency,
                            b.max_program_operations,
                            b.max_core_steps,
                            static_cast<std::uint32_t>(b.max_dynamic_compiles),
                            b.max_child_depth,
                            b.max_total_children};
        ProgramModuleData module_data;
        module_data.owner_scope = request.data().owner_scope;
        module_data.coordinate  = {"synthesis", "child", "1.0.0", ""};
        module_data.attestation_id =
            authorize_program_child_synthesis(request, record.data().grant, record.data().parent)
                .id();
        module_data.allowed_capabilities = bundle.capability_effect_closure().capabilities;
        module_data.declared_effects     = bundle.capability_effect_closure().effects;
        module_data.children.push_back({record.data().binding_name,
                                        version.id(),
                                        {{"input", bundle.input_contract()}},
                                        {{"output", bundle.output_contract()}},
                                        module_data.allowed_capabilities,
                                        module_data.declared_effects,
                                        budget,
                                        record.data().grant.data().minimum_execution_guarantee});
        auto             module = ProgramModule::create(std::move(module_data));
        ModuleResolution resolution{module.coordinate(), {module}, {}};
        auto             link =
            link_module_child(resolution, module, record.data().binding_name, bundle, version);
        auto artifacts      = record.data().artifacts;
        artifacts["module"] = encode(module.serialize_canonical());
        artifacts["link"]   = encode(link.serialize_canonical());
        co_await save(State::Bound, std::move(artifacts));
    }
    co_return record;
}

}  // namespace neograph::program
