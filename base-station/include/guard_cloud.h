// Cloud uplink (rubric "Connect"): the base station publishes everything it sees to an MQTT
// broker in the cloud, and dashboard/index.html shows it live from anywhere.
//
//   edge --LoRa--> ESP32 --Wi-Fi, MQTT over TLS :8883 (broker cert verified)--> EMQX Serverless
//                                                                                   |
//              browser anywhere: dashboard/index.html <--MQTT over WSS :8084--------+
//
// Same broker, credentials and CA as Labs 5/6: Wi-Fi + MQTT credentials live in this board's
// NVS (namespace "iot-lab5", typed once over Serial, never in Git) and the broker's certificate
// is checked against DigiCert Global Root CA (EMQX Serverless chain).
//
// Topics (all under iot/T15/guard/):
//   status   "online" / "offline"                    retained; "offline" is the Last Will
//   event    every JSON line the base station logs   (rx, state, fan, reject, alert, boot, cloud)
//   summary  session statistics, every 10 s          retained: nodes, counters, histogram
//   history  per-minute max reading, last 24 h       retained, every 60 s
// Retained = a dashboard opened later gets the current summary + history immediately.
// The same summary is also printed on USB every 60 s ({"type":"summary"}), so the PC logger
// keeps timestamped snapshots of what the dashboard showed (host/session_report.py).
//
// The network runs in its own FreeRTOS task on core 0. loop() (core 1) only drops lines into a
// queue and updates counters, so a slow TLS handshake or a Wi-Fi outage never delays LoRa
// polling, the FSM or the fan. If the uplink is down the newest QUEUE_LEN events are kept and
// older ones are counted as queue_dropped; the PC logger on USB still gets everything.
//
// Provisioning (inside the 3 s boot window, see guard_security.h), one value per line:
//   WIFI_SSID[2|3] <ssid>  WIFI_PASS[2|3] <password>   up to 3 Wi-Fi networks (empty value = clear)
//   MQTT_HOST <host>  MQTT_USER <user>  MQTT_PASS <pw>  CLOUD_FORGET
// The board scans and joins the strongest known network, so e.g. slot 1 = phone hotspot (campus
// demo) and slot 2 = home Wi-Fi (72 h run) both just work. Wi-Fi slots can be changed without
// BUTTON 2: Wi-Fi is only transport (the broker is authenticated by its TLS certificate, so a
// rogue access point can at worst cut the uplink, like unplugging the router). Broker
// credentials and CLOUD_FORGET need BUTTON 2 held at boot once stored, like the link key.
// host/provision.py --wifi / --mqtt types these for you.

#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <time.h>

#define CLOUD_TEAM "T15"
#define CLOUD_TOPIC(x) "iot/" CLOUD_TEAM "/guard/" x
const char *const TOPIC_STATUS  = CLOUD_TOPIC("status");
const char *const TOPIC_EVENT   = CLOUD_TOPIC("event");
const char *const TOPIC_SUMMARY = CLOUD_TOPIC("summary");
const char *const TOPIC_HISTORY = CLOUD_TOPIC("history");

const char *const CLOUD_NVS_NS = "iot-lab5";   // shared with the Lab 5/6 firmware on purpose
const uint16_t MQTT_TLS_PORT = 8883;
const uint16_t MQTT_KEEPALIVE_S = 15;           // broker publishes "offline" ~22 s after we vanish
const unsigned long SUMMARY_MS = 10000UL;
const unsigned long HISTORY_MS = 60000UL;
const unsigned long SERIAL_SUMMARY_MS = 60000UL;   // summary snapshot on USB for the PC logger
const unsigned long WIFI_RETRY_MS = 20000UL;
const unsigned long BACKOFF_MAX_MS = 30000UL;
const uint8_t QUEUE_LEN = 24;
const size_t  QLINE = 512;

