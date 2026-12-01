#include <Arduino.h>
#include <ArduinoJson.h>
#include <DHT.h>
#include <HTTPClient.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <XPT2046_Touchscreen.h>

#include "tc_font16.h"

// ============================================================
// 1. Wi-Fi、ntfy 訂閱/推播 與硬體設定區
// ============================================================
const char* WIFI_SSID     = "802.1x_MCU";
const char* WIFI_USERNAME = "mcugust";
const char* WIFI_PASSWORD = "mcu18226";

// ntfy 伺服器與主題設定
// - NTFY_SUB_TOPIC: CYD 訂閱接收文字指令與看板訊息的主題（手機/電腦腳本往這發）
// - NTFY_PUB_TOPIC: CYD 回傳溫濕度或系統狀態的主題
const char* NTFY_HOST      = "ntfy.sh";
const uint16_t NTFY_PORT   = 443;
const char* NTFY_SUB_TOPIC = "mcu_jackiewin";
const char* NTFY_PUB_TOPIC = "mcu_jackiewin";

// CYD (ESP32-2432S028R) DHT11 腳位（接於 CN1 擴充座 GPIO 22）
#define DHT_PIN  22
#define DHT_TYPE DHT11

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
#define BOOT_BTN_PIN 0

constexpr unsigned long SENSOR_INTERVAL_MS    = 5000;   // 每 5 秒更新一次 DHT11 顯示
constexpr unsigned long NTFY_PUSH_INTERVAL_MS = 60000;  // 每 60 秒自動推播一次溫濕度至 ntfy
constexpr unsigned long STREAM_TIMEOUT_MS     = 90000;  // 90 秒沒收到 keepalive/資料則重連
constexpr unsigned long RECONNECT_BACKOFF_MS  = 5000;   // 斷線重連間隔

// ============================================================
// 2. 硬體物件與全域狀態
// ============================================================
TFT_eSPI tft = TFT_eSPI();
SPIClass touchSPI = SPIClass(VSPI);
XPT2046_Touchscreen ts(XPT2046_CS, XPT2046_IRQ);
DHT dht(DHT_PIN, DHT_TYPE);

WiFiClientSecure streamClient;
String streamLineBuf;
bool streamConnected             = false;
unsigned long lastStreamActiveMs = 0;
unsigned long lastReconnectTryMs = 0;
String lastMsgId                 = "";

float latestTemp = NAN;
float latestHum  = NAN;
bool sensorValid = false;

uint32_t rxCount             = 0;
uint32_t txCount             = 0;
unsigned long lastReadMs     = 0;
unsigned long lastNtfyPushMs = 0;
unsigned long lastTouchMs    = 0;
bool firstPushDone           = false;

String currentTitle   = "CYD 桌面資訊看板";
String currentMessage = "等待 ntfy 訊息中...\n請從手機或電腦發送文字或指令至：\nntfy.sh/" + String(NTFY_SUB_TOPIC);
int currentPriority   = 3;

constexpr int MAX_MSG_LINES = 60;
constexpr int VISIBLE_LINES = 6;
String wrappedLines[MAX_MSG_LINES];
int totalLines   = 0;
int scrollOffset = 0;

bool touchActive      = false;
bool touchMoved       = false;
int touchStartY       = 0;
int lastDragY         = 0;
int touchLastX        = 0;
int touchLastY        = 0;

// ============================================================
// 3. 板載 RGB LED 與背光控制 (CYD RGB LED 為低電位點亮 Active LOW)
// ============================================================
void setRgbLed(bool r, bool g, bool b) {
  digitalWrite(CYD_LED_RED, r ? LOW : HIGH);
  digitalWrite(CYD_LED_GREEN, g ? LOW : HIGH);
  digitalWrite(CYD_LED_BLUE, b ? LOW : HIGH);
}

void blinkAlertLed(int times = 3) {
  for (int i = 0; i < times; i++) {
    setRgbLed(true, false, false);
    delay(120);
    setRgbLed(false, false, false);
    delay(100);
  }
}

void setBacklightPercent(int pct) {
  pct = constrain(pct, 0, 100);
  int pwmVal = map(pct, 0, 100, 0, 255);
  analogWrite(TFT_BL, pwmVal);
}

