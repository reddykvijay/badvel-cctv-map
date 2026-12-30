/*
 * Badvel Town Police CCTV — NodeMCU v3 (ESP8266) Ping Monitor + Wi-Fi Portal
 * ---------------------------------------------------------------------------
 * Features:
 *   1. Wi-Fi Reconnection Captive Portal (WiFiManager):
 *        - Connects to saved Wi-Fi automatically on boot.
 *        - If connection fails (or Wi-Fi drops for 5+ min), opens hotspot:
 *            SSID: "Badvel-CCTV-Setup"  (password in secrets.h, default "badvelcctv")
 *            URL : http://192.168.4.1
 *        - Portal auto-times-out after 180s and reboots to retry saved Wi-Fi
 *          (safe after power cuts when the router boots slower than NodeMCU).
 *        - Hold the built-in NodeMCU "FLASH" button (GPIO0 / D3) for 3 seconds
 *          at any time to force-open the Wi-Fi setup portal!
 *   2. Saves GitHub token / repo / Apps Script settings in LittleFS (/config.cfg)
 *      — update from your phone without reflashing!
 *   3. Local LAN Status Dashboard at http://<nodemcu-ip>/
 *      (Shows live ping results, RSSI, heap, "Ping Now", and "Wi-Fi Setup" buttons.)
 *   4. Pings camera IPs (from gitignored secrets.h) every 60s with 2-strike
 *      debounce and pushes public-safe status.json to GitHub Pages ONLY on
 *      status change or every 15-min heartbeat. Internal IPs NEVER leave the LAN.
 *
 * Required Arduino Libraries (Library Manager):
 *   1. ESP8266Ping  (by dancol90)
 *   2. WiFiManager  (by tzapu)
 *   Board Package: "esp8266 by ESP8266 Community" v3.x
 *   Board Selection: "NodeMCU 1.0 (ESP-12E Module)"
 *   Flash Size: "4MB (FS:2MB OTA:~1019KB)" (needed for LittleFS)
 */

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <ESP8266WebServer.h>
#include <ESP8266Ping.h>
#include <WiFiManager.h>
#include <LittleFS.h>
#include <time.h>
#include <base64.h>
#include "secrets.h"

// ── Hardware Pins ───────────────────────────────────────────────────────────
const uint8_t PORTAL_BUTTON_PIN = 0;   // Built-in NodeMCU "FLASH" button (GPIO0 / D3, active LOW)
const uint8_t STATUS_LED_PIN    = 2;   // Built-in ESP-12E blue LED (active LOW)

// ── Timings ─────────────────────────────────────────────────────────────────
const unsigned long PING_INTERVAL_MS        = 60UL * 1000UL;        // Ping every 60s
const unsigned long HEARTBEAT_INTERVAL_MS   = 15UL * 60UL * 1000UL; // Force GitHub push every 15m
const unsigned long WIFI_RETRY_INTERVAL_MS  = 30UL * 1000UL;        // Silent Wi-Fi reconnect interval
const unsigned long WIFI_OUTAGE_PORTAL_MS   = 5UL * 60UL * 1000UL;  // Open portal if offline 5+ min
const unsigned long PORTAL_TIMEOUT_SEC      = 180;                  // Auto-reboot after 3 min idle
const unsigned long BUTTON_HOLD_PORTAL_MS   = 3000;                 // Hold FLASH 3s -> portal
const uint8_t       FAIL_THRESHOLD          = 2;                    // Consecutive fails -> offline
const uint8_t       PING_COUNT              = 2;                    // ICMP echoes per camera

// ── Runtime Config (persisted in LittleFS /config.cfg) ──────────────────────
struct AppConfig {
  char ghToken[160];
  char ghOwner[48];
  char ghRepo[64];
  char ghBranch[32];
  char scriptUrl[200];
  char nodeSecret[64];
};
AppConfig cfg;

const char* CONFIG_FILE = "/config.cfg";
const char* PORTAL_FLAG = "/open_portal";

bool shouldSaveConfig = false;
void saveConfigCallback() { shouldSaveConfig = true; }

