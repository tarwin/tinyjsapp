#!/bin/sh
# macOS only, needs a login session. Small borderless windows open behind
# everything else for about a minute; nothing to click.
set -eu
cd "$(dirname "$0")/../.."
sh native/gen-client.sh
dir="${TMPDIR:-/tmp}/tinyjs-file-drop-bin"; mkdir -p "$dir"; out="$dir/file-drop"
clang++ -std=c++17 -fobjc-arc -w test/file-drop/mac.mm -o "$out" \
  -framework Cocoa -framework WebKit
"$out"
