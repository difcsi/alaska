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
BC="$WORK/own_alaska_hfree.in.bc"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"

# Both refusals below run with a private TMPDIR, which they must leave empty.
TMP="$(mktemp -d "$WORK/own_names_tmp.XXXXXX")"
clang -O1 -Xclang -disable-llvm-passes -c -emit-llvm "$SRC" -o "$BC" || exit 1

OUT="$(TMPDIR="$TMP" "$PFX/bin/alaska-transform" "$BC" -o "$WORK/own_alaska_hfree.out.bc" 2>&1)"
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

# The driver must stop there too, for that reason, and leave no untransformed
# program at the output path (make would take it as up to date).
rm -f "$WORK/own_alaska_hfree"
OUT="$(TMPDIR="$TMP" "$PFX/bin/alaska" "$SRC" -o "$WORK/own_alaska_hfree" 2>&1)"
RC=$?
if [ "$RC" -eq 0 ]; then
  echo "[own-names] FAIL: alaska succeeded on a program defining alaska_hfree"
  exit 1
fi
if ! grep -q "the program defines 'alaska_hfree', which is a runtime function name" <<<"$OUT"; then
  echo "$OUT"
  echo "[own-names] FAIL: alaska failed without the runtime-name diagnostic"
  exit 1
fi
if [ -e "$WORK/own_alaska_hfree" ]; then
  echo "[own-names] FAIL: alaska left an untransformed program at the output path"
  exit 1
fi
if [ -n "$(ls -A "$TMP")" ]; then
  echo "[own-names] FAIL: temporary files left behind: $(ls -A "$TMP")"
  exit 1
fi
rmdir "$TMP"
echo "[own-names] PASS: alaska_hfree definition refused"
