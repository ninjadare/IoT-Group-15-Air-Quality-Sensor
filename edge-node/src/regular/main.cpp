// Edge node — REGULAR (battery) build (pio run -d edge-node -e regular -t upload).
// Every 5 min: heater on, 60 s warm-up -> read -> transmit -> radio + heater off -> Uno
// POWER_DOWN for 240 s. No ALERT fast-transmit mode yet; the interval gets revisited after the
// warm-up / current measurements and battery recalculation.

#include <Arduino.h>
#include <LowPower.h>

const uint16_t PERIOD_S     = 300;  // 60 s warm-up + 240 s sleep (measured ~307 s: 8 s WDT runs long)
const uint16_t SLEEP_CYCLES = 30;   // 30 x 8 s = 240 s POWER_DOWN (SLEEP_8S is LowPower's max)
#include "edge_common.h"

// ---------------------------------------------------------------- setup

void setup() {
  Serial.begin(115200);
  pinMode(PIN_HEATER, OUTPUT);
  digitalWrite(PIN_HEATER, LOW);
  delay(200);
  Serial.println(F("# Group 15 edge node — REGULAR build (5 min cycle, sleeps between readings)"));
  initLora();
  selfTest();  // leaves the heater on
}

// ---------------------------------------------------------------- regular (battery) loop

void sleepRadioAndHeater() {
  if (loraOk) rf95.sleep();          // RadioHead wakes the radio again on the next send()
  digitalWrite(PIN_HEATER, LOW);     // pin state is held through POWER_DOWN
  Serial.println(F("# sleeping 240 s (heater off, radio asleep)"));
  Serial.flush();
  for (uint16_t i = 0; i < SLEEP_CYCLES; i++) {
    LowPower.powerDown(SLEEP_8S, ADC_OFF, BOD_OFF);
    sleptS += 8;
  }
}

void loop() {
  // 1. Warm up the heater (already on after the boot self-test, or switched on here).
  digitalWrite(PIN_HEATER, HIGH);
  Serial.println(F("# heater ON, warming up 60 s"));
  unsigned long start = millis();
  float calibSum = 0;
  uint16_t calibCount = 0;
  while (millis() - start < WARMUP_MS) {
    // Sample Rs over the last 10 s of the first warm-up for the R0 calibration.
    if (r0Kohm < 0 && millis() - start >= WARMUP_MS - 10000UL) {
      calibSum += rsKohm(adcToVolts(readAdcAvg()));
      calibCount++;
    }
    delay(1000);
  }
  if (r0Kohm < 0 && calibCount > 0) calibrateR0(calibSum / calibCount);

  // 2. Read + transmit once.
  sendReading(true);

  // 3. Heater + radio off, deep sleep until the next cycle.
  sleepRadioAndHeater();
}
