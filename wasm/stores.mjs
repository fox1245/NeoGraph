// The JavaScript half of the Program stores of a JavaScript host (wasm/js_stores.h, wasm/README.md).
//
//   import { installStoreBridge, registerStores, releaseStores, memoryStores } from './stores.mjs';
//   installStoreBridge(module);                          // once per module instance
//   const handle = registerStores(module, { transitions, programs });   // the host's stores; pass the handle to the module
//   releaseStores(module, handle);
//
// `memoryStores(module)` is the reference store: objects that implement the contract by calling the in-memory C++
// stores in the module. They return values, not Promises. A host can wrap them (delegate every call, write down the
// arguments of the calls that change something, replay them when it starts) to get a durable store without writing
// the stores' rules again.

const MEMBERS = ['transitions', 'programs', 'grants', 'fragments', 'modules'];
const ALL_MEMBERS = [...MEMBERS, 'checkpoints'];

// The C++ exception classes that an Error can name in `kind`. Anything else is a std::runtime_error.
const KINDS = new Set(['invalid_argument', 'out_of_range', 'domain_error', 'length_error', 'logic_error', 'runtime_error']);

function invalidArgument(message) {
  const err = new Error(message);
  err.kind = 'invalid_argument';
  return err;
}

const MAX_UINT64 = 18446744073709551615n;

export function normalizeFence(value) {
  if (typeof value === 'bigint') {
    if (value < 1n || value > MAX_UINT64) {
      throw invalidArgument('CheckpointWriteFence requires 1 <= fence <= 2^64 - 1');
    }
    return value;
  }
  if (typeof value === 'number') {
    if (!Number.isSafeInteger(value) || value < 1) {
      throw invalidArgument('CheckpointWriteFence requires a safe integer fence >= 1 or BigInt');
    }
    return BigInt(value);
  }
  if (typeof value === 'string') {
    if (value.length === 0) throw invalidArgument('CheckpointWriteFence requires a non-empty fence string');
    for (let i = 0; i < value.length; i += 1) {
      const code = value.charCodeAt(i);
      if (code < 48 || code > 57) throw invalidArgument('CheckpointWriteFence requires a decimal integer fence');
    }
    const parsed = BigInt(value);
    if (parsed < 1n || parsed > MAX_UINT64) {
      throw invalidArgument('CheckpointWriteFence requires 1 <= fence <= 2^64 - 1');
    }
    return parsed;
  }
  throw invalidArgument('CheckpointWriteFence requires a BigInt, safe integer, or decimal string fence');
}

const WRITE_FENCE_ERROR_CODE = 'G_CHECKPOINT_WRITE_FENCE';

export function makeFenceRefusedError(ownerScope, runId, writerFence, storedFence) {
  const wf = writerFence.toString();
  const sf = storedFence.toString();
  const err = new Error(
    `Checkpoint write refused for run '${runId}' in scope '${ownerScope}': writer_fence=${wf} < stored_fence=${sf}`);
  err.code = WRITE_FENCE_ERROR_CODE;
  err.kind = WRITE_FENCE_ERROR_CODE;
  err.ownerScope = ownerScope;
  err.runId = runId;
  err.storedFence = sf;
  err.writerFence = wf;
  return err;
}

export class MemoryCheckpointStore {
  #fences = new Map();
  #threads = new Map();
  #byId = new Map();
  #pendingWrites = new Map();
  #budgetEffects = new Map();

  constructor() {
    Object.defineProperty(this, 'supportsWriteFence', { value: true, enumerable: false });
    const methods = [
      'raiseFence', 'loadFence', 'save', 'loadLatest', 'loadById', 'list',
      'deleteThread', 'putWrites', 'getWrites', 'clearWrites',
      'saveWithManagedBudgetEffect', 'seedForkCheckpoint',
    ];
    for (const name of methods) {
      this[name] = this[name].bind(this);
    }
  }

  get supportsWriteFence() {
    return true;
  }

  #checkAndUpsertFence(fence) {
    if (fence === null || typeof fence !== 'object') {
      throw invalidArgument('CheckpointWriteFence must be an object');
    }
    const ownerScope = fence.ownerScope ?? fence.owner_scope ?? '';
    const runId = fence.runId ?? fence.run_id ?? '';
    const rawFence = fence.fence;
    if (typeof ownerScope !== 'string' || typeof runId !== 'string') {
      throw invalidArgument('CheckpointWriteFence requires string owner_scope and run_id');
    }
    const hasFenceValue =
      rawFence !== undefined && rawFence !== null &&
      rawFence !== 0 && rawFence !== 0n && rawFence !== '0' && rawFence !== '';
    if (!hasFenceValue && runId.length === 0 && ownerScope.length === 0) {
      return 0n;
    }
    if (runId.length === 0 || !hasFenceValue) {
      throw invalidArgument('CheckpointWriteFence must either be empty or specify both run_id and positive fence');
    }
    const wf = normalizeFence(rawFence);
    const key = `${ownerScope}\0${runId}`;
    const stored = this.#fences.get(key) ?? 0n;
    if (wf < stored) {
      throw makeFenceRefusedError(ownerScope, runId, wf, stored);
    }
    if (wf > stored) {
      this.#fences.set(key, wf);
    }
    return wf;
  }

  raiseFence(ownerScope, runId, newFence) {
    if (typeof ownerScope !== 'string' || typeof runId !== 'string' || runId.length === 0) {
      throw invalidArgument('CheckpointStore.raiseFence requires a non-empty runId');
    }
    const target = normalizeFence(newFence);
    const key = `${ownerScope}\0${runId}`;
    const stored = this.#fences.get(key) ?? 0n;
    if (target > stored) {
      this.#fences.set(key, target);
      return target;
    }
    return stored;
  }

  loadFence(ownerScope, runId) {
    if (typeof ownerScope !== 'string' || typeof runId !== 'string' || runId.length === 0) {
      return 0n;
    }
    return this.#fences.get(`${ownerScope}\0${runId}`) ?? 0n;
  }

  #saveUnchecked(checkpoint) {
    if (!checkpoint || typeof checkpoint !== 'object') {
      throw invalidArgument('Checkpoint must be an object');
    }
    const threadId = checkpoint.thread_id ?? checkpoint.threadId ?? '';
    const id = checkpoint.id ?? '';
    const copy = structuredClone(checkpoint);
    this.#byId.set(id, copy);
    const list = this.#threads.get(threadId) ?? [];
    const existingIdx = list.findIndex((item) => (item.id ?? '') === id);
    if (existingIdx !== -1) list.splice(existingIdx, 1);
    list.unshift(copy);
    this.#threads.set(threadId, list);
  }

  save(checkpoint, fence) {
    if (fence !== undefined && fence !== null) {
      this.#checkAndUpsertFence(fence);
    }
    this.#saveUnchecked(checkpoint);
  }

  loadLatest(threadId) {
    const list = this.#threads.get(threadId);
    if (!list || list.length === 0) return null;
    return structuredClone(list[0]);
  }

  loadById(id) {
    const found = this.#byId.get(id);
    return found ? structuredClone(found) : null;
  }

  list(threadId, limit = 100) {
    if (limit <= 0) return [];
    const list = this.#threads.get(threadId);
    if (!list || list.length === 0) return [];
    return list.slice(0, limit).map((item) => structuredClone(item));
  }

  deleteThread(threadId, fence) {
    if (fence !== undefined && fence !== null) {
      this.#checkAndUpsertFence(fence);
    }
    const list = this.#threads.get(threadId) ?? [];
    for (const cp of list) {
      this.#byId.delete(cp.id ?? '');
    }
    this.#threads.delete(threadId);
    const prefix = `${threadId}\0`;
    for (const key of [...this.#pendingWrites.keys()]) {
      if (key.startsWith(prefix)) this.#pendingWrites.delete(key);
    }
  }

  putWrites(threadId, parentCheckpointId, write, fence) {
    if (fence !== undefined && fence !== null) {
      this.#checkAndUpsertFence(fence);
    }
    const key = `${threadId}\0${parentCheckpointId}`;
    const list = this.#pendingWrites.get(key) ?? [];
    list.push(structuredClone(write));
    this.#pendingWrites.set(key, list);
  }

  getWrites(threadId, parentCheckpointId) {
    const key = `${threadId}\0${parentCheckpointId}`;
    const list = this.#pendingWrites.get(key);
    if (!list || list.length === 0) return [];
    return list.map((item) => structuredClone(item));
  }

  clearWrites(threadId, parentCheckpointId, fence) {
    if (fence !== undefined && fence !== null) {
      this.#checkAndUpsertFence(fence);
    }
    this.#pendingWrites.delete(`${threadId}\0${parentCheckpointId}`);
  }

  saveWithManagedBudgetEffect(checkpoint, effect, fence) {
    if (fence !== undefined && fence !== null) {
      this.#checkAndUpsertFence(fence);
    }
    this.#saveUnchecked(checkpoint);
    if (effect && typeof effect === 'object') {
      const effectId = effect.effect_id ?? effect.effectId ?? checkpoint?.id ?? '';
      this.#budgetEffects.set(effectId, structuredClone(effect));
    }
  }

  seedForkCheckpoint(req, fence) {
    if (fence !== undefined && fence !== null) {
      this.#checkAndUpsertFence(fence);
    }
    const forkCheckpoint = req?.forkCheckpoint ?? req?.fork_checkpoint ?? req?.checkpoint ?? req;
    this.#saveUnchecked(forkCheckpoint);
  }
}

function stateOf(module) {
  const state = module.ngStoreState;
  if (!state) throw new Error('installStoreBridge(module) has not been called');
  return state;
}

// Runs `use` with a NUL-terminated copy of `text` in the module's memory.
function withCString(module, text, use) {
  const size = module.lengthBytesUTF8(text) + 1;
  const pointer = module._ng_store_alloc(size);
  module.stringToUTF8(text, pointer, size);
  try {
    return use(pointer);
  } finally {
    module._ng_store_free(pointer);
  }
}

function isThenable(value) {
  return value !== null && (typeof value === 'object' || typeof value === 'function') && typeof value.then === 'function';
}

