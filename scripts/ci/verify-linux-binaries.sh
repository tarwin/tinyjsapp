#!/bin/sh
# Asserts what shipped Linux binaries must be:
#   scripts/ci/verify-linux-binaries.sh <x86_64|arm64>
# Checks bin/tjs and native/launcher-linux. release.yml runs it before
# packaging; checks.yml after a PR's ./setup.sh.
#
# Five assertions, because every one of these regressions is SILENT — the
# build succeeds and the break only shows up on a user's machine, which by
# definition isn't this runner. This is the Linux twin of
# verify-macos-launcher.sh.
set -e
cd "$(dirname "$0")/../.."
ARCH="${1:?usage: $0 <x86_64|arm64>}"
fail=0
# 1. the ABI floor. Ubuntu 22.04 ships glibc 2.35 and a libstdc++ with
#    GLIBCXX_3.4.30 / CXXABI_1.3.13; anything above is unloadable there. A
#    raised floor is not a build error, it's a bad download.
for f in bin/tjs native/launcher-linux; do
  for pair in "GLIBC 2.35" "GLIBCXX 3.4.30" "CXXABI 1.3.13"; do
    set -- $pair
    # `|| true`: a binary with none of a given prefix makes grep exit 1, and
    # under `set -e` that aborts the whole script.
    got=$(objdump -T "$f" | grep -oE "$1_[0-9]+(\.[0-9]+)*" | sed "s/^$1_//" | sort -uV || true)
    top=$(printf '%s\n' $got "$2" | sort -uV | tail -1)
    [ "$top" = "$2" ] ||
      { echo "::error::$f needs $1_$top — floor is $1_$2"; fail=1; }
  done
done
# 2/3/4. setup.sh degrades quietly when a dev package is missing: no XTest
#      means no global hotkeys, no AppIndicator means no tray, no PipeWire
#      means no Wayland mouseTracking — and the launcher builds fine every time
#      and answers 'unsupported' at runtime. Released binaries must have all
#      three. (Real, not theoretical: amp 0.8.0's arm64 launcher linked no
#      AppIndicator while its x86_64 sibling did; nothing noticed until an
#      audit.)
objdump -p native/launcher-linux | grep -q libXtst ||
  { echo "::error::launcher has no XTest — global hotkeys disabled"; fail=1; }
objdump -p native/launcher-linux | grep -q appindicator ||
  { echo "::error::launcher has no AppIndicator — tray disabled"; fail=1; }
objdump -p native/launcher-linux | grep -q libpipewire ||
  { echo "::error::launcher has no PipeWire — Wayland mouseTracking disabled"; fail=1; }
# 5. the arch actually matches the matrix leg, so a runner-label typo can't
#    publish an x86_64 tarball under the arm64 name. readelf, not
#    `objdump -f` — objdump reports "architecture: UNKNOWN!" for a binary its
#    binutils wasn't built to target, which would read as a failure rather
#    than a mismatch.
case "$ARCH" in
  x86_64) want=X86-64 ;;
  arm64)  want=AArch64 ;;
  *) echo "::error::unknown arch $ARCH"; exit 1 ;;
esac
for f in bin/tjs native/launcher-linux; do
  readelf -h "$f" | grep -q "Machine:.*$want" ||
    { echo "::error::$f is not $ARCH"; fail=1; }
done
echo "--- shipped ABI requirements ---"
for f in bin/tjs native/launcher-linux; do
  echo "$f: $(objdump -T "$f" | grep -oE '(GLIBC|GLIBCXX|CXXABI)_[0-9.]+' | sort -uV | tr '\n' ' ')"
done
exit $fail
