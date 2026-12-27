/*
  usb_modem.ino - KKOS USB Modem v1.10 (USB)
  ----------------------------------------------------------------------------
  Native USB-OTG (GPIO 19/20) network interface (RNDIS or CDC-NCM) with a
  local DHCP/ARP gateway 192.168.7.1/24 and lwIP raw-PCB NAT to Wi-Fi STA.
  Optional DPI bypass (Split / SNI / Host-case) for HTTP/HTTPS (80/443).
  Bridge/fragmentation buffers and the NAT message pool live in PSRAM and are
  freed on exit; RX/NAT work runs in a nonblocking "umbridge" FreeRTOS task.
  Stored MAC (NVS kkos_cfg/um_mac) is applied to USB and Wi-Fi STA.
  Every module symbol uses um_ / USB_MODEM_ / UsbModem prefixes; only the
  TinyUSB-mandated callback names keep their stock spelling.
*/

#include "USB.h"

#if defined(CONFIG_TINYUSB_ENABLED) && CONFIG_TINYUSB_ENABLED

#include <WiFi.h>
#include <esp_wifi.h>
#include <Preferences.h>
#include <esp32-hal-psram.h>
#include <string.h>

extern "C" {
#include "class/net/net_device.h"
#include "device/usbd_pvt.h"
}
#include "lwip/raw.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "lwip/netif.h"
#include "lwip/ip_addr.h"
#include "lwip/ip4_addr.h"
#include "lwip/opt.h"

extern "C" {
#include "hal/usb_serial_jtag_ll.h"
#include "soc/usb_serial_jtag_reg.h"
#include "soc/usb_wrap_reg.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/usb_periph.h"
#include "soc/periph_defs.h"
#include "driver/periph_ctrl.h"
}

// ---------------------------------------------------------------------------
// Constants and module state
// ---------------------------------------------------------------------------
#define USB_MODEM_CFG_NS            "kkos_cfg"
#define USB_MODEM_KEY_DPI           "um_dpi_mode"
#define USB_MODEM_KEY_PROTO         "um_usb_proto"
#define USB_MODEM_KEY_MAC           "um_mac"
#define USB_MODEM_MENU_COUNT        6
#define USB_MODEM_NAT_MSG_SLOTS     8
// Host-order IPv4 helpers: values match big-endian IP header reads (um_GetBe32).
#define USB_MODEM_IP4(a,b,c,d)      (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | \
                                     ((uint32_t)(c) << 8) | (uint32_t)(d))
#define USB_MODEM_MTU               1514
#define USB_MODEM_RING_SLOTS        16
#define USB_MODEM_RING_MASK         (USB_MODEM_RING_SLOTS - 1)
#define USB_MODEM_MAX_FLOWS         32
#define USB_MODEM_DPI_MAX_SEGS      13
#define USB_MODEM_DPI_SMALL_SEGS    12
#define USB_MODEM_USB_RX_SIZE       3200
#define USB_MODEM_USB_TX_SIZE       3200
#define USB_MODEM_SCRATCH_SIZE      1604
#define USB_MODEM_PORT_MIN          40000
#define USB_MODEM_PORT_MAX          60000
#define USB_MODEM_NTH16_SIG         0x484D434EUL
#define USB_MODEM_NDP16_SIG         0x304D434EUL
#define USB_MODEM_NDP32_SIG         0x314D434EUL
#define USB_MODEM_NCM_IN_MAX        3200
#define USB_MODEM_NCM_OUT_MAX       3200
#define USB_MODEM_TCP_IDLE_MS       120000UL
#define USB_MODEM_DGRAM_IDLE_MS     30000UL
#define USB_MODEM_NOTICE_MS         2200UL
#define USB_MODEM_WIFI_AP_MAX       16
#define USB_MODEM_WIFI_JOIN_MS      10000UL
#define USB_MODEM_WIFI_IP_MS        5000UL
#define USB_MODEM_WIFI_SCAN_MS      12000UL
#define USB_MODEM_STATUS_FRAME_MS   500UL
#define USB_MODEM_PROTO_RNDIS_DEV   0x8211

#define USB_MODEM_IP_GW             USB_MODEM_IP4(192, 168, 7, 1)
#define USB_MODEM_IP_HOST           USB_MODEM_IP4(192, 168, 7, 2)
#define USB_MODEM_IP_NET            USB_MODEM_IP4(192, 168, 7, 0)
#define USB_MODEM_IP_MASK           USB_MODEM_IP4(255, 255, 255, 0)
#define USB_MODEM_IP_BCAST          USB_MODEM_IP4(255, 255, 255, 255)
#define USB_MODEM_IP_SUBNET_BCAST   USB_MODEM_IP4(192, 168, 7, 255)
#define USB_MODEM_IP_DNS_FALLBACK   USB_MODEM_IP4(8, 8, 8, 8)

enum UsbModemDpiMode : uint8_t {
  USB_MODEM_DPI_OFF = 0,
  USB_MODEM_DPI_SPLIT = 1,
  USB_MODEM_DPI_SNI = 2
};

enum UsbModemProto : uint8_t {
  USB_MODEM_PROTO_RNDIS = 0,
  USB_MODEM_PROTO_NCM = 1
};

enum UsbModemNcmReportState : uint8_t {
  USB_MODEM_NCM_REPORT_IDLE = 0,
  USB_MODEM_NCM_REPORT_SPEED = 1,
  USB_MODEM_NCM_REPORT_CONNECTED = 2
};

struct UsbModemRingSlot {
  uint16_t len;
  uint16_t pad;
  uint8_t data[USB_MODEM_MTU];
};

struct UsbModemRing {
  UsbModemRingSlot* slots;
  volatile uint8_t head;
  volatile uint8_t tail;
};

struct UsbModemFlow {
  uint8_t state;
  uint8_t proto;
  uint8_t dpiDone;
  uint8_t pad;
  uint32_t lanIp;
  uint32_t remoteIp;
  uint16_t lanPort;
  uint16_t remotePort;
  uint16_t extPort;
  uint16_t pad2;
  uint32_t lastMs;
};

struct UsbModemNatMsg {
  uint16_t len;
  uint16_t pad;
  uint8_t frame[USB_MODEM_MTU];
  volatile uint8_t used;
  uint8_t pad2[3];
};

static const uint8_t UM_DEFAULT_MAC[6] = {0x02, 0x4B, 0x4B, 0x4F, 0x53, 0x00};

static UsbModemDpiMode um_DpiMode = USB_MODEM_DPI_OFF;
static uint8_t um_UsbProto = USB_MODEM_PROTO_RNDIS;
static uint8_t um_Mac[6] = {0x02, 0x4B, 0x4B, 0x4F, 0x53, 0x00};
static volatile bool um_Running = false;
static bool um_SessionActive = false;
static bool um_UsbStarted = false;
static bool um_UsbClassOpen = false;
static bool um_TxCanXmit = false;
static bool um_NotifOpened = false;
static bool um_OutOpened = false;
static bool um_InOpened = false;
static bool um_RxOutBusy = false;
static bool um_NcmAltActive = false;
static bool um_NcmTransferring = false;
static uint8_t um_NcmDataAlt = 0;
static uint16_t um_NcmSeq = 0;
static uint16_t um_NcmNtbInSize = USB_MODEM_NCM_IN_MAX;
static uint8_t um_NcmReportState = USB_MODEM_NCM_REPORT_IDLE;
static bool um_NcmReportPending = false;
static uint32_t um_RndisPacketFilter = 0;
static uint16_t um_RndisRespLen = 0;
static bool um_RndisTxPending = false;

static uint32_t um_RxPackets = 0;
static uint32_t um_TxPackets = 0;
static uint64_t um_RxBytes = 0;
static uint64_t um_TxBytes = 0;
static uint32_t um_RxDrops = 0;
static uint32_t um_TxDrops = 0;
static uint32_t um_NatDrops = 0;

static uint8_t um_HostMac[6] = {0};
static uint8_t um_HostIp[4] = {192, 168, 7, 2};
static bool um_HostMacValid = false;

// PSRAM bridge / fragmentation buffers / NAT message pool (freed on stop/exit)
static UsbModemRing um_RxRing = {nullptr, 0, 0};
static UsbModemRing um_TxRing = {nullptr, 0, 0};
static uint8_t* um_UsbRxBuf = nullptr;
static uint8_t* um_UsbTxBuf = nullptr;
static UsbModemFlow* um_Flows = nullptr;
static uint8_t* um_PktScratch = nullptr;
static uint8_t* um_NatScratch = nullptr;
static uint8_t* um_NatPayload = nullptr;
static uint8_t* um_InScratch = nullptr;
static UsbModemNatMsg* um_NatMsgs = nullptr;

static portMUX_TYPE um_RingMux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE um_FlowMux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE um_NatMsgMux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t um_BridgeTask = nullptr;
static volatile bool um_BridgeStopReq = false;
static volatile bool um_BridgeAlive = false;

// Nonblocking modem / USB lifecycle state machine.
enum UmUsbPhase : uint8_t {
  UM_USB_IDLE = 0,
  UM_USB_OTG_WAIT,        // JTAG detached; waiting 500 ms before PHY switch
  UM_USB_UP,              // OTG connected and enumerating
  UM_USB_DETACH_WAIT,     // tud_disconnect(); waiting 120 ms
  UM_USB_JTAG_PINS_WAIT,  // D+/D- low; waiting 200 ms
  UM_USB_JTAG_ROUTE_WAIT, // JTAG regs restored; waiting 80 ms
  UM_USB_JTAG_SETTLE      // pad enabled; waiting 500 ms before IDLE
};
static uint8_t um_UsbPhase = UM_USB_IDLE;
static uint32_t um_UsbPhaseAt = 0;
static bool um_UsbReenumLog = false;
static bool um_ReenumActive = false;
static bool um_Starting = false;
static bool um_Stopping = false;
static bool um_StopNoticePending = false;
static bool um_NatStartPosted = false;
static bool um_NatStopPosted = false;
static volatile uint32_t um_NatInFlight = 0;
static uint32_t um_StartAcceptedMs = 0;

static bool um_NatReady = false;
static bool um_NatStarted = false;
static volatile bool um_NatStartDone = false;
static volatile bool um_NatStopDone = false;
static struct raw_pcb* um_RawTcp = nullptr;
static struct raw_pcb* um_RawUdp = nullptr;
static struct raw_pcb* um_RawIcmp = nullptr;
static uint16_t um_NextPort = USB_MODEM_PORT_MIN;

static bool um_WifiConnecting = false;
static uint32_t um_WifiConnectMs = 0;
static char um_WifiPendingSsid[33] = {0};
static uint32_t um_WifiRetryAtMs = 0;

// Async Wi-Fi scan / join state (never blocks loop or TinyUSB).
static bool um_ScanActive = false;
static uint32_t um_ScanStartMs = 0;
static bool um_WifiJoinActive = false;
static uint8_t um_WifiJoinPhase = 0;    // 0 join, 1 waiting for IP
static uint32_t um_WifiJoinStartMs = 0;
static uint32_t um_WifiJoinPhaseMs = 0;
static char um_WifiPendingPass[65] = {0};

// UI state
static uint8_t um_MenuIndex = 0;
static uint8_t um_MenuTop = 0;
static DigitNavState um_MenuDigitNav = {0, 0};
static uint8_t um_ApCount = 0;
static uint8_t um_WifiIndex = 0;
static uint8_t um_WifiTop = 0;
static bool um_WifiEncrypted = false;
static uint8_t um_WifiFailSel = 0;
static char um_ApName[USB_MODEM_WIFI_AP_MAX][33];
static char um_ApOrig[USB_MODEM_WIFI_AP_MAX][33];
static int8_t um_ApRssi[USB_MODEM_WIFI_AP_MAX];
static uint8_t um_ApEnc[USB_MODEM_WIFI_AP_MAX];
static char um_WifiSsid[33] = {0};
static char um_Notice[24] = {0};
static uint32_t um_NoticeUntil = 0;
static uint32_t um_LastCleanupMs = 0;

#ifdef WT_RAW_SELFTEST
#define USB_MODEM_ST_AUTOSTOP_MS 3500UL
static uint32_t um_StStartMs = 0;
static bool um_StRunActive = false;
static bool um_StAutoStop = false;
static bool um_StNeedConsoleRestore = false;
static bool um_StRestorePending = false;
static uint32_t um_StRestoreAtMs = 0;
static void um_StLogState(const char* tag);
static void um_StRestoreUsbConsole();
#endif

static void um_CleanupFlows();
static void um_BridgeTaskFn(void* arg);
static bool um_BridgeStart();
static void um_BridgeStop();
static bool um_ApplyMacToUsb();
static bool um_ApplyMacToSta();
static bool um_ParseMacText(const char* text, uint8_t out[6]);
static void um_LoadConfig();
static void um_ServiceWifiScan();
static void um_ServiceWifiJoin();
static bool um_WifiConnectStart(const char* ssid, const char* pass);
static void um_ServiceWifiAsync();
static void um_ServiceUsbPhase();
static void um_ServiceNat();
static void um_ServiceStartStop();
static void um_WifiScanStart();
static bool um_UsbKickStart();
static void um_UsbKickStop(bool reenum);
static void um_BeginStop(bool notice);
static void um_FinishStop();

