// Offline tests for JS custom nodes, JS async tools, sync reducers & conditions,
// async toolGate, async lifecycle hooks, and policyBundle + SHA-256 verification.
import assert from 'node:assert/strict';
import path from 'node:path';
import { pathToFileURL } from 'node:url';
import { startFakeOpenAI } from './fake_openai_server.mjs';

const directory = path.resolve(process.argv[2] ?? '.');
const { load, NeoGraphError, GraphInterrupt } = await import(pathToFileURL(path.join(directory, 'neograph.mjs')).href);

const ng = await load();
const server = await startFakeOpenAI();
const KEY = 'test-key-ext';

const provider = (extra = {}) => ({
  baseUrl: server.url,
  path: '/v1/chat/completions',
  apiKey: KEY,
  model: 'fixture-model',
  ...extra,
});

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

await check('builtinPolicyBundle and hashPolicyBundle round-trip', async () => {
  const bundle = ng.builtinPolicyBundle();
  assert.ok(bundle.families && bundle.resources && bundle.catalogue);
  assert.match(bundle.sha256, /^[0-9a-f]{64}$/);
  const recomputed = ng.hashPolicyBundle({
    families: bundle.families,
    resources: bundle.resources,
    catalogue: bundle.catalogue,
  });
  assert.equal(recomputed, bundle.sha256);

  const g = ng.compile(
    {
      channels: { out: { reducer: 'overwrite', initial: '' } },
      nodes: { n: { type: 'noop_js' } },
      edges: [{ from: '__start__', to: 'n' }, { from: 'n', to: '__end__' }],
    },
    provider({ policyBundle: bundle, policyBundleSha256: bundle.sha256 }),
    { nodes: { noop_js: () => ({ out: 'ok' }) } },
  );
  try {
    const res = await g.run({});
    assert.equal(res.output.channels.out.value, 'ok');
  } finally {
    g.release();
  }

  assert.throws(
    () => ng.compile(
      { channels: {}, nodes: { n: { type: 'noop_js' } }, edges: [{ from: '__start__', to: 'n' }, { from: 'n', to: '__end__' }] },
      provider({ policyBundle: bundle, policyBundleSha256: '0'.repeat(64) }),
      { nodes: { noop_js: () => ({}) } },
    ),
    /policyBundleSha256 mismatch/,
  );
});

await check('sync & async JS custom nodes, sync reducer & condition, Command routing', async () => {
  const res = await ng.run({
    graph: {
      channels: {
        items: { reducer: 'uniq_append', initial: ['seed'] },
        route: { reducer: 'overwrite', initial: '' },
      },
      nodes: {
        start_step: { type: 'sync_step' },
        async_step: { type: 'async_step' },
        branch_a: { type: 'mark_branch', label: 'path-a' },
        branch_b: { type: 'mark_branch', label: 'path-b' },
      },
      edges: [
        { from: '__start__', to: 'start_step' },
        { from: 'start_step', to: 'async_step' },
        { from: 'branch_a', to: '__end__' },
        { from: 'branch_b', to: '__end__' },
      ],
      conditional_edges: [{
        from: 'async_step',
        condition: 'pick_branch',
        routes: { a: 'branch_a', b: 'branch_b' },
      }],
    },
    reducers: {
      uniq_append: (cur, inc) => {
        const arr = Array.isArray(cur) ? [...cur] : [];
        if (!arr.includes(inc)) arr.push(inc);
        return arr;
      },
    },
    conditions: {
      pick_branch: (state) => (state.channels.items.value.includes('dup') ? 'a' : 'b'),
    },
    nodes: {
      sync_step: () => ({ items: 'dup' }),
      async_step: async () => {
        await Promise.resolve();
        return { items: 'dup' };
      },
      mark_branch: ({ config }) => ({
        $neographResult: true,
        writes: [{ channel: 'route', value: config.label, mode: 'overwrite' }],
      }),
    },
    input: {},
  });
  assert.equal(res.status, 'completed');
  assert.deepEqual(res.output.channels.items.value, ['seed', 'dup']);
  assert.equal(res.output.channels.route.value, 'path-a');
});