// ============================================================
// 4. UI 繪製函式 (320x240 橫向排版)
// ============================================================
uint16_t priorityToColor(int priority) {
  switch (priority) {
    case 5: return TFT_RED;      // urgent
    case 4: return 0xFD20;       // high (orange)
    case 2:
    case 1: return TFT_SILVER;   // low / min
    default: return TFT_CYAN;    // default (3)
  }
}

void drawHeader() {
  tft.fillRect(0, 0, 320, 30, 0x03EF);

  // 連線狀態指示燈 (綠=串流中, 黃=WiFi已連未串流, 紅=斷線)
  uint16_t dotColor = TFT_RED;
  if (WiFi.status() == WL_CONNECTED) {
    dotColor = streamConnected ? TFT_GREEN : TFT_YELLOW;
  }
  tft.fillCircle(14, 15, 6, dotColor);
  tft.drawCircle(14, 15, 6, TFT_WHITE);

  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(TFT_WHITE, 0x03EF);
  tft.drawString("CYD ntfy Board", 26, 15, 2);

  // 右側顯示即時溫濕度
  tft.setTextDatum(MR_DATUM);
  if (sensorValid) {
    String envStr = String(latestTemp, 1) + "C " + String(latestHum, 0) + "%";
    tft.drawString(envStr, 312, 15, 2);
  } else {
    tft.drawString("NO DHT", 312, 15, 2);
  }
}

void drawSubBar() {
  tft.fillRect(0, 30, 320, 22, TFT_BLACK);
  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString("Sub: " + String(NTFY_SUB_TOPIC), 8, 41, 2);

  tft.setTextDatum(MR_DATUM);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.drawString("Rx:" + String(rxCount), 312, 41, 2);
}

void drawBottomStatus(const String& text, uint16_t color = TFT_LIGHTGREY) {
  tft.fillRect(0, 214, 320, 26, 0x10A2);
  tft.drawFastHLine(0, 214, 320, TFT_DARKGREY);
  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(color, 0x10A2);
  tft.drawString(text.substring(0, 42), 8, 227, 2);
}

// 依 UTF-8 編碼取出下一個完整字元與 Unicode 碼點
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

// 二分搜尋繁體中文點陣字型索引 (-1 表示查無此字)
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

int getUtf8Width16(const String& s) {
  int w = 0;
  size_t idx = 0;
  uint32_t cp = 0;
  while (idx < s.length()) {
    nextUtf8Char(s, idx, cp);
    if (cp == '\r' || cp == '\n') continue;
    w += (cp >= 0x20 && cp <= 0x7E) ? 8 : 16;
  }
  return w;
}

void drawUtf8Line16(int16_t x, int16_t y, const String& s, uint16_t color) {
  int16_t curX = x;
  size_t idx = 0;
  uint32_t cp = 0;
  while (idx < s.length()) {
    nextUtf8Char(s, idx, cp);
    if (cp == '\r' || cp == '\n') continue;

    if (cp >= 0x20 && cp <= 0x7E) {
      tft.drawBitmap(curX, y, TC_ASCII_8X16[cp - 0x20], 8, 16, color);
      curX += 8;
    } else if (cp <= 0xFFFF) {
      int gIdx = findCjkGlyphIndex((uint16_t)cp);
      if (gIdx >= 0) {
        tft.drawBitmap(curX, y, TC_CJK_BITMAPS[gIdx], 16, 16, color);
      } else {
        tft.drawRect(curX + 2, y + 2, 12, 12, color); // 缺字框提示
      }
      curX += 16;
    } else {
      curX += 16; // 4-byte emoji 保留空位
    }
  }
}

// 依像素寬度截斷 UTF-8 字串
String fitUtf8Width(const String& s, int maxWidthPx) {
  String out = "";
  size_t idx = 0;
  uint32_t cp = 0;
  while (idx < s.length()) {
    String ch = nextUtf8Char(s, idx, cp);
    if (cp == '\r' || cp == '\n') continue;
    if (getUtf8Width16(out + ch) > maxWidthPx) {
      break;
    }
    out += ch;
  }
  return out;
}

constexpr int CARD_X = 8;
constexpr int CARD_Y = 54;
constexpr int CARD_W = 304;
constexpr int CARD_H = 154;
constexpr uint16_t CARD_BG = 0x18E3;

