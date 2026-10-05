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
#include <sys/time.h>
#include <time.h>

// ------------------------- User config -------------------------

const char* WIFI_SSID = "CHANGE_ME";
const char* WIFI_PASSWORD = "CHANGE_ME";

const char* HIKVISION_IP = "eiei";
const char* HIKVISION_USERNAME = "CHANGE_ME";
const char* HIKVISION_PASSWORD = "CHANGE_ME";

// Bangkok / Thailand time. Change both values if the device is elsewhere.
const char* NTP_SERVER = "pool.ntp.org";
const char* TZ_INFO = "ICT-7";
const char* ISO_TIME_OFFSET = "+07:00";

// Optional buzzer. Set to -1 when no buzzer is connected.
const int BUZZER_PIN = -1;

// Relay wiring from esp32_sound_wifi_simulator test sketch.
const int RELAY_GREEN_PIN = 23;
const int RELAY_RED_PIN = 22;

// If your relay board is active-low, swap these two values.
const int RELAY_ON = HIGH;
const int RELAY_OFF = LOW;

const unsigned long POLL_INTERVAL_MS = 1500;
const int OVERLAP_SECONDS = 5;
const int MAX_RESULTS = 50;
const size_t SEEN_SERIAL_COUNT = 500;
const int READY_BLINK_COUNT = 2;
const int READY_BLINK_MS = 250;
const unsigned long RESULT_LIGHT_MS = 3000;

// JSON capacity depends on the number and size of events returned per poll.
const size_t JSON_DOC_CAPACITY = 32768;

// ------------------------- Runtime state -------------------------

String hikvisionUrl;
String hikvisionUri = "/ISAPI/AccessControl/AcsEvent?format=json";
String hikvisionTimeUrl;
String hikvisionTimeUri = "/ISAPI/System/time";
time_t nextStart = 0;
unsigned long lastPollMs = 0;
unsigned long resultLightOffAtMs = 0;

String seenSerials[SEEN_SERIAL_COUNT];
size_t seenSerialIndex = 0;

bool syncFromHikvisionTime();

// ------------------------- Relay output -------------------------

void allRelayOff()
{
  digitalWrite(RELAY_GREEN_PIN, RELAY_OFF);
  digitalWrite(RELAY_RED_PIN, RELAY_OFF);
  resultLightOffAtMs = 0;
}

void passRelay()
{
  Serial.println("PASS / GREEN: Relay 1 ON, Relay 2 OFF");
  digitalWrite(RELAY_GREEN_PIN, RELAY_ON);
  digitalWrite(RELAY_RED_PIN, RELAY_OFF);
  resultLightOffAtMs = millis() + RESULT_LIGHT_MS;
}

void failRelay()
{
  Serial.println("FAIL / RED: Relay 1 OFF, Relay 2 ON");
  digitalWrite(RELAY_GREEN_PIN, RELAY_OFF);
  digitalWrite(RELAY_RED_PIN, RELAY_ON);
  resultLightOffAtMs = millis() + RESULT_LIGHT_MS;

  if (BUZZER_PIN >= 0) {
    tone(BUZZER_PIN, 2500, 500);
  }
}

void updateResultLightTimeout()
{
  if (resultLightOffAtMs == 0) {
    return;
  }

  if ((long)(millis() - resultLightOffAtMs) >= 0) {
    allRelayOff();
  }
}

void readyBlink()
{
  allRelayOff();

  for (int i = 0; i < READY_BLINK_COUNT; i++) {
    digitalWrite(RELAY_GREEN_PIN, RELAY_ON);
    delay(READY_BLINK_MS);
    digitalWrite(RELAY_GREEN_PIN, RELAY_OFF);
    delay(READY_BLINK_MS);
  }

  allRelayOff();
}

void printRelayHelp()
{
  Serial.println();
  Serial.println("Manual relay commands:");
  Serial.println("  G or 1 = PASS / green");
  Serial.println("  R or 3 = FAIL / red");
  Serial.println("  O or - = all relays off");
  Serial.println("  +      = all relays on");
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
      allRelayOff();
    } else if (ch == '+') {
      Serial.println("All relays on");
      digitalWrite(RELAY_GREEN_PIN, RELAY_ON);
      digitalWrite(RELAY_RED_PIN, RELAY_ON);
    }
  }
}

// ------------------------- WiFi and time -------------------------

void connectWiFi()
{
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }

  Serial.println();
  Serial.print("WiFi connected: ");
  Serial.println(WiFi.localIP());
}

