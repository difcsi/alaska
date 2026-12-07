#!/usr/bin/env bash
# disable_tracking.sh <alaska-prefix> <source.c> <workdir>
#
# --disable-tracking drops pin tracking and the safepoints. On a refcount build the
# collector could then free an object compiled code still uses, so alaska-transform
# must refuse it, naming the cause and the alternative, and leave no output. Without
# refcounting it must still work.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
BC="$WORK/disable_tracking.in.bc"
OUT="$WORK/disable_tracking.out.bc"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
clang -O1 -Xclang -disable-llvm-passes -I"$PFX/include" -c -emit-llvm "$SRC" -o "$BC" || exit 1
rm -f "$OUT"

MSG="$("$PFX/bin/alaska-transform" --disable-tracking "$BC" -o "$OUT" 2>&1)"
RC=$?
if ! "$PFX/bin/alaska-config" --cflags | grep -q ALASKA_ENABLE_REFCOUNT; then
  if [ "$RC" -ne 0 ]; then
    echo "$MSG"
    echo "[disable-tracking] FAIL: refused without refcounting"
    exit 1
  fi
  echo "[disable-tracking] PASS: allowed without refcounting"
  exit 0
fi
if [ "$RC" -eq 0 ]; then
  echo "[disable-tracking] FAIL: accepted on a refcount build"
  exit 1
fi
echo "$MSG"
if ! grep -q -- "--disable-tracking" <<<"$MSG" || ! grep -q "refcount" <<<"$MSG"; then
  echo "[disable-tracking] FAIL: refused without naming the cause"
  exit 1
fi
if [ -e "$OUT" ]; then
  echo "[disable-tracking] FAIL: output left behind"
  exit 1
fi
echo "[disable-tracking] PASS: refused on a refcount build"
