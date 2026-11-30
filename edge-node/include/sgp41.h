// Minimal Sensirion SGP41 (VOC + NOx) I2C driver for the Uno. Wiring: SDA -> A4, SCL -> A5
// (the Uno's hardware I2C), VIN/GND per the breakout. Address 0x59.
//
// Written against the SGP41 datasheet instead of pulling in Sensirion's driver + core library to
// keep flash down (the Uno is already ~80 % full with RadioHead + Crypto).
//   0x2612 execute_conditioning  (run for the first ~10 s after power-up, never longer)
//   0x2619 measure_raw_signals   -> SRAW_VOC, SRAW_NOX (ticks; MORE VOC = LOWER SRAW_VOC)
//   0x280E execute_self_test     -> 0xXX00 = pass (bit 0 VOC pixel, bit 1 NOx pixel failed)
//   0x3615 turn_heater_off       (idle)
//   0x3682 get_serial_number
// Every 16-bit word on the wire is followed by a CRC-8 (poly 0x31, init 0xFF).
// Measurements are not humidity/temperature compensated (no RH sensor on the edge node): the
// datasheet default parameters 50 %RH / 25 degC are sent.

#pragma once
#include <Arduino.h>
#include <Wire.h>

const uint8_t  SGP41_ADDR        = 0x59;
const uint16_t SGP41_CONDITION   = 0x2612;
const uint16_t SGP41_MEASURE_RAW = 0x2619;
const uint16_t SGP41_SELF_TEST   = 0x280E;
const uint16_t SGP41_HEATER_OFF  = 0x3615;
const uint16_t SGP41_SERIAL      = 0x3682;
const uint16_t SGP41_RH_DEFAULT  = 0x8000;  // 50 %RH
const uint16_t SGP41_T_DEFAULT   = 0x6666;  // 25 degC

uint8_t sgpCrc(uint16_t w) {
  uint8_t crc = 0xFF;
  uint8_t b[2] = {(uint8_t)(w >> 8), (uint8_t)w};
  for (uint8_t i = 0; i < 2; i++) {
    crc ^= b[i];
    for (uint8_t bit = 0; bit < 8; bit++) crc = (crc & 0x80) ? (crc << 1) ^ 0x31 : (crc << 1);
  }
  return crc;
}

void sgpPutWord(uint16_t w) {
  Wire.write((uint8_t)(w >> 8));
  Wire.write((uint8_t)w);
  Wire.write(sgpCrc(w));
}

// Sends cmd (+ RH/T parameters if withParams), waits waitMs, reads nWords CRC-checked words.
// Returns false on a NACK, short read or CRC error.
bool sgpCommand(uint16_t cmd, bool withParams, uint16_t waitMs, uint16_t *out, uint8_t nWords) {
  Wire.beginTransmission(SGP41_ADDR);
  Wire.write((uint8_t)(cmd >> 8));
  Wire.write((uint8_t)cmd);
  if (withParams) { sgpPutWord(SGP41_RH_DEFAULT); sgpPutWord(SGP41_T_DEFAULT); }
  if (Wire.endTransmission() != 0) return false;
  delay(waitMs);
  if (nWords == 0) return true;
  if (Wire.requestFrom(SGP41_ADDR, (uint8_t)(nWords * 3)) != nWords * 3) return false;
  for (uint8_t i = 0; i < nWords; i++) {
    uint16_t w = (uint16_t)Wire.read() << 8;
    w |= Wire.read();
    if (Wire.read() != sgpCrc(w)) return false;
    out[i] = w;
  }
  return true;
}

bool sgpConditioning(uint16_t &srawVoc) { return sgpCommand(SGP41_CONDITION, true, 50, &srawVoc, 1); }

bool sgpMeasureRaw(uint16_t &srawVoc, uint16_t &srawNox) {
  uint16_t w[2];
  if (!sgpCommand(SGP41_MEASURE_RAW, true, 50, w, 2)) return false;
  srawVoc = w[0];
  srawNox = w[1];
  return true;
}

// Returns the raw result word (0xXX00 = pass), or -1 if the sensor didn't answer.
long sgpSelfTest() {
  uint16_t r;
  if (!sgpCommand(SGP41_SELF_TEST, false, 320, &r, 1)) return -1;
  return r;
}

bool sgpHeaterOff() { return sgpCommand(SGP41_HEATER_OFF, false, 1, nullptr, 0); }

bool sgpSerial(uint16_t sn[3]) { return sgpCommand(SGP41_SERIAL, false, 1, sn, 3); }
