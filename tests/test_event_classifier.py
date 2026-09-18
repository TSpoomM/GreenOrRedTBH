"""Tests for FaceEventClassifier."""

from event_classifier import FaceEventClassifier


def test_classify_pass():
    """major=5, minor=75 is a PASS."""
    classifier = FaceEventClassifier()

    assert classifier.classify({"major": 5, "minor": 75}) == "PASS"


def test_classify_fail():
    """major=5, minor=76 is a FAIL."""
    classifier = FaceEventClassifier()

    assert classifier.classify({"major": 5, "minor": 76}) == "FAIL"


def test_classify_wrong_major_is_ignored():
    """Events outside the access-control major type are ignored."""
    classifier = FaceEventClassifier()

    assert classifier.classify({"major": 3, "minor": 75}) is None


def test_classify_unrelated_minor_is_ignored():
    """Access-control events that aren't pass/fail (e.g. door status) are ignored."""
    classifier = FaceEventClassifier()

    assert classifier.classify({"major": 5, "minor": 21}) is None


def test_classify_missing_fields():
    """An event with no major/minor at all is ignored, not an error."""
    classifier = FaceEventClassifier()

    assert classifier.classify({}) is None


def test_classify_non_numeric_values():
    """Garbage major/minor values are ignored rather than raising."""
    classifier = FaceEventClassifier()

    assert classifier.classify({"major": "oops", "minor": 75}) is None
    assert classifier.classify({"major": 5, "minor": None}) is None
