#include <neograph/program/module.h>

#include "canonical_json.h"
#include "lock_audit.h"
#include "record_v3_typed.h"

#include <algorithm>
#include <charconv>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace neograph::program {
namespace {

void require_nonempty(std::string_view value, std::string_view field) {
    detail::validate_token(value, field);
}

void require_digest(std::string_view value, std::string_view field) {
    if (!detail::is_sha256_identity(value))
        throw std::invalid_argument(std::string(field) + " must be a sha256: identity");
}

void require_semver(std::string_view value, std::string_view field) {
    if (!detail::is_semantic_version(value))
        throw std::invalid_argument(std::string(field) + " must be valid SemVer");
}

std::string required_string(const json& value, std::string_view field) {
    const auto key = std::string(field);
    if (!value.contains(key) || !value[key].is_string())
        throw std::invalid_argument(key + " must be a string");
    auto result = value[key].get<std::string>();
    detail::validate_utf8(result);
    return result;
}

std::uint64_t required_u64(const json& value, std::string_view field) {
    const auto key = std::string(field);
    if (!value.contains(key) || !value[key].is_number_unsigned())
        throw std::invalid_argument(key + " must be an unsigned integer");
    return value[key].get<unsigned long long>();
}

std::uint32_t required_u32(const json& value, std::string_view field) {
    const auto number = required_u64(value, field);
    if (number > std::numeric_limits<std::uint32_t>::max())
        throw std::invalid_argument(std::string(field) + " is outside the uint32 range");
    return static_cast<std::uint32_t>(number);
}

void require_object(const json& value, std::string_view field) {
    if (!value.is_object()) throw std::invalid_argument(std::string(field) + " must be an object");
}

void require_array(const json& value, std::string_view field) {
    if (!value.is_array()) throw std::invalid_argument(std::string(field) + " must be an array");
}

std::vector<std::string> read_string_list(const json& value, std::string_view field) {
    require_array(value, field);
    std::vector<std::string> result;
    for (const auto& item : value) {
        if (!item.is_string())
            throw std::invalid_argument(std::string(field) + " must contain strings");
        auto string_value = item.get<std::string>();
        detail::validate_utf8(string_value);
        result.push_back(std::move(string_value));
    }
    return result;
}

void sort_and_reject_duplicates(std::vector<std::string>& values, std::string_view field) {
    std::sort(values.begin(), values.end());
    if (std::adjacent_find(values.begin(), values.end()) != values.end())
        throw std::invalid_argument(std::string(field) + " contains a duplicate");
}

std::vector<std::string> parse_strings(const json& value, std::string_view field) {
    auto result = read_string_list(value, field);
    sort_and_reject_duplicates(result, field);
    return result;
}

json encode_budget(const BudgetLimits& budget) {
    return json{{"wall_time_ms", budget.wall_time_ms},
                {"model_tokens", budget.model_tokens},
                {"monetary_microunits", budget.monetary_microunits},
                {"max_concurrency", budget.max_concurrency},
                {"max_program_operations", budget.max_program_operations},
                {"max_core_steps", budget.max_core_steps},
                {"max_dynamic_compiles", budget.max_dynamic_compiles},
                {"max_child_depth", budget.max_child_depth},
                {"max_total_children", budget.max_total_children}};
}

BudgetLimits read_budget(const json& value) {
    require_object(value, "child budget");
    detail::reject_unknown_fields(
        value, "child budget",
        {"wall_time_ms", "model_tokens", "monetary_microunits", "max_concurrency",
         "max_program_operations", "max_core_steps", "max_dynamic_compiles", "max_child_depth",
         "max_total_children"});
    return BudgetLimits{required_u64(value, "wall_time_ms"),
                        required_u64(value, "model_tokens"),
                        required_u64(value, "monetary_microunits"),
                        required_u32(value, "max_concurrency"),
                        required_u64(value, "max_program_operations"),
                        required_u64(value, "max_core_steps"),
                        required_u32(value, "max_dynamic_compiles"),
                        required_u32(value, "max_child_depth"),
                        required_u64(value, "max_total_children")};
}

void validate_child_budget_limits(const BudgetLimits& budget,
                                  std::uint32_t       max_supported_child_depth) {
    if (budget.max_concurrency == 0 || budget.max_program_operations == 0 ||
        budget.max_core_steps == 0 || budget.max_child_depth > max_supported_child_depth) {
        throw std::invalid_argument("Child budget must contain positive finite limits");
    }
}

BudgetLimits parse_budget(const json& value, std::uint32_t max_supported_child_depth) {
    const auto result = read_budget(value);
    validate_child_budget_limits(result, max_supported_child_depth);
    return result;
}

json encode_coordinate_without_identity(const ModuleCoordinate& coordinate) {
    return json{{"namespace", coordinate.namespace_name},
                {"name", coordinate.name},
                {"semantic_version", coordinate.semantic_version}};
}

json encode_coordinate(const ModuleCoordinate& coordinate) {
    auto result = encode_coordinate_without_identity(coordinate);
    result["content_identity"] = coordinate.content_identity;
    return result;
}

ModuleCoordinate parse_coordinate(const json& value) {
    require_object(value, "module coordinate");
    detail::reject_unknown_fields(value, "module coordinate",
                                  {"namespace", "name", "semantic_version", "content_identity"});
    ModuleCoordinate result{required_string(value, "namespace"), required_string(value, "name"),
                            required_string(value, "semantic_version"),
                            required_string(value, "content_identity")};
    require_nonempty(result.namespace_name, "Module namespace");
    require_nonempty(result.name, "Module name");
    require_semver(result.semantic_version, "Module semantic_version");
    require_digest(result.content_identity, "Module content_identity");
    return result;
}

json encode_contract(const ContractRecord& contract) {
    return json{{"schema_version", contract.schema_version}, {"schema", contract.schema}};
}

ContractRecord parse_contract(const json& value) {
    require_object(value, "module port contract");
    detail::reject_unknown_fields(value, "module port contract", {"schema_version", "schema"});
    ContractRecord result{required_u32(value, "schema_version"),
                          value.contains("schema") ? value["schema"] : json::object()};
    validate_contract_schema(result, "module port contract");
    return result;
}

json encode_port(const ModulePort& port) {
    return json{{"name", port.name}, {"contract", encode_contract(port.contract)}};
}

ModulePort parse_port(const json& value) {
    require_object(value, "module port");
    detail::reject_unknown_fields(value, "module port", {"name", "contract"});
    ModulePort result{required_string(value, "name"), parse_contract(value.at("contract"))};
    require_nonempty(result.name, "Module port name");
    return result;
}

json encode_child(const ChildProgramDescriptor& child) {
    json inputs = json::array();
    for (const auto& port : child.inputs) inputs.push_back(encode_port(port));
    json outputs = json::array();
    for (const auto& port : child.outputs) outputs.push_back(encode_port(port));
    return json{{"name", child.name},
                {"program_version_id", child.program_version_id},
                {"inputs", std::move(inputs)},
                {"outputs", std::move(outputs)},
                {"required_capabilities", child.required_capabilities},
                {"required_effects", child.required_effects},
                {"budget", encode_budget(child.budget)},
                {"minimum_execution_guarantee",
                 std::string(to_string(child.minimum_execution_guarantee))}};
}

ChildProgramDescriptor parse_child(const json& value) {
    require_object(value, "child program");
    detail::reject_unknown_fields(value, "child program",
                                  {"name", "program_version_id", "inputs", "outputs",
                                   "required_capabilities", "required_effects", "budget",
                                   "minimum_execution_guarantee"});
    ChildProgramDescriptor result;
    result.name = required_string(value, "name");
    result.program_version_id = required_string(value, "program_version_id");
    require_digest(result.program_version_id, "Child program_version_id");
    require_array(value.at("inputs"), "child inputs");
    require_array(value.at("outputs"), "child outputs");
    for (const auto& item : value.at("inputs")) result.inputs.push_back(parse_port(item));
    for (const auto& item : value.at("outputs")) result.outputs.push_back(parse_port(item));
    result.required_capabilities = parse_strings(value.at("required_capabilities"),
                                                 "required_capabilities");
    result.required_effects = parse_strings(value.at("required_effects"), "required_effects");
    result.budget = parse_budget(value.at("budget"), MAX_REPRESENTABLE_CHILD_DEPTH);
    result.minimum_execution_guarantee =
        execution_guarantee_from_string(required_string(value, "minimum_execution_guarantee"));
    return result;
}

json structural_body(const ProgramModuleData& data) {
    json dependencies = json::array();
    for (const auto& dependency : data.dependencies)
        dependencies.push_back(encode_coordinate(dependency));
    json children = json::array();
    for (const auto& child : data.children) children.push_back(encode_child(child));
    json body{{"owner_scope", data.owner_scope},
              {"coordinate", encode_coordinate_without_identity(data.coordinate)},
              {"attestation_id", data.attestation_id},
              {"dependencies", std::move(dependencies)},
              {"children", std::move(children)},
              {"allowed_capabilities", data.allowed_capabilities},
              {"declared_effects", data.declared_effects}};
    if (data.pure_javascript_source.has_value()) {
        body["pure_javascript_source"] = *data.pure_javascript_source;
    }
    return body;
}

std::string structural_identity(const ProgramModuleData& data) {
    return detail::sha256_identity("program-module/v1", detail::canonical_json_bytes(structural_body(data)));
}

bool contains(const std::vector<std::string>& values, std::string_view wanted) {
    return std::find(values.begin(), values.end(), wanted) != values.end();
}

void validate_ports(const std::vector<ModulePort>& ports, std::string_view field) {
    std::set<std::string> names;
    for (const auto& port : ports) {
        require_nonempty(port.name, "Module port name");
        if (!names.insert(port.name).second)
            throw std::invalid_argument(std::string(field) + " contains duplicate port names");
        validate_contract_schema(port.contract, std::string(field) + "/" + port.name);
    }
}

void normalize_child_requirements(ChildProgramDescriptor& child) {
    std::sort(child.required_capabilities.begin(), child.required_capabilities.end());
    std::sort(child.required_effects.begin(), child.required_effects.end());
    if (std::adjacent_find(child.required_capabilities.begin(),
                           child.required_capabilities.end()) != child.required_capabilities.end())
        throw std::invalid_argument("Child required_capabilities contains a duplicate");
    if (std::adjacent_find(child.required_effects.begin(), child.required_effects.end()) !=
        child.required_effects.end())
        throw std::invalid_argument("Child required_effects contains a duplicate");
}

void validate_module_data(ProgramModuleData& data) {
    require_nonempty(data.owner_scope, "Module owner_scope");
    require_nonempty(data.coordinate.namespace_name, "Module namespace");
    require_nonempty(data.coordinate.name, "Module name");
    require_semver(data.coordinate.semantic_version, "Module semantic_version");
    require_nonempty(data.attestation_id, "Module attestation_id");
    if (data.pure_javascript_source.has_value()) {
        if (data.pure_javascript_source->empty()) {
            throw std::invalid_argument("Module pure_javascript_source must not be empty");
        }
        detail::validate_utf8(*data.pure_javascript_source);
    }
    for (auto& dependency : data.dependencies) {
        require_nonempty(dependency.namespace_name, "Module dependency namespace");
        require_nonempty(dependency.name, "Module dependency name");
        require_semver(dependency.semantic_version, "Module dependency semantic_version");
        require_digest(dependency.content_identity, "Module dependency content_identity");
    }
    std::sort(data.dependencies.begin(), data.dependencies.end(), [](const auto& lhs, const auto& rhs) {
        return std::tie(lhs.namespace_name, lhs.name, lhs.semantic_version, lhs.content_identity) <
               std::tie(rhs.namespace_name, rhs.name, rhs.semantic_version, rhs.content_identity);
    });
    if (std::adjacent_find(data.dependencies.begin(), data.dependencies.end()) != data.dependencies.end())
        throw std::invalid_argument("Module dependencies contain a duplicate coordinate");

    std::sort(data.children.begin(), data.children.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.name < rhs.name;
    });
    std::sort(data.allowed_capabilities.begin(), data.allowed_capabilities.end());
    std::sort(data.declared_effects.begin(), data.declared_effects.end());
    if (std::adjacent_find(data.allowed_capabilities.begin(), data.allowed_capabilities.end()) !=
        data.allowed_capabilities.end())
        throw std::invalid_argument("Module allowed_capabilities contains a duplicate");
    if (std::adjacent_find(data.declared_effects.begin(), data.declared_effects.end()) !=
        data.declared_effects.end())
        throw std::invalid_argument("Module declared_effects contains a duplicate");
    for (auto& child : data.children) {
        normalize_child_requirements(child);
        require_nonempty(child.name, "Child name");
        require_digest(child.program_version_id, "Child program_version_id");
        validate_ports(child.inputs, "child inputs");
        validate_ports(child.outputs, "child outputs");
        for (const auto& capability : child.required_capabilities) {
            require_nonempty(capability, "Child capability");
            if (!contains(data.allowed_capabilities, capability))
                throw std::invalid_argument("Child capability widens module authority");
        }
        for (const auto& effect : child.required_effects) {
            require_nonempty(effect, "Child effect");
            if (!contains(data.declared_effects, effect))
                throw std::invalid_argument("Child effect widens module authority");
        }
        if (execution_guarantee_rank(child.minimum_execution_guarantee) == 0) {
            throw std::invalid_argument("Child minimum_execution_guarantee is unsupported");
        }
        if (child.budget.max_concurrency == 0 || child.budget.max_program_operations == 0 ||
            child.budget.max_core_steps == 0 ||
            child.budget.max_child_depth > MAX_REPRESENTABLE_CHILD_DEPTH) {
            throw std::invalid_argument("Child budget must contain positive finite limits");
        }
    }
    if (std::adjacent_find(data.children.begin(), data.children.end(),
                           [](const auto& lhs, const auto& rhs) { return lhs.name == rhs.name; }) !=
        data.children.end())
        throw std::invalid_argument("Module children contain a duplicate name");
}

