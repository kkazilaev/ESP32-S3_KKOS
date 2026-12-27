/*
  text_browser.ino
  ============================================================================
  Text browser for KKOS v1.8.1 (SONIC).

  Menu
    1. Enter URL          - on-screen keyboard
    2. FrogFind Search    - http://frogfind.com/?q=...&lang=ru|en
    3. Weather            - Open-Meteo; city auto-detected by Wi-Fi or manual
    4. NPR Text News      - https://text.npr.org/
    5. Wi-Fi Connect      - always scan, then connect / retry / forget saved
    6. Browser Settings   - Site Lang: [RU / EN]

  Page
    A / B   scroll one line
    1..9    follow numbered link
    C       new URL (Weather page: enter city)
    #       Weather page: reset city to Wi-Fi auto-detection
    *       back to the browser menu

  Weather city is detected with ip-api.com from the current Wi-Fi connection.
  A manual city is geocoded with Open-Meteo and stored in Preferences
  "kkos_cfg" as weather_city / weather_lat / weather_lon.

  The HTML page is downloaded into a 64 KB PSRAM buffer (ps_malloc), then
  reduced to plain ASCII text: <script>, <style> and <head> are removed, tags
  are stripped, links are numbered [1]..[20], Cyrillic is transliterated when
  Site Lang is RU. Words are reflowed to 21 columns; empty lines are collapsed.
  Leaving the browser (menu -> *) switches Wi-Fi off and frees the buffer.

  On-screen keyboard (modal, C switches, mode saved in Preferences "kbd_mode")
    T9:  digits 2..9 letters, 0 space/0, 1 punctuation
         A backspace, B case, C OSK, # confirm, * cancel
    OSK: 2 up, 8 down, 4 left, 6 right, 5 insert, 3 case,
         A DEL, # Enter, C T9, * cancel
  ============================================================================
*/

constexpr uint32_t BR_BUF_SIZE   = 65536;
constexpr uint16_t BR_TEXT_SIZE  = 8192;
constexpr uint8_t  BR_LINK_MAX   = 20;
constexpr uint8_t  BR_AP_MAX     = 16;
constexpr uint8_t  BR_MENU_COUNT = 6;
constexpr uint8_t  BR_ROWS       = 5;
constexpr uint8_t  BR_LINE_CHARS = 21;
constexpr uint8_t  BR_SITE_LANG_RU = 0;
constexpr uint8_t  BR_SITE_LANG_EN = 1;
constexpr char     BR_SITE_LANG_KEY[] = "site_lang";
constexpr char     BR_CFG_NAMESPACE[] = "kkos_cfg";
constexpr char     BR_IPWHO_URL[] = "http://ipwho.is/";
constexpr char     BR_IP_URL[] =
    "http://ip-api.com/json/?fields=status,city,lat,lon";
constexpr char     BR_GEO_URL[] =
    "https://geocoding-api.open-meteo.com/v1/search?name=";
constexpr char     BR_WEATHER_URL_BASE[] =
    "https://api.open-meteo.com/v1/forecast?latitude=";
constexpr char     BR_WEATHER_URL_FIELDS[] =
    "&current=temperature_2m,relative_humidity_2m,apparent_temperature,"
    "weather_code,wind_speed_10m,wind_direction_10m,surface_pressure"
    "&wind_speed_unit=ms";

static uint8_t* brBuf = nullptr;
static uint16_t brLen = 0;
static char     brText[BR_TEXT_SIZE];
static uint16_t brTextLen = 0;
static uint16_t brScroll = 0;
static char     brUrl[192] = "";
static char     brStatus[20] = "";
static char     brLinks[BR_LINK_MAX][192];
static uint8_t  brLinkCount = 0;
static uint8_t  brMenuIndex = 0;
static uint8_t  brMenuTop = 0;
static DigitNavState brDigitNav = {0, 0};
static uint8_t  brSiteLang = BR_SITE_LANG_RU;
static bool     brSiteLangLoaded = false;
static uint8_t  brWifiFailSel = 0;
static char     brReflowBuf[BR_TEXT_SIZE];
static bool     brPageWeather = false;
static int      brHttpCode = -1;

static char    brApSsid[BR_AP_MAX][33];
static int8_t  brApRssi[BR_AP_MAX];
static uint8_t brApEnc[BR_AP_MAX];
static uint8_t brApCount = 0;
static uint8_t brWifiIndex = 0, brWifiTop = 0;
static char    brWifiSsid[33] = "";
static bool    brWifiEncrypted = false;

static char    brWeatherCity[33] = "";
static float   brWeatherLat = 0.0f;
static float   brWeatherLon = 0.0f;

// ---------------------------------------------------------------------------
// Cancelable HTTP job for the browser Loading screen.
// The request runs in a worker task; loop-side waits still poll the keypad.
// ---------------------------------------------------------------------------
struct BrHttpRequest {
  char url[192];
  char acceptLang[32];
  bool https;
  bool frog;
  bool ipLookup;
  uint16_t timeoutMs;
  volatile int code;
  volatile uint16_t len;
};

static BrHttpRequest brHttpReq;
static WiFiClientSecure brHttpSecure;
static WiFiClient brHttpPlain;
static HTTPClient brHttpClient;
static volatile bool brHttpRunning = false;
static volatile bool brAbort = false;
static uint8_t brAbortRoute = 0;        // 0 none, 1 browser menu, 2 settings

// ---------------------------------------------------------------------------
// On-screen keyboard state
// ---------------------------------------------------------------------------
enum KbdPurpose : uint8_t {
  KBD_URL = 0,
  KBD_SEARCH,
  KBD_WIFI_PASS,
  KBD_CITY,
  KBD_USB_MODEM_PASS,
  KBD_USB_MODEM_MAC
};

static bool     kbdOn = false;
static char     kbdTitle[20];
static char     kbdBuf[96];
static uint8_t  kbdLen = 0;
static uint8_t  kbdPurpose = KBD_URL;
static uint8_t  kbdMaxLen = 64;
static UiMode   kbdReturn = MODE_BROWSER_MENU;
static uint8_t  kbdMode = 0;          // 0 T9, 1 OSK
static bool     kbdLoaded = false;
static bool     kbdUpper = false;
static uint8_t  kbdOskIdx = 0;
static char     kbdLastDigit = 0;
static uint32_t kbdLastMs = 0;
static int16_t  kbdT9Pos = -1;

static const char* const T9_CHARS[10] = {
  " 0",        // 0: space / 0
  "./:-_@1",   // 1: . / : - _ @ 1
  "abc2", "def3", "ghi4", "jkl5",
  "mno6", "pqrs7", "tuv8", "wxyz9"
};

static const char* const OSK_KEYS[44] = {
  "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", ".",
  "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "/",
  "a", "s", "d", "f", "g", "h", "j", "k", "l", "-", ":",
  "z", "x", "c", "v", "b", "n", "m", "_", "@", "SP", "DEL"
};

static void brLoadSiteLang() {
  if (brSiteLangLoaded) return;
  Preferences p;
  p.begin(BR_CFG_NAMESPACE, true);
  brSiteLang = p.getUChar(BR_SITE_LANG_KEY, BR_SITE_LANG_RU);
  p.end();
  if (brSiteLang > BR_SITE_LANG_EN) brSiteLang = BR_SITE_LANG_RU;
  brSiteLangLoaded = true;
}

static void brSaveSiteLang() {
  Preferences p;
  p.begin(BR_CFG_NAMESPACE, false);
  p.putUChar(BR_SITE_LANG_KEY, brSiteLang);
  p.end();
  brSiteLangLoaded = true;
}

static const char* brAcceptLanguage() {
  return (brSiteLang == BR_SITE_LANG_RU) ? "ru-RU,ru;q=0.9"
                                         : "en-US,en;q=0.9";
}

static const char* brSiteLangLabel() {
  return (brSiteLang == BR_SITE_LANG_RU) ? "RU" : "EN";
}

static String urlEncode(const String& input) {
  String enc;
  enc.reserve(input.length() * 3);
  static const char HEX_DIGITS[] = "0123456789ABCDEF";
  for (size_t i = 0; i < input.length(); i++) {
    char c = input[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
        c == '~') {
      enc += c;
    } else if (c == ' ') {
      enc += '+';
    } else {
      uint8_t v = (uint8_t)c;
      enc += '%';
      enc += HEX_DIGITS[v >> 4];
      enc += HEX_DIGITS[v & 0x0F];
    }
  }
  return enc;
}

static void kbdLoadPref() {
  if (kbdLoaded) return;
  Preferences p;
  p.begin("kbd_mode", true);
  kbdMode = p.getUChar("mode", 0);
  p.end();
  if (kbdMode > 1) kbdMode = 0;
  kbdLoaded = true;
}

static void kbdSavePref() {
  Preferences p;
  p.begin("kbd_mode", false);
  p.putUChar("mode", kbdMode);
  p.end();
}

static char kbdApplyCase(char c) {
  if (c >= 'a' && c <= 'z')
    return kbdUpper ? (char)toupper((unsigned char)c) : c;
  return c;
}

static void kbdInsert(char c) {
  if (kbdLen >= kbdMaxLen) return;
  kbdBuf[kbdLen++] = c;
  kbdBuf[kbdLen] = '\0';
  kbdT9Pos = -1;
  uiDirty = true;
}

