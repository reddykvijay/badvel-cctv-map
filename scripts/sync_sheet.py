#!/usr/bin/env python3
"""Sync Badvel Police CCTV Camera_Locations from Google Sheet -> status.json.

Privacy guarantee:
  - Internal LAN IPs are NEVER written to status.json or stdout.
  - Only has_ip (true/false) is derived from the IP Address column.
  - Existing live ping fields (status, latency_ms, last_seen) are preserved
    when has_ip remains true.
"""
import json
import pathlib
import re
import subprocess
import sys
from datetime import datetime, timezone, timedelta

SPREADSHEET_ID = "1ROHjxiha0L3IIWO3C_Qk1pyYvRYhMH4oFDmnl9f35AY"
RANGE = "Camera_Locations!A1:Z100"
REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
STATUS_PATH = REPO_ROOT / "status.json"
INO_PATH = REPO_ROOT / "nodemcu" / "badvel_cctv_ping" / "badvel_cctv_ping.ino"

IST = timezone(timedelta(hours=5, minutes=30))


def find_col(headers, patterns):
    for i, h in enumerate(headers):
        norm = re.sub(r"\s+", " ", h.strip().lower())
        if any(p in norm for p in patterns):
            return i
    return None


def parse_gps(val):
    if not val:
        return None, None
    m = re.match(r"^\s*(-?\d+(?:\.\d+)?)\s*,\s*(-?\d+(?:\.\d+)?)\s*$", str(val))
    if not m:
        return None, None
    return float(m.group(1)), float(m.group(2))


def main():
    raw = subprocess.check_output(
        ["gsheets", "readonly", "read", SPREADSHEET_ID, RANGE, "--json"],
        text=True,
    )
    rows = json.loads(raw)
    if not rows:
        print("No rows returned from Google Sheet.", file=sys.stderr)
        sys.exit(1)

    headers = rows[0]
    c_id = find_col(headers, ["cam id"])
    c_zone = find_col(headers, ["zone", "ward"])
    c_loc = find_col(headers, ["location", "landmark", "junction"])
    c_gps = find_col(headers, ["gps", "lat"])
    c_ip = find_col(headers, ["ip address", "ip"])

    if c_id is None or c_loc is None or c_gps is None:
        print(f"Missing required columns in headers: {headers}", file=sys.stderr)
        sys.exit(1)

    existing = {}
    old_data = {}
    if STATUS_PATH.exists():
        old_data = json.loads(STATUS_PATH.read_text())
        for cam in old_data.get("cameras", []):
            existing[cam["id"]] = cam

    cameras = []
    counts = {"total": 0, "online": 0, "offline": 0, "pending": 0, "no_ip": 0}
    newly_ip_ready = 0

    for row in rows[1:]:
        def get(idx):
            return row[idx].strip() if (idx is not None and idx < len(row) and row[idx] is not None) else ""

        cam_id = get(c_id)
        landmark = get(c_loc)
        gps_str = get(c_gps)
        zone = get(c_zone)
        ip_str = get(c_ip)

        if not cam_id or (not landmark and not gps_str and not ip_str):
            continue

        lat, lng = parse_gps(gps_str)
        if lat is None or lng is None:
            continue

        has_ip = bool(ip_str)
        prev = existing.get(cam_id, {})

        if not has_ip:
            status = "no_ip"
            latency_ms = None
            last_seen = None
        else:
            prev_status = prev.get("status")
            if prev.get("has_ip") and prev_status in ("online", "offline", "pending"):
                status = prev_status
                latency_ms = prev.get("latency_ms")
                last_seen = prev.get("last_seen")
            else:
                status = "pending"
                latency_ms = None
                last_seen = None
                newly_ip_ready += 1

        counts["total"] += 1
        counts[status] += 1

        cameras.append({
            "id": cam_id,
            "zone": zone,
            "landmark": landmark,
            "lat": lat,
            "lng": lng,
            "has_ip": has_ip,
            "status": status,
            "latency_ms": latency_ms,
            "last_seen": last_seen,
        })

    # Compare metadata/status without touching updated_ist unless something changed
    old_cams = old_data.get("cameras", [])
    if json.dumps(old_cams, sort_keys=True) == json.dumps(cameras, sort_keys=True):
        print("NO_CHANGES")
        return

    now_ist = datetime.now(IST)
    device = old_data.get("device", {
        "id": "nodemcu-ctrl-room-01",
        "online": False,
        "rssi": None,
        "ip_count": 0,
        "heartbeat_min": 15,
    })
    device["ip_count"] = counts["total"] - counts["no_ip"]

    new_data = {
        "project": old_data.get("project", "Badvel Town Police CCTV Live Map"),
        "unit": old_data.get("unit", "Badvel Police Department"),
        "updated_at": now_ist.isoformat(),
        "updated_ist": f"Sheet synced {now_ist.strftime('%Y-%m-%d %H:%M IST')}",
        "device": device,
        "summary": counts,
        "cameras": cameras,
    }

    STATUS_PATH.write_text(json.dumps(new_data, indent=2) + "\n")
    print(f"SYNCED: total={counts['total']} ip_ready={device['ip_count']} no_ip={counts['no_ip']} newly_ip_ready={newly_ip_ready}")


if __name__ == "__main__":
    main()
