#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <XPT2046_Touchscreen.h>
#include <time.h>

#include "local_config.h"

// ============================================================
// 1. Hardware & Configuration
// ============================================================
#ifndef TFT_BL
#define TFT_BL 21
#endif

const char* WIFI_SSID     = "802.1x_MCU";
const char* WIFI_USERNAME = "mcugust";
const char* WIFI_PASSWORD = "mcu18226";

constexpr uint16_t SCREEN_W = 320;
constexpr uint16_t SCREEN_H = 240;

// Touch calibration bounds for CYD 2.8" (landscape rotation 1)
constexpr int TS_MIN_X = 250;
constexpr int TS_MAX_X = 3850;
constexpr int TS_MIN_Y = 250;
constexpr int TS_MAX_Y = 3850;

constexpr unsigned long WEATHER_REFRESH_MS = 10UL * 60UL * 1000UL;  // 10 min
constexpr unsigned long CLOCK_REFRESH_MS   = 1000UL;
constexpr unsigned long TOUCH_DEBOUNCE_MS  = 350UL;

// ============================================================
// 2. Color Palette (Dark Navy / Slate Theme)
// ============================================================
constexpr uint16_t COL_BG         = 0x08C5;  // Deep navy #0B192C
constexpr uint16_t COL_CARD       = 0x1148;  // Slate blue #162A45
constexpr uint16_t COL_CARD_ALT   = 0x19CA;  // Slightly lighter card
constexpr uint16_t COL_BORDER     = 0x2A2D;  // Steel border #28466E
constexpr uint16_t COL_TEXT       = 0xFFFF;  // White
constexpr uint16_t COL_MUTED      = 0x9517;  // Muted sky #94A3B8
constexpr uint16_t COL_SUN        = 0xFE62;  // Warm amber #FACC15
constexpr uint16_t COL_ORANGE     = 0xFC87;  // Sunrise orange #FB923C
constexpr uint16_t COL_HUMIDITY   = 0x3DFF;  // Sky blue #38BDF8
constexpr uint16_t COL_PRESSURE   = 0x2E97;  // Teal #2DD4BF
constexpr uint16_t COL_UV         = 0xAA9E;  // Violet #A855F7
constexpr uint16_t COL_RED        = 0xF9E7;  // Thermometer red
constexpr uint16_t COL_GREEN      = 0x266B;  // Forecast green
constexpr uint16_t COL_CLOUD      = 0xCE79;  // Light cloud gray

// ============================================================
// 3. Weather Data Structures
// ============================================================
enum class WeatherIconType {
  SUNNY,
  PARTLY_CLOUDY,
  CLOUDY,
  RAIN,
  STORM,
  SNOW
};

struct ForecastDay {
  char dayName[8];
  float tempMax;
  float tempMin;
  WeatherIconType icon;
  bool valid;
};

struct WeatherData {
  float temp;
  float tempMax;
  float tempMin;
  int humidity;
  int pressure;
  float uvIndex;
  float uvMax;
  String condition;
  String city;
  String sunriseStr;
  String sunsetStr;
  WeatherIconType icon;
  ForecastDay forecast[4];
  bool weatherValid;
  bool uvValid;
  bool usingOwm;
};

// ============================================================
// 4. Globals
// ============================================================
TFT_eSPI tft = TFT_eSPI();
SPIClass touchSPI = SPIClass(VSPI);
XPT2046_Touchscreen ts(XPT2046_CS, XPT2046_IRQ);

WeatherData weatherData;
uint8_t currentPage = 0;  // 0 = Main Station (image layout), 1 = 6-Metric Dashboard
unsigned long lastWeatherMs = 0;
unsigned long lastClockMs   = 0;
unsigned long lastTouchMs   = 0;
String lastTimeStr          = "";

// ============================================================
// 5. Weather Code Mapping Helpers
// ============================================================
WeatherIconType mapOwmCodeToIcon(int id) {
  if (id >= 200 && id < 300) return WeatherIconType::STORM;
  if (id >= 300 && id < 600) return WeatherIconType::RAIN;
  if (id >= 600 && id < 700) return WeatherIconType::SNOW;
  if (id == 800) return WeatherIconType::SUNNY;
  if (id == 801 || id == 802) return WeatherIconType::PARTLY_CLOUDY;
  return WeatherIconType::CLOUDY;
}

