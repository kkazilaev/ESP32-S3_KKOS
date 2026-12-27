/*
  ESP32_KKOS.ino
  ============================================================================
  KKOS firmware for ESP32-S3-N16R8: Sub-GHz (CC1101) + 2.4 GHz Wireless Tools
  (11 Wi-Fi + 8 BLE), LED Control (GPIO 48), OLED SSD1306 128x64, 4x4 keypad,
  powerbank keep-alive. English-only UI; Cyrillic SSIDs / BLE names are
  transliterated to ASCII before they reach the display.

  MODULAR LAYOUT (arduino-cli concatenates all .ino files in this folder):
    ESP32_KKOS.ino     - libraries, pins, constants, shared state, setup/loop
    menu_ui.ino        - boot animation, main menu, settings 'D', navigation
    subghz_cc1101.ino  - Sub-GHz / CC1101 RX/TX, frequency, RSSI, NVS slots
    wifi_tools.ino     - all 11 Wi-Fi tools (channels/clients included)
    ble_tools.ino      - all 8 BLE tools (GATT/beacon readers included)
    led_control.ino    - RGB LED modes, colour, brightness (NVS persisted)

  CONTROLS
    Lists (main / WiFi / BLE / Settings):
      A / B  - up / down
      #      - open / run / toggle
      *      - back (to main menu)
      1..9   - jump to item; press same digit twice within 600 ms to run it
      0      - 10th item (WiFi -> Beacon Spam), same double-press rule
      D      - KKOS SETTINGS from any menu; D or * returns back

  WIRING (exact)
    OLED SSD1306 128x64 I2C: SDA=8, SCL=9, addr 0x3C
    Keypad 4x4: R1..R4=15,16,17,18  C1..C4=1,2,38,39
    CC1101 SPI: SCK=12, MISO=13, MOSI=11, CSN=10, GDO0=4

  BUILD (raw 802.11 frames need these flags):
    -DWT_RAW_TX  -Wl,--allow-multiple-definition
  See C:\ESP32_KKOS\README.md and flash.ps1.
  ============================================================================
*/

#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Keypad.h>
#include <ELECHOUSE_CC1101_SRC_DRV.h>
#include <RCSwitch.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_wifi.h>
#include <esp32-hal-psram.h>
#include <WebServer.h>
#include <BLEDevice.h>
#include <BLEScan.h>
#include <freertos/FreeRTOS.h>
#include <soc/rtc_cntl_reg.h>
#include <lwip/sockets.h>
#if __has_include("esp32-hal-tinyusb.h")
#include "esp32-hal-tinyusb.h"
#endif

#if __has_include("esp32-hal-rgb-led.h")
#include "esp32-hal-rgb-led.h"
#endif

#ifdef WT_RAW_SELFTEST
// Test build only: when the PC is attached to the native USB port, the
// selftest console and serial keys use USB-Serial/JTAG (USBSerial, GPIO 19/20).
// Release builds keep Serial on UART0 -> CH343 without this alias.
#define Serial USBSerial
#endif

// --- ESP-IDF 4.4 raw frame sanity-check override ----------------------------
#ifdef WT_RAW_TX
extern "C" int ieee80211_raw_frame_sanity_check(int iface, void* frame,
                                                int len, int flags) {
  (void)iface; (void)frame; (void)len; (void)flags;
  return 0;
}
#endif

// --- Firmware version -------------------------------------------------------
#define KKOS_VERSION    "v1.10"
#define KKOS_CODENAME   "USB"
#define KKOS_BUILD_DATE "26.12.2026"
#define KKOS_CHIP       "ESP32 S3"

// --- Pins -------------------------------------------------------------------
constexpr uint8_t PIN_I2C_SDA = 8;
constexpr uint8_t PIN_I2C_SCL = 9;

constexpr uint8_t PIN_CC_SCK  = 12;
constexpr uint8_t PIN_CC_MISO = 13;
constexpr uint8_t PIN_CC_MOSI = 11;
constexpr uint8_t PIN_CC_CSN  = 10;
constexpr uint8_t PIN_CC_GDO0 = 4;

constexpr uint8_t KEY_ROWS = 4;
constexpr uint8_t KEY_COLS = 4;

// Powerbank keep-alive: short white pulse on onboard RGB LED (GPIO 48).
// GPIO 38 is the keypad C3 line and must not be touched.
constexpr uint8_t  PIN_RGB_LED              = 48;
constexpr uint32_t KEEPALIVE_INTERVAL_MS    = 18000;
constexpr uint32_t KEEPALIVE_PULSE_MS       = 180;

// --- Display ----------------------------------------------------------------
constexpr uint8_t SCREEN_WIDTH  = 128;
constexpr uint8_t SCREEN_HEIGHT = 64;
constexpr uint8_t OLED_ADDRESS  = 0x3C;

// The SSD1306 built-in font is ASCII only. All UI strings are English and
// Wi-Fi/BLE names go through translitUtf8ToAscii() before printing, so the
// stock Adafruit_SSD1306 driver is enough (no custom font or encoder).
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);

// --- Keypad -----------------------------------------------------------------
char keyMap[KEY_ROWS][KEY_COLS] = {
  {'1', '2', '3', 'A'},
  {'4', '5', '6', 'B'},
  {'7', '8', '9', 'C'},
  {'*', '0', '#', 'D'}
};
byte rowPins[KEY_ROWS] = {15, 16, 17, 18};
byte colPins[KEY_COLS] = {1, 2, 38, 39};
Keypad keypad = Keypad(makeKeymap(keyMap), rowPins, colPins, KEY_ROWS, KEY_COLS);