ESP8266WebServer server(80);
bool localServerStarted = false;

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

unsigned long lastPingMs        = 0;
unsigned long lastHeartbeatMs   = 0;
unsigned long lastWifiRetryMs   = 0;
unsigned long wifiLostSinceMs   = 0;
unsigned long btnPressStartMs   = 0;
int           lastGithubCode    = 0;
bool          firstPushDone     = false;

// ── Simple Key=Value LittleFS Config (Zero ArduinoJson dependency) ──────────
void loadConfig() {
  strlcpy(cfg.ghToken,    DEFAULT_GITHUB_TOKEN,    sizeof(cfg.ghToken));
  strlcpy(cfg.ghOwner,    DEFAULT_GITHUB_OWNER,    sizeof(cfg.ghOwner));
  strlcpy(cfg.ghRepo,     DEFAULT_GITHUB_REPO,     sizeof(cfg.ghRepo));
  strlcpy(cfg.ghBranch,   DEFAULT_GITHUB_BRANCH,   sizeof(cfg.ghBranch));
  strlcpy(cfg.scriptUrl,  DEFAULT_APPS_SCRIPT_URL, sizeof(cfg.scriptUrl));
  strlcpy(cfg.nodeSecret, DEFAULT_NODE_SECRET,     sizeof(cfg.nodeSecret));

  if (!LittleFS.exists(CONFIG_FILE)) return;
  File f = LittleFS.open(CONFIG_FILE, "r");
  if (!f) return;

  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    int eq = line.indexOf('=');
    if (eq <= 0) continue;
    String k = line.substring(0, eq);
    String v = line.substring(eq + 1);
    if (k == "ghToken" && v.length() > 0)       strlcpy(cfg.ghToken, v.c_str(), sizeof(cfg.ghToken));
    else if (k == "ghOwner" && v.length() > 0)  strlcpy(cfg.ghOwner, v.c_str(), sizeof(cfg.ghOwner));
    else if (k == "ghRepo" && v.length() > 0)   strlcpy(cfg.ghRepo, v.c_str(), sizeof(cfg.ghRepo));
    else if (k == "ghBranch" && v.length() > 0) strlcpy(cfg.ghBranch, v.c_str(), sizeof(cfg.ghBranch));
    else if (k == "scriptUrl")                  strlcpy(cfg.scriptUrl, v.c_str(), sizeof(cfg.scriptUrl));
    else if (k == "nodeSecret")                 strlcpy(cfg.nodeSecret, v.c_str(), sizeof(cfg.nodeSecret));
  }
  f.close();
  Serial.printf("[FS] Loaded config for %s/%s (%s)\n", cfg.ghOwner, cfg.ghRepo, cfg.ghBranch);
}

void saveConfig() {
  File f = LittleFS.open(CONFIG_FILE, "w");
  if (!f) {
    Serial.println("[FS] Failed to write config file.");
    return;
  }
  f.printf("ghToken=%s\n", cfg.ghToken);
  f.printf("ghOwner=%s\n", cfg.ghOwner);
  f.printf("ghRepo=%s\n", cfg.ghRepo);
  f.printf("ghBranch=%s\n", cfg.ghBranch);
  f.printf("scriptUrl=%s\n", cfg.scriptUrl);
  f.printf("nodeSecret=%s\n", cfg.nodeSecret);
  f.close();
  Serial.println("[FS] Saved config to LittleFS.");
}

void requestPortalReboot() {
  File f = LittleFS.open(PORTAL_FLAG, "w");
  if (f) { f.print("1"); f.close(); }
  delay(200);
  ESP.restart();
}

