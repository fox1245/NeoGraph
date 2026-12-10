// Types of wasm/neograph.mjs, the JavaScript API of the NeoGraph WebAssembly module.

export interface PolicyBundleInput {
  families?: object | string;
  resources?: object | string;
  catalogue?: object | string;
}

export interface BuiltinPolicyBundle {
  families: object;
  resources: object;
  catalogue: object;
  sha256: string;
}

export interface BuildCapabilities {
  sqlite: boolean;
  programs: boolean;
  jsStores: boolean;
}

/** A provider the module calls through the host's `fetch`. `baseUrl` and `path`, or a `descriptor`, name the endpoint. */
export interface ProviderConfig {
  baseUrl?: string;
  path?: string;
  /** Wire protocol family; `openai.chat` unless given. */
  family?: string;
  /** The SDK descriptor itself, in place of `baseUrl`, `path` and `family`. */
  descriptor?: object;
  paths?: { buffered: string; streaming: string };
  /**
   * The model catalogue (`{ version: 1, models: [...] }`, the SDK's format), laid over the embedded one. A run of a Program
   * calls a model only when the catalogue gives its input and output limits.
   */
  catalogue?: object;
  /** Custom SDK policy bundle (`{ families?, resources?, catalogue? }`) overriding the built-in SchemaProvider policy. */
  policyBundle?: PolicyBundleInput;
  /** Optional expected lowercase hex SHA-256 of canonical `{ families, resources, catalogue }`. */
  policyBundleSha256?: string;
  id?: string;
  apiKey?: string;
  model: string;
  instructions?: string;
  maxOutputTokens?: number;
  temperature?: number;
}

/** Raised inside a JS custom node or JS async tool to trigger a checkpointed HITL interrupt. */
export declare class GraphInterrupt extends Error {
  constructor(value: unknown, reason?: string);
  reason: string;
  value: unknown;
}

export interface NeoGraphErrorDetail {
  type?: string;
  message?: string;
  kind?: string;
  reason?: string;
  http_status?: number;
  code?: string;
  diagnostics?: ProgramDiagnostic[];
  witness?: unknown;
  invocationId?: string;
  state?: string;
  node?: string;
}

/**
 * A failed run, an invalid graph or provider, or a refused Program call. `type` is "provider", "cancelled" (also a resume
 * or a fork that was cancelled before it was sent), "error", "compile" or "admission" (a refused Program source: see
 * `diagnostics`), "program" (a runtime refusal, see `code`) or "refused" (a call that the host loop cannot wait for).
 */
export class NeoGraphError extends Error {
  constructor(detail: NeoGraphErrorDetail);
  type: string;
  kind?: string;
  reason?: string;
  httpStatus?: number;
  code?: string;
  diagnostics?: ProgramDiagnostic[];
  witness?: unknown;
  invocationId?: string;
  state?: string;
  node?: string;
}

export interface ProgramDiagnostic {
  code: string;
  message: string;
  /** JSON pointer into the source document the diagnostic is about. */
  pointer: string;
  witness: unknown;
}

export interface GraphEvent {
  type: string;
  node: string;
  data: unknown;
}

export interface GraphRunOptions {
  threadId?: string;
  resumeIfExists?: boolean;
  onEvent?: (event: GraphEvent) => void;
  signal?: AbortSignal;
  timeoutMs?: number;
}

export interface GraphResumeOptions extends GraphRunOptions {
  threadId: string;
  value?: unknown;
  checkpointId?: string;
  interruptId?: string;
}

export interface GraphForkOptions {
  checkpointId?: string;
}

export interface GraphForkResult {
  threadId: string;
  checkpointId: string;
  sourceThreadId: string;
  sourceCheckpointId: string;
}

export interface GraphCheckpointSummary {
  checkpointId: string;
  parentId: string;
  threadId: string;
  step: number;
  phase: string;
  currentNode: string;
  nextNodes: string[];
  values: any;
  metadata: any;
  timestamp: number;
}

export interface GraphPendingInterrupt {
  id: string;
  node: string;
  value: unknown;
}

