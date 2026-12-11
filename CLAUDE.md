# Smart Cleanroom Environmental Guard & Automated Vent System (IoT Group 15)

Unattended IoT air-quality monitor + automated ventilation. Grader-facing overview and setup: `README.md`; wiring/BOM: `docs/hardware.md`; ADRs: `docs/architecture-decisions.md`; test plan: `docs/test-plan.md`. Must run **72+ continuous hours** without intervention.
Use case: pharma/semiconductor cleanroom — detect VOC/gas spikes, switch on vent fan, alert facility staff before batch contamination.

Safe testing only: isopropyl alcohol vapor and potentiometer signal injection. No open flames or smoke.

## Architecture (three tiers)

1. **Edge sensor node** — Arduino Uno R3, MQ-135, RFM95W LoRa TX, 10,000 mAh 5V USB power bank.
2. **Base station / actuator** — ESP32 Dev Module, RFM95W LoRa RX, OLED, LEDs, buzzer, relay-driven fan. USB/wall powered.
3. **PC host logger + dashboard** — Python, reads JSON lines from ESP32 USB serial, live graphs, hourly log files.

Radio: 915 MHz LoRa point-to-point (RadioHead `RH_RF95`). Packets are AES-128-EAX encrypted + authenticated (see "Security" below).

## 1. Edge node (Arduino Uno R3, 5V logic) — wired

Power: power bank → Uno USB-B; Uno 5V/GND feed the breadboard rails. (Replaced an earlier 9V battery; a 9V only lasts ~6–9 h.)

### MQ-135 (Ximimark Flying Fish module) + 2N2222 low-side heater switch
| From | To |
|---|---|
| MQ-135 VCC | +5V rail |
| MQ-135 AO | A0 |
| MQ-135 DO | not connected |
| MQ-135 GND | 2N2222 collector (right pin, flat face toward viewer) |
| 2N2222 base (middle) | 1 kΩ → **D7** (HIGH = heater on, LOW = off) |
| 2N2222 emitter (left) | GND rail |

### Sensirion SGP41 (VOC + NOx, I²C 0x59) — deployed sensor
| SGP41 | Uno |
|---|---|
| SDA | A4 |
| SCL | A5 |
| VIN / GND | per breakout (bare SGP41 is 1.7–3.6 V: a 5 V supply needs a breakout with regulator + level shifting) |

### Adafruit RFM95W breakout (915 MHz, SPI)
| RFM95W | Uno |
|---|---|
| VIN | +5V rail |
| GND | GND rail |
| SCK | D13 |
| MISO | D12 |
| MOSI | D11 |
| CS | D10 |
| RST | D9 |
| G0 (DIO0/IRQ) | D2 |

### Edge firmware behaviour (Arduino C++, `RH_RF95` + `LowPower`)
- **NORMAL:** every 5 min cycle → D7 HIGH, 60 s heater warm-up → read A0 → transmit `NODE:01,GAS:xxxx` → `rf95.sleep()`, D7 LOW → Uno `POWER_DOWN` for 240 s. Budget: ~63 mA average, ~95 h on ~6,000 mAh usable.
- **ALERT (WARNING / CRITICAL):** keep D7 HIGH continuously, transmit every 5 s (~197 mA) until readings return to normal.

### Hardware notes to keep in mind
- `LowPower.powerDown` maxes out at `SLEEP_8S`; 240 s = 30 × 8 s loop.
- Uno board itself (USB-serial chip, regulator, power LED) still draws tens of mA in POWER_DOWN, so sleep savings come mostly from the heater being off.
- Many USB power banks auto-shut-off when load falls below ~50–100 mA. Verify the bank stays on through the 4-min sleep before the 72 h run.
- With low-side switching, the module's GND sits at the transistor's Vce(sat) (~0.1–0.2 V) above true ground, so A0 readings carry a small offset. Fine for threshold detection; calibrate thresholds with the heater on.
- MQ-135 readings drift during warm-up; only trust A0 after the 60 s warm-up.
- Measured 2026-11-16: cold start A0 spikes 364→780+ in the first ~20 s, then settles; a hot sensor in room air reads A0≈60 (≈0.3 V, Rs≈16 kΩ with ~1 kΩ RL). Heater off → A0=1023 (module GND floating). The 60 s warm-up in the 5-min cycle may still be inside the cold-start transient — measure before relying on it.

