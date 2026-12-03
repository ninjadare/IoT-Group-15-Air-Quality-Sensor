#!/usr/bin/env python3
"""PC host logger + terminal dashboard (vertical slice).

Reads JSON lines from the ESP32 base station over USB serial, prints each reading to the
terminal, and appends every line received to append-only log files:

    logs/run_<YYYYmmdd-HHMMSS>/hour_NN/readings.json   one JSON object per line (readings)
    logs/run_<YYYYmmdd-HHMMSS>/hour_NN/events.json     base-station boot/heartbeat/debug lines,
                                                        state/fan/reject/cloud events, and the
                                                        dashboard summary snapshot every 60 s
Turn a finished run into numbers + graphs with host/session_report.py.

NN is hours since the run started (hour_00 ... hour_71 for the 72 h test). Every record keeps
the exact serial line ("raw") plus the PC receive time, and is fsync'd immediately, so the
log is a record of what the server actually received (STRIDE "R" mitigation).

Tamper evidence: every record carries "prev_hash" = SHA-256 of the previous record line of the
same file kind (readings / events), chained across the hour folders. Editing, inserting or
deleting a line breaks the chain; host/verify_logs.py finds the first broken line and also
checks the base station's ES256 signatures ({"type":"sig"} lines) against the keys pinned in
host/trusted_log_keys.json.

Usage:
    host/.venv/bin/python host/logger.py                 # auto-detect the ESP32 (CP2102)
    host/.venv/bin/python host/logger.py --port /dev/cu.usbmodem2101   # read the Uno directly (debug)
"""

import argparse
import hashlib
import json
import os
import sys
import time
from datetime import datetime, timezone
from pathlib import Path

import serial
from serial.tools import list_ports

ESP32_VIDS = {0x10C4, 0x1A86}  # CP210x, CH34x
REPO = Path(__file__).resolve().parent.parent

DIM, RED, YEL, GRN, RST = "\033[2m", "\033[31m", "\033[33m", "\033[32m", "\033[0m"
BOLD = "\033[1m"
STATE_COLOR = {"NORMAL": GRN, "WARNING": YEL, "CRITICAL": RED, "NO_DATA": YEL}


def find_port():
    for p in list_ports.comports():
        if p.vid in ESP32_VIDS:
            return p.device
    return None


def open_serial(port, baud):
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = port, baud, 1.0
    s.dtr = s.rts = False  # don't hold the ESP32 in reset / bootloader on open
    s.open()
    time.sleep(0.2)
    s.reset_input_buffer()  # drop stale bytes the OS buffered while nobody was reading
    return s