void launchWiFiPortal(bool forcePortal) {
  digitalWrite(STATUS_LED_PIN, LOW); // Solid ON = setup portal mode
  if (localServerStarted) {
    server.stop();
    localServerStarted = false;
  }

  WiFiManager wm;
  wm.setTitle("Badvel Police CCTV Setup");
  wm.setConfigPortalTimeout(PORTAL_TIMEOUT_SEC);
  wm.setConnectTimeout(25);
  wm.setBreakAfterConfig(true);
  wm.setSaveConfigCallback(saveConfigCallback);
  wm.setClass("invert"); // Dark theme in WiFiManager v2.x

  // Custom parameters editable from phone browser
  WiFiManagerParameter p_header("<hr><h3>GitHub &amp; Sheet Sync Settings</h3>");
  WiFiManagerParameter p_token("ghtoken", "GitHub Token (leave blank to keep saved)", "", sizeof(cfg.ghToken) - 1, "type=\"password\" placeholder=\"github_pat_...\"");
  WiFiManagerParameter p_owner("ghowner", "GitHub Owner", cfg.ghOwner, sizeof(cfg.ghOwner) - 1);
  WiFiManagerParameter p_repo("ghrepo", "GitHub Repo", cfg.ghRepo, sizeof(cfg.ghRepo) - 1);
  WiFiManagerParameter p_branch("ghbranch", "GitHub Branch", cfg.ghBranch, sizeof(cfg.ghBranch) - 1);
  WiFiManagerParameter p_script("scripturl", "Apps Script URL (optional)", cfg.scriptUrl, sizeof(cfg.scriptUrl) - 1);
  WiFiManagerParameter p_secret("nodesecret", "Apps Script Secret (optional)", cfg.nodeSecret, sizeof(cfg.nodeSecret) - 1, "type=\"password\"");

  wm.addParameter(&p_header);
  wm.addParameter(&p_token);
  wm.addParameter(&p_owner);
  wm.addParameter(&p_repo);
  wm.addParameter(&p_branch);
  wm.addParameter(&p_script);
  wm.addParameter(&p_secret);

  bool connected = false;
  if (forcePortal) {
    Serial.printf("[Portal] Force-opening AP '%s' at http://192.168.4.1 ...\n", PORTAL_AP_SSID);
    connected = wm.startConfigPortal(PORTAL_AP_SSID, PORTAL_AP_PASSWORD);
  } else {
    // If compile-time default Wi-Fi exists and nothing saved yet, try it once
    if (WiFi.SSID().length() == 0 && strlen(DEFAULT_WIFI_SSID) > 0) {
      WiFi.mode(WIFI_STA);
      WiFi.begin(DEFAULT_WIFI_SSID, DEFAULT_WIFI_PASSWORD);
      unsigned long t0 = millis();
      while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) {
        delay(300);
        yield();
      }
      connected = (WiFi.status() == WL_CONNECTED);
    }
    if (!connected) {
      Serial.printf("[WiFi] AutoConnect (fallback AP '%s')...\n", PORTAL_AP_SSID);
      connected = wm.autoConnect(PORTAL_AP_SSID, PORTAL_AP_PASSWORD);
    }
  }

  if (shouldSaveConfig) {
    const char* newTok = p_token.getValue();
    if (newTok && strlen(newTok) > 0) strlcpy(cfg.ghToken, newTok, sizeof(cfg.ghToken));
    if (strlen(p_owner.getValue()) > 0)  strlcpy(cfg.ghOwner, p_owner.getValue(), sizeof(cfg.ghOwner));
    if (strlen(p_repo.getValue()) > 0)   strlcpy(cfg.ghRepo, p_repo.getValue(), sizeof(cfg.ghRepo));
    if (strlen(p_branch.getValue()) > 0) strlcpy(cfg.ghBranch, p_branch.getValue(), sizeof(cfg.ghBranch));
    strlcpy(cfg.scriptUrl, p_script.getValue(), sizeof(cfg.scriptUrl));
    const char* newSec = p_secret.getValue();
    if (newSec && strlen(newSec) > 0) strlcpy(cfg.nodeSecret, newSec, sizeof(cfg.nodeSecret));
    saveConfig();
    shouldSaveConfig = false;
  }

  digitalWrite(STATUS_LED_PIN, HIGH); // OFF
  if (!connected) {
    Serial.println("[Portal] Timeout with no Wi-Fi — rebooting to retry saved Wi-Fi.");
    delay(500);
    ESP.restart();
  }

  WiFi.setAutoReconnect(true);
  WiFi.persistent(true);
  wifiLostSinceMs = 0;
  Serial.printf("[WiFi] Connected! IP: %s | RSSI: %d dBm\n",
                WiFi.localIP().toString().c_str(), WiFi.RSSI());
}

