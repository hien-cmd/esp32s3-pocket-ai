/*
- 1. Records voice from the INTERNAL ES8311 Codec Microphone
- 2. Transcribes voice to a question string using OpenAI Whisper
- 3. Sends the question string directly to ChatGPT as a prompt
- 4. Renders ChatGPT's response on the 2-color GxEPD2_154_D67 e-Paper display
-    - Unicode-aware rendering using U8g2 fonts (supports Vietnamese, Arabic, Hebrew, Cyrillic, Greek, etc.)
-    - Direct U8g2_for_Adafruit_GFX attachment inside GxEPD2 paged loop
-    - Clean UTF-8 byte parsing and script-based font selection
-    - Persistent action footer at the bottom of screens
-    - Long answers are split into pages: swipe up for the next one, down to go back
- 5. Implements Hardware Power Latch (Shutdown via BAT_KEY) with safe render guard
*/

#if !defined(ARDUINO_USB_CDC_ON_BOOT)
 #define ARDUINO_USB_CDC_ON_BOOT 1
#endif

#include <Arduino.h>
#include <algorithm>
#include <vector>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <SPI.h>
#include <ArduinoJson.h>
#include <driver/i2s.h>
#include "esp_check.h"
#include "es8311.h"

// GxEPD2 & U8g2 Fonts Headers
#include <GxEPD2_BW.h>
#include <U8g2_for_Adafruit_GFX.h>
#include <Fonts/FreeMonoBold9pt7b.h>

// ------------------------------------------------------------------
// USER SETUP & CREDENTIALS
// ------------------------------------------------------------------
#ifndef WIFI_SSID
 #define WIFI_SSID "WIFI-SSID"
#endif
#ifndef WIFI_PASSWORD
 #define WIFI_PASSWORD "WIFI-PASSWORD"
#endif
#ifndef OPENAI_API_KEY
 #define OPENAI_API_KEY "OPENAI-API-KEY"
#endif

#define SAMPLE_RATE_HZ     16000
#define MAX_RECORD_SECONDS 8
#define BYTES_PER_SAMPLE   2
#define WAV_HEADER_SIZE    44
static const size_t MAX_PCM_BYTES = (size_t)SAMPLE_RATE_HZ * BYTES_PER_SAMPLE * MAX_RECORD_SECONDS;

// ------------------------------------------------------------------
// HARDWARE PIN MAP (Waveshare ESP32-S3 2-Color Board)
// ------------------------------------------------------------------
#define PIN_BUTTON 0
#define I2C_SDA    47
#define I2C_SCL    48

// Touch panel (FT6336U, on the same I2C bus as the codec)
#define TP_RST     7
#define TP_INT     21
#define TP_ADDR    0x38

// 2-Color E-Paper SPI & Control Pins
#define EPD_DC     10
#define EPD_CS     11
#define EPD_SCK    12
#define EPD_MOSI   13
#define EPD_RST    9
#define EPD_BUSY   8
#define SPI_CLOCK_HZ 4000000

// Power Latch & Battery Pins
#define EPD_PWR    6   // Active-Low E-paper Power (LOW = ON, HIGH = OFF)
#define VBAT_PWR   17  // Keep-alive Power Latch Pin (HIGH = ON)
#define BAT_KEY    18  // Shutdown Button Pin
#define BAT_PIN    4   // ADC Battery Voltage Sense Pin
#define LED_PIN    3   // Status LED (HIGH during refresh, LOW when idle)

// Audio Hardware Mappings
#define I2S_MCK_PIN  14
#define I2S_BCK_PIN  15
#define I2S_LRCK_PIN 38
#define I2S_DOUT_PIN 45
#define I2S_DIN_PIN  16
#define PA_CTRL      46
#define PA_EN        42

#define EXAMPLE_MCLK_MULTIPLE (256)
#define EXAMPLE_MCLK_FREQ_HZ   (SAMPLE_RATE_HZ * EXAMPLE_MCLK_MULTIPLE)
#define EXAMPLE_VOICE_VOLUME   (70)

// ------------------------------------------------------------------
// ANSWER PAGES & SCROLLING
// ------------------------------------------------------------------
#define TEXT_MARGIN_X    6
#define TEXT_FIRST_Y     42   // Baseline of the first line
#define TEXT_LINE_HEIGHT 16
#define LINES_PER_PAGE   9
#define MAX_LINE_CHARS   48
#define FAST_PAGE_TURNS  5    // Fast page turns between full screen flashes. 0 = always do the full flash
#define SWIPE_DISTANCE   40   // How far a finger must move to count as a swipe

enum : uint8_t { KIND_NEUTRAL, KIND_LTR, KIND_RTL, KIND_NUMBER };
struct TextLine { size_t start; size_t end; bool rtl; }; // One screen line, as a range of the answer text
std::vector<TextLine> answerLines;                      // Only used by the display task

