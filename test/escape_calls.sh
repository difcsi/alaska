#!/usr/bin/env bash
# escape_calls.sh <alaska-prefix> <driver> <source> <workdir> [args...]
#
# Build test/escape_lib.c with plain cc into a library alaska never sees, build
# <source> against it with <prefix>/bin/<driver> (alaska or alaska++), run it
# with [args...]. The program checks itself.
set -uo pipefail

PFX="$1"
DRIVER="$2"
SRC="$3"
WORK="$4"
shift 4
NAME="$(basename "${SRC%.*}")"
HERE="$(cd "$(dirname "$0")" && pwd)"

export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$(realpath "$PFX/../gllvm/bin" 2>/dev/null || echo /nonexistent):$PATH"
cc -O2 -shared -fPIC "$HERE/escape_lib.c" -o "$WORK/libescape_lib.so" || exit 1
LDFLAGS="-fuse-ld=bfd $WORK/libescape_lib.so -Wl,-rpath,$WORK ${LDFLAGS:-}" \
  "$PFX/bin/$DRIVER" -O3 -I"$HERE" "$SRC" -o "$WORK/$NAME" || exit 1
"$WORK/$NAME" "$@"
