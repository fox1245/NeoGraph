<!-- neograph-i18n: source=skills/langgraph-to-neograph-migration/references/python-migration.md locale=ja source_sha256=db079a0aefc639d28ecc8826f9057c47063166d48ed349b26b2f4a6ef3e46c5f -->
# Python 高速移植プレイブック（トラック A）

**Languages:** [English](python-migration.md) | [한국어](python-migration.ko.md) | [日本語](python-migration.ja.md) | [简体中文](python-migration.zh-CN.md)

Python のアプリケーションロジックを活かしたまま、LangGraph の実行ランタイムだけを `neograph_engine`（`GraphEngine`、`GraphRegistry`、`SchemaProvider`、`Tool`/`AsyncTool`、永続的な SQLite/PostgreSQL チェックポイントストア）へ置き換える際にこのプレイブックを使用します。

## 1. 状態スキーマ、カスタムリデューサー、分離レジストリ

LangGraph では、`StateGraph(State)` が `TypedDict` の型ヒントと `Annotated[..., reducer]` からチャネルとリデューサーを推論します。NeoGraph では、`schema_version: 1` のトポロジー辞書に `"channels"` を明示し、分離された `GraphRegistry(global_fallback=False)` にカスタム型・リデューサー・条件関数を登録します。なお `ng.validate(definition)` は組み込み・グローバルレジストリに対してコンパイルを行うため、組み込み定義（またはグローバル登録定義）は事前検証でき、スコープ指定された `GraphRegistry` 定義は `GraphEngine.compile(definition, ctx, registry=registry)` で直接検証されます。

```python
import neograph_engine as ng

def add_messages_by_id(current, incoming):
    merged = list(current or [])
    index_by_id = {m["id"]: i for i, m in enumerate(merged) if isinstance(m, dict) and "id" in m}
    for msg in (incoming or []):
        if isinstance(msg, dict) and msg.get("__remove__"):
            target_id = msg.get("id")
            if target_id in index_by_id:
                merged[index_by_id[target_id]] = None
            continue
        if isinstance(msg, dict) and "id" in msg and msg["id"] in index_by_id:
            merged[index_by_id[msg["id"]]] = msg
        else:
            if isinstance(msg, dict) and "id" in msg:
                index_by_id[msg["id"]] = len(merged)
            merged.append(msg)
    return [m for m in merged if m is not None]

class AppendReplyNode(ng.GraphNode):
    def __init__(self, name):
        super().__init__()
        self._name = name

    def get_name(self):
        return self._name

    def run(self, _input):
        return [ng.ChannelWrite("messages", [{"id": "m2", "role": "assistant", "content": "ok"}])]

registry = ng.GraphRegistry(global_fallback=False)
registry.register_reducer("add_messages", add_messages_by_id)
registry.register_type("append_reply", lambda name, _cfg, _ctx: AppendReplyNode(name))
```

センチネル値を使わずに累積チャネルを縮小・置換する場合（LangGraph の `RemoveMessage` 列に相当）は、`ng.ChannelWrite("messages", kept_messages, mode=ng.ChannelWrite.OVERWRITE)` を返します。ただし `llm_call` や `tool_dispatch` が `provider_histories_` のネイティブ リプレイ保護を付与する `"messages"` チャネルでは、組み込みの `"append"` リデューサーを維持する必要があります（メッセージ辞書を新規生成・書き換えするカスタムリデューサーは `"Message reducer cannot manufacture native history"` を送出します）。カスタム ID マージリデューサーや `ChannelWrite.OVERWRITE` は、ポータブルな非 `llm_call` チャネル、またはネイティブ リプレイ保護を意図的に破棄する場合のみ使用してください。

## 2. LLM ノード、ツール、`create_react_agent` ループ

`create_react_agent(model, tools)` は、明示的な 2 ノードループ（`llm_call` -> 条件分岐エッジ `has_tool_calls` -> `tool_dispatch` -> `llm_call` または `ng.END_NODE`）へ変換します。型付きエンドポイント記述子は `SchemaProvider` で渡し、ツールは `ng.Tool` または `ng.AsyncTool` を継承します。

`ng.Tool` と `ng.AsyncTool` のどちらも **同期** メソッド `def execute(self, arguments) -> str` を実装する点に注意してください。`AsyncTool` は呼び出しを `NEOGRAPH_TOOL_THREADS` ワーカースレッドプールへ送出するため、同じターン内の複数ツール呼び出しで GIL を解放する I/O が並列に重なります。

