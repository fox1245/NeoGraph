"""NeoGraph — C++ graph agent engine, Python bindings.

This package re-exports the symbols of the underlying ``_neograph`` C
extension. The C extension is what links against ``libneograph_*.so``;
this file is the stable Python import surface so editor tooling and
``help(neograph_engine)`` see something more useful than ``<module>``.

Distribution name on PyPI: ``neograph-engine``. The bare ``neograph``
name was already taken on PyPI (a Python LangGraph wrapper); the
``-engine`` suffix makes the positioning explicit — this package IS
the C++ runtime, not a Python wrapper around someone else's runtime.

Example:
    >>> import neograph_engine as ng
    >>> from neograph_engine.llm import SchemaProvider
    >>> provider = SchemaProvider(ng.load_provider_descriptor(descriptor_json))
    >>> ctx = ng.NodeContext(provider=provider)
    >>> engine = ng.GraphEngine.compile(my_graph_dict, ctx)
    >>> result = engine.run(ng.RunConfig(thread_id="demo", input={...}))
"""

import json as _json
import os as _os


def _ensure_ssl_ca_bundle() -> None:
    """Select a host CA bundle for bundled TLS libraries.

    Preserve an explicit ``SSL_CERT_FILE``; otherwise choose certifi when
    available. ``ProviderRuntimeOptions`` passes this choice explicitly to the
    SDK's libcurl transport. Set ``NEOGRAPH_SKIP_CERT_AUTOFIX=1`` to leave host
    certificate configuration untouched.
    """
    if _os.environ.get("NEOGRAPH_SKIP_CERT_AUTOFIX"):
        return
    if _os.environ.get("SSL_CERT_FILE"):
        return  # honour an explicit override
    try:
        import certifi  # type: ignore[import-untyped]
    except ImportError:
        return  # Source installs without certifi retain the transport's host trust store.
    bundle = certifi.where()
    if bundle and _os.path.isfile(bundle):
        _os.environ["SSL_CERT_FILE"] = bundle


_ensure_ssl_ca_bundle()


