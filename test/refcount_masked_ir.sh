#!/usr/bin/env bash
# refcount_masked_ir.sh <alaska-prefix> <source.ll> <workdir>
#
# A masked vector store (llvm.masked.store, scatter, compressstore, llvm.vp.store)
# of pointers or i64s into the heap is counted as a store is: each function of
# <source.ll> must inc the written lanes and dec the overwritten ones, before the
# store; each inc_* function (tagged as a non-pointer) must only inc, each elide_*
# function (words that fail the handle prefilter) neither inc nor dec.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
BC="$WORK/refcount_masked_ir.in.bc"
OUT="$WORK/refcount_masked_ir.out.bc"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
if ! "$PFX/bin/alaska-config" --cflags | grep -q ALASKA_ENABLE_REFCOUNT=1; then
  echo "[refcount-masked-ir] ALASKA_ENABLE_REFCOUNT is off; skipping."
  exit 0
fi
llvm-as "$SRC" -o "$BC" || exit 1
"$PFX/bin/alaska-transform" --disable-inlining "$BC" -o "$OUT" || {
  echo "[refcount-masked-ir] FAIL: alaska-transform failed"
  exit 1
}

BAD=0
for F in $(grep -o '^define void @[a-z_0-9]*' "$SRC" | sed 's/.*@//'); do
  # The events in F, in order: I(nc), D(ec), S(tore).
  SEQ="$(awk -v f="$F" '$0 ~ "^define .*@" f "\\(" { on = 1 } on && /^}/ { exit }
    on && /@alaska_inc_refcount\(/ { printf "I" }
    on && /@alaska_dec_refcount\(/ { printf "D" }
    on && /@llvm\.(masked\.(store|scatter|compressstore)|vp\.store)\./ && !/declare/ { printf "S" }' "${OUT%.bc}.ll")"
  case "$F" in
    inc_*) WANT='^I+S$' ;;
    elide_*) WANT='^S$' ;;
    *) WANT='^I+D+S$' ;;
  esac
  if ! [[ "$SEQ" =~ $WANT ]]; then
    echo "[refcount-masked-ir] FAIL: $F barrier sequence is '$SEQ', want $WANT"
    BAD=1
  fi
done
[ "$BAD" -eq 0 ] || exit 1
echo "[refcount-masked-ir] PASS: masked, scatter, compress and vp stores are counted, and decrement unless tagged as a non-pointer"