// ---------------------------------------------------------------------------
// Small LE/BE helpers and ring buffer
// ---------------------------------------------------------------------------
static uint16_t um_GetLe16(const uint8_t* p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t um_GetLe32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void um_PutLe16(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static void um_PutLe32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint16_t um_GetBe16(const uint8_t* p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}
static uint32_t um_GetBe32(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static void um_PutBe16(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}
static void um_PutBe32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static bool um_RingPush(UsbModemRing* r, const uint8_t* data, uint16_t len) {
  if (!r || !r->slots || !data || len == 0 || len > USB_MODEM_MTU) return false;
  bool ok = false;
  portENTER_CRITICAL(&um_RingMux);
  uint8_t next = (uint8_t)((r->head + 1) & USB_MODEM_RING_MASK);
  if (next != r->tail) {
    r->slots[r->head].len = len;
    memcpy(r->slots[r->head].data, data, len);
    r->head = next;
    ok = true;
  }
  portEXIT_CRITICAL(&um_RingMux);
  return ok;
}

static const UsbModemRingSlot* um_RingPeek(UsbModemRing* r, uint8_t* idx) {
  if (!r || !r->slots) return nullptr;
  if (r->tail == r->head) return nullptr;
  uint8_t t = r->tail;
  if (idx) *idx = t;
  return &r->slots[t];
}

static void um_RingConsume(UsbModemRing* r, uint8_t idx) {
  if (!r || !r->slots) return;
  portENTER_CRITICAL(&um_RingMux);
  if (r->tail == idx) r->tail = (uint8_t)((idx + 1) & USB_MODEM_RING_MASK);
  portEXIT_CRITICAL(&um_RingMux);
}

static void um_RingReset(UsbModemRing* r) {
  if (!r) return;
  portENTER_CRITICAL(&um_RingMux);
  r->head = 0;
  r->tail = 0;
  portEXIT_CRITICAL(&um_RingMux);
}

// Fixed PSRAM NAT message pool: no per-packet heap allocation, bounded
// in-flight count, packets dropped cleanly when the pool is exhausted.
static UsbModemNatMsg* um_NatMsgAlloc() {
  if (!um_NatMsgs) return nullptr;
  UsbModemNatMsg* msg = nullptr;
  portENTER_CRITICAL(&um_NatMsgMux);
  for (uint8_t i = 0; i < USB_MODEM_NAT_MSG_SLOTS; i++) {
    if (!um_NatMsgs[i].used) {
      um_NatMsgs[i].used = 1;
      um_NatInFlight++;
      msg = &um_NatMsgs[i];
      break;
    }
  }
  portEXIT_CRITICAL(&um_NatMsgMux);
  return msg;
}

static void um_NatMsgFree(UsbModemNatMsg* msg) {
  if (!msg || !um_NatMsgs) return;
  portENTER_CRITICAL(&um_NatMsgMux);
  msg->used = 0;
  if (um_NatInFlight > 0) um_NatInFlight--;
  portEXIT_CRITICAL(&um_NatMsgMux);
}

static void um_NatMsgPoolReset() {
  portENTER_CRITICAL(&um_NatMsgMux);
  if (um_NatMsgs) {
    for (uint8_t i = 0; i < USB_MODEM_NAT_MSG_SLOTS; i++) {
      um_NatMsgs[i].used = 0;
    }
  }
  um_NatInFlight = 0;
  portEXIT_CRITICAL(&um_NatMsgMux);
}

// ---------------------------------------------------------------------------
// USB descriptors, strings and custom TinyUSB class driver
// ---------------------------------------------------------------------------
static const uint8_t um_ConfigRndis[] = {
  TUD_CONFIG_DESCRIPTOR(1, 2, 0,
                        TUD_CONFIG_DESC_LEN + TUD_RNDIS_DESC_LEN, 0x80, 500),
  TUD_RNDIS_DESCRIPTOR(0, 0, 0x81, 8, 0x02, 0x82, 64)
};

static const uint8_t um_ConfigNcm[] = {
  TUD_CONFIG_DESCRIPTOR(1, 2, 0,
                        TUD_CONFIG_DESC_LEN + TUD_CDC_NCM_DESC_LEN, 0x80, 500),
  TUD_CDC_NCM_DESCRIPTOR(0, 0, 4, 0x81, 16, 0x02, 0x82, 64, USB_MODEM_MTU)
};

uint8_t tud_network_mac_address[6] = {0x02, 0x4B, 0x4B, 0x4F, 0x53, 0x00};

static char um_SerialStr[13] = "024B4B4F5300";
static const char* um_StringTable[] = {
  "KKAZILAEV", "KKOS USB Modem", "KKOS-USB-0190", um_SerialStr
};
static uint16_t um_StringBuf[40];

uint8_t const* tud_descriptor_configuration_cb(uint8_t index) {
  (void)index;
  return (um_UsbProto == USB_MODEM_PROTO_NCM) ? um_ConfigNcm : um_ConfigRndis;
}

uint16_t const* tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
  (void)langid;
  if (index == 0) {
    um_StringBuf[0] = (uint16_t)((TUSB_DESC_STRING << 8) | 4);
    um_StringBuf[1] = 0x0409;
    return um_StringBuf;
  }
  if (index < 1 || index > 4) return nullptr;
  const char* s = um_StringTable[index - 1];
  size_t n = strlen(s);
  if (n > 31) n = 31;
  um_StringBuf[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 + 2 * n));
  for (size_t i = 0; i < n; i++) {
    um_StringBuf[1 + i] = (uint16_t)(uint8_t)s[i];
  }
  return um_StringBuf;
}

static uint8_t um_NotifEp = 0;
static uint8_t um_OutEp = 0;
static uint8_t um_InEp = 0;
static CFG_TUSB_MEM_ALIGN uint8_t um_CtrlBuf[512];
static CFG_TUSB_MEM_ALIGN uint8_t um_RndisNotifyBuf[8] = {1, 0, 0, 0, 0, 0, 0, 0};
static CFG_TUSB_MEM_ALIGN uint8_t um_NcmSpeedPkt[16];
static CFG_TUSB_MEM_ALIGN uint8_t um_NcmConnPkt[8];
static CFG_TUSB_MEM_ALIGN uint8_t um_CtrlResp[32];

// Forward declarations of module functions used before definition
static void um_ArmRxOut();
static void um_RndisNotifyHost();
static void um_NcmKickReport();
static void um_NcmDataAltSet(uint8_t alt);
static void um_HandleRxFrame(const uint8_t* frame, uint16_t len);

static uint8_t const* um_SkipDesc(uint8_t const* p, uint8_t const* end) {
  if (!p || p + 2 > end) return end;
  uint8_t len = p[0];
  if (len < 2 || p + len > end) return end;
  return p + len;
}

static void um_ClassStateClear() {
  um_UsbClassOpen = false;
  um_TxCanXmit = false;
  um_NotifOpened = false;
  um_OutOpened = false;
  um_InOpened = false;
  um_RxOutBusy = false;
  um_NcmAltActive = false;
  um_NcmTransferring = false;
  um_NcmDataAlt = 0;
  um_NcmSeq = 0;
  um_NcmReportState = USB_MODEM_NCM_REPORT_IDLE;
  um_NcmReportPending = false;
  um_RndisTxPending = false;
  um_RndisRespLen = 0;
}

static void um_DriverInit() {
  um_ClassStateClear();
}

static void um_DriverReset(uint8_t rhport) {
  (void)rhport;
  um_ClassStateClear();
}

static uint16_t um_DriverOpen(uint8_t rhport, tusb_desc_interface_t const* itf_desc,
                              uint16_t max_len) {
  if (!itf_desc) return 0;
  um_ClassStateClear();

  uint8_t const* p = (uint8_t const*)itf_desc;
  uint8_t const* end = p + max_len;
  if (p + 9 > end) return 0;

  if (um_UsbProto == USB_MODEM_PROTO_RNDIS) {
    if (itf_desc->bInterfaceClass != TUD_RNDIS_ITF_CLASS ||
        itf_desc->bInterfaceSubClass != TUD_RNDIS_ITF_SUBCLASS ||
        itf_desc->bInterfaceProtocol != TUD_RNDIS_ITF_PROTOCOL) {
      return 0;
    }
    p = um_SkipDesc(p, end);                         // control interface
    while (p < end && tu_desc_type(p) == TUSB_DESC_CS_INTERFACE) p = um_SkipDesc(p, end);
    if (p >= end || tu_desc_type(p) != TUSB_DESC_ENDPOINT) return 0;
    tusb_desc_endpoint_t const* ep_notif = (tusb_desc_endpoint_t const*)p;
    if (!usbd_edpt_open(rhport, ep_notif)) return 0;
    um_NotifEp = ep_notif->bEndpointAddress;
    um_NotifOpened = true;
    p = um_SkipDesc(p, end);
    while (p < end && tu_desc_type(p) == TUSB_DESC_CS_INTERFACE) p = um_SkipDesc(p, end);
    if (p >= end || tu_desc_type(p) != TUSB_DESC_INTERFACE) return 0;
    p = um_SkipDesc(p, end);                         // data interface
    if (p >= end || tu_desc_type(p) != TUSB_DESC_ENDPOINT) return 0;
    uint8_t ep_out = 0, ep_in = 0;
    if (!usbd_open_edpt_pair(rhport, p, 2, TUSB_XFER_BULK, &ep_out, &ep_in)) return 0;
    um_OutEp = ep_out;
    um_InEp = ep_in;
    um_OutOpened = true;
    um_InOpened = true;
    p = um_SkipDesc(p, end);
    p = um_SkipDesc(p, end);
    um_UsbClassOpen = true;
    um_TxCanXmit = true;
    tud_network_init_cb();
    um_ArmRxOut();
    return (uint16_t)(p - (uint8_t const*)itf_desc);
  }

  // CDC-NCM: control interface + notification EP + data alt 0/1 + bulk pair
  if (itf_desc->bInterfaceClass != TUSB_CLASS_CDC ||
      itf_desc->bInterfaceSubClass != CDC_COMM_SUBCLASS_NETWORK_CONTROL_MODEL ||
      itf_desc->bInterfaceProtocol != 0) {
    return 0;
  }
  p = um_SkipDesc(p, end);                           // control interface
  while (p < end && tu_desc_type(p) == TUSB_DESC_CS_INTERFACE) p = um_SkipDesc(p, end);
  if (p >= end || tu_desc_type(p) != TUSB_DESC_ENDPOINT) return 0;
  tusb_desc_endpoint_t const* ep_notif = (tusb_desc_endpoint_t const*)p;
  if (!usbd_edpt_open(rhport, ep_notif)) return 0;
  um_NotifEp = ep_notif->bEndpointAddress;
  um_NotifOpened = true;
  p = um_SkipDesc(p, end);
  while (p < end && tu_desc_type(p) == TUSB_DESC_INTERFACE) {
    tusb_desc_interface_t const* ditf = (tusb_desc_interface_t const*)p;
    if (ditf->bAlternateSetting == 1) break;
    p = um_SkipDesc(p, end);
  }
  if (p >= end || tu_desc_type(p) != TUSB_DESC_INTERFACE) return 0;
  p = um_SkipDesc(p, end);                           // data interface alt 1
  if (p >= end || tu_desc_type(p) != TUSB_DESC_ENDPOINT) return 0;
  uint8_t ep_out = 0, ep_in = 0;
  if (!usbd_open_edpt_pair(rhport, p, 2, TUSB_XFER_BULK, &ep_out, &ep_in)) return 0;
  um_OutEp = ep_out;
  um_InEp = ep_in;
  um_OutOpened = true;
  um_InOpened = true;
  p = um_SkipDesc(p, end);
  p = um_SkipDesc(p, end);
  um_UsbClassOpen = true;
  um_NcmDataAlt = 0;
  um_NcmAltActive = false;
  um_NcmTransferring = false;
  um_NcmReportState = USB_MODEM_NCM_REPORT_IDLE;
  um_NcmReportPending = false;
  return (uint16_t)(p - (uint8_t const*)itf_desc);
}

static void um_RndisControlMessage(uint8_t* b, uint16_t len) {
  if (!b || len < 8) return;
  uint32_t type = um_GetLe32(b + 0);
  uint32_t reqId = (len >= 12) ? um_GetLe32(b + 8) : 0;

  if (type == 0x00000002UL) {                 // REMOTE_NDIS_INITIALIZE_MSG
    if (len < 24) return;
    memset(b, 0, 52);
    um_PutLe32(b + 0, 0x80000002UL);
    um_PutLe32(b + 4, 52);
    um_PutLe32(b + 8, reqId);
    um_PutLe32(b + 12, 0);                    // Status
    um_PutLe32(b + 16, 1);                    // MajorVersion
    um_PutLe32(b + 20, 0);                    // MinorVersion
    um_PutLe32(b + 24, 1);                    // DeviceFlags connectionless
    um_PutLe32(b + 28, 0);                    // Medium 802.3
    um_PutLe32(b + 32, 1);                    // MaxPacketsPerTransfer
    um_PutLe32(b + 36, USB_MODEM_MTU + 44);   // MaxTransferSize
    um_PutLe32(b + 40, 0);                    // PacketAlignmentFactor
    um_PutLe32(b + 44, 0);                    // AfListOffset
    um_PutLe32(b + 48, 0);                    // AfListSize
    um_RndisRespLen = 52;
    um_RndisNotifyHost();
    return;
  }

  if (type == 0x00000004UL) {                 // REMOTE_NDIS_QUERY_MSG
    if (len < 28) return;
    uint32_t oid = um_GetLe32(b + 12);
    uint8_t* data = b + 24;
    uint32_t status = 0;
    uint32_t ilen = 0;
    static const uint32_t um_RndisOids[22] = {
      0x00010101UL, 0x00010102UL, 0x00010103UL, 0x00010104UL,
      0x00010106UL, 0x00010107UL, 0x0001010AUL, 0x0001010BUL,
      0x0001010CUL, 0x0001010DUL, 0x00010116UL, 0x0001010EUL,
      0x00010111UL, 0x00010112UL, 0x00010113UL, 0x00010114UL,
      0x00010115UL, 0x01010101UL, 0x01010102UL, 0x01010103UL,
      0x01010104UL, 0x01010105UL
    };
    switch (oid) {
      case 0x00010101UL:                       // SUPPORTED_LIST
        ilen = sizeof(um_RndisOids);
        memcpy(data, um_RndisOids, ilen);
        break;
      case 0x00010102UL:                       // HARDWARE_STATUS
      case 0x00010103UL:                       // MEDIA_SUPPORTED
      case 0x00010104UL:                       // MEDIA_IN_USE
      case 0x00010113UL:                       // MAC_OPTIONS
      case 0x00010114UL:                       // MEDIA_CONNECT_STATUS
      case 0x00010202UL:                       // PHYSICAL_MEDIUM
      case 0x01020101UL:                       // 802_3_RCV_ERROR_ALIGNMENT
      case 0x01020102UL:                       // 802_3_XMIT_ONE_COLLISION
      case 0x01020103UL:                       // 802_3_XMIT_MORE_COLLISIONS
      case 0x00020103UL:                       // XMIT_ERROR
      case 0x00020104UL:                       // RCV_ERROR
      case 0x00020105UL:                       // RCV_NO_BUFFER
      case 0x0001021BUL:                       // RNDIS_CONFIG_PARAMETER
        ilen = 4;
        um_PutLe32(data, 0);
        break;
      case 0x00010105UL:                       // MAXIMUM_LOOKAHEAD
      case 0x0001010FUL:                       // CURRENT_LOOKAHEAD
      case 0x00010106UL:                       // MAXIMUM_FRAME_SIZE
        ilen = 4;
        um_PutLe32(data, USB_MODEM_MTU - 14);
        break;
      case 0x00010107UL:                       // LINK_SPEED (100 bps units)
        ilen = 4;
        um_PutLe32(data, 120000UL);
        break;
      case 0x0001010AUL:                       // TRANSMIT_BLOCK_SIZE
      case 0x0001010BUL:                       // RECEIVE_BLOCK_SIZE
      case 0x00010111UL:                       // MAXIMUM_TOTAL_SIZE
      case 0x00010112UL:                       // PROTOCOL_OPTIONS
        ilen = 4;
        um_PutLe32(data, USB_MODEM_MTU);
        break;
      case 0x0001010CUL:                       // VENDOR_ID
        ilen = 4;
        um_PutLe32(data, 0x00FFFFFFUL);
        break;
      case 0x0001010DUL: {                     // VENDOR_DESCRIPTION
        const char* v = "TinyUSB";
        ilen = (uint32_t)strlen(v) + 1;
        memcpy(data, v, ilen);
      } break;
      case 0x00010110UL:                       // DRIVER_VERSION
      case 0x00010116UL:                       // VENDOR_DRIVER_VERSION
        ilen = 4;
        um_PutLe32(data, 0x00001000UL);
        break;
      case 0x0001010EUL:                       // CURRENT_PACKET_FILTER
        ilen = 4;
        um_PutLe32(data, um_RndisPacketFilter);
        break;
      case 0x00010115UL:                       // MAXIMUM_SEND_PACKETS
        ilen = 4;
        um_PutLe32(data, 1);
        break;
      case 0x00020101UL:                       // XMIT_OK
        ilen = 4;
        um_PutLe32(data, um_TxPackets);
        break;
      case 0x00020102UL:                       // RCV_OK
        ilen = 4;
        um_PutLe32(data, um_RxPackets);
        break;
      case 0x01010101UL:                       // PERMANENT_ADDRESS
      case 0x01010102UL:                       // CURRENT_ADDRESS
        ilen = 6;
        memcpy(data, tud_network_mac_address, 6);
        break;
      case 0x01010104UL:                       // MAXIMUM_LIST_SIZE
        ilen = 4;
        um_PutLe32(data, 1);
        break;
      case 0x01010103UL:                       // MULTICAST_LIST
      case 0x01010105UL:                       // 802_3_MAC_OPTIONS
        status = 0xC00000BBUL;
        ilen = 0;
        break;
      default:
        status = 0xC00000BBUL;
        ilen = 0;
        break;
    }

    um_PutLe32(b + 0, 0x80000004UL);
    um_PutLe32(b + 4, 24 + ilen);
    um_PutLe32(b + 8, reqId);
    um_PutLe32(b + 12, status);
    um_PutLe32(b + 16, ilen);
    um_PutLe32(b + 20, 16);
    um_RndisRespLen = (uint16_t)(24 + ilen);
    um_RndisNotifyHost();
    return;
  }

  if (type == 0x00000005UL) {                 // REMOTE_NDIS_SET_MSG
    if (len < 28) return;
    uint32_t oid = um_GetLe32(b + 12);
    uint32_t infoLen = um_GetLe32(b + 16);
    uint32_t infoOff = um_GetLe32(b + 20);
    uint32_t status = 0;
    bool valid = ((uint64_t)8 + infoOff + infoLen <= (uint64_t)len);
    const uint8_t* info = b + 8 + infoOff;

    switch (oid) {
      case 0x0001010EUL:                      // CURRENT_PACKET_FILTER
        if (valid && infoLen >= 4) um_RndisPacketFilter = um_GetLe32(info);
        else status = 0xC0000001UL;
        break;
      case 0x0001010FUL:                      // CURRENT_LOOKAHEAD
      case 0x00010112UL:                      // PROTOCOL_OPTIONS
      case 0x00010113UL:                      // MAC_OPTIONS
      case 0x0001021BUL:                      // RNDIS_CONFIG_PARAMETER
      case 0x01010103UL:                      // MULTICAST_LIST
        break;
      case 0xFD010103UL:                      // PNP_ADD_WAKE_UP_PATTERN
      case 0xFD010104UL:                      // PNP_REMOVE_WAKE_UP_PATTERN
      case 0xFD010106UL:                      // PNP_ENABLE_WAKE_UP
      default:
        status = 0xC0000001UL;
        break;
    }
    memset(b, 0, 16);
    um_PutLe32(b + 0, 0x80000005UL);
    um_PutLe32(b + 4, 16);
    um_PutLe32(b + 8, reqId);
    um_PutLe32(b + 12, status);
    um_RndisRespLen = 16;
    um_RndisNotifyHost();
    return;
  }

  if (type == 0x00000006UL) {                 // REMOTE_NDIS_RESET_MSG
    memset(b, 0, 16);
    um_PutLe32(b + 0, 0x80000006UL);
    um_PutLe32(b + 4, 16);
    um_PutLe32(b + 8, 0);
    um_PutLe32(b + 12, 1);                    // AddressingReset
    um_RndisRespLen = 16;
    um_RndisNotifyHost();
    return;
  }

  if (type == 0x00000008UL) {                 // REMOTE_NDIS_KEEPALIVE_MSG
    memset(b, 0, 16);
    um_PutLe32(b + 0, 0x80000008UL);
    um_PutLe32(b + 4, 16);
    um_PutLe32(b + 8, reqId);
    um_PutLe32(b + 12, 0);
    um_RndisRespLen = 16;
    um_RndisNotifyHost();
    return;
  }
  // HALT or unknown: no response body
}

static void um_RndisNotifyHost() {
  if (!um_UsbClassOpen || !um_NotifOpened) return;
  if (usbd_edpt_busy(0, um_NotifEp)) return;
  usbd_edpt_xfer(0, um_NotifEp, um_RndisNotifyBuf, 8);
}

static void um_NcmKickReport() {
  if (!um_UsbClassOpen || !um_NotifOpened || !um_NcmAltActive) return;
  if (um_NcmReportPending) return;
  if (um_NcmReportState == USB_MODEM_NCM_REPORT_SPEED) {
    uint8_t* p = um_NcmSpeedPkt;
    memset(p, 0, 16);
    p[0] = 0xA1; p[1] = 0x2A;                  // CONNECTION_SPEED_CHANGE
    p[4] = 0; p[5] = 0;                        // wIndex = control interface 0
    p[6] = 8; p[7] = 0;                        // wLength = 8
    um_PutLe32(p + 8, 10000000UL);             // downlink bit rate
    um_PutLe32(p + 12, 10000000UL);            // uplink bit rate
    if (!usbd_edpt_xfer(0, um_NotifEp, p, 16)) return;
    um_NcmReportState = USB_MODEM_NCM_REPORT_CONNECTED;
    um_NcmReportPending = true;
  } else if (um_NcmReportState == USB_MODEM_NCM_REPORT_CONNECTED) {
    uint8_t* p = um_NcmConnPkt;
    memset(p, 0, 8);
    p[0] = 0xA1; p[1] = 0x00;                  // NETWORK_CONNECTION
    p[4] = 0; p[5] = 0;                        // wValue = 1 (connected)
    p[6] = 0; p[7] = 0;                        // wIndex = 0
    if (!usbd_edpt_xfer(0, um_NotifEp, p, 8)) return;
    um_NcmReportState = USB_MODEM_NCM_REPORT_IDLE;
    um_NcmReportPending = true;
  }
}

static void um_NcmDataAltSet(uint8_t alt) {
  um_NcmDataAlt = alt;
  um_NcmAltActive = (alt == 1);
  um_NcmTransferring = false;
  if (um_NcmAltActive) {
    um_ArmRxOut();
    if (um_NcmReportState == USB_MODEM_NCM_REPORT_IDLE &&
        !um_NcmReportPending) {
      um_NcmReportState = USB_MODEM_NCM_REPORT_SPEED;
    }
    um_NcmKickReport();
  } else {
    um_NcmReportState = USB_MODEM_NCM_REPORT_IDLE;
  }
}

static bool um_DriverControlXferCb(uint8_t rhport, uint8_t stage,
                                   tusb_control_request_t const* request) {
  if (!request) return false;
  if (stage != CONTROL_STAGE_SETUP) {
    if (stage == CONTROL_STAGE_DATA) {
      if (um_UsbProto == USB_MODEM_PROTO_RNDIS &&
          request->bmRequestType_bit.type == TUSB_REQ_TYPE_CLASS &&
          request->bmRequestType_bit.direction == TUSB_DIR_OUT &&
          (uint8_t)request->wIndex == 0) {
        um_RndisControlMessage(um_CtrlBuf, request->wLength);
      }
    }
    return true;
  }

  uint8_t const rtype = request->bmRequestType_bit.type;
  if (rtype == TUSB_REQ_TYPE_STANDARD) {
    if (um_UsbProto == USB_MODEM_PROTO_NCM) {
      uint8_t itf = (uint8_t)request->wIndex;
      if (request->bRequest == TUSB_REQ_GET_INTERFACE) {
        if (itf == 0) {
          um_CtrlResp[0] = 0;
          return tud_control_xfer(rhport, request, um_CtrlResp, 1);
        }
        if (itf == 1) {
          um_CtrlResp[0] = um_NcmDataAlt;
          return tud_control_xfer(rhport, request, um_CtrlResp, 1);
        }
        return false;
      }
      if (request->bRequest == TUSB_REQ_SET_INTERFACE) {
        uint8_t alt = (uint8_t)request->wValue;
        if (itf == 1 && alt < 2) {
          um_NcmDataAltSet(alt);
          return tud_control_status(rhport, request);
        }
        if (itf == 0 && alt == 0) {
          return tud_control_status(rhport, request);
        }
        return false;
      }
      return false;
    }
    // RNDIS: let usbd answer standard GET/SET_INTERFACE (alt 0)
    return false;
  }

  if (rtype != TUSB_REQ_TYPE_CLASS) return false;

  if (um_UsbProto == USB_MODEM_PROTO_RNDIS) {
    if ((uint8_t)request->wIndex != 0) return false;
    if (request->bRequest == 0x00) {           // SEND_ENCAPSULATED_COMMAND
      if (request->bmRequestType_bit.direction != TUSB_DIR_OUT) return false;
      return tud_control_xfer(rhport, request, um_CtrlBuf, sizeof(um_CtrlBuf));
    }
    if (request->bRequest == 0x01) {           // GET_ENCAPSULATED_RESPONSE
      if (request->bmRequestType_bit.direction != TUSB_DIR_IN) return false;
      uint16_t msglen = um_RndisRespLen;
      if (msglen < 8 || msglen > sizeof(um_CtrlBuf)) return false;
      uint32_t hdrLen = um_GetLe32(um_CtrlBuf + 4);
      if (hdrLen >= 8 && hdrLen <= sizeof(um_CtrlBuf)) msglen = (uint16_t)hdrLen;
      return tud_control_xfer(rhport, request, um_CtrlBuf, msglen);
    }
    return false;
  }

  // CDC-NCM class requests (control interface 0)
  if ((uint8_t)request->wIndex != 0) return false;
  bool in = (request->bmRequestType_bit.direction == TUSB_DIR_IN);
  uint16_t wLength = request->wLength;

  switch (request->bRequest) {
    case NCM_GET_NTB_PARAMETERS: {
      if (!in) return false;
      uint8_t* p = um_CtrlResp;
      memset(p, 0, 28);
      um_PutLe16(p + 0, 28);
      um_PutLe16(p + 2, 1);                    // NCM16 format
      um_PutLe32(p + 4, USB_MODEM_NCM_IN_MAX);
      um_PutLe16(p + 8, 4);
      um_PutLe16(p + 10, 0);
      um_PutLe16(p + 12, 4);
      um_PutLe16(p + 14, 0);
      um_PutLe32(p + 16, USB_MODEM_NCM_OUT_MAX);
      um_PutLe16(p + 20, 4);
      um_PutLe16(p + 22, 0);
      um_PutLe16(p + 24, 4);
      um_PutLe16(p + 26, 0);
      return tud_control_xfer(rhport, request, p, 28);
    }
    case NCM_GET_NET_ADDRESS:
      if (!in) return false;
      memcpy(um_CtrlResp, tud_network_mac_address, 6);
      return tud_control_xfer(rhport, request, um_CtrlResp, 6);
    case NCM_SET_NET_ADDRESS:
      if (in) return false;
      if (wLength > sizeof(um_CtrlBuf)) return false;
      return tud_control_xfer(rhport, request, um_CtrlBuf, wLength);
    case NCM_GET_NTB_FORMAT:
      if (!in) return false;
      um_PutLe16(um_CtrlResp, 0);
      return tud_control_xfer(rhport, request, um_CtrlResp, 2);
    case NCM_SET_NTB_FORMAT:
      if (in) return false;
      if (wLength > sizeof(um_CtrlBuf)) return false;
      return tud_control_xfer(rhport, request, um_CtrlBuf, wLength);
    case NCM_GET_NTB_INPUT_SIZE:
      if (!in) return false;
      um_PutLe32(um_CtrlResp, um_NcmNtbInSize);
      return tud_control_xfer(rhport, request, um_CtrlResp, 4);
    case NCM_SET_NTB_INPUT_SIZE:
      if (in) return false;
      if (wLength > sizeof(um_CtrlBuf)) return false;
      return tud_control_xfer(rhport, request, um_CtrlBuf, wLength);
    case NCM_GET_MAX_DATAGRAM_SIZE:
      if (!in) return false;
      um_PutLe16(um_CtrlResp, USB_MODEM_MTU);
      return tud_control_xfer(rhport, request, um_CtrlResp, 2);
    case NCM_SET_MAX_DATAGRAM_SIZE:
      if (in) return false;
      if (wLength > sizeof(um_CtrlBuf)) return false;
      return tud_control_xfer(rhport, request, um_CtrlBuf, wLength);
    case NCM_GET_CRC_MODE:
      if (!in) return false;
      um_PutLe16(um_CtrlResp, 0);
      return tud_control_xfer(rhport, request, um_CtrlResp, 2);
    case NCM_SET_CRC_MODE:
      if (in) return false;
      if (wLength > sizeof(um_CtrlBuf)) return false;
      return tud_control_xfer(rhport, request, um_CtrlBuf, wLength);
    case NCM_SET_ETHERNET_PACKET_FILTER:
    case NCM_SET_ETHERNET_MULTICAST_FILTERS:
    case NCM_SET_ETHERNET_POWER_MANAGEMENT_PATTERN_FILTER:
      if (in) return false;
      if (wLength == 0) return tud_control_status(rhport, request);
      if (wLength > sizeof(um_CtrlBuf)) return false;
      return tud_control_xfer(rhport, request, um_CtrlBuf, wLength);
    case NCM_GET_ETHERNET_POWER_MANAGEMENT_PATTERN_FILTER:
    case NCM_GET_ETHERNET_STATISTIC:
      if (!in) return false;
      memset(um_CtrlResp, 0, 4);
      return tud_control_xfer(rhport, request, um_CtrlResp,
                              (wLength < 4) ? wLength : 4);
    default:
      return false;
  }
}

static void um_RndisHandleRx(uint32_t len) {
  if (!um_UsbRxBuf || len < 44) return;
  const uint8_t* b = um_UsbRxBuf;
  uint32_t type = um_GetLe32(b + 0);
  uint32_t msgLen = um_GetLe32(b + 4);
  uint32_t dataOff = um_GetLe32(b + 8);
  uint32_t dataLen = um_GetLe32(b + 12);
  if (type != 1 || msgLen > len) return;
  if ((uint64_t)8 + dataOff + dataLen > len) return;
  if (dataLen == 0 || dataLen > USB_MODEM_MTU) return;
  tud_network_recv_cb(b + 8 + dataOff, (uint16_t)dataLen);
}

static void um_NcmHandleRx(uint32_t len) {
  if (!um_UsbRxBuf || len < 12) return;
  const uint8_t* b = um_UsbRxBuf;
  if (um_GetLe32(b + 0) != USB_MODEM_NTH16_SIG) return;
  uint16_t blockLen = um_GetLe16(b + 8);
  uint16_t ndpIdx = um_GetLe16(b + 10);
  if (blockLen > len) return;
  if (ndpIdx < 12 || (uint32_t)ndpIdx + 12 > len) return;
  const uint8_t* ndp = b + ndpIdx;
  uint32_t sig = um_GetLe32(ndp + 0);
  uint16_t ndpLen = um_GetLe16(ndp + 4);
  if (sig != USB_MODEM_NDP16_SIG && sig != USB_MODEM_NDP32_SIG) return;
  if ((uint32_t)ndpIdx + ndpLen > len) return;

  uint8_t count = 0;
  if (sig == USB_MODEM_NDP16_SIG) {
    if (ndpLen < 16) return;
    uint16_t n = (uint16_t)((ndpLen - 12) / 4);
    if (n > 16) n = 16;
    for (uint16_t i = 0; i < n; i++) {
      const uint8_t* dg = ndp + 8 + i * 4;
      uint16_t idx = um_GetLe16(dg + 0);
      uint16_t dlen = um_GetLe16(dg + 2);
      if (idx == 0 || dlen == 0) break;
      if ((uint32_t)idx + dlen > len || dlen > USB_MODEM_MTU) continue;
      if (tud_network_recv_cb(b + idx, dlen)) count++;
    }
  } else {
    if (ndpLen < 16) return;
    uint16_t n = (uint16_t)((ndpLen - 8) / 8);
    if (n > 16) n = 16;
    for (uint16_t i = 0; i < n; i++) {
      const uint8_t* dg = ndp + 8 + i * 8;
      uint32_t idx = um_GetLe32(dg + 0);
      uint16_t dlen = um_GetLe16(dg + 4);
      if (idx == 0 || dlen == 0) break;
      if ((uint64_t)idx + dlen > len || dlen > USB_MODEM_MTU) continue;
      if (tud_network_recv_cb(b + idx, dlen)) count++;
    }
  }
  (void)count;
}

static bool um_DriverXferCb(uint8_t rhport, uint8_t ep_addr,
                            xfer_result_t result, uint32_t xferred_bytes) {
  (void)rhport;
  (void)result;
  if (ep_addr == um_OutEp && um_OutOpened) {
    um_RxOutBusy = false;
    if (um_UsbClassOpen) {
      if (um_UsbProto == USB_MODEM_PROTO_RNDIS) {
        um_RxPackets++;
        um_RxBytes += xferred_bytes;
        um_RndisHandleRx(xferred_bytes);
      } else if (um_NcmAltActive) {
        um_RxPackets++;
        um_RxBytes += xferred_bytes;
        um_NcmHandleRx(xferred_bytes);
      }
    }
    um_ArmRxOut();
    return true;
  }
  if (ep_addr == um_InEp && um_InOpened) {
    if (um_UsbProto == USB_MODEM_PROTO_RNDIS) {
      if (um_RndisTxPending) {
        if (result == XFER_RESULT_SUCCESS && xferred_bytes > 0 &&
            (xferred_bytes % 64) == 0 && um_UsbClassOpen) {
          um_RndisTxPending = false;
          // ZLP follows; can_xmit stays false until ZLP completion
          if (!usbd_edpt_xfer(0, um_InEp, nullptr, 0)) {
            um_TxCanXmit = true;
          }
        } else {
          um_RndisTxPending = false;
          um_TxCanXmit = true;
        }
      }
    } else {
      um_NcmTransferring = false;
    }
    return true;
  }
  if (ep_addr == um_NotifEp && um_NotifOpened) {
    um_NcmReportPending = false;
    if (um_UsbProto == USB_MODEM_PROTO_NCM && um_NcmAltActive) {
      um_NcmKickReport();
    }
    return true;
  }
  return false;
}

#if CFG_TUSB_DEBUG >= 2
static const char um_DriverName[] = "kkos_usb_modem";
#endif

static usbd_class_driver_t const um_ClassDriver = {
#if CFG_TUSB_DEBUG >= 2
  um_DriverName,
#endif
  um_DriverInit,
  um_DriverReset,
  um_DriverOpen,
  um_DriverControlXferCb,
  um_DriverXferCb,
  nullptr
};

extern "C" usbd_class_driver_t const* usbd_app_driver_get_cb(uint8_t* driver_count) {
  if (driver_count) *driver_count = 1;
  return &um_ClassDriver;
}

static void um_ArmRxOut() {
  if (!um_UsbClassOpen || um_RxOutBusy || !um_OutOpened || !um_UsbRxBuf) return;
  if (um_UsbProto == USB_MODEM_PROTO_NCM && !um_NcmAltActive) return;
  if (usbd_edpt_xfer(0, um_OutEp, um_UsbRxBuf, USB_MODEM_USB_RX_SIZE)) {
    um_RxOutBusy = true;
  }
}

// TinyUSB network API (not present in the precompiled Arduino library)
void tud_network_recv_renew(void) {
  um_ArmRxOut();
}

bool tud_network_can_xmit(uint16_t size) {
  (void)size;
  if (!um_UsbClassOpen || !um_TxRing.slots) return false;
  if (um_UsbProto == USB_MODEM_PROTO_RNDIS) return um_TxCanXmit;
  return um_NcmAltActive && !um_NcmTransferring;
}

uint16_t tud_network_xmit_cb(uint8_t* dst, void* ref, uint16_t arg) {
  (void)arg;
  if (!dst || !ref) return 0;
  const UsbModemRingSlot* s = (const UsbModemRingSlot*)ref;
  uint16_t len = s->len;
  if (len > USB_MODEM_MTU) len = USB_MODEM_MTU;
  memcpy(dst, s->data, len);
  return len;
}

void tud_network_xmit(void* ref, uint16_t arg) {
  if (!um_UsbClassOpen || !um_UsbTxBuf) return;
  if (um_UsbProto == USB_MODEM_PROTO_RNDIS) {
    if (!um_TxCanXmit || um_RndisTxPending) return;
    uint16_t frameLen = tud_network_xmit_cb(um_UsbTxBuf + 44, ref, arg);
    if (frameLen == 0 || frameLen > USB_MODEM_MTU) return;
    memset(um_UsbTxBuf, 0, 44);
    um_PutLe32(um_UsbTxBuf + 0, 1);                  // REMOTE_NDIS_PACKET_MSG
    um_PutLe32(um_UsbTxBuf + 4, 44u + frameLen);
    um_PutLe32(um_UsbTxBuf + 8, 36);                 // DataOffset from offset 8
    um_PutLe32(um_UsbTxBuf + 12, frameLen);
    um_RndisTxPending = true;
    um_TxCanXmit = false;
    if (!usbd_edpt_xfer(0, um_InEp, um_UsbTxBuf, (uint16_t)(44u + frameLen))) {
      um_RndisTxPending = false;
      um_TxCanXmit = true;
      return;
    }
    um_TxPackets++;
    um_TxBytes += frameLen;
  } else {
    if (!um_NcmAltActive || um_NcmTransferring) return;
    memset(um_UsbTxBuf, 0, 28);
    uint16_t frameLen = tud_network_xmit_cb(um_UsbTxBuf + 28, ref, arg);
    if (frameLen == 0 || frameLen > USB_MODEM_MTU) return;
    uint16_t blockLen = (uint16_t)(28u + frameLen);
    uint16_t padded = (uint16_t)((blockLen + 3u) & ~3u);
    if (padded > USB_MODEM_USB_TX_SIZE) return;
    if (padded > blockLen) memset(um_UsbTxBuf + blockLen, 0, padded - blockLen);
    // NTH16
    um_PutLe32(um_UsbTxBuf + 0, USB_MODEM_NTH16_SIG);
    um_PutLe16(um_UsbTxBuf + 4, 12);
    um_PutLe16(um_UsbTxBuf + 6, um_NcmSeq);
    um_PutLe16(um_UsbTxBuf + 8, padded);
    um_PutLe16(um_UsbTxBuf + 10, 12);
    // NDP16 with one datagram + terminator
    um_PutLe32(um_UsbTxBuf + 12, USB_MODEM_NDP16_SIG);
    um_PutLe16(um_UsbTxBuf + 16, 16);
    um_PutLe16(um_UsbTxBuf + 18, 0);
    um_PutLe16(um_UsbTxBuf + 20, 28);
    um_PutLe16(um_UsbTxBuf + 22, frameLen);
    um_PutLe16(um_UsbTxBuf + 24, 0);
    um_PutLe16(um_UsbTxBuf + 26, 0);
    // frame was copied to um_UsbTxBuf + 28 by tud_network_xmit_cb
    um_NcmTransferring = true;
    if (!usbd_edpt_xfer(0, um_InEp, um_UsbTxBuf, padded)) {
      um_NcmTransferring = false;
      return;
    }
    um_NcmSeq++;
    um_TxPackets++;
    um_TxBytes += frameLen;
  }
}

bool tud_network_recv_cb(const uint8_t* src, uint16_t size) {
  if (!src || size == 0 || size > USB_MODEM_MTU) return false;
  bool ok = um_RingPush(&um_RxRing, src, size);
  if (ok) {
    um_RxPackets++;
    um_RxBytes += size;
  }
  return ok;
}

void tud_network_init_cb(void) {
  um_RndisPacketFilter = 0;
  um_NcmSeq = 0;
  um_NcmTransferring = false;
}

void tud_network_link_state_cb(bool state) {
  (void)state;
}

// ---------------------------------------------------------------------------
// Checksums and DPI pure helpers
// ---------------------------------------------------------------------------
static uint32_t um_CsumAdd(uint32_t sum, const uint8_t* data, uint16_t len) {
  while (len >= 2) {
    sum += ((uint32_t)data[0] << 8) | (uint32_t)data[1];
    data += 2;
    len = (uint16_t)(len - 2);
  }
  if (len) sum += ((uint32_t)data[0] << 8);
  return sum;
}

static uint16_t um_CsumFold(uint32_t sum) {
  while (sum >> 16) sum = (sum & 0xFFFFUL) + (sum >> 16);
  return (uint16_t)(~sum);
}

static void um_IpChecksumStore(uint8_t* ip, uint16_t ihl) {
  if (!ip || ihl < 20) return;
  ip[10] = 0;
  ip[11] = 0;
  um_PutBe16(ip + 10, um_CsumFold(um_CsumAdd(0, ip, ihl)));
}

static uint16_t um_L4Checksum(uint32_t srcIp, uint32_t dstIp, uint8_t proto,
                              const uint8_t* l4, uint16_t l4Len) {
  uint8_t pseudo[12];
  um_PutBe32(pseudo + 0, srcIp);
  um_PutBe32(pseudo + 4, dstIp);
  pseudo[8] = 0;
  pseudo[9] = proto;
  pseudo[10] = (uint8_t)(l4Len >> 8);
  pseudo[11] = (uint8_t)l4Len;
  uint32_t sum = um_CsumAdd(0, pseudo, 12);
  sum = um_CsumAdd(sum, l4, l4Len);
  return um_CsumFold(sum);
}

uint8_t um_DpiSplitSizes(uint16_t payloadLen, uint16_t* sizes, uint8_t maxCount) {
  if (payloadLen == 0 || !sizes || maxCount == 0) return 0;
  uint16_t off = 0;
  uint8_t n = 0;
  while (off < payloadLen && n < maxCount) {
    uint16_t want = (uint16_t)((n % 3) + 1);
    uint16_t remain = (uint16_t)(payloadLen - off);
    bool last = (n == (uint8_t)(maxCount - 1)) || (want >= remain);
    uint16_t sz = last ? remain : want;
    sizes[n++] = sz;
    off = (uint16_t)(off + sz);
    if (last) break;
  }
  return n;
}

uint16_t um_DpiFindSniHost(const uint8_t* p, uint16_t len) {
  if (!p || len < 5 + 4 + 2 + 32 + 1 + 1 + 2 + 1 + 2) return 0xFFFF;
  if (p[0] != 0x16) return 0xFFFF;                 // TLS handshake record
  uint16_t recLen = um_GetBe16(p + 3);
  uint32_t limit = 5u + recLen;
  if (limit > len) limit = len;
  if (limit < 9) return 0xFFFF;
  if (p[5] != 0x01) return 0xFFFF;                 // ClientHello
  uint32_t hsLen = ((uint32_t)p[6] << 16) | ((uint32_t)p[7] << 8) | p[8];
  if (9u + hsLen > limit) return 0xFFFF;

  uint32_t pos = 9u + 2u + 32u;                    // version + random
  if (pos + 1 > limit) return 0xFFFF;
  uint8_t sidLen = p[pos];
  pos += 1u + sidLen;
  if (pos + 2 > limit) return 0xFFFF;
  uint16_t csLen = um_GetBe16(p + pos);
  pos += 2u + csLen;
  if (pos + 1 > limit) return 0xFFFF;
  uint8_t compLen = p[pos];
  pos += 1u + compLen;
  if (pos + 2 > limit) return 0xFFFF;
  uint16_t extTotal = um_GetBe16(p + pos);
  pos += 2u;
  uint32_t extEnd = pos + extTotal;
  if (extEnd > limit) extEnd = limit;

  while (pos + 4 <= extEnd) {
    uint16_t etype = um_GetBe16(p + pos);
    uint16_t elen = um_GetBe16(p + pos + 2);
    uint32_t dataPos = pos + 4;
    if (dataPos + elen > extEnd) break;
    if (etype == 0x0000) {                         // server_name
      uint32_t q = dataPos;
      if (q + 2 > dataPos + elen) return 0xFFFF;
      uint16_t listLen = um_GetBe16(p + q);
      q += 2;
      uint32_t listEnd = q + listLen;
      if (listEnd > dataPos + elen) listEnd = dataPos + elen;
      while (q + 3 <= listEnd) {
        uint8_t nameType = p[q];
        uint16_t nlen = um_GetBe16(p + q + 1);
        q += 3;
        if (q + nlen > listEnd) return 0xFFFF;
        if (nameType == 0 && nlen > 0) return (uint16_t)q;
        q += nlen;
      }
      return 0xFFFF;
    }
    pos = dataPos + elen;
  }
  return 0xFFFF;
}

uint8_t um_DpiHttpMaskHost(uint8_t* p, uint16_t len) {
  if (!p || len < 5) return 0;
  uint16_t i = 0;
  while (i + 5 <= len) {
    if ((i == 0) || (p[i - 1] == '\n')) {
      if (p[i + 0] == 'h' || p[i + 0] == 'H') {
        if (p[i + 1] == 'o' || p[i + 1] == 'O') {
          if (p[i + 2] == 's' || p[i + 2] == 'S') {
            if (p[i + 3] == 't' || p[i + 3] == 'T') {
              if (p[i + 4] == ':') {
                p[i + 0] = 'h';
                p[i + 1] = 'O';
                p[i + 2] = 's';
                p[i + 3] = 'T';
                p[i + 4] = ':';
                return 1;
              }
            }
          }
        }
      }
    }
    i++;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Local ARP / DHCP / ICMP responder (runs in loop context, uses um_PktScratch)
// ---------------------------------------------------------------------------
static void um_LearnHost(const uint8_t* mac, uint32_t ipNet) {
  if (!mac) return;
  bool zero = true;
  for (int i = 0; i < 6; i++) {
    if (mac[i]) { zero = false; break; }
  }
  if (zero) return;
  memcpy(um_HostMac, mac, 6);
  um_HostMacValid = true;
  if (ipNet != 0) {
    uint32_t h = USB_MODEM_IP_HOST;
    um_PutBe32(um_HostIp, h);
  }
}

static void um_HandleArp(const uint8_t* frame, uint16_t len) {
  if (len < 14 + 28) return;
  const uint8_t* a = frame + 14;
  if (um_GetBe16(a + 0) != 1 || um_GetBe16(a + 2) != 0x0800) return;
  if (a[4] != 6 || a[5] != 4) return;
  uint16_t op = um_GetBe16(a + 6);
  const uint8_t* senderMac = a + 8;
  const uint8_t* senderIp = a + 14;
  uint32_t senderIpNet = um_GetBe32(senderIp);
  if (op == 1 || op == 2) {
    uint32_t hostIp = USB_MODEM_IP_HOST;
    if (senderIpNet == hostIp) um_LearnHost(senderMac, senderIpNet);
  }
  if (op != 1) return;
  uint32_t targetIp = um_GetBe32(a + 24);
  uint32_t gw = USB_MODEM_IP_GW;
  if (targetIp != gw) return;
  if (!um_PktScratch || !um_TxRing.slots) return;
  uint8_t* out = um_PktScratch;
  memset(out, 0, 60);
  memcpy(out + 0, senderMac, 6);
  memcpy(out + 6, tud_network_mac_address, 6);
  um_PutBe16(out + 12, 0x0806);
  uint8_t* r = out + 14;
  um_PutBe16(r + 0, 1);
  um_PutBe16(r + 2, 0x0800);
  r[4] = 6;
  r[5] = 4;
  um_PutBe16(r + 6, 2);
  memcpy(r + 8, tud_network_mac_address, 6);
  um_PutBe32(r + 14, gw);
  memcpy(r + 18, senderMac, 6);
  memcpy(r + 24, senderIp, 4);
  um_RingPush(&um_TxRing, out, 60);
}

static void um_SendDhcpReply(const uint8_t* req, uint16_t reqLen,
                             uint8_t msgType, const uint8_t* chaddr) {
  if (!um_PktScratch || !um_TxRing.slots) return;
  uint8_t* f = um_PktScratch;
  const uint16_t bpSize = 300;
  const uint16_t ipLen = 20 + 8 + bpSize;
  bool bcast = true;
  if (req && reqLen >= 16) {
    bcast = ((um_GetBe16(req + 10) & 0x8000) != 0) ||
            (um_GetBe32(req + 12) == 0);
  }
  memset(f, 0, 14 + ipLen);
  if (bcast) memset(f + 0, 0xFF, 6);
  else if (chaddr) memcpy(f + 0, chaddr, 6);
  memcpy(f + 6, tud_network_mac_address, 6);
  um_PutBe16(f + 12, 0x0800);

  uint8_t* ip = f + 14;
  uint8_t* udp = ip + 20;
  uint8_t* bp = udp + 8;
  bp[0] = 2;                                      // BOOTREPLY
  bp[1] = 1;                                      // Ethernet
  bp[2] = 6;                                      // hlen
  if (reqLen >= 12) memcpy(bp + 4, req + 4, 4);   // xid
  if (reqLen >= 12) {
    bp[10] = req[10];
    bp[11] = req[11];
  }
  if (bcast) bp[10] |= 0x80;
  uint32_t hostNet = USB_MODEM_IP_HOST;
  uint32_t gwNet = USB_MODEM_IP_GW;
  um_PutBe32(bp + 16, hostNet);                   // yiaddr
  um_PutBe32(bp + 20, gwNet);                     // siaddr
  if (chaddr) memcpy(bp + 28, chaddr, 16);
  else if (reqLen >= 44) memcpy(bp + 28, req + 28, 16);
  bp[236] = 99; bp[237] = 130; bp[238] = 83; bp[239] = 99;

  IPAddress dns = WiFi.dnsIP();
  uint8_t dnsBytes[4] = {8, 8, 8, 8};
  if (dns[0] != 0 || dns[1] != 0 || dns[2] != 0 || dns[3] != 0) {
    dnsBytes[0] = dns[0]; dnsBytes[1] = dns[1];
    dnsBytes[2] = dns[2]; dnsBytes[3] = dns[3];
  } else {
    um_PutBe32(dnsBytes, USB_MODEM_IP_DNS_FALLBACK);
  }

  uint16_t o = 240;
  bp[o++] = 53; bp[o++] = 1; bp[o++] = msgType;
  bp[o++] = 54; bp[o++] = 4; um_PutBe32(bp + o, gwNet); o += 4;
  bp[o++] = 51; bp[o++] = 4; um_PutBe32(bp + o, 86400UL); o += 4;
  uint32_t maskNet = USB_MODEM_IP_MASK;
  bp[o++] = 1; bp[o++] = 4; um_PutBe32(bp + o, maskNet); o += 4;
  bp[o++] = 3; bp[o++] = 4; um_PutBe32(bp + o, gwNet); o += 4;
  bp[o++] = 6; bp[o++] = 4; memcpy(bp + o, dnsBytes, 4); o += 4;
  bp[o++] = 58; bp[o++] = 4; um_PutBe32(bp + o, 43200UL); o += 4;
  bp[o++] = 59; bp[o++] = 4; um_PutBe32(bp + o, 75600UL); o += 4;
  bp[o++] = 255;

  ip[0] = 0x45;
  ip[1] = 0;
  um_PutBe16(ip + 2, ipLen);
  um_PutBe16(ip + 4, (uint16_t)(millis() & 0xFFFF));
  um_PutBe16(ip + 6, 0);
  ip[8] = 64;
  ip[9] = 17;
  um_PutBe32(ip + 12, gwNet);
  if (bcast || reqLen < 16) {
    um_PutBe32(ip + 16, USB_MODEM_IP_BCAST);
  } else {
    um_PutBe32(ip + 16, um_GetBe32(req + 12));
  }
  um_IpChecksumStore(ip, 20);

  um_PutBe16(udp + 0, 67);
  um_PutBe16(udp + 2, 68);
  um_PutBe16(udp + 4, (uint16_t)(8 + bpSize));
  um_PutBe16(udp + 6, 0);

  um_RingPush(&um_TxRing, f, (uint16_t)(14 + ipLen));
  if (chaddr) {
    uint8_t mac[6];
    memcpy(mac, chaddr, 6);
    um_LearnHost(mac, USB_MODEM_IP_HOST);
  }
}

static void um_HandleDhcp(const uint8_t* ip, uint16_t tot, uint16_t ihl) {
  if (tot < ihl + 8 + 240) return;
  const uint8_t* udp = ip + ihl;
  const uint8_t* bp = udp + 8;
  uint16_t bpLen = (uint16_t)(tot - ihl - 8);
  if (bp[0] != 1) return;                         // BOOTREQUEST
  if (bp[236] != 99 || bp[237] != 130 || bp[238] != 83 || bp[239] != 99) return;
  uint8_t msgType = 0;
  uint16_t o = 240;
  while (o + 1 < bpLen) {
    uint8_t code = bp[o++];
    if (code == 0) continue;
    if (code == 255) break;
    if (o >= bpLen) break;
    uint8_t olen = bp[o++];
    if (o + olen > bpLen) break;
    if (code == 53 && olen >= 1) msgType = bp[o];
    o = (uint16_t)(o + olen);
  }
  if (msgType == 1) um_SendDhcpReply(bp, bpLen, 2, bp + 28);       // Offer
  else if (msgType == 3) um_SendDhcpReply(bp, bpLen, 5, bp + 28);  // ACK
}

static void um_HandleLocalIcmp(const uint8_t* frame, const uint8_t* ip,
                               uint16_t tot, uint16_t ihl) {
  const uint8_t* icmp = ip + ihl;
  uint16_t ilen = (uint16_t)(tot - ihl);
  if (ilen < 8 || icmp[0] != 8 || icmp[1] != 0) return;
  if (!um_PktScratch || !um_TxRing.slots) return;
  uint8_t* f = um_PktScratch;
  uint16_t flen = (uint16_t)(14 + tot);
  if (flen < 60) flen = 60;
  if (flen > USB_MODEM_SCRATCH_SIZE) return;
  memset(f, 0, flen);
  memcpy(f + 0, frame + 6, 6);
  memcpy(f + 6, tud_network_mac_address, 6);
  um_PutBe16(f + 12, 0x0800);
  uint8_t* oip = f + 14;
  memcpy(oip, ip, tot);
  oip[8] = 64;
  uint32_t gw = USB_MODEM_IP_GW;
  um_PutBe32(oip + 12, gw);
  um_IpChecksumStore(oip, ihl);
  uint8_t* oicmp = oip + ihl;
  oicmp[0] = 0;
  oicmp[1] = 0;
  oicmp[2] = 0;
  oicmp[3] = 0;
  um_PutBe16(oicmp + 2, um_CsumFold(um_CsumAdd(0, oicmp, ilen)));
  um_RingPush(&um_TxRing, f, flen);
}

static void um_NatTxCb(void* arg);

static void um_HandleRxFrame(const uint8_t* frame, uint16_t len) {
  if (!um_Running || !frame || len < 14) return;
  uint16_t etype = um_GetBe16(frame + 12);
  if (etype == 0x0806) {
    um_HandleArp(frame, len);
    return;
  }
  if (etype != 0x0800) return;
  if (len < 14 + 20) return;
  const uint8_t* ip = frame + 14;
  uint16_t plen = (uint16_t)(len - 14);
  if ((ip[0] >> 4) != 4) return;
  uint16_t ihl = (uint16_t)((ip[0] & 0x0F) * 4);
  if (ihl < 20 || ihl > plen) return;
  uint16_t tot = um_GetBe16(ip + 2);
  if (tot < ihl || tot > plen) return;
  uint8_t proto = ip[9];
  uint32_t srcIp = um_GetBe32(ip + 12);
  uint32_t dstIp = um_GetBe32(ip + 16);

  if (srcIp == USB_MODEM_IP_HOST) um_LearnHost(frame + 6, srcIp);

  if (proto == 1) {
    if (dstIp == USB_MODEM_IP_GW) {
      um_HandleLocalIcmp(frame, ip, tot, ihl);
      return;
    }
  } else if (proto == 17) {
    if (tot >= ihl + 8) {
      uint16_t sport = um_GetBe16(ip + ihl);
      uint16_t dport = um_GetBe16(ip + ihl + 2);
      if (sport == 68 && dport == 67 && dstIp != 0 &&
          (dstIp == USB_MODEM_IP_BCAST || dstIp == USB_MODEM_IP_SUBNET_BCAST ||
           dstIp == USB_MODEM_IP_GW)) {
        um_HandleDhcp(ip, tot, ihl);
        return;
      }
    }
  }

  // Local subnet traffic never leaves the USB link.
  if ((dstIp & 0xFFFFFF00UL) == USB_MODEM_IP_NET) return;
  if (dstIp == USB_MODEM_IP_BCAST || dstIp == 0) return;
  if ((dstIp >> 24) >= 224) return;                // multicast/reserved
  if (!um_NatReady || !um_Flows) return;
  if (!wtWifiOn || WiFi.status() != WL_CONNECTED) return;

  uint16_t flen = (uint16_t)(14 + tot);
  if (flen > USB_MODEM_MTU) return;
  UsbModemNatMsg* msg = um_NatMsgAlloc();
  if (!msg) {
    um_NatDrops++;
    return;
  }
  msg->len = flen;
  msg->pad = 0;
  memcpy(msg->frame, frame, flen);
  if (tcpip_try_callback(um_NatTxCb, msg) != ERR_OK) {
    um_NatMsgFree(msg);
    um_NatDrops++;
  }
}

// ---------------------------------------------------------------------------
// lwIP raw-PCB NAT and DPI bypass (runs in tcpip thread)
// ---------------------------------------------------------------------------
static struct netif* um_FindStaNetif() {
  struct netif* n = netif_default;
  if (n && (n->flags & NETIF_FLAG_UP) &&
      !ip4_addr_isany_val(*netif_ip4_addr(n))) {
    return n;
  }
  for (n = netif_list; n; n = n->next) {
    if ((n->flags & NETIF_FLAG_UP) &&
        ip4_addr1(netif_ip4_addr(n)) != 127 &&
        !ip4_addr_isany_val(*netif_ip4_addr(n))) {
      return n;
    }
  }
  return nullptr;
}

static void um_FlowsReset() {
  if (!um_Flows) return;
  portENTER_CRITICAL(&um_FlowMux);
  memset(um_Flows, 0, sizeof(UsbModemFlow) * USB_MODEM_MAX_FLOWS);
  portEXIT_CRITICAL(&um_FlowMux);
}

static UsbModemFlow* um_FlowAlloc(uint8_t proto, uint32_t lanIp,
                                  uint16_t lanPort, uint32_t remoteIp,
                                  uint16_t remotePort) {
  if (!um_Flows) return nullptr;
  uint32_t now = millis();
  UsbModemFlow* result = nullptr;
  int freeIdx = -1;
  portENTER_CRITICAL(&um_FlowMux);
  for (int i = 0; i < USB_MODEM_MAX_FLOWS; i++) {
    UsbModemFlow* f = &um_Flows[i];
    if (f->state) {
      if (f->proto == proto && f->lanIp == lanIp && f->lanPort == lanPort &&
          f->remoteIp == remoteIp && f->remotePort == remotePort) {
        f->lastMs = now;
        result = f;
        break;
      }
    } else if (freeIdx < 0) {
      freeIdx = i;
    }
  }
  if (!result && freeIdx >= 0) {
    bool foundPort = false;
    uint16_t port = 0;
    for (int tries = 0; tries < 200; tries++) {
      port = um_NextPort++;
      if (um_NextPort > USB_MODEM_PORT_MAX) um_NextPort = USB_MODEM_PORT_MIN;
      bool used = false;
      for (int i = 0; i < USB_MODEM_MAX_FLOWS; i++) {
        if (um_Flows[i].state && um_Flows[i].proto == proto &&
            um_Flows[i].extPort == port) {
          used = true;
          break;
        }
      }
      if (!used) {
        foundPort = true;
        break;
      }
    }
    if (foundPort) {
      UsbModemFlow* f = &um_Flows[freeIdx];
      memset(f, 0, sizeof(UsbModemFlow));
      f->state = 1;
      f->proto = proto;
      f->lanIp = lanIp;
      f->lanPort = lanPort;
      f->remoteIp = remoteIp;
      f->remotePort = remotePort;
      f->extPort = port;
      f->lastMs = now;
      result = f;
    }
  }
  portEXIT_CRITICAL(&um_FlowMux);
  return result;
}

static bool um_FlowTakeDpi(UsbModemFlow* f) {
  if (!f) return false;
  bool take = false;
  portENTER_CRITICAL(&um_FlowMux);
  if (f->state && !f->dpiDone) {
    f->dpiDone = 1;
    take = true;
  }
  portEXIT_CRITICAL(&um_FlowMux);
  return take;
}

static void um_TcpSendOne(UsbModemFlow* flow, uint32_t staIpNet,
                          const uint8_t* hdrTpl, uint16_t thl,
                          const uint8_t* payload, uint16_t offset,
                          uint16_t segLen, uint32_t seq, uint8_t flags,
                          struct netif* netif) {
  if (!um_RawTcp || !netif || !flow) return;
  uint16_t total = (uint16_t)(thl + segLen);
  if (total > 1500) return;
  struct pbuf* p = pbuf_alloc(PBUF_TRANSPORT, total, PBUF_RAM);
  if (!p) return;
  uint8_t* dst = (uint8_t*)p->payload;
  memcpy(dst, hdrTpl, thl);
  um_PutBe16(dst + 0, flow->extPort);
  um_PutBe16(dst + 2, flow->remotePort);
  um_PutBe32(dst + 4, seq);
  dst[13] = flags;
  dst[16] = 0;
  dst[17] = 0;
  if (segLen > 0 && payload) memcpy(dst + thl, payload + offset, segLen);
  uint16_t cs = um_L4Checksum(staIpNet, flow->remoteIp, 6, dst, total);
  um_PutBe16(dst + 16, cs);
  ip_addr_t dip;
  ip_addr_t sip;
  ip_addr_set_ip4_u32_val(dip, lwip_htonl(flow->remoteIp));
  ip_addr_set_ip4_u32_val(sip, lwip_htonl(staIpNet));
  raw_sendto_if_src(um_RawTcp, p, &dip, netif, &sip);
  pbuf_free(p);
}

static void um_NatTxTcp(const uint8_t* ip, uint16_t ihl, uint16_t tot,
                        struct netif* netif, uint32_t staIpNet) {
  if (tot < ihl + 20) return;
  const uint8_t* tcp = ip + ihl;
  uint16_t l4Len = (uint16_t)(tot - ihl);
  uint16_t thl = (uint16_t)((tcp[12] >> 4) * 4);
  if (thl < 20 || thl > l4Len) return;
  uint16_t payloadLen = (uint16_t)(l4Len - thl);
  const uint8_t* payload = tcp + thl;
  uint32_t srcIpNet = um_GetBe32(ip + 12);
  uint32_t dstIpNet = um_GetBe32(ip + 16);
  uint16_t srcPort = um_GetBe16(tcp + 0);
  uint16_t dstPort = um_GetBe16(tcp + 2);
  uint32_t seq = um_GetBe32(tcp + 4);
  uint8_t flags = tcp[13];
  UsbModemFlow* flow = um_FlowAlloc(6, srcIpNet, srcPort, dstIpNet, dstPort);
  if (!flow) return;

  if (payloadLen == 0) {
    um_TcpSendOne(flow, staIpNet, tcp, thl, nullptr, 0, 0, seq, flags, netif);
    return;
  }
  if (!um_NatPayload) return;
  if (payloadLen > 1500) payloadLen = 1500;
  uint8_t* pay = um_NatPayload;
  memcpy(pay, payload, payloadLen);

  bool firstData = um_FlowTakeDpi(flow);
  uint8_t mode = firstData ? (uint8_t)um_DpiMode : (uint8_t)USB_MODEM_DPI_OFF;
  bool useSplit = false;
  if (mode != USB_MODEM_DPI_OFF && (dstPort == 80 || dstPort == 443)) {
    if (mode == USB_MODEM_DPI_SNI) {
      if (dstPort == 443) {
        uint16_t off = um_DpiFindSniHost(pay, payloadLen);
        if (off != 0xFFFF && off > 0 && off < payloadLen) {
          um_TcpSendOne(flow, staIpNet, tcp, thl, pay, 0, off, seq,
                        (uint8_t)(flags & ~0x09), netif);
          um_TcpSendOne(flow, staIpNet, tcp, thl, pay, off,
                        (uint16_t)(payloadLen - off), seq + off, flags, netif);
          return;
        }
        useSplit = true;
      } else {
        um_DpiHttpMaskHost(pay, payloadLen);
      }
    } else {
      useSplit = true;
    }
  }

  if (useSplit) {
    uint16_t sizes[USB_MODEM_DPI_MAX_SEGS];
    uint8_t n = um_DpiSplitSizes(payloadLen, sizes, USB_MODEM_DPI_MAX_SEGS);
    uint16_t off = 0;
    for (uint8_t i = 0; i < n; i++) {
      uint16_t sz = sizes[i];
      bool last = (i == (uint8_t)(n - 1));
      uint8_t fl = last ? flags : (uint8_t)(flags & ~0x09);
      um_TcpSendOne(flow, staIpNet, tcp, thl, pay, off, sz, seq + off, fl, netif);
      off = (uint16_t)(off + sz);
    }
  } else {
    um_TcpSendOne(flow, staIpNet, tcp, thl, pay, 0, payloadLen, seq, flags, netif);
  }
}

static void um_NatTxUdp(const uint8_t* ip, uint16_t ihl, uint16_t tot,
                        struct netif* netif, uint32_t staIpNet) {
  if (tot < ihl + 8 || !um_RawUdp) return;
  const uint8_t* udp = ip + ihl;
  uint16_t ulen = (uint16_t)(tot - ihl);
  uint16_t fieldLen = um_GetBe16(udp + 4);
  if (fieldLen >= 8 && fieldLen <= ulen) ulen = fieldLen;
  uint16_t origCsum = um_GetBe16(udp + 6);
  uint32_t srcIpNet = um_GetBe32(ip + 12);
  uint32_t dstIpNet = um_GetBe32(ip + 16);
  uint16_t srcPort = um_GetBe16(udp + 0);
  uint16_t dstPort = um_GetBe16(udp + 2);
  UsbModemFlow* flow = um_FlowAlloc(17, srcIpNet, srcPort, dstIpNet, dstPort);
  if (!flow) return;
  struct pbuf* p = pbuf_alloc(PBUF_TRANSPORT, ulen, PBUF_RAM);
  if (!p) return;
  uint8_t* dst = (uint8_t*)p->payload;
  memcpy(dst, udp, ulen);
  um_PutBe16(dst + 0, flow->extPort);
  um_PutBe16(dst + 2, dstPort);
  um_PutBe16(dst + 6, 0);
  if (origCsum != 0) {
    uint16_t cs = um_L4Checksum(staIpNet, dstIpNet, 17, dst, ulen);
    if (cs == 0) cs = 0xFFFF;
    um_PutBe16(dst + 6, cs);
  }
  ip_addr_t dip;
  ip_addr_t sip;
  ip_addr_set_ip4_u32_val(dip, lwip_htonl(dstIpNet));
  ip_addr_set_ip4_u32_val(sip, lwip_htonl(staIpNet));
  raw_sendto_if_src(um_RawUdp, p, &dip, netif, &sip);
  pbuf_free(p);
}

static void um_NatTxIcmp(const uint8_t* ip, uint16_t ihl, uint16_t tot,
                         struct netif* netif, uint32_t staIpNet) {
  if (tot < ihl + 8 || !um_RawIcmp) return;
  const uint8_t* icmp = ip + ihl;
  uint16_t ilen = (uint16_t)(tot - ihl);
  if (icmp[0] != 8 || icmp[1] != 0) return;
  uint32_t srcIpNet = um_GetBe32(ip + 12);
  uint32_t dstIpNet = um_GetBe32(ip + 16);
  uint16_t id = um_GetBe16(icmp + 4);
  UsbModemFlow* flow = um_FlowAlloc(1, srcIpNet, id, dstIpNet, 0);
  if (!flow) return;
  struct pbuf* p = pbuf_alloc(PBUF_TRANSPORT, ilen, PBUF_RAM);
  if (!p) return;
  uint8_t* dst = (uint8_t*)p->payload;
  memcpy(dst, icmp, ilen);
  um_PutBe16(dst + 4, flow->extPort);
  dst[2] = 0;
  dst[3] = 0;
  um_PutBe16(dst + 2, um_CsumFold(um_CsumAdd(0, dst, ilen)));
  ip_addr_t dip;
  ip_addr_t sip;
  ip_addr_set_ip4_u32_val(dip, lwip_htonl(dstIpNet));
  ip_addr_set_ip4_u32_val(sip, lwip_htonl(staIpNet));
  raw_sendto_if_src(um_RawIcmp, p, &dip, netif, &sip);
  pbuf_free(p);
}

static u8_t um_RawRecv(void* arg, struct raw_pcb* pcb, struct pbuf* p,
                       const ip_addr_t* addr) {
  (void)arg;
  (void)pcb;
  (void)addr;
  if (!um_NatReady || !um_Flows || !p || !um_NatScratch || !um_InScratch) return 0;
  if (p->tot_len < 20 || p->tot_len > 1500) return 0;
  uint16_t tot = (uint16_t)p->tot_len;
  uint8_t* pkt = um_NatScratch;
  if (pbuf_copy_partial(p, pkt, tot, 0) != tot) return 0;
  if ((pkt[0] >> 4) != 4) return 0;
  uint16_t ihl = (uint16_t)((pkt[0] & 0x0F) * 4);
  if (ihl < 20 || ihl > tot) return 0;
  uint8_t proto = pkt[9];
  uint32_t srcIpNet = um_GetBe32(pkt + 12);
  uint32_t dstIpNet = um_GetBe32(pkt + 16);
  if (srcIpNet == 0 || dstIpNet == 0) return 0;
  uint16_t l4Len = (uint16_t)(tot - ihl);
  const uint8_t* l4 = pkt + ihl;
  uint16_t sport = 0;
  uint16_t dport = 0;
  uint16_t icmpId = 0;
  if (proto == 6) {
    if (l4Len < 20) return 0;
    sport = um_GetBe16(l4 + 0);
    dport = um_GetBe16(l4 + 2);
  } else if (proto == 17) {
    if (l4Len < 8) return 0;
    sport = um_GetBe16(l4 + 0);
    dport = um_GetBe16(l4 + 2);
  } else if (proto == 1) {
    if (l4Len < 8) return 0;
    if (l4[0] != 0 || l4[1] != 0) return 0;
    icmpId = um_GetBe16(l4 + 4);
  } else {
    return 0;
  }

  UsbModemFlow* flow = nullptr;
  uint32_t now = millis();
  portENTER_CRITICAL(&um_FlowMux);
  for (int i = 0; i < USB_MODEM_MAX_FLOWS; i++) {
    UsbModemFlow* f = &um_Flows[i];
    if (!f->state || f->proto != proto || f->remoteIp != srcIpNet) continue;
    if (proto == 6 || proto == 17) {
      if (f->remotePort == sport && f->extPort == dport) {
        f->lastMs = now;
        flow = f;
        break;
      }
    } else {
      if (f->extPort == icmpId) {
        f->lastMs = now;
        flow = f;
        break;
      }
    }
  }
  uint32_t lanIp = 0;
  uint16_t lanPort = 0;
  if (flow) {
    lanIp = flow->lanIp;
    lanPort = flow->lanPort;
  }
  portEXIT_CRITICAL(&um_FlowMux);
  if (!flow) return 0;

  uint16_t flen = (uint16_t)(14 + tot);
  if (flen < 60) flen = 60;
  if (flen > USB_MODEM_SCRATCH_SIZE - 4) return 1;
  uint8_t* out = um_InScratch;
  memset(out, 0, flen);
  memcpy(out + 0, um_HostMac, 6);
  memcpy(out + 6, tud_network_mac_address, 6);
  um_PutBe16(out + 12, 0x0800);
  uint8_t* oip = out + 14;
  memcpy(oip, pkt, tot);
  uint32_t gw = USB_MODEM_IP_GW;
  um_PutBe32(oip + 12, gw);
  um_PutBe32(oip + 16, lanIp);
  um_IpChecksumStore(oip, ihl);
  uint8_t* ol4 = oip + ihl;
  if (proto == 6) {
    um_PutBe16(ol4 + 0, sport);
    um_PutBe16(ol4 + 2, lanPort);
    ol4[16] = 0;
    ol4[17] = 0;
    um_PutBe16(ol4 + 16, um_L4Checksum(gw, lanIp, 6, ol4, l4Len));
  } else if (proto == 17) {
    um_PutBe16(ol4 + 0, sport);
    um_PutBe16(ol4 + 2, lanPort);
    if (um_GetBe16(l4 + 6) != 0) {
      um_PutBe16(ol4 + 6, 0);
      uint16_t cs = um_L4Checksum(gw, lanIp, 17, ol4, l4Len);
      if (cs == 0) cs = 0xFFFF;
      um_PutBe16(ol4 + 6, cs);
    } else {
      um_PutBe16(ol4 + 6, 0);
    }
  } else {
    um_PutBe16(ol4 + 4, lanPort);
    ol4[2] = 0;
    ol4[3] = 0;
    um_PutBe16(ol4 + 2, um_CsumFold(um_CsumAdd(0, ol4, l4Len)));
  }
  um_RingPush(&um_TxRing, out, flen);
  return 1;
}

static void um_NatTxCb(void* arg) {
  UsbModemNatMsg* msg = (UsbModemNatMsg*)arg;
  if (!msg) return;
  if (!um_NatReady || !um_Running || msg->len < 34) {
    um_NatMsgFree(msg);
    return;
  }
  uint8_t* f = msg->frame;
  if (um_GetBe16(f + 12) != 0x0800) {
    um_NatMsgFree(msg);
    return;
  }
  const uint8_t* ip = f + 14;
  uint16_t plen = (uint16_t)(msg->len - 14);
  if (plen < 20 || (ip[0] >> 4) != 4) {
    um_NatMsgFree(msg);
    return;
  }
  uint16_t ihl = (uint16_t)((ip[0] & 0x0F) * 4);
  if (ihl < 20 || ihl > plen) {
    um_NatMsgFree(msg);
    return;
  }
  uint16_t tot = um_GetBe16(ip + 2);
  if (tot < ihl || tot > plen) {
    um_NatMsgFree(msg);
    return;
  }
  struct netif* netif = um_FindStaNetif();
  if (!netif) {
    um_NatMsgFree(msg);
    return;
  }
  uint32_t staIpNet = lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(netif)));
  uint8_t proto = ip[9];
  if (proto == 6) um_NatTxTcp(ip, ihl, tot, netif, staIpNet);
  else if (proto == 17) um_NatTxUdp(ip, ihl, tot, netif, staIpNet);
  else if (proto == 1) um_NatTxIcmp(ip, ihl, tot, netif, staIpNet);
  um_NatMsgFree(msg);
}

static void um_NatStartCb(void* arg) {
  (void)arg;
  if (!um_RawTcp) {
    um_RawTcp = raw_new((u8_t)6);
    if (um_RawTcp) {
      raw_recv(um_RawTcp, um_RawRecv, nullptr);
      raw_bind(um_RawTcp, IP_ADDR_ANY);
    }
  }
  if (!um_RawUdp) {
    um_RawUdp = raw_new((u8_t)17);
    if (um_RawUdp) {
      raw_recv(um_RawUdp, um_RawRecv, nullptr);
      raw_bind(um_RawUdp, IP_ADDR_ANY);
    }
  }
  if (!um_RawIcmp) {
    um_RawIcmp = raw_new((u8_t)1);
    if (um_RawIcmp) {
      raw_recv(um_RawIcmp, um_RawRecv, nullptr);
      raw_bind(um_RawIcmp, IP_ADDR_ANY);
    }
  }
  um_NatReady = (um_RawTcp && um_RawUdp && um_RawIcmp);
  um_NatStartDone = true;
}

static void um_NatStopCb(void* arg) {
  (void)arg;
  um_NatReady = false;
  if (um_RawTcp) {
    raw_remove(um_RawTcp);
    um_RawTcp = nullptr;
  }
  if (um_RawUdp) {
    raw_remove(um_RawUdp);
    um_RawUdp = nullptr;
  }
  if (um_RawIcmp) {
    raw_remove(um_RawIcmp);
    um_RawIcmp = nullptr;
  }
  um_NatStopDone = true;
}

// NAT raw-PCB start/stop is driven asynchronously from usbModemService()
// via tcpip_try_callback() (see um_ServiceNat below); loop() never waits on
// the lwIP tcpip thread.

// ---------------------------------------------------------------------------
// NVS configuration
// ---------------------------------------------------------------------------
static const char* um_DpiName(UsbModemDpiMode m) {
  if (m == USB_MODEM_DPI_SPLIT) return "Split";
  if (m == USB_MODEM_DPI_SNI) return "SNI";
  return "OFF";
}

static const char* um_ProtoName(uint8_t p) {
  return (p == USB_MODEM_PROTO_NCM) ? "NCM" : "RNDIS";
}

static int8_t um_HexNibble(char c) {
  if (c >= '0' && c <= '9') return (int8_t)(c - '0');
  if (c >= 'a' && c <= 'f') return (int8_t)(c - 'a' + 10);
  if (c >= 'A' && c <= 'F') return (int8_t)(c - 'A' + 10);
  return -1;
}

// Strict MAC text parser: exactly 12 hex digits, optionally grouped as
// XX:XX:XX:XX:XX:XX or XX-XX-XX-XX-XX-XX (separator style consistent).
// Rejects multicast/broadcast and all-zero addresses.
static bool um_ParseMacText(const char* text, uint8_t out[6]) {
  if (!text || !out) return false;
  size_t len = strlen(text);
  if (len != 12 && len != 17) return false;
  uint8_t nib[12];
  uint8_t n = 0;
  char sep = 0;
  for (size_t i = 0; i < len; i++) {
    char c = text[i];
    if (len == 17 && (i == 2 || i == 5 || i == 8 || i == 11 || i == 14)) {
      if (c != ':' && c != '-') return false;
      if (sep == 0) sep = c;
      else if (c != sep) return false;
      continue;
    }
    int8_t v = um_HexNibble(c);
    if (v < 0 || n >= 12) return false;
    nib[n++] = (uint8_t)v;
  }
  if (n != 12) return false;
  uint8_t mac[6];
  for (uint8_t i = 0; i < 6; i++) {
    mac[i] = (uint8_t)((nib[i * 2] << 4) | nib[i * 2 + 1]);
  }
  if ((mac[0] & 0x01) != 0) return false;          // multicast / broadcast
  bool allZero = true;
  for (uint8_t i = 0; i < 6; i++) {
    if (mac[i] != 0x00) allZero = false;
  }
  if (allZero) return false;
  memcpy(out, mac, 6);
  return true;
}

static bool um_ApplyMacToUsb() {
  memcpy(tud_network_mac_address, um_Mac, 6);
  static const char hexDigits[] = "0123456789ABCDEF";
  for (uint8_t i = 0; i < 6; i++) {
    um_SerialStr[i * 2] = hexDigits[(um_Mac[i] >> 4) & 0x0F];
    um_SerialStr[i * 2 + 1] = hexDigits[um_Mac[i] & 0x0F];
  }
  um_SerialStr[12] = '\0';
  um_StringTable[3] = um_SerialStr;
  return true;
}

static bool um_ApplyMacToSta() {
  if (!wtWifiOn) return false;
  esp_err_t err = esp_wifi_set_mac(WIFI_IF_STA, um_Mac);
  return err == ESP_OK;
}

static void um_SaveMac() {
  char macText[18];
  macToText(um_Mac, macText, sizeof(macText), false);
  Preferences p;
  if (p.begin(USB_MODEM_CFG_NS, false)) {
    p.putString(USB_MODEM_KEY_MAC, macText);
    p.end();
  }
}

static void um_LoadConfig() {
  memcpy(um_Mac, UM_DEFAULT_MAC, 6);
  Preferences p;
  if (p.begin(USB_MODEM_CFG_NS, true)) {
    uint8_t dpi = p.getUChar(USB_MODEM_KEY_DPI, (uint8_t)USB_MODEM_DPI_OFF);
    uint8_t proto = p.getUChar(USB_MODEM_KEY_PROTO, (uint8_t)USB_MODEM_PROTO_RNDIS);
    String macStr = p.getString(USB_MODEM_KEY_MAC, "");
    p.end();
    if (dpi > (uint8_t)USB_MODEM_DPI_SNI) dpi = USB_MODEM_DPI_OFF;
    if (proto > (uint8_t)USB_MODEM_PROTO_NCM) proto = USB_MODEM_PROTO_RNDIS;
    um_DpiMode = (UsbModemDpiMode)dpi;
    um_UsbProto = proto;
    if (macStr.length() > 0) {
      uint8_t parsed[6];
      if (um_ParseMacText(macStr.c_str(), parsed)) memcpy(um_Mac, parsed, 6);
    }
  }
  um_ApplyMacToUsb();
}

static void um_SaveDpiMode() {
  Preferences p;
  if (p.begin(USB_MODEM_CFG_NS, false)) {
    p.putUChar(USB_MODEM_KEY_DPI, (uint8_t)um_DpiMode);
    p.end();
  }
}

static void um_SaveUsbProto() {
  Preferences p;
  if (p.begin(USB_MODEM_CFG_NS, false)) {
    p.putUChar(USB_MODEM_KEY_PROTO, um_UsbProto);
    p.end();
  }
}

static bool um_LoadWifiCreds(char* ssid, size_t ssidSize,
                             char* pass, size_t passSize) {
  if (!ssid || !pass) return false;
  ssid[0] = '\0';
  pass[0] = '\0';
  Preferences p;
  if (!p.begin(USB_MODEM_CFG_NS, true)) return false;
  String s = p.getString("wifi_ssid", "");
  String pw = p.getString("wifi_pass", "");
  p.end();
  if (s.length() == 0) return false;
  copyText(ssid, ssidSize, s.c_str());
  copyText(pass, passSize, pw.c_str());
  return ssid[0] != '\0';
}

static void um_SaveWifiCreds(const char* ssid, const char* pass) {
  if (!ssid || !ssid[0]) return;
  Preferences p;
  if (p.begin(USB_MODEM_CFG_NS, false)) {
    p.putString("wifi_ssid", ssid);
    p.putString("wifi_pass", pass ? pass : "");
    p.end();
  }
}

static bool um_SavedWifiExists() {
  Preferences p;
  if (!p.begin(USB_MODEM_CFG_NS, true)) return false;
  String ssid = p.getString("wifi_ssid", "");
  p.end();
  return ssid.length() > 0;
}

static void um_ClearWifiCreds() {
  Preferences p;
  if (p.begin(USB_MODEM_CFG_NS, false)) {
    p.remove("wifi_ssid");
    p.remove("wifi_pass");
    p.end();
  }
}

static void um_ForgetSavedWifi() {
  um_ClearWifiCreds();
  WiFi.disconnect(true);
  if (um_WifiIndex > 0) um_WifiIndex--;
  Serial.println("USB MODEM: saved Wi-Fi cleared");
  showMessage("WIFI", "Saved Wi-Fi cleared!", "", MODE_USB_MODEM_WIFI_SCAN, 2200);
}

static void um_SetNotice(const char* text) {
  copyText(um_Notice, sizeof(um_Notice), text ? text : "");
  um_NoticeUntil = millis() + USB_MODEM_NOTICE_MS;
  uiDirty = true;
}

static bool um_NoticeActive() {
  return um_Notice[0] != '\0' &&
         (int32_t)(millis() - um_NoticeUntil) < 0;
}

// ---------------------------------------------------------------------------
// PSRAM bridge buffers and USB lifecycle
// ---------------------------------------------------------------------------
static void um_FreeBuffers() {
  if (um_RxRing.slots) { free(um_RxRing.slots); um_RxRing.slots = nullptr; }
  if (um_TxRing.slots) { free(um_TxRing.slots); um_TxRing.slots = nullptr; }
  if (um_UsbRxBuf) { free(um_UsbRxBuf); um_UsbRxBuf = nullptr; }
  if (um_UsbTxBuf) { free(um_UsbTxBuf); um_UsbTxBuf = nullptr; }
  if (um_Flows) { free(um_Flows); um_Flows = nullptr; }
  if (um_PktScratch) { free(um_PktScratch); um_PktScratch = nullptr; }
  if (um_NatScratch) { free(um_NatScratch); um_NatScratch = nullptr; }
  if (um_NatPayload) { free(um_NatPayload); um_NatPayload = nullptr; }
  if (um_InScratch) { free(um_InScratch); um_InScratch = nullptr; }
  if (um_NatMsgs) {
    um_NatMsgPoolReset();
    free(um_NatMsgs);
    um_NatMsgs = nullptr;
  }
  um_RingReset(&um_RxRing);
  um_RingReset(&um_TxRing);
  um_RxRing.head = 0; um_RxRing.tail = 0;
  um_TxRing.head = 0; um_TxRing.tail = 0;
}

static bool um_AllocBuffers() {
  um_FreeBuffers();
  um_RxRing.slots = (UsbModemRingSlot*)ps_malloc(
      sizeof(UsbModemRingSlot) * USB_MODEM_RING_SLOTS);
  um_TxRing.slots = (UsbModemRingSlot*)ps_malloc(
      sizeof(UsbModemRingSlot) * USB_MODEM_RING_SLOTS);
  um_UsbRxBuf = (uint8_t*)ps_malloc(USB_MODEM_USB_RX_SIZE);
  um_UsbTxBuf = (uint8_t*)ps_malloc(USB_MODEM_USB_TX_SIZE);
  um_Flows = (UsbModemFlow*)ps_malloc(sizeof(UsbModemFlow) * USB_MODEM_MAX_FLOWS);
  um_PktScratch = (uint8_t*)ps_malloc(USB_MODEM_SCRATCH_SIZE);
  um_NatScratch = (uint8_t*)ps_malloc(USB_MODEM_SCRATCH_SIZE);
  um_NatPayload = (uint8_t*)ps_malloc(USB_MODEM_SCRATCH_SIZE);
  um_InScratch = (uint8_t*)ps_malloc(USB_MODEM_SCRATCH_SIZE);
  um_NatMsgs = (UsbModemNatMsg*)ps_malloc(
      sizeof(UsbModemNatMsg) * USB_MODEM_NAT_MSG_SLOTS);
  if (!um_RxRing.slots || !um_TxRing.slots || !um_UsbRxBuf ||
      !um_UsbTxBuf || !um_Flows || !um_PktScratch || !um_NatScratch ||
      !um_NatPayload || !um_InScratch || !um_NatMsgs) {
    um_FreeBuffers();
    return false;
  }
  um_RxRing.head = 0; um_RxRing.tail = 0;
  um_TxRing.head = 0; um_TxRing.tail = 0;
  um_FlowsReset();
  um_NatMsgPoolReset();
  return true;
}

// ---------------------------------------------------------------------------
// Bridge worker task: drains the USB RX ring and handles ARP / DHCP / local
// ICMP plus bounded NAT queue submission, so TinyUSB and loop() never wait.
// ---------------------------------------------------------------------------
static void um_BridgeTaskFn(void* arg) {
  (void)arg;
  while (!um_BridgeStopReq && um_Running) {
    uint8_t idx = 0;
    for (uint8_t budget = 0; budget < 16 && um_Running && !um_BridgeStopReq;
         budget++) {
      const UsbModemRingSlot* slot = um_RingPeek(&um_RxRing, &idx);
      if (!slot) break;
      um_HandleRxFrame(slot->data, slot->len);
      um_RingConsume(&um_RxRing, idx);
    }
    // 1 ms tick breather: bound CPU share even under a continuous RX burst so
    // loop()/UI/TinyUSB TX always make progress.
    vTaskDelay(1);
  }
  um_BridgeAlive = false;
  um_BridgeTask = nullptr;
  vTaskDelete(nullptr);
}

static bool um_BridgeStart() {
  if (um_BridgeAlive) return true;
  um_BridgeStopReq = false;
  um_BridgeAlive = true;
  BaseType_t created = xTaskCreatePinnedToCore(
      um_BridgeTaskFn, "umbridge", 6144, nullptr, 1, &um_BridgeTask, 0);
  if (created != pdPASS) {
    um_BridgeAlive = false;
    um_BridgeTask = nullptr;
    return false;
  }
  return true;
}

static void um_BridgeStop() {
  um_BridgeStopReq = true;
}

// ---------------------------------------------------------------------------
// Nonblocking USB PHY routing state machine. Every former delay() is a timer
// phase serviced from loop(), keeping TinyUSB and the bridge responsive.
// ---------------------------------------------------------------------------
static void um_UsbRouteOtgBegin() {
  // Release USB-Serial/JTAG, then wait before switching the shared PHY.
  usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_LL_INTR_MASK);
  usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_LL_INTR_MASK);
  REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG,
              USB_SERIAL_JTAG_USB_PAD_ENABLE | USB_SERIAL_JTAG_DP_PULLUP);
}