WeatherIconType mapWmoCodeToIcon(int code) {
  if (code == 0 || code == 1) return WeatherIconType::SUNNY;
  if (code == 2) return WeatherIconType::PARTLY_CLOUDY;
  if (code == 3 || code == 45 || code == 48) return WeatherIconType::CLOUDY;
  if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) return WeatherIconType::RAIN;
  if ((code >= 71 && code <= 77) || code == 85 || code == 86) return WeatherIconType::SNOW;
  if (code >= 95) return WeatherIconType::STORM;
  return WeatherIconType::CLOUDY;
}

String mapWmoCodeToText(int code) {
  if (code == 0) return "Sunny";
  if (code == 1) return "Clear";
  if (code == 2) return "Partly Cloudy";
  if (code == 3) return "Cloudy";
  if (code == 45 || code == 48) return "Foggy";
  if (code >= 51 && code <= 57) return "Drizzle";
  if (code >= 61 && code <= 67) return "Rain";
  if (code >= 71 && code <= 77) return "Snow";
  if (code >= 80 && code <= 82) return "Showers";
  if (code >= 95) return "Storm";
  return "Cloudy";
}

String formatUnixTimeHHMM(time_t t) {
  if (t <= 0) return "--:--";
  struct tm tmInfo;
  localtime_r(&t, &tmInfo);
  char buf[8];
  snprintf(buf, sizeof(buf), "%02d:%02d", tmInfo.tm_hour, tmInfo.tm_min);
  return String(buf);
}

