class FaceEventClassifier:
    ACCESS_MAJOR = 5
    PASS_MINOR = 75
    FAIL_MINOR = 76

    @staticmethod
    def _to_int(value):
        try:
            return int(value)
        except (TypeError, ValueError):
            return None

    def classify(self, event):
        major = self._to_int(event.get("major"))
        minor = self._to_int(event.get("minor"))

        if major != self.ACCESS_MAJOR:
            return None
        if minor == self.PASS_MINOR:
            return "PASS"
        if minor == self.FAIL_MINOR:
            return "FAIL"

        return None