static void um_UsbRouteOtgEnd() {
  REG_CLR_BIT(RTC_CNTL_USB_CONF_REG,
              RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL |
              RTC_CNTL_USB_PAD_ENABLE);
  REG_CLR_BIT(USB_WRAP_OTG_CONF_REG, USB_WRAP_PHY_SEL);
  REG_SET_BIT(USB_WRAP_OTG_CONF_REG, USB_WRAP_USB_PAD_ENABLE);
  REG_SET_BIT(RTC_CNTL_USB_CONF_REG,
              RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL);
}

static void um_UsbRouteJtagPinsLow() {
  REG_CLR_BIT(USB_WRAP_OTG_CONF_REG, USB_WRAP_USB_PAD_ENABLE);
  REG_CLR_BIT(RTC_CNTL_USB_CONF_REG,
              RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL |
              RTC_CNTL_USB_PAD_ENABLE);
  REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG,
              USB_SERIAL_JTAG_PHY_SEL | USB_SERIAL_JTAG_USB_PAD_ENABLE);
  pinMode(USBPHY_DM_NUM, OUTPUT_OPEN_DRAIN);
  pinMode(USBPHY_DP_NUM, OUTPUT_OPEN_DRAIN);
  digitalWrite(USBPHY_DM_NUM, LOW);
  digitalWrite(USBPHY_DP_NUM, LOW);
}

