// Weather Station: Seeed Studio XIAO 7.5" ePaper Panel (XIAO ESP32-C3, 800x480 UC8179).
//
// Two modes, chosen in secrets.h:
// - DISPLAY_URL set: fetch a JSON layout (e.g. from Home Assistant) and draw it (docs/LAYOUT.md).
// - otherwise: the built-in WeatherFlow Tempest screen (current conditions + hourly forecast).
// Each wake: join Wi-Fi (primary, then secondary), fetch, redraw if needed, deep-sleep.
// Settings live in include/secrets.h (copy include/secrets.example.h).

#include <Arduino.h>
#include <ArduinoJson.h>
#include <GxEPD2_BW.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiUdp.h>
#include <esp_sleep.h>
#include <esp_sntp.h>
#include <lwip/dns.h>
#include <sys/time.h>
#include <time.h>

// Noto Sans, rendered at exact sizes by tools/makefont.py (no scaling, so edges stay clean).
#include "fonts/NotoSansBold150Digits.h"
#include "fonts/NotoSansBold24.h"
#include "fonts/NotoSansBold34.h"
#include "fonts/NotoSansBold46.h"
#include "fonts/NotoSansMedium18.h"
#include "fonts/NotoSansMedium24.h"

#include "secrets.h"
#include "common_ca.h"
#include "weatherflow_ca.h"

#ifndef REFRESH_MINUTES
#define REFRESH_MINUTES 15
#endif
#ifndef RETRY_MINUTES
#define RETRY_MINUTES 5
#endif
#ifndef DISPLAY_URL  // unset = built-in Tempest screen
#define DISPLAY_URL ""
#endif
#ifndef DISPLAY_TOKEN
#define DISPLAY_TOKEN ""
#endif
#ifndef TEMPEST_STATION_ID  // not needed in remote layout mode
#define TEMPEST_STATION_ID 0
#define TEMPEST_TOKEN ""
#endif
#ifndef REFRESH_OFFSET_SECONDS  // -1 = plain interval; >= 0 = wake this many seconds after each period mark
#define REFRESH_OFFSET_SECONDS -1
#endif
#ifndef DNS_SERVERS  // e.g. "10.0.0.2,10.0.0.3"; empty = the network's DNS only
#define DNS_SERVERS ""
#endif
#ifndef WIFI_SECONDARY_SSID
#define WIFI_SECONDARY_SSID ""
#define WIFI_SECONDARY_PASSWORD ""
#endif
static_assert(REFRESH_MINUTES >= 1 && REFRESH_MINUTES <= 1440, "REFRESH_MINUTES must be 1..1440");
static_assert(RETRY_MINUTES >= 1 && RETRY_MINUTES <= 1440, "RETRY_MINUTES must be 1..1440");

// ------------------------------------------------------------------ hardware
// Seeed XIAO ePaper driver board wiring (from Seeed's ESPHome config for this panel).
static const int PIN_SCK = 8, PIN_MOSI = 10, PIN_CS = 3, PIN_DC = 5, PIN_RST = 2, PIN_BUSY = 4;

GxEPD2_BW<GxEPD2_750_T7, GxEPD2_750_T7::HEIGHT> display(GxEPD2_750_T7(PIN_CS, PIN_DC, PIN_RST, PIN_BUSY));

static const uint32_t WIFI_TIMEOUT_MS = 15000;
static const uint32_t REFLASH_WINDOW_MS = 30000;  // after power-on/reset, stay awake so USB is reachable
static const int FAILURES_BEFORE_ERROR_SCREEN = 3;

// Kept across deep sleep (lost on power-off / reset).
RTC_DATA_ATTR uint32_t failures = 0;    // consecutive failed updates
RTC_DATA_ATTR int8_t lastGoodNetwork = 0;  // 0 = primary, 1 = secondary: tried first next time
RTC_DATA_ATTR uint32_t screenCrc = 0;      // fingerprint of the data on screen; 0 = redraw next time

// ------------------------------------------------------------------ data

struct Hour {
  long time;
  int temp;
  int precipChance;
};

struct Weather {
  long time = 0;
  int tzOffsetMin = 0;
  String conditions, windDir;
  float temp = 0, feels = 0, wind = 0, gust = 0, uv = 0;
  float rain1h = 0, rainToday = 0;  // inches, from the station's latest observation
  int humidity = 0, high = 0, low = 0;
  bool haveHighLow = false, haveRain = false;
  Hour hours[6];
  int nHours = 0;
};

static String lastError;

// ------------------------------------------------------------------ Wi-Fi

static bool joinNetwork(const char *label, const char *ssid, const char *password) {
  if (!ssid || !*ssid) return false;
  Serial.printf("wifi: trying %s network\n", label);
  WiFi.begin(ssid, password);
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_TIMEOUT_MS) delay(100);
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("wifi: connected in %lu ms\n", (unsigned long)(millis() - start));
    return true;
  }
  WiFi.disconnect(true);
  delay(100);
  return false;
}