static void kbdBackspace() {
  if (kbdLen == 0) return;
  kbdBuf[--kbdLen] = '\0';
  kbdT9Pos = -1;
  uiDirty = true;
}

static void kbdT9Key(char key) {
  uint8_t digit = (uint8_t)(key - '0');
  const char* set = T9_CHARS[digit];
  uint8_t n = (uint8_t)strlen(set);
  uint32_t now = millis();

  bool repeat = (key == kbdLastDigit) &&
                (uint32_t)(now - kbdLastMs) <= 800u &&
                (kbdT9Pos >= 0) && (kbdT9Pos == (int16_t)(kbdLen - 1));

  if (repeat && kbdLen > 0) {
    char base = (char)tolower((unsigned char)kbdBuf[kbdT9Pos]);
    uint8_t next = 0;
    for (uint8_t i = 0; i < n; i++) {
      if ((char)tolower((unsigned char)set[i]) == base) {
        next = (uint8_t)((i + 1) % n);
        break;
      }
    }
    kbdBuf[kbdT9Pos] = kbdApplyCase(set[next]);
    uiDirty = true;
  } else {
    kbdInsert(kbdApplyCase(set[0]));
    if (kbdLen > 0) kbdT9Pos = (int16_t)(kbdLen - 1);
  }

  kbdLastDigit = key;
  kbdLastMs = now;
}

void browserCitySubmit(const char* city);
static void browserWeatherLoad();

static void kbdConfirm() {
  char value[96];
  copyText(value, sizeof(value), kbdBuf);
  uint8_t purpose = kbdPurpose;
  UiMode back = kbdReturn;
  kbdOn = false;
  setMode(back);
#ifdef WT_RAW_SELFTEST
  Serial.printf("KBD: confirm '%s'\n", value);
#endif

  if (purpose == KBD_URL)         browserSubmitUrl(value);
  else if (purpose == KBD_SEARCH) browserSearch(value);
  else if (purpose == KBD_CITY)   browserCitySubmit(value);
  else if (purpose == KBD_USB_MODEM_PASS) usbModemWifiPassword(value);
  else if (purpose == KBD_USB_MODEM_MAC)  usbModemMacManual(value);
  else                            browserWifiPassword(value);
}

static void kbdCancel() {
  kbdOn = false;
  setMode(kbdReturn);
}

void kbdOpen(const char* title, const char* initial, uint8_t purpose,
             uint8_t maxLen) {
  kbdLoadPref();
  copyText(kbdTitle, sizeof(kbdTitle), title);
  copyText(kbdBuf, sizeof(kbdBuf), initial ? initial : "");
  kbdLen = (uint8_t)strlen(kbdBuf);
  kbdPurpose = purpose;
  kbdMaxLen = (maxLen > 94) ? 94 : maxLen;
  if (kbdLen > kbdMaxLen) {
    kbdLen = kbdMaxLen;
    kbdBuf[kbdLen] = '\0';
  }
  kbdReturn = mode;
  kbdOn = true;
  kbdT9Pos = -1;
  kbdLastDigit = 0;
  kbdLastMs = 0;
  kbdOskIdx = 0;
  kbdUpper = false;                       // T9 starts lowercase

#ifdef WT_RAW_SELFTEST
  Serial.printf("KBD: open mode=%s title=%s\n", kbdMode == 0 ? "T9" : "OSK",
                kbdTitle);
#endif
  setMode(MODE_KEYBOARD);
}

bool kbdActive() {
  return kbdOn && (mode == MODE_KEYBOARD);
}

void kbdHandleKey(char key) {
  if (key == '*') {
    kbdCancel();
    return;
  }
  if (key == 'C') {
    kbdMode = (kbdMode == 0) ? 1 : 0;
    kbdSavePref();
#ifdef WT_RAW_SELFTEST
    Serial.printf("KBD: mode=%s\n", kbdMode == 0 ? "T9" : "OSK");
#endif
    uiDirty = true;
    return;
  }

  if (kbdMode == 0) {
    if (key >= '0' && key <= '9') {
      kbdT9Key(key);
      return;
    }
    switch (key) {
      case 'A': kbdBackspace(); break;
      case 'B': kbdUpper = !kbdUpper; uiDirty = true; break;
      case '#': kbdConfirm(); break;
      default: break;
    }
    return;
  }

  switch (key) {
    case '2':
      kbdOskIdx = (kbdOskIdx >= 11) ? (uint8_t)(kbdOskIdx - 11)
                                    : (uint8_t)(kbdOskIdx + 33);
      uiDirty = true;
      break;
    case '8':
      kbdOskIdx = (uint8_t)((kbdOskIdx + 11) % 44);
      uiDirty = true;
      break;
    case '4':
      kbdOskIdx = ((kbdOskIdx % 11) == 0) ? (uint8_t)(kbdOskIdx + 10)
                                          : (uint8_t)(kbdOskIdx - 1);
      uiDirty = true;
      break;
    case '6':
      kbdOskIdx = ((kbdOskIdx % 11) == 10) ? (uint8_t)(kbdOskIdx - 10)
                                           : (uint8_t)(kbdOskIdx + 1);
      uiDirty = true;
      break;
    case '5': {
      const char* k = OSK_KEYS[kbdOskIdx];
      if (strcmp(k, "SP") == 0) kbdInsert(' ');
      else if (strcmp(k, "DEL") == 0) kbdBackspace();
      else kbdInsert(kbdApplyCase(k[0]));
      break;
    }
    case '3':
      kbdUpper = !kbdUpper;
      uiDirty = true;
      break;
    case 'A':
      kbdBackspace();
      break;
    case '#':
      kbdConfirm();
      break;
    default:
      break;
  }
}

void drawKeyboardScreen() {
  beginFrame();
  drawHeader(kbdTitle);

  display.setTextColor(SSD1306_BLACK);
  display.setCursor(106, 1);
  display.print(kbdMode == 0 ? "T9" : "OSK");
  if (kbdUpper) display.print("^");
  display.setTextColor(SSD1306_WHITE);

  const char* shown = kbdBuf;
  if (kbdLen > 20) shown = kbdBuf + (kbdLen - 20);
  display.setCursor(0, 11);
  display.print(shown);
  int16_t cx = (int16_t)(strlen(shown) * 6);
  if (cx > 120) cx = 120;
  display.setCursor(cx, 11);
  display.print("_");

  if (kbdMode == 0) {
    display.setCursor(0, 26);
    display.print("2-9 letters  0 space");
    display.setCursor(0, 36);
    display.print("A del  B case  C OSK");
    display.setCursor(0, 46);
    display.print("# OK   * cancel");
    return;
  }

  for (uint8_t r = 0; r < 4; r++) {
    int16_t y = 20 + (int16_t)r * 9;
    for (uint8_t c = 0; c < 11; c++) {
      uint8_t idx = (uint8_t)(r * 11 + c);
      const char* label = OSK_KEYS[idx];
      int16_t x, w;
      if (r < 3) {
        x = (int16_t)((c * SCREEN_WIDTH) / 11);
        w = (int16_t)(((c + 1) * SCREEN_WIDTH) / 11) - x;
      } else if (c < 9) {
        x = (int16_t)c * 10;
        w = 10;
      } else if (c == 9) {
        x = 90;
        w = 19;
      } else {
        x = 109;
        w = 19;
      }
      if (idx == kbdOskIdx) {
        display.fillRect(x, y - 1, w, 8, SSD1306_WHITE);
        display.setTextColor(SSD1306_BLACK);
      } else {
        display.setTextColor(SSD1306_WHITE);
      }
      int16_t tw = (int16_t)strlen(label) * 6;
      display.setCursor(x + (w - tw) / 2, y);
      display.print(label);
    }
  }
  display.setTextColor(SSD1306_WHITE);

  display.setCursor(0, 56);
  display.print("5 ins 3 Aa A del C:T9");
}

// ---------------------------------------------------------------------------
// Small text helpers
// ---------------------------------------------------------------------------
static void brNewline() {
  if (brTextLen == 0) return;
  if (brText[brTextLen - 1] == '\n') return;
  if (brTextLen < BR_TEXT_SIZE - 1) {
    brText[brTextLen++] = '\n';
    brText[brTextLen] = '\0';
  }
}

static uint16_t brLineLen = 0;

static void brAppend(char c) {
  if (c == '\n') {
    brNewline();
    brLineLen = 0;
    return;
  }
  if (c == '\r' || c == '\t') c = ' ';
  if ((uint8_t)c < 32) return;
  if (brLineLen == 0 && c == ' ') return;
  if (brTextLen < BR_TEXT_SIZE - 1) {
    brText[brTextLen++] = c;
    brText[brTextLen] = '\0';
    brLineLen++;
  }
}

