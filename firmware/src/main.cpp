// Satisfactory CYD display - firmware 0.4.1
// Board: ESP32-2432S028R ("Cheap Yellow Display"), 320x240 resistive touch.
// Shows five pages of factory data served by relay/frm_relay.py on the gaming PC.
//
// Structure:
//   fetch task (core 0)  -> polls the relay, parses JSON into a Summary
//   loop()     (core 1)  -> touch input, draws the current page into an
//                           off-screen 16-colour sprite, pushes it to the panel
// Drawing into a sprite first means the screen never flickers on refresh. A
// full 16-bit sprite would not fit in RAM on this board (no PSRAM); a 4-bit
// palette sprite needs only 38 KB.

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>

#if __has_include("config.h")
#include "config.h"
#else
#error "Copy include/config.example.h to include/config.h and fill in your Wi-Fi and PC address. See README.md, step 4."
#endif
// Rajdhani (SIL Open Font License), converted to 1-bit bitmaps. See include/fonts.
#include "fonts/Rajdhani16.h"
#include "fonts/Rajdhani20.h"
#include "fonts/Rajdhani28.h"
#include "fonts/Rajdhani36.h"

// ---------------------------------------------------------------- hardware
// Fixed by the CYD circuit board; not user settings.
static const int PIN_TOUCH_IRQ = 36, PIN_TOUCH_MOSI = 32, PIN_TOUCH_MISO = 39;
static const int PIN_TOUCH_CLK = 25, PIN_TOUCH_CS = 33;
static const int PIN_LED_R = 4, PIN_LED_G = 16, PIN_LED_B = 17;  // active LOW
static const int PIN_BACKLIGHT = 21;
static const int BACKLIGHT_PWM_CHANNEL = 0;

static const int SCREEN_W = 320, SCREEN_H = 240;

TFT_eSPI tft;
TFT_eSprite spr(&tft);
// The display uses the HSPI bus (USE_HSPI_PORT in platformio.ini), which leaves
// the default SPI object free for the touch controller on its own pins.
XPT2046_Touchscreen touch(PIN_TOUCH_CS, PIN_TOUCH_IRQ);

// ---------------------------------------------------------------- colours
// Indices into the sprite's 16-colour palette: cyan line-work on dark navy,
// amber for caution and red for things that need action.
enum : uint8_t {
  C_BG, C_PANEL, C_GRID, C_TRACK, C_DIM, C_LABEL, C_LINE, C_CYAN,
  C_WHITE, C_AMBER, C_RED, C_DKRED, C_COUNT
};

static constexpr uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

static uint16_t palette[16] = {
  rgb565(0x04, 0x0A, 0x16),  // C_BG     dark navy
  rgb565(0x08, 0x16, 0x28),  // C_PANEL  inside of a frame
  rgb565(0x0C, 0x20, 0x36),  // C_GRID   background dot grid
  rgb565(0x10, 0x30, 0x4C),  // C_TRACK  unlit bar and gauge segments
  rgb565(0x16, 0x58, 0x80),  // C_DIM    faint lines and decoration
  rgb565(0x4C, 0x9C, 0xC4),  // C_LABEL  captions
  rgb565(0x20, 0xA4, 0xE0),  // C_LINE   frame outlines, bars in progress
  rgb565(0x58, 0xDC, 0xFF),  // C_CYAN   values, highlights
  rgb565(0xDC, 0xF8, 0xFF),  // C_WHITE  headline values, complete bars
  rgb565(0xFF, 0xB4, 0x28),  // C_AMBER  caution
  rgb565(0xFF, 0x40, 0x40),  // C_RED    needs action
  rgb565(0x70, 0x18, 0x1C),  // C_DKRED  dim phase of a blinking alert
  0, 0, 0, 0
};

// ---------------------------------------------------------------- data model
// Sizes match the limits enforced by the relay (see frm_relay.py).
static const int MAX_PARTS = 4, MAX_ALERTS = 5, MAX_GRAPH = 10;

struct PowerData {
  float prod = 0, cons = 0, cap = 0, maxCons = 0, battPct = 0, battDiff = 0;
  char battTime[12] = "--:--:--";
  bool hasBatt = false;
  uint16_t circuits = 0, tripped = 0;
};
struct ElevPart { char name[24] = ""; int32_t have = 0, total = 0; };
struct ElevData {
  bool present = false, ready = false, done = false;
  uint8_t count = 0;
  ElevPart parts[MAX_PARTS];
};
struct SinkData {
  bool present = false;
  int32_t coupons = 0, rate = 0;
  float pct = 0;
  int64_t toNext = 0, total = 0;
  uint8_t graphCount = 0;
  int32_t graph[MAX_GRAPH] = {0};
};
// Trains and drones share one shape: a count, and a short list of problems.
struct FleetAlert { char name[20] = ""; char why[18] = ""; };
struct FleetData {
  uint16_t total = 0, ok = 0, more = 0, flying = 0;   // flying: drones only
  uint8_t alertCount = 0;
  FleetAlert alerts[MAX_ALERTS];
};
struct Summary {
  bool game = false;
  PowerData power;
  ElevData elev;
  SinkData sink;
  FleetData trains;
  FleetData drones;
};

enum LinkState { LINK_WIFI_DOWN, LINK_RELAY_DOWN, LINK_GAME_DOWN, LINK_OK };

static Summary sharedSummary;            // written by the fetch task
static SemaphoreHandle_t summaryMutex;
static volatile uint32_t lastGoodReplyMs = 0;
static volatile bool everGotReply = false;

