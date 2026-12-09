// SQLite-backed stores for the WebAssembly module under Node (wasm/sqlite_stores.cpp, wasm/stores.mjs).
//
// Checks:
// 1. Persistence across module instances through an Emscripten NODEFS-mounted directory, verifying with Node's `fs`
//    that the database file exists on the host file system and that a new module instance reopens the directory, reads
//    persisted Program versions and run states (both completed and interrupted), and resumes the interrupted run.
// 2. Multiple SQLite stores (checkpoints, transitions, programs, grants) sharing one database file across two
//    interleaved runs on the host event loop, coordinated by Promises with no fixed delays and no busy errors.
// 3. Refusal of file-backed stores outside Node.js (never falling back to MEMFS), refusal of relative directory paths,
//    and refusal of a second open of the same database path inside one module instance until the first is closed.
// 4. In-memory SQLite stores (`{ memory: true }`) serving the full pause, fork and resume lifecycle.
//
//   node wasm/test/sqlite_stores_test.mjs <directory with neograph.mjs, stores.mjs, neograph_module.mjs and neograph_module.wasm>
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { pathToFileURL } from 'node:url';
import { startFakeOpenAI, replyTo } from './fake_openai_server.mjs';

const directory = path.resolve(process.argv[2] ?? '.');
const { load, NeoGraphError } = await import(pathToFileURL(path.join(directory, 'neograph.mjs')).href);

const KEY = 'test-key-0123456789';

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
  (result.output.channels?.messages.value ?? result.output.messages)
    .filter((m) => m.role === 'assistant')
    .map((m) => m.content);
const explainFailure = (run) =>
  run?.failure ? `${run.failure.code}: ${run.failure.message}` : `status=${run?.status}`;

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

