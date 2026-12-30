/**
 * Badvel Police CCTV — Active Google Sheet <-> GitHub Map Sync
 * -----------------------------------------------------------
 * Features:
 *   1. Custom menu: "CCTV Map" -> "Sync Sheet -> GitHub Map Now"
 *   2. Scheduled sync (every 15 min) pushing public-safe status.json
 *      to GitHub API ONLY when camera data actually changes.
 *   3. Internal LAN IPs are NEVER sent to GitHub — only has_ip: true/false.
 *   4. Optional doPost(e) webhook so NodeMCU v3 can write live Day Status
 *      ("Working" / "Offline") directly into the Google Sheet.
 *
 * Setup (Script Properties — NEVER hardcode tokens in code!):
 *   Project Settings -> Script Properties:
 *     GITHUB_OWNER   = reddykvijay
 *     GITHUB_REPO    = badvel-cctv-map
 *     GITHUB_BRANCH  = main
 *     GITHUB_TOKEN   = github_pat_... (Fine-grained, Contents: Read & write)
 *     SHEET_NAME     = Camera_Locations
 *     NODE_SECRET    = any-random-secret-string (optional, for doPost)
 */

function onOpen() {
  SpreadsheetApp.getUi()
    .createMenu('CCTV Map')
    .addItem('Sync Sheet → GitHub Map Now', 'syncSheetToGitHub')
    .addItem('Enable 15-Min Auto-Sync', 'installAutoSyncTrigger')
    .addItem('Disable Auto-Sync', 'removeAutoSyncTriggers')
    .addToUi();
}

function getProp_(key, fallback) {
  const val = PropertiesService.getScriptProperties().getProperty(key);
  return val || fallback || '';
}

function findCol_(headers, patterns) {
  for (let i = 0; i < headers.length; i++) {
    const h = String(headers[i] || '').toLowerCase().replace(/\s+/g, ' ').trim();
    if (patterns.some(p => h.includes(p))) return i;
  }
  return -1;
}

function parseGps_(val) {
  const m = String(val || '').match(/^\s*(-?\d+(?:\.\d+)?)\s*,\s*(-?\d+(?:\.\d+)?)\s*$/);
  return m ? { lat: parseFloat(m[1]), lng: parseFloat(m[2]) } : null;
}

function syncSheetToGitHub() {
  const owner = getProp_('GITHUB_OWNER', 'reddykvijay');
  const repo = getProp_('GITHUB_REPO', 'badvel-cctv-map');
  const branch = getProp_('GITHUB_BRANCH', 'main');
  const token = getProp_('GITHUB_TOKEN');
  const sheetName = getProp_('SHEET_NAME', 'Camera_Locations');

  if (!token) {
    throw new Error('Missing GITHUB_TOKEN in Apps Script -> Project Settings -> Script Properties.');
  }

  const sheet = SpreadsheetApp.getActiveSpreadsheet().getSheetByName(sheetName);
  if (!sheet) throw new Error('Sheet not found: ' + sheetName);

  const values = sheet.getDataRange().getValues();
  if (values.length < 2) return;

  const headers = values[0];
  const cId = findCol_(headers, ['cam id']);
  const cZone = findCol_(headers, ['zone', 'ward']);
  const cLoc = findCol_(headers, ['location', 'landmark', 'junction']);
  const cGps = findCol_(headers, ['gps', 'lat']);
  const cIp = findCol_(headers, ['ip address', 'ip']);

  if (cId < 0 || cLoc < 0 || cGps < 0) {
    throw new Error('Required columns missing in ' + sheetName);
  }

  // Fetch existing status.json + sha from GitHub to preserve live ping statuses
  const apiUrl = `https://api.github.com/repos/${owner}/${repo}/contents/status.json`;
  const authHeaders = {
    Authorization: `Bearer ${token}`,
    Accept: 'application/vnd.github+json',
    'User-Agent': 'BadvelCCTV-AppsScript'
  };

  let sha = '';
  let oldData = { cameras: [], device: { id: 'nodemcu-ctrl-room-01', online: false, rssi: null, ip_count: 0, heartbeat_min: 15 } };
  const getRes = UrlFetchApp.fetch(`${apiUrl}?ref=${branch}`, { headers: authHeaders, muteHttpExceptions: true });
  if (getRes.getResponseCode() === 200) {
    const meta = JSON.parse(getRes.getContentText());
    sha = meta.sha || '';
    const decoded = Utilities.newBlob(Utilities.base64Decode(meta.content.replace(/\n/g, ''))).getDataAsString();
    oldData = JSON.parse(decoded);
  }

  const existing = {};
  (oldData.cameras || []).forEach(c => { existing[c.id] = c; });

  const cameras = [];
  const counts = { total: 0, online: 0, offline: 0, pending: 0, no_ip: 0 };

  for (let r = 1; r < values.length; r++) {
    const row = values[r];
    const id = String(row[cId] || '').trim();
    const landmark = String(row[cLoc] || '').trim();
    const zone = cZone >= 0 ? String(row[cZone] || '').trim() : '';
    const gps = parseGps_(row[cGps]);
    const ip = cIp >= 0 ? String(row[cIp] || '').trim() : '';

    if (!id || !gps) continue;

    const hasIp = ip.length > 0;
    const prev = existing[id] || {};
    let status = 'no_ip';
    let latencyMs = null;
    let lastSeen = null;

    if (hasIp) {
      if (prev.has_ip && ['online', 'offline', 'pending'].includes(prev.status)) {
        status = prev.status;
        latencyMs = prev.latency_ms ?? null;
        lastSeen = prev.last_seen ?? null;
      } else {
        status = 'pending';
      }
    }

    counts.total++;
    counts[status]++;
    cameras.push({ id, zone, landmark, lat: gps.lat, lng: gps.lng, has_ip: hasIp, status, latency_ms: latencyMs, last_seen: lastSeen });
  }

  // Skip commit if nothing changed
  if (JSON.stringify(oldData.cameras || []) === JSON.stringify(cameras)) {
    Logger.log('No camera changes detected — skipped GitHub commit.');
    return;
  }

  const nowIst = Utilities.formatDate(new Date(), 'Asia/Kolkata', 'yyyy-MM-dd HH:mm');
  const device = oldData.device || {};
  device.ip_count = counts.total - counts.no_ip;

  const newData = {
    project: oldData.project || 'Badvel Town Police CCTV Live Map',
    unit: oldData.unit || 'Badvel Police Department',
    updated_at: new Date().toISOString(),
    updated_ist: `Sheet synced ${nowIst} IST`,
    device,
    summary: counts,
    cameras
  };

  const payload = {
    message: `chore: sync ${counts.total} cameras from Google Sheet`,
    branch,
    content: Utilities.base64Encode(JSON.stringify(newData, null, 2) + '\n', Utilities.Charset.UTF_8)
  };
  if (sha) payload.sha = sha;

  const putRes = UrlFetchApp.fetch(apiUrl, {
    method: 'put',
    contentType: 'application/json',
    headers: authHeaders,
    payload: JSON.stringify(payload),
    muteHttpExceptions: true
  });

  if (putRes.getResponseCode() !== 200 && putRes.getResponseCode() !== 201) {
    throw new Error(`GitHub PUT failed (${putRes.getResponseCode()}): ${putRes.getContentText()}`);
  }
  Logger.log(`Synced ${counts.total} cameras (${device.ip_count} with IP) to GitHub.`);
}

