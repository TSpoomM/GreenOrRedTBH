"""HTTP client for a Hikvision device's AcsEvent search API."""

import uuid

import requests


class HikvisionClient:
    """Talks to one Hikvision device's ISAPI AccessControl/AcsEvent endpoint."""

    def __init__(self, ip, username, password, max_results=50):
        self.url = f"http://{ip}/ISAPI/AccessControl/AcsEvent?format=json"
        self.auth = requests.auth.HTTPDigestAuth(username, password)
        self.max_results = max_results

    def connect(self):
        """Probe the device and raise ConnectionError if it's unreachable."""
        print("Connecting to Hikvision...")

        response = requests.post(
            self.url,
            auth=self.auth,
            json={"AcsEventCond": {
                "searchID": str(uuid.uuid4()),
                "searchResultPosition": 0,
                "maxResults": 1,
                "major": 0,
                "minor": 0,
            }},
            timeout=5,
        )

        print("Status:", response.status_code)

        if response.status_code != 200:
            raise ConnectionError(f"Connection failed with status {response.status_code}")

    def _search(self, position, start_time=None, end_time=None):
        cond = {
            "searchID": str(uuid.uuid4()),
            "searchResultPosition": position,
            "maxResults": self.max_results,
            "major": 0,
            "minor": 0,
        }

        if start_time is not None:
            cond["startTime"] = start_time
        if end_time is not None:
            cond["endTime"] = end_time

        response = requests.post(self.url, auth=self.auth, json={"AcsEventCond": cond}, timeout=5)
        response.raise_for_status()

        return response.json().get("AcsEvent", {})

    def fetch_events(self, start_time, end_time):
        """Return all AcsEvent records between start_time and end_time, paginated."""
        events = []
        position = 0

        while True:
            data = self._search(position, start_time, end_time)
            info_list = data.get("InfoList", [])
            events.extend(info_list)

            total_matches = data.get("totalMatches", len(info_list))
            position += len(info_list)

            if not info_list or position >= total_matches:
                break

        return events
