"""Tests for NeoGraph C ABI v1 dynamic native plugin loading."""

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

import pytest

import neograph_engine as ng


_MINIMAL_C_PLUGIN = r"""
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) || defined(__CYGWIN__)
#define NG_EXPORT __declspec(dllexport)
#else
#define NG_EXPORT __attribute__((visibility("default")))
#endif

typedef struct { const uint8_t* data; size_t size; } span_v1;
typedef void (*rel_v1)(void*, const uint8_t*, size_t);
typedef struct { const uint8_t* data; size_t size; void* ud; rel_v1 release; } owned_v1;
typedef struct { uint32_t abi; uint32_t sz; void* ud; int32_t (*is_cancel)(void*); } cancel_v1;
typedef struct {
    uint32_t abi; uint32_t sz;
    span_v1 node_name; span_v1 state_json; span_v1 ctx_json;
    const cancel_v1* cancel;
} node_req_v1;
typedef int32_t (*node_create_v1)(void*, span_v1, span_v1, void**, owned_v1*);
typedef int32_t (*node_run_v1)(void*, const node_req_v1*, owned_v1*, owned_v1*);
typedef void (*node_destroy_v1)(void*);
typedef struct {
    uint32_t abi; uint32_t sz;
    span_v1 type_name; span_v1 cfg_schema; span_v1 effects;
    uint32_t flags; uint32_t reserved;
    void* ud; node_create_v1 create; node_run_v1 run; node_destroy_v1 destroy;
} node_desc_v1;
typedef struct { uint32_t abi; uint32_t sz; span_v1 args_json; const cancel_v1* cancel; } tool_req_v1;
typedef int32_t (*tool_exec_v1)(void*, const tool_req_v1*, owned_v1*, owned_v1*);
typedef void (*tool_destroy_v1)(void*);
typedef struct {
    uint32_t abi; uint32_t sz;
    span_v1 name; span_v1 desc; span_v1 params;
    uint8_t strict; uint8_t reserved[3]; uint32_t flags;
    void* ud; tool_exec_v1 exec; tool_destroy_v1 destroy;
} tool_desc_v1;
typedef struct {
    uint32_t abi; uint32_t sz;
    span_v1 plugin_name; span_v1 plugin_ver;
    void* plugin_ud; void (*plugin_destroy)(void*);
    const node_desc_v1* nodes; size_t node_count;
    const tool_desc_v1* tools; size_t tool_count;
    const void* program_controls; size_t program_control_count;
} plugin_desc_v1;

static void rel_free(void* ud, const uint8_t* p, size_t sz) { (void)ud; (void)sz; free((void*)p); }
static span_v1 sp(const char* s) { return (span_v1){(const uint8_t*)s, strlen(s)}; }
static int32_t set_owned(owned_v1* o, const char* s) {
    size_t n = strlen(s);
    uint8_t* p = (uint8_t*)malloc(n);
    if (!p) return 3;
    memcpy(p, s, n);
    o->data = p; o->size = n; o->ud = NULL; o->release = rel_free;
    return 0;
}

static int32_t n_create(void* fd, span_v1 name, span_v1 cfg, void** out, owned_v1* err) {
    (void)fd; (void)name; (void)cfg; (void)err; *out = NULL; return 0;
}
static void n_destroy(void* ud) { (void)ud; }
static int32_t n_run(void* ud, const node_req_v1* req, owned_v1* resp, owned_v1* err) {
    (void)ud; (void)req; (void)err;
    return set_owned(resp, "{\"writes\":[{\"channel\":\"count\",\"value\":42,\"mode\":\"overwrite\"}]}");
}
static int32_t t_exec(void* ud, const tool_req_v1* req, owned_v1* res, owned_v1* err) {
    (void)ud; (void)req; (void)err;
    return set_owned(res, "{\"sum\":42}");
}

static node_desc_v1 g_nodes[1];
static tool_desc_v1 g_tools[1];

NG_EXPORT int32_t neograph_plugin_entry_v1(uint32_t abi, plugin_desc_v1* out, owned_v1* err) {
    (void)err;
    if (abi != 1 || !out) return 2;
    g_nodes[0] = (node_desc_v1){1, sizeof(node_desc_v1), sp("c_counter"), {NULL,0}, {NULL,0}, 0, 0, NULL, n_create, n_run, n_destroy};
    g_tools[0] = (tool_desc_v1){1, sizeof(tool_desc_v1), sp("c_add"), sp("add"), sp("{\"type\":\"object\"}"), 1, {0,0,0}, 0, NULL, t_exec, NULL};
    *out = (plugin_desc_v1){1, sizeof(plugin_desc_v1), sp("py.fallback.plugin"), sp("1.0.0"), NULL, NULL, g_nodes, 1, g_tools, 1, NULL, 0};
    return 0;
}
"""


