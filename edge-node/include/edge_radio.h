// Shared edge-node radio code, used by every build whatever the gas sensor: LoRa pins + init,
// packet counters, and transmitPacket() which encrypts (edge_security.h) and sends one payload.
// Included through edge_common.h (MQ-135 builds) or directly (SGP41 builds). Defines globals,
// so exactly one src/<build>/main.cpp includes it. main.cpp defines PERIOD_S before including.

#pragma once
#include <Arduino.h>
#include <SPI.h>
#include <RH_RF95.h>
#include "edge_security.h"

// ---- Pins (see CLAUDE.md) ----
const uint8_t PIN_LORA_CS   = 10;
const uint8_t PIN_LORA_RST  = 9;
const uint8_t PIN_LORA_IRQ  = 2;

// ---- Radio ----
const float   LORA_FREQ_MHZ = 915.0;
const int8_t  LORA_TX_DBM   = 13;
const uint8_t PAYLOAD_MAX   = 200;     // JSON plaintext buffer

RH_RF95 rf95(PIN_LORA_CS, PIN_LORA_IRQ);

bool     loraOk = false;
uint32_t seq = 0;
uint16_t reportPeriodS = PERIOD_S;     // period_s put in the payload; alert modes lower it
uint32_t sleptS = 0;                   // millis() stops in POWER_DOWN; add slept time back

uint32_t uptimeS() { return millis() / 1000UL + sleptS; }

// ---------------------------------------------------------------- radio

void initLora() {
  pinMode(PIN_LORA_RST, OUTPUT);
  digitalWrite(PIN_LORA_RST, LOW);  delay(10);
  digitalWrite(PIN_LORA_RST, HIGH); delay(10);

  if (!rf95.init()) {
    Serial.println(F("# LoRa init FAILED: check RFM95W VIN/GND, SCK13 MISO12 MOSI11 CS10 RST9 G0->D2."));
    return;
  }
  if (!rf95.setFrequency(LORA_FREQ_MHZ)) {
    Serial.println(F("# LoRa setFrequency FAILED"));
    return;
  }
  rf95.setTxPower(LORA_TX_DBM, false);
  loraOk = true;
  Serial.println(F("# LoRa OK @ 915.0 MHz"));
}

// pkt holds the JSON plaintext (NUL-terminated) at pkt + HDR_LEN and must have room for
// HDR_LEN + PAYLOAD_MAX + TAG_LEN bytes. Prints the plaintext on USB, seals it in place and sends
// it if the node is keyed, and advances seq either way.
void transmitPacket(uint8_t *pkt) {
  char *payload = (char *)pkt + HDR_LEN;
  Serial.println(payload);
  if (!keyed) {
    Serial.println(F("# NOT KEYED: packet not sent"));
  } else if (loraOk) {
    uint8_t len = sealPacket(pkt, strlen(payload), seq);
    rf95.send(pkt, len);
    rf95.waitPacketSent();
    Serial.print(F("# sent seq=")); Serial.print(seq);
    Serial.print(F(" len=")); Serial.println(len);
  }
  seq++;
}