// The clock is set over NTP on every wake, right after Wi-Fi joins: certificate checks need the real
// date, and aligned refreshes need the exact second. One direct query (~0.1-0.3 s) instead of lwIP's
// SNTP client, which waits a random 0-5 s before its first request. lwIP SNTP still runs as a backup.
static const time_t CLOCK_VALID = 1735689600;  // 2025-01-01: anything earlier means "never set"
static bool clockSynced = false;               // set over NTP during this wake

static int64_t epochMs();

static bool ntpQuery(const char *server) {
  IPAddress ip;
  if (!WiFi.hostByName(server, ip) || ip == IPAddress(0, 0, 0, 0)) return false;
  WiFiUDP udp;
  if (!udp.begin(4123)) return false;
  uint8_t pkt[48] = {0x23};  // LI 0, version 4, mode 3 (client)
  uint32_t sent = millis();
  udp.beginPacket(ip, 123);
  udp.write(pkt, sizeof pkt);
  udp.endPacket();
  while (millis() - sent < 1500) {
    if (udp.parsePacket() >= 48 && udp.read(pkt, sizeof pkt) == 48) {
      uint32_t rtt = millis() - sent;
      uint32_t secs = (uint32_t)pkt[40] << 24 | pkt[41] << 16 | pkt[42] << 8 | pkt[43];
      uint32_t frac = (uint32_t)pkt[44] << 24 | pkt[45] << 16 | pkt[46] << 8 | pkt[47];
      udp.stop();
      if (!secs) return false;
      int64_t s = secs;
      if (s < 2208988800LL) s += 4294967296LL;  // NTP era 1 (after 2036)
      int64_t ms = (s - 2208988800LL) * 1000 + (int64_t)(((uint64_t)frac * 1000) >> 32) + rtt / 2;
      int64_t before = epochMs();
      struct timeval tv = {(time_t)(ms / 1000), (suseconds_t)((ms % 1000) * 1000)};
      settimeofday(&tv, nullptr);
      Serial.printf("clock: ntp ok, rtt %lu ms, corrected %+.2f s\n", (unsigned long)rtt, (ms - before) / 1000.0);
      return true;
    }
    delay(5);
  }
  udp.stop();
  return false;
}

static bool ntpSync() {
  if (clockSynced) return true;
  for (const char *server : {"time.google.com", "time.cloudflare.com", "pool.ntp.org"})
    if (ntpQuery(server)) return clockSynced = true;
  Serial.println("clock: ntp query failed");
  return false;
}

static void startSntp() {  // background backup; harmless when ntpSync worked
  static bool started = false;
  if (!started) configTime(0, 0, "time.google.com", "pool.ntp.org", "time.cloudflare.com");
  started = true;
  ntpSync();
}

// True once the clock is known to be correct for this wake (tries NTP again if needed).
static bool waitForSntp(uint32_t maxMs) {
  uint32_t start = millis();
  while (!clockSynced && millis() - start < maxMs) {
    if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) return clockSynced = true;
    if (ntpSync()) return true;
    delay(200);
  }
  return clockSynced;
}

static bool syncClock() {
  startSntp();
  const time_t valid = CLOCK_VALID;
  uint32_t start = millis();
  while (time(nullptr) < valid && millis() - start < 10000) delay(100);
  if (time(nullptr) < valid) {
    lastError = "Couldn't get the time";
    return false;
  }
  Serial.printf("clock: ok%s\n", millis() - start > 50 ? " (synced)" : "");
  return true;
}

// Optional DNS_SERVERS ("a.b.c.d,e.f.g.h"): asked before the network's own DNS (kept as a fallback).
// For split DNS, where a local name only resolves to the LAN address on the home DNS servers.
static void applyDnsServers() {
  String list = DNS_SERVERS;
  if (!list.length()) return;
  IPAddress dhcp = WiFi.dnsIP(0);
  int slot = 0;
  while (list.length() && slot < DNS_MAX_SERVERS - 1) {
    int comma = list.indexOf(',');
    String one = comma < 0 ? list : list.substring(0, comma);
    list = comma < 0 ? "" : list.substring(comma + 1);
    one.trim();
    IPAddress ip;
    if (!ip.fromString(one)) continue;
    ip_addr_t d;
    IP_ADDR4(&d, ip[0], ip[1], ip[2], ip[3]);
    dns_setserver(slot++, &d);
  }
  if (dhcp != IPAddress(0, 0, 0, 0)) {  // the network's DNS last, in case the configured ones are unreachable
    ip_addr_t d;
    IP_ADDR4(&d, dhcp[0], dhcp[1], dhcp[2], dhcp[3]);
    dns_setserver(slot, &d);
  }
  Serial.printf("dns: %d configured server(s) first, network DNS as fallback\n", slot);
}

static bool connectWifi() {
  const char *ssid[2] = {WIFI_PRIMARY_SSID, WIFI_SECONDARY_SSID};
  const char *pass[2] = {WIFI_PRIMARY_PASSWORD, WIFI_SECONDARY_PASSWORD};
  WiFi.persistent(false);  // credentials come from secrets.h; don't rewrite them to flash every wake
  WiFi.mode(WIFI_STA);
  int first = (lastGoodNetwork == 1 && *ssid[1]) ? 1 : 0;
  for (int k = 0; k < 2; k++) {
    int i = (first + k) % 2;
    if (joinNetwork(i ? "secondary" : "primary", ssid[i], pass[i])) {
      lastGoodNetwork = i;
      applyDnsServers();
      startSntp();
      return true;
    }
  }
  lastError = "Couldn't join Wi-Fi";
  return false;
}

