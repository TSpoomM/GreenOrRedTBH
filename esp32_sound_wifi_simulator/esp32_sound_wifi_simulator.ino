#include <Wire.h>
#include <LiquidCrystal_PCF8574.h>

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <MD5Builder.h>
#include <WiFi.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdlib.h>
#include <sys/time.h>
#include <time.h>

// ------------------------- User config -------------------------
const char* WIFI_SSID = "CHANGE_ME";
const char* WIFI_PASSWORD = "CHANGE_ME";

const char* HIKVISION_IP = "10.3.8.39";
const char* HIKVISION_USERNAME = "CHANGE_ME";
const char* HIKVISION_PASSWORD = "CHANGE_ME";

// Match the Hikvision device's local timezone. Change both values if it is elsewhere.
const char* TZ_INFO = "ICT-7";
const char* ISO_TIME_OFFSET = "+07:00";

// FIX 1: GPIO 34/35 are input-only on ESP32, so the relays moved to 16/17.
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
// Hikvision can take 1-3 s to answer an event search, so 1.5 s was too short (-1 / -11 errors).
const uint16_t HTTP_TIMEOUT_MS = 4000;

// Print one diagnostic line per poll (RSSI + camera response time) and a summary every N polls.
const bool ENABLE_POLL_LOG = true;
const int STATS_EVERY_POLLS = 60;
const unsigned long WIFI_CONNECT_TIMEOUT_MS = 15000;
const unsigned long WIFI_RETRY_INTERVAL_MS = 5000;
const int OVERLAP_SECONDS = 5;
const int MAX_RESULTS = 20;
const size_t SEEN_SERIAL_COUNT = 500;
const uint32_t CPU_FREQ_MHZ = 160;      // 80 was slowing down WiFi/HTTP
const bool ENABLE_WIFI_SLEEP = false;   // power-save adds latency and causes timeouts

// FIX 3: watchdog - restart the board if loop() does not respond for this long.
const uint32_t WDT_TIMEOUT_S = 30;

// FIX 4: when the network/camera was down, go back at most this far to fetch missed events.
const int MAX_CATCHUP_SECONDS = 30;

// FIX 5: re-sync the ESP32 clock from the camera periodically.
const unsigned long CLOCK_RESYNC_INTERVAL_MS = 3600000UL;  // 1 hour
const unsigned long CLOCK_RESYNC_RETRY_MS = 60000UL;       // retry after a failed re-sync

// FIX 6: escalation when the camera keeps failing.
const int FAILS_RESET_AUTH = 10;       // clear digest challenges every N consecutive failures
const int FAILS_RECONNECT_WIFI = 30;   // force a WiFi reconnect every N consecutive failures
const int FAILS_RESTART = 60;          // restart the board

// Heap guard (String usage fragments the heap over time).
const unsigned long HEAP_CHECK_INTERVAL_MS = 30000;
const uint32_t HEAP_MIN_FREE_BYTES = 20000;

// JSON capacity depends on the number and size of events returned per poll.
const size_t JSON_DOC_CAPACITY = 8192;

// ------------------------- Runtime state -------------------------

String hikvisionUrl;
String hikvisionUri = "/ISAPI/AccessControl/AcsEvent?format=json";
String hikvisionTimeUrl;
String hikvisionTimeUri = "/ISAPI/System/time";
time_t nextStart = 0;
unsigned long lastPollMs = 0;
unsigned long lastWiFiRetryMs = 0;
unsigned long lastClockRetryMs = 0;
unsigned long clockSyncDueMs = 0;
unsigned long lastHeapCheckMs = 0;
int consecutivePollFails = 0;
bool clockReady = false;
bool monitorReady = false;
bool wifiWasConnected = false;
char statusLine1[17] = "Starting...";
char statusLine2[17] = "OUTPUTS OFF";
SemaphoreHandle_t lcdMutex;

enum LightSignal : uint8_t { GREEN_SIGNAL, RED_SIGNAL, BOTH_SIGNAL, READY_SIGNAL, OFF_SIGNAL };
QueueHandle_t lightQueue;

uint32_t seenSerialHashes[SEEN_SERIAL_COUNT];
size_t seenSerialIndex = 0;
DynamicJsonDocument acsEventDoc(JSON_DOC_CAPACITY);
StaticJsonDocument<384> acsEventFilter;
String acsDigestChallenge;
String timeDigestChallenge;
uint32_t acsDigestNonceCount = 0;
uint32_t timeDigestNonceCount = 0;