static void um_UsbRouteJtagRegs() {
  REG_SET_BIT(RTC_CNTL_USB_CONF_REG, RTC_CNTL_SW_HW_USB_PHY_SEL);
  REG_CLR_BIT(RTC_CNTL_USB_CONF_REG,
              RTC_CNTL_SW_USB_PHY_SEL | RTC_CNTL_USB_PAD_ENABLE);
  REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG,
              USB_SERIAL_JTAG_PHY_SEL | USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
  REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG,
              USB_SERIAL_JTAG_DP_PULLUP | USB_SERIAL_JTAG_USB_PAD_ENABLE);
  usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_LL_INTR_MASK);
  usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_LL_INTR_MASK);
}

static void um_UsbRouteJtagPadOn() {
  SET_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_USB_PAD_ENABLE);
}

static bool um_UsbKickStart() {
  USB.VID(0x303A);
  USB.PID(USB_MODEM_PROTO_RNDIS_DEV);
  USB.productName("KKOS USB Modem");
  USB.manufacturerName("KKAZILAEV");
  USB.firmwareVersion(0x0190);
  USB.usbVersion(0x0200);
  USB.usbPower(500);
  USB.usbAttributes(0x80);
  USB.usbClass(0xEF);
  USB.usbSubClass(0x02);
  USB.usbProtocol(0x01);
  if (!USB.begin()) {
    Serial.println("USB Modem: USB.begin failed");
    return false;
  }
  um_UsbStarted = true;
  um_ClassStateClear();
  um_RxOutBusy = false;
  um_UsbRouteOtgBegin();
  um_UsbPhase = UM_USB_OTG_WAIT;
  um_UsbPhaseAt = millis() + 500UL;
#ifdef WT_RAW_SELFTEST
  um_StNeedConsoleRestore = true;
#endif
  return true;
}