// 1. Persistence across module instances via NODEFS-mounted directory.
await check('NODEFS directory persists SQLite database file on the host and a new module instance reads and resumes prior runs', async () => {
  const hostDir = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-wasm-sqlite-persist-'));
  try {
    let dbFilePath = '';
    let sequentialVersionId = '';
    let interruptVersionId = '';
    let completedRunId = '';
    let pausedRunId = '';

    // Instance 1: admit Programs, run one to completion and one to an interrupt, then close the instance.
    {
      const instance1 = await load();
      const stores1 = instance1.sqliteStores({ directory: hostDir });
      dbFilePath = stores1.dbPath;
      assert.equal(stores1.journalMode, 'rollback');
      const programs1 = instance1.programs({ provider: provider(), owner: 'sqlite:tenant', stores: stores1 });
      try {
        const seqVersion = await programs1.admit(TWO_TURN_SEQUENTIAL_SOURCE);
        const intVersion = await programs1.admit(TWO_TURN_INTERRUPT_SOURCE);
        sequentialVersionId = seqVersion.id;
        interruptVersionId = intVersion.id;

        const completed = await programs1.run(seqVersion, { input: ask('Persist complete') });
        assert.equal(completed.status, 'completed', explainFailure(completed));
        completedRunId = completed.runId;

        const pausedRun = programs1.start(intVersion, { input: ask('Persist pause') });
        const paused = await pausedRun.result;
        assert.equal(paused.status, 'interrupted', explainFailure(paused));
        assert.ok(paused.checkpointId);
        assert.ok(paused.interrupt?.pendingId);
        pausedRunId = paused.runId;
      } finally {
        programs1.release();
        stores1.close();
      }
    }

    // Verify with Node's fs that the SQLite database file exists on the host file system and is non-empty.
    assert.ok(dbFilePath.startsWith(hostDir), `expected dbFilePath under ${hostDir}, got ${dbFilePath}`);
    assert.equal(fs.existsSync(dbFilePath), true, `database file does not exist on host: ${dbFilePath}`);
    const stat = fs.statSync(dbFilePath);
    assert.ok(stat.isFile() && stat.size > 0, `expected non-empty database file, got size ${stat.size}`);

    // Instance 2: brand-new WebAssembly module instance reopens the same host directory and inspects/continues state.
    {
      const instance2 = await load();
      const stores2 = instance2.sqliteStores({ directory: hostDir });
      const programs2 = instance2.programs({ provider: provider(), owner: 'sqlite:tenant', stores: stores2 });
      try {
        // Admitted versions are present in the reopened SQLite ProgramStore.
        const storedSeqVersion = stores2.programs.getVersion('sqlite:tenant', sequentialVersionId);
        assert.equal(typeof storedSeqVersion, 'string');
        assert.equal(JSON.parse(storedSeqVersion).id, sequentialVersionId);
        const storedIntVersion = stores2.programs.getVersion('sqlite:tenant', interruptVersionId);
        assert.equal(typeof storedIntVersion, 'string');
        assert.equal(JSON.parse(storedIntVersion).id, interruptVersionId);

        // The completed run's result and transition record are readable in the new module instance.
        const completedState = await programs2.result(completedRunId);
        assert.ok(completedState !== null);
        assert.equal(completedState.status, 'completed', explainFailure(completedState));
        assert.deepEqual(replies(completedState), [
          replyTo('Persist complete'),
          replyTo('Persist complete'),
        ]);

        // The interrupted run's paused state and publication head are readable in the new module instance.
        const pausedState = await programs2.result(pausedRunId);
        assert.ok(pausedState !== null);
        assert.equal(pausedState.status, 'interrupted', explainFailure(pausedState));
        assert.ok(pausedState.checkpointId);
        assert.ok(pausedState.interrupt?.pendingId);
        const head = stores2.transitions.loadRunPublicationHead('sqlite:tenant', pausedRunId);
        assert.ok(head !== null && typeof head.run_record === 'string');
        assert.equal(JSON.parse(head.run_record).run_id, pausedRunId);

        // Running the previously admitted version in the second module instance without re-admitting succeeds.
        const secondRun = await programs2.run(sequentialVersionId, { input: ask('Second instance run') });
        assert.equal(secondRun.status, 'completed', explainFailure(secondRun));
        assert.deepEqual(replies(secondRun), [
          replyTo('Second instance run'),
          replyTo('Second instance run'),
        ]);
      } finally {
        programs2.release();
        stores2.close();
      }
    }
  } finally {
    fs.rmSync(hostDir, { recursive: true, force: true });
  }
});

