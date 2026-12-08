// Sailor's Pet Supplies stockroom monitor: 3.5" ILI9488 (320x480), works on ESP32 DevKit and ESP32-S3 DevKitC-1
//
// Classic ESP32 DevKit : SCK=18  MOSI=23  CS=5   DC=27
// ESP32-S3 DevKitC-1   : SCK=12  MOSI=11  CS=10  DC=14
// Both: RESET->3V3  LED->3V3  VCC->5V  GND->GND  (touch pins and MISO not used)
// PIR AM312 : VCC->3V3  GND->GND  OUT->26  (HIGH = motion -> short beeps)
// Buzzer    : active buzzer driven by an NPN transistor, IN->25
// Button    : GPIO 32 -> GND (INPUT_PULLUP), press to toggle motion beeps
// DS18B20   : DATA->GPIO 13, VCC->3V3, GND->GND, 4.7 kOhm pull-up DATA->3V3
//             (test sensor only: logged to Serial, display still uses the DHT11)
// Alarm when temp > 35 C, humidity > 85%, MQ-2 DANGER, or enabled motion
// Dashboard (cloud.h): sends readings every 30 s; its reply can pause the PIR or mute the buzzer
#include <Arduino.h>
#include <LovyanGFX.hpp>
#include <DHT.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <math.h>
#include "logo.h"
#include "cloud.h"   // WiFi + dashboard (fill in the settings at the top of cloud.h)

#if CONFIG_IDF_TARGET_ESP32S3
  #define PIN_SCK  12
  #define PIN_MOSI 11
  #define PIN_CS   10
  #define PIN_DC   14
#else
  #define PIN_SCK  18
  #define PIN_MOSI 23
  #define PIN_CS   5
  #define PIN_DC   27
#endif

constexpr uint8_t PIN_DHT11 = 4;
constexpr uint8_t PIN_MQ2_AO = 34;
constexpr uint8_t PIN_PIR    = 26;   // AM312 OUT: HIGH when motion is detected
constexpr uint8_t PIN_BUZZER = 25;   // buzzer driver input (use a transistor, not direct GPIO)
constexpr uint8_t PIN_MUTE_BTN = 32; // push button to GND: toggle motion beeps
constexpr uint8_t PIN_DS18B20 = 13;  // 1-Wire DATA (needs a ~2-4.7 kOhm pull-up to 3V3)
constexpr uint8_t DHT_TYPE = DHT11;

// Diagnostic: GPIOs free on the classic ESP32 DevKit in this project.
static const uint8_t DS_SCAN_PINS[] = {
  13, 15, 2, 0, 16, 17, 21, 22, 33, 19, 12, 14,
  4, 5, 18, 23, 25, 26, 27, 32
};
uint8_t dsActivePin = PIN_DS18B20;

// DS18B20 test readout: non-blocking, so the display/buzzer loop is never delayed.
constexpr unsigned long DS18B20_READ_MS    = 2000UL;  // start a conversion every 2 s
constexpr unsigned long DS18B20_CONVERT_MS = 800UL;   // 12-bit conversion takes up to 750 ms

// Buzzer alarm thresholds
constexpr float TEMP_ALARM_C  = 35.0f;
constexpr float HUM_ALARM_PCT = 85.0f;
constexpr unsigned long MOTION_HOLD_MS = 3000UL;  // latch motion briefly after OUT goes low
constexpr unsigned long BTN_DEBOUNCE_MS = 50UL;

constexpr bool BUZZER_ACTIVE     = true;   // false = passive buzzer (uses tone() instead)
constexpr bool BUZZER_ACTIVE_LOW = false;  // true if your module turns ON when IN is LOW

// Calibration. Offset = reference reading - sensor reading.
constexpr float TEMP_OFFSET = 0.0;      // C
constexpr float HUM_OFFSET  = 0.0;      // %

// MQ-2 smoke/gas. Levels are the rise above the clean-air baseline (ADC 0-4095).
constexpr unsigned long GAS_WARMUP_MS = 20000;  // heater warm-up
constexpr unsigned long GAS_SAMPLE_MS = 100;    // read speed
constexpr int GAS_WARN_RISE   = 100;
constexpr int GAS_DANGER_RISE = 250;
constexpr int GAS_DANGER_ABS  = 3000;           // alarm at this raw value no matter what