json module_body(const ProgramModuleData& data, std::string_view id) {
    auto body = structural_body(data);
    body["format"] = "neograph-program-module";
    body["storage_schema_version"] = ProgramModule::STORAGE_SCHEMA_VERSION;
    body["id"] = std::string(id);
    body["coordinate"]["content_identity"] = std::string(id);
    body["lifecycle"] = std::string(to_string(data.lifecycle));
    return body;
}

std::string dependency_root(std::vector<DependencyReceipt> receipts) {
    std::sort(receipts.begin(), receipts.end(), [](const auto& lhs, const auto& rhs) {
        return std::tie(lhs.dependency_id, lhs.content_identity) <
               std::tie(rhs.dependency_id, rhs.content_identity);
    });
    if (receipts.empty()) return detail::sha256_identity("program-import-empty/v1", "");
    std::vector<std::string> level;
    for (const auto& receipt : receipts) {
        const json leaf{{"source_id", receipt.dependency_id},
                        {"content_identity", receipt.content_identity}};
        level.push_back(detail::sha256_identity("program-import-leaf/v1",
                                                detail::canonical_json_bytes(leaf)));
    }
    while (level.size() > 1) {
        if (level.size() % 2 != 0) level.push_back(level.back());
        std::vector<std::string> next;
        for (std::size_t index = 0; index < level.size(); index += 2)
            next.push_back(detail::sha256_identity("program-import-node/v1",
                                                   level[index] + level[index + 1]));
        level = std::move(next);
    }
    return level.front();
}

json contract_body(const ContractRecord& contract) {
    return json{{"schema_version", contract.schema_version}, {"schema", contract.schema}};
}

std::string contract_identity(const ContractRecord& contract) {
    return detail::sha256_identity("program-module-port-contract/v1",
                                   detail::canonical_json_bytes(contract_body(contract)));
}

bool budget_leq(const BudgetLimits& lhs, const BudgetLimits& rhs) {
    return lhs.wall_time_ms <= rhs.wall_time_ms &&
           lhs.model_tokens <= rhs.model_tokens &&
           lhs.monetary_microunits <= rhs.monetary_microunits &&
           lhs.max_concurrency <= rhs.max_concurrency &&
           lhs.max_program_operations <= rhs.max_program_operations &&
           lhs.max_core_steps <= rhs.max_core_steps &&
           lhs.max_dynamic_compiles <= rhs.max_dynamic_compiles &&
           lhs.max_child_depth <= rhs.max_child_depth &&
           lhs.max_total_children <= rhs.max_total_children;
}

bool budget_positive(const BudgetLimits& budget, std::uint32_t max_supported_child_depth) {
    // Zero is a valid attenuation for an unused resource (notably dynamic
    // compilation and nested children). Execution itself still needs a
    // positive operation, step, and concurrency allowance.
    return budget.max_concurrency != 0 && budget.max_program_operations != 0 &&
           budget.max_core_steps != 0 &&
           budget.max_child_depth <= max_supported_child_depth;
}

bool budget_covers_requirements(const BudgetLimits& budget,
                                const std::vector<BudgetRequirement>& requirements) {
    for (const auto& requirement : requirements) {
        std::uint64_t granted = 0;
        if (requirement.resource == "wall_time_ms")
            granted = budget.wall_time_ms;
        else if (requirement.resource == "model_tokens")
            granted = budget.model_tokens;
        else if (requirement.resource == "monetary_microunits")
            granted = budget.monetary_microunits;
        else if (requirement.resource == "max_concurrency")
            granted = budget.max_concurrency;
        else if (requirement.resource == "max_program_operations")
            granted = budget.max_program_operations;
        else if (requirement.resource == "max_core_steps")
            granted = budget.max_core_steps;
        else if (requirement.resource == "max_dynamic_compiles")
            granted = budget.max_dynamic_compiles;
        else if (requirement.resource == "max_child_depth")
            granted = budget.max_child_depth;
        else if (requirement.resource == "max_total_children")
            granted = budget.max_total_children;
        else
            return false;
        if (granted < requirement.maximum) return false;
    }
    return true;
}

bool is_plain_canonical_ascii(std::string_view value) noexcept {
    for (const unsigned char ch : value) {
        if (ch < 0x20u || ch >= 0x7fu || ch == '"' || ch == '\\') return false;
    }
    return true;
}

void append_canonical_string(std::string& out, std::string_view value) {
    if (is_plain_canonical_ascii(value)) {
        out.push_back('"');
        out.append(value);
        out.push_back('"');
        return;
    }
    out.append(detail::canonical_json_bytes(json(std::string(value))));
}

void append_u64(std::string& out, std::uint64_t value) {
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    (void)ec;
    out.append(buf, static_cast<std::size_t>(ptr - buf));
}

void append_string_array(std::string& out, const std::vector<std::string>& items) {
    out.push_back('[');
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i != 0) out.push_back(',');
        append_canonical_string(out, items[i]);
    }
    out.push_back(']');
}

