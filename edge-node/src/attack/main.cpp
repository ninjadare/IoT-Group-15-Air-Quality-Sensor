// Edge node — ATTACK self-test build (pio run -d edge-node -e attack -t upload).
// Plays the attacker against our own base station once after boot, then sends a normal valid
// packet every 10 s. Each step is announced on USB ("# ATTACK n: ..."); compare with the base
// station's {"type":"reject",...} lines and heartbeat counters:
//   1  valid packet                          -> accepted (rx)
//   2  exact replay of packet 1              -> reject replay
//   3  valid packet with one ciphertext bit flipped -> reject auth_fail
//   4  packet sealed with a random wrong key -> reject auth_fail
//   5  legacy plaintext JSON (old format)    -> reject malformed
//   6  random garbage                        -> reject malformed
//   7  valid packet, 5 s after packet 1      -> accepted
//   8  flood: 30 valid packets 300 ms apart  -> mostly reject rate_limited, ~1 accepted per 4 s,
//                                               then {"type":"alert","reason":"rf_flood"}
// Never deploy this build.

#include <Arduino.h>

const uint16_t PERIOD_S = 10;
#include "edge_common.h"

uint8_t pkt[HDR_LEN + 200 + TAG_LEN];

uint8_t makeValid(int adc) {
  char *payload = (char *)pkt + HDR_LEN;
  buildPayload(payload, 200, adc, adcToVolts(adc), true);
  uint8_t len = sealPacket(pkt, strlen(payload), seq);
  seq++;
  return len;
}

void tx(const uint8_t *b, uint8_t len, const __FlashStringHelper *what) {
  Serial.print(F("# ATTACK ")); Serial.println(what);
  rf95.send(b, len);
  rf95.waitPacketSent();
}

void setup() {
  Serial.begin(115200);
  securityBegin();
  pinMode(PIN_HEATER, OUTPUT);
  digitalWrite(PIN_HEATER, HIGH);
  Serial.println(F("# Group 15 edge node — ATTACK self-test build (do not deploy)"));
  initLora();
  if (!keyed || !loraOk) { Serial.println(F("# ATTACK aborted: need key + LoRa")); return; }
  randomSeed(analogRead(A1) ^ micros());
  delay(2000);

  uint8_t saved[HDR_LEN + 200 + TAG_LEN];
  uint8_t len = makeValid(60);
  memcpy(saved, pkt, len);
  uint8_t savedLen = len;
  tx(pkt, len, F("1 valid packet"));
  delay(1500);

  tx(saved, savedLen, F("2 replay of packet 1"));
  delay(1000);

  len = makeValid(60);
  pkt[HDR_LEN + 5] ^= 0x01;
  tx(pkt, len, F("3 bit-flipped ciphertext"));
  delay(1000);

  uint8_t real[KEY_LEN];
  memcpy(real, linkKey, KEY_LEN);
  for (uint8_t i = 0; i < KEY_LEN; i++) linkKey[i] = random(256);
  len = makeValid(999);   // forged CRITICAL reading
  memcpy(linkKey, real, KEY_LEN);
  memset(real, 0, sizeof(real));
  tx(pkt, len, F("4 forged with wrong key (raw_adc 999)"));
  delay(1000);

  const char legacy[] = "{\"node\":\"01\",\"seq\":1,\"period_s\":10,\"raw_adc\":999,\"status\":\"ok\"}";
  tx((const uint8_t *)legacy, sizeof(legacy) - 1, F("5 legacy plaintext JSON (raw_adc 999)"));
  delay(1000);

  for (uint8_t i = 0; i < 40; i++) pkt[i] = random(256);
  tx(pkt, 40, F("6 random garbage"));
  delay(1000);

  len = makeValid(60);
  tx(pkt, len, F("7 valid packet"));
  delay(1000);

  Serial.println(F("# ATTACK 8 flood: 30 valid packets 300 ms apart"));
  for (uint8_t i = 0; i < 30; i++) {
    len = makeValid(60);
    rf95.send(pkt, len);
    rf95.waitPacketSent();
    delay(300);
  }
  Serial.println(F("# ATTACK done; normal valid packets every 10 s from now"));
}

unsigned long lastTx = 0;
void loop() {
  if (!keyed || !loraOk) return;
  if (millis() - lastTx >= PERIOD_S * 1000UL) {
    lastTx = millis();
    sendReading(true);
  }
}