// Screen rotation: dashboard for DASH_MS, then the logo screen for LOGO_MS, and repeat.
// The logo screen is skipped (and left immediately) while a gas alarm is active.
constexpr unsigned long DASH_MS = 5UL * 60UL * 1000UL;   // 5 minutes
constexpr unsigned long LOGO_MS = 30UL * 1000UL;         // 30 seconds (use 300000UL for 5 minutes)

DHT dht(PIN_DHT11, DHT_TYPE);

OneWire ds18b20Wire(PIN_DS18B20);
DallasTemperature ds18b20(&ds18b20Wire);
bool ds18b20Found = false;

class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ILI9488 _panel;
  lgfx::Bus_SPI       _bus;
public:
  LGFX() {
    {
      auto cfg = _bus.config();
      cfg.spi_host    = SPI3_HOST;
      cfg.spi_mode    = 0;
      cfg.freq_write  = 10000000;     // slow and safe for breadboard wires
      cfg.freq_read   = 8000000;
      cfg.spi_3wire   = false;
      cfg.use_lock    = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk    = PIN_SCK;
      cfg.pin_mosi    = PIN_MOSI;
      cfg.pin_miso    = -1;       // not used
      cfg.pin_dc      = PIN_DC;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs          = PIN_CS;
      cfg.pin_rst         = -1;       // RESET tied to 3V3
      cfg.pin_busy        = -1;
      cfg.panel_width     = 320;
      cfg.panel_height    = 480;
      cfg.memory_width    = 320;
      cfg.memory_height   = 480;
      cfg.offset_x        = 0;
      cfg.offset_y        = 0;
      cfg.offset_rotation = 0;
      cfg.readable        = false;
      cfg.invert          = false;
      cfg.rgb_order       = false;    // set true if red and blue are swapped
      cfg.dlen_16bit      = false;
      cfg.bus_shared      = true;
      _panel.config(cfg);
    }
    setPanel(&_panel);
  }
};

static LGFX tft;

// ---------- Colors (RGB565) ----------
constexpr uint16_t makeColor(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}
// Sailor Pets storefront theme: cream background, white cards, green/navy/gold
constexpr uint16_t COL_BG     = makeColor(244, 245, 238);   // cream page
constexpr uint16_t COL_HEADER = makeColor(20, 48, 94);      // navy
constexpr uint16_t COL_CARD   = makeColor(255, 255, 255);
constexpr uint16_t COL_BORDER = makeColor(224, 229, 219);
constexpr uint16_t COL_SHADOW = makeColor(214, 220, 208);   // soft card shadow
constexpr uint16_t COL_TRACK  = makeColor(228, 233, 224);
constexpr uint16_t COL_MUTED  = makeColor(110, 125, 118);
constexpr uint16_t COL_TEXT   = makeColor(255, 255, 255);   // text on navy
constexpr uint16_t COL_INK    = makeColor(20, 48, 94);      // text on cream
constexpr uint16_t COL_GOLD   = makeColor(226, 179, 60);
constexpr uint16_t COL_BRAND  = makeColor(15, 107, 79);     // storefront green
constexpr uint16_t COL_TEMP   = makeColor(224, 124, 52);
constexpr uint16_t COL_HUM    = makeColor(30, 90, 170);
constexpr uint16_t COL_SOFT   = makeColor(170, 185, 210);   // light text on navy
constexpr uint16_t COL_GOOD   = makeColor(40, 170, 95);     // brighter green: dark green looked black on this panel
constexpr uint16_t COL_WARN   = makeColor(226, 160, 30);
constexpr uint16_t COL_BAD    = makeColor(204, 62, 52);

// ---------- Layout (landscape 480 x 320) ----------
constexpr int HEADER_H = 52;

// Left column: temperature and humidity cards
constexpr int LX = 10, LW = 222, LH = 120;
constexpr int Y_TEMP = 62, Y_HUM = 192;