static void um_UsbKickStop(bool reenum) {
  (void)reenum;
  if (um_UsbPhase == UM_USB_UP || um_UsbPhase == UM_USB_OTG_WAIT) {
    if (tud_inited()) tud_disconnect();
    um_UsbPhase = UM_USB_DETACH_WAIT;
    um_UsbPhaseAt = millis() + 120UL;
  }
  // If already in a detach/JTAG phase, the running sequence completes at
  // UM_USB_IDLE; um_ReenumActive decides whether OTG is kicked again.
}

static void um_ServiceUsbPhase() {
  if (um_UsbPhase == UM_USB_IDLE) return;
  if ((int32_t)(millis() - um_UsbPhaseAt) < 0) return;
  switch (um_UsbPhase) {
    case UM_USB_OTG_WAIT:
      um_UsbRouteOtgEnd();
      if (tud_inited()) tud_connect();
      um_UsbPhase = UM_USB_UP;
      if (um_UsbReenumLog) {
        um_UsbReenumLog = false;
        Serial.println("USB MODEM: USB re-enumerated");
      }
      break;
    case UM_USB_DETACH_WAIT:
      if (um_NotifOpened) {
        usbd_edpt_close(0, um_NotifEp);
        um_NotifOpened = false;
      }
      if (um_OutOpened) {
        usbd_edpt_close(0, um_OutEp);
        um_OutOpened = false;
      }
      if (um_InOpened) {
        usbd_edpt_close(0, um_InEp);
        um_InOpened = false;
      }
      um_ClassStateClear();
      um_RxOutBusy = false;
      um_UsbStarted = false;
      um_UsbRouteJtagPinsLow();
      um_UsbPhase = UM_USB_JTAG_PINS_WAIT;
      um_UsbPhaseAt = millis() + 200UL;
      break;
    case UM_USB_JTAG_PINS_WAIT:
      um_UsbRouteJtagRegs();
      um_UsbPhase = UM_USB_JTAG_ROUTE_WAIT;
      um_UsbPhaseAt = millis() + 80UL;
      break;
    case UM_USB_JTAG_ROUTE_WAIT:
      um_UsbRouteJtagPadOn();
      um_UsbPhase = UM_USB_JTAG_SETTLE;
      um_UsbPhaseAt = millis() + 500UL;
      break;
    case UM_USB_JTAG_SETTLE:
      um_UsbPhase = UM_USB_IDLE;
      if (um_ReenumActive && um_Running && !um_Stopping) {
        um_ReenumActive = false;
        um_RingReset(&um_RxRing);
        um_RingReset(&um_TxRing);
        if (um_UsbKickStart()) {
          um_UsbReenumLog = true;
        } else {
          Serial.println("USB MODEM: USB restart failed");
          um_SetNotice("USB error");
        }
      }
      break;
    default:
      break;
  }
}

