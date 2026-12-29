#!/usr/bin/env bash
# whole_pointers_ir.sh <alaska-prefix> <source.ll> <workdir>
set -uo pipefail

PFX="$1"
SRC="$2"
OUT="$3/whole_pointers_ir.out.ll"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
if ! "$PFX/bin/alaska-config" --cflags | grep -q ALASKA_ENABLE_REFCOUNT=1; then
  echo "[whole-pointers-ir] ALASKA_ENABLE_REFCOUNT is off; skipping."
  exit 0
fi
opt --load-pass-plugin="$PFX/lib/Alaska.so" --passes=alaska-whole-pointers -S "$SRC" -o "$OUT" || exit 1

BAD=0
for F in $(grep -o '^define void @[a-z_]*' "$SRC" | sed 's/.*@//'); do
  N="$(awk -v f="$F" '$0 ~ "^define .*@" f "\\(" { on = 1 } on && /^}/ { exit }
    on && /store ptr/ { n++ } END { print n + 0 }' "$OUT")"
  case "$F" in whole_*) WANT=1 ;; *) WANT=0 ;; esac
  if [ "$N" != "$WANT" ]; then
    echo "[whole-pointers-ir] FAIL: $F copies $N words as pointers, want $WANT"
    BAD=1
  fi
done
[ "$BAD" -eq 0 ] || exit 1
echo "[whole-pointers-ir] PASS"
