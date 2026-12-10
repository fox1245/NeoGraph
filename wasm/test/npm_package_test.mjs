// Validates the configured @neograph/wasm package manifest and ESM/TypeScript entrypoints.
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const directory = path.resolve(process.argv[2] ?? '.');
const pkgPath = path.join(directory, 'package.json');
assert.ok(fs.existsSync(pkgPath), `missing package.json in ${directory}`);
const pkg = JSON.parse(fs.readFileSync(pkgPath, 'utf8'));

assert.equal(pkg.name, '@neograph/wasm');
assert.equal(pkg.type, undefined);
assert.ok(typeof pkg.version === 'string' && !pkg.version.includes('@'), `unexpanded version: ${pkg.version}`);
assert.equal(pkg.main, './neograph.mjs');
assert.equal(pkg.types, './neograph.d.ts');

for (const file of pkg.files) {
  assert.ok(fs.existsSync(path.join(directory, file)), `missing packaged file: ${file}`);
}

const dts = fs.readFileSync(path.join(directory, 'neograph.d.ts'), 'utf8');
for (const sym of [
  'export declare class GraphInterrupt',
  'export interface GraphCheckpointSummary',
  'export interface ProgramPendingEffectMetadata',
  'grantTool(',
  'reconcile(',
  'builtinPolicyBundle(',
]) {
  assert.ok(dts.includes(sym), `missing TypeScript declaration: ${sym}`);
}

const rootMod = await import(pathToFileURL(path.join(directory, 'neograph.mjs')).href);
assert.equal(typeof rootMod.load, 'function');
assert.equal(typeof rootMod.NeoGraphError, 'function');
assert.equal(typeof rootMod.GraphInterrupt, 'function');
const storesMod = await import(pathToFileURL(path.join(directory, 'stores.mjs')).href);
assert.equal(typeof storesMod.MemoryCheckpointStore, 'function');

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'neograph-wasm-pkg-'));
try {
  fs.copyFileSync(pkgPath, path.join(tmp, 'package.json'));
  for (const file of pkg.files) {
    fs.copyFileSync(path.join(directory, file), path.join(tmp, file));
  }
  const dryRun = execFileSync('npm', ['pack', '--dry-run', '--json'], { cwd: tmp, encoding: 'utf8' });
  const packed = JSON.parse(dryRun);
  assert.equal(packed[0].name, '@neograph/wasm');
  assert.ok(packed[0].files.some((entry) => entry.path === 'neograph.mjs'));
  assert.ok(packed[0].files.some((entry) => entry.path === 'neograph_module.wasm'));
} finally {
  fs.rmSync(tmp, { recursive: true, force: true });
}

console.log('ok   npm package manifest, exports, types, and npm pack dry-run');
console.log('all checks passed');
