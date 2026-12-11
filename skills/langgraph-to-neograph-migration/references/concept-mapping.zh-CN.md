<!-- neograph-i18n: source=skills/langgraph-to-neograph-migration/references/concept-mapping.md locale=zh-CN source_sha256=b95d98234d00e7b9a6c6810c171363d730e33c95e4e741ea87ae61d7137a2f0a -->
# LangGraph 到 NeoGraph 概念与 API 映射

**Languages:** [English](concept-mapping.md) | [한국어](concept-mapping.ko.md) | [日本語](concept-mapping.ja.md) | [简体中文](concept-mapping.zh-CN.md)

本参考文档提供完整的 1:1 映射表，用于将 Python 或 JavaScript LangGraph 应用中的每个架构原语精确迁移到对应的 NeoGraph Core、原生插件、gRPC、Program 或 WebAssembly 接口。

## 1. 执行层与迁移路径选择

| 迁移目标 | LangGraph 原有结构 | NeoGraph 目标接口 | 核心收益 |
|---|---|---|---|
| Python 工作流平滑替换 | `StateGraph` + Python 节点函数 | `neograph_engine.GraphEngine`（路径 A） | 保留既有 Python 业务逻辑，切换至 C++20 Pregel 超步引擎 |
| 消除重负载节点/工具中的 Python GIL | CPU/IO 密集型 Python 节点、C/Rust 辅助函数 | `NEOGRAPH_PLUGIN_ABI_V1` + `load_native_plugin`（路径 B） | 脱离 GIL 原生执行并附带 SHA-256 校验 |
| 替换 LangGraph Platform / `RemoteGraph` | HTTP/SDK 远程图调用 | `neograph_engine.grpc`（`sp_grpc`，路径 B） | 基于 HTTP/2 或 gRPC-Web 的零外部依赖 gRPC 客户端 |
| 持久化多智能体编排与预算治理 | Supervisor / Swarm / 长周期循环 | `LocalProgramHost` + QuickJS `Program`（路径 C） | 原子 CAS 日志、租约恢复与不可再生预算控制 |
| 无后端 / 浏览器 / 边缘端运行 | `@langchain/langgraph` (JS/TS) | `wasm/neograph.mjs` + `sqliteStores` / `pgliteStores`（路径 C） | 通过宿主 `fetch` 运行的进程内 WebAssembly 运行时 |

## 2. 状态、通道与归约器（Reducer）

| LangGraph 概念 | LangGraph API | NeoGraph 等价实现 | 行为注意事项 |
|---|---|---|---|
| 状态模式（`TypedDict` / Pydantic） | `StateGraph(MyState)` | `schema_version: 1` 字典中的 `"channels": {...}` + `StateView` | 通道存储 JSON 值；需要 Pydantic 类型化读取时可继承 `ng.StateView` |
| 最后写入覆盖字段 | 普通字段 `count: int` | `"count": {"reducer": "overwrite"}` | 默认归约器；同一超步内多次写入会按列表/完成顺序依次应用（最后写入覆盖）；直接 fan-out 兄弟节点写入同一覆盖通道会触发静态警告 `E5`，启用 `soundness_check=True` 时触发 `S5` 检查 |
| 列表追加器（`operator.add`） | `Annotated[list, operator.add]` | `"items": {"reducer": "append"}` | 内置列表拼接归约器；写入值必须是 JSON 数组 |
| 消息历史（`add_messages`） | `Annotated[list[AnyMessage], add_messages]` | 内置 `append`，或面向便携通道通过 `GraphRegistry.register_reducer` 注册按 ID 合并的自定义归约器 | 对于持有 `provider_histories_` 原生重放监护权的 `llm_call`/`tool_dispatch` 通道应保留内置 `append`；自定义归约器不能凭空合成或改写原生消息元素 |
| 删除 / 重写消息（`RemoveMessage`） | `RemoveMessage(id=...)` | `ng.ChannelWrite("messages", updated_list, mode=ng.ChannelWrite.OVERWRITE)` | `ChannelWrite.OVERWRITE` 会跳过归约器直接替换整个通道的值（在 `llm_call` 通道上会丢弃 `provider_histories_` 原生重放监护权） |
| 临时 / 分支私有输入 | `Send(node, payload)` | `ng.Send("target_node", {"key": val})` | `payload` 仅初始化该并行分支的隔离副本，不污染其他 `Send` 分支 |
| 节点内只读访问状态 | `state["messages"]` | `input.state.get("messages")` 或 `input.state.get_messages()` | `run(input)` 内的 `GraphState` 严格只读；状态更新必须返回 `ChannelWrite` |