def _resolve_test_plugin(tmp_path: Path):
    env_path = os.environ.get("NEOGRAPH_TEST_PLUGIN_PATH")
    if env_path:
        path = Path(env_path)
        if path.is_file():
            return path, True
    cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    if not cc or sys.platform == "win32":
        return None, False
    src = tmp_path / "mini_plugin.c"
    ext = ".dylib" if sys.platform == "darwin" else ".so"
    out = tmp_path / f"libmini_plugin{ext}"
    src.write_text(_MINIMAL_C_PLUGIN, encoding="utf-8")
    compile_env = os.environ.copy()
    for var in (
        "LD_PRELOAD",
        "DYLD_INSERT_LIBRARIES",
        "ASAN_OPTIONS",
        "LSAN_OPTIONS",
        "UBSAN_OPTIONS",
        "TSAN_OPTIONS",
        "MSAN_OPTIONS",
        "HWASAN_OPTIONS",
    ):
        compile_env.pop(var, None)
    subprocess.run(
        [cc, "-shared", "-fPIC", str(src), "-o", str(out)],
        env=compile_env,
        check=True,
    )
    return out, False


def test_native_plugin_python_surface_and_validation(tmp_path: Path):
    assert isinstance(ng.NATIVE_PLUGINS_AVAILABLE, bool)
    assert ng.NATIVE_PLUGIN_ABI_VERSION == 1
    assert ng.NATIVE_PLUGIN_ENTRY_SYMBOL == "neograph_plugin_entry_v1"
    assert issubclass(ng.NativePluginUnavailable, RuntimeError)

    opts = ng.NativePluginOptions(
        expected_sha256="a" * 64,
        require_sha256=True,
        max_input_bytes=4096,
        max_output_bytes=8192,
    )
    assert opts.expected_sha256 == "a" * 64
    assert opts.require_sha256 is True
    assert opts.max_input_bytes == 4096
    assert opts.max_output_bytes == 8192

    with pytest.raises(ValueError):
        ng.NativePluginOptions(max_input_bytes=0)
    with pytest.raises(ValueError):
        ng.NativePluginOptions(max_output_bytes=-5)

    dummy = tmp_path / "dummy.so"
    dummy.write_bytes(b"not a shared library")
    with pytest.raises(RuntimeError, match="SHA-256 verification failed"):
        ng.load_native_plugin(dummy, expected_sha256="0" * 64, require_sha256=True)

    with pytest.raises(ValueError):
        ng.load_native_plugin(dummy, require_sha256=True)
    with pytest.raises(ValueError):
        ng.load_native_plugin(os.fsencode(tmp_path / "bad") + b"\x00plugin.so")


