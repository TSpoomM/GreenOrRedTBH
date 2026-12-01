"""Hikvision device settings.

Credentials live in config_local.py, which is NOT in git.
First time: copy config_local.example.py to config_local.py and fill in the real values.
"""

IP_HY = [
  "10.3.8.39",
  ]
USERNAME = "CHANGE_ME"
PASSWORD = "CHANGE_ME"

try:
    from config_local import *  # noqa: F401,F403  (overrides the values above)
except ImportError:
    pass
