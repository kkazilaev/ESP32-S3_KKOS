/*
  led_control.ino
  ============================================================================
  4th main-menu section: RGB LED control on GPIO 48 (ESP32-S3 onboard pixel,
  neopixelWrite). GPIO 38 is the keypad C3 line and is never touched here.

  Modes (8)
    1 Off
    2 Static Torch (White / Cyan / Blue / Green / Yellow / Orange / Red / Purple)
    3 Breathing
    4 Rainbow Cycle
    5 Strobe / Beacon
    6 Police Flash
    7 Fire / Candle
    8 SOS Signal

  Settings: mode, colour, brightness 10..100 % and effect speed (Slow /
  Normal / Fast) are stored in Preferences namespace "kkos_cfg" as led_mode /
  led_color / led_bright / led_speed. While a mode other than Off is active it
  owns the LED and the powerbank keep-alive pulse is suspended (see
  powerbankKeepAliveService()).
  ============================================================================
*/

enum LedModeId : uint8_t {
  LED_OFF = 0,
  LED_SOLID,
  LED_BREATH,
  LED_RAINBOW,
  LED_STROBE,
  LED_POLICE,
  LED_FIRE,
  LED_SOS,
  LED_MODE_COUNT
};

enum LedSpeedId : uint8_t {
  LED_SPEED_SLOW = 0,
  LED_SPEED_NORMAL,
  LED_SPEED_FAST,
  LED_SPEED_COUNT
};

constexpr uint8_t LED_COLOR_COUNT = 8;
constexpr uint8_t LED_MENU_COUNT = VISIBLE_ITEMS;
const uint8_t LED_COLORS[LED_COLOR_COUNT][3] = {
  {255, 255, 255},   // White
  {0,   220, 255},   // Cyan
  {0,   80,  255},   // Blue
  {0,   255, 0},     // Green
  {255, 200, 0},     // Yellow
  {255, 110, 0},     // Orange
  {255, 0,   0},     // Red
  {190, 0,   255}    // Purple
};
const char* const LED_COLOR_EN[LED_COLOR_COUNT] = {
  "White", "Cyan", "Blue", "Green", "Yellow", "Orange", "Red", "Purple"
};
const char* const LED_MODE_EN[LED_MODE_COUNT] = {
  "Off", "Torch", "Breathing", "Rainbow", "Strobe", "Police", "Fire", "SOS"
};
const char* const LED_SPEED_EN[LED_SPEED_COUNT] = {
  "Slow", "Normal", "Fast"
};

uint8_t ledModeIdx   = LED_OFF;
uint8_t ledColorIdx  = 0;
uint8_t ledBrightPct = 100;
uint8_t ledSpeedIdx  = LED_SPEED_NORMAL;
uint32_t ledLastWrite = 0;

// Menu state
uint8_t ledMenuIndex = 0;
DigitNavState ledDigitNav = {0, 0};

const char* ledModeName(uint8_t idx) {
  if (idx >= LED_MODE_COUNT) idx = 0;
  return LED_MODE_EN[idx];
}

const char* ledColorName(uint8_t idx) {
  if (idx >= LED_COLOR_COUNT) idx = 0;
  return LED_COLOR_EN[idx];
}

const char* ledSpeedName(uint8_t idx) {
  if (idx >= LED_SPEED_COUNT) idx = LED_SPEED_NORMAL;
  return LED_SPEED_EN[idx];
}

// ---------------------------------------------------------------------------
// Output helpers (brightness scaled, rate limited to 40 Hz)
// ---------------------------------------------------------------------------
void ledWriteRaw(uint8_t r, uint8_t g, uint8_t b) {
  uint8_t br = ledBrightPct;
  if (br > 100) br = 100;
  r = (uint8_t)((uint16_t)r * br / 100);
  g = (uint8_t)((uint16_t)g * br / 100);
  b = (uint8_t)((uint16_t)b * br / 100);
  neopixelWrite(PIN_RGB_LED, r, g, b);
}