static const char* TAG = "ES8311";

uint8_t *audioBuffer = nullptr;
size_t recordedPcmBytes = 0;

volatile bool touchFlag = false;
volatile bool shouldUpdateDisplay = false;
volatile bool isRendering = false;

// Shared by loop() and the display task, so only change these while holding displayMutex
SemaphoreHandle_t displayMutex = NULL;
String displayTitle = "";
String displayBody = "";
uint16_t displayColor = GxEPD_BLACK;
bool isStartupScreen = false;
bool hasNewContent = false;
int currentPage = 0;
int totalPages = 1;

TaskHandle_t DisplayTaskHandle = NULL;

// ------------------------------------------------------------------
// E-PAPER & UNICODE FONT INSTANCES
// ------------------------------------------------------------------
GxEPD2_BW<GxEPD2_154_D67, GxEPD2_154_D67::HEIGHT> display(
  GxEPD2_154_D67(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY)
);

U8G2_FOR_ADAFRUIT_GFX u8g2Fonts;

// ==================================================================
// UNICODE SUPPORT & UTF-8 UTILITIES
// ==================================================================
uint32_t utf8Decode(const char *s, size_t &i) {
  uint8_t c = (uint8_t)s[i];
  uint32_t cp;
  int extra;

  if (c < 0x80) { cp = c; extra = 0; }
  else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
  else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
  else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
  else { i++; return 0xFFFD; }

  i++;
  for (int k = 0; k < extra; k++) {
    if ((uint8_t)s[i] == 0) break;
    cp = (cp << 6) | ((uint8_t)s[i] & 0x3F);
    i++;
  }
  return cp;
}

// Picks the font for one character. Every one of these fonts uses the same 16 px line height.
const uint8_t* fontForCodepoint(uint32_t cp) {
  if ((cp >= 0x0590 && cp <= 0x05FF) || (cp >= 0xFB1D && cp <= 0xFB4F)) return u8g2_font_unifont_t_hebrew;
  if ((cp >= 0x0600 && cp <= 0x06FF) || (cp >= 0xFB50 && cp <= 0xFEFF)) return u8g2_font_unifont_t_arabic;
  if (cp >= 0x0400 && cp <= 0x052F) return u8g2_font_unifont_t_cyrillic;
  if (cp >= 0x0370 && cp <= 0x03FF) return u8g2_font_unifont_t_greek;
  if (cp >= 0x20A0 && cp <= 0x27BF) return u8g2_font_unifont_t_symbols; // Currency signs and arrows
  return u8g2_font_unifont_t_vietnamese2;                               // All Latin letters, Vietnamese included
}

void useFontFor(uint32_t cp) {
  static const uint8_t *activeFont = nullptr;
  const uint8_t *font = fontForCodepoint(cp);
  if (font != activeFont) {
    u8g2Fonts.setFont(font);
    activeFont = font;
  }
}

int glyphWidth(uint32_t cp) {
  useFontFor(cp);
  return u8g2_GetGlyphWidth(&u8g2Fonts.u8g2, cp);
}

bool canDraw(uint32_t cp) {
  useFontFor(cp);
  return u8g2_IsGlyph(&u8g2Fonts.u8g2, cp);
}

bool isRTL(uint32_t cp) {
  return (cp >= 0x0590 && cp <= 0x06FF) || (cp >= 0xFB1D && cp <= 0xFDFF) || (cp >= 0xFE70 && cp <= 0xFEFC);
}

// Punctuation and spaces have no direction of their own. They follow the text around them.
uint8_t charKind(uint32_t cp) {
  if ((cp >= '0' && cp <= '9') || (cp >= 0x0660 && cp <= 0x0669) || (cp >= 0x06F0 && cp <= 0x06F9)) return KIND_NUMBER;
  if (isRTL(cp)) return KIND_RTL;
  if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) return KIND_LTR;
  if (cp >= 0x00C0 && cp < 0x2000 && cp != 0x00D7 && cp != 0x00F7) return KIND_LTR;
  return KIND_NEUTRAL;
}

uint16_t mirrorIfNeeded(uint16_t cp) {
  switch (cp) {
    case '(': return ')';
    case ')': return '(';
    case '[': return ']';
    case ']': return '[';
    case '{': return '}';
    case '}': return '{';
    case '<': return '>';
    case '>': return '<';
    case 0x00AB: return 0x00BB;
    case 0x00BB: return 0x00AB;
    default: return cp;
  }
}