export interface GraphResult {
  status: string;
  threadId: string;
  checkpointId?: string;
  text: string;
  output: any;
  trace: unknown;
  usage: unknown;
  interrupt?: { node: string; value: unknown };
  interruptId?: string;
  pendingInterrupts?: GraphPendingInterrupt[];
}

export interface JsNodeInput {
  state: any;
  config: any;
  ctx: {
    threadId: string;
    step: number;
    resumeValue?: unknown;
  };
  nodeName: string;
  nodeType: string;
}

export type JsNodeFn = (input: JsNodeInput) => unknown | Promise<unknown>;

export interface JsNodeSpec {
  run: JsNodeFn;
  configSchema?: object;
  declaredEffects?: Record<string, unknown>;
  version?: string;
  digest?: string;
}

export interface JsToolSpec {
  name: string;
  description?: string;
  parameters?: object;
  strict?: boolean;
  version?: string;
  digest?: string;
  execute: (args: any, context: any) => unknown | Promise<unknown>;
}

export type JsToolGateDecision =
  | boolean
  | { decision: 'allow'; rewrittenArguments?: unknown; args?: unknown }
  | { decision: 'deny'; reason?: string }
  | { decision: 'interrupt'; reason?: string; payload?: unknown; value?: unknown };

export type JsToolGate = (call: { id: string; name: string; arguments: string; parsedArguments: unknown }, context: any) =>
  JsToolGateDecision | Promise<JsToolGateDecision>;

export interface JsHookSpec {
  id?: string;
  target?: string;
  phase: string;
  priority?: number;
  blocking?: boolean;
  failureMode?: 'fail_closed' | 'continue';
  effect?: 'read_only' | 'external_read' | 'workspace_write' | 'external_write';
  timeoutMs?: number;
  run: (event: any) => void | Promise<void>;
}

export interface GraphCompileOptions {
  provider?: ProviderConfig | null;
  checkpoints?: 'memory' | boolean | SqliteStores | { checkpoints: object } | object;
  nodes?: Record<string, JsNodeFn | JsNodeSpec>;
  tools?: JsToolSpec[] | Record<string, JsToolSpec['execute'] | Omit<JsToolSpec, 'name'>>;
  reducers?: Record<string, (current: any, incoming: any) => any>;
  conditions?: Record<string, (state: any) => string>;
  toolGate?: JsToolGate;
  hooks?: JsHookSpec[];
}

export interface Graph {
  run(input?: object, options?: GraphRunOptions): Promise<GraphResult>;
  resume(threadId: string, value?: unknown, options?: Omit<GraphResumeOptions, 'threadId' | 'value'>): Promise<GraphResult>;
  resume(options: GraphResumeOptions): Promise<GraphResult>;
  getState(threadId: string): Promise<GraphCheckpointSummary | null>;
  getStateHistory(threadId: string, limit?: number): Promise<GraphCheckpointSummary[]>;
  fork(sourceThreadId: string, newThreadId: string, options?: GraphForkOptions): Promise<GraphForkResult>;
  release(): void;
}

// ---- Programs ----

/** A source for `Programs.admit`: the text of a JavaScript control source, or an object naming it. */
export type ProgramSource =
  | string
  /**
   * `budget`: the exact budget runs of this version are granted. `budgetBounds`: the range a grant may take (a replacement
   * carries the remaining budget, below the first grant). Members left out keep the host's default budget (maximum) or
   * nothing (minimum).
   */
  | { javascript: string; name?: string; budget?: RunBudget; budgetBounds?: { minimum?: RunBudget; maximum?: RunBudget } }
  | { document: object; name?: string };

/** An admitted version of a Program. Pass it, or its `id`, to `Programs.start`. */
export interface ProgramVersion {
  id: string;
  bundleId: string;
  name: string;
}

/**
 * What a run may spend. Every member is optional where a budget is given; one that is left out keeps the default of the
 * Programs object.
 */
