# Test plan

The goal is to show that the system can guard a cleanroom unattended for **at least 72 hours**:
detect a VOC spike, vent, raise the alarm, and leave a trustworthy record. The plan has four
stages. Each stage has to pass before the next one is worth running.

| Stage | What | Hardware | Time |
|---|---|---|---|
| [A](#a-no-hardware-checks) | Build and software self-tests | none | ~5 min |
| [B](#b-bench-function-tests) | Bench function tests: sensing, alarm, fail-safe, security | both boards | ~1 h |
| [C](#c-72-h-unattended-endurance-test) | **72 h unattended endurance test** | both boards + PC | 72 h+ |
| [D](#d-analysis-and-sign-off) | Analysis and sign-off | PC | ~1 h |

Results of the run done on Dec 2–5, 2026 are in the **Result** columns. The full write-up is in
[72h-test-results.md](72h-test-results.md).

**Safety.** Gas tests use only isopropyl alcohol vapour (a swab held near the sensor) or
potentiometer signal injection on the `demo` build. No open flames, smoke or other gases.

**Commands.** `python` below means `host/.venv/bin/python` (macOS/Linux) or
`host\.venv\Scripts\python` (Windows), after the setup in the [README](../README.md#quick-start-without-hardware).

---

## A. No-hardware checks

| ID | Test | How | Pass when | Result |
|---|---|---|---|---|
| A1 | Firmware builds from a clean clone | `pio run -d edge-node` and `pio run -d base-station` (all envs: add `-e <env>`) | Every env reports SUCCESS | Pass (9/9 envs, Dec 11) |
| A2 | Log-tamper detection | `python host/test_verify_logs.py` | Prints `ALL PASSED` (Team 14's CRITICAL→NORMAL edit, a re-signed forgery, a deleted reading and an edited parsed copy are all caught) | Pass |
| A3 | No secrets in git | `bash tools/check_secrets.sh` | `OK: no keys or secrets found` | Pass |

## B. Bench function tests

Setup: both boards flashed (`sgp` on the Uno, `esp32dev` on the ESP32) and keyed with
`provision.py`. `provision.py --check` shows matching fingerprints. The logger is running.

| ID | Test | How | Pass when | Result |
|---|---|---|---|---|
| B1 | Link and baseline | Run 10 min in clean air | `rx` every 60 s; after the 60 s warm-up `status:"ok"`, `voc_index` ≈ 100 or below; state NORMAL, green LED, fan off | Pass (Nov 28: index ≈ 90, RSSI ≈ −40 dBm on the desk) |
| B2 | VOC spike → alarm → vent | Hold an IPA swab ~2 cm from the SGP41 for ~10 s, then remove it | Edge sends a packet at once and then every 5 s; WARNING (≥ 150) then CRITICAL (≥ 300); yellow/red LED; fan on within 10 s of the first alert packet; back to NORMAL after 3 readings < 150; fan off 5 s later | Pass (Nov 28: 161 → 366, NORMAL ~50 s after, fan off 5 s later) |
| B3 | Base station stable under alert traffic | During B2, watch the `boot` lines | No reboot while 5 s alert packets arrive | Failed at first (4 crashes) → fixed by ADR-006 → Pass (11 alert packets, no reset) |
| B4 | Fail-safe on link loss | Unplug the edge node's power | After 185 s (3 × 60 s + 5 s): state NO_DATA, yellow blinking, `fan` line with `"why":"link_lost"`, fan on. Plug back in: an `edge_reboot` alert, back to NORMAL | Procedure; not recorded separately (NO_DATA occurred for 41 s in run C) |
| B5 | Security: forged, replayed and flooded packets | Flash the Uno with `-e attack` and watch the logger; afterwards reflash `sgp` | Only the valid packets are accepted. Replay → `reject replay`, bit flip and wrong key → `auth_fail`, plaintext/garbage → `malformed`, flood → `rate_limited` + `rf_flood` alert. The state never leaves NORMAL | Pass (Nov 24: every attack packet rejected, forged readings never reached the state machine) |
| B6 | Re-key needs physical presence | `provision.py --forget` *without* holding Button 2 | Base station answers `refused_*` and keeps its key | Pass (Nov 24) |
| B7 | Demo injection (only on the `demo` build) | Flash `-e demo`, press Button 1, turn the pot through its range | Even thirds map to NORMAL / WARNING / CRITICAL; lines carry `"simulated":true`. On `esp32dev`, Button 1 does nothing | Not recorded |
| B8 | Cloud uplink (optional) | `provision.py --wifi` / `--mqtt`, open `dashboard/index.html` | Dashboard shows the state within 10 s and updates the summary | Pass (live throughout run C) |

## C. 72 h unattended endurance test

### Pre-start checklist

1. The power bank is fully charged (all LEDs). It powers the Uno through its USB port. Nothing
   else is connected to the Uno.
2. The ESP32 is on USB to the logger PC. PC sleep and hibernation are **turned off** and the PC
   is plugged into mains.
3. Run `tools/verify_flash.py` with the logger stopped, and save its output. Both boards must
   report MATCH with the commit under test. This resets both boards, so one `edge_reboot` alert
   is expected.
4. `provision.py --check`: both boards keyed, fingerprints match.
5. The base station's log-signing key is pinned in `host/trusted_log_keys.json`.
6. Tape over both boards' USB data ports that are not in use (Team 14 finding 2).
7. Optional: Wi-Fi + broker credentials stored, and the dashboard open on another device.
8. Start `python host/logger.py` and note the run folder (`logs/run_<start>`) and the start time.

### During the run

Leave the system alone. Watching the dashboard is allowed; touching the boards is not. Write down
anything done to the system, with its time: IPA tests, power events, a logger restart.

### Pass criteria and result

Measured by the base station's own counters (its last `summary` line) and by
`host/session_report.py` on the PC log.

| ID | Requirement | Measure | Pass when | Result (run `run_20261202-191622`) |
|---|---|---|---|---|
| C1 | Runs 72 h unattended | Logged duration | ≥ 72 h with no human intervention | **Pass**: 74.14 h |
| C2 | Base station stable | `boot` lines, base uptime | 0 unexpected resets | **Pass**: 0, one boot, uptime 74.2 h |
| C3 | Edge node stable on battery | `edge_reboot` alerts, edge boot counter | 0 reboots, bank never cuts out | **Pass**: 0 |
| C4 | Messages expected vs. received | Base `rx` vs. edge sequence span | LoRa delivery ≥ 99.5 % | **Pass**: 17,685 / 17,717 = 99.82 % (32 missed) |
| C5 | Link outages | Time in NO_DATA | < 0.1 % of the run, each one explained | **Pass**: 41 s (0.02 %) |
| C6 | Every gap explained | Gap table | Each gap has a size, a cause and evidence | **Pass**: 6 gaps, [results §3](72h-test-results.md#3-every-gap-and-its-cause-6-pts) |
| C7 | Security under normal operation | Reject counters | 0 auth/replay rejects (no attacker present) | **Pass**: 0 |
| C8 | Alarm and vent work during the run | WARNING/CRITICAL triggers, fan starts | Each trigger turns the fan on | **Pass**: WARNING ×27, CRITICAL ×4, fan ran 18.4 h |
| C9 | Cloud availability (optional) | Broker uptime, `pub_fail`, queue drops | ≥ 99.9 %, 0 publishes lost | **Pass**: 99.96 %, 0 lost |
| C10 | Audit log complete | PC `rx` lines vs. base `rx_count` | ≥ 99.9 % of received packets logged | **Fail**: 97 %, serial corruption ([ADR-011](architecture-decisions.md#adr-011-leave-the-serial-corruption-found-in-the-72-h-test-unfixed)) |
| C11 | Audit log verifies | `python host/verify_logs.py <run>` | Exit 0 | **Fail**: same cause as C10; hash chains intact, no tampering found |
| C12 | Power within budget | Average current (inline USB meter) vs. ≤ 83 mA requirement and ≈ 55 mA prediction | Measured ≤ 83 mA | **Not measured** (no meter). Indirect: bank still 5/5 LEDs after 74 h |

## D. Analysis and sign-off

1. Stop the logger, then run `tools/verify_flash.py` again. Both boards must still report
   MATCH, which shows the same firmware ran the whole time.
2. `python host/session_report.py logs/run_<start> --target-hours 72` writes `report.md`,
   `report.json` and graphs to `<run>/report/` (the 72 h run's copy is in [72h-report/](72h-report/report.md)).
3. `python host/verify_logs.py logs/run_<start>`
4. Fill in the results document: uptime, messages expected vs. received, every gap and its cause,
   measured vs. predicted current, and production readiness.

**Outcome of the Dec 2–5 run:** the system met the 72 h endurance requirement (C1–C9). The
audit-log criteria (C10, C11) failed because of the serial corruption the test revealed, which is
documented and not fixed. C12 is still open until a current meter is used.

**Re-test after a fix to C10/C11:** repeat A, B2, B4 and a shorter C (≥ 12 h). The pass bar is
C10 and C11 passing on that run.
