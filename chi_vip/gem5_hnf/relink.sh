#!/usr/bin/env bash
# A gem5 with RtlHomeProxy, linked from the objects of an existing CHI build,
# which is only read: for trying it without a rebuild. The proper way is
# scons with EXTRAS=<this directory>.
#
#   chi_vip/gem5_hnf/relink.sh            -> chi_vip/build/gem5_hnf/gem5.opt
#
# BUILD (default gem5/build/X86_CHI) must be a finished gem5.opt of the tree
# as it stands, GEM5 that tree, OUT where to put the result. For the RISC-V
# build in its own clone:
#
#   GEM5=chi_vip/build/gem5_riscv/src BUILD=$GEM5/build/RISCV_HNF \
#   OUT=chi_vip/build/gem5_hnf_rv chi_vip/gem5_hnf/relink.sh
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
GEM5=$(cd "${GEM5:-$HERE/../../gem5}" && pwd)
BUILD=${BUILD:-$GEM5/build/X86_CHI}
OUT=${OUT:-$HERE/../build/gem5_hnf}
mkdir -p "$OUT/params" "$OUT/debug"
OUT=$(cd "$OUT" && pwd)
export PYTHONDONTWRITEBYTECODE=1

# The objects and libraries gem5.opt was linked from, as scons recorded them.
if [ ! -s "$OUT/objects" ] || [ "$BUILD/gem5.opt" -nt "$OUT/objects" ]; then
  cp "$BUILD/gem5.build/sconsign.dblite" "$OUT/sconsign.dblite"
  PYTHONPATH=$(python3 -c 'import SCons,os;print(os.path.dirname(os.path.dirname(SCons.__file__)))') \
    sconsign "$OUT/sconsign.dblite" > "$OUT/sconsign.txt"
  awk '/^gem5\.opt:/ {on=1; next} on && /^[^ ]/ {exit} on {sub(/:$/,"",$1); print $1}' "$OUT/sconsign.txt" > "$OUT/deps"
  rm -f "${OUT:?}/sconsign.dblite" "${OUT:?}/sconsign.txt"
  grep '\.o$' "$OUT/deps" | sed "s|^build/[^/]*|$BUILD|" > "$OUT/objects"
  grep '^build/.*\.a$' "$OUT/deps" | sed "s|^build/[^/]*|$BUILD|" > "$OUT/archives"
fi
[ -s "$OUT/objects" ] || { echo "no object list for $BUILD/gem5.opt"; exit 1; }

# The generated sources, as scons makes them.
cat > "$OUT/gen.py" <<'PY'
import sys, runpy, importer
tools, here, tool = sys.argv[1:4]
sys.path.insert(0, tools)
importer.install()
for name in ("RnfTlmChannel", "RtlHomeProxy"):
    path = here + "/" + name + ".py"
    importer.add_module(path, "m5.objects." + name, compile(open(path).read(), path, "exec"))
importer.install = lambda: None
sys.argv = [tool] + sys.argv[4:]
runpy.run_path(tools + "/" + tool, run_name="__main__")
PY
T=$GEM5/build_tools
gen() { "$BUILD/gem5py_m5" "$OUT/gen.py" "$T" "$HERE" "$@"; }
# replace a generated file only if it changed, so that nothing is recompiled
keep() { if cmp -s "$1.new" "$1"; then rm -f "$1.new"; else mv "$1.new" "$1"; fi; }
gens=()
for m in RnfTlmChannel:RnfTlmChannel RnfTlmChannel:ChiShmHome RnfTlmChannel:ChiTlmMonitor RtlHomeProxy:RtlHomeProxy RtlHomeProxy:FuncProbe; do
  mod=m5.objects.${m%:*}; o=${m#*:}
  mkdir -p "$OUT/new"
  gen sim_object_param_struct_hh.py "$mod" "$OUT/new/$o.hh"
  mv "$OUT/new/$o.hh" "$OUT/params/$o.hh.new"; keep "$OUT/params/$o.hh"
  gen sim_object_param_struct_cc.py "$mod" "$OUT/new/param_$o.cc" True
  mv "$OUT/new/param_$o.cc" "$OUT/param_$o.cc.new"; keep "$OUT/param_$o.cc"
  gens+=("$OUT/param_$o.cc")
done
for m in RnfTlmChannel RtlHomeProxy; do
  PYTHONPATH=$T "$BUILD/gem5py" "$T/marshal.py" "$OUT/$m.py.cc.new" "$HERE/$m.py" "m5.objects.$m" "$HERE/$m.py"
  keep "$OUT/$m.py.cc"
  gens+=("$OUT/$m.py.cc")
done
PYTHONPATH=$T "$BUILD/gem5py" "$T/debugflaghh.py" "$OUT/debug/RtlHome.hh.new" RtlHome "" False ""; keep "$OUT/debug/RtlHome.hh"
PYTHONPATH=$T "$BUILD/gem5py" "$T/debugflagcc.py" "$OUT/debug_RtlHome.cc.new" RtlHome; keep "$OUT/debug_RtlHome.cc"

SCC=${SCC_INCLUDE:-$HOME/fedora/scc_install_questa/include}
CXX="nice -n 10 g++ -std=c++17 -pipe -fno-strict-aliasing -fno-omit-frame-pointer -O2 -g1 -fPIC -DTRACING_ON=1 -DNUMBER_BITS_PER_SET=$(sed -n s/^NUMBER_BITS_PER_SET=//p "$BUILD/gem5.build/config") -Wall -Wno-sign-compare"
INC="-I$OUT -I$HERE -I$HERE/../ipc -I$BUILD -I$GEM5/src -I$GEM5/include -I$GEM5/ext -I$GEM5/ext/pybind11/include -I$GEM5/src/systemc/ext/systemc_home/include -I$GEM5/src/systemc/ext $(python3-config --includes) -idirafter $SCC"
objs=()
for f in "$HERE"/RtlHomeProxy.cc "$HERE"/RnfTlmChannel.cc "$HERE"/ChiShmHome.cc "$HERE"/ChiTlmMonitor.cc "${gens[@]}" "$OUT/debug_RtlHome.cc"; do
  o=$OUT/$(basename "$f" .cc).o
  stale=0
  for d in "$f" "$HERE"/*.hh "$OUT"/params/*.hh "$HERE/../ipc/chi_hnf_ipc.hh"; do [ "$d" -nt "$o" ] && stale=1; done
  if [ $stale = 1 ]; then echo "  CXX $(basename "$f")"; $CXX $INC -c "$f" -o "$o"; fi
  objs+=("$o")
done

# The libraries gem5.opt itself needs, by file.
libs=$(ldd "$BUILD/gem5.opt" | awk '$3 ~ /^\// {print $3}' | grep -vE '/(libc|ld-linux[^/]*)\.so')
# shellcheck disable=SC2086
nice -n 10 g++ -o "$OUT/gem5.opt" "@$OUT/objects" "${objs[@]}" $(tr '\n' ' ' < "$OUT/archives") \
  -rdynamic -Wl,--strip-debug -Wl,--no-as-needed $libs -ldl -lrt -lpthread
ls -la "$OUT/gem5.opt"