void assemble_link_id_and_canonical(const ModuleLinkReceiptData&     data,
                                    std::optional<std::string_view>  expected_id,
                                    std::string&                     out_id,
                                    std::string&                     out_canonical) {
    std::string for_hash;
    for_hash.reserve(800 + data.child_name.size() + data.owner_scope.size());
    for_hash.append("{\"budget\":{\"max_child_depth\":");
    append_u64(for_hash, data.budget.max_child_depth);
    for_hash.append(",\"max_concurrency\":");
    append_u64(for_hash, data.budget.max_concurrency);
    for_hash.append(",\"max_core_steps\":");
    append_u64(for_hash, data.budget.max_core_steps);
    for_hash.append(",\"max_dynamic_compiles\":");
    append_u64(for_hash, data.budget.max_dynamic_compiles);
    for_hash.append(",\"max_program_operations\":");
    append_u64(for_hash, data.budget.max_program_operations);
    for_hash.append(",\"max_total_children\":");
    append_u64(for_hash, data.budget.max_total_children);
    for_hash.append(",\"model_tokens\":");
    append_u64(for_hash, data.budget.model_tokens);
    for_hash.append(",\"monetary_microunits\":");
    append_u64(for_hash, data.budget.monetary_microunits);
    for_hash.append(",\"wall_time_ms\":");
    append_u64(for_hash, data.budget.wall_time_ms);
    for_hash.append("},\"child_bundle_id\":");
    append_canonical_string(for_hash, data.child_bundle_id);
    for_hash.append(",\"child_input_contract_fingerprint\":");
    append_canonical_string(for_hash, data.child_input_contract_fingerprint);
    for_hash.append(",\"child_name\":");
    append_canonical_string(for_hash, data.child_name);
    for_hash.append(",\"child_output_contract_fingerprint\":");
    append_canonical_string(for_hash, data.child_output_contract_fingerprint);
    for_hash.append(",\"child_program_version_id\":");
    append_canonical_string(for_hash, data.child_program_version_id);
    for_hash.append(",\"dependency_merkle_root\":");
    append_canonical_string(for_hash, data.dependency_merkle_root);
    for_hash.append(",\"format\":");
    append_canonical_string(for_hash, detail::kModuleLinkReceiptFormat);
    for_hash.append(",\"granted_capabilities\":");
    append_string_array(for_hash, data.granted_capabilities);
    for_hash.append(",\"granted_effects\":");
    append_string_array(for_hash, data.granted_effects);
    for_hash.append(",\"id\":\"");
    const std::size_t id_insert_pos = for_hash.size();
    for_hash.append("\",\"minimum_execution_guarantee\":");
    append_canonical_string(for_hash, to_string(data.minimum_execution_guarantee));
    for_hash.append(",\"owner_scope\":");
    append_canonical_string(for_hash, data.owner_scope);
    for_hash.append(",\"parent_module_id\":");
    append_canonical_string(for_hash, data.parent_module_id);
    for_hash.append(",\"storage_schema_version\":");
    append_u64(for_hash, ModuleLinkReceipt::STORAGE_SCHEMA_VERSION);
    for_hash.push_back('}');

    if (neograph::detail::canonical_json_text_charge_bound(for_hash.size()) >
        neograph::detail::MAX_JSON_BYTES) {
        neograph::detail::validate_canonical_json_text_limits(for_hash);
    }
    out_id = detail::sha256_identity("program-module-link/v1", for_hash);
    if (expected_id && out_id != *expected_id)
        throw std::invalid_argument("Stored ModuleLinkReceipt id does not match its body");

    out_canonical.clear();
    out_canonical.reserve(for_hash.size() + out_id.size());
    out_canonical.append(for_hash, 0, id_insert_pos);
    out_canonical.append(out_id);
    out_canonical.append(for_hash, id_insert_pos, for_hash.size() - id_insert_pos);
    if (neograph::detail::canonical_json_text_charge_bound(out_canonical.size()) >
        neograph::detail::MAX_JSON_BYTES) {
        neograph::detail::validate_canonical_json_text_limits(out_canonical);
    }
}

void validate_link_data(ModuleLinkReceiptData& data) {
    require_nonempty(data.owner_scope, "Module link owner_scope");
    require_digest(data.parent_module_id, "Module link parent_module_id");
    require_digest(data.dependency_merkle_root, "Module link dependency_merkle_root");
    require_nonempty(data.child_name, "Module link child_name");
    require_digest(data.child_program_version_id, "Module link child_program_version_id");
    require_digest(data.child_bundle_id, "Module link child_bundle_id");
    require_digest(data.child_input_contract_fingerprint,
                   "Module link child_input_contract_fingerprint");
    require_digest(data.child_output_contract_fingerprint,
                   "Module link child_output_contract_fingerprint");
    if (!budget_positive(data.budget, MAX_REPRESENTABLE_CHILD_DEPTH))
        throw std::invalid_argument("Module link budget must contain positive finite limits");
    std::sort(data.granted_capabilities.begin(), data.granted_capabilities.end());
    std::sort(data.granted_effects.begin(), data.granted_effects.end());
    if (std::adjacent_find(data.granted_capabilities.begin(),
                           data.granted_capabilities.end()) != data.granted_capabilities.end())
        throw std::invalid_argument("Module link capabilities contain a duplicate");
    if (std::adjacent_find(data.granted_effects.begin(), data.granted_effects.end()) !=
        data.granted_effects.end())
        throw std::invalid_argument("Module link effects contain a duplicate");
    for (const auto& value : data.granted_capabilities)
        require_nonempty(value, "Module link capability");
    for (const auto& value : data.granted_effects) require_nonempty(value, "Module link effect");
    if (execution_guarantee_rank(data.minimum_execution_guarantee) == 0) {
        throw std::invalid_argument("Module link minimum_execution_guarantee is unsupported");
    }
}

}  // namespace

std::string_view to_string(ModuleLifecycle state) noexcept {
    switch (state) {
        case ModuleLifecycle::Active:
            return "active";
        case ModuleLifecycle::Deprecated:
            return "deprecated";
        case ModuleLifecycle::Quarantined:
            return "quarantined";
        case ModuleLifecycle::Revoked:
            return "revoked";
    }
    return "unknown";
}

ModuleLifecycle module_lifecycle_from_string(std::string_view value) {
    if (value == "active") return ModuleLifecycle::Active;
    if (value == "deprecated") return ModuleLifecycle::Deprecated;
    if (value == "quarantined") return ModuleLifecycle::Quarantined;
    if (value == "revoked") return ModuleLifecycle::Revoked;
    throw std::invalid_argument("Unknown module lifecycle: " + std::string(value));
}

std::string ModuleCoordinate::qualified_name() const {
    return namespace_name + ":" + name + "@" + semantic_version;
}

struct ProgramModule::Impl {
    ProgramModuleData data;
    std::string       id;
};

ProgramModule::ProgramModule(std::shared_ptr<const Impl> impl) : impl_(std::move(impl)) {}

ProgramModule ProgramModule::create(ProgramModuleData data) {
    validate_module_data(data);
    const auto computed = structural_identity(data);
    if (!data.coordinate.content_identity.empty() && data.coordinate.content_identity != computed)
        throw std::invalid_argument("Module content_identity does not match its immutable body");
    data.coordinate.content_identity = computed;
    auto result = std::make_shared<Impl>();
    result->id = computed;
    result->data = std::move(data);
    return ProgramModule(std::move(result));
}

ProgramModule ProgramModule::with_lifecycle(const ProgramModule& module, ModuleLifecycle lifecycle) {
    auto data = module.impl_->data;
    data.lifecycle = lifecycle;
    return create(std::move(data));
}

ProgramModule ProgramModule::parse(std::string_view stored_bytes) {
    const auto value = detail::parse_json_strict(stored_bytes);
    require_object(value, "Stored ProgramModule");
    detail::reject_unknown_fields(value, "Stored ProgramModule",
                                  {"format", "storage_schema_version", "id", "owner_scope",
                                   "coordinate", "attestation_id", "lifecycle", "dependencies",
                                   "pure_javascript_source", "children", "allowed_capabilities",
                                   "declared_effects"});
    if (required_string(value, "format") != "neograph-program-module")
        throw std::invalid_argument("Stored ProgramModule has unknown format");
    if (required_u32(value, "storage_schema_version") != STORAGE_SCHEMA_VERSION)
        throw std::invalid_argument("Stored ProgramModule schema version is unsupported");
    const auto stored_id = required_string(value, "id");
    require_digest(stored_id, "Stored ProgramModule id");
    ProgramModuleData data;
    data.owner_scope = required_string(value, "owner_scope");
    data.coordinate = parse_coordinate(value.at("coordinate"));
    data.attestation_id = required_string(value, "attestation_id");
    data.lifecycle = module_lifecycle_from_string(required_string(value, "lifecycle"));
    if (value.contains("pure_javascript_source")) {
        data.pure_javascript_source = required_string(value, "pure_javascript_source");
    }
    require_array(value.at("dependencies"), "module dependencies");
    for (const auto& item : value.at("dependencies")) data.dependencies.push_back(parse_coordinate(item));
    require_array(value.at("children"), "module children");
    for (const auto& item : value.at("children")) data.children.push_back(parse_child(item));
    data.allowed_capabilities = parse_strings(value.at("allowed_capabilities"), "allowed_capabilities");
    data.declared_effects = parse_strings(value.at("declared_effects"), "declared_effects");
    auto result = create(std::move(data));
    if (result.id() != stored_id || result.coordinate().content_identity != stored_id)
        throw std::invalid_argument("Stored ProgramModule id does not match its body");
    if (result.coordinate() != parse_coordinate(value.at("coordinate")))
        throw std::invalid_argument("Stored ProgramModule coordinate does not match its body");
    return result;
}

