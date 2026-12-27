/*
  menu_ui.ino
  ============================================================================
  Boot animation, static KKOS main menu, Settings menu ('D'), About screen,
  Sonic screens, generic screen helpers and navigation for all lists (A/B, #,
  *, and digits 1..9 + 0 with a double-tap launch). A \* is used for "back".

  Digits: a single press moves the cursor to the item; pressing the SAME digit
  again within DIGIT_DOUBLE_MS (600 ms) runs / opens it. '0' selects item 10
  when the list has at least 10 items.

  About header animation (one-shot on entry):
    - the word appears one character at a time, ~70 ms per step:
      k -> Kk -> KKo -> KKOs -> KKOS (or s -> So -> ... -> SONIC), then holds;
    - no # wrapping, no random characters; the home header is static.
  ============================================================================
*/

// bad_apple_data.h: one XOR+RLE stream (PROGMEM) with the whole 00:00-02:19
// Bad Apple!! clip at 128x64 / 15 fps.
#include "bad_apple_data.h"

// sonic_data.h: reference-based 1-bit Sonic art, static '?' and 4 ring frames.
#include "sonic_data.h"

// usb_data.h: rotating USB trident frames and static crossed USB art.
#include "usb_data.h"

// ---------------------------------------------------------------------------
// Home screen title + secret codename state
//   1-2-0-4 or 2-0-1-1 toggles "KKOS" <-> "KKAZILAEV".
//   eggSonicActive / eggNoneActive are independent overlays on codename USB.
// ---------------------------------------------------------------------------
bool    homeTitleAlt = false;
bool    homeTitleBadApple = false;
bool    homeTitleUsb = false;
bool    eggSonicActive = false;
bool    eggNoneActive = false;
static uint8_t  homeEggBuf[4] = {0, 0, 0, 0};
static uint8_t  homeEggLen = 0;
static uint32_t homeEggLastMs = 0;
constexpr uint32_t HOME_EGG_TIMEOUT_MS = 2500;

// B-A-D-A: starts the Bad Apple easter egg. Tracked separately from cursor
// navigation (A/B still move the menu cursor while the sequence is typed).
static uint8_t  homeBadaLen = 0;
static uint32_t homeBadaLastMs = 0;
constexpr uint32_t HOME_BADA_TIMEOUT_MS = 3000;
constexpr char HOME_BADA_CODE[5] = "BADA";

// Secret 7-6-5 sequence on the home screen: ring animation + title toggle.
static uint8_t  homeSonicLen = 0;
static uint32_t homeSonicLastMs = 0;
constexpr uint32_t HOME_SONIC_TIMEOUT_MS = 1500;

// Secret 0-1-0-1 sequence: live random ASCII screen, 3 s between presses.
static uint8_t  homeNoneLen = 0;
static uint32_t homeNoneLastMs = 0;
constexpr uint32_t HOME_NONE_TIMEOUT_MS = 3000;
constexpr char HOME_NONE_CODE[5] = "0101";
static uint32_t noneFrames = 0;

// Secret 8-7-2 sequence on the home screen: USB screen, 2 s timeout.
static uint8_t  homeUsbLen = 0;
static uint32_t homeUsbLastMs = 0;
constexpr uint32_t HOME_USB_TIMEOUT_MS = 2000;
constexpr char HOME_USB_CODE[4] = "872";

// Sonic screen state (ring / qmark / base).
static UiMode sonicReturnMode = MODE_HOME;
static bool sonicWithRing = false;
static bool sonicWithQMark = true;
static uint32_t sonicFrameStart = 0;

// USB egg screen state: rotating frames or static crossed icon.
static UiMode usbEggReturnMode = MODE_HOME;
static bool usbEggRotating = false;
static bool usbEggToggleHomeTitle = false;
static uint32_t usbEggFrameStart = 0;

// Settings list size: 1 = PB keep-alive, 2 = About, 3 = Flash Mode, 4 = Reboot.
constexpr uint8_t SETTINGS_COUNT = 4;

// Main menu size: 6 sections (USB Modem added in v1.9.1, updated in v1.10).
constexpr uint8_t HOME_COUNT = 6;

// ---------------------------------------------------------------------------
// Animated header state
// ---------------------------------------------------------------------------
struct HeaderAnimState {
  char     word[12];
  uint32_t startMs;
};

static HeaderAnimState aboutAnim = {"KKOS", 0};
constexpr uint32_t HEADER_STEP_MS = 70;

// ---------------------------------------------------------------------------
// Display init
// ---------------------------------------------------------------------------
void initDisplay() {
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  Wire.setClock(400000);

  // Fourth arg false: Wire is already initialized above; do not re-init it
  // with default pins inside the library.
  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS, true, false)) {
    Serial.println("OLED SSD1306 not found at 0x3C. Check SDA=8, SCL=9.");
    while (true) delay(1000);
  }

  display.clearDisplay();
  display.setTextWrap(false);
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.display();
}

// ---------------------------------------------------------------------------
// Boot animation: frame, big KKOS, radio waves, progress bar (~1.8 s)
// ---------------------------------------------------------------------------
void showBootAnimation() {
  constexpr uint32_t BOOT_ANIM_MS = 1800;
  const uint32_t start = millis();

  for (;;) {
    uint32_t elapsed = millis() - start;
    if (elapsed >= BOOT_ANIM_MS) break;

    beginFrame();
    display.drawRect(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT, SSD1306_WHITE);
    display.drawRect(2, 2, SCREEN_WIDTH - 4, SCREEN_HEIGHT - 4, SSD1306_WHITE);

    // Large centered title.
    printCentered("KKOS", 4, 3);
    display.drawFastHLine(24, 30, 80, SSD1306_WHITE);

    // Three expanding radio waves under the title.
    for (uint8_t k = 0; k < 3; k++) {
      int16_t r = (int16_t)(3 + ((elapsed / 55 + k * 6) % 17));
      display.drawCircleHelper(64, 33, r, 0x5, SSD1306_WHITE);
    }
    display.fillCircle(64, 33, 1, SSD1306_WHITE);

    // Progress bar.
    int16_t progress = (int16_t)((uint32_t)106 * elapsed / BOOT_ANIM_MS);
    display.drawRect(9, 54, 110, 7, SSD1306_WHITE);
    if (progress > 0) display.fillRect(11, 56, progress, 3, SSD1306_WHITE);

    display.display();
    delay(14);
  }

  // Final 100% frame.
  beginFrame();
  display.drawRect(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT, SSD1306_WHITE);
  display.drawRect(2, 2, SCREEN_WIDTH - 4, SCREEN_HEIGHT - 4, SSD1306_WHITE);
  printCentered("KKOS", 4, 3);
  display.drawFastHLine(24, 30, 80, SSD1306_WHITE);
  display.fillCircle(64, 33, 1, SSD1306_WHITE);
  display.drawRect(9, 54, 110, 7, SSD1306_WHITE);
  display.fillRect(11, 56, 106, 3, SSD1306_WHITE);
  display.display();
  delay(180);
}

// ---------------------------------------------------------------------------
// Generic frame helpers
// ---------------------------------------------------------------------------
void beginFrame() {
  display.clearDisplay();
  display.setTextWrap(false);
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
}

