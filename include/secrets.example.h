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
