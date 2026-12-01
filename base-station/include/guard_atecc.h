// ATECC608A on I2C (SDA 21 / SCL 22, 0x60): signs the base station's log lines (STRIDE R).
//
// READ-ONLY use, same as Lab 6: this code only reads the config zone and asks the chip to sign
// with its slot 0 key. It never writes, configures or locks anything (locking is permanent and
// only course staff provision chips).
//
//   Not provisioned (config or data zone unlocked): boot line reports the serial and
//   "provisioned":false; the base station runs normally, lines are not signed.
//   Provisioned: boot prints {"type":"pubkey",...}; after every rx / state / fan / reject /
//   alert line it prints {"type":"sig","sha256":"<hex of that line>","sig":"<r||s hex>"}.
//   host/verify_logs.py checks those signatures against the public key.
// So signing turns on by itself once a TA provisions the chip; no code change needed.

#pragma once
#include <Arduino.h>
#include <Wire.h>
#include <SparkFun_ATECCX08a_Arduino_Library.h>
#include <SHA256.h>

const uint8_t PIN_I2C_SDA = 21;
const uint8_t PIN_I2C_SCL = 22;
const uint8_t ATECC_ADDR  = 0x60;

ATECCX08A atecc;
bool ateccFound = false, ateccProvisioned = false, signing = false;
char ateccSerial[2 * SERIAL_NUMBER_SIZE + 1] = "none";
char ateccPubHex[129] = "";

void toHexStr(const uint8_t *b, size_t n, char *out) {
  for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]);
  out[2 * n] = '\0';
}

void ateccBegin() {
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  if (!atecc.begin(ATECC_ADDR, Wire, Serial)) return;
  ateccFound = true;
  if (!atecc.readConfigZone(false)) return;          // read only
  toHexStr(atecc.serialNumber, SERIAL_NUMBER_SIZE, ateccSerial);
  ateccProvisioned = atecc.configLockStatus && atecc.dataOTPLockStatus;
  if (!ateccProvisioned) return;
  if (!atecc.generatePublicKey(0, false)) return;    // public half of the slot 0 key
  toHexStr(atecc.publicKey64Bytes, 64, ateccPubHex);
  signing = true;
}

// Prints one log line; if the chip is provisioned, follows it with its signature line.
// Every line is also mirrored to the cloud broker (guard_cloud.h, non-blocking queue).
void emitLine(const char *line) {
  Serial.println(line);
  cloudPublishLine(line);
  if (!signing) return;
  uint8_t d[32];
  SHA256 h;
  h.update(line, strlen(line));
  h.finalize(d, sizeof(d));
  char dHex[65];
  toHexStr(d, 32, dHex);
  if (!atecc.createSignature(d, 0)) {
    Serial.printf("{\"type\":\"sig\",\"sha256\":\"%s\",\"sig\":null,\"error\":\"sign_failed\"}\n", dHex);
    return;
  }
  char sHex[129];
  toHexStr(atecc.signature, 64, sHex);
  Serial.printf("{\"type\":\"sig\",\"sha256\":\"%s\",\"alg\":\"ES256\",\"sig\":\"%s\"}\n", dHex, sHex);
}
