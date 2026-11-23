#!/usr/bin/env python3
"""Analyse the `warmup` edge build: how long until A0 is usable after the heater switches on?

Usage: host/.venv/bin/python host/warmup_analysis.py [logs/run_… | path/to/events.json ...]
       (default: newest run in logs/)

For each heater-on phase it reports, per off-time:
  peak        highest A0 in the window and when (the cold-start transient)
  final       median A0 over the last 20 s (the "settled" value)
  t_ready     first t after which A0 stays within TOL of `final` until the end
  t_ready_thr first t after which A0 stays below THRESH (alarm-safe, no false WARNING)
Suggested warm-up = worst t_ready over cycles with that off-time, +30 % margin.
"""
import json, statistics, sys
from collections import defaultdict
from pathlib import Path

TOL = 5       # counts: "close enough to settled" (measured baseline ~38, WARNING = 150)
THRESH = 100  # counts: reading below this can't false-trigger WARNING (150)
MARGIN = 1.3

def load(paths):
    cycles = defaultdict(dict)  # (file, cycle) -> {"off": s, "pts": {t: a0}}
    for p in paths:
        for line in p.read_text().splitlines():
            try:
                raw = json.loads(line).get("raw", "")
            except json.JSONDecodeError:
                continue
            if raw.startswith("#W,"):
                try:
                    _, c, off, t, a0 = raw.split(",")
                    d = cycles[(str(p), int(c))]
                    d["off"] = int(off); d.setdefault("pts", {})[int(t)] = int(a0)
                except ValueError:
                    pass
    return cycles

def t_ready(pts, ok):
    ts = sorted(pts)
    last_bad = None
    for t in ts:
        if not ok(pts[t]): last_bad = t
    if last_bad is None: return ts[0]
    return None if last_bad == ts[-1] else ts[ts.index(last_bad) + 1]

def main():
    args = [Path(a) for a in sys.argv[1:]]
    if not args:
        runs = sorted(Path("logs").glob("run_*"))
        if not runs: sys.exit("no logs/ runs found")
        args = [runs[-1]]
    files = []
    for a in args:
        files += sorted(a.glob("hour_*/events.json")) if a.is_dir() else [a]
    cycles = load(files)
    if not cycles: sys.exit("no #W lines found: was the `warmup` build running under logger.py?")

    by_off = defaultdict(list)
    for (f, c), d in sorted(cycles.items()):
        pts = d["pts"]
        if len(pts) < 60: continue  # incomplete cycle
        final = statistics.median(pts[t] for t in sorted(pts)[-20:])
        pk_t = max(pts, key=pts.get)
        r = dict(cycle=c, final=final, peak=pts[pk_t], peak_t=pk_t,
                 ready=t_ready(pts, lambda a: abs(a - final) <= TOL),
                 ready_thr=t_ready(pts, lambda a: a < THRESH) if final < THRESH else None)
        by_off[d["off"]].append(r)

    fmt = lambda v: "never" if v is None else f"{v}s"
    print(f"TOL=±{TOL} counts of settled value; THRESH={THRESH}\n")
    print(f"{'off':>6} {'cyc':>4} {'final':>6} {'peak':>5} {'@t':>4} {'t_ready':>8} {'t_ready<thr':>12}")
    for off in sorted(by_off):
        for r in by_off[off]:
            print(f"{'cold' if off < 0 else str(off)+'s':>6} {r['cycle']:>4} {r['final']:>6.0f} {r['peak']:>5} "
                  f"{r['peak_t']:>4} {fmt(r['ready']):>8} {fmt(r['ready_thr']):>12}")
    print("\nSuggested warm-up per off-time (worst case + margin):")
    for off in sorted(by_off):
        if off < 0: continue
        w = [r["ready"] for r in by_off[off]]
        if None in w: print(f"  off {off:>3}s: did not settle within the window"); continue
        print(f"  off {off:>3}s: worst t_ready {max(w)} s -> use ~{round(max(w) * MARGIN)} s")

if __name__ == "__main__":
    main()