export interface RunBudget {
  /** Wall time in milliseconds. */
  wallTimeMs?: number;
  modelTokens?: number;
  monetaryMicrounits?: number;
  maxConcurrency?: number;
  maxProgramOperations?: number;
  maxCoreSteps?: number;
  maxDynamicCompiles?: number;
  maxChildDepth?: number;
  maxTotalChildren?: number;
}

export interface ProgramUsage {
  wallTimeMs: number;
  modelTokens: number;
  programOperations: number;
  coreSteps: number;
}

export type EffectReconciliationResolution = 'completed' | 'failed' | 'unknown' | 'none';

export interface ProgramPendingEffectMetadata {
  callId: string;
  operationId: string;
  effectId: string;
  effectMode: 'brokered' | 'direct';
  idempotency: string;
  coreNode: string;
  coreInterruptId: string;
  state: string;
  reconciliation: string;
  reconciledResult: unknown;
}

export interface ProgramInterrupt {
  /** The graph node that raised the interrupt. */
  node: string;
  /** What the node asks. */
  value: unknown;
  kind?: 'input' | 'effect';
  /** Names the pending question. `ProgramRun.resume`, `fork`, or `reconcile` answers it. */
  pendingId?: string;
  /** Durable effect reconciliation metadata when `kind === 'effect'`. */
  pendingEffect?: ProgramPendingEffectMetadata;
}

export interface ProgramFailure {
  code: string;
  message: string;
  node: string;
  attempts: number;
  witness: unknown;
}

export type ProgramStatus =
  | 'completed'
  | 'failed'
  | 'cancelled'
  | 'interrupted'
  | 'ambiguous_effect'
  | 'budget_exhausted'
  | 'timed_out'
  | 'checkpoint_incompatible'
  | (string & {});

/** How a run ended or where it waits. */
export interface ProgramResult {
  runId: string;
  versionId: string;
  status: ProgramStatus;
  output: any;
  trace: unknown;
  usage: ProgramUsage;
  remainingBudget: Required<RunBudget>;
  /** Present when the run waits at an interrupt. */
  checkpointId?: string;
  interrupt?: ProgramInterrupt;
  failure?: ProgramFailure;
}

/** What `Programs.result` finds for a run that has no end result yet. */
export interface ProgramRunning {
  runId: string;
  status: 'running';
}

/** An event of a run, as the runtime journals it. */
export interface ProgramEvent {
  [member: string]: any;
}

export interface ProgramRunOptions {
  /** Called with each event of the run, in order. If it throws, the run is cancelled and its result rejects with the error. */
  onEvent?: (event: ProgramEvent) => void;
  /** Cancels the call while it is pending: when it aborts, or if it was aborted already, the call is cancelled or not made. Once the call has settled (a run that paused, say) it has no effect: use `cancel()`. */
  signal?: AbortSignal;
}

export interface StartOptions extends ProgramRunOptions {
  input?: object;
  budget?: RunBudget;
  /** The run's id. Generated when left out. */
  runId?: string;
}

export interface ForkOptions extends ProgramRunOptions {
  input?: object;
  /** Overrides what the fork takes of the paused run's remaining budget; it must leave the paused run some wall time and Core steps. */
  budget?: RunBudget;
  /** The id of the fork. Generated when left out. A fork made again under the same id is that fork, with the amounts it was first given. */
  runId?: string;
}

export interface ProgramHandoff {
  runId: string;
  journalHead: string;
  coordinateId: string;
  entryId: string;
  value: any;
}

export interface ReplaceOptions extends ProgramRunOptions {
  input?: object;
  budget?: RunBudget;
  runId?: string;
  journalHead?: string;
  coordinateId?: string;
  entryId?: string;
  traceId?: string;
}

export interface MigrateGraphOptions extends ProgramRunOptions {
  runId?: string;
  semanticAdapter?: boolean;
}

/** What the host allows a synthesized child: never made from the child's request. */
export interface ChildSynthesisGrant {
  /** sha256 identities of the host's reviewed template, semantic validator and semantic contract. */
  templateIdentity: string;
  validatorIdentity: string;
  contractIdentity: string;
  allowedCapabilities?: string[];
  allowedEffects?: string[];
  /** The most the child may be granted. */
  childBudget: RunBudget;
}