## 2. Base station (ESP32 Dev Module) — peripherals verified, firmware in progress

| Function | Pin(s) |
|---|---|
| LED red / yellow / green | D2 / D4 / D15 |
| Passive piezo buzzer | D27 |
| Fan relay (SONGLE SRD-05VDC-SL-C via 2N2222 + 1 kΩ), 5V mini fan | D12 |
| OLED 128x64 SPI: SCK · MOSI · CS · DC · RES | D18 · D23 · D5 · D16 · D17 |
| LoRa RFM95W: MISO · CS · RST · G0 | D19 · D14 · D26 · D25 (SCK D18 / MOSI D23 shared SPI bus) |
| Buttons (available) | D32 / D33 |
| Potentiometer wiper (signal injection for testing) | D34 |
| Button 2 (re-key physical presence, hold at boot) | D33 |
| I²C SDA · SCL: ATECC608A (0x60), BMP280 (0x76, unused) | D21 · D22 |

Also on board: 470 µF 16 V capacitor. ATECC608A serial `012322fca289cf1cee00`, **not provisioned** (reported to staff 2026-11-24; never lock/configure it ourselves). Not used: servo, MPU-6050, BMP.

Behaviour: receive LoRa packets, non-blocking FSM (`NORMAL` / `WARNING` / `CRITICAL`) driving LEDs, buzzer patterns, fan relay and OLED status; stream structured JSON lines over USB serial.

## 3. PC host logger

Python: ingest JSON lines from serial, live gas graph + vent toggle events, persist logs partitioned by hour: `logs/hour_00/readings.json` … `logs/hour_71/readings.json`.

## Repo layout / how to run