// DigiCert Global Root CA: root of the EMQX Serverless certificate chain (verified in Lab 6,
// a wrong root fails with -9984). Public certificate, fine to commit.
//   Source: https://assets.emqx.com/data/emqxsl-ca.crt   notAfter Nov 10 2031
//   SHA-256 43:48:A0:E9:44:4C:78:CB:26:5E:05:8D:5E:89:44:B4:D8:4F:96:62:BD:26:DB:25:7F:89:34:A4:43:C7:01:61
static const char BROKER_CA_PEM[] =
"-----BEGIN CERTIFICATE-----\n"
"MIIDrzCCApegAwIBAgIQCDvgVpBCRrGhdWrJWZHHSjANBgkqhkiG9w0BAQUFADBh\n"
"MQswCQYDVQQGEwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3\n"
"d3cuZGlnaWNlcnQuY29tMSAwHgYDVQQDExdEaWdpQ2VydCBHbG9iYWwgUm9vdCBD\n"
"QTAeFw0wNjExMTAwMDAwMDBaFw0zMTExMTAwMDAwMDBaMGExCzAJBgNVBAYTAlVT\n"
"MRUwEwYDVQQKEwxEaWdpQ2VydCBJbmMxGTAXBgNVBAsTEHd3dy5kaWdpY2VydC5j\n"
"b20xIDAeBgNVBAMTF0RpZ2lDZXJ0IEdsb2JhbCBSb290IENBMIIBIjANBgkqhkiG\n"
"9w0BAQEFAAOCAQ8AMIIBCgKCAQEA4jvhEXLeqKTTo1eqUKKPC3eQyaKl7hLOllsB\n"
"CSDMAZOnTjC3U/dDxGkAV53ijSLdhwZAAIEJzs4bg7/fzTtxRuLWZscFs3YnFo97\n"
"nh6Vfe63SKMI2tavegw5BmV/Sl0fvBf4q77uKNd0f3p4mVmFaG5cIzJLv07A6Fpt\n"
"43C/dxC//AH2hdmoRBBYMql1GNXRor5H4idq9Joz+EkIYIvUX7Q6hL+hqkpMfT7P\n"
"T19sdl6gSzeRntwi5m3OFBqOasv+zbMUZBfHWymeMr/y7vrTC0LUq7dBMtoM1O/4\n"
"gdW7jVg/tRvoSSiicNoxBN33shbyTApOB6jtSj1etX+jkMOvJwIDAQABo2MwYTAO\n"
"BgNVHQ8BAf8EBAMCAYYwDwYDVR0TAQH/BAUwAwEB/zAdBgNVHQ4EFgQUA95QNVbR\n"
"TLtm8KPiGxvDl7I90VUwHwYDVR0jBBgwFoAUA95QNVbRTLtm8KPiGxvDl7I90VUw\n"
"DQYJKoZIhvcNAQEFBQADggEBAMucN6pIExIK+t1EnE9SsPTfrgT1eXkIoyQY/Esr\n"
"hMAtudXH/vTBH1jLuG2cenTnmCmrEbXjcKChzUyImZOMkXDiqw8cvpOp/2PV5Adg\n"
"06O/nVsJ8dWO41P0jmP6P6fbtGbfYmbW0W5BjfIttep3Sp+dWOIrWcBAI+0tKIJF\n"
"PnlUkiaY4IBIqDfv8NZ5YBberOgOzW6sRBc4L0na4UU+Krk2U886UAb3LujEV0ls\n"
"YSEY1QSteDwsOoBrp+uvFRTp2InBuThs4pFsiv9kuXclVzDAGySj4dzp30d8tbQk\n"
"CAUw7C29C79Fv1C5qfPrmAESrciIxpg0X40KPMbp1ZWVbd4=\n"
"-----END CERTIFICATE-----\n";

// ---------------------------------------------------------------- credentials (NVS)

const uint8_t WIFI_SLOTS = 3;
struct CloudCreds { char ssid[WIFI_SLOTS][33], wifiPass[WIFI_SLOTS][65], host[96], user[64], pass[96]; };
CloudCreds creds;
bool credsLoaded = false, cloudProvisioned = false, cloudLocked = false;

// NVS key names: slot 1 keeps the Lab 5/6 names, slots 2-3 add a digit.
void wifiKeys(uint8_t slot, char *ssidKey, char *passKey) {
  if (slot == 0) { strcpy(ssidKey, "wifi_ssid"); strcpy(passKey, "wifi_pass"); }
  else { sprintf(ssidKey, "wifi_ssid%u", slot + 1); sprintf(passKey, "wifi_pass%u", slot + 1); }
}

uint8_t wifiSlotCount() {
  uint8_t n = 0;
  for (uint8_t i = 0; i < WIFI_SLOTS; i++) if (creds.ssid[i][0]) n++;
  return n;
}

