// Bidirectional marshalling between Python objects and neograph::json.
//
// neograph::json is backed by neojson with an opaque Pimpl storage. We don't
// want pybind11 to know about the backend representation, so the bridge lives
// in its own TU and is the only place that handles type discrimination.
//
// Conversions are deep copies. The Python layer doesn't observe the
// backend document lifetime — round-tripping a large dict through the
// bridge is O(N) in node count.

#pragma once

#include <neograph/json.h>
#include <neograph/tool.h>
#include <pybind11/pybind11.h>

#include <memory>
#include <vector>

namespace neograph::graph { class GraphRegistry; }
namespace neograph::pybind {

namespace py = ::pybind11;

/// Python text to UTF-8 under the one boundary rule for text (reference,
/// "Tool failure contract"): a `str` holding lone surrogates (say, from
/// `surrogateescape` decoding) becomes U+FFFD for each maximal ill-formed
/// subpart instead of failing the conversion. Other objects go through str().
std::string py_to_utf8(py::handle text);

/// UTF-8 to a Python `str`; each maximal ill-formed subpart becomes U+FFFD
/// instead of raising UnicodeDecodeError.
py::str utf8_to_py(const std::string& text);

/// Convert a Python object (dict / list / tuple / str / bool / int /
/// float / None) into a neograph::json value. Tuples and lists both
/// map to JSON arrays. Anything else falls through to ``str()``.
neograph::json py_to_json(py::handle obj);

/// Convert a neograph::json value into a fresh Python object. Returns
/// ``None`` for null, ``bool`` / ``int`` / ``float`` / ``str`` for
/// scalars, ``list`` for arrays, ``dict`` for objects.
py::object json_to_py(const neograph::json& j);

/// Resolve a Python Tool or native C++ Tool into a shared_ptr<neograph::Tool>.
/// For Python Tool instances, reuses an existing PyToolOwner when still live
/// via a weak_ptr capsule stored on the Python object so GraphEngine.compile()
/// and SQLiteToolEffectBroker share exact Tool* pointer identity without cycles.
std::shared_ptr<neograph::Tool>
resolve_python_tool_shared(py::handle tool, bool require_stable_identity = false);

/// Wrap each item in a Python list as a shared_ptr<Tool> (preserving native
/// C++ tools like MCPTool and reusing cached PyToolOwner instances).
std::vector<std::shared_ptr<neograph::Tool>>
wrap_python_tools_shared(py::handle tools_list);
/// Register a Python node factory owned by one engine registry.
void register_scoped_python_node(graph::GraphRegistry& registry, const std::string& type,
                                 py::function factory);

} // namespace neograph::pybind
