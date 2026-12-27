# Binary Compatibility Policy

**Languages:** [English](ABI_POLICY.md) | [한국어](ABI_POLICY.ko.md) | [日本語](ABI_POLICY.ja.md) | [简体中文](ABI_POLICY.zh-CN.md)

## Version and loader contract

CMake reads the NeoGraph version from `pyproject.toml` and sets compiled public libraries' `VERSION` to that version and `SOVERSION` to its major component.

| Release line | Loader generation | Contract |
|---|---:|---|
| `0.x` | `0` | Pre-v1; announced rebuild boundaries can break binary compatibility. |
| `1.x` | `1` | Planned stable v1 policy; not a claim that v1 has shipped. |
| `N.x`, `N >= 2` | `N` | Major ABI boundary; rebuild consumers. |

`SOVERSION 0` gives pre-v1 packages a loader name, not interchangeable layouts. The loader cannot reject every incompatible `0.x` replacement. Read the target release notes, replace headers/libraries atomically and rebuild at every announced boundary. Do not hot-swap individual pre-v1 libraries into an existing process.

## Mandatory rebuild boundaries

- 0.18.1 changes C++ layouts in GraphRegistry, RunResources, ProgramInvocation and the compiler and bundle types. Rebuild C++ consumers and extensions together, even when WASM is disabled. The original C entry descriptor keeps its v1 size.

- Pre-`0.9.0` to `0.9.0+`: GraphNode removed eight legacy execution virtuals. Custom nodes implement `run(NodeInput)`; SyncGraphNode is an additive adapter.
- Later pre-v1 bounded-resource, UsageAccumulator-reservation and issue #216 changes: public layouts gained accounting, admission, cache and runtime-interposition state. Rebuild against matching headers.
- Typed-provider cutover: rebuild every C++ consumer and custom provider, with matching NeoGraph and SchemaProvider SDK headers/libraries. `CompletionParams`, `ChatCompletion`, `CompletionProvider`, `OpenAIProvider`, `RateLimitedProvider`, `SchemaPrimitiveRegistry`, the old descriptor interpreter and Responses WebSocket path were removed without aliases.
- Event-driven provider dispatch: CancelToken uses `std::stop_source` and exposes `stop_token()`. Old inline cancellation code is not compatible merely because `cancel`, `fork` and Asio-slot signatures remain.
- Drained cancellation-context detach: CancelToken's public layout now includes generation-fenced emission state. Rebuild NeoGraph and every native consumer together. Detach releases the completed slot handler before context destruction; it still requires drained operations and does not reset cancellation state.
- `ChatTool::strict`: the portable tool definition gained a member. `ChatTool` crosses the library boundary by value in `Tool::get_definition()` and `make_provider_request`, so rebuild NeoGraph, every native consumer and custom `Tool`, and Python extensions together.
- A future `1.0.0` boundary changes loader generation to `1` and requires rebuilding; the generation-1 freeze is a policy for that release.

## Exported interfaces

Provider has three subclass hooks: `get_name`, `family`, `prepare(ProviderRequest)`. Common `invoke(_async)` and `dispatch(_async)` consume owned typed requests and return immutable `sp::runtime::Result`; they are not paired virtual completion overrides.

CheckpointStore retains its legacy layout for the explicit adapter migration. Sync defaults fail instead of crossing into async overrides; async defaults offload sync overrides. New async-only backends implement AsyncCheckpointStore and use `adapt_async_checkpoint_store`; synchronous capability backends implement CheckpointStoreCore and use `adapt_checkpoint_store`. Rebuild at the announced pre-v1 boundaries; this adapter design does not authorize a shared-library-only replacement.

## SDK and Python boundaries

Core requires external `SchemaProvider::runtime`, even with LLM nodes disabled. The selected SDK release is `0.4.8` alpha, the public commit on the SDK's `main` line that `cmake/NeoGraphSchemaProvider.cmake` pins, interface revision `7`, shared-library ABI revision `7`, with out-of-line capability checks; this is not a stable-interface claim. Install matching SDK components together. Its `libsp_*.so.7` generation is separate from NeoGraph's loader generation and from Python's `abi3` wheel tag.

