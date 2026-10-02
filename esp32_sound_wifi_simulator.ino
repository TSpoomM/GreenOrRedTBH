#include <WiFi.h>

// Wokwi ESP32 default Wi-Fi. Change these if your simulator uses another SSID.
// const char* WIFI_SSID = "CHANGE_ME";
// const char* WIFI_PASSWORD = "CHANGE_ME";

const char* CAMERA_IP = "10.3.8.39";
const char* CAMERA_USERNAME = "CHANGE_ME";
const char* CAMERA_PASSWORD = "CHANGE_ME";

const int BUZZER_PIN = 17;

const int PASS_TONE_HZ = 1200;
const int FAIL_TONE_HZ = 2500;
const int BEEP_DURATION_MS = 500;

void connectWiFi() {
  Serial.print("Connecting to WiFi: ");
  Serial.println(WIFI_SSID);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }

  Serial.println();
  Serial.println("WiFi connected");
  Serial.print("IP address: ");
  Serial.println(WiFi.localIP());
}

void greenSound() {
  noTone(BUZZER_PIN);
  tone(BUZZER_PIN, PASS_TONE_HZ, 150);
  Serial.println("GREEN / PASS SOUND");
}

void redSound() {
  noTone(BUZZER_PIN);
  tone(BUZZER_PIN, FAIL_TONE_HZ, BEEP_DURATION_MS);
  Serial.println("RED / FAIL SOUND");
}

void allOff() {
  noTone(BUZZER_PIN);
  Serial.println("SOUND OFF");
}

void setup() {
  Serial.begin(115200);
  delay(100);

  pinMode(BUZZER_PIN, OUTPUT);
  allOff();

  connectWiFi();

  Serial.println();
  Serial.println("Sound Test");
  Serial.println("G = Green / Pass sound");
  Serial.println("R = Red / Fail sound");
  Serial.println("O = Off");
}

void loop() {
  if (Serial.available()) {
    char command = Serial.read();

    if (command == 'G' || command == 'g') {
      greenSound();
    } else if (command == 'R' || command == 'r') {
      redSound();
    } else if (command == 'O' || command == 'o') {
      allOff();
    }
  }
}
