#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <XPT2046_Touchscreen.h>

#include "aqi_data.h"
#include "local_config.h"
#include "tc_font16.h"

// ============================================================
// 1. Hardware & Constants
// ============================================================
#ifndef TFT_BL
#define TFT_BL 21
#endif
#ifndef CYD_LED_RED
#define CYD_LED_RED 4
#endif
#ifndef CYD_LED_GREEN
#define CYD_LED_GREEN 16
#endif
#ifndef CYD_LED_BLUE
#define CYD_LED_BLUE 17
#endif

const char* WIFI_SSID     = "802.1x_MCU";
const char* WIFI_USERNAME = "mcugust";
const char* WIFI_PASSWORD = "mcu18226";

constexpr uint16_t SCREEN_W = 320;
constexpr uint16_t SCREEN_H = 240;

constexpr int TS_MIN_X = 250;
constexpr int TS_MAX_X = 3850;
constexpr int TS_MIN_Y = 250;
constexpr int TS_MAX_Y = 3850;

constexpr unsigned long TOUCH_DEBOUNCE_MS = 280UL;
constexpr unsigned long AUTO_REFRESH_MS   = 30UL * 60UL * 1000UL;

constexpr int MAX_STATIONS = 96;
constexpr int MAX_COUNTIES = 24;
constexpr int COUNTIES_PER_PAGE = 12;
constexpr int STATIONS_PER_PAGE = 8;

// ============================================================
// 2. Color Palette
// ============================================================
constexpr uint16_t COL_BG         = 0x08C5;  // Deep navy
constexpr uint16_t COL_HEADER     = 0x1148;  // Slate blue
constexpr uint16_t COL_CARD       = 0x1148;
constexpr uint16_t COL_CARD_ALT   = 0x19CA;
constexpr uint16_t COL_BORDER     = 0x2A2D;
constexpr uint16_t COL_TEXT       = 0xFFFF;
constexpr uint16_t COL_MUTED      = 0x9517;
constexpr uint16_t COL_BTN        = 0x1A4F;
constexpr uint16_t COL_BTN_BORDER = 0x3B93;
constexpr uint16_t COL_ACCENT     = 0x3DFF;

constexpr uint16_t COL_GOOD       = 0x266B;  // 良好 (Green)
constexpr uint16_t COL_MODERATE   = 0xFE60;  // 普通 (Yellow)
constexpr uint16_t COL_USG        = 0xFC60;  // 對敏感族群不健康 (Orange)
constexpr uint16_t COL_UNHEALTHY  = 0xF9E7;  // 對所有族群不健康 (Red)
constexpr uint16_t COL_VERY_UNH   = 0xA81F;  // 非常不健康 (Purple)
constexpr uint16_t COL_HAZARD     = 0x9800;  // 危害 (Maroon)
constexpr uint16_t COL_GRAY       = 0x7BEF;  // 無資料/維護

// ============================================================
// 3. Data & UI State
// ============================================================
enum class ScreenMode {
  DETAIL,
  COUNTY_MENU,
  STATION_MENU
};

TFT_eSPI tft = TFT_eSPI();
SPIClass touchSPI = SPIClass(VSPI);
XPT2046_Touchscreen ts(XPT2046_CS, XPT2046_IRQ);

AqiStation stations[MAX_STATIONS];
int stationCount = 0;

char counties[MAX_COUNTIES][16];
int countyCount = 0;

int countyStationIndices[MAX_STATIONS];
int countyStationCount = 0;

int currentStationIdx = 0;
int selectedCountyIdx = 0;
int countyMenuPage    = 0;
int stationMenuPage   = 0;

ScreenMode currentScreen = ScreenMode::DETAIL;
bool isLiveData = false;
String lastFetchError = "";
unsigned long lastTouchMs   = 0;
unsigned long lastRefreshMs = 0;

// ============================================================
// 4. LED & Status Color Helpers
// ============================================================
void setRgbLed(bool r, bool g, bool b) {
  digitalWrite(CYD_LED_RED, r ? LOW : HIGH);
  digitalWrite(CYD_LED_GREEN, g ? LOW : HIGH);
  digitalWrite(CYD_LED_BLUE, b ? LOW : HIGH);
}

