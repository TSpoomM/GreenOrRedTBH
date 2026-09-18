"""Audible alert played when a scan fails."""

import winsound


class SoundAlert:  # pylint: disable=too-few-public-methods
    """Plays a beep whenever a scan result is FAIL.

    Uses winsound.Beep instead of a system sound alias: aliases (e.g.
    "SystemExclamation") depend on the user's Windows sound scheme and stay
    silent with no error if that scheme has no sound assigned.
    """

    FREQUENCY_HZ = 2500
    DURATION_MS = 500

    def on_event(self, result, event):  # pylint: disable=unused-argument
        """Play the alert beep if the result is FAIL."""
        if result != "FAIL":
            return

        winsound.Beep(self.FREQUENCY_HZ, self.DURATION_MS)
