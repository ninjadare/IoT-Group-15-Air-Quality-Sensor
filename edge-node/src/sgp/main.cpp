// Edge node — SGP41 build (pio run -d edge-node -e sgp -t upload).
// Sensirion SGP41 (VOC + NOx) on the Uno's I2C (SDA A4, SCL A5) instead of the MQ-135.
//
// The SGP41's hot plate draws ~3 mA (the MQ-135 heater ~130 mA), so there is no heater duty
// cycle: the sensor is measured once a second, all the time, which is what Sensirion's gas index
// algorithm needs (it adapts to the sensor's own baseline from a continuous 1 Hz signal). The Uno
// stays awake between samples (no POWER_DOWN): ticks are paced by millis() at exactly 1 s, ~55 mA
// total => ~100 h on ~6,000 mAh usable, and the steady draw keeps a power bank from auto-shutting off.
// Only the radio is put to sleep between packets.
//
// Boot: KEY window (edge_security.h) -> LoRa init -> SGP41 self-test + serial number -> 10 s
// conditioning (datasheet: needed after power-up, never longer than 10 s) -> 1 Hz sampling.
// The first WARMUP_TICKS readings are sent with "status":"warmup" (the VOC index reads 0 during
// the algorithm's first 45 s); the base station ignores those and ALERT is not armed.
//
// NORMAL: one packet every PERIOD_S ticks. ALERT: when voc_index >= VOC_ALERT the next packet
// goes out right away (as soon as >= ALERT_PERIOD_S ticks since the last one, because the base
// station rejects packets < 4 s apart), then one every ALERT_PERIOD_S until ALERT_CLEAR_READS
// consecutive sent readings are < VOC_ALERT.
//
// Payload: {"node":"01","seq":N,"uptime_s":N,"period_s":N,"sensor":"sgp41","sraw_voc":N,
//           "sraw_nox":N,"voc_index":N,"status":"warmup"|"ok"|"sensor_error"}
// voc_index: 1-500, 100 = this sensor's recent average air; higher = more VOC than usual.
// sraw_*: raw ticks (more gas = LOWER sraw_voc).
// USB: '#' lines are diagnostics (one per tick), '{' lines are the payload plaintext.

#include <Arduino.h>
// Sensirion's plain C algorithm with the state in a static struct: the Arduino wrapper classes
// allocate it on the heap, and on the Uno's 2 KB that collided with the stack (VOC index stuck at
// 1 on hardware while the same code on a PC responded within 3 s). Only the VOC index is
// computed; NOx is sent raw (a second 164-byte state didn't fit).
extern "C" {
#include "algorithm/sensirion_gas_index_algorithm.h"
}

const uint16_t PERIOD_S          = 60;   // NORMAL packet interval (NO_DATA timeout at base = 3x + 5 s)
const uint16_t WARMUP_TICKS      = 60;   // after conditioning; VOC index blackout is 45 s
const uint8_t  CONDITION_S       = 10;
const int      VOC_ALERT         = 150;  // keep equal to VOC_WARNING in base-station/src/main.cpp
const uint16_t ALERT_PERIOD_S    = 5;
const uint8_t  ALERT_CLEAR_READS = 3;
#include "edge_radio.h"
#include "sgp41.h"

GasIndexAlgorithmParams vocAlgo;


uint32_t tick = 0, lastTxTick = 0;
bool     sentAny = false, alert = false;
uint8_t  clearCount = 0;
uint8_t  sgpErrors = 0;
uint32_t nextTickMs = 0;   // millis() deadline of the next 1 Hz tick

// ---------------------------------------------------------------- setup

void sgpBegin() {
  Wire.begin();
  Wire.setWireTimeout(25000, true);  // never hang the node on a stuck bus
  Serial.println(F("# --- SGP41 self-test (SDA A4, SCL A5, addr 0x59) ---"));
  uint16_t sn[3];
  if (sgpSerial(sn)) {
    char b[16];
    snprintf(b, sizeof(b), "%04x%04x%04x", sn[0], sn[1], sn[2]);
    Serial.print(F("# SGP41 serial ")); Serial.println(b);
  } else {
    Serial.println(F("# FAIL: SGP41 not answering. Check VIN/GND, SDA->A4, SCL->A5, and that the breakout has pull-ups."));
  }
  long st = sgpSelfTest();
  if (st < 0)                Serial.println(F("# FAIL: self-test got no answer"));
  else if ((st & 0x03) == 0) Serial.println(F("# PASS: SGP41 self-test OK"));
  else { Serial.print(F("# FAIL: self-test result 0x")); Serial.print(st, HEX);
         Serial.println(F(" (bit0 = VOC pixel, bit1 = NOx pixel)")); }

  Serial.println(F("# conditioning 10 s"));
  for (uint8_t i = 0; i < CONDITION_S; i++) {
    unsigned long t0 = millis();
    uint16_t v;
    if (!sgpConditioning(v)) Serial.println(F("# conditioning read failed"));
    while (millis() - t0 < 1000UL) {}
  }
}

