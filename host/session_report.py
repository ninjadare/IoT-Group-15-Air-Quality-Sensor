#!/usr/bin/env python3
"""Session report: turns one logger run into the numbers and graphs for the write-up.

Reads every hour folder of a run written by host/logger.py and rebuilds what the dashboard
showed (and more) from the raw log, over the WHOLE run: it is not reset by base-station
reboots the way the board's own counters are.

    host/.venv/bin/python host/session_report.py                  # latest run in logs/
    host/.venv/bin/python host/session_report.py logs/run_20261201-090000
    host/.venv/bin/python host/session_report.py --target-hours 72   # also project to 72 h

Writes <run>/report/: report.md (tables to paste into the report), report.json (all numbers),
and PNG graphs (needs matplotlib: host/.venv/bin/pip install -r host/requirements.txt):
    timeline.png     reading over time, thresholds, alarm periods shaded
    histogram.png    distribution of all usable readings
    states.png       share of time in NORMAL / WARNING / CRITICAL / NO_DATA
    hourly.png       usable readings per hour
    rssi.png         LoRa signal strength over time

What is measured vs projected: everything is measured from the log, except the
"projected to N h" column, which scales this run's per-hour rates (packets, missed, rejects,
triggers, reboots, outages) and keeps its percentages. It is a linear extrapolation that assumes
the rest of the test behaves like the measured part; say so wherever you quote it.
"""
import argparse
import json
import statistics
import sys
from datetime import datetime
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
STATES = ["NORMAL", "WARNING", "CRITICAL", "NO_DATA"]
COLORS = {"series": "#2a78d6", "NORMAL": "#0ca30c", "WARNING": "#fab219", "CRITICAL": "#d03b3b",
          "NO_DATA": "#9a9992", "missed": "#eb6834", "text": "#52514e", "grid": "#ecebe7"}
DEFAULT_THRESHOLDS = {"voc_index": (150, 300), "raw_adc": (100, 250)}
BINS = {"voc_index": 25, "raw_adc": 64}


def ts(s):
    return datetime.fromisoformat(s.replace("Z", "+00:00")).timestamp()


def load_run(run: Path):
    """All records of a run in time order: (t, kind, msg)."""
    recs = []
    for f in sorted(run.glob("hour_*/*.json")):
        kind = f.stem
        for line in f.open(encoding="utf-8"):
            try:
                r = json.loads(line)
            except json.JSONDecodeError:
                continue
            msg = None
            raw = r.get("raw")
            if raw and raw.lstrip().startswith("{"):
                try:
                    msg = json.loads(raw)
                except json.JSONDecodeError:
                    pass
            if msg is None and "host_event" in r:
                msg = {"type": "host", "event": r["host_event"]}
            if isinstance(msg, dict):
                recs.append((ts(r["timestamp"]), kind, msg))
    recs.sort(key=lambda x: x[0])
    return recs


def fmt_dur(s):
    s = int(round(s))
    if s < 60:
        return f"{s} s"
    if s < 3600:
        return f"{s // 60} min {s % 60} s"
    return f"{s // 3600} h {(s % 3600) // 60} min"