const std::string& ProgramModule::owner_scope() const noexcept { return impl_->data.owner_scope; }
const ModuleCoordinate& ProgramModule::coordinate() const noexcept { return impl_->data.coordinate; }
const std::string& ProgramModule::attestation_id() const noexcept { return impl_->data.attestation_id; }
ModuleLifecycle ProgramModule::lifecycle() const noexcept { return impl_->data.lifecycle; }
const std::vector<ModuleCoordinate>& ProgramModule::dependencies() const noexcept {
    return impl_->data.dependencies;
}
const std::vector<ChildProgramDescriptor>& ProgramModule::children() const noexcept {
    return impl_->data.children;
}
const std::optional<std::string>& ProgramModule::pure_javascript_source() const noexcept {
    return impl_->data.pure_javascript_source;
}
const std::vector<std::string>& ProgramModule::allowed_capabilities() const noexcept {
    return impl_->data.allowed_capabilities;
}
const std::vector<std::string>& ProgramModule::declared_effects() const noexcept {
    return impl_->data.declared_effects;
}
const std::string& ProgramModule::id() const noexcept { return impl_->id; }
std::string ProgramModule::serialize_canonical() const {
    return detail::canonical_json_bytes(module_body(impl_->data, impl_->id));
}

std::string ModuleResolution::dependency_merkle_root() const {
    return ::neograph::program::dependency_root(receipts);
}

std::vector<ImportRef> ModuleResolution::imports() const {
    std::vector<ImportRef> result;
    result.reserve(receipts.size());
    for (const auto& receipt : receipts) result.push_back({receipt.dependency_id, receipt.content_identity});
    return result;
}

std::vector<ModuleCoordinate> ModuleResolution::coordinates() const {
    std::vector<ModuleCoordinate> result;
    result.reserve(modules.size());
    for (const auto& module : modules) result.push_back(module.coordinate());
    std::sort(result.begin(), result.end(), [](const auto& lhs, const auto& rhs) {
        return std::tie(lhs.namespace_name, lhs.name, lhs.semantic_version,
                        lhs.content_identity) <
               std::tie(rhs.namespace_name, rhs.name, rhs.semantic_version,
                        rhs.content_identity);
    });
    return result;
}

void validate_module_resolution(const ModuleResolution& resolution) {
    require_digest(resolution.root.content_identity, "Module resolution root content_identity");
    if (resolution.modules.empty())
        throw std::invalid_argument("Module resolution must contain its root module");
    const auto root = std::find_if(resolution.modules.begin(), resolution.modules.end(),
                                   [&](const auto& module) {
                                       return module.id() == resolution.root.content_identity;
                                   });
    if (root == resolution.modules.end() || root->coordinate() != resolution.root)
        throw std::invalid_argument("Module resolution root is not an exact resolved module");

    std::map<std::string, const ProgramModule*, std::less<>> by_id;
    std::set<std::string, std::less<>> qualified_names;
    for (const auto& module : resolution.modules) {
        if (!by_id.emplace(module.id(), &module).second)
            throw std::invalid_argument("Module resolution contains a duplicate content identity");
        if (!qualified_names.insert(module.coordinate().qualified_name()).second)
            throw std::invalid_argument("Module resolution contains a coordinate collision");
        if (module.coordinate().content_identity != module.id())
            throw std::invalid_argument("Module coordinate identity does not match module id");
        if (module.lifecycle() != ModuleLifecycle::Active)
            throw std::invalid_argument("Module resolution contains a non-active module");
    }
    for (const auto& module : resolution.modules) {
        for (const auto& dependency : module.dependencies()) {
            const auto found = by_id.find(dependency.content_identity);
            if (found == by_id.end() || found->second->coordinate() != dependency)
                throw std::invalid_argument("Module resolution contains an unpinned dependency");
        }
    }
    std::set<std::string, std::less<>> active;
    std::set<std::string, std::less<>> visited;
    std::function<void(const ProgramModule&)> visit = [&](const ProgramModule& module) {
        if (!active.insert(module.id()).second)
            throw std::invalid_argument("Module resolution dependency cycle detected");
        if (!visited.insert(module.id()).second) {
            active.erase(module.id());
            return;
        }
        for (const auto& dependency : module.dependencies()) visit(*by_id.at(dependency.content_identity));
        active.erase(module.id());
    };
    visit(*root);
    if (visited.size() != by_id.size())
        throw std::invalid_argument("Module resolution contains an unreachable module");

    // A one-module, dependency-free link assembled by legacy callers has no
    // receipt to carry. Any real closure must carry a receipt for every exact
    // coordinate; accepting an omitted receipt in a multi-module graph would
    // make an import unpinned.
    if (resolution.receipts.empty()) {
        if (by_id.size() != 1 || !root->dependencies().empty())
            throw std::invalid_argument("Module resolution has unpinned imports");
        return;
    }
    std::set<std::string, std::less<>> receipt_ids;
    for (const auto& receipt : resolution.receipts) {
        require_nonempty(receipt.dependency_id, "Module dependency receipt id");
        require_digest(receipt.content_identity, "Module dependency receipt identity");
        if (!receipt_ids.insert(receipt.dependency_id).second)
            throw std::invalid_argument("Module resolution contains duplicate dependency receipts");
        const auto found = by_id.find(receipt.content_identity);
        if (found == by_id.end() || found->second->coordinate().qualified_name() != receipt.dependency_id)
            throw std::invalid_argument("Module dependency receipt is not bound to its coordinate");
    }
    if (receipt_ids.size() != by_id.size())
        throw std::invalid_argument("Module resolution receipts do not cover the full closure");
}

struct VerifiedModuleResolver::Impl {
    ModuleResolution                             resolution;
    std::map<std::string, ModuleCoordinate>      coordinates;
    std::unordered_map<std::string, std::string> receipt_identities;
};

VerifiedModuleResolver::VerifiedModuleResolver(ModuleResolution resolution)
    : impl_(std::make_unique<Impl>()) {
    validate_module_resolution(resolution);
    if (resolution.receipts.empty())
        throw std::invalid_argument(
            "VerifiedModuleResolver requires non-empty ModuleResolution receipts");
    impl_->resolution = std::move(resolution);
    impl_->receipt_identities.reserve(impl_->resolution.receipts.size());
    for (const auto& module : impl_->resolution.modules)
        impl_->coordinates.emplace(module.coordinate().qualified_name(), module.coordinate());
    for (const auto& receipt : impl_->resolution.receipts)
        impl_->receipt_identities.emplace(receipt.dependency_id, receipt.content_identity);
}

VerifiedModuleResolver::VerifiedModuleResolver(VerifiedModuleResolver&&) noexcept = default;
VerifiedModuleResolver& VerifiedModuleResolver::operator=(VerifiedModuleResolver&&) noexcept =
    default;
VerifiedModuleResolver::~VerifiedModuleResolver() = default;

const ModuleResolution& VerifiedModuleResolver::resolution() const noexcept {
    return impl_->resolution;
}

std::optional<ModuleCoordinate> VerifiedModuleResolver::resolve(std::string_view source_id) const {
    const auto found = impl_->coordinates.find(std::string(source_id));
    if (found == impl_->coordinates.end()) return std::nullopt;
    const auto receipt = impl_->receipt_identities.find(found->first);
    if (receipt == impl_->receipt_identities.end() ||
        receipt->second != found->second.content_identity)
        return std::nullopt;
    return found->second;
}

namespace {

constexpr std::string_view kCompositionBudgetOverflow =
    "Whole Program composition child budget exceeds the supported range";

template <typename T>
T checked_budget_add(T left, T right) {
    if (right > std::numeric_limits<T>::max() - left)
        throw std::invalid_argument(std::string(kCompositionBudgetOverflow));
    return static_cast<T>(left + right);
}

template <typename T>
T checked_budget_multiply(T value, std::uint64_t multiplier) {
    if (value != 0 &&
        multiplier > static_cast<std::uint64_t>(std::numeric_limits<T>::max() / value))
        throw std::invalid_argument(std::string(kCompositionBudgetOverflow));
    return static_cast<T>(value * multiplier);
}

std::uint64_t budget_value(const BudgetLimits& budget, std::string_view resource) {
    if (resource == "wall_time_ms") return budget.wall_time_ms;
    if (resource == "model_tokens") return budget.model_tokens;
    if (resource == "monetary_microunits") return budget.monetary_microunits;
    if (resource == "max_concurrency") return budget.max_concurrency;
    if (resource == "max_program_operations") return budget.max_program_operations;
    if (resource == "max_core_steps") return budget.max_core_steps;
    if (resource == "max_dynamic_compiles") return budget.max_dynamic_compiles;
    if (resource == "max_child_depth") return budget.max_child_depth;
    if (resource == "max_total_children") return budget.max_total_children;
    return 0;
}

template <typename Value>
void checked_add_budget_field(Value& total, Value value, std::string_view field) {
    if (value > std::numeric_limits<Value>::max() - total) {
        throw std::invalid_argument("Child budget aggregation overflows " + std::string(field));
    }
    total += value;
}

void add_budget(BudgetLimits& total, const BudgetLimits& value) {
    checked_add_budget_field(total.wall_time_ms, value.wall_time_ms, "wall_time_ms");
    checked_add_budget_field(total.model_tokens, value.model_tokens, "model_tokens");
    checked_add_budget_field(total.monetary_microunits, value.monetary_microunits,
                             "monetary_microunits");
    checked_add_budget_field(total.max_concurrency, value.max_concurrency, "max_concurrency");
    checked_add_budget_field(total.max_program_operations, value.max_program_operations,
                             "max_program_operations");
    checked_add_budget_field(total.max_core_steps, value.max_core_steps, "max_core_steps");
    checked_add_budget_field(total.max_dynamic_compiles, value.max_dynamic_compiles,
                             "max_dynamic_compiles");
    total.max_child_depth = std::max(total.max_child_depth, value.max_child_depth);
    checked_add_budget_field(total.max_total_children, value.max_total_children,
                             "max_total_children");
}

BudgetLimits maximum_budget(const BudgetLimits& left, const BudgetLimits& right) {
    return {
        std::max(left.wall_time_ms, right.wall_time_ms),
        std::max(left.model_tokens, right.model_tokens),
        std::max(left.monetary_microunits, right.monetary_microunits),
        std::max(left.max_concurrency, right.max_concurrency),
        std::max(left.max_program_operations, right.max_program_operations),
        std::max(left.max_core_steps, right.max_core_steps),
        std::max(left.max_dynamic_compiles, right.max_dynamic_compiles),
        std::max(left.max_child_depth, right.max_child_depth),
        std::max(left.max_total_children, right.max_total_children),
    };
}

BudgetLimits scale_budget(BudgetLimits value, std::uint64_t multiplier) {
    value.wall_time_ms = checked_budget_multiply(value.wall_time_ms, multiplier);
    value.model_tokens = checked_budget_multiply(value.model_tokens, multiplier);
    value.monetary_microunits =
        checked_budget_multiply(value.monetary_microunits, multiplier);
    value.max_concurrency = checked_budget_multiply(value.max_concurrency, multiplier);
    value.max_program_operations =
        checked_budget_multiply(value.max_program_operations, multiplier);
    value.max_core_steps = checked_budget_multiply(value.max_core_steps, multiplier);
    value.max_dynamic_compiles =
        checked_budget_multiply(value.max_dynamic_compiles, multiplier);
    value.max_child_depth = checked_budget_multiply(value.max_child_depth, multiplier);
    value.max_total_children =
        checked_budget_multiply(value.max_total_children, multiplier);
    return value;
}

BudgetLimits child_reservation(BudgetLimits value) {
    value.max_child_depth = 0;
    value.max_total_children = checked_budget_add(value.max_total_children, std::uint64_t{1});
    return value;
}

class ChildReservationDeriver final {
public:
    ChildReservationDeriver(
        const ProgramPlan& plan,
        const std::map<std::string, const ChildProgramDescriptor*, std::less<>>& descriptors)
        : plan_(plan), descriptors_(descriptors) {}

