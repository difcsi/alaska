#!/usr/bin/env bash
# shared_tls.sh <alaska-prefix> <workdir>
#
# Build test/shared_tls_lib.c into a shared library and test/shared_tls.c against it,
# -O0 and -O3, with <prefix>/bin/alaska, and run the program with the library loaded
# at start and by dlopen. The program checks itself. In the library, the calls that find
# the variables must come before the first translation, as a barrier can stop a thread there.
set -euo pipefail

A="$1/bin/alaska"
WORK="$2"
HERE="$(cd "$(dirname "$0")" && pwd)"

export PATH="$(realpath "$1/../llvm/bin"):$(realpath "$1/../gllvm/bin"):$PATH"
export LDFLAGS="-fuse-ld=bfd ${LDFLAGS:-}"
for opt in -O0 -O3; do
  "$A" $opt -k -fPIC -shared "$HERE/shared_tls_lib.c" -o "$WORK/libshared_tls.so"
  awk '/^define .*@shared_tls_bump\(/ { f = 1 } f && / br / { b = 1 } f && /^}/ { exit }
    f && /threadlocal.address/ { n++; if (b) bad = 1 } END { exit bad || n != 4 }' "$WORK/libshared_tls.so.out.ll" ||
    { echo "FAIL: a thread-local variable's address is found after a translation"; exit 1; }
  "$A" $opt "$HERE/shared_tls.c" -Wl,--no-as-needed "$WORK/libshared_tls.so" -Wl,-rpath,"$WORK" -o "$WORK/shared_tls_start"
  "$A" $opt "$HERE/shared_tls.c" -Wl,--export-dynamic -o "$WORK/shared_tls_dlopen"
  timeout -s KILL 60 "$WORK/shared_tls_start"
  timeout -s KILL 60 "$WORK/shared_tls_dlopen" "$WORK/libshared_tls.so"
done
