import time
from datetime import datetime

import requests


class FaceScanMonitor:
    def __init__(self, client, classifier, on_event, poll_interval=1.5):
        self.client = client
        self.classifier = classifier
        self.on_event = on_event
        self.poll_interval = poll_interval

    def run(self):
        self.client.connect()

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
                events = self.client.fetch_events(start_str, end_str)
            except requests.RequestException as exc:
                print(f"[WARN] request failed: {exc}")
                events = []

            for event in events:
                result = self.classifier.classify(event)

                if result is None:
                    continue

                self.on_event(result, event)

            next_start = now
            time.sleep(self.poll_interval)
