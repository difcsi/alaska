#!/usr/bin/env bash
# refcount_free_config.sh <src-dir> <workdir>
#
# ALASKA_REFCOUNT_FREE: each bad combination must fail the configure with its own
# message. The checks come before the liballocs tree is looked at, so no liballocs is needed.
set -uo pipefail

SRC="$1"
WORK="$2"
fail=0

expect() {  # expect <message> <cmake -D...>...
  local msg="$1"; shift
  local d; d="$(mktemp -d "$WORK/refcount_free_config.XXXXXX")"
  local out
  if out="$(cmake -S "$SRC" -B "$d" "$@" 2>&1)"; then
    echo "[refcount_free_config] FAIL: configure with $* succeeded"; fail=1
  elif ! grep -qF -- "$msg" <<<"$out"; then
    echo "[refcount_free_config] FAIL: configure with $* did not say '$msg'"; fail=1
  fi
  rm -rf "$d"
}

expect "ALASKA_REFCOUNT_FREE=typed needs ALASKA_ENABLE_LIBALLOCS=ON" \
  -DALASKA_REFCOUNT_FREE=typed
expect "ALASKA_REFCOUNT_FREE=typed needs ALASKA_REFCOUNT_STORE_DESIGN=tbaa" \
  -DALASKA_REFCOUNT_FREE=typed -DALASKA_ENABLE_LIBALLOCS=ON -DALASKA_REFCOUNT_STORE_DESIGN=pointer
expect "ALASKA_REFCOUNT_FREE must be conservative or typed" \
  -DALASKA_REFCOUNT_FREE=bogus

[ $fail = 0 ] && echo "[refcount_free_config] OK"
exit $fail
