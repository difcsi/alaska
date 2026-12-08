#!/usr/bin/env bash
# refcount_tbaa_ir.sh <alaska-prefix> <source.ll> <workdir>
#
# An integer store into the heap is a barrier site unless its !tbaa access type is a
# non-pointer scalar: in <source.ll>, each counted_* function must inc the new value and
# dec the old one before its store, and each plain_* function must have no barrier.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
BC="$WORK/refcount_tbaa_ir.in.bc"
OUT="$WORK/refcount_tbaa_ir.out.bc"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
if ! "$PFX/bin/alaska-config" --cflags | grep -q ALASKA_ENABLE_REFCOUNT; then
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
  # The events in F, in order: I(nc), D(ec), S(tore of %v).
  SEQ="$(awk -v f="$F" '$0 ~ "^define .*@" f "\\(" { on = 1 } on && /^}/ { exit }
    on && /@alaska_inc_refcount\(/ { printf "I" }
    on && /@alaska_dec_refcount\(/ { printf "D" }
    on && /^ *store .* %v, ptr/ { printf "S" }' "${OUT%.bc}.ll")"
  case "$F" in
    counted_*) WANT='^I+D+S$' ;;
    *) WANT='^S$' ;;
  esac
  if ! [[ "$SEQ" =~ $WANT ]]; then
    echo "[refcount-tbaa-ir] FAIL: $F barrier sequence is '$SEQ', want $WANT"
    BAD=1
  fi
done
[ "$BAD" -eq 0 ] || exit 1
echo "[refcount-tbaa-ir] PASS: integer stores are counted unless tagged as a non-pointer"