// Persistent HTTP client for event polling so the TCP connection can be reused (keep-alive).
HTTPClient acsHttp;

// Diagnostics for the last request / rolling stats.
int lastHttpStatus = 0;
unsigned long lastPostMs = 0;          // time until the camera answered (headers received)
unsigned long lastParseMs = 0;         // time spent reading/parsing the JSON body
unsigned long lastRequestTotalMs = 0;  // whole request incl. digest retry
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

// FIX 2: never block loop() - if the queue is full, drop the signal instead of hanging.
void queueLight(LightSignal signal)
{
  if (xQueueSend(lightQueue, &signal, 0) != pdTRUE) {
    Serial.println("[WARN] Light queue full; signal dropped");
  }
}

void passRelay()
{
  Serial.println("PASS / GREEN: blink 5 times, then OFF");
  queueLight(GREEN_SIGNAL);
}

void failRelay()
{
  Serial.println("FAIL / RED: blink with buzzer 5 times, then OFF");
  queueLight(RED_SIGNAL);
}

void printRelayHelp()
{
  Serial.println();
  Serial.println("Manual relay commands:");
  Serial.println("  G or 1 = blink green 5 times");
  Serial.println("  R or 3 = blink red with buzzer 5 times");
  Serial.println("  O or - = all relays off");
  Serial.println("  +      = blink both 5 times");
  Serial.println("  0      = show this help");
  Serial.println();
}

void handleSerialCommand()
{
  while (Serial.available()) {
    char ch = Serial.read();

    if (ch == '0') {
      printRelayHelp();
    } else if (ch == 'G' || ch == 'g' || ch == '1') {
      passRelay();
    } else if (ch == 'R' || ch == 'r' || ch == '3') {
      failRelay();
    } else if (ch == 'O' || ch == 'o' || ch == '-') {
      Serial.println("All relays off");
      queueLight(OFF_SIGNAL);
    } else if (ch == '+') {
      Serial.println("Both relays: blink 5 times, then OFF");
      queueLight(BOTH_SIGNAL);
    }
  }
}

// ------------------------- WiFi and time -------------------------

const char* wifiErrorText(wl_status_t status)
{
  switch (status) {
    case WL_NO_SSID_AVAIL: return "SSID not found";
    case WL_CONNECT_FAILED: return "Auth failed";
    case WL_CONNECTION_LOST: return "Signal lost";
    default: return "Connect timeout";
  }
}

bool connectWiFi(bool reconnecting = false)
{
  showStatus(reconnecting ? "WiFi reconnect" : "Connecting WiFi", WIFI_SSID);

  // FIX 7: clean reconnect - drop the old attempt before starting a new one.
  WiFi.disconnect(true);
  delay(100);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(ENABLE_WIFI_SLEEP);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print("Connecting to WiFi");
  unsigned long startMs = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startMs < WIFI_CONNECT_TIMEOUT_MS) {
    delay(250);
    feedWatchdog();
    handleSerialCommand();
    Serial.print(".");
  }

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println();
    Serial.println("[WARN] WiFi connect timeout; will retry");
    showStatus("WiFi failed", wifiErrorText(WiFi.status()));
    lastWiFiRetryMs = millis();
    return false;
  }

  Serial.println();
  Serial.print("WiFi connected: ");
  Serial.println(WiFi.localIP());
  wifiWasConnected = true;
  showStatus("WiFi connected", WiFi.localIP().toString().c_str());
  return true;
}

