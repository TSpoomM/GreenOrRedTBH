#include <Wire.h>
#include <LiquidCrystal_PCF8574.h>

#include <ArduinoJson.h>
#include <ArduinoOTA.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <MD5Builder.h>
#include <Preferences.h>
#include <Update.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_attr.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_wifi.h>
#include <sys/time.h>
#include <time.h>

// ------------------------- Secrets -------------------------
// WiFi / OTA / camera passwords live in secrets.h, which is NOT in git.
// First time: copy secrets.example.h to secrets.h and fill in the real values.
#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "secrets.h missing: copy secrets.example.h to secrets.h and fill in the passwords"
#endif

// ------------------------- User config -------------------------
// The board and the Hikvision camera BOTH join this WiFi router (2.4 GHz, no internet needed).
// On the Hikvision device: Network -> Wi-Fi -> join WIFI_SSID (secrets.h).
const char* MDNS_NAME = "tbh-cam";               // -> http://tbh-cam.local (web log)
// WIFI_POWER_8_5dBm / 11dBm / 13dBm / 15dBm / 17dBm / 19_5dBm (max)
const wifi_power_t WIFI_TX_POWER = WIFI_POWER_15dBm;

// Camera IP:
//  ""             -> the board searches the WiFi for the camera and remembers it (recommended)
//  "192.168.50.10"-> always use this IP (set a DHCP reservation for the camera in the router)
const char* CAMERA_STATIC_IP = "";
const uint16_t CAMERA_SCAN_CONNECT_MS = 150;        // per-address connect timeout while searching
const unsigned long CAMERA_SCAN_RETRY_MS = 30000UL; // wait between searches

// Match the Hikvision device's local timezone. Change both values if it is elsewhere.
const char* TZ_INFO = "ICT-7";
const char* ISO_TIME_OFFSET = "+07:00";  // fallback only; the camera's own offset is used once read

// GPIO 34/35 are input-only on ESP32, so the relays are on 16/17.
// (Do not use 16/17 on ESP32-WROVER or modules with PSRAM - they are used by the PSRAM.)
const int RELAY_GREEN_PIN = 16;
const int RELAY_RED_PIN = 17;
const int BUZZER_PIN = 21;
const int LCD_SDA_PIN = 25;
const int LCD_SCL_PIN = 26;
LiquidCrystal_PCF8574 lcd(0x27);

// If your relay board is active-low, swap these two values.
const int RELAY_ON = HIGH;
const int RELAY_OFF = LOW;

const int BUZZER_FREQUENCY_HZ = 3000;
const unsigned long READY_DURATION_MS = 5000;
const int SCAN_BLINK_COUNT = 5;
const int SCAN_BLINK_MS = 250;  // Time on and time off between flashes.

// Manual relay commands over USB serial ("G" + Enter etc.).
// Keep false in production: with the board powered without USB the RX pin floats and
// relay noise could be read as a command.
const bool ENABLE_SERIAL_COMMANDS = false;

const unsigned long POLL_INTERVAL_MS = 1000;
const uint16_t HTTP_TIMEOUT_MS = 2500;          // camera normally answers in ~0.1 s
const uint16_t HTTP_CONNECT_TIMEOUT_MS = 1500;

// Print one diagnostic line per poll (Serial only) and a summary every N polls.
const bool ENABLE_POLL_LOG = true;
const int STATS_EVERY_POLLS = 60;
const unsigned long CAMERA_RETRY_INTERVAL_MS = 5000;
const int OVERLAP_SECONDS = 5;
const int MAX_RESULTS = 20;
const size_t SEEN_SERIAL_COUNT = 500;
const uint32_t CPU_FREQ_MHZ = 160;

// Watchdog - restart the board if loop() or the web task does not respond for this long.
const uint32_t WDT_TIMEOUT_S = 30;

// When the camera was unreachable, go back at most this far to fetch missed events.
const int MAX_CATCHUP_SECONDS = 60;  // covers a self-restart (~30 s) without losing scans

// Re-sync the ESP32 clock from the camera periodically.
const unsigned long CLOCK_RESYNC_INTERVAL_MS = 3600000UL;  // 1 hour
const unsigned long CLOCK_RESYNC_RETRY_MS = 60000UL;       // retry after a failed re-sync

// After this many failed polls with "connection refused", search the WiFi for the camera again.
const int FAILS_KICK_CAMERA = 30;
// After this many consecutive read timeouts (-11), restart the board.
const int FAILS_RESTART_ON_TIMEOUT = 8;   // ~30 s of timeouts at 1 s polling
// Same for failed clock syncs at start-up (retried every 5 s -> about 1.5 minutes).
const int CLOCK_FAILS_RESTART = 18;
// Wrong camera password: slow down so the camera does not lock the account.
const unsigned long AUTH_FAIL_POLL_MS = 30000UL;

// WiFi down: restart the WiFi connection every minute, restart the board after 5 minutes.
const unsigned long WIFI_REKICK_MS = 60000UL;
const unsigned long WIFI_RESTART_MS = 300000UL;

// Relay switching noise can garble the LCD; re-initialise it after every light sequence
// and at least this often.
const unsigned long LCD_REFRESH_MS = 60000UL;

// A firmware upload with no data for this long is treated as dead.
const unsigned long OTA_STALE_MS = 60000UL;

// Heap guard (restart before memory runs out or gets too fragmented).
const unsigned long HEAP_CHECK_INTERVAL_MS = 30000;
const uint32_t HEAP_MIN_FREE_BYTES = 20000;
const uint32_t HEAP_MIN_BLOCK_BYTES = 10000;  // largest single allocation still possible

// Declared before the first function so Arduino's auto-generated prototypes can see it.
enum LightSignal : uint8_t { GREEN_SIGNAL, RED_SIGNAL, BOTH_SIGNAL, READY_SIGNAL, OFF_SIGNAL };

// Cached camera Digest challenge (declared here for the same reason).
struct DigestState {
  String realm;
  String nonce;
  String opaque;
  String algorithm;
  bool qopAuth = false;
  char ha1[33] = "";   // MD5(user:realm:password), computed once per challenge
  uint32_t nc = 0;

  bool valid() const { return nonce.length() > 0; }
  void clear()
  {
    realm = nonce = opaque = algorithm = "";
    qopAuth = false;
    ha1[0] = '\0';
    nc = 0;
  }
};
DigestState acsDigest;

// ------------------------- Web log -------------------------
// Everything printed with Log.* goes to Serial AND to a RAM ring buffer that is shown at
// http://<board IP> or http://tbh-cam.local (same WiFi). Successful poll lines go to
// Serial only, so the buffer keeps hours of the important lines (errors, scans, stats).
// The buffer survives software restarts / watchdog / brownout resets (not unplugging power).
const size_t LOG_BUFFER_SIZE = 16384;
const uint32_t LOG_MAGIC = 0x544C4F47;  // "TLOG"

struct LogRing {
  uint32_t magic;
  uint32_t head;
  uint32_t used;
  char data[LOG_BUFFER_SIZE];
};
__NOINIT_ATTR LogRing logRing;
// The ring is written by several tasks and read/cleared by the web task: guard every access.
portMUX_TYPE logMux = portMUX_INITIALIZER_UNLOCKED;

inline void logRingPut(char c)
{
  logRing.data[logRing.head] = c;
  logRing.head = (logRing.head + 1) % LOG_BUFFER_SIZE;
  if (logRing.used < LOG_BUFFER_SIZE) {
    logRing.used++;
  }
}

// Local time once synced from the camera, otherwise uptime.
void makeLogPrefix(char* out, size_t len)
{
  time_t now = time(nullptr);
  if (now > 1600000000) {
    struct tm t;
    localtime_r(&now, &t);
    snprintf(out, len, "%02d:%02d:%02d ", t.tm_hour, t.tm_min, t.tm_sec);
  } else {
    snprintf(out, len, "+%lus ", millis() / 1000);
  }
}

class TeeLog : public Print {
public:
  size_t write(uint8_t c) override
  {
    return write(&c, 1);
  }

