#pragma once

#include <neograph/graph/compiler.h>
#include <neograph/graph/node.h>
#include <neograph/graph/types.h>
#include <neograph/program/diagnostic.h>
#include <neograph/program/wasm.h>

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace neograph::program::detail {

struct WasmHostPackTable;

/**
 * Thread-scoped RAII ceiling override supplying admitted `SealedWasmArtifact::resource_limits`
 * and `SealedWasmArtifact::host_call_limits` into `create_wasm_graph_node` and
 * `make_wasm_condition_fn` during synchronous `link_local` + `GraphEngine::link` materialization.
 */
class ScopedWasmLimitsOverride final {
public:
    ScopedWasmLimitsOverride(const std::vector<SealedWasmArtifact>& artifacts,
                             const graph::TopologySpec&             topology);
    ~ScopedWasmLimitsOverride();

    ScopedWasmLimitsOverride(const ScopedWasmLimitsOverride&)            = delete;
    ScopedWasmLimitsOverride& operator=(const ScopedWasmLimitsOverride&) = delete;

    std::optional<WasmResourceLimits> find_node_limits(std::string_view node_name) const;
    std::optional<WasmResourceLimits> find_condition_limits(const json& config) const;
    std::optional<WasmHostCallLimits> find_node_host_limits(std::string_view node_name) const;
    std::optional<WasmHostCallLimits> find_condition_host_limits(const json& config) const;

    static const ScopedWasmLimitsOverride* current() noexcept;

private:
    std::unordered_map<std::string, WasmResourceLimits> node_limits_;
    std::unordered_map<std::string, WasmResourceLimits> condition_limits_;
    std::unordered_map<std::string, WasmHostCallLimits> node_host_limits_;
    std::unordered_map<std::string, WasmHostCallLimits> condition_host_limits_;
    const ScopedWasmLimitsOverride*                     previous_ = nullptr;
};

json wasm_node_config_schema();
json wasm_resource_limits_json(const WasmResourceLimits& limits);
json wasm_host_call_limits_json(const WasmHostCallLimits& limits);

struct WasmArtifactDiagnostic {
    std::string code;
    std::string pointer;
    std::string message;
    json        witness;
};

/**
 * Validate every `core.wasm_node` node and `core.wasm_condition` edge in @p core_definition
 * against the intersected @p compiler_limits and registry host limits, returning sorted
 * canonical SealedWasmArtifact records.
 */
std::vector<SealedWasmArtifact> extract_and_validate_wasm_artifacts(
    const json&                              core_definition,
    const std::optional<WasmResourceLimits>& compiler_limits,
    const std::optional<WasmResourceLimits>& host_node_limits,
    const std::optional<WasmResourceLimits>& host_condition_limits,
    std::vector<WasmArtifactDiagnostic>&     diagnostics,
    const std::optional<WasmHostCallLimits>& compiler_host_limits       = std::nullopt,
    const std::optional<WasmHostCallLimits>& host_node_host_limits      = std::nullopt,
    const std::optional<WasmHostCallLimits>& host_condition_host_limits = std::nullopt,
    const WasmHostPackTable*                 pack_table                 = nullptr);

std::unique_ptr<graph::GraphNode> create_wasm_graph_node(
    const std::string&                       name,
    const json&                              config,
    const WasmResourceLimits&                host_limits,
    const WasmHostCallLimits&                host_call_limits = {},
    std::shared_ptr<const WasmHostPackTable> pack_table       = nullptr);

graph::ConditionFn make_wasm_condition_fn(
    const json&                              config,
    const WasmResourceLimits&                host_limits,
    const WasmHostCallLimits&                host_call_limits = {},
    std::shared_ptr<const WasmHostPackTable> pack_table       = nullptr);

}  // namespace neograph::program::detail