// Right column: air quality card with a ring gauge
constexpr int AQX = 242, RY = 62, RW = 228, RH = 250;
constexpr int GX = AQX + RW / 2, GY = RY + 104;        // gauge center
constexpr int G_OUT = 74, G_IN = 58;                   // gauge ring radius
constexpr int PILL_W = 190, PILL_H = 46;
constexpr int PILL_X = AQX + (RW - PILL_W) / 2, PILL_Y = RY + 190;

constexpr float GAUGE_START = 135;    // bottom-left, then clockwise for 270 degrees

// ---------- Shared state ----------
enum ScreenMode { SCREEN_DASH, SCREEN_LOGO };
ScreenMode screenMode = SCREEN_DASH;
unsigned long modeStart = 0;

bool  dhtOk = true;
float g_temp = NAN, g_hum = NAN;

bool        g_warm = true, g_alert = false;
int         g_raw = 0, g_rise = 0;
const char* g_status = "WARMING UP";
uint16_t    g_color = COL_MUTED;

// Draw caches (reset whenever the dashboard is redrawn from scratch)
int         hdrLastMode = -1;
bool        hdrLastOk = true;
float       gaugeLastAngle = -1;
uint16_t    gaugeLastColor = 0;
const char* gasLastStatus = nullptr;

void resetDrawCaches() {
  hdrLastMode = -1;
  hdrLastOk = !dhtOk;
  gaugeLastAngle = -1;
  gaugeLastColor = 0;
  gasLastStatus = nullptr;
}

// Draws text with a fixed-width background so old text is erased.
void drawText(const char* text, int x, int y, const lgfx::GFXfont* font,
              uint16_t color, uint16_t bg, int datum, int padding) {
  tft.setFont(font);
  tft.setTextDatum(datum);
  tft.setTextPadding(padding);
  tft.setTextColor(color, bg);
  tft.drawString(text, x, y);
}

// White card with a soft shadow, a colored dot and a small label.
void drawCard(int x, int y, int w, int h, const char* label, uint16_t accent) {
  tft.fillRoundRect(x + 2, y + 3, w, h, 10, COL_SHADOW);
  tft.fillRoundRect(x, y, w, h, 10, COL_CARD);
  tft.drawRoundRect(x, y, w, h, 10, COL_BORDER);
  tft.fillCircle(x + 20, y + 19, 4, accent);
  drawText(label, x + 31, y + 12, &fonts::DejaVu12, COL_MUTED, COL_CARD, top_left, 0);
}

// Progress bar at the bottom of a left card (percent: 0-100).
void drawBar(int cardY, float percent, uint16_t color) {
  if (isnan(percent)) percent = 0;
  percent = constrain(percent, 0.0f, 100.0f);
  const int x = LX + 16, w = LW - 32, y = cardY + 96;
  int fillW = (int)(w * percent / 100.0f);
  tft.fillRoundRect(x, y, w, 8, 4, COL_TRACK);
  if (fillW > 0) {
    tft.fillRoundRect(x, y, max(fillW, 8), 8, 4, color);
  }
}

// Big number in a left card.
void drawValue(int cardY, const char* text, uint16_t color) {
  drawText(text, LX + 16, cardY + 28, &fonts::DejaVu56, color, COL_CARD, top_left, LW - 32);
}

// Temperature and humidity numbers and bars from the latest reading.
void drawDht() {
  char text[32];
  const bool valid = dhtOk && !isnan(g_temp) && !isnan(g_hum);
  if (valid) snprintf(text, sizeof(text), "%.1f", g_temp);
  else       snprintf(text, sizeof(text), "--");
  drawValue(Y_TEMP, text, COL_TEMP);
  drawBar(Y_TEMP, valid ? g_temp / 50.0f * 100.0f : 0, COL_TEMP);

  if (valid) snprintf(text, sizeof(text), "%.0f", g_hum);
  else       snprintf(text, sizeof(text), "--");
  drawValue(Y_HUM, text, COL_HUM);
  drawBar(Y_HUM, valid ? g_hum : 0, COL_HUM);
}

// Point on a circle around the gauge center (degrees, clockwise from 3 o'clock).
static void gaugePoint(float deg, float r, int &x, int &y) {
  const float a = deg * 0.0174532925f;
  x = GX + (int)lroundf(cosf(a) * r);
  y = GY + (int)lroundf(sinf(a) * r);
}

