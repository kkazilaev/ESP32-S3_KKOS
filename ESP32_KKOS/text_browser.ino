/*
  text_browser.ino
  ============================================================================
  Text browser for KKOS v1.8 (SONIC).

  Menu
    1. Enter URL          - on-screen keyboard
    2. FrogFind Search    - http://frogfind.com/?q=...
    3. Weather            - http://wttr.in/Izberbash?format=3
    4. NPR Text News      - https://text.npr.org/
    5. Wi-Fi Connect      - saved network or scan + password

  Page
    A / B   scroll one line
    1..9    follow numbered link
    C       new URL
    *       back to the browser menu

  The HTML page is downloaded into a 64 KB PSRAM buffer (ps_malloc), then
  reduced to plain ASCII text: <script>, <style> and <head> are removed, tags
  are stripped, links are numbered [1]..[20], Cyrillic is transliterated.
  Leaving the browser (menu -> *) switches Wi-Fi off and frees the buffer.

  On-screen keyboard (modal, C switches, mode saved in Preferences "kbd_mode")
    T9:  digits 2..9 letters, 0 space/0, 1 punctuation
         A backspace, B case, C OSK, # confirm, * cancel
    OSK: A up, B down, 1 left, 3 right, # select, C T9, * cancel
  ============================================================================
*/

constexpr uint32_t BR_BUF_SIZE   = 65536;
constexpr uint16_t BR_TEXT_SIZE  = 8192;
constexpr uint8_t  BR_LINK_MAX   = 20;
constexpr uint8_t  BR_AP_MAX     = 16;
constexpr uint8_t  BR_MENU_COUNT = 5;
constexpr uint8_t  BR_ROWS       = 5;
constexpr uint8_t  BR_LINE_CHARS = 21;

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
static DigitNavState brDigitNav = {0, 0};

static char    brApSsid[BR_AP_MAX][33];
static int8_t  brApRssi[BR_AP_MAX];
static uint8_t brApEnc[BR_AP_MAX];
static uint8_t brApCount = 0;
static uint8_t brWifiIndex = 0, brWifiTop = 0;
static char    brWifiSsid[33] = "";
static bool    brWifiEncrypted = false;

// ---------------------------------------------------------------------------
// On-screen keyboard state
// ---------------------------------------------------------------------------
enum KbdPurpose : uint8_t { KBD_URL = 0, KBD_SEARCH, KBD_WIFI_PASS };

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
    case 'A':
      kbdOskIdx = (kbdOskIdx >= 11) ? (uint8_t)(kbdOskIdx - 11)
                                    : (uint8_t)(kbdOskIdx + 33);
      uiDirty = true;
      break;
    case 'B':
      kbdOskIdx = (uint8_t)((kbdOskIdx + 11) % 44);
      uiDirty = true;
      break;
    case '1':
      kbdOskIdx = ((kbdOskIdx % 11) == 0) ? (uint8_t)(kbdOskIdx + 10)
                                          : (uint8_t)(kbdOskIdx - 1);
      uiDirty = true;
      break;
    case '3':
      kbdOskIdx = ((kbdOskIdx % 11) == 10) ? (uint8_t)(kbdOskIdx - 10)
                                           : (uint8_t)(kbdOskIdx + 1);
      uiDirty = true;
      break;
    case '#': {
      const char* k = OSK_KEYS[kbdOskIdx];
      if (strcmp(k, "SP") == 0) kbdInsert(' ');
      else if (strcmp(k, "DEL") == 0) kbdBackspace();
      else kbdInsert(kbdApplyCase(k[0]));
      break;
    }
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
  display.print("C:T9  # OK  * esc");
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
  if (brLineLen >= BR_LINE_CHARS) {
    brNewline();
    brLineLen = 0;
    if (c == ' ') return;
  }
  if (brTextLen < BR_TEXT_SIZE - 1) {
    brText[brTextLen++] = c;
    brText[brTextLen] = '\0';
    brLineLen++;
  }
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
}