## 3. 图拓扑、路由与汇合（Join）

| LangGraph 概念 | LangGraph API | NeoGraph 等价实现 | 行为注意事项 |
|---|---|---|---|
| 图构建器 | `StateGraph` + `.compile()` | `schema_version: 1` JSON/字典 + `ng.GraphEngine.compile(...)` | 编译前调用 `ng.validate(definition)` 做静态检查 |
| 入口 / 终止哨兵 | `START`, `END` | `ng.START_NODE` (`"__start__"`)、`ng.END_NODE` (`"__end__"`) | 不得将任何声明节点命名为 `"__start__"` 或 `"__end__"` |
| 静态边 | `builder.add_edge(a, b)` | `"edges": [{"from": "a", "to": "b"}]` | 同一节点不能同时拥有静态出边与条件边（Core 为 `E13`，`ProgramCompiler` 为 `P_CORE_E13`） |
| 条件分支 | `builder.add_conditional_edges(a, fn, map)` | `"conditional_edges": [{"from": "a", "condition": "name", "routes": {...}}]` | 通过 `GraphRegistry.register_condition` 注册条件；`"default"` 键用于兜底路由 |
| 动态路由 + 状态更新 | `Command(goto=..., update=...)` | `ng.Command(goto_node=..., updates=[ng.ChannelWrite(...)])` | 注意参数名差异：`goto_node`（非 `goto`）与 `updates`（`ChannelWrite` 列表） |
| Map-Reduce 动态 fan-out | 条件函数返回 `list[Send]` | 在 `GraphNode.run` 中返回 `list[ng.Send]`（或 `ng.NodeResult(sends=...)`） | 若目标节点没有静态入边，编译时传入 `compile(..., stderr_notices=False)` |
| fan-in 同步汇合 | 隐式超步汇合 | `"barrier": {"wait_for": ["branch_a", "branch_b"]}` | 支持析取槽位 `{"any_of": ["fast", "fallback"]}`；确保 `wait_for` 前驱节点不会绕过屏障（`E15` / `BarrierStalled`），并在汇合后显式连向 `ng.END_NODE` |
| 子图节点 | 将已编译 `StateGraph` 作为节点加入 | `"type": "subgraph"`，并在节点对象中平铺 `definition`、`input_map`、`output_map`、`persistence` | 在 `schema_version: 1` 下节点配置键直接位于节点对象顶层；`persistence` 可选 `"legacy"`、`"per_invocation"`、`"per_thread"` 或 `"stateless"` |

## 4. 持久化、记忆存储与时间旅行