// ---------------------------------------------------------------- formatting
// Writes v with thousands separators, e.g. 1234567 -> "1,234,567".
static void fmtThousands(int64_t v, char *out, size_t outSize) {
  char digits[24];
  bool negative = v < 0;
  uint64_t u = negative ? (uint64_t)(-v) : (uint64_t)v;
  int n = 0;
  do { digits[n++] = '0' + (u % 10); u /= 10; } while (u && n < 20);
  size_t pos = 0;
  if (negative && pos < outSize - 1) out[pos++] = '-';
  for (int i = n - 1; i >= 0 && pos < outSize - 1; i--) {
    out[pos++] = digits[i];
    if (i > 0 && i % 3 == 0 && pos < outSize - 1) out[pos++] = ',';
  }
  out[pos] = '\0';
}

// Power figure with unit. The mod does not document units; the game shows MW.
static void fmtPower(float mw, char *out, size_t outSize) {
  if (fabsf(mw) < 100.0f) {
    snprintf(out, outSize, "%.1f MW", mw);
  } else if (fabsf(mw) >= 100000.0f) {
    snprintf(out, outSize, "%.1f GW", mw / 1000.0f);   // keeps large grids inside the panel
  } else {
    char num[24];
    fmtThousands((int64_t)lroundf(mw), num, sizeof(num));
    snprintf(out, outSize, "%s MW", num);
  }
}

static void copyText(char *dst, size_t dstSize, const char *src) {
  if (!src) src = "";
  strncpy(dst, src, dstSize - 1);
  dst[dstSize - 1] = '\0';
}

// Names are shown in capitals, like the game's own interface.
static void copyUpper(char *dst, size_t dstSize, const char *src) {
  copyText(dst, dstSize, src);
  for (char *c = dst; *c; c++) *c = toupper((unsigned char)*c);
}

// ---------------------------------------------------------------- networking
static void parseFleet(JsonObject src, FleetData &out, const char *fallbackName) {
  out.total = src["total"] | 0;
  out.ok = src["ok"] | 0;
  out.more = src["more"] | 0;
  out.flying = src["flying"] | 0;
  for (JsonObject a : src["alerts"].as<JsonArray>()) {
    if (out.alertCount >= MAX_ALERTS) break;
    FleetAlert &dst = out.alerts[out.alertCount++];
    copyUpper(dst.name, sizeof(dst.name), a["n"] | fallbackName);
    copyText(dst.why, sizeof(dst.why), a["why"] | "?");
  }
}

static bool parseSummary(Stream &stream, Summary &out) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, stream);
  if (err) {
    Serial.printf("[relay] JSON error: %s\n", err.c_str());
    return false;
  }
  out = Summary();
  out.game = doc["game"] | false;

  JsonObject p = doc["power"];
  out.power.prod = p["prod"] | 0.0f;
  out.power.cons = p["cons"] | 0.0f;
  out.power.cap = p["cap"] | 0.0f;
  out.power.maxCons = p["maxc"] | 0.0f;
  out.power.hasBatt = p["hasBatt"] | false;
  out.power.battPct = constrain(p["batt"] | 0.0f, 0.0f, 100.0f);
  out.power.battDiff = p["battDiff"] | 0.0f;
  copyText(out.power.battTime, sizeof(out.power.battTime), p["battTime"] | "--:--:--");
  out.power.circuits = p["circuits"] | 0;
  out.power.tripped = p["tripped"] | 0;

  JsonObject e = doc["elev"];
  out.elev.present = e["present"] | false;
  out.elev.ready = e["ready"] | false;
  out.elev.done = e["done"] | false;
  for (JsonObject part : e["parts"].as<JsonArray>()) {
    if (out.elev.count >= MAX_PARTS) break;
    ElevPart &dst = out.elev.parts[out.elev.count++];
    copyUpper(dst.name, sizeof(dst.name), part["n"] | "?");
    dst.have = part["have"] | 0;
    dst.total = part["total"] | 0;
  }

  JsonObject s = doc["sink"];
  out.sink.present = s["present"] | false;
  out.sink.coupons = s["coupons"] | 0;
  out.sink.pct = constrain(s["pct"] | 0.0f, 0.0f, 100.0f);
  out.sink.toNext = s["toNext"] | (int64_t)0;
  out.sink.total = s["total"] | (int64_t)0;
  out.sink.rate = s["rate"] | 0;
  for (JsonVariant v : s["graph"].as<JsonArray>()) {
    if (out.sink.graphCount >= MAX_GRAPH) break;
    out.sink.graph[out.sink.graphCount++] = v | 0;
  }

  parseFleet(doc["trains"], out.trains, "Train");
  parseFleet(doc["drones"], out.drones, "Drone Port");   // absent with relay 0.1.0: stays empty
  return true;
}

static void fetchTask(void *) {
  static char url[96];
  snprintf(url, sizeof(url), "http://%s:%d/summary", RELAY_HOST, RELAY_PORT);
  WiFiClient client;
  for (;;) {
    if (WiFi.status() == WL_CONNECTED) {
      HTTPClient http;
      http.useHTTP10(true);          // plain (non-chunked) body, so it can be parsed as a stream
      http.setConnectTimeout(1500);
      http.setTimeout(2000);
      if (http.begin(client, url)) {
        int code = http.GET();
        if (code == HTTP_CODE_OK) {
          Summary fresh;
          if (parseSummary(http.getStream(), fresh)) {
            xSemaphoreTake(summaryMutex, portMAX_DELAY);
            sharedSummary = fresh;
            xSemaphoreGive(summaryMutex);
            lastGoodReplyMs = millis();
            everGotReply = true;
          }
        } else {
          Serial.printf("[relay] GET %s -> %d\n", url, code);
        }
        http.end();
      }
    }
    vTaskDelay(pdMS_TO_TICKS(POLL_INTERVAL_MS));
  }
}