// What a failed method says: its message, and the C++ exception class it asks for.
function describeFailure(error) {
  let message;
  try {
    message = error instanceof Error ? error.message : String(error);
  } catch {
    message = 'the store failed';
  }
  try {
    if (error?.code === WRITE_FENCE_ERROR_CODE || error?.kind === WRITE_FENCE_ERROR_CODE) {
      return {
        kind: WRITE_FENCE_ERROR_CODE,
        message: JSON.stringify({
          message,
          owner_scope: String(error.ownerScope ?? error.owner_scope ?? ''),
          run_id: String(error.runId ?? error.run_id ?? ''),
          stored_fence: String(error.storedFence ?? error.stored_fence ?? ''),
          writer_fence: String(error.writerFence ?? error.writer_fence ?? ''),
        }),
      };
    }
  } catch {
    // Fall through to standard failure handling.
  }
  let kind = '';
  try {
    if (typeof error?.kind === 'string' && KINDS.has(error.kind)) kind = error.kind;
  } catch {
    // A getter that throws names no class.
  }
  return { kind, message };
}

// The JSON text of a method's result. An absent value is null.
function encodeResult(value) {
  const normalized = value === undefined ? null : value;
  const text = JSON.stringify(normalized, (_k, v) => (typeof v === 'bigint' ? v.toString() : v));
  if (text === undefined) throw new TypeError('the result is not JSON');
  return text;
}

/**
 * Installs the functions that the module calls into (Module.ngStoreHas, Module.ngStoreCall) and the registry of the
 * stores objects. Call it once per module instance, before the first adapt_js_stores.
 */
export function installStoreBridge(module) {
  if (module.ngStoreState) return;
  const state = { stores: new Map(), last: 0 };
  module.ngStoreState = state;
  module.ngStoreReply = '';
  module.ngStoreBinaryReply = null;

  // 1: the object has the member (or method) but it is the wrong kind of thing; 2: a function; 3: supportsWriteFence === true;
  // 0: absent; -1: the member is not an object; -2: no such handle.
  module.ngStoreHas = (handle, member, method) => {
    try {
      const stores = state.stores.get(handle);
      if (stores === undefined) return -2;
      if (member === 'checkpoints' && !Object.prototype.propertyIsEnumerable.call(stores, 'checkpoints')) {
        return 0;
      }
      const target = stores[member];
      if (target === undefined || target === null) return 0;
      if (typeof target !== 'object') return -1;
      if (method === null) return 1;
      if (method === 'supportsWriteFence') {
        return target.supportsWriteFence === true ? 3 : 0;
      }
      const found = target[method];
      if (found === undefined) return 0;
      return typeof found === 'function' ? 2 : 1;
    } catch {
      return -1;
    }
  };

  // Reads contract metadata from stores[member] (default contractVersion: 2, hasLegacyData: true when absent).
  module.ngStoreMeta = (handle, member) => {
    try {
      const stores = state.stores.get(handle);
      if (stores === undefined) return -2;
      const target = stores[member];
      if (target === undefined || target === null) return 0;
      if (typeof target !== 'object') return -1;
      const hasContract = 'contractVersion' in target && target.contractVersion !== undefined;
      const contractRaw = hasContract ? target.contractVersion : undefined;
      const invalidContract = hasContract && (typeof contractRaw !== 'number' || !Number.isInteger(contractRaw));
      const hasV2Flag = 'hasLegacyData' in target && target.hasLegacyData !== undefined;
      const hasV2Raw = hasV2Flag ? target.hasLegacyData : undefined;
      const invalidHasV2 = hasV2Flag && typeof hasV2Raw !== 'boolean';
      module.ngStoreReply = JSON.stringify({
        hasContractVersion: hasContract,
        invalidContractVersion: invalidContract,
        contractVersion: invalidContract ? 0 : (hasContract ? contractRaw : 2),
        hasHasLegacyData: hasV2Flag,
        invalidHasLegacyData: invalidHasV2,
        hasLegacyData: invalidHasV2 ? true : (hasV2Flag ? hasV2Raw : true),
      });
      return 1;
    } catch {
      return -1;
    }
  };

  const settle = (call, value) => {
    let text;
    try {
      text = encodeResult(value);
    } catch (error) {
      fail(call, error);
      return;
    }
    withCString(module, text, (pointer) => module._ng_store_resolve(call, pointer));
  };
  const fail = (call, error) => {
    const { kind, message } = describeFailure(error);
    withCString(module, message, (messagePointer) =>
      withCString(module, kind, (kindPointer) => module._ng_store_reject(call, messagePointer, kindPointer)));
  };
  const settleBinary = (call, value) => {
    if (!(value instanceof Uint8Array)) {
      fail(call, new TypeError('binary store method must resolve to a Uint8Array'));
      return;
    }
    const len = value.byteLength;
    if (len > 0x7fffffff) {
      fail(call, new RangeError('binary store reply exceeds WASM 32-bit length limit'));
      return;
    }
    let ptr = 0;
    try {
      if (len > 0) {
        const src = value.buffer === module.HEAPU8.buffer ? value.slice() : value;
        ptr = module._ng_store_alloc(len);
        if (!ptr) {
          fail(call, new Error('failed to allocate WASM buffer for binary store reply'));
          return;
        }
        // Always access module.HEAPU8 after _ng_store_alloc() in case memory grew and detached earlier views.
        const dst = ptr >>> 0;
        module.HEAPU8.set(src.subarray(0, len), dst);
      }
      module._ng_store_resolve_binary(call, ptr, len);
    } catch (error) {
      fail(call, error);
    } finally {
      if (ptr !== 0) module._ng_store_free(ptr);
    }
  };

  // 0: the method returned a value (the reply is its JSON text); 1: it failed (the reply is {kind, message}); 2: it
  // returned a Promise, whose outcome goes back through _ng_store_resolve / _ng_store_reject. Nothing is thrown: a
  // JavaScript exception must not cross into the module.
  module.ngStoreCall = (handle, member, method, argumentsText, call) => {
    let result;
    try {
      const target = state.stores.get(handle)?.[member];
      if (!target) throw new Error(`stores.${member} is not available`);
      const found = target[method];
      if (typeof found !== 'function') throw new TypeError(`stores.${member}.${method} is not a function`);
      result = found.apply(target, JSON.parse(argumentsText));
      if (!isThenable(result)) {
        module.ngStoreReply = encodeResult(result);
        return 0;
      }
    } catch (error) {
      module.ngStoreReply = JSON.stringify(describeFailure(error));
      return 1;
    }
    // Always from a later task, even for a thenable that settles at once.
    Promise.resolve(result).then((value) => settle(call, value), (error) => fail(call, error));
    return 2;
  };

  // Binary Uint8Array transport across WASM <-> JS (0: immediate Uint8Array in ngStoreBinaryReply, 1: error in ngStoreReply, 2: Promise).
  module.ngStoreCallBinary = (handle, member, method, reqPtr, reqLen, hasArg, call) => {
    let result;
    try {
      const target = state.stores.get(handle)?.[member];
      if (!target) throw new Error(`stores.${member} is not available`);
      const found = target[method];
      if (typeof found !== 'function') throw new TypeError(`stores.${member}.${method} is not a function`);
      if (hasArg) {
        // Copy out of WASM linear memory before invoking user JS or alloc (immune to memory.grow detachment).
        const start = reqPtr >>> 0;
        const reqBytes = reqLen > 0 ? module.HEAPU8.slice(start, start + reqLen) : new Uint8Array(0);
        result = found.call(target, reqBytes);
      } else {
        result = found.call(target);
      }
      if (!isThenable(result)) {
        if (!(result instanceof Uint8Array)) {
          throw new TypeError(`stores.${member}.${method} must return a Uint8Array`);
        }
        module.ngStoreBinaryReply = result.slice();
        return 0;
      }
    } catch (error) {
      module.ngStoreReply = JSON.stringify(describeFailure(error));
      return 1;
    }
    Promise.resolve(result).then((value) => settleBinary(call, value), (error) => fail(call, error));
    return 2;
  };
}

/**
 * Registers a stores object, `{ transitions, programs, grants, fragments, modules }` (each member optional), and
 * returns the handle that names it to the module (`adapt_js_stores(handle)`).
 */
export function registerStores(module, stores) {
  const state = stateOf(module);
  if (stores === null || typeof stores !== 'object') throw new TypeError('the stores must be an object');
  for (const member of ALL_MEMBERS) {
    const target = stores[member];
    if (target !== undefined && target !== null && typeof target !== 'object')
      throw new TypeError(`stores.${member} must be an object`);
  }
  const handle = ++state.last;
  state.stores.set(handle, stores);
  return handle;
}

/**
 * Registers a synthesis validator `validate(proposal, bundle, reservation)` under the store bridge and returns its
 * handle (`adapt_js_synthesis_validator(handle)`).
 */
export function registerSynthesisValidator(module, validate) {
  const state = stateOf(module);
  if (typeof validate !== 'function') throw new TypeError('the synthesis validator must be a function');
  const handle = ++state.last;
  state.stores.set(handle, { synthesis: { validate } });
  return handle;
}

/** Forgets a stores object. A call that is still pending completes; a call made afterwards fails. */
export function releaseStores(module, handle) {
  stateOf(module).stores.delete(handle);
}

function memoryError(detail) {
  const { kind, message } = detail;
  if (kind === WRITE_FENCE_ERROR_CODE || detail.code === WRITE_FENCE_ERROR_CODE) {
    const runId = typeof detail.run_id === 'string'
      ? detail.run_id
      : (typeof detail.runId === 'string' ? detail.runId : '');
    const storedRaw = detail.stored_fence ?? detail.storedFence;
    const writerRaw = detail.writer_fence ?? detail.writerFence;
    let storedFence = 0n;
    let writerFence = 0n;
    try {
      if (storedRaw !== undefined && storedRaw !== null && storedRaw !== '') {
        storedFence = normalizeFence(storedRaw, 'stored_fence');
      }
      if (writerRaw !== undefined && writerRaw !== null && writerRaw !== '') {
        writerFence = normalizeFence(writerRaw, 'writer_fence');
      }
    } catch {
      storedFence = 0n;
      writerFence = 0n;
    }
    if (!runId || storedFence <= 0n || writerFence <= 0n) {
      const protocolError = new Error(
        message ? `Malformed checkpoint write fence refusal: ${message}` : 'Malformed checkpoint write fence refusal'
      );
      protocolError.kind = 'runtime_error';
      return protocolError;
    }
    const error = new Error(message);
    error.code = WRITE_FENCE_ERROR_CODE;
    error.kind = WRITE_FENCE_ERROR_CODE;
    error.ownerScope = String(detail.owner_scope ?? detail.ownerScope ?? '');
    error.runId = runId;
    error.storedFence = storedFence.toString();
    error.writerFence = writerFence.toString();
    return error;
  }
  const error = new Error(message);
  if (KINDS.has(kind)) error.kind = kind;
  return error;
}