// ── Time Sync (IST UTC+5:30) ────────────────────────────────────────────────
void syncTimeIST() {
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
  if (now < 1700000000) { snprintf(buf, len, "unsynced"); return; }
  struct tm* t = localtime(&now);
  snprintf(buf, len, "%04d-%02d-%02d %02d:%02d",
           t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
           t->tm_hour, t->tm_min);
}

// ── GitHub REST Contents API ────────────────────────────────────────────────
String fetchFileSha() {
  std::unique_ptr<BearSSL::WiFiClientSecure> client(new BearSSL::WiFiClientSecure);
  client->setInsecure();
  HTTPClient http;
  String url = String("https://api.github.com/repos/") + cfg.ghOwner + "/" + cfg.ghRepo +
               "/contents/" + STATUS_PATH + "?ref=" + cfg.ghBranch;
  if (!http.begin(*client, url)) return "";
  http.addHeader("Authorization", String("Bearer ") + cfg.ghToken);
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
  if (strlen(cfg.ghToken) == 0) {
    Serial.println("[GitHub] No token configured — open Badvel-CCTV-Setup portal to add one.");
    return false;
  }

  Serial.printf("[GitHub] Pushing status.json (%s)...\n", reason);
  String sha = fetchFileSha();
  String json = buildStatusJson();
  String b64 = base64::encode(json);
  b64.replace("\n", "");
  b64.replace("\r", "");

  String payload;
  payload.reserve(b64.length() + 260);
  payload += "{\"message\":\"chore: update CCTV status (";
  payload += reason;
  payload += ")\",\"branch\":\"";
  payload += cfg.ghBranch;
  payload += "\",\"content\":\"";
  payload += b64;
  payload += "\"";
  if (sha.length() > 0) {
    payload += ",\"sha\":\""; payload += sha; payload += "\"";
  }
  payload += "}";

  std::unique_ptr<BearSSL::WiFiClientSecure> client(new BearSSL::WiFiClientSecure);
  client->setInsecure();
  HTTPClient http;
  String url = String("https://api.github.com/repos/") + cfg.ghOwner + "/" + cfg.ghRepo +
               "/contents/" + STATUS_PATH;
  if (!http.begin(*client, url)) return false;
  http.addHeader("Authorization", String("Bearer ") + cfg.ghToken);
  http.addHeader("User-Agent", "BadvelCCTV-NodeMCU-v3");
  http.addHeader("Accept", "application/vnd.github+json");
  http.addHeader("Content-Type", "application/json");

  int code = http.PUT(payload);
  lastGithubCode = code;
  Serial.printf("[GitHub] PUT response: %d\n", code);
  if (code != 200 && code != 201) Serial.println(http.getString());
  http.end();
  return (code == 200 || code == 201);
}

// Optional: POST live status updates directly to Google Apps Script webhook
void pushToAppsScript() {
  if (WiFi.status() != WL_CONNECTED || strlen(cfg.scriptUrl) == 0) return;
  String body;
  body.reserve(900);
  body += "{\"secret\":\""; body += cfg.nodeSecret; body += "\",\"updates\":[";
  bool first = true;
  for (size_t i = 0; i < NUM_CAMERAS; i++) {
    if (strlen(CAMERA_IPS[i]) == 0 || !cameras[i].known) continue;
    if (!first) body += ",";
    first = false;
    body += "{\"id\":\""; body += cameras[i].id;
    body += "\",\"status\":\""; body += (cameras[i].online ? "online" : "offline");
    body += "\",\"latency_ms\":";
    if (cameras[i].online && cameras[i].latencyMs >= 0) body += cameras[i].latencyMs;
    else body += "null";
    body += "}";
  }
  body += "]}";

  std::unique_ptr<BearSSL::WiFiClientSecure> client(new BearSSL::WiFiClientSecure);
  client->setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(*client, cfg.scriptUrl)) return;
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(body);
  Serial.printf("[Sheet] Apps Script POST: %d\n", code);
  http.end();
}

