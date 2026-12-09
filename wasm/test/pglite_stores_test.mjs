// PostgreSQL / PGlite-backed stores for the WebAssembly module under Node (wasm/pglite_stores.mjs,
// wasm/pglite_planner.cpp).
//
// Zero bundled PostgreSQL dependencies: `@electric-sql/pglite` is imported externally (from `NEOGRAPH_PGLITE_PATH`
// when set, or standard module resolution) and passed into `await neograph.pgliteStores(db)`.
//
// Checks:
// 1. Persistence across two fresh WebAssembly `load()` + two fresh `PGlite(dataDir)` instances, checking PG_VERSION
//    on disk, raw PostgreSQL tables, persisted Program versions/runs, and running pre-admitted versions.
// 2. Independent in-memory `new PGlite()` stores serving pause, fork (with split budget), and resume.
// 3. Interleaved concurrent multi-turn runs on one PGlite instance sharing one serialized transaction queue.
// 4. `handoff()`, `replace()`, `synthesizeChild()`, and `ng.spawn()` / `ng.await()` persistence in PostgreSQL tables.
// 5. Direct store contract checks for all 6 stores (`checkpoints` 64-bit `NUMERIC(20,0)` `BigInt` fences,
//    `programs` CAS & GC, `grants`, `fragments`, `modules` lifecycle, `transitions` takeover conflict/stale),
//    plus post-close refusal and un-awaited Promise `stores` error guards.
// 6. Async `store_checks.mjs` Scenario 8 (when present in the build directory) over real `createPgliteStores`.
//
//   node wasm/test/pglite_stores_test.mjs <build wasm directory>
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import { createRequire } from 'node:module';
import os from 'node:os';
import path from 'node:path';
import { setTimeout as sleep } from 'node:timers/promises';
import { pathToFileURL } from 'node:url';
import { startFakeOpenAI, replyTo } from './fake_openai_server.mjs';

const directory = path.resolve(process.argv[2] ?? '.');
const { load, NeoGraphError } = await import(pathToFileURL(path.join(directory, 'neograph.mjs')).href);

async function importPglite() {
  const override = process.env.NEOGRAPH_PGLITE_PATH;
  if (!override) {
    return import('@electric-sql/pglite');
  }
  const resolved = path.resolve(override);
  const stat = fs.statSync(resolved);
  if (stat.isFile()) {
    return import(pathToFileURL(resolved).href);
  }
  const nestedPkg = path.join(resolved, 'node_modules', '@electric-sql', 'pglite', 'package.json');
  if (fs.existsSync(nestedPkg)) {
    const req = createRequire(path.join(resolved, 'package.json'));
    return import(pathToFileURL(req.resolve('@electric-sql/pglite')).href);
  }
  const directPkg = path.join(resolved, 'package.json');
  if (fs.existsSync(directPkg)) {
    const req = createRequire(directPkg);
    return import(pathToFileURL(req.resolve(resolved)).href);
  }
  return import(pathToFileURL(resolved).href);
}

const { PGlite } = await importPglite();

const KEY = 'test-key-0123456789';

const TWO_TURN_SEQUENTIAL_SOURCE = `
export function define() {
  return ng.graph("two-steps")
    .channel("messages", {reducer: "append", initial: []})
    .node("first", {type: "llm_call"})
    .node("second", {type: "llm_call"})
    .entry("first").edge("first", "second").exit("second");
}
export function* main(input) {
  const reply = yield ng.callCore("two-steps", input, "run");
  return {messages: reply.messages};
}
`;

const TWO_TURN_INTERRUPT_SOURCE = `
export function define() {
  return ng.graph("two-turns")
    .channel("messages", {reducer: "append", initial: []})
    .node("first", {type: "llm_call"})
    .node("second", {type: "llm_call"})
    .entry("first").edge("first", "second").exit("second")
    .interruptBefore("second");
}
export function* main(input) {
  const reply = yield ng.callCore("two-turns", input, "run");
  return {messages: reply.messages};
}
`;

const CHECKPOINT_HANDOFF_SOURCE = `
export function define() {
  return ng.graph("handoff-first")
    .channel("messages", {reducer: "append", initial: []})
    .node("ask", {type: "llm_call"})
    .entry("ask").exit("ask");
}
export function* main(input) {
  const first = yield ng.callCore("handoff-first", input, "before-handoff");
  yield ng.checkpoint({messages: first.messages, note: "ready-for-handoff"}, "handoff-site");
  return {finishedBy: "original", messages: first.messages};
}
`;

const REPLACEMENT_SOURCE = `
export function define() {
  return ng.graph("handoff-replacement")
    .channel("messages", {reducer: "append", initial: []})
    .node("follow", {type: "llm_call"})
    .entry("follow").exit("follow");
}
export function* main(input) {
  const inherited = input.handoff?.messages ?? [];
  return {
    finishedBy: "replacement",
    inherited,
    previousRunId: input.previous_run_id ?? null,
    note: input.handoff?.note ?? null,
  };
}
`;

const PARENT_SYNTHESIS_SOURCE = `
export function define() {
  return ng.graph("parent-graph")
    .channel("messages", {reducer: "append", initial: []})
    .node("ask", {type: "llm_call"})
    .entry("ask").exit("ask");
}
export function* main(input) {
  yield ng.checkpoint({wantChild: "helper"}, "before-child");
  const childResult = yield ng.await(ng.spawn("helper", input, "spawn-helper"), 30000, "await-helper");
  return {fromChild: childResult};
}
`;