/**
 * The reference store: the in-memory C++ stores of the module, as objects that implement the contract. Every method
 * returns its value directly. `options.set` names a set that already exists (as the module's tests do); otherwise a new,
 * empty one is made. `stores.release()` drops the set.
 */
export function memoryStores(module, options = {}) {
  const set = options.set ?? module._ng_memory_create();
  const call = (member, method, args) =>
    withCString(module, member, (memberPointer) =>
      withCString(module, method, (methodPointer) =>
        withCString(module, JSON.stringify(args, (_k, v) => (typeof v === 'bigint' ? v.toString() : v)), (argsPointer) => {
          const status = module._ng_memory_call(set, memberPointer, methodPointer, argsPointer);
          const text = module.UTF8ToString(module._ng_memory_reply());
          if (status !== 0) throw memoryError(JSON.parse(text));
          return JSON.parse(text);
        })));
  const stores = {};
  for (const member of MEMBERS) {
    const methods = withCString(module, member, (pointer) => {
      module._ng_memory_methods(pointer);
      return JSON.parse(module.UTF8ToString(module._ng_memory_reply()));
    });
    const target = {};
    for (const method of methods) target[method] = (...args) => call(member, method, args);
    stores[member] = target;
  }
  Object.defineProperty(stores, 'checkpoints', { value: new MemoryCheckpointStore() });
  Object.defineProperty(stores, 'set', { value: set });
  Object.defineProperty(stores, 'release', { value: () => module._ng_memory_release(set) });
  Object.defineProperty(stores, 'close', { value: () => module._ng_memory_release(set) });
  return stores;
}

function isAbsoluteHostPath(pathText) {
  if (typeof pathText !== 'string' || pathText.length === 0) return false;
  if (pathText.startsWith('/')) return true;
  if (/^[A-Za-z]:[\\/]/.test(pathText)) return true;
  return false;
}

function normalizeHostPath(pathText) {
  const unified = pathText.split('\\').join('/');
  const prefix = /^[A-Za-z]:/.test(unified) ? unified.slice(0, 2).toLowerCase() : '';
  const body = prefix ? unified.slice(2) : unified;
  const parts = body.split('/');
  const resolved = [];
  for (const part of parts) {
    if (part === '' || part === '.') continue;
    if (part === '..') {
      resolved.pop();
    } else {
      resolved.push(part);
    }
  }
  return `${prefix}/${resolved.join('/')}`;
}

function canonicalHostDirectory(directory) {
  const nodeFs = typeof process?.getBuiltinModule === 'function' ? process.getBuiltinModule('node:fs') : null;
  if (nodeFs && typeof nodeFs.realpathSync === 'function') {
    try {
      const real = typeof nodeFs.realpathSync.native === 'function'
        ? nodeFs.realpathSync.native(directory)
        : nodeFs.realpathSync(directory);
      return normalizeHostPath(real);
    } catch {
      // Fall back to lexical normalization so FS.mount reports the exact directory failure.
    }
  }
  return normalizeHostPath(directory);
}

function isNodeEnvironment(options) {
  if (options && options._simulateBrowser === true) return false;
  return (
    typeof process === 'object' &&
    process !== null &&
    typeof process.versions === 'object' &&
    process.versions !== null &&
    typeof process.versions.node === 'string'
  );
}

/**
 * Opens SQLite-backed stores (`transitions`, `programs`, `grants` plus `SqliteCheckpointStore` when passed to
 * `neograph.programs({ stores })`, paired with in-memory `fragments` and `modules`).
 *
 * File-backed mode (Node.js only, via Emscripten NODEFS):
 *   `sqliteStores(module, { directory: '/abs/path', filename?, journalMode? })`
 * In-memory mode:
 *   `sqliteStores(module, { memory: true, journalMode? })`
 */
export function sqliteStores(module, options) {
  if (typeof module._ng_sqlite_create !== 'function') {
    throw memoryError({ kind: 'invalid_argument', message: 'this module was built without SQLite stores' });
  }
  const normalizedOptions = typeof options === 'string' ? { directory: options } : options;
  if (normalizedOptions === null || typeof normalizedOptions !== 'object') {
    throw memoryError({
      kind: 'invalid_argument',
      message: 'sqliteStores requires an options object with directory or memory: true',
    });
  }

  const config = JSON.parse(module.UTF8ToString(module._ng_sqlite_config()));
  const journalMode =
    normalizedOptions.journalMode ?? normalizedOptions.journal_mode ?? config.default_journal_mode;

  const isMemory =
    normalizedOptions.memory === true || normalizedOptions.directory === config.memory_path;

  let dbPath = config.memory_path;
  let hostKey = '';
  let mountDir = null;

  if (!isMemory) {
    const directory = normalizedOptions.directory ?? normalizedOptions.path;
    if (typeof directory !== 'string' || directory.length === 0) {
      throw memoryError({
        kind: 'invalid_argument',
        message: 'sqliteStores requires an absolute directory path or { memory: true }',
      });
    }
    const nodefs = module.NODEFS ?? module.FS?.filesystems?.NODEFS;
    if (!isNodeEnvironment(normalizedOptions) || !module.FS || !nodefs) {
      throw memoryError({
        kind: 'invalid_argument',
        message:
          'file-backed SQLite stores require Node.js (NODEFS); browser persistence is not supported in this module',
      });
    }
    if (!isAbsoluteHostPath(directory)) {
      throw memoryError({
        kind: 'invalid_argument',
        message: `sqliteStores directory must be an absolute path: ${directory}`,
      });
    }
    const filename = normalizedOptions.filename ?? config.database_filename;
    if (
      typeof filename !== 'string' ||
      filename.length === 0 ||
      filename === '.' ||
      filename === '..' ||
      filename.includes('/') ||
      filename.includes('\\')
    ) {
      throw memoryError({
        kind: 'invalid_argument',
        message: `sqliteStores filename must be a single file name: ${String(filename)}`,
      });
    }

    const hostDir = canonicalHostDirectory(directory);
    hostKey = `${hostDir}/${filename}`;

    if (!module.ngSqliteMountSeq) module.ngSqliteMountSeq = 0;
    try {
      module.FS.mkdir(config.mount_root, 0o700);
    } catch {
      // Mount root already exists.
    }
    mountDir = `${config.mount_root}/mount_${++module.ngSqliteMountSeq}`;
    module.FS.mkdir(mountDir, 0o700);
    try {
      module.FS.mount(nodefs, { root: hostDir }, mountDir);
    } catch (mountErr) {
      try {
        module.FS.rmdir(mountDir);
      } catch {
        // Ignore cleanup failure.
      }
      throw memoryError({
        kind: 'runtime_error',
        message: `failed to mount NODEFS directory '${hostDir}': ${mountErr?.message ?? String(mountErr)}`,
      });
    }
    dbPath = `${mountDir}/${filename}`;
  }

  const cleanupMount = () => {
    if (mountDir !== null) {
      const targetMount = mountDir;
      mountDir = null;
      try {
        module.FS.unmount(targetMount);
      } catch {
        // Ignore unmount error if already unmounted.
      }
      try {
        module.FS.rmdir(targetMount);
      } catch {
        // Ignore rmdir error.
      }
    }
  };

  if (!module.ngSqliteMounts) {
    module.ngSqliteMounts = new Map();
    module.ngSqliteMountReleased = (setId) => {
      const releaseMount = module.ngSqliteMounts.get(setId);
      if (!releaseMount) return;
      module.ngSqliteMounts.delete(setId);
      releaseMount();
    };
  }

  const createPayload = JSON.stringify({
    db_path: dbPath,
    host_key: hostKey,
    journal_mode: journalMode,
  });

  const set = withCString(module, createPayload, (pointer) => module._ng_sqlite_create(pointer));
  if (set === 0) {
    const text = module.UTF8ToString(module._ng_sqlite_reply());
    cleanupMount();
    throw memoryError(JSON.parse(text));
  }

  let resolveClosed;
  const closedPromise = new Promise((resolve) => {
    resolveClosed = resolve;
  });
  let mountFinalized = false;
  const finalizeMount = () => {
    if (mountFinalized) return;
    mountFinalized = true;
    cleanupMount();
    resolveClosed();
  };
  module.ngSqliteMounts.set(set, finalizeMount);

  let closed = false;
  const close = () => {
    if (closed) return;
    closed = true;
    module._ng_sqlite_release(set);
  };

  const call = (member, method, args) => {
    if (closed) {
      throw memoryError({ kind: 'invalid_argument', message: 'SQLite stores have been closed' });
    }
    return withCString(module, member, (memberPointer) =>
      withCString(module, method, (methodPointer) =>
        withCString(module, JSON.stringify(args, (_k, v) => (typeof v === 'bigint' ? v.toString() : v)), (argsPointer) => {
          const status = module._ng_sqlite_call(set, memberPointer, methodPointer, argsPointer);
          const text = module.UTF8ToString(module._ng_sqlite_reply());
          if (status !== 0) throw memoryError(JSON.parse(text));
          return JSON.parse(text);
        })));
  };

  const stores = {};
  for (const member of MEMBERS) {
    const methods = withCString(module, member, (pointer) => {
      module._ng_sqlite_methods(pointer);
      return JSON.parse(module.UTF8ToString(module._ng_sqlite_reply()));
    });
    const target = {};
    for (const method of methods) target[method] = (...args) => call(member, method, args);
    stores[member] = target;
  }
  Object.defineProperty(stores, 'sqliteSet', { value: set });
  Object.defineProperty(stores, 'dbPath', { value: hostKey || dbPath });
  Object.defineProperty(stores, 'journalMode', { value: journalMode });
  Object.defineProperty(stores, 'release', { value: close });
  Object.defineProperty(stores, 'close', { value: close });
  Object.defineProperty(stores, 'whenClosed', { value: () => closedPromise });
  return stores;
}

// ---------------------------------------------------------------------------------------------------------------------
// Reference binary transition host store (`contractVersion: 3`) + `binaryMemoryStores(module, options)`
// ---------------------------------------------------------------------------------------------------------------------