Interface 7 makes media typed: `sp::Media` replaces `sp::Image` in messages, outcomes and events. It also grows the request controls into each family's own types, and adds the non-chat endpoints and realtime sessions to the client. Public layouts change throughout, and NeoGraph's handshakes require interface 7 with its `RequiredProvider` capabilities. Rebuild SDK consumers, NeoGraph and Python extensions together; earlier headers or libraries are not interchangeable with interface 7. Blocking wrappers continue rejecting SDK event-loop and callback-worker re-entry. Native archive v3 / `spna3` is unchanged. Portable JSON is a separate format with its own version: NeoGraph writes provider messages, provider outcomes and runtime history records in v3, and still reads their v2 records, whose bytes are kept. A v3 provider outcome adds media parts, citations, typed tool result content, the error reason and the served model. Canonical outcome usage adds optional `provider_cost` only when monetary metadata is present; absence-only historical records retain their original bytes and do not fabricate costs.

Python exposes the typed provider contract, including prepared handles and immutable outcomes; there is no legacy completion shim. Install the extension and its matching libraries as one wheel. Do not replace a bundled NeoGraph or SDK library individually. Graph ChatMessage convenience values do not replace native ProviderMessage custody. See [Python binding](python-binding.md).

The wheel bundles the eight matching SDK runtime shared libraries (`core`, `json`, `descriptor`, `codecs`, `wire`, `grpc`, `transport`, `runtime`), including the curl-free wire layer and dependency-free `sp_grpc` client layer, not the SDK's C++ headers or CMake package. C++ consumers install the SDK separately. Source resolution prefers an explicit `NEOGRAPH_SCHEMAPROVIDER_SOURCE_DIR`, then an installed package, then the public revision-pinned archive fallback. Set `NEOGRAPH_FETCH_SCHEMAPROVIDER=OFF` for an offline build with an installed SDK; provide its prefix through `CMAKE_PREFIX_PATH`.

## Installed names and platform limits

On Linux, a shared library has a versioned file, a major-generation SONAME link and an unversioned linker name. NeoGraph shared libraries use `$ORIGIN` for sibling dependencies. macOS `.dylib`/`@loader_path` and Windows unsuffixed `.dll` naming remain packaging conventions. Static archives have no SONAME and do not remove transitive link requirements.

WASM runtime integration is not established. A wheel tag describes Python, ABI and platform compatibility only. See the [PyPA tag specification](https://packaging.python.org/en/latest/specifications/platform-compatibility-tags/).

## Verifying an installation

`python scripts/verify_ci.py install --work-dir <fresh-output> --jobs 2` runs the installed-consumer checks. Use `--shared`, `--core-only`, or `--program --quickjs` for the corresponding platform-supported consumer row. The driver works from a checkout or extracted sdist without Git or Bash.

## Dynamic Plugin C ABI (`NEOGRAPH_PLUGIN_ABI_V1`)

Custom dynamic libraries (`.so`, `.dylib`, `.dll`) loaded via `neograph::NativePlugin::load()` or Python `load_native_plugin()` bind through the pure-C v1 entry point `neograph_plugin_entry_v1` in `<neograph/plugin_abi.h>`:

- Structs use 64-bit natural-aligned C99/C11 layouts and carry `abi_version` and `struct_size`. Hosts reject unsupported versions or truncated structs; v1 descriptor arrays (`nodes`, `tools`, `program_controls`) use the fixed v1 struct element stride.
- No C++ exception or foreign panic may cross the C ABI boundary. Borrowed `neograph_plugin_byte_span_v1` inputs are valid only during the synchronous call; returned `neograph_plugin_owned_bytes_v1` buffers are copied by NeoGraph before invoking the plugin's allocator-domain `release` callback at most once.
- When `expected_sha256` or `require_sha256` is configured, NeoGraph canonicalizes the file path and verifies the SHA-256 digest before `dlopen` (`RTLD_LOCAL`) or `LoadLibraryExW`.
- NeoGraph retains a shared module lease across every registered node factory, compiled node instance, tool adapter, in-flight worker invocation, and `Program` native control binding, calling `plugin_destroy` and unloading the OS library only after all leases quiesce. WebAssembly hosts set `NATIVE_PLUGINS_AVAILABLE = false` and refuse with `NativePluginUnavailable`.

Export neograph_plugin_entry_v1 and optionally neograph_plugin_query_resources_v1 from [plugin_abi.h](../include/neograph/plugin_abi.h). The latter returns borrowed manifest JSON, UTF-8 skill text, raw WASM bytes and capability packs. Copying the spans and keeping a module lease lets the host release returned buffers through their own allocator. Existing entry-only plugins remain usable via NativePlugin.
