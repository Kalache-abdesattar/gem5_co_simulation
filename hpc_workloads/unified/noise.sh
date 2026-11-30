#!/bin/bash
# noise.sh <workload>...: run both models at each DRAM latency offset in
# $OFFSETS (ps, default "-1000 -500 0 500 1000") through pipeline.sh (capture
# if needed, delete a trace it captured when all runs succeed), then
# summarise with noise.py.
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
LEGS=""
for o in ${OFFSETS:--1000 -500 0 500 1000}; do
  for m in ruby unified; do
    if [ "$o" = 0 ]; then LEGS+="$m "
    else LEGS+="$m@m$(printf %+d "$o")ps@--mem-latency-offset-ps=$o "; fi
  done
done
LEGS=$LEGS "$here/pipeline.sh" "$@"
"$here/noise.py" "$@"