String getShortDayName(time_t t) {
  static const char* DAYS[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  struct tm tmInfo;
  localtime_r(&t, &tmInfo);
  return String(DAYS[tmInfo.tm_wday % 7]);
}

String uvRiskLabel(float uv) {
  if (uv < 3.0f) return "Low";
  if (uv < 6.0f) return "Moderate";
  if (uv < 8.0f) return "High";
  if (uv < 11.0f) return "Very High";
  return "Extreme";
}

uint16_t uvRiskColor(float uv) {
  if (uv < 3.0f) return COL_GREEN;
  if (uv < 6.0f) return COL_SUN;
  if (uv < 8.0f) return COL_ORANGE;
  if (uv < 11.0f) return COL_RED;
  return COL_UV;
}

// ============================================================
// 6. Vector Icon Drawing Helpers
// ============================================================
void drawWeatherIcon(int cx, int cy, int size, WeatherIconType icon) {
  int r = size / 3;
  switch (icon) {
    case WeatherIconType::SUNNY: {
      tft.fillCircle(cx, cy, r, COL_SUN);
      for (int a = 0; a < 360; a += 45) {
        float rad = a * DEG_TO_RAD;
        int x1 = cx + cosf(rad) * (r + 2);
        int y1 = cy + sinf(rad) * (r + 2);
        int x2 = cx + cosf(rad) * (r + size / 5 + 2);
        int y2 = cy + sinf(rad) * (r + size / 5 + 2);
        tft.drawLine(x1, y1, x2, y2, COL_SUN);
      }
      break;
    }
    case WeatherIconType::PARTLY_CLOUDY: {
      int sx = cx - r / 2;
      int sy = cy - r / 2;
      tft.fillCircle(sx, sy, r - 1, COL_SUN);
      tft.fillCircle(cx - 2, cy + 2, r, COL_CLOUD);
      tft.fillCircle(cx + r / 2 + 1, cy + 3, r - 2, COL_CLOUD);
      tft.fillRoundRect(cx - r - 2, cy + 2, r * 2 + 6, r, 3, COL_CLOUD);
      break;
    }
    case WeatherIconType::CLOUDY: {
      tft.fillCircle(cx - r / 2, cy, r - 1, COL_CLOUD);
      tft.fillCircle(cx + r / 3, cy - 2, r, COL_CLOUD);
      tft.fillRoundRect(cx - r - 2, cy, r * 2 + 6, r, 3, COL_CLOUD);
      break;
    }
    case WeatherIconType::RAIN: {
      tft.fillCircle(cx - r / 2, cy - 3, r - 1, COL_CLOUD);
      tft.fillCircle(cx + r / 3, cy - 5, r, COL_CLOUD);
      tft.fillRoundRect(cx - r - 2, cy - 3, r * 2 + 6, r - 1, 3, COL_CLOUD);
      for (int i = -1; i <= 1; i++) {
        int rx = cx + i * (r / 2 + 2);
        tft.drawLine(rx, cy + r - 1, rx - 2, cy + r + 5, COL_HUMIDITY);
      }
      break;
    }
    case WeatherIconType::STORM: {
      tft.fillCircle(cx - r / 2, cy - 3, r - 1, COL_MUTED);
      tft.fillCircle(cx + r / 3, cy - 5, r, COL_MUTED);
      tft.fillRoundRect(cx - r - 2, cy - 3, r * 2 + 6, r - 1, 3, COL_MUTED);
      tft.drawLine(cx + 1, cy + r - 2, cx - 3, cy + r + 3, COL_SUN);
      tft.drawLine(cx - 3, cy + r + 3, cx + 2, cy + r + 3, COL_SUN);
      tft.drawLine(cx + 2, cy + r + 3, cx - 2, cy + r + 8, COL_SUN);
      break;
    }
    case WeatherIconType::SNOW: {
      tft.fillCircle(cx - r / 2, cy - 3, r - 1, COL_CLOUD);
      tft.fillCircle(cx + r / 3, cy - 5, r, COL_CLOUD);
      tft.fillRoundRect(cx - r - 2, cy - 3, r * 2 + 6, r - 1, 3, COL_CLOUD);
      for (int i = -1; i <= 1; i++) {
        tft.fillCircle(cx + i * (r / 2 + 2), cy + r + 3, 1, COL_TEXT);
      }
      break;
    }
  }
}

void drawWifiIcon(int x, int y, bool connected) {
  uint16_t col = connected ? COL_HUMIDITY : COL_RED;
  tft.fillCircle(x, y + 6, 2, col);
  tft.drawCircleHelper(x, y + 6, 5, 1, col);
  tft.drawCircleHelper(x, y + 6, 5, 2, col);
  tft.drawCircleHelper(x, y + 6, 9, 1, col);
  tft.drawCircleHelper(x, y + 6, 9, 2, col);
  if (!connected) {
    tft.drawLine(x - 6, y - 2, x + 6, y + 8, COL_RED);
  }
}

void drawDropletIcon(int cx, int cy, uint16_t col) {
  tft.fillTriangle(cx, cy - 9, cx - 6, cy + 1, cx + 6, cy + 1, col);
  tft.fillCircle(cx, cy + 2, 6, col);
}

void drawThermometerIcon(int cx, int cy, uint16_t col) {
  tft.drawRoundRect(cx - 3, cy - 10, 6, 14, 3, COL_TEXT);
  tft.fillCircle(cx, cy + 6, 5, col);
  tft.fillRect(cx - 1, cy - 4, 3, 10, col);
}

void drawGaugeIcon(int cx, int cy, uint16_t col) {
  tft.drawCircle(cx, cy, 9, col);
  tft.drawLine(cx, cy, cx + 5, cy - 5, COL_ORANGE);
  tft.fillCircle(cx, cy, 2, COL_TEXT);
}

void drawSunriseIcon(int cx, int cy, uint16_t col) {
  tft.fillCircle(cx, cy + 1, 6, COL_SUN);
  tft.fillRect(cx - 9, cy + 2, 18, 7, COL_CARD);
  tft.drawLine(cx - 9, cy + 2, cx + 9, cy + 2, col);
  tft.drawLine(cx, cy - 9, cx, cy - 6, col);
  tft.drawLine(cx - 7, cy - 5, cx - 5, cy - 3, col);
  tft.drawLine(cx + 7, cy - 5, cx + 5, cy - 3, col);
}

void drawForecastBarsIcon(int cx, int cy, uint16_t col) {
  tft.fillRect(cx - 7, cy + 1, 3, 6, col);
  tft.fillRect(cx - 2, cy - 3, 3, 10, col);
  tft.fillRect(cx + 3, cy - 7, 3, 14, col);
}

// ============================================================
// 7. API Fetchers (OpenWeatherMap + Open-Meteo)
// ============================================================
bool httpGetJson(const String& url, JsonDocument& doc, const JsonDocument* filter = nullptr) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(10000);
  if (!http.begin(client, url)) {
    return false;
  }
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("[HTTP] GET %s -> %d\n", url.c_str(), code);
    http.end();
    return false;
  }
  DeserializationError err = filter
      ? deserializeJson(doc, http.getStream(), DeserializationOption::Filter(*filter))
      : deserializeJson(doc, http.getStream());
  http.end();
  if (err) {
    Serial.printf("[JSON] Parse error: %s\n", err.c_str());
    return false;
  }
  return true;
}