// --- Radio / NVS ------------------------------------------------------------
RCSwitch rfSwitch;
Preferences prefs;       // Sub-GHz slots, namespace "subghz"
Preferences cfgPrefs;    // KKOS config, namespace "kkos_cfg"

constexpr uint8_t SLOT_COUNT         = 10;
constexpr uint8_t FREQ_COUNT         = 3;
constexpr uint8_t DEFAULT_FREQ_INDEX = 1;      // 433.92 MHz
constexpr uint8_t TX_REPEATS         = 8;
constexpr int     TX_POWER_DBM       = 10;
constexpr float   RX_BANDWIDTH_KHZ   = 812.50f;

constexpr float FREQUENCIES[FREQ_COUNT] = {315.00f, 433.92f, 868.35f};
const char* const FREQ_LABELS[FREQ_COUNT] = {"315.00", "433.92", "868.35"};
constexpr char NVS_NAMESPACE[] = "subghz";
constexpr char CFG_NAMESPACE[] = "kkos_cfg";

struct SavedCode {
  uint32_t value;
  uint16_t bitLength;
  uint16_t pulseLength;
  uint8_t  protocol;
  uint8_t  frequencyIndex;
  uint8_t  valid;
  uint8_t  reserved;
};
SavedCode savedCodes[SLOT_COUNT];
SavedCode lastRx;
SavedCode pendingSave;
bool lastRxValid = false;
uint8_t currentFreqIndex = DEFAULT_FREQ_INDEX;
uint8_t activeTxSlot = 0;

// --- UI modes ---------------------------------------------------------------
// WiFi and BLE have separate menus (legacy combined menu mode removed).
enum UiMode : uint8_t {
  MODE_HOME,
  MODE_MAIN,
  MODE_RX,
  MODE_SAVE_SELECT,
  MODE_TX,
  MODE_RSSI,
  MODE_FREQUENCY,
  MODE_MESSAGE,
  MODE_WIFI_MENU,
  MODE_BLE_MENU,
  MODE_SETTINGS,
  MODE_WIRELESS_TOOL,
  MODE_LED_MENU,
  MODE_BAD_APPLE,
  MODE_ABOUT,
  MODE_BROWSER_MENU,
  MODE_BROWSER_PAGE,
  MODE_BROWSER_WIFI,
  MODE_BROWSER_WIFI_FAIL,
  MODE_BROWSER_NO_WIFI,
  MODE_BROWSER_SETTINGS,
  MODE_KEYBOARD,
  MODE_SONIC,
  MODE_NONE,
  MODE_QUESTION,
  MODE_USB_MODEM_MENU,
  MODE_USB_MODEM_STATUS,
  MODE_USB_MODEM_WIFI_SCAN,
  MODE_USB_MODEM_WIFI_FAIL,
  MODE_USB_MODEM_WIFI_CONNECT,
  MODE_USB_EGG,
  MODE_USB_CROSSED
};

UiMode mode = MODE_HOME;
UiMode messageReturnMode = MODE_HOME;
bool uiDirty = true;
bool receiverActive = false;
bool cc1101Ok = false;
bool storageOk = false;
uint32_t messageUntil = 0;
uint32_t lastRssiRead = 0;
int rssiNow = -110;
int rssiPeak = -110;
char messageTitle[20];
char messageLine1[32];
char messageLine2[32];

// ===========================================================================
// Wireless Tools shared constants / types
// ===========================================================================
// Shared list viewport: every list except Home and About shows at most five
// rows and scrolls with A/B or digits. Home and About keep their 4-row window.
constexpr uint8_t VISIBLE_ITEMS = 5;
constexpr uint8_t WT_WIFI_COUNT = 11;   // 10 tools + Client Discovery
constexpr uint8_t WT_BLE_COUNT  = 8;
constexpr uint8_t WT_COUNT      = WT_WIFI_COUNT + WT_BLE_COUNT;
constexpr uint8_t WT_MENU_ROWS  = VISIBLE_ITEMS;
constexpr uint8_t AP_MAX        = 24;
constexpr uint8_t SNIFF_MAX     = 10;
constexpr uint8_t BS_MAX        = 100;
constexpr uint8_t BS_OPT_COUNT  = 4;
constexpr uint8_t BS_SEL_COUNT  = BS_OPT_COUNT + 1;   // + Infinite Random
constexpr uint8_t BLE_HIT_MAX   = 10;
constexpr uint8_t BLE_DEV_MAX   = 16;
constexpr uint8_t CLIENT_MAX    = 12;
constexpr uint8_t BEACON_MAX    = 8;
constexpr uint32_t DIGIT_DOUBLE_MS = 600;

enum WirelessToolId : uint8_t {
  WT_AP_SCAN = 0,
  WT_CHANNEL_ANALYZER,
  WT_RSSI_RADAR,
  WT_HIDDEN_SSID,
  WT_PROBE_SNIFFER,
  WT_PACKET_MONITOR,
  WT_DEAUTH_DETECTOR,
  WT_DEAUTH_ATTACK,
  WT_JAMMER,
  WT_BEACON_SPAM,
  WT_WIFI_CLIENTS,
  WT_BLE_JAMMER,
  WT_BLE_SPAM,
  WT_BLE_DETECTOR,
  WT_BLE_SCANNER,
  WT_BLE_TRACKER,
  WT_BLE_VENDOR,
  WT_BLE_GATT,
  WT_BLE_BEACON
};