from ._neograph import (
    ToolDecision,
    ToolGateContext,
    ToolConcurrency,
    ToolExecutionPolicy,
    ToolExecutionPolicyRegistry,
    ToolExecutionController,
    HookPhase,
    HookDelivery,
    HookFailureMode,
    HookIdempotency,
    HookPredicateKind,
    RuntimeEventField,
    HookInputMapperKind,
    ToolEffectClass,
    HookPredicate,
    HookInputMapper,
    HookDefinitionData,
    HookDefinition,
    HookRuntime,
    HookBoundaryBlocked,
    HookExecutionState,
    ExternalEffectReceipt,
    HookExecutionReceipt,
    HookOutboxEntry,
    HookJournal,
    InMemoryHookJournal,
    ToolEffectGrantIdentity,
    ToolEffectBroker,
    create_hook_runtime,

    # Long-term memory across conversations (#97)
    Store,
    InMemoryStore,
    StoreItem,

    # Pre-flight checks on a graph definition (#97)
    validate,
    upgrade_topology,
    ValidationReport,
    Diagnostic,

    # Versioning
    __version__,
    TOPOLOGY_SCHEMA_VERSION,

    # Provider surface
    Provider,
    ChatMessage,
    ToolCall,
    ChatTool,
    GeneratedArtifact,
    ProviderMode,
    ProviderControls,
    ProviderRequest,
    PreparedProviderRequest,
    ProviderObserverLimits,
    ProviderRetryPolicy,
    ProviderOutcome,
    ProviderCompletion,
    ProviderPartialCompletion,
    ProviderFailure,
    ProviderError,
    ProviderErrorKind,
    ProviderRetryClass,
    ProviderRetrySafety,
    ProviderStopReason,
    ProviderStopKind,
    ProviderAttemptEvidence,
    ProviderUsage,
    ProviderCostSource,
    ProviderCostStatus,
    ProviderCostRounding,
    ProviderUsdAmount,
    ProviderReportedCost,
    UsageCount,
    UsageEvidence,
    UsageStage,
    UsageQuality,
    UsageConflict,
    ProviderRole,
    ProviderMessage,
    Text,
    Refusal,
    ProviderToolCall,
    ProviderToolCallKind,
    InvalidToolCall,
    InvalidToolCallReason,
    Thinking,
    RedactedThinking,
    ServerToolResult,
    ProviderToolResult,
    ToolResultHostMetadata,
    Reasoning,
    Opaque,
    Thought,
    ProviderMedia,
    ProviderMediaKind,
    ProviderMediaSource,
    ProviderImageDetail,
    ProviderCitation,
    ProviderServedModel,
    ProviderServedRelation,
    NativeReplay,
    NativeContext,
    NativeArchive,
    NativeArchiveLimits,
    ProviderEvent,
    ProviderPartKind,
    ProviderDeltaChannel,
    ProviderLocalId,
    ProviderPartHeader,
    ProviderBegin,
    ProviderMessageBegin,
    ProviderPartBegin,
    ProviderPartDelta,
    ProviderPartSeal,
    ProviderMessageSeal,
    ProviderUsageUpdate,
    ProviderStop,
    ProviderCommit,
    ProviderFail,
    ProviderRawWire,
    ProviderResponseEnvelope,
    ValidatedDescriptor,
    ProviderHttpVersion,
    ProviderRuntimeLimits,
    ProviderSemanticLimits,
    ProviderTransportOptions,
    ProviderSseLimits,
    ProviderResponseFormat,
    OpenRouterMaxPrice,
    OpenRouterRouting,
    ChatReasoningOptions,
    ResponsesVerbosity,
    ResponsesTruncation,
    ResponsesInclude,
    MessagesThinkingMode,
    MessagesOutputEffort,
    MessagesCacheTtl,
    MessagesCacheControl,
    MessagesToolChoiceMode,
    MessagesToolChoice,
    GeminiHistoryMode,
    GeminiThinkingLevel,
    GeminiSafetyCategory,
    GeminiSafetyThreshold,
    GeminiSafetySetting,
    GeminiToolChoiceMode,
    GeminiToolChoice,
    OpenRouterImageConfig,
    OpenRouterPlugin,
    ChatOutputModality,
    ChatAudioOutput,
    ChatControls,
    ResponsesApproximateLocation,
    ResponsesWebSearchTool,
    ResponsesImageGenerationTool,
    ResponsesFileSearchTool,
    ResponsesToolSearchTool,
    ResponsesSkillReference,
    ResponsesContainerAutoEnvironment,
    ResponsesShellTool,
    ResponsesContainerNetworkPolicy,
    ResponsesCodeInterpreterTool,
    ResponsesMcpToolFilter,
    ResponsesMcpTool,
    ResponsesComputerTool,
    ResponsesComputerUsePreviewTool,
    ResponsesOpenRouterServerTool,
    ResponsesGenericHostedTool,
    ResponsesOutputModality,
    ResponsesMcpApproval,
    ResponsesControls,
    MessagesUserLocation,
    MessagesToolDefinition,
    MessagesMcpServer,
    MessagesContainerSkill,
    MessagesControls,
    GeminiResponseModality,
    GeminiVoiceConfig,
    GeminiSpeakerVoiceConfig,
    GeminiSpeechConfig,
    GeminiImageConfig,
    GeminiTranscriptionMode,
    GeminiAudioTranscriptionConfig,
    GeminiAudioFormat,
    GeminiGoogleSearchTool,
    GeminiUrlContextTool,
    GeminiCodeExecutionTool,
    GeminiGoogleMapsTool,
    GeminiComputerUseTool,
    GeminiFileSearchTool,
    GeminiMcpServer,
    GeminiRetrievalConfig,
    GenerateControls,
    InteractionsDelivery,
    InteractionsAudioResponseFormat,
    InteractionsImageResponseFormat,
    InteractionsVideoResponseFormat,
    InteractionsTextResponseFormat,
    InteractionsSpeechConfig,
    InteractionsSpeakerConfig,
    InteractionsTranscriptionMode,
    InteractionsTranscriptionConfig,
    InteractionsGoogleSearchTool,
    InteractionsUrlContextTool,
    InteractionsCodeExecutionTool,
    InteractionsControls,
    PreparedEndpoint,
    ImagesRequest,
    ImagesResult,
    DecisionKind,
    DecisionOption,
    DecisionQuestion,
    DecisionsRequest,
    DecisionAnswer,
    DecisionsResult,
    EmbeddingInput,
    EmbeddingsRequest,
    EmbeddingsResult,
    RerankRequest,
    RerankRanked,
    RerankResult,
    ModerationInput,
    ModerationRequest,
    ModerationVerdict,
    ModerationResult,
    SpeechRequest,
    SpeechResult,
    TranscriptionRequest,
    TranscriptionResult,
    VideoRequest,
    JobHandle,
    JobStatus,
    JobState,
    JobPoll,
    JobDownload,
    JobContent,
    FileState,
    ProviderFile,
    FileSource,
    FileUpload,
    FileGet,
    FileDelete,
    FileList,
    FilePage,
    FileDeleted,
    FileDownload,
    FileUploadSession,
    FileUploadProgress,
    FileUploadStart,
    FileUploadPart,
    FileUploadComplete,
    FileUploadQuery,
    FileUploadCancel,
    BatchItem,
    BatchSubmit,
    BatchCounts,
    Batch,
    BatchGet,
    BatchCancel,
    BatchDelete,
    BatchDeleted,
    BatchResults,
    BatchLine,
    TokenCount,
    TokenCountResult,
    GenerationGet,
    GenerationResult,
    WebhookEvent,
    batch_jsonl,
    batch_custom_id,
    batch_inline_lines,
    batch_decode_line,
    files_media,
    verify_webhook,
    ProviderDeploymentHeaderEnvironment,
    load_provider_descriptor_with_environment_headers,
    load_provider_descriptor_with_deployment_headers,
    ProviderRuntimeOptions as _NativeProviderRuntimeOptions,
    ProviderOutcomeError,
    ProviderObserverError,
    ProviderBudgetSettlementError,
    load_provider_descriptor,
    make_provider_request,
    project_message,
    portable_message,
    ProviderDescriptorPolicy,
    ProviderRuntimePolicy,
    provider_policy_json,
    provider_model_catalogue_json,
    provider_codec_defaults_json,
    load_provider_policy,
    builtin_provider_policy,
    load_provider_runtime_policy,
    builtin_provider_runtime_policy,
    ProviderBudgetAuthority,
    ProviderOutcomes,
    ProviderLoopEntry,
    ProviderLoopHistory,
    provider_messages_write,

    # Runtime context and controlled provider boundary
    RuntimeTrustClass,
    ContextArtifactKind,
    ContextPlacement,
    RuntimeGuaranteeProfile,
    StabilityClass,
    AnchorMode,
    ContextBreakReason,
    ContextPrefixClaim,
    AssemblyLayout,
    ClassSource,
    STABILITY_DERIVATION_RULE_VERSION,
    order_context_artifacts,
    validate_context_layout,
    ContextStabilityRefusal,
    ContextStabilityError,
    COMPACTION_PRODUCER_ID,
    derive_stability_class,
    verify_context_epoch_claim,
    ContextPrefixBoundary,
    RuntimeHistoryRecordData,
    RuntimeHistoryRecord,
    ContextArtifactData,
    ContextArtifact,
    ContextEpochData,
    ContextEpoch,
    ContextAssemblyReceiptData,
    ContextAssemblyReceipt,
    ContextStoreFeed,
    ContextStoreHead,
    ContextStoreAppendResult,
    ContextArtifactPutResult,
    ContextHistoryRange,
    ContextStore,
    DurableContextStore,
    InMemoryContextStore,
    ContextBudgetBlocked,
    RuntimeContextRequirements,
    RuntimeTurnAssembler,
    ContextTransformReceiptData,
    ContextTransformReceipt,
    validate_context_transform_receipt,
    ProviderDispatchReceiptData,
    ProviderDispatchReceipt,
    ProviderDispatchReceiptPutResult,
    ProviderDispatchOutcomePutResult,
    ProviderDispatchState,
    ProviderDispatchOutcomeReceiptData,
    ProviderDispatchOutcomeReceipt,
    ProviderDispatchReceiptStore,
    DurableProviderDispatchReceiptStore,
    InMemoryProviderDispatchReceiptStore,
    ControlledProvider,
    RuntimeInterpositionController,
    StrictRuntimeProfile,

    Artifact,
    ArtifactEvent,
    ArtifactEventKind,
    ArtifactExecutionMode,
    ArtifactOperation,
    ArtifactOperationStatus,
    ArtifactPollPolicy,
    ArtifactProvider,
    ArtifactRequest,
    # Graph types
    ChannelWrite,
    Send,
    Command,
    NodeResult,

    # v0.4 unified-dispatch surface (PR 7) — new node API
    NodeInput,
    RunContext,
    CancelToken,

    # Custom-node surface
    GraphState,
    NodeFactory,
    ReducerRegistry,
    ConditionRegistry,
    GraphRegistry,

    # Dynamic native C ABI plugins
    NATIVE_PLUGINS_AVAILABLE,
    NATIVE_PLUGIN_ABI_VERSION,
    NATIVE_PLUGIN_ENTRY_SYMBOL,
    NativePluginUnavailable,
    NativePluginOptions,
    NativePluginNodeInfo,
    NativePluginToolInfo,
    NativePluginInfo,
    NativePluginTool,
    NativePlugin,
    load_native_plugin,

    # Topology schema export (issue #56) — drift-proof palette source
    # without an argument this reflects the legacy process-global palette;
    # pass a GraphRegistry to export the selected built-in + scoped palette.
    export_schema,

    # Engine
    GraphEngine,
    RunConfig,
    RunMetadata,
    RunResult,
    RunStatus,
    RetryPolicy,
    CacheScope,
    UsageAccumulator,
    CheckpointPhase,
    CheckpointDurability,
    Checkpoint,
    PendingWrite,
    CheckpointStore,
    InMemoryCheckpointStore,

    # Streaming
    StreamMode,
    GraphEvent,
    # Streaming helpers (Python module — no C++ side)
    # exposed via `from neograph_engine.streaming import message_stream`
    # but also re-exported here for discoverability.

    # Constants
    START_NODE,
    END_NODE,
)


