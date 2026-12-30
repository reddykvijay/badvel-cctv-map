/*
 * Badvel Town Police CCTV — Generic NodeMCU v3 (ESP8266) Firmware v1.0.3
 * ----------------------------------------------------------------------
 * ZERO secrets, ZERO Sheet URLs, and ZERO private camera IPs baked in!
 *
 * Features:
 *   1. Wi-Fi Captive & Reconnection Portal (WiFiManager):
 *        - Hotspot: Badvel-CCTV-Setup (password: badvelcctv) -> http://192.168.4.1
 *        - Stores Wi-Fi, GitHub PAT, Repo, Branch, Sheet CSV URL, Apps Script URL
 *          in LittleFS (/config.cfg).
 *        - 3-min portal timeout auto-reboots (power-outage safe).
 *        - Hold built-in FLASH button (D3/GPIO0) 3s anytime to reopen portal.
 *   2. Google Sheet CSV Auto-Sync (RFC-4180 quoted fields + HTTPS redirects + chunked):
 *        - Paste your published single-tab CSV URL (or private Apps Script doGet CSV URL)
 *          in the portal OR at http://<nodemcu-ip>/cameras.
 *        - Dynamically maps columns by header: Cam ID, Zone, Location/Landmark, GPS, IP.
 *        - Handles quoted "lat, lng" commas AND cameras with blank GPS (still pings them!).
 *        - Auto-syncs on boot + every 30 min + via "Sync Sheet Now" button.
 *        - Preserves live ping status when a camera ID + IP are unchanged.
 *   3. Ultra-Low-RAM Design for up to 60 cameras:
 *        - BearSSL setBufferSizes(4096, 1024) + streaming Base64 GitHub PUT
 *        - Chunked HTML response on local LAN dashboard (http://<nodemcu-ip>/)
 *        - Escapes JSON strings cleanly so quotes/backslashes in landmarks never break JSON.
 */

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <ESP8266WebServer.h>
#include <ESP8266Ping.h>
#include <WiFiManager.h>
#include <LittleFS.h>
#include <time.h>

// ── Constants & Pins ────────────────────────────────────────────────────────
const char* PORTAL_AP_SSID     = "Badvel-CCTV-Setup";
const char* PORTAL_AP_PASSWORD = "badvelcctv";
const char* STATUS_PATH        = "status.json";
const char* CONFIG_FILE        = "/config.cfg";
const char* CAMERAS_FILE       = "/cameras.csv";
const char* CAMERAS_TMP        = "/cameras.tmp";
const char* PORTAL_FLAG        = "/open_portal";

const uint8_t PORTAL_BUTTON_PIN = 0;   // Built-in FLASH button (GPIO0/D3, active LOW)
const uint8_t STATUS_LED_PIN    = 2;   // Built-in blue LED (active LOW)

const unsigned long PING_INTERVAL_MS       = 60UL * 1000UL;
const unsigned long HEARTBEAT_INTERVAL_MS  = 15UL * 60UL * 1000UL;
const unsigned long SHEET_SYNC_INTERVAL_MS = 30UL * 60UL * 1000UL;
const unsigned long WIFI_RETRY_INTERVAL_MS = 30UL * 1000UL;
const unsigned long WIFI_OUTAGE_PORTAL_MS  = 5UL * 60UL * 1000UL;
const unsigned long PORTAL_TIMEOUT_SEC     = 180;
const unsigned long BUTTON_HOLD_PORTAL_MS  = 3000;
const uint8_t       FAIL_THRESHOLD         = 2;
const uint8_t       PING_COUNT             = 2;
const size_t        MAX_CAMERAS            = 60;

// ── Seeded Default Locations (ZERO private IPs) ─────────────────────────────
const char DEFAULT_CAMERAS_CSV[] PROGMEM =
  "BVL-CAM-01,Mydukuru Road,Near TTD,14.7396402,79.0596630,\n"
  "BVL-CAM-02,Mydukuru Road,Near TTD,14.7396402,79.0596631,\n";

// ── Runtime Config (persisted in LittleFS /config.cfg) ──────────────────────
struct AppConfig {
  char ghToken[160];
  char ghOwner[40];
  char ghRepo[56];
  char ghBranch[24];
  char csvUrl[240];
  char scriptUrl[180];
  char nodeSecret[48];
};
AppConfig cfg;

