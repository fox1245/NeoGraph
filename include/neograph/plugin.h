/**
 * @file plugin.h
 * @brief Ownership-safe dynamic shared-library plugin loader for NeoGraph Core nodes and tools.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/graph/configuration_failure.h>
#include <neograph/graph/registry.h>
#include <neograph/json.h>
#include <neograph/plugin_abi.h>
#include <neograph/tool.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::program::detail {
struct NativePluginProgramAccess;
}

namespace neograph {

class NativePlugin;

namespace detail {
struct LoadedPluginModule;

NEOGRAPH_API void quiesce_plugin_worker_pool() noexcept;

struct NativePluginProgramControlBinding {
    std::shared_ptr<const void>               module_lease;
    neograph_plugin_program_control_create_v1 create_binding   = nullptr;
    void*                                     userdata         = nullptr;
    std::size_t                               max_output_bytes = 0;
};

struct NativePluginWasmHostPackBinding {
    std::shared_ptr<const void>             module_lease;
    std::string                             pack_name;
    std::string                             capability_name;
    std::string                             plugin_sha256_digest;
    void*                                   userdata         = nullptr;
    neograph_plugin_wasm_host_op_invoke_v1  invoke_op        = nullptr;
    std::size_t                             max_output_bytes = 0;
};
}  // namespace detail
}  // namespace neograph

namespace neograph::program::detail {
struct NEOGRAPH_API NativePluginProgramAccess {
    static neograph::detail::NativePluginProgramControlBinding resolve_control(
        const neograph::NativePlugin& plugin, std::string_view control_name);
    static neograph::detail::NativePluginWasmHostPackBinding resolve_wasm_host_pack(
        const neograph::NativePlugin& plugin, std::string_view pack_name);
};
}  // namespace neograph::program::detail

namespace neograph {

/**
 * Whether this build supports loading OS shared libraries (`dlopen` / `LoadLibraryExW`).
 * WebAssembly targets keep pure-C ABI layout unavailable at runtime and refuse with
 * `NativePluginUnavailable`.
 */
#if defined(__wasm32__) || defined(__EMSCRIPTEN__) || defined(__wasi__)
inline constexpr bool NATIVE_PLUGINS_AVAILABLE = false;
#else
inline constexpr bool NATIVE_PLUGINS_AVAILABLE = true;
#endif

/**
 * Thrown by `NativePlugin::load()` when dynamic native plugins are unavailable on this target
 * or refused for host configuration policy reasons. Classified as `NG.ConfigError`.
 */
class NEOGRAPH_API NativePluginUnavailable final : public std::runtime_error,
                                                   public graph::ConfigurationFailure {
public:
    NativePluginUnavailable();
    explicit NativePluginUnavailable(const std::string& message);
};

/** Configuration options controlling plugin verification, lookup, and payload caps. */
struct NativePluginOptions {
    /** Optional expected SHA-256 hex digest (`<64-hex>` or `"sha256:<64-hex>"`, case-insensitive). */
    std::string expected_sha256;
    /** Fail closed if `expected_sha256` is empty when true. */
    bool        require_sha256    = false;
    /** Exported C ABI entry symbol name to resolve. */
    std::string entry_symbol      = NEOGRAPH_PLUGIN_ENTRY_SYMBOL;
    /** Maximum JSON payload size serialized into plugin node/tool calls. */
    std::size_t max_input_bytes   = 16u * 1024u * 1024u;
    /** Maximum payload size accepted from plugin responses/errors. */
    std::size_t max_output_bytes  = 16u * 1024u * 1024u;
    /** Call OS `dlclose` / `FreeLibrary` after the final module lease is released. */
    bool        unload_on_destroy = true;
};

/** Metadata describing one custom graph node exported by a loaded native plugin. */
struct NativePluginNodeInfo {
    std::string type_name;
    json        config_schema;
    json        effects;
    bool        inline_execution = false;
};

/** Metadata describing one tool exported by a loaded native plugin. */
struct NativePluginToolInfo {
    std::string name;
    std::string description;
    json        parameters_schema;
    bool        strict = false;
};

/** Metadata describing one WASM host capability pack exported by a loaded native plugin. */
struct NativePluginWasmHostPackInfo {
    std::string pack_name;
    std::string capability_name;
};