// ------------------------------------------------------------------ fetch

// Reads an HTTP(S) body for ArduinoJson, waiting for data (up to 20 s of silence) and counting bytes.
// Arduino's own Stream reads give up early on TLS and cut large bodies short ("IncompleteInput").
struct PatientReader {
  WiFiClient &c;  // WiFiClientSecure is a WiFiClient, so this serves http and https
  size_t bytes = 0;
  int last = 0;
  const char *why = "end of JSON";
  int read() {
    uint32_t start = millis();
    while (!c.available()) {
      if (!c.connected()) return why = "server closed", -1;
      if (millis() - start > 20000) return why = "20 s without data", -1;
      delay(2);
    }
    int ch = c.read();
    if (ch < 0) return why = "read error", -1;
    bytes++;
    return last = ch;
  }
  size_t readBytes(char *buf, size_t n) {
    size_t i = 0;
    for (int ch; i < n && (ch = read()) >= 0;) buf[i++] = (char)ch;
    return i;
  }
};

static bool fetchWeather(Weather &w) {
  char url[320];
  snprintf(url, sizeof url,
           "https://swd.weatherflow.com/swd/rest/better_forecast?station_id=%d&units_temp=f&units_wind=mph"
           "&units_pressure=inhg&units_precip=in&units_distance=mi&token=%s",
           (int)TEMPEST_STATION_ID, TEMPEST_TOKEN);

  WiFiClientSecure client;
  client.setCACert(WEATHERFLOW_CA);  // verify the server: the token must only go to WeatherFlow
  HTTPClient http;
  http.useHTTP10(true);  // no chunked encoding, so ArduinoJson can parse the stream directly
  http.setTimeout(20000);
  if (!http.begin(client, url)) {
    lastError = "HTTP setup failed";
    return false;
  }
  int code = http.GET();
  if (code != 200) {
    if (code < 0) {  // connection or TLS failure, e.g. the certificate didn't verify
      char tls[96] = "";
      client.lastError(tls, sizeof tls);
      Serial.printf("http: %s; tls: %s\n", HTTPClient::errorToString(code).c_str(), tls);
      lastError = "Secure connection to Tempest failed";
    } else {
      lastError = "Tempest server error " + String(code);
    }
    http.end();
    return false;
  }

  // The full response is large; keep only the fields we draw.
  JsonDocument filter;
  filter["timezone_offset_minutes"] = true;
  JsonObject cc = filter["current_conditions"].to<JsonObject>();
  for (const char *k : {"time", "conditions", "air_temperature", "feels_like", "relative_humidity", "uv",
                        "wind_avg", "wind_gust", "wind_direction_cardinal"})
    cc[k] = true;
  JsonObject hf = filter["forecast"]["hourly"][0].to<JsonObject>();
  hf["time"] = true;
  hf["air_temperature"] = true;
  hf["precip_probability"] = true;
  JsonObject df = filter["forecast"]["daily"][0].to<JsonObject>();
  df["air_temp_high"] = true;
  df["air_temp_low"] = true;

  PatientReader body{client};
  Serial.printf("http: 200, size header %d, free heap %u\n", http.getSize(), (unsigned)ESP.getFreeHeap());
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, body, DeserializationOption::Filter(filter));
  Serial.printf("json: %s after %u bytes (%s), last char '%c', free heap %u\n", err.c_str(), (unsigned)body.bytes,
                body.why, body.last >= ' ' ? body.last : '?', (unsigned)ESP.getFreeHeap());
  http.end();
  if (err) {
    lastError = String("Bad data from Tempest: ") + err.c_str();
    return false;
  }

  JsonObject c = doc["current_conditions"];
  if (c.isNull() || c["air_temperature"].isNull()) {
    lastError = "Tempest data missing fields";
    return false;
  }
  w.time = c["time"] | 0L;
  w.tzOffsetMin = doc["timezone_offset_minutes"] | 0;
  w.conditions = c["conditions"] | "";
  w.temp = c["air_temperature"] | 0.0f;
  w.feels = c["feels_like"] | w.temp;
  w.humidity = c["relative_humidity"] | 0;
  w.uv = c["uv"] | 0.0f;
  w.wind = c["wind_avg"] | 0.0f;
  w.gust = c["wind_gust"] | 0.0f;
  w.windDir = c["wind_direction_cardinal"] | "";

  JsonObject today = doc["forecast"]["daily"][0];
  if (!today.isNull() && !today["air_temp_high"].isNull()) {
    w.high = lroundf(today["air_temp_high"].as<float>());
    w.low = lroundf(today["air_temp_low"] | (float)w.high);
    w.haveHighLow = true;
  }

  // Next 6 hours after "now" (the list can start with the current hour).
  JsonArray hourly = doc["forecast"]["hourly"];
  for (JsonObject h : hourly) {
    if (w.nHours >= 6) break;
    long t = h["time"] | 0L;
    if (t <= w.time) continue;
    w.hours[w.nHours++] = {t, (int)lroundf(h["air_temperature"] | 0.0f), h["precip_probability"] | 0};
  }
  Serial.printf("fetch ok: free heap %u\n", (unsigned)ESP.getFreeHeap());
  return true;
}