struct Camera {
  char    id[14];
  char    zone[24];
  char    landmark[28];
  double  lat;
  double  lng;
  bool    hasGps;
  char    ip[16];     // PRIVATE — stays strictly inside LittleFS / NodeMCU RAM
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

ESP8266WebServer server(80);
bool localServerStarted = false;

unsigned long lastPingMs      = 0;
unsigned long lastHeartbeatMs = 0;
unsigned long lastSheetSyncMs = 0;
unsigned long lastWifiRetryMs = 0;
unsigned long wifiLostSinceMs = 0;
unsigned long btnPressStartMs = 0;
char          lastGithubMsg[96] = "not pushed yet";
char          lastSheetMsg[96]  = "not synced yet";
bool          firstPushDone   = false;
bool          firstSheetTried = false;

// ── LittleFS Config Helpers ─────────────────────────────────────────────────
void loadConfig() {
  cfg.ghToken[0] = '\0';
  strlcpy(cfg.ghOwner,  "reddykvijay",     sizeof(cfg.ghOwner));
  strlcpy(cfg.ghRepo,   "badvel-cctv-map", sizeof(cfg.ghRepo));
  strlcpy(cfg.ghBranch, "main",            sizeof(cfg.ghBranch));
  cfg.csvUrl[0]     = '\0';
  cfg.scriptUrl[0]  = '\0';
  cfg.nodeSecret[0] = '\0';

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
    else if (k == "csvUrl")                     strlcpy(cfg.csvUrl, v.c_str(), sizeof(cfg.csvUrl));
    else if (k == "scriptUrl")                  strlcpy(cfg.scriptUrl, v.c_str(), sizeof(cfg.scriptUrl));
    else if (k == "nodeSecret")                 strlcpy(cfg.nodeSecret, v.c_str(), sizeof(cfg.nodeSecret));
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
  f.close();
}

// ── RFC-4180 CSV Field Parser (handles quoted "lat, lng" commas!) ───────────
int parseCsvLine(const String& line, String* out, int maxCols) {
  int col = 0;
  size_t i = 0, len = line.length();
  while (col < maxCols) {
    String field;
    if (i < len && line[i] == '"') {
      i++; // skip opening quote
      while (i < len) {
        if (line[i] == '"') {
          if (i + 1 < len && line[i + 1] == '"') {
            field += '"';
            i += 2;
          } else {
            i++; // closing quote
            break;
          }
        } else {
          field += line[i++];
        }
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
    } else {
      break;
    }
  }
  return col;
}

void sanitizeCsvField(String& s) {
  s.replace(",", " ");
  s.replace("\r", "");
  s.replace("\n", "");
  s.replace("\"", "");
  s.trim();
}

bool parseLatLng(const String& s, double& lat, double& lng) {
  int comma = s.indexOf(',');
  if (comma < 0) return false;
  String a = s.substring(0, comma); a.trim();
  String b = s.substring(comma + 1); b.trim();
  if (a.length() == 0 || b.length() == 0) return false;
  lat = a.toDouble();
  lng = b.toDouble();
  if (lat == 0.0 && lng == 0.0) return false;
  if (lat < -90.0 || lat > 90.0 || lng < -180.0 || lng > 180.0) return false;
  return true;
}

int findHeaderCol(const String* cols, int n, const char* p1, const char* p2 = nullptr) {
  for (int i = 0; i < n; i++) {
    String h = cols[i];
    h.toLowerCase();
    if (h.indexOf(p1) >= 0) return i;
    if (p2 && h.indexOf(p2) >= 0) return i;
  }
  return -1;
}

// ── Camera Storage (LittleFS /cameras.csv: compact id,zone,landmark,lat,lng,ip) ─
void ensureSeedCameras() {
  if (LittleFS.exists(CAMERAS_FILE)) return;
  File f = LittleFS.open(CAMERAS_FILE, "w");
  if (!f) return;
  f.print(FPSTR(DEFAULT_CAMERAS_CSV));
  f.close();
}

int findExistingCam(const Camera* oldArr, size_t oldCount, const char* id, const char* ip) {
  for (size_t i = 0; i < oldCount; i++) {
    if (strcmp(oldArr[i].id, id) == 0 && strcmp(oldArr[i].ip, ip) == 0) return (int)i;
  }
  return -1;
}

void loadCameras(bool preserveState = false) {
  ensureSeedCameras();
  // Snapshot previous state compactly only when preserving across Sheet sync
  struct PrevState { char id[14]; char ip[16]; bool online; bool known; uint8_t failStreak; int16_t latencyMs; char lastSeen[18]; };
  std::unique_ptr<PrevState[]> prev;
  size_t prevCount = 0;
  if (preserveState && numCameras > 0) {
    prev.reset(new PrevState[numCameras]);
    prevCount = numCameras;
    for (size_t i = 0; i < numCameras; i++) {
      strlcpy(prev[i].id, cameras[i].id, sizeof(prev[i].id));
      strlcpy(prev[i].ip, cameras[i].ip, sizeof(prev[i].ip));
      prev[i].online = cameras[i].online;
      prev[i].known = cameras[i].known;
      prev[i].failStreak = cameras[i].failStreak;
      prev[i].latencyMs = cameras[i].latencyMs;
      strlcpy(prev[i].lastSeen, cameras[i].lastSeen, sizeof(prev[i].lastSeen));
    }
  }

  numCameras = 0;
  File f = LittleFS.open(CAMERAS_FILE, "r");
  if (!f) return;

  String cols[8];
  while (f.available() && numCameras < MAX_CAMERAS) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0 || line.startsWith("#")) continue;
    int n = parseCsvLine(line, cols, 6);
    if (n < 5 || cols[0].length() == 0) continue;

    Camera& c = cameras[numCameras++];
    strlcpy(c.id, cols[0].c_str(), sizeof(c.id));
    strlcpy(c.zone, cols[1].c_str(), sizeof(c.zone));
    strlcpy(c.landmark, cols[2].c_str(), sizeof(c.landmark));
    if (cols[3].length() > 0 && cols[4].length() > 0) {
      c.lat = cols[3].toDouble();
      c.lng = cols[4].toDouble();
      c.hasGps = !(c.lat == 0.0 && c.lng == 0.0);
    } else {
      c.lat = 0.0; c.lng = 0.0; c.hasGps = false;
    }
    strlcpy(c.ip, (n >= 6) ? cols[5].c_str() : "", sizeof(c.ip));
    c.online = false; c.known = false; c.failStreak = 0; c.latencyMs = -1; c.lastSeen[0] = '\0';

    if (prev && prevCount > 0) {
      for (size_t k = 0; k < prevCount; k++) {
        if (strcmp(prev[k].id, c.id) == 0 && strcmp(prev[k].ip, c.ip) == 0) {
          c.online = prev[k].online;
          c.known = prev[k].known;
          c.failStreak = prev[k].failStreak;
          c.latencyMs = prev[k].latencyMs;
          strlcpy(c.lastSeen, prev[k].lastSeen, sizeof(c.lastSeen));
          break;
        }
      }
    }
  }
  f.close();
  Serial.printf("[FS] Loaded %u cameras.\n", (unsigned)numCameras);
}