```python
import json
import os
import urllib.request
import neograph_engine as ng
from neograph_engine.llm import SchemaProvider

class FetchSummaryTool(ng.AsyncTool):
    def get_name(self):
        return "fetch_summary"

    def get_definition(self):
        return ng.ChatTool(
            name="fetch_summary",
            description="Fetch a summary resource over HTTP.",
            parameters={
                "type": "object",
                "properties": {"url": {"type": "string"}},
                "required": ["url"],
            },
        )

    def execute(self, arguments):
        with urllib.request.urlopen(arguments["url"], timeout=10) as resp:
            return resp.read(4096).decode("utf-8", errors="replace")

descriptor = ng.load_provider_descriptor(json.dumps({
    "descriptor_version": 1,
    "revision": 1,
    "id": "openai-responses",
    "family": "openai.responses",
    "connection": {
        "base_url": "https://api.openai.com",
        "paths": {"buffered": "/v1/responses", "streaming": "/v1/responses"},
    },
    "bindings": {"model": "model", "messages": "input", "max_output_tokens": "max_output_tokens"},
    "stop_reasons": {
        "completed": "EndTurn",
        "max_output_tokens": "MaxTokens",
        "content_filter": "ContentFilter",
    },
}))
provider = SchemaProvider(
    descriptor,
    options=ng.ProviderRuntimeOptions(api_key=os.environ.get("OPENAI_API_KEY", ""), default_timeout_ms=30_000),
)

controls = ng.ProviderControls()
controls.max_output_tokens = 1024

definition = {
    "schema_version": ng.TOPOLOGY_SCHEMA_VERSION,
    "name": "react_agent",
    "channels": {"messages": {"reducer": "append"}},
    "nodes": {
        "llm": {"type": "llm_call"},
        "tools": {"type": "tool_dispatch"},
    },
    "edges": [
        {"from": ng.START_NODE, "to": "llm"},
        {"from": "tools", "to": "llm"},
    ],
    "conditional_edges": [{
        "from": "llm",
        "condition": "has_tool_calls",
        "routes": {"true": "tools", "false": ng.END_NODE},
    }],
}

report = ng.validate(definition)
if report.has_errors():
    raise RuntimeError(report.summary())

engine = ng.GraphEngine.compile(
    definition,
    ng.NodeContext(
        provider=provider,
        model="gpt-5-mini",
        tools=[FetchSummaryTool()],
        instructions="Answer concisely and verify facts with fetch_summary when needed.",
        provider_controls=controls,
    ),
)
```

ツールクラスを変更せずに実行前に危険なツールを制御するには、エンジンへホスト `ToolGate` を 1 回登録します（`engine.set_tool_gate(...)`）：

```python
def approval_gate(call, gctx):
    if call.name != "fetch_summary":
        return ng.ToolDecision.allow()
    if gctx.resume_value is None:
        return ng.ToolDecision.interrupt(
            "confirm external fetch",
            {"tool": call.name, "arguments": json.loads(call.arguments or "{}")},
        )
    if gctx.resume_value.get("approved"):
        return ng.ToolDecision.allow()
    return ng.ToolDecision.deny("operator rejected fetch")

engine.set_tool_gate(approval_gate)
```

## 3. `Command` ルーティングと `Send` Fan-Out

LangGraph の `Command(goto=..., update=...)` は `ng.Command(goto_node=..., updates=[...])` に対応し、並列 Map-Reduce の `Send(node, payload)` は `GraphNode.run` から `ng.Send` のリストを返す形で移植します。

`ng.Send` のみで起動され静的入力エッジを持たない対象ノードがある場合は、ダミーの静的エッジを追加せず `ng.GraphEngine.compile(..., stderr_notices=False)` を渡してください（静的エッジを追加すると送信元の状態でワーカーがもう 1 回余計に実行されます）。並列ブランチを集約して後続処理へ渡す際は `"barrier"` を使用します。

```python
import neograph_engine as ng

class RouterAndFanOutNode(ng.GraphNode):
    def __init__(self, name):
        super().__init__()
        self._name = name

    def get_name(self):
        return self._name

    def run(self, input):
        items = input.state.get("items") or []
        if not items:
            return ng.Command(
                goto_node="empty_handler",
                updates=[ng.ChannelWrite("status", "nothing_to_process")],
            )
        return [ng.Send("worker", {"item": x}) for x in items]
```