void wrapMessageIntoLines(const String& msg, int maxWidthPx) {
  totalLines   = 0;
  scrollOffset = 0;

  String line = "";
  size_t idx  = 0;
  uint32_t cp = 0;
  while (idx < msg.length() && totalLines < MAX_MSG_LINES) {
    String ch = nextUtf8Char(msg, idx, cp);
    if (cp == '\r') continue;

    if (cp == '\n') {
      wrappedLines[totalLines++] = line;
      line = "";
    } else if (getUtf8Width16(line + ch) > maxWidthPx) {
      wrappedLines[totalLines++] = line;
      line = ch;
    } else {
      line += ch;
    }
  }
  if ((line.length() > 0 || totalLines == 0) && totalLines < MAX_MSG_LINES) {
    wrappedLines[totalLines++] = line;
  }
}

void redrawCardBody() {
  uint16_t accent = priorityToColor(currentPriority);

  // 局部重繪卡片內容區，避免標題與邊框閃爍
  tft.fillRect(CARD_X + 4, CARD_Y + 31, CARD_W - 8, CARD_H - 35, CARD_BG);

  int cursorY          = CARD_Y + 34;
  const int lineHeight = 20;
  for (int i = 0; i < VISIBLE_LINES; i++) {
    int lineIdx = scrollOffset + i;
    if (lineIdx >= totalLines) break;
    drawUtf8Line16(CARD_X + 10, cursorY, wrappedLines[lineIdx], TFT_WHITE);
    cursorY += lineHeight;
  }

  // 右側捲軸與頁碼提示 (超過 6 行時顯示)
  tft.fillRect(CARD_X + CARD_W - 56, CARD_Y + 6, 50, 20, CARD_BG);
  if (totalLines > VISIBLE_LINES) {
    int maxScroll = totalLines - VISIBLE_LINES;
    const int trackX = CARD_X + CARD_W - 9;
    const int trackY = CARD_Y + 34;
    const int trackH = CARD_H - 42;
    tft.fillRect(trackX, trackY, 4, trackH, 0x2945);

    int thumbH = max(16, (trackH * VISIBLE_LINES) / totalLines);
    int thumbY = trackY + ((trackH - thumbH) * scrollOffset) / maxScroll;
    tft.fillRect(trackX, thumbY, 4, thumbH, accent);

    tft.setTextDatum(MR_DATUM);
    tft.setTextColor(TFT_SILVER, CARD_BG);
    String pageStr = String(scrollOffset + 1) + "/" + String(totalLines);
    tft.drawString(pageStr, CARD_X + CARD_W - 8, CARD_Y + 16, 1);
  }
}

bool scrollCardBy(int delta) {
  int maxScroll = max(0, totalLines - VISIBLE_LINES);
  int next = constrain(scrollOffset + delta, 0, maxScroll);
  if (next == scrollOffset) return false;
  scrollOffset = next;
  redrawCardBody();
  return true;
}

// 自動換行繪製訊息卡片內容 (支援繁體中文 UTF-8、\n、捲動與捲軸)
void drawMessageCard(const String& title, const String& msg, int priority) {
  currentTitle    = title;
  currentMessage  = msg;
  currentPriority = priority;

  uint16_t accent = priorityToColor(priority);
  // 預留右側 14px 給捲軸，左側留 10px
  const int maxTextWidthPx = CARD_W - 26;

  wrapMessageIntoLines(msg, maxTextWidthPx);

  tft.fillRoundRect(CARD_X, CARD_Y, CARD_W, CARD_H, 8, CARD_BG);
  tft.drawRoundRect(CARD_X, CARD_Y, CARD_W, CARD_H, 8, accent);

  // 標題列 (16px 繁體中文 + ASCII，右側預留空間給行數指示)
  int titleMaxPx = (totalLines > VISIBLE_LINES) ? (CARD_W - 68) : (CARD_W - 20);
  String displayTitle = title.length() > 0 ? title : "遠端訊息";
  drawUtf8Line16(CARD_X + 10, CARD_Y + 7, fitUtf8Width(displayTitle, titleMaxPx), accent);

  tft.drawFastHLine(CARD_X + 8, CARD_Y + 28, CARD_W - 16, TFT_DARKGREY);

  redrawCardBody();
}