void drawHeader(const char* title) {
  display.fillRect(0, 0, SCREEN_WIDTH, 10, SSD1306_WHITE);
  display.setTextSize(1);
  display.setTextColor(SSD1306_BLACK);
  display.setCursor(2, 1);
  display.print(title);
  display.setTextColor(SSD1306_WHITE);
}

void printCentered(const char* text, int16_t y, uint8_t size) {
  int16_t textWidth = (int16_t)(strlen(text) * 6 * size);
  int16_t x = (SCREEN_WIDTH - textWidth) / 2;
  if (x < 0) x = 0;
  display.setTextSize(size);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(x, y);
  display.print(text);
  display.setTextSize(1);
}

void printFooter(const char* text) {
  display.setCursor(0, 56);
  display.print(text);
}

void drawRow(int16_t y, const char* text, bool selected) {
  if (selected) {
    display.fillRect(0, y - 1, SCREEN_WIDTH, 9, SSD1306_WHITE);
    display.setTextColor(SSD1306_BLACK);
  }
  display.setCursor(1, y);
  display.print(text);
  if (selected) display.setTextColor(SSD1306_WHITE);
}

// 8 px pitch variant for the home menu viewport (7 px highlight + 1 px gap,
// 1 px horizontal padding inside the 128 px screen).
void drawRowTight(int16_t y, const char* text, bool selected) {
  if (selected) {
    display.fillRect(1, y, SCREEN_WIDTH - 2, 7, SSD1306_WHITE);
    display.setTextColor(SSD1306_BLACK);
  }
  display.setCursor(2, y);
  display.print(text);
  if (selected) display.setTextColor(SSD1306_WHITE);
}

void setMode(UiMode newMode) {
  mode = newMode;
  uiDirty = true;
}

void showMessage(const char* title, const char* line1, const char* line2,
                 UiMode returnMode, uint16_t durationMs) {
  copyText(messageTitle, sizeof(messageTitle), title);
  copyText(messageLine1, sizeof(messageLine1), line1);
  copyText(messageLine2, sizeof(messageLine2), line2);
  messageReturnMode = returnMode;
  messageUntil = millis() + durationMs;
  setMode(MODE_MESSAGE);
}

// ---------------------------------------------------------------------------
// One-shot header animation helpers (About)
// Expansion: k / Kk / KKo / KKOs / KKOS, or
//            s / So / SOn / SONi / SONIc / SONIC, then static.
// ---------------------------------------------------------------------------
void headerAnimBegin(HeaderAnimState* s, const char* word) {
  copyText(s->word, sizeof(s->word), word);
  s->startMs = millis();
}

static uint8_t headerAnimFrames(const HeaderAnimState* s) {
  return (uint8_t)(strlen(s->word) + 1);
}

bool headerAnimActive(const HeaderAnimState* s) {
  // Hold one extra frame so the final full-word frame is always painted.
  return (uint32_t)(millis() - s->startMs) <
         (uint32_t)headerAnimFrames(s) * HEADER_STEP_MS + 60u;
}

void headerAnimText(HeaderAnimState* s, char* out, size_t outSize) {
  uint8_t wl = (uint8_t)strlen(s->word);
  if (wl == 0) {
    out[0] = '\0';
    return;
  }

  uint8_t frames = headerAnimFrames(s);
  uint32_t step = (uint32_t)(millis() - s->startMs) / HEADER_STEP_MS;
  if (step >= frames) {
    snprintf(out, outSize, "%s", s->word);
    return;
  }

  bool finalStep = (step == (uint32_t)(frames - 1));
  uint8_t k = finalStep ? wl : (uint8_t)(step + 1);
  if (k > wl) k = wl;

  char tmp[12];
  for (uint8_t i = 0; i < k; i++) {
    char c = s->word[i];
    if (!finalStep && i == (uint8_t)(k - 1))
      c = (char)tolower((unsigned char)c);
    tmp[i] = c;
  }
  tmp[k] = '\0';
  snprintf(out, outSize, "%s", tmp);
}

// ---------------------------------------------------------------------------
// Main menu: static title, version badge, upper/lower divider lines, a
// 4-row viewport (normal size-1 font, 8 px pitch, 1 px gaps) and [D] Settings.
//   Layout: title y=0..13, line y=15 (gap row 14), viewport y=17..47,
//   line y=49 (gap row 48), hint y=51 (gap row 50).
//   The window jumps instantly when the cursor leaves the four visible rows;
//   there is no slide animation and no waiting for the Browser item.
// ---------------------------------------------------------------------------
constexpr uint8_t HOME_VISIBLE_ROWS = 4;

static const char* homeHeaderText() {
  if (homeTitleBadApple) return "BAD APPLE";
  if (eggSonicActive) return "SONIC";
  if (eggNoneActive) return "NONE";
  if (homeTitleUsb) return "USB";
  if (homeTitleAlt) return "KKAZILAEV";
  return "KKOS";
}

static const char* aboutHeaderText() {
  if (eggSonicActive) return "SONIC";
  if (eggNoneActive) return "NONE";
  return "USB";
}

static const char* aboutCodenameText() {
  if (eggSonicActive && eggNoneActive) return "SONIC NONE";
  if (eggSonicActive) return "SONIC";
  if (eggNoneActive) return "NONE";
  return KKOS_CODENAME;                  // USB
}

#ifdef WT_RAW_SELFTEST
// Pure state-model check: headers/codename for default, NONE, SONIC, both and
// USB title states. Restores the incoming flags so boot continues untouched.
void stEggModelTest() {
  bool sAlt = homeTitleAlt, sBad = homeTitleBadApple, sUsb = homeTitleUsb;
  bool sSonic = eggSonicActive, sNone = eggNoneActive;

  homeTitleAlt = false; homeTitleBadApple = false; homeTitleUsb = false;
  eggSonicActive = false; eggNoneActive = false;
  bool base = strcmp(homeHeaderText(), "KKOS") == 0 &&
              strcmp(aboutHeaderText(), "USB") == 0 &&
              strcmp(aboutCodenameText(), "USB") == 0;

  eggNoneActive = true; eggSonicActive = false;
  bool none = strcmp(homeHeaderText(), "NONE") == 0 &&
              strcmp(aboutHeaderText(), "NONE") == 0 &&
              strcmp(aboutCodenameText(), "NONE") == 0;

  eggSonicActive = true; eggNoneActive = false;
  bool sonic = strcmp(homeHeaderText(), "SONIC") == 0 &&
               strcmp(aboutHeaderText(), "SONIC") == 0 &&
               strcmp(aboutCodenameText(), "SONIC") == 0;

  eggSonicActive = true; eggNoneActive = true;
  bool both = strcmp(homeHeaderText(), "SONIC") == 0 &&
              strcmp(aboutHeaderText(), "SONIC") == 0 &&
              strcmp(aboutCodenameText(), "SONIC NONE") == 0;

  eggSonicActive = false; eggNoneActive = false; homeTitleUsb = true;
  bool usb = strcmp(homeHeaderText(), "USB") == 0 &&
             strcmp(aboutHeaderText(), "USB") == 0 &&
             strcmp(aboutCodenameText(), "USB") == 0;

  homeTitleAlt = sAlt; homeTitleBadApple = sBad; homeTitleUsb = sUsb;
  eggSonicActive = sSonic; eggNoneActive = sNone;
  Serial.printf("ST EGGS state model: base=%d none=%d sonic=%d both=%d "
                "usb=%d\n", (int)base, (int)none, (int)sonic, (int)both,
                (int)usb);
}
#endif

