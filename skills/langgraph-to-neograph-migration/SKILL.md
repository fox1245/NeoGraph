---
name: langgraph-to-neograph-migration
description: Migrate Python or JavaScript/TypeScript LangGraph applications (`StateGraph`, `add_messages`, `Send`, `Command`, `interrupt`, checkpointers, `BaseStore`, `ToolNode`, subgraphs, streaming, Multi-Agent Supervisor/Swarm, and `RemoteGraph`) to NeoGraph Core, C ABI v1 native plugins, `sp_grpc`, QuickJS `Program`, or WebAssembly.
---

# LangGraph to NeoGraph migration

Migrate an existing LangGraph codebase to NeoGraph while preserving state transitions,
human-in-the-loop pause/resume semantics, concurrency boundaries, and durable execution guarantees.
NeoGraph splits graph supersteps (`GraphEngine` / Core) from durable orchestration
(`ProgramRuntime` / QuickJS) and typed provider contracts (`SchemaProvider`); pick the lightest
target layer that satisfies the workload instead of over-porting.

Always load **only** the reference document(s) needed for the active migration track:

- **1:1 concept, state, control-flow, persistence, tool, and protocol map:** always read
  [concept-mapping.md](references/concept-mapping.md) first.
- **Track A — Python fast port (`neograph_engine`):** read
  [python-migration.md](references/python-migration.md). Keeps Python domain nodes/tools while
  replacing the runtime with NeoGraph Core (`GraphEngine`, `GraphRegistry`, `SchemaProvider`,
  `Tool`/`AsyncTool`, `SqliteCheckpointStore`/`PostgresCheckpointStore`).
- **Track B — Hybrid native offload (`NEOGRAPH_PLUGIN_ABI_V1` / `sp_grpc`):** read
  [python-migration.md](references/python-migration.md) and
  [native-and-program-migration.md](references/native-and-program-migration.md). Keeps Python
  orchestration or ports hot-path nodes/tools to C/C++/Rust shared libraries
  (`load_native_plugin`) or remote `neograph_engine.grpc` services.
- **Track C — Full C++20 / QuickJS `Program` / WebAssembly port:** read
  [native-and-program-migration.md](references/native-and-program-migration.md). Converts
  multi-agent workflows, supervisor loops, or JS/edge agents into durable QuickJS `Program`s,
  native C++20 graphs, or `neograph.mjs` WebAssembly modules.
- **Semantic traps and parity verification:** read
  [gotchas-and-parity-checklist.md](references/gotchas-and-parity-checklist.md) before declaring
  migration complete.

## Five-step migration workflow

1. **Inventory the source graph.** Extract every channel and reducer (`TypedDict`, Pydantic
   model, `add_messages`, `RemoveMessage`), node, static/conditional edge, `Command`/`Send`
   site, checkpointer (`MemorySaver`/`SqliteSaver`/`PostgresSaver`), cross-thread `BaseStore`,
   `interrupt()`/`interrupt_before` call, subgraph, tool/MCP binding, streaming consumer, and
   retry/timeout rule.
2. **Choose Track A, B, or C.** Default to Track A for Python services; escalate bottleneck nodes or
   GIL-bound tools to Track B native plugins; use Track C for cross-process durable agent
   supervision, budget enforcement, or zero-Python/browser/edge deployment.
3. **Translate topology and bindings.** Emit a strict `schema_version: 1` graph definition
   (`ng.TOPOLOGY_SCHEMA_VERSION`), isolate custom registrations on `ng.GraphRegistry(global_fallback=False)`,
   and wire typed `SchemaProvider` descriptors and explicit checkpoint/store backends.
4. **Validate statically and check semantic traps.** Run `ng.validate(definition)` (zero errors;
   note `ng.validate` uses global/built-in registries, while scoped `GraphRegistry` definitions
   validate on `GraphEngine.compile`) and audit `add_messages` ID merging, `RunConfig.resume_if_exists=True`
   on multi-turn threads, `NodeInterrupt` re-entry idempotency, `Send`-only reachability lints, and
   explicit `__end__` routes at barrier joins.
5. **Prove behavioral parity before cutover.** Run side-by-side tests against golden LangGraph
   cases covering happy path, multi-turn `thread_id` continuation, interrupt/resume/`fork`, `Send`
   fan-out, tool errors/retries/failure routing, and stream events.

## Non-negotiable rules

1. Use only verified NeoGraph classes, methods, node types, reducers, and keys present in the
   target binding. Do not invent aliases (for instance, use explicit `llm_call` ->
   `has_tool_calls` -> `tool_dispatch` edges; prefix-cache-friendly context assembly is
   `AssemblyLayout.StableFirst`, not a reducer).
2. Keep credentials out of graph definitions, checkpoints, and provider descriptors; supply keys
   through `ProviderRuntimeOptions` and inject ambient identity through `ToolGate` /
   `ToolDecision.allow(args)`.
3. Never claim functional parity or native performance gains without executing the ported graph and
   reporting the exact checks run and any unsupported surface (`neograph::NATIVE_PLUGINS_AVAILABLE == false`
   in C++ WebAssembly builds — `wasm/neograph.mjs` exposes `capabilities()` without dynamic plugin
   loading — and synchronous `def execute` on Python `Tool`/`AsyncTool`).
