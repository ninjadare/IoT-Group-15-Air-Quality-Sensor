// Edge node — SLICE TEST build (pio run -d edge-node -e slice -t upload).
// Bench / demo with both boards on USB: heater always on, "#" debug line every 2 s, one JSON
// reading over LoRa every 10 s. Not the battery firmware.

#include <Arduino.h>

const uint16_t PERIOD_S = 10;
#include "edge_common.h"

const unsigned long DEBUG_MS     = 2000UL;
const unsigned long TX_PERIOD_MS = PERIOD_S * 1000UL;

// ---------------------------------------------------------------- setup

void setup() {
  Serial.begin(115200);
  securityBegin();  // key window + boot counter (edge_security.h)
  pinMode(PIN_HEATER, OUTPUT);
  digitalWrite(PIN_HEATER, LOW);
  delay(200);
  Serial.println(F("# Group 15 edge node — SLICE TEST build (10 s readings, heater always on)"));
  initLora();
  selfTest();  // leaves the heater on
}

// ---------------------------------------------------------------- slice test loop

unsigned long bootMs = 0, lastDebug = 0, lastTx = 0;
float calibSum = 0;
uint16_t calibCount = 0;

void loop() {
  if (bootMs == 0) {
    bootMs = millis();
    Serial.println(F("# Heater left ON. Warming up 60 s before calibrating R0."));
  }
  unsigned long now = millis();
  bool warm = (now - bootMs) >= WARMUP_MS;

  if (now - lastDebug >= DEBUG_MS) {
    lastDebug = now;
    int adc = readAdcAvg();
    float v = adcToVolts(adc);

    // Average Rs over the last ~10 s of warm-up, then lock R0.
    if (!warm && (now - bootMs) >= WARMUP_MS - 10000UL) {
      calibSum += rsKohm(v);
      calibCount++;
    }
    if (warm && r0Kohm < 0 && calibCount > 0) calibrateR0(calibSum / calibCount);

    Serial.print(F("# A0=")); Serial.print(adc);
    Serial.print(F(" V=")); Serial.print(v, 3);
    if (!warm) { Serial.print(F(" warmup ")); Serial.print((WARMUP_MS - (now - bootMs)) / 1000); Serial.print('s'); }
    Serial.println();
  }

  if (now - lastTx >= TX_PERIOD_MS) {
    lastTx = now;
    sendReading(warm);
  }
}
