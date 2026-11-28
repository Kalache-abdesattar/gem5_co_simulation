#!/bin/bash
# batch.sh <job>...: run.sh each job, at most $J (default 2) at a time.
#   job = <workload>@<model>[@<tag>[@<arg>,<arg>...]]
# e.g. parsec-canneal-16w@ruby@mem+1ns@--mem-latency-offset=1ns
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
J=${J:-2}
for job in "$@"; do
  while [ "$(jobs -rp | wc -l)" -ge "$J" ]; do wait -n; done
  IFS=@ read -r wl model tag args <<<"$job"
  TAG=$tag "$here/run.sh" "$wl" "$model" ${args//,/ } &
done
wait
