/*
  GreenOrRedTBH - ESP32 all-in-one Hikvision face scan monitor

  This sketch replaces the Python app for normal operation:
  - connects the ESP32 to WiFi
  - polls Hikvision /ISAPI/AccessControl/AcsEvent
  - classifies major=5, minor=75 as PASS and minor=76 as FAIL
  - drives relay outputs directly

  Relay pins came from the original relay test sketch:
  - GPIO 23 = Relay 1 = Green / PASS
  - GPIO 22 = Relay 2 = Red / FAIL

  Arduino libraries:
  - ESP32 board package
  - ArduinoJson
*/

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <MD5Builder.h>
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <sys/time.h>
#include <time.h>

// ------------------------- User config -------------------------

const char* WIFI_SSID = "CHANGE_ME";
const char* WIFI_PASSWORD = "CHANGE_ME";

const char* HIKVISION_IP = "10.3.8.39";
const char* HIKVISION_USERNAME = "CHANGE_ME";
const char* HIKVISION_PASSWORD = "CHANGE_ME";

// Bangkok / Thailand time. Change both values if the device is elsewhere.
const char* NTP_SERVER = "pool.ntp.org";
const char* TZ_INFO = "ICT-7";
const char* ISO_TIME_OFFSET = "+07:00";


// Relay wiring from esp32_sound_wifi_simulator test sketch.
const int RELAY_GREEN_PIN = 23;
const int RELAY_RED_PIN = 22;
const int BUZZER_PIN = 21;

// If your relay board is active-low, swap these two values.
const int RELAY_ON = HIGH;
const int RELAY_OFF = LOW;

const int BUZZER_FREQUENCY_HZ = 3000;
const unsigned long DISPLAY_DURATION_MS = 5000;  // Green, red, ready, and buzzer.

const unsigned long POLL_INTERVAL_MS = 1000;
const uint16_t HTTP_TIMEOUT_MS = 1500;
const unsigned long WIFI_CONNECT_TIMEOUT_MS = 15000;
const unsigned long WIFI_RETRY_INTERVAL_MS = 5000;
const int OVERLAP_SECONDS = 5;
const int MAX_RESULTS = 20;
const size_t SEEN_SERIAL_COUNT = 500;
const uint32_t CPU_FREQ_MHZ = 80;
const bool ENABLE_WIFI_SLEEP = true;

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
bool clockReady = false;
bool monitorReady = false;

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

bool syncFromHikvisionTime();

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
  // digitalWrite(SPEAKER, RELAY_OFF);
}

void lightTask(void*)
{
  LightSignal signal;
  for (;;) {
    xQueueReceive(lightQueue, &signal, portMAX_DELAY);
    allRelayOff();

    if (signal != OFF_SIGNAL) {
      digitalWrite(RELAY_GREEN_PIN,
                   signal == GREEN_SIGNAL || signal == BOTH_SIGNAL || signal == READY_SIGNAL ? RELAY_ON : RELAY_OFF);
      digitalWrite(RELAY_RED_PIN,
                   signal == RED_SIGNAL || signal == BOTH_SIGNAL || signal == READY_SIGNAL ? RELAY_ON : RELAY_OFF);
      if (signal == RED_SIGNAL) {
        tone(BUZZER_PIN, BUZZER_FREQUENCY_HZ);
      }
      vTaskDelay(pdMS_TO_TICKS(DISPLAY_DURATION_MS));
      if (signal == RED_SIGNAL) noTone(BUZZER_PIN);
    }
    allRelayOff();
  }
}

void queueLight(LightSignal signal)
{
  xQueueSend(lightQueue, &signal, portMAX_DELAY);
}

void passRelay()
{
  Serial.println("PASS / GREEN: run light pattern, then OFF");
  queueLight(GREEN_SIGNAL);
}

void failRelay()
{
  Serial.println("FAIL / RED: run light pattern with buzzer, then OFF");
  queueLight(RED_SIGNAL);
}

void printRelayHelp()
{
  Serial.println();
  Serial.println("Manual relay commands:");
  Serial.println("  G or 1 = run green light pattern");
  Serial.println("  R or 3 = run red light pattern with buzzer");
  Serial.println("  O or - = all relays off");
  Serial.println("  +      = run both light patterns");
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
      Serial.println("Both relays: run light pattern, then OFF");
      queueLight(BOTH_SIGNAL);
    }
  }
}

// ------------------------- WiFi and time -------------------------

