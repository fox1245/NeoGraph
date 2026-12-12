# LangGraph to NeoGraph Concept and API Mapping

**Languages:** [English](concept-mapping.md) | [한국어](concept-mapping.ko.md) | [日本語](concept-mapping.ja.md) | [简体中文](concept-mapping.zh-CN.md)

Use this reference to translate every architectural primitive in a LangGraph Python or JavaScript
application to its exact NeoGraph Core, Native Plugin, gRPC, Program, or WebAssembly counterpart.

## 1. Execution Layers and Track Selection

| Migration Goal | LangGraph Construct | NeoGraph Target Surface | Primary Benefit |
|---|---|---|---|
| Drop-in Python workflow replacement | `StateGraph` + Python node functions | `neograph_engine.GraphEngine` (Track A) | Same Python logic with C++20 Pregel supersteps |
| Eliminate Python GIL in heavy nodes/tools | CPU/IO Python nodes, C/Rust helpers | `NEOGRAPH_PLUGIN_ABI_V1` + `load_native_plugin` (Track B) | Out-of-GIL native execution with SHA-256 verification |
| Replace LangGraph Platform / `RemoteGraph` | HTTP/SDK remote graph invocation | `neograph_engine.grpc` (`sp_grpc`, Track B) | Dependency-free gRPC wire client over HTTP/2 or gRPC-Web |
| Durable multi-agent supervision & budgets | Supervisor / Swarm / long-lived agent loops | `LocalProgramHost` + QuickJS `Program` (Track C) | Atomic CAS journals, lease recovery, nonrenewable budgets |
| Zero-backend / browser / edge execution | `@langchain/langgraph` (JS/TS) | `wasm/neograph.mjs` + `sqliteStores` / `pgliteStores` (Track C) | In-process WebAssembly runtime using host `fetch` |

## 2. State, Channels, and Reducers

| LangGraph Concept | LangGraph API | NeoGraph Equivalent | Behavioral Notes |
|---|---|---|---|
| State schema (`TypedDict` / Pydantic) | `StateGraph(MyState)` | `"channels": {...}` in `schema_version: 1` dict + `StateView` | Channels store JSON values; subclass `ng.StateView` for Pydantic typed reads |
| Last-write-wins field | Plain key `count: int` | `"count": {"reducer": "overwrite"}` | Default reducer; multiple writes in the same superstep apply sequentially in list/completion order (last-writer-wins); static `E5` warns on direct fan-out siblings and `S5` runs with `soundness_check=True` |
| List accumulator (`operator.add`) | `Annotated[list, operator.add]` | `"items": {"reducer": "append"}` | Built-in list concatenation; incoming writes must be JSON arrays |
| Message history (`add_messages`) | `Annotated[list[AnyMessage], add_messages]` | Built-in `append`, or custom ID-merging reducer via `GraphRegistry.register_reducer` on portable channels | Keep built-in `append` on `llm_call` / `tool_dispatch` channels carrying `provider_histories_` native replay custody; custom reducers cannot manufacture/rewrite native entries |
| Delete / rewrite message (`RemoveMessage`) | `RemoveMessage(id=...)` | `ng.ChannelWrite("messages", updated_list, mode=ng.ChannelWrite.OVERWRITE)` | `ChannelWrite.OVERWRITE` replaces the entire channel value, bypassing its reducer (drops `provider_histories_` native replay custody on `llm_call` channels) |
| Ephemeral / per-branch input | `Send(node, payload)` | `ng.Send("target_node", {"key": val})` | `payload` seeds an isolated branch copy without mutating other parallel `Send` branches |
| Read-only state access in node | `state["messages"]` | `input.state.get("messages")` or `input.state.get_messages()` | `GraphState` inside `run(input)` is strictly read-only; emit `ChannelWrite` to update state |

## 3. Graph Topology, Routing, and Joins