// Rain in the past hour and so far today, as reported by the station's latest observation (~2 KB).
// Observation values are always metric (mm), whatever units the station is set to.
static bool fetchRainObs(Weather &w) {
  char url[200];
  snprintf(url, sizeof url, "https://swd.weatherflow.com/swd/rest/observations/station/%d?token=%s",
           (int)TEMPEST_STATION_ID, TEMPEST_TOKEN);
  WiFiClientSecure client;
  client.setCACert(WEATHERFLOW_CA);
  HTTPClient http;
  http.useHTTP10(true);
  http.setTimeout(20000);
  if (!http.begin(client, url)) return false;
  int code = http.GET();
  if (code != 200) {
    char tls[96] = "";
    if (code < 0) client.lastError(tls, sizeof tls);
    Serial.printf("rain obs: http %d %s\n", code, tls);
    http.end();
    return false;
  }
  JsonDocument filter;
  filter["obs"][0]["precip_accum_last_1hr"] = true;
  filter["obs"][0]["precip_accum_local_day"] = true;
  PatientReader body{client};
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, body, DeserializationOption::Filter(filter));
  http.end();
  JsonObject o = doc["obs"][0];
  if (err || o.isNull() || o["precip_accum_local_day"].isNull()) {
    Serial.printf("rain obs: %s\n", err ? err.c_str() : "fields missing");
    return false;
  }
  w.rain1h = (o["precip_accum_last_1hr"] | 0.0f) / 25.4f;
  w.rainToday = (o["precip_accum_local_day"] | 0.0f) / 25.4f;
  w.haveRain = true;
  Serial.printf("rain obs: 1 h %.2f in, today %.2f in\n", w.rain1h, w.rainToday);
  return true;
}

// ------------------------------------------------------------------ drawing

static String clockText(long epoch, int tzOffsetMin, bool minutes = true) {
  time_t t = epoch + tzOffsetMin * 60L;
  struct tm tm;
  gmtime_r(&t, &tm);
  int h12 = tm.tm_hour % 12 == 0 ? 12 : tm.tm_hour % 12;
  char buf[16];
  if (minutes)
    snprintf(buf, sizeof buf, "%d:%02d %s", h12, tm.tm_min, tm.tm_hour < 12 ? "AM" : "PM");
  else
    snprintf(buf, sizeof buf, "%d %s", h12, tm.tm_hour < 12 ? "AM" : "PM");
  return buf;
}

static String dateText(long epoch, int tzOffsetMin) {
  static const char *days[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
  static const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  time_t t = epoch + tzOffsetMin * 60L;
  struct tm tm;
  gmtime_r(&t, &tm);
  char buf[32];
  snprintf(buf, sizeof buf, "%s, %s %d", days[tm.tm_wday], months[tm.tm_mon], tm.tm_mday);
  return buf;
}

enum Align { LEFT, CENTER, RIGHT };

static const char DEG = '\xB0';  // degree sign: a real glyph in the generated fonts

// Width of s in pixels (sum of advance widths).
static int textWidth(const String &s, const GFXfont *font) {
  int width = 0;
  for (unsigned i = 0; i < s.length(); i++) {
    uint8_t c = (uint8_t)s[i];
    if (c >= font->first && c <= font->last) width += pgm_read_byte(&font->glyph[c - font->first].xAdvance);
  }
  return width;
}

// Draw text with its baseline at y, aligned on x (by advance width, so trailing ° doesn't shift it).
static void text(const String &s, int x, int y, const GFXfont *font, Align align = LEFT) {
  display.setFont(font);
  display.setTextSize(1);
  int width = textWidth(s, font);
  int cx = align == LEFT ? x : align == CENTER ? x - width / 2 : x - width;
  display.setCursor(cx, y);
  display.print(s);
}

static void drawWeather(const Weather &w) {
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);

    // Header: date and conditions.
    text(dateText(w.time, w.tzOffsetMin), 24, 44, &NotoSansBold34);
    text(w.conditions, 776, 44, &NotoSansMedium24, RIGHT);
    display.fillRect(24, 62, 752, 3, GxEPD_BLACK);

    // Left: current temperature.
    text(String(lroundf(w.temp)) + String(DEG), 200, 205, &NotoSansBold150Digits, CENTER);
    text("Feels like " + String(lroundf(w.feels)) + String(DEG), 200, 250, &NotoSansMedium24, CENTER);
    if (w.haveHighLow)
      text("High " + String(w.high) + String(DEG) + "   Low " + String(w.low) + String(DEG), 200, 285, &NotoSansMedium24, CENTER);

    // Right: 2 x 3 grid of readings.
    display.fillRect(398, 84, 2, 220, GxEPD_BLACK);
    struct Tile {
      const char *label;
      String value;
    } tiles[6] = {
        {"Wind", String(lroundf(w.wind)) + " mph " + w.windDir},
        {"Gusts", String(lroundf(w.gust)) + " mph"},
        {"Humidity", String(w.humidity) + "%"},
        {"UV index", String(lroundf(w.uv))},
        {"Rain, past hr", w.haveRain ? String(w.rain1h, 2) + " in" : String("--")},
        {"Rain today", w.haveRain ? String(w.rainToday, 2) + " in" : String("--")},
    };
    for (int i = 0; i < 6; i++) {
      int x = 424 + (i % 2) * 188, y = 84 + (i / 2) * 74;
      text(tiles[i].label, x, y + 20, &NotoSansMedium18);
      // Values that won't fit the 188 px column (e.g. "12 mph NNW") drop to the smaller bold font.
      const int maxW = 176;
      const GFXfont *f = textWidth(tiles[i].value, &NotoSansBold34) <= maxW ? &NotoSansBold34 : &NotoSansBold24;
      text(tiles[i].value, x, y + 54, f);
    }

    // Bottom: hourly forecast.
    display.fillRect(24, 318, 752, 2, GxEPD_BLACK);
    int colW = w.nHours ? 752 / w.nHours : 752;
    for (int i = 0; i < w.nHours; i++) {
      int cx = 24 + colW * i + colW / 2;
      text(clockText(w.hours[i].time, w.tzOffsetMin, false), cx, 350, &NotoSansMedium24, CENTER);
      text(String(w.hours[i].temp) + String(DEG), cx, 398, &NotoSansBold46, CENTER);
      text(String(w.hours[i].precipChance) + "% rain", cx, 428, &NotoSansMedium18, CENTER);
      if (i) display.drawFastVLine(24 + colW * i, 332, 104, GxEPD_BLACK);
    }

    // Footer.
    display.fillRect(24, 446, 752, 1, GxEPD_BLACK);
    String footer = "Source: Tempest  |  Updated " + clockText(w.time, w.tzOffsetMin);
    if (lastGoodNetwork == 1) footer += "  |  backup Wi-Fi";
    text(footer, 400, 470, &NotoSansMedium18, CENTER);
  } while (display.nextPage());
}

