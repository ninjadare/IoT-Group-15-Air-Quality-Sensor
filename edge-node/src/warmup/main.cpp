// Edge node — WARMUP characterisation build (pio run -d edge-node -e warmup -t upload).
// Bench test, Uno on USB, run with: host/.venv/bin/python host/logger.py --port /dev/cu.usbmodem…
// Then analyse with: host/.venv/bin/python host/warmup_analysis.py [logs/run_…]
//
// Reproduces the real duty cycle (heater ON, then OFF for a while) but samples A0 once a second
// during every heater-on phase so we can see how long the reading takes to settle after an
// N-second heater-off period. Off-times are interleaved across repetitions (60,120,240,480 s,
// then again) so slow drift of room air / temperature doesn't bias one off-time.
//
// Output lines (CSV, ride in events.json as raw text):
//   #W,<cycle>,<off_s>,<t_s>,<a0>     one per second while the heater is on (t_s=0 is D7 HIGH)
//   #WEND,<cycle>,<off_s>             end of a heater-on phase
// off_s = -1 on the first cycle (heater state before boot unknown: treat as cold start).
// No LoRa and no sleep: the radio is irrelevant here and millis() stays accurate.

#include <Arduino.h>

const uint8_t  PIN_MQ_AO  = A0;
const uint8_t  PIN_HEATER = 7;

const uint16_t ON_S        = 120;                    // heater-on window per cycle (>= any plausible warm-up)
const uint16_t OFF_S[]     = {60, 120, 240, 480};    // heater-off durations to test
const uint8_t  N_OFF       = sizeof(OFF_S) / sizeof(OFF_S[0]);
const uint8_t  REPS        = 3;                      // repetitions of the whole sweep
const uint8_t  AVG_SAMPLES = 8;                      // averaged per 1 s sample to cut ADC noise

int readA0() {
  long sum = 0;
  for (uint8_t i = 0; i < AVG_SAMPLES; i++) { sum += analogRead(PIN_MQ_AO); delay(2); }
  return (int)(sum / AVG_SAMPLES);
}

void heaterOnPhase(uint16_t cycle, int16_t offS) {
  digitalWrite(PIN_HEATER, HIGH);
  unsigned long t0 = millis();
  for (uint16_t t = 0; t <= ON_S; t++) {
    while (millis() - t0 < (unsigned long)t * 1000UL) {}   // 1 s grid, no drift
    Serial.print(F("#W,")); Serial.print(cycle); Serial.print(','); Serial.print(offS);
    Serial.print(','); Serial.print(t); Serial.print(','); Serial.println(readA0());
  }
  Serial.print(F("#WEND,")); Serial.print(cycle); Serial.print(','); Serial.println(offS);
}

void heaterOffPhase(uint16_t offS) {
  digitalWrite(PIN_HEATER, LOW);
  Serial.print(F("# heater OFF for ")); Serial.print(offS); Serial.println(F(" s"));
  for (uint16_t s = 0; s < offS; s++) delay(1000);
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_HEATER, OUTPUT);
  digitalWrite(PIN_HEATER, LOW);
  delay(200);
  Serial.println(F("# Group 15 edge node — WARMUP characterisation build"));
  Serial.println(F("# Keep the sensor in still room air, no IPA nearby. Cycle 0 = first/cold start."));
  uint32_t total = ON_S + 1;
  for (uint8_t r = 0; r < REPS; r++) for (uint8_t i = 0; i < N_OFF; i++) total += ON_S + 1 + OFF_S[i];
  Serial.print(F("# total runtime ~")); Serial.print(total / 60); Serial.println(F(" min"));
}

void loop() {
  static bool done = false;
  if (done) { delay(1000); return; }

  uint16_t cycle = 0;
  heaterOnPhase(cycle++, -1);                         // cold-ish start
  for (uint8_t r = 0; r < REPS; r++) {
    for (uint8_t i = 0; i < N_OFF; i++) {
      heaterOffPhase(OFF_S[i]);
      heaterOnPhase(cycle++, OFF_S[i]);
    }
  }
  digitalWrite(PIN_HEATER, LOW);
  Serial.println(F("# DONE"));
  done = true;
}
