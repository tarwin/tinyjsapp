#!/bin/sh
# Asserts what a shipped macOS launcher must be, per slice:
#   scripts/ci/verify-macos-launcher.sh [arch...]   (default: arm64 x86_64)
# Checks native/launcher-macos. release.yml runs it on the universal launcher
# it ships; checks.yml on TINYJS_UNIVERSAL=1 ./setup.sh's, the same build.
#
# Three assertions, because every one of these regressions is SILENT — the
# build still succeeds and the break only shows up on a user's machine, which
# by definition isn't the runner.
set -e
cd "$(dirname "$0")/../.."
L=native/launcher-macos
[ $# -gt 0 ] || set -- arm64 x86_64
for ARCH in "$@"; do
  # 1. the floor. A raised minos is unlaunchable for older macOS.
  vtool -arch "$ARCH" -show-build "$L" | grep -q "minos 14.0" \
    || { echo "::error::$ARCH slice is not built for the macOS 14 floor"; exit 1; }
  # 2. FoundationModels must stay WEAK. It doesn't exist before macOS 26, so a
  #    strong link would make the launcher fail to load for every user below
  #    it — the AI feature taking the whole app down.
  otool -arch "$ARCH" -L "$L" | grep FoundationModels | grep -q weak \
    || { echo "::error::$ARCH links FoundationModels strongly"; exit 1; }
  # 3. the AI shim is actually in this slice, so a broken Swift step can't
  #    quietly ship a launcher that answers 'unsupported'.
  nm -arch "$ARCH" "$L" | grep -q tiny_ai_generate \
    || { echo "::error::$ARCH has no AI shim linked in"; exit 1; }
done
vtool -show-build "$L"
