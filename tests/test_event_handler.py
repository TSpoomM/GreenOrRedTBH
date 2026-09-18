"""Tests for EventHandler."""

from unittest.mock import MagicMock, patch

from event_handler import EventHandler


def test_handle_dispatches_to_logger_display_and_led():
    """One event should reach the logger, the display, and the LED, unchanged."""
    display = MagicMock()
    led = MagicMock()
    handler = EventHandler(display, led)
    event = {"name": "Tanapoom", "employeeNoString": "10638"}

    with patch("event_handler.EventLogger") as mock_logger:
        handler.handle("PASS", event)

    mock_logger.log.assert_called_once_with("PASS", event)
    display.on_event.assert_called_once_with("PASS", event)
    led.on_event.assert_called_once_with("PASS", event)
