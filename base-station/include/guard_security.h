// Base-station link security (STRIDE S / T / I / D): AES-128-EAX packet check, replay window
// kept in NVS, per-node rate limit, reject counters + RF-flood alert, key provisioning.
// Packet format: see edge-node/include/edge_security.h (must stay identical).
//
// Key provisioning (USB, within KEY_WINDOW_MS of boot), done by host/provision.py:
//   KEY <32 hex>   stored in NVS (namespace "guard") if no key is stored yet; replacing an
//                  existing key needs BUTTON 2 (D33) held during boot (physical presence).
//   FORGET         erase key + replay state; needs BUTTON 2 held during boot.
// The key is never printed; only its fingerprint (first 4 bytes of SHA-256).
// The same window also takes the cloud credential commands (WIFI_SSID ..., see guard_cloud.h).
// Without a key every packet is rejected (fails closed, LEDs show NO_DATA).

#pragma once
#include <Arduino.h>
#include <Preferences.h>
#include <Crypto.h>
#include <AES.h>
#include <EAX.h>
#include <SHA256.h>

#ifndef FW_GIT
#define FW_GIT "unknown"
#endif

const uint8_t PKT_MAGIC   = 'G';
const uint8_t PKT_VERSION = 2;
const uint8_t HDR_LEN     = 11;
const uint8_t TAG_LEN     = 16;
const uint8_t KEY_LEN     = 16;
const uint8_t MAX_NODES   = 4;            // node ids 1..4
const unsigned long KEY_WINDOW_MS      = 3000UL;
const unsigned long MIN_PKT_INTERVAL_MS = 4000UL;  // edge's fastest rate is one packet / 5 s (ALERT)
const unsigned long FLOOD_WINDOW_MS    = 60000UL;
const uint32_t      FLOOD_REJECTS      = 20;       // rejects per window that count as a flood
const unsigned long FLOOD_SHOW_MS      = 10000UL;  // yellow LED fast-blinks this long after a flood
const uint8_t PIN_BTN2 = 33;              // active LOW, physical-presence gate for re-keying

Preferences guardPrefs;
uint8_t  linkKey[KEY_LEN];
bool     keyed = false;
char     keyFp[9] = "none";

struct NodeState { bool seen; uint32_t boot; uint32_t seq; unsigned long lastAcceptMs; bool everAccepted; };
NodeState nodes[MAX_NODES + 1];

uint32_t cntAuthFail = 0, cntReplay = 0, cntRate = 0, cntMalformed = 0;
unsigned long floodWindowStart = 0, floodShowUntil = 0;
uint32_t floodWindowCount = 0;
bool floodAlerted = false;
// Set by openPacket() for an authentic, non-replayed packet whose edge boot counter differs from
// the last one seen from that node: the edge rebooted (power-bank cut-out, reset, or someone
// plugged into its USB / uploaded a sketch, e.g. to read the key out of EEPROM).
bool edgeRebooted = false;
uint32_t edgePrevBoot = 0;

enum Verdict { PKT_OK, PKT_MALFORMED, PKT_AUTH_FAIL, PKT_REPLAY, PKT_RATE };
const char *verdictName(Verdict v) {
  switch (v) { case PKT_MALFORMED: return "malformed"; case PKT_AUTH_FAIL: return "auth_fail";
               case PKT_REPLAY: return "replay"; case PKT_RATE: return "rate_limited"; default: return "ok"; }
}

void computeFp(const uint8_t *key, char *out) {
  SHA256 h; uint8_t d[32];
  h.update(key, KEY_LEN); h.finalize(d, sizeof(d));
  for (int i = 0; i < 4; i++) sprintf(out + 2 * i, "%02X", d[i]);
}

void loadGuardState() {
  guardPrefs.begin("guard", false);
  keyed = guardPrefs.getBytes("key", linkKey, KEY_LEN) == KEY_LEN;
  if (keyed) computeFp(linkKey, keyFp); else strcpy(keyFp, "none");
  for (uint8_t n = 1; n <= MAX_NODES; n++) {
    char kb[4], ks[4];
    snprintf(kb, sizeof(kb), "b%u", n); snprintf(ks, sizeof(ks), "s%u", n);
    nodes[n].seen = guardPrefs.isKey(kb);
    nodes[n].boot = guardPrefs.getUInt(kb, 0);
    nodes[n].seq  = guardPrefs.getUInt(ks, 0);
    nodes[n].everAccepted = false;
  }
}

void saveReplayState(uint8_t n) {
  char kb[4], ks[4];
  snprintf(kb, sizeof(kb), "b%u", n); snprintf(ks, sizeof(ks), "s%u", n);
  guardPrefs.putUInt(kb, nodes[n].boot);
  guardPrefs.putUInt(ks, nodes[n].seq);
}

int hexNib(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  c |= 0x20;
  return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}

void keyReply(const char *result) {
  Serial.printf("{\"type\":\"key\",\"result\":\"%s\",\"key_fp\":\"%s\"}\n", result, keyFp);
}

bool cloudCommand(const String &line, bool presence);   // guard_cloud.h