const NGV3_MAGIC = [0x4e, 0x47, 0x56, 0x33];
const NGV3_VERSION = 1;
const MSG_KIND = {
  HEADER_AND_PROFILES_RES: 1,
  LAYOUT_REQ: 2,
  LAYOUT_RES: 3,
  SEGMENTS_REQ: 4,
  SEGMENTS_RES: 5,
  COMMIT_BATCH_REQ: 6,
  COMMIT_BATCH_RES: 7,
  DICTIONARY_REQ: 8,
  DICTIONARY_RES: 9,
};
const LAYOUT_OP = {
  FIND_OWNER: 1,
  HAS_OWNER: 2,
  FIND_RUN: 3,
  RUN_META: 4,
  FIND_LINEAGE: 5,
  LINEAGE_META: 6,
  RELATION_META: 7,
  EFFECT_ID_SEGMENT: 8,
  CAPSULE_SEGMENT: 9,
  SYNTHESIS_HEAD_SEGMENT: 10,
  GENERATION: 11,
  CHILD_SEGMENT: 12,
  HAS_CHILD_ROW: 13,
  CHILDREN_OF: 14,
  SEGMENT_COLUMNS: 15,
  HAS_V2_RUN: 16,
  HAS_V2_LINEAGE: 17,
  HAS_V2_RELATION: 18,
  LINEAGE_ID_BY_ORDINAL: 19,
  FIND_SHARED_BLOB: 20,
  HAS_SEGMENT_BLOB_EDGE: 21,
};

const utf8Encoder = new TextEncoder();
const utf8Decoder = new TextDecoder('utf-8', { fatal: true });
const V3_FAULT_SYM = Symbol.for('neograph.v3FaultController');

class V3WireWriter {
  constructor(kind) {
    this.buf = new Uint8Array(256);
    this.len = 0;
    for (const b of NGV3_MAGIC) this.writeU8(b);
    this.writeU8(NGV3_VERSION);
    this.writeU8(kind);
  }
  ensure(extra) {
    if (this.len + extra <= this.buf.length) return;
    let nextLen = this.buf.length;
    while (nextLen < this.len + extra) nextLen *= 2;
    const next = new Uint8Array(nextLen);
    next.set(this.buf.subarray(0, this.len));
    this.buf = next;
  }
  writeU8(v) {
    this.ensure(1);
    this.buf[this.len++] = v & 0xff;
  }
  writeBool(v) {
    this.writeU8(v ? 1 : 0);
  }
  writeU32(v) {
    this.ensure(4);
    new DataView(this.buf.buffer, this.buf.byteOffset).setUint32(this.len, v >>> 0, true);
    this.len += 4;
  }
  writeU64(v) {
    this.ensure(8);
    new DataView(this.buf.buffer, this.buf.byteOffset).setBigUint64(this.len, BigInt(v), true);
    this.len += 8;
  }
  writeI64(v) {
    this.ensure(8);
    new DataView(this.buf.buffer, this.buf.byteOffset).setBigInt64(this.len, BigInt(v), true);
    this.len += 8;
  }
  writeRawBytes(bytes) {
    const arr = bytes instanceof Uint8Array ? bytes : utf8Encoder.encode(String(bytes));
    this.writeU32(arr.byteLength);
    if (arr.byteLength > 0) {
      this.ensure(arr.byteLength);
      this.buf.set(arr, this.len);
      this.len += arr.byteLength;
    }
  }
  writeOptU64(v) {
    if (v === null || v === undefined) {
      this.writeBool(false);
    } else {
      this.writeBool(true);
      this.writeU64(v);
    }
  }
  writeOptI64(v) {
    if (v === null || v === undefined) {
      this.writeBool(false);
    } else {
      this.writeBool(true);
      this.writeI64(v);
    }
  }
  writeOptBytes(v) {
    if (v === null || v === undefined) {
      this.writeBool(false);
    } else {
      this.writeBool(true);
      this.writeRawBytes(v);
    }
  }
  finish() {
    return this.buf.slice(0, this.len);
  }
}

class V3WireReader {
  constructor(bytes, expectedKind) {
    if (!(bytes instanceof Uint8Array)) throw new TypeError('expected Uint8Array v3 request');
    this.bytes = bytes;
    this.dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    this.pos = 0;
    for (let i = 0; i < 4; i++) {
      if (this.readU8() !== NGV3_MAGIC[i]) throw new Error('v3 wire request bad magic');
    }
    const ver = this.readU8();
    if (ver !== NGV3_VERSION) throw new Error(`v3 wire request unsupported version ${ver}`);
    const kind = this.readU8();
    if (kind !== expectedKind) throw new Error(`v3 wire request expected kind ${expectedKind}, got ${kind}`);
  }
  requireEnd() {
    if (this.pos !== this.bytes.byteLength) throw new Error('v3 wire request trailing bytes');
  }
  requireBytes(n) {
    if (this.pos + n > this.bytes.byteLength) throw new Error('v3 wire request truncated');
  }
  readU8() {
    this.requireBytes(1);
    return this.bytes[this.pos++];
  }
  readU32() {
    this.requireBytes(4);
    const v = this.dv.getUint32(this.pos, true);
    this.pos += 4;
    return v;
  }
  readU64BigInt() {
    this.requireBytes(8);
    const big = this.dv.getBigUint64(this.pos, true);
    this.pos += 8;
    return big;
  }
  readU64Number() {
    const big = this.readU64BigInt();
    if (big > BigInt(Number.MAX_SAFE_INTEGER)) throw new RangeError(`u64 exceeds Number.MAX_SAFE_INTEGER: ${big}`);
    return Number(big);
  }
  readRawBytes() {
    const len = this.readU32();
    this.requireBytes(len);
    const slice = this.bytes.slice(this.pos, this.pos + len);
    this.pos += len;
    return slice;
  }
  readText() {
    return utf8Decoder.decode(this.readRawBytes());
  }
}

function bytesToHex(bytes) {
  let out = '';
  for (let i = 0; i < bytes.byteLength; i++) {
    out += bytes[i].toString(16).padStart(2, '0');
  }
  return out;
}

function writeCborMajorUint(out, majorBits, val) {
  const n = BigInt(val);
  if (n < 0n) throw new RangeError('CBOR unsigned integer cannot be negative');
  if (n < 24n) {
    out.push(majorBits | Number(n));
  } else if (n <= 0xffn) {
    out.push(majorBits | 24, Number(n));
  } else if (n <= 0xffffn) {
    const v = Number(n);
    out.push(majorBits | 25, (v >> 8) & 0xff, v & 0xff);
  } else if (n <= 0xffffffffn) {
    const v = Number(n);
    out.push(majorBits | 26, (v >>> 24) & 0xff, (v >>> 16) & 0xff, (v >>> 8) & 0xff, v & 0xff);
  } else {
    const hi = Number((n >> 32n) & 0xffffffffn);
    const lo = Number(n & 0xffffffffn);
    out.push(
      majorBits | 27,
      (hi >>> 24) & 0xff,
      (hi >>> 16) & 0xff,
      (hi >>> 8) & 0xff,
      hi & 0xff,
      (lo >>> 24) & 0xff,
      (lo >>> 16) & 0xff,
      (lo >>> 8) & 0xff,
      lo & 0xff,
    );
  }
}

function encodeTransactionPeersCbor(peers) {
  const sorted = [...peers].sort((a, b) => a[0] - b[0] || a[1] - b[1] || a[2] - b[2]);
  const out = [];
  writeCborMajorUint(out, 0x80, sorted.length);
  for (const [code, subject, sequence] of sorted) {
    out.push(0x83);
    writeCborMajorUint(out, 0x00, code);
    writeCborMajorUint(out, 0x00, subject);
    writeCborMajorUint(out, 0x00, sequence);
  }
  return new Uint8Array(out);
}

function maybeThen(val, fn) {
  if (val && typeof val.then === 'function') return val.then(fn);
  return fn(val);
}

function maybeResolveArray(arr, fn) {
  if (arr.some((x) => x && typeof x.then === 'function')) return Promise.all(arr).then(fn);
  return fn(arr);
}

function extractRunFenceBigInt(runRecordRaw) {
  if (typeof runRecordRaw === 'object' && runRecordRaw !== null) {
    const f = runRecordRaw?.continuation?.fence;
    return f !== undefined && f !== null ? BigInt(f) : 1n;
  }
  const findTopKey = (src, targetKey) => {
    let i = src.indexOf('{');
    if (i < 0) return null;
    i++;
    const skipWs = () => {
      while (i < src.length && (src[i] === ' ' || src[i] === '\t' || src[i] === '\n' || src[i] === '\r')) i++;
    };
    const readStr = () => {
      const start = i++;
      while (i < src.length) {
        if (src[i] === '\\') { i += 2; continue; }
        if (src[i] === '"') { i++; return src.slice(start + 1, i - 1); }
        i++;
      }
      return '';
    };
    const skipVal = () => {
      skipWs();
      if (i >= src.length) return;
      if (src[i] === '"') { readStr(); return; }
      if (src[i] === '{' || src[i] === '[') {
        let depth = 0;
        while (i < src.length) {
          if (src[i] === '"') { readStr(); continue; }
          if (src[i] === '{' || src[i] === '[') depth++;
          else if (src[i] === '}' || src[i] === ']') {
            depth--;
            if (depth === 0) { i++; return; }
          }
          i++;
        }
        return;
      }
      while (i < src.length && src[i] !== ',' && src[i] !== '}' && src[i] !== ']') i++;
    };
    while (i < src.length) {
      skipWs();
      if (src[i] === '}') break;
      if (src[i] === ',') { i++; continue; }
      if (src[i] !== '"') break;
      const key = readStr();
      skipWs();
      if (src[i] === ':') i++;
      skipWs();
      const valStart = i;
      skipVal();
      if (key === targetKey) return src.slice(valStart, i).trim();
    }
    return null;
  };
  const contSlice = findTopKey(String(runRecordRaw), 'continuation');
  if (!contSlice) return 1n;
  const fenceToken = findTopKey(contSlice, 'fence');
  if (!fenceToken) return 1n;
  return BigInt(fenceToken);
}

function refsEqualTuple(actual, expected, withFence) {
  if (!actual && !expected) return true;
  if (!actual || !expected) return false;
  if (actual.sequence !== expected.sequence || actual.head_id !== expected.head_id) return false;
  if (withFence && BigInt(actual.fence) !== BigInt(expected.fence)) return false;
  return true;
}

