#!/usr/bin/env bash
# transform_tempdir.sh <alaska-prefix> <source.c> <workdir>
#
# alaska-transform must remove its temporary directory, whether it succeeds or
# fails.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
TMP="$WORK/transform_tempdir"
export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"

rm -rf "$TMP" && mkdir -p "$TMP" || exit 1
clang -O1 -Xclang -disable-llvm-passes -c -emit-llvm "$SRC" -o "$WORK/transform_tempdir.bc" || exit 1
TMPDIR="$TMP" "$PFX/bin/alaska-transform" "$WORK/transform_tempdir.bc" -o "$WORK/transform_tempdir.out.bc" >/dev/null 2>&1
echo "not bitcode" > "$WORK/transform_tempdir_junk.bc"
TMPDIR="$TMP" "$PFX/bin/alaska-transform" "$WORK/transform_tempdir_junk.bc" >/dev/null 2>&1

if [ -n "$(ls -A "$TMP")" ]; then
  echo "[transform-tempdir] FAIL: alaska-transform left $(ls -A "$TMP" | wc -l) entries in TMPDIR"
  exit 1
fi
echo "[transform-tempdir] PASS: no temporary directory left"
