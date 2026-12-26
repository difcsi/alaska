#!/usr/bin/env bash
# bench_typed_free.sh <conservative-prefix> <typed-prefix> <liballocs-tree> <outdir> [runs=5]
#
# Compare the conservative and the typed free on Olden (C, allocscc) and GAP (C++, allocsc++):
# both prefixes build every kernel, then each kernel runs <runs> times interleaved (cons, typed,
# cons, typed, ...) under the liballocs preload with ALASKA_TYPED_FREE_STATS=1. Writes
# <outdir>/results.csv: suite,kernel,variant,run,rc,seconds,typed,untyped,free_ms,record_ms,copy_ms,barrier_ms
# (rc = exit status, 124 timeout; the rest from the typed runtime's stats lines, `alaska: typed free:
# <n> typed, <m> untyped frees` and `... time in ms: free walks F, record scans R, copy decrements C,
# gc barriers B, ...`: the free path's walks (alaska_hfree_dec_children's, the deferred free's record
# scan) and the copies' typed decrements, timed inside, and the gc barriers whole, all in ms; a walk
# in a barrier counts in both. Empty for the conservative runtime, which prints no stats).
# The summary gives, per kernel, the median wall seconds of each variant, the typed variant's median
# free-path ms (F + R), copy ms and barrier ms and its share of the run, and its free counts; a
# kernel whose typed runs free nothing is flagged, as its free-path figures are empty.
# Before timing it builds one small GAP kernel with the typed prefix; if allocsc++ fails with the
# alaska driver or the frees come out untyped, GAP is dropped and the reason printed.
# Env: BENCH_SRC (dir holding Olden/ and GAP/, default <repo>/bench/src), CHECK_ONLY=1 (only the
# GAP check, no timing, no load check), KERNELS_OLDEN (default: all but bh).
# Refuses two prefixes of different store designs (alaska-config's ALASKA_REFCOUNT_STORE_DESIGN_*):
# their difference would be the stores' too.
# Refuses to run when the 1-minute load average is above 2, before building and again before the timed
# loop. Failed runs stay in the CSV (rc != 0) but are left out of the medians. Exit 2: bad arguments/prefixes.
set -euo pipefail

[ $# -ge 4 ] || { sed -n 2,3p "$0"; exit 2; }
RUNS="${5:-5}"
REPO="$(cd "$(dirname "$0")/.." && pwd)"
die() { echo "bench_typed_free: $*" >&2; exit 2; }
load_ok() {
  local load; load=$(cut -d' ' -f1 /proc/loadavg)
  awk -v l="$load" 'BEGIN{exit !(l > 2)}' && { echo "bench_typed_free: load average $load > 2, machine is busy: not timing" >&2; return 1; }
  return 0
}
OLDEN_ARGS_treeadd="20"; OLDEN_ARGS_bisort="200000"; OLDEN_ARGS_mst="500"; OLDEN_ARGS_em3d="256 250 35"
OLDEN_ARGS_health="8 15 1"; OLDEN_ARGS_perimeter="9"; OLDEN_ARGS_power=""; OLDEN_ARGS_tsp="102400"
OLDEN_ARGS_voronoi="10000 20 32 7"; OLDEN_ARGS_bh="20000 20"
KERNELS_OLDEN="${KERNELS_OLDEN:-treeadd bisort mst em3d health perimeter power tsp voronoi}"
for k in $KERNELS_OLDEN; do
  a="OLDEN_ARGS_$k"
  [ -n "${!a+set}" ] || die "KERNELS_OLDEN: no arguments known for '$k' (set OLDEN_ARGS_$k in $0)"
done
[ -n "${CHECK_ONLY:-}" ] || load_ok || exit 3
CONS="$(realpath -m "$1")"; TYPED="$(realpath -m "$2")"; LA="$(realpath -m "$3")"
for f in "$CONS/bin/alaska" "$TYPED/bin/alaska" "$LA/tools/lang/c/bin/allocscc" "$LA/tools/lang/c++/bin/allocsc++" "$LA/lib/liballocs_preload.so"; do
  [ -e "$f" ] || die "missing $f (check the prefix / liballocs tree arguments)"
done
store_design() {
  "$1/bin/alaska-config" --cflags | sed -n 's/^-DALASKA_REFCOUNT_STORE_DESIGN_\([A-Z]*\)=1$/\1/p' | tr A-Z a-z
}
CONS_DESIGN="$(store_design "$CONS")"; TYPED_DESIGN="$(store_design "$TYPED")"
[ -n "$CONS_DESIGN" ] || die "$CONS/bin/alaska-config names no store design (ALASKA_REFCOUNT_STORE_DESIGN)"
[ "$CONS_DESIGN" = "$TYPED_DESIGN" ] || die "the prefixes' store designs differ: $CONS is $CONS_DESIGN, $TYPED is" \
  "${TYPED_DESIGN:-none}. Configure both with the same -DALASKA_REFCOUNT_STORE_DESIGN"
case "$RUNS" in ''|*[!0-9]*|0) die "runs must be a positive integer, got '$RUNS'" ;; esac
SRC="$(realpath -m "${BENCH_SRC:-$REPO/bench/src}")"
OLDEN="$SRC/Olden/MultiSource/Benchmarks/Olden"
GAP="$SRC/GAP/src"
[ -d "$OLDEN" ] && [ -d "$GAP" ] || die "no Olden/GAP under $SRC (set BENCH_SRC)"
OUT="$(mkdir -p "$4" && realpath "$4")"