def analyse(recs):
    t0, t1 = recs[0][0], recs[-1][0]
    out = {"start": datetime.fromtimestamp(t0).isoformat(timespec="seconds"),
           "end": datetime.fromtimestamp(t1).isoformat(timespec="seconds"),
           "duration_h": (t1 - t0) / 3600}
    thresholds = dict(DEFAULT_THRESHOLDS)
    readings = []                      # (t, node, metric, value, rssi, snr)
    seqs = {}                          # (node, edge boot) -> set of seqs heard (accepted or rate-limited)
    node_info = {}
    status_counts = {}
    rejects = {}
    alerts = {}                        # reason -> count (rf_flood, edge_reboot, no_link_since_boot)
    boots = []                         # base-station boots: (t, reset_reason)
    state, state_since, state_time = None, t0, {s: 0.0 for s in STATES}
    trig = {"warning": 0, "critical": 0, "alarm_episodes": 0}
    fan_on, fan_since, fan_time, fan_starts = False, t0, 0.0, 0
    transitions = []                   # (t, to)
    cloud = {"wifi_down": 0, "mqtt_down": 0, "mqtt_connects": 0}
    wifi_up, mqtt_up, mqtt_since, mqtt_up_time, cloud_seen = None, None, t0, 0.0, False
    host_serial_errors = 0
    last_summary = None

    def set_state(t, new):
        nonlocal state, state_since
        if state is not None:
            state_time[state] += t - state_since
        state, state_since = new, t

    for t, kind, m in recs:
        typ = m.get("type")
        if typ == "rx" and isinstance(m.get("payload"), dict):
            p = m["payload"]
            if m.get("simulated"):
                continue
            node = str(p.get("node"))
            info = node_info.setdefault(node, {"rx": 0, "sensor": p.get("sensor", "mq135"), "edge_boots": set(),
                                               "first": t, "last": t})
            info["rx"] += 1
            info["last"] = t
            info["edge_boots"].add(m.get("boot"))
            status_counts[p.get("status")] = status_counts.get(p.get("status"), 0) + 1
            if isinstance(p.get("seq"), int):
                seqs.setdefault((node, m.get("boot")), set()).add(p["seq"])
            if state is None and m.get("state"):
                set_state(t, m["state"])
            if p.get("status") == "ok":
                metric = "voc_index" if p.get("voc_index") is not None else "raw_adc"
                if p.get(metric) is not None:
                    readings.append((t, node, metric, p[metric], m.get("rssi"), m.get("snr")))
        elif typ == "reject":
            rejects[m.get("reason")] = rejects.get(m.get("reason"), 0) + 1
            if m.get("reason") == "rate_limited" and m.get("node") is not None:
                seqs.setdefault((f"{int(m['node']):02d}", m.get("boot")), set()).add(m.get("seq"))
        elif typ == "alert":
            alerts[m.get("reason")] = alerts.get(m.get("reason"), 0) + 1
        elif typ == "boot":
            boots.append((t, m.get("reset_reason")))
            if "voc_warning" in m:
                thresholds["voc_index"] = (m["voc_warning"], m["voc_critical"])
            if "adc_warning" in m:
                thresholds["raw_adc"] = (m["adc_warning"], m["adc_critical"])
            set_state(t, "NO_DATA")
            if fan_on:
                fan_time += t - fan_since
                fan_on = False
            if mqtt_up:
                mqtt_up_time += t - mqtt_since
            mqtt_up = wifi_up = None
        elif typ == "state":
            frm, to = m.get("from"), m.get("to")
            if state is None:
                set_state(t0, frm)
            set_state(t, to)
            transitions.append((t, to))
            if to == "CRITICAL":
                trig["critical"] += 1
            if to == "WARNING" and frm != "CRITICAL":
                trig["warning"] += 1
            if to in ("WARNING", "CRITICAL") and frm in ("NORMAL", "NO_DATA"):
                trig["alarm_episodes"] += 1
        elif typ == "heartbeat":
            if state is None:
                set_state(t, m.get("state", "NO_DATA"))
            # Logger started after the base had already connected (no mqtt_up event seen): trust the heartbeat flag.
            if m.get("mqtt") and mqtt_up is None:
                mqtt_up, mqtt_since, cloud_seen = True, t0, True
        elif typ == "fan":
            if m.get("fan") and not fan_on:
                fan_on, fan_since = True, t
                fan_starts += 1
            elif not m.get("fan") and fan_on:
                fan_time += t - fan_since
                fan_on = False
        elif typ == "cloud":
            cloud_seen = True
            ev = m.get("event")
            if ev == "wifi_down":
                cloud["wifi_down"] += 1
            elif ev == "mqtt_up":
                cloud["mqtt_connects"] += 1
                if not mqtt_up:
                    mqtt_up, mqtt_since = True, t
            elif ev == "mqtt_down":
                cloud["mqtt_down"] += 1
                if mqtt_up:
                    mqtt_up_time += t - mqtt_since
                mqtt_up = False
        elif typ == "summary":
            last_summary = {"logged_at": datetime.fromtimestamp(t).isoformat(timespec="seconds"), **m}
        elif typ == "host" and m.get("event") == "serial_error":
            host_serial_errors += 1

    set_state(t1, state or "NO_DATA")
    if fan_on:
        fan_time += t1 - fan_since
    if mqtt_up:
        mqtt_up_time += t1 - mqtt_since

    # Missed packets = gaps in each (node, edge boot) sequence.
    nodes = {}
    for node, info in sorted(node_info.items()):
        missed = heard = 0
        for (n, _boot), ss in seqs.items():
            if n != node or not ss:
                continue
            ss = {s for s in ss if isinstance(s, int)}
            heard += len(ss)
            missed += (max(ss) - min(ss) + 1) - len(ss)
        node_r = [r for r in readings if r[1] == node]
        rssis = [r[4] for r in node_r if r[4] is not None]
        nodes[node] = {"sensor": info["sensor"], "packets_received": info["rx"], "packets_missed": missed,
                       "delivery_pct": 100 * heard / (heard + missed) if heard + missed else None,
                       "edge_reboots": max(0, len(info["edge_boots"]) - 1),
                       "rssi_mean": statistics.mean(rssis) if rssis else None,
                       "rssi_min": min(rssis) if rssis else None, "rssi_max": max(rssis) if rssis else None}

    metric = statistics.mode([r[2] for r in readings]) if readings else "voc_index"
    vals = [r[3] for r in readings if r[2] == metric]
    stats = {}
    if vals:
        sv = sorted(vals)
        stats = {"count": len(vals), "min": sv[0], "max": sv[-1], "mean": statistics.mean(vals),
                 "median": statistics.median(vals), "p95": sv[min(len(sv) - 1, int(0.95 * len(sv)))]}
    total_state = sum(state_time.values()) or 1
    out.update({
        "metric": metric, "thresholds": thresholds[metric], "reading_stats": stats,
        "packet_status": status_counts, "nodes": nodes,
        "packets_received": sum(n["packets_received"] for n in nodes.values()),
        "packets_missed": sum(n["packets_missed"] for n in nodes.values()),
        "rejects": {"total": sum(rejects.values()), **rejects}, "rf_flood_alerts": alerts.get("rf_flood", 0),
        "edge_reboot_alerts": alerts.get("edge_reboot", 0), "no_link_alerts": alerts.get("no_link_since_boot", 0),
        "triggers": trig, "fan": {"starts": fan_starts, "on_s": fan_time},
        "time_in_state_s": state_time,
        "time_in_state_pct": {s: 100 * v / total_state for s, v in state_time.items()},
        "base_station_boots": [{"at": datetime.fromtimestamp(t).isoformat(timespec="seconds"), "reset_reason": r}
                               for t, r in boots],
        "base_station_unexpected_resets": sum(1 for _, r in boots[1:] if r != "power_on") +
                                          (1 if boots and boots[0][1] not in ("power_on", "external_pin") else 0),
        "cloud": ({**cloud, "mqtt_up_pct": 100 * mqtt_up_time / (t1 - t0)} if cloud_seen else None),
        "logger_serial_errors": host_serial_errors,
        "last_dashboard_summary": last_summary,
    })
    sent = out["packets_received"] + out["packets_missed"]
    out["delivery_pct"] = 100 * out["packets_received"] / sent if sent else None
    return out, readings, transitions, boots