// Round end cap for the ring.
static void gaugeCap(float deg, uint16_t color) {
  int x, y;
  gaugePoint(deg, (G_OUT + G_IN) / 2.0f, x, y);
  tft.fillCircle(x, y, (G_OUT - G_IN) / 2, color);
}

// Ring gauge with rounded ends and a warning tick (percent: 0-100).
// Redrawn only when the angle or colour changes.
void drawGauge(float percent, uint16_t color) {
  const float angle = constrain(percent, 0.0f, 100.0f) * 2.7f;
  if (gaugeLastAngle >= 0 && color == gaugeLastColor && fabsf(angle - gaugeLastAngle) <= 1) return;

  // Track
  tft.fillArc(GX, GY, G_OUT, G_IN, GAUGE_START, GAUGE_START + 270, COL_TRACK);
  gaugeCap(GAUGE_START, COL_TRACK);
  gaugeCap(GAUGE_START + 270, COL_TRACK);

  // Fill: always a round dot at the start so a tiny rise never looks like a box
  if (angle > 1) tft.fillArc(GX, GY, G_OUT, G_IN, GAUGE_START, GAUGE_START + angle, color);
  gaugeCap(GAUGE_START, color);
  if (angle > 1) gaugeCap(GAUGE_START + angle, color);

  // Tick marking where WARNING starts
  int x1, y1, x2, y2;
  const float warnDeg = GAUGE_START + 270.0f * GAS_WARN_RISE / GAS_DANGER_RISE;
  gaugePoint(warnDeg, G_OUT + 3, x1, y1);
  gaugePoint(warnDeg, G_OUT + 8, x2, y2);
  tft.drawLine(x1, y1, x2, y2, COL_WARN);
  tft.drawLine(x1 + 1, y1, x2 + 1, y2, COL_WARN);

  gaugeLastAngle = angle;
  gaugeLastColor = color;
}

// Header: logo and name, status and uptime. Turns into a blinking red alert bar.
void drawHeader(bool alert) {
  const bool blink = (millis() / 500) % 2;
  const int mode = alert ? (blink ? 1 : 2) : 0;
  const bool redraw = (mode != hdrLastMode);

  if (redraw) {
    if (alert) {
      uint16_t color = blink ? COL_BAD : makeColor(140, 30, 30);
      tft.fillRect(0, 0, tft.width(), HEADER_H, color);
      drawText("ALERT: SMOKE / GAS DETECTED!", tft.width() / 2, 13,
               &fonts::DejaVu24, COL_TEXT, color, top_center, 0);
    } else {
      tft.fillRect(0, 0, tft.width(), HEADER_H, COL_HEADER);
      tft.fillRect(0, HEADER_H - 3, tft.width(), 3, COL_GOLD);    // gold trim
      tft.pushImage(8, 6, LOGO_SMALL_SIZE, LOGO_SMALL_SIZE, LOGO_SMALL);
      drawText("Sailor's Pet Supplies", 54, 7, &fonts::DejaVu18, COL_TEXT, COL_HEADER, top_left, 0);
      drawText("STOCKROOM MONITOR", 54, 30, &fonts::DejaVu9, COL_GOLD, COL_HEADER, top_left, 0);
    }
    hdrLastMode = mode;
  }
  if (alert) return;

  if (redraw || dhtOk != hdrLastOk) {
    uint16_t color = dhtOk ? COL_GOOD : COL_BAD;
    tft.fillCircle(410, 17, 5, color);
    drawText(dhtOk ? "LIVE" : "NO DHT", 470, 10, &fonts::DejaVu12, COL_TEXT, COL_HEADER, top_right, 56);
    hdrLastOk = dhtOk;
  }
  unsigned long t = millis() / 1000;
  char text[32];
  snprintf(text, sizeof(text), "Uptime %02lu:%02lu:%02lu", t / 3600, (t / 60) % 60, t % 60);
  drawText(text, 470, 28, &fonts::DejaVu12, COL_SOFT, COL_HEADER, top_right, 110);
}