bool syncClock()
{
  showStatus("Syncing time", "Hikvision camera");

  if (syncFromHikvisionTime()) {
    Serial.println("Time synced from Hikvision");
    return true;
  }

  Serial.println("[WARN] Hikvision time sync failed; will retry before polling");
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
      Serial.println("[WARN] Hikvision time digest challenge was missing realm or nonce");
      return false;
    }

    statusCode = getText(hikvisionTimeUrl, hikvisionTimeUri, &body, &wwwAuthenticate, authorization);
  }

  if (statusCode != HTTP_CODE_OK) {
    Serial.print("[WARN] Hikvision time HTTP status ");
    Serial.println(statusCode);
    return false;
  }

  String localTime = xmlTagValue(body, "localTime");
  if (localTime.length() == 0) {
    Serial.println("[WARN] Hikvision time response did not include localTime");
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
  HTTPClient& http = acsHttp;  // persistent client -> connection can be reused
  const char* authHeaders[] = {"WWW-Authenticate"};

  http.setReuse(true);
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
      Serial.print("[WARN] JSON parse failed: ");
      Serial.println(error.c_str());
      statusCode = -2;
    }
  } else if (statusCode > 0 && statusCode != HTTP_CODE_UNAUTHORIZED) {
    String body = http.getString();
    if (body.length() > 0) {
      Serial.println(body);
    }
  }

  lastHttpStatus = statusCode;
  if (statusCode != HTTP_CODE_OK) {
    http.setReuse(false);  // close the socket after any error so the next try starts clean
  }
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
      Serial.println("[WARN] Digest auth challenge was missing realm or nonce");
      return false;
    }

    statusCode = postJsonToDoc(payload, doc, &wwwAuthenticate, authorization);
  }

  if (statusCode != HTTP_CODE_OK) {
    Serial.print("[WARN] Hikvision HTTP status ");
    Serial.println(statusCode);
    char detail[17];
    snprintf(detail, sizeof(detail), "HTTP status %d", statusCode);
    showStatus("Camera API error", detail);
    return false;
  }

  return true;
}

// Wrapper that measures how long the whole camera request took (incl. digest retry).
bool postAcsEventSearch(int position, const String& startTime, const String& endTime, JsonDocument& doc)
{
  unsigned long t0 = millis();
  bool ok = postAcsEventSearchInner(position, startTime, endTime, doc);
  lastRequestTotalMs = millis() - t0;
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
    Serial.printf("[POLL] t=%lus OK   rssi=%d dBm | camera=%lu ms (reply %lu + parse %lu) | poll=%lu ms | pages=%d events=%d | heap=%lu\n",
                  millis() / 1000, WiFi.RSSI(), lastRequestTotalMs, lastPostMs, lastParseMs,
                  pollTotalMs, pages, totalMatches, (unsigned long)ESP.getFreeHeap());
  } else {
    // status -1 = connect failed/refused, -11 = read timeout, -2 = JSON parse error
    Serial.printf("[POLL] t=%lus FAIL status=%d rssi=%d dBm | waited=%lu ms | consecutive fails=%d | heap=%lu\n",
                  millis() / 1000, lastHttpStatus, WiFi.RSSI(), lastRequestTotalMs,
                  consecutivePollFails + 1, (unsigned long)ESP.getFreeHeap());
  }

  if (statPolls >= (unsigned long)STATS_EVERY_POLLS) {
    unsigned long avgMs = statOkCount > 0 ? statOkSumMs / statOkCount : 0;
    Serial.printf("[STATS] last %lu polls: ok=%lu fail=%lu | camera avg=%lu ms max=%lu ms | rssi=%d dBm\n",
                  statPolls, statOkCount, statFails, avgMs, statOkMaxMs, WiFi.RSSI());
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

  Serial.print(employeeId);
  Serial.print(" | ");
  Serial.print(name);
  Serial.print(" | ");
  Serial.print(result);
  Serial.print(" | ");
  Serial.print(isoTime(time(nullptr)));
  Serial.print(" | serialNo=");
  Serial.println(eventKey);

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
      continue;
    }

    handleEvent(result, event, eventKey);
  }
}

bool pollHikvision()
{
  time_t now = time(nullptr);

  // FIX 4: keep nextStart across outages so missed events are fetched,
  // but never reach back further than MAX_CATCHUP_SECONDS (avoids a burst of old alarms).
  if (nextStart > now) {
    nextStart = now;  // clock was moved back by a re-sync
  }
  if (now - nextStart > MAX_CATCHUP_SECONDS) {
    Serial.println("[INFO] Long gap since last poll; limiting catch-up window");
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
      Serial.println("[WARN] Hikvision response is missing event data");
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
    showStatus("Monitoring", "Scan ready");
  }
  logPoll(complete, pages, totalMatches, millis() - pollStartMs);
  return complete;
}

// FIX 6: escalate when the camera keeps failing.
void handlePollFailure()
{
  consecutivePollFails++;
  Serial.print("[WARN] Consecutive poll failures: ");
  Serial.println(consecutivePollFails);

  if (consecutivePollFails % FAILS_RESET_AUTH == 0) {
    Serial.println("[WARN] Resetting digest auth state");
    acsDigestChallenge = "";
    timeDigestChallenge = "";
    acsDigestNonceCount = 0;
    timeDigestNonceCount = 0;
    monitorReady = false;  // play the READY signal again once the camera recovers
  }

  if (consecutivePollFails >= FAILS_RESTART) {
    Serial.println("[ERROR] Camera unreachable too long; restarting board");
    showStatus("Restarting...", "Camera offline");
    delay(500);
    ESP.restart();
  }

  if (consecutivePollFails % FAILS_RECONNECT_WIFI == 0) {
    Serial.println("[WARN] Forcing WiFi reconnect");
    WiFi.disconnect(true);  // loop() will notice and reconnect
  }
}