function createMemoryV3TransitionStore(options = {}) {
  const legacyTransitions = options.legacyTransitions ?? null;
  const hasLegacyData = options.hasLegacyData ?? Boolean(legacyTransitions);
  if (hasLegacyData && !legacyTransitions) {
    throw invalidArgument('binaryMemoryStores with hasLegacyData: true requires legacyTransitions');
  }
  const forceAsync = options.async === true;
  const asyncDelayMs = typeof options.asyncDelayMs === 'number' ? options.asyncDelayMs : -1;

  const wrapReply = (bytesOrPromise) => {
    if (asyncDelayMs >= 0) {
      return Promise.resolve(bytesOrPromise).then(
        (b) => new Promise((resolve) => setTimeout(() => resolve(b), asyncDelayMs)),
      );
    }
    if (forceAsync && !(bytesOrPromise && typeof bytesOrPromise.then === 'function')) {
      return Promise.resolve(bytesOrPromise);
    }
    return bytesOrPromise;
  };

  let dataVersion = 1;
  let nextOwnerOrd = 1;
  let nextRunOrd = 1;
  let nextLineageOrd = 1;
  let armedFault = null;
  let activeCommit = null;
  const waitCommit = (fn) => (activeCommit !== null ? activeCommit.then(() => waitCommit(fn)) : fn());

  const owners = new Map();
  const ownerScopes = new Map();
  const runs = new Map();
  const runMeta = new Map();
  const lineages = new Map();
  const lineageMeta = new Map();
  const relations = new Map();
  const segments = new Map();
  const effectIds = new Map();
  const capsules = new Map();
  const synthesisHeads = new Map();
  const generations = new Map();
  const children = new Map();
  const sharedBlobs = new Map();
  const segmentBlobEdges = new Set();
  const profiles = [];
  const dictionaries = new Map();

  if (options.dictionaries instanceof Map) {
    for (const [id, bytes] of options.dictionaries.entries()) {
      dictionaries.set(Number(id), bytes instanceof Uint8Array ? bytes.slice() : new Uint8Array(bytes));
    }
  } else if (options.dictionaries && typeof options.dictionaries === 'object') {
    for (const [id, bytes] of Object.entries(options.dictionaries)) {
      dictionaries.set(Number(id), bytes instanceof Uint8Array ? bytes.slice() : new Uint8Array(bytes));
    }
  }

  const checkFault = (stagePred) => {
    if (armedFault !== null && stagePred(armedFault)) {
      const fired = armedFault;
      armedFault = null;
      throw new Error(`injected v3 fault: ${fired}`);
    }
  };

  const hasV2RunFn = (owner, runId) => {
    if (!hasLegacyData) return false;
    return maybeThen(legacyTransitions.loadRunPublicationHead(owner, runId), (head) => {
      if (head !== null) return true;
      return maybeThen(legacyTransitions.load(owner, runId), (rec) => rec !== null);
    });
  };
  const hasV2LineageFn = (owner, linId) => {
    if (!hasLegacyData) return false;
    return maybeThen(legacyTransitions.loadLineage(owner, linId), (lin) => lin !== null);
  };
  const hasV2RelationFn = (owner, parentId) => {
    if (!hasLegacyData) return false;
    return maybeThen(legacyTransitions.loadChildRelationHead(owner, parentId), (rel) => rel !== null);
  };

  const store = {
    contractVersion: 3,
    hasLegacyData,
    readHeaderAndProfiles() {
      return waitCommit(() => {
        if (typeof options.onReadHeader === 'function') options.onReadHeader();
        const w = new V3WireWriter(MSG_KIND.HEADER_AND_PROFILES_RES);
        w.writeI64(1); // id
        w.writeI64(3); // format_version
        w.writeI64(3); // write_format
        w.writeI64(1); // metadata_version
        w.writeOptU64(dataVersion);
        w.writeU32(profiles.length);
        for (const p of profiles) {
          w.writeU64(p.profile_id);
          w.writeU64(p.container_version);
          w.writeU64(p.field_table_version);
          w.writeU64(p.codec_id);
          w.writeOptU64(p.dictionary_id);
          w.writeOptU64(p.window_log);
          w.writeOptI64(p.level);
          w.writeOptU64(p.restart_frame_k);
        }
        return wrapReply(w.finish());
      });
    },

    fetchLayout(reqBytes) {
      const r = new V3WireReader(reqBytes, MSG_KIND.LAYOUT_REQ);
      const count = r.readU32();
      const queries = [];
      for (let i = 0; i < count; i++) {
        const op = r.readU8();
        const q = { op };
        if (op === LAYOUT_OP.FIND_OWNER) q.s1 = r.readText();
        else if (
          op === LAYOUT_OP.HAS_OWNER ||
          op === LAYOUT_OP.RUN_META ||
          op === LAYOUT_OP.LINEAGE_META ||
          op === LAYOUT_OP.RELATION_META ||
          op === LAYOUT_OP.LINEAGE_ID_BY_ORDINAL
        ) {
          q.a = r.readU64Number();
        } else if (op === LAYOUT_OP.FIND_RUN || op === LAYOUT_OP.FIND_LINEAGE) {
          q.a = r.readU64Number();
          q.s1 = r.readText();
        } else if (
          op === LAYOUT_OP.EFFECT_ID_SEGMENT ||
          op === LAYOUT_OP.CAPSULE_SEGMENT ||
          op === LAYOUT_OP.SYNTHESIS_HEAD_SEGMENT
        ) {
          q.a = r.readU64Number();
          q.b = r.readU64Number();
          q.s1Hex = bytesToHex(r.readRawBytes());
        } else if (op === LAYOUT_OP.GENERATION) {
          q.a = r.readU64Number();
          q.b = r.readU64Number();
          q.c = r.readU64BigInt();
        } else if (op === LAYOUT_OP.CHILD_SEGMENT) {
          q.a = r.readU64Number();
          q.b = r.readU64Number();
          q.c = r.readU64Number();
        } else if (op === LAYOUT_OP.HAS_CHILD_ROW) {
          q.a = r.readU64Number();
          q.b = r.readU64Number();
          q.c = r.readU64Number();
          q.d = r.readU64BigInt();
        } else if (op === LAYOUT_OP.CHILDREN_OF) {
          q.a = r.readU64Number();
          q.b = r.readU64Number();
        } else if (op === LAYOUT_OP.SEGMENT_COLUMNS) {
          q.kind = r.readU8();
          q.a = r.readU64Number();
          q.b = r.readU64BigInt();
        } else if (
          op === LAYOUT_OP.HAS_V2_RUN ||
          op === LAYOUT_OP.HAS_V2_LINEAGE ||
          op === LAYOUT_OP.HAS_V2_RELATION
        ) {
          q.s1 = r.readText();
          q.s2 = r.readText();
        } else if (op === LAYOUT_OP.FIND_SHARED_BLOB) {
          q.a = r.readU64Number();
          q.s1Hex = bytesToHex(r.readRawBytes());
        } else if (op === LAYOUT_OP.HAS_SEGMENT_BLOB_EDGE) {
          q.a = r.readU64Number();
          q.kind = r.readU8();
          q.b = r.readU64Number();
          q.c = r.readU64BigInt();
          q.s1Hex = bytesToHex(r.readRawBytes());
        } else {
          throw new Error(`unknown LayoutOp: ${op}`);
        }
        queries.push(q);
      }
      r.requireEnd();

      return waitCommit(() => {
        const answersOrPromises = queries.map((q) => {
          if (q.op === LAYOUT_OP.HAS_V2_RUN) return hasV2RunFn(q.s1, q.s2);
          if (q.op === LAYOUT_OP.HAS_V2_LINEAGE) return hasV2LineageFn(q.s1, q.s2);
          if (q.op === LAYOUT_OP.HAS_V2_RELATION) return hasV2RelationFn(q.s1, q.s2);
          return null;
        });

        return wrapReply(
          maybeResolveArray(answersOrPromises, (v2Flags) =>
            waitCommit(() => {
              const w = new V3WireWriter(MSG_KIND.LAYOUT_RES);
          w.writeU32(queries.length);
          for (let i = 0; i < queries.length; i++) {
            const q = queries[i];
            w.writeU8(q.op);
            switch (q.op) {
              case LAYOUT_OP.FIND_OWNER:
                w.writeOptU64(owners.get(q.s1) ?? null);
                break;
              case LAYOUT_OP.HAS_OWNER:
                w.writeBool(ownerScopes.has(q.a));
                break;
              case LAYOUT_OP.FIND_RUN:
                w.writeOptU64(runs.get(`${q.a}\0${q.s1}`) ?? null);
                break;
              case LAYOUT_OP.RUN_META: {
                const m = runMeta.get(q.a);
                w.writeOptU64(m?.ownerOrd ?? null);
                w.writeOptU64(m?.lineageOrd ?? null);
                if (m?.ref) {
                  w.writeBool(true);
                  w.writeU64(m.ref.sequence);
                  w.writeU64(m.ref.fence);
                  w.writeRawBytes(m.ref.head_id);
                  w.writeOptBytes(m.ref.lease_id);
                  w.writeOptU64(m.ref.lease_segment_sequence);
                  w.writeOptU64(m.ref.latest_command_sequence);
                  w.writeBool(m.ref.from_v2);
                } else {
                  w.writeBool(false);
                }
                w.writeOptU64(m?.firstSeq ?? null);
                break;
              }
              case LAYOUT_OP.FIND_LINEAGE:
                w.writeOptU64(lineages.get(`${q.a}\0${q.s1}`) ?? null);
                break;
              case LAYOUT_OP.LINEAGE_META: {
                const m = lineageMeta.get(q.a);
                w.writeOptU64(m?.ownerOrd ?? null);
                if (m?.ref) {
                  w.writeBool(true);
                  w.writeU64(m.ref.sequence);
                  w.writeRawBytes(m.ref.head_id);
                  w.writeBool(m.ref.from_v2);
                } else {
                  w.writeBool(false);
                }
                w.writeOptU64(m?.firstSeq ?? null);
                break;
              }
              case LAYOUT_OP.RELATION_META: {
                const m = relations.get(q.a);
                if (m?.ref) {
                  w.writeBool(true);
                  w.writeU64(m.ref.sequence);
                  w.writeRawBytes(m.ref.head_id);
                  w.writeBool(m.ref.from_v2);
                } else {
                  w.writeBool(false);
                }
                w.writeOptU64(m?.firstSeq ?? null);
                break;
              }
              case LAYOUT_OP.EFFECT_ID_SEGMENT:
                w.writeOptU64(effectIds.get(`${q.a}\0${q.b}\0${q.s1Hex}`) ?? null);
                break;
              case LAYOUT_OP.CAPSULE_SEGMENT:
                w.writeOptU64(capsules.get(`${q.a}\0${q.b}\0${q.s1Hex}`) ?? null);
                break;
              case LAYOUT_OP.SYNTHESIS_HEAD_SEGMENT:
                w.writeOptU64(synthesisHeads.get(`${q.a}\0${q.b}\0${q.s1Hex}`) ?? null);
                break;
              case LAYOUT_OP.GENERATION: {
                const loc = generations.get(`${q.a}\0${q.b}\0${q.c}`);
                if (loc) {
                  w.writeBool(true);
                  w.writeU64(loc.lineageSeq);
                  w.writeU64(loc.runOrd);
                  w.writeU64(loc.runSeq);
                } else {
                  w.writeBool(false);
                }
                break;
              }
              case LAYOUT_OP.CHILD_SEGMENT:
                w.writeOptU64(children.get(`${q.a}\0${q.b}`)?.get(q.c) ?? null);
                break;
              case LAYOUT_OP.HAS_CHILD_ROW: {
                const relSeq = children.get(`${q.a}\0${q.b}`)?.get(q.c);
                w.writeBool(relSeq !== undefined && BigInt(relSeq) === q.d);
                break;
              }
              case LAYOUT_OP.CHILDREN_OF: {
                const map = children.get(`${q.a}\0${q.b}`);
                const sorted = map ? [...map.entries()].sort((a, b) => a[0] - b[0]) : [];
                w.writeU32(sorted.length);
                for (const [childOrd, relSeq] of sorted) {
                  w.writeU64(childOrd);
                  w.writeU64(relSeq);
                }
                break;
              }
              case LAYOUT_OP.SEGMENT_COLUMNS: {
                const seg = segments.get(`${q.kind}:${q.a}:${q.b}`);
                if (seg) {
                  w.writeBool(true);
                  w.writeOptU64(seg.childRunOrdinal);
                  w.writeOptU64(seg.generationOrdinal);
                } else {
                  w.writeBool(false);
                }
                break;
              }
              case LAYOUT_OP.HAS_V2_RUN:
              case LAYOUT_OP.HAS_V2_LINEAGE:
              case LAYOUT_OP.HAS_V2_RELATION:
                w.writeBool(Boolean(v2Flags[i]));
                break;
              case LAYOUT_OP.LINEAGE_ID_BY_ORDINAL:
                w.writeOptBytes(lineageMeta.get(q.a)?.lineageId ?? null);
                break;
              case LAYOUT_OP.FIND_SHARED_BLOB: {
                const row = sharedBlobs.get(`${q.a}\0${q.s1Hex}`);
                if (row) {
                  w.writeBool(true);
                  w.writeU64(row.codec);
                  w.writeU64(row.rawBytesLen);
                  w.writeU64(row.maxRelDepth);
                  w.writeRawBytes(row.body);
                } else {
                  w.writeBool(false);
                }
                break;
              }
              case LAYOUT_OP.HAS_SEGMENT_BLOB_EDGE:
                w.writeBool(segmentBlobEdges.has(`${q.a}\0${q.kind}\0${q.b}\0${q.c}\0${q.s1Hex}`));
                break;
              default:
                throw new Error(`unhandled LayoutOp ${q.op}`);
            }
          }
          return w.finish();
            }),
          ),
        );
      });
    },

    fetchSegments(reqBytes) {
      if (typeof options.onFetchSegments === 'function') options.onFetchSegments();
      const r = new V3WireReader(reqBytes, MSG_KIND.SEGMENTS_REQ);
      const count = r.readU32();
      const keys = [];
      for (let i = 0; i < count; i++) {
        keys.push({ kind: r.readU8(), subject: r.readU64Number(), sequence: r.readU64BigInt() });
      }
      r.requireEnd();
      return waitCommit(() => {
        const w = new V3WireWriter(MSG_KIND.SEGMENTS_RES);
        w.writeU32(keys.length);
        for (const k of keys) {
          const seg = segments.get(`${k.kind}:${k.subject}:${k.sequence}`);
          if (!seg) {
            w.writeBool(false);
          } else {
            w.writeBool(true);
            w.writeU8(k.kind);
            w.writeU64(k.subject);
            w.writeU64(k.sequence);
            w.writeRawBytes(seg.header);
            w.writeRawBytes(seg.body);
            w.writeOptBytes(seg.peers);
            w.writeOptU64(seg.childRunOrdinal);
            w.writeOptU64(seg.generationOrdinal);
          }
        }
        return wrapReply(w.finish());
      });
    },

    loadDictionary(reqBytes) {
      const r = new V3WireReader(reqBytes, MSG_KIND.DICTIONARY_REQ);
      const dictId = r.readU32();
      r.requireEnd();
      if (typeof options.onLoadDictionary === 'function') options.onLoadDictionary(dictId);
      const w = new V3WireWriter(MSG_KIND.DICTIONARY_RES);
      const bytes = dictionaries.get(dictId);
      if (bytes === undefined) {
        w.writeBool(false);
      } else {
        w.writeBool(true);
        w.writeRawBytes(bytes);
      }
      return wrapReply(w.finish());
    },

    commitBatch(reqBytes) {
      const r = new V3WireReader(reqBytes, MSG_KIND.COMMIT_BATCH_REQ);
      const meta = JSON.parse(r.readText());
      const blobCount = r.readU32();
      const blobs = [];
      for (let i = 0; i < blobCount; i++) blobs.push(r.readRawBytes());
      r.requireEnd();
      if (typeof options.onCommitBatch === 'function') options.onCommitBatch(meta.members.length, meta);

      const batchUndo = [];
      const undoMapSet = (map, key, val) => {
        const had = map.has(key);
        const prev = map.get(key);
        batchUndo.push(() => {
          if (had) map.set(key, prev);
          else map.delete(key);
        });
        map.set(key, val);
      };
      const undoPropSet = (obj, prop, val) => {
        const prev = obj[prop];
        batchUndo.push(() => {
          obj[prop] = prev;
        });
        obj[prop] = val;
      };
      const undoSetAdd = (set, key) => {
        if (!set.has(key)) {
          batchUndo.push(() => set.delete(key));
          set.add(key);
        }
      };

      const processMember = (m) => {
        const applyAfterV2 = (v2Snap) => {
          // 1. Validate or check v2 claims if hasLegacyData.
          if (hasLegacyData) {
            for (const rc of m.claims.runs) {
              if (!rc.checked_v2) continue;
              const actual = v2Snap.runs.get(rc.run_id);
              if (rc.writer_fence !== null && actual.exists && actual.fence > BigInt(rc.writer_fence)) {
                return { status: 'stale' };
              }
              if (Boolean(rc.v2_exists) !== actual.exists) return { status: 'conflict' };
              if (rc.v2_exists && (actual.head !== rc.v2_journal_head || actual.fence !== BigInt(rc.v2_fence))) {
                return { status: 'conflict' };
              }
            }
            for (const lc of m.claims.lineages) {
              if (!lc.checked_v2) continue;
              const actual = v2Snap.lineages.get(lc.lineage_id);
              if (Boolean(lc.v2_exists) !== actual.exists) return { status: 'conflict' };
              if (lc.v2_exists && actual.headId !== lc.v2_head_id) return { status: 'conflict' };
            }
            for (const relc of m.claims.relations) {
              if (!relc.checked_v2) continue;
              const actual = v2Snap.relations.get(relc.parent_run_id);
              if (Boolean(relc.v2_exists) !== actual.exists) return { status: 'conflict' };
              if (relc.v2_exists && actual.epoch !== relc.v2_epoch) return { status: 'conflict' };
            }
          }

          // 2. Check v3 read claims by owner/string identity first (catches writes before/after symbolic alloc).
          const existingOwnerOrd = owners.get(m.owner_scope) ?? null;
          for (const rc of m.claims.runs) {
            const runOrd = existingOwnerOrd !== null ? runs.get(`${existingOwnerOrd}\0${rc.run_id}`) ?? null : null;
            const curRef = runOrd !== null ? runMeta.get(runOrd)?.ref ?? null : null;
            if (rc.writer_fence !== null && curRef !== null && BigInt(curRef.fence) > BigInt(rc.writer_fence)) {
              return { status: 'stale' };
            }
            if (rc.checked_v3 && !refsEqualTuple(curRef, rc.v3_ref, true)) {
              return { status: 'conflict' };
            }
            if (rc.checked_run_lineage) {
              const curLinOrd = runOrd !== null ? runMeta.get(runOrd)?.lineageOrd ?? null : null;
              let curLinId = curLinOrd !== null ? lineageMeta.get(curLinOrd)?.lineageId ?? null : null;
              if (curLinId === null && hasLegacyData) {
                curLinId = v2Snap.runLineages.get(rc.run_id) ?? null;
              }
              if (curLinId !== (rc.expected_run_lineage_id ?? null)) return { status: 'conflict' };
            }
          }
          for (const lc of m.claims.lineages) {
            const linOrd = existingOwnerOrd !== null ? lineages.get(`${existingOwnerOrd}\0${lc.lineage_id}`) ?? null : null;
            const curRef = linOrd !== null ? lineageMeta.get(linOrd)?.ref ?? null : null;
            if (lc.checked_v3 && !refsEqualTuple(curRef, lc.v3_ref, false)) return { status: 'conflict' };
          }
          for (const relc of m.claims.relations) {
            const parentOrd =
              existingOwnerOrd !== null ? runs.get(`${existingOwnerOrd}\0${relc.parent_run_id}`) ?? null : null;
            const curRef = parentOrd !== null ? relations.get(parentOrd)?.ref ?? null : null;
            if (relc.checked_v3 && !refsEqualTuple(curRef, relc.v3_ref, false)) return { status: 'conflict' };
          }

          // 3. Resolve symbolic ordinals tentatively; ask for ordinal_retry if a peer just created an ordinal.
          const symMap = new Map();
          const pendingOwners = [];
          const pendingRuns = [];
          const pendingLineages = [];
          let tentOwnerOrd = nextOwnerOrd;
          let tentRunOrd = nextRunOrd;
          let tentLinOrd = nextLineageOrd;
          const resolveOrd = (v) => symMap.get(v) ?? v;

          for (const s of m.symbols.owners) {
            if (owners.has(s.owner_scope)) return { status: 'ordinal_retry' };
            const real = tentOwnerOrd++;
            symMap.set(s.sym, real);
            pendingOwners.push({ real, owner_scope: s.owner_scope });
          }
          for (const s of m.symbols.runs) {
            const rOwner = resolveOrd(s.owner);
            const k = `${rOwner}\0${s.run_id}`;
            if (runs.has(k)) return { status: 'ordinal_retry' };
            const real = tentRunOrd++;
            symMap.set(s.sym, real);
            pendingRuns.push({ real, owner: rOwner, run_id: s.run_id, key: k });
          }
          for (const s of m.symbols.lineages) {
            const rOwner = resolveOrd(s.owner);
            const k = `${rOwner}\0${s.lineage_id}`;
            if (lineages.has(k)) return { status: 'ordinal_retry' };
            const real = tentLinOrd++;
            symMap.set(s.sym, real);
            pendingLineages.push({ real, owner: rOwner, lineage_id: s.lineage_id, key: k });
          }

          // 4. CAS check moves and read_refs.
          for (const rr of m.read_refs) {
            const subj = resolveOrd(rr.subject);
            let curRef = null;
            if (rr.kind === 1) curRef = runMeta.get(subj)?.ref ?? null;
            else if (rr.kind === 2) curRef = relations.get(subj)?.ref ?? null;
            else if (rr.kind === 3) curRef = lineageMeta.get(subj)?.ref ?? null;
            if (!refsEqualTuple(curRef, rr.expected, rr.kind === 1)) return { status: 'conflict' };
          }
          for (const mv of m.run_moves) {
            const rOrd = resolveOrd(mv.run);
            const curRef = runMeta.get(rOrd)?.ref ?? null;
            if (mv.expected && curRef && BigInt(mv.expected.fence) < BigInt(curRef.fence)) return { status: 'stale' };
            if (!refsEqualTuple(curRef, mv.expected, true)) return { status: 'conflict' };
          }
          for (const mv of m.lineage_moves) {
            const lOrd = resolveOrd(mv.lineage);
            const curRef = lineageMeta.get(lOrd)?.ref ?? null;
            if (!refsEqualTuple(curRef, mv.expected, false)) return { status: 'conflict' };
          }
          for (const mv of m.relation_moves) {
            const pOrd = resolveOrd(mv.parent);
            const curRef = relations.get(pOrd)?.ref ?? null;
            if (!refsEqualTuple(curRef, mv.expected, false)) return { status: 'conflict' };
          }

          // 4b. Validate and FK-check shared_blob upserts and segment_blob_edges before fault injection or mutations.
          if (m.shared_blobs !== undefined && !Array.isArray(m.shared_blobs)) {
            throw invalidArgument('commitBatch shared_blobs must be an array');
          }
          if (m.segment_blob_edges !== undefined && !Array.isArray(m.segment_blob_edges)) {
            throw invalidArgument('commitBatch segment_blob_edges must be an array');
          }
          const memberSharedBlobs = m.shared_blobs ?? [];
          const memberBlobEdges = m.segment_blob_edges ?? [];
          const resolvedBlobs = [];
          const memberBlobMeta = new Map();
          const bytesMatch = (a, b) => {
            if (a.length !== b.length) return false;
            for (let i = 0; i < a.length; i += 1) {
              if (a[i] !== b[i]) return false;
            }
            return true;
          };
          for (const b of memberSharedBlobs) {
            if (!Number.isInteger(b.digest_blob) || b.digest_blob < 0 || b.digest_blob >= blobs.length ||
                !Number.isInteger(b.body_blob) || b.body_blob < 0 || b.body_blob >= blobs.length) {
              throw invalidArgument('commitBatch shared_blob blob index out of bounds');
            }
            const digest = blobs[b.digest_blob];
            const body = blobs[b.body_blob];
            const ownerOrd = resolveOrd(b.owner);
            if (!Number.isSafeInteger(ownerOrd) || ownerOrd < 1 ||
                !(digest instanceof Uint8Array) || digest.length !== 32 || b.codec !== 0 ||
                !Number.isSafeInteger(b.raw_bytes_len) || b.raw_bytes_len <= 0 ||
                !(body instanceof Uint8Array) || body.length !== b.raw_bytes_len ||
                !Number.isSafeInteger(b.max_rel_depth) || b.max_rel_depth < 0) {
              throw invalidArgument('commitBatch shared_blob violates schema invariants');
            }
            const key = `${ownerOrd}\0${bytesToHex(digest)}`;
            const existing = memberBlobMeta.get(key) ?? sharedBlobs.get(key);
            if (existing) {
              if (existing.codec !== b.codec || existing.rawBytesLen !== b.raw_bytes_len ||
                  existing.maxRelDepth !== b.max_rel_depth || !bytesMatch(existing.body, body)) {
                throw invalidArgument('commitBatch shared_blob conflicts with existing entry');
              }
              continue;
            }
            const row = {
              key,
              codec: b.codec,
              rawBytesLen: b.raw_bytes_len,
              maxRelDepth: b.max_rel_depth,
              body,
            };
            resolvedBlobs.push(row);
            memberBlobMeta.set(key, row);
          }
          const resolvedEdges = [];
          for (const e of memberBlobEdges) {
            if (!Number.isInteger(e.digest_blob) || e.digest_blob < 0 || e.digest_blob >= blobs.length) {
              throw invalidArgument('commitBatch segment_blob_edge blob index out of bounds');
            }
            const digest = blobs[e.digest_blob];
            const ownerOrd = resolveOrd(e.owner);
            const subjOrd = resolveOrd(e.subject);
            if (!Number.isSafeInteger(ownerOrd) || ownerOrd < 1 ||
                !Number.isSafeInteger(subjOrd) || subjOrd < 1 ||
                !(digest instanceof Uint8Array) || digest.length !== 32 ||
                (e.kind !== 1 && e.kind !== 2 && e.kind !== 3) ||
                !Number.isSafeInteger(e.sequence) || e.sequence < 1) {
              throw invalidArgument('commitBatch segment_blob_edge violates schema invariants');
            }
            const hex = bytesToHex(digest);
            const blobKey = `${ownerOrd}\0${hex}`;
            if (!sharedBlobs.has(blobKey) && !memberBlobMeta.has(blobKey)) {
              return { status: 'retryable_conflict' };
            }
            resolvedEdges.push(`${ownerOrd}\0${e.kind}\0${subjOrd}\0${e.sequence}\0${hex}`);
          }

          // 5. Armed test fault injection (fires strictly after Proceed validation and before mutating Maps).
          const hasKind = (k) => m.segments.some((s) => s.kind === k);
          checkFault((pt) => {
            if (pt === 'AfterValidate' || pt === 'AfterEncode' || pt === 'AfterIndexRows' || pt === 'BeforeCommit') {
              return true;
            }
            if (pt === 'AfterRunSegment') return hasKind(1);
            if (pt === 'AfterLineageSegment') return hasKind(3);
            if (pt === 'AfterRelationSegment') return hasKind(2);
            if (pt === 'AfterRunRefMove') return m.run_moves.length > 0;
            if (pt === 'AfterLineageRefMove') return m.lineage_moves.length > 0;
            if (pt === 'AfterRelationRefMove') return m.relation_moves.length > 0;
            return false;
          });

          // 6. Commit atomically (with undo logging so batch errors never leave partial mutations).
          nextOwnerOrd = tentOwnerOrd;
          nextRunOrd = tentRunOrd;
          nextLineageOrd = tentLinOrd;
          for (const p of pendingOwners) {
            undoMapSet(owners, p.owner_scope, p.real);
            undoMapSet(ownerScopes, p.real, p.owner_scope);
          }
          for (const p of pendingRuns) {
            undoMapSet(runs, p.key, p.real);
            undoMapSet(runMeta, p.real, { ownerOrd: p.owner, lineageOrd: null, ref: null, firstSeq: null });
          }
          for (const p of pendingLineages) {
            undoMapSet(lineages, p.key, p.real);
            undoMapSet(lineageMeta, p.real, { ownerOrd: p.owner, lineageId: p.lineage_id, ref: null, firstSeq: null });
          }
          for (const b of resolvedBlobs) {
            if (!sharedBlobs.has(b.key)) {
              undoMapSet(sharedBlobs, b.key, {
                codec: b.codec,
                rawBytesLen: b.rawBytesLen,
                maxRelDepth: b.maxRelDepth,
                body: new Uint8Array(b.body),
              });
            }
          }
          for (const edgeKey of resolvedEdges) {
            undoSetAdd(segmentBlobEdges, edgeKey);
          }
          for (const [rRaw, lRaw] of m.run_lineages) {
            const rm = runMeta.get(resolveOrd(rRaw));
            if (rm && rm.lineageOrd === null) undoPropSet(rm, 'lineageOrd', resolveOrd(lRaw));
          }
          for (const s of m.segments) {
            const subj = resolveOrd(s.subject);
            const peersBytes =
              s.peers.length > 0
                ? encodeTransactionPeersCbor(s.peers.map(([c, sub, seq]) => [c, resolveOrd(sub), seq]))
                : null;
            undoMapSet(segments, `${s.kind}:${subj}:${s.sequence}`, {
              header: blobs[s.header_blob],
              body: blobs[s.body_blob],
              peers: peersBytes,
              childRunOrdinal: s.child_run_ordinal !== null ? resolveOrd(s.child_run_ordinal) : null,
              generationOrdinal: s.generation_ordinal,
            });
            if (s.kind === 1) {
              const metaRec = runMeta.get(subj);
              if (metaRec && metaRec.firstSeq === null) undoPropSet(metaRec, 'firstSeq', s.sequence);
            } else if (s.kind === 2) {
              let relRec = relations.get(subj);
              if (!relRec) {
                relRec = { ref: null, firstSeq: null };
                undoMapSet(relations, subj, relRec);
              }
              if (relRec.firstSeq === null) undoPropSet(relRec, 'firstSeq', s.sequence);
            } else if (s.kind === 3) {
              const linRec = lineageMeta.get(subj);
              if (linRec && linRec.firstSeq === null) undoPropSet(linRec, 'firstSeq', s.sequence);
            }
          }
          for (const r of m.effect_rows) {
            undoMapSet(effectIds, `${resolveOrd(r.owner)}\0${resolveOrd(r.run)}\0${bytesToHex(blobs[r.digest_blob])}`, r.sequence);
          }
          for (const r of m.capsule_rows) {
            undoMapSet(capsules, `${resolveOrd(r.owner)}\0${resolveOrd(r.run)}\0${bytesToHex(blobs[r.digest_blob])}`, r.sequence);
          }
          for (const r of m.synthesis_rows) {
            undoMapSet(
              synthesisHeads,
              `${resolveOrd(r.owner)}\0${resolveOrd(r.run)}\0${bytesToHex(blobs[r.digest_blob])}`,
              r.sequence,
            );
          }
          for (const r of m.generation_rows) {
            undoMapSet(generations, `${resolveOrd(r.owner)}\0${resolveOrd(r.lineage)}\0${r.generation}`, {
              lineageSeq: r.lineage_seq,
              runOrd: resolveOrd(r.run),
              runSeq: r.run_seq,
            });
          }
          for (const r of m.child_rows) {
            const pKey = `${resolveOrd(r.owner)}\0${resolveOrd(r.parent)}`;
            let cmap = children.get(pKey);
            if (!cmap) {
              cmap = new Map();
              undoMapSet(children, pKey, cmap);
            }
            undoMapSet(cmap, resolveOrd(r.child_run), r.sequence);
          }
          for (const mv of m.run_moves) {
            const rOrd = resolveOrd(mv.run);
            const metaRec = runMeta.get(rOrd);
            if (metaRec) undoPropSet(metaRec, 'ref', { ...mv.next, fence: BigInt(mv.next.fence) });
          }
          for (const mv of m.lineage_moves) {
            const lOrd = resolveOrd(mv.lineage);
            const linRec = lineageMeta.get(lOrd);
            if (linRec) undoPropSet(linRec, 'ref', { ...mv.next });
          }
          for (const mv of m.relation_moves) {
            const pOrd = resolveOrd(mv.parent);
            let relRec = relations.get(pOrd);
            if (!relRec) {
              relRec = { ref: null, firstSeq: 1 };
              undoMapSet(relations, pOrd, relRec);
            }
            undoPropSet(relRec, 'ref', { ...mv.next });
          }
          dataVersion += 1;
          return { status: 'published' };
        };

        if (!hasLegacyData) return applyAfterV2(null);

        const fetches = [];
        const v2Runs = new Map();
        const v2Lineages = new Map();
        const v2Relations = new Map();
        const v2RunLineages = new Map();
        for (const rc of m.claims.runs) {
          if (rc.checked_v2) {
            fetches.push(
              maybeThen(legacyTransitions.loadRunPublicationHead(m.owner_scope, rc.run_id), (head) => {
                if (!head) {
                  v2Runs.set(rc.run_id, { exists: false, head: '', fence: 0n });
                } else {
                  const journalRec = typeof head.journal_record === 'string'
                    ? JSON.parse(head.journal_record)
                    : head.journal_record;
                  v2Runs.set(rc.run_id, {
                    exists: true,
                    head: journalRec.id,
                    fence: extractRunFenceBigInt(head.run_record),
                  });
                }
              }),
            );
          }
          if (rc.checked_run_lineage) {
            fetches.push(
              maybeThen(legacyTransitions.loadRunLineage(m.owner_scope, rc.run_id), (lin) => {
                if (!lin) {
                  v2RunLineages.set(rc.run_id, null);
                } else {
                  const linObj = typeof lin === 'string' ? JSON.parse(lin) : lin;
                  v2RunLineages.set(rc.run_id, linObj.lineage_id ?? null);
                }
              }),
            );
          }
        }
        for (const lc of m.claims.lineages) {
          if (!lc.checked_v2) continue;
          fetches.push(
            maybeThen(legacyTransitions.loadLineage(m.owner_scope, lc.lineage_id), (lin) => {
              if (!lin) {
                v2Lineages.set(lc.lineage_id, { exists: false, headId: '' });
              } else {
                const linObj = typeof lin === 'string' ? JSON.parse(lin) : lin;
                v2Lineages.set(lc.lineage_id, { exists: true, headId: linObj.id });
              }
            }),
          );
        }
        for (const relc of m.claims.relations) {
          if (!relc.checked_v2) continue;
          fetches.push(
            maybeThen(legacyTransitions.loadChildRelationHead(m.owner_scope, relc.parent_run_id), (rel) => {
              if (!rel) {
                v2Relations.set(relc.parent_run_id, { exists: false, epoch: 0 });
              } else {
                const relObj = typeof rel === 'string' ? JSON.parse(rel) : rel;
                v2Relations.set(relc.parent_run_id, { exists: true, epoch: Number(relObj.epoch ?? 0) });
              }
            }),
          );
        }
        return maybeResolveArray(fetches, () =>
          applyAfterV2({ runs: v2Runs, lineages: v2Lineages, relations: v2Relations, runLineages: v2RunLineages }));
      };

      const finishBatch = (results) => {
        const w = new V3WireWriter(MSG_KIND.COMMIT_BATCH_RES);
        w.writeRawBytes(JSON.stringify({ results }));
        return w.finish();
      };

      const runBatch = () => {
        batchUndo.length = 0;
        const savedProfileCount = profiles.length;
        const savedNextOwnerOrd = nextOwnerOrd;
        const savedNextRunOrd = nextRunOrd;
        const savedNextLineageOrd = nextLineageOrd;
        const savedDataVersion = dataVersion;
        const rollbackBatchOnError = (err) => {
          profiles.length = savedProfileCount;
          nextOwnerOrd = savedNextOwnerOrd;
          nextRunOrd = savedNextRunOrd;
          nextLineageOrd = savedNextLineageOrd;
          dataVersion = savedDataVersion;
          for (let i = batchUndo.length - 1; i >= 0; i--) batchUndo[i]();
          throw err;
        };
        try {
          // Persist batch-declared profiles before processing members.
          for (const p of meta.profiles ?? []) {
            if (p.profile_id < profiles.length) {
              const cur = profiles[p.profile_id];
              if (
                cur.container_version !== p.container_version ||
                cur.field_table_version !== p.field_table_version ||
                cur.codec_id !== p.codec_id ||
                cur.dictionary_id !== p.dictionary_id ||
                cur.window_log !== p.window_log ||
                cur.level !== p.level ||
                cur.restart_frame_k !== p.restart_frame_k
              ) {
                profiles.length = savedProfileCount;
                return wrapReply(finishBatch(meta.members.map(() => ({ status: 'ordinal_retry' }))));
              }
            } else if (p.profile_id === profiles.length) {
              profiles.push(p);
            } else {
              throw new Error(`commitBatch profile id ${p.profile_id} leaves a gap at ${profiles.length}`);
            }
          }

          const memberResults = [];
          const runSeq = (idx) => {
            if (idx >= meta.members.length) {
              if (!memberResults.some((r) => r.status === 'published')) {
                profiles.length = savedProfileCount;
              }
              return finishBatch(memberResults);
            }
            return maybeThen(processMember(meta.members[idx]), (res) => {
              memberResults.push(res);
              return runSeq(idx + 1);
            });
          };
          const out = wrapReply(runSeq(0));
          if (out && typeof out.then === 'function') {
            return out.then(undefined, rollbackBatchOnError);
          }
          return out;
        } catch (err) {
          rollbackBatchOnError(err);
        }
      };

      const trackActive = (promise) => {
        const sentinel = promise.then(
          () => { if (activeCommit === sentinel) activeCommit = null; },
          () => { if (activeCommit === sentinel) activeCommit = null; },
        );
        activeCommit = sentinel;
        return promise;
      };
      if (activeCommit !== null) {
        return trackActive(activeCommit.then(() => runBatch()));
      }
      let releaseSync = null;
      const syncGate = new Promise((resolve) => {
        releaseSync = resolve;
      });
      activeCommit = syncGate;
      let res;
      try {
        res = runBatch();
      } catch (err) {
        if (activeCommit === syncGate) activeCommit = null;
        releaseSync();
        throw err;
      }
      if (res && typeof res.then === 'function') {
        const sentinel = res.then(
          () => { if (activeCommit === sentinel) activeCommit = null; },
          () => { if (activeCommit === sentinel) activeCommit = null; },
        );
        if (activeCommit === syncGate) activeCommit = sentinel;
        sentinel.then(releaseSync, releaseSync);
        return res;
      }
      if (activeCommit === syncGate) activeCommit = null;
      releaseSync();
      return res;
    },
  };

  if (hasLegacyData) {
    for (const [k, v] of Object.entries(legacyTransitions)) {
      if (!(k in store) && typeof v === 'function') store[k] = v.bind(legacyTransitions);
    }
  }
  store[V3_FAULT_SYM] = {
    arm: (pt) => { armedFault = pt; },
    clear: () => { armedFault = null; },
    setDictionary: (id, bytes) => { dictionaries.set(Number(id), bytes instanceof Uint8Array ? bytes.slice() : new Uint8Array(bytes)); },
    profiles: () => profiles.slice(),
    dataVersion: () => dataVersion,
    sharedBlobStats: () => ({ blobs: sharedBlobs.size, edges: segmentBlobEdges.size }),
    tamperSharedBlobBody: (index, newBody = null) => {
      let i = 0;
      for (const row of sharedBlobs.values()) {
        if (i++ === index) {
          if (newBody == null) {
            const mutated = new Uint8Array(row.body);
            if (mutated.length > 0) mutated[mutated.length - 1] ^= 0xff;
            row.body = mutated;
          } else {
            row.body = new Uint8Array(newBody);
          }
          return true;
        }
      }
      return false;
    },
    eraseSegmentBlobEdge: (index) => {
      let i = 0;
      for (const k of segmentBlobEdges) {
        if (i++ === index) {
          segmentBlobEdges.delete(k);
          return true;
        }
      }
      return false;
    },
  };
  return store;
}

