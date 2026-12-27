# NeoGraph

[![CI](https://github.com/fox1245/NeoGraph/actions/workflows/ci.yml/badge.svg)](https://github.com/fox1245/NeoGraph/actions/workflows/ci.yml)
[![Docs](https://img.shields.io/badge/docs-Doxygen%200.18.1-blue)](https://fox1245.github.io/NeoGraph/)
[![PyPI](https://img.shields.io/pypi/v/neograph-engine)](https://pypi.org/project/neograph-engine/)
[![Python](https://img.shields.io/badge/python-3.9%E2%80%933.14-blue)](pyproject.toml)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-blue)](CMakeLists.txt)
[![License: MIT](https://img.shields.io/badge/license-MIT-green)](LICENSE)

**Languages:** [English](README.md) | [한국어](README.ko.md) | [日本語](README.ja.md) | [简体中文](README.zh-CN.md)

NeoGraph `0.18.1` is a C++20 stateful graph workflow engine and durable agent program runtime ("LangGraph for C++"), with optional Python (`3.9–3.14`) and Emscripten WebAssembly bindings. See the generated [API reference](https://fox1245.github.io/NeoGraph/) for complete C++ header documentation.

## Overview

NeoGraph separates deterministic superstep graph execution (`neograph::graph`) from durable JavaScript/native control programs (`neograph::program`) and typed external LLM provider contracts (`SchemaProvider` `0.4.8`):

- **Stateful Graph Execution (`neograph::graph`)**: Pregel-style parallel supersteps over typed channels and reducers (including `StableFirst`), dynamic `Send` fan-out, `Command` routing, interrupts and human-in-the-loop resume, `CheckpointDurability` (`PerStep` and `AtBarriers`), time-travel replay, and verified `NEOGRAPH_PLUGIN_ABI_V1` dynamic native plugins (`NativePlugin` / `load_native_plugin`).
- **Durable Storage v3 & RefCAS**: Record Format v3 envelopes and shared content-addressed blobs (`RefCAS`) compressed with vendored `Zstd 1.6.0` across In-Memory, SQLite (`3.35+` host / `3.54.1` bundled in Linux wheels), PostgreSQL `16+`, and Emscripten WebAssembly stores (`SQLite NODEFS`, `PGlite`).
- **Durable ProgramRuntime (`neograph::program`)**: Sandboxed QuickJS ES2023 `define()` + `main()` execution (and `TrustedNative` C ABI plugin bindings) backed by `ProgramStore` and `ProgramTransitionStore` atomic compare-and-publish (CAS), lease fencing and `reconnect()`, `fork()`, `GateEvaluator`, child synthesis gateway (`proposal -> compile -> admit -> publish`), `ProviderCallBroker` monetary microunit holds/tiers, and `ProgramEventSink` outboxes.
- **Typed Providers & Agent Protocols**: `SchemaProvider` SDK `0.4.8` (interface revision 7 / shared ABI 7, `spna3`, `sp_grpc`), `neojson v0.1.0`, `neomcp v0.4.0` (MCP `2025-11-25`..`2024-11-05` HTTP/stdio), A2A client/server, ACP server, dependency-free schema-driven gRPC client (`neograph::grpc_client` / `neograph_engine.grpc`) plus optional `libgrpc++` inbound servers, and standalone Asio `1.38.2` + `cpp-httplib 0.67.0` async coroutines.
- **Selective CI Gating**: `scripts/check_ci_relevance.py` skips heavy native, wheel, and protocol-interop suites on documentation-only or packaging-metadata-only pull requests while failing closed on build, dependency, or version changes.

## Core and ProgramRuntime

NeoGraph splits graph state execution from durable program orchestration so each layer carries a narrow, verifiable responsibility. See [Core Concepts](docs/concepts.md) and the [Program Guide](docs/program-guide.md) for the full programming model.

| Layer | Namespace / Module | Core Responsibilities |
|---|---|---|
| **Core** | `neograph::graph` (`GraphEngine`) | Compiled graph topology validation, typed channels and reducers (`StableFirst`), deterministic supersteps, `Send` / `Command`, interrupt/resume, step checkpoints (`PerStep` / `AtBarriers`), `ProviderCallBroker`, `NativePlugin` C ABI v1 |
| **ProgramRuntime** | `neograph::program` (`ProgramHost`, QuickJS) | Admitted `ProgramVersion` compilation, QuickJS ES2023 `define()` / `main()`, atomic CAS journal transitions, leases & `reconnect()`, `fork()`, `GateEvaluator`, child synthesis gateway, `ProgramEventSink` |
| **Storage v3 & Codecs** | `Record Format v3`, `RefCAS`, `Zstd 1.6.0` | Immutable format-v3 envelopes, deduplicated `RefCAS` shared blobs, checkpoint/transition persistence on In-Memory, SQLite, PostgreSQL `16+`, and WASM JS host adapters (`NODEFS`, `PGlite`) |
| **Providers & Protocols** | `neograph::llm`, `mcp`, `a2a`, `acp`, `grpc` | `SchemaProvider` `0.4.8` typed `ProviderOutcome` contracts, OpenRouter routing, Responses retention, `neomcp v0.4.0` MCP client/server, A2A, ACP, `sp_grpc` gRPC client and optional `libgrpc++` server |

## Architecture

The two architecture maps show NeoGraph `0.18.0` module layering, storage/protocol bindings, external pinned dependencies, and the end-to-end `Program` execution lifecycle. Teal boxes mark entry surfaces and storage backends; blue marks Core engine, foundation, and recovery components; purple marks `ProgramRuntime` and its lifecycle transitions; grey boxes mark pinned external dependencies outside NeoGraph. Generated from [`docs/images/architecture-map.tex`](docs/images/architecture-map.tex).

![NeoGraph 0.18.0 modules, execution stack, storage, and external dependencies](docs/images/architecture-map-1.svg)

![Program run lifecycle: admission, execution, transitions, child synthesis, and recovery](docs/images/architecture-map-2.svg)

## Quick Start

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

Install prebuilt wheels or build from source with Python `3.9–3.14` (`pydantic>=2.0`, `certifi>=2026.10.19`), and see the [Python binding guide](docs/python-binding.md) for typed providers, graphs, and `LocalProgramHost`:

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

## Build and Run

NeoGraph requires CMake `3.20+`, a C++20 compiler, standalone Asio (`1.38.2` bundled), `yyjson` (bundled), `libcurl` (`8.5.0+` when MCP client is enabled; `7.88+` for `SchemaProvider` SDK source builds), and OpenSSL 3 for full HTTPS/async/A2A/ACP builds:

```bash
cmake -S . -B build -DNEOGRAPH_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

For air-gapped or offline builds without fetching pinned GitHub archives, pre-install `SchemaProvider` (`0.4.8`) into `$SDK_PREFIX` and supply local checkouts of `neojson` (`v0.1.0`) and `neomcp` (`v0.4.0`):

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

Key CMake configuration options (`CMakeLists.txt` and `cmake/*.cmake`):

| Option | Default | Description |
|---|---|---|
| `NEOGRAPH_BUILD_ASYNC` | `ON` | Build `neograph::async` (Asio/SSL HTTP, HTTPS, WebSocket, SSE client) |
| `NEOGRAPH_BUILD_PROGRAM` | `OFF` | Build optional `neograph::program` (`ProgramRuntime`, QuickJS ES2023 host) |
| `NEOGRAPH_BUILD_QUICKJS_CONTROL` | `OFF` | Enable QuickJS runtime-control bindings when `NEOGRAPH_BUILD_PROGRAM=ON` |
| `NEOGRAPH_BUILD_ZSTD` | `OFF` (matches `NEOGRAPH_BUILD_PROGRAM`) | Build private vendored `Zstd 1.6.0` targets when `NEOGRAPH_BUILD_PROGRAM=ON` |
| `NEOGRAPH_BUILD_WASM` / `NEOGRAPH_BUILD_WASM_JS` | `OFF` / `OFF` | Emscripten WebAssembly targets and JS-host module (`NODEFS`, `PGlite`) |
| `NEOGRAPH_BUILD_LLM` | `ON` | Build `neograph::llm` (`SchemaProvider`, `Agent`) |
| `NEOGRAPH_BUILD_MCP_CLIENT` / `NEOGRAPH_BUILD_MCP_SERVER` | `ON` / `ON` | Build `neomcp`-backed MCP client (`libcurl 8.5+`) and local MCP servers |
| `NEOGRAPH_BUILD_A2A` / `NEOGRAPH_BUILD_ACP` | `ON` / `ON` | Build `neograph::a2a` and `neograph::acp` protocol adapters and servers |
| `NEOGRAPH_BUILD_POSTGRES` / `NEOGRAPH_BUILD_SQLITE` | `ON` / `ON` | Enable PostgreSQL `16+` (`libpq`) and SQLite `3.35+` durable stores |
| `NEOGRAPH_BUILD_PYBIND` / `NEOGRAPH_BUILD_GRPC_CLIENT` / `NEOGRAPH_BUILD_GRPC` | `OFF` / `ON` / `OFF` | Build `pybind11 3.1.0` Python module, dependency-free `sp_grpc` gRPC client, and optional `libgrpc++` gRPC servers |
| `NEOGRAPH_FETCH_SCHEMAPROVIDER` / `_NEOJSON` / `_NEOMCP` | `ON` | Fetch revision-pinned archives when explicit `*_SOURCE_DIR` / `find_package` is absent |

The repository also provides [scripts/verify_ci.py](scripts/verify_ci.py) to mirror local and CI verification gates with an explicit `--work-dir` and `--jobs`:

```bash
python3 scripts/verify_ci.py native-linux --work-dir build-ci --jobs auto
```

| Profile | Scope & Description |
|---|---|
| `native-linux` / `native-posix` / `native-windows` | Full native configure, build, and CTest suite for the target host OS |
| `asan` / `tsan` / `msvc-asan` | Address/Undefined/LeakSanitizer, ThreadSanitizer, and MSVC ASan verification boundaries |
| `install` | Installed CMake package consumer checks (`--core-only`, `--program`, `--shared`, `--quickjs`) |
| `sdist` / `wheel` / `runtime-archive` | Python source distribution (`--release-tag v<version>`), `cibuildwheel` Python 3.9–3.14 builds, and standalone native runtime archives |
| `benchmark` / `bench-ab` / `quickjs-performance` | Microbenchmarks, interleaved A/B comparisons against `--base <ref>`, and QuickJS gates; see [CI performance gates](benchmarks/README.md#ci-performance-gates) |
| `grpc` / `fuzz` | Optional gRPC GraphEngine service contract suite and Clang libFuzzer targets |

## Build Configuration and Further Reading

| Resource | Purpose |
|---|---|
| [Doxygen C++ API Reference](https://fox1245.github.io/NeoGraph/) | Generated C++ header reference hosted on GitHub Pages |
| [docs/README.md](docs/README.md) | Complete index of architecture, protocol, reference, and operational docs |
| [docs/concepts.md](docs/concepts.md) | Core channels, reducers, edges, `Send`, `Command`, and checkpoints |
| [docs/langgraph-migration.md](docs/langgraph-migration.md) | LangGraph-to-NeoGraph migration guide and progressive-disclosure agent `Skill` |
| [docs/program-guide.md](docs/program-guide.md) | QuickJS ES2023 Programs, transitions, leases, fork, and recovery |
| [docs/python-binding.md](docs/python-binding.md) | Python `SchemaProvider`, typed messages, `GraphEngine`, and `LocalProgramHost` |
| [docs/mcp.md](docs/mcp.md) | MCP client and server setup, negotiated revisions, and conformance |
| [docs/a2a.md](docs/a2a.md) | Agent-to-Agent (A2A) client, server, and collaboration guide |
| [docs/acp.md](docs/acp.md) | Agent Client Protocol (ACP) server and HTTP transport |
| [docs/ASYNC_GUIDE.md](docs/ASYNC_GUIDE.md) | C++20 coroutine and standalone Asio execution internals |
| [CustomNodeLoader](examples/custom_nodes/swappable_plugins/README.md) | Custom node SDK and plugin swap guide |
| [docs/ABI_POLICY.md](docs/ABI_POLICY.md) | ABI compatibility, shared library generation, and platform scope |
| [docs/troubleshooting.md](docs/troubleshooting.md) | Offline CMake flags, platform/WASM scope, and runtime diagnostics |
| [examples/README.md](examples/README.md) | C++ example programs |
| [examples/native_plugins/README.md](examples/native_plugins/README.md) | Native C ABI v1 dynamic plugin templates (C++, Rust `cdylib`) |
| [bindings/python/examples/README.md](bindings/python/examples/README.md) | Python typed provider, graph, and cookbook examples |
| [benchmarks/README.md](benchmarks/README.md) | Benchmark suites, A/B gate methodology, and runner calibration |
| [CHANGELOG.md](CHANGELOG.md) | Release history and changelog |

## Disclaimer

**USE AT YOUR OWN RISK.** NeoGraph is provided strictly **"AS IS"** and **"AS AVAILABLE"**, with all faults. By downloading, compiling, installing, embedding, configuring, executing, modifying, distributing, or deploying NeoGraph (including any vendored or third-party dependencies), you acknowledge and agree that **you assume sole and exclusive responsibility for every risk and consequence arising from its use**:

- **No warranties**: All express, implied, and statutory warranties are disclaimed, including any warranties of merchantability, fitness for a particular purpose, title, non-infringement, accuracy, reliability, security, continuous availability, or freedom from defects or vulnerabilities.
- **Exclusion of liability**: To the maximum extent permitted by applicable law, in no event shall the authors, copyright holders, or contributors be liable for any direct, indirect, incidental, special, exemplary, punitive, or consequential damages — including data loss or corruption, checkpoint or database loss, service downtime, security breaches, unauthorized actions, financial loss, lost profits, or third-party claims — under any theory of liability (contract, tort, negligence, strict liability, or otherwise), even if advised of the possibility of such damages.
- **AI workflows, embedded execution, and integrations**: You are solely responsible for all model or LLM outputs, hallucinated or unintended actions, prompt-injection exposure, autonomous tool calls (including MCP, A2A, ACP, gRPC, HTTP, and host callbacks), embedded code or script execution (Program sources, QuickJS, WebAssembly), sandboxing, secrets and credential management, backups, and network exposure.
- **Third-party charges and best-effort limits**: Any API, token, compute, storage, bandwidth, or cloud-provider costs incurred while running NeoGraph are borne solely by you. Runtime budgets, step limits, timeouts, and guards are best-effort engineering controls, not billing caps or security guarantees.
- **High-risk uses excluded**: NeoGraph is pre-1.0 software and is not designed, audited, or certified for safety-critical, medical, life-support, aviation, nuclear, autonomous physical control, financial trading or settlement, legal, or other high-risk or regulated environments where failure could lead to death, personal injury, severe property or environmental damage, or regulatory liability.
- **No support obligation; compliance**: The authors and contributors have no obligation to provide maintenance, support, updates, patches, or security fixes. You are solely responsible for independent testing, security auditing, and compliance with all applicable laws, regulations, and third-party terms of service.

Nothing in this disclaimer excludes or limits liability that cannot be excluded under mandatory applicable law. This notice supplements, and does not alter or restrict the rights granted under, the MIT License in [LICENSE](LICENSE). In the event of any discrepancy between translated versions and this English text or [LICENSE](LICENSE), this English text and [LICENSE](LICENSE) govern.

## License

MIT; see [LICENSE](LICENSE). Third-party notices are in [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).