static void drawHomeHeader() {
  const char* word = homeHeaderText();
  printCentered(word, 0, 2);

  if (strcmp(word, "KKOS") == 0) {
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setCursor(SCREEN_WIDTH - 2 - (int16_t)strlen(KKOS_VERSION) * 6, 0);
    display.print(KKOS_VERSION);
  }

  display.drawFastHLine(1, 15, SCREEN_WIDTH - 2, SSD1306_WHITE);
}

void drawHomeScreen() {
  beginFrame();

  listWindow(HOME_COUNT, homeIndex, HOME_VISIBLE_ROWS, &homeTop);
  drawHomeHeader();

#ifdef WT_RAW_SELFTEST
  static bool homeLayoutLogged = false;
  if (!homeLayoutLogged) {
    homeLayoutLogged = true;
    Serial.println("HOME: layout rows=4 pitch=8 gap=1 margin=1 topLine=15 bottomLine=49 instant=1");
  }
#endif

  static const char* const HOME_EN[HOME_COUNT] = {
    "Sub-Ghz", "WiFi", "Bluetooth", "LED Control", "Browser", "USB Modem"
  };

  for (uint8_t r = 0; r < HOME_VISIBLE_ROWS; r++) {
    uint8_t i = (uint8_t)(homeTop + r);
    if (i >= HOME_COUNT) break;
    char line[24];
    snprintf(line, sizeof(line), "%u. %s", (unsigned)(i + 1), HOME_EN[i]);
    drawRowTight(17 + (int16_t)r * 8, line, i == homeIndex);
  }

  display.drawFastHLine(1, 49, SCREEN_WIDTH - 2, SSD1306_WHITE);
  display.setCursor(2, 51);
  display.print("[D] Settings");
}

// ---------------------------------------------------------------------------
// Settings menu ('D' from any menu, toggled back by D / *)
// ---------------------------------------------------------------------------
void drawSettingsScreen() {
  beginFrame();
  drawHeader("KKOS SETTINGS");

  listWindow(SETTINGS_COUNT, settingsIndex, VISIBLE_ITEMS, &settingsTop);

  for (uint8_t r = 0; r < VISIBLE_ITEMS; r++) {
    uint8_t idx = (uint8_t)(settingsTop + r);
    if (idx >= SETTINGS_COUNT) break;
    char line[32];
    if (idx == 0) {
      snprintf(line, sizeof(line), "1.PB Keep-Alive: [%s]",
               pbKeepAliveEnabled ? "ON" : "OFF");
    } else if (idx == 1) {
      strcpy(line, "2.About");
    } else if (idx == 2) {
      strcpy(line, "3.Flash Mode");
    } else {
      strcpy(line, "4.Reboot");
    }
    drawRow(11 + (int16_t)r * 9, line, idx == settingsIndex);
  }

  display.setCursor(0, 57);
  display.print("* / D exit");
}

// ---------------------------------------------------------------------------
// About screen (Settings -> 2.About), back with '*'
//   Header expands once on entry without '#' or random characters; all 4 rows
//   are visible, A/B moves the cursor.
// ---------------------------------------------------------------------------
static uint8_t  aboutSel = 0;
static uint8_t  aboutHashCount = 0;
static uint32_t aboutHashLast = 0;
static DigitNavState aboutDigitNav = {0, 0};
#ifdef WT_RAW_SELFTEST
static char aboutLogTitle[20] = "";
static char aboutLogCodename[32] = "";
#endif

void enterAboutScreen() {
  aboutSel = 0;
  aboutHashCount = 0;
  aboutHashLast = 0;
  aboutDigitNav.lastDigit = 0;
  aboutDigitNav.lastMs = 0;
#ifdef WT_RAW_SELFTEST
  aboutLogTitle[0] = '\0';
  aboutLogCodename[0] = '\0';
#endif
  headerAnimBegin(&aboutAnim, aboutHeaderText());
  setMode(MODE_ABOUT);
}

static void drawAboutRow(int16_t y, const char* text, bool selected) {
  if (selected) {
    display.fillRect(1, y - 1, SCREEN_WIDTH - 2, 9, SSD1306_WHITE);
    display.setTextColor(SSD1306_BLACK);
  }
  display.setCursor(2, y);
  display.print(text);
  if (selected) display.setTextColor(SSD1306_WHITE);
}

void drawAboutScreen() {
  beginFrame();

  char title[20];
  headerAnimText(&aboutAnim, title, sizeof(title));
#ifdef WT_RAW_SELFTEST
  if (strcmp(aboutLogTitle, title) != 0) {
    copyText(aboutLogTitle, sizeof(aboutLogTitle), title);
    Serial.printf("ABOUT: header=%s\n", title);
  }
#endif
  uint8_t titleSize = (strlen(title) * 12u <= SCREEN_WIDTH) ? 2 : 1;
  printCentered(title, titleSize == 2 ? 0 : 4, titleSize);
  display.drawFastHLine(1, 15, SCREEN_WIDTH - 2, SSD1306_WHITE);

  char row[32];
  for (uint8_t i = 0; i < 4; i++) {
    if (i == 0) snprintf(row, sizeof(row), "Version: %s", KKOS_VERSION);
    else if (i == 1) snprintf(row, sizeof(row), "Codename: %s",
                              aboutCodenameText());
    else if (i == 2) snprintf(row, sizeof(row), "Date: %s", KKOS_BUILD_DATE);
    else snprintf(row, sizeof(row), "Chip: %s", KKOS_CHIP);
#ifdef WT_RAW_SELFTEST
    if (i == 1 && strcmp(aboutLogCodename, row) != 0) {
      copyText(aboutLogCodename, sizeof(aboutLogCodename), row);
      Serial.printf("ABOUT: %s\n", row);
    }
#endif
    drawAboutRow(18 + (int16_t)i * 10, row, i == aboutSel);
  }

  display.setCursor(2, 57);
  display.print("* back   A/B select");
}

void handleAboutKey(char key) {
  if (key == '*') {
    setMode(MODE_SETTINGS);
    return;
  }

  if (key == '#') {
    if (aboutSel == 1) {
      uint32_t now = millis();
      if ((uint32_t)(now - aboutHashLast) > 1200u) aboutHashCount = 0;
      aboutHashLast = now;
      if (++aboutHashCount >= 3) {
        aboutHashCount = 0;
        if (eggSonicActive && eggNoneActive) {
          startSonic(MODE_ABOUT, false, true);   // Sonic-left + static '?'
        } else if (eggSonicActive) {
          startSonic(MODE_ABOUT, false, false);  // Sonic art only, no ring/?
        } else if (eggNoneActive) {
          startQuestionScreen();                 // black screen, large '?'
        } else {
          startUsbEgg(MODE_ABOUT, false, false); // static crossed USB
        }
      }
    }
    return;
  }

  if (digitNavEvent(key, 4, &aboutSel, &aboutDigitNav, millis())) return;

  if (key == 'A') {
    aboutSel = (aboutSel == 0) ? 3 : (uint8_t)(aboutSel - 1);
    aboutDigitNav.lastDigit = 0;
    aboutHashCount = 0;
    uiDirty = true;
  } else if (key == 'B') {
    aboutSel = (uint8_t)((aboutSel + 1) % 4);
    aboutDigitNav.lastDigit = 0;
    aboutHashCount = 0;
    uiDirty = true;
  }
}