void drawInitialUI() {
  tft.fillScreen(TFT_BLACK);
  drawHeader();
  drawSubBar();
  drawMessageCard(currentTitle, currentMessage, currentPriority);
  drawBottomStatus("Booting... Touch/BOOT to Push Status");
}

// ============================================================
// 5. Wi-Fi 與 DHT11
// ============================================================
void connectWiFi() {
  drawBottomStatus("Connecting WiFi: " + String(WIFI_SSID), TFT_YELLOW);
  Serial.printf("[WiFi] Connecting to %s", WIFI_SSID);

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(
    WIFI_SSID,
    WPA2_AUTH_PEAP,
    WIFI_USERNAME,
    WIFI_USERNAME,
    WIFI_PASSWORD
  );

  int retry = 0;
  while (WiFi.status() != WL_CONNECTED && retry < 30) {
    delay(500);
    Serial.print(".");
    retry++;
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    String ip = WiFi.localIP().toString();
    Serial.printf("[WiFi] Connected! IP: %s\n", ip.c_str());
    drawBottomStatus("WiFi OK (" + ip + ")", TFT_GREEN);
  } else {
    Serial.println("[WiFi] Connection failed!");
    drawBottomStatus("WiFi Failed! Check 802.1x", TFT_RED);
  }
  drawHeader();
}

void readDHT11() {
  float h = dht.readHumidity();
  float t = dht.readTemperature();

  if (isnan(h) || isnan(t)) {
    sensorValid = false;
  } else {
    sensorValid = true;
    latestTemp  = t;
    latestHum   = h;
  }
  drawHeader();
}

// ============================================================
// 6. ntfy 主動推播 (發送前暫停串流以節省 ESP32 TLS Heap)
// ============================================================
void stopNtfyStream() {
  if (streamClient.connected()) {
    streamClient.stop();
  }
  streamConnected = false;
  streamLineBuf   = "";
}

bool sendNtfy(const String& title, const String& message, const String& priority = "default", const String& tags = "computer") {
  if (WiFi.status() != WL_CONNECTED) {
    drawBottomStatus("Send Failed: No WiFi", TFT_RED);
    return false;
  }

  // 釋放串流 TLS 記憶體後再建立短連線 POST
  bool wasStreaming = streamConnected;
  stopNtfyStream();
  drawHeader();
  drawBottomStatus("Sending to " + String(NTFY_PUB_TOPIC) + "...", TFT_YELLOW);

  WiFiClientSecure pubClient;
  pubClient.setInsecure();

  HTTPClient http;
  String fullUrl = "https://" + String(NTFY_HOST) + "/" + String(NTFY_PUB_TOPIC);

  if (!http.begin(pubClient, fullUrl)) {
    drawBottomStatus("HTTP Begin Failed", TFT_RED);
    return false;
  }

  http.addHeader("Content-Type", "text/plain; charset=utf-8");
  http.addHeader("Title", title);
  http.addHeader("Priority", priority);
  http.addHeader("Tags", tags);

  int httpCode = http.POST(message);
  http.end();

  bool ok = (httpCode >= 200 && httpCode < 300);
  if (ok) {
    txCount++;
    Serial.printf("[ntfy-pub] Sent OK (#%lu)\n", (unsigned long)txCount);
    drawBottomStatus("Pushed OK (#" + String(txCount) + ")", TFT_GREEN);
  } else {
    Serial.printf("[ntfy-pub] Error HTTP %d\n", httpCode);
    drawBottomStatus("Push Error: HTTP " + String(httpCode), TFT_RED);
  }

  if (wasStreaming) {
    lastReconnectTryMs = 0; // 觸發 loop() 立即重連串流
  }
  return ok;
}

void pushTempHumidity(bool isManual) {
  if (!sensorValid) {
    if (isManual) {
      drawBottomStatus("DHT11 Error! Check GPIO 22", TFT_RED);
      sendNtfy("CYD 感測器異常", "無法讀取 DHT11 溫濕度，請檢查 GPIO 22 接線。", "high", "warning");
    }
    return;
  }

  String title    = isManual ? "CYD 即時溫濕度回報" : "CYD 定時溫濕度監測";
  String msg      = "溫度：" + String(latestTemp, 1) + " °C\n" +
                    "濕度：" + String(latestHum, 1) + " %\n" +
                    "裝置 IP：" + WiFi.localIP().toString();
  String priority = (latestTemp >= 30.0f) ? "high" : "default";
  sendNtfy(title, msg, priority, "thermometer,droplet");
}