const char* const WT_NAMES[WT_COUNT] = {
  "AP Scanner", "Channel Analyzer", "RSSI Radar", "Hidden SSID Finder",
  "Probe Sniffer", "Packet Monitor", "Deauth Detector", "Deauth attack",
  "Jammer", "Beacon Spam", "WiFi Clients",
  "BLE Jammer", "BLE Spam", "BLE Spam Detector", "BLE Scanner",
  "BLE Tracker Radar", "BLE Vendor Monitor", "BLE GATT Explorer",
  "BLE Beacon Reader"
};

enum SniffKind : uint8_t {
  SNIFF_NONE = 0, SNIFF_HIDDEN, SNIFF_PROBE, SNIFF_PACKET,
  SNIFF_DEAUTH, SNIFF_RADAR, SNIFF_CLIENTS
};

struct ApInfo {
  char    ssid[33];
  uint8_t bssid[6];
  int8_t  rssi;
  uint8_t channel;
  uint8_t auth;
  uint8_t hidden;
};

struct SniffEntry {
  uint8_t mac[6];
  char    text[24];
  int8_t  rssi;
  uint8_t channel;
};

struct DigitNavState {
  char     lastDigit;
  uint32_t lastMs;
};

// --- menus ------------------------------------------------------------------
uint8_t wtMenuIndex = 0, wtMenuTop = 0;
uint8_t bleMenuIndex = 0, bleMenuTop = 0;
uint8_t homeIndex = 0, homeTop = 0;
DigitNavState homeDigitNav  = {0, 0};
DigitNavState wifiDigitNav  = {0, 0};
DigitNavState bleDigitNav   = {0, 0};
DigitNavState settingsDigitNav = {0, 0};

// --- settings ---------------------------------------------------------------
UiMode settingsReturnMode = MODE_HOME;
uint8_t settingsReturnTool = WT_AP_SCAN;
uint8_t settingsReturnPhase = 0;
bool settingsPrevReceiver = false;
uint8_t settingsIndex = 0, settingsTop = 0;
bool pbKeepAliveEnabled = true;

// --- active tool ------------------------------------------------------------
uint8_t wtTool  = WT_AP_SCAN;
uint8_t wtPhase = 0;
uint8_t wtSel   = 0;
uint8_t wtTop   = 0;
bool    wtWifiOn = false;
bool    wtScanSetup = false;     // scan-mode chooser before scanning tools
uint8_t wtScanChoice = 0;        // 0 Classic, 1 Auto Fast
bool    wtAutoFast = false;      // continuous async scan (5 Hz poll)
uint32_t wtScanNextMs = 0;
uint32_t wtAutoPollTicks = 0, wtAutoScanStarts = 0;

// --- Wi-Fi scan -------------------------------------------------------------
ApInfo  apList[AP_MAX];
uint8_t apCount = 0;
bool    scanRunning = false;
uint32_t scanStartMs = 0;
uint32_t scanDoneMs = 0;

uint16_t channelScore[14];
uint8_t  bestChannel = 1;

// --- sniffer ----------------------------------------------------------------
SniffEntry sniffList[SNIFF_MAX];
uint8_t sniffCount = 0;
portMUX_TYPE sniffMux = portMUX_INITIALIZER_UNLOCKED;
volatile uint8_t sniffKind = SNIFF_NONE;

volatile uint32_t cntMgmt = 0;
volatile uint32_t cntData = 0;
volatile uint32_t cntCtrl = 0;
volatile uint32_t cntDeauth = 0;
volatile uint32_t cntDisassoc = 0;
volatile uint8_t  deauthAlarm = 0;
uint8_t lastDeauthBssid[6];
uint8_t lastDeauthChannel = 0;
uint8_t lastDeauthReason = 0;
uint32_t lastAlarmMs = 0;

uint8_t  pktChannel = 1;
uint32_t ppsStartMs = 0;
uint32_t ppsLastMgmt = 0, ppsLastData = 0, ppsLastCtrl = 0;
uint16_t pktPps = 0, ppsMgmt = 0, ppsData = 0, ppsCtrl = 0;

// --- RSSI radar -------------------------------------------------------------
uint8_t radarBssid[6];
char    radarSsid[33];
uint8_t radarChannel = 1;
int8_t  radarRssi = -127;
int16_t radarMin = -127, radarMax = -127;
uint32_t radarFrames = 0;

// --- deauth attack ----------------------------------------------------------
uint8_t  atkTarget = 0;
uint8_t  atkRoundRobin = 0;
uint32_t atkSent = 0, atkErrors = 0, atkLastTx = 0;
bool     deauthAll = false;
uint32_t deauthSelMask = 0;
bool     atkAll = false;
uint32_t atkMask = 0;

// --- jammer -----------------------------------------------------------------
uint8_t  jamChoice = 0, jamChannel = 1;
uint32_t jamSent = 0, jamErrors = 0, jamLastTx = 0, jamStartMs = 0;
uint16_t jamFps = 0;
uint32_t jamFpsFrames = 0, jamFpsTick = 0;

// --- beacon spam ------------------------------------------------------------
const uint8_t BS_OPTIONS[BS_OPT_COUNT] = {10, 25, 50, 100};
uint8_t  bsOpt = 0, bsActive = 0, bsIndex = 0, bsChannel = 1;
uint8_t  bsInfinite = 0;
uint32_t bsSent = 0, bsLastTx = 0, bsInfiniteNets = 0;
char     bsCurSsid[17];
char     bsSsid[BS_MAX][17];
uint8_t  bsMac[BS_MAX][6];
const char* const BS_NAMES[] = {
  "FreeWiFi", "Guest", "Starbucks", "Airport", "Hotel",
  "Cafe", "Mall", "Metro", "Home", "IoT"
};
constexpr uint8_t BS_NAME_COUNT =
    (uint8_t)(sizeof(BS_NAMES) / sizeof(BS_NAMES[0]));