void cloudLoadCreds() {
  Preferences p;
  memset(&creds, 0, sizeof(creds));
  if (p.begin(CLOUD_NVS_NS, true)) {   // read-only; fails harmlessly if the namespace is new
    for (uint8_t i = 0; i < WIFI_SLOTS; i++) {
      char ks[12], kp[12];
      wifiKeys(i, ks, kp);
      if (p.isKey(ks)) p.getString(ks, creds.ssid[i], sizeof(creds.ssid[i]));
      if (p.isKey(kp)) p.getString(kp, creds.wifiPass[i], sizeof(creds.wifiPass[i]));
    }
    p.getString("mqtt_host", creds.host, sizeof(creds.host));
    p.getString("mqtt_user", creds.user, sizeof(creds.user));
    p.getString("mqtt_pass", creds.pass, sizeof(creds.pass));
    p.end();
  }
  cloudProvisioned = wifiSlotCount() > 0 && creds.host[0] && creds.user[0];
  credsLoaded = true;
}

void cloudProvReply(const char *field, const char *result) {
  Serial.printf("{\"type\":\"cloud_prov\",\"field\":\"%s\",\"result\":\"%s\"}\n", field, result);
}

// Boot-window command handler (called from guard_security.h). Returns true if it was ours.
// Values are never echoed back.
bool cloudCommand(const String &line, bool presence) {
  if (!credsLoaded) { cloudLoadCreds(); cloudLocked = cloudProvisioned && !presence; }
  int sp = line.indexOf(' ');
  String cmd = sp < 0 ? line : line.substring(0, sp);
  String v = sp < 0 ? String() : line.substring(sp + 1);
  v.trim();

  if (cmd == "CLOUD_FORGET") {
    if (cloudLocked) { cloudProvReply("all", "refused_hold_button2"); return true; }
    Preferences p; p.begin(CLOUD_NVS_NS, false); p.clear(); p.end();
    cloudLoadCreds();
    cloudProvReply("all", "forgotten");
    return true;
  }

  char key[12];
  bool locked;
  if (cmd.startsWith("WIFI_SSID") || cmd.startsWith("WIFI_PASS")) {
    String d = cmd.substring(9);   // "", "2" or "3"
    int slot = d.length() == 0 ? 0 : d.toInt() - 1;
    if (slot < 0 || slot >= WIFI_SLOTS || (d.length() && d != String(slot + 1))) return false;
    char ks[12], kp[12];
    wifiKeys(slot, ks, kp);
    strcpy(key, cmd.startsWith("WIFI_SSID") ? ks : kp);
    locked = false;                // transport only, see the header comment
  } else if (cmd == "MQTT_HOST" || cmd == "MQTT_USER" || cmd == "MQTT_PASS") {
    strcpy(key, cmd == "MQTT_HOST" ? "mqtt_host" : cmd == "MQTT_USER" ? "mqtt_user" : "mqtt_pass");
    locked = cloudLocked;
    if (cmd == "MQTT_HOST") {      // accept "mqtts://host:8883" pasted from the console
      if (v.startsWith("mqtts://")) v = v.substring(8);
      int colon = v.indexOf(':'); if (colon >= 0) v = v.substring(0, colon);
    }
  } else {
    return false;
  }
  if (locked) { cloudProvReply(key, "refused_hold_button2"); return true; }
  Preferences p; p.begin(CLOUD_NVS_NS, false);
  if (v.length()) p.putString(key, v); else p.remove(key);
  p.end();
  cloudLoadCreds();
  cloudProvReply(key, v.length() ? "stored" : "cleared");
  return true;
}

// ---------------------------------------------------------------- session statistics
// Written by loop() on core 1, read by the network task on core 0, guarded by statsMux.
// statsMux is a spinlock with interrupts off: only plain memory work inside it, no driver calls.

const uint8_t CLOUD_MAX_NODES = 4;
const char *const STATE_NAMES[4] = {"NO_DATA", "NORMAL", "WARNING", "CRITICAL"};  // = main.cpp enum
const int VOC_BIN = 25, VOC_BINS = 20;   // voc_index 0..500 (500 lands in the last bin)
const int ADC_BIN = 64, ADC_BINS = 16;   // raw_adc 0..1023
const int HIST_MINUTES = 1440;           // 24 h of 1-minute buckets