int statusSeverity(const char* status) {
  String s(status);
  if (s.indexOf("危害") >= 0) return 6;
  if (s.indexOf("非常不健康") >= 0) return 5;
  if (s.indexOf("所有族群") >= 0) return 4;
  if (s.indexOf("敏感族群") >= 0) return 3;
  if (s.indexOf("普通") >= 0) return 2;
  if (s.indexOf("良好") >= 0) return 1;
  return 0;
}

uint16_t statusToColor(const char* status) {
  switch (statusSeverity(status)) {
    case 1: return COL_GOOD;
    case 2: return COL_MODERATE;
    case 3: return COL_USG;
    case 4: return COL_UNHEALTHY;
    case 5: return COL_VERY_UNH;
    case 6: return COL_HAZARD;
    default: return COL_GRAY;
  }
}

void updateStatusLed(const char* status) {
  int sev = statusSeverity(status);
  if (sev == 1) {
    setRgbLed(false, true, false);
  } else if (sev == 2) {
    setRgbLed(true, true, false);
  } else if (sev >= 3) {
    setRgbLed(true, false, false);
  } else {
    setRgbLed(false, false, true);
  }
}

// ============================================================
// 5. Traditional Chinese UTF-8 Font Rendering (tc_font16.h)
// ============================================================
String nextUtf8Char(const String& s, size_t& idx, uint32_t& codepoint) {
  codepoint = 0;
  if (idx >= s.length()) return "";
  uint8_t b0 = (uint8_t)s[idx];
  size_t len = 1;
  if ((b0 & 0x80) == 0x00) {
    len = 1;
    codepoint = b0;
  } else if ((b0 & 0xE0) == 0xC0 && idx + 1 < s.length()) {
    len = 2;
    codepoint = ((b0 & 0x1F) << 6) | ((uint8_t)s[idx + 1] & 0x3F);
  } else if ((b0 & 0xF0) == 0xE0 && idx + 2 < s.length()) {
    len = 3;
    codepoint = ((b0 & 0x0F) << 12) |
                (((uint8_t)s[idx + 1] & 0x3F) << 6) |
                ((uint8_t)s[idx + 2] & 0x3F);
  } else if ((b0 & 0xF8) == 0xF0 && idx + 3 < s.length()) {
    len = 4;
    codepoint = ((b0 & 0x07) << 18) |
                (((uint8_t)s[idx + 1] & 0x3F) << 12) |
                (((uint8_t)s[idx + 2] & 0x3F) << 6) |
                ((uint8_t)s[idx + 3] & 0x3F);
  } else {
    len = 1;
    codepoint = '?';
  }

  size_t end = idx + len;
  if (end > s.length()) end = s.length();
  String ch = s.substring(idx, end);
  idx = end;
  return ch;
}

int findCjkGlyphIndex(uint16_t cp) {
  int left = 0;
  int right = (int)TC_CJK_COUNT - 1;
  while (left <= right) {
    int mid = left + (right - left) / 2;
    uint16_t val = pgm_read_word(&TC_CJK_CODES[mid]);
    if (val == cp) return mid;
    if (val < cp) left = mid + 1;
    else right = mid - 1;
  }
  return -1;
}

int getUtf8Width16(const String& s, uint8_t scale = 1) {
  int w = 0;
  size_t idx = 0;
  uint32_t cp = 0;
  while (idx < s.length()) {
    nextUtf8Char(s, idx, cp);
    if (cp == '\r' || cp == '\n') continue;
    w += ((cp >= 0x20 && cp <= 0x7E) ? 8 : 16) * scale;
  }
  return w;
}

void drawScaledBitmap(int16_t x, int16_t y, const uint8_t* progmemBmp, int w, int h, uint16_t color, uint8_t scale) {
  int bytesPerRow = (w + 7) / 8;
  for (int row = 0; row < h; row++) {
    for (int col = 0; col < w; col++) {
      uint8_t b = pgm_read_byte(progmemBmp + row * bytesPerRow + (col >> 3));
      if (b & (0x80 >> (col & 7))) {
        if (scale == 1) {
          tft.drawPixel(x + col, y + row, color);
        } else {
          tft.fillRect(x + col * scale, y + row * scale, scale, scale, color);
        }
      }
    }
  }
}