// --- BLE shared -------------------------------------------------------------
bool     bleReady = false;
bool     bleAdvActive = false;
bool     bleScanActive = false;
uint32_t bleSent = 0, bleErrors = 0, bleCycles = 0;
uint32_t bleLastCycle = 0, bleStartMs = 0;
uint8_t  bleMac[6];
uint8_t  blePayload[31];
uint8_t  blePayloadLen = 0;
uint8_t  bleVariant = 0;
esp_ble_adv_params_t bleAdvParams;
volatile int bleAdvStartStatus = -1;

enum BleSpamMode : uint8_t {
  BLE_SPAM_SOUR_APPLE = 0, BLE_SPAM_SWIFT_PAIR, BLE_SPAM_SAMSUNG,
  BLE_SPAM_GOOGLE_PIXEL, BLE_SPAM_POPULAR_MIX, BLE_SPAM_OTHER,
  BLE_SPAM_MODE_COUNT
};
const char* const BLE_SPAM_NAMES[BLE_SPAM_MODE_COUNT] = {
  "Sour Apple", "Swift Pair", "Samsung", "Google Pixel", "Popular Mix",
  "Other..."
};
uint8_t bleSpamMode = BLE_SPAM_SOUR_APPLE;

// "Other" submenu: one profile per brand plus a mixed cycle.
enum BleOtherProfile : uint8_t {
  BLE_OTHER_VIVO = 0, BLE_OTHER_OPPO, BLE_OTHER_REALME, BLE_OTHER_ONEPLUS,
  BLE_OTHER_XIAOMI, BLE_OTHER_HUAWEI, BLE_OTHER_SONY, BLE_OTHER_JBL,
  BLE_OTHER_MIX, BLE_OTHER_POPULAR, BLE_OTHER_COUNT
};
const char* const BLE_OTHER_NAMES[BLE_OTHER_COUNT] = {
  "Vivo", "Oppo", "Realme", "OnePlus", "Xiaomi/Redmi",
  "Huawei/Honor", "Sony", "JBL/Harman", "All Brands Mix", "Popular Mix"
};
bool    bleSpamOtherMenu = false;
uint8_t bleOtherProfile = BLE_OTHER_VIVO;
uint8_t bleOtherSel = 0, bleOtherTop = 0;
uint8_t bleSpamTop = 0;

// --- BLE Spam Detector ------------------------------------------------------
struct BleHit {
  uint8_t mac[6];
  uint8_t kind;
  int8_t  rssi;
};
BleHit bleHits[BLE_HIT_MAX];
volatile uint8_t  bleHitCount = 0;
volatile uint8_t  bleHitHead  = 0;
volatile uint32_t bleCntApple = 0, bleCntSwift = 0, bleCntFast = 0;
volatile uint32_t bleCntOther = 0, bleScanTotal = 0, bleAlarmUntil = 0;
portMUX_TYPE bleMux = portMUX_INITIALIZER_UNLOCKED;

// --- BLE Scanner ------------------------------------------------------------
struct BleDeviceInfo {
  uint8_t mac[6];
  char    name[20];
  int8_t  rssi;
  uint8_t addrType;      // 0 public, 1 random (for GATT connect)
};
BleDeviceInfo bleDevList[BLE_DEV_MAX];
volatile uint8_t bleDevCount = 0;
portMUX_TYPE bleDevMux = portMUX_INITIALIZER_UNLOCKED;

// --- BLE Tracker Radar ------------------------------------------------------
uint8_t  trackerMac[6];
char     trackerName[20];
int8_t   trackerRssi = -127;
int16_t  trackerMin = -127, trackerMax = -127;
uint32_t trackerFrames = 0;

// --- BLE Vendor & Traffic Monitor -------------------------------------------
constexpr uint8_t BLE_BRAND_COUNT = 40;   // 0 = Other, 1..39 vendors
volatile uint32_t bleVendTotal = 0, bleVendApple = 0, bleVendMs = 0;
volatile uint32_t bleVendGoogle = 0, bleVendSamsung = 0, bleVendOther = 0;
volatile uint32_t bleVendPktAcc = 0;
volatile uint32_t bleBrandHits[BLE_BRAND_COUNT];
uint16_t bleVendPps = 0;
uint32_t bleVendTick = 0;

// --- BLE GATT Explorer ------------------------------------------------------
constexpr uint8_t GATT_MAX = 24;
struct GattItem {
  uint8_t  isChar;       // 0 service, 1 characteristic
  uint8_t  props;        // ESP_GATT_CHAR_PROP_BIT_*
  uint16_t uuid16;       // 0 when the UUID is 128-bit
  char     text[22];     // short name or UUID text
};
GattItem gattItems[GATT_MAX];
BLERemoteCharacteristic* gattChars[GATT_MAX];
uint8_t  gattItemCount = 0;
uint8_t  gattSel = 0, gattTop = 0;
bool     gattPending = false;
uint32_t gattPendingAt = 0;
uint8_t  gattPendingMac[6];
uint8_t  gattPendingType = 0;
char     gattDevName[20];
char     gattValue[24];
uint8_t  gattBattery = 0;
bool     gattHasBattery = false;
bool     gattDirty = false;
int8_t   gattNotifyIdx = -1;
BLEClient* gattClient = nullptr;

