"""Tests for HikvisionClient."""

from unittest.mock import MagicMock, patch

import pytest
import requests

from hikvision_client import HikvisionClient


@pytest.fixture(name="client")
def client_fixture():
    """A client pointed at a fake device, with a small page size to force pagination."""
    return HikvisionClient("10.0.0.1", "admin", "secret", max_results=2)


def test_connect_success_does_not_raise(client):
    """A 200 response from the probe should not raise."""
    fake_response = MagicMock(status_code=200)

    with patch("hikvision_client.requests.post", return_value=fake_response) as mock_post:
        client.connect()

    mock_post.assert_called_once()


def test_connect_failure_raises_connection_error(client):
    """A non-200 response from the probe should raise ConnectionError."""
    fake_response = MagicMock(status_code=401)

    with patch("hikvision_client.requests.post", return_value=fake_response):
        with pytest.raises(ConnectionError):
            client.connect()


def test_fetch_events_single_page(client):
    """A result under one page size should not trigger a second request."""
    fake_response = MagicMock(status_code=200)
    fake_response.json.return_value = {
        "AcsEvent": {"totalMatches": 1, "InfoList": [{"major": 5, "minor": 75}]}
    }

    with patch("hikvision_client.requests.post", return_value=fake_response) as mock_post:
        events = client.fetch_events("2026-01-01T00:00:00+07:00", "2026-01-01T00:00:05+07:00")

    assert events == [{"major": 5, "minor": 75}]
    assert mock_post.call_count == 1


def test_fetch_events_follows_pagination(client):
    """Results spanning more than one page should be concatenated in order."""
    page1 = MagicMock(status_code=200)
    page1.json.return_value = {
        "AcsEvent": {"totalMatches": 3, "InfoList": [{"serialNo": 1}, {"serialNo": 2}]}
    }
    page2 = MagicMock(status_code=200)
    page2.json.return_value = {
        "AcsEvent": {"totalMatches": 3, "InfoList": [{"serialNo": 3}]}
    }

    with patch("hikvision_client.requests.post", side_effect=[page1, page2]) as mock_post:
        events = client.fetch_events("start", "end")

    assert [event["serialNo"] for event in events] == [1, 2, 3]
    assert mock_post.call_count == 2


def test_fetch_events_empty_result_returns_empty_list(client):
    """A response with no InfoList should yield an empty list, not an error."""
    empty_response = MagicMock(status_code=200)
    empty_response.json.return_value = {"AcsEvent": {}}

    with patch("hikvision_client.requests.post", return_value=empty_response):
        events = client.fetch_events("start", "end")

    assert not events


def test_fetch_events_raises_on_http_error(client):
    """An HTTP error status should propagate as an exception, not be swallowed."""
    error_response = MagicMock(status_code=500)
    error_response.raise_for_status.side_effect = requests.HTTPError("boom")

    with patch("hikvision_client.requests.post", return_value=error_response):
        with pytest.raises(requests.HTTPError):
            client.fetch_events("start", "end")
