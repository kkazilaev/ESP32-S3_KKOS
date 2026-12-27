/*
  subghz_cc1101.ino
  ============================================================================
  All existing Sub-GHz functionality: CC1101 init/tuning, RCSwitch RX/TX,
  NVS code slots, frequency selection, RSSI scanner and their screens/keys.
  ============================================================================
*/

// ---------------------------------------------------------------------------
// Settings / NVS slots
// ---------------------------------------------------------------------------
bool isSavedCodeValid(const SavedCode &code) {
  return code.valid == 1 &&
         code.value != 0 &&
         code.bitLength >= 1 && code.bitLength <= 32 &&
         code.protocol >= 1 && code.protocol <= 12 &&
         code.pulseLength >= 50 && code.pulseLength <= 10000 &&
         code.frequencyIndex < FREQ_COUNT;
}

void loadSettings() {
  storageOk = prefs.begin(NVS_NAMESPACE, false);

  if (storageOk) {
    uint8_t savedFreq = prefs.getUChar("freq", DEFAULT_FREQ_INDEX);
    currentFreqIndex = (savedFreq < FREQ_COUNT) ? savedFreq : DEFAULT_FREQ_INDEX;
  } else {
    currentFreqIndex = DEFAULT_FREQ_INDEX;
  }

  for (uint8_t i = 0; i < SLOT_COUNT; i++) {
    memset(&savedCodes[i], 0, sizeof(SavedCode));
    if (!storageOk) continue;

    char key[8];
    snprintf(key, sizeof(key), "slot%u", (unsigned)i);
    SavedCode temp;
    size_t readLen = prefs.getBytes(key, &temp, sizeof(temp));
    if (readLen == sizeof(temp) && isSavedCodeValid(temp)) {
      savedCodes[i] = temp;
    }
  }
}

void saveSlotToNvs(uint8_t slot) {
  if (!storageOk || slot >= SLOT_COUNT) return;
  char key[8];
  snprintf(key, sizeof(key), "slot%u", (unsigned)slot);
  prefs.putBytes(key, &savedCodes[slot], sizeof(SavedCode));
}

uint8_t countSavedSlots() {
  uint8_t count = 0;
  for (uint8_t i = 0; i < SLOT_COUNT; i++) {
    if (savedCodes[i].valid) count++;
  }
  return count;
}

// ---------------------------------------------------------------------------
// CC1101 init
// ---------------------------------------------------------------------------
bool initRadio() {
  pinMode(PIN_CC_CSN, OUTPUT);
  digitalWrite(PIN_CC_CSN, HIGH);
  pinMode(PIN_CC_GDO0, INPUT);

  SPI.begin(PIN_CC_SCK, PIN_CC_MISO, PIN_CC_MOSI, PIN_CC_CSN);

  // Must be set BEFORE Init(), otherwise the driver uses default ESP32 pins.
  ELECHOUSE_cc1101.setSpiPin(PIN_CC_SCK, PIN_CC_MISO, PIN_CC_MOSI, PIN_CC_CSN);
  ELECHOUSE_cc1101.setGDO0(PIN_CC_GDO0);
  ELECHOUSE_cc1101.Init();

  ELECHOUSE_cc1101.setCCMode(false);       // async OOK/ASK mode
  ELECHOUSE_cc1101.setModulation(2);       // ASK/OOK
  ELECHOUSE_cc1101.setMHZ(FREQUENCIES[currentFreqIndex]);
  ELECHOUSE_cc1101.setRxBW(RX_BANDWIDTH_KHZ);
  ELECHOUSE_cc1101.setPA(TX_POWER_DBM);
  ELECHOUSE_cc1101.setSidle();

  bool found = ELECHOUSE_cc1101.getCC1101();
  Serial.print("CC1101: ");
  Serial.println(found ? "OK" : "NOT FOUND");
  Serial.print("Frequency: ");
  Serial.print(FREQ_LABELS[currentFreqIndex]);
  Serial.println(" MHz");
  return found;
}

void tuneToFrequency(uint8_t index) {
  if (index >= FREQ_COUNT) return;
  ELECHOUSE_cc1101.setSidle();
  ELECHOUSE_cc1101.setMHZ(FREQUENCIES[index]);
  ELECHOUSE_cc1101.setRxBW(RX_BANDWIDTH_KHZ);
  ELECHOUSE_cc1101.setPA(TX_POWER_DBM);
}

// ---------------------------------------------------------------------------
// RX / TX
// ---------------------------------------------------------------------------
void startReceiver() {
  if (receiverActive || !cc1101Ok) return;
  pinMode(PIN_CC_GDO0, INPUT);
  ELECHOUSE_cc1101.setGDO0(PIN_CC_GDO0);
  ELECHOUSE_cc1101.SetRx();
  rfSwitch.resetAvailable();
  rfSwitch.enableReceive(PIN_CC_GDO0);
  receiverActive = true;
}

