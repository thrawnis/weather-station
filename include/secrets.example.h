// Weather Station settings. Copy to include/secrets.h (git-ignored) and fill in.
#pragma once

// =====================================================================================================
// 1. Wi-Fi (always needed)
// =====================================================================================================
// Primary network: tried first. Secondary: tried if the primary isn't reachable ("" = none).
// The panel tries whichever worked last time first.
#define WIFI_PRIMARY_SSID       "your-main-network"
#define WIFI_PRIMARY_PASSWORD   "password"
#define WIFI_SECONDARY_SSID     "your-backup-network"
#define WIFI_SECONDARY_PASSWORD "password"

// Optional: DNS servers to ask first (comma-separated). Use when a name (e.g. your Home Assistant's
// domain) only resolves to its LAN address on your home DNS ("split DNS"). The network's own DNS
// stays as a fallback. Leave empty ("") to use the network's DNS only.
#define DNS_SERVERS             ""

// =====================================================================================================
// 2. Refresh (minutes; the panel deep-sleeps in between)
// =====================================================================================================
// Shorter = fresher data, less battery. A remote layout's "refresh_minutes" overrides REFRESH_MINUTES.
// After a failed update the panel retries after RETRY_MINUTES.
#define REFRESH_MINUTES         15
#define RETRY_MINUTES           5
// Optional: align refreshes to the clock. With REFRESH_OFFSET_SECONDS >= 0 the panel wakes that many
// seconds after every multiple of REFRESH_MINUTES (15 + 15 -> :00:15, :15:15, :30:15, :45:15), e.g.
// just after Home Assistant regenerates the layout. -1 = plain interval. A layout's
// "refresh_offset_seconds" overrides it.
#define REFRESH_OFFSET_SECONDS  -1

// =====================================================================================================
// 3. What to show: use exactly ONE of A, B or C
// =====================================================================================================
// The panel uses A unless DISPLAY_URL is defined. For B or C, uncomment its two lines; the TEMPEST_*
// lines can stay (they are ignored). Layout format: docs/LAYOUT.md.

// ----- A. Built-in Tempest screen: the panel fetches WeatherFlow's API itself --------------------------
// Station ID and token: tempestwx.com > Settings > Data Authorizations (the token is a personal key).
#define TEMPEST_STATION_ID      12345
#define TEMPEST_TOKEN           "your-api-token"

// ----- B. Home Assistant script, with a token (examples/home-assistant/eink_display_script.yaml) ------
// The panel runs the script on each wake and draws the layout it returns: always fresh.
// Token: a long-lived access token of a dedicated NON-admin user (Profile > Security).
// #define DISPLAY_URL   "http://<home-assistant>:8123/api/services/script/weather_station_payload_builder?return_response"
// #define DISPLAY_TOKEN "<long-lived access token>"

// ----- C. Public JSON file, no token (examples/home-assistant/eink_display_file.yaml) -------------------
// Home Assistant writes the layout to /config/www every 5 minutes; anyone who can reach it can read it.
// Best when Home Assistant is only reachable on your LAN.
// #define DISPLAY_URL   "http://<home-assistant>:8123/local/weather-station.json"
// #define DISPLAY_TOKEN ""