def test_native_plugin_nodes_tools_and_lease_in_python(tmp_path: Path):
    plugin_path, full_fixture = _resolve_test_plugin(tmp_path)
    if plugin_path is None:
        pytest.skip("NEOGRAPH_TEST_PLUGIN_PATH not set and no C compiler on PATH")

    digest = hashlib.sha256(plugin_path.read_bytes()).hexdigest()
    bytes_plugin = ng.load_native_plugin(
        os.fsencode(plugin_path),
        expected_sha256=digest,
        require_sha256=True,
    )
    assert bytes_plugin.sha256_hex == digest
    del bytes_plugin

    plugin = ng.load_native_plugin(
        plugin_path,
        expected_sha256=f"sha256:{digest}",
        require_sha256=True,
    )
    assert plugin.valid
    assert plugin.sha256_hex == digest
    assert plugin.sha256_digest == f"sha256:{digest}"
    assert "c_counter" in plugin.node_types
    assert "c_add" in plugin.tool_names

    # Register nodes in isolated GraphRegistry + wire tool into NodeContext.
    registry = ng.GraphRegistry()
    plugin.register_nodes(registry)
    add_tool = plugin.tool("c_add")
    assert add_tool.get_name() == "c_add"
    assert add_tool.plugin_sha256 == digest
    assert add_tool.execute({"a": 20, "b": 22}) == '{"sum":42}'

    graph_def = {
        "name": "py_native_plugin_counter",
        "channels": {"count": {"reducer": "overwrite"}},
        "nodes": {"step1": {"type": "c_counter"}},
        "edges": [
            {"from": ng.START_NODE, "to": "step1"},
            {"from": "step1", "to": ng.END_NODE},
        ],
    }
    ctx = ng.NodeContext(tools=[add_tool])
    engine = ng.GraphEngine.compile(graph_def, ctx, registry=registry)

    # Drop Python handles before execution; engine + tool retain module leases safely.
    del plugin
    del registry

    res = engine.run(ng.RunConfig(thread_id="py-plugin-1", input={"count": 41}))
    assert res.output["channels"]["count"]["value"] == 42

    # End-to-end tool_dispatch execution of NativePluginTool inside compiled GraphEngine.
    class _EmitCAddNode(ng.GraphNode):
        def __init__(self, name):
            super().__init__()
            self._name = name

        def get_name(self):
            return self._name

        def run(self, _inp):
            return [ng.ChannelWrite("messages", [{
                "role": "assistant",
                "content": "",
                "tool_calls": [{
                    "id": "call_native_1",
                    "name": "c_add",
                    "arguments": json.dumps({"a": 20, "b": 22}),
                }],
            }])]

    dispatch_registry = ng.GraphRegistry()
    dispatch_registry.register_type("py.emit_c_add", lambda name, _cfg, _ctx: _EmitCAddNode(name))
    dispatch_def = {
        "name": "py_native_tool_dispatch",
        "channels": {"messages": {"reducer": "append"}},
        "nodes": {
            "emit": {"type": "py.emit_c_add"},
            "dispatch": {"type": "tool_dispatch"},
        },
        "edges": [
            {"from": ng.START_NODE, "to": "emit"},
            {"from": "emit", "to": "dispatch"},
            {"from": "dispatch", "to": ng.END_NODE},
        ],
    }
    dispatch_engine = ng.GraphEngine.compile(
        dispatch_def,
        ng.NodeContext(tools=[add_tool]),
        registry=dispatch_registry,
    )
    del add_tool, ctx, dispatch_registry
    dispatch_res = dispatch_engine.run(
        ng.RunConfig(thread_id="py-tool-dispatch-1", input={"messages": []})
    )
    msgs = dispatch_res.output["channels"]["messages"]["value"]
    tool_msgs = [m for m in msgs if m.get("role") == "tool"]
    assert len(tool_msgs) == 1
    assert tool_msgs[0]["content"] == '{"sum":42}'

    if full_fixture:
        full_plugin = ng.load_native_plugin(plugin_path, expected_sha256=digest, require_sha256=True)
        hitl_reg = ng.GraphRegistry()
        full_plugin.register_node(hitl_reg, "c_interrupt")
        hitl_def = {
            "name": "py_native_hitl",
            "channels": {"approved": {"reducer": "overwrite"}},
            "nodes": {"gate": {"type": "c_interrupt"}},
            "edges": [
                {"from": ng.START_NODE, "to": "gate"},
                {"from": "gate", "to": ng.END_NODE},
            ],
        }
        hitl_engine = ng.GraphEngine.compile(
            hitl_def,
            ng.NodeContext(),
            store=ng.InMemoryCheckpointStore(),
            registry=hitl_reg,
        )
        paused = hitl_engine.run(ng.RunConfig(thread_id="py-plugin-hitl"))
        assert paused.interrupted
        assert paused.interrupt_value["reason"] == "need_approval"
        resumed = hitl_engine.resume("py-plugin-hitl", {"approved": True})
        assert not resumed.interrupted
        assert resumed.output["channels"]["approved"]["value"] is True
