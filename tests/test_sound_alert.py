"""Tests for SoundAlert."""

from unittest.mock import patch

from sound_alert import SoundAlert


def test_on_event_beeps_on_fail():
    """A FAIL result should trigger a beep."""
    with patch("sound_alert.winsound") as mock_winsound:
        SoundAlert().on_event("FAIL", {"name": "Tanapoom"})

    mock_winsound.Beep.assert_called_once()


def test_on_event_stays_silent_on_pass():
    """A PASS result should not play anything."""
    with patch("sound_alert.winsound") as mock_winsound:
        SoundAlert().on_event("PASS", {"name": "Tanapoom"})

    mock_winsound.Beep.assert_not_called()