// 2. Several stores on one file, two runs interleaved on the host loop: no busy errors, both complete.
await check('several SQLite stores on one file serve two interleaved runs on the host loop without busy errors', async () => {
  // Promise-gated HTTP server that deterministically interleaves the two runs' model calls without fixed delays.
  let arrivedCount = 0;
  const pendingResponses = [];
  let releasePair;
  let pairReady = new Promise((resolve) => {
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
    const reply = replyTo(prompt);

    const respond = () => {
      const usage = { prompt_tokens: 3, completion_tokens: 5, total_tokens: 8 };
      if (!body.stream) {
        res.writeHead(200, { 'content-type': 'application/json' });
        res.end(
          JSON.stringify({
            id: 'chatcmpl-interleaved',
            object: 'chat.completion',
            created: 1,
            model: body.model ?? 'fixture-model',
            choices: [{ index: 0, message: { role: 'assistant', content: reply }, finish_reason: 'stop' }],
            usage,
          }),
        );
        return;
      }
      res.writeHead(200, { 'content-type': 'text/event-stream', 'cache-control': 'no-cache' });
      const chunk = (delta, finish = null, withUsage = false) =>
        `data: ${JSON.stringify({
          id: 'chatcmpl-interleaved',
          object: 'chat.completion.chunk',
          created: 1,
          model: body.model ?? 'fixture-model',
          choices: [{ index: 0, delta, finish_reason: finish }],
          ...(withUsage && { usage }),
        })}\n\n`;
      res.write(chunk({ role: 'assistant', content: reply }));
      res.write(chunk({}, 'stop', true));
      res.write('data: [DONE]\n\n');
      res.end();
    };

    pendingResponses.push(respond);
    arrivedCount += 1;
    if (arrivedCount % 2 === 0) {
      const currentRelease = releasePair;
      pairReady = new Promise((resolve) => {
        releasePair = resolve;
      });
      currentRelease();
    }
  });

  await new Promise((resolve) => interleaveHttp.listen(0, '127.0.0.1', resolve));
  const address = interleaveHttp.address();
  const interleaveUrl = `http://127.0.0.1:${address.port}`;

  const hostDir = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-wasm-sqlite-interleave-'));
  try {
    const neograph = await load();
    const stores = neograph.sqliteStores({ directory: hostDir });
    try {
      const programs = neograph.programs({ provider: provider(interleaveUrl), owner: 'sqlite:interleave', stores });
      try {
    const version = await programs.admit(TWO_TURN_SEQUENTIAL_SOURCE);

    // Start two runs concurrently on the same SQLite database file.
    const runA = programs.start(version, { input: ask('Run-A') });
    const runB = programs.start(version, { input: ask('Run-B') });

    const awaitPairOrEarlyEnd = () =>
      Promise.race([
        pairReady,
        runA.result.then((r) => {
          throw new Error(`runA ended unexpectedly before model pair arrived: ${explainFailure(r)}`);
        }),
        runB.result.then((r) => {
          throw new Error(`runB ended unexpectedly before model pair arrived: ${explainFailure(r)}`);
        }),
      ]);

    // Wait for both runs to enter their first model call.
    await awaitPairOrEarlyEnd();
    const turn1Second = pendingResponses.pop();
    const turn1First = pendingResponses.pop();

    // Interleave grant and catalog store operations on the same SQLite file while both runs are in flight.
    const grantAdmitted = stores.grants.admit({
      owner_scope: 'sqlite:interleave',
      program_version_id: version.id,
      run_id: runA.id,
      operation_id: 'op-interleave',
      attempt: 1,
      binding_fingerprint: 'fp-1',
      grant_id: 'grant-interleave-1',
    });
    assert.equal(grantAdmitted, 'admitted');
    assert.equal(stores.programs.listVersions('sqlite:interleave').length, 1);

    // Release first-turn responses in reverse arrival order so the two runs interleave their checkpoint and transition writes.
    turn1Second();
    turn1First();

    // Wait for both runs to enter their second model call.
    await awaitPairOrEarlyEnd();
    const turn2Second = pendingResponses.pop();
    const turn2First = pendingResponses.pop();
    turn2First();
    turn2Second();

    const [resultA, resultB] = await Promise.all([runA.result, runB.result]);
    assert.equal(resultA.status, 'completed', explainFailure(resultA));
    assert.equal(resultB.status, 'completed', explainFailure(resultB));
    assert.deepEqual(replies(resultA), [replyTo('Run-A'), replyTo('Run-A')]);
    assert.deepEqual(replies(resultB), [replyTo('Run-B'), replyTo('Run-B')]);

    const recordA = stores.transitions.load('sqlite:interleave', runA.id);
    const recordB = stores.transitions.load('sqlite:interleave', runB.id);
    assert.equal(typeof recordA, 'string');
    assert.equal(JSON.parse(recordA).run_id, runA.id);
    assert.equal(typeof recordB, 'string');
    assert.equal(JSON.parse(recordB).run_id, runB.id);
      } finally {
        programs.release();
      }
    } finally {
      stores.close();
    }
  } finally {
    fs.rmSync(hostDir, { recursive: true, force: true });
    interleaveHttp.closeAllConnections();
    await new Promise((resolve) => interleaveHttp.close(resolve));
  }
});

