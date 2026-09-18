"""Tests for EventLogger."""

from event_logger import EventLogger


def test_log_prints_expected_fields(capsys):
    """The log line includes employee id, name, and result."""
    EventLogger.log("PASS", {"employeeNoString": "10638", "name": "Tanapoom"})

    out = capsys.readouterr().out

    assert "10638" in out
    assert "Tanapoom" in out
    assert "PASS" in out


def test_log_falls_back_to_unknown_for_missing_fields(capsys):
    """Missing employee id / name still produce a log line, not a crash."""
    EventLogger.log("FAIL", {})

    out = capsys.readouterr().out

    assert "UNKNOWN" in out
    assert "FAIL" in out
