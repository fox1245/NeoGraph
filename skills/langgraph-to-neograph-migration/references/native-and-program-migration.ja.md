<!-- neograph-i18n: source=skills/langgraph-to-neograph-migration/references/native-and-program-migration.md locale=ja source_sha256=03b3ef79891fc28962fc4bad2a732ac8f40a240ed420d4d7bc9a7d1b64d57f5b -->
# ネイティブプラグイン・gRPC・Program・WASM 移行ガイド（トラック B・C）

**Languages:** [English](native-and-program-migration.md) | [한국어](native-and-program-migration.ko.md) | [日本語](native-and-program-migration.ja.md) | [简体中文](native-and-program-migration.zh-CN.md)

Python の実行オーバーヘッド、GIL 競合、分散サービス呼び出し、プロセスを跨ぐ永続スーパービジョン、あるいはブラウザ/エッジ実行のためにトラック B（`NEOGRAPH_PLUGIN_ABI_V1` ネイティブ共有ライブラリまたは `neograph_engine.grpc`）やトラック C（QuickJS `Program` / C++20 / WebAssembly）が必要な場合に本ガイドを使用します。

## 1. トラック B1: `NEOGRAPH_PLUGIN_ABI_V1` によるボトルネックノード・ツールのオフロード

プロファイリングの結果、LangGraph Python ノードやツール内の CPU 負荷が高いパース処理、検索スコアリング、高頻度ツール呼び出しが CPython GIL で詰まっている場合は、そのノードまたはツールだけを C、C++、Rust、Zig で書いた独立共有ライブラリ（`.so` / `.dylib` / `.dll`）へ切り出します。

- 契約は `<neograph/plugin_abi.h>`（`NEOGRAPH_PLUGIN_ABI_V1`）にあり、単一のエントリシンボル `neograph_plugin_entry_v1` をエクスポートします。
- プラグインは NeoGraph C++ 内部にリンクせず、ヒープアロケータも共有しません。NeoGraph は返却されたすべての `neograph_plugin_owned_bytes_v1` バッファをコピーした後、`release` コールバックを最大 1 回呼び出します。
- C ABI ノードから `NEOGRAPH_PLUGIN_ERR_INTERRUPT`（`{"reason": "...", "value": ...}`）または `NEOGRAPH_PLUGIN_ERR_AUTHOR_FAILURE`（`{"code": "app.domain_error", "retryable": false}`）を返すことで、チェックポイント中断やドメイン失敗を直接発生させられます。
- 長時間のネイティブループでは `request->cancellation->is_cancel_requested(userdata)` をポーリングし、タイムアウトや協調キャンセル時に `NEOGRAPH_PLUGIN_ERR_CANCELLED` を返してください。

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

C++20 ホストでは、`neograph::NativePlugin::load()` で同じプラグインを読み込み、`neograph::program::load_plugin_native_control` と `neograph::program::make_plugin_native_manifest` を使って `program_controls` を `Program` 実行用の `TrustedNative` バインディングとして公開できます。C++20 および依存ゼロの Rust `cdylib` テンプレートは [ネイティブ C ABI v1 動的プラグイン例](../../../examples/native_plugins/README.md) を参照してください。

## 2. トラック B2: `RemoteGraph` / LangGraph Platform を `neograph_engine.grpc` へ置換

LangGraph の `RemoteGraph` RPC 呼び出し、リモートチェックポインター、外部マイクロサービスツールを移行する場合は、NeoGraph の依存ゼロ `SchemaProvider::grpc` クライアント（`neograph_engine.grpc`）を使用します。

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

## 3. トラック C1: Supervisor / Swarm オーケストレータを QuickJS `Program` へ移行

LangGraph の Supervisor や Swarm 構成では、非更新型コスト上限、ワーカー fan-out 中のクラッシュ復旧、実行中のコード/トポロジー差し替えが課題になりがちです。監督ループを `ng.LocalProgramHost` 上の QuickJS ES2023 `Program`（`define()` + ジェネレータ `main(input)`）へ移植してください。

- `ng.callCore(name, input, site)` はクラッシュ後も進行状況を失わないよう Core グラフを永続的に実行します。
- `ng.all(cmds, {max_in_flight})`、`ng.race(cmds, ...)`、`ng.quorum(cmds, k, ...)` は独自の `asyncio.gather` スーパーバイザを置き換えます。
- `ng.spawn(binding, input, site)` は `host.bind_child(...)` または `prepare_child_synthesis(...)` で接続され予算を切り分けた子 Harness を起動します。
- `sqlite_directory=` または `postgres_connection_string=` により `reconnect(run_id)` と `reconcile(run_id, ProgramEffectReconciliation.*)` が有効になり、`ng.checkpoint(...)` 地点で `replace(...)` や `migrate_graph(...)` による世代交代が可能です。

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

## 4. トラック C2: LangGraph JS / エッジワークフローを WebAssembly（`wasm/neograph.mjs`）へ移行

Node.js、Edge Workers、ブラウザで `@langchain/langgraph` を動かしていた JavaScript/TypeScript アプリは `wasm/neograph.mjs` を読み込みます。ホストの `fetch`、任意の Node `sqliteStores`、または `pgliteStores` 上で同じ C++20 Core + QuickJS `Program` ランタイムが動作します。

JS ノード（`nodes`）からルーティング上書きや fan-out を返す場合は、WASM 専用のエンベロープ形式 `{ $neographResult: true, writes: [...], command: { goto: 'next_node', updates: [...] }, sends: [{ node: 'worker', input: {...} }] }` を使用してください。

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

設計時には WebAssembly ランタイムの次の 2 つの境界を明確に意識してください。

- C++ WebAssembly ランタイムでは `neograph::NATIVE_PLUGINS_AVAILABLE` が `false` であり、`neograph::NativePlugin::load()` は `NativePluginUnavailable` を送出します。JS（`wasm/neograph.mjs`）の `ng.capabilities()` は動的プラグインローダーを持たず `{ sqlite, programs, jsStores }` のみを公開するため、C/Rust 拡張は静的リンクするか HTTP/`fetch`・gRPC 経由のサーバー側に配置してください。
- 単体 `ng.compile(...)` は非同期ライフサイクル `hooks` をサポートしますが、シングルスレッドのホスト駆動 WebAssembly で `ng.programs({ hooks: [...] })` を呼び出すと、`RunControl` が Hook を同期発行するため `ProgramBlockingCallRefused` でフェイルクローズします。
