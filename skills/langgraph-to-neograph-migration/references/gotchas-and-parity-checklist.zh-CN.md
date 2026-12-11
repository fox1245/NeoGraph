<!-- neograph-i18n: source=skills/langgraph-to-neograph-migration/references/gotchas-and-parity-checklist.md locale=zh-CN source_sha256=b750848dee9584aaa4203bdeb49468303a6f43323bf1c551c0646a9847fcdeeb -->
# 迁移常见陷阱与行为一致性检查清单

**Languages:** [English](gotchas-and-parity-checklist.md) | [한국어](gotchas-and-parity-checklist.ko.md) | [日本語](gotchas-and-parity-checklist.ja.md) | [简体中文](gotchas-and-parity-checklist.zh-CN.md)

在将生产流量从 LangGraph 切换到 NeoGraph 之前，请逐项核对以下十个行为差异，并跑通行为一致性测试矩阵。

## 1. 常见迁移陷阱

1. **`add_messages` 与内置 `append`（及 `provider_histories_` 原生监护权）：** NeoGraph 内置 `"append"` 归约器始终直接拼接数组。如果你的 LangGraph 逻辑依赖按消息 `id` 覆盖更新或 `RemoveMessage(id=...)`，请在 `GraphRegistry` 中注册自定义 `"add_messages"` 归约器，或使用 `ng.ChannelWrite("messages", updated_list, mode=ng.ChannelWrite.OVERWRITE)` 整写替换通道。**边界注意：** 对于由 `llm_call` 或 `tool_dispatch` 写入并携带 `provider_histories_` 原生重放监护权的 `"messages"` 通道，必须保留内置 `"append"`（新建或修改消息字典的自定义归约器会抛出 `"Message reducer cannot manufacture native history"`，拆分原子原生重放组则会抛出 `"Message retention split a native replay group"`）。除非明确放弃原生重放监护权，否则请仅在便携非 `llm_call` 通道上使用自定义归约器或 `ChannelWrite.OVERWRITE`。
2. **Pydantic 模型与非 JSON 状态值：** 通道只允许存放可 JSON 序列化的值。返回 `ChannelWrite` 前请先用 `.model_dump()` 转为普通字典，读取端如需类型化属性访问请使用 `ng.StateView` / `engine.get_state_view(thread_id, model=...)`。
3. **严格的 `schema_version: 1` 扁平布局与 `ng.validate()` 作用域：** 在 `schema_version: 1` 下，节点配置键直接平铺在每个 `"nodes": {"my_node": {"type": "...", ...}}` 对象中（而非嵌套 `"config"`），且未知的顶层/通道/边键会被拒绝。另需注意 `ng.validate(definition)` 仅针对内置和全局注册表检查；使用作用域隔离 `GraphRegistry(global_fallback=False)` 的拓扑应通过 `ng.GraphEngine.compile(..., registry=registry)` 直接验证。
4. **`RunConfig.resume_if_exists` 默认值为 `False`：** 在 LangGraph 中只要传入相同 `thread_id` 就会自动从最新检查点续跑；而在 NeoGraph 中，`RunConfig` 默认按全新运行启动（`resume_if_exists=False`），多轮对话线程必须显式设置 `resume_if_exists=True`。
5. **`NodeInterrupt` 重入幂等性与 `resume_from` 参数顺序：** 节点抛出 `NodeInterrupt` 后，恢复运行会从头重入该节点。请将不可逆副作用拆到前序已提交节点或交由 `SQLiteToolEffectBroker` 中介执行（外层 `ToolGate` 恢复节点时同样会传入非 `None` 的 `resume_value` 且 `resume_interrupt_id` 为 `None`，仅靠 `input.ctx.resume_value is None` 保护可能误跳过后续逻辑）。同时注意以下三点：
   - `input.ctx.resume_value` 仅投递给该恢复超步中被应答的目标节点或 `Send` 分支。
   - `input.ctx.resume_interrupt_id` 在批准 `interrupt_before` 时为空/`None`，仅在应答 `NodeInterrupt` 时匹配 `interrupt_id`。
   - `engine.resume(thread_id, value)` 首参是 `thread_id: str`，而 `engine.resume_from(ng.RunConfig(thread_id=thread_id), checkpoint_id, value, interrupt_id=...)` 首参必须是 `RunConfig`。
