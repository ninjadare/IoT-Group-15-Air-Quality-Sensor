// Base station — vertical-slice firmware.
//
// Receives LoRa packets from the edge node, runs a non-blocking NORMAL / WARNING / CRITICAL
// state machine on the reported voc_index (SGP41 edge) or raw_adc (MQ-135 edge), drives the LEDs + fan relay, and forwards everything
// to the PC as one JSON line per event on USB serial:
//   {"type":"rx", ..., "state":"NORMAL","fan":false,"payload":{...edge JSON...}}
//   {"type":"state","from":"NORMAL","to":"WARNING","metric":"voc_index","value":172,"source":"lora","fan":true}
//   {"type":"heartbeat", ...}   every 10 s
//
// Outputs:  NORMAL   green solid, fan off
//           WARNING  yellow solid, fan on
//           CRITICAL red solid,   fan on
//           NO_DATA  yellow blinking. Fan OFF only while the base has just booted and is waiting
//                    for the edge's first packet. Fan ON (fail-safe) once the link is LOST:
//                    nothing for 3 edge periods + 5 s after a packet, or no packet at all within
//                    LINK_GRACE_BOOT_MS of boot. A jammed or dead link vents instead of
//                    leaving the room unwatched with the fan off (security review finding 3).
// The fan keeps running FAN_OFF_DELAY_MS after the alarm clears, so the relay doesn't chatter
// around a threshold.
//
// Security (docs/security.md): every LoRa packet must decrypt + authenticate with the
// provisioned AES-128 key (EAX), be newer than the last one from that node (replay window in
// NVS) and arrive >= 4 s after the last accepted one (rate limit). Anything else is dropped
// before parsing and logged as {"type":"reject","reason":...}; > 20 rejects in 60 s logs
// {"type":"alert","reason":"rf_flood"} and fast-blinks the yellow LED. Key provisioning:
// include/guard_security.h. Log signing (ES256: software key in NVS now, ATECC608A once
// provisioned): include/guard_atecc.h.
//
// Test mode (env `demo` only, -D DEMO_INJECTION; compiled out of the deployment env `esp32dev`):
// press button 1 (D32) to toggle potentiometer injection (D34). While on, LoRa
// packets are received and DROPPED (counted in the heartbeat as lora_dropped), and the pot
// drives the FSM instead. The pot's full turn maps to 0..POT_SIM_MAX so the travel splits into
// even thirds: NORMAL | WARNING | CRITICAL. The FSM is fed every 100 ms (snappy), and a
// simulated reading is printed every second:
//   {"type":"rx","simulated":true,...,"payload":{"node":"POT","seq":N,"raw_adc":N,"status":"ok"}}
// No buzzer / OLED yet.
//
// Cloud (include/guard_cloud.h): every logged line is also published over Wi-Fi + MQTT/TLS to
// the EMQX broker, plus retained session summaries (nodes, counters, histogram) and a 24 h
// per-minute history, for the web dashboard in dashboard/index.html. Runs on core 0; if the
// board has no cloud credentials it behaves exactly as before.

#include <Arduino.h>
#include <SPI.h>
#include <RH_RF95.h>
#include <esp_system.h>
#include "guard_security.h"
#include "guard_cloud.h"
#include "guard_atecc.h"

// ---- Pins ----
const uint8_t PIN_LORA_CS  = 14;
const uint8_t PIN_LORA_RST = 26;
const uint8_t PIN_LORA_IRQ = 25;
const uint8_t PIN_OLED_CS  = 5;    // shares the SPI bus; hold it deselected
const uint8_t PIN_LED_RED  = 2;
const uint8_t PIN_LED_YEL  = 4;
const uint8_t PIN_LED_GRN  = 15;
const uint8_t PIN_FAN      = 12;   // HIGH = relay on = fan spinning
const uint8_t PIN_BTN1     = 32;   // active LOW
const uint8_t PIN_POT      = 34;