static void um_ServiceNat() {
  if (um_Starting) {
    if (!um_NatStartPosted) {
      um_NatStartDone = false;
      if (tcpip_try_callback(um_NatStartCb, nullptr) == ERR_OK) {
        um_NatStartPosted = true;
        um_NatStarted = true;
      }
    }
  } else if (um_Stopping) {
    if (!um_NatStopDone) {
      if (!um_NatStarted) {
        um_NatStopDone = true;
      } else if (!um_NatStopPosted) {
        if (tcpip_try_callback(um_NatStopCb, nullptr) == ERR_OK) {
          um_NatStopPosted = true;
        }
      }
    } else if (um_NatInFlight == 0) {
      um_NatStarted = false;
    }
  }
}

#ifdef WT_RAW_SELFTEST
static bool um_StConsoleUp() {
  // HWCDC Serial only drains while USB-Serial/JTAG owns the shared PHY.
  return !um_UsbStarted && um_UsbPhase == UM_USB_IDLE;
}
#endif

static void um_StartFailed(const char* notice, const char* tag) {
  um_SetNotice(notice);
#ifdef WT_RAW_SELFTEST
  if (um_StConsoleUp()) {
    Serial.printf("ST USB start failed: %s\n", tag);
  }
#endif
  um_Starting = false;
  um_BeginStop(false);
}

static void um_ServiceStartStop() {
  uint32_t now = millis();
  if (um_Starting) {
    if (um_NatStartDone && !um_NatReady) {
      um_StartFailed("NAT error", "nat");
      return;
    }
    if ((uint32_t)(now - um_StartAcceptedMs) >= 6000UL) {
      const char* tag = (um_UsbPhase == UM_USB_UP) ? "bridge" : "usb";
      um_StartFailed((um_UsbPhase == UM_USB_UP) ? "Bridge error" : "USB error",
                     tag);
      return;
    }
    if (um_NatStartDone && um_NatReady && um_UsbPhase == UM_USB_UP) {
      if (!um_BridgeStart()) {
        um_StartFailed("Bridge error", "bridge");
        return;
      }
      um_Starting = false;
#ifdef WT_RAW_SELFTEST
      um_StStartMs = millis();
      if (um_StConsoleUp()) {
        Serial.printf("ST USB start: buffers=ok nat=ok proto=%s\n",
                      um_ProtoName(um_UsbProto));
      }
#endif
      char ssid[33];
      char pass[65];
      if (um_LoadWifiCreds(ssid, sizeof(ssid), pass, sizeof(pass))) {
        if (WiFi.status() != WL_CONNECTED) {
          (void)um_WifiConnectStart(ssid, pass);
        }
      } else {
        um_SetNotice("Set Wi-Fi (item 2)");
      }
      uiDirty = true;
    }
  }
  if (um_Stopping) {
    if (um_UsbPhase == UM_USB_IDLE && !um_BridgeAlive &&
        um_NatStopDone && !um_NatStarted && um_NatInFlight == 0) {
      um_FinishStop();
    }
  }
}

static void um_FinishStop() {
#ifdef WT_RAW_SELFTEST
  bool wasAuto = um_StAutoStop;
  bool restoreConsole = um_StNeedConsoleRestore;
  um_StRunActive = false;
  um_StNeedConsoleRestore = false;
#endif
  um_FreeBuffers();
  um_Running = false;
  um_Starting = false;
  um_Stopping = false;
  um_ReenumActive = false;
  um_UsbReenumLog = false;
  um_UsbPhase = UM_USB_IDLE;
  um_UsbStarted = false;
  um_NatReady = false;
  um_NatStarted = false;
  um_NatStartPosted = false;
  um_NatStopPosted = false;
  um_NatStartDone = false;
  um_NatStopDone = false;
  um_NatInFlight = 0;
  um_WifiConnecting = false;
  um_WifiJoinActive = false;
  um_WifiJoinPhase = 0;
  um_WifiPendingPass[0] = '\0';
  um_RxPackets = 0;
  um_TxPackets = 0;
  um_RxBytes = 0;
  um_TxBytes = 0;
  if (um_StopNoticePending) {
    um_StopNoticePending = false;
    um_SetNotice("Modem stopped");
  }
#ifdef WT_RAW_SELFTEST
  if (wasAuto) {
    if (mode == MODE_USB_MODEM_STATUS) {
      setMode(MODE_USB_MODEM_MENU);
      um_MenuIndex = 0;
    }
    uiDirty = true;
  }
  if (restoreConsole) {
    // Serial console is re-armed from usbModemService() once the JTAG PHY has
    // settled; never delay here.
    um_StRestorePending = true;
    um_StRestoreAtMs = millis() + 1500UL;
    um_StAutoStop = wasAuto;
  } else {
    um_StAutoStop = false;
  }
#endif
  uiDirty = true;
}

static void um_BeginStop(bool notice) {
  if (um_Stopping) {
    if (notice) um_StopNoticePending = true;
    return;
  }
  if (!um_Running && !um_Starting && !um_BridgeAlive &&
      um_UsbPhase == UM_USB_IDLE) {
    um_StopNoticePending = false;
    if (um_NatMsgs) um_FreeBuffers();
    if (notice) um_SetNotice("Modem stopped");
    return;
  }
  um_StopNoticePending = notice;
  um_Running = false;
  um_Starting = false;
  um_Stopping = true;
  um_ReenumActive = false;
  um_UsbReenumLog = false;
  um_NatReady = false;
  um_NatStopPosted = false;
  um_NatStopDone = false;
  um_WifiConnecting = false;
  um_WifiJoinActive = false;
  um_BridgeStop();
  um_UsbKickStop(false);
}

static void um_StopModem() {
  um_BeginStop(false);
}

static bool um_StartModem() {
  if (um_Running || um_Starting || um_Stopping || um_BridgeAlive ||
      um_UsbPhase != UM_USB_IDLE) return false;
  um_LoadConfig();
  if (!um_AllocBuffers()) {
    um_SetNotice("No PSRAM");
#ifdef WT_RAW_SELFTEST
    if (um_StConsoleUp()) Serial.println("ST USB start failed: buffers");
#endif
    return false;
  }
  um_RxPackets = 0;
  um_TxPackets = 0;
  um_RxBytes = 0;
  um_TxBytes = 0;
  um_RxDrops = 0;
  um_TxDrops = 0;
  um_NatDrops = 0;
  um_WifiConnecting = false;
  um_WifiJoinActive = false;
  um_WifiRetryAtMs = 0;
  um_ScanActive = false;
  um_SessionActive = true;
  um_NatReady = false;
  um_NatStarted = false;
  um_NatStartDone = false;
  um_NatStopDone = false;
  um_NatStartPosted = false;
  um_NatStopPosted = false;
  um_NatInFlight = 0;
  um_NatMsgPoolReset();
  um_ApplyMacToUsb();
  if (!wifiStart()) {
    um_FreeBuffers();
    um_SetNotice("Wi-Fi error");
#ifdef WT_RAW_SELFTEST
    if (um_StConsoleUp()) Serial.println("ST USB start failed: wifi");
#endif
    return false;
  }
  um_ApplyMacToSta();
  um_Running = true;
  um_Starting = true;
  um_Stopping = false;
  um_ReenumActive = false;
  um_StopNoticePending = false;
  um_StartAcceptedMs = millis();
  if (!um_UsbKickStart()) {
    um_Running = false;
    um_Starting = false;
    um_FreeBuffers();
    um_SetNotice("USB error");
#ifdef WT_RAW_SELFTEST
    if (um_StConsoleUp()) Serial.println("ST USB start failed: usb");
#endif
    return false;
  }
#ifdef WT_RAW_SELFTEST
  um_StRunActive = true;
  um_StStartMs = millis();
  um_StAutoStop = false;
  um_StRestorePending = false;
#endif
  return true;
}

static void um_ReenumerateUsb() {
  if (!um_Running || um_Stopping) return;
  if (um_UsbPhase == UM_USB_IDLE) {
    um_RingReset(&um_RxRing);
    um_RingReset(&um_TxRing);
    if (!um_UsbKickStart()) {
      Serial.println("USB MODEM: USB restart failed");
      um_SetNotice("USB error");
    }
    return;
  }
  um_ReenumActive = true;
  um_UsbKickStop(false);
}

// ---------------------------------------------------------------------------
// MAC actions: persisted to kkos_cfg/um_mac and applied to USB + Wi-Fi STA
// ---------------------------------------------------------------------------
void usbModemMacRandom() {
  uint8_t mac[6];
  bool valid = false;
  for (uint8_t tries = 0; tries < 8; tries++) {
    randomMac(mac);
    mac[0] = (uint8_t)((mac[0] & 0xFE) | 0x02);   // local unicast guard
    bool allZero = true;
    for (uint8_t i = 0; i < 6; i++) {
      if (mac[i] != 0x00) allZero = false;
    }
    if (!allZero) {
      valid = true;
      break;
    }
  }
  if (!valid) return;                            // practically unreachable
  memcpy(um_Mac, mac, 6);
  um_SaveMac();
  um_ApplyMacToUsb();
  bool staOk = um_ApplyMacToSta();
  char text[18];
  macToText(um_Mac, text, sizeof(text), false);
  char notice[24];
  snprintf(notice, sizeof(notice), "MAC %s", text);
  um_SetNotice(notice);
  if (um_Running) um_ReenumerateUsb();
  setMode(MODE_USB_MODEM_MENU);
  uiDirty = true;
  Serial.printf("USB MODEM: MAC random %s sta=%d running=%d\n",
                text, (int)staOk, (int)um_Running);
}

void usbModemMacManual(const char* value) {
  uint8_t parsed[6];
  if (!um_ParseMacText(value, parsed)) {
    um_SetNotice("MAC invalid");
    setMode(MODE_USB_MODEM_MENU);
    uiDirty = true;
    Serial.printf("USB MODEM: MAC invalid '%s'\n", value ? value : "");
    return;
  }
  memcpy(um_Mac, parsed, 6);
  um_SaveMac();
  um_ApplyMacToUsb();
  bool staOk = um_ApplyMacToSta();
  char text[18];
  macToText(um_Mac, text, sizeof(text), false);
  char notice[24];
  snprintf(notice, sizeof(notice), "MAC %s", text);
  um_SetNotice(notice);
  if (um_Running) um_ReenumerateUsb();
  setMode(MODE_USB_MODEM_MENU);
  uiDirty = true;
  Serial.printf("USB MODEM: MAC manual %s sta=%d running=%d\n",
                text, (int)staOk, (int)um_Running);
}

// ---------------------------------------------------------------------------
// Wi-Fi connect / scan helpers
// ---------------------------------------------------------------------------
static bool um_WifiHasIp() {
  if (WiFi.status() != WL_CONNECTED) return false;
  IPAddress ip = WiFi.localIP();
  return (ip[0] | ip[1] | ip[2] | ip[3]) != 0;
}

static bool um_WifiConnectStart(const char* ssid, const char* pass) {
  if (!ssid || !ssid[0]) return false;
  if (!wifiStart()) return false;
  um_ApplyMacToSta();
  copyText(um_WifiPendingSsid, sizeof(um_WifiPendingSsid), ssid);
  WiFi.begin(ssid, pass ? pass : "");
  um_WifiConnecting = true;
  um_WifiConnectMs = millis();
  return true;
}

// Nonblocking Wi-Fi scan: scanNetworks(true) starts the driver scan, the
// result is collected from usbModemService() via um_ServiceWifiScan().
static void um_CollectScan(int16_t n) {
  um_ApCount = 0;
  for (int i = 0; i < n && um_ApCount < USB_MODEM_WIFI_AP_MAX; i++) {
    String origStr = WiFi.SSID(i);
    if (origStr.length() == 0) continue;
    const char* orig = origStr.c_str();
    bool dup = false;
    for (uint8_t j = 0; j < um_ApCount; j++) {
      if (strcmp(um_ApOrig[j], orig) == 0) {
        dup = true;
        break;
      }
    }
    if (dup) continue;

    String ascii = translitUtf8ToAscii(origStr);
    char disp[33];
    copyText(disp, sizeof(disp), ascii.c_str());
    sanitizeText(disp);
    if (!disp[0]) copyText(disp, sizeof(disp), "(hidden)");
    uint8_t idx = um_ApCount++;
    copyText(um_ApName[idx], sizeof(um_ApName[idx]), disp);
    copyText(um_ApOrig[idx], sizeof(um_ApOrig[idx]), orig);
    um_ApRssi[idx] = (int8_t)WiFi.RSSI(i);
    um_ApEnc[idx] = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN) ? 1 : 0;
  }
  WiFi.scanDelete();
  um_WifiIndex = 0;
  um_WifiTop = 0;
  Serial.printf("USB MODEM: scan done %u APs\n", (unsigned)um_ApCount);
  setMode(MODE_USB_MODEM_WIFI_SCAN);
  uiDirty = true;
}