static LinkState currentLink(const Summary &s) {
  if (WiFi.status() != WL_CONNECTED) return LINK_WIFI_DOWN;
  if (!everGotReply || millis() - lastGoodReplyMs > STALE_AFTER_MS) return LINK_RELAY_DOWN;
  return s.game ? LINK_OK : LINK_GAME_DOWN;
}

// ---------------------------------------------------------------- drawing helpers
// The layout is a fixed 320x240 grid. Every coordinate below was checked in a
// pixel simulator that reads these same font files (see docs/mockups).
//   rows 0-22     title plate and link indicator
//   rows 28-194   page content
//   rows 198-214  status line, or a striped alarm plate
//   rows 219-238  one tab per page
static const GFXfont *const F_S = &Rajdhani16;    // captions and body text
static const GFXfont *const F_M = &Rajdhani20;    // values, titles
static const GFXfont *const F_L = &Rajdhani28;    // gauge centre, headings
static const GFXfont *const F_XL = &Rajdhani36;   // the coupon count

static const int TAB_Y = 219, TAB_H = 20, TAB_PITCH = 63;

// y is the text baseline. datum: L_BASELINE, C_BASELINE or R_BASELINE.
static void text(const char *s, int x, int y, const GFXfont *font, uint8_t colour,
                 uint8_t datum = L_BASELINE) {
  spr.setFreeFont(font);
  spr.setTextDatum(datum);
  spr.setTextColor(colour);
  spr.drawString(s, x, y);
}

static int textW(const char *s, const GFXfont *font) {
  spr.setFreeFont(font);
  return spr.textWidth(s);
}