const CHILD_SOURCE = `
export function define() {
  return ng.graph("child-graph")
    .channel("messages", {reducer: "append", initial: []})
    .node("worker", {type: "llm_call"})
    .entry("worker").exit("worker");
}
export function* main(input) {
  const reply = yield ng.callCore("child-graph", input, "child-call");
  return {messages: reply.messages, childRan: true};
}
`;

function canonicalJson(value) {
  if (Array.isArray(value)) return `[${value.map((item) => canonicalJson(item)).join(',')}]`;
  if (value !== null && typeof value === 'object') {
    const keys = Object.keys(value).sort();
    return `{${keys.map((key) => `${JSON.stringify(key)}:${canonicalJson(value[key])}`).join(',')}}`;
  }
  return JSON.stringify(value);
}

function sha256Identity(domain, bytes) {
  const hash = createHash('sha256');
  hash.update('NeoGraph Program identity v1\0');
  hash.update(`${domain}\0`);
  hash.update(`${Buffer.byteLength(bytes, 'utf8')}\0`);
  hash.update(bytes, 'utf8');
  return `sha256:${hash.digest('hex')}`;
}

function fixtureIdentity(label) {
  return `sha256:${createHash('sha256').update(label).digest('hex')}`;
}

const server = await startFakeOpenAI();
const provider = (baseUrl = server.url) => ({
  baseUrl,
  path: '/v1/chat/completions',
  apiKey: KEY,
  model: 'fixture-model',
  catalogue: { version: 1, models: [{ id: 'fixture-model', input_limit: 1000, output_limit: 200 }] },
});
const ask = (content) => ({ messages: [{ role: 'user', content }] });
const replies = (result) =>
  (result.output?.channels?.messages?.value ?? result.output?.messages ?? [])
    .filter((m) => m.role === 'assistant')
    .map((m) => m.content);
const explainFailure = (run) =>
  `${run.status}${run.failure ? `: ${run.failure.type ?? ''}: ${run.failure.message}` : ''}`;

const LIMITS = {
  wallTimeMs: 3600000,
  modelTokens: 100000000,
  monetaryMicrounits: 1000000000,
  maxConcurrency: 16,
  maxProgramOperations: 100000,
  maxCoreSteps: 100000,
  maxDynamicCompiles: 16,
  maxChildDepth: 4,
  maxTotalChildren: 16,
};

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