// Reflow collected text into 21-column lines on word boundaries. Paragraph
// breaks become single newlines; runs of empty lines are removed.
static void brReflow() {
  uint16_t out = 0;
  uint16_t line = 0;
  uint16_t i = 0;

  while (i < brTextLen && out < BR_TEXT_SIZE - 2) {
    if (brText[i] == '\n') {
      if (line > 0) {
        brReflowBuf[out++] = '\n';
        line = 0;
      }
      while (i < brTextLen && brText[i] == '\n') i++;
      continue;
    }

    while (i < brTextLen && brText[i] == ' ') i++;
    if (i >= brTextLen) break;
    if (brText[i] == '\n') continue;

    uint16_t ws = i;
    while (i < brTextLen && brText[i] != ' ' && brText[i] != '\n') i++;
    uint16_t wl = (uint16_t)(i - ws);
    if (wl == 0) continue;

    if (line > 0 && (uint16_t)(line + 1 + wl) > BR_LINE_CHARS) {
      brReflowBuf[out++] = '\n';
      line = 0;
    }
    if (line > 0) {
      brReflowBuf[out++] = ' ';
      line++;
    }

    uint16_t k = 0;
    while (k < wl && out < BR_TEXT_SIZE - 2) {
      if (line >= BR_LINE_CHARS) {
        brReflowBuf[out++] = '\n';
        line = 0;
      }
      uint16_t take = (uint16_t)(BR_LINE_CHARS - line);
      if (take > (uint16_t)(wl - k)) take = (uint16_t)(wl - k);
      if ((uint16_t)(out + take) > BR_TEXT_SIZE - 2)
        take = (uint16_t)(BR_TEXT_SIZE - 2 - out);
      if (take == 0) break;
      memcpy(brReflowBuf + out, brText + ws + k, take);
      out = (uint16_t)(out + take);
      line = (uint16_t)(line + take);
      k = (uint16_t)(k + take);
      if (k < wl) {
        brReflowBuf[out++] = '\n';
        line = 0;
      }
    }
  }

  while (out > 0 && brReflowBuf[out - 1] == '\n') out--;
  brReflowBuf[out] = '\0';
  copyText(brText, BR_TEXT_SIZE, brReflowBuf);
  brTextLen = out;
}

static bool brTagNameIs(const char* tag, uint16_t len, const char* name) {
  if (len != (uint16_t)strlen(name)) return false;
  for (uint16_t i = 0; i < len; i++) {
    if ((char)tolower((unsigned char)tag[i]) != name[i]) return false;
  }
  return true;
}

static char brEntityChar(const char* e, uint8_t n) {
  if (n == 3 && !strncmp(e, "amp", 3)) return '&';
  if (n == 2 && !strncmp(e, "lt", 2)) return '<';
  if (n == 2 && !strncmp(e, "gt", 2)) return '>';
  if (n == 4 && !strncmp(e, "quot", 4)) return '"';
  if (n == 4 && !strncmp(e, "apos", 4)) return '\'';
  if (n == 4 && !strncmp(e, "nbsp", 4)) return ' ';
  if (n == 5 && !strncmp(e, "mdash", 5)) return '-';
  if (n == 5 && !strncmp(e, "ndash", 5)) return '-';
  if (n > 1 && e[0] == '#') {
    uint16_t v = 0;
    uint8_t i = 1;
    if (i < n && (e[i] == 'x' || e[i] == 'X')) {
      i++;
      for (; i < n; i++) {
        char c = e[i];
        if (c >= '0' && c <= '9') v = (uint16_t)(v * 16 + (c - '0'));
        else if (c >= 'a' && c <= 'f') v = (uint16_t)(v * 16 + (c - 'a' + 10));
        else if (c >= 'A' && c <= 'F') v = (uint16_t)(v * 16 + (c - 'A' + 10));
        else break;
      }
    } else {
      for (; i < n; i++) {
        char c = e[i];
        if (c >= '0' && c <= '9') v = (uint16_t)(v * 10 + (c - '0'));
        else break;
      }
    }
    if (v >= 32 && v < 127) return (char)v;
  }
  return 0;
}

static void brConcat(char* out, size_t n, const char* a, const char* b) {
  copyText(out, n, a);
  size_t used = strlen(out);
  if (used < n - 1) strncat(out, b, n - 1 - used);
}

// Builds an absolute URL from a possibly relative href.
static void brResolve(const char* href, char* out, size_t n) {
  out[0] = '\0';
  if (!href || !href[0] || href[0] == '#') return;
  if (!strncmp(href, "http://", 7) || !strncmp(href, "https://", 8)) {
    copyText(out, n, href);
    return;
  }
  if (!strncmp(href, "//", 2)) {
    brConcat(out, n, "https:", href);
    return;
  }

  char base[192];
  copyText(base, sizeof(base), brUrl);
  char* sep = strstr(base, "://");
  if (!sep) {
    copyText(out, n, href);
    return;
  }
  char* host = sep + 3;
  char* slash = strchr(host, '/');
  if (slash) *slash = '\0';

  if (href[0] == '/') {
    brConcat(out, n, base, href);
  } else if (href[0] == '?') {
    brConcat(out, n, brUrl, href);
  } else {
    char tmp[192];
    brConcat(tmp, sizeof(tmp), base, "/");
    brConcat(out, n, tmp, href);
  }
}

static void brHandleAnchor(uint16_t ts, uint16_t te) {
  for (uint16_t i = ts; i + 4 < te; i++) {
    if (tolower((unsigned char)brBuf[i]) != 'h') continue;
    if (tolower((unsigned char)brBuf[i + 1]) != 'r') continue;
    if (tolower((unsigned char)brBuf[i + 2]) != 'e') continue;
    if (tolower((unsigned char)brBuf[i + 3]) != 'f') continue;

    uint16_t j = (uint16_t)(i + 4);
    while (j < te && brBuf[j] != '=') j++;
    if (j >= te) return;
    j++;
    while (j < te && (brBuf[j] == ' ' || brBuf[j] == '\t')) j++;

    char quote = 0;
    if (j < te && (brBuf[j] == '"' || brBuf[j] == '\'')) quote = (char)brBuf[j++];
    uint16_t vs = j;
    while (j < te && (quote ? (char)brBuf[j] != quote
                            : (brBuf[j] != ' ' && brBuf[j] != '\t'))) j++;
    uint16_t vl = (uint16_t)(j - vs);
    if (vl == 0 || vl >= 120 || brLinkCount >= BR_LINK_MAX) return;

    char href[120];
    memcpy(href, brBuf + vs, vl);
    href[vl] = '\0';

    char absUrl[192];
    brResolve(href, absUrl, sizeof(absUrl));
    if (!absUrl[0]) return;

    copyText(brLinks[brLinkCount], sizeof(brLinks[0]), absUrl);
    brLinkCount++;
    char marker[8];
    snprintf(marker, sizeof(marker), "[%u]", (unsigned)brLinkCount);
    for (char* m = marker; *m; m++) brAppend(*m);
    return;
  }
}

// ---------------------------------------------------------------------------
// HTML -> text
// ---------------------------------------------------------------------------
static uint16_t brPos = 0;

static void brSkipToClose(const char* name) {
  uint8_t n = (uint8_t)strlen(name);
  while (brPos + n + 2 < brLen) {
    if (brBuf[brPos] == '<' && brBuf[brPos + 1] == '/') {
      bool match = true;
      for (uint8_t k = 0; k < n; k++) {
        if (tolower((unsigned char)brBuf[brPos + 2 + k]) != name[k]) {
          match = false;
          break;
        }
      }
      if (match) {
        while (brPos < brLen && brBuf[brPos] != '>') brPos++;
        if (brPos < brLen) brPos++;
        return;
      }
    }
    brPos++;
  }
}

static bool brBlockTag(const char* nm, uint16_t nlen) {
  return brTagNameIs(nm, nlen, "p") ||
         brTagNameIs(nm, nlen, "div") ||
         brTagNameIs(nm, nlen, "li") ||
         brTagNameIs(nm, nlen, "tr") ||
         brTagNameIs(nm, nlen, "ul") ||
         brTagNameIs(nm, nlen, "ol") ||
         brTagNameIs(nm, nlen, "td") ||
         brTagNameIs(nm, nlen, "th") ||
         brTagNameIs(nm, nlen, "dt") ||
         brTagNameIs(nm, nlen, "dd") ||
         brTagNameIs(nm, nlen, "table") ||
         brTagNameIs(nm, nlen, "section") ||
         brTagNameIs(nm, nlen, "article") ||
         brTagNameIs(nm, nlen, "header") ||
         brTagNameIs(nm, nlen, "footer") ||
         brTagNameIs(nm, nlen, "h1") ||
         brTagNameIs(nm, nlen, "h2") ||
         brTagNameIs(nm, nlen, "h3");
}