/**
 * Optional webhook for NodeMCU v3 -> Google Sheet updates.
 * POST JSON: { "secret": "...", "updates": [{ "id": "BVL-CAM-01", "status": "online", "latency_ms": 12 }] }
 */
function doPost(e) {
  const expected = getProp_('NODE_SECRET');
  const body = JSON.parse((e.postData && e.postData.contents) || '{}');
  if (expected && body.secret !== expected) {
    return ContentService.createTextOutput(JSON.stringify({ ok: false, error: 'unauthorized' }))
      .setMimeType(ContentService.MimeType.JSON);
  }

  const sheet = SpreadsheetApp.getActiveSpreadsheet().getSheetByName(getProp_('SHEET_NAME', 'Camera_Locations'));
  const values = sheet.getDataRange().getValues();
  const headers = values[0];
  const cId = findCol_(headers, ['cam id']);
  const cStatus = findCol_(headers, ['day status']);
  const cNotes = findCol_(headers, ['notes', 'fault']);

  const rowMap = {};
  for (let r = 1; r < values.length; r++) {
    rowMap[String(values[r][cId] || '').trim()] = r + 1;
  }

  const stamp = Utilities.formatDate(new Date(), 'Asia/Kolkata', 'dd-MMM HH:mm');
  let updated = 0;
  (body.updates || []).forEach(u => {
    const rowIdx = rowMap[u.id];
    if (!rowIdx) return;
    if (cStatus >= 0) {
      sheet.getRange(rowIdx, cStatus + 1).setValue(u.status === 'online' ? 'Working' : 'Offline');
    }
    if (cNotes >= 0 && u.latency_ms != null) {
      sheet.getRange(rowIdx, cNotes + 1).setValue(`Auto-ping ${stamp} IST (${u.latency_ms} ms)`);
    }
    updated++;
  });

  return ContentService.createTextOutput(JSON.stringify({ ok: true, updated }))
    .setMimeType(ContentService.MimeType.JSON);
}

function installAutoSyncTrigger() {
  removeAutoSyncTriggers();
  ScriptApp.newTrigger('syncSheetToGitHub').timeBased().everyMinutes(15).create();
  SpreadsheetApp.getUi().alert('15-minute auto-sync enabled (Sheet → GitHub Map).');
}

function removeAutoSyncTriggers() {
  ScriptApp.getProjectTriggers()
    .filter(t => t.getHandlerFunction() === 'syncSheetToGitHub')
    .forEach(t => ScriptApp.deleteTrigger(t));
}
