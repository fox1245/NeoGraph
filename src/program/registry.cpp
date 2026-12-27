#include <neograph/graph/loader.h>
#include <neograph/graph/node.h>
#include <neograph/program/registry.h>

#include "../core/endpoint_nodes.h"
#include "canonical_json.h"
#include "registry_access.h"
#include "wasm_runtime.h"

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace neograph::program {
namespace {

constexpr std::uint32_t kStorageSchemaVersion = 1;

void require_nonempty(std::string_view value, std::string_view field) {
    detail::validate_token(value, field);
}

void require_digest(std::string_view value, std::string_view field) {
    if (!detail::is_sha256_identity(value)) {
        throw std::invalid_argument(std::string(field) + " must be a sha256: identity");
    }
}

void normalize_strings(std::vector<std::string>& values, std::string_view field) {
    for (const auto& value : values)
        require_nonempty(value, field);
    std::sort(values.begin(), values.end());
    if (std::adjacent_find(values.begin(), values.end()) != values.end()) {
        throw std::invalid_argument(std::string(field) + " contains a duplicate");
    }
}

void validate_identity(const ExecutableIdentity& identity) {
    require_nonempty(identity.name, "Executable name");
    if (to_string(identity.kind) == "unknown") {
        throw std::invalid_argument("Executable kind is unsupported");
    }
    if (!detail::is_semantic_version(identity.semantic_version)) {
        throw std::invalid_argument("Executable semantic_version is not valid SemVer");
    }
    require_digest(identity.implementation_digest, "Executable implementation_digest");
}
bool identity_less(const ExecutableIdentity& lhs, const ExecutableIdentity& rhs) {
    return std::tuple{to_string(lhs.kind), lhs.name, lhs.semantic_version,
                      lhs.implementation_digest} < std::tuple{to_string(rhs.kind), rhs.name,
                                                              rhs.semantic_version,
                                                              rhs.implementation_digest};
}

void normalize_dependencies(ExecutableManifest& manifest) {
    for (const auto& dependency : manifest.required_executables) {
        validate_identity(dependency);
        if (dependency == manifest.identity) {
            throw std::invalid_argument("Executable manifest cannot depend on itself");
        }
    }
    std::sort(manifest.required_executables.begin(), manifest.required_executables.end(),
              identity_less);
    const auto duplicate_name = std::adjacent_find(
        manifest.required_executables.begin(), manifest.required_executables.end(),
        [](const ExecutableIdentity& lhs, const ExecutableIdentity& rhs) {
            return lhs.kind == rhs.kind && lhs.name == rhs.name;
        });
    if (duplicate_name != manifest.required_executables.end()) {
        if (*duplicate_name == *std::next(duplicate_name)) {
            throw std::invalid_argument("required_executables contains a duplicate identity");
        }
        throw std::invalid_argument(
            "required_executables contains ambiguous identities for one executable");
    }
}

void validate_manifest(ExecutableManifest& manifest) {
    if (to_string(manifest.effect_mode) == "unknown") {
        throw std::invalid_argument("Executable effect mode is unsupported");
    }
    validate_identity(manifest.identity);
    require_nonempty(manifest.attestation_id, "Executable attestation_id");
    normalize_strings(manifest.required_capabilities, "required_capabilities");
    normalize_strings(manifest.declared_effects, "declared_effects");
    normalize_dependencies(manifest);
    if (execution_guarantee_rank(manifest.execution_guarantee) == 0) {
        throw std::invalid_argument("Executable execution_guarantee is unsupported");
    }
}

graph::NodeContext node_capability_context(
    const graph::NodeContext& context,
    const std::vector<ExecutableIdentity>& static_requirements,
    const ExecutableRequirementResolver& dynamic_requirements,
    const json& config, bool allow_executable_bindings) {
    auto required = static_requirements;
    if (dynamic_requirements) {
        auto dynamic = dynamic_requirements(config);
        required.insert(required.end(), dynamic.begin(), dynamic.end());
    }
    bool wants_provider = false;
    std::string provider_name;
    std::unordered_set<std::string> tool_names;
    for (const auto& identity : required) {
        if (identity.kind == ExecutableKind::Provider) {
            if (wants_provider && provider_name != identity.name)
                throw std::invalid_argument("Node requires multiple distinct Providers");
            wants_provider = true;
            provider_name = identity.name;
        }
        if (identity.kind == ExecutableKind::Tool) tool_names.insert(identity.name);
    }

    graph::NodeContext narrowed = context;
    if (wants_provider && !context.provider)
        throw std::invalid_argument("Node requires an unbound Provider");
    if (wants_provider && context.provider->get_name() != provider_name)
        throw std::invalid_argument("Node requires a different Provider");
    narrowed.provider_name = std::move(provider_name);
    if (!wants_provider || !allow_executable_bindings) narrowed.provider.reset();
    std::vector<Tool*> selected;
    narrowed.tool_definitions.clear();
    for (auto* tool : context.tools.view()) {
        if (!tool_names.erase(tool->get_name())) continue;
        narrowed.tool_definitions.push_back(tool->get_definition());
        if (allow_executable_bindings) selected.push_back(tool);
    }
    narrowed.tools = context.tools.select(std::move(selected));
    if (!tool_names.empty())
        throw std::invalid_argument("Node requires an unbound Tool");
    return narrowed;
}

void require_kind(const ExecutableManifest& manifest, ExecutableKind expected) {
    if (manifest.identity.kind != expected) {
        throw std::invalid_argument("Executable manifest kind does not match builder operation");
    }
}

// A host node declares its effects as an object; only a built-in endpoint node has none.
void require_effects_object(const json& effects) {
    if (!effects.is_object()) throw std::invalid_argument("Node config_schema and effects must be objects");
}

struct SnapshotEntry {
    ExecutableManifest                  manifest;
    json                                metadata;
    ExecutableRequirementResolver       requirement_resolver;
    std::optional<NativeControlBinding> native_binding;
    std::optional<std::uint32_t>        native_import_slot;
    std::optional<WasmResourceLimits>   wasm_limits;
    std::optional<WasmHostCallLimits>   wasm_host_limits;
    std::optional<WasmHostCapabilityPack> wasm_host_pack;
};

bool entry_less(const SnapshotEntry& lhs, const SnapshotEntry& rhs) noexcept {
    const std::string_view lhs_kind = to_string(lhs.manifest.identity.kind);
    const std::string_view rhs_kind = to_string(rhs.manifest.identity.kind);
    if (lhs_kind != rhs_kind) return lhs_kind < rhs_kind;
    return std::string_view(lhs.manifest.identity.name) <
           std::string_view(rhs.manifest.identity.name);
}

const SnapshotEntry* find_entry(const std::vector<SnapshotEntry>& entries,
                                ExecutableKind                    kind,
                                std::string_view                  name) noexcept {
    const std::string_view kind_str = to_string(kind);
    const auto             it       = std::lower_bound(
        entries.begin(), entries.end(), std::pair{kind_str, name},
        [](const SnapshotEntry& entry, const std::pair<std::string_view, std::string_view>& key) {
            const std::string_view entry_kind = to_string(entry.manifest.identity.kind);
            if (entry_kind != key.first) return entry_kind < key.first;
            return std::string_view(entry.manifest.identity.name) < key.second;
        });
    if (it == entries.end() || it->manifest.identity.kind != kind ||
        it->manifest.identity.name != name) {
        return nullptr;
    }
    return &*it;
}

SnapshotEntry* find_entry(std::vector<SnapshotEntry>& entries,
                          ExecutableKind              kind,
                          std::string_view            name) noexcept {
    return const_cast<SnapshotEntry*>(
        find_entry(static_cast<const std::vector<SnapshotEntry>&>(entries), kind, name));
}

json encode_identity(const ExecutableIdentity& identity) {
    return json{{"kind", std::string(to_string(identity.kind))},
                {"name", identity.name},
                {"semantic_version", identity.semantic_version},
                {"implementation_digest", identity.implementation_digest}};
}

json encode_manifest(const SnapshotEntry& entry) {
    const auto& manifest           = entry.manifest;
    json        value              = encode_identity(manifest.identity);
    value["effect_mode"]           = std::string(to_string(manifest.effect_mode));
    value["execution_guarantee"]    = std::string(to_string(manifest.execution_guarantee));
    value["attestation_id"]        = manifest.attestation_id;
    value["required_capabilities"] = manifest.required_capabilities;
    value["declared_effects"]      = manifest.declared_effects;
    json dependencies              = json::array();
    for (const auto& dependency : manifest.required_executables)
        dependencies.push_back(encode_identity(dependency));
    value["required_executables"] = std::move(dependencies);
    value["metadata"]             = detail::owned_json_copy(entry.metadata);
    return value;
}

json encode_native_metadata(const NativeControlMetadata& metadata,
                            std::optional<std::uint32_t> import_slot) {
    const auto encode_contract = [](const ContractRecord& contract) {
        return json{{"schema_version", contract.schema_version},
                    {"schema", detail::owned_json_copy(contract.schema)}};
    };
    json result{
        {"native_abi_version", NEOGRAPH_PROGRAM_NATIVE_ABI_V1},
        {"input_contract", encode_contract(metadata.input_contract)},
        {"output_contract", encode_contract(metadata.output_contract)},
        {"idempotency", std::string(to_string(metadata.idempotency))},
        {"replay_behavior", std::string(to_string(metadata.replay_behavior))},
        {"resource_declaration",
         {{"max_input_bytes", metadata.resource_declaration.max_input_bytes},
          {"max_output_bytes", metadata.resource_declaration.max_output_bytes},
          {"advisory_wall_time_ms", metadata.resource_declaration.advisory_wall_time_ms},
          {"advisory_memory_bytes", metadata.resource_declaration.advisory_memory_bytes}}},
    };
    if (import_slot) result["import_slot"] = *import_slot;
    return result;
}

ExecutionGuarantee native_execution_guarantee(const NativeControlMetadata& metadata) {
    switch (metadata.replay_behavior) {
        case NativeReplayBehavior::Deterministic:
            return ExecutionGuarantee::Strict;
        case NativeReplayBehavior::Recorded:
            return ExecutionGuarantee::Recorded;
        case NativeReplayBehavior::Unmanaged:
            return ExecutionGuarantee::Unmanaged;
    }
    throw std::invalid_argument("Native control binding replay behavior is unsupported");
}

ExecutableRequirementResolver make_wasm_host_requirement_resolver(
    std::shared_ptr<const detail::WasmHostPackTable> pack_table) {
    return [pack_table = std::move(pack_table)](const json& config) {
        std::vector<ExecutableIdentity> out;
        if (!pack_table || !config.is_object() || !config.contains("host_capabilities") ||
            !config["host_capabilities"].is_array()) {
            return out;
        }
        for (const auto& item : config["host_capabilities"]) {
            if (!item.is_string()) continue;
            const auto cap = item.get<std::string>();
            const auto it  = pack_table->by_capability.find(cap);
            if (it != pack_table->by_capability.end()) {
                out.push_back(it->second.identity);
            }
        }
        return out;
    };
}

}  // namespace

struct RegistrySnapshot::Impl {
    graph::GraphRegistry                    registry;
    std::vector<SnapshotEntry>              entries;
    std::string                             fingerprint;
    json                                    manifest;
    std::shared_ptr<const detail::WasmHostPackTable> wasm_host_pack_table;
};

struct RegistrySnapshotBuilder::Impl {
    struct ImportedBinding {
        std::string        alias;
        ExecutableIdentity target;
    };

    graph::GraphRegistry                    registry;
    std::vector<SnapshotEntry>              entries;
    std::vector<ImportedBinding>            imported_targets;
    std::shared_ptr<detail::WasmHostPackTable> wasm_host_pack_table =
        std::make_shared<detail::WasmHostPackTable>();
};

RegistrySnapshot::RegistrySnapshot(std::shared_ptr<const Impl> impl) : impl_(std::move(impl)) {}
RegistrySnapshot::~RegistrySnapshot() = default;

const std::string& RegistrySnapshot::fingerprint() const noexcept {
    return impl_->fingerprint;
}

std::vector<ExecutableIdentity> RegistrySnapshot::identities() const {
    std::vector<ExecutableIdentity> values;
    values.reserve(impl_->entries.size());
    for (const auto& entry : impl_->entries)
        values.push_back(entry.manifest.identity);
    return values;
}

std::optional<ExecutableManifest> RegistrySnapshot::find(ExecutableKind   kind,
                                                         std::string_view name) const {
    const auto* entry = find_entry(impl_->entries, kind, name);
    if (!entry) return std::nullopt;
    return entry->manifest;
}

std::optional<NativeControlBinding> RegistrySnapshot::find_native(std::string_view name) const {
    const auto* entry = find_entry(impl_->entries, ExecutableKind::Imported, name);
    if (!entry || !entry->native_binding.has_value()) return std::nullopt;
    return entry->native_binding;
}

std::optional<WasmHostCapabilityPack> RegistrySnapshot::find_wasm_host_pack(
    std::string_view capability_name) const {
    if (!impl_ || !impl_->wasm_host_pack_table) return std::nullopt;
    const auto it = impl_->wasm_host_pack_table->by_capability.find(std::string(capability_name));
    if (it == impl_->wasm_host_pack_table->by_capability.end()) return std::nullopt;
    return it->second.pack;
}

const ExecutableManifest* detail::RegistrySnapshotAccess::find_manifest(
    const RegistrySnapshot& snapshot, ExecutableKind kind, std::string_view name) noexcept {
    if (!snapshot.impl_) return nullptr;
    const auto* entry = find_entry(snapshot.impl_->entries, kind, name);
    return entry ? &entry->manifest : nullptr;
}

const json* detail::RegistrySnapshotAccess::find_metadata(
    const RegistrySnapshot& snapshot, ExecutableKind kind, std::string_view name) noexcept {
    if (!snapshot.impl_) return nullptr;
    const auto* entry = find_entry(snapshot.impl_->entries, kind, name);
    return entry ? &entry->metadata : nullptr;
}

std::optional<WasmResourceLimits> detail::RegistrySnapshotAccess::find_wasm_limits(
    const RegistrySnapshot& snapshot, ExecutableKind kind, std::string_view name) noexcept {
    if (!snapshot.impl_) return std::nullopt;
    const auto* entry = find_entry(snapshot.impl_->entries, kind, name);
    return entry ? entry->wasm_limits : std::nullopt;
}

std::optional<WasmHostCallLimits> detail::RegistrySnapshotAccess::find_wasm_host_call_limits(
    const RegistrySnapshot& snapshot, ExecutableKind kind, std::string_view name) noexcept {
    if (!snapshot.impl_) return std::nullopt;
    const auto* entry = find_entry(snapshot.impl_->entries, kind, name);
    return entry ? entry->wasm_host_limits : std::nullopt;
}

std::shared_ptr<const detail::WasmHostPackTable>
detail::RegistrySnapshotAccess::wasm_host_pack_table(const RegistrySnapshot& snapshot) noexcept {
    if (!snapshot.impl_) return {};
    return snapshot.impl_->wasm_host_pack_table;
}

const ExecutableManifest& detail::RegistrySnapshotAccess::require_manifest(
    const RegistrySnapshot& snapshot, ExecutableKind kind, std::string_view name) {
    const auto* entry = find_entry(snapshot.impl_->entries, kind, name);
    if (!entry) {
        throw std::out_of_range("Executable manifest is absent from the RegistrySnapshot");
    }
    return entry->manifest;
}

std::vector<ExecutableIdentity> detail::RegistrySnapshotAccess::resolve_node_requirements(
    const RegistrySnapshot& snapshot,
    std::string_view        name,
    const json&             node_config) {
    const auto* entry = find_entry(snapshot.impl_->entries, ExecutableKind::Node, name);
    if (!entry) {
        throw std::out_of_range("Node manifest is absent from the RegistrySnapshot");
    }
    if (!entry->requirement_resolver) return {};
    const auto owned_config = detail::owned_json_copy(node_config);
    return entry->requirement_resolver(owned_config);
}

std::vector<ExecutableIdentity> detail::RegistrySnapshotAccess::resolve_condition_requirements(
    const RegistrySnapshot& snapshot,
    std::string_view        name,
    const json&             condition_config) {
    const auto* entry = find_entry(snapshot.impl_->entries, ExecutableKind::Condition, name);
    if (!entry) {
        throw std::out_of_range("Condition manifest is absent from the RegistrySnapshot");
    }
    if (!entry->requirement_resolver) return {};
    const auto owned_config = detail::owned_json_copy(condition_config);
    return entry->requirement_resolver(owned_config);
}
std::vector<detail::RegistryNativeControlBinding> detail::RegistrySnapshotAccess::native_bindings(
    const RegistrySnapshot& snapshot) {
    std::vector<detail::RegistryNativeControlBinding> result;
    for (const auto& entry : snapshot.impl_->entries) {
        if (!entry.native_import_slot || !entry.native_binding) continue;
        result.push_back(
            {*entry.native_import_slot, entry.manifest.identity, *entry.native_binding});
    }
    return result;
}

std::shared_ptr<const graph::GraphRegistry>
detail::RegistrySnapshotAccess::runtime_registry(const RegistrySnapshot& snapshot) {
    return {snapshot.impl_, &snapshot.impl_->registry};
}

graph::TopologySpec detail::RegistrySnapshotAccess::parse_local(const RegistrySnapshot& snapshot,
                                                                const json& definition) {
    return graph::GraphCompiler::parse_local(definition, snapshot.impl_->registry);
}
graph::ParseReport detail::RegistrySnapshotAccess::parse_local_report(
    const RegistrySnapshot& snapshot, const json& definition) {
    return graph::GraphCompiler::parse_local_report(definition, snapshot.impl_->registry);
}

graph::RoundTripReport detail::RegistrySnapshotAccess::verify_roundtrip_report(
    const json& definition, const graph::TopologySpec& topology) {
    return graph::GraphCompiler::verify_roundtrip_report(definition, topology);
}

graph::ValidationReport detail::RegistrySnapshotAccess::validate_local(
    const RegistrySnapshot& snapshot, const graph::TopologySpec& topology) {
    return graph::GraphValidator::validate_local(topology, snapshot.impl_->registry);
}

graph::ValidationReport detail::RegistrySnapshotAccess::validate_local(
    const RegistrySnapshot&         snapshot,
    const graph::TopologySpec&      topology,
    const graph::ValidationOptions& options) {
    return graph::GraphValidator::validate_local(topology, snapshot.impl_->registry, options);
}

graph::CompiledGraph detail::RegistrySnapshotAccess::link_local(const RegistrySnapshot&   snapshot,
                                                                graph::TopologySpec       topology,
                                                                const graph::NodeContext& context) {
    return graph::GraphCompiler::link_local(std::move(topology), context, snapshot.impl_->registry);
}

json RegistrySnapshot::manifest() const {
    return detail::owned_json_copy(impl_->manifest);
}

std::string RegistrySnapshot::serialize_canonical() const {
    return detail::canonical_json_bytes(impl_->manifest);
}

RegistrySnapshotBuilder::RegistrySnapshotBuilder() : impl_(std::make_unique<Impl>()) {}
RegistrySnapshotBuilder::RegistrySnapshotBuilder(RegistrySnapshotBuilder&&) noexcept = default;
RegistrySnapshotBuilder& RegistrySnapshotBuilder::operator=(RegistrySnapshotBuilder&&) noexcept =
    default;
RegistrySnapshotBuilder::~RegistrySnapshotBuilder() = default;

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_node(
    ExecutableManifest            manifest,
    graph::NodeFactoryFn          factory,
    json                          config_schema,
    json                          effects,
    ExecutableRequirementResolver requirement_resolver) {
    const bool allow_executable_bindings = manifest.effect_mode == EffectMode::TrustedNative;
    require_effects_object(effects);
    return add_node_impl(std::move(manifest), std::move(factory), std::move(config_schema),
                         std::move(effects), std::move(requirement_resolver),
                         allow_executable_bindings);
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_host_brokered_node(
    ExecutableManifest            manifest,
    graph::NodeFactoryFn          factory,
    json                          config_schema,
    json                          effects,
    ExecutableRequirementResolver requirement_resolver) {
    if (manifest.effect_mode != EffectMode::Brokered)
        throw std::invalid_argument("Host broker node must declare Brokered effects");
    require_effects_object(effects);
    return add_node_impl(std::move(manifest), std::move(factory), std::move(config_schema),
                         std::move(effects), std::move(requirement_resolver), true);
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_core_llm_call(
    ExecutableManifest manifest, ExecutableRequirementResolver requirement_resolver) {
    if (manifest.effect_mode != EffectMode::Brokered ||
        manifest.identity.name != "llm_call")
        throw std::invalid_argument("Core llm_call must be a brokered llm_call Node");
    return add_node_impl(
        std::move(manifest),
        [](const std::string& name, const json&, const graph::NodeContext& context) {
            return std::make_unique<graph::LLMCallNode>(name, context);
        },
        json{{"type", "object"}},
        json{{"reads", json::array({"messages"})},
             {"writes", json::array({"messages"})}},
        std::move(requirement_resolver), true);
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_core_tool_dispatch(
    ExecutableManifest manifest, ExecutableRequirementResolver requirement_resolver) {
    if (manifest.effect_mode != EffectMode::Brokered ||
        manifest.identity.name != "tool_dispatch")
        throw std::invalid_argument("Core tool_dispatch must be a brokered tool_dispatch Node");
    return add_node_impl(
        std::move(manifest),
        [](const std::string& name, const json&, const graph::NodeContext& context) {
            return std::make_unique<graph::ToolDispatchNode>(name, context);
        },
        json{{"type", "object"}},
        json{{"reads", json::array({"messages"})},
             {"writes", json::array({"messages"})}},
        std::move(requirement_resolver), true);
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_core_endpoint_node(
    ExecutableManifest manifest, ExecutableRequirementResolver requirement_resolver) {
    const auto type = manifest.identity.name;
    if (manifest.effect_mode != EffectMode::Brokered || !graph::is_endpoint_node_type(type))
        throw std::invalid_argument("Core endpoint node must be a brokered endpoint node type");
    // The node's channels are its configuration, so it has no effect contract: null, as for the same node
    // type in a Core graph, and the validator skips its channel analysis. An empty object would instead
    // declare a node that reads and writes nothing.
    return add_node_impl(
        std::move(manifest),
        [type](const std::string& name, const json& config, const graph::NodeContext& context) {
            return graph::NodeFactory::instance().create(type, name, config, context);
        },
        graph::NodeFactory::instance().config_schema(type), json(nullptr),
        std::move(requirement_resolver), true);
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_core_wasm_node(
    ExecutableManifest manifest, WasmResourceLimits limits) {
    return add_core_wasm_node(std::move(manifest), limits, WasmHostCallLimits{});
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_core_wasm_node(
    ExecutableManifest manifest, WasmResourceLimits limits, WasmHostCallLimits host_limits) {
    if (manifest.identity.kind != ExecutableKind::Node ||
        manifest.identity.name != CORE_WASM_NODE_NAME ||
        manifest.effect_mode != EffectMode::Brokered) {
        throw std::invalid_argument(
            "Core wasm_node must be a Brokered Node named 'core.wasm_node'");
    }
    validate_wasm_resource_limits(limits);
    validate_wasm_host_call_limits(host_limits);
    std::shared_ptr<const detail::WasmHostPackTable> pack_table = impl_->wasm_host_pack_table;
    auto resolver = make_wasm_host_requirement_resolver(pack_table);
    add_node_impl(
        std::move(manifest),
        [limits, host_limits, pack_table = std::move(pack_table)](
            const std::string& name, const json& config, const graph::NodeContext&) {
            return detail::create_wasm_graph_node(name, config, limits, host_limits, pack_table);
        },
        detail::wasm_node_config_schema(), json(nullptr), std::move(resolver), false);
    impl_->entries.back().metadata["wasm_resource_limits"] =
        detail::wasm_resource_limits_json(limits);
    impl_->entries.back().metadata["wasm_runtime"] = std::string(wasm_runtime_identity());
    if (host_limits != WasmHostCallLimits{}) {
        impl_->entries.back().metadata["wasm_host_call_limits"] =
            detail::wasm_host_call_limits_json(host_limits);
    }
    impl_->entries.back().wasm_limits      = limits;
    impl_->entries.back().wasm_host_limits = host_limits;
    return *this;
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_core_wasm_condition(
    ExecutableManifest manifest, WasmResourceLimits limits) {
    return add_core_wasm_condition(std::move(manifest), limits, WasmHostCallLimits{});
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_core_wasm_condition(
    ExecutableManifest manifest, WasmResourceLimits limits, WasmHostCallLimits host_limits) {
    if (manifest.identity.kind != ExecutableKind::Condition ||
        manifest.identity.name != CORE_WASM_CONDITION_NAME ||
        manifest.effect_mode != EffectMode::Brokered) {
        throw std::invalid_argument(
            "Core wasm_condition must be a Brokered Condition named 'core.wasm_condition'");
    }
    validate_manifest(manifest);
    validate_wasm_resource_limits(limits);
    validate_wasm_host_call_limits(host_limits);
    std::shared_ptr<const detail::WasmHostPackTable> pack_table = impl_->wasm_host_pack_table;
    auto resolver = make_wasm_host_requirement_resolver(pack_table);
    impl_->registry.register_condition_factory(
        manifest.identity.name,
        [limits, host_limits, pack_table = std::move(pack_table)](const json& config) {
            return detail::make_wasm_condition_fn(config, limits, host_limits, pack_table);
        },
        graph::ConditionSpec{{}, true});
    json metadata{{"labels", json::array()},
                  {"open", true},
                  {"wasm_resource_limits", detail::wasm_resource_limits_json(limits)},
                  {"wasm_runtime", std::string(wasm_runtime_identity())}};
    if (host_limits != WasmHostCallLimits{}) {
        metadata["wasm_host_call_limits"] = detail::wasm_host_call_limits_json(host_limits);
    }
    impl_->entries.push_back(SnapshotEntry{std::move(manifest),
                                           detail::owned_json_copy(metadata),
                                           std::move(resolver),
                                           std::nullopt,
                                           std::nullopt,
                                           limits,
                                           host_limits,
                                           std::nullopt});
    return *this;
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_node_impl(
    ExecutableManifest            manifest,
    graph::NodeFactoryFn          factory,
    json                          config_schema,
    json                          effects,
    ExecutableRequirementResolver requirement_resolver,
    bool                          allow_executable_bindings) {
    require_kind(manifest, ExecutableKind::Node);
    validate_manifest(manifest);
    if (!factory) throw std::invalid_argument("Node factory must not be empty");
    if (!config_schema.is_object() || !(effects.is_object() || effects.is_null())) {
        throw std::invalid_argument("Node config_schema and effects must be objects");
    }
    config_schema = detail::owned_json_copy(config_schema);
    effects       = detail::owned_json_copy(effects);
    auto requirements = manifest.required_executables;
    auto node_factory =
        [factory = std::move(factory), requirements = std::move(requirements),
         requirement_resolver, allow_executable_bindings](const std::string& name, const json& config,
                                                const graph::NodeContext& context) {
            auto narrowed = node_capability_context(context, requirements, requirement_resolver,
                                                    config, allow_executable_bindings);
            return factory(name, config, narrowed);
        };
    if (effects.is_null())
        impl_->registry.register_type(manifest.identity.name, std::move(node_factory), config_schema);
    else
        impl_->registry.register_type(manifest.identity.name, std::move(node_factory), config_schema, effects);
    impl_->entries.push_back(
        SnapshotEntry{std::move(manifest),
                      detail::owned_json_copy(
                          json{{"config_schema", config_schema}, {"effects", effects}}),
                      std::move(requirement_resolver)});
    return *this;
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_reducer(ExecutableManifest manifest,
                                                              graph::ReducerFn   reducer) {
    require_kind(manifest, ExecutableKind::Reducer);
    validate_manifest(manifest);
    if (!reducer) throw std::invalid_argument("Reducer callable must not be empty");
    impl_->registry.register_reducer(manifest.identity.name, std::move(reducer));
    impl_->entries.push_back(SnapshotEntry{std::move(manifest), json::object(), {}});
    return *this;
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_condition(
    ExecutableManifest                  manifest,
    graph::ConditionFn                  condition,
    std::optional<graph::ConditionSpec> spec) {
    require_kind(manifest, ExecutableKind::Condition);
    validate_manifest(manifest);
    if (!condition) throw std::invalid_argument("Condition callable must not be empty");
    json metadata = json::object();
    if (spec) {
        normalize_strings(spec->labels, "condition labels");
        metadata["labels"] = spec->labels;
        metadata["open"]   = spec->open;
        impl_->registry.register_condition(manifest.identity.name, std::move(condition),
                                           std::move(*spec));
    } else {
        metadata["declared"] = false;
        impl_->registry.register_condition(manifest.identity.name, std::move(condition));
    }
    impl_->entries.push_back(
        SnapshotEntry{std::move(manifest), detail::owned_json_copy(metadata), {}});
    return *this;
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_provider(ExecutableManifest manifest,
                                                               ProviderMetadata   metadata) {
    require_kind(manifest, ExecutableKind::Provider);
    validate_manifest(manifest);
    if (!metadata.request_schema.is_object() || !metadata.response_schema.is_object()) {
        throw std::invalid_argument("Provider request_schema and response_schema must be objects");
    }
    impl_->entries.push_back(
        SnapshotEntry{std::move(manifest),
                      detail::owned_json_copy(json{{"request_schema", metadata.request_schema},
                                                   {"response_schema", metadata.response_schema}}),
                      {}});
    return *this;
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_tool(ExecutableManifest manifest,
                                                           ToolMetadata       metadata) {
    require_kind(manifest, ExecutableKind::Tool);
    validate_manifest(manifest);
    if (!metadata.input_schema.is_object() || !metadata.output_schema.is_object()) {
        throw std::invalid_argument("Tool input_schema and output_schema must be objects");
    }
    impl_->entries.push_back(
        SnapshotEntry{std::move(manifest),
                      detail::owned_json_copy(json{{"input_schema", metadata.input_schema},
                                                   {"output_schema", metadata.output_schema}}),
                      {}});
    return *this;
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_imported(
    ExecutableManifest manifest, ImportedExecutableMetadata metadata) {
    require_kind(manifest, ExecutableKind::Imported);
    validate_manifest(manifest);
    require_nonempty(metadata.module_id, "Imported module_id");
    require_nonempty(metadata.export_name, "Imported export_name");
    require_digest(metadata.dependency_digest, "Imported dependency_digest");
    validate_identity(metadata.target);
    if (metadata.target.kind == ExecutableKind::Imported) {
        throw std::invalid_argument("Imported executable target cannot itself be imported");
    }
    if (metadata.export_name != manifest.identity.name ||
        metadata.target.semantic_version != manifest.identity.semantic_version ||
        metadata.target.implementation_digest != manifest.identity.implementation_digest) {
        throw std::invalid_argument("Imported manifest identity does not match its exact target");
    }
    if (!manifest.required_executables.empty() &&
        (manifest.required_executables.size() != 1 ||
         manifest.required_executables.front() != metadata.target)) {
        throw std::invalid_argument("Imported executable may depend only on its exact target");
    }
    manifest.required_executables = {metadata.target};
    normalize_dependencies(manifest);
    impl_->imported_targets.push_back({manifest.identity.name, metadata.target});
    impl_->entries.push_back(
        SnapshotEntry{std::move(manifest),
                      detail::owned_json_copy(json{{"module_id", metadata.module_id},
                                                   {"export_name", metadata.export_name},
                                                   {"dependency_digest", metadata.dependency_digest},
                                                   {"target", encode_identity(metadata.target)}}),
                      {}});
    return *this;
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_native(ExecutableManifest manifest,
                                                              NativeControlBinding binding) & {
    require_kind(manifest, ExecutableKind::Imported);
    validate_manifest(manifest);
    if (!binding.valid()) throw std::invalid_argument("Native control binding must not be empty");

    const auto& metadata = binding.metadata();
    if (manifest.execution_guarantee != native_execution_guarantee(metadata)) {
        throw std::invalid_argument(
            "Native control manifest execution_guarantee does not match its replay behavior");
    }
    impl_->entries.push_back(
        SnapshotEntry{std::move(manifest),
                      detail::owned_json_copy(encode_native_metadata(metadata, std::nullopt)),
                      {},
                      std::move(binding),
                      std::nullopt});
    return *this;
}

RegistrySnapshotBuilder&& RegistrySnapshotBuilder::add_native(ExecutableManifest manifest,
                                                               NativeControlBinding binding) && {
    this->add_native(std::move(manifest), std::move(binding));
    return std::move(*this);
}
RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_native(std::uint32_t        import_slot,
                                                             ExecutableManifest   manifest,
                                                             NativeControlBinding binding) & {
    if (import_slot < NATIVE_CONTROL_IMPORT_SLOT_MIN) {
        throw std::invalid_argument(
            "Native control import_slot collides with a built-in JavaScript command slot");
    }
    require_kind(manifest, ExecutableKind::Imported);
    validate_manifest(manifest);
    if (!binding.valid()) throw std::invalid_argument("Native control binding must not be empty");

    const auto& metadata = binding.metadata();
    if (manifest.execution_guarantee != native_execution_guarantee(metadata)) {
        throw std::invalid_argument(
            "Native control manifest execution_guarantee does not match its replay behavior");
    }
    impl_->entries.push_back(
        SnapshotEntry{std::move(manifest),
                      detail::owned_json_copy(encode_native_metadata(metadata, import_slot)),
                      {},
                      std::move(binding),
                      import_slot});
    return *this;
}

RegistrySnapshotBuilder&& RegistrySnapshotBuilder::add_native(std::uint32_t        import_slot,
                                                              ExecutableManifest   manifest,
                                                              NativeControlBinding binding) && {
    this->add_native(import_slot, std::move(manifest), std::move(binding));
    return std::move(*this);
}

RegistrySnapshotBuilder& RegistrySnapshotBuilder::add_wasm_host_pack(
    ExecutableManifest manifest, WasmHostCapabilityPack pack) & {
    require_kind(manifest, ExecutableKind::Imported);
    validate_manifest(manifest);
    if (!pack.valid()) {
        throw std::invalid_argument("WASM host capability pack must not be empty");
    }
    if (manifest.identity.name != pack.pack_name()) {
        throw std::invalid_argument(
            "WASM host pack manifest identity.name must match pack.pack_name()");
    }
    if (manifest.identity.implementation_digest != pack.implementation_digest()) {
        throw std::invalid_argument(
            "WASM host pack manifest implementation_digest must match pack.implementation_digest()");
    }
    if (std::find(manifest.required_capabilities.begin(), manifest.required_capabilities.end(),
                  pack.capability_name()) == manifest.required_capabilities.end()) {
        throw std::invalid_argument(
            "WASM host pack manifest required_capabilities must include pack.capability_name()");
    }
    json metadata{
        {"kind", "wasm_host_pack"},
        {"pack_name", pack.pack_name()},
        {"capability_name", pack.capability_name()},
        {"implementation_digest", pack.implementation_digest()},
    };
    impl_->entries.push_back(SnapshotEntry{std::move(manifest),
                                           detail::owned_json_copy(metadata),
                                           {},
                                           std::nullopt,
                                           std::nullopt,
                                           std::nullopt,
                                           std::nullopt,
                                           std::move(pack)});
    return *this;
}

RegistrySnapshotBuilder&& RegistrySnapshotBuilder::add_wasm_host_pack(
    ExecutableManifest manifest, WasmHostCapabilityPack pack) && {
    this->add_wasm_host_pack(std::move(manifest), std::move(pack));
    return std::move(*this);
}

RegistrySnapshot RegistrySnapshotBuilder::build() && {
    if (!impl_) throw std::logic_error("RegistrySnapshotBuilder was already consumed");
    std::sort(impl_->entries.begin(), impl_->entries.end(), entry_less);
    const auto duplicate =
        std::adjacent_find(impl_->entries.begin(), impl_->entries.end(),
                           [](const SnapshotEntry& lhs, const SnapshotEntry& rhs) {
                               return lhs.manifest.identity.kind == rhs.manifest.identity.kind &&
                                      lhs.manifest.identity.name == rhs.manifest.identity.name;
                           });
    if (duplicate != impl_->entries.end()) {
        throw std::invalid_argument("Duplicate executable registration: " +
                                    duplicate->manifest.identity.name);
    }
    std::vector<std::uint32_t> native_slots;
    impl_->wasm_host_pack_table->by_capability.clear();
    for (const auto& entry : impl_->entries) {
        if (entry.native_import_slot) native_slots.push_back(*entry.native_import_slot);
        if (entry.wasm_host_pack) {
            const auto [it, inserted] = impl_->wasm_host_pack_table->by_capability.emplace(
                entry.wasm_host_pack->capability_name(),
                detail::WasmHostPackBindingEntry{entry.manifest.identity,
                                                 *entry.wasm_host_pack});
            if (!inserted) {
                throw std::invalid_argument(
                    "Duplicate WASM host pack capability registration: " +
                    entry.wasm_host_pack->capability_name());
            }
        }
    }
    std::sort(native_slots.begin(), native_slots.end());
    if (std::adjacent_find(native_slots.begin(), native_slots.end()) != native_slots.end()) {
        throw std::invalid_argument("Duplicate native control import_slot registration");
    }
    for (const auto& binding : impl_->imported_targets) {
        const auto* local = find_entry(impl_->entries, binding.target.kind, binding.target.name);
        if (!local || local->manifest.identity != binding.target) {
            throw std::invalid_argument(
                "Imported executable target is absent from the RegistrySnapshot");
        }
        auto* alias = find_entry(impl_->entries, ExecutableKind::Imported, binding.alias);
        if (!alias) {
            throw std::logic_error("Imported executable alias is absent during snapshot sealing");
        }
        alias->manifest.effect_mode           = local->manifest.effect_mode;
        alias->manifest.required_capabilities = local->manifest.required_capabilities;
        alias->manifest.declared_effects      = local->manifest.declared_effects;
        alias->manifest.execution_guarantee    = local->manifest.execution_guarantee;
        validate_manifest(alias->manifest);
    }
    for (const auto& entry : impl_->entries) {
        for (const auto& dependency : entry.manifest.required_executables) {
            const auto* local = find_entry(impl_->entries, dependency.kind, dependency.name);
            if (!local || local->manifest.identity != dependency) {
                throw std::invalid_argument(
                    "Required executable is absent or has a mismatched exact identity: " +
                    dependency.name);
            }
        }
    }

    json entries = json::array();
    for (const auto& entry : impl_->entries)
        entries.push_back(encode_manifest(entry));
    json       body{{"format", "neograph-registry-snapshot"},
                    {"storage_schema_version", kStorageSchemaVersion},
                    {"entries", std::move(entries)}};
    const auto fingerprint =
        detail::sha256_identity("registry-snapshot-v1", detail::canonical_json_bytes(body));
    body["fingerprint"] = fingerprint;

    auto result                  = std::make_shared<RegistrySnapshot::Impl>();
    result->registry             = std::move(impl_->registry);
    result->entries              = std::move(impl_->entries);
    result->fingerprint          = fingerprint;
    result->manifest             = detail::owned_json_copy(body);
    result->wasm_host_pack_table = std::move(impl_->wasm_host_pack_table);
    impl_.reset();
    return RegistrySnapshot(std::move(result));
}

std::string_view to_string(EffectMode mode) noexcept {
    switch (mode) {
        case EffectMode::Brokered:
            return "brokered";
        case EffectMode::TrustedNative:
            return "trusted_native";
    }
    return "unknown";
}

EffectMode effect_mode_from_string(std::string_view value) {
    if (value == "brokered") return EffectMode::Brokered;
    if (value == "trusted_native") return EffectMode::TrustedNative;
    throw std::invalid_argument("Unknown Program effect mode: " + std::string(value));
}

}  // namespace neograph::program
