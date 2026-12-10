#!/usr/bin/env bash
# no_strict_aliasing.sh <alaska-prefix> <source.c> <workdir>
#
# alaska -fno-strict-aliasing keeps clang's !tbaa in the bitcode (the refcount
# barriers read it) but the program must still get relaxed aliasing: built in one
# step, and compiled with -c then linked without the flag.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
OUT="$WORK/no_strict_aliasing"

fail() { echo "[no-strict-aliasing] FAIL: $*"; exit 1; }

rm -f "$OUT" "$OUT".*
"$PFX/bin/alaska" -O3 -fno-strict-aliasing -k "$SRC" -o "$OUT" >"$WORK/no_strict_aliasing_log" 2>&1 ||
  { cat "$WORK/no_strict_aliasing_log"; fail "one-step build failed"; }
grep -q '!tbaa' "$OUT.in.ll" || fail "no !tbaa in the bitcode"
"$OUT" || fail "one-step build"

rm -f "$OUT" "$OUT".*
(cd "$WORK" && "$PFX/bin/alaska" -O3 -fno-strict-aliasing -c "$SRC" -o "$OUT.o") >"$WORK/no_strict_aliasing_log" 2>&1 &&
  "$PFX/bin/alaska" -O3 "$OUT.o" -o "$OUT" >>"$WORK/no_strict_aliasing_log" 2>&1 ||
  { cat "$WORK/no_strict_aliasing_log"; fail "-c build failed"; }
"$OUT" || fail "-c build linked without the flag"
rm -f "$OUT" "$OUT".* "$WORK/no_strict_aliasing_log"
echo "[no-strict-aliasing] PASS"
