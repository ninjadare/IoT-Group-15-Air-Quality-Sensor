# Architecture decision records

Each record states the problem we faced, what we decided, what we rejected, and what the decision
costs us. Every decision here is merged into `main`. The superseded MQ-135 firmware is still
built from the same tree as separate PlatformIO environments, so nothing has to be checked out
from another branch to see it.

| # | Decision | Status | Date (2026) | Commit |
|---|---|---|---|---|
| [001](#adr-001-three-tiers-with-a-lora-point-to-point-sensor-link) | Three tiers with a LoRa point-to-point sensor link | Accepted | Nov 16 | `f2413af` |
| [002](#adr-002-power-the-edge-node-from-a-usb-power-bank) | Power the edge node from a USB power bank | Accepted | Nov 16 | `f2413af` |
| [003](#adr-003-mq-135-with-a-duty-cycled-heater) | MQ-135 with a duty-cycled heater | **Superseded by 004** | Nov 22 | `1fd754d` |
| [004](#adr-004-replace-the-mq-135-with-a-sensirion-sgp41) | Replace the MQ-135 with a Sensirion SGP41 | Accepted | Nov 28 | `1ae312e`, PR #1 |
| [005](#adr-005-encrypt-and-authenticate-every-lora-packet) | Encrypt and authenticate every LoRa packet | Accepted | Nov 24 | `b1e1487` |
| [006](#adr-006-poll-the-lora-interrupt-pin-on-the-esp32) | Poll the LoRa interrupt pin on the ESP32 | Accepted | Nov 28 | `1ae312e` |
| [007](#adr-007-alarm-state-machine-on-the-base-station-fail-safe-fan) | Alarm state machine on the base station, fail-safe fan | Accepted | Nov 22, Dec 2 | `1fd754d`, `3095c34` |
| [008](#adr-008-demo-signal-injection-only-in-a-separate-build) | Demo signal injection only in a separate build | Accepted | Nov 24 | `b1e1487` |
| [009](#adr-009-tamper-evident-signed-pc-logs) | Tamper-evident, signed PC logs | Accepted | Nov 24, Dec 2 | `b1e1487`, `3095c34` |
| [010](#adr-010-optional-cloud-uplink-over-mqtttls-on-its-own-task) | Optional cloud uplink over MQTT/TLS on its own task | Accepted | Nov 30 | `d032888` |
| [011](#adr-011-leave-the-serial-corruption-found-in-the-72-h-test-unfixed) | Leave the serial corruption found in the 72 h test unfixed | Accepted | Dec 5 | `b1e4c05` |

Branches: the SGP41, cloud and peer-review work was developed on branch `sgp41` (merged via PR #1
in `c038d98` and again in `e523d7b`). That branch is kept on GitHub as a record; it has nothing
that `main` lacks.

---

## ADR-001: Three tiers with a LoRa point-to-point sensor link

**Context.** A cleanroom monitor has to run unattended for 72 h or more. The sensor has to sit
where the air is, often away from power and network. The vent fan and the staff alarm sit at a
fixed station, and the records have to end up on a PC.

**Decision.** Three tiers: a battery edge node (Arduino Uno + gas sensor + RFM95W), a mains-powered
base station (ESP32 + RFM95W + LEDs + fan relay), and a PC logger that reads JSON lines from the
base station over USB. The edge node talks to the base station over 915 MHz LoRa, point to point,
using RadioHead `RH_RF95`. The base station never transmits.

**Alternatives considered.**
- Wi-Fi on the edge node: too much current for a battery run, and it depends on the building network.
- LoRaWAN: needs a gateway and network server. Too much for one node and one base station.

**Consequences.**
- The edge node can run for days on a power bank, and the link worked at −76 dBm worst case in
  the 72 h test (99.82 % delivery).
- No acknowledgements or retries: a lost packet stays lost and only shows up as a sequence gap.
- One shared channel: this design does not scale to many nodes (see
  [72h-test-results.md](72h-test-results.md#what-breaks-at-100-devices-estimates-not-tested)).

## ADR-002: Power the edge node from a USB power bank

**Context.** The first edge node ran on a 9 V battery, which lasts only about 6–9 h at the Uno's
draw. The requirement is at least 72 h.

**Decision.** A 10,000 mAh 5 V USB power bank into the Uno's USB port (about 6,000 mAh usable at 5 V).
The 72 h budget is then an average current of at most 83 mA.

**Consequences.**
- Many power banks switch off below about 50–100 mA load. That ruled out deep sleep with the
  MQ-135 (the `powerbank` env tests for it) and is one reason the SGP41 firmware keeps the Uno awake.
- After the 74 h test the bank still showed 5/5 LEDs. No current meter was used, so the average
  draw is a prediction (≈ 55 mA), not a measurement.

## ADR-003: MQ-135 with a duty-cycled heater

**Status: superseded by ADR-004.** The builds are kept as envs `slice`, `regular`, `regular_ipa`,
`warmup` and `powerbank`. The base station still accepts their `raw_adc` packets
(WARNING ≥ 100, CRITICAL ≥ 250).

**Context.** The MQ-135's heater draws about 200 mA, which would empty the bank in about 30 h if
it ran all the time.

**Decision.** Switch the heater with a 2N2222 from D7. Every ~5 min: heater on for 36 s, one
reading, then put the Uno into `POWER_DOWN` for ~264 s. Any reading above threshold during warm-up
starts ALERT mode: heater stays on and packets go out every 5 s.

**Evidence.** The `warmup` env and `host/warmup_analysis.py` measured how long the sensor takes to
settle after the heater comes back on, which set the 36 s figure. A cold sensor spikes
(A0 364 → 780+) for ~20 s. IPA tests: room air A0 ≈ 40–55, swab 120–380.

**Why it was superseded.**
- Blind spot: the heater is off for ~264 s per cycle, so a leak can go unseen for up to a
  whole cycle.
- The low-current sleep risks the power bank switching itself off.
- Readings depend on warm-up drift, and with low-side switching they carry an offset.

## ADR-004: Replace the MQ-135 with a Sensirion SGP41

**Context.** ADR-003 left a ~5 min blind spot, and the alternative (heater always on) cannot meet 72 h.

**Decision.** Use a Sensirion SGP41 (I²C, about 3 mA, no heater to manage). Sample at 1 Hz with
the Uno awake, run Sensirion's Gas Index Algorithm on the edge, and send `voc_index`
(100 = the average of the past day). A packet goes out every 60 s. While `voc_index` ≥ 150 one
goes out every 5 s, until 3 readings in a row are back below 150.

**Implementation choices.**
- The Arduino wrapper of the Gas Index Algorithm allocated on the heap and overran the Uno's 2 KB
  of RAM, which pinned the index at 1. We call the plain C API with static state instead.
- Our own minimal SGP41 driver (`edge-node/include/sgp41.h`) with CRC checks and no
  humidity/temperature compensation.

**Consequences.**
- No blind spot. About 55 mA predicted, ≈ 100 h on the bank.
- Flash is 94.9 % full, so there is room for only one algorithm instance. NOx is sent raw, with
  no NOx index.
- The index adapts to the room. That makes the thresholds relative to recent air, so a slow
  build-up could be learned as normal.
- IPA test (Nov 28): clean air ≈ 90; a swab took it 161 → 366 (WARNING, then CRITICAL), and it was
  back to NORMAL about 50 s after the swab was removed.

## ADR-005: Encrypt and authenticate every LoRa packet

**Context.** Anyone with a $20 LoRa radio could forge a CRITICAL reading (fan on) or a NORMAL
reading that hides a leak, or replay old packets (STRIDE S/T/I, [security.md](security.md)).

**Decision.** Each packet is an 11-byte clear header (magic, version, node, boot counter, sequence
number), followed by the AES-128-EAX ciphertext of the JSON and a 16-byte tag. The header is the
nonce and the associated data. The base station checks, cheapest first: length/magic → tag →
replay ((boot_ctr, seq) must be newer than the last packet, kept in NVS across reboots) → rate
limit (≥ 4 s per node). There is no default key: `host/provision.py` generates a random key and
types it into both boards over USB. Replacing the key on the base station needs Button 2 held at boot.

**Alternatives considered.** AES-CBC + HMAC (two primitives, larger code on the Uno). LoRaWAN
security (see ADR-001).

**Consequences.**
- All attacks in the `attack` env were rejected on hardware (Nov 24). There were 0 rejects in the 72 h run.
- One shared key per deployment. Keys sit unencrypted in Uno EEPROM and ESP32 NVS, so physical
  access exposes them. This is detected (the `edge_reboot` alert, a flash read-back check), not
  prevented.

## ADR-006: Poll the LoRa interrupt pin on the ESP32

**Context.** During the first SGP41 IPA test, the base station crashed 4 times
(`xQueueSemaphoreTake` assert) while 5 s alert packets were arriving. RadioHead's interrupt
handler does SPI, which takes a FreeRTOS lock, inside the ISR.

**Decision.** No `attachInterrupt`. A `PolledRF95` subclass checks the G0 pin from `loop()`.

**Consequences.**
- On the retest, 11 alert packets arrived with no reset, and the 72 h run had 0 unexpected resets.
- `loop()` must never block for long, which is one reason for ADR-010.

## ADR-007: Alarm state machine on the base station, fail-safe fan

**Context.** The vent and the staff alarm are at the base station. A lost link must not look like
clean air. Team 14's peer review pointed out that the fan stayed off when the link was jammed.

**Decision.**
- The base station runs a non-blocking state machine: NORMAL / WARNING (≥ 150) / CRITICAL
  (≥ 300) on the SGP41's `voc_index`. Only `status:"ok"` packets feed it, and there is no hysteresis.
- The fan runs in WARNING and CRITICAL, and keeps running 5 s after the alarm clears.
- NO_DATA: no packet for 3 × the edge's `period_s` + 5 s (185 s for the SGP41 node). Then the
  yellow LED blinks and the fan turns **on** (`"why":"link_lost"`). The fan also turns on if no
  packet arrives within 905 s of boot.
- The edge node decides when to speed up (its own ALERT threshold is 150, equal to the base's WARNING).

**Consequences.**
- Fail-safe: jamming or a dead edge node vents the room instead of hiding the problem.
- Thresholds 150/300 come from IPA tests, not from this room's baseline. In the 72 h run WARNING
  was active 26 % of the time, so they need re-baselining per site.
- The 5 s fan-off delay is a demo value. For deployment it should be about 30 s, so the relay
  doesn't chatter.

## ADR-008: Demo signal injection only in a separate build

**Context.** Live demos need a way to drive the alarm without a gas source. Any "inject a reading"
control is also a way to fake or silence the alarm (STRIDE E).

**Decision.** Potentiometer injection (Button 1 toggles it; the pot's range maps to 0–450 in
thirds) is compiled only into the base-station `demo` env (`-D DEMO_INJECTION`). Simulated
readings carry `"simulated":true` and node `POT`, and LoRa packets are dropped and counted while
injection is on. The deployment env `esp32dev` does not contain the code.

**Consequences.** Demos are safe and repeatable. A board flashed with `demo` must not be deployed;
`tools/verify_flash.py` shows which image a board runs.

## ADR-009: Tamper-evident, signed PC logs

**Context.** The log is the audit trail (STRIDE R). A plain SHA-256 chain has no secret, so Team 14
showed that an edited line can simply be re-chained.

**Decision.**
- The logger writes hourly JSON-line files with the raw serial line, the PC UTC time and a
  `prev_hash` chain, fsync'd after every line.
- The base station signs every important line with ES256 and prints a `sig` line after it.
- The signing key is a software P-256 key generated on first boot. The ATECC608A takes over
  automatically once staff provision it; we use the chip read-only and never lock it.
- `verify_logs.py` trusts only public keys pinned in `host/trusted_log_keys.json`. It
  cross-checks signed heartbeats and the base station's `rx_count`.

**Consequences.**
- Team 14's attack is a regression test (`host/test_verify_logs.py`).
- The software key can be read out of a stolen ESP32.
- Truncating the end of a run can't be detected.
- Corrupted serial lines look like deletions, so the 72 h run fails verification (ADR-011).

## ADR-010: Optional cloud uplink over MQTT/TLS on its own task

**Context.** Staff need to see the state away from the base station. The course provides an EMQX
Serverless broker (Labs 5/6). Network calls must not block the LoRa loop (ADR-006).

**Decision.**
- The ESP32 publishes to `iot/T15/guard/{status,event,summary,history}` over MQTT/TLS on port
  8883, verifying the broker certificate (DigiCert Global Root CA).
- Publishing runs in a FreeRTOS task on core 0 with a bounded queue that drops the oldest message.
- Up to 3 Wi-Fi networks are stored, and the base joins the strongest known one.
- `dashboard/index.html` is a static page (MQTT.js over wss port 8084, Chart.js) logged in as a
  separate subscribe-only user.
- Without credentials, the base station runs LoRa-only.

**Consequences.**
- Remote view with no server of our own. Broker uptime was 99.96 % in the 72 h run, with 0
  publishes lost.
- Credentials sit in NVS. Changing the broker login needs Button 2; changing Wi-Fi doesn't, since a
  rogue access point can't impersonate the TLS-verified broker.
- A second task now shares `Serial` with `loop()`, which is the likely cause of the corruption in ADR-011.

## ADR-011: Leave the serial corruption found in the 72 h test unfixed

**Context.** In the 74 h run, about 3 % of serial lines from the ESP32 to the PC arrived corrupted.
That is 553 `rx` lines and 1,628 event lines. The radio, state machine, fan and cloud were
unaffected. The probable cause, not proven, is two tasks writing `Serial` at the same time.

**Decision.** Don't fix it for the submission. Report it as a finding revealed by the test.

**Consequences.**
- Audit-log completeness is 97 % against a ≥ 99.9 % target, and `verify_logs.py` fails the run.
- The known remedy is a single writer for all `Serial` output (a mutex or queue), followed by a
  shorter re-test. Details: [72h-test-results.md](72h-test-results.md).