static void browserExtract() {
  brTextLen = 0;
  brText[0] = '\0';
  brLineLen = 0;
  brLinkCount = 0;
  brPos = 0;

  while (brPos < brLen) {
    char c = (char)brBuf[brPos];

    if (c == '<') {
      if (brPos + 3 < brLen && brBuf[brPos + 1] == '!' &&
          brBuf[brPos + 2] == '-' && brBuf[brPos + 3] == '-') {
        brPos = (uint16_t)(brPos + 4);
        while (brPos + 2 < brLen &&
               !(brBuf[brPos] == '-' && brBuf[brPos + 1] == '-' &&
                 brBuf[brPos + 2] == '>')) brPos++;
        brPos = (brPos + 2 < brLen) ? (uint16_t)(brPos + 3) : brLen;
        continue;
      }

      uint16_t start = (uint16_t)(brPos + 1);
      brPos = start;
      while (brPos < brLen && brBuf[brPos] != '>') brPos++;
      uint16_t end = brPos;
      if (brPos < brLen) brPos++;

      uint16_t p = start;
      bool closing = false;
      if (p < end && brBuf[p] == '/') {
        closing = true;
        p++;
      }
      uint16_t ns = p;
      while (p < end && brBuf[p] != ' ' && brBuf[p] != '\t' &&
             brBuf[p] != '\r' && brBuf[p] != '\n' && brBuf[p] != '/') p++;
      uint16_t nlen = (uint16_t)(p - ns);
      const char* nm = (const char*)brBuf + ns;

      if (!closing) {
        if (brTagNameIs(nm, nlen, "script")) { brSkipToClose("script"); continue; }
        if (brTagNameIs(nm, nlen, "style"))  { brSkipToClose("style");  continue; }
        if (brTagNameIs(nm, nlen, "head"))   { brSkipToClose("head");   continue; }
        if (brTagNameIs(nm, nlen, "br"))     { brNewline(); brLineLen = 0; continue; }
        if (brTagNameIs(nm, nlen, "a"))      { brHandleAnchor(ns, end); continue; }
        if (brBlockTag(nm, nlen))            { brNewline(); brLineLen = 0; continue; }
      } else if (brBlockTag(nm, nlen)) {
        brNewline();
        brLineLen = 0;
      }
      continue;
    }

    if (c == '&') {
      uint16_t q = (uint16_t)(brPos + 1);
      uint16_t qe = q;
      while (qe < brLen && (uint16_t)(qe - q) < 8 &&
             brBuf[qe] != ';' && brBuf[qe] != '&' && brBuf[qe] != '<') qe++;
      if (qe < brLen && brBuf[qe] == ';') {
        char ch = brEntityChar((const char*)brBuf + q, (uint8_t)(qe - q));
        if (ch) {
          brAppend(ch);
          brPos = (uint16_t)(qe + 1);
          continue;
        }
      }
      brAppend('&');
      brPos++;
      continue;
    }

    uint8_t uc = (uint8_t)c;
    if (uc >= 0x80) {
      uint8_t need = 1;
      if ((uc & 0xE0) == 0xC0) need = 2;
      else if ((uc & 0xF0) == 0xE0) need = 3;
      else if ((uc & 0xF8) == 0xF0) need = 4;

      if (brPos + need <= brLen) {
        if (brSiteLang == BR_SITE_LANG_RU) {
          String raw;
          for (uint8_t k = 0; k < need; k++)
            raw += (char)brBuf[brPos + k];
          String translit = translitUtf8ToAscii(raw);
          for (size_t k = 0; k < translit.length(); k++)
            brAppend(translit[k]);
        } else {
          brAppend('?');
        }
        brPos = (uint16_t)(brPos + need);
        continue;
      }
      brAppend('?');
      brPos++;
      continue;
    }

    brPos++;
    if (c == '\r') continue;
    if (c == '\n' || c == '\t') c = ' ';
    if ((uint8_t)c < 32) continue;
    brAppend(c);
  }

  brNewline();
  while (brTextLen > 0 &&
         (brText[brTextLen - 1] == '\n' || brText[brTextLen - 1] == ' '))
    brText[--brTextLen] = '\0';

  brReflow();
}

// ---------------------------------------------------------------------------
// HTTP
// ---------------------------------------------------------------------------
// Browser network loads never auto-connect. If the station is not associated,
// skip the request entirely and show the dedicated prompt.
static bool browserWifiReady() {
  if (WiFi.status() == WL_CONNECTED) return true;
  setMode(MODE_BROWSER_NO_WIFI);
  return false;
}

// Large centered status plus a small URL/section line, painted immediately
// before any blocking HTTP call.
static void browserShowLoading(const char* label) {
  beginFrame();
  drawHeader("BROWSER");
  printCentered("Loading...", 23, 2);

  char small[24];
  const char* p = label ? label : "";
  if (!strncmp(p, "https://", 8)) p += 8;
  else if (!strncmp(p, "http://", 7)) p += 7;
  snprintf(small, sizeof(small), "%.21s", p);
  display.setCursor(0, 56);
  display.print(small);
  display.setCursor(0, 47);
  display.print("* cancel  D settings");
  display.display();
}

// In selftest builds serial bytes can drive the Loading cancel keys too, so
// the cancel path is testable over USB serial without physical keys.
static char browserPollKey() {
#ifdef WT_RAW_SELFTEST
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '*' || c == 'D') return c;
  }
#endif
  return keypad.getKey();
}

static void brAbortActiveSocket() {
  int fd = brHttpSecure.fd();
  if (fd >= 0) lwip_shutdown(fd, SHUT_RDWR);
  fd = brHttpPlain.fd();
  if (fd >= 0) lwip_shutdown(fd, SHUT_RDWR);
}

// One request in a worker task. The main context paints Loading..., polls the
// keypad and can shut the socket down immediately on '*' or 'D'.
static void brHttpTask(void* arg) {
  (void)arg;
  BrHttpRequest& j = brHttpReq;
  int code = -1;
  uint16_t outLen = 0;

  brHttpClient.setTimeout(j.timeoutMs);
  brHttpClient.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  brHttpClient.setUserAgent(
      j.frog ? "Mozilla/4.0 (compatible; MSIE 6.0; Windows NT 5.1)"
             : "Mozilla/5.0");
  brHttpClient.addHeader("Accept-Language", j.acceptLang);
  brHttpClient.addHeader("Accept",
                         "text/html,application/json;q=0.9,*/*;q=0.8");

  if (j.https) {
    brHttpSecure.setInsecure();
    if (brHttpClient.begin(brHttpSecure, j.url)) {
      code = brHttpClient.GET();
      if (code == 200 && !brAbort) {
        String page = brHttpClient.getString();
        if (!brAbort) {
          size_t n = page.length();
          if (n > (size_t)(BR_BUF_SIZE - 1)) n = BR_BUF_SIZE - 1;
          memcpy(brBuf, page.c_str(), n);
          brBuf[n] = 0;
          outLen = (uint16_t)n;
        }
      }
      brHttpClient.end();
    }
  } else {
    if (brHttpClient.begin(brHttpPlain, j.url)) {
      code = brHttpClient.GET();
      if (code == 200 && !brAbort) {
        String page = brHttpClient.getString();
        if (!brAbort) {
          size_t n = page.length();
          if (n > (size_t)(BR_BUF_SIZE - 1)) n = BR_BUF_SIZE - 1;
          memcpy(brBuf, page.c_str(), n);
          brBuf[n] = 0;
          outLen = (uint16_t)n;
        }
      }
      brHttpClient.end();
    }
  }

  j.code = code;
  j.len = outLen;
  brHttpSecure.stop();
  brHttpPlain.stop();
  brHttpRunning = false;
  vTaskDelete(NULL);
}

static bool browserRunHttpRequest() {
  brAbort = false;
  brHttpRunning = true;
  BaseType_t created = xTaskCreatePinnedToCore(
      brHttpTask, "brhttp", 10240, nullptr, 1, nullptr, 0);
  if (created != pdPASS) {
    brHttpRunning = false;
    Serial.println("BROWSER: HTTP worker create failed");
    return false;
  }

  while (brHttpRunning) {
    char key = browserPollKey();
    if (key == '*' || key == 'D') {
      if (!brAbort) {
        brAbortRoute = (key == 'D') ? 2 : 1;
        brAbort = true;
        Serial.printf("BROWSER: cancel key=%c route=%u\n", key,
                      (unsigned)brAbortRoute);
      }
      brAbortActiveSocket();
    } else if (brAbort) {
      brAbortActiveSocket();
    }
    delay(5);
  }
  return !brAbort;
}

static bool browserFetchOnce(const char* url, const char* label = nullptr) {
  brLen = 0;
  if (brAbortRoute) return false;

  browserShowLoading(label ? label : url);
  brLoadSiteLang();

  bool https = (strncmp(url, "https://", 8) == 0);
  copyText(brHttpReq.url, sizeof(brHttpReq.url), url);
  copyText(brHttpReq.acceptLang, sizeof(brHttpReq.acceptLang),
           brAcceptLanguage());
  brHttpReq.https = https;
  brHttpReq.frog = (strstr(url, "frogfind.com") != nullptr);
  brHttpReq.ipLookup = (strstr(url, "ipwho.is") || strstr(url, "ip-api.com"));
  brHttpReq.timeoutMs = brHttpReq.ipLookup ? 8000 : 20000;
  brHttpReq.code = -1;
  brHttpReq.len = 0;

  bool completed = browserRunHttpRequest();
  int code = brHttpReq.code;
  brLen = brHttpReq.len;
  brHttpCode = code;
  if (!completed || brAbortRoute) {
    Serial.printf("BROWSER: aborted %s route=%u\n", url,
                  (unsigned)brAbortRoute);
    return false;
  }

  bool ok = (code == 200 && brLen > 0);
  Serial.printf("BROWSER: %s -> %d (%u bytes) ip=%s gw=%s\n", url, code,
                (unsigned)brLen, WiFi.localIP().toString().c_str(),
                WiFi.gatewayIP().toString().c_str());
  if (!ok) Serial.printf("BROWSER: HTTP fail code=%d (%s)\n", code,
                         brHttpClient.errorToString(code).c_str());
  return ok;
}

