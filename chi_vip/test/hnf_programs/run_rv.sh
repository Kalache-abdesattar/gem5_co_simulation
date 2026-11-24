#!/usr/bin/env bash
# Run RISC-V programs over the RTL HN-F, several at once, and list the results.
#
#   run_rv.sh 2 'mt_*'                 chi_vip/build/hnf_programs/rv2/mt_*.elf
#   MODE=gem5 JOBS=4 run_rv.sh 4       every program for 4 harts, SN-F in gem5
#
# Further arguments go to chi_rtl_hnf.py (--cpu-type o3, --l2-size ..., ...).
# SIM=questa (one licence per job) or verilator (default). The simulator is
# built first, once. CHI_HNF is the chi-hnf checkout.
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
CHI_HNF=${CHI_HNF:-/home/dmk/fedora/work/chi-hnf}
H=${1:-2}; GLOB=${2:-*}; shift; shift || true
export SIM=${SIM:-verilator} MODE=${MODE:-questa} H
export GEM5_OPT=${GEM5_OPT:-$HERE/../../build/gem5_hnf_rv/gem5.opt}
DIR=$HERE/../../build/hnf_programs/rv$H
cd "$CHI_HNF" || exit 1
scripts/cosim.sh build || exit 1
one() {
  e=$1; shift
  n=$(basename "$e" .elf)
  out=$(NOBUILD=1 TAG="rv$H.$MODE.$n" timeout "${LIMIT:-600}" scripts/cosim.sh gem5 --snf "$MODE" --num-cpus "$H" -c "$e" "$@" 2>&1)
  if [ $? = 0 ]; then
    echo "PASS $n $(echo "$out" | sed -n 's/.*at tick \([0-9]*\), .*/\1/p')"
  else
    echo "FAIL $n $(echo "$out" | grep -E 'tohost|ERROR|panic:|fatal:|%Error|\*\* (Error|Fatal)|Assert' | head -1 | cut -c1-200)"
  fi
}
export -f one
find "$DIR" -name "$GLOB.elf" | sort | xargs -P "${JOBS:-4}" -I{} bash -c 'one "$@"' _ {} "$@" | tee "$DIR/../results.rv$H.$MODE"
echo "$(grep -c ^PASS "$DIR/../results.rv$H.$MODE") of $(wc -l < "$DIR/../results.rv$H.$MODE") pass"