if [ -x "$LA/lib/ocaml/bin/cilly" ]; then OCAML_PREFIX="$LA/lib/ocaml"; else OCAML_PREFIX="$LA/contrib/cil"; fi
export LDFLAGS="-fuse-ld=bfd"
export TMPDIR="$OUT/tmp"; mkdir -p "$TMPDIR"
PRELOAD="$LA/lib/liballocs_preload.so"

# pfx_env <prefix>: PATH for the driver (clang sits at <prefix>/../llvm)
pfx_path() { echo "$(realpath "$1/../llvm/bin"):$(realpath "$1/../gllvm/bin"):$1/bin:$PATH"; }

# build_c <prefix> <out> <src>...   /   build_cxx likewise
build_c() {
  local pfx="$1" out="$2"; shift 2
  env PATH="$(pfx_path "$pfx")" META_BASE="$OUT/meta" LIBALLOCS="$LA" LIBALLOCS_OCAML_PREFIX="$OCAML_PREFIX" \
    ALLOCSCC_CC="$pfx/bin/alaska" CC_IS_CLANG=1 \
    "LIBALLOCS_ALLOC_FNS=halloc(Z)p hcalloc(zZ)p hrealloc(pZ)p" "LIBALLOCS_FREE_FNS=hfree(P)" \
    ALASKA_LLC_FLAGS=--enable-tail-merge=false \
    "$LA/tools/lang/c/bin/allocscc" -std=gnu11 -g -O2 -DTORONTO -Wno-implicit-int \
      -Wno-implicit-function-declaration -Wno-int-conversion "$@" -lm -o "$out"
}
build_cxx() {
  local pfx="$1" out="$2"; shift 2
  env PATH="$(pfx_path "$pfx")" META_BASE="$OUT/meta" LIBALLOCS="$LA" LIBALLOCS_OCAML_PREFIX="$OCAML_PREFIX" \
    ALLOCSCXX_CXX="$pfx/bin/alaska++" CC_IS_CLANG=1 \
    "LIBALLOCS_ALLOC_FNS=halloc(Z)p hcalloc(zZ)p hrealloc(pZ)p" "LIBALLOCS_FREE_FNS=hfree(P)" \
    ALASKA_LLC_FLAGS=--enable-tail-merge=false \
    "$LA/tools/lang/c++/bin/allocsc++" -std=c++11 -g -O2 "$@" -lm -lstdc++ -lpthread -o "$out"
}