// ---- Thresholds on edge raw_adc (Uno 10-bit, 0-1023). Clean warm air reads ~40-55. ----
// Gas (e.g. IPA vapour) lowers Rs, which RAISES raw_adc. ADC_WARNING must match ADC_ALERT in
// edge-node/src/regular/main.cpp (the edge starts its fast-transmit alert at the same value).
const int ADC_WARNING  = 100;
const int ADC_CRITICAL = 250;
// ---- Thresholds on edge voc_index (SGP41, Sensirion VOC index 1-500, 100 = typical air). ----
// Starting values; calibrate with the IPA test. VOC_WARNING must match VOC_ALERT in
// edge-node/src/sgp/main.cpp. A packet with voc_index uses these, one with only raw_adc the ADC ones.
const int VOC_WARNING  = 150;
const int VOC_CRITICAL = 300;
const int HYSTERESIS   = 0;        // 0: state drops the moment a reading is below the threshold
                                   // (the fan then still holds FAN_OFF_DELAY_MS)

// ---- Timing ----
const float         LORA_FREQ_MHZ   = 915.0;
const unsigned long HEARTBEAT_MS    = 10000UL;
// NO_DATA if nothing arrives for 3 edge periods + 5 s. The edge reports its period ("period_s")
// in every packet, so this follows whichever edge firmware (slice test 10 s / regular 300 s) runs.
const unsigned long DEFAULT_PERIOD_S = 10;
// Longest wait for the first edge packet after a base boot before NO_DATA counts as a lost link
// (fan on): 3 periods of the slowest edge firmware (`regular`, 300 s) + 5 s.
const unsigned long LINK_GRACE_BOOT_MS = (300UL * 3 + 5) * 1000UL;
const unsigned long FAN_OFF_DELAY_MS = 5000UL;  // fan keeps running this long after the alarm
                                                // clears. DEMO value; ~30000 for deployment.
const unsigned long POT_SAMPLE_MS   = 100UL;    // FSM update rate in pot mode
const unsigned long POT_PRINT_MS    = 1000UL;   // simulated-reading print/log rate
// Full pot turn -> 0..POT_SIM_MAX, i.e. NORMAL / WARNING / CRITICAL each get a third of the knob.
const int POT_SIM_MAX = ADC_CRITICAL + (ADC_CRITICAL - ADC_WARNING);
const unsigned long BLINK_MS        = 500UL;
const unsigned long DEBOUNCE_MS     = 50UL;

enum State { NO_DATA, NORMAL, WARNING, CRITICAL };
const char *stateName(State s) {
  switch (s) { case NORMAL: return "NORMAL"; case WARNING: return "WARNING";
               case CRITICAL: return "CRITICAL"; default: return "NO_DATA"; }
}

// The radio's G0 (DIO0) line is POLLED from loop() instead of driving an interrupt. RadioHead's
// interrupt handler reads the FIFO over SPI, and on the ESP32 SPI takes a FreeRTOS lock, which
// must not happen inside an ISR: under the 5 s ALERT packet rate that panicked the board
// ("assert failed: xQueueSemaphoreTake", corrupted backtrace, ~1 reset per 3 packets, 2026-11-28).
// Built with RH_INVALID_PIN, RadioHead attaches no interrupt; G0 stays HIGH until the handler
// clears the radio's IRQ flags, so a level check in loop() never misses a packet.
class PolledRF95 : public RH_RF95 {
 public:
  PolledRF95(uint8_t cs) : RH_RF95(cs, RH_INVALID_PIN) {}
  void poll() { if (digitalRead(PIN_LORA_IRQ) == HIGH) handleInterrupt(); }
};
PolledRF95 rf95(PIN_LORA_CS);
bool loraOk = false;
uint32_t rxCount = 0;

State state = NO_DATA;
bool fanOn = false;
bool linkLost = false;             // NO_DATA because the link timed out (not just "no packet yet")
unsigned long lastAlarmMs = 0;     // last time state was WARNING/CRITICAL
unsigned long edgePeriodS = DEFAULT_PERIOD_S;
unsigned long lastHeartbeat = 0, lastReadingMs = 0, lastPotSample = 0, lastPotPrint = 0;
bool injection = false;
uint32_t potSeq = 0, loraDropped = 0;
int lastBtn = HIGH, btnStable = HIGH;
unsigned long btnChangedAt = 0;

// ---------------------------------------------------------------- outputs

