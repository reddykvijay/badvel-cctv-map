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
4. Copy the `github_pat_...` token — you'll paste it into the **`Badvel-CCTV-Setup`** phone portal right after flashing.

### 3. Flash NodeMCU v3 (ESP8266) — One-Click Browser Flasher (No Arduino IDE!)
1. Open **`https://reddykvijay.github.io/badvel-cctv-map/flash.html`** in **Chrome** or **Edge** on a computer.
2. Plug your NodeMCU v3 into USB (data cable; CH340/CP2102 driver), click **Connect & Flash NodeMCU v3**, select its COM port, and wait ~40 seconds.
   - *CLI alternative:* `esptool --chip esp8266 --baud 460800 write_flash 0x0 firmware/badvel_cctv_ping.bin`
   - *Arduino IDE alternative:* Open `nodemcu/badvel_cctv_ping/badvel_cctv_ping.ino` (`NodeMCU 1.0 (ESP-12E Module)`, Flash Size **`4MB (FS:2MB OTA:~1019KB)`**, libraries **`ESP8266Ping`** + **`WiFiManager`**). No `secrets.h` needed!
3. **Configure everything from your phone:**
   - Connect to hotspot **`Badvel-CCTV-Setup`** (password: **`badvelcctv`**) → open **`http://192.168.4.1`** → pick your control room Wi-Fi, paste your `GITHUB_TOKEN`, and tap **Save**.
   - Once online, open **`http://<nodemcu-ip>/`** on the control room Wi-Fi → tap **Edit Cameras / IPs** → add your private LAN IPs (`CamID,Zone,Landmark,Lat,Lng,PrivateIP`, up to 60 cameras) → tap **Save & Ping Now**.
   - **Auto-recovery:** If Wi-Fi drops for 5+ min (or fails on boot), the portal opens for 3 minutes and auto-reboots to retry saved Wi-Fi.
   - **Force setup portal anytime:** Hold the built-in **`FLASH`** button (`D3` / `GPIO0`) for **3 seconds**, or click **Wi-Fi Setup Portal** on the local LAN dashboard.

### Scaling to All 60 Cameras
No recompiling needed — paste additional lines (`BVL-CAM-14,...`) right into **`http://<nodemcu-ip>/cameras`** (supports up to **60 cameras** in `LittleFS`). Private LAN IPs stay strictly inside NodeMCU flash and are never pushed to GitHub.
