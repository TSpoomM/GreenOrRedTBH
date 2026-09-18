import time
import uuid
from datetime import datetime

import requests

from config import IP_HY, PASSWORD, USERNAME


URL = f"http://{IP_HY}/ISAPI/AccessControl/AcsEvent?format=json"
POLL_INTERVAL_SECONDS = 1.5
MAX_RESULTS = 50
AUTH = requests.auth.HTTPDigestAuth(USERNAME, PASSWORD)


def to_int(value):
    try:
        return int(value)
    except (TypeError, ValueError):
        return None


def fetch_events(start_time, end_time):
    events = []
    position = 0

    while True:
        body = {
            "AcsEventCond": {
                "searchID": str(uuid.uuid4()),
                "searchResultPosition": position,
                "maxResults": MAX_RESULTS,
                "major": 0,
                "minor": 0,
                "startTime": start_time,
                "endTime": end_time,
            }
        }

        response = requests.post(URL, auth=AUTH, json=body, timeout=5)
        response.raise_for_status()

        data = response.json().get("AcsEvent", {})
        info_list = data.get("InfoList", [])
        events.extend(info_list)

        if info_list:
            print(f"[DEBUG] {info_list}")

        total_matches = data.get("totalMatches", len(info_list))
        position += len(info_list)

        if not info_list or position >= total_matches:
            break

    return events


print("Connecting to Hikvision...")

probe = requests.post(
    URL,
    auth=AUTH,
    json={
        "AcsEventCond": {
            "searchID": str(uuid.uuid4()),
            "searchResultPosition": 0,
            "maxResults": 1,
            "major": 0,
            "minor": 0,
        }
    },
    timeout=5,
)

print("Status:", probe.status_code)

if probe.status_code != 200:
    print("Connection failed")
    raise SystemExit(1)


print("\n========================================")
print(" Hikvision Realtime Face Monitor (polling)")
print("========================================")
print("READY - scan now.\n")


next_start = datetime.now().astimezone()

while True:
    now = datetime.now().astimezone()
    start_str = next_start.isoformat(timespec="seconds")
    end_str = now.isoformat(timespec="seconds")

    try:
        events = fetch_events(start_str, end_str)
    except requests.RequestException as exc:
        print(f"[WARN] request failed: {exc}")
        events = []

    for event in events:
        major_event_type = to_int(event.get("major"))
        sub_event_type = to_int(event.get("minor"))

        if major_event_type == 5 and sub_event_type == 75:
            result = "PASS"
        elif major_event_type == 5 and sub_event_type == 76:
            result = "FAIL"
        else:
            continue

        employee_id = event.get("employeeNoString") or "UNKNOWN"
        name = event.get("name") or "UNKNOWN"
        scanned_at = datetime.now().strftime("%Y-%m-%d %H:%M:%S")

        print(f"{employee_id} | {name} | {result} | {scanned_at}")

    next_start = now
    time.sleep(POLL_INTERVAL_SECONDS)
