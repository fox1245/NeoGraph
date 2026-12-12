<!-- neograph-i18n: source=skills/langgraph-to-neograph-migration/references/native-and-program-migration.md locale=zh-CN source_sha256=03b3ef79891fc28962fc4bad2a732ac8f40a240ed420d4d7bc9a7d1b64d57f5b -->
# 原生插件、gRPC、Program 与 WASM 迁移指南（路径 B 与 C）

**Languages:** [English](native-and-program-migration.md) | [한국어](native-and-program-migration.ko.md) | [日本語](native-and-program-migration.ja.md) | [简体中文](native-and-program-migration.zh-CN.md)

当 Python 执行开销、CPython GIL 争用、分布式服务调用、跨进程持久化编排或浏览器/边缘运行需求促使你采用路径 B（`NEOGRAPH_PLUGIN_ABI_V1` 原生动态库或 `neograph_engine.grpc`）或路径 C（QuickJS `Program` / C++20 / WebAssembly）时，请阅读本指南。

## 1. 路径 B1：通过 `NEOGRAPH_PLUGIN_ABI_V1` 卸载瓶颈节点与工具

若性能剖析显示 LangGraph Python 节点或工具内的 CPU 密集解析、检索打分或高频工具调用受限于 CPython GIL，请仅将该节点或工具迁移到使用 C、C++、Rust 或 Zig 编译的独立共享库（`.so` / `.dylib` / `.dll`）。

- ABI 契约定义在 `<neograph/plugin_abi.h>`（`NEOGRAPH_PLUGIN_ABI_V1`），并仅导出单个入口符号 `neograph_plugin_entry_v1`。
- 插件既不链接 NeoGraph C++ 内部符号，也不共享堆分配器域：NeoGraph 会先拷贝返回的每个 `neograph_plugin_owned_bytes_v1` 缓冲区，然后最多调用一次其 `release` 回调。
- 在 C ABI 节点中返回 `NEOGRAPH_PLUGIN_ERR_INTERRUPT`（`{"reason": "...", "value": ...}`）或 `NEOGRAPH_PLUGIN_ERR_AUTHOR_FAILURE`（`{"code": "app.domain_error", "retryable": false}`）即可直接触发检查点中断或领域失败路由。
- 在较长的原生循环中轮询 `request->cancellation->is_cancel_requested(userdata)`，并在超时或协作取消时返回 `NEOGRAPH_PLUGIN_ERR_CANCELLED`。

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

在 C++20 宿主中，可用 `neograph::NativePlugin::load()` 加载同一插件，并通过 `neograph::program::load_plugin_native_control` 与 `neograph::program::make_plugin_native_manifest` 将 `program_controls` 以 `TrustedNative` 绑定方式接入 `Program`。C++20 与零依赖 Rust `cdylib` 模板请参见 [原生 C ABI v1 动态插件示例](../../../examples/native_plugins/README.md)。

## 2. 路径 B2：使用 `neograph_engine.grpc` 替换 `RemoteGraph` / LangGraph Platform

迁移 LangGraph `RemoteGraph` RPC 调用、远程检查点存储或外部微服务工具时，请使用 NeoGraph 零外部依赖的 `SchemaProvider::grpc` 客户端接口（`neograph_engine.grpc`）。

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

## 3. 路径 C1：将 Supervisor / Swarm 编排器迁移到 QuickJS `Program`

LangGraph Supervisor 或 Swarm 架构常在不可再生费用上限、工作线程 fan-out 故障恢复以及运行期热切换代码/拓扑上遇到难题。可将监督循环改写为由 `ng.LocalProgramHost` 托管的 QuickJS ES2023 `Program`（`define()` + 生成器 `main(input)`）：

- `ng.callCore(name, input, site)` 从 JS 持久地派发 Core 图执行，进程崩溃也不会丢失进度。
- `ng.all(cmds, {max_in_flight})`、`ng.race(cmds, ...)`、`ng.quorum(cmds, k, ...)` 替代手写的 `asyncio.gather` 监督循环。
- `ng.spawn(binding, input, site)` 启动经 `host.bind_child(...)` 或 `prepare_child_synthesis(...)` 绑定的带子预算切分的子 Harness。
- 配置 `sqlite_directory=` 或 `postgres_connection_string=` 即可使用 `reconnect(run_id)` 与 `reconcile(run_id, ProgramEffectReconciliation.*)`；并可在 `ng.checkpoint(...)` 处通过 `replace(...)` 或 `migrate_graph(...)` 完成代际切换。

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

## 4. 路径 C2：将 LangGraph JS / 边缘工作流迁移到 WebAssembly（`wasm/neograph.mjs`）

对于此前在 Node.js、Edge Workers 或浏览器中运行 `@langchain/langgraph` 的 JavaScript/TypeScript 应用，请加载 `wasm/neograph.mjs`。它在 WebAssembly 中运行同一套 C++20 Core + QuickJS `Program` 运行时，并使用宿主的 `fetch`、可选 Node `sqliteStores` 或 `pgliteStores`。

在 JS 节点（`nodes`）中返回路由覆盖或 fan-out 时，请使用精确的 WASM 结果信封格式：`{ $neographResult: true, writes: [...], command: { goto: 'next_node', updates: [...] }, sends: [{ node: 'worker', input: {...} }] }`。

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

规划阶段请明确两条 WebAssembly 运行时边界：

- 在 C++ WebAssembly 运行时中，`neograph::NATIVE_PLUGINS_AVAILABLE` 为 `false`，且 `neograph::NativePlugin::load()` 会抛出 `NativePluginUnavailable`；而在 JS（`wasm/neograph.mjs`）中，`ng.capabilities()` 仅暴露 `{ sqlite, programs, jsStores }` 而不含动态插件加载器。请将 C/Rust 扩展静态链接到宿主，或部署在由 HTTP/`fetch`·gRPC 接入的服务端。
- 独立 `ng.compile(...)` 支持异步生命周期 `hooks`，但在单线程宿主泵驱动的 WebAssembly 上向 `ng.programs({ hooks: [...] })` 传入 `hooks` 会因 `RunControl` 同步派发 Hook 而以 `ProgramBlockingCallRefused` 失败时关闭。