// Swaps characters the fonts can't draw for plain ones, and drops emoji and markdown marks
String cleanText(const String &raw) {
  String out;
  out.reserve(raw.length() + 1);
  const char *buf = raw.c_str();
  size_t len = raw.length();
  size_t i = 0;
  bool lineStart = true;

  while (i < len) {
    size_t charStart = i;
    uint32_t cp = utf8Decode(buf, i);

    if (cp == '\r' || cp == '`') continue;
    if (cp == '*' && buf[i] == '*') { i++; continue; }              // **bold**
    if (cp == '#' && lineStart) {                                   // # Heading
      size_t j = i;
      while (buf[j] == '#') j++;
      if (buf[j] == ' ') { i = j + 1; continue; }
    }
    if (cp == '\n') { out += '\n'; lineStart = true; continue; }
    if (lineStart && (cp == ' ' || cp == '\t')) continue;

    if (cp == '\t' || cp == 0x00A0 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x3000) out += ' ';
    else if ((cp >= 0x2018 && cp <= 0x201B) || cp == 0x2032) out += '\'';
    else if ((cp >= 0x201C && cp <= 0x201F) || cp == 0x2033) out += '"';
    else if ((cp >= 0x2010 && cp <= 0x2015) || cp == 0x2212) out += '-';
    else if (cp == 0x2022 || cp == 0x25CF || (cp == '*' && lineStart && buf[i] == ' ')) out += '-'; // Bullets
    else if (cp == 0x2026) out += "...";
    else if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) continue;      // Control characters
    else if ((cp >= 0x200B && cp <= 0x200F) || (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2060 && cp <= 0x206F)) continue;
    else if ((cp >= 0xFE00 && cp <= 0xFE0F) || cp == 0xFEFF || cp > 0xFFFF) continue; // Emoji and invisible marks
    else if ((cp >= 0x0591 && cp <= 0x05C7 && cp != 0x05BE) || (cp >= 0x064B && cp <= 0x065F) || cp == 0x0670) continue; // Vowel points
    else if (!canDraw(cp)) out += '?';
    else out += raw.substring(charStart, i);
    lineStart = false;
  }
  out.trim();
  return out;
}

// ==================================================================
// ANSWER PAGES
// ==================================================================
void addLine(size_t start, size_t end, bool rtl) {
  if (start == end) { // Keep one blank line between paragraphs, but never at the top of a page
    if (answerLines.size() % LINES_PER_PAGE == 0) return;
    if (answerLines.back().start == answerLines.back().end) return;
  }
  TextLine line = { start, end, rtl };
  answerLines.push_back(line);
}

// Splits the whole answer into screen lines and returns how many pages they fill
int layoutText(const String &text) {
  const int maxWidth = display.width() - 2 * TEXT_MARGIN_X;
  const char *buf = text.c_str();
  const size_t len = text.length();
  answerLines.clear();

  size_t paraStart = 0;
  while (paraStart < len) {
    int newline = text.indexOf('\n', paraStart);
    size_t paraEnd = newline < 0 ? len : (size_t)newline;

    // The first real letter decides which side the paragraph starts from
    bool rtl = false;
    for (size_t i = paraStart; i < paraEnd;) {
      uint8_t kind = charKind(utf8Decode(buf, i));
      if (kind == KIND_LTR || kind == KIND_RTL) { rtl = (kind == KIND_RTL); break; }
    }

    size_t lineStart = paraStart, lastSpace = paraStart, pos = paraStart;
    int width = 0;
    while (pos < paraEnd) {
      size_t next = pos;
      uint32_t cp = utf8Decode(buf, next);
      if (cp == ' ' && pos == lineStart) { lineStart = lastSpace = pos = next; continue; }
      if (cp == ' ') lastSpace = pos;

      int w = glyphWidth(cp);
      if (width + w > maxWidth && pos > lineStart) {
        size_t cut = lastSpace > lineStart ? lastSpace : pos; // Words longer than the screen are split
        addLine(lineStart, cut, rtl);
        lineStart = lastSpace = pos = cut;
        width = 0;
        continue;
      }
      width += w;
      pos = next;
    }
    if (lineStart < paraEnd || paraStart == paraEnd) addLine(lineStart, paraEnd, rtl);
    paraStart = paraEnd + 1;
  }

  int pages = (answerLines.size() + LINES_PER_PAGE - 1) / LINES_PER_PAGE;
  return pages < 1 ? 1 : pages;
}

