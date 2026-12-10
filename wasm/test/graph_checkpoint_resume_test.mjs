// Offline tests for plain Graph checkpoint resume, getState, getStateHistory, and fork
// across in-memory stores, Promise-returning JS CheckpointStore, and SQLite stores (when enabled).
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const directory = path.resolve(process.argv[2] ?? '.');
const { load, GraphInterrupt } = await import(pathToFileURL(path.join(directory, 'neograph.mjs')).href);

const ng = await load();
const caps = ng.capabilities();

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

const graphDef = {
  channels: {
    step_log: { reducer: 'append', initial: [] },
    answer: { reducer: 'overwrite', initial: '' },
  },
  nodes: {
    first: { type: 'step_one' },
    second: { type: 'step_two' },
  },
  edges: [
    { from: '__start__', to: 'first' },
    { from: 'first', to: 'second' },
    { from: 'second', to: '__end__' },
  ],
};

const compileWithBackend = (checkpoints) => ng.compile(graphDef, null, {
  checkpoints,
  nodes: {
    step_one: () => ({ step_log: ['s1'] }),
    step_two: async ({ ctx }) => {
      if (ctx.resumeValue == null) {
        throw new GraphInterrupt({ question: 'approve step 2?' }, 'awaiting approval');
      }
      return {
        step_log: [`s2:${ctx.resumeValue}`],
        answer: String(ctx.resumeValue),
      };
    },
  },
});

async function verifyLifecycle(backendFactory, label) {
  const { checkpoints, cleanup } = backendFactory();
  const g = compileWithBackend(checkpoints);
  try {
    const paused = await g.run({}, { threadId: `${label}-main` });
    assert.equal(paused.status, 'interrupted');
    assert.equal(paused.threadId, `${label}-main`);
    assert.ok(paused.checkpointId);
    assert.equal(paused.pendingInterrupts?.length, 1);

    const latest = await g.getState(`${label}-main`);
    assert.ok(latest);
    assert.equal(latest.threadId, `${label}-main`);
    assert.equal(latest.checkpointId, paused.checkpointId);
    assert.deepEqual(latest.values.channels.step_log.value, ['s1']);

    const history = await g.getStateHistory(`${label}-main`, 10);
    assert.ok(history.length >= 2);
    assert.equal(history[0].checkpointId, paused.checkpointId);

    const forked = await g.fork(`${label}-main`, `${label}-fork`);
    assert.equal(forked.threadId, `${label}-fork`);
    assert.equal(forked.sourceThreadId, `${label}-main`);
    assert.equal(forked.sourceCheckpointId, paused.checkpointId);
    assert.notEqual(forked.checkpointId, paused.checkpointId);

    const resumedMain = await g.resume(`${label}-main`, 'main-ok');
    assert.equal(resumedMain.status, 'completed');
    assert.equal(resumedMain.output.channels.answer.value, 'main-ok');
    assert.deepEqual(resumedMain.output.channels.step_log.value, ['s1', 's2:main-ok']);

    const resumedFork = await g.resume(`${label}-fork`, 'fork-ok');
    assert.equal(resumedFork.status, 'completed');
    assert.equal(resumedFork.output.channels.answer.value, 'fork-ok');
    assert.deepEqual(resumedFork.output.channels.step_log.value, ['s1', 's2:fork-ok']);
  } finally {
    g.release();
    await cleanup();
  }
}

await check('plain Graph interrupt, getState, getStateHistory, fork, resume over in-memory checkpoints', async () => {
  await verifyLifecycle(() => ({ checkpoints: 'memory', cleanup: async () => {} }), 'mem');
});

if (caps.jsStores) {
  await check('plain Graph interrupt, getState, getStateHistory, fork, resume over ng.memoryStores()', async () => {
    const memStores = ng.memoryStores();
    await verifyLifecycle(() => ({
      checkpoints: memStores,
      cleanup: async () => { memStores.release(); },
    }), 'memstores');
  });
}

await check('plain Graph interrupt, getState, getStateHistory, fork, resume over async JS CheckpointStore', async () => {
  await verifyLifecycle(() => {
    const byId = new Map();
    const threads = new Map();
    const writes = new Map();
    const tick = () => new Promise((r) => setTimeout(r, 1));
    const asyncStore = {
      async save(cp) {
        await tick();
        const copy = structuredClone(cp);
        byId.set(copy.id, copy);
        const list = (threads.get(copy.thread_id) ?? []).filter((x) => x.id !== copy.id);
        list.unshift(copy);
        threads.set(copy.thread_id, list);
      },
      async loadLatest(threadId) {
        await tick();
        const list = threads.get(threadId);
        return list?.length ? structuredClone(list[0]) : null;
      },
      async loadById(id) {
        await tick();
        const cp = byId.get(id);
        return cp ? structuredClone(cp) : null;
      },
      async list(threadId, limit = 100) {
        await tick();
        return (threads.get(threadId) ?? []).slice(0, limit).map((x) => structuredClone(x));
      },
      async deleteThread(threadId) {
        await tick();
        threads.delete(threadId);
      },
      async putWrites(threadId, parentId, write) {
        await tick();
        const key = `${threadId}\0${parentId}`;
        const list = writes.get(key) ?? [];
        list.push(structuredClone(write));
        writes.set(key, list);
      },
      async getWrites(threadId, parentId) {
        await tick();
        return (writes.get(`${threadId}\0${parentId}`) ?? []).map((x) => structuredClone(x));
      },
      async clearWrites(threadId, parentId) {
        await tick();
        writes.delete(`${threadId}\0${parentId}`);
      },
    };
    return { checkpoints: asyncStore, cleanup: async () => {} };
  }, 'jsasync');
});

if (caps.sqlite) {
  await check('plain Graph interrupt, getState, getStateHistory, fork, resume over SQLite stores', async () => {
    const hostDir = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-wasm-graph-sqlite-'));
    const sqlite = ng.sqliteStores({ directory: hostDir });
    await verifyLifecycle(
      () => ({
        checkpoints: sqlite,
        cleanup: async () => {
          sqlite.close();
          await sqlite.whenClosed();
          fs.rmSync(hostDir, { recursive: true, force: true });
        },
      }),
      'sqlite',
    );
  });
} else {
  console.log('ok   skipped SQLite Graph checkpoint test on slim build');
}

if (failures > 0) {
  console.log(`${failures} check(s) failed`);
  process.exit(1);
}
console.log('all checks passed');