// ------------------------- Arduino lifecycle -------------------------

void setup()
{
  setCpuFrequencyMhz(CPU_FREQ_MHZ);
  Serial.begin(115200);
  delay(200);
  initJsonFilter();
  setenv("TZ", TZ_INFO, 1);
  tzset();

  Wire.begin(LCD_SDA_PIN, LCD_SCL_PIN);
  lcd.begin(16, 2);
  lcd.setBacklight(255);
  lcdMutex = xSemaphoreCreateMutex();
  if (lcdMutex == nullptr) {
    Serial.println("[ERROR] Could not create LCD mutex");
    while (true) delay(1000);
  }
  showLcd("Waiting...", "OUTPUTS OFF");

  pinMode(RELAY_GREEN_PIN, OUTPUT);
  pinMode(RELAY_RED_PIN, OUTPUT);
  allRelayOff();

  if (BUZZER_PIN >= 0) {
    pinMode(BUZZER_PIN, OUTPUT);
  }

  lightQueue = xQueueCreate(32, sizeof(LightSignal));
  // Stack raised from 3072 to 4096 for headroom with I2C/LCD calls.
  if (lightQueue == nullptr || xTaskCreate(lightTask, "lights", 4096, nullptr, 1, nullptr) != pdPASS) {
    Serial.println("[ERROR] Could not start relay task");
    while (true) delay(1000);
  }

  printRelayHelp();

  hikvisionUrl = "http://" + String(HIKVISION_IP) + "/ISAPI/AccessControl/AcsEvent?format=json";
  hikvisionTimeUrl = "http://" + String(HIKVISION_IP) + "/ISAPI/System/time";

  WiFi.persistent(false);  // do not write WiFi credentials to flash on every connect
  initWatchdog();

  connectWiFi();

  Serial.println();
  Serial.println("========================================");
  Serial.println(" GreenOrRedTBH ESP32 Hikvision Monitor");
  Serial.println("========================================");
}

void loop()
{
  feedWatchdog();
  handleSerialCommand();

  // Heap guard: restart before fragmentation makes the board unstable.
  if (millis() - lastHeapCheckMs >= HEAP_CHECK_INTERVAL_MS) {
    lastHeapCheckMs = millis();
    if (ESP.getFreeHeap() < HEAP_MIN_FREE_BYTES) {
      Serial.println("[ERROR] Low heap; restarting board");
      showStatus("Low memory", "Restarting...");
      delay(500);
      ESP.restart();
    }
  }

  if (WiFi.status() != WL_CONNECTED) {
    monitorReady = false;
    clockReady = false;
    lastClockRetryMs = 0;
    if (wifiWasConnected) {
      wifiWasConnected = false;
      lastWiFiRetryMs = millis();
      showStatus("WiFi lost", "Retrying in 5s");
    }
    unsigned long reconnectMs = millis();
    if (reconnectMs - lastWiFiRetryMs >= WIFI_RETRY_INTERVAL_MS) {
      connectWiFi(true);
    }
    return;
  }

  if (!clockReady) {
    unsigned long retryMs = millis();
    if (lastClockRetryMs != 0 && retryMs - lastClockRetryMs < WIFI_RETRY_INTERVAL_MS) {
      return;
    }
    lastClockRetryMs = retryMs;
    if (!syncClock()) {
      return;
    }
    clockReady = true;
    clockSyncDueMs = millis() + CLOCK_RESYNC_INTERVAL_MS;
    // FIX 4: only set the start time the very first time; after an outage
    // keep the old value so pollHikvision() can catch up on missed events.
    if (nextStart == 0) {
      nextStart = time(nullptr);
    }
  }

  // FIX 5: periodic clock re-sync so drift never builds up over days.
  if ((long)(millis() - clockSyncDueMs) >= 0) {
    if (syncFromHikvisionTime()) {
      Serial.println("Clock re-synced from Hikvision");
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
        Serial.println("READY - scan now.");
      }
    } else {
      handlePollFailure();
    }
  }
}
