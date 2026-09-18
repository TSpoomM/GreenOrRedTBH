"""Fullscreen green/red indicator for PASS/FAIL face-scan results."""

import queue
import tkinter as tk


class ScanDisplay:
    """Shows green on PASS, red on FAIL, then fades back to an idle screen."""

    IDLE_COLOR = "#222222"
    PASS_COLOR = "#0a8a0a"
    FAIL_COLOR = "#c40000"
    RESET_MS = 3000

    def __init__(self, title="Face Scan Monitor"):
        self._queue = queue.Queue()
        self._reset_job = None

        self._root = tk.Tk()
        self._root.title(title)
        self._root.attributes("-fullscreen", True)
        self._root.bind("<Escape>", lambda _event: self._root.destroy())
        self._root.configure(bg=self.IDLE_COLOR)

        self._label = tk.Label(
            self._root,
            text="READY",
            font=("Segoe UI", 72, "bold"),
            fg="white",
            bg=self.IDLE_COLOR,
        )
        self._label.pack(fill="both", expand=True)

        self._poll_queue()

    def on_event(self, result, event):
        """Thread-safe callback: queue a result for the UI thread to render."""
        name = event.get("name") or event.get("employeeNoString") or "UNKNOWN"
        self._queue.put((result, name))

    def _poll_queue(self):
        try:
            while True:
                result, name = self._queue.get_nowait()
                self._render(result, name)
        except queue.Empty:
            pass

        self._root.after(100, self._poll_queue)

    def _render(self, result, name):
        color = self.PASS_COLOR if result == "PASS" else self.FAIL_COLOR

        self._label.config(bg=color, text=f"{result}\n{name}")
        self._root.configure(bg=color)

        if self._reset_job is not None:
            self._root.after_cancel(self._reset_job)

        self._reset_job = self._root.after(self.RESET_MS, self._reset)

    def _reset(self):
        self._label.config(bg=self.IDLE_COLOR, text="READY")
        self._root.configure(bg=self.IDLE_COLOR)
        self._reset_job = None

    def run(self):
        """Start the Tkinter main loop (blocks until the window closes)."""
        self._root.mainloop()
