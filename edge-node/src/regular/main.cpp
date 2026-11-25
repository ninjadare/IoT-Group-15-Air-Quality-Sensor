// Edge node — REGULAR (battery) build (pio run -d edge-node -e regular -t upload).
// Every ~5 min: heater on, WARMUP_S warm-up -> read -> transmit -> radio + heater off -> Uno
// POWER_DOWN. The very first warm-up is the full COLD_WARMUP_S because R0 is calibrated at its
// end and a cold sensor has a long transient (ALERT is not armed during it).
//
// ALERT: during every later warm-up A0 is sampled once a second. The moment a sample reaches
// ADC_ALERT the node transmits it immediately (no waiting for the end of the warm-up), keeps the
// heater on and transmits every ALERT_PERIOD_S until ALERT_CLEAR_READS consecutive readings are
// back under ADC_ALERT, then goes back to the normal cycle. The base station decides
// WARNING/CRITICAL (and the fan) from each packet as it arrives.
//
// Env `regular_ipa` (-D IPA_TEST) is the same firmware plus a gas-at-heater-on check: after the
// calibration cycle it prints a prompt to hold alcohol at the sensor from heater-on and logs A0
// once a second (`#IPA,<s since heater on>,<a0>`) through the warm-up.

#include <Arduino.h>
#include <LowPower.h>

const uint16_t PERIOD_S      = 300;  // cycle length reported to the base station (NO_DATA timeout = 3x this)
const uint16_t WARMUP_S      = 36;   // warm-up once calibrated: measured settle ~28 s worst case (warmup env)
const uint16_t COLD_WARMUP_S = 60;   // first warm-up after power-up (R0 calibration)
const uint16_t SLEEP_CYCLES  = 33;   // 33 x 8 s = 264 s POWER_DOWN (SLEEP_8S is LowPower's max);
                                     // 36 + 264 ~= 300 s (+ ~7 s measured WDT overrun)
const int      ADC_ALERT         = 100;  // keep equal to ADC_WARNING in base-station/src/main.cpp
const uint16_t ALERT_PERIOD_S    = 5;    // packet interval while alerting (also reported as period_s)
const uint8_t  ALERT_CLEAR_READS = 3;    // consecutive readings < ADC_ALERT before leaving ALERT
#include "edge_common.h"

// ---------------------------------------------------------------- setup

void setup() {
  Serial.begin(115200);
  securityBegin();  // key window + boot counter (edge_security.h)
  pinMode(PIN_HEATER, OUTPUT);
  digitalWrite(PIN_HEATER, LOW);
  delay(200);
#ifdef IPA_TEST
  Serial.println(F("# Group 15 edge node — REGULAR + IPA response test"));
#else
  Serial.println(F("# Group 15 edge node — REGULAR build (5 min cycle, sleeps between readings)"));
#endif
  initLora();
  selfTest();  // leaves the heater on
}

// ---------------------------------------------------------------- regular (battery) loop

void sleepRadioAndHeater() {
  if (loraOk) rf95.sleep();          // RadioHead wakes the radio again on the next send()
  digitalWrite(PIN_HEATER, LOW);     // pin state is held through POWER_DOWN
  Serial.print(F("# sleeping ")); Serial.print(SLEEP_CYCLES * 8); Serial.println(F(" s (heater off, radio asleep)"));
  Serial.flush();
  for (uint16_t i = 0; i < SLEEP_CYCLES; i++) {
#ifdef IPA_TEST
    if (r0Kohm > 0 && i == SLEEP_CYCLES - 3) { Serial.println(F("# heater ON in ~24 s: get the alcohol ready (not near the sensor yet)")); Serial.flush(); }
    if (r0Kohm > 0 && i == SLEEP_CYCLES - 1) { Serial.println(F("# heater ON in ~8 s")); Serial.flush(); }
#endif
    LowPower.powerDown(SLEEP_8S, ADC_OFF, BOD_OFF);
    sleptS += 8;
  }
}

// Heater stays on; first packet is the reading that tripped the alert, then one every
// ALERT_PERIOD_S until ALERT_CLEAR_READS consecutive readings are below ADC_ALERT.
void alertMode(int firstAdc) {
  Serial.print(F("# ALERT: A0=")); Serial.print(firstAdc);
  Serial.print(F(" >= ")); Serial.print(ADC_ALERT); Serial.println(F(", sending every 5 s"));
  reportPeriodS = ALERT_PERIOD_S;    // so the base station's link-lost timeout follows the fast rate
  uint8_t clearCount = 0;
  unsigned long t0 = millis();
  uint16_t n = 0;
  int adc = sendReading(true, firstAdc);
  while (true) {
    if (adc < ADC_ALERT) clearCount++; else clearCount = 0;
    if (clearCount >= ALERT_CLEAR_READS) break;
    n++;
    while (millis() - t0 < (unsigned long)n * ALERT_PERIOD_S * 1000UL) {}
    adc = sendReading(true);
  }
  reportPeriodS = PERIOD_S;
  Serial.println(F("# alert cleared, back to the normal cycle"));
}

void loop() {
  // 1. Warm up the heater (already on after the boot self-test, or switched on here).
  bool calibrating = r0Kohm < 0;
  unsigned long warmupMs = (calibrating ? COLD_WARMUP_S : WARMUP_S) * 1000UL;
  digitalWrite(PIN_HEATER, HIGH);
  Serial.print(F("# heater ON, warming up ")); Serial.print(warmupMs / 1000UL); Serial.println(F(" s"));
#ifdef IPA_TEST
  bool ipa = !calibrating;
  if (ipa) Serial.println(F("# >>>>>>>>>> HOLD ALCOHOL NEXT TO THE SENSOR NOW (heater just came on) <<<<<<<<<<"));
  else     Serial.println(F("# calibration cycle: do NOT expose alcohol yet. Prompt comes next cycle."));
#endif
  unsigned long start = millis();
  float calibSum = 0;
  uint16_t calibCount = 0;
  uint16_t sec = 0;
  int alertAdc = -1;
  while (millis() - start < warmupMs) {
    // Sample Rs over the last 10 s of the first warm-up for the R0 calibration.
    if (calibrating && millis() - start >= warmupMs - 10000UL) {
      calibSum += rsKohm(adcToVolts(readAdcAvg()));
      calibCount++;
    }
    if (!calibrating) {                      // ALERT is armed once R0 is calibrated
      int a = readAdcAvg(8);
#ifdef IPA_TEST
      Serial.print(F("#IPA,")); Serial.print(sec); Serial.print(','); Serial.println(a);
#endif
      if (a >= ADC_ALERT) { alertAdc = a; break; }
    }
    sec++;
    while (millis() - start < (unsigned long)sec * 1000UL) {}  // 1 s grid
  }
  if (calibrating && calibCount > 0) calibrateR0(calibSum / calibCount);

  // 2. Alert -> transmit right away and keep going; otherwise one normal reading + transmit.
  if (alertAdc >= 0) alertMode(alertAdc);
  else               sendReading(true);

  // 3. Heater + radio off, deep sleep until the next cycle.
  sleepRadioAndHeater();
}
