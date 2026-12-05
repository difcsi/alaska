#!/usr/bin/env bash
# own_names.sh <alaska-prefix> <source.c> <workdir>
#
# <source.c> defines a runtime function name; alaska-transform must refuse it,
# exiting non-zero with the "runtime function name" diagnostic, and so must the
# alaska driver.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
BC="$WORK/own_alaska_hfree.bc"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
clang -O1 -Xclang -disable-llvm-passes -c -emit-llvm "$SRC" -o "$BC" || exit 1

OUT="$("$PFX/bin/alaska-transform" "$BC" -o "$WORK/own_alaska_hfree.out.bc" 2>&1)"
RC=$?
echo "$OUT"
if [ "$RC" -eq 0 ]; then
  echo "[own-names] FAIL: alaska-transform accepted a program defining alaska_hfree"
  exit 1
fi
if ! grep -q "the program defines 'alaska_hfree', which is a runtime function name" <<<"$OUT"; then
  echo "[own-names] FAIL: alaska-transform failed without the runtime-name diagnostic"
  exit 1
fi

# The driver must stop there too, not link the untransformed program.
rm -f "$WORK/own_alaska_hfree"
if "$PFX/bin/alaska" "$SRC" -o "$WORK/own_alaska_hfree" >/dev/null 2>&1; then
  echo "[own-names] FAIL: alaska succeeded on a program defining alaska_hfree"
  exit 1
fi
echo "[own-names] PASS: alaska_hfree definition refused"