// 3. Refusal outside Node.js, relative path refusal, and duplicate database path open refusal (including symlinks).
await check('opening a file-backed store outside Node or opening the same database path twice in one instance is refused', async () => {
  const hostDir = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-wasm-sqlite-refuse-'));
  const symlinkDir = `${hostDir}-symlink`;
  const neograph = await load();
  try {
    fs.symlinkSync(hostDir, symlinkDir);
    // Outside Node.js, opening a file-backed store fails with a clear error instead of falling back to MEMFS.
    assert.throws(
      () => neograph.sqliteStores({ directory: hostDir, _simulateBrowser: true }),
      (error) =>
        error instanceof NeoGraphError &&
        error.message.includes('file-backed SQLite stores require Node.js (NODEFS)'),
    );

    // A relative directory path is refused.
    assert.throws(
      () => neograph.sqliteStores({ directory: 'relative/sqlite/dir' }),
      (error) => error instanceof NeoGraphError && error.message.includes('must be an absolute path'),
    );

    // Opening the same database path a second time in the same module instance is refused.
    const firstOpen = neograph.sqliteStores({ directory: hostDir });
    try {
      assert.throws(
        () => neograph.sqliteStores({ directory: hostDir }),
        (error) =>
          error instanceof NeoGraphError &&
          error.message.includes('already open in this module instance'),
      );

      // An equivalent non-normalized path to the same directory is also refused.
      const unnormalizedDir = path.join(hostDir, '.', '..', path.basename(hostDir));
      assert.throws(
        () => neograph.sqliteStores({ directory: unnormalizedDir }),
        (error) =>
          error instanceof NeoGraphError &&
          error.message.includes('already open in this module instance'),
      );

      // A symlink alias to the same directory is also refused.
      assert.throws(
        () => neograph.sqliteStores({ directory: symlinkDir }),
        (error) =>
          error instanceof NeoGraphError &&
          error.message.includes('already open in this module instance'),
      );
    } finally {
      firstOpen.close();
    }

    // Once the first store set is closed, reopening the same directory (or symlink) in the same module instance succeeds.
    await firstOpen.whenClosed();
    const reopened = neograph.sqliteStores({ directory: hostDir });
    reopened.close();
  } finally {
    fs.rmSync(symlinkDir, { force: true });
    fs.rmSync(hostDir, { recursive: true, force: true });
  }
});

// 4. In-memory SQLite stores support pause, fork, and resume.
await check('in-memory SQLite stores ({ memory: true }) serve pause, fork and resume', async () => {
  const neograph = await load();
  const storesA = neograph.sqliteStores({ memory: true });
  const storesB = neograph.sqliteStores({ memory: true });
  const programs = neograph.programs({ provider: provider(), stores: storesA });
  try {
    const version = await programs.admit(TWO_TURN_INTERRUPT_SOURCE);
    const run = programs.start(version, { input: ask('Memory hello') });
    const paused = await run.result;
    assert.equal(paused.status, 'interrupted', explainFailure(paused));

    const forked = await run.fork('memory fork').result;
    const resumed = await run.resume('memory resume').result;
    assert.equal(forked.status, 'completed', explainFailure(forked));
    assert.equal(resumed.status, 'completed', explainFailure(resumed));
    assert.deepEqual(replies(forked), [replyTo('Memory hello'), replyTo('memory fork')]);
    assert.deepEqual(replies(resumed), [replyTo('Memory hello'), replyTo('memory resume')]);

    // storesB is an independent in-memory SQLite store set.
    assert.equal(storesB.programs.getVersion('js:programs', version.id), null);
  } finally {
    programs.release();
    storesA.close();
    storesB.close();
  }
});