void pushBoardStatus(bool isManual) {
  readDHT11();
  String msg = "IP: " + WiFi.localIP().toString() + "\n" +
               "RSSI: " + String(WiFi.RSSI()) + " dBm\n" +
               "Free Heap: " + String(ESP.getFreeHeap() / 1024) + " KB\n" +
               "Rx Count: " + String(rxCount);
  if (sensorValid) {
    msg = "Temp: " + String(latestTemp, 1) + " C\nHum: " + String(latestHum, 1) + " %\n" + msg;
  }
  String title = isManual ? "CYD Manual Status" : "CYD Status Reply";
  sendNtfy(title, msg, "default", "information_source");
}

// ============================================================
// 7. 處理收到的 ntfy 文字指令與看板訊息
// ============================================================
void handleNtfyMessage(const String& title, const String& message, int priority) {
  rxCount++;
  drawSubBar();

  String raw = message;
  raw.trim();
  String upper = raw;
  upper.toUpperCase();

  Serial.printf("[ntfy-sub] #%lu P%d | Title: %s | Msg: %s\n",
                (unsigned long)rxCount, priority, title.c_str(), raw.c_str());

  // ── 1) LED 控制指令 ──
  if (upper == "LED RED") {
    setRgbLed(true, false, false);
    drawBottomStatus("CMD: LED -> RED", TFT_RED);
    return;
  } else if (upper == "LED GREEN") {
    setRgbLed(false, true, false);
    drawBottomStatus("CMD: LED -> GREEN", TFT_GREEN);
    return;
  } else if (upper == "LED BLUE") {
    setRgbLed(false, false, true);
    drawBottomStatus("CMD: LED -> BLUE", TFT_CYAN);
    return;
  } else if (upper == "LED YELLOW") {
    setRgbLed(true, true, false);
    drawBottomStatus("CMD: LED -> YELLOW", TFT_YELLOW);
    return;
  } else if (upper == "LED CYAN") {
    setRgbLed(false, true, true);
    drawBottomStatus("CMD: LED -> CYAN", TFT_CYAN);
    return;
  } else if (upper == "LED WHITE") {
    setRgbLed(true, true, true);
    drawBottomStatus("CMD: LED -> WHITE", TFT_WHITE);
    return;
  } else if (upper == "LED OFF") {
    setRgbLed(false, false, false);
    drawBottomStatus("CMD: LED -> OFF", TFT_LIGHTGREY);
    return;
  }

  // ── 2) 螢幕背光控制指令 ──
  if (upper == "SCREEN OFF") {
    setBacklightPercent(0);
    drawBottomStatus("CMD: SCREEN OFF", TFT_LIGHTGREY);
    return;
  } else if (upper == "SCREEN ON") {
    setBacklightPercent(100);
    drawBottomStatus("CMD: SCREEN ON", TFT_GREEN);
    return;
  } else if (upper.startsWith("BL ")) {
    int pct = upper.substring(3).toInt();
    setBacklightPercent(pct);
    drawBottomStatus("CMD: Backlight " + String(constrain(pct, 0, 100)) + "%", TFT_YELLOW);
    return;
  }

  // ── 3) 清除看板 ──
  if (upper == "CLEAR") {
    drawMessageCard("CYD 桌面資訊看板", "已清除畫面。\n等待新訊息...", 3);
    drawBottomStatus("CMD: Board Cleared", TFT_LIGHTGREY);
    return;
  }

  // ── 4) 狀態回報指令 (反過來回傳至 NTFY_PUB_TOPIC) ──
  if (upper == "TEMP" || upper == "STATUS") {
    drawBottomStatus("CMD: Reporting Status...", TFT_YELLOW);
    pushBoardStatus(false);
    return;
  }

  // ── 5) 緊急警報前綴 "ALERT " 或 Priority 5 ──
  if (upper.startsWith("ALERT ")) {
    String alertText = raw.substring(6);
    drawMessageCard(title.length() ? title : "URGENT ALERT", alertText, 5);
    drawBottomStatus("ALERT Received! (#" + String(rxCount) + ")", TFT_RED);
    blinkAlertLed(3);
    return;
  }

  // ── 6) 一般遠端顯示器文字訊息 ──
  drawMessageCard(title, raw, priority);
  drawBottomStatus("Msg #" + String(rxCount) + " received", priorityToColor(priority));
  if (priority >= 5) {
    blinkAlertLed(3);
  }
}

