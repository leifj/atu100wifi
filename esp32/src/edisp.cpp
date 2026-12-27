#ifdef EDISP

#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Fonts/TomThumb.h>
#include "edisp.h"

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET -1
#define OLED_ADDRESS 0x3C
#define HEADER_WIDTH 21  // 128px / 6px per char in the classic 6x8 font

// Tom Thumb body rows: 3x5 glyphs, ~6px tall band, 8px row pitch.
#define TINY_GLYPH_H 5
#define TINY_BASELINE 5     // cursor y for a row whose top is at 0
#define LEFT_VALUE_X 20
#define RIGHT_LABEL_X 66
#define RIGHT_VALUE_X 86
// Body row tops. Rules sit at y=10 and y=35.
static const int ROW_RF1 = 13;
static const int ROW_RF2 = 21;
static const int ROW_RF3 = 29;
static const int ROW_NET = 39;
static const int ROW_STATE = 47;

static Adafruit_SSD1306 oled(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire1, OLED_RESET);
static bool firstRender = true;
static uint32_t lastHash = 0;

// --- classic font (header row) ---------------------------------------------

// Copy text into a fixed-width line buffer at a given column.
static void compose(char *line, int col, const char *text) {
  if (col < 0 || col >= HEADER_WIDTH) return;
  size_t n = strlen(text);
  if (col + n > HEADER_WIDTH) n = HEADER_WIDTH - col;
  memcpy(line + col, text, n);
}

// Print exactly HEADER_WIDTH characters so shorter updates erase leftovers
// without clearing (and therefore without flicker).
static void printHeaderLine(const char *text) {
  char line[HEADER_WIDTH + 1];
  memset(line, ' ', HEADER_WIDTH);
  line[HEADER_WIDTH] = '\0';
  size_t n = strlen(text);
  if (n > HEADER_WIDTH) n = HEADER_WIDTH;
  memcpy(line, text, n);
  oled.setFont();
  oled.setTextSize(1);
  oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(0, 0);
  oled.print(line);
}

// --- Tom Thumb (body rows) --------------------------------------------------

// Pixel width of a string in the tiny font (space is only 2px, chars ~4px).
static int tinyWidth(const char *s) {
  const GFXfont *f = &TomThumb;
  int w = 0;
  for (const char *p = s; *p; ++p) {
    uint8_t c = (uint8_t)*p;
    if (c < f->first || c > f->last) continue;
    w += f->glyph[c - f->first].xAdvance;
  }
  return w;
}

static void drawTiny(int x, int top, const char *text) {
  oled.setFont(&TomThumb);
  oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(x, top + TINY_BASELINE);
  oled.print(text);
}

// Black out a row band before redrawing it. The SSD1306 buffer is composited
// in RAM, so erase + redraw within one frame never reaches the glass.
static void clearBand(int top) {
  oled.fillRect(0, top, SCREEN_WIDTH, TINY_GLYPH_H + 1, SSD1306_BLACK);
}

// Draw text on the left and another piece right-aligned on the same row.
static void drawSplitRow(int top, const char *left, const char *right) {
  clearBand(top);
  drawTiny(0, top, left);
  if (right && right[0]) {
    int x = SCREEN_WIDTH - tinyWidth(right);
    int minX = tinyWidth(left) + 4;
    if (x < minX) x = minX;
    drawTiny(x, top, right);
  }
}

// Two-column row: label at a fixed column, value after a fixed gap. If the
// value would overflow its column it shifts left (keeping the gap after the
// label) so readings such as "12.3uH" or "1023pF" are never truncated.
static void drawPairRow(int top, const char *lLabel, const char *lValue,
                        const char *rLabel, const char *rValue) {
  clearBand(top);
  drawTiny(0, top, lLabel);
  int lw = tinyWidth(lLabel);
  int x = LEFT_VALUE_X;
  int maxX = RIGHT_LABEL_X - 4 - tinyWidth(lValue);
  int minX = lw + 4;
  if (x > maxX) x = maxX;
  if (x < minX) x = minX;
  drawTiny(x, top, lValue);

  drawTiny(RIGHT_LABEL_X, top, rLabel);
  int rw = tinyWidth(rLabel);
  int rx = RIGHT_VALUE_X;
  int rMaxX = SCREEN_WIDTH - tinyWidth(rValue);
  int rMinX = RIGHT_LABEL_X + rw + 4;
  if (rx > rMaxX) rx = rMaxX;
  if (rx < rMinX) rx = rMinX;
  drawTiny(rx, top, rValue);
}

// Format a metric value, appending its unit unless the ATU has no value.
static void formatMetric(char *dst, size_t len, const char *value, const char *unit) {
  if (!value || value[0] == '\0' || strcmp(value, "--") == 0) {
    snprintf(dst, len, "--");
  } else {
    snprintf(dst, len, "%s%s", value, unit);
  }
}