// Puts a line that mixes right to left and left to right text into the order it is drawn in
void reorderLine(uint16_t *chars, uint8_t *kinds, int n, bool rtl) {
  const uint8_t base = rtl ? KIND_RTL : KIND_LTR;

  // Marks inside or next to a number belong to it: 3.14  10:30  50%
  for (int i = 1; i + 1 < n; i++) {
    if (kinds[i] == KIND_NEUTRAL && chars[i] < 0x80 && strchr(".,:/+-", chars[i]) &&
        kinds[i - 1] == KIND_NUMBER && kinds[i + 1] == KIND_NUMBER) kinds[i] = KIND_NUMBER;
  }
  for (int i = 0; i < n; i++) {
    bool sign = chars[i] == '%' || chars[i] == '$' || chars[i] == '#' || chars[i] == 0x00B0 || (chars[i] >= 0x20A0 && chars[i] <= 0x20BF);
    if (sign && kinds[i] == KIND_NEUTRAL &&
        ((i > 0 && kinds[i - 1] == KIND_NUMBER) || (i + 1 < n && kinds[i + 1] == KIND_NUMBER))) kinds[i] = KIND_NUMBER;
  }

  // A number after left to right text reads as part of it
  uint8_t strong = base;
  for (int i = 0; i < n; i++) {
    if (kinds[i] == KIND_LTR || kinds[i] == KIND_RTL) strong = kinds[i];
    else if (kinds[i] == KIND_NUMBER && strong == KIND_LTR) kinds[i] = KIND_LTR;
  }

  // Spaces and punctuation follow the text on both sides, or the paragraph if the sides differ
  for (int i = 0; i < n;) {
    if (kinds[i] != KIND_NEUTRAL) { i++; continue; }
    int j = i;
    while (j < n && kinds[j] == KIND_NEUTRAL) j++;
    uint8_t before = i > 0 ? kinds[i - 1] : base;
    uint8_t after = j < n ? kinds[j] : base;
    if (before == KIND_NUMBER) before = KIND_RTL;
    if (after == KIND_NUMBER) after = KIND_RTL;
    uint8_t kind = before == after ? before : base;
    while (i < j) kinds[i++] = kind;
  }

  // Turn each direction into a depth, then flip the runs from the deepest out
  for (int i = 0; i < n; i++) {
    if (kinds[i] == KIND_RTL) { kinds[i] = 1; chars[i] = mirrorIfNeeded(chars[i]); }
    else kinds[i] = (kinds[i] == KIND_LTR && !rtl) ? 0 : 2;
  }
  for (int depth = 2; depth > 0; depth--) {
    for (int i = 0; i < n;) {
      if (kinds[i] < depth) { i++; continue; }
      int j = i;
      while (j < n && kinds[j] >= depth) j++;
      std::reverse(chars + i, chars + j);
      std::reverse(kinds + i, kinds + j);
      i = j;
    }
  }
}

void drawLine(const String &text, const TextLine &line, int y) {
  static uint16_t chars[MAX_LINE_CHARS];
  static uint8_t kinds[MAX_LINE_CHARS];
  const char *buf = text.c_str();
  int n = 0, width = 0;
  bool mixed = line.rtl;

  for (size_t i = line.start; i < line.end && n < MAX_LINE_CHARS; n++) {
    uint32_t cp = utf8Decode(buf, i);
    chars[n] = cp;
    kinds[n] = charKind(cp);
    if (kinds[n] == KIND_RTL) mixed = true;
    width += glyphWidth(cp);
  }
  if (mixed) reorderLine(chars, kinds, n, line.rtl);

  int x = line.rtl ? display.width() - TEXT_MARGIN_X - width : TEXT_MARGIN_X;
  for (int k = 0; k < n; k++) {
    useFontFor(chars[k]);
    x += u8g2Fonts.drawGlyph(x, y, chars[k]);
  }
}

void draw_unicode_body(const String &text, int page, uint16_t color) {
  u8g2Fonts.setForegroundColor(color);
  u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
  u8g2Fonts.setFontMode(1);
  u8g2Fonts.setFontDirection(0);

  size_t first = (size_t)page * LINES_PER_PAGE;
  for (size_t i = 0; i < LINES_PER_PAGE && first + i < answerLines.size(); i++) {
    drawLine(text, answerLines[first + i], TEXT_FIRST_Y + i * TEXT_LINE_HEIGHT);
  }
}

// ==================================================================
// BATTERY READING UTIL
// ==================================================================
float readBatteryVoltage() {
  int samples = 20;
  long sum = 0;
  for (int i = 0; i < samples; i++) {
    sum += analogRead(BAT_PIN);
    delay(2);
  }
  float adc = sum / (float)samples;
  float v_adc = (adc / 4095.0) * 3.3;
  return v_adc * 2.0;
}

// ==================================================================
// THREAD-SAFE DISPLAY WORKER TASK (CORE 1)
// ==================================================================
void trigger_display_update(const char *title, const String &body, uint16_t color, bool startup = false) {
  xSemaphoreTake(displayMutex, portMAX_DELAY);
  displayTitle = title;
  displayBody = body;
  displayColor = GxEPD_BLACK; // 2-color panel: collapse all foreground colors to black
  isStartupScreen = startup;
  hasNewContent = true;
  currentPage = 0;
  totalPages = 1; // The display task fills this in once it has laid out the text
  xSemaphoreGive(displayMutex);
  shouldUpdateDisplay = true;
}

// Moves through the current answer: 1 = next page, -1 = previous page
void turn_page(int step) {
  xSemaphoreTake(displayMutex, portMAX_DELAY);
  int target = constrain(currentPage + step, 0, totalPages - 1);
  bool moved = target != currentPage;
  currentPage = target;
  xSemaphoreGive(displayMutex);
  if (moved) shouldUpdateDisplay = true;
}

