#include <Wire.h>
#include <LiquidCrystal_PCF8574.h>

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <MD5Builder.h>
#include <ArduinoOTA.h>
#include <ESPmDNS.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_attr.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdlib.h>
#include <sys/time.h>
#include <time.h>

// ------------------------- User config -------------------------
// The ESP32 creates its OWN WiFi network (Access Point).
// On the Hikvision device: Network -> Wi-Fi -> join this SSID with this password.
const char* AP_SSID = "CHANGE_ME";
const char* AP_PASSWORD = "CHANGE_ME";   // WPA2: at least 8 characters
const int AP_CHANNEL = 6;               // 1-13 (2.4 GHz)
const bool AP_HIDDEN = false;
// 2 = camera + one phone/laptop to read the web log at http://192.168.4.1
// The FIRST device that gets an IP is treated as the camera, so let the camera join before
// the phone (or set CAMERA_STATIC_IP below to be 100% sure).
const int AP_MAX_CLIENTS = 2;
// The board ALSO joins the office WiFi (2.4 GHz) so the web log can be opened from any
// PC/phone on that network: http://tbh-cam.local or the IP shown on the LCD / Serial.
// Leave STA_SSID empty to disable. The camera network keeps working if this fails.
const char* STA_SSID = "CHANGE_ME";
const char* STA_PASSWORD = "CHANGE_ME";
const char* MDNS_NAME = "tbh-cam";               // -> http://tbh-cam.local
const char* OTA_PASSWORD = "CHANGE_ME";           // password for firmware upload over WiFi
const unsigned long STA_RETRY_MS = 60000UL;      // reconnect attempt interval
const unsigned long STA_RETRY_SLOW_MS = 600000UL;  // after many failures (scans disturb the camera link)
// WIFI_POWER_8_5dBm / 11dBm / 13dBm / 15dBm / 17dBm / 19_5dBm (max)
const wifi_power_t WIFI_TX_POWER = WIFI_POWER_11dBm;
const IPAddress AP_IP(192, 168, 4, 1);
const IPAddress AP_SUBNET(255, 255, 255, 0);

// Camera IP on the ESP32 network:
//  ""            -> camera uses DHCP, the board detects the IP it hands out (recommended)
//  "192.168.4.10"-> camera has a static IP set in its menu (must be 192.168.4.2 - .254)
const char* CAMERA_STATIC_IP = "";
// Used only if a client joined but its DHCP lease was not seen (e.g. static IP not entered above).
const char* CAMERA_FALLBACK_IP = "192.168.4.2";
const unsigned long CAMERA_IP_WAIT_MS = 10000;

const char* HIKVISION_USERNAME = "CHANGE_ME";
const char* HIKVISION_PASSWORD = "CHANGE_ME";

// Match the Hikvision device's local timezone. Change both values if it is elsewhere.
const char* TZ_INFO = "ICT-7";
const char* ISO_TIME_OFFSET = "+07:00";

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

const unsigned long POLL_INTERVAL_MS = 1000;
// Hikvision can take 1-3 s to answer an event search.
const uint16_t HTTP_TIMEOUT_MS = 4000;

// Print one diagnostic line per poll (camera RSSI + response time) and a summary every N polls.
const bool ENABLE_POLL_LOG = true;
const int STATS_EVERY_POLLS = 60;
const unsigned long CAMERA_RETRY_INTERVAL_MS = 5000;
const int OVERLAP_SECONDS = 5;
const int MAX_RESULTS = 20;
const size_t SEEN_SERIAL_COUNT = 500;
const uint32_t CPU_FREQ_MHZ = 160;

// Watchdog - restart the board if loop() does not respond for this long.
const uint32_t WDT_TIMEOUT_S = 30;

// When the camera was unreachable, go back at most this far to fetch missed events.
const int MAX_CATCHUP_SECONDS = 30;

// Re-sync the ESP32 clock from the camera periodically.
const unsigned long CLOCK_RESYNC_INTERVAL_MS = 3600000UL;  // 1 hour
const unsigned long CLOCK_RESYNC_RETRY_MS = 60000UL;       // retry after a failed re-sync

// Escalation when the camera keeps failing.
const int FAILS_RESET_AUTH = 10;       // clear digest challenges every N consecutive failures
const int FAILS_KICK_CAMERA = 30;      // disconnect the camera from the AP so it rejoins
const int FAILS_RESTART = 60;          // restart the board

// Heap guard (String usage fragments the heap over time).
const unsigned long HEAP_CHECK_INTERVAL_MS = 30000;
const uint32_t HEAP_MIN_FREE_BYTES = 20000;

// JSON capacity depends on the number and size of events returned per poll.
const size_t JSON_DOC_CAPACITY = 8192;

// Declared before the first function so Arduino's auto-generated prototypes can see it.
enum LightSignal : uint8_t { GREEN_SIGNAL, RED_SIGNAL, BOTH_SIGNAL, READY_SIGNAL, OFF_SIGNAL };
struct DhcpLease {
  uint32_t ip;
  uint8_t mac[6];
};

// ------------------------- Web log -------------------------
// Everything printed with Log.* goes to Serial AND to a RAM ring buffer that is shown at
// http://192.168.4.1 (join the TBH-CAM WiFi with a phone). Successful poll lines go to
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
// The ring is written by loop() and read/cleared by the web task: guard every access.
portMUX_TYPE logMux = portMUX_INITIALIZER_UNLOCKED;

