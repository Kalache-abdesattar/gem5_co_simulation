#!/usr/bin/env bash
# The bare-metal RISC-V programs of sw/, for gem5's harts over the RTL HN-F:
# built as sw/Makefile does, into chi_vip/build/hnf_programs/rv<harts>.
#
#   build_rv.sh 4              every program for 2 or more harts, 4 harts
#   build_rv.sh 2              those and the mt_ programs, which are for two
#   build_rv.sh 1              the test_ programs, which are for one hart only
#   build_rv.sh 2 litmus 40    40 litmus tests of two threads, spread over the set
#                              (3 or 4 threads: build_rv.sh 3 litmus ...)
#   build_rv.sh 4 'pb_*'       those of sw/tests matching a glob
#
# The programs of sw/tests: test_ (one hart), mt_, ds_, app_, bm_, and the
# ported suites, each checking itself (sw/include/bench.h): pb_ PolyBench/C,
# sp_ SPLASH-2, npb_ NAS Parallel Benchmarks, ps_ PARSEC, as_ ASCYLIB (and its
# OPTIK structures, as_*optik*), sb_ Synchrobench.
#
# DS_N (16) and NRUNS (litmus iterations, 20) keep the runs short: a co-simulated
# run is slow. JOBS (4) litmus tests are compiled at once.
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
  # those with H threads, every so many; not the mixed-size ones, which
  # port.py does not support (sw/litmus/README.md): their misaligned accesses
  # trap, and the tests never end
  mapfile -t all < <(grep -lE "define LITMUS_NTHREADS +$H\b" "$SW"/litmus/ported/*.c \
                     | xargs grep -L '/tests/mixed-size/')
  n=${#all[@]}; step=$(( n > COUNT ? n / COUNT : 1 ))
  one() {   # one litmus test: its source
    local e="$OUT/litmus_$(basename "$1" .c).elf"
    rm -f "$e"
    $CC $F -march=rv64imafdc_zifencei -I"$SW/litmus" -DLITMUS_NRUNS="${NRUNS:-20}" $L -o "$e" "$1" $CRT -lgcc 2>/dev/null \
      || echo "no build: $(basename "$1")"
  }
  export -f one; export CC F SW L OUT CRT
  for ((i = 0; i < n; i += step)); do echo "${all[$i]}"; done | xargs -P "${JOBS:-4}" -I{} bash -c 'one "$1"' _ {}
else
  for c in "$SW"/tests/${KIND/#all/*}.c; do
    n=$(basename "$c" .c)
    case $n in test_*) [ "$H" = 1 ] || continue ;; mt_*) [ "$H" = 2 ] || continue ;; *) [ "$H" = 1 ] && continue ;; esac
    rm -f "$OUT/$n.elf"                    # no stale program if this build fails
    # The ported benchmarks (bench.h): -O2, their own sizes, their data and
    # the stacks above tohost (link_big.ld). -O2 would turn syscalls.c's
    # memset and memcpy loops into calls to themselves (an unaligned one then
    # recurses until the stack runs into the code); riscv-tests builds with
    # -fno-tree-loop-distribute-patterns for that, and so do these.
    case $n in pb_*|sp_*|npb_*|ps_*|as_*|sb_*)
      $CC ${F/-O1/-O2 -fno-tree-loop-distribute-patterns} -T"$SW/include/link_big.ld" -o "$OUT/$n.elf" "$c" $CRT -lgcc || { echo "no build: $n"; fail=1; }
      continue ;;
    esac
    $CC $F -DN="${DS_N:-16}" $L -o "$OUT/$(basename "$c" .c).elf" "$c" $CRT -lgcc 2>/dev/null \
      || $CC $F $L -o "$OUT/$(basename "$c" .c).elf" "$c" $CRT -lgcc 2>/dev/null \
      || { echo "no build: $(basename "$c")"; fail=1; }
  done
fi
ls "$OUT" | grep -c elf$
exit 0