  size_t write(const uint8_t* buffer, size_t size) override
  {
    Serial.write(buffer, size);

    // Build the timestamp only when a line starts in this chunk, and outside the
    // critical section (localtime_r may take locks).
    char prefix[16] = "";
    if (atLineStart || memchr(buffer, '\n', size) != nullptr) {
      makeLogPrefix(prefix, sizeof(prefix));
    }

    portENTER_CRITICAL(&logMux);
    for (size_t i = 0; i < size; i++) {
      if (atLineStart) {
        for (const char* p = prefix; *p; p++) {
          logRingPut(*p);
        }
        atLineStart = false;
      }
      logRingPut((char)buffer[i]);
      if (buffer[i] == '\n') {
        atLineStart = true;
      }
    }
    portEXIT_CRITICAL(&logMux);
    return size;
  }

private:
  bool atLineStart = true;
};
TeeLog Log;

const char* resetReasonText(esp_reset_reason_t reason)
{
  switch (reason) {
    case ESP_RST_POWERON:   return "power on";
    case ESP_RST_EXT:       return "reset pin";
    case ESP_RST_SW:        return "software restart";
    case ESP_RST_PANIC:     return "CRASH (panic)";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog (task hung)";
    case ESP_RST_WDT:       return "watchdog";
    case ESP_RST_BROWNOUT:  return "BROWNOUT (power too weak)";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    default:                return "unknown";
  }
}

void initLog()
{
  if (logRing.magic != LOG_MAGIC || logRing.head >= LOG_BUFFER_SIZE || logRing.used > LOG_BUFFER_SIZE) {
    logRing.magic = LOG_MAGIC;
    logRing.head = 0;
    logRing.used = 0;
  }
  Log.println();
  Log.printf("===== BOOT  reset reason: %s =====\n", resetReasonText(esp_reset_reason()));
}

// ------------------------- Runtime state -------------------------

const char* ACS_URI = "/ISAPI/AccessControl/AcsEvent?format=json";
const char* TIME_URI = "/ISAPI/System/time";
String hikvisionUrl;
String hikvisionTimeUrl;
char cameraIsoOffset[10];  // UTC offset reported by the camera's clock, e.g. "+07:00"
time_t nextStart = 0;
unsigned long lastPollMs = 0;
unsigned long lastClockRetryMs = 0;
unsigned long clockSyncDueMs = 0;
unsigned long lastHeapCheckMs = 0;
int consecutivePollFails = 0;
int authRejectCount = 0;
int clockSyncFails = 0;
int lastTimeHttpStatus = 0;
bool clockReady = false;
bool monitorReady = false;
bool quietRecovery = false;  // true after a self-restart: skip the READY lights once

// Firmware update state (set by the web task, read by loop()).
volatile bool otaInProgress = false;
volatile unsigned long otaLastActivityMs = 0;

// Kept across a self-restart (ESP.restart, not a power cut) so it is quiet, no scans are
// missed and none are signalled twice. The seen-list lives here permanently.
struct RestartState {
  uint32_t magic;
  time_t nextStart;   // where the event search continues after the restart
  uint32_t seenIndex;
  uint32_t seen[SEEN_SERIAL_COUNT];  // hashes of the event serial numbers already handled
};
const uint32_t RESTART_MAGIC = 0x51554954;
__NOINIT_ATTR RestartState restartState;

char statusLine1[17] = "Starting...";
char statusLine2[17] = "OUTPUTS OFF";
SemaphoreHandle_t lcdMutex;
QueueHandle_t lightQueue;

// WiFi state; the event flags are set on the WiFi event task, loop() handles them.
volatile bool wifiEventGotIp = false;
volatile bool wifiEventLost = false;
volatile uint8_t wifiDisconnectReason = 0;
bool wifiConnected = false;
bool wifiDown = false;
unsigned long wifiDownSinceMs = 0;
unsigned long wifiLastKickMs = 0;
bool mdnsStarted = false;
char boardIpText[16] = "";

Preferences prefs;                 // remembers the camera IP across reboots
uint32_t cameraIpRaw = 0;          // 0 = unknown
bool cameraLinked = false;
unsigned long lastCameraScanMs = 0;

JsonDocument acsEventDoc;
JsonDocument acsEventFilter;

// HTTP client for event polling (a fresh TCP connection is opened for every request).
HTTPClient acsHttp;
const char* AUTH_HEADER_KEYS[] = {"WWW-Authenticate"};

// Diagnostics for the last request / rolling stats.
int lastHttpStatus = 0;
unsigned long lastPostMs = 0;
unsigned long lastParseMs = 0;
unsigned long lastRequestTotalMs = 0;
unsigned long statPolls = 0;
unsigned long statFails = 0;
unsigned long statOkSumMs = 0;
unsigned long statOkMaxMs = 0;
unsigned long statOkCount = 0;

void ipToText(uint32_t raw, char* out, size_t len)
{
  IPAddress ip(raw);
  snprintf(out, len, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}

// ------------------------- Watchdog -------------------------

void initWatchdog()
{
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
  esp_task_wdt_config_t cfg;
  cfg.timeout_ms = WDT_TIMEOUT_S * 1000;
  cfg.idle_core_mask = 0;  // do not watch the idle tasks, only our own tasks
  cfg.trigger_panic = true;
  if (esp_task_wdt_init(&cfg) == ESP_ERR_INVALID_STATE) {
    esp_task_wdt_reconfigure(&cfg);  // already initialised by the core
  }
#else
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
#endif
  esp_task_wdt_add(NULL);  // watch the current (loop) task
}

inline void feedWatchdog()
{
  esp_task_wdt_reset();
}

void setOtaActive(bool active)
{
  otaLastActivityMs = millis();
  otaInProgress = active;
}

// True while a firmware upload is running (and still receiving data).
bool otaActive()
{
  return otaInProgress && millis() - otaLastActivityMs < OTA_STALE_MS;
}

void restartBoard(const char* why)
{
  if (otaActive()) {
    return;  // a firmware upload is running; it restarts the board itself when done
  }
  Log.printf("[ERROR] %s; restarting board to recover\n", why);
  restartState.magic = RESTART_MAGIC;
  restartState.nextStart = nextStart;
  showStatus("Restarting...", why);
  delay(500);
  ESP.restart();
}

// ------------------------- Relay output / LCD -------------------------

void allRelayOff()
{
  digitalWrite(RELAY_GREEN_PIN, RELAY_OFF);
  digitalWrite(RELAY_RED_PIN, RELAY_OFF);
}

// Callers hold lcdMutex.
void writeLcd(const char* line1, const char* line2)
{
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(line1);
  lcd.setCursor(0, 1);
  lcd.print(line2);
}

void showLcd(const char* line1, const char* line2)
{
  if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
    writeLcd(line1, line2);
    xSemaphoreGive(lcdMutex);
  }
}

void showStatus(const char* line1, const char* line2)
{
  if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
    if (strncmp(statusLine1, line1, 16) != 0 || strncmp(statusLine2, line2, 16) != 0) {
      snprintf(statusLine1, sizeof(statusLine1), "%.16s", line1);
      snprintf(statusLine2, sizeof(statusLine2), "%.16s", line2);
      writeLcd(statusLine1, statusLine2);
    }
    xSemaphoreGive(lcdMutex);
  }
}

// Re-initialise the LCD controller (recovers a display garbled by relay noise)
// and show the current status again.
void refreshLcd()
{
  if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
    lcd.begin(16, 2);
    lcd.setBacklight(255);
    writeLcd(statusLine1, statusLine2);
    xSemaphoreGive(lcdMutex);
  }
}

// Wait up to `ms`, but return true at once if a new signal arrives (it is stored in *next).
bool waitOrNewSignal(uint32_t ms, LightSignal* next)
{
  return xQueueReceive(lightQueue, next, pdMS_TO_TICKS(ms)) == pdTRUE;
}

// A new scan result interrupts the one being shown, so the lights always match the
// latest scan instead of queueing up several 2.5 s blink sequences.
void lightTask(void*)
{
  LightSignal signal;
  bool pending = false;
  for (;;) {
    if (!pending && !waitOrNewSignal(LCD_REFRESH_MS, &signal)) {
      refreshLcd();  // idle for a while: periodic LCD re-init
      continue;
    }
    pending = false;

    allRelayOff();
    noTone(BUZZER_PIN);

    switch (signal) {
      case GREEN_SIGNAL: showLcd("PASS", "GREEN LED x5"); break;
      case RED_SIGNAL:   showLcd("FAIL", "RED+BUZZER x5"); break;
      case BOTH_SIGNAL:  showLcd("TEST", "RED+GREEN x5"); break;
      case READY_SIGNAL: showLcd("READY", "RED+GREEN+BUZZ"); break;
      default: break;
    }

    if (signal == READY_SIGNAL) {
      digitalWrite(RELAY_GREEN_PIN, RELAY_ON);
      digitalWrite(RELAY_RED_PIN, RELAY_ON);
      tone(BUZZER_PIN, BUZZER_FREQUENCY_HZ);
      pending = waitOrNewSignal(READY_DURATION_MS, &signal);
    } else if (signal != OFF_SIGNAL) {
      const LightSignal current = signal;
      const bool green = current == GREEN_SIGNAL || current == BOTH_SIGNAL;
      const bool red = current == RED_SIGNAL || current == BOTH_SIGNAL;
      const bool buzz = current == RED_SIGNAL;
      for (int i = 0; i < SCAN_BLINK_COUNT && !pending; i++) {
        digitalWrite(RELAY_GREEN_PIN, green ? RELAY_ON : RELAY_OFF);
        digitalWrite(RELAY_RED_PIN, red ? RELAY_ON : RELAY_OFF);
        if (buzz) {
          tone(BUZZER_PIN, BUZZER_FREQUENCY_HZ);
        }
        pending = waitOrNewSignal(SCAN_BLINK_MS, &signal);
        if (buzz) {
          noTone(BUZZER_PIN);
        }
        allRelayOff();
        if (!pending && i + 1 < SCAN_BLINK_COUNT) {
          pending = waitOrNewSignal(SCAN_BLINK_MS, &signal);
        }
      }
    }
    noTone(BUZZER_PIN);
    allRelayOff();
    if (!pending) {
      refreshLcd();  // relays just switched: re-init the LCD and show the status again
    }
  }
}

// Never block the caller - if the queue is full, drop the signal instead of hanging.
void queueLight(LightSignal signal)
{
  if (xQueueSend(lightQueue, &signal, 0) != pdTRUE) {
    Log.println("[WARN] Light queue full; signal dropped");
  }
}

void handleCommandChar(char ch)
{
  switch (ch) {
    case 'G': case 'g': case '1':
      Log.println("TEST GREEN: blink 5 times");
      queueLight(GREEN_SIGNAL);
      break;
    case 'R': case 'r': case '3':
      Log.println("TEST RED: blink with buzzer 5 times");
      queueLight(RED_SIGNAL);
      break;
    case 'O': case 'o': case '-':
      Log.println("All relays off");
      queueLight(OFF_SIGNAL);
      break;
    case '+':
      Log.println("TEST BOTH: blink 5 times");
      queueLight(BOTH_SIGNAL);
      break;
    default:
      break;
  }
}

// A command is one character followed by Enter, so line noise is not taken as a command.
void handleSerialCommand()
{
  if (!ENABLE_SERIAL_COMMANDS) {
    return;
  }
  static char cmd = 0;
  static uint8_t len = 0;
  while (Serial.available()) {
    char ch = (char)Serial.read();
    if (ch == '\n' || ch == '\r') {
      if (len == 1) {
        handleCommandChar(cmd);
      }
      len = 0;
    } else {
      cmd = ch;
      if (len < 2) {
        len++;
      }
    }
  }
}

// ------------------------- WiFi (board + camera both join the router) -------------------------

// Runs on the WiFi event task: only set flags here, loop() does the work.
void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info)
{
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      wifiEventGotIp = true;
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      wifiDisconnectReason = info.wifi_sta_disconnected.reason;
      wifiEventLost = true;
      break;
    default:
      break;
  }
}

void startWiFi()
{
  showStatus("Connecting WiFi", WIFI_SSID);

  WiFi.persistent(false);  // do not write WiFi settings to flash
  WiFi.onEvent(onWiFiEvent);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(MDNS_NAME);
  // Lower TX power = lower current spikes (brownout on weak supplies). Raise if signal is weak.
  WiFi.setTxPower(WIFI_TX_POWER);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  esp_wifi_set_ps(WIFI_PS_NONE);  // no modem sleep -> lower, steadier latency to the camera

  Log.printf("[WiFi] Connecting to \"%s\"...\n", WIFI_SSID);
}

// Board's signal to the router (dBm), 0 when not connected.
int wifiRssi()
{
  return WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;
}

void updateWiFiEvents()
{
  if (wifiEventGotIp) {
    wifiEventGotIp = false;
    wifiConnected = true;
    ipToText((uint32_t)WiFi.localIP(), boardIpText, sizeof(boardIpText));
    Log.printf("[WiFi] Connected. Board IP %s  rssi %d dBm  channel %d  -> web log http://%s\n",
               boardIpText, WiFi.RSSI(), WiFi.channel(), boardIpText);
    if (!mdnsStarted && MDNS.begin(MDNS_NAME)) {
      MDNS.addService("http", "tcp", 80);
      MDNS.enableArduino(3232, true);  // lets Arduino IDE list "tbh-cam" as a network port (OTA)
      mdnsStarted = true;
    }
  }

  if (wifiEventLost) {
    wifiEventLost = false;
    if (wifiConnected) {
      Log.printf("[WARN] WiFi lost (reason %u); reconnecting\n", (unsigned)wifiDisconnectReason);
    }
    wifiConnected = false;
  }
}

// Auto-reconnect sometimes gives up for good (e.g. after the router rebooted).
// Kick the connection every minute; restart the board if WiFi stays down for 5 minutes.
void checkWiFiStuck()
{
  unsigned long now = millis();
  if (!wifiDown) {
    wifiDown = true;
    wifiDownSinceMs = now;
    wifiLastKickMs = now;
    return;
  }
  if (now - wifiDownSinceMs >= WIFI_RESTART_MS) {
    restartBoard("WiFi down 5 min");
  } else if (now - wifiLastKickMs >= WIFI_REKICK_MS) {
    wifiLastKickMs = now;
    Log.println("[WARN] WiFi still down; restarting the WiFi connection");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
}

void setCameraIp(uint32_t raw)
{
  if (raw == 0 || raw == cameraIpRaw) {
    return;
  }

  cameraIpRaw = raw;
  char host[16];
  ipToText(raw, host, sizeof(host));
  hikvisionUrl = String("http://") + host + ACS_URI;
  hikvisionTimeUrl = String("http://") + host + TIME_URI;

  // New address: drop the old socket and digest state, and re-read the camera clock.
  acsHttp.end();
  clearAcsDigest();
  clockReady = false;
  lastClockRetryMs = 0;

  Log.printf("[CAM] Camera IP set to %s\n", host);
}

// Is there a Hikvision device at this IP? It answers /ISAPI/System/time with a Digest 401.
bool looksLikeHikvision(uint32_t raw)
{
  WiFiClient client;
  if (!client.connect(IPAddress(raw), 80, CAMERA_SCAN_CONNECT_MS)) {
    return false;
  }
  char host[16];
  ipToText(raw, host, sizeof(host));
  char request[96];
  int requestLen = snprintf(request, sizeof(request),
                            "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", TIME_URI, host);
  client.write((const uint8_t*)request, requestLen);

  char head[768];
  size_t len = 0;
  head[0] = '\0';
  unsigned long t0 = millis();
  while (millis() - t0 < 1500 && len < sizeof(head) - 1) {
    int avail = client.available();
    if (avail > 0) {
      int got = client.read((uint8_t*)head + len, min((size_t)avail, sizeof(head) - 1 - len));
      if (got > 0) {
        len += got;
        head[len] = '\0';
        if (strstr(head, "\r\n\r\n") != nullptr) {
          break;
        }
      }
    } else if (!client.connected()) {
      break;
    } else {
      delay(5);
    }
  }
  client.stop();

  if (strncmp(head, "HTTP/1.1 ", 9) != 0) {
    return false;
  }
  bool digest401 = strncmp(head + 9, "401", 3) == 0 && strstr(head, "Digest") != nullptr;
  bool ok200 = strncmp(head + 9, "200", 3) == 0;
  return digest401 || ok200;
}

// Scan the router's subnet for the camera (only when its IP is unknown or stopped answering).
bool discoverCamera()
{
  lastCameraScanMs = millis();
  IPAddress self = WiFi.localIP();
  uint32_t selfRaw = (uint32_t)self;
  uint32_t gatewayRaw = (uint32_t)WiFi.gatewayIP();
  Log.printf("[CAM] Searching for the camera on %u.%u.%u.x ...\n", self[0], self[1], self[2]);
  showStatus("Finding camera", "on WiFi...");

  // Try the last known IP first (fast path after a reboot).
  uint32_t saved = prefs.getUInt("camip", 0);
  if (saved != 0 && IPAddress(saved)[2] == self[2] && looksLikeHikvision(saved)) {
    Log.println("[CAM] Found at the saved IP");
    setCameraIp(saved);
    return true;
  }

  for (int host = 2; host <= 254; host++) {
    feedWatchdog();
    uint32_t raw = (uint32_t)IPAddress(self[0], self[1], self[2], host);
    if (raw == selfRaw || raw == gatewayRaw || raw == saved) {
      continue;
    }
    if (looksLikeHikvision(raw)) {
      char text[16];
      ipToText(raw, text, sizeof(text));
      Log.printf("[CAM] Found camera at %s\n", text);
      prefs.putUInt("camip", raw);
      setCameraIp(raw);
      return true;
    }
  }
  Log.println("[WARN] No camera found on the WiFi (is it connected to the router?)");
  showStatus("Camera not found", "Retry in 30s");
  return false;
}

// Returns true when the board is on WiFi and the camera IP is known.
bool updateCameraLink()
{
  updateWiFiEvents();

  if (WiFi.status() != WL_CONNECTED) {
    cameraLinked = false;
    showStatus("Wait WiFi", WIFI_SSID);
    checkWiFiStuck();
    return false;
  }
  wifiDown = false;

  if (cameraIpRaw == 0) {
    if (lastCameraScanMs != 0 && millis() - lastCameraScanMs < CAMERA_SCAN_RETRY_MS) {
      return false;
    }
    if (!discoverCamera()) {
      return false;
    }
  }

  if (!cameraLinked) {
    cameraLinked = true;
    char ipText[16];
    ipToText(cameraIpRaw, ipText, sizeof(ipText));
    Log.printf("[CAM] Using camera at %s  (board rssi %d dBm)\n", ipText, wifiRssi());
    showStatus("Camera linked", ipText);
  }
  return true;
}

// The camera stopped answering at its IP: forget it so the next loop searches again
// (only with automatic discovery; a fixed CAMERA_STATIC_IP is never changed).
void forgetCameraIp()
{
  if (CAMERA_STATIC_IP[0] != '\0' || cameraIpRaw == 0) {
    return;
  }
  if (millis() - lastCameraScanMs < CAMERA_SCAN_RETRY_MS) {
    return;
  }
  Log.println("[CAM] Camera not answering at its IP; searching again");
  cameraIpRaw = 0;
  cameraLinked = false;
}

// ------------------------- Web log server (http://<board IP>) -------------------------

WebServer webServer(80);

const char WEB_PAGE[] PROGMEM = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>TBH log</title>
<style>
body{margin:0;font-family:sans-serif;background:#111;color:#ddd}
header{position:sticky;top:0;background:#222;padding:8px;display:flex;flex-wrap:wrap;gap:6px;align-items:center}
button{padding:8px 12px;border:0;border-radius:6px;font-size:14px}
#st{width:100%;font-size:13px;color:#9cf;white-space:pre-wrap}
pre{margin:0;padding:8px;font-size:12px;white-space:pre-wrap;word-break:break-all}
.e{color:#f77}.w{color:#fc6}.ok{color:#7e7}
</style></head><body>
<header>
<button onclick="cmd('G')" style="background:#2a2;color:#fff">Test GREEN</button>
<button onclick="cmd('R')" style="background:#c33;color:#fff">Test RED</button>
<button onclick="if(confirm('Clear log?'))fetch('/clear').then(load)">Clear</button>
<label><input type="checkbox" id="auto" checked> auto</label>
<div id="st">...</div>
</header>
<pre id="log">loading...</pre>
<script>
function esc(s){return s.replace(/&/g,'&amp;').replace(/</g,'&lt;')}
function color(l){
 if(/ERROR|FAIL|BROWNOUT|CRASH|watchdog/.test(l))return '<span class="e">'+esc(l)+'</span>';
 if(/WARN/.test(l))return '<span class="w">'+esc(l)+'</span>';
 if(/PASS|READY|BOOT/.test(l))return '<span class="ok">'+esc(l)+'</span>';
 return esc(l);}
function load(){
 fetch('/status').then(r=>r.text()).then(t=>st.textContent=t).catch(()=>st.textContent='board busy / offline');
 fetch('/log').then(r=>r.text()).then(t=>{
  const atBottom=innerHeight+scrollY>=document.body.scrollHeight-40;
  log.innerHTML=t.split('\n').map(color).join('\n');
  if(atBottom)scrollTo(0,document.body.scrollHeight);});}
function cmd(c){fetch('/cmd?c='+c).then(load)}
setInterval(()=>{if(auto.checked)load()},3000);load();
</script></body></html>)HTML";

void handleWebRoot()
{
  webServer.send_P(200, "text/html", WEB_PAGE);
}

// Streams the ring buffer in small chunks (no 16 KB malloc, so no heap fragmentation).
// /log?n=4000 returns only the newest 4000 bytes.
void handleWebLog()
{
  uint32_t limit = LOG_BUFFER_SIZE;
  if (webServer.hasArg("n")) {
    long n = webServer.arg("n").toInt();
    if (n > 0 && n < (long)LOG_BUFFER_SIZE) {
      limit = (uint32_t)n;
    }
  }

  portENTER_CRITICAL(&logMux);
  uint32_t remaining = min<uint32_t>(logRing.used, limit);
  uint32_t pos = (logRing.head + LOG_BUFFER_SIZE - remaining) % LOG_BUFFER_SIZE;
  portEXIT_CRITICAL(&logMux);

  webServer.sendHeader("Cache-Control", "no-store");
  webServer.setContentLength(remaining);
  webServer.send(200, "text/plain; charset=utf-8", "");

  char chunk[1024];
  while (remaining > 0) {
    uint32_t n = min<uint32_t>(min<uint32_t>(remaining, sizeof(chunk)), LOG_BUFFER_SIZE - pos);
    portENTER_CRITICAL(&logMux);
    memcpy(chunk, logRing.data + pos, n);
    portEXIT_CRITICAL(&logMux);
    webServer.sendContent(chunk, n);
    pos = (pos + n) % LOG_BUFFER_SIZE;
    remaining -= n;
    feedWatchdog();
  }
}

void handleWebStatus()
{
  char line1[17] = "?";
  char line2[17] = "?";
  if (xSemaphoreTake(lcdMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    memcpy(line1, statusLine1, sizeof(line1));
    memcpy(line2, statusLine2, sizeof(line2));
    xSemaphoreGive(lcdMutex);
  }
  char camIp[16] = "unknown";
  if (cameraIpRaw != 0) {
    ipToText(cameraIpRaw, camIp, sizeof(camIp));
  }

  char text[320];
  snprintf(text, sizeof(text),
           "LCD: %s / %s\nCamera: %s | fails in a row: %d\n"
           "Board: %s  WiFi %s rssi %d dBm ch %d | uptime %lus | heap %lu (largest %lu)",
           line1, line2, camIp, consecutivePollFails,
           WiFi.status() == WL_CONNECTED ? boardIpText : "not connected", WIFI_SSID, wifiRssi(),
           WiFi.channel(), (unsigned long)(esp_timer_get_time() / 1000000ULL),
           (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMaxAllocHeap());
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send(200, "text/plain; charset=utf-8", text);
}

void handleWebCmd()
{
  String c = webServer.arg("c");
  if (c.length() == 1) {
    Log.printf("[WEB] command %c\n", c[0]);
    handleCommandChar(c[0]);
  }
  webServer.send(200, "text/plain", "ok");
}

void handleWebClear()
{
  portENTER_CRITICAL(&logMux);
  logRing.used = 0;
  logRing.head = 0;
  portEXIT_CRITICAL(&logMux);
  Log.println("[WEB] log cleared");
  webServer.send(200, "text/plain", "ok");
}

// Firmware upload over HTTP (works through the PC firewall, unlike ArduinoOTA):
//   curl -F "firmware=@sketch.ino.bin" "http://<board IP>/update?key=<OTA_PASSWORD>"
bool httpUpdateAllowed = false;

void handleWebUpdateUpload()
{
  HTTPUpload& upload = webServer.upload();
  feedWatchdog();
  if (upload.status == UPLOAD_FILE_START) {
    httpUpdateAllowed = webServer.arg("key") == OTA_PASSWORD;
    if (!httpUpdateAllowed) {
      Log.println("[OTA] HTTP update refused: wrong key");
      return;
    }
    setOtaActive(true);
    Log.printf("[OTA] HTTP update started: %s\n", upload.filename.c_str());
    showStatus("Updating...", "Do not unplug");
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
      Log.printf("[OTA] Update.begin failed: %s\n", Update.errorString());
    }
  } else if (!httpUpdateAllowed) {
    return;
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    otaLastActivityMs = millis();
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      Log.printf("[OTA] Write failed: %s\n", Update.errorString());
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (Update.end(true)) {
      Log.printf("[OTA] HTTP update OK (%u bytes); restarting\n", (unsigned)upload.totalSize);
    } else {
      Log.printf("[OTA] Update failed: %s\n", Update.errorString());
      setOtaActive(false);
    }
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    setOtaActive(false);
    Log.println("[OTA] HTTP update aborted");
  }
}

void handleWebUpdateDone()
{
  if (!httpUpdateAllowed) {
    webServer.send(403, "text/plain", "wrong key");
    return;
  }
  bool ok = !Update.hasError() && Update.isFinished();
  webServer.send(ok ? 200 : 500, "text/plain", ok ? "OK, restarting" : Update.errorString());
  if (ok) {
    delay(500);
    ESP.restart();
  }
  setOtaActive(false);
}

// Web server + OTA run in their own task so they answer even while loop() waits on the camera.
// The task is watched by the watchdog too, so a hung web server restarts the board.
void webTask(void*)
{
  esp_task_wdt_add(NULL);
  for (;;) {
    feedWatchdog();
    webServer.handleClient();
    ArduinoOTA.handle();
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

void startWebServer()
{
  webServer.on("/", handleWebRoot);
  webServer.on("/log", handleWebLog);
  webServer.on("/status", handleWebStatus);
  webServer.on("/cmd", handleWebCmd);
  webServer.on("/clear", handleWebClear);
  webServer.on("/update", HTTP_POST, handleWebUpdateDone, handleWebUpdateUpload);
  webServer.begin();

  // Firmware upload over WiFi (Arduino IDE: Tools -> Port -> network port "tbh-cam").
  ArduinoOTA.setHostname(MDNS_NAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.setMdnsEnabled(false);  // mDNS is started in updateWiFiEvents()
  ArduinoOTA.onStart([]() {
    setOtaActive(true);
    Log.println("[OTA] Firmware update started");
    showStatus("Updating...", "Do not unplug");
  });
  ArduinoOTA.onProgress([](unsigned int, unsigned int) {
    otaLastActivityMs = millis();
    feedWatchdog();  // the whole upload runs inside ArduinoOTA.handle() on the web task
  });
  ArduinoOTA.onEnd([]() {
    Log.println("[OTA] Firmware update OK; restarting");
  });
  ArduinoOTA.onError([](ota_error_t error) {
    setOtaActive(false);
    Log.printf("[OTA] Update failed (error %u)\n", (unsigned)error);
  });
  ArduinoOTA.begin();

  xTaskCreatePinnedToCore(webTask, "web", 8192, nullptr, 1, nullptr, 0);
  Log.println("Web log: http://<board IP> or http://tbh-cam.local");
}

// ------------------------- Time -------------------------

// "2026-12-01T10:20:30+07:00" in the camera's local time.
void isoTime(time_t value, char* out, size_t len)
{
  struct tm timeInfo;
  localtime_r(&value, &timeInfo);
  size_t n = strftime(out, len, "%Y-%m-%dT%H:%M:%S", &timeInfo);
  snprintf(out + n, len - n, "%s", cameraIsoOffset);
}

// ------------------------- Digest auth -------------------------


void clearAcsDigest()
{
  acsDigest.clear();
}

inline void md5Add(MD5Builder& md5, const char* text)
{
  md5.add((const uint8_t*)text, strlen(text));
}

String getDigestValue(const String& challenge, const char* key)
{
  String token = String(key) + "=\"";
  int start = challenge.indexOf(token);
  if (start >= 0) {
    start += token.length();
    int end = challenge.indexOf('"', start);
    return end >= 0 ? challenge.substring(start, end) : String();
  }

  token = String(key) + "=";
  start = challenge.indexOf(token);
  if (start < 0) {
    return String();
  }

  start += token.length();
  int end = challenge.indexOf(',', start);
  if (end < 0) {
    end = challenge.length();
  }

  String value = challenge.substring(start, end);
  value.trim();
  return value;
}

bool parseDigestChallenge(const String& header, DigestState& d)
{
  d.clear();
  d.realm = getDigestValue(header, "realm");
  d.nonce = getDigestValue(header, "nonce");
  if (d.realm.length() == 0 || d.nonce.length() == 0) {
    d.clear();
    return false;
  }
  d.opaque = getDigestValue(header, "opaque");
  d.algorithm = getDigestValue(header, "algorithm");
  if (d.algorithm.length() == 0) {
    d.algorithm = "MD5";
  }
  d.qopAuth = getDigestValue(header, "qop").indexOf("auth") >= 0;

  MD5Builder md5;
  md5.begin();
  md5Add(md5, HIKVISION_USERNAME);
  md5Add(md5, ":");
  md5Add(md5, d.realm.c_str());
  md5Add(md5, ":");
  md5Add(md5, HIKVISION_PASSWORD);
  md5.calculate();
  md5.getChars(d.ha1);
  return true;
}

// Builds the Authorization header into `out` (no heap). Advances the nonce count.
bool makeDigestAuthorization(DigestState& d, const char* method, const char* uri, char* out, size_t len)
{
  if (!d.valid()) {
    return false;
  }

  d.nc++;
  char nc[9];
  snprintf(nc, sizeof(nc), "%08lx", (unsigned long)d.nc);
  char cnonce[17];
  snprintf(cnonce, sizeof(cnonce), "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)millis());

  MD5Builder md5;
  char ha2[33];
  md5.begin();
  md5Add(md5, method);
  md5Add(md5, ":");
  md5Add(md5, uri);
  md5.calculate();
  md5.getChars(ha2);

  char response[33];
  md5.begin();
  md5Add(md5, d.ha1);
  md5Add(md5, ":");
  md5Add(md5, d.nonce.c_str());
  md5Add(md5, ":");
  if (d.qopAuth) {
    md5Add(md5, nc);
    md5Add(md5, ":");
    md5Add(md5, cnonce);
    md5Add(md5, ":auth:");
  }
  md5Add(md5, ha2);
  md5.calculate();
  md5.getChars(response);

  int n = snprintf(out, len,
                   "Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", algorithm=%s, response=\"%s\"",
                   HIKVISION_USERNAME, d.realm.c_str(), d.nonce.c_str(), uri, d.algorithm.c_str(), response);
  if (n < 0 || (size_t)n >= len) {
    return false;
  }
  if (d.opaque.length() > 0) {
    n += snprintf(out + n, len - n, ", opaque=\"%s\"", d.opaque.c_str());
    if ((size_t)n >= len) {
      return false;
    }
  }
  if (d.qopAuth) {
    n += snprintf(out + n, len - n, ", qop=auth, nc=%s, cnonce=\"%s\"", nc, cnonce);
    if ((size_t)n >= len) {
      return false;
    }
  }
  return true;
}

// ------------------------- Camera clock -------------------------

String xmlTagValue(const String& xml, const char* tag)
{
  String openTag = String("<") + tag + ">";
  int start = xml.indexOf(openTag);
  if (start < 0) {
    return String();
  }
  start += openTag.length();
  int end = xml.indexOf(String("</") + tag + ">", start);
  if (end < 0) {
    return String();
  }
  String value = xml.substring(start, end);
  value.trim();
  return value;
}

bool setClockFromIsoLocalTime(const String& isoLocalTime)
{
  if (isoLocalTime.length() < 19) {
    return false;
  }

  const char* s = isoLocalTime.c_str();
  struct tm timeInfo = {};
  timeInfo.tm_year = atoi(s) - 1900;
  timeInfo.tm_mon = atoi(s + 5) - 1;
  timeInfo.tm_mday = atoi(s + 8);
  timeInfo.tm_hour = atoi(s + 11);
  timeInfo.tm_min = atoi(s + 14);
  timeInfo.tm_sec = atoi(s + 17);
  timeInfo.tm_isdst = -1;

  time_t epoch = mktime(&timeInfo);
  if (epoch <= 0) {
    return false;
  }

  timeval now = {epoch, 0};
  settimeofday(&now, nullptr);
  return true;
}

int getText(const String& url, String* body, String* wwwAuthenticate, const char* authorization)
{
  HTTPClient http;
  http.begin(url);
  http.setConnectTimeout(HTTP_CONNECT_TIMEOUT_MS);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.collectHeaders(AUTH_HEADER_KEYS, 1);
  if (authorization != nullptr) {
    http.addHeader("Authorization", authorization);
  }

  int statusCode = http.GET();
  if (statusCode == HTTP_CODE_OK) {
    *body = http.getString();
  } else if (statusCode == HTTP_CODE_UNAUTHORIZED) {
    *wwwAuthenticate = http.header("WWW-Authenticate");
  }
  http.end();
  return statusCode;
}

bool syncFromHikvisionTime()
{
  if (hikvisionTimeUrl.length() == 0) {
    return false;
  }

  String body;
  String wwwAuthenticate;
  // Always start without credentials to get a fresh nonce (runs once an hour).
  int statusCode = getText(hikvisionTimeUrl, &body, &wwwAuthenticate, nullptr);

  if (statusCode == HTTP_CODE_UNAUTHORIZED) {
    DigestState digest;
    char authorization[512];
    if (!parseDigestChallenge(wwwAuthenticate, digest) ||
        !makeDigestAuthorization(digest, "GET", TIME_URI, authorization, sizeof(authorization))) {
      Log.println("[WARN] Hikvision time digest challenge was missing realm or nonce");
      return false;
    }
    statusCode = getText(hikvisionTimeUrl, &body, &wwwAuthenticate, authorization);
  }

  lastTimeHttpStatus = statusCode;
  if (statusCode != HTTP_CODE_OK) {
    Log.printf("[WARN] Hikvision time HTTP status %d\n", statusCode);
    return false;
  }

  String localTime = xmlTagValue(body, "localTime");
  if (localTime.length() == 0) {
    Log.println("[WARN] Hikvision time response did not include localTime");
    return false;
  }

  // The board's clock runs in the CAMERA's local time, so event searches must carry the
  // camera's own UTC offset (e.g. "+08:00" when the camera is set to China time), not ours.
  // Otherwise the search window is shifted by the time-zone difference and finds nothing.
  if (localTime.length() > 19) {
    String offset = localTime.substring(19);
    offset.trim();
    if (offset.length() > 0 && offset.length() < sizeof(cameraIsoOffset) &&
        strcmp(offset.c_str(), cameraIsoOffset) != 0) {
      Log.printf("[TIME] Camera time zone offset: %s (event searches use it)\n", offset.c_str());
      snprintf(cameraIsoOffset, sizeof(cameraIsoOffset), "%s", offset.c_str());
    }
  }
  return setClockFromIsoLocalTime(localTime);
}

// ------------------------- Event polling -------------------------

int postJsonToDoc(const char* payload, size_t payloadLen, JsonDocument& doc, String* wwwAuthenticate,
                  const char* authorization)
{
  HTTPClient& http = acsHttp;

  // Hikvision silently drops idle keep-alive sockets; reusing one makes the request
  // hang until the read timeout (status -11). Open a fresh connection every time
  // (HTTPClient then sends "Connection: close").
  http.setReuse(false);
  http.begin(hikvisionUrl);
  http.setConnectTimeout(HTTP_CONNECT_TIMEOUT_MS);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.collectHeaders(AUTH_HEADER_KEYS, 1);
  http.addHeader("Content-Type", "application/json");
  if (authorization != nullptr) {
    http.addHeader("Authorization", authorization);
  }

  unsigned long postStartMs = millis();
  int statusCode = http.POST((uint8_t*)payload, payloadLen);
  lastPostMs = millis() - postStartMs;
  lastParseMs = 0;
  *wwwAuthenticate = "";

  if (statusCode == HTTP_CODE_OK) {
    unsigned long parseStartMs = millis();
    DeserializationError error = deserializeJson(
      doc,
      http.getStream(),
      DeserializationOption::Filter(acsEventFilter)
    );
    lastParseMs = millis() - parseStartMs;
    if (error) {
      Log.printf("[WARN] JSON parse failed: %s\n", error.c_str());
      statusCode = -2;
    }
  } else if (statusCode == HTTP_CODE_UNAUTHORIZED) {
    *wwwAuthenticate = http.header("WWW-Authenticate");
  } else if (statusCode > 0) {
    String body = http.getString();
    if (body.length() > 0) {
      Log.printf("%.300s\n", body.c_str());
    }
  }

  lastHttpStatus = statusCode;
  http.end();
  return statusCode;
}

// Digest auth with ONE request per poll in the normal case: reuse the cached challenge (nc++).
// When the camera rejects it (nonce expired), its 401 carries a fresh challenge: retry at once.
bool postAcsEventSearchInner(const char* payload, size_t payloadLen, JsonDocument& doc)
{
  String wwwAuthenticate;
  char authorization[512];
  int statusCode = HTTP_CODE_UNAUTHORIZED;

  if (makeDigestAuthorization(acsDigest, "POST", ACS_URI, authorization, sizeof(authorization))) {
    statusCode = postJsonToDoc(payload, payloadLen, doc, &wwwAuthenticate, authorization);
  }

  if (statusCode == HTTP_CODE_UNAUTHORIZED) {
    if (wwwAuthenticate.length() == 0) {
      // No challenge yet: unauthenticated request -> fresh nonce.
      statusCode = postJsonToDoc(payload, payloadLen, doc, &wwwAuthenticate, nullptr);
    }
    if (statusCode == HTTP_CODE_UNAUTHORIZED) {
      if (!parseDigestChallenge(wwwAuthenticate, acsDigest) ||
          !makeDigestAuthorization(acsDigest, "POST", ACS_URI, authorization, sizeof(authorization))) {
        acsDigest.clear();
        Log.println("[WARN] Camera sent no usable digest challenge");
        return false;
      }
      statusCode = postJsonToDoc(payload, payloadLen, doc, &wwwAuthenticate, authorization);
      if (statusCode == HTTP_CODE_UNAUTHORIZED) {
        acsDigest.clear();
        authRejectCount++;
        if (authRejectCount >= 3) {
          // Fresh nonces rejected again and again: the username/password is really wrong.
          Log.println("[ERROR] Camera rejected HIKVISION_USERNAME / HIKVISION_PASSWORD");
          showStatus("Camera login err", "Check password");
        }
      }
    }
  }

  if (statusCode != HTTP_CODE_OK) {
    Log.printf("[WARN] Hikvision HTTP status %d\n", statusCode);
    return false;
  }
  authRejectCount = 0;
  return true;
}

bool isTransportError(int statusCode)
{
  return statusCode == HTTPC_ERROR_READ_TIMEOUT || statusCode == HTTPC_ERROR_CONNECTION_REFUSED ||
         statusCode == HTTPC_ERROR_CONNECTION_LOST || statusCode == HTTPC_ERROR_SEND_PAYLOAD_FAILED ||
         statusCode == HTTPC_ERROR_NOT_CONNECTED;
}

// Measures how long the whole camera request took (incl. digest retry).
// A dropped connection is retried once on a fresh socket (with a new digest nc).
bool postAcsEventSearch(const char* payload, size_t payloadLen, JsonDocument& doc)
{
  unsigned long t0 = millis();
  bool ok = postAcsEventSearchInner(payload, payloadLen, doc);
  // A timeout (-11) is not retried at once (the camera is busy, asleep or offline).
  if (!ok && (lastHttpStatus == HTTPC_ERROR_CONNECTION_LOST || lastHttpStatus == HTTPC_ERROR_SEND_PAYLOAD_FAILED)) {
    Log.printf("[WARN] Camera request failed (%d); retrying once\n", lastHttpStatus);
    feedWatchdog();
    delay(100);
    ok = postAcsEventSearchInner(payload, payloadLen, doc);
  }
  lastRequestTotalMs = millis() - t0;

  if (!ok && consecutivePollFails + 1 >= 5) {
    // Only show the error on the LCD when it keeps happening, not for one blip.
    if (isTransportError(lastHttpStatus)) {
      showStatus("Reconnecting...", "camera");
    } else if (lastHttpStatus != HTTP_CODE_UNAUTHORIZED) {
      char detail[17];
      snprintf(detail, sizeof(detail), "HTTP status %d", lastHttpStatus);
      showStatus("Camera API error", detail);
    }
  }
  return ok;
}

// One diagnostic line per poll + a summary every STATS_EVERY_POLLS polls.
void logPoll(bool ok, int pages, int totalMatches, unsigned long pollTotalMs)
{
  statPolls++;
  if (ok) {
    statOkCount++;
    statOkSumMs += lastRequestTotalMs;
    if (lastRequestTotalMs > statOkMaxMs) {
      statOkMaxMs = lastRequestTotalMs;
    }
  } else {
    statFails++;
  }

  if (ENABLE_POLL_LOG) {
    if (ok) {
      // Serial only: one OK line per second would push everything else out of the web log.
      Serial.printf("[POLL] t=%lus OK  wifi rssi=%d dBm | camera=%lu ms (reply %lu + parse %lu) | poll=%lu ms | pages=%d events=%d | heap=%lu\n",
                    millis() / 1000, wifiRssi(), lastRequestTotalMs, lastPostMs, lastParseMs,
                    pollTotalMs, pages, totalMatches, (unsigned long)ESP.getFreeHeap());
    } else {
      // status -1 = connect failed/refused, -11 = read timeout, -2 = JSON parse error
      Log.printf("[POLL] t=%lus FAIL status=%d wifi rssi=%d dBm | waited=%lu ms | consecutive fails=%d | heap=%lu\n",
                 millis() / 1000, lastHttpStatus, wifiRssi(), lastRequestTotalMs,
                 consecutivePollFails + 1, (unsigned long)ESP.getFreeHeap());
    }
  }

  if (statPolls >= (unsigned long)STATS_EVERY_POLLS) {
    unsigned long avgMs = statOkCount > 0 ? statOkSumMs / statOkCount : 0;
    Log.printf("[STATS] last %lu polls: ok=%lu fail=%lu | camera avg=%lu ms max=%lu ms | wifi rssi=%d dBm | heap %lu (largest %lu)\n",
               statPolls, statOkCount, statFails, avgMs, statOkMaxMs, wifiRssi(),
               (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMaxAllocHeap());
    statPolls = 0;
    statFails = 0;
    statOkSumMs = 0;
    statOkMaxMs = 0;
    statOkCount = 0;
  }
}

uint32_t hashText(const char* text)
{
  if (text == nullptr || *text == '\0') {
    return 0;
  }
  uint32_t hash = 2166136261UL;
  while (*text) {
    hash ^= (uint8_t)*text++;
    hash *= 16777619UL;
  }
  return hash == 0 ? 1 : hash;
}

bool hasSeenSerialHash(uint32_t serialHash)
{
  for (size_t i = 0; i < SEEN_SERIAL_COUNT; i++) {
    if (restartState.seen[i] == serialHash) {
      return true;
    }
  }
  return false;
}

void rememberSerialHash(uint32_t serialHash)
{
  restartState.seen[restartState.seenIndex] = serialHash;
  restartState.seenIndex = (restartState.seenIndex + 1) % SEEN_SERIAL_COUNT;
}

void processEvents(JsonArray events)
{
  for (JsonObject event : events) {
    char eventKey[160];
    JsonVariant serial = event["serialNo"];
    // Fall back to the filtered event if the device omits serialNo.
    if (serial.isNull()) {
      serializeJson(event, eventKey, sizeof(eventKey));
    } else {
      serializeJson(serial, eventKey, sizeof(eventKey));
    }
    uint32_t serialHash = hashText(eventKey);
    if (serialHash == 0 || hasSeenSerialHash(serialHash)) {
      continue;
    }
    rememberSerialHash(serialHash);

    int major = event["major"] | -1;
    int minor = event["minor"] | -1;
    const char* employeeId = event["employeeNoString"] | "UNKNOWN";
    bool pass = major == 5 && minor == 75;
    bool fail = major == 5 && minor == 76;
    if (!pass && !fail) {
      // Not a PASS/FAIL event - log it so unexpected codes are visible in the web log.
      Log.printf("[EVENT] ignored major=%d minor=%d emp=%s serialNo=%s\n", major, minor, employeeId, eventKey);
      continue;
    }

    char now[40];
    isoTime(time(nullptr), now, sizeof(now));
    // "scanned" is the camera time of the scan -> shows the delay.
    Log.printf("%s | %s | %s | %s | serialNo=%s | scanned %s\n",
               employeeId, (const char*)(event["name"] | "UNKNOWN"), pass ? "PASS" : "FAIL",
               now, eventKey, (const char*)(event["time"] | "?"));
    queueLight(pass ? GREEN_SIGNAL : RED_SIGNAL);
  }
}

bool pollHikvision()
{
  time_t now = time(nullptr);

  // Keep nextStart across outages so missed events are fetched,
  // but never reach back further than MAX_CATCHUP_SECONDS (avoids a burst of old alarms).
  if (nextStart > now) {
    nextStart = now;  // clock was moved back by a re-sync
  }
  if (now - nextStart > MAX_CATCHUP_SECONDS) {
    Log.println("[INFO] Long gap since last poll; limiting catch-up window");
    nextStart = now - MAX_CATCHUP_SECONDS;
  }

  char startTime[40];
  char endTime[40];
  isoTime(nextStart - OVERLAP_SECONDS, startTime, sizeof(startTime));
  isoTime(now, endTime, sizeof(endTime));
  char searchId[20];
  snprintf(searchId, sizeof(searchId), "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)millis());

  int position = 0;
  int totalMatches = 0;
  bool complete = true;
  int pages = 0;
  unsigned long pollStartMs = millis();

  do {
    feedWatchdog();

    char payload[320];
    int payloadLen = snprintf(payload, sizeof(payload),
                              "{\"AcsEventCond\":{\"searchID\":\"%s\",\"searchResultPosition\":%d,"
                              "\"maxResults\":%d,\"major\":5,\"minor\":0,"  // access-control events only
                              "\"startTime\":\"%s\",\"endTime\":\"%s\"}}",
                              searchId, position, MAX_RESULTS, startTime, endTime);

    if (!postAcsEventSearch(payload, payloadLen, acsEventDoc)) {
      complete = false;
      break;
    }

    pages++;
    JsonObject acsEvent = acsEventDoc["AcsEvent"].as<JsonObject>();
    JsonArray infoList = acsEvent["InfoList"].as<JsonArray>();
    totalMatches = acsEvent["totalMatches"] | (int)infoList.size();
    if (acsEvent.isNull() || (infoList.isNull() && totalMatches > 0)) {
      Log.println("[WARN] Hikvision response is missing event data");
      showStatus("Camera API error", "Missing event data");
      complete = false;
      break;
    }

    if (!infoList.isNull()) {
      processEvents(infoList);
    }

    position += infoList.size();
    if (infoList.size() == 0) {
      complete = position >= totalMatches;
      break;
    }
  } while (position < totalMatches);

  if (complete) {
    nextStart = now;
    // Line 2 shows the board IP (for the web log).
    showStatus("Monitoring", boardIpText);
  }
  logPoll(complete, pages, totalMatches, millis() - pollStartMs);
  return complete;
}

// A failed poll is usually the camera being busy for a moment (e.g. while it recognises a
// face), so keep polling every second. Only "connection refused" (camera rebooting / gone)
// slows down, and a long run of timeouts restarts the board (that clears the
// stuck-connection state seen in the field).
void handlePollFailure()
{
  consecutivePollFails++;

  if (consecutivePollFails == 5) {
    Log.println("[WARN] Camera not answering for a few seconds");
  }

  // -1 = nothing accepts the connection at that IP any more: the router may have given the
  // camera a new IP, so search for it again (only with automatic discovery).
  if (consecutivePollFails % FAILS_KICK_CAMERA == 0 && lastHttpStatus == HTTPC_ERROR_CONNECTION_REFUSED) {
    forgetCameraIp();
  }

  if (lastHttpStatus == HTTPC_ERROR_READ_TIMEOUT && consecutivePollFails >= FAILS_RESTART_ON_TIMEOUT) {
    restartBoard("Camera timeouts");
  }
}

unsigned long currentPollIntervalMs()
{
  if (authRejectCount >= 3) {
    return AUTH_FAIL_POLL_MS;  // wrong password: do not get the account locked by the camera
  }
  if (consecutivePollFails >= 3 && lastHttpStatus == HTTPC_ERROR_CONNECTION_REFUSED) {
    return 3000;  // camera rebooting / not listening: no point in asking every second
  }
  return POLL_INTERVAL_MS;
}

// ------------------------- Arduino lifecycle -------------------------

void setup()
{
  // Outputs first: the relay pins must not float while the rest starts up.
  pinMode(RELAY_GREEN_PIN, OUTPUT);
  pinMode(RELAY_RED_PIN, OUTPUT);
  allRelayOff();
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  setCpuFrequencyMhz(CPU_FREQ_MHZ);
  Serial.begin(115200);
  setenv("TZ", TZ_INFO, 1);  // before the first log line so its timestamp is local time
  tzset();
  snprintf(cameraIsoOffset, sizeof(cameraIsoOffset), "%s", ISO_TIME_OFFSET);
  initLog();

  if (esp_reset_reason() == ESP_RST_SW && restartState.magic == RESTART_MAGIC &&
      restartState.seenIndex < SEEN_SERIAL_COUNT) {
    nextStart = restartState.nextStart;  // pollHikvision() catches up (max MAX_CATCHUP_SECONDS)
    quietRecovery = true;                // no READY lights/buzzer when it comes back
    Log.println("[INFO] Recovered from a self-restart; catching up on missed scans");
  } else {
    memset(restartState.seen, 0, sizeof(restartState.seen));
    restartState.seenIndex = 0;
  }
  restartState.magic = 0;

  // Only these fields are kept from the camera's answer (smaller, faster parse).
  JsonObject filterEvent = acsEventFilter["AcsEvent"]["InfoList"].add<JsonObject>();
  acsEventFilter["AcsEvent"]["totalMatches"] = true;
  filterEvent["serialNo"] = true;
  filterEvent["major"] = true;
  filterEvent["minor"] = true;
  filterEvent["employeeNoString"] = true;
  filterEvent["name"] = true;
  filterEvent["time"] = true;

  Wire.begin(LCD_SDA_PIN, LCD_SCL_PIN);
  lcd.begin(16, 2);
  lcd.setBacklight(255);
  lcdMutex = xSemaphoreCreateMutex();
  lightQueue = xQueueCreate(8, sizeof(LightSignal));
  if (lcdMutex == nullptr || lightQueue == nullptr ||
      xTaskCreate(lightTask, "lights", 4096, nullptr, 1, nullptr) != pdPASS) {
    Log.println("[ERROR] Could not start relay task");
    delay(1000);
    ESP.restart();
  }
  showLcd("Waiting...", "OUTPUTS OFF");

  if (ENABLE_SERIAL_COMMANDS) {
    Log.println("Serial commands (type, then Enter): G=green  R=red+buzzer  +=both  O=off");
  }

  initWatchdog();
  prefs.begin("tbh", false);
  startWiFi();
  startWebServer();

  if (CAMERA_STATIC_IP[0] != '\0') {
    IPAddress ip;
    if (ip.fromString(CAMERA_STATIC_IP)) {
      setCameraIp((uint32_t)ip);
    } else {
      Log.println("[ERROR] CAMERA_STATIC_IP is not a valid IP address");
    }
  }

  Log.println("========================================");
  Log.println(" GreenOrRedTBH ESP32 Hikvision Monitor");
  Log.printf(" Mode: WiFi \"%s\" (board + camera on the router)\n", WIFI_SSID);
  Log.println("========================================");
}

void loop()
{
  feedWatchdog();
  handleSerialCommand();

  // Leave the WiFi and CPU to a running firmware upload.
  if (otaActive()) {
    delay(20);
    return;
  }

  // Memory guard: restart before free memory runs low or gets too fragmented.
  if (millis() - lastHeapCheckMs >= HEAP_CHECK_INTERVAL_MS) {
    lastHeapCheckMs = millis();
    uint32_t freeHeap = ESP.getFreeHeap();
    uint32_t largest = ESP.getMaxAllocHeap();
    if (freeHeap < HEAP_MIN_FREE_BYTES || largest < HEAP_MIN_BLOCK_BYTES) {
      Log.printf("[ERROR] Low memory: free %lu, largest block %lu\n",
                 (unsigned long)freeHeap, (unsigned long)largest);
      restartBoard("Low memory");
    }
  }

  // Wait until the board is on WiFi and the camera's IP is known.
  if (!updateCameraLink()) {
    monitorReady = false;
    clockReady = false;
    lastClockRetryMs = 0;
    delay(50);
    return;
  }

  if (!clockReady) {
    unsigned long retryMs = millis();
    if (lastClockRetryMs != 0 && retryMs - lastClockRetryMs < CAMERA_RETRY_INTERVAL_MS) {
      delay(10);
      return;
    }
    lastClockRetryMs = retryMs;
    showStatus("Syncing time", "Hikvision camera");
    if (!syncFromHikvisionTime()) {
      Log.println("[WARN] Hikvision time sync failed; retrying in 5 s");
      showStatus("Camera time err", "Retrying in 5s");
      clockSyncFails++;
      // Connection refused (-1): the camera may have a new IP -> search again.
      if (lastTimeHttpStatus == HTTPC_ERROR_CONNECTION_REFUSED) {
        forgetCameraIp();
      }
      if (lastTimeHttpStatus == HTTPC_ERROR_READ_TIMEOUT && clockSyncFails >= CLOCK_FAILS_RESTART) {
        restartBoard("Camera time timeouts");
      }
      return;
    }
    Log.println("Time synced from Hikvision");
    clockSyncFails = 0;
    clockReady = true;
    clockSyncDueMs = millis() + CLOCK_RESYNC_INTERVAL_MS;
    // Only set the start time the very first time; after an outage
    // keep the old value so pollHikvision() can catch up on missed events.
    if (nextStart == 0) {
      nextStart = time(nullptr);
    }
  }

  // Periodic clock re-sync so drift never builds up over days.
  if ((long)(millis() - clockSyncDueMs) >= 0) {
    if (syncFromHikvisionTime()) {
      Log.println("Clock re-synced from Hikvision");
      clockSyncDueMs = millis() + CLOCK_RESYNC_INTERVAL_MS;
    } else {
      clockSyncDueMs = millis() + CLOCK_RESYNC_RETRY_MS;
    }
  }

  unsigned long nowMs = millis();
  if (nowMs - lastPollMs < currentPollIntervalMs()) {
    delay(10);  // nothing to do yet: let the other tasks run instead of spinning
    return;
  }
  lastPollMs = nowMs;
  if (pollHikvision()) {
    if (consecutivePollFails >= 3) {
      Log.printf("[CAM] Camera is back after %d failed polls\n", consecutivePollFails);
    }
    consecutivePollFails = 0;
    if (!monitorReady) {
      monitorReady = true;
      if (quietRecovery) {
        quietRecovery = false;  // back after a self-restart: no READY lights/buzzer
        Log.println("READY (quiet, after self-restart)");
      } else {
        queueLight(READY_SIGNAL);
        Log.println("READY - scan now.");
      }
    }
  } else {
    handlePollFailure();
  }
}