void logRingPut(char c)
{
  logRing.data[logRing.head] = c;
  logRing.head = (logRing.head + 1) % LOG_BUFFER_SIZE;
  if (logRing.used < LOG_BUFFER_SIZE) {
    logRing.used++;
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

    // Each web-log line starts with the local time (once synced from the camera) or uptime.
    // Built outside the critical section (localtime_r may take locks).
    char prefix[24];
    time_t now = time(nullptr);
    if (now > 1600000000) {
      struct tm t;
      localtime_r(&now, &t);
      snprintf(prefix, sizeof(prefix), "%02d:%02d:%02d ", t.tm_hour, t.tm_min, t.tm_sec);
    } else {
      snprintf(prefix, sizeof(prefix), "+%lus ", millis() / 1000);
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
    case ESP_RST_TASK_WDT:  return "task watchdog (loop hung)";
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

String hikvisionUrl;
const String hikvisionUri = "/ISAPI/AccessControl/AcsEvent?format=json";
String hikvisionTimeUrl;
const String hikvisionTimeUri = "/ISAPI/System/time";
time_t nextStart = 0;
unsigned long lastPollMs = 0;
unsigned long lastClockRetryMs = 0;
unsigned long clockSyncDueMs = 0;
unsigned long lastHeapCheckMs = 0;
int consecutivePollFails = 0;
bool clockReady = false;
bool monitorReady = false;
char statusLine1[17] = "Starting...";
char statusLine2[17] = "OUTPUTS OFF";
SemaphoreHandle_t lcdMutex;

// Camera link state (WiFi events run on another task, so they only set these flags).
// Office WiFi (station) state; the event flags are set on the WiFi event task.
volatile bool staEventGotIp = false;
volatile bool staEventLost = false;
volatile uint8_t staDisconnectReason = 0;
bool staConnected = false;
bool mdnsStarted = false;
unsigned long staLastAttemptMs = 0;
int staAttempts = 0;

QueueHandle_t dhcpQueue = nullptr;  // filled by the WiFi event task, read in loop()
const int MAX_KNOWN_CLIENTS = 4;
DhcpLease clients[MAX_KNOWN_CLIENTS];  // every device that got an IP (camera, phone...)
int clientCount = 0;
uint8_t cameraMac[6];
bool cameraMacKnown = false;
int lastTimeHttpStatus = 0;
uint32_t cameraIpRaw = 0;          // 0 = unknown
bool cameraLinked = false;
unsigned long stationSeenMs = 0;

QueueHandle_t lightQueue;

uint32_t seenSerialHashes[SEEN_SERIAL_COUNT];
size_t seenSerialIndex = 0;
DynamicJsonDocument acsEventDoc(JSON_DOC_CAPACITY);
StaticJsonDocument<384> acsEventFilter;
String acsDigestChallenge;
String timeDigestChallenge;
uint32_t acsDigestNonceCount = 0;
uint32_t timeDigestNonceCount = 0;

// HTTP client for event polling (a fresh TCP connection is opened for every request).
HTTPClient acsHttp;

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

bool syncFromHikvisionTime();

// ------------------------- Watchdog -------------------------

void initWatchdog()
{
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
  esp_task_wdt_config_t cfg;
  cfg.timeout_ms = WDT_TIMEOUT_S * 1000;
  cfg.idle_core_mask = 0;  // do not watch the idle tasks, only our loop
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

void initJsonFilter()
{
  JsonObject acsEvent = acsEventFilter.createNestedObject("AcsEvent");
  acsEvent["totalMatches"] = true;

  JsonArray infoList = acsEvent.createNestedArray("InfoList");
  JsonObject event = infoList.createNestedObject();
  event["serialNo"] = true;
  event["major"] = true;
  event["minor"] = true;
  event["employeeNoString"] = true;
  event["name"] = true;
}

// ------------------------- Relay output -------------------------

void allRelayOff()
{
  digitalWrite(RELAY_GREEN_PIN, RELAY_OFF);
  digitalWrite(RELAY_RED_PIN, RELAY_OFF);
}

void writeLcd(const char* result, const char* outputs)
{
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(result);
  lcd.setCursor(0, 1);
  lcd.print(outputs);
}

void showLcd(const char* result, const char* outputs)
{
  if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
    writeLcd(result, outputs);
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

void restoreStatus()
{
  if (xSemaphoreTake(lcdMutex, portMAX_DELAY) == pdTRUE) {
    writeLcd(statusLine1, statusLine2);
    xSemaphoreGive(lcdMutex);
  }
}

void lightTask(void*)
{
  LightSignal signal;
  for (;;) {
    xQueueReceive(lightQueue, &signal, portMAX_DELAY);
    if (signal == GREEN_SIGNAL) {
      showLcd("PASS", "GREEN LED x5");
    } else if (signal == RED_SIGNAL) {
      showLcd("FAIL", "RED+BUZZER x5");
    } else if (signal == READY_SIGNAL) {
      showLcd("READY", "RED+GREEN+BUZZ");
    } else if (signal == BOTH_SIGNAL) {
      showLcd("TEST", "RED+GREEN x5");
    } else {
      restoreStatus();
    }
    allRelayOff();
    noTone(BUZZER_PIN);

    if (signal == READY_SIGNAL) {
      digitalWrite(RELAY_GREEN_PIN, RELAY_ON);
      digitalWrite(RELAY_RED_PIN, RELAY_ON);
      tone(BUZZER_PIN, BUZZER_FREQUENCY_HZ);
      vTaskDelay(pdMS_TO_TICKS(READY_DURATION_MS));
    } else if (signal != OFF_SIGNAL) {
      for (int i = 0; i < SCAN_BLINK_COUNT; i++) {
        digitalWrite(RELAY_GREEN_PIN,
                     signal == GREEN_SIGNAL || signal == BOTH_SIGNAL ? RELAY_ON : RELAY_OFF);
        digitalWrite(RELAY_RED_PIN,
                     signal == RED_SIGNAL || signal == BOTH_SIGNAL ? RELAY_ON : RELAY_OFF);
        if (signal == RED_SIGNAL) {
          tone(BUZZER_PIN, BUZZER_FREQUENCY_HZ);
        }
        vTaskDelay(pdMS_TO_TICKS(SCAN_BLINK_MS));
        if (signal == RED_SIGNAL) {
          noTone(BUZZER_PIN);
        }
        allRelayOff();
        if (i + 1 < SCAN_BLINK_COUNT) {
          vTaskDelay(pdMS_TO_TICKS(SCAN_BLINK_MS));
        }
      }
    }
    noTone(BUZZER_PIN);
    allRelayOff();
    restoreStatus();
  }
}

// Never block loop() - if the queue is full, drop the signal instead of hanging.
void queueLight(LightSignal signal)
{
  if (xQueueSend(lightQueue, &signal, 0) != pdTRUE) {
    Log.println("[WARN] Light queue full; signal dropped");
  }
}

void passRelay()
{
  Log.println("PASS / GREEN: blink 5 times, then OFF");
  queueLight(GREEN_SIGNAL);
}

void failRelay()
{
  Log.println("FAIL / RED: blink with buzzer 5 times, then OFF");
  queueLight(RED_SIGNAL);
}

void printRelayHelp()
{
  Log.println();
  Log.println("Manual relay commands:");
  Log.println("  G or 1 = blink green 5 times");
  Log.println("  R or 3 = blink red with buzzer 5 times");
  Log.println("  O or - = all relays off");
  Log.println("  +      = blink both 5 times");
  Log.println("  0      = show this help");
  Log.println();
}

void handleCommandChar(char ch)
{
  if (ch == '0') {
    printRelayHelp();
  } else if (ch == 'G' || ch == 'g' || ch == '1') {
    passRelay();
  } else if (ch == 'R' || ch == 'r' || ch == '3') {
    failRelay();
  } else if (ch == 'O' || ch == 'o' || ch == '-') {
    Log.println("All relays off");
    queueLight(OFF_SIGNAL);
  } else if (ch == '+') {
    Log.println("Both relays: blink 5 times, then OFF");
    queueLight(BOTH_SIGNAL);
  }
}

void handleSerialCommand()
{
  while (Serial.available()) {
    handleCommandChar(Serial.read());
  }
}

// ------------------------- Access Point (WiFi for the camera) -------------------------

// Runs on the WiFi event task: only set flags here, loop() does the work.
void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info)
{
  switch (event) {
    case ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED: {
      DhcpLease lease;
      lease.ip = info.wifi_ap_staipassigned.ip.addr;
      memcpy(lease.mac, info.wifi_ap_staipassigned.mac, 6);
      if (dhcpQueue != nullptr) {
        xQueueSend(dhcpQueue, &lease, 0);
      }
      break;
    }
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      staEventGotIp = true;
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      staDisconnectReason = info.wifi_sta_disconnected.reason;
      staEventLost = true;
      break;
    default:
      break;
  }
}

// ------------------------- Office WiFi (station) for remote log access -------------------------

void startStation()
{
  if (strlen(STA_SSID) == 0) {
    return;
  }
  WiFi.setAutoReconnect(false);  // we retry slowly ourselves: each scan briefly disturbs the camera link
  WiFi.setHostname(MDNS_NAME);
  WiFi.begin(STA_SSID, STA_PASSWORD);
  staLastAttemptMs = millis();
  staAttempts = 1;
  Log.printf("[STA] Connecting to office WiFi \"%s\"...\n", STA_SSID);
}

void updateStation()
{
  if (strlen(STA_SSID) == 0) {
    return;
  }

  if (staEventGotIp) {
    staEventGotIp = false;
    staConnected = true;
    staAttempts = 0;
    Log.print("[STA] Office WiFi connected. Web log: http://");
    Log.print(WiFi.localIP());
    Log.printf("  or http://%s.local  (rssi %d dBm, channel %d)\n", MDNS_NAME, WiFi.RSSI(), WiFi.channel());
    if (!mdnsStarted && MDNS.begin(MDNS_NAME)) {
      MDNS.addService("http", "tcp", 80);
      MDNS.enableArduino(3232, true);  // lets Arduino IDE list "tbh-cam" as a network port (OTA)
      mdnsStarted = true;
    }
  }

  if (staEventLost) {
    staEventLost = false;
    if (staConnected) {
      Log.printf("[STA] Office WiFi lost (reason %u)\n", (unsigned)staDisconnectReason);
    } else if (staAttempts <= 3) {
      Log.printf("[STA] Office WiFi connect failed (reason %u)\n", (unsigned)staDisconnectReason);
    }
    staConnected = false;
  }

  if (!staConnected && WiFi.status() != WL_CONNECTED) {
    unsigned long interval = staAttempts >= 5 ? STA_RETRY_SLOW_MS : STA_RETRY_MS;
    if (millis() - staLastAttemptMs >= interval) {
      staLastAttemptMs = millis();
      staAttempts++;
      WiFi.disconnect(false, false);
      WiFi.begin(STA_SSID, STA_PASSWORD);
    }
  }
}

void startAccessPoint()
{
  showStatus("Starting WiFi AP", AP_SSID);

  WiFi.persistent(false);  // do not write WiFi settings to flash
  WiFi.onEvent(onWiFiEvent);
  WiFi.mode(strlen(STA_SSID) > 0 ? WIFI_AP_STA : WIFI_AP);
  // Lower TX power = much lower current spikes. Full power (19.5 dBm) caused brownout resets
  // on weak USB supplies. Raise it only if the camera / office WiFi signal is too weak.
  WiFi.setTxPower(WIFI_TX_POWER);

  if (!WiFi.softAP(AP_SSID, AP_PASSWORD, AP_CHANNEL, AP_HIDDEN, AP_MAX_CLIENTS)) {
    Log.println("[ERROR] Could not start WiFi AP (password must be >= 8 chars); restarting");
    showStatus("WiFi AP failed", "Restarting...");
    delay(2000);
    ESP.restart();
  }
  delay(100);
  WiFi.softAPConfig(AP_IP, AP_IP, AP_SUBNET);
  esp_wifi_set_ps(WIFI_PS_NONE);  // no modem sleep -> lower, steadier latency to the camera

  Log.println();
  Log.print("WiFi AP started. SSID: ");
  Log.print(AP_SSID);
  Log.print("  Board IP: ");
  Log.println(WiFi.softAPIP());
  showStatus("Wait camera WiFi", AP_SSID);
}

// RSSI of the camera (matched by MAC), as seen by the ESP32. 0 = unknown.
int cameraRssi()
{
  wifi_sta_list_t list;
  if (esp_wifi_ap_get_sta_list(&list) != ESP_OK || list.num == 0) {
    return 0;
  }
  for (int i = 0; i < list.num; i++) {
    if (cameraMacKnown && memcmp(list.sta[i].mac, cameraMac, 6) == 0) {
      return list.sta[i].rssi;
    }
  }
  return list.num == 1 ? list.sta[0].rssi : 0;
}

void rememberClient(const DhcpLease& lease)
{
  for (int i = 0; i < clientCount; i++) {
    if (memcmp(clients[i].mac, lease.mac, 6) == 0) {
      clients[i].ip = lease.ip;  // same device, maybe a new IP
      return;
    }
  }
  if (clientCount < MAX_KNOWN_CLIENTS) {
    clients[clientCount++] = lease;
  } else {
    clients[MAX_KNOWN_CLIENTS - 1] = lease;
  }
}

void setCameraIp(const IPAddress& ip)
{
  uint32_t raw = (uint32_t)ip;
  if (raw == 0 || raw == cameraIpRaw) {
    return;
  }

  cameraIpRaw = raw;
  cameraMacKnown = false;
  for (int i = 0; i < clientCount; i++) {
    if (clients[i].ip == raw) {
      memcpy(cameraMac, clients[i].mac, 6);
      cameraMacKnown = true;
    }
  }
  String host = ip.toString();
  hikvisionUrl = "http://" + host + hikvisionUri;
  hikvisionTimeUrl = "http://" + host + hikvisionTimeUri;

  // New address: drop the old socket and digest state, and re-read the camera clock.
  acsHttp.setReuse(false);
  acsHttp.end();
  acsDigestChallenge = "";
  timeDigestChallenge = "";
  acsDigestNonceCount = 0;
  timeDigestNonceCount = 0;
  clockReady = false;
  lastClockRetryMs = 0;

  Log.print("[WiFi] Camera IP set to ");
  Log.println(host);
}

// The current camera guess does not answer HTTP: switch to the next device that got an IP.
void tryNextCameraCandidate()
{
  if (strlen(CAMERA_STATIC_IP) > 0 || clientCount < 2) {
    return;
  }
  int current = -1;
  for (int i = 0; i < clientCount; i++) {
    if (clients[i].ip == cameraIpRaw) {
      current = i;
    }
  }
  int next = (current + 1) % clientCount;
  if (clients[next].ip == cameraIpRaw) {
    return;
  }
  IPAddress nextIp(clients[next].ip);
  Log.print("[WiFi] ");
  Log.print(IPAddress(cameraIpRaw));
  Log.print(" does not answer like a camera (phone?); trying ");
  Log.println(nextIp);
  setCameraIp(nextIp);
}

// Returns true when the camera is on the ESP32 WiFi and its IP is known.
bool updateCameraLink()
{
  DhcpLease lease;
  while (xQueueReceive(dhcpQueue, &lease, 0) == pdTRUE) {
    IPAddress ip(lease.ip);
    Log.printf("[WiFi] Client %02X:%02X:%02X:%02X:%02X:%02X got IP ",
               lease.mac[0], lease.mac[1], lease.mac[2], lease.mac[3], lease.mac[4], lease.mac[5]);
    Log.println(ip);
    rememberClient(lease);
    if (strlen(CAMERA_STATIC_IP) == 0) {
      if (cameraIpRaw == 0) {
        setCameraIp(ip);  // first guess; switched later if it does not answer like a camera
      } else if (cameraMacKnown && memcmp(lease.mac, cameraMac, 6) == 0) {
        setCameraIp(ip);  // the camera rejoined with a different IP
      }
    }
  }

  if (WiFi.softAPgetStationNum() == 0) {
    if (cameraLinked) {
      cameraLinked = false;
      Log.println("[WARN] Camera left the ESP32 WiFi; waiting for it to rejoin");
      showStatus("Camera WiFi lost", "Waiting...");
    } else if (strncmp(statusLine1, "Camera WiFi lost", 16) != 0) {
      showStatus("Wait camera WiFi", AP_SSID);
    }
    stationSeenMs = 0;
    return false;
  }

  if (stationSeenMs == 0) {
    stationSeenMs = millis();
  }

  if (cameraIpRaw == 0) {
    if (millis() - stationSeenMs < CAMERA_IP_WAIT_MS) {
      showStatus("Camera joined", "Waiting for IP");
      return false;
    }
    IPAddress fallback;
    fallback.fromString(CAMERA_FALLBACK_IP);
    Log.println("[WARN] No DHCP lease seen; using CAMERA_FALLBACK_IP");
    setCameraIp(fallback);
  }

  if (!cameraLinked) {
    cameraLinked = true;
    String ipText = IPAddress(cameraIpRaw).toString();
    Log.print("[WiFi] Camera linked at ");
    Log.print(ipText);
    Log.print("  RSSI ");
    Log.print(cameraRssi());
    Log.println(" dBm");
    showStatus("Camera linked", ipText.c_str());
  }
  return true;
}

// ------------------------- Web log server (http://192.168.4.1) -------------------------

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

void handleWebLog()
{
  // Copy a consistent snapshot, then send it without holding the lock.
  char* snapshot = (char*)malloc(LOG_BUFFER_SIZE);
  if (snapshot == nullptr) {
    webServer.send(503, "text/plain", "low memory");
    return;
  }
  portENTER_CRITICAL(&logMux);
  uint32_t used = logRing.used;
  uint32_t start = (logRing.head + LOG_BUFFER_SIZE - used) % LOG_BUFFER_SIZE;
  uint32_t firstLen = min<uint32_t>(used, LOG_BUFFER_SIZE - start);
  memcpy(snapshot, logRing.data + start, firstLen);
  memcpy(snapshot + firstLen, logRing.data, used - firstLen);
  portEXIT_CRITICAL(&logMux);

  webServer.sendHeader("Cache-Control", "no-store");
  webServer.setContentLength(used);
  webServer.send(200, "text/plain; charset=utf-8", "");
  if (used > 0) {
    webServer.sendContent(snapshot, used);
  }
  free(snapshot);
}

void handleWebStatus()
{
  char text[300];
  String camIp = cameraIpRaw ? IPAddress(cameraIpRaw).toString() : String("unknown");
  String staIp = staConnected ? WiFi.localIP().toString() : String("not connected");
  snprintf(text, sizeof(text),
           "LCD: %s / %s\nCamera: %s  rssi %d dBm | fails in a row: %d\n"
           "Uptime %lus | heap %lu | clients %d | office WiFi %s rssi %d ch %d",
           statusLine1, statusLine2, camIp.c_str(), cameraRssi(), consecutivePollFails,
           millis() / 1000, (unsigned long)ESP.getFreeHeap(), WiFi.softAPgetStationNum(),
           staIp.c_str(), staConnected ? WiFi.RSSI() : 0, WiFi.channel());
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send(200, "text/plain; charset=utf-8", text);
}

void handleWebCmd()
{
  String c = webServer.arg("c");
  if (c.length() == 1) {
    Log.print("[WEB] command ");
    Log.println(c);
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

// Web server + OTA run in their own task so they answer even while loop() waits on the camera.
void webTask(void*)
{
  for (;;) {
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
  webServer.begin();

  // Firmware upload over WiFi (Arduino IDE: Tools -> Port -> network port "tbh-cam").
  ArduinoOTA.setHostname(MDNS_NAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.setMdnsEnabled(false);  // mDNS is started by updateStation()
  ArduinoOTA.onStart([]() {
    Log.println("[OTA] Firmware update started");
    showStatus("Updating...", "Do not unplug");
  });
  ArduinoOTA.onError([](ota_error_t error) {
    Log.printf("[OTA] Update failed (error %u)\n", (unsigned)error);
  });
  ArduinoOTA.begin();

  xTaskCreatePinnedToCore(webTask, "web", 8192, nullptr, 1, nullptr, 0);
  Log.println("Web log: http://192.168.4.1 (TBH-CAM) or the office-WiFi IP");
}

// ------------------------- Time -------------------------

bool syncClock()
{
  showStatus("Syncing time", "Hikvision camera");

  if (syncFromHikvisionTime()) {
    Log.println("Time synced from Hikvision");
    return true;
  }

  Log.println("[WARN] Hikvision time sync failed; will retry before polling");
  showStatus("Camera time err", "Retrying in 5s");
  return false;
}

String isoTime(time_t value)
{
  struct tm timeInfo;
  localtime_r(&value, &timeInfo);

  char buffer[32];
  strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S", &timeInfo);

  return String(buffer) + ISO_TIME_OFFSET;
}

String makeSearchId()
{
  return String((uint32_t)esp_random(), HEX) + "-" + String(millis(), HEX);
}

// ------------------------- Event polling -------------------------

String md5Hex(const String& value)
{
  MD5Builder md5;
  md5.begin();
  md5.add(value);
  md5.calculate();
  return md5.toString();
}

String getDigestValue(const String& challenge, const String& key)
{
  String token = key + "=\"";
  int start = challenge.indexOf(token);
  if (start >= 0) {
    start += token.length();
    int end = challenge.indexOf('"', start);
    return end >= 0 ? challenge.substring(start, end) : "";
  }

  token = key + "=";
  start = challenge.indexOf(token);
  if (start < 0) {
    return "";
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

String makeDigestAuthorization(const String& challenge, const String& method, const String& uri, uint32_t& nonceCount)
{
  String realm = getDigestValue(challenge, "realm");
  String nonce = getDigestValue(challenge, "nonce");
  String qopList = getDigestValue(challenge, "qop");
  String opaque = getDigestValue(challenge, "opaque");
  String algorithm = getDigestValue(challenge, "algorithm");

  if (realm.length() == 0 || nonce.length() == 0) {
    return "";
  }

  if (algorithm.length() == 0) {
    algorithm = "MD5";
  }

  String qop = "";
  if (qopList.indexOf("auth") >= 0) {
    qop = "auth";
  }

  nonceCount++;
  char ncBuffer[9];
  snprintf(ncBuffer, sizeof(ncBuffer), "%08lx", (unsigned long)nonceCount);
  String nc = ncBuffer;
  String cnonce = makeSearchId();
  String ha1 = md5Hex(String(HIKVISION_USERNAME) + ":" + realm + ":" + String(HIKVISION_PASSWORD));
  String ha2 = md5Hex(method + ":" + uri);
  String response;

  if (qop.length() > 0) {
    response = md5Hex(ha1 + ":" + nonce + ":" + nc + ":" + cnonce + ":" + qop + ":" + ha2);
  } else {
    response = md5Hex(ha1 + ":" + nonce + ":" + ha2);
  }

  String auth = "Digest username=\"" + String(HIKVISION_USERNAME) + "\"";
  auth += ", realm=\"" + realm + "\"";
  auth += ", nonce=\"" + nonce + "\"";
  auth += ", uri=\"" + uri + "\"";
  auth += ", algorithm=" + algorithm;
  auth += ", response=\"" + response + "\"";

  if (opaque.length() > 0) {
    auth += ", opaque=\"" + opaque + "\"";
  }
  if (qop.length() > 0) {
    auth += ", qop=" + qop;
    auth += ", nc=" + nc;
    auth += ", cnonce=\"" + cnonce + "\"";
  }

  return auth;
}

String xmlTagValue(const String& xml, const String& tag)
{
  String openTag = "<" + tag + ">";
  String closeTag = "</" + tag + ">";
  int start = xml.indexOf(openTag);
  if (start < 0) {
    return "";
  }

  start += openTag.length();
  int end = xml.indexOf(closeTag, start);
  if (end < 0) {
    return "";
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

  struct tm timeInfo = {};
  timeInfo.tm_year = isoLocalTime.substring(0, 4).toInt() - 1900;
  timeInfo.tm_mon = isoLocalTime.substring(5, 7).toInt() - 1;
  timeInfo.tm_mday = isoLocalTime.substring(8, 10).toInt();
  timeInfo.tm_hour = isoLocalTime.substring(11, 13).toInt();
  timeInfo.tm_min = isoLocalTime.substring(14, 16).toInt();
  timeInfo.tm_sec = isoLocalTime.substring(17, 19).toInt();
  timeInfo.tm_isdst = -1;

  time_t epoch = mktime(&timeInfo);
  if (epoch <= 0) {
    return false;
  }

  timeval now = {epoch, 0};
  settimeofday(&now, nullptr);
  return true;
}

int getText(const String& url, const String& uri, String* body, String* wwwAuthenticate, const String& authorization = "")
{
  HTTPClient http;
  const char* authHeaders[] = {"WWW-Authenticate"};

  http.begin(url);
  http.setConnectTimeout(HTTP_TIMEOUT_MS);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.collectHeaders(authHeaders, 1);
  if (authorization.length() > 0) {
    http.addHeader("Authorization", authorization);
  }

  int statusCode = http.GET();
  *body = http.getString();
  *wwwAuthenticate = http.header("WWW-Authenticate");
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
  int statusCode = -1;

  if (timeDigestChallenge.length() > 0) {
    String authorization = makeDigestAuthorization(timeDigestChallenge, "GET", hikvisionTimeUri, timeDigestNonceCount);
    statusCode = getText(hikvisionTimeUrl, hikvisionTimeUri, &body, &wwwAuthenticate, authorization);
  }

  if (timeDigestChallenge.length() == 0) {
    statusCode = getText(hikvisionTimeUrl, hikvisionTimeUri, &body, &wwwAuthenticate);
  }

  if (statusCode == HTTP_CODE_UNAUTHORIZED) {
    timeDigestChallenge = wwwAuthenticate;
    timeDigestNonceCount = 0;
    String authorization = makeDigestAuthorization(timeDigestChallenge, "GET", hikvisionTimeUri, timeDigestNonceCount);
    if (authorization.length() == 0) {
      Log.println("[WARN] Hikvision time digest challenge was missing realm or nonce");
      return false;
    }

    statusCode = getText(hikvisionTimeUrl, hikvisionTimeUri, &body, &wwwAuthenticate, authorization);
  }

  lastTimeHttpStatus = statusCode;
  if (statusCode != HTTP_CODE_OK) {
    Log.print("[WARN] Hikvision time HTTP status ");
    Log.println(statusCode);
    return false;
  }

  String localTime = xmlTagValue(body, "localTime");
  if (localTime.length() == 0) {
    Log.println("[WARN] Hikvision time response did not include localTime");
    return false;
  }

  return setClockFromIsoLocalTime(localTime);
}

String makePayload(int position, const String& startTime, const String& endTime)
{
  StaticJsonDocument<512> doc;
  JsonObject cond = doc.createNestedObject("AcsEventCond");

  cond["searchID"] = makeSearchId();
  cond["searchResultPosition"] = position;
  cond["maxResults"] = MAX_RESULTS;
  cond["major"] = 0;
  cond["minor"] = 0;
  cond["startTime"] = startTime;
  cond["endTime"] = endTime;

  String payload;
  serializeJson(doc, payload);
  return payload;
}

int postJsonToDoc(const String& payload, JsonDocument& doc, String* wwwAuthenticate, const String& authorization = "")
{
  HTTPClient& http = acsHttp;
  const char* authHeaders[] = {"WWW-Authenticate"};

  // Hikvision silently drops idle keep-alive sockets; reusing one makes the request
  // hang until the read timeout (status -11). Open a fresh connection every time
  // (HTTPClient then sends "Connection: close").
  http.setReuse(false);
  http.begin(hikvisionUrl);
  http.setConnectTimeout(HTTP_TIMEOUT_MS);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.collectHeaders(authHeaders, 1);
  http.addHeader("Content-Type", "application/json");
  if (authorization.length() > 0) {
    http.addHeader("Authorization", authorization);
  }

  unsigned long postStartMs = millis();
  int statusCode = http.POST((uint8_t*)payload.c_str(), payload.length());
  lastPostMs = millis() - postStartMs;
  lastParseMs = 0;
  *wwwAuthenticate = http.header("WWW-Authenticate");

  if (statusCode == HTTP_CODE_OK) {
    unsigned long parseStartMs = millis();
    doc.clear();
    DeserializationError error = deserializeJson(
      doc,
      http.getStream(),
      DeserializationOption::Filter(acsEventFilter)
    );
    lastParseMs = millis() - parseStartMs;
    if (error) {
      Log.print("[WARN] JSON parse failed: ");
      Log.println(error.c_str());
      statusCode = -2;
    }
  } else if (statusCode > 0 && statusCode != HTTP_CODE_UNAUTHORIZED) {
    String body = http.getString();
    if (body.length() > 0) {
      Log.println(body);
    }
  }

  lastHttpStatus = statusCode;
  http.end();

  return statusCode;
}

bool postAcsEventSearchInner(int position, const String& startTime, const String& endTime, JsonDocument& doc)
{
  String payload = makePayload(position, startTime, endTime);
  String wwwAuthenticate;
  int statusCode = -1;

  if (acsDigestChallenge.length() > 0) {
    String authorization = makeDigestAuthorization(acsDigestChallenge, "POST", hikvisionUri, acsDigestNonceCount);
    statusCode = postJsonToDoc(payload, doc, &wwwAuthenticate, authorization);
    if (statusCode == HTTP_CODE_OK) {
      return true;
    }
  }

  if (acsDigestChallenge.length() == 0) {
    statusCode = postJsonToDoc(payload, doc, &wwwAuthenticate);
  }

  if (statusCode == HTTP_CODE_UNAUTHORIZED) {
    acsDigestChallenge = wwwAuthenticate;
    acsDigestNonceCount = 0;
    String authorization = makeDigestAuthorization(acsDigestChallenge, "POST", hikvisionUri, acsDigestNonceCount);
    if (authorization.length() == 0) {
      Log.println("[WARN] Digest auth challenge was missing realm or nonce");
      return false;
    }

    statusCode = postJsonToDoc(payload, doc, &wwwAuthenticate, authorization);
  }

  if (statusCode != HTTP_CODE_OK) {
    Log.print("[WARN] Hikvision HTTP status ");
    Log.println(statusCode);
    return false;
  }

  return true;
}

bool isTransportError(int statusCode)
{
  return statusCode == HTTPC_ERROR_READ_TIMEOUT || statusCode == HTTPC_ERROR_CONNECTION_REFUSED ||
         statusCode == HTTPC_ERROR_CONNECTION_LOST || statusCode == HTTPC_ERROR_SEND_PAYLOAD_FAILED ||
         statusCode == HTTPC_ERROR_NOT_CONNECTED;
}

// Wrapper that measures how long the whole camera request took (incl. digest retry).
// A single timeout/connection error is retried once on a fresh socket (with a new digest nc).
bool postAcsEventSearch(int position, const String& startTime, const String& endTime, JsonDocument& doc)
{
  unsigned long t0 = millis();
  bool ok = postAcsEventSearchInner(position, startTime, endTime, doc);
  if (!ok && isTransportError(lastHttpStatus)) {
    Log.printf("[WARN] Camera request failed (%d); retrying once\n", lastHttpStatus);
    feedWatchdog();
    delay(100);
    ok = postAcsEventSearchInner(position, startTime, endTime, doc);
  }
  lastRequestTotalMs = millis() - t0;

  if (!ok && consecutivePollFails + 1 >= 3) {
    // Only show the error on the LCD when it keeps happening, not for one blip.
    char detail[17];
    snprintf(detail, sizeof(detail), "HTTP status %d", lastHttpStatus);
    showStatus("Camera API error", detail);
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

  if (!ENABLE_POLL_LOG) {
    return;
  }

  if (ok) {
    // Serial only: one OK line per second would push everything else out of the web log.
    Serial.printf("[POLL] t=%lus OK  cam rssi=%d dBm | camera=%lu ms (reply %lu + parse %lu) | poll=%lu ms | pages=%d events=%d | heap=%lu\n",
                  millis() / 1000, cameraRssi(), lastRequestTotalMs, lastPostMs, lastParseMs,
                  pollTotalMs, pages, totalMatches, (unsigned long)ESP.getFreeHeap());
  } else {
    // status -1 = connect failed/refused, -11 = read timeout, -2 = JSON parse error
    Log.printf("[POLL] t=%lus FAIL status=%d cam rssi=%d dBm | waited=%lu ms | consecutive fails=%d | heap=%lu\n",
                  millis() / 1000, lastHttpStatus, cameraRssi(), lastRequestTotalMs,
                  consecutivePollFails + 1, (unsigned long)ESP.getFreeHeap());
  }

  if (statPolls >= (unsigned long)STATS_EVERY_POLLS) {
    unsigned long avgMs = statOkCount > 0 ? statOkSumMs / statOkCount : 0;
    Log.printf("[STATS] last %lu polls: ok=%lu fail=%lu | camera avg=%lu ms max=%lu ms | cam rssi=%d dBm\n",
                  statPolls, statOkCount, statFails, avgMs, statOkMaxMs, cameraRssi());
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
  if (serialHash == 0) {
    return false;
  }

  for (size_t i = 0; i < SEEN_SERIAL_COUNT; i++) {
    if (seenSerialHashes[i] == serialHash) {
      return true;
    }
  }

  return false;
}

void rememberSerialHash(uint32_t serialHash)
{
  if (serialHash == 0) {
    return;
  }

  seenSerialHashes[seenSerialIndex] = serialHash;
  seenSerialIndex = (seenSerialIndex + 1) % SEEN_SERIAL_COUNT;
}

const char* classifyEvent(JsonObject event)
{
  int major = event["major"] | -1;
  int minor = event["minor"] | -1;

  if (major != 5) {
    return nullptr;
  }
  if (minor == 75) {
    return "PASS";
  }
  if (minor == 76) {
    return "FAIL";
  }

  return nullptr;
}

void handleEvent(const char* result, JsonObject event, const String& eventKey)
{
  const char* employeeId = event["employeeNoString"] | "UNKNOWN";
  const char* name = event["name"] | "UNKNOWN";

  Log.print(employeeId);
  Log.print(" | ");
  Log.print(name);
  Log.print(" | ");
  Log.print(result);
  Log.print(" | ");
  Log.print(isoTime(time(nullptr)));
  Log.print(" | serialNo=");
  Log.println(eventKey);

  if (strcmp(result, "PASS") == 0) {
    passRelay();
  } else {
    failRelay();
  }
}

void processEvents(JsonArray events)
{
  for (JsonObject event : events) {
    String eventKey;
    JsonVariant serial = event["serialNo"];
    if (serial.isNull()) {
      // Fall back to the filtered event if the device omits serialNo.
      serializeJson(event, eventKey);
    } else {
      serializeJson(serial, eventKey);
    }
    uint32_t serialHash = hashText(eventKey.c_str());
    if (hasSeenSerialHash(serialHash)) {
      continue;
    }
    rememberSerialHash(serialHash);

    const char* result = classifyEvent(event);
    if (result == nullptr) {
      // Not a PASS/FAIL event - log it so unexpected codes are visible in the web log.
      Log.printf("[EVENT] ignored major=%d minor=%d emp=%s serialNo=%s\n",
                 (int)(event["major"] | -1), (int)(event["minor"] | -1),
                 (const char*)(event["employeeNoString"] | "-"), eventKey.c_str());
      continue;
    }

    handleEvent(result, event, eventKey);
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

  String startTime = isoTime(nextStart - OVERLAP_SECONDS);
  String endTime = isoTime(now);
  int position = 0;
  int totalMatches = 0;
  bool complete = true;
  int pages = 0;
  unsigned long pollStartMs = millis();

  do {
    feedWatchdog();
    acsEventDoc.clear();

    if (!postAcsEventSearch(position, startTime, endTime, acsEventDoc)) {
      complete = false;
      break;
    }

    pages++;
    JsonObject acsEvent = acsEventDoc["AcsEvent"].as<JsonObject>();
    JsonArray infoList = acsEvent["InfoList"].as<JsonArray>();
    totalMatches = acsEvent["totalMatches"] | infoList.size();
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
    // Line 2 shows the office-WiFi IP (for the web log) when connected.
    showStatus("Monitoring", staConnected ? WiFi.localIP().toString().c_str() : "Scan ready");
  }
  logPoll(complete, pages, totalMatches, millis() - pollStartMs);
  return complete;
}

// Escalate when the camera keeps failing.
void handlePollFailure()
{
  consecutivePollFails++;
  Log.print("[WARN] Consecutive poll failures: ");
  Log.println(consecutivePollFails);

  if (consecutivePollFails % FAILS_RESET_AUTH == 0) {
    Log.println("[WARN] Resetting digest auth state");
    acsDigestChallenge = "";
    timeDigestChallenge = "";
    acsDigestNonceCount = 0;
    timeDigestNonceCount = 0;
    monitorReady = false;  // play the READY signal again once the camera recovers
  }

  if (consecutivePollFails >= FAILS_RESTART) {
    Log.println("[ERROR] Camera unreachable too long; restarting board");
    showStatus("Restarting...", "Camera offline");
    delay(500);
    ESP.restart();
  }

  if (consecutivePollFails % FAILS_KICK_CAMERA == 0) {
    Log.println("[WARN] Disconnecting camera from AP so it rejoins");
    esp_wifi_deauth_sta(0);  // 0 = all clients; the camera reconnects by itself
  }
}

// ------------------------- Arduino lifecycle -------------------------

void setup()
{
  setCpuFrequencyMhz(CPU_FREQ_MHZ);
  Serial.begin(115200);
  delay(200);
  initLog();
  initJsonFilter();
  setenv("TZ", TZ_INFO, 1);
  tzset();

  Wire.begin(LCD_SDA_PIN, LCD_SCL_PIN);
  lcd.begin(16, 2);
  lcd.setBacklight(255);
  lcdMutex = xSemaphoreCreateMutex();
  if (lcdMutex == nullptr) {
    Log.println("[ERROR] Could not create LCD mutex");
    while (true) delay(1000);
  }
  showLcd("Waiting...", "OUTPUTS OFF");

  pinMode(RELAY_GREEN_PIN, OUTPUT);
  pinMode(RELAY_RED_PIN, OUTPUT);
  allRelayOff();

  if (BUZZER_PIN >= 0) {
    pinMode(BUZZER_PIN, OUTPUT);
  }

  dhcpQueue = xQueueCreate(8, sizeof(DhcpLease));
  lightQueue = xQueueCreate(32, sizeof(LightSignal));
  if (lightQueue == nullptr || xTaskCreate(lightTask, "lights", 4096, nullptr, 1, nullptr) != pdPASS) {
    Log.println("[ERROR] Could not start relay task");
    while (true) delay(1000);
  }

  printRelayHelp();

  initWatchdog();
  startAccessPoint();
  startStation();
  startWebServer();

  if (strlen(CAMERA_STATIC_IP) > 0) {
    IPAddress ip;
    if (ip.fromString(CAMERA_STATIC_IP)) {
      setCameraIp(ip);
    } else {
      Log.println("[ERROR] CAMERA_STATIC_IP is not a valid IP address");
    }
  }

  Log.println();
  Log.println("========================================");
  Log.println(" GreenOrRedTBH ESP32 Hikvision Monitor");
  Log.println(" Mode: ESP32 WiFi AP -> camera");
  Log.println("========================================");
}

void loop()
{
  feedWatchdog();
  handleSerialCommand();
  updateStation();

  // Heap guard: restart before fragmentation makes the board unstable.
  if (millis() - lastHeapCheckMs >= HEAP_CHECK_INTERVAL_MS) {
    lastHeapCheckMs = millis();
    if (ESP.getFreeHeap() < HEAP_MIN_FREE_BYTES) {
      Log.println("[ERROR] Low heap; restarting board");
      showStatus("Low memory", "Restarting...");
      delay(500);
      ESP.restart();
    }
  }

  // Wait until the camera has joined the ESP32 WiFi and its IP is known.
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
      return;
    }
    lastClockRetryMs = retryMs;
    if (!syncClock()) {
      // Could not even connect (e.g. -1): that device is probably the phone, not the camera.
      if (lastTimeHttpStatus < 0) {
        tryNextCameraCandidate();
      }
      return;
    }
    if (cameraMacKnown) {
      Log.printf("[WiFi] Camera confirmed at %s (MAC %02X:%02X:%02X:%02X:%02X:%02X)\n",
                 IPAddress(cameraIpRaw).toString().c_str(), cameraMac[0], cameraMac[1],
                 cameraMac[2], cameraMac[3], cameraMac[4], cameraMac[5]);
    }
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
  if (nowMs - lastPollMs >= POLL_INTERVAL_MS) {
    lastPollMs = nowMs;
    if (pollHikvision()) {
      consecutivePollFails = 0;
      if (!monitorReady) {
        monitorReady = true;
        queueLight(READY_SIGNAL);
        Log.println("READY - scan now.");
      }
    } else {
      handlePollFailure();
    }
  }
}