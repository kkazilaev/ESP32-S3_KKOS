/*
  led_control.ino
  ============================================================================
  4th main-menu section: RGB LED control on GPIO 48 (ESP32-S3 onboard pixel,
  neopixelWrite). GPIO 38 is the keypad C3 line and is never touched here.

  Modes
    1 Off
    2 Solid (White / Cyan / Red / Green / Blue / Yellow / Purple)
    3 Breathing
    4 Rainbow cycle
    5 Strobe
    6 Police (red/blue flash)

  Brightness 10..100 %. Mode, colour and brightness are stored in
  Preferences namespace "kkos_cfg" as led_mode / led_color / led_bright.
  While a mode other than Off is active it owns the LED and the powerbank
  keep-alive pulse is suspended (see powerbankKeepAliveService()).
  ============================================================================
*/

enum LedModeId : uint8_t {
  LED_OFF = 0,
  LED_SOLID,
  LED_BREATH,
  LED_RAINBOW,
  LED_STROBE,
  LED_POLICE,
  LED_MODE_COUNT
};

constexpr uint8_t LED_COLOR_COUNT = 7;
const uint8_t LED_COLORS[LED_COLOR_COUNT][3] = {
  {255, 255, 255},   // White
  {0,   220, 255},   // Cyan
  {255, 0,   0},     // Red
  {0,   255, 0},     // Green
  {0,   80,  255},   // Blue
  {255, 200, 0},     // Yellow
  {190, 0,   255}    // Purple
};
const char* const LED_COLOR_EN[LED_COLOR_COUNT] = {
  "White", "Cyan", "Red", "Green", "Blue", "Yellow", "Purple"
};
const char* const LED_MODE_EN[LED_MODE_COUNT] = {
  "Off", "Solid", "Breathing", "Rainbow", "Strobe", "Police"
};

uint8_t ledModeIdx   = LED_OFF;
uint8_t ledColorIdx  = 0;
uint8_t ledBrightPct = 100;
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
  cfgPrefs.end();

  ledModeIdx = (mode < LED_MODE_COUNT) ? mode : (uint8_t)LED_OFF;
  ledColorIdx = (color < LED_COLOR_COUNT) ? color : 0;
  if (bright < 10) bright = 10;
  if (bright > 100) bright = 100;
  ledBrightPct = bright;

  Serial.printf("LED: mode=%s color=%s bright=%u%%\n",
                ledModeName(ledModeIdx), ledColorName(ledColorIdx),
                (unsigned)ledBrightPct);
}

void ledSave() {
  cfgPrefs.begin(CFG_NAMESPACE, false);
  cfgPrefs.putUChar("led_mode", ledModeIdx);
  cfgPrefs.putUChar("led_color", ledColorIdx);
  cfgPrefs.putUChar("led_bright", ledBrightPct);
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
      uint32_t phase = now % 2400;
      uint16_t scale = (phase < 1200) ? (uint16_t)(phase * 255 / 1200)
                                      : (uint16_t)((2400 - phase) * 255 / 1200);
      ledWriteRaw((uint8_t)((uint16_t)c[0] * scale / 255),
                  (uint8_t)((uint16_t)c[1] * scale / 255),
                  (uint8_t)((uint16_t)c[2] * scale / 255));
      break;
    }

    case LED_RAINBOW: {
      uint8_t r, g, b;
      ledHsvToRgb((uint16_t)((now / 10) % 360), &r, &g, &b);
      ledWriteRaw(r, g, b);
      break;
    }

    case LED_STROBE: {
      bool on = ((now / 90) % 2) == 0;
      if (on) ledWriteRaw(c[0], c[1], c[2]);
      else ledWriteRaw(0, 0, 0);
      break;
    }

    case LED_POLICE: {
      bool blue = ((now / 180) % 2) == 0;
      if (blue) ledWriteRaw(0, 0, 255);
      else ledWriteRaw(255, 0, 0);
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

  char line[30];
  snprintf(line, sizeof(line), "1.Mode: %s",
           ledModeName(ledModeIdx));
  drawRow(13, line, ledMenuIndex == 0);

  snprintf(line, sizeof(line), "2.Color: %s",
           ledColorName(ledColorIdx));
  drawRow(22, line, ledMenuIndex == 1);

  snprintf(line, sizeof(line), "3.Bright: %u%%",
           (unsigned)ledBrightPct);
  drawRow(31, line, ledMenuIndex == 2);

  drawRow(40, "4.Turn OFF", ledMenuIndex == 3);

  display.setCursor(0, 49);
  display.print("#/C change  A/B move");
  display.setCursor(0, 57);
  display.print("* or D = back");
}

void handleLedMenuKey(char key) {
  if (digitNavEvent(key, 4, &ledMenuIndex, &ledDigitNav, millis())) {
    key = '#';
  }

  switch (key) {
    case 'A':
      ledMenuIndex = (ledMenuIndex == 0) ? 3 : (uint8_t)(ledMenuIndex - 1);
      ledDigitNav.lastDigit = 0;
      uiDirty = true;
      break;
    case 'B':
      ledMenuIndex = (uint8_t)((ledMenuIndex + 1) % 4);
      ledDigitNav.lastDigit = 0;
      uiDirty = true;
      break;
    case 'C':
    case '#':
      if (ledMenuIndex == 0) ledCycleMode();
      else if (ledMenuIndex == 1) ledCycleColor();
      else if (ledMenuIndex == 2) ledCycleBrightness();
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