static void um_WifiScanStart() {
  um_ScanActive = false;
  WiFi.scanDelete();
  if (!wifiStart()) {
    um_SetNotice("NO WIFI");
    setMode(MODE_USB_MODEM_MENU);
    uiDirty = true;
    return;
  }
  um_ApplyMacToSta();
  int16_t n = WiFi.scanNetworks(true, true);
  if (n == WIFI_SCAN_RUNNING) {
    um_ScanActive = true;
    um_ScanStartMs = millis();
    um_ApCount = 0;
    um_WifiIndex = 0;
    um_WifiTop = 0;
    setMode(MODE_USB_MODEM_WIFI_SCAN);
    uiDirty = true;
    Serial.println("USB MODEM: scan start");
    return;
  }
  if (n >= 0) {
    um_CollectScan(n);
    return;
  }
  um_SetNotice("Scan failed");
  setMode(MODE_USB_MODEM_MENU);
  uiDirty = true;
  Serial.println("USB MODEM: scan failed to start");
}

static void um_ServiceWifiScan() {
  if (!um_ScanActive) return;
  if (mode != MODE_USB_MODEM_WIFI_SCAN) {
    WiFi.scanDelete();
    um_ScanActive = false;
    return;
  }
  int16_t n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING) {
    if ((uint32_t)(millis() - um_ScanStartMs) <= USB_MODEM_WIFI_SCAN_MS) return;
    Serial.println("USB MODEM: scan timeout");
    WiFi.scanDelete();
    n = 0;
  } else if (n < 0) {
    Serial.printf("USB MODEM: scan error %d\n", (int)n);
    n = 0;
  }
  um_ScanActive = false;
  um_CollectScan(n);
}

static void um_WifiConnectAction() {
  // Same as Browser's 5.Wi-Fi Connect: always scan, even if a network is
  // already saved or connected.
  um_WifiScanStart();
}

static void um_WifiJoinFail(const char* why) {
  um_WifiJoinActive = false;
  um_WifiJoinPhase = 0;
  um_WifiPendingPass[0] = '\0';
  WiFi.disconnect(true);
  // Drop the rejected credentials so they never look like a saved network.
  um_ClearWifiCreds();
  um_SetNotice("WRONG PASS");
  um_WifiFailSel = 0;
  Serial.printf("USB MODEM: Wi-Fi failed for %s reason=%s\n",
                um_WifiSsid, why);
  setMode(MODE_USB_MODEM_WIFI_FAIL);
  uiDirty = true;
}

// Nonblocking Wi-Fi join: WiFi.begin() starts the association, then
// um_ServiceWifiJoin() polls status/IP with timeouts from usbModemService().
void usbModemWifiPassword(const char* pass) {
  if (!um_WifiSsid[0]) {
    um_SetNotice("No SSID");
    setMode(MODE_USB_MODEM_MENU);
    uiDirty = true;
    return;
  }
  copyText(um_WifiPendingPass, sizeof(um_WifiPendingPass), pass ? pass : "");
  um_WifiConnecting = false;
  um_WifiJoinActive = false;
  um_WifiJoinPhase = 0;
  um_ScanActive = false;
  if (!wifiStart()) {
    um_WifiPendingPass[0] = '\0';
    um_SetNotice("NO WIFI");
    setMode(MODE_USB_MODEM_MENU);
    uiDirty = true;
    return;
  }
  um_ApplyMacToSta();
  WiFi.begin(um_WifiSsid, um_WifiPendingPass);
  um_WifiJoinActive = true;
  uint32_t now = millis();
  um_WifiJoinStartMs = now;
  um_WifiJoinPhaseMs = now;
  setMode(MODE_USB_MODEM_WIFI_CONNECT);
  uiDirty = true;
  Serial.printf("USB MODEM: connecting %s\n", um_WifiSsid);
}

static void um_ServiceWifiJoin() {
  if (!um_WifiJoinActive) return;
  uint32_t now = millis();
  if (um_WifiJoinPhase == 0) {
    wl_status_t st = WiFi.status();
    if (st == WL_CONNECTED) {
      um_WifiJoinPhase = 1;
      um_WifiJoinPhaseMs = now;
      uiDirty = true;
      Serial.printf("USB MODEM: Wi-Fi associated %s\n", um_WifiSsid);
      return;
    }
    if (st == WL_CONNECT_FAILED ||
        (uint32_t)(now - um_WifiJoinStartMs) >= USB_MODEM_WIFI_JOIN_MS) {
      um_WifiJoinFail((st == WL_CONNECT_FAILED) ? "rejected" : "timeout");
    }
    return;
  }
  if (um_WifiHasIp()) {
    um_WifiJoinActive = false;
    char pass[65];
    copyText(pass, sizeof(pass), um_WifiPendingPass);
    um_WifiPendingPass[0] = '\0';
    um_SaveWifiCreds(um_WifiSsid, pass);
    um_SetNotice("WIFI OK");
    Serial.printf("USB MODEM: Wi-Fi connected to %s ip=%s gw=%s dns=%s rssi=%d\n",
                  um_WifiSsid, WiFi.localIP().toString().c_str(),
                  WiFi.gatewayIP().toString().c_str(),
                  WiFi.dnsIP().toString().c_str(), (int)WiFi.RSSI());
    setMode(MODE_USB_MODEM_MENU);
    uiDirty = true;
    return;
  }
  if ((uint32_t)(now - um_WifiJoinPhaseMs) >= USB_MODEM_WIFI_IP_MS) {
    um_WifiJoinFail("ip-timeout");
  }
}

static void um_WifiFailAction() {
  if (um_WifiFailSel == 0) {
    if (um_WifiEncrypted) {
      kbdOpen("PASSWORD", "", KBD_USB_MODEM_PASS, 63);
    } else {
      usbModemWifiPassword("");
    }
  } else {
    um_WifiScanStart();
  }
}

// ---------------------------------------------------------------------------
// Flow cleanup / async Wi-Fi service
// ---------------------------------------------------------------------------
static void um_CleanupFlows() {
  if (!um_Flows) return;
  uint32_t now = millis();
  portENTER_CRITICAL(&um_FlowMux);
  for (int i = 0; i < USB_MODEM_MAX_FLOWS; i++) {
    UsbModemFlow* f = &um_Flows[i];
    if (!f->state) continue;
    uint32_t limit = (f->proto == 6) ? USB_MODEM_TCP_IDLE_MS
                                     : USB_MODEM_DGRAM_IDLE_MS;
    if ((uint32_t)(now - f->lastMs) > limit) f->state = 0;
  }
  portEXIT_CRITICAL(&um_FlowMux);
}

static void um_ServiceWifiAsync() {
  if (!um_WifiConnecting) return;
  if (um_WifiHasIp()) {
    um_WifiConnecting = false;
    um_SetNotice("Wi-Fi OK");
    if (mode == MODE_USB_MODEM_MENU || mode == MODE_USB_MODEM_STATUS) {
      uiDirty = true;
    }
    return;
  }
  uint32_t elapsed = (uint32_t)(millis() - um_WifiConnectMs);
  if (elapsed > USB_MODEM_WIFI_JOIN_MS + USB_MODEM_WIFI_IP_MS) {
    um_WifiConnecting = false;
    WiFi.disconnect();
    um_SetNotice("Wi-Fi failed");
    if (mode == MODE_USB_MODEM_MENU || mode == MODE_USB_MODEM_STATUS) {
      uiDirty = true;
    }
  }
}

// ---------------------------------------------------------------------------
// USB Modem screens and key handling
// ---------------------------------------------------------------------------
static const char* um_MenuLabel(uint8_t idx, char* buf, size_t size) {
  switch (idx) {
    case 0:
      snprintf(buf, size, "1. %s Modem", um_Running ? "Stop" : "Start");
      break;
    case 1:
      copyText(buf, size, "2. Wi-Fi Connect");
      break;
    case 2:
      snprintf(buf, size, "3. DPI Bypass: %s", um_DpiName(um_DpiMode));
      break;
    case 3:
      snprintf(buf, size, "4. USB Proto: %s", um_ProtoName(um_UsbProto));
      break;
    case 4:
      copyText(buf, size, "5. Random MAC");
      break;
    default:
      copyText(buf, size, "6. Manual MAC");
      break;
  }
  return buf;
}

void drawUsbModemMenuScreen() {
  beginFrame();
  drawHeader("USB MODEM");
  listWindow(USB_MODEM_MENU_COUNT, um_MenuIndex, 4, &um_MenuTop);
  for (uint8_t r = 0; r < 4; r++) {
    uint8_t idx = (uint8_t)(um_MenuTop + r);
    if (idx >= USB_MODEM_MENU_COUNT) break;
    char line[24];
    um_MenuLabel(idx, line, sizeof(line));
    drawRowTight(17 + (int16_t)r * 8, line, idx == um_MenuIndex);
  }
  if (um_NoticeActive()) {
    display.setCursor(1, 54);
    display.print(um_Notice);
  } else {
    display.setCursor(1, 54);
    display.print("A/B #:OK 1-6 *:Exit");
  }
}

void drawUsbModemStatusScreen() {
  beginFrame();
  drawHeader("USB MODEM");
  char line[32];
  int16_t y = 17;

  if (um_Running) {
    snprintf(line, sizeof(line), "USB: %s [%s]",
             um_UsbClassOpen ? "ON" : "WAIT", um_ProtoName(um_UsbProto));
  } else {
    snprintf(line, sizeof(line), "USB: OFF");
  }
  display.setCursor(1, y); display.print(line); y += 8;

  if (um_WifiHasIp()) {
    IPAddress ip = WiFi.localIP();
    snprintf(line, sizeof(line), "WiFi: %u.%u.%u.%u",
             (unsigned)ip[0], (unsigned)ip[1],
             (unsigned)ip[2], (unsigned)ip[3]);
  } else if (um_WifiConnecting) {
    snprintf(line, sizeof(line), "WiFi: connecting");
  } else if (!wtWifiOn) {
    snprintf(line, sizeof(line), "WiFi: OFF");
  } else {
    snprintf(line, sizeof(line), "WiFi: no IP");
  }
  display.setCursor(1, y); display.print(line); y += 8;

  snprintf(line, sizeof(line), "DPI: %s", um_DpiName(um_DpiMode));
  display.setCursor(1, y); display.print(line); y += 8;

  snprintf(line, sizeof(line), "RX %lupkt %lluB",
           (unsigned long)um_RxPackets, (unsigned long long)um_RxBytes);
  display.setCursor(1, y); display.print(line); y += 8;

  snprintf(line, sizeof(line), "TX %lupkt %lluB",
           (unsigned long)um_TxPackets, (unsigned long long)um_TxBytes);
  display.setCursor(1, y); display.print(line); y += 8;

  if (um_NoticeActive()) {
    display.setCursor(1, y);
    display.print(um_Notice);
  } else {
    display.setCursor(1, y);
    display.print("*:Menu #:Stop");
  }
}

void drawUsbModemWifiScreen() {
  beginFrame();
  drawHeader("WIFI");
  if (um_ScanActive) {
    printCentered("Loading...", 23, 2);
    display.setCursor(0, 46);
    display.print("* cancel  D settings");
    display.setCursor(0, 56);
    display.print("Wi-Fi networks");
    return;
  }

  bool hasSaved = um_SavedWifiExists();
  uint8_t total = (uint8_t)(um_ApCount + (hasSaved ? 1 : 0));
  if (total == 0) {
    display.setCursor(0, 24);
    display.print("No networks");
    display.setCursor(0, 57);
    display.print("* back");
    return;
  }

  if (um_WifiIndex >= total) um_WifiIndex = (uint8_t)(total - 1);
  listWindow(total, um_WifiIndex, 5, &um_WifiTop);
  for (uint8_t r = 0; r < 5; r++) {
    uint8_t idx = (uint8_t)(um_WifiTop + r);
    if (idx >= total) break;
    char line[40];
    if (hasSaved && idx == total - 1) {
      copyText(line, sizeof(line), "Forget Saved Wi-Fi");
    } else {
      snprintf(line, sizeof(line), "%c%.20s", um_ApEnc[idx] ? '*' : ' ',
               um_ApName[idx]);
    }
    drawRow(11 + (int16_t)r * 9, line, idx == um_WifiIndex);
  }

  display.setCursor(0, 57);
  display.print("* back   # select");
}

void drawUsbModemWifiFailScreen() {
  beginFrame();
  drawHeader("WIFI FAILED");

  display.setCursor(0, 12);
  display.print("Wrong password / Failed");
  char ssid[22];
  snprintf(ssid, sizeof(ssid), "%.21s", um_WifiSsid);
  display.setCursor(0, 22);
  display.print(ssid);

  drawRowTight(32, "1. Re-enter password", um_WifiFailSel == 0);
  drawRowTight(40, "2. Select another Wi-Fi", um_WifiFailSel == 1);
  display.setCursor(0, 57);
  display.print("A/B # select   * back");
}

void drawUsbModemWifiConnectScreen() {
  beginFrame();
  drawHeader("WIFI");
  display.setCursor(0, 20);
  display.print(um_WifiJoinPhase == 0 ? "Connecting..." : "Getting IP...");
  char ssid[22];
  snprintf(ssid, sizeof(ssid), "%.21s", um_WifiSsid);
  display.setCursor(0, 32);
  display.print(ssid);
  display.setCursor(0, 57);
  display.print("* cancel");
}

void handleUsbModemWifiConnectKey(char key) {
  if (key != '*') return;
  if (um_WifiJoinActive) {
    um_WifiJoinActive = false;
    um_WifiJoinPhase = 0;
    um_WifiPendingPass[0] = '\0';
    WiFi.disconnect(false);
    um_SetNotice("WiFi cancelled");
    Serial.println("USB MODEM: Wi-Fi cancelled");
  }
  setMode(MODE_USB_MODEM_MENU);
  uiDirty = true;
}

static void um_ActivateMenuItem() {
#ifdef WT_RAW_SELFTEST
  if (um_MenuIndex == 0) um_StLogState("start-request");
#endif
  switch (um_MenuIndex) {
    case 0:
      if (um_Running) {
        um_StopModem();
        um_SetNotice("Modem stopped");
      } else if (um_StartModem()) {
        setMode(MODE_USB_MODEM_STATUS);
      }
      break;
    case 1:
      um_WifiConnectAction();
      break;
    case 2: {
      uint8_t d = (uint8_t)um_DpiMode;
      d = (uint8_t)((d + 1) % 3);
      um_DpiMode = (UsbModemDpiMode)d;
      um_SaveDpiMode();
      char msg[24];
      snprintf(msg, sizeof(msg), "DPI: %s", um_DpiName(um_DpiMode));
      um_SetNotice(msg);
      break;
    }
    case 3:
      um_UsbProto = (um_UsbProto == USB_MODEM_PROTO_RNDIS)
                        ? USB_MODEM_PROTO_NCM : USB_MODEM_PROTO_RNDIS;
      um_SaveUsbProto();
      if (um_Running) um_ReenumerateUsb();
      {
        char msg[24];
        snprintf(msg, sizeof(msg), "USB: %s", um_ProtoName(um_UsbProto));
        um_SetNotice(msg);
      }
      break;
    case 4:
      usbModemMacRandom();
      break;
    case 5: {
      char current[18];
      macToText(um_Mac, current, sizeof(current), false);
      kbdOpen("MANUAL MAC", current, KBD_USB_MODEM_MAC, 17);
      break;
    }
    default:
      break;
  }
  uiDirty = true;
#ifdef WT_RAW_SELFTEST
  um_StLogState("activate");
#endif
}

void handleUsbModemMenuKey(char key) {
  if (key == '*') {
    usbModemShutdown();
    goHome();
    return;
  }
  if (key == 'A' || key == 'B') {
    if (key == 'A') {
      um_MenuIndex = (um_MenuIndex == 0)
                         ? (uint8_t)(USB_MODEM_MENU_COUNT - 1)
                         : (uint8_t)(um_MenuIndex - 1);
    } else {
      um_MenuIndex = (uint8_t)((um_MenuIndex + 1) % USB_MODEM_MENU_COUNT);
    }
    um_MenuDigitNav.lastDigit = 0;
    um_MenuDigitNav.lastMs = 0;
    uiDirty = true;
#ifdef WT_RAW_SELFTEST
    um_StLogState("menu-nav");
#endif
    return;
  }
  if (key >= '1' && key <= '6') {
    bool run = digitNavEvent(key, USB_MODEM_MENU_COUNT, &um_MenuIndex,
                             &um_MenuDigitNav, millis());
    if (run) um_ActivateMenuItem();
    return;
  }
  if (key == '#') {
    um_MenuDigitNav.lastDigit = 0;
    um_MenuDigitNav.lastMs = 0;
    um_ActivateMenuItem();
  }
}

void handleUsbModemStatusKey(char key) {
  if (key == '*') {
    um_MenuIndex = 0;
    um_MenuDigitNav.lastDigit = 0;
    um_MenuDigitNav.lastMs = 0;
    setMode(MODE_USB_MODEM_MENU);
    uiDirty = true;
  } else if (key == '#') {
    um_StopModem();
    um_SetNotice("Modem stopped");
    um_MenuIndex = 0;
    setMode(MODE_USB_MODEM_MENU);
    uiDirty = true;
  }
}

void handleUsbModemWifiKey(char key) {
  if (um_ScanActive) {
    if (key == '*') {
      WiFi.scanDelete();
      um_ScanActive = false;
      Serial.printf("USB MODEM: scan cancel key=%c\n", key);
      setMode(MODE_USB_MODEM_MENU);
      uiDirty = true;
    }
    return;
  }
  if (key == '*') {
    setMode(MODE_USB_MODEM_MENU);
    uiDirty = true;
    return;
  }

  bool hasSaved = um_SavedWifiExists();
  uint8_t total = (uint8_t)(um_ApCount + (hasSaved ? 1 : 0));
  if (total == 0) return;
  if (um_WifiIndex >= total) um_WifiIndex = (uint8_t)(total - 1);

  if (key == 'A') {
    um_WifiIndex = (um_WifiIndex == 0) ? (uint8_t)(total - 1)
                                       : (uint8_t)(um_WifiIndex - 1);
    uiDirty = true;
    return;
  }
  if (key == 'B') {
    um_WifiIndex = (uint8_t)((um_WifiIndex + 1) % total);
    uiDirty = true;
    return;
  }
  if (key == '#') {
    if (hasSaved && um_WifiIndex == total - 1) {
      um_ForgetSavedWifi();
      return;
    }
    if (um_WifiIndex >= um_ApCount) return;
    copyText(um_WifiSsid, sizeof(um_WifiSsid), um_ApOrig[um_WifiIndex]);
    um_WifiEncrypted = um_ApEnc[um_WifiIndex] != 0;
    if (!um_WifiEncrypted) {
      usbModemWifiPassword("");
    } else {
      kbdOpen("PASSWORD", "", KBD_USB_MODEM_PASS, 63);
    }
  }
}

void handleUsbModemWifiFailKey(char key) {
  if (key == '*') {
    setMode(MODE_USB_MODEM_MENU);
    uiDirty = true;
    return;
  }
  if (key == '1') {
    um_WifiFailSel = 0;
    um_WifiFailAction();
    return;
  }
  if (key == '2') {
    um_WifiFailSel = 1;
    um_WifiFailAction();
    return;
  }
  if (key == 'A' || key == 'B') {
    um_WifiFailSel = (uint8_t)(um_WifiFailSel ^ 1);
    uiDirty = true;
  } else if (key == '#') {
    um_WifiFailAction();
  }
}

