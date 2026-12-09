// What the store conformance suites cannot reach (#556, #557): the adapters of wasm/js_stores.h against a JavaScript
// store whose methods return Promises that settle in later tasks of the event loop.
//
// The WebAssembly module store_checks has no main. This script is its host: it starts a scenario, runs the host's tasks
// of the module one at a time, and between rounds returns to Node's event loop, which is where a Promise settles. Nothing
// in the module waits for anything. The scenarios and what each expects are in wasm/store_checks.cpp.
//
//   node wasm/test/js_stores_test.mjs <directory with store_checks.mjs, store_checks.wasm and stores.mjs>
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { setTimeout as sleep } from 'node:timers/promises';
import { pathToFileURL } from 'node:url';

const directory = path.resolve(process.argv[2] ?? '.');
const { default: createModule } = await import(pathToFileURL(path.join(directory, 'store_checks.mjs')).href);
const { installStoreBridge, registerStores, releaseStores, memoryStores, sqliteStores, MemoryCheckpointStore } = await import(
  pathToFileURL(path.join(directory, 'stores.mjs')).href);

const module = await createModule({ print: (text) => console.log(text), printErr: (text) => console.log(text) });
installStoreBridge(module);

const MEMBERS = ['transitions', 'programs', 'grants', 'fragments', 'modules'];
const text = (pointer) => module.UTF8ToString(pointer);
const report = () => JSON.parse(text(module._ng_check_report()));
const bridge = () => JSON.parse(text(module._ng_check_bridge()));
const state = () => module._ng_check_state();
const register = (stores) => registerStores(module, stores);

// --- stores objects -------------------------------------------------------------------------------------------------

// The reference store, with every method rewritten by `wrap(member, method, call)`.
function derived(target, wrap) {
  const out = {};
  for (const member of MEMBERS) {
    out[member] = {};
    for (const method of Object.keys(target[member])) {
      out[member][method] = (...args) => wrap(member, method, () => target[member][method](...args));
    }
  }
  return out;
}
// Every method returns a Promise that settles `ms` after the call.
const delayed = (target, ms) => derived(target, (member, method, call) => new Promise((resolve, reject) =>
  setTimeout(() => { try { resolve(call()); } catch (error) { reject(error); } }, ms)));
// Every method returns a Promise that stays pending until the gate opens.
function gated(target) {
  let open;
  const opened = new Promise((resolve) => { open = resolve; });
  const stores = derived(target, (member, method, call) => opened.then(() => call()));
  return { stores, open };
}
// Some methods return their value and some a Promise: every other method, in the order of the table.
const mixed = (target) => {
  let index = 0;
  return derived(target, (member, method, call) => (index++ % 2 === 0 ? call()
    : new Promise((resolve, reject) => setTimeout(() => { try { resolve(call()); } catch (error) { reject(error); } }, 1))));
};
// Every method of the table, with the behaviour `behave(member, method)` returns, which is a function of the arguments.
function made(target, behave) {
  const out = {};
  for (const member of MEMBERS) {
    out[member] = {};
    for (const method of Object.keys(target[member])) out[member][method] = behave(member, method);
  }
  return out;
}
const failure = (message, kind) => Object.assign(new Error(message), kind ? { kind } : {});

// --- the host loop ---------------------------------------------------------------------------------------------------

// Runs the module's host tasks until `done()`; between rounds it lets Node settle Promises. False if it took too long.
async function pump(done, { rounds = 4000, tasks = 400000 } = {}) {
  let ran = 0;
  for (let round = 0; round < rounds; round += 1) {
    while (module._ng_check_step()) {
      ran += 1;
      assert.ok(ran < tasks, 'the host loop did not go quiet');
    }
    if (done()) return true;
    await sleep(1);
  }
  return false;
}
// Starts a scenario with the stores objects registered for it. Returns a function that ends it.
function begin(scenario, plain, other) {
  const handles = [plain, other].map((stores) => (stores ? register(stores) : 0));
  assert.equal(module._ng_check_begin(scenario, handles[0], handles[1]), 0, text(module._ng_check_report()));
  return () => {
    module._ng_check_end();
    for (const handle of handles) if (handle) releaseStores(module, handle);
  };
}

let failures = 0;
async function check(name, body) {
  try {
    await body();
    console.log(`ok   ${name}`);
  } catch (error) {
    failures += 1;
    console.log(`FAIL ${name}: ${error?.stack ?? error}`);
  }
}
const waitingIs = (count) => () => bridge().waiting === count;

// --- (a) a call that completes through a Promise ----------------------------------------------------------------------

await check('a call that returns a Promise resumes the coroutine in a later turn of the loop, on the loop\'s executor', async () => {
  const memory = memoryStores(module);
  const end = begin(0, memory, delayed(memory, 5));
  try {
    // The seed run over the immediate stores and the first call through the Promise store happen in one stretch.
    assert.ok(await pump(waitingIs(1)), 'the call never reached its Promise');
    assert.equal(state(), 0, 'the coroutine is waiting');
    assert.equal(module._ng_check_idle(), 1, 'a waiting call keeps no task of the host ready and no turn scheduled');
    const stepsWhileWaiting = module._ng_check_steps();
    await sleep(40);   // the Promise settles here
    assert.equal(state(), 0, 'the settlement does not resume the coroutine by itself');
    assert.equal(module._ng_check_idle(), 0, 'the settlement scheduled a turn of the loop');
    assert.equal(bridge().completed, 0);
    assert.ok(await pump(() => state() !== 0));
    assert.equal(state(), 1, JSON.stringify(report()));
    const found = report();
    assert.equal(found.seed_status, 'completed');
    assert.equal(found.in_turn_before, true);
    assert.equal(found.in_turn_after, true, 'the coroutine goes on inside a turn of the loop');
    assert.equal(found.on_loop_executor, true);
    assert.equal(found.record_found, true);
    assert.equal(found.record_matches, true, 'the record that came through the Promise is the run that was stored');
    assert.equal(found.missing_is_null, true);
    assert.equal(found.pending_calls, 1);
    assert.equal(found.completed_calls, 1);
    assert.ok(found.steps_across_call >= 1, `${found.steps_across_call} host tasks between the call and its resumption`);
    assert.ok(module._ng_check_steps() > stepsWhileWaiting);
    assert.equal(bridge().waiting, 0);
    assert.equal(bridge().dropped, 0);
  } finally {
    end();
  }
});

await check('a value that is not a Promise completes the call at once, without a turn of the loop', async () => {
  const memory = memoryStores(module);
  const before = bridge();
  const end = begin(1, memory, null);
  try {
    assert.ok(await pump(() => state() !== 0));
    assert.equal(state(), 1, JSON.stringify(report()));
    assert.equal(module._ng_check_steps(), 1, 'one task of the host ran: the turn that started the coroutine');
    const found = report();
    assert.ok(found.calls >= 100, `${found.calls} calls`);
    // Every call has an answer from the store. The one refusal is the store's own decision, with its own exception class:
    // a version that was never published cannot be activated.
    for (const row of found.rows) {
      if (row.call === 'programs.compareActivate') {
        assert.deepEqual([row.outcome, row.type, row.message],
          ['exception', 'invalid_argument', 'Cannot activate an unpublished Program version']);
      } else {
        assert.equal(row.outcome, 'value', JSON.stringify(row));
      }
    }
    const after = bridge();
    assert.equal(after.pending, before.pending, 'no call returned a Promise');
    assert.equal(after.calls - before.calls, found.calls);
    assert.equal(after.immediate - before.immediate, found.calls);
  } finally {
    end();
  }
});

// --- (b) failures, (c) values that are not the type -----------------------------------------------------------------

const rowsOf = () => Object.fromEntries(report().rows.map((row) => [row.call, row]));

await check('a rejected Promise or a thrown exception is a C++ exception with the JavaScript message', async () => {
  const memory = memoryStores(module);
  const stores = made(memory, (member, method) => {
    const key = `${member}.${method}`;
    switch (key) {
      case 'transitions.load': return async () => { throw failure('load was rejected'); };
      case 'transitions.latest': return () => { throw failure('latest threw'); };
      case 'transitions.loadRunPublicationHead': return () => Promise.reject('a plain string, not an Error');
      case 'transitions.loadEvents': return () => Promise.reject(failure('bad arguments', 'invalid_argument'));
      case 'transitions.loadEffectiveRuntimeState': return () => { throw failure('out of range', 'out_of_range'); };
      case 'programs.getVersion': return () => new Promise((resolve, reject) => setTimeout(() => reject(failure('late rejection')), 2));
      case 'programs.compareActivate': return () => { throw failure('a logic error', 'logic_error'); };
      case 'programs.listVersions': return () => Promise.reject(failure('a class nobody knows', 'no_such_class'));
      case 'programs.collectGarbage': return () => Promise.reject(failure('retention failed', 'runtime_error'));
      case 'grants.revoke': return () => Promise.reject(failure('revoke failed'));
      case 'grants.admit': return () => { throw failure('admit threw'); };
      case 'fragments.load': return async () => { throw failure('fragments are down'); };
      case 'modules.get': return () => { throw failure('modules threw'); };
      default: return () => Promise.reject(failure(`${key} failed`));
    }
  });
  const end = begin(2, null, stores);
  try {
    assert.ok(await pump(() => state() !== 0));
    assert.equal(state(), 1, JSON.stringify(report()));
    const rows = rowsOf();
    const expectations = {
      'transitions.load': ['runtime_error', 'load was rejected'],
      'transitions.latest': ['runtime_error', 'latest threw'],
      'transitions.loadRunPublicationHead': ['runtime_error', 'a plain string, not an Error'],
      'transitions.loadEvents': ['invalid_argument', 'bad arguments'],
      'transitions.loadEffectiveRuntimeState': ['out_of_range', 'out of range'],
      'programs.getVersion': ['runtime_error', 'late rejection'],
      'programs.compareActivate': ['logic_error', 'a logic error'],
      'programs.listVersions': ['runtime_error', 'a class nobody knows'],
      'programs.collectGarbage': ['runtime_error', 'retention failed'],
      'grants.revoke': ['runtime_error', 'revoke failed'],
      'grants.admit': ['runtime_error', 'admit threw'],
      'fragments.load': ['runtime_error', 'fragments are down'],
      'modules.get': ['runtime_error', 'modules threw'],
    };
    for (const [call, [type, message]] of Object.entries(expectations)) {
      assert.equal(rows[call]?.outcome, 'exception', `${call}: ${JSON.stringify(rows[call])}`);
      assert.equal(rows[call].type, type, call);
      assert.equal(rows[call].message, message, call);
    }
    // No call returned a value in place of its failure.
    assert.ok(report().rows.every((row) => row.outcome === 'exception'));
    assert.equal(bridge().waiting, 0);
  } finally {
    end();
  }
});

await check('a value that does not parse or has the wrong shape fails the call, and the failure names the method', async () => {
  const memory = memoryStores(module);
  const junk = {
    'transitions.load': 'this is not a record',
    'transitions.latest': 42,
    'transitions.loadRunPublicationHead': { run_record: 1 },
    'transitions.loadEvents': 'not an array',
    'transitions.loadEffectiveRuntimeState': {},
    'programs.getVersion': ['x'],
    'programs.compareActivate': 'bogus',
    'programs.listVersions': {},
    'programs.collectGarbage': { versions_removed: -1, bundles_removed: 0, references: [] },
    'grants.revoke': 'yes',
    'grants.admit': undefined,
    'fragments.load': Promise.resolve(7),
    'modules.get': true,
  };
  const stores = made(memory, (member, method) => {
    const key = `${member}.${method}`;
    return key in junk ? () => junk[key] : () => null;
  });
  const end = begin(3, null, stores);
  try {
    assert.ok(await pump(() => state() !== 0));
    assert.equal(state(), 1, JSON.stringify(report()));
    const rows = rowsOf();
    for (const call of Object.keys(junk)) {
      assert.equal(rows[call]?.outcome, 'exception', `${call}: ${JSON.stringify(rows[call])}`);
      assert.equal(rows[call].type, 'runtime_error', call);
      assert.ok(rows[call].message.includes(`'${call}'`), `${call}: ${rows[call].message}`);
      assert.ok(rows[call].message.includes('malformed value'), `${call}: ${rows[call].message}`);
    }
    // A result that is null where the type is optional is an absent value, not a failure.
    assert.equal(rows['fragments.findPublishedLineage'].outcome, 'value');
  } finally {
    end();
  }
});

