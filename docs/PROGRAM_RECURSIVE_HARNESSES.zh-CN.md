<!-- neograph-i18n: source=docs/PROGRAM_RECURSIVE_HARNESSES.md locale=zh-CN source_sha256=447591de56f409dd36627a1d429937b6f488f3126d0071ab86feacd0908bbdb3 -->
# 递归智能体：各自独立的 Harness generation

**Languages:** [English](PROGRAM_RECURSIVE_HARNESSES.md) | [한국어](PROGRAM_RECURSIVE_HARNESSES.ko.md) | [日本語](PROGRAM_RECURSIVE_HARNESSES.ja.md) | [简体中文](PROGRAM_RECURSIVE_HARNESSES.zh-CN.md)

参考场景把一个逻辑会话作为一棵父/子/孙的树，运行在同一个 owner 之下。
每个智能体都有自己的 ProgramVersion、Core 拓扑、状态、预算和谱系。
子智能体可以通过主编排器所用的同一个、由宿主持有的合成边界，
为它自己的子智能体提出 JavaScript。

参考测试执行四个互不相同的 Core 计划：主 Harness 中有 1 个节点，原来的子智能体有 2 个，
替换后的子智能体有 3 个，孙智能体有 4 个。子智能体是在它的孙智能体仍然存活的时候被替换的。
主编排器通过它已有的 await，收到替换后的子智能体的结果。
SQLite 和 PostgreSQL 的进程退出测试，会在嵌套替换提交之后重新打开整棵树，
并在不重新运行已完成工作的前提下运行完毕。

## 标识与存储

`ProgramRunRecord::logical_run_id()` 和 `ProgramHandle::logical_run_id()` 给出稳定的智能体标识。
每次替换仍然会创建一个不同的物理运行和不可变的 ProgramVersion。
由谱系来选定当前生效的 generation。要拿到该 generation 的句柄，
用 `reconnect(owner, logical_run_id)`。

运行记录 schema 4 在 `logical_run_id` 与物理运行不同时携带它。子关系仍然指向它们原来的子智能体标识；
它们保留第一次准入的链接和调用。当某次替换给出终态结果时，关系会在记录该结果实际的运行/版本标识的同时，
记录 `terminal_generation`。转换后端会对照已提交的子谱系、generation 和终态运行记录，来检查这一点。

schema 2/3 记录仍然可读，不含新字段的普通记录保持 schema 3 的表示。

## 带后代的替换

对一个运行中的智能体族做替换，需要用到拥有它的运行时，以及该智能体生成器中
一个被持有的、已完成的顶层检查点。这个检查点可以属于某个嵌套的智能体。目标必须已经准入。

同一个事务发布新的 generation，并复制已有的子关系和已提交的后代预算。
父智能体的标识和绝对的子深度不能改变。目标必须保留各子智能体的能力/副作用授权和保证下限。
嵌套的替换必须保持父智能体的结果契约。被保留的子智能体要求绑定名称唯一；
已中断的子智能体，必须先有明确的处置，才能替换它的父智能体。

旧的执行直接退役，不会发出逻辑智能体的终态 Hook，也不会取消已转移的子智能体。
逻辑上的子并发和配额清理转移给后继者；针对具体尝试的清理仍然会执行。
已经在等待该子智能体的父智能体，会跟随它后继者的结果；通过该子智能体句柄发起的取消，
沿着同一条链传递。根 generation 的句柄保持它原有的 generation 语义；
要拿到当前生效的根，请使用返回的替换句柄，或重新连接逻辑标识。

只有出现在不可变的 generation 创建发布内容中的子智能体，才是继承来的绑定。
已有的子智能体，可以通过完全匹配的绑定和输入重新接上：

```javascript
// Original child Harness:
const worker = yield ng.spawn("grandchild", {}, "child:spawn");
yield ng.checkpoint(
  {child: worker.child_run_id, replacement: "child-v2.json"},
  "child:swap"
);
```

```javascript
// Replacement Harness: this resolves the inherited child invocation.
const result = yield ng.await(
  ng.spawn("grandchild", {}, "replacement:join"),
  30000,
  "replacement:await"
);
return {generation: 2, result};
```

