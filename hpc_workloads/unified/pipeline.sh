#!/bin/bash
# pipeline.sh <workload>...: per workload, capture its trace (hpcw.py trace),
# run every leg in $LEGS on it in the background, then delete the trace once
# all legs succeed (traces are 1-7 GB each; KEEP_TRACE=1 keeps them). A
# trace that already exists is used as is and never deleted.
#
#   LEGS        legs per workload, "<model>[@<tag>[@<args>]]" (batch.sh
#               syntax without the workload); default "ruby unified"
#   J           runs in parallel per workload (default 2); at most two
#               workloads simulate at once
#   MIN_FREE_GB a capture is stopped if the trace disk drops below this
#               (default 8)
#   CAPTURE_GB  a capture starts only with this much free (default 18), or
#               once no earlier workload's runs (holding its trace) are left
# Log: $RUNS/pipeline.log; capture logs $RUNS/<wl>/capture.log.
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$here/../env.sh"
export RUNS=${RUNS:-$here/../runs/unified}
LEGS=${LEGS:-ruby unified}
MIN_FREE_GB=${MIN_FREE_GB:-8}
CAPTURE_GB=${CAPTURE_GB:-18}
LOG=$RUNS/pipeline.log
mkdir -p "$RUNS"

# Elastic trace size (bytes) of the 4-worker capture of each program. Pin's
# inscount undercounts threaded programs, so captures are sized from these
# for hpcw's disk check: instructions ~ bytes / 16, plus 20% for more threads.
declare -A BYTES4W=(
  [blackscholes]=5170970765 [swaptions]=1027524281 [canneal]=2739160800
  [streamcluster]=4873578955 [fluidanimate]=5836189848)

free_gb() { echo $(( $(df --output=avail "$TRACE_ROOT" | tail -n1) / 1024 / 1024 )); }
log() { echo "$(date '+%F %T') $*" >> "$LOG"; }

capture() {   # $1 = workload; disk watchdog around hpcw.py trace
  local wl=$1 prog b4 insts hp clog=$RUNS/$1/capture.log
  mkdir -p "$RUNS/$wl"
  prog=$(sed -E 's/^parsec-([a-z]+)-[0-9]+w$/\1/' <<<"$wl")
  b4=${BYTES4W[$prog]:-}
  if [ -n "$b4" ]; then
    insts=$(( b4 / 16 * 12 / 10 ))
    echo "$wl: --assume-insts $insts" > "$clog"
    "$here/../hpcw.py" trace "$wl" --assume-insts "$insts" >> "$clog" 2>&1 &
  else
    "$here/../hpcw.py" trace "$wl" > "$clog" 2>&1 &
  fi
  hp=$!
  while kill -0 $hp 2>/dev/null; do
    if [ "$(free_gb)" -lt "$MIN_FREE_GB" ]; then
      echo "$wl: below $MIN_FREE_GB GB free, stopping capture" >> "$clog"
      for p in $(pgrep -f "$TRACE_ROOT/$wl/tiny/raw"); do kill "$p"; done
    fi
    sleep 20
  done
  wait $hp
  # hpcw.py exits 0 on a failed trace, so check the trace itself
  ! grep -q FAILED "$clog" && [ -s "$TRACE_ROOT/$wl/tiny/elastic/cpu0.inst.trace.gz" ]
}

sims() {   # $1 = workload, $2 = 1 if captured here: all legs, then delete
           # a trace captured here once all legs are good
  local wl=$1 mine=$2 ok=1 jobs=() leg model tag
  for leg in $LEGS; do jobs+=("$wl@$leg"); done
  "$here/batch.sh" "${jobs[@]}" > "$RUNS/$wl/batch.log" 2>&1
  for leg in $LEGS; do
    IFS=@ read -r model tag _ <<<"$leg"
    local d=$RUNS/$wl/$model${tag:+-$tag}
    grep -q "rc=0" "$d/host.txt" 2>/dev/null && [ -s "$d/stats.txt" ] || ok=0
  done
  if [ $ok = 1 ] && [ "$mine" = 1 ] && [ "${KEEP_TRACE:-0}" != 1 ]; then
    rm -r -- "$TRACE_ROOT/$wl/tiny/elastic"
    log "$wl: runs ok, trace deleted, free $(free_gb) GB"
  elif [ $ok = 1 ]; then
    log "$wl: runs ok, trace kept"
  else
    log "$wl: a run FAILED, trace kept"
  fi
}

for wl in "$@"; do
  while [ "$(jobs -rp | wc -l)" -ge 2 ]; do wait -n; done
  if [ -s "$TRACE_ROOT/$wl/tiny/elastic/cpu0.inst.trace.gz" ]; then
    log "$wl: trace exists (kept), not recapturing"; mine=0
  else
    while [ "$(free_gb)" -lt "$CAPTURE_GB" ] && [ "$(jobs -rp | wc -l)" -gt 0 ]; do
      wait -n
    done
    log "$wl: capture (free $(free_gb) GB)"
    if ! capture "$wl"; then
      log "$wl: capture FAILED (see $RUNS/$wl/capture.log)"; continue
    fi
    log "$wl: captured, free $(free_gb) GB"; mine=1
  fi
  sims "$wl" "$mine" &
done
wait
log "all done"
