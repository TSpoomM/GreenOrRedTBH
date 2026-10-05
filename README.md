# GreenOrRedTBH

Watches a Hikvision access-control device in near real time and shows PASS
(green) / FAIL (red) for each face scan — on the console, on a fullscreen
display, and (once real hardware is wired up) on a physical LED.

## How it works

The device's push stream (`/ISAPI/Event/notification/alertStream`) replays
its entire unconsumed event backlog on every connection, which made "real
time" monitoring unreliable — old scans from months ago would surface as if
they'd just happened. Instead, this project **polls** the device's event
search API (`/ISAPI/AccessControl/AcsEvent`) every ~1.5 seconds for events
in the last `[previous poll time, now]` window (with a few seconds of
overlap, since the device indexes events with a small delay). Duplicate
events from the overlap are filtered out using the device's `serialNo`.

Each event with `major=5` and `minor=75`/`76` is classified as `PASS`/`FAIL`
and forwarded to whichever output(s) are wired up.

## Structure

One class per file, each with a single job:

| File | Class | Responsibility |
|---|---|---|
| `hikvision_client.py` | `HikvisionClient` | Talks to the device's HTTP API: connect probe, paginated event search |
| `event_classifier.py` | `FaceEventClassifier` | Maps a raw event's `major`/`minor` to `PASS` / `FAIL` / `None` |
| `face_scan_monitor.py` | `FaceScanMonitor` | Runs the polling loop, de-duplicates events, dispatches classified ones |
| `event_handler.py` | `EventHandler` | Fans one classified event out to every output sink |
| `event_logger.py` | `EventLogger` | Prints `id | name | result | time` to the console |
| `scan_display.py` | `ScanDisplay` | Fullscreen Tkinter window, green on PASS / red on FAIL |
| `led_controller.py` | `LedController` | Sends PASS/FAIL serial commands to the ESP32 relay controller when `ESP32_SERIAL_PORT` is configured |
| `sound_alert.py` | `SoundAlert` | Plays a system alert sound (Windows `winsound`) on FAIL only |
| `config.py` | — | Device credentials (gitignored — not committed) |
| `main.py` | — | Wires everything together and starts the app |

`FaceScanMonitor` runs on a background thread; `ScanDisplay` owns the main
thread's Tkinter event loop (required by Tkinter). Results cross threads
through a queue inside `ScanDisplay`.

## Setup

```
python -m venv env
env\Scripts\activate
pip install -r requirements.txt
```

Create `config.py` in the project root (not committed):

```python
IP_HY = "your-IP"
USERNAME = "CHANGE_ME"
PASSWORD = "CHANGE_ME"

# Optional: enable ESP32 relay output over USB serial.
# Check the port in Arduino IDE > Tools > Port.
ESP32_SERIAL_PORT = "COM3"
ESP32_BAUDRATE = 9600
```

## Run

```
python main.py
```

Opens a fullscreen window (press `Esc` to close) and starts polling. Scan a
face on the device — the window turns green (PASS) or red (FAIL), the
console logs the event, and the LED stub prints what it would do.


## Tests

```
pytest
```

Covers classification, logging, event fan-out, the HTTP client (mocked, no
real network calls), the polling/de-duplication logic, and the display
(skipped automatically if no GUI display is available, e.g. over SSH).

## Known limitations

- Single device only — `config.py` can hold a list of IPs already, but only
  the first is used for now. Multi-device (one `FaceScanMonitor` thread per
  device) is a planned next step.
- `LedController` is a stub; no physical hardware is connected yet.
