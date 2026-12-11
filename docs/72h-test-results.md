# 72-hour reliability test: results

Run `run_20261202-191622`. Logger started 2026-12-03 03:16:22 UTC (Dec 2, 19:16 local) and was stopped 2026-12-06 05:25 UTC. That is **74.14 h** logged, so the 72 h target was met. Firmware `e523d7b` (SGP41 edge node, ESP32 base station, Wi-Fi + MQTT uplink on). Raw logs are not in git (`logs/` is ignored); the numbers below come from `host/session_report.py` and the base station's own counters in its last `summary` line. Reproduce with:

```
python host/session_report.py logs/run_20261202-191622 --target-hours 72
python host/verify_logs.py   logs/run_20261202-191622
```

The generated report and graphs are copied into [`72h-report/`](72h-report/report.md) (timeline, histogram, time in state, packets per hour, RSSI).

## Finding revealed by the test (not fixed, by decision)

**Serial output collision / corruption on the ESP32 to PC link.** Over 74 h about 3 % of `rx` lines (553 of 17,685 received packets) and 1,628 event lines arrived at the logger corrupted. The radio and the base station's logic were unaffected (base counters, FSM, fan and cloud publishes all correct); only the PC audit log lost data. Probable cause: two tasks writing to `Serial` at the same time (not proven). The team chose to leave it unfixed and report it as a limitation: a single writer (mutex or queue) for all `Serial` output is the known remedy. This is why the PC log completeness (97 %) is below the base station's own count and why `verify_logs.py` cannot pass this run.

## 1. Uptime (4 pts)

| Item | Result |
|---|---|
| Base station | One continuous boot, uptime 267,167 s = **74.2 h**, **0 unexpected resets**, no `edge_reboot`, no `no_link_since_boot` alerts |
| Edge node | **0 reboots** (boot counter never changed), ran the whole period on the 10,000 mAh bank |
| LoRa link | `NO_DATA` (no packet for 3 x period + 5 s) for **41 s total** out of 74 h = 99.98 % |
| Wi-Fi | Up in every heartbeat |
| Broker (MQTT) | 1 outage of **106 s** (Dec 4 13:00:41 to 13:02:27 UTC, reason `timeout`), automatic reconnect; **99.96 %** uptime. `pub_ok` 48,946, `pub_fail` 0, queue drops 0 |
| Security | 0 rejected packets (auth, replay, rate limit, malformed all 0) |
| Alarm behaviour | WARNING x27, CRITICAL x4, fan started 27 times and ran 18.4 h |

## 2. Messages expected vs. received (4 pts)

Counted by the base station itself (not by the PC), using gaps in the edge's sequence number:

| | |
|---|---|
| Expected (edge seq span) | 17,717 |
| Received and authenticated by the base | **17,685** |
| Missed over the air | **32** |
| **LoRa delivery** | **99.82 %** (RSSI mean -49 dBm, min -76, max -43; SNR about 9-10 dB) |

Why 17,685 and not about 4,450: nominal rate is 1 packet/min, but while `voc_index` >= 150 the edge sends every 5 s. Of the packets the PC logged, 14,056 were 5 s alert packets and 3,076 were 60 s packets.

PC-side log: 17,132 `rx` lines, i.e. **553 fewer than the base received**. The report's "96.7 % delivery / 581 missed" is therefore the *logger's* view and mixes real RF loss (32) with serial-line loss (see section 3). Quote 99.82 % as the link figure and 96.7 % as "end-to-end into the PC log".

Integrity: both hash chains intact (17,132 readings lines, 80,633 events lines), 47,251 lines carry a valid ES256 signature. 3 signature lines and 50 signed-type lines are invalid or missing because those serial lines arrived corrupted (section 3). Nothing indicates tampering; `verify_logs.py` exits non-zero ("TAMPERING DETECTED (or lines lost)") for this run because it cannot tell corruption from deletion.

## 3. Every gap and its cause (6 pts)

