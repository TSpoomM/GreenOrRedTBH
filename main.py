"""Entry point: wire up the Hikvision client, classifier, monitor, and display."""

import threading

from config import IP_HY, PASSWORD, USERNAME
from event_classifier import FaceEventClassifier
from event_handler import EventHandler
from face_scan_monitor import FaceScanMonitor
from hikvision_client import HikvisionClient
from led_controller import LedController
from scan_display import ScanDisplay
from sound_alert import SoundAlert


def main():
    """Start the monitor and display."""
    ip = IP_HY[0] if isinstance(IP_HY, list) else IP_HY

    client = HikvisionClient(ip, USERNAME, PASSWORD)
    classifier = FaceEventClassifier()
    display = ScanDisplay()
    led = LedController()
    sound = SoundAlert()
    handler = EventHandler(display, led, sound)

    monitor = FaceScanMonitor(
        client,
        classifier,
        on_event=handler.handle,
    )

    monitor_thread = threading.Thread(
        target=monitor.run,
        daemon=True,
    )
    monitor_thread.start()

    display.run()


if __name__ == "__main__":
    main()