// Draws text, shortened from the end if needed so it is no wider than maxW.
static void textFit(const char *s, int x, int y, const GFXfont *font, uint8_t colour, int maxW) {
  char buf[32];
  strncpy(buf, s, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  for (size_t n = strlen(buf); n > 1 && textW(buf, font) > maxW; ) buf[--n] = '\0';
  text(buf, x, y, font, colour);
}

// Box with the top-left and bottom-right corners cut at 45 degrees.
// Pass -1 as fill or line to leave that part out.
static void cutBox(int x, int y, int w, int h, int c, int fill, int line) {
  if (fill >= 0) {
    for (int r = 0; r < h; r++) {
      int a = max(0, c - r), b = max(0, c - (h - 1 - r));
      spr.drawFastHLine(x + a, y + r, w - a - b, fill);
    }
  }
  if (line >= 0) {
    spr.drawFastHLine(x + c, y, w - c, line);
    spr.drawFastVLine(x + w - 1, y, h - c, line);
    spr.drawLine(x + w - 1, y + h - 1 - c, x + w - 1 - c, y + h - 1, line);
    spr.drawFastHLine(x, y + h - 1, w - c, line);
    spr.drawFastVLine(x, y + c, h - c, line);
    spr.drawLine(x, y + c, x + c, y, line);
  }
}

// Outlined frame with bright corner accents and an optional caption.
static void frame(int x, int y, int w, int h, const char *label = nullptr) {
  cutBox(x, y, w, h, 8, C_PANEL, C_LINE);
  spr.fillRect(x + w - 18, y, 18, 2, C_CYAN);
  spr.fillRect(x + w - 2, y, 2, 12, C_CYAN);
  spr.fillRect(x, y + h - 2, 18, 2, C_CYAN);
  spr.fillRect(x, y + h - 12, 2, 12, C_CYAN);
  if (label) {
    text(label, x + 12, y + 14, F_S, C_LABEL);
    int lx = x + 12 + textW(label, F_S) + 6;
    for (int i = 0; i < 3; i++) spr.fillRect(lx + i * 5, y + 7, 3, 5, C_DIM);
  }
}

// Outlined bar filled with 4 px blocks. Any value above zero lights one block.
static void segBar(int x, int y, int w, int h, float fraction, uint8_t colour) {
  fraction = constrain(fraction, 0.0f, 1.0f);
  spr.drawRect(x, y, w, h, C_DIM);
  int n = (w - 2) / 6;
  int lit = (int)lroundf(fraction * n);
  if (fraction > 0 && lit == 0) lit = 1;
  for (int i = 0; i < n; i++) spr.fillRect(x + 2 + i * 6, y + 2, 4, h - 4, i < lit ? colour : C_TRACK);
}

// Ring gauge: thin outer circle, 30 block segments over 300 degrees starting at
// 7 o'clock, thin inner circle. mark (0..1, or negative for none) adds a white
// needle at that position on the same scale.
static void ringGauge(int cx, int cy, int R, float fraction, uint8_t colour, float mark = -1) {
  fraction = constrain(fraction, 0.0f, 1.0f);
  int lit = (int)lroundf(fraction * 30);
  if (fraction > 0 && lit == 0) lit = 1;
  for (int dy = -R; dy <= R; dy++) {
    for (int dx = -R; dx <= R; dx++) {
      float d = sqrtf((float)(dx * dx + dy * dy));
      if (fabsf(d - R) < 0.5f) {
        spr.drawPixel(cx + dx, cy + dy, C_LINE);
      } else if (fabsf(d - (R - 16)) < 0.5f) {
        spr.drawPixel(cx + dx, cy + dy, C_DIM);
      } else if (d >= R - 12 && d <= R - 4) {
        float a = atan2f((float)dx, (float)-dy) * 57.29578f + 150.0f;   // 0 at 7 o'clock, clockwise
        if (a < 0) a += 360.0f;
        if (a < 300.0f && fmodf(a, 10.0f) >= 2.0f)
          spr.drawPixel(cx + dx, cy + dy, (int)(a / 10.0f) < lit ? colour : C_TRACK);
      }
    }
  }
  if (mark >= 0) {
    float a = (constrain(mark, 0.0f, 1.0f) * 300.0f - 150.0f) * 0.0174533f;
    float sn = sinf(a), cs = cosf(a);
    for (int r = R - 14; r < R + 3; r++)
      for (int t = -1; t <= 0; t++)
        spr.drawPixel(cx + (int)lroundf(sn * r + cs * t), cy - (int)lroundf(cs * r - sn * t), C_WHITE);
  }
  for (int i = 0; i < 4; i++) {            // four short ticks outside the ring
    float a = (i * 90 + 45) * 0.0174533f;
    float sn = sinf(a), cs = cosf(a);
    spr.drawLine(cx + (int)lroundf(sn * (R + 3)), cy - (int)lroundf(cs * (R + 3)),
                 cx + (int)lroundf(sn * (R + 7)), cy - (int)lroundf(cs * (R + 7)), C_DIM);
  }
}

// Text in the middle of a gauge: the largest font that fits inside the inner circle.
static void ringValue(const char *s, int cx, int cy, bool allowXL = false) {
  const GFXfont *fonts[] = {F_XL, F_L, F_M, F_S};
  const int halfDigit[] = {11, 9, 6, 5};       // half the digit height of each font
  int first = allowXL ? 0 : 1, last = allowXL ? 2 : 3;
  for (int i = first; i <= last; i++) {
    if (textW(s, fonts[i]) <= 52 || i == last) {
      text(s, cx, cy + halfDigit[i], fonts[i], C_WHITE, C_BASELINE);
      return;
    }
  }
}

// One "CAPTION ....... value" line with a dotted rule under it.
static void dataRow(int x, int y, int w, const char *label, const char *value, uint8_t valueColour = C_CYAN) {
  text(label, x, y, F_S, C_LABEL);
  text(value, x + w, y, F_M, valueColour, R_BASELINE);
  for (int dx = 0; dx < w; dx += 4) spr.drawPixel(x + dx, y + 5, C_DIM);
}

// Status line between two brackets.
static void statusLine(const char *msg, uint8_t colour = C_CYAN) {
  spr.drawFastVLine(4, 199, 15, C_LINE);
  spr.drawFastHLine(4, 199, 5, C_LINE);
  spr.drawFastHLine(4, 213, 5, C_LINE);
  spr.drawFastVLine(315, 199, 15, C_LINE);
  spr.drawFastHLine(311, 199, 5, C_LINE);
  spr.drawFastHLine(311, 213, 5, C_LINE);
  text(msg, SCREEN_W / 2, 211, F_S, colour, C_BASELINE);
}

// Solid plate with striped ends that replaces the status line.
static void alarmPlate(const char *msg, uint8_t fill, uint8_t ink) {
  spr.fillRect(4, 198, 312, 17, fill);
  for (int y = 0; y < 17; y++)
    for (int x = 0; x < 40; x++)
      if (((x + y) / 5) % 2) {
        spr.drawPixel(4 + x, 198 + y, C_BG);
        spr.drawPixel(315 - x, 198 + y, C_BG);
      }
  text(msg, SCREEN_W / 2, 212, F_M, ink, C_BASELINE);
}

static const char *const PAGE_TITLES[] = {"POWER GRID", "SPACE ELEVATOR", "RESOURCE SINK", "TRAINS", "DRONES"};
static const char *const TAB_LABELS[] = {"PWR", "ELV", "SNK", "TRN", "DRN"};
static const int PAGE_COUNT = 5;

// Parts shared by every page. alertMask has bit n set if page n needs attention;
// that page's tab blinks red wherever you are.
static void drawChrome(int page, LinkState link, uint8_t alertMask, bool blinkOn) {
  for (int y = 8; y < SCREEN_H; y += 16)
    for (int x = 8; x < SCREEN_W; x += 16) spr.drawPixel(x, y, C_GRID);

  // Slanted title plate followed by three slashes.
  int tw = textW(PAGE_TITLES[page], F_M);
  for (int r = 0; r < 19; r++) spr.drawFastHLine(4 + (18 - r) / 3, 2 + r, tw + 20, C_CYAN);
  text(PAGE_TITLES[page], 17, 17, F_M, C_BG);
  int px = 4 + tw + 20 + 8;
  for (int i = 0; i < 3; i++) {
    spr.drawLine(px + i * 7, 20, px + i * 7 + 6, 2, C_LINE);
    spr.drawLine(px + i * 7 + 1, 20, px + i * 7 + 7, 2, C_LINE);
  }

  // Link indicator: cyan = live data, amber = waiting for game, red = no connection.
  uint8_t linkColour = link == LINK_OK ? C_CYAN : link == LINK_GAME_DOWN ? C_AMBER : C_RED;
  const char *word = link == LINK_OK ? "ONLINE" : link == LINK_GAME_DOWN ? "STANDBY" : "OFFLINE";
  int lx = 304 - textW(word, F_S);
  text(word, 304, 16, F_S, linkColour, R_BASELINE);
  spr.fillRect(308, 7, 8, 8, linkColour);
  if (lx - 8 > px + 30) spr.drawFastHLine(px + 30, 20, lx - 8 - (px + 30), C_DIM);
  spr.fillRect(lx - 14, 19, 6, 3, C_LINE);

  // Page tabs. Tap one to jump to that page.
  for (int i = 0; i < PAGE_COUNT; i++) {
    int x = 3 + i * TAB_PITCH;
    uint8_t ink;
    if (alertMask & (1 << i)) {
      cutBox(x, TAB_Y, 60, TAB_H, 5, blinkOn ? C_RED : C_DKRED, C_RED);
      ink = blinkOn ? C_BG : C_WHITE;
    } else if (i == page) {
      cutBox(x, TAB_Y, 60, TAB_H, 5, C_CYAN, C_CYAN);
      ink = C_BG;
    } else {
      cutBox(x, TAB_Y, 60, TAB_H, 5, C_PANEL, C_DIM);
      ink = C_LABEL;
    }
    text(TAB_LABELS[i], x + 30, TAB_Y + 15, F_S, ink, C_BASELINE);
  }
}

// Centred notice with a moving light, used when there is no data to show.
static void drawMessage(const char *line1, const char *line2, const char *line3) {
  frame(10, 44, 300, 132);
  text(line1, SCREEN_W / 2, 86, F_L, C_CYAN, C_BASELINE);
  text(line2, SCREEN_W / 2, 112, F_S, C_WHITE, C_BASELINE);
  text(line3, SCREEN_W / 2, 132, F_S, C_LABEL, C_BASELINE);
  int pos = (millis() / 120) % 24;
  for (int i = 0; i < 24; i++)
    spr.fillRect(90 + i * 6, 150, 4, 8, (i >= pos && i < pos + 3) ? C_CYAN : C_TRACK);
}

// ---------------------------------------------------------------- pages
static const int RING_X = 62, RING_Y = 78, RING_R = 44, RING_LABEL_Y = 139;

static void drawPowerPage(const PowerData &p, bool blinkOn) {
  char buf[48];

  float load = p.cap > 0 ? p.cons / p.cap : 0;
  uint8_t loadColour = load < 0.80f ? C_CYAN : load < 0.95f ? C_AMBER : C_RED;
  // White needle: the draw if every machine ran at once. If that is more than
  // the capacity there is no needle, and MAX USE turns amber.
  bool maxOverCap = p.maxCons > p.cap && p.cap > 0;
  ringGauge(RING_X, RING_Y, RING_R, load, loadColour,
            (p.cap > 0 && !maxOverCap) ? p.maxCons / p.cap : -1.0f);
  snprintf(buf, sizeof(buf), "%d%%", (int)lroundf(constrain(load, 0.0f, 9.99f) * 100));
  ringValue(buf, RING_X, RING_Y);
  text("GRID LOAD", RING_X, RING_LABEL_Y, F_S, C_LABEL, C_BASELINE);

  frame(124, 28, 192, 108);
  fmtPower(p.cons, buf, sizeof(buf));
  dataRow(131, 50, 178, "USAGE", buf, C_WHITE);
  fmtPower(p.cap, buf, sizeof(buf));
  dataRow(131, 76, 178, "CAPACITY", buf);
  fmtPower(p.prod, buf, sizeof(buf));
  dataRow(131, 102, 178, "OUTPUT", buf);
  fmtPower(p.maxCons, buf, sizeof(buf));
  dataRow(131, 128, 178, "MAX USE", buf, maxOverCap ? C_AMBER : C_CYAN);

  frame(4, 145, 312, 50, "BATTERY");
  if (p.hasBatt) {
    snprintf(buf, sizeof(buf), "%d%%", (int)lroundf(p.battPct));
    text(buf, 306, 164, F_M, C_WHITE, R_BASELINE);
    uint8_t battColour = p.battPct > 50 ? C_CYAN : p.battPct > 20 ? C_AMBER : C_RED;
    segBar(14, 167, 292, 11, p.battPct / 100.0f, battColour);
    if (p.battDiff < -0.05f) snprintf(buf, sizeof(buf), "DRAINING  EMPTY IN %s", p.battTime);
    else if (p.battDiff > 0.05f && p.battPct < 99.9f) snprintf(buf, sizeof(buf), "CHARGING  FULL IN %s", p.battTime);
    else snprintf(buf, sizeof(buf), p.battPct >= 99.9f ? "FULL" : "IDLE");
    text(buf, 14, 191, F_S, p.battDiff < -0.05f ? C_AMBER : C_LABEL);
  } else {
    text("NONE CONNECTED", 14, 180, F_S, C_LABEL);
  }

  if (p.tripped > 0) {
    if (p.tripped == 1) snprintf(buf, sizeof(buf), "FUSE TRIPPED");
    else snprintf(buf, sizeof(buf), "%u FUSES TRIPPED", min(p.tripped, (uint16_t)99));
    alarmPlate(buf, blinkOn ? C_RED : C_DKRED, blinkOn ? C_BG : C_WHITE);
  } else {
    snprintf(buf, sizeof(buf), "%u CIRCUIT%s  //  ALL FUSES OK", min(p.circuits, (uint16_t)999), p.circuits == 1 ? "" : "S");
    statusLine(buf);
  }
}

static void drawElevatorPage(const ElevData &e) {
  if (!e.present) {
    drawMessage("NOT BUILT", "NO SPACE ELEVATOR IN THIS SAVE", "");
    statusLine("NOTHING TO REPORT", C_LABEL);
    return;
  }
  if (e.done || e.count == 0) {
    drawMessage(e.done ? "FULLY UPGRADED" : "NO ACTIVE PHASE",
                e.done ? "PROJECT ASSEMBLY IS COMPLETE" : "NOTHING IS DUE FOR DELIVERY", "");
    statusLine(e.done ? "ALL PHASES DELIVERED" : "NOTHING TO REPORT", C_LABEL);
    return;
  }
  char buf[48], have[20], total[20];
  int64_t sumHave = 0, sumTotal = 0;
  frame(4, 28, 312, 166);
  for (int i = 0; i < e.count; i++) {
    const ElevPart &part = e.parts[i];
    int y = 34 + i * 40;
    bool complete = part.total > 0 && part.have >= part.total;
    fmtThousands(part.have, have, sizeof(have));
    fmtThousands(part.total, total, sizeof(total));
    snprintf(buf, sizeof(buf), "%s / %s", have, total);
    textFit(part.name, 14, y + 14, F_S, C_WHITE, 284 - textW(buf, F_S));
    text(buf, 306, y + 14, F_S, complete ? C_WHITE : C_LABEL, R_BASELINE);
    float fraction = part.total > 0 ? (float)part.have / part.total : 0;
    segBar(14, y + 19, 292, 11, fraction, complete ? C_WHITE : C_LINE);
    sumHave += min(part.have, part.total);
    sumTotal += part.total;
  }
  if (e.ready) {
    alarmPlate("READY TO LAUNCH", C_CYAN, C_BG);
  } else {
    int pct = sumTotal > 0 ? (int)(sumHave * 100 / sumTotal) : 0;
    snprintf(buf, sizeof(buf), "PHASE DELIVERY  //  %d%% COMPLETE", pct);
    statusLine(buf);
  }
}

static void drawSinkPage(const SinkData &s) {
  if (!s.present) {
    drawMessage("NO SINK DATA", "BUILD AN AWESOME SINK", "TO SEE POINTS HERE");
    statusLine("NOTHING TO REPORT", C_LABEL);
    return;
  }
  char buf[48], num[28];
  // The ring shows progress to the next coupon; the count sits in the middle.
  ringGauge(RING_X, RING_Y, RING_R, s.pct / 100.0f, C_CYAN);
  snprintf(buf, sizeof(buf), "%ld", (long)constrain(s.coupons, (int32_t)0, (int32_t)9999));
  ringValue(buf, RING_X, RING_Y, true);
  text("COUPONS", RING_X, RING_LABEL_Y, F_S, C_LABEL, C_BASELINE);

  frame(124, 28, 192, 82);
  snprintf(buf, sizeof(buf), "%.1f%%", s.pct);
  dataRow(134, 50, 172, "NEXT COUPON", buf, C_WHITE);
  fmtThousands(s.toNext, num, sizeof(num));
  dataRow(134, 76, 172, textW(num, F_M) <= 96 ? "PTS TO GO" : "", num);
  fmtThousands(s.rate, num, sizeof(num));
  dataRow(134, 102, 172, textW(num, F_M) <= 96 ? "PTS / MIN" : "", num);

  // Recent points-per-minute history as stacked blocks; the newest column is white.
  frame(4, 145, 312, 50, "HISTORY");
  if (s.graphCount > 0) {
    int32_t peak = 1;
    for (int i = 0; i < s.graphCount; i++) peak = max(peak, s.graph[i]);
    for (int i = 0; i < s.graphCount; i++) {
      int h = max((int)((int64_t)max(s.graph[i], (int32_t)0) * 30 / peak), 3);
      for (int b = 0; b < h; b += 4)
        spr.fillRect(160 + i * 15, 190 - b - 3, 11, 3, i == s.graphCount - 1 ? C_WHITE : C_LINE);
    }
  }
  fmtThousands(s.total, num, sizeof(num));
  snprintf(buf, sizeof(buf), "TOTAL  //  %s PTS", num);
  statusLine(buf);
}

// Trains and drones use the same page: a gauge of how many are running
// normally, and a list of the ones that need attention.
static void drawFleetPage(const FleetData &f, const char *noun, const char *okWord,
                          bool showFlying) {
  char buf[48];
  if (f.total == 0) {
    snprintf(buf, sizeof(buf), "NO %sS", noun);
    drawMessage(buf, "NONE FOUND IN THIS SAVE", "");
    statusLine("NOTHING TO REPORT", C_LABEL);
    return;
  }
  ringGauge(RING_X, RING_Y, RING_R, (float)f.ok / f.total, f.alertCount ? C_AMBER : C_CYAN);
  snprintf(buf, sizeof(buf), "%u/%u", f.ok, f.total);
  ringValue(buf, RING_X, RING_Y);
  text(okWord, RING_X, RING_LABEL_Y, F_S, C_LABEL, C_BASELINE);
  if (showFlying) {
    snprintf(buf, sizeof(buf), "%u IN FLIGHT", f.flying);
    text(buf, RING_X, 158, F_S, C_CYAN, C_BASELINE);
  }

  frame(124, 28, 192, 166, "ALERTS");
  if (f.alertCount == 0) {
    spr.drawRect(192, 84, 56, 56, C_DIM);
    for (int k = 0; k < 3; k++) {
      spr.drawLine(206, 112 + k, 216, 122 + k, C_CYAN);
      spr.drawLine(216, 122 + k, 236, 100 + k, C_CYAN);
    }
    text("ALL CLEAR", 220, 164, F_M, C_CYAN, C_BASELINE);
    snprintf(buf, sizeof(buf), "%s NETWORK  //  NOMINAL", noun);
    statusLine(buf);
    return;
  }
  for (int i = 0; i < f.alertCount; i++) {
    int y = 48 + i * 29;
    const char *why = f.alerts[i].why;
    bool severe = strcmp(why, "DERAILED") == 0 || strcmp(why, "NO FUEL") == 0;
    uint8_t colour = severe ? C_RED : C_AMBER;
    spr.fillRect(132, y, 3, 25, colour);
    textFit(f.alerts[i].name, 140, y + 11, F_S, C_WHITE, 168);
    textFit(why, 140, y + 24, F_S, colour, 168);
  }
  int needing = f.alertCount + f.more;
  if (f.more > 0) snprintf(buf, sizeof(buf), "+ %u MORE NOT SHOWN", f.more);
  else snprintf(buf, sizeof(buf), "%d %s%s ATTENTION", needing, noun, needing == 1 ? " NEEDS" : "S NEED");
  statusLine(buf, C_AMBER);
}

// Draws one complete screen into the sprite. The caller pushes it to the panel.
static void drawScreen(int page, const Summary &s, LinkState link, bool blinkOn) {
  uint8_t alertMask = 0;
  if (link == LINK_OK) {
    if (s.power.tripped > 0) alertMask |= 1 << 0;
    if (s.trains.alertCount > 0) alertMask |= 1 << 3;
    if (s.drones.alertCount > 0) alertMask |= 1 << 4;
  }
  spr.fillSprite(C_BG);
  drawChrome(page, link, alertMask, blinkOn);
  static char line[64];
  switch (link) {
    case LINK_WIFI_DOWN:
      snprintf(line, sizeof(line), "NETWORK: %.24s", WIFI_SSID);
      drawMessage("CONNECTING TO WI-FI", line, "NEEDS A 2.4 GHZ NETWORK");
      statusLine("SEARCHING", C_LABEL);
      break;
    case LINK_RELAY_DOWN:
      snprintf(line, sizeof(line), "LOOKING FOR %s:%d", RELAY_HOST, RELAY_PORT);
      drawMessage("RELAY NOT FOUND", line, "IS frm_relay.py RUNNING ON THE PC?");
      statusLine("NO SIGNAL FROM RELAY", C_LABEL);
      break;
    case LINK_GAME_DOWN:
      drawMessage("WAITING FOR GAME", "LOAD A SAVE, THEN TYPE IN CHAT:", "/frm http start");
      statusLine("STANDING BY", C_LABEL);
      break;
    case LINK_OK:
      switch (page) {
        case 0: drawPowerPage(s.power, blinkOn); break;
        case 1: drawElevatorPage(s.elev); break;
        case 2: drawSinkPage(s.sink); break;
        case 3: drawFleetPage(s.trains, "TRAIN", "ON SCHEDULE", false); break;
        default: drawFleetPage(s.drones, "DRONE", "OPERATING", true); break;
      }
      break;
  }
}

// ---------------------------------------------------------------- touch
// Converts a raw touch reading to screen pixels for the configured rotation.
static void touchToScreen(const TS_Point &p, int &x, int &y) {
  x = map(p.x, TOUCH_RAW_X_MIN, TOUCH_RAW_X_MAX, 0, SCREEN_W - 1);
  y = map(p.y, TOUCH_RAW_Y_MIN, TOUCH_RAW_Y_MAX, 0, SCREEN_H - 1);
  if (SCREEN_ROTATION == 3) { x = SCREEN_W - 1 - x; y = SCREEN_H - 1 - y; }
  if (TOUCH_SWAP_LEFT_RIGHT) x = SCREEN_W - 1 - x;
  x = constrain(x, 0, SCREEN_W - 1);
  y = constrain(y, 0, SCREEN_H - 1);
}

// Reports a completed gesture as the page to show next, or -1 for none.
// Swipe left/right steps through the pages; a tap on a tab along the bottom
// jumps to it; a tap near the left or right edge steps back or forward.
static int readPageGesture(int page) {
  static bool wasDown = false;
  static int startX = 0, startY = 0, lastX = 0;
  static uint32_t lastSeenMs = 0;
  const uint32_t RELEASE_DEBOUNCE_MS = 60;  // resistive panels drop out briefly mid-swipe

  if (touch.touched()) {
    int x, y;
    touchToScreen(touch.getPoint(), x, y);
    if (!wasDown) { wasDown = true; startX = x; startY = y; }
    lastX = x;
    lastSeenMs = millis();
    return -1;
  }
  if (wasDown && millis() - lastSeenMs > RELEASE_DEBOUNCE_MS) {
    wasDown = false;
    int dx = lastX - startX;
    if (dx <= -SWIPE_MIN_PX) return (page + 1) % PAGE_COUNT;               // swipe left
    if (dx >= SWIPE_MIN_PX) return (page + PAGE_COUNT - 1) % PAGE_COUNT;   // swipe right
    if (startY >= SCREEN_H - TAB_TOUCH_H)                                  // tap a tab
      return constrain((startX - 3) / TAB_PITCH, 0, PAGE_COUNT - 1);
    if (startX < TAP_EDGE_PX) return (page + PAGE_COUNT - 1) % PAGE_COUNT; // tap left edge
    if (startX > SCREEN_W - TAP_EDGE_PX) return (page + 1) % PAGE_COUNT;   // tap right edge
  }
  return -1;
}

// ---------------------------------------------------------------- boot screens
// Colour check: lets the owner confirm the panel settings for their board variant.
static void showColourCheck() {
  struct { const char *label; uint16_t colour; } bars[] = {
    {"RED", TFT_RED}, {"GREEN", TFT_GREEN}, {"BLUE", TFT_BLUE},
    {"CYAN", palette[C_CYAN]}, {"WHITE", TFT_WHITE}};
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(MC_DATUM);
  for (int i = 0; i < 5; i++) {
    tft.fillRect(i * 64, 0, 64, 150, bars[i].colour);
    tft.setTextColor(TFT_BLACK);
    tft.drawString(bars[i].label, i * 64 + 32, 75, 2);
  }
  tft.setTextColor(TFT_WHITE);
  tft.drawString("Labels should match their colours.", SCREEN_W / 2, 175, 2);
  tft.drawString("Hold the screen now for the touch test.", SCREEN_W / 2, 198, 2);
  tft.drawString("Satisfactory CYD display 0.4.1", SCREEN_W / 2, 224, 2);
}

// Touch test: shows raw readings and a dot under the stylus. Reset to leave.
static void runTouchTest() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("TOUCH TEST - press RST on the board to exit", 6, 4, 2);
  tft.drawString("Touch each corner and note the raw X and Y.", 6, 22, 2);
  for (;;) {
    if (touch.touched()) {
      TS_Point p = touch.getPoint();
      int x, y;
      touchToScreen(p, x, y);
      char buf[48];
      snprintf(buf, sizeof(buf), "raw X %4d   raw Y %4d   ", p.x, p.y);
      tft.setTextPadding(300);
      tft.drawString(buf, 6, 44, 2);
      tft.fillCircle(x, y, 3, palette[C_CYAN]);
    }
    delay(20);
  }
}

