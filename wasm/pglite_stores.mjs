// Optional PostgreSQL / PGlite host stores adapter for the NeoGraph WebAssembly module.
//
// Zero bundled dependencies: callers pass an initialized PGlite instance (from `@electric-sql/pglite`, in memory,
// Node `dataDir`, or browser `idb://`) or any PostgreSQL-compatible `{ query(sql, params), exec(sql) }` client.
// Every mutating operation serializes through one connection queue and executes inside `BEGIN ... COMMIT` / `ROLLBACK`
// using PostgreSQL SQL tables matching NeoGraph's native PostgreSQL schemas, while reusing C++ transition/catalog
// validators compiled into the NeoGraph WASM module via `_ng_store_plan_call`.
import { makeFenceRefusedError, normalizeFence } from './stores.mjs';

const KINDS = new Set([
  'invalid_argument',
  'out_of_range',
  'domain_error',
  'length_error',
  'logic_error',
  'runtime_error',
]);

function typedError(kind, message) {
  const err = new Error(message);
  if (KINDS.has(kind)) err.kind = kind;
  return err;
}

function invalidArgument(message) {
  return typedError('invalid_argument', message);
}

function isThenable(value) {
  return value !== null && (typeof value === 'object' || typeof value === 'function') && typeof value.then === 'function';
}

function withCString(module, text, use) {
  const size = module.lengthBytesUTF8(text) + 1;
  const ptr = module._ng_store_alloc(size);
  module.stringToUTF8(text, ptr, size);
  try {
    return use(ptr);
  } finally {
    module._ng_store_free(ptr);
  }
}

function encodePlanJson(value) {
  return JSON.stringify(value, (_k, v) => (typeof v === 'bigint' ? v.toString() : v));
}

function planCall(module, op, payload) {
  const payloadText = encodePlanJson(payload ?? {});
  return withCString(module, op, (opPtr) =>
    withCString(module, payloadText, (payloadPtr) => {
      const status = module._ng_store_plan_call(opPtr, payloadPtr);
      const replyText = module.UTF8ToString(module._ng_store_plan_reply());
      const decoded = JSON.parse(replyText);
      if (status !== 0) {
        throw typedError(decoded?.kind ?? 'runtime_error', decoded?.message ?? 'NeoGraph plan call failed');
      }
      return decoded;
    }),
  );
}

function decodeJsonColumn(value) {
  if (typeof value === 'string') return JSON.parse(value);
  return value;
}

const MAX_INT64 = 9223372036854775807n;
const MIN_SAFE_BIG = BigInt(Number.MIN_SAFE_INTEGER);
const MAX_SAFE_BIG = BigInt(Number.MAX_SAFE_INTEGER);

function parseIntColumn(value, field) {
  if (typeof value === 'number') {
    if (!Number.isSafeInteger(value)) {
      throw new Error(`Invalid or unsafe integer column '${field}': ${value}`);
    }
    return value;
  }
  if (typeof value === 'bigint') {
    if (value < MIN_SAFE_BIG || value > MAX_SAFE_BIG) {
      throw new Error(`Integer column '${field}' exceeds JS safe integer range: ${value}`);
    }
    return Number(value);
  }
  if (typeof value === 'string' && /^-?[0-9]+$/.test(value)) {
    const parsed = BigInt(value);
    if (parsed < MIN_SAFE_BIG || parsed > MAX_SAFE_BIG) {
      throw new Error(`Integer column '${field}' exceeds JS safe integer range: ${value}`);
    }
    return Number(parsed);
  }
  throw new Error(`Invalid integer column '${field}': ${value}`);
}

function parseGeneration(value) {
  if (typeof value === 'bigint') return value;
  if (typeof value === 'number') {
    if (!Number.isSafeInteger(value)) {
      throw invalidArgument('Program generation must be an integer');
    }
    return BigInt(value);
  }
  if (typeof value === 'string' && /^-?[0-9]+$/.test(value)) {
    return BigInt(value);
  }
  throw invalidArgument('Program generation must be an integer');
}

function parseBoundedBigInt(value, minValue, maxValue, label) {
  if (typeof value === 'bigint') {
    if (value < minValue || value > maxValue) {
      throw invalidArgument(`${label} must be between ${minValue} and ${maxValue}`);
    }
    return value;
  }
  if (typeof value === 'number') {
    if (!Number.isSafeInteger(value) || BigInt(value) < minValue || BigInt(value) > maxValue) {
      throw invalidArgument(`${label} must be an integer between ${minValue} and ${maxValue}`);
    }
    return BigInt(value);
  }
  if (typeof value === 'string' && /^[0-9]+$/.test(value)) {
    const parsed = BigInt(value);
    if (parsed >= minValue && parsed <= maxValue) return parsed;
    throw invalidArgument(`${label} must be between ${minValue} and ${maxValue}`);
  }
  throw invalidArgument(`${label} must be an integer between ${minValue} and ${maxValue}`);
}

function parseAttempt(value, field = 'attempt') {
  return parseBoundedBigInt(value, 1n, MAX_INT64, `Core Tool grant ${field}`);
}

function parseGrantRecord(record) {
  if (!record || typeof record !== 'object') {
    throw invalidArgument('Core Tool grant record must be an object');
  }
  const ownerScope = record.owner_scope;
  const versionId = record.program_version_id;
  const runId = record.run_id;
  const operationId = record.operation_id;
  const binding = record.binding_fingerprint;
  const grantId = record.grant_id;
  if (
    typeof ownerScope !== 'string' || !ownerScope ||
    typeof versionId !== 'string' || !versionId ||
    typeof runId !== 'string' || !runId ||
    typeof operationId !== 'string' || !operationId ||
    typeof binding !== 'string' || !binding ||
    typeof grantId !== 'string' || !grantId
  ) {
    throw invalidArgument('Core Tool grant identity must be complete');
  }
  const attempt = parseAttempt(record.attempt);
  return {
    ownerScope,
    versionId,
    runId,
    operationId,
    attemptStr: attempt.toString(),
    binding,
    grantId,
  };
}

function parseGrantContext(context) {
  if (!context || typeof context !== 'object') {
    throw invalidArgument('Core Tool grant context must be an object');
  }
  const ownerScope = String(context.owner_scope ?? '');
  const versionId = String(context.program_version_id ?? '');
  const runId = String(context.run_id ?? '');
  const operationId = String(context.operation_id ?? '');
  const binding = String(context.binding_fingerprint ?? '');
  const attempt = parseBoundedBigInt(context.attempt, 0n, MAX_INT64, 'Core Tool grant attempt');
  return { ownerScope, versionId, runId, operationId, attemptStr: attempt.toString(), binding };
}

function parseFenceTuple(fence) {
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
    return null;
  }
  if (runId.length === 0 || !hasFenceValue) {
    throw invalidArgument('CheckpointWriteFence must either be empty or specify both run_id and positive fence');
  }
  const wf = normalizeFence(rawFence);
  return { ownerScope, runId, fence: wf, fenceStr: wf.toString() };
}

