// Root pybind11 module — wires up the per-area bind_*() entry points.
//
// Each `init_*()` lives in its own TU so a build that only touched
// one binding source recompiles just that TU. Linker + pybind11 fold
// them all into a single `_neograph` shared object.

#include "interpreter_exit.h"
#include "opaque_types.h"

#include <pybind11/pybind11.h>
#include <pybind11/stl_bind.h>

#include <cstdio>
#include <exception>
#include <string>
#include <system_error>

namespace py = pybind11;

namespace neograph::pybind {
namespace {

std::string ascii_safe_exception_text(const char* text) {
    std::string out;
    if (!text) return out;
    for (const unsigned char byte : std::string(text)) {
        if (byte >= 0x20 && byte <= 0x7e) {
            out.push_back(static_cast<char>(byte));
            continue;
        }
        char escaped[5]{};
        std::snprintf(escaped, sizeof(escaped), "\\x%02x", byte);
        out.append(escaped);
    }
    return out;
}

void translate_system_error(std::exception_ptr error) {
    if (!error) return;
    try {
        std::rethrow_exception(error);
    } catch (const std::system_error& system_error) {
        const auto& code = system_error.code();
        std::string message = "system error [category=";
        message += ascii_safe_exception_text(code.category().name());
        message += ", code=" + std::to_string(code.value()) + "]: ";
        message += ascii_safe_exception_text(system_error.what());
        PyErr_SetString(PyExc_RuntimeError, message.c_str());
    }
}

} // namespace

void init_provider(py::module_& m);
void init_provider_endpoints(py::module_& m);
void init_openinference(py::module_& m);
void init_artifact(py::module_& m);
void init_state(py::module_& m);
void init_graph(py::module_& m);
void init_node(py::module_& m);
void init_plugin(py::module_& m);
void init_parity(py::module_& m);   // Store + validator (#97)
void init_runtime_context(py::module_& m);
void init_hooks(py::module_& m);
#ifdef NEOGRAPH_PYBIND_HAS_PROGRAM
void init_program(py::module_& m);
#endif
#ifdef NEOGRAPH_PYBIND_HAS_A2A
void init_a2a(py::module_& m);
#endif
#ifdef NEOGRAPH_PYBIND_HAS_MCP
void init_mcp(py::module_& m);
#endif
#ifdef NEOGRAPH_PYBIND_HAS_GRPC_CLIENT
void init_grpc(py::module_& m);
#endif

// Register bind_vector classes for the OPAQUE vector types. Must run
// BEFORE any other init_* so call sites that use these vectors can
// resolve the bound class. See opaque_types.h for the rationale.
//
// Lists convert into the owned vector classes, while mutation of a bound
// vector property updates its underlying C++ storage directly.
static void init_opaque_vectors(py::module_& m) {
    py::bind_vector<std::vector<neograph::ChatMessage>>(m, "ChatMessageList",
        "Live mutable vector of portable graph ChatMessage values.");
    py::implicitly_convertible<py::list, std::vector<neograph::ChatMessage>>();

    py::bind_vector<std::vector<neograph::ChatTool>>(m, "ChatToolList",
        "List of ChatTool. Same live-mutation semantics as ChatMessageList.");
    py::implicitly_convertible<py::list, std::vector<neograph::ChatTool>>();

    py::bind_vector<std::vector<neograph::ToolCall>>(m, "ToolCallList",
        "List of ToolCall. Same live-mutation semantics as ChatMessageList.");
    py::implicitly_convertible<py::list, std::vector<neograph::ToolCall>>();

    py::bind_vector<std::vector<neograph::graph::ChannelWrite>>(m, "ChannelWriteList",
        "List of ChannelWrite. Same live-mutation semantics as ChatMessageList.");
    py::implicitly_convertible<py::list, std::vector<neograph::graph::ChannelWrite>>();

    py::bind_vector<std::vector<neograph::graph::Send>>(m, "SendList",
        "List of Send. Same live-mutation semantics as ChatMessageList.");
    py::implicitly_convertible<py::list, std::vector<neograph::graph::Send>>();
}
} // namespace neograph::pybind

PYBIND11_MODULE(_neograph, m) {
    m.doc() =
        "NeoGraph C++ engine — Python bindings.\n"
        "\n"
        "This module is the C extension; the public Python surface is\n"
        "the `neograph_engine` package, which re-exports the symbols below.\n";

    // Version string is injected at compile time via NEOGRAPH_PY_VERSION
    // in bindings/python/CMakeLists.txt, which reads pyproject.toml's
    // [project].version. Single source of truth — the Python wrapper,
    // PyPI METADATA, and `import neograph_engine; ng.__version__` all
    // agree by construction. See bindings/python/CMakeLists.txt for the
    // cmake-side wiring.
#ifndef NEOGRAPH_PY_VERSION
    #define NEOGRAPH_PY_VERSION "0.0.0+unknown"
#endif
    m.attr("__version__") = NEOGRAPH_PY_VERSION;

    // Record the process the module is imported in, and register the handler
    // that tells a child made by fork from it, before any thread of the binding
    // exists (interpreter_exit.h). A platform that cannot register it fails the
    // import.
    neograph::pybind::note_import_process();

    // Windows system_error::what() follows the active ANSI code page, not
    // UTF-8. Passing it to pybind11's default translator can replace the real
    // socket failure with UnicodeDecodeError. Preserve the error code and
    // escape non-ASCII bytes into an always-valid diagnostic string.
    py::register_exception_translator(
        &neograph::pybind::translate_system_error);

    neograph::pybind::init_opaque_vectors(m);
    neograph::pybind::init_provider(m);
    neograph::pybind::init_provider_endpoints(m);
    neograph::pybind::init_openinference(m);
    neograph::pybind::init_state(m);
    neograph::pybind::init_graph(m);
    neograph::pybind::init_node(m);
    neograph::pybind::init_plugin(m);
    neograph::pybind::init_artifact(m);
    neograph::pybind::init_parity(m);
    neograph::pybind::init_hooks(m);
    neograph::pybind::init_runtime_context(m);
#ifdef NEOGRAPH_PYBIND_HAS_PROGRAM
    neograph::pybind::init_program(m);
#endif
#ifdef NEOGRAPH_PYBIND_HAS_A2A
    neograph::pybind::init_a2a(m);
#endif
#ifdef NEOGRAPH_PYBIND_HAS_MCP
    neograph::pybind::init_mcp(m);
#endif
#ifdef NEOGRAPH_PYBIND_HAS_GRPC_CLIENT
    neograph::pybind::init_grpc(m);
#endif

    // Stop the binding's threads before the interpreter shuts down: a thread
    // that takes the GIL while the main thread finalizes is made to exit by
    // force and crashes the process (interpreter_exit.h). The GIL is released
    // while the hook waits, so the callbacks that are running can finish.
    py::module_::import("atexit").attr("register")(py::cpp_function([] {
        py::gil_scoped_release release;
        neograph::pybind::quiesce_before_finalization();
    }));
}