bool edispBegin(int sda, int scl, uint32_t freq) {
  Wire1.begin(sda, scl, freq);
  if (!oled.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS)) {
    return false;
  }
  oled.clearDisplay();
  oled.setFont();
  oled.setTextSize(1);
  oled.setTextColor(SSD1306_WHITE);
  oled.display();
  firstRender = true;
  return true;
}

void edispSplash(const char *line1, const char *line2) {
  int16_t x1, y1;
  uint16_t w, h;

  oled.clearDisplay();
  oled.setFont();
  oled.setTextSize(1);
  oled.setTextColor(SSD1306_WHITE);

  oled.getTextBounds(line1, 0, 0, &x1, &y1, &w, &h);
  oled.setCursor((SCREEN_WIDTH - w) / 2, 20);
  oled.print(line1);

  if (line2) {
    oled.getTextBounds(line2, 0, 0, &x1, &y1, &w, &h);
    oled.setCursor((SCREEN_WIDTH - w) / 2, 36);
    oled.print(line2);
  }

  oled.display();
  firstRender = true;
}

void edispRender(const AtuStatus &s, bool force) {
  char line[HEADER_WIDTH + 1];

  // Cheap change detector: redraw on real changes, plus ~1 Hz for uptime.
  char sig[192];
  snprintf(sig, sizeof(sig), "%d%d%d%d%d%d%d%d%s%s%s%s%s%s%s%d%lu",
           s.valid, s.power, s.autoMode, s.txing, s.tuning, s.resetting,
           s.wifiConnected, s.rssi,
           s.pwrIn, s.pwrOut, s.swr, s.efficiency, s.inductance, s.capacitance,
           s.ip, s.uptime / 1000);
  uint32_t h = 2166136261u;
  for (const char *p = sig; *p; ++p) {
    h ^= (uint8_t)*p;
    h *= 16777619u;
  }
  if (!force && !firstRender && h == lastHash) return;
  lastHash = h;

  const bool haveData = s.power && s.valid;

  // Header (classic font): name, tuning mode, power state.
  memset(line, ' ', HEADER_WIDTH);
  line[HEADER_WIDTH] = '\0';
  compose(line, 0, "ATU-100");
  compose(line, 11, s.valid ? (s.autoMode ? "AUTO" : "MAN") : "----");
  compose(line, 18, s.power ? "ON" : "OFF");
  printHeaderLine(line);

  char lval[12];
  char rval[12];

  // Two-column RF grid (tiny font).
  formatMetric(lval, sizeof(lval), haveData ? s.swr : "--", "");
  formatMetric(rval, sizeof(rval), haveData ? s.pwrIn : "--", "W");
  drawPairRow(ROW_RF1, "SWR", lval, "IN", rval);

  formatMetric(lval, sizeof(lval), haveData ? s.pwrOut : "--", "W");
  formatMetric(rval, sizeof(rval), haveData ? s.efficiency : "--", "%");
  drawPairRow(ROW_RF2, "OUT", lval, "EFF", rval);

  formatMetric(lval, sizeof(lval), haveData ? s.inductance : "--", "uH");
  formatMetric(rval, sizeof(rval), haveData ? s.capacitance : "--", "pF");
  drawPairRow(ROW_RF3, "L", lval, "C", rval);

  // Network: IP on the left, signal right-aligned when it fits.
  char net[24];
  bool netOk = s.wifiConnected && s.ip[0];
  if (netOk) {
    snprintf(net, sizeof(net), "%s", s.ip);
  } else {
    snprintf(net, sizeof(net), "WiFi disconnected");
  }
  char rssi[10];
  snprintf(rssi, sizeof(rssi), "%ddBm", s.rssi);
  drawSplitRow(ROW_NET, net, netOk ? rssi : "");

  // Tuner state on the left, uptime right-aligned.
  const char *state;
  if (!s.power) {
    state = "POWER OFF";
  } else if (!s.valid) {
    state = "WAIT ATU";
  } else if (s.resetting) {
    state = "RESET...";
  } else if (s.tuning) {
    state = "TUNING...";
  } else if (s.txing) {
    state = "TRANSMIT";
  } else {
    state = "READY";
  }

  char up[16];
  unsigned long secs = s.uptime / 1000;
  if (secs >= 3600) {
    snprintf(up, sizeof(up), "%luh%02lum", secs / 3600, (secs % 3600) / 60);
  } else if (secs >= 60) {
    snprintf(up, sizeof(up), "%lum%02lus", secs / 60, secs % 60);
  } else {
    snprintf(up, sizeof(up), "%lus", secs);
  }
  char uptime[20];
  snprintf(uptime, sizeof(uptime), "UP %s", up);
  drawSplitRow(ROW_STATE, state, uptime);

  if (firstRender) {
    oled.drawFastHLine(0, 10, SCREEN_WIDTH, SSD1306_WHITE);
    oled.drawFastHLine(0, 35, SCREEN_WIDTH, SSD1306_WHITE);
  }

  oled.display();
  firstRender = false;
}

#endif