const SCHEMA_DDL = `
CREATE SEQUENCE IF NOT EXISTS neograph_checkpoints_save_seq;

CREATE TABLE IF NOT EXISTS neograph_checkpoints (
    thread_id           TEXT    NOT NULL,
    checkpoint_id       TEXT    NOT NULL,
    parent_id           TEXT    NOT NULL DEFAULT '',
    current_node        TEXT    NOT NULL DEFAULT '',
    next_nodes          JSONB   NOT NULL DEFAULT '[]'::jsonb,
    interrupt_phase     TEXT    NOT NULL DEFAULT 'completed',
    barrier_state       JSONB   NOT NULL DEFAULT '{}'::jsonb,
    channel_versions    JSONB   NOT NULL DEFAULT '{}'::jsonb,
    global_version      BIGINT  NOT NULL DEFAULT 0,
    metadata            JSONB   NOT NULL DEFAULT '{}'::jsonb,
    metadata_text       TEXT,
    channel_values_text TEXT    NOT NULL,
    step                BIGINT  NOT NULL DEFAULT 0,
    timestamp_ms        BIGINT  NOT NULL DEFAULT 0,
    schema_version      INT     NOT NULL DEFAULT 2,
    save_seq            BIGINT  NOT NULL DEFAULT nextval('neograph_checkpoints_save_seq'),
    PRIMARY KEY (thread_id, checkpoint_id)
);

CREATE INDEX IF NOT EXISTS neograph_checkpoints_save_order
    ON neograph_checkpoints (thread_id, save_seq DESC NULLS LAST, timestamp_ms DESC, step DESC);

CREATE INDEX IF NOT EXISTS neograph_checkpoints_by_id
    ON neograph_checkpoints (checkpoint_id);

CREATE TABLE IF NOT EXISTS neograph_checkpoint_writes (
    thread_id            TEXT   NOT NULL,
    parent_checkpoint_id TEXT   NOT NULL,
    seq                  INT    NOT NULL,
    task_id              TEXT   NOT NULL,
    task_path            TEXT   NOT NULL DEFAULT '',
    node_name            TEXT   NOT NULL DEFAULT '',
    writes_json          JSONB  NOT NULL DEFAULT '[]'::jsonb,
    command_json         JSONB  NOT NULL DEFAULT 'null'::jsonb,
    sends_json           JSONB  NOT NULL DEFAULT '[]'::jsonb,
    step                 BIGINT NOT NULL DEFAULT 0,
    timestamp_ms         BIGINT NOT NULL DEFAULT 0,
    PRIMARY KEY (thread_id, parent_checkpoint_id, task_id, seq)
);

CREATE TABLE IF NOT EXISTS checkpoint_run_fences (
    owner_scope TEXT           NOT NULL,
    run_id      TEXT           NOT NULL,
    fence       NUMERIC(20, 0) NOT NULL CHECK (fence > 0 AND fence <= 18446744073709551615),
    PRIMARY KEY (owner_scope, run_id)
);

CREATE TABLE IF NOT EXISTS neograph_program_bundles (
    id              TEXT PRIMARY KEY NOT NULL,
    canonical_bytes TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS neograph_program_versions (
    id              TEXT PRIMARY KEY NOT NULL,
    bundle_id       TEXT NOT NULL,
    owner_scope     TEXT NOT NULL,
    canonical_bytes TEXT NOT NULL
);

CREATE INDEX IF NOT EXISTS neograph_program_versions_owner_idx
    ON neograph_program_versions(owner_scope);

CREATE TABLE IF NOT EXISTS neograph_program_activations (
    owner_scope          TEXT PRIMARY KEY NOT NULL,
    generation           BIGINT NOT NULL,
    active_version_id    TEXT NOT NULL,
    policy_snapshot_hash TEXT NOT NULL,
    canonical_bytes      TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS neograph_program_core_tool_grants (
    owner_scope         TEXT    NOT NULL,
    program_version_id  TEXT    NOT NULL,
    run_id              TEXT    NOT NULL,
    operation_id        TEXT    NOT NULL,
    attempt             BIGINT  NOT NULL,
    binding_fingerprint TEXT    NOT NULL,
    grant_id            TEXT    NOT NULL,
    revoked             BOOLEAN NOT NULL DEFAULT FALSE,
    PRIMARY KEY (owner_scope, program_version_id, run_id, operation_id, attempt),
    CHECK (attempt > 0),
    CHECK (grant_id <> '')
);

CREATE INDEX IF NOT EXISTS neograph_program_core_tool_grants_by_grant
    ON neograph_program_core_tool_grants (owner_scope, grant_id);

CREATE TABLE IF NOT EXISTS neograph_task_graph_fragments (
    fragment_id            TEXT    PRIMARY KEY NOT NULL,
    owner_scope            TEXT    NOT NULL,
    parent_run_id          TEXT    NOT NULL,
    expansion_operation_id TEXT    NOT NULL,
    proposal_hash          TEXT    NOT NULL,
    revision               BIGINT  NOT NULL,
    published              BOOLEAN NOT NULL DEFAULT TRUE,
    canonical_bytes        TEXT    NOT NULL
);

CREATE INDEX IF NOT EXISTS neograph_task_graph_fragments_lineage_idx
    ON neograph_task_graph_fragments (owner_scope, parent_run_id, expansion_operation_id);

CREATE TABLE IF NOT EXISTS neograph_program_modules (
    content_identity TEXT PRIMARY KEY NOT NULL,
    owner_scope      TEXT NOT NULL,
    lifecycle        TEXT NOT NULL,
    canonical_bytes  TEXT NOT NULL
);

CREATE INDEX IF NOT EXISTS neograph_program_modules_owner_idx
    ON neograph_program_modules (owner_scope, content_identity);

CREATE TABLE IF NOT EXISTS neograph_program_transition_run_heads_v2 (
    owner_scope            TEXT NOT NULL,
    run_id                 TEXT NOT NULL,
    run_record_bytes       TEXT NOT NULL,
    journal_record_bytes   TEXT NOT NULL,
    migration_plan_bytes   TEXT,
    last_publication_bytes TEXT NOT NULL,
    PRIMARY KEY (owner_scope, run_id)
);

CREATE TABLE IF NOT EXISTS neograph_program_transition_event_log_v2 (
    owner_scope     TEXT   NOT NULL,
    run_id          TEXT   NOT NULL,
    sequence        BIGINT NOT NULL,
    canonical_bytes TEXT   NOT NULL,
    PRIMARY KEY (owner_scope, run_id, sequence),
    FOREIGN KEY (owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE
);

CREATE TABLE IF NOT EXISTS neograph_program_transition_effect_log_v2 (
    owner_scope     TEXT   NOT NULL,
    run_id          TEXT   NOT NULL,
    sequence        BIGINT NOT NULL,
    effect_id       TEXT   NOT NULL,
    canonical_bytes TEXT   NOT NULL,
    PRIMARY KEY (owner_scope, run_id, sequence),
    UNIQUE (owner_scope, run_id, effect_id),
    FOREIGN KEY (owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE
);

CREATE TABLE IF NOT EXISTS neograph_program_transition_javascript_command_log_v2 (
    owner_scope     TEXT   NOT NULL,
    run_id          TEXT   NOT NULL,
    sequence        BIGINT NOT NULL,
    coordinate_id   TEXT   NOT NULL,
    canonical_bytes TEXT   NOT NULL,
    PRIMARY KEY (owner_scope, run_id, sequence),
    FOREIGN KEY (owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE
);

CREATE TABLE IF NOT EXISTS neograph_program_transition_context_log_v1 (
    owner_scope     TEXT   NOT NULL,
    run_id          TEXT   NOT NULL,
    sequence        BIGINT NOT NULL,
    canonical_bytes TEXT   NOT NULL,
    PRIMARY KEY (owner_scope, run_id, sequence),
    FOREIGN KEY (owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE
);

CREATE TABLE IF NOT EXISTS neograph_program_transition_synthesis_log_v1 (
    sequence        BIGSERIAL PRIMARY KEY,
    owner_scope     TEXT NOT NULL,
    run_id          TEXT NOT NULL,
    proposal_id     TEXT NOT NULL,
    head_id         TEXT NOT NULL,
    canonical_bytes TEXT NOT NULL,
    UNIQUE (owner_scope, run_id, head_id),
    FOREIGN KEY (owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS neograph_program_transition_synthesis_run_v1
    ON neograph_program_transition_synthesis_log_v1 (owner_scope, run_id, sequence);

CREATE TABLE IF NOT EXISTS neograph_program_transition_hook_outbox_log_v1 (
    sequence        BIGSERIAL PRIMARY KEY,
    owner_scope     TEXT NOT NULL,
    run_id          TEXT NOT NULL,
    invocation_id   TEXT NOT NULL,
    head_id         TEXT NOT NULL,
    canonical_bytes TEXT NOT NULL,
    FOREIGN KEY (owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS neograph_program_transition_hook_outbox_run_v1
    ON neograph_program_transition_hook_outbox_log_v1 (owner_scope, run_id, sequence);

CREATE TABLE IF NOT EXISTS neograph_program_run_lineage_heads_v1 (
    owner_scope TEXT NOT NULL,
    lineage_id  TEXT NOT NULL,
    head_bytes  TEXT NOT NULL,
    PRIMARY KEY (owner_scope, lineage_id)
);

CREATE TABLE IF NOT EXISTS neograph_program_run_generations_v1 (
    owner_scope     TEXT   NOT NULL,
    lineage_id      TEXT   NOT NULL,
    generation      BIGINT NOT NULL,
    generation_id   TEXT   NOT NULL,
    canonical_bytes TEXT   NOT NULL,
    PRIMARY KEY (owner_scope, lineage_id, generation),
    UNIQUE (owner_scope, lineage_id, generation_id),
    FOREIGN KEY (owner_scope, lineage_id)
        REFERENCES neograph_program_run_lineage_heads_v1(owner_scope, lineage_id)
        ON DELETE CASCADE
);

CREATE TABLE IF NOT EXISTS neograph_program_run_generation_publications_v1 (
    owner_scope     TEXT   NOT NULL,
    lineage_id      TEXT   NOT NULL,
    generation      BIGINT NOT NULL,
    generation_id   TEXT   NOT NULL,
    canonical_bytes TEXT   NOT NULL,
    PRIMARY KEY (owner_scope, lineage_id, generation),
    FOREIGN KEY (owner_scope, lineage_id, generation)
        REFERENCES neograph_program_run_generations_v1(owner_scope, lineage_id, generation)
        ON DELETE CASCADE
);

CREATE TABLE IF NOT EXISTS neograph_program_run_lineage_history_v1 (
    owner_scope     TEXT NOT NULL,
    lineage_id      TEXT NOT NULL,
    head_id         TEXT NOT NULL,
    canonical_bytes TEXT NOT NULL,
    PRIMARY KEY (owner_scope, lineage_id, head_id),
    FOREIGN KEY (owner_scope, lineage_id)
        REFERENCES neograph_program_run_lineage_heads_v1(owner_scope, lineage_id)
        ON DELETE CASCADE
);

CREATE TABLE IF NOT EXISTS neograph_program_run_lineage_runs_v1 (
    owner_scope TEXT NOT NULL,
    run_id      TEXT NOT NULL,
    lineage_id  TEXT NOT NULL,
    PRIMARY KEY (owner_scope, run_id),
    FOREIGN KEY (owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE,
    FOREIGN KEY (owner_scope, lineage_id)
        REFERENCES neograph_program_run_lineage_heads_v1(owner_scope, lineage_id)
        ON DELETE CASCADE
);

CREATE TABLE IF NOT EXISTS neograph_program_graph_migration_capsules_v1 (
    owner_scope            TEXT NOT NULL,
    source_run_id          TEXT NOT NULL,
    source_lineage_head_id TEXT NOT NULL,
    capsule_id             TEXT NOT NULL,
    capsule_bytes          TEXT NOT NULL,
    PRIMARY KEY (owner_scope, source_run_id, source_lineage_head_id),
    FOREIGN KEY (owner_scope, source_run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE
);

CREATE TABLE IF NOT EXISTS neograph_program_execution_leases_v1 (
    owner_scope TEXT NOT NULL,
    run_id      TEXT NOT NULL,
    lease_id    TEXT NOT NULL,
    lease_bytes TEXT NOT NULL,
    PRIMARY KEY (owner_scope, run_id),
    FOREIGN KEY (owner_scope, run_id)
        REFERENCES neograph_program_transition_run_heads_v2(owner_scope, run_id)
        ON DELETE CASCADE
);

CREATE TABLE IF NOT EXISTS neograph_program_child_relation_heads_v1 (
    owner_scope   TEXT NOT NULL,
    parent_run_id TEXT NOT NULL,
    head_bytes    TEXT NOT NULL,
    PRIMARY KEY (owner_scope, parent_run_id)
);

CREATE TABLE IF NOT EXISTS neograph_program_child_relations_v1 (
    owner_scope   TEXT    NOT NULL,
    parent_run_id TEXT    NOT NULL,
    child_run_id  TEXT    NOT NULL,
    ordinal       BIGINT  NOT NULL,
    open          BOOLEAN NOT NULL,
    row_bytes     TEXT    NOT NULL,
    PRIMARY KEY (owner_scope, parent_run_id, child_run_id),
    UNIQUE (owner_scope, parent_run_id, ordinal),
    FOREIGN KEY (owner_scope, parent_run_id)
        REFERENCES neograph_program_child_relation_heads_v1(owner_scope, parent_run_id)
        ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS neograph_program_child_relations_open_v1
    ON neograph_program_child_relations_v1 (owner_scope, parent_run_id, open, ordinal);
`;

/**
 * Opens PostgreSQL-backed stores over an initialized PGlite (or compatible `{ query, exec }` client) for
 * `neograph.programs({ stores })` (`checkpoints`, `transitions`, `programs`, `grants`, `fragments`, `modules`).
 */