bool fetchOpenWeatherMapCurrent() {
  String url = "https://api.openweathermap.org/data/2.5/weather?lat=" +
               String(CONFIG_WEATHER_LAT) + "&lon=" + String(CONFIG_WEATHER_LON) +
               "&units=metric&appid=" + String(CONFIG_OPENWEATHER_API_KEY);
  JsonDocument doc;
  if (!httpGetJson(url, doc)) return false;

  weatherData.temp      = doc["main"]["temp"] | 0.0f;
  weatherData.tempMax   = doc["main"]["temp_max"] | weatherData.temp;
  weatherData.tempMin   = doc["main"]["temp_min"] | weatherData.temp;
  weatherData.humidity  = doc["main"]["humidity"] | 0;
  weatherData.pressure  = doc["main"]["pressure"] | 1013;
  int owmId             = doc["weather"][0]["id"] | 800;
  weatherData.icon      = mapOwmCodeToIcon(owmId);
  weatherData.condition = doc["weather"][0]["main"] | "Clear";
  weatherData.city      = doc["name"] | CONFIG_WEATHER_CITY;

  time_t sr = doc["sys"]["sunrise"] | 0;
  time_t ss = doc["sys"]["sunset"] | 0;
  weatherData.sunriseStr = formatUnixTimeHHMM(sr);
  weatherData.sunsetStr  = formatUnixTimeHHMM(ss);
  weatherData.usingOwm   = true;
  return true;
}

bool fetchOpenWeatherMapForecast() {
  String url = "https://api.openweathermap.org/data/2.5/forecast?lat=" +
               String(CONFIG_WEATHER_LAT) + "&lon=" + String(CONFIG_WEATHER_LON) +
               "&units=metric&appid=" + String(CONFIG_OPENWEATHER_API_KEY);

  // Filter only the fields we need to keep memory low
  JsonDocument filter;
  filter["list"][0]["dt"] = true;
  filter["list"][0]["main"]["temp_max"] = true;
  filter["list"][0]["main"]["temp_min"] = true;
  filter["list"][0]["weather"][0]["id"] = true;

  JsonDocument doc;
  if (!httpGetJson(url, doc, &filter)) return false;

  for (int i = 0; i < 4; i++) {
    weatherData.forecast[i].valid = false;
    weatherData.forecast[i].tempMax = -999.0f;
    weatherData.forecast[i].tempMin = 999.0f;
  }

  time_t now;
  time(&now);
  struct tm todayTm;
  localtime_r(&now, &todayTm);
  int todayDay = todayTm.tm_yday;

  int dayIndex = -1;
  int lastYday = -1;

  JsonArray list = doc["list"].as<JsonArray>();
  for (JsonObject item : list) {
    time_t dt = item["dt"] | 0;
    struct tm itemTm;
    localtime_r(&dt, &itemTm);

    if (itemTm.tm_yday == todayDay) continue;  // Start forecast from tomorrow

    if (itemTm.tm_yday != lastYday) {
      dayIndex++;
      if (dayIndex >= 4) break;
      lastYday = itemTm.tm_yday;
      String dName = getShortDayName(dt);
      strncpy(weatherData.forecast[dayIndex].dayName, dName.c_str(), 7);
      weatherData.forecast[dayIndex].dayName[7] = '\0';
      weatherData.forecast[dayIndex].valid = true;
      weatherData.forecast[dayIndex].icon = mapOwmCodeToIcon(item["weather"][0]["id"] | 800);
    }

    if (dayIndex >= 0 && dayIndex < 4) {
      float tmax = item["main"]["temp_max"] | 0.0f;
      float tmin = item["main"]["temp_min"] | 0.0f;
      if (tmax > weatherData.forecast[dayIndex].tempMax) weatherData.forecast[dayIndex].tempMax = tmax;
      if (tmin < weatherData.forecast[dayIndex].tempMin) weatherData.forecast[dayIndex].tempMin = tmin;
      // Prefer midday icon (12:00) for daily representation
      if (itemTm.tm_hour >= 11 && itemTm.tm_hour <= 14) {
        weatherData.forecast[dayIndex].icon = mapOwmCodeToIcon(item["weather"][0]["id"] | 800);
      }
    }
  }
  return true;
}