class ProviderRuntimeOptions(_NativeProviderRuntimeOptions):
    """SDK transport options with the package's host CA-bundle default.

    An explicit ``ca_file`` (including an empty string) is preserved. Otherwise
    the bundle selected by ``SSL_CERT_FILE`` or the package's certifi setup is
    passed to libcurl; API keys are never read implicitly.
    """

    def __init__(self, api_key="", default_timeout_ms=None, ca_file=None,
                 workers=None):
        options = {"api_key": api_key}
        if default_timeout_ms is not None:
            options["default_timeout_ms"] = default_timeout_ms
        if workers is not None:
            options["workers"] = workers
        options["ca_file"] = (
            _os.environ.get("SSL_CERT_FILE", "") if ca_file is None else ca_file
        )
        super().__init__(**options)

# Source builds may omit the LLM target while retaining typed Core APIs.
try:
    from ._neograph import SchemaProviderDefaults  # noqa: F401
    _HAVE_LLM = True
except ImportError:
    _HAVE_LLM = False


# Optional Program / QuickJS control plane. Wheels enable it; Core-only source
# builds may intentionally compile it out.
try:
    from ._neograph import (  # noqa: F401
        ProgramSourceKind,
        ExecutionGuarantee,
        ProgramExecutableKind,
        ProgramExecutableIdentity,
        ProgramTerminalStatus,
        ProgramRunBudget,
        MAX_SUPPORTED_CHILD_DEPTH,
        MAX_REPRESENTABLE_CHILD_DEPTH,
        ProgramBudgetBounds,
        ProgramBudgetLimits,
        ProgramUsage,
        ProgramMonetaryRecord,
        ProgramSource,
        ProgramRegistrySnapshot,
        ProgramRegistryBuilder,
        ProgramBundle,
        ProgramCompiler,
        ProgramCompileError,
        ProgramAdmissionError,
        ProgramDiagnosticError,
        ProgramChildSynthesisError,
        ProgramSynthesisValidationError,
        ProgramRegistryError,
        ProgramJavaScriptCompileLimits,
        ProgramVersion,
        ProgramResult,
        ProgramFailure,
        ProgramCoreCheckpointIdentity,
        ProgramPendingInputKind,
        ProgramPendingState,
        ProgramEffectIdempotency,
        ProgramEffectReconciliation,
        ProgramPendingInput,
        ProgramPendingEffect,
        ProgramInterrupt,
        ExactProgramHandoffReference,
        ExactProgramHandoff,
        ProgramHandoff,
        ProgramReplacementReceipt,
        ProgramModuleLinkReceipt,
        ModuleLinkReceipt,
        ProgramChildState,
        ProgramPersistedInvocation,
        ProgramChildRecord,
        ProgramRunRecord,
        ProgramRunLineage,
        ProgramRunGeneration,
        program_run_lineage_id,
        MigrationCompatibility,
        GraphMigrationCompatibility,
        MigrationDiagnostic,
        MigrationBlocker,
        MigrationPlan,
        GraphMigrationPlan,
        GraphMetadataChange,
        GraphSemanticMigrationAdapter,
        GraphMigrationCapsule,
        ProgramGraphMigrationReceipt,
        ProgramGraphMigrationTarget,
        program_synthesis_source_identity,
        ProgramSynthesisProposal,
        ProgramSynthesisReservation,
        ProgramSynthesisSemanticDecision,
        ProgramSynthesisValidationReceipt,
        ProgramSynthesisReceipt,
        ProgramSynthesisResult,
        ProgramChildSynthesisGrant,
        ProgramChildSynthesisParent,
        ProgramChildSynthesisAuthorization,
        authorize_program_child_synthesis,
        ProgramChildSynthesisResult,
        ProgramChildSynthesisState,
        ProgramChildSynthesisRecord,
        ProgramSynthesisGateway,
        ProgramHandle,
        ProgramNotice,
        ProgramActivation,
        ProgramActivationResult,
        LocalProgramHost,
        javascript_authoring_capability_manifest,
    )
    _HAVE_PROGRAM = True
except ImportError:
    _HAVE_PROGRAM = False

# PostgresCheckpointStore is only present when the binding was built
# with -DNEOGRAPH_BUILD_POSTGRES=ON. The PyPI wheel builds it on supported
# platforms after bundling libpq; source builds can enable it explicitly.
# Re-export when available
# so source-build users / advanced installs get the durable store
# under the same `neograph_engine.PostgresCheckpointStore` name.
try:
    from ._neograph import PostgresCheckpointStore  # noqa: F401
    _HAVE_POSTGRES = True
except ImportError:
    _HAVE_POSTGRES = False

try:
    from ._neograph import (  # noqa: F401
        PostgresProgramStore,
        PostgresProgramTransitionStore,
    )
    _HAVE_PROGRAM_POSTGRES = True
except ImportError:
    _HAVE_PROGRAM_POSTGRES = False

