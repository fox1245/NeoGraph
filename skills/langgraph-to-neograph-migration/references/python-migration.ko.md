<!-- neograph-i18n: source=skills/langgraph-to-neograph-migration/references/python-migration.md locale=ko source_sha256=db079a0aefc639d28ecc8826f9057c47063166d48ed349b26b2f4a6ef3e46c5f -->
# Python 빠른 이식 플레이북 (트랙 A)

**Languages:** [English](python-migration.md) | [한국어](python-migration.ko.md) | [日本語](python-migration.ja.md) | [简体中文](python-migration.zh-CN.md)

이 플레이북은 Python 애플리케이션 로직을 유지하면서 LangGraph 실행 런타임만 `neograph_engine`(`GraphEngine`, `GraphRegistry`, `SchemaProvider`, `Tool`/`AsyncTool`, 영속 SQLite/PostgreSQL 체크포인트 저장소)으로 교체할 때 사용합니다.

## 1. 상태 스키마, 커스텀 리듀서 및 격리 레지스트리

LangGraph에서는 `StateGraph(State)`가 `TypedDict` 타입 힌트와 `Annotated[..., reducer]`에서 채널과 리듀서를 추론합니다. NeoGraph에서는 `schema_version: 1` 토폴로지 딕셔너리에 `"channels"`를 명시하고 격리된 `GraphRegistry(global_fallback=False)`에 커스텀 타입, 리듀서, 조건 함수를 등록합니다. `ng.validate(definition)`는 내장/전역 레지스트리를 기준으로 컴파일하므로 내장 노드 정의(또는 전역 등록 정의)는 사전 검증할 수 있으며, 스코프가 지정된 `GraphRegistry` 정의는 `GraphEngine.compile(definition, ctx, registry=registry)`에서 직접 검증됩니다.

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

센티넬 페이로드 없이 누적 채널을 축소하거나 교체할 때(LangGraph `RemoveMessage` 시퀀스에 해당)는 `ng.ChannelWrite("messages", kept_messages, mode=ng.ChannelWrite.OVERWRITE)`를 반환합니다. 단, `llm_call`이나 `tool_dispatch`가 `provider_histories_` 네이티브 재생(replay) 보관권을 기록하는 `"messages"` 채널에서는 내장 `"append"` 리듀서를 유지해야 합니다(메시지 딕셔너리를 새로 만들거나 수정하는 커스텀 리듀서는 `"Message reducer cannot manufacture native history"` 오류를 발생시킵니다). 커스텀 ID 병합 리듀서와 `ChannelWrite.OVERWRITE`는 포터블 비-`llm_call` 채널이나 네이티브 재생(replay) 보관권을 의도적으로 포기하는 경우에만 사용하세요.

## 2. LLM 노드, 도구 및 `create_react_agent` 루프

`create_react_agent(model, tools)`는 명시적 2-노드 루프(`llm_call` -> 조건부 엣지 `has_tool_calls` -> `tool_dispatch` -> `llm_call` 또는 `ng.END_NODE`)로 바꿉니다. 타입이 지정된 엔드포인트 디스크립터는 `SchemaProvider`로 전달하고, 도구는 `ng.Tool` 또는 `ng.AsyncTool`을 상속합니다.

`ng.Tool`과 `ng.AsyncTool` 모두 **동기** 메서드 `def execute(self, arguments) -> str`를 구현한다는 점에 유의하세요. `AsyncTool`은 호출을 `NEOGRAPH_TOOL_THREADS` 워커 풀에 디스패치하여 동일 턴의 여러 도구 호출에서 GIL 해제 I/O가 중첩되도록 합니다.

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

도구 클래스를 수정하지 않고 실행 전에 위험한 도구를 제어하려면 엔진에 호스트 `ToolGate`를 한 번 등록하세요(`engine.set_tool_gate(...)`):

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

## 3. `Command` 라우팅 및 `Send` Fan-Out

LangGraph의 `Command(goto=..., update=...)`는 `ng.Command(goto_node=..., updates=[...])`에 대응하며, 병렬 Map-Reduce `Send(node, payload)`는 `GraphNode.run`에서 `ng.Send` 리스트를 반환하는 방식으로 옮깁니다.

`ng.Send`로만 호출되어 정적 유입 엣지가 없는 대상 노드의 경우, 더미 정적 엣지를 추가하지 말고 `ng.GraphEngine.compile(..., stderr_notices=False)`를 전달하세요(정적 엣지를 추가하면 워커가 송신자 상태로 한 번 더 실행됩니다). 병렬 분기를 수렴해 후속 집계를 수행할 때는 `"barrier"`를 사용하세요.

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

## 4. 체크포인트, `resume_if_exists`, `Store` 및 HITL 인터럽트

1. `SqliteSaver` / `PostgresSaver`는 `ng.SqliteCheckpointStore(path, durability=...)` 또는 `ng.PostgresCheckpointStore(conn_str, pool_size=8)`로 대체합니다.
2. 영속 `thread_id`로 멀티턴 대화를 이어가려면 `ng.RunConfig`에 `resume_if_exists=True`를 설정하세요(LangGraph와 달리 NeoGraph `run()`은 기본값이 새로 시작입니다).
3. `InMemoryStore` / `BaseStore`는 `ng.InMemoryStore()`(또는 `ng.Store` 서브클래스)로 대체하여 `engine.set_store(store)`로 연결하고, 노드 내부에서 `input.ctx.store`로 읽고 씁니다.
4. `interrupt(payload)`는 `raise ng.NodeInterrupt(payload, reason=...)`로 바꾸고, `input.ctx.resume_value`에서 응답을 읽습니다.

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

## 5. 스트리밍, 재시도, Hook 및 엄격한 컨텍스트 조립

- **LangChain 호환 토큰 청크:** `engine.run_stream(...)` 또는 `engine.run_stream_async(...)`에서 `ng.StreamMode.TOKENS | ng.StreamMode.UPDATES`와 `neograph_engine.message_stream(on_message, on_event=...)`를 결합합니다.
- **재시도 및 실패 엣지:** `schema_version: 1` 정의에 `retry_policy`, `node_retry_policies`, `failure_edges`, `failure_exits`를 직접 선언하며, 커스텀 노드 예외에는 `.code`, `.retryable`, `.public_message` 속성을 달 수 있습니다.
- **필수 수명주기 Hook:** `ng.HookDefinitionData`를 채운 뒤 `ng.HookDefinition.create(data)`로 정의를 생성하고, `ng.create_hook_runtime([definition], callbacks, journal=ng.SQLiteHookJournal(path))`로 런타임을 만들어 `engine.set_hook_runtime(runtime)`으로 연결하세요. 실행 시에는 `run_id`와 `owner_scope`가 채워진 `ng.RunMetadata`를 `run` / `run_stream` / `resume`에 전달합니다.
- **프리픽스 캐시 안정 프롬프트(`AssemblyLayout.StableFirst`):** 임의의 메시지 트리밍 훅 대신 `ng.RuntimeTurnAssembler(context_store, max_input_tokens, requirements)`를 사용해 불변 컨텍스트 에포크와 필수 Skill/제약 아티팩트를 강제합니다.