static bool browserFetch(const char* url, const char* label = nullptr) {
  if (brAbortRoute) return false;
  bool ok = browserFetchOnce(url, label);
  if (!ok && !brAbortRoute && !strncmp(url, "https://", 8) &&
      (strstr(url, "frogfind.com") || strstr(url, "api.open-meteo.com"))) {
    String httpUrl = String("http://") + String(url + 8);
    Serial.printf("BROWSER: retry http %s\n", httpUrl.c_str());
    ok = browserFetchOnce(httpUrl.c_str(), label);
  }
  return ok;
}

static void browserFinishCancel() {
  uint8_t route = brAbortRoute;
  brAbortRoute = 0;
  brAbort = false;
  brStatus[0] = '\0';
  Serial.printf("BROWSER: cancel complete route=%u\n", (unsigned)route);
  setMode(MODE_BROWSER_MENU);
  if (route == 2) enterSettingsMenu();
}

// Returns true when the current load was cancelled; the caller must stop
// immediately. Keeps every fetch/weather/geocode failure path from painting
// a bogus error screen after '*' or 'D'.
static bool browserCancelled() {
  if (!brAbortRoute) return false;
  browserFinishCancel();
  return true;
}


// Shows the real HTTP status on screen; the menu header keeps a short code
// so the failure stays visible after the message closes.
static void browserFailMessage(const char* head, const char* title,
                               const char* action) {
  char msg[28];
  if (brHttpCode == 200) {
    bool city = action && action[0] == 'C';
    copyText(msg, sizeof(msg), city ? "JSON  C=city" : "No data");
    copyText(brStatus, sizeof(brStatus), city ? "BAD JSON" : "NO DATA");
  } else if (brHttpCode > 0) {
    snprintf(msg, sizeof(msg), "HTTP %d %s", brHttpCode,
             action ? action : "");
    snprintf(brStatus, sizeof(brStatus), "HTTP %d", brHttpCode);
  } else {
    copyText(msg, sizeof(msg), "No network");
    copyText(brStatus, sizeof(brStatus), "NET FAIL");
  }
  showMessage(head, title, msg, MODE_BROWSER_MENU, 2800);
}

// ---------------------------------------------------------------------------
// Page loading
// ---------------------------------------------------------------------------
static void browserNormalize(const char* url, char* out, size_t n) {
  if (!strncmp(url, "http://", 7) || !strncmp(url, "https://", 8))
    snprintf(out, n, "%s", url);
  else
    snprintf(out, n, "http://%s", url);
}

void browserLoadUrl(const char* url) {
  if (!url || !url[0]) {
    setMode(MODE_BROWSER_MENU);
    return;
  }

  char norm[192];
  browserNormalize(url, norm, sizeof(norm));

  if (!browserWifiReady()) return;

  if (!brBuf) brBuf = (uint8_t*)ps_malloc(BR_BUF_SIZE);
  if (!brBuf) {
    copyText(brStatus, sizeof(brStatus), "NO PSRAM");
    setMode(MODE_BROWSER_MENU);
    return;
  }
  Serial.printf("BROWSER: buf=%p psram_free=%u\n", brBuf,
                (unsigned)ESP.getFreePsram());

  brLen = 0;
  brPageWeather = false;
  if (!browserFetch(norm)) {
    if (browserCancelled()) return;
    browserFailMessage("BROWSER", "Load fail", "URL");
    return;
  }

  copyText(brUrl, sizeof(brUrl), norm);
  brScroll = 0;
  browserExtract();
  if (brTextLen == 0) {
    copyText(brText, BR_TEXT_SIZE, "Empty page");
    brTextLen = (uint16_t)strlen(brText);
  }
  copyText(brStatus, sizeof(brStatus), "OK");
  setMode(MODE_BROWSER_PAGE);
}

void browserSubmitUrl(const char* url) {
  char tmp[192];
  copyText(tmp, sizeof(tmp), url ? url : "");

  char* s = tmp;
  while (*s == ' ') s++;
  size_t l = strlen(s);
  while (l > 0 && s[l - 1] == ' ') s[--l] = '\0';
  if (!*s) {
    setMode(MODE_BROWSER_MENU);
    return;
  }

  String check(s);
  if (check.equalsIgnoreCase("sonic")) {
    startSonic(MODE_BROWSER_MENU, true);
    return;
  }

  browserLoadUrl(s);
}

void browserSearch(const char* query) {
  String q = translitUtf8ToAscii(String(query ? query : ""));
  q.trim();
  if (q.length() == 0) {
    setMode(MODE_BROWSER_MENU);
    return;
  }

  String enc = urlEncode(q);

  char url[192];
  copyText(url, sizeof(url), "https://frogfind.com/?q=");
  size_t used = strlen(url);
  if (used < sizeof(url) - 1)
    strncat(url, enc.c_str(), sizeof(url) - 1 - used);
  used = strlen(url);
  const char* lang = (brSiteLang == BR_SITE_LANG_RU) ? "&lang=ru" : "&lang=en";
  if (used < sizeof(url) - 1)
    strncat(url, lang, sizeof(url) - 1 - used);
  browserLoadUrl(url);
}

// ---------------------------------------------------------------------------
// Weather (Open-Meteo, no API key) and JSON helpers
// ---------------------------------------------------------------------------
static bool brJsonNumberAt(const char* base, const char* key, float* out) {
  if (!base || !out) return false;
  char pat[40];
  snprintf(pat, sizeof(pat), "\"%s\":", key);
  const char* p = strstr(base, pat);
  if (!p) return false;
  p += strlen(pat);
  while (*p == ' ' || *p == '\r' || *p == '\n' || *p == '\t') p++;
  char* end = nullptr;
  double v = strtod(p, &end);
  if (end == p) return false;
  *out = (float)v;
  return true;
}

static bool brJsonStringAt(const char* base, const char* key, char* out,
                           size_t outSize) {
  if (!base || !out || outSize == 0) return false;
  char pat[40];
  snprintf(pat, sizeof(pat), "\"%s\":", key);
  const char* p = strstr(base, pat);
  if (!p) return false;
  p += strlen(pat);
  while (*p == ' ' || *p == '\r' || *p == '\n' || *p == '\t') p++;
  if (*p != '"') return false;
  p++;
  size_t i = 0;
  while (*p && *p != '"' && i < outSize - 1) out[i++] = *p++;
  out[i] = '\0';
  return i > 0;
}

static bool brJsonNumber(const char* key, float* out) {
  if (!brBuf || !out) return false;
  // Open-Meteo echoes every key inside "current_units" before the real
  // numeric "current" object, so start the search past "current":.
  const char* cur = strstr((const char*)brBuf, "\"current\":");
  return brJsonNumberAt(cur ? cur : (const char*)brBuf, key, out);
}

static const char* brWeatherLabel(int code) {
  if (code == 0) return "Clear";
  if (code == 1 || code == 2 || code == 3) return "Cloudy";
  if (code == 45 || code == 48) return "Fog";
  if (code >= 51 && code <= 67) return "Rain";
  if (code >= 71 && code <= 77) return "Snow";
  if (code >= 80 && code <= 82) return "Rain";
  if (code >= 85 && code <= 86) return "Snow";
  if (code >= 95 && code <= 99) return "Storm";
  return "Unknown";
}

static const char* brWindLabel(float deg) {
  static const char* const DIRS[8] = {
    "N", "NE", "E", "SE", "S", "SW", "W", "NW"
  };
  int idx = (int)((deg + 22.5f) / 45.0f) & 7;
  return DIRS[idx];
}

static void brAddLine(const char* text) {
  size_t n = strlen(text);
  if (brTextLen + n + 1 >= BR_TEXT_SIZE) return;
  memcpy(brText + brTextLen, text, n);
  brTextLen = (uint16_t)(brTextLen + n);
  brText[brTextLen++] = '\n';
  brText[brTextLen] = '\0';
}

static bool weatherParse() {
  float tempF, feelsF, humF, codeF, windF, dirF, pressF;
  if (!brJsonNumber("temperature_2m", &tempF) ||
      !brJsonNumber("relative_humidity_2m", &humF) ||
      !brJsonNumber("apparent_temperature", &feelsF) ||
      !brJsonNumber("weather_code", &codeF) ||
      !brJsonNumber("wind_speed_10m", &windF) ||
      !brJsonNumber("wind_direction_10m", &dirF) ||
      !brJsonNumber("surface_pressure", &pressF)) {
    return false;
  }

  char line[48];
  brTextLen = 0;
  brText[0] = '\0';

  brAddLine(brWeatherCity[0] ? brWeatherCity : "Weather");
  snprintf(line, sizeof(line), "Temp: %+.1f C", (double)tempF);
  brAddLine(line);
  snprintf(line, sizeof(line), "Feels: %+.1f C", (double)feelsF);
  brAddLine(line);
  brAddLine(brWeatherLabel((int)(codeF + 0.5f)));
  snprintf(line, sizeof(line), "Humidity: %d%%", (int)(humF + 0.5f));
  brAddLine(line);
  snprintf(line, sizeof(line), "Wind: %.1f m/s (%s)", (double)windF,
           brWindLabel(dirF));
  brAddLine(line);
  snprintf(line, sizeof(line), "Pressure: %d hPa", (int)(pressF + 0.5f));
  brAddLine(line);

  if (brTextLen > 0 && brText[brTextLen - 1] == '\n')
    brText[--brTextLen] = '\0';
  return true;
}