// --- (d) a mixed object --------------------------------------------------------------------------------------------------

await check('an object whose methods are partly immediate and partly pending runs a Program and reads it back', async () => {
  const memory = memoryStores(module);
  const before = bridge();
  const end = begin(4, null, mixed(memory));
  try {
    assert.ok(await pump(() => state() !== 0));
    assert.equal(state(), 1, JSON.stringify(report()));
    const found = report();
    assert.equal(found.status, 'completed');
    assert.equal(found.version_read_back, true);
    assert.equal(found.run_read_back, true);
    const after = bridge();
    assert.ok(after.pending - before.pending > 0, 'some calls were pending');
    assert.ok(after.immediate - before.immediate > 0, 'some calls were immediate');
    assert.equal(after.waiting, 0);
  } finally {
    end();
  }
});

// --- (e) an outcome that arrives after the coroutine is gone ---------------------------------------------------------------

await check('a Promise that settles after its loop was destroyed is dropped', async () => {
  const memory = memoryStores(module);
  const gate = gated(memory);
  const before = bridge();
  const end = begin(5, null, gate.stores);
  try {
    assert.ok(await pump(waitingIs(1)), 'the call never reached its Promise');
    assert.equal(report().started, true);
  } finally {
    end();   // the loop, and the coroutine that waits, are destroyed here
  }
  assert.equal(bridge().waiting, 0, 'the destroyed coroutine took its wait with it');
  gate.open();
  await sleep(30);
  const after = bridge();
  assert.equal(after.dropped - before.dropped, 1, 'the late outcome was dropped');
  assert.equal(after.completed, before.completed);
  assert.equal(after.waiting, 0);
});

await check('a Promise that settles after its coroutine was cancelled is dropped', async () => {
  const memory = memoryStores(module);
  const gate = gated(memory);
  const before = bridge();
  const end = begin(6, null, gate.stores);
  try {
    assert.ok(await pump(waitingIs(1)), 'the call never reached its Promise');
    module._ng_check_cancel();
    assert.ok(await pump(() => state() !== 0));
    assert.equal(state(), 2, 'the cancelled coroutine ends with an error');
    const found = report();
    assert.equal(found.resumed, undefined);
    assert.equal(found.cancelled.type, 'system_error', JSON.stringify(found));
    assert.equal(bridge().waiting, 0, 'the cancelled coroutine unregistered its wait');
    gate.open();
    await sleep(30);
    await pump(() => false, { rounds: 5 });
    const after = bridge();
    assert.equal(after.dropped - before.dropped, 1, 'the late outcome was dropped');
    assert.equal(after.completed, before.completed);
  } finally {
    end();
  }
});

await check('the module goes on working after outcomes were dropped', async () => {
  const end = begin(1, memoryStores(module), null);
  try {
    assert.ok(await pump(() => state() !== 0));
    assert.equal(state(), 1, JSON.stringify(report()));
  } finally {
    end();
  }
});

// --- (f) objects that cannot be adapted -------------------------------------------------------------------------------------

const noop = () => null;
const adapt = (stores) => {
  const handle = register(stores);
  try {
    return JSON.parse(text(module._ng_check_adapt(handle)));
  } finally {
    releaseStores(module, handle);
  }
};

await check('a missing required method fails adapt_js_stores, naming it', async () => {
  const required = { transitions: ['load', 'latest', 'loadEvents', 'loadEffects', 'comparePublish', 'comparePublishTakeover',
      'loadChildRelationHead', 'loadChildRelation', 'loadChildRelations', 'insertChildRelation', 'updateChildRelation'],
    programs: ['publishAdmitted', 'getBundle', 'getVersion'], grants: ['admit', 'load', 'revoke'],
    fragments: ['publish', 'load', 'compareUpdate'], modules: ['publish', 'get', 'setLifecycle'] };
  const full = (member) => Object.fromEntries(required[member].map((method) => [method, noop]));
  // All required methods: the member is adapted, and so is an object with no members at all.
  assert.deepEqual(adapt({}), { ok: true, members: [] });
  assert.deepEqual(adapt(Object.fromEntries(MEMBERS.map((member) => [member, full(member)]))).members, MEMBERS);
  // Each required method missing, one at a time.
  for (const member of MEMBERS) {
    for (const method of required[member]) {
      const without = { ...full(member) };
      delete without[method];
      const result = adapt({ [member]: without });
      assert.equal(result.ok, false, `${member} without ${method} was adapted`);
      assert.equal(result.type, 'invalid_argument');
      assert.ok(result.message.includes(method) && result.message.includes(member), result.message);
    }
  }
  // A member that is not an object, a method that is not a function, a handle that names nothing.
  assert.throws(() => register({ transitions: 5 }), TypeError);
  const notCallable = adapt({ grants: { ...full('grants'), revoke: 5 } });
  assert.equal(notCallable.ok, false);
  assert.ok(notCallable.message.includes('revoke') && notCallable.message.includes('function'), notCallable.message);
  const unknown = JSON.parse(text(module._ng_check_adapt(987654)));
  assert.equal(unknown.ok, false);
  assert.equal(unknown.type, 'invalid_argument');
});

await check('an optional method that the object lacks keeps the interface\'s default', async () => {
  const memory = memoryStores(module);
  const required = { transitions: ['load', 'latest', 'loadEvents', 'loadEffects', 'comparePublish', 'comparePublishTakeover',
      'loadChildRelationHead', 'loadChildRelation', 'loadChildRelations', 'insertChildRelation', 'updateChildRelation'],
    programs: ['publishAdmitted', 'getBundle', 'getVersion'], grants: ['admit', 'load', 'revoke'],
    fragments: ['publish', 'load', 'compareUpdate'], modules: ['publish', 'get', 'setLifecycle'] };
  const stores = Object.fromEntries(MEMBERS.map((member) => [member,
    Object.fromEntries(required[member].map((method) => [method, (...args) => memory[member][method](...args)]))]));
  const end = begin(2, null, stores);
  try {
    assert.ok(await pump(() => state() !== 0));
    assert.equal(state(), 1, JSON.stringify(report()));
    const rows = rowsOf();
    // The default of loadRunPublicationHead reads the record and the journal; an absent run is an absent head.
    assert.equal(rows['transitions.loadRunPublicationHead'].outcome, 'value');
    // The defaults that fail closed still do, and as the interface does: a logic error, not a made-up value.
    assert.equal(rows['transitions.loadJavascriptCommands'].outcome, 'exception');
    assert.equal(rows['programs.getActivation'].outcome, 'exception');
    assert.equal(rows['programs.getActivation'].type, 'logic_error');
    assert.equal(rows['programs.listVersions'].type, 'logic_error');
    assert.equal(rows['programs.collectGarbage'].type, 'logic_error');
    assert.equal(rows['programs.compareActivate'].type, 'logic_error');
    // The default of an optional lookup is "nothing found".
    assert.equal(rows['fragments.findPublishedLineage'].outcome, 'value');
  } finally {
    end();
  }
});

// --- (g) a whole Program run -------------------------------------------------------------------------------------------------

await check('a Program completes over adapters whose methods all return Promises', async () => {
  const memory = memoryStores(module);
  const before = bridge();
  const end = begin(8, null, delayed(memory, 1));
  try {
    assert.ok(await pump(() => state() !== 0, { rounds: 20000 }), 'the run did not finish');
    assert.equal(state(), 1, JSON.stringify(report()));
    const found = report();
    assert.equal(found.status, 'completed', JSON.stringify(found));
    assert.equal(found.run_read_back, true);
    assert.equal(found.head_read_back, true);
    assert.equal(found.version_read_back, true);
    assert.equal(found.catalog_read, true);
    const after = bridge();
    assert.ok(after.pending - before.pending >= 10, `${after.pending - before.pending} calls were pending`);
    assert.equal(after.immediate, before.immediate, 'every call went through a Promise');
    assert.equal(after.completed - before.completed, after.pending - before.pending);
    assert.equal(after.waiting, 0);
    assert.equal(after.dropped, before.dropped);
    // The Program is in the reference store the Promises wrapped, not only in the adapters' view of it.
    const stored = memory.transitions.load('store:tenant', found.run_id);
    assert.ok(stored !== null && typeof stored === 'string', 'the run is stored');
  } finally {
    end();
  }
});

await check('a durable store can wrap the reference store: replaying the logged calls restores the state', async () => {
  const CHANGES = new Set(['transitions.comparePublish', 'transitions.comparePublishExecution',
    'transitions.comparePublishTakeover', 'transitions.insertChildRelation', 'transitions.updateChildRelation',
    'programs.publishAdmitted',
    'programs.compareActivate', 'programs.collectGarbage', 'grants.admit', 'grants.revoke', 'fragments.publish',
    'fragments.compareUpdate', 'modules.publish', 'modules.setLifecycle']);
  const memory = memoryStores(module);
  const log = [];
  // The wrapper of wasm/README.md: it delegates to the reference store and writes down the calls that change something,
  // with their arguments.
  const logged = {};
  for (const member of MEMBERS) {
    logged[member] = {};
    for (const method of Object.keys(memory[member])) {
      logged[member][method] = (...args) => {
        if (CHANGES.has(`${member}.${method}`)) log.push({ member, method, args });
        return memory[member][method](...args);
      };
    }
  }
  const end = begin(8, null, logged);
  let found;
  try {
    assert.ok(await pump(() => state() !== 0, { rounds: 20000 }));
    assert.equal(state(), 1, JSON.stringify(report()));
    found = report();
    assert.equal(found.status, 'completed');
  } finally {
    end();
  }
  assert.ok(log.length >= 3, `${log.length} calls were logged`);
  // Replay into a fresh reference store: a refused call is refused again, and the state is the same.
  const fresh = memoryStores(module);
  let refused = 0;
  for (const { member, method, args } of log) {
    try { fresh[member][method](...args); } catch { refused += 1; }
  }
  const owner = 'store:tenant';
  assert.equal(fresh.transitions.load(owner, found.run_id), memory.transitions.load(owner, found.run_id));
  assert.equal(fresh.transitions.latest(owner, found.run_id), memory.transitions.latest(owner, found.run_id));
  assert.deepEqual(fresh.transitions.loadEvents(owner, found.run_id, 0), memory.transitions.loadEvents(owner, found.run_id, 0));
  assert.equal(fresh.programs.getVersion(owner, found.version_id), memory.programs.getVersion(owner, found.version_id));
  assert.notEqual(fresh.transitions.load(owner, found.run_id), null);
  assert.equal(refused, 0, 'nothing the run did was refused');
});

