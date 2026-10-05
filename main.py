"""Entry point: wire up the Hikvision client, classifier, monitor, and display."""

import threading

import config
from event_classifier import FaceEventClassifier
from event_handler import EventHandler
from face_scan_monitor import FaceScanMonitor
from hikvision_client import HikvisionClient
from led_controller import LedController
from scan_display import ScanDisplay
from sound_alert import SoundAlert


def main():
    """Start the monitor and display."""
    ip = config.IP_HY[0] if isinstance(config.IP_HY, list) else config.IP_HY

    client = HikvisionClient(ip, config.USERNAME, config.PASSWORD)
    classifier = FaceEventClassifier()
    display = ScanDisplay()
    led = LedController(
        port=getattr(config, "ESP32_SERIAL_PORT", None),
        baudrate=getattr(config, "ESP32_BAUDRATE", 9600),
    )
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