    BudgetLimits derive() { return visit(plan_.root()); }

    const std::set<std::string, std::less<>>& referenced_children() const noexcept {
        return referenced_children_;
    }

private:
    const ProgramPlan& plan_;
    const std::map<std::string, const ChildProgramDescriptor*, std::less<>>& descriptors_;
    std::set<std::string, std::less<>> active_;
    std::set<std::string, std::less<>> referenced_children_;

    const ProgramPlanNode& target(const std::optional<std::string>& id,
                                  std::string_view                 field) const {
        if (!id)
            throw std::invalid_argument(
                "Whole Program composition operation is missing " + std::string(field));
        const auto* found = plan_.find(*id);
        if (!found)
            throw std::invalid_argument(
                "Whole Program composition operation has a dangling " + std::string(field));
        return *found;
    }

    BudgetLimits referenced_child_reservation(const ProgramPlanNode& operation) {
        const auto& binding = operation.child_binding();
        if (!binding || binding->empty())
            throw std::invalid_argument(
                "Whole Program composition has a child-launch operation without a verified child binding");
        const auto found = descriptors_.find(*binding);
        if (found == descriptors_.end())
            throw std::invalid_argument(
                "Whole Program composition child-launch operation references an undeclared child");
        referenced_children_.insert(*binding);
        return child_reservation(found->second->budget);
    }

    BudgetLimits visit_ids(const std::vector<std::string>& ids) {
        BudgetLimits total;
        for (const auto& id : ids) {
            const auto* operation = plan_.find(id);
            if (!operation)
                throw std::invalid_argument(
                    "Whole Program composition operation has a dangling child reference");
            add_budget(total, visit(*operation));
        }
        return total;
    }

    BudgetLimits visit(const ProgramPlanNode& operation) {
        if (!active_.insert(operation.id()).second)
            throw std::invalid_argument("Whole Program composition operation graph has a cycle");
        try {
            auto result = derive_operation(operation);
            active_.erase(operation.id());
            return result;
        } catch (...) {
            active_.erase(operation.id());
            throw;
        }
    }

    BudgetLimits derive_operation(const ProgramPlanNode& operation) {
        using Kind = ProgramOperationKind;
        switch (operation.operation()) {
            case Kind::CallCore:
            case Kind::Emit:
            case Kind::Cancel:
            case Kind::Return: return {};
            case Kind::Spawn: return referenced_child_reservation(operation);
            case Kind::ParallelMap: {
                const auto& map = operation.parallel_map();
                if (!map || map->max_items == 0)
                    throw std::invalid_argument(
                        "Whole Program composition parallel_map has no finite item bound");
                auto result = scale_budget(referenced_child_reservation(operation), map->max_items);
                const auto* descriptor = descriptors_.at(*operation.child_binding());
                result.max_concurrency = checked_budget_multiply(
                    descriptor->budget.max_concurrency, map->max_in_flight);
                return result;
            }
            case Kind::Sequence:
            case Kind::Parallel:
            case Kind::Race:
            case Kind::Quorum: return visit_ids(operation.operation() == Kind::Sequence
                                                     ? operation.children()
                                                     : operation.branches());
            case Kind::Branch: {
                auto selected = visit(target(operation.then_id(), "then"));
                if (operation.else_id())
                    selected = maximum_budget(selected, visit(target(operation.else_id(), "else")));
                return selected;
            }
            case Kind::Loop:
            case Kind::Retry:
            case Kind::Map: {
                const auto multiplier =
                    operation.operation() == Kind::Loop
                        ? operation.max_iterations()
                        : operation.operation() == Kind::Retry
                              ? operation.max_attempts()
                              : std::optional<std::uint64_t>{
                                    static_cast<std::uint64_t>(operation.items().size())};
                if (!multiplier || *multiplier == 0)
                    throw std::invalid_argument(
                        "Whole Program composition bounded operation has no positive bound");
                return scale_budget(visit(target(operation.body(), "body")), *multiplier);
            }
            case Kind::Await:
            case Kind::Checkpoint:
                return operation.body() ? visit(target(operation.body(), "body")) : BudgetLimits{};
            case Kind::ExpandTaskGraph:
                break;
        }
        throw std::invalid_argument("Whole Program composition operation is unsupported");
    }
};

struct ValidatedModuleLinkContext {
    const ModuleResolution*       resolution = nullptr;
    const ProgramModule*          parent     = nullptr;
    std::string                   dependency_merkle_root;
    std::vector<ModuleCoordinate> coordinates;
};

bool contains_all_sorted(const std::vector<std::string>& sorted_available,
                         const std::vector<std::string>& requested) {
    return std::all_of(requested.begin(), requested.end(), [&](const auto& value) {
        return std::binary_search(sorted_available.begin(), sorted_available.end(), value);
    });
}

ModuleLinkReceipt link_module_child_with_context(const ValidatedModuleLinkContext& ctx,
                                                 std::string_view                  child_name,
                                                 const ProgramBundle&              child_bundle,
                                                 const ProgramVersion&             child,
                                                 const PolicySnapshot*             preloaded_child_policy);

void validate_program_composition_impl(const ProgramBundle&                parent_bundle,
                                       const ProgramComposition&           composition,
                                       std::optional<std::uint32_t>        caller_depth_ceiling) {
    validate_module_resolution(composition.resolution);
    if (composition.parent.lifecycle() != ModuleLifecycle::Active)
        throw std::invalid_argument("Cannot compose a non-active parent module");
    if (composition.resolution.root != composition.parent.coordinate())
        throw std::invalid_argument("Composition resolution root does not match its parent module");
    const auto dependency_merkle_root = composition.resolution.dependency_merkle_root();
    if (parent_bundle.module_dependency_merkle_root() != dependency_merkle_root)
        throw std::invalid_argument("Parent bundle does not pin the module dependency closure");
    std::vector<ModuleCoordinate> resolution_coordinates;
    if (!composition.resolution.receipts.empty()) {
        resolution_coordinates = composition.resolution.coordinates();
        if (parent_bundle.module_coordinates() != resolution_coordinates)
            throw std::invalid_argument("Parent bundle module coordinates differ from the resolution");
    }
    const auto& parent_closure = parent_bundle.capability_effect_closure();
    if (!contains_all_sorted(composition.parent.allowed_capabilities(), parent_closure.capabilities) ||
        !contains_all_sorted(composition.parent.declared_effects(), parent_closure.effects))
        throw std::invalid_argument("Parent executable closure exceeds module authority");

    const ValidatedModuleLinkContext link_ctx{&composition.resolution, &composition.parent,
                                              dependency_merkle_root,
                                              std::move(resolution_coordinates)};
    bool verified_parent_in_resolution = false;

    std::optional<std::uint32_t> resolved_depth_ceiling = caller_depth_ceiling;

    std::map<std::string, const ChildProgramBinding*, std::less<>> by_name;
    std::set<std::string, std::less<>> bundle_ids;
    std::set<std::string, std::less<>> version_ids;
    for (const auto& child : composition.children) {
        if (!by_name.emplace(child.child_name, &child).second)
            throw std::invalid_argument("Composition contains a child-name collision");
        if (!bundle_ids.insert(child.bundle.id()).second ||
            !version_ids.insert(child.version.id()).second)
            throw std::invalid_argument("Composition contains a child identity collision");
        if (child.bundle.id() != child.version.bundle_id())
            throw std::invalid_argument("Composition child version is bound to another bundle");
        if (!verified_parent_in_resolution) {
            const auto parent_it = std::find_if(
                composition.resolution.modules.begin(), composition.resolution.modules.end(),
                [&](const ProgramModule& module) {
                    return module.id() == composition.parent.id();
                });
            if (parent_it == composition.resolution.modules.end())
                throw std::invalid_argument("Module resolution does not contain the parent module");
            if (parent_it->owner_scope() != composition.parent.owner_scope() ||
                parent_it->lifecycle() != composition.parent.lifecycle())
                throw std::invalid_argument("Module resolution parent differs from supplied module");
            verified_parent_in_resolution = true;
        }
        const auto child_policy  = child.version.policy_snapshot();
        const auto child_ceiling = child_policy.max_supported_child_depth();
        if (!caller_depth_ceiling) {
            resolved_depth_ceiling = resolved_depth_ceiling
                                         ? std::max(*resolved_depth_ceiling, child_ceiling)
                                         : std::optional<std::uint32_t>{child_ceiling};
        }
        const auto receipt = link_module_child_with_context(
            link_ctx, child.child_name, child.bundle, child.version, &child_policy);
        if (resolved_depth_ceiling && receipt.budget().max_child_depth > *resolved_depth_ceiling) {
            throw std::invalid_argument("Child depth exceeds the supported hard ceiling");
        }
    }
    const auto effective_depth_ceiling =
        resolved_depth_ceiling.value_or(MAX_SUPPORTED_CHILD_DEPTH);
    if (by_name.size() != composition.parent.children().size())
        throw std::invalid_argument("Composition does not bind every declared child");

    std::map<std::string, const ChildProgramDescriptor*, std::less<>> descriptors;
    for (const auto& descriptor : composition.parent.children()) {
        const auto child = by_name.find(descriptor.name);
        if (child == by_name.end())
            throw std::invalid_argument("Composition is missing a declared child");
        if (child->second->version.id() != descriptor.program_version_id)
            throw std::invalid_argument("Composition child version does not match its descriptor");
        if (execution_guarantee_rank(child->second->version.execution_guarantee()) <
            execution_guarantee_rank(descriptor.minimum_execution_guarantee)) {
            throw std::invalid_argument(
                "Composition child guarantee falls below its explicitly accepted floor");
        }
        if (descriptor.budget.max_child_depth > effective_depth_ceiling) {
            throw std::invalid_argument("Child depth exceeds the supported hard ceiling");
        }
        descriptors.emplace(descriptor.name, &descriptor);
    }

    ChildReservationDeriver deriver(parent_bundle.typed_orchestration_plan(), descriptors);
    const auto aggregate = deriver.derive();
    const auto& referenced_children = deriver.referenced_children();
    for (const auto& descriptor : composition.parent.children()) {
        if (!referenced_children.contains(descriptor.name))
            throw std::invalid_argument(
                "Whole Program composition has no child-launch operation for a declared child");
    }

    std::map<std::string, const BudgetRequirement*, std::less<>> requirements;
    for (const auto& requirement : parent_bundle.declared_budget_requirements())
        requirements.emplace(requirement.resource, &requirement);
    for (const auto resource : {"wall_time_ms", "model_tokens", "monetary_microunits",
                                "max_concurrency", "max_program_operations", "max_core_steps",
                                "max_dynamic_compiles", "max_child_depth", "max_total_children"}) {
        const auto found = requirements.find(resource);
        if (found == requirements.end())
            throw std::invalid_argument("Whole Program composition has an incomplete budget closure");
        if (resource == std::string_view("max_child_depth") &&
            found->second->maximum > effective_depth_ceiling)
            throw std::invalid_argument("Child depth exceeds the supported hard ceiling");
        if (resource == std::string_view("max_child_depth")) {
            if (!referenced_children.empty() && found->second->maximum < 1)
                throw std::invalid_argument("Child depth is not admitted");
            if (found->second->maximum < aggregate.max_child_depth)
                throw std::invalid_argument("Child budget exceeds the parent allocation");
        } else if (resource == std::string_view("max_total_children")) {
            if (found->second->maximum < composition.parent.children().size())
                throw std::invalid_argument("Child count exceeds the parent allocation");
        } else if (found->second->maximum < budget_value(aggregate, resource)) {
            throw std::invalid_argument("Child budget exceeds the parent allocation");
        }
    }
}

}  // namespace

