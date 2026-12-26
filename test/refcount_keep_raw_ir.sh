#!/usr/bin/env bash
# refcount_keep_raw_ir.sh <alaska-prefix> <source.ll> <workdir>
#
# Keep-raw on refcount builds: in <source.ll>, each keep_* function's malloc stays on
# libc and its store takes no refcount barrier; each halloc_* function's becomes a
# halloc, and in each halloc2_* function a stack object does too.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
BC="$WORK/$(basename "$SRC" .ll).in.bc"
OUT="$WORK/$(basename "$SRC" .ll).out.bc"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
if ! "$PFX/bin/alaska-config" --cflags | grep -q ALASKA_ENABLE_REFCOUNT=1; then
  echo "[refcount-keep-raw-ir] ALASKA_ENABLE_REFCOUNT is off; skipping."
  exit 0
fi
llvm-as "$SRC" -o "$BC" || exit 1
LOG="$WORK/refcount_keep_raw_ir.log"
"$PFX/bin/alaska-transform" --disable-inlining "$BC" -o "$OUT" >"$LOG" 2>&1 || {
  cat "$LOG"
  echo "[refcount-keep-raw-ir] FAIL: alaska-transform failed"
  exit 1
}

BAD=0
for F in $(grep -o '^define void @[a-z_0-9]*' "$SRC" | sed 's/.*@//'); do
  # F's mallocs, hallocs and refcount barriers.
  read -r M H R <<<"$(awk -v f="$F" '$0 ~ "^define .*@" f "\\(" { on = 1; next }
    on && /^}/ { exit }
    on && /@malloc,/ { m++ }
    on && /@halloc,/ { h++ }
    on && (/@alaska_(inc|dec)_refcount(_slot)?\(/ || /old_handle/) { r++ }
    END { print m + 0, h + 0, r + 0 }' "${OUT%.bc}.ll")"
  case "$F" in
    keep_*) WANT="1 0 0" ;;
    halloc_*) WANT="0 1 $R" ;;
    halloc2_*) WANT="0 2 $R" ;;
    *)
      echo "[refcount-keep-raw-ir] FAIL: $F is not named keep_*, halloc_* or halloc2_*"
      BAD=1
      continue
      ;;
  esac
  if [ "$M $H $R" != "$WANT" ]; then
    echo "[refcount-keep-raw-ir] FAIL: $F has $M mallocs, $H hallocs and $R barriers; want $WANT"
    BAD=1
  fi
done
[ "$BAD" -eq 0 ] || exit 1
echo "[refcount-keep-raw-ir] PASS: $(basename "$SRC"): a region stays raw only if nothing stored into it can be a handle, and takes no barrier"
