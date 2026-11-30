#!/usr/bin/env python3
"""noise.py <workload>...: Ruby's own variability vs UnifiedRNF's error.

Each workload is run with both models at several small DRAM latency offsets
(legs <model>-m<offset>ps, offset 0 = the plain <model> leg; see noise.sh).
Per workload it prints the end cycles of both models at every offset, then:
  ruby spread   (max - min) / mean of Ruby's end cycles over the offsets:
                how much the reference moves under perturbations that should
                not matter
  ruby sd       their standard deviation / mean
  unified err   unified vs Ruby at the same offset (paired), mean and max |.|
An error below the spread means the model is as close to Ruby as Ruby is to
itself under these perturbations.
"""
import os, re, statistics, sys
from compare import S, load, cpus

def end_cycles(d):
    return max(d[f"system.{c}.numCycles"] for c in cpus(d))

def legs(wl, model):
    out = {}
    for name in os.listdir(f"{S}/{wl}"):
        m = re.fullmatch(model + r"(?:-m([+-]?\d+)ps)?", name)
        if m:
            d = load(wl, name)
            if d:
                out[int(m.group(1) or 0)] = end_cycles(d)
    return out

rows = []
for wl in sys.argv[1:]:
    r, u = legs(wl, "ruby"), legs(wl, "unified")
    offs = sorted(set(r) & set(u))
    if len(offs) < 2:
        print(f"{wl}: need both models at >= 2 offsets"); continue
    print(f"== {wl}")
    print(f"  {'offset ps':>10s}{'ruby':>14s}{'unified':>14s}{'diff':>9s}")
    errs = []
    for o in offs:
        e = 100 * (u[o] - r[o]) / r[o]; errs.append(e)
        print(f"  {o:>+10d}{r[o]:14.0f}{u[o]:14.0f}{e:+8.2f}%")
    rv = [r[o] for o in offs]; mean = statistics.mean(rv)
    spread = 100 * (max(rv) - min(rv)) / mean
    sd = 100 * statistics.pstdev(rv) / mean
    ma = statistics.mean(abs(e) for e in errs); mx = max(abs(e) for e in errs)
    rows.append((wl, len(offs), spread, sd, ma, mx))
    print()
print(f"{'workload':26s}{'offsets':>8s}{'ruby spread':>13s}{'ruby sd':>9s}"
      f"{'unif |err| mean':>17s}{'max':>7s}")
for wl, n, spread, sd, ma, mx in rows:
    print(f"{wl:26s}{n:8d}{spread:12.2f}%{sd:8.2f}%{ma:16.2f}%{mx:6.2f}%")
