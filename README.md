# Smart Cleanroom Environmental Guard & Automated Vent System

**IoT Group 15.** An unattended air-quality monitor with automatic ventilation for a
pharma/semiconductor cleanroom. A battery-powered sensor node watches VOC levels and radios them
over encrypted LoRa to a base station. When the air goes bad, the base station switches on a
vent fan, shows the alarm on LEDs, logs every reading on a PC and publishes to a cloud dashboard.

The system ran unattended for **74.1 hours** (target: 72 h). Neither board reset, LoRa delivery
was 99.82 %, and the power bank was still at 5/5 bars at the end
([results](docs/72h-test-results.md)).

```mermaid
flowchart LR
  subgraph Edge["Edge node: Arduino Uno R3, power bank"]
    S["SGP41 VOC/NOx sensor<br/>(Gas Index Algorithm)"]
  end
  subgraph Base["Base station: ESP32"]
    F["Auth + replay check<br/>NORMAL/WARNING/CRITICAL FSM"]
    O["LEDs · fan relay"]
  end
  PC["PC logger<br/>hourly, hash-chained,<br/>signed JSON logs"]
  Cloud["EMQX MQTT broker<br/>(TLS)"]
  Dash["Browser dashboard"]
  S -- "915 MHz LoRa<br/>AES-128-EAX" --> F --> O
  F -- "USB serial<br/>JSON lines" --> PC
  F -- "Wi-Fi, MQTT/TLS" --> Cloud --> Dash
```

| State | Trigger (SGP41 `voc_index`) | LEDs | Fan |
|---|---|---|---|
| NORMAL | < 150 | green | off (after a 5 s delay) |
| WARNING | ≥ 150 | yellow | on |
| CRITICAL | ≥ 300 | red | on |
| NO_DATA | no packet for 3 × the edge's period + 5 s | yellow blinking | **on** (fail-safe) |

The edge node sends a packet every 60 s. While `voc_index` ≥ 150 it sends one every 5 s, until
3 readings in a row are back below 150.

## Repository layout

