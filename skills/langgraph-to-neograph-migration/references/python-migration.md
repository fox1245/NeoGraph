# Python Fast Port Playbook (Track A)

**Languages:** [English](python-migration.md) | [한국어](python-migration.ko.md) | [日本語](python-migration.ja.md) | [简体中文](python-migration.zh-CN.md)

Use this playbook when keeping Python application logic while replacing LangGraph's execution
runtime with `neograph_engine` (`GraphEngine`, `GraphRegistry`, `SchemaProvider`, `Tool`/`AsyncTool`,
and durable SQLite/PostgreSQL checkpoint stores).

## 1. State Schema, Custom Reducers, and Isolated Registry

In LangGraph, `StateGraph(State)` infers channels and reducers from `TypedDict` type hints and
`Annotated[..., reducer]`. In NeoGraph, declare `channels` explicitly in a `schema_version: 1`
topology dict and register custom types, reducers, and conditions on an isolated
`GraphRegistry(global_fallback=False)`. Note that `ng.validate(definition)` compiles against the
global/built-in registries, so built-in definitions (or globally registered nodes/reducers) can be
pre-checked with `ng.validate(definition)`, whereas scoped `GraphRegistry` definitions validate
directly in `GraphEngine.compile(definition, ctx, registry=registry)`.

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

When shrinking or replacing an accumulating channel without sentinel payloads (analogous to
LangGraph `RemoveMessage` sequences), emit `ng.ChannelWrite("messages", kept_messages, mode=ng.ChannelWrite.OVERWRITE)`.
Note: keep the built-in `"append"` reducer on `"messages"` channels driven by `llm_call` or
`tool_dispatch`, which attach `provider_histories_` native replay custody (custom reducers that
manufacture or edit message dicts throw `"Message reducer cannot manufacture native history"`).
Reserve custom ID-merging reducers and `ChannelWrite.OVERWRITE` for portable non-`llm_call` channels
unless explicitly dropping native replay custody.

## 2. LLM Nodes, Tools, and `create_react_agent` Loops

Replace `create_react_agent(model, tools)` with an explicit two-node loop (`llm_call` ->
conditional edge `has_tool_calls` -> `tool_dispatch` -> `llm_call` or `ng.END_NODE`). Supply
typed endpoint descriptors through `SchemaProvider`, and subclass `ng.Tool` or `ng.AsyncTool`.

Note that both `ng.Tool` and `ng.AsyncTool` implement a **synchronous** `def execute(self, arguments) -> str`;
`AsyncTool` dispatches calls onto the `NEOGRAPH_TOOL_THREADS` worker pool so GIL-releasing I/O overlaps across
multiple tool calls in the same turn.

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

To gate dangerous tools before execution without modifying tool classes, register a host
`ToolGate` once on the engine (`engine.set_tool_gate(...)`):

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

## 3. `Command` Routing and `Send` Fan-Out

LangGraph's `Command(goto=..., update=...)` maps to `ng.Command(goto_node=..., updates=[...])`, and
parallel map-reduce `Send(node, payload)` returns a list of `ng.Send` instances from `GraphNode.run`.

When a target node has no static incoming edge because it is reached solely via `ng.Send`, pass
`stderr_notices=False` to `ng.GraphEngine.compile(...)` instead of adding a dummy static edge (a
static edge would invoke the worker a second time with the sender's state). Use a `"barrier"` when
converging parallel branches before downstream aggregation.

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

## 4. Checkpoints, `resume_if_exists`, `Store`, and HITL Interrupts

1. Replace `SqliteSaver` / `PostgresSaver` with `ng.SqliteCheckpointStore(path, durability=...)` or
   `ng.PostgresCheckpointStore(conn_str, pool_size=8)`.
2. For multi-turn conversations on a persistent `thread_id`, set `resume_if_exists=True` in `ng.RunConfig`
   (unlike LangGraph, NeoGraph starts fresh on `run()` unless `resume_if_exists=True`).
3. Replace `InMemoryStore` / `BaseStore` with `ng.InMemoryStore()` (or subclass `ng.Store`), attach via
   `engine.set_store(store)`, and read/write via `input.ctx.store` inside nodes.
4. Replace `interrupt(payload)` with `raise ng.NodeInterrupt(payload, reason=...)` and read back answers
   from `input.ctx.resume_value`.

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

## 5. Streaming, Retries, Hooks, and Strict Context Assembly

- **LangChain-compatible token chunks:** Combine `ng.StreamMode.TOKENS | ng.StreamMode.UPDATES` with
  `neograph_engine.message_stream(on_message, on_event=...)` in `engine.run_stream(...)` or
  `engine.run_stream_async(...)`.
- **Retries and failure edges:** Declare `retry_policy`, `node_retry_policies`, `failure_edges`, and
  `failure_exits` directly in the `schema_version: 1` definition; custom node exceptions can attach
  `.code`, `.retryable`, and `.public_message`.
- **Mandatory lifecycle Hooks:** Populate `ng.HookDefinitionData`, create an immutable definition
  via `ng.HookDefinition.create(data)`, build a runtime with
  `ng.create_hook_runtime([definition], callbacks, journal=ng.SQLiteHookJournal(path))`, and attach
  it via `engine.set_hook_runtime(runtime)`, passing a populated `ng.RunMetadata(run_id=..., owner_scope=...)`
  to `run` / `run_stream` / `resume`.
- **Prefix-cache-stable prompts (`AssemblyLayout.StableFirst`):** Replace ad-hoc message trimming hooks
  with `ng.RuntimeTurnAssembler(context_store, max_input_tokens, requirements)` when enforcing
  immutable context epochs and required Skill/constraint artifacts.