bool connectWiFi()
{
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(ENABLE_WIFI_SLEEP);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print("Connecting to WiFi");
  unsigned long startMs = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startMs < WIFI_CONNECT_TIMEOUT_MS) {
    delay(250);
    handleSerialCommand();
    Serial.print(".");
  }

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println();
    Serial.println("[WARN] WiFi connect timeout; will retry");
    return false;
  }

  Serial.println();
  Serial.print("WiFi connected: ");
  Serial.println(WiFi.localIP());
  return true;
}

bool syncClock()
{
  configTzTime(TZ_INFO, NTP_SERVER);

  Serial.print("Syncing time");
  struct tm timeInfo;
  for (int i = 0; i < 10; i++) {
    if (getLocalTime(&timeInfo, 1000)) {
      Serial.println();
      Serial.println("Time synced from NTP");
      return true;
    }
    Serial.print(".");
  }

  Serial.println();
  Serial.println("[WARN] NTP failed; trying Hikvision device time");

  if (syncFromHikvisionTime()) {
    Serial.println("Time synced from Hikvision");
    return true;
  }

  Serial.println("[WARN] Time sync failed; will retry before polling");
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
  HTTPClient http;
  const char* authHeaders[] = {"WWW-Authenticate"};

  http.begin(hikvisionUrl);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.collectHeaders(authHeaders, 1);
  http.addHeader("Content-Type", "application/json");
  if (authorization.length() > 0) {
    http.addHeader("Authorization", authorization);
  }

  int statusCode = http.POST((uint8_t*)payload.c_str(), payload.length());
  *wwwAuthenticate = http.header("WWW-Authenticate");

  if (statusCode == HTTP_CODE_OK) {
    doc.clear();
    DeserializationError error = deserializeJson(
      doc,
      http.getStream(),
      DeserializationOption::Filter(acsEventFilter)
    );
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

  http.end();

  return statusCode;
}

bool postAcsEventSearch(int position, const String& startTime, const String& endTime, JsonDocument& doc)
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
    return false;
  }

  return true;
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
  String startTime = isoTime(nextStart - OVERLAP_SECONDS);
  String endTime = isoTime(now);
  int position = 0;
  int totalMatches = 0;
  bool complete = true;

  do {
    acsEventDoc.clear();

    if (!postAcsEventSearch(position, startTime, endTime, acsEventDoc)) {
      complete = false;
      break;
    }

    JsonObject acsEvent = acsEventDoc["AcsEvent"].as<JsonObject>();
    JsonArray infoList = acsEvent["InfoList"].as<JsonArray>();
    totalMatches = acsEvent["totalMatches"] | infoList.size();
    if (acsEvent.isNull() || (infoList.isNull() && totalMatches > 0)) {
      Serial.println("[WARN] Hikvision response is missing event data");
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
  }
  return complete;
}

// ------------------------- Arduino lifecycle -------------------------

void setup()
{
  setCpuFrequencyMhz(CPU_FREQ_MHZ);
  Serial.begin(115200);
  delay(200);
  initJsonFilter();

  pinMode(RELAY_GREEN_PIN, OUTPUT);
  pinMode(RELAY_RED_PIN, OUTPUT);
  allRelayOff();

  lightQueue = xQueueCreate(32, sizeof(LightSignal));
  if (lightQueue == nullptr || xTaskCreate(lightTask, "lights", 3072, nullptr, 1, nullptr) != pdPASS) {
    Serial.println("[ERROR] Could not start relay task");
    while (true) delay(1000);
  }

  if (BUZZER_PIN >= 0) {
    pinMode(BUZZER_PIN, OUTPUT);
  }

  printRelayHelp();

  hikvisionUrl = "http://" + String(HIKVISION_IP) + "/ISAPI/AccessControl/AcsEvent?format=json";
  hikvisionTimeUrl = "http://" + String(HIKVISION_IP) + "/ISAPI/System/time";

  connectWiFi();

  Serial.println();
  Serial.println("========================================");
  Serial.println(" GreenOrRedTBH ESP32 Hikvision Monitor");
  Serial.println("========================================");
}

void loop()
{
  handleSerialCommand();

  if (WiFi.status() != WL_CONNECTED) {
    monitorReady = false;
    unsigned long reconnectMs = millis();
    if (reconnectMs - lastWiFiRetryMs >= WIFI_RETRY_INTERVAL_MS) {
      lastWiFiRetryMs = reconnectMs;
      connectWiFi();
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
    nextStart = time(nullptr);
  }

  unsigned long nowMs = millis();
  if (nowMs - lastPollMs >= POLL_INTERVAL_MS) {
    lastPollMs = nowMs;
    if (pollHikvision() && !monitorReady) {
      monitorReady = true;
      queueLight(READY_SIGNAL);
      Serial.println("READY - scan now.");
    }
  }
}