# SqliteCheckpointStore is present when the binding was built with
# -DNEOGRAPH_BUILD_SQLITE=ON (default ON; libsqlite3 is a tiny,
# ubiquitous system library). Durable, single-file, cross-process
# checkpoint store — survives between separate process invocations
# sharing the same DB path, with no DB server to provision.
try:
    from ._neograph import (  # noqa: F401
        SqliteCheckpointStore,
        SQLiteContextStore,
        SQLiteHookJournal,
        SQLiteProviderDispatchReceiptStore,
        SQLiteToolEffectBroker,
    )
    _HAVE_SQLITE = True
except ImportError:
    _HAVE_SQLITE = False

# A2A (Agent-to-Agent protocol) — present when the binding was built
# with neograph::a2a (the default for v0.2.1+). The submodule wraps
# A2AClient + AgentCard + Task/Message/Part/TaskState/Role and is
# reachable as `neograph_engine.a2a.A2AClient(...)`.
try:
    from ._neograph import a2a  # noqa: F401
    _HAVE_A2A = True
except ImportError:
    _HAVE_A2A = False

# MCP (Model Context Protocol) — present when the binding was built with
# neograph::mcp, which the wheel now does (issue #95). Reachable as
# `neograph_engine.mcp.MCPClient(...)`. get_tools() hands back C++ tools that go
# straight into NodeContext(tools=[...]). Graph dispatch retains a conservative
# per-tool default; configure ToolExecutionPolicyRegistry only after verifying
# that the remote server safely accepts concurrent requests.
try:
    from ._neograph import mcp  # noqa: F401
    _HAVE_MCP = True
except ImportError:
    _HAVE_MCP = False

try:
    from ._neograph import grpc  # noqa: F401
    from ._neograph.grpc import (  # noqa: F401
        GrpcWireMode,
        GrpcClientOptions,
        GrpcHealthResult,
        GrpcRunGraphRequest,
        GrpcRunGraphResponse,
        GrpcGraphEvent,
        GrpcGraphClient,
        GrpcRemoteTool,
        GrpcToolJsonOptions,
        GrpcToolConfig,
        GrpcTool,
        GrpcCheckpointStore,
        CheckpointWriteFenceError,
        ToolRequestRejected,
        RemoteControlFailure,
        CancelledException,
    )
    _HAVE_GRPC = True
except ImportError:
    _HAVE_GRPC = False

# Re-import the C++ Tool / NodeContext bindings under private names so
# we can shadow them with Python-side wrappers below.
from ._neograph import Tool as _CppTool
from ._neograph import NodeContext as _CppNodeContext


class Tool:
    """Base class for Python-defined tools.

    Subclass and override:
      - ``get_name(self) -> str``               (required)
      - ``get_definition(self) -> ChatTool``    (required — sent to LLM)
      - ``execute(self, arguments) -> str``     (required — `arguments` is a dict)

    The ``ChatTool`` returned by ``get_definition()`` describes what
    arguments the LLM may pass — its ``name`` MUST match
    ``get_name()``, otherwise the engine's tool-dispatch lookup misses.
    Pass instances into ``NodeContext(tools=[...])``; the engine takes
    ownership at compile time so a Python reference isn't required to
    keep them alive.

    Example::

        class CalculatorTool(neograph_engine.Tool):
            def get_name(self):
                return "calculator"

            def get_definition(self):
                return neograph_engine.ChatTool(
                    name="calculator",
                    description="Evaluate a math expression",
                    parameters={
                        "type": "object",
                        "properties": {"expression": {"type": "string"}},
                        "required": ["expression"],
                    },
                )

            def execute(self, arguments):
                import ast, operator
                tree = ast.parse(arguments["expression"], mode="eval")
                return str(eval(compile(tree, "", "eval")))

    **When ``execute`` raises.** The model reads a failed call as a tool result
    whose ``error`` is the exception's type and message, such as
    ``ValueError: bad input``, cut to ``ToolExecutionPolicy.error_limit_bytes``
    (2048 bytes by default). The traceback, with the file paths and frames of
    your code, is not sent to the provider: it is logged on the
    ``neograph_engine.tools`` logger at WARNING, with the exception as
    ``exc_info``. Put what the model should read in the message.
    """

    def get_name(self) -> str:
        raise NotImplementedError(
            "Tool subclasses must override get_name() to return the "
            "tool's name (must match the name in get_definition()).")

    def get_definition(self):
        raise NotImplementedError(
            "Tool subclasses must override get_definition() to return "
            "a ChatTool describing the tool's parameter schema.")

    def execute(self, arguments) -> str:
        raise NotImplementedError(
            "Tool subclasses must override execute(arguments) to "
            "perform the tool's work and return a string result.")


class AsyncTool(Tool):
    """A tool that may run concurrently with its siblings (issue #96).

    When the model asks for several tools in one turn, NeoGraph dispatches them
    together. Whether they actually *overlap* is up to the tool:

    - Subclass :class:`Tool` and yours will not. It runs to completion before
      the next one starts, exactly as Python tools always have. An existing
      tool that keeps state cannot suddenly find itself racing a copy of
      itself — that guarantee is why concurrency is opt-in rather than default.

    - Subclass ``AsyncTool`` and yours will. Write the same ``execute()``; the
      binding runs it on a worker thread so it can overlap with its siblings.

    ::

        class Fetch(neograph_engine.AsyncTool):
            def get_definition(self):
                d = neograph_engine.ChatTool()
                d.name = "fetch"
                d.description = "Fetch a URL"
                return d

            def execute(self, arguments):
                return requests.get(arguments["url"]).text   # releases the GIL

            def get_name(self):
                return "fetch"

    **What the speedup depends on, plainly.** A Python function holds the GIL
    while it runs. Your tool overlaps with its siblings only while it is *not*
    holding it — that is, while it is blocked on I/O, which is when CPython
    lets go. An HTTP call, a socket read, a database query, ``time.sleep``: all
    release it, and all overlap.

    A tool that burns CPU in Python holds the GIL for its whole body and will
    **not** overlap, no matter how many threads it is handed. Declaring such a
    tool ``AsyncTool`` buys nothing. (If the heavy work happens inside numpy, a
    C extension, or a subprocess, the GIL is released there and it does
    overlap.)

    **Thread safety is now yours.** Two calls to the same AsyncTool can be in
    flight at once — the model is free to ask for the same tool twice in one
    turn. Keep per-call state on the stack, not on ``self``.

    Concurrency is bounded by an internal worker pool (32 threads by default;
    set ``NEOGRAPH_TOOL_THREADS`` to change it). These threads spend their time
    blocked on I/O, so a generous pool costs little.
    """