// 5. Out-of-order close (stores.close before programs.release) and auto-owned programs({ stores: { directory } }).
await check('stores.close() before programs.release() and auto-owned store options close cleanly for reopen', async () => {
  const hostDirA = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-wasm-sqlite-order-'));
  const hostDirB = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-wasm-sqlite-owned-'));
  const neograph = await load();
  try {
    // Subtest A: close explicit stores first, then release Programs.
    const stores1 = neograph.sqliteStores({ directory: hostDirA });
    const programs1 = neograph.programs({ provider: provider(), owner: 'sqlite:order', stores: stores1 });
    try {
      const version1 = await programs1.admit(TWO_TURN_SEQUENTIAL_SOURCE);
      const done1 = await programs1.run(version1, { input: ask('Order test') });
      assert.equal(done1.status, 'completed', explainFailure(done1));

      stores1.close();
      await stores1.whenClosed();
      await assert.rejects(() => programs1.admit(TWO_TURN_SEQUENTIAL_SOURCE), NeoGraphError);
    } finally {
      programs1.release();
      stores1.close();
    }
    await stores1.whenClosed();

    const reopenedA = neograph.sqliteStores({ directory: hostDirA });
    try {
      assert.equal(reopenedA.dbPath.endsWith('neograph.sqlite'), true);
    } finally {
      reopenedA.close();
    }
    await reopenedA.whenClosed();

    // Subtest B: pass sqliteStores options directly to programs({ stores: { directory } }).
    const owned = neograph.programs({ provider: provider(), owner: 'sqlite:owned', stores: { directory: hostDirB } });
    try {
      const versionB = await owned.admit(TWO_TURN_SEQUENTIAL_SOURCE);
      const doneB = await owned.run(versionB, { input: ask('Owned test') });
      assert.equal(doneB.status, 'completed', explainFailure(doneB));
    } finally {
      owned.release();
    }

    const reopenedB = neograph.sqliteStores({ directory: hostDirB });
    try {
      assert.equal(reopenedB.dbPath.endsWith('neograph.sqlite'), true);
    } finally {
      reopenedB.close();
    }
    await reopenedB.whenClosed();
  } finally {
    fs.rmSync(hostDirA, { recursive: true, force: true });
    fs.rmSync(hostDirB, { recursive: true, force: true });
  }
});

