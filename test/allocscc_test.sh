#!/usr/bin/env bash
# allocscc_test.sh <ALASKA_ENABLE_LIBALLOCS> <alaska-prefix> <liballocs-tree> <workdir> <source.c>
#                  [--untyped-lib <lib.c>] [--no-preload] [--stderr-once <ERE>]...
#                  [--stderr-once-unless <stdout-ERE> <ERE>]...
#
# Build <source.c> through liballocs' allocscc with the alaska driver as its compiler, as
# test/liballocs_queries.sh does, so its allocation sites are typed, and run it under the
# liballocs preload; it checks itself and its status is ours. --no-preload runs it without the
# preload, with `no-preload` as its argument, so it knows. --stderr-once: exactly one line of
# its stderr matches the extended regex, whole. --stderr-once-unless: so too, unless a line of
# its stdout matches <stdout-ERE>, whole (the program skipped the check that warns): then that
# check is skipped, and says so.
# --untyped-lib builds <lib.c> with -DUNTYPED_LIB and the alaska driver alone, so liballocs
# knows none of its sites, as libuntyped.so, which the program is linked against.
# Messages are tagged with the source's name, typed_sites.c as [typed-sites].
set -uo pipefail

SWITCH="$1"
PFX="$2"
LA="$3"
WORK="$4"
SRC="$5"
shift 5
LIB=
PRELOAD=1
ONCE=()
UNLESS=()
while [ $# -gt 0 ]; do
  case "$1" in
    --untyped-lib) LIB="$2"; shift 2 ;;
    --no-preload) PRELOAD=; shift ;;
    --stderr-once) ONCE+=("$2"); shift 2 ;;
    --stderr-once-unless) UNLESS+=("$2" "$3"); shift 3 ;;
    *) echo "allocscc_test.sh: unknown option $1"; exit 2 ;;
  esac
done
NAME="$(basename "$SRC" .c)"
NAME="${NAME//_/-}"

case "$SWITCH" in
  ON|on|1|TRUE|true|YES|yes) ;;
  *) echo "[$NAME] ALASKA_ENABLE_LIBALLOCS is off: skipping."; exit 0 ;;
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
  "$@" >>"$log" 2>&1 || { cat "$log"; echo "[$NAME] FAIL: build: $*"; exit 1; }
}
rm -f "$WORK/build.log"
LINK=()
if [ -n "$LIB" ]; then
  build "$PFX/bin/alaska" -O2 -g -shared -fPIC -DUNTYPED_LIB "$LIB" -o "$WORK/libuntyped.so"
  LINK=(-L"$WORK" -luntyped -Wl,-rpath,"$WORK")
fi
build allocscc -O2 "$SRC" -o "$WORK/$NAME" "${LINK[@]}"

RUN=(env LD_PRELOAD="$LA/lib/liballocs_preload.so" "$WORK/$NAME")
[ -z "$PRELOAD" ] && RUN=(env "$WORK/$NAME" no-preload)
timeout 600 "${RUN[@]}" 2>"$WORK/run.stderr" | tee "$WORK/run.stdout"
rc=${PIPESTATUS[0]}
if [ $rc -eq 124 ]; then
  tail -n 40 "$WORK/run.stderr"
  echo "[$NAME] FAIL: timed out after 600 s"
elif [ $rc -ne 0 ]; then
  tail -n 40 "$WORK/run.stderr"
  echo "[$NAME] FAIL: exit $rc"
else
  for ((i = 0; i < ${#UNLESS[@]}; i += 2)); do
    if grep -qEx -- "${UNLESS[i]}" "$WORK/run.stdout"; then
      echo "[$NAME] stdout matches '${UNLESS[i]}': skipping the check of '${UNLESS[i + 1]}'"
    else
      ONCE+=("${UNLESS[i + 1]}")
    fi
  done
  for re in "${ONCE[@]}"; do
    n=$(grep -cEx -- "$re" "$WORK/run.stderr")
    [ "$n" = 1 ] && continue
    echo "[$NAME] FAIL: $n stderr lines match '$re', want 1"
    rc=1
  done
  [ $rc -ne 0 ] && tail -n 40 "$WORK/run.stderr"
fi
exit $rc