// ---------------------------------------------------------------------------
// Sonic screen (art from sonic_data.h)
//   !withRing: art + static '?' at cx=102, cy=34.
//    withRing: art + rotating ring at the same centre (0/45/90/135, 130 ms).
// ---------------------------------------------------------------------------
void startSonic(UiMode returnMode, bool withRing, bool withQMark) {
  sonicReturnMode = returnMode;
  sonicWithRing = withRing;
  sonicWithQMark = withQMark;
  sonicFrameStart = millis();
  setMode(MODE_SONIC);
#ifdef WT_RAW_SELFTEST
  Serial.printf("SONIC: mode=%s return=%u\n",
                withRing ? "RING" : (withQMark ? "QMARK" : "BASE"),
                (unsigned)returnMode);
#endif
}

void sonicToggleTitle() {
  eggSonicActive = !eggSonicActive;
  homeTitleAlt = false;
  homeTitleBadApple = false;
#ifdef WT_RAW_SELFTEST
  Serial.printf("SONIC: title=%s codename=%s\n",
                eggSonicActive ? "SONIC" : "USB", aboutCodenameText());
#endif
}

bool sonicTitleIsOn() {
  return eggSonicActive;
}

void drawSonicScreen() {
  if (sonicWithRing) {
    uint8_t frame = (uint8_t)(((uint32_t)(millis() - sonicFrameStart) /
                               SONIC_RING_MS) % SONIC_RING_FRAMES);
    memcpy_P(display.getBuffer(), SONIC_RING[frame], SONIC_BYTES);
  } else if (sonicWithQMark) {
    memcpy_P(display.getBuffer(), SONIC_QMARK, SONIC_BYTES);
  } else {
    memcpy_P(display.getBuffer(), SONIC_BASE, SONIC_BYTES);
  }
}

void handleSonicKey(char key) {
  if (key != '*') return;
  UiMode back = sonicReturnMode;
  if (sonicWithRing) sonicToggleTitle();
  // Returning to About keeps its one-shot header static; no replay.
  setMode(back);
  uiDirty = true;
#ifdef WT_RAW_SELFTEST
  Serial.printf("SONIC: exit return=%u ring=%d codename=%s\n", (unsigned)back,
                sonicWithRing ? 1 : 0, aboutCodenameText());
#endif
}

// ---------------------------------------------------------------------------
// USB easter egg: 8-7-2 rotating trident, About Codename USB static crossed.
// ---------------------------------------------------------------------------
void startUsbEgg(UiMode returnMode, bool rotating, bool toggleHomeTitle) {
  usbEggReturnMode = returnMode;
  usbEggRotating = rotating;
  usbEggToggleHomeTitle = toggleHomeTitle;
  usbEggFrameStart = millis();
  setMode(rotating ? MODE_USB_EGG : MODE_USB_CROSSED);
#ifdef WT_RAW_SELFTEST
  Serial.printf("USB EGG: mode=%s return=%u toggle=%d\n",
                rotating ? "RING" : "CROSSED", (unsigned)returnMode,
                toggleHomeTitle ? 1 : 0);
#endif
}

void drawUsbEggScreen() {
  if (usbEggRotating) {
    uint8_t frame = (uint8_t)(((uint32_t)(millis() - usbEggFrameStart) /
                               USB_ICON_FRAME_MS) % USB_ICON_FRAME_COUNT);
    memcpy_P(display.getBuffer(), USB_ICON_FRAMES[frame], USB_ICON_BYTES);
  } else {
    memcpy_P(display.getBuffer(), USB_ICON_CROSSED, USB_ICON_BYTES);
  }
}

void handleUsbEggKey(char key) {
  if (key != '*') return;
  UiMode back = usbEggReturnMode;
  if (usbEggToggleHomeTitle) {
    bool hadEgg = eggSonicActive || eggNoneActive;
    eggSonicActive = false;
    eggNoneActive = false;
    homeTitleBadApple = false;
    homeTitleAlt = false;
    if (hadEgg) homeTitleUsb = true;
    else homeTitleUsb = !homeTitleUsb;
  }
  setMode(back);
  uiDirty = true;
#ifdef WT_RAW_SELFTEST
  Serial.printf("USB EGG: exit return=%u home=%s codename=%s\n",
                (unsigned)back, homeHeaderText(), aboutCodenameText());
#endif
}

// ---------------------------------------------------------------------------
// NONE easter egg: full-screen 8 x 21 random ASCII, 45 ms frames (size 1).
// ---------------------------------------------------------------------------
void startNoneEffect() {
  noneFrames = 0;
  randomSeed((unsigned long)micros());
  setMode(MODE_NONE);
  uiDirty = true;
#ifdef WT_RAW_SELFTEST
  Serial.println("NONE: start (0-1-0-1)");
#endif
}

void drawNoneEffectScreen() {
  beginFrame();
  for (uint8_t row = 0; row < 8; row++) {
    char line[22];
    for (uint8_t col = 0; col < 21; col++) {
      line[col] = (char)random(33, 127);
    }
    line[21] = '\0';
    display.setCursor(0, (int16_t)row * 8);
    display.print(line);
  }
  noneFrames++;
}

void handleNoneKey(char key) {
  if (key != '*') return;
  eggNoneActive = true;
  homeTitleAlt = false;
  homeTitleBadApple = false;
  setMode(MODE_HOME);
  uiDirty = true;
#ifdef WT_RAW_SELFTEST
  Serial.printf("NONE: exit codename=%s frames=%lu\n",
                aboutCodenameText(), (unsigned long)noneFrames);
#endif
}

// Triple '#' on plain NONE codename: black screen + centered large '?'.
void startQuestionScreen() {
  setMode(MODE_QUESTION);
  uiDirty = true;
#ifdef WT_RAW_SELFTEST
  Serial.println("QUESTION: start (size 4)");
#endif
}

void drawQuestionScreen() {
  beginFrame();
  display.setTextSize(4);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor((SCREEN_WIDTH - 6 * 4) / 2, (SCREEN_HEIGHT - 8 * 4) / 2);
  display.print("?");
  display.setTextSize(1);
}