| LangGraph Concept | LangGraph API | NeoGraph Equivalent | Behavioral Notes |
|---|---|---|---|
| Graph builder | `StateGraph` + `.compile()` | `schema_version: 1` JSON/dict + `ng.GraphEngine.compile(...)` | Validate before compiling via `ng.validate(definition)` |
| Entry / terminal sentinel | `START`, `END` | `ng.START_NODE` (`"__start__"`), `ng.END_NODE` (`"__end__"`) | Never name a declared node `"__start__"` or `"__end__"` |
| Static edge | `builder.add_edge(a, b)` | `"edges": [{"from": "a", "to": "b"}]` | A node cannot mix a static outgoing edge with a conditional edge (`E13` in Core; `P_CORE_E13` in `ProgramCompiler`) |
| Conditional branch | `builder.add_conditional_edges(a, fn, map)` | `"conditional_edges": [{"from": "a", "condition": "name", "routes": {...}}]` | Register condition on `GraphRegistry.register_condition`; `"default"` handles fallback route |
| Dynamic routing + state update | `Command(goto=..., update=...)` | `ng.Command(goto_node=..., updates=[ng.ChannelWrite(...)])` | Notice keyword names: `goto_node` (not `goto`) and `updates` (list of `ChannelWrite`) |
| Map-reduce dynamic fan-out | Returning `list[Send]` from condition | Returning `list[ng.Send]` (or `ng.NodeResult(sends=...)`) from `GraphNode.run` | Pass `compile(..., stderr_notices=False)` when target nodes have no static incoming edge |
| Fan-in synchronization | Implicit superstep join | `"barrier": {"wait_for": ["branch_a", "branch_b"]}` | Supports disjunctive slots `{"any_of": ["fast", "fallback"]}`; ensure `wait_for` predecessors cannot bypass the join (`E15` / `BarrierStalled`) and wire post-join routes explicitly to `ng.END_NODE` |
| Subgraph node | Compiled `StateGraph` added as node | `"type": "subgraph"` with `definition`, `input_map`, `output_map`, `persistence` on the node object | Node config keys sit flat on the node entry under `schema_version: 1`; `persistence` is `"legacy"`, `"per_invocation"`, `"per_thread"`, or `"stateless"` |

## 4. Persistence, Memory Stores, and Time Travel

| LangGraph Concept | LangGraph API | NeoGraph Equivalent | Behavioral Notes |
|---|---|---|---|
| In-memory checkpointer | `MemorySaver()` | `ng.InMemoryCheckpointStore()` | Per-process checkpoint storage; WASM supports `'memory'` |
| SQLite checkpointer | `SqliteSaver` | `ng.SqliteCheckpointStore(path, durability=...)` | Choose `CheckpointDurability.PerStep` (default `FULL`) or opt-in `AtBarriers`; WASM uses `neograph.sqliteStores` |
| PostgreSQL checkpointer | `PostgresSaver` | `ng.PostgresCheckpointStore(conn_str, pool_size=8)` | Uses `neograph_` schema prefix; WASM supports `neograph.pgliteStores(db)` |
| Remote checkpointer | HTTP checkpointer / RemoteGraph | `ng.grpc.GrpcCheckpointStore(options)` | Supports monotonic write fences (`supports_write_fence()`, `raise_fence(owner_scope, run_id, min_fence)`, `load_fence(owner_scope, run_id)`) |
| Multi-turn thread continuation | Passing `{"configurable": {"thread_id": "t1"}}` | `ng.RunConfig(thread_id="t1", input=..., resume_if_exists=True)` | `resume_if_exists` defaults to `False` (fresh start) unless explicitly set `True` |
| Cross-thread long-term memory | `InMemoryStore` / `BaseStore` | `ng.InMemoryStore` / subclass `ng.Store` + `engine.set_store(store)` | Nodes access via `input.ctx.store` (`get`, `put`, `search`, `delete_item`, `list_namespaces`) |
| Inspect / update / replay history | `get_state`, `update_state`, `get_state_history` | `engine.get_state`, `engine.get_state_view`, `engine.update_state`, `engine.get_state_history`, `engine.fork` | Time-travel branches create a new `thread_id` anchored to a prior `checkpoint_id` |

## 5. Human-in-the-Loop (HITL) and Interrupts

| LangGraph Concept | LangGraph API | NeoGraph Equivalent | Behavioral Notes |
|---|---|---|---|
| Static breakpoint | `compile(interrupt_before=["n"])` | Top-level `"interrupt_before": ["n"]` / `"interrupt_after": ["n"]` | Checkpoints state immediately before/after `"n"` runs |
| Dynamic in-node pause | `answer = interrupt(payload)` | `raise ng.NodeInterrupt(payload, reason=...)` (WASM: `throw new GraphInterrupt(...)`) | Re-enters only the paused node/branch; check `input.ctx.resume_value is None` |
| Resume run with human answer | `graph.invoke(Command(resume=val), config)` | `engine.resume(thread_id, val)` / `engine.resume_from(ng.RunConfig(thread_id=thread_id), ckpt_id, val, interrupt_id=...)` | `input.ctx.resume_value` is scoped exclusively to the answered node in that step |
| Tell `NodeInterrupt` apart from gate | Implicit in node return value | `input.ctx.resume_interrupt_id` | Empty/`None` when approving `interrupt_before`; matches `interrupt_id` for `NodeInterrupt` |
| Uncertain external tool/effect pause | Manual idempotency logic | `SQLiteToolEffectBroker` or `Program` `pending_effect` + `reconcile(...)` | Two-step settlement (`Unknown` -> `Completed` / `Failed`) without re-executing committed side effects |