void stopReceiver() {
  if (receiverActive) {
    rfSwitch.disableReceive();
    receiverActive = false;
  }
  ELECHOUSE_cc1101.setSidle();
}

void enterRxMode() {
  stopReceiver();
  lastRxValid = false;
  rssiNow = -110;
  lastRssiRead = millis();
  setMode(MODE_RX);
  startReceiver();
}

void enterRssiMode() {
  if (!cc1101Ok) {
    showMessage("CC1101 ERROR", "Check SPI wiring", "and 3.3V supply",
                MODE_MAIN, 1500);
    return;
  }
  stopReceiver();
  ELECHOUSE_cc1101.SetRx();
  delay(10);                      // let AGC settle
  rssiNow = ELECHOUSE_cc1101.getRssi();
  rssiPeak = rssiNow;
  lastRssiRead = millis();
  setMode(MODE_RSSI);
}

void enterFrequencyMode() {
  stopReceiver();
  setMode(MODE_FREQUENCY);
}

void goHome() {
  stopReceiver();
  usbModemShutdown();
  homeIndex = 0;
  homeTop = 0;
  homeDigitNav.lastDigit = 0;
  setMode(MODE_HOME);
}

void goMain() {
  stopReceiver();
  setMode(MODE_MAIN);
}

void changeFrequency(uint8_t index) {
  if (index >= FREQ_COUNT) return;
  stopReceiver();
  currentFreqIndex = index;
  tuneToFrequency(index);
  if (storageOk) prefs.putUChar("freq", currentFreqIndex);

  Serial.print("Frequency changed to ");
  Serial.print(FREQ_LABELS[currentFreqIndex]);
  Serial.println(" MHz");
  goMain();
}

void sendSavedSlot(uint8_t slot) {
  if (slot >= SLOT_COUNT) return;

  if (!cc1101Ok) {
    showMessage("CC1101 ERROR", "Check SPI wiring", "and 3.3V supply",
                MODE_MAIN, 1500);
    return;
  }

  SavedCode &code = savedCodes[slot];
  if (!isSavedCodeValid(code)) {
    showMessage("EMPTY SLOT", "No saved code", "Use A, then #", MODE_MAIN, 1100);
    return;
  }

  stopReceiver();
  activeTxSlot = slot;

  // Show TX screen before the blocking rfSwitch.send().
  setMode(MODE_TX);
  drawUi();

  uint8_t previousFreq = currentFreqIndex;
  uint8_t txFreq = (code.frequencyIndex < FREQ_COUNT) ? code.frequencyIndex
                                                      : DEFAULT_FREQ_INDEX;

  tuneToFrequency(txFreq);
  ELECHOUSE_cc1101.SetTx();
  delay(2);

  rfSwitch.disableReceive();
  rfSwitch.enableTransmit(PIN_CC_GDO0);
  rfSwitch.setRepeatTransmit(TX_REPEATS);
  rfSwitch.setProtocol((int)code.protocol, (int)code.pulseLength);
  rfSwitch.send((unsigned long)code.value, (unsigned int)code.bitLength);

  rfSwitch.disableTransmit();
  ELECHOUSE_cc1101.setGDO0(PIN_CC_GDO0);
  ELECHOUSE_cc1101.setSidle();
  tuneToFrequency(previousFreq);

  char line1[32];
  char line2[32];
  snprintf(line1, sizeof(line1), "Slot %u: %lu", (unsigned)slot,
           (unsigned long)code.value);
  snprintf(line2, sizeof(line2), "Sent on %s MHz", FREQ_LABELS[txFreq]);
  showMessage("TX DONE", line1, line2, MODE_MAIN, 900);
}

// ---------------------------------------------------------------------------
// Sub-GHz screens
// ---------------------------------------------------------------------------
void drawMainScreen() {
  beginFrame();

  char title[24];
  snprintf(title, sizeof(title), "SUB-GHZ %s MHz%s",
           FREQ_LABELS[currentFreqIndex], cc1101Ok ? "" : " !");
  drawHeader(title);

  display.setCursor(0, 11); display.print("0-9  TX saved code");
  display.setCursor(0, 20); display.print("A    RX receiver");
  display.setCursor(0, 29); display.print("B    RSSI scanner");
  display.setCursor(0, 38); display.print("C    Frequency");
  display.setCursor(0, 47); display.print("D    Settings");

  char footer[24];
  snprintf(footer, sizeof(footer), "Saved %u/%u  * home",
           (unsigned)countSavedSlots(), (unsigned)SLOT_COUNT);
  display.setCursor(0, 56);
  display.print(footer);
}