# run_one <binary> <cwd> <args...>: prints "rc seconds typed untyped free record copy barrier" (- for
# each the runtime printed no line for)
run_one() {
  local bin="$1" cwd="$2"; shift 2
  local err="$OUT/run.err" t0 t1 rc=0
  t0=$(date +%s.%N)
  (cd "$cwd" && env LD_PRELOAD="$PRELOAD" META_BASE="$OUT/meta" ALASKA_TYPED_FREE_STATS=1 timeout 600 "$bin" "$@" >/dev/null 2>"$err") || rc=$?
  t1=$(date +%s.%N)
  local line typed=- untyped=- times="- - - -"
  line=$(grep -E '^alaska: typed free: [0-9]+ typed, [0-9]+ untyped frees' "$err" | tail -n 1 || true)
  if [ -n "$line" ]; then typed=$(echo "$line" | awk '{print $4}'); untyped=$(echo "$line" | awk '{print $6}'); fi
  line=$(grep -E '^alaska: typed free: time in ms: ' "$err" | tail -n 1 || true)
  if [ -n "$line" ]; then
    times=$(echo "$line" | sed -E 's/.*free walks ([0-9.]+), record scans ([0-9.]+), copy decrements ([0-9.]+), gc barriers ([0-9.]+),.*/\1 \2 \3 \4/')
  fi
  [ $rc -eq 0 ] || echo "bench_typed_free: $(basename "$bin") exited $rc" >&2
  echo "$rc $(awk -v a="$t0" -v b="$t1" 'BEGIN{printf "%.3f", b-a}') $typed $untyped $times"
}

# --- GAP check: one small kernel (bfs, 2^10 vertices) built with the typed prefix
GAP_OK=1
check_gap() {
  local d="$OUT/gapcheck"; mkdir -p "$d"
  if ! build_cxx "$TYPED" "$d/bfs" "$GAP/bfs.cc" >"$d/build.log" 2>&1; then
    echo "bench_typed_free: GAP dropped: allocsc++ fails with the alaska driver: $(grep -m1 -E 'undefined reference|error:' "$d/build.log" | cut -c1-220 || true) (see $d/build.log)"; return 1
  fi
  local r typed untyped
  r=$(run_one "$d/bfs" "$d" -g 10 -n 1)
  typed=$(echo "$r" | awk '{print $3}'); untyped=$(echo "$r" | awk '{print $4}')
  if [ "$(echo "$r" | awk '{print $1}')" != 0 ]; then
    echo "bench_typed_free: GAP dropped: the check run failed (rc $(echo "$r" | awk '{print $1}'); see $OUT/run.err)"; return 1
  fi
  if [ "$typed" = - ]; then
    echo "bench_typed_free: GAP dropped: no 'typed free' stats line (typed free not built in, or preload failed; see $OUT/run.err)"; return 1
  fi
  if [ "$typed" -eq 0 ]; then
    echo "bench_typed_free: GAP dropped: frees come out untyped ($typed typed, $untyped untyped): C++ new/delete are not typed allocation sites for liballocs"; return 1
  fi
  echo "GAP typed ($typed typed, $untyped untyped frees)"
}
check_gap || GAP_OK=0
[ -n "${CHECK_ONLY:-}" ] && exit $((1 - GAP_OK))

