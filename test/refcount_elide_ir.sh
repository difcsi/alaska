#!/usr/bin/env bash
# refcount_elide_ir.sh <alaska-prefix> <source.c> <workdir>
#
# The barrier eliminations for integer stores. A same-slot update (the stored value
# is the slot's own old value moved by a small add/sub or a low-bit or/xor, or an and
# that clears only low bits: x->n++, x->n -= 1000, flags, *w ^= 1, a[i] += 5) keeps
# neither inc nor dec; other arithmetic on the slot's value (an LCG step, a[i]*3 + 7,
# a bit-40 xor or add, a mask over bits 29-31, a shift, a select to 0, an update of
# i32 lanes) keeps both; an and with a low mask, which drops a handle the slot held,
# keeps its dec (its result fails the prefilter, so it has no inc).
# A value whose known bits fail the runtime's handle prefilter (bit 30 set) keeps its
# dec but no inc. Near misses keep both: a load of another slot, an argument operand,
# a ptrtoint, a call or a store to another object between the load and the store, a
# constant shaped like a handle, a pseudo-random fill and an i * constant table.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
BC="$WORK/refcount_elide_ir.in.bc"
OUT="$WORK/refcount_elide_ir.out.bc"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
if ! "$PFX/bin/alaska-config" --cflags | grep -q ALASKA_ENABLE_REFCOUNT; then
  echo "[refcount-elide-ir] ALASKA_ENABLE_REFCOUNT is off; skipping."
  exit 0
fi
clang -O2 -c -emit-llvm "$SRC" -o "$BC" || exit 1
"$PFX/bin/alaska-transform" --disable-inlining "$BC" -o "$OUT" || {
  echo "[refcount-elide-ir] FAIL: alaska-transform failed"
  exit 1
}

# count <function> <callee>: calls to <callee> in <function>.
count() {
  awk -v f="$1" -v c="@$2(" '$0 ~ "^define .*@" f "\\(" { on = 1 } on && /^}/ { exit }
    on && index($0, c) { n++ } END { print n + 0 }' "${OUT%.bc}.ll"
}

BAD=0
expect() {  # expect <function> <inc: 0|some> <dec: 0|some>
  local i d
  i="$(count "$1" alaska_inc_refcount)"
  d="$(count "$1" alaska_dec_refcount)"
  local gi="some" gd="some"
  [ "$i" -eq 0 ] && gi=0
  [ "$d" -eq 0 ] && gd=0
  if [ "$gi" != "$2" ] || [ "$gd" != "$3" ]; then
    echo "[refcount-elide-ir] FAIL: $1 has $i inc and $d dec barriers, want inc $2, dec $3"
    BAD=1
  fi
}
expect rmw_inc 0 0
expect rmw_add 0 0
expect rmw_flags 0 0
expect rmw_tag 0 0
expect rmw_vec 0 0
expect rmw_lcg some some
expect rmw_mul some some
expect rmw_xor_big some some
expect rmw_add_big some some
expect rmw_and_big some some
expect rmw_shift some some
expect rmw_and_low 0 some
expect rmw_sel some some
expect rmw_vec32 some some
expect table some some
expect const_handle_shape some some
expect const_bit30 0 some
expect prng_fill some some
expect other_slot some some
expect mixed some some
expect tagged some some
expect call_between some some
expect store_between some some
expect table_arg some some
[ "$BAD" -eq 0 ] || exit 1
echo "[refcount-elide-ir] PASS: same-slot updates and provable non-handles elided, near misses counted"
