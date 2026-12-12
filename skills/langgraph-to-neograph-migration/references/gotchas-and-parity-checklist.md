# Migration Gotchas and Behavioral Parity Checklist

**Languages:** [English](gotchas-and-parity-checklist.md) | [한국어](gotchas-and-parity-checklist.ko.md) | [日本語](gotchas-and-parity-checklist.ja.md) | [简体中文](gotchas-and-parity-checklist.zh-CN.md)

Audit every migrated graph against the ten behavioral differences below and execute the parity test
matrix before switching production traffic from LangGraph to NeoGraph.

## 1. Common Migration Traps

1. **`add_messages` vs built-in `append` (and native `provider_histories_` custody):** NeoGraph's
   built-in `"append"` reducer always concatenates arrays. If your LangGraph code relies on message
   `id` upsert/replacement or `RemoveMessage(id=...)`, register a custom `"add_messages"` reducer on
   `GraphRegistry` or rewrite the channel with `ng.ChannelWrite("messages", updated_list, mode=ng.ChannelWrite.OVERWRITE)`.
   **Boundary:** Keep built-in `"append"` on `"messages"` channels written by `llm_call` or
   `tool_dispatch`: those nodes attach `provider_histories_` native replay custody, so a custom
   reducer that manufactures or rewrites message dicts throws `"Message reducer cannot manufacture native history"`
   and splitting an atomic native replay group throws `"Message retention split a native replay group"`.
   Use custom reducers or `ChannelWrite.OVERWRITE` on portable non-`llm_call` channels unless
   explicitly dropping native replay custody.
2. **Pydantic and non-JSON state values:** Channels must contain JSON-serializable values. Convert
   Pydantic models via `.model_dump()` before returning `ChannelWrite`, and use `ng.StateView` /
   `engine.get_state_view(thread_id, model=...)` when you want typed attribute access on read.
3. **Strict `schema_version: 1` layout and `ng.validate()` scope:** Under `schema_version: 1`, node
   configuration keys live flat inside each `"nodes": {"my_node": {"type": "...", ...}}` object
   rather than a nested `"config"` key, and unknown top-level/channel/edge keys are rejected. Also
   remember that `ng.validate(definition)` checks against built-in/global registries; topologies
   using a scoped `GraphRegistry(global_fallback=False)` validate directly in
   `ng.GraphEngine.compile(..., registry=registry)`.
4. **`RunConfig.resume_if_exists` defaults to `False`:** In LangGraph, passing the same `thread_id`
   automatically continues from the latest checkpoint. In NeoGraph, `RunConfig` starts a fresh run
   by default (`resume_if_exists=False`); set `resume_if_exists=True` explicitly for multi-turn threads.
5. **`NodeInterrupt` re-entry idempotency and `resume_from` signature:** When a node raises
   `NodeInterrupt`, re-entering the node on resume re-runs its body from the top. Place irreversible
   side effects in a preceding committed node or mediate them via `SQLiteToolEffectBroker` (or guard
   a single-interrupt node carefully — note an outer `ToolGate` resume delivers a non-`None`
   `resume_value` with `resume_interrupt_id is None`). Also remember:
   - `input.ctx.resume_value` is delivered ONLY to the answered node or `Send` branch in the resumed step.
   - `input.ctx.resume_interrupt_id` is empty/`None` for `interrupt_before` approvals and matches
     `interrupt_id` for `NodeInterrupt`.
   - `engine.resume(thread_id, value)` takes `thread_id: str`, whereas
     `engine.resume_from(ng.RunConfig(thread_id=thread_id), checkpoint_id, value, interrupt_id=...)`
     takes `RunConfig` as its first argument.
6. **`AsyncTool` uses synchronous `def execute` on a worker thread pool:** Never write `async def execute`
   on a Python `ng.AsyncTool`. Write synchronous `def execute(self, arguments) -> str`; the runtime
   runs it on the `NEOGRAPH_TOOL_THREADS` pool so GIL-releasing I/O overlaps across sibling tool calls.
   Keep `self` stateless or thread-safe.
