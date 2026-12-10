// Copy this file to secrets.h (same folder) and fill it in. secrets.h is git-ignored: never commit it.
#pragma once
#define MISO_WIFI_SSID   "your-2.4GHz-wifi"      // the ESP32-S3 has no 5 GHz
#define MISO_WIFI_PASS   "your-wifi-password"
#define MISO_DEVICE_KEY  "long-random-string"     // also used by hub/firebase_device_setup.py for the security rules
#define MISO_FIREBASE_PROJECT "your-firebase-project-id"
// Optional:
#define MISO_GEMINI_KEY  ""                       // Gemini API key: MISO answers by itself (leave empty to disable)
#define MISO_TELEGRAM_TOKEN ""                    // Telegram bot token for alerts (tools/telegram_setup.py fills these)
#define MISO_TELEGRAM_CHAT  ""
#define MISO_WIFI2_SSID  ""                       // optional second network
#define MISO_WIFI2_PASS  ""
