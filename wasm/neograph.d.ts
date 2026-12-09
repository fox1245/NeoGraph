// Types of wasm/neograph.mjs, the JavaScript API of the NeoGraph WebAssembly module.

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
  id?: string;
  apiKey?: string;
  model: string;
  instructions?: string;
  maxOutputTokens?: number;
  temperature?: number;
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
  onEvent?: (event: GraphEvent) => void;
  signal?: AbortSignal;
  timeoutMs?: number;
}

export interface GraphResult {
  status: string;
  text: string;
  output: any;
  trace: unknown;
  usage: unknown;
}

export interface Graph {
  run(input?: object, options?: GraphRunOptions): Promise<GraphResult>;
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

export interface ProgramInterrupt {
  /** The graph node that raised the interrupt. */
  node: string;
  /** What the node asks. */
  value: unknown;
  kind?: 'input' | 'effect';
  /** Names the pending question. `ProgramRun.resume` and `fork` answer it. */
  pendingId?: string;
}

export interface ProgramFailure {
  code: string;
  message: string;
  node: string;
  attempts: number;
  witness: unknown;
}

export type ProgramStatus = 'completed' | 'failed' | 'cancelled' | 'interrupted' | (string & {});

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

export interface ProgramRun {
  /** The run's identity. A resumed run keeps it; a fork has its own. */
  readonly id: string;
  readonly versionId: string;
  /** Resolves when the run ends or waits for an answer. A failed or cancelled run resolves with that status. */
  readonly result: Promise<ProgramResult>;
  /** Answers the interrupt the run waits at and continues it. */
  resume(value?: unknown, options?: ProgramRunOptions): ProgramRun;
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
}

export interface Programs {
  /** Compiles and admits a Program. Rejects with a NeoGraphError of type "compile" or "admission". */
  admit(source: ProgramSource): Promise<ProgramVersion>;
  /** Starts a run. Returns at once; throws when `version` is missing, and rejects `result` when it names no version. */
  start(version: string | { id: string }, options?: StartOptions): ProgramRun;
  /** Starts a run and resolves with its result. */
  run(version: string | { id: string }, options?: StartOptions): Promise<ProgramResult>;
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
  compile(graph: object | string, provider: ProviderConfig): Graph;
  run(options: { graph: object | string; provider: ProviderConfig; input?: object } & GraphRunOptions): Promise<GraphResult>;
}

export function load(options?: LoadOptions): Promise<NeoGraph>;
