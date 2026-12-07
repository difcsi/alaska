#!/usr/bin/env bash
# driver_leftovers.sh <alaska-prefix> <source.c> <workdir>
#
# A driver build that succeeds leaves the program and what was asked for (-k's
# .in.ll and .out.ll, --baseline's program), nothing else: not alaska-transform's
# .ll, not --baseline's intermediates, not gclang's hidden .x.c.o and .x.c.o.bc
# in the current directory. An object compiled with -c and its .x.o.bc, which
# the link reads, are the user's and stay.
set -uo pipefail

PFX="$1"
SRC="$2"
DIR="$3/driver_leftovers"

fail() { echo "[driver-leftovers] FAIL: $*"; exit 1; }

# expect <what> <files left, sorted> <driver args...>; run in an empty directory.
expect() {
  local what="$1" want="$2"; shift 2
  rm -rf "$DIR" && mkdir -p "$DIR" || exit 1
  (cd "$DIR" && "$@") >"$DIR.log" 2>&1 || { cat "$DIR.log"; fail "$what: the driver failed"; }
  local left
  left=$(cd "$DIR" && LC_ALL=C ls -A | tr '\n' ' ')
  [ "$left" = "$want " ] || fail "$what: left $left(want $want)"
  echo "[driver-leftovers] $what: $want"
}

A="$PFX/bin/alaska"
expect "link" "out" "$A" -O3 "$SRC" -o out
expect "--baseline" "out out.base" "$A" -O3 --baseline "$SRC" -o out
expect "-k" "out out.in.ll out.out.ll" "$A" -O3 -k "$SRC" -o out
expect "-c, then link" ".x.o.bc out x.o" sh -c "'$A' -O3 -c '$SRC' -o x.o && '$A' -O3 x.o -o out"
rm -rf "$DIR" "$DIR.log"
echo "[driver-leftovers] PASS: a build leaves what was asked for"
