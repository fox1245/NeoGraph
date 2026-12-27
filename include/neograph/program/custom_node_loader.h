#pragma once

#include <neograph/graph/node.h>
#include <neograph/plugin.h>
#include <neograph/program/wasm.h>
#include <neograph/runtime_context.h>

#include <functional>
#include <string>
#include <vector>

namespace neograph::program {

/** A host-approved shared library pinned to one immutable graph generation.
 * The host supplies the child orchestration policy and the trusted execution
 * context. Plugin text is never used as authority to enable a capability.
 */
class NEOGRAPH_PROGRAM_API CustomNodeLoader {
public:
    using Execute = std::function<asio::awaitable<graph::NodeOutput>(
        const CustomNodeLoader&, graph::NodeInput)>;

    static CustomNodeLoader open(const std::filesystem::path& path,
                                 std::string expected_sha256,
                                 const std::vector<std::string>& allowed_capabilities);

    const NativePluginInfo& info() const { return plugin_.info(); }
    const json& manifest() const { return plugin_.resources().manifest; }
    json discovery() const;
    ContextArtifact required_skill() const;

    /** Register the stable outer type before the parent registry is frozen. */
    void register_loader(graph::GraphRegistry& registry, Execute execute) const;

    /** Private registry with a single pinned WASM action handler. The caller
     * supplies a run-scoped WasmArtifactArena via RunResources::artifact_arena.
     * Only action (integer tool index) and arguments (object) cross into WASM.
     */
    std::shared_ptr<graph::GraphRegistry> child_registry(json host_context,
                                                        WasmResourceLimits limits = {}) const;
private:
    explicit CustomNodeLoader(NativePlugin plugin) : plugin_(std::move(plugin)) {}
    NativePlugin plugin_;
};

}  // namespace neograph::program