| LangGraph 概念 | LangGraph API | NeoGraph 等价实现 | 行为注意事项 |
|---|---|---|---|
| 内存检查点存储 | `MemorySaver()` | `ng.InMemoryCheckpointStore()` | 进程内检查点存储；WASM 支持 `'memory'` |
| SQLite 检查点存储 | `SqliteSaver` | `ng.SqliteCheckpointStore(path, durability=...)` | 可选 `CheckpointDurability.PerStep`（默认 `FULL`）或 `AtBarriers`；WASM 使用 `neograph.sqliteStores` |
| PostgreSQL 检查点存储 | `PostgresSaver` | `ng.PostgresCheckpointStore(conn_str, pool_size=8)` | 使用 `neograph_` 表前缀；WASM 支持 `neograph.pgliteStores(db)` |
| 远程检查点存储 | HTTP 检查点 / RemoteGraph | `ng.grpc.GrpcCheckpointStore(options)` | 支持单调递增写入栅栏（`supports_write_fence()`、`raise_fence(owner_scope, run_id, min_fence)`、`load_fence(owner_scope, run_id)`） |
| 多轮线程续跑 | 传入 `{"configurable": {"thread_id": "t1"}}` | `ng.RunConfig(thread_id="t1", input=..., resume_if_exists=True)` | `resume_if_exists` 默认为 `False`（全新运行），多轮对话必须显式设为 `True` |
| 跨线程长期记忆 | `InMemoryStore` / `BaseStore` | `ng.InMemoryStore` / `ng.Store` 子类 + `engine.set_store(store)` | 节点内通过 `input.ctx.store` 访问（`get`、`put`、`search`、`delete_item`、`list_namespaces`） |
| 检查 / 修改 / 重放历史 | `get_state`, `update_state`, `get_state_history` | `engine.get_state`, `engine.get_state_view`, `engine.update_state`, `engine.get_state_history`, `engine.fork` | 时间旅行分叉会基于历史 `checkpoint_id` 生成新的 `thread_id` |

## 5. Human-in-the-Loop（HITL）与中断恢复

| LangGraph 概念 | LangGraph API | NeoGraph 等价实现 | 行为注意事项 |
|---|---|---|---|
| 静态断点 | `compile(interrupt_before=["n"])` | 顶层 `"interrupt_before": ["n"]` / `"interrupt_after": ["n"]` | 在 `"n"` 运行前/后立即保存检查点并暂停 |
| 节点内动态暂停 | `answer = interrupt(payload)` | `raise ng.NodeInterrupt(payload, reason=...)`（WASM：`throw new GraphInterrupt(...)`） | 恢复时仅重入该被暂停节点/分支；通过 `input.ctx.resume_value is None` 区分首次执行与恢复 |
| 带人工输入恢复运行 | `graph.invoke(Command(resume=val), config)` | `engine.resume(thread_id, val)` / `engine.resume_from(ng.RunConfig(thread_id=thread_id), ckpt_id, val, interrupt_id=...)` | `input.ctx.resume_value` 仅投递给该步中被应答的节点 |
| 区分 `NodeInterrupt` 与静态门控 | 在节点返回值中隐式区分 | `input.ctx.resume_interrupt_id` | 批准 `interrupt_before` 时为空/`None`；响应 `NodeInterrupt` 时匹配 `interrupt_id` |
| 不确定外部副作用暂停 | 手写幂等恢复逻辑 | `SQLiteToolEffectBroker` 或 `Program` `pending_effect` + `reconcile(...)` | 通过两阶段对账（`Unknown` -> `Completed` / `Failed`）结算，避免重复执行已提交副作用 |

## 6. 模型提供方、智能体、工具与执行控制

