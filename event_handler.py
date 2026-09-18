"""Fan-out of a classified face-scan event to the log, display, LED, and sound."""

from event_logger import EventLogger


class EventHandler:  # pylint: disable=too-few-public-methods
    """Dispatches one classified event to every output sink."""

    def __init__(self, display, led, sound):
        self.display = display
        self.led = led
        self.sound = sound

    def handle(self, result, event):
        """Log the event, then forward it to the display, LED, and sound alert."""
        EventLogger.log(result, event)
        self.display.on_event(result, event)
        self.led.on_event(result, event)
        self.sound.on_event(result, event)
