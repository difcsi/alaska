#!/usr/bin/env bash
# refcount_copy_ir.sh <alaska-prefix> <source.c> <workdir>
#
# A byte copy is counted before it is made, its ends held past it: in copy() of
# <source.c>, the source words landing on the destination are inc'd, then the
# destination's old words dec'd, then the memcpy runs, then both ends' handles are
# kept live (an empty asm use).
# Counting after the copy, from the destination's translation alone, left the
# destination object free to be reclaimed under the scan.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
BC="$WORK/refcount_copy_ir.in.bc"
OUT="$WORK/refcount_copy_ir.out.bc"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
if ! "$PFX/bin/alaska-config" --cflags | grep -q ALASKA_ENABLE_REFCOUNT; then
  echo "[refcount-copy-ir] ALASKA_ENABLE_REFCOUNT is off; skipping."
  exit 0
fi
clang -O1 -Xclang -disable-llvm-passes -c -emit-llvm "$SRC" -o "$BC" || exit 1
"$PFX/bin/alaska-transform" --disable-inlining "$BC" -o "$OUT" || {
  echo "[refcount-copy-ir] FAIL: alaska-transform failed"
  exit 1
}

# ALASKA_REFCOUNT_FREE=counted: one call does both.
if "$PFX/bin/alaska-config" --cflags | grep -q ALASKA_REFCOUNT_COUNTED=1; then
  sed -i -E 's/call void @alaska_count_copy(\(ptr [^,]*), (ptr [^,]*), (.*)/call void @__alaska_inc_copied_handles\1, \2, \3\n  call void @__alaska_dec_handles_in_range\1, \3/' "${OUT%.bc}.ll"
fi

# The events in copy(), in order: I(nc source), D(ec destination), M(emcpy), K(eep).
SEQ="$(awk '/^define .*@copy\(/ { f = 1 } f && /^}/ { exit }
  f && /@__alaska_inc_copied_handles\(/ { printf "I" }
  f && /@__alaska_dec_handles_in_range\(/ { printf "D" }
  f && /@llvm\.memcpy/ { printf "M" }
  f && /asm sideeffect ""/ { printf "K" }' "${OUT%.bc}.ll")"
if [ "$SEQ" != "IDMKK" ]; then
  echo "[refcount-copy-ir] FAIL: copy() barrier sequence is '$SEQ', want IDMKK"
  exit 1
fi
# The inc scans the memcpy's source, the dec its destination.
L="$(awk '/^define .*@copy\(/ { f = 1 } f && /^}/ { exit } f' "${OUT%.bc}.ll")"
SRCARG="$(grep -o '@llvm\.memcpy[^(]*(ptr [^%]*%[^,]*, ptr [^%]*%[^,]*' <<<"$L" | sed 's/.*, ptr [^%]*//')"
DSTARG="$(grep -o '@llvm\.memcpy[^(]*(ptr [^%]*%[^,]*' <<<"$L" | sed 's/.*(ptr [^%]*//')"
if ! grep -q "@__alaska_inc_copied_handles(ptr $DSTARG, ptr $SRCARG," <<<"$L" ||
   ! grep -q "@__alaska_dec_handles_in_range(ptr $DSTARG," <<<"$L"; then
  echo "[refcount-copy-ir] FAIL: the inc does not scan the source ($SRCARG) or the dec the destination ($DSTARG)"
  exit 1
fi
echo "[refcount-copy-ir] PASS: source inc'd, destination dec'd, copy, ends kept live"