static bool brJsonBoolTrue(const char* base, const char* key) {
  if (!base) return false;
  char pat[40];
  snprintf(pat, sizeof(pat), "\"%s\":", key);
  const char* p = strstr(base, pat);
  if (!p) return false;
  p += strlen(pat);
  while (*p == ' ') p++;
  return strncmp(p, "true", 4) == 0;
}

static bool brParseDetectedCity(const char* root, bool ipwho) {
  if (!root) return false;

  float lat, lon;
  if (ipwho) {
    if (!brJsonBoolTrue(root, "success")) return false;
    if (!brJsonNumberAt(root, "latitude", &lat) ||
        !brJsonNumberAt(root, "longitude", &lon)) return false;
  } else {
    char status[12];
    if (!brJsonStringAt(root, "status", status, sizeof(status)) ||
        strcmp(status, "success") != 0) return false;
    if (!brJsonNumberAt(root, "lat", &lat) ||
        !brJsonNumberAt(root, "lon", &lon)) return false;
  }

  char city[64];
  if (!brJsonStringAt(root, "city", city, sizeof(city))) return false;

  String clean = translitUtf8ToAscii(String(city));
  clean.trim();
  if (clean.length() == 0) return false;

  copyText(brWeatherCity, sizeof(brWeatherCity), clean.c_str());
  brWeatherLat = lat;
  brWeatherLon = lon;
  Serial.printf("BROWSER: auto city=%s lat=%.4f lon=%.4f via %s\n",
                brWeatherCity, (double)brWeatherLat, (double)brWeatherLon,
                ipwho ? "ipwho.is" : "ip-api.com");
  return true;
}

static bool browserDetectCity() {
  if (browserFetch(BR_IPWHO_URL, "City") &&
      brParseDetectedCity((const char*)brBuf, true)) {
    return true;
  }
  int firstCode = brHttpCode;
  Serial.printf("BROWSER: ipwho.is fail http=%d\n", firstCode);

  if (browserFetch(BR_IP_URL, "City") &&
      brParseDetectedCity((const char*)brBuf, false)) {
    return true;
  }
  if (brHttpCode <= 0) brHttpCode = firstCode;
  Serial.printf("BROWSER: city detect fail http=%d\n", brHttpCode);
  return false;
}

static bool browserGeocodeCity(const char* city) {
  String q = translitUtf8ToAscii(String(city ? city : ""));
  q.trim();
  if (q.length() == 0) return false;

  String enc = urlEncode(q);
  char url[320];
  snprintf(url, sizeof(url), "%s%s&count=1&format=json",
           BR_GEO_URL, enc.c_str());
  if (!browserFetch(url, "City")) return false;

  const char* res = strstr((const char*)brBuf, "\"results\"");
  if (!res) return false;

  float lat, lon;
  if (!brJsonNumberAt(res, "latitude", &lat) ||
      !brJsonNumberAt(res, "longitude", &lon)) {
    return false;
  }

  char name[64];
  if (!brJsonStringAt(res, "name", name, sizeof(name))) {
    copyText(name, sizeof(name), q.c_str());
  }
  String clean = translitUtf8ToAscii(String(name));
  clean.trim();
  if (clean.length() == 0) clean = q;
  copyText(brWeatherCity, sizeof(brWeatherCity), clean.c_str());
  brWeatherLat = lat;
  brWeatherLon = lon;

  Preferences p;
  p.begin(BR_CFG_NAMESPACE, false);
  p.putString("weather_city", brWeatherCity);
  p.putFloat("weather_lat", brWeatherLat);
  p.putFloat("weather_lon", brWeatherLon);
  p.end();

  Serial.printf("BROWSER: city=%s lat=%.4f lon=%.4f saved\n",
                brWeatherCity, (double)brWeatherLat, (double)brWeatherLon);
  return true;
}

void browserCitySubmit(const char* city) {
  char tmp[64];
  copyText(tmp, sizeof(tmp), city ? city : "");
  char* s = tmp;
  while (*s == ' ') s++;
  size_t l = strlen(s);
  while (l > 0 && s[l - 1] == ' ') s[--l] = '\0';
  if (!*s) {
    setMode(MODE_BROWSER_MENU);
    return;
  }

  if (!browserWifiReady()) return;

  if (!brBuf) brBuf = (uint8_t*)ps_malloc(BR_BUF_SIZE);
  if (!brBuf) {
    copyText(brStatus, sizeof(brStatus), "NO PSRAM");
    setMode(MODE_BROWSER_MENU);
    return;
  }

  if (!browserGeocodeCity(s)) {
    if (browserCancelled()) return;
    browserFailMessage("WEATHER", "City fail", "C=city");
    return;
  }

  browserWeatherLoad();
}

static void browserWeatherLoad() {
  if (!browserWifiReady()) return;

  if (!brBuf) brBuf = (uint8_t*)ps_malloc(BR_BUF_SIZE);
  if (!brBuf) {
    copyText(brStatus, sizeof(brStatus), "NO PSRAM");
    setMode(MODE_BROWSER_MENU);
    return;
  }

  Preferences p;
  p.begin(BR_CFG_NAMESPACE, true);
  String savedCity = p.getString("weather_city", "");
  float savedLat = p.getFloat("weather_lat", 0.0f);
  float savedLon = p.getFloat("weather_lon", 0.0f);
  p.end();

  if (savedCity.length() > 0) {
    String clean = translitUtf8ToAscii(savedCity);
    clean.trim();
    copyText(brWeatherCity, sizeof(brWeatherCity), clean.c_str());
    bool valid = !(savedLat == 0.0f && savedLon == 0.0f) &&
                 savedLat >= -90.0f && savedLat <= 90.0f &&
                 savedLon >= -180.0f && savedLon <= 180.0f;
    if (valid) {
      brWeatherLat = savedLat;
      brWeatherLon = savedLon;
    } else if (!browserGeocodeCity(savedCity.c_str())) {
      if (browserCancelled()) return;
      browserFailMessage("WEATHER", "City fail", "C=city");
      return;
    }
  } else {
    if (!browserDetectCity()) {
      if (browserCancelled()) return;
      Serial.printf("BROWSER: city fail code=%d\n", brHttpCode);
      browserFailMessage("WEATHER", "City fail", "C=city");
      return;
    }
  }

  char url[320];
  snprintf(url, sizeof(url), "%s%.4f&longitude=%.4f%s",
           BR_WEATHER_URL_BASE, (double)brWeatherLat, (double)brWeatherLon,
           BR_WEATHER_URL_FIELDS);

  brLen = 0;
  if (!browserFetch(url, "Weather")) {
    if (browserCancelled()) return;
    browserFailMessage("WEATHER", "Weather fail", "");
    return;
  }
  if (!weatherParse()) {
    browserFailMessage("WEATHER", "Weather fail", "");
    return;
  }

  copyText(brUrl, sizeof(brUrl), url);
  brScroll = 0;
  brPageWeather = true;
  copyText(brStatus, sizeof(brStatus), "OK");
  setMode(MODE_BROWSER_PAGE);
  Serial.println("BROWSER: weather OK");
}

static void brResetWeatherCity() {
  Preferences p;
  p.begin(BR_CFG_NAMESPACE, false);
  p.remove("weather_city");
  p.remove("weather_lat");
  p.remove("weather_lon");
  p.end();

  brWeatherCity[0] = '\0';
  brWeatherLat = 0.0f;
  brWeatherLon = 0.0f;
  Serial.println("BROWSER: weather city reset to auto");
  browserWeatherLoad();
}

// ---------------------------------------------------------------------------
// Wi-Fi connect
// ---------------------------------------------------------------------------
static bool brSavedWifiExists() {
  Preferences p;
  p.begin(BR_CFG_NAMESPACE, true);
  String ssid = p.getString("wifi_ssid", "");
  p.end();
  return ssid.length() > 0;
}

static void brForgetSavedWifi() {
  Preferences p;
  p.begin(BR_CFG_NAMESPACE, false);
  p.remove("wifi_ssid");
  p.remove("wifi_pass");
  p.end();

  WiFi.disconnect(true);
  if (brWifiIndex > 0) brWifiIndex--;
  Serial.println("BROWSER: saved Wi-Fi cleared");
  showMessage("WIFI", "Saved Wi-Fi cleared!", "", MODE_BROWSER_WIFI, 2200);
}