// ============================================================
// 8. ntfy 持久訂閱串流 (HTTP/1.0 NDJSON Stream，非阻塞)
// ============================================================
bool connectNtfyStream() {
  if (WiFi.status() != WL_CONNECTED) return false;

  stopNtfyStream();
  drawBottomStatus("Subscribing ntfy stream...", TFT_YELLOW);
  drawHeader();

  streamClient.setInsecure();
  streamClient.setTimeout(5000);

  if (!streamClient.connect(NTFY_HOST, NTFY_PORT)) {
    Serial.println("[ntfy-sub] TLS connect failed");
    drawBottomStatus("Stream TLS Connect Failed", TFT_RED);
    return false;
  }

  String path = "/" + String(NTFY_SUB_TOPIC) + "/json";
  if (lastMsgId.length() > 0) {
    path += "?since=" + lastMsgId;
  }

  // 使用 HTTP/1.0 避免 Transfer-Encoding: chunked，取得純 NDJSON 行串流
  streamClient.print(
    "GET " + path + " HTTP/1.0\r\n" +
    "Host: " + String(NTFY_HOST) + "\r\n" +
    "User-Agent: ESP32-CYD-Board/1.0\r\n" +
    "Connection: close\r\n\r\n"
  );

  // 讀取 HTTP 回應標頭
  String statusLine = streamClient.readStringUntil('\n');
  statusLine.trim();
  if (!statusLine.startsWith("HTTP/1.") || statusLine.indexOf("200") < 0) {
    Serial.printf("[ntfy-sub] Bad HTTP status: %s\n", statusLine.c_str());
    drawBottomStatus("Sub HTTP Err: " + statusLine, TFT_RED);
    streamClient.stop();
    return false;
  }

  while (streamClient.connected()) {
    String headerLine = streamClient.readStringUntil('\n');
    if (headerLine == "\r" || headerLine.length() == 0) {
      break;
    }
  }

  streamConnected    = true;
  lastStreamActiveMs = millis();
  streamLineBuf      = "";
  Serial.printf("[ntfy-sub] Subscribed to %s%s\n", NTFY_HOST, path.c_str());
  drawHeader();
  drawBottomStatus("Live: " + String(NTFY_SUB_TOPIC), TFT_GREEN);
  return true;
}

void processStreamLine(const String& jsonLine) {
  if (jsonLine.length() == 0) return;

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, jsonLine);
  if (err) {
    Serial.printf("[ntfy-sub] JSON parse error: %s\n", err.c_str());
    return;
  }

  lastStreamActiveMs = millis();
  String event       = doc["event"] | "";

  if (event == "open") {
    Serial.println("[ntfy-sub] Stream open");
  } else if (event == "keepalive") {
    Serial.println("[ntfy-sub] Keepalive");
  } else if (event == "message") {
    String id      = doc["id"] | "";
    String title   = doc["title"] | "";
    String message = doc["message"] | "";
    int priority   = doc["priority"] | 3;

    if (id.length() > 0) {
      lastMsgId = id;
    }
    // 共用同一主題時，過濾掉 CYD 自己發出的狀態回報，避免自我循環
    if (title.startsWith("CYD ")) {
      Serial.println("[ntfy-sub] Ignored self-sent message");
      return;
    }
    handleNtfyMessage(title, message, priority);
  }
}

void pollNtfyStream() {
  unsigned long now = millis();

  if (WiFi.status() != WL_CONNECTED) {
    if (streamConnected) {
      stopNtfyStream();
      drawHeader();
    }
    if (now - lastReconnectTryMs >= RECONNECT_BACKOFF_MS) {
      lastReconnectTryMs = now;
      connectWiFi();
    }
    return;
  }

  // 檢查是否需要建立或重連串流
  if (!streamConnected || !streamClient.connected()) {
    if (streamConnected) {
      Serial.println("[ntfy-sub] Stream disconnected");
      stopNtfyStream();
      drawHeader();
    }
    if (now - lastReconnectTryMs >= RECONNECT_BACKOFF_MS) {
      lastReconnectTryMs = now;
      connectNtfyStream();
    }
    return;
  }

  // Keepalive 超時偵測
  if (now - lastStreamActiveMs > STREAM_TIMEOUT_MS) {
    Serial.println("[ntfy-sub] Keepalive timeout, reconnecting...");
    stopNtfyStream();
    drawHeader();
    lastReconnectTryMs = 0;
    return;
  }

  // 非阻塞讀取 NDJSON 行
  while (streamClient.available()) {
    char c = (char)streamClient.read();
    if (c == '\n') {
      streamLineBuf.trim();
      processStreamLine(streamLineBuf);
      streamLineBuf = "";
    } else if (c != '\r') {
      if (streamLineBuf.length() < 2048) {
        streamLineBuf += c;
      }
    }
  }
}

