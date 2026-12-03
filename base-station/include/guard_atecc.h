// Log signing (STRIDE R, security review finding 1): every important line the base station
// prints is followed by an ES256 (ECDSA P-256 / SHA-256) signature line, and
// host/verify_logs.py checks them against public keys PINNED in the repo
// (host/trusted_log_keys.json), never against a key found in the log itself. Editing a line
// and recomputing the PC-side hash chain is then no longer enough: the forger would also need
// the base station's private key.
//
// Two signers, same output format:
//   atecc  ATECC608A on I2C (SDA 21 / SCL 22, 0x60), slot 0 key. Used automatically once course
//          staff provision the chip. READ-ONLY use, same as Lab 6: we only read the config zone
//          and ask the chip to sign; we never write, configure or lock anything.
//   soft   Until then: a P-256 key generated on the ESP32 at first boot (hardware RNG) and kept in
//          NVS namespace "glog" (not touched by FORGET / re-keying). Signed with mbedTLS,
//          deterministic ECDSA (RFC 6979), so no per-signature randomness is needed.
//          Weaker than the ATECC: NVS isn't encrypted (no flash encryption on kit boards), so
//          someone holding the ESP32 could dump the key over USB. It still moves the attack from
//          "edit a text file on the logger PC" to "physically take and dump the base station".
//          Erasing the flash makes a new key; it then has to be pinned again.
//
// Output (USB only; the cloud copy of each line is protected by TLS instead):
//   boot:  {"type":"pubkey","alg":"ES256","source":"soft"|"atecc","kid":"<8 hex>","pubkey":"<X||Y hex>",...}
//   after every signed line: {"type":"sig","kid":"<8 hex>","sha256":"<hex of that line>","alg":"ES256","sig":"<r||s hex>"}
// Signed lines: boot, rx, state, fan, reject, alert, mode, cloud status, heartbeat, summary.

#pragma once
#include <Arduino.h>
#include <Wire.h>
#include <Preferences.h>
#include <SparkFun_ATECCX08a_Arduino_Library.h>
#include <SHA256.h>
#include <esp_random.h>
#include <bootloader_random.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/ecp.h>

const uint8_t PIN_I2C_SDA = 21;
const uint8_t PIN_I2C_SCL = 22;
const uint8_t ATECC_ADDR  = 0x60;

ATECCX08A atecc;
bool ateccFound = false, ateccProvisioned = false, signing = false;
char ateccSerial[2 * SERIAL_NUMBER_SIZE + 1] = "none";
char signPubHex[129] = "";   // X||Y of the active signing key
char signKid[9] = "none";    // key id: first 4 bytes of SHA-256(X||Y), also in trusted_log_keys.json
const char *signSource = "none";
unsigned long signMsMax = 0; // slowest signature so far (reported in the heartbeat)

// Software signer state (only used while the ATECC isn't provisioned).
mbedtls_ecp_group softGrp;
mbedtls_mpi softD;
bool softReady = false;

void toHexStr(const uint8_t *b, size_t n, char *out) {
  for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]);
  out[2 * n] = '\0';
}

int espRng(void *, unsigned char *buf, size_t len) { esp_fill_random(buf, len); return 0; }

void setPubKey(const uint8_t *xy64, const char *source) {
  toHexStr(xy64, 64, signPubHex);
  SHA256 h; uint8_t d[32];
  h.update(xy64, 64); h.finalize(d, sizeof(d));
  toHexStr(d, 4, signKid);
  signSource = source;
}