String readCamerasCsv() {
  if (!LittleFS.exists(CAMERAS_FILE)) return "";
  File f = LittleFS.open(CAMERAS_FILE, "r");
  if (!f) return "";
  String s = f.readString();
  f.close();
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
  wm.setTitle("Badvel Police CCTV Setup");
  wm.setConfigPortalTimeout(PORTAL_TIMEOUT_SEC);
  wm.setConnectTimeout(25);
  wm.setBreakAfterConfig(true);
  wm.setSaveConfigCallback(saveConfigCallback);
  wm.setClass("invert");

  WiFiManagerParameter p_header("<hr><h3>GitHub &amp; Sheet Sync Settings</h3>");
  WiFiManagerParameter p_token("ghtoken", "GitHub Token (blank = keep saved)", "", sizeof(cfg.ghToken) - 1, "type=\"password\" placeholder=\"github_pat_...\"");
  WiFiManagerParameter p_owner("ghowner", "GitHub Owner", cfg.ghOwner, sizeof(cfg.ghOwner) - 1);
  WiFiManagerParameter p_repo("ghrepo", "GitHub Repo", cfg.ghRepo, sizeof(cfg.ghRepo) - 1);
  WiFiManagerParameter p_branch("ghbranch", "GitHub Branch", cfg.ghBranch, sizeof(cfg.ghBranch) - 1);
  WiFiManagerParameter p_csv("csvurl", "Google Sheet CSV URL (optional)", cfg.csvUrl, sizeof(cfg.csvUrl) - 1, "placeholder=\"https://docs.google.com/...output=csv\"");
  WiFiManagerParameter p_script("scripturl", "Apps Script URL (optional)", cfg.scriptUrl, sizeof(cfg.scriptUrl) - 1);
  WiFiManagerParameter p_secret("nodesecret", "Apps Script Secret (optional)", cfg.nodeSecret, sizeof(cfg.nodeSecret) - 1, "type=\"password\"");

  wm.addParameter(&p_header);
  wm.addParameter(&p_token);
  wm.addParameter(&p_owner);
  wm.addParameter(&p_repo);
  wm.addParameter(&p_branch);
  wm.addParameter(&p_csv);
  wm.addParameter(&p_script);
  wm.addParameter(&p_secret);

  bool connected = forcePortal
    ? wm.startConfigPortal(PORTAL_AP_SSID, PORTAL_AP_PASSWORD)
    : wm.autoConnect(PORTAL_AP_SSID, PORTAL_AP_PASSWORD);

  if (shouldSaveConfig) {
    if (strlen(p_token.getValue()) > 0)  strlcpy(cfg.ghToken, p_token.getValue(), sizeof(cfg.ghToken));
    if (strlen(p_owner.getValue()) > 0)  strlcpy(cfg.ghOwner, p_owner.getValue(), sizeof(cfg.ghOwner));
    if (strlen(p_repo.getValue()) > 0)   strlcpy(cfg.ghRepo, p_repo.getValue(), sizeof(cfg.ghRepo));
    if (strlen(p_branch.getValue()) > 0) strlcpy(cfg.ghBranch, p_branch.getValue(), sizeof(cfg.ghBranch));
    strlcpy(cfg.csvUrl, p_csv.getValue(), sizeof(cfg.csvUrl));
    strlcpy(cfg.scriptUrl, p_script.getValue(), sizeof(cfg.scriptUrl));
    if (strlen(p_secret.getValue()) > 0) strlcpy(cfg.nodeSecret, p_secret.getValue(), sizeof(cfg.nodeSecret));
    saveConfig();
    shouldSaveConfig = false;
  }

  digitalWrite(STATUS_LED_PIN, HIGH);
  if (!connected) {
    Serial.println("[Portal] Timeout — rebooting to retry saved Wi-Fi.");
    delay(400);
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
  for (int i = 0; now < 1700000000 && i < 20; i++) {
    delay(250);
    now = time(nullptr);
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

// ── Google Sheet CSV Fetcher (HTTPS redirects + chunked decoding + LittleFS) ─
bool splitHttpsUrl(const String& url, String& host, String& path) {
  int start = 0;
  if (url.startsWith("https://")) start = 8;
  else if (url.startsWith("http://")) start = 7;
  else return false;
  int slash = url.indexOf('/', start);
  if (slash < 0) {
    host = url.substring(start);
    path = "/";
  } else {
    host = url.substring(start, slash);
    path = url.substring(slash);
  }
  return host.length() > 0;
}

bool readNextBodyLine(WiFiClient& client, bool chunked, long& chunkRemaining, String& lineOut) {
  lineOut = "";
  while (true) {
    if (chunked && chunkRemaining <= 0) {
      // Read chunk-size line
      String sz = "";
      unsigned long t0 = millis();
      while (sz.length() == 0) {
        if (!client.available() && !client.connected()) return false;
        if (millis() - t0 > 10000) return false;
        if (!client.available()) { delay(5); yield(); continue; }
        sz = client.readStringUntil('\n');
        sz.trim();
      }
      int semi = sz.indexOf(';');
      if (semi >= 0) sz = sz.substring(0, semi);
      chunkRemaining = strtol(sz.c_str(), nullptr, 16);
      if (chunkRemaining <= 0) return false; // terminating 0 chunk
    }

    unsigned long t0 = millis();
    while (!client.available()) {
      if (!client.connected()) return (lineOut.length() > 0);
      if (millis() - t0 > 10000) return (lineOut.length() > 0);
      delay(5);
      yield();
    }

    char ch = (char)client.read();
    if (chunked) chunkRemaining--;
    if (ch == '\r') continue;
    if (ch == '\n') return true;
    if (lineOut.length() < 420) lineOut += ch;
  }
}

// Reads one HTTP header line into fixed buffer (discards excess bytes safely -> 0 heap!)
bool readHeaderLine(WiFiClient& client, char* buf, size_t bufLen, unsigned long timeoutMs = 10000) {
  size_t i = 0;
  unsigned long t0 = millis();
  while (true) {
    while (!client.available()) {
      if (!client.connected()) { buf[i] = '\0'; return i > 0; }
      if (millis() - t0 > timeoutMs) { buf[i] = '\0'; return i > 0; }
      delay(5);
      yield();
    }
    char c = (char)client.read();
    if (c == '\r') continue;
    if (c == '\n') { buf[i] = '\0'; return true; }
    if (i + 1 < bufLen) buf[i++] = c;
  }
}

bool syncCamerasFromSheet() {
  if (WiFi.status() != WL_CONNECTED) {
    strlcpy(lastSheetMsg, "no Wi-Fi", sizeof(lastSheetMsg));
    return false;
  }
  if (strlen(cfg.csvUrl) == 0) {
    strlcpy(lastSheetMsg, "no CSV URL set", sizeof(lastSheetMsg));
    return false;
  }

  Serial.printf("[Sheet] Syncing CSV (heap=%u, maxBlk=%u)...\n",
                ESP.getFreeHeap(), ESP.getMaxFreeBlockSize());
  String url = cfg.csvUrl;
  BearSSL::WiFiClientSecure client;
  client.setInsecure();
  // Google's googleusercontent.com sends a ~7 KB header block (5.7 KB reporting-endpoints).
  // Use 16 KB RX (fits full TLS record) + tiny 512 B TX; freed as soon as this function returns!
  client.setBufferSizes(16384, 512);
  client.setTimeout(15000);

  bool chunked = false;
  int httpCode = 0;
  int lastHop = 0;
  char hdr[512];

  // Follow up to 4 HTTPS redirects (Google Sheets redirects to googleusercontent.com)
  for (int hop = 0; hop < 5; hop++) {
    lastHop = hop + 1;
    String host, path;
    if (!splitHttpsUrl(url, host, path)) {
      strlcpy(lastSheetMsg, "bad CSV URL", sizeof(lastSheetMsg));
      return false;
    }
    client.stop();
    if (!client.connect(host.c_str(), 443)) {
      char err[64];
      int sslErr = client.getLastSSLError(err, sizeof(err));
      snprintf(lastSheetMsg, sizeof(lastSheetMsg), "H%d TLS %d (blk %u): %.35s",
               lastHop, sslErr, ESP.getMaxFreeBlockSize(), err);
      Serial.printf("[Sheet] %s\n", lastSheetMsg);
      return false;
    }
    client.print(F("GET "));
    client.print(path);
    client.print(F(" HTTP/1.1\r\nHost: "));
    client.print(host);
    client.print(F("\r\nUser-Agent: BadvelCCTV-NodeMCU-v3\r\n"
                   "Accept-Encoding: identity\r\n"
                   "Connection: close\r\n\r\n"));

    unsigned long t0 = millis();
    while (!client.available() && client.connected() && millis() - t0 < 12000) {
      delay(10);
      yield();
    }
    if (!readHeaderLine(client, hdr, sizeof(hdr))) {
      char err[48];
      int sslErr = client.getLastSSLError(err, sizeof(err));
      snprintf(lastSheetMsg, sizeof(lastSheetMsg), "H%d empty (TLS %d, blk %u)",
               lastHop, sslErr, ESP.getMaxFreeBlockSize());
      Serial.printf("[Sheet] %s\n", lastSheetMsg);
      client.stop();
      return false;
    }
    char* sp = strchr(hdr, ' ');
    httpCode = sp ? atoi(sp + 1) : -1;

    String location = "";
    chunked = false;
    while (readHeaderLine(client, hdr, sizeof(hdr))) {
      if (hdr[0] == '\0') break;
      if (strncasecmp(hdr, "location:", 9) == 0) {
        char* p = hdr + 9;
        while (*p == ' ' || *p == '\t') p++;
        location = p;
      } else if (strncasecmp(hdr, "transfer-encoding:", 18) == 0) {
        if (strcasestr(hdr + 18, "chunked") != nullptr) chunked = true;
      }
    }

    if (httpCode >= 300 && httpCode < 400 && location.length() > 0) {
      if (location.startsWith("/")) {
        url = String("https://") + host + location;
      } else {
        url = location;
      }
      Serial.printf("[Sheet] H%d redirect %d\n", lastHop, httpCode);
      continue;
    }
    break;
  }

  if (httpCode != 200) {
    client.stop();
    snprintf(lastSheetMsg, sizeof(lastSheetMsg), "H%d HTTP %d (blk %u)",
             lastHop, httpCode, ESP.getMaxFreeBlockSize());
    Serial.printf("[Sheet] Failed: %s\n", lastSheetMsg);
    return false;
  }

  File tmp = LittleFS.open(CAMERAS_TMP, "w");
  if (!tmp) {
    client.stop();
    strlcpy(lastSheetMsg, "FS write err", sizeof(lastSheetMsg));
    return false;
  }

  long chunkRem = 0;
  String line;
  String cols[16];
  bool gotHeader = false;
  int cId = 0, cZone = 1, cLoc = 2, cGps = 3, cIp = 5;
  size_t saved = 0;

  while (readNextBodyLine(client, chunked, chunkRem, line) && saved < MAX_CAMERAS) {
    if (line.length() == 0) continue;
    int n = parseCsvLine(line, cols, 16);
    if (!gotHeader) {
      gotHeader = true;
      int fi = findHeaderCol(cols, n, "cam id");
      if (fi >= 0) cId = fi;
      int fz = findHeaderCol(cols, n, "zone", "ward");
      if (fz >= 0) cZone = fz;
      int fl = findHeaderCol(cols, n, "location", "landmark");
      if (fl >= 0) cLoc = fl;
      int fg = findHeaderCol(cols, n, "gps", "lat");
      if (fg >= 0) cGps = fg;
      int fip = findHeaderCol(cols, n, "ip address", "ip");
      if (fip >= 0) cIp = fip;
      continue;
    }

    String id = (cId < n) ? cols[cId] : "";
    String zone = (cZone < n) ? cols[cZone] : "";
    String loc = (cLoc < n) ? cols[cLoc] : "";
    String gps = (cGps < n) ? cols[cGps] : "";
    String ip = (cIp < n) ? cols[cIp] : "";

    sanitizeCsvField(id);
    sanitizeCsvField(zone);
    sanitizeCsvField(loc);
    sanitizeCsvField(ip);

    if (id.length() == 0 || (loc.length() == 0 && gps.length() == 0 && ip.length() == 0)) continue;

    double lat = 0.0, lng = 0.0;
    bool okGps = parseLatLng(gps, lat, lng);

    tmp.print(id); tmp.print(',');
    tmp.print(zone); tmp.print(',');
    tmp.print(loc); tmp.print(',');
    if (okGps) { tmp.print(String(lat, 7)); tmp.print(','); tmp.print(String(lng, 7)); }
    else { tmp.print(','); }
    tmp.print(',');
    tmp.println(ip);
    saved++;
    yield();
  }
  tmp.close();
  client.stop();

  if (saved == 0) {
    LittleFS.remove(CAMERAS_TMP);
    strlcpy(lastSheetMsg, "0 rows found", sizeof(lastSheetMsg));
    Serial.println("[Sheet] 0 valid rows — keeping existing camera list.");
    return false;
  }

  LittleFS.remove(CAMERAS_FILE);
  LittleFS.rename(CAMERAS_TMP, CAMERAS_FILE);
  loadCameras(true); // Preserve live ping status for unchanged (id, ip)

  char nowBuf[20];
  getTimestampIST(nowBuf, sizeof(nowBuf));
  snprintf(lastSheetMsg, sizeof(lastSheetMsg), "OK (%u cams, %s)", (unsigned)numCameras, nowBuf);
  Serial.printf("[Sheet] %s\n", lastSheetMsg);
  return true;
}

// ── GitHub REST Contents API (Zero-copy streaming Base64 PUT) ───────────────
static const char B64_CHARS[] PROGMEM =
  "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

class Base64Stream {
public:
  explicit Base64Stream(WiFiClient& out) : _out(out) {}
  void writeStr(const char* s) { writeBytes((const uint8_t*)s, strlen(s)); }
  void writeStr(const String& s) { writeBytes((const uint8_t*)s.c_str(), s.length()); }
  void writeBytes(const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; i++) {
      _in[_inLen++] = data[i];
      if (_inLen == 3) flushTriplet();
    }
  }
  void finish() {
    if (_inLen > 0) {
      for (int i = _inLen; i < 3; i++) _in[i] = 0;
      uint32_t v = ((uint32_t)_in[0] << 16) | ((uint32_t)_in[1] << 8) | _in[2];
      _outBuf[_outLen++] = pgm_read_byte(&B64_CHARS[(v >> 18) & 0x3F]);
      _outBuf[_outLen++] = pgm_read_byte(&B64_CHARS[(v >> 12) & 0x3F]);
      _outBuf[_outLen++] = (_inLen >= 2) ? pgm_read_byte(&B64_CHARS[(v >> 6) & 0x3F]) : '=';
      _outBuf[_outLen++] = '=';
      _inLen = 0;
    }
    flushOut();
  }
private:
  WiFiClient& _out;
  uint8_t _in[3];
  int _inLen = 0;
  char _outBuf[96];
  size_t _outLen = 0;
  void flushTriplet() {
    uint32_t v = ((uint32_t)_in[0] << 16) | ((uint32_t)_in[1] << 8) | _in[2];
    _outBuf[_outLen++] = pgm_read_byte(&B64_CHARS[(v >> 18) & 0x3F]);
    _outBuf[_outLen++] = pgm_read_byte(&B64_CHARS[(v >> 12) & 0x3F]);
    _outBuf[_outLen++] = pgm_read_byte(&B64_CHARS[(v >> 6) & 0x3F]);
    _outBuf[_outLen++] = pgm_read_byte(&B64_CHARS[v & 0x3F]);
    _inLen = 0;
    if (_outLen >= 92) flushOut();
  }
  void flushOut() {
    if (_outLen > 0) {
      _out.write((const uint8_t*)_outBuf, _outLen);
      _outLen = 0;
      yield();
    }
  }
};

String jsonEsc(const char* s) {
  String out;
  for (; *s; s++) {
    if (*s == '"') out += "\\\"";
    else if (*s == '\\') out += "\\\\";
    else if ((unsigned char)*s >= 0x20) out += *s;
  }
  return out;
}

template <typename Writer>
void emitStatusJson(Writer& w, const char* nowBuf) {
  int onlineCnt = 0, offlineCnt = 0, pendingCnt = 0, noIpCnt = 0, ipCnt = 0;
  for (size_t i = 0; i < numCameras; i++) {
    bool hasIp = strlen(cameras[i].ip) > 0;
    if (!hasIp) { noIpCnt++; continue; }
    ipCnt++;
    if (!cameras[i].known) pendingCnt++;
    else if (cameras[i].online) onlineCnt++;
    else offlineCnt++;
  }

  w("{\"project\":\"Badvel Town Police CCTV Live Map\",\"unit\":\"Badvel Police Department\",\"updated_ist\":\"");
  w(nowBuf);
  w(" IST\",\"device\":{\"id\":\"nodemcu-ctrl-room-01\",\"online\":true,\"rssi\":");
  w(String(WiFi.RSSI()).c_str());
  w(",\"ip_count\":"); w(String(ipCnt).c_str());
  w(",\"heartbeat_min\":"); w(String(HEARTBEAT_INTERVAL_MS / 60000UL).c_str());
  w("},\"summary\":{\"total\":"); w(String(numCameras).c_str());
  w(",\"online\":"); w(String(onlineCnt).c_str());
  w(",\"offline\":"); w(String(offlineCnt).c_str());
  w(",\"pending\":"); w(String(pendingCnt).c_str());
  w(",\"no_ip\":"); w(String(noIpCnt).c_str());
  w("},\"cameras\":[");

  for (size_t i = 0; i < numCameras; i++) {
    if (i > 0) w(",");
    Camera& c = cameras[i];
    bool hasIp = strlen(c.ip) > 0;
    const char* st = !hasIp ? "no_ip" : (!c.known ? "pending" : (c.online ? "online" : "offline"));

    w("{\"id\":\""); w(jsonEsc(c.id).c_str());
    w("\",\"zone\":\""); w(jsonEsc(c.zone).c_str());
    w("\",\"landmark\":\""); w(jsonEsc(c.landmark).c_str());
    w("\",\"lat\":");
    if (c.hasGps) w(String(c.lat, 7).c_str()); else w("null");
    w(",\"lng\":");
    if (c.hasGps) w(String(c.lng, 7).c_str()); else w("null");
    w(",\"has_ip\":"); w(hasIp ? "true" : "false");
    w(",\"status\":\""); w(st);
    w("\",\"latency_ms\":");
    if (hasIp && c.online && c.latencyMs >= 0) w(String(c.latencyMs).c_str()); else w("null");
    w(",\"last_seen\":");
    if (strlen(c.lastSeen) > 0) { w("\""); w(c.lastSeen); w("\""); } else w("null");
    w("}");
  }
  w("]}");
}

int parseHttpStatus(WiFiClient& client) {
  String statusLine = client.readStringUntil('\n');
  statusLine.trim();
  int sp1 = statusLine.indexOf(' ');
  return (sp1 < 0) ? -10 : statusLine.substring(sp1 + 1).toInt();
}

String fetchFileSha(BearSSL::WiFiClientSecure& client) {
  client.stop();
  if (!client.connect("api.github.com", 443)) {
    char err[64];
    int sslErr = client.getLastSSLError(err, sizeof(err));
    snprintf(lastGithubMsg, sizeof(lastGithubMsg), "GET TLS err %d: %.55s", sslErr, err);
    return "";
  }
  client.print(String("GET /repos/") + cfg.ghOwner + "/" + cfg.ghRepo +
               "/contents/" + STATUS_PATH + "?ref=" + cfg.ghBranch + " HTTP/1.1\r\n"
               "Host: api.github.com\r\n"
               "User-Agent: BadvelCCTV-NodeMCU-v3\r\n"
               "Accept: application/vnd.github+json\r\n"
               "Authorization: Bearer " + cfg.ghToken + "\r\n"
               "Connection: close\r\n\r\n");

  unsigned long t0 = millis();
  while (!client.available() && client.connected() && millis() - t0 < 10000) { delay(10); yield(); }
  int code = parseHttpStatus(client);
  String sha = "";
  if (code == 200) {
    if (client.find("\"sha\":\"")) sha = client.readStringUntil('"');
  } else {
    snprintf(lastGithubMsg, sizeof(lastGithubMsg), "GET sha HTTP %d", code);
  }
  client.stop();
  return sha;
}

bool pushStatusToGitHub(const char* reason) {
  if (WiFi.status() != WL_CONNECTED) { strlcpy(lastGithubMsg, "no Wi-Fi", sizeof(lastGithubMsg)); return false; }
  if (strlen(cfg.ghToken) == 0)      { strlcpy(lastGithubMsg, "no token set", sizeof(lastGithubMsg)); return false; }

  lastGithubMsg[0] = '\0';
  BearSSL::WiFiClientSecure client;
  client.setInsecure();
  client.setBufferSizes(4096, 1024);
  client.setTimeout(15000);

  String sha = fetchFileSha(client);
  if (sha.length() == 0 && strstr(lastGithubMsg, "GET sha HTTP 404") == nullptr && strncmp(lastGithubMsg, "GET ", 4) == 0) {
    return false;
  }

  char nowBuf[20];
  getTimestampIST(nowBuf, sizeof(nowBuf));

  // Pass 1: count exact raw JSON bytes (zero heap allocation!)
  size_t jsonLen = 0;
  auto counter = [&jsonLen](const char* s) { jsonLen += strlen(s); };
  emitStatusJson(counter, nowBuf);

  String prefix = String("{\"message\":\"chore: update CCTV status (") + reason +
                  ")\",\"branch\":\"" + cfg.ghBranch + "\",\"content\":\"";
  String suffix = "\"";
  if (sha.length() > 0) { suffix += ",\"sha\":\""; suffix += sha; suffix += "\""; }
  suffix += "}";

  size_t contentLen = prefix.length() + ((jsonLen + 2) / 3) * 4 + suffix.length();

  if (!client.connect("api.github.com", 443)) {
    char err[64];
    int sslErr = client.getLastSSLError(err, sizeof(err));
    snprintf(lastGithubMsg, sizeof(lastGithubMsg), "PUT TLS err %d: %.55s", sslErr, err);
    return false;
  }

  client.print(String("PUT /repos/") + cfg.ghOwner + "/" + cfg.ghRepo +
               "/contents/" + STATUS_PATH + " HTTP/1.1\r\n"
               "Host: api.github.com\r\n"
               "User-Agent: BadvelCCTV-NodeMCU-v3\r\n"
               "Accept: application/vnd.github+json\r\n"
               "Authorization: Bearer " + cfg.ghToken + "\r\n"
               "Content-Type: application/json\r\n"
               "Content-Length: " + String(contentLen) + "\r\n"
               "Connection: close\r\n\r\n");

  // Pass 2: stream Base64 directly into TLS socket (<200 B RAM even for 60 cameras!)
  client.print(prefix);
  Base64Stream b64(client);
  auto streamer = [&b64](const char* s) { b64.writeStr(s); };
  emitStatusJson(streamer, nowBuf);
  b64.finish();
  client.print(suffix);

  unsigned long t0 = millis();
  while (!client.available() && client.connected() && millis() - t0 < 15000) { delay(10); yield(); }
  int code = parseHttpStatus(client);
  if (code == 200 || code == 201) {
    snprintf(lastGithubMsg, sizeof(lastGithubMsg), "OK (HTTP %d)", code);
  } else {
    String errBody = "";
    if (client.find("\"message\":\"")) errBody = client.readStringUntil('"');
    snprintf(lastGithubMsg, sizeof(lastGithubMsg), "HTTP %d %s", code, errBody.c_str());
  }
  Serial.printf("[GitHub] %s (heap=%u B)\n", lastGithubMsg, ESP.getFreeHeap());
  client.stop();
  return (code == 200 || code == 201);
}

void pushToAppsScript() {
  if (WiFi.status() != WL_CONNECTED || strlen(cfg.scriptUrl) == 0) return;
  BearSSL::WiFiClientSecure client;
  client.setInsecure();
  client.setBufferSizes(4096, 1024);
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
  int code = http.POST(body);
  Serial.printf("[Sheet Webhook] HTTP %d\n", code);
  http.end();
}

// ── Ping Sweep ──────────────────────────────────────────────────────────────
bool runPingSweep() {
  digitalWrite(STATUS_LED_PIN, LOW);
  bool stateChanged = false;
  char nowBuf[20];
  getTimestampIST(nowBuf, sizeof(nowBuf));

  for (size_t i = 0; i < numCameras; i++) {
    Camera& c = cameras[i];
    if (strlen(c.ip) == 0) continue;
    IPAddress target;
    if (!target.fromString(c.ip)) continue;

    bool ok = Ping.ping(target, PING_COUNT);
    int avgMs = ok ? Ping.averageTime() : -1;

    if (ok) {
      bool wasOnline = c.online, wasKnown = c.known;
      c.online = true; c.known = true; c.failStreak = 0; c.latencyMs = avgMs;
      strncpy(c.lastSeen, nowBuf, sizeof(c.lastSeen) - 1);
      c.lastSeen[sizeof(c.lastSeen) - 1] = '\0';
      if (!wasKnown || !wasOnline) stateChanged = true;
    } else {
      c.failStreak++;
      c.latencyMs = -1;
      if (!c.known) { c.known = true; c.online = false; stateChanged = true; }
      else if (c.online && c.failStreak >= FAIL_THRESHOLD) { c.online = false; stateChanged = true; }
    }
    yield();
    if (localServerStarted) server.handleClient();
  }
  digitalWrite(STATUS_LED_PIN, HIGH);
  return stateChanged;
}

// ── Chunked Local LAN Dashboard & Editor (tiny RAM even for 60 cameras!) ────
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

void handleRoot() {
  int on = 0, off = 0;
  for (size_t i = 0; i < numCameras; i++) {
    if (strlen(cameras[i].ip) == 0 || !cameras[i].known) continue;
    if (cameras[i].online) on++; else off++;
  }

  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");

  server.sendContent_P(PSTR(
    "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Badvel CCTV NodeMCU v1.0.4</title><style>"
    "body{font-family:sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:14px}"
    "h2{margin:0 0 6px;font-size:18px}.meta{color:#94a3b8;font-size:12px;margin-bottom:8px;line-height:1.5}"
    ".btns{display:flex;flex-wrap:wrap;gap:8px;margin:10px 0}"
    "button,a.btn{background:#0284c7;color:#fff;border:0;border-radius:6px;padding:8px 12px;font-size:12.5px;font-weight:700;text-decoration:none;cursor:pointer}"
    "a.edit{background:#0f766e}button.sync{background:#4f46e5}button.warn{background:#dc2626}"
    "table{width:100%;border-collapse:collapse;font-size:12px}td,th{padding:6px;border-bottom:1px solid #334155;text-align:left}"
    ".ok{color:#10b981;font-weight:700}.err{color:#ef4444;font-weight:700}.p{color:#f59e0b}.n{color:#94a3b8}</style></head><body>"
    "<h2>Badvel CCTV Monitor (LAN &middot; v1.0.4)</h2>"
  ));

  String meta = "<div class='meta'>Wi-Fi: " + htmlEsc(WiFi.SSID().c_str()) + " (" + String(WiFi.RSSI()) + " dBm) &middot; "
                "Cams: <b>" + String(numCameras) + "</b> (Online: <span class='ok'>" + String(on) + "</span> / Offline: <span class='err'>" + String(off) + "</span>) &middot; "
                "Heap: " + String(ESP.getFreeHeap()) + " B (blk " + String(ESP.getMaxFreeBlockSize()) + " B)<br>"
                "GitHub: <b>" + htmlEsc(lastGithubMsg) + "</b> &middot; Sheet CSV: <b>" + htmlEsc(lastSheetMsg) + "</b></div>";
  server.sendContent(meta);

  server.sendContent_P(PSTR(
    "<div class='btns'>"
    "<form method='POST' action='/ping'><button>Ping &amp; Push Now</button></form>"
    "<form method='POST' action='/sync'><button class='sync'>Sync Sheet Now</button></form>"
    "<a class='btn edit' href='/cameras'>Edit Cameras / Sheet URL</a>"
    "<form method='POST' action='/portal'><button class='warn'>Wi-Fi Setup Portal</button></form></div>"
    "<div class='meta'>Private IPs stay inside this NodeMCU only &mdash; never pushed to GitHub.</div>"
    "<table><tr><th>ID</th><th>Landmark</th><th>GPS</th><th>Local IP</th><th>Status</th><th>ms</th></tr>"
  ));

  for (size_t i = 0; i < numCameras; i++) {
    bool hasIp = strlen(cameras[i].ip) > 0;
    const char* cls = !hasIp ? "n" : (!cameras[i].known ? "p" : (cameras[i].online ? "ok" : "err"));
    const char* lbl = !hasIp ? "NO IP" : (!cameras[i].known ? "PENDING" : (cameras[i].online ? "ONLINE" : "OFFLINE"));
    String row = "<tr><td>" + htmlEsc(cameras[i].id) + "</td><td>" + htmlEsc(cameras[i].landmark) + "</td><td>" +
                 (cameras[i].hasGps ? "OK" : "&mdash;") + "</td><td>" +
                 (hasIp ? htmlEsc(cameras[i].ip) : String("&mdash;")) + "</td><td class='" + cls + "'>" + lbl + "</td><td>" +
                 (hasIp && cameras[i].online && cameras[i].latencyMs >= 0 ? String(cameras[i].latencyMs) : String("&mdash;")) + "</td></tr>";
    server.sendContent(row);
  }
  server.sendContent_P(PSTR("</table></body></html>"));
  server.sendContent("");
}

void handleCamerasGet() {
  String csv = readCamerasCsv();
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");
  server.sendContent_P(PSTR(
    "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Sheet URL & Cameras</title><style>"
    "body{font-family:sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:14px}"
    "input[type=text]{width:100%;background:#1e293b;color:#f8fafc;border:1px solid #334155;border-radius:8px;padding:10px;font-size:12px;box-sizing:border-box;margin-bottom:8px}"
    "textarea{width:100%;height:300px;background:#1e293b;color:#f8fafc;border:1px solid #334155;border-radius:8px;padding:10px;font-family:monospace;font-size:12px;box-sizing:border-box}"
    "button,a{display:inline-block;margin-top:8px;margin-right:8px;background:#0284c7;color:#fff;border:0;border-radius:6px;padding:9px 14px;font-weight:700;text-decoration:none;cursor:pointer}"
    "button.sync{background:#4f46e5}a.back{background:#475569}.note{color:#94a3b8;font-size:12px;margin:4px 0 8px}"
    "hr{border:0;border-top:1px solid #334155;margin:18px 0}</style></head><body>"
    "<h2>1. Google Sheet CSV Auto-Sync</h2>"
    "<p class='note'>Paste your published single-tab CSV URL (or Apps Script doGet CSV URL). Auto-syncs every 30 min.</p>"
    "<form method='POST' action='/csvurl'><input type='text' name='csvUrl' value=\""
  ));
  server.sendContent(htmlEsc(cfg.csvUrl));
  server.sendContent_P(PSTR(
    "\" placeholder='https://docs.google.com/spreadsheets/d/e/.../pub?...&output=csv'>"
    "<button class='sync' type='submit'>Save URL &amp; Sync Now</button></form><hr>"
    "<h2>2. Manual Camera List (Fallback)</h2>"
    "<p class='note'>One per line (max 60): <code>CamID,Zone,Landmark,Lat,Lng,PrivateIP</code></p>"
    "<form method='POST' action='/cameras'><textarea name='csv'>"
  ));
  server.sendContent(htmlEsc(csv.c_str()));
  server.sendContent_P(PSTR("</textarea><br><button type='submit'>Save Manual List &amp; Ping</button><a class='back' href='/'>&larr; Back</a></form></body></html>"));
  server.sendContent("");
}

void handleCsvUrlPost() {
  String u = server.arg("csvUrl");
  u.trim();
  strlcpy(cfg.csvUrl, u.c_str(), sizeof(cfg.csvUrl));
  saveConfig();
  server.sendHeader("Location", "/");
  server.send(303, "text/plain", "Syncing...");
  if (syncCamerasFromSheet()) {
    lastSheetSyncMs = millis();
    runPingSweep();
    pushStatusToGitHub("sheet-sync");
    pushToAppsScript();
    lastPingMs = millis();
    lastHeartbeatMs = millis();
  }
}

void handleCamerasPost() {
  String csv = server.arg("csv");
  csv.replace("\r\n", "\n");
  csv.replace("\r", "\n");
  File f = LittleFS.open(CAMERAS_FILE, "w");
  if (f) { f.print(csv); if (!csv.endsWith("\n")) f.print("\n"); f.close(); }
  loadCameras(true);
  server.sendHeader("Location", "/");
  server.send(303, "text/plain", "Saved");
  runPingSweep();
  pushStatusToGitHub("cameras-updated");
  pushToAppsScript();
  lastPingMs = millis();
  lastHeartbeatMs = millis();
}

void startLocalServer() {
  if (localServerStarted) return;
  server.on("/", HTTP_GET, handleRoot);
  server.on("/cameras", HTTP_GET, handleCamerasGet);
  server.on("/cameras", HTTP_POST, handleCamerasPost);
  server.on("/csvurl", HTTP_POST, handleCsvUrlPost);
  server.on("/sync", HTTP_POST, []() {
    server.sendHeader("Location", "/");
    server.send(303, "text/plain", "Syncing...");
    if (syncCamerasFromSheet()) {
      lastSheetSyncMs = millis();
      runPingSweep();
      pushStatusToGitHub("sheet-sync");
      pushToAppsScript();
      lastPingMs = millis();
      lastHeartbeatMs = millis();
    }
  });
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
  Serial.println("\n=== Badvel Police CCTV NodeMCU v3 v1.0.3 ===");

  if (!LittleFS.begin()) { LittleFS.format(); LittleFS.begin(); }
  loadConfig();
  loadCameras(false);

  bool forcePortal = false;
  if (LittleFS.exists(PORTAL_FLAG)) { LittleFS.remove(PORTAL_FLAG); forcePortal = true; }

  launchWiFiPortal(forcePortal);
  syncTimeIST();
  startLocalServer();
}

void loop() {
  checkPortalButton();
  maintainWiFi();
  if (localServerStarted) server.handleClient();

  unsigned long now = millis();
  if (WiFi.status() == WL_CONNECTED) {
    // Periodic Google Sheet CSV auto-sync (every 30 min, plus once at boot if URL saved)
    if (strlen(cfg.csvUrl) > 0 && (!firstSheetTried || now - lastSheetSyncMs >= SHEET_SYNC_INTERVAL_MS)) {
      firstSheetTried = true;
      lastSheetSyncMs = now;
      if (syncCamerasFromSheet()) {
        runPingSweep();
        if (pushStatusToGitHub("sheet-sync")) {
          firstPushDone = true;
          lastHeartbeatMs = now;
        }
        pushToAppsScript();
        lastPingMs = now;
        return;
      }
    }

    if (!firstPushDone || now - lastPingMs >= PING_INTERVAL_MS) {
      lastPingMs = now;
      bool changed = runPingSweep();
      if (!firstPushDone || changed || (now - lastHeartbeatMs >= HEARTBEAT_INTERVAL_MS)) {
        const char* reason = !firstPushDone ? "initial" : (changed ? "status-change" : "heartbeat");
        if (pushStatusToGitHub(reason)) {
          firstPushDone = true;
          lastHeartbeatMs = now;
        }
        pushToAppsScript();
      }
    }
  }
  delay(20);
}
