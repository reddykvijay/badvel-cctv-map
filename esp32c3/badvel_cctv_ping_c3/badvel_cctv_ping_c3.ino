/*
 * Badvel Town Police CCTV — ESP32-C3 Firmware (v2.2.0: Alerts + Permanent OTA)
 * ----------------------------------------------------------------------------
 * ZERO secrets, ZERO Sheet URLs, ZERO ntfy topics, and ZERO private IPs baked in!
 *
 * What's new in v2.2.0:
 *   - Permanent Dual-Slot OTA updates at http://<esp32-ip>/update :
 *       1) One-click HTTPS update directly from GitHub (firmware/ota_c3.json +
 *          app-only .bin, verified with MD5 before switching boot slot!).
 *       2) Manual .bin upload from phone/laptop browser (password-protectable!).
 *       3) Safe rollback: if Wi-Fi drops mid-download, keeps running current firmware.
 *   - Reports device.fw_version ("2.2.0") in status.json.
 *   - Includes full v2.1.0 ntfy.sh smart grouped push alerts (quiet boot summary,
 *     2-strike debounce, zone-grouped outage/recovery alerts, /alerts test page).
 *   - Includes full Google Sheet CSV auto-sync (RFC-4180 quotes, blank GPS OK,
 *     every 30 min + Sync Sheet Now button).
 *
 * Build FQBN: esp32:esp32:esp32c3:CDCOnBoot=cdc,FlashSize=4M,PartitionScheme=min_spiffs
 * Library   : WiFiManager (tzapu)
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <WiFiManager.h>
#include <LittleFS.h>
#include <Update.h>
#include <time.h>
#include "mbedtls/base64.h"
#include "ping/ping_sock.h"
#include "lwip/ip_addr.h"

const char* FW_VERSION         = "2.2.0";

// ── Constants & Pins (ESP32-C3 SuperMini / DevKit) ──────────────────────────
const char* PORTAL_AP_SSID     = "Badvel-CCTV-Setup";
const char* PORTAL_AP_PASSWORD = "badvelcctv";
const char* STATUS_PATH        = "status.json";
const char* OTA_MANIFEST_PATH  = "firmware/ota_c3.json";
const char* CONFIG_FILE        = "/config.cfg";
const char* CAMERAS_FILE       = "/cameras.csv";
const char* CAMERAS_TMP        = "/cameras.tmp";
const char* PORTAL_FLAG        = "/open_portal";
const char* MAP_URL            = "https://reddykvijay.github.io/badvel-cctv-map/";

const uint8_t PORTAL_BUTTON_PIN = 9;   // Built-in BOOT button (active LOW)
const uint8_t STATUS_LED_PIN    = 8;   // Built-in blue LED on SuperMini (active LOW)

const unsigned long PING_INTERVAL_MS       = 60UL * 1000UL;
const unsigned long HEARTBEAT_INTERVAL_MS  = 15UL * 60UL * 1000UL;
const unsigned long SHEET_SYNC_INTERVAL_MS = 30UL * 60UL * 1000UL;
const unsigned long WIFI_RETRY_INTERVAL_MS = 30UL * 1000UL;
const unsigned long WIFI_OUTAGE_PORTAL_MS  = 5UL * 60UL * 1000UL;
const unsigned long PORTAL_TIMEOUT_SEC     = 180;
const unsigned long BUTTON_HOLD_PORTAL_MS  = 3000;
const uint8_t       FAIL_THRESHOLD         = 2;
const uint32_t      PING_COUNT             = 2;
const size_t        MAX_CAMERAS            = 100;

// ── Runtime Config (persisted in LittleFS /config.cfg) ──────────────────────
struct AppConfig {
  char     ghToken[160];
  char     ghOwner[40];
  char     ghRepo[56];
  char     ghBranch[24];
  char     csvUrl[280];
  char     scriptUrl[220];
  char     nodeSecret[48];
  char     ntfyServer[96];
  char     ntfyTopic[72];
  char     ntfyToken[96];
  char     otaPass[40];
  bool     alertsEnabled;
  uint8_t  groupThreshold;
};
AppConfig cfg;

struct Camera {
  char    id[16];
  char    zone[28];
  char    landmark[36];
  double  lat;
  double  lng;
  bool    hasGps;
  char    ip[16];     // PRIVATE — stays strictly inside LittleFS / RAM
  bool    online;
  bool    known;
  uint8_t failStreak;
  int16_t latencyMs;
  char    lastSeen[18];
};
Camera cameras[MAX_CAMERAS];
size_t numCameras = 0;

bool shouldSaveConfig = false;
void saveConfigCallback() { shouldSaveConfig = true; }

WebServer server(80);
bool localServerStarted = false;

unsigned long lastPingMs      = 0;
unsigned long lastHeartbeatMs = 0;
unsigned long lastSheetSyncMs = 0;
unsigned long lastWifiRetryMs = 0;
unsigned long wifiLostSinceMs = 0;
unsigned long btnPressStartMs = 0;
char          lastGithubMsg[120] = "not pushed yet";
char          lastSheetMsg[120]  = "not synced yet";
char          lastAlertMsg[120]  = "not sent yet";
char          lastOtaMsg[140]    = "ready";
bool          firstPushDone   = false;
bool          firstSheetTried = false;
bool          baselineAlerted = false;
bool          otaUploadOk     = false;
bool          otaAuthOk       = false;
bool          pendingReboot   = false;
unsigned long rebootAtMs      = 0;

// ── Native ESP-IDF ICMP Ping Helper ─────────────────────────────────────────
struct PingResult {
  volatile uint32_t recv;
  volatile uint32_t totalTimeMs;
  volatile bool     done;
};

static void onPingSuccess(esp_ping_handle_t hdl, void* args) {
  PingResult* r = (PingResult*)args;
  uint32_t elapsed = 0;
  esp_ping_get_profile(hdl, ESP_PING_PROF_TIMEGAP, &elapsed, sizeof(elapsed));
  r->recv++;
  r->totalTimeMs += elapsed;
}

static void onPingEnd(esp_ping_handle_t hdl, void* args) {
  ((PingResult*)args)->done = true;
}

bool pingHost(const char* ipStr, uint32_t count, int& avgMs) {
  IPAddress ip;
  if (!ip.fromString(ipStr)) return false;

  ip_addr_t target;
  memset(&target, 0, sizeof(target));
  IP4_ADDR(&target.u_addr.ip4, ip[0], ip[1], ip[2], ip[3]);
  target.type = IPADDR_TYPE_V4;

  PingResult res = {0, 0, false};
  esp_ping_config_t pcfg = ESP_PING_DEFAULT_CONFIG();
  pcfg.target_addr = target;
  pcfg.count       = count;
  pcfg.interval_ms = 120;
  pcfg.timeout_ms  = 700;

  esp_ping_callbacks_t cbs;
  memset(&cbs, 0, sizeof(cbs));
  cbs.on_ping_success = onPingSuccess;
  cbs.on_ping_end     = onPingEnd;
  cbs.cb_args         = &res;

  esp_ping_handle_t hdl = nullptr;
  if (esp_ping_new_session(&pcfg, &cbs, &hdl) != ESP_OK || !hdl) return false;
  esp_ping_start(hdl);

  unsigned long t0 = millis();
  unsigned long maxWait = count * 900UL + 400UL;
  while (!res.done && millis() - t0 < maxWait) {
    delay(15);
    yield();
  }
  esp_ping_stop(hdl);
  esp_ping_delete_session(hdl);

  if (res.recv > 0) { avgMs = (int)(res.totalTimeMs / res.recv); return true; }
  avgMs = -1;
  return false;
}

// ── LittleFS Config Helpers ─────────────────────────────────────────────────
void loadConfig() {
  cfg.ghToken[0] = '\0';
  strlcpy(cfg.ghOwner,    "reddykvijay",      sizeof(cfg.ghOwner));
  strlcpy(cfg.ghRepo,     "badvel-cctv-map",  sizeof(cfg.ghRepo));
  strlcpy(cfg.ghBranch,   "main",             sizeof(cfg.ghBranch));
  cfg.csvUrl[0]     = '\0';
  cfg.scriptUrl[0]  = '\0';
  cfg.nodeSecret[0] = '\0';
  strlcpy(cfg.ntfyServer, "https://ntfy.sh",  sizeof(cfg.ntfyServer));
  cfg.ntfyTopic[0]  = '\0';
  cfg.ntfyToken[0]  = '\0';
  cfg.otaPass[0]    = '\0';
  cfg.alertsEnabled  = true;
  cfg.groupThreshold = 5;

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
    if (k == "ghToken" && v.length() > 0)         strlcpy(cfg.ghToken, v.c_str(), sizeof(cfg.ghToken));
    else if (k == "ghOwner" && v.length() > 0)    strlcpy(cfg.ghOwner, v.c_str(), sizeof(cfg.ghOwner));
    else if (k == "ghRepo" && v.length() > 0)     strlcpy(cfg.ghRepo, v.c_str(), sizeof(cfg.ghRepo));
    else if (k == "ghBranch" && v.length() > 0)   strlcpy(cfg.ghBranch, v.c_str(), sizeof(cfg.ghBranch));
    else if (k == "csvUrl")                       strlcpy(cfg.csvUrl, v.c_str(), sizeof(cfg.csvUrl));
    else if (k == "scriptUrl")                    strlcpy(cfg.scriptUrl, v.c_str(), sizeof(cfg.scriptUrl));
    else if (k == "nodeSecret")                   strlcpy(cfg.nodeSecret, v.c_str(), sizeof(cfg.nodeSecret));
    else if (k == "ntfyServer" && v.length() > 0) strlcpy(cfg.ntfyServer, v.c_str(), sizeof(cfg.ntfyServer));
    else if (k == "ntfyTopic")                    strlcpy(cfg.ntfyTopic, v.c_str(), sizeof(cfg.ntfyTopic));
    else if (k == "ntfyToken")                    strlcpy(cfg.ntfyToken, v.c_str(), sizeof(cfg.ntfyToken));
    else if (k == "otaPass")                      strlcpy(cfg.otaPass, v.c_str(), sizeof(cfg.otaPass));
    else if (k == "alertsEnabled")                cfg.alertsEnabled = (v != "0");
    else if (k == "groupThreshold") {
      int thr = v.toInt();
      cfg.groupThreshold = (thr >= 2 && thr <= 60) ? (uint8_t)thr : 5;
    }
  }
  f.close();
}

void saveConfig() {
  File f = LittleFS.open(CONFIG_FILE, "w");
  if (!f) return;
  f.printf("ghToken=%s\n", cfg.ghToken);
  f.printf("ghOwner=%s\n", cfg.ghOwner);
  f.printf("ghRepo=%s\n", cfg.ghRepo);
  f.printf("ghBranch=%s\n", cfg.ghBranch);
  f.printf("csvUrl=%s\n", cfg.csvUrl);
  f.printf("scriptUrl=%s\n", cfg.scriptUrl);
  f.printf("nodeSecret=%s\n", cfg.nodeSecret);
  f.printf("ntfyServer=%s\n", cfg.ntfyServer);
  f.printf("ntfyTopic=%s\n", cfg.ntfyTopic);
  f.printf("ntfyToken=%s\n", cfg.ntfyToken);
  f.printf("otaPass=%s\n", cfg.otaPass);
  f.printf("alertsEnabled=%d\n", cfg.alertsEnabled ? 1 : 0);
  f.printf("groupThreshold=%u\n", (unsigned)cfg.groupThreshold);
  f.close();
}

// ── Time Sync (IST UTC+5:30) ────────────────────────────────────────────────
void syncTimeIST() {
  configTime(19800, 0, "pool.ntp.org", "time.google.com");
  time_t now = time(nullptr);
  for (int i = 0; now < 1700000000 && i < 20; i++) { delay(250); now = time(nullptr); }
}

void getTimestampIST(char* buf, size_t len) {
  time_t now = time(nullptr);
  if (now < 1700000000) { snprintf(buf, len, "unsynced"); return; }
  struct tm* t = localtime(&now);
  snprintf(buf, len, "%04d-%02d-%02d %02d:%02d",
           t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
           t->tm_hour, t->tm_min);
}

// ── Tiny JSON string field extractor (for ota_c3.json & error messages) ─────
String extractJsonStr(const String& json, const char* key) {
  String pat = String("\"") + key + "\"";
  int idx = json.indexOf(pat);
  if (idx < 0) return "";
  idx = json.indexOf(':', idx + pat.length());
  if (idx < 0) return "";
  idx = json.indexOf('"', idx + 1);
  if (idx < 0) return "";
  int end = json.indexOf('"', idx + 1);
  if (end < 0) return "";
  return json.substring(idx + 1, end);
}

// ── ntfy.sh Smart Grouped Push Alerts (ZERO private IPs sent!) ──────────────
bool sendNtfy(const char* title, const char* priority, const char* tags, const String& body) {
  if (!cfg.alertsEnabled || strlen(cfg.ntfyTopic) == 0) {
    strlcpy(lastAlertMsg, "alerts disabled / no topic", sizeof(lastAlertMsg));
    return false;
  }
  if (WiFi.status() != WL_CONNECTED) {
    strlcpy(lastAlertMsg, "no Wi-Fi", sizeof(lastAlertMsg));
    return false;
  }

  String base = cfg.ntfyServer;
  while (base.endsWith("/")) base.remove(base.length() - 1);
  String url = base + "/" + cfg.ntfyTopic;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(12000);
  if (!http.begin(client, url)) { strlcpy(lastAlertMsg, "bad ntfy URL", sizeof(lastAlertMsg)); return false; }
  http.addHeader("Title", title);
  http.addHeader("Priority", priority);
  http.addHeader("Tags", tags);
  http.addHeader("Click", MAP_URL);
  http.addHeader("Content-Type", "text/plain; charset=utf-8");
  if (strlen(cfg.ntfyToken) > 0) http.addHeader("Authorization", String("Bearer ") + cfg.ntfyToken);

  int code = http.POST(body);
  if (code == 200) {
    char nowBuf[20];
    getTimestampIST(nowBuf, sizeof(nowBuf));
    snprintf(lastAlertMsg, sizeof(lastAlertMsg), "OK (%s)", nowBuf);
  } else {
    snprintf(lastAlertMsg, sizeof(lastAlertMsg), "HTTP %d (%s)", code, http.errorToString(code).c_str());
  }
  Serial.printf("[ntfy] %s | %s\n", title, lastAlertMsg);
  http.end();
  return (code == 200);
}

String buildZoneSummary(const int* idxs, size_t count) {
  struct ZC { const char* name; int cnt; };
  ZC zones[20];
  int zCount = 0;
  for (size_t i = 0; i < count; i++) {
    const char* zn = strlen(cameras[idxs[i]].zone) > 0 ? cameras[idxs[i]].zone : "Unspecified";
    int found = -1;
    for (int z = 0; z < zCount; z++) if (strcmp(zones[z].name, zn) == 0) { found = z; break; }
    if (found >= 0) zones[found].cnt++;
    else if (zCount < 20) { zones[zCount].name = zn; zones[zCount].cnt = 1; zCount++; }
  }
  String out;
  for (int z = 0; z < zCount; z++) {
    if (z > 0) out += "\n";
    out += "• "; out += zones[z].name; out += ": "; out += zones[z].cnt;
  }
  return out;
}

String buildCameraList(const int* idxs, size_t count, bool showLatency) {
  String out;
  size_t limit = (count > 12) ? 12 : count;
  for (size_t i = 0; i < limit; i++) {
    const Camera& c = cameras[idxs[i]];
    if (i > 0) out += "\n";
    out += "• "; out += c.id;
    if (strlen(c.landmark) > 0) { out += " — "; out += c.landmark; }
    if (strlen(c.zone) > 0)     { out += " ("; out += c.zone; out += ")"; }
    if (showLatency && c.latencyMs >= 0) { out += " ["; out += c.latencyMs; out += " ms]"; }
  }
  if (count > limit) { out += "\n...and "; out += (count - limit); out += " more (tap to open map)"; }
  return out;
}

void sendTransitionAlerts(const int* wentDown, size_t downCnt, const int* cameUp, size_t upCnt) {
  if (!cfg.alertsEnabled || strlen(cfg.ntfyTopic) == 0) return;
  char nowBuf[20];
  getTimestampIST(nowBuf, sizeof(nowBuf));

  int totalIp = 0, totalOn = 0, totalOff = 0;
  for (size_t i = 0; i < numCameras; i++) {
    if (strlen(cameras[i].ip) == 0 || !cameras[i].known) continue;
    totalIp++;
    if (cameras[i].online) totalOn++; else totalOff++;
  }

  if (!baselineAlerted) {
    baselineAlerted = true;
    String msg = "Badvel CCTV ESP32-C3 v" + String(FW_VERSION) + " online (" + String(nowBuf) + " IST)\n" +
                 "Status: " + String(totalOn) + " Online / " + String(totalOff) + " Offline (of " + String(totalIp) + " with IP)\n" +
                 "Alerts active: only future changes will notify.";
    sendNtfy("CCTV Monitor Started", "low", "camera,white_check_mark", msg);
    return;
  }

  if (downCnt > 0) {
    if (downCnt >= cfg.groupThreshold) {
      String title = "POWER/LINK OUTAGE: " + String(downCnt) + " Cameras Down";
      String body = String(downCnt) + " cameras dropped together at " + nowBuf + " IST.\n"
                    "Affected zones:\n" + buildZoneSummary(wentDown, downCnt) +
                    "\n\nCameras:\n" + buildCameraList(wentDown, downCnt, false) +
                    "\n\nCurrent total: " + String(totalOn) + " Online / " + String(totalOff) + " Offline";
      sendNtfy(title.c_str(), "urgent", "rotating_light,warning", body);
    } else {
      String title = (downCnt == 1)
        ? (String("CCTV DOWN: ") + cameras[wentDown[0]].id)
        : (String("CCTV DOWN: ") + String(downCnt) + " Cameras");
      String body = "Offline at " + String(nowBuf) + " IST:\n" + buildCameraList(wentDown, downCnt, false) +
                    "\n\nTotal: " + String(totalOn) + " Online / " + String(totalOff) + " Offline";
      sendNtfy(title.c_str(), "high", "warning,red_circle", body);
    }
  }

  if (upCnt > 0) {
    if (upCnt >= cfg.groupThreshold) {
      String title = "CCTV RECOVERED: " + String(upCnt) + " Cameras Back Online";
      String body = String(upCnt) + " cameras recovered at " + nowBuf + " IST.\n"
                    "Zones:\n" + buildZoneSummary(cameUp, upCnt) +
                    "\n\nCurrent total: " + String(totalOn) + " Online / " + String(totalOff) + " Offline";
      sendNtfy(title.c_str(), "default", "white_check_mark", body);
    } else {
      String title = (upCnt == 1)
        ? (String("CCTV ONLINE: ") + cameras[cameUp[0]].id)
        : (String("CCTV ONLINE: ") + String(upCnt) + " Recovered");
      String body = "Back online at " + String(nowBuf) + " IST:\n" + buildCameraList(cameUp, upCnt, true) +
                    "\n\nTotal: " + String(totalOn) + " Online / " + String(totalOff) + " Offline";
      sendNtfy(title.c_str(), "default", "white_check_mark,green_circle", body);
    }
  }
}

// ── GitHub HTTPS Pull OTA (Dual-Slot + MD5 Verification!) ───────────────────
bool performGithubOta(bool forceUpdate) {
  if (WiFi.status() != WL_CONNECTED) {
    strlcpy(lastOtaMsg, "no Wi-Fi", sizeof(lastOtaMsg));
    return false;
  }

  String manifestUrl = String("https://raw.githubusercontent.com/") + cfg.ghOwner + "/" +
                       cfg.ghRepo + "/" + cfg.ghBranch + "/" + OTA_MANIFEST_PATH;
  Serial.printf("[OTA] Checking manifest: %s\n", manifestUrl.c_str());

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(15000);
  if (!http.begin(client, manifestUrl)) {
    strlcpy(lastOtaMsg, "bad manifest URL", sizeof(lastOtaMsg));
    return false;
  }
  int mcode = http.GET();
  if (mcode != 200) {
    snprintf(lastOtaMsg, sizeof(lastOtaMsg), "manifest HTTP %d", mcode);
    http.end();
    return false;
  }
  String mjson = http.getString();
  http.end();

  String remoteVer = extractJsonStr(mjson, "version");
  String binUrl    = extractJsonStr(mjson, "url");
  String md5Hex    = extractJsonStr(mjson, "md5");
  if (remoteVer.length() == 0 || binUrl.length() == 0) {
    strlcpy(lastOtaMsg, "invalid ota_c3.json", sizeof(lastOtaMsg));
    return false;
  }
  if (!forceUpdate && remoteVer == FW_VERSION) {
    snprintf(lastOtaMsg, sizeof(lastOtaMsg), "Already up to date (v%s)", FW_VERSION);
    return false;
  }

  Serial.printf("[OTA] Downloading v%s from %s\n", remoteVer.c_str(), binUrl.c_str());
  digitalWrite(STATUS_LED_PIN, LOW);

  HTTPClient dl;
  dl.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  dl.setTimeout(30000);
  if (!dl.begin(client, binUrl)) {
    digitalWrite(STATUS_LED_PIN, HIGH);
    strlcpy(lastOtaMsg, "bad bin URL", sizeof(lastOtaMsg));
    return false;
  }
  int dcode = dl.GET();
  if (dcode != 200) {
    digitalWrite(STATUS_LED_PIN, HIGH);
    snprintf(lastOtaMsg, sizeof(lastOtaMsg), "download HTTP %d", dcode);
    dl.end();
    return false;
  }

  int totalLen = dl.getSize();
  if (!Update.begin((totalLen > 0) ? totalLen : UPDATE_SIZE_UNKNOWN, U_FLASH)) {
    digitalWrite(STATUS_LED_PIN, HIGH);
    snprintf(lastOtaMsg, sizeof(lastOtaMsg), "Update.begin err %u", Update.getError());
    dl.end();
    return false;
  }
  if (md5Hex.length() == 32) {
    Update.setMD5(md5Hex.c_str());
  }

  WiFiClient* stream = dl.getStreamPtr();
  size_t written = Update.writeStream(*stream);
  dl.end();

  bool ok = (totalLen <= 0 || (int)written == totalLen) && Update.end(true);
  digitalWrite(STATUS_LED_PIN, HIGH);
  if (!ok) {
    snprintf(lastOtaMsg, sizeof(lastOtaMsg), "OTA failed (wrote %u/%d, err %u)",
             (unsigned)written, totalLen, Update.getError());
    Update.abort();
    Serial.printf("[OTA] %s\n", lastOtaMsg);
    return false;
  }

  snprintf(lastOtaMsg, sizeof(lastOtaMsg), "Updated to v%s — rebooting!", remoteVer.c_str());
  Serial.printf("[OTA] %s\n", lastOtaMsg);
  if (cfg.alertsEnabled && strlen(cfg.ntfyTopic) > 0) {
    sendNtfy("CCTV OTA Updated", "low", "rocket,white_check_mark",
             String("ESP32-C3 updated over the air: v") + FW_VERSION + " -> v" + remoteVer);
  }
  pendingReboot = true;
  rebootAtMs = millis() + 1200;
  return true;
}

// ── RFC-4180 CSV Field Parser ───────────────────────────────────────────────
int parseCsvLine(const String& line, String* out, int maxCols) {
  int col = 0;
  size_t i = 0, len = line.length();
  while (col < maxCols) {
    String field;
    if (i < len && line[i] == '"') {
      i++;
      while (i < len) {
        if (line[i] == '"') {
          if (i + 1 < len && line[i + 1] == '"') { field += '"'; i += 2; }
          else { i++; break; }
        } else { field += line[i++]; }
      }
      while (i < len && line[i] != ',') i++;
    } else {
      while (i < len && line[i] != ',') field += line[i++];
    }
    field.trim();
    out[col++] = field;
    if (i < len && line[i] == ',') {
      i++;
      if (i == len && col < maxCols) out[col++] = "";
    } else { break; }
  }
  return col;
}

void sanitizeCsvField(String& s) {
  s.replace(",", " "); s.replace("\r", ""); s.replace("\n", ""); s.replace("\"", ""); s.trim();
}

bool parseLatLng(const String& s, double& lat, double& lng) {
  int comma = s.indexOf(',');
  if (comma < 0) return false;
  String a = s.substring(0, comma); a.trim();
  String b = s.substring(comma + 1); b.trim();
  if (a.length() == 0 || b.length() == 0) return false;
  lat = a.toDouble(); lng = b.toDouble();
  if (lat == 0.0 && lng == 0.0) return false;
  return (lat >= -90.0 && lat <= 90.0 && lng >= -180.0 && lng <= 180.0);
}

int findHeaderCol(const String* cols, int n, const char* p1, const char* p2 = nullptr) {
  for (int i = 0; i < n; i++) {
    String h = cols[i]; h.toLowerCase();
    if (h.indexOf(p1) >= 0) return i;
    if (p2 && h.indexOf(p2) >= 0) return i;
  }
  return -1;
}

// ── Camera Storage (LittleFS /cameras.csv) ──────────────────────────────────
void loadCameras(bool preserveState = false) {
  struct PrevState { char id[16]; char ip[16]; bool online; bool known; uint8_t failStreak; int16_t latencyMs; char lastSeen[18]; };
  std::unique_ptr<PrevState[]> prev;
  size_t prevCount = 0;
  if (preserveState && numCameras > 0) {
    prev.reset(new PrevState[numCameras]);
    prevCount = numCameras;
    for (size_t i = 0; i < numCameras; i++) {
      strlcpy(prev[i].id, cameras[i].id, sizeof(prev[i].id));
      strlcpy(prev[i].ip, cameras[i].ip, sizeof(prev[i].ip));
      prev[i].online = cameras[i].online; prev[i].known = cameras[i].known;
      prev[i].failStreak = cameras[i].failStreak; prev[i].latencyMs = cameras[i].latencyMs;
      strlcpy(prev[i].lastSeen, cameras[i].lastSeen, sizeof(prev[i].lastSeen));
    }
  }

  numCameras = 0;
  if (!LittleFS.exists(CAMERAS_FILE)) return;
  File f = LittleFS.open(CAMERAS_FILE, "r");
  if (!f) return;

  String cols[8];
  while (f.available() && numCameras < MAX_CAMERAS) {
    String line = f.readStringUntil('\n'); line.trim();
    if (line.length() == 0 || line.startsWith("#")) continue;
    int n = parseCsvLine(line, cols, 6);
    if (n < 5 || cols[0].length() == 0) continue;

    Camera& c = cameras[numCameras++];
    strlcpy(c.id, cols[0].c_str(), sizeof(c.id));
    strlcpy(c.zone, cols[1].c_str(), sizeof(c.zone));
    strlcpy(c.landmark, cols[2].c_str(), sizeof(c.landmark));
    if (cols[3].length() > 0 && cols[4].length() > 0) {
      c.lat = cols[3].toDouble(); c.lng = cols[4].toDouble();
      c.hasGps = !(c.lat == 0.0 && c.lng == 0.0);
    } else { c.lat = 0.0; c.lng = 0.0; c.hasGps = false; }
    strlcpy(c.ip, (n >= 6) ? cols[5].c_str() : "", sizeof(c.ip));
    c.online = false; c.known = false; c.failStreak = 0; c.latencyMs = -1; c.lastSeen[0] = '\0';

    if (prev && prevCount > 0) {
      for (size_t k = 0; k < prevCount; k++) {
        if (strcmp(prev[k].id, c.id) == 0 && strcmp(prev[k].ip, c.ip) == 0) {
          c.online = prev[k].online; c.known = prev[k].known;
          c.failStreak = prev[k].failStreak; c.latencyMs = prev[k].latencyMs;
          strlcpy(c.lastSeen, prev[k].lastSeen, sizeof(c.lastSeen));
          break;
        }
      }
    }
  }
  f.close();
}

String readCamerasCsv() {
  if (!LittleFS.exists(CAMERAS_FILE)) return "";
  File f = LittleFS.open(CAMERAS_FILE, "r");
  if (!f) return "";
  String s = f.readString(); f.close();
  return s;
}

void requestPortalReboot() {
  File f = LittleFS.open(PORTAL_FLAG, "w");
  if (f) { f.print("1"); f.close(); }
  delay(200);
  ESP.restart();
}

// ── Wi-Fi Captive / Reconnection Portal ─────────────────────────────────────
void launchWiFiPortal(bool forcePortal) {
  digitalWrite(STATUS_LED_PIN, LOW);
  if (localServerStarted) { server.stop(); localServerStarted = false; }

  WiFiManager wm;
  wm.setTitle("Badvel CCTV Setup (ESP32-C3)");
  wm.setConfigPortalTimeout(PORTAL_TIMEOUT_SEC);
  wm.setConnectTimeout(25);
  wm.setBreakAfterConfig(true);
  wm.setSaveConfigCallback(saveConfigCallback);
  wm.setClass("invert");

  WiFiManagerParameter p_header("<hr><h3>GitHub, Sheet &amp; Alerts</h3>");
  WiFiManagerParameter p_token("ghtoken", "GitHub Token (blank = keep saved)", "", sizeof(cfg.ghToken) - 1, "type=\"password\" placeholder=\"github_pat_...\"");
  WiFiManagerParameter p_owner("ghowner", "GitHub Owner", cfg.ghOwner, sizeof(cfg.ghOwner) - 1);
  WiFiManagerParameter p_repo("ghrepo", "GitHub Repo", cfg.ghRepo, sizeof(cfg.ghRepo) - 1);
  WiFiManagerParameter p_branch("ghbranch", "GitHub Branch", cfg.ghBranch, sizeof(cfg.ghBranch) - 1);
  WiFiManagerParameter p_csv("csvurl", "Google Sheet CSV URL (optional)", cfg.csvUrl, sizeof(cfg.csvUrl) - 1, "placeholder=\"https://docs.google.com/...output=csv\"");
  WiFiManagerParameter p_ntfy("ntfytopic", "ntfy.sh Alert Topic (random secret)", cfg.ntfyTopic, sizeof(cfg.ntfyTopic) - 1, "placeholder=\"badvel-cctv-x9k2m7\"");
  WiFiManagerParameter p_ota("otapass", "OTA Update Password (optional)", "", sizeof(cfg.otaPass) - 1, "type=\"password\" placeholder=\"blank keeps saved\"");

  wm.addParameter(&p_header);
  wm.addParameter(&p_token);
  wm.addParameter(&p_owner);
  wm.addParameter(&p_repo);
  wm.addParameter(&p_branch);
  wm.addParameter(&p_csv);
  wm.addParameter(&p_ntfy);
  wm.addParameter(&p_ota);

  bool connected = forcePortal
    ? wm.startConfigPortal(PORTAL_AP_SSID, PORTAL_AP_PASSWORD)
    : wm.autoConnect(PORTAL_AP_SSID, PORTAL_AP_PASSWORD);

  if (shouldSaveConfig) {
    if (strlen(p_token.getValue()) > 0)  strlcpy(cfg.ghToken, p_token.getValue(), sizeof(cfg.ghToken));
    if (strlen(p_owner.getValue()) > 0)  strlcpy(cfg.ghOwner, p_owner.getValue(), sizeof(cfg.ghOwner));
    if (strlen(p_repo.getValue()) > 0)   strlcpy(cfg.ghRepo, p_repo.getValue(), sizeof(cfg.ghRepo));
    if (strlen(p_branch.getValue()) > 0) strlcpy(cfg.ghBranch, p_branch.getValue(), sizeof(cfg.ghBranch));
    strlcpy(cfg.csvUrl, p_csv.getValue(), sizeof(cfg.csvUrl));
    strlcpy(cfg.ntfyTopic, p_ntfy.getValue(), sizeof(cfg.ntfyTopic));
    if (strlen(p_ota.getValue()) > 0)    strlcpy(cfg.otaPass, p_ota.getValue(), sizeof(cfg.otaPass));
    saveConfig();
    shouldSaveConfig = false;
  }

  digitalWrite(STATUS_LED_PIN, HIGH);
  if (!connected) { delay(400); ESP.restart(); }
  WiFi.setAutoReconnect(true);
  WiFi.persistent(true);
  wifiLostSinceMs = 0;
  Serial.printf("[WiFi] Connected! IP: %s | RSSI: %d dBm | Heap: %u B\n",
                WiFi.localIP().toString().c_str(), WiFi.RSSI(), ESP.getFreeHeap());
}

// ── Google Sheet CSV Sync ───────────────────────────────────────────────────
bool syncCamerasFromSheet() {
  if (WiFi.status() != WL_CONNECTED) { strlcpy(lastSheetMsg, "no Wi-Fi", sizeof(lastSheetMsg)); return false; }
  if (strlen(cfg.csvUrl) == 0)       { strlcpy(lastSheetMsg, "no CSV URL set", sizeof(lastSheetMsg)); return false; }

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(20000);
  http.setUserAgent("BadvelCCTV-ESP32C3");

  if (!http.begin(client, cfg.csvUrl)) { strlcpy(lastSheetMsg, "bad CSV URL", sizeof(lastSheetMsg)); return false; }
  http.addHeader("Accept-Encoding", "identity");
  int code = http.GET();
  if (code != 200) {
    snprintf(lastSheetMsg, sizeof(lastSheetMsg), "HTTP %d (%s)", code, http.errorToString(code).c_str());
    http.end(); return false;
  }

  String body = http.getString();
  http.end();
  body.replace("\r\n", "\n"); body.replace("\r", "\n");

  File tmp = LittleFS.open(CAMERAS_TMP, "w");
  if (!tmp) { strlcpy(lastSheetMsg, "FS write err", sizeof(lastSheetMsg)); return false; }

  String cols[18];
  bool gotHeader = false;
  int cId = 0, cZone = 1, cLoc = 2, cGps = 3, cIp = 5;
  size_t saved = 0;
  int pos = 0, len = body.length();
  while (pos < len && saved < MAX_CAMERAS) {
    int nl = body.indexOf('\n', pos);
    String line = (nl < 0) ? body.substring(pos) : body.substring(pos, nl);
    pos = (nl < 0) ? len : nl + 1;
    line.trim();
    if (line.length() == 0) continue;

    int n = parseCsvLine(line, cols, 18);
    if (!gotHeader) {
      gotHeader = true;
      int fi = findHeaderCol(cols, n, "cam id");
      int fz = findHeaderCol(cols, n, "zone", "ward");
      int fl = findHeaderCol(cols, n, "location", "landmark");
      int fg = findHeaderCol(cols, n, "gps", "lat");
      int fip = findHeaderCol(cols, n, "ip address", "ip");
      if (fi >= 0) cId = fi;
      if (fz >= 0) cZone = fz;
      if (fl >= 0) cLoc = fl;
      if (fg >= 0) cGps = fg;
      if (fip >= 0) cIp = fip;
      continue;
    }

    String id   = (cId < n)   ? cols[cId]   : "";
    String zone = (cZone < n) ? cols[cZone] : "";
    String loc  = (cLoc < n)  ? cols[cLoc]  : "";
    String gps  = (cGps < n)  ? cols[cGps]  : "";
    String ip   = (cIp < n)   ? cols[cIp]   : "";
    sanitizeCsvField(id); sanitizeCsvField(zone); sanitizeCsvField(loc); sanitizeCsvField(ip);
    if (id.length() == 0 || (loc.length() == 0 && gps.length() == 0 && ip.length() == 0)) continue;

    double lat = 0.0, lng = 0.0;
    bool okGps = parseLatLng(gps, lat, lng);
    tmp.print(id); tmp.print(','); tmp.print(zone); tmp.print(','); tmp.print(loc); tmp.print(',');
    if (okGps) { tmp.print(String(lat, 7)); tmp.print(','); tmp.print(String(lng, 7)); } else { tmp.print(','); }
    tmp.print(','); tmp.println(ip);
    saved++;
  }
  tmp.close();

  if (saved == 0) { LittleFS.remove(CAMERAS_TMP); strlcpy(lastSheetMsg, "0 rows found", sizeof(lastSheetMsg)); return false; }
  LittleFS.remove(CAMERAS_FILE);
  LittleFS.rename(CAMERAS_TMP, CAMERAS_FILE);
  loadCameras(true);

  char nowBuf[20];
  getTimestampIST(nowBuf, sizeof(nowBuf));
  snprintf(lastSheetMsg, sizeof(lastSheetMsg), "OK (%u cams, %s)", (unsigned)numCameras, nowBuf);
  return true;
}

// ── GitHub REST Contents API ────────────────────────────────────────────────
String jsonEsc(const char* s) {
  String out;
  for (; *s; s++) {
    if (*s == '"') out += "\\\"";
    else if (*s == '\\') out += "\\\\";
    else if ((unsigned char)*s >= 0x20) out += *s;
  }
  return out;
}

String base64Encode(const String& input) {
  size_t outLen = 0;
  size_t cap = ((input.length() + 2) / 3) * 4 + 4;
  std::unique_ptr<unsigned char[]> buf(new unsigned char[cap]);
  if (mbedtls_base64_encode(buf.get(), cap, &outLen,
                            (const unsigned char*)input.c_str(), input.length()) != 0) return "";
  buf[outLen] = '\0';
  return String((const char*)buf.get());
}

String buildStatusJson() {
  char nowBuf[20];
  getTimestampIST(nowBuf, sizeof(nowBuf));

  int onlineCnt = 0, offlineCnt = 0, pendingCnt = 0, noIpCnt = 0, ipCnt = 0;
  for (size_t i = 0; i < numCameras; i++) {
    bool hasIp = strlen(cameras[i].ip) > 0;
    if (!hasIp) { noIpCnt++; continue; }
    ipCnt++;
    if (!cameras[i].known) pendingCnt++;
    else if (cameras[i].online) onlineCnt++;
    else offlineCnt++;
  }

  String j;
  j.reserve(350 + numCameras * 150);
  j += "{\"project\":\"Badvel Town Police CCTV Live Map\",\"unit\":\"Badvel Police Department\",\"updated_ist\":\"";
  j += nowBuf;
  j += " IST\",\"device\":{\"id\":\"esp32c3-ctrl-room-01\",\"fw_version\":\"";
  j += FW_VERSION;
  j += "\",\"online\":true,\"rssi\":"; j += WiFi.RSSI();
  j += ",\"ip_count\":"; j += ipCnt;
  j += ",\"alerts_active\":"; j += (cfg.alertsEnabled && strlen(cfg.ntfyTopic) > 0 ? "true" : "false");
  j += ",\"heartbeat_min\":"; j += (HEARTBEAT_INTERVAL_MS / 60000UL);
  j += "},\"summary\":{\"total\":"; j += numCameras;
  j += ",\"online\":"; j += onlineCnt;
  j += ",\"offline\":"; j += offlineCnt;
  j += ",\"pending\":"; j += pendingCnt;
  j += ",\"no_ip\":"; j += noIpCnt;
  j += "},\"cameras\":[";

  for (size_t i = 0; i < numCameras; i++) {
    if (i > 0) j += ",";
    Camera& c = cameras[i];
    bool hasIp = strlen(c.ip) > 0;
    const char* st = !hasIp ? "no_ip" : (!c.known ? "pending" : (c.online ? "online" : "offline"));
    j += "{\"id\":\""; j += jsonEsc(c.id);
    j += "\",\"zone\":\""; j += jsonEsc(c.zone);
    j += "\",\"landmark\":\""; j += jsonEsc(c.landmark);
    j += "\",\"lat\":"; if (c.hasGps) j += String(c.lat, 7); else j += "null";
    j += ",\"lng\":";   if (c.hasGps) j += String(c.lng, 7); else j += "null";
    j += ",\"has_ip\":"; j += (hasIp ? "true" : "false");
    j += ",\"status\":\""; j += st;
    j += "\",\"latency_ms\":"; if (hasIp && c.online && c.latencyMs >= 0) j += c.latencyMs; else j += "null";
    j += ",\"last_seen\":"; if (strlen(c.lastSeen) > 0) { j += "\""; j += c.lastSeen; j += "\""; } else j += "null";
    j += "}";
  }
  j += "]}";
  return j;
}

bool pushStatusToGitHub(const char* reason) {
  if (WiFi.status() != WL_CONNECTED) { strlcpy(lastGithubMsg, "no Wi-Fi", sizeof(lastGithubMsg)); return false; }
  if (strlen(cfg.ghToken) == 0)      { strlcpy(lastGithubMsg, "no token set", sizeof(lastGithubMsg)); return false; }

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(15000);

  String baseUrl = String("https://api.github.com/repos/") + cfg.ghOwner + "/" + cfg.ghRepo +
                   "/contents/" + STATUS_PATH;
  String sha = "";

  if (!http.begin(client, baseUrl + "?ref=" + cfg.ghBranch)) {
    strlcpy(lastGithubMsg, "bad GitHub URL", sizeof(lastGithubMsg)); return false;
  }
  http.addHeader("Authorization", String("Bearer ") + cfg.ghToken);
  http.addHeader("User-Agent", "BadvelCCTV-ESP32C3");
  http.addHeader("Accept", "application/vnd.github+json");
  int gcode = http.GET();
  if (gcode == 200) sha = extractJsonStr(http.getString(), "sha");
  else if (gcode != 404) { snprintf(lastGithubMsg, sizeof(lastGithubMsg), "GET sha HTTP %d", gcode); http.end(); return false; }
  http.end();

  String json = buildStatusJson();
  String b64  = base64Encode(json);
  json = "";

  String payload;
  payload.reserve(b64.length() + 260);
  payload += "{\"message\":\"chore: update CCTV status (";
  payload += reason;
  payload += ")\",\"branch\":\""; payload += cfg.ghBranch;
  payload += "\",\"content\":\""; payload += b64; payload += "\"";
  b64 = "";
  if (sha.length() > 0) { payload += ",\"sha\":\""; payload += sha; payload += "\""; }
  payload += "}";

  if (!http.begin(client, baseUrl)) { strlcpy(lastGithubMsg, "PUT begin failed", sizeof(lastGithubMsg)); return false; }
  http.addHeader("Authorization", String("Bearer ") + cfg.ghToken);
  http.addHeader("User-Agent", "BadvelCCTV-ESP32C3");
  http.addHeader("Accept", "application/vnd.github+json");
  http.addHeader("Content-Type", "application/json");
  int code = http.PUT(payload);
  if (code == 200 || code == 201) {
    snprintf(lastGithubMsg, sizeof(lastGithubMsg), "OK (HTTP %d)", code);
  } else {
    String msg = extractJsonStr(http.getString(), "message");
    if (msg.length() == 0) msg = http.errorToString(code);
    snprintf(lastGithubMsg, sizeof(lastGithubMsg), "HTTP %d %s", code, msg.c_str());
  }
  http.end();
  return (code == 200 || code == 201);
}

void pushToAppsScript() {
  if (WiFi.status() != WL_CONNECTED || strlen(cfg.scriptUrl) == 0) return;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, cfg.scriptUrl)) return;
  String body;
  body.reserve(128 + numCameras * 58);
  body += "{\"secret\":\""; body += cfg.nodeSecret; body += "\",\"updates\":[";
  bool first = true;
  for (size_t i = 0; i < numCameras; i++) {
    if (strlen(cameras[i].ip) == 0 || !cameras[i].known) continue;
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
  http.addHeader("Content-Type", "application/json");
  http.POST(body);
  http.end();
}

// ── Ping Sweep (smart grouped ntfy.sh alerts) ───────────────────────────────
bool runPingSweep(bool sendAlerts) {
  digitalWrite(STATUS_LED_PIN, LOW);
  bool stateChanged = false;
  char nowBuf[20];
  getTimestampIST(nowBuf, sizeof(nowBuf));

  int wentDown[MAX_CAMERAS];
  int cameUp[MAX_CAMERAS];
  size_t downCnt = 0, upCnt = 0;

  for (size_t i = 0; i < numCameras; i++) {
    Camera& c = cameras[i];
    if (strlen(c.ip) == 0) continue;

    int avgMs = -1;
    bool ok = pingHost(c.ip, PING_COUNT, avgMs);
    if (ok) {
      bool wasOnline = c.online, wasKnown = c.known;
      c.online = true; c.known = true; c.failStreak = 0; c.latencyMs = avgMs;
      strncpy(c.lastSeen, nowBuf, sizeof(c.lastSeen) - 1);
      c.lastSeen[sizeof(c.lastSeen) - 1] = '\0';
      if (!wasKnown || !wasOnline) {
        stateChanged = true;
        if (wasKnown && !wasOnline && upCnt < MAX_CAMERAS) cameUp[upCnt++] = (int)i;
      }
    } else {
      c.failStreak++;
      c.latencyMs = -1;
      if (!c.known) { c.known = true; c.online = false; stateChanged = true; }
      else if (c.online && c.failStreak >= FAIL_THRESHOLD) {
        c.online = false; stateChanged = true;
        if (downCnt < MAX_CAMERAS) wentDown[downCnt++] = (int)i;
      }
    }
    yield();
    if (localServerStarted) server.handleClient();
  }
  digitalWrite(STATUS_LED_PIN, HIGH);

  if (sendAlerts && (!baselineAlerted || downCnt > 0 || upCnt > 0)) {
    sendTransitionAlerts(wentDown, downCnt, cameUp, upCnt);
  }
  return stateChanged;
}

// ── Local LAN Dashboard, Alerts & OTA Pages ─────────────────────────────────
String htmlEsc(const char* s) {
  String out;
  for (; *s; s++) {
    if (*s == '<') out += "&lt;";
    else if (*s == '>') out += "&gt;";
    else if (*s == '&') out += "&amp;";
    else if (*s == '"') out += "&quot;";
    else out += *s;
  }
  return out;
}

bool checkOtaAuth() {
  if (strlen(cfg.otaPass) == 0) return true;
  return (server.arg("pass") == cfg.otaPass);
}

void handleRoot() {
  int on = 0, off = 0;
  for (size_t i = 0; i < numCameras; i++) {
    if (strlen(cameras[i].ip) == 0 || !cameras[i].known) continue;
    if (cameras[i].online) on++; else off++;
  }
  String alertState = (!cfg.alertsEnabled || strlen(cfg.ntfyTopic) == 0)
    ? String("OFF (set topic in Alerts)")
    : String("ON &middot; ") + htmlEsc(lastAlertMsg);

  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");
  server.sendContent(
    "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Badvel CCTV ESP32-C3 v" + String(FW_VERSION) + "</title><style>"
    "body{font-family:sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:14px}"
    "h2{margin:0 0 6px;font-size:18px}.meta{color:#94a3b8;font-size:12px;margin-bottom:8px;line-height:1.55}"
    ".btns{display:flex;flex-wrap:wrap;gap:8px;margin:10px 0}"
    "button,a.btn{background:#0284c7;color:#fff;border:0;border-radius:6px;padding:8px 12px;font-size:12.5px;font-weight:700;text-decoration:none;cursor:pointer}"
    "a.edit{background:#0f766e}a.alrt{background:#b45309}a.ota{background:#7c3aed}button.sync{background:#4f46e5}button.warn{background:#dc2626}"
    "table{width:100%;border-collapse:collapse;font-size:12px}td,th{padding:6px;border-bottom:1px solid #334155;text-align:left}"
    ".ok{color:#10b981;font-weight:700}.err{color:#ef4444;font-weight:700}.p{color:#f59e0b}.n{color:#94a3b8}</style></head><body>"
    "<h2>Badvel CCTV Monitor (ESP32-C3 &middot; v" + String(FW_VERSION) + ")</h2>"
  );
  server.sendContent(
    "<div class='meta'>Wi-Fi: " + htmlEsc(WiFi.SSID().c_str()) + " (" + String(WiFi.RSSI()) + " dBm) &middot; "
    "Cams: <b>" + String(numCameras) + "</b> (Online: <span class='ok'>" + String(on) + "</span> / Offline: <span class='err'>" + String(off) + "</span>) &middot; "
    "Heap: " + String(ESP.getFreeHeap() / 1024) + " KB<br>"
    "GitHub: <b>" + htmlEsc(lastGithubMsg) + "</b> &middot; Sheet CSV: <b>" + htmlEsc(lastSheetMsg) + "</b><br>"
    "ntfy Alerts: <b>" + alertState + "</b> &middot; OTA: <b>" + htmlEsc(lastOtaMsg) + "</b></div>"
  );
  server.sendContent(
    "<div class='btns'>"
    "<form method='POST' action='/ping'><button>Ping &amp; Push Now</button></form>"
    "<form method='POST' action='/sync'><button class='sync'>Sync Sheet Now</button></form>"
    "<a class='btn edit' href='/cameras'>Edit Cameras / Sheet URL</a>"
    "<a class='btn alrt' href='/alerts'>Alerts (ntfy.sh)</a>"
    "<a class='btn ota' href='/update'>OTA Update</a>"
    "<form method='POST' action='/portal'><button class='warn'>Wi-Fi Setup Portal</button></form></div>"
    "<div class='meta'>Private IPs stay inside this ESP32-C3 only &mdash; never pushed to GitHub or ntfy.sh.</div>"
    "<table><tr><th>ID</th><th>Landmark</th><th>GPS</th><th>Local IP</th><th>Status</th><th>ms</th></tr>"
  );
  for (size_t i = 0; i < numCameras; i++) {
    bool hasIp = strlen(cameras[i].ip) > 0;
    const char* cls = !hasIp ? "n" : (!cameras[i].known ? "p" : (cameras[i].online ? "ok" : "err"));
    const char* lbl = !hasIp ? "NO IP" : (!cameras[i].known ? "PENDING" : (cameras[i].online ? "ONLINE" : "OFFLINE"));
    server.sendContent(
      "<tr><td>" + htmlEsc(cameras[i].id) + "</td><td>" + htmlEsc(cameras[i].landmark) + "</td><td>" +
      (cameras[i].hasGps ? "OK" : "&mdash;") + "</td><td>" +
      (hasIp ? htmlEsc(cameras[i].ip) : String("&mdash;")) + "</td><td class='" + cls + "'>" + lbl + "</td><td>" +
      (hasIp && cameras[i].online && cameras[i].latencyMs >= 0 ? String(cameras[i].latencyMs) : String("&mdash;")) + "</td></tr>"
    );
  }
  server.sendContent("</table></body></html>");
  server.sendContent("");
}

void handleAlertsGet() {
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");
  server.sendContent(
    "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>ntfy.sh Alerts Setup</title><style>"
    "body{font-family:sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:14px;max-width:560px}"
    "label{display:block;font-size:12px;color:#cbd5e1;margin:10px 0 4px;font-weight:700}"
    "input[type=text],input[type=password],input[type=number]{width:100%;background:#1e293b;color:#f8fafc;border:1px solid #334155;border-radius:8px;padding:10px;font-size:13px;box-sizing:border-box}"
    "button,a{display:inline-block;margin-top:12px;margin-right:8px;background:#0284c7;color:#fff;border:0;border-radius:6px;padding:10px 14px;font-weight:700;text-decoration:none;cursor:pointer}"
    "button.test{background:#b45309}a.back{background:#475569}.note{color:#94a3b8;font-size:12px;line-height:1.5;margin:6px 0}</style></head><body>"
    "<h2>ntfy.sh Smart Push Alerts</h2>"
    "<p class='note'>1. Install the free <b>ntfy</b> app on Android/iPhone.<br>"
    "2. Pick a <b>hard-to-guess random topic name</b> (e.g. <code>badvel-cctv-x9k2m7p4</code>) and subscribe to it.<br>"
    "3. Save that exact topic below. Private camera IPs are <b>never</b> included in alerts.</p>"
    "<p class='note'>Last alert status: <b>" + htmlEsc(lastAlertMsg) + "</b></p>"
    "<form method='POST' action='/alerts'>"
    "<label><input type='checkbox' name='enabled' value='1'" + String(cfg.alertsEnabled ? " checked" : "") + "> Enable Push Alerts</label>"
    "<label>ntfy Topic Name</label><input type='text' name='topic' value=\"" + htmlEsc(cfg.ntfyTopic) + "\" placeholder='badvel-cctv-x9k2m7p4'>"
    "<label>ntfy Server URL</label><input type='text' name='server' value=\"" + htmlEsc(cfg.ntfyServer) + "\">"
    "<label>Optional Access Token (blank keeps saved)</label><input type='password' name='token' placeholder='tk_...'>"
    "<label>Smart Group Threshold (group outage if &ge; N cameras flip together)</label>"
    "<input type='number' name='threshold' min='2' max='60' value='" + String(cfg.groupThreshold) + "'>"
    "<button type='submit'>Save Alert Settings</button></form>"
    "<form method='POST' action='/alerts/test' style='display:inline'><button class='test' type='submit'>Send Test Alert</button></form>"
    "<a class='back' href='/'>&larr; Back</a></body></html>"
  );
  server.sendContent("");
}

void handleUpdateGet() {
  bool hasPass = strlen(cfg.otaPass) > 0;
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");
  server.sendContent(
    "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>OTA Firmware Update</title><style>"
    "body{font-family:sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:14px;max-width:560px}"
    ".box{background:#111827;border:1px solid #334155;border-radius:10px;padding:14px;margin:12px 0}"
    "label{display:block;font-size:12px;color:#cbd5e1;margin:8px 0 4px;font-weight:700}"
    "input[type=password],input[type=file]{width:100%;background:#1e293b;color:#f8fafc;border:1px solid #334155;border-radius:8px;padding:9px;font-size:13px;box-sizing:border-box}"
    "button,a{display:inline-block;margin-top:10px;margin-right:8px;background:#7c3aed;color:#fff;border:0;border-radius:6px;padding:10px 14px;font-weight:700;text-decoration:none;cursor:pointer}"
    "button.up{background:#0284c7}button.sec{background:#0f766e}a.back{background:#475569}"
    ".note{color:#94a3b8;font-size:12px;line-height:1.5;margin:4px 0 8px}"
    ".warn{color:#fde68a;font-size:12px;margin-top:6px}</style></head><body>"
    "<h2>Over-the-Air (OTA) Update</h2>"
    "<p class='note'>Current version: <b>v" + String(FW_VERSION) + "</b> &middot; Status: <b>" + htmlEsc(lastOtaMsg) + "</b><br>"
    "OTA Password: <b>" + String(hasPass ? "SET (required to update)" : "NOT SET (recommended to set below)") + "</b></p>"
    "<div class='box'><h3>1. One-Click Update from GitHub</h3>"
    "<p class='note'>Checks <code>" + htmlEsc(cfg.ghOwner) + "/" + htmlEsc(cfg.ghRepo) + "/firmware/ota_c3.json</code>, verifies MD5, flashes standby slot, and reboots.</p>"
    "<form method='POST' action='/update/github'>"
    + String(hasPass ? "<label>OTA Password</label><input type='password' name='pass' required>" : "") +
    "<button type='submit'>Check &amp; Update from GitHub</button></form></div>"
    "<div class='box'><h3>2. Manual .bin Upload (LAN)</h3>"
    "<p class='note'>Upload the <b>OTA app-only .bin</b> (<code>badvel_cctv_ping_c3_app.bin</code>), NOT the 4 MB merged USB image.</p>"
    "<form method='POST' action='/update/upload' enctype='multipart/form-data'>"
    + String(hasPass ? "<label>OTA Password</label><input type='password' name='pass' required>" : "") +
    "<label>Firmware File (.bin)</label><input type='file' name='firmware' accept='.bin' required>"
    "<button class='up' type='submit'>Upload &amp; Flash</button></form></div>"
    "<div class='box'><h3>3. Protect OTA with a Password</h3>"
    "<form method='POST' action='/update/pass'>"
    + String(hasPass ? "<label>Current OTA Password</label><input type='password' name='pass' required>" : "") +
    "<label>New OTA Password (blank disables)</label><input type='password' name='newpass' placeholder='Choose a strong password'>"
    "<button class='sec' type='submit'>Save OTA Password</button></form></div>"
    "<p class='warn'>Dual-slot safe: if Wi-Fi drops mid-update, your current working firmware stays intact.</p>"
    "<a class='back' href='/'>&larr; Back</a></body></html>"
  );
  server.sendContent("");
}

void handleCamerasGet() {
  String csv = readCamerasCsv();
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");
  server.sendContent(
    "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Sheet URL & Cameras</title><style>"
    "body{font-family:sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:14px}"
    "input[type=text]{width:100%;background:#1e293b;color:#f8fafc;border:1px solid #334155;border-radius:8px;padding:10px;font-size:12px;box-sizing:border-box;margin-bottom:8px}"
    "textarea{width:100%;height:320px;background:#1e293b;color:#f8fafc;border:1px solid #334155;border-radius:8px;padding:10px;font-family:monospace;font-size:12px;box-sizing:border-box}"
    "button,a{display:inline-block;margin-top:8px;margin-right:8px;background:#0284c7;color:#fff;border:0;border-radius:6px;padding:9px 14px;font-weight:700;text-decoration:none;cursor:pointer}"
    "button.sync{background:#4f46e5}a.back{background:#475569}.note{color:#94a3b8;font-size:12px;margin:4px 0 8px}"
    "hr{border:0;border-top:1px solid #334155;margin:18px 0}</style></head><body>"
    "<h2>1. Google Sheet CSV Auto-Sync</h2>"
    "<p class='note'>Paste your published single-tab CSV URL (or Apps Script doGet CSV URL). Auto-syncs every 30 min (up to 100 cameras).</p>"
    "<form method='POST' action='/csvurl'><input type='text' name='csvUrl' value=\"" + htmlEsc(cfg.csvUrl) +
    "\" placeholder='https://docs.google.com/spreadsheets/d/e/.../pub?...&output=csv'>"
    "<button class='sync' type='submit'>Save URL &amp; Sync Now</button></form><hr>"
    "<h2>2. Manual Camera List (Fallback)</h2>"
    "<p class='note'>One per line (max 100): <code>CamID,Zone,Landmark,Lat,Lng,PrivateIP</code></p>"
    "<form method='POST' action='/cameras'><textarea name='csv'>" + htmlEsc(csv.c_str()) +
    "</textarea><br><button type='submit'>Save Manual List &amp; Ping</button><a class='back' href='/'>&larr; Back</a></form></body></html>"
  );
  server.sendContent("");
}

void triggerSheetPingPush() {
  if (syncCamerasFromSheet()) {
    lastSheetSyncMs = millis();
    runPingSweep(true);
    if (pushStatusToGitHub("sheet-sync")) { firstPushDone = true; lastHeartbeatMs = millis(); }
    pushToAppsScript();
    lastPingMs = millis();
  }
}

void startLocalServer() {
  if (localServerStarted) return;
  server.on("/", HTTP_GET, handleRoot);
  server.on("/update", HTTP_GET, handleUpdateGet);
  server.on("/update/pass", HTTP_POST, []() {
    if (!checkOtaAuth()) { server.send(403, "text/plain", "Wrong current OTA password."); return; }
    String np = server.arg("newpass"); np.trim();
    strlcpy(cfg.otaPass, np.c_str(), sizeof(cfg.otaPass));
    saveConfig();
    strlcpy(lastOtaMsg, strlen(cfg.otaPass) > 0 ? "OTA password saved" : "OTA password cleared", sizeof(lastOtaMsg));
    server.sendHeader("Location", "/update");
    server.send(303, "text/plain", "Saved");
  });
  server.on("/update/github", HTTP_POST, []() {
    if (!checkOtaAuth()) { server.send(403, "text/plain", "Wrong OTA password."); return; }
    bool started = performGithubOta(false);
    String body = "<body style='background:#0f172a;color:#fff;font-family:sans-serif;padding:24px'><h3>" +
                  htmlEsc(lastOtaMsg) + "</h3>" +
                  (started ? "<p>Rebooting in 1 second&hellip; refresh in ~15 seconds.</p>" : "<p><a style='color:#38bdf8' href='/update'>&larr; Back</a></p>") +
                  "</body>";
    server.send(200, "text/html; charset=utf-8", body);
  });
  server.on("/update/upload", HTTP_POST,
    []() {
      if (!otaAuthOk) { server.send(403, "text/plain", "Wrong OTA password."); return; }
      bool ok = otaUploadOk && !Update.hasError();
      String body = "<body style='background:#0f172a;color:#fff;font-family:sans-serif;padding:24px'><h3>" +
                    htmlEsc(lastOtaMsg) + "</h3>" +
                    (ok ? "<p>Rebooting now&hellip; refresh in ~15 seconds.</p>" : "<p><a style='color:#38bdf8' href='/update'>&larr; Back</a></p>") +
                    "</body>";
      server.send(200, "text/html; charset=utf-8", body);
      if (ok) { pendingReboot = true; rebootAtMs = millis() + 1000; }
    },
    []() {
      HTTPUpload& u = server.upload();
      if (u.status == UPLOAD_FILE_START) {
        otaUploadOk = false;
        otaAuthOk = checkOtaAuth();
        if (!otaAuthOk) { strlcpy(lastOtaMsg, "unauthorized OTA upload", sizeof(lastOtaMsg)); return; }
        digitalWrite(STATUS_LED_PIN, LOW);
        if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
          snprintf(lastOtaMsg, sizeof(lastOtaMsg), "Update.begin err %u", Update.getError());
        }
      } else if (u.status == UPLOAD_FILE_WRITE && otaAuthOk) {
        if (Update.write(u.buf, u.currentSize) != u.currentSize) {
          snprintf(lastOtaMsg, sizeof(lastOtaMsg), "Write err %u", Update.getError());
        }
      } else if (u.status == UPLOAD_FILE_END && otaAuthOk) {
        if (Update.end(true)) {
          otaUploadOk = true;
          snprintf(lastOtaMsg, sizeof(lastOtaMsg), "Upload OK (%u B) — rebooting!", (unsigned)u.totalSize);
        } else {
          snprintf(lastOtaMsg, sizeof(lastOtaMsg), "Update.end err %u", Update.getError());
        }
        digitalWrite(STATUS_LED_PIN, HIGH);
      } else if (u.status == UPLOAD_FILE_ABORTED && otaAuthOk) {
        Update.abort();
        digitalWrite(STATUS_LED_PIN, HIGH);
        strlcpy(lastOtaMsg, "Upload aborted", sizeof(lastOtaMsg));
      }
    }
  );
  server.on("/alerts", HTTP_GET, handleAlertsGet);
  server.on("/alerts", HTTP_POST, []() {
    cfg.alertsEnabled = (server.arg("enabled") == "1");
    String t = server.arg("topic"); t.trim();
    String s = server.arg("server"); s.trim();
    String tok = server.arg("token"); tok.trim();
    int thr = server.arg("threshold").toInt();
    strlcpy(cfg.ntfyTopic, t.c_str(), sizeof(cfg.ntfyTopic));
    if (s.length() > 0) strlcpy(cfg.ntfyServer, s.c_str(), sizeof(cfg.ntfyServer));
    if (tok.length() > 0) strlcpy(cfg.ntfyToken, tok.c_str(), sizeof(cfg.ntfyToken));
    cfg.groupThreshold = (thr >= 2 && thr <= 60) ? (uint8_t)thr : 5;
    saveConfig();
    server.sendHeader("Location", "/alerts");
    server.send(303, "text/plain", "Saved");
  });
  server.on("/alerts/test", HTTP_POST, []() {
    char nowBuf[20];
    getTimestampIST(nowBuf, sizeof(nowBuf));
    int on = 0, off = 0;
    for (size_t i = 0; i < numCameras; i++) {
      if (strlen(cameras[i].ip) == 0 || !cameras[i].known) continue;
      if (cameras[i].online) on++; else off++;
    }
    String body = "Test alert from Badvel Police CCTV ESP32-C3 v" + String(FW_VERSION) + " (" + String(nowBuf) + " IST)\n" +
                  "Cameras: " + String(numCameras) + " (" + String(on) + " Online / " + String(off) + " Offline)\n" +
                  "Smart grouping threshold: " + String(cfg.groupThreshold) + " cameras.";
    sendNtfy("CCTV Test Alert OK", "default", "bell,camera", body);
    server.sendHeader("Location", "/alerts");
    server.send(303, "text/plain", "Test sent");
  });
  server.on("/cameras", HTTP_GET, handleCamerasGet);
  server.on("/csvurl", HTTP_POST, []() {
    String u = server.arg("csvUrl"); u.trim();
    strlcpy(cfg.csvUrl, u.c_str(), sizeof(cfg.csvUrl));
    saveConfig();
    server.sendHeader("Location", "/");
    server.send(303, "text/plain", "Syncing...");
    triggerSheetPingPush();
  });
  server.on("/cameras", HTTP_POST, []() {
    String csv = server.arg("csv");
    csv.replace("\r\n", "\n"); csv.replace("\r", "\n");
    File f = LittleFS.open(CAMERAS_FILE, "w");
    if (f) { f.print(csv); if (!csv.endsWith("\n")) f.print("\n"); f.close(); }
    loadCameras(true);
    server.sendHeader("Location", "/");
    server.send(303, "text/plain", "Saved");
    runPingSweep(true);
    pushStatusToGitHub("cameras-updated");
    pushToAppsScript();
    lastPingMs = millis(); lastHeartbeatMs = millis();
  });
  server.on("/sync", HTTP_POST, []() {
    server.sendHeader("Location", "/");
    server.send(303, "text/plain", "Syncing...");
    triggerSheetPingPush();
  });
  server.on("/ping", HTTP_POST, []() {
    server.sendHeader("Location", "/");
    server.send(303, "text/plain", "Pinging...");
    runPingSweep(true);
    pushStatusToGitHub("manual");
    pushToAppsScript();
    lastPingMs = millis(); lastHeartbeatMs = millis();
  });
  server.on("/portal", HTTP_POST, []() {
    server.send(200, "text/html; charset=utf-8",
      "<body style='background:#0f172a;color:#fff;font-family:sans-serif;padding:24px'>"
      "<h3>Rebooting into Setup Portal&hellip;</h3>"
      "<p>Connect to Wi-Fi <b>" + String(PORTAL_AP_SSID) + "</b> and open <b>http://192.168.4.1</b>.</p></body>");
    delay(400);
    requestPortalReboot();
  });
  server.begin();
  localServerStarted = true;
}

void checkPortalButton() {
  if (digitalRead(PORTAL_BUTTON_PIN) == LOW) {
    if (btnPressStartMs == 0) btnPressStartMs = millis();
    else if (millis() - btnPressStartMs >= BUTTON_HOLD_PORTAL_MS) requestPortalReboot();
  } else {
    btnPressStartMs = 0;
  }
}

void maintainWiFi() {
  if (WiFi.status() == WL_CONNECTED) { wifiLostSinceMs = 0; return; }
  unsigned long now = millis();
  if (wifiLostSinceMs == 0) wifiLostSinceMs = now;
  if (now - lastWifiRetryMs >= WIFI_RETRY_INTERVAL_MS) { lastWifiRetryMs = now; WiFi.reconnect(); }
  if (now - wifiLostSinceMs >= WIFI_OUTAGE_PORTAL_MS) requestPortalReboot();
}

void setup() {
  Serial.begin(115200);
  pinMode(PORTAL_BUTTON_PIN, INPUT_PULLUP);
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, HIGH);
  delay(400);
  Serial.printf("\n=== Badvel Police CCTV ESP32-C3 v%s (Alerts + OTA) ===\n", FW_VERSION);

  if (!LittleFS.begin(true)) Serial.println("[FS] LittleFS mount failed!");
  loadConfig();
  loadCameras(false);

  bool forcePortal = false;
  if (LittleFS.exists(PORTAL_FLAG)) { LittleFS.remove(PORTAL_FLAG); forcePortal = true; }

  launchWiFiPortal(forcePortal);
  syncTimeIST();
  startLocalServer();
}

void loop() {
  if (pendingReboot && millis() >= rebootAtMs) ESP.restart();
  checkPortalButton();
  maintainWiFi();
  if (localServerStarted) server.handleClient();

  unsigned long now = millis();
  if (WiFi.status() == WL_CONNECTED && !pendingReboot) {
    if (strlen(cfg.csvUrl) > 0 && (!firstSheetTried || now - lastSheetSyncMs >= SHEET_SYNC_INTERVAL_MS)) {
      firstSheetTried = true;
      lastSheetSyncMs = now;
      if (syncCamerasFromSheet()) {
        runPingSweep(true);
        if (pushStatusToGitHub("sheet-sync")) { firstPushDone = true; lastHeartbeatMs = now; }
        pushToAppsScript();
        lastPingMs = now;
        return;
      }
    }

    if (!firstPushDone || now - lastPingMs >= PING_INTERVAL_MS) {
      lastPingMs = now;
      bool changed = runPingSweep(true);
      if (!firstPushDone || changed || (now - lastHeartbeatMs >= HEARTBEAT_INTERVAL_MS)) {
        const char* reason = !firstPushDone ? "initial" : (changed ? "status-change" : "heartbeat");
        if (pushStatusToGitHub(reason)) { firstPushDone = true; lastHeartbeatMs = now; }
        pushToAppsScript();
      }
    }
  }
  delay(20);
}