def project(rep, hours):
    """Linear projection of per-hour rates to `hours` (percentages are kept as measured)."""
    h = rep["duration_h"] or 1
    scale = hours / h
    keys = {"packets_received": rep["packets_received"], "packets_missed": rep["packets_missed"],
            "rejects": rep["rejects"]["total"], "warning_triggers": rep["triggers"]["warning"],
            "critical_triggers": rep["triggers"]["critical"], "fan_starts": rep["fan"]["starts"],
            "base_station_unexpected_resets": rep["base_station_unexpected_resets"]}
    if rep["cloud"]:
        keys["broker_disconnects"] = rep["cloud"]["mqtt_down"]
    return {k: round(v * scale, 1) for k, v in keys.items()}


def write_markdown(rep, proj, target, path: Path):
    L = []
    a = L.append
    a(f"# Session report: {path.parent.parent.name}\n")
    a(f"Run {rep['start']} → {rep['end']} (**{rep['duration_h']:.2f} h** measured).\n")
    if proj:
        a(f"Projection to {target} h assumes the measured per-hour rates continue (linear extrapolation).")
    a("\n\n## Link and packets\n")
    a(f"| Metric | Measured ({rep['duration_h']:.1f} h) |" + (f" Projected ({target} h) |" if proj else ""))
    a("|---|---|" + ("---|" if proj else ""))

    def row(name, val, pk=None, pct=False):
        v = f"{val:.1f}%" if pct and val is not None else ("–" if val is None else str(val))
        p = "" if not proj else (f" {proj[pk]} |" if pk else " same |" if pct else " – |")
        a(f"| {name} | {v} |{p}")
    row("Packets received", rep["packets_received"], "packets_received")
    row("Packets missed (seq gaps)", rep["packets_missed"], "packets_missed")
    row("Delivery rate", rep["delivery_pct"], pct=True)
    row("Packets rejected (security checks)", rep["rejects"]["total"], "rejects")
    for k, v in rep["rejects"].items():
        if k != "total":
            row(f"  · {k}", v)
    row("RF-flood alerts", rep["rf_flood_alerts"])
    row("Edge reboot alerts (explain each one)", rep["edge_reboot_alerts"])
    row("No-link-since-boot alerts", rep["no_link_alerts"])
    row("Base-station unexpected resets", rep["base_station_unexpected_resets"], "base_station_unexpected_resets")
    if rep["cloud"]:
        row("Broker disconnects", rep["cloud"]["mqtt_down"], "broker_disconnects")
        row("Cloud (MQTT) uptime", rep["cloud"]["mqtt_up_pct"], pct=True)
    row("Logger serial errors", rep["logger_serial_errors"])

    a("\n## Per node\n")
    a("| Node | Sensor | Received | Missed | Delivery | Edge reboots | RSSI mean (min/max) dBm |")
    a("|---|---|---|---|---|---|---|")
    for n, d in rep["nodes"].items():
        rs = f"{d['rssi_mean']:.1f} ({d['rssi_min']}/{d['rssi_max']})" if d["rssi_mean"] is not None else "–"
        dl = f"{d['delivery_pct']:.2f}%" if d["delivery_pct"] is not None else "–"
        a(f"| {n} | {d['sensor']} | {d['packets_received']} | {d['packets_missed']} | {dl} | {d['edge_reboots']} | {rs} |")

    a("\n## Air quality and alarms\n")
    s = rep["reading_stats"]
    w, c = rep["thresholds"]
    if s:
        a(f"{rep['metric']} over {s['count']} usable readings: min {s['min']}, median {s['median']}, "
          f"mean {s['mean']:.1f}, 95th percentile {s['p95']}, max {s['max']} "
          f"(WARNING ≥ {w}, CRITICAL ≥ {c}).\n")
    a("| Metric | Measured |" + (" Projected |" if proj else ""))
    a("|---|---|" + ("---|" if proj else ""))
    row("WARNING triggered", rep["triggers"]["warning"], "warning_triggers")
    row("CRITICAL triggered", rep["triggers"]["critical"], "critical_triggers")
    row("Fan starts", rep["fan"]["starts"], "fan_starts")
    row("Fan running time", fmt_dur(rep["fan"]["on_s"]))
    a("\n| State | Time | Share |\n|---|---|---|")
    for st in STATES:
        a(f"| {st} | {fmt_dur(rep['time_in_state_s'][st])} | {rep['time_in_state_pct'][st]:.2f}% |")

    a("\n## Base-station boots\n")
    for b in rep["base_station_boots"]:
        a(f"- {b['at']}: {b['reset_reason']}")
    if rep["last_dashboard_summary"]:
        d = rep["last_dashboard_summary"]
        a(f"\n## Dashboard at the end of the run\n\nLast summary snapshot ({d['logged_at']}, counters since the "
          f"base station's last boot, {fmt_dur(d.get('uptime_s', 0))} before): rx {d.get('rx')}, missed {d.get('missed')}, "
          f"rejected {d.get('rejects', {}).get('total')}, WARNING ×{d.get('triggers', {}).get('warning')}, "
          f"CRITICAL ×{d.get('triggers', {}).get('critical')}. Full JSON in report.json.")
    a("\nGraphs: timeline.png, histogram.png, states.png, hourly.png, rssi.png")
    path.write_text("\n".join(L) + "\n", encoding="utf-8")