- `edge-node/` — PlatformIO, Uno. One `src/<name>/` folder + matching `[env:<name>]` per firmware version. Shared code: `include/edge_radio.h` (LoRa pins/init, `transmitPacket()`, seq/uptime), `include/edge_common.h` (MQ-135 pins, model, self-test, MQ payload; includes `edge_radio.h`), `include/sgp41.h` (own minimal SGP41 driver, CRC-checked, no RH/T compensation). Default env is `sgp` (merged into `main`; the `sgp41` branch is kept as history, see `docs/architecture-decisions.md`).
  - `sgp` (`src/sgp/`, `pio run -d edge-node -e sgp -t upload`): SGP41 firmware. Boot: self-test + serial, 10 s conditioning, then 1 Hz sampling forever (millis()-paced, Uno stays awake, no `POWER_DOWN`, LowPower lib dropped; ~55 mA total ≈ 100 h on ~6,000 mAh usable, 72 h needs ≤ 83 mA; sensor ~3 mA; only the RFM95W sleeps between packets), Sensirion Gas Index Algorithm (plain C API, state in a static struct: the Arduino wrapper's heap allocation overran the 2 KB RAM and pinned the index at 1) → `voc_index`; NOx sent raw only (no room for a second state). First 60 ticks `status:"warmup"`. Packet every 60 s; ALERT when `voc_index` ≥ `VOC_ALERT` (150, keep equal to base `VOC_WARNING`): packets every 5 s until 3 consecutive < 150. Payload `{"node","seq","uptime_s","period_s","sensor":"sgp41","sraw_voc","sraw_nox","voc_index","status":"warmup"|"ok"|"sensor_error"}`. Flash 94.9 % — little room left. IPA-tested 2026-11-28: clean air sraw_voc ≈ 29,700 / index ≈ 90; swab → sraw ≈ 23,600, index 161 → 366 (WARNING then CRITICAL) with the alert packet sent immediately; cleared to NORMAL ~50 s after, fan off 5 s later. Base station panicked (`xQueueSemaphoreTake` assert, corrupted backtrace) 4× during 5 s alert packets: RadioHead's ISR did SPI (FreeRTOS lock) in interrupt context. Fixed by polling G0 from `loop()` (`PolledRF95`, no `attachInterrupt`); retest: 11 alert packets, ~57 s fan on, no reset.
  - `slice` (`src/slice/`, `pio run -d edge-node -e slice -t upload`): the vertical-slice firmware, kept permanently as the "both boards on USB, constant readings" reference/bench build. Boot self-test of MQ wiring, heater always on, JSON over LoRa every 10 s, `#` debug lines on USB. Not the deployment firmware.
  - `regular` (`src/regular/`, `pio run -d edge-node -e regular -t upload`): battery firmware. First warm-up after power-up 60 s (R0 calibration, ALERT not armed); every later cycle: heater on 36 s (`warmup` env: settles in ~28 s worst case, gas response within ~3–5 s of heater-on) → one reading → `rf95.sleep()` + D7 LOW → `POWER_DOWN` 33×8 s. Cycle ≈ 307 s (8 s WDT runs long). **ALERT:** A0 sampled every 1 s during warm-up; the first sample ≥ `ADC_ALERT` (100, keep equal to base-station `ADC_WARNING`) is transmitted immediately, heater stays on, packets every 5 s (`period_s`=5) until 3 consecutive readings < 100, then back to the cycle. Blind spot: heater is off during the ~264 s sleep, so worst-case detection latency ≈ one cycle.
  - `warmup` (`src/warmup/`): bench characterisation, A0 every 1 s after 1/2/4/8 min heater-off; analyse with `host/warmup_analysis.py`. `regular_ipa`: `regular` + prompt to hold alcohol at the sensor from heater-on and a 1 s `#IPA` A0 trace.
- `base-station/` — PlatformIO, ESP32. Envs: `esp32dev` (deployment, default) and `demo` (`-D DEMO_INJECTION`, adds the pot injection below). LoRa RX → authenticate (see Security) → FSM on edge `voc_index` if present (SGP41: WARNING ≥150, CRITICAL ≥300, placeholders until the IPA test) else `raw_adc` (MQ-135: WARNING ≥100, CRITICAL ≥250); no hysteresis, only `status:"ok"` packets feed it; `state` lines carry `metric` + `value` → LEDs (green/yellow/red; yellow blinking = NO_DATA, no packet for 3 × the edge's `period_s` + 5 s) + fan relay (on in WARNING/CRITICAL, and fail-safe ON when NO_DATA means a lost link: timeout after a packet, or no packet within 905 s of boot (`no_link_since_boot` alert); `fan` lines carry `why` = alarm/link_lost/clear; stays on `FAN_OFF_DELAY_MS` = 5 s after the alarm clears — demo value, raise to ~30 s for deployment). Boot line reports `reset_reason`. JSON lines on USB: `boot` (fw, keyed, key_fp, atecc, log_sign), `key_window`, `key`, `rx` (with state/fan), `reject`, `alert` (`rf_flood`, `edge_reboot` = edge boot counter changed, `no_link_since_boot`), `state`, `fan`, `mode`, `heartbeat` (+ reject counters, `sign_ms_max`), `pubkey` at boot, and a `sig` line after every boot/rx/state/fan/reject/alert/mode/cloud/heartbeat/summary line. `demo` env only: Button 1 (D32) toggles pot (D34) injection: LoRa packets are dropped (counted as `lora_dropped`) and full pot turn maps to 0–450 (even thirds NORMAL/WARNING/CRITICAL), FSM fed every 100 ms, simulated reading printed every 1 s (`"simulated":true`, node `POT`). Thresholds 100/250 set after the first IPA runs (baseline ~40–55; IPA swab 120–380) — still to be validated over repeats; buzzer/OLED not yet wired into firmware.
- **Cloud ("Connect" rubric):** `base-station/include/guard_cloud.h` — ESP32 joins Wi-Fi and publishes over MQTT/TLS 8883 (cert verified, DigiCert Global Root CA) to the Lab 5/6 **EMQX Serverless** broker, from a FreeRTOS task on core 0 (loop/LoRa never blocks; bounded queue drops oldest). Credentials reused from Lab 5/6 NVS namespace `iot-lab5`. Up to 3 Wi-Fi networks (slot 1 = phone hotspot for campus demos, slot 2 = home Wi-Fi for the 72 h run); the board scans and joins the strongest known one. Set them with `host/provision.py --wifi` (no button: Wi-Fi is transport only, broker is TLS-verified); broker login `--mqtt` needs Button 2. Boot-window commands `WIFI_SSID[2|3]/WIFI_PASS[2|3]/MQTT_HOST/MQTT_USER/MQTT_PASS/CLOUD_FORGET`. Topics `iot/T15/guard/{status (LWT, retained), event (every emitLine), summary (retained, 10 s: nodes, rx/missed/rejects, WARNING/CRITICAL trigger counts, time-in-state, histograms), history (retained, 60 s: per-minute max, 24 h)}`; the summary is also printed on USB every 60 s so the logger keeps snapshots. Missed = gaps in edge seq. `dashboard/index.html`: static page shared as a file, MQTT.js over wss 8084 + Chart.js, creds typed in the page (`?demo` = synthetic data); dashboard uses its own EMQX user (subscribe `iot/T15/#` allow, publish `#` deny). No credentials → base station runs LoRa-only as before.
- `host/logger.py` — `host/.venv/bin/python host/logger.py` (auto-detects ESP32 CP2102; `--port /dev/cu.usbmodem…` reads the Uno directly for debugging). Logs to `logs/run_<start>/hour_NN/{readings,events}.json` (JSON lines, raw line + PC UTC timestamp, `prev_hash` SHA-256 chain, fsync'd). `host/verify_logs.py [run]` checks the chain + ES256 signatures against keys pinned in `host/trusted_log_keys.json` only (`--pin` adds the key a run announced; `--allow-unsigned` for runs before signing); `host/test_verify_logs.py` = no-hardware self-test incl. Team 14's CRITICAL→NORMAL attack. `host/session_report.py [run] [--target-hours 72]` rebuilds totals, missed/delivery, rejects, triggers, time-in-state, histogram from a whole run (survives base reboots) → `<run>/report/report.md|json` + PNGs; the 72 h column is a labelled linear projection.
- `host/provision.py` — generates a random link key and types it into both boards' 3 s boot window (ESP32 NVS ns `guard`, Uno EEPROM). `--check` compares fingerprints; `--forget` re-keys (hold ESP32 Button 2). Must be re-run only if a board's NVS/EEPROM is erased.
- `edge-node` env `attack` — security self-test transmitter (replay, bit flip, wrong key, plaintext, garbage, flood). Never deploy.
- `tools/fw_version.py` bakes the git commit into both firmwares (`FW_GIT`); `tools/check_secrets.sh` before every push. `tools/verify_flash.py` (`~/.platformio/penv/bin/python`) rebuilds and reads both boards' flash back (esptool verify_flash / avrdude flash:v) — run before and after the 72 h test, logger stopped; resets both boards (one expected `edge_reboot`). Builds are reproducible (`--build-only` prints image hashes).
- PlatformIO CLI: `~/.platformio/penv/bin/pio` (not on PATH).
- Payload JSON (plaintext inside the encrypted packet): `{"node":"01","seq":N,"uptime_s":N,"period_s":10|300,"raw_adc":N,"voltage":V,"rs_r0_ratio":R|null,"ppm_co2_est":P|null,"status":"warmup"|"ok"}`. Timestamp is added by the PC (Uno has no RTC).

## Security (details + STRIDE table: `docs/security.md`)

- Air packet v2: `'G' | 0x02 | node_id | boot_ctr u32 LE | seq u32 LE` (11 B, clear, = EAX nonce + AD) + AES-128-EAX ciphertext of the JSON + 16 B tag. `rweather/Crypto` on both sides; keep `edge-node/include/edge_security.h` and `base-station/include/guard_security.h` in sync.
- Base checks in order: length/magic → tag → replay ((boot_ctr, seq) newer than last, persisted in NVS) → rate limit (≥ 4 s between accepted packets per node). Rejects → `{"type":"reject"}`; > 20 in 60 s → `rf_flood` alert + fast yellow blink.
- No default key; unkeyed boards fail closed. Log signing (`guard_atecc.h`): ES256 with a software P-256 key generated on first boot (NVS ns `glog`, survives re-key) until the ATECC608A is provisioned (read-only; takes over automatically). Pin the key once with `verify_logs.py --pin` and commit `host/trusted_log_keys.json`.
- Team 14 peer review (2026-12, `docs/security.md` last section): #1 log signing + pinned keys, #2 `edge_reboot` alert + taped USB, #3 fail-safe fan, #5 `verify_flash.py` done; #4 (edge FORGET without jumper) accepted as a limitation for the paper.
- Verified on hardware 2026-11-24: provisioning, re-key refused without Button 2, all attack steps rejected, forged readings never reached the FSM.

## Status

Done: architecture, power budget, STRIDE threat model + mitigations implemented (2026-11-24, `docs/security.md`), safe test plan, ESP32 peripheral checks, edge node wiring. MQ-135 verified working (2026-11-16). Edge RFM95W inits OK. Host logger works.

Vertical slice verified end-to-end 2026-11-16: Uno → LoRa (RSSI ≈ −38 dBm, SNR ≈ 9 on the desk) → ESP32 → logger.py → terminal + hourly logs. (ESP32 RFM95W had a wiring fault that was fixed.)

Next:
0. **Measure MQ-135 warm-up / cool-down and current draw, then recalculate 72 h feasibility** (run the Uno directly on USB with `logger.py --port …` to get A0 every 2 s from the `#` lines in `events.json`):
   - A. Cold-start curve: sensor off ≥1 h, boot, log 30 min → time until A0 stays within ±2 counts for 60 s (t_cold).
   - B. Re-warm vs off-time: heater off 1/2/4/8/15 min, back on, time to settle again (A0 reads 1023 while off, so cooling is measured indirectly). Decides the real warm-up per 5-min cycle.
   - C. Current: inline USB mAh meter between power bank and Uno; per-state current (heater on, TX, sleep) and mAh over 1 h of the real duty cycle × 72.
   - D. Power bank: usable mAh at 5 V and whether it auto-shuts-off during the low-current sleep.
   - Budget: `I_avg = I_base + I_heater·t_heat/T_cycle + I_tx·t_tx/T_cycle`; 72 h on ~6,000 mAh needs I_avg ≤ ~83 mA (heater always on ≈ 200 mA ≈ 30 h).
1. Tune `regular` (interval, warm-up, ALERT fast-transmit) from step 0's numbers.
2. (Panics during alerts were the LoRa ISR, fixed 2026-11-28 by polling G0.) Still watch for base-station resets when the fan relay closes (logged `reset_reason: power_on` = supply collapse): flyback diodes on relay coil + motor, 470 µF on the 5 V rail, or a separate fan supply.
3. Calibrate WARNING/CRITICAL thresholds with the IPA test; add buzzer + OLED; then start the 72 h unattended test.
