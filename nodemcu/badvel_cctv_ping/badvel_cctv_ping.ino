/*
 * Badvel Town Police CCTV — NodeMCU v3 (ESP8266) Ping Monitor -> GitHub Pages
 * ---------------------------------------------------------------------------
 * What it does:
 *   1. Connects to Control Room Wi-Fi (with access to 192.168.1.x LAN + internet).
 *   2. Pings every camera IP listed below every PING_INTERVAL_MS (60s default).
 *   3. Uses 2-strike debounce before marking a camera offline (prevents false alarms).
 *   4. Pushes public-safe status.json directly to GitHub REST Contents API ONLY when:
 *        - any camera changes state (online <-> offline), OR
 *        - HEARTBEAT_INTERVAL_MS (15 min) passes.
 *   5. Internal LAN IPs STAY inside this NodeMCU — they are NEVER pushed to GitHub!
 *
 * Required Arduino Libraries:
 *   - ESP8266 Board Package (v3.x) -> Board: "NodeMCU 1.0 (ESP-12E Module)"
 *   - ESP8266Ping (by dancol90) — install via Library Manager
 *   - (Built-in: ESP8266WiFi, ESP8266HTTPClient, WiFiClientSecure, time, base64)
 *
 * Setup:
 *   Copy secrets.h.example -> secrets.h and fill in Wi-Fi + Fine-Grained GitHub PAT.
 */

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <ESP8266Ping.h>
#include <time.h>
#include <base64.h>
#include "secrets.h"

// ── Timings ─────────────────────────────────────────────────────────────────
const unsigned long PING_INTERVAL_MS      = 60UL * 1000UL;       // Ping every 60 sec
const unsigned long HEARTBEAT_INTERVAL_MS = 15UL * 60UL * 1000UL;// Force push every 15 min
const uint8_t       FAIL_THRESHOLD        = 2;                   // Consecutive fails => offline
const uint8_t       PING_COUNT            = 2;                   // ICMP echoes per camera

// ── Camera List (GPS + labels only; private LAN IPs live in gitignored secrets.h) ─
struct Camera {
  const char* id;
  const char* zone;
  const char* landmark;
  double      lat;
  double      lng;
  bool        online;
  bool        known;
  uint8_t     failStreak;
  int         latencyMs;
  char        lastSeen[20];
};

Camera cameras[] = {
  {"BVL-CAM-01", "Mydukuru Road", "Near TTD",         14.7396402, 79.0596630, false, false, 0, -1, ""},
  {"BVL-CAM-02", "Mydukuru Road", "Near TTD",         14.7396402, 79.0596631, false, false, 0, -1, ""},
  {"BVL-CAM-03", "Mydukuru Road", "PLN Complex in",   14.7388591, 79.0551214, false, false, 0, -1, ""},
  {"BVL-CAM-04", "Mydukuru Road", "PLN Complex out",  14.7388591, 79.0551214, false, false, 0, -1, ""},
  {"BVL-CAM-05", "Mydukuru Road", "Market Out",       14.7385543, 79.0540743, false, false, 0, -1, ""},
  {"BVL-CAM-06", "Mydukuru Road", "Market in",        14.7385543, 79.0540743, false, false, 0, -1, ""},
  {"BVL-CAM-07", "Mydukuru Road", "SBVR",             14.7378088, 79.0516121, false, false, 0, -1, ""},
  {"BVL-CAM-08", "Mydukuru Road", "SBVR",             14.7378088, 79.0516121, false, false, 0, -1, ""},
  {"BVL-CAM-09", "Mydukuru Road", "Guntapalli",       14.7349473, 79.0476960, false, false, 0, -1, ""},
  {"BVL-CAM-10", "Mydukuru Road", "Guntapalli",       14.7349473, 79.0476960, false, false, 0, -1, ""},
  {"BVL-CAM-11", "Mydukuru Road", "Guntapalli",       14.7349473, 79.0476960, false, false, 0, -1, ""},
  {"BVL-CAM-12", "Mydukuru Road", "Kummari Kottali",  14.7337671, 79.0461990, false, false, 0, -1, ""},
  {"BVL-CAM-13", "Mydukuru Road", "Kummari Kottali",  14.7337671, 79.0461990, false, false, 0, -1, ""},
};
const size_t NUM_CAMERAS = sizeof(cameras) / sizeof(cameras[0]);
static_assert(sizeof(CAMERA_IPS) / sizeof(CAMERA_IPS[0]) == sizeof(cameras) / sizeof(cameras[0]),
              "CAMERA_IPS count in secrets.h must match cameras[] count!");

unsigned long lastPingMs      = 0;
unsigned long lastHeartbeatMs = 0;
bool          firstPushDone   = false;

