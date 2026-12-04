// Copies PGlite's browser files into app/src/frontend/vendor/pglite/ (gitignored).
// Run from anywhere: node test/file-handles/fetch-pglite.mjs
import { execSync } from 'node:child_process';
import { cpSync, mkdirSync, mkdtempSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const VERSION = '0.3.16'; // the version the macOS spike ran against
const here = dirname(fileURLToPath(import.meta.url));
const out = join(here, 'app', 'src', 'frontend', 'vendor', 'pglite');
const tmp = mkdtempSync(join(tmpdir(), 'pglite-'));

execSync(`npm install --no-save --ignore-scripts --prefix "${tmp}" @electric-sql/pglite@${VERSION}`,
  { stdio: 'inherit', shell: true });
const dist = join(tmp, 'node_modules', '@electric-sql', 'pglite', 'dist');

mkdirSync(join(out, 'fs'), { recursive: true });
for (const f of ['index.js', 'pglite.wasm', 'pglite.data'])
  cpSync(join(dist, f), join(out, f));
for (const f of (await import('node:fs')).readdirSync(dist))
  if (/^chunk-.*\.js$/.test(f)) cpSync(join(dist, f), join(out, f));
cpSync(join(dist, 'fs', 'base.js'), join(out, 'fs', 'base.js'));
console.log(`PGlite ${VERSION} → ${out}`);