void display_worker_task(void *pvParameters) {
  u8g2Fonts.begin(display);
  String title, body; // This task's own copies, so loop() can queue a new answer mid refresh
  bool startup = false;
  int pages = 1;
  int fastTurns = 0;

  for (;;) {
    if (shouldUpdateDisplay) {
      isRendering = true;
      shouldUpdateDisplay = false;
      digitalWrite(LED_PIN, HIGH);

      xSemaphoreTake(displayMutex, portMAX_DELAY);
      bool newContent = hasNewContent;
      hasNewContent = false;
      if (newContent) {
        title = displayTitle;
        body = displayBody;
        startup = isStartupScreen;
      }
      int page = currentPage;
      xSemaphoreGive(displayMutex);

      if (newContent) {
        body = cleanText(body);
        pages = layoutText(body);
        xSemaphoreTake(displayMutex, portMAX_DELAY);
        if (!hasNewContent) totalPages = pages;
        xSemaphoreGive(displayMutex);
      }
      page = constrain(page, 0, pages - 1);

      const int marginX = TEXT_MARGIN_X;
      const int w = display.width();
      String batStr = startup ? ("Bat: " + String(readBatteryVoltage(), 2) + "V") : "";
      String pageStr = pages > 1 ? String(page + 1) + "/" + String(pages) : "";

      // A new answer gets a full refresh. Page turns use the fast refresh, with a full one
      // every few turns to clear the faint leftovers it leaves behind.
      if (newContent || fastTurns >= FAST_PAGE_TURNS) {
        display.setFullWindow();
        fastTurns = 0;
      } else {
        display.setPartialWindow(0, 0, w, display.height());
        fastTurns++;
      }

      display.firstPage();
      do {
        display.fillScreen(GxEPD_WHITE);

        // Header
        display.setFont(&FreeMonoBold9pt7b);
        display.setTextColor(GxEPD_BLACK);
        display.setCursor(marginX, 19);
        display.print(title);
        display.drawLine(marginX, 26, w - marginX, 26, GxEPD_BLACK);

        display.setFont();
        display.setTextSize(1);
        if (startup) {
          display.setCursor(marginX, 38);
          display.print("Hold BOOT to speak.");
          display.setCursor(marginX, 54);
          display.print(batStr);
        } else {
          // Page number, like 2/5
          display.setCursor(w - marginX - 6 * (int)pageStr.length(), 12);
          display.print(pageStr);

          draw_unicode_body(body, page, GxEPD_BLACK);

          // Dotted divider above footer
          for (int x = marginX; x < w - marginX; x += 4) {
            display.drawPixel(x, 176, GxEPD_BLACK);
          }

          display.setCursor(marginX, 184);
          display.print(page < pages - 1 ? "Swipe up for more" : "Hold BOOT to ask again");
        }
      } while (display.nextPage());

      display.powerOff(); // Not hibernate: the panel must remember this page for the next fast refresh
      digitalWrite(LED_PIN, LOW);
      isRendering = false;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// ==================================================================
// TOUCH SCROLLING (FT6336U)
// ==================================================================
void IRAM_ATTR touchISR() { touchFlag = true; }

void touch_init() {
  pinMode(TP_RST, OUTPUT);
  digitalWrite(TP_RST, LOW);
  delay(20);
  digitalWrite(TP_RST, HIGH);
  delay(100);
  pinMode(TP_INT, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(TP_INT), touchISR, FALLING);
}

bool read_touch(int &x, int &y) {
  Wire.beginTransmission(TP_ADDR);
  Wire.write(0x02);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)TP_ADDR, (uint8_t)5) < 5) return false;

  uint8_t fingers = Wire.read() & 0x0F;
  uint8_t xh = Wire.read(), xl = Wire.read();
  uint8_t yh = Wire.read(), yl = Wire.read();
  if (fingers == 0 || fingers > 2) return false;

  x = ((xh & 0x0F) << 8) | xl;
  y = ((yh & 0x0F) << 8) | yl;
  return true;
}

// Returns 1 for a swipe up, -1 for a swipe down and 0 for anything else
int poll_swipe() {
  static bool touching = false;
  static bool counted = false;
  static int startX = 0, startY = 0;
  static uint32_t lastSeenMs = 0;

  // Leave the touch panel alone until it reports a finger
  if (!touching && !touchFlag && digitalRead(TP_INT) == HIGH) return 0;
  touchFlag = false;

  int x, y;
  if (!read_touch(x, y)) {
    if (millis() - lastSeenMs > 50) touching = false; // Finger lifted
    return 0;
  }
  lastSeenMs = millis();
  if (!touching) {
    touching = true;
    counted = false;
    startX = x;
    startY = y;
    return 0;
  }

  int dx = x - startX;
  int dy = y - startY;
  if (counted || abs(dy) < SWIPE_DISTANCE || abs(dy) <= abs(dx)) return 0;
  counted = true; // One page per swipe
  return dy < 0 ? 1 : -1;
}