替换不会重新创建那个子智能体，不会改写它的调用，也不会获得另一份子智能体授权。
旧 generation 中尚未挂接的合成绑定，不会变成新的权限。全新的绑定仍然走正常的合成和准入路径。
源码提案必须与独立审阅过的宿主模板实例一致；参考宿主不会仅仅因为某个智能体把源码写进了检查点，
就批准它。

## 进程丢失之后恢复预先准入的子智能体

能够恢复已准入的子绑定的宿主，可以显式允许尚未完成的 JavaScript `spawn`/`await` 命令（包括 `ng.all`、`ng.race`、`ng.quorum` 等 join 中的 `spawn`/`await` 成员），
重新连接到已发布的子智能体：

```cpp
config.recover_existing_child_commands = true; // default: false
```

这适用于普通的静态绑定，以及通过替换继承来的子智能体，不需要合成网关。
父关系、链接回执、owner、确切的调用、子深度，以及已持久化的子运行，必须相互一致。
静态命令必须根据其已记录的命令坐标，推导出同样的子 ID；继承来的子智能体，
保留 generation 创建发布内容中准入的那个 ID。历史上的 Program 版本和宿主授权必须仍然可用。
已配置的宿主准入解析器，仍然照常为子智能体的这次尝试做准入。

恢复对父运行中已记录的每一条子关系都使用专门的重连路径：已记录的子智能体在检查之后才消失，不会转而创建新的子智能体。在 join（`ng.all`、`ng.race`、`ng.quorum`）中，已记录在 `settled_members` 中的成员按其已记录的结果重放，父运行上已记录子关系的未决成员会重新连接而不会二次分发任何子智能体，而父运行从未记录过子关系的未决成员（例如受 `max_in_flight` 限制尚未启动、或在进程停止前尚未到达的成员）会在 join 的 `max_in_flight`、父运行的命令预留及其剩余预算之下，通过正常的 spawn 路径启动一次。已记录的子关系若其运行缺失、改变或不可用，或绑定不可用，仍会让该命令保持待处理状态以等待对账。
命令的预留和后代的核算在恢复之后依然保留，取消已恢复的父运行会结束其未完成的子运行，包括在恢复期间启动的子运行。这个开关并不授权重放状态未知的
provider、工具、native 或其他外部副作用。

与这个开关无关，重放一次正在运行的尝试时，会根据其确切的 journal 值和原始的命令预留，
补完尚未完成的、封存的 `ng.checkpoint`。这不执行任何外部分发。
其他状态未知的副作用，仍然会让整个智能体族暂停，等待对账：
被中断的子智能体仍是一个已分发、可恢复的关系，
它的父智能体保留正在进行中的命令预留，而不是取消这个关系，也不会把这笔预留重复入账。

如果在存储仍然可用时，结果发布失败，已分发命令的 outcome 和待处理的副作用，
会同时发布为 `Ambiguous`；取消无法抹去这种不确定性。乐观的命令 head 读取冲突会被重试，
而针对未变化的父 head 的永久拒绝，不会无限期地阻塞子智能体的完成通知。

## 回答被中断的子程序

因中断而暂停的子 Harness（其 Core 图的某个节点抛出 `NodeInterrupt`，或图声明了 `interruptBefore`）本身就是一个可恢复的 run。回答它只有一种方式：用子的 run id 恢复子。即 `ProgramRuntime::resume(owner, child_run_id, ...)`，在 Python 中是 `host.resume(child_run_id, value)`。该 id 在父的持久关系 `ProgramRunRecord::children()`（Python 中为 `host.run_record(parent_run_id).children`）里，暂停的子在那里处于 `Dispatched` 状态，并带有它的 `Interrupted` 结果。这对由宿主用 `start_child` 启动的子、由 `main()` spawn 但不 await 的子，以及由 `main()` await 的子都适用。

