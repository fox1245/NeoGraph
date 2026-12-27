#include <neograph/program/custom_node_loader.h>
#include <neograph/program/native_plugin.h>

#include "registry_access.h"
#include "wasm_runtime.h"

#include <algorithm>
#include <set>

namespace neograph::program {
namespace {
class LoaderNode final : public graph::GraphNode {
public:
    LoaderNode(std::string name, CustomNodeLoader loader, CustomNodeLoader::Execute execute)
        : name_(std::move(name)), loader_(std::move(loader)), execute_(std::move(execute)) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput input) override {
        co_return co_await execute_(loader_, input);
    }
private:
    std::string name_;
    CustomNodeLoader loader_;
    CustomNodeLoader::Execute execute_;
};

std::string required_string(const json& obj, const char* key) {
    const auto value = obj.at(key).get<std::string>();
    if (value.empty() || value.find('\0') != std::string::npos)
        throw std::invalid_argument(std::string("Invalid plugin field: ") + key);
    return value;
}
}  // namespace

CustomNodeLoader CustomNodeLoader::open(const std::filesystem::path& path,
                                         std::string expected_sha256,
                                         const std::vector<std::string>& allowed_capabilities) {
    if (!wasm_nodes_runtime_available())
        throw std::runtime_error("Custom nodes require NEOGRAPH_BUILD_WASM_NODES=ON");
    NativePluginOptions opts;
    opts.require_sha256 = true;
    opts.expected_sha256 = std::move(expected_sha256);
    auto plugin = NativePlugin::load(path, opts);
    const auto& r = plugin.resources();
    const auto& m = r.manifest;
    if (m.at("schema_version") != 1 || required_string(m, "id") != plugin.info().name ||
        required_string(m, "version") != plugin.info().version ||
        r.skill_markdown.empty() || r.skill_markdown.size() > 65536 ||
        r.wasm_module.empty() || r.wasm_module.size() > WasmResourceLimits{}.max_module_bytes)
        throw std::invalid_argument("Invalid custom node identity, skill or module");
    required_string(m, "description");
    const auto cap = required_string(m, "capability");
    const auto& packs = plugin.info().wasm_host_packs;
    if (std::find(allowed_capabilities.begin(), allowed_capabilities.end(), cap) ==
        allowed_capabilities.end() || packs.size() != 1 || packs[0].capability_name != cap)
        throw std::invalid_argument("Custom node capability not granted or inconsistent");
    const auto& tools = m.at("tools");
    if (!tools.is_array() || tools.empty() || tools.size() > 128)
        throw std::invalid_argument("Expected 1..128 custom node tools");
    std::set<std::string> names;
    for (const auto& tool : tools) {
        if (!names.insert(required_string(tool, "name")).second)
            throw std::invalid_argument("Duplicate custom node tool");
        required_string(tool, "description");
    }
    return CustomNodeLoader(std::move(plugin));
}

json CustomNodeLoader::discovery() const {
    return json{{"id", info().name}, {"version", info().version},
                {"description", manifest().at("description")},
                {"capability", manifest().at("capability")}};
}

ContextArtifact CustomNodeLoader::required_skill() const {
    ContextArtifactData data;
    data.kind = ContextArtifactKind::RequiredSkill;
    data.producer_id = info().name;
    data.source_digest = plugin_.sha256_digest();
    data.media_type = "text/markdown";
    data.required = true;
    data.content = plugin_.resources().skill_markdown;
    return ContextArtifact::create(std::move(data));
}

void CustomNodeLoader::register_loader(graph::GraphRegistry& registry, Execute execute) const {
    if (!execute) throw std::invalid_argument("Custom node child executor is required");
    registry.register_type("core.custom_node_loader",
        [loader = *this, execute = std::move(execute)](
            const std::string& name, const json& config, const graph::NodeContext&) {
            if (config.value("plugin_slot", std::string{}) != "active")
                throw std::invalid_argument("Expected the host-bound active plugin slot");
            return std::make_unique<LoaderNode>(name, loader, execute);
        });
}

std::shared_ptr<graph::GraphRegistry> CustomNodeLoader::child_registry(
    json host_context, WasmResourceLimits limits) const {
    const auto& pack_name = info().wasm_host_packs.front().pack_name;
    auto pack = load_plugin_wasm_host_pack(plugin_, pack_name);
    auto identity = make_plugin_wasm_host_pack_manifest(plugin_, pack_name, info().version).identity;
    const auto cap = pack.capability_name();
    const auto digest = pack.implementation_digest();
    // A guest may select only a declared operation. Reattach trusted host
    // parameters here so no path or execution policy can come from the model.
    auto guarded = WasmHostCapabilityPack::create(pack_name, cap, digest,
        [pack, context = std::move(host_context), tools = manifest().at("tools")](
            std::string_view op, const json& input, WasmArtifactArena& arena,
            const graph::CancelToken* cancel, std::size_t max_bytes) {
            const auto& channels = input.at("channels");
            const auto& index = channels.at("action");
            const auto& args = channels.at("arguments");
            if (!args.is_object() || !index.is_number_integer() ||
                index.get<std::uint64_t>() >= tools.size() ||
                tools.at(index.get<std::size_t>()).at("name").get<std::string>() != op)
                throw std::invalid_argument("Undeclared plugin operation");
            return pack.invoke(op, json{{"arguments", args}, {"host", context}},
                               arena, cancel, max_bytes);
        });
    auto table = std::make_shared<detail::WasmHostPackTable>();
    table->by_capability.emplace(cap, detail::WasmHostPackBindingEntry{
        std::move(identity), std::move(guarded)});
    const auto& bytes = plugin_.resources().wasm_module;
    const json config{{"type", "core.wasm_node"}, {"wasm_base64", wasm_encode_base64(bytes)},
                      {"wasm_sha256", wasm_binary_sha256(bytes)},
                      {"host_capabilities", json::array({cap})},
                      {"reads", json::array({"action", "arguments"})},
                      {"writes", json::array({"observation"})}};
    auto reg = std::make_shared<graph::GraphRegistry>();
    reg->register_type("core.wasm_node",
        [config, limits, table](const std::string& name, const json& node, const graph::NodeContext&) {
            if (node.size() != 1 || !node.contains("type"))
                throw std::invalid_argument("The child WASM configuration is host-bound");
            WasmHostCallLimits host;
            host.max_host_calls_per_invocation = 1;
            return detail::create_wasm_graph_node(name, config, limits, host, table);
        });
    return reg;
}
}  // namespace neograph::program
