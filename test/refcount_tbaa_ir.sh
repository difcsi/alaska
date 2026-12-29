#!/usr/bin/env bash
# refcount_tbaa_ir.sh <alaska-prefix> <source.ll> <workdir>
#
# Which refcount barriers each store into the heap takes, by the name of the function in
# <source.ll> that holds it: each full_* function must inc the new value and dec the old
# one before its store (an atomic one, *_atomic*, must inc before and dec after the
# exchange it becomes), each inc_* function must only inc, each elide_* function (a word
# that fails the handle prefilter), each plain_* function (an integer store the store
# design does not count) and each none_* function must have no barrier. Under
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
  echo "[refcount-tbaa-ir] ALASKA_ENABLE_REFCOUNT is off; skipping."
  exit 0
fi
llvm-as "$SRC" -o "$BC" || exit 1
"$PFX/bin/alaska-transform" --disable-inlining "$BC" -o "$OUT" || {
  echo "[refcount-tbaa-ir] FAIL: alaska-transform failed"
  exit 1
}

INT="${ALASKA_REFCOUNT_INT_STORES:-}"
[ "$INT" = 0 ] && INT=
COUNTED="$("$PFX/bin/alaska-config" --cflags | grep -o ALASKA_REFCOUNT_COUNTED=1)"
BAD=0
for F in $(grep -o '^define void @[a-z_0-9]*' "$SRC" | sed 's/.*@//'); do
  # The events in F, in order: I(nc), D(ec), S(tore of %v, or the exchange of %v an
  # atomic store becomes).
  SEQ="$(awk -v f="$F" '$0 ~ "^define .*@" f "\\(" { on = 1 } on && /^}/ { exit }
    on && /@alaska_inc_refcount(_slot)?\(/ { printf "I" }
    on && /@alaska_dec_refcount(_slot|_swapped)?\(/ { printf "D" }
    on && /^ *store .* %v, ptr/ { printf "S" }
    on && /= atomicrmw .*xchg ptr .*, .* %v / { printf "S" }' "${OUT%.bc}.ll")"
  # ALASKA_REFCOUNT_FREE=counted: the decrement first.
  [ -n "$COUNTED" ] && SEQ="$(sed -E 's/^(D+)(I+)S/\2\1S/' <<<"$SEQ")"
  case "$F" in
    full_*atomic*) WANT='^I+SD+$' ;;
    full_*) WANT='^I+D+S$' ;;
    inc_*) WANT='^I+S$'; [ -n "$INT" ] && WANT='^I+D+S$' ;;
    plain_*atomic*) WANT='^S$'; [ -n "$INT" ] && WANT='^I+SD+$' ;;
    plain_*) WANT='^S$'; [ -n "$INT" ] && WANT='^I+D+S$' ;;
    elide_*) WANT='^S$'; [ -n "$INT" ] && WANT='^D+S$' ;;
    none_*) WANT='^S$' ;;
    *)
      echo "[refcount-tbaa-ir] FAIL: $F is not named full_*, inc_*, plain_*, elide_* or none_*"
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
if [ -n "$INT" ]; then
  echo "[refcount-tbaa-ir] PASS: $(basename "$SRC"), under --refcount-int-stores"
else
  echo "[refcount-tbaa-ir] PASS: $(basename "$SRC")"
fi
