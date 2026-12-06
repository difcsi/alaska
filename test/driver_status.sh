#!/usr/bin/env bash
# driver_status.sh <alaska-prefix> <source.c> <workdir>
#
# A step of the alaska driver that fails (llc, given a flag it does not know;
# the final link) must fail the driver and leave no program at the output path
# (the first link's untransformed one, make would take as up to date), with
# --baseline too.
set -uo pipefail

PFX="$1"
SRC="$2"
WORK="$3"
OUT="$WORK/driver_status"

fail() { echo "[driver-status] FAIL: $*"; exit 1; }

# expect_failure <what> <env...> -- <driver args...>
expect_failure() {
  local what="$1"; shift
  local -a env=()
  while [ "$1" != "--" ]; do env+=("$1"); shift; done; shift
  rm -f "$OUT" "$OUT".*
  env "${env[@]}" "$PFX/bin/alaska" "$@" -o "$OUT" >"$WORK/driver_status_log" 2>&1
  local rc=$?
  [ "$rc" -ne 0 ] || { cat "$WORK/driver_status_log"; fail "$what: the driver exited 0"; }
  local left
  left=$(cd "$WORK" && ls -A | grep '^driver_status\.\|^driver_status$')
  [ -z "$left" ] || fail "$what: left $left"
  echo "[driver-status] $what: exit $rc, nothing left"
}

expect_failure "bad llc flag" ALASKA_LLC_FLAGS=--no-such-llc-flag -- -O3 "$SRC"
expect_failure "bad llc flag, --baseline" ALASKA_LLC_FLAGS=--no-such-llc-flag -- -O3 --baseline "$SRC"
expect_failure "failed final link" ALASKA_CLANG=false -- -O3 "$SRC"
expect_failure "failed final link, --baseline" ALASKA_CLANG=false -- -O3 --baseline "$SRC"
rm -f "$WORK/driver_status_log"
echo "[driver-status] PASS: a failed step fails the driver"
