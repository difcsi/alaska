#!/usr/bin/env bash
# liballocs_queries.sh <ALASKA_ENABLE_LIBALLOCS> <alaska-prefix> <liballocs-tree> <workdir>
#
# Build test/liballocs_queries.c through liballocs' allocscc with the alaska driver as its
# compiler, so its allocation sites are typed, as pycallocs builds its fixtures: allocscc names
# alaska's allocation functions to liballocs (LIBALLOCS_ALLOC_FNS) and keeps llc from merging
# their calls. Its helper libraries come from the same file: one built the same way, one with
# the alaska driver alone. Run it under the liballocs preload; it checks itself.
set -uo pipefail

SWITCH="$1"
PFX="$2"
LA="$3"
WORK="$4"
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$HERE/liballocs_queries.c"

case "$SWITCH" in
  ON|on|1|TRUE|true|YES|yes) ;;
  *) echo "[liballocs-queries] ALASKA_ENABLE_LIBALLOCS is off; skipping."; exit 0 ;;
esac

mkdir -p "$WORK/meta" "$WORK/tmp"
export TMPDIR="$WORK/tmp"
export META_BASE="$WORK/meta"
export PATH="$(realpath "$PFX/../llvm/bin" 2>/dev/null || echo /nonexistent):$(realpath "$PFX/../gllvm/bin" 2>/dev/null || echo /nonexistent):$PFX/bin:$PATH"
export LDFLAGS="-fuse-ld=bfd"

if [ -x "$LA/lib/ocaml/bin/cilly" ]; then OCAML_PREFIX="$LA/lib/ocaml"; else OCAML_PREFIX="$LA/contrib/cil"; fi
allocscc() {
  env LIBALLOCS="$LA" LIBALLOCS_OCAML_PREFIX="$OCAML_PREFIX" \
    ALLOCSCC_CC="$PFX/bin/alaska" CC_IS_CLANG=1 \
    "LIBALLOCS_ALLOC_FNS=halloc(Z)p hcalloc(zZ)p hrealloc(pZ)p" "LIBALLOCS_FREE_FNS=hfree(P)" \
    ALASKA_LLC_FLAGS=--enable-tail-merge=false \
    "$LA/tools/lang/c/bin/allocscc" -std=gnu11 -g "$@"
}

# The transform's escape notes go to stderr; keep them in a log, shown on failure.
build() {
  local log="$WORK/build.log"
  "$@" >>"$log" 2>&1 || { cat "$log"; echo "[liballocs-queries] FAIL: build: $*"; exit 1; }
}
rm -f "$WORK/build.log"
build "$PFX/bin/alaska" -O2 -g -shared -fPIC -DLQ_UNTYPED "$SRC" -o "$WORK/liblq_untyped.so"
build allocscc -O2 -shared -fPIC -DLQ_CTOR "$SRC" -o "$WORK/liblq_ctor.so"
build allocscc -O2 "$SRC" -o "$WORK/liballocs_queries" \
  -L"$WORK" -llq_untyped -llq_ctor -Wl,-rpath,"$WORK"

timeout 600 env LD_PRELOAD="$LA/lib/liballocs_preload.so" "$WORK/liballocs_queries" 2>"$WORK/run.stderr"
rc=$?
if [ $rc -eq 124 ]; then
  tail -n 40 "$WORK/run.stderr"
  echo "[liballocs-queries] FAIL: timed out after 600 s"
elif [ $rc -ne 0 ]; then
  tail -n 40 "$WORK/run.stderr"
  echo "[liballocs-queries] FAIL: exit $rc"
fi
exit $rc
