#!/usr/bin/env bash
# liballocs for ALASKA_ENABLE_LIBALLOCS, from the commit the contrib/liballocs submodule pins.
#
#   tools/liballocs.sh init [dir]        check it out (default: the submodule itself; another dir
#                                        gets a clone of its own at the same commit), with all of
#                                        liballocs' own submodules
#   tools/liballocs.sh build <dir> [jobs]  build it in place, unless it is built from what it has
#
# liballocs' .gitmodules name stephenrkell's repositories, which lack the commits difcsi's forks
# pin: those are fetched from difcsi, except the four that have no fork. libsystrap's musl comes
# from git.musl-libc.org, or from wherever your git config redirects it (the CI image redirects
# it to a local mirror).
# CMake runs `build` (target liballocs-build); CI hashes this file into its key for a kept build.
set -e
top=$(cd "$(dirname "$0")/.." && pwd)
S=https://github.com/stephenrkell

fork_urls() {
  local a=(-c url.https://github.com/difcsi/.insteadOf=$S/)
  for r in libx86emulate libantlr3cxx libcxxgen libcxxfileno; do a+=(-c url.$S/$r.insteadOf=$S/$r); done
  echo "${a[@]}"
}

# The tracked files that liballocs' build rewrites, on the lines that have them.
built=('allocsld/*.os' 'allocsld/*.map' include/uniqtype.h include/uniqtype-defs.h tools/dumpsyscalls tools/frametypes2 tools/noopgen)

init() {
  local dir=${1:-$top/contrib/liballocs} pin
  pin=$(git -C "$top" rev-parse :contrib/liballocs)
  if [ "$(realpath -m "$dir")" = "$top/contrib/liballocs" ]; then
    git -C "$top" -c submodule.recurse=false submodule update -q --init contrib/liballocs
  else
    # Not checked out again at the same commit: that would put back the tracked files its build
    # rewrote (tools/dumpsyscalls, ...), newer than their objects, so make would keep them stale.
    local f=
    [ -d "$dir/.git" ] || { git clone -q --no-checkout https://github.com/difcsi/liballocs.git "$dir"; f=-f; }
    git -C "$dir" cat-file -e "$pin^{commit}" 2>/dev/null || git -C "$dir" fetch -q origin "$pin"
    if [ -n "$f" ] || [ "$(git -C "$dir" rev-parse HEAD)" != "$pin" ]; then
      # Rewritten, they would keep git from checking out another commit.
      [ -n "$f" ] || git -C "$dir" ls-files -z -m -- "${built[@]}" | xargs -0r git -C "$dir" checkout -q --
      git -C "$dir" -c submodule.recurse=false checkout -q $f --detach "$pin"
    fi
  fi
  git -C "$dir" submodule sync -q --recursive
  # shellcheck disable=SC2046
  git -C "$dir" $(fork_urls) submodule update -q --init --recursive --jobs 8
  echo "liballocs: $dir at $(git -C "$dir" rev-parse --short HEAD)"
}

# What the tree is built from: its commit, its submodules' and its own edits (not the submodules'),
# less the tracked files its build rewrites.
source_key() {
  local src
  # Without all of it the key would miss edits: no key then. A prefix: the repository is not the tree's own.
  src=$([ -z "$(git rev-parse --show-prefix)" ] && git rev-parse HEAD &&
    git submodule foreach -q --recursive 'h=$(git rev-parse HEAD) && echo "$displaypath $h"' &&
    git diff --ignore-submodules=all HEAD -- . "${built[@]/#/:!}") || {
    echo "liballocs: git cannot tell what $PWD is built from, so its edits would go unnoticed." \
      "Fix: make it a git checkout of its own that git trusts (safe.directory), or set ALASKA_LIBALLOCS_PREFIX to a built tree" >&2
    return 1
  }
  sha256sum <<<"$src" | cut -d' ' -f1
}

build() {
  local dir=${1:?build <dir> [jobs]} jobs=${2:-8} key
  cd "$dir"
  [ -f contrib/libsystrap/Makefile ] || { echo "liballocs: $dir has no submodules: run tools/liballocs.sh init $dir" >&2; exit 1; }
  key=$(source_key)
  if [ -f lib/liballocs_preload.so ] && [ "$(cat build/alaska-built 2>/dev/null)" = "$key" ]; then
    echo "liballocs: $dir is built"; return
  fi
  rm -f build/alaska-built
  # Goblint CIL wants OCaml 5.1.0; without opam, whatever OCaml is on PATH.
  if command -v opam >/dev/null 2>&1; then eval "$(opam env --switch=5.1.0 --set-switch)"; fi
  make -C contrib -j"$jobs"
  [ -f configure ] || ./autogen.sh
  . contrib/env.sh
  [ -f config.status ] || ./configure --enable-lifetime-policies
  make -j"$jobs"
  mkdir -p build && source_key > build/alaska-built
}

case $1 in
  init) shift; init "$@" ;;
  build) shift; build "$@" ;;
  *) echo "usage: $0 init [dir] | build <dir> [jobs]" >&2; exit 2 ;;
esac