void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  Serial.printf("\n[WiFi] Connecting to %s", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(400);
    Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n[WiFi] Connected! IP: %s | RSSI: %d dBm\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
  } else {
    Serial.println("\n[WiFi] Connect failed — will retry.");
  }
}

void syncTimeIST() {
  // IST = UTC + 5:30 = 19800 seconds
  configTime(19800, 0, "pool.ntp.org", "time.google.com");
  time_t now = time(nullptr);
  int tries = 0;
  while (now < 1700000000 && tries < 20) {
    delay(250);
    now = time(nullptr);
    tries++;
  }
}

void getTimestampIST(char* buf, size_t len) {
  time_t now = time(nullptr);
  if (now < 1700000000) {
    snprintf(buf, len, "unsynced");
    return;
  }
  struct tm* t = localtime(&now);
  snprintf(buf, len, "%04d-%02d-%02d %02d:%02d",
           t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
           t->tm_hour, t->tm_min);
}

// Fetch current blob SHA of status.json (required by GitHub PUT API)
String fetchFileSha() {
  std::unique_ptr<BearSSL::WiFiClientSecure> client(new BearSSL::WiFiClientSecure);
  client->setInsecure(); // Keeps RAM low on ESP8266; token is still TLS-encrypted in transit.
  HTTPClient http;
  String url = String("https://api.github.com/repos/") + GITHUB_OWNER + "/" + GITHUB_REPO +
               "/contents/" + STATUS_PATH + "?ref=" + GITHUB_BRANCH;
  if (!http.begin(*client, url)) return "";
  http.addHeader("Authorization", String("Bearer ") + GITHUB_TOKEN);
  http.addHeader("User-Agent", "BadvelCCTV-NodeMCU-v3");
  http.addHeader("Accept", "application/vnd.github+json");
  int code = http.GET();
  String sha = "";
  if (code == 200) {
    String body = http.getString();
    int idx = body.indexOf("\"sha\":\"");
    if (idx >= 0) {
      idx += 7;
      int end = body.indexOf("\"", idx);
      if (end > idx) sha = body.substring(idx, end);
    }
  } else {
    Serial.printf("[GitHub] GET sha returned %d\n", code);
  }
  http.end();
  return sha;
}

String buildStatusJson() {
  char nowBuf[20];
  getTimestampIST(nowBuf, sizeof(nowBuf));

  int onlineCnt = 0, offlineCnt = 0, pendingCnt = 0, noIpCnt = 0, ipCnt = 0;
  for (size_t i = 0; i < NUM_CAMERAS; i++) {
    bool hasIp = strlen(CAMERA_IPS[i]) > 0;
    if (!hasIp) { noIpCnt++; continue; }
    ipCnt++;
    if (!cameras[i].known) pendingCnt++;
    else if (cameras[i].online) onlineCnt++;
    else offlineCnt++;
  }

  String j;
  j.reserve(2400);
  j += "{\"project\":\"Badvel Town Police CCTV Live Map\",";
  j += "\"unit\":\"Badvel Police Department\",";
  j += "\"updated_ist\":\""; j += nowBuf; j += " IST\",";
  j += "\"device\":{\"id\":\"nodemcu-ctrl-room-01\",\"online\":true,";
  j += "\"rssi\":"; j += WiFi.RSSI();
  j += ",\"ip_count\":"; j += ipCnt;
  j += ",\"heartbeat_min\":"; j += (HEARTBEAT_INTERVAL_MS / 60000UL); j += "},";
  j += "\"summary\":{\"total\":"; j += NUM_CAMERAS;
  j += ",\"online\":"; j += onlineCnt;
  j += ",\"offline\":"; j += offlineCnt;
  j += ",\"pending\":"; j += pendingCnt;
  j += ",\"no_ip\":"; j += noIpCnt; j += "},";
  j += "\"cameras\":[";

  for (size_t i = 0; i < NUM_CAMERAS; i++) {
    if (i > 0) j += ",";
    Camera& c = cameras[i];
    bool hasIp = strlen(CAMERA_IPS[i]) > 0;
    const char* st = !hasIp ? "no_ip" : (!c.known ? "pending" : (c.online ? "online" : "offline"));

    j += "{\"id\":\""; j += c.id;
    j += "\",\"zone\":\""; j += c.zone;
    j += "\",\"landmark\":\""; j += c.landmark;
    j += "\",\"lat\":"; j += String(c.lat, 7);
    j += ",\"lng\":"; j += String(c.lng, 7);
    j += ",\"has_ip\":"; j += (hasIp ? "true" : "false");
    j += ",\"status\":\""; j += st;
    j += "\",\"latency_ms\":";
    if (hasIp && c.online && c.latencyMs >= 0) j += c.latencyMs;
    else j += "null";
    j += ",\"last_seen\":";
    if (strlen(c.lastSeen) > 0) { j += "\""; j += c.lastSeen; j += "\""; }
    else j += "null";
    j += "}";
  }
  j += "]}";
  return j;
}