class NodeContext(_CppNodeContext):
    """Engine context — provider, tools, model, instructions, provider_controls.

    ``provider_controls`` (``ProviderControls``) are the typed request controls
    the built-in ``llm_call`` node sends, such as ``max_output_tokens``.

    Python ``tools`` live in the ``_pytools`` attribute; the compile binding
    wraps them into an owned C++ ``ToolSet`` before constructing nodes. The
    compiled engine retains the same tool objects independently of subsequent
    Python context reassignment or list mutation.
    Native provider copies retain their Python override owner independently.
    Reassigning ``provider`` releases this context's lease, not a compiled
    engine's lease.
    """

    def __init__(self, provider=None, tools=None,
                 model="", instructions="", extra_config=None,
                 provider_controls=None):
        super().__init__(
            provider=provider,
            model=model,
            instructions=instructions,
            extra_config=extra_config or {},
            provider_controls=provider_controls,
        )
        # compile() snapshots this replaceable Python list into a ToolSet.
        self._pytools = list(tools or [])

    @property
    def tools(self):
        """Mutable Python tool list; compilation snapshots its current entries."""
        return self._pytools

    @tools.setter
    def tools(self, value):
        self._pytools = list(value or [])


class NodeInterrupt(Exception):
    """Pause the graph from inside a node, resumably (issue #94).

    Raise this when the node has decided — from what it is actually holding,
    which is something no graph definition can know in advance — that a human
    has to look before it goes on::

        class ApprovalNode(neograph_engine.GraphNode):
            def run(self, input):
                answer = input.ctx.resume_value
                if answer is None:
                    raise neograph_engine.NodeInterrupt(
                        {"tool": "shell", "cmd": "rm -rf build/"},
                        reason="shell command needs approval")
                if not answer.get("approved"):
                    return [neograph_engine.ChannelWrite("result", "refused")]
                ...

    The engine catches it, checkpoints, and hands the caller a ``RunResult``
    with ``interrupted=True``, ``interrupt_node`` naming this node, and
    ``interrupt_value`` carrying ``{"reason": ..., "value": ...}``. The caller
    answers with ``engine.resume(thread_id, {"approved": True})``, and the node
    runs again — this time with the answer on ``input.ctx.resume_value``. Only
    this node receives the answer: a node of a later step of the resumed run
    sees ``input.ctx.resume_value`` as ``None`` and asks its own question
    (#393).

    This is the dynamic counterpart to ``interrupt_before`` / ``interrupt_after``
    in the graph definition, which pause at a node picked when the graph was
    written.

    A plain reason works too, and is what the C++ examples have always shown::

        raise neograph_engine.NodeInterrupt("needs human approval")

    Anything raised that is *not* a NodeInterrupt stays an error: a bug in a
    node must fail the run loudly, not masquerade as a question for a human.
    """

    def __init__(self, value=None, reason=None):
        # One positional argument covers both shapes. A string is the reason
        # (the C++ one-argument constructor); anything else is the payload,
        # and the reason falls back to its JSON form so logs and checkpoints
        # still have something human-readable to show.
        if isinstance(value, str) and reason is None:
            self.reason = value
            self.value = None
        else:
            self.value = value
            if reason is not None:
                self.reason = reason
            elif value is None:
                self.reason = ""
            else:
                self.reason = _json.dumps(value, ensure_ascii=False,
                                          separators=(",", ":"))
        super().__init__(self.reason)


class GraphNode:
    """Base class for Python-defined graph nodes.

    Subclass this and override ``run(input)`` and ``get_name()``. Read
    graph state from ``input.state``, per-run metadata from ``input.ctx``,
    and the optional streaming callback from ``input.stream_cb``. Return
    channel writes, ``Command`` (routing override), ``Send`` (dynamic
    fan-out), or a :class:`NodeResult` combining them.

    Register a factory so the JSON graph definition can reference your
    node by type name::

        class CounterNode(neograph_engine.GraphNode):
            def __init__(self, name):
                super().__init__()
                self._name = name

            def get_name(self):
                return self._name

            def run(self, input):
                current = input.state.get("count") or 0
                return [neograph_engine.ChannelWrite("count", current + 1)]

        neograph_engine.NodeFactory.register_type(
            "counter",
            lambda name, config, ctx: CounterNode(name),
        )

    ``run`` is a regular Python method, not ``async def``. The C++ bridge
    owns the coroutine boundary and acquires the GIL before each call.
    During a streaming run, ``input.stream_cb`` is a callable accepting
    one ``GraphEvent``; it is ``None`` for non-streaming runs.
    """

    def __init__(self):
        # Nothing to do in the base — the C++ wrapper holds the
        # engine-side reference. Subclasses that need init can call
        # ``super().__init__()`` for parity with idiomatic Python
        # subclassing patterns.
        pass

    def get_name(self) -> str:
        raise NotImplementedError(
            "GraphNode subclasses must override get_name() to return "
            "the unique node name within the graph.")

    def run(self, input):
        raise NotImplementedError(
            "GraphNode subclasses must implement run(input). See "
            "docs/migration-v0.4-to-v1.0.md for the execute* migration.")


def node(type_name=None):
    """Decorator: register a function as a write-only node type.

    Sugar for the common case where your node is a pure function of
    state: takes a :class:`GraphState`, returns a list of channel
    writes. No subclassing and no ``NodeInput`` handling required.

    ::

        @neograph_engine.node("greet")
        def greet_node(state):
            return [neograph_engine.ChannelWrite("messages",
                [{"role": "assistant", "content": "hi!"}])]

    The decorated function is registered as a node type. Its name in
    the JSON definition is ``type_name`` (or the function's ``__name__``
    if not given). Internally we wrap it in a tiny GraphNode subclass.

    Limitations: decorator nodes can't emit Command / Send. Subclass
    :class:`GraphNode` and implement ``run(input)`` for those.
    """

    def decorator(fn):
        registered_type = type_name or fn.__name__

        class _DecoratorNode(GraphNode):
            def __init__(self, name):
                super().__init__()
                self._name = name

            def get_name(self):
                return self._name

            # v0.4: use the unified run() override. The decorated user
            # function still takes ``state`` directly (the simplest sugar
            # signature); we adapt by passing input.state to it.
            def run(self, input):
                return fn(input.state) or []

        NodeFactory.register_type(
            registered_type,
            lambda name, config, ctx: _DecoratorNode(name),
        )
        return fn

    return decorator

