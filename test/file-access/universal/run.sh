#!/bin/sh
# Usage: test/file-access/universal/run.sh [launcher...]  (macOS; default: the
# checkout's native/launcher-macos). Serves www/ on 127.0.0.1:8766, runs the
# app once per launcher, prints its file-universal lines. Two windows open
# for a few seconds each run and close on their own.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
[ $# -eq 0 ] && set -- "$ROOT/native/launcher-macos"
LOG=$(mktemp)
python3 -m http.server 8766 --bind 127.0.0.1 --directory "$HERE/www" >/dev/null 2>&1 &
SRV=$!
for L in "$@"; do
  echo "=== $L"
  (cd "$HERE/app" && TINYJS_LAUNCHER="$L" exec tinyjs dev >"$LOG" 2>&1) &
  DEV=$!
  i=0
  while [ $i -lt 60 ] && ! grep -q "file-universal: done" "$LOG"; do
    perl -e 'select(undef,undef,undef,0.5)'; i=$((i + 1))
  done
  grep "file-universal" "$LOG" || tail -5 "$LOG"
  for p in $(pgrep -x "$(basename "$L")"); do kill "$p"; done
  kill $DEV 2>/dev/null; wait $DEV 2>/dev/null
done
kill $SRV
rm -f "$LOG"
