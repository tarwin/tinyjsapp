// Copies the official SQLite WASM build into app/src/frontend/vendor/sqlite/
// (gitignored), unmodified. Run from anywhere: node test/files/fetch-sqlite.mjs
import { execSync } from 'node:child_process';
import { cpSync, mkdirSync, mkdtempSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const VERSION = '3.54.1-build1';
const here = dirname(fileURLToPath(import.meta.url));
const out = join(here, 'app', 'src', 'frontend', 'vendor', 'sqlite');
const tmp = mkdtempSync(join(tmpdir(), 'sqlite-wasm-'));

execSync(`npm install --no-save --ignore-scripts --prefix "${tmp}" @sqlite.org/sqlite-wasm@${VERSION}`,
  { stdio: 'inherit', shell: true });
const dist = join(tmp, 'node_modules', '@sqlite.org', 'sqlite-wasm', 'dist');
mkdirSync(out, { recursive: true });
for (const f of ['index.mjs', 'sqlite3.wasm']) cpSync(join(dist, f), join(out, f));
console.log('sqlite-wasm', VERSION, '→', out);
