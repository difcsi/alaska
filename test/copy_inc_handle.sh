#!/usr/bin/env bash
# copy_inc_handle.sh <alaska-prefix> <source.c> <workdir>
#
# The memcpy in copy_into() of <source.c> goes to a translated handle. After
# alaska-transform its refcount scan must get that handle (a non-null third
# argument), not leave the runtime to look it up.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
BC="$WORK/copy_inc_handle.in.bc"
OUT="$WORK/copy_inc_handle.out.bc"

if ! "$PFX/bin/alaska-config" --cflags | grep -q ALASKA_ENABLE_REFCOUNT=1; then
  echo "[copy-inc-handle] no refcounting; skipping"
  exit 0
fi
export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
clang -O1 -Xclang -disable-llvm-passes $("$PFX/bin/alaska-config" --cflags) -c -emit-llvm "$SRC" -o "$BC" || exit 1
"$PFX/bin/alaska-transform" "$BC" -o "$OUT" || {
  echo "[copy-inc-handle] FAIL: alaska-transform failed"
  exit 1
}

CALLS="$(awk '/^define .*@copy_into\(/ { f = 1 } f && /^}/ { exit }
  f && /call void @alaska_inc_handles_in_range\(/' "${OUT%.bc}.ll")"
if [ -z "$CALLS" ]; then
  echo "[copy-inc-handle] FAIL: no alaska_inc_handles_in_range call in copy_into()"
  exit 1
fi
if ! echo "$CALLS" | grep -qE 'i64 [^,]+, ptr %[^ )]+\)'; then
  echo "$CALLS"
  echo "[copy-inc-handle] FAIL: copy_into() does not pass the destination's handle"
  exit 1
fi
echo "[copy-inc-handle] PASS: copy_into() passes the destination's handle"
