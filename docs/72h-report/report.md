# Session report: run_20261202-191622

Run 2026-12-02T19:16:22 → 2026-12-05T21:24:59 (**74.14 h** measured).

Projection to 72 h assumes the measured per-hour rates continue (linear extrapolation).


## Link and packets

| Metric | Measured (74.1 h) | Projected (72 h) |
|---|---|---|
| Packets received | 17132 | 16636.7 |
| Packets missed (seq gaps) | 581 | 564.2 |
| Delivery rate | 96.7% | same |
| Packets rejected (security checks) | 0 | 0.0 |
| RF-flood alerts | 0 | – |
| Edge reboot alerts (explain each one) | 0 | – |
| No-link-since-boot alerts | 0 | – |
| Base-station unexpected resets | 0 | 0.0 |
| Broker disconnects | 1 | 1.0 |
| Cloud (MQTT) uptime | 100.0% | same |
| Logger serial errors | 1 | – |

## Per node

| Node | Sensor | Received | Missed | Delivery | Edge reboots | RSSI mean (min/max) dBm |
|---|---|---|---|---|---|---|
| 01 | sgp41 | 17132 | 581 | 96.72% | 0 | -49.1 (-76/-43) |

## Air quality and alarms

voc_index over 17132 usable readings: min 16, median 170.0, mean 179.4, 95th percentile 309, max 500 (WARNING ≥ 150, CRITICAL ≥ 300).

| Metric | Measured | Projected |
|---|---|---|
| WARNING triggered | 27 | 26.2 |
| CRITICAL triggered | 4 | 3.9 |
| Fan starts | 25 | 24.3 |
| Fan running time | 18 h 27 min | – |

| State | Time | Share |
|---|---|---|
| NORMAL | 53 h 18 min | 71.91% |
| WARNING | 19 h 27 min | 26.24% |
| CRITICAL | 1 h 22 min | 1.85% |
| NO_DATA | 0 s | 0.00% |

## Base-station boots


## Dashboard at the end of the run

Last summary snapshot (2026-12-05T21:24:59, counters since the base station's last boot, 74 h 12 min before): rx 17685, missed 32, rejected 0, WARNING ×27, CRITICAL ×4. Full JSON in report.json.

Graphs: timeline.png, histogram.png, states.png, hourly.png, rssi.png
