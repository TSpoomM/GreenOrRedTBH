"""Tests for the LedController stub."""

from led_controller import LedController


def test_on_event_pass_reports_green(capsys):
    """PASS results should map to the green LED."""
    LedController().on_event("PASS", {"name": "Tanapoom"})

    out = capsys.readouterr().out

    assert "GREEN" in out
    assert "Tanapoom" in out


def test_on_event_fail_reports_red(capsys):
    """FAIL results should map to the red LED."""
    LedController().on_event("FAIL", {"employeeNoString": "10638"})

    out = capsys.readouterr().out

    assert "RED" in out
    assert "10638" in out
