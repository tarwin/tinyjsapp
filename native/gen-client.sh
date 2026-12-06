#!/bin/sh
# Embed runtime/tiny.js into the launcher as tiny_client.h (generated; not
# committed). Run before compiling the launcher. runtime/tiny-files.js goes
# in front of tiny.js, inside one scope (tiny.files is built from it), and
# on its own as TINY_FILES_JS: the Worker module /__tiny/files.js.
set -eu
cd "$(dirname "$0")/.."
python3 - <<'PY'
js = open('runtime/tiny.js').read()
files = open('runtime/tiny-files.js').read()
for name, src in (('tiny.js', js), ('tiny-files.js', files)):
    assert ')TINYJS' not in src, 'raw-string delimiter collision in ' + name
client = '(() => {\n' + files + '\n' + js + '\n})();\n'
with open('native/tiny_client.h', 'w') as f:
    f.write('// GENERATED from runtime/tiny.js + runtime/tiny-files.js by native/gen-client.sh — do not edit.\n')
    f.write('static const char TINY_CLIENT_JS[] = R"TINYJS(' + client + ')TINYJS";\n')
    f.write('static const char TINY_FILES_JS[] = R"TINYJS(' + files + ')TINYJS";\n')
PY