void drawUtf8Text16(int16_t x, int16_t y, const String& s, uint16_t color, uint8_t scale = 1) {
  int16_t curX = x;
  size_t idx = 0;
  uint32_t cp = 0;
  while (idx < s.length()) {
    nextUtf8Char(s, idx, cp);
    if (cp == '\r' || cp == '\n') continue;

    if (cp >= 0x20 && cp <= 0x7E) {
      if (scale == 1) {
        tft.drawBitmap(curX, y, TC_ASCII_8X16[cp - 0x20], 8, 16, color);
      } else {
        drawScaledBitmap(curX, y, TC_ASCII_8X16[cp - 0x20], 8, 16, color, scale);
      }
      curX += 8 * scale;
    } else if (cp <= 0xFFFF) {
      int gIdx = findCjkGlyphIndex((uint16_t)cp);
      if (gIdx >= 0) {
        if (scale == 1) {
          tft.drawBitmap(curX, y, TC_CJK_BITMAPS[gIdx], 16, 16, color);
        } else {
          drawScaledBitmap(curX, y, TC_CJK_BITMAPS[gIdx], 16, 16, color, scale);
        }
      } else {
        tft.drawRect(curX + 2 * scale, y + 2 * scale, 12 * scale, 12 * scale, color);
      }
      curX += 16 * scale;
    } else {
      curX += 16 * scale;
    }
  }
}

void drawUtf8Centered16(int16_t cx, int16_t y, const String& s, uint16_t color, uint8_t scale = 1) {
  int w = getUtf8Width16(s, scale);
  drawUtf8Text16(cx - w / 2, y, s, color, scale);
}

String fitUtf8Width(const String& s, int maxWidthPx, uint8_t scale = 1) {
  String out = "";
  size_t idx = 0;
  uint32_t cp = 0;
  while (idx < s.length()) {
    String ch = nextUtf8Char(s, idx, cp);
    if (cp == '\r' || cp == '\n') continue;
    if (getUtf8Width16(out + ch, scale) > maxWidthPx) break;
    out += ch;
  }
  return out;
}

// ============================================================
// 6. Data Indexing & Loading
// ============================================================
void rebuildCountyIndex() {
  countyCount = 0;
  for (int i = 0; i < stationCount; i++) {
    bool found = false;
    for (int c = 0; c < countyCount; c++) {
      if (strcmp(counties[c], stations[i].county) == 0) {
        found = true;
        break;
      }
    }
    if (!found && countyCount < MAX_COUNTIES) {
      strlcpy(counties[countyCount], stations[i].county, sizeof(counties[countyCount]));
      countyCount++;
    }
  }
}

void buildStationsForCounty(int countyIdx) {
  countyStationCount = 0;
  if (countyIdx < 0 || countyIdx >= countyCount) return;
  for (int i = 0; i < stationCount; i++) {
    if (strcmp(stations[i].county, counties[countyIdx]) == 0) {
      countyStationIndices[countyStationCount++] = i;
    }
  }
}

int findCountyIndexOfStation(int stationIdx) {
  if (stationIdx < 0 || stationIdx >= stationCount) return 0;
  for (int c = 0; c < countyCount; c++) {
    if (strcmp(counties[c], stations[stationIdx].county) == 0) {
      return c;
    }
  }
  return 0;
}

uint16_t countyWorstColor(int countyIdx) {
  int worst = 0;
  for (int i = 0; i < stationCount; i++) {
    if (strcmp(stations[i].county, counties[countyIdx]) == 0) {
      int sev = statusSeverity(stations[i].status);
      if (sev > worst) worst = sev;
    }
  }
  switch (worst) {
    case 1: return COL_GOOD;
    case 2: return COL_MODERATE;
    case 3: return COL_USG;
    case 4: return COL_UNHEALTHY;
    case 5: return COL_VERY_UNH;
    case 6: return COL_HAZARD;
    default: return COL_GRAY;
  }
}

void loadEmbeddedStations() {
  stationCount = min(AQI_DEFAULT_COUNT, MAX_STATIONS);
  for (int i = 0; i < stationCount; i++) {
    memcpy_P(&stations[i], &AQI_DEFAULT_STATIONS[i], sizeof(AqiStation));
  }
  rebuildCountyIndex();
  isLiveData = false;
}

void copyJsonField(char* dst, size_t dstSize, JsonVariantConst v, const char* fallback = "-") {
  if (v.isNull()) {
    strlcpy(dst, fallback, dstSize);
    return;
  }
  const char* s = v.as<const char*>();
  if (!s || s[0] == '\0') {
    strlcpy(dst, fallback, dstSize);
  } else {
    strlcpy(dst, s, dstSize);
  }
}