/** The host's semantic decision on the proposal; accepted only when it names the grant's validator and contract. */
export interface SynthesisSemanticDecision {
  validatorIdentity: string;
  contractIdentity: string;
  accepted: boolean;
  evidence?: object;
}

/**
 * The host's semantic validator for a compiled child Program bundle (`programs.registerSynthesisValidator(validate)`).
 * Receives the canonical JSON of the proposal, the compiled bundle, and the compile reservation, and returns (or resolves
 * to) `{ validatorIdentity, contractIdentity, accepted, evidence? }`.
 */
export type SynthesisValidator = (
  proposal: Record<string, unknown>,
  bundle: Record<string, unknown>,
  reservation: Record<string, unknown>,
) => SynthesisSemanticDecision | Promise<SynthesisSemanticDecision>;

/**
 * The child's request (budget, capabilities, effects) and the host's authority (grant, and either semanticDecision in
 * the call or a validator registered on the Programs instance with `registerSynthesisValidator`).
 */
export interface SynthesizeChildAuthority {
  budget: RunBudget;
  capabilities?: string[];
  effects?: string[];
  grant: ChildSynthesisGrant;
  semanticDecision?: SynthesisSemanticDecision;
}

export interface SynthesizeChildOptions extends SynthesizeChildAuthority {
  binding?: string;
  bindingName?: string;
  source?: ProgramSource;
  javascript?: string;
  document?: object;
}

export interface SynthesizedChild {
  id: string;
  binding: string;
  state: string;
  versionId: string;
  bundleId: string;
  proposalId: string;
  grantId: string;
}

export interface ProgramReconcileOptions extends ProgramRunOptions {
  result?: unknown;
  traceId?: string;
}

export interface ProgramsReconcileOptions extends ProgramReconcileOptions {
  pendingId: string;
  resolution: EffectReconciliationResolution;
  versionId?: string;
}

export interface GrantToolOptions {
  version: string | { id: string };
  run: string | { id: string };
  operationId?: string;
  attempt?: number;
  grantId?: string;
  bindingFingerprint?: string;
}

export interface GrantToolResult {
  admission: 'admitted' | 'already_present' | 'conflict' | string;
  grantId: string;
  bindingFingerprint: string;
}

export interface RevokeToolGrantOptions {
  version: string | { id: string };
  run: string | { id: string };
  operationId?: string;
  attempt?: number;
  bindingFingerprint?: string;
}

export interface ProgramRun {
  /** The run's identity. A resumed run keeps it; a fork has its own. */
  readonly id: string;
  readonly versionId: string;
  /** Resolves when the run ends or waits for an answer. A failed or cancelled run resolves with that status. */
  readonly result: Promise<ProgramResult>;
  /** Answers the interrupt the run waits at and continues it. */
  resume(value?: unknown, options?: ProgramRunOptions): ProgramRun;
  /** Reconciles an interrupted pending effect (`interrupt.kind === 'effect'`) and continues the run. */
  reconcile(resolution: EffectReconciliationResolution, options?: ProgramReconcileOptions): ProgramRun;
  /**
   * Forks the run at the checkpoint it waits at, answering the interrupt in the fork. The paused run stays resumable. The forks
   * of one pause may be made together; each takes half of what the paused run has left after the forks before it.
   */
  fork(value?: unknown, options?: ForkOptions): ProgramRun;
  /** Waits for the run to reach a held `ng.checkpoint(value)` handoff. */
  handoff(): Promise<ProgramHandoff>;
  /** Releases a held checkpoint handoff so the run continues past `ng.checkpoint(...)`. */
  releaseHandoff(): Promise<boolean>;
  /** Replaces the run at its held checkpoint handoff with another admitted `version`. */
  replace(version: string | { id: string }, options?: ReplaceOptions): ProgramRun;
  /** Migrates a live root Core graph run at a safe point to another compatible admitted `version`. */
  migrateGraph(version: string | { id: string }, options?: MigrateGraphOptions): ProgramRun;
  /** Compiles, admits, and binds a synthesized child Program under `binding` at a held parent checkpoint handoff. */
  synthesizeChild(
    bindingOrOptions: string | SynthesizeChildOptions,
    source?: ProgramSource,
    options?: SynthesizeChildAuthority,
  ): Promise<SynthesizedChild>;
  /**
   * Resolves with whether this call cancelled the run (false when it had already ended). A resume or a fork that has not
   * been sent yet, because it waits for the run it continues, is withdrawn instead: its `result` rejects with a
   * "cancelled" NeoGraphError.
   */
  cancel(): Promise<boolean>;
}