// ---------------------------------------------------------------------------
// Draw dispatch
// ---------------------------------------------------------------------------
void drawUi() {
  if (mode == MODE_BAD_APPLE) {
    // The video decoder writes straight into the SSD1306 framebuffer, so the
    // usual clearDisplay() must be skipped.
    drawBadAppleScreen();
  } else if (mode == MODE_SONIC) {
    // Art is copied straight into the SSD1306 framebuffer as well.
    drawSonicScreen();
  } else if (mode == MODE_USB_EGG || mode == MODE_USB_CROSSED) {
    drawUsbEggScreen();
  } else {
    switch (mode) {
      case MODE_HOME:          drawHomeScreen();          break;
      case MODE_MAIN:          drawMainScreen();          break;
      case MODE_RX:            drawRxScreen();            break;
      case MODE_SAVE_SELECT:   drawSaveScreen();          break;
      case MODE_TX:            drawTxScreen();            break;
      case MODE_RSSI:          drawRssiScreen();          break;
      case MODE_FREQUENCY:     drawFrequencyScreen();     break;
      case MODE_MESSAGE:       drawMessageScreen();       break;
      case MODE_WIFI_MENU:     drawWifiMenuScreen();      break;
      case MODE_BLE_MENU:      drawBleMenuScreen();       break;
      case MODE_SETTINGS:      drawSettingsScreen();      break;
      case MODE_ABOUT:         drawAboutScreen();         break;
      case MODE_WIRELESS_TOOL: drawWirelessToolScreen();  break;
      case MODE_LED_MENU:      drawLedMenuScreen();       break;
      case MODE_BROWSER_MENU:  drawBrowserMenuScreen();   break;
      case MODE_BROWSER_PAGE:  drawBrowserPageScreen();   break;
      case MODE_BROWSER_WIFI:  drawBrowserWifiScreen();   break;
      case MODE_BROWSER_WIFI_FAIL: drawBrowserWifiFailScreen(); break;
      case MODE_BROWSER_NO_WIFI: drawBrowserNoWifiScreen(); break;
      case MODE_BROWSER_SETTINGS: drawBrowserSettingsScreen(); break;
      case MODE_KEYBOARD:      drawKeyboardScreen();      break;
      case MODE_NONE:          drawNoneEffectScreen();    break;
      case MODE_QUESTION:      drawQuestionScreen();      break;
      case MODE_USB_MODEM_MENU: drawUsbModemMenuScreen(); break;
      case MODE_USB_MODEM_STATUS: drawUsbModemStatusScreen(); break;
      case MODE_USB_MODEM_WIFI_SCAN: drawUsbModemWifiScreen(); break;
      case MODE_USB_MODEM_WIFI_FAIL: drawUsbModemWifiFailScreen(); break;
      case MODE_USB_MODEM_WIFI_CONNECT: drawUsbModemWifiConnectScreen(); break;
      default:                 drawHomeScreen();          break;
    }
  }
  display.display();
  uiDirty = false;
}

// ---------------------------------------------------------------------------
// Render scheduling
//   Static screens repaint only when a key or a state change sets uiDirty.
//   Live monitors, the one-shot About header and the Sonic ring repaint on a
//   fixed millis() clock; collection runs in service functions and never waits
//   for the display.
// ---------------------------------------------------------------------------
static uint32_t uiFrameLastMs = 0;
constexpr uint32_t UI_FRAME_LIVE_MS = 33;   // ~30 fps on a 400 kHz I2C bus
constexpr uint32_t UI_FRAME_TX_MS   = 50;   // 20 fps, leaves time for raw TX
constexpr uint32_t UI_FRAME_ANIM_MS = 60;   // animated header

bool liveScreenActive() {
  switch (mode) {
    case MODE_RX:
    case MODE_RSSI:
      return true;

    case MODE_BAD_APPLE:
      return true;

    case MODE_NONE:
      return true;                          // 45 ms ASCII frames

    case MODE_USB_MODEM_STATUS:
      return true;                          // USB modem live status (500 ms)

    case MODE_HOME:
      return false;                         // static; redraw only on key events

    case MODE_ABOUT:
      return headerAnimActive(&aboutAnim);  // one-shot header animation

    case MODE_SONIC:
      return sonicWithRing;                 // ring rotates; static art holds

    case MODE_USB_EGG:
      return usbEggRotating;                // rotating USB frames

    case MODE_USB_CROSSED:
      return false;                         // static crossed USB

    case MODE_WIRELESS_TOOL:
      switch (wtTool) {
        case WT_AP_SCAN:
        case WT_CHANNEL_ANALYZER:
          return scanRunning;                 // only the progress header moves
        case WT_RSSI_RADAR:
          return (wtPhase == 1) || scanRunning;
        case WT_HIDDEN_SSID:
        case WT_PROBE_SNIFFER:
        case WT_PACKET_MONITOR:
        case WT_DEAUTH_DETECTOR:
        case WT_BLE_DETECTOR:
        case WT_BLE_SCANNER:
        case WT_BLE_TRACKER:
        case WT_BLE_VENDOR:
          return true;
        case WT_WIFI_CLIENTS:
        case WT_BLE_BEACON:
          return wtPhase == 1;
        case WT_DEAUTH_ATTACK:
        case WT_JAMMER:
        case WT_BEACON_SPAM:
        case WT_BLE_JAMMER:
          return wtPhase == 1;
        case WT_BLE_SPAM:
          return false;                     // repaint only every 250 ms
        default:
          return false;
      }

    default:
      return false;
  }
}

uint32_t uiFrameIntervalMs() {
  if (mode == MODE_BAD_APPLE) return BAD_APPLE_FRAME_MS;  // 15 fps video
  if (mode == MODE_NONE) return 45;                        // random ASCII
  if (mode == MODE_ABOUT) return UI_FRAME_ANIM_MS;
  if (mode == MODE_SONIC) return SONIC_RING_MS;
  if (mode == MODE_USB_EGG) return USB_ICON_FRAME_MS;
  if (mode == MODE_USB_MODEM_STATUS) return 500;
  if (mode == MODE_WIRELESS_TOOL &&
      (wtTool == WT_JAMMER || wtTool == WT_BEACON_SPAM ||
       wtTool == WT_DEAUTH_ATTACK)) {
    return UI_FRAME_TX_MS;
  }
  return UI_FRAME_LIVE_MS;
}

#ifdef WT_RAW_SELFTEST
void uiDebugFrame(uint32_t frameUs);
#endif

void uiRenderService() {
  uint32_t now = millis();
  bool live = liveScreenActive();

  if (live) {
    if ((uint32_t)(now - uiFrameLastMs) < uiFrameIntervalMs()) return;
    uiFrameLastMs = now;         // schedule from frame start, not from its end
  } else if (!uiDirty) {
    return;
  }

#ifdef WT_RAW_SELFTEST
  uint32_t t0 = micros();
  drawUi();
  uiDebugFrame((uint32_t)(micros() - t0));
#else
  drawUi();
#endif

  if (!live) uiFrameLastMs = millis();
}

#ifdef WT_RAW_SELFTEST
// One line per second while a live screen is painting: real frame rate,
// how long a full 128x64 I2C frame takes, and which screen produced it.
void uiDebugFrame(uint32_t frameUs) {
  static uint32_t frames = 0;
  static uint32_t windowMs = 0;
  static uint32_t lastUs = 0;

  frames++;
  lastUs = frameUs;

  uint32_t now = millis();
  if (windowMs == 0) windowMs = now;
  uint32_t elapsed = (uint32_t)(now - windowMs);
  if (elapsed < 1000) return;

  Serial.printf("UI fps=%lu frame_us=%lu mode=%u tool=%u\n",
                (unsigned long)(frames * 1000u / elapsed),
                (unsigned long)lastUs,
                (unsigned)mode, (unsigned)wtTool);
  frames = 0;
  windowMs = now;
}
#endif

void drawMessageScreen() {
  beginFrame();
  drawHeader(messageTitle);
  display.setCursor(0, 17);
  display.print(messageLine1);
  display.setCursor(0, 31);
  display.print(messageLine2);
  display.setCursor(0, 50);
  display.print("Please wait...");
}