bool connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return true;

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);

  // 1. Try 802.1x_MCU (WPA2-Enterprise)
  WiFi.begin(
      WIFI_SSID,
      WPA2_AUTH_PEAP,
      WIFI_USERNAME,
      WIFI_USERNAME,
      WIFI_PASSWORD);

  unsigned long startMs = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - startMs) < 8000UL) {
    delay(250);
  }
  if (WiFi.status() == WL_CONNECTED) return true;

  // 2. Fallback to .env WIFI_SSID (WPA2-PSK)
  if (strlen(CONFIG_WIFI_SSID) > 0) {
    WiFi.disconnect(true);
    delay(100);
    WiFi.begin(CONFIG_WIFI_SSID, CONFIG_WIFI_PASSWORD);
    startMs = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - startMs) < 8000UL) {
      delay(250);
    }
  }
  return WiFi.status() == WL_CONNECTED;
}

bool fetchLiveAqiData() {
  lastFetchError = "";
  if (strlen(CONFIG_MOENV_API_KEY) == 0) {
    lastFetchError = "未設 MOENV_API_KEY";
    Serial.println(lastFetchError);
    return false;
  }
  if (!connectWiFi()) {
    lastFetchError = "WiFi連線失敗";
    Serial.println(lastFetchError);
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(15);
  HTTPClient http;
  http.useHTTP10(true);
  http.setTimeout(15000);

  String url = "https://data.moenv.gov.tw/api/v2/aqx_p_432?api_key=" +
               String(CONFIG_MOENV_API_KEY) +
               "&limit=100&sort=ImportDate%20desc&format=JSON";

  if (!http.begin(client, url)) {
    lastFetchError = "HTTP連線失敗";
    Serial.println(lastFetchError);
    return false;
  }

  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    lastFetchError = "HTTP錯誤: " + String(code);
    Serial.println(lastFetchError);
    http.end();
    return false;
  }

  // MOENV aqx_p_432 v2 returns a root JSON array: [ { ... }, ... ]
  JsonDocument filter;
  JsonObject recFilter = filter.add<JsonObject>();
  recFilter["sitename"]    = true;
  recFilter["county"]      = true;
  recFilter["status"]      = true;
  recFilter["co"]          = true;
  recFilter["pm2.5"]       = true;
  recFilter["o3"]          = true;
  recFilter["no2"]         = true;
  recFilter["aqi"]         = true;
  recFilter["publishtime"] = true;

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
  http.end();
  if (err) {
    lastFetchError = "JSON: " + String(err.c_str());
    Serial.println(lastFetchError);
    return false;
  }

  JsonArray records = doc.as<JsonArray>();
  if (records.isNull() || records.size() == 0) {
    lastFetchError = "API無測站資料";
    Serial.println(lastFetchError);
    return false;
  }

  String prevSite = (currentStationIdx >= 0 && currentStationIdx < stationCount)
                        ? String(stations[currentStationIdx].sitename)
                        : "";

  int count = 0;
  for (JsonObject obj : records) {
    if (count >= MAX_STATIONS) break;
    copyJsonField(stations[count].sitename, sizeof(stations[count].sitename), obj["sitename"], "未知");
    copyJsonField(stations[count].county, sizeof(stations[count].county), obj["county"], "未知");
    copyJsonField(stations[count].status, sizeof(stations[count].status), obj["status"], "無資料");
    copyJsonField(stations[count].co, sizeof(stations[count].co), obj["co"], "-");
    copyJsonField(stations[count].pm25, sizeof(stations[count].pm25), obj["pm2.5"], "-");
    copyJsonField(stations[count].o3, sizeof(stations[count].o3), obj["o3"], "-");
    copyJsonField(stations[count].no2, sizeof(stations[count].no2), obj["no2"], "-");
    copyJsonField(stations[count].aqi, sizeof(stations[count].aqi), obj["aqi"], "-");
    copyJsonField(stations[count].publishtime, sizeof(stations[count].publishtime), obj["publishtime"], "");
    count++;
  }

  if (count > 0) {
    stationCount = count;
    rebuildCountyIndex();
    currentStationIdx = 0;
    if (prevSite.length() > 0) {
      for (int i = 0; i < stationCount; i++) {
        if (prevSite == stations[i].sitename) {
          currentStationIdx = i;
          break;
        }
      }
    }
    selectedCountyIdx = findCountyIndexOfStation(currentStationIdx);
    isLiveData = true;
    return true;
  }
  return false;
}

