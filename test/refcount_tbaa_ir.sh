#!/usr/bin/env bash
# refcount_tbaa_ir.sh <alaska-prefix> <source.ll> <workdir>
#
# An integer store into the heap increments what it stores; it decrements what it
# overwrites too unless its !tbaa access type is a non-pointer scalar: in <source.ll>,
# each full_* function must inc the new value and dec the old one before its store (an
# atomic one, full_*atomic*, must inc before and dec after the exchange it becomes),
# each inc_* function must only inc, each elide_* function (a word that fails the handle
# prefilter) and each none_* function must have no barrier. Under
# ALASKA_REFCOUNT_INT_STORES (--refcount-int-stores) inc_* must do both, and elide_*
# must still dec what it overwrites.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
BC="$WORK/refcount_tbaa_ir.in.bc"
OUT="$WORK/refcount_tbaa_ir.out.bc"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
if ! "$PFX/bin/alaska-config" --cflags | grep -q ALASKA_ENABLE_REFCOUNT=1; then
  echo "[refcount-tbaa-ir] ALASKA_ENABLE_REFCOUNT is off; skipping."
  exit 0
fi
llvm-as "$SRC" -o "$BC" || exit 1
"$PFX/bin/alaska-transform" --disable-inlining "$BC" -o "$OUT" || {
  echo "[refcount-tbaa-ir] FAIL: alaska-transform failed"
  exit 1
}

BAD=0
for F in $(grep -o '^define void @[a-z_0-9]*' "$SRC" | sed 's/.*@//'); do
  # The events in F, in order: I(nc), D(ec), S(tore of %v, or the exchange of %v an
  # atomic store becomes).
  SEQ="$(awk -v f="$F" '$0 ~ "^define .*@" f "\\(" { on = 1 } on && /^}/ { exit }
    on && /@alaska_inc_refcount\(/ { printf "I" }
    on && /@alaska_dec_refcount\(/ { printf "D" }
    on && /^ *store .* %v, ptr/ { printf "S" }
    on && /= atomicrmw .*xchg ptr .*, .* %v / { printf "S" }' "${OUT%.bc}.ll")"
  case "$F" in
    full_*atomic*) WANT='^I+SD+$' ;;
    full_*) WANT='^I+D+S$' ;;
    inc_*) WANT='^I+S$'; [ -n "${ALASKA_REFCOUNT_INT_STORES:-}" ] && WANT='^I+D+S$' ;;
    elide_*) WANT='^S$'; [ -n "${ALASKA_REFCOUNT_INT_STORES:-}" ] && WANT='^D+S$' ;;
    none_*) WANT='^S$' ;;
    *)
      echo "[refcount-tbaa-ir] FAIL: $F is not named full_*, inc_*, elide_* or none_*"
      BAD=1
      continue
      ;;
  esac
  if ! [[ "$SEQ" =~ $WANT ]]; then
    echo "[refcount-tbaa-ir] FAIL: $F barrier sequence is '$SEQ', want $WANT"
    BAD=1
  fi
done
[ "$BAD" -eq 0 ] || exit 1
if [ -n "${ALASKA_REFCOUNT_INT_STORES:-}" ]; then
  echo "[refcount-tbaa-ir] PASS: under --refcount-int-stores every heap integer store is counted"
else
  echo "[refcount-tbaa-ir] PASS: integer stores increment, and decrement unless tagged as a non-pointer"
fi