static void drawError(const String &message) {
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    text("Weather Station", 400, 170, &NotoSansBold46, CENTER);
    text(message, 400, 240, &NotoSansBold24, CENTER);
    text("Retrying every " + String(RETRY_MINUTES) + " min", 400, 290, &NotoSansMedium24, CENTER);
  } while (display.nextPage());
}

// ------------------------------------------------------------------ remote layout (docs/LAYOUT.md)
//
// With DISPLAY_URL set, each wake fetches a JSON layout (a plain file, or a Home Assistant
// /api/states/<entity> object with the layout in its attributes) and draws its elements.

RTC_DATA_ATTR uint16_t remoteRefreshMinutes = 0;   // "refresh_minutes" from the layout; 0 = default
RTC_DATA_ATTR int32_t remoteOffsetSeconds = -2;    // "refresh_offset_seconds"; -2 = not in layout, -1 = off

struct FontEntry {
  const char *name;
  const GFXfont *font;
  const char *smaller;  // next font down when "fit" needs it
};
static const FontEntry FONTS[] = {
    {"digits150", &NotoSansBold150Digits, "bold46"},  // digits, minus and degree sign only
    {"bold46", &NotoSansBold46, "bold34"},
    {"bold34", &NotoSansBold34, "bold24"},
    {"bold24", &NotoSansBold24, "medium18"},
    {"medium24", &NotoSansMedium24, "medium18"},
    {"medium18", &NotoSansMedium18, nullptr},
};

static const FontEntry *findFont(const char *name) {
  for (const FontEntry &f : FONTS)
    if (!strcmp(f.name, name)) return &f;
  return &FONTS[4];  // medium24
}

// JSON text is UTF-8; the fonts are single-byte (ASCII + degree sign). Map Latin-1 characters
// (e.g. "°" = C2 B0) to their byte; anything else becomes '?'.
static String fontText(const char *s) {
  String out;
  for (const uint8_t *p = (const uint8_t *)s; *p; p++) {
    if (*p < 0x80) out += (char)*p;
    else if ((*p == 0xC2 || *p == 0xC3) && (p[1] & 0xC0) == 0x80) {
      out += (char)(((*p & 0x03) << 6) | (p[1] & 0x3F));
      p++;
    } else {
      out += '?';
      while ((p[1] & 0xC0) == 0x80) p++;  // skip the rest of this UTF-8 sequence
    }
  }
  return out;
}

static uint16_t colorOf(JsonVariantConst v, uint16_t fallback) {
  const char *s = v | "";
  if (!strcmp(s, "white")) return GxEPD_WHITE;
  if (!strcmp(s, "black")) return GxEPD_BLACK;
  return fallback;
}