`main()` 或类型化计划 await 子的父（`ng.await(ng.spawn(...))` 或 `await(spawn(...))`）在子暂停时以 `Interrupted` 结束，在所 await 的子以 `AmbiguousEffect` 结束时以 `AmbiguousEffect` 结束，绝不会是 `Failed`：它的结果显示子的问题或待处理副作用，关系保持 `Dispatched`，await 在途的预留仍由父保留。只有当 run 停在待处理命令自己的 Core 调用中、且停在该调用写下的检查点时，才会释放该命令的预留；await 子的命令是在等待子的 run，所以保留预留。问题或不确定副作用属于子，因此恢复父（`resume`）或对账（`reconcile`）都会被 `P_CHILD_INTERRUPTED` 拒绝；witness 中的 `child_run_ids` 指出应改为恢复或对账哪些子，且不会消耗任何东西。同样地，只要沿树传递等待的任一后代处于 `AmbiguousEffect`，取消父（或祖先）也会被拒绝（`false`，运行时关闭时除外）。未等待未决子运行而因自身命令以 `AmbiguousEffect` 结束的 run 仍可直接对账。

子在得到回答并结束后，运行时会继续父。新的尝试（attempt）从命令日志重放 `main()`，重新加入已经 dispatch 的子（关系变为 `Completed`），await 就像从未暂停过一样拿到子的结果。无论是否设置 `recover_existing_child_commands`，也无论是在本进程还是重启之后，该尝试都会重新加入子：暂停过的子的结果已经在父的关系里，而重新加入一个已经运行过的子不会 dispatch 任何东西。这个标志仍然是针对 dispatch 未被记录的子的 opt-in。继续时只使用日志为该 run 保存的内容，即剩余预算和保留的预留，绝不会获得新的预算。这会沿树向上重复：孙的回答继续子，子的结束继续根。继续是异步的；需要父结果的调用方应等到父的记录结束，再用 `reconnect` 读取。宿主重启后，如果发现某个父的子已经结束而没有进程继续它，调用 `reconnect(parent_run_id)`（或同时返回子的句柄、且不会再次 dispatch 子的 `recover_children(parent_run_id)`）即可启动继续。继续只会发布一次：子的结束、`reconnect` 和另一个进程都可能到达暂停的父，一次发布决定结果，其余的把这个 run 留给它。无法启动的继续（存储拒绝该发布，或某个限额已用尽）会让父保持 `Interrupted`：持有父句柄的进程里，该句柄带有通知 `P_CHILD_CONTINUATION_FAILED`，对父 `reconnect` 会报告原因。回答后再次暂停的子，同样可以继续恢复。

await 的截止时间（`timeout_ms`）与所有被恢复的 await 一样，是从该 await 首次开始起算的绝对时间：截止后才到达的回答会使父以 `P_AWAIT_TIMEOUT` 结束为 `TimedOut`，所以等待人的 await 应设置足以覆盖等待的超时。子在等待期间，取消父或任一祖先，会持久地取消该子及其后代：本进程执行的后代通过其活动的 control 取消，否则根据其记录取消。由另一个进程恢复且仍在运行的后代会被一条 `Cancelled` 记录结束，该进程会发现自己的发布被拒绝。

`ng.await(ng.spawn(...))`（或单独被 await 的 spawn）无论是顶层命令还是 join（`ng.all`、`ng.race`、`ng.quorum`）的成员，只要其子已经 dispatch 或启用了 `recover_existing_child_commands`，都会被重新加入。当 join 在经过中断或对账的成员子运行结束后继续时（或在恢复时），已记录在 `settled_members` 中的成员按其已记录的结果重放，已记录子关系的未决成员会被重新加入而不会再次 dispatch 任何子运行，而父运行从未记录过子关系的未决成员（例如在 `max_in_flight` 之下尚未被 dispatch 的成员）会在 join 的 `max_in_flight`、父运行保留的预留及其剩余预算之下，通过正常的 spawn 路径启动一次；已记录的子运行若缺失、改变或不可用，仍会让该命令保持待处理状态以等待对账。只要 join（`ng.all`、`ng.race`、`ng.quorum` 或类型化计划的 `parallel`、`race`、`quorum`）正在等待处于 `AmbiguousEffect` 的子运行，即使旁边已有已结算、失败或已决定结果的成员（包括无法达成的 quorum 或已有胜出者的 race 分支），父运行仍保持 `AmbiguousEffect`，并在所有等待的子运行完成后自动继续。类型化计划（typed plan）中对 `spawn` 的 `await` 以同样方式继续；计划在继续时会重放自己的操作，这些操作会再次计入 Program 操作预算，所以请为此声明足够的余量。