await check('a Program over stores that reject every call fails closed, and does not hang', async () => {
  const memory = memoryStores(module);
  const rejecting = made(memory, (member, method) => () => new Promise((resolve, reject) =>
    setTimeout(() => reject(failure('the store is down')), 1)));
  const end = begin(9, memory, rejecting);
  try {
    assert.ok(await pump(() => state() !== 0, { rounds: 20000 }), 'the run did not finish: it hung');
    assert.equal(state(), 1, JSON.stringify(report()));
    const found = report();
    assert.equal(found.admitted, true);
    assert.notEqual(found.status, 'completed', JSON.stringify(found));
    assert.ok(found.status === 'failed' || found.status === 'exception', JSON.stringify(found));
    if (found.status === 'exception') assert.ok(found.message.includes('the store is down'), found.message);
    assert.equal(bridge().waiting, 0);
  } finally {
    end();
  }
});

await check('a Program whose store loses a publication in the middle of the run does not complete, and does not hang', async () => {
  const memory = memoryStores(module);
  let publications = 0;
  const stores = derived(memory, (member, method, call) => {
    // A one-node run publishes twice, through comparePublish or comparePublishExecution: its start and its result. The
    // start is stored; the result is lost.
    if (member === 'transitions' && method.startsWith('comparePublish') && ++publications > 1)
      return new Promise((resolve, reject) => setTimeout(() => reject(failure('the result was lost')), 1));
    return new Promise((resolve, reject) => setTimeout(() => { try { resolve(call()); } catch (error) { reject(error); } }, 1));
  });
  const end = begin(9, memory, stores);
  try {
    assert.ok(await pump(() => state() !== 0, { rounds: 20000 }), 'the run did not finish: it hung');
    assert.equal(state(), 1, JSON.stringify(report()));
    const found = report();
    assert.ok(publications >= 2, `${publications} publications reached the store: ${JSON.stringify(found)}`);
    assert.notEqual(found.status, 'completed', JSON.stringify(found));
    assert.equal(bridge().waiting, 0);
    console.log(`     (the run ended as ${found.status}${found.message ? `: ${found.message}` : ''})`);
  } finally {
    end();
  }
});

await check('T5: MemoryCheckpointStore accepts fence >= stored_fence and refuses strictly lower fence', async () => {
  const store = new MemoryCheckpointStore();
  assert.equal(store.supportsWriteFence, true);
  assert.equal(store.raiseFence('owner-a', 'run-1', 2), 2n);
  assert.equal(store.loadFence('owner-a', 'run-1'), 2n);

  store.save(
    { id: 'cp-2', thread_id: 'thread-1', step: 1, channel_values: { v: 2 } },
    { ownerScope: 'owner-a', runId: 'run-1', fence: 2 }
  );
  store.putWrites(
    'thread-1',
    'cp-2',
    { task_id: 't1', node_name: 'n', writes: [], step: 1 },
    { ownerScope: 'owner-a', runId: 'run-1', fence: 2 }
  );
  assert.equal(store.loadLatest('thread-1')?.id, 'cp-2');
  assert.equal(store.getWrites('thread-1', 'cp-2').length, 1);

  assert.throws(
    () => store.save(
      { id: 'cp-stale', thread_id: 'thread-1', step: 1, channel_values: { v: 1 } },
      { ownerScope: 'owner-a', runId: 'run-1', fence: 1 }
    ),
    (err) => err.code === 'G_CHECKPOINT_WRITE_FENCE' && err.storedFence === '2' && err.writerFence === '1'
  );
  assert.equal(store.loadById('cp-stale'), null);

  assert.throws(
    () => store.putWrites(
      'thread-1',
      'cp-2',
      { task_id: 't-stale', node_name: 'n', writes: [], step: 1 },
      { ownerScope: 'owner-a', runId: 'run-1', fence: 1 }
    ),
    (err) => err.code === 'G_CHECKPOINT_WRITE_FENCE' && err.storedFence === '2' && err.writerFence === '1'
  );
  assert.equal(store.getWrites('thread-1', 'cp-2').length, 1);

  assert.throws(
    () => store.save(
      { id: 'cp-half-1', thread_id: 'thread-1', step: 1 },
      { ownerScope: 'owner-a', runId: 'run-1', fence: 0 }
    ),
    (err) => err.kind === 'invalid_argument'
  );
  assert.throws(
    () => store.save(
      { id: 'cp-half-2', thread_id: 'thread-1', step: 1 },
      { ownerScope: 'owner-a', runId: '', fence: 2 }
    ),
    (err) => err.kind === 'invalid_argument'
  );
});

await check('memoryError reports a refusal missing either fence or run_id as runtime_error protocol error', async () => {
  const base = memoryStores(module);
  try {
    let replyPayload = null;
    const proxyModule = Object.create(module);
    proxyModule._ng_memory_call = (set, memberPtr, methodPtr, argsPtr) => {
      if (replyPayload !== null) return 1;
      return module._ng_memory_call(set, memberPtr, methodPtr, argsPtr);
    };
    proxyModule._ng_memory_reply = () => (replyPayload !== null ? -1 : module._ng_memory_reply());
    proxyModule.UTF8ToString = (ptr) => (ptr === -1 ? JSON.stringify(replyPayload) : module.UTF8ToString(ptr));

    const wrapped = memoryStores(proxyModule, { set: base.set });
    // Any member call goes through the same reply decoding; the proxy answers every call with replyPayload.
    const [anyMethod] = Object.keys(wrapped.transitions);
    const callAny = () => wrapped.transitions[anyMethod]('owner-a', 'run-1');

    replyPayload = {
      kind: 'G_CHECKPOINT_WRITE_FENCE',
      message: 'refusal missing stored_fence',
      owner_scope: 'owner-a',
      run_id: 'run-1',
      writer_fence: '1',
    };
    assert.throws(
      callAny,
      (err) => err.kind === 'runtime_error' && err.code !== 'G_CHECKPOINT_WRITE_FENCE'
    );

    replyPayload = {
      kind: 'G_CHECKPOINT_WRITE_FENCE',
      message: 'refusal missing writer_fence',
      owner_scope: 'owner-a',
      run_id: 'run-1',
      stored_fence: '2',
    };
    assert.throws(
      callAny,
      (err) => err.kind === 'runtime_error' && err.code !== 'G_CHECKPOINT_WRITE_FENCE'
    );

    replyPayload = {
      kind: 'G_CHECKPOINT_WRITE_FENCE',
      message: 'complete refusal',
      owner_scope: 'owner-a',
      run_id: 'run-1',
      writer_fence: '1',
      stored_fence: '2',
    };
    assert.throws(
      callAny,
      (err) => err.kind === 'G_CHECKPOINT_WRITE_FENCE' &&
        err.code === 'G_CHECKPOINT_WRITE_FENCE' &&
        err.writerFence === '1' &&
        err.storedFence === '2'
    );
  } finally {
    base.release();
  }
});

await check('T8c: MemoryCheckpointStore compares BigInt fences above 2^53 - 1 numerically', async () => {
  const store = new MemoryCheckpointStore();
  // Number(9007199254740993n) === Number(9007199254740992n) === 9007199254740992, so Number coercion would accept writer 9007199254740992n against stored 9007199254740993n.
  const fCoerceWriter = 9007199254740992n;
  const fLow = 9007199254740993n;
  const fHigh = 10000000000000000n;
  assert.equal(store.raiseFence('owner-a', 'run-bigint', fLow.toString()), fLow);
  assert.throws(
    () => store.save(
      { id: 'cp-bigint-coerce', thread_id: 'thread-bigint', step: 1 },
      { ownerScope: 'owner-a', runId: 'run-bigint', fence: fCoerceWriter.toString() }
    ),
    (err) => err.code === 'G_CHECKPOINT_WRITE_FENCE' &&
      err.storedFence === fLow.toString() &&
      err.writerFence === fCoerceWriter.toString()
  );
  assert.equal(store.loadById('cp-bigint-coerce'), null);

  // Lexicographically '9007199254740993' > '10000000000000000', but numerically 10000000000000000n > 9007199254740993n.
  assert.equal(store.raiseFence('owner-a', 'run-bigint', fHigh.toString()), fHigh);
  assert.equal(store.loadFence('owner-a', 'run-bigint'), fHigh);

  // Saving with fLow (< fHigh) must be refused even though fLow.toString() > fHigh.toString() lexicographically.
  assert.throws(
    () => store.save(
      { id: 'cp-bigint-stale', thread_id: 'thread-bigint', step: 1 },
      { ownerScope: 'owner-a', runId: 'run-bigint', fence: fLow.toString() }
    ),
    (err) => err.code === 'G_CHECKPOINT_WRITE_FENCE' &&
      err.storedFence === fHigh.toString() &&
      err.writerFence === fLow.toString()
  );
  assert.equal(store.loadById('cp-bigint-stale'), null);

  // Saving with fHigh + 1n succeeds and advances stored fence.
  const fNext = fHigh + 1n;
  store.save(
    { id: 'cp-bigint-ok', thread_id: 'thread-bigint', step: 2 },
    { ownerScope: 'owner-a', runId: 'run-bigint', fence: fNext.toString() }
  );
  assert.equal(store.loadById('cp-bigint-ok')?.id, 'cp-bigint-ok');
  assert.equal(store.loadFence('owner-a', 'run-bigint'), fNext);
});

// --- a synchronous tool in a build without threads ---------------------------------------------------------------------

await check('awaiting a synchronous tool ends with a typed refusal, and the tool does not run', async () => {
  const end = begin(10, 0, 0);
  try {
    // Runs the host until the coroutine has finished or nothing is left to run: no task ready and no turn scheduled.
    assert.ok(await pump(() => state() !== 0 || module._ng_check_idle() === 1));
    assert.notEqual(state(), 0, 'the loop has nothing left to run and the await has not settled');
    assert.equal(state(), 1, JSON.stringify(report()));
    const found = report();
    assert.equal(found.outcome, 'exception', JSON.stringify(found));
    assert.equal(found.typed, true, JSON.stringify(found.error));
    assert.equal(found.configuration_failure, true);
    assert.equal(found.refused_before_running, true, 'the refusal says that the tool did not run');
    assert.equal(found.retryable, false);
    assert.equal(found.executed, 0, 'execute() was called');
  } finally {
    end();
  }
});

if (typeof module._ng_sqlite_create === 'function') {
  await check('sqliteStores (memory and NODEFS directory) completes all immediate operations in one host step', async () => {
    const memStores = sqliteStores(module, { memory: true });
    try {
      const endMem = begin(1, memStores, null);
      try {
        assert.ok(await pump(() => state() !== 0));
        assert.equal(state(), 1, JSON.stringify(report()));
        assert.ok(report().calls >= 100, `${report().calls} calls`);
        assert.equal(module._ng_check_steps(), 1);
      } finally {
        endMem();
      }
    } finally {
      memStores.close();
    }

    const tempDir = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-js-stores-sqlite-'));
    try {
      const fileStores = sqliteStores(module, { directory: tempDir });
      try {
        const endFile = begin(1, fileStores, null);
        try {
          assert.ok(await pump(() => state() !== 0));
          assert.equal(state(), 1, JSON.stringify(report()));
          assert.ok(report().calls >= 100, `${report().calls} calls`);
          assert.equal(module._ng_check_steps(), 1);
        } finally {
          endFile();
        }
      } finally {
        fileStores.close();
      }
    } finally {
      fs.rmSync(tempDir, { recursive: true, force: true });
    }
  });

  await check('native C++ SqliteStoreSet (checkpoint, transition, program and grant stores) runs inline in one host step', async () => {
    const tempDir = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-native-sqlite-'));
    try {
      const fileStores = sqliteStores(module, { directory: tempDir });
      try {
        assert.equal(module._ng_check_begin(11, fileStores.sqliteSet, 0), 0, text(module._ng_check_report()));
        try {
          assert.ok(await pump(() => state() !== 0));
          assert.equal(state(), 1, JSON.stringify(report()));
          const found = report();
          assert.equal(found.admitted, true);
          assert.equal(found.status, 'completed');
          assert.equal(found.run_read_back, true);
          assert.equal(found.head_read_back, true);
          assert.equal(found.version_read_back, true);
          assert.equal(found.grant_read_back, true);
          assert.equal(module._ng_check_steps(), 1);
        } finally {
          module._ng_check_end();
        }
      } finally {
        fileStores.close();
      }
    } finally {
      fs.rmSync(tempDir, { recursive: true, force: true });
    }
  });
}