__all__ = [
    "__version__",
    "Provider",
    "Tool",
    "ChatMessage",
    "ToolCall",
    "ChatTool",
    "GeneratedArtifact",
    "ProviderMode", "ProviderControls", "ProviderRequest",
    "PreparedProviderRequest", "ProviderObserverLimits", "ProviderRetryPolicy",
    "ProviderOutcome", "ProviderCompletion", "ProviderPartialCompletion",
    "ProviderFailure", "ProviderError", "ProviderErrorKind", "ProviderRetryClass",
    "ProviderRetrySafety", "ProviderStopReason", "ProviderStopKind",
    "ProviderAttemptEvidence", "ProviderUsage", "UsageCount", "UsageEvidence",
    "ProviderCostSource", "ProviderCostStatus", "ProviderCostRounding",
    "ProviderUsdAmount", "ProviderReportedCost",
    "UsageStage", "UsageQuality", "UsageConflict", "ProviderRole", "ProviderMessage",
    "Text", "Refusal", "ProviderToolCall", "ProviderToolCallKind", "InvalidToolCall",
    "InvalidToolCallReason", "Thinking", "RedactedThinking", "ServerToolResult",
    "ProviderToolResult", "ToolResultHostMetadata", "Reasoning", "Opaque", "Thought",
    "ProviderMedia", "ProviderMediaKind", "ProviderMediaSource", "ProviderImageDetail",
    "ProviderCitation", "ProviderServedModel", "ProviderServedRelation", "NativeReplay", "NativeContext",
    "NativeArchive", "NativeArchiveLimits", "ProviderEvent", "ProviderPartKind",
    "ProviderDeltaChannel", "ProviderLocalId", "ProviderPartHeader", "ProviderBegin",
    "ProviderMessageBegin", "ProviderPartBegin", "ProviderPartDelta",
    "ProviderPartSeal", "ProviderMessageSeal", "ProviderUsageUpdate", "ProviderStop",
    "ProviderCommit", "ProviderFail", "ProviderRawWire", "ProviderResponseEnvelope",
    "ValidatedDescriptor", "ProviderHttpVersion", "ProviderRuntimeOptions",
    "ProviderRuntimeLimits", "ProviderSemanticLimits", "ProviderResponseFormat",
    "ProviderTransportOptions", "ProviderSseLimits",
    "OpenRouterMaxPrice", "OpenRouterRouting", "ProviderOutcomeError", "ProviderObserverError",
    "ChatReasoningOptions", "ResponsesVerbosity", "ResponsesTruncation",
    "ResponsesInclude", "MessagesThinkingMode", "MessagesOutputEffort",
    "MessagesCacheTtl", "MessagesCacheControl", "MessagesToolChoiceMode",
    "MessagesToolChoice", "GeminiHistoryMode", "GeminiThinkingLevel",
    "GeminiSafetyCategory", "GeminiSafetyThreshold", "GeminiSafetySetting",
    "GeminiToolChoiceMode", "GeminiToolChoice",
    "OpenRouterImageConfig", "OpenRouterPlugin", "ChatOutputModality", "ChatAudioOutput",
    "ChatControls", "ResponsesApproximateLocation", "ResponsesWebSearchTool",
    "ResponsesImageGenerationTool", "ResponsesFileSearchTool", "ResponsesToolSearchTool",
    "ResponsesSkillReference", "ResponsesContainerAutoEnvironment", "ResponsesShellTool",
    "ResponsesContainerNetworkPolicy", "ResponsesCodeInterpreterTool", "ResponsesMcpToolFilter",
    "ResponsesMcpTool", "ResponsesComputerTool", "ResponsesComputerUsePreviewTool",
    "ResponsesOpenRouterServerTool", "ResponsesGenericHostedTool", "ResponsesOutputModality",
    "ResponsesMcpApproval", "ResponsesControls", "MessagesUserLocation", "MessagesToolDefinition",
    "MessagesMcpServer", "MessagesContainerSkill", "MessagesControls", "GeminiResponseModality",
    "GeminiVoiceConfig", "GeminiSpeakerVoiceConfig", "GeminiSpeechConfig", "GeminiImageConfig",
    "GeminiTranscriptionMode", "GeminiAudioTranscriptionConfig", "GeminiAudioFormat",
    "GeminiGoogleSearchTool", "GeminiUrlContextTool", "GeminiCodeExecutionTool",
    "GeminiGoogleMapsTool", "GeminiComputerUseTool", "GeminiFileSearchTool", "GeminiMcpServer",
    "GeminiRetrievalConfig", "GenerateControls", "InteractionsDelivery",
    "InteractionsAudioResponseFormat", "InteractionsImageResponseFormat",
    "InteractionsVideoResponseFormat", "InteractionsTextResponseFormat", "InteractionsSpeechConfig",
    "InteractionsSpeakerConfig", "InteractionsTranscriptionMode", "InteractionsTranscriptionConfig",
    "InteractionsGoogleSearchTool", "InteractionsUrlContextTool", "InteractionsCodeExecutionTool",
    "InteractionsControls",
    "PreparedEndpoint", "ImagesRequest", "ImagesResult", "DecisionKind", "DecisionOption", "DecisionQuestion",
    "DecisionsRequest", "DecisionAnswer", "DecisionsResult", "EmbeddingInput", "EmbeddingsRequest",
    "EmbeddingsResult", "RerankRequest", "RerankRanked", "RerankResult", "ModerationInput",
    "ModerationRequest", "ModerationVerdict", "ModerationResult", "SpeechRequest", "SpeechResult",
    "TranscriptionRequest", "TranscriptionResult", "VideoRequest", "JobHandle", "JobStatus", "JobState",
    "JobPoll", "JobDownload", "JobContent", "FileState", "ProviderFile", "FileSource", "FileUpload",
    "FileGet", "FileDelete", "FileList", "FilePage", "FileDeleted", "FileDownload", "FileUploadSession",
    "FileUploadProgress", "FileUploadStart", "FileUploadPart", "FileUploadComplete", "FileUploadQuery",
    "FileUploadCancel", "BatchItem", "BatchSubmit", "BatchCounts", "Batch", "BatchGet", "BatchCancel",
    "BatchDelete", "BatchDeleted", "BatchResults", "BatchLine", "TokenCount", "TokenCountResult",
    "GenerationGet", "GenerationResult", "WebhookEvent", "batch_jsonl", "batch_custom_id",
    "batch_inline_lines", "batch_decode_line", "files_media", "verify_webhook",
    "ProviderDeploymentHeaderEnvironment",
    "load_provider_descriptor_with_environment_headers",
    "load_provider_descriptor_with_deployment_headers",
    "ProviderBudgetSettlementError", "load_provider_descriptor",
    "make_provider_request", "project_message",
    "portable_message",
    "ProviderDescriptorPolicy", "ProviderRuntimePolicy", "provider_policy_json",
    "provider_model_catalogue_json", "provider_codec_defaults_json", "load_provider_policy",
    "builtin_provider_policy",
    "load_provider_runtime_policy", "builtin_provider_runtime_policy",
    "ProviderBudgetAuthority", "ProviderOutcomes", "ProviderLoopEntry",
    "ProviderLoopHistory", "provider_messages_write",
    "RuntimeTrustClass",
    "ContextArtifactKind",
    "ContextPlacement",
    "RuntimeGuaranteeProfile",
    "StabilityClass",
    "AnchorMode",
    "ContextBreakReason",
    "ContextPrefixClaim",
    "AssemblyLayout",
    "ClassSource",
    "STABILITY_DERIVATION_RULE_VERSION",
    "order_context_artifacts",
    "validate_context_layout",
    "ContextStabilityRefusal",
    "ContextStabilityError",
    "COMPACTION_PRODUCER_ID",
    "derive_stability_class",
    "verify_context_epoch_claim",
    "ContextPrefixBoundary",
    "RuntimeHistoryRecordData",
    "RuntimeHistoryRecord",
    "ContextArtifactData",
    "ContextArtifact",
    "ContextEpochData",
    "ContextEpoch",
    "ContextAssemblyReceiptData",
    "ContextAssemblyReceipt",
    "ContextStoreFeed",
    "ContextStoreHead",
    "ContextStoreAppendResult",
    "ContextArtifactPutResult",
    "ContextHistoryRange",
    "ContextStore",
    "DurableContextStore",
    "InMemoryContextStore",
    "ContextBudgetBlocked",
    "RuntimeContextRequirements",
    "RuntimeTurnAssembler",
    "ContextTransformReceiptData",
    "ContextTransformReceipt",
    "validate_context_transform_receipt",
    "ProviderDispatchReceiptData",
    "ProviderDispatchReceipt",
    "ProviderDispatchReceiptPutResult",
    "ProviderDispatchOutcomePutResult",
    "ProviderDispatchState",
    "ProviderDispatchOutcomeReceiptData",
    "ProviderDispatchOutcomeReceipt",
    "ProviderDispatchReceiptStore",
    "DurableProviderDispatchReceiptStore",
    "InMemoryProviderDispatchReceiptStore",
    "ControlledProvider",
    "RuntimeInterpositionController",
    "StrictRuntimeProfile",
    "Artifact",
    "ArtifactEvent",
    "ArtifactEventKind",
    "ArtifactExecutionMode",
    "ArtifactOperation",
    "ArtifactOperationStatus",
    "ArtifactPollPolicy",
    "ArtifactProvider",
    "ArtifactRequest",
    "NodeContext",
    "ChannelWrite",
    "Send",
    "Command",
    "NodeResult",
    "NodeInput",
    "RunContext",
    "CancelToken",
    "GraphState",
    "GraphNode",
    "AsyncTool",
    "NodeInterrupt",
    "Store",
    "InMemoryStore",
    "StoreItem",
    "validate",
    "upgrade_topology",
    "ValidationReport",
    "Diagnostic",
    "ToolDecision",
    "ToolGateContext",
    "ToolConcurrency",
    "ToolExecutionPolicy",
    "ToolExecutionPolicyRegistry",
    "ToolExecutionController",
    "HookPhase",
    "HookDelivery",
    "HookFailureMode",
    "HookIdempotency",
    "HookPredicateKind",
    "RuntimeEventField",
    "HookInputMapperKind",
    "ToolEffectClass",
    "HookPredicate",
    "HookInputMapper",
    "HookDefinitionData",
    "HookDefinition",
    "HookRuntime",
    "HookBoundaryBlocked",
    "HookExecutionState",
    "ExternalEffectReceipt",
    "HookExecutionReceipt",
    "HookOutboxEntry",
    "HookJournal",
    "InMemoryHookJournal",
    "ToolEffectGrantIdentity",
    "ToolEffectBroker",
    "create_hook_runtime",
    "NodeFactory",
    "ReducerRegistry",
    "ConditionRegistry",
    "GraphRegistry",
    "NATIVE_PLUGINS_AVAILABLE",
    "NATIVE_PLUGIN_ABI_VERSION",
    "NATIVE_PLUGIN_ENTRY_SYMBOL",
    "NativePluginUnavailable",
    "NativePluginOptions",
    "NativePluginNodeInfo",
    "NativePluginToolInfo",
    "NativePluginInfo",
    "NativePluginTool",
    "NativePlugin",
    "load_native_plugin",
    "export_schema",
    "node",
    "GraphEngine",
    "RunConfig",
    "RunMetadata",
    "RetryPolicy",
    "CacheScope",
    "UsageAccumulator",
    "RunResult",
    "RunStatus",
    "CheckpointPhase",
    "CheckpointDurability",
    "Checkpoint",
    "PendingWrite",
    "CheckpointStore",
    "InMemoryCheckpointStore",
    # Postgres/SqliteCheckpointStore appended dynamically below when present.
    "StreamMode",
    "GraphEvent",
    "TOPOLOGY_SCHEMA_VERSION",
    "START_NODE",
    "END_NODE",
]