# --- build everything
declare -A BIN ARGS CWD
KERNELS=()
for k in $KERNELS_OLDEN; do
  flags=; [ "$k" = bh ] && flags=-fcommon
  for v in cons typed; do
    pfx=$CONS; [ $v = typed ] && pfx=$TYPED
    mkdir -p "$OUT/bin/$v"
    if ! build_c "$pfx" "$OUT/bin/$v/olden-$k" "$OLDEN/$k"/*.c -I"$OLDEN/$k" $flags >"$OUT/build-olden-$k-$v.log" 2>&1; then
      echo "bench_typed_free: Olden $k ($v) failed to build (see $OUT/build-olden-$k-$v.log), dropped"; continue 2
    fi
  done
  a="OLDEN_ARGS_$k"; ARGS[Olden/$k]="${!a}"; CWD[Olden/$k]="$OLDEN/$k"; KERNELS+=("Olden/$k")
done
if [ $GAP_OK = 1 ]; then
  for k in bfs pr cc sssp tc bc; do
    for v in cons typed; do
      pfx=$CONS; [ $v = typed ] && pfx=$TYPED
      mkdir -p "$OUT/bin/$v"
      if ! build_cxx "$pfx" "$OUT/bin/$v/gap-$k" "$GAP/$k.cc" >"$OUT/build-gap-$k-$v.log" 2>&1; then
        echo "bench_typed_free: GAP $k ($v) failed to build (see $OUT/build-gap-$k-$v.log), dropped"; continue 2
      fi
    done
    ARGS[GAP/$k]="-g 15 -n 1"; CWD[GAP/$k]="$OUT"; KERNELS+=("GAP/$k")
  done
fi

[ ${#KERNELS[@]} -gt 0 ] || { echo "bench_typed_free: no kernel built, nothing to run" >&2; exit 1; }
load_ok || exit 3

# --- interleaved runs (cons/typed order alternates per round; kernel order shuffled per round)
CSV="$OUT/results.csv"
echo "suite,kernel,variant,run,rc,seconds,typed,untyped,free_ms,record_ms,copy_ms,barrier_ms" >"$CSV"
for ((r = 1; r <= RUNS; r++)); do
  for kk in $(printf '%s\n' "${KERNELS[@]}" | shuf); do
    suite="${kk%%/*}"; k="${kk#*/}"
    prefix=olden; [ "$suite" = GAP ] && prefix=gap
    order="cons typed"; [ $((r % 2)) = 0 ] && order="typed cons"
    for v in $order; do
      res=$(run_one "$OUT/bin/$v/$prefix-$k" "${CWD[$kk]}" ${ARGS[$kk]})
      read -r rc sec typed untyped fr rec cp bar <<<"$res"
      echo "$suite,$k,$v,$r,$rc,$sec,$typed,$untyped,$fr,$rec,$cp,$bar" | sed 's/,-/,/g' >>"$CSV"
    done
  done
done

# --- medians
echo; echo "medians over runs with rc 0 only: wall seconds (cons / typed); the typed variant's free path"
echo "(free walks + record scans), copy decrements and gc barriers in ms, the barriers' share of its wall"
echo "time, and its typed/untyped frees:"
bad=$(awk -F, 'NR>1 && $5!=0' "$CSV" | wc -l)
[ "$bad" = 0 ] || echo "note: $bad failed/timed-out run(s) (rc != 0) are in the CSV but left out of the medians"
awk -F, 'NR>1 && $5==0{key=$1"/"$2; t[key,$3]=t[key,$3]" "$6; ks[key]=1
    if($3=="typed"){ty[key]=$7; un[key]=$8
      if($9!=""){fp[key]=fp[key]" "($9+$10); cp[key]=cp[key]" "$11; ba[key]=ba[key]" "$12; sh[key]=sh[key]" "($12/10/$6)}}}
  function med(s,  a,n,i,j,x){n=split(s,a," "); for(i=2;i<=n;i++){x=a[i]; for(j=i-1;j>=1&&a[j]+0>x+0;j--)a[j+1]=a[j]; a[j+1]=x} return n? a[int((n+1)/2)] : "-"}
  END{for(k in ks){
      frees = ty[k]=="" ? "no stats line (typed free not built in?)" : ty[k]+un[k]==0 ? "NO FREES: free-path figures empty" : "typed " ty[k] " untyped " un[k]
      printf "%-16s %8s / %8s s   free %8s ms  copy %8s ms  barriers %8s ms (%s%%)   %s\n", k, med(t[k,"cons"]), med(t[k,"typed"]),
        med(fp[k]), med(cp[k]), med(ba[k]), med(sh[k]), frees}}' "$CSV" | sort
echo "csv: $CSV"