// 6. Closing stores or releasing auto-owned Programs during an in-flight model call keeps NODEFS mounted until drain.
await check('closing sqliteStores or releasing owned Programs mid-flight cancels safely and defers unmount until drain', async () => {
  const waiters = [];
  const gateHttp = http.createServer((_req, _res) => {
    const next = waiters.shift();
    if (next) next();
  });
  await new Promise((resolve) => gateHttp.listen(0, '127.0.0.1', resolve));
  const gateUrl = `http://127.0.0.1:${gateHttp.address().port}`;
  const awaitEntry = () => new Promise((resolve) => waiters.push(resolve));

  const hostDirA = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-wasm-sqlite-inflight-stores-'));
  const hostDirB = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-wasm-sqlite-inflight-owned-'));
  const neograph = await load();
  try {
    // Case A: explicit stores.close() while a run is mid-flight in fetch.
    const stores1 = neograph.sqliteStores({ directory: hostDirA });
    const programs1 = neograph.programs({ provider: provider(gateUrl), owner: 'sqlite:inflight', stores: stores1 });
    let reopened1 = null;
    try {
      const version1 = await programs1.admit(TWO_TURN_SEQUENTIAL_SOURCE);
      const entered1 = awaitEntry();
      const run1 = programs1.start(version1, { input: ask('Mid-flight stores.close') });
      await Promise.race([
        entered1,
        run1.result.then((r) => {
          throw new Error(`run1 ended before request arrived: ${explainFailure(r)}`);
        }),
      ]);

      stores1.close();
      // While the cancelled run drains on future loop turns, active_paths stays reserved and NODEFS stays mounted.
      assert.throws(
        () => neograph.sqliteStores({ directory: hostDirA }),
        (error) =>
          error instanceof NeoGraphError &&
          error.message.includes('already open in this module instance'),
      );

      const [res1] = await Promise.all([run1.result, stores1.whenClosed()]);
      assert.equal(res1.status, 'cancelled', explainFailure(res1));
      programs1.release();

      reopened1 = neograph.sqliteStores({ directory: hostDirA });
      const check1 = neograph.programs({ provider: provider(), owner: 'sqlite:inflight', stores: reopened1 });
      try {
        const persisted1 = await check1.result(run1.id);
        assert.ok(persisted1 !== null);
        assert.equal(persisted1.status, 'cancelled', explainFailure(persisted1));
      } finally {
        check1.release();
      }
    } finally {
      reopened1?.close();
      programs1.release();
      stores1.close();
    }

    // Case B: owned.release() with { directory } stores while a run is mid-flight in fetch.
    const owned = neograph.programs({
      provider: provider(gateUrl),
      owner: 'sqlite:inflight-owned',
      stores: { directory: hostDirB },
    });
    const entered2 = awaitEntry();
    const version2 = await owned.admit(TWO_TURN_SEQUENTIAL_SOURCE);
    const run2 = owned.start(version2, { input: ask('Mid-flight owned.release') });
    await Promise.race([
      entered2,
      run2.result.then((r) => {
        throw new Error(`run2 ended before request arrived: ${explainFailure(r)}`);
      }),
    ]);

    owned.release();
    assert.throws(
      () => neograph.sqliteStores({ directory: hostDirB }),
      (error) =>
        error instanceof NeoGraphError &&
        error.message.includes('already open in this module instance'),
    );

    const res2 = await run2.result;
    assert.equal(res2.status, 'cancelled', explainFailure(res2));
    const reopened2 = neograph.sqliteStores({ directory: hostDirB });
    try {
      const check2 = neograph.programs({ provider: provider(), owner: 'sqlite:inflight-owned', stores: reopened2 });
      try {
        const persisted2 = await check2.result(run2.id);
        assert.ok(persisted2 !== null);
        assert.equal(persisted2.status, 'cancelled', explainFailure(persisted2));
      } finally {
        check2.release();
      }
    } finally {
      reopened2.close();
    }
  } finally {
    fs.rmSync(hostDirA, { recursive: true, force: true });
    fs.rmSync(hostDirB, { recursive: true, force: true });
    gateHttp.closeAllConnections();
    await new Promise((resolve) => gateHttp.close(resolve));
  }
});

