// Dynamic native plugin bindings (`neograph::NativePlugin`, `load_native_plugin`).

#include "interpreter_exit.h"
#include "json_bridge.h"

#include <neograph/plugin.h>

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace py = pybind11;

namespace neograph::pybind {
namespace {

template <typename T>
void delete_releasing_gil(T* obj) noexcept {
    if (!obj) return;
    if (may_enter_interpreter() && PyGILState_Check()) {
        py::gil_scoped_release release;
        delete obj;
        return;
    }
    delete obj;
}

template <typename T, typename... Args>
std::shared_ptr<T> make_gil_releasing_shared(Args&&... args) {
    return std::shared_ptr<T>(new T(std::forward<Args>(args)...), &delete_releasing_gil<T>);
}

std::shared_ptr<NativePluginTool> wrap_gil_releasing_tool(
    std::shared_ptr<NativePluginTool> inner) {
    if (!inner) return {};
    NativePluginTool* raw = inner.get();
    return std::shared_ptr<NativePluginTool>(
        raw,
        [inner = std::move(inner)](NativePluginTool*) mutable noexcept {
            if (may_enter_interpreter() && PyGILState_Check()) {
                py::gil_scoped_release release;
                inner.reset();
                return;
            }
            inner.reset();
        });
}

std::size_t checked_positive_bytes(std::int64_t value, const char* field) {
    if (value <= 0) {
        throw py::value_error(std::string(field) + " must be > 0");
    }
    return static_cast<std::size_t>(value);
}

std::filesystem::path coerce_filesystem_path(py::handle path_obj) {
    if (path_obj.is_none()) {
        throw py::value_error("path must not be None");
    }
    py::module_ os = py::module_::import("os");
    py::str     decoded(os.attr("fsdecode")(path_obj));
    std::string utf8 = decoded.cast<std::string>();
    if (utf8.empty() || utf8.find('\0') != std::string::npos) {
        throw py::value_error("path must be non-empty and must not contain NUL bytes");
    }
#if defined(_WIN32)
    return std::filesystem::path(
        std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
#else
    return std::filesystem::path(std::move(utf8));
#endif
}

NativePluginOptions build_plugin_options(std::string  expected_sha256,
                                         bool         require_sha256,
                                         std::string  entry_symbol,
                                         std::int64_t max_input_bytes,
                                         std::int64_t max_output_bytes,
                                         bool         unload_on_destroy) {
    NativePluginOptions opts;
    opts.expected_sha256   = std::move(expected_sha256);
    opts.require_sha256    = require_sha256;
    opts.entry_symbol      = std::move(entry_symbol);
    opts.max_input_bytes   = checked_positive_bytes(max_input_bytes, "max_input_bytes");
    opts.max_output_bytes  = checked_positive_bytes(max_output_bytes, "max_output_bytes");
    opts.unload_on_destroy = unload_on_destroy;
    if (opts.entry_symbol.empty() || opts.entry_symbol.find('\0') != std::string::npos) {
        throw py::value_error("entry_symbol must be non-empty");
    }
    return opts;
}

}  // namespace

void init_plugin(py::module_& m) {
    py::register_exception<NativePluginUnavailable>(m, "NativePluginUnavailable",
                                                    PyExc_RuntimeError);

    m.attr("NATIVE_PLUGINS_AVAILABLE")   = py::bool_(NATIVE_PLUGINS_AVAILABLE);
    m.attr("NATIVE_PLUGIN_ABI_VERSION")  = py::int_(NEOGRAPH_PLUGIN_ABI_V1);
    m.attr("NATIVE_PLUGIN_ENTRY_SYMBOL") = py::str(NEOGRAPH_PLUGIN_ENTRY_SYMBOL);

    py::class_<NativePluginOptions>(m, "NativePluginOptions",
        "Options controlling native shared-library plugin verification and limits.")
        .def(py::init([](std::string  expected_sha256,
                         bool         require_sha256,
                         std::string  entry_symbol,
                         std::int64_t max_input_bytes,
                         std::int64_t max_output_bytes,
                         bool         unload_on_destroy) {
                 return build_plugin_options(std::move(expected_sha256), require_sha256,
                                             std::move(entry_symbol), max_input_bytes,
                                             max_output_bytes, unload_on_destroy);
             }),
             py::arg("expected_sha256")   = "",
             py::arg("require_sha256")    = false,
             py::arg("entry_symbol")      = NEOGRAPH_PLUGIN_ENTRY_SYMBOL,
             py::arg("max_input_bytes")   = static_cast<std::int64_t>(16u * 1024u * 1024u),
             py::arg("max_output_bytes")  = static_cast<std::int64_t>(16u * 1024u * 1024u),
             py::arg("unload_on_destroy") = true)
        .def_readwrite("expected_sha256", &NativePluginOptions::expected_sha256)
        .def_readwrite("require_sha256", &NativePluginOptions::require_sha256)
        .def_readwrite("entry_symbol", &NativePluginOptions::entry_symbol)
        .def_property(
            "max_input_bytes",
            [](const NativePluginOptions& o) { return o.max_input_bytes; },
            [](NativePluginOptions& o, std::int64_t v) {
                o.max_input_bytes = checked_positive_bytes(v, "max_input_bytes");
            })
        .def_property(
            "max_output_bytes",
            [](const NativePluginOptions& o) { return o.max_output_bytes; },
            [](NativePluginOptions& o, std::int64_t v) {
                o.max_output_bytes = checked_positive_bytes(v, "max_output_bytes");
            })
        .def_readwrite("unload_on_destroy", &NativePluginOptions::unload_on_destroy);

    py::class_<NativePluginNodeInfo>(m, "NativePluginNodeInfo",
        "Metadata for a custom node type exported by a NativePlugin.")
        .def_readonly("type_name", &NativePluginNodeInfo::type_name)
        .def_readonly("inline_execution", &NativePluginNodeInfo::inline_execution)
        .def_property_readonly(
            "config_schema",
            [](const NativePluginNodeInfo& n) { return json_to_py(n.config_schema); })
        .def_property_readonly(
            "effects",
            [](const NativePluginNodeInfo& n) { return json_to_py(n.effects); });

    py::class_<NativePluginToolInfo>(m, "NativePluginToolInfo",
        "Metadata for a callable tool exported by a NativePlugin.")
        .def_readonly("name", &NativePluginToolInfo::name)
        .def_readonly("description", &NativePluginToolInfo::description)
        .def_readonly("strict", &NativePluginToolInfo::strict)
        .def_property_readonly(
            "parameters_schema",
            [](const NativePluginToolInfo& t) { return json_to_py(t.parameters_schema); });

    py::class_<NativePluginInfo>(m, "NativePluginInfo",
        "Manifest and verified SHA-256 identity of a loaded NativePlugin.")
        .def_readonly("name", &NativePluginInfo::name)
        .def_readonly("version", &NativePluginInfo::version)
        .def_readonly("path", &NativePluginInfo::path)
        .def_readonly("sha256_hex", &NativePluginInfo::sha256_hex)
        .def_readonly("sha256_digest", &NativePluginInfo::sha256_digest)
        .def_readonly("abi_version", &NativePluginInfo::abi_version)
        .def_readonly("nodes", &NativePluginInfo::nodes)
        .def_readonly("tools", &NativePluginInfo::tools)
        .def_readonly("program_controls", &NativePluginInfo::program_controls);

    py::class_<NativePluginTool, neograph::Tool, std::shared_ptr<NativePluginTool>>(
        m, "NativePluginTool",
        "Cooperative Tool adapter backed by a dynamically loaded native plugin.")
        .def("get_name", &NativePluginTool::get_name)
        .def("get_definition", &NativePluginTool::get_definition)
        .def_property_readonly("plugin_sha256", &NativePluginTool::plugin_sha256)
        .def("execute",
             [](NativePluginTool& self, py::object arguments) {
                 json args = arguments.is_none() ? json::object() : py_to_json(arguments);
                 py::gil_scoped_release release;
                 return self.execute(args);
             },
             py::arg("arguments") = py::none());

    py::class_<NativePlugin, std::shared_ptr<NativePlugin>>(
        m, "NativePlugin",
        "Owning handle for a dynamically loaded C ABI v1 native plugin.")
        .def_static("load",
                    [](py::object path, py::object options) {
                        const auto fs_path = coerce_filesystem_path(path);
                        NativePluginOptions opts;
                        if (!options.is_none()) {
                            opts = options.cast<NativePluginOptions>();
                        }
                        py::gil_scoped_release release;
                        return make_gil_releasing_shared<NativePlugin>(
                            NativePlugin::load(fs_path, std::move(opts)));
                    },
                    py::arg("path"),
                    py::arg("options") = py::none())
        .def_property_readonly("valid", &NativePlugin::valid)
        .def_property_readonly(
            "info", &NativePlugin::info, py::return_value_policy::copy)
        .def_property_readonly("sha256_hex", &NativePlugin::sha256_hex)
        .def_property_readonly("sha256_digest", &NativePlugin::sha256_digest)
        .def_property_readonly("node_types",
                               [](const NativePlugin& self) {
                                   std::vector<std::string> out;
                                   for (const auto& n : self.info().nodes) out.push_back(n.type_name);
                                   return out;
                               })
        .def_property_readonly("tool_names",
                               [](const NativePlugin& self) {
                                   std::vector<std::string> out;
                                   for (const auto& t : self.info().tools) out.push_back(t.name);
                                   return out;
                               })
        .def_property_readonly("program_control_names",
                               [](const NativePlugin& self) {
                                   return self.info().program_controls;
                               })
        .def("register_nodes",
             [](const NativePlugin& self, graph::GraphRegistry& registry) {
                 py::gil_scoped_release release;
                 self.register_nodes(registry);
             },
             py::arg("registry"))
        .def("register_node",
             [](const NativePlugin& self, graph::GraphRegistry& registry,
                const std::string& type_name) {
                 py::gil_scoped_release release;
                 self.register_node(registry, type_name);
             },
             py::arg("registry"), py::arg("type_name"))
        .def("register_nodes_global",
             [](const NativePlugin& self) {
                 py::gil_scoped_release release;
                 self.register_nodes_global();
             })
        .def("register_node_global",
             [](const NativePlugin& self, const std::string& type_name) {
                 py::gil_scoped_release release;
                 self.register_node_global(type_name);
             },
             py::arg("type_name"))
        .def("tools",
             [](const NativePlugin& self) {
                 std::vector<std::shared_ptr<NativePluginTool>> out;
                 out.reserve(self.info().tools.size());
                 for (const auto& entry : self.info().tools) {
                     out.push_back(wrap_gil_releasing_tool(self.tool(entry.name)));
                 }
                 return out;
             })
        .def("tool",
             [](const NativePlugin& self, const std::string& name) {
                 return wrap_gil_releasing_tool(self.tool(name));
             },
             py::arg("name"));

    m.def("load_native_plugin",
          [](py::object   path,
             std::string  expected_sha256,
             bool         require_sha256,
             std::string  entry_symbol,
             std::int64_t max_input_bytes,
             std::int64_t max_output_bytes,
             bool         unload_on_destroy,
             py::object   options) {
              const auto fs_path = coerce_filesystem_path(path);
              NativePluginOptions opts =
                  options.is_none()
                      ? build_plugin_options(std::move(expected_sha256), require_sha256,
                                             std::move(entry_symbol), max_input_bytes,
                                             max_output_bytes, unload_on_destroy)
                      : options.cast<NativePluginOptions>();
              py::gil_scoped_release release;
              return make_gil_releasing_shared<NativePlugin>(
                  NativePlugin::load(fs_path, std::move(opts)));
          },
          py::arg("path"),
          py::kw_only(),
          py::arg("expected_sha256")   = "",
          py::arg("require_sha256")    = false,
          py::arg("entry_symbol")      = NEOGRAPH_PLUGIN_ENTRY_SYMBOL,
          py::arg("max_input_bytes")   = static_cast<std::int64_t>(16u * 1024u * 1024u),
          py::arg("max_output_bytes")  = static_cast<std::int64_t>(16u * 1024u * 1024u),
          py::arg("unload_on_destroy") = true,
          py::arg("options")           = py::none(),
          "Load a verified dynamic native plugin (.so / .dylib / .dll) exporting C ABI v1.");
}

}  // namespace neograph::pybind