void setFan(bool on, const char *why, unsigned long now) {
  if (on == fanOn) return;
  fanOn = on;
  digitalWrite(PIN_FAN, on ? HIGH : LOW);
  cloudFan(on, now);
  char line[96];
  snprintf(line, sizeof(line), "{\"type\":\"fan\",\"fan\":%s,\"why\":\"%s\",\"ms\":%lu}", on ? "true" : "false", why, now);
  emitLine(line);
}

void updateOutputs(unsigned long now) {
  bool blink = (now / BLINK_MS) % 2;
  digitalWrite(PIN_LED_GRN, state == NORMAL);
  bool flood = (long)(floodShowUntil - now) > 0;
  bool fastBlink = (now / 100) % 2;
  digitalWrite(PIN_LED_YEL, flood ? fastBlink : (state == WARNING || (state == NO_DATA && blink)));
  digitalWrite(PIN_LED_RED, state == CRITICAL);
  // Fan runs during an alarm and for FAN_OFF_DELAY_MS after it clears, however long the alarm
  // lasted. A LOST link (jamming, dead edge, flat power bank) counts as an alarm: fail safe,
  // vent. NO_DATA right after boot, before the edge was ever heard, leaves the fan as it is.
  if (state == WARNING || state == CRITICAL) { lastAlarmMs = now; setFan(true, "alarm", now); }
  else if (state == NO_DATA && linkLost)     { lastAlarmMs = now; setFan(true, "link_lost", now); }
  else if (state == NORMAL && now - lastAlarmMs >= FAN_OFF_DELAY_MS) setFan(false, "clear", now);
}

// ---------------------------------------------------------------- state machine

struct Metric { const char *name; int warning, critical; };
const Metric METRIC_ADC = {"raw_adc", ADC_WARNING, ADC_CRITICAL};
const Metric METRIC_VOC = {"voc_index", VOC_WARNING, VOC_CRITICAL};
const Metric METRIC_NONE = {"none", 0, 0};  // state changes that aren't driven by a reading

State classify(int v, const Metric &m, State cur) {
  // Step up immediately; step down only once below threshold - HYSTERESIS.
  if (v >= m.critical) return CRITICAL;
  if (cur == CRITICAL && v >= m.critical - HYSTERESIS) return CRITICAL;
  if (v >= m.warning) return WARNING;
  if (cur == WARNING && v >= m.warning - HYSTERESIS) return WARNING;
  return NORMAL;
}

void setState(State next, int v, const Metric &m, const char *source, unsigned long now) {
  if (next == state) return;
  State prev = state;
  state = next;
  cloudState(prev, next, now);
  updateOutputs(now);
  char line[160];
  snprintf(line, sizeof(line), "{\"type\":\"state\",\"from\":\"%s\",\"to\":\"%s\",\"metric\":\"%s\",\"value\":%d,\"source\":\"%s\",\"fan\":%s}",
           stateName(prev), stateName(next), m.name, v, source, fanOn ? "true" : "false");
  emitLine(line);
}

void feedReading(int v, const Metric &m, const char *source, unsigned long now) {
  lastReadingMs = now;
  linkLost = false;
  setState(classify(v, m, state), v, m, source, now);
}

// ---------------------------------------------------------------- payload helpers

// Pulls an integer field out of the edge JSON without a JSON library. Returns false if absent.
bool extractInt(const char *json, const char *key, int &out) {
  char pat[24];
  snprintf(pat, sizeof(pat), "\"%s\":", key);
  const char *p = strstr(json, pat);
  if (!p) return false;
  p += strlen(pat);
  if (!(*p == '-' || isdigit((unsigned char)*p))) return false;
  out = atoi(p);
  return true;
}

// Copies a short string field ("key":"value") into out. Returns false if absent.
bool extractStr(const char *json, const char *key, char *out, size_t cap) {
  char pat[24];
  snprintf(pat, sizeof(pat), "\"%s\":\"", key);
  const char *p = strstr(json, pat);
  if (!p) return false;
  p += strlen(pat);
  size_t i = 0;
  while (*p && *p != '"' && i + 1 < cap) out[i++] = *p++;
  out[i] = '\0';
  return true;
}

bool looksLikeJsonObject(const char *s, size_t len) {
  if (len < 2 || s[0] != '{' || s[len - 1] != '}') return false;
  for (size_t i = 0; i < len; i++)
    if ((uint8_t)s[i] < 0x20 || (uint8_t)s[i] > 0x7e) return false;
  return true;
}