// ==================================================================
// ES8311 CODEC CONFIGURATION OVER I2C
// ==================================================================
static esp_err_t es8311_codec_init(void) {
  es8311_handle_t es_handle = es8311_create(I2C_NUM_0, ES8311_ADDRRES_0);
  ESP_RETURN_ON_FALSE(es_handle, ESP_FAIL, TAG, "es8311 create failed");

  const es8311_clock_config_t es_clk = {
    .mclk_inverted = false,
    .sclk_inverted = false,
    .mclk_from_mclk_pin = true,
    .mclk_frequency = EXAMPLE_MCLK_FREQ_HZ,
    .sample_frequency = SAMPLE_RATE_HZ
  };

  ESP_ERROR_CHECK(es8311_init(es_handle, &es_clk, ES8311_RESOLUTION_16, ES8311_RESOLUTION_16));
  ESP_RETURN_ON_ERROR(es8311_voice_volume_set(es_handle, EXAMPLE_VOICE_VOLUME, NULL), TAG, "set es8311 volume failed");
  ESP_RETURN_ON_ERROR(es8311_microphone_config(es_handle, false), TAG, "set es8311 microphone failed");
  return ESP_OK;
}

// ==================================================================
// NATIVE I2S ENGINE INITIALIZATION
// ==================================================================
void native_es8311_i2s_init() {
  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX | I2S_MODE_TX);
  cfg.sample_rate = SAMPLE_RATE_HZ;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 512;
  cfg.use_apll = false;

  i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);

  i2s_pin_config_t pins = {};
  pins.mck_io_num = I2S_MCK_PIN;
  pins.bck_io_num = I2S_BCK_PIN;
  pins.ws_io_num = I2S_LRCK_PIN;
  pins.data_out_num = I2S_DOUT_PIN;
  pins.data_in_num = I2S_DIN_PIN;
  i2s_set_pin(I2S_NUM_0, &pins);
}

void write_wav_header(uint8_t *buf, uint32_t pcmBytes) {
  uint32_t byteRate = SAMPLE_RATE_HZ * 1 * BYTES_PER_SAMPLE;
  uint16_t blockAlign = 1 * BYTES_PER_SAMPLE;
  uint32_t chunkSize = 36 + pcmBytes;
  uint32_t sampleRate = SAMPLE_RATE_HZ;
  uint32_t subchunk1Size = 16;
  uint16_t audioFormat = 1;
  uint16_t numChannels = 1;
  uint16_t bitsPerSample = 16;

  memcpy(buf + 0, "RIFF", 4);
  memcpy(buf + 4, &chunkSize, 4);
  memcpy(buf + 8, "WAVE", 4);
  memcpy(buf + 12, "fmt ", 4);
  memcpy(buf + 16, &subchunk1Size, 4);
  memcpy(buf + 20, &audioFormat, 2);
  memcpy(buf + 22, &numChannels, 2);
  memcpy(buf + 24, &sampleRate, 4);
  memcpy(buf + 28, &byteRate, 4);
  memcpy(buf + 32, &blockAlign, 2);
  memcpy(buf + 34, &bitsPerSample, 2);
  memcpy(buf + 36, "data", 4);
  memcpy(buf + 40, &pcmBytes, 4);
}

void record_while_button_held() {
  recordedPcmBytes = 0;
  const size_t rawChunkSamples = 128;
  int16_t raw[rawChunkSamples];
  size_t bytesRead;

  uint8_t *pcmDst = audioBuffer + WAV_HEADER_SIZE;
  uint32_t startMs = millis();

  i2s_zero_dma_buffer(I2S_NUM_0);

  while (digitalRead(PIN_BUTTON) == LOW &&
         recordedPcmBytes < MAX_PCM_BYTES &&
         (millis() - startMs) < (uint32_t)MAX_RECORD_SECONDS * 1000) {

    i2s_read(I2S_NUM_0, raw, sizeof(raw), &bytesRead, portMAX_DELAY);
    size_t samplesRead = bytesRead / sizeof(int16_t);

    for (size_t i = 0; i < samplesRead; i++) {
      if (recordedPcmBytes + BYTES_PER_SAMPLE > MAX_PCM_BYTES) break;
      int16_t micSample = raw[i];
      float normalized = micSample / 32768.0f;
      normalized *= 2.0f;
      if (normalized > 1.0f) normalized = 1.0f;
      if (normalized < -1.0f) normalized = -1.0f;
      int16_t finalSample = (int16_t)(normalized * 32767.0f);

      memcpy(pcmDst + recordedPcmBytes, &finalSample, BYTES_PER_SAMPLE);
      recordedPcmBytes += BYTES_PER_SAMPLE;
    }
  }
  write_wav_header(audioBuffer, recordedPcmBytes);
}