static void browserWifiScan() {
  beginFrame();
  drawHeader("WIFI");
  printCentered("Loading...", 23, 2);
  display.setCursor(0, 46);
  display.print("* cancel  D settings");
  display.setCursor(0, 56);
  display.print("Wi-Fi networks");
  display.display();

  if (!wifiStart()) {
    copyText(brStatus, sizeof(brStatus), "NO WIFI");
    setMode(MODE_BROWSER_MENU);
    return;
  }

  int16_t n = WiFi.scanNetworks(true, true);
  bool scanStarted = (n == WIFI_SCAN_RUNNING);
  uint32_t t0 = millis();
  while (scanStarted && (n == WIFI_SCAN_RUNNING || n == WIFI_SCAN_FAILED)) {
    if ((uint32_t)(millis() - t0) > 12000u) {
      WiFi.scanDelete();
      n = WIFI_SCAN_FAILED;
      break;
    }
    char key = browserPollKey();
    if (key == '*' || key == 'D') {
      WiFi.scanDelete();
      brAbortRoute = (key == 'D') ? 2 : 1;
      brAbort = false;
      Serial.printf("BROWSER: scan cancel key=%c route=%u\n", key,
                    (unsigned)brAbortRoute);
      browserFinishCancel();
      return;
    }
    delay(20);
    n = WiFi.scanComplete();
  }
  if (n == WIFI_SCAN_RUNNING || n < 0) n = 0;

  brApCount = 0;
  for (int i = 0; i < n && brApCount < BR_AP_MAX; i++) {
    String ssid = WiFi.SSID(i);
    if (ssid.length() == 0) continue;

    String clean = translitUtf8ToAscii(ssid);
    char name[33];
    copyText(name, sizeof(name), clean.c_str());
    sanitizeText(name);

    bool dup = false;
    for (uint8_t k = 0; k < brApCount; k++) {
      if (strcmp(brApSsid[k], name) == 0) { dup = true; break; }
    }
    if (dup) continue;

    copyText(brApSsid[brApCount], sizeof(brApSsid[0]), name);
    brApRssi[brApCount] = (int8_t)WiFi.RSSI(i);
    brApEnc[brApCount] = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN) ? 1 : 0;
    brApCount++;
  }
  WiFi.scanDelete();
  Serial.printf("BROWSER: scan %u APs\n", (unsigned)brApCount);

  brWifiIndex = 0;
  brWifiTop = 0;
  setMode(MODE_BROWSER_WIFI);
}

void browserWifiPassword(const char* pass) {
  beginFrame();
  drawHeader("WIFI");
  display.setCursor(0, 20);
  display.print("Connecting...");
  display.setCursor(0, 32);
  display.print(brWifiSsid);
  display.display();

  if (!wifiStart()) {
    copyText(brStatus, sizeof(brStatus), "NO WIFI");
    setMode(MODE_BROWSER_MENU);
    return;
  }

  WiFi.begin(brWifiSsid, pass ? pass : "");
  uint32_t t0 = millis();
  bool ok = false;
  bool rejected = false;
  while ((uint32_t)(millis() - t0) < 10000u) {
    wl_status_t st = WiFi.status();
    if (st == WL_CONNECTED) { ok = true; break; }
    if (st == WL_CONNECT_FAILED) { rejected = true; break; }
    delay(100);
  }

  if (ok) {
    uint32_t ipT0 = millis();
    while (WiFi.localIP() == IPAddress(0, 0, 0, 0) &&
           (uint32_t)(millis() - ipT0) < 5000u) delay(100);
  }

  if (ok) {
    Preferences p;
    p.begin(BR_CFG_NAMESPACE, false);
    p.putString("wifi_ssid", brWifiSsid);
    p.putString("wifi_pass", pass ? pass : "");
    p.end();
    copyText(brStatus, sizeof(brStatus), "WIFI OK");
    Serial.printf("BROWSER: Wi-Fi connected to %s ip=%s gw=%s dns=%s rssi=%d\n",
                  brWifiSsid, WiFi.localIP().toString().c_str(),
                  WiFi.gatewayIP().toString().c_str(),
                  WiFi.dnsIP().toString().c_str(), (int)WiFi.RSSI());
    setMode(MODE_BROWSER_MENU);
  } else {
    WiFi.disconnect(true);
    // Drop the rejected credentials so they never look like a saved network.
    Preferences p;
    p.begin(BR_CFG_NAMESPACE, false);
    p.remove("wifi_ssid");
    p.remove("wifi_pass");
    p.end();
    copyText(brStatus, sizeof(brStatus), "WRONG PASS");
    brWifiFailSel = 0;
    Serial.printf("BROWSER: Wi-Fi failed for %s rejected=%d\n",
                  brWifiSsid, rejected ? 1 : 0);
    setMode(MODE_BROWSER_WIFI_FAIL);
  }
}

void drawBrowserNoWifiScreen() {
  beginFrame();
  drawHeader("BROWSER");

  display.setCursor(1, 18);
  display.print("Wi-Fi not connected!");
  display.setCursor(1, 30);
  display.print("Connect in Wi-Fi menu");

  display.setCursor(0, 57);
  display.print("* back");
}

void handleBrowserNoWifiKey(char key) {
  if (key == '*') setMode(MODE_BROWSER_MENU);
}

void drawBrowserWifiFailScreen() {
  beginFrame();
  drawHeader("WIFI FAILED");

  display.setCursor(0, 12);
  display.print("Wrong password / Failed");
  char ssid[22];
  snprintf(ssid, sizeof(ssid), "%.21s", brWifiSsid);
  display.setCursor(0, 22);
  display.print(ssid);

  drawRowTight(32, "1. Re-enter password", brWifiFailSel == 0);
  drawRowTight(40, "2. Select another Wi-Fi", brWifiFailSel == 1);
  display.setCursor(0, 57);
  display.print("A/B # select   * back");
}

static void browserWifiFailAction() {
  if (brWifiFailSel == 0) {
    if (brWifiEncrypted) kbdOpen("PASSWORD", "", KBD_WIFI_PASS, 63);
    else browserWifiPassword("");
  } else {
    browserWifiScan();
  }
}

void handleBrowserWifiFailKey(char key) {
  if (key == '*') {
    setMode(MODE_BROWSER_MENU);
    return;
  }
  if (key == '1') {
    brWifiFailSel = 0;
    browserWifiFailAction();
    return;
  }
  if (key == '2') {
    brWifiFailSel = 1;
    browserWifiFailAction();
    return;
  }
  if (key == 'A' || key == 'B') {
    brWifiFailSel = (uint8_t)(brWifiFailSel ^ 1);
    uiDirty = true;
    return;
  }
  if (key == '#') browserWifiFailAction();
}

// ---------------------------------------------------------------------------
// Browser settings
// ---------------------------------------------------------------------------
void drawBrowserSettingsScreen() {
  beginFrame();
  drawHeader("BROWSER SETTINGS");
  brLoadSiteLang();

  char line[24];
  snprintf(line, sizeof(line), "Site Lang: [%s]", brSiteLangLabel());
  drawRowTight(20, line, true);

  display.setCursor(0, 36);
  display.print(brSiteLang == BR_SITE_LANG_RU ? "RU: translit pages"
                                              : "EN: native pages");
  display.setCursor(0, 47);
  display.print("# / C toggle");
  display.setCursor(0, 57);
  display.print("* back");
}

void handleBrowserSettingsKey(char key) {
  if (key == '*') {
    setMode(MODE_BROWSER_MENU);
    return;
  }
  if (key == '#' || key == 'C' || key == '1' || key == '2') {
    brLoadSiteLang();
    brSiteLang = (brSiteLang == BR_SITE_LANG_RU) ? BR_SITE_LANG_EN
                                                 : BR_SITE_LANG_RU;
    brSaveSiteLang();
    uiDirty = true;
#ifdef WT_RAW_SELFTEST
    Serial.printf("BROWSER: site_lang=%s\n", brSiteLangLabel());
#endif
  }
}

// ---------------------------------------------------------------------------
// Browser menu
// ---------------------------------------------------------------------------
void enterBrowserMenu() {
  brMenuIndex = 0;
  brMenuTop = 0;
  brDigitNav.lastDigit = 0;
  brDigitNav.lastMs = 0;
  brStatus[0] = '\0';
  brPageWeather = false;
  setMode(MODE_BROWSER_MENU);
  Serial.println("Browser menu");
}

void browserService() {
  // Browser HTTP loads run in a worker task while the caller polls the
  // keypad; cancellation is handled inside that wait loop. Nothing periodic
  // is required here.
}

void browserShutdown() {
  if (brBuf) {
    free(brBuf);
    brBuf = nullptr;
  }
  brLen = 0;
  brTextLen = 0;
  brText[0] = '\0';
  brScroll = 0;
  brLinkCount = 0;
  brStatus[0] = '\0';
  brUrl[0] = '\0';
  brPageWeather = false;
  wirelessRadioOff();
}

static void browserMenuAction(uint8_t idx) {
  switch (idx) {
    case 0: kbdOpen("ENTER URL", "", KBD_URL, 95); break;
    case 1: kbdOpen("FROGFIND", "", KBD_SEARCH, 63); break;
    case 2: browserWeatherLoad(); break;
    case 3: browserLoadUrl("https://text.npr.org/"); break;
    case 4: browserWifiScan(); break;      // always scan, even if connected
    case 5:
      brLoadSiteLang();
      setMode(MODE_BROWSER_SETTINGS);
      break;
    default: break;
  }
}