| LangGraph 概念 | LangGraph API | NeoGraph 等价实现 | 行为注意事项 |
|---|---|---|---|
| LLM 模型封装 | `ChatOpenAI(...)` / `init_chat_model(...)` | `load_provider_descriptor` + `SchemaProvider` + `NodeContext` | 密钥通过 `ProviderRuntimeOptions` 提供，与版本化描述符严格分离 |
| 模型调用节点 / ReAct 智能体 | `create_react_agent(model, tools)` | 内置 `llm_call` -> 条件边 `has_tool_calls` -> `tool_dispatch` | 显式双节点循环可完全控制工具门控、缓存与重试策略 |
| 非对话端点（向量、重排、语音等） | 自定义封装节点 | 内置 `embed`, `rerank`, `moderate`, `decide`, `speak`, `transcribe`, `translate`, `image_generate`, `image_edit`, `job_submit`, `job_collect` | 复用同一 SchemaProvider HTTP/2 客户端与预算账本 |
| Python 同步 / 异步工具 | `@tool def` / `@tool async def` | `ng.Tool` 或 `ng.AsyncTool`（`def execute(self, arguments) -> str`） | 两者均实现同步 `execute`；`AsyncTool` 在 `NEOGRAPH_TOOL_THREADS` 线程池运行以重叠释放 GIL 的 IO |
| 原生 C/C++/Rust 工具与节点 | `ctypes` / CFFI / PyO3 自定义粘合代码 | `ng.load_native_plugin`（`NEOGRAPH_PLUGIN_ABI_V1`，`<neograph/plugin_abi.h>`） | 分配器域隔离（`release` 回调）、SHA-256 校验、模块租约静默卸载（`NATIVE_PLUGINS_AVAILABLE`） |
| MCP 工具 | `langchain-mcp-adapters` | 原生 `MCPClient` / `MCPTool`（`neomcp` / Python `neograph_engine.mcp`） | 与 `ToolExecutionPolicy` 及 `SQLiteToolEffectBroker` 共享精确 `Tool*` 身份 |
| 工具拦截 / 执行策略 | 工具包装器或工具内 `interrupt()` | `engine.set_tool_gate(...)`（`ToolDecision.allow/deny/interrupt`）+ `ToolExecutionPolicy` | 支持对模型透明地重写参数，以及 `KeyedExclusive` / `SingleFlight` 并发控制 |

## 7. 流式输出、重试、上下文治理与多智能体模式

| LangGraph 概念 | LangGraph API | NeoGraph 等价实现 | 行为注意事项 |
|---|---|---|---|
| 流式输出模式 | `stream_mode=["updates", "messages", "values"]` | `ng.StreamMode.UPDATES \| TOKENS \| VALUES \| EVENTS \| DEBUG` | 用 `ng.message_stream` 包装回调即可输出 LangChain 风格消息分片 |
| 按节点重试与降级回退 | `RetryPolicy` / try-except 回退边 | `retry_policy`、`node_retry_policies`（内部嵌套 `attempt_timeout_ms`）、`failure_edges`、`failure_exits` | 异常属性（`code`、`retryable`、`public_message`）驱动确定性 `failure_edges` 跳转 |
| 提示词裁剪 / 摘要 | `trim_messages` / `before_model` 钩子 | `RuntimeTurnAssembler` + `AssemblyLayout.StableFirst` + `StrictRuntimeProfile` | 在限制上下文 Token 上限的同时保持 KV 缓存前缀稳定 |
| 生命周期审计与合规 | 自定义回调 | `HookDefinition`（`BlockingMandatory` + `FailClosed`）+ `SQLiteHookJournal` | 强制审计 Hook 失败时在运行时边界失败时关闭（fail closed） |
| Supervisor / Swarm / 多智能体 | 嵌套图或交接 `Command` | 单 Core `subgraph`/`Send`，或 `LocalProgramHost` QuickJS `Program`（`ng.all`/`ng.race`/`ng.quorum`/`ng.spawn`） | 需要子预算切分、原子 CAS 恢复、热更新 `replace` 或子程序合成时选用 `Program` |
| 服务端 / 协议适配 | LangGraph Server / HTTP SSE | Python `ProtocolHostAdapter`（A2A / ACP SDK）、仅限 C++ 的 `MCPServer`/`A2AServer`/`ACPServer`、`GrpcGraphClient` | 端到端保留 HITL `input-required` 与协作式取消语义 |

## 延伸阅读

- [核心概念](../../../docs/concepts.md)
- [Python 绑定指南](../../../docs/python-binding.md)
- [严格运行时介入层](../../../docs/STRICT_RUNTIME_INTERPOSITION.md)
- [原生 C ABI v1 动态插件示例](../../../examples/native_plugins/README.md)