// ============================================================
// 7. UI Drawing Helpers
// ============================================================
void drawButton(int16_t x, int16_t y, int16_t w, int16_t h, const String& label,
                uint16_t bgColor = COL_BTN, uint16_t borderColor = COL_BTN_BORDER,
                uint16_t textColor = COL_TEXT) {
  tft.fillRoundRect(x, y, w, h, 5, bgColor);
  tft.drawRoundRect(x, y, w, h, 5, borderColor);
  drawUtf8Centered16(x + w / 2, y + (h - 16) / 2, label, textColor, 1);
}

void showToast(const String& msg, uint16_t color = COL_ACCENT) {
  tft.fillRoundRect(24, 96, 272, 48, 8, COL_CARD_ALT);
  tft.drawRoundRect(24, 96, 272, 48, 8, color);
  drawUtf8Centered16(160, 112, fitUtf8Width(msg, 256), COL_TEXT, 1);
}

void drawMetricCard(int16_t x, int16_t y, int16_t w, int16_t h,
                    const char* label, const char* value, const char* unit,
                    uint16_t accentColor) {
  tft.fillRoundRect(x, y, w, h, 6, COL_CARD);
  tft.drawRoundRect(x, y, w, h, 6, COL_BORDER);
  tft.fillRoundRect(x + 1, y + 6, 4, h - 12, 2, accentColor);

  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(COL_MUTED, COL_CARD);
  tft.drawString(label, x + 12, y + 6, 2);

  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(COL_MUTED, COL_CARD);
  tft.drawString(unit, x + w - 8, y + 6, 1);

  tft.setTextDatum(BL_DATUM);
  tft.setTextColor(COL_TEXT, COL_CARD);
  tft.drawString(value, x + 14, y + h - 5, 4);
}

// ============================================================
// 8. Screen Renderers
// ============================================================
void renderDetailScreen() {
  const AqiStation& st = stations[currentStationIdx];
  uint16_t stColor = statusToColor(st.status);
  updateStatusLed(st.status);

  tft.fillScreen(COL_BG);

  // Header bar (0..32)
  tft.fillRect(0, 0, SCREEN_W, 32, COL_HEADER);
  tft.drawFastHLine(0, 32, SCREEN_W, COL_BORDER);
  drawButton(4, 3, 64, 26, "選單");

  tft.fillCircle(82, 16, 4, isLiveData ? COL_GOOD : COL_ACCENT);
  drawUtf8Text16(92, 8, "全台 AQI 指標", COL_TEXT, 1);

  drawButton(252, 3, 64, 26, "更新");

  // Station Banner Card (38..92)
  tft.fillRoundRect(8, 38, 304, 54, 7, COL_CARD);
  tft.drawRoundRect(8, 38, 304, 54, 7, COL_BORDER);

  // County + Sitename on left
  drawUtf8Text16(18, 42, String(st.county), COL_MUTED, 1);
  String siteStr(st.sitename);
  if (getUtf8Width16(siteStr, 2) <= 136) {
    drawUtf8Text16(18, 58, siteStr, COL_TEXT, 2);
  } else {
    drawUtf8Text16(18, 64, fitUtf8Width(siteStr, 136, 1), COL_TEXT, 1);
  }

  // Status Pill on right (x: 162..304)
  tft.fillRoundRect(162, 43, 142, 44, 6, stColor);
  uint16_t pillTextCol = (statusSeverity(st.status) <= 2) ? TFT_BLACK : TFT_WHITE;
  String statusFit = fitUtf8Width(String(st.status), 134, 1);
  drawUtf8Centered16(233, 47, statusFit, pillTextCol, 1);

  String aqiLine = "AQI: " + String(st.aqi);
  drawUtf8Centered16(233, 66, aqiLine, pillTextCol, 1);

  // 2x2 Pollutant Grid (98..204)
  drawMetricCard(8,   98,  148, 50, "PM2.5", st.pm25, "ug/m3", 0x3DFF);
  drawMetricCard(164, 98,  148, 50, "CO",    st.co,   "ppm",   0x2E97);
  drawMetricCard(8,   152, 148, 50, "O3",    st.o3,   "ppb",   0xFE62);
  drawMetricCard(164, 152, 148, 50, "NO2",   st.no2,  "ppb",   0xFC87);

  // Bottom Navigation Bar (210..240)
  tft.fillRect(0, 210, SCREEN_W, 30, COL_HEADER);
  tft.drawFastHLine(0, 210, SCREEN_W, COL_BORDER);
  drawButton(4, 212, 86, 26, "< 上一站");

  String midLabel = String(currentStationIdx + 1) + "/" + String(stationCount) + " 測站";
  drawButton(96, 212, 128, 26, midLabel, COL_CARD_ALT, COL_BORDER, COL_ACCENT);

  drawButton(230, 212, 86, 26, "下一站 >");
}