class HourlyLog:
    def __init__(self, root: Path):
        self.start = time.time()
        self.dir = root / f"run_{datetime.now().strftime('%Y%m%d-%H%M%S')}"
        self.dir.mkdir(parents=True, exist_ok=True)
        self.prev = {}  # kind -> SHA-256 hex of the last line written

    @staticmethod
    def genesis(run_name: str, kind: str) -> str:
        return hashlib.sha256(f"{run_name}/{kind}".encode()).hexdigest()

    def write(self, kind: str, record: dict):
        hour = int((time.time() - self.start) // 3600)
        d = self.dir / f"hour_{hour:02d}"
        d.mkdir(exist_ok=True)
        record = {**record, "prev_hash": self.prev.get(kind) or self.genesis(self.dir.name, kind)}
        line = json.dumps(record, separators=(",", ":"))
        self.prev[kind] = hashlib.sha256(line.encode()).hexdigest()
        with open(d / f"{kind}.json", "a", encoding="utf-8") as f:
            f.write(line + "\n")
            f.flush()
            os.fsync(f.fileno())


def classify(msg):
    """Returns (kind, reading_dict_or_None) for a parsed line."""
    if not isinstance(msg, dict):
        return "events", None
    if msg.get("type") == "rx":
        reading = msg.get("payload")
        if isinstance(reading, dict):
            return "readings", {**reading, "rssi": msg.get("rssi"), "snr": msg.get("snr"),
                                "base_state": msg.get("state"), "fan": msg.get("fan"),
                                **({"simulated": True} if msg.get("simulated") else {})}
        return "readings", None  # malformed payload: still logged as a reading attempt
    if "node" in msg and "type" not in msg:  # edge JSON read straight off the Uno's USB (debug mode)
        return "readings", msg
    return "events", None


def fmt(v, spec=""):
    return "—" if v is None else format(v, spec)


def show_reading(ts, r, last_seq):
    status = r.get("status", "?")
    color = GRN if status == "ok" else YEL if status == "warmup" else RED
    seq = r.get("seq")
    gap = ""
    if isinstance(seq, int) and last_seq.get(r.get("node")) is not None:
        missed = seq - last_seq[r.get("node")] - 1
        if missed > 0:
            gap = f"  {RED}missed {missed} packet(s){RST}"
        elif missed < 0:
            gap = f"  {YEL}seq reset (edge rebooted?){RST}"
    last_seq[r.get("node")] = seq
    rf = f"  rssi {r['rssi']} dBm snr {r.get('snr')}" if r.get("rssi") is not None else ""
    if r.get("base_state"):
        sc = STATE_COLOR.get(r["base_state"], YEL)
        rf += f"  {sc}{r['base_state']}{RST} fan {'ON' if r.get('fan') else 'off'}"
    sim = f"{YEL}SIM {RST}" if r.get("simulated") else ""
    if r.get("sensor") == "sgp41":
        gas = (f"VOC idx {fmt(r.get('voc_index')):>3}  NOx idx {fmt(r.get('nox_index')):>3}"
               f"  raw {fmt(r.get('sraw_voc'))}/{fmt(r.get('sraw_nox'))}")
    else:
        gas = (f"adc {fmt(r.get('raw_adc')):>4}  {fmt(r.get('voltage'), '.3f')} V  Rs/R0 {fmt(r.get('rs_r0_ratio'))}"
               f"  CO2~{fmt(r.get('ppm_co2_est'))} ppm")
    print(f"{ts[11:19]}  {sim}node {r.get('node','?')}  #{fmt(seq):>5}  {gas}  {color}{status}{RST}{rf}{gap}",
          flush=True)


def run(args):
    log = HourlyLog(Path(args.logs))
    print(f"Logging to {log.dir}")
    last_seq = {}
    while True:
        port = args.port or find_port()
        if not port:
            print(f"{YEL}No ESP32 found; retrying in 3 s (use --port to pick one){RST}")
            time.sleep(3)
            continue
        try:
            s = open_serial(port, args.baud)
            print(f"Connected to {port} @ {args.baud}")
            log.write("events", {"timestamp": now_iso(), "host_event": "serial_open", "port": port})
            while True:
                b = s.readline()
                if not b:
                    continue
                line = b.decode("utf-8", errors="replace").rstrip("\r\n")
                if not line.strip():
                    continue
                handle_line(line, log, last_seq)
        except (serial.SerialException, OSError) as e:
            print(f"{RED}Serial error: {e}; reconnecting in 3 s{RST}")
            log.write("events", {"timestamp": now_iso(), "host_event": "serial_error", "error": str(e)})
            time.sleep(3)


def now_iso():
    return datetime.now(timezone.utc).isoformat(timespec="milliseconds").replace("+00:00", "Z")


def handle_line(line, log, last_seq):
    ts = now_iso()
    try:
        msg = json.loads(line) if line.lstrip().startswith("{") else None
    except json.JSONDecodeError:
        msg = None
    kind, reading = classify(msg)
    record = {"timestamp": ts, "raw": line}
    if reading is not None:
        record["reading"] = reading
    elif msg is not None:
        record["msg"] = msg
    log.write(kind, record)

    if reading is not None:
        show_reading(ts, reading, last_seq)
    elif isinstance(msg, dict) and msg.get("type") == "heartbeat":
        lora = "LoRa OK" if msg.get("lora_ok") else f"{RED}LoRa DOWN{RST}{DIM}"
        inj = f"  POT INJECTION (LoRa dropped: {msg.get('lora_dropped', 0)})" if msg.get("injection") else ""
        key = "" if msg.get("keyed", True) else f"  {RED}NOT KEYED (run host/provision.py){RST}{DIM}"
        rej = sum(msg.get(k, 0) for k in ("auth_fail", "replay", "rate_limited", "malformed"))
        rej = (f"  rejected {rej} (auth {msg.get('auth_fail')}, replay {msg.get('replay')},"
               f" rate {msg.get('rate_limited')}, malformed {msg.get('malformed')})") if rej else ""
        print(f"{DIM}{ts[11:19]}  base station alive  {lora}  rx_count {msg.get('rx_count')}"
              f"  {msg.get('state')}  fan {'ON' if msg.get('fan') else 'off'}{inj}{key}{rej}{RST}", flush=True)
    elif isinstance(msg, dict) and msg.get("type") == "reject":
        extra = f" node {msg['node']} boot {msg.get('boot')} seq {msg.get('seq')}" if "node" in msg else ""
        print(f"{RED}{ts[11:19]}  REJECTED packet: {msg.get('reason')}  ({msg.get('len')} B, rssi {msg.get('rssi')}{extra}){RST}", flush=True)
    elif isinstance(msg, dict) and msg.get("type") == "alert":
        why = msg.get("reason")
        detail = (f"{msg.get('rejects_in_window')} rejects in {msg.get('window_s')} s" if why == "rf_flood" else
                  f"edge node {msg.get('node')} rebooted (boot {msg.get('boot_prev')} -> {msg.get('boot')}): "
                  f"power cut, reset, or someone on its USB" if why == "edge_reboot" else
                  f"no packet from the edge {msg.get('after_s')} s after boot: fan ON (fail-safe)" if why == "no_link_since_boot" else
                  json.dumps({k: v for k, v in msg.items() if k not in ("type", "reason")}))
        print(f"{BOLD}{RED}{ts[11:19]}  SECURITY ALERT: {why}  ({detail}){RST}", flush=True)
    elif isinstance(msg, dict) and msg.get("type") == "pubkey":
        src = "ATECC608A" if msg.get("source", "atecc") == "atecc" else "software (NVS)"
        print(f"{BOLD}{ts[11:19]}  log signing key {msg.get('kid')} [{src}]  {msg.get('pubkey', '')[:16]}..."
              f"  (pin once: host/verify_logs.py --pin){RST}", flush=True)
    elif isinstance(msg, dict) and msg.get("type") == "key":
        print(f"{BOLD}{ts[11:19]}  link key: {msg.get('result')}  fp {msg.get('key_fp')}{RST}", flush=True)
    elif isinstance(msg, dict) and msg.get("type") == "sig":
        pass  # signature of the previous line; logged, checked by verify_logs.py
    elif isinstance(msg, dict) and msg.get("type") == "boot":
        a = msg.get("atecc") or {}
        ls = msg.get("log_sign") or {}
        sig = (f"logs signed ({ls.get('source')}, key {ls.get('kid')})" if ls.get("on") or a.get("signing") else
               f"{RED}logs UNSIGNED{RST}{BOLD}")
        key = f"key {msg.get('key_fp')}" if msg.get("keyed") else f"{RED}NOT KEYED{RST}{BOLD}"
        print(f"{BOLD}{ts[11:19]}  BASE STATION BOOT fw {msg.get('fw')} ({msg.get('build')})  reset {msg.get('reset_reason')}"
              f"  {key}  {sig}{RST}", flush=True)
    elif isinstance(msg, dict) and msg.get("type") == "state":
        sc = STATE_COLOR.get(msg.get("to"), YEL)
        print(f"{BOLD}{ts[11:19]}  STATE {msg.get('from')} -> {sc}{msg.get('to')}{RST}{BOLD}"
              f"  ({msg.get('metric', 'adc')} {msg.get('value', msg.get('adc'))}, via {msg.get('source')}){RST}", flush=True)
    elif isinstance(msg, dict) and msg.get("type") == "fan":
        why = f"  ({msg['why']})" if msg.get("why") else ""
        print(f"{BOLD}{ts[11:19]}  VENT FAN {'ON' if msg.get('fan') else 'OFF'}{why}{RST}", flush=True)
    elif isinstance(msg, dict) and msg.get("type") == "summary":
        r, t = msg.get("rejects") or {}, msg.get("triggers") or {}
        print(f"{DIM}{ts[11:19]}  session summary: rx {msg.get('rx')}  missed {msg.get('missed')}  rejected {r.get('total')}"
              f"  WARNING x{t.get('warning')}  CRITICAL x{t.get('critical')}  fan on {msg.get('fan_on_s')} s{RST}", flush=True)
    elif isinstance(msg, dict) and msg.get("type") == "cloud":
        ev = msg.get("event")
        color = GRN if ev in ("wifi_up", "mqtt_up") else DIM if ev == "config" else YEL
        extra = {k: v for k, v in msg.items() if k not in ("type", "event")}
        print(f"{color}{ts[11:19]}  cloud: {ev}  {json.dumps(extra) if extra else ''}{RST}", flush=True)
    elif isinstance(msg, dict) and msg.get("type") == "mode":
        print(f"{BOLD}{ts[11:19]}  pot injection {'ON (pot drives the alarm)' if msg.get('injection') else 'OFF (back to LoRa)'}{RST}", flush=True)
    else:
        print(f"{DIM}{ts[11:19]}  {line}{RST}", flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", help="serial port (default: auto-detect ESP32)")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--logs", default=str(REPO / "logs"), help="log root folder")
    try:
        run(ap.parse_args())
    except KeyboardInterrupt:
        print("\nStopped.")
        sys.exit(0)


if __name__ == "__main__":
    main()
