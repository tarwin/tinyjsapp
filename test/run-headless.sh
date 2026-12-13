#!/usr/bin/env bash
# Runs every headless check under test/ that this OS can run. No window, no
# launcher: bin/tjs (setup.sh, or TINYJS_TJS_ONLY=1 ./setup.sh) is enough.
#
#   test/run-headless.sh             all checks for this OS
#   test/run-headless.sh gate fetch  only those whose path contains a word
#
# A check opts in with a marker in its first 15 lines:
#
#   // ci: any                  every OS   (# ci: … in a .py file)
#   // ci: macos,linux          only these (macos, linux, windows)
#   // ci: any --offline        words after the OS list are the check's args
#
# .js runs under bin/tjs, .mjs under node, .py under python3. A check passes
# when it exits 0. CI runs this on macOS, Linux and Windows (Git Bash) —
# .github/workflows/checks.yml — so a new check needs no workflow edit.
set -u
cd "$(dirname "$0")/.."

# HOST_OS, never OS: Windows exports OS=Windows_NT, bridge.js and the checks
# read it, and assigning it here would hand every check OS=windows.
case "$(uname -s)" in
  Darwin) HOST_OS=macos ;;
  Linux) HOST_OS=linux ;;
  MINGW*|MSYS*|CYGWIN*) HOST_OS=windows ;;
  *) echo "unknown OS: $(uname -s)" >&2; exit 2 ;;
esac
TJS=bin/tjs; [ "$HOST_OS" = windows ] && TJS=bin/tjs.exe
[ -x "$TJS" ] || { echo "no $TJS — run setup.sh (TINYJS_TJS_ONLY=1 is enough)" >&2; exit 2; }
PY="$(command -v python3 || command -v python || true)"
# A check that hangs fails instead of eating the job's whole timeout.
LIMIT="${CHECK_TIMEOUT:-300}"
# coreutils timeout only: on Windows a bare `timeout` can be System32's, which
# just waits.
TO=""; timeout --version 2>/dev/null | grep -q coreutils && TO="timeout $LIMIT"
# GitHub folds each check's output; elsewhere the markers are just noise.
GH="${GITHUB_ACTIONS:-}"

LOG="$(mktemp -d)"
trap 'rm -rf "$LOG"' EXIT
pass=0; skip=0; failed=()

for f in test/*/*.js test/*/*.mjs test/*/*.py; do
  [ -f "$f" ] || continue
  line="$(head -n 15 "$f" | grep -m1 -E '^(//|#) ci: ' || true)"
  [ -n "$line" ] || continue
  if [ $# -gt 0 ]; then
    want=0; for w in "$@"; do case "$f" in *"$w"*) want=1 ;; esac; done
    [ $want = 1 ] || continue
  fi
  read -r -a words <<< "${line#*ci: }"
  oses="${words[0]}"; args=("${words[@]:1}")
  case ",$oses," in
    *,any,*|*,"$HOST_OS",*) ;;
    *) echo "skip  $f (ci: $oses)"; skip=$((skip + 1)); continue ;;
  esac
  case "$f" in
    # Windows gets a full native path: test/ffi re-runs itself by the path it
    # was given, and tjs.exe wants it whole.
    *.js)  if [ "$HOST_OS" = windows ]; then cmd=("$TJS" run "$(cygpath -w "$PWD/$f")")
           else cmd=("$TJS" run "$f"); fi ;;
    *.mjs) cmd=(node "$f") ;;
    *.py)  [ -n "$PY" ] || { echo "FAIL  $f (no python)"; failed+=("$f"); continue; }
           cmd=("$PY" "$f") ;;
  esac
  out="$LOG/$(echo "$f" | tr '/\\' '__').log"
  start=$SECONDS
  # shellcheck disable=SC2086
  $TO "${cmd[@]}" ${args[@]+"${args[@]}"} > "$out" 2>&1 < /dev/null
  rc=$?
  took=$((SECONDS - start))
  if [ $rc = 0 ]; then
    pass=$((pass + 1)); status="ok  "
  else
    failed+=("$f"); status="FAIL"
    [ $rc = 124 ] && echo "      (timed out after ${LIMIT}s)" >> "$out"
  fi
  if [ -n "$GH" ]; then
    echo "::group::$status  $f (${took}s)"; cat "$out"; echo "::endgroup::"
    [ $rc = 0 ] || echo "::error file=$f::$f exited $rc"
  else
    echo "$status  $f (${took}s)"
    [ $rc = 0 ] || sed 's/^/      /' "$out"
  fi
done

echo
echo "$pass passed, ${#failed[@]} failed, $skip skipped on $HOST_OS"
# Zero checks found means the markers or this loop broke — that's a failure,
# not a quiet green.
[ $((pass + ${#failed[@]})) -gt 0 ] || { echo "no checks ran" >&2; exit 1; }
[ ${#failed[@]} = 0 ] || { printf '  failed: %s\n' "${failed[@]}"; exit 1; }
