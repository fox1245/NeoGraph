/**
 * @file program/registry.h
 * @brief Immutable executable registry snapshots for Program admission.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/graph/registry.h>
#include <neograph/json.h>
#include <neograph/program/native.h>
#include <neograph/program/wasm.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::program {

namespace detail {
class RegistrySnapshotAccess;
}

enum class EffectMode : std::uint8_t {
    Brokered,
    TrustedNative,
};

NEOGRAPH_PROGRAM_API std::string_view to_string(EffectMode mode) noexcept;
NEOGRAPH_PROGRAM_API EffectMode       effect_mode_from_string(std::string_view value);

struct ExecutableManifest {
    ExecutableIdentity              identity;
    EffectMode                      effect_mode = EffectMode::Brokered;
    std::string                     attestation_id;  // host declaration id; not a signature
    std::vector<std::string>        required_capabilities;
    std::vector<std::string>        declared_effects;
    std::vector<ExecutableIdentity> required_executables;
    /// Declared recoverability class of this executable's effect boundary.
    ExecutionGuarantee              execution_guarantee = ExecutionGuarantee::Strict;
};

struct ProviderMetadata {
    json request_schema;
    json response_schema;
};

struct ToolMetadata {
    json input_schema;
    json output_schema;
};

struct ImportedExecutableMetadata {
    std::string        module_id;
    std::string        export_name;
    std::string        dependency_digest;
    ExecutableIdentity target;
};
/**
 * @brief Pure node-config to exact executable requirements callback.
 * `node_config` is the exact sealed node-definition object passed to its
 * factory, including `type`.
 * The registry snapshot owns a copy, and the callback must deeply own all
 * immutable selector data it captures; borrowed resolver state is invalid. It
 * must be deterministic, must not dispatch or consult process-global state,
 * and may return only Provider, Tool, or Imported identities. Callback state
 * is deliberately absent from canonical serialization; its semantics are
 * identified by the owning node's explicit implementation digest.
 */
using ExecutableRequirementResolver =
    std::function<std::vector<ExecutableIdentity>(const json& node_config)>;

class NEOGRAPH_PROGRAM_API RegistrySnapshot {
public:
    RegistrySnapshot(const RegistrySnapshot&) noexcept            = default;
    RegistrySnapshot(RegistrySnapshot&&) noexcept                 = default;
    RegistrySnapshot& operator=(const RegistrySnapshot&) noexcept = default;
    RegistrySnapshot& operator=(RegistrySnapshot&&) noexcept      = default;
    ~RegistrySnapshot();

    const std::string&                fingerprint() const noexcept;
    std::vector<ExecutableIdentity>   identities() const;
    std::optional<ExecutableManifest> find(ExecutableKind kind, std::string_view name) const;
    json                              manifest() const;
    std::optional<NativeControlBinding> find_native(std::string_view name) const;
    std::optional<WasmHostCapabilityPack> find_wasm_host_pack(
        std::string_view capability_name) const;
    std::string                       serialize_canonical() const;

private:
    struct Impl;
    std::shared_ptr<const Impl> impl_;

    explicit RegistrySnapshot(std::shared_ptr<const Impl> impl);
    friend class RegistrySnapshotBuilder;
    friend class detail::RegistrySnapshotAccess;
};

/**
 * @brief Move-only builder for one sealed, process-local executable registry.
 *
 * Node, reducer, and condition callables are copied into registry-owned
 * std::function wrappers. Their capture graphs remain trusted embedding state:
 * callers must keep borrowed captures valid and thread-safe. Requirement
 * resolvers instead must deeply own immutable captures. Any callable semantic
 * change requires a new implementation digest. Provider and tool entries
 * contain metadata only; no runtime instance, transport client, or borrowed
 * registry is retained.
 */
class NEOGRAPH_PROGRAM_API RegistrySnapshotBuilder {
public:
    RegistrySnapshotBuilder();
    RegistrySnapshotBuilder(RegistrySnapshotBuilder&&) noexcept;
    RegistrySnapshotBuilder& operator=(RegistrySnapshotBuilder&&) noexcept;
    RegistrySnapshotBuilder(const RegistrySnapshotBuilder&)            = delete;
    RegistrySnapshotBuilder& operator=(const RegistrySnapshotBuilder&) = delete;
    ~RegistrySnapshotBuilder();

