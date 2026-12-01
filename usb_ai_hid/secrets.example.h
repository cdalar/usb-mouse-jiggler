// Copy to secrets.h (gitignored), or run scripts/make-secrets.sh to create it.
// The ESP32-S3 only joins 2.4 GHz Wi-Fi.
#pragma once
#define AI_HID_WIFI_SSID     "your-2.4GHz-ssid"
#define AI_HID_WIFI_PASSWORD "your-wifi-password"
// Random secret; every API request must send "Authorization: Bearer <token>".
#define AI_HID_TOKEN         "replace-with-a-long-random-string"
