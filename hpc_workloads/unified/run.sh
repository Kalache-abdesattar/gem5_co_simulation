#!/bin/bash
# run.sh <workload> <ruby|unified> [extra replay_chi.py args...]
#
# Replays an hpcw trace ($TRACE_ROOT/<workload>/tiny/elastic) on IntervalCPU
# with the validation configuration: Ruby CHI L3 hierarchy, 32 kB L1s, 256 kB
# L2, one 16 MiB L3 slice, L1/L2 routers on the core clock. The second
# argument picks the per-core L1/L2: Ruby's CHI controllers ("ruby", the
# reference) or the one-pass UnifiedRNF ("unified").
#
# Output: $RUNS/<workload>/<model>[-$TAG]/ (gem5 outdir, log.txt, host.txt
# with the exit code and host seconds). RUNS defaults to ../runs/unified.
# DBG: extra gem5 options (e.g. --debug-flags=ProtocolTrace ...).
set -u
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$here/../env.sh"
RUNS=${RUNS:-$here/../runs/unified}
wl=$1; model=$2; shift 2
trace=$TRACE_ROOT/$wl/tiny/elastic
n=$(ls "$trace" | grep -c 'data\.trace')
out=$RUNS/$wl/$model${TAG:+-$TAG}
rm -rf "${out:?}"; mkdir -p "$out"
t0=$(date +%s.%N)
"$GEM5_DIR/build/X86_CHI/gem5.opt" --outdir="$out" ${DBG:-} \
  "$GEM5_DIR/configs/trace_sim/replay_chi.py" \
  --trace-dir "$trace" --num-cores "$n" --sync --cpu-model interval \
  --hierarchy repo-l3 --l1-size 32kB --l2-size 256kB --l3-size 16MiB \
  --cores-per-cluster 1 --num-l3-slices 1 --chi-data-channel-size 32 \
  --l1l2-link-clock core --l1l2-model "$model" "$@" > "$out/log.txt" 2>&1
rc=$?
t1=$(date +%s.%N)
echo "$wl $model rc=$rc host_s=$(echo "$t1 - $t0" | bc)" | tee "$out/host.txt"
