<!-- neograph-i18n: source=skills/langgraph-to-neograph-migration/references/python-migration.md locale=zh-CN source_sha256=db079a0aefc639d28ecc8826f9057c47063166d48ed349b26b2f4a6ef3e46c5f -->
# Python 快速迁移手册（路径 A）

**Languages:** [English](python-migration.md) | [한국어](python-migration.ko.md) | [日本語](python-migration.ja.md) | [简体中文](python-migration.zh-CN.md)

当你想保留现有的 Python 业务逻辑，同时将 LangGraph 运行时替换为 `neograph_engine`（`GraphEngine`、`GraphRegistry`、`SchemaProvider`、`Tool`/`AsyncTool` 以及持久化 SQLite/PostgreSQL 检查点存储）时，请按本手册操作。

## 1. 状态模式、自定义归约器与隔离注册表

在 LangGraph 中，`StateGraph(State)` 通过 `TypedDict` 类型注解和 `Annotated[..., reducer]` 推导通道与归约器。在 NeoGraph 中，需要在 `schema_version: 1` 的拓扑字典里显式声明 `"channels"`，并在隔离的 `GraphRegistry(global_fallback=False)` 上注册自定义节点类型、归约器和条件函数。注意 `ng.validate(definition)` 针对内置/全局注册表执行预编译检查，因此内置定义或全局注册定义可直接调用 `ng.validate(definition)` 预检，而作用域限定的 `GraphRegistry` 定义会在 `GraphEngine.compile(definition, ctx, registry=registry)` 时直接验证。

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

若需不使用哨兵载荷直接缩减或替换累加通道（对应 LangGraph 的 `RemoveMessage` 序列），请返回 `ng.ChannelWrite("messages", kept_messages, mode=ng.ChannelWrite.OVERWRITE)`。但请注意：对于由 `llm_call` 或 `tool_dispatch` 写入并持有 `provider_histories_` 原生重放监护权的 `"messages"` 通道，必须保留内置 `"append"` 归约器（新建或改写消息字典的自定义归约器会抛出 `"Message reducer cannot manufacture native history"`）。请仅在不含原生重放监护权的便携通道或显式放弃原生重放时使用自定义 ID 合并归约器或 `ChannelWrite.OVERWRITE`。

## 2. LLM 节点、工具与 `create_react_agent` 循环

将 `create_react_agent(model, tools)` 替换为显式双节点循环（`llm_call` -> 条件边 `has_tool_calls` -> `tool_dispatch` -> `llm_call` 或 `ng.END_NODE`）。通过 `SchemaProvider` 提供类型化的端点描述符，并继承 `ng.Tool` 或 `ng.AsyncTool`。

需要注意 `ng.Tool` 与 `ng.AsyncTool` 都实现**同步**方法 `def execute(self, arguments) -> str`；`AsyncTool` 会把调用派发到 `NEOGRAPH_TOOL_THREADS` 线程池，从而在同一轮多个工具调用中让释放 GIL 的 IO 操作并发重叠执行。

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

如果需要在不改动工具类的前提下于执行前拦截高危工具，请在引擎上注册一次宿主 `ToolGate`（`engine.set_tool_gate(...)`）：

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

## 3. `Command` 路由与 `Send` Fan-Out

LangGraph 的 `Command(goto=..., update=...)` 对应 `ng.Command(goto_node=..., updates=[...])`；并行 Map-Reduce 的 `Send(node, payload)` 对应在 `GraphNode.run` 中返回 `ng.Send` 对象列表。

当目标节点仅通过 `ng.Send` 触发而没有静态入边时，请向 `ng.GraphEngine.compile(..., stderr_notices=False)` 传参，切勿添加占位静态边（静态边会导致该工作节点额外用发送方的状态再执行一次）。多个并行分支汇聚给下游聚合节点时请使用 `"barrier"`。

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

## 4. 检查点、`resume_if_exists`、`Store` 与 HITL 中断

1. 用 `ng.SqliteCheckpointStore(path, durability=...)` 或 `ng.PostgresCheckpointStore(conn_str, pool_size=8)` 替换 `SqliteSaver` / `PostgresSaver`。
2. 在持久化 `thread_id` 上延续多轮对话时，需在 `ng.RunConfig` 中设置 `resume_if_exists=True`（与 LangGraph 不同，NeoGraph 的 `run()` 默认按新运行启动）。
3. 用 `ng.InMemoryStore()`（或继承 `ng.Store`）替换 `InMemoryStore` / `BaseStore`，通过 `engine.set_store(store)` 挂载并在节点中通过 `input.ctx.store` 读写。
4. 用 `raise ng.NodeInterrupt(payload, reason=...)` 替换 `interrupt(payload)`，并从 `input.ctx.resume_value` 读取人工答复。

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

## 5. 流式输出、重试、Hook 与严格上下文组装

- **LangChain 兼容 Token 分片：** 在 `engine.run_stream(...)` 或 `engine.run_stream_async(...)` 中结合使用 `ng.StreamMode.TOKENS | ng.StreamMode.UPDATES` 与 `neograph_engine.message_stream(on_message, on_event=...)`。
- **重试与失败跳转边：** 在 `schema_version: 1` 定义中直接声明 `retry_policy`、`node_retry_policies`、`failure_edges` 和 `failure_exits`；自定义节点异常可附加 `.code`、`.retryable` 与 `.public_message` 属性。
- **强制生命周期 Hook：** 先填充 `ng.HookDefinitionData` 并调用 `ng.HookDefinition.create(data)` 创建不可变定义，再通过 `ng.create_hook_runtime([definition], callbacks, journal=ng.SQLiteHookJournal(path))` 构建运行时并传入 `engine.set_hook_runtime(runtime)`，同时向 `run` / `run_stream` / `resume` 传入填有 `run_id` 与 `owner_scope` 的 `ng.RunMetadata`。
- **前缀缓存稳定的提示词组装（`AssemblyLayout.StableFirst`）：** 使用 `ng.RuntimeTurnAssembler(context_store, max_input_tokens, requirements)` 替代临时裁剪钩子，以强制不可变上下文纪元及必需的 Skill/约束工件。