static void drawElement(JsonObjectConst e) {
  const char *type = e["type"] | "";
  int x = e["x"] | 0, y = e["y"] | 0, w = e["w"] | 0, h = e["h"] | 0;
  int width = max(1, e["width"] | 1);  // stroke width for outlines and lines
  uint16_t color = colorOf(e["color"], GxEPD_BLACK);

  if (!strcmp(type, "text")) {
    const FontEntry *f = findFont(e["font"] | "medium24");
    String s = fontText(e["text"] | "");
    int fit = e["fit"] | 0;
    while (fit > 0 && f->smaller && textWidth(s, f->font) > fit) f = findFont(f->smaller);
    const char *al = e["align"] | "left";
    display.setTextColor(color);
    text(s, x, y, f->font, !strcmp(al, "center") ? CENTER : !strcmp(al, "right") ? RIGHT : LEFT);
  } else if (!strcmp(type, "rect")) {
    int r = e["radius"] | 0;
    if (e["fill"] | false) {
      if (r) display.fillRoundRect(x, y, w, h, r, color);
      else display.fillRect(x, y, w, h, color);
    } else {
      for (int i = 0; i < width && w - 2 * i > 0 && h - 2 * i > 0; i++) {
        if (r) display.drawRoundRect(x + i, y + i, w - 2 * i, h - 2 * i, max(0, r - i), color);
        else display.drawRect(x + i, y + i, w - 2 * i, h - 2 * i, color);
      }
    }
  } else if (!strcmp(type, "line")) {
    int x2 = e["x2"] | x, y2 = e["y2"] | y;
    if (y == y2) display.fillRect(min(x, x2), y - width / 2, abs(x2 - x) + 1, width, color);
    else if (x == x2) display.fillRect(x - width / 2, min(y, y2), width, abs(y2 - y) + 1, color);
    else
      for (int i = 0; i < width; i++) {  // diagonal: thicken across the dominant direction
        int o = i - width / 2;
        if (abs(x2 - x) > abs(y2 - y)) display.drawLine(x, y + o, x2, y2 + o, color);
        else display.drawLine(x + o, y, x2 + o, y2, color);
      }
  } else if (!strcmp(type, "circle")) {
    int r = e["r"] | 0;
    if (e["fill"] | false) display.fillCircle(x, y, r, color);
    else
      for (int i = 0; i < width && r - i > 0; i++) display.drawCircle(x, y, r - i, color);
  } else {
    Serial.printf("layout: unknown element type \"%s\" skipped\n", type);
  }
}

static void drawLayout(JsonObjectConst root) {
  uint16_t bg = colorOf(root["background"], GxEPD_WHITE);
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(bg);
    for (JsonObjectConst e : root["elements"].as<JsonArrayConst>()) drawElement(e);
  } while (display.nextPage());
}

// CRC-32 of what gets drawn, so the e-ink only refreshes when something visible changes.
struct CrcWriter {
  uint32_t crc = 0xFFFFFFFF;
  size_t write(uint8_t b) {
    crc ^= b;
    for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320 & -(crc & 1));
    return 1;
  }
  size_t write(const uint8_t *buf, size_t n) {
    for (size_t i = 0; i < n; i++) write(buf[i]);
    return n;
  }
  void add(const String &v) {
    write((const uint8_t *)v.c_str(), v.length() + 1);
  }
};

// Only the background and elements are visible (not refresh_minutes and the like).
static uint32_t layoutCrc(JsonObjectConst root) {
  CrcWriter c;
  serializeJson(root["background"], c);
  serializeJson(root["elements"], c);
  return c.crc;
}

// The built-in screen's values as displayed (rounded), including the "Updated" time.
static uint32_t weatherCrc(const Weather &w) {
  CrcWriter c;
  for (long v : {w.time, (long)w.tzOffsetMin, lroundf(w.temp), lroundf(w.feels), lroundf(w.wind), lroundf(w.gust),
                 lroundf(w.uv), (long)w.humidity, (long)w.haveHighLow, (long)w.high, (long)w.low, (long)w.haveRain,
                 lroundf(w.rain1h * 100), lroundf(w.rainToday * 100), (long)lastGoodNetwork})
    c.add(String(v));
  c.add(w.conditions);
  c.add(w.windDir);
  for (int i = 0; i < w.nHours; i++) {
    c.add(String(w.hours[i].time));
    c.add(String(w.hours[i].temp));
    c.add(String(w.hours[i].precipChance));
  }
  return c.crc;
}