void validate_program_composition(const ProgramBundle& parent_bundle,
                                  const ProgramComposition& composition) {
    validate_program_composition_impl(parent_bundle, composition, std::nullopt);
}

void validate_program_composition(const ProgramBundle&      parent_bundle,
                                  const ProgramComposition& composition,
                                  std::uint32_t             max_supported_child_depth) {
    validate_program_composition_impl(
        parent_bundle, composition,
        validate_max_supported_child_depth(max_supported_child_depth));
}


struct ModuleLinkReceipt::Impl {
    ModuleLinkReceiptData data;
    std::string           id;
    std::string           canonical_bytes;
};

ModuleLinkReceipt::ModuleLinkReceipt(std::shared_ptr<const Impl> impl)
    : impl_(std::move(impl)) {}

ModuleLinkReceipt ModuleLinkReceipt::create(ModuleLinkReceiptData data) {
    validate_link_data(data);
    auto result = std::make_shared<Impl>();
    assemble_link_id_and_canonical(data, std::nullopt, result->id, result->canonical_bytes);
    result->data = std::move(data);
    return ModuleLinkReceipt(std::move(result));
}

ModuleLinkReceipt ModuleLinkReceipt::seal_parsed(
    std::uint32_t         storage_schema_version,
    std::string_view      stored_id,
    ModuleLinkReceiptData data,
    std::string_view      minimum_execution_guarantee) {
    if (storage_schema_version != STORAGE_SCHEMA_VERSION)
        throw std::invalid_argument("Stored ModuleLinkReceipt schema version is unsupported");
    require_digest(stored_id, "Stored ModuleLinkReceipt id");
    sort_and_reject_duplicates(data.granted_capabilities, "granted_capabilities");
    sort_and_reject_duplicates(data.granted_effects, "granted_effects");
    validate_child_budget_limits(data.budget, MAX_REPRESENTABLE_CHILD_DEPTH);
    data.minimum_execution_guarantee =
        execution_guarantee_from_string(minimum_execution_guarantee);
    validate_link_data(data);
    auto result = std::make_shared<Impl>();
    assemble_link_id_and_canonical(data, stored_id, result->id, result->canonical_bytes);
    result->data = std::move(data);
    return ModuleLinkReceipt(std::move(result));
}

ModuleLinkReceipt ModuleLinkReceipt::parse(std::string_view stored_bytes) {
    const auto value = detail::parse_json_strict(stored_bytes);
    require_object(value, "Stored ModuleLinkReceipt");
    detail::reject_unknown_fields(
        value, "Stored ModuleLinkReceipt",
        {"format", "storage_schema_version", "id", "owner_scope", "parent_module_id",
         "dependency_merkle_root", "child_name", "child_program_version_id", "child_bundle_id",
         "child_input_contract_fingerprint", "child_output_contract_fingerprint",
         "granted_capabilities", "granted_effects", "budget", "minimum_execution_guarantee"});
    if (required_string(value, "format") != detail::kModuleLinkReceiptFormat)
        throw std::invalid_argument("Stored ModuleLinkReceipt has unknown format");
    const auto storage_schema_version = required_u32(value, "storage_schema_version");
    if (storage_schema_version != STORAGE_SCHEMA_VERSION)
        throw std::invalid_argument("Stored ModuleLinkReceipt schema version is unsupported");
    const auto stored_id = required_string(value, "id");
    require_digest(stored_id, "Stored ModuleLinkReceipt id");
    ModuleLinkReceiptData data;
    data.owner_scope = required_string(value, "owner_scope");
    data.parent_module_id = required_string(value, "parent_module_id");
    data.dependency_merkle_root = required_string(value, "dependency_merkle_root");
    data.child_name = required_string(value, "child_name");
    data.child_program_version_id = required_string(value, "child_program_version_id");
    data.child_bundle_id = required_string(value, "child_bundle_id");
    data.child_input_contract_fingerprint =
        required_string(value, "child_input_contract_fingerprint");
    data.child_output_contract_fingerprint =
        required_string(value, "child_output_contract_fingerprint");
    data.granted_capabilities = read_string_list(value.at("granted_capabilities"),
                                                 "granted_capabilities");
    data.granted_effects = read_string_list(value.at("granted_effects"), "granted_effects");
    data.budget = read_budget(value.at("budget"));
    const auto minimum_execution_guarantee =
        required_string(value, "minimum_execution_guarantee");
    return seal_parsed(storage_schema_version, stored_id, std::move(data),
                       minimum_execution_guarantee);
}

ModuleLinkReceipt detail::ModuleLinkReceiptAccess::seal_parsed(
    std::uint32_t         storage_schema_version,
    std::string_view      stored_id,
    ModuleLinkReceiptData data,
    std::string_view      minimum_execution_guarantee) {
    return ModuleLinkReceipt::seal_parsed(storage_schema_version, stored_id, std::move(data),
                                          minimum_execution_guarantee);
}

std::string_view detail::ModuleLinkReceiptAccess::canonical_bytes(
    const ModuleLinkReceipt& receipt) noexcept {
    return receipt.impl_->canonical_bytes;
}

const std::string& ModuleLinkReceipt::owner_scope() const noexcept {
    return impl_->data.owner_scope;
}
const std::string& ModuleLinkReceipt::parent_module_id() const noexcept {
    return impl_->data.parent_module_id;
}
const std::string& ModuleLinkReceipt::dependency_merkle_root() const noexcept {
    return impl_->data.dependency_merkle_root;
}
const std::string& ModuleLinkReceipt::child_name() const noexcept {
    return impl_->data.child_name;
}
const std::string& ModuleLinkReceipt::child_program_version_id() const noexcept {
    return impl_->data.child_program_version_id;
}
const std::string& ModuleLinkReceipt::child_bundle_id() const noexcept {
    return impl_->data.child_bundle_id;
}
const std::string& ModuleLinkReceipt::child_input_contract_fingerprint() const noexcept {
    return impl_->data.child_input_contract_fingerprint;
}
const std::string& ModuleLinkReceipt::child_output_contract_fingerprint() const noexcept {
    return impl_->data.child_output_contract_fingerprint;
}
const std::vector<std::string>& ModuleLinkReceipt::granted_capabilities() const noexcept {
    return impl_->data.granted_capabilities;
}
const std::vector<std::string>& ModuleLinkReceipt::granted_effects() const noexcept {
    return impl_->data.granted_effects;
}
const BudgetLimits& ModuleLinkReceipt::budget() const noexcept { return impl_->data.budget; }
ExecutionGuarantee ModuleLinkReceipt::minimum_execution_guarantee() const noexcept {
    return impl_->data.minimum_execution_guarantee;
}
const std::string& ModuleLinkReceipt::id() const noexcept { return impl_->id; }
std::string ModuleLinkReceipt::serialize_canonical() const {
    return impl_->canonical_bytes;
}