`expand_task_graph` 操作在它每运行完一批 task 时对 task 排序，子运行暂停的 task 会让它暂停，除非排序取消了该 task。expansion 暂停时，父以 `Interrupted` 结束，对父的恢复（resume）或对账（reconcile）会被 `P_CHILD_INTERRUPTED` 拒绝，其 witness 的 `child_run_ids` 列出 expansion 仍在等待的子运行。取消排在最前，但等待 `AmbiguousEffect` 后代的父运行会拒绝取消：expansion 运行期间到达的、对该运行、某个祖先或 expansion 作用域的取消会使它结束（保留 `AmbiguousEffect` task 及其子运行，其余暂停的 task 及其子运行被取消）；取消没有 `AmbiguousEffect` 后代的已暂停运行，会取消它所等待的子运行。否则，不论 fragment 中 task 的顺序如何，因不确定的副作用而暂停的 task 先于因普通问题而暂停的 task 被报告。在 `fail_fast` 下旁边有失败的 task 时，不会询问普通问题：该 task 及其子运行被取消（`P_TASK_FAIL_FAST`），尚未开始的 task 也一样；而因不确定的副作用而暂停的 task 绝不会被 `fail_fast` 取消：expansion 只在这类 task 上暂停，待它们都有了结果后，除非有 task 的子运行以 `AmbiguousEffect` 结束，否则以 `Failed` 结束。在 `collect` 下，即使旁边有失败，expansion 也会在每个暂停的 task 上暂停，并在每个 task 都有了结果后，除非有 task 的子运行以 `AmbiguousEffect` 结束，否则报告失败。当 expansion 没有在任何 task 上暂停时，子运行以 `AmbiguousEffect` 结束的 task 会让父以 `AmbiguousEffect` 结束、记录其等待的子运行并保留该子运行。expansion 所等待的每个子运行都结束后，运行时从 `Interrupted` 或 `AmbiguousEffect` 继续父，每个暂停的 task 以同样的尝试和尝试 identity 重新加入它的子运行。

`parallel_map` 操作在它启动的每个项都有了结果后对项排序，子运行暂停的项会让它暂停，除非排序取消了该项的子运行。map 暂停时，父以 `Interrupted` 结束，对父的恢复（resume）或对账（reconcile）会被 `P_CHILD_INTERRUPTED` 拒绝，其 witness 的 `child_run_ids` 列出 map 仍在等待的子运行。取消排在最前，但等待 `AmbiguousEffect` 后代的父运行会拒绝取消：对该运行、某个祖先或 map 作用域的取消会使 map 结束（保留 `AmbiguousEffect` 项及其子运行，其余暂停项的子运行被取消）；取消没有 `AmbiguousEffect` 后代的已暂停运行，会取消它所等待的子运行。否则，不论项的顺序如何，因不确定的副作用而暂停的项先于因普通问题而暂停的项被报告。在 `fail_fast` 下，第一个失败的项会立即停止启动后续项，并停止子运行仍在运行的项；一旦每个已启动的项都有了结果，子运行因普通问题而暂停的项会连同其子运行一起被取消；因不确定的副作用而暂停的项绝不会被 `fail_fast` 取消：map 只在这类项上暂停，待它们都有了结果后，除非有项的子运行以 `AmbiguousEffect` 结束，否则以该失败结束。在 `collect` 下，即使旁边有失败，map 也会在每个暂停的项上暂停，并在每个项都有了结果后，除非有项的子运行以 `AmbiguousEffect` 结束，否则按项顺序报告第一个失败。当 map 没有在任何项上暂停时，子运行以 `AmbiguousEffect` 结束的项会让父以 `AmbiguousEffect` 结束、记录其等待的子运行并保留该子运行。map 所等待的每个子运行都结束后，运行时从 `Interrupted` 或 `AmbiguousEffect` 继续父：map 重新加入它启动的每个子运行，且不会启动它尚未开始的项，其输出按项顺序列出每个项的结果，而在暂停期间，其输出列出已完成项的输出，其余项为 `null`。

