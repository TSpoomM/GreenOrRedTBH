"""Placeholder LED controller until real hardware is wired up."""


class LedController:  # pylint: disable=too-few-public-methods
    """Stub that logs what the LED would do; swap in real hardware calls later."""

    def on_event(self, result, event):
        """Print which color the LED would switch to for this result."""
        color = "GREEN" if result == "PASS" else "RED"
        name = event.get("name") or event.get("employeeNoString") or "UNKNOWN"

        print(f"[LED] {color} for {name}")
