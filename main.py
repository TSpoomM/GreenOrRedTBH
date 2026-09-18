from config import IP_HY, PASSWORD, USERNAME
from event_classifier import FaceEventClassifier
from event_logger import EventLogger
from face_scan_monitor import FaceScanMonitor
from hikvision_client import HikvisionClient


def main():
    client = HikvisionClient(IP_HY, USERNAME, PASSWORD)
    classifier = FaceEventClassifier()
    monitor = FaceScanMonitor(client, classifier, on_event=EventLogger.log)
    monitor.run()


if __name__ == "__main__":
    main()
