"""Entry point: wire up the Hikvision client, classifier, and monitor."""

from config import IP_HY, PASSWORD, USERNAME
from event_classifier import FaceEventClassifier
from event_logger import EventLogger
from face_scan_monitor import FaceScanMonitor
from hikvision_client import HikvisionClient


if __name__ == "__main__":
    client = HikvisionClient(IP_HY, USERNAME, PASSWORD)
    classifier = FaceEventClassifier()
    monitor = FaceScanMonitor(client, classifier, on_event=EventLogger.log)
    monitor.run()
