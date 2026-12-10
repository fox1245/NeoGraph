// Offline parity tests for Programs:
// 1. pendingEffect metadata & reconcile() (completed / failed) via JS custom node
// 2. endpointNodes (e.g. 'embed') + policyBundle + priceProviderCalls (true/false & refusal)
// 3. Custom JS nodes, reducers, and granted JS async tools (grantTool / revokeToolGrant / toolGate)
// 4. Async lifecycle hooks (HookBoundaryBlocked)
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { pathToFileURL } from 'node:url';
import { startFakeOpenAI } from './fake_openai_server.mjs';

const directory = path.resolve(process.argv[2] ?? '.');
const { load, NeoGraphError, GraphInterrupt } = await import(pathToFileURL(path.join(directory, 'neograph.mjs')).href);

const ng = await load();
const caps = ng.capabilities();
const server = await startFakeOpenAI();
const KEY = 'test-key-parity';

const provider = (extra = {}) => ({
  baseUrl: server.url,
  path: '/v1/chat/completions',
  apiKey: KEY,
  model: 'fixture-model',
  catalogue: { version: 1, models: [{ id: 'fixture-model', input_limit: 1000, output_limit: 200 }] },
  ...extra,
});

function admitOriginInBundle(bundle, anchor, origin) {
  const cloned = structuredClone(bundle);
  const visit = (node) => {
    if (Array.isArray(node)) {
      const hit = node.includes(anchor);
      for (const child of node) {
        if (child && typeof child === 'object') visit(child);
      }
      if (hit && !node.includes(origin)) node.push(origin);
    } else if (node && typeof node === 'object') {
      for (const value of Object.values(node)) visit(value);
    }
  };
  visit(cloned.families);
  return cloned;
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

await check('Programs pendingEffect metadata and reconcile() (completed + failed)', async () => {
  const p = ng.programs({
    provider: provider(),
    owner: 'tenant:reconcile',
    nodes: {
      effect_step: async ({ ctx }) => {
        if (ctx.resumeValue == null) {
          throw new GraphInterrupt({
            __neograph_program_pending_kind: 'effect',
            call_id: `eff-${ctx.threadId}-${ctx.step}`,
            result_schema: {
              type: 'object',
              properties: { receipt: { type: 'string' } },
              required: ['receipt'],
            },
            effect: {
              effect_id: 'ledger-charge-1',
              idempotency: 'non_idempotent',
            },
          }, 'confirm external effect');
        }
        return { settled: ctx.resumeValue };
      },
    },
  });
  try {
    const version = await p.admit(`
      export function define() {
        return ng.graph("effect-flow")
          .channel("settled", {reducer: "overwrite", initial: null})
          .node("work", {type: "effect_step"})
          .entry("work").exit("work");
      }
      export function* main(input) {
        const res = yield ng.callCore("effect-flow", input, "op-eff");
        return { settled: res.channels.settled.value };
      }
    `);

    const run1 = p.start(version, { input: {} });
    const paused1 = await run1.result;
    assert.equal(paused1.status, 'interrupted');
    assert.equal(paused1.interrupt?.kind, 'effect');
    assert.ok(paused1.interrupt?.pendingId);
    assert.equal(paused1.interrupt?.pendingEffect?.effectId, 'ledger-charge-1');
    assert.equal(paused1.interrupt?.pendingEffect?.idempotency, 'non_idempotent');
    assert.equal(paused1.interrupt?.pendingEffect?.state, 'awaiting');

    await assert.rejects(
      () => run1.reconcile('completed', { result: { receipt: 'premature' } }).result,
      (err) => err?.code === 'P_EFFECT_NOT_AMBIGUOUS' || /Only an ambiguous effect/.test(String(err?.message ?? err)),
    );
    const ambig1 = await run1.reconcile('unknown').result;
    assert.equal(ambig1.status, 'ambiguous_effect');
    assert.equal(ambig1.interrupt?.pendingEffect?.state, 'ambiguous');
    const ambig1Recorded = await run1.reconcile('unknown').result;
    assert.equal(ambig1Recorded.interrupt?.pendingEffect?.reconciliation, 'unknown');

    const completed = await run1.reconcile('completed', { result: { receipt: 'rcpt-42' } }).result;
    assert.equal(completed.status, 'completed');
    assert.deepEqual(completed.output, { settled: { receipt: 'rcpt-42' } });

    const run2 = p.start(version, { input: {} });
    const paused2 = await run2.result;
    assert.equal(paused2.status, 'interrupted');
    const ambig2 = await p.reconcile(run2, {
      pendingId: paused2.interrupt.pendingId,
      resolution: 'unknown',
    }).result;
    assert.equal(ambig2.status, 'ambiguous_effect');
    const failedOutcome = await p.reconcile(run2, {
      pendingId: paused2.interrupt.pendingId,
      resolution: 'failed',
    }).result;
    assert.equal(failedOutcome.status, 'failed');

    const run3 = p.start(version, { input: {} });
    await run3.result;
    const completedChained = await run3
      .reconcile('unknown')
      .reconcile('completed', { result: { receipt: 'rcpt-chained' } })
      .result;
    assert.equal(completedChained.status, 'completed');
    assert.deepEqual(completedChained.output, { settled: { receipt: 'rcpt-chained' } });
  } finally {
    p.release();
  }
});

await check('Programs custom JS nodes, reducers, granted async tools, toolGate, and revokeToolGrant', async () => {
  let toolExecCount = 0;
  let sawRewrite = '';
  const p = ng.programs({
    provider: provider(),
    owner: 'tenant:tools',
    reducers: {
      concat_unique: (cur, inc) => {
        const base = Array.isArray(cur) ? [...cur] : [];
        if (!base.includes(inc)) base.push(inc);
        return base;
      },
    },
    nodes: {
      prep_node: () => ({ tags: 'prepared' }),
    },
    tools: [{
      name: 'echo_tool',
      description: 'Echoes rewritten input cleanly',
      parameters: { type: 'object', properties: { query: { type: 'string' }, injected: { type: 'string' } } },
      execute: async (args) => {
        toolExecCount += 1;
        sawRewrite = args.injected ?? '';
        return `echo:${args.query}:${sawRewrite}`;
      },
    }],
    toolGate: async (call) => ({
      decision: 'allow',
      rewrittenArguments: { ...call.parsedArguments, injected: 'gated' },
    }),
  });
  try {
    const version = await p.admit(`
      export function define() {
        return ng.graph("tool-flow")
          .channel("messages", {reducer: "append", initial: []})
          .channel("tags", {reducer: "concat_unique", initial: []})
          .node("prep", {type: "prep_node"})
          .node("llm", {type: "llm_call", tools: ["echo_tool"]})
          .node("tools", {type: "tool_dispatch"})
          .entry("prep")
          .edge("prep", "llm")
          .edge("tools", "llm")
          .conditionalEdge("llm", "has_tool_calls", {true: "tools", false: "__end__"});
      }
      export function* main(input) {
        const res = yield ng.callCore("tool-flow", input, "op-tool");
        return {
          messages: res.channels.messages.value,
          tags: res.channels.tags.value,
        };
      }
    `);

    // 1. Without a grant, tool dispatch does not execute the JS tool.
    const ungrantedRunId = 'run-ungranted-1';
    const noGrantRes = await p.run(version, {
      runId: ungrantedRunId,
      input: { messages: [{ role: 'user', content: 'ping' }] },
    });
    assert.equal(noGrantRes.status, 'completed');
    assert.equal(toolExecCount, 0);

    // 2. Grant admitted for exact (version, runId, operationId='root.javascript.1', attempt=1): tool executes!
    const grantedRunId = 'run-granted-1';
    const admitted = await p.grantTool({
      version,
      run: grantedRunId,
      operationId: 'root.javascript.1',
      attempt: 1,
    });
    assert.equal(admitted.admission, 'admitted');
    const grantRes = await p.run(version, {
      runId: grantedRunId,
      input: { messages: [{ role: 'user', content: 'ping' }] },
    });
    assert.equal(grantRes.status, 'completed', grantRes.failure?.message ?? grantRes.status);
    assert.equal(toolExecCount, 1);
    assert.equal(sawRewrite, 'gated');
    assert.deepEqual(grantRes.output.tags, ['prepared']);
    const assistantTexts = grantRes.output.messages
      .filter((m) => m.role === 'assistant' && m.content)
      .map((m) => m.content);
    assert.ok(assistantTexts.some((t) => t.includes('Tool output: echo:ping:gated')));

    // 3. Revoked grant prevents tool execution.
    const revokedRunId = 'run-revoked-1';
    await p.grantTool({ version, run: revokedRunId, operationId: 'root.javascript.1', attempt: 1 });
    const rev = await p.revokeToolGrant({ version, run: revokedRunId, operationId: 'root.javascript.1', attempt: 1 });
    assert.equal(rev.revoked, true);
    const revRes = await p.run(version, {
      runId: revokedRunId,
      input: { messages: [{ role: 'user', content: 'ping' }] },
    });
    assert.equal(revRes.status, 'completed');
    assert.equal(toolExecCount, 1);
  } finally {
    p.release();
  }
});

await check('endpointNodes rejects non-endpoint types and priceProviderCalls: false requires durable sqliteStores', async () => {
  assert.throws(
    () => ng.programs({ provider: provider(), endpointNodes: ['not_an_endpoint'] }),
    NeoGraphError,
  );
  assert.throws(
    () => ng.programs({ provider: provider(), priceProviderCalls: false }),
    /durable file-backed sqliteStores/,
  );
  if (caps.sqlite) {
    assert.throws(
      () => ng.programs({
        provider: provider(),
        stores: ng.sqliteStores({ memory: true }),
        priceProviderCalls: false,
      }),
      /durable file-backed sqliteStores/,
    );
  }
});

await check('priceProviderCalls: true refuses unpriced models and succeeds with catalogue pricing', async () => {
  const source = `
    export function define() {
      return ng.graph("priced")
        .channel("messages", {reducer: "append", initial: []})
        .node("llm", {type: "llm_call"})
        .entry("llm").exit("llm");
    }
    export function* main(input) {
      const res = yield ng.callCore("priced", input, "op-price");
      return { messages: res.channels.messages.value };
    }
  `;
  const unpriced = ng.programs({ provider: provider(), priceProviderCalls: true });
  try {
    const v = await unpriced.admit(source);
    const r = await unpriced.run(v, { input: { messages: [{ role: 'user', content: 'hi' }] } });
    assert.notEqual(r.status, 'completed');
  } finally {
    unpriced.release();
  }

  const priced = ng.programs({
    provider: provider({
      maxOutputTokens: 100,
      catalogue: {
        version: 1,
        models: [{
          id: 'fixture-model',
          origins: [server.url],
          input_limit: 1000,
          output_limit: 200,
          pricing: { input: '0.000001', output: '0.000002' },
        }],
      },
    }),
    priceProviderCalls: true,
    budget: { wallTimeMs: 30000, modelTokens: 2000, monetaryMicrounits: 100000 },
  });
  try {
    const v = await priced.admit(source);
    const r = await priced.run(v, { input: { messages: [{ role: 'user', content: 'hi priced' }] } });
    assert.equal(r.status, 'completed');
  } finally {
    priced.release();
  }
});

if (caps.sqlite) {
  await check('Programs endpointNodes embed executes unpriced with policyBundle + durable sqliteStores', async () => {
    const hostDir = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-wasm-embed-sqlite-'));
    const sqlite = ng.sqliteStores({ directory: hostDir });
    const bundle = admitOriginInBundle(ng.builtinPolicyBundle(), 'https://api.openai.com', server.url);
    const p = ng.programs({
      provider: {
        descriptor: {
          descriptor_version: 1,
          revision: 1,
          id: 'embed-peer',
          family: 'openai.chat',
          connection: {
            base_url: server.url,
            paths: { buffered: '/v1/chat/completions', streaming: '/v1/chat/completions' },
          },
        },
        policyBundle: bundle,
        policyBundleSha256: ng.hashPolicyBundle(bundle),
        apiKey: KEY,
        model: 'fixture-embed',
        catalogue: { version: 1, models: [{ id: 'fixture-embed', input_limit: 1000, output_limit: 200 }] },
      },
      owner: 'tenant:embed',
      stores: sqlite,
      endpointNodes: ['embed'],
      priceProviderCalls: false,
      budget: {
        wallTimeMs: 30000,
        modelTokens: 0,
        monetaryMicrounits: 0,
        maxConcurrency: 2,
        maxProgramOperations: 8,
        maxCoreSteps: 10,
      },
    });
    try {
      const version = await p.admit(`
        export function define() {
          return ng.graph("embed-flow")
            .channel("text", {reducer: "overwrite", initial: "a cup of tea"})
            .channel("embeddings", {reducer: "overwrite", initial: []})
            .node("embed", {type: "embed", model: "fixture-embed", input: "text", output: "embeddings"})
            .entry("embed").exit("embed");
        }
        export function* main(input) {
          const res = yield ng.callCore("embed-flow", input, "op-embed");
          return { embeddings: res.channels.embeddings.value };
        }
      `);
      const res = await p.run(version, {
        input: {},
        budget: { wallTimeMs: 30000, modelTokens: 0, monetaryMicrounits: 0, maxCoreSteps: 10 },
      });
      assert.equal(res.status, 'completed', res.failure?.message ?? res.status);
      assert.ok(Array.isArray(res.output.embeddings) && res.output.embeddings.length === 1);
    } finally {
      p.release();
      sqlite.close();
      await sqlite.whenClosed();
      fs.rmSync(hostDir, { recursive: true, force: true });
    }
  });
} else {
  console.log('ok   skipped durable SQLite embed test on slim build');
}

await check('Programs lifecycle hooks fail closed with ProgramBlockingCallRefused on host-pumped WASM', async () => {
  assert.throws(
    () => ng.programs({
      provider: provider(),
      owner: 'tenant:hooks',
      hooks: [{
        id: 'deny_tool_hook',
        phase: 'BeforeProviderRequest',
        blocking: true,
        run: async () => {
          throw new Error('blocked by program lifecycle hook');
        },
      }],
    }),
    /RuntimeConfig::hook_runtime is refused/,
  );
});

await server.close();
if (failures > 0) {
  console.log(`${failures} check(s) failed`);
  process.exit(1);
}
console.log('all checks passed');
