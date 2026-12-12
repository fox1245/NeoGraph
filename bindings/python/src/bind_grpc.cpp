// Schema-driven gRPC client bindings (neograph_engine.grpc), backed by
// neograph::grpc_client (SchemaProvider::grpc, zero libgrpc++ / libprotobuf).

#ifdef NEOGRAPH_PYBIND_HAS_GRPC_CLIENT

#include "json_bridge.h"

#include <neograph/graph/cancel.h>
#include <neograph/graph/types.h>
#include <neograph/grpc/client_options.h>
#include <neograph/grpc/graph_client.h>
#include <neograph/grpc/grpc_checkpoint.h>
#include <neograph/grpc/grpc_tool.h>
#include <neograph/grpc/tool_service.h>
#include <neograph/tool_execution.h>

#include <asio/error.hpp>
#include <asio/system_error.hpp>

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace py = pybind11;

namespace neograph::pybind {
namespace {

std::vector<neograph::grpc::GrpcHeader> coerce_headers(
    const std::vector<std::pair<std::string, std::string>>& pairs) {
    std::vector<neograph::grpc::GrpcHeader> out;
    out.reserve(pairs.size());
    for (const auto& [k, v] : pairs) {
        out.push_back(neograph::grpc::GrpcHeader{k, v});
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> headers_to_pairs(
    const std::vector<neograph::grpc::GrpcHeader>& headers) {
    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(headers.size());
    for (const auto& h : headers) {
        out.emplace_back(h.name, h.value);
    }
    return out;
}

std::optional<std::chrono::milliseconds> optional_ms(std::optional<std::int64_t> ms) {
    if (!ms) return std::nullopt;
    return std::chrono::milliseconds(*ms);
}

std::optional<std::int64_t> to_optional_ms_count(
    const std::optional<std::chrono::milliseconds>& duration) {
    if (!duration) return std::nullopt;
    return static_cast<std::int64_t>(duration->count());
}

void validate_positive_ms(std::int64_t ms, const char* name) {
    if (ms <= 0) {
        throw py::value_error(std::string(name) + " must be positive");
    }
}

void validate_optional_nonnegative_ms(std::optional<std::int64_t> ms, const char* name) {
    if (ms && *ms < 0) {
        throw py::value_error(std::string(name) + " must be non-negative");
    }
}

template <typename T, typename... Args>
std::shared_ptr<T> make_gil_safe_shared(Args&&... args) {
    T* raw = nullptr;
    {
        py::gil_scoped_release release;
        raw = new T(std::forward<Args>(args)...);
    }
    return std::shared_ptr<T>(raw, [](T* ptr) {
        if (!ptr) return;
        if (Py_IsInitialized() && PyGILState_Check()) {
            py::gil_scoped_release release;
            delete ptr;
        } else {
            delete ptr;
        }
    });
}

template <typename Fn>
decltype(auto) call_grpc_releasing_gil(Fn&& fn) {
    try {
        py::gil_scoped_release release;
        return std::forward<Fn>(fn)();
    } catch (const asio::system_error& err) {
        if (err.code() == asio::error::timed_out) {
            PyErr_SetString(PyExc_TimeoutError, err.what());
            throw py::error_already_set();
        }
        throw;
    }
}

}  // namespace

void init_grpc(py::module_& m) {
    auto grpc_mod = m.def_submodule(
        "grpc",
        "Dependency-free schema-driven gRPC client (SchemaProvider::grpc): "
        "GrpcGraphClient, GrpcRemoteTool, GrpcTool, and GrpcCheckpointStore.");

    py::register_exception<neograph::graph::CheckpointWriteFenceError>(
        grpc_mod, "CheckpointWriteFenceError", PyExc_RuntimeError);
    py::register_exception<neograph::ToolRequestRejected>(
        grpc_mod, "ToolRequestRejected", PyExc_RuntimeError);
    py::register_exception<neograph::graph::RemoteControlFailure>(
        grpc_mod, "RemoteControlFailure", PyExc_RuntimeError);
    py::register_exception<neograph::graph::CancelledException>(
        grpc_mod, "CancelledException", PyExc_RuntimeError);

    grpc_mod.def("normalize_target",
                 [](const std::string& target) {
                     return neograph::grpc::normalize_grpc_target(target);
                 },
                 py::arg("target"),
                 "Normalize a gRPC target authority or URL into a validated SchemaProvider origin URL.");

    py::enum_<neograph::grpc::GrpcWireMode>(grpc_mod, "GrpcWireMode",
        "Wire framing mode for SchemaProvider::grpc transport.")
        .value("NativeGrpc", neograph::grpc::GrpcWireMode::NativeGrpc)
        .value("GrpcWeb", neograph::grpc::GrpcWireMode::GrpcWeb);

    py::class_<neograph::grpc::GrpcClientOptions>(grpc_mod, "GrpcClientOptions",
        "Client transport, TLS, framing, and timeout configuration for gRPC clients.")
        .def(py::init([](std::string target,
                         neograph::grpc::GrpcWireMode wire_mode,
                         std::string ca_file,
                         bool allow_cleartext_h2_loopback,
                         std::int64_t default_timeout_ms,
                         std::vector<std::pair<std::string, std::string>> default_metadata,
                         std::size_t max_frame_bytes,
                         std::size_t max_message_bytes,
                         std::size_t max_stream_bytes,
                         std::optional<std::int64_t> connect_timeout_ms,
                         std::optional<std::int64_t> first_byte_timeout_ms,
                         std::optional<std::int64_t> idle_timeout_ms) {
                 validate_positive_ms(default_timeout_ms, "default_timeout_ms");
                 validate_optional_nonnegative_ms(connect_timeout_ms, "connect_timeout_ms");
                 validate_optional_nonnegative_ms(first_byte_timeout_ms, "first_byte_timeout_ms");
                 validate_optional_nonnegative_ms(idle_timeout_ms, "idle_timeout_ms");
                 neograph::grpc::GrpcClientOptions opts;
                 opts.target = std::move(target);
                 opts.wire_mode = wire_mode;
                 opts.ca_file = std::move(ca_file);
                 opts.allow_cleartext_h2_loopback = allow_cleartext_h2_loopback;
                 opts.default_timeout = std::chrono::milliseconds(default_timeout_ms);
                 opts.connect_timeout = optional_ms(connect_timeout_ms);
                 opts.first_byte_timeout = optional_ms(first_byte_timeout_ms);
                 opts.idle_timeout = optional_ms(idle_timeout_ms);
                 opts.default_metadata = coerce_headers(default_metadata);
                 opts.max_frame_bytes = max_frame_bytes;
                 opts.max_message_bytes = max_message_bytes;
                 opts.max_stream_bytes = max_stream_bytes;
                 return opts;
             }),
             py::arg("target") = "",
             py::arg("wire_mode") = neograph::grpc::GrpcWireMode::NativeGrpc,
             py::arg("ca_file") = "",
             py::arg("allow_cleartext_h2_loopback") = true,
             py::arg("default_timeout_ms") = 30000,
             py::arg("default_metadata") = std::vector<std::pair<std::string, std::string>>{},
             py::arg("max_frame_bytes") = 4u * 1024u * 1024u,
             py::arg("max_message_bytes") = 4u * 1024u * 1024u,
             py::arg("max_stream_bytes") = 64u * 1024u * 1024u,
             py::arg("connect_timeout_ms") = std::nullopt,
             py::arg("first_byte_timeout_ms") = std::nullopt,
             py::arg("idle_timeout_ms") = std::nullopt)
        .def_readwrite("target", &neograph::grpc::GrpcClientOptions::target)
        .def_readwrite("wire_mode", &neograph::grpc::GrpcClientOptions::wire_mode)
        .def_readwrite("ca_file", &neograph::grpc::GrpcClientOptions::ca_file)
        .def_readwrite("allow_cleartext_h2_loopback",
                       &neograph::grpc::GrpcClientOptions::allow_cleartext_h2_loopback)
        .def_property(
            "default_timeout_ms",
            [](const neograph::grpc::GrpcClientOptions& self) {
                return static_cast<std::int64_t>(self.default_timeout.count());
            },
            [](neograph::grpc::GrpcClientOptions& self, std::int64_t ms) {
                validate_positive_ms(ms, "default_timeout_ms");
                self.default_timeout = std::chrono::milliseconds(ms);
            })
        .def_property(
            "connect_timeout_ms",
            [](const neograph::grpc::GrpcClientOptions& self) {
                return to_optional_ms_count(self.connect_timeout);
            },
            [](neograph::grpc::GrpcClientOptions& self, std::optional<std::int64_t> ms) {
                validate_optional_nonnegative_ms(ms, "connect_timeout_ms");
                self.connect_timeout = optional_ms(ms);
            })
        .def_property(
            "first_byte_timeout_ms",
            [](const neograph::grpc::GrpcClientOptions& self) {
                return to_optional_ms_count(self.first_byte_timeout);
            },
            [](neograph::grpc::GrpcClientOptions& self, std::optional<std::int64_t> ms) {
                validate_optional_nonnegative_ms(ms, "first_byte_timeout_ms");
                self.first_byte_timeout = optional_ms(ms);
            })
        .def_property(
            "idle_timeout_ms",
            [](const neograph::grpc::GrpcClientOptions& self) {
                return to_optional_ms_count(self.idle_timeout);
            },
            [](neograph::grpc::GrpcClientOptions& self, std::optional<std::int64_t> ms) {
                validate_optional_nonnegative_ms(ms, "idle_timeout_ms");
                self.idle_timeout = optional_ms(ms);
            })
        .def_property(
            "default_metadata",
            [](const neograph::grpc::GrpcClientOptions& self) {
                return headers_to_pairs(self.default_metadata);
            },
            [](neograph::grpc::GrpcClientOptions& self,
               const std::vector<std::pair<std::string, std::string>>& pairs) {
                self.default_metadata = coerce_headers(pairs);
            })
        .def_readwrite("max_frame_bytes", &neograph::grpc::GrpcClientOptions::max_frame_bytes)
        .def_readwrite("max_message_bytes", &neograph::grpc::GrpcClientOptions::max_message_bytes)
        .def_readwrite("max_stream_bytes", &neograph::grpc::GrpcClientOptions::max_stream_bytes);

    py::class_<neograph::grpc::GrpcHealthResult>(grpc_mod, "GrpcHealthResult")
        .def(py::init<>())
        .def_readonly("ok", &neograph::grpc::GrpcHealthResult::ok)
        .def_property_readonly("version", [](const neograph::grpc::GrpcHealthResult& r) {
            return utf8_to_py(r.version);
        })
        .def_readonly("has_default_graph", &neograph::grpc::GrpcHealthResult::has_default_graph);

    py::class_<neograph::grpc::GrpcRunGraphRequest>(grpc_mod, "GrpcRunGraphRequest")
        .def(py::init([](std::string graph_def_json,
                         std::string thread_id,
                         std::string input_json,
                         std::uint32_t max_steps,
                         std::uint32_t stream_mode,
                         bool resume_if_exists) {
                 neograph::grpc::GrpcRunGraphRequest req;
                 req.graph_def_json = std::move(graph_def_json);
                 req.thread_id = std::move(thread_id);
                 req.input_json = std::move(input_json);
                 req.max_steps = max_steps;
                 req.stream_mode = stream_mode;
                 req.resume_if_exists = resume_if_exists;
                 return req;
             }),
             py::arg("graph_def_json") = "",
             py::arg("thread_id") = "",
             py::arg("input_json") = "",
             py::arg("max_steps") = 0,
             py::arg("stream_mode") = 0,
             py::arg("resume_if_exists") = false)
        .def_readwrite("graph_def_json", &neograph::grpc::GrpcRunGraphRequest::graph_def_json)
        .def_readwrite("thread_id", &neograph::grpc::GrpcRunGraphRequest::thread_id)
        .def_readwrite("input_json", &neograph::grpc::GrpcRunGraphRequest::input_json)
        .def_readwrite("max_steps", &neograph::grpc::GrpcRunGraphRequest::max_steps)
        .def_readwrite("stream_mode", &neograph::grpc::GrpcRunGraphRequest::stream_mode)
        .def_readwrite("resume_if_exists",
                       &neograph::grpc::GrpcRunGraphRequest::resume_if_exists);

    py::class_<neograph::grpc::GrpcRunGraphResponse>(grpc_mod, "GrpcRunGraphResponse")
        .def(py::init<>())
        .def_property_readonly("output_json", [](const neograph::grpc::GrpcRunGraphResponse& r) {
            return utf8_to_py(r.output_json);
        })
        .def_readonly("interrupted", &neograph::grpc::GrpcRunGraphResponse::interrupted)
        .def_property_readonly("interrupt_node", [](const neograph::grpc::GrpcRunGraphResponse& r) {
            return utf8_to_py(r.interrupt_node);
        })
        .def_property_readonly(
            "interrupt_value_json", [](const neograph::grpc::GrpcRunGraphResponse& r) {
                return utf8_to_py(r.interrupt_value_json);
            })
        .def_property_readonly("checkpoint_id", [](const neograph::grpc::GrpcRunGraphResponse& r) {
            return utf8_to_py(r.checkpoint_id);
        })
        .def_readonly("execution_trace", &neograph::grpc::GrpcRunGraphResponse::execution_trace)
        .def_property_readonly("error", [](const neograph::grpc::GrpcRunGraphResponse& r) {
            return utf8_to_py(r.error);
        })
        .def_readonly("max_steps_exhausted",
                      &neograph::grpc::GrpcRunGraphResponse::max_steps_exhausted);

    py::class_<neograph::grpc::GrpcGraphEvent>(grpc_mod, "GrpcGraphEvent")
        .def(py::init<>())
        .def_property_readonly("kind", [](const neograph::grpc::GrpcGraphEvent& e) {
            return utf8_to_py(e.kind);
        })
        .def_readonly("kind_number", &neograph::grpc::GrpcGraphEvent::kind_number)
        .def_property_readonly("node", [](const neograph::grpc::GrpcGraphEvent& e) {
            return utf8_to_py(e.node);
        })
        .def_property_readonly("payload_json", [](const neograph::grpc::GrpcGraphEvent& e) {
            return utf8_to_py(e.payload_json);
        });

    py::class_<neograph::grpc::GrpcGraphClient,
               std::shared_ptr<neograph::grpc::GrpcGraphClient>>(
        grpc_mod, "GrpcGraphClient",
        "Schema-driven gRPC client for /neograph.v1.GraphService.")
        .def(py::init([](const std::string& target) {
                 return make_gil_safe_shared<neograph::grpc::GrpcGraphClient>(target);
             }),
             py::arg("target"))
        .def(py::init([](neograph::grpc::GrpcClientOptions options) {
                 return make_gil_safe_shared<neograph::grpc::GrpcGraphClient>(
                     std::move(options));
             }),
             py::arg("options"))
        .def("set_rpc_timeout_ms",
             [](neograph::grpc::GrpcGraphClient& self, std::int64_t timeout_ms) {
                 self.set_rpc_timeout(std::chrono::milliseconds(timeout_ms));
             },
             py::arg("timeout_ms"))
        .def("health",
             [](neograph::grpc::GrpcGraphClient& self, std::optional<std::int64_t> timeout_ms) {
                 return call_grpc_releasing_gil([&] {
                     return self.health(optional_ms(timeout_ms));
                 });
             },
             py::arg("timeout_ms") = std::nullopt)
        .def("run_graph",
             [](neograph::grpc::GrpcGraphClient& self,
                const neograph::grpc::GrpcRunGraphRequest& request,
                std::optional<std::int64_t> timeout_ms) {
                 return call_grpc_releasing_gil([&] {
                     return self.run_graph(request, optional_ms(timeout_ms));
                 });
             },
             py::arg("request"), py::arg("timeout_ms") = std::nullopt)
        .def("run_graph_stream_collect",
             [](neograph::grpc::GrpcGraphClient& self,
                const neograph::grpc::GrpcRunGraphRequest& request,
                std::optional<std::int64_t> timeout_ms) {
                 return call_grpc_releasing_gil([&] {
                     return self.run_graph_stream_collect(request, optional_ms(timeout_ms));
                 });
             },
             py::arg("request"), py::arg("timeout_ms") = std::nullopt)
        .def("run_graph_stream",
             [](neograph::grpc::GrpcGraphClient& self,
                const neograph::grpc::GrpcRunGraphRequest& request,
                py::object on_event,
                std::optional<std::int64_t> timeout_ms) {
                 if (on_event.is_none() || !PyCallable_Check(on_event.ptr())) {
                     throw py::type_error("on_event must be callable");
                 }
                 std::exception_ptr captured_py_error;
                 call_grpc_releasing_gil([&] {
                     self.run_graph_stream(
                         request,
                         [&](const neograph::grpc::GrpcGraphEvent& ev) -> bool {
                             py::gil_scoped_acquire gil;
                             try {
                                 py::object res = on_event(ev);
                                 return res.is_none() ? true : res.cast<bool>();
                             } catch (py::error_already_set&) {
                                 captured_py_error = std::current_exception();
                                 return false;
                             }
                         },
                         optional_ms(timeout_ms));
                 });
                 if (captured_py_error) {
                     std::rethrow_exception(captured_py_error);
                 }
             },
             py::arg("request"), py::arg("on_event"), py::arg("timeout_ms") = std::nullopt);

    py::class_<neograph::grpc::GrpcRemoteTool, neograph::Tool,
               std::shared_ptr<neograph::grpc::GrpcRemoteTool>>(
        grpc_mod, "GrpcRemoteTool",
        "Native C++ AsyncTool calling /neograph.v1.ToolService/CallTool.")
        .def(py::init([](const std::string& target,
                         std::string name,
                         std::string description,
                         py::object parameters) {
                 json params = parameters.is_none() ? json::object() : py_to_json(parameters);
                 return make_gil_safe_shared<neograph::grpc::GrpcRemoteTool>(
                     target, std::move(name), std::move(description), std::move(params));
             }),
             py::arg("target"), py::arg("name"),
             py::arg("description") = "", py::arg("parameters") = py::none())
        .def(py::init([](neograph::grpc::GrpcClientOptions options,
                         std::string name,
                         std::string description,
                         py::object parameters) {
                 json params = parameters.is_none() ? json::object() : py_to_json(parameters);
                 return make_gil_safe_shared<neograph::grpc::GrpcRemoteTool>(
                     std::move(options), std::move(name), std::move(description),
                     std::move(params));
             }),
             py::arg("options"), py::arg("name"),
             py::arg("description") = "", py::arg("parameters") = py::none())
        .def("get_name", &neograph::grpc::GrpcRemoteTool::get_name)
        .def("get_definition", &neograph::grpc::GrpcRemoteTool::get_definition)
        .def("set_call_timeout_ms",
             [](neograph::grpc::GrpcRemoteTool& self, std::int64_t timeout_ms) {
                 self.set_call_timeout(std::chrono::milliseconds(timeout_ms));
             },
             py::arg("timeout_ms"))
        .def("execute",
             [](neograph::grpc::GrpcRemoteTool& self, py::object arguments) {
                 json args = arguments.is_none() ? json::object() : py_to_json(arguments);
                 std::string out = call_grpc_releasing_gil([&] {
                     return self.execute(args);
                 });
                 return utf8_to_py(out);
             },
             py::arg("arguments") = py::none());

    py::class_<neograph::grpc::GrpcToolJsonOptions>(grpc_mod, "GrpcToolJsonOptions")
        .def(py::init<>())
        .def_readwrite("int64_as_string",
                       &neograph::grpc::GrpcToolJsonOptions::int64_as_string)
        .def_readwrite("emit_defaults",
                       &neograph::grpc::GrpcToolJsonOptions::emit_defaults)
        .def_readwrite("use_proto_names",
                       &neograph::grpc::GrpcToolJsonOptions::use_proto_names)
        .def_readwrite("enums_as_strings",
                       &neograph::grpc::GrpcToolJsonOptions::enums_as_strings)
        .def_readwrite("max_json_bytes",
                       &neograph::grpc::GrpcToolJsonOptions::max_json_bytes);

    py::class_<neograph::grpc::GrpcToolConfig>(grpc_mod, "GrpcToolConfig",
        "Configuration for a generic external-bundle unary gRPC tool.")
        .def(py::init([](neograph::grpc::GrpcClientOptions client,
                         std::string method_path,
                         std::string name,
                         std::string description,
                         std::string schema_bundle_json,
                         std::string schema_bundle_path,
                         std::string expected_sha256_hex,
                         py::object parameters) {
                 neograph::grpc::GrpcToolConfig cfg;
                 cfg.client = std::move(client);
                 cfg.method_path = std::move(method_path);
                 cfg.name = std::move(name);
                 cfg.description = std::move(description);
                 cfg.schema_bundle_json = std::move(schema_bundle_json);
                 cfg.schema_bundle_path = std::move(schema_bundle_path);
                 cfg.expected_sha256_hex = std::move(expected_sha256_hex);
                 if (!parameters.is_none()) {
                     cfg.parameters = py_to_json(parameters);
                 }
                 return cfg;
             }),
             py::arg("client") = neograph::grpc::GrpcClientOptions{},
             py::arg("method_path") = "",
             py::arg("name") = "",
             py::arg("description") = "",
             py::arg("schema_bundle_json") = "",
             py::arg("schema_bundle_path") = "",
             py::arg("expected_sha256_hex") = "",
             py::arg("parameters") = py::none())
        .def_readwrite("client", &neograph::grpc::GrpcToolConfig::client)
        .def_readwrite("schema_bundle_json",
                       &neograph::grpc::GrpcToolConfig::schema_bundle_json)
        .def_readwrite("schema_bundle_path",
                       &neograph::grpc::GrpcToolConfig::schema_bundle_path)
        .def_readwrite("expected_sha256_hex",
                       &neograph::grpc::GrpcToolConfig::expected_sha256_hex)
        .def_readwrite("method_path", &neograph::grpc::GrpcToolConfig::method_path)
        .def_readwrite("name", &neograph::grpc::GrpcToolConfig::name)
        .def_readwrite("description", &neograph::grpc::GrpcToolConfig::description)
        .def_property(
            "parameters",
            [](const neograph::grpc::GrpcToolConfig& c) { return json_to_py(c.parameters); },
            [](neograph::grpc::GrpcToolConfig& c, py::object val) {
                c.parameters = val.is_none() ? json{} : py_to_json(val);
            })
        .def_readwrite("json_options", &neograph::grpc::GrpcToolConfig::json_options);

    py::class_<neograph::grpc::GrpcTool, neograph::Tool,
               std::shared_ptr<neograph::grpc::GrpcTool>>(
        grpc_mod, "GrpcTool",
        "Generic schema-driven Unary gRPC tool parameterized by any GrpcSchemaBundle.")
        .def(py::init([](neograph::grpc::GrpcToolConfig config) {
                 return make_gil_safe_shared<neograph::grpc::GrpcTool>(std::move(config));
             }),
             py::arg("config"))
        .def("get_name", &neograph::grpc::GrpcTool::get_name)
        .def("get_definition", &neograph::grpc::GrpcTool::get_definition)
        .def_property_readonly("bundle_sha256",
                               &neograph::grpc::GrpcTool::bundle_sha256)
        .def_property_readonly("method_path",
                               &neograph::grpc::GrpcTool::method_path)
        .def("set_call_timeout_ms",
             [](neograph::grpc::GrpcTool& self, std::int64_t timeout_ms) {
                 self.set_call_timeout(std::chrono::milliseconds(timeout_ms));
             },
             py::arg("timeout_ms"))
        .def("execute",
             [](neograph::grpc::GrpcTool& self, py::object arguments) {
                 json args = arguments.is_none() ? json::object() : py_to_json(arguments);
                 std::string out = call_grpc_releasing_gil([&] {
                     return self.execute(args);
                 });
                 return utf8_to_py(out);
             },
             py::arg("arguments") = py::none());

    py::class_<neograph::grpc::GrpcCheckpointStore,
               neograph::graph::CheckpointStore,
               std::shared_ptr<neograph::grpc::GrpcCheckpointStore>>(
        grpc_mod, "GrpcCheckpointStore",
        "Remote CheckpointStore backed by SchemaProvider::grpc.")
        .def(py::init([](const std::string& target) {
                 return make_gil_safe_shared<neograph::grpc::GrpcCheckpointStore>(target);
             }),
             py::arg("target"))
        .def(py::init([](neograph::grpc::GrpcClientOptions options) {
                 return make_gil_safe_shared<neograph::grpc::GrpcCheckpointStore>(
                     std::move(options));
             }),
             py::arg("options"))
        .def("set_rpc_timeout_ms",
             [](neograph::grpc::GrpcCheckpointStore& self, std::int64_t timeout_ms) {
                 self.set_rpc_timeout(std::chrono::milliseconds(timeout_ms));
             },
             py::arg("timeout_ms"))
        .def("supports_write_fence",
             [](neograph::grpc::GrpcCheckpointStore& self) {
                 return call_grpc_releasing_gil([&] {
                     return self.supports_write_fence();
                 });
             })
        .def("raise_fence",
             [](neograph::grpc::GrpcCheckpointStore& self,
                const std::string& owner_scope,
                const std::string& run_id,
                std::uint64_t min_fence) {
                 return call_grpc_releasing_gil([&] {
                     return self.raise_fence(owner_scope, run_id, min_fence);
                 });
             },
             py::arg("owner_scope"), py::arg("run_id"), py::arg("min_fence"))
        .def("load_fence",
             [](neograph::grpc::GrpcCheckpointStore& self,
                const std::string& owner_scope,
                const std::string& run_id) {
                 return call_grpc_releasing_gil([&] {
                     return self.load_fence(owner_scope, run_id);
                 });
             },
             py::arg("owner_scope"), py::arg("run_id"))
        .def("save",
             [](neograph::grpc::GrpcCheckpointStore& self,
                const neograph::graph::Checkpoint& checkpoint) {
                 call_grpc_releasing_gil([&] { self.save(checkpoint); });
             },
             py::arg("checkpoint"))
        .def("load_latest",
             [](neograph::grpc::GrpcCheckpointStore& self, const std::string& thread_id) {
                 return call_grpc_releasing_gil([&] { return self.load_latest(thread_id); });
             },
             py::arg("thread_id"))
        .def("load_by_id",
             [](neograph::grpc::GrpcCheckpointStore& self, const std::string& checkpoint_id) {
                 return call_grpc_releasing_gil([&] { return self.load_by_id(checkpoint_id); });
             },
             py::arg("checkpoint_id"))
        .def("list",
             [](neograph::grpc::GrpcCheckpointStore& self,
                const std::string& thread_id,
                int limit) {
                 return call_grpc_releasing_gil([&] { return self.list(thread_id, limit); });
             },
             py::arg("thread_id"), py::arg("limit") = 100)
        .def("delete_thread",
             [](neograph::grpc::GrpcCheckpointStore& self, const std::string& thread_id) {
                 call_grpc_releasing_gil([&] { self.delete_thread(thread_id); });
             },
             py::arg("thread_id"))
        .def("requires_managed_budget",
             [](neograph::grpc::GrpcCheckpointStore& self, const std::string& thread_id) {
                 return call_grpc_releasing_gil([&] {
                     return self.requires_managed_budget(thread_id);
                 });
             },
             py::arg("thread_id"))
        .def("put_writes",
             [](neograph::grpc::GrpcCheckpointStore& self,
                const std::string& thread_id,
                const std::string& parent_checkpoint_id,
                const neograph::graph::PendingWrite& write) {
                 call_grpc_releasing_gil([&] {
                     self.put_writes(thread_id, parent_checkpoint_id, write);
                 });
             },
             py::arg("thread_id"), py::arg("parent_checkpoint_id"), py::arg("write"))
        .def("get_writes",
             [](neograph::grpc::GrpcCheckpointStore& self,
                const std::string& thread_id,
                const std::string& parent_checkpoint_id) {
                 return call_grpc_releasing_gil([&] {
                     return self.get_writes(thread_id, parent_checkpoint_id);
                 });
             },
             py::arg("thread_id"), py::arg("parent_checkpoint_id"))
        .def("clear_writes",
             [](neograph::grpc::GrpcCheckpointStore& self,
                const std::string& thread_id,
                const std::string& parent_checkpoint_id) {
                 call_grpc_releasing_gil([&] {
                     self.clear_writes(thread_id, parent_checkpoint_id);
                 });
             },
             py::arg("thread_id"), py::arg("parent_checkpoint_id"));
}

}  // namespace neograph::pybind

#endif  // NEOGRAPH_PYBIND_HAS_GRPC_CLIENT
