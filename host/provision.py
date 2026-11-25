#!/usr/bin/env python3
"""Provision the LoRa link key into both boards (STRIDE S/T/I, checklist "default credentials").

Generates a fresh random AES-128 key on this PC, resets each board, and types
`KEY <hex>` into its 3 s boot window over USB:
  - ESP32 base station: stored in NVS (Preferences namespace "guard")
  - Uno edge node:      stored in EEPROM
The key is never written to disk, printed, or committed. Each board answers with a fingerprint
(first 4 bytes of SHA-256(key)); the script checks both match the key it generated.

Re-keying: the Uno must get FORGET first (--forget does that); the ESP32 only replaces or
forgets an existing key while BUTTON 2 (D33) is held as it boots (the script asks you to).

Usage:
    host/.venv/bin/python host/provision.py                 # auto-detect both boards
    host/.venv/bin/python host/provision.py --forget        # re-key (hold ESP32 button 2)
    host/.venv/bin/python host/provision.py --check         # just report keyed / fingerprints
"""
import argparse
import hashlib
import json
import re
import secrets
import sys
import time

import serial
from serial.tools import list_ports

ESP32_VIDS = {0x10C4, 0x1A86}   # CP210x, CH34x
UNO_VIDS = {0x2341, 0x2A03}     # Arduino (Uno R3 16U2)


def find(vids, override):
    if override:
        return override
    for p in list_ports.comports():
        if p.vid in vids:
            return p.device
    return None


def fingerprint(key: bytes) -> str:
    return hashlib.sha256(key).digest()[:4].hex().upper()


def read_until(s, pattern, timeout):
    """Reads lines until one matches `pattern`; returns (match, all_lines)."""
    lines, end = [], time.time() + timeout
    while time.time() < end:
        b = s.readline()
        if not b:
            continue
        line = b.decode(errors="replace").strip()
        lines.append(line)
        m = re.search(pattern, line)
        if m:
            return m, lines
    return None, lines


def open_esp32(port):
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = port, 115200, 0.2
    s.dtr = s.rts = False
    s.open()
    s.rts = True; time.sleep(0.1); s.rts = False   # pulse EN: reset into the app (DTR stays off)
    return s


def open_uno(port):
    return serial.Serial(port, 115200, timeout=0.2)  # opening the port resets the Uno (DTR)


def provision_esp32(port, key, forget, check):
    print(f"ESP32 on {port}")
    if forget:
        input("  Hold BUTTON 2 (D33) on the base station, then press Enter (keep holding ~2 s)... ")
    s = open_esp32(port)
    m, _ = read_until(s, r'\{"type":"key_window".*\}', 8)
    if not m:
        sys.exit("  ESP32: no key_window line (is the guard firmware flashed?)")
    win = json.loads(m.group(0))
    print(f"  before: keyed={win['keyed']} fp={win['key_fp']} button2_held={win['button2_held']}")
    if check:
        s.close()
        return win["key_fp"]
    if forget:
        s.write(b"FORGET\n")
        m, _ = read_until(s, r'\{"type":"key".*\}', 2)
        print("  FORGET ->", json.loads(m.group(0))["result"] if m else "no reply")
    s.write(f"KEY {key.hex()}\n".encode())
    m, _ = read_until(s, r'\{"type":"key".*\}', 3)
    s.close()
    if not m:
        sys.exit("  ESP32: no reply to KEY")
    r = json.loads(m.group(0))
    print(f"  KEY -> {r['result']} fp={r['key_fp']}")
    return r["key_fp"] if r["result"] == "stored" else None


def provision_uno(port, key, forget, check):
    print(f"Uno on {port}")
    s = open_uno(port)
    m, lines = read_until(s, r"# KEY window", 6)
    if not m:
        sys.exit("  Uno: no KEY window line (is a guard edge build flashed?)")
    if check:
        m, _ = read_until(s, r"# (keyed fp=([0-9A-F]{8})|NOT KEYED)", 5)
        s.close()
        fp = m.group(2) if m and m.group(2) else "none"
        print(f"  keyed fp={fp}")
        return fp
    if forget:
        s.write(b"FORGET\n")
        m, _ = read_until(s, r"# KEY forgotten", 2)
        print("  FORGET ->", "ok" if m else "no reply")
    s.write(f"KEY {key.hex()}\n".encode())
    m, _ = read_until(s, r"# KEY (stored fp=([0-9A-F]{8})|refused.*)", 3)
    s.close()
    if not m:
        sys.exit("  Uno: no reply to KEY")
    print("  KEY ->", m.group(1))
    return m.group(2)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--esp32", help="ESP32 serial port (default: auto-detect)")
    ap.add_argument("--uno", help="Uno serial port (default: auto-detect)")
    ap.add_argument("--forget", action="store_true", help="erase existing keys first (re-key)")
    ap.add_argument("--check", action="store_true", help="only report whether boards are keyed")
    a = ap.parse_args()

    esp, uno = find(ESP32_VIDS, a.esp32), find(UNO_VIDS, a.uno)
    if not esp or not uno:
        sys.exit(f"Need both boards on USB (found ESP32={esp}, Uno={uno}); use --esp32/--uno")

    key = secrets.token_bytes(16)
    want = fingerprint(key)
    fp_esp = provision_esp32(esp, key, a.forget, a.check)
    fp_uno = provision_uno(uno, key, a.forget, a.check)
    del key

    if a.check:
        ok = fp_esp == fp_uno and fp_esp not in (None, "none")
        print("MATCH: both boards hold the same key" if ok else "MISMATCH or not keyed")
        return 0 if ok else 1
    ok = fp_esp == want and fp_uno == want
    print(f"expected fp={want}: " + ("OK, both boards provisioned with the new key" if ok else
          "FAILED (a board refused or kept an old key; re-run with --forget)"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
