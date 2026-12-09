// Verification checks specific to the slim WebAssembly build (NEOGRAPH_BUILD_SQLITE=OFF):
// - No FS or NODEFS runtime exports are exposed on the Emscripten module instance.
// - Neither stores.mjs sqliteStores nor neograph.sqliteStores nor programs({ stores: { memory: true } }) loads SQLite.
//
//   node wasm/test/slim_module_test.mjs <directory with neograph.mjs, stores.mjs, neograph_module.mjs and neograph_module.wasm>
import assert from 'node:assert/strict';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const directory = path.resolve(process.argv[2] ?? '.');
const createModule = (await import(pathToFileURL(path.join(directory, 'neograph_module.mjs')).href)).default;
const { sqliteStores } = await import(pathToFileURL(path.join(directory, 'stores.mjs')).href);
const { load, NeoGraphError } = await import(pathToFileURL(path.join(directory, 'neograph.mjs')).href);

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

await check('slim Emscripten module does not export FS or NODEFS and sqliteStores refuses', async () => {
  const rawModule = await createModule();
  assert.equal(rawModule.FS, undefined, 'slim Module.FS must not be exported');
  assert.equal(rawModule.NODEFS, undefined, 'slim Module.NODEFS must not be exported');
  assert.throws(
    () => sqliteStores(rawModule, { memory: true }),
    (error) => error?.kind === 'invalid_argument' && /without SQLite/i.test(error.message),
  );
});

await check('slim neograph wrapper refuses sqliteStores in memory, directory, and programs()', async () => {
  const neograph = await load();
  assert.throws(
    () => neograph.sqliteStores({ memory: true }),
    (error) => error instanceof NeoGraphError && /SQLite/i.test(error.message),
  );
  assert.throws(
    () => neograph.sqliteStores({ directory: '/nonexistent/slim/sqlite' }),
    (error) => error instanceof NeoGraphError && /SQLite/i.test(error.message),
  );
  assert.throws(
    () =>
      neograph.programs({
        provider: { baseUrl: 'http://127.0.0.1:1', path: '/v1/chat/completions', apiKey: 'k', model: 'm' },
        stores: { memory: true },
      }),
    (error) => error instanceof NeoGraphError && /SQLite/i.test(error.message),
  );
});

if (failures > 0) {
  console.log(`${failures} check(s) failed`);
  process.exit(1);
}
console.log('all checks passed');
