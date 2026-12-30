# Badvel Police CCTV — Live Status Map

Mobile-friendly Leaflet map displaying **Badvel Town Police CCTV** cameras by GPS coordinates, updated automatically by an **ESP32-C3** *(recommended)* or **NodeMCU v3 (ESP8266)** sitting inside the control room LAN.

> **Security:** Internal LAN IP addresses (`192.168.x.x`), Wi-Fi passwords, GitHub tokens, and Sheet CSV URLs stay strictly inside the device's `LittleFS` flash and are **never published** to `status.json`, firmware `.bin`, or GitHub Pages.

## Repository Contents
- `index.html` — Live Leaflet map (auto-refreshes every 60s, Street/Satellite toggle, co-located pole marker spreading, search & filters).
- `flash.html` — One-click browser Web Serial flasher (Chrome/Edge) for both **ESP32-C3 (`v2.0.0`)** and **NodeMCU v3 (`v1.0.5`)**.
- `firmware/` — Pre-compiled zero-secrets `.bin` images + ESP Web Tools manifests (`manifest_c3.json`, `manifest.json`).
- `esp32c3/badvel_cctv_ping_c3/` — **Recommended** ESP32-C3 Arduino sketch (~`266 KB` free RAM, native `esp_ping`, hardware mbedTLS, Google Sheet CSV auto-sync, up to 100 cameras).
- `nodemcu/badvel_cctv_ping/` — Legacy ESP8266 NodeMCU v3 Arduino sketch.
- `apps_script/Code.gs` — Optional Google Apps Script for Sheet → GitHub sync & NodeMCU/ESP32 webhook updates.
- `scripts/sync_sheet.py` — Privacy-safe CLI sync script.

## Quick Setup
### 1. Create a Fine-Grained GitHub Token
1. Open **GitHub → Settings → Developer settings → Personal access tokens → Fine-grained tokens → Generate new token**.
2. **Repository access:** Only select repositories → `reddykvijay/badvel-cctv-map`.
3. **Permissions:** **Contents → Read and write**.
4. Copy the `github_pat_...` token (you'll paste it into the phone setup portal).

### 2. Flash ESP32-C3 (Recommended — No Arduino IDE!)
1. Open **`https://reddykvijay.github.io/badvel-cctv-map/flash.html`** in **Chrome** or **Edge** on a computer.
2. Plug in your **ESP32-C3** (SuperMini / DevKit, 4 MB Flash) using a **USB-C data cable**.
3. Click **Connect & Flash ESP32-C3** → select its serial port → wait ~40 seconds.
   - *CLI alternative:* `esptool --chip esp32c3 --baud 460800 write_flash 0x0 firmware/badvel_cctv_ping_c3.bin`
   - *Arduino IDE alternative:* Open `esp32c3/badvel_cctv_ping_c3/badvel_cctv_ping_c3.ino` (`ESP32C3 Dev Module`, `USB CDC On Boot: Enabled`, `Flash Size: 4MB`, `Partition Scheme: Minimal SPIFFS (1.9MB APP / 190KB SPIFFS)`, library: **`WiFiManager`**).

### 3. Configure from Your Phone
1. Connect to hotspot **`Badvel-CCTV-Setup`** (password: **`badvelcctv`**) → open **`http://192.168.4.1`**.
2. Pick your control room Wi-Fi, paste your **`GITHUB_TOKEN`**, optionally paste your **Google Sheet CSV URL**, and tap **Save**.
3. Once online, open **`http://<esp32-ip>/`** to see live ping results, heap, GitHub status, and Sheet sync status (`Sync Sheet Now` / `Edit Cameras / Sheet URL`).
4. **Reopen setup portal anytime:** Hold **`BOOT`** (`GPIO9` on ESP32-C3) or **`FLASH`** (`GPIO0` on NodeMCU) for **3 seconds**.
