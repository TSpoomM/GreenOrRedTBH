from datetime import datetime


class EventLogger:
    @staticmethod
    def log(result, event):
        employee_id = event.get("employeeNoString") or "UNKNOWN"
        name = event.get("name") or "UNKNOWN"
        scanned_at = datetime.now().strftime("%Y-%m-%d %H:%M:%S")

        print(f"{employee_id} | {name} | {result} | {scanned_at}")