void drawRxScreen() {
  beginFrame();

  char title[24];
  snprintf(title, sizeof(title), "RX  %s MHz", FREQ_LABELS[currentFreqIndex]);
  drawHeader(title);

  if (!lastRxValid) {
    display.setCursor(0, 16); display.print("Waiting for signal...");
    display.setCursor(0, 30); display.print("Press a button on");
    display.setCursor(0, 40); display.print("your remote.");
    display.setCursor(0, 54); display.print("* = back");
    return;
  }

  char buf[32];
  snprintf(buf, sizeof(buf), "Dec: %lu", (unsigned long)lastRx.value);
  display.setCursor(0, 12); display.print(buf);

  snprintf(buf, sizeof(buf), "Hex: 0x%08lX", (unsigned long)lastRx.value);
  display.setCursor(0, 22); display.print(buf);

  snprintf(buf, sizeof(buf), "Bits:%u Proto:%u",
           (unsigned)lastRx.bitLength, (unsigned)lastRx.protocol);
  display.setCursor(0, 32); display.print(buf);

  snprintf(buf, sizeof(buf), "P:%uus  RSSI:%d",
           (unsigned)lastRx.pulseLength, rssiNow);
  display.setCursor(0, 42); display.print(buf);

  display.setCursor(0, 54); display.print("# save     * back");
}

void drawSaveScreen() {
  beginFrame();
  drawHeader("SAVE CODE");

  display.setCursor(0, 13); display.print("Choose slot 0..9");

  char buf[32];
  snprintf(buf, sizeof(buf), "Dec: %lu", (unsigned long)pendingSave.value);
  display.setCursor(0, 24); display.print(buf);

  snprintf(buf, sizeof(buf), "Hex: 0x%08lX", (unsigned long)pendingSave.value);
  display.setCursor(0, 34); display.print(buf);

  snprintf(buf, sizeof(buf), "%ubit P%u %sMHz",
           (unsigned)pendingSave.bitLength, (unsigned)pendingSave.protocol,
           FREQ_LABELS[pendingSave.frequencyIndex]);
  display.setCursor(0, 44); display.print(buf);

  display.setCursor(0, 54); display.print("* = menu");
}

void drawRssiScreen() {
  beginFrame();

  char title[24];
  snprintf(title, sizeof(title), "RSSI  %s MHz", FREQ_LABELS[currentFreqIndex]);
  drawHeader(title);

  char buf[20];
  snprintf(buf, sizeof(buf), "%d dBm", rssiNow);
  printCentered(buf, 13, 2);

  const int16_t barX = 10, barY = 34, barW = 108, barH = 10;
  display.drawRect(barX, barY, barW, barH, SSD1306_WHITE);

  int16_t level = (int16_t)map(rssiNow, -110, -30, 0, barW - 4);
  level = constrain(level, 0, barW - 4);
  if (level > 0) display.fillRect(barX + 2, barY + 2, level, barH - 4,
                                  SSD1306_WHITE);

  snprintf(buf, sizeof(buf), "Peak %d dBm", rssiPeak);
  printCentered(buf, 47, 1);
  printCentered("* = back", 56, 1);
}

void drawFrequencyScreen() {
  beginFrame();
  drawHeader("FREQUENCY");

  for (uint8_t i = 0; i < FREQ_COUNT; i++) {
    char buf[24];
    snprintf(buf, sizeof(buf), "%u) %s MHz%s", (unsigned)(i + 1),
             FREQ_LABELS[i], (i == currentFreqIndex) ? " <" : "");
    display.setCursor(0, 12 + (int16_t)i * 10);
    display.print(buf);
  }

  char current[24];
  snprintf(current, sizeof(current), "Current: %s MHz",
           FREQ_LABELS[currentFreqIndex]);
  display.setCursor(0, 44); display.print(current);
  display.setCursor(0, 54); display.print("1-3 select  * back");
}

void drawTxScreen() {
  beginFrame();

  char title[24];
  snprintf(title, sizeof(title), "TX SLOT %u", (unsigned)activeTxSlot);
  drawHeader(title);

  const SavedCode &code = savedCodes[activeTxSlot];
  char buf[32];

  if (code.valid) {
    snprintf(buf, sizeof(buf), "Dec: %lu", (unsigned long)code.value);
    display.setCursor(0, 12); display.print(buf);

    snprintf(buf, sizeof(buf), "Hex: 0x%08lX", (unsigned long)code.value);
    display.setCursor(0, 22); display.print(buf);

    snprintf(buf, sizeof(buf), "Bits:%u Proto:%u",
             (unsigned)code.bitLength, (unsigned)code.protocol);
    display.setCursor(0, 32); display.print(buf);

    snprintf(buf, sizeof(buf), "%s MHz", FREQ_LABELS[code.frequencyIndex]);
    display.setCursor(0, 42); display.print(buf);
  }

  display.setCursor(0, 52); display.print("Transmitting...");
}