// ---------------------------------------------------------------------------
// Key dispatch
// ---------------------------------------------------------------------------
void handleKey(char key) {
  if (key == NO_KEY) return;

  // The on-screen keyboard is modal: every key belongs to it.
  if (mode == MODE_KEYBOARD) {
    kbdHandleKey(key);
    return;
  }

  // Sonic art: '*' is the only exit.
  if (mode == MODE_SONIC) {
    handleSonicKey(key);
    return;
  }

  // USB easter egg / crossed USB: '*' is the only exit.
  if (mode == MODE_USB_EGG || mode == MODE_USB_CROSSED) {
    handleUsbEggKey(key);
    return;
  }

  // NONE live effect: '*' exits and retitles to NONE.
  if (mode == MODE_NONE) {
    handleNoneKey(key);
    return;
  }

  // Large '?' screen: '*' returns to About.
  if (mode == MODE_QUESTION) {
    if (key == '*') {
      setMode(MODE_ABOUT);
      uiDirty = true;
    }
    return;
  }

  // 'D' is global: works from menus, tools, Sub-GHz RX and LED control.
  // On HOME it is first offered to the B-A-D-A sequence; otherwise (or when
  // the sequence is not in progress) it opens Settings as usual.
  if (key == 'D') {
    if (mode == MODE_HOME) {
      if (homeBadaFeed(key) == 0) handleGlobalSettingsKey();
      return;
    }
    if (mode == MODE_BAD_APPLE) return;   // '*' is the only exit
    if (mode == MODE_ABOUT) {             // About -> back to Settings
      setMode(MODE_SETTINGS);
      return;
    }
    handleGlobalSettingsKey();
    return;
  }

  switch (mode) {
    case MODE_HOME:          handleHomeKey(key);          break;
    case MODE_MAIN:          handleMainKey(key);          break;
    case MODE_RX:            handleRxKey(key);            break;
    case MODE_SAVE_SELECT:   handleSaveKey(key);          break;
    case MODE_FREQUENCY:     handleFrequencyKey(key);     break;
    case MODE_RSSI:
      if (key == '*') goMain();
      break;
    case MODE_MESSAGE:
      if (key == '*') goMain();
      break;
    case MODE_TX:
      break;      // ignore keys while transmitting
    case MODE_WIFI_MENU:     handleWifiMenuKey(key);      break;
    case MODE_BLE_MENU:      handleBleMenuKey(key);       break;
    case MODE_SETTINGS:      handleSettingsKey(key);      break;
    case MODE_ABOUT:         handleAboutKey(key);         break;
    case MODE_LED_MENU:      handleLedMenuKey(key);       break;
    case MODE_BROWSER_MENU:  handleBrowserMenuKey(key);   break;
    case MODE_BROWSER_PAGE:  handleBrowserPageKey(key);   break;
    case MODE_BROWSER_WIFI:  handleBrowserWifiKey(key);   break;
    case MODE_BROWSER_WIFI_FAIL: handleBrowserWifiFailKey(key); break;
    case MODE_BROWSER_NO_WIFI: handleBrowserNoWifiKey(key); break;
    case MODE_BROWSER_SETTINGS: handleBrowserSettingsKey(key); break;
    case MODE_WIRELESS_TOOL: handleWirelessToolKey(key);  break;
    case MODE_USB_MODEM_MENU: handleUsbModemMenuKey(key); break;
    case MODE_USB_MODEM_STATUS: handleUsbModemStatusKey(key); break;
    case MODE_USB_MODEM_WIFI_SCAN: handleUsbModemWifiKey(key); break;
    case MODE_USB_MODEM_WIFI_FAIL: handleUsbModemWifiFailKey(key); break;
    case MODE_USB_MODEM_WIFI_CONNECT: handleUsbModemWifiConnectKey(key); break;
    case MODE_BAD_APPLE:
      if (key == '*') {
        homeTitleBadApple = !homeTitleBadApple;
        setMode(MODE_HOME);
        uiDirty = true;
#ifdef WT_RAW_SELFTEST
        Serial.printf("BAD APPLE: exit, title=%s codename=%s\n",
                      homeHeaderText(), aboutCodenameText());
#endif
      }
      break;
    default: break;
  }
}

// ---------------------------------------------------------------------------
// Digit navigation: 1..9 -> items 1..9, 0 -> item 10 (only if count >= 10).
// Single press moves the cursor; second press of the same digit within
// DIGIT_DOUBLE_MS on that item returns true (immediate run/open).
// ---------------------------------------------------------------------------
bool digitNavEvent(char key, uint8_t count, uint8_t* index,
                   DigitNavState* nav, uint32_t now) {
  uint8_t target;
  if (key == '0') target = 9;
  else if (key >= '1' && key <= '9') target = (uint8_t)(key - '1');
  else return false;

  if (target >= count) return false;

  if (nav->lastDigit == key &&
      (uint32_t)(now - nav->lastMs) <= DIGIT_DOUBLE_MS &&
      *index == target) {
    nav->lastDigit = 0;
    nav->lastMs = 0;
    return true;
  }

  *index = target;
  nav->lastDigit = key;
  nav->lastMs = now;
  uiDirty = true;
  return false;
}

// ---------------------------------------------------------------------------
// Home menu
// ---------------------------------------------------------------------------
void openHomeItem() {
  switch (homeIndex) {
    case 0: goMain();           break;   // Sub-GHz / CC1101
    case 1: enterWifiMenu();    break;
    case 2: enterBleMenu();     break;
    case 3: enterLedMenu();     break;
    case 4: enterBrowserMenu(); break;
    case 5: enterUsbModemMenu(); break;
    default: break;
  }
}

// Secret code on the home screen: keep the last four digits (2.5 s window)
// and toggle the title on 1-2-0-4 or 2-0-1-1.
bool homeEggFeed(char key) {
  if (key < '0' || key > '9') return false;

  uint32_t now = millis();
  if ((uint32_t)(now - homeEggLastMs) > HOME_EGG_TIMEOUT_MS) homeEggLen = 0;
  homeEggLastMs = now;

  if (homeEggLen < 4) {
    homeEggBuf[homeEggLen++] = (uint8_t)key;
  } else {
    memmove(homeEggBuf, homeEggBuf + 1, 3);
    homeEggBuf[3] = (uint8_t)key;
  }
  if (homeEggLen < 4) return false;

  bool codeA = homeEggBuf[0] == '1' && homeEggBuf[1] == '2' &&
               homeEggBuf[2] == '0' && homeEggBuf[3] == '4';
  bool codeB = homeEggBuf[0] == '2' && homeEggBuf[1] == '0' &&
               homeEggBuf[2] == '1' && homeEggBuf[3] == '1';
  if (!codeA && !codeB) return false;

  homeEggLen = 0;
  homeNoneLen = 0;
  homeSonicLen = 0;
  homeBadaLen = 0;
  homeUsbLen = 0;
  eggSonicActive = false;       // any title combo resets codename to USB
  eggNoneActive = false;
  homeTitleBadApple = false;
  homeTitleUsb = false;
  homeTitleAlt = !homeTitleAlt;
  uiDirty = true;
#ifdef WT_RAW_SELFTEST
  Serial.printf("Home title: %s codename=%s\n", homeHeaderText(),
                aboutCodenameText());
#endif
  return true;
}

// 8-7-2 on the home screen (2 s between presses): USB rotating screen.
bool homeUsbFeed(char key) {
  if (key < '0' || key > '9') return false;

  uint32_t now = millis();
  if ((uint32_t)(now - homeUsbLastMs) > HOME_USB_TIMEOUT_MS) homeUsbLen = 0;
  homeUsbLastMs = now;

  if (key == HOME_USB_CODE[homeUsbLen]) {
    homeUsbLen++;
  } else {
    homeUsbLen = (key == '8') ? 1 : 0;
  }

  if (homeUsbLen == 3) {
    homeUsbLen = 0;
    homeEggLen = 0;
    homeNoneLen = 0;
    homeSonicLen = 0;
    homeBadaLen = 0;
    startUsbEgg(MODE_HOME, true, true);
    return true;
  }
  return false;
}