// --- Wi-Fi clients / BLE beacons --------------------------------------------
uint16_t wtChanMask = 0x1FFF;          // bit (ch-1): channels 1..13
uint8_t  wtChanCursor = 0;             // channel-select cursor 0..12
uint8_t  wtChanPurpose = 0;            // 0 analyzer, 1 jammer

struct ClientInfo {
  uint8_t mac[6];
  char    name[20];                    // hostname / NetBIOS / mDNS
  char    vendor[12];                  // OUI brand
  int8_t  rssi;
  uint8_t used;
};
ClientInfo clientList[CLIENT_MAX];
uint8_t  clientCount = 0;
uint16_t clientSelMask = 0;
bool     clientAll = false;
uint8_t  clientsBssid[6];
uint8_t  clientsChannel = 1;
char     clientsSsid[33];
uint32_t clientsSent = 0, clientsErrors = 0, clientsLastTx = 0;
int8_t   clientsRssiNow = -127;
portMUX_TYPE clientMux = portMUX_INITIALIZER_UNLOCKED;

struct BeaconInfo {
  uint8_t mac[6];
  uint8_t kind;                        // 0 iBeacon 1 Eddy 2 BTHome/ATC
  char    line1[24];
  char    line2[24];
  int8_t  rssi;
};
BeaconInfo beaconList[BEACON_MAX];
volatile uint8_t beaconCount = 0, beaconHead = 0;
volatile uint32_t beaconTotal = 0, beaconIbeacon = 0, beaconEddy = 0,
                   beaconSensor = 0;
portMUX_TYPE beaconMux = portMUX_INITIALIZER_UNLOCKED;

// --- timers / misc ----------------------------------------------------------
uint32_t wtUiTick = 0, wtHopTick = 0, wtRngState = 0x13579BDF;
WebServer webServer(80);
bool webServerStarted = false;

// ===========================================================================
// Function prototypes (ctags may be a stub, so declare everything explicitly)
// ===========================================================================
// utilities
void copyText(char* dst, size_t size, const char* src);
bool timeReached(uint32_t deadline);
void listWindow(uint8_t count, uint8_t sel, uint8_t rows, uint8_t* top);
uint32_t wtRandom();
void randomMac(uint8_t* mac);
void sanitizeText(char* text);
String translitUtf8ToAscii(const String& text);
void macToText(const uint8_t* mac, char* out, size_t size, bool compact);
const char* authShort(uint8_t auth);
void loadKeepAliveConfig();
void saveKeepAliveConfig();
void toggleKeepAliveSetting();
void powerbankKeepAliveService();

// menu_ui
void initDisplay();
void showBootAnimation();
void beginFrame();
void drawHeader(const char* title);
void printCentered(const char* text, int16_t y, uint8_t size);
void printFooter(const char* text);
void drawRow(int16_t y, const char* text, bool selected);
void drawRowTight(int16_t y, const char* text, bool selected);
void drawUi();
void drawHomeScreen();
void drawSettingsScreen();
void drawMessageScreen();
void drawBadAppleScreen();
void startBadApple();
int  homeBadaFeed(char key);
void enterAboutScreen();
void startSonic(UiMode returnMode, bool withRing, bool withQMark = true);
void sonicToggleTitle();
bool sonicTitleIsOn();
void drawSonicScreen();
void handleSonicKey(char key);
void startNoneEffect();
void drawNoneEffectScreen();
void handleNoneKey(char key);
void startQuestionScreen();
void drawQuestionScreen();
void startUsbEgg(UiMode returnMode, bool rotating, bool toggleHomeTitle);
void drawUsbEggScreen();
void handleUsbEggKey(char key);
void enterFlashMode();
void rebootFromSettings();
void showMessage(const char* title, const char* line1, const char* line2,
                 UiMode returnMode, uint16_t durationMs);
void setMode(UiMode newMode);
void handleKey(char key);
bool digitNavEvent(char key, uint8_t count, uint8_t* index,
                   DigitNavState* nav, uint32_t now);
void openHomeItem();
void handleHomeKey(char key);
void enterSettingsMenu();
void leaveSettings();
void handleSettingsKey(char key);
void handleGlobalSettingsKey();
void pauseActiveModeForSettings();
void resumePreviousModeFromSettings();
void handleWifiMenuKey(char key);
void handleBleMenuKey(char key);

// subghz
void loadSettings();
void saveSlotToNvs(uint8_t slot);
uint8_t countSavedSlots();
bool isSavedCodeValid(const SavedCode &code);
bool initRadio();
void tuneToFrequency(uint8_t index);
void startReceiver();
void stopReceiver();
void enterRxMode();
void enterRssiMode();
void enterFrequencyMode();
void goHome();
void goMain();
void changeFrequency(uint8_t index);
void sendSavedSlot(uint8_t slot);
void drawMainScreen();
void drawRxScreen();
void drawSaveScreen();
void drawRssiScreen();
void drawFrequencyScreen();
void drawTxScreen();
void handleMainKey(char key);
void handleRxKey(char key);
void handleSaveKey(char key);
void handleFrequencyKey(char key);
void serviceRx();
void serviceRssi();
void serviceMessage();