/** Host-owned copies, independent of the dynamic library's lifetime. */
struct NativePluginResources {
    json        manifest = json::object();
    std::string skill_markdown;
    std::string wasm_module;  // Unencoded binary, may contain NULs.
};

/** Immutable identity and export manifest of a loaded native plugin module. */
struct NativePluginInfo {
    std::string                               name;
    std::string                               version;
    std::string                               path;
    std::string                               sha256_hex;
    std::string                               sha256_digest;
    std::uint32_t                             abi_version = 0;
    std::vector<NativePluginNodeInfo>         nodes;
    std::vector<NativePluginToolInfo>         tools;
    std::vector<std::string>                  program_controls;
    std::vector<NativePluginWasmHostPackInfo> wasm_host_packs;
};

/**
 * Cooperative async/sync `Tool` adapter backed by a `NativePlugin` export.
 * Each instance retains a strong lease on the loaded shared library module.
 */
class NEOGRAPH_API NativePluginTool final : public Tool, public ContextualAsyncTool {
public:
    NativePluginTool(const NativePluginTool&)            = delete;
    NativePluginTool& operator=(const NativePluginTool&) = delete;
    NativePluginTool(NativePluginTool&&)                 = delete;
    NativePluginTool& operator=(NativePluginTool&&)      = delete;
    ~NativePluginTool() override;

    ChatTool    get_definition() const override;
    std::string execute(const json& arguments) override;
    std::string get_name() const override;
    asio::awaitable<std::string> execute_async(const json& arguments) override;
    asio::awaitable<std::string> execute_async(const json&          arguments,
                                               ToolExecutionContext context) override;

    const std::string& plugin_sha256() const noexcept;

private:
    struct Impl;
    explicit NativePluginTool(std::shared_ptr<Impl> impl);

    std::shared_ptr<Impl> impl_;
    friend class NativePlugin;
};

/**
 * Copyable handle owning a shared lease on a dynamically loaded C ABI v1 plugin.
 *
 * Dropping the last `NativePlugin` handle does not unload the shared library until every
 * registered factory, compiled node instance, tool, in-flight worker call, and Program
 * native control binding referencing the module has also quiesced.
 */
class NEOGRAPH_API NativePlugin final {
public:
    NativePlugin() = default;
    NativePlugin(const NativePlugin&) noexcept            = default;
    NativePlugin(NativePlugin&&) noexcept                 = default;
    NativePlugin& operator=(const NativePlugin&) noexcept = default;
    NativePlugin& operator=(NativePlugin&&) noexcept      = default;
    ~NativePlugin();

    /**
     * Canonicalize @p path, verify it is a regular file, compute its SHA-256 digest before
     * loading (rejecting mismatches fail-closed), load the dynamic library with isolated symbols,
     * and invoke `neograph_plugin_entry_v1`.
     */
    static NativePlugin load(const std::filesystem::path& path, NativePluginOptions options = {});

    bool valid() const noexcept;
    const NativePluginInfo& info() const;
    /** Empty resources when this module only implements the original entry point. */
    const NativePluginResources& resources() const;
    const std::string& sha256_hex() const;
    const std::string& sha256_digest() const;

    /** Register all exported custom node types into a scoped `GraphRegistry`. */
    void register_nodes(graph::GraphRegistry& registry) const;
    /** Register one exported custom node type into a scoped `GraphRegistry`. */
    void register_node(graph::GraphRegistry& registry, std::string_view type_name) const;
    /** Register all exported custom node types into the legacy process-global `NodeFactory`. */
    void register_nodes_global() const;
    /** Register one exported custom node type into the legacy process-global `NodeFactory`. */
    void register_node_global(std::string_view type_name) const;

    /** Instantiate `Tool` adapters for every tool exported by this plugin. */
    std::vector<std::shared_ptr<Tool>> tools() const;
    /** Instantiate a `NativePluginTool` adapter for one named exported tool. */
    std::shared_ptr<NativePluginTool> tool(std::string_view name) const;

private:
    explicit NativePlugin(std::shared_ptr<detail::LoadedPluginModule> impl);

    std::shared_ptr<detail::LoadedPluginModule> impl_;
    friend struct program::detail::NativePluginProgramAccess;
};

}  // namespace neograph
