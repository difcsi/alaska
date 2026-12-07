#!/usr/bin/env bash
# transform_status.sh <alaska-prefix> <workdir>
#
# alaska-transform must exit non-zero when a step fails, and so must the alaska
# driver: a non-bitcode input, and a program that defines a runtime name
# (__alaska_signal, which llvm-link refuses to link twice).
set -uo pipefail

PFX="$1"
WORK="$2"
export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
fail=0

echo "not bitcode" > "$WORK/status_junk.bc"
if "$PFX/bin/alaska-transform" "$WORK/status_junk.bc" -o "$WORK/status_junk.out.bc" 2>/dev/null; then
  echo "[transform-status] FAIL: alaska-transform took a non-bitcode input"
  fail=1
fi

printf 'void __alaska_signal(void) {}\nint main(void) { return 0; }\n' > "$WORK/status_own.c"
clang -O1 -Xclang -disable-llvm-passes -c -emit-llvm "$WORK/status_own.c" -o "$WORK/status_own.bc" || exit 1
if "$PFX/bin/alaska-transform" "$WORK/status_own.bc" -o "$WORK/status_own.out.bc" 2>/dev/null; then
  echo "[transform-status] FAIL: alaska-transform linked a second __alaska_signal"
  fail=1
fi
if LDFLAGS="-fuse-ld=bfd ${LDFLAGS:-}" "$PFX/bin/alaska" "$WORK/status_own.c" -o "$WORK/status_own" >/dev/null 2>&1; then
  echo "[transform-status] FAIL: alaska built a program alaska-transform refused"
  fail=1
fi

[ $fail = 0 ] && echo "[transform-status] PASS: failed steps fail"
exit $fail
