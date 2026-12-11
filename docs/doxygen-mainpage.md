# NeoGraph C++ API Reference {#mainpage}

**Languages:** [English](doxygen-mainpage.md) | [한국어](doxygen-mainpage.ko.md) | [日本語](doxygen-mainpage.ja.md) | [简体中文](doxygen-mainpage.zh-CN.md)

NeoGraph `0.18.0` is a C++20 stateful graph workflow and durable agent program runtime library ("LangGraph for C++"), with optional Python (`3.9–3.14`) and Emscripten WebAssembly bindings. This site is the **generated reference** for the public C++ headers in `include/neograph/`.

## Where to start

If you're new to NeoGraph, **read the narrative docs first** — this generated reference is for looking up class signatures once you know what you're looking for.

| For | Go to |
|---|---|
| What NeoGraph is, architecture overview, and build setup | [README](https://github.com/fox1245/NeoGraph#readme) |
| Mental model — Core channels, reducers, edges, `Send`, `Command` | [Core Concepts](https://github.com/fox1245/NeoGraph/blob/master/docs/concepts.md) |
| Migrating from LangGraph (Python, JS/WASM, C ABI plugins, gRPC) | [LangGraph Migration Guide](https://github.com/fox1245/NeoGraph/blob/master/docs/langgraph-migration.md) |
| Durable QuickJS Programs, transitions, leases, fork, and replay | [Program Guide](https://github.com/fox1245/NeoGraph/blob/master/docs/program-guide.md) |
| Python bindings (`SchemaProvider`, `Graph`, `LocalProgramHost`) | [Python binding guide](https://github.com/fox1245/NeoGraph/blob/master/docs/python-binding.md) |
| MCP, A2A, and ACP protocol integrations | [MCP Guide](https://github.com/fox1245/NeoGraph/blob/master/docs/mcp.md) |
| Symptom-first fixes and dependency troubleshooting | [Troubleshooting](https://github.com/fox1245/NeoGraph/blob/master/docs/troubleshooting.md) |
| C++ examples (verification reported separately) | [examples/](https://github.com/fox1245/NeoGraph/tree/master/examples) |
| Python typed provider and graph examples | [bindings/python/examples/](https://github.com/fox1245/NeoGraph/tree/master/bindings/python/examples) |
| Async / coroutine internals | [ASYNC_GUIDE](https://github.com/fox1245/NeoGraph/blob/master/docs/ASYNC_GUIDE.md) |

## Architecture

Modules, storage backends (Record Format v3 + `RefCAS` + vendored `Zstd 1.6.0`), external dependencies (`SchemaProvider` 0.4.8, `neojson` v0.1.0, `neomcp` v0.4.0), and the durable `Program` lifecycle ([TikZ source](https://github.com/fox1245/NeoGraph/blob/master/docs/images/architecture-map.tex)):

![NeoGraph 0.18.0 modules, execution stack, storage, and external dependencies](images/architecture-map-1.svg)

![Program run lifecycle: admission, execution, transitions, child synthesis, and recovery](images/architecture-map-2.svg)

## Top-level header

The convenience header pulls in the core and graph engine API:

```cpp
#include <neograph/neograph.h>

using namespace neograph;
using namespace neograph::graph;
```

Sub-namespaces:

- `neograph`                  — foundation types (`Provider`, `Tool`, `ChatMessage`, `NativePlugin` / `NEOGRAPH_PLUGIN_ABI_V1`, hooks, strict runtime, tenant stores)
- `neograph::graph`           — `GraphEngine`, channels/reducers (`StableFirst`), nodes, checkpoints, `ProviderCallBroker`
- `neograph::program`         — QuickJS ES2023 `ProgramRuntime`, `ProgramStore`, `ProgramTransitionStore`, `GateEvaluator`, child synthesis
- `neograph::llm`             — `SchemaProvider`, `Agent`; typed SDK runtime
- `neograph::mcp`             — Model Context Protocol client and servers (HTTP/stdio)
- `neograph::harness`         — Harness contract primitives
- `neograph::a2a`             — Agent-to-Agent (A2A) client, server, and collaboration adapters
- `neograph::acp`             — Agent Client Protocol (ACP) server and HTTP transport
- `neograph::grpc`            — dependency-free `SchemaProvider::grpc` client (`neograph::grpc_client`: `GrpcGraphClient`, `GrpcRemoteTool`, `GrpcTool`, `GrpcCheckpointStore`) plus optional `libgrpc++` inbound servers (`GraphService`, `ToolService`)
- `neograph::async`           — coroutine + standalone Asio `io_context` HTTP/HTTPS/WS/SSE infrastructure
- `neograph::observability`   — tracing, metrics, and runtime event sinks
- `neograph::tenant`          — per-tenant isolation and resource accounting
- `neograph::history`         — run history queries and timeline projections
- `neograph::research`        — evidence ledger and SQLite research stores
- `neograph::util`            — concurrency primitives (`request_queue`, request batching)
- `neograph::provider_codec`  — typed `ProviderOutcome` serialization helpers

## A first program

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

`SchemaProvider` accepts an admitted `sp::descriptor::ValidatedDescriptor`, `sp::runtime::Options` and optional `SchemaProvider::Defaults`. Descriptor loading is closed/versioned data admission, not a request/response interpreter or arbitrary primitive registry. Credentials belong in runtime options, not public descriptor files. Defaults contain only typed OpenRouter routing and Responses retention (`responses_store`); the latter is valid only for Responses. Hosted OpenRouter routing, retention and JSON formats remain declared typed controls. Images, Veo and Decisions use separate NeoGraph typed clients and separate authorization; they do not inherit an SDK chat grant.

A provider call returns `sp::runtime::Result`: an immutable, owned `std::shared_ptr<const sp::Outcome>`, containing `sp::Completion` or `sp::Failure`. Retain the whole outcome, not only display text. Ordered messages/parts, retained native continuation and family-supplied wire evidence, ordered raw observations, stop evidence and genuine attempt metadata survive the call and client destruction. Usage counters are nullable `uint64_t` values with evidence, stage and quality: missing is unknown, never zero. A failure retains its original partial outcome. `ProviderFailure::outcome()` and `ProviderObserverError::outcome()` preserve that result; the latter also preserves the observer exception in `cause()`.

Wire evidence is family-supplied and optional: `sp::Completion::wire_envelope` may be null (`ProviderCompletion.wire_envelope` is `None` in Python). Buffered Chat currently retains the full response JSON in `raw_events` as a `RawWire` with `type == "chat.completion"` and the document in `payload`; it leaves `wire_envelope` null. Read the evidence where the family retains it; no fallback envelope is fabricated. Native continuation and raw buffers remain protected evidence, excluded from trace payloads.

This is a source and binary break from pre-0.16 APIs: recompile every C++ consumer and custom provider with matching headers/libraries. `CompletionParams`, `ChatCompletion`, `CompletionProvider`, `OpenAIProvider`, `RateLimitedProvider`, `SchemaPrimitiveRegistry`, the descriptor interpreter and Responses WebSocket path are removed, with no aliases or compatibility bridges. The pinned SDK target is `0.4.8` alpha (interface revision 7 / shared ABI 7, `spna3`, `sp_grpc`, out-of-line capability checks); alpha is not a stable API promise.

Python uses `SchemaProvider(ValidatedDescriptor, ProviderRuntimeOptions, SchemaProviderDefaults)` and `make_provider_request` with typed `ProviderMessage` parts. `prepare` returns a `PreparedProviderRequest`; `dispatch` consumes it once, while `invoke` prepares and dispatches a request. `ProviderOutcome` retains immutable completion/failure/partial views and unknown usage as `None`. Graph `ChatMessage` is a separate convenience type, not a provider-message alias. Blocking provider calls release the GIL; Python async callers can use `asyncio.to_thread`. See the [`Python binding guide`](https://github.com/fox1245/NeoGraph/blob/master/docs/python-binding.md) for constructors, errors, and limits.

If post-effect accounting or terminal-receipt persistence fails after a real result exists, `ProviderDispatchOutcomePersistenceError` retains the original immutable result in `outcome()` and the original persistence exception in `cause()`. If delivery also failed, `delivery_error()` retains the original observer exception. Successful persistence followed by observer failure rethrows that original observer exception unchanged; an unknown/no-result transport failure does not fabricate an outcome.

## Reference index

The class list, file list, and namespace list in the sidebar are generated from headers under `include/neograph/`. [Class list](annotated.html) is the most useful entry point.

## Source

Project home: <https://github.com/fox1245/NeoGraph>

License: MIT.