await check('async reducer or condition Promise is refused cleanly', async () => {
  await assert.rejects(
    () => ng.run({
      graph: {
        channels: { x: { reducer: 'bad_async_reducer', initial: 0 } },
        nodes: { n: { type: 'js_n' } },
        edges: [{ from: '__start__', to: 'n' }, { from: 'n', to: '__end__' }],
      },
      reducers: { bad_async_reducer: async () => 1 },
      nodes: { js_n: () => ({ x: 2 }) },
      input: { x: 1 },
    }),
    /must be synchronous/,
  );
});

await check('JS async tool + tool_dispatch + toolGate allow / rewrite / deny / interrupt', async () => {
  let lastSeenArgs = null;
  const graphDef = {
    channels: { messages: { reducer: 'append', initial: [] } },
    nodes: {
      llm: { type: 'llm_call', tools: ['lookup'] },
      tools: { type: 'tool_dispatch' },
    },
    edges: [
      { from: '__start__', to: 'llm' },
      { from: 'tools', to: 'llm' },
    ],
    conditional_edges: [{
      from: 'llm',
      condition: 'has_tool_calls',
      routes: { true: 'tools', false: '__end__' },
    }],
  };

  // Allow + rewrite arguments
  const allowed = await ng.run({
    graph: graphDef,
    provider: provider(),
    tools: [{
      name: 'lookup',
      description: 'Lookup value asynchronously',
      parameters: { type: 'object', properties: { query: { type: 'string' } } },
      execute: async (args) => {
        lastSeenArgs = args;
        return `found:${args.query}:${args.tag}`;
      },
    }],
    toolGate: async (call) => ({
      decision: 'allow',
      rewrittenArguments: { ...call.parsedArguments, tag: 'rewritten' },
    }),
    input: { messages: [{ role: 'user', content: 'abc' }] },
  });
  assert.equal(allowed.status, 'completed');
  assert.equal(lastSeenArgs.tag, 'rewritten');
  assert.match(allowed.text, /Tool output: found:abc:rewritten/);

  // Deny
  let executedOnDeny = false;
  const denied = await ng.run({
    graph: graphDef,
    provider: provider(),
    tools: [{
      name: 'lookup',
      execute: async () => {
        executedOnDeny = true;
        return 'should-not-run';
      },
    }],
    toolGate: async () => ({ decision: 'deny', reason: 'policy denied lookup' }),
    input: { messages: [{ role: 'user', content: 'abc' }] },
  });
  assert.equal(executedOnDeny, false);
  assert.match(denied.text, /policy denied lookup/);

  // Interrupt from toolGate with checkpoint resume
  const gated = ng.compile(graphDef, provider(), {
    checkpoints: 'memory',
    tools: [{
      name: 'lookup',
      execute: async () => 'after-approval',
    }],
    toolGate: async (_call, ctx) => {
      if (!ctx.resumeValue) return { decision: 'interrupt', reason: 'confirm lookup', payload: { tier: 'high' } };
      return ctx.resumeValue.approved ? { decision: 'allow' } : { decision: 'deny', reason: 'rejected' };
    },
  });
  try {
    const paused = await gated.run({ messages: [{ role: 'user', content: 'abc' }] }, { threadId: 'tg-1' });
    assert.equal(paused.status, 'interrupted');
    assert.equal(paused.interrupt.value.reason, 'confirm lookup');
    const resumed = await gated.resume('tg-1', { approved: true });
    assert.equal(resumed.status, 'completed');
    assert.match(resumed.text, /Tool output: after-approval/);
  } finally {
    gated.release();
  }
});