| # | Gap | Size | Cause | Evidence | Impact |
|---|---|---|---|---|---|
| 1 | Missing `rx` lines in the PC log | 553 packets (about 3 % of lines), mostly isolated 1-3 packet holes, longest 240 s (Dec 4 01:30:42 UTC) | **Corrupted serial line ESP32 to PC** (line starts with a run of garbage bytes, so it cannot be parsed). Not RF loss: base `rx_count` kept increasing and the base's `missed` stayed at 20 through the 240 s hole | 1,628 unparsable lines in `events.json`; base `rx_count` deltas exceed logged `rx` lines (e.g. 03:29:49 line garbled, count 31 to 32 to 34) | Data missing from the PC log and cloud-independent; FSM, LEDs and fan were not affected. **Probable root cause, not yet proven:** two tasks (loop and the cloud/signing work) writing `Serial` at the same time. Fix candidate: one mutex/queue for all `Serial` output |
| 2 | Real LoRa loss | 32 packets in 74 h | Radio: fading/collision with the 5 s alert packets; RSSI floor -76 dBm | base `missed` counter | None observed on state (NO_DATA total 41 s) |
| 3 | `NO_DATA` | 41 s total | A run of lost packets longer than 3 x 60 s + 5 s in NORMAL, around the 32 radio misses | base `time_in_state_s.NO_DATA` | Yellow blink and fail-safe fan timer started but the fan never needed to latch |
| 4 | MQTT broker | 106 s, Dec 4 13:00:41 to 13:02:27 UTC | Broker/Wi-Fi timeout, auto-reconnect (`mqtt_connects` 2) | `cloud` events, heartbeat `mqtt:false` x11 | Dashboard stale for under 2 min; local logging and fan unaffected; no publishes lost (queue drops 0) |
| 5 | Logger could not open COM4 | 3 s at start (03:16:22 UTC) | `Access is denied`: an earlier logger instance still held the port | `host_event: serial_error`, then `serial_open` 3 s later | Nothing lost |
| 6 | Heartbeat gaps | 25,699 logged vs about 26,700 expected | Same corrupted-line cause as #1 | | None |

Honest limit: gap 1 is explained by symptoms, not by a reproduced fault. Gap 2's cause is inferred from the link margin, not measured.

## 4. Measured current vs. prediction (6 pts)

- **Prediction** (CLAUDE.md, `sgp` firmware): about 55 mA average (sensor about 3 mA, Uno always awake, RFM95W sleeps between packets) = about 4,070 mAh over 74 h, about 100 h on about 6,000 mAh usable. Requirement for 72 h: at most 83 mA average.
- **Observation:** after 74 h the 10,000 mAh bank's indicator still shows **5/5 LEDs**.
- **What that supports:** the bank was nowhere near empty (a 5-LED gauge steps roughly every 20 %, so at least about 80 % remained). That is consistent with the 72 h requirement being met with large margin. It also suggests the real average is at or below the prediction, possibly well below.
- **What it does not give us:** a measured mA figure. No inline USB meter reading was taken, so the table below is a prediction only. If a meter is available, 1 h at the bench with `sgp` firmware, normal and 5 s alert mode, closes this row.

| | Predicted | Measured |
|---|---|---|
| Average current | about 55 mA | not measured (indicator 5/5 after 74 h) |
| Charge over 74 h | about 4,070 mAh | not measured, likely under about 2,000 mAh if the gauge is linear |
| Bank auto-shut-off | n/a (Uno never sleeps, load stays above the cut-off) | Did not occur |

Note the 5 s alert mode only adds RFM95W transmit time; the alert stretches (about 26 % of the run) did not visibly change the outcome.

## 5. Production readiness review (10 pts)

The rubric asks for: service levels, failure-mode table, what breaks at 100 and 1,000 devices, unit cost at volume, on-call runbook.

### Service levels (proposed, backed by this run)