export function setBinaryMemoryNextFault(stores, point) {
  const ctl = stores?.transitions?.[V3_FAULT_SYM];
  if (ctl) ctl.arm(point);
}

export function clearBinaryMemoryFault(stores) {
  const ctl = stores?.transitions?.[V3_FAULT_SYM];
  if (ctl) ctl.clear();
}

export function getBinaryMemoryController(stores) {
  return stores?.transitions?.[V3_FAULT_SYM] ?? null;
}

/**
 * Opens reference Format v3 stores (`transitions` implementing `contractVersion: 3`, paired with in-memory
 * `programs`, `grants`, `fragments`, `modules`, and `checkpoints`). Pass `{ hasLegacyData: true }` or `{ legacyTransitions }`
 * to exercise mixed v2 -> v3 lazy seeding while keeping v2 heads intact.
 */
export function binaryMemoryStores(module, options = {}) {
  const base = memoryStores(module, options.set !== undefined ? { set: options.set } : {});
  const hasLegacyData = options.hasLegacyData ?? Boolean(options.legacyTransitions);
  const legacyTransitions = hasLegacyData ? (options.legacyTransitions ?? base.transitions) : null;
  const v3Transitions = createMemoryV3TransitionStore({
    ...options,
    hasLegacyData,
    legacyTransitions,
  });
  const stores = {
    transitions: v3Transitions,
    programs: base.programs,
    grants: base.grants,
    fragments: base.fragments,
    modules: base.modules,
  };
  Object.defineProperty(stores, 'checkpoints', { value: base.checkpoints });
  Object.defineProperty(stores, 'set', { value: base.set });
  Object.defineProperty(stores, 'release', { value: base.release });
  Object.defineProperty(stores, 'close', { value: base.close });
  if (hasLegacyData) Object.defineProperty(stores, 'legacyTransitions', { value: legacyTransitions });
  return stores;
}
