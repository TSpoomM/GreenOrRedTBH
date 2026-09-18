"""Console logging of classified face-scan events."""

from datetime import datetime


class EventLogger:  # pylint: disable=too-few-public-methods
    """Prints a classified event in a single log line."""

    @staticmethod
    def log(result, event):
        """Print employee id, name, PASS/FAIL result, and timestamp."""
        employee_id = event.get("employeeNoString") or "UNKNOWN"
        name = event.get("name") or "UNKNOWN"
        scanned_at = datetime.now().strftime("%Y-%m-%d %H:%M:%S")

        print(f"{employee_id} | {name} | {result} | {scanned_at}")
