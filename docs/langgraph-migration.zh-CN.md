<!-- neograph-i18n: source=docs/langgraph-migration.md locale=zh-CN source_sha256=1448b52bdadbc18a8db5f361c73a4ea804d5ce8e11b5a470a41125b023cf8ef5 -->
# 从 LangGraph 迁移到 NeoGraph

**Languages:** [English](langgraph-migration.md) | [한국어](langgraph-migration.ko.md) | [日本語](langgraph-migration.ja.md) | [简体中文](langgraph-migration.zh-CN.md)

NeoGraph 在 [`skills/langgraph-to-neograph-migration/SKILL.md`](../skills/langgraph-to-neograph-migration/SKILL.md) 中提供了按需渐进加载（progressive-disclosure）的智能体 Skill 与模块化迁移手册，帮助在不重写无关业务逻辑的前提下平滑迁移现有的 Python 与 JavaScript LangGraph 应用。

## 选择迁移路径

| 路径 | 适用场景 | 参考手册 |
|---|---|---|
| **路径 A — Python 快速迁移** | 保留原有 Python 业务节点与工具，仅将编排运行时替换为 `neograph_engine`（`GraphEngine`、`SchemaProvider`、`SqliteCheckpointStore`/`PostgresCheckpointStore`） | [Python 快速迁移手册](../skills/langgraph-to-neograph-migration/references/python-migration.md) |
| **路径 B — 原生插件与 gRPC 卸载** | 将受限于 CPU/GIL 的瓶颈节点与工具下沉到 C/C++/Rust `NEOGRAPH_PLUGIN_ABI_V1` 动态库（`load_native_plugin`），或用 `neograph_engine.grpc` 替代 `RemoteGraph` | [原生插件、gRPC、Program 与 WASM 迁移指南](../skills/langgraph-to-neograph-migration/references/native-and-program-migration.md) |
| **路径 C — Program 与 WASM 迁移** | 将多智能体 Supervisor/Swarm 迁入持久化 QuickJS `Program`（`LocalProgramHost`），或将 JS/边缘图迁移到 WebAssembly（`wasm/neograph.mjs`） | [原生插件、gRPC、Program 与 WASM 迁移指南](../skills/langgraph-to-neograph-migration/references/native-and-program-migration.md) |

## 迁移资源

- [Skill 入口（`SKILL.md`）](../skills/langgraph-to-neograph-migration/SKILL.md)：面向编码智能体的 5 步 LangGraph 仓库迁移工作流。
- [概念与 API 映射](../skills/langgraph-to-neograph-migration/references/concept-mapping.md)：覆盖 `TypedDict`/`add_messages`、`Send`、`Command`、`interrupt()`、`BaseStore`、检查点存储、`ToolNode`、流式输出、Hook 与 `ProgramRuntime` 的 1:1 对照表。
- [迁移陷阱与一致性清单](../skills/langgraph-to-neograph-migration/references/gotchas-and-parity-checklist.md)：十项高频行为陷阱（`resume_if_exists`、`AsyncTool` 同步 `execute`、`resume_from(RunConfig, ...)`、`Send` 静态检查抑制、分离副本 `ProviderControls`）以及六维一致性测试矩阵。
- [原生 C ABI v1 插件模板](../examples/native_plugins/README.md)：供 `load_native_plugin` 加载的 C++20 与零依赖 Rust `cdylib` 动态库模板。