// ---------------------------------------------------------------- main

void logReject(Verdict v, uint8_t len, uint8_t node, uint32_t boot, uint32_t pseq, unsigned long now) {
  bool flood = countReject(v, now);
  char line[200];
  if (v == PKT_REPLAY || v == PKT_RATE)
    snprintf(line, sizeof(line), "{\"type\":\"reject\",\"reason\":\"%s\",\"rx_ms\":%lu,\"rssi\":%d,\"len\":%u,\"node\":%u,\"boot\":%lu,\"seq\":%lu}",
             verdictName(v), now, rf95.lastRssi(), len, node, (unsigned long)boot, (unsigned long)pseq);
  else
    snprintf(line, sizeof(line), "{\"type\":\"reject\",\"reason\":\"%s\",\"rx_ms\":%lu,\"rssi\":%d,\"len\":%u}",
             verdictName(v), now, rf95.lastRssi(), len);
  emitLine(line);
  if (flood) {
    snprintf(line, sizeof(line), "{\"type\":\"alert\",\"reason\":\"rf_flood\",\"rejects_in_window\":%lu,\"window_s\":%lu}",
             (unsigned long)floodWindowCount, FLOOD_WINDOW_MS / 1000);
    emitLine(line);
  }
}

void handlePacket(unsigned long now) {
  uint8_t buf[RH_RF95_MAX_MESSAGE_LEN];
  uint8_t len = sizeof(buf);
  if (!rf95.recv(buf, &len)) return;
#ifdef DEMO_INJECTION
  if (injection) { loraDropped++; return; }  // pot mode: ignore the edge entirely
#endif

  // Authenticate before anything looks at the contents: garbage, forgeries and replays never
  // reach the JSON parsing or the FSM.
  char json[RH_RF95_MAX_MESSAGE_LEN + 1];
  uint8_t node; uint32_t boot = 0, pseq = 0;
  Verdict v = openPacket(buf, len, json, node, boot, pseq, now);
  if (v == PKT_OK || v == PKT_RATE) {
    cloudSeq(node, boot, pseq);   // authentic: track seq gaps
    // Security review finding 2: the link key sits unencrypted in the Uno's EEPROM, and reading
    // it out needs a sketch upload, which reboots the edge. Every edge reboot is logged as an
    // alert (also in the cloud), so a key grab can't happen silently. Benign causes (power bank
    // cut-out, manual reset) look the same and have to be explained in the run notes.
    if (edgeRebooted) {
      edgeRebooted = false;
      char line[160];
      snprintf(line, sizeof(line), "{\"type\":\"alert\",\"reason\":\"edge_reboot\",\"node\":%u,\"boot_prev\":%lu,\"boot\":%lu,\"seq\":%lu}",
               node, (unsigned long)edgePrevBoot, (unsigned long)boot, (unsigned long)pseq);
      emitLine(line);
    }
  }
  if (v != PKT_OK || !looksLikeJsonObject(json, strlen(json))) {
    logReject(v == PKT_OK ? PKT_MALFORMED : v, len, node, boot, pseq, now);
    return;
  }
  rxCount++;

  // Feed the FSM first so the rx line records the state this reading produced.
  // Only "status":"ok" readings feed it: warm-up readings are ignored (MQ-135 cold-start spike,
  // SGP41 VOC index still 0), and so are SGP41 "sensor_error" packets.
  int level = -1, period = 0;
  const Metric *metric = &METRIC_NONE;
  if (extractInt(json, "period_s", period) && period > 0) edgePeriodS = period;
  bool usable = strstr(json, "\"status\":\"ok\"") != nullptr;
  if (usable && extractInt(json, "voc_index", level)) {
    metric = &METRIC_VOC;
    feedReading(level, METRIC_VOC, "lora", now);
  } else if (usable && extractInt(json, "raw_adc", level)) {
    metric = &METRIC_ADC;
    feedReading(level, METRIC_ADC, "lora", now);
  } else {
    level = -1;
    lastReadingMs = now;  // link is alive even if this reading isn't usable
    linkLost = false;
  }
  char sensor[8] = "mq135", status[14] = "?";
  extractStr(json, "sensor", sensor, sizeof(sensor));
  extractStr(json, "status", status, sizeof(status));
  cloudRx(node, rf95.lastRssi(), rf95.lastSNR(), period, sensor, status, metric->name, level, now);

  char line[400];
  snprintf(line, sizeof(line),
           "{\"type\":\"rx\",\"rx_ms\":%lu,\"rssi\":%d,\"snr\":%d,\"len\":%u,\"auth\":true,\"boot\":%lu,\"state\":\"%s\",\"fan\":%s,\"payload\":%s}",
           now, rf95.lastRssi(), rf95.lastSNR(), len, (unsigned long)boot, stateName(state),
           fanOn ? "true" : "false", json);
  emitLine(line);
}