    RegistrySnapshotBuilder& add_node(
        ExecutableManifest            manifest,
        graph::NodeFactoryFn          factory,
        json                          config_schema,
        json                          effects,
        ExecutableRequirementResolver requirement_resolver = {});
    /// Host-reviewed broker nodes may retain only their exact declared bindings.
    /// The embedding host owns this native factory and its effect mediation;
    /// do not use this for model-authored or otherwise untrusted C++ factories.
    RegistrySnapshotBuilder& add_host_brokered_node(
        ExecutableManifest            manifest,
        graph::NodeFactoryFn          factory,
        json                          config_schema,
        json                          effects,
        ExecutableRequirementResolver requirement_resolver = {});
    /// Fixed NeoGraph implementations that may hold exact bound executables.
    /// Unlike arbitrary brokered C++ factories, these use the reviewed Core paths.
    RegistrySnapshotBuilder& add_core_llm_call(
        ExecutableManifest manifest,
        ExecutableRequirementResolver requirement_resolver);
    RegistrySnapshotBuilder& add_core_tool_dispatch(
        ExecutableManifest manifest,
        ExecutableRequirementResolver requirement_resolver);
    /// A built-in SchemaProvider endpoint node (#531): the manifest names its
    /// type (`embed`, `image_generate`, ..., `job_collect`). Its calls take the
    /// Core provider path, as llm_call's do: the host's provider call broker
    /// journals them, and a priced binding refuses them until the model
    /// catalogue can bound an endpoint call.
    RegistrySnapshotBuilder& add_core_endpoint_node(
        ExecutableManifest manifest,
        ExecutableRequirementResolver requirement_resolver);
    RegistrySnapshotBuilder& add_core_wasm_node(
        ExecutableManifest manifest,
        WasmResourceLimits limits = {});
    RegistrySnapshotBuilder& add_core_wasm_node(
        ExecutableManifest manifest,
        WasmResourceLimits limits,
        WasmHostCallLimits host_limits);
    RegistrySnapshotBuilder& add_core_wasm_condition(
        ExecutableManifest manifest,
        WasmResourceLimits limits = {});
    RegistrySnapshotBuilder& add_core_wasm_condition(
        ExecutableManifest manifest,
        WasmResourceLimits limits,
        WasmHostCallLimits host_limits);
    RegistrySnapshotBuilder& add_wasm_host_pack(
        ExecutableManifest     manifest,
        WasmHostCapabilityPack pack) &;
    RegistrySnapshotBuilder&& add_wasm_host_pack(
        ExecutableManifest     manifest,
        WasmHostCapabilityPack pack) &&;
    RegistrySnapshotBuilder& add_reducer(ExecutableManifest manifest, graph::ReducerFn reducer);
    RegistrySnapshotBuilder& add_condition(ExecutableManifest                  manifest,
                                           graph::ConditionFn                  condition,
                                           std::optional<graph::ConditionSpec> spec);
    RegistrySnapshotBuilder& add_provider(ExecutableManifest manifest, ProviderMetadata metadata);
    RegistrySnapshotBuilder& add_tool(ExecutableManifest manifest, ToolMetadata metadata);
    RegistrySnapshotBuilder& add_imported(ExecutableManifest         manifest,
                                          ImportedExecutableMetadata metadata);
    /** Register a native callable for direct lookup without granting a JavaScript slot. */
    RegistrySnapshotBuilder& add_native(ExecutableManifest manifest, NativeControlBinding binding) &;
    RegistrySnapshotBuilder&& add_native(ExecutableManifest manifest, NativeControlBinding binding) &&;
    /**
     * Seal a native binding to one non-built-in JavaScript import slot.
     *
     * The slot participates in the RegistrySnapshot fingerprint and is the
     * only authority accepted by `ng.hostCapability(slot, ...)` at runtime.
     */
    RegistrySnapshotBuilder&  add_native(std::uint32_t        import_slot,
                                         ExecutableManifest   manifest,
                                         NativeControlBinding binding) &;
    RegistrySnapshotBuilder&& add_native(std::uint32_t        import_slot,
                                         ExecutableManifest   manifest,
                                         NativeControlBinding binding) &&;

    RegistrySnapshot build() &&;

private:
    RegistrySnapshotBuilder& add_node_impl(
        ExecutableManifest            manifest,
        graph::NodeFactoryFn          factory,
        json                          config_schema,
        json                          effects,
        ExecutableRequirementResolver requirement_resolver,
        bool                          allow_executable_bindings);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace neograph::program