if _HAVE_LLM:
    __all__.append("SchemaProviderDefaults")

if _HAVE_A2A:
    __all__.append("a2a")

if _HAVE_GRPC:
    __all__.extend([
        "grpc",
        "GrpcWireMode",
        "GrpcClientOptions",
        "GrpcHealthResult",
        "GrpcRunGraphRequest",
        "GrpcRunGraphResponse",
        "GrpcGraphEvent",
        "GrpcGraphClient",
        "GrpcRemoteTool",
        "GrpcToolJsonOptions",
        "GrpcToolConfig",
        "GrpcTool",
        "GrpcCheckpointStore",
        "CheckpointWriteFenceError",
        "ToolRequestRejected",
        "RemoteControlFailure",
        "CancelledException",
    ])

if _HAVE_POSTGRES:
    __all__.append("PostgresCheckpointStore")

if _HAVE_PROGRAM_POSTGRES:
    __all__.extend([
        "PostgresProgramStore",
        "PostgresProgramTransitionStore",
    ])

if _HAVE_SQLITE:
    __all__.extend([
        "SqliteCheckpointStore",
        "SQLiteContextStore",
        "SQLiteHookJournal",
        "SQLiteProviderDispatchReceiptStore",
        "SQLiteToolEffectBroker",
    ])