// 7. Releasing Programs and closing SQLite stores while a spawned child launches and checkpoints does not UAF Host.
await check('releasing Programs and closing sqliteStores while spawned child launches or checkpoints drains safely', async () => {
  const fixtureId = (name) => 'sha256:' + createHash('sha256').update(name).digest('hex');
  const templateId = fixtureId('sqlite child close template');
  const validatorId = fixtureId('sqlite child close validator');
  const contractId = fixtureId('sqlite child close contract');
  const limits = {
    wallTimeMs: 3600000, modelTokens: 100000000, monetaryMicrounits: 1000000000,
    maxConcurrency: 16, maxProgramOperations: 100000, maxCoreSteps: 100000,
    maxDynamicCompiles: 16, maxChildDepth: 4, maxTotalChildren: 16,
  };
  const rootBudget = {
    wallTimeMs: 60000, modelTokens: 20000, monetaryMicrounits: 10000,
    maxConcurrency: 4, maxProgramOperations: 24, maxCoreSteps: 60,
    maxDynamicCompiles: 2, maxChildDepth: 2, maxTotalChildren: 4,
  };
  const childBudget = {
    wallTimeMs: 30000, modelTokens: 5000, monetaryMicrounits: 2000,
    maxConcurrency: 1, maxProgramOperations: 8, maxCoreSteps: 20,
    maxDynamicCompiles: 0, maxChildDepth: 0, maxTotalChildren: 0,
  };
  const authority = {
    grant: {
      templateIdentity: templateId, validatorIdentity: validatorId, contractIdentity: contractId,
      allowedCapabilities: [], allowedEffects: [], childBudget,
    },
    semanticDecision: {
      validatorIdentity: validatorId, contractIdentity: contractId, accepted: true, evidence: { reviewedBy: 'test host' },
    },
  };
  const parentSource = `
export function define() {
  return ng.graph("sqlite-child-parent")
    .channel("messages", {reducer: "append", initial: []})
    .node("step", {type: "llm_call"})
    .entry("step").exit("step");
}
export function* main(input) {
  yield ng.checkpoint({stage: "propose-child"}, "parent:propose");
  return yield ng.await(ng.spawn("child_worker", input, "parent:spawn"), 30000, "parent:await");
}
`;
  const childSource = `
export function define() {
  return ng.graph("sqlite-child-worker")
    .channel("messages", {reducer: "append", initial: []})
    .node("worker", {type: "llm_call"})
    .entry("worker").exit("worker");
}
export function* main(input) {
  yield ng.checkpoint({stage: "child-ready"}, "child:ready");
  const reply = yield ng.callCore("sqlite-child-worker", input, "child:work");
  return {messages: reply.messages};
}
`;

  const waiters = [];
  const gateHttp = http.createServer((_req, _res) => {
    const next = waiters.shift();
    if (next) next();
  });
  await new Promise((resolve) => gateHttp.listen(0, '127.0.0.1', resolve));
  const gateUrl = `http://127.0.0.1:${gateHttp.address().port}`;
  const awaitEntry = () => new Promise((resolve) => waiters.push(resolve));

  const hostDirLaunch = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-wasm-sqlite-child-launch-'));
  const hostDirGated = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-wasm-sqlite-child-gated-'));
  const neograph = await load();
  try {
    // Subtest A: release Programs and close stores while spawned child is launching/checkpointing on HostLoop.
    const storesLaunch = neograph.sqliteStores({ directory: hostDirLaunch });
    const programsLaunch = neograph.programs({
      limits, provider: provider(gateUrl), budget: rootBudget, owner: 'sqlite:child-launch', stores: storesLaunch,
    });
    let reopenedLaunch = null;
    try {
      const parentVer = await programsLaunch.admit({ javascript: parentSource, budget: {} });
      const parentRun = programsLaunch.start(parentVer, { input: ask('Child launch release') });
      const proposeHold = await parentRun.handoff();
      assert.equal(proposeHold.value.stage, 'propose-child');
      await parentRun.synthesizeChild('child_worker', childSource, { budget: childBudget, ...authority });
      assert.equal(await parentRun.releaseHandoff(), true);

      // Tear down Host while child launch/checkpoint_handler executes on HostLoop.
      programsLaunch.release();
      storesLaunch.close();
      const [parentRes] = await Promise.all([parentRun.result, storesLaunch.whenClosed()]);
      assert.equal(parentRes.status, 'cancelled', explainFailure(parentRes));

      reopenedLaunch = neograph.sqliteStores({ directory: hostDirLaunch });
      assert.equal(reopenedLaunch.dbPath.endsWith('neograph.sqlite'), true);
    } finally {
      reopenedLaunch?.close();
      if (reopenedLaunch) await reopenedLaunch.whenClosed();
      programsLaunch.release();
      storesLaunch.close();
      await storesLaunch.whenClosed();
    }

    // Subtest B: child checkpoints, resumes past checkpoint into gated HTTP fetch, then Programs + stores close.
    const storesGated = neograph.sqliteStores({ directory: hostDirGated });
    const programsGated = neograph.programs({
      limits, provider: provider(gateUrl), budget: rootBudget, owner: 'sqlite:child-gated', stores: storesGated,
    });
    let reopenedGated = null;
    try {
      const parentVer = await programsGated.admit({ javascript: parentSource, budget: {} });
      const parentRun = programsGated.start(parentVer, { input: ask('Child gated release') });
      const proposeHold = await parentRun.handoff();
      assert.equal(proposeHold.value.stage, 'propose-child');
      await parentRun.synthesizeChild('child_worker', childSource, { budget: childBudget, ...authority });
      assert.equal(await parentRun.releaseHandoff(), true);

      const childHold = await programsGated.handoff();
      assert.equal(childHold.value.stage, 'child-ready');
      const childEntered = awaitEntry();
      assert.equal(await programsGated.releaseHandoff(childHold.runId), true);
      await Promise.race([
        childEntered,
        parentRun.result.then((r) => {
          throw new Error(`parentRun ended before child entered fetch: ${explainFailure(r)}`);
        }),
      ]);

      programsGated.release();
      storesGated.close();
      const [parentRes] = await Promise.all([parentRun.result, storesGated.whenClosed()]);
      assert.equal(parentRes.status, 'cancelled', explainFailure(parentRes));

      reopenedGated = neograph.sqliteStores({ directory: hostDirGated });
      assert.equal(reopenedGated.dbPath.endsWith('neograph.sqlite'), true);
    } finally {
      reopenedGated?.close();
      if (reopenedGated) await reopenedGated.whenClosed();
      programsGated.release();
      storesGated.close();
      await storesGated.whenClosed();
    }
  } finally {
    fs.rmSync(hostDirLaunch, { recursive: true, force: true });
    fs.rmSync(hostDirGated, { recursive: true, force: true });
    gateHttp.closeAllConnections();
    await new Promise((resolve) => gateHttp.close(resolve));
  }
});