// Gas card: ring gauge, rise number and a colored status pill.
void drawGas(bool warmingUp, int raw, int rise, const char* status, uint16_t color) {
  char text[32];

  drawGauge(warmingUp ? 0 : rise * 100.0f / GAS_DANGER_RISE, color);

  if (warmingUp) snprintf(text, sizeof(text), "--");
  else           snprintf(text, sizeof(text), "+%d", max(rise, 0));
  drawText(text, GX, GY - 28, &fonts::DejaVu40, COL_INK, COL_CARD, top_center, 98);
  drawText(warmingUp ? "WARM-UP" : "RISE", GX, GY + 18, &fonts::DejaVu12, COL_MUTED, COL_CARD, top_center, 80);

  snprintf(text, sizeof(text), "ADC %d", raw);
  drawText(text, AQX + RW - 16, RY + 12, &fonts::DejaVu12, COL_MUTED, COL_CARD, top_right, 64);

  if (status != gasLastStatus) {
    uint16_t textColor = (color == COL_WARN) ? COL_INK : COL_TEXT;
    tft.fillRoundRect(PILL_X, PILL_Y, PILL_W, PILL_H, 23, color);
    drawText(status, PILL_X + PILL_W / 2, PILL_Y + 10, &fonts::DejaVu24, textColor, color, top_center, 0);
    gasLastStatus = status;
  }
}

// Static parts of the dashboard.
void drawLayout() {
  tft.fillScreen(COL_BG);
  drawHeader(false);

  drawCard(LX, Y_TEMP, LW, LH, "TEMPERATURE", COL_TEMP);
  drawCard(LX, Y_HUM,  LW, LH, "HUMIDITY",    COL_HUM);
  drawCard(AQX, RY, RW, RH, "AIR QUALITY", COL_GOOD);

  // Units. The degree sign is not in the font, so draw a small ring.
  const int unitX = LX + LW - 16;
  drawText("C", unitX, Y_TEMP + 12, &fonts::DejaVu12, COL_MUTED, COL_CARD, top_right, 0);
  tft.drawCircle(unitX - 14, Y_TEMP + 15, 2, COL_MUTED);
  drawText("%", unitX, Y_HUM + 12, &fonts::DejaVu12, COL_MUTED, COL_CARD, top_right, 0);
}

// ---------- Logo screen ----------
constexpr int CHIP_Y = 272, CHIP_H = 40, CHIP_W = 148;
constexpr int DOTS_Y = 258;

static int chipX(int i) { return 10 + i * (CHIP_W + 8); }

void drawLogoStrip() {
  char text[32];
  if (dhtOk) snprintf(text, sizeof(text), "%.1f C", g_temp);
  else       snprintf(text, sizeof(text), "-- C");
  drawText(text, chipX(0) + CHIP_W / 2, CHIP_Y + 10, &fonts::DejaVu18, COL_TEMP, COL_CARD, top_center, CHIP_W - 16);

  if (dhtOk) snprintf(text, sizeof(text), "%.0f %%", g_hum);
  else       snprintf(text, sizeof(text), "-- %%");
  drawText(text, chipX(1) + CHIP_W / 2, CHIP_Y + 10, &fonts::DejaVu18, COL_HUM, COL_CARD, top_center, CHIP_W - 16);

  drawText(g_status, chipX(2) + CHIP_W / 2, CHIP_Y + 10, &fonts::DejaVu18, g_color, COL_CARD, top_center, CHIP_W - 16);
}

void drawLogoProgress() {
  const unsigned long el = min(millis() - modeStart, LOGO_MS);
  const int w = (int)((uint64_t)tft.width() * (LOGO_MS - el) / LOGO_MS);
  tft.fillRect(0, 316, tft.width(), 4, COL_TRACK);
  if (w > 0) tft.fillRect(0, 316, w, 4, COL_GOLD);
}

// Small "traveling dots" animation under the name.
void drawLogoDots() {
  static int lastFrame = -1;
  const int frame = (millis() / 220) % 5;
  if (frame == lastFrame) return;
  lastFrame = frame;
  const int cx = tft.width() / 2;
  tft.fillRect(cx - 60, DOTS_Y - 8, 120, 16, COL_BG);
  for (int i = 0; i < 5; i++) {
    const int x = cx - 40 + i * 20;
    if (i == frame) tft.fillCircle(x, DOTS_Y, 5, COL_GOLD);
    else            tft.fillCircle(x, DOTS_Y, 3, COL_TRACK);
  }
}