| Path | What it is |
|---|---|
| [`edge-node/`](edge-node/) | Uno firmware (PlatformIO). One `src/<env>/` folder per build. **`sgp`** is the deployed build; the others are MQ-135 builds kept for history plus a security attack tester |
| [`base-station/`](base-station/) | ESP32 firmware (PlatformIO): LoRa RX, packet authentication, state machine, LEDs, fan, JSON over USB, cloud uplink, log signing |
| [`host/`](host/) | Python tools for the PC: logger, key provisioning, log verifier, session report |
| [`dashboard/index.html`](dashboard/index.html) | Single-file web dashboard (MQTT over WebSocket + Chart.js). No server needed |
| [`tools/`](tools/) | Build helpers: git commit baked into firmware, secret scan, flash read-back check |
| [`docs/`](docs/) | [Hardware, wiring & bill of materials](docs/hardware.md) · [Architecture decision records](docs/architecture-decisions.md) · [Test plan](docs/test-plan.md) · [72 h test results](docs/72h-test-results.md) + [report graphs](docs/72h-report/report.md) · [Security / STRIDE](docs/security.md) · [Runbook](docs/72h-test-results.md#on-call-runbook-short-form) |
| `CLAUDE.md` | The team's detailed engineering notes (all design decisions and measurements, also used as context for the Claude Code assistant) |

Firmware builds (`pio run -d <project> -e <env>`):

| Project | Env | Purpose |
|---|---|---|
| edge-node | **`sgp`** (default) | **Deployed.** SGP41, 1 Hz sampling, packet every 60 s / 5 s in alert |
| edge-node | `attack` | Security self-test: sends replays, bit flips, wrong-key forgeries, plaintext, garbage, a flood. **Never deploy** |
| edge-node | `slice`, `regular`, `regular_ipa`, `warmup`, `powerbank` | Earlier MQ-135 builds and bench tests ([ADR-003](docs/architecture-decisions.md#adr-003-mq-135-with-a-duty-cycled-heater)) |
| base-station | **`esp32dev`** (default) | **Deployed** base station |
| base-station | `demo` | Adds potentiometer signal injection (Button 1) for live demos without gas |

## Quick start without hardware

What a grader can run with no boards attached.

**Prerequisites:** Git, Python 3.10+ and [PlatformIO Core](https://docs.platformio.org/en/latest/core/installation/index.html)
(or the PlatformIO VS Code extension). If `pio` is not on your PATH, it is at
`~/.platformio/penv/bin/pio` (macOS/Linux) or `%USERPROFILE%\.platformio\penv\Scripts\pio.exe` (Windows).

```bash
git clone https://github.com/ninjadare/IoT-Group-15-Air-Quality-Sensor.git
cd IoT-Group-15-Air-Quality-Sensor

# 1. Python environment for the host tools
python -m venv host/.venv
host/.venv/bin/pip install -r host/requirements.txt          # Windows: host\.venv\Scripts\pip ...

# 2. Log-tamper self-test (simulates a signed base station, replays Team 14's attack)
host/.venv/bin/python host/test_verify_logs.py               # Windows: host\.venv\Scripts\python ...
#    -> ends with "ALL PASSED"

# 3. Build both firmwares (downloads toolchains and libraries the first time, a few minutes)
pio run -d edge-node        # builds the default env, sgp
pio run -d base-station     # builds the default env, esp32dev
```

**Dashboard demo:** open `dashboard/index.html` in a browser and click **Demo data**, or add
`?demo` to the URL. It shows synthetic, clearly labelled data. The page loads Chart.js and
MQTT.js from a CDN, so it needs internet access.

## Running the full system (hardware)

Wiring and the bill of materials for both boards are in [docs/hardware.md](docs/hardware.md). The [test plan](docs/test-plan.md) lists every bench test and the 72 h pass criteria.

1. **Flash both boards** (USB connected):
   ```bash
   pio run -d edge-node    -e sgp      -t upload
   pio run -d base-station -e esp32dev -t upload     # or -e demo for pot injection
   ```
2. **Provision the LoRa link key.** There is no default key: unkeyed boards refuse to send or
   accept anything. With both boards on USB, run the script below. It generates a random AES-128
   key and types it into both boards during their 3 s boot window (ESP32 NVS, Uno EEPROM). The key
   is never printed or saved on the PC.
   ```bash
   host/.venv/bin/python host/provision.py              # auto-detects both boards
   host/.venv/bin/python host/provision.py --check      # fingerprints must match
   ```
   If auto-detection picks the wrong port, pass `--esp32 COM4 --uno COM5` (or the `/dev/...`
   names). This only has to be done once per board, unless its flash/EEPROM is erased.
   To re-key, use `--forget` while holding Button 2 (D33) on the ESP32.
3. **Run the logger** with the ESP32 on USB (the Uno can now run from the power bank):
   ```bash
   host/.venv/bin/python host/logger.py                 # auto-detects the ESP32 (CP210x)
   ```
   Readings and events print to the terminal and are written to
   `logs/run_<start>/hour_NN/{readings,events}.json`. On Windows, set
   `$env:PYTHONIOENCODING="utf-8"` first if the console shows encoding errors.
4. **Test it safely:** hold an isopropyl-alcohol swab near the SGP41. Within seconds the state
   goes to WARNING/CRITICAL and the fan starts. It clears about 50 s after the swab is removed.
   Or flash the `demo` base build, press Button 1 and turn the potentiometer.
5. **After a run:**
   ```bash
   host/.venv/bin/python host/session_report.py --target-hours 72   # report.md + PNGs in <run>/report/
   host/.venv/bin/python host/verify_logs.py                        # hash chain + signature check
   ```
   The base station signs its log lines with a key it generates on first boot. `verify_logs.py`
   only trusts keys pinned in `host/trusted_log_keys.json`, and the committed key belongs to the
   team's base station. On a different board, pin its key once from a run you watched:
   `verify_logs.py --pin`.

### Optional: cloud uplink and dashboard

The base station works fully offline. To publish to an MQTT broker, store Wi-Fi and broker
credentials in the ESP32 (they are kept in its NVS and never in git):

```bash
host/.venv/bin/python host/provision.py --wifi     # up to 3 networks; the strongest known one is used
host/.venv/bin/python host/provision.py --mqtt     # broker host/user/password (hold Button 2)
```

The firmware expects a TLS broker on port 8883 whose certificate chains to DigiCert Global Root
CA (the course's EMQX Serverless broker). It publishes to `iot/T15/guard/{status,event,summary,history}`.
Open `dashboard/index.html`, enter the broker host and a **subscribe-only** user, and click Connect.

## Security in one paragraph

LoRa packets are AES-128-EAX encrypted and authenticated, with a per-deployment random key. The
base station checks each packet in order: tag → replay counter (kept across reboots) → rate limit.
Rejected packets are logged, and a flood raises an alert. Losing the link turns the fan **on**.
The PC log is hash-chained, and every important line is signed by the base station (ES256). The
verifier trusts only pinned keys. Full STRIDE table, peer-review response and known limits:
[docs/security.md](docs/security.md). Run `bash tools/check_secrets.sh` before pushing.

## Known limitations

- About 3 % of serial lines between the ESP32 and the PC arrived corrupted during the 72 h test,
  so the PC log has gaps the radio link does not. This is documented as a finding and not fixed
  ([details](docs/72h-test-results.md#finding-revealed-by-the-test-not-fixed-by-decision)).
- Average current was predicted (≈ 55 mA), not measured with a meter.
- The buzzer and OLED are wired on the lab board but not used by the firmware.
- The VOC thresholds (150 / 300) were set from IPA tests. They should be re-baselined for a real
  room (WARNING was active 26 % of the 72 h test).
