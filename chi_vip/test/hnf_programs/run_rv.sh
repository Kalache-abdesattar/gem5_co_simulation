#!/usr/bin/env bash
# Run RISC-V programs over the RTL HN-F, several at once, and list the results.
#
#   run_rv.sh 2 'mt_*'                 chi_vip/build/hnf_programs/rv2/mt_*.elf
#   run_rv.sh 4 'as_* sb_*'            several globs, space-separated
#   MODE=gem5 JOBS=4 run_rv.sh 4       every program for 4 harts, SN-F in gem5
#
# Further arguments go to chi_rtl_hnf.py (--cpu-type o3, --l2-size ..., ...).
# MODE: questa (the SN-F in the RTL testbench, default), gem5 (the SN-F in
# gem5), or base: gem5's own home node, no RTL — the reference a failure
# over the RTL is compared with. SIM=questa (one licence per job) or
# verilator (default). The simulator is built first, once. CHI_HNF is the
# chi-hnf checkout. LIMIT (600) is each run's time limit, in seconds. A
# passing run's gem5 output and logs are removed (KEEP=1 keeps them).
#
# RUNID names a run's results and logs apart from another's with other
# arguments (results.rv<harts>.<mode>[.<runid>]):
#
#   MODE=base JOBS=8 RUNID=o3 run_rv.sh 8 'as_*' --cpu-type o3
#
# The HN-F's default geometry here (scripts/cosim.sh: a 4 KiB cache, 32
# directory entries) is a stress test: every fill evicts. For the ported
# benchmarks (pb_, sp_, npb_, ps_, as_, sb_) a larger one, in its own build, runs
# at about gem5's own home node's speed:
#
#   GEOM="+define+HNF_CACHE_SIZE_BYTES=32768 +define+HNF_CACHE_WAYS=8 \
#         +define+HNF_SF_ENTRIES=1024 +define+HNF_SF_WAYS=8" \
#   COSIM_OUT=$CHI_HNF/build/cosim/verilator_g8 LIMIT=1800 run_rv.sh 4 'pb_*'
#
# npb_is (class S) takes 49 M cycles on 4 harts, 73 M on 2, with that
# geometry (gem5's own home node: 24 M, 38 M): give it LIMIT=7200.
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
CHI_HNF=${CHI_HNF:-/home/dmk/fedora/work/chi-hnf}
H=${1:-2}; GLOB=${2:-*}; shift; shift || true
set -f                                   # the globs are find's, not the shell's
export SIM=${SIM:-verilator} MODE=${MODE:-questa} H SFX=${RUNID:+.$RUNID}
export GEM5_OPT=${GEM5_OPT:-$HERE/../../build/gem5_hnf_rv/gem5.opt}
DIR=$HERE/../../build/hnf_programs/rv$H
cd "$CHI_HNF" || exit 1
[ "$MODE" = base ] || scripts/cosim.sh build || exit 1
export CONFIG=$HERE/../../../config/chi/chi_rtl_hnf.py M5=$HERE/../../build/m5out_base
export OUTD=${COSIM_OUT:-$CHI_HNF/build/cosim/$SIM${SUFFIX:-}}     # cosim.sh's $OUT
one() {
  e=$1; shift
  n=$(basename "$e" .elf)
  if [ "$MODE" = base ]; then
    out=$(timeout "${LIMIT:-600}" "$GEM5_OPT" -q -d "$M5.rv$H$SFX.$n" "$CONFIG" --baseline --num-cpus "$H" -c "$e" "$@" 2>&1)
    r=$?; rm -rf "$M5.rv$H$SFX.$n"
    (exit $r)
  else
    out=$(NOBUILD=1 TAG="rv$H.$MODE$SFX.$n" timeout "${LIMIT:-600}" scripts/cosim.sh gem5 --snf "$MODE" --num-cpus "$H" -c "$e" "$@" 2>&1)
  fi
  if [ $? = 0 ]; then
    # a pass leaves nothing behind, unless KEEP=1
    [ "$MODE" = base ] || [ "${KEEP:-0}" = 1 ] || rm -rf "$OUTD/m5out.rv$H.$MODE$SFX.$n" \
      "$OUTD/logs/rv$H.$MODE$SFX.$n.gem5" "$OUTD/logs/rv$H.$MODE$SFX.$n.sim"
    echo "PASS $n $(echo "$out" | sed -n 's/.*at tick \([0-9]*\), .*/\1/p')"
  else
    echo "FAIL $n $(echo "$out" | grep -E 'tohost|ERROR|panic:|fatal:|%Error|\*\* (Error|Fatal)|Assert' | head -1 | cut -c1-200)"
  fi
}
export -f one
names=(); for g in $GLOB; do names+=(-o -name "$g.elf"); done
find "$DIR" \( "${names[@]:1}" \) | sort | xargs -P "${JOBS:-4}" -I{} bash -c 'one "$@"' _ {} "$@" | tee "$DIR/../results.rv$H.$MODE$SFX"
echo "$(grep -c ^PASS "$DIR/../results.rv$H.$MODE$SFX") of $(wc -l < "$DIR/../results.rv$H.$MODE$SFX") pass"