void renderCountyMenuScreen() {
  tft.fillScreen(COL_BG);

  // Header
  tft.fillRect(0, 0, SCREEN_W, 32, COL_HEADER);
  tft.drawFastHLine(0, 32, SCREEN_W, COL_BORDER);
  drawButton(4, 3, 64, 26, "返回");
  drawUtf8Centered16(184, 8, "選擇縣市 (" + String(countyCount) + ")", COL_TEXT, 1);

  int totalPages = (countyCount + COUNTIES_PER_PAGE - 1) / COUNTIES_PER_PAGE;
  if (countyMenuPage >= totalPages) countyMenuPage = 0;

  int startIdx = countyMenuPage * COUNTIES_PER_PAGE;
  for (int slot = 0; slot < COUNTIES_PER_PAGE; slot++) {
    int cIdx = startIdx + slot;
    if (cIdx >= countyCount) break;

    int col = slot % 3;
    int row = slot / 3;
    int16_t bx = 8 + col * 103;
    int16_t by = 38 + row * 42;
    int16_t bw = 98;
    int16_t bh = 37;

    bool isSel = (cIdx == selectedCountyIdx);
    uint16_t bg = isSel ? COL_CARD_ALT : COL_CARD;
    uint16_t bd = isSel ? COL_ACCENT : COL_BORDER;

    tft.fillRoundRect(bx, by, bw, bh, 5, bg);
    tft.drawRoundRect(bx, by, bw, bh, 5, bd);
    tft.fillCircle(bx + 12, by + bh / 2, 5, countyWorstColor(cIdx));
    drawUtf8Text16(bx + 24, by + (bh - 16) / 2, String(counties[cIdx]), COL_TEXT, 1);
  }

  // Bottom Pagination
  tft.fillRect(0, 210, SCREEN_W, 30, COL_HEADER);
  tft.drawFastHLine(0, 210, SCREEN_W, COL_BORDER);
  drawButton(4, 212, 92, 26, "< 上一頁");
  drawUtf8Centered16(160, 217, "第 " + String(countyMenuPage + 1) + "/" + String(totalPages) + " 頁", COL_MUTED, 1);
  drawButton(224, 212, 92, 26, "下一頁 >");
}

