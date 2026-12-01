#pragma once
// Secrets for esp32_sound_wifi_simulator.ino.
// Template: copy this file to secrets.h (same folder) and fill in the real values.

// WiFi router that the board AND the Hikvision camera join (2.4 GHz).
const char* WIFI_SSID = "CHANGE_ME";
const char* WIFI_PASSWORD = "CHANGE_ME";

// Password for firmware upload over WiFi (Arduino IDE network port and /update?key=...).
const char* OTA_PASSWORD = "CHANGE_ME";

// Hikvision device login.
const char* HIKVISION_USERNAME = "CHANGE_ME";
const char* HIKVISION_PASSWORD = "CHANGE_ME";
