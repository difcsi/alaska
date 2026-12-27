#!/usr/bin/env bash
# liballocs_build_key.sh <workdir>
#
# tools/liballocs.sh build on a stub liballocs tree, whose make only counts its runs: built once,
# built again after an edit, and refused, with git's error and ours, when git cannot say what the
# tree is made of (no repository of its own, one git does not trust): its key would not change
# with an edit, which would then never be built. Needs no liballocs.
set -uo pipefail

TOOL="$(cd "$(dirname "$0")/.." && pwd)/tools/liballocs.sh"
WORK="$1"
rm -rf "$WORK"
mkdir -p "$WORK/la/contrib/libsystrap"
WORK="$(cd "$WORK" && pwd)"
LA="$WORK/la"
failed=0

touch "$LA/contrib/libsystrap/Makefile" "$LA/contrib/env.sh" "$LA/configure" "$LA/config.status" "$LA/src.c"
printf 'all:\n' > "$LA/contrib/Makefile"
printf 'all:\n\tmkdir -p lib && touch lib/liballocs_preload.so && echo >> ../runs\n' > "$LA/Makefile"
g() { git -C "$LA" -c user.name=test -c user.email=test@example.com -c commit.gpgsign=false "$@"; }
{ g init -q && g add . && g commit -qm stub; } || { echo "[liballocs-build-key] FAIL: git"; exit 1; }

runs() { if [ -f "$WORK/runs" ]; then wc -l < "$WORK/runs"; else echo 0; fi; }
build() { "$@" bash "$TOOL" build "$LA" >"$WORK/log" 2>&1; }

# <form> <want: built or refused> <runs> <command prefix>
check() {
  local form="$1" want="$2" n="$3" got=built
  shift 3
  build "$@" || got=refused
  if [ $got = refused ] && ! grep -q "^liballocs: .*git" "$WORK/log"; then got="failed without saying why"; fi
  if [ "$got" = "$want" ] && [ "$(runs)" -eq "$n" ]; then
    echo "[liballocs-build-key] PASS: $form"
  else
    echo "[liballocs-build-key] FAIL: $form: $got after $(runs) runs of make (want $want, $n)"
    cat "$WORK/log"
    failed=1
  fi
}

check "a new tree is built" built 1 env
check "a built tree is not built again" built 1 env
echo edit >> "$LA/src.c"
check "an edited tree is built again" built 2 env
# Without this machine's git configuration, which may trust them all (the CI image's does).
check "a repository of another owner is refused" refused 2 env GIT_TEST_ASSUME_DIFFERENT_OWNER=1 \
  GIT_CONFIG_SYSTEM=/dev/null GIT_CONFIG_GLOBAL=/dev/null
rm -rf "$LA/.git"
check "a tree without a repository of its own is refused" refused 2 env
exit $failed
