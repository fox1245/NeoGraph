# Python Binding

**Languages:** [English](python-binding.md) | [한국어](python-binding.ko.md) | [日本語](python-binding.ja.md) | [简体中文](python-binding.zh-CN.md)

`neograph-engine` is the pybind11 surface of the same C++ runtime. The wheel enables Core, LLM, Program/QuickJS, MCP, dependency-free `sp_grpc` client (`neograph_engine.grpc`), verified dynamic native plugins (`load_native_plugin`), and SQLite runtime durability; optional source builds expose only the components they compile.

This guide requires a wheel built against SchemaProvider SDK `0.4.8`, interface revision `7` and shared-library ABI revision `7`; install its bundled components together. Older wheels that expose `complete` use a different provider interface; they cannot run the typed examples below.

```bash
pip install neograph-engine
```

## Typed provider requests and outcomes

`Provider` separates request preparation from dispatch. `SchemaProvider` validates and encodes a family-specific request through the SchemaProvider SDK. A `PreparedProviderRequest` holds that native preparation until one dispatch consumes it.

| Operation | Python signature | Result |
|---|---|---|
| Admit a descriptor | `load_provider_descriptor(source: str, policy=None)` | `ValidatedDescriptor`; invalid closed JSON raises `ValueError` |
| Construct a provider | `SchemaProvider(descriptor, options, defaults)` | Provider with admitted endpoint/family and runtime policy |
| Build a request | `make_provider_request(provider, model, messages, tools=[], controls=ProviderControls(), mode=ProviderMode.Collect)` | Typed `ProviderRequest` |
| Prepare | `provider.prepare(request)` | `PreparedProviderRequest` |
| Dispatch once | `provider.dispatch(prepared)` | Owned `ProviderOutcome` |
| Prepare and dispatch | `provider.invoke(request)` | Owned `ProviderOutcome` |

`model` is explicit. `ProviderControls` supplies typed limits and generation controls, including `max_output_tokens`, `temperature` and `top_p`. The factory constructs the SDK's family-specific payload; a raw dictionary cannot replace that payload. Set `request.mode` to `ProviderMode.Stream` to request streaming; setting `on_event` alone does not select it. `request` also carries `cancel_token`, `on_event`, `observer_limits` and optional `timeout_ms`.

`ProviderControls.provider` and `response_format`, `SchemaProviderDefaults.provider`, `OpenRouterRouting.max_price`, and `ProviderToolResult.host` return detached optional records. If present, read the record, edit it, then assign it back to the property; changing `controls.provider.order` alone does not update the controls. Assign `None` to clear a record.

Assigning a representable nonnegative `request.timeout_ms` starts an absolute deadline immediately. Set it just before preparation; later reads report milliseconds remaining, clamped to zero once expired. Leaving it `None` uses the provider's default timeout at preparation. Waiting with a prepared handle does not renew its deadline.

### Descriptor and runtime policy

The descriptor is closed, versioned JSON accepted by `load_provider_descriptor`. It admits the family, `base_url`, routes, field bindings and authentication rules. The request supplies `model`; runtime options supply credentials. `ProviderRuntimeOptions` supplies `api_key`, `default_timeout_ms`, `ca_file`, `workers` and the SDK's transport/resource limits. `SchemaProviderDefaults` supplies typed provider defaults. Keep credentials in runtime options, outside descriptor files and logs.

`ProviderDescriptorPolicy.identity` returns Python `bytes` containing the SDK policy's raw SHA-256 digest. Use `policy.identity.hex()` for display; the identity itself is neither UTF-8 text nor a hex-string alias.

The current transport uses libcurl. There is no `prefer_libcurl` switch, runtime endpoint override or WebSocket transport. The [C++ provider reference](reference-en.md) explains descriptor admission and supported request families.