bool fetchOpenMeteoFallbackWeather() {
  String url = "https://api.open-meteo.com/v1/forecast?latitude=" +
               String(CONFIG_WEATHER_LAT) + "&longitude=" + String(CONFIG_WEATHER_LON) +
               "&current=temperature_2m,relative_humidity_2m,surface_pressure,weather_code,uv_index" +
               "&daily=weather_code,temperature_2m_max,temperature_2m_min,sunrise,sunset,uv_index_max" +
               "&timezone=auto";
  JsonDocument doc;
  if (!httpGetJson(url, doc)) return false;

  weatherData.temp      = doc["current"]["temperature_2m"] | 0.0f;
  weatherData.humidity  = doc["current"]["relative_humidity_2m"] | 0;
  weatherData.pressure  = (int)roundf(doc["current"]["surface_pressure"] | 1013.0f);
  int wmo               = doc["current"]["weather_code"] | 0;
  weatherData.icon      = mapWmoCodeToIcon(wmo);
  weatherData.condition = mapWmoCodeToText(wmo);
  weatherData.city      = CONFIG_WEATHER_CITY;

  weatherData.uvIndex   = doc["current"]["uv_index"] | 0.0f;
  weatherData.uvMax     = doc["daily"]["uv_index_max"][0] | weatherData.uvIndex;
  weatherData.uvValid   = true;

  weatherData.tempMax   = doc["daily"]["temperature_2m_max"][0] | weatherData.temp;
  weatherData.tempMin   = doc["daily"]["temperature_2m_min"][0] | weatherData.temp;

  const char* sr = doc["daily"]["sunrise"][0] | "";
  const char* ss = doc["daily"]["sunset"][0] | "";
  weatherData.sunriseStr = (strlen(sr) >= 16) ? String(sr).substring(11, 16) : "--:--";
  weatherData.sunsetStr  = (strlen(ss) >= 16) ? String(ss).substring(11, 16) : "--:--";

  time_t now;
  time(&now);
  for (int i = 0; i < 4; i++) {
    int idx = i + 1;  // Next 4 days
    String dName = getShortDayName(now + (idx * 86400));
    strncpy(weatherData.forecast[i].dayName, dName.c_str(), 7);
    weatherData.forecast[i].dayName[7] = '\0';
    weatherData.forecast[i].tempMax = doc["daily"]["temperature_2m_max"][idx] | 0.0f;
    weatherData.forecast[i].tempMin = doc["daily"]["temperature_2m_min"][idx] | 0.0f;
    weatherData.forecast[i].icon    = mapWmoCodeToIcon(doc["daily"]["weather_code"][idx] | 0);
    weatherData.forecast[i].valid   = true;
  }

  weatherData.usingOwm = false;
  return true;
}

bool fetchOpenMeteoUV() {
  String url = "https://api.open-meteo.com/v1/forecast?latitude=" +
               String(CONFIG_WEATHER_LAT) + "&longitude=" + String(CONFIG_WEATHER_LON) +
               "&current=uv_index&daily=uv_index_max&timezone=auto";
  JsonDocument doc;
  if (!httpGetJson(url, doc)) return false;

  weatherData.uvIndex = doc["current"]["uv_index"] | 0.0f;
  weatherData.uvMax   = doc["daily"]["uv_index_max"][0] | weatherData.uvIndex;
  weatherData.uvValid = true;
  return true;
}

void refreshAllWeather() {
  if (WiFi.status() != WL_CONNECTED) return;

  bool hasOwmKey = strlen(CONFIG_OPENWEATHER_API_KEY) > 0;
  if (hasOwmKey) {
    bool okCur = fetchOpenWeatherMapCurrent();
    bool okFrc = fetchOpenWeatherMapForecast();
    weatherData.weatherValid = okCur && okFrc;
    fetchOpenMeteoUV();
  } else {
    weatherData.weatherValid = fetchOpenMeteoFallbackWeather();
  }
}

// ============================================================
// 8. UI Rendering
// ============================================================
void drawTopBar() {
  tft.fillRect(0, 0, SCREEN_W, 34, COL_BG);

  // Left: Weather icon + Condition + City
  drawWeatherIcon(18, 17, 22, weatherData.icon);
  tft.setTextColor(COL_TEXT, COL_BG);
  tft.setTextDatum(ML_DATUM);
  String cond = weatherData.weatherValid ? weatherData.condition : "Loading...";
  tft.drawString(cond, 36, 17, 2);

  tft.setTextColor(COL_MUTED, COL_BG);
  tft.drawString(weatherData.city, 128, 17, 1);

  // Right: Wi-Fi icon + Time
  bool wifiOk = (WiFi.status() == WL_CONNECTED);
  drawWifiIcon(248, 15, wifiOk);

  time_t now;
  time(&now);
  String timeStr = (now > 100000) ? formatUnixTimeHHMM(now) : "--:--";
  lastTimeStr = timeStr;

  tft.setTextColor(COL_TEXT, COL_BG);
  tft.setTextDatum(MR_DATUM);
  tft.drawString(timeStr, 312, 17, 2);

  tft.drawFastHLine(8, 34, SCREEN_W - 16, COL_BORDER);
}

