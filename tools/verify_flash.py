#!/usr/bin/env python3
"""Check that both boards run EXACTLY the firmware built from this git commit (security review
finding 5). FW_GIT in the boot lines is only a string a modified firmware could fake; this reads
the flash back over USB and compares it byte for byte with a fresh build.

    ~/.platformio/penv/bin/python tools/verify_flash.py                 # build, then check both boards
    ~/.platformio/penv/bin/python tools/verify_flash.py --build-only    # just print the image hashes
    ~/.platformio/penv/bin/python tools/verify_flash.py --esp-port /dev/cu.SLAB_USBtoUART --uno-port /dev/cu.usbmodem2101
    (Windows: %USERPROFILE%\.platformio\penv\Scripts\python tools\verify_flash.py --esp-port COM4 --uno-port COM5;
     ports are only auto-detected on macOS/Linux.)

Run it right before starting the 72 h logger and again right after stopping it (the logger has to
be stopped: it holds the ESP32's port). Paste the output into the run notes.
Side effects: both boards are RESET (esptool and the Uno bootloader need that), nothing is
written. The Uno reset bumps its boot counter, so a running base station logs one expected
{"type":"alert","reason":"edge_reboot"}. Note the time.

Limits: the check trusts each board's bootloader to report its flash honestly (no secure boot on
kit boards), and the Uno EEPROM (link key, boot counter) is data, not compared.
Exit code 0 = both match, 1 = mismatch or a board missing, 2 = build error.
"""
import argparse
import glob
import hashlib
import os
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
PIO_HOME = Path(os.environ.get("PLATFORMIO_CORE_DIR", Path.home() / ".platformio"))
PENV_BIN = PIO_HOME / "penv" / ("Scripts" if os.name == "nt" else "bin")  # Windows venvs use Scripts/
PIO = PENV_BIN / "pio"
PY = PENV_BIN / "python"


def sh(cmd, **kw):
    print("  $ " + " ".join(str(c) for c in cmd), flush=True)
    return subprocess.run([str(c) for c in cmd], **kw)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def git(*args):
    return subprocess.run(["git", *args], cwd=REPO, capture_output=True, text=True).stdout.strip()


def find_port(patterns):
    for p in patterns:
        hits = sorted(glob.glob(p))
        if hits:
            return hits[0]
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--base-env", default="esp32dev")
    ap.add_argument("--edge-env", default="sgp")
    ap.add_argument("--esp-port")
    ap.add_argument("--uno-port")
    ap.add_argument("--build-only", action="store_true", help="build and print hashes, don't touch the boards")
    a = ap.parse_args()

    commit = git("rev-parse", "--short", "HEAD")
    dirty = subprocess.run(["git", "diff", "--quiet", "HEAD", "--", "."], cwd=REPO).returncode != 0
    print(f"git commit {commit}{'-dirty' if dirty else ''}")
    if dirty:
        print("  WARNING: uncommitted changes. The boards must have been flashed from this exact tree,"
              " or the check fails (FW_GIT is part of the image).")

    print("building ...")
    for d, e in (("base-station", a.base_env), ("edge-node", a.edge_env)):
        if sh([PIO, "run", "-s", "-d", REPO / d, "-e", e]).returncode != 0:
            print(f"build of {d}/{e} failed")
            return 2

    b = REPO / "base-station" / ".pio" / "build" / a.base_env
    boot_app0 = PIO_HOME / "packages" / "framework-arduinoespressif32" / "tools" / "partitions" / "boot_app0.bin"
    # Same layout and flash parameters as PlatformIO's upload (pio project metadata -e esp32dev).
    esp_images = [("0x1000", b / "bootloader.bin"), ("0x8000", b / "partitions.bin"),
                  ("0xe000", boot_app0), ("0x10000", b / "firmware.bin")]
    uno_hex = REPO / "edge-node" / ".pio" / "build" / a.edge_env / "firmware.hex"

    print("\nimage hashes (SHA-256):")
    for off, p in esp_images:
        print(f"  base {a.base_env:8s} {off:>7s}  {sha(p)}  {p.name}")
    print(f"  edge {a.edge_env:8s} {'hex':>7s}  {sha(uno_hex)}  {uno_hex.name}")
    if a.build_only:
        return 0

    ok = True
    esp = a.esp_port or find_port(["/dev/cu.SLAB_USBtoUART*", "/dev/cu.usbserial-*", "/dev/ttyUSB*"])
    print(f"\nbase station (ESP32) on {esp or 'NOT FOUND'}")
    if esp:
        esptool = PIO_HOME / "packages" / "tool-esptoolpy" / "esptool.py"
        cmd = [PY, esptool, "--chip", "esp32", "--port", esp, "--baud", "460800",
               "--before", "default_reset", "--after", "hard_reset", "verify_flash",
               "--flash_mode", "dio", "--flash_freq", "40m", "--flash_size", "4MB"]
        for off, p in esp_images:
            cmd += [off, p]
        r = sh(cmd)
        print(f"  -> {'MATCH' if r.returncode == 0 else 'MISMATCH (or esptool error above)'}")
        ok &= r.returncode == 0
    else:
        ok = False

    uno = a.uno_port or find_port(["/dev/cu.usbmodem*", "/dev/ttyACM*"])
    print(f"\nedge node (Uno) on {uno or 'NOT FOUND'}")
    if uno:
        avr = PIO_HOME / "packages" / "tool-avrdude"
        avrdude = next((p for p in (avr / "bin" / "avrdude", avr / "avrdude", avr / "bin" / "avrdude.exe",
                                     avr / "avrdude.exe") if p.exists()), avr / "bin" / "avrdude")
        r = sh([avrdude, "-C", avr / "avrdude.conf", "-p", "atmega328p", "-c", "arduino",
                "-P", uno, "-b", "115200", "-q", "-U", f"flash:v:{uno_hex}:i"])
        print(f"  -> {'MATCH' if r.returncode == 0 else 'MISMATCH (or avrdude error above)'}")
        ok &= r.returncode == 0
    else:
        ok = False

    print(f"\nRESULT: {'both boards run commit ' + commit if ok else 'NOT VERIFIED'}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