struct NodeStats {
  bool seen, seqValid;
  char sensor[8], metric[10], status[14];
  uint32_t rx, missed, boot, seq;
  unsigned long lastMs;
  int value, rssi, snr, period;
};

struct CloudStats {
  NodeStats node[CLOUD_MAX_NODES + 1];
  uint32_t rx, missed, trigWarning, trigCritical, fanStarts;
  uint32_t histVoc[VOC_BINS], histAdc[ADC_BINS];
  unsigned long stateMs[4], stateSince, fanMs, fanSince;
  uint8_t state;
  bool fan;
  char lastMetric[10];
  int16_t minuteMax[HIST_MINUTES];      // ring: max usable reading in that minute, -1 = none
  uint8_t minuteState[HIST_MINUTES];    // worst state seen in that minute
  uint32_t headMin, firstMin;           // uptime minute of the newest bucket / of the first one
  // network side
  uint32_t pubOk, pubFail, queueDropped, connects;
  int wifiRssi;
  bool wifiUp, mqttUp;
};
CloudStats stats;                       // ~5 KB
portMUX_TYPE statsMux = portMUX_INITIALIZER_UNLOCKED;
#define STATS_LOCK()   portENTER_CRITICAL(&statsMux)
#define STATS_UNLOCK() portEXIT_CRITICAL(&statsMux)

int cloudThr[4];   // voc warning/critical, adc warning/critical (for the dashboard)

// Moves the history ring forward to the current minute (call with the lock held).
void histAdvanceLocked(unsigned long now) {
  uint32_t m = now / 60000UL;
  for (int n = 0; stats.headMin < m && n < HIST_MINUTES; n++) {
    stats.headMin++;
    uint32_t i = stats.headMin % HIST_MINUTES;
    stats.minuteMax[i] = -1;
    stats.minuteState[i] = stats.state;
  }
  if (stats.headMin < m) stats.headMin = m;   // gap longer than the ring: already all cleared
}

// One authenticated packet (OK or rate-limited): counts sequence gaps = packets the edge sent
// that never arrived (out of range, collisions, base busy). A new edge boot restarts the count.
void cloudSeq(uint8_t node, uint32_t boot, uint32_t seq) {
  if (node < 1 || node > CLOUD_MAX_NODES) return;
  STATS_LOCK();
  NodeStats &n = stats.node[node];
  if (n.seqValid && boot == n.boot && seq > n.seq + 1) {
    uint32_t gap = seq - n.seq - 1;
    n.missed += gap; stats.missed += gap;
  }
  if (!n.seqValid || boot != n.boot || seq > n.seq) { n.boot = boot; n.seq = seq; n.seqValid = true; }
  STATS_UNLOCK();
}

// One accepted packet. metric/value only if it carried a usable reading (value < 0 = none).
void cloudRx(uint8_t node, int rssi, int snr, int period, const char *sensor, const char *status,
             const char *metric, int value, unsigned long now) {
  if (node < 1 || node > CLOUD_MAX_NODES) return;
  STATS_LOCK();
  NodeStats &n = stats.node[node];
  n.seen = true; n.rx++; stats.rx++;
  n.lastMs = now; n.rssi = rssi; n.snr = snr; n.period = period;
  strlcpy(n.sensor, sensor, sizeof(n.sensor));
  strlcpy(n.status, status, sizeof(n.status));
  if (value >= 0) {
    n.value = value;
    strlcpy(n.metric, metric, sizeof(n.metric));
    strlcpy(stats.lastMetric, metric, sizeof(stats.lastMetric));
    bool voc = strcmp(metric, "voc_index") == 0;
    if (voc) stats.histVoc[constrain(value / VOC_BIN, 0, VOC_BINS - 1)]++;
    else     stats.histAdc[constrain(value / ADC_BIN, 0, ADC_BINS - 1)]++;
    histAdvanceLocked(now);
    uint32_t i = stats.headMin % HIST_MINUTES;
    if (value > stats.minuteMax[i]) stats.minuteMax[i] = value > 32767 ? 32767 : value;
  }
  STATS_UNLOCK();
}

void cloudState(uint8_t prev, uint8_t next, unsigned long now) {
  STATS_LOCK();
  stats.stateMs[prev] += now - stats.stateSince;
  stats.stateSince = now;
  stats.state = next;
  if (next == 3) stats.trigCritical++;                 // every entry into CRITICAL
  if (next == 2 && prev != 3) stats.trigWarning++;     // entry into WARNING, not CRITICAL easing off
  histAdvanceLocked(now);
  uint32_t i = stats.headMin % HIST_MINUTES;
  if (next > stats.minuteState[i]) stats.minuteState[i] = next;
  STATS_UNLOCK();
}

