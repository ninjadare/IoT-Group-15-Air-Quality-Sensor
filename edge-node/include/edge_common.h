// Shared edge-node code: pins, MQ-135 model, self-test, LoRa init, JSON payload.
// Included by exactly one src/<build>/main.cpp per PlatformIO env (it defines globals).
//
// Payload sent over LoRa by every build:
//   {"node":"01","seq":N,"uptime_s":N,"period_s":N,"raw_adc":N,"voltage":V,
//    "rs_r0_ratio":R|null,"ppm_co2_est":P|null,"status":"warmup"|"ok"}
// period_s tells the base station how often to expect packets (for its link-lost timeout).
// Lines on USB serial starting with '#' are diagnostics; lines starting with '{' are the
// plaintext of the payload. Over the air it is encrypted + authenticated (see edge_security.h).

#pragma once
#include <Arduino.h>
#include <SPI.h>
#include <RH_RF95.h>
#include "edge_security.h"

// ---- Pins (see CLAUDE.md) ----
const uint8_t PIN_MQ_AO     = A0;
const uint8_t PIN_HEATER    = 7;   // HIGH = 2N2222 on = MQ-135 GND connected = heater on
const uint8_t PIN_LORA_CS   = 10;
const uint8_t PIN_LORA_RST  = 9;
const uint8_t PIN_LORA_IRQ  = 2;

// ---- Radio ----
const float   LORA_FREQ_MHZ = 915.0;
const int8_t  LORA_TX_DBM   = 13;

// ---- Timing ----
const unsigned long WARMUP_MS = 60000UL;  // only trust A0 after this
// Each build's main.cpp defines PERIOD_S (seconds between packets) before including this file.

// ---- MQ-135 model ----
// Rs/R0 is independent of the load resistor because R0 is calibrated with the same RL.
// R0 is calibrated once, at the end of the first warm-up, assuming ambient air is ~400 ppm CO2.
const float VCC        = 5.0;
const float RL_KOHM    = 1.0;          // Flying Fish module load resistor (nominal)
const float PARA       = 116.6020682;  // ppm = PARA * (Rs/R0)^-PARB
const float PARB       = 2.769034857;
const float ATMO_PPM   = 400.0;

RH_RF95 rf95(PIN_LORA_CS, PIN_LORA_IRQ);

bool     loraOk = false;
float    r0Kohm = -1.0;                // < 0 until calibrated
uint32_t seq = 0;
uint16_t reportPeriodS = PERIOD_S;     // period_s put in the payload; regular build lowers it during ALERT
uint32_t sleptS = 0;                   // millis() stops in POWER_DOWN; add slept time back

// ---------------------------------------------------------------- sensor helpers

int readAdcAvg(uint8_t n = 16) {
  long sum = 0;
  for (uint8_t i = 0; i < n; i++) { sum += analogRead(PIN_MQ_AO); delay(2); }
  return (int)(sum / n);
}

float adcToVolts(int adc) { return adc * VCC / 1023.0; }

float rsKohm(float v) {
  if (v < 0.01) v = 0.01;              // avoid divide-by-zero on a dead input
  return RL_KOHM * (VCC - v) / v;
}

void calibrateR0(float rsAir) {
  r0Kohm = rsAir / pow(ATMO_PPM / PARA, -1.0 / PARB);
  Serial.print(F("# R0 calibrated (assumes ~400 ppm air): R0="));
  Serial.print(r0Kohm, 3); Serial.println(F(" kOhm (nominal RL)"));
}

uint32_t uptimeS() { return millis() / 1000UL + sleptS; }

void selfTest() {
  Serial.println(F("# --- MQ-135 wiring self-test ---"));
  digitalWrite(PIN_HEATER, LOW);
  delay(500);
  int off = readAdcAvg(32);
  digitalWrite(PIN_HEATER, HIGH);
  delay(1500);
  int on = readAdcAvg(32);
  Serial.print(F("# heater OFF (D7 LOW)  A0=")); Serial.println(off);
  Serial.print(F("# heater ON  (D7 HIGH) A0=")); Serial.println(on);

  if (off < 20 && on < 20) {
    Serial.println(F("# FAIL? A0 ~0 both ways: check MQ VCC->5V rail and AO->A0."));
  } else if (abs(off - on) < 15) {
    Serial.println(F("# FAIL? A0 doesn't change with D7: check 2N2222 pinout (C=MQ GND, E=GND rail) and 1k base resistor to D7."));
  } else if (on > 1000) {
    Serial.println(F("# WARN: A0 pegged at 5V with heater on: MQ GND path may be open."));
  } else {
    Serial.println(F("# PASS: A0 responds to the heater switch. Module power LED should be lit now."));
  }
}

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

// Builds the JSON payload into buf. AVR printf has no %f, so floats go through dtostrf.
void buildPayload(char *buf, size_t len, int adc, float v, bool warm) {
  char vStr[8], ratioStr[10], ppmStr[10];
  dtostrf(v, 1, 3, vStr);

  if (warm && r0Kohm > 0) {
    float ratio = rsKohm(v) / r0Kohm;
    float ppm = PARA * pow(ratio, -PARB);
    if (ppm > 99999) ppm = 99999;
    dtostrf(ratio, 1, 3, ratioStr);
    dtostrf(ppm, 1, 0, ppmStr);
  } else {
    strcpy(ratioStr, "null");
    strcpy(ppmStr, "null");
  }

  snprintf(buf, len,
           "{\"node\":\"01\",\"seq\":%lu,\"uptime_s\":%lu,\"period_s\":%u,\"raw_adc\":%d,\"voltage\":%s,"
           "\"rs_r0_ratio\":%s,\"ppm_co2_est\":%s,\"status\":\"%s\"}",
           (unsigned long)seq, (unsigned long)uptimeS(), reportPeriodS, adc, vStr, ratioStr, ppmStr,
           warm ? "ok" : "warmup");
}

// Returns the raw ADC value sent. adcOverride >= 0 sends that value instead of taking a new reading.
// The packet goes out only if the node is keyed (encrypted + authenticated, see edge_security.h).
int sendReading(bool warm, int adcOverride = -1) {
  int adc = adcOverride >= 0 ? adcOverride : readAdcAvg();
  uint8_t pkt[HDR_LEN + 200 + TAG_LEN];
  char *payload = (char *)pkt + HDR_LEN;
  buildPayload(payload, 200, adc, adcToVolts(adc), warm);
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
  return adc;
}