if _HAVE_PROGRAM:
    __all__.extend([
        "ProgramSourceKind",
        "ExecutionGuarantee",
        "ProgramExecutableKind",
        "ProgramExecutableIdentity",
        "ProgramTerminalStatus",
        "ProgramRunBudget",
        "MAX_SUPPORTED_CHILD_DEPTH",
        "MAX_REPRESENTABLE_CHILD_DEPTH",
        "ProgramBudgetBounds",
        "ProgramBudgetLimits",
        "ProgramUsage",
        "ProgramMonetaryRecord",
        "ProgramSource",
        "ProgramRegistrySnapshot",
        "ProgramRegistryBuilder",
        "ProgramBundle",
        "ProgramCompiler",
        "ProgramCompileError",
        "ProgramAdmissionError",
        "ProgramDiagnosticError",
        "ProgramChildSynthesisError",
        "ProgramSynthesisValidationError",
        "ProgramRegistryError",
        "ProgramJavaScriptCompileLimits",
        "ProgramVersion",
        "ProgramResult",
        "ProgramFailure",
        "ProgramCoreCheckpointIdentity",
        "ProgramPendingInputKind",
        "ProgramPendingState",
        "ProgramEffectIdempotency",
        "ProgramEffectReconciliation",
        "ProgramPendingInput",
        "ProgramPendingEffect",
        "ProgramInterrupt",
        "ExactProgramHandoffReference",
        "ExactProgramHandoff",
        "ProgramHandoff",
        "ProgramReplacementReceipt",
        "ProgramModuleLinkReceipt",
        "ModuleLinkReceipt",
        "ProgramChildState",
        "ProgramPersistedInvocation",
        "ProgramChildRecord",
        "ProgramRunRecord",
        "ProgramRunLineage",
        "ProgramRunGeneration",
        "program_run_lineage_id",
        "MigrationCompatibility",
        "GraphMigrationCompatibility",
        "MigrationDiagnostic",
        "MigrationBlocker",
        "MigrationPlan",
        "GraphMigrationPlan",
        "GraphMetadataChange",
        "GraphSemanticMigrationAdapter",
        "GraphMigrationCapsule",
        "ProgramGraphMigrationReceipt",
        "ProgramGraphMigrationTarget",
        "program_synthesis_source_identity",
        "ProgramSynthesisProposal",
        "ProgramSynthesisReservation",
        "ProgramSynthesisSemanticDecision",
        "ProgramSynthesisValidationReceipt",
        "ProgramSynthesisReceipt",
        "ProgramSynthesisResult",
        "ProgramChildSynthesisGrant",
        "ProgramChildSynthesisParent",
        "ProgramChildSynthesisAuthorization",
        "authorize_program_child_synthesis",
        "ProgramChildSynthesisResult",
        "ProgramChildSynthesisState",
        "ProgramChildSynthesisRecord",
        "ProgramSynthesisGateway",
        "ProgramHandle",
        "ProgramNotice",
        "ProgramActivation",
        "ProgramActivationResult",
        "LocalProgramHost",
        "javascript_authoring_capability_manifest",
    ])

# Streaming helpers — pure-Python, no C++ side. Re-exported here so a
# `from neograph_engine import message_stream` import works alongside
# the more explicit `from neograph_engine.streaming import message_stream`.
from .streaming import message_stream  # noqa: E402
__all__.append("message_stream")


# StateView — flat dot-access wrapper around engine.get_state(). Pydantic
# v2 backed; the base class allows arbitrary channel names so it works
# without a user-declared model. Subclass for typed access. (Added in
# v0.3.2.)
from .state_view import StateView  # noqa: E402
__all__.append("StateView")

# Protocol hosting bridge. A2A and ACP transports remain owned by their
# official Python SDKs; this adapter preserves NeoGraph session resume,
# cancellation and graph-interrupt semantics inside those SDK callbacks.
from .protocol import (  # noqa: E402
    ProtocolHostAdapter,
    ProtocolInterrupt,
    ProtocolInterrupted,
    ProtocolStreamEvent,
    last_message_text,
    message_input,
    read_interrupt,
)
__all__.extend([
    "ProtocolHostAdapter",
    "ProtocolInterrupt",
    "ProtocolInterrupted",
    "ProtocolStreamEvent",
    "last_message_text",
    "message_input",
    "read_interrupt",
])


def _engine_get_state_view(self, thread_id, model=None):
    """Flat dot-access wrapper around ``self.get_state(thread_id)``.

    Args:
        thread_id: Thread / session id whose state to read.
        model:     Optional ``StateView`` subclass with declared fields
                   for typed access. Defaults to the base ``StateView``,
                   which allows any channel name via Pydantic
                   ``extra="allow"``.

    Returns:
        ``StateView`` instance (or the user's ``model``), or ``None`` if
        no checkpoint exists for ``thread_id``.

    Example:
        >>> view = engine.get_state_view("t1")
        >>> view.messages          # → list, no nested ['channels']['x']['value']
        >>> view.raw['global_version']  # the unflattened dict for metadata
        >>>
        >>> class ChatState(ng.StateView):
        ...     messages: list[dict] = []
        >>> typed = engine.get_state_view("t1", model=ChatState)
        >>> typed.messages         # → list[dict], pydantic-validated
    """
    state = self.get_state(thread_id)
    if state is None:
        return None
    cls = model if model is not None else StateView
    return cls.from_state(state)


# Pybind classes accept attribute assignment on the *class* object even
# when they're not built with py::dynamic_attr — adding a method is just
# setting a callable on the type. Instance-level dynamic attrs would be
# rejected, but we're not doing that here. This way the natural shape
# `engine.get_state_view(...)` works out of the box without a free
# function or a wrapper subclass.
GraphEngine.get_state_view = _engine_get_state_view  # type: ignore[attr-defined]

# Installs `from_dict` on ProviderControls and the SDK types of its family nests.
from . import provider_controls  # noqa: E402,F401
# Installs `from_dict` on the requests of Provider.prepare_endpoint and complete_endpoint.
from . import provider_endpoints  # noqa: E402,F401