void cloudFan(bool on, unsigned long now) {
  STATS_LOCK();
  if (on && !stats.fan) { stats.fanStarts++; stats.fanSince = now; }
  if (!on && stats.fan) stats.fanMs += now - stats.fanSince;
  stats.fan = on;
  STATS_UNLOCK();
}

// ---------------------------------------------------------------- event queue

QueueHandle_t cloudQ = nullptr;
struct QItem { char line[QLINE]; };

// Mirrors one log line to the broker. Never blocks; when full, the oldest event is dropped.
void cloudPublishLine(const char *line) {
  if (!cloudQ || !cloudProvisioned) return;
  static QItem item;   // loop() only
  strlcpy(item.line, line, QLINE);
  if (xQueueSend(cloudQ, &item, 0) != pdTRUE) {
    static QItem junk;
    xQueueReceive(cloudQ, &junk, 0);
    xQueueSend(cloudQ, &item, 0);
    STATS_LOCK(); stats.queueDropped++; STATS_UNLOCK();
  }
}

// ---------------------------------------------------------------- status lines back to loop()
// The network task never prints (two cores writing Serial would interleave lines); it leaves
// one status line here and loop() prints + publishes it.
char cloudStatusLine[200];
volatile bool cloudStatusDirty = false;

void cloudSetStatus(const char *fmt, ...) {
  char buf[200];
  va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
  STATS_LOCK();
  strlcpy(cloudStatusLine, buf, sizeof(cloudStatusLine));
  cloudStatusDirty = true;
  STATS_UNLOCK();
}

// ---------------------------------------------------------------- network task (core 0)

WiFiClientSecure tls;
PubSubClient mqtt(tls);
char clientId[32];

// Small bounded appender for the JSON documents.
struct JBuf {
  char *b; size_t cap, len;
  void add(const char *fmt, ...) {
    if (len >= cap) return;
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b + len, cap - len, fmt, ap);
    va_end(ap);
    if (n > 0) len = min(cap - 1, len + (size_t)n);
  }
};

static CloudStats snap;     // network-task copy, so the lock is held for one memcpy only
static char sumBuf[2048];
static char histBuf[HIST_MINUTES * 7 + 512];

void takeSnapshot(unsigned long now) {
  STATS_LOCK();
  histAdvanceLocked(now);
  memcpy(&snap, &stats, sizeof(stats));
  STATS_UNLOCK();
}

long epochNow() { time_t t = time(nullptr); return t > 1700000000 ? (long)t : 0; }

bool mqttPublish(const char *topic, const char *payload, size_t len, bool retained) {
  bool ok = mqtt.beginPublish(topic, len, retained) && mqtt.write((const uint8_t *)payload, len) == len &&
            mqtt.endPublish();
  STATS_LOCK(); if (ok) stats.pubOk++; else stats.pubFail++; STATS_UNLOCK();
  return ok;
}