| SLI | Target | This run |
|---|---|---|
| Link delivery (edge to base) | >= 99.5 % per week | 99.82 % |
| Alarm latency (voc_index >= 150 to fan on) | <= 10 s after the first alert packet | immediate in the 2026-11-28 IPA test (not re-measured here) |
| Silence detection | fan fails safe ON after 3 x period + 5 s without a packet | 41 s of NO_DATA seen |
| Cloud freshness | dashboard data < 2 min old, 99.9 % | 99.96 % |
| Audit-log completeness | >= 99.9 % of received packets in the PC log | **97 %** (fails: section 3, #1) |

### Failure modes

| Failure | Detection | Automatic response | Gap today |
|---|---|---|---|
| Edge power loss / reboot | `edge_reboot`, then NO_DATA | Fan ON (fail-safe), yellow blink | Needs an off-site notification (alert only reaches USB and dashboard) |
| RF link blocked or interference | NO_DATA, `rf_flood` | Fan ON | Single point: one radio, no retry or ack |
| Sensor failure | `sensor_error` status | Falls through to NO_DATA path | No second sensor |
| Base reboot / power dip when relay closes | `reset_reason` in boot line | Boot line + alert | Supply collapse still possible (relay/fan on the same 5 V rail) |
| Serial line corruption | unparsable lines | none | **Open bug** (section 3, #1) |
| Wi-Fi/broker down | `mqtt_down` | Local operation continues, publish queue | Queue drops oldest if long outage |
| PC asleep or logger dead | Missing hourly files | none | Needs watchdog or service; sleep had to be disabled by hand for this test |
| Key compromise | n/a | One shared link key for all nodes | Per-device keys needed |
| Alarm threshold wrong | Alarm share | none | WARNING (>= 150) was active 26 % of the time and CRITICAL 1.9 %: either a real environment or a threshold set too low for this room. Needs a baseline per site before deployment |

### What breaks at 100 devices (estimates, not tested)

- **Radio is the first limit.** At the default RadioHead mode (SF7, 125 kHz) a 160 B packet is about 0.26 s of airtime. 100 nodes at 1 packet/min is 1.7 packets/s, roughly 43 % channel use, far beyond what an unscheduled (ALOHA) channel handles (peak about 18 %), so expect heavy collisions. A single room of 4 or more nodes in 5 s alert mode would saturate the channel on its own.
- One base station radio receives one packet at a time; the base's per-node rate limit (4 s) and NVS replay table were sized for a few nodes.
- Manual provisioning (`provision.py`) per board and one shared key do not scale.
- MQTT: about 11 publishes/min per node today, so about 1,100/min at 100 nodes; check the EMQX Serverless quota.
- The PC log signs every line (up to 125 ms); a few nodes already produce about 2 lines/s per alert.

### What breaks at 1,000 devices

Everything above, plus: one gateway cannot cover them (need many gateways and LoRaWAN-style scheduling, adaptive data rate, acknowledgements); per-device keys and a device registry/OTA update path; a real time-series backend instead of per-hour JSON files and a USB-attached PC; on-call load from NO_DATA storms after any power event.

### Unit cost at volume

Cost: $11 SGP41 + $1 microcontroller (a bare ATmega328P replaces the Uno) + $25 battery = **$37 per edge node**, and **$20 per base station** (base kit cost). The battery cost goes up or down with how long a node has to run between charges (about a week for this battery, extrapolated from the test run) and how long the nodes are kept in service. Parts per edge node: microcontroller, SGP41 breakout, RFM95W, USB power bank (or a battery pack), enclosure. Per base station: ESP32, RFM95W, OLED, relay, fan, LEDs, buzzer, ATECC608A. Base stations are per site, not per node, which is what makes the cost per monitored point fall at volume. Full bill of materials: [hardware.md](hardware.md#bill-of-materials).

### On-call runbook (short form)

| Symptom | First check | Action |
|---|---|---|
| Yellow LED blinking / NO_DATA | Is the edge LED on and the bank charged? RSSI in last `rx` | Power-cycle edge; if it returns `edge_reboot` appears once (expected) |
| Fan stuck on | `fan` line `why` field: `alarm`, `link_lost` or `clear` | `alarm`: ventilate and check the source; `link_lost`: restore the radio link |
| `reject` / `rf_flood` alert | `reject` reasons | `auth_fail`: wrong key or attacker; `replay`: re-key after NVS erase |
| Dashboard stale | `cloud` events, Wi-Fi RSSI | Check the hotspot/Wi-Fi slot with `provision.py --wifi`; local operation is unaffected |
| Logger died | Newest `hour_NN` timestamp | Restart `host/logger.py`; data in between is not recoverable (base summary lines keep the counters) |
| Re-key needed | | Hold Button 2 at boot, `provision.py --forget` then provision again |

## Open items before calling it production-ready

1. Fix the serial corruption (single writer for `Serial` on the ESP32) and re-run a shorter test to confirm audit-log completeness >= 99.9 %.
2. Take a real mA reading with an inline meter for the "measured vs prediction" row.
3. Re-baseline the VOC threshold for this room; 26 % WARNING time would be too noisy for staff.