await check('WASM SQLite store deduplicates shared large JSON sub-values across persistent runs and reopens cleanly', async () => {
  const hostDir = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-wasm-sqlite-shared-blob-'));
  try {
    const sharedCtx = 'q'.repeat(131072);
    let dbFilePath = '';
    let runIds = [];
    {
      const instance1 = await load();
      const stores1 = instance1.sqliteStores({ directory: hostDir });
      dbFilePath = stores1.dbPath;
      const programs1 = instance1.programs({ provider: provider(), owner: 'sqlite:sb', stores: stores1 });
      try {
        const version = await programs1.admit(TWO_TURN_SEQUENTIAL_SOURCE);
        const firstDone = await programs1.start(version, {
          input: { ...ask('SB-0'), ctx: sharedCtx },
        }).result;
        assert.equal(firstDone.status, 'completed', explainFailure(firstDone));
        runIds.push(firstDone.runId);
        const bytesAfterOne = fs.statSync(dbFilePath).size;

        for (let i = 1; i <= 4; i += 1) {
          const done = await programs1.start(version, {
            input: { ...ask(`SB-${i}`), ctx: sharedCtx },
          }).result;
          assert.equal(done.status, 'completed', explainFailure(done));
          runIds.push(done.runId);
        }
        const bytesAfterFive = fs.statSync(dbFilePath).size;
        const deltaBytes = bytesAfterFive - bytesAfterOne;
        assert.ok(
          deltaBytes < 2 * sharedCtx.length,
          `expected 4 extra runs sharing 128 KiB ctx to deduplicate instead of copying (delta=${deltaBytes})`,
        );
      } finally {
        programs1.release();
        stores1.close();
        await stores1.whenClosed();
      }
    }

    {
      const instance2 = await load();
      const stores2 = instance2.sqliteStores({ directory: hostDir });
      const programs2 = instance2.programs({ provider: provider(), owner: 'sqlite:sb', stores: stores2 });
      try {
        for (const runId of runIds) {
          const got = await programs2.result(runId);
          assert.equal(got.status, 'completed', explainFailure(got));
          assert.deepEqual(got.trace, ['first', 'second']);
        }
      } finally {
        programs2.release();
        stores2.close();
        await stores2.whenClosed();
      }
    }
  } finally {
    fs.rmSync(hostDir, { recursive: true, force: true });
  }
});

await server.close();

if (failures > 0) {
  console.log(`${failures} check(s) failed`);
  process.exit(1);
}
console.log('all checks passed');