// The session summary as one JSON object (shared by the MQTT publish and the USB snapshot).
size_t buildSummary(char *buf, size_t cap, const CloudStats &snap, unsigned long now) {
  JBuf j{buf, cap, 0};
  long ep = epochNow();
  unsigned long stateMs[4];
  for (int i = 0; i < 4; i++) stateMs[i] = snap.stateMs[i];
  stateMs[snap.state] += now - snap.stateSince;
  unsigned long fanMs = snap.fanMs + (snap.fan ? now - snap.fanSince : 0);
  uint32_t rejects = cntAuthFail + cntReplay + cntRate + cntMalformed;

  j.add("{\"type\":\"summary\",\"fw\":\"%s\",\"uptime_s\":%lu,\"epoch\":%ld,\"state\":\"%s\",\"fan\":%s,",
        FW_GIT, now / 1000, ep, STATE_NAMES[snap.state], snap.fan ? "true" : "false");
  j.add("\"metric\":\"%s\",\"thresholds\":{\"voc_index\":[%d,%d],\"raw_adc\":[%d,%d]},",
        snap.lastMetric[0] ? snap.lastMetric : "none", cloudThr[0], cloudThr[1], cloudThr[2], cloudThr[3]);
  j.add("\"rx\":%lu,\"missed\":%lu,\"rejects\":{\"total\":%lu,\"auth_fail\":%lu,\"replay\":%lu,\"rate_limited\":%lu,\"malformed\":%lu},",
        (unsigned long)snap.rx, (unsigned long)snap.missed, (unsigned long)rejects, (unsigned long)cntAuthFail,
        (unsigned long)cntReplay, (unsigned long)cntRate, (unsigned long)cntMalformed);
  j.add("\"triggers\":{\"warning\":%lu,\"critical\":%lu,\"fan_starts\":%lu},\"fan_on_s\":%lu,",
        (unsigned long)snap.trigWarning, (unsigned long)snap.trigCritical, (unsigned long)snap.fanStarts, fanMs / 1000);
  j.add("\"time_in_state_s\":{\"NO_DATA\":%lu,\"NORMAL\":%lu,\"WARNING\":%lu,\"CRITICAL\":%lu},",
        stateMs[0] / 1000, stateMs[1] / 1000, stateMs[2] / 1000, stateMs[3] / 1000);
  j.add("\"nodes\":[");
  bool first = true;
  for (int i = 1; i <= CLOUD_MAX_NODES; i++) {
    const NodeStats &n = snap.node[i];
    if (!n.seen) continue;
    j.add("%s{\"node\":%d,\"sensor\":\"%s\",\"status\":\"%s\",\"rx\":%lu,\"missed\":%lu,\"last_seen_s\":%lu,"
          "\"metric\":\"%s\",\"value\":%d,\"rssi\":%d,\"snr\":%d,\"period_s\":%d,\"seq\":%lu}",
          first ? "" : ",", i, n.sensor, n.status, (unsigned long)n.rx, (unsigned long)n.missed,
          (now - n.lastMs) / 1000, n.metric[0] ? n.metric : "none", n.metric[0] ? n.value : -1,
          n.rssi, n.snr, n.period, (unsigned long)n.seq);
    first = false;
  }
  j.add("],\"hist\":{\"voc_index\":{\"bin\":%d,\"counts\":[", VOC_BIN);
  for (int i = 0; i < VOC_BINS; i++) j.add(i ? ",%lu" : "%lu", (unsigned long)snap.histVoc[i]);
  j.add("]},\"raw_adc\":{\"bin\":%d,\"counts\":[", ADC_BIN);
  for (int i = 0; i < ADC_BINS; i++) j.add(i ? ",%lu" : "%lu", (unsigned long)snap.histAdc[i]);
  j.add("]}},\"cloud\":{\"wifi_rssi\":%d,\"pub_ok\":%lu,\"pub_fail\":%lu,\"queue_dropped\":%lu,\"mqtt_connects\":%lu}}",
        snap.wifiRssi, (unsigned long)snap.pubOk, (unsigned long)snap.pubFail,
        (unsigned long)snap.queueDropped, (unsigned long)snap.connects);
  return j.len;
}

void publishSummary(unsigned long now) {
  takeSnapshot(now);
  size_t len = buildSummary(sumBuf, sizeof(sumBuf), snap, now);
  mqttPublish(TOPIC_SUMMARY, sumBuf, len, true);
}

void publishHistory(unsigned long now) {
  takeSnapshot(now);
  uint32_t count = min<uint32_t>(snap.headMin - snap.firstMin + 1, HIST_MINUTES);
  uint32_t start = snap.headMin + 1 - count;
  JBuf j{histBuf, sizeof(histBuf), 0};
  j.add("{\"type\":\"history\",\"bucket_s\":60,\"uptime_s\":%lu,\"epoch\":%ld,\"metric\":\"%s\",\"max\":[",
        now / 1000, epochNow(), snap.lastMetric[0] ? snap.lastMetric : "none");
  for (uint32_t k = 0; k < count; k++) {
    int v = snap.minuteMax[(start + k) % HIST_MINUTES];
    if (v < 0) j.add(k ? ",null" : "null"); else j.add(k ? ",%d" : "%d", v);
  }
  j.add("],\"state\":\"");
  for (uint32_t k = 0; k < count; k++) j.add("%u", snap.minuteState[(start + k) % HIST_MINUTES]);
  j.add("\"}");
  mqttPublish(TOPIC_HISTORY, histBuf, j.len, true);
}

