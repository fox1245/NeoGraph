// NeoGraph for a JavaScript host (#535): compile a graph from JSON and run it, with model calls sent through the
// host's `fetch`. The graph engine is the WebAssembly module `neograph_module.mjs` + `neograph_module.wasm` (built by
// CMake with NEOGRAPH_BUILD_WASM_JS=ON); this file is the whole JavaScript API around it. It runs in Node 22+, in a
// browser and in a Worker, on the one thread of the host's event loop: nothing blocks, and a run is a Promise.
//
//   import { load } from './neograph.mjs';
//   const neograph = await load();                       // Workers: load({ wasmModule })
//   const result = await neograph.run({
//     graph: { channels: { messages: { reducer: 'append' } },
//              nodes: { llm: { type: 'llm_call' } },
//              edges: [{ from: '__start__', to: 'llm' }, { from: 'llm', to: '__end__' }] },
//     provider: { baseUrl: 'https://api.example.com', path: '/v1/chat/completions',
//                 apiKey: env.API_KEY, model: 'a-model' },
//     input: { messages: [{ role: 'user', content: 'Hello' }] },
//     onEvent: (event) => console.log(event),            // optional: streams the run
//   });
//   console.log(result.text);
//
// The API key is a run-time value of `provider`; it is not in the module. Model calls use `globalThis.fetch`.
//
// A Program (a control source that runs graphs, with approvals, forks and a record of every run) has its own surface:
//
//   const programs = neograph.programs({ provider: { baseUrl, path, apiKey, model } });
//   const version = await programs.admit({ javascript: SOURCE });     // compile and admit
//   const run = programs.start(version, { input, onEvent });          // a ProgramRun
//   const paused = await run.result;                                  // status 'interrupted', with paused.interrupt
//   const done = await run.resume({ decision: 'approved' }).result;   // or run.fork(...), run.cancel()
//
// Its stores are in memory unless `stores` gives the five stores of the host (see README.md).

import createModule from './neograph_module.mjs';
import {
  installStoreBridge, registerStores, registerSynthesisValidator, releaseStores,
  memoryStores, binaryMemoryStores, sqliteStores,
} from './stores.mjs';
import { createPgliteStores } from './pglite_stores.mjs';

/** Raised inside a JS custom node or JS async tool to pause execution cleanly at a HITL interrupt. */
export class GraphInterrupt extends Error {
  /**
   * @param {unknown} value structured payload surfaced on `result.interrupt.value`
   * @param {string} [reason] human-readable interrupt reason
   */
  constructor(value, reason = 'interrupted') {
    super(reason);
    this.name = 'GraphInterrupt';
    this.reason = reason;
    this.value = value ?? null;
  }
}

/** A failed run or an invalid graph or provider. */
export class NeoGraphError extends Error {
  /**
   * @param {{type?: string, message?: string, kind?: string, reason?: string, http_status?: number}} detail
   *   `type` is "provider" (the model call failed: `kind`, `reason` and `httpStatus` say how), "cancelled", "error" (an
   *   invalid graph or provider, or a failure in a node), or, for a Program, "compile" or "admission" (the source was
   *   refused: `diagnostics` lists why), "program" (a runtime refusal with its `code`) and "refused" (a call that the host
   *   loop cannot wait for). "cancelled" is also a resume or a fork that was cancelled before it was sent.
   */
  constructor(detail) {
    super(detail.message ?? 'NeoGraph failed');
    this.name = 'NeoGraphError';
    this.type = detail.type ?? 'error';
    if (detail.kind !== undefined) this.kind = detail.kind;
    if (detail.reason) this.reason = detail.reason;
    if (detail.http_status) this.httpStatus = detail.http_status;
    // A Program: its diagnostic code, the list of diagnostics of a compile or admission refusal, and the witness.
    if (detail.code) this.code = detail.code;
    if (detail.diagnostics) this.diagnostics = detail.diagnostics;
    if (detail.witness !== undefined) this.witness = detail.witness;
    if (detail.invocationId !== undefined) this.invocationId = detail.invocationId;
    if (detail.state !== undefined) this.state = detail.state;
    if (detail.node !== undefined) this.node = detail.node;
  }
}

// The SDK descriptor of a provider: the family of the wire protocol, the origin and the routes. A caller can pass
// `provider.descriptor` as the SDK defines it; `family`, `baseUrl` and `path` build the common one.
function descriptorOf(provider) {
  if (provider.descriptor) return provider.descriptor;
  if (!provider.baseUrl || !provider.path) {
    throw new NeoGraphError({ message: 'provider needs a descriptor, or a baseUrl and a path' });
  }
  const paths = provider.paths ?? { buffered: provider.path, streaming: provider.path };
  return {
    descriptor_version: 1,
    revision: 1,
    id: provider.id ?? 'neograph-js',
    family: provider.family ?? 'openai.chat',
    connection: { base_url: provider.baseUrl, paths },
  };
}

function providerJson(provider) {
  if (!provider) return '';
  const { apiKey, model, instructions, maxOutputTokens, temperature, catalogue, policyBundle, policyBundleSha256 } = provider;
  return JSON.stringify({
    descriptor: descriptorOf(provider),
    api_key: apiKey ?? '',
    model: model ?? '',
    ...(catalogue !== undefined && { catalogue }),
    ...(policyBundle !== undefined && { policy_bundle: policyBundle }),
    ...(policyBundleSha256 !== undefined && { policy_bundle_sha256: policyBundleSha256 }),
    ...(instructions !== undefined && { instructions }),
    ...(maxOutputTokens !== undefined && { max_output_tokens: maxOutputTokens }),
    ...(temperature !== undefined && { temperature }),
  });
}

function isThenable(value) {
  return value !== null && (typeof value === 'object' || typeof value === 'function') && typeof value.then === 'function';
}

function describeCbError(error) {
  if (error instanceof GraphInterrupt) {
    return {
      kind: 'interrupt',
      message: error.reason || error.message || 'interrupted',
      detail: error.value === undefined ? null : error.value,
    };
  }
  const message = error instanceof Error ? error.message : String(error ?? 'callback failed');
  if (error?.name === 'AbortError' || error?.kind === 'cancelled') {
    return { kind: 'cancelled', message };
  }
  if (error?.kind === 'rejected') {
    return { kind: 'rejected', message };
  }
  if (error?.kind === 'node_failure' && typeof error?.code === 'string') {
    return {
      kind: 'node_failure',
      message,
      detail: { code: error.code, ...(error.retryable !== undefined && { retryable: !!error.retryable }) },
    };
  }
  return { kind: 'error', message };
}

function safeDetailJson(detail) {
  if (detail === undefined) return '';
  try {
    return JSON.stringify(detail) ?? '';
  } catch {
    return JSON.stringify({ nonSerializable: true, summary: String(detail) });
  }
}

function encodeCbJson(value) {
  const normalized = value === undefined ? null : value;
  const text = JSON.stringify(normalized);
  if (text === undefined) throw new TypeError('callback result is not JSON serializable');
  return text;
}

function withCbCString(module, text, use) {
  const size = module.lengthBytesUTF8(text) + 1;
  const ptr = module._ng_cb_alloc(size);
  module.stringToUTF8(text, ptr, size);
  try {
    return use(ptr);
  } finally {
    module._ng_free(ptr);
  }
}

