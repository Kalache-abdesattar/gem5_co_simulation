#!/usr/bin/env bash
# Run the built litmus tests (build_rv.sh <harts> litmus <count>) and judge
# each by herd's RVWMO verdict (litmus_verdicts.py).
#
#   run_litmus.sh base  [JOBS] [args]   under gem5's own home node, no RTL
#   run_litmus.sh questa [JOBS] [args]  over the RTL HN-F, the SN-F in the testbench
#   run_litmus.sh gem5  [JOBS] [args]   over the RTL HN-F, the SN-F in gem5
#
# Further arguments go to chi_rtl_hnf.py, e.g. --cpu-type o3: an out-of-order
# hart reorders what RVWMO lets it, so more allowed outcomes show. A line a
# test, in build/hnf_programs/litmus.<where>[.<runid>]:
#
#   PASS       the outcome sought was not seen
#   WITNESS    it was, and RVWMO allows it: no fault
#   VIOLATION  it was, and RVWMO forbids it — or herd has no verdict
#              ("unknown"): judge that by the test's cycle
#   ERROR      no end (time limit, panic)
#
# A violation over the RTL that gem5's own home node does not show points
# at the HN-F. Mixed-size tests are skipped (port.py does not support them).
# VERDICTS: the verdict list (made by litmus_verdicts.py when absent). LIMIT
# (900) is each run's time limit, in seconds; RUNID names the results file;
# COSIM_OUT, SIM and GEOM as for scripts/cosim.sh, which builds the
# simulator first unless NOBUILD=1 (give GEOM with COSIM_OUT, or the build
# there gets the default geometry). Runs that pass or witness an allowed
# outcome leave nothing behind.
#
#   COSIM_OUT=$CHI_HNF/build/cosim/verilator_g8 NOBUILD=1 run_litmus.sh questa 4 --cpu-type o3
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
export W=${1:?base, questa or gem5}; J=${2:-4}; shift; shift || true
export ARGS="$*"                     # chi_rtl_hnf.py's (no spaces within one)
export CHI_HNF=${CHI_HNF:-/home/dmk/fedora/work/chi-hnf} SIM=${SIM:-verilator}
export GEM5_OPT=${GEM5_OPT:-$HERE/../../build/gem5_hnf_rv/gem5.opt}
export B=$HERE/../../build/hnf_programs CONFIG=$HERE/../../../config/chi/chi_rtl_hnf.py
export OUTD=${COSIM_OUT:-$CHI_HNF/build/cosim/$SIM${SUFFIX:-}}
V=${VERDICTS:-$B/litmus_verdicts.txt}
[ -f "$V" ] || "$HERE/litmus_verdicts.py" > "$V" || exit 1
[ "$W" = base ] || (cd "$CHI_HNF" && scripts/cosim.sh build) || exit 1
export NOBUILD=1
one() {
  h=$1; n=$2; v=$3; e=$B/rv$h/litmus_$n.elf; t=lit.$h.$W${RUNID:+.$RUNID}.$n
  if [ "$W" = base ]; then
    out=$(timeout "${LIMIT:-900}" "$GEM5_OPT" -q -d "$B/m5out_lit.$t" "$CONFIG" --baseline --num-cpus "$h" -c "$e" $ARGS 2>&1)
    rm -rf "$B/m5out_lit.$t"
  else
    out=$(cd "$CHI_HNF" && TAG=$t timeout "${LIMIT:-900}" scripts/cosim.sh gem5 --snf "$W" --num-cpus "$h" -c "$e" $ARGS 2>&1)
  fi
  # chi_rtl_hnf.py prints "tohost = 0x1" (gem5's home) or "tohost <addr> = 0x1"
  if echo "$out" | grep -qE 'tohost[^=]*= 0x1 '; then r=PASS
  elif echo "$out" | grep -qE 'tohost[^=]*= 0x0 '; then
    if [ "$v" = allowed ]; then r=WITNESS; else r=VIOLATION; fi
  else r=ERROR; fi
  if [ "$W" != base ] && { [ $r = PASS ] || [ $r = WITNESS ]; }; then
    rm -rf "$OUTD/m5out.$t" "$OUTD/logs/$t.gem5" "$OUTD/logs/$t.sim"
  fi
  echo "$r $h $n $v$([ $r = ERROR ] && echo " $(echo "$out" | grep -E 'tohost|panic|fatal|rror' | head -1 | cut -c1-100)")"
}
export -f one
R=$B/litmus.$W${RUNID:+.$RUNID}
grep -vE ' (mixed|ambiguous)$' "$V" | xargs -P "$J" -L1 bash -c 'one "$@"' _ | tee "$R"
awk '{print $1, $4}' "$R" | sort | uniq -c