Start the one-request loopback peer from the [SDK usage guide](https://github.com/fox1245/SchemaProvider/blob/poc/curl-asio-transport/docs/USAGE.md#run-the-first-request-without-a-hosted-api), then run this text-only example in another terminal. The endpoint, model and output cap match that peer. It sends no credentials. For an HTTPS peer, set its trusted CA through `NG_EXAMPLE_CA_FILE`. For a hosted endpoint, explicitly change the descriptor origin and request model and supply credentials for that origin in runtime options; hosted calls may incur charges.

```python
import json
import os
import neograph_engine as ng
from neograph_engine.llm import SchemaProvider

descriptor = ng.load_provider_descriptor(json.dumps({
    "descriptor_version": 1,
    "revision": 1,
    "id": "python-guide-chat",
    "family": "openai.chat",
    "connection": {
        "base_url": "http://127.0.0.1:8765",
        "paths": {
            "buffered": "/v1/chat/completions",
            "streaming": "/v1/chat/completions",
        },
    },
    "bindings": {
        "model": "model", "messages": "messages", "stream": "stream",
        "max_output_tokens": "max_tokens", "usage": ["usage"],
    },
    "stop_reasons": {"stop": "EndTurn", "length": "MaxTokens",
                     "tool_calls": "ToolUse", "content_filter": "ContentFilter"},
}))
options = ng.ProviderRuntimeOptions(
    api_key="",
    ca_file=os.getenv("NG_EXAMPLE_CA_FILE", ""),
    default_timeout_ms=30_000,
)
provider = SchemaProvider(descriptor, options=options)
controls = ng.ProviderControls()
controls.max_output_tokens = 64
request = ng.make_provider_request(
    provider, "example-model",
    [ng.ProviderMessage(role=ng.ProviderRole.User, parts=[ng.Text("Say hello.")])],
    controls=controls,
)
prepared = provider.prepare(request)
outcome = provider.dispatch(prepared)
print("consumed:", prepared.consumed)
if outcome.failure is not None:
    print("failed:", outcome.failure.error.kind,
          outcome.failure.error.safe_message)
else:
    print(outcome.text)
count = outcome.usage.output_total
print("output tokens:", count.value if count is not None else "unknown")
```

`provider.invoke(request)` combines preparation and dispatch when you do not need the handle. `outcome.text` is a visible-text projection; `outcome.messages` retains the full typed parts. A missing usage counter prints `unknown`; a reported zero prints `0`.

Expected output with the linked synthetic peer:

```text
consumed: True
Hello.
output tokens: 0
```

Remove the peer's entire `usage` member and restart it to exercise the missing-counter path; the last line should become `output tokens: unknown`. This checks protocol mapping, not a real model's token counting.

### Family controls

Portable controls (`max_output_tokens`, `temperature`, `reasoning_effort`, `store`, ...) are members of `ProviderControls`; each family's own controls are in its nest: `chat`, `responses`, `messages`, `generate` and `interactions`. A call applies the nest of its provider's family and ignores the others, so one `ProviderControls` can serve a graph whose nodes call different families. A portable control the family cannot express still raises `ValueError`. These fragments construct controls without dispatch. Keep the first loopback request unchanged: OpenRouter-only controls reject that unadmitted origin before I/O.

```python
controls = ng.ProviderControls()
controls.max_output_tokens = 4096

# Chat Completions (OpenRouter-only members need a declared OpenRouter origin).
reasoning = ng.ChatReasoningOptions()
reasoning.effort = "low"
reasoning.enabled = True
controls.chat.reasoning = reasoning
controls.chat.usage_include = True
controls.chat.models = ["openai/gpt-6-luna", "openai/gpt-5.6-luna"]
routing = ng.OpenRouterRouting()
price = ng.OpenRouterMaxPrice()
price.prompt_nano_usd = 75_000_000       # 0.075 USD per million prompt tokens
price.completion_nano_usd = 300_000_000  # 0.30 USD per million completion tokens
routing.max_price = price
controls.provider = routing

# Responses: hosted tools the service runs.
image = ng.ResponsesImageGenerationTool()
image.size = "1024x1024"
controls.responses.hosted_tools = [image, ng.ResponsesWebSearchTool()]
controls.responses.verbosity = ng.ResponsesVerbosity.Low
controls.responses.include = [ng.ResponsesInclude.ReasoningEncryptedContent]

# Anthropic Messages: thinking, effort, caching and server tools.
controls.messages.thinking_mode = ng.MessagesThinkingMode.Adaptive
controls.messages.output_effort = ng.MessagesOutputEffort.High
search = ng.MessagesToolDefinition()
search.type = "web_search_20250305"
search.name = "web_search"
search.max_uses = 3
controls.messages.tools = [search]

# Gemini generateContent: speech output.
controls.generate.response_modalities = [ng.GeminiResponseModality.Audio]
voice = ng.GeminiVoiceConfig()
voice.prebuilt_voice_name = "Kore"
speech = ng.GeminiSpeechConfig()
speech.voice_config = voice
controls.generate.speech_config = speech

# The same controls, written as data. Unknown keys are refused.
controls = ng.ProviderControls.from_dict({
    "max_output_tokens": 4096,
    "responses": {"hosted_tools": [{"type": "image_generation", "size": "1024x1024"},
                                   {"type": "web_search"}]},
    "generate": {"response_modalities": ["Audio"],
                 "speech_config": {"voice_config": {"prebuilt_voice_name": "Kore"}}},
})
```

Default-construct records, then assign fields, or build them with `from_dict`: every controls class and the SDK types of its nests take a dict, refuse unknown keys, take enum member names (`"Audio"`), and pick a hosted tool, built-in tool or response format class from its `"type"` (`"image_generation"`, `"google_search"`, `"audio"`). A Responses hosted tool type the SDK has no class for becomes `ResponsesOpenRouterServerTool` (`openrouter:` types) or `ResponsesGenericHostedTool`, which the SDK policy must admit. The nests themselves are live (`controls.generate.speech_config = ...` changes `controls`), but optional records and vectors inside them return detached copies: edit and assign back. `OpenRouterRouting.max_price` is one: `routing.max_price.prompt_nano_usd = ...` edits a copy, so build an `ng.OpenRouterMaxPrice` and assign the whole object. Its amounts are integer nanoUSD, `prompt_nano_usd` and `completion_nano_usd` per million tokens, `image_nano_usd`, `audio_nano_usd` and `request_nano_usd`, sent as exact decimal USD (`75_000_000` is `0.075`); at least one is required and none may exceed 2**53. `SchemaProviderDefaults.provider` merges `max_price` like the other routing fields: a request's own replaces the default. `ChatReasoningOptions` also has `max_tokens` and `exclude`. `chat.reasoning`, `chat.include_reasoning`, `chat.usage_include`, `chat.models`, `chat.plugins` and `chat.image_config` require a declared OpenRouter origin; scalar `reasoning_effort`, `service_tier`, typed routing and response formats remain available. The flat members of 0.15 (`chat_reasoning`, `responses_include`, `messages_tool_choice`, `gemini_thinking_level`, ...) still work in 0.16.0 and move into their nests; another family refuses them as in 0.15, and setting one and its nest member raises `ValueError`. They are removed in 0.17.0.

Responses verbosity is `Low/Medium/High`, truncation `Disabled/Auto`; include also supports `WebSearchSources`, `FileSearchResults`, `MessageOutputTextLogprobs`, `ComputerCallOutputImageUrl`, `CodeInterpreterCallOutputs`. `responses.include = None` preserves the default encrypted-reasoning include; an explicit list, including `[]`, selects that list and may make later native replay ineligible. Existing store, reasoning, hosted tools and tool-call caps remain typed.

Messages thinking is `Manual/Adaptive/Disabled`. Manual requires `thinking_budget` at least the admitted minimum and below the output cap; an absent mode with a budget selects manual. Adaptive/disabled forbid a budget. Enabled thinking omits temperature under vendor semantics, but model prohibitions reject explicit temperature. Effort is `Low/Medium/High/Max/XHigh`, cache TTL `FiveMinutes/OneHour`; tool choice `Auto/Any/None_/Tool`, with `Tool` requiring `name` of a declared client tool. Messages routing requires a declared OpenRouter origin.

Gemini thinking level is `Minimal/Low/Medium/High` and excludes `thinking_budget`. Tool choice is `Auto/Any/None_/Validated`, with list `allowed_function_names`, and excludes `required_tool`. Safety categories are `Harassment/HateSpeech/SexuallyExplicit/DangerousContent/CivicIntegrity`, thresholds `BlockNone/BlockOnlyHigh/BlockMediumAndAbove/BlockLowAndAbove/Off`. Wrong families, ranges and incompatible thinking/cap/tool controls reject before I/O. Model-prefix temperature prohibitions compare ASCII case-insensitively, including the suffix after the final `/`: Chat/Responses use `gpt-5`, `gpt-6`, `o1`, `o3`, `o4`; Messages use `claude-opus-4-7`, `claude-opus-4-8`, `claude-opus-5`, `claude-sonnet-5`, `claude-fable-`. See [SDK control admission](https://github.com/fox1245/SchemaProvider/blob/poc/curl-asio-transport/docs/USAGE.md#reasoning-sampling-and-tool-controls).

### Deployment headers before admission

Plain `load_provider_descriptor(source, policy=None)` treats `${VAR}` literally. These helpers preprocess host values before real descriptor admission:

```python
environment = ng.ProviderDeploymentHeaderEnvironment()
environment.anthropic_workspace_id = "workspace-example"
environment.anthropic_beta = None
# source is Messages descriptor JSON text.
descriptor = ng.load_provider_descriptor_with_deployment_headers(
    source, [("anthropic-workspace-id", "workspace-override")], environment,
)
```

`load_provider_descriptor_with_environment_headers(source, overrides=[], policy=None)` reads optional `ANTHROPIC_WORKSPACE_ID`/`ANTHROPIC_BETA` for Messages. Unset/empty values are omitted. Literal descriptor headers override environment; explicit pairs override both case-insensitively. Duplicate overrides, invalid/reserved names and line breaks fail admission. Both helpers accept optional `policy`; neither mutates an admitted descriptor or evaluates encoder templates.

### Responses cursor and foreign Gemini history

`previous_response_id` selects provider-held Responses state. Send only new input, not full history again. Starting from a successful Responses call, keep its bound controls and genuine terminal ID:

```python
# first_request/first_outcome belong to responses_provider and response_model.
responses = ng.ProviderControls()
responses.responses.previous_response_id = first_outcome.messages[-1].id
responses.responses.previous_response_history = (
    first_request.messages + first_outcome.messages
)
new_input = [ng.ProviderMessage(
    role=ng.ProviderRole.User, parts=[ng.Text("Continue.")],
)]
next_request = ng.make_provider_request(
    responses_provider, response_model, new_input, controls=responses,
)
```

`previous_response_history` is a vector of `ProviderMessage`, never a single response or JSON object. It is not emitted. Authentic client-tool ownership can require the full original prefix plus terminal assistant with ID equal to the cursor; plain server-held text continuation may leave it empty. Later in-process cursor outputs retain private terminal ownership without becoming full-history native replay or archive authority. Failed, edited or mismatched origin/model/config/route state rejects. Full native replay and archives still require their original full prefix. See [SDK Responses continuation](https://github.com/fox1245/SchemaProvider/blob/poc/curl-asio-transport/docs/USAGE.md#responses-provider-held-continuation).

Set `controls.generate.history_mode = ng.GeminiHistoryMode.PortableForeign` explicitly for caller-created foreign assistant `Text`/`ProviderToolCall` history without native state, wire output or signatures; the default is `NativeOnly`. Only the first foreign function call receives Google's signature-validator bypass; text-only turns receive no signature. Genuine native groups still undergo strict validation. This cannot repair, strip or demote a failed seal, import reasoning authority or grant native replay to portable data. See [SDK foreign Gemini history](https://github.com/fox1245/SchemaProvider/blob/poc/curl-asio-transport/docs/USAGE.md#explicit-portable-gemini-history).

PortableForeign rejects imported wire metadata as well as signatures. Cursor output has `NativeReplay.complete == False` and is archive-ineligible; its private owner does not authorize full-history replay.


### Prepared handles and Python providers

Dispatch consumes a prepared handle once, including a failed dispatch. Inspect `prepared.valid` and `prepared.error` before dispatch, and `prepared.consumed` afterward. Retaining the Python object does not make it reusable. Build and prepare a new request for another attempt.

Python subclasses call `Provider(family)` and implement `get_name()` and `prepare(request)`. A subclass can delegate preparation to a `SchemaProvider` and return its authentic prepared handle. It cannot create a successful SDK outcome or import dispatch authority from JSON. Common `invoke` and `dispatch` use the native lifecycle; overriding legacy `complete` methods does not implement it.

When native execution calls a Python `prepare` override, returning `None` raises `TypeError` before a handle can be consumed. Return an authentic `PreparedProviderRequest`.

`NodeContext(provider=provider)` and assignment to `ctx.provider` retain the original Python provider in a native shared owner lease. Native context, compiled-node and engine copies keep that lease and call the same object's overrides even after `ctx.provider` is reassigned or external Python references are collected. Reassignment releases only the mutable context's lease and affects future compilation, not an existing engine. This retains object identity and lifetime; it does not freeze the provider's mutable state. The last lease releases the Python owner under the GIL.

The removed `CompletionParams`, `ChatCompletion`, `OpenAIProvider` and `RateLimitedProvider` exports have no compatibility aliases. Construct a validated `SchemaProvider` and use the request factory. `ChatMessage` and `ToolCall` remain graph convenience values; they are distinct from full SDK `ProviderMessage` and `ProviderToolCall`.

### Results, failures and usage

`ProviderOutcome` retains an immutable owned SDK result. Inspect `outcome.completion` or `outcome.failure`; the absent branch is `None`. Completion and failure views preserve full ordered messages, usage, attempt evidence, stop/error information and retained wire evidence. A failure can retain partial output. Keep that evidence when reporting failure rather than returning partial text as success.

`ProviderCompletion.wire_envelope` and `ProviderPartialCompletion.wire_envelope` are nullable, family-specific evidence. Check `wire_envelope is not None` before reading it. The current buffered Chat decoder leaves it `None` and retains the full response JSON in `raw_events` as `ProviderRawWire` (SDK `RawWire`) with `type == "chat.completion"` and the document in `payload`. Inspect the actual typed raw events rather than assuming an envelope exists. A raw event does not turn a failure into success, and an absent envelope does not mean the retained response is missing. No SDK fallback synthesizes an envelope.

Keep the owned outcome or its retained typed views: their genuine messages, native owners and available wire documents remain valid after the call and provider collection. Raw payloads retain provider-private fields, while native tracing excludes raw envelopes/events and native replay/reasoning. Python JSON views are data copies, not native replay or financial authority.

Consume full typed messages/parts and compare logical roles and text where those are the required semantics. Checkpoint and Chat request text content can legally be a text string or a typed text-part array; callers must not require one incidental serialized shape. Use full parts and authentic native ownership for continuation, not a flattened text or JSON substitute.

`ProviderMessage.parts`, completion/partial `messages` and `raw_events`, and usage `extra`/`conflicts` return detached lists or maps, including their bound values. Retained parts remain safe to inspect after the original collection is replaced; changing a copy cannot rewrite an immutable outcome. To edit a message, use `parts = message.parts`, modify `parts`, then assign `message.parts = parts`. `message.parts.append(...)` only changes the temporary Python list.

An SDK failure is returned data. Host observer or budget-settlement failures raise `ProviderObserverError` or `ProviderBudgetSettlementError`, derived from `ProviderOutcomeError`; these retain the real outcome and cause. A callback failure is therefore not permission to redispatch.

Repeated inspection of a stored Python provider or graph exception cause preserves the original exception object and traceback, including causes reached through native nested exception translation.

Usage counters are `UsageCount` values with `value` and `evidence`, or `None` when unknown. A reported zero is known usage; it differs from an omitted counter. Check `count is not None` before reading `count.value`. Do not use `count or 0`, or replace unknown input/output/total counters with zero in accounting.

`outcome.usage.provider_cost` is the immutable `ProviderReportedCost` view. Its optional `ProviderUsdAmount` fields are `total`, `upstream_total`, `upstream_input` and `upstream_output`, with `nano_usd`, `evidence` and `rounding`. `status` is a four-entry array in that order; `byok_status` describes nullable `is_byok`. `ProviderCostStatus`, `ProviderCostSource` and `ProviderCostRounding` preserve missing, available, malformed, precision-exceeded, overflow, unknown-currency and conflict evidence. Amounts are rounded upward from parsed binary64, not from the original decimal lexeme. A reported zero or `is_byok=False` is not absence. These observations are neither invoices nor token-budget charges; inspect ordered `provider_outcomes` for per-call money evidence, not an aggregate token bank.

`UsageAccumulator` is a token-only aggregate. A single report retains its monetary metadata; after a second report the snapshot's `provider_cost` is explicitly reset to canonical Missing/None, not the stale first-call cost and not a sum. Restoring that snapshot does not recreate costs or renew token authority. Read the exact monetary evidence from each original outcome or provider journal entry.

On resume or continuation, `RunResult.provider_outcomes` preserves the ordered original outcomes followed by newly produced outcomes. `RunResult.usage` reflects the active accounting bank, which can restore prior reports from a checkpoint; a resume with no new provider call does not guarantee `None` or zero usage. Restoring evidence must neither redispatch the original provider request nor charge it twice. Retained reports describe prior calls; they do not grant a new spending allowance.

### Endpoint calls

`Provider` also runs SchemaProvider's non-chat endpoints at its origin, on the client its chat calls use:

| Area | Requests | Results |
|---|---|---|
| Images, decisions, embeddings | `ImagesRequest`, `DecisionsRequest` (`DecisionQuestion`, `DecisionOption`), `EmbeddingsRequest` (`EmbeddingInput`) | `ImagesResult`, `DecisionsResult` (`DecisionAnswer`), `EmbeddingsResult` |
| Rerank, moderation | `RerankRequest`, `ModerationRequest` (`ModerationInput`) | `RerankResult` (`RerankRanked`), `ModerationResult` (`ModerationVerdict`) |
| Speech, transcription | `SpeechRequest`, `TranscriptionRequest` | `SpeechResult`, `TranscriptionResult` |
| Video jobs | `VideoRequest`, `JobPoll`, `JobDownload` (`JobHandle`) | `JobState` (`JobStatus`), `JobContent` |
| Files | `FileUpload` (`FileSource`), `FileGet`, `FileList`, `FileDelete`, `FileDownload`; chunked: `FileUploadStart`, `FileUploadPart`, `FileUploadComplete`, `FileUploadQuery`, `FileUploadCancel` (`FileUploadSession`) | `ProviderFile` (`FileState`), `FilePage`, `FileDeleted`, `JobContent`, `FileUploadProgress` |
| Batches | `BatchSubmit` (`BatchItem`), `BatchGet`, `BatchCancel`, `BatchDelete`, `BatchResults` | `Batch` (`BatchCounts`), `BatchDeleted`, `JobContent` |
| Token counts, generation statistics | `TokenCount`, `GenerationGet` | `TokenCountResult`, `GenerationResult` |

```python
request = ng.EmbeddingsRequest.from_dict({
    "model": "text-embedding-3-small",
    "inputs": [{"text": "A graph of agents."}, {"text": "A list of chores."}],
})
result = provider.complete_endpoint(request)  # blocks without the GIL
if isinstance(result, ng.ProviderFailure):
    raise RuntimeError(result.error.safe_message)
vectors = result.vectors  # one list of floats per input

# Without blocking a thread; cancelling the awaiting task cancels the call.
result = await provider.complete_endpoint_async(request, timeout_seconds=30)

# Inspect, or journal, a call before it runs.
prepared = provider.prepare_endpoint(request)
print(prepared.endpoint, prepared.model, prepared.error)  # "embeddings", the model, None
result = provider.complete_endpoint(prepared)
```

`complete_endpoint` returns the request's result object, or a `ProviderFailure`: a failure is returned data, as for chat. The descriptor policy admits each endpoint per origin when the call is prepared. A call it refuses carries its error (`prepared.error`) and completes as a `ProviderFailure` without reaching the network. The stock policy admits an endpoint at the provider origins that serve it, not at a loopback test origin.

- **Requests.** Default-construct a request and assign fields, or build it with `from_dict`, which refuses unknown keys, takes enum member names (`"Choice"`) and builds nested values by type: `{"inputs": [{"text": "hello"}]}`. Media (`ProviderMedia`), a `Batch` and a `ProviderRequest` are passed as objects. `extensions` are top-level members the SDK policy admits for the origin, plain Python data sent as given. Lists a request returns are detached copies: build a list, then assign it.
- **Results.** Result classes have read-only properties that return copies, so keep `result.vectors` in a variable instead of reading it in a loop. Reused types: `ProviderMedia`, `ProviderUsage`, `ProviderServedModel`, `ProviderAttemptEvidence` and `ProviderRawWire` (`raw_events`). Pairs are lists of tuples (`ModerationVerdict.categories`, `DecisionAnswer.probabilities`).
- **Preparing.** `prepare_endpoint(request, timeout_seconds=None)` returns a `PreparedEndpoint` with `endpoint`, `model`, `error` and `consumed`. `timeout_seconds` is the call's deadline, counted from preparation; a prepared call keeps its own, so passing one to the completion raises `ValueError`. A `PreparedEndpoint` completes once, and a second completion raises `ValueError`. `prepare_endpoint` raises `RuntimeError` when no preparation slot is free; the completions return the SDK's `ProviderFailure` instead.
- **Without blocking.** `complete_endpoint_async` returns an `asyncio.Future` and needs a running loop. It runs on the one asio worker thread that `run_async` uses. Cancelling the awaiting task cancels the call and the connection to the provider, and the outcome the SDK then reports (a `Cancelled` failure) is dropped.
- **Sent as given.** `SchemaProviderDefaults` apply to chat calls only. Nothing here journals a call or reserves or charges a budget.
- **Providers without endpoints.** A `Provider` subclass written in Python has none: `prepare_endpoint` and the completions raise `RuntimeError`.
- **Jobs, files and sessions.** A `JobHandle` and a `FileUploadSession` are plain values to journal between calls and rebuild after a restart. A Google session's `url` lets anyone write the file without the API key: keep it as private as a credential. `FileSource` holds `bytes`, or `size` bytes of the local file `path` from `offset`, read while they are sent.
- **Batches and token counts.** `BatchItem.request` and `TokenCount.request` are set from a `ProviderRequest` that `make_provider_request` built for a Chat, Responses, Messages or Generate provider (an Interactions request raises `ValueError`), and cannot be read back. `batch_jsonl(descriptor, items)` writes OpenAI's input file for a family descriptor, `batch_custom_id(line)` names the request a result line answers, and `batch_decode_line(descriptor, request, line)` decodes it as that request's outcome (`BatchLine.outcome` is a `ProviderOutcome`). `batch_inline_lines(batch)` lists a Google batch's inline results.
- **Files as media, webhooks.** `files_media(file, origin, now)` turns an active, unexpired `ProviderFile` into the `ProviderMedia` reference a chat request names, and raises `ValueError` for another origin. `verify_webhook(secret, headers, body, now, tolerance=300)` checks a signed webhook (as OpenAI sends them) and returns a `WebhookEvent`; a bad or stale one raises `ValueError`. The host passes the raw body and its clock, and remembers the delivery ids it has handled to refuse a replay.

### Native history and portable exports

Returned `ProviderMessage` values carry full typed parts and authentic native replay state. Their native replay and wire output are read-only. For a direct provider continuation, preserve the original request's entire `request.messages` prefix and append `outcome.messages`, which contains the returned output rather than the full input history. With `request` and `outcome` from the first-call example, construct `history = request.messages + outcome.messages`, then build the next request with `ng.make_provider_request(provider, "example-model", history, controls=controls)`. This construction sends nothing; any next turn must also include its new user message or required tool results.

Genuine `NativeContext` replay checks the original prefix as well as the returned assistant message. Passing only the assistant output fails with `ReplayIneligible` before wire dispatch. Loading that assistant from `NativeArchive` preserves its custody and prefix binding; it still requires the original full prefix.

For graphs, `RunConfig.provider_messages` accepts full history and `RunResult.native_messages` already contains the full captured history. Use that graph result as the history without prepending the original input again. `RunResult.provider_outcomes` exposes retained outcomes; inside nodes, `RunContext.provider_outcomes` and `provider_loop_history` retain provider evidence.

`RunConfig.provider_messages`, `RunResult.native_messages` and `ProviderLoopEntry.messages` also return detached history copies. To update mutable input history, edit the returned list and assign it back to `config.provider_messages`. Retained messages and parts remain valid after that input is replaced; result and loop-history properties remain read-only.

Use `provider_messages_write(messages_or_outcome)` in a custom node to keep native history in its channel write. `portable_message(ChatMessage)` imports portable content and rejects imported native reasoning; `project_message(ProviderMessage)` produces an observation-only graph projection.

For native persistence, `NativeArchive.provision/open(directory, independent_key_file, owner_scope, descriptor)` returns an archive or `ProviderError`. Its `save(messages, binding="")` returns a reference or error; `load(reference, binding="")` returns typed messages or error. This uses the SDK's authenticated local custody with a separate host key. It does not turn portable JSON into replay or managed-budget authority.

`RuntimeHistoryRecord.serialize_canonical()` remains valid for portable records. To persist a record containing genuine native messages, use `record.serialize_canonical(archive, owner_id)` with a real `NativeArchive` whose `owner_scope` matches `owner_id`. Restore it with `RuntimeHistoryRecord.parse(stored_bytes, archive=None, owner_id="")`; the defaults suffice for portable records, but native archive references require that same owner-scoped archive. No-argument serialization or imported JSON cannot recreate native authority. The Python parse and archive-aware serialization calls release the GIL around their native work, including archive I/O.

`RuntimeHistoryRecord.message` returns a detached typed copy that retains authentic shared native owners; changing that copy does not rewrite the immutable RAW record's identity. `ContextStore.hydrate_records(range)` returns typed records, and `history_record_by_message_id(feed, message_id)` returns a record or `None`. `InMemoryContextStore` and `SQLiteContextStore` inherit these methods. `SQLiteContextStore(database_path, archive=None)` accepts a genuine archive for native custody; archive-free storage rejects native history when custody is required. Construction and typed retrieval release the GIL. `LocalProgramHost` accepts the final optional keyword `native_history_archive=None` and forwards it to the real Program runtime; this supplies custody, not extra grants or a durable Program-store backend.

Portable state dictionaries and JSON exports describe message data. They cannot recreate native replay state, provider origin or managed-budget authority. A `native` flag in exported JSON is descriptive, not an authorization token. Converting through `ChatMessage`, a flat text channel or JSON may discard provider-specific parts; preserve full typed history with the original prefix when those parts are needed.

## Core graph quickstart

```python
import neograph_engine as ng

@ng.node("greet")
def greet(state):
    return [ng.ChannelWrite("messages", [
        {"role": "assistant", "content": f"Hello, {state.get('name')}!"}
    ])]

definition = {
    "schema_version": ng.TOPOLOGY_SCHEMA_VERSION,
    "name": "demo",
    "channels": {
        "name": {"reducer": "overwrite"},
        "messages": {"reducer": "append"},
    },
    "nodes": {"greet": {"type": "greet"}},
    "edges": [
        {"from": ng.START_NODE, "to": "greet"},
        {"from": "greet", "to": ng.END_NODE},
    ],
}

engine = ng.GraphEngine.compile(definition, ng.NodeContext())
result = engine.run(ng.RunConfig(thread_id="t1", input={"name": "NeoGraph"}))
print(result.output["channels"]["messages"]["value"])
```

### Tool ownership at compile time

Pass Python `Tool` instances, native C++ tools, and `MCPClient.get_tools()`
results together as `ng.NodeContext(tools=[...])`. Compilation snapshots this
list into an owned native `ToolSet` **before** constructing graph nodes. The
compiled engine retains the exact tools across `run()` and `resume()` even
after you replace the context's `tools` list or drop external references.
Changing the list later only affects a subsequent compile. Native MCP tools
keep their asynchronous execution path; there is no post-compile transfer or
per-dispatch ownership allocation.

### Lint notices on stderr

A graph with `schema_version` 1 prints its validation warnings to stderr when `GraphEngine.compile` builds it, for example `[neograph] lint [E7] $: node(s) unreachable from __start__ ...`. `GraphEngine.compile(..., stderr_notices=False)` turns them off, together with the one-time notice that a fan-out ran serially. It is the Python form of C++ `EngineConfig::stderr_notices`; the default is `True`, and validation errors still raise.

A node that only `Send` or `Command.goto` starts is reported as unreachable, because a definition does not declare dynamic targets. The notice is expected there. Do not add an edge to quiet it: a static edge to a Send target makes the target run once more, with the sender's state (see [Send](concepts.md#5-send--dynamic-fan-out)).

## Core API parity

Python exposes the C++ execution abilities rather than a separate Python scheduler:

- sync and asyncio run/stream/resume;
- exact-checkpoint `resume_from`, fork, state inspection and ordered state writes;
- static and dynamic HITL through graph interrupts and `NodeInterrupt`;
- `RunMetadata` deadlines, trace/run identity and model-token ceilings;
- graph-wide and per-node `RetryPolicy`, including jitter;
- execution-local or explicitly reusable `CacheScope`;
- checkpoint and long-term Store backends;
- custom nodes, reducers, conditions, providers and tools;
- tool gates, execution policy, mandatory lifecycle Hooks and strict runtime interposition.

### Parity contract

“Parity” means that Python reaches the same native execution path and safety contract; it does not mean that every internal C++ storage or authority type is copied into Python.

| Capability | Native C++ path | Python surface | Status |
|---|---|---|---|
| Compile and execute Core graphs | `GraphEngine` | `GraphEngine.compile`, run/stream/async methods | Same scheduler and runtime |
| Runtime identity, deadlines and budgets | `RunMetadata`, `RunConfig` | `RunMetadata`, `RunConfig.model_token_budget` | Same per-run values |
| Retry and node-cache policy | `RetryPolicy`, `CacheScope` | graph/node setters and cache scopes | Same runtime policy |
| Checkpoint, HITL and time travel | checkpoint stores and resume APIs | resume, exact `resume_from`, fork, state history/update | Same checkpoint contract |
| Serving an agent over A2A or ACP | `A2AServer`, `ACPServer` | official SDK servers behind `ProtocolHostAdapter` | Sessions, cancellation, token streaming and graph interrupts (`input-required`, permission request); no collaboration envelope, Program-backed tasks or tenant isolation |
| Program authoring and local execution | compiler, Catalog and `ProgramRuntime` | `ProgramCompiler`, `LocalProgramHost` (`admit`, `start`/`resume`/`reconcile`/`fork`, `replace`, `migrate_graph`, `register_synthesis_validator`, `prepare_child_synthesis`), handles/results | Native owner-scoped convenience host |
| Mandatory lifecycle Hooks | registry, runner and `HookRuntime` | definitions plus `create_hook_runtime(..., journal=...)` callbacks and `SQLiteHookJournal` | Same fail-closed lifecycle boundary |
| Runtime context and strict dispatch | context stores, receipts, tool brokers and interposition | matching immutable values, stores, `SQLiteToolEffectBroker`, `ToolEffectGrantIdentity` and `StrictRuntimeProfile` | Same native controller |
| Durable wheel defaults | SQLite Core/context/hook/tool/dispatch stores | `_HAVE_SQLITE` exports | Enabled in the PyPI wheel |

Raw `ProgramCatalog`, RPC executors and raw store-composition daemons remain C++ host-composition APIs. `LocalProgramHost` exposes `register_synthesis_validator` and the bounded `proposal -> compile -> admit -> publish` child synthesis gateway, handoff-bound `replace` / `replace_async`, `reconcile` / `reconcile_async`, `migrate_graph` / `migrate_graph_async`, and optional `postgres_connection_string=` durability (alongside `PostgresProgramStore` and `PostgresProgramTransitionStore`) on its owner-scoped runtime, adding no policy of its own; `_HAVE_PROGRAM` does not claim raw multi-tenant control-plane administration parity.

`GraphEngine::run_until_safe_point_async` and `resume_from_until_safe_point_async` have no Python peer. A safe-point request names one exact `GraphGenerationIdentity`, and an engine accepts it only when it was linked to that generation, which the Program catalog does for the engines it materializes. `GraphEngine.compile` builds an engine that has no generation, so it rejects every request. Capturing a safe point belongs to the replacement and migration controllers above.

### Runtime retry overrides

```python
policy = ng.RetryPolicy()
policy.max_retries = 3
policy.initial_delay_ms = 100
policy.backoff_multiplier = 2.0
policy.max_delay_ms = 2_000
policy.jitter_pct = 0.2

engine.set_retry_policy(policy)
engine.set_node_retry_policy("remote_call", policy)
```

The graph definition's `"retry_policy"` remains the declarative default. Runtime setters are a distinct C++/Python configuration surface.

### Metadata and exact resume

```python
config = ng.RunConfig(thread_id="job-42", input={"task": "..."})
config.model_token_budget = 20_000
metadata = ng.RunMetadata(
    timeout_ms=30_000,
    trace_id="trace-42",
    run_id="run-42",
    owner_scope="tenant-a",
)
result = engine.run(config, metadata)
checkpoint_id = result.checkpoint_id

# Never substitutes a newer checkpoint:
result = engine.resume_from(config, checkpoint_id, {"approved": True}, metadata)
```

Inside a Python node, the same values are available through `input.ctx.trace_id`, `run_id`, `has_deadline`, `deadline_remaining_ms`, and `model_token_budget`.

Every run, stream and resume entry point takes `metadata`: `run`, `run_stream`, `run_async`, `run_stream_async`, `resume`, `resume_from`, `resume_async` and `resume_from_async`. The object is copied when the call is made, so changing it afterwards does not reach a run in flight, and one `RunMetadata` can serve several calls. A resume takes its own `RunMetadata`: the deadline of the interrupted run is not carried over, because an absolute deadline from an earlier attempt would be stale. `resume` and `resume_async` take it as a keyword. An argument that is not a `RunMetadata` raises `TypeError`.

`RunMetadata(timeout_ms=None, trace_id="", run_id="", owner_scope="", budget_cancel_token=None)` starts without a deadline by default. A supplied timeout and `metadata.set_timeout_ms(timeout)` accept nonnegative integer milliseconds within the remaining steady-clock range, validated before signed duration conversion or deadline addition. Negative or oversized integers raise `OverflowError` or `ValueError`; a failed setter leaves the previous deadline intact. Zero sets an immediate deadline. Use `metadata.clear_deadline()` to remove it.

### Cache scope

```python
engine.set_node_cache_enabled("pure_parser", True)  # execution-local default
engine.set_node_cache_enabled("pure_parser", True, ng.CacheScope.Reusable)
```

`Reusable` is an explicit assertion that the node is independent of tenant, provider, Store, tools, credentials, time and resume state.

## Program and QuickJS

Python wheels build `neograph::program` and the restricted QuickJS frontend. A Python-defined node can participate in an immutable Program registry and execute through the native `ProgramRuntime`.

```python
import neograph_engine as ng

@ng.node("my_node")
def my_node(state):
    # GraphState.get takes only the channel name; a missing channel is None.
    return [ng.ChannelWrite("value", (state.get("value") or 0) + 1)]

registry = (
    ng.ProgramRegistryBuilder()
    .add_registered_node(
        "my_node", "1.0.0", "sha256:" + "1" * 64
    )
    .add_registered_reducer(
        "overwrite", "1.0.0", "sha256:" + "2" * 64
    )
    .build()
)

source = ng.ProgramSource.from_javascript("agent.js", r'''
export function define() {
  const graph = ng.graph("main");
  graph.channel("value", {reducer: "overwrite", initial: 0});
  graph.node("work", {type: "my_node"});
  graph.entry("work");
  graph.exit("work");
  return graph;
}
export function* main(input) {
  return yield ng.callCore("main", input, "python:main");
}
''')

ceiling = ng.ProgramRunBudget()
ceiling.wall_time_ms = 10_000
ceiling.model_tokens = 1_000
ceiling.monetary_microunits = 1_000
ceiling.max_concurrency = 2
ceiling.max_program_operations = 32
ceiling.max_core_steps = 20
ceiling.max_dynamic_compiles = 1

run_budget = ng.ProgramRunBudget()
run_budget.wall_time_ms = 10_000
run_budget.max_concurrency = 2
run_budget.max_program_operations = 32
run_budget.max_core_steps = 20

host = ng.LocalProgramHost(registry, "tenant-a", ceiling)
version = host.compile_admit(source, run_budget)
result = host.run(version, {}, run_budget)
print(result.status, result.output["value"])  # ProgramTerminalStatus.Completed 1
```

`ProgramRegistryBuilder.add_registered_node`, `add_core_endpoint_node`, `add_registered_reducer` and `add_registered_condition` copy an executable that is already registered in this process, through `@ng.node` or `ng.NodeFactory.register_type`, `ng.ReducerRegistry.register_reducer` or `ng.ConditionRegistry.register_condition` (or for built-in SchemaProvider endpoints such as `"embed"`, `"image_generate"`, `"image_edit"`, `"audio_speech"`, `"audio_transcription"`, `"video_generate"`, `"job_submit"`, and `"job_collect"`, register a brokered endpoint node without channel-effect analysis). Each raises `ng.ProgramRegistryError` for a name that is not registered, and the message names the registration call. The error's `kind` is `"node"`, `"reducer"` or `"condition"`, and its `name` is the missing name. It subclasses both `ValueError` and `RuntimeError`, so handlers written for either keep catching it. A Program that uses a node type, reducer or condition missing from the registry snapshot fails at compile time instead, in `ProgramCompiler.compile` and `LocalProgramHost.compile_admit` alike, with `ng.ProgramCompileError` and the diagnostic `P_CORE_GC_REGISTRY_MISS`.

When binding built-in endpoint nodes (`embed`, `job_submit`, `job_collect`, ...) under a SQLite durable `LocalProgramHost(..., node_context=..., binding_label=..., sqlite_directory=..., native_history_archive=...)` before model catalogue bounds exist for that endpoint, pass `price_provider_calls=False` (default `True`) so calls journal unpriced instead of being refused at admission/pricing.

Each diagnostic dict has a `help` entry: a dict with `doc` (its entry in the [diagnostics guide](diagnostics.md)), `related`, `suggestions` and `candidates` for the diagnostics a compilation returns, `None` for the sealed `bundle.diagnostics`. The exceptions always carry it. `ProgramCompiler(..., echo_routes=True)` also returns a `P_CORE_ROUTES` note with the routed successor table. `soundness_check=True` on `ProgramCompiler` or `LocalProgramHost` runs the [soundness check](program-graphs.md#soundness-check): `P_CORE_S1` to `P_CORE_S5` warnings with witness traces and a `P_CORE_SOUNDNESS` summary. None of these is sealed.

`LocalProgramHost` is an owner-scoped in-memory convenience host. It still uses the C++ compiler, Catalog, admission policy, transition store and ProgramRuntime. Generated proposals should additionally pass a host semantic validator before admission; see [DSL capability evaluation](DSL_CAPABILITY_EVAL.md).

Destroying `LocalProgramHost` releases the caller's GIL while its actual `ProgramRuntime` cancels, drains and joins scheduler work, so active Python nodes can finish. It reacquires the GIL before destroying the remaining host members; their Python callback/object owners keep GIL-safe destruction.

The native Program recorded-execution API is `ProgramRuntime::replay_recorded`. `LocalProgramHost` exposes `run`, `start`, `resume` and `fork`; it does not expose the raw recorded-binding control plane. Program results retain the typed provider outcome and failure evidence supplied by the native runtime, alongside the existing handle, budget and authority fields.

`ProgramResult.failure` is a read-only `ProgramFailure` value or `None`, not a dictionary. Its `provider_outcome` and `provider_cause` retain provider failure evidence; `code`, `message`, `operation_id`, `core_node`, `attempts` and `witness` describe the failed operation. Result fields also include `bundle_id`, `operation_id`, `attempt`, `checkpoint`, `interrupt` and `provider_budget_authority`. On a host without a `native_history_archive`, such as the default in-memory host, `provider_outcome` holds the failure's messages without their native state, `witness["provider_outcome_native_retained"]` is `False`, and `provider_cause` keeps the original outcome.

The exact installed JavaScript vocabulary is available as a dict:

```python
manifest = ng.javascript_authoring_capability_manifest()
```

### Module shape and `callCore`

A JavaScript Program must export `define()`, which returns one graph builder. That graph is the Program's only Core. Without `define()`, compilation raises `ProgramCompileError` with `P_JS_DEFINE_MISSING`, so a module that exports only `main()` is rejected. `main()` is optional; without it, a run executes the Core directly.

`ng.callCore(name, input, sourceSite)` must name that Core by the name given to `ng.graph(...)`, which is `"main"` in the example above. Any other name fails the run with `P_JS_CONTROL_COMMAND`. To run different steps, put them in that graph and call it again with different input. Register every node type with `@ng.node` or `ng.NodeFactory.register_type` before passing it to `add_registered_node`, which raises `ng.ProgramRegistryError` for a type that is not registered.

A completed `callCore` returns the Core's output object to `main()`. The quickstart above returns it unchanged as `result.output`:

```json
{"channels": {"value": {"value": 1, "version": 1}}, "global_version": 1, "value": 1}
```

`channels` holds each channel's `value` and `version`. `version` is the value of one write counter, shared by all channels, at the channel's last write, and `global_version` is that counter after the run's last write. They order writes; they are not the number of writes a channel received or a super-step number, and a channel never written has version 0 (see [Versions](concepts.md#versions)). Each channel's value is also copied to a top-level key with the channel's name unless that key already exists, so `main()` can read `result.value`; a channel named `channels` or `global_version` is reachable only under `channels`. Barrier lists are stored sorted: `graph.barrier("join", ["zeta", "alpha"])` appears as `{"wait_for": ["alpha", "zeta"]}` in `bundle.sealed_core_definitions`, and the order has no effect.

### Failed commands end the run

Only a completed command resumes `main()`. When a yielded command does not complete, for example a `callCore` whose node raises, which exhausts the Core step budget, which stops at a barrier that can no longer fire, or which runs past the wall-time limit, `ProgramRuntime` records that outcome and makes it the run's terminal result with the matching `status` and `failure`. The generator is not resumed: a `try`/`catch` around the `yield` never runs, and no later JavaScript executes. A join (`ng.all`, `ng.race`, `ng.quorum`) that fails under its failure policy ends the run the same way. Handle failures in Python through `result.status` and `result.failure`. An interrupted command is different: the run stops as `Interrupted`, and `resume()` continues that command. A join member that interrupts pauses its join: the join launches no further member and lets the members already running finish. If their results decide the join (a fail-fast failure, a race winner, a quorum met or out of reach), it ends that way. Otherwise the run stops as `Interrupted` on the first paused member, and `resume()` continues that member and replays the members that finished from the command journal, without running or charging them again. The deadline of `ng.await(command, timeout_ms)` is absolute: the command journal records when the await started, and a resume, or the recovery of a stopped process, has only the time that remains. Resumed after its deadline, the await ends the run `TimedOut` with `P_AWAIT_TIMEOUT` at once, without running the answered node (#391). A plan-level `await` operation keeps its deadline across a resume the same way. A member paused on an uncertain effect, a `NodeInterrupt` whose payload `kind` is `tool_effect_reconciliation`, outranks a member's failure, as in a Core step (#392): the join pauses on it instead of failing, records the failed member, and ends with that failure when it is resumed; a join that a success decides ends that way (#397). On resume, the member the answer continues runs to its end before the recorded failure ends the join, so the answer reaches it and its effect settles (#400). Whenever a join pauses, it pauses first on a member paused on an uncertain effect, whatever the declaration order (#401). A collecting `ng.all` (`collect: true`) is the deliberate exception to this precedence: it waits for every member, paused ones included, before it reports, so a member's failure does not end it while another member is paused on an ordinary question; the run stops as `Interrupted` on that member, and the failure is reported once every member has settled (#401).

### Graph checks and barrier stalls

Compilation checks the Core graph along the routes the scheduler actually takes: a node with a conditional edge routes only through its first conditional edge. A JavaScript Program is a strict document, so each of these raises `ng.ProgramCompileError`:

- `P_JS_GRAPH_ARGUMENT` at a `.node()` call that names a node `__start__` or `__end__`;
- `P_JS_GRAPH_ENTRY` when `define()` returns a graph with nodes but no `.entry()`;
- `P_CORE_E13` for a static edge out of a node that also has a conditional edge, because that edge never fires;
- `P_CORE_E14` for a second conditional edge from the same node, because it never routes.

`P_CORE_E15` is a warning in `bundle.compile_diagnostics`: a barrier member has a route that leads somewhere other than the join or `__end__`, and taking it stalls the join. Loops are valid; pass `require_acyclic=True` to `ProgramCompiler` or `LocalProgramHost` to reject every cycle with `P_CORE_E16`, for example for plans and checklists.

A barrier fires once every node in its `wait_for` list has routed to it. A node that reaches the join some other way, for example a fix-up node on a member's failure route, does not stand in for that member. When a run has nothing left to run and a join still holds signals, it does not complete: it ends `Failed` with `P_CORE_BARRIER_STALLED`, `failure.core_node` names the join, and `failure.witness["stalled_barriers"]` lists each stalled join with its `wait_for`, `received` and `missing` nodes. Only an explicit route to `__end__` in the final super-step ends such a run normally: a static edge to `__end__` (which `.exit()` writes), a conditional route to `__end__`, or `Command.goto("__end__")`. A node without successors does not, and neither does an explicit end in an earlier super-step. A `GraphEngine` run in the same state returns `ng.RunStatus.BarrierStalled`, and `result.output["_neograph"]["barrier_stalled"]` holds the same details.

### Errors and diagnostics

Program errors raised in Python are typed and keep their diagnostics:

| Exception | Raised by | Subclasses |
|---|---|---|
| `ng.ProgramCompileError` | `ProgramCompiler.compile`, `LocalProgramHost.compile` and `compile_admit` | `RuntimeError` |
| `ng.ProgramAdmissionError` | `LocalProgramHost.admit` and `compile_admit`, for example `P_ADMIT_POLICY` or `P_ADMIT_PROVIDER` | `RuntimeError` |
| `ng.ProgramDiagnosticError` | `run`, `start`, `start_active`, `resume`, `fork`, `replace`, `migrate_graph` and `prepare_child_synthesis`, for example `P_START_BUDGET`, `P_RUN_NOT_FOUND` or `P_REPLACEMENT_AUTHORITY` | `RuntimeError` |
| `ng.ProgramRegistryError` | `ProgramRegistryBuilder.add_registered_node`, `add_registered_reducer` and `add_registered_condition` | `ValueError`, `RuntimeError` |

The message of the first three starts with `Program compilation failed`, `Program admission failed` or `Program operation failed`, followed by one line per diagnostic: its code, JSON pointer and message, and `(source:line:col)` when it has a source site. `.diagnostics` is a list of dicts with `code`, `severity`, `phase`, `message`, `source_id`, `json_pointer`, `span` and `witness`.

A bundle that compiles carries two lists. `bundle.compile_diagnostics` is what the compiler returned: warnings under the current rules, with JavaScript call sites in `span`, and authoring warnings such as `P_JS_CONTROL_CHARACTER`. Show this list to authors. `bundle.diagnostics` is the copy sealed into the bundle and covered by `bundle.id`. It keeps the rules and wording that bundles were first sealed under, so a newer compiler does not change a bundle id, and it can therefore differ: it has no spans and may still list warnings the current rules dropped, such as `P_CORE_E6` for a channel that only Python nodes write. Neither the compiler nor `LocalProgramHost` prints lint to stderr.

### Model-calling nodes

A `LocalProgramHost` binds one provider to the built-in `llm_call` nodes of the Programs it admits. The registry declares the provider by name and the nodes that require it; the host supplies the provider object, the model and the request controls, under a non-secret `binding_label`:

```python
from neograph_engine.llm import SchemaProvider

registry = (
    ng.ProgramRegistryBuilder()
    .add_provider("openrouter", "1.0.0", "sha256:" + "3" * 64)
    .add_registered_node("llm_call", "1.0.0", "sha256:" + "4" * 64, provider="openrouter")
    .add_registered_reducer("append", "1.0.0", "sha256:" + "5" * 64)
    .build()
)
controls = ng.ProviderControls()
controls.max_output_tokens = 256
ceiling.model_tokens = 100_000
ceiling.monetary_microunits = 500_000
# Prices are host data: a catalogue layer over the embedded catalogue, in the
# provider's policy. This one prices one OpenRouter model and its route ceiling.
prices = {"version": 1, "models": [{
    "id": "deepseek/deepseek-v4-flash-0731", "origins": ["https://openrouter.ai"],
    "pricing": {"input": "0.000000018", "output": "0.00000064",
                "ceiling_input": "0.00000044", "ceiling_output": "0.00000132"}}]}
policy = ng.load_provider_policy(ng.provider_policy_json(), ng.provider_codec_defaults_json(),
                                 json.dumps(prices))
# descriptor_json: a descriptor as in "Descriptor and runtime policy" above, for
# https://openrouter.ai; options as there, with the OpenRouter key.
descriptor = ng.load_provider_descriptor(descriptor_json, policy)
host = ng.LocalProgramHost(
    registry, "tenant-a", ceiling,
    node_context=ng.NodeContext(provider=SchemaProvider(descriptor, options),
                                model="deepseek/deepseek-v4-flash-0731",
                                provider_controls=controls),
    binding_label="openrouter-prod")

source = ng.ProgramSource.from_javascript("chat.js", r'''
export function define() {
  const graph = ng.graph("chat");
  graph.channel("messages", {reducer: "append", initial: []});
  graph.node("llm", {type: "llm_call"});
  graph.entry("llm");
  graph.exit("llm");
  return graph;
}
''')
run_budget.model_tokens = 100_000
run_budget.monetary_microunits = 500_000  # 0.50 USD
version = host.compile_admit(source, run_budget)
result = host.run(version, {"messages": [{"role": "user", "content": "Hi"}]}, run_budget)
print(result.usage.monetary_microunits, [r.evidence for r in result.monetary_records])
```

`add_provider(name, semantic_version, implementation_digest)` registers the provider's identity, and `add_registered_node("llm_call", ..., provider=name)` registers the built-in node with that identity as a static requirement. `provider=` binds only `llm_call` and raises `ValueError` for any other type or an unknown provider. The host binds its `node_context` provider to that name whatever its descriptor id. `NodeContext(provider_controls=...)` takes the typed `ProviderControls` the node sends, such as `max_output_tokens`. A `node_context` needs a provider and `binding_label`, and no tools.

The label is the only part of the binding in any identity. A Program version that requires the provider carries a capability receipt whose identity is a digest of the label and the provider's registry identity; the provider's key, endpoint and model are not in it, so changing the model keeps the version id and changing the label changes it. A Program that requires no provider gets no receipt and keeps its bundle and version ids. The label must be 1 to 64 characters of `a-z`, `0-9`, `.`, `_`, `-` and `:`, starting with a letter or digit, and must not look like an API key. Without `node_context`, a Program that requires the provider is rejected at admission with `P_ADMIT_PROVIDER`, and so is a Program with an `llm_call` or `intent_classifier` node registered without `provider=`.

Each call is priced against the run's `monetary_microunits` from the model catalogue of the provider's policy, and from nothing else: the embedded catalogue lists no prices, so the host layers its own, as above. An entry's `pricing` gives decimal USD per unit: `input`, `output`, the cache, reasoning and image units, OpenRouter's route ceiling (`ceiling_input`, `ceiling_output`), service tiers (`input/flex`), long-context bands (`input+200000`) and server-tool fees (`tool:web_search`). Before the request is sent, the call's upper bound is reserved. On OpenRouter the request also carries that bound as `provider.max_price`: the route ceiling's input and output rates, or the lower `max_price` your controls or `SchemaProviderDefaults` already set, so OpenRouter cannot route the call to a dearer endpoint. Pricing prepares, and never sends, a probe of the request whose conversation is one user message, so a Python provider's `prepare` sees it. A call that cannot be bounded (a model the catalogue does not price, a router alias without a route ceiling, a request without an output cap, a server tool without a fee or a use cap) or whose reservation does not fit the remaining budget is refused before anything is sent, and the run fails with a `P_MONEY_*` code. Like every `ProgramRunBudget` field, `monetary_microunits = 0` grants nothing, so such a run refuses every call. After the reply, `result.monetary_records` holds one `ng.ProgramMonetaryRecord` per call with its `evidence`: `reported` (OpenRouter `usage.cost`), `estimated` (catalogue rates; `catalog_version` and `catalog_digest` name the catalogue, and `pricing` the entry and price rows) or `held` (the outcome or usage is unknown, so the reservation is charged). `served_by` is the upstream that OpenRouter names as having served the call, or `None` when the response names none. A call the provider declined with a completed HTTP 4xx answer other than 408, 425 and 429 (a bad key, a malformed request), or that was never sent, releases its reservation, leaves no record and charges no money and no model tokens; a 429, a 5xx answer or a cut call stays `held`. `result.usage.monetary_microunits` is their sum. A call charged more than its reservation, for example because the upstream returned more output than the request's output cap, is also reported on the run's handle: `host.start(...)` returns it, and after `wait()` its `handle.notices` holds a `P_MONEY_OVER_HOLD` notice for each such call, with the witness `call_id`, `operation_id`, `node`, `model`, `evidence` (`reported` or `estimated`), `reserved_microunits`, `microunits` and `over_by`, plus `served_by` when the call's record has one. The run is unchanged: the call is charged as reported, and the status, the budgets and `P_MONEY_BUDGET` are what they would be without the notice. The codes, the units, the bounds and the settlement rules are in [Pricing evidence and the model catalogue](reference-en.md#pricing-evidence-and-the-model-catalogue).

A Python node that calls a model owns its provider itself; the Program budgets do not see such a call.

### Child Programs, replacement, and graph migration

`LocalProgramHost` exposes static child linking, the child synthesis gateway, generation replacement at a held `ng.checkpoint`, and live root-Core graph migration, with synchronous and `_async` variants. The binding forwards to the C++ runtime and adds no policy of its own:

| Operation | Python signature | Result / refusal codes |
|---|---|---|
| Bind a static child | `host.bind_child(parent, binding_name, child, max_budget)` | `ModuleLinkReceipt`; unlinked `ng.spawn` fails with `P_CHILD_BINDING` |
| Start or recover children | `host.start_child(parent, link, version, input, budget, child_run_id=None, trace_id="python-program-child")` / `start_child_async(...)`, `host.recover_children(parent_run_id)` / `recover_children_async(...)` | `ProgramHandle` / `list[ProgramHandle]` |
| Answer an interrupted child | `host.resume(child_run_id, value)`, with the id from `host.run_record(parent_run_id).children[i].child_run_id`; a parent that awaits the child continues on its own, and `host.reconnect(parent_run_id)` reads its result once its record has ended | `ProgramHandle` of the child; `host.resume(parent_run_id, ...)` or a reconcile of a parent paused on a child is refused with `P_CHILD_INTERRUPTED` (witness `child_run_ids`) |
| Register a synthesis validator | `host.register_synthesis_validator(validate)` where `validate(proposal, bundle, reservation)` returns `ProgramSynthesisSemanticDecision(validator_identity, contract_identity, accepted, evidence=None)` | Required before synthesis; without a registered validator every synthesis is refused |
| Synthesize a child | `ProgramSynthesisProposal(...)`, `ProgramChildSynthesisGrant(owner_scope, parent_run_id, parent_version, expected_lineage_head_id, reviewed_source, child_budget_ceiling, template_identity, semantic_validator_identity, semantic_contract_identity, ...)`, `host.prepare_child_synthesis(parent, handoff, proposal, grant, binding_name)` / `prepare_child_synthesis_async(...)`, `host.recover_child_synthesis(parent_run_id, proposal_id)` / `recover_child_synthesis_async(...)`, `host.reserve_synthesis(source, handoff, proposal, expected_lineage_head=None)` / `reserve_synthesis_async(...)`, `host.synthesize(proposal)` | `ProgramChildSynthesisRecord` (`Bound`, or `Failed` with `P_CHILD_SYNTHESIS_SEMANTICS`); excess authority raises `P_CHILD_SYNTHESIS_AUTHORITY` |
| Hold a checkpoint | `handle.next_handoff()` / `next_handoff_async()`, `handle.latest_handoff()` / `latest_handoff_async()` | `ProgramHandoff` lease; `.wait()` / `.wait_async()` returns `ExactProgramHandoff` |
| Replace a generation | `host.replace(source, target, input, budget, replacement_run_id=None, trace_id="python-program-replace")` / `replace_async(...)` | `ProgramHandle` for the new generation; refuses with `P_REPLACEMENT_AUTHORITY`, `P_REPLACEMENT_BUDGET`, `P_REPLACEMENT_TARGET`, `P_REPLACEMENT_INPUT`, `P_REPLACEMENT_HANDOFF` |
| Migrate a live Core graph | `host.migrate_graph(source, target, semantic_adapter=None, requested_run_id=None)` / `migrate_graph_async(...)` | `ProgramHandle` for the new generation of an admitted compatible version; refuses incompatible graphs with `P_GRAPH_MIGRATION_INCOMPATIBLE` |
| Inspect lineage and records | `host.run_record(run_id)`, `host.run_lineage(logical_run_id)`, `host.run_generation(logical_run_id, generation)`, `host.child_syntheses(parent_run_id)` | `ProgramRunRecord`, `ProgramRunLineage`, `ProgramRunGeneration`, `list[ProgramChildSynthesisRecord]` |

`ProgramChildSynthesisGrant(owner_scope, parent_run_id, parent_version, expected_lineage_head_id, reviewed_source, child_budget_ceiling, template_identity, semantic_validator_identity, semantic_contract_identity, ...)` requires `template_identity`, `semantic_validator_identity` and `semantic_contract_identity` as `sha256` identities (`sha256:` followed by 64 lowercase hex digits); optional keyword arguments configure `allowed_capabilities`, `allowed_effects`, `lineage_id`, `parent_policy_fingerprint`, `minimum_execution_guarantee`, `max_source_bytes` and `max_sealed_modules`. `ProgramSynthesisSemanticDecision(validator_identity, contract_identity, accepted, evidence=None)` has no defaults for `validator_identity`, `contract_identity` or `accepted`. `LocalProgramHost.register_synthesis_validator(validate)` registers a callback `validate(proposal, bundle, reservation)` that returns a `ProgramSynthesisSemanticDecision`. Without a registered validator every synthesis is refused. The gateway accepts a decision only when it names the grant's validator and contract (`semantic_validator_identity` and `semantic_contract_identity`); a durable child synthesis (`prepare_child_synthesis`) whose decision names another validator or contract ends `Failed` with `P_CHILD_SYNTHESIS_SEMANTICS`.

```python
# The host's reviewed identities ("sha256:" + 64 lowercase hex), from its own registry.
TEMPLATE_ID, VALIDATOR_ID, CONTRACT_ID = reviewed_identities("child-worker")

def validate_synthesis(proposal, bundle, reservation):
    # The host's own check of the compiled child; here: it asks for no capability.
    accepted = not proposal.requested_capabilities
    return ng.ProgramSynthesisSemanticDecision(
        VALIDATOR_ID,
        CONTRACT_ID,
        accepted,
        evidence={"bundle_id": bundle.id, "checked": "no capabilities"},
    )

host.register_synthesis_validator(validate_synthesis)
```

A replacement target's authority must be an attenuation of the source's (`P_REPLACEMENT_AUTHORITY`), `budget` must equal the source lineage's authoritative `remaining_budget` (`P_REPLACEMENT_BUDGET`), the target must declare JavaScript control (`P_REPLACEMENT_TARGET`), `input` must bind `previous_run_id` and `handoff` (`P_REPLACEMENT_INPUT`), and the handoff reference must match the active checkpoint head (`P_REPLACEMENT_HANDOFF`). When a replacement is refused, the source run stays on its current generation and its held `ProgramHandoff` lease remains unconsumed. Existing children are carried over to the new generation and rejoined through matching `ng.spawn` bindings. `migrate_graph` moves a live root Core graph run to a new generation of an admitted compatible version at a super-step boundary, applying the `MigrationPlan` and optional `GraphSemanticMigrationAdapter` of its `ProgramGraphMigrationTarget`. See [recursive agents](PROGRAM_RECURSIVE_HARNESSES.md) for the lifecycle.

### Budgets

The `budget_ceiling` passed to `LocalProgramHost` becomes the admission policy's ceiling. Every field except `max_child_depth` and `max_total_children` must be positive, including `model_tokens`, `monetary_microunits` and `max_dynamic_compiles`, even for a Program that never calls a model. Otherwise the constructor raises `ValueError` naming the zero fields. The two child fields must be both zero or both positive. `LocalProgramHost(..., max_supported_child_depth=8)` sets both its internal compiler's and its admission profile's child-depth ceiling (inherited by `PolicySnapshot`, module resolution and the runtime), and `ProgramCompiler(..., max_supported_child_depth=8)` sets a standalone compiler's ceiling (`ng.MAX_SUPPORTED_CHILD_DEPTH = 8` by default, up to `ng.MAX_REPRESENTABLE_CHILD_DEPTH`; `0` or a value above `ng.MAX_REPRESENTABLE_CHILD_DEPTH` raises `ValueError`). The compiler and the admission profile each enforce their own ceiling, so when they differ, the smaller one wins, and `P_BUDGET_INVALID`, `P_START_BUDGET` and `P_CHILD_DEPTH` report the ceiling in force in `witness["hard_ceiling"]`.

`compile_admit(source, budget)` and `compile(source, budget)` seal `budget` into the bundle as both the minimum and the maximum of every field, and admission rejects a bundle whose sealed budget exceeds the ceiling. Each `run`, `start` and `start_active` call for that version must pass the same values, field for field. A larger or smaller budget raises `ng.ProgramDiagnosticError` with `P_START_BUDGET`, whose message names the first field that differs, for example `Program invocation budget wall_time_ms=5000 is outside its admitted bounds [10000, 10000] (policy ceiling 10000)`. To use a different budget, compile and admit again; the result is a new `ProgramVersion`. A run budget needs positive `wall_time_ms`, `max_concurrency`, `max_program_operations` and `max_core_steps`; `model_tokens` and `monetary_microunits` may be zero. Zero grants nothing: a run that uses model tokens with `model_tokens = 0` ends `BudgetExhausted`, and with `monetary_microunits = 0` every priced provider call is refused before it is sent (see [Model-calling nodes](#model-calling-nodes)). When the model-token budget stops a run, whether a reply took it over the budget or the next call was refused before it was sent, `status` is `BudgetExhausted` and `failure.code` is `NG.BudgetExhausted`; `failure.witness["model_tokens"]` holds `granted`, `used` and `over_by`. The other budgets end a run in the same shape, also when the run finishes over its grant: money with `P_MONEY_BUDGET` and `failure.witness["monetary"]`, Core steps with `P_CORE_STEP_BUDGET` and `failure.witness["core_steps"]`, and wall time with `TimedOut`, `P_RUNTIME_TIMEOUT` and `failure.witness["wall_time_ms"]`. A run that is over several budgets lists each of them in the witness, and its status and code are those of the first of wall time, model tokens, money and Core steps; see [Budgets in the Program guide](program-guide.md#budgets).

### Failure routing

A `retryPolicy(node, {...})` with `on_failure` routes a node's final failure to a handler instead of failing the run; [Program graph features](program-graphs.md#failure-routing) has the rules. A Python node names its failure with exception attributes: a string `code` (an author code such as `app.compile_error`), a boolean `retryable` and a string `public_message`. `str(exc)` never reaches a record. A node that raises `ng.ProgramDiagnosticError`, `ng.ProgramCompileError` or `ng.ProgramAdmissionError` reports a configuration verdict (`NG.ConfigError`), which is never retried or routed. When the handler has `interruptBefore`, the run stops `Interrupted` and `result.interrupt.pending_input.core_interrupt_value` holds `{"reason": "failure_route", "failure": record}`; `host.resume(run_id, value)` continues at the handler. A failure exit ends the run `Failed` with its declared code, and a node failure without a failure edge ends it `Failed` with the classified code (`NG.TaskFailed`, an author code, ...).

`ProgramRunBudget.max_node_retries` (default `None`, no ceiling) caps node retries across the whole run; `result.usage.node_retries` counts them and `result.remaining_budget.max_node_retries` is what is left. `compile_admit` does not seal it, so a run may set it without compiling again. `LocalProgramHost(..., failure_text_redactor=fn)` and `GraphEngine.compile(..., failure_text_redactor=fn)` take the redactor for nodes that set `error_text`: `fn` receives `{"node", "code", "kind", "attempts", "retryable", "public_message"}` and returns the text to keep, or `None`. Without it no text is written. On a `GraphEngine`, `result.status` is `ng.RunStatus.FailureExit` after a failure exit, and `engine.resolved_retry_policy(node)` returns the retry timing a node runs with.

`retryPolicy(node, {attempt_timeout_ms: ...})` limits each attempt of a node (100 to 3 600 000 ms). A timed-out attempt sees `input.ctx.cancel_token.is_cancelled()` become true and fails with `NG.Timeout`, retried and routable like any failure; whatever it returns afterwards is discarded. A Python body cannot be preempted, so a node that sleeps or blocks should poll the token: the next attempt starts only after the timed-out one returns, and one that has not returned within its stop deadline (the timeout again, at least one second) fails the run with `NG.EffectUncertain`. Such a body keeps running in the background, and the binding waits for it when the interpreter exits. A backoff that would cross the run's `wall_time_ms` stops retrying with kind `deadline`. On a `GraphEngine`, `engine.set_node_attempt_timeout_ms(node, ms)` sets a host timeout (`None` clears it; a definition's own timeout can only be shortened) and `engine.resolved_attempt_timeout_ms(node)` returns the one a node runs with. See [Program graph features](program-graphs.md#attempt-timeouts-and-the-deadline).

### Scheduler threads, workers and timeouts

`LocalProgramHost(..., scheduler_threads=1, worker_count=1)` takes two thread settings. `scheduler_threads` sets the number of threads in the `ProgramRuntime` scheduler pool that drives runs: JavaScript control, `callCore` dispatch, joins and deadlines. It must be at least 1. `worker_count` sets the worker pool of each Core engine for fan-out inside one graph, and must not exceed the admitted Program's `max_concurrency`; with the default 1, fan-out branches run on the scheduler thread.

A Python node body does not occupy a scheduler thread during a Program run. It runs on a worker pool that the binding owns, 32 threads by default; set `NEOGRAPH_PYTHON_NODE_THREADS` to a value from 1 to 1024 before the first Program run to change it. Even with the default single scheduler thread, several runs of the host, the members of `ng.all`, `ng.race` and `ng.quorum`, and the fan-out branches of one Core run make progress at the same time, and deadlines fire while a node runs. `ng.race` returns the first member to finish, and `ng.quorum` returns once the required successes are in. Python code still runs under the GIL, so CPU-bound nodes do not run in parallel; nodes overlap while they release the GIL, for example in `time.sleep`, I/O or a native call. A plain `GraphEngine` run keeps running Python node bodies on the calling thread.

Neither limit interrupts a running Python node; cancellation is cooperative. When the run's `wall_time_ms` runs out, the runtime cancels the run, and the result arrives once the running node returns, with `status` `TimedOut`, `failure.code` `P_RUNTIME_TIMEOUT` and the message `Program wall-time budget (N ms) expired`. `failure.witness["wall_time_ms"]` holds `granted`, `used` and `over_by`, and the text of the operation that the timeout interrupted is in `failure.witness["cause_message"]`. When the deadline of `ng.await(command, timeoutMs, sourceSite)` passes, the run ends `TimedOut` with `P_AWAIT_TIMEOUT`, and a completion that arrives after the deadline is not accepted. In both cases the child Core run is cancelled; a node that checks `input.ctx.cancel_token.is_cancelled()` stops early, and one that ignores it delays the result until it returns. `TimedOut` and `Cancelled` results list the Core nodes that completed in `execution_trace`.

Program engines print no lint and no fan-out notice to stderr. The notice that recommends `EngineConfig::worker_count` comes only from a `GraphEngine` you build yourself.

### In-memory state and resume

By default `LocalProgramHost` keeps bundles, versions, activations, run records and checkpoints in memory inside the host object, and writes nothing to disk. Resume a run through the host instance that started it, while that object is alive. After a process restart, or from another `LocalProgramHost`, `resume()` raises `ng.ProgramDiagnosticError` with `P_RUN_NOT_FOUND`: `run '<id>' was not found in this LocalProgramHost; runs are kept in memory by the host that started them`. When built with `-DNEOGRAPH_BUILD_POSTGRES=ON`, `LocalProgramHost(..., postgres_connection_string=...)` backs program metadata, transitions and checkpoints in PostgreSQL (mutually exclusive with `sqlite_directory`), and standalone `PostgresProgramStore` and `PostgresProgramTransitionStore` are also exposed.

With `sqlite_directory=path` the host keeps bundles, versions, run records and checkpoints in SQLite files in that directory (`program.db`, `checkpoints.db`) and its provider calls in a provider-call journal (`provider_calls.db`), so a run survives the process: a host opened on the same directory with the same registry continues it. `resume()` continues an interrupted run, and `reconnect(run_id)` continues a run that a stopped process left running. Recovery never sends a journaled request again: the journal replays the reply, and the call is charged once. A host that binds a provider also needs `native_history_archive=` (`ng.NativeArchive.provision` the first time, `ng.NativeArchive.open` later), because the journal keeps every reply under the archive's custody. `reconnect()` takes the run over by its ownership fence and continues it from its last checkpoint at once; a process that still runs the run publishes nothing more and stops at its next Core checkpoint save, with `P_RUN_TAKEN_OVER`: it runs at most the super-step it is in, and one stale checkpoint write from it remains possible. A `define()`-only Program run without child budgets (`max_child_depth` and `max_total_children` both 0) holds an execution lease while it runs; the takeover deletes it, and the continued run keeps the absolute wall-time deadline the run was started with. Once that deadline has passed, `reconnect()` ends the run `TimedOut` with `P_RUN_LEASE_EXPIRED` and charges the calls it had journaled. Crash recovery resumes from the run's last durable checkpoint, for example the one an interrupt left. Each Core call continues where it stopped (#402): a `callCore`, or a typed plan's `call_core`, that saved a Core checkpoint continues from its latest one, so a call that had finished replays its result and one that had paused asks its question again. A call that stopped before its first checkpoint may have started without a trace: `reconnect()` returns the run `Interrupted` with `result.interrupt.pending_effect` naming it (`root.javascript.<n>`, or the plan operation), for JavaScript and typed plans alike (#404). Call `host.reconcile(run_id, resolution, result=None, pending_id=None)` / `reconcile_async(...)` with `ProgramEffectReconciliation` (`Completed`, `Failed`, or `Unknown`): `Unknown` leaves the run `AmbiguousEffect`, and `Completed` with the call's result continues the run, which gets back the wall time and Core steps the call had reserved (#403). The tokens and money it reserved stay spent, because what it used is unknown. `ProgramPendingEffect` also exposes read-only `idempotency` (`ProgramEffectIdempotency`), `reconciliation`, `reconciled_result`, `core_node`, and `core_interrupt_value`.

`resume(run_id, value)` returns a handle; call `.wait()` for the result. Without `pending_id` it resumes the run's single awaiting call. When none or several calls are awaiting, it raises `ValueError`; pass `result.interrupt.pending_input.call_id` as `pending_id` to name the call exactly. `fork(run_id, value, version, budget)` starts a new run of `version` from the run's exact checkpoint (or `checkpoint_id=`) and answers its pending call with `value`; `budget` is the fork's share of the source run's `remaining_budget`: `wall_time_ms`, `model_tokens`, `monetary_microunits`, `max_program_operations`, `max_core_steps` and `max_dynamic_compiles` are amounts, which the fork takes out of what the source has left (the source keeps the rest), and `max_concurrency` is a limit, which the fork carries up to the source's own (the source keeps its own). A fork larger than the source's remainder raises `P_FORK_BUDGET`, and one that would leave the source with no `wall_time_ms` or no `max_core_steps` raises `P_FORK_SOURCE_BUDGET`; neither changes the source. `pending_id=` names the call as for `resume()`. The fork replays what the paused run finished, as `resume()` does: a node or Send that finished in the paused step is neither run nor charged again, and its provider call is not sent again (#390). A node or Send that runs again in the fork, such as the paused one, replays the provider calls it made before it asked from the source run's journal, re-bound to the fork: they are neither sent nor charged again (#405). That replay needs a durable provider-call journal, which a host with `sqlite_directory` has. An in-memory host has none, so there a node that runs again in the fork sends and charges its earlier provider calls again, and the fork says so: the handle `fork()` returns has `notices`, a list of `ng.ProgramNotice` objects (`code`, `message`, `witness`). When the paused attempt recorded provider calls in the paused operation, `notices` holds one notice with the code `P_FORK_PROVIDER_CALLS_NOT_JOURNALED`. Its `witness` has `source_run_id`, `source_attempt`, `operation_id`, `calls` (each with `call_id`, `node`, `model` and `microunits`) and the calls' total `microunits`. The notice is not an error and changes neither what the fork sends nor what it charges. It cannot tell which listed calls the fork runs again, because a call of a node that finished in the paused step is replayed from the step's saved writes and is not sent again (#390). A fork on a host with a journal, and a fork whose paused attempt recorded no call in the paused operation, have an empty list. The list belongs to the handle `fork()` returned and is not stored with the run, so every other handle, `reconnect()`'s included, has an empty list. When a Core step paused on several interrupts, `result.interrupt.pending_input.core_interrupt_id` (or `pending_effect.core_interrupt_id`) names the Core interrupt this pending call answers, and `resume()` answers exactly that one; the step's other interrupts ask again, one pending call at a time. With one Core interrupt it is `""` (#388). `fork()` answers exactly that interrupt as well, and the forked run asks the step's other questions again (#394). A fork of a JavaScript `main()` continues the command its source paused in, as `resume()` does: `main()` runs again with the source run's input (the fork's `input` is not used), the commands that finished replay from the source's command journal without running, sending or charging again, and the paused `callCore` resumes from its checkpoint with `value` (#395). A recorded failure the fork replays keeps its provider evidence: the fork re-binds that evidence from the source run's custody to its own, so `result.failure.provider_outcome` is restored in the fork as in the source (#398).

With a `sqlite_directory`, a resume or a fork uses a journaled provider call after SchemaProvider's descriptor policy has changed (#543): the journal names a call by what the request asks, not by the policy that admitted it, and `handle.notices` shows `P_PROVIDER_CALL_POLICY_CHANGED` after `wait()`. A fork that finds the source's call but cannot match it, as with a journal written by 0.15, fails with `NG.ConfigError` rather than send and charge the call again. A host opened with `fork_may_resend_provider_calls=True` sends it instead, which the provider may charge again, and `handle.notices` then has `P_FORK_PROVIDER_CALL_RESENT`. The default is `False`.

The `execution_trace` of a result returned by `resume()` lists only the Core nodes that ran after the resume; nodes that ran before the interrupt appear in the interrupted result. For a Core `a → b → c` that interrupts before `b`, the interrupted result has `["a"]` and the resumed result has `["b", "c"]`.

## Mandatory lifecycle Hooks

Hooks are triggered by host lifecycle events, not by a model deciding to call a tool.

```python
data = ng.HookDefinitionData()
data.phase = ng.HookPhase.CheckpointPublished
data.target_id = "audit"
data.delivery = ng.HookDelivery.BlockingMandatory
data.failure_mode = ng.HookFailureMode.FailClosed
data.effect = ng.ToolEffectClass.ReadOnly

mapper = ng.HookInputMapper()
mapper.kind = ng.HookInputMapperKind.Template
mapper.value_template = {"kind": "checkpoint"}
data.input_mapper = mapper

definition = ng.HookDefinition.create(data)
journal = ng.SQLiteHookJournal("hooks.sqlite3")
runtime = ng.create_hook_runtime(
    [definition],
    {"audit": lambda arguments, event_type, event_data: persist(arguments)},
    journal=journal,
)
engine.set_hook_runtime(runtime)
```

Passing `journal=ng.SQLiteHookJournal(path)` backs the outbox durably in SQLite (defaults to `InMemoryHookJournal`); `journal.pending()`, `journal.reconciliation_required()`, and `journal.get(invocation_id)` inspect `HookOutboxEntry` state across restarts. A callback failure under `FailClosed` blocks the protected runtime boundary. `Continue` is available only when observational loss is acceptable.

For durable mediated tool effects across Core runs and resumes, bind each tool to its exact executable identity with `SQLiteToolEffectBroker(db_path, {tool: "exec/id"})` (accepts a dict or sequence of `(tool, executable_id)` pairs; Python `Tool` subclasses using attribute storage or native `MCPTool` instances share exact C++ `Tool*` identity regardless of compile vs broker construction order) and pass `tool_effect_broker=` and `tool_effect_grant=ng.ToolEffectGrantIdentity(...)` as keyword-only arguments to `GraphEngine` `run`, `run_stream`, `resume`, `resume_from`, `run_async`, `run_stream_async`, `resume_async`, or `resume_from_async`.

`HookBoundaryBlocked` carries the blocked Hook's `invocation_id` and its `state` (`"failed"`, `"timed_out"`, ...). Python tools follow the [tool failure contract](reference-en.md#tool-failure-contract): a `HookBoundaryBlocked` raised inside a tool (for example by a nested engine run) stops the run and a `NodeInterrupt` pauses it, while any other exception becomes a tool result the model reads. That result carries the exception's type and message, such as `ValueError: bad input`, cut to `ToolExecutionPolicy.error_limit_bytes` (2048 bytes by default); the traceback is not sent to the provider but logged on the `neograph_engine.tools` logger at WARNING.

## Runtime context, Skills and strict dispatch

The binding exposes immutable RAW history records, context artifacts, epochs, required Skills/constraints, transformation receipts and provider dispatch receipts.

When creating a RAW `RuntimeHistoryRecord`, set `RuntimeHistoryRecordData.trust` to `RuntimeTrustClass.ModelOutput` for an Assistant message. The default `UntrustedInput` accepts only User messages; using it for Assistant output is rejected. These labels describe message provenance. They grant no tool-execution, budget or code authority, and do not replace genuine native replay custody.

```python
requirements = ng.RuntimeContextRequirements()
requirements.required_artifact_ids = [skill.id, constraint.id]
requirements.required_skill_artifact_ids = [skill.id]

assembler = ng.RuntimeTurnAssembler(
    context_store,
    max_input_tokens=32_000,
    requirements=requirements,
)
```

`ContextTransformReceipt` permits arbitrary derived evidence but requires every required artifact to remain byte-identical.

For the full strict path use durable SQLite stores:

```python
contexts = ng.SQLiteContextStore("runtime.sqlite3")
receipts = ng.SQLiteProviderDispatchReceiptStore("runtime.sqlite3")
hooks = ng.create_hook_runtime(definitions, callbacks)

profile = ng.StrictRuntimeProfile(
    provider,
    contexts,
    receipts,
    hooks,
    provider_binding_identity,
    max_input_tokens=32_000,
    required_context_artifact_ids=[constraint.id],
    required_skill_artifact_ids=[skill.id],
)
profile.activate("tenant-a", strict_epoch)
outcome = profile.invoke(request)
profile.attach(engine)
```

`max_input_tokens` is compared with a heuristic estimate of the encoded request (its bytes divided by three), not with a tokenizer count; see [Context budget](STRICT_RUNTIME_INTERPOSITION.md#context-budget).

The profile is host-stepped, as in C++: the host appends RAW records and activates a new epoch for every provider call. A call that presents assistant or tool messages added since its epoch's first dispatch raises `RuntimeError`, and the message names this contract. That is what a tool loop inside one `engine.run()` does after `profile.attach(engine)`; see [Host-stepped contract](STRICT_RUNTIME_INTERPOSITION.md#host-stepped-contract).

## HITL and state

Static `interrupt_before`/`interrupt_after`, dynamic `NodeInterrupt`, synchronous `resume`, asyncio `resume_async`, and exact `resume_from` and `resume_from_async` require a checkpoint store.

A Python node dispatched by `ng.Send` that raises `ng.NodeInterrupt` pauses the run like any other node: `run`, `run_stream`, `run_async` and `run_stream_async` return an interrupted `RunResult` with a checkpoint, and `resume`, `resume_async`, `resume_from` and `resume_from_async` run that Send with the answer while the node that emitted the Sends and the Sends that finished replay without running again. When several nodes or Sends of one step raise `ng.NodeInterrupt`, `result.interrupts` lists every one as `{"id", "node", "value"}` and `result.interrupt_id` names the first. `resume`, `resume_async`, `resume_from` and `resume_from_async` take `interrupt_id=` and answer that interrupt, or the first one without it; each other paused node or Send asks its own question again on that resume, and the next resume answers it (#388). An `interrupt_id` that is not pending raises `ValueError`. `RunMetadata.resume_interrupt_id` carries the same id. The answer reaches only the node or Send it answers, in the step the resume re-enters: in every later step of the resumed run `input.ctx.resume_value`, and a tool gate's `ToolGateContext.resume_value`, are `None`, so a node or gate that asks there pauses the run again (#393). A resume after an `interrupt_before` pause gives the value to the node the gate held; one after an `interrupt_after` pause gives it to no node. When several gated nodes are ready in one step, each gate is answered on its own: the run pauses again before the next gated node until every gate of the step is answered, and each gated node then receives the answer to its own gate (#396). In one step, a node or Send that fails outranks one that asks, whatever their order: the run raises the failure and reports no interrupt; only an uncertain effect (a `NodeInterrupt` whose payload `kind` is `tool_effect_reconciliation`) still pauses beside a failure, so that it can be reconciled (#392).

`input.ctx.resume_interrupt_id` tells a node which interrupt `input.ctx.resume_value` answers (#406): the id of the node's own `NodeInterrupt` (`"s3:review"`, as `result.interrupt_id` reports it), whether the resume named it with `interrupt_id=` or answered the first one, and `None` when the value is the approval of the `interrupt_before` gate that held the node. A gated node that also asks its own question raises `ng.NodeInterrupt` while `resume_interrupt_id` is `None`, so the approval to run is not taken as its answer; the [concepts guide](concepts.md) shows the pattern.

Python `CheckpointStore` subclasses can implement `requires_managed_budget(thread_id) -> bool`. This synchronous virtual method reads persisted managed-bank denial obligations; the engine's native async facade calls it, and the binding acquires the GIL for the Python override. Report the truthful persisted obligation even when checkpoint state has been stripped or deleted. Omitting the override preserves the native explicit unsupported-backend error rather than returning `False`.

This reader grants no spending, restoration or lease authority. Managed bounded execution still needs actual supported native managed-budget leases; implementing the reader alone cannot supply them.

```python
if result.interrupted:
    result = engine.resume(result_thread_id, {"approved": True})
```

A turn that continues after an approval can stream like the first one. `resume`, `resume_from`, `resume_async` and `resume_from_async` take `callback=`, which receives the `GraphEvent`s of the resumed turn as `run_stream` does for a run: on the thread that drives a synchronous call, and on the loop thread for an asyncio one. An exception that the callback raises does not stop the run: on a synchronous call it goes to `sys.unraisablehook`, which prints it to stderr by default, and on an asyncio call it is raised on the loop, where the loop's exception handler reports it. `callback` is keyword-only on all four, and so is `metadata` on `resume` and `resume_async`.

```python
async def approve(engine, thread_id, answer, on_event):
    # The resumed turn streams its tokens and carries a deadline of its own.
    metadata = ng.RunMetadata(timeout_ms=30_000, trace_id="trace-42")
    return await engine.resume_async(
        thread_id, answer, callback=on_event, metadata=metadata
    )
```

Use `get_state_history`, `update_state`, and `fork` for inspection and time-travel. `get_state_view()` provides flat Pydantic-backed channel access while `get_state()` retains the canonical nested representation.

## Async and cancellation

`run_async`, `run_stream_async`, `resume_async` and `resume_from_async` return `asyncio.Future` objects. Cancelling one of these graph Futures requests cancellation through `CancelToken`, a resumed run included. When the call takes a `RunConfig` whose `cancel_token` is set, cancelling the Future cancels that token. Native I/O must reach its cancellation boundary before the operation finishes. Graph streaming callbacks return to the caller's asyncio loop thread. When the interpreter exits, an `atexit` hook that the module registers on import stops the thread behind these Futures, and the pools that run Python node and tool bodies, before finalization starts: it lets the Python code that is running finish, abandons runs that are still waiting, and a later `run_async`, `run_stream_async`, `resume_async` or `resume_from_async` raises `RuntimeError`.

Provider `invoke` and `dispatch` are synchronous Python methods. Their bindings release the GIL while the native call runs, then acquire it for Python provider overrides and event callbacks. Event callbacks receive owned `ProviderEvent` values and may run on a native worker thread. Use `loop.call_soon_threadsafe` when a callback must update asyncio-owned state.

Assign an observer with `request.on_event = callback`, or clear it with `None`. Reading `request.on_event` preserves the original Python callable's identity; `RunConfig.on_provider_event` follows the same rule. Each event exposes a string `kind` and a typed `value`; a `ProviderPartDelta` value owns its `bytes`. Retaining an event after the callback does not retain a borrowed SDK text view. Call `token.cancel()` on the token assigned to `request.cancel_token` to request cancellation.

Use `asyncio.to_thread(provider.invoke, request)` to keep a synchronous provider call off the event-loop thread. Cancelling that await alone does not cancel the provider call: assign a `CancelToken` to `request.cancel_token` and request cancellation explicitly.

For a valid prepared handle whose token is already cancelled, provider dispatch preflight returns an owned SDK `Cancelled` failure. Synchronous dispatch drains the same native async provider path. Cancellation at graph, host or coroutine entry is a separate boundary and can raise before a `ProviderOutcome` is returned; requesting cancellation does not guarantee typed `Cancelled` data at every boundary. A cancellation request also cannot prove that no request was sent, that remote work stopped or that no charge will be incurred.

The [pybind11 GIL documentation](https://pybind11.readthedocs.io/en/stable/advanced/misc.html#global-interpreter-lock-gil) explains why releasing the GIL and reacquiring it for Python callbacks are separate binding responsibilities.

## Protocols and observability

- MCP client tools are available through `neograph_engine.mcp` when built.
- A2A client types are available through `neograph_engine.a2a` when built.
- `ProtocolHostAdapter` integrates official Python A2A/ACP server SDKs with NeoGraph session semantics, including graph interrupts (see [Hosting an agent behind the A2A and ACP SDKs](#hosting-an-agent-behind-the-a2a-and-acp-sdks)).
- `neograph_engine.tracing` and `neograph_engine.openinference` emit vendor-neutral OTel/OpenInference data for Phoenix, Langfuse, Arize and compatible backends.

### Hosting an agent behind the A2A and ACP SDKs

The Python package has no A2A or ACP server. The official SDKs own the transport and the wire format, and `ProtocolHostAdapter` runs the engine for their callbacks: the A2A context id or ACP session id is the NeoGraph `thread_id`, checkpoints resume the conversation, `cancel(request_id)` cancels the underlying `run_async()`, and `stream()` yields token events followed by one final event. [Examples 27 and 28](../bindings/python/examples/README.md) host the same demo graph through each SDK.

A graph that pauses for a human (`interrupt_before`, a `NodeInterrupt`, a tool gate) is reported to the protocol client, and the client's answer resumes the checkpoint the run paused at:

| Adapter call | What it does |
|---|---|
| `stream(payload, thread_id=..., interrupts=True)` | Ends with one `interrupt` event instead of the `final` one. `event.interrupt` is a `ProtocolInterrupt`: `reason`, `payload`, `node`, `checkpoint_id`, `interrupt_id`. |
| `resume_stream(answer, thread_id=..., interrupt=None)` | Resumes with `resume_value(answer, interrupt)`; yields `token` events, then `final` or another `interrupt`. |
| `resume_payload(answer, thread_id=...)` | The same without streaming; returns the response text. |
| `pending_interrupt(thread_id)`, `discard_interrupt(thread_id)` | The pause the adapter remembers for a thread, and forgetting it (a canceled task, a cancelled permission request). |

`ProtocolHostAdapter(..., resume_value=callable)` maps the protocol's answer to the value the paused node reads from `input.ctx.resume_value`. The default is the answer itself: the text of an A2A follow-up message, or the id of the ACP permission option (`"approve"` or `"reject"`), as the native servers do. Without `interrupts=True`, `stream()`, `run()` and `run_payload()` raise `ProtocolInterrupted` for a paused graph; before, they returned the last message of the state as if it were the answer. The pause is remembered in memory per thread, and the engine needs a checkpoint store to resume it. After a restart, pass a `ProtocolInterrupt` built from stored ids as `interrupt=` (with a `checkpoint_id` it resumes exactly that checkpoint). With no recorded pause and no `interrupt=`, `resume_stream()` and `resume_payload()` raise `LookupError`, because resuming a thread that is not paused would return the text of its last turn.

The A2A executor renders the pause as an `input-required` task and resumes it on the next message to that task; the ACP agent sends `session/request_permission` in the same turn. [A2A](a2a.md#interrupts-when-you-host-from-python) and [ACP](acp.md#permission-requests-when-you-host-from-python) describe each mapping. The NeoGraph collaboration envelope, Program-backed A2A tasks and tenant isolation of the native servers are not part of this path.

### Native A2A discovery and streaming

`a2a.WireDialect` is `V1_0` (primary) or `V0_3` (compatibility). `client.wire_dialect()` returns `None` after construction or forced card fetch until a card-selected RPC or successful probe. `AgentCard.supported_interfaces` contains detached `AgentInterface` records with `url`, `protocol_binding`, `protocol_version`, `tenant`; `card.raw` is observational JSON. Before its first call the native client fetches the card and selects a compatible JSONRPC interface, preferring its normalized base URL. RPCs go to that interface's URL when it has the base URL's origin; `client.set_allow_cross_origin_interfaces(True)` lets a card name another origin, and `client.endpoint_url()` reports the endpoint in use. Only when no card can be fetched does the client probe, 1.0 first, falling back to 0.3 on `-32601`, `-32009` or HTTP 400; card-selected calls do not fallback. Message ids are random UUIDs. `a2a.A2ARpcError` retains the actual integer `.code`.

```python
from neograph_engine import a2a
from uuid import uuid4

client = a2a.A2AClient("http://127.0.0.1:8080")
card = client.fetch_agent_card()
for interface in card.supported_interfaces:
    print(interface.protocol_version, interface.tenant)

params = a2a.MessageSendParams()
params.message.message_id = str(uuid4())
params.message.role = a2a.Role.User
params.message.parts = [
    a2a.Part.text_part("Explain this item."),
    a2a.Part.text_part("Keep the answer short."),
]
configuration = a2a.MessageSendConfiguration()
configuration.blocking = True
configuration.accepted_output_modes = ["text/plain"]
params.configuration = configuration
events = []

def on_event(event):
    events.append(event)  # Owned snapshot remains valid after the callback.
    return True

task = client.send_message_stream(params, on_event)
print(client.wire_dialect(), task.id, task.state)
```

Start an actual local A2A server on that endpoint before running this example; it is separate from the Chat loopback peer. `send_message(params)` is the nonstreaming multipart overload; text convenience overloads remain. Set credentials explicitly with `client.set_authorization_header(authorization_header)` and keep the value out of logs. `Part.media_type`, `file`, `data`, `metadata`, message extensions/reference IDs and task artifacts retain typed/data observations, never provider native authority.

`params.message` and `Task.status` are live inline records; optional configuration, vectors and event children are detached snapshots requiring reassignment to update mutable inputs. `StreamEvent.type` uses `StreamEvent.Type.StatusUpdate/ArtifactUpdate/Task`; inspect `status_update`, `artifact_update`, `task` and `is_final()`. V1 opening tasks are not final; native SSE assembles status and append/replace artifact updates. Blocking calls release the GIL; callbacks acquire it and retain GIL-safe owners. Callback delivery does not permit output-observed redispatch. Callback threads are not promised to be an asyncio loop; use `loop.call_soon_threadsafe` when needed.


Import `OpenInferenceProvider` from `neograph_engine.openinference`. Its constructor is `OpenInferenceProvider(inner: Provider, tracer, *, span_name="llm.complete")`; the facade delegates to the native C++ wrapper, which inherits typed `prepare(request)`, `dispatch(prepared)` and `invoke(request)`. The default span name is a label, not a restored `complete` method. Install `opentelemetry-api` and `opentelemetry-sdk`; construction requires the OTel API, and export requires a configured SDK span processor/exporter.

Preparation, failed admission and abandonment create no LLM span. An admitted dispatch starts one span and ends it on completion, SDK failure or a dispatch exception. The prepared operation retains the Python tracer adapter even after the wrapper and external tracer references are collected. Blocking `invoke`/`dispatch` release the GIL; OTel calls and Python-reference destruction acquire it. Tracer failures follow the native best-effort policy without replacing the owned outcome, original events or product exception.

The adapter calls the Python tracer's `start_span` at dispatch. Caller context is not automatically carried into native worker threads. Capture the intended OTel parent context before dispatch and pass it explicitly through a tracer adapter, as below; do the same for graph-node providers when they need a graph/node parent. OTel documents [explicit parent-context selection](https://opentelemetry-python.readthedocs.io/en/latest/api/trace.html#opentelemetry.trace.Tracer.start_span).

The example's `ParentContextTracer` keeps one captured parent context. For a different logical parent, capture fresh context and construct a new adapter/provider wrapper; reusing the old adapter keeps its earlier parent.

With `provider` and `controls` from the provider example above, restart the one-request peer before running this fragment:

```python
import neograph_engine as ng
from opentelemetry import context as otel_context
from opentelemetry.sdk.trace import TracerProvider
from opentelemetry.sdk.trace.export import ConsoleSpanExporter, SimpleSpanProcessor
from neograph_engine.openinference import OpenInferenceProvider

class ParentContextTracer:
    def __init__(self, tracer, parent_context):
        self.tracer = tracer
        self.parent_context = parent_context

    def start_span(self, name):
        return self.tracer.start_span(name, context=self.parent_context)

traces = TracerProvider()
traces.add_span_processor(SimpleSpanProcessor(ConsoleSpanExporter()))
tracer = traces.get_tracer("python-guide")
with tracer.start_as_current_span("request"):
    observed = OpenInferenceProvider(
        provider, ParentContextTracer(tracer, otel_context.get_current()),
        span_name="llm.request",
    )
    request = ng.make_provider_request(
        observed, "example-model",
        [ng.ProviderMessage(role=ng.ProviderRole.User,
                            parts=[ng.Text("Say hello.")])],
        controls=controls,
    )
    prepared = observed.prepare(request)
    outcome = observed.dispatch(prepared)
    print("consumed:", prepared.consumed)
    print("failure:", outcome.failure is not None)
    print(outcome.text)
traces.shutdown()
```

The console exporter should show `llm.request` with `openinference.span.kind="LLM"` and its `parent_id` matching the `request` span's `span_id`. With the linked peer, the printed result is consumed, has no failure, and contains `Hello.`. For a fresh request, `observed.invoke(request)` combines the same preparation and dispatch; never dispatch the consumed handle again.

LLM span fields contain the admitted model, declared temperature/output cap, public message roles and visible `Text` content, and known input/output/total usage counts. Missing counts omit the corresponding attributes; reported zero remains zero. A streaming request adds `llm.token` events only for visible text-content deltas, with text in `attributes["chunk"]`. SDK failures set ERROR status using the safe message and retain partial public output; successful completions set OK. `request.on_event` still receives the original typed events.

Native replay, reasoning parts, raw envelopes and raw events do not enter these LLM span fields. The outcome still retains its native messages and evidence; tracing exports grant neither replay custody nor accounting authority. Public text can contain sensitive application data, so choose prompts and an exporter accordingly. `openinference_tracer(tracer, *, root_name="graph.run", node_span_prefix="node.", on_event=None)` remains the separate graph-event context manager; it does not replace provider LLM spans.

## Optional components

The public package marks optional C++ components honestly:

- `_HAVE_PROGRAM`, `_HAVE_SQLITE`, `_HAVE_POSTGRES`, `_HAVE_MCP`, `_HAVE_A2A`, `_HAVE_GRPC`;
- missing components are absent rather than emulated in Python;
- the PyPI wheel enables Program/QuickJS, LLM, MCP, SQLite, the dependency-free gRPC client (`neograph_engine.grpc`), and dynamic native plugins (`load_native_plugin`); source builds follow their CMake options.

## Tests and examples

The binding suite covers Core execution, custom callbacks, asyncio, cancellation, Program compilation/runtime, mandatory Hooks, strict context, SQLite persistence, protocols and README examples.

- [Python examples](../bindings/python/examples/README.md)
- [C++ examples](../examples/README.md)
- [Program guide](program-guide.md)
- [Strict runtime interposition](STRICT_RUNTIME_INTERPOSITION.md)