void drawMainPage() {
  tft.fillScreen(COL_BG);
  drawTopBar();

  // --- Hero Left: Big Temperature + H/L ---
  tft.setTextColor(COL_TEXT, COL_BG);
  tft.setTextDatum(TL_DATUM);
  char tempBuf[16];
  if (weatherData.weatherValid) {
    snprintf(tempBuf, sizeof(tempBuf), "%.0f", weatherData.temp);
  } else {
    snprintf(tempBuf, sizeof(tempBuf), "--");
  }
  tft.drawString(tempBuf, 14, 42, 6);  // Large 48px numeric font
  int numW = tft.textWidth(tempBuf, 6);
  tft.drawString("C", 18 + numW + 8, 46, 4);
  tft.drawCircle(18 + numW + 3, 49, 3, COL_TEXT);

  char hlBuf[32];
  if (weatherData.weatherValid) {
    snprintf(hlBuf, sizeof(hlBuf), "H: %.0f  L: %.0f", weatherData.tempMax, weatherData.tempMin);
  } else {
    snprintf(hlBuf, sizeof(hlBuf), "H: --  L: --");
  }
  tft.setTextColor(COL_MUTED, COL_BG);
  tft.drawString(hlBuf, 16, 94, 2);

  // --- Hero Right: Humidity Card ---
  tft.fillRoundRect(182, 42, 128, 68, 8, COL_CARD);
  tft.drawRoundRect(182, 42, 128, 68, 8, COL_BORDER);
  drawDropletIcon(204, 76, COL_HUMIDITY);

  tft.setTextColor(COL_TEXT, COL_CARD);
  tft.setTextDatum(TL_DATUM);
  char humBuf[12];
  snprintf(humBuf, sizeof(humBuf), weatherData.weatherValid ? "%d%%" : "--%%", weatherData.humidity);
  tft.drawString(humBuf, 224, 52, 4);
  tft.setTextColor(COL_MUTED, COL_CARD);
  tft.drawString("Humidity", 224, 84, 2);

  // --- Compact Metrics Strip (Pressure | UV Index | Sunrise/Sunset) ---
  tft.fillRoundRect(10, 116, 300, 28, 6, COL_CARD_ALT);
  tft.drawRoundRect(10, 116, 300, 28, 6, COL_BORDER);
  tft.setTextDatum(MC_DATUM);

  char presBuf[16];
  snprintf(presBuf, sizeof(presBuf), "%d hPa", weatherData.weatherValid ? weatherData.pressure : 0);
  tft.setTextColor(COL_PRESSURE, COL_CARD_ALT);
  tft.drawString(presBuf, 60, 130, 2);

  tft.drawFastVLine(112, 121, 18, COL_BORDER);

  char uvBuf[16];
  snprintf(uvBuf, sizeof(uvBuf), "UV %.1f", weatherData.uvValid ? weatherData.uvIndex : 0.0f);
  tft.setTextColor(uvRiskColor(weatherData.uvIndex), COL_CARD_ALT);
  tft.drawString(uvBuf, 155, 130, 2);

  tft.drawFastVLine(198, 121, 18, COL_BORDER);

  String sunBuf = weatherData.sunriseStr + "/" + weatherData.sunsetStr;
  tft.setTextColor(COL_ORANGE, COL_CARD_ALT);
  tft.drawString(sunBuf, 254, 130, 2);

  // --- Bottom 4-Day Forecast Cards ---
  const int cardW = 71;
  const int cardH = 82;
  const int startX = 10;
  const int gap = 5;
  const int cardY = 150;

  for (int i = 0; i < 4; i++) {
    int x = startX + i * (cardW + gap);
    tft.fillRoundRect(x, cardY, cardW, cardH, 8, COL_CARD);
    tft.drawRoundRect(x, cardY, cardW, cardH, 8, COL_BORDER);

    tft.setTextDatum(TC_DATUM);
    tft.setTextColor(COL_TEXT, COL_CARD);
    const char* dayTxt = weatherData.forecast[i].valid ? weatherData.forecast[i].dayName : "---";
    tft.drawString(dayTxt, x + cardW / 2, cardY + 6, 2);

    drawWeatherIcon(x + cardW / 2, cardY + 42, 26, weatherData.forecast[i].icon);

    char fBuf[16];
    if (weatherData.forecast[i].valid) {
      snprintf(fBuf, sizeof(fBuf), "%.0f/%.0f", weatherData.forecast[i].tempMax, weatherData.forecast[i].tempMin);
    } else {
      snprintf(fBuf, sizeof(fBuf), "--/--");
    }
    tft.setTextDatum(BC_DATUM);
    tft.setTextColor(COL_MUTED, COL_CARD);
    tft.drawString(fBuf, x + cardW / 2, cardY + cardH - 5, 2);
  }
}

