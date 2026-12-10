#!/bin/sh
# The engine against JavaScriptCore on tools/bench.js: each workload's best of N runs (default 3), in milliseconds,
# for the engine interpreted and compiled and for jsc without JITs, with its baseline JIT only, and with all.
# Usage: tools/bench.sh RUN_BINARY [N] [--json]. A workload whose result differs from jsc's is marked.
set -eu
run=${1:?Give the engine runner binary (built from tools/run.c)}
n=${2:-3}
json=${3:-}
here=$(cd "$(dirname "$0")" && pwd)
bench=$here/bench.js
jsc=/System/Library/Frameworks/JavaScriptCore.framework/Versions/Current/Helpers/jsc
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

measure() {  # name, command...: best time and result per workload, to $work/name
  name=$1; shift
  i=0
  while [ "$i" -lt "$n" ]; do "$@" "$bench"; i=$((i + 1)); done |
    awk '{ if (!($1 in best) || $3 < best[$1]) best[$1] = $3; result[$1] = $2; if (!($1 in order)) { order[$1] = ++k; names[k] = $1 } }
         END { for (i = 1; i <= k; i++) print names[i], result[names[i]], best[names[i]] }' > "$work/$name"
}

measure interp env VEX_JIT=0 "$run"
measure jit env VEX_JIT=1 "$run"
measure jsc_nojit "$jsc" --useJIT=false
measure jsc_baseline "$jsc" --useDFGJIT=false
measure jsc_full "$jsc"

paste "$work/interp" "$work/jit" "$work/jsc_nojit" "$work/jsc_baseline" "$work/jsc_full" | awk -v json="$json" '
  { name = $1; same = ($2 == $8 && $5 == $8) ? "" : " (result differs from jsc)"
    row[NR] = name same; t[NR, 1] = $3; t[NR, 2] = $6; t[NR, 3] = $9; t[NR, 4] = $12; t[NR, 5] = $15 }
  END {
    if (json == "--json") {
      printf "["
      for (i = 1; i <= NR; i++) printf "%s[\"%s\", \"%s\", \"%s\", \"%s\", \"%s\", \"%s\", \"%s\"]", (i > 1 ? ", " : ""), row[i], t[i,1], t[i,2], t[i,3], t[i,4], t[i,5], sprintf("%.2f", t[i,2] / (t[i,4] > 0 ? t[i,4] : 1))
      print "]"
    } else {
      printf "%-10s %9s %9s %9s %9s %9s %10s\n", "workload", "interp", "jit", "jsc-nojit", "jsc-base", "jsc-full", "jit/base"
      for (i = 1; i <= NR; i++) printf "%-10s %9s %9s %9s %9s %9s %10.2f\n", row[i], t[i,1], t[i,2], t[i,3], t[i,4], t[i,5], t[i,2] / (t[i,4] > 0 ? t[i,4] : 1)
    }
  }'