#ifdef DEMO_INJECTION
// One simulated reading from the pot, shaped like an edge packet so the PC logs/shows it the
// same way (flagged "simulated":true and node "POT" so it can't be mistaken for real data).
void simulatePotReading(unsigned long now) {
  long raw = 0;
  for (int i = 0; i < 8; i++) raw += analogRead(PIN_POT);  // average out ESP32 ADC noise
  int adc = (int)((raw / 8) * POT_SIM_MAX / 4095);
  feedReading(adc, METRIC_ADC, "pot", now);
  if (now - lastPotPrint < POT_PRINT_MS) return;
  lastPotPrint = now;
  char line[200];
  snprintf(line, sizeof(line), "{\"type\":\"rx\",\"simulated\":true,\"rx_ms\":%lu,\"state\":\"%s\",\"fan\":%s,"
           "\"payload\":{\"node\":\"POT\",\"seq\":%lu,\"raw_adc\":%d,\"voltage\":%.3f,\"status\":\"ok\"}}",
           now, stateName(state), fanOn ? "true" : "false", (unsigned long)potSeq++, adc, adc * 5.0 / 1023.0);
  emitLine(line);
}

void handleButton(unsigned long now) {
  int b = digitalRead(PIN_BTN1);
  if (b != lastBtn) { lastBtn = b; btnChangedAt = now; }
  if (now - btnChangedAt > DEBOUNCE_MS && b != btnStable) {
    btnStable = b;
    if (b == LOW) {
      injection = !injection;
      char line[48];
      snprintf(line, sizeof(line), "{\"type\":\"mode\",\"injection\":%s}", injection ? "true" : "false");
      emitLine(line);
      if (injection) lastPotSample = lastPotPrint = now - POT_PRINT_MS;  // print one right away
      else lastReadingMs = now;                           // give LoRa a fresh timeout window
    }
  }
}

#endif

const char *resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:  return "power_on";
    case ESP_RST_EXT:      return "external_pin";
    case ESP_RST_SW:       return "software";
    case ESP_RST_PANIC:    return "panic_crash";
    case ESP_RST_INT_WDT:  return "interrupt_watchdog";
    case ESP_RST_TASK_WDT: return "task_watchdog";
    case ESP_RST_WDT:      return "other_watchdog";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_DEEPSLEEP:return "deep_sleep";
    default:               return "unknown";
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_OLED_CS, OUTPUT); digitalWrite(PIN_OLED_CS, HIGH);
  pinMode(PIN_LED_RED, OUTPUT); pinMode(PIN_LED_YEL, OUTPUT); pinMode(PIN_LED_GRN, OUTPUT);
  pinMode(PIN_FAN, OUTPUT);     digitalWrite(PIN_FAN, LOW);
  pinMode(PIN_BTN1, INPUT_PULLUP);
  delay(300);

  securityBegin();   // NVS key + replay state, 3 s KEY window (host/provision.py)
  ateccBegin();      // ATECC read-only (serial + lock status); signs with it if provisioned,
                     // else with the software log key in NVS

  pinMode(PIN_LORA_RST, OUTPUT);
  digitalWrite(PIN_LORA_RST, LOW);  delay(10);
  digitalWrite(PIN_LORA_RST, HIGH); delay(10);

  pinMode(PIN_LORA_IRQ, INPUT);
  loraOk = rf95.init() && rf95.setFrequency(LORA_FREQ_MHZ);
#ifdef DEMO_INJECTION
  const char *build = "demo";