void drawDashboardPage() {
  tft.fillScreen(COL_BG);
  drawTopBar();

  // 2x3 Grid for all 6 Weather Dashboard items from the diagram
  const int w = 146;
  const int h = 58;
  const int xCols[2] = {10, 164};
  const int yRows[3] = {42, 108, 174};

  for (int r = 0; r < 3; r++) {
    for (int c = 0; c < 2; c++) {
      tft.fillRoundRect(xCols[c], yRows[r], w, h, 8, COL_CARD);
      tft.drawRoundRect(xCols[c], yRows[r], w, h, 8, COL_BORDER);
    }
  }

  tft.setTextDatum(TL_DATUM);

  // 1. Temperature
  drawThermometerIcon(xCols[0] + 20, yRows[0] + 29, COL_RED);
  tft.setTextColor(COL_MUTED, COL_CARD);
  tft.drawString("Temperature", xCols[0] + 38, yRows[0] + 8, 2);
  tft.setTextColor(COL_TEXT, COL_CARD);
  char buf[24];
  snprintf(buf, sizeof(buf), "%.1f C", weatherData.temp);
  tft.drawString(buf, xCols[0] + 38, yRows[0] + 28, 4);

  // 2. Humidity
  drawDropletIcon(xCols[1] + 20, yRows[0] + 29, COL_HUMIDITY);
  tft.setTextColor(COL_MUTED, COL_CARD);
  tft.drawString("Humidity", xCols[1] + 38, yRows[0] + 8, 2);
  tft.setTextColor(COL_TEXT, COL_CARD);
  snprintf(buf, sizeof(buf), "%d%%", weatherData.humidity);
  tft.drawString(buf, xCols[1] + 38, yRows[0] + 28, 4);

  // 3. Pressure
  drawGaugeIcon(xCols[0] + 20, yRows[1] + 29, COL_PRESSURE);
  tft.setTextColor(COL_MUTED, COL_CARD);
  tft.drawString("Pressure", xCols[0] + 38, yRows[1] + 8, 2);
  tft.setTextColor(COL_TEXT, COL_CARD);
  snprintf(buf, sizeof(buf), "%d hPa", weatherData.pressure);
  tft.drawString(buf, xCols[0] + 38, yRows[1] + 30, 2);

  // 4. UV Index
  drawWeatherIcon(xCols[1] + 20, yRows[1] + 29, 20, WeatherIconType::SUNNY);
  tft.setTextColor(COL_MUTED, COL_CARD);
  tft.drawString("UV Index", xCols[1] + 38, yRows[1] + 8, 2);
  tft.setTextColor(uvRiskColor(weatherData.uvIndex), COL_CARD);
  snprintf(buf, sizeof(buf), "%.1f (%s)", weatherData.uvIndex, uvRiskLabel(weatherData.uvIndex).c_str());
  tft.drawString(buf, xCols[1] + 38, yRows[1] + 30, 2);

  // 5. Sunrise / Sunset
  drawSunriseIcon(xCols[0] + 20, yRows[2] + 29, COL_ORANGE);
  tft.setTextColor(COL_MUTED, COL_CARD);
  tft.drawString("Sunrise / Set", xCols[0] + 38, yRows[2] + 8, 2);
  tft.setTextColor(COL_TEXT, COL_CARD);
  String ssStr = weatherData.sunriseStr + " / " + weatherData.sunsetStr;
  tft.drawString(ssStr, xCols[0] + 38, yRows[2] + 30, 2);

  // 6. Forecast Summary
  drawForecastBarsIcon(xCols[1] + 20, yRows[2] + 29, COL_GREEN);
  tft.setTextColor(COL_MUTED, COL_CARD);
  tft.drawString(weatherData.usingOwm ? "OWM Forecast" : "Open-Meteo", xCols[1] + 38, yRows[2] + 8, 2);
  tft.setTextColor(COL_TEXT, COL_CARD);
  if (weatherData.forecast[0].valid) {
    snprintf(buf, sizeof(buf), "%s %.0f/%.0fC", weatherData.forecast[0].dayName,
             weatherData.forecast[0].tempMax, weatherData.forecast[0].tempMin);
  } else {
    snprintf(buf, sizeof(buf), "Tap to return");
  }
  tft.drawString(buf, xCols[1] + 38, yRows[2] + 30, 2);
}