// wifi_tools
void sniffClear();
uint8_t sniffCopy(SniffEntry* dst, uint8_t maxCount);
void sniffAdd(const uint8_t* mac, const char* text, int8_t rssi, uint8_t channel);
void copyLastDeauth(uint8_t* mac, uint8_t* channel, uint8_t* reason);
void wifiSnifferCb(void* buf, wifi_promiscuous_pkt_type_t type);
bool wifiStart();
void wirelessRadioOff();
void sortApList();
void buildChannelScores();
void wifiStartScan();
bool wifiPollScan();
bool wtToolHasScanChooser(uint8_t tool);
void drawScanModeScreen();
void handleScanModeKey(char key);
void wtApplyScanModeChoice();
void serviceAutoFastScan();
bool wifiSetChannel(uint8_t channel);
void wifiHopChannel();
bool wifiStartSniff(uint8_t kind, uint32_t filterMask);
int buildBeaconFrame(const char* ssid, const uint8_t* bssid, uint8_t channel);
esp_err_t sendRawFrame(const uint8_t* frame, int len);
int buildMgmtBroadcast(uint8_t* f, const uint8_t* bssid, uint8_t fc0,
                       uint16_t reason);
void sendAttackFrame(const uint8_t* bssid, uint8_t channel, uint8_t fc0);
void sendDeauthFrame(const uint8_t* bssid, uint8_t channel);
void sendDisassocFrame(const uint8_t* bssid, uint8_t channel);
void makeRandomSsid(char* out, size_t size);
void beaconSpamBuildFinite();
void drawWifiMenuScreen();
void drawApScanScreen();
void drawChannelAnalyzerScreen();
void drawRadarScreen();
void drawHiddenScreen();
void drawProbeScreen();
void drawPacketScreen();
void drawDeauthDetectorScreen();
void drawDeauthAttackScreen();
void drawJammerScreen();
void drawBeaconSpamScreen();
void drawWirelessToolScreen();
void resetWirelessCounters();
void enterWifiMenu();
void enterBleMenu();
void runWirelessTool(uint8_t tool);
void wirelessExitToolToMenu();
void radarStartOn(uint8_t index);
void deauthAttackStart();
void jammerStart();
void beaconSpamStart();
void handleApScanKey(char key);
void handleChannelAnalyzerKey(char key);
void handleRadarKey(char key);
void handleSniffListKey(char key);
void handlePacketKey(char key);
void handleDeauthDetectorKey(char key);
void handleDeauthAttackKey(char key);
void handleJammerKey(char key);
void handleBeaconSpamKey(char key);
void handleWirelessToolKey(char key);
void serviceApScan();
void serviceChannelAnalyzer();
void serviceRadar();
void serviceSniffer();
void servicePacket();
void serviceDeauth();
void serviceDeauthAttack();
void serviceJammer();
void serviceBeaconSpam();
void serviceWireless();

// ble_tools
bool bleStart();
void bleStopAdvertising();
void bleShutdown();
void bleRandomAddress(uint8_t* mac);
void bleBuildSourApple(uint8_t variant);
void bleBuildSwiftPair(uint8_t variant);
void bleBuildFastPair(uint8_t variant);
void bleBuildPixelBuds(uint8_t variant);
void bleBuildSamsung(uint8_t variant);
void bleBuildOther(uint8_t profile, uint8_t variant);
void bleBuildRandom();
void bleAdvertiseOnce();
void bleJammerStart();
void bleSpamStart();
uint8_t bleClassifyPayload(const uint8_t* p, size_t len);
uint8_t bleClassifyVendor(const uint8_t* p, size_t len);
void bleDetectorReset();
void bleDetectorStart();
void bleScannerReset();
void bleScannerStart();
void bleTrackerStart();
void trackerLockOn(uint8_t index);
void trackerStep(int8_t dir);
void serviceBleScanner();
void serviceBleJammer();
void serviceBleSpam();
void serviceBleDetector();
void serviceBleTracker();
void bleVendorReset();
void bleVendorStart();
void serviceBleVendor();
void drawBleMenuScreen();
void drawBleJammerScreen();
void drawBleSpamScreen();
void drawBleDetectorScreen();
void drawBleScannerScreen();
void drawBleTrackerScreen();
void drawBleVendorScreen();
void handleBleJammerKey(char key);
void handleBleSpamKey(char key);
void handleBleDetectorKey(char key);
void handleBleScannerKey(char key);
void handleBleTrackerKey(char key);
void handleBleVendorKey(char key);

// led_control
void ledLoad();
void ledSave();
bool ledActive();
void ledService();
void enterLedMenu();
void drawLedMenuScreen();
void handleLedMenuKey(char key);

// text_browser
void enterBrowserMenu();
void browserShutdown();
void drawBrowserMenuScreen();
void drawBrowserPageScreen();
void drawBrowserWifiScreen();
void drawBrowserWifiFailScreen();
void drawBrowserNoWifiScreen();
void drawBrowserSettingsScreen();
void handleBrowserMenuKey(char key);
void handleBrowserPageKey(char key);
void handleBrowserWifiKey(char key);
void handleBrowserWifiFailKey(char key);
void handleBrowserNoWifiKey(char key);
void handleBrowserSettingsKey(char key);
void browserLoadUrl(const char* url);
void browserService();
void browserSubmitUrl(const char* url);
void browserSearch(const char* query);
void browserWifiPassword(const char* pass);
void kbdOpen(const char* title, const char* initial, uint8_t purpose,
             uint8_t maxLen);
bool kbdActive();
void kbdHandleKey(char key);
void drawKeyboardScreen();

// usb_modem
void enterUsbModemMenu();
void usbModemService();
void usbModemShutdown();
void usbModemMacRandom();
void usbModemMacManual(const char* value);
void usbModemWifiPassword(const char* pass);
void drawUsbModemMenuScreen();
void handleUsbModemMenuKey(char key);
void drawUsbModemStatusScreen();
void handleUsbModemStatusKey(char key);
void drawUsbModemWifiScreen();
void handleUsbModemWifiKey(char key);
void drawUsbModemWifiFailScreen();
void handleUsbModemWifiFailKey(char key);
void drawUsbModemWifiConnectScreen();
void handleUsbModemWifiConnectKey(char key);

