# Google Apps Script — Permanent Active Sync

Paste [`Code.gs`](./Code.gs) into your Google Sheet (**Extensions → Apps Script**) so your map stays synced permanently inside Google's cloud — even when Antigravity isn't open.

## Setup (2 Minutes)
1. Open your Google Sheet → **Extensions → Apps Script**.
2. Replace the contents of `Code.gs` with [`Code.gs`](./Code.gs) and click **Save**.
3. Open **Project Settings (gear icon) → Script Properties** and add:
   - `GITHUB_TOKEN`: Fine-grained PAT scoped **only** to `reddykvijay/badvel-cctv-map` with **`Contents: Read and write`**
   - `GITHUB_OWNER`: `reddykvijay`
   - `GITHUB_REPO`: `badvel-cctv-map`
   - `GITHUB_BRANCH`: `main`
   - `SHEET_NAME`: `Camera_Locations`
   - `NODE_SECRET`: *(optional)* random secret string if you also deploy as a Web App for NodeMCU v3 → Sheet updates
4. Reload your Google Sheet — you'll see a new **`CCTV Map`** menu:
   - Click **`Sync Sheet → GitHub Map Now`** to test (approve the permission prompt once).
   - Click **`Enable 15-Min Auto-Sync`** to turn on automatic background syncing!

> **Privacy:** Only `has_ip` (`true`/`false`), `Cam ID`, `Zone`, `Landmark`, and `GPS` are pushed to GitHub. Your actual internal LAN IPs (`192.168.1.x`) stay strictly inside your private Google Sheet and NodeMCU `secrets.h`.
