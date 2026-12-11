# Native Plugin, gRPC, Program, and WASM Migration (Tracks B and C)

**Languages:** [English](native-and-program-migration.md) | [한국어](native-and-program-migration.ko.md) | [日本語](native-and-program-migration.ja.md) | [简体中文](native-and-program-migration.zh-CN.md)

Use this guide when Python execution overhead, GIL contention, distributed service calls,
cross-process durable supervision, or browser/edge execution require Track B (`NEOGRAPH_PLUGIN_ABI_V1`
native shared libraries or `neograph_engine.grpc`) or Track C (QuickJS `Program` / C++20 / WebAssembly).

## 1. Track B1: Offload Bottleneck Nodes and Tools via `NEOGRAPH_PLUGIN_ABI_V1`

When profiling shows CPU-heavy parsing, retrieval scoring, or high-frequency tool calls bottlenecking
on the CPython GIL inside a LangGraph Python node/tool, move only that node or tool into a standalone
shared library (`.so` / `.dylib` / `.dll`) written in C, C++, Rust, or Zig.

- The ABI contract lives in `<neograph/plugin_abi.h>` (`NEOGRAPH_PLUGIN_ABI_V1`) and exports a single
  entry symbol `neograph_plugin_entry_v1`.
- Plugins never link NeoGraph C++ internals or share heap allocators: NeoGraph copies every returned
  `neograph_plugin_owned_bytes_v1` buffer and calls its `release` callback at most once.
- Raise checkpoints or domain failures directly from C ABI nodes by returning
  `NEOGRAPH_PLUGIN_ERR_INTERRUPT` (`{"reason": "...", "value": ...}`) or
  `NEOGRAPH_PLUGIN_ERR_AUTHOR_FAILURE` (`{"code": "app.domain_error", "retryable": false}`).
- Poll `request->cancellation->is_cancel_requested(userdata)` during long native loops and return
  `NEOGRAPH_PLUGIN_ERR_CANCELLED` when interrupted by timeouts or cooperative cancellation.

```python
import hashlib
import neograph_engine as ng

if not ng.NATIVE_PLUGINS_AVAILABLE:
    raise RuntimeError("Dynamic plugins are unavailable on this host target (such as WebAssembly).")

plugin_path = "./libmy_scoring_plugin.so"
with open(plugin_path, "rb") as fh:
    digest = hashlib.sha256(fh.read()).hexdigest()

plugin = ng.load_native_plugin(
    plugin_path,
    expected_sha256=digest,
    require_sha256=True,
)
registry = ng.GraphRegistry(global_fallback=False)
plugin.register_nodes(registry)

score_tool = plugin.tool("fast_bm25")
engine = ng.GraphEngine.compile(
    {
        "schema_version": ng.TOPOLOGY_SCHEMA_VERSION,
        "name": "hybrid_native",
        "channels": {"query": {"reducer": "overwrite"}, "score": {"reducer": "overwrite"}},
        "nodes": {"rank": {"type": "native_ranker"}},
        "edges": [
            {"from": ng.START_NODE, "to": "rank"},
            {"from": "rank", "to": ng.END_NODE},
        ],
    },
    ng.NodeContext(tools=[score_tool]),
    registry=registry,
)
# Safe to drop caller handles; the compiled engine and NativePluginTool retain module leases.
del plugin, registry
```

In C++20 hosts, load the same plugin with `neograph::NativePlugin::load()` and register nodes or
expose `program_controls` into `Program` runs as `TrustedNative` bindings via
`neograph::program::load_plugin_native_control` and `neograph::program::make_plugin_native_manifest`.
See [Native C ABI v1 Dynamic Plugin Examples](../../../examples/native_plugins/README.md) for C++20
and zero-dependency Rust `cdylib` templates.

## 2. Track B2: Replace `RemoteGraph` / LangGraph Platform with `neograph_engine.grpc`

When migrating LangGraph `RemoteGraph` RPC calls, remote checkpointers, or external microservice
tools, use NeoGraph's dependency-free `SchemaProvider::grpc` client surface (`neograph_engine.grpc`).

```python
import json
import neograph_engine as ng

opts = ng.GrpcClientOptions(
    target="127.0.0.1:50051",
    wire_mode=ng.GrpcWireMode.NativeGrpc,  # or GrpcWireMode.GrpcWeb
    default_timeout_ms=10_000,
)
client = ng.GrpcGraphClient(opts)

response = client.run_graph(ng.GrpcRunGraphRequest(
    graph_def_json=json.dumps(graph_definition),
    thread_id="session-42",
    input_json=json.dumps({"query": "status"}),
))

# Use remote tools or cross-process fenced checkpoints inside any Core GraphEngine:
remote_tool = ng.GrpcTool(ng.GrpcToolConfig(
    client=opts,
    schema_bundle_path="proto/neograph.grpc-bundle.json",
    expected_sha256_hex=bundle_sha256,
    method_path="/neograph.v1.ToolService/CallTool",
    name="remote_tool",
    description="Invoke a schema-pinned unary gRPC tool.",
))
checkpoint_store = ng.GrpcCheckpointStore(opts)
```

## 3. Track C1: Migrate Supervisor / Swarm Orchestrators to QuickJS `Program`

LangGraph Supervisor or Swarm architectures often struggle with nonrenewable spend caps, crash
recovery across worker fan-out, and mid-run code/topology upgrades. Port the supervisory loop into a
QuickJS ES2023 `Program` (`define()` + generator `main(input)`) hosted by `ng.LocalProgramHost`:

- `ng.callCore(name, input, site)` dispatches Core graphs durably from JS without losing progress on crash.
- `ng.all(cmds, {max_in_flight})`, `ng.race(cmds, ...)`, `ng.quorum(cmds, k, ...)` replace custom `asyncio.gather` supervisors.
- `ng.spawn(binding, input, site)` launches budget-carved child Harnesses bound via `host.bind_child(...)` or `prepare_child_synthesis(...)`.
- `sqlite_directory=` or `postgres_connection_string=` enables `reconnect(run_id)`, `reconcile(run_id, ProgramEffectReconciliation.*)`; live generations can be swapped at `ng.checkpoint(...)` via `replace(...)` or `migrate_graph(...)`.

```python
import hashlib
import neograph_engine as ng

@ng.node("worker.step")
def worker_step(state):
    return [ng.ChannelWrite("result", f"done:{state.get('task')}")]

def digest(tag):
    return "sha256:" + hashlib.sha256(tag.encode()).hexdigest()

registry = (
    ng.ProgramRegistryBuilder()
    .add_registered_node("worker.step", "1.0.0", digest("worker.step"))
    .add_registered_reducer("overwrite", "1.0.0", digest("overwrite"))
    .add_registered_reducer("append", "1.0.0", digest("append"))
    .build()
)

program_src = r"""
export function define() {
  return ng.graph("supervisor_core")
    .channel("task", {reducer: "overwrite", initial: ""})
    .channel("result", {reducer: "overwrite", initial: ""})
    .node("work", {type: "worker.step"})
    .entry("work")
    .exit("work");
}

export function* main(input) {
  const calls = input.tasks.map((t, idx) =>
    ng.callCore("supervisor_core", {task: t}, "task:" + idx));
  const results = yield ng.all(calls, {max_in_flight: 4}, "batch:main");
  return {done: results.map((r) => r.channels.result.value)};
}
"""

def make_budget(tokens=0, money=0, ops=64, steps=100, wall_ms=30_000, conc=4, dyn=0):
    b = ng.ProgramRunBudget()
    b.wall_time_ms = wall_ms
    b.model_tokens = tokens
    b.monetary_microunits = money
    b.max_concurrency = conc
    b.max_program_operations = ops
    b.max_core_steps = steps
    b.max_dynamic_compiles = dyn
    return b

host_ceiling = make_budget(tokens=1, money=1, ops=256, steps=500, wall_ms=120_000, conc=8, dyn=1)
run_budget = make_budget(tokens=0, money=0, ops=64, steps=100, wall_ms=30_000, conc=4, dyn=0)

host = ng.LocalProgramHost(registry, "tenant:prod", host_ceiling, sqlite_directory="./program_state")
version = host.compile_admit(ng.ProgramSource.from_javascript("supervisor.js", program_src), run_budget)
result = host.run(version, {"tasks": ["chunk-a", "chunk-b"]}, run_budget)
```

## 4. Track C2: Migrate LangGraph JS / Edge Workflows to WebAssembly (`wasm/neograph.mjs`)

For JavaScript/TypeScript applications previously running `@langchain/langgraph` in Node.js, Edge
Workers, or browsers, load `wasm/neograph.mjs`. It runs the same C++20 Core + QuickJS `Program`
runtime inside WebAssembly using the host's `fetch`, optional Node `sqliteStores`, or `pgliteStores`.

When returning routing overrides or fan-out from a JS node (`nodes`), note the exact WASM envelope:
`{ $neographResult: true, writes: [...], command: { goto: 'next_node', updates: [...] }, sends: [{ node: 'worker', input: {...} }] }`.

```js
import { load, GraphInterrupt } from './neograph.mjs';

const ng = await load();
const graph = ng.compile(
  {
    channels: {
      messages: { reducer: 'append', initial: [] },
      answer: { reducer: 'overwrite', initial: '' },
    },
    nodes: {
      llm: { type: 'llm_call', tools: ['lookup'] },
      tools: { type: 'tool_dispatch' },
      review: { type: 'js_review' },
    },
    edges: [
      { from: '__start__', to: 'llm' },
      { from: 'tools', to: 'llm' },
      { from: 'review', to: '__end__' },
    ],
    conditional_edges: [{
      from: 'llm',
      condition: 'has_tool_calls',
      routes: { true: 'tools', false: 'review' },
    }],
  },
  { baseUrl: 'https://api.openai.com', path: '/v1/chat/completions', apiKey: process.env.OPENAI_API_KEY ?? '', model: 'gpt-5-mini' },
  {
    checkpoints: 'memory',
    tools: [{
      name: 'lookup',
      execute: async (args) => JSON.stringify({ hit: args.query }),
    }],
    nodes: {
      js_review: async ({ ctx }) => {
        if (ctx.resumeValue == null) {
          throw new GraphInterrupt({ prompt: 'Approve output?' }, 'approval_required');
        }
        return { answer: String(ctx.resumeValue) };
      },
    },
  },
);
```

Keep two WebAssembly runtime boundaries explicit during planning:

- In the compiled C++ WebAssembly runtime, `neograph::NATIVE_PLUGINS_AVAILABLE` is `false` and
  `neograph::NativePlugin::load()` throws `NativePluginUnavailable`. In JS (`wasm/neograph.mjs`),
  `ng.capabilities()` exposes `{ sqlite, programs, jsStores }` with no dynamic plugin loader; keep
  C/Rust extensions on a server over HTTP/`fetch` or gRPC, or link custom exports statically.
- Standalone `ng.compile(...)` supports async lifecycle `hooks`, whereas `ng.programs({ hooks: [...] })`
  on single-threaded host-pumped WebAssembly fails closed with `ProgramBlockingCallRefused` because
  `RunControl` emits hooks synchronously.
