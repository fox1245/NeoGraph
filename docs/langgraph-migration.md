# Migrating from LangGraph to NeoGraph

**Languages:** [English](langgraph-migration.md) | [한국어](langgraph-migration.ko.md) | [日本語](langgraph-migration.ja.md) | [简体中文](langgraph-migration.zh-CN.md)

NeoGraph provides a progressive-disclosure agent skill and modular migration playbooks at
[`skills/langgraph-to-neograph-migration/SKILL.md`](../skills/langgraph-to-neograph-migration/SKILL.md)
for porting existing LangGraph Python and JavaScript applications cleanly without rewriting
unrelated business logic.

## Choosing Your Migration Track

| Track | When to Pick It | Reference Playbook |
|---|---|---|
| **Track A — Python fast port** | Keep Python domain nodes and tools while switching the orchestration runtime to `neograph_engine` (`GraphEngine`, `SchemaProvider`, `SqliteCheckpointStore`/`PostgresCheckpointStore`) | [Python Fast Port Playbook](../skills/langgraph-to-neograph-migration/references/python-migration.md) |
| **Track B — Native & gRPC offload** | Offload CPU/GIL-bound nodes and tools to C/C++/Rust `NEOGRAPH_PLUGIN_ABI_V1` shared libraries (`load_native_plugin`), or replace `RemoteGraph` calls with `neograph_engine.grpc` | [Native Plugin, gRPC, Program, and WASM Migration](../skills/langgraph-to-neograph-migration/references/native-and-program-migration.md) |
| **Track C — Program & WASM port** | Move multi-agent Supervisors/Swarms to durable QuickJS `Program` (`LocalProgramHost`) or move JS/edge graphs to WebAssembly (`wasm/neograph.mjs`) | [Native Plugin, gRPC, Program, and WASM Migration](../skills/langgraph-to-neograph-migration/references/native-and-program-migration.md) |

## Migration Resources

- [Skill entrypoint (`SKILL.md`)](../skills/langgraph-to-neograph-migration/SKILL.md): 5-step workflow for coding agents porting a LangGraph repository.
- [Concept and API mapping](../skills/langgraph-to-neograph-migration/references/concept-mapping.md): 1:1 crosswalk covering `TypedDict`/`add_messages`, `Send`, `Command`, `interrupt()`, `BaseStore`, checkpointers, `ToolNode`, streaming, Hooks, and `ProgramRuntime`.
- [Gotchas and parity checklist](../skills/langgraph-to-neograph-migration/references/gotchas-and-parity-checklist.md): Ten common behavioral traps (`resume_if_exists`, `AsyncTool` sync `execute`, `resume_from(RunConfig, ...)`, `Send` lint suppression, detached `ProviderControls`) and a six-part parity matrix.
- [Native C ABI v1 plugin templates](../examples/native_plugins/README.md): C++20 and zero-dependency Rust `cdylib` shared-library templates loaded via `load_native_plugin`.
