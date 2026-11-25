// Edge node — POWER BANK auto-shut-off test (pio run -d edge-node -e powerbank -t upload).
// The MQ-135 heater is NEVER switched on, so the Uno draws only its idle/sleep current: the
// lowest load the bank will ever see, i.e. the worst case for a bank that turns itself off
// below ~50–100 mA.
//
// Same rhythm as the `regular` build's sleep phase: wake, send one tiny LoRa heartbeat, radio to
// sleep, POWER_DOWN 33 x 8 s (~264 s + WDT overrun ≈ 270 s), repeat.
//
// How to read the result: run base station + host/logger.py on the PC, power the Uno from the
// bank only. Each heartbeat shows up as an `rx` line (status "warmup", so the base station's FSM
// ignores it). When the packets stop (base station goes NO_DATA after ~3 periods), the bank has
// shut off; the last seq/uptime_s tells you how long it stayed on. If seq ever goes back to 0,
// the bank cut out briefly and came back (Uno rebooted).

#include <Arduino.h>
#include <LowPower.h>

const uint16_t PERIOD_S     = 300;  // reported to the base station (NO_DATA timeout = 3x this)
const uint16_t SLEEP_CYCLES = 33;   // 33 x 8 s, same as `regular`
#include "edge_common.h"

void setup() {
  pinMode(PIN_HEATER, OUTPUT);
  digitalWrite(PIN_HEATER, LOW);    // heater off for the whole test
  Serial.begin(115200);
  securityBegin();  // key window + boot counter (edge_security.h)
  delay(200);
  Serial.println(F("# Group 15 edge node — POWER BANK test (heater never on, heartbeat every ~270 s)"));
  initLora();
}

void loop() {
  // A0 reads ~1023 with the heater off (module GND floating); sent as-is, status "warmup".
  sendReading(false);
  if (loraOk) rf95.sleep();
  Serial.flush();
  for (uint16_t i = 0; i < SLEEP_CYCLES; i++) {
    LowPower.powerDown(SLEEP_8S, ADC_OFF, BOD_OFF);
    sleptS += 8;
  }
}
