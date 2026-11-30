#!/usr/bin/env python3
"""compare.py [--brief] [--ref LEG] [--test LEG] <workload>...

Ruby L1/L2 (reference) vs UnifiedRNF on runs made by run.sh: per-core and
end cycles, L3 request counts and mean latencies per request type, and
L1<->L2 link message counts and wait per message. --brief: one line per
workload. Legs are run directories under $RUNS/<workload>/ (default ruby and
unified; e.g. --ref ruby-mem+1ns). stats.txt may be gzipped.
"""
import argparse, gzip, os, re, sys
S = os.environ.get("RUNS", os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "runs", "unified"))
P = 500                     # ticks per core cycle (2 GHz)
H = "system.cache_hierarchy."
L3 = H + "l3_caches."

def load(wl, leg):
    d = {}
    base = f"{S}/{wl}/{leg}/stats.txt"
    f = base if os.path.exists(base) else base + ".gz"
    if not os.path.exists(f):
        return None
    for ln in (gzip.open(f, "rt") if f.endswith(".gz") else open(f)):
        p = ln.split()
        if len(p) >= 2 and not ln.startswith("-"):
            try: d[p[0]] = float(p[1])
            except ValueError: pass
    d["host_s"] = float(open(f"{S}/{wl}/{leg}/host.txt").read().split("host_s=")[1])
    return d

def cpus(d):
    return sorted({m.group(1) for k in d
                   for m in [re.match(r"system\.(cpu\d*)\.numCycles$", k)] if m},
                  key=lambda c: int(c[3:] or 0))

def links_ruby(d, n):
    """per-link (msgs, wait cycles) summed over cores; router/throttle
    numbering of L3CacheHierarchy with --cores-per-cluster 1."""
    R = H + "ruby_system.network.routers"
    out = {}
    def add(name, r, t):
        k = f"{R}{r}.throttle{t:02d}."
        m = d.get(k + "total_msg_count", 0); w = d.get(k + "total_msg_wait_time", 0) / P
        a = out.setdefault(name, [0, 0]); a[0] += m; a[1] += w
    for c in range(n):
        add("dUp", 2 * c, 1); add("iUp", 2 * c + 1, 1)
        add("l2In", 2 * n + c, 0); add("dDown", 2 * n + c, 1); add("iDown", 2 * n + c, 2)
    return out

def links_unified(d):
    out = {}
    for k, v in d.items():
        m = re.match(r".*rnfs\d*\.unified\.link(Msgs|Wait)::(\w+)$", k)
        if m:
            a = out.setdefault(m.group(2), [0, 0])
            a[0 if m.group(1) == "Msgs" else 1] += v
    return out

def pct(a, b):
    return f"{100*(b-a)/a:+6.1f}%" if a else "    -  "

def report(wl, brief, ref, test):
    r, u = load(wl, ref), load(wl, test)
    if not r or not u:
        print(f"{wl}: missing run"); return None
    cs = cpus(r)
    end_r = max(r[f"system.{c}.numCycles"] for c in cs)
    end_u = max(u[f"system.{c}.numCycles"] for c in cs)
    if brief:
        return wl, len(cs), end_r, end_u, r["host_s"], u["host_s"], r, u
    print(f"== {wl} ({len(cs)} cores)")
    print(f"  {'':30s}{'ruby':>14s}{'unified':>14s}    diff")
    def row(name, a, b, fmt="14.6g"):
        print(f"  {name:30s}{a:{fmt}}{b:{fmt}}  {pct(a, b)}")
    row("host s", r["host_s"], u["host_s"], "14.1f")
    row("end cycles (max over cores)", end_r, end_u)
    for c in cs:
        row(f"{c} cycles", r[f"system.{c}.numCycles"], u[f"system.{c}.numCycles"])
    keys = set(r) | set(u)
    for k in sorted(keys):
        m = re.match(re.escape(L3) + r"inTransLatHist\.([A-Za-z_]+)::samples$", k)
        if m:
            ty = m.group(1); lk = k.replace("::samples", "::mean")
            row(f"L3 in {ty} n", r.get(k, 0), u.get(k, 0))
            row(f"   mean lat (L3 cy)", r.get(lk, 0), u.get(lk, 0), "14.2f")
    for k in sorted(keys):
        m = re.match(re.escape(L3) + r"outTransLatHist\.([A-Za-z_]+)::samples$", k)
        if m:
            ty = m.group(1); lk = k.replace("::samples", "::mean")
            row(f"L3 out {ty} n", r.get(k, 0), u.get(k, 0))
            row(f"   mean lat (L3 cy)", r.get(lk, 0), u.get(lk, 0), "14.2f")
    lr, lu = links_ruby(r, len(cs)), links_unified(u)
    print(f"  {'link':8s}{'ruby msgs':>12s}{'model msgs':>12s}{'ruby wait/msg':>15s}{'model wait/msg':>16s}")
    for name in ("dUp", "dDown", "iUp", "iDown", "l2In"):
        a, b = lr.get(name, [0, 0]), lu.get(name, [0, 0])
        print(f"  {name:8s}{a[0]:12.0f}{b[0]:12.0f}{(a[1]/a[0] if a[0] else 0):15.2f}{(b[1]/b[0] if b[0] else 0):16.2f}")
    print()

def main():
    ap = argparse.ArgumentParser(usage=__doc__.splitlines()[0])
    ap.add_argument("--brief", action="store_true")
    ap.add_argument("--ref", default="ruby")
    ap.add_argument("--test", default="unified")
    ap.add_argument("workloads", nargs="+")
    a = ap.parse_args()
    brief = a.brief
    rows = [x for x in (report(w, brief, a.ref, a.test) for w in a.workloads) if x]
    if brief:
        print(f"{'workload':26s}{'cores':>6s}{'ruby cycles':>14s}{'unified':>14s}{'diff':>9s}"
              f"{'L3 reqs diff':>14s}{'host ruby':>11s}{'host unif':>11s}")
        for wl, n, er, eu, hr, hu, r, u in rows:
            def l3n(d):
                return sum(v for k, v in d.items()
                           if re.match(re.escape(L3) + r"inTransLatHist\.\w+::samples$", k))
            print(f"{wl:26s}{n:6d}{er:14.0f}{eu:14.0f}{pct(er, eu):>9s}"
                  f"{pct(l3n(r), l3n(u)):>14s}{hr:11.1f}{hu:11.1f}")


if __name__ == "__main__":
    main()