// ==================================================================
// ENGINE 1: WHISPER TRANSCRIBER
// ==================================================================
String transcribe_with_whisper() {
  WiFiClientSecure client;
  client.setInsecure(); // NOTE: Replace with root CA certificate for production TLS verification.
  if (!client.connect("api.openai.com", 443)) return "Connection Failed";

  const char *boundary = "----ESP32EinkBoundary7MA4YWxk";
  String head =
    "--" + String(boundary) + "\r\n"
    "Content-Disposition: form-data; name=\"model\"\r\n\r\n"
    "whisper-1\r\n"
    "--" + String(boundary) + "\r\n"
    "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n"
    "Content-Type: audio/wav\r\n\r\n";
  String tail = "\r\n--" + String(boundary) + "--\r\n";

  size_t totalAudioBytes = WAV_HEADER_SIZE + recordedPcmBytes;
  size_t contentLength = head.length() + totalAudioBytes + tail.length();

  client.print("POST /v1/audio/transcriptions HTTP/1.1\r\n");
  client.print("Host: api.openai.com\r\n");
  client.print("Authorization: Bearer " OPENAI_API_KEY "\r\n");
  client.print("Content-Type: multipart/form-data; boundary=" + String(boundary) + "\r\n");
  client.print("Content-Length: " + String(contentLength) + "\r\n");
  client.print("Connection: close\r\n\r\n");
  client.print(head);

  size_t sent = 0;
  while (sent < totalAudioBytes) {
    size_t n = min((size_t)2048, totalAudioBytes - sent);
    client.write(audioBuffer + sent, n);
    sent += n;
  }
  client.print(tail);

  unsigned long t0 = millis();
  while (client.connected() && !client.available()) {
    if (millis() - t0 > 20000) { client.stop(); return "API Timeout"; }
    delay(10);
  }

  while (client.connected()) {
    String line = client.readStringUntil('\n');
    if (line == "\r") break;
  }

  String body = "";
  while (client.available()) { body += (char)client.read(); }
  client.stop();

  int jsonStart = body.indexOf('{');
  int jsonEnd = body.lastIndexOf('}');
  if (jsonStart < 0 || jsonEnd < 0) return "";
  String json = body.substring(jsonStart, jsonEnd + 1);

  JsonDocument doc;
  if (deserializeJson(doc, json) == DeserializationError::Ok) {
    if (doc.containsKey("error")) return "";
    return doc["text"] | "";
  }
  return "";
}

// ==================================================================
// ENGINE 2: CHATGPT GENERATOR
// ==================================================================
String ask_chatgpt(const String &promptQuestion) {
  String requestBody;
  JsonDocument requestDoc;
  requestDoc["model"] = "gpt-4o-mini";
  JsonArray messages = requestDoc["messages"].to<JsonArray>();

  JsonObject systemMsg = messages.add<JsonObject>();
  systemMsg["role"] = "system";
  systemMsg["content"] = "You are a helpful e-Paper voice assistant. "
                         "Always reply in the SAME language as the user's question. "
                         "Match the length to the question: short for simple facts, as long as needed when something needs explaining. "
                         "There is no length limit, because the user can scroll through pages. "
                         "Simplify punctuation: Use only standard periods, commas, and hyphens. Do not use em-dashes (—) or rare symbols. "
                         "If a sentence contains both Hebrew and English, place English segments at the very beginning or end of the sentence. Avoid mixing them in the middle. "
                         "No complex symbols: Use only standard UTF-8 text. "
                         "Write in short paragraphs of plain text, with no markdown.";

  JsonObject userMsg = messages.add<JsonObject>();
  userMsg["role"] = "user";
  userMsg["content"] = promptQuestion;

  serializeJson(requestDoc, requestBody);

  WiFiClientSecure client;
  client.setInsecure(); // NOTE: Replace with root CA certificate for production TLS verification.

  // Long answers arrive in several pieces, and HTTPClient waits for and joins all of them
  HTTPClient https;
  https.setReuse(false);
  https.setConnectTimeout(15000);
  https.setTimeout(60000); // Long answers take longer to write
  if (!https.begin(client, "https://api.openai.com/v1/chat/completions")) return "ChatGPT Connection Failed";
  https.addHeader("Authorization", "Bearer " OPENAI_API_KEY);
  https.addHeader("Content-Type", "application/json");

  int status = https.POST(requestBody);
  if (status <= 0) {
    Serial.printf("ChatGPT request failed: %s\n", HTTPClient::errorToString(status).c_str());
    https.end();
    return status == HTTPC_ERROR_READ_TIMEOUT ? "Response Timeout" : "ChatGPT Connection Failed";
  }
  String responseBody = https.getString();
  https.end();

  JsonDocument responseDoc;
  if (deserializeJson(responseDoc, responseBody) == DeserializationError::Ok) {
    if (status != 200) {
      const char *message = responseDoc["error"]["message"] | "ChatGPT API problem";
      return "Error " + String(status) + ": " + message;
    }
    const char* answerContent = responseDoc["choices"][0]["message"]["content"];
    if (answerContent) {
      String reply = String(answerContent);
      reply.trim();
      return reply;
    }
  }
  return "Parse Error, HTTP " + String(status);
}

