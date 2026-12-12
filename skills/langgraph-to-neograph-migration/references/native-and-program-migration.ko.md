<!-- neograph-i18n: source=skills/langgraph-to-neograph-migration/references/native-and-program-migration.md locale=ko source_sha256=03b3ef79891fc28962fc4bad2a732ac8f40a240ed420d4d7bc9a7d1b64d57f5b -->
# 네이티브 플러그인, gRPC, Program 및 WASM 마이그레이션 (트랙 B·C)

**Languages:** [English](native-and-program-migration.md) | [한국어](native-and-program-migration.ko.md) | [日本語](native-and-program-migration.ja.md) | [简体中文](native-and-program-migration.zh-CN.md)

Python 실행 오버헤드, GIL 경합, 분산 원격 서비스 호출, 프로세스 간 내구성 있는 감독, 또는 브라우저/엣지 실행 요구 때문에 트랙 B(`NEOGRAPH_PLUGIN_ABI_V1` 네이티브 공유 라이브러리 또는 `neograph_engine.grpc`)나 트랙 C(QuickJS `Program` / C++20 / WebAssembly)가 필요할 때 이 가이드를 사용합니다.

## 1. 트랙 B1: `NEOGRAPH_PLUGIN_ABI_V1`로 병목 노드와 도구 오프로드

프로파일링 결과 LangGraph Python 노드나 도구 내부의 CPU 집약적 파싱, 검색 스코어링, 빈번한 도구 호출이 CPython GIL 병목을 일으킨다면 해당 노드/도구만 C, C++, Rust 또는 Zig로 작성한 독립 공유 라이브러리(`.so` / `.dylib` / `.dll`)로 분리하세요.

- 계약은 `<neograph/plugin_abi.h>`(`NEOGRAPH_PLUGIN_ABI_V1`)에 있으며 단일 진입 심볼 `neograph_plugin_entry_v1`을 내보냅니다.
- 플러그인은 NeoGraph C++ 내부에 링크하거나 힙 할당자를 공유하지 않습니다. NeoGraph가 반환된 모든 `neograph_plugin_owned_bytes_v1` 버퍼를 복사한 뒤 `release` 콜백을 최대 1회 호출합니다.
- C ABI 노드에서 `NEOGRAPH_PLUGIN_ERR_INTERRUPT`(`{"reason": "...", "value": ...}`) 또는 `NEOGRAPH_PLUGIN_ERR_AUTHOR_FAILURE`(`{"code": "app.domain_error", "retryable": false}`)를 반환해 체크포인트 중단이나 도메인 실패를 직접 일으킬 수 있습니다.
- 긴 네이티브 루프에서는 `request->cancellation->is_cancel_requested(userdata)`를 폴링하고 타임아웃·협력적 취소 시 `NEOGRAPH_PLUGIN_ERR_CANCELLED`를 반환하세요.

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

C++20 호스트에서는 `neograph::NativePlugin::load()`로 같은 플러그인을 로드하고, `neograph::program::load_plugin_native_control`과 `neograph::program::make_plugin_native_manifest`를 통해 `program_controls`를 `Program`의 `TrustedNative` 바인딩으로 노출할 수 있습니다. C++20 및 무의존성 Rust `cdylib` 템플릿은 [네이티브 C ABI v1 동적 플러그인 예제](../../../examples/native_plugins/README.md)를 참고하세요.

## 2. 트랙 B2: `RemoteGraph` / LangGraph Platform을 `neograph_engine.grpc`로 대체

LangGraph `RemoteGraph` RPC 호출, 원격 체크포인터 또는 외부 마이크로서비스 도구를 이전할 때는 무의존성 `SchemaProvider::grpc` 클라이언트(`neograph_engine.grpc`)를 사용합니다.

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

## 3. 트랙 C1: Supervisor / Swarm 오케스트레이터를 QuickJS `Program`으로 이식

LangGraph Supervisor 또는 Swarm 아키텍처는 비갱신형 비용 상한, 워커 fan-out 중 장애 복구, 실행 도중 코드·토폴로지 업그레이드가 어려울 때가 많습니다. 감독 루프를 `ng.LocalProgramHost`가 호스팅하는 QuickJS ES2023 `Program`(`define()` + 제너레이터 `main(input)`)으로 옮기세요.

- `ng.callCore(name, input, site)`는 크래시 후에도 진행 상태를 잃지 않도록 Core 그래프를 영속적으로 실행합니다.
- `ng.all(cmds, {max_in_flight})`, `ng.race(cmds, ...)`, `ng.quorum(cmds, k, ...)`는 커스텀 `asyncio.gather` 슈퍼바이저를 대체합니다.
- `ng.spawn(binding, input, site)`는 `host.bind_child(...)` 또는 `prepare_child_synthesis(...)`로 바인딩되고 예산이 분할된 자식 Harness를 기동합니다.
- `sqlite_directory=` 또는 `postgres_connection_string=`은 `reconnect(run_id)`와 `reconcile(run_id, ProgramEffectReconciliation.*)`를 활성화하며, `ng.checkpoint(...)` 지점에서 `replace(...)` 또는 `migrate_graph(...)`로 세대 교체가 가능합니다.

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

## 4. 트랙 C2: LangGraph JS / 엣지 워크플로를 WebAssembly(`wasm/neograph.mjs`)로 이식

Node.js, Edge Worker 또는 브라우저에서 `@langchain/langgraph`를 쓰던 JavaScript/TypeScript 앱은 `wasm/neograph.mjs`를 로드합니다. 호스트 `fetch`, 선택적 Node `sqliteStores` 또는 `pgliteStores` 위에서 동일한 C++20 Core + QuickJS `Program` 런타임을 실행합니다.

JS 노드(`nodes`)에서 라우팅 재정의나 fan-out을 반환할 때는 WASM 전용 봉투 형식을 정확히 따르세요: `{ $neographResult: true, writes: [...], command: { goto: 'next_node', updates: [...] }, sends: [{ node: 'worker', input: {...} }] }`.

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

설계 시 다음 두 가지 WebAssembly 런타임 경계를 반드시 명시하세요.

- C++ WebAssembly 런타임에서는 `neograph::NATIVE_PLUGINS_AVAILABLE`이 `false`이며 `neograph::NativePlugin::load()` 호출 시 `NativePluginUnavailable` 예외가 발생합니다. JS(`wasm/neograph.mjs`)의 `ng.capabilities()`는 동적 플러그인 로더 없이 `{ sqlite, programs, jsStores }`만 노출하므로, C/Rust 확장은 정적 링크하거나 HTTP/`fetch`·gRPC 서버 측에 두세요.
- 단독 `ng.compile(...)`은 비동기 수명주기 `hooks`를 지원하지만, 단일 스레드 호스트 펌프 방식의 WebAssembly에서 `ng.programs({ hooks: [...] })`를 호출하면 `RunControl`이 Hook을 동기로 호출하기 때문에 `ProgramBlockingCallRefused`로 실패 시 차단됩니다.