// Fetch DISPLAY_URL into doc; root points at the layout object. Returns false with lastError set.
static bool fetchLayout(JsonDocument &doc, JsonObjectConst &root) {
  bool https = !strncmp(DISPLAY_URL, "https://", 8);
  WiFiClient plain;
  WiFiClientSecure secure;
  if (https) {
    if (!syncClock()) return false;
    secure.setCACert(DISPLAY_CA);
  }
  WiFiClient &client = https ? secure : plain;
  HTTPClient http;
  http.useHTTP10(true);
  http.setTimeout(20000);
  if (!http.begin(client, DISPLAY_URL)) {
    lastError = "Bad DISPLAY_URL";
    return false;
  }
  if (*DISPLAY_TOKEN) http.addHeader("Authorization", String("Bearer ") + DISPLAY_TOKEN);
  // A Home Assistant action URL (/api/services/script/<name>?return_response) runs a script that
  // returns the layout; it needs a POST. Anything else is a plain GET.
  bool action = strstr(DISPLAY_URL, "/api/services/") != nullptr;
  int code;
  if (action) {
    http.addHeader("Content-Type", "application/json");
    code = http.POST("{}");
  } else {
    code = http.GET();
  }
  if (code != 200) {
    if (code < 0) {
      char tls[96] = "";
      if (https) secure.lastError(tls, sizeof tls);
      Serial.printf("layout: %s %s\n", HTTPClient::errorToString(code).c_str(), tls);
      // Find which step failed: name lookup, TCP connection, or TLS. (Host name not logged.)
      String host = String(DISPLAY_URL).substring(String(DISPLAY_URL).indexOf("://") + 3);
      host = host.substring(0, host.indexOf('/') < 0 ? host.length() : host.indexOf('/'));
      uint16_t port = https ? 443 : 80;
      if (host.indexOf(':') >= 0) {
        port = host.substring(host.indexOf(':') + 1).toInt();
        host = host.substring(0, host.indexOf(':'));
      }
      IPAddress ip;
      Serial.printf("diag: panel %s, gateway %s, dns %s\n", WiFi.localIP().toString().c_str(),
                    WiFi.gatewayIP().toString().c_str(), WiFi.dnsIP(0).toString().c_str());
      if (!WiFi.hostByName(host.c_str(), ip) || ip == IPAddress(0, 0, 0, 0)) {
        Serial.println("diag: name lookup failed");
        lastError = "Panel can't look up the server name (DNS)";
      } else {
        WiFiClient probe;
        bool tcp = probe.connect(ip, port, 5000);
        probe.stop();
        Serial.printf("diag: server name -> %s, port %u %s\n", ip.toString().c_str(), port,
                      tcp ? "connects (TLS is the problem)" : "unreachable");
        lastError = tcp ? "Secure connection to the server failed" : "Panel can't reach " + ip.toString() + ":" + port;
      }
    } else if (code == 401) {
      lastError = "Display server: bad token (401)";
    } else if (code == 400 && action) {
      lastError = "Script error (400): add ?return_response?";
    } else {
      lastError = "Display server error " + String(code);
    }
    http.end();
    return false;
  }
  int size = http.getSize();
  if (size > 64000) {
    lastError = "Layout too large (" + String(size / 1024) + " KB)";
    http.end();
    return false;
  }
  PatientReader body{client};
  DeserializationError err = deserializeJson(doc, body);
  http.end();
  Serial.printf("layout: json %s, %u bytes, free heap %u\n", err.c_str(), (unsigned)body.bytes,
                (unsigned)ESP.getFreeHeap());
  if (err) {
    lastError = String("Layout JSON: ") + err.c_str();
    return false;
  }
  // Home Assistant wraps the layout: a script's reply in "service_response", a state in "attributes".
  if (doc["service_response"].is<JsonObjectConst>()) root = doc["service_response"].as<JsonObjectConst>();
  else if (doc["attributes"].is<JsonObjectConst>()) root = doc["attributes"].as<JsonObjectConst>();
  else root = doc.as<JsonObjectConst>();
  if (!root["elements"].is<JsonArrayConst>()) {
    lastError = "Layout has no \"elements\" list";
    return false;
  }
  int refresh = root["refresh_minutes"] | 0;
  remoteRefreshMinutes = (refresh >= 1 && refresh <= 1440) ? refresh : 0;
  remoteOffsetSeconds = root["refresh_offset_seconds"].is<int>() ? constrain(root["refresh_offset_seconds"].as<int>(), -1, 86399) : -2;
  return true;
}

// ------------------------------------------------------------------ main

// Sleep scheduling. With an offset set, wakes are aligned to the wall clock: offset seconds after
// each multiple of the refresh period (e.g. 15 min + 15 s -> :00:15, :15:15, :30:15, :45:15 UTC,
// which is the same as local time for 15-minute periods in whole-quarter-hour time zones).
// The deep-sleep timer runs on an internal RC clock that drifts, so the panel learns the timer's
// speed (actual vs requested sleep, measured with the SNTP-corrected clock), aims a few seconds
// early, and after Wi-Fi + SNTP waits out the remainder: the fetch starts on the planned second.
RTC_DATA_ATTR int64_t sleepStartMs = 0;      // epoch ms when the last sleep began (0 = unknown)
RTC_DATA_ATTR int64_t plannedWakeMs = 0;     // epoch ms of the planned fetch (aligned slot)
RTC_DATA_ATTR int64_t requestedSleepMs = 0;  // what the timer was asked for
RTC_DATA_ATTR int32_t timerPpm = 0;          // learned timer error: + = sleeps longer than asked
RTC_DATA_ATTR bool timerLearned = false;
RTC_DATA_ATTR bool alignedPlan = false;      // plannedWakeMs is an aligned slot worth waiting for
static const int64_t AIM_EARLY_MS = 5000;    // wake this much before the slot, then wait

static int64_t epochMs() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