bool pushStatusToGitHub(const char* reason) {
  if (WiFi.status() != WL_CONNECTED) return false;
  Serial.printf("[GitHub] Pushing status.json (%s)...\n", reason);
  String sha = fetchFileSha();
  String json = buildStatusJson();

  // Base64 encode (strip newlines inserted by ESP8266 base64 helper)
  String b64 = base64::encode(json);
  b64.replace("\n", "");
  b64.replace("\r", "");

  String payload;
  payload.reserve(b64.length() + 240);
  payload += "{\"message\":\"chore: update CCTV status (";
  payload += reason;
  payload += ")\",\"branch\":\"";
  payload += GITHUB_BRANCH;
  payload += "\",\"content\":\"";
  payload += b64;
  payload += "\"";
  if (sha.length() > 0) {
    payload += ",\"sha\":\"";
    payload += sha;
    payload += "\"";
  }
  payload += "}";

  std::unique_ptr<BearSSL::WiFiClientSecure> client(new BearSSL::WiFiClientSecure);
  client->setInsecure();
  HTTPClient http;
  String url = String("https://api.github.com/repos/") + GITHUB_OWNER + "/" + GITHUB_REPO +
               "/contents/" + STATUS_PATH;
  if (!http.begin(*client, url)) return false;
  http.addHeader("Authorization", String("Bearer ") + GITHUB_TOKEN);
  http.addHeader("User-Agent", "BadvelCCTV-NodeMCU-v3");
  http.addHeader("Accept", "application/vnd.github+json");
  http.addHeader("Content-Type", "application/json");

  int code = http.PUT(payload);
  Serial.printf("[GitHub] PUT response: %d\n", code);
  if (code != 200 && code != 201) {
    Serial.println(http.getString());
  }
  http.end();
  return (code == 200 || code == 201);
}

bool runPingSweep() {
  bool stateChanged = false;
  char nowBuf[20];
  getTimestampIST(nowBuf, sizeof(nowBuf));

  for (size_t i = 0; i < NUM_CAMERAS; i++) {
    Camera& c = cameras[i];
    if (strlen(CAMERA_IPS[i]) == 0) continue;

    IPAddress target;
    if (!target.fromString(CAMERA_IPS[i])) continue;

    bool ok = Ping.ping(target, PING_COUNT);
    int avgMs = ok ? Ping.averageTime() : -1;

    if (ok) {
      bool wasOnline = c.online;
      bool wasKnown  = c.known;
      c.online = true;
      c.known  = true;
      c.failStreak = 0;
      c.latencyMs = avgMs;
      strncpy(c.lastSeen, nowBuf, sizeof(c.lastSeen) - 1);
      c.lastSeen[sizeof(c.lastSeen) - 1] = '\0';
      if (!wasKnown || !wasOnline) stateChanged = true;
      Serial.printf("  [OK]  %s -> %d ms\n", c.id, avgMs);
    } else {
      c.failStreak++;
      c.latencyMs = -1;
      if (!c.known && c.failStreak >= 1) {
        c.known = true;
        c.online = false;
        stateChanged = true;
      } else if (c.online && c.failStreak >= FAIL_THRESHOLD) {
        c.online = false;
        stateChanged = true;
      }
      Serial.printf("  [ERR] %s (streak %u)\n", c.id, c.failStreak);
    }
    yield(); // Keep ESP8266 watchdog happy
  }
  return stateChanged;
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== Badvel Police CCTV NodeMCU v3 Monitor ===");
  connectWiFi();
  syncTimeIST();
}

void loop() {
  connectWiFi();
  unsigned long now = millis();

  if (now - lastPingMs >= PING_INTERVAL_MS || !firstPushDone) {
    lastPingMs = now;
    Serial.printf("\n[Ping] Sweep started (free heap: %u bytes)\n", ESP.getFreeHeap());
    bool changed = runPingSweep();

    if (!firstPushDone || changed || (now - lastHeartbeatMs >= HEARTBEAT_INTERVAL_MS)) {
      const char* reason = !firstPushDone ? "initial" : (changed ? "status-change" : "heartbeat");
      if (pushStatusToGitHub(reason)) {
        firstPushDone = true;
        lastHeartbeatMs = now;
      }
    } else {
      Serial.println("[GitHub] No change — skipping commit.");
    }
  }
  delay(250);
}
