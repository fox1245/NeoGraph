<!-- neograph-i18n: source=README.md locale=zh-CN source_sha256=0adfa05d7999dd2417f22427e6fc6499c3d19356a657dfd086970c8c468448c7 -->
# NeoGraph

[![CI](https://github.com/fox1245/NeoGraph/actions/workflows/ci.yml/badge.svg)](https://github.com/fox1245/NeoGraph/actions/workflows/ci.yml)
[![Docs](https://img.shields.io/badge/docs-Doxygen%200.18.1-blue)](https://fox1245.github.io/NeoGraph/)
[![PyPI](https://img.shields.io/pypi/v/neograph-engine)](https://pypi.org/project/neograph-engine/)
[![Python](https://img.shields.io/badge/python-3.9%E2%80%933.14-blue)](pyproject.toml)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-blue)](CMakeLists.txt)
[![License: MIT](https://img.shields.io/badge/license-MIT-green)](LICENSE)

**Languages:** [English](README.md) | [한국어](README.ko.md) | [日本語](README.ja.md) | [简体中文](README.zh-CN.md)

NeoGraph `0.18.1` 是一个 C++20 有状态图工作流引擎与持久化智能体程序运行时（“C++ 版 LangGraph”），并附带可选的 Python（`3.9–3.14`）与 Emscripten WebAssembly 绑定。完整的 C++ 头文件参考请参阅自动生成的 [API 参考](https://fox1245.github.io/NeoGraph/)。

## 概述

NeoGraph 将确定性的超步图执行（`neograph::graph`）、持久化 JavaScript/原生控制程序（`neograph::program`）与带类型的外部 LLM provider 契约（`SchemaProvider` `0.4.8`）清晰解耦：

- **有状态图执行 (`neograph::graph`)**：基于带类型通道和归约器（含 `StableFirst`）的 Pregel 风格并行超步、动态 `Send` 扇出、`Command` 路由、中断与人工介入恢复、`CheckpointDurability`（`PerStep` 与 `AtBarriers`）、时间旅行重放，以及经校验的 `NEOGRAPH_PLUGIN_ABI_V1` 动态原生插件（`NativePlugin` / `load_native_plugin`）。
- **持久化 Storage v3 与 RefCAS**：在内存、SQLite（宿主机 `3.35+` / Linux wheel 内置 `3.54.1`）、PostgreSQL `16+` 及 Emscripten WebAssembly 存储（`SQLite NODEFS`、`PGlite`）上，支持由内置 `Zstd 1.6.0` 压缩的 Record Format v3 封装与内容寻址共享对象（`RefCAS`）。
- **持久化 ProgramRuntime (`neograph::program`)**：由 `ProgramStore` 与 `ProgramTransitionStore` 原子比较并发布（CAS）、租约围栏与 `reconnect()`、`fork()`、`GateEvaluator`、子合成网关（`proposal -> compile -> admit -> publish`）、`ProviderCallBroker` 货币微单位预留/层级计价以及 `ProgramEventSink` 发件箱支撑的沙箱化 QuickJS ES2023 `define()` + `main()` 执行（以及 `TrustedNative` C ABI 插件绑定）。
- **带类型的 Provider 与智能体协议**：集成 `SchemaProvider` SDK `0.4.8`（接口修订版 7 / 共享 ABI 7、`spna3`、`sp_grpc`）、`neojson v0.1.0`、`neomcp v0.4.0`（MCP `2025-11-25`..`2024-11-05` HTTP/stdio）、A2A 客户端/服务端、ACP 服务端、无依赖 schema 驱动的 gRPC 客户端（`neograph::grpc_client` / `neograph_engine.grpc`）及可选 `libgrpc++` 入站服务端，以及独立版 Asio `1.38.2` + `cpp-httplib 0.67.0` 异步协程。
- **智能 CI 门控**：`scripts/check_ci_relevance.py` 会在仅修改文档或打包元数据的 Pull Request 上自动跳过繁重的原生、wheel 与协议互操作套件，并在涉及构建、依赖或版本改动时采用 fail-closed 策略触发完整验证。

<a id="core-and-programruntime"></a>
## Core 与 ProgramRuntime

NeoGraph 将图状态执行与持久化程序编排拆分，使每一层承担清晰且可验证的职责。完整编程模型请参阅 [核心概念](docs/concepts.md) 与 [Program 指南](docs/program-guide.md)。

| 层级 | 命名空间 / 模块 | 核心职责 |
|---|---|---|
| **Core** | `neograph::graph` (`GraphEngine`) | 已编译图拓扑校验、带类型通道与归约器（`StableFirst`）、确定性超步、`Send` / `Command`、中断/恢复、单步检查点（`PerStep` / `AtBarriers`）、`ProviderCallBroker`、`NativePlugin` C ABI v1 |
| **ProgramRuntime** | `neograph::program` (`ProgramHost`, QuickJS) | 已准入 `ProgramVersion` 编译、QuickJS ES2023 `define()` / `main()`、原子 CAS 日志转换、租约与 `reconnect()`、`fork()`、`GateEvaluator`、子合成网关、`ProgramEventSink` |
| **Storage v3 与编解码** | `Record Format v3`, `RefCAS`, `Zstd 1.6.0` | 不可变 format-v3 封装、去重 `RefCAS` 共享对象，以及基于内存、SQLite、PostgreSQL `16+` 和 WASM JS 宿主适配器（`NODEFS`、`PGlite`）的检查点/转换持久化 |
| **Provider 与协议** | `neograph::llm`, `mcp`, `a2a`, `acp`, `grpc` | `SchemaProvider` `0.4.8` 带类型 `ProviderOutcome` 契约、OpenRouter 路由、Responses 留存、`neomcp v0.4.0` MCP 客户端/服务端、A2A、ACP、`sp_grpc` gRPC 客户端及可选 `libgrpc++` 服务端 |

## 架构

这两张架构图展示了 NeoGraph `0.18.0` 的模块分层、存储与协议绑定、固定的外部依赖以及端到端 `Program` 执行生命周期。青绿色方框表示入口界面与存储后端；蓝色表示 Core 引擎、基础组件与恢复模块；紫色表示 `ProgramRuntime` 及其生命周期状态流转；灰色方框表示 NeoGraph 之外的固定外部依赖。源码位于 [`docs/images/architecture-map.tex`](docs/images/architecture-map.tex)。

![NeoGraph 0.18.0 模块、执行栈、存储与外部依赖](docs/images/architecture-map-1.svg)

![Program 运行生命周期：准入、执行、转换、子合成与恢复](docs/images/architecture-map-2.svg)

## 快速开始

### C++20

```cpp
#include <neograph/llm/schema_provider.h>
#include <neograph/types.h>

sp::runtime::Result first_call(
    sp::descriptor::ValidatedDescriptor descriptor, sp::runtime::Options options,
    std::string model) {
    neograph::llm::SchemaProvider provider(
        std::move(descriptor), std::move(options), {});
    std::vector<sp::Message> history{
        {.role = sp::Role::User, .parts = {sp::Text{"hi"}}}};
    auto request = neograph::make_provider_request(
        provider, std::move(model), std::move(history));
    auto prepared = provider.prepare(std::move(request));
    return provider.dispatch(std::move(prepared));
}
```

### Python

在 Python `3.9–3.14` 环境中可安装预编译 wheel 或从源码构建（依赖 `pydantic>=2.0`、`certifi>=2026.10.19`）。有关带类型 provider、图与 `LocalProgramHost` 的用法，请参见 [Python 绑定指南](docs/python-binding.md)：

```python
import neograph_engine as ng


@ng.node("double")
def double(state):
    return [ng.ChannelWrite("doubled", state.get("seed") * 2)]


definition = {
    "schema_version": ng.TOPOLOGY_SCHEMA_VERSION,
    "name": "minimal",
    "channels": {
        "seed": {"reducer": "overwrite"},
        "doubled": {"reducer": "overwrite"},
    },
    "nodes": {"double": {"type": "double"}},
    "edges": [
        {"from": ng.START_NODE, "to": "double"},
        {"from": "double", "to": ng.END_NODE},
    ],
}

engine = ng.GraphEngine.compile(definition, ng.NodeContext())
result = engine.run(ng.RunConfig(thread_id="t1", input={"seed": 21}))

print("doubled =", result.output["channels"]["doubled"]["value"])
print("trace:  ", result.execution_trace)
```

<a id="build-and-run"></a>
## 构建与运行

NeoGraph 需要 CMake `3.20+`、C++20 编译器、独立版 Asio（已内置 `1.38.2`）、`yyjson`（已内置）、`libcurl`（启用 MCP 客户端需 `8.5.0+`；从源码构建 `SchemaProvider` SDK 需 `7.88+`），以及用于完整 HTTPS/异步/A2A/ACP 构建的 OpenSSL 3：

```bash
cmake -S . -B build -DNEOGRAPH_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

在不联网拉取固定 GitHub 归档的离线/隔离环境下，请先将 `SchemaProvider`（`0.4.8`）安装到 `$SDK_PREFIX`，并提供 `neojson`（`v0.1.0`）与 `neomcp`（`v0.4.0`）的本地源码路径：

```bash
cmake -S . -B build \
  -DCMAKE_PREFIX_PATH="$SDK_PREFIX" \
  -DNEOGRAPH_FETCH_SCHEMAPROVIDER=OFF \
  -DNEOGRAPH_NEOJSON_SOURCE_DIR=/path/to/neojson \
  -DNEOGRAPH_FETCH_NEOJSON=OFF \
  -DNEOGRAPH_NEOMCP_SOURCE_DIR=/path/to/neomcp \
  -DNEOGRAPH_FETCH_NEOMCP=OFF \
  -DNEOGRAPH_BUILD_PYBIND=ON
cmake --build build -j
```

主要 CMake 构建选项（`CMakeLists.txt` 与 `cmake/*.cmake`）：

| 选项 | 默认值 | 说明 |
|---|---|---|
| `NEOGRAPH_BUILD_ASYNC` | `ON` | 构建 `neograph::async`（Asio/SSL HTTP、HTTPS、WebSocket、SSE 客户端） |
| `NEOGRAPH_BUILD_PROGRAM` | `OFF` | 构建可选的 `neograph::program`（`ProgramRuntime`、QuickJS ES2023 宿主） |
| `NEOGRAPH_BUILD_QUICKJS_CONTROL` | `OFF` | 当 `NEOGRAPH_BUILD_PROGRAM=ON` 时启用 QuickJS 运行时控制绑定 |
| `NEOGRAPH_BUILD_ZSTD` | `OFF`（与 `NEOGRAPH_BUILD_PROGRAM` 一致） | 当 `NEOGRAPH_BUILD_PROGRAM=ON` 时构建存储 v3 / RefCAS 所需的内置 `Zstd 1.6.0` 目标 |
| `NEOGRAPH_BUILD_WASM` / `NEOGRAPH_BUILD_WASM_JS` | `OFF` / `OFF` | 构建 Emscripten WebAssembly 目标与 JS 宿主模块（`NODEFS`、`PGlite`） |
| `NEOGRAPH_BUILD_LLM` | `ON` | 构建 `neograph::llm`（`SchemaProvider`、`Agent`） |
| `NEOGRAPH_BUILD_MCP_CLIENT` / `NEOGRAPH_BUILD_MCP_SERVER` | `ON` / `ON` | 构建基于 `neomcp` 的 MCP 客户端（`libcurl 8.5+`）与本地 MCP 服务端 |
| `NEOGRAPH_BUILD_A2A` / `NEOGRAPH_BUILD_ACP` | `ON` / `ON` | 构建 `neograph::a2a` 与 `neograph::acp` 协议适配器及服务端 |
| `NEOGRAPH_BUILD_POSTGRES` / `NEOGRAPH_BUILD_SQLITE` | `ON` / `ON` | 启用 PostgreSQL `16+`（`libpq`）与 SQLite `3.35+` 持久化存储 |
| `NEOGRAPH_BUILD_PYBIND` / `NEOGRAPH_BUILD_GRPC_CLIENT` / `NEOGRAPH_BUILD_GRPC` | `OFF` / `ON` / `OFF` | 构建 `pybind11 3.1.0` Python 模块、无依赖 `sp_grpc` gRPC 客户端及可选 `libgrpc++` gRPC 服务端 |
| `NEOGRAPH_FETCH_SCHEMAPROVIDER` / `_NEOJSON` / `_NEOMCP` | `ON` | 未提供显式 `*_SOURCE_DIR` 或已安装包时下载固定修订版归档 |

仓库还提供了 [scripts/verify_ci.py](scripts/verify_ci.py)，可通过显式指定 `--work-dir` 与 `--jobs` 在本地复现 CI 与打包验证关卡：

```bash
python3 scripts/verify_ci.py native-linux --work-dir build-ci --jobs auto
```

| 配置文件 | 范围与说明 |
|---|---|
| `native-linux` / `native-posix` / `native-windows` | 针对目标宿主操作系统的完整原生配置、构建与 CTest 套件 |
| `asan` / `tsan` / `msvc-asan` | Address/Undefined/LeakSanitizer、ThreadSanitizer 与 MSVC ASan 验证边界 |
| `install` | 已安装 CMake 包消费方检查（`--core-only`、`--program`、`--shared`、`--quickjs`） |
| `sdist` / `wheel` / `runtime-archive` | Python 源码发布包（`--release-tag v<version>`）、`cibuildwheel` Python 3.9–3.14 构建以及独立原生运行时归档 |
| `benchmark` / `bench-ab` / `quickjs-performance` | 微基准测试、相对 `--base <ref>` 的交替 A/B 对比与 QuickJS 关卡；参见 [CI 性能关卡](benchmarks/README.md#ci-performance-gates) |
| `grpc` / `fuzz` | 可选 gRPC GraphEngine 服务契约测试套件与 Clang libFuzzer 目标 |

<a id="build-configuration-and-further-reading"></a>
## 构建配置与延伸阅读

| 文档 | 用途 |
|---|---|
| [Doxygen C++ API 参考](https://fox1245.github.io/NeoGraph/) | 托管于 GitHub Pages 的自动生成 C++ 头文件参考 |
| [docs/README.md](docs/README.md) | 架构、协议、参考及运维文档总索引 |
| [docs/concepts.md](docs/concepts.md) | Core 通道、归约器、边、`Send`、`Command` 与检查点 |
| [docs/langgraph-migration.md](docs/langgraph-migration.md) | LangGraph-to-NeoGraph 迁移指南与渐进式披露智能体 `Skill` |
| [docs/program-guide.md](docs/program-guide.md) | QuickJS ES2023 Program、转换、租约、分叉与恢复 |
| [docs/python-binding.md](docs/python-binding.md) | Python `SchemaProvider`、带类型消息、`GraphEngine` 与 `LocalProgramHost` |
| [docs/mcp.md](docs/mcp.md) | MCP 客户端与服务端配置、协商版本与一致性测试 |
| [docs/a2a.md](docs/a2a.md) | Agent-to-Agent（A2A）客户端、服务端与协作指南 |
| [docs/acp.md](docs/acp.md) | Agent Client Protocol（ACP）服务端与 HTTP 传输 |
| [docs/ASYNC_GUIDE.md](docs/ASYNC_GUIDE.md) | C++20 协程与独立 Asio 执行内部机制 |
| [CustomNodeLoader](examples/custom_nodes/swappable_plugins/README.md) | 自定义节点 SDK 和插件切换指南 |
| [docs/ABI_POLICY.md](docs/ABI_POLICY.md) | ABI 兼容性、共享库代际与平台支持范围 |
| [docs/troubleshooting.md](docs/troubleshooting.md) | 离线 CMake 参数、平台/WASM 范围与运行时诊断 |
| [examples/README.md](examples/README.md) | C++ 示例程序 |
| [examples/native_plugins/README.md](examples/native_plugins/README.md) | 原生 C ABI v1 动态插件模板（C++、Rust `cdylib`） |
| [bindings/python/examples/README.md](bindings/python/examples/README.md) | Python 带类型 provider、图与实战示例 |
| [benchmarks/README.md](benchmarks/README.md) | 基准测试套件、A/B 关卡方法与运行器校准 |
| [CHANGELOG.md](CHANGELOG.md) | 发布历史与变更日志 |

## 免责声明

**使用本项目的全部风险由用户自行承担。** NeoGraph 严格按 **“现状（AS IS）”** 及 **“现有可用状态（AS AVAILABLE）”** 提供，包含其可能存在的全部缺陷。下载、编译、安装、嵌入、配置、运行、修改、分发或部署 NeoGraph（包括任何内置或第三方依赖），即表示您确认并同意**由您独自承担因使用本项目所产生的一切风险与后果**：

- **不提供任何担保**: 明确排除一切明示、默示或法定担保，包括但不限于适销性、特定用途适用性、所有权、不侵权、准确性、可靠性、安全性、持续可用性以及无缺陷或无漏洞的担保。
- **全面免除责任**: 在适用法律允许的最大范围内，无论基于合同、侵权、过失、严格责任或任何其他法律理论，即使事先已被告知可能发生此类损害，作者、版权持有人及贡献者均不对任何直接、间接、附带、特殊、惩戒性、惩罚性或后果性损害承担责任，包括但不限于数据丢失或损坏、检查点或数据库丢失、服务中断、安全漏洞或入侵、未授权操作、经济损失、利润损失或第三方索赔。
- **AI 工作流、嵌入式执行与外部集成**: 您对所有模型或大语言模型输出、幻觉或非预期行为、提示词注入风险、自主工具调用（包括 MCP、A2A、ACP、gRPC、HTTP 及宿主回调）、嵌入式代码或脚本执行（Program 源码、QuickJS、WebAssembly）、沙箱隔离、密钥与凭据管理、数据备份以及网络暴露承担全部责任。
- **第三方费用与尽力而为限制**: 运行 NeoGraph 期间产生的任何 API、Token、算力、存储、带宽或云服务费用均由您自行承担。运行时预算、步数限制、超时及保护机制仅为尽力而为的工程控制措施，并非计费上限或安全保证。
- **排除高风险用途**: NeoGraph 为 1.0 之前（pre-1.0）的软件，未针对安全关键型、医疗、生命维持、航空、核能、自主物理控制、金融交易或结算、法律或其他一旦故障可能导致死亡、人身伤害、严重财产或环境损害或监管责任的高风险或受监管环境进行设计、审计或认证。
- **无支持义务与合规责任**: 作者与贡献者无义务提供维护、技术支持、更新、补丁或安全修复。使用前的独立测试、安全审计以及遵守所有适用法律、法规与第三方服务条款均由您自行负责。

本免责声明中的任何内容均不排除或限制根据强制性适用法律不得排除的责任。本声明是对 [LICENSE](LICENSE) 中 MIT 许可证的补充，不修改或限制该许可证授予的权利。若翻译版本与英文原文或 [LICENSE](LICENSE) 存在任何差异，以英文原文和 [LICENSE](LICENSE) 为准。

## 许可证

MIT，见 [LICENSE](LICENSE)。第三方声明在 [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md) 中。
