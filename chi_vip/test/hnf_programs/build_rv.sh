#!/usr/bin/env bash
# The bare-metal RISC-V programs of sw/, for gem5's harts over the RTL HN-F:
# built as sw/Makefile does, into chi_vip/build/hnf_programs/rv<harts>.
#
#   build_rv.sh 4              the ds_, app_ and bm_ programs, 4 harts
#   build_rv.sh 2              those and the mt_ programs, which are for two
#   build_rv.sh 1              the test_ programs, which are for one hart only
#   build_rv.sh 2 litmus 40    40 litmus tests of two threads, spread over the set
#
# DS_N (16) and NRUNS (litmus iterations, 20) keep the runs short: a co-simulated
# run is slow.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
SW=$(cd "$HERE/../../../sw" && pwd)
H=${1:-2}; KIND=${2:-all}; COUNT=${3:-40}
OUT=$HERE/../../build/hnf_programs/rv$H
mkdir -p "$OUT"
CC=${RV_PREFIX:-$HOME/fedora/rvgcc/bin/riscv64-unknown-elf-}gcc
F="-march=rv64imafdc -mabi=lp64d -mcmodel=medany -O1 -static -nostdlib -nostartfiles -I$SW/include -DPITON_NUMTILES=$H"
L="-T$SW/include/link.ld"
CRT="$SW/include/crt.S $SW/include/syscalls.c"
fail=0
if [ "$KIND" = litmus ]; then
  # those with H threads, every so many
  mapfile -t all < <(grep -lE "define LITMUS_NTHREADS +$H\b" "$SW"/litmus/ported/*.c)
  n=${#all[@]}; step=$(( n > COUNT ? n / COUNT : 1 ))
  for ((i = 0; i < n; i += step)); do
    c=${all[$i]}
    $CC $F -march=rv64imafdc_zifencei -I"$SW/litmus" -DLITMUS_NRUNS="${NRUNS:-20}" $L -o "$OUT/litmus_$(basename "$c" .c).elf" "$c" $CRT -lgcc 2>/dev/null \
      || { echo "no build: $(basename "$c")"; fail=1; }
  done
else
  for c in "$SW"/tests/*.c; do
    case $(basename "$c") in test_*) [ "$H" = 1 ] || continue ;; mt_*) [ "$H" = 2 ] || continue ;; *) [ "$H" = 1 ] && continue ;; esac
    $CC $F -DN="${DS_N:-16}" $L -o "$OUT/$(basename "$c" .c).elf" "$c" $CRT -lgcc 2>/dev/null \
      || $CC $F $L -o "$OUT/$(basename "$c" .c).elf" "$c" $CRT -lgcc 2>/dev/null \
      || { echo "no build: $(basename "$c")"; fail=1; }
  done
fi
ls "$OUT" | grep -c elf$
exit 0