export async function createPgliteStores(module, db, _options = {}) {
  if (!module || typeof module._ng_store_plan_call !== 'function' || typeof module._ng_store_plan_reply !== 'function') {
    throw invalidArgument('this module was built without Program host store support');
  }
  if (!db || typeof db.query !== 'function' || typeof db.exec !== 'function') {
    throw invalidArgument('pgliteStores requires an initialized PGlite instance with query() and exec()');
  }
  if (isThenable(db.waitReady)) {
    await db.waitReady;
  }

  let closed = false;
  let queueTail = Promise.resolve();
  let schemaInitialized = false;

  const ensureNotClosed = () => {
    if (closed) {
      throw invalidArgument('pgliteStores have been closed');
    }
  };

  const enqueue = (fn) => {
    if (closed) {
      return Promise.reject(invalidArgument('pgliteStores have been closed'));
    }
    const run = queueTail.then(() => fn());
    queueTail = run.catch(() => {});
    return run;
  };

  const withTransaction = async (fn) => {
    await db.exec('BEGIN');
    try {
      const result = await fn();
      await db.exec('COMMIT');
      return result;
    } catch (error) {
      try {
        await db.exec('ROLLBACK');
      } catch {
        // Preserve original error.
      }
      throw error;
    }
  };

  const initSchema = () =>
    enqueue(async () => {
      if (schemaInitialized) return;
      await withTransaction(async () => {
        await db.exec(SCHEMA_DDL);
      });
      schemaInitialized = true;
    });

  await initSchema();

  // ---- CheckpointStore (Core checkpoints, pending writes, NUMERIC(20, 0) write fences) -----------------------------

  const checkAndUpsertFence = async (fenceObj) => {
    const parsed = parseFenceTuple(fenceObj);
    if (!parsed) return 0n;
    const { rows } = await db.query(
      `SELECT fence::text AS fence FROM checkpoint_run_fences WHERE owner_scope = $1::text AND run_id = $2::text`,
      [parsed.ownerScope, parsed.runId],
    );
    if (rows.length === 0) {
      const created = await db.query(
        `INSERT INTO checkpoint_run_fences (owner_scope, run_id, fence)
         VALUES ($1::text, $2::text, $3::numeric)
         ON CONFLICT (owner_scope, run_id) DO UPDATE
           SET fence = GREATEST(checkpoint_run_fences.fence, EXCLUDED.fence)
         RETURNING fence::text AS fence`,
        [parsed.ownerScope, parsed.runId, parsed.fenceStr],
      );
      const stored = BigInt(String(created.rows[0].fence));
      if (stored > parsed.fence) {
        throw makeFenceRefusedError(parsed.ownerScope, parsed.runId, parsed.fence, stored);
      }
      return stored;
    }
    const stored = BigInt(String(rows[0].fence));
    if (stored > parsed.fence) {
      throw makeFenceRefusedError(parsed.ownerScope, parsed.runId, parsed.fence, stored);
    }
    if (parsed.fence > stored) {
      const advanced = await db.query(
        `UPDATE checkpoint_run_fences SET fence = $3::numeric
         WHERE owner_scope = $1::text AND run_id = $2::text AND fence < $3::numeric
         RETURNING fence::text AS fence`,
        [parsed.ownerScope, parsed.runId, parsed.fenceStr],
      );
      if (advanced.rows.length !== 1) {
        throw new Error('PGliteCheckpointStore: failed to advance checkpoint fence');
      }
      return BigInt(String(advanced.rows[0].fence));
    }
    return stored;
  };

  const checkpointRowToWire = (row) => ({
    id: String(row.checkpoint_id),
    thread_id: String(row.thread_id),
    channel_values: JSON.parse(String(row.channel_values_text)),
    channel_versions: decodeJsonColumn(row.channel_versions),
    parent_id: String(row.parent_id ?? ''),
    current_node: String(row.current_node ?? ''),
    next_nodes: decodeJsonColumn(row.next_nodes),
    interrupt_phase: String(row.interrupt_phase ?? 'completed'),
    barrier_state: decodeJsonColumn(row.barrier_state),
    metadata:
      row.metadata_text !== null && row.metadata_text !== undefined
        ? JSON.parse(String(row.metadata_text))
        : decodeJsonColumn(row.metadata),
    step: parseIntColumn(row.step, 'step'),
    timestamp: parseIntColumn(row.timestamp_ms, 'timestamp_ms'),
    schema_version: parseIntColumn(row.schema_version, 'schema_version'),
  });

  const CHECKPOINT_SELECT_COLS = `
    thread_id, checkpoint_id, parent_id, current_node, next_nodes, interrupt_phase,
    barrier_state, channel_versions, metadata, metadata_text, channel_values_text,
    step::text AS step, timestamp_ms::text AS timestamp_ms, schema_version
  `;

  const extractGlobalVersion = (channelValues) => {
    const raw = channelValues?.global_version;
    if (typeof raw === 'number' && Number.isSafeInteger(raw) && raw >= 0) return String(raw);
    if (typeof raw === 'bigint' && raw >= 0n) return raw.toString();
    return '0';
  };

  const checkpoints = {
    raiseFence(ownerScope, runId, minFence) {
      if (typeof ownerScope !== 'string' || typeof runId !== 'string' || runId.length === 0) {
        return Promise.reject(invalidArgument('CheckpointStore.raiseFence requires a non-empty runId'));
      }
      let target;
      try {
        target = normalizeFence(minFence);
      } catch (err) {
        return Promise.reject(err);
      }
      return enqueue(() =>
        withTransaction(async () => {
          const { rows } = await db.query(
            `INSERT INTO checkpoint_run_fences (owner_scope, run_id, fence)
             VALUES ($1::text, $2::text, $3::numeric)
             ON CONFLICT (owner_scope, run_id) DO UPDATE
               SET fence = GREATEST(checkpoint_run_fences.fence, EXCLUDED.fence)
             RETURNING fence::text AS fence`,
            [ownerScope, runId, target.toString()],
          );
          return BigInt(String(rows[0].fence));
        }),
      );
    },

    loadFence(ownerScope, runId) {
      if (typeof ownerScope !== 'string' || typeof runId !== 'string' || runId.length === 0) {
        return Promise.resolve(0n);
      }
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT fence::text AS fence FROM checkpoint_run_fences WHERE owner_scope = $1::text AND run_id = $2::text`,
          [ownerScope, runId],
        );
        return rows.length === 0 ? 0n : BigInt(String(rows[0].fence));
      });
    },

    save(cp, fence) {
      if (!cp || typeof cp !== 'object') {
        return Promise.reject(invalidArgument('Checkpoint must be an object'));
      }
      return enqueue(() =>
        withTransaction(async () => {
          if (fence !== undefined && fence !== null) {
            await checkAndUpsertFence(fence);
          }
          const threadId = String(cp.thread_id ?? cp.threadId ?? '');
          const id = String(cp.id ?? '');
          const parentId = String(cp.parent_id ?? '');
          const currentNode = String(cp.current_node ?? '');
          const nextNodesJson = JSON.stringify(cp.next_nodes ?? []);
          const interruptPhase = String(cp.interrupt_phase ?? 'completed');
          const barrierJson = JSON.stringify(cp.barrier_state ?? {});
          const channelValues = cp.channel_values ?? {};
          const channelValuesText = JSON.stringify(channelValues);
          const channelVersionsJson = JSON.stringify(cp.channel_versions ?? {});
          const globalVersion = extractGlobalVersion(channelValues);
          const hasMetadata = cp.metadata !== undefined;
          const metadataText = hasMetadata ? JSON.stringify(cp.metadata) : 'null';
          const metadataJson = cp.metadata && typeof cp.metadata === 'object' ? JSON.stringify(cp.metadata) : 'null';
          const stepStr = String(cp.step ?? 0);
          const tsStr = String(cp.timestamp ?? 0);
          const schemaVer = Number(cp.schema_version ?? 2);

          await db.query(
            `INSERT INTO neograph_checkpoints (
               thread_id, checkpoint_id, parent_id, current_node, next_nodes, interrupt_phase,
               barrier_state, channel_versions, global_version, metadata, metadata_text,
               channel_values_text, step, timestamp_ms, schema_version, save_seq
             ) VALUES (
               $1::text, $2::text, $3::text, $4::text, $5::jsonb, $6::text,
               $7::jsonb, $8::jsonb, $9::bigint, $10::jsonb, $11::text,
               $12::text, $13::bigint, $14::bigint, $15::int, nextval('neograph_checkpoints_save_seq')
             )
             ON CONFLICT (thread_id, checkpoint_id) DO UPDATE SET
               parent_id = EXCLUDED.parent_id,
               current_node = EXCLUDED.current_node,
               next_nodes = EXCLUDED.next_nodes,
               interrupt_phase = EXCLUDED.interrupt_phase,
               barrier_state = EXCLUDED.barrier_state,
               channel_versions = EXCLUDED.channel_versions,
               global_version = EXCLUDED.global_version,
               metadata = EXCLUDED.metadata,
               metadata_text = EXCLUDED.metadata_text,
               channel_values_text = EXCLUDED.channel_values_text,
               step = EXCLUDED.step,
               timestamp_ms = EXCLUDED.timestamp_ms,
               schema_version = EXCLUDED.schema_version,
               save_seq = EXCLUDED.save_seq`,
            [
              threadId, id, parentId, currentNode, nextNodesJson, interruptPhase,
              barrierJson, channelVersionsJson, globalVersion, metadataJson, metadataText,
              channelValuesText, stepStr, tsStr, schemaVer,
            ],
          );
        }),
      );
    },

    loadLatest(threadId) {
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT ${CHECKPOINT_SELECT_COLS} FROM neograph_checkpoints
           WHERE thread_id = $1::text
           ORDER BY save_seq DESC NULLS LAST, timestamp_ms DESC, step DESC LIMIT 1`,
          [String(threadId)],
        );
        return rows.length === 0 ? null : checkpointRowToWire(rows[0]);
      });
    },

    loadById(id) {
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT ${CHECKPOINT_SELECT_COLS} FROM neograph_checkpoints
           WHERE checkpoint_id = $1::text
           ORDER BY save_seq DESC NULLS LAST, timestamp_ms DESC, step DESC LIMIT 1`,
          [String(id)],
        );
        return rows.length === 0 ? null : checkpointRowToWire(rows[0]);
      });
    },

    list(threadId, limit = 100) {
      if (!Number.isSafeInteger(limit)) {
        throw invalidArgument('CheckpointStore.list limit must be a safe integer');
      }
      if (limit <= 0) return [];
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT ${CHECKPOINT_SELECT_COLS} FROM neograph_checkpoints
           WHERE thread_id = $1::text
           ORDER BY save_seq DESC NULLS LAST, timestamp_ms DESC, step DESC LIMIT $2::int`,
          [String(threadId), limit],
        );
        return rows.map(checkpointRowToWire);
      });
    },

    deleteThread(threadId, fence) {
      return enqueue(() =>
        withTransaction(async () => {
          if (fence !== undefined && fence !== null) {
            await checkAndUpsertFence(fence);
          }
          await db.query(`DELETE FROM neograph_checkpoint_writes WHERE thread_id = $1::text`, [String(threadId)]);
          await db.query(`DELETE FROM neograph_checkpoints WHERE thread_id = $1::text`, [String(threadId)]);
        }),
      );
    },

    putWrites(threadId, parentCheckpointId, write, fence) {
      return enqueue(() =>
        withTransaction(async () => {
          if (fence !== undefined && fence !== null) {
            await checkAndUpsertFence(fence);
          }
          const tId = String(threadId);
          const pId = String(parentCheckpointId);
          const seqRes = await db.query(
            `SELECT COALESCE(MAX(seq), -1) + 1 AS next_seq FROM neograph_checkpoint_writes
             WHERE thread_id = $1::text AND parent_checkpoint_id = $2::text`,
            [tId, pId],
          );
          const nextSeq = parseIntColumn(seqRes.rows[0].next_seq, 'next_seq');
          await db.query(
            `INSERT INTO neograph_checkpoint_writes (
               thread_id, parent_checkpoint_id, seq, task_id, task_path, node_name,
               writes_json, command_json, sends_json, step, timestamp_ms
             ) VALUES (
               $1::text, $2::text, $3::int, $4::text, $5::text, $6::text,
               $7::jsonb, $8::jsonb, $9::jsonb, $10::bigint, $11::bigint
             )`,
            [
              tId,
              pId,
              nextSeq,
              String(write.task_id ?? ''),
              String(write.task_path ?? ''),
              String(write.node_name ?? ''),
              JSON.stringify(write.writes ?? []),
              JSON.stringify(write.command === undefined ? null : write.command),
              JSON.stringify(write.sends ?? []),
              String(write.step ?? 0),
              String(write.timestamp ?? 0),
            ],
          );
        }),
      );
    },

    getWrites(threadId, parentCheckpointId) {
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT task_id, task_path, node_name, writes_json, command_json, sends_json,
                  step::text AS step, timestamp_ms::text AS timestamp_ms
           FROM neograph_checkpoint_writes
           WHERE thread_id = $1::text AND parent_checkpoint_id = $2::text
           ORDER BY seq ASC`,
          [String(threadId), String(parentCheckpointId)],
        );
        return rows.map((row) => ({
          task_id: String(row.task_id),
          task_path: String(row.task_path ?? ''),
          node_name: String(row.node_name ?? ''),
          writes: decodeJsonColumn(row.writes_json),
          command: decodeJsonColumn(row.command_json),
          sends: decodeJsonColumn(row.sends_json),
          step: parseIntColumn(row.step, 'step'),
          timestamp: parseIntColumn(row.timestamp_ms, 'timestamp_ms'),
        }));
      });
    },

    clearWrites(threadId, parentCheckpointId, fence) {
      return enqueue(() =>
        withTransaction(async () => {
          if (fence !== undefined && fence !== null) {
            await checkAndUpsertFence(fence);
          }
          await db.query(
            `DELETE FROM neograph_checkpoint_writes WHERE thread_id = $1::text AND parent_checkpoint_id = $2::text`,
            [String(threadId), String(parentCheckpointId)],
          );
        }),
      );
    },
  };
  Object.defineProperty(checkpoints, 'supportsWriteFence', { value: true, enumerable: false });

  // ---- ProgramStore (bundles, versions, activations, garbage collection) -------------------------------------------

  const loadActivationAndTarget = async (ownerScope) => {
    const actRes = await db.query(
      `SELECT generation::text AS generation, active_version_id, policy_snapshot_hash, canonical_bytes
       FROM neograph_program_activations WHERE owner_scope = $1::text`,
      [ownerScope],
    );
    if (actRes.rows.length === 0) return null;
    if (actRes.rows.length !== 1) throw new Error('PostgreSQL ProgramStore returned multiple activation rows');
    const actRow = actRes.rows[0];
    const verRes = await db.query(
      `SELECT canonical_bytes FROM neograph_program_versions WHERE id = $1::text`,
      [String(actRow.active_version_id)],
    );
    const verified = planCall(module, 'program_verify_activation', {
      owner_scope: ownerScope,
      generation: String(actRow.generation),
      active_version_id: String(actRow.active_version_id),
      policy_snapshot_hash: String(actRow.policy_snapshot_hash),
      activation_bytes: String(actRow.canonical_bytes),
      target_version_bytes: verRes.rows.length > 0 ? String(verRes.rows[0].canonical_bytes) : null,
    });
    return {
      row: actRow,
      activationBytes: verified.activation_bytes,
      versionBytes: verified.version_bytes,
    };
  };

  const programs = {
    publishAdmitted(bundleBytes, versionBytes) {
      if (closed) return Promise.reject(invalidArgument('pgliteStores have been closed'));
      let parsed;
      try {
        parsed = planCall(module, 'program_parse_admitted', { bundle: bundleBytes, version: versionBytes });
      } catch (err) {
        return Promise.reject(err);
      }
      return enqueue(() =>
        withTransaction(async () => {
          const bRes = await db.query(
            `SELECT canonical_bytes FROM neograph_program_bundles WHERE id = $1::text`,
            [parsed.bundle_id],
          );
          if (bRes.rows.length > 0 && String(bRes.rows[0].canonical_bytes) !== parsed.bundle_bytes) {
            throw invalidArgument('Conflicting immutable bundle already stored');
          }
          const vRes = await db.query(
            `SELECT canonical_bytes FROM neograph_program_versions WHERE id = $1::text`,
            [parsed.version_id],
          );
          if (vRes.rows.length > 0 && String(vRes.rows[0].canonical_bytes) !== parsed.version_bytes) {
            throw invalidArgument('Conflicting immutable version already stored');
          }
          await db.query(
            `INSERT INTO neograph_program_bundles(id, canonical_bytes) VALUES($1::text, $2::text) ON CONFLICT(id) DO NOTHING`,
            [parsed.bundle_id, parsed.bundle_bytes],
          );
          await db.query(
            `INSERT INTO neograph_program_versions(id, bundle_id, owner_scope, canonical_bytes)
             VALUES($1::text, $2::text, $3::text, $4::text) ON CONFLICT(id) DO NOTHING`,
            [parsed.version_id, parsed.version_bundle_id, parsed.owner_scope, parsed.version_bytes],
          );
        }),
      );
    },

    getBundle(arg0, arg1) {
      if (arguments.length === 1) {
        const id = String(arg0);
        return enqueue(async () => {
          const { rows } = await db.query(
            `SELECT canonical_bytes FROM neograph_program_bundles WHERE id = $1::text`,
            [id],
          );
          if (rows.length === 0) return null;
          return planCall(module, 'program_verify_bundle', { id, canonical_bytes: String(rows[0].canonical_bytes) })
            .canonical_bytes;
        });
      }
      const ownerScope = String(arg0);
      const id = String(arg1);
      if (!ownerScope) return Promise.resolve(null);
      return enqueue(async () => {
        const visible = await db.query(
          `SELECT bundle_id FROM neograph_program_versions WHERE owner_scope = $1::text AND bundle_id = $2::text LIMIT 1`,
          [ownerScope, id],
        );
        if (visible.rows.length === 0) return null;
        const { rows } = await db.query(
          `SELECT canonical_bytes FROM neograph_program_bundles WHERE id = $1::text`,
          [id],
        );
        if (rows.length === 0) return null;
        return planCall(module, 'program_verify_bundle', { id, canonical_bytes: String(rows[0].canonical_bytes) })
          .canonical_bytes;
      });
    },

    getVersion(arg0, arg1) {
      if (arguments.length === 1) {
        const id = String(arg0);
        return enqueue(async () => {
          const { rows } = await db.query(
            `SELECT id, bundle_id, owner_scope, canonical_bytes FROM neograph_program_versions WHERE id = $1::text`,
            [id],
          );
          if (rows.length === 0) return null;
          const r = rows[0];
          return planCall(module, 'program_verify_version', {
            id: String(r.id),
            bundle_id: String(r.bundle_id),
            owner_scope: String(r.owner_scope),
            canonical_bytes: String(r.canonical_bytes),
          }).canonical_bytes;
        });
      }
      const ownerScope = String(arg0);
      const id = String(arg1);
      if (!ownerScope) return Promise.resolve(null);
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT id, bundle_id, owner_scope, canonical_bytes FROM neograph_program_versions
           WHERE owner_scope = $1::text AND id = $2::text`,
          [ownerScope, id],
        );
        if (rows.length === 0) return null;
        const r = rows[0];
        return planCall(module, 'program_verify_version', {
          id: String(r.id),
          bundle_id: String(r.bundle_id),
          owner_scope: String(r.owner_scope),
          canonical_bytes: String(r.canonical_bytes),
          expected_owner_scope: ownerScope,
        }).canonical_bytes;
      });
    },

    getActivation(ownerScope) {
      const owner = String(ownerScope);
      return enqueue(async () => {
        const loaded = await loadActivationAndTarget(owner);
        return loaded ? loaded.activationBytes : null;
      });
    },

    getActiveBinding(ownerScope) {
      const owner = String(ownerScope);
      if (!owner) return Promise.resolve(null);
      return enqueue(() =>
        withTransaction(async () => {
          const loaded = await loadActivationAndTarget(owner);
          return loaded ? { activation: loaded.activationBytes, version: loaded.versionBytes } : null;
        }),
      );
    },

    compareActivate(ownerScope, expectedGeneration, versionId, policySnapshotHash) {
      const owner = String(ownerScope);
      if (!owner) return Promise.reject(invalidArgument('Program activation owner scope must not be empty'));
      return enqueue(() =>
        withTransaction(async () => {
          const vRes = await db.query(
            `SELECT canonical_bytes FROM neograph_program_versions WHERE id = $1::text`,
            [String(versionId)],
          );
          const actRes = await db.query(
            `SELECT active_version_id, canonical_bytes FROM neograph_program_activations WHERE owner_scope = $1::text`,
            [owner],
          );
          let currentTargetBytes = null;
          if (actRes.rows.length > 0) {
            const tvRes = await db.query(
              `SELECT canonical_bytes FROM neograph_program_versions WHERE id = $1::text`,
              [String(actRes.rows[0].active_version_id)],
            );
            currentTargetBytes = tvRes.rows.length > 0 ? String(tvRes.rows[0].canonical_bytes) : null;
          }
          const planned = planCall(module, 'program_plan_activate', {
            owner_scope: owner,
            expected_generation: expectedGeneration,
            version_id: String(versionId),
            policy_snapshot_hash: String(policySnapshotHash),
            version_bytes: vRes.rows.length > 0 ? String(vRes.rows[0].canonical_bytes) : null,
            current_activation_bytes: actRes.rows.length > 0 ? String(actRes.rows[0].canonical_bytes) : null,
            current_target_version_bytes: currentTargetBytes,
          });
          if (planned.outcome !== 'activate') return planned.outcome;
          const a = planned.activation;
          const upd = await db.query(
            `INSERT INTO neograph_program_activations(
               owner_scope, generation, active_version_id, policy_snapshot_hash, canonical_bytes
             ) VALUES($1::text, $2::bigint, $3::text, $4::text, $5::text)
             ON CONFLICT(owner_scope) DO UPDATE SET
               generation = EXCLUDED.generation,
               active_version_id = EXCLUDED.active_version_id,
               policy_snapshot_hash = EXCLUDED.policy_snapshot_hash,
               canonical_bytes = EXCLUDED.canonical_bytes
             WHERE neograph_program_activations.generation = $6::bigint
             RETURNING 1`,
            [a.owner_scope, a.generation, a.active_version_id, a.policy_snapshot_hash, a.canonical_bytes, a.expected_generation],
          );
          return upd.rows.length === 1 ? 'activated' : 'conflict';
        }),
      );
    },

    listVersions(ownerScope) {
      const owner = String(ownerScope);
      if (!owner) return Promise.reject(invalidArgument('Program version owner scope must not be empty'));
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT id, bundle_id, owner_scope, canonical_bytes FROM neograph_program_versions
           WHERE owner_scope = $1::text ORDER BY id ASC`,
          [owner],
        );
        return rows.map((r) =>
          planCall(module, 'program_verify_version', {
            id: String(r.id),
            bundle_id: String(r.bundle_id),
            owner_scope: String(r.owner_scope),
            canonical_bytes: String(r.canonical_bytes),
            expected_owner_scope: owner,
          }).canonical_bytes,
        );
      });
    },

    collectGarbage(ownerScope, pinnedVersionIds) {
      const owner = String(ownerScope);
      if (!owner) return Promise.reject(invalidArgument('Program retention owner scope must not be empty'));
      const pins = Array.isArray(pinnedVersionIds) ? pinnedVersionIds.map(String) : [];
      return enqueue(() =>
        withTransaction(async () => {
          for (const pinnedId of pins) {
            const pRes = await db.query(
              `SELECT id, bundle_id, owner_scope, canonical_bytes FROM neograph_program_versions WHERE id = $1::text`,
              [pinnedId],
            );
            if (pRes.rows.length === 0) {
              throw invalidArgument('Program retention pin references an unpublished version');
            }
            const r = pRes.rows[0];
            if (String(r.owner_scope) !== owner) {
              throw invalidArgument('Program retention pin crosses an owner scope boundary');
            }
            planCall(module, 'program_verify_version', {
              id: String(r.id),
              bundle_id: String(r.bundle_id),
              owner_scope: String(r.owner_scope),
              canonical_bytes: String(r.canonical_bytes),
              expected_owner_scope: owner,
            });
          }

          const keep = new Set(pins);
          const references = pins.map((version_id) => ({ version_id, reason: 'host_pin' }));
          const loaded = await loadActivationAndTarget(owner);
          if (loaded) {
            const activeVersionId = String(loaded.row.active_version_id);
            keep.add(activeVersionId);
            references.push({ version_id: activeVersionId, reason: 'active_pointer' });
          }

          const { rows } = await db.query(
            `SELECT id, bundle_id, owner_scope, canonical_bytes FROM neograph_program_versions
             WHERE owner_scope = $1::text ORDER BY id ASC`,
            [owner],
          );
          const removeIds = [];
          const bundlesToCheck = new Set();
          for (const r of rows) {
            const id = String(r.id);
            const bundleId = String(r.bundle_id);
            planCall(module, 'program_verify_version', {
              id,
              bundle_id: bundleId,
              owner_scope: String(r.owner_scope),
              canonical_bytes: String(r.canonical_bytes),
              expected_owner_scope: owner,
            });
            if (!keep.has(id)) {
              removeIds.push(id);
              bundlesToCheck.add(bundleId);
            }
          }

          let versionsRemoved = 0;
          for (const id of removeIds) {
            const delV = await db.query(
              `DELETE FROM neograph_program_versions WHERE id = $1::text RETURNING 1`,
              [id],
            );
            versionsRemoved += delV.rows.length;
          }
          let bundlesRemoved = 0;
          for (const bundleId of bundlesToCheck) {
            const delB = await db.query(
              `DELETE FROM neograph_program_bundles b WHERE b.id = $1::text AND NOT EXISTS (
                 SELECT 1 FROM neograph_program_versions v WHERE v.bundle_id = b.id
               ) RETURNING 1`,
              [bundleId],
            );
            bundlesRemoved += delB.rows.length;
          }
          references.sort((a, b) =>
            a.version_id !== b.version_id
              ? (a.version_id < b.version_id ? -1 : 1)
              : (a.reason < b.reason ? -1 : a.reason > b.reason ? 1 : 0),
          );
          return {
            versions_removed: versionsRemoved,
            bundles_removed: bundlesRemoved,
            references,
          };
        }),
      );
    },
  };

  // ---- CoreToolGrantStore ------------------------------------------------------------------------------------------

  const grants = {
    admit(record) {
      let parsed;
      try {
        parsed = parseGrantRecord(record);
      } catch (err) {
        return Promise.reject(err);
      }
      return enqueue(() =>
        withTransaction(async () => {
          const sameGrant = await db.query(
            `SELECT program_version_id, run_id, operation_id, binding_fingerprint, revoked
             FROM neograph_program_core_tool_grants
             WHERE owner_scope = $1::text AND grant_id = $2::text LIMIT 1`,
            [parsed.ownerScope, parsed.grantId],
          );
          if (sameGrant.rows.length > 0) {
            const r = sameGrant.rows[0];
            if (
              String(r.program_version_id) !== parsed.versionId ||
              String(r.run_id) !== parsed.runId ||
              String(r.operation_id) !== parsed.operationId ||
              String(r.binding_fingerprint) !== parsed.binding ||
              Boolean(r.revoked)
            ) {
              return 'conflict';
            }
          }
          const ins = await db.query(
            `INSERT INTO neograph_program_core_tool_grants(
               owner_scope, program_version_id, run_id, operation_id, attempt, binding_fingerprint, grant_id
             ) VALUES($1::text, $2::text, $3::text, $4::text, $5::bigint, $6::text, $7::text)
             ON CONFLICT DO NOTHING RETURNING 1`,
            [
              parsed.ownerScope, parsed.versionId, parsed.runId,
              parsed.operationId, parsed.attemptStr, parsed.binding, parsed.grantId,
            ],
          );
          if (ins.rows.length === 1) return 'admitted';
          const existing = await db.query(
            `SELECT binding_fingerprint, grant_id, revoked FROM neograph_program_core_tool_grants
             WHERE owner_scope = $1::text AND program_version_id = $2::text
               AND run_id = $3::text AND operation_id = $4::text AND attempt = $5::bigint`,
            [parsed.ownerScope, parsed.versionId, parsed.runId, parsed.operationId, parsed.attemptStr],
          );
          if (existing.rows.length === 1) {
            const ex = existing.rows[0];
            if (
              String(ex.binding_fingerprint) === parsed.binding &&
              String(ex.grant_id) === parsed.grantId &&
              !Boolean(ex.revoked)
            ) {
              return 'already_present';
            }
          }
          return 'conflict';
        }),
      );
    },

    load(context) {
      let ctx;
      try {
        ctx = parseGrantContext(context);
      } catch (err) {
        return Promise.reject(err);
      }
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT grant_id, attempt::text AS attempt_text FROM neograph_program_core_tool_grants
           WHERE owner_scope = $1::text AND program_version_id = $2::text AND run_id = $3::text
             AND operation_id = $4::text AND attempt = $5::bigint AND binding_fingerprint = $6::text
             AND revoked = FALSE`,
          [ctx.ownerScope, ctx.versionId, ctx.runId, ctx.operationId, ctx.attemptStr, ctx.binding],
        );
        if (rows.length === 0) return null;
        const grantId = String(rows[0].grant_id);
        if (!grantId) throw new Error('Corrupt Core Tool grant ID');
        const attemptBig = BigInt(String(rows[0].attempt_text));
        const attempt = attemptBig <= BigInt(Number.MAX_SAFE_INTEGER) ? Number(attemptBig) : attemptBig;
        return {
          owner_scope: ctx.ownerScope,
          program_version_id: ctx.versionId,
          run_id: ctx.runId,
          operation_id: ctx.operationId,
          attempt,
          binding_fingerprint: ctx.binding,
          grant_id: grantId,
        };
      });
    },

    revoke(context) {
      let ctx;
      try {
        ctx = parseGrantContext(context);
      } catch (err) {
        return Promise.reject(err);
      }
      return enqueue(() =>
        withTransaction(async () => {
          const lookup = await db.query(
            `SELECT grant_id FROM neograph_program_core_tool_grants
             WHERE owner_scope = $1::text AND program_version_id = $2::text AND run_id = $3::text
               AND operation_id = $4::text AND attempt = $5::bigint AND binding_fingerprint = $6::text
               AND revoked = FALSE`,
            [ctx.ownerScope, ctx.versionId, ctx.runId, ctx.operationId, ctx.attemptStr, ctx.binding],
          );
          if (lookup.rows.length === 0) return false;
          const grantId = String(lookup.rows[0].grant_id);
          const upd = await db.query(
            `UPDATE neograph_program_core_tool_grants SET revoked = TRUE
             WHERE owner_scope = $1::text AND grant_id = $2::text AND revoked = FALSE RETURNING 1`,
            [ctx.ownerScope, grantId],
          );
          return upd.rows.length > 0;
        }),
      );
    },
  };

  // ---- TaskGraphFragmentStore --------------------------------------------------------------------------------------

  const fragments = {
    publish(recordBytes) {
      return enqueue(() =>
        withTransaction(async () => {
          const initialPlan = planCall(module, 'fragment_plan_publish', {
            record_bytes: String(recordBytes),
            existing_bytes: null,
          });
          const exRes = await db.query(
            `SELECT canonical_bytes FROM neograph_task_graph_fragments WHERE fragment_id = $1::text`,
            [initialPlan.fragment_id],
          );
          if (exRes.rows.length > 0) {
            return planCall(module, 'fragment_plan_publish', {
              record_bytes: String(recordBytes),
              existing_bytes: String(exRes.rows[0].canonical_bytes),
            }).outcome;
          }
          await db.query(
            `INSERT INTO neograph_task_graph_fragments(
               fragment_id, owner_scope, parent_run_id, expansion_operation_id, proposal_hash,
               revision, published, canonical_bytes
             ) VALUES($1::text, $2::text, $3::text, $4::text, $5::text, $6::bigint, $7::boolean, $8::text)`,
            [
              initialPlan.fragment_id,
              initialPlan.owner_scope,
              initialPlan.parent_run_id,
              initialPlan.expansion_operation_id,
              initialPlan.proposal_hash,
              initialPlan.revision,
              initialPlan.published,
              initialPlan.canonical_bytes,
            ],
          );
          return 'published';
        }),
      );
    },

    load(fragmentId) {
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT canonical_bytes FROM neograph_task_graph_fragments WHERE fragment_id = $1::text`,
          [String(fragmentId)],
        );
        return rows.length === 0 ? null : String(rows[0].canonical_bytes);
      });
    },

    findPublishedLineage(ownerScope, parentRunId, expansionOperationId) {
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT canonical_bytes FROM neograph_task_graph_fragments
           WHERE owner_scope = $1::text AND parent_run_id = $2::text AND expansion_operation_id = $3::text
             AND published = TRUE`,
          [String(ownerScope), String(parentRunId), String(expansionOperationId)],
        );
        if (rows.length > 1) {
          throw new Error('Multiple published task graph fragments share one parent operation lineage');
        }
        return rows.length === 0 ? null : String(rows[0].canonical_bytes);
      });
    },

    findPublished(ownerScope, parentRunId, expansionOperationId, proposalHash) {
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT canonical_bytes FROM neograph_task_graph_fragments
           WHERE owner_scope = $1::text AND parent_run_id = $2::text
             AND expansion_operation_id = $3::text AND proposal_hash = $4::text
             AND published = TRUE LIMIT 1`,
          [String(ownerScope), String(parentRunId), String(expansionOperationId), String(proposalHash)],
        );
        return rows.length === 0 ? null : String(rows[0].canonical_bytes);
      });
    },

    compareUpdate(fragmentId, expectedRevision, recordBytes) {
      const id = String(fragmentId);
      return enqueue(() =>
        withTransaction(async () => {
          const exRes = await db.query(
            `SELECT canonical_bytes FROM neograph_task_graph_fragments WHERE fragment_id = $1::text`,
            [id],
          );
          const planned = planCall(module, 'fragment_plan_compare_update', {
            fragment_id: id,
            expected_revision: expectedRevision,
            record_bytes: String(recordBytes),
            existing_bytes: exRes.rows.length > 0 ? String(exRes.rows[0].canonical_bytes) : null,
          });
          if (planned.outcome !== 'published') return planned.outcome;
          const upd = await db.query(
            `UPDATE neograph_task_graph_fragments
             SET revision = $2::bigint, published = $3::boolean, canonical_bytes = $4::text
             WHERE fragment_id = $1::text AND revision = $5::bigint RETURNING 1`,
            [id, planned.revision, planned.published, planned.canonical_bytes, planned.expected_revision],
          );
          return upd.rows.length === 1 ? 'published' : 'conflict';
        }),
      );
    },
  };

  // ---- ModuleStore -------------------------------------------------------------------------------------------------

  const resolveModuleRow = (row) =>
    planCall(module, 'module_with_lifecycle', {
      canonical_bytes: String(row.canonical_bytes),
      lifecycle: String(row.lifecycle),
    }).canonical_bytes;

  const modules = {
    publish(moduleBytes) {
      const parsed = planCall(module, 'module_parse', { module_bytes: String(moduleBytes) });
      return enqueue(() =>
        withTransaction(async () => {
          const exRes = await db.query(
            `SELECT canonical_bytes FROM neograph_program_modules WHERE content_identity = $1::text`,
            [parsed.id],
          );
          if (exRes.rows.length > 0) {
            if (String(exRes.rows[0].canonical_bytes) !== parsed.canonical_bytes) {
              throw invalidArgument('Module content identity collision');
            }
            return;
          }
          await db.query(
            `INSERT INTO neograph_program_modules(content_identity, owner_scope, lifecycle, canonical_bytes)
             VALUES($1::text, $2::text, $3::text, $4::text)`,
            [parsed.id, parsed.owner_scope, parsed.lifecycle, parsed.canonical_bytes],
          );
        }),
      );
    },

    get(arg0, arg1) {
      if (arguments.length === 1) {
        const id = String(arg0);
        return enqueue(async () => {
          const { rows } = await db.query(
            `SELECT lifecycle, canonical_bytes FROM neograph_program_modules WHERE content_identity = $1::text`,
            [id],
          );
          return rows.length === 0 ? null : resolveModuleRow(rows[0]);
        });
      }
      const ownerScope = String(arg0);
      const id = String(arg1);
      if (!ownerScope) return null;
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT lifecycle, canonical_bytes FROM neograph_program_modules
           WHERE owner_scope = $1::text AND content_identity = $2::text`,
          [ownerScope, id],
        );
        return rows.length === 0 ? null : resolveModuleRow(rows[0]);
      });
    },

    setLifecycle(contentIdentity, lifecycle) {
      const id = String(contentIdentity);
      return enqueue(() =>
        withTransaction(async () => {
          const { rows } = await db.query(
            `SELECT lifecycle, canonical_bytes FROM neograph_program_modules WHERE content_identity = $1::text`,
            [id],
          );
          const updated = planCall(module, 'module_set_lifecycle', {
            current_bytes: rows.length > 0 ? String(rows[0].canonical_bytes) : null,
            current_lifecycle: rows.length > 0 ? String(rows[0].lifecycle) : null,
            next_lifecycle: lifecycle,
          });
          await db.query(
            `UPDATE neograph_program_modules SET lifecycle = $2::text
             WHERE content_identity = $1::text`,
            [id, updated.lifecycle],
          );
        }),
      );
    },
  };

  // ---- ProgramTransitionStore --------------------------------------------------------------------------------------

  const createEmptySnapshot = () => ({
    run_heads: {},
    run_lineages: {},
    leases: {},
    lineage_heads: {},
    generations: {},
    latest_commands: {},
    command_logs: {},
    effect_ids: {},
    context_logs: {},
    synthesis_logs: {},
    hook_logs: {},
    capsules: {},
    relation_heads: {},
    relation_rows: {},
  });

  const populateRunHead = async (ownerScope, runId, snapshot) => {
    const { rows } = await db.query(
      `SELECT h.run_record_bytes, h.journal_record_bytes, h.migration_plan_bytes, h.last_publication_bytes,
              l.lease_id, l.lease_bytes, r.lineage_id
       FROM neograph_program_transition_run_heads_v2 h
       LEFT JOIN neograph_program_execution_leases_v1 l
         ON l.owner_scope = h.owner_scope AND l.run_id = h.run_id
       LEFT JOIN neograph_program_run_lineage_runs_v1 r
         ON r.owner_scope = h.owner_scope AND r.run_id = h.run_id
       WHERE h.owner_scope = $1::text AND h.run_id = $2::text`,
      [ownerScope, runId],
    );
    if (rows.length === 0) {
      snapshot.run_heads[runId] = null;
      snapshot.leases[runId] = null;
      snapshot.run_lineages[runId] = null;
      return;
    }
    const r = rows[0];
    snapshot.run_heads[runId] = {
      run_record_bytes: String(r.run_record_bytes),
      journal_record_bytes: String(r.journal_record_bytes),
      migration_plan_bytes: r.migration_plan_bytes !== null && r.migration_plan_bytes !== undefined
        ? String(r.migration_plan_bytes)
        : null,
      last_publication_bytes: String(r.last_publication_bytes),
    };
    snapshot.leases[runId] = r.lease_id !== null && r.lease_id !== undefined
      ? { lease_id: String(r.lease_id), lease_bytes: String(r.lease_bytes) }
      : null;
    snapshot.run_lineages[runId] = r.lineage_id !== null && r.lineage_id !== undefined ? String(r.lineage_id) : null;
  };

  const fetchNeedIntoSnapshot = async (ownerScope, need, snapshot) => {
    const { kind, key1, key2, num } = need;
    switch (kind) {
      case 'run_head':
      case 'lease':
      case 'run_lineage':
        await populateRunHead(ownerScope, key1, snapshot);
        return;
      case 'lineage_head': {
        const { rows } = await db.query(
          `SELECT head_bytes FROM neograph_program_run_lineage_heads_v1
           WHERE owner_scope = $1::text AND lineage_id = $2::text`,
          [ownerScope, key1],
        );
        snapshot.lineage_heads[key1] = rows.length === 0 ? null : String(rows[0].head_bytes);
        return;
      }
      case 'generation': {
        if (!snapshot.generations[key1]) snapshot.generations[key1] = {};
        const { rows } = await db.query(
          `SELECT generation_id, canonical_bytes FROM neograph_program_run_generations_v1
           WHERE owner_scope = $1::text AND lineage_id = $2::text AND generation = $3::bigint`,
          [ownerScope, key1, String(num)],
        );
        snapshot.generations[key1][String(num)] = rows.length === 0
          ? null
          : { generation_id: String(rows[0].generation_id), canonical_bytes: String(rows[0].canonical_bytes) };
        return;
      }
      case 'latest_command': {
        const { rows } = await db.query(
          `SELECT sequence::text AS sequence, coordinate_id, canonical_bytes
           FROM neograph_program_transition_javascript_command_log_v2
           WHERE owner_scope = $1::text AND run_id = $2::text ORDER BY sequence DESC LIMIT 1`,
          [ownerScope, key1],
        );
        snapshot.latest_commands[key1] = rows.length === 0
          ? null
          : { sequence: String(rows[0].sequence), coordinate_id: String(rows[0].coordinate_id), canonical_bytes: String(rows[0].canonical_bytes) };
        return;
      }
      case 'command_log': {
        const { rows } = await db.query(
          `SELECT sequence::text AS sequence, coordinate_id, canonical_bytes
           FROM neograph_program_transition_javascript_command_log_v2
           WHERE owner_scope = $1::text AND run_id = $2::text ORDER BY sequence ASC`,
          [ownerScope, key1],
        );
        snapshot.command_logs[key1] = rows.map((r) => ({
          sequence: String(r.sequence),
          coordinate_id: String(r.coordinate_id),
          canonical_bytes: String(r.canonical_bytes),
        }));
        return;
      }
      case 'effect_id': {
        if (!snapshot.effect_ids[key1]) snapshot.effect_ids[key1] = {};
        const { rows } = await db.query(
          `SELECT 1 FROM neograph_program_transition_effect_log_v2
           WHERE owner_scope = $1::text AND run_id = $2::text AND effect_id = $3::text LIMIT 1`,
          [ownerScope, key1, key2],
        );
        snapshot.effect_ids[key1][key2] = rows.length > 0;
        return;
      }
      case 'context_log': {
        const { rows } = await db.query(
          `SELECT sequence::text AS sequence, canonical_bytes
           FROM neograph_program_transition_context_log_v1
           WHERE owner_scope = $1::text AND run_id = $2::text ORDER BY sequence ASC`,
          [ownerScope, key1],
        );
        snapshot.context_logs[key1] = rows.map((r) => ({
          sequence: String(r.sequence),
          canonical_bytes: String(r.canonical_bytes),
        }));
        return;
      }
      case 'synthesis_log': {
        const { rows } = await db.query(
          `SELECT proposal_id, head_id, canonical_bytes
           FROM neograph_program_transition_synthesis_log_v1
           WHERE owner_scope = $1::text AND run_id = $2::text ORDER BY sequence ASC`,
          [ownerScope, key1],
        );
        snapshot.synthesis_logs[key1] = rows.map((r) => ({
          proposal_id: String(r.proposal_id),
          head_id: String(r.head_id),
          canonical_bytes: String(r.canonical_bytes),
        }));
        return;
      }
      case 'hook_log': {
        const { rows } = await db.query(
          `SELECT invocation_id, head_id, canonical_bytes
           FROM neograph_program_transition_hook_outbox_log_v1
           WHERE owner_scope = $1::text AND run_id = $2::text ORDER BY sequence ASC`,
          [ownerScope, key1],
        );
        snapshot.hook_logs[key1] = rows.map((r) => ({
          invocation_id: String(r.invocation_id),
          head_id: String(r.head_id),
          canonical_bytes: String(r.canonical_bytes),
        }));
        return;
      }
      case 'capsule': {
        if (!snapshot.capsules[key1]) snapshot.capsules[key1] = {};
        const { rows } = await db.query(
          `SELECT capsule_id, capsule_bytes FROM neograph_program_graph_migration_capsules_v1
           WHERE owner_scope = $1::text AND source_run_id = $2::text AND source_lineage_head_id = $3::text`,
          [ownerScope, key1, key2],
        );
        snapshot.capsules[key1][key2] = rows.length === 0
          ? null
          : { capsule_id: String(rows[0].capsule_id), capsule_bytes: String(rows[0].capsule_bytes) };
        return;
      }
      case 'relation_head': {
        const { rows } = await db.query(
          `SELECT head_bytes FROM neograph_program_child_relation_heads_v1
           WHERE owner_scope = $1::text AND parent_run_id = $2::text`,
          [ownerScope, key1],
        );
        snapshot.relation_heads[key1] = rows.length === 0 ? null : String(rows[0].head_bytes);
        return;
      }
      case 'relation_row': {
        if (!snapshot.relation_rows[key1]) snapshot.relation_rows[key1] = {};
        const { rows } = await db.query(
          `SELECT row_bytes FROM neograph_program_child_relations_v1
           WHERE owner_scope = $1::text AND parent_run_id = $2::text AND child_run_id = $3::text`,
          [ownerScope, key1, key2],
        );
        snapshot.relation_rows[key1][key2] = rows.length === 0 ? null : String(rows[0].row_bytes);
        return;
      }
      default:
        throw new Error(`Unknown snapshot need kind: ${kind}`);
    }
  };

  const resolveTransitionPlan = async (ownerScope, op, payloadWithoutSnapshot, snapshot) => {
    for (let round = 0; round < 32; round += 1) {
      const answer = planCall(module, op, { ...payloadWithoutSnapshot, snapshot });
      if (answer.status !== 'need_read') return answer;
      await fetchNeedIntoSnapshot(ownerScope, answer.need, snapshot);
    }
    throw new Error(`PGlite transition planner exceeded snapshot resolution budget for ${op}`);
  };

  const writeRelationHead = async (head) => {
    await db.query(
      `INSERT INTO neograph_program_child_relation_heads_v1(owner_scope, parent_run_id, head_bytes)
       VALUES($1::text, $2::text, $3::text)
       ON CONFLICT(owner_scope, parent_run_id) DO UPDATE SET head_bytes = EXCLUDED.head_bytes`,
      [head.owner_scope, head.parent_run_id, head.head_bytes],
    );
  };

  const writeRelationRow = async (row) => {
    await db.query(
      `INSERT INTO neograph_program_child_relations_v1(
         owner_scope, parent_run_id, child_run_id, ordinal, open, row_bytes
       ) VALUES($1::text, $2::text, $3::text, $4::bigint, $5::boolean, $6::text)
       ON CONFLICT(owner_scope, parent_run_id, child_run_id) DO UPDATE SET
         open = EXCLUDED.open,
         row_bytes = EXCLUDED.row_bytes`,
      [row.owner_scope, row.parent_run_id, row.child_run_id, row.ordinal, row.open, row.row_bytes],
    );
  };

  const applyPublicationWrites = async (writes) => {
    const h = writes.head;
    if (h.update) {
      const upd = await db.query(
        `UPDATE neograph_program_transition_run_heads_v2
         SET run_record_bytes = $1::text,
             journal_record_bytes = $2::text,
             migration_plan_bytes = $3::text,
             last_publication_bytes = $4::text
         WHERE owner_scope = $5::text AND run_id = $6::text AND journal_record_bytes = $7::text
         RETURNING 1`,
        [
          h.run_record_bytes,
          h.journal_record_bytes,
          h.migration_plan_bytes,
          h.last_publication_bytes,
          h.owner_scope,
          h.run_id,
          h.expected_journal_record_bytes,
        ],
      );
      if (upd.rows.length !== 1) throw new Error('PGlite transition head update lost its CAS target');
    } else {
      await db.query(
        `INSERT INTO neograph_program_transition_run_heads_v2(
           owner_scope, run_id, run_record_bytes, journal_record_bytes, migration_plan_bytes, last_publication_bytes
         ) VALUES($1::text, $2::text, $3::text, $4::text, $5::text, $6::text)`,
        [
          h.owner_scope,
          h.run_id,
          h.run_record_bytes,
          h.journal_record_bytes,
          h.migration_plan_bytes,
          h.last_publication_bytes,
        ],
      );
    }

    for (const ev of writes.events) {
      await db.query(
        `INSERT INTO neograph_program_transition_event_log_v2(owner_scope, run_id, sequence, canonical_bytes)
         VALUES($1::text, $2::text, $3::bigint, $4::text)`,
        [h.owner_scope, h.run_id, ev.sequence, ev.canonical_bytes],
      );
    }
    for (const ef of writes.effects) {
      await db.query(
        `INSERT INTO neograph_program_transition_effect_log_v2(owner_scope, run_id, sequence, effect_id, canonical_bytes)
         VALUES($1::text, $2::text, $3::bigint, $4::text, $5::text)`,
        [h.owner_scope, h.run_id, ef.sequence, ef.effect_id, ef.canonical_bytes],
      );
    }
    for (const cmd of writes.commands) {
      await db.query(
        `INSERT INTO neograph_program_transition_javascript_command_log_v2(
           owner_scope, run_id, sequence, coordinate_id, canonical_bytes
         ) VALUES($1::text, $2::text, $3::bigint, $4::text, $5::text)`,
        [h.owner_scope, h.run_id, cmd.sequence, cmd.coordinate_id, cmd.canonical_bytes],
      );
    }
    if (writes.context) {
      await db.query(
        `INSERT INTO neograph_program_transition_context_log_v1(owner_scope, run_id, sequence, canonical_bytes)
         VALUES($1::text, $2::text, $3::bigint, $4::text)`,
        [h.owner_scope, h.run_id, writes.context.sequence, writes.context.canonical_bytes],
      );
    }
    for (const s of writes.syntheses) {
      await db.query(
        `INSERT INTO neograph_program_transition_synthesis_log_v1(owner_scope, run_id, proposal_id, head_id, canonical_bytes)
         VALUES($1::text, $2::text, $3::text, $4::text, $5::text)`,
        [h.owner_scope, h.run_id, s.proposal_id, s.head_id, s.canonical_bytes],
      );
    }
    for (const hk of writes.hooks) {
      await db.query(
        `INSERT INTO neograph_program_transition_hook_outbox_log_v1(owner_scope, run_id, invocation_id, head_id, canonical_bytes)
         VALUES($1::text, $2::text, $3::text, $4::text, $5::text)`,
        [h.owner_scope, h.run_id, hk.invocation_id, hk.head_id, hk.canonical_bytes],
      );
    }

    if (writes.lineage) {
      const lin = writes.lineage;
      if (lin.exists) {
        const updLin = await db.query(
          `UPDATE neograph_program_run_lineage_heads_v1 SET head_bytes = $1::text
           WHERE owner_scope = $2::text AND lineage_id = $3::text RETURNING 1`,
          [lin.head_bytes, lin.owner_scope, lin.lineage_id],
        );
        if (updLin.rows.length !== 1) throw new Error('PGlite lineage head update lost its CAS target');
      } else {
        await db.query(
          `INSERT INTO neograph_program_run_lineage_heads_v1(owner_scope, lineage_id, head_bytes)
           VALUES($1::text, $2::text, $3::text)`,
          [lin.owner_scope, lin.lineage_id, lin.head_bytes],
        );
      }
      await db.query(
        `INSERT INTO neograph_program_run_lineage_history_v1(owner_scope, lineage_id, head_id, canonical_bytes)
         VALUES($1::text, $2::text, $3::text, $4::text)`,
        [lin.owner_scope, lin.lineage_id, lin.head_id, lin.head_bytes],
      );
      if (lin.generation) {
        const g = lin.generation;
        await db.query(
          `INSERT INTO neograph_program_run_generations_v1(owner_scope, lineage_id, generation, generation_id, canonical_bytes)
           VALUES($1::text, $2::text, $3::bigint, $4::text, $5::text)`,
          [lin.owner_scope, lin.lineage_id, g.generation, g.generation_id, g.canonical_bytes],
        );
        await db.query(
          `INSERT INTO neograph_program_run_generation_publications_v1(owner_scope, lineage_id, generation, generation_id, canonical_bytes)
           VALUES($1::text, $2::text, $3::bigint, $4::text, $5::text)`,
          [lin.owner_scope, lin.lineage_id, g.generation, g.generation_id, g.publication_bytes],
        );
      }
      if (!lin.run_lineage_recorded) {
        await db.query(
          `INSERT INTO neograph_program_run_lineage_runs_v1(owner_scope, run_id, lineage_id)
           VALUES($1::text, $2::text, $3::text)`,
          [h.owner_scope, h.run_id, lin.lineage_id],
        );
      }
    }

    for (const srcLin of [writes.fork_source_lineage, writes.replay_source_lineage]) {
      if (!srcLin) continue;
      const updSrc = await db.query(
        `UPDATE neograph_program_run_lineage_heads_v1 SET head_bytes = $1::text
         WHERE owner_scope = $2::text AND lineage_id = $3::text RETURNING 1`,
        [srcLin.head_bytes, srcLin.owner_scope, srcLin.lineage_id],
      );
      if (updSrc.rows.length !== 1) throw new Error('PGlite source lineage update lost its CAS target');
      await db.query(
        `INSERT INTO neograph_program_run_lineage_history_v1(owner_scope, lineage_id, head_id, canonical_bytes)
         VALUES($1::text, $2::text, $3::text, $4::text)`,
        [srcLin.owner_scope, srcLin.lineage_id, srcLin.head_id, srcLin.head_bytes],
      );
    }

    if (writes.relation_head && writes.relation_row) {
      await writeRelationHead(writes.relation_head);
      await writeRelationRow(writes.relation_row);
    }
    if (writes.closed_relation_head) {
      await writeRelationHead(writes.closed_relation_head);
    }

    if (writes.lease.op === 'insert') {
      const l = writes.lease;
      await db.query(
        `INSERT INTO neograph_program_execution_leases_v1(owner_scope, run_id, lease_id, lease_bytes)
         VALUES($1::text, $2::text, $3::text, $4::text)
         ON CONFLICT(owner_scope, run_id) DO UPDATE SET
           lease_id = EXCLUDED.lease_id,
           lease_bytes = EXCLUDED.lease_bytes`,
        [l.owner_scope, l.run_id, l.lease_id, l.lease_bytes],
      );
    } else if (writes.lease.op === 'delete') {
      const l = writes.lease;
      const del = await db.query(
        `DELETE FROM neograph_program_execution_leases_v1
         WHERE owner_scope = $1::text AND run_id = $2::text AND lease_id = $3::text RETURNING 1`,
        [l.owner_scope, l.run_id, l.lease_id],
      );
      if (del.rows.length !== 1) throw new Error('PGlite execution lease delete lost its CAS target');
    }
  };

  const comparePublishCommon = async (ownerScope, expectedJournalHead, expectedFence, publicationBytes, expectedLease, nextLease) => {
    ensureNotClosed();
    const owner = String(ownerScope);
    const expHead = String(expectedJournalHead);
    const prep = planCall(module, 'transition_prepare_publish', {
      owner_scope: owner,
      expected_journal_head: expHead,
      expected_fence: expectedFence,
      publication_bytes: String(publicationBytes),
      expected_lease: expectedLease ?? null,
      next_lease: nextLease ?? null,
    });
    if (!prep.ok) return prep.result;

    return enqueue(() =>
      withTransaction(async () => {
        const snapshot = createEmptySnapshot();
        for (const rId of prep.run_ids) {
          await populateRunHead(owner, rId, snapshot);
        }
        for (const lId of prep.lineage_ids) {
          await fetchNeedIntoSnapshot(owner, { kind: 'lineage_head', key1: lId, key2: '', num: 0 }, snapshot);
        }
        for (const pId of prep.relation_parent_ids) {
          await fetchNeedIntoSnapshot(owner, { kind: 'relation_head', key1: pId, key2: '', num: 0 }, snapshot);
        }
        for (const [pId, cId] of prep.relation_rows) {
          await fetchNeedIntoSnapshot(owner, { kind: 'relation_row', key1: pId, key2: cId, num: 0 }, snapshot);
        }
        for (const effId of prep.effect_ids) {
          await fetchNeedIntoSnapshot(owner, { kind: 'effect_id', key1: prep.run_id, key2: effId, num: 0 }, snapshot);
        }
        if (snapshot.run_heads[prep.run_id]) {
          if (prep.has_commands) {
            await fetchNeedIntoSnapshot(owner, { kind: 'latest_command', key1: prep.run_id, key2: '', num: 0 }, snapshot);
          }
          await fetchNeedIntoSnapshot(owner, { kind: 'context_log', key1: prep.run_id, key2: '', num: 0 }, snapshot);
          await fetchNeedIntoSnapshot(owner, { kind: 'hook_log', key1: prep.run_id, key2: '', num: 0 }, snapshot);
        } else {
          if (prep.has_context_publication) {
            await fetchNeedIntoSnapshot(owner, { kind: 'context_log', key1: prep.run_id, key2: '', num: 0 }, snapshot);
          }
          if (prep.has_hooks) {
            await fetchNeedIntoSnapshot(owner, { kind: 'hook_log', key1: prep.run_id, key2: '', num: 0 }, snapshot);
          }
        }
        if (prep.has_syntheses) {
          await fetchNeedIntoSnapshot(owner, { kind: 'synthesis_log', key1: prep.run_id, key2: '', num: 0 }, snapshot);
        }

        const planned = await resolveTransitionPlan(
          owner,
          'transition_plan_publish',
          {
            owner_scope: owner,
            expected_journal_head: expHead,
            expected_fence: expectedFence,
            publication_bytes: String(publicationBytes),
            expected_lease: expectedLease ?? null,
            next_lease: nextLease ?? null,
          },
          snapshot,
        );
        if (planned.result !== 'published') return planned.result;
        await applyPublicationWrites(planned.writes);
        return 'published';
      }),
    );
  };

  const comparePublishTakeoverCommon = async (ownerScope, runId, expectedJournalHead, expectedFence, expectedLease) => {
    const owner = String(ownerScope);
    const rId = String(runId);
    const expHead = String(expectedJournalHead);
    return enqueue(() =>
      withTransaction(async () => {
        const snapshot = createEmptySnapshot();
        await populateRunHead(owner, rId, snapshot);
        const planned = await resolveTransitionPlan(
          owner,
          'transition_plan_takeover',
          {
            owner_scope: owner,
            run_id: rId,
            expected_journal_head: expHead,
            expected_fence: expectedFence,
            expected_lease: expectedLease ?? null,
          },
          snapshot,
        );
        if (planned.result !== 'published') return planned.result;
        const w = planned.writes;
        const updHead = await db.query(
          `UPDATE neograph_program_transition_run_heads_v2
           SET run_record_bytes = $1::text, journal_record_bytes = $2::text,
               migration_plan_bytes = $3::text, last_publication_bytes = $4::text
           WHERE owner_scope = $5::text AND run_id = $6::text AND journal_record_bytes = $7::text RETURNING 1`,
          [
            w.head.run_record_bytes, w.head.journal_record_bytes, w.head.migration_plan_bytes,
            w.head.last_publication_bytes, w.head.owner_scope, w.head.run_id, w.head.expected_journal_record_bytes,
          ],
        );
        if (updHead.rows.length !== 1) throw new Error('PGlite takeover head update lost its CAS target');
        if (w.lineage) {
          const updLin = await db.query(
            `UPDATE neograph_program_run_lineage_heads_v1 SET head_bytes = $1::text
             WHERE owner_scope = $2::text AND lineage_id = $3::text RETURNING 1`,
            [w.lineage.head_bytes, w.lineage.owner_scope, w.lineage.lineage_id],
          );
          if (updLin.rows.length !== 1) throw new Error('PGlite takeover lineage update lost its CAS target');
          await db.query(
            `INSERT INTO neograph_program_run_lineage_history_v1(owner_scope, lineage_id, head_id, canonical_bytes)
             VALUES($1::text, $2::text, $3::text, $4::text)`,
            [w.lineage.owner_scope, w.lineage.lineage_id, w.lineage.head_id, w.lineage.head_bytes],
          );
        }
        if (w.delete_lease) {
          const del = await db.query(
            `DELETE FROM neograph_program_execution_leases_v1
             WHERE owner_scope = $1::text AND run_id = $2::text AND lease_id = $3::text RETURNING 1`,
            [w.delete_lease.owner_scope, w.delete_lease.run_id, w.delete_lease.lease_id],
          );
          if (del.rows.length !== 1) throw new Error('PGlite takeover lease delete lost its CAS target');
        }
        return 'published';
      }),
    );
  };

  const selectHeadColumn = async (ownerScope, runId, column) => {
    const { rows } = await db.query(
      `SELECT ${column} FROM neograph_program_transition_run_heads_v2
       WHERE owner_scope = $1::text AND run_id = $2::text`,
      [String(ownerScope), String(runId)],
    );
    if (rows.length === 0) return { found: false, value: null };
    if (rows.length > 1) throw invalidArgument('Stored PostgreSQL Program transition head shape is invalid');
    const val = rows[0][column];
    return { found: true, value: val === null || val === undefined ? null : String(val) };
  };

  const loadRunLineageAndHead = async (ownerScope, runId) => {
    const { rows } = await db.query(
      `SELECT r.lineage_id, h.head_bytes
       FROM neograph_program_run_lineage_runs_v1 r
       LEFT JOIN neograph_program_run_lineage_heads_v1 h
         ON h.owner_scope = r.owner_scope AND h.lineage_id = r.lineage_id
       WHERE r.owner_scope = $1::text AND r.run_id = $2::text`,
      [String(ownerScope), String(runId)],
    );
    if (rows.length === 0) return { id: null, head: null };
    const id = String(rows[0].lineage_id);
    const head = rows[0].head_bytes === null || rows[0].head_bytes === undefined ? null : String(rows[0].head_bytes);
    return { id, head };
  };

  const transitions = {
    load(ownerScope, runId) {
      return enqueue(async () => {
        const res = await selectHeadColumn(ownerScope, runId, 'run_record_bytes');
        return res.found ? res.value : null;
      });
    },

    latest(ownerScope, runId) {
      return enqueue(async () => {
        const res = await selectHeadColumn(ownerScope, runId, 'journal_record_bytes');
        return res.found ? res.value : null;
      });
    },

    loadRunPublicationHead(ownerScope, runId) {
      const owner = String(ownerScope);
      const run = String(runId);
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT run_record_bytes, journal_record_bytes FROM neograph_program_transition_run_heads_v2
           WHERE owner_scope = $1::text AND run_id = $2::text`,
          [owner, run],
        );
        if (rows.length === 0) return null;
        const checked = planCall(module, 'transition_check_run_head', {
          owner_scope: owner,
          run_id: run,
          run_record_bytes: String(rows[0].run_record_bytes),
          journal_record_bytes: String(rows[0].journal_record_bytes),
          latest_command: null,
        });
        return { run_record: checked.run_record, journal_record: checked.journal_record };
      });
    },

    loadCommandPublicationHead(ownerScope, runId) {
      const owner = String(ownerScope);
      const run = String(runId);
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT h.run_record_bytes, h.journal_record_bytes, c.sequence::text AS sequence,
                  c.coordinate_id, c.canonical_bytes
           FROM neograph_program_transition_run_heads_v2 h
           LEFT JOIN neograph_program_transition_javascript_command_log_v2 c
             ON c.owner_scope = h.owner_scope AND c.run_id = h.run_id AND c.sequence = (
               SELECT MAX(t.sequence) FROM neograph_program_transition_javascript_command_log_v2 t
               WHERE t.owner_scope = h.owner_scope AND t.run_id = h.run_id
             )
           WHERE h.owner_scope = $1::text AND h.run_id = $2::text`,
          [owner, run],
        );
        if (rows.length === 0) return null;
        const r = rows[0];
        const hasCmd = r.sequence !== null && r.sequence !== undefined;
        const checked = planCall(module, 'transition_check_run_head', {
          owner_scope: owner,
          run_id: run,
          run_record_bytes: String(r.run_record_bytes),
          journal_record_bytes: String(r.journal_record_bytes),
          latest_command: hasCmd
            ? {
                sequence: String(r.sequence),
                coordinate_id: String(r.coordinate_id),
                canonical_bytes: String(r.canonical_bytes),
              }
            : null,
        });
        return {
          run_record: checked.run_record,
          journal_record: checked.journal_record,
          latest_command: checked.latest_command,
        };
      });
    },

    loadEvents(ownerScope, runId, afterSequence = 0) {
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT canonical_bytes FROM neograph_program_transition_event_log_v2
           WHERE owner_scope = $1::text AND run_id = $2::text AND sequence > $3::bigint
           ORDER BY sequence ASC`,
          [String(ownerScope), String(runId), String(afterSequence)],
        );
        return rows.map((r) => String(r.canonical_bytes));
      });
    },

    loadEffects(ownerScope, runId, afterSequence = 0) {
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT canonical_bytes FROM neograph_program_transition_effect_log_v2
           WHERE owner_scope = $1::text AND run_id = $2::text AND sequence > $3::bigint
           ORDER BY sequence ASC`,
          [String(ownerScope), String(runId), String(afterSequence)],
        );
        return rows.map((r) => String(r.canonical_bytes));
      });
    },

    loadJavascriptCommands(ownerScope, runId, afterSequence = 0) {
      const owner = String(ownerScope);
      const run = String(runId);
      return enqueue(() =>
        withTransaction(async () => {
          const cmdRes = await db.query(
            `SELECT sequence::text AS sequence, coordinate_id, canonical_bytes
             FROM neograph_program_transition_javascript_command_log_v2
             WHERE owner_scope = $1::text AND run_id = $2::text ORDER BY sequence ASC`,
            [owner, run],
          );
          const headRes = cmdRes.rows.length > 0 ? await selectHeadColumn(owner, run, 'run_record_bytes') : { found: false, value: null };
          return planCall(module, 'transition_check_commands', {
            owner_scope: owner,
            run_id: run,
            after_sequence: afterSequence,
            run_record_bytes: headRes.found ? headRes.value : null,
            rows: cmdRes.rows.map((r) => ({
              sequence: String(r.sequence),
              coordinate_id: String(r.coordinate_id),
              canonical_bytes: String(r.canonical_bytes),
            })),
          });
        }),
      );
    },

    loadContextPublications(ownerScope, runId, afterSequence = 0) {
      const owner = String(ownerScope);
      const run = String(runId);
      if (!owner || !run) return [];
      return enqueue(() =>
        withTransaction(async () => {
          const headRes = await selectHeadColumn(owner, run, 'run_record_bytes');
          if (!headRes.found || headRes.value === null) return [];
          const ctxRes = await db.query(
            `SELECT sequence::text AS sequence, canonical_bytes
             FROM neograph_program_transition_context_log_v1
             WHERE owner_scope = $1::text AND run_id = $2::text ORDER BY sequence ASC`,
            [owner, run],
          );
          return planCall(module, 'transition_check_contexts', {
            owner_scope: owner,
            run_id: run,
            after_sequence: afterSequence,
            run_record_bytes: headRes.value,
            rows: ctxRes.rows.map((r) => ({
              sequence: String(r.sequence),
              canonical_bytes: String(r.canonical_bytes),
            })),
          });
        }),
      );
    },

    loadChildSyntheses(ownerScope, runId) {
      const owner = String(ownerScope);
      const run = String(runId);
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT l.proposal_id, l.head_id, l.canonical_bytes
           FROM neograph_program_transition_run_heads_v2 h
           LEFT JOIN neograph_program_transition_synthesis_log_v1 l
             ON l.owner_scope = h.owner_scope AND l.run_id = h.run_id
           WHERE h.owner_scope = $1::text AND h.run_id = $2::text
           ORDER BY l.sequence ASC`,
          [owner, run],
        );
        const nonNull = rows.filter((r) => r.proposal_id !== null && r.proposal_id !== undefined);
        return planCall(module, 'transition_fold_syntheses', {
          owner_scope: owner,
          run_id: run,
          rows: nonNull.map((r) => ({
            proposal_id: String(r.proposal_id),
            head_id: String(r.head_id),
            canonical_bytes: String(r.canonical_bytes),
          })),
        });
      });
    },

    loadHookOutboxEntries(ownerScope, runId) {
      const owner = String(ownerScope);
      const run = String(runId);
      if (!owner || !run) return Promise.resolve([]);
      return enqueue(() =>
        withTransaction(async () => {
          const headRes = await selectHeadColumn(owner, run, 'run_record_bytes');
          if (!headRes.found || headRes.value === null) return [];
          const { rows } = await db.query(
            `SELECT invocation_id, head_id, canonical_bytes
             FROM neograph_program_transition_hook_outbox_log_v1
             WHERE owner_scope = $1::text AND run_id = $2::text ORDER BY sequence ASC`,
            [owner, run],
          );
          return planCall(module, 'transition_fold_hooks', {
            owner_scope: owner,
            run_id: run,
            run_record_bytes: headRes.value,
            rows: rows.map((r) => ({
              invocation_id: String(r.invocation_id),
              head_id: String(r.head_id),
              canonical_bytes: String(r.canonical_bytes),
            })),
          });
        }),
      );
    },

    loadMigrationPlan(ownerScope, runId) {
      return enqueue(async () => {
        const res = await selectHeadColumn(ownerScope, runId, 'migration_plan_bytes');
        return res.found ? res.value : null;
      });
    },

    loadLineage(ownerScope, lineageId) {
      if (!ownerScope || !lineageId) return Promise.resolve(null);
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT head_bytes FROM neograph_program_run_lineage_heads_v1
           WHERE owner_scope = $1::text AND lineage_id = $2::text`,
          [String(ownerScope), String(lineageId)],
        );
        return rows.length === 0 ? null : String(rows[0].head_bytes);
      });
    },

    loadRunLineage(ownerScope, runId) {
      if (!ownerScope || !runId) return Promise.resolve(null);
      return enqueue(async () => {
        const read = await loadRunLineageAndHead(ownerScope, runId);
        if (!read.id) return null;
        if (!read.head) throw invalidArgument('Stored PostgreSQL run-lineage binding is corrupt');
        return read.head;
      });
    },

    loadLineageHead(ownerScope, lineageId, headId) {
      if (!ownerScope || !lineageId || !headId) return Promise.resolve(null);
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT canonical_bytes FROM neograph_program_run_lineage_history_v1
           WHERE owner_scope = $1::text AND lineage_id = $2::text AND head_id = $3::text`,
          [String(ownerScope), String(lineageId), String(headId)],
        );
        return rows.length === 0 ? null : String(rows[0].canonical_bytes);
      });
    },

    loadGeneration(ownerScope, lineageId, generation) {
      const genBig = parseGeneration(generation);
      if (!ownerScope || !lineageId || genBig <= 0n || genBig > MAX_INT64) {
        return null;
      }
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT canonical_bytes FROM neograph_program_run_generations_v1
           WHERE owner_scope = $1::text AND lineage_id = $2::text AND generation = $3::bigint`,
          [String(ownerScope), String(lineageId), genBig.toString()],
        );
        return rows.length === 0 ? null : String(rows[0].canonical_bytes);
      });
    },

    loadGenerationInitialPublication(ownerScope, lineageId, generation) {
      const genBig = parseGeneration(generation);
      if (!ownerScope || !lineageId || genBig <= 0n || genBig > MAX_INT64) {
        return null;
      }
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT canonical_bytes FROM neograph_program_run_generation_publications_v1
           WHERE owner_scope = $1::text AND lineage_id = $2::text AND generation = $3::bigint`,
          [String(ownerScope), String(lineageId), genBig.toString()],
        );
        return rows.length === 0 ? null : String(rows[0].canonical_bytes);
      });
    },

    loadGraphMigrationCapsule(ownerScope, sourceRunId, sourceLineageHeadId) {
      if (!ownerScope || !sourceRunId || !sourceLineageHeadId) return null;
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT capsule_bytes FROM neograph_program_graph_migration_capsules_v1
           WHERE owner_scope = $1::text AND source_run_id = $2::text AND source_lineage_head_id = $3::text`,
          [String(ownerScope), String(sourceRunId), String(sourceLineageHeadId)],
        );
        return rows.length === 0 ? null : String(rows[0].capsule_bytes);
      });
    },

    loadExecutionLease(ownerScope, runId) {
      if (!ownerScope || !runId) return null;
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT lease_bytes FROM neograph_program_execution_leases_v1
           WHERE owner_scope = $1::text AND run_id = $2::text`,
          [String(ownerScope), String(runId)],
        );
        return rows.length === 0 ? null : String(rows[0].lease_bytes);
      });
    },

    loadChildRelationHead(ownerScope, parentRunId) {
      if (!ownerScope || !parentRunId) return null;
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT head_bytes FROM neograph_program_child_relation_heads_v1
           WHERE owner_scope = $1::text AND parent_run_id = $2::text`,
          [String(ownerScope), String(parentRunId)],
        );
        return rows.length === 0 ? null : String(rows[0].head_bytes);
      });
    },

    loadChildRelation(ownerScope, parentRunId, childRunId) {
      if (!ownerScope || !parentRunId || !childRunId) return null;
      return enqueue(async () => {
        const { rows } = await db.query(
          `SELECT row_bytes FROM neograph_program_child_relations_v1
           WHERE owner_scope = $1::text AND parent_run_id = $2::text AND child_run_id = $3::text`,
          [String(ownerScope), String(parentRunId), String(childRunId)],
        );
        return rows.length === 0 ? null : String(rows[0].row_bytes);
      });
    },

    loadChildRelations(ownerScope, parentRunId, openOnly = false) {
      if (!ownerScope || !parentRunId) return [];
      const onlyOpen = Boolean(openOnly);
      return enqueue(async () => {
        const sql = onlyOpen
          ? `SELECT row_bytes FROM neograph_program_child_relations_v1
             WHERE owner_scope = $1::text AND parent_run_id = $2::text AND open = TRUE ORDER BY ordinal ASC`
          : `SELECT row_bytes FROM neograph_program_child_relations_v1
             WHERE owner_scope = $1::text AND parent_run_id = $2::text ORDER BY ordinal ASC`;
        const { rows } = await db.query(sql, [String(ownerScope), String(parentRunId)]);
        return rows.map((r) => String(r.row_bytes));
      });
    },

    insertChildRelation(ownerScope, parentRunId, expectedParentFence, childBytes) {
      const owner = String(ownerScope);
      const parentId = String(parentRunId);
      return enqueue(() =>
        withTransaction(async () => {
          const snapshot = createEmptySnapshot();
          if (owner && parentId) {
            await fetchNeedIntoSnapshot(owner, { kind: 'relation_head', key1: parentId, key2: '', num: 0 }, snapshot);
            await populateRunHead(owner, parentId, snapshot);
          }
          const planned = await resolveTransitionPlan(
            owner,
            'transition_plan_relation_insert',
            {
              owner_scope: owner,
              parent_run_id: parentId,
              expected_parent_fence: expectedParentFence,
              child: String(childBytes),
            },
            snapshot,
          );
          if (planned.writes) {
            await writeRelationHead(planned.writes.head);
            await writeRelationRow(planned.writes.row);
          }
          return planned.outcome;
        }),
      );
    },

    updateChildRelation(ownerScope, parentRunId, expectedFence, expectedRowVersion, childBytes) {
      const owner = String(ownerScope);
      const parentId = String(parentRunId);
      return enqueue(() =>
        withTransaction(async () => {
          const snapshot = createEmptySnapshot();
          if (owner && parentId) {
            await fetchNeedIntoSnapshot(owner, { kind: 'relation_head', key1: parentId, key2: '', num: 0 }, snapshot);
          }
          const planned = await resolveTransitionPlan(
            owner,
            'transition_plan_relation_update',
            {
              owner_scope: owner,
              parent_run_id: parentId,
              expected_fence: expectedFence,
              expected_row_version: expectedRowVersion ?? null,
              child: String(childBytes),
            },
            snapshot,
          );
          if (planned.writes) {
            await writeRelationHead(planned.writes.head);
            await writeRelationRow(planned.writes.row);
          }
          return planned.outcome;
        }),
      );
    },

    comparePublish(ownerScope, expectedJournalHead, expectedFence, publicationBytes) {
      return comparePublishCommon(ownerScope, expectedJournalHead, expectedFence, publicationBytes, null, null);
    },

    comparePublishExecution(ownerScope, expectedJournalHead, expectedFence, publicationBytes, expectedLease, nextLease) {
      return comparePublishCommon(
        ownerScope,
        expectedJournalHead,
        expectedFence,
        publicationBytes,
        expectedLease,
        nextLease,
      );
    },

    comparePublishTakeover(ownerScope, runId, expectedJournalHead, expectedFence) {
      return comparePublishTakeoverCommon(ownerScope, runId, expectedJournalHead, expectedFence, null);
    },

    comparePublishTakeoverExecution(ownerScope, runId, expectedJournalHead, expectedFence, expectedLease) {
      return comparePublishTakeoverCommon(ownerScope, runId, expectedJournalHead, expectedFence, expectedLease);
    },
  };

  let closePromise = null;
  const close = () => {
    if (!closed) {
      closed = true;
      closePromise = queueTail.then(() => {});
    }
    return closePromise;
  };
  const whenClosed = () => closePromise ?? Promise.resolve();

  const wrapAsyncStore = (target) => {
    const wrapped = {};
    for (const name of Object.getOwnPropertyNames(target)) {
      const descriptor = Object.getOwnPropertyDescriptor(target, name);
      if (!descriptor || typeof descriptor.value !== 'function') {
        if (descriptor) Object.defineProperty(wrapped, name, descriptor);
        continue;
      }
      const fn = descriptor.value;
      wrapped[name] = (...args) => {
        if (closed) return Promise.reject(invalidArgument('pgliteStores have been closed'));
        try {
          const res = fn.apply(target, args);
          return isThenable(res) ? res : Promise.resolve(res);
        } catch (err) {
          return Promise.reject(err);
        }
      };
    }
    return wrapped;
  };

  const stores = {
    transitions: wrapAsyncStore(transitions),
    programs: wrapAsyncStore(programs),
    grants: wrapAsyncStore(grants),
    fragments: wrapAsyncStore(fragments),
    modules: wrapAsyncStore(modules),
    checkpoints: wrapAsyncStore(checkpoints),
  };
  Object.defineProperty(stores, 'close', { value: close });
  Object.defineProperty(stores, 'release', { value: close });
  Object.defineProperty(stores, 'whenClosed', { value: whenClosed });
  Object.defineProperty(stores, 'initSchema', { value: initSchema });
  Object.defineProperty(stores, 'db', { value: db });
  return stores;
}

export const pgliteStores = createPgliteStores;