void syncClock()
{
  configTzTime(TZ_INFO, NTP_SERVER);

  Serial.print("Syncing time");
  struct tm timeInfo;
  for (int i = 0; i < 10; i++) {
    if (getLocalTime(&timeInfo, 1000)) {
      Serial.println();
      Serial.println("Time synced from NTP");
      return;
    }
    Serial.print(".");
  }

  Serial.println();
  Serial.println("[WARN] NTP failed; trying Hikvision device time");

  if (syncFromHikvisionTime()) {
    Serial.println("Time synced from Hikvision");
    return;
  }

  Serial.println("[WARN] Hikvision time sync failed; continuing without blocking");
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

String makeDigestAuthorization(const String& challenge, const String& method, const String& uri)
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

  String nc = "00000001";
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
  int statusCode = getText(hikvisionTimeUrl, hikvisionTimeUri, &body, &wwwAuthenticate);

  if (statusCode == HTTP_CODE_UNAUTHORIZED) {
    String authorization = makeDigestAuthorization(wwwAuthenticate, "GET", hikvisionTimeUri);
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
  DynamicJsonDocument doc(512);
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

int postJson(const String& payload, String* body, String* wwwAuthenticate, const String& authorization = "")
{
  HTTPClient http;
  const char* authHeaders[] = {"WWW-Authenticate"};

  http.begin(hikvisionUrl);
  http.collectHeaders(authHeaders, 1);
  http.addHeader("Content-Type", "application/json");
  if (authorization.length() > 0) {
    http.addHeader("Authorization", authorization);
  }

  int statusCode = http.POST(payload);
  *body = http.getString();
  *wwwAuthenticate = http.header("WWW-Authenticate");
  http.end();

  return statusCode;
}

bool postAcsEventSearch(int position, const String& startTime, const String& endTime, JsonDocument& doc)
{
  String payload = makePayload(position, startTime, endTime);
  String body;
  String wwwAuthenticate;

  int statusCode = postJson(payload, &body, &wwwAuthenticate);

  if (statusCode == HTTP_CODE_UNAUTHORIZED) {
    String authorization = makeDigestAuthorization(wwwAuthenticate, "POST", hikvisionUri);
    if (authorization.length() == 0) {
      Serial.println("[WARN] Digest auth challenge was missing realm or nonce");
      return false;
    }

    statusCode = postJson(payload, &body, &wwwAuthenticate, authorization);
  }

  if (statusCode != HTTP_CODE_OK) {
    Serial.print("[WARN] Hikvision HTTP status ");
    Serial.println(statusCode);
    if (body.length() > 0) {
      Serial.println(body);
    }
    return false;
  }

  DeserializationError error = deserializeJson(doc, body);
  if (error) {
    Serial.print("[WARN] JSON parse failed: ");
    Serial.println(error.c_str());
    return false;
  }

  return true;
}

bool hasSeenSerial(const String& serial)
{
  if (serial.length() == 0) {
    return false;
  }

  for (size_t i = 0; i < SEEN_SERIAL_COUNT; i++) {
    if (seenSerials[i] == serial) {
      return true;
    }
  }

  return false;
}

void rememberSerial(const String& serial)
{
  if (serial.length() == 0) {
    return;
  }

  seenSerials[seenSerialIndex] = serial;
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

void handleEvent(const char* result, JsonObject event)
{
  const char* employeeId = event["employeeNoString"] | "UNKNOWN";
  const char* name = event["name"] | "UNKNOWN";

  Serial.print(employeeId);
  Serial.print(" | ");
  Serial.print(name);
  Serial.print(" | ");
  Serial.print(result);
  Serial.print(" | ");
  Serial.println(isoTime(time(nullptr)));

  if (strcmp(result, "PASS") == 0) {
    passRelay();
  } else {
    failRelay();
  }
}

void processEvents(JsonArray events)
{
  for (JsonObject event : events) {
    String serial = event["serialNo"] | "";
    if (hasSeenSerial(serial)) {
      continue;
    }
    rememberSerial(serial);

    const char* result = classifyEvent(event);
    if (result == nullptr) {
      continue;
    }

    handleEvent(result, event);
  }
}

void pollHikvision()
{
  time_t now = time(nullptr);
  String startTime = isoTime(nextStart - OVERLAP_SECONDS);
  String endTime = isoTime(now);
  int position = 0;
  int totalMatches = 0;

  do {
    DynamicJsonDocument doc(JSON_DOC_CAPACITY);

    if (!postAcsEventSearch(position, startTime, endTime, doc)) {
      break;
    }

    JsonObject acsEvent = doc["AcsEvent"].as<JsonObject>();
    JsonArray infoList = acsEvent["InfoList"].as<JsonArray>();

    totalMatches = acsEvent["totalMatches"] | infoList.size();
    processEvents(infoList);

    position += infoList.size();
    if (infoList.size() == 0) {
      break;
    }
  } while (position < totalMatches);

  nextStart = now;
}

// ------------------------- Arduino lifecycle -------------------------

void setup()
{
  Serial.begin(9600);
  delay(200);

  pinMode(RELAY_GREEN_PIN, OUTPUT);
  pinMode(RELAY_RED_PIN, OUTPUT);
  allRelayOff();

  if (BUZZER_PIN >= 0) {
    pinMode(BUZZER_PIN, OUTPUT);
  }

  printRelayHelp();
  connectWiFi();

  hikvisionUrl = "http://" + String(HIKVISION_IP) + "/ISAPI/AccessControl/AcsEvent?format=json";
  hikvisionTimeUrl = "http://" + String(HIKVISION_IP) + "/ISAPI/System/time";

  syncClock();
  nextStart = time(nullptr);

  Serial.println();
  Serial.println("========================================");
  Serial.println(" GreenOrRedTBH ESP32 Hikvision Monitor");
  Serial.println("========================================");
  readyBlink();
  Serial.println("READY - scan now.");
}

void loop()
{
  handleSerialCommand();
  updateResultLightTimeout();

  if (WiFi.status() != WL_CONNECTED) {
    connectWiFi();
  }

  unsigned long nowMs = millis();
  if (nowMs - lastPollMs >= POLL_INTERVAL_MS) {
    lastPollMs = nowMs;
    pollHikvision();
  }
}