## JSON 制品与核算

JSON 是序列化后、经过校验的 Program bundle。加载另一份 JSON，是选定一个候选的不可变版本；
修改文件并不会改动正在运行的引擎。宿主准入这个版本，并在被持有的检查点处切换智能体的
generation。生成器的堆和栈状态不会被移植：应用状态通过显式的 `handoff` JSON 跨越边界，
而子关系则保留在持久的树里。

示例中的替换 bundle，在会话开始之前就已编译并准入。主智能体和子智能体在执行过程中，
为它们的后代提出 JavaScript，这些编译消耗它们各自的授权。准备一份新生成的自我替换，
仍然是单独的编译和准入操作；`replace` API 本身选定的是一个已经准入的目标。

已委托出去的编译预算，不能再用于父智能体的另一次合成请求。
替换会转移确切的剩余预算和已提交的后代。子智能体的恢复同样保留第一次尝试时的截止时间。
SQLite Catalog 使用有上限的忙等待超时，因此可以像转换存储一样，与并发的智能体发布共用同一个数据库。

## 运行参考实现

构建 Program 和 QuickJS；对应的用例要启用两种持久化后端。
运行 `neograph_program_tests --gtest_filter="*Recursive*"`。
PostgreSQL 的用例使用现有的一次性 `NEOGRAPH_TEST_POSTGRES_URL` 夹具，以及 CTest 的数据库资源锁。

运行成功的拓扑测试时设置 `NEOGRAPH_RECURSIVE_ARTIFACT_DIR`，可以导出
`main.json`、`child-v1.json`、`child-v2.json`、`grandchild.json` 和
`session.json`。它们使用测试用的注册表和编译器标识，是供审阅的夹具，
不是可独立使用的生产配置。

该参考场景覆盖：三层的树、嵌套的检查点替换、运行中后代的保留与取消、
generation 结果的完整性、预算的缩减，以及 SQLite/PostgreSQL 上整个会话的进程恢复。
它不包含由 LLM 生成源码的服务、Python 或传输层的门面、跨 owner 的会话共享策略，
也不包含对 Core 的任意就地修改。原生 Core 迁移保持它现有的边界。
独立的多宿主在线所有权转移，以及每一种上下文/Hook 失败的组合，都不在覆盖范围内。

## 交互式聊天机器人示例

[会自我演进 Harness 的聊天机器人](../examples/cookbook/self_evolving_chatbot/README.md)
在参考实现的基础上，增加了：两个相互隔离的租户、一个 OpenRouter 适配器、一个浏览器检查器、
每轮经过审阅的模板提案、运行时的后继者编译，以及 SQLite 或 PostgreSQL 上的聊天/provider 账本。
它的助手在替换之后可以合成一个评审者，而原来的编排器继续等待同一个逻辑助手。

`RuntimeConfig::checkpoint_handler` 让宿主可以在持久化发布之后，把一个句柄和只能移动的检查点租约入队。
保留租约会让生成器暂停，而不会阻塞调度线程。回调必须尽快返回；
编译和替换要放在宿主自己的 worker 上执行。重新连接时，它也能看到对最近一个已完成检查点的重放。
显式的 `next_handoff` 请求优先。

`ProgramRuntime::reserve_synthesis` 针对期望的谱系 head，扣减一次未分配的动态编译，
并刷新被持有租约的 journal 引用。检查点的标识和序列化的交接值保持不变。
过期的 head、外来的 owner 或运行时、已过期的挂钟时间预算，
或者已分配给后代的编译预算，都会被拒绝。宿主必须在预留之前持久化意图，并记录结果；
含糊不清的确认，不能作为免费重试的依据。聊天机器人在普通的 `ProgramSynthesisGateway` 中使用这个预留，
然后把已准入的目标传给 `replace`。

聊天机器人的模板闸门并不能证明回答的质量，它的模型调用和生成器控制保留 `Unmanaged` 保证。
进程丢失之后仍待处理的 provider 副作用，需要对账，而不是自动重新分发。
