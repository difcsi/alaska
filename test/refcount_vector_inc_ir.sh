#!/usr/bin/env bash
# refcount_vector_inc_ir.sh <alaska-prefix> <source.ll> <workdir>
#
# An integer vector store of two or more words tests its words for handles once: in
# <source.ll>, each inc_* function must have one llvm.vector.reduce.or and four
# alaska_inc_refcount calls, all in a block other than the store's; each words_*
# function no reduction and four calls in the store's block. The integer stores must take
# a barrier: in the pointer store design only under ALASKA_REFCOUNT_INT_STORES.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
BC="$WORK/refcount_vector_inc_ir.in.bc"
OUT="$WORK/refcount_vector_inc_ir.out.bc"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
if ! "$PFX/bin/alaska-config" --cflags | grep -q ALASKA_ENABLE_REFCOUNT=1; then
  echo "[refcount-vector-inc-ir] ALASKA_ENABLE_REFCOUNT is off; skipping."
  exit 0
fi
llvm-as "$SRC" -o "$BC" || exit 1
"$PFX/bin/alaska-transform" --disable-inlining "$BC" -o "$OUT" || {
  echo "[refcount-vector-inc-ir] FAIL: alaska-transform failed"
  exit 1
}

BAD=0
for F in $(grep -o '^define void @[a-z_0-9]*' "$SRC" | sed 's/.*@//'); do
  # F's reductions, its increments, how many of them are in the store's block, and
  # whether the store was found.
  read -r R I SAME FOUND <<<"$(awk -v f="$F" '$0 ~ "^define .*@" f "\\(" { on = 1; b = "entry"; next }
    on && /^}/ { exit }
    on && /^[A-Za-z0-9_.$-]+:/ { b = $1 }
    on && /call .*@llvm\.vector\.reduce\.or\./ { r++ }
    on && /@alaska_inc_refcount(_slot)?\(/ { i++; ib[i] = b }
    on && (/^ *store .* %v, ptr/ || /call void @llvm\.masked\.store\./) { sb = b }
    END { for (k = 1; k <= i; k++) s += ib[k] == sb; print r + 0, i + 0, s + 0, sb != "" }' "${OUT%.bc}.ll")"
  if [ "$FOUND" != 1 ]; then
    echo "[refcount-vector-inc-ir] FAIL: $F's store not found"
    BAD=1
    continue
  fi
  case "$F" in
    inc_*) WANT="1 4 0" ;;
    words_*) WANT="0 4 4" ;;
    *)
      echo "[refcount-vector-inc-ir] FAIL: $F is not named inc_* or words_*"
      BAD=1
      continue
      ;;
  esac
  if [ "$R $I $SAME" != "$WANT" ]; then
    echo "[refcount-vector-inc-ir] FAIL: $F has $R reductions and $I increments, $SAME in the store's block; want $WANT"
    BAD=1
  fi
done
[ "$BAD" -eq 0 ] || exit 1
echo "[refcount-vector-inc-ir] PASS: an integer vector store tests its words for handles once"