#else
  const char *build = "deploy";
#endif
  cloudBegin(VOC_WARNING, VOC_CRITICAL, ADC_WARNING, ADC_CRITICAL, millis());  // after the key window
  char bootLine[600];
  snprintf(bootLine, sizeof(bootLine), "{\"type\":\"boot\",\"fw\":\"%s\",\"build\":\"%s\",\"reset_reason\":\"%s\",\"lora_ok\":%s,\"freq_mhz\":%.1f,"
                "\"adc_warning\":%d,\"adc_critical\":%d,\"voc_warning\":%d,\"voc_critical\":%d,\"keyed\":%s,\"key_fp\":\"%s\","
                "\"atecc\":{\"found\":%s,\"serial\":\"%s\",\"provisioned\":%s},\"log_sign\":{\"on\":%s,\"source\":\"%s\",\"kid\":\"%s\"},\"cloud\":%s}",
                FW_GIT, build, resetReasonName(esp_reset_reason()), loraOk ? "true" : "false", LORA_FREQ_MHZ,
                ADC_WARNING, ADC_CRITICAL, VOC_WARNING, VOC_CRITICAL, keyed ? "true" : "false", keyFp,
                ateccFound ? "true" : "false", ateccSerial, ateccProvisioned ? "true" : "false",
                signing ? "true" : "false", signSource, signKid, cloudProvisioned ? "true" : "false");
  emitLine(bootLine);
  printPubKey();
  if (loraOk) rf95.setModeRx();
}

void loop() {
  unsigned long now = millis();

  if (loraOk) rf95.poll();
  if (loraOk && rf95.available()) handlePacket(now);
#ifdef DEMO_INJECTION
  handleButton(now);
  if (injection && now - lastPotSample >= POT_SAMPLE_MS) {
    lastPotSample = now;
    simulatePotReading(now);
  }
#endif

  unsigned long linkTimeoutMs = (injection ? DEFAULT_PERIOD_S : edgePeriodS * 3 + 5) * 1000UL;
  if (state != NO_DATA && now - lastReadingMs > linkTimeoutMs) {
    linkLost = true;
    setState(NO_DATA, -1, METRIC_NONE, "timeout", now);
  }
  // Base booted (or re-keyed) and the edge has never been heard: after the grace period that is
  // a lost link too (e.g. base rebooted while the link was being jammed).
  if (state == NO_DATA && !linkLost && lastReadingMs == 0 && now > LINK_GRACE_BOOT_MS) {
    linkLost = true;
    char line[96];
    snprintf(line, sizeof(line), "{\"type\":\"alert\",\"reason\":\"no_link_since_boot\",\"after_s\":%lu}", now / 1000);
    emitLine(line);
  }

  updateOutputs(now);
  cloudPoll(now, emitLine);
  cloudSerialSummary(now, printSigned);

  if (now - lastHeartbeat >= HEARTBEAT_MS) {
    lastHeartbeat = now;
    // Signed too, so the base's own counters (rx, rejects, state, fan) can't be edited in the log.
    char hb[480];
    snprintf(hb, sizeof(hb), "{\"type\":\"heartbeat\",\"uptime_ms\":%lu,\"lora_ok\":%s,\"rx_count\":%lu,"
                  "\"state\":\"%s\",\"fan\":%s,\"injection\":%s,\"lora_dropped\":%lu,\"keyed\":%s,"
                  "\"signing\":%s,\"auth_fail\":%lu,\"replay\":%lu,\"rate_limited\":%lu,\"malformed\":%lu,"
                  "\"wifi\":%s,\"mqtt\":%s,\"pub_ok\":%lu,\"pub_fail\":%lu,\"sign_ms_max\":%lu}",
                  now, loraOk ? "true" : "false", rxCount, stateName(state),
                  fanOn ? "true" : "false", injection ? "true" : "false", loraDropped,
                  keyed ? "true" : "false", signing ? "true" : "false",
                  cntAuthFail, cntReplay, cntRate, cntMalformed,
                  cloudWifiUp() ? "true" : "false", cloudMqttUp() ? "true" : "false",
                  (unsigned long)stats.pubOk, (unsigned long)stats.pubFail, signMsMax);
    printSigned(hb);
  }
}