// ---------------------------------------------------------------------------------------------------------------
// Format v3 binary bridge and read routing suites (Slice 13a).
if (typeof module._ng_check_v3_fixture_setup === 'function') {
  const {
    memoryStores: makeMemoryStores,
    binaryMemoryStores: makeMemoryV3Stores,
    getBinaryMemoryController,
    setBinaryMemoryNextFault,
    releaseStores,
  } = await import(new URL('../stores.mjs', import.meta.url).href);
  const fs = await import('node:fs');
  const { pathToFileURL } = await import('node:url');

  const expectEq = (actual, expected, label) => {
    if (actual !== expected) {
      throw new Error(`${label}: expected ${JSON.stringify(expected)}, got ${JSON.stringify(actual)}`);
    }
  };
  const expectTrue = (cond, label) => {
    if (!cond) throw new Error(`${label}: condition failed`);
  };

  const freeHandle = (handle) => {
    if (!handle) return;
    if (typeof releaseStores === 'function') releaseStores(module, handle);
    else if (typeof module._ng_js_stores_free === 'function') module._ng_js_stores_free(handle);
  };

  const adaptOpts = (stores, contractVersion, requireV3 = false) => {
    const handle = register(stores);
    try {
      return JSON.parse(text(module._ng_check_adapt_opts(handle, contractVersion, requireV3 ? 1 : 0)));
    } finally {
      freeHandle(handle);
    }
  };

  const beginOpts = (scenario, plain, other, plainContract = 2, otherContract = 3) => {
    if (module._ng_check_begin_opts(scenario, plain, other, plainContract, otherContract) !== 0) {
      throw new Error(`ng_check_begin_opts failed for scenario ${scenario}: ${text(module._ng_check_report())}`);
    }
  };

  const drainHost = async (stopWhen = () => false, { rounds = 3000, tasks = 5000 } = {}) => {
    for (let round = 0; round < rounds; round++) {
      let ran = 0;
      while (state() === 0 && !stopWhen() && ran < tasks && module._ng_check_step() !== 0) ran++;
      if (state() !== 0 || stopWhen()) return;
      if (module._ng_check_idle() === 1 && bridge().waiting === 0) {
        throw new Error(`scenario ${state()} stopped with idle host and no pending promises`);
      }
      await new Promise((resolve) => setTimeout(resolve, 1));
    }
    throw new Error('v3 host loop did not settle within round budget');
  };

  const callFixture = (fn, reqBytes) => {
    const len = reqBytes ? reqBytes.byteLength : 0;
    const ptr = module._ng_store_alloc(Math.max(1, len));
    if (!ptr) throw new Error('fixture alloc failed');
    try {
      if (len > 0) module.HEAPU8.set(reqBytes, ptr >>> 0);
      const replyLen = fn(ptr >>> 0, len);
      if (replyLen < 0) throw new Error(text(module._ng_check_v3_fixture_error()) || 'v3 fixture error');
      const replyPtr = module._ng_check_v3_fixture_reply_ptr() >>> 0;
      return replyLen > 0 ? module.HEAPU8.slice(replyPtr, replyPtr + replyLen) : new Uint8Array(0);
    } finally {
      module._ng_store_free(ptr);
    }
  };

  const callFixtureHeader = (fixtureId) => {
    const replyLen = module._ng_check_v3_fixture_header(fixtureId);
    if (replyLen < 0) throw new Error(text(module._ng_check_v3_fixture_error()) || 'v3 fixture header error');
    const replyPtr = module._ng_check_v3_fixture_reply_ptr() >>> 0;
    return replyLen > 0 ? module.HEAPU8.slice(replyPtr, replyPtr + replyLen) : new Uint8Array(0);
  };

  const makeV3Transitions = (fixtureId, {
    hasLegacyData = false,
    asyncDelayMs = -1,
    omitOptionalV2 = false,
    onSegments = null,
    overrides = null,
  } = {}) => {
    const wrap = (fn) => (...args) => {
      if (asyncDelayMs < 0) return fn(...args);
      return new Promise((resolve, reject) => {
        setTimeout(() => {
          try {
            resolve(fn(...args));
          } catch (error) {
            reject(error);
          }
        }, asyncDelayMs);
      });
    };

    const base = {};
    if (hasLegacyData) {
      const v2SetId = module._ng_check_v3_fixture_v2_set(fixtureId);
      if (v2SetId > 0) {
        const mem = makeMemoryStores(module, { set: v2SetId });
        Object.assign(base, mem.transitions);
        if (omitOptionalV2) {
          delete base.loadRunPublicationHead;
          delete base.loadCommandPublicationHead;
        }
      }
    }

    const transitions = {
      ...base,
      contractVersion: 3,
      hasLegacyData,
      readHeaderAndProfiles: wrap(() => callFixtureHeader(fixtureId)),
      fetchLayout: wrap((req) =>
        callFixture((ptr, len) => module._ng_check_v3_fixture_layout(fixtureId, ptr, len), req)),
      fetchSegments: wrap((req) => {
        if (onSegments) onSegments(req);
        return callFixture((ptr, len) => module._ng_check_v3_fixture_segments(fixtureId, ptr, len), req);
      }),
    };
    if (overrides) Object.assign(transitions, overrides);
    return transitions;
  };

  const runV3Scenario = async (scenario, transitions, contractVersion = 3) => {
    const handle = register({ transitions });
    try {
      beginOpts(scenario, 0, handle, 2, contractVersion);
      await drainHost();
      return { endState: state(), r: report() };
    } finally {
      module._ng_check_end();
      freeHandle(handle);
    }
  };

  await check('v3 contract negotiation validates contractVersion, hasLegacyData, and required methods', async () => {
    const v2Mem = makeMemoryStores(module);
    try {
      const noTransitions = adaptOpts({}, 3, true);
      expectEq(noTransitions.ok, true, 'empty stores v3');
      expectEq(noTransitions.members.length, 0, 'empty stores members');

      const v2AsV3 = adaptOpts({ transitions: v2Mem.transitions }, 3, true);
      expectEq(v2AsV3.ok, false, 'v2 store under v3 request');
      expectEq(v2AsV3.type, 'invalid_argument', 'v2 store under v3 type');

      const v3Minimal = {
        contractVersion: 3,
        hasLegacyData: false,
        readHeaderAndProfiles: () => new Uint8Array(0),
        fetchLayout: () => new Uint8Array(0),
        fetchSegments: () => new Uint8Array(0),
      };
      const v3Ok = adaptOpts({ transitions: v3Minimal }, 3, true);
      expectEq(v3Ok.ok, true, 'v3 read-only adapt');
      expectTrue(v3Ok.members.includes('transitions'), 'v3 read-only includes transitions');

      const v3AsV2 = adaptOpts({ transitions: v3Minimal }, 2, false);
      expectEq(v3AsV2.ok, false, 'v3 store under v2 request');
      expectEq(v3AsV2.type, 'invalid_argument', 'v3 store under v2 type');

      for (const method of ['readHeaderAndProfiles', 'fetchLayout', 'fetchSegments']) {
        const broken = { ...v3Minimal };
        delete broken[method];
        const res = adaptOpts({ transitions: broken }, 3, true);
        expectEq(res.ok, false, `missing ${method}`);
        expectEq(res.type, 'invalid_argument', `missing ${method} type`);
      }

      for (const badVer of ['3', 4, 3.5]) {
        const res = adaptOpts({ transitions: { ...v3Minimal, contractVersion: badVer } }, 3, true);
        expectEq(res.ok, false, `bad contractVersion ${badVer}`);
        expectEq(res.type, 'invalid_argument', `bad contractVersion ${badVer} type`);
      }

      for (const badFlag of ['false', 0]) {
        const res = adaptOpts({ transitions: { ...v3Minimal, hasLegacyData: badFlag } }, 3, true);
        expectEq(res.ok, false, `bad hasLegacyData ${String(badFlag)}`);
        expectEq(res.type, 'invalid_argument', `bad hasLegacyData ${String(badFlag)} type`);
      }

      const v3MissingV2 = adaptOpts({ transitions: { ...v3Minimal, hasLegacyData: true } }, 3, true);
      expectEq(v3MissingV2.ok, false, 'hasLegacyData:true without v2 methods');
      expectEq(v3MissingV2.type, 'invalid_argument', 'hasLegacyData:true missing v2 type');
    } finally {
      v2Mem.release();
    }
  });

  await check('v3 scenario 12 pure-v3 parity passes synchronously and asynchronously', async () => {
    try {
      expectEq(module._ng_check_v3_fixture_setup(0), 0, 'setup mode 0');
      const syncRes = await runV3Scenario(12, makeV3Transitions(0, { hasLegacyData: false, asyncDelayMs: -1 }));
      expectEq(syncRes.endState, 1, 'sync scenario 12 state');
      expectEq(syncRes.r.ok, true, 'sync scenario 12 ok');
      expectEq(syncRes.r.mismatches.length, 0, 'sync scenario 12 mismatches');
      expectTrue(syncRes.r.checked_count > 0, 'sync scenario 12 checked_count');
      expectEq(syncRes.r.host_steps, 1, 'sync scenario 12 runs in one host step');
      expectTrue(syncRes.r.binary_calls_delta > 0, 'sync scenario 12 binary_calls');
      expectEq(syncRes.r.pending_delta, 0, 'sync scenario 12 pending');

      const asyncRes = await runV3Scenario(12, makeV3Transitions(0, { hasLegacyData: false, asyncDelayMs: 1 }));
      expectEq(asyncRes.endState, 1, 'async scenario 12 state');
      expectEq(asyncRes.r.ok, true, 'async scenario 12 ok');
      expectEq(asyncRes.r.mismatches.length, 0, 'async scenario 12 mismatches');
      expectTrue(asyncRes.r.binary_calls_delta > 0, 'async scenario 12 binary_calls');
      expectTrue(asyncRes.r.pending_delta > 0, 'async scenario 12 pending');
      expectEq(asyncRes.r.completed_delta, asyncRes.r.pending_delta, 'async scenario 12 completed');
      expectEq(asyncRes.r.dropped_delta, 0, 'async scenario 12 dropped');
      expectEq(asyncRes.r.waiting, 0, 'async scenario 12 waiting');
    } finally {
      module._ng_check_v3_fixture_reset();
    }
  });

  await check('v3 scenario 13 mixed + V3Seeded parity passes with full and fallback v2 methods', async () => {
    try {
      expectEq(module._ng_check_v3_fixture_setup(1), 1, 'setup mode 1');
      const fullRes = await runV3Scenario(13, makeV3Transitions(1, { hasLegacyData: true, asyncDelayMs: 1 }));
      expectEq(fullRes.endState, 1, 'mixed scenario 13 full state');
      expectEq(fullRes.r.ok, true, 'mixed scenario 13 full ok');
      expectEq(fullRes.r.mismatches.length, 0, 'mixed scenario 13 full mismatches');

      const fallbackRes = await runV3Scenario(
        13, makeV3Transitions(1, { hasLegacyData: true, asyncDelayMs: 0, omitOptionalV2: true }));
      expectEq(fallbackRes.endState, 1, 'mixed scenario 13 fallback state');
      expectEq(fallbackRes.r.ok, true, 'mixed scenario 13 fallback ok');
      expectEq(fallbackRes.r.mismatches.length, 0, 'mixed scenario 13 fallback mismatches');
    } finally {
      module._ng_check_v3_fixture_reset();
    }
  });

  await check('v3 scenario 14 refuses dual layout, orphan seeded, and stale seeded child rows', async () => {
    try {
      expectEq(module._ng_check_v3_fixture_setup(1), 1, 'setup mode 1');
      const res = await runV3Scenario(14, makeV3Transitions(1, { hasLegacyData: true, asyncDelayMs: 0 }));
      expectEq(res.endState, 1, 'scenario 14 state');
      expectEq(res.r.rows.length, 3, 'scenario 14 rows count');
      for (const row of res.r.rows) {
        expectEq(row.outcome, 'exception', `scenario 14 row ${row.call ?? ''} failed`);
        expectEq(row.type, 'invalid_argument', 'scenario 14 row invalid_argument');
      }
    } finally {
      module._ng_check_v3_fixture_reset();
    }
  });

  await check('v3 scenario 15 handles header/profile/codec/cbor errors and 1-time UnknownProfile recovery', async () => {
    const zstdSupported = module._ng_check_zstd_supported() === 1;
    try {
      expectEq(module._ng_check_v3_fixture_setup(2), 2, 'setup mode 2');
      for (const errMode of [1, 2, 3, 4, 6, 7, 8]) {
        module._ng_check_v3_fixture_set_error_mode(2, errMode);
        const res = await runV3Scenario(15, makeV3Transitions(2, { hasLegacyData: false, asyncDelayMs: 0 }));
        expectEq(res.endState, 1, `scenario 15 mode ${errMode} state`);
        if (errMode === 4 && zstdSupported) {
          expectEq(res.r.rows[0].outcome, 'value', 'mode 4 zstd succeeds when compiled with Zstd');
        } else {
          expectEq(res.r.rows[0].outcome, 'exception', `scenario 15 mode ${errMode} must fail`);
          if (errMode === 4) {
            expectTrue(/CodecUnavailable|decoder/i.test(res.r.rows[0].message), 'mode 4 CodecUnavailable message');
          }
        }
      }
      module._ng_check_v3_fixture_set_error_mode(2, 5);
      const recoverRes = await runV3Scenario(15, makeV3Transitions(2, { hasLegacyData: false, asyncDelayMs: 1 }));
      expectEq(recoverRes.endState, 1, 'scenario 15 mode 5 state');
      expectEq(recoverRes.r.rows[0].outcome, 'value', 'scenario 15 mode 5 recovers on profile refresh');
    } finally {
      module._ng_check_v3_fixture_reset();
    }
  });

  await check('v3 scenario 16 rejects bad transport frames, throws, rejections, and read-only writes', async () => {
    try {
      expectEq(module._ng_check_v3_fixture_setup(2), 2, 'setup mode 2');
      module._ng_check_v3_fixture_set_error_mode(2, 0);

      const oversizedHeader = new Uint8Array(43);
      oversizedHeader.set([0x4e, 0x47, 0x56, 0x33, 1, 1], 0);
      const dv = new DataView(oversizedHeader.buffer);
      dv.setBigInt64(6, 1n, true);   // id
      dv.setBigInt64(14, 3n, true);  // format_version
      dv.setBigInt64(22, 3n, true);  // write_format
      dv.setBigInt64(30, 1n, true);  // metadata_version
      oversizedHeader[38] = 0;       // opt data_version = none
      dv.setUint32(39, 0xffffffff, true); // profile_count

      const badHeaderOverrides = [
        { label: 'non-Uint8Array sync', overrides: { readHeaderAndProfiles: () => ({}) } },
        { label: 'non-Uint8Array async', overrides: { readHeaderAndProfiles: async () => ({}) } },
        { label: 'bad magic', overrides: { readHeaderAndProfiles: () => new Uint8Array([0, 1, 2, 3, 4, 5]) } },
        { label: 'bad version', overrides: { readHeaderAndProfiles: () => new Uint8Array([0x4e, 0x47, 0x56, 0x33, 2, 1, 0]) } },
        { label: 'truncated header', overrides: { readHeaderAndProfiles: () => new Uint8Array([0x4e, 0x47, 0x56, 0x33, 1, 1, 0, 0]) } },
        { label: 'oversized count', overrides: { readHeaderAndProfiles: () => oversizedHeader } },
        { label: 'sync throw', overrides: { readHeaderAndProfiles: () => { throw new Error('sync boom'); } } },
        { label: 'async reject', overrides: { readHeaderAndProfiles: () => Promise.reject(new RangeError('async boom')) } },
        { label: 'bad layout frame', overrides: { fetchLayout: async () => new Uint8Array([1, 2, 3, 4, 5, 6]) } },
        { label: 'segments reject', overrides: { fetchSegments: () => Promise.reject(new Error('seg boom')) } },
      ];

      for (const spec of badHeaderOverrides) {
        const res = await runV3Scenario(16, makeV3Transitions(2, { hasLegacyData: false, overrides: spec.overrides }));
        expectEq(res.endState, 1, `scenario 16 ${spec.label} state`);
        expectEq(res.r.rows.length, 7, `scenario 16 ${spec.label} row count`);
        expectEq(res.r.rows[0].outcome, 'exception', `scenario 16 ${spec.label} load fails`);
        for (let i = 1; i < 7; i++) {
          expectEq(res.r.rows[i].outcome, 'exception', `scenario 16 ${spec.label} row ${i} fails`);
          expectEq(res.r.rows[i].type, 'logic_error', `scenario 16 ${spec.label} row ${i} type`);
        }
      }

      // Blocking #2 guard: hasLegacyData: false with leftover v2 write functions defined must refuse without invoking them.
      let leftoverWriteCalls = 0;
      const leftoverWrites = {};
      for (const name of [
        'comparePublish',
        'comparePublishExecution',
        'comparePublishTakeover',
        'comparePublishTakeoverExecution',
        'insertChildRelation',
        'updateChildRelation',
      ]) {
        leftoverWrites[name] = () => {
          leftoverWriteCalls++;
          throw new Error(`unexpected v2 write call: ${name}`);
        };
      }
      const roRes = await runV3Scenario(16, makeV3Transitions(2, { hasLegacyData: false, overrides: leftoverWrites }));
      expectEq(roRes.endState, 1, 'scenario 16 leftover v2 writes state');
      expectEq(roRes.r.rows.length, 7, 'scenario 16 leftover v2 writes row count');
      expectEq(roRes.r.rows[0].outcome, 'value', 'scenario 16 valid load succeeds even with leftover write methods');
      for (let i = 1; i < 7; i++) {
        expectEq(roRes.r.rows[i].outcome, 'exception', `scenario 16 leftover write row ${i} fails`);
        expectEq(roRes.r.rows[i].type, 'logic_error', `scenario 16 leftover write row ${i} type`);
      }
      expectEq(leftoverWriteCalls, 0, 'hasLegacyData:false never calls leftover v2 write methods');
    } finally {
      module._ng_check_v3_fixture_reset();
    }
  });

  await check('v3 scenario 17 drops late binary Promise settlements on cancel and loop end', async () => {
    try {
      expectEq(module._ng_check_v3_fixture_setup(2), 2, 'setup mode 2');
      expectEq(module._ng_check_v3_fixture_setup(0), 0, 'setup mode 0');
      module._ng_check_v3_fixture_set_error_mode(2, 0);

      // Case A: cancel while fetchLayout Promise is pending
      let resolveLayout;
      const layoutGate = new Promise((resolve) => { resolveLayout = resolve; });
      const handleA = register({
        transitions: makeV3Transitions(2, {
          hasLegacyData: false,
          overrides: { fetchLayout: () => layoutGate },
        }),
      });
      try {
        beginOpts(17, 0, handleA, 2, 3);
        await drainHost(() => Boolean(report().started) && bridge().waiting === 1);
        const droppedBefore = bridge().dropped;
        module._ng_check_cancel();
        await drainHost();
        expectEq(state(), 2, 'scenario 17 cancel endState');
        const rep = report();
        expectTrue(rep.cancelled !== undefined, 'scenario 17 cancelled recorded');
        resolveLayout(new Uint8Array([0x4e, 0x47, 0x56, 0x33, 1, 3, 0, 0, 0, 0]));
        await new Promise((resolve) => setTimeout(resolve, 1));
        expectEq(bridge().dropped, droppedBefore + 1, 'late layout settlement dropped on cancel');
        expectEq(bridge().waiting, 0, 'waiting returns to 0 after cancel');
      } finally {
        module._ng_check_end();
        freeHandle(handleA);
      }

      // Case B: destroy loop while readHeaderAndProfiles Promise is pending
      let resolveHeader;
      const headerGate = new Promise((resolve) => { resolveHeader = resolve; });
      const handleB = register({
        transitions: makeV3Transitions(2, {
          hasLegacyData: false,
          overrides: { readHeaderAndProfiles: () => headerGate },
        }),
      });
      try {
        beginOpts(17, 0, handleB, 2, 3);
        await drainHost(() => Boolean(report().started) && bridge().waiting === 1);
        const droppedBefore = bridge().dropped;
        module._ng_check_end();
        resolveHeader(callFixtureHeader(2));
        await new Promise((resolve) => setTimeout(resolve, 1));
        expectEq(bridge().dropped, droppedBefore + 1, 'late header settlement dropped on loop end');
        expectEq(bridge().waiting, 0, 'waiting returns to 0 after loop end');
      } finally {
        module._ng_check_end();
        freeHandle(handleB);
      }

      // Case C: subsequent scenario 12 succeeds cleanly
      const followUp = await runV3Scenario(12, makeV3Transitions(0, { hasLegacyData: false, asyncDelayMs: -1 }));
      expectEq(followUp.endState, 1, 'follow-up scenario 12 state');
      expectEq(followUp.r.ok, true, 'follow-up scenario 12 ok');
      expectEq(followUp.r.mismatches.length, 0, 'follow-up scenario 12 mismatches');
    } finally {
      module._ng_check_v3_fixture_reset();
    }
  });

  await check('v3 binary bridge survives WASM memory.grow inside fetchSegments', async () => {
    try {
      expectEq(module._ng_check_v3_fixture_setup(0), 0, 'setup mode 0');
      let grew = false;
      const triggerGrow = () => {
        if (grew) return;
        const startBuf = module.HEAPU8.buffer;
        const allocs = [];
        try {
          for (let i = 0; i < 32 && module.HEAPU8.buffer === startBuf; i++) {
            const p = module._ng_store_alloc(4 * 1024 * 1024);
            if (!p) break;
            allocs.push(p);
          }
          grew = module.HEAPU8.buffer !== startBuf;
        } finally {
          for (const p of allocs) module._ng_store_free(p);
        }
      };

      const syncGrow = await runV3Scenario(
        12, makeV3Transitions(0, { hasLegacyData: false, asyncDelayMs: -1, onSegments: triggerGrow }));
      expectTrue(grew, 'HEAPU8 buffer grew during sync fetchSegments');
      expectEq(syncGrow.endState, 1, 'sync grow scenario 12 state');
      expectEq(syncGrow.r.ok, true, 'sync grow scenario 12 ok');
      expectEq(syncGrow.r.mismatches.length, 0, 'sync grow scenario 12 mismatches');

      grew = false;
      const asyncGrow = await runV3Scenario(
        12, makeV3Transitions(0, { hasLegacyData: false, asyncDelayMs: 0, onSegments: triggerGrow }));
      expectTrue(grew, 'HEAPU8 buffer grew during async fetchSegments');
      expectEq(asyncGrow.endState, 1, 'async grow scenario 12 state');
      expectEq(asyncGrow.r.ok, true, 'async grow scenario 12 ok');
      expectEq(asyncGrow.r.mismatches.length, 0, 'async grow scenario 12 mismatches');
    } finally {
      module._ng_check_v3_fixture_reset();
    }
  });

  if (fs.existsSync(path.join(directory, 'neograph_module.mjs')) &&
      fs.existsSync(path.join(directory, 'neograph.mjs'))) {
    await check('neograph.mjs programs() contractVersion 3 validation handles absent, v2, and v3 stores', async () => {
      const { load } = await import(pathToFileURL(path.join(directory, 'neograph.mjs')).href);
      const ng = await load();
      const mem = ng.memoryStores();
      const provider = { baseUrl: 'http://127.0.0.1:1', path: '/v1/chat/completions', model: 'm' };
      try {
        // Omitted transitions with contractVersion: 3 must not throw TypeError on transitions lookup.
        const pOmitted = ng.programs({ provider, stores: { programs: mem.programs }, contractVersion: 3 });
        pOmitted.release();

        let badContractErr = null;
        try {
          ng.programs({ provider, stores: mem, contractVersion: 4 });
        } catch (err) {
          badContractErr = err;
        }
        expectTrue(badContractErr !== null, 'contractVersion: 4 throws');

        let mismatchErr = null;
        try {
          ng.programs({ provider, stores: { transitions: mem.transitions }, contractVersion: 3 });
        } catch (err) {
          mismatchErr = err;
        }
        expectTrue(mismatchErr !== null, 'v2 transitions under contractVersion: 3 throws');

        const v3Transitions = {
          contractVersion: 3,
          hasLegacyData: false,
          readHeaderAndProfiles: () => new Uint8Array(0),
          fetchLayout: () => new Uint8Array(0),
          fetchSegments: () => new Uint8Array(0),
        };
        const pV3 = ng.programs({ provider, stores: { transitions: v3Transitions }, contractVersion: 3 });
        pV3.release();

        let sqliteV3Err = null;
        try {
          ng.programs({ provider, stores: { memory: true }, contractVersion: 3 });
        } catch (err) {
          sqliteV3Err = err;
        }
        expectTrue(sqliteV3Err !== null, 'contractVersion: 3 with SQLite memory store throws');
      } finally {
        mem.release();
      }
    });
  }

  const setAdaptConfig = (slot, cfg) => {
    if (!cfg) {
      module._ng_check_set_v3_adapt_config(slot, 0);
      return;
    }
    const s = JSON.stringify(cfg);
    const len = module.lengthBytesUTF8(s) + 1;
    const ptr = module._ng_store_alloc(len);
    try {
      module.stringToUTF8(s, ptr, len);
      module._ng_check_set_v3_adapt_config(slot, ptr);
    } finally {
      module._ng_store_free(ptr);
    }
  };

  await check('v3 scenario 18 AwaitInterleave read-set claim races (budget spend, takeover, stale fence)', async () => {
    const v3 = makeMemoryV3Stores(module, { async: true });
    let plainPaused = [];
    let plainSignalWaiters = [];
    let otherCount = 0;
    const waitForPlainPaused = () =>
      plainPaused.length > 0
        ? Promise.resolve()
        : new Promise((resolve) => plainSignalWaiters.push(resolve));
    const plainTransitions = {
      ...v3.transitions,
      commitBatch: (reqBytes) =>
        new Promise((resolve, reject) => {
          plainPaused.push(() =>
            Promise.resolve(v3.transitions.commitBatch(reqBytes)).then(resolve, reject));
          const waiters = plainSignalWaiters.splice(0, plainSignalWaiters.length);
          for (const w of waiters) w();
        }),
    };
    const otherTransitions = {
      ...v3.transitions,
      commitBatch: async (reqBytes) => {
        otherCount += 1;
        if (otherCount <= 3) return v3.transitions.commitBatch(reqBytes);
        await waitForPlainPaused();
        const res = await v3.transitions.commitBatch(reqBytes);
        const fn = plainPaused.shift();
        if (fn) setTimeout(fn, 0);
        return res;
      },
    };
    const hPlain = register({ ...v3, transitions: plainTransitions });
    const hOther = register({ ...v3, transitions: otherTransitions });
    try {
      beginOpts(18, hPlain, hOther, 3, 3);
      await drainHost();
      const r = report();
      expectEq(state(), 1, 'scenario 18 finished');
      expectEq(r.a_plain_status, 'refused', 'race a plain refused');
      expectEq(r.a_plain_refusal, 'budget_exceeded', 'race a refusal reason');
      expectEq(r.a_other_status, 'applied', 'race a other won');
      expectEq(r.b_plain_status, 'refused', 'race b plain refused');
      expectEq(r.b_plain_refusal, 'fence_mismatch', 'race b refusal reason');
      expectEq(r.b_other, 'published', 'race b takeover won');
      expectEq(r.c_plain, 'stale', 'race c superseded writer stale');
      expectEq(r.c_other, 'published', 'race c takeover won');
    } finally {
      module._ng_check_end();
      freeHandle(hPlain);
      freeHandle(hOther);
      v3.release();
    }
  });

  await check('v3 scenario 19 queues N=4 concurrent writes into 1 commitBatch bridge call', async () => {
    const batchCounts = [];
    const v3 = makeMemoryV3Stores(module, {
      async: true,
      onCommitBatch: (n) => batchCounts.push(n),
    });
    const h = register(v3);
    try {
      beginOpts(19, h, 0, 3, 2);
      await drainHost();
      const r = report();
      expectEq(state(), 1, 'scenario 19 finished');
      expectEq(batchCounts.length, 2, 'cold owner init plus 1 coalesced N=4 commitBatch call');
      expectEq(batchCounts[0], 1, 'seed commit ran alone to allocate cold owner ordinal');
      expectEq(batchCounts[1], 4, 'all 4 writes coalesced into 1 batch');
      expectEq(r.verdicts.length, 4, '4 verdicts returned');
      for (let i = 0; i < 4; i++) expectEq(r.verdicts[i], 'published', `verdict[${i}] published`);
      expectEq(r.all_loaded, true, 'all 4 runs readable after batch commit');
    } finally {
      module._ng_check_end();
      freeHandle(h);
      v3.release();
    }
  });

  await check('v3 scenario 20 cancels 1 caller mid-batch without orphaning concurrent peers', async () => {
    const v3 = makeMemoryV3Stores(module, { async: true });
    let releaseCommit = null;
    let commitSeen = 0;
    const wrapped = {
      ...v3.transitions,
      commitBatch: (reqBytes) =>
        new Promise((resolve, reject) => {
          commitSeen += 1;
          if (commitSeen === 1) {
            Promise.resolve(v3.transitions.commitBatch(reqBytes)).then(resolve, reject);
            return;
          }
          releaseCommit = () => Promise.resolve(v3.transitions.commitBatch(reqBytes)).then(resolve, reject);
        }),
    };
    const h = register({ ...v3, transitions: wrapped });
    try {
      const before = bridge();
      beginOpts(20, h, 0, 3, 2);
      await drainHost(() => commitSeen === 2);
      expectEq(commitSeen, 2, 'owner init + coalesced batch reached host before cancel');
      module._ng_check_cancel();
      for (let i = 0; i < 64 && module._ng_check_step() !== 0; i++) {}
      releaseCommit();
      await drainHost();
      const r = report();
      const after = bridge();
      expectEq(state(), 1, 'scenario 20 finished');
      expectEq(r.drop_cancelled, true, 'cancelled caller observed cancellation');
      expectEq(r.keep1, 'published', 'first peer published');
      expectEq(r.keep3, 'published', 'third peer published');
      expectEq(r.keep1_loaded, true, 'first peer readable');
      expectEq(r.keep3_loaded, true, 'third peer readable');
      expectEq(after.waiting, before.waiting, 'no leaked waiting bridge calls');
    } finally {
      module._ng_check_end();
      freeHandle(h);
      v3.release();
    }
  });

  await check('v3 scenario 21 mixed v2 -> v3 lazy per-stream seeding preserves v2 heads and splices reads', async () => {
    const v2Mem = makeMemoryStores(module);
    const v3 = makeMemoryV3Stores(module, { async: true, hasLegacyData: true, legacyTransitions: v2Mem.transitions });
    const hV3 = register(v3);
    const hV2 = register(v2Mem);
    try {
      beginOpts(21, hV3, hV2, 3, 2);
      await drainHost();
      const r = report();
      expectEq(state(), 1, 'scenario 21 finished');
      expectEq(r.pub3, 'published', 'seeded run pub3 published');
      expectEq(r.upd_v3, 'applied', 'seeded child update applied');
      expectEq(r.ins_v3, 'applied', 'new v3 child insert applied');
      expectEq(r.v2_run_untouched, true, 'raw v2 run head remained untouched');
      expectEq(r.v2_lin_untouched, true, 'raw v2 lineage remained untouched');
      expectEq(r.v2_rel_untouched, true, 'raw v2 relation head remained untouched');
      expectEq(r.run_matches, true, 'spliced run matches pub3');
      expectEq(r.events_count, 3, 'spliced events count');
      expectEq(r.effects_count, 1, 'spliced effects count');
      expectEq(r.commands_count, 2, 'spliced commands count');
      expectEq(r.contexts_count, 2, 'spliced contexts count');
      expectEq(r.hooks_count, 1, 'spliced hooks count');
      expectEq(r.hook_dispatched, true, 'hook state progressed cleanly across seam');
      expectEq(r.gen1_matches, true, 'generation 1 readable');
      expectEq(r.lineage_matches, true, 'lineage matches latest');
      expectEq(r.relations_count, 2, 'spliced relation rows union');
    } finally {
      module._ng_check_end();
      freeHandle(hV3);
      freeHandle(hV2);
      v3.release();
      v2Mem.release();
    }
  });

  if (module._ng_check_zstd_supported() === 1) {
    const dictMeta = JSON.parse(text(module._ng_check_train_v3_dict(7)));
    expectEq(dictMeta.ok, true, 'zstd dict training succeeded');
    const dictPtr = module._ng_check_v3_dict_ptr() >>> 0;
    const dictLen = module._ng_check_v3_dict_len();
    const dictBytes = module.HEAPU8.slice(dictPtr, dictPtr + dictLen);

    await check('v3 scenario 22 Slice 4c streamed Zstd K=4, warm cache vs cold re-feed, and conflict non-promotion', async () => {
      const v3 = makeMemoryV3Stores(module, { async: true, dictionaries: new Map([[7, dictBytes]]) });
      let plainCommits = 0;
      let pendingZ7 = [];
      const plainTransitions = {
        ...v3.transitions,
        commitBatch: (reqBytes) => {
          plainCommits += 1;
          if (plainCommits === 7) {
            return new Promise((resolve) => {
              pendingZ7.push(() => resolve(v3.transitions.commitBatch(reqBytes)));
            });
          }
          return v3.transitions.commitBatch(reqBytes);
        },
      };
      const otherTransitions = {
        ...v3.transitions,
        commitBatch: (reqBytes) =>
          Promise.resolve(v3.transitions.commitBatch(reqBytes)).then((res) => {
            const wake = pendingZ7.splice(0, pendingZ7.length);
            if (wake.length > 0) setTimeout(() => { for (const fn of wake) fn(); }, 0);
            return res;
          }),
      };

      const manifest = [{ id: 7, sha256: dictMeta.sha256, byte_length: dictMeta.byte_length }];
      const wp = { codec_id: 1, dictionary_id: 7, window_log: 10, level: 3, restart_frame_k: 4 };
      setAdaptConfig(0, { context_cache_budget_bytes: 4 * 1024 * 1024, write_profile: wp, manifest });
      setAdaptConfig(1, { context_cache_budget_bytes: 0, write_profile: wp, manifest });

      const hPlain = register({ ...v3, transitions: plainTransitions });
      const hOther = register({ ...v3, transitions: otherTransitions });
      try {
        beginOpts(22, hPlain, hOther, 3, 3);
        await drainHost();
        const r = report();
        expectEq(state(), 1, 'scenario 22 finished');
        expectEq(r.mid_size, 1, 'warm ContextCache holds 1 stream at seq 6');
        expectEq(r.mid_hits, 4, 'warm cache hit on seq 2,3,4 and seq 6 across K=4 restart');
        expectEq(r.mid_misses, 0, 'warm adapter had 0 cache misses during seq 1..6');
        expectEq(r.mid_evictions, 0, 'warm adapter had 0 evictions');
        expectEq(r.res_other7, 'published', 'cold adapter published z7');
        expectEq(r.res_plain7, 'conflict', 'losing writer saw conflict');
        expectEq(r.after_conflict_size, 0, 'conflict never promoted uncommitted context into ContextCache');
        expectEq(r.res_other8, 'published', 'cold re-feed seq 8 succeeded');
        expectEq(r.other_hits, 0, 'zero-budget adapter had 0 cache hits');
        expectTrue(r.other_misses >= 2, 'zero-budget adapter cold re-fed prior frame segments');
        expectEq(r.events_plain, 8, 'all 8 events readable from plain');
        expectEq(r.events_equal, true, 'plain and other read identical events');
        expectEq(r.run_matches_z8, true, 'run record matches seq 8');
      } finally {
        module._ng_check_end();
        freeHandle(hPlain);
        freeHandle(hOther);
        v3.release();
      }
    });

    await check('v3 scenario 23 Slice 4c fault non-promotion + recovery and dictionary manifest refusals', async () => {
      const wp = { codec_id: 1, dictionary_id: 7, window_log: 10, level: 3, restart_frame_k: 4 };
      const goodManifest = [{ id: 7, sha256: dictMeta.sha256, byte_length: dictMeta.byte_length }];

      // (a) Fault after encode never promotes into ContextCache, and retry recovers cleanly.
      {
        let commits = 0;
        let v3Ref = null;
        v3Ref = makeMemoryV3Stores(module, {
          async: true,
          dictionaries: new Map([[7, dictBytes]]),
          onCommitBatch: () => {
            commits += 1;
            if (commits === 2) setBinaryMemoryNextFault(v3Ref, 'AfterEncode');
          },
        });
        setAdaptConfig(0, { context_cache_budget_bytes: 4 * 1024 * 1024, write_profile: wp, manifest: goodManifest });
        const h = register(v3Ref);
        try {
          beginOpts(23, h, 0, 3, 2);
          await drainHost();
          const r = report();
          expectEq(state(), 1, 'fault recovery probe finished');
          expectEq(r.rows[0].outcome, 'value', 'seq 1 published');
          expectEq(r.cache_size_after_first, 1, 'seq 1 promoted context');
          expectEq(r.rows[1].outcome, 'exception', 'seq 2 hit injected fault');
          expectEq(r.cache_size_after_second, 0, 'fault never promoted uncommitted context');
          expectEq(r.rows[2].outcome, 'value', 'retry after fault published cleanly');
          expectEq(r.recovered_events, 2, 'all events readable after recovery');
        } finally {
          module._ng_check_end();
          freeHandle(h);
          v3Ref.release();
        }
      }

      // (b) Tampered digest, wrong byte_length, and absent host dictionary fail closed.
      const refusalCases = [
        {
          name: 'bad digest',
          dicts: new Map([[7, dictBytes]]),
          manifest: [{ id: 7, sha256: '0'.repeat(64), byte_length: dictMeta.byte_length }],
        },
        {
          name: 'bad byte length',
          dicts: new Map([[7, dictBytes]]),
          manifest: [{ id: 7, sha256: dictMeta.sha256, byte_length: dictMeta.byte_length + 1 }],
        },
        {
          name: 'absent host dictionary',
          dicts: new Map(),
          manifest: goodManifest,
        },
      ];
      for (const tc of refusalCases) {
        const v3Ref = makeMemoryV3Stores(module, { async: true, dictionaries: tc.dicts });
        setAdaptConfig(0, { context_cache_budget_bytes: 4 * 1024 * 1024, write_profile: wp, manifest: tc.manifest });
        const h = register(v3Ref);
        try {
          beginOpts(23, h, 0, 3, 2);
          await drainHost();
          const r = report();
          expectEq(state(), 1, `refusal probe (${tc.name}) settled cleanly`);
          expectEq(r.rows[0].outcome, 'exception', `refusal (${tc.name}) rejected write`);
        } finally {
          module._ng_check_end();
          freeHandle(h);
          v3Ref.release();
        }
      }
    });

    await check('v3 scenario 24 refreshes WriteCodecSetup across mid-demand-loop profiles refresh on all 4 write paths', async () => {
      const manifest = [{ id: 7, sha256: dictMeta.sha256, byte_length: dictMeta.byte_length }];
      // K=1 closes other's frame after each seed write so plain starting a streamed K=8 frame is valid, not FrameBroken.
      const wpOther = { codec_id: 1, dictionary_id: 7, window_log: 10, level: 3, restart_frame_k: 1 };
      const wpPlainCustom = { codec_id: 1, dictionary_id: 7, window_log: 10, level: 3, restart_frame_k: 8 };
      const variants = [
        { name: 'default-profile', plainCfg: { context_cache_budget_bytes: 0, manifest }, expectedPlainCodecId: 0 },
        {
          name: 'custom-k8-no-aliasing',
          plainCfg: { context_cache_budget_bytes: 4 * 1024 * 1024, write_profile: wpPlainCustom, manifest },
          expectedPlainCodecId: 1,
        },
      ];
      for (const variant of variants) {
        for (const subcase of [0, 1, 2, 3, 4, 5]) {
          const v3 = makeMemoryV3Stores(module, { async: true, dictionaries: new Map([[7, dictBytes]]) });
          const ctl = getBinaryMemoryController(v3);
          setAdaptConfig(0, variant.plainCfg);
          setAdaptConfig(1, { context_cache_budget_bytes: 0, write_profile: wpOther, manifest });
          module._ng_check_set_v3_subcase(subcase);
          const hPlain = register(v3);
          const hOther = register(v3);
          try {
            beginOpts(24, hPlain, hOther, 3, 3);
            await drainHost();
            const r = report();
            expectEq(state(), 1, `scenario 24 (${variant.name}, subcase ${subcase}) settled`);
            if (subcase === 0) {
              expectEq(r.status, 'published', 'compare_publish after refresh');
              expectEq(r.events_count, 1, 'prof-pub events');
            } else if (subcase === 1) {
              expectEq(r.status, 'applied', 'insert_child_relation after refresh');
              expectEq(r.relations_count, 2, 'prof-ins child rows');
            } else if (subcase === 2) {
              expectEq(r.status, 'applied', 'update_child_relation after refresh');
              expectEq(r.child_dispatched, true, 'prof-upd child state dispatched');
            } else if (subcase === 3) {
              expectEq(r.status, 'published', 'compare_publish_takeover after refresh');
              expectEq(r.fence, 2, 'prof-tk fence bumped');
            } else if (subcase === 4) {
              expectEq(r.status, 'published', 'absent new run ordinal_retry after stale profile cache');
              expectEq(r.events_count, 1, 'absent-new-run events');
            } else {
              expectEq(r.status_a, 'published', 'coalesced absent publish succeeded');
              expectEq(r.status_b, 'published', 'coalesced refresh publish succeeded');
              expectEq(r.both_verified, true, 'both coalesced histories verified');
            }
            const profs = ctl.profiles();
            expectEq(profs.length, 2, `profile count (${variant.name})`);
            expectEq(profs[0].codec_id, 1, `other writer profile 0 codec_id (${variant.name})`);
            expectEq(profs[0].restart_frame_k, 1, `host profile 0 kept K=1 (${variant.name})`);
            expectEq(profs[1].codec_id, variant.expectedPlainCodecId, `plain writer profile 1 codec_id (${variant.name})`);
            expectEq(profs[1].restart_frame_k, 8, `plain K=8 interned at profile 1 without aliasing (${variant.name})`);
          } finally {
            module._ng_check_end();
            freeHandle(hPlain);
            freeHandle(hOther);
            v3.release();
          }
        }
      }
    });
  } else {
    await check('v3 scenario 23 ZSTD=OFF fails closed with CodecUnavailable on codec 1 write', async () => {
      const v3Ref = makeMemoryV3Stores(module, { async: true });
      const wp = { codec_id: 1, dictionary_id: 7, window_log: 10, level: 3, restart_frame_k: 4 };
      setAdaptConfig(0, { context_cache_budget_bytes: 0, write_profile: wp, manifest: [] });
      const h = register(v3Ref);
      try {
        beginOpts(23, h, 0, 3, 2);
        await drainHost();
        const r = report();
        expectEq(state(), 1, 'ZSTD=OFF probe settled cleanly');
        expectEq(r.rows[0].outcome, 'exception', 'codec 1 write rejected under ZSTD=OFF');
        expectTrue(
          /codec|decoder|encoder|compression/i.test(r.rows[0].message),
          `expected CodecUnavailable message, got: ${r.rows[0].message}`,
        );
      } finally {
        module._ng_check_end();
        freeHandle(h);
        v3Ref.release();
      }
    });
  }

  await check('v3 scenario 25 rolls back multi-member commitBatch atomically when a later member throws', async () => {
    const configs = [{ name: 'default-profile', adaptCfg: null, asyncReject: false }];
    if (module._ng_check_zstd_supported() === 1) {
      const dm = JSON.parse(text(module._ng_check_train_v3_dict(7)));
      const dBytes = module.HEAPU8.slice(module._ng_check_v3_dict_ptr() >>> 0, (module._ng_check_v3_dict_ptr() >>> 0) + module._ng_check_v3_dict_len());
      const zstdCfg = {
        context_cache_budget_bytes: 0,
        write_profile: { codec_id: 1, dictionary_id: 7, window_log: 10, level: 3, restart_frame_k: 4 },
        manifest: [{ id: 7, sha256: dm.sha256, byte_length: dm.byte_length }],
      };
      configs.push({ name: 'with-new-zstd-profile', dicts: new Map([[7, dBytes]]), adaptCfg: zstdCfg, asyncReject: false });
      configs.push({ name: 'async-reject-no-dirty-read', dicts: new Map([[7, dBytes]]), adaptCfg: zstdCfg, asyncReject: true });
    } else {
      configs.push({ name: 'async-reject-no-dirty-read', adaptCfg: null, asyncReject: true });
    }
    for (const cfg of configs) {
      const v2Mem = makeMemoryStores(module);
      let boomCalls = 0;
      let v3 = null;
      let ctl = null;
      let concurrentRead = null;
      let rejectSettled = false;
      const wrappedV2 = {
        ...v2Mem.transitions,
        loadRunPublicationHead: (ownerScope, runId) => {
          if (runId === 'atomic-boom-1') {
            boomCalls += 1;
            if (boomCalls === 2) {
              if (cfg.asyncReject) {
                concurrentRead = Promise.resolve(v3.transitions.readHeaderAndProfiles()).then((bytes) => {
                  expectEq(rejectSettled, true, 'concurrent read waited for suspended commitBatch rollback');
                  return bytes;
                });
                return new Promise((_, reject) => setTimeout(() => {
                  rejectSettled = true;
                  reject(new Error('injected async v2 boom on member 2'));
                }, 5));
              }
              throw new Error('injected v2 boom on member 2');
            }
          }
          return v2Mem.transitions.loadRunPublicationHead(ownerScope, runId);
        },
      };
      const batchCounts = [];
      let dataVersionBefore = 0;
      let profilesBefore = 0;
      v3 = makeMemoryV3Stores(module, {
        async: true,
        hasLegacyData: true,
        legacyTransitions: wrappedV2,
        dictionaries: cfg.dicts,
        onCommitBatch: (n) => {
          batchCounts.push(n);
          if (batchCounts.length === 2) {
            dataVersionBefore = ctl.dataVersion();
            profilesBefore = ctl.profiles().length;
          }
        },
      });
      ctl = getBinaryMemoryController(v3);
      if (cfg.adaptCfg) {
        setAdaptConfig(0, cfg.adaptCfg);
        setAdaptConfig(1, null);
      } else {
        setAdaptConfig(0, null);
      }
      const h = register(v3);
      const hSeed = cfg.adaptCfg ? register(v3) : 0;
      try {
        beginOpts(25, h, hSeed, 3, 3);
        await drainHost();
        const r = report();
        expectEq(state(), 1, `scenario 25 (${cfg.name}) settled`);
        expectEq(batchCounts.length, 2, 'seed batch plus 2-member coalesced batch');
        expectEq(batchCounts[0], 1, 'owner init batch');
        expectEq(batchCounts[1], 2, 'both writes coalesced into batch 2');
        expectEq(r.ok0_threw, true, 'member 0 rejected cleanly on batch rollback');
        expectEq(r.boom1_threw, true, 'member 1 rejected cleanly');
        expectEq(r.ok0_absent, true, 'member 0 rolled back completely from v3 maps');
        expectEq(r.boom1_absent, true, 'member 1 absent from v3 maps');
        expectEq(ctl.dataVersion(), dataVersionBefore, 'dataVersion rolled back on batch error');
        if (cfg.adaptCfg) expectEq(profilesBefore, 1, 'only default profile 0 before batch 2');
        expectEq(ctl.profiles().length, profilesBefore, 'profiles array rolled back on batch error');
        if (cfg.asyncReject) {
          expectTrue(concurrentRead !== null, 'concurrent header read was issued while batch suspended');
          const hdrBytes = await concurrentRead;
          const dv = new DataView(hdrBytes.buffer, hdrBytes.byteOffset, hdrBytes.byteLength);
          expectEq(dv.getUint8(38), 1, 'HEADER_AND_PROFILES_RES includes data_version');
          expectEq(Number(dv.getBigUint64(39, true)), dataVersionBefore, 'concurrent read saw rolled-back dataVersion');
          expectEq(dv.getUint32(47, true), profilesBefore, 'concurrent read saw rolled-back profile count');
        }
      } finally {
        module._ng_check_end();
        freeHandle(h);
        if (hSeed) freeHandle(hSeed);
        v3.release();
        v2Mem.release();
      }
    }
  });

  await check('v3 scenario 26 round-trips collected and retryable_conflict without promoting codec contexts', async () => {
    const encodeCommitBatchRes = (results) => {
      const payload = new TextEncoder().encode(JSON.stringify({ results }));
      const out = new Uint8Array(10 + payload.byteLength);
      out.set([0x4e, 0x47, 0x56, 0x33, 1, 7], 0);
      new DataView(out.buffer).setUint32(6, payload.byteLength, true);
      out.set(payload, 10);
      return out;
    };
    let dicts;
    let adaptCfg = null;
    const zstdSupported = module._ng_check_zstd_supported() === 1;
    if (zstdSupported) {
      const dm = JSON.parse(text(module._ng_check_train_v3_dict(7)));
      const dPtr = module._ng_check_v3_dict_ptr() >>> 0;
      const dLen = module._ng_check_v3_dict_len();
      dicts = new Map([[7, module.HEAPU8.slice(dPtr, dPtr + dLen)]]);
      adaptCfg = {
        context_cache_budget_bytes: 4 * 1024 * 1024,
        write_profile: { codec_id: 1, dictionary_id: 7, window_log: 10, level: 3, restart_frame_k: 4 },
        manifest: [{ id: 7, sha256: dm.sha256, byte_length: dm.byte_length }],
      };
    }
    const v3 = makeMemoryV3Stores(module, { async: true, dictionaries: dicts });
    let commitCall = 0;
    const intercepted = {
      ...v3,
      transitions: {
        ...v3.transitions,
        commitBatch: (reqBytes) => {
          commitCall += 1;
          if (commitCall === 2 || commitCall === 4) {
            return Promise.resolve(encodeCommitBatchRes([{ status: 'collected' }]));
          }
          if (commitCall === 3 || commitCall === 5) {
            return Promise.resolve(encodeCommitBatchRes([{ status: 'retryable_conflict' }]));
          }
          return v3.transitions.commitBatch(reqBytes);
        },
      },
    };
    setAdaptConfig(0, adaptCfg);
    const h = register(intercepted);
    try {
      beginOpts(26, h, 0, 3, 2);
      await drainHost();
      const r = report();
      expectEq(state(), 1, 'scenario 26 settled');
      expectEq(commitCall, 6, 'collected and retryable_conflict each issued 1 commitBatch call without implicit loop');
      expectEq(r.wire_collected_ok, true, 'v2 Codec<ProgramTransitionPublishResult> collected round-trip');
      expectEq(r.wire_retryable_ok, true, 'v2 Codec<ProgramTransitionPublishResult> retryable_conflict round-trip');
      expectEq(r.res_collected, 'collected', 'compare_publish collected verdict');
      expectEq(r.res_retryable, 'retryable_conflict', 'compare_publish retryable_conflict verdict');
      expectEq(r.res_tk_collected, 'collected', 'compare_publish_takeover collected verdict');
      expectEq(r.res_tk_retryable, 'retryable_conflict', 'compare_publish_takeover retryable_conflict verdict');
      expectEq(r.res_retry_ok, 'published', 'subsequent caller retry succeeds cleanly');
      expectEq(r.collected_absent, true, 'collected publish left no stored run');
      if (zstdSupported) {
        expectEq(r.seed_cache_size, 1, 'seed promoted its context');
        expectEq(r.col_cache_size, 1, 'collected did not promote uncommitted context');
        expectEq(r.ret_cache_size, 1, 'retryable_conflict did not promote uncommitted context');
      }
    } finally {
      module._ng_check_end();
      freeHandle(h);
      v3.release();
    }
  });

  await check('v3 scenario 27 persists shared_blob/edges, shifts coalesced blobs, fails closed on tamper/missing edge, and returns retryable_conflict on missing FK', async () => {
    const v3 = makeMemoryV3Stores(module, { async: true });
    const ctl = getBinaryMemoryController(v3);
    const hPlain = register(v3);
    const hOther = register(v3);
    try {
      module._ng_check_set_v3_subcase(0);
      beginOpts(27, hPlain, hOther, 3, 3);
      await drainHost();
      const r0 = report();
      expectEq(state(), 1, 'scenario 27 subcase 0 settled');
      expectEq(r0.sb_ok, true, 'dedup + multi-blob NUL + coalesced batch + cross-instance verify passed');
      const stats = ctl.sharedBlobStats();
      expectEq(stats.blobs, 5, '3 shared runs -> 1 blob + 2 multi + 2 coalesced = 5 shared_blobs');
      expectEq(stats.edges, 7, '3 + 2 + 2 = 7 segment_blob_edges');
      module._ng_check_end();

      // Missing FK via direct commitBatch returns retryable_conflict without mutating state.
      const verBefore = ctl.dataVersion();
      const missingMeta = JSON.stringify({
        profiles: [],
        members: [{
          owner_scope: 'tenant-1',
          seed_run_from_v2: false,
          seed_own_lineage_from_v2: false,
          seed_source_lineage_from_v2: false,
          seed_parent_relation_from_v2: false,
          seed_own_relation_from_v2: false,
          own_relation_read_is_v2: false,
          symbols: { owners: [], runs: [], lineages: [] },
          claims: { runs: [], lineages: [], relations: [] },
          run_lineages: [],
          segments: [],
          effect_rows: [],
          capsule_rows: [],
          synthesis_rows: [],
          generation_rows: [],
          child_rows: [],
          run_moves: [],
          lineage_moves: [],
          relation_moves: [],
          read_refs: [],
          segment_blob_edges: [{ owner: 1, kind: 1, subject: 1, sequence: 1, digest_blob: 0 }],
        }],
      });
      const metaBytes = new TextEncoder().encode(missingMeta);
      const fakeDigest = new Uint8Array(32).fill(0xab);
      const frame = new Uint8Array(6 + 4 + metaBytes.byteLength + 4 + 4 + 32);
      frame.set([0x4e, 0x47, 0x56, 0x33, 1, 6], 0);
      const fdv = new DataView(frame.buffer);
      fdv.setUint32(6, metaBytes.byteLength, true);
      frame.set(metaBytes, 10);
      let off = 10 + metaBytes.byteLength;
      fdv.setUint32(off, 1, true); off += 4;
      fdv.setUint32(off, 32, true); off += 4;
      frame.set(fakeDigest, off);
      const fkResBytes = await v3.transitions.commitBatch(frame);
      const fkDv = new DataView(fkResBytes.buffer, fkResBytes.byteOffset, fkResBytes.byteLength);
      const fkLen = fkDv.getUint32(6, true);
      const fkJson = JSON.parse(new TextDecoder().decode(fkResBytes.subarray(10, 10 + fkLen)));
      expectEq(fkJson.results?.[0]?.status, 'retryable_conflict', 'missing shared_blob FK returns retryable_conflict');
      expectEq(ctl.dataVersion(), verBefore, 'failed FK commitBatch leaves dataVersion unchanged');
      expectEq(ctl.sharedBlobStats().edges, 7, 'failed FK commitBatch leaves edge count unchanged');

      // Same-length 1-byte flip fails SHA-256 verification on subsequent verification.
      expectEq(ctl.tamperSharedBlobBody(0), true, 'tampered stored shared_blob body');
      module._ng_check_set_v3_subcase(1);
      beginOpts(27, hOther, 0, 3, 2);
      await drainHost();
      expectEq(state(), 1, 'scenario 27 tamper verify settled');
      expectEq(report().verify_threw, true, 'verify_stored_history fails closed on tampered shared_blob body');
      module._ng_check_end();
    } finally {
      module._ng_check_end();
      freeHandle(hPlain);
      freeHandle(hOther);
      v3.release();
    }

    // Fresh store: erase segment_blob_edge while keeping shared_blob -> verify_stored_history must fail closed.
    const v3Edge = makeMemoryV3Stores(module, { async: true });
    const ctlEdge = getBinaryMemoryController(v3Edge);
    const hEdgeP = register(v3Edge);
    const hEdgeO = register(v3Edge);
    try {
      module._ng_check_set_v3_subcase(0);
      beginOpts(27, hEdgeP, hEdgeO, 3, 3);
      await drainHost();
      expectEq(report().sb_ok, true, 'fresh store setup for edge-erase check passed');
      module._ng_check_end();

      expectEq(ctlEdge.eraseSegmentBlobEdge(0), true, 'erased segment_blob_edge while keeping shared_blob');
      module._ng_check_set_v3_subcase(1);
      beginOpts(27, hEdgeO, 0, 3, 2);
      await drainHost();
      expectEq(state(), 1, 'scenario 27 erased-edge verify settled');
      expectEq(report().verify_threw, true, 'verify_stored_history fails closed when segment_blob_edge is missing');
    } finally {
      module._ng_check_end();
      freeHandle(hEdgeP);
      freeHandle(hEdgeO);
      v3Edge.release();
    }
  });
}

if (failures > 0) {
  console.log(`${failures} check(s) failed`);
  process.exit(1);
}
console.log('all checks passed');