// ── ICMP Ping Sweep ─────────────────────────────────────────────────────────
bool runPingSweep() {
  digitalWrite(STATUS_LED_PIN, LOW);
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
      bool wasOnline = c.online, wasKnown = c.known;
      c.online = true; c.known = true; c.failStreak = 0; c.latencyMs = avgMs;
      strncpy(c.lastSeen, nowBuf, sizeof(c.lastSeen) - 1);
      c.lastSeen[sizeof(c.lastSeen) - 1] = '\0';
      if (!wasKnown || !wasOnline) stateChanged = true;
      Serial.printf("  [OK]  %s (%s) -> %d ms\n", c.id, CAMERA_IPS[i], avgMs);
    } else {
      c.failStreak++;
      c.latencyMs = -1;
      if (!c.known) {
        c.known = true; c.online = false; stateChanged = true;
      } else if (c.online && c.failStreak >= FAIL_THRESHOLD) {
        c.online = false; stateChanged = true;
      }
      Serial.printf("  [ERR] %s (%s) streak=%u\n", c.id, CAMERA_IPS[i], c.failStreak);
    }
    yield();
    server.handleClient();
  }
  digitalWrite(STATUS_LED_PIN, HIGH);
  return stateChanged;
}

// ── Local Control Room Web Dashboard (LAN only: http://<nodemcu-ip>/) ───────
void handleRoot() {
  String h;
  h.reserve(2600);
  h += "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>";
  h += "<title>Badvel CCTV NodeMCU</title><style>";
  h += "body{font-family:sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:14px}";
  h += "h2{margin:0 0 6px}.meta{color:#94a3b8;font-size:12px;margin-bottom:12px}";
  h += "table{width:100%;border-collapse:collapse;font-size:13px}td,th{padding:7px;border-bottom:1px solid #334155;text-align:left}";
  h += ".ok{color:#10b981;font-weight:700}.err{color:#ef4444;font-weight:700}.p{color:#f59e0b}";
  h += "button{background:#0284c7;color:#fff;border:0;border-radius:6px;padding:8px 14px;margin-right:8px;font-weight:700;cursor:pointer}";
  h += "button.warn{background:#dc2626}</style></head><body>";
  h += "<h2>Badvel CCTV Monitor (LAN)</h2>";
  h += "<div class='meta'>Wi-Fi: " + WiFi.SSID() + " (" + String(WiFi.RSSI()) + " dBm) · ";
  h += "Repo: " + String(cfg.ghOwner) + "/" + String(cfg.ghRepo) + " · ";
  h += "Last GitHub PUT: " + String(lastGithubCode) + " · Free Heap: " + String(ESP.getFreeHeap()) + " B</div>";
  h += "<form style='display:inline' method='POST' action='/ping'><button>Ping &amp; Push Now</button></form>";
  h += "<form style='display:inline' method='POST' action='/portal'><button class='warn'>Open Wi-Fi Setup Portal</button></form>";
  h += "<p class='meta'>LAN IPs are shown ONLY on this local page — never sent to GitHub.</p>";
  h += "<table><tr><th>ID</th><th>Landmark</th><th>Local IP</th><th>Status</th><th>ms</th></tr>";
  for (size_t i = 0; i < NUM_CAMERAS; i++) {
    const char* cls = !cameras[i].known ? "p" : (cameras[i].online ? "ok" : "err");
    const char* lbl = strlen(CAMERA_IPS[i]) == 0 ? "NO IP" : (!cameras[i].known ? "PENDING" : (cameras[i].online ? "ONLINE" : "OFFLINE"));
    h += "<tr><td>" + String(cameras[i].id) + "</td><td>" + String(cameras[i].landmark) + "</td>";
    h += "<td>" + String(CAMERA_IPS[i]) + "</td><td class='" + cls + "'>" + lbl + "</td>";
    h += "<td>" + (cameras[i].online && cameras[i].latencyMs >= 0 ? String(cameras[i].latencyMs) : "—") + "</td></tr>";
  }
  h += "</table></body></html>";
  server.send(200, "text/html", h);
}