void renderStationMenuScreen() {
  buildStationsForCounty(selectedCountyIdx);
  tft.fillScreen(COL_BG);

  // Header
  tft.fillRect(0, 0, SCREEN_W, 32, COL_HEADER);
  tft.drawFastHLine(0, 32, SCREEN_W, COL_BORDER);
  drawButton(4, 3, 64, 26, "縣市");
  drawUtf8Centered16(160, 8, String(counties[selectedCountyIdx]) + " 測站", COL_TEXT, 1);
  drawButton(252, 3, 64, 26, "返回");

  int totalPages = max(1, (countyStationCount + STATIONS_PER_PAGE - 1) / STATIONS_PER_PAGE);
  if (stationMenuPage >= totalPages) stationMenuPage = 0;

  int startIdx = stationMenuPage * STATIONS_PER_PAGE;
  for (int slot = 0; slot < STATIONS_PER_PAGE; slot++) {
    int listIdx = startIdx + slot;
    if (listIdx >= countyStationCount) break;

    int sIdx = countyStationIndices[listIdx];
    const AqiStation& st = stations[sIdx];

    int col = slot % 2;
    int row = slot / 2;
    int16_t bx = 8 + col * 156;
    int16_t by = 38 + row * 42;
    int16_t bw = 148;
    int16_t bh = 37;

    bool isSel = (sIdx == currentStationIdx);
    uint16_t bg = isSel ? COL_CARD_ALT : COL_CARD;
    uint16_t bd = isSel ? COL_ACCENT : COL_BORDER;

    tft.fillRoundRect(bx, by, bw, bh, 5, bg);
    tft.drawRoundRect(bx, by, bw, bh, 5, bd);
    tft.fillCircle(bx + 12, by + bh / 2, 5, statusToColor(st.status));

    String siteFit = fitUtf8Width(String(st.sitename), 76, 1);
    drawUtf8Text16(bx + 22, by + (bh - 16) / 2, siteFit, COL_TEXT, 1);

    tft.setTextDatum(MR_DATUM);
    tft.setTextColor(COL_MUTED, bg);
    tft.drawString("PM " + String(st.pm25), bx + bw - 6, by + bh / 2, 2);
  }

  // Bottom Pagination
  tft.fillRect(0, 210, SCREEN_W, 30, COL_HEADER);
  tft.drawFastHLine(0, 210, SCREEN_W, COL_BORDER);
  drawButton(4, 212, 92, 26, "< 上一頁");
  drawUtf8Centered16(160, 217, "第 " + String(stationMenuPage + 1) + "/" + String(totalPages) + " 頁", COL_MUTED, 1);
  drawButton(224, 212, 92, 26, "下一頁 >");
}

void renderCurrentScreen() {
  switch (currentScreen) {
    case ScreenMode::DETAIL:
      renderDetailScreen();
      break;
    case ScreenMode::COUNTY_MENU:
      renderCountyMenuScreen();
      break;
    case ScreenMode::STATION_MENU:
      renderStationMenuScreen();
      break;
  }
}

// ============================================================
// 9. Touch Handlers
// ============================================================
void handleDetailTouch(int tx, int ty) {
  // Top-left: [選單]
  if (ty <= 34 && tx <= 75) {
    selectedCountyIdx = findCountyIndexOfStation(currentStationIdx);
    countyMenuPage = selectedCountyIdx / COUNTIES_PER_PAGE;
    currentScreen = ScreenMode::COUNTY_MENU;
    renderCurrentScreen();
    return;
  }

  // Top-right: [更新]
  if (ty <= 34 && tx >= 245) {
    if (strlen(CONFIG_MOENV_API_KEY) == 0) {
      showToast("離線資料模式 (未設API金鑰)");
      delay(900);
      renderCurrentScreen();
      return;
    }
    showToast("連線更新全台 AQI 資料中...");
    bool ok = fetchLiveAqiData();
    lastRefreshMs = millis();
    if (!ok) {
      showToast(lastFetchError.length() > 0 ? lastFetchError : "更新失敗", COL_UNHEALTHY);
      delay(2000);
    }
    renderCurrentScreen();
    return;
  }

  // Bottom bar (208..240)
  if (ty >= 208) {
    if (tx < 94) {
      currentStationIdx = (currentStationIdx - 1 + stationCount) % stationCount;
      selectedCountyIdx = findCountyIndexOfStation(currentStationIdx);
      renderCurrentScreen();
    } else if (tx > 226) {
      currentStationIdx = (currentStationIdx + 1) % stationCount;
      selectedCountyIdx = findCountyIndexOfStation(currentStationIdx);
      renderCurrentScreen();
    } else {
      selectedCountyIdx = findCountyIndexOfStation(currentStationIdx);
      stationMenuPage = 0;
      currentScreen = ScreenMode::STATION_MENU;
      renderCurrentScreen();
    }
    return;
  }
}

void handleCountyMenuTouch(int tx, int ty) {
  // Top-left: [返回]
  if (ty <= 34 && tx <= 75) {
    currentScreen = ScreenMode::DETAIL;
    renderCurrentScreen();
    return;
  }

  int totalPages = (countyCount + COUNTIES_PER_PAGE - 1) / COUNTIES_PER_PAGE;

  // Bottom pagination
  if (ty >= 208) {
    if (tx < 105) {
      countyMenuPage = (countyMenuPage - 1 + totalPages) % totalPages;
      renderCurrentScreen();
    } else if (tx > 215) {
      countyMenuPage = (countyMenuPage + 1) % totalPages;
      renderCurrentScreen();
    }
    return;
  }

  // 3x4 Grid
  if (ty >= 36 && ty <= 204) {
    int col = (tx - 8) / 103;
    int row = (ty - 38) / 42;
    if (col >= 0 && col < 3 && row >= 0 && row < 4) {
      int cIdx = countyMenuPage * COUNTIES_PER_PAGE + row * 3 + col;
      if (cIdx < countyCount) {
        selectedCountyIdx = cIdx;
        stationMenuPage = 0;
        currentScreen = ScreenMode::STATION_MENU;
        renderCurrentScreen();
      }
    }
  }
}