void enterUsbModemMenu() {
  um_LoadConfig();
  um_Notice[0] = '\0';
  um_NoticeUntil = 0;
  um_MenuIndex = 0;
  um_MenuTop = 0;
  um_MenuDigitNav.lastDigit = 0;
  um_MenuDigitNav.lastMs = 0;
  um_SessionActive = true;
  setMode(MODE_USB_MODEM_MENU);
  uiDirty = true;
}

void usbModemShutdown() {
  if (um_ScanActive) {
    WiFi.scanDelete();
    um_ScanActive = false;
  }
  if (um_WifiJoinActive) {
    um_WifiJoinActive = false;
    um_WifiJoinPhase = 0;
    um_WifiPendingPass[0] = '\0';
    WiFi.disconnect(false);
  }
  WiFi.scanDelete();
  um_StopModem();
  um_SessionActive = false;
  um_Notice[0] = '\0';
  um_NoticeUntil = 0;
  wirelessRadioOff();
}

void usbModemService() {
  // Nonblocking lifecycle / NAT / USB PHY / Wi-Fi state machines. RX ring is
  // drained by the "umbridge" FreeRTOS task, never here.
  um_ServiceUsbPhase();
  um_ServiceNat();
  um_ServiceStartStop();
  um_ServiceWifiScan();
  um_ServiceWifiJoin();

  if (um_Running) {
    uint8_t idx = 0;
    int budget = 8;
    while (um_Running && um_UsbClassOpen && budget-- > 0) {
      const UsbModemRingSlot* slot = um_RingPeek(&um_TxRing, &idx);
      if (!slot) break;
      if (!tud_network_can_xmit(slot->len)) break;
      tud_network_xmit((void*)slot, 0);
      um_RingConsume(&um_TxRing, idx);
    }
    uint32_t now = millis();
    if ((uint32_t)(now - um_LastCleanupMs) >= 1000UL) {
      um_LastCleanupMs = now;
      um_CleanupFlows();
    }
    um_ServiceWifiAsync();
  }

  if ((mode == MODE_USB_MODEM_MENU || mode == MODE_USB_MODEM_STATUS) &&
      um_Notice[0] && !um_NoticeActive()) {
    um_Notice[0] = '\0';
    uiDirty = true;
  }

#ifdef WT_RAW_SELFTEST
  // Test build only: after a key-driven start, stop the modem automatically
  // without blocking loop(), then restore USB-Serial/JTAG from a timer.
  if (um_StRunActive && um_Running && !um_Starting && !um_Stopping &&
      (uint32_t)(millis() - um_StStartMs) >= USB_MODEM_ST_AUTOSTOP_MS) {
    um_StRunActive = false;
    um_StAutoStop = true;
    um_BeginStop(false);
  }
  if (um_StRestorePending && timeReached(um_StRestoreAtMs)) {
    um_StRestorePending = false;
    um_StRestoreUsbConsole();
    if (um_StAutoStop) {
      um_StAutoStop = false;
      if (mode == MODE_USB_MODEM_STATUS) {
        setMode(MODE_USB_MODEM_MENU);
        um_MenuIndex = 0;
      }
      uiDirty = true;
      Serial.println("ST USB key-start: auto-stop ok running=0 buffers_freed=1 console=restored");
      um_StLogState("after-stop");
      Serial.println("ST USB: send * to exit USB Modem menu");
    }
  }
#endif
}

#ifdef WT_RAW_SELFTEST
#define USB_MODEM_ST_HELLO_LEN 517

static bool um_StPtrInPsram(const void* p) {
  uintptr_t v = (uintptr_t)p;
  return p != nullptr && v >= 0x3C000000UL && v < 0x40000000UL;
}

static void um_StLogState(const char* tag) {
  bool freed = (um_RxRing.slots == nullptr && um_TxRing.slots == nullptr &&
                um_UsbRxBuf == nullptr && um_UsbTxBuf == nullptr &&
                um_Flows == nullptr && um_PktScratch == nullptr &&
                um_NatScratch == nullptr && um_NatPayload == nullptr &&
                um_InScratch == nullptr && um_NatMsgs == nullptr);
  char macText[18];
  macToText(um_Mac, macText, sizeof(macText), false);
  Serial.printf("ST USB state %s: mode=%u running=%d dpi=%s(%u) proto=%s(%u) "
                "menu=%u mac=%s rx=%d tx=%d flows=%d natmsgs=%d freed=%d\n",
                tag, (unsigned)mode, (int)um_Running, um_DpiName(um_DpiMode),
                (unsigned)um_DpiMode, um_ProtoName(um_UsbProto),
                (unsigned)um_UsbProto, (unsigned)um_MenuIndex, macText,
                (int)(um_UsbRxBuf != nullptr), (int)(um_UsbTxBuf != nullptr),
                (int)(um_Flows != nullptr), (int)(um_NatMsgs != nullptr),
                (int)freed);
}

static uint16_t um_StBuildClientHello(uint8_t* b, uint16_t total) {
  if (!b || total < 100) return 0;
  const char* host = "www.example.com";
  const uint16_t hostLen = (uint16_t)strlen(host);
  const uint16_t extStart = 56;
  const uint16_t sniExtLen = (uint16_t)(4 + 2 + 1 + 2 + hostLen);
  const uint16_t extTotal = (uint16_t)(total - extStart);
  if (extTotal < sniExtLen + 4) return 0;
  memset(b, 0, total);

  b[0] = 0x16;                                   // TLS handshake record
  b[1] = 0x03; b[2] = 0x01;                      // TLS 1.0 record version
  um_PutBe16(b + 3, (uint16_t)(total - 5));
  b[5] = 0x01;                                   // ClientHello
  uint32_t hsLen = (uint32_t)total - 9u;
  b[6] = (uint8_t)(hsLen >> 16);
  b[7] = (uint8_t)(hsLen >> 8);
  b[8] = (uint8_t)hsLen;
  b[9] = 0x03; b[10] = 0x03;                     // TLS 1.2 client version
  for (uint16_t i = 0; i < 32; i++) b[11 + i] = (uint8_t)(0xA0 + i);
  b[43] = 0;                                     // session id length
  um_PutBe16(b + 44, 6);                         // cipher suites length
  b[46] = 0x13; b[47] = 0x01; b[48] = 0x13; b[49] = 0x02;
  b[50] = 0x13; b[51] = 0x03;
  b[52] = 1; b[53] = 0;                          // compression: null
  um_PutBe16(b + 54, extTotal);

  uint16_t p = extStart;
  um_PutBe16(b + p, 0x0000); p += 2;             // server_name extension
  um_PutBe16(b + p, (uint16_t)(5 + hostLen)); p += 2;
  um_PutBe16(b + p, (uint16_t)(3 + hostLen)); p += 2;
  b[p++] = 0;                                    // host_name
  um_PutBe16(b + p, hostLen); p += 2;
  memcpy(b + p, host, hostLen); p += hostLen;
  if (p + 4 <= total) {                          // padding extension
    um_PutBe16(b + p, 0x0015); p += 2;
    um_PutBe16(b + p, (uint16_t)(total - p - 2));
  }
  return total;
}

static void um_StRestoreUsbConsole() {
  // The shared PHY is already routed back to USB-Serial/JTAG and the timed
  // service waited for host re-enumeration; re-arm HWCDC now.
  Serial.begin(115200);
  usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY |
                                   USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT |
                                   USB_SERIAL_JTAG_INTR_BUS_RESET);
}

void um_SelfTest() {
  Serial.println("--- USB MODEM ---");
  Serial.printf("ST USB version: KKOS %s %s build=%s\n",
                KKOS_VERSION, KKOS_CODENAME, KKOS_BUILD_DATE);

  static const uint8_t um_StPins[] = {
    1, 2, 4, 8, 9, 10, 11, 12, 13, 15, 16, 17, 18, 38, 39, 43, 44, 48
  };
  uint8_t conflicts = 0;
  for (uint8_t i = 0; i < (uint8_t)sizeof(um_StPins); i++) {
    if (um_StPins[i] == 19 || um_StPins[i] == 20) conflicts++;
    for (uint8_t j = (uint8_t)(i + 1); j < (uint8_t)sizeof(um_StPins); j++) {
      if (um_StPins[i] == um_StPins[j]) conflicts++;
    }
  }
  Serial.printf("ST USB pins: usb_otg=GPIO19/20 occupied=%u conflicts=%u\n",
                (unsigned)sizeof(um_StPins), (unsigned)conflicts);

  um_LoadConfig();
  uint8_t nvsDpi = 255, nvsProto = 255;
  {
    Preferences p;
    if (p.begin(USB_MODEM_CFG_NS, true)) {
      nvsDpi = p.getUChar(USB_MODEM_KEY_DPI, 255);
      nvsProto = p.getUChar(USB_MODEM_KEY_PROTO, 255);
      p.end();
    }
  }
  Serial.printf("ST USB NVS: ns=%s %s=%u %s=%u loaded dpi=%s proto=%s\n",
                USB_MODEM_CFG_NS, USB_MODEM_KEY_DPI, (unsigned)nvsDpi,
                USB_MODEM_KEY_PROTO, (unsigned)nvsProto,
                um_DpiName(um_DpiMode), um_ProtoName(um_UsbProto));
  {
    Preferences p;
    String v = "";
    if (p.begin(USB_MODEM_CFG_NS, true)) {
      v = p.getString(USB_MODEM_KEY_MAC, "");
      p.end();
    }
    Serial.printf("ST USB NVS MAC: %s=%s\n", USB_MODEM_KEY_MAC,
                  v.length() ? v.c_str() : "(none)");
  }

  uint32_t freeBefore = (uint32_t)ESP.getFreePsram();
  bool allocOk = um_AllocBuffers();
  uint32_t freeAfter = (uint32_t)ESP.getFreePsram();
  bool ptrOk = um_StPtrInPsram(um_RxRing.slots) &&
               um_StPtrInPsram(um_TxRing.slots) &&
               um_StPtrInPsram(um_UsbRxBuf) &&
               um_StPtrInPsram(um_UsbTxBuf) &&
               um_StPtrInPsram(um_Flows) &&
               um_StPtrInPsram(um_PktScratch) &&
               um_StPtrInPsram(um_NatScratch) &&
               um_StPtrInPsram(um_NatPayload) &&
               um_StPtrInPsram(um_InScratch) &&
               um_StPtrInPsram(um_NatMsgs);
  size_t need = sizeof(UsbModemRingSlot) * USB_MODEM_RING_SLOTS * 2 +
                (size_t)USB_MODEM_USB_RX_SIZE + USB_MODEM_USB_TX_SIZE +
                sizeof(UsbModemFlow) * USB_MODEM_MAX_FLOWS +
                (size_t)USB_MODEM_SCRATCH_SIZE * 4 +
                sizeof(UsbModemNatMsg) * USB_MODEM_NAT_MSG_SLOTS;
  bool ringOk = false;
  bool natPoolOk = false;
  if (allocOk && um_PktScratch) {
    for (uint16_t i = 0; i < USB_MODEM_MTU; i++) {
      um_PktScratch[i] = (uint8_t)(i * 7 + 3);
    }
    ringOk = um_RingPush(&um_RxRing, um_PktScratch, USB_MODEM_MTU);
    uint8_t idx = 0;
    const UsbModemRingSlot* slot = um_RingPeek(&um_RxRing, &idx);
    if (!slot || slot->len != USB_MODEM_MTU ||
        memcmp(slot->data, um_PktScratch, USB_MODEM_MTU) != 0) {
      ringOk = false;
    }
    um_RingReset(&um_RxRing);

    UsbModemNatMsg* m0 = um_NatMsgAlloc();
    UsbModemNatMsg* m1 = um_NatMsgAlloc();
    natPoolOk = (m0 && m1 && m0 != m1 && um_NatInFlight == 2);
    if (m0) um_NatMsgFree(m0);
    if (m1) um_NatMsgFree(m1);
    natPoolOk = natPoolOk && (um_NatInFlight == 0);
    um_NatMsgPoolReset();
  }
  Serial.printf("ST USB PSRAM: found=%d alloc=%d bytes=%u free_before=%u "
                "free_after=%u delta=%d ptrs_psram=%d ring=%d nat_pool=%d "
                "slots=%u\n",
                (int)psramFound(), (int)allocOk, (unsigned)need,
                (unsigned)freeBefore, (unsigned)freeAfter,
                (int)(freeBefore - freeAfter), (int)ptrOk, (int)ringOk,
                (int)natPoolOk, (unsigned)USB_MODEM_NAT_MSG_SLOTS);
  um_FreeBuffers();
  bool freed = (um_RxRing.slots == nullptr && um_TxRing.slots == nullptr &&
                um_UsbRxBuf == nullptr && um_UsbTxBuf == nullptr &&
                um_Flows == nullptr && um_PktScratch == nullptr &&
                um_NatScratch == nullptr && um_NatPayload == nullptr &&
                um_InScratch == nullptr && um_NatMsgs == nullptr);
  Serial.printf("ST USB PSRAM free: freed=%d free_now=%u\n",
                (int)freed, (unsigned)ESP.getFreePsram());

  const uint16_t helloLen = (uint16_t)USB_MODEM_ST_HELLO_LEN;
  static uint8_t um_StHello[USB_MODEM_ST_HELLO_LEN];
  static uint8_t um_StRebuilt[USB_MODEM_ST_HELLO_LEN];
  uint16_t built = um_StBuildClientHello(um_StHello, helloLen);
  uint16_t sniOff = (built == helloLen)
                        ? um_DpiFindSniHost(um_StHello, helloLen) : 0xFFFF;
  bool sniFound = (sniOff != 0xFFFF && (uint32_t)sniOff + 15 <= helloLen &&
                   memcmp(um_StHello + sniOff, "www.example.com", 15) == 0);
  uint16_t sizes[USB_MODEM_DPI_MAX_SEGS];
  uint8_t segs = um_DpiSplitSizes(helloLen, sizes, USB_MODEM_DPI_MAX_SEGS);
  uint16_t sum = 0;
  bool sizesOk = (segs >= 2 && segs <= USB_MODEM_DPI_MAX_SEGS);
  for (uint8_t i = 0; i < segs; i++) {
    if (sizes[i] == 0) sizesOk = false;
    sum = (uint16_t)(sum + sizes[i]);
  }
  bool splitOk = false;
  if (sizesOk && sum == helloLen) {
    uint16_t pos = 0;
    for (uint8_t i = 0; i < segs; i++) {
      memcpy(um_StRebuilt + pos, um_StHello + pos, sizes[i]);
      pos = (uint16_t)(pos + sizes[i]);
    }
    splitOk = (memcmp(um_StRebuilt, um_StHello, helloLen) == 0);
  }
  bool sniSplitOk = false;
  if (sniFound) {
    uint16_t first = sniOff;
    uint16_t second = (uint16_t)(helloLen - sniOff);
    memcpy(um_StRebuilt, um_StHello, first);
    memcpy(um_StRebuilt + first, um_StHello + sniOff, second);
    sniSplitOk = ((uint16_t)(first + second) == helloLen &&
                  memcmp(um_StRebuilt, um_StHello, helloLen) == 0);
  }
  char httpReq[] = "GET / HTTP/1.1\r\nHost: example.com\r\n\r\n";
  uint8_t httpMasked = um_DpiHttpMaskHost((uint8_t*)httpReq,
                                          (uint16_t)strlen(httpReq));
  bool httpOk = (httpMasked == 1 &&
                 strcmp(httpReq, "GET / HTTP/1.1\r\nhOsT: example.com\r\n\r\n") == 0);

  Serial.printf("ST USB DPI: modes OFF/Split/SNI = %s/%s/%s\n",
                um_DpiName(USB_MODEM_DPI_OFF),
                um_DpiName(USB_MODEM_DPI_SPLIT),
                um_DpiName(USB_MODEM_DPI_SNI));
  Serial.printf("ST USB TLS: ClientHello len=%u built=%u sni_off=%u "
                "sni_host=%.*s sni_found=%d\n",
                (unsigned)helloLen, (unsigned)built, (unsigned)sniOff,
                sniFound ? 15 : 1, sniFound ? "www.example.com" : "-",
                (int)sniFound);
  Serial.printf("ST USB DPI split: mode=Split segs=%u sum=%u "
                "first=%u,%u,%u last=%u integrity=%d\n",
                (unsigned)segs, (unsigned)sum,
                (unsigned)(segs > 0 ? sizes[0] : 0),
                (unsigned)(segs > 1 ? sizes[1] : 0),
                (unsigned)(segs > 2 ? sizes[2] : 0),
                (unsigned)(segs > 0 ? sizes[segs - 1] : 0),
                (int)splitOk);
  Serial.printf("ST USB DPI SNI: mode=SNI cut=%u tail=%u integrity=%d; "
                "HTTP Host mask=%d\n",
                (unsigned)sniOff, (unsigned)(helloLen - sniOff),
                (int)sniSplitOk, (int)httpOk);

  // MAC validation, locally-administered unicast generator and descriptor
  // mapping. Restores the active um_Mac/descriptors before returning.
  {
    uint8_t macOut[6] = {0};
    bool valid12 = um_ParseMacText("02A1B2C3D4E5", macOut) &&
                   macOut[0] == 0x02 && macOut[1] == 0xA1 &&
                   macOut[2] == 0xB2 && macOut[3] == 0xC3 &&
                   macOut[4] == 0xD4 && macOut[5] == 0xE5;
    bool validColon = um_ParseMacText("02:A1:B2:C3:D4:E5", macOut) &&
                      macOut[0] == 0x02 && macOut[5] == 0xE5;
    bool validHyphen = um_ParseMacText("02-A1-B2-C3-D4-E5", macOut) &&
                       macOut[0] == 0x02 && macOut[5] == 0xE5;
    bool validLower = um_ParseMacText("02:a1:b2:c3:d4:e5", macOut) &&
                      macOut[0] == 0x02 && macOut[1] == 0xA1;
    bool rejMulti = !um_ParseMacText("01A1B2C3D4E5", macOut);
    bool rejZero = !um_ParseMacText("00:00:00:00:00:00", macOut);
    bool rejShort = !um_ParseMacText("02A1B2C3D4E", macOut);
    bool rejChar = !um_ParseMacText("02A1B2C3D4EG", macOut);
    bool rejMixed = !um_ParseMacText("02:A1-B2:C3:D4:E5", macOut);

    bool randOk = true;
    bool randUnique = false;
    uint8_t prev[6] = {0};
    for (uint8_t i = 0; i < 32; i++) {
      uint8_t r[6] = {0};
      randomMac(r);
      if ((r[0] & 0x01) != 0 || (r[0] & 0x02) == 0) randOk = false;
      bool allZero = true;
      for (uint8_t j = 0; j < 6; j++) {
        if (r[j] != 0x00) allZero = false;
      }
      if (allZero) randOk = false;
      if (i > 0 && memcmp(prev, r, 6) != 0) randUnique = true;
      memcpy(prev, r, 6);
    }

    uint8_t savedMac[6];
    memcpy(savedMac, um_Mac, 6);
    memcpy(um_Mac, macOut, 6);           // currently 02:A1:B2:C3:D4:E5
    um_ApplyMacToUsb();
    bool applyOk = (memcmp(tud_network_mac_address, macOut, 6) == 0) &&
                   (strcmp(um_SerialStr, "02A1B2C3D4E5") == 0) &&
                   (strcmp(um_StringTable[3], "02A1B2C3D4E5") == 0);
    memcpy(um_Mac, savedMac, 6);
    um_ApplyMacToUsb();

    Serial.printf("ST USB MAC: valid 12/colon/hyphen/lower=%d/%d/%d/%d "
                  "reject multi/zero/short/char/mixed=%d/%d/%d/%d/%d "
                  "random=%d unique=%d apply=%d\n",
                  (int)valid12, (int)validColon, (int)validHyphen,
                  (int)validLower, (int)rejMulti, (int)rejZero,
                  (int)rejShort, (int)rejChar, (int)rejMixed,
                  (int)randOk, (int)randUnique, (int)applyOk);
  }

  Serial.println("ST USB: selftest done; waiting for serial keys "
                 "(6 -> # -> 3#/4# -> 1# start)");
}
#endif  // WT_RAW_SELFTEST

#endif  // CONFIG_TINYUSB_ENABLED

// __USB_MODEM_END__
