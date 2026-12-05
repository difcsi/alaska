#!/usr/bin/env bash
# computed_goto.sh <alaska-prefix> <source.c> <workdir>
#
# The latch of run() in <source.c> ends in an indirectbr. After alaska-transform
# that block must poll (a statepoint of alaska_barrier_poll) before the branch.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
BC="$WORK/computed_goto.in.bc"
OUT="$WORK/computed_goto.out.bc"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
clang -O1 -Xclang -disable-llvm-passes -c -emit-llvm "$SRC" -o "$BC" || exit 1
"$PFX/bin/alaska-transform" "$BC" -o "$OUT" || {
  echo "[computed-goto] FAIL: alaska-transform failed"
  exit 1
}

# Each indirectbr in run() must have a poll earlier in its own block.
if ! awk '/^define .*@run\(/ { f = 1 } f && /^}/ { exit }
  f && /^[^ ;].*:/ { poll = 0 }
  f && /alaska_barrier_poll/ { poll = 1 }
  f && /indirectbr/ { n++; if (!poll) bad++ }
  END { exit !(n > 0 && !bad) }' "${OUT%.bc}.ll"; then
  echo "[computed-goto] FAIL: no safepoint poll in the indirectbr latch of run()"
  exit 1
fi
echo "[computed-goto] PASS: indirectbr latch polls"