function installCallbackBridge(module) {
  if (module.ngCbState) return module.ngCbState;
  const state = { bundles: new Map(), last: 0 };
  module.ngCbState = state;
  module.ngCbReply = '';

  module.ngCbInvoke = (bundleHandle, kind, name, payloadJson, callId) => {
    const bundle = state.bundles.get(bundleHandle);
    if (!bundle) {
      module.ngCbReply = JSON.stringify({ kind: 'error', message: `no callback bundle under id ${bundleHandle}` });
      return 1;
    }
    let fn;
    if (kind === 'reducer') fn = bundle.reducers.get(name);
    else if (kind === 'condition') fn = bundle.conditions.get(name);
    else if (kind === 'node') fn = bundle.nodes.get(name);
    else if (kind === 'tool') fn = bundle.tools.get(name);
    else if (kind === 'tool_gate') fn = bundle.toolGate;
    else if (kind === 'hook') fn = bundle.hooks.get(name);
    if (typeof fn !== 'function') {
      module.ngCbReply = JSON.stringify({ kind: 'error', message: `missing JS ${kind} callback: ${name}` });
      return 1;
    }
    try {
      const payload = payloadJson ? JSON.parse(payloadJson) : null;
      let out;
      if (kind === 'reducer') out = fn(payload.current, payload.incoming);
      else if (kind === 'condition') out = fn(payload.state);
      else if (kind === 'node') {
        out = fn({
          state: payload.state,
          config: payload.config,
          ctx: payload.context,
          nodeName: payload.nodeName,
          nodeType: payload.nodeType,
        });
      } else if (kind === 'tool') out = fn(payload.args, payload.context);
      else if (kind === 'tool_gate') out = fn(payload.call, payload.context);
      else out = fn(payload);

      if (isThenable(out)) {
        if (callId === 0) return 2;
        Promise.resolve(out).then(
          (res) => {
            try {
              const encoded = encodeCbJson(res);
              withCbCString(module, encoded, (ptr) => module._ng_cb_resolve(callId, ptr));
            } catch (encErr) {
              const d = describeCbError(encErr);
              withCbCString(module, d.kind, (kPtr) =>
                withCbCString(module, d.message, (mPtr) =>
                  withCbCString(module, '', (dPtr) => module._ng_cb_reject(callId, kPtr, mPtr, dPtr))));
            }
          },
          (err) => {
            const d = describeCbError(err);
            const detailStr = safeDetailJson(d.detail);
            withCbCString(module, d.kind, (kPtr) =>
              withCbCString(module, d.message, (mPtr) =>
                withCbCString(module, detailStr, (dPtr) => module._ng_cb_reject(callId, kPtr, mPtr, dPtr))));
          },
        );
        return 2;
      }
      module.ngCbReply = encodeCbJson(out);
      return 0;
    } catch (error) {
      const d = describeCbError(error);
      const reply = { kind: d.kind, message: d.message };
      if (d.detail !== undefined) {
        try {
          reply.detail = JSON.parse(safeDetailJson(d.detail));
        } catch {
          reply.detail = { nonSerializable: true, summary: String(d.detail) };
        }
      }
      module.ngCbReply = JSON.stringify(reply);
      return 1;
    }
  };

  module.ngCbRelease = (bundleHandle) => {
    state.bundles.delete(bundleHandle);
  };
  return state;
}

function registerCallbackBundle(module, spec = {}) {
  const { nodes, tools, reducers, conditions, toolGate, hooks } = spec;
  const nodesMap = new Map();
  const nodeMeta = [];
  if (nodes) {
    const entries = nodes instanceof Map ? nodes.entries() : Object.entries(nodes);
    for (const [name, item] of entries) {
      const fn = typeof item === 'function' ? item : item?.run;
      if (typeof fn !== 'function') {
        throw new NeoGraphError({ message: `nodes.${name} must be a function or { run: function }` });
      }
      nodesMap.set(name, fn);
      nodeMeta.push({
        name,
        ...(typeof item === 'object' && item !== null && item.configSchema !== undefined && { configSchema: item.configSchema }),
        ...(typeof item === 'object' && item !== null && item.declaredEffects !== undefined && { declaredEffects: item.declaredEffects }),
        ...(typeof item === 'object' && item !== null && item.version !== undefined && { version: item.version }),
        ...(typeof item === 'object' && item !== null && item.digest !== undefined && { digest: item.digest }),
      });
    }
  }

  const toolsMap = new Map();
  const toolMeta = [];
  if (tools) {
    const list = Array.isArray(tools)
      ? tools
      : (tools instanceof Map ? Array.from(tools.entries()) : Object.entries(tools)).map(([name, val]) =>
          typeof val === 'function' ? { name, execute: val } : { name, ...val });
    for (const item of list) {
      if (!item || typeof item.name !== 'string' || typeof item.execute !== 'function') {
        throw new NeoGraphError({ message: 'each tool must provide { name: string, execute: function }' });
      }
      toolsMap.set(item.name, item.execute);
      toolMeta.push({
        name: item.name,
        description: item.description ?? '',
        parameters: item.parameters ?? { type: 'object' },
        ...(item.strict !== undefined && { strict: item.strict }),
        ...(item.version !== undefined && { version: item.version }),
        ...(item.digest !== undefined && { digest: item.digest }),
      });
    }
  }

  const reducersMap = new Map();
  const reducerNames = [];
  if (reducers) {
    const entries = reducers instanceof Map ? reducers.entries() : Object.entries(reducers);
    for (const [name, fn] of entries) {
      if (typeof fn !== 'function') throw new NeoGraphError({ message: `reducers.${name} must be a function` });
      reducersMap.set(name, fn);
      reducerNames.push(name);
    }
  }

  const conditionsMap = new Map();
  const conditionNames = [];
  if (conditions) {
    const entries = conditions instanceof Map ? conditions.entries() : Object.entries(conditions);
    for (const [name, fn] of entries) {
      if (typeof fn !== 'function') throw new NeoGraphError({ message: `conditions.${name} must be a function` });
      conditionsMap.set(name, fn);
      conditionNames.push(name);
    }
  }

  if (toolGate !== undefined && toolGate !== null && typeof toolGate !== 'function') {
    throw new NeoGraphError({ message: 'toolGate must be a function' });
  }

  const hooksMap = new Map();
  const hookMeta = [];
  if (Array.isArray(hooks)) {
    hooks.forEach((item, index) => {
      if (!item || typeof item.run !== 'function' || typeof item.phase !== 'string') {
        throw new NeoGraphError({ message: 'each hook must provide { phase: string, run: function }' });
      }
      const target = item.target ?? item.id ?? `hook_${index}`;
      if (hooksMap.has(target)) {
        throw new NeoGraphError({ message: `duplicate hook target: ${target}` });
      }
      hooksMap.set(target, item.run);
      hookMeta.push({
        target,
        phase: item.phase,
        ...(item.priority !== undefined && { priority: item.priority }),
        ...(item.blocking !== undefined && { blocking: item.blocking }),
        ...(item.failureMode !== undefined && { failureMode: item.failureMode }),
        ...(item.effect !== undefined && { effect: item.effect }),
        ...(item.timeoutMs !== undefined && { timeoutMs: item.timeoutMs }),
      });
    });
  }

  const hasAny =
    nodeMeta.length > 0 || toolMeta.length > 0 || reducerNames.length > 0 ||
    conditionNames.length > 0 || typeof toolGate === 'function' || hookMeta.length > 0;
  let bundleHandle = 0;
  if (hasAny) {
    const state = installCallbackBridge(module);
    bundleHandle = ++state.last;
    state.bundles.set(bundleHandle, {
      nodes: nodesMap,
      tools: toolsMap,
      reducers: reducersMap,
      conditions: conditionsMap,
      toolGate: toolGate ?? null,
      hooks: hooksMap,
    });
  }
  return {
    bundleHandle,
    metadata: {
      ...(nodeMeta.length > 0 && { nodes: nodeMeta }),
      ...(toolMeta.length > 0 && { tools: toolMeta }),
      ...(reducerNames.length > 0 && { reducers: reducerNames }),
      ...(conditionNames.length > 0 && { conditions: conditionNames }),
      ...(typeof toolGate === 'function' && { hasToolGate: true }),
      ...(hookMeta.length > 0 && { hooks: hookMeta }),
    },
  };
}

