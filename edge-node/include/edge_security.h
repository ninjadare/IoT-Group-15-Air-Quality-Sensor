// Edge-node link security (STRIDE S / T / I): per-device AES-128 key in EEPROM, authenticated
// encryption of every LoRa packet with AES-128-EAX, and a boot counter so nonces never repeat.
//
// Over-the-air packet (v2):
//   header (11 B, sent in clear, authenticated as associated data):
//     'G' | 0x02 | node_id | boot_ctr (u32 LE) | seq (u32 LE)
//   ciphertext of the JSON payload (same length as the JSON)
//   tag (16 B)
// The 11-byte header is also the EAX nonce. boot_ctr is stored in EEPROM and goes up by one
// on every power-up; seq goes up by one per packet. So (key, nonce) is never reused.
//
// Key provisioning (no default key, nothing in git): within KEY_WINDOW_MS of boot, send over USB
//   KEY <32 hex chars>   accepted only while no key is stored
//   FORGET               erases the stored key (then KEY works again)
// host/provision.py does this for both boards. The key is never printed; only a fingerprint
// (first 4 bytes of SHA-256(key)) is, so the host can check both boards hold the same key.
// Without a key the node refuses to transmit (fails closed).

#pragma once
#include <Arduino.h>
#include <EEPROM.h>
#include <Crypto.h>
#include <AES.h>
#include <EAX.h>
#include <SHA256.h>

#ifndef FW_GIT
#define FW_GIT "unknown"
#endif

const uint8_t  PKT_MAGIC     = 'G';
const uint8_t  PKT_VERSION   = 2;
const uint8_t  NODE_ID       = 1;
const uint8_t  HDR_LEN       = 11;
const uint8_t  TAG_LEN       = 16;
const uint8_t  KEY_LEN       = 16;
const unsigned long KEY_WINDOW_MS = 3000UL;

// EEPROM layout
const int EE_MAGIC   = 0;    // 0xA5 = key present
const int EE_KEY     = 1;    // 16 bytes
const int EE_BOOTCTR = 20;   // u32
const uint8_t EE_KEY_PRESENT = 0xA5;

uint8_t  linkKey[KEY_LEN];
bool     keyed = false;
uint32_t bootCtr = 0;

void printFingerprint(const uint8_t *key) {
  SHA256 h;
  uint8_t d[32];
  h.update(key, KEY_LEN);
  h.finalize(d, sizeof(d));
  for (uint8_t i = 0; i < 4; i++) { if (d[i] < 16) Serial.print('0'); Serial.print(d[i], HEX); }
}

void loadKey() {
  keyed = EEPROM.read(EE_MAGIC) == EE_KEY_PRESENT;
  if (keyed) for (uint8_t i = 0; i < KEY_LEN; i++) linkKey[i] = EEPROM.read(EE_KEY + i);
}

void bumpBootCounter() {
  EEPROM.get(EE_BOOTCTR, bootCtr);
  if (bootCtr == 0xFFFFFFFFUL) bootCtr = 0;   // blank EEPROM
  bootCtr++;
  EEPROM.put(EE_BOOTCTR, bootCtr);
}

int8_t hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  c |= 0x20;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

void handleKeyCommand(const char *line) {
  if (strcmp(line, "FORGET") == 0) {
    for (uint8_t i = 0; i < KEY_LEN; i++) EEPROM.update(EE_KEY + i, 0xFF);
    EEPROM.update(EE_MAGIC, 0xFF);
    keyed = false;
    Serial.println(F("# KEY forgotten"));
    return;
  }
  if (strncmp(line, "KEY ", 4) != 0) return;
  if (keyed) { Serial.println(F("# KEY refused: already keyed (send FORGET first)")); return; }
  const char *h = line + 4;
  if (strlen(h) != 2 * KEY_LEN) { Serial.println(F("# KEY refused: need 32 hex chars")); return; }
  uint8_t k[KEY_LEN];
  for (uint8_t i = 0; i < KEY_LEN; i++) {
    int8_t a = hexNibble(h[2 * i]), b = hexNibble(h[2 * i + 1]);
    if (a < 0 || b < 0) { Serial.println(F("# KEY refused: not hex")); return; }
    k[i] = (a << 4) | b;
  }
  for (uint8_t i = 0; i < KEY_LEN; i++) EEPROM.update(EE_KEY + i, k[i]);
  EEPROM.update(EE_MAGIC, EE_KEY_PRESENT);
  memcpy(linkKey, k, KEY_LEN);
  memset(k, 0, sizeof(k));
  keyed = true;
  Serial.print(F("# KEY stored fp=")); printFingerprint(linkKey); Serial.println();
}

// Call once in setup() right after Serial.begin(). Blocks for KEY_WINDOW_MS (boot only).
void securityBegin() {
  loadKey();
  bumpBootCounter();
  Serial.print(F("# fw ")); Serial.print(F(FW_GIT));
  Serial.print(F(" boot_ctr=")); Serial.println(bootCtr);
  Serial.println(F("# KEY window 3 s (KEY <hex> / FORGET)"));
  char line[48];
  uint8_t n = 0;
  unsigned long t0 = millis();
  while (millis() - t0 < KEY_WINDOW_MS) {
    while (Serial.available()) {
      char c = Serial.read();
      if (c == '\r') continue;
      if (c == '\n') { line[n] = '\0'; handleKeyCommand(line); n = 0; continue; }
      if (n < sizeof(line) - 1) line[n++] = c;
    }
  }
  memset(line, 0, sizeof(line));
  if (keyed) { Serial.print(F("# keyed fp=")); printFingerprint(linkKey); Serial.println(); }
  else Serial.println(F("# NOT KEYED: will not transmit. Run host/provision.py"));
}

// buf holds the JSON at buf[HDR_LEN .. HDR_LEN+jsonLen). Fills in the header, encrypts in place,
// appends the tag. Returns the total packet length.
uint8_t sealPacket(uint8_t *buf, uint8_t jsonLen, uint32_t pktSeq) {
  buf[0] = PKT_MAGIC; buf[1] = PKT_VERSION; buf[2] = NODE_ID;
  memcpy(buf + 3, &bootCtr, 4);   // AVR is little-endian
  memcpy(buf + 7, &pktSeq, 4);
  EAX<AES128> eax;
  eax.setKey(linkKey, KEY_LEN);
  eax.setIV(buf, HDR_LEN);
  eax.addAuthData(buf, HDR_LEN);
  eax.encrypt(buf + HDR_LEN, buf + HDR_LEN, jsonLen);
  eax.computeTag(buf + HDR_LEN + jsonLen, TAG_LEN);
  eax.clear();
  return HDR_LEN + jsonLen + TAG_LEN;
}
