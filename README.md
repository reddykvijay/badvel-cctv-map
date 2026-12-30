# Badvel Police CCTV — Live Status Map

Mobile-friendly Leaflet map displaying **Badvel Town Police CCTV** cameras by GPS coordinates, updated automatically by a **NodeMCU v3 (ESP8266)** sitting inside the control room LAN.

> **Security:** Internal LAN IP addresses (`192.168.1.x`) stay strictly inside the NodeMCU firmware and are **never published** to `status.json` or GitHub Pages.

## Repository Contents
- `index.html` — Live Leaflet map (auto-refreshes every 60s, Street/Satellite toggle, co-located pole marker spreading, search & filters).
- `status.json` — Public-safe camera coordinates & latest ping status (seeded from Google Sheet: 13 cameras along Mydukuru Road, 4 with IPs ready to ping).
- `nodemcu/badvel_cctv_ping/badvel_cctv_ping.ino` — ESP8266 Arduino sketch that pings camera IPs locally and commits `status.json` to GitHub API only on status change or 15-minute heartbeat.
- `nodemcu/badvel_cctv_ping/secrets.h.example` — Template for Wi-Fi credentials and GitHub Fine-Grained PAT (copy to `secrets.h`; gitignored).

## Quick Setup
### 1. Publish GitHub Pages
1. Create a new public repo named **`reddykvijay/badvel-cctv-map`**.
2. Push these files to `main`.
3. In **Settings → Pages**, set Source = **Deploy from branch**, Branch = **`main` / `(root)`**.
4. Your map will be live at `https://reddykvijay.github.io/badvel-cctv-map/`.

### 2. Create a Fine-Grained GitHub Token (for NodeMCU)
1. GitHub → **Settings → Developer settings → Personal access tokens → Fine-grained tokens → Generate new token**.
2. **Repository access:** Select **Only select repositories** → `reddykvijay/badvel-cctv-map`.
3. **Permissions:** **Contents → Read and write** (leave everything else off).
4. Copy the `github_pat_...` token into `secrets.h`.

### 3. Flash NodeMCU v3 (ESP8266)
1. Open Arduino IDE → **Preferences → Additional Boards Manager URLs**, add:
   `https://arduino.esp8266.com/stable/package_esp8266com_index.json`
2. **Boards Manager:** install **esp8266 by ESP8266 Community** → select **NodeMCU 1.0 (ESP-12E Module)**.
3. **Library Manager:** install **ESP8266Ping** (by `dancol90`).
4. Copy `secrets.h.example` to `secrets.h`, fill in your control room Wi-Fi (must reach `192.168.1.x` AND the internet) and your `GITHUB_TOKEN`.
5. Upload & open **Serial Monitor at 115200 baud** to confirm pings and GitHub `PUT 200`.

### Scaling to All 60 Cameras
Add each camera's row to the `cameras[]` array in `badvel_cctv_ping.ino` as you collect the remaining IPs. For all 60 cameras, ESP8266 heap is sufficient (~10–12 KB JSON), or you can increase `j.reserve(2400)` to `j.reserve(8500)` and monitor `ESP.getFreeHeap()` in Serial Monitor.
