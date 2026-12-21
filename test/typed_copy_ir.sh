#!/usr/bin/env bash
# typed_copy_ir.sh <alaska-prefix> [<workdir>]
#
# Under the typed free (ALASKA_REFCOUNT_FREE_TYPED), a byte copy into the heap increments the
# handles it copies with the module's own scan, as ever, and decrements the destination's old
# words by its object's type, in the runtime: in copy() below, __alaska_inc_copied_handles, then
# __alaska_typed_dec_handles_in_range(dst, len), then the memcpy. That one, the module's, tests
# the destination's grid words against the handle prefilter and calls the runtime's
# alaska_typed_dec_handles_in_range(dst, len) only if one passes; the module defines no
# __alaska_dec_handles_in_range. Skips unless the prefix's alaska-config lists the typed free.
set -uo pipefail

PFX="$1"
WORK="${2:-$(mktemp -d)}"
mkdir -p "$WORK"
SRC="$WORK/typed_copy_ir.c"
BC="$WORK/typed_copy_ir.in.bc"
OUT="$WORK/typed_copy_ir.out.bc"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
CFLAGS="$("$PFX/bin/alaska-config" --cflags)" || exit 1
if ! grep -q ALASKA_REFCOUNT_FREE_TYPED=1 <<<"$CFLAGS"; then
  echo "[typed-copy-ir] ALASKA_REFCOUNT_FREE is not typed: skipping."
  exit 0
fi
cat >"$SRC" <<'EOF'
#include <stdlib.h>
#include <string.h>
struct s { long x; void *p; };
volatile long bytes = sizeof(struct s);
struct s *keep;
__attribute__((noinline)) void copy(struct s *d, struct s *s, long n) { memcpy(d, s, n); }
int main(void) {
  struct s *a = malloc(sizeof *a), *b = malloc(sizeof *b);
  a->p = malloc(8);
  copy(b, a, bytes);
  keep = b;
  return 0;
}
EOF
clang -O1 -Xclang -disable-llvm-passes $CFLAGS -c -emit-llvm "$SRC" -o "$BC" || exit 1
"$PFX/bin/alaska-transform" --disable-inlining "$BC" -o "$OUT" || {
  echo "[typed-copy-ir] FAIL: alaska-transform failed"
  exit 1
}
LL="${OUT%.bc}.ll"

# The events in copy(), in order: I(nc source), T(yped dec destination, the module's
# prefilter), R(untime's typed dec called straight), D(ec destination by the module's scan),
# M(emcpy).
SEQ="$(awk '/^define .*@copy\(/ { f = 1 } f && /^}/ { exit }
  f && /@__alaska_inc_copied_handles\(/ { printf "I" }
  f && /@__alaska_typed_dec_handles_in_range\(/ { printf "T" }
  f && /@alaska_typed_dec_handles_in_range\(/ { printf "R" }
  f && /@__alaska_dec_handles_in_range\(/ { printf "D" }
  f && /@llvm\.memcpy/ { printf "M" }' "$LL")"
BAD=0
if [ "$SEQ" != "ITM" ]; then
  echo "[typed-copy-ir] FAIL: copy() barrier sequence is '$SEQ', want ITM"
  BAD=1
fi
L="$(awk '/^define .*@copy\(/ { f = 1 } f && /^}/ { exit } f' "$LL")"
DSTARG="$(grep -o '@llvm\.memcpy[^(]*(ptr [^%]*%[^,]*' <<<"$L" | sed 's/.*(ptr [^%]*//')"
if [ -z "$DSTARG" ] || ! grep -q "@__alaska_typed_dec_handles_in_range(ptr $DSTARG, i64 " <<<"$L"; then
  echo "[typed-copy-ir] FAIL: the typed decrement does not take the memcpy's destination ($DSTARG)"
  BAD=1
fi
# The prefilter: a load of a destination word, its and with the prefilter mask, a compare, and
# the runtime's decrement of the whole range, passing on its own arguments.
P="$(awk '/^define internal void @__alaska_typed_dec_handles_in_range\(/ { f = 1 } f && /^}/ { exit } f' "$LL")"
if ! grep -q 'load i64' <<<"$P" || ! grep -qE 'icmp eq i64 %[^,]+, -9223372036854775808' <<<"$P" ||
   ! grep -qE 'call void @alaska_typed_dec_handles_in_range\(ptr %0, i64 %1\)' <<<"$P"; then
  echo "[typed-copy-ir] FAIL: __alaska_typed_dec_handles_in_range is not the prefilter calling the runtime:"
  echo "$P"
  BAD=1
fi
if grep -q '^define .*@__alaska_dec_handles_in_range(' "$LL"; then
  echo "[typed-copy-ir] FAIL: the module defines __alaska_dec_handles_in_range"
  BAD=1
fi
[ "$BAD" -eq 0 ] || exit 1
echo "[typed-copy-ir] PASS: source inc'd by the module, destination dec'd by type, then the copy"