void startLocalServer() {
  if (localServerStarted) return;
  server.on("/", HTTP_GET, handleRoot);
  server.on("/ping", HTTP_POST, []() {
    server.sendHeader("Location", "/");
    server.send(303, "text/plain", "Pinging...");
    runPingSweep();
    pushStatusToGitHub("manual");
    pushToAppsScript();
    lastPingMs = millis();
    lastHeartbeatMs = millis();
  });
  server.on("/portal", HTTP_POST, []() {
    server.send(200, "text/html", "<body style='background:#0f172a;color:#fff;font-family:sans-serif;padding:24px'><h3>Rebooting into Setup Portal…</h3><p>Connect to Wi-Fi <b>" + String(PORTAL_AP_SSID) + "</b> and open <b>http://192.168.4.1</b>.</p></body>");
    delay(400);
    requestPortalReboot();
  });
  server.begin();
  localServerStarted = true;
  Serial.printf("[Web] LAN dashboard ready at http://%s/\n", WiFi.localIP().toString().c_str());
}

void checkPortalButton() {
  if (digitalRead(PORTAL_BUTTON_PIN) == LOW) {
    if (btnPressStartMs == 0) btnPressStartMs = millis();
    else if (millis() - btnPressStartMs >= BUTTON_HOLD_PORTAL_MS) {
      Serial.println("[Button] FLASH held 3s -> rebooting into Wi-Fi portal!");
      requestPortalReboot();
    }
  } else {
    btnPressStartMs = 0;
  }
}

void maintainWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    wifiLostSinceMs = 0;
    return;
  }
  unsigned long now = millis();
  if (wifiLostSinceMs == 0) {
    wifiLostSinceMs = now;
    Serial.println("[WiFi] Connection lost — attempting silent reconnect...");
  }
  if (now - lastWifiRetryMs >= WIFI_RETRY_INTERVAL_MS) {
    lastWifiRetryMs = now;
    WiFi.reconnect();
  }
  if (now - wifiLostSinceMs >= WIFI_OUTAGE_PORTAL_MS) {
    Serial.println("[WiFi] Offline > 5 min — rebooting into Wi-Fi setup portal!");
    requestPortalReboot();
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PORTAL_BUTTON_PIN, INPUT_PULLUP);
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, HIGH);
  delay(400);
  Serial.println("\n=== Badvel Police CCTV NodeMCU v3 (Wi-Fi Portal Edition) ===");

  if (!LittleFS.begin()) {
    Serial.println("[FS] LittleFS mount failed — formatting...");
    LittleFS.format();
    LittleFS.begin();
  }
  loadConfig();

  bool forcePortal = false;
  if (LittleFS.exists(PORTAL_FLAG)) {
    LittleFS.remove(PORTAL_FLAG);
    forcePortal = true;
  }

  launchWiFiPortal(forcePortal);
  syncTimeIST();
  startLocalServer();
}

void loop() {
  checkPortalButton();
  maintainWiFi();
  if (localServerStarted) server.handleClient();

  unsigned long now = millis();
  if (WiFi.status() == WL_CONNECTED && (!firstPushDone || now - lastPingMs >= PING_INTERVAL_MS)) {
    lastPingMs = now;
    Serial.printf("\n[Ping] Sweep started (free heap: %u B)\n", ESP.getFreeHeap());
    bool changed = runPingSweep();

    if (!firstPushDone || changed || (now - lastHeartbeatMs >= HEARTBEAT_INTERVAL_MS)) {
      const char* reason = !firstPushDone ? "initial" : (changed ? "status-change" : "heartbeat");
      if (pushStatusToGitHub(reason)) {
        firstPushDone = true;
        lastHeartbeatMs = now;
      }
      pushToAppsScript();
    } else {
      Serial.println("[GitHub] No status change — skipping commit.");
    }
  }
  delay(20);
}