// ---------------------------------------------------------------------------
// Sub-GHz key handlers
// ---------------------------------------------------------------------------
void handleMainKey(char key) {
  if (key >= '0' && key <= '9') {
    sendSavedSlot((uint8_t)(key - '0'));
    return;
  }

  switch (key) {
    case 'A':
      if (!cc1101Ok) {
        showMessage("CC1101 ERROR", "Check SPI wiring", "and 3.3V supply",
                    MODE_MAIN, 1500);
        break;
      }
      enterRxMode();
      break;
    case 'B':
      if (!cc1101Ok) {
        showMessage("CC1101 ERROR", "Check SPI wiring", "and 3.3V supply",
                    MODE_MAIN, 1500);
        break;
      }
      enterRssiMode();
      break;
    case 'C':
      enterFrequencyMode();
      break;
    case 'D':
      enterSettingsMenu();
      break;
    case '*':
      goHome();
      break;
    default: break;
  }
}

void handleRxKey(char key) {
  if (key == '#') {
    if (!lastRxValid) {
      showMessage("NO CODE", "Wait for a signal", "then press #", MODE_RX, 900);
      return;
    }
    pendingSave = lastRx;
    pendingSave.valid = 1;
    stopReceiver();               // freeze the code shown on screen
    setMode(MODE_SAVE_SELECT);
    return;
  }
  if (key == '*') goMain();
}

void handleSaveKey(char key) {
  if (key >= '0' && key <= '9') {
    uint8_t slot = (uint8_t)(key - '0');
    pendingSave.valid = 1;
    savedCodes[slot] = pendingSave;
    saveSlotToNvs(slot);

    char line[32];
    snprintf(line, sizeof(line), "Slot %u: %lu", (unsigned)slot,
             (unsigned long)pendingSave.value);
    showMessage("SAVED", line, "Back to RX...", MODE_RX, 900);
    return;
  }
  if (key == '*') goMain();
}

void handleFrequencyKey(char key) {
  if (key >= '1' && key <= '3') {
    changeFrequency((uint8_t)(key - '1'));
    return;
  }
  if (key == '*') goMain();
}

// ---------------------------------------------------------------------------
// Background services
// ---------------------------------------------------------------------------
void serviceRx() {
  if (!receiverActive) return;

  if (rfSwitch.available()) {
    unsigned long value = rfSwitch.getReceivedValue();
    unsigned int bits = rfSwitch.getReceivedBitlength();
    unsigned int pulse = rfSwitch.getReceivedDelay();
    unsigned int protocol = rfSwitch.getReceivedProtocol();
    rfSwitch.resetAvailable();

    if (value != 0 && bits >= 1 && bits <= 32 &&
        protocol >= 1 && protocol <= 12) {
      lastRx.value = (uint32_t)value;
      lastRx.bitLength = (uint16_t)bits;
      lastRx.pulseLength = (uint16_t)constrain((long)pulse, 50L, 10000L);
      lastRx.protocol = (uint8_t)protocol;
      lastRx.frequencyIndex = currentFreqIndex;
      lastRx.valid = 1;
      lastRxValid = true;

      rssiNow = ELECHOUSE_cc1101.getRssi();
      lastRssiRead = millis();
      uiDirty = true;

      Serial.print("RX value=");
      Serial.print(value);
      Serial.print(" bits=");
      Serial.print(bits);
      Serial.print(" proto=");
      Serial.print(protocol);
      Serial.print(" pulse=");
      Serial.println(lastRx.pulseLength);
    }
  }

  // Live RSSI: sampled fast; painting is driven by the render scheduler.
  if ((uint32_t)(millis() - lastRssiRead) >= 100) {
    lastRssiRead = millis();
    int newRssi = ELECHOUSE_cc1101.getRssi();
    if (newRssi != rssiNow) {
      rssiNow = newRssi;
      if (lastRxValid) uiDirty = true;
    }
  }
}

void serviceRssi() {
  if ((uint32_t)(millis() - lastRssiRead) < 40) return;
  lastRssiRead = millis();
  rssiNow = ELECHOUSE_cc1101.getRssi();
  if (rssiNow > rssiPeak) rssiPeak = rssiNow;
  uiDirty = true;
}

void serviceMessage() {
  if (!timeReached(messageUntil)) return;
  if (messageReturnMode == MODE_RX) enterRxMode();
  else if (messageReturnMode == MODE_MAIN) goMain();
  else setMode(messageReturnMode);
}