// ---------------------------------------------------------------------------
// HTTP
// ---------------------------------------------------------------------------
static bool browserWifiEnsure() {
  if (WiFi.status() == WL_CONNECTED) return true;
  if (!wifiStart()) return false;

  Preferences p;
  p.begin("browser", true);
  String ssid = p.getString("ssid", "");
  String pass = p.getString("pass", "");
  p.end();
  if (ssid.length() == 0) return false;

  WiFi.begin(ssid.c_str(), pass.c_str());
  uint32_t t0 = millis();
  while ((uint32_t)(millis() - t0) < 9000u) {
    if (WiFi.status() == WL_CONNECTED) return true;
    delay(100);
  }
  return false;
}

static bool browserFetch(const char* url) {
  bool https = (strncmp(url, "https://", 8) == 0);
  HTTPClient http;
  int code = -1;

  http.setTimeout(12000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setUserAgent("Mozilla/5.0 (ESP32-S3; KKOS)");

  if (https) {
    WiFiClientSecure* sc = new WiFiClientSecure();
    if (!sc) return false;
    sc->setInsecure();
    if (http.begin(*sc, url)) {
      code = http.GET();
      if (code == 200) {
        String page = http.getString();
        size_t n = page.length();
        if (n > (size_t)(BR_BUF_SIZE - 1)) n = BR_BUF_SIZE - 1;
        memcpy(brBuf, page.c_str(), n);
        brBuf[n] = 0;
        brLen = (uint16_t)n;
      }
      http.end();
    }
    delete sc;
  } else {
    WiFiClient* cl = new WiFiClient();
    if (!cl) return false;
    if (http.begin(*cl, url)) {
      code = http.GET();
      if (code == 200) {
        String page = http.getString();
        size_t n = page.length();
        if (n > (size_t)(BR_BUF_SIZE - 1)) n = BR_BUF_SIZE - 1;
        memcpy(brBuf, page.c_str(), n);
        brBuf[n] = 0;
        brLen = (uint16_t)n;
      }
      http.end();
    }
    delete cl;
  }

  Serial.printf("BROWSER: %s -> %d (%u bytes)\n", url, code,
                (unsigned)brLen);
  return code == 200 && brLen > 0;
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

  beginFrame();
  drawHeader("BROWSER");
  display.setCursor(0, 20);
  display.print("Loading...");
  display.display();

  if (!brBuf) brBuf = (uint8_t*)ps_malloc(BR_BUF_SIZE);
  if (!brBuf) {
    copyText(brStatus, sizeof(brStatus), "NO PSRAM");
    setMode(MODE_BROWSER_MENU);
    return;
  }
  Serial.printf("BROWSER: buf=%p psram_free=%u\n", brBuf,
                (unsigned)ESP.getFreePsram());

  if (!browserWifiEnsure()) {
    copyText(brStatus, sizeof(brStatus), "NO WIFI");
    setMode(MODE_BROWSER_MENU);
    return;
  }

  brLen = 0;
  if (!browserFetch(norm)) {
    copyText(brStatus, sizeof(brStatus), "LOAD FAIL");
    setMode(MODE_BROWSER_MENU);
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

  String enc;
  enc.reserve(q.length() * 3);
  static const char HEX_DIGITS[] = "0123456789ABCDEF";
  for (size_t i = 0; i < q.length(); i++) {
    char c = q[i];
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

  char url[192];
  copyText(url, sizeof(url), "http://frogfind.com/?q=");
  size_t used = strlen(url);
  if (used < sizeof(url) - 1)
    strncat(url, enc.c_str(), sizeof(url) - 1 - used);
  browserLoadUrl(url);
}

// ---------------------------------------------------------------------------
// Wi-Fi connect
// ---------------------------------------------------------------------------
static void browserWifiScan() {
  if (!wifiStart()) {
    copyText(brStatus, sizeof(brStatus), "NO WIFI");
    setMode(MODE_BROWSER_MENU);
    return;
  }

  beginFrame();
  drawHeader("WIFI");
  display.setCursor(0, 20);
  display.print("Scanning...");
  display.display();

  int n = WiFi.scanNetworks();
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
  while ((uint32_t)(millis() - t0) < 12000u) {
    if (WiFi.status() == WL_CONNECTED) { ok = true; break; }
    delay(100);
  }

  if (ok) {
    Preferences p;
    p.begin("browser", false);
    p.putString("ssid", brWifiSsid);
    p.putString("pass", pass ? pass : "");
    p.end();
    copyText(brStatus, sizeof(brStatus), "WIFI OK");
    Serial.printf("BROWSER: Wi-Fi connected to %s\n", brWifiSsid);
    setMode(MODE_BROWSER_MENU);
  } else {
    WiFi.disconnect();
    copyText(brStatus, sizeof(brStatus), "WIFI FAIL");
    Serial.printf("BROWSER: Wi-Fi failed for %s\n", brWifiSsid);
    setMode(MODE_BROWSER_WIFI);
  }
}

// ---------------------------------------------------------------------------
// Browser menu
// ---------------------------------------------------------------------------
void enterBrowserMenu() {
  brMenuIndex = 0;
  brDigitNav.lastDigit = 0;
  brDigitNav.lastMs = 0;
  brStatus[0] = '\0';
  setMode(MODE_BROWSER_MENU);
  Serial.println("Browser menu");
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
  wirelessRadioOff();
}

static void browserMenuAction(uint8_t idx) {
  switch (idx) {
    case 0: kbdOpen("ENTER URL", "", KBD_URL, 95); break;
    case 1: kbdOpen("FROGFIND", "", KBD_SEARCH, 63); break;
    case 2: browserLoadUrl("http://wttr.in/Izberbash?format=3"); break;
    case 3: browserLoadUrl("https://text.npr.org/"); break;
    case 4:
      if (browserWifiEnsure()) {
        copyText(brStatus, sizeof(brStatus), "WIFI OK");
        setMode(MODE_BROWSER_MENU);
      } else {
        browserWifiScan();
      }
      break;
    default: break;
  }
}

void drawBrowserMenuScreen() {
  beginFrame();
  drawHeader("BROWSER");

  if (brStatus[0]) {
    char st[12];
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
    "4.NPR Text News", "5.Wi-Fi Connect"
  };
  for (uint8_t i = 0; i < BR_MENU_COUNT; i++) {
    drawRow(13 + (int16_t)i * 9, ITEMS[i], i == brMenuIndex);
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
  display.print("A/B 1-9 C=URL *=back");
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
  if (key == 'C') {
    kbdOpen("ENTER URL", "", KBD_URL, 95);
    return;
  }
  if (key >= '1' && key <= '9') {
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

  if (brApCount == 0) {
    display.setCursor(0, 24);
    display.print("No networks");
    display.setCursor(0, 57);
    display.print("* back");
    return;
  }

  listWindow(brApCount, brWifiIndex, BR_ROWS, &brWifiTop);
  for (uint8_t r = 0; r < BR_ROWS; r++) {
    uint8_t idx = (uint8_t)(brWifiTop + r);
    if (idx >= brApCount) break;
    char line[40];
    snprintf(line, sizeof(line), "%s%s", brApEnc[idx] ? "*" : " ",
             brApSsid[idx]);
    drawRow(13 + (int16_t)r * 9, line, idx == brWifiIndex);
  }

  display.setCursor(0, 57);
  display.print("* back   # select");
}

void handleBrowserWifiKey(char key) {
  if (key == '*') {
    setMode(MODE_BROWSER_MENU);
    return;
  }
  if (brApCount == 0) return;

  if (key == 'A') {
    brWifiIndex = (brWifiIndex == 0) ? (uint8_t)(brApCount - 1)
                                     : (uint8_t)(brWifiIndex - 1);
    uiDirty = true;
    return;
  }
  if (key == 'B') {
    brWifiIndex = (uint8_t)((brWifiIndex + 1) % brApCount);
    uiDirty = true;
    return;
  }
  if (key == '#') {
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