namespace {

ModuleLinkReceipt link_module_child_with_context(const ValidatedModuleLinkContext& ctx,
                                                 std::string_view                  child_name,
                                                 const ProgramBundle&              child_bundle,
                                                 const ProgramVersion&             child,
                                                 const PolicySnapshot*             preloaded_child_policy) {
    const auto& resolution = *ctx.resolution;
    const auto& parent     = *ctx.parent;
    if (child.ownership_scope() != parent.owner_scope())
        throw std::invalid_argument("Child Program owner_scope differs from parent module");
    if (child_bundle.id() != child.bundle_id())
        throw std::invalid_argument("Child Program bundle identity does not match its version");
    if (child_bundle.module_dependency_merkle_root() != ctx.dependency_merkle_root)
        throw std::invalid_argument("Child Program module dependency closure is not pinned");
    if (!resolution.receipts.empty() && child_bundle.module_coordinates() != ctx.coordinates)
        throw std::invalid_argument("Child Program module coordinates differ from the resolution");

    const auto& children      = parent.children();
    const auto  descriptor_it = std::lower_bound(
        children.begin(), children.end(), child_name,
        [](const ChildProgramDescriptor& candidate, std::string_view target) {
            return candidate.name < target;
        });
    if (descriptor_it == children.end() || descriptor_it->name != child_name)
        throw std::invalid_argument("Unknown child descriptor: " + std::string(child_name));
    const auto& descriptor = *descriptor_it;
    if (descriptor.program_version_id != child.id())
        throw std::invalid_argument("Child Program version does not match its descriptor");
    if (execution_guarantee_rank(child.execution_guarantee()) <
        execution_guarantee_rank(descriptor.minimum_execution_guarantee)) {
        throw std::invalid_argument(
            "Child Program guarantee falls below the module descriptor floor");
    }
    if (descriptor.inputs.size() != 1 || descriptor.outputs.size() != 1)
        throw std::invalid_argument("Module links require exactly one input and output port");

    const auto child_input     = child_bundle.input_contract();
    const auto child_output    = child_bundle.output_contract();
    const auto input_identity  = contract_identity(child_input);
    const auto output_identity = contract_identity(child_output);
    const auto& desc_input     = descriptor.inputs.front().contract;
    if ((desc_input.schema_version != child_input.schema_version ||
         desc_input.schema != child_input.schema) &&
        contract_identity(desc_input) != input_identity) {
        throw std::invalid_argument("Child input port contract does not match its bundle");
    }
    const auto& desc_output = descriptor.outputs.front().contract;
    if ((desc_output.schema_version != child_output.schema_version ||
         desc_output.schema != child_output.schema) &&
        contract_identity(desc_output) != output_identity) {
        throw std::invalid_argument("Child output port contract does not match its bundle");
    }

    const auto& closure = child_bundle.capability_effect_closure();
    if (!contains_all_sorted(descriptor.required_capabilities, closure.capabilities) ||
        !contains_all_sorted(descriptor.required_effects, closure.effects))
        throw std::invalid_argument("Child descriptor does not cover its executable closure");
    if (!contains_all_sorted(parent.allowed_capabilities(), descriptor.required_capabilities))
        throw std::invalid_argument("Child capabilities exceed parent authority");
    if (!contains_all_sorted(parent.declared_effects(), descriptor.required_effects))
        throw std::invalid_argument("Child effects exceed parent authority");
    const PolicySnapshot& child_policy =
        preloaded_child_policy ? *preloaded_child_policy : child.policy_snapshot();
    if (!contains_all_sorted(child_policy.allowed_capabilities(), closure.capabilities) ||
        !contains_all_sorted(child_policy.allowed_effects(), closure.effects))
        throw std::invalid_argument("Child policy does not cover its executable closure");
    if (!contains_all_sorted(parent.allowed_capabilities(), child_policy.allowed_capabilities()) ||
        !contains_all_sorted(parent.declared_effects(), child_policy.allowed_effects()))
        throw std::invalid_argument("Child policy authority exceeds the parent module authority");
    if (!resolution.receipts.empty()) {
        const auto allowed_modules = child_policy.allowed_module_digests();
        if (resolution.modules.size() > 8 && allowed_modules.size() > 8) {
            std::unordered_set<std::string_view> allowed_set;
            allowed_set.reserve(allowed_modules.size());
            for (const auto& digest : allowed_modules) allowed_set.insert(digest);
            for (const auto& module : resolution.modules)
                if (!allowed_set.contains(module.id()))
                    throw std::invalid_argument(
                        "Child policy does not pin its module dependency closure");
        } else {
            for (const auto& module : resolution.modules)
                if (!contains(allowed_modules, module.id()))
                    throw std::invalid_argument(
                        "Child policy does not pin its module dependency closure");
        }
    }
    if (!budget_positive(descriptor.budget, child_policy.max_supported_child_depth()) ||
        !budget_leq(descriptor.budget, child_policy.budget_ceiling()) ||
        !budget_covers_requirements(descriptor.budget,
                                    child_bundle.declared_budget_requirements()))
        throw std::invalid_argument("Child budget exceeds policy or declared requirements");

    ModuleLinkReceiptData data;
    data.owner_scope = parent.owner_scope();
    data.parent_module_id = parent.id();
    data.dependency_merkle_root = ctx.dependency_merkle_root;
    data.child_name = descriptor.name;
    data.child_program_version_id = child.id();
    data.child_bundle_id = child_bundle.id();
    data.child_input_contract_fingerprint = input_identity;
    data.child_output_contract_fingerprint = output_identity;
    data.granted_capabilities = descriptor.required_capabilities;
    data.granted_effects = descriptor.required_effects;
    data.budget = descriptor.budget;
    data.minimum_execution_guarantee = descriptor.minimum_execution_guarantee;
    return ModuleLinkReceipt::create(std::move(data));
}

}  // namespace

ModuleLinkReceipt link_module_child(const ModuleResolution& resolution,
                                    const ProgramModule&    parent,
                                    std::string_view        child_name,
                                    const ProgramBundle&    child_bundle,
                                    const ProgramVersion&   child) {
    if (parent.lifecycle() != ModuleLifecycle::Active)
        throw std::invalid_argument("Cannot link a non-active parent module");
    validate_module_resolution(resolution);
    if (resolution.root.content_identity != parent.id())
        throw std::invalid_argument("Module resolution root does not match parent module");
    const auto parent_it = std::find_if(
        resolution.modules.begin(), resolution.modules.end(),
        [&](const ProgramModule& module) { return module.id() == parent.id(); });
    if (parent_it == resolution.modules.end())
        throw std::invalid_argument("Module resolution does not contain the parent module");
    // Equal ids (matched above) mean equal canonical bytes except for `lifecycle`, so comparing the
    // lifecycles as well is the same test as comparing the bytes. A module's id is never stored or
    // supplied: ProgramModule::create() derives it as the SHA-256 identity of the structural body,
    // which holds every field serialize_canonical() writes except `lifecycle` (the rest of that
    // encoding is constant or the id itself), and refuses a supplied content identity that
    // differs; parse() and with_lifecycle() build through create(), and the module is immutable
    // afterwards. Encoding the parent twice would cost time linear in its children for every
    // child linked, so quadratic in the number of children.
    if (parent_it->owner_scope() != parent.owner_scope() ||
        parent_it->lifecycle() != parent.lifecycle())
        throw std::invalid_argument("Module resolution parent differs from supplied module");
    ValidatedModuleLinkContext ctx{&resolution, &parent, resolution.dependency_merkle_root(), {}};
    if (!resolution.receipts.empty()) ctx.coordinates = resolution.coordinates();
    return link_module_child_with_context(ctx, child_name, child_bundle, child, nullptr);
}
struct InMemoryModuleStore::Impl {
    mutable std::mutex mutex;
    struct Entry {
        ProgramModule module;
        ModuleLifecycle lifecycle;
    };
    std::map<std::string, Entry, std::less<>> modules;
};

InMemoryModuleStore::InMemoryModuleStore() : impl_(std::make_unique<Impl>()) {}
InMemoryModuleStore::InMemoryModuleStore(InMemoryModuleStore&&) noexcept = default;
InMemoryModuleStore& InMemoryModuleStore::operator=(InMemoryModuleStore&&) noexcept = default;
InMemoryModuleStore::~InMemoryModuleStore() = default;

void InMemoryModuleStore::publish_sync(const ProgramModule& module) {
    std::lock_guard lock(impl_->mutex);
    const auto [it, inserted] = impl_->modules.emplace(
        module.id(), Impl::Entry{module, module.lifecycle()});
    if (!inserted && it->second.module.serialize_canonical() != module.serialize_canonical())
        throw std::invalid_argument("Module content identity collision");
}

std::optional<ProgramModule> InMemoryModuleStore::get_sync(std::string_view content_identity) const {
    std::lock_guard lock(impl_->mutex);
    const auto found = impl_->modules.find(content_identity);
    if (found == impl_->modules.end()) return std::nullopt;
    return ProgramModule::with_lifecycle(found->second.module, found->second.lifecycle);
}