void renderCurrentPage() {
  if (currentPage == 0) {
    drawMainPage();
  } else {
    drawDashboardPage();
  }
}

void drawBootStatus(const String& msg) {
  tft.fillScreen(COL_BG);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(COL_TEXT, COL_BG);
  tft.drawString("ESP32 CYD Weather Station", SCREEN_W / 2, SCREEN_H / 2 - 20, 4);
  tft.setTextColor(COL_HUMIDITY, COL_BG);
  tft.drawString(msg, SCREEN_W / 2, SCREEN_H / 2 + 16, 2);
}

// ============================================================
// 9. Setup & Loop
// ============================================================
bool connectWiFi() {
  drawBootStatus("Connecting Wi-Fi: " + String(WIFI_SSID));
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(
      WIFI_SSID,
      WPA2_AUTH_PEAP,
      WIFI_USERNAME,
      WIFI_USERNAME,
      WIFI_PASSWORD);

  unsigned long startWait = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startWait < 15000) {
    delay(300);
    Serial.print(".");
  }
  Serial.println();
  return WiFi.status() == WL_CONNECTED;
}

void setup() {
  Serial.begin(115200);

  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);

  tft.init();
  tft.setRotation(1);
  tft.invertDisplay(true);

  touchSPI.begin(XPT2046_CLK, XPT2046_MISO, XPT2046_MOSI, XPT2046_CS);
  ts.begin(touchSPI);
  ts.setRotation(1);

  weatherData.city = CONFIG_WEATHER_CITY;
  weatherData.sunriseStr = "--:--";
  weatherData.sunsetStr  = "--:--";
  weatherData.icon       = WeatherIconType::SUNNY;

  if (connectWiFi()) {
    Serial.print("Wi-Fi connected, IP: ");
    Serial.println(WiFi.localIP());
    drawBootStatus("Syncing NTP time & Weather APIs...");
    configTime(8 * 3600, 0, "pool.ntp.org", "time.nist.gov");
    struct tm tmCheck;
    getLocalTime(&tmCheck, 3000);
    refreshAllWeather();
  } else {
    drawBootStatus("Wi-Fi failed! Retrying in background...");
    delay(1500);
  }

  lastWeatherMs = millis();
  renderCurrentPage();
}

void loop() {
  unsigned long nowMs = millis();

  // 1. Update clock in top bar once per minute (checked every second)
  if (nowMs - lastClockMs >= CLOCK_REFRESH_MS) {
    lastClockMs = nowMs;
    time_t now;
    time(&now);
    if (now > 100000) {
      String tStr = formatUnixTimeHHMM(now);
      if (tStr != lastTimeStr) {
        drawTopBar();
      }
    }
  }

  // 2. Periodic Weather + UV Index refresh
  if (nowMs - lastWeatherMs >= WEATHER_REFRESH_MS) {
    lastWeatherMs = nowMs;
    if (WiFi.status() != WL_CONNECTED) {
      connectWiFi();
    }
    refreshAllWeather();
    renderCurrentPage();
  }

  // 3. Touchscreen handling: top-right = refresh, anywhere else = toggle page
  if (ts.tirqTouched() && ts.touched() && (nowMs - lastTouchMs >= TOUCH_DEBOUNCE_MS)) {
    lastTouchMs = nowMs;
    TS_Point p = ts.getPoint();
    int tx = map(p.x, TS_MIN_X, TS_MAX_X, 0, SCREEN_W);
    int ty = map(p.y, TS_MIN_Y, TS_MAX_Y, 0, SCREEN_H);

    if (tx > 230 && ty < 40) {
      drawBootStatus("Refreshing Weather & UV...");
      refreshAllWeather();
      lastWeatherMs = millis();
      renderCurrentPage();
    } else {
      currentPage = (currentPage == 0) ? 1 : 0;
      renderCurrentPage();
    }
  }
}