async function withTempDir(prefix, fn) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
  try {
    return await fn(dir);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

// 1. Persistent PGlite dataDir round-trip across two fresh WASM load() and two fresh PGlite instances.
await check('persistent PGlite dataDir survives reopen across two WASM and two PGlite instances', async () => {
  await withTempDir('neograph-wasm-pglite-persist-', async (hostDir) => {
    const pgDir = path.join(hostDir, 'pgdata');
    let sequentialVersionId;
    let interruptVersionId;
    let completedRunId;
    let pausedRunId;

    // Instance 1
    {
      const neograph1 = await load();
      const db1 = new PGlite(pgDir);
      const stores1 = await neograph1.pgliteStores(db1);
      assert.deepEqual(Object.keys(stores1), [
        'transitions',
        'programs',
        'grants',
        'fragments',
        'modules',
        'checkpoints',
      ]);
      assert.equal(stores1.db, db1);

      const programs1 = neograph1.programs({ provider: provider(), owner: 'pglite:tenant', stores: stores1 });
      try {
        const seqVersion = await programs1.admit(TWO_TURN_SEQUENTIAL_SOURCE);
        sequentialVersionId = seqVersion.id;
        const intVersion = await programs1.admit(TWO_TURN_INTERRUPT_SOURCE);
        interruptVersionId = intVersion.id;

        const completedRun = programs1.start(sequentialVersionId, { input: ask('Persist complete') });
        completedRunId = completedRun.id;
        const completed = await completedRun.result;
        assert.equal(completed.status, 'completed', explainFailure(completed));
        assert.deepEqual(replies(completed), [replyTo('Persist complete'), replyTo('Persist complete')]);

        const pausedRun = programs1.start(interruptVersionId, { input: ask('Persist pause') });
        pausedRunId = pausedRun.id;
        const paused = await pausedRun.result;
        assert.equal(paused.status, 'interrupted', explainFailure(paused));
        assert.ok(paused.checkpointId);
        assert.ok(paused.interrupt?.pendingId);
      } finally {
        programs1.release();
        await stores1.close();
        await stores1.whenClosed();
        await db1.close();
      }
    }

    assert.equal(fs.existsSync(path.join(pgDir, 'PG_VERSION')), true, 'PGlite PG_VERSION must exist on disk');

    // Instance 2: brand-new WASM module + brand-new PGlite(pgDir)
    {
      const neograph2 = await load();
      const db2 = new PGlite(pgDir);
      const stores2 = await neograph2.pgliteStores(db2);
      const programs2 = neograph2.programs({ provider: provider(), owner: 'pglite:tenant', stores: stores2 });
      try {
        const verRows = await db2.query(
          `SELECT id FROM neograph_program_versions WHERE owner_scope = $1 ORDER BY id`,
          ['pglite:tenant'],
        );
        assert.equal(verRows.rows.length, 2);
        const headRows = await db2.query(
          `SELECT run_id FROM neograph_program_transition_run_heads_v2 WHERE owner_scope = $1 ORDER BY run_id`,
          ['pglite:tenant'],
        );
        assert.equal(headRows.rows.length, 2);
        const cpRows = await db2.query(`SELECT COUNT(*)::int AS n FROM neograph_checkpoints`);
        assert.ok(cpRows.rows[0].n >= 2);

        const storedCompleted = await programs2.result(completedRunId);
        assert.ok(storedCompleted !== null);
        assert.equal(storedCompleted.status, 'completed', explainFailure(storedCompleted));
        assert.deepEqual(replies(storedCompleted), [replyTo('Persist complete'), replyTo('Persist complete')]);

        const storedPaused = await programs2.result(pausedRunId);
        assert.ok(storedPaused !== null);
        assert.equal(storedPaused.status, 'interrupted', explainFailure(storedPaused));
        assert.ok(storedPaused.checkpointId);
        assert.ok(storedPaused.interrupt?.pendingId);

        const head = await stores2.transitions.loadRunPublicationHead('pglite:tenant', pausedRunId);
        assert.ok(head !== null && typeof head.run_record === 'string');
        assert.equal(JSON.parse(head.run_record).run_id, pausedRunId);

        const secondRun = await programs2.run(sequentialVersionId, { input: ask('Second instance run') });
        assert.equal(secondRun.status, 'completed', explainFailure(secondRun));
        assert.deepEqual(replies(secondRun), [replyTo('Second instance run'), replyTo('Second instance run')]);
      } finally {
        programs2.release();
        await stores2.close();
        await stores2.whenClosed();
        await db2.close();
      }
    }
  });
});

// 2. In-memory PGlite stores support pause, fork (with split budget), and resume.
await check('in-memory PGlite stores serve pause, fork with split budget, and resume', async () => {
  const neograph = await load();
  const dbA = new PGlite();
  const dbB = new PGlite();
  const storesA = await neograph.pgliteStores(dbA);
  const storesB = await neograph.pgliteStores(dbB);
  const programs = neograph.programs({ provider: provider(), stores: storesA });
  try {
    const version = await programs.admit(TWO_TURN_INTERRUPT_SOURCE);
    const run = programs.start(version, { input: ask('Memory hello') });
    const paused = await run.result;
    assert.equal(paused.status, 'interrupted', explainFailure(paused));

    const leftBeforeFork = paused.remainingBudget.modelTokens;
    const expectedForkShare = Math.floor(leftBeforeFork / 2);

    const forked = await run.fork('memory fork').result;
    const resumed = await run.resume('memory resume').result;
    assert.equal(forked.status, 'completed', explainFailure(forked));
    assert.equal(resumed.status, 'completed', explainFailure(resumed));
    assert.deepEqual(replies(forked), [replyTo('Memory hello'), replyTo('memory fork')]);
    assert.deepEqual(replies(resumed), [replyTo('Memory hello'), replyTo('memory resume')]);
    assert.equal(forked.remainingBudget.modelTokens, expectedForkShare - forked.usage.modelTokens);
    assert.equal(resumed.remainingBudget.modelTokens, (leftBeforeFork - expectedForkShare) - resumed.usage.modelTokens);

    assert.equal(await storesB.programs.getVersion('js:programs', version.id), null);
  } finally {
    programs.release();
    await storesA.close();
    await storesB.close();
    await dbA.close();
    await dbB.close();
  }
});

// 3. Two concurrent multi-turn runs interleaved on ONE PGlite instance sharing its single serialized queue.
await check('one PGlite instance serves two interleaved multi-turn runs without queue or tx errors', async () => {
  let arrivedCount = 0;
  let releasePair;
  const pairReady = new Promise((resolve) => {
    releasePair = resolve;
  });

  const interleaveHttp = http.createServer(async (req, res) => {
    const chunks = [];
    for await (const part of req) chunks.push(part);
    const body = JSON.parse(Buffer.concat(chunks).toString('utf8'));
    const messages = body.messages ?? [];
    const last = [...messages].reverse().find((m) => m.role === 'user');
    const content = last?.content;
    const prompt =
      typeof content === 'string'
        ? content
        : Array.isArray(content)
          ? content.filter((p) => p.type === 'text').map((p) => p.text).join('')
          : JSON.stringify(content);
    const model = body.model ?? 'fixture-model';
    const reply = replyTo(prompt);
    const index = ++arrivedCount;
    if (index === 2) releasePair();
    if (index <= 2) await pairReady;
    if (body.stream) {
      res.writeHead(200, { 'content-type': 'text/event-stream', 'cache-control': 'no-cache' });
      const usage = { prompt_tokens: 3, completion_tokens: 5, total_tokens: 8 };
      res.write(`data: ${JSON.stringify({ id: 'chatcmpl-interleave', object: 'chat.completion.chunk', created: 1, model, choices: [{ index: 0, delta: { role: 'assistant', content: reply }, finish_reason: null }] })}\n\n`);
      res.write(`data: ${JSON.stringify({ id: 'chatcmpl-interleave', object: 'chat.completion.chunk', created: 1, model, choices: [{ index: 0, delta: {}, finish_reason: 'stop' }], usage })}\n\n`);
      res.end('data: [DONE]\n\n');
      return;
    }
    res.writeHead(200, { 'content-type': 'application/json' });
    res.end(
      JSON.stringify({
        id: 'chatcmpl-interleave',
        object: 'chat.completion',
        created: 1,
        model,
        choices: [{ index: 0, message: { role: 'assistant', content: reply }, finish_reason: 'stop' }],
        usage: { prompt_tokens: 3, completion_tokens: 5, total_tokens: 8 },
      }),
    );
  });
  await new Promise((resolve) => interleaveHttp.listen(0, '127.0.0.1', resolve));
  const interleaveUrl = `http://127.0.0.1:${interleaveHttp.address().port}`;

  const neograph = await load();
  const db = new PGlite();
  const stores = await neograph.pgliteStores(db);
  const programs = neograph.programs({ provider: provider(interleaveUrl), owner: 'pglite:interleave', stores });
  try {
    const version = await programs.admit(TWO_TURN_SEQUENTIAL_SOURCE);
    const runA = programs.start(version, { input: ask('Concurrent alpha') });
    const runB = programs.start(version, { input: ask('Concurrent beta') });
    const [doneA, doneB] = await Promise.all([runA.result, runB.result]);
    assert.equal(doneA.status, 'completed', explainFailure(doneA));
    assert.equal(doneB.status, 'completed', explainFailure(doneB));
    assert.deepEqual(replies(doneA), [replyTo('Concurrent alpha'), replyTo('Concurrent alpha')]);
    assert.deepEqual(replies(doneB), [replyTo('Concurrent beta'), replyTo('Concurrent beta')]);
  } finally {
    programs.release();
    await stores.close();
    await db.close();
    await new Promise((resolve) => interleaveHttp.close(resolve));
  }
});

// 4. Checkpoint handoff(), replace(), synthesizeChild(), and child ng.spawn()/ng.await() persisted in Postgres.
await check('handoff, replace, synthesizeChild, and child spawn/await persist relations and syntheses', async () => {
  const TEMPLATE_ID = fixtureIdentity('pglite-test-template');
  const VALIDATOR_ID = fixtureIdentity('pglite-test-validator');
  const CONTRACT_ID = fixtureIdentity('pglite-test-contract');
  const childBudget = {
    wallTimeMs: 30000,
    modelTokens: 10000,
    monetaryMicrounits: 10000,
    maxConcurrency: 2,
    maxProgramOperations: 16,
    maxCoreSteps: 32,
    maxDynamicCompiles: 1,
    maxChildDepth: 1,
    maxTotalChildren: 2,
  };

  const neograph = await load();
  const db = new PGlite();
  const stores = await neograph.pgliteStores(db);
  const programs = neograph.programs({
    limits: LIMITS,
    provider: provider(),
    owner: 'pglite:hierarchy',
    stores,
  });
  const programsSynth = neograph.programs({
    limits: LIMITS,
    provider: provider(),
    owner: 'pglite:hierarchy-synth',
    stores,
    budget: { maxDynamicCompiles: 12, maxChildDepth: 2, maxTotalChildren: 4 },
  });
  try {
    // Part A: handoff() -> replace()
    const v1 = await programs.admit(CHECKPOINT_HANDOFF_SOURCE);
    const v2 = await programs.admit(REPLACEMENT_SOURCE);
    const orig = programs.start(v1, { input: ask('Handoff hello') });
    const heldHandoff = await orig.handoff();
    assert.equal(heldHandoff.value.note, 'ready-for-handoff');
    const replaced = await orig.replace(v2, { runId: 'pglite-replaced-run' }).result;
    assert.equal(replaced.status, 'completed', explainFailure(replaced));
    assert.equal(replaced.output.finishedBy, 'replacement');
    assert.equal(replaced.output.previousRunId, orig.id);
    assert.equal(replaced.output.note, 'ready-for-handoff');
    assert.deepEqual(
      replaced.output.inherited.filter((m) => m.role === 'assistant').map((m) => m.content),
      [replyTo('Handoff hello')],
    );

    // Part B: synthesizeChild() + child ng.spawn() / ng.await()
    const parentVersion = await programsSynth.admit({ javascript: PARENT_SYNTHESIS_SOURCE, budget: {} });
    const parentRun = programsSynth.start(parentVersion, {
      input: ask('Synth child'),
    });
    const heldSynth = await parentRun.handoff();
    assert.deepEqual(heldSynth.value, { wantChild: 'helper' });

    programsSynth.registerSynthesisValidator(async (_proposal, bundle) => ({
      validatorIdentity: VALIDATOR_ID,
      contractIdentity: CONTRACT_ID,
      accepted: true,
      evidence: { bundleId: bundle.id },
    }));

    const synth = await parentRun.synthesizeChild(
      'helper',
      { javascript: CHILD_SOURCE, budget: {} },
      {
        budget: childBudget,
        grant: {
          templateIdentity: TEMPLATE_ID,
          validatorIdentity: VALIDATOR_ID,
          contractIdentity: CONTRACT_ID,
          allowedCapabilities: [],
          allowedEffects: [],
          childBudget,
        },
      },
    );
    assert.equal(synth.state, 'bound');
    assert.equal(await parentRun.releaseHandoff(), true);

    const parentDone = await parentRun.result;
    assert.equal(parentDone.status, 'completed', explainFailure(parentDone));
    assert.equal(parentDone.output.fromChild.childRan, true);
    assert.deepEqual(
      parentDone.output.fromChild.messages.filter((m) => m.role === 'assistant').map((m) => m.content),
      [replyTo('Synth child')],
    );

    const synthRows = await db.query(
      `SELECT proposal_id, head_id FROM neograph_program_transition_synthesis_log_v1
       WHERE owner_scope = $1 AND run_id = $2`,
      ['pglite:hierarchy-synth', parentRun.id],
    );
    assert.ok(synthRows.rows.length >= 1, 'synthesis log rows must exist in Postgres');

    const relRows = await db.query(
      `SELECT child_run_id, open FROM neograph_program_child_relations_v1
       WHERE owner_scope = $1 AND parent_run_id = $2`,
      ['pglite:hierarchy-synth', parentRun.id],
    );
    assert.equal(relRows.rows.length, 1);
    assert.equal(relRows.rows[0].open, false);
  } finally {
    programsSynth.release();
    programs.release();
    await stores.close();
    await db.close();
  }
});

// 5. Direct store contract checks across all 6 stores + post-close and Promise guards.
await check('direct contract checks across all 6 stores, BigInt NUMERIC(20,0) fences, and lifecycle guards', async () => {
  const neograph = await load();
  const db = new PGlite();
  const stores = await neograph.pgliteStores(db);
  const owner = 'pglite:direct';
  let resolvedLate = null;
  try {

  // First produce real admitted bundle/version and interrupted run through `programs`, then close/release.
  const srcPrograms = neograph.programs({ provider: provider(), owner, stores });
  let ver1;
  let ver2;
  let pausedRunId;
  try {
    ver1 = await srcPrograms.admit(TWO_TURN_INTERRUPT_SOURCE);
    ver2 = await srcPrograms.admit(TWO_TURN_SEQUENTIAL_SOURCE);
    const paused = srcPrograms.start(ver1.id, { input: ask('Takeover seed') });
    assert.equal((await paused.result).status, 'interrupted');
    pausedRunId = paused.id;
  } finally {
    srcPrograms.release();
  }

  // 5a. checkpoints: NUMERIC(20,0) BigInt fences > 2^53-1 and > 2^63-1, stale refusal, re-save order, writes, deleteThread.
  const big53 = 9007199254740993n;
  const big63 = 9223372036854775809n;
  assert.equal(await stores.checkpoints.loadFence(owner, 'fence-run'), 0n);
  assert.equal(await stores.checkpoints.raiseFence(owner, 'fence-run', big53), big53);
  assert.equal(await stores.checkpoints.raiseFence(owner, 'fence-run', big63), big63);
  assert.equal(await stores.checkpoints.loadFence(owner, 'fence-run'), big63);

  const staleFence = { owner_scope: owner, run_id: 'fence-run', fence: big53 };
  const activeFence = { owner_scope: owner, run_id: 'fence-run', fence: big63 };
  await assert.rejects(
    stores.checkpoints.save(
      { id: 'cp-stale', thread_id: 'thread-fence', step: 1, timestamp: 100, channel_values: {} },
      staleFence,
    ),
    (err) => err?.code === 'G_CHECKPOINT_WRITE_FENCE',
  );
  await stores.checkpoints.save(
    {
      id: 'cp-1',
      thread_id: 'thread-fence',
      step: 1,
      timestamp: 100,
      channel_values: { k: 'v1' },
      metadata: { round: 1 },
    },
    activeFence,
  );
  await stores.checkpoints.save(
    {
      id: 'cp-2',
      thread_id: 'thread-fence',
      step: 2,
      timestamp: 200,
      channel_values: { k: 'v2' },
    },
    activeFence,
  );
  // Re-saving cp-1 promotes it to latest via save_seq even though step/timestamp are lower.
  await stores.checkpoints.save(
    {
      id: 'cp-1',
      thread_id: 'thread-fence',
      step: 1,
      timestamp: 100,
      channel_values: { k: 'v1-updated' },
    },
    activeFence,
  );
  const latest = await stores.checkpoints.loadLatest('thread-fence');
  assert.equal(latest.id, 'cp-1');
  assert.equal(latest.channel_values.k, 'v1-updated');
  assert.equal((await stores.checkpoints.loadById('cp-2')).id, 'cp-2');
  assert.equal((await stores.checkpoints.list('thread-fence', 10)).length, 2);
  await assert.rejects(stores.checkpoints.list('thread-fence', 2.5), /safe integer/);
  await assert.rejects(stores.checkpoints.list('thread-fence', Number.NaN), /safe integer/);
  await assert.rejects(stores.checkpoints.raiseFence(owner, 'fence-over', 18446744073709551616n), /2\^64/);
  await assert.rejects(
    stores.checkpoints.save(
      { id: 'cp-over', thread_id: 'thread-fence', step: 3, timestamp: 300, channel_values: {} },
      { owner_scope: owner, run_id: 'fence-over', fence: 18446744073709551616n },
    ),
    /2\^64/,
  );

  await assert.rejects(
    stores.checkpoints.putWrites('thread-fence', 'cp-1', { task_id: 't1', writes: [['c', 1]] }, staleFence),
    (err) => err?.code === 'G_CHECKPOINT_WRITE_FENCE',
  );
  await stores.checkpoints.putWrites('thread-fence', 'cp-1', { task_id: 't1', writes: [['c', 1]] }, activeFence);
  assert.equal((await stores.checkpoints.getWrites('thread-fence', 'cp-1')).length, 1);
  await assert.rejects(
    stores.checkpoints.clearWrites('thread-fence', 'cp-1', staleFence),
    (err) => err?.code === 'G_CHECKPOINT_WRITE_FENCE',
  );
  await stores.checkpoints.clearWrites('thread-fence', 'cp-1', activeFence);
  assert.equal((await stores.checkpoints.getWrites('thread-fence', 'cp-1')).length, 0);
  await stores.checkpoints.putWrites('thread-fence', 'cp-1', { task_id: 't2', writes: [['c', 2]] }, activeFence);
  await assert.rejects(
    stores.checkpoints.deleteThread('thread-fence', staleFence),
    (err) => err?.code === 'G_CHECKPOINT_WRITE_FENCE',
  );
  await stores.checkpoints.deleteThread('thread-fence', activeFence);
  assert.equal(await stores.checkpoints.loadLatest('thread-fence'), null);
  assert.equal((await stores.checkpoints.getWrites('thread-fence', 'cp-1')).length, 0);
  assert.equal(await stores.checkpoints.loadFence(owner, 'fence-run'), big63, 'deleteThread preserves run fences');

  // 5b. programs: publishAdmitted, getBundle/getVersion, compareActivate, getActiveBinding, listVersions, collectGarbage.
  const b1 = await stores.programs.getBundle(ver1.bundleId);
  const v1Bytes = await stores.programs.getVersion(ver1.id);
  const b2 = await stores.programs.getBundle(ver2.bundleId);
  const v2Bytes = await stores.programs.getVersion(ver2.id);
  assert.ok(b1 && v1Bytes && b2 && v2Bytes);

  const dbCopy = new PGlite();
  const storesCopy = await neograph.pgliteStores(dbCopy);
  try {
    await storesCopy.programs.publishAdmitted(b1, v1Bytes);
    await storesCopy.programs.publishAdmitted(b2, v2Bytes);
    assert.equal(await storesCopy.programs.getBundle(owner, ver1.bundleId), b1);
    assert.equal(await storesCopy.programs.getBundle('other:owner', ver1.bundleId), null);
    assert.equal(await storesCopy.programs.getVersion(owner, ver1.id), v1Bytes);
    assert.equal(await storesCopy.programs.getVersion('other:owner', ver1.id), null);

    const policy1 = JSON.parse(v1Bytes).policy_snapshot.fingerprint;
    const policy2 = JSON.parse(v2Bytes).policy_snapshot.fingerprint;
    assert.equal(await storesCopy.programs.compareActivate(owner, 0, ver1.id, policy1), 'activated');
    assert.equal(await storesCopy.programs.compareActivate(owner, 1, ver1.id, policy1), 'already_present');
    assert.equal(await storesCopy.programs.compareActivate(owner, 0, ver2.id, policy2), 'conflict');
    assert.equal(await storesCopy.programs.compareActivate(owner, 1, ver2.id, policy2), 'activated');

    const binding = await storesCopy.programs.getActiveBinding(owner);
    assert.ok(binding !== null);
    assert.equal(binding.version, v2Bytes);
    assert.equal((await storesCopy.programs.listVersions(owner)).length, 2);

    const gc = await storesCopy.programs.collectGarbage(owner, []);
    assert.equal(gc.versions_removed, 1);
    assert.equal(gc.bundles_removed, 1);
    assert.equal(await storesCopy.programs.getVersion(ver1.id), null);
    assert.equal(await storesCopy.programs.getBundle(ver1.bundleId), null);
    assert.equal(await storesCopy.programs.getVersion(ver2.id), v2Bytes);
  } finally {
    await storesCopy.close();
    await dbCopy.close();
  }

  // 5c. grants: admit, already_present, conflict, load, revoke, post-revoke conflict.
  const grantRec = {
    owner_scope: owner,
    program_version_id: ver1.id,
    run_id: 'grant-run-1',
    operation_id: 'op-grant-1',
    attempt: 1,
    binding_fingerprint: fixtureIdentity('grant-binding-a'),
    grant_id: 'grant-id-1',
  };
  assert.equal(await stores.grants.admit(grantRec), 'admitted');
  assert.equal(await stores.grants.admit(grantRec), 'already_present');
  assert.equal(
    await stores.grants.admit({ ...grantRec, binding_fingerprint: fixtureIdentity('grant-binding-b') }),
    'conflict',
  );
  const loadedGrant = await stores.grants.load(grantRec);
  assert.ok(loadedGrant !== null && loadedGrant.grant_id === 'grant-id-1');
  assert.equal(await stores.grants.revoke(grantRec), true);
  assert.equal(await stores.grants.revoke(grantRec), false);
  assert.equal(await stores.grants.load(grantRec), null);
  assert.equal(await stores.grants.admit(grantRec), 'conflict');
  await assert.rejects(stores.grants.load({ ...grantRec, attempt: -1n }), /between 0 and/);
  await assert.rejects(stores.grants.load({ ...grantRec, attempt: 9223372036854775808n }), /between 0 and/);
  await assert.rejects(stores.grants.admit({ ...grantRec, attempt: -1n }), /between 1 and/);
  const bigGrantRec = { ...grantRec, attempt: 9007199254740993n, grant_id: 'grant-id-big53' };
  assert.equal(await stores.grants.admit(bigGrantRec), 'admitted');
  const loadedBigGrant = await stores.grants.load(bigGrantRec);
  assert.equal(loadedBigGrant?.attempt, 9007199254740993n);
  assert.equal(await stores.grants.revoke(bigGrantRec), true);

  // 5d. fragments: publish, load, findPublishedLineage, findPublished, compareUpdate.
  const proposalHash = fixtureIdentity('frag-proposal-1');
  const fragBody = {
    schema_version: 1,
    owner_scope: owner,
    parent_run_id: 'frag-parent-run-1',
    expansion_operation_id: 'frag-op-1',
    parent_program_version_id: ver1.id,
    child_depth: 1,
    proposal_hash: proposalHash,
    tasks: [],
    join: { kind: 'all' },
    aggregate_budget: { wall_time_ms: 0, model_tokens: 0, monetary_microunits: 0, output_bytes: 0 },
    template_receipts: [],
    capability_effect_closure: [],
  };
  const fragmentId = sha256Identity('program-task-graph-fragment/v1', canonicalJson(fragBody));
  const fragRecordText = canonicalJson({
    storage_schema_version: 1,
    fragment: { ...fragBody, fragment_id: fragmentId },
    tasks: [],
    revision: 0,
    published: false,
    terminal: false,
  });
  assert.equal(await stores.fragments.publish(fragRecordText), 'published');
  assert.equal(await stores.fragments.publish(fragRecordText), 'already_present');
  const loadedFrag = await stores.fragments.load(fragmentId);
  assert.ok(loadedFrag !== null && JSON.parse(loadedFrag).revision === 1);
  assert.equal(
    await stores.fragments.findPublishedLineage(owner, 'frag-parent-run-1', 'frag-op-1'),
    loadedFrag,
  );
  assert.equal(
    await stores.fragments.findPublished(owner, 'frag-parent-run-1', 'frag-op-1', proposalHash),
    loadedFrag,
  );
  const updatedFragText = canonicalJson({
    storage_schema_version: 1,
    fragment: { ...fragBody, fragment_id: fragmentId },
    tasks: [],
    revision: 1,
    published: true,
    terminal: true,
  });
  assert.equal(await stores.fragments.compareUpdate(fragmentId, 1, updatedFragText), 'published');
  assert.equal(await stores.fragments.compareUpdate(fragmentId, 1, updatedFragText), 'conflict');
  assert.equal(JSON.parse(await stores.fragments.load(fragmentId)).revision, 2);

  // 5e. modules: publish, get (1-arg and 2-arg), setLifecycle, refusal to reopen revoked.
  const structuralModule = {
    owner_scope: owner,
    coordinate: { namespace: 'pglite', name: 'helper', semantic_version: '1.0.0' },
    attestation_id: 'attestation:pglite-module-test',
    dependencies: [],
    pure_javascript_source: 'export function value() { return 1; }',
    children: [],
    allowed_capabilities: [],
    declared_effects: [],
  };
  const moduleId = sha256Identity('program-module/v1', canonicalJson(structuralModule));
  const moduleCanonical = canonicalJson({
    ...structuralModule,
    format: 'neograph-program-module',
    storage_schema_version: 1,
    id: moduleId,
    coordinate: { ...structuralModule.coordinate, content_identity: moduleId },
    lifecycle: 'active',
  });
  await stores.modules.publish(moduleCanonical);
  assert.equal(await stores.modules.get(moduleId), moduleCanonical);
  assert.equal(await stores.modules.get(owner, moduleId), moduleCanonical);
  assert.equal(await stores.modules.get('other:owner', moduleId), null);
  await stores.modules.setLifecycle(moduleId, 'revoked');
  assert.equal(JSON.parse(await stores.modules.get(moduleId)).lifecycle, 'revoked');
  // Re-publishing the original canonical bytes remains idempotent after setLifecycle (matching InMemoryModuleStore).
  await stores.modules.publish(moduleCanonical);
  await assert.rejects(
    stores.modules.publish(
      canonicalJson({
        ...structuralModule,
        format: 'neograph-program-module',
        storage_schema_version: 1,
        id: moduleId,
        coordinate: { ...structuralModule.coordinate, content_identity: moduleId },
        lifecycle: 'deprecated',
      }),
    ),
    /Module content identity collision/,
  );
  await assert.rejects(stores.modules.publish('{not-valid-json'));
  await assert.rejects(
    stores.modules.setLifecycle(moduleId, 'active'),
    (err) => /Revoked module lifecycle/.test(err?.message ?? ''),
  );

  // 5f. transitions: comparePublishTakeover conflict, published, and stale fence refusal.
  const head1 = await stores.transitions.loadRunPublicationHead(owner, pausedRunId);
  assert.ok(head1 !== null);
  const journal1 = JSON.parse(head1.journal_record).id;
  const fence1 = BigInt(JSON.parse(head1.run_record).continuation.fence ?? 1);
  assert.equal(
    await stores.transitions.comparePublishTakeover(owner, pausedRunId, fixtureIdentity('wrong-head'), fence1),
    'conflict',
  );
  assert.equal(
    await stores.transitions.comparePublishTakeover(owner, pausedRunId, journal1, fence1),
    'published',
  );
  const head2 = await stores.transitions.loadRunPublicationHead(owner, pausedRunId);
  const journal2 = JSON.parse(head2.journal_record).id;
  assert.equal(BigInt(JSON.parse(head2.run_record).continuation.fence), fence1 + 1n);
  assert.equal(
    await stores.transitions.comparePublishTakeover(owner, pausedRunId, journal2, fence1),
    'stale',
  );

    // 5f-extra: omitted optional arguments & async rejection on malformed generation.
    await stores.transitions.loadEvents(owner, pausedRunId);
    await stores.transitions.loadEffects(owner, pausedRunId);
    await stores.transitions.loadJavascriptCommands(owner, pausedRunId);
    await stores.transitions.loadContextPublications(owner, pausedRunId);
    await stores.transitions.loadChildRelations(owner, pausedRunId);
    const badGenPromise = stores.transitions.loadGeneration(owner, 'lin-bad', 'abc');
    await assert.rejects(badGenPromise);
    await assert.rejects(stores.transitions.loadGeneration(owner, 'lin-bad', true));
    await assert.rejects(stores.transitions.loadGeneration(owner, 'lin-bad', ''));

    // 5g. Post-close refusal (including early-exit read helpers) & un-awaited Promise stores guard.
    await stores.close();
    await stores.whenClosed();
    await assert.rejects(stores.checkpoints.loadFence(owner, 'fence-run'), /closed/);
    await assert.rejects(stores.checkpoints.loadFence('', ''), /closed/);
    await assert.rejects(stores.checkpoints.list('thread-fence', 0), /closed/);
    await assert.rejects(stores.programs.listVersions(owner), /closed/);
    await assert.rejects(stores.programs.getBundle('', 'x'), /closed/);
    await assert.rejects(stores.programs.getVersion('', 'x'), /closed/);
    await assert.rejects(stores.programs.getActiveBinding(''), /closed/);
    await assert.rejects(stores.modules.get('', 'x'), /closed/);
    await assert.rejects(stores.modules.publish('{bad'), /closed/);
    await assert.rejects(stores.transitions.load(owner, pausedRunId), /closed/);
    await assert.rejects(stores.transitions.loadContextPublications('', ''), /closed/);
    await assert.rejects(stores.transitions.loadHookOutboxEntries('', ''), /closed/);
    await assert.rejects(stores.transitions.loadLineage('', ''), /closed/);
    await assert.rejects(stores.transitions.loadRunLineage('', ''), /closed/);
    await assert.rejects(stores.transitions.loadLineageHead('', '', ''), /closed/);
    await assert.rejects(stores.transitions.loadGeneration('', '', 0), /closed/);
    await assert.rejects(stores.transitions.loadGenerationInitialPublication('', '', 0), /closed/);
    await assert.rejects(stores.transitions.loadGraphMigrationCapsule('', '', ''), /closed/);
    await assert.rejects(stores.transitions.loadExecutionLease('', ''), /closed/);
    await assert.rejects(stores.transitions.loadChildRelationHead('', ''), /closed/);
    await assert.rejects(stores.transitions.loadChildRelation('', '', ''), /closed/);
    await assert.rejects(stores.transitions.loadChildRelations('', ''), /closed/);

    const unawaited = neograph.pgliteStores(db);
    assert.throws(
      () => neograph.programs({ provider: provider(), stores: unawaited }),
      (err) => err instanceof NeoGraphError && /Promise/.test(err.message) && /await/.test(err.message),
    );
    resolvedLate = await unawaited;
  } finally {
    await resolvedLate?.close?.();
    await resolvedLate?.whenClosed?.();
    await stores.close();
    await stores.whenClosed();
    await db.close();
  }
});

// 6. Async store_checks.mjs Scenario 8 over real createPgliteStores (when store_checks.mjs exists in build dir).
const storeChecksPath = path.join(directory, 'store_checks.mjs');
if (fs.existsSync(storeChecksPath)) {
  await check('async store_checks.mjs Scenario 8 completes over createPgliteStores', async () => {
    const { default: createCheckModule } = await import(pathToFileURL(storeChecksPath).href);
    const { installStoreBridge, registerStores, releaseStores } = await import(
      pathToFileURL(path.join(directory, 'stores.mjs')).href,
    );
    const { createPgliteStores } = await import(pathToFileURL(path.join(directory, 'pglite_stores.mjs')).href);

    const checkModule = await createCheckModule();
    installStoreBridge(checkModule);
    const db = new PGlite();
    const pgStores = await createPgliteStores(checkModule, db);
    const handle = registerStores(checkModule, pgStores);
    try {
      const started = checkModule._ng_check_begin(8, handle, handle);
      assert.equal(started, 0, checkModule.UTF8ToString(checkModule._ng_check_report()));

      const deadline = Date.now() + 30000;
      while (checkModule._ng_check_state() === 0) {
        while (checkModule._ng_check_step()) {
          // Drain ready HostLoop turns.
        }
        if (checkModule._ng_check_state() !== 0) break;
        if (Date.now() > deadline) {
          throw new Error(
            `store_checks Scenario 8 timed out: ${checkModule.UTF8ToString(checkModule._ng_check_report())}`,
          );
        }
        await sleep(2);
      }

      assert.equal(
        checkModule._ng_check_state(),
        1,
        checkModule.UTF8ToString(checkModule._ng_check_report()),
      );
      const report = JSON.parse(checkModule.UTF8ToString(checkModule._ng_check_report()));
      const bridge = JSON.parse(checkModule.UTF8ToString(checkModule._ng_check_bridge()));
      assert.equal(report.admitted, true);
      assert.equal(report.status, 'completed');
      assert.equal(bridge.immediate, 0);
    } finally {
      checkModule._ng_check_end();
      releaseStores(checkModule, handle);
      await pgStores.close();
      await pgStores.whenClosed();
      await db.close();
    }
  });
}

await server.close();
if (failures > 0) {
  console.log(`${failures} check(s) failed`);
  process.exit(1);
}
console.log('all checks passed');
