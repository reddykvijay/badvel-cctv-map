/*
 * Badvel Town Police CCTV — Generic NodeMCU v3 (ESP8266) Firmware
 * ----------------------------------------------------------------
 * ZERO secrets and ZERO private camera IPs are baked into this binary!
 * Everything is configured from your phone and saved in LittleFS flash:
 *
 *   1. First Boot / Wi-Fi Recovery Captive Portal (WiFiManager):
 *        - Hotspot : Badvel-CCTV-Setup  (password: badvelcctv)
 *        - URL     : http://192.168.4.1
 *        - Configure Wi-Fi, GitHub Token (PAT), Owner/Repo/Branch,
 *          and optional Google Apps Script webhook right from your phone.
 *        - Portal auto-reboots after 3 min idle (safe after power cuts).
 *        - Hold NodeMCU "FLASH" button (D3 / GPIO0) for 3s anytime to reopen.
 *
 *   2. Phone-Editable Camera & IP Manager (LAN only):
 *        - Open http://<nodemcu-ip>/ while on the control room Wi-Fi.
 *        - Tap "Edit Cameras / IPs" -> paste lines (up to 60 cameras):
 *            BVL-CAM-01,Mydukuru Road,Near TTD,14.7396402,79.0596630,192.168.x.x
 *        - Private LAN IPs stay strictly inside this NodeMCU's LittleFS flash
 *          and are NEVER sent to GitHub Pages!
 *
 *   3. Smart Ping & Push:
 *        - Pings all cameras with an IP every 60s (2-strike debounce).
 *        - Pushes public-safe status.json to GitHub API ONLY on status change
 *          or every 15-minute heartbeat.
 *
 * Build settings:
 *   Board      : esp8266:esp8266:nodemcuv2 (NodeMCU 1.0 ESP-12E Module)
 *   Flash Size : 4MB (FS:2MB OTA:~1019KB)  [eesz=4M2M]
 *   Libraries  : ESP8266Ping (dancol90), WiFiManager (tzapu)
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
const char* PORTAL_FLAG        = "/open_portal";

const uint8_t PORTAL_BUTTON_PIN = 0;   // Built-in FLASH button (GPIO0 / D3, active LOW)
const uint8_t STATUS_LED_PIN    = 2;   // Built-in blue LED (active LOW)

const unsigned long PING_INTERVAL_MS       = 60UL * 1000UL;
const unsigned long HEARTBEAT_INTERVAL_MS  = 15UL * 60UL * 1000UL;
const unsigned long WIFI_RETRY_INTERVAL_MS = 30UL * 1000UL;
const unsigned long WIFI_OUTAGE_PORTAL_MS  = 5UL * 60UL * 1000UL;
const unsigned long PORTAL_TIMEOUT_SEC     = 180;
const unsigned long BUTTON_HOLD_PORTAL_MS  = 3000;
const uint8_t       FAIL_THRESHOLD         = 2;
const uint8_t       PING_COUNT             = 2;
const size_t        MAX_CAMERAS            = 60;

// ── Seeded Locations (ZERO private IPs — add IPs from phone at /cameras) ────
const char DEFAULT_CAMERAS_CSV[] PROGMEM =
  "BVL-CAM-01,Mydukuru Road,Near TTD,14.7396402,79.0596630,\n"
  "BVL-CAM-02,Mydukuru Road,Near TTD,14.7396402,79.0596631,\n"
  "BVL-CAM-03,Mydukuru Road,PLN Complex in,14.7388591,79.0551214,\n"
  "BVL-CAM-04,Mydukuru Road,PLN Complex out,14.7388591,79.0551214,\n"
  "BVL-CAM-05,Mydukuru Road,Market Out,14.7385543,79.0540743,\n"
  "BVL-CAM-06,Mydukuru Road,Market in,14.7385543,79.0540743,\n"
  "BVL-CAM-07,Mydukuru Road,SBVR,14.7378088,79.0516121,\n"
  "BVL-CAM-08,Mydukuru Road,SBVR,14.7378088,79.0516121,\n"
  "BVL-CAM-09,Mydukuru Road,Guntapalli,14.7349473,79.0476960,\n"
  "BVL-CAM-10,Mydukuru Road,Guntapalli,14.7349473,79.0476960,\n"
  "BVL-CAM-11,Mydukuru Road,Guntapalli,14.7349473,79.0476960,\n"
  "BVL-CAM-12,Mydukuru Road,Kummari Kottali,14.7337671,79.0461990,\n"
  "BVL-CAM-13,Mydukuru Road,Kummari Kottali,14.7337671,79.0461990,\n";

// ── Config & Camera State ───────────────────────────────────────────────────
struct AppConfig {
  char ghToken[160];
  char ghOwner[40];
  char ghRepo[56];
  char ghBranch[24];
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
unsigned long lastWifiRetryMs = 0;
unsigned long wifiLostSinceMs = 0;
unsigned long btnPressStartMs = 0;
int           lastGithubCode  = 0;
char          lastGithubMsg[96] = "not pushed yet";
bool          firstPushDone   = false;

// ── LittleFS Config Helpers ─────────────────────────────────────────────────
void loadConfig() {
  cfg.ghToken[0] = '\0';
  strlcpy(cfg.ghOwner,  "reddykvijay",     sizeof(cfg.ghOwner));
  strlcpy(cfg.ghRepo,   "badvel-cctv-map", sizeof(cfg.ghRepo));
  strlcpy(cfg.ghBranch, "main",            sizeof(cfg.ghBranch));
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
  f.printf("scriptUrl=%s\n", cfg.scriptUrl);
  f.printf("nodeSecret=%s\n", cfg.nodeSecret);
  f.close();
}

void ensureSeedCameras() {
  if (LittleFS.exists(CAMERAS_FILE)) return;
  File f = LittleFS.open(CAMERAS_FILE, "w");
  if (!f) return;
  f.print(FPSTR(DEFAULT_CAMERAS_CSV));
  f.close();
  Serial.println("[FS] Seeded default 13 cameras (IPs blank).");
}

String getField(const String& line, int idx) {
  int start = 0;
  for (int cur = 0; cur < idx; cur++) {
    int comma = line.indexOf(',', start);
    if (comma < 0) return "";
    start = comma + 1;
  }
  int end = line.indexOf(',', start);
  String val = (end < 0) ? line.substring(start) : line.substring(start, end);
  val.trim();
  return val;
}

void loadCameras() {
  numCameras = 0;
  ensureSeedCameras();
  File f = LittleFS.open(CAMERAS_FILE, "r");
  if (!f) return;

  while (f.available() && numCameras < MAX_CAMERAS) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0 || line.startsWith("#")) continue;

    String id = getField(line, 0);
    String zone = getField(line, 1);
    String landmark = getField(line, 2);
    String latS = getField(line, 3);
    String lngS = getField(line, 4);
    String ip = getField(line, 5);
    if (id.length() == 0 || latS.length() == 0 || lngS.length() == 0) continue;

    Camera& c = cameras[numCameras++];
    strlcpy(c.id, id.c_str(), sizeof(c.id));
    strlcpy(c.zone, zone.c_str(), sizeof(c.zone));
    strlcpy(c.landmark, landmark.c_str(), sizeof(c.landmark));
    c.lat = latS.toDouble();
    c.lng = lngS.toDouble();
    strlcpy(c.ip, ip.c_str(), sizeof(c.ip));
    c.online = false;
    c.known = false;
    c.failStreak = 0;
    c.latencyMs = -1;
    c.lastSeen[0] = '\0';
  }
  f.close();
  Serial.printf("[FS] Loaded %u cameras from %s\n", (unsigned)numCameras, CAMERAS_FILE);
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
  wm.setClass("invert");

  WiFiManagerParameter p_header("<hr><h3>GitHub &amp; Sheet Sync Settings</h3>");
  WiFiManagerParameter p_token("ghtoken", "GitHub Token (blank = keep saved)", "", sizeof(cfg.ghToken) - 1, "type=\"password\" placeholder=\"github_pat_...\"");
  WiFiManagerParameter p_owner("ghowner", "GitHub Owner", cfg.ghOwner, sizeof(cfg.ghOwner) - 1);
  WiFiManagerParameter p_repo("ghrepo", "GitHub Repo", cfg.ghRepo, sizeof(cfg.ghRepo) - 1);
  WiFiManagerParameter p_branch("ghbranch", "GitHub Branch", cfg.ghBranch, sizeof(cfg.ghBranch) - 1);
  WiFiManagerParameter p_script("scripturl", "Apps Script URL (optional)", cfg.scriptUrl, sizeof(cfg.scriptUrl) - 1);
  WiFiManagerParameter p_secret("nodesecret", "Apps Script Secret (optional)", cfg.nodeSecret, sizeof(cfg.nodeSecret) - 1, "type=\"password\"");
  WiFiManagerParameter p_hint("<p style='font-size:12px;color:#94a3b8'>After connecting, edit camera IPs at <b>http://&lt;nodemcu-ip&gt;/cameras</b></p>");

  wm.addParameter(&p_header);
  wm.addParameter(&p_token);
  wm.addParameter(&p_owner);
  wm.addParameter(&p_repo);
  wm.addParameter(&p_branch);
  wm.addParameter(&p_script);
  wm.addParameter(&p_secret);
  wm.addParameter(&p_hint);

  bool connected = forcePortal
    ? wm.startConfigPortal(PORTAL_AP_SSID, PORTAL_AP_PASSWORD)
    : wm.autoConnect(PORTAL_AP_SSID, PORTAL_AP_PASSWORD);

  if (shouldSaveConfig) {
    const char* newTok = p_token.getValue();
    if (newTok && strlen(newTok) > 0)   strlcpy(cfg.ghToken, newTok, sizeof(cfg.ghToken));
    if (strlen(p_owner.getValue()) > 0) strlcpy(cfg.ghOwner, p_owner.getValue(), sizeof(cfg.ghOwner));
    if (strlen(p_repo.getValue()) > 0)  strlcpy(cfg.ghRepo, p_repo.getValue(), sizeof(cfg.ghRepo));
    if (strlen(p_branch.getValue()) > 0) strlcpy(cfg.ghBranch, p_branch.getValue(), sizeof(cfg.ghBranch));
    strlcpy(cfg.scriptUrl, p_script.getValue(), sizeof(cfg.scriptUrl));
    const char* newSec = p_secret.getValue();
    if (newSec && strlen(newSec) > 0)   strlcpy(cfg.nodeSecret, newSec, sizeof(cfg.nodeSecret));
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

// ── GitHub REST Contents API (Low-RAM BearSSL streaming) ────────────────────
static const char B64_CHARS[] PROGMEM =
  "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void streamBase64(WiFiClient& out, const uint8_t* data, size_t len) {
  char buf[84]; // multiple of 4 (60 input bytes -> 80 base64 chars)
  size_t bi = 0;
  for (size_t i = 0; i < len; i += 3) {
    uint32_t v = ((uint32_t)data[i]) << 16;
    if (i + 1 < len) v |= ((uint32_t)data[i + 1]) << 8;
    if (i + 2 < len) v |= (uint32_t)data[i + 2];

    buf[bi++] = pgm_read_byte(&B64_CHARS[(v >> 18) & 0x3F]);
    buf[bi++] = pgm_read_byte(&B64_CHARS[(v >> 12) & 0x3F]);
    buf[bi++] = (i + 1 < len) ? pgm_read_byte(&B64_CHARS[(v >> 6) & 0x3F]) : '=';
    buf[bi++] = (i + 2 < len) ? pgm_read_byte(&B64_CHARS[v & 0x3F]) : '=';

    if (bi >= 80) {
      out.write((const uint8_t*)buf, bi);
      bi = 0;
      yield();
    }
  }
  if (bi > 0) out.write((const uint8_t*)buf, bi);
}

int parseHttpStatus(WiFiClient& client) {
  String statusLine = client.readStringUntil('\n');
  statusLine.trim();
  int sp1 = statusLine.indexOf(' ');
  if (sp1 < 0) return -10;
  return statusLine.substring(sp1 + 1).toInt();
}

String fetchFileSha(BearSSL::WiFiClientSecure& client) {
  client.stop();
  if (!client.connect("api.github.com", 443)) {
    char err[64];
    int sslErr = client.getLastSSLError(err, sizeof(err));
    snprintf(lastGithubMsg, sizeof(lastGithubMsg), "GET TLS err %d: %.60s", sslErr, err);
    Serial.printf("[GitHub] %s\n", lastGithubMsg);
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
  while (!client.available() && client.connected() && millis() - t0 < 10000) {
    delay(10);
    yield();
  }
  int code = parseHttpStatus(client);
  String sha = "";
  if (code == 200) {
    if (client.find("\"sha\":\"")) {
      sha = client.readStringUntil('"');
    }
  } else {
    snprintf(lastGithubMsg, sizeof(lastGithubMsg), "GET sha HTTP %d", code);
    Serial.printf("[GitHub] %s\n", lastGithubMsg);
  }
  client.stop();
  return sha;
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
  j.reserve(256 + numCameras * 145);
  j += "{\"project\":\"Badvel Town Police CCTV Live Map\",";
  j += "\"unit\":\"Badvel Police Department\",";
  j += "\"updated_ist\":\""; j += nowBuf; j += " IST\",";
  j += "\"device\":{\"id\":\"nodemcu-ctrl-room-01\",\"online\":true,";
  j += "\"rssi\":"; j += WiFi.RSSI();
  j += ",\"ip_count\":"; j += ipCnt;
  j += ",\"heartbeat_min\":"; j += (HEARTBEAT_INTERVAL_MS / 60000UL); j += "},";
  j += "\"summary\":{\"total\":"; j += numCameras;
  j += ",\"online\":"; j += onlineCnt;
  j += ",\"offline\":"; j += offlineCnt;
  j += ",\"pending\":"; j += pendingCnt;
  j += ",\"no_ip\":"; j += noIpCnt; j += "},";
  j += "\"cameras\":[";

  for (size_t i = 0; i < numCameras; i++) {
    if (i > 0) j += ",";
    Camera& c = cameras[i];
    bool hasIp = strlen(c.ip) > 0;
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
  if (WiFi.status() != WL_CONNECTED) {
    strlcpy(lastGithubMsg, "no Wi-Fi", sizeof(lastGithubMsg));
    return false;
  }
  if (strlen(cfg.ghToken) == 0) {
    strlcpy(lastGithubMsg, "no token set", sizeof(lastGithubMsg));
    return false;
  }

  Serial.printf("[GitHub] Pushing status.json (%s, free heap=%u B)...\n", reason, ESP.getFreeHeap());
  lastGithubMsg[0] = '\0';
  BearSSL::WiFiClientSecure client;
  client.setInsecure();
  client.setBufferSizes(4096, 1024); // Saves ~15 KB RAM vs default 16K/4K buffers
  client.setTimeout(15000);

  String sha = fetchFileSha(client);
  if (sha.length() == 0 && strstr(lastGithubMsg, "GET sha HTTP 404") == nullptr && strncmp(lastGithubMsg, "GET ", 4) == 0) {
    return false;
  }
  String json = buildStatusJson();

  String prefix = String("{\"message\":\"chore: update CCTV status (") + reason +
                  ")\",\"branch\":\"" + cfg.ghBranch + "\",\"content\":\"";
  String suffix = "\"";
  if (sha.length() > 0) {
    suffix += ",\"sha\":\""; suffix += sha; suffix += "\"";
  }
  suffix += "}";

  size_t b64Len = ((json.length() + 2) / 3) * 4;
  size_t contentLen = prefix.length() + b64Len + suffix.length();

  if (!client.connect("api.github.com", 443)) {
    char err[64];
    int sslErr = client.getLastSSLError(err, sizeof(err));
    lastGithubCode = -1;
    snprintf(lastGithubMsg, sizeof(lastGithubMsg), "PUT TLS err %d: %.55s", sslErr, err);
    Serial.printf("[GitHub] %s\n", lastGithubMsg);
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

  client.print(prefix);
  streamBase64(client, (const uint8_t*)json.c_str(), json.length());
  client.print(suffix);

  unsigned long t0 = millis();
  while (!client.available() && client.connected() && millis() - t0 < 15000) {
    delay(10);
    yield();
  }
  int code = parseHttpStatus(client);
  lastGithubCode = code;
  if (code == 200 || code == 201) {
    snprintf(lastGithubMsg, sizeof(lastGithubMsg), "OK (HTTP %d)", code);
  } else {
    String errBody = "";
    if (client.find("\"message\":\"")) errBody = client.readStringUntil('"');
    snprintf(lastGithubMsg, sizeof(lastGithubMsg), "HTTP %d %s", code, errBody.c_str());
  }
  Serial.printf("[GitHub] %s (free heap=%u B)\n", lastGithubMsg, ESP.getFreeHeap());
  client.stop();
  return (code == 200 || code == 201);
}

void pushToAppsScript() {
  if (WiFi.status() != WL_CONNECTED || strlen(cfg.scriptUrl) == 0) return;
  String body;
  body.reserve(128 + numCameras * 70);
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

  std::unique_ptr<BearSSL::WiFiClientSecure> client(new BearSSL::WiFiClientSecure);
  client->setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(*client, cfg.scriptUrl)) return;
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(body);
  Serial.printf("[Sheet] Apps Script HTTP %d\n", code);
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
      Serial.printf("  [OK]  %s -> %d ms\n", c.id, avgMs);
    } else {
      c.failStreak++;
      c.latencyMs = -1;
      if (!c.known) {
        c.known = true; c.online = false; stateChanged = true;
      } else if (c.online && c.failStreak >= FAIL_THRESHOLD) {
        c.online = false; stateChanged = true;
      }
      Serial.printf("  [ERR] %s streak=%u\n", c.id, c.failStreak);
    }
    yield();
    if (localServerStarted) server.handleClient();
  }
  digitalWrite(STATUS_LED_PIN, HIGH);
  return stateChanged;
}

// ── Local LAN Dashboard & Phone Camera/IP Editor ────────────────────────────
String htmlEsc(const char* s) {
  String out;
  for (; *s; s++) {
    if (*s == '<') out += "&lt;";
    else if (*s == '>') out += "&gt;";
    else if (*s == '&') out += "&amp;";
    else out += *s;
  }
  return out;
}

void handleRoot() {
  String h;
  h.reserve(2400);
  h += "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>";
  h += "<title>Badvel CCTV NodeMCU</title><style>";
  h += "body{font-family:sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:14px}";
  h += "h2{margin:0 0 6px;font-size:18px}.meta{color:#94a3b8;font-size:12px;margin-bottom:12px}";
  h += ".btns{display:flex;flex-wrap:wrap;gap:8px;margin-bottom:12px}";
  h += "button,a.btn{background:#0284c7;color:#fff;border:0;border-radius:6px;padding:9px 13px;font-size:13px;font-weight:700;text-decoration:none;cursor:pointer}";
  h += "a.edit{background:#0f766e}button.warn{background:#dc2626}";
  h += "table{width:100%;border-collapse:collapse;font-size:12px}td,th{padding:6px;border-bottom:1px solid #334155;text-align:left}";
  h += ".ok{color:#10b981;font-weight:700}.err{color:#ef4444;font-weight:700}.p{color:#f59e0b}.n{color:#94a3b8}</style></head><body>";
  h += "<h2>Badvel CCTV Monitor (LAN)</h2>";
  h += "<div class='meta'>Wi-Fi: " + WiFi.SSID() + " (" + String(WiFi.RSSI()) + " dBm) &middot; ";
  h += "Cams: " + String(numCameras) + " &middot; GitHub: " + htmlEsc(lastGithubMsg) + " &middot; ";
  h += "Heap: " + String(ESP.getFreeHeap()) + " B</div>";
  h += "<div class='btns'>";
  h += "<form method='POST' action='/ping'><button>Ping &amp; Push Now</button></form>";
  h += "<a class='btn edit' href='/cameras'>Edit Cameras / IPs</a>";
  h += "<form method='POST' action='/portal'><button class='warn'>Wi-Fi Setup Portal</button></form></div>";
  h += "<div class='meta'>Private IPs stay inside this NodeMCU only &mdash; never pushed to GitHub.</div>";
  h += "<table><tr><th>ID</th><th>Landmark</th><th>Local IP</th><th>Status</th><th>ms</th></tr>";
  for (size_t i = 0; i < numCameras; i++) {
    bool hasIp = strlen(cameras[i].ip) > 0;
    const char* cls = !hasIp ? "n" : (!cameras[i].known ? "p" : (cameras[i].online ? "ok" : "err"));
    const char* lbl = !hasIp ? "NO IP" : (!cameras[i].known ? "PENDING" : (cameras[i].online ? "ONLINE" : "OFFLINE"));
    h += "<tr><td>" + htmlEsc(cameras[i].id) + "</td><td>" + htmlEsc(cameras[i].landmark) + "</td>";
    h += "<td>" + (hasIp ? htmlEsc(cameras[i].ip) : String("&mdash;")) + "</td><td class='" + cls + "'>" + lbl + "</td>";
    h += "<td>" + (hasIp && cameras[i].online && cameras[i].latencyMs >= 0 ? String(cameras[i].latencyMs) : "&mdash;") + "</td></tr>";
  }
  h += "</table></body></html>";
  server.send(200, "text/html; charset=utf-8", h);
}

void handleCamerasGet() {
  String csv = readCamerasCsv();
  String h;
  h.reserve(csv.length() + 1000);
  h += "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>";
  h += "<title>Edit Cameras & IPs</title><style>";
  h += "body{font-family:sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:14px}";
  h += "textarea{width:100%;height:340px;background:#1e293b;color:#f8fafc;border:1px solid #334155;border-radius:8px;padding:10px;font-family:monospace;font-size:12px;box-sizing:border-box}";
  h += "button,a{display:inline-block;margin-top:10px;margin-right:8px;background:#0284c7;color:#fff;border:0;border-radius:6px;padding:10px 16px;font-weight:700;text-decoration:none;cursor:pointer}";
  h += "a.back{background:#475569}.note{color:#94a3b8;font-size:12px;margin:6px 0 10px}</style></head><body>";
  h += "<h2>Edit Cameras &amp; Private IPs</h2>";
  h += "<p class='note'>One camera per line (max 60):<br><code>CamID,Zone,Landmark,Lat,Lng,PrivateIP</code><br>";
  h += "IPs are saved only inside NodeMCU flash and never uploaded to GitHub.</p>";
  h += "<form method='POST' action='/cameras'><textarea name='csv'>" + htmlEsc(csv.c_str()) + "</textarea><br>";
  h += "<button type='submit'>Save &amp; Ping Now</button><a class='back' href='/'>&larr; Back</a></form></body></html>";
  server.send(200, "text/html; charset=utf-8", h);
}

void handleCamerasPost() {
  String csv = server.arg("csv");
  csv.replace("\r\n", "\n");
  csv.replace("\r", "\n");
  File f = LittleFS.open(CAMERAS_FILE, "w");
  if (f) {
    f.print(csv);
    if (!csv.endsWith("\n")) f.print("\n");
    f.close();
  }
  loadCameras();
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
    server.send(200, "text/html",
      "<body style='background:#0f172a;color:#fff;font-family:sans-serif;padding:24px'>"
      "<h3>Rebooting into Setup Portal…</h3>"
      "<p>Connect to Wi-Fi <b>" + String(PORTAL_AP_SSID) + "</b> and open <b>http://192.168.4.1</b>.</p></body>");
    delay(400);
    requestPortalReboot();
  });
  server.begin();
  localServerStarted = true;
  Serial.printf("[Web] LAN dashboard: http://%s/\n", WiFi.localIP().toString().c_str());
}

void checkPortalButton() {
  if (digitalRead(PORTAL_BUTTON_PIN) == LOW) {
    if (btnPressStartMs == 0) btnPressStartMs = millis();
    else if (millis() - btnPressStartMs >= BUTTON_HOLD_PORTAL_MS) {
      Serial.println("[Button] FLASH held 3s -> portal!");
      requestPortalReboot();
    }
  } else {
    btnPressStartMs = 0;
  }
}

void maintainWiFi() {
  if (WiFi.status() == WL_CONNECTED) { wifiLostSinceMs = 0; return; }
  unsigned long now = millis();
  if (wifiLostSinceMs == 0) {
    wifiLostSinceMs = now;
    Serial.println("[WiFi] Lost — reconnecting...");
  }
  if (now - lastWifiRetryMs >= WIFI_RETRY_INTERVAL_MS) {
    lastWifiRetryMs = now;
    WiFi.reconnect();
  }
  if (now - wifiLostSinceMs >= WIFI_OUTAGE_PORTAL_MS) {
    Serial.println("[WiFi] Offline > 5 min -> portal!");
    requestPortalReboot();
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PORTAL_BUTTON_PIN, INPUT_PULLUP);
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, HIGH);
  delay(400);
  Serial.println("\n=== Badvel Police CCTV NodeMCU v3 (Generic Portal Firmware) ===");

  if (!LittleFS.begin()) {
    Serial.println("[FS] Formatting LittleFS...");
    LittleFS.format();
    LittleFS.begin();
  }
  loadConfig();
  loadCameras();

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
    Serial.printf("\n[Ping] Sweep (%u cams, heap=%u B)\n", (unsigned)numCameras, ESP.getFreeHeap());
    bool changed = runPingSweep();

    if (!firstPushDone || changed || (now - lastHeartbeatMs >= HEARTBEAT_INTERVAL_MS)) {
      const char* reason = !firstPushDone ? "initial" : (changed ? "status-change" : "heartbeat");
      if (pushStatusToGitHub(reason)) {
        firstPushDone = true;
        lastHeartbeatMs = now;
      }
      pushToAppsScript();
    } else {
      Serial.println("[GitHub] No change — skipping commit.");
    }
  }
  delay(20);
}