// ---------------------------------------------------------------- setup / loop
static void setLed(bool red) {
  digitalWrite(PIN_LED_R, red ? LOW : HIGH);   // active LOW
}

void setup() {
  Serial.begin(115200);

  pinMode(PIN_LED_R, OUTPUT); pinMode(PIN_LED_G, OUTPUT); pinMode(PIN_LED_B, OUTPUT);
  digitalWrite(PIN_LED_R, HIGH); digitalWrite(PIN_LED_G, HIGH); digitalWrite(PIN_LED_B, HIGH);

  tft.init();
  tft.setRotation(SCREEN_ROTATION);
  ledcSetup(BACKLIGHT_PWM_CHANNEL, 5000, 8);
  ledcAttachPin(PIN_BACKLIGHT, BACKLIGHT_PWM_CHANNEL);
  ledcWrite(BACKLIGHT_PWM_CHANNEL, constrain(BACKLIGHT_PERCENT, 10, 100) * 255 / 100);

  SPI.begin(PIN_TOUCH_CLK, PIN_TOUCH_MISO, PIN_TOUCH_MOSI, PIN_TOUCH_CS);
  touch.begin();
  touch.setRotation(1);

  // Allocate the frame sprite before Wi-Fi starts, while a large block is free.
  spr.setColorDepth(4);
  if (!spr.createSprite(SCREEN_W, SCREEN_H)) {
    tft.fillScreen(TFT_RED);
    tft.drawString("Out of memory for display buffer", 10, 10, 2);
    for (;;) delay(1000);
  }
  spr.createPalette(palette, 16);

  showColourCheck();
  uint32_t heldSince = 0;
  for (uint32_t start = millis(); millis() - start < 3000;) {
    if (touch.touched()) {
      if (!heldSince) heldSince = millis();
      if (millis() - heldSince > 800) runTouchTest();
    } else {
      heldSince = 0;
    }
    delay(20);
  }

  summaryMutex = xSemaphoreCreateMutex();
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  xTaskCreatePinnedToCore(fetchTask, "fetch", 8192, nullptr, 1, nullptr, 0);
}

void loop() {
  static int page = 0;
  static uint32_t lastDrawMs = 0;
  static Summary local;
  bool redraw = false;

  int target = readPageGesture(page);
  if (target >= 0 && target != page) {
    page = target;
    redraw = true;
  }

  uint32_t now = millis();
  if (redraw || now - lastDrawMs >= 250) {
    lastDrawMs = now;
    xSemaphoreTake(summaryMutex, portMAX_DELAY);
    local = sharedSummary;
    xSemaphoreGive(summaryMutex);

    bool blinkOn = (now / 500) % 2 == 0;
    LinkState link = currentLink(local);
    drawScreen(page, local, link, blinkOn);
    spr.pushSprite(0, 0);

    bool fuse = link == LINK_OK && local.power.tripped > 0;
    bool train = link == LINK_OK && (local.trains.alertCount > 0 || local.drones.alertCount > 0);
    // Fuse: fast blink. Train or drone alert only: one short flash every two seconds.
    bool ledOn = fuse ? blinkOn : train ? (now % 2000) < 250 : false;
    setLed(LED_ALERTS && ledOn);
  }
  delay(10);
}