6. **`AsyncTool` 使用线程池上的同步 `def execute`：** 切勿在 Python `ng.AsyncTool` 中编写 `async def execute`。请编写同步的 `def execute(self, arguments) -> str`，运行时会将其派发到 `NEOGRAPH_TOOL_THREADS` 线程池，使释放 GIL 的 IO 操作在同轮兄弟工具调用间并发重叠；并请保持 `self` 无状态或线程安全。
7. **Python 与 WASM 中的 `Command` 字段命名差异：** Python 中使用 `ng.Command(goto_node="next", updates=[ng.ChannelWrite(...)])`（参数名是 `goto_node` 与 `ChannelWrite` 列表，而非 `goto`/字典）。WASM JavaScript 节点则返回 `{ $neographResult: true, command: { goto: 'next', updates: [...] }, sends: [{ node: 'worker', input: {...} }] }`。
8. **`Send` 节点的可达性提示、`BarrierStalled` 与结束路径：** 切勿为消除仅通过 `ng.Send` 触发的目标节点的静态可达性提示而补充占位静态边——静态边会导致节点额外用发送方状态执行一次；正确做法是向 `compile(..., stderr_notices=False)` 传参。`"barrier": {"wait_for": [...]}` 汇合处的 `RunStatus.BarrierStalled` 发生在前驱节点可通过条件分支或失败边绕过屏障时（`E15` / `E17`）；此外，汇合后未显式连向 `ng.END_NODE` 会触发悬空节点错误（`E9` / `E11`），两者都需检查。
9. **重试、失败跳转边、超时与预算：** 显式声明顶层 `retry_policy`、`node_retry_policies`（将 `attempt_timeout_ms` 嵌套在 `node_retry_policies.<node>` 内，切勿放在顶层，否则会被 `additionalProperties: false` 拒绝）、`failure_edges` 与 `failure_exits`；阻塞型 Python 节点需轮询 `input.ctx.cancel_token.is_cancelled()`；运行墙钟截止时间通过 `RunMetadata.set_timeout_ms(...)` 配置，模型 Token 上限通过 `RunConfig.model_token_budget`（或 `ProgramRunBudget`）配置。
10. **返回分离副本的 `ProviderControls` 与可空的 `UsageCount`：** `controls.provider`、`controls.chat.reasoning` 与 `routing.max_price` 等属性返回分离副本，修改后必须重新赋回对应属性（`controls.provider = routing`）。同样，`0` 表示明确上报的零用量而 `None` 表示未知，因此读取 `count.value` 前必须判断 `count is not None`。

## 2. 六维行为一致性测试矩阵

| 一致性维度 | 验证场景 | 通过标准 |
|---|---|---|
| 确定性状态与归约器 | 在线性与条件分支路径上向 LangGraph 与 NeoGraph 输入相同数据 | 最终通道状态值（以及 `add_messages` 按 ID 更新/删除结果）一致 |
| 多轮 `thread_id` 持久化 | 在 `SqliteCheckpointStore` / `PostgresCheckpointStore` 上开启 `resume_if_exists=True` 连续运行两轮并重启进程 | 重启后历史状态完好，第二轮结果与基线一致 |
| HITL 中断、恢复与 `fork` | 同时覆盖 `interrupt_before` 与 `NodeInterrupt`，测试拒绝/批准恢复及从历史 `checkpoint_id` 执行 `fork` | 中断前副作用不重放，`resume_value` 作用域准确，分叉干净隔离 |
| `Send` fan-out 与屏障汇合 | 派发 N 份隔离 `Send` 负载并由 `"barrier": {"wait_for": [...]}` 汇聚 | 分支间无串扰，N 份负载均完成并在 `__end__` 正常结束 |
| 异常、重试、超时与取消 | 注入瞬态错误、`.code` 领域失败（`failure_edges`）、`attempt_timeout_ms` 与 `cancel_token.cancel()` | 指数退避重试、`failure_edges` 跳转及超时/协作取消行为符合预期 |
| 流式输出与工具门控对等性 | 通过 `message_stream` 消费 `TOKENS \| UPDATES` 流，并测试 `ToolGate`（参数重写、`deny`、`interrupt`） | 前端分片格式一致，且被拒绝的工具绝不会触发 `execute` |

## 3. 上线切换清单

- [ ] `ng.validate(definition)` 零错误（作用域 `GraphRegistry` 拓扑也编译通过）。
- [ ] 所有凭据仅放在 `ProviderRuntimeOptions` 中，未出现在描述符、图定义或日志里。
- [ ] 所有加载的 C ABI v1 原生插件（`NEOGRAPH_PLUGIN_ABI_V1`）均绑定 `expected_sha256` 并启用 `require_sha256=True`。
- [ ] 已跑通上述六维行为一致性测试矩阵并对照基线输出验证通过。