// ============================================================
// 9. Setup & Loop
// ============================================================
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n=== ESP32 CYD ntfy Desktop Info Board ===");

  pinMode(BOOT_BTN_PIN, INPUT_PULLUP);
  pinMode(TFT_BL, OUTPUT);
  setBacklightPercent(100);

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

  dht.begin();

  drawInitialUI();
  connectWiFi();
  readDHT11();
  lastReadMs = millis();

  if (WiFi.status() == WL_CONNECTED) {
    if (sensorValid) {
      pushTempHumidity(false);
      firstPushDone  = true;
      lastNtfyPushMs = millis();
    }
    connectNtfyStream();
  }
}

void loop() {
  unsigned long now = millis();

  // 1. 持續非阻塞接收 ntfy 訂閱串流
  pollNtfyStream();

  // 2. 每 5 秒更新一次 DHT11 讀數於頂部狀態列
  if (now - lastReadMs >= SENSOR_INTERVAL_MS) {
    lastReadMs = now;
    readDHT11();

    if (!firstPushDone && WiFi.status() == WL_CONNECTED && sensorValid) {
      pushTempHumidity(false);
      firstPushDone  = true;
      lastNtfyPushMs = now;
    }
  }

  // 3. 每 60 秒定時推播溫濕度至 ntfy
  if (now - lastNtfyPushMs >= NTFY_PUSH_INTERVAL_MS) {
    lastNtfyPushMs = now;
    if (WiFi.status() == WL_CONNECTED) {
      readDHT11();
      pushTempHumidity(false);
    }
  }

  // 4. 觸控操作：
  //    - 卡片內上下滑動 / 點擊上半或下半部 -> 捲動長訊息
  //    - 點擊底部狀態列或按下 BOOT 鍵 -> 立即回傳溫濕度與狀態至 ntfy
  bool touched = ts.tirqTouched() && ts.touched();
  if (touched) {
    TS_Point p = ts.getPoint();
    int tx = constrain(map(p.x, 240, 3800, 0, 320), 0, 319);
    int ty = constrain(map(p.y, 240, 3800, 0, 240), 0, 239);

    if (!touchActive) {
      touchActive = true;
      touchMoved  = false;
      touchStartY = ty;
      lastDragY   = ty;
    } else if (ty >= CARD_Y && ty <= CARD_Y + CARD_H) {
      int dy = ty - lastDragY;
      if (abs(dy) >= 18) {
        touchMoved = true;
        // 手指往上滑 (dy < 0) -> 往下捲看後面內容
        scrollCardBy(dy < 0 ? 1 : -1);
        lastDragY = ty;
      }
    }
    touchLastX = tx;
    touchLastY = ty;
  } else if (touchActive) {
    // 放開手指時若沒有滑動，依點擊位置決定捲動或回傳狀態
    if (!touchMoved) {
      if (touchLastY >= CARD_Y && touchLastY <= CARD_Y + CARD_H) {
        int midY = CARD_Y + CARD_H / 2;
        scrollCardBy(touchLastY < midY ? -2 : 2);
      } else if (touchLastY > CARD_Y + CARD_H && (now - lastTouchMs > 1500)) {
        lastTouchMs    = now;
        lastNtfyPushMs = now;
        pushBoardStatus(true);
      }
    }
    touchActive = false;
  }

  if ((digitalRead(BOOT_BTN_PIN) == LOW) && (now - lastTouchMs > 1500)) {
    lastTouchMs    = now;
    lastNtfyPushMs = now;
    pushBoardStatus(true);
  }

  delay(20);
}