## 6. Providers, Agents, Tools, and Execution Controls

| LangGraph Concept | LangGraph API | NeoGraph Equivalent | Behavioral Notes |
|---|---|---|---|
| LLM model wrapper | `ChatOpenAI(...)` / `init_chat_model(...)` | `load_provider_descriptor` + `SchemaProvider` + `NodeContext` | Credentials live in `ProviderRuntimeOptions`, separate from versioned descriptors |
| Model call node / ReAct agent | `create_react_agent(model, tools)` | Built-in `llm_call` -> conditional `has_tool_calls` -> `tool_dispatch` | Explicit 2-node loop gives full control over tool gates, caches, and retry policies |
| Endpoint calls (embed, rerank, speak) | Custom wrapper nodes | Built-in `embed`, `rerank`, `moderate`, `decide`, `speak`, `transcribe`, `translate`, `image_generate`, `image_edit`, `job_submit`, `job_collect` | Dispatched through the same SchemaProvider HTTP/2 client and budget ledger |
| Python sync / async tools | `@tool def` / `@tool async def` | `ng.Tool` or `ng.AsyncTool` (`def execute(self, arguments) -> str`) | Both override synchronous `execute`; `AsyncTool` runs on `NEOGRAPH_TOOL_THREADS` worker pool so GIL-releasing I/O overlaps |
| Native C/C++/Rust tools & nodes | `ctypes` / CFFI / PyO3 custom glue | `ng.load_native_plugin` (`NEOGRAPH_PLUGIN_ABI_V1`, `<neograph/plugin_abi.h>`) | Allocator-isolated (`release` callback), SHA-256 verified, module-lease quiesced (`NATIVE_PLUGINS_AVAILABLE`) |
| MCP tools | `langchain-mcp-adapters` | Native `MCPClient` / `MCPTool` (`neomcp` / Python `neograph_engine.mcp`) | Shares `Tool*` identity with `ToolExecutionPolicy` and `SQLiteToolEffectBroker` |
| Tool intercept / policy | Tool wrapper or `interrupt()` inside tool | `engine.set_tool_gate(...)` (`ToolDecision.allow/deny/interrupt`) + `ToolExecutionPolicy` | Supports argument rewriting without model visibility, plus `KeyedExclusive` / `SingleFlight` concurrency |

## 7. Streaming, Retries, Context Governance, and Multi-Agent Patterns

| LangGraph Concept | LangGraph API | NeoGraph Equivalent | Behavioral Notes |
|---|---|---|---|
| Stream modes | `stream_mode=["updates", "messages", "values"]` | `ng.StreamMode.UPDATES \| TOKENS \| VALUES \| EVENTS \| DEBUG` | Wrap callback with `ng.message_stream` for LangChain-shaped message chunks |
| Per-node retries & fallbacks | `RetryPolicy` / try-except fallback edges | `retry_policy`, `node_retry_policies` (with `attempt_timeout_ms`), `failure_edges`, `failure_exits` | Exception attributes (`code`, `retryable`, `public_message`) drive deterministic `failure_edges` |
| Prompt trimming / summarization | `trim_messages` / `before_model` hooks | `RuntimeTurnAssembler` + `AssemblyLayout.StableFirst` + `StrictRuntimeProfile` | Preserves KV-cache prefix stability while bounding token window cleanly |
| Lifecycle audit & compliance | Custom callbacks | `HookDefinition` (`BlockingMandatory` + `FailClosed`) + `SQLiteHookJournal` | Blocks boundary progression if mandatory audit hooks fail |
| Supervisor / Swarm / Multi-agent | Nested graphs or handoff `Command`s | Single Core `subgraph`/`Send` OR `LocalProgramHost` QuickJS `Program` (`ng.all`/`ng.race`/`ng.quorum`/`ng.spawn`) | Use `Program` when child budgets, atomic CAS recovery, live `replace`, or child synthesis are needed |
| Server / Protocol adapters | LangGraph Server / HTTP SSE | Python `ProtocolHostAdapter` (A2A / ACP SDKs), C++-only `MCPServer`/`A2AServer`/`ACPServer`, `GrpcGraphClient` | Preserves HITL `input-required` and cooperative cancellation end-to-end |

## Further Reading

- [Core Concepts](../../../docs/concepts.md)
- [Python Binding Guide](../../../docs/python-binding.md)
- [Strict Runtime Interposition](../../../docs/STRICT_RUNTIME_INTERPOSITION.md)
- [Native C ABI v1 Dynamic Plugin Examples](../../../examples/native_plugins/README.md)
