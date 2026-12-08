#!/usr/bin/env bash
# refcount_mark_ir.sh <alaska-prefix> <source.c> <workdir>
#
# The refcount barriers go in before -O3, as markers, and come out as barriers: in
# <source.c>, alaska-refcount-mark marks copy_loop's pointer store, box_copy's
# struct copy field by field (its !tbaa.struct) and bytes_copy's memcpy whole; after
# it and -O3 (as the driver runs them) copy_loop's markers are vectorised beside its
# vector store, box_copy's follows an integer store, and clear_free's store before
# its free is still there; alaska-transform lowers them all to alaska_inc_refcount /
# alaska_dec_refcount and the copy scans.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
IN="$WORK/refcount_mark_ir.in.bc"
MARKED="$WORK/refcount_mark_ir.marked"
O3="$WORK/refcount_mark_ir.o3"
OUT="$WORK/refcount_mark_ir.out.bc"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
if ! "$PFX/bin/alaska-config" --cflags | grep -q ALASKA_ENABLE_REFCOUNT=1; then
  echo "[refcount-mark-ir] ALASKA_ENABLE_REFCOUNT is off; skipping."
  exit 0
fi
fail() {
  echo "[refcount-mark-ir] FAIL: $*"
  exit 1
}
# The body of function $1 in file $2.
body() { awk -v f="$1" '$0 ~ "^define .*@" f "\\(" { p = 1 } p && /^}/ { exit } p' "$2"; }

clang -O1 -Xclang -disable-llvm-passes $("$PFX/bin/alaska-config" --cflags) -c -emit-llvm "$SRC" -o "$IN" || exit 1
PLUGIN="--load-pass-plugin=$PFX/lib/Alaska.so"
opt "$PLUGIN" -passes=alaska-refcount-mark "$IN" -S -o "$MARKED.ll" || fail "alaska-refcount-mark failed"
opt "$PLUGIN" '-passes=alaska-refcount-mark,default<O3>' "$IN" -o "$O3.bc" || fail "mark + -O3 failed"
llvm-dis "$O3.bc" -o "$O3.ll"
"$PFX/bin/alaska-transform" --disable-inlining "$O3.bc" -o "$OUT" || fail "alaska-transform failed"
LL="${OUT%.bc}.ll"

body copy_loop "$MARKED.ll" | grep -q '@alaska\.rc\.store(' || fail "copy_loop's store is not marked"
body box_copy "$MARKED.ll" | grep -q '@alaska\.rc\.field(' || fail "box_copy's pointer field is not marked"
body box_copy "$MARKED.ll" | grep -q '@alaska\.rc\.copy(' && fail "box_copy is marked as a byte copy"
body bytes_copy "$MARKED.ll" | grep -q '@alaska\.rc\.copy(' || fail "bytes_copy's memcpy is not marked"

body copy_loop "$O3.ll" | grep -q 'store <[0-9]* x ptr>' || fail "copy_loop is not vectorised"
body copy_loop "$O3.ll" | grep -q '@alaska\.rc\.store\.v[0-9]*(' || fail "copy_loop's markers are not vectorised"
body box_copy "$O3.ll" | grep -q 'store i64' || fail "box_copy's copy is not an integer store after -O3"
body box_copy "$O3.ll" | grep -q '@alaska\.rc\.field(' || fail "box_copy's marker did not survive -O3"
body clear_free "$O3.ll" | grep -q 'store ptr null' || fail "clear_free's store before the free was dropped"

grep -q '@alaska\.rc\.' "$LL" && fail "markers are left after alaska-transform"
for f in copy_loop box_copy; do
  body $f "$LL" | grep -q '@alaska_inc_refcount(' || fail "$f has no alaska_inc_refcount"
  body $f "$LL" | grep -q '@alaska_dec_refcount(' || fail "$f has no alaska_dec_refcount"
done
body bytes_copy "$LL" | grep -q '@__alaska_inc_copied_handles(' || fail "bytes_copy has no copy scan"
echo "[refcount-mark-ir] PASS: marked before -O3, vectorised and integer copies lowered to barriers"