// After a timer wake: learn the timer's speed, then wait until the planned slot if we're early.
static void onWakeTiming() {
  if (!waitForSntp(6000)) {
    Serial.println("clock: not synced; timing not adjusted");
    return;
  }
  int64_t now = epochMs();
  int64_t wokeAt = now - (int64_t)millis();
  if (sleepStartMs > 0 && requestedSleepMs > 60000) {
    int64_t actual = wokeAt - sleepStartMs;
    int32_t ppm = (int32_t)((actual - requestedSleepMs) * 1000000LL / requestedSleepMs);
    if (abs(ppm) < 100000) {  // ignore nonsense (e.g. a reset mid-sleep)
      timerPpm = timerLearned ? (timerPpm + ppm) / 2 : ppm;
      timerLearned = true;
    }
    Serial.printf("clock: woke %+.1f s from aim, timer %+ld ppm\n",
                  (wokeAt - (plannedWakeMs - (alignedPlan ? AIM_EARLY_MS : 0))) / 1000.0, (long)timerPpm);
  }
  if (alignedPlan && plannedWakeMs > now && plannedWakeMs - now < 120000) {
    Serial.printf("clock: waiting %.1f s for the slot\n", (plannedWakeMs - now) / 1000.0);
    while (epochMs() < plannedWakeMs) delay(20);
  }
}

static void scheduleSleep(bool ok) {
  uint32_t minutes = ok ? (remoteRefreshMinutes ? remoteRefreshMinutes : REFRESH_MINUTES) : RETRY_MINUTES;
  int offset = remoteOffsetSeconds >= -1 ? remoteOffsetSeconds : REFRESH_OFFSET_SECONDS;
  waitForSntp(3000);
  int64_t now = epochMs();
  bool clockValid = now / 1000 > CLOCK_VALID;
  bool aligned = ok && offset >= 0 && clockValid;

  int64_t target = now + (int64_t)minutes * 60000;
  int64_t sleepMs = target - now;
  if (aligned) {
    int64_t period = (int64_t)minutes * 60000, off = ((int64_t)offset * 1000) % period;
    target = ((now - off) / period + 1) * period + off;
    if (target - now < AIM_EARLY_MS + 5000) target += period;  // slot too close: take the next one
    sleepMs = target - now - AIM_EARLY_MS;
  }
  int64_t request = sleepMs * 1000000LL / (1000000LL + timerPpm);  // undo the timer's known error

  time_t t = target / 1000;
  struct tm tm;
  gmtime_r(&t, &tm);
  Serial.printf("sleep %.0f s -> %s :%02d:%02d\n", sleepMs / 1000.0, aligned ? "fetch at slot" : "wake about",
                tm.tm_min, tm.tm_sec);
  sleepStartMs = clockValid ? now : 0;
  plannedWakeMs = target;
  requestedSleepMs = request;
  alignedPlan = aligned;

  Serial.flush();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  esp_sleep_enable_timer_wakeup((uint64_t)request * 1000ULL);
  esp_deep_sleep_start();
}

void setup() {
  Serial.begin(115200);
  bool coldBoot = esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_TIMER;
  uint32_t bootMs = millis();
  if (coldBoot) {
    failures = 0;
    delay(1500);  // let a USB serial monitor attach
  }
  Serial.printf("weather-station boot (%s), failures so far %lu\n", coldBoot ? "cold" : "timer",
                (unsigned long)failures);

  SPI.begin(PIN_SCK, -1, PIN_MOSI, PIN_CS);
  display.init(0, true, 2, false);  // no debug serial; full refresh on first draw
  display.setRotation(0);

  bool ok;
  if (*DISPLAY_URL) {  // remote layout mode (e.g. Home Assistant)
    JsonDocument doc;
    JsonObjectConst root;
    ok = connectWifi() && (coldBoot || (onWakeTiming(), true)) && fetchLayout(doc, root);
    if (ok) {
      failures = 0;
      uint32_t crc = layoutCrc(root);
      if (coldBoot || crc != screenCrc) {
        drawLayout(root);
        screenCrc = crc;
        Serial.println("drawn");
      } else {
        Serial.println("data unchanged; screen not refreshed");
      }
    }
  } else {  // built-in Tempest screen
    Weather w;
    ok = connectWifi() && (coldBoot || (onWakeTiming(), true)) && syncClock() && fetchWeather(w);
    if (ok) {
      if (!fetchRainObs(w)) Serial.println("rain unavailable; showing --");
      failures = 0;
      uint32_t crc = weatherCrc(w);
      if (coldBoot || crc != screenCrc) {
        drawWeather(w);
        screenCrc = crc;
        Serial.println("drawn");
      } else {
        Serial.println("data unchanged; screen not refreshed");
      }
    }
  }
  if (!ok) {
    failures++;
    Serial.printf("update failed (%lu in a row): %s\n", (unsigned long)failures, lastError.c_str());
    // Keep the last good screen for short outages; show the problem once it persists (or at power-on).
    if (coldBoot || failures == FAILURES_BEFORE_ERROR_SCREEN) {
      drawError(lastError);
      screenCrc = 0;  // the data is no longer on screen: redraw on the next success, even if unchanged
    }
  }
  display.hibernate();

  if (coldBoot) {
    Serial.println("cold boot: staying awake 30 s for reflashing");
    while (millis() - bootMs < REFLASH_WINDOW_MS) delay(100);
  }
  scheduleSleep(ok);
}

void loop() {}