void handleKeyCommand(String line, bool presence) {
  line.trim();
  if (cloudCommand(line, presence)) return;
  if (line == "FORGET") {
    if (!presence) { keyReply("refused_hold_button2"); return; }
    guardPrefs.clear();
    keyed = false; memset(linkKey, 0, KEY_LEN); strcpy(keyFp, "none");
    for (uint8_t n = 1; n <= MAX_NODES; n++) nodes[n] = NodeState{};
    keyReply("forgotten");
    return;
  }
  if (!line.startsWith("KEY ")) return;
  if (keyed && !presence) { keyReply("refused_already_keyed_hold_button2"); return; }
  String h = line.substring(4); h.trim();
  if (h.length() != 2 * KEY_LEN) { keyReply("refused_need_32_hex"); return; }
  uint8_t k[KEY_LEN];
  for (int i = 0; i < KEY_LEN; i++) {
    int a = hexNib(h[2 * i]), b = hexNib(h[2 * i + 1]);
    if (a < 0 || b < 0) { keyReply("refused_not_hex"); return; }
    k[i] = (a << 4) | b;
  }
  guardPrefs.putBytes("key", k, KEY_LEN);
  memcpy(linkKey, k, KEY_LEN); memset(k, 0, KEY_LEN);
  keyed = true; computeFp(linkKey, keyFp);
  // New key = new trust relationship: forget replay history from the old key.
  for (uint8_t n = 1; n <= MAX_NODES; n++) {
    char kb[4], ks[4];
    snprintf(kb, sizeof(kb), "b%u", n); snprintf(ks, sizeof(ks), "s%u", n);
    guardPrefs.remove(kb); guardPrefs.remove(ks);
    nodes[n] = NodeState{};
  }
  keyReply("stored");
}

// Blocks for KEY_WINDOW_MS at boot only.
void securityBegin() {
  pinMode(PIN_BTN2, INPUT_PULLUP);
  loadGuardState();
  bool presence = digitalRead(PIN_BTN2) == LOW;
  Serial.printf("{\"type\":\"key_window\",\"ms\":%lu,\"keyed\":%s,\"key_fp\":\"%s\",\"button2_held\":%s}\n",
                KEY_WINDOW_MS, keyed ? "true" : "false", keyFp, presence ? "true" : "false");
  String line;
  unsigned long t0 = millis();
  while (millis() - t0 < KEY_WINDOW_MS) {
    while (Serial.available()) {
      char c = Serial.read();
      if (c == '\r') continue;
      if (c == '\n') { handleKeyCommand(line, presence); line = ""; continue; }
      if (line.length() < 128) line += c;
    }
    delay(5);
  }
}

// Counts a rejected packet; returns true the moment the flood threshold is crossed.
bool countReject(Verdict v, unsigned long now) {
  switch (v) { case PKT_AUTH_FAIL: cntAuthFail++; break; case PKT_REPLAY: cntReplay++; break;
               case PKT_RATE: cntRate++; break; default: cntMalformed++; break; }
  if (now - floodWindowStart > FLOOD_WINDOW_MS) { floodWindowStart = now; floodWindowCount = 0; floodAlerted = false; }
  floodWindowCount++;
  if (floodWindowCount > FLOOD_REJECTS) floodShowUntil = now + FLOOD_SHOW_MS;
  if (floodWindowCount > FLOOD_REJECTS && !floodAlerted) { floodAlerted = true; return true; }
  return false;
}

// Checks one received packet. On PKT_OK the plaintext JSON is written NUL-terminated to `json`
// (capacity >= len) and node/boot/seq are filled in. Cheapest checks first.
Verdict openPacket(const uint8_t *buf, uint8_t len, char *json, uint8_t &node, uint32_t &boot,
                   uint32_t &pseq, unsigned long now) {
  node = 0;
  if (len < HDR_LEN + 2 + TAG_LEN || buf[0] != PKT_MAGIC || buf[1] != PKT_VERSION) return PKT_MALFORMED;
  node = buf[2];
  if (node < 1 || node > MAX_NODES) return PKT_MALFORMED;
  if (!keyed) return PKT_AUTH_FAIL;
  memcpy(&boot, buf + 3, 4);
  memcpy(&pseq, buf + 7, 4);

  uint8_t ctLen = len - HDR_LEN - TAG_LEN;
  EAX<AES128> eax;
  eax.setKey(linkKey, KEY_LEN);
  eax.setIV(buf, HDR_LEN);
  eax.addAuthData(buf, HDR_LEN);
  eax.decrypt((uint8_t *)json, buf + HDR_LEN, ctLen);
  bool tagOk = eax.checkTag(buf + HDR_LEN + ctLen, TAG_LEN);
  eax.clear();
  if (!tagOk) { memset(json, 0, ctLen); return PKT_AUTH_FAIL; }
  json[ctLen] = '\0';

  NodeState &ns = nodes[node];
  if (ns.seen && (boot < ns.boot || (boot == ns.boot && pseq <= ns.seq))) return PKT_REPLAY;
  edgeRebooted = ns.seen && boot != ns.boot;   // boot > ns.boot here (older ones are replays)
  edgePrevBoot = ns.boot;
  ns.seen = true; ns.boot = boot; ns.seq = pseq;
  saveReplayState(node);

  if (ns.everAccepted && now - ns.lastAcceptMs < MIN_PKT_INTERVAL_MS) return PKT_RATE;
  ns.everAccepted = true; ns.lastAcceptMs = now;
  return PKT_OK;
}
