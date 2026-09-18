"""Tests for FaceScanMonitor's polling loop."""

from unittest.mock import MagicMock, patch

import pytest
import requests

from face_scan_monitor import FaceScanMonitor


class _StopLoop(Exception):
    """Raised from a patched time.sleep to break the monitor's infinite loop."""


def _make_monitor(client=None, classifier=None, on_event=None, **kwargs):
    client = client or MagicMock()
    classifier = classifier or MagicMock()
    on_event = on_event or MagicMock()

    return FaceScanMonitor(client, classifier, on_event, **kwargs), client, classifier, on_event


def test_run_connects_and_dispatches_classified_events():
    """A classified event should reach on_event; an unclassified one should not."""
    events = [{"serialNo": 1, "tag": "keep"}, {"serialNo": 2, "tag": "drop"}]
    monitor, client, classifier, on_event = _make_monitor()
    client.fetch_events.return_value = events
    classifier.classify.side_effect = lambda event: "PASS" if event["tag"] == "keep" else None

    with patch("face_scan_monitor.time.sleep", side_effect=_StopLoop):
        with pytest.raises(_StopLoop):
            monitor.run()

    client.connect.assert_called_once()
    on_event.assert_called_once_with("PASS", events[0])


def test_run_does_not_reprocess_same_serial_across_polls():
    """Overlapping poll windows must not double-dispatch the same event."""
    batch1 = [{"serialNo": 1}]
    batch2 = [{"serialNo": 1}, {"serialNo": 2}]
    monitor, client, classifier, on_event = _make_monitor()
    client.fetch_events.side_effect = [batch1, batch2]
    classifier.classify.return_value = "PASS"

    call_count = {"n": 0}

    def fake_sleep(_seconds):
        call_count["n"] += 1
        if call_count["n"] >= 2:
            raise _StopLoop

    with patch("face_scan_monitor.time.sleep", side_effect=fake_sleep):
        with pytest.raises(_StopLoop):
            monitor.run()

    assert on_event.call_count == 2
    on_event.assert_any_call("PASS", batch1[0])
    on_event.assert_any_call("PASS", batch2[1])


def test_run_survives_request_exception_and_keeps_polling():
    """A failed fetch should be logged and skipped, not crash the loop."""
    monitor, client, _, on_event = _make_monitor()
    client.fetch_events.side_effect = requests.RequestException("network down")

    with patch("face_scan_monitor.time.sleep", side_effect=_StopLoop):
        with pytest.raises(_StopLoop):
            monitor.run()

    on_event.assert_not_called()


def test_is_new_deduplicates_by_serial():
    """The same serialNo should only be considered new once."""
    monitor, *_ = _make_monitor()

    assert monitor._is_new({"serialNo": 1}) is True  # pylint: disable=protected-access
    assert monitor._is_new({"serialNo": 1}) is False  # pylint: disable=protected-access
    assert monitor._is_new({"serialNo": 2}) is True  # pylint: disable=protected-access


def test_is_new_treats_missing_serial_as_always_new():
    """Events without a serialNo (shouldn't happen, but just in case) are never deduped."""
    monitor, *_ = _make_monitor()

    assert monitor._is_new({}) is True  # pylint: disable=protected-access
    assert monitor._is_new({}) is True  # pylint: disable=protected-access


def test_is_new_prunes_seen_serials_to_bound_memory():
    """The seen-serials set should not grow without bound over a long run."""
    monitor, *_ = _make_monitor()
    total_serials = 5000

    for serial in range(total_serials):
        monitor._is_new({"serialNo": serial})  # pylint: disable=protected-access

    # pylint: disable-next=protected-access
    assert len(monitor._seen_serials) <= 1000
    assert len(monitor._seen_serials) < total_serials  # pylint: disable=protected-access
