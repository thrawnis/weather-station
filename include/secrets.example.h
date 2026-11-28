// Copy this file to secrets.h and fill it in. secrets.h is never committed to git.
#pragma once

// Primary Wi-Fi: tried first.
#define WIFI_PRIMARY_SSID       "your-main-network"
#define WIFI_PRIMARY_PASSWORD   "password"

// Secondary Wi-Fi: tried if the primary isn't reachable. Leave the SSID empty ("") to disable.
#define WIFI_SECONDARY_SSID     "your-backup-network"
#define WIFI_SECONDARY_PASSWORD "password"

// WeatherFlow Tempest (tempestwx.com > Settings > Data Authorizations).
#define TEMPEST_STATION_ID      12345
#define TEMPEST_TOKEN           "your-api-token"

// How often the screen updates, in minutes (the board deep-sleeps in between).
// Shorter = fresher data but less battery life. If an update fails, it retries after RETRY_MINUTES.
#define REFRESH_MINUTES         15
#define RETRY_MINUTES           5

// Optional: remote layout (docs/LAYOUT.md). When DISPLAY_URL is set, the panel draws the JSON layout
// served there (e.g. Home Assistant) instead of the built-in Tempest screen; the TEMPEST_* settings
// are then not needed. Leave it commented out to keep the built-in screen.
// Home Assistant script (examples/home-assistant/eink_display_script.yaml):
// #define DISPLAY_URL   "http://homeassistant.local:8123/api/services/script/e_ink_display_layout?return_response"
// or a template sensor (examples/home-assistant/eink_display.yaml):
// #define DISPLAY_URL   "http://homeassistant.local:8123/api/states/sensor.e_ink_display"
// #define DISPLAY_TOKEN "long-lived-access-token-of-a-non-admin-user"