void drawLogoScreen() {
  tft.fillScreen(COL_BG);
  tft.pushImage((tft.width() - LOGO_BIG_SIZE) / 2, 8, LOGO_BIG_SIZE, LOGO_BIG_SIZE, LOGO_BIG);

  const int ty = min((int)(8 + LOGO_BIG_SIZE + 2), 226);
  drawText("Sailor's Pet Supplies", tft.width() / 2, ty, &fonts::DejaVu18, COL_INK, COL_BG, top_center, 0);
  drawText("STOCKROOM MONITOR", tft.width() / 2, ty + 24, &fonts::DejaVu9, COL_BRAND, COL_BG, top_center, 0);

  for (int i = 0; i < 3; i++) {
    tft.fillRoundRect(chipX(i), CHIP_Y, CHIP_W, CHIP_H, 8, COL_CARD);
    tft.drawRoundRect(chipX(i), CHIP_Y, CHIP_W, CHIP_H, 8, COL_BORDER);
  }
  drawLogoStrip();
  drawLogoProgress();
}

void showDash() {
  screenMode = SCREEN_DASH;
  modeStart = millis();
  resetDrawCaches();
  drawLayout();
  drawDht();
  drawGas(g_warm, g_raw, g_rise, g_status, g_color);
  drawHeader(g_alert);
}

void showLogo() {
  screenMode = SCREEN_LOGO;
  modeStart = millis();
  drawLogoScreen();
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\nSailor's Pet Supplies stockroom monitor starting");

  dht.begin();

  // Scan all free GPIOs so a wrong DATA pin is obvious during testing.
  Serial.println("DS18B20 pin scan:");
  bool dsFoundOnScan = false;
  for (uint8_t pin : DS_SCAN_PINS) {
    OneWire probe(pin);
    if (pin == PIN_DS18B20) {
      Serial.printf("  GPIO %d idle level: %s\n", pin, digitalRead(pin) ? "HIGH" : "LOW");
    }
    uint8_t addr[8];
    if (probe.search(addr)) {
      Serial.printf("  device found on GPIO %d\n", pin);
      if (!dsFoundOnScan) {
        dsFoundOnScan = true;
        dsActivePin = pin;
      }
    }
  }
  if (!dsFoundOnScan) Serial.println("  no device found on any scanned pin");
  else if (dsActivePin != PIN_DS18B20) {
    Serial.printf("Switching DS18B20 from GPIO %d to GPIO %d\n", PIN_DS18B20, dsActivePin);
    ds18b20Wire.begin(dsActivePin);
  }

  ds18b20.begin();
  ds18b20.setWaitForConversion(false);   // conversion runs while loop() keeps going
  ds18b20.setResolution(12);
  const int dsCount = ds18b20.getDeviceCount();
  ds18b20Found = dsCount > 0;
  Serial.printf("DS18B20 on GPIO %d: %d device(s)\n", dsActivePin, dsCount);
  if (ds18b20Found) {
    DeviceAddress addr;
    if (ds18b20.getAddress(addr, 0)) {
      Serial.print("DS18B20 address: ");
      for (uint8_t i = 0; i < 8; i++) Serial.printf("%02X", addr[i]);
      Serial.println();
    }
  } else {
    Serial.println("DS18B20: check VDD/GND, DATA wire and pull-up to 3V3.");
  }

  pinMode(PIN_PIR, INPUT_PULLDOWN);
  pinMode(PIN_MUTE_BTN, INPUT_PULLUP);  // pressed = LOW
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, BUZZER_ACTIVE_LOW ? HIGH : LOW);  // buzzer off at startup
  tft.init();
  tft.setRotation(1);        // landscape; use 3 if the screen is upside down
  Serial.printf("Screen size: %d x %d\n", (int)tft.width(), (int)tft.height());

  // Short splash screen
  tft.fillScreen(COL_BG);
  tft.pushImage((tft.width() - LOGO_BIG_SIZE) / 2, 20, LOGO_BIG_SIZE, LOGO_BIG_SIZE, LOGO_BIG);
  drawText("Stockroom monitor starting...", tft.width() / 2, 240,
           &fonts::DejaVu18, COL_MUTED, COL_BG, top_center, 0);
  delay(1500);

  cloudBegin();   // WiFi and posting run in a background task
  showDash();
}