7. **`Command` parameter names across Python and WASM:** In Python, write
   `ng.Command(goto_node="next", updates=[ng.ChannelWrite(...)])` (`goto_node` and `list[ChannelWrite]`,
   not `goto` / dict). In WASM JavaScript nodes, return `{ $neographResult: true, command: { goto: 'next', updates: [...] }, sends: [{ node: 'worker', input: {...} }] }`.
8. **Reachability lints on `Send` nodes, `BarrierStalled`, and retries/timeouts:** Do NOT add a dummy
   static edge to quiet lint warnings on a node reached only via `ng.Send` — a static edge causes an
   unwanted extra invocation with the sender's state; instead pass `stderr_notices=False` to
   `compile(...)`. For `"barrier": {"wait_for": [...]}` fan-in joins, `RunStatus.BarrierStalled`
   happens when a predecessor can take a bypass route (conditional branch or failure edge) around the
   join (`E15` / `E17`); separately, ensure post-join routes reach `ng.END_NODE` explicitly to avoid
   dangling-node errors (`E9` / `E11`).
9. **Retries, failure edges, timeouts, and budgets:** Declare top-level `retry_policy`,
   `node_retry_policies` (putting `attempt_timeout_ms` inside `node_retry_policies.<node>`, never at
   top level where `additionalProperties: false` rejects it), `failure_edges`, and `failure_exits`
   explicitly; poll `input.ctx.cancel_token.is_cancelled()` in blocking Python nodes; configure
   wall-time deadlines via `RunMetadata.set_timeout_ms(...)` and model token caps via
   `RunConfig.model_token_budget` (or `ProgramRunBudget`).
10. **Detached `ProviderControls` records and nullable `UsageCount`:** Properties such as
    `controls.provider`, `controls.chat.reasoning`, and `routing.max_price` return detached copies:
    mutate the object and assign it back to the property (`controls.provider = routing`). Similarly,
    check `count is not None` before reading `count.value` because `0` is valid reported usage while
    `None` means unknown.

## 2. Six-Part Behavioral Parity Test Matrix

| Parity Dimension | Verification Scenario | Pass Criterion |
|---|---|---|
| Deterministic state & reducers | Feed identical inputs into LangGraph and NeoGraph across linear and branching routes | Identical final channel values (and `add_messages` ID upsert/delete behavior) |
| Multi-turn `thread_id` persistence | Run two sequential turns on `SqliteCheckpointStore` / `PostgresCheckpointStore` with `resume_if_exists=True` and restart process | Prior turns survive restart; turn 2 appends onto turn 1 state |
| HITL interrupt, resume, and `fork` | Trigger both `interrupt_before` and `NodeInterrupt`, resume with negative and positive answers, then `fork` from a historical `checkpoint_id` | Pre-interrupt work is not double-applied; `resume_value` scopes correctly; fork diverges cleanly |
| `Send` fan-out & barrier join | Fan out N isolated `Send` payloads converged by `"barrier": {"wait_for": [...]}` | All N payloads processed independently without cross-branch contamination; join ends at `__end__` |
| Error, retry, timeout, and cancel | Inject transient failures, `.code` domain failures (`failure_edges`), `attempt_timeout_ms`, and `cancel_token.cancel()` | Retries respect backoff; `failure_edges` route cleanly; timeout/cancel aborts cooperatively |
| Streaming & tool gate parity | Stream `TOKENS \| UPDATES` via `message_stream`, plus `ToolGate` (`allow` rewrite, `deny`, `interrupt`) | Frontend chunks match expected token deltas; denied tools never invoke `execute` |

## 3. Cutover Checklist

- [ ] `ng.validate(definition)` reports zero errors (and scoped `GraphRegistry` compiles cleanly).
- [ ] All credentials reside solely in `ProviderRuntimeOptions` (never inside descriptors, graphs, or logs).
- [ ] Any loaded C ABI v1 native plugins (`NEOGRAPH_PLUGIN_ABI_V1`) pin `expected_sha256` with `require_sha256=True`.
- [ ] All six parity dimensions above executed and passed against golden outputs before cutover.
