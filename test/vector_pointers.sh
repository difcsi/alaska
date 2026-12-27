#!/usr/bin/env bash
# vector_pointers.sh <alaska-prefix> <vector_pointers.bc> <workdir>
#
# Which gathers and scatters of vector_pointers.ll alaska-transform leaves whole: those on a
# global or stack array that store no handle, but under --stack-promote none on a stack array.
set -uo pipefail

PFX="$1"
BC="$2"
OUT="$3/vector_pointers.out.bc"

check() {
  local want="$1" got
  shift
  "$PFX/bin/alaska-transform" "$@" "$BC" -o "$OUT" || {
    echo "[vector_pointers] FAIL: alaska-transform $* failed"
    exit 1
  }
  got=$(awk '/^define / { match($0, /@[^(]*/); f = substr($0, RSTART + 1, RLENGTH - 1) }
    /call .*@llvm\.(masked|vp)\.(gather|scatter)/ { print f }' "${OUT%.bc}.ll" | sort | xargs)
  if [ "$got" != "$want" ]; then
    echo "[vector_pointers] FAIL: alaska-transform $* left whole: $got; not: $want"
    exit 1
  fi
}

globals="gather_global gather_global_expr gather_global_handles"
scatters="scatter_global scatter_global_int"
check "$globals gather_stack gather_stack_handles $scatters"
check "$globals $scatters" --stack-promote
echo "[vector_pointers] PASS: gathers and scatters without handles stay whole"
