# Security: STRIDE threat model and device sheet (Group 15)

System: Uno edge node (MQ-135) → 915 MHz LoRa → ESP32 base station (LEDs, fan relay) → USB serial → PC logger (terminal + hourly JSON logs).
There is no cloud, no Wi-Fi and no dashboard. Staff get their information from the terminal, the logs, the LEDs and the fan.
So the D and E rows from the first draft ("cloud server", "dashboard admin") are retargeted below at the parts that actually exist.

## STRIDE table

| Threat | Where in our system | Mitigation | Status / evidence |
|---|---|---|---|
| **S** An outside LoRa device submits fake readings, e.g. a forged CRITICAL to trigger the fan, or a forged NORMAL to hide a leak | ESP32 base station LoRa RX | Every packet needs an AES-128-EAX tag made with a per-deployment key that only our two boards hold. No key means rejected, before any parsing. | **Done.** `base-station/include/guard_security.h:159` `openPacket()`, tag check `:175`. Tested: wrong-key forgery with `raw_adc 999` → `reject auth_fail`, FSM stayed NORMAL (`edge-node/src/attack`, step 4). |
| **T** An attacker tampers with readings in transit or replays an old one | LoRa link | The EAX tag covers the header and the ciphertext, so one flipped bit fails. Replay window: (boot_ctr, seq) must be newer than the last accepted packet from that node. It is kept in NVS, so it survives a base reboot. The edge's boot_ctr lives in EEPROM, so nonces never repeat. | **Done.** Replay check `guard_security.h:181`, nonce/boot counter `edge-node/include/edge_security.h:62,127`. Tested: bit flip → `auth_fail`, exact replay → `replay`. |
| **R** Dispute over whether a reading was sent/received, or whether the logs were edited afterwards | PC logger + base station | Every serial line is logged with the PC UTC time and fsync'd. Each record carries `prev_hash` (SHA-256 chain per file kind across hour folders). `host/verify_logs.py` finds the first edited, inserted or removed line. Once the ATECC608A is provisioned, the base station also signs each rx/state/fan/reject/alert line with its slot 0 key (ES256), so a forged log can't be rebuilt without the chip. | **Chain done**: `host/logger.py:76`, verifier tested (one edited byte → `TAMPERING DETECTED`). **Signing ready, waiting for provisioning**: `base-station/include/guard_atecc.h:34,48`. Chip serial `012322fca289cf1cee00` reported to staff. Limit: deleting lines from the very end of the newest file isn't caught by the chain alone. |
| **I** LoRa traffic is sniffed (readings, alarm state) | LoRa link | Payload encrypted with AES-128 (EAX mode, CTR inside). Only the 11-byte header (magic, version, node, boot_ctr, seq) is in clear. | **Done.** `edge_security.h:127` `sealPacket()`. The USB debug lines on the Uno are plaintext by design (physical access only). |
| **D** RF flood, garbage or jamming at the base station | ESP32 LoRa RX loop | Cheapest checks first (length/magic → tag → replay → rate), so garbage never reaches JSON parsing. Per-node rate limit: at most one accepted packet per 4 s (the edge's fastest is 5 s). Reject counters go in every heartbeat. More than 20 rejects in 60 s logs `{"type":"alert","reason":"rf_flood"}` and fast-blinks the yellow LED. Jamming or silence shows as NO_DATA (yellow blink) after 3 edge periods + 5 s, and the fan stays on if it was venting. | **Done.** `guard_security.h:147,185`. Tested: 30 valid packets 300 ms apart → ~1 accepted per 4 s, the rest `rate_limited`, `rf_flood` alert raised. Limit: a real jammer can't be stopped in software, only detected (NO_DATA). |
| **E** Someone at the base station gets "operator" power: fakes readings or silences the alarm through the pot-injection button, or re-keys the link over USB | ESP32 buttons + USB serial console | Pot injection only exists in the `demo` env (`-D DEMO_INJECTION`). The deployment env `esp32dev` doesn't contain the code (verified in the binary). The serial console accepts only `KEY`/`FORGET` and the cloud credential commands in a 3 s boot window. Replacing or erasing an existing key needs Button 2 (D33) held at boot (physical presence). There are no runtime commands, and the PC cannot control the vent. | **Done.** `base-station/src/main.cpp:191,224,311`, `guard_security.h:93,104`. Tested: `KEY`/`FORGET` without Button 2 → `refused_*`. |

## Peer-review checklist

| Item | Our answer |
|---|---|
| Default credentials | None. `host/provision.py:139` generates a random key per deployment. The key is never printed, stored on the PC or committed (`tools/check_secrets.sh` checks for this). Unkeyed boards fail closed: the edge won't transmit (`edge_common.h:146`) and the base station rejects everything. |
| Plaintext traffic | LoRa is encrypted and authenticated. USB serial is plaintext, but it is a local cable to the logger PC. |
| Cloud uplink (ESP32 → EMQX) | MQTT over TLS 8883 with the broker certificate verified (DigiCert Global Root CA, as in Lab 6); Wi-Fi/broker credentials in NVS (`iot-lab5`), typed over USB, never in Git. Broker login changes need Button 2. Wi-Fi networks (up to 3) can be changed without it: Wi-Fi is only transport and a rogue access point cannot impersonate the TLS-verified broker, so the worst case is a cut uplink (the LoRa link, alarm, fan and USB log keep working). The web dashboard uses its own subscribe-only broker user, so a leaked dashboard login cannot inject readings. `base-station/include/guard_cloud.h`. |
| Unauthenticated commands | The only commands are `KEY`/`FORGET` in the boot window, plus Button 2 to replace a key. The Uno has no button: anyone with its USB can `FORGET` + `KEY` it. That only breaks the link (the base station still holds the real key and rejects it), which is no worse than unplugging it. |
| Physical access | NVS (ESP32) and EEPROM (Uno) are **not encrypted**, so a flash dump over USB reveals the link key. Flash encryption needs eFuse burning, which is not allowed on kit boards. Mitigation: the boards stay in the cleanroom enclosure, and re-key with `provision.py --forget` if a board goes missing. |
| Unsigned updates | No OTA. Firmware updates need USB. There is no secure boot (eFuses again). Each board reports its git commit at boot (`fw` in the base boot line, `# fw` on the Uno; `-dirty` = uncommitted build), and the logger records it, so an unexpected firmware is visible. |

## Device sheet

- **Edge node (Uno R3).**
  - Sends one encrypted packet per reading: every 10 s (`slice`), every ~5 min (`regular`), or every 5 s during ALERT.
  - Packet: `'G' | 0x02 | node | boot_ctr u32 | seq u32` + AES-128-EAX(JSON) + 16 B tag. The header is the nonce and the associated data.
  - USB: `KEY <32 hex>` / `FORGET` within 3 s of reset, plus `#` diagnostics and the plaintext JSON.
- **Base station (ESP32).**
  - Receives LoRa only (never transmits).
  - USB JSON lines: `boot`, `key_window`, `key`, `rx`, `reject`, `alert`, `state`, `fan`, `heartbeat`, plus `pubkey`/`sig` once the ATECC is provisioned.
  - Buttons: BTN1 = pot injection (demo build only), BTN2 = re-key presence at boot.
- **ATECC608A** (I²C 0x60, serial `012322fca289cf1cee00`). Read-only use: we read the config zone and sign with slot 0. We never write or lock it. Today it reports `provisioned:false`, so logs are hash-chained but unsigned. After staff provision it, signing starts on the next boot with no code change. The public key appears as `{"type":"pubkey"}` in the events log, and `verify_logs.py` uses it automatically.
- **Key provisioning:** `host/.venv/bin/python host/provision.py` (first time). Re-key: `provision.py --forget` while holding Button 2 on the ESP32. Check: `provision.py --check`.
- **Security self-test:** flash `pio run -d edge-node -e attack -t upload`, run the logger, then reflash `slice`/`regular`.
