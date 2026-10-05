"""LED/relay controller for an ESP32 connected over serial."""

try:
    import serial
except ImportError:  # pragma: no cover - depends on local installation
    serial = None


class LedController:  # pylint: disable=too-few-public-methods
    """Send PASS/FAIL commands to the ESP32 relay controller."""

    def __init__(
        self,
        port=None,
        baudrate=9600,
        timeout=1,
        serial_connection=None,
    ):
        """Open the ESP32 serial port when configured."""
        self.connection = serial_connection
        self.port = port
        self.baudrate = baudrate

        if self.connection is not None or not port:
            return

        if serial is None:
            print("[LED] pyserial is not installed; serial relay output disabled")
            return

        try:
            self.connection = serial.Serial(port, baudrate, timeout=timeout)
            print(f"[LED] Connected to ESP32 on {port} at {baudrate} baud")
        except serial.SerialException as exc:
            print(f"[LED] Could not open ESP32 serial port {port}: {exc}")

    def on_event(self, result, event):
        """Switch the relay color for this result."""
        color = "GREEN" if result == "PASS" else "RED"
        command = "G" if result == "PASS" else "R"
        name = event.get("name") or event.get("employeeNoString") or "UNKNOWN"

        print(f"[LED] {color} for {name}")

        if self.connection is None:
            return

        try:
            self.connection.write(command.encode("ascii"))
        except OSError as exc:
            print(f"[LED] Could not send {command} to ESP32: {exc}")