await check('async lifecycle hooks observe events and fail closed on HookBoundaryBlocked', async () => {
  const seen = [];
  const ok = await ng.run({
    graph: {
      channels: { v: { reducer: 'overwrite', initial: 0 } },
      nodes: { n: { type: 'js_w' } },
      edges: [{ from: '__start__', to: 'n' }, { from: 'n', to: '__end__' }],
    },
    checkpoints: 'memory',
    nodes: { js_w: () => ({ v: 42 }) },
    hooks: [{
      id: 'audit',
      phase: 'CheckpointPublished',
      blocking: true,
      run: async (evt) => {
        seen.push(evt.phase);
      },
    }],
    input: {},
  });
  assert.equal(ok.status, 'completed');
  assert.ok(seen.includes('checkpoint_published'));

  await assert.rejects(
    () => ng.run({
      graph: {
        channels: { v: { reducer: 'overwrite', initial: 0 } },
        nodes: { n: { type: 'js_w' } },
        edges: [{ from: '__start__', to: 'n' }, { from: 'n', to: '__end__' }],
      },
      checkpoints: 'memory',
      nodes: { js_w: () => ({ v: 42 }) },
      hooks: [{
        id: 'blocker',
        phase: 'CheckpointPublished',
        blocking: true,
        run: async () => {
          throw new Error('blocked checkpoint publication');
        },
      }],
      input: {},
    }),
    (err) => err instanceof NeoGraphError && err.type === 'hook_blocked',
  );
});

await check('GraphInterrupt from JS custom node pauses and resumes', async () => {
  const graph = ng.compile(
    {
      channels: { out: { reducer: 'overwrite', initial: '' } },
      nodes: { ask: { type: 'js_ask' } },
      edges: [{ from: '__start__', to: 'ask' }, { from: 'ask', to: '__end__' }],
    },
    null,
    {
      checkpoints: 'memory',
      nodes: {
        js_ask: ({ ctx }) => {
          if (ctx.resumeValue == null) throw new GraphInterrupt({ prompt: 'need token' }, 'human turn');
          return { out: `got:${ctx.resumeValue}` };
        },
      },
    },
  );
  try {
    const paused = await graph.run({}, { threadId: 'int-node' });
    assert.equal(paused.status, 'interrupted');
    assert.equal(paused.interrupt.node, 'ask');
    assert.equal(paused.interrupt.value.reason, 'human turn');
    assert.deepEqual(paused.interrupt.value.value, { prompt: 'need token' });
    const done = await graph.resume('int-node', 'secret-answer');
    assert.equal(done.output.channels.out.value, 'got:secret-answer');
  } finally {
    graph.release();
  }
});

await check('GraphInterrupt from JS async tool pauses and resumes', async () => {
  let approved = false;
  const graph = ng.compile(
    {
      channels: { messages: { reducer: 'append', initial: [] } },
      nodes: {
        llm: { type: 'llm_call', tools: ['lookup'] },
        tools: { type: 'tool_dispatch' },
      },
      edges: [
        { from: '__start__', to: 'llm' },
        { from: 'tools', to: 'llm' },
      ],
      conditional_edges: [{
        from: 'llm',
        condition: 'has_tool_calls',
        routes: { true: 'tools', false: '__end__' },
      }],
    },
    provider(),
    {
      checkpoints: 'memory',
      tools: [{
        name: 'lookup',
        execute: async (args) => {
          if (!approved) {
            throw new GraphInterrupt({ tool: 'lookup', query: args.query }, 'confirm tool run');
          }
          return `tool-resumed:${args.query}`;
        },
      }],
    },
  );
  try {
    const paused = await graph.run({ messages: [{ role: 'user', content: 'run lookup' }] }, { threadId: 'int-tool' });
    assert.equal(paused.status, 'interrupted');
    assert.equal(paused.interrupt.node, 'tools');
    assert.equal(paused.interrupt.value.reason, 'confirm tool run');
    assert.deepEqual(paused.interrupt.value.value, { tool: 'lookup', query: 'run lookup' });
    approved = true;
    const done = await graph.resume('int-tool', { token: 'approved-77' });
    assert.equal(done.status, 'completed');
    assert.match(done.text, /Tool output: tool-resumed:run lookup/);
  } finally {
    graph.release();
  }
});