/** Binary transition store adapter contract (`contractVersion: 3`). */
export interface BinaryProgramTransitionStore {
  contractVersion: 3;
  hasLegacyData?: boolean;
  readHeaderAndProfiles(): Uint8Array | Promise<Uint8Array>;
  fetchLayout(request: Uint8Array): Uint8Array | Promise<Uint8Array>;
  fetchSegments(request: Uint8Array): Uint8Array | Promise<Uint8Array>;
  commitBatch?(request: Uint8Array): Uint8Array | Promise<Uint8Array>;
  loadDictionary?(request: Uint8Array): Uint8Array | Promise<Uint8Array>;
  [method: string]: unknown;
}

/**
 * The stores of the host. Each member is optional; one that is left out is the module's own in-memory store. Every method
 * may return its value or a Promise of it. See wasm/README.md for the methods and the shape of their values.
 */
export interface ProgramStores {
  transitions?: BinaryProgramTransitionStore | object;
  programs?: object;
  grants?: object;
  fragments?: object;
  modules?: object;
  checkpoints?: object;
}

/** The in-memory stores of the module, as stores of the host: `programs({ stores })` takes them. Methods return values. */
export interface MemoryStores extends ProgramStores {
  /** Drops the set. Do that when the runs on it have ended: a call on a dropped set fails. */
  release(): void;
  close(): void;
}

export type SqliteJournalMode = 'rollback' | 'wal';

export interface BinaryMemoryStoresOptions {
  hasLegacyData?: boolean;
  legacyTransitions?: object;
  dictionaries?: Map<number, Uint8Array> | Record<string, Uint8Array>;
  async?: boolean;
}

export interface SqliteStoresOptions {
  /** Absolute host directory path to mount via NODEFS (Node.js only). */
  directory?: string;
  /** Database file name inside `directory` (defaults to the configured filename). */
  filename?: string;
  /** Open an in-memory SQLite database instead of a host directory. */
  memory?: boolean;
  /** SQLite journal mode ('rollback' by default on WebAssembly, or 'wal'). */
  journalMode?: SqliteJournalMode;
}

export interface SqliteStores extends ProgramStores {
  readonly transitions: object;
  readonly programs: object;
  readonly grants: object;
  readonly fragments: object;
  readonly modules: object;
  readonly sqliteSet: number;
  readonly dbPath: string;
  readonly journalMode: SqliteJournalMode;
  release(): void;
  close(): void;
  /** Resolves once SQLite handles close and any NODEFS mount / path reservation has finished releasing. */
  whenClosed(): Promise<void>;
}

export interface PGliteQueryResult {
  rows: Record<string, unknown>[];
}

/** Initialized `@electric-sql/pglite` instance or compatible PostgreSQL client with `query()` and `exec()`. */
export interface PGliteLike {
  readonly waitReady?: Promise<unknown>;
  query(sql: string, params?: unknown[]): Promise<PGliteQueryResult>;
  exec(sql: string): Promise<unknown>;
}

export interface PGliteStoresOptions {
  /** Reserved for future PGlite adapter configuration. */
  readonly [option: string]: unknown;
}

