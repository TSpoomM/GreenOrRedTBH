"""Polling loop that watches a Hikvision device for face-scan events."""

import time
from datetime import datetime, timedelta

import requests


class FaceScanMonitor:  # pylint: disable=too-few-public-methods
    """Polls a HikvisionClient, classifies events, and dispatches results."""

    def __init__(self, client, classifier, on_event, poll_interval=1.5, overlap_seconds=5):
        self.client = client
        self.classifier = classifier
        self.on_event = on_event
        self.poll_interval = poll_interval
        self.overlap_seconds = overlap_seconds
        self._seen_serials = set()

    def _is_new(self, event):
        serial = event.get("serialNo")

        if serial is None:
            return True

        if serial in self._seen_serials:
            return False

        self._seen_serials.add(serial)

        if len(self._seen_serials) > 1000:
            self._seen_serials = set(sorted(self._seen_serials)[-500:])

        return True

    def run(self):
        """Connect, then poll for and dispatch new events until interrupted."""
        self.client.connect()

        print("\n========================================")
        print(" Hikvision Realtime Face Monitor (polling)")
        print("========================================")
        print("READY - scan now.\n")

        next_start = datetime.now().astimezone()

        while True:
            now = datetime.now().astimezone()
            query_start = next_start - timedelta(seconds=self.overlap_seconds)
            start_str = query_start.isoformat(timespec="seconds")
            end_str = now.isoformat(timespec="seconds")

            try:
                events = self.client.fetch_events(start_str, end_str)
            except requests.RequestException as exc:
                print(f"[WARN] request failed: {exc}")
                events = []

            for event in events:
                if not self._is_new(event):
                    continue

                result = self.classifier.classify(event)

                if result is None:
                    continue

                self.on_event(result, event)

            next_start = now
            time.sleep(self.poll_interval)