void loop() {
  static unsigned long lastGasSample = 0, lastGasDraw = 0, lastDhtRead = 0, lastLogoTick = 0;
  static float gasSmooth = -1, gasBase = 0;
  const unsigned long now = millis();

  // AM312 holds OUT high for a couple of seconds after motion;
  // MOTION_HOLD_MS adds a little extra so the beeping doesn't stutter.
  static unsigned long lastMotionAt = 0;
  static int lastPirRaw = -1;
  const int pirRaw = digitalRead(PIN_PIR);
  if (pirRaw != lastPirRaw) {
    Serial.printf("PIR raw -> %s (GPIO %d)\n", pirRaw ? "HIGH" : "LOW", PIN_PIR);
    lastPirRaw = pirRaw;
  }
  if (pirRaw == HIGH) lastMotionAt = now;
  // lastMotionAt == 0 means "no motion seen yet" - don't treat boot-up as motion.
  const bool motionNow = lastMotionAt != 0 && (now - lastMotionAt) < MOTION_HOLD_MS;

  // Gas: read often, smooth lightly, track the clean-air baseline
  if (now - lastGasSample >= GAS_SAMPLE_MS) {
    lastGasSample = now;
    int raw = analogRead(PIN_MQ2_AO);
    if (gasSmooth < 0) {
      gasSmooth = raw;
      gasBase = raw;
    }
    gasSmooth += (raw - gasSmooth) * 0.3f;
    if (gasSmooth < gasBase) gasBase += (gasSmooth - gasBase) * 0.1f;     // follows down quickly
    else                     gasBase += (gasSmooth - gasBase) * 0.0005f;  // follows up very slowly
  }

  // Gas status and screen switching: twice a second
  if (now - lastGasDraw >= 500) {
    lastGasDraw = now;
    g_raw = (int)gasSmooth;
    g_rise = (int)(gasSmooth - gasBase);
    g_warm = now < GAS_WARMUP_MS;

    g_status = "GOOD";
    g_color = COL_GOOD;
    if (g_warm) {
      g_status = "WARMING UP";
      g_color = COL_MUTED;
    } else if (g_rise >= GAS_DANGER_RISE || gasSmooth >= GAS_DANGER_ABS) {
      g_status = "DANGER";
      g_color = COL_BAD;
    } else if (g_rise >= GAS_WARN_RISE) {
      g_status = "WARNING";
      g_color = COL_WARN;
    }
    g_alert = !g_warm && g_color == COL_BAD;

    // Latest values for the dashboard (a failed DHT read is sent as null)
    cloudSet(dhtOk ? g_temp : NAN, dhtOk ? g_hum : NAN, g_raw, g_rise, g_status,
             motionNow && cloudPirEnabled);

    // Alarm always wins; otherwise rotate dashboard <-> logo on the timers
    if (g_alert) {
      if (screenMode == SCREEN_LOGO) showDash();
    } else if (screenMode == SCREEN_DASH && now - modeStart >= DASH_MS) {
      showLogo();
    } else if (screenMode == SCREEN_LOGO && now - modeStart >= LOGO_MS) {
      showDash();
    }

    if (screenMode == SCREEN_DASH) {
      drawGas(g_warm, g_raw, g_rise, g_status, g_color);
      drawHeader(g_alert);
    } else {
      drawLogoStrip();
      drawLogoProgress();
    }

    Serial.printf("MQ-2: %d  baseline: %d  rise: %d  %s\n",
                  g_raw, (int)gasBase, g_rise, g_status);
  }

  // Logo screen animation
  if (screenMode == SCREEN_LOGO && now - lastLogoTick >= 60) {
    lastLogoTick = now;
    drawLogoDots();
  }

  // DS18B20 test: start a conversion, then read it after the conversion window.
  static unsigned long lastDsRequest = 0;
  static bool dsConverting = false;
  if (ds18b20Found) {
    if (!dsConverting && now - lastDsRequest >= DS18B20_READ_MS) {
      ds18b20.requestTemperatures();
      lastDsRequest = now;
      dsConverting = true;
    } else if (dsConverting && now - lastDsRequest >= DS18B20_CONVERT_MS) {
      dsConverting = false;
      const float dsTemp = ds18b20.getTempCByIndex(0);
      if (dsTemp < -120.0f) {
        const char* why = "unknown error";
        switch ((int)dsTemp) {
          case DEVICE_DISCONNECTED_C:       why = "device disconnected"; break;
          case DEVICE_FAULT_OPEN_C:         why = "fault: open circuit"; break;
          case DEVICE_FAULT_SHORTGND_C:     why = "fault: short to GND"; break;
          case DEVICE_FAULT_SHORTVDD_C:     why = "fault: short to VDD"; break;
          case DEVICE_POWER_ON_RESET_C:     why = "power-on reset"; break;
          case DEVICE_INSUFFICIENT_POWER_C: why = "insufficient power"; break;
        }
        Serial.printf("DS18B20 read failed: %s (%.0f)\n", why, dsTemp);
      } else {
        Serial.printf("DS18B20: %.2f C\n", dsTemp);
      }
    }
  }

  // Temperature and humidity: the DHT11 needs about 2 s between reads
  if (now - lastDhtRead >= 2000) {
    lastDhtRead = now;
    const float humidity = dht.readHumidity() + HUM_OFFSET;
    const float temperature = dht.readTemperature() + TEMP_OFFSET;
    dhtOk = !(isnan(humidity) || isnan(temperature));

    if (dhtOk) {
      g_temp = temperature;
      g_hum = humidity;
      Serial.printf("Temperature: %.1f C, Humidity: %.1f%%\n", temperature, humidity);
    } else {
      Serial.println("DHT11 read failed; check its wiring.");
    }
    if (screenMode == SCREEN_DASH) drawDht();
    else                           drawLogoStrip();
  }

  // Button toggles motion beeps; environmental alarms remain active.
  static bool pirEnabled = true;
  static bool btnRaw = false, btnStable = false;
  static unsigned long btnLastChange = 0;
  const bool btnReading = digitalRead(PIN_MUTE_BTN) == LOW;
  if (btnReading != btnRaw) {
    btnRaw = btnReading;
    btnLastChange = now;
  }
  if ((now - btnLastChange) >= BTN_DEBOUNCE_MS && btnReading != btnStable) {
    btnStable = btnReading;
    if (btnStable) {
      pirEnabled = !pirEnabled;
      Serial.println(pirEnabled ? "Motion sensor ON" : "Motion sensor OFF");
    }
  }

  // Buzzer: continuous for temp/humidity/gas alarms, short beeps for motion.
  // An environmental alarm wins if both are active.
  static bool buzzerOn = false;
  const bool tempBad = dhtOk && g_temp > TEMP_ALARM_C;
  const bool humBad  = dhtOk && g_hum  > HUM_ALARM_PCT;
  const bool gasBad  = g_alert;
  const bool envBad  = tempBad || humBad || gasBad;
  const bool beep    = pirEnabled && cloudPirEnabled && motionNow && (now / 250) % 2;
  // Dashboard mute silences the buzzer only; the screen alert stays on
  const bool wantBuzz = !cloudMuted && (envBad || beep);

  if (wantBuzz != buzzerOn) {
    buzzerOn = wantBuzz;
    Serial.printf("Buzzer %s (temp=%s humidity=%s gas=%s motion=%s)\n",
                  wantBuzz ? "ON" : "OFF",
                  tempBad ? "HIGH" : "ok", humBad ? "HIGH" : "ok",
                  gasBad ? "DANGER" : "ok", motionNow ? "YES" : "no");
    if (BUZZER_ACTIVE) {
      const bool level = BUZZER_ACTIVE_LOW ? !wantBuzz : wantBuzz;
      digitalWrite(PIN_BUZZER, level ? HIGH : LOW);
    } else {
      if (wantBuzz) tone(PIN_BUZZER, 2000);
      else          noTone(PIN_BUZZER);
    }
  }
}