export interface PGliteStores extends ProgramStores {
  readonly transitions: object;
  readonly programs: object;
  readonly grants: object;
  readonly fragments: object;
  readonly modules: object;
  readonly checkpoints: object;
  readonly db: PGliteLike;
  initSchema(): Promise<void>;
  release(): Promise<void>;
  close(): Promise<void>;
  whenClosed(): Promise<void>;
}

/**
 * The limits of the QuickJS runtime that runs a Program's control source. A member that is left out keeps its default; a
 * value that is not a whole number within its bounds, and a member that does not exist, is refused with a NeoGraphError
 * that states the bounds.
 */
export interface JavaScriptOptions {
  /**
   * The stack, in bytes, that `define()` and `main()` may use. The module counts its own stack in linear memory, and a
   * source that uses more fails with the diagnostic `P_JS_RESOURCE_LIMIT`, whose `witness.max_stack_bytes` is this value.
   * The default is 49152 (48 KiB). The smallest value is 16384 and the largest is what the module's own stack holds, which
   * the error of a larger value states. That is more than the host's call stack carries, and the module accepts it all
   * the same: the host's stack is used up 1.5 to 7 times as fast, depending on what recurses, and a source that overflows
   * it ends in a trap that the module cannot recover from, which loses the instance. On Node's default stack (about
   * 984 KiB) `JSON.stringify` of deeply nested data overflows it at 160 KiB, so keep this within an eighth of the host's
   * call stack (about 123 KiB there). README.md has the measurements.
   */
  stackBytes?: number;
  /** How long `define()` may run when a source is admitted, in milliseconds, from 1 to 3600000. The default is 5000. */
  defineTimeMs?: number;
}

export interface ProgramsConfig {
  provider: ProviderConfig;
  /** The owner scope of the Programs and runs. */
  owner?: string;
  stores?: ProgramStores | SqliteStores | SqliteStoresOptions | string;
  /** The most any admitted Program may be given. */
  limits?: RunBudget;
  /** The budget of a run that gives none. */
  budget?: RunBudget;
  /** Host ceiling on `maxChildDepth` across compilation, admission and execution (8 by default; whole number from 1 to 4294967294). */
  maxSupportedChildDepth?: number;
  /** The limits of the control source's runtime. */
  javascript?: JavaScriptOptions;
  /** Transition store bridge contract version (2 by default; 3 enables Format v3 read routing). */
  contractVersion?: 2 | 3;
  /** SchemaProvider endpoint node types to admit (e.g. `'embed'`). */
  endpointNodes?: Array<string | { type: string; version?: string; digest?: string }>;
  /** Enable/disable built-in provider call pricing broker (`false` requires durable file-backed sqliteStores). */
  priceProviderCalls?: boolean;
  /** Custom JS node types admitted in Programs compiled under this host. */
  nodes?: Record<string, JsNodeFn | JsNodeSpec>;
  /** Custom JS async tools admitted in Programs compiled under this host. */
  tools?: JsToolSpec[] | Record<string, JsToolSpec['execute'] | Omit<JsToolSpec, 'name'>>;
  /** Custom sync JS reducers admitted in Programs compiled under this host. */
  reducers?: Record<string, (current: any, incoming: any) => any>;
  /** Custom sync JS conditions admitted in Programs compiled under this host. */
  conditions?: Record<string, (state: any) => string>;
  /** Optional async JS toolGate governing Core tool dispatch in admitted runs. */
  toolGate?: JsToolGate;
  /** Optional lifecycle hooks attached to `ProgramRuntime`. */
  hooks?: JsHookSpec[];
}

