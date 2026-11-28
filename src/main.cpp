// Weather Station: Seeed Studio XIAO 7.5" ePaper Panel (XIAO ESP32-C3, 800x480 UC8179) showing
// current conditions and the hourly forecast from a WeatherFlow Tempest station.
//
// Each wake: join Wi-Fi (primary, then secondary), fetch better_forecast, redraw, deep-sleep.
// Settings live in include/secrets.h (copy include/secrets.example.h).

#include <Arduino.h>
#include <ArduinoJson.h>
#include <GxEPD2_BW.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_sleep.h>
#include <time.h>

// Noto Sans, rendered at exact sizes by tools/makefont.py (no scaling, so edges stay clean).
#include "fonts/NotoSansBold150Digits.h"
#include "fonts/NotoSansBold24.h"
#include "fonts/NotoSansBold34.h"
#include "fonts/NotoSansBold46.h"
#include "fonts/NotoSansMedium18.h"
#include "fonts/NotoSansMedium24.h"

#include "secrets.h"

#ifndef REFRESH_MINUTES
#define REFRESH_MINUTES 15
#endif
#ifndef RETRY_MINUTES
#define RETRY_MINUTES 5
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
  float rain2h = 0, rain24h = 0;  // inches, summed from the sensor's minute history
  int humidity = 0, high = 0, low = 0;
  bool haveHighLow = false, haveRainHistory = false;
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
      return true;
    }
  }
  lastError = "Couldn't join Wi-Fi";
  return false;
}

// ------------------------------------------------------------------ fetch

static bool fetchWeather(Weather &w) {
  char url[320];
  snprintf(url, sizeof url,
           "https://swd.weatherflow.com/swd/rest/better_forecast?station_id=%d&units_temp=f&units_wind=mph"
           "&units_pressure=inhg&units_precip=in&units_distance=mi&token=%s",
           (int)TEMPEST_STATION_ID, TEMPEST_TOKEN);

  WiFiClientSecure client;
  client.setInsecure();  // read-only weather data; no CA bundle on this board
  HTTPClient http;
  http.useHTTP10(true);  // no chunked encoding, so ArduinoJson can parse the stream directly
  http.setTimeout(20000);
  if (!http.begin(client, url)) {
    lastError = "HTTP setup failed";
    return false;
  }
  int code = http.GET();
  if (code != 200) {
    lastError = "Tempest server error " + String(code);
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

  // The body is ~90 KB over TLS. Read it through a patient reader that waits for data (up to
  // 20 s of silence) and counts bytes, so a short read can be diagnosed from the serial log.
  struct Reader {
    WiFiClientSecure &c;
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
  } body{client};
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

// Rain over the past 2 h and 24 h, from the Tempest sensor's 1-minute observations. The 24 h
// response is ~125 KB, so it is parsed as it streams in, keeping only running totals.
// Each row of "obs" is [time, ..., rain_mm_in_this_minute (index 12), ...].
static bool fetchRainHistory(Weather &w) {
  long now = w.time;
  char url[256];
  snprintf(url, sizeof url,
           "https://swd.weatherflow.com/swd/rest/observations/device/%d?time_start=%ld&time_end=%ld&token=%s",
           (int)TEMPEST_DEVICE_ID, now - 86400L, now, TEMPEST_TOKEN);
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.useHTTP10(true);
  http.setTimeout(20000);
  if (!http.begin(client, url)) return false;
  int code = http.GET();
  if (code != 200) {
    Serial.printf("rain history: http %d\n", code);
    http.end();
    return false;
  }

  Stream &s = http.getStream();
  s.setTimeout(20000);
  uint32_t deadline = millis() + 45000;
  auto next = [&]() -> int {
    while (!s.available()) {
      if (!client.connected() || millis() > deadline) return -1;
      delay(1);
    }
    return s.read();
  };

  // Skip to the value of the "obs" key.
  static const char key[] = "\"obs\"";
  int matched = 0, c;
  while (key[matched] && (c = next()) >= 0) matched = c == key[matched] ? matched + 1 : (c == '"' ? 1 : 0);
  if (key[matched]) {
    http.end();
    return false;
  }

  float mm2h = 0, mm24h = 0;
  int depth = 0, field = 0, rows = 0;
  long rowTime = 0;
  float rowRain = 0;
  char buf[24];
  int len = 0;
  auto commit = [&]() {
    buf[len] = 0;
    if (field == 0) rowTime = atol(buf);
    if (field == 12) rowRain = atof(buf);  // "null" reads as 0
    len = 0;
  };
  while ((c = next()) >= 0) {
    if (c == '[') {
      if (++depth == 2) field = 0, len = 0, rowTime = 0, rowRain = 0;
    } else if (c == ',' && depth == 2) {
      commit();
      field++;
    } else if (c == ']') {
      if (depth == 2) {
        commit();
        rows++;
        if (rowTime > now - 86400L) mm24h += rowRain;
        if (rowTime > now - 7200L) mm2h += rowRain;
      }
      if (--depth <= 0) break;
    } else if (depth == 2 && len < (int)sizeof buf - 1 && c > ' ') {
      buf[len++] = (char)c;
    }
  }
  http.end();
  if (depth > 0 || rows == 0) {
    Serial.printf("rain history: incomplete (%d rows)\n", rows);
    return false;
  }
  w.rain2h = mm2h / 25.4f;
  w.rain24h = mm24h / 25.4f;
  w.haveRainHistory = true;
  Serial.printf("rain history: %d rows, 2 h %.2f in, 24 h %.2f in\n", rows, w.rain2h, w.rain24h);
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
        {"Rain, past 2 hr", w.haveRainHistory ? String(w.rain2h, 2) + " in" : String("--")},
        {"Rain, past 24 hr", w.haveRainHistory ? String(w.rain24h, 2) + " in" : String("--")},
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

// ------------------------------------------------------------------ main

static void sleepFor(uint32_t minutes) {
  Serial.printf("sleep %lu min\n", (unsigned long)minutes);
  Serial.flush();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  esp_sleep_enable_timer_wakeup((uint64_t)minutes * 60ULL * 1000000ULL);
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

  Weather w;
  bool ok = connectWifi() && fetchWeather(w);
  if (ok) {
    if (!fetchRainHistory(w)) Serial.println("rain history unavailable; showing --");
    failures = 0;
    drawWeather(w);
    Serial.println("drawn");
  } else {
    failures++;
    Serial.printf("update failed (%lu in a row): %s\n", (unsigned long)failures, lastError.c_str());
    // Keep the last good screen for short outages; show the problem once it persists (or at power-on).
    if (coldBoot || failures == FAILURES_BEFORE_ERROR_SCREEN) drawError(lastError);
  }
  display.hibernate();

  if (coldBoot) {
    Serial.println("cold boot: staying awake 30 s for reflashing");
    while (millis() - bootMs < REFLASH_WINDOW_MS) delay(100);
  }
  sleepFor(ok ? REFRESH_MINUTES : RETRY_MINUTES);
}

void loop() {}