void handleStationMenuTouch(int tx, int ty) {
  // Top-left: [縣市]
  if (ty <= 34 && tx <= 75) {
    countyMenuPage = selectedCountyIdx / COUNTIES_PER_PAGE;
    currentScreen = ScreenMode::COUNTY_MENU;
    renderCurrentScreen();
    return;
  }

  // Top-right: [返回]
  if (ty <= 34 && tx >= 245) {
    currentScreen = ScreenMode::DETAIL;
    renderCurrentScreen();
    return;
  }

  int totalPages = max(1, (countyStationCount + STATIONS_PER_PAGE - 1) / STATIONS_PER_PAGE);

  // Bottom pagination
  if (ty >= 208) {
    if (tx < 105) {
      stationMenuPage = (stationMenuPage - 1 + totalPages) % totalPages;
      renderCurrentScreen();
    } else if (tx > 215) {
      stationMenuPage = (stationMenuPage + 1) % totalPages;
      renderCurrentScreen();
    }
    return;
  }

  // 2x4 Grid
  if (ty >= 36 && ty <= 204) {
    int col = (tx - 8) / 156;
    int row = (ty - 38) / 42;
    if (col >= 0 && col < 2 && row >= 0 && row < 4) {
      int listIdx = stationMenuPage * STATIONS_PER_PAGE + row * 2 + col;
      if (listIdx < countyStationCount) {
        currentStationIdx = countyStationIndices[listIdx];
        currentScreen = ScreenMode::DETAIL;
        renderCurrentScreen();
      }
    }
  }
}

// ============================================================
// 10. Setup & Loop
// ============================================================
void setup() {
  Serial.begin(115200);

  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);
  pinMode(CYD_LED_RED, OUTPUT);
  pinMode(CYD_LED_GREEN, OUTPUT);
  pinMode(CYD_LED_BLUE, OUTPUT);
  setRgbLed(false, false, false);

  tft.init();
  tft.setRotation(1);
  tft.invertDisplay(true);

  touchSPI.begin(XPT2046_CLK, XPT2046_MISO, XPT2046_MOSI, XPT2046_CS);
  ts.begin(touchSPI);
  ts.setRotation(1);

  loadEmbeddedStations();
  selectedCountyIdx = findCountyIndexOfStation(currentStationIdx);

  if (strlen(CONFIG_MOENV_API_KEY) > 0) {
    tft.fillScreen(COL_BG);
    showToast("正在取得即時全台 AQI 資料...");
    fetchLiveAqiData();
  }

  lastRefreshMs = millis();
  renderCurrentScreen();
}

void loop() {
  unsigned long nowMs = millis();

  if (strlen(CONFIG_MOENV_API_KEY) > 0 && (nowMs - lastRefreshMs >= AUTO_REFRESH_MS)) {
    lastRefreshMs = nowMs;
    if (fetchLiveAqiData() && currentScreen == ScreenMode::DETAIL) {
      renderCurrentScreen();
    }
  }

  if (ts.tirqTouched() && ts.touched() && (nowMs - lastTouchMs >= TOUCH_DEBOUNCE_MS)) {
    lastTouchMs = nowMs;
    TS_Point p = ts.getPoint();
    int tx = constrain(map(p.x, TS_MIN_X, TS_MAX_X, 0, SCREEN_W), 0, SCREEN_W - 1);
    int ty = constrain(map(p.y, TS_MIN_Y, TS_MAX_Y, 0, SCREEN_H), 0, SCREEN_H - 1);

    switch (currentScreen) {
      case ScreenMode::DETAIL:
        handleDetailTouch(tx, ty);
        break;
      case ScreenMode::COUNTY_MENU:
        handleCountyMenuTouch(tx, ty);
        break;
      case ScreenMode::STATION_MENU:
        handleStationMenuTouch(tx, ty);
        break;
    }
  }
}