// config
const char* wtName(uint8_t tool);

// wifi: channel selection / clients
void drawChannelSelectScreen();
void handleChannelSelectKey(char key);
bool chanMaskHas(uint8_t channel);
uint8_t chanMaskCount();
uint8_t chanMaskNext(uint8_t from);
void clientsReset();
void clientsStart(uint8_t apIndex);
void deauthClientsStart();
void drawClientsScreen();
void handleClientsKey(char key);
void serviceClients();
void serviceClientsTx();
void clientTouch(const uint8_t* mac, int8_t rssi, const char* name);
void clientParseNames(const uint8_t* p, int len, uint8_t subtype);
void clientsSniffFrame(const uint8_t* p, int len, uint8_t ftype,
                       uint8_t subtype);
const char* ouiVendor(const uint8_t* mac);

// ble: gatt explorer / beacon reader
void bleGattStart();
void bleGattConnect(uint8_t index);
void drawBleGattScreen();
void handleBleGattKey(char key);
void serviceBleGatt();
void bleBeaconStart();
void bleBeaconReset();
void beaconParsePayload(const uint8_t* p, size_t len, const uint8_t* mac,
                        int8_t rssi);
void drawBleBeaconScreen();
void handleBleBeaconKey(char key);
void serviceBleBeacon();
const char* bleBrandName(uint8_t brand);
uint8_t bleBrandOfCid(uint16_t cid);
void bleGattDisconnect();

#ifdef WT_RAW_SELFTEST
void rawTxSelfTest();
void stPollSerialKeys();
void stBrowserTest();
void stEggModelTest();
#endif

// ===========================================================================
// Shared utilities
// ===========================================================================
void copyText(char* dst, size_t size, const char* src) {
  if (size == 0) return;
  strncpy(dst, src, size - 1);
  dst[size - 1] = '\0';
}

bool timeReached(uint32_t deadline) {
  return (int32_t)(millis() - deadline) >= 0;
}

void listWindow(uint8_t count, uint8_t sel, uint8_t rows, uint8_t* top) {
  if (count <= rows) { *top = 0; return; }
  int t = (int)(*top);
  if ((int)sel < t) t = (int)sel;
  if ((int)sel >= t + (int)rows) t = (int)sel - (int)rows + 1;
  if (t < 0) t = 0;
  if (t > (int)count - (int)rows) t = (int)count - (int)rows;
  *top = (uint8_t)t;
}

uint32_t wtRandom() {
  uint32_t x = wtRngState;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  if (x == 0) x = 0x2545F491u;
  wtRngState = x;
  return x;
}

void randomMac(uint8_t* mac) {
  uint32_t a = wtRandom();
  uint32_t b = wtRandom();
  mac[0] = (uint8_t)((a & 0xFE) | 0x02);   // locally administered unicast
  mac[1] = (uint8_t)(a >> 8);
  mac[2] = (uint8_t)(a >> 16);
  mac[3] = (uint8_t)(a >> 24);
  mac[4] = (uint8_t)(b);
  mac[5] = (uint8_t)(b >> 8);
}

void sanitizeText(char* text) {
  for (; *text != '\0'; text++) {
    uint8_t c = (uint8_t)(*text);
    if (c < 32 || c > 126) *text = '.';
  }
}

// Lightweight UTF-8 -> ASCII transliteration for Russian SSIDs and BLE names.
// "Дом" -> "Dom", "Роутер" -> "Router", "Теле2" -> "Tele2"; any other
// non-ASCII code point becomes '?'. ASCII text passes through unchanged.
String translitUtf8ToAscii(const String& text) {
  static const char* const RU[32] = {
    "A", "B", "V", "G", "D", "E", "Zh", "Z", "I", "Y", "K", "L", "M",
    "N", "O", "P", "R", "S", "T", "U", "F", "Kh", "Ts", "Ch", "Sh",
    "Shch", "", "Y", "", "E", "Yu", "Ya"
  };

  String out;
  out.reserve(text.length() + 8);

  size_t i = 0;
  while (i < text.length()) {
    uint8_t c = (uint8_t)text[i];
    if (c < 0x80) {
      out += (char)c;
      i++;
      continue;
    }

    uint16_t cp = 0;
    uint8_t need = 0;
    if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; need = 2; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; need = 3; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; need = 4; }
    else { out += '?'; i++; continue; }

    bool valid = (i + need <= text.length());
    for (uint8_t k = 1; valid && k < need; k++) {
      uint8_t cc = (uint8_t)text[i + k];
      if ((cc & 0xC0) != 0x80) { valid = false; break; }
      cp = (uint16_t)((cp << 6) | (cc & 0x3F));
    }
    if (!valid) { out += '?'; i++; continue; }
    i += need;

    const char* t = nullptr;
    bool upper = false;
    if (cp >= 0x410 && cp <= 0x42F) {
      t = RU[cp - 0x410];
      upper = true;
    } else if (cp == 0x401) {
      t = "Yo";
      upper = true;
    } else if (cp >= 0x430 && cp <= 0x44F) {
      t = RU[cp - 0x430];
    } else if (cp == 0x451) {
      t = "yo";
    }

    if (t == nullptr) {
      out += '?';
    } else {
      for (const char* p = t; *p; p++) {
        out += upper ? *p : (char)tolower((unsigned char)*p);
      }
    }
  }
  return out;
}