/**
 * Loads the module. In Node and in a browser it finds `neograph_module.wasm` beside `neograph_module.mjs`. A Worker
 * cannot compile bytes at run time: pass the `WebAssembly.Module` its bundler imports as `wasmModule`.
 *
 * @param {{wasmModule?: WebAssembly.Module, wasmBinary?: ArrayBuffer | Uint8Array, locateFile?: (name: string, dir: string) => string}} [options]
 */
export async function load(options = {}) {
  const pending = new Map(); // run id -> { resolve, reject, onEvent }
  const programCalls = new Map(); // call id -> { resolve, reject, onEvent, failure, stop }
  let lastProgramCall = 0;
  const module = await createModule({
    ...(options.wasmBinary && { wasmBinary: options.wasmBinary }),
    ...(options.locateFile && { locateFile: options.locateFile }),
    ...(options.wasmModule && {
      instantiateWasm(imports, done) {
        WebAssembly.instantiate(options.wasmModule, imports).then((instance) => done(instance, options.wasmModule));
        return {};
      },
    }),
    // Called from inside the engine's turn. A JavaScript exception thrown across it would leave the engine half-way
    // through that turn, so an error from `onEvent` stops the run instead and is the run's rejection.
    ngOnEvent(run, text) {
      const call = pending.get(run);
      if (!call?.onEvent || call.failure) return;
      try {
        call.onEvent(JSON.parse(text));
      } catch (error) {
        call.failure = { error };
        module._ng_cancel(run);
      }
    },
    ngOnDone(run, text) {
      const call = pending.get(run);
      if (!call) return;
      pending.delete(run);
      if (call.failure) return call.reject(call.failure.error);
      const outcome = JSON.parse(text);
      if (outcome.ok) call.resolve(outcome.result);
      else call.reject(new NeoGraphError(outcome.error));
    },
    // The same two, for the calls of a Programs object. An error from `onEvent` cancels the run it watches.
    ngProgramEvent(callId, text) {
      const call = programCalls.get(callId);
      if (!call?.onEvent || call.failure) return;
      try {
        call.onEvent(JSON.parse(text));
      } catch (error) {
        call.failure = { error };
        call.stop?.();
      }
    },
    ngProgramDone(callId, text) {
      const call = programCalls.get(callId);
      if (!call) return;
      programCalls.delete(callId);
      if (call.failure) return call.reject(call.failure.error);
      const outcome = JSON.parse(text);
      if (outcome.ok) call.resolve(outcome.result);
      else call.reject(new NeoGraphError(outcome.error));
    },
  });

  // A module with Program support also has the bridge to the host's stores (wasm/stores.mjs). The registration of a stores
  // object ends when the module has dropped the last store made from it.
  const hasStores = typeof module._ng_store_alloc === 'function';
  if (hasStores || typeof module._ng_programs_set_synthesis_validator === 'function') {
    installStoreBridge(module);
    module.ngProgramsStoresFree = (handle) => releaseStores(module, handle);
  }
  if (typeof module._ng_cb_alloc === 'function') {
    installCallbackBridge(module);
  }

  // The module reads a string from memory it owns; the string is freed once the call returns.
  const withString = (text, call) => {
    const size = module.lengthBytesUTF8(text) + 1;
    const pointer = module._ng_alloc(size);
    module.stringToUTF8(text, pointer, size);
    try {
      return call(pointer);
    } finally {
      module._ng_free(pointer);
    }
  };
  const lastError = () => module.UTF8ToString(module._ng_error());
  let lastRun = 0;

  /** A compiled graph with its provider. */
  class Graph {
    #handle;
    constructor(handle) {
      this.#handle = handle;
    }

    /**
     * Runs the graph once. Resolves with `{ status, text, output, trace, usage }`: `output` is the final state
     * (`output.channels.<name>.value`), `text` the last assistant message. Rejects with a NeoGraphError.
     *
     * @param {object} input The initial channel writes. `messages` is the conversation, as `{ role, content }`.
     * @param {{onEvent?: (event: {type: string, node: string, data: unknown}) => void, signal?: AbortSignal, timeoutMs?: number}} [run]
     *   `onEvent` streams the run: the model is called in streaming mode and every graph event, with the
     *   `llm_token` events of the reply, arrives in order before the Promise resolves. If it throws, the run is
     *   cancelled and rejects with that error. `signal` aborts the run.
     */
    run(input, run = {}) {
      if (this.#handle === 0) return Promise.reject(new NeoGraphError({ message: 'the graph is released' }));
      const { onEvent, signal, timeoutMs = 0, threadId, resumeIfExists } = run;
      if (signal?.aborted) return Promise.reject(new NeoGraphError({ type: 'cancelled', message: 'the run was aborted' }));
      const id = ++lastRun;
      const useV2 = typeof module._ng_run_v2 === 'function' && (threadId !== undefined || resumeIfExists !== undefined);
      return new Promise((resolve, reject) => {
        pending.set(id, { resolve, reject, onEvent });
        const started = withString(JSON.stringify(input ?? {}), (text) => {
          if (!useV2) return module._ng_run(this.#handle, id, text, onEvent ? 1 : 0, timeoutMs);
          const optsText = JSON.stringify({
            ...(threadId !== undefined && { threadId }),
            ...(resumeIfExists !== undefined && { resumeIfExists: !!resumeIfExists }),
          });
          return withString(optsText, (optsPtr) =>
            module._ng_run_v2(this.#handle, id, text, optsPtr, onEvent ? 1 : 0, timeoutMs));
        });
        if (started !== 0) {
          pending.delete(id);
          reject(new NeoGraphError({ message: lastError() }));
          return;
        }
        signal?.addEventListener('abort', () => module._ng_cancel(id), { once: true });
      });
    }

    /**
     * Resumes an interrupted graph thread from its latest checkpoint (or `options.checkpointId`).
     * @param {string | {threadId: string, value?: unknown, checkpointId?: string, interruptId?: string, onEvent?: Function, signal?: AbortSignal, timeoutMs?: number}} threadOrOptions
     * @param {unknown} [resumeValue]
     * @param {{checkpointId?: string, interruptId?: string, onEvent?: Function, signal?: AbortSignal, timeoutMs?: number}} [maybeOptions]
     */
    resume(threadOrOptions, resumeValue, maybeOptions = {}) {
      if (this.#handle === 0) return Promise.reject(new NeoGraphError({ message: 'the graph is released' }));
      const opts = typeof threadOrOptions === 'string'
        ? { ...maybeOptions, threadId: threadOrOptions, value: resumeValue }
        : (threadOrOptions ?? {});
      const { threadId, value, checkpointId, interruptId, onEvent, signal, timeoutMs = 0 } = opts;
      if (typeof threadId !== 'string' || threadId === '') {
        return Promise.reject(new NeoGraphError({ message: 'resume() needs a non-empty threadId' }));
      }
      if (signal?.aborted) return Promise.reject(new NeoGraphError({ type: 'cancelled', message: 'the run was aborted' }));
      const id = ++lastRun;
      return new Promise((resolve, reject) => {
        pending.set(id, { resolve, reject, onEvent });
        const payload = JSON.stringify({
          threadId,
          value: value === undefined ? null : value,
          ...(checkpointId !== undefined && { checkpointId }),
          ...(interruptId !== undefined && { interruptId }),
        });
        const started = withString(payload, (optsPtr) =>
          module._ng_resume(this.#handle, id, optsPtr, onEvent ? 1 : 0, timeoutMs));
        if (started !== 0) {
          pending.delete(id);
          reject(new NeoGraphError({ message: lastError() }));
          return;
        }
        signal?.addEventListener('abort', () => module._ng_cancel(id), { once: true });
      });
    }

    /** Reads the latest checkpoint summary for `threadId`, or `null` if none exists. */
    getState(threadId) {
      if (this.#handle === 0) return Promise.reject(new NeoGraphError({ message: 'the graph is released' }));
      if (typeof threadId !== 'string' || threadId === '') {
        return Promise.reject(new NeoGraphError({ message: 'getState() needs a non-empty threadId' }));
      }
      const id = ++lastRun;
      return new Promise((resolve, reject) => {
        pending.set(id, { resolve, reject });
        const started = withString(threadId, (tidPtr) => module._ng_graph_get_state(this.#handle, id, tidPtr));
        if (started !== 0) {
          pending.delete(id);
          reject(new NeoGraphError({ message: lastError() }));
        }
      });
    }

    /** Lists checkpoint history for `threadId`, newest first. */
    getStateHistory(threadId, limit = 100) {
      if (this.#handle === 0) return Promise.reject(new NeoGraphError({ message: 'the graph is released' }));
      if (typeof threadId !== 'string' || threadId === '') {
        return Promise.reject(new NeoGraphError({ message: 'getStateHistory() needs a non-empty threadId' }));
      }
      const id = ++lastRun;
      return new Promise((resolve, reject) => {
        pending.set(id, { resolve, reject });
        const started = withString(threadId, (tidPtr) =>
          module._ng_graph_get_state_history(this.#handle, id, tidPtr, limit));
        if (started !== 0) {
          pending.delete(id);
          reject(new NeoGraphError({ message: lastError() }));
        }
      });
    }

    /** Forks `sourceThreadId` (latest or `options.checkpointId`) into `newThreadId`. */
    fork(sourceThreadId, newThreadId, options = {}) {
      if (this.#handle === 0) return Promise.reject(new NeoGraphError({ message: 'the graph is released' }));
      const id = ++lastRun;
      return new Promise((resolve, reject) => {
        pending.set(id, { resolve, reject });
        const payload = JSON.stringify({
          sourceThreadId,
          newThreadId,
          ...(options.checkpointId !== undefined && { checkpointId: options.checkpointId }),
        });
        const started = withString(payload, (optsPtr) => module._ng_graph_fork(this.#handle, id, optsPtr));
        if (started !== 0) {
          pending.delete(id);
          reject(new NeoGraphError({ message: lastError() }));
        }
      });
    }

    /** Frees the graph. A run in flight finishes first. */
    release() {
      if (this.#handle !== 0) module._ng_release(this.#handle);
      this.#handle = 0;
    }
  }

  // ---- Programs ----

  const newRunId = () => {
    const bytes = new Uint8Array(16);
    globalThis.crypto.getRandomValues(bytes);
    return `run-${Array.from(bytes, (byte) => byte.toString(16).padStart(2, '0')).join('')}`;
  };

  // Starts one call of a Programs object. The outcome arrives through ngProgramDone, in a later turn of the event loop.
  // `controls.onEvent` watches the run's events; `controls.stop` cancels the run when it throws.
  function invoke(host, start, controls = {}) {
    if (host.released) return Promise.reject(new NeoGraphError({ message: 'the Programs object is released' }));
    const callId = ++lastProgramCall;
    return new Promise((resolve, reject) => {
      programCalls.set(callId, { resolve, reject, onEvent: controls.onEvent, stop: controls.stop });
      let failed = null;
      try {
        if (start(callId) !== 0) failed = new NeoGraphError({ message: lastError() });
      } catch (error) {
        // The call could not even be written (a value that is not JSON, for one).
        failed = error instanceof NeoGraphError ? error : new NeoGraphError({ message: String(error?.message ?? error) });
      }
      if (failed) {
        programCalls.delete(callId);
        reject(failed);
      }
    });
  }

  const sendJson = (host, fn, payload, controls) =>
    invoke(host, (callId) => withString(JSON.stringify(payload), (text) => fn(host.handle, callId, text)), controls);

  const withdrawn = (what) => new NeoGraphError({ type: 'cancelled', message: `the ${what} was cancelled before it was sent` });

  /**
   * One run of a Program, from its start to the point where it ends or waits for an answer. A run that ends in an
   * interrupt is resumed or forked, which gives another ProgramRun.
   */
  class ProgramRun {
    #host;
    #id;
    #versionId;
    #result;
    #sent = false;
    #withdrawn = false;
    #settled = false;

    /**
     * @param {object} host
     * @param {string} id
     * @param {string} versionId
     * @param {(send: (fn: Function, payload: object) => Promise<object>) => Promise<object>} plan makes the call, through
     *   `send`, when its turn comes (a resume or a fork waits for the result of the run it continues)
     * @param {{onEvent?: Function, signal?: AbortSignal, what?: string}} options
     */
    constructor(host, id, versionId, plan, { onEvent, signal, what = 'run' } = {}) {
      this.#host = host;
      this.#id = id;
      this.#versionId = versionId;
      const send = (fn, payload) => {
        if (this.#withdrawn) return Promise.reject(withdrawn(what));
        this.#sent = true;
        return sendJson(host, fn, { ...payload, stream: !!onEvent },
          { onEvent, stop: () => this.cancel().catch(() => {}) });
      };
      if (signal?.aborted) this.#withdrawn = true;
      this.#result = plan(send);
      // A call that fails is reported by `result` to whoever reads it. A host that watches the run through `onEvent` and
      // never reads it must not crash on an unhandled rejection.
      this.#result.catch(() => {});
      const settle = () => { this.#settled = true; };
      this.#result.then(settle, settle);
      if (signal && !signal.aborted) {
        const abort = () => this.cancel().catch(() => {});
        signal.addEventListener('abort', abort, { once: true });
        const settled = () => signal.removeEventListener('abort', abort);
        this.#result.then(settled, settled);
      }
    }

    /** The run's identity. A resumed run keeps it; a fork has its own. */
    get id() {
      return this.#id;
    }

    /** The version of the Program this run executes. */
    get versionId() {
      return this.#versionId;
    }

    /**
     * Resolves when the run ends or waits for an answer: `{ status, output, interrupt?, failure?, usage, ... }`. A run that
     * fails or is cancelled still resolves, with that status; it rejects only when the call itself could not be made.
     */
    get result() {
      return this.#result;
    }

    #interrupted(result) {
      if (result.status !== 'interrupted' || !result.interrupt?.pendingId || !result.checkpointId) {
        throw new NeoGraphError({ message: `the run ${this.#id} is not waiting for an answer` });
      }
      return result;
    }

    /**
     * Answers the interrupt the run is waiting at and continues it. The new ProgramRun has the same id.
     * @param {unknown} value what the interrupted node receives
     * @param {{onEvent?: (event: object) => void, signal?: AbortSignal}} [options]
     */
    resume(value, options = {}) {
      const previous = this.#result;
      const id = this.#id;
      return new ProgramRun(this.#host, id, this.#versionId, (send) => previous.then((paused) => {
        const waiting = this.#interrupted(paused);
        return send(module._ng_programs_resume, { runId: id, pendingId: waiting.interrupt.pendingId, value: value ?? null });
      }), { onEvent: options.onEvent, signal: options.signal, what: 'resume' });
    }

    /**
     * Reconciles a pending external effect (`paused.interrupt.kind === 'effect'`) and resumes the run.
     * @param {'completed' | 'failed' | 'unknown' | 'none'} resolution
     * @param {{result?: unknown, traceId?: string, onEvent?: (event: object) => void, signal?: AbortSignal}} [options]
     */
    reconcile(resolution, options = {}) {
      const previous = this.#result;
      const id = this.#id;
      return new ProgramRun(this.#host, id, this.#versionId, (send) => previous.then((paused) => {
        if ((paused.status !== 'interrupted' && paused.status !== 'ambiguous_effect') ||
            paused.interrupt?.kind !== 'effect' || !paused.interrupt?.pendingId) {
          throw new NeoGraphError({ message: `the run ${id} is not waiting on a pending effect reconciliation` });
        }
        return send(module._ng_programs_reconcile, {
          runId: id,
          pendingId: paused.interrupt.pendingId,
          resolution,
          ...(options.result !== undefined && { result: options.result }),
          ...(options.traceId !== undefined && { traceId: options.traceId }),
        });
      }), { onEvent: options.onEvent, signal: options.signal, what: 'reconcile' });
    }

    /**
     * Forks the run at the checkpoint it is waiting at, answering the interrupt in the fork. The paused run is not
     * touched and can still be resumed. The fork takes half of what the paused run has left of its budget, or what
     * `options.budget` asks for, which must leave the paused run some wall time and Core steps. Forks of one pause may be made
     * together: each reads what is left after the forks before it. A fork made again under the same `runId` is that fork.
     * @param {unknown} value what the interrupted node receives in the fork
     * @param {{input?: object, budget?: object, runId?: string, onEvent?: (event: object) => void, signal?: AbortSignal}} [options]
     */
    fork(value, options = {}) {
      const { input, budget, runId = newRunId() } = options;
      const previous = this.#result;
      const source = this.#id;
      const versionId = this.#versionId;
      return new ProgramRun(this.#host, runId, versionId, (send) => previous.then((paused) => {
        const waiting = this.#interrupted(paused);
        return send(module._ng_programs_fork, {
          runId: source, newRunId: runId, version: versionId, checkpointId: waiting.checkpointId,
          pendingId: waiting.interrupt.pendingId, value: value ?? null,
          ...(input !== undefined && { input }), ...(budget !== undefined && { budget }),
        });
      }), { onEvent: options.onEvent, signal: options.signal, what: 'fork' });
    }

    /**
     * Waits for the run to reach a held `ng.checkpoint(value)` handoff and resolves with
     * `{ runId, journalHead, coordinateId, entryId, value }`.
     */
    handoff() {
      return sendJson(this.#host, module._ng_programs_handoff, { runId: this.#id });
    }

    /**
     * Releases the held checkpoint handoff on this run so that execution continues past `ng.checkpoint(...)`.
     * Resolves with whether a held handoff was released.
     */
    releaseHandoff() {
      return invoke(this.#host, (callId) =>
        withString(this.#id, (text) => module._ng_programs_release_handoff(this.#host.handle, callId, text)));
    }

    /**
     * Replaces this run at its held checkpoint handoff with another admitted `version`, transferring its lineage and
     * remaining budget. Returns the replacement `ProgramRun`.
     * @param {string | {id: string}} version
     * @param {{input?: object, budget?: object, runId?: string, journalHead?: string, coordinateId?: string, entryId?: string, traceId?: string, onEvent?: (event: object) => void, signal?: AbortSignal}} [options]
     */
    replace(version, options = {}) {
      const { input, budget, runId = newRunId(), journalHead, coordinateId, entryId, traceId } = options;
      const versionId = typeof version === 'string' ? version : version?.id;
      if (typeof versionId !== 'string' || versionId === '') {
        throw new NeoGraphError({ message: 'replace() needs a version: what admit() resolved with, or its id' });
      }
      const source = this.#id;
      return new ProgramRun(this.#host, runId, versionId, (send) => send(module._ng_programs_replace, {
        runId: source, newRunId: runId, version: versionId,
        ...(input !== undefined && { input }), ...(budget !== undefined && { budget }),
        ...(journalHead !== undefined && { journalHead }),
        ...(coordinateId !== undefined && { coordinateId }),
        ...(entryId !== undefined && { entryId }),
        ...(traceId !== undefined && { traceId }),
      }), { onEvent: options.onEvent, signal: options.signal, what: 'replace' });
    }

    /**
     * Migrates a live root Core graph run at a safe point to another compatible admitted `version`. Returns the migrated
     * `ProgramRun`.
     * @param {string | {id: string}} version
     * @param {{runId?: string, semanticAdapter?: boolean, onEvent?: (event: object) => void, signal?: AbortSignal}} [options]
     */
    migrateGraph(version, options = {}) {
      const { runId = newRunId(), semanticAdapter } = options;
      const versionId = typeof version === 'string' ? version : version?.id;
      if (typeof versionId !== 'string' || versionId === '') {
        throw new NeoGraphError({ message: 'migrateGraph() needs a version: what admit() resolved with, or its id' });
      }
      const source = this.#id;
      return new ProgramRun(this.#host, runId, versionId, (send) => send(module._ng_programs_migrate_graph, {
        runId: source, newRunId: runId, version: versionId,
        ...(semanticAdapter !== undefined && { semanticAdapter }),
      }), { onEvent: options.onEvent, signal: options.signal, what: 'migrateGraph' });
    }

    /**
     * Compiles, admits and binds a synthesized child Program under `binding` while this parent run is held at a
     * checkpoint handoff.
     * @param {string | {binding?: string, bindingName?: string, source?: string | object, javascript?: string, document?: object, budget?: object}} bindingOrOptions
     * @param {string | object} [maybeSource]
     * @param {{budget?: object}} [maybeOptions]
     */
    synthesizeChild(bindingOrOptions, maybeSource, maybeOptions = {}) {
      let payload;
      if (typeof bindingOrOptions === 'string') {
        const source = typeof maybeSource === 'string' ? { javascript: maybeSource } : maybeSource;
        payload = { ...maybeOptions, runId: this.#id, binding: bindingOrOptions, source };
      } else {
        const { source, ...rest } = bindingOrOptions ?? {};
        payload = {
          ...rest,
          runId: this.#id,
          ...(source !== undefined && { source: typeof source === 'string' ? { javascript: source } : source }),
        };
      }
      return sendJson(this.#host, module._ng_programs_synthesize_child, payload);
    }

    /**
     * Cancels the run. Resolves with whether this call cancelled it (false when it had already ended). A resume or a fork
     * that has not been sent yet (it waits for the run it continues) is withdrawn instead, and its `result` rejects.
     */
    cancel() {
      if (!this.#sent) {
        const first = !this.#withdrawn && !this.#settled;
        this.#withdrawn = true;
        return Promise.resolve(first);
      }
      return invoke(this.#host, (callId) =>
        withString(this.#id, (text) => module._ng_programs_cancel(this.#host.handle, callId, text)));
    }
  }

  /** The Programs of one provider and one set of stores: compile and admit sources, start runs, read their results. */
  class Programs {
    #host;
    constructor(host) {
      this.#host = host;
    }

    /**
     * Compiles a Program from its source and admits it. Resolves with `{ id, bundleId, name }`. Rejects with a
     * NeoGraphError of type "compile" or "admission", whose `diagnostics` say why the source was refused.
     *
     * @param {string | {javascript: string, name?: string} | {document: object, name?: string}} source
     *   a string is the text of a JavaScript control source (`define()` builds the graph, `main(input)` yields commands)
     */
    admit(source) {
      const body = typeof source === 'string' ? { javascript: source } : source;
      return sendJson(this.#host, module._ng_programs_admit, body);
    }

    /**
     * Starts a run of an admitted version. Returns at once; `run.result` resolves when it ends or waits for an answer.
     *
     * @param {string | {id: string}} version
     * @param {{input?: object, budget?: object, runId?: string, onEvent?: (event: object) => void, signal?: AbortSignal}} [options]
     *   `budget` overrides members of the default run budget (`wallTimeMs`, `modelTokens`, `maxProgramOperations`, ...).
     *   `onEvent` receives the run's events in order; if it throws, the run is cancelled and its result rejects with
     *   that error. `signal` cancels the run; one that is aborted already means the run is not started.
     * @returns {ProgramRun}
     */
    start(version, options = {}) {
      const { input, budget, runId = newRunId() } = options;
      const versionId = typeof version === 'string' ? version : version?.id;
      if (typeof versionId !== 'string' || versionId === '') {
        throw new NeoGraphError({ message: 'start() needs a version: what admit() resolved with, or its id' });
      }
      return new ProgramRun(this.#host, runId, versionId, (send) => send(module._ng_programs_start, {
        version: versionId, runId, input: input ?? {}, ...(budget !== undefined && { budget }),
      }), { onEvent: options.onEvent, signal: options.signal });
    }

    /** Starts a run and resolves with its result: `start(version, options).result`. */
    run(version, options) {
      return this.start(version, options).result;
    }

    /** Reconciles an interrupted run's pending effect directly by run id / handle and `pendingId`. */
    reconcile(run, options = {}) {
      const runId = typeof run === 'string' ? run : run?.id;
      const versionId = typeof run === 'object' && run?.versionId ? run.versionId : (options.versionId ?? 'reconcile');
      if (typeof runId !== 'string' || runId === '') {
        throw new NeoGraphError({ message: 'reconcile() needs a run or runId' });
      }
      if (typeof options.pendingId !== 'string' || options.pendingId === '') {
        throw new NeoGraphError({ message: 'reconcile() needs options.pendingId' });
      }
      return new ProgramRun(this.#host, runId, versionId, (send) => send(module._ng_programs_reconcile, {
        runId,
        pendingId: options.pendingId,
        resolution: options.resolution,
        ...(options.result !== undefined && { result: options.result }),
        ...(options.traceId !== undefined && { traceId: options.traceId }),
      }), { onEvent: options.onEvent, signal: options.signal, what: 'reconcile' });
    }

    /** Admits a durable Core tool grant for a Program run before dispatching granted tools. */
    grantTool(options) {
      const versionId = typeof options?.version === 'string'
        ? options.version
        : (options?.version?.id ?? options?.versionId);
      const runId = typeof options?.run === 'string'
        ? options.run
        : (options?.run?.id ?? options?.runId);
      return sendJson(this.#host, module._ng_programs_grant_tool, {
        versionId,
        runId,
        ...(options?.operationId !== undefined && { operationId: options.operationId }),
        ...(options?.attempt !== undefined && { attempt: options.attempt }),
        ...(options?.grantId !== undefined && { grantId: options.grantId }),
        ...(options?.bindingFingerprint !== undefined && { bindingFingerprint: options.bindingFingerprint }),
      });
    }

    /** Permanently revokes an admitted Core tool grant. */
    revokeToolGrant(options) {
      const versionId = typeof options?.version === 'string'
        ? options.version
        : (options?.version?.id ?? options?.versionId);
      const runId = typeof options?.run === 'string'
        ? options.run
        : (options?.run?.id ?? options?.runId);
      return sendJson(this.#host, module._ng_programs_revoke_tool_grant, {
        versionId,
        runId,
        ...(options?.operationId !== undefined && { operationId: options.operationId }),
        ...(options?.attempt !== undefined && { attempt: options.attempt }),
        ...(options?.bindingFingerprint !== undefined && { bindingFingerprint: options.bindingFingerprint }),
      });
    }

    /** Waits for `run` to reach a held checkpoint handoff and resolves with `{ runId, journalHead, coordinateId, entryId, value }`. */
    handoff(run) {
      const runId = typeof run === 'string' ? run : run?.id;
      return sendJson(this.#host, module._ng_programs_handoff, { runId });
    }

    /** Releases a held checkpoint handoff on `run` so that execution continues. */
    releaseHandoff(run) {
      const runId = typeof run === 'string' ? run : run?.id;
      return invoke(this.#host, (callId) =>
        withString(runId, (text) => module._ng_programs_release_handoff(this.#host.handle, callId, text)));
    }

    /** Replaces `run` at its held checkpoint handoff with another admitted `version`. */
    replace(run, version, options = {}) {
      const source = typeof run === 'string' ? run : run?.id;
      const { input, budget, runId = newRunId(), journalHead, coordinateId, entryId, traceId } = options;
      const versionId = typeof version === 'string' ? version : version?.id;
      if (typeof versionId !== 'string' || versionId === '') {
        throw new NeoGraphError({ message: 'replace() needs a version: what admit() resolved with, or its id' });
      }
      return new ProgramRun(this.#host, runId, versionId, (send) => send(module._ng_programs_replace, {
        runId: source, newRunId: runId, version: versionId,
        ...(input !== undefined && { input }), ...(budget !== undefined && { budget }),
        ...(journalHead !== undefined && { journalHead }),
        ...(coordinateId !== undefined && { coordinateId }),
        ...(entryId !== undefined && { entryId }),
        ...(traceId !== undefined && { traceId }),
      }), { onEvent: options.onEvent, signal: options.signal, what: 'replace' });
    }

    /** Migrates a live root Core graph `run` at a safe point to another compatible admitted `version`. */
    migrateGraph(run, version, options = {}) {
      const source = typeof run === 'string' ? run : run?.id;
      const { runId = newRunId(), semanticAdapter } = options;
      const versionId = typeof version === 'string' ? version : version?.id;
      if (typeof versionId !== 'string' || versionId === '') {
        throw new NeoGraphError({ message: 'migrateGraph() needs a version: what admit() resolved with, or its id' });
      }
      return new ProgramRun(this.#host, runId, versionId, (send) => send(module._ng_programs_migrate_graph, {
        runId: source, newRunId: runId, version: versionId,
        ...(semanticAdapter !== undefined && { semanticAdapter }),
      }), { onEvent: options.onEvent, signal: options.signal, what: 'migrateGraph' });
    }

    /** Compiles, admits and binds a synthesized child Program while `run` is held at a checkpoint handoff. */
    synthesizeChild(run, bindingOrOptions, maybeSource, maybeOptions = {}) {
      const runId = typeof run === 'string' ? run : run?.id;
      let payload;
      if (typeof bindingOrOptions === 'string') {
        const source = typeof maybeSource === 'string' ? { javascript: maybeSource } : maybeSource;
        payload = { ...maybeOptions, runId, binding: bindingOrOptions, source };
      } else {
        const { source, ...rest } = bindingOrOptions ?? {};
        payload = {
          ...rest,
          runId,
          ...(source !== undefined && { source: typeof source === 'string' ? { javascript: source } : source }),
        };
      }
      return sendJson(this.#host, module._ng_programs_synthesize_child, payload);
    }

    /**
     * Registers the host's semantic validator for child Programs synthesized on this object when `synthesizeChild` does
     * not pass `semanticDecision` as a value. `validate(proposal, bundle, reservation)` returns (or resolves to)
     * `{ validatorIdentity, contractIdentity, accepted, evidence? }`.
     *
     * @param {(proposal: object, bundle: object, reservation: object) => object | Promise<object>} validate
     */
    registerSynthesisValidator(validate) {
      if (this.#host.released) throw new NeoGraphError({ message: 'the Programs object is released' });
      if (typeof module._ng_programs_set_synthesis_validator !== 'function') {
        throw new NeoGraphError({ message: 'this build of the module has no support for a synthesis validator of the host' });
      }
      if (typeof validate !== 'function') {
        throw new NeoGraphError({ message: 'registerSynthesisValidator() needs a function' });
      }
      let validatorHandle = 0;
      try {
        validatorHandle = registerSynthesisValidator(module, validate);
      } catch (error) {
        throw new NeoGraphError({ message: error.message });
      }
      if (module._ng_programs_set_synthesis_validator(this.#host.handle, validatorHandle) !== 0) {
        releaseStores(module, validatorHandle);
        throw new NeoGraphError({ message: lastError() });
      }
    }

    /**
     * What the stores hold of a run: its latest result (the pause of a run that waits is one), `{ runId, status:
     * 'running' }` while it has none, or `null` when the stores know no such run. It reads the transition store, so it
     * also answers for a run that another Programs object started. The budget in it is the one at the time of the result.
     */
    result(runId) {
      return invoke(this.#host, (callId) =>
        withString(runId, (text) => module._ng_programs_result(this.#host.handle, callId, text)));
    }

    /**
     * Cancels the runs that are executing and frees the object. Calls already made finish first, and a run that waits at an
     * interrupt stays as it is in the stores. A store call that never settles leaves the call that waits for it pending.
     */
    release() {
      if (this.#host.released) return;
      this.#host.released = true;
      module._ng_programs_release(this.#host.handle);
      if (typeof this.#host.releaseOwnedStores === 'function') {
        this.#host.releaseOwnedStores();
      }
    }
  }

  // The members of the host's stores object, and the methods of the transition store that a run needs besides the ones
  // the C++ interface requires: without them a run, a fork or a resume fails.
  const STORE_MEMBERS = ['transitions', 'programs', 'grants', 'fragments', 'modules', 'checkpoints'];
  const REQUIRED_READERS = ['loadJavascriptCommands', 'loadMigrationPlan', 'loadRunLineage', 'loadGeneration'];

  return {
    /**
     * Programs over a provider and a set of stores.
     *
     * @param {{provider: object, owner?: string, stores?: object, limits?: object, budget?: object,
     *   maxSupportedChildDepth?: number, javascript?: {stackBytes?: number, defineTimeMs?: number}}} config
     *   `provider` is as for `compile`. `stores` are the host's stores (any of `transitions`, `programs`, `grants`,
     *   `fragments`, `modules`, `checkpoints`, or a `sqliteStores(...)` set); a store left out is in memory. `limits` is the budget ceiling of the admitted Programs and
     *   `budget` the default budget of a run (`wallTimeMs`, `modelTokens`, `maxConcurrency`, `maxProgramOperations`, ...).
     *   `maxSupportedChildDepth` sets the host ceiling on `maxChildDepth` across compilation, admission and execution (8 by
     *   default; a whole number from 1 to 4294967294).
     *   `javascript` sets the limits of the control source: `stackBytes`, the stack that `define()` and `main()` may use
     *   (49152, 48 KiB, by default; a whole number from 16384 up to what the module's own stack holds, which the error of
     *   a value above it states), and `defineTimeMs`, the time `define()` may run when a source is admitted (5000 by
     *   default, up to 3600000). The host's own call stack is what a larger `stackBytes` has to fit in, and the module
     *   accepts values far above what it carries: a source that overflows it ends in a trap that the module cannot
     *   recover from, and on Node's default stack 160 KiB is enough for that. Keep `stackBytes` within an eighth of the
     *   host's call stack, and see README.md before raising it.
     * @returns {Programs}
     */
    programs(config) {
      if (typeof module._ng_programs_create !== 'function') {
        throw new NeoGraphError({ message: 'this build of the module has no Program support' });
      }
      const {
        provider, stores, owner, limits, budget, javascript, maxSupportedChildDepth, contractVersion,
        endpointNodes, priceProviderCalls, nodes, tools, reducers, conditions, toolGate, hooks,
      } = config ?? {};
      if (!provider) throw new NeoGraphError({ message: 'programs() needs a provider' });
      if (contractVersion !== undefined && contractVersion !== 2 && contractVersion !== 3) {
        throw new NeoGraphError({ message: 'contractVersion must be 2 or 3' });
      }
      let storesHandle = 0;
      let sqliteSetHandle = 0;
      let ownedSqliteStores = null;
      if (stores) {
        if (!hasStores) throw new NeoGraphError({ message: 'this build of the module has no support for stores of the host' });
        if (typeof stores.then === 'function') {
          throw new NeoGraphError({ message: 'stores is a Promise; await pgliteStores(...) before passing it to programs()' });
        }
        if (typeof stores === 'string') {
          ownedSqliteStores = this.sqliteStores(stores);
          sqliteSetHandle = ownedSqliteStores.sqliteSet;
        } else if (typeof stores === 'object') {
          if (typeof stores.sqliteSet === 'number' && stores.sqliteSet > 0) {
            sqliteSetHandle = stores.sqliteSet;
          } else if (
            (stores.directory !== undefined || stores.path !== undefined || stores.memory !== undefined) &&
            !STORE_MEMBERS.some((member) => stores[member] !== undefined)
          ) {
            ownedSqliteStores = this.sqliteStores(stores);
            sqliteSetHandle = ownedSqliteStores.sqliteSet;
          } else {
            for (const name of Object.keys(stores)) {
              if (!STORE_MEMBERS.includes(name)) {
                throw new NeoGraphError({ message: `stores.${name} is not a store: the members are ${STORE_MEMBERS.join(', ')}` });
              }
            }
            const transitions = stores.transitions && typeof stores.transitions === 'object' ? stores.transitions : null;
            const isContractMismatch =
              transitions !== null &&
              ((contractVersion === 3 && transitions.contractVersion !== 3) ||
                (contractVersion !== 3 && transitions.contractVersion === 3));
            const skipV2Precheck =
              transitions !== null &&
              (isContractMismatch || (contractVersion === 3 && transitions.hasLegacyData === false));
            for (const method of transitions && !skipV2Precheck ? REQUIRED_READERS : []) {
              if (typeof stores.transitions[method] !== 'function') {
                throw new NeoGraphError({ message: `stores.transitions.${method} is required by Programs` });
              }
            }
            try {
              storesHandle = registerStores(module, stores);
            } catch (error) {
              throw new NeoGraphError({ message: error.message });
            }
          }
        } else {
          throw new NeoGraphError({ message: 'stores must be an object' });
        }
      }
      if (sqliteSetHandle !== 0 && contractVersion === 3) {
        if (ownedSqliteStores) ownedSqliteStores.close();
        throw new NeoGraphError({ message: 'contractVersion 3 is not supported with SQLite stores' });
      }
      let cb = { bundleHandle: 0, metadata: {} };
      try {
        cb = registerCallbackBundle(module, { nodes, tools, reducers, conditions, toolGate, hooks });
      } catch (error) {
        if (ownedSqliteStores) ownedSqliteStores.close();
        if (storesHandle !== 0) releaseStores(module, storesHandle);
        throw error instanceof NeoGraphError ? error : new NeoGraphError({ message: String(error?.message ?? error) });
      }
      let text;
      try {
        text = JSON.stringify({
          provider: JSON.parse(providerJson(provider)),
          ...(owner !== undefined && { owner }), ...(limits !== undefined && { limits }),
          ...(budget !== undefined && { budget }), ...(javascript !== undefined && { javascript }),
          ...(maxSupportedChildDepth !== undefined && { maxSupportedChildDepth }),
          ...(contractVersion !== undefined && { contractVersion }),
          ...(endpointNodes !== undefined && { endpointNodes }),
          ...(priceProviderCalls !== undefined && { priceProviderCalls }),
          ...cb.metadata,
          ...(sqliteSetHandle !== 0 && { sqlite_stores: sqliteSetHandle }),
        });
      } catch (error) {
        if (cb.bundleHandle !== 0) module.ngCbRelease?.(cb.bundleHandle);
        if (ownedSqliteStores) ownedSqliteStores.close();
        if (storesHandle !== 0) releaseStores(module, storesHandle);
        throw error instanceof NeoGraphError ? error : new NeoGraphError({ message: String(error?.message ?? error) });
      }
      const createFn = typeof module._ng_programs_create_v2 === 'function'
        ? (pointer) => module._ng_programs_create_v2(pointer, storesHandle, cb.bundleHandle)
        : (pointer) => module._ng_programs_create(pointer, storesHandle);
      const host = {
        handle: withString(text, createFn),
        released: false,
        releaseOwnedStores: ownedSqliteStores ? () => ownedSqliteStores.close() : null,
      };
      if (host.handle === 0) {
        if (cb.bundleHandle !== 0) module.ngCbRelease?.(cb.bundleHandle);
        if (storesHandle !== 0) releaseStores(module, storesHandle);
        if (ownedSqliteStores) ownedSqliteStores.close();
        throw new NeoGraphError({ message: lastError() });
      }
      return new Programs(host);
    },

    /**
     * The reference store: stores that implement the contract of `programs({ stores })` over the module's in-memory
     * stores, to use as they are or to wrap in a store that persists (see wasm/README.md). Its methods return values, not
     * Promises. `release()` on the result drops its set; do that when the runs on it have ended (their `result` has
     * settled), because a call on a dropped set fails.
     */
    memoryStores() {
      if (!hasStores) throw new NeoGraphError({ message: 'this build of the module has no support for stores of the host' });
      return memoryStores(module);
    },

    /**
     * Opens reference binary in-memory stores (`transitions` implementing `contractVersion: 3`, paired with
     * `programs`, `grants`, `fragments`, `modules` and `checkpoints`) for `programs({ contractVersion: 3, stores })`.
     */
    binaryMemoryStores(options = {}) {
      if (!hasStores) throw new NeoGraphError({ message: 'this build of the module has no support for stores of the host' });
      try {
        return binaryMemoryStores(module, options);
      } catch (error) {
        throw error instanceof NeoGraphError ? error : new NeoGraphError({ message: error?.message ?? String(error) });
      }
    },

    /**
     * Opens SQLite-backed stores (`checkpoints`, `transitions`, `programs`, `grants` in SQLite; `fragments` and `modules`
     * in memory) for `programs({ stores })`.
     *
     * File-backed persistence requires Node.js (mounted via Emscripten `NODEFS` from an absolute host directory path) and
     * allows one Node process and one open store set per database file path. Pass `{ memory: true }` for an in-memory
     * SQLite database. `close()` / `release()` closes the SQLite connections and unmounts the host directory.
     */
    sqliteStores(options) {
      if (!hasStores || typeof module._ng_sqlite_create !== 'function') {
        throw new NeoGraphError({ message: 'this build of the module has no SQLite store support' });
      }
      try {
        return sqliteStores(module, options);
      } catch (error) {
        throw error instanceof NeoGraphError ? error : new NeoGraphError({ message: error?.message ?? String(error) });
      }
    },

    /**
     * Opens PostgreSQL-backed stores over an initialized `@electric-sql/pglite` instance (or compatible
     * `{ query, exec }` client) for `programs({ stores })`. Works in both default (`SQLITE=ON`) and slim
     * (`SQLITE=OFF`) modules.
     */
    async pgliteStores(db, options) {
      if (!hasStores || typeof module._ng_store_plan_call !== 'function') {
        throw new NeoGraphError({ message: 'this build of the module has no support for stores of the host' });
      }
      try {
        return await createPgliteStores(module, db, options);
      } catch (error) {
        throw error instanceof NeoGraphError ? error : new NeoGraphError({ message: error?.message ?? String(error) });
      }
    },

    /** Returns compile-time build capabilities (`{ sqlite, programs, jsStores }`). */
    capabilities() {
      if (typeof module._ng_capabilities === 'function') {
        return JSON.parse(module.UTF8ToString(module._ng_capabilities()));
      }
      return {
        sqlite: typeof module._ng_sqlite_create === 'function',
        programs: typeof module._ng_programs_create === 'function',
        jsStores: hasStores,
      };
    },

    /** Returns a fresh copy of the embedded SchemaProvider policy bundle `{ families, resources, catalogue, sha256 }`. */
    builtinPolicyBundle() {
      return JSON.parse(module.UTF8ToString(module._ng_builtin_policy_bundle()));
    },

    /** Computes the canonical SHA-256 hex digest of a `{ families?, resources?, catalogue? }` policy bundle. */
    hashPolicyBundle(bundle) {
      const digest = withString(JSON.stringify(bundle ?? {}), (ptr) =>
        module.UTF8ToString(module._ng_policy_bundle_sha256(ptr)));
      if (!digest) throw new NeoGraphError({ message: lastError() });
      return digest;
    },

    /**
     * Compiles a graph definition (JSON text or an object) with optional provider, JS callbacks, and checkpoints.
     *
     * @param {object | string} graph
     * @param {object | null} [providerOrOptions]
     * @param {object} [maybeOptions]
     */
    compile(graph, providerOrOptions = null, maybeOptions = undefined) {
      let provider = providerOrOptions;
      let compileOptions = maybeOptions;
      if (compileOptions === undefined && providerOrOptions && typeof providerOrOptions === 'object') {
        const looksLikeOptions =
          providerOrOptions.descriptor === undefined &&
          providerOrOptions.baseUrl === undefined &&
          providerOrOptions.path === undefined &&
          providerOrOptions.model === undefined &&
          (providerOrOptions.nodes !== undefined ||
            providerOrOptions.tools !== undefined ||
            providerOrOptions.reducers !== undefined ||
            providerOrOptions.conditions !== undefined ||
            providerOrOptions.toolGate !== undefined ||
            providerOrOptions.hooks !== undefined ||
            providerOrOptions.checkpoints !== undefined ||
            providerOrOptions.provider !== undefined);
        if (looksLikeOptions) {
          compileOptions = providerOrOptions;
          provider = providerOrOptions.provider ?? null;
        }
      }
      const text = typeof graph === 'string' ? graph : JSON.stringify(graph);
      if (!compileOptions && provider) {
        const handle = withString(text, (graphText) => withString(providerJson(provider), (providerText) =>
          module._ng_compile(graphText, providerText)));
        if (handle === 0) throw new NeoGraphError({ message: lastError() });
        return new Graph(handle);
      }
      const opts = compileOptions ?? {};
      const { checkpoints, nodes, tools, reducers, conditions, toolGate, hooks } = opts;
      let jsStoresHandle = 0;
      let sqliteSetHandle = 0;
      let checkpointStoreMode;
      if (checkpoints === 'memory' || checkpoints === true) {
        checkpointStoreMode = 'memory';
      } else if (checkpoints !== undefined && checkpoints !== null && checkpoints !== false) {
        if (typeof checkpoints !== 'object' || Array.isArray(checkpoints)) {
          throw new NeoGraphError({ message: "checkpoints must be 'memory', true, or a store object" });
        }
        if (typeof checkpoints.sqliteSet === 'number' && checkpoints.sqliteSet > 0) {
          sqliteSetHandle = checkpoints.sqliteSet;
        } else {
          if (!hasStores) {
            throw new NeoGraphError({ message: 'this build of the module has no support for JS checkpoint stores' });
          }
          const storeObj = checkpoints.checkpoints !== undefined
            ? { checkpoints: checkpoints.checkpoints }
            : { checkpoints };
          jsStoresHandle = registerStores(module, storeObj);
        }
      }
      let cb = { bundleHandle: 0, metadata: {} };
      try {
        cb = registerCallbackBundle(module, { nodes, tools, reducers, conditions, toolGate, hooks });
        const optsJson = JSON.stringify({
          ...cb.metadata,
          ...(checkpointStoreMode !== undefined && { checkpointStore: checkpointStoreMode }),
        });
        const provText = provider ? providerJson(provider) : '';
        const handle = withString(text, (graphText) =>
          withString(provText, (providerText) =>
            withString(optsJson, (optionsText) =>
              module._ng_compile_v2(
                graphText, providerText, optionsText, cb.bundleHandle, jsStoresHandle, sqliteSetHandle))));
        if (handle === 0) {
          throw new NeoGraphError({ message: lastError() });
        }
        return new Graph(handle);
      } catch (error) {
        if (cb.bundleHandle !== 0) module.ngCbRelease?.(cb.bundleHandle);
        if (jsStoresHandle !== 0) releaseStores(module, jsStoresHandle);
        throw error instanceof NeoGraphError ? error : new NeoGraphError({ message: String(error?.message ?? error) });
      }
    },

    /** Compiles, runs once and releases. `{ graph, provider, input, ...run }`; see `compile` and `Graph.run`. */
    async run({ graph, provider = null, input, nodes, tools, reducers, conditions, toolGate, hooks, checkpoints, ...run }) {
      const compiled = this.compile(graph, provider, { nodes, tools, reducers, conditions, toolGate, hooks, checkpoints });
      try {
        return await compiled.run(input, run);
      } finally {
        compiled.release();
      }
    },
  };
}
