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

Cloud credentials (ESP32 only, see base-station/include/guard_cloud.h):
  The base station stores up to 3 Wi-Fi networks and joins the strongest one it can see, so
  store your phone hotspot AND your home Wi-Fi once and it picks the right one by itself.
  Passwords are typed with getpass (not echoed), sent over USB, never saved on this PC.
  Close the logger first: only one program can hold the serial port.

Usage:
    host/.venv/bin/python host/provision.py                 # auto-detect both boards
    host/.venv/bin/python host/provision.py --forget        # re-key (hold ESP32 button 2)
    host/.venv/bin/python host/provision.py --check         # just report keyed / fingerprints
    host/.venv/bin/python host/provision.py --wifi          # list saved Wi-Fi, add/replace one
    host/.venv/bin/python host/provision.py --wifi-clear 2  # forget Wi-Fi slot 2
    host/.venv/bin/python host/provision.py --mqtt          # new broker host/user/password (hold button 2)
"""
import getpass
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


# ------------------------------------------------------------------ cloud credentials (ESP32)

def esp32_boot_config(port):
    """Resets the ESP32, sends nothing, returns (key_window, cloud config) from its boot lines."""
    s = open_esp32(port)
    m, _ = read_until(s, r'\{"type":"key_window".*\}', 8)
    if not m:
        sys.exit("  ESP32: no key_window line (is the guard firmware flashed?)")
    win = json.loads(m.group(0))
    m, _ = read_until(s, r'\{"type":"cloud","event":"config".*\}', 6)
    s.close()
    return win, (json.loads(m.group(0)) if m else None)


def esp32_send(port, lines, button2=False, watch_wifi=False):
    """Resets the ESP32 and types `lines` into its boot window; prints each reply."""
    if button2:
        input("  Hold BUTTON 2 (D33) on the base station, then press Enter (keep holding ~2 s)... ")
    s = open_esp32(port)
    if not read_until(s, r'"type":"key_window"', 8)[0]:
        sys.exit("  ESP32: no key_window line")
    ok = True
    for line in lines:
        s.write((line + "\n").encode())
        m, _ = read_until(s, r'\{"type":"cloud_prov".*\}', 2)
        r = json.loads(m.group(0)) if m else {"field": line.split(" ")[0], "result": "no reply"}
        print(f"  {r['field']}: {r['result']}")
        ok = ok and r["result"] in ("stored", "cleared")
    if watch_wifi and ok:
        print("  waiting for the board to join Wi-Fi and the broker (up to 60 s)...")
        m, _ = read_until(s, r'"event":"(mqtt_up|mqtt_fail)"', 60)
        print("  " + ("connected to Wi-Fi and the broker" if m and m.group(1) == "mqtt_up" else
                      "broker connect FAILED (check the broker login)" if m else
                      "no connection yet: is that network in range and 2.4 GHz? (iPhone: Maximize Compatibility)"))
    s.close()
    return ok


def show_wifi(cfg):
    nets = (cfg or {}).get("wifi") or ["", "", ""]
    print("  saved Wi-Fi networks:")
    for i, ssid in enumerate(nets):
        print(f"    slot {i + 1}: {ssid or '(empty)'}")
    return nets


def cloud_wifi(port, clear_slot=None):
    print(f"ESP32 on {port}")
    _, cfg = esp32_boot_config(port)
    nets = show_wifi(cfg)
    if clear_slot:
        sfx = "" if clear_slot == 1 else str(clear_slot)
        return esp32_send(port, [f"WIFI_SSID{sfx}", f"WIFI_PASS{sfx}"])
    default = next((i + 1 for i, n in enumerate(nets) if not n), 1)
    slot = int(input(f"  slot to set [1-3, default {default}]: ").strip() or default)
    if slot not in (1, 2, 3):
        sys.exit("  slot must be 1, 2 or 3")
    ssid = input("  Wi-Fi name (SSID, 2.4 GHz): ").strip()
    if not ssid:
        sys.exit("  empty SSID, nothing changed")
    pw = getpass.getpass("  Wi-Fi password (hidden, empty for an open network): ")
    sfx = "" if slot == 1 else str(slot)
    ok = esp32_send(port, [f"WIFI_SSID{sfx} {ssid}", f"WIFI_PASS{sfx} {pw}"], watch_wifi=True)
    del pw
    return ok


def cloud_mqtt(port):
    print(f"ESP32 on {port}")
    host = input("  broker address (EMQX Overview, e.g. abc123de.ala.us-east-1.emqxsl.com): ").strip()
    user = input("  broker username (the DEVICE login, not the dashboard one): ").strip()
    pw = getpass.getpass("  broker password (hidden): ")
    if not host or not user:
        sys.exit("  host and username are required")
    ok = esp32_send(port, [f"MQTT_HOST {host}", f"MQTT_USER {user}", f"MQTT_PASS {pw}"], button2=True, watch_wifi=True)
    del pw
    return ok


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--esp32", help="ESP32 serial port (default: auto-detect)")
    ap.add_argument("--uno", help="Uno serial port (default: auto-detect)")
    ap.add_argument("--forget", action="store_true", help="erase existing keys first (re-key)")
    ap.add_argument("--check", action="store_true", help="only report whether boards are keyed")
    ap.add_argument("--wifi", action="store_true", help="ESP32: list saved Wi-Fi networks and add/replace one")
    ap.add_argument("--wifi-clear", type=int, choices=(1, 2, 3), metavar="SLOT", help="ESP32: forget one Wi-Fi slot")
    ap.add_argument("--mqtt", action="store_true", help="ESP32: set broker host/user/password (needs button 2)")
    a = ap.parse_args()

    if a.wifi or a.wifi_clear or a.mqtt:
        esp = find(ESP32_VIDS, a.esp32)
        if not esp:
            sys.exit("No ESP32 found on USB (use --esp32 PORT); close the logger if it is running")
        ok = cloud_mqtt(esp) if a.mqtt else cloud_wifi(esp, a.wifi_clear)
        return 0 if ok else 1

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