void drawBrowserMenuScreen() {
  beginFrame();
  drawHeader("BROWSER");

  if (brStatus[0]) {
    char st[16];
    copyText(st, sizeof(st), brStatus);
    display.setTextColor(SSD1306_BLACK);
    int16_t x = (int16_t)(SCREEN_WIDTH - 2 - (int16_t)strlen(st) * 6);
    if (x < 50) x = 50;
    display.setCursor(x, 1);
    display.print(st);
    display.setTextColor(SSD1306_WHITE);
  }

  static const char* const ITEMS[BR_MENU_COUNT] = {
    "1.Enter URL", "2.FrogFind Search", "3.Weather",
    "4.NPR Text News", "5.Wi-Fi Connect", "6.Browser Settings"
  };
  listWindow(BR_MENU_COUNT, brMenuIndex, BR_ROWS, &brMenuTop);
  for (uint8_t r = 0; r < BR_ROWS; r++) {
    uint8_t idx = (uint8_t)(brMenuTop + r);
    if (idx >= BR_MENU_COUNT) break;
    drawRow(11 + (int16_t)r * 9, ITEMS[idx], idx == brMenuIndex);
  }

  display.setCursor(0, 57);
  display.print("* back   # open");
}

void handleBrowserMenuKey(char key) {
  if (digitNavEvent(key, BR_MENU_COUNT, &brMenuIndex, &brDigitNav, millis())) {
    browserMenuAction(brMenuIndex);
    return;
  }

  if (key == 'A') {
    brMenuIndex = (brMenuIndex == 0) ? (uint8_t)(BR_MENU_COUNT - 1)
                                     : (uint8_t)(brMenuIndex - 1);
    brDigitNav.lastDigit = 0;
    uiDirty = true;
  } else if (key == 'B') {
    brMenuIndex = (uint8_t)((brMenuIndex + 1) % BR_MENU_COUNT);
    brDigitNav.lastDigit = 0;
    uiDirty = true;
  } else if (key == 'C') {
    kbdOpen("CITY", "", KBD_CITY, 31);
  } else if (key == '#') {
    browserMenuAction(brMenuIndex);
  } else if (key == '*') {
    browserShutdown();
    goHome();
  }
}

// ---------------------------------------------------------------------------
// Page view
// ---------------------------------------------------------------------------
static uint16_t brTotalLines() {
  uint16_t lines = 1;
  for (uint16_t i = 0; i < brTextLen; i++) {
    if (brText[i] == '\n') lines++;
  }
  return lines;
}

static void brLineAt(uint16_t n, char* out, size_t outSize) {
  uint16_t line = 0;
  uint16_t start = 0;
  out[0] = '\0';
  for (uint16_t i = 0; i <= brTextLen; i++) {
    if (i == brTextLen || brText[i] == '\n') {
      if (line == n) {
        uint16_t len = (uint16_t)(i - start);
        if (len >= outSize) len = (uint16_t)(outSize - 1);
        memcpy(out, brText + start, len);
        out[len] = '\0';
        return;
      }
      line++;
      start = (uint16_t)(i + 1);
      if (line > n) return;
    }
  }
}

void drawBrowserPageScreen() {
  beginFrame();
  drawHeader("BROWSER");

  uint16_t total = brTotalLines();
  char pos[12];
  snprintf(pos, sizeof(pos), "%u/%u", (unsigned)(brScroll + 1),
           (unsigned)total);
  display.setTextColor(SSD1306_BLACK);
  display.setCursor((int16_t)(SCREEN_WIDTH - 2 - (int16_t)strlen(pos) * 6), 1);
  display.print(pos);
  display.setTextColor(SSD1306_WHITE);

  char line[BR_LINE_CHARS + 1];
  for (uint8_t r = 0; r < BR_ROWS; r++) {
    brLineAt((uint16_t)(brScroll + r), line, sizeof(line));
    display.setCursor(0, 12 + (int16_t)r * 8);
    display.print(line);
  }

  display.setCursor(0, 56);
  display.print(brPageWeather ? "C=city #=auto *back"
                              : "A/B 1-9 C=URL *=back");
}

void handleBrowserPageKey(char key) {
  uint16_t total = brTotalLines();

  if (key == 'A') {
    if (brScroll > 0) brScroll--;
    uiDirty = true;
    return;
  }
  if (key == 'B') {
    if ((uint16_t)(brScroll + BR_ROWS) < total) brScroll++;
    uiDirty = true;
    return;
  }
  if (key == '*') {
    setMode(MODE_BROWSER_MENU);
    return;
  }
  if (brPageWeather) {
    if (key == 'C') {
      kbdOpen("CITY", brWeatherCity, KBD_CITY, 31);
      return;
    }
    if (key == '#') {
      brResetWeatherCity();
      return;
    }
  }
  if (key == 'C') {
    kbdOpen("ENTER URL", "", KBD_URL, 95);
    return;
  }
  if (!brPageWeather && key >= '1' && key <= '9') {
    uint8_t idx = (uint8_t)(key - '1');
    if (idx < brLinkCount) browserLoadUrl(brLinks[idx]);
  }
}

// ---------------------------------------------------------------------------
// Wi-Fi network list
// ---------------------------------------------------------------------------
void drawBrowserWifiScreen() {
  beginFrame();
  drawHeader("WIFI");

  bool hasSaved = brSavedWifiExists();
  uint8_t total = (uint8_t)(brApCount + (hasSaved ? 1 : 0));
  if (total == 0) {
    display.setCursor(0, 24);
    display.print("No networks");
    display.setCursor(0, 57);
    display.print("* back");
    return;
  }

  if (brWifiIndex >= total) brWifiIndex = (uint8_t)(total - 1);
  listWindow(total, brWifiIndex, BR_ROWS, &brWifiTop);
  for (uint8_t r = 0; r < BR_ROWS; r++) {
    uint8_t idx = (uint8_t)(brWifiTop + r);
    if (idx >= total) break;
    char line[40];
    if (hasSaved && idx == total - 1) {
      copyText(line, sizeof(line), "Forget Saved Wi-Fi");
    } else {
      snprintf(line, sizeof(line), "%s%s", brApEnc[idx] ? "*" : " ",
               brApSsid[idx]);
    }
    drawRow(11 + (int16_t)r * 9, line, idx == brWifiIndex);
  }

  display.setCursor(0, 57);
  display.print("* back   # select");
}

void handleBrowserWifiKey(char key) {
  if (key == '*') {
    setMode(MODE_BROWSER_MENU);
    return;
  }

  bool hasSaved = brSavedWifiExists();
  uint8_t total = (uint8_t)(brApCount + (hasSaved ? 1 : 0));
  if (total == 0) return;
  if (brWifiIndex >= total) brWifiIndex = (uint8_t)(total - 1);

  if (key == 'A') {
    brWifiIndex = (brWifiIndex == 0) ? (uint8_t)(total - 1)
                                     : (uint8_t)(brWifiIndex - 1);
    uiDirty = true;
    return;
  }
  if (key == 'B') {
    brWifiIndex = (uint8_t)((brWifiIndex + 1) % total);
    uiDirty = true;
    return;
  }
  if (key == '#') {
    if (hasSaved && brWifiIndex == total - 1) {
      brForgetSavedWifi();
      return;
    }
    if (brWifiIndex >= brApCount) return;
    copyText(brWifiSsid, sizeof(brWifiSsid), brApSsid[brWifiIndex]);
    brWifiEncrypted = brApEnc[brWifiIndex] != 0;
    if (!brWifiEncrypted) {
      browserWifiPassword("");
    } else {
      kbdOpen("PASSWORD", "", KBD_WIFI_PASS, 63);
    }
  }
}

#ifdef WT_RAW_SELFTEST
void stBrowserTest() {
  Serial.println("--- BROWSER PSRAM / HTML ---");
  brBuf = (uint8_t*)ps_malloc(BR_BUF_SIZE);
  Serial.printf("psram: buf=%p size=%lu free=%u\n", brBuf,
                (unsigned long)BR_BUF_SIZE, (unsigned)ESP.getFreePsram());
  if (!brBuf) return;

  const char* html =
      "<html><head><title>X</title><style>b{}</style></head>"
      "<body><script>var a=1;</script><h1>Hello &amp; world</h1>"
      "<p>Text <a href=\"/page1\">One</a> and "
      "<a href=\"https://example.com/two\">Two</a>.</p>"
      "<ul><li>Item</li></ul></body></html>";
  copyText(brUrl, sizeof(brUrl), "http://example.com/");
  size_t n = strlen(html);
  memcpy(brBuf, html, n);
  brBuf[n] = 0;
  brLen = (uint16_t)n;
  browserExtract();

  Serial.printf("text=%u links=%u link1=%s link2=%s\n",
                (unsigned)brTextLen, (unsigned)brLinkCount,
                brLinkCount > 0 ? brLinks[0] : "-",
                brLinkCount > 1 ? brLinks[1] : "-");
  for (uint16_t i = 0; i < brTextLen; i++) {
    char c = brText[i];
    Serial.print(c == '\n' ? '|' : c);
  }
  Serial.println();
  free(brBuf);
  brBuf = nullptr;
  brLen = 0;
  Serial.println("BROWSER: freed");
}
#endif