// Loads the software key from NVS, or creates one on the first boot. Returns false on any error
// (then the base runs unsigned, exactly as before, and the boot line says so).
bool softBegin() {
  mbedtls_ecp_group_init(&softGrp);
  mbedtls_mpi_init(&softD);
  if (mbedtls_ecp_group_load(&softGrp, MBEDTLS_ECP_DP_SECP256R1) != 0) return false;

  Preferences p;
  p.begin("glog", false);
  uint8_t d[32];
  bool have = p.getBytes("d", d, sizeof(d)) == sizeof(d);
  if (!have) {
    // Wi-Fi isn't up yet, so switch on the RNG's own entropy source while making the key.
    mbedtls_ecp_point q; mbedtls_ecp_point_init(&q);
    bootloader_random_enable();
    int rc = mbedtls_ecp_gen_keypair(&softGrp, &softD, &q, espRng, nullptr);
    bootloader_random_disable();
    mbedtls_ecp_point_free(&q);
    if (rc != 0 || mbedtls_mpi_write_binary(&softD, d, sizeof(d)) != 0) { p.end(); return false; }
    p.putBytes("d", d, sizeof(d));
    Serial.println("{\"type\":\"log_key\",\"result\":\"generated\"}");
  } else if (mbedtls_mpi_read_binary(&softD, d, sizeof(d)) != 0) {
    p.end(); return false;
  }
  p.end();
  memset(d, 0, sizeof(d));

  mbedtls_ecp_point q; mbedtls_ecp_point_init(&q);
  uint8_t pub[65]; size_t olen = 0;
  bool ok = mbedtls_ecp_mul(&softGrp, &q, &softD, &softGrp.G, espRng, nullptr) == 0 &&
            mbedtls_ecp_point_write_binary(&softGrp, &q, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, pub, sizeof(pub)) == 0 &&
            olen == 65;
  mbedtls_ecp_point_free(&q);
  if (!ok) return false;
  setPubKey(pub + 1, "soft");   // drop the 0x04 prefix
  return true;
}

bool softSign(const uint8_t digest[32], uint8_t sig64[64]) {
  mbedtls_mpi r, s;
  mbedtls_mpi_init(&r); mbedtls_mpi_init(&s);
  bool ok = mbedtls_ecdsa_sign_det_ext(&softGrp, &r, &s, &softD, digest, 32, MBEDTLS_MD_SHA256, espRng, nullptr) == 0 &&
            mbedtls_mpi_write_binary(&r, sig64, 32) == 0 &&
            mbedtls_mpi_write_binary(&s, sig64 + 32, 32) == 0;
  mbedtls_mpi_free(&r); mbedtls_mpi_free(&s);
  return ok;
}

void ateccBegin() {
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  if (atecc.begin(ATECC_ADDR, Wire, Serial)) {
    ateccFound = true;
    if (atecc.readConfigZone(false)) {                     // read only
      toHexStr(atecc.serialNumber, SERIAL_NUMBER_SIZE, ateccSerial);
      ateccProvisioned = atecc.configLockStatus && atecc.dataOTPLockStatus;
      if (ateccProvisioned && atecc.generatePublicKey(0, false)) {   // public half of slot 0
        setPubKey(atecc.publicKey64Bytes, "atecc");
        signing = true;
        return;
      }
    }
  }
  softReady = softBegin();
  signing = softReady;
}

// Prints the signing key once at boot (after the boot line). verify_logs.py does NOT trust it;
// it is there so the key can be pinned once (verify_logs.py --pin) on a known-good run.
void printPubKey() {
  if (!signing) return;
  Serial.printf("{\"type\":\"pubkey\",\"alg\":\"ES256\",\"source\":\"%s\",\"kid\":\"%s\",\"atecc_serial\":\"%s\",\"pubkey\":\"%s\"}\n",
                signSource, signKid, ateccSerial, signPubHex);
}

// Prints one line on USB and, when a signer is available, its signature line right after it.
void printSigned(const char *line) {
  Serial.println(line);
  if (!signing) return;
  uint8_t d[32];
  SHA256 h;
  h.update(line, strlen(line));
  h.finalize(d, sizeof(d));
  char dHex[65];
  toHexStr(d, 32, dHex);
  unsigned long t0 = millis();
  uint8_t sig[64];
  bool ok;
  if (softReady) ok = softSign(d, sig);
  else { ok = atecc.createSignature(d, 0); if (ok) memcpy(sig, atecc.signature, 64); }
  unsigned long dt = millis() - t0;
  if (dt > signMsMax) signMsMax = dt;
  if (!ok) {
    Serial.printf("{\"type\":\"sig\",\"kid\":\"%s\",\"sha256\":\"%s\",\"sig\":null,\"error\":\"sign_failed\"}\n", signKid, dHex);
    return;
  }
  char sHex[129];
  toHexStr(sig, 64, sHex);
  Serial.printf("{\"type\":\"sig\",\"kid\":\"%s\",\"sha256\":\"%s\",\"alg\":\"ES256\",\"sig\":\"%s\"}\n", signKid, dHex, sHex);
}

// Every event line: signed on USB and mirrored to the cloud broker (guard_cloud.h, non-blocking queue).
void emitLine(const char *line) {
  printSigned(line);
  cloudPublishLine(line);
}