const char *mqttStateName(int s) {
  switch (s) {
    case MQTT_CONNECTION_TIMEOUT: return "timeout"; case MQTT_CONNECTION_LOST: return "lost";
    case MQTT_CONNECT_FAILED: return "tcp_tls_failed"; case MQTT_DISCONNECTED: return "disconnected";
    case MQTT_CONNECT_BAD_CREDENTIALS: return "bad_credentials"; case MQTT_CONNECT_UNAUTHORIZED: return "unauthorized";
    case MQTT_CONNECT_UNAVAILABLE: return "unavailable"; default: return "other";
  }
}

// Picks the Wi-Fi slot to join: the strongest stored network that a scan can see, or the next
// slot in turn if none is visible (hidden SSID, scan failed). Runs in the network task only.
int pickWifiSlot(int lastSlot) {
  if (wifiSlotCount() == 1) for (int i = 0; i < WIFI_SLOTS; i++) if (creds.ssid[i][0]) return i;
  int best = -1, bestRssi = -1000;
  int n = WiFi.scanNetworks();   // blocking, ~2 s, fine on core 0
  for (int k = 0; k < n; k++)
    for (int i = 0; i < WIFI_SLOTS; i++)
      if (creds.ssid[i][0] && WiFi.SSID(k) == creds.ssid[i] && WiFi.RSSI(k) > bestRssi) { best = i; bestRssi = WiFi.RSSI(k); }
  WiFi.scanDelete();
  if (best >= 0) return best;
  for (int step = 1; step <= WIFI_SLOTS; step++) {
    int i = (lastSlot + step) % WIFI_SLOTS;
    if (creds.ssid[i][0]) return i;
  }
  return 0;
}