void ledHsvToRgb(uint16_t hue, uint8_t* r, uint8_t* g, uint8_t* b) {
  uint8_t region = (uint8_t)(hue / 60);
  uint8_t rem = (uint8_t)(hue % 60);
  uint8_t p = 0;
  uint8_t q = (uint8_t)(255 - (255 * rem) / 60);
  uint8_t t = (uint8_t)((255 * rem) / 60);

  switch (region % 6) {
    case 0: *r = 255; *g = t;   *b = p;   break;
    case 1: *r = q;   *g = 255; *b = p;   break;
    case 2: *r = p;   *g = 255; *b = t;   break;
    case 3: *r = p;   *g = q;   *b = 255; break;
    case 4: *r = t;   *g = p;   *b = 255; break;
    default:*r = 255; *g = p;   *b = q;   break;
  }
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------
void ledLoad() {
  cfgPrefs.begin(CFG_NAMESPACE, false);
  uint8_t mode = cfgPrefs.getUChar("led_mode", LED_OFF);
  uint8_t color = cfgPrefs.getUChar("led_color", 0);
  uint8_t bright = cfgPrefs.getUChar("led_bright", 100);
  uint8_t speed = cfgPrefs.getUChar("led_speed", LED_SPEED_NORMAL);
  cfgPrefs.end();

  ledModeIdx = (mode < LED_MODE_COUNT) ? mode : (uint8_t)LED_OFF;
  ledColorIdx = (color < LED_COLOR_COUNT) ? color : 0;
  ledSpeedIdx = (speed < LED_SPEED_COUNT) ? speed : (uint8_t)LED_SPEED_NORMAL;
  if (bright < 10) bright = 10;
  if (bright > 100) bright = 100;
  ledBrightPct = bright;

  Serial.printf("LED: mode=%s color=%s bright=%u%% speed=%s\n",
                ledModeName(ledModeIdx), ledColorName(ledColorIdx),
                (unsigned)ledBrightPct, ledSpeedName(ledSpeedIdx));
}

void ledSave() {
  cfgPrefs.begin(CFG_NAMESPACE, false);
  cfgPrefs.putUChar("led_mode", ledModeIdx);
  cfgPrefs.putUChar("led_color", ledColorIdx);
  cfgPrefs.putUChar("led_bright", ledBrightPct);
  cfgPrefs.putUChar("led_speed", ledSpeedIdx);
  cfgPrefs.end();
}

bool ledActive() {
  return ledModeIdx != LED_OFF;
}

// ---------------------------------------------------------------------------
// Non-blocking effects
// ---------------------------------------------------------------------------
void ledService() {
  static uint8_t appliedMode = 255;

  if (ledModeIdx == LED_OFF) {
    if (appliedMode != LED_OFF) {
      neopixelWrite(PIN_RGB_LED, 0, 0, 0);
      appliedMode = LED_OFF;
    }
    return;
  }
  appliedMode = ledModeIdx;

  uint32_t now = millis();
  if ((uint32_t)(now - ledLastWrite) < 25) return;
  ledLastWrite = now;

  const uint8_t* c = LED_COLORS[ledColorIdx];

  switch (ledModeIdx) {
    case LED_OFF:
      break;

    case LED_SOLID:
      ledWriteRaw(c[0], c[1], c[2]);
      break;

    case LED_BREATH: {
      uint32_t period = (ledSpeedIdx == LED_SPEED_SLOW) ? 3600u
                      : (ledSpeedIdx == LED_SPEED_FAST) ? 1500u : 2400u;
      uint32_t half = period / 2;
      uint32_t phase = now % period;
      uint16_t scale = (phase < half) ? (uint16_t)(phase * 255 / half)
                                      : (uint16_t)((period - phase) * 255 / half);
      ledWriteRaw((uint8_t)((uint16_t)c[0] * scale / 255),
                  (uint8_t)((uint16_t)c[1] * scale / 255),
                  (uint8_t)((uint16_t)c[2] * scale / 255));
      break;
    }

    case LED_RAINBOW: {
      uint32_t div = (ledSpeedIdx == LED_SPEED_SLOW) ? 16u
                   : (ledSpeedIdx == LED_SPEED_FAST) ? 6u : 10u;
      uint8_t r, g, b;
      ledHsvToRgb((uint16_t)((now / div) % 360), &r, &g, &b);
      ledWriteRaw(r, g, b);
      break;
    }

    case LED_STROBE: {
      uint32_t half = (ledSpeedIdx == LED_SPEED_SLOW) ? 160u
                    : (ledSpeedIdx == LED_SPEED_FAST) ? 55u : 90u;
      bool on = ((now / half) % 2) == 0;
      if (on) ledWriteRaw(c[0], c[1], c[2]);
      else ledWriteRaw(0, 0, 0);
      break;
    }

    case LED_POLICE: {
      uint32_t half = (ledSpeedIdx == LED_SPEED_SLOW) ? 260u
                    : (ledSpeedIdx == LED_SPEED_FAST) ? 110u : 180u;
      bool blue = ((now / half) % 2) == 0;
      if (blue) ledWriteRaw(0, 0, 255);
      else ledWriteRaw(255, 0, 0);
      break;
    }

    case LED_FIRE: {
      uint32_t tick = (ledSpeedIdx == LED_SPEED_SLOW) ? 70u
                    : (ledSpeedIdx == LED_SPEED_FAST) ? 28u : 45u;
      uint32_t rnd = wtRandom();
      uint8_t g = (uint8_t)(35 + (rnd % 120));
      uint8_t r = (uint8_t)(200 + (rnd >> 8) % 56);
      ledWriteRaw(r, g, 0);
      (void)tick;
      break;
    }

    case LED_SOS: {
      static const uint8_t pat[18] = {1, 1, 1, 1, 1, 3, 3, 1, 3, 1, 3, 3,
                                      1, 1, 1, 1, 1, 7};
      uint32_t unit = (ledSpeedIdx == LED_SPEED_SLOW) ? 220u
                    : (ledSpeedIdx == LED_SPEED_FAST) ? 100u : 150u;
      uint32_t total = 0;
      for (uint8_t i = 0; i < 18; i++) total += pat[i];
      uint32_t t = (now / unit) % total;
      uint32_t acc = 0;
      bool on = false;
      for (uint8_t i = 0; i < 18; i++) {
        if (t < acc + pat[i]) { on = (i % 2) == 0; break; }
        acc += pat[i];
      }
      if (on) ledWriteRaw(c[0], c[1], c[2]);
      else ledWriteRaw(0, 0, 0);
      break;
    }

    default:
      break;
  }
}

// ---------------------------------------------------------------------------
// Menu
// ---------------------------------------------------------------------------
void ledApplyAndSave() {
  ledSave();
#ifdef WT_RAW_SELFTEST
  Serial.printf("LED: mode=%s color=%s bright=%u%% speed=%s\n",
                ledModeName(ledModeIdx), ledColorName(ledColorIdx),
                (unsigned)ledBrightPct, ledSpeedName(ledSpeedIdx));
#endif
  uiDirty = true;
}

void ledCycleMode() {
  ledModeIdx = (uint8_t)((ledModeIdx + 1) % LED_MODE_COUNT);
  ledApplyAndSave();
}

void ledCycleColor() {
  ledColorIdx = (uint8_t)((ledColorIdx + 1) % LED_COLOR_COUNT);
  ledApplyAndSave();
}

void ledCycleBrightness() {
  ledBrightPct = (uint8_t)(ledBrightPct >= 100 ? 10 : ledBrightPct + 10);
  ledApplyAndSave();
}

void ledCycleSpeed() {
  ledSpeedIdx = (uint8_t)((ledSpeedIdx + 1) % LED_SPEED_COUNT);
  ledApplyAndSave();
}

void enterLedMenu() {
  ledMenuIndex = 0;
  ledDigitNav.lastDigit = 0;
  ledDigitNav.lastMs = 0;
  setMode(MODE_LED_MENU);
  Serial.println("LED control menu");
}

void drawLedMenuScreen() {
  beginFrame();
  drawHeader("LED CONTROL");

  char line[32];
  snprintf(line, sizeof(line), "1.Mode: %s", ledModeName(ledModeIdx));
  drawRow(11, line, ledMenuIndex == 0);

  snprintf(line, sizeof(line), "2.Color: %s", ledColorName(ledColorIdx));
  drawRow(20, line, ledMenuIndex == 1);

  snprintf(line, sizeof(line), "3.Bright: %u%%", (unsigned)ledBrightPct);
  drawRow(29, line, ledMenuIndex == 2);

  snprintf(line, sizeof(line), "4.Speed: %s", ledSpeedName(ledSpeedIdx));
  drawRow(38, line, ledMenuIndex == 3);

  drawRow(47, "5.Turn OFF", ledMenuIndex == 4);

  display.setCursor(0, 57);
  display.print("* back   C change");
}

void handleLedMenuKey(char key) {
  if (digitNavEvent(key, LED_MENU_COUNT, &ledMenuIndex, &ledDigitNav,
                    millis())) {
    key = '#';
  }

  switch (key) {
    case 'A':
      ledMenuIndex = (ledMenuIndex == 0) ? (uint8_t)(LED_MENU_COUNT - 1)
                                         : (uint8_t)(ledMenuIndex - 1);
      ledDigitNav.lastDigit = 0;
      uiDirty = true;
      break;
    case 'B':
      ledMenuIndex = (uint8_t)((ledMenuIndex + 1) % LED_MENU_COUNT);
      ledDigitNav.lastDigit = 0;
      uiDirty = true;
      break;
    case 'C':
      ledCycleColor();
      break;
    case '#':
      if (ledMenuIndex == 0) ledCycleMode();
      else if (ledMenuIndex == 1) ledCycleColor();
      else if (ledMenuIndex == 2) ledCycleBrightness();
      else if (ledMenuIndex == 3) ledCycleSpeed();
      else {
        ledModeIdx = LED_OFF;
        ledApplyAndSave();
      }
      break;
    case '*':
      setMode(MODE_HOME);
      break;
    default:
      break;
  }
}