def plots(rep, readings, transitions, boots, outdir: Path, t_start, t_end):
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
        import matplotlib.dates as mdates
    except ImportError:
        print("matplotlib not installed: skipping graphs (host/.venv/bin/pip install -r host/requirements.txt)")
        return
    plt.rcParams.update({"font.size": 10, "axes.edgecolor": COLORS["grid"], "axes.labelcolor": COLORS["text"],
                         "xtick.color": COLORS["text"], "ytick.color": COLORS["text"], "axes.grid": True,
                         "grid.color": COLORS["grid"], "axes.spines.top": False, "axes.spines.right": False})
    metric = rep["metric"]
    w, c = rep["thresholds"]
    dt = lambda t: datetime.fromtimestamp(t)
    xs = [dt(r[0]) for r in readings if r[2] == metric]
    ys = [r[3] for r in readings if r[2] == metric]
    label = "VOC index (SGP41)" if metric == "voc_index" else "MQ-135 raw ADC"

    # timeline with alarm periods shaded
    fig, ax = plt.subplots(figsize=(11, 4))
    cur, since = None, t_start
    for t, to in transitions + [(t_end, None)]:
        if cur in ("WARNING", "CRITICAL"):
            ax.axvspan(dt(since), dt(t), color=COLORS[cur], alpha=0.15, lw=0)
        cur, since = to, t
    for t, _ in boots:
        ax.axvline(dt(t), color=COLORS["NO_DATA"], lw=1, ls=":")
    ax.plot(xs, ys, color=COLORS["series"], lw=1.5, marker="o", ms=2, label=label)
    ax.axhline(w, color=COLORS["WARNING"], lw=1.5, ls="--", label=f"WARNING ≥ {w}")
    ax.axhline(c, color=COLORS["CRITICAL"], lw=1.5, ls="--", label=f"CRITICAL ≥ {c}")
    ax.set_ylabel(label)
    ax.set_ylim(bottom=0)
    ax.xaxis.set_major_formatter(mdates.DateFormatter("%d %b %H:%M"))
    ax.legend(loc="upper left", frameon=False, ncol=3)
    ax.set_title(f"{label} over the run (shaded = alarm, dotted = base-station boot)", loc="left")
    fig.autofmt_xdate()
    fig.tight_layout(); fig.savefig(outdir / "timeline.png", dpi=150); plt.close(fig)

    # histogram
    if ys:
        b = BINS[metric]
        top = max(max(ys), c) + b
        edges = list(range(0, int(top) + b, b))
        fig, ax = plt.subplots(figsize=(7, 4))
        n, bins, patches = ax.hist(ys, bins=edges, color=COLORS["series"], edgecolor="white", linewidth=2)
        for p, lo in zip(patches, bins):
            if lo >= c:
                p.set_facecolor(COLORS["CRITICAL"])
            elif lo >= w:
                p.set_facecolor(COLORS["WARNING"])
        ax.set_xlabel(label); ax.set_ylabel("readings")
        ax.set_title(f"Distribution of {len(ys)} readings (blue < WARNING, yellow WARNING, red CRITICAL)", loc="left", fontsize=10)
        fig.tight_layout(); fig.savefig(outdir / "histogram.png", dpi=150); plt.close(fig)

    # time in state
    fig, ax = plt.subplots(figsize=(8, 1.8))
    left = 0
    for st in STATES:
        pct = rep["time_in_state_pct"][st]
        ax.barh([0], [pct], left=left, color=COLORS[st], edgecolor="white", linewidth=2)
        if pct > 4:
            ax.text(left + pct / 2, 0, f"{st}\n{pct:.1f}%", ha="center", va="center", fontsize=9,
                    color="black" if st == "WARNING" else "white")
        left += pct
    ax.set_xlim(0, 100); ax.set_yticks([]); ax.set_xlabel("% of run"); ax.grid(False)
    ax.set_title("Time in each base-station state", loc="left")
    fig.tight_layout(); fig.savefig(outdir / "states.png", dpi=150); plt.close(fig)

    # usable readings per hour (dips = missed packets, edge in warm-up, or link down)
    hours = int((t_end - t_start) // 3600) + 1
    rx_h = [0] * hours
    for r in readings:
        rx_h[int((r[0] - t_start) // 3600)] += 1
    fig, ax = plt.subplots(figsize=(9, 3.5))
    ax.bar(range(hours), rx_h, color=COLORS["series"], label="usable readings received")
    ax.set_xlabel("hour of run"); ax.set_ylabel("readings")
    ax.set_title(f"Readings per hour (total missed packets: {rep['packets_missed']})", loc="left")
    ax.legend(frameon=False)
    fig.tight_layout(); fig.savefig(outdir / "hourly.png", dpi=150); plt.close(fig)

    # RSSI
    rx = [(dt(r[0]), r[4]) for r in readings if r[4] is not None]
    if rx:
        fig, ax = plt.subplots(figsize=(11, 3))
        ax.plot([a for a, _ in rx], [b for _, b in rx], color=COLORS["series"], lw=1)
        ax.set_ylabel("RSSI (dBm)")
        ax.xaxis.set_major_formatter(mdates.DateFormatter("%d %b %H:%M"))
        ax.set_title("LoRa signal strength at the base station", loc="left")
        fig.autofmt_xdate()
        fig.tight_layout(); fig.savefig(outdir / "rssi.png", dpi=150); plt.close(fig)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run", nargs="?", help="run folder (default: latest logs/run_*)")
    ap.add_argument("--target-hours", type=float, help="also project per-hour rates to this many hours (e.g. 72)")
    a = ap.parse_args()
    run = Path(a.run) if a.run else max((REPO / "logs").glob("run_*"), default=None)
    if not run or not run.is_dir():
        sys.exit("No run folder found")
    recs = load_run(run)
    if not recs:
        sys.exit(f"{run}: no log records")
    rep, readings, transitions, boots = analyse(recs)
    proj = project(rep, a.target_hours) if a.target_hours else None
    if proj:
        rep["projection"] = {"target_hours": a.target_hours, "method": "linear per-hour rates", **proj}
    out = run / "report"
    out.mkdir(exist_ok=True)
    (out / "report.json").write_text(json.dumps(rep, indent=2, default=str), encoding="utf-8")
    write_markdown(rep, proj, a.target_hours and int(a.target_hours), out / "report.md")
    plots(rep, readings, transitions, boots, out, recs[0][0], recs[-1][0])
    print(f"{run.name}: {rep['duration_h']:.2f} h, {rep['packets_received']} packets, {rep['packets_missed']} missed, "
          f"{rep['rejects']['total']} rejected, WARNING x{rep['triggers']['warning']}, CRITICAL x{rep['triggers']['critical']}")
    print(f"Report: {out / 'report.md'}")


if __name__ == "__main__":
    main()
