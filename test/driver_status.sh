#!/usr/bin/env bash
# driver_status.sh <alaska-prefix> <source.c> <workdir>
#
# A step of the alaska driver that fails (here llc, given a flag it does not
# know; the final link; the compile) must fail the
# driver and leave no untransformed program at the output path (make would take
# it as up to date), with --baseline too.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
OUT="$WORK/driver_status"
TMP="$(mktemp -d "$WORK/driver_status_tmp.XXXXXX")"

fail() { echo "[driver-status] FAIL: $*"; exit 1; }

# expect_failure <what> <env...> -- <driver args...>
expect_failure() {
  local what="$1"; shift
  local -a env=()
  while [ "$1" != "--" ]; do env+=("$1"); shift; done; shift
  rm -f "$OUT" "$OUT.base"
  env TMPDIR="$TMP" "${env[@]}" "$PFX/bin/alaska" "$@" -o "$OUT" >"$TMP/log" 2>&1
  local rc=$?
  [ "$rc" -ne 0 ] || { cat "$TMP/log"; fail "$what: the driver exited 0"; }
  [ ! -e "$OUT" ] || fail "$what: a program was left at the output path"
  [ ! -e "$OUT.base" ] || fail "$what: a baseline program was left"
  rm -f "$TMP/log"
  [ -z "$(ls -A "$WORK" | grep '^driver_status\.' )" ] || fail "$what: left $(ls -A "$WORK" | grep '^driver_status\.')"
  echo "[driver-status] $what: exit $rc, nothing left"
}

expect_failure "bad llc flag" ALASKA_LLC_FLAGS=--no-such-llc-flag -- -O3 "$SRC"
expect_failure "bad llc flag, --baseline" ALASKA_LLC_FLAGS=--no-such-llc-flag -- -O3 --baseline "$SRC"
expect_failure "failed final link" ALASKA_CLANG=false -- -O3 "$SRC"
expect_failure "failed final link, --baseline" ALASKA_CLANG=false -- -O3 --baseline "$SRC"
BROKEN="$WORK/driver_status_broken.c"
echo 'int main(void) { return no_such_name; }' >"$BROKEN"
expect_failure "compile error" -- -O3 "$BROKEN"
rm -f "$BROKEN"

[ -z "$(ls -A "$TMP")" ] || fail "temporary files left behind: $(ls -A "$TMP")"
rmdir "$TMP"
echo "[driver-status] PASS: a failed step fails the driver"