void macToText(const uint8_t* mac, char* out, size_t size, bool compact) {
  if (compact) {
    snprintf(out, size, "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  } else {
    snprintf(out, size, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  }
}

const char* authShort(uint8_t auth) {
  switch (auth) {
    case WIFI_AUTH_OPEN:            return "OP";
    case WIFI_AUTH_WEP:             return "WP";
    case WIFI_AUTH_WPA_PSK:         return "W1";
    case WIFI_AUTH_WPA2_PSK:        return "W2";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "W2";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "E2";
    case WIFI_AUTH_WPA3_PSK:        return "W3";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "W3";
    case WIFI_AUTH_WAPI_PSK:        return "WI";
    default:                        return "??";
  }
}

// ===========================================================================
// Powerbank keep-alive (NVS "kkos_cfg" / "pb_keep", default ON)
// ===========================================================================
void loadKeepAliveConfig() {
  cfgPrefs.begin(CFG_NAMESPACE, false);
  pbKeepAliveEnabled = cfgPrefs.getBool("pb_keep", true);
  cfgPrefs.end();
  Serial.printf("Powerbank keep-alive: %s\n", pbKeepAliveEnabled ? "ON" : "OFF");
}

void saveKeepAliveConfig() {
  cfgPrefs.begin(CFG_NAMESPACE, false);
  cfgPrefs.putBool("pb_keep", pbKeepAliveEnabled);
  cfgPrefs.end();
}

const char* wtName(uint8_t tool) {
  if (tool >= WT_COUNT) return "?";
  return WT_NAMES[tool];
}

void toggleKeepAliveSetting() {
  pbKeepAliveEnabled = !pbKeepAliveEnabled;
  saveKeepAliveConfig();
  Serial.printf("Powerbank keep-alive -> %s (saved)\n",
                pbKeepAliveEnabled ? "ON" : "OFF");
  uiDirty = true;
}

// Non-blocking: 180 ms white pulse on GPIO 48 every 18 s.
void powerbankKeepAliveService() {
  static uint32_t nextPulse = 0;
  static uint32_t pulseOff = 0;
  static bool pulseActive = false;
  uint32_t now = millis();

  // An active LED Control mode owns the RGB LED and overrides the pulse.
  if (ledActive()) {
    if (pulseActive) {
      neopixelWrite(PIN_RGB_LED, 0, 0, 0);
      pulseActive = false;
    }
    nextPulse = 0;
    return;
  }

  if (!pbKeepAliveEnabled) {
    if (pulseActive) {
      neopixelWrite(PIN_RGB_LED, 0, 0, 0);
      pulseActive = false;
    }
    nextPulse = now;
    return;
  }

  if (pulseActive) {
    if ((int32_t)(now - pulseOff) >= 0) {
      neopixelWrite(PIN_RGB_LED, 0, 0, 0);
      pulseActive = false;
      nextPulse = now + KEEPALIVE_INTERVAL_MS;
    }
    return;
  }

  if (nextPulse == 0) nextPulse = now + KEEPALIVE_INTERVAL_MS;
  if ((int32_t)(now - nextPulse) >= 0) {
    neopixelWrite(PIN_RGB_LED, 255, 255, 255);
    pulseActive = true;
    pulseOff = now + KEEPALIVE_PULSE_MS;
#ifdef WT_RAW_SELFTEST
    Serial.printf("PB pulse: gpio%d whitepulse 180ms t=%lu\n",
                  (int)PIN_RGB_LED, (unsigned long)now);
#endif
  }
}

// ===========================================================================
// setup / loop
// ===========================================================================
void setup() {
  Serial.begin(115200);
  delay(200);

  Serial.println();
  Serial.println("ESP32-S3 KKOS (CC1101 + OLED + WiFi/BLE tools)");
  Serial.printf("Firmware: KKOS %s %s\n", KKOS_VERSION, KKOS_CODENAME);
#ifdef WT_RAW_TX
  Serial.println("RAW TX: sanity-check override ENABLED");
#else
  Serial.println("RAW TX: override DISABLED (build without WT_RAW_TX)");
#endif

  loadSettings();
  loadKeepAliveConfig();
  ledLoad();

  initDisplay();
  showBootAnimation();

  cc1101Ok = initRadio();

#ifdef WT_RAW_SELFTEST
  rawTxSelfTest();
#endif

  if (!cc1101Ok) {
    showMessage("CC1101 ERROR", "Check SPI wiring", "and 3.3V supply",
                MODE_HOME, 2500);
  } else {
    goHome();
  }
}

// Rendering policy lives in menu_ui.ino: static screens are event driven,
// live monitors are clocked at 20-30 fps.
void uiRenderService();

void loop() {
#ifdef WT_RAW_SELFTEST
  stPollSerialKeys();
#endif

  // 1) Input first: a key press never waits for the display.
  // handleKey() owns the global 'D' shortcut so the home screen can also use
  // D as part of the B-A-D-A sequence.
  char key = keypad.getKey();
  if (key != NO_KEY) handleKey(key);

  // 2) Data collection on every pass; services never block on drawing.
  switch (mode) {
    case MODE_RX:            serviceRx();       break;
    case MODE_RSSI:          serviceRssi();     break;
    case MODE_MESSAGE:       serviceMessage();  break;
    case MODE_WIRELESS_TOOL: serviceWireless(); break;
    default: break;
  }

  ledService();
  powerbankKeepAliveService();
  browserService();
  usbModemService();

  // 3) Painting: static screens only on change, live screens on a fixed clock.
  uiRenderService();

  // 1 ms breather: keeps the idle task fed without hurting 20-30 fps.
  delay(1);
}
