"""Fan-out of a classified face-scan event to the log, display, and LED."""

from event_logger import EventLogger


class EventHandler:  # pylint: disable=too-few-public-methods
    """Dispatches one classified event to every output sink."""

    def __init__(self, display, led):
        self.display = display
        self.led = led

    def handle(self, result, event):
        """Log the event, then forward it to the display and LED."""
        EventLogger.log(result, event)
        self.display.on_event(result, event)
        self.led.on_event(result, event)
