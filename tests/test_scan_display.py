"""Tests for ScanDisplay. Skipped automatically if no GUI display is available."""

import pytest

from scan_display import ScanDisplay


@pytest.fixture(name="display")
def display_fixture():
    """A real ScanDisplay window, torn down after each test."""
    try:
        widget = ScanDisplay()
    except Exception as exc:  # pylint: disable=broad-except
        pytest.skip(f"Tkinter display not available: {exc}")
        return

    yield widget
    widget._root.destroy()  # pylint: disable=protected-access


def test_on_event_queues_result_and_name(display):
    """on_event should be a thin, thread-safe queue push, not do UI work itself."""
    display.on_event("PASS", {"name": "Tanapoom"})

    result, name = display._queue.get_nowait()  # pylint: disable=protected-access

    assert result == "PASS"
    assert name == "Tanapoom"


def test_on_event_falls_back_to_employee_id(display):
    """When name is missing, fall back to employeeNoString, then UNKNOWN."""
    display.on_event("FAIL", {"employeeNoString": "10638"})

    _, name = display._queue.get_nowait()  # pylint: disable=protected-access

    assert name == "10638"


def test_render_pass_sets_green_background(display):
    """Rendering a PASS should switch the label to the pass color."""
    display._render("PASS", "Tanapoom")  # pylint: disable=protected-access

    assert display._label.cget("bg") == display.PASS_COLOR  # pylint: disable=protected-access
    assert "PASS" in display._label.cget("text")  # pylint: disable=protected-access


def test_render_fail_sets_red_background(display):
    """Rendering a FAIL should switch the label to the fail color."""
    display._render("FAIL", "Tanapoom")  # pylint: disable=protected-access

    assert display._label.cget("bg") == display.FAIL_COLOR  # pylint: disable=protected-access


def test_reset_restores_idle_state(display):
    """After a reset, the display should return to the idle color and text."""
    display._render("PASS", "Tanapoom")  # pylint: disable=protected-access
    display._reset()  # pylint: disable=protected-access

    assert display._label.cget("bg") == display.IDLE_COLOR  # pylint: disable=protected-access
    assert display._label.cget("text") == "READY"  # pylint: disable=protected-access