void cloudTask(void *) {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);                 // USB powered: lower latency beats the power saving
  tls.setCACert(BROKER_CA_PEM);
  mqtt.setServer(creds.host, MQTT_TLS_PORT);
  mqtt.setKeepAlive(MQTT_KEEPALIVE_S);
  mqtt.setSocketTimeout(5);
  mqtt.setBufferSize(QLINE + 64);
  unsigned long lastBegin = 0, lastTry = 0, backoff = 1000, lastSum = 0, lastHist = 0;
  bool begun = false, wasUp = false, wasMqtt = false, ntp = false, fresh = false;
  int slot = -1;
  static QItem item;

  for (;;) {
    unsigned long now = millis();
    bool up = WiFi.status() == WL_CONNECTED;
    if (up != wasUp) {
      wasUp = up;
      STATS_LOCK(); stats.wifiUp = up; STATS_UNLOCK();
      if (up) cloudSetStatus("{\"type\":\"cloud\",\"event\":\"wifi_up\",\"slot\":%d,\"rssi\":%d}", slot + 1, (int)WiFi.RSSI());
      else    cloudSetStatus("{\"type\":\"cloud\",\"event\":\"wifi_down\"}");
      if (up && !ntp) { configTime(0, 0, "pool.ntp.org", "time.google.com"); ntp = true; }
    }
    if (!up) {
      if (!begun || now - lastBegin >= WIFI_RETRY_MS) {
        if (begun) cloudSetStatus("{\"type\":\"cloud\",\"event\":\"wifi_retry\",\"slot\":%d,\"wl_status\":%d}", slot + 1, (int)WiFi.status());
        begun = true;
        WiFi.disconnect();
        slot = pickWifiSlot(slot < 0 ? WIFI_SLOTS - 1 : slot);
        lastBegin = millis();   // after the scan
        WiFi.begin(creds.ssid[slot], creds.wifiPass[slot]);
      }
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }

    if (!mqtt.connected()) {
      if (wasMqtt) {
        wasMqtt = false;
        STATS_LOCK(); stats.mqttUp = false; STATS_UNLOCK();
        cloudSetStatus("{\"type\":\"cloud\",\"event\":\"mqtt_down\",\"reason\":\"%s\"}", mqttStateName(mqtt.state()));
      }
      if (now - lastTry >= backoff) {
        lastTry = now;
        if (mqtt.connect(clientId, creds.user, creds.pass, TOPIC_STATUS, 1, true, "offline") &&
            mqtt.publish(TOPIC_STATUS, "online", true)) {
          wasMqtt = true; fresh = true; backoff = 1000;
          STATS_LOCK(); stats.mqttUp = true; stats.connects++; STATS_UNLOCK();
          cloudSetStatus("{\"type\":\"cloud\",\"event\":\"mqtt_up\",\"broker_port\":%u,\"tls\":\"verified\"}", MQTT_TLS_PORT);
        } else {
          char err[64] = "";
          int code = tls.lastError(err, sizeof(err));
          cloudSetStatus("{\"type\":\"cloud\",\"event\":\"mqtt_fail\",\"state\":\"%s\",\"tls_err\":%d,\"retry_ms\":%lu}",
                         mqttStateName(mqtt.state()), code, backoff);
          backoff = min(backoff * 2, BACKOFF_MAX_MS) + now % 500;   // jitter
        }
      }
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    mqtt.loop();
    for (int n = 0; n < 8 && xQueueReceive(cloudQ, &item, 0) == pdTRUE; n++)
      mqttPublish(TOPIC_EVENT, item.line, strlen(item.line), false);
    int rssi = WiFi.RSSI();   // never call into the Wi-Fi driver inside the spinlock (it blocks)
    STATS_LOCK(); stats.wifiRssi = rssi; STATS_UNLOCK();
    if (fresh || now - lastSum >= SUMMARY_MS) { lastSum = now; publishSummary(now); }
    if (fresh || now - lastHist >= HISTORY_MS) { lastHist = now; publishHistory(now); }
    fresh = false;
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// ---------------------------------------------------------------- called from main.cpp

void cloudBegin(int vocW, int vocC, int adcW, int adcC, unsigned long now) {
  cloudThr[0] = vocW; cloudThr[1] = vocC; cloudThr[2] = adcW; cloudThr[3] = adcC;
  memset(&stats, 0, sizeof(stats));
  stats.stateSince = now;
  stats.headMin = stats.firstMin = now / 60000UL;
  for (int i = 0; i < HIST_MINUTES; i++) stats.minuteMax[i] = -1;
  cloudLoadCreds();
  snprintf(clientId, sizeof(clientId), "guard-%s-%08lX", CLOUD_TEAM, (unsigned long)(ESP.getEfuseMac() & 0xFFFFFFFF));
  // Serial only (not published): which networks/broker this board will use. Never the passwords.
  Serial.printf("{\"type\":\"cloud\",\"event\":\"config\",\"provisioned\":%s,\"wifi\":[\"%s\",\"%s\",\"%s\"],\"host\":\"%s\",\"client_id\":\"%s\"}\n",
                cloudProvisioned ? "true" : "false", creds.ssid[0], creds.ssid[1], creds.ssid[2], creds.host, clientId);
  if (!cloudProvisioned) return;   // runs LoRa-only, exactly as before
  cloudQ = xQueueCreate(QUEUE_LEN, sizeof(QItem));
  xTaskCreatePinnedToCore(cloudTask, "cloud", 12288, nullptr, 1, nullptr, 0);
}

// Every loop(): prints the network task's status changes and keeps the history ring moving.
void cloudPoll(unsigned long now, void (*emit)(const char *)) {
  static unsigned long lastTick = 0;
  if (now - lastTick >= 1000) { lastTick = now; STATS_LOCK(); histAdvanceLocked(now); STATS_UNLOCK(); }
  if (!cloudStatusDirty) return;
  char line[200];
  STATS_LOCK();
  strlcpy(line, cloudStatusLine, sizeof(line));
  cloudStatusDirty = false;
  STATS_UNLOCK();
  emit(line);
}

// Every SERIAL_SUMMARY_MS: the same summary the dashboard shows, printed on USB only, so the PC
// logger keeps a timestamped snapshot (the last one of a run = the dashboard at the end).
void cloudSerialSummary(unsigned long now, void (*print)(const char *)) {
  static unsigned long last = 0;
  static CloudStats loopSnap;   // loop()'s own copy; the network task has `snap`
  static char buf[2048];
  if (now - last < SERIAL_SUMMARY_MS) return;
  last = now;
  STATS_LOCK();
  histAdvanceLocked(now);
  memcpy(&loopSnap, &stats, sizeof(stats));
  STATS_UNLOCK();
  buildSummary(buf, sizeof(buf), loopSnap, now);
  print(buf);   // printSigned(): USB + signature line
}

bool cloudWifiUp() { return stats.wifiUp; }
bool cloudMqttUp() { return stats.mqttUp; }