await check('sync custom thenable, non-serializable GraphInterrupt, invalid options, and duplicate hooks behave cleanly', async () => {
  // 1. Synchronous custom thenable settles via microtask instead of hanging invoke_async.
  const thenableRes = await ng.run({
    graph: {
      channels: { out: { reducer: 'overwrite', initial: '' } },
      nodes: { step: { type: 'sync_thenable' } },
      edges: [{ from: '__start__', to: 'step' }, { from: 'step', to: '__end__' }],
    },
    nodes: {
      sync_thenable: () => ({
        then(resolve) {
          resolve({ out: 'thenable-ok' });
        },
      }),
    },
    input: {},
  });
  assert.equal(thenableRes.status, 'completed');
  assert.equal(thenableRes.output.channels.out.value, 'thenable-ok');

  // 2. Non-JSON-serializable GraphInterrupt value does not crash across the WASM boundary.
  for (const useAsync of [false, true]) {
    const g = ng.compile(
      {
        channels: { out: { reducer: 'overwrite', initial: '' } },
        nodes: { ask: { type: 'big_int_interrupt' } },
        edges: [{ from: '__start__', to: 'ask' }, { from: 'ask', to: '__end__' }],
      },
      null,
      {
        checkpoints: 'memory',
        nodes: {
          big_int_interrupt: ({ ctx }) => {
            if (ctx.resumeValue != null) return { out: String(ctx.resumeValue) };
            const err = new GraphInterrupt({ big: 1n }, 'bigint interrupt');
            return useAsync ? Promise.reject(err) : (() => { throw err; })();
          },
        },
      },
    );
    try {
      const paused = await g.run({}, { threadId: `bigint-${useAsync}` });
      assert.equal(paused.status, 'interrupted');
      assert.equal(paused.interrupt.value.reason, 'bigint interrupt');
      assert.equal(paused.interrupt.value.value.nonSerializable, true);
    } finally {
      g.release();
    }
  }

  // 3. Invalid checkpoints, duplicate hook target, invalid hook.timeoutMs, and invalid provider throw cleanly.
  assert.throws(
    () => ng.compile(
      { channels: {}, nodes: { n: { type: 'noop_js' } }, edges: [{ from: '__start__', to: 'n' }, { from: 'n', to: '__end__' }] },
      null,
      { checkpoints: 'sqlite', nodes: { noop_js: () => ({}) } },
    ),
    (err) => err instanceof NeoGraphError,
  );
  assert.throws(
    () => ng.compile(
      { channels: {}, nodes: { n: { type: 'noop_js' } }, edges: [{ from: '__start__', to: 'n' }, { from: 'n', to: '__end__' }] },
      null,
      {
        nodes: { noop_js: () => ({}) },
        hooks: [
          { target: 'dup', phase: 'run_started', run: () => {} },
          { target: 'dup', phase: 'run_completed', run: () => {} },
        ],
      },
    ),
    /duplicate hook target/,
  );
  assert.throws(
    () => ng.compile(
      { channels: {}, nodes: { n: { type: 'noop_js' } }, edges: [{ from: '__start__', to: 'n' }, { from: 'n', to: '__end__' }] },
      null,
      {
        nodes: { noop_js: () => ({}) },
        hooks: [{ phase: 'run_started', timeoutMs: -1, run: () => {} }],
      },
    ),
    (err) => err instanceof NeoGraphError,
  );
  assert.throws(
    () => ng.compile(
      { channels: {}, nodes: { n: { type: 'noop_js' } }, edges: [{ from: '__start__', to: 'n' }, { from: 'n', to: '__end__' }] },
      {},
      { nodes: { noop_js: () => ({}) } },
    ),
    (err) => err instanceof NeoGraphError,
  );
});

await server.close();
if (failures > 0) {
  console.log(`${failures} check(s) failed`);
  process.exit(1);
}
console.log('all checks passed');