std::optional<ProgramModule> InMemoryModuleStore::get_sync(std::string_view owner_scope,
                                                       std::string_view content_identity) const {
    if (owner_scope.empty()) return std::nullopt;
    std::lock_guard lock(impl_->mutex);
    const auto found = impl_->modules.find(content_identity);
    if (found == impl_->modules.end() || found->second.module.owner_scope() != owner_scope)
        return std::nullopt;
    return ProgramModule::with_lifecycle(found->second.module, found->second.lifecycle);
}

void InMemoryModuleStore::set_lifecycle_sync(std::string_view content_identity, ModuleLifecycle lifecycle) {
    std::lock_guard lock(impl_->mutex);
    const auto found = impl_->modules.find(content_identity);
    if (found == impl_->modules.end()) throw std::invalid_argument("Unknown module identity");
    if (found->second.lifecycle == ModuleLifecycle::Revoked && lifecycle != ModuleLifecycle::Revoked)
        throw std::invalid_argument("Revoked module lifecycle cannot be reopened");
    found->second.lifecycle = lifecycle;
}

namespace {

// What one resolution accumulates while it walks the dependency closure.
struct ModuleWalk {
    const ModuleStore*                                 store = nullptr;
    const PolicySnapshot*                              policy = nullptr;
    std::unordered_set<std::string>                    allowed_module_digests;
    std::unordered_set<std::string>                    allowed_capabilities;
    std::unordered_set<std::string>                    allowed_effects;
    std::map<std::string, ProgramModule, std::less<>>* resolved = nullptr;
    std::set<std::string, std::less<>>*                visiting = nullptr;
};

// One recursive coroutine. The coordinate is taken by value, and the walk's own state lives in the frame of
// ModuleResolver::resolve_async, which awaits the whole walk.
asio::awaitable<void> visit_module(const ModuleWalk& walk, ModuleCoordinate coordinate) {
    const auto& policy = *walk.policy;
    if (!walk.visiting->insert(coordinate.content_identity).second)
        throw std::invalid_argument("Module dependency cycle detected at " + coordinate.qualified_name());
    const std::string owner_scope      = policy.owner_scope();
    const std::string content_identity = coordinate.content_identity;
    const auto module = co_await walk.store->get(owner_scope, content_identity);
    if (!module) throw std::invalid_argument("Pinned module dependency is unavailable");
    if (module->coordinate() != coordinate)
        throw std::invalid_argument("Pinned module coordinate does not match its content identity");
    if (module->owner_scope() != policy.owner_scope())
        throw std::invalid_argument("Module owner scope differs from the admitting policy");
    if (!walk.allowed_module_digests.contains(module->id()))
        throw std::invalid_argument("Module digest is not allowed by the policy snapshot");
    if (module->lifecycle() == ModuleLifecycle::Revoked ||
        module->lifecycle() == ModuleLifecycle::Quarantined ||
        module->lifecycle() == ModuleLifecycle::Deprecated)
        throw std::invalid_argument("Module lifecycle is not admissible");
    for (const auto& capability : module->allowed_capabilities())
        if (!walk.allowed_capabilities.contains(capability))
            throw std::invalid_argument("Module capability exceeds the policy authority");
    for (const auto& effect : module->declared_effects())
        if (!walk.allowed_effects.contains(effect))
            throw std::invalid_argument("Module effect exceeds the policy authority");
    for (const auto& child : module->children())
        if (!budget_positive(child.budget, policy.max_supported_child_depth()))
            throw std::invalid_argument("Module child budget must contain positive finite limits");
    for (const auto& dependency : module->dependencies()) co_await visit_module(walk, dependency);
    walk.visiting->erase(coordinate.content_identity);
    walk.resolved->emplace(module->id(), *module);
}

}  // namespace

ModuleResolver::ModuleResolver(std::shared_ptr<const ModuleStore> store) : store_(std::move(store)) {
    if (!store_) throw std::invalid_argument("ModuleResolver requires a ModuleStore");
    synchronous_ = dynamic_cast<const SyncModuleStore*>(store_.get()) != nullptr;
}

ModuleResolution ModuleResolver::resolve(const ModuleCoordinate& root,
                                          const PolicySnapshot& policy) const {
    // A synchronous store completes at once on this thread. Any other store is waited for here, which a turn of a
    // host's event loop cannot do: it would complete only in a later turn.
    if (!synchronous_)
        detail::check_blocking_store_call(BlockingStorePolicy{}, "ModuleResolver::resolve");
    return detail::run_to_completion(resolve_async(root, policy), "ModuleResolver::resolve");
}

asio::awaitable<ModuleResolution> ModuleResolver::resolve_async(ModuleCoordinate root,
                                                                PolicySnapshot   policy) const {
    require_digest(root.content_identity, "Module root content_identity");
    if (policy.owner_scope().empty()) throw std::invalid_argument("Module resolution requires an owner");
    std::map<std::string, ProgramModule, std::less<>> resolved;
    std::set<std::string, std::less<>> visiting;
    const auto allowed_digests      = policy.allowed_module_digests();
    const auto allowed_capabilities = policy.allowed_capabilities();
    const auto allowed_effects      = policy.allowed_effects();
    ModuleWalk walk{store_.get(),
                    &policy,
                    {allowed_digests.begin(), allowed_digests.end()},
                    {allowed_capabilities.begin(), allowed_capabilities.end()},
                    {allowed_effects.begin(), allowed_effects.end()},
                    &resolved,
                    &visiting};
    co_await visit_module(walk, root);
    ModuleResolution result;
    result.root = root;
    for (const auto& [id, module] : resolved) {
        (void)id;
        result.modules.push_back(module);
        result.receipts.push_back({module.coordinate().qualified_name(), module.id()});
    }
    validate_module_resolution(result);
    co_return result;
}


// ---- ModuleStore : the synchronous implementer base and the blocking facade (#556) ----

asio::awaitable<void> SyncModuleStore::publish(const ProgramModule& module) {
    detail::assert_no_pure_lock_held("ModuleStore::publish");
    if (!detail::offload_store_call(offloads())) {
        publish_sync(module);
        co_return;
    }
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<void>([this, module = module]() mutable -> void {
        return publish_sync(module);
    });
}

asio::awaitable<std::optional<ProgramModule>> SyncModuleStore::get(
    std::string_view content_identity) const {
    detail::assert_no_pure_lock_held("ModuleStore::get");
    if (!detail::offload_store_call(offloads())) co_return get_sync(content_identity);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramModule>>([this, content_identity = std::string(content_identity)]() mutable -> std::optional<ProgramModule> {
        return get_sync(content_identity);
    });
}

asio::awaitable<std::optional<ProgramModule>> SyncModuleStore::get(
    std::string_view owner_scope,
    std::string_view content_identity) const {
    detail::assert_no_pure_lock_held("ModuleStore::get");
    if (!detail::offload_store_call(offloads())) co_return get_sync(owner_scope, content_identity);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramModule>>([this, owner_scope = std::string(owner_scope), content_identity = std::string(content_identity)]() mutable -> std::optional<ProgramModule> {
        return get_sync(owner_scope, content_identity);
    });
}

asio::awaitable<void> SyncModuleStore::set_lifecycle(
    std::string_view content_identity,
    ModuleLifecycle lifecycle) {
    detail::assert_no_pure_lock_held("ModuleStore::set_lifecycle");
    if (!detail::offload_store_call(offloads())) {
        set_lifecycle_sync(content_identity, std::move(lifecycle));
        co_return;
    }
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<void>([this, content_identity = std::string(content_identity), lifecycle = std::move(lifecycle)]() mutable -> void {
        return set_lifecycle_sync(content_identity, std::move(lifecycle));
    });
}

BlockingModuleStore::BlockingModuleStore(std::shared_ptr<ModuleStore> store, BlockingStorePolicy policy)
    : store_(std::move(store)), policy_(std::move(policy)) {
    if (!store_) throw std::invalid_argument("BlockingModuleStore requires a store");
    if (!policy_.await_synchronous_stores) sync_ = dynamic_cast<SyncModuleStore*>(store_.get());
}

BlockingModuleStore::BlockingModuleStore(ModuleStore& store, BlockingStorePolicy policy)
    : BlockingModuleStore(std::shared_ptr<ModuleStore>(std::shared_ptr<ModuleStore>{}, &store), std::move(policy)) {}

void BlockingModuleStore::publish(const ProgramModule& module) const {
    detail::assert_no_pure_lock_held("ModuleStore::publish");
    if (sync_) return sync_->publish_sync(module);
    return detail::block_on_store(store_->publish(module), policy_, "ModuleStore::publish");
}

std::optional<ProgramModule> BlockingModuleStore::get(std::string_view content_identity) const {
    detail::assert_no_pure_lock_held("ModuleStore::get");
    if (sync_) return sync_->get_sync(content_identity);
    return detail::block_on_store(store_->get(content_identity), policy_, "ModuleStore::get");
}

std::optional<ProgramModule> BlockingModuleStore::get(
    std::string_view owner_scope,
    std::string_view content_identity) const {
    detail::assert_no_pure_lock_held("ModuleStore::get");
    if (sync_) return sync_->get_sync(owner_scope, content_identity);
    return detail::block_on_store(store_->get(owner_scope, content_identity), policy_, "ModuleStore::get");
}

void BlockingModuleStore::set_lifecycle(
    std::string_view content_identity,
    ModuleLifecycle lifecycle) const {
    detail::assert_no_pure_lock_held("ModuleStore::set_lifecycle");
    if (sync_) return sync_->set_lifecycle_sync(content_identity, std::move(lifecycle));
    return detail::block_on_store(store_->set_lifecycle(content_identity, std::move(lifecycle)), policy_, "ModuleStore::set_lifecycle");
}

}  // namespace neograph::program
