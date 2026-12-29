#!/usr/bin/env bash
# refcount_masked_ir.sh <alaska-prefix> <source.ll> <workdir>
#
# A masked vector store (llvm.masked.store, compressstore, llvm.vp.store)
# into the heap is counted as a store of its value is: each function of <source.ll>
# must inc the written lanes and dec the overwritten ones, before the store; each inc_*
# function only inc, each elide_* function (words that fail the handle prefilter) and each
# plain_* function (an integer store the store design does not count) neither. Under
# ALASKA_REFCOUNT_INT_STORES (--refcount-int-stores) inc_* and plain_* must do both, and
# elide_* must still dec what it overwrites.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
BC="$WORK/$(basename "$SRC" .ll).in.bc"
OUT="$WORK/$(basename "$SRC" .ll).out.bc"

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

INT="${ALASKA_REFCOUNT_INT_STORES:-}"
[ "$INT" = 0 ] && INT=
COUNTED="$("$PFX/bin/alaska-config" --cflags | grep -o ALASKA_REFCOUNT_COUNTED=1)"
BAD=0
for F in $(grep -o '^define void @[a-z_0-9]*' "$SRC" | sed 's/.*@//'); do
  # The events in F, in order: I(nc), D(ec), S(tore).
  SEQ="$(awk -v f="$F" '$0 ~ "^define .*@" f "\\(" { on = 1 } on && /^}/ { exit }
    on && /@alaska_inc_refcount(_slot)?\(/ { printf "I" }
    on && /@alaska_dec_refcount(_slot|_swapped)?\(/ { printf "D" }
    on && /@llvm\.(masked\.(store|compressstore)|vp\.store)\./ && !/declare/ { printf "S" }' "${OUT%.bc}.ll")"
  # ALASKA_REFCOUNT_FREE=counted: the decrement first.
  [ -n "$COUNTED" ] && SEQ="$(sed -E 's/^(D+)(I+)S/\2\1S/' <<<"$SEQ")"
  case "$F" in
    inc_*) WANT='^I+S$'; [ -n "$INT" ] && WANT='^I+D+S$' ;;
    plain_*) WANT='^S$'; [ -n "$INT" ] && WANT='^I+D+S$' ;;
    elide_*) WANT='^S$'; [ -n "$INT" ] && WANT='^D+S$' ;;
    *) WANT='^I+D+S$' ;;
  esac
  if ! [[ "$SEQ" =~ $WANT ]]; then
    echo "[refcount-masked-ir] FAIL: $F barrier sequence is '$SEQ', want $WANT"
    BAD=1
  fi
done
[ "$BAD" -eq 0 ] || exit 1
echo "[refcount-masked-ir] PASS: $(basename "$SRC"): masked, compress and vp stores are counted"