// ==================================================================
// SETUP & INITIALIZATION
// ==================================================================
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("Starting Boot Sequence...");

  // Power Latch Setup
  pinMode(VBAT_PWR, OUTPUT);
  digitalWrite(VBAT_PWR, HIGH);
  pinMode(EPD_PWR, OUTPUT);
  digitalWrite(EPD_PWR, LOW);
  pinMode(BAT_KEY, INPUT_PULLUP);
  pinMode(PIN_BUTTON, INPUT_PULLUP);

  // Status LED (follows 2-color target convention: LOW = idle, HIGH = refreshing)
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  // Initialize Audio Amplifier Control Pins
  pinMode(PA_EN, OUTPUT);
  pinMode(PA_CTRL, OUTPUT);
  digitalWrite(PA_EN, LOW);
  digitalWrite(PA_CTRL, HIGH);

  // Allocate Audio Buffer in PSRAM (No EpdImage malloc needed for GxEPD2)
  audioBuffer = (uint8_t *)ps_malloc(WAV_HEADER_SIZE + MAX_PCM_BYTES);
  if (!audioBuffer) {
    Serial.println("\n--- CRITICAL ERROR: PSRAM ALLOCATION FAILED! ---");
    Serial.println("Please check your Arduino IDE settings: 'Tools -> PSRAM' must be set to 'OPI PSRAM'!");
    Serial.println("------------------------------------------------\n");
    while (1) { delay(1000); }
  }

  Serial.println("Memory allocation successful. Initializing 2-color e-Paper...");
  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.epd2.selectSPI(SPI, SPISettings(SPI_CLOCK_HZ, MSBFIRST, SPI_MODE0));
  display.init(115200, true, 50, false);
  display.setRotation(0);

  Wire.begin(I2C_SDA, I2C_SCL);
  es8311_codec_init();
  native_es8311_i2s_init();
  touch_init();

  displayMutex = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(
    display_worker_task,
    "DisplayTask",
    8192,
    NULL,
    1,
    &DisplayTaskHandle,
    1
  );

  Serial.print("Connecting to Wi-Fi...");
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  uint32_t ws = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - ws < 15000) {
    delay(400);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("Wi-Fi Connected successfully!");
    trigger_display_update("AI Assistant", "", GxEPD_BLACK, true);
  } else {
    Serial.println("Wi-Fi Connection failed!");
    trigger_display_update("No Wi-Fi", "Failed connecting to router.", GxEPD_BLACK, false);
  }
}

// ==================================================================
// OPERATION LOOP POLLING LAYER (CORE 0)
// ==================================================================
void loop() {
  // Scroll through the answer
  int swipe = poll_swipe();
  if (swipe != 0) turn_page(swipe);

  // Check Voice Recording Trigger
  if (digitalRead(PIN_BUTTON) == LOW) {
    delay(40);
    if (digitalRead(PIN_BUTTON) == LOW) {
      Serial.println("Recording started...");
      record_while_button_held();
      Serial.printf("Recording finished. Captured %d bytes.\n", recordedPcmBytes);

      if (recordedPcmBytes > 4000 && WiFi.status() == WL_CONNECTED) {
        Serial.println("Sending audio to Whisper...");
        String question = transcribe_with_whisper();
        Serial.println("Whisper Transcript: " + question);

        if (question.length() > 0) {
          Serial.println("Sending text to ChatGPT...");
          String chatGptAnswer = ask_chatgpt(question);
          Serial.println("ChatGPT Reply: " + chatGptAnswer);
          trigger_display_update("Response", chatGptAnswer, GxEPD_BLACK, false);
        } else {
          trigger_display_update("Error", "Could not understand audio.", GxEPD_BLACK, false);
        }
      } else {
        trigger_display_update("Error", "Clip too short or missing Wi-Fi.", GxEPD_BLACK, false);
      }
    }
  }

  // Check Power Latch Shutdown Button (BAT_KEY)
  if (digitalRead(BAT_KEY) == LOW) {
    delay(300); // Debounce delay
    if (digitalRead(BAT_KEY) == LOW) {
      Serial.println("Waiting for active display refresh before shutdown...");
      while (isRendering || shouldUpdateDisplay) {
        delay(20);
      }
      Serial.println("Shutting down power rail...");
      digitalWrite(EPD_PWR, HIGH); // Power off panel
      digitalWrite(VBAT_PWR, LOW); // Cut latch power completely
    }
  }

  delay(10);
}