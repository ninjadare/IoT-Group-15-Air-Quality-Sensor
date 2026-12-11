# Project history

How the system got to its final form. Every stage below is merged into `main`. The earlier
firmware is still built from the same tree as separate PlatformIO environments, so nothing has to
be checked out from another branch to run it.

| Date (2026) | Commit | Stage |
|---|---|---|
| Nov 6–9 | `8c6573a`, `6adb385` | Repo created, first parts list |
| Nov 16 | `f2413af` | **MQ-135 vertical slice**: Uno → LoRa → ESP32 → PC logger, verified end to end |
| Nov 22 | `1fd754d` | **MQ-135 battery firmware** (`regular`): 36 s warm-up, instant ALERT, thresholds 100 / 250 |
| Nov 24 | `b1e1487` | **Security**: STRIDE mitigations, AES-128-EAX encrypted LoRa, replay and rate limits |
| Nov 28–30 | `1ae312e`, `27d25f3`, merged in `c038d98` (PR #1, branch `sgp41`) | **SGP41 sensor** replaces the MQ-135; LoRa crash on the base station fixed |
| Nov 30–Dec 2 | `d032888`, `3095c34`, merged in `e523d7b` (branch `sgp41`) | **Cloud uplink + dashboard**, session report, **Team 14 security fixes** |
| Dec 2–5 | `413e242`, `b1e4c05` | **72 h unattended test** (74.1 h) and its results |

## Stage 1: MQ-135 sensor (Nov 16–24)

The first edge node used an MQ-135 module on the Uno's A0, with its heater switched by a 2N2222
from D7 so it could be turned off to save battery.

What we learned on the bench:

- A cold MQ-135 spikes (A0 364 → 780+) in the first ~20 s and then settles. A hot sensor in room
  air reads A0 ≈ 60. With the heater off, A0 reads 1023 because the module's ground floats.
- The heater draws about 200 mA, so it can only run all the time for about 30 h on the power
  bank. Our 72 h budget needs an average of 83 mA or less.
- The `regular` firmware therefore heats for 36 s every ~5 min and sleeps the Uno in between.
  The `warmup` env and `host/warmup_analysis.py` measured how long the sensor takes to settle,
  which set the 36 s figure. The cost: the heater is off ~264 s per cycle, so a leak can go
  unseen for up to one cycle.
- IPA swab tests gave thresholds WARNING ≥ 100, CRITICAL ≥ 250 (baseline A0 about 40–55, swab
  120–380).

These builds are still in `edge-node/` (envs `slice`, `regular`, `regular_ipa`, `warmup`,
`powerbank`), and the base station still handles their `raw_adc` packets. They are kept for
comparison and are not the deployed firmware.

## Stage 2: demo build and signal injection

For live demos without a gas source, the base station has a `demo` build
(`pio run -d base-station -e demo`). Button 1 switches the FSM input from LoRa to the
potentiometer, which maps to 0–450 in even thirds (NORMAL / WARNING / CRITICAL). Simulated
readings are marked `"simulated": true` with node `POT`. This code is compiled only into the
`demo` env and is not in the deployment build `esp32dev` (a security requirement, see
[security.md](security.md) row E).

## Stage 3: SGP41 sensor (Nov 28–30, branch `sgp41`, PR #1)

The MQ-135's duty-cycled heater left that blind spot and needed a long warm-up. So we moved to
a Sensirion SGP41: about 3 mA, no heater to manage, and Sensirion's Gas Index Algorithm gives a
VOC index (100 = the average air of the past day).

- The Uno samples at 1 Hz and stays awake, which is about 55 mA total, or ≈ 100 h on the bank. It
  sends a packet every 60 s, and every 5 s while `voc_index` ≥ 150.
- The Arduino wrapper of the Gas Index Algorithm allocated on the heap and overran the Uno's 2 KB
  of RAM, which pinned the index at 1. We call the plain C API with static state instead. Flash
  use is 94.9 %, so there is room for only one algorithm instance: NOx is sent raw.
- IPA test, Nov 28: clean air index ≈ 90. A swab took it 161 → 366 (WARNING, then CRITICAL), the
  fan ran, and the system was back to NORMAL about 50 s later.
- That test also crashed the base station 4 times during the 5 s alert bursts. RadioHead's
  interrupt handler did SPI (which takes a FreeRTOS lock) inside the ISR. Polling the G0 pin from
  `loop()` instead fixed it (`PolledRF95`). On the retest, 11 alert packets went through with no
  reset.

## Stage 4: cloud, dashboard and peer review (Nov 30–Dec 2, branch `sgp41`)

- The ESP32 publishes over MQTT/TLS to the course's EMQX Serverless broker, from a FreeRTOS task
  on core 0 so LoRa handling never blocks. `dashboard/index.html` shows it live in a browser.
- `host/session_report.py` rebuilds totals, gaps and graphs from a logger run.
- Team 14's security review led to: base-station log signing + pinned keys, an `edge_reboot`
  alert, a fail-safe fan on link loss, and `tools/verify_flash.py`. See the last section of
  [security.md](security.md).

The `sgp41` branch on GitHub is kept as a record of this stage. It is fully merged into `main`.

## Stage 5: 72 h unattended test (Dec 2–5)

Run `run_20261202-191622`, 74.1 h, firmware `e523d7b`. No resets on either board, LoRa delivery
99.82 %, broker up 99.96 %. The test also revealed corrupted lines on the ESP32 → PC serial
link (about 3 % of lines). We documented it as a finding and did not fix it. Full results:
[72h-test-results.md](72h-test-results.md).