## 4. チェックポイント、`resume_if_exists`、`Store`、HITL 割り込み

1. `SqliteSaver` / `PostgresSaver` は `ng.SqliteCheckpointStore(path, durability=...)` または `ng.PostgresCheckpointStore(conn_str, pool_size=8)` に置き換えます。
2. 永続 `thread_id` 上でマルチターン会話を継続するには、`ng.RunConfig` で `resume_if_exists=True` を指定します（LangGraph と異なり、NeoGraph の `run()` は既定では新規実行になります）。
3. `InMemoryStore` / `BaseStore` は `ng.InMemoryStore()`（または `ng.Store` サブクラス）へ移行し、`engine.set_store(store)` で設定してノード内から `input.ctx.store` 経由で読み書きします。
4. `interrupt(payload)` は `raise ng.NodeInterrupt(payload, reason=...)` に置き換え、再開時の応答は `input.ctx.resume_value` から読み取ります。

```python
import neograph_engine as ng

class ApprovalNode(ng.GraphNode):
    def __init__(self, name):
        super().__init__()
        self._name = name

    def get_name(self):
        return self._name

    def run(self, input):
        answer = input.ctx.resume_value
        if answer is None:
            raise ng.NodeInterrupt({"draft": input.state.get("draft")}, reason="needs_signoff")
        if input.ctx.store is not None:
            input.ctx.store.put(["approvals"], input.ctx.thread_id, {"decision": answer})
        return [ng.ChannelWrite("approved", bool(answer.get("approved")))]

store = ng.SqliteCheckpointStore("checkpoints.sqlite3", durability=ng.CheckpointDurability.PerStep)
mem_store = ng.InMemoryStore()

registry = ng.GraphRegistry(global_fallback=False)
registry.register_type("approval", lambda name, _cfg, _ctx: ApprovalNode(name))
definition = {
    "schema_version": ng.TOPOLOGY_SCHEMA_VERSION,
    "name": "hitl_flow",
    "channels": {
        "draft": {"reducer": "overwrite"},
        "approved": {"reducer": "overwrite"},
    },
    "nodes": {"review": {"type": "approval"}},
    "edges": [
        {"from": ng.START_NODE, "to": "review"},
        {"from": "review", "to": ng.END_NODE},
    ],
}
engine = ng.GraphEngine.compile(definition, ng.NodeContext(), store=store, registry=registry)
engine.set_store(mem_store)

paused = engine.run(ng.RunConfig(thread_id="t-100", input={"draft": "v1"}, resume_if_exists=True))
if paused.interrupted:
    resumed = engine.resume_from(
        ng.RunConfig(thread_id="t-100"),
        paused.checkpoint_id,
        {"approved": True},
        interrupt_id=paused.interrupt_id,
    )
    view = engine.get_state_view("t-100")
    print(view.approved)
```

## 5. ストリーミング、リトライ、Hook、厳密なコンテキスト組み立て

- **LangChain 互換トークンチャンク:** `engine.run_stream(...)` または `engine.run_stream_async(...)` で `ng.StreamMode.TOKENS | ng.StreamMode.UPDATES` と `neograph_engine.message_stream(on_message, on_event=...)` を組み合わせます。
- **リトライと失敗エッジ:** `schema_version: 1` 定義内に `retry_policy`、`node_retry_policies`、`failure_edges`、`failure_exits` を直接記述し、カスタムノード例外に `.code`・`.retryable`・`.public_message` を設定します。
- **必須ライフサイクル Hook:** `ng.HookDefinitionData` を設定して `ng.HookDefinition.create(data)` で不変定義を作成し、`ng.create_hook_runtime([definition], callbacks, journal=ng.SQLiteHookJournal(path))` で構築したランタイムを `engine.set_hook_runtime(runtime)` に設定したうえで、`run` / `run_stream` / `resume` へ `run_id` と `owner_scope` を含む `ng.RunMetadata` を渡します。
- **プレフィックスキャッシュ安定プロンプト（`AssemblyLayout.StableFirst`）:** 独自のメッセージ削減フックの代わりに `ng.RuntimeTurnAssembler(context_store, max_input_tokens, requirements)` を使い、不変コンテキストエポックと必須 Skill/制約アーティファクトを強制します。