// 7-6-5 on the home screen: ring animation and SONIC title toggle.
bool homeSonicFeed(char key) {
  if (key < '0' || key > '9') return false;

  uint32_t now = millis();
  if ((uint32_t)(now - homeSonicLastMs) > HOME_SONIC_TIMEOUT_MS)
    homeSonicLen = 0;
  homeSonicLastMs = now;

  static const char SEQ[4] = "765";
  if (key == SEQ[homeSonicLen]) {
    homeSonicLen++;
  } else {
    homeSonicLen = (key == '7') ? 1 : 0;
  }

  if (homeSonicLen == 3) {
    homeSonicLen = 0;
    homeNoneLen = 0;
    homeEggLen = 0;
    homeBadaLen = 0;
    startSonic(MODE_HOME, true);
    return true;
  }
  return false;
}

// 0-1-0-1 on the home screen (3 s between presses): live random ASCII effect.
bool homeNoneFeed(char key) {
  if (key < '0' || key > '9') return false;

  uint32_t now = millis();
  if ((uint32_t)(now - homeNoneLastMs) > HOME_NONE_TIMEOUT_MS) homeNoneLen = 0;
  homeNoneLastMs = now;

  if (key == HOME_NONE_CODE[homeNoneLen]) {
    homeNoneLen++;
  } else {
    homeNoneLen = (key == '0') ? 1 : 0;
  }

  if (homeNoneLen == 4) {
    homeNoneLen = 0;
    homeEggLen = 0;
    homeSonicLen = 0;
    homeBadaLen = 0;
    homeUsbLen = 0;
    startNoneEffect();
    return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
// B-A-D-A easter egg: Bad Apple!! 00:00-02:19, 128x64, 15 fps.
//
// bad_apple_data.h stores the whole clip as one sequential XOR+RLE stream
// (PROGMEM). Per frame delta[i] = cur[i] ^ prev[i] over the 1024-byte SSD1306
// page buffer, so the decoder patches display.getBuffer() in place:
//   0xFF        end of frame (bytes not touched keep their previous value)
//   0x00..0x7F  skip (cmd + 1) bytes
//   0x80..0xBF  XOR the next byte (cmd - 0x80 + 1) times
//   0xC0..0xFE  XOR the next (cmd - 0xC0 + 1) literal bytes
// The code ranges never overlap, so 0x40..0x7F can no longer be mistaken for
// a repeat. No offset table, no heap, no delay().
// ---------------------------------------------------------------------------
static uint32_t badApplePos = 0;          // index into BAD_APPLE_STREAM

void badAppleReset() {
  badApplePos = 0;
  memset(display.getBuffer(), 0, BAD_APPLE_BYTES);
}

void badAppleDecodeFrame() {
  uint8_t* buf = display.getBuffer();
  const uint32_t len = (uint32_t)sizeof(BAD_APPLE_STREAM);

  if (badApplePos >= len) {
    badApplePos = 0;
    memset(buf, 0, BAD_APPLE_BYTES);      // frame 0 delta is relative to zeros
  }

  uint16_t pos = 0;
  while (badApplePos < len) {
    uint8_t cmd = pgm_read_byte(&BAD_APPLE_STREAM[badApplePos++]);
    if (cmd == 0xFF) break;                          // end of frame
    if (cmd < 0x80) {                                // skip
      pos = (uint16_t)(pos + cmd + 1);
      if (pos > BAD_APPLE_BYTES) pos = BAD_APPLE_BYTES;
    } else if (cmd < 0xC0) {                         // XOR repeat
      uint8_t v = pgm_read_byte(&BAD_APPLE_STREAM[badApplePos++]);
      uint8_t n = (uint8_t)(cmd - 0x80 + 1);
      for (uint8_t i = 0; i < n && pos < BAD_APPLE_BYTES; i++) buf[pos++] ^= v;
    } else {                                         // XOR literals
      uint8_t n = (uint8_t)(cmd - 0xC0 + 1);
      for (uint8_t i = 0; i < n && pos < BAD_APPLE_BYTES; i++)
        buf[pos++] ^= pgm_read_byte(&BAD_APPLE_STREAM[badApplePos++]);
    }
  }
}

void startBadApple() {
  badAppleReset();                 // always start from 00:00
  setMode(MODE_BAD_APPLE);
  uiDirty = true;
#ifdef WT_RAW_SELFTEST
  Serial.println("BAD APPLE: start (B-A-D-A)");
#endif
}

void drawBadAppleScreen() {
  badAppleDecodeFrame();

#ifdef WT_RAW_SELFTEST
  static uint16_t frames = 0;
  frames++;
  if ((frames % 15) == 0) {        // one line per second at 15 fps
    Serial.printf("BAD APPLE: frame=%u\n", (unsigned)frames);
  }
#endif
}

// Returns 0 = not a BADA key / no match, 1 = animation started,
// 2 = 'D' was consumed as a BADA prefix (Settings must not open).
int homeBadaFeed(char key) {
  if (key != 'B' && key != 'A' && key != 'D') return 0;

  uint32_t now = millis();
  if ((uint32_t)(now - homeBadaLastMs) > HOME_BADA_TIMEOUT_MS) homeBadaLen = 0;
  homeBadaLastMs = now;

  if (key == HOME_BADA_CODE[homeBadaLen]) {
    homeBadaLen++;
  } else {
    homeBadaLen = (key == 'B') ? 1 : 0;    // a new B can start a fresh try
  }

  if (homeBadaLen == 4) {
    homeBadaLen = 0;
    homeNoneLen = 0;
    homeEggLen = 0;
    homeSonicLen = 0;
    homeUsbLen = 0;
    eggSonicActive = false;      // B-A-D-A resets codename to USB
    eggNoneActive = false;
    homeTitleUsb = false;
    startBadApple();
    return 1;
  }
  if (key == 'D' && homeBadaLen >= 2) return 2;
  return 0;
}

void handleHomeKey(char key) {
  if (homeBadaFeed(key) == 1) return;   // B-A-D-A started the animation
  if (homeSonicFeed(key)) return;       // 7-6-5 ring animation
  if (homeNoneFeed(key)) return;        // 0-1-0-1 random ASCII effect
  if (homeUsbFeed(key)) return;         // 8-7-2 USB rotating screen
  homeEggFeed(key);          // secret title code; never blocks navigation

  if (digitNavEvent(key, HOME_COUNT, &homeIndex, &homeDigitNav, millis())) {
    openHomeItem();
    return;
  }

  switch (key) {
    case 'A':
      homeIndex = (homeIndex == 0) ? (uint8_t)(HOME_COUNT - 1)
                                   : (uint8_t)(homeIndex - 1);
      homeDigitNav.lastDigit = 0;
      uiDirty = true;
      break;
    case 'B':
      homeIndex = (uint8_t)((homeIndex + 1) % HOME_COUNT);
      homeDigitNav.lastDigit = 0;
      uiDirty = true;
      break;
    case '#':
      openHomeItem();
      break;
    case '*':
      uiDirty = true;
      break;
    default: break;
  }
  listWindow(HOME_COUNT, homeIndex, HOME_VISIBLE_ROWS, &homeTop);
}

// ---------------------------------------------------------------------------
// Settings menu
// ---------------------------------------------------------------------------
// Pause whatever is running so the settings screen cannot fight the radio.
void pauseActiveModeForSettings() {
  if (mode == MODE_RX || mode == MODE_RSSI) {
    settingsPrevReceiver = receiverActive;
    stopReceiver();
    return;
  }
  if (mode == MODE_WIRELESS_TOOL) {
    if (wtTool == WT_BLE_GATT) bleGattDisconnect();
    wirelessRadioOff();
  }
  if (mode == MODE_USB_MODEM_MENU || mode == MODE_USB_MODEM_STATUS ||
      mode == MODE_USB_MODEM_WIFI_SCAN || mode == MODE_USB_MODEM_WIFI_FAIL ||
      mode == MODE_USB_MODEM_WIFI_CONNECT) {
    usbModemShutdown();
    settingsReturnMode = MODE_USB_MODEM_MENU;
  }
}

void resumePreviousModeFromSettings() {
  UiMode back = settingsReturnMode;
  if (back == MODE_SETTINGS || back == MODE_MESSAGE || back == MODE_ABOUT) {
    back = MODE_HOME;
  }

  if (back == MODE_USB_MODEM_MENU || back == MODE_USB_MODEM_STATUS ||
      back == MODE_USB_MODEM_WIFI_SCAN || back == MODE_USB_MODEM_WIFI_FAIL ||
      back == MODE_USB_MODEM_WIFI_CONNECT) {
    enterUsbModemMenu();
  } else if (back == MODE_RX) {
    setMode(MODE_RX);
    if (settingsPrevReceiver) startReceiver();
    uiDirty = true;
  } else if (back == MODE_RSSI) {
    enterRssiMode();
  } else if (back == MODE_WIRELESS_TOOL) {
    // The radio was switched off, so return to this tool's setup screen.
    wtTool = settingsReturnTool;
    wtPhase = 0;
    setMode(MODE_WIRELESS_TOOL);
    uiDirty = true;
  } else {
    setMode(back);
  }
}

void enterSettingsMenu() {
  if (mode == MODE_SETTINGS) return;
  settingsReturnMode = mode;
  settingsReturnTool = wtTool;
  settingsReturnPhase = wtPhase;
  settingsPrevReceiver = receiverActive;
  pauseActiveModeForSettings();

  settingsIndex = 0;
  settingsTop = 0;
  settingsDigitNav.lastDigit = 0;
  settingsDigitNav.lastMs = 0;
  setMode(MODE_SETTINGS);
  Serial.println("Settings menu");
}

void leaveSettings() {
  resumePreviousModeFromSettings();
}

// Called from loop() before any active mode sees the key.
void handleGlobalSettingsKey() {
  if (mode == MODE_SETTINGS) {
    leaveSettings();
    return;
  }
  if (mode == MODE_TX) return;        // never interrupt a transmission
  enterSettingsMenu();
}

void enterFlashMode() {
  stopReceiver();
  usbModemShutdown();
  wirelessRadioOff();
  showMessage("FLASH MODE", "BOOTLOADER MODE", "Ready for USB flash",
              MODE_HOME, 2000);
  drawUi();
  Serial.println("Flash Mode: BOOTLOADER MODE / Ready for USB flash");
  delay(900);
#if defined(CONFIG_TINYUSB_ENABLED) && CONFIG_TINYUSB_ENABLED
  usb_persist_restart(RESTART_BOOTLOADER);
#endif
  REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
  esp_restart();
  while (true) delay(1000);
}

void rebootFromSettings() {
  stopReceiver();
  usbModemShutdown();
  wirelessRadioOff();
  showMessage("REBOOT", "Rebooting...", "", MODE_HOME, 2000);
  drawUi();
  Serial.println("Rebooting...");
  delay(700);
  ESP.restart();
  while (true) delay(1000);
}

// Run the selected Settings item ('#' or a double tap on its digit).
void activateSettingsItem() {
  if (settingsIndex == 0) {
    toggleKeepAliveSetting();
  } else if (settingsIndex == 1) {
    enterAboutScreen();
#ifdef WT_RAW_SELFTEST
    Serial.println("About screen");
#endif
  } else if (settingsIndex == 2) {
    enterFlashMode();
  } else {
    rebootFromSettings();
  }
}

void handleSettingsKey(char key) {
  if (key == '*' || key == 'D') {
    leaveSettings();
    return;
  }

  if (digitNavEvent(key, SETTINGS_COUNT, &settingsIndex, &settingsDigitNav,
                    millis())) {
    activateSettingsItem();
    return;
  }

  if (key == 'A') {
    settingsIndex = (settingsIndex == 0)
                        ? (uint8_t)(SETTINGS_COUNT - 1)
                        : (uint8_t)(settingsIndex - 1);
    settingsDigitNav.lastDigit = 0;
    uiDirty = true;
  } else if (key == 'B') {
    settingsIndex = (uint8_t)((settingsIndex + 1) % SETTINGS_COUNT);
    settingsDigitNav.lastDigit = 0;
    uiDirty = true;
  } else if (key == '#') {
    activateSettingsItem();
  }
}

// ---------------------------------------------------------------------------
// WiFi / BLE submenu navigation (A/B, #, *, digits)
// ---------------------------------------------------------------------------
void handleWifiMenuKey(char key) {
  if (digitNavEvent(key, WT_WIFI_COUNT, &wtMenuIndex, &wifiDigitNav,
                    millis())) {
    runWirelessTool(wtMenuIndex);
    return;
  }

  if (key == 'A') {
    wtMenuIndex = (wtMenuIndex == 0) ? (uint8_t)(WT_WIFI_COUNT - 1)
                                     : (uint8_t)(wtMenuIndex - 1);
    wifiDigitNav.lastDigit = 0;
    uiDirty = true;
  } else if (key == 'B') {
    wtMenuIndex = (uint8_t)((wtMenuIndex + 1) % WT_WIFI_COUNT);
    wifiDigitNav.lastDigit = 0;
    uiDirty = true;
  } else if (key == '#') {
    runWirelessTool(wtMenuIndex);
  } else if (key == '*') {
    goHome();
  }
}

void handleBleMenuKey(char key) {
  if (digitNavEvent(key, WT_BLE_COUNT, &bleMenuIndex, &bleDigitNav,
                    millis())) {
    runWirelessTool((uint8_t)(WT_WIFI_COUNT + bleMenuIndex));
    return;
  }

  if (key == 'A') {
    bleMenuIndex = (bleMenuIndex == 0) ? (uint8_t)(WT_BLE_COUNT - 1)
                                       : (uint8_t)(bleMenuIndex - 1);
    bleDigitNav.lastDigit = 0;
    uiDirty = true;
  } else if (key == 'B') {
    bleMenuIndex = (uint8_t)((bleMenuIndex + 1) % WT_BLE_COUNT);
    bleDigitNav.lastDigit = 0;
    uiDirty = true;
  } else if (key == '#') {
    runWirelessTool((uint8_t)(WT_WIFI_COUNT + bleMenuIndex));
  } else if (key == '*') {
    goHome();
  }
}