export interface Programs {
  /** Compiles and admits a Program. Rejects with a NeoGraphError of type "compile" or "admission". */
  admit(source: ProgramSource): Promise<ProgramVersion>;
  /** Starts a run. Returns at once; throws when `version` is missing, and rejects `result` when it names no version. */
  start(version: string | { id: string }, options?: StartOptions): ProgramRun;
  /** Starts a run and resolves with its result. */
  run(version: string | { id: string }, options?: StartOptions): Promise<ProgramResult>;
  /** Reconciles an interrupted run's pending effect directly by run handle/id and `pendingId`. */
  reconcile(run: string | { id: string; versionId?: string }, options: ProgramsReconcileOptions): ProgramRun;
  /** Admits a durable Core tool grant for a Program run before dispatching granted tools. */
  grantTool(options: GrantToolOptions): Promise<GrantToolResult>;
  /** Permanently revokes an admitted Core tool grant. */
  revokeToolGrant(options: RevokeToolGrantOptions): Promise<{ revoked: boolean }>;
  /** Waits for `run` (or the next run with a held checkpoint when omitted) to reach a held `ng.checkpoint(value)` handoff. */
  handoff(run?: string | { id: string }): Promise<ProgramHandoff>;
  /** Releases a held checkpoint handoff on `run` so that execution continues. */
  releaseHandoff(run: string | { id: string }): Promise<boolean>;
  /** Replaces `run` at its held checkpoint handoff with another admitted `version`. */
  replace(run: string | { id: string }, version: string | { id: string }, options?: ReplaceOptions): ProgramRun;
  /** Migrates a live root Core graph `run` at a safe point to another compatible admitted `version`. */
  migrateGraph(run: string | { id: string }, version: string | { id: string }, options?: MigrateGraphOptions): ProgramRun;
  /** Compiles, admits, and binds a synthesized child Program for `run` while held at a checkpoint handoff. */
  synthesizeChild(
    run: string | { id: string },
    bindingOrOptions: string | SynthesizeChildOptions,
    source?: ProgramSource,
    options?: SynthesizeChildAuthority,
  ): Promise<SynthesizedChild>;
  /**
   * Registers the host's semantic validator for compiled child Program bundles when `synthesizeChild` is called without
   * a per-call `semanticDecision`.
   */
  registerSynthesisValidator(validate: SynthesisValidator): void;
  /** What the stores hold of a run: its latest result, `{ runId, status: 'running' }` while it has none, or null. */
  result(runId: string): Promise<ProgramResult | ProgramRunning | null>;
  /** Cancels the runs that are executing and frees the object. A run that waits at an interrupt stays as it is. */
  release(): void;
}

export interface LoadOptions {
  wasmModule?: WebAssembly.Module;
  wasmBinary?: ArrayBuffer | Uint8Array;
  locateFile?: (name: string, dir: string) => string;
}

export interface NeoGraph {
  /** Compile-time module feature flags (`{ sqlite, programs, jsStores }`). */
  capabilities(): BuildCapabilities;
  /** Returns a copy of the built-in SchemaProvider policy bundle and its canonical SHA-256 digest. */
  builtinPolicyBundle(): BuiltinPolicyBundle;
  /** Computes the canonical lowercase hex SHA-256 digest of `{ families?, resources?, catalogue? }`. */
  hashPolicyBundle(bundle: PolicyBundleInput): string;
  /** Programs over a provider and a set of stores. Throws when the module was built without Program support. */
  programs(config: ProgramsConfig): Programs;
  /** The reference store: the module's in-memory stores through the contract of `programs({ stores })`. */
  memoryStores(): MemoryStores;
  /** Reference binary transition store paired with in-memory catalog, grant, fragment, module and checkpoint stores. */
  binaryMemoryStores(options?: BinaryMemoryStoresOptions): MemoryStores;
  /** SQLite-backed stores (`checkpoints`, `transitions`, `programs`, `grants` in SQLite; `fragments` and `modules` in memory). */
  sqliteStores(options: SqliteStoresOptions | string): SqliteStores;
  /** Optional PostgreSQL-backed stores over an initialized PGlite instance (works with SQLITE=ON and slim builds). */
  pgliteStores(db: PGliteLike, options?: PGliteStoresOptions): Promise<PGliteStores>;
  compile(graph: object | string, provider?: ProviderConfig | GraphCompileOptions | null, options?: GraphCompileOptions): Graph;
  run(options: { graph: object | string; provider?: ProviderConfig | null; input?: object } & GraphCompileOptions & GraphRunOptions): Promise<GraphResult>;
}

export function load(options?: LoadOptions): Promise<NeoGraph>;