void setup() {
  Serial.begin(115200);
  securityBegin();  // key window + boot counter (edge_security.h)
  Serial.println(F("# Group 15 edge node — SGP41 build (continuous 1 Hz sampling, packet every 60 s, ALERT every 5 s)"));
  GasIndexAlgorithm_init(&vocAlgo, GasIndexAlgorithm_ALGORITHM_TYPE_VOC);
  initLora();
  sgpBegin();
  nextTickMs = millis() + 1000UL;
}

// ---------------------------------------------------------------- loop (one tick ~= 1 s)

void sendSgp(bool ok, uint16_t srawVoc, uint16_t srawNox, int32_t voc, bool warm) {
  uint8_t pkt[HDR_LEN + PAYLOAD_MAX + TAG_LEN];
  char *p = (char *)pkt + HDR_LEN;
  int n = snprintf(p, PAYLOAD_MAX, "{\"node\":\"01\",\"seq\":%lu,\"uptime_s\":%lu,\"period_s\":%u,\"sensor\":\"sgp41\"",
                   (unsigned long)seq, (unsigned long)uptimeS(), reportPeriodS);
  if (ok)
    snprintf(p + n, PAYLOAD_MAX - n, ",\"sraw_voc\":%u,\"sraw_nox\":%u,\"voc_index\":%ld,\"status\":\"%s\"}",
             srawVoc, srawNox, (long)voc, warm ? "ok" : "warmup");
  else
    snprintf(p + n, PAYLOAD_MAX - n, ",\"status\":\"sensor_error\"}");
  transmitPacket(pkt);
  lastTxTick = tick;
  sentAny = true;
}

void loop() {
  uint16_t srawVoc = 0, srawNox = 0;
  int32_t voc = 0;
  bool ok = sgpMeasureRaw(srawVoc, srawNox);
  if (ok) {
    sgpErrors = 0;
    GasIndexAlgorithm_process(&vocAlgo, srawVoc, &voc);
  } else if (++sgpErrors == 5) {
    Serial.println(F("# SGP41 read failing: re-initialising I2C"));
    Wire.end();
    Wire.begin();
    Wire.setWireTimeout(25000, true);
  }
  bool warm = tick >= WARMUP_TICKS;

  Serial.print(F("# t=")); Serial.print(tick);
  if (ok) {
    Serial.print(F(" sraw_voc=")); Serial.print(srawVoc);
    Serial.print(F(" sraw_nox=")); Serial.print(srawNox);
    Serial.print(F(" voc_index=")); Serial.print(voc);
  } else {
    Serial.print(F(" SGP41 read error"));
  }
  if (!warm) { Serial.print(F(" warmup ")); Serial.print(WARMUP_TICKS - tick); Serial.print('s'); }
  if (alert) Serial.print(F(" ALERT"));
  Serial.println();

  if (ok && warm && !alert && voc >= VOC_ALERT) {
    alert = true;
    clearCount = 0;
    reportPeriodS = ALERT_PERIOD_S;   // base station's link-lost timeout follows the fast rate
    Serial.print(F("# ALERT: voc_index=")); Serial.print(voc);
    Serial.print(F(" >= ")); Serial.print(VOC_ALERT); Serial.println(F(", sending every 5 s"));
  }

  if (!sentAny || tick - lastTxTick >= reportPeriodS) {
    // Decide whether this reading clears the alert BEFORE building the packet, so the packet
    // already carries the 60 s period_s (otherwise the base station waits 3 x 5 s + 5 s for the
    // next one and falsely reports NO_DATA).
    if (alert) {
      if (ok && voc < VOC_ALERT) clearCount++; else clearCount = 0;
      if (clearCount >= ALERT_CLEAR_READS) {
        alert = false;
        reportPeriodS = PERIOD_S;
        Serial.println(F("# alert cleared, back to one packet per minute"));
      }
    }
    sendSgp(ok, srawVoc, srawNox, voc, warm);
  }

  tick++;
  Serial.flush();
  if (loraOk) rf95.sleep();           // RadioHead wakes the radio again on the next send()
  // Fixed 1 Hz cadence (a long TX or I2C retry just shortens the wait; if we overran, resync).
  while ((int32_t)(millis() - nextTickMs) < 0) {}
  nextTickMs += 1000UL;
  if ((int32_t)(millis() - nextTickMs) > 0) nextTickMs = millis() + 1000UL;
}
