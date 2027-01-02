#include "../../product_config.h"

#include "input_usb_host_service.h"

#if defined(ENABLE_INPUT_USB) || defined(ENABLE_USB_AUTH_SIDECAR)

#include <Arduino.h>
#include <Adafruit_TinyUSB.h>
#include <tusb.h>
#include <class/hid/hid_host.h>
#include <host/hcd.h>
#include <host/hub.h>
#include "hardware/gpio.h"
#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION) && defined(ENABLE_USB2DB15_HOST_DIAGNOSTICS)
#include "../../features/usb2db15/usb2db15_usb_probe.h"
#endif
#include "pio_usb.h"
#include "usb_definitions.h"
#ifdef ENABLE_USB_BT_HCI
#include "../usb_bt/usb_bt_hci_host.h"
#endif
#ifdef ENABLE_INPUT_USB
#include <input_usb.h>
#endif
#if defined(ENABLE_USB_XINPUT_HOST) || defined(ENABLE_USB_XINPUT_AUTH_HOST)
#include "usb_xinput_host.h"
#endif
#ifdef ENABLE_XUSB_DISCONNECT_TRACE
#include "input_usb/xusb_disconnect_trace.h"
static_assert(CFG_TUH_REFLEX_XINPUT_EPIN_BUFSIZE <=
              sizeof(xusb_disconnect_trace::Packet::bytes),
              "Capture the entire XInput interrupt packet");
#endif
#ifdef ENABLE_XUSB_RECEIVER_COMPARE
#include "../../core/serial_command_parser.h"
#include "input_usb/xusb_receiver_compare.h"
#endif
#ifdef ENABLE_XBOX_WIRELESS_ADAPTER_FIRMWARE_LAB
#include "usb_xbox_wireless_adapter.h"
#endif

#include "../../output/out_report.h"
#include "../../output/output_runtime_state.h"
#include "usb_host_flash_quiesce.h"
#include "usb_host_hub_power_control.h"
#if defined(ADAPT_USB_HOST_SWITCHED_VBUS)
#include "../../platform/usb_host_vbus.h"
#endif
#ifdef ENABLE_USB_AUTH_SIDECAR
#include "../../output/auth/ps_auth_dongle_runtime.h"
#include "../../output/auth/xbone_auth_passthrough.h"
#endif
extern "C" volatile uint8_t tusb_interval_override;
#if !defined(ADAPT_USB_HOST_NATIVE_RHPORT)
extern "C" void pio_usb_host_port_reset_start(uint8_t root_idx);
extern "C" void pio_usb_host_port_reset_end(uint8_t root_idx);
extern "C" void pio_usb_host_port_resume(uint8_t root_idx);
extern root_port_t pio_usb_root_port[PIO_USB_ROOT_PORT_CNT];
#endif
#if defined(ENABLE_TINYUSB_HOST_ENUM_DIAGNOSTICS)
extern "C" uint8_t reflex_tinyusb_host_enumerating_daddr(void);
extern "C" uint8_t reflex_tinyusb_host_control_stage(void);
extern "C" uint8_t reflex_tinyusb_host_control_daddr(void);
extern "C" uint8_t reflex_tinyusb_host_dev0_hub_addr(void);
extern "C" uint8_t reflex_tinyusb_host_dev0_hub_port(void);
extern "C" uint8_t reflex_tinyusb_host_last_enum_state(void);
extern "C" uint8_t reflex_tinyusb_host_last_enum_result(void);
extern "C" uint32_t reflex_tinyusb_host_enum_callback_count(void);
extern "C" uint32_t reflex_tinyusb_host_enum_failure_count(void);
// tools/tinyusb_enum_abort_patch.py
extern "C" uint32_t reflex_tinyusb_host_enum_abort_count(void);
extern "C" bool reflex_tinyusb_host_enum_abort_take(uint8_t* hub_addr,
                                                    uint8_t* hub_port);
extern "C" bool reflex_tinyusb_host_enum_abort_lost_take(void);
#endif
#if defined(ENABLE_TINYUSB_HOST_ENUM_DIAGNOSTICS) && \
    defined(ADAPT_HAS_ONBOARD_USB_HUB)
#include "usb_host_enum_watchdog.h"
#define USB_HOST_ENUM_WATCHDOG_ENABLED 1
#endif

Adafruit_USBH_Host USBHost;

#ifdef ENABLE_JVS_DUAL_BENCH
// The JVS peripheral exposes two player panels. TinyUSB reserves hub addresses
// separately from the downstream controller addresses.
static_assert(MAX_USB_DEVICES == 2, "The J2 bench needs one input slot for each JVS player");
static_assert(CFG_TUH_HUB >= 1 && CFG_TUH_DEVICE_MAX >= MAX_USB_DEVICES,
              "J2 needs a hub address and two non-hub device addresses");
static_assert(PIO_USB_DEVICE_CNT >= MAX_USB_DEVICES + 1,
              "J2 needs PIO-USB capacity for the hub and both pads");
#endif

#if defined(ADAPT_HAS_ONBOARD_USB_HUB)
static_assert(CFG_TUH_HUB >= 3,
              "MODERN2USB requires the onboard hub plus one TinyUSB hub slot "
              "for each of two original Xbox pads");
static_assert(CFG_TUH_DEVICE_MAX >= 6,
              "MODERN2USB requires downstream device capacity across two hub levels");
static_assert(PIO_USB_DEVICE_CNT >= 8,
              "MODERN2USB requires PIO-USB capacity for nested compound devices");
static_assert(PIO_USB_EP_POOL_CNT == 32,
              "PIO-USB endpoint completion masks support exactly 32 entries");
#endif

#if !defined(ADAPT_USB_HOST_NATIVE_RHPORT) && defined(F_CPU) && \
    (F_CPU != 120000000UL) && (F_CPU != 240000000UL)
  #warning "PIO-USB host should use a CPU frequency that is a 12MHz multiple; current test targets use 120MHz or 240MHz."
#endif

#if !defined(ADAPT_USB_HOST_NATIVE_RHPORT)
  #ifndef PIN_USB_HOST_DP
    #ifdef PIN_USB_HOST_DP_DEFAULT
      #define PIN_USB_HOST_DP PIN_USB_HOST_DP_DEFAULT
    #else
      #define PIN_USB_HOST_DP 6
    #endif
  #endif
#endif

namespace {

#if defined(ADAPT_USB_HOST_NATIVE_RHPORT)
constexpr uint8_t kUsbHostRhport = 0;
constexpr uint32_t kUsbHostNativeRoleDebounceMs = 25;
constexpr uint8_t kUsbHostPioTx = 0;
constexpr uint8_t kUsbHostSmTx = 0;
constexpr uint8_t kUsbHostDmaTx = 0;
constexpr uint8_t kUsbHostPioRx = 0;
constexpr uint8_t kUsbHostSmRx = 0;
constexpr uint8_t kUsbHostSmEop = 0;
#else
constexpr uint8_t kUsbHostRhport = 1;
constexpr uint32_t kPioUsbConnectInterruptBit = 1u << 0;
#ifndef PIN_USB_HOST_PIO_TX
constexpr uint8_t kUsbHostPioTx = PIO_USB_TX_DEFAULT;
#else
constexpr uint8_t kUsbHostPioTx = PIN_USB_HOST_PIO_TX;
#endif
#ifndef PIN_USB_HOST_PIO_SM_TX
constexpr uint8_t kUsbHostSmTx = PIO_SM_USB_TX_DEFAULT;
#else
constexpr uint8_t kUsbHostSmTx = PIN_USB_HOST_PIO_SM_TX;
#endif
#ifndef PIN_USB_HOST_PIO_DMA_TX
constexpr uint8_t kUsbHostDmaTx = PIO_USB_DMA_TX_DEFAULT;
#else
constexpr uint8_t kUsbHostDmaTx = PIN_USB_HOST_PIO_DMA_TX;
#endif
#ifndef PIN_USB_HOST_PIO_RX
constexpr uint8_t kUsbHostPioRx = PIO_USB_RX_DEFAULT;
#else
constexpr uint8_t kUsbHostPioRx = PIN_USB_HOST_PIO_RX;
#endif
#ifndef PIN_USB_HOST_PIO_SM_RX
constexpr uint8_t kUsbHostSmRx = PIO_SM_USB_RX_DEFAULT;
#else
constexpr uint8_t kUsbHostSmRx = PIN_USB_HOST_PIO_SM_RX;
#endif
#ifndef PIN_USB_HOST_PIO_SM_EOP
constexpr uint8_t kUsbHostSmEop = PIO_SM_USB_EOP_DEFAULT;
#else
constexpr uint8_t kUsbHostSmEop = PIN_USB_HOST_PIO_SM_EOP;
#endif
#endif
volatile bool usbHostStartRequested = false;
volatile bool usbHostRootResetRequested = false;
volatile bool usbHostStarted = false;
// Callers holding core 1 parked for a flash write (usb_host_flash_quiesce.h).
uint32_t usbHostFlashQuiesceHolders = 0;
bool usbHostFlashQuiesced = false;
volatile uint32_t usbHostTaskCount = 0;
volatile uint32_t usbHostCore1LoopCount = 0;
volatile uint32_t usbHostSetupCount = 0;
volatile uint8_t usbHostSetupPhase = 0;
uint32_t usbHostStartedAtMs = 0;
uint32_t usbHostLastAttachKickMs = 0;
uint8_t usbHostAttachKickCount = 0;
bool usbHostBootChurnRecoveryDone = false;
#if defined(ADAPT_USB_HOST_NATIVE_RHPORT) && !defined(ADAPT_USB_HOST_SWITCHED_VBUS)
bool usbHostNativeRoleInitialized = false;
bool usbHostNativeRoleSample = false;
bool usbHostNativeRoleStable = false;
uint32_t usbHostNativeRoleChangedAtMs = 0;
#endif

enum UsbHostHubRecoveryPhase : uint8_t {
  USB_HOST_HUB_RECOVERY_IDLE = 0,
  USB_HOST_HUB_RECOVERY_QUERY = 1,
  USB_HOST_HUB_RECOVERY_WAIT_POWER_OFF = 2,
  USB_HOST_HUB_RECOVERY_WAIT_POWER_ON_SUBMIT = 3,
  USB_HOST_HUB_RECOVERY_WAIT_POWER_ON = 4,
  USB_HOST_HUB_RECOVERY_WAIT_ATTACH = 5,
  USB_HOST_HUB_RECOVERY_WAIT_READY = 6,
  USB_HOST_HUB_RECOVERY_WAIT_CONNECTION_CLEAR = 7,
};

enum UsbHostHubRecoveryResult : uint8_t {
  USB_HOST_HUB_RECOVERY_NONE = 0,
  USB_HOST_HUB_RECOVERY_SUCCESS = 1,
  USB_HOST_HUB_RECOVERY_NO_HUB = 2,
  USB_HOST_HUB_RECOVERY_CONTROL_BUSY = 3,
  USB_HOST_HUB_RECOVERY_NO_DEVICE = 4,
  USB_HOST_HUB_RECOVERY_QUERY_FAILED = 5,
  USB_HOST_HUB_RECOVERY_TIMEOUT = 6,
};

constexpr uint32_t kUsbHostHubQueryTimeoutMs = 500;
constexpr uint32_t kUsbHostHubRemoveSettleMs = 100;
constexpr uint32_t kUsbHostHubPowerOffMs =
    usb_host_hub_power_control::kPortPowerOffMs;
constexpr uint32_t kUsbHostHubPowerOnSettleMs = 250;
constexpr uint32_t kUsbHostHubReadyTimeoutMs = 4000;
constexpr uint32_t kUsbHostBootRecoveryWindowMs = 30000;
constexpr uint32_t kUsbHostHubAutomaticPassDelayMs = 1000;
constexpr uint32_t kUsbHostHubAutomaticRetryDelayMs = 100;

volatile bool usbHostHubRecoveryRequested = false;
volatile uint8_t usbHostHubRecoveryRequestedPort = 0;
volatile bool usbHostHubRecoveryRequestedAutomatic = false;
volatile bool usbHostHubRecoveryRequestedAllowPowerCycle = true;
volatile uint8_t usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_IDLE;
volatile bool usbHostHubQueryComplete = false;
volatile bool usbHostHubQuerySuccess = false;
volatile bool usbHostHubPowerComplete = false;
volatile bool usbHostHubPowerSuccess = false;
volatile bool usbHostHubPortConnected = false;
volatile bool usbHostHubPortConnectionChanged = false;
volatile uint16_t usbHostHubPortStatusBits = 0;
volatile uint16_t usbHostHubPortChangeBits = 0;
volatile uint8_t usbHostHubRecoveryLastResult = USB_HOST_HUB_RECOVERY_NONE;
volatile uint8_t usbHostHubRecoveryHubAddr = 0;
volatile uint8_t usbHostHubRecoveryPort = 0;
volatile bool usbHostHubRecoveryAutomatic = false;
volatile bool usbHostHubRecoveryAllowPowerCycle = true;
volatile bool usbHostHubRecoveryPowerCycleDone = false;
volatile uint8_t usbHostHubAutomaticAttemptCount = 0;
volatile uint32_t usbHostHubAutomaticNextAttemptMs = 0;
volatile uint32_t usbHostHubRecoveryRequestCount = 0;
volatile uint32_t usbHostHubRecoverySuccessCount = 0;
volatile uint32_t usbHostHubRecoveryFailureCount = 0;
volatile uint32_t usbHostHubRecoveryStartedAtMs = 0;
volatile uint32_t usbHostHubRecoveryLastRequestMs = 0;
volatile uint32_t usbHostHubRecoveryNextActionMs = 0;
volatile uint32_t usbHostHubHardwareResetCount = 0;
volatile uint32_t usbHostHubLastHardwareResetMs = 0;
volatile uint32_t usbHostPortPowerCycleCount = 0;
volatile bool usbHostLeftPortPowerEnabled = true;
volatile bool usbHostRightPortPowerEnabled = true;
tusb_control_request_t usbHostHubStatusRequest = {};
uint8_t usbHostHubStatusBuffer[sizeof(hub_port_status_response_t)] = {};

#if defined(USB_HOST_ENUM_WATCHDOG_ENABLED)
// Always on, not only in the boot window (usb_host_enum_watchdog.h).
usb_host_enum_watchdog::Watchdog usbHostEnumWatchdog;
uint32_t usbHostEnumStallReleaseCount = 0;
uint32_t usbHostEnumRetryCount = 0;
#endif

#if !defined(ADAPT_USB_HOST_NATIVE_RHPORT)
constexpr PIO_USB_PINOUT kUsbHostPinout =
#ifdef PIN_USB_HOST_DMDP
  PIO_USB_PINOUT_DMDP;
#else
  PIO_USB_PINOUT_DPDM;
#endif

uint8_t readUsbHostPinLevel(uint8_t pin) {
  return gpio_get(pin) ? 1 : 0;
}

uint8_t physicalUsbHostPinLevel(uint8_t pin) {
  // PIO-USB inverts the GPIO input path when it owns the USB pins.
  if (usbHostStarted) {
    return gpio_get(pin) ? 0 : 1;
  }
  return readUsbHostPinLevel(pin);
}

uint8_t usbHostDmPin() {
  return (kUsbHostPinout == PIO_USB_PINOUT_DMDP) ? (PIN_USB_HOST_DP - 1) : (PIN_USB_HOST_DP + 1);
}

uint8_t usbHostPioLineState() {
  const uint8_t dp = physicalUsbHostPinLevel(PIN_USB_HOST_DP);
  const uint8_t dm = physicalUsbHostPinLevel(usbHostDmPin());
  return (dm << 1) | dp;
}
#endif

void initOnboardUsbHubHardwarePins() {
#if defined(ADAPT_HAS_ONBOARD_USB_HUB_RESET)
  gpio_init(PIN_USB_HUB_RESET);
  gpio_disable_pulls(PIN_USB_HUB_RESET);
  gpio_put(PIN_USB_HUB_RESET, 1);
  gpio_set_dir(PIN_USB_HUB_RESET, GPIO_OUT);
#endif
#if defined(ADAPT_HAS_USB_HOST_PORT_POWER_SWITCHES)
  gpio_init(PIN_USB_HOST_LEFT_PWR_EN);
  gpio_disable_pulls(PIN_USB_HOST_LEFT_PWR_EN);
  gpio_put(PIN_USB_HOST_LEFT_PWR_EN, 1);
  gpio_set_dir(PIN_USB_HOST_LEFT_PWR_EN, GPIO_OUT);

  gpio_init(PIN_USB_HOST_RIGHT_PWR_EN);
  gpio_disable_pulls(PIN_USB_HOST_RIGHT_PWR_EN);
  gpio_put(PIN_USB_HOST_RIGHT_PWR_EN, 1);
  gpio_set_dir(PIN_USB_HOST_RIGHT_PWR_EN, GPIO_OUT);
#endif
  __atomic_store_n(&usbHostLeftPortPowerEnabled, true, __ATOMIC_RELEASE);
  __atomic_store_n(&usbHostRightPortPowerEnabled, true, __ATOMIC_RELEASE);
}

void setPhysicalHubPortPower(uint8_t port, bool enabled) {
#if defined(ADAPT_HAS_USB_HOST_PORT_POWER_SWITCHES)
  const uint8_t pin = usb_host_hub_power_control::portPowerPinForHubPort(
      port,
      ADAPT_USB_HOST_LEFT_ROOT_PORT,
      ADAPT_USB_HOST_RIGHT_ROOT_PORT,
      PIN_USB_HOST_LEFT_PWR_EN,
      PIN_USB_HOST_RIGHT_PWR_EN);
  if (pin == usb_host_hub_power_control::kInvalidPin) {
    return;
  }
  const bool wasEnabled = (pin == PIN_USB_HOST_LEFT_PWR_EN)
      ? __atomic_load_n(&usbHostLeftPortPowerEnabled, __ATOMIC_ACQUIRE)
      : __atomic_load_n(&usbHostRightPortPowerEnabled, __ATOMIC_ACQUIRE);
  gpio_put(pin, enabled ? 1 : 0);
  if (pin == PIN_USB_HOST_LEFT_PWR_EN) {
    __atomic_store_n(&usbHostLeftPortPowerEnabled, enabled, __ATOMIC_RELEASE);
  } else if (pin == PIN_USB_HOST_RIGHT_PWR_EN) {
    __atomic_store_n(&usbHostRightPortPowerEnabled, enabled, __ATOMIC_RELEASE);
  }
  if (wasEnabled && !enabled) {
    usbHostPortPowerCycleCount++;
  }
#else
  (void)port;
  (void)enabled;
#endif
}

void restoreAllPhysicalHubPortPower() {
#if defined(ADAPT_HAS_USB_HOST_PORT_POWER_SWITCHES)
  gpio_put(PIN_USB_HOST_LEFT_PWR_EN, 1);
  gpio_put(PIN_USB_HOST_RIGHT_PWR_EN, 1);
#endif
  __atomic_store_n(&usbHostLeftPortPowerEnabled, true, __ATOMIC_RELEASE);
  __atomic_store_n(&usbHostRightPortPowerEnabled, true, __ATOMIC_RELEASE);
}

void pulseOnboardHubHardwareReset() {
#if defined(ADAPT_HAS_ONBOARD_USB_HUB_RESET)
  restoreAllPhysicalHubPortPower();
  gpio_put(PIN_USB_HUB_RESET, 0);
  delay(usb_host_hub_power_control::kHubResetPulseMs);
  gpio_put(PIN_USB_HUB_RESET, 1);
  delay(usb_host_hub_power_control::kHubResetSettleMs);
  usbHostHubHardwareResetCount++;
  usbHostHubLastHardwareResetMs = millis();
#endif
}

uint8_t findOnboardHubAddress() {
#if defined(ADAPT_HAS_ONBOARD_USB_HUB)
  const uint8_t firstHubAddress = CFG_TUH_DEVICE_MAX + 1;
  const uint8_t lastHubAddress = CFG_TUH_DEVICE_MAX + CFG_TUH_HUB;
  root_port_t* root = &pio_usb_root_port[0];
  if (root->root_device != nullptr) {
    const uint8_t address = static_cast<uint8_t>(root->root_device->address);
    if (address >= firstHubAddress && address <= lastHubAddress &&
        tuh_mounted(address)) {
      return address;
    }
  }

  for (uint8_t address = firstHubAddress;
       address <= lastHubAddress; ++address) {
    tuh_bus_info_t busInfo = {};
    if (tuh_mounted(address) && tuh_bus_info_get(address, &busInfo) &&
        busInfo.hub_addr == 0) {
      return address;
    }
  }
#endif
  return 0;
}

bool hubPortHasEnumeratedDevice(uint8_t hubAddress, uint8_t port) {
  if (hubAddress == 0 || port == 0) {
    return false;
  }

  const uint8_t lastAddress = CFG_TUH_DEVICE_MAX + CFG_TUH_HUB;
  for (uint8_t address = 1; address <= lastAddress; ++address) {
    if (address == hubAddress || !tuh_mounted(address)) {
      continue;
    }

    uint8_t currentAddress = address;
    for (uint8_t depth = 0; depth < 4; ++depth) {
      tuh_bus_info_t busInfo = {};
      if (!tuh_bus_info_get(currentAddress, &busInfo) ||
          busInfo.hub_addr == 0) {
        break;
      }
      if (busInfo.hub_addr == hubAddress) {
        if (busInfo.hub_port == port) {
          return true;
        }
        break;
      }
      currentAddress = busInfo.hub_addr;
    }
  }
  return false;
}

void queueHubPortConnectionEvent(uint8_t hubAddress,
                                 uint8_t port,
                                 hcd_eventid_t eventId) {
  hcd_event_t event = {};
  event.rhport = kUsbHostRhport;
  event.event_id = static_cast<uint8_t>(eventId);
  event.connection.hub_addr = hubAddress;
  event.connection.hub_port = port;
  hcd_event_handler(&event, false);
}

void hubPortStatusQueryComplete(tuh_xfer_t* transfer) {
  bool success = false;
  bool connected = false;
  bool connectionChanged = false;
  if (transfer != nullptr && transfer->result == XFER_RESULT_SUCCESS &&
      transfer->actual_len >= sizeof(hub_port_status_response_t)) {
    const hub_port_status_response_t* response =
        reinterpret_cast<const hub_port_status_response_t*>(
            usbHostHubStatusBuffer);
    connected = response->status.connection;
    connectionChanged = response->change.connection;
    __atomic_store_n(
        &usbHostHubPortStatusBits, response->status.value, __ATOMIC_RELEASE);
    __atomic_store_n(
        &usbHostHubPortChangeBits, response->change.value, __ATOMIC_RELEASE);
    success = true;
  }
  __atomic_store_n(&usbHostHubPortConnected, connected, __ATOMIC_RELEASE);
  __atomic_store_n(
      &usbHostHubPortConnectionChanged,
      connectionChanged,
      __ATOMIC_RELEASE);
  __atomic_store_n(&usbHostHubQuerySuccess, success, __ATOMIC_RELEASE);
  __atomic_store_n(&usbHostHubQueryComplete, true, __ATOMIC_RELEASE);
}

bool submitHubPortStatusQuery(uint8_t hubAddress, uint8_t port) {
  __atomic_store_n(&usbHostHubQueryComplete, false, __ATOMIC_RELEASE);
  __atomic_store_n(&usbHostHubQuerySuccess, false, __ATOMIC_RELEASE);
  memset(&usbHostHubStatusRequest, 0, sizeof(usbHostHubStatusRequest));
  memset(usbHostHubStatusBuffer, 0, sizeof(usbHostHubStatusBuffer));
  usbHostHubStatusRequest.bmRequestType = 0xA3;
  usbHostHubStatusRequest.bRequest = HUB_REQUEST_GET_STATUS;
  usbHostHubStatusRequest.wIndex = port;
  usbHostHubStatusRequest.wLength = sizeof(usbHostHubStatusBuffer);

  tuh_xfer_t transfer = {};
  transfer.daddr = hubAddress;
  transfer.ep_addr = 0;
  transfer.setup = &usbHostHubStatusRequest;
  transfer.buffer = usbHostHubStatusBuffer;
  transfer.complete_cb = hubPortStatusQueryComplete;
  return tuh_control_xfer(&transfer);
}

void hubPortPowerComplete(tuh_xfer_t* transfer) {
  const bool success =
      transfer != nullptr && transfer->result == XFER_RESULT_SUCCESS;
  __atomic_store_n(&usbHostHubPowerSuccess, success, __ATOMIC_RELEASE);
  __atomic_store_n(&usbHostHubPowerComplete, true, __ATOMIC_RELEASE);
}

bool submitHubPortPower(uint8_t hubAddress, uint8_t port, bool enabled) {
  __atomic_store_n(&usbHostHubPowerComplete, false, __ATOMIC_RELEASE);
  __atomic_store_n(&usbHostHubPowerSuccess, false, __ATOMIC_RELEASE);
  return enabled
      ? hub_port_set_feature(hubAddress, port, HUB_FEATURE_PORT_POWER,
                             hubPortPowerComplete, 0)
      : hub_port_clear_feature(hubAddress, port, HUB_FEATURE_PORT_POWER,
                               hubPortPowerComplete, 0);
}

bool submitHubPortConnectionChangeClear(uint8_t hubAddress, uint8_t port) {
  __atomic_store_n(&usbHostHubPowerComplete, false, __ATOMIC_RELEASE);
  __atomic_store_n(&usbHostHubPowerSuccess, false, __ATOMIC_RELEASE);
  return hub_port_clear_feature(
      hubAddress, port, HUB_FEATURE_PORT_CONNECTION_CHANGE,
      hubPortPowerComplete, 0);
}


void finishHubPortRecovery(uint8_t result) {
  restoreAllPhysicalHubPortPower();
  usbHostHubRecoveryLastResult = result;
  if (result == USB_HOST_HUB_RECOVERY_SUCCESS) {
    usbHostHubRecoverySuccessCount++;
  } else {
    usbHostHubRecoveryFailureCount++;
  }
#if defined(USB_HOST_ENUM_WATCHDOG_ENABLED)
  if (result == USB_HOST_HUB_RECOVERY_SUCCESS ||
      result == USB_HOST_HUB_RECOVERY_NO_DEVICE) {
    usbHostEnumWatchdog.forget(usbHostHubRecoveryHubAddr,
                               usbHostHubRecoveryPort);
  } else if (result == USB_HOST_HUB_RECOVERY_TIMEOUT) {
    // The silent device was removed to free the enumeration; attach it
    // again rather than leave a plugged-in pad unmounted until replug.
    usbHostEnumWatchdog.scheduleRetry(usbHostHubRecoveryHubAddr,
                                      usbHostHubRecoveryPort, false,
                                      millis());
  } else if (result == USB_HOST_HUB_RECOVERY_CONTROL_BUSY ||
             result == USB_HOST_HUB_RECOVERY_QUERY_FAILED) {
    // Nothing was reset when powerCycleDone is still false. A refused manual
    // reset before power-cycling is retried as manual; after a power cycle has
    // already executed (or when a bus-only reset was requested), retry without
    // cycling power.
    usbHostEnumWatchdog.scheduleRetry(
        usbHostHubRecoveryHubAddr,
        usbHostHubRecoveryPort,
        !usbHostHubRecoveryAutomatic && usbHostHubRecoveryAllowPowerCycle &&
            !usbHostHubRecoveryPowerCycleDone,
        millis());
  }
#endif
  usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_IDLE;
  usbHostHubQueryComplete = false;
  usbHostHubQuerySuccess = false;
  usbHostHubPowerComplete = false;
  usbHostHubPowerSuccess = false;
  usbHostHubRecoveryPowerCycleDone = false;
  usbHostHubRecoveryNextActionMs = 0;
}

bool hubPortRecoverySatisfied() {
  // A manual port reset is successful when TinyUSB configures the device.
  // Authentication readiness is a later protocol state and must never turn a
  // successfully mounted donor into an automatic remove/reset loop.
  return hubPortHasEnumeratedDevice(
      usbHostHubRecoveryHubAddr, usbHostHubRecoveryPort);
}

bool beginHubPortRecovery(uint8_t port,
                          bool automatic,
                          bool allowPowerCycle = true) {
  if (usbHostHubRecoveryPhase != USB_HOST_HUB_RECOVERY_IDLE || port == 0) {
    return false;
  }

  const uint8_t hubAddress = findOnboardHubAddress();
  usbHostHubRecoveryRequestCount++;
  usbHostHubRecoveryLastRequestMs = millis();
  usbHostHubRecoveryHubAddr = hubAddress;
  usbHostHubRecoveryPort = port;
  usbHostHubRecoveryAutomatic = automatic;
  usbHostHubRecoveryAllowPowerCycle = allowPowerCycle;
  usbHostHubRecoveryPowerCycleDone = false;
  usbHostHubRecoveryLastResult = USB_HOST_HUB_RECOVERY_NONE;
  usbHostHubPortConnected = false;
  usbHostHubPortConnectionChanged = false;
  usbHostHubPortStatusBits = 0;
  usbHostHubPortChangeBits = 0;
  usbHostHubQueryComplete = false;
  usbHostHubQuerySuccess = false;
  usbHostHubPowerComplete = false;
  usbHostHubPowerSuccess = false;

  if (hubAddress == 0) {
    finishHubPortRecovery(USB_HOST_HUB_RECOVERY_NO_HUB);
    return false;
  }

  usbHostHubRecoveryStartedAtMs = millis();
  usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_QUERY;
  if (!submitHubPortStatusQuery(hubAddress, port)) {
    finishHubPortRecovery(USB_HOST_HUB_RECOVERY_CONTROL_BUSY);
    return false;
  }
  return true;
}

void serviceHubPortRecovery() {
  const uint32_t now = millis();
  if (usbHostHubRecoveryPhase == USB_HOST_HUB_RECOVERY_IDLE) {
    if (__atomic_exchange_n(
            &usbHostHubRecoveryRequested, false, __ATOMIC_ACQ_REL)) {
      const uint8_t port = __atomic_load_n(
          &usbHostHubRecoveryRequestedPort, __ATOMIC_ACQUIRE);
      const bool automatic = __atomic_load_n(
          &usbHostHubRecoveryRequestedAutomatic, __ATOMIC_ACQUIRE);
      const bool allowPowerCycle = __atomic_load_n(
          &usbHostHubRecoveryRequestedAllowPowerCycle, __ATOMIC_ACQUIRE);
      beginHubPortRecovery(port, automatic, allowPowerCycle);
    }
    return;
  }

  if (usbHostHubRecoveryPhase == USB_HOST_HUB_RECOVERY_QUERY) {
    if (!__atomic_load_n(&usbHostHubQueryComplete, __ATOMIC_ACQUIRE)) {
      if ((now - usbHostHubRecoveryStartedAtMs) >=
          kUsbHostHubQueryTimeoutMs) {
        finishHubPortRecovery(USB_HOST_HUB_RECOVERY_QUERY_FAILED);
      }
      return;
    }
    if (!__atomic_load_n(&usbHostHubQuerySuccess, __ATOMIC_ACQUIRE)) {
      finishHubPortRecovery(USB_HOST_HUB_RECOVERY_QUERY_FAILED);
      return;
    }
    if (!__atomic_load_n(&usbHostHubPortConnected, __ATOMIC_ACQUIRE)) {
      finishHubPortRecovery(USB_HOST_HUB_RECOVERY_NO_DEVICE);
      return;
    }

    if (hubPortHasEnumeratedDevice(
            usbHostHubRecoveryHubAddr, usbHostHubRecoveryPort)) {
      if (usbHostHubRecoveryAutomatic) {
        finishHubPortRecovery(USB_HOST_HUB_RECOVERY_SUCCESS);
        return;
      }
      queueHubPortConnectionEvent(
          usbHostHubRecoveryHubAddr,
          usbHostHubRecoveryPort,
          HCD_EVENT_DEVICE_REMOVE);
    }
    // Mirror TinyUSB's hub connection-change sequence. A connected port is
    // not eligible for reset/enumeration until C_PORT_CONNECTION has been
    // acknowledged; clearing it before the synthetic attach prevents the hub
    // interrupt endpoint and our recovery state from competing over EP0.
    if (__atomic_load_n(
            &usbHostHubPortConnectionChanged, __ATOMIC_ACQUIRE)) {
      if (!submitHubPortConnectionChangeClear(
              usbHostHubRecoveryHubAddr, usbHostHubRecoveryPort)) {
        finishHubPortRecovery(USB_HOST_HUB_RECOVERY_CONTROL_BUSY);
        return;
      }
      usbHostHubRecoveryStartedAtMs = now;
      usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_WAIT_CONNECTION_CLEAR;
      return;
    }
    const uint16_t portStatusBits = __atomic_load_n(
        &usbHostHubPortStatusBits, __ATOMIC_ACQUIRE);
    if (!usb_host_hub_power_control::shouldPowerCyclePortOnQuery(
            usbHostHubRecoveryAutomatic,
            usbHostHubRecoveryPowerCycleDone,
            portStatusBits,
            static_cast<uint16_t>(1u << HUB_FEATURE_PORT_ENABLE),
            usbHostHubRecoveryAllowPowerCycle)) {
      // Automatic recovery on a port that is still enabled (e.g. after a
      // transient EP0 submission failure), or any recovery that has already
      // completed its power cycle, retries attach directly.
      queueHubPortConnectionEvent(
          usbHostHubRecoveryHubAddr,
          usbHostHubRecoveryPort,
          HCD_EVENT_DEVICE_ATTACH);
      usbHostHubRecoveryStartedAtMs = now;
      usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_WAIT_READY;
      return;
    }
    // The onboard hub and downstream VBUS remain powered across an RP2040
    // firmware reboot on V1.0/V1.1, while V1.2 switches downstream VBUS per
    // port. Power-cycle only this connected, unenumerated port once, then
    // query and acknowledge any connection change before asking TinyUSB to
    // enumerate it.
    if (!submitHubPortPower(
            usbHostHubRecoveryHubAddr, usbHostHubRecoveryPort, false)) {
      finishHubPortRecovery(USB_HOST_HUB_RECOVERY_CONTROL_BUSY);
      return;
    }
    usbHostHubRecoveryPowerCycleDone = true;
    usbHostHubRecoveryStartedAtMs = now;
    usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_WAIT_POWER_OFF;
    return;
  }

  if (usbHostHubRecoveryPhase == USB_HOST_HUB_RECOVERY_WAIT_POWER_OFF) {
    if (!__atomic_load_n(&usbHostHubPowerComplete, __ATOMIC_ACQUIRE)) {
      if ((now - usbHostHubRecoveryStartedAtMs) >=
          kUsbHostHubQueryTimeoutMs) {
        finishHubPortRecovery(USB_HOST_HUB_RECOVERY_QUERY_FAILED);
      }
      return;
    }
    if (!__atomic_load_n(&usbHostHubPowerSuccess, __ATOMIC_ACQUIRE)) {
      finishHubPortRecovery(USB_HOST_HUB_RECOVERY_QUERY_FAILED);
      return;
    }
    setPhysicalHubPortPower(usbHostHubRecoveryPort, false);
    usbHostHubRecoveryNextActionMs = now + kUsbHostHubPowerOffMs;
    usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_WAIT_POWER_ON_SUBMIT;
    return;
  }

  if (usbHostHubRecoveryPhase == USB_HOST_HUB_RECOVERY_WAIT_POWER_ON_SUBMIT) {
    if (static_cast<int32_t>(now - usbHostHubRecoveryNextActionMs) < 0) {
      return;
    }
    setPhysicalHubPortPower(usbHostHubRecoveryPort, true);
    if (!submitHubPortPower(
            usbHostHubRecoveryHubAddr, usbHostHubRecoveryPort, true)) {
      if ((now - usbHostHubRecoveryStartedAtMs) >=
          kUsbHostHubQueryTimeoutMs + kUsbHostHubPowerOffMs) {
        finishHubPortRecovery(USB_HOST_HUB_RECOVERY_CONTROL_BUSY);
      }
      return;
    }
    usbHostHubRecoveryStartedAtMs = now;
    usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_WAIT_POWER_ON;
    return;
  }

  if (usbHostHubRecoveryPhase == USB_HOST_HUB_RECOVERY_WAIT_POWER_ON) {
    if (!__atomic_load_n(&usbHostHubPowerComplete, __ATOMIC_ACQUIRE)) {
      if ((now - usbHostHubRecoveryStartedAtMs) >=
          kUsbHostHubQueryTimeoutMs) {
        finishHubPortRecovery(USB_HOST_HUB_RECOVERY_QUERY_FAILED);
      }
      return;
    }
    if (!__atomic_load_n(&usbHostHubPowerSuccess, __ATOMIC_ACQUIRE)) {
      finishHubPortRecovery(USB_HOST_HUB_RECOVERY_QUERY_FAILED);
      return;
    }
    usbHostHubRecoveryNextActionMs = now + kUsbHostHubPowerOnSettleMs;
    usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_WAIT_ATTACH;
    return;
  }

  if (usbHostHubRecoveryPhase == USB_HOST_HUB_RECOVERY_WAIT_ATTACH) {
    if (static_cast<int32_t>(now - usbHostHubRecoveryNextActionMs) < 0) {
      return;
    }
    if (hubPortRecoverySatisfied()) {
      finishHubPortRecovery(USB_HOST_HUB_RECOVERY_SUCCESS);
      return;
    }
    usbHostHubRecoveryStartedAtMs = now;
    if (!submitHubPortStatusQuery(
            usbHostHubRecoveryHubAddr, usbHostHubRecoveryPort)) {
      // After a power cycle, EP0 busy typically means the hub interrupt
      // endpoint already triggered native enumeration for this port. Wait for
      // it to mount instead of aborting and cycling power again.
      if (usbHostHubRecoveryPowerCycleDone) {
        usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_WAIT_READY;
        return;
      }
      finishHubPortRecovery(USB_HOST_HUB_RECOVERY_CONTROL_BUSY);
      return;
    }
    usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_QUERY;
    return;
  }

  if (usbHostHubRecoveryPhase ==
      USB_HOST_HUB_RECOVERY_WAIT_CONNECTION_CLEAR) {
    if (!__atomic_load_n(&usbHostHubPowerComplete, __ATOMIC_ACQUIRE)) {
      if ((now - usbHostHubRecoveryStartedAtMs) >=
          kUsbHostHubQueryTimeoutMs) {
        finishHubPortRecovery(USB_HOST_HUB_RECOVERY_QUERY_FAILED);
      }
      return;
    }
    if (!__atomic_load_n(&usbHostHubPowerSuccess, __ATOMIC_ACQUIRE)) {
      finishHubPortRecovery(USB_HOST_HUB_RECOVERY_QUERY_FAILED);
      return;
    }
    queueHubPortConnectionEvent(
        usbHostHubRecoveryHubAddr,
        usbHostHubRecoveryPort,
        HCD_EVENT_DEVICE_ATTACH);
    usbHostHubRecoveryStartedAtMs = now;
    usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_WAIT_READY;
    return;
  }

  if (usbHostHubRecoveryPhase == USB_HOST_HUB_RECOVERY_WAIT_READY) {
    if (hubPortRecoverySatisfied()) {
      finishHubPortRecovery(USB_HOST_HUB_RECOVERY_SUCCESS);
    } else if ((now - usbHostHubRecoveryStartedAtMs) >=
               kUsbHostHubReadyTimeoutMs) {
      // TinyUSB has no control-transfer timeout. If the reset device remains
      // silent at address zero, explicitly remove this port so its pending
      // EP0 transfer and enumerating_daddr are released before another try.
      queueHubPortConnectionEvent(
          usbHostHubRecoveryHubAddr,
          usbHostHubRecoveryPort,
          HCD_EVENT_DEVICE_REMOVE);
      finishHubPortRecovery(USB_HOST_HUB_RECOVERY_TIMEOUT);
    }
  }
}

void issueRootReconnectKick(bool resetKickBudget,
                            bool hardwareHubReset = false) {
#if defined(ADAPT_USB_HOST_NATIVE_RHPORT)
  (void)hardwareHubReset;
  if (resetKickBudget) {
    usbHostAttachKickCount = 0;
  }
  hcd_event_device_remove(kUsbHostRhport, false);
  hcd_port_reset(kUsbHostRhport);
  delay(30);
  hcd_port_reset_end(kUsbHostRhport);
  usbHostLastAttachKickMs = millis();
  usbHostStartedAtMs = usbHostLastAttachKickMs;
  usbHostAttachKickCount++;
#else
  root_port_t* root = &pio_usb_root_port[0];
  restoreAllPhysicalHubPortPower();
  __atomic_store_n(&usbHostHubRecoveryRequested, false, __ATOMIC_RELEASE);
  usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_IDLE;
  usbHostHubQueryComplete = false;
  usbHostHubQuerySuccess = false;
  usbHostHubPowerComplete = false;
  usbHostHubPowerSuccess = false;
  usbHostHubRecoveryHubAddr = 0;
  if (resetKickBudget) {
    usbHostAttachKickCount = 0;
  }

  hcd_event_device_remove(kUsbHostRhport, false);
  if (hardwareHubReset) {
    pulseOnboardHubHardwareReset();
  }
  pio_usb_host_port_reset_start(0);
  delay(30);
  pio_usb_host_port_reset_end(0);
  root->connected = false;
  root->suspended = false;
  root->event = EVENT_NONE;
  root->ints = 0;
  root->failed_count = 0;
  root->addr0_exists = false;
  root->root_device = nullptr;
  root->ints |= kPioUsbConnectInterruptBit;
  usbHostLastAttachKickMs = millis();
  usbHostStartedAtMs = usbHostLastAttachKickMs;
  usbHostAttachKickCount++;
#endif
}

bool hasEnumeratedUsbHostAddress() {
  tusb_desc_device_t descriptor = {};
  const uint8_t lastAddress = CFG_TUH_DEVICE_MAX + CFG_TUH_HUB;
  for (uint8_t address = 1; address <= lastAddress; ++address) {
    // TinyUSB keeps allocated device slots (and therefore readable local
    // descriptor storage) while an address is still unconfigured or after a
    // failed enumeration. Only a mounted/configured address proves that the
    // root or a downstream hub has actually enumerated. Treating a stale slot
    // as live suppresses every remaining root reconnect kick.
    if (tuh_mounted(address) &&
        tuh_descriptor_get_device_local(address, &descriptor)) {
      return true;
    }
  }
  return false;
}

void serviceStaleRootAttachKick() {
#if defined(ADAPT_USB_HOST_NATIVE_RHPORT)
  // The native RP2040 HCD owns connect-state and reset recovery. The PIO-USB
  // attach-edge workaround below must never inspect or reset its root state.
  return;
#else
  if (!usbHostStarted || !tuh_inited() || hasEnumeratedUsbHostAddress()) {
    return;
  }

  root_port_t* root = &pio_usb_root_port[0];
  if (!root->initialized || !root->connected) {
    return;
  }

  const uint32_t now = millis();
  if (usbHostStartedAtMs == 0 || (now - usbHostStartedAtMs) < 250) {
    return;
  }
  const uint32_t kickCooldownMs =
      (usbHostHubLastHardwareResetMs != 0 &&
       (now - usbHostHubLastHardwareResetMs) <
           usb_host_hub_power_control::kPostHardwareHubResetKickCooldownMs)
          ? usb_host_hub_power_control::kPostHardwareHubResetKickCooldownMs
          : 500u;
  if (usbHostAttachKickCount >= 4 ||
      (usbHostLastAttachKickMs != 0 &&
       (now - usbHostLastAttachKickMs) < kickCooldownMs)) {
    return;
  }

  // A firmware reboot leaves downstream dongles powered, so PIO-USB can miss
  // the attach edge that a physical reinsert would generate. Re-queue a clean
  // root-hub remove/attach without deinitializing TinyUSB device-side CDC.
  // Hold SE0 briefly first; escalate to a hardware FE1.1S XRSTJ pulse if an
  // earlier soft kick failed to enumerate the onboard hub.
  const bool hardHubReset = usb_host_hub_power_control::shouldHardwareResetHub(
      false, false, usbHostAttachKickCount);
  issueRootReconnectKick(false, hardHubReset);
#endif
}

void serviceOnboardHubSilenceWatchdog() {
#if defined(ADAPT_HAS_ONBOARD_USB_HUB) && !defined(ADAPT_USB_HOST_NATIVE_RHPORT)
  if (!usbHostStarted || !tuh_inited()) {
    return;
  }
  const uint32_t now = millis();
  static uint32_t lastCheckMs = 0;
  if ((uint32_t)(now - lastCheckMs) < 25u) {
    return;
  }
  lastCheckMs = now;

  const uint8_t hubAddr = findOnboardHubAddress();
  static uint8_t trackedHubAddr = 0;
  static uint32_t lastGoodCount = 0;
  static uint32_t silentBaseErr = 0;
  static uint32_t lastRecoverMs = 0;

  if (hubAddr == 0 || pio_usb_root_port[0].suspended) {
    trackedHubAddr = 0;
    return;
  }

  for (uint8_t ep = 0; ep < PIO_USB_EP_POOL_CNT; ++ep) {
    pio_usb_host_poll_diag_t poll = {};
    if (!pio_usb_host_poll_diag_snapshot(ep, &poll) || !poll.valid) {
      continue;
    }
    if (poll.dev_addr != hubAddr || (poll.ep_addr & 0x80u) == 0) {
      continue;
    }
    const uint32_t good = poll.data_acks + poll.naks;
    const uint32_t err = poll.error_no_rx_eop;
    if (trackedHubAddr != hubAddr || good != lastGoodCount || err < silentBaseErr) {
      trackedHubAddr = hubAddr;
      lastGoodCount = good;
      silentBaseErr = err;
      return;
    }
    if ((uint32_t)(err - silentBaseErr) >= 50u &&
        (lastRecoverMs == 0 || (uint32_t)(now - lastRecoverMs) >= 2000u)) {
      lastRecoverMs = now;
      trackedHubAddr = 0;
      issueRootReconnectKick(
          false,
          usb_host_hub_power_control::shouldHardwareResetHub(
              false, true, usbHostAttachKickCount));
    }
    return;
  }
#endif
}

void serviceBootEnumerationChurnRecovery() {
#if defined(ADAPT_USB_HOST_NATIVE_RHPORT)
  return;
#endif
#if defined(ADAPT_HAS_ONBOARD_USB_HUB)
  if (!usbHostStarted || !tuh_inited() || usbHostBootChurnRecoveryDone) {
    return;
  }

  const uint32_t now = millis();
  const uint32_t age = now - usbHostStartedAtMs;
  if (age < 1500) {
    return;
  }

#ifdef ENABLE_XBOX_WIRELESS_ADAPTER_FIRMWARE_LAB
  const UsbXInputHostStatus wirelessHost = usb_xinput_host_status();
  if (wirelessHost.xbox_wireless_adapter_seen &&
      wirelessHost.xbox_wireless_adapter_loader_enabled) {
    // Firmware transfer monopolizes the FE1.1S long enough that a controller
    // already present on another port can miss its initial enumeration. Once
    // the loader and base radio transactions release the bus, query all four
    // downstream ports. The automatic recovery path leaves mounted devices
    // untouched and synthesizes attach only for connected, unenumerated ports.
    if (!usb_xbox_wireless_adapter_transport_ready()) {
      return;
    }
    if (usbHostHubAutomaticAttemptCount < 4 &&
        usbHostHubRecoveryPhase == USB_HOST_HUB_RECOVERY_IDLE &&
        !__atomic_load_n(&usbHostHubRecoveryRequested, __ATOMIC_ACQUIRE)) {
      const uint8_t port = usbHostHubAutomaticAttemptCount + 1;
      usbHostHubAutomaticAttemptCount++;
      beginHubPortRecovery(port, true);
      return;
    }
    if (usbHostHubAutomaticAttemptCount >= 4 &&
        usbHostHubRecoveryPhase == USB_HOST_HUB_RECOVERY_IDLE) {
      usbHostBootChurnRecoveryDone = true;
    }
    return;
  }
#endif

#ifdef ENABLE_USB_AUTH_SIDECAR
  if (get_effective_output_mode() == OUTPUT_XBOXONE) {
    const XboxOneAuthSidecarStatus xbox =
        xbone_auth_passthrough_status();
    const bool autoXboxPersonality =
        is_auto_output_mode_selected() &&
        ((autoDetectState == AUTO_STATE_IDLE &&
          autoDetectProbeStage == AUTO_PROBE_XBOXONE) ||
         autoDetectState == AUTO_STATE_XBOX_ONE);
    // A warm Auto-personality reboot can leave a qualified GIP donor powered
    // but unenumerated. Recover only connected, unenumerated hub ports; the
    // automatic path leaves every already-mounted controller alone. Scan all
    // four FE1.1S downstream ports so donor and gameplay roles are independent.
    if (autoXboxPersonality && !xbox.mounted &&
        usbHostHubAutomaticAttemptCount < 4 &&
        usbHostHubRecoveryPhase == USB_HOST_HUB_RECOVERY_IDLE &&
        !__atomic_load_n(&usbHostHubRecoveryRequested, __ATOMIC_ACQUIRE)) {
      const uint8_t port = usbHostHubAutomaticAttemptCount + 1;
      usbHostHubAutomaticAttemptCount++;
      beginHubPortRecovery(port, true);
    }

    // Once mounted, donor startup packets need time to establish GIP readiness.
    // Never reset a mounted-but-not-ready donor: V1 cannot switch downstream
    // VBUS, and another reset can eject the only authentication device.
    if (xbox.dongle_ready || age >= 30000) {
      usbHostBootChurnRecoveryDone = true;
    }
    return;
  }
#endif

#ifdef ENABLE_INPUT_USB
  // The onboard hub can enumerate before one or more already-powered
  // controllers are ready. A single four-port pass is racy: a busy control
  // endpoint or a late-settling controller permanently consumes its only
  // recovery chance. Rescan for a bounded boot window. Automatic recovery
  // leaves every mounted port untouched and resets only a physically present,
  // unenumerated device.
  if (get_usb_device_count() >= 4) {
    usbHostBootChurnRecoveryDone = true;
    return;
  }
  if (age >= kUsbHostBootRecoveryWindowMs) {
    usbHostBootChurnRecoveryDone = true;
    return;
  }
  if (usbHostHubRecoveryPhase != USB_HOST_HUB_RECOVERY_IDLE ||
      __atomic_load_n(&usbHostHubRecoveryRequested, __ATOMIC_ACQUIRE) ||
      static_cast<int32_t>(now - usbHostHubAutomaticNextAttemptMs) < 0) {
    return;
  }

  const uint8_t port =
      static_cast<uint8_t>((usbHostHubAutomaticAttemptCount % 4) + 1);
  if (beginHubPortRecovery(port, true)) {
    usbHostHubAutomaticAttemptCount++;
    if ((usbHostHubAutomaticAttemptCount % 4) == 0) {
      usbHostHubAutomaticNextAttemptMs =
          now + kUsbHostHubAutomaticPassDelayMs;
    }
  } else {
    // The hub or EP0 can still be busy during startup. Do not advance to the
    // next physical port until this one was actually queried.
    usbHostHubAutomaticNextAttemptMs =
        now + kUsbHostHubAutomaticRetryDelayMs;
  }
  return;
#endif

  if (age >= kUsbHostBootRecoveryWindowMs) {
    usbHostBootChurnRecoveryDone = true;
    return;
  }

  const UsbHostCallbackStatus callbacks = usb_host_callback_status();
  if (callbacks.device_mount_count < 2 ||
      callbacks.device_umount_count == 0) {
    return;
  }
#ifdef ENABLE_INPUT_USB
  // Cumulative mount/unmount counts can balance to zero after the onboard
  // hub churns even while one recovered HID controller remains live. Use the
  // controller table that feeds neutral frames instead of that unreliable
  // subtraction.
  if (get_usb_device_count() != 1) {
    return;
  }
#else
  return;
#endif

  // Non-Xbox boot churn still uses one settled whole-bus reconnect. Xbox auth
  // uses the targeted port path above so a ready donor and console challenge
  // are never destroyed to recover an unrelated controller.
  usbHostBootChurnRecoveryDone = true;
  issueRootReconnectKick(false);
#endif
}

#if defined(USB_HOST_ENUM_WATCHDOG_ENABLED)
void enumWatchdogControlComplete(tuh_xfer_t* transfer) {
  (void)transfer;
}

// Downstream ports of the onboard FE1.1S.
constexpr uint8_t kOnboardHubPorts = 4;

bool isTinyUsbHubAddress(uint8_t address) {
  return address > CFG_TUH_DEVICE_MAX &&
         address <= CFG_TUH_DEVICE_MAX + CFG_TUH_HUB;
}

// Free an enumeration that stopped making progress (no reply ever came, or
// a step's EP0 request was never accepted).
void releaseStalledEnumeration(uint8_t hubAddress, uint8_t port) {
  usbHostEnumStallReleaseCount++;
  const bool unaddressed = reflex_tinyusb_host_enumerating_daddr() == 0;
  queueHubPortConnectionEvent(hubAddress, port, HCD_EVENT_DEVICE_REMOVE);
  if (!isTinyUsbHubAddress(hubAddress) || port == 0) {
    return;
  }
  if (unaddressed) {
    // Still at address 0: disable it so it cannot answer beside the next
    // device enumerated. EP0 may be what stalled; then this is skipped.
    (void)hub_port_clear_feature(hubAddress, port, HUB_FEATURE_PORT_ENABLE,
                                 enumWatchdogControlComplete, 0);
  }
  // TinyUSB re-arms the hub's status endpoint only when an enumeration
  // completes; a removed one never does, and the hub would go deaf to later
  // plugs. Harmless if it is already armed.
  (void)hub_edpt_status_xfer(hubAddress);
}

void retryEnumerationPort(uint8_t hubAddress, uint8_t port, bool forced) {
  usbHostEnumRetryCount++;
  if (hubAddress == 0) {
    // The onboard hub itself failed to enumerate.
    issueRootReconnectKick(false);
    return;
  }
  if (hubAddress == findOnboardHubAddress()) {
    // Automatic recovery leaves a port that has since mounted alone; a busy
    // EP0 or a timeout schedules the next retry (finishHubPortRecovery).
    beginHubPortRecovery(port, !forced);
    return;
  }
  // Behind a pad's own hub (an original Xbox pad): enumerate that port again.
  if (isTinyUsbHubAddress(hubAddress) && tuh_mounted(hubAddress)) {
    queueHubPortConnectionEvent(hubAddress, port, HCD_EVENT_DEVICE_ATTACH);
  }
}

void serviceEnumerationWatchdog() {
  if (!usbHostStarted || !tuh_inited()) {
    return;
  }
  usb_host_enum_watchdog::Observation observation = {};
  observation.now_ms = millis();
  observation.enumerating_daddr = reflex_tinyusb_host_enumerating_daddr();
  observation.progress_count = reflex_tinyusb_host_enum_callback_count();
  observation.dev0_hub_addr = reflex_tinyusb_host_dev0_hub_addr();
  observation.dev0_hub_port = reflex_tinyusb_host_dev0_hub_port();
  // Every bus that failed since the last pass, not only the latest: one
  // TinyUSB task call can abort two pads that attached together.
  while (observation.abort_count <
             usb_host_enum_watchdog::kMaxAbortsPerPass &&
         reflex_tinyusb_host_enum_abort_take(
             &observation.aborts[observation.abort_count].hub_addr,
             &observation.aborts[observation.abort_count].hub_port)) {
    observation.abort_count++;
  }
  if (reflex_tinyusb_host_enum_abort_lost_take()) {
    observation.aborts_lost = true;
    observation.onboard_hub_addr = findOnboardHubAddress();
    observation.onboard_hub_ports = kOnboardHubPorts;
  }
  observation.mount_count = usb_host_callback_mount_count();
  observation.recovery_idle =
      usbHostHubRecoveryPhase == USB_HOST_HUB_RECOVERY_IDLE &&
      !__atomic_load_n(&usbHostHubRecoveryRequested, __ATOMIC_ACQUIRE);
#ifdef ENABLE_XBOX_WIRELESS_ADAPTER_FIRMWARE_LAB
  // The adapter firmware upload holds the bus; nothing can progress.
  if (usb_xbox_wireless_adapter_bus_exclusive()) {
    observation.recovery_idle = false;
  }
#endif
  const usb_host_enum_watchdog::Decision decision =
      usbHostEnumWatchdog.service(observation);
  switch (decision.action) {
    case usb_host_enum_watchdog::Action::kReleaseStalled:
      releaseStalledEnumeration(decision.hub_addr, decision.hub_port);
      break;
    case usb_host_enum_watchdog::Action::kRetryPort:
      retryEnumerationPort(decision.hub_addr, decision.hub_port,
                           decision.forced);
      break;
    case usb_host_enum_watchdog::Action::kNone:
    default:
      break;
  }
}
#endif

#if defined(ADAPT_USB_HOST_NATIVE_RHPORT)
bool nativeUsbHostRoleReady() {
#if defined(ADAPT_USB_HOST_SWITCHED_VBUS)
  return usbHostVbusReady();
#else
  const uint32_t now = millis();
  if (!usbHostNativeRoleInitialized) {
    // TUSB320 ID is open-drain and active low when the USB-C port is the DFP
    // (host). The fitted 22K external pull-up is retained; the RP2040 pull-up
    // also keeps the input defined during power and cable transitions.
    gpio_init(PIN_TUSB_ID);
    gpio_set_dir(PIN_TUSB_ID, GPIO_IN);
    gpio_pull_up(PIN_TUSB_ID);
    usbHostNativeRoleSample = gpio_get(PIN_TUSB_ID) == 0;
    usbHostNativeRoleStable = false;
    usbHostNativeRoleChangedAtMs = now;
    usbHostNativeRoleInitialized = true;
  }

  const bool sample = gpio_get(PIN_TUSB_ID) == 0;
  if (sample != usbHostNativeRoleSample) {
    usbHostNativeRoleSample = sample;
    usbHostNativeRoleChangedAtMs = now;
  }
  if (sample != usbHostNativeRoleStable &&
      static_cast<uint32_t>(now - usbHostNativeRoleChangedAtMs) >=
          kUsbHostNativeRoleDebounceMs) {
    usbHostNativeRoleStable = sample;
  }
  return usbHostNativeRoleStable;
#endif
}

void stopNativeUsbHostForRoleChange() {
  if (!usbHostStarted) {
    return;
  }
  if (tuh_inited()) {
    tuh_deinit(kUsbHostRhport);
  }
  usbHostStarted = false;
  usbHostRootResetRequested = false;
  usbHostSetupPhase = 0;
}
#endif
}  // namespace

void usb_host_service_setup() {
  if (usbHostStarted) {
    return;
  }

  usbHostSetupCount++;
  usbHostSetupPhase = 1;
  initOnboardUsbHubHardwarePins();
#if defined(USB_HOST_PREINIT_LINES) && \
    !defined(ADAPT_USB_HOST_NATIVE_RHPORT)
  gpio_init(PIN_USB_HOST_DP);
  gpio_init(PIN_USB_HOST_DP + 1);
  gpio_set_dir(PIN_USB_HOST_DP, GPIO_IN);
  gpio_set_dir(PIN_USB_HOST_DP + 1, GPIO_IN);
  gpio_disable_pulls(PIN_USB_HOST_DP);
  gpio_disable_pulls(PIN_USB_HOST_DP + 1);
  delay(10);
#endif

  usbHostSetupPhase = 2;
#if !defined(ADAPT_USB_HOST_NATIVE_RHPORT)
  pio_usb_configuration_t pio_cfg = PIO_USB_DEFAULT_CONFIG;
  pio_cfg.pin_dp = PIN_USB_HOST_DP;
  pio_cfg.pinout = kUsbHostPinout;
  pio_cfg.pio_tx_num = kUsbHostPioTx;
  pio_cfg.sm_tx = kUsbHostSmTx;
  pio_cfg.tx_ch = kUsbHostDmaTx;
  pio_cfg.pio_rx_num = kUsbHostPioRx;
  pio_cfg.sm_rx = kUsbHostSmRx;
  pio_cfg.sm_eop = kUsbHostSmEop;

  // PS auth-provider devices need 1 ms interrupt polling; PIO-USB exposes this donor
  // hook as a weak global, not a public setter.
  #if defined(PIO_USB_SUPPORTS_INTERVAL_OVERRIDE)
    #ifdef ENABLE_XUSB_RECEIVER_COMPARE
      tusb_interval_override = xusb_compare::intervalMs();
    #else
      tusb_interval_override = 1;
    #endif
  #endif

  usbHostSetupPhase = 3;
  USBHost.configure_pio_usb(kUsbHostRhport, &pio_cfg);
#endif
  usbHostSetupPhase = 4;
  USBHost.begin(kUsbHostRhport);
  usbHostSetupPhase = 5;
  usbHostStarted = true;
  usbHostStartedAtMs = millis();
  usbHostLastAttachKickMs = 0;
  usbHostAttachKickCount = 0;
  usbHostBootChurnRecoveryDone = false;
  usbHostHubRecoveryRequested = false;
  usbHostHubRecoveryPhase = USB_HOST_HUB_RECOVERY_IDLE;
  usbHostHubAutomaticAttemptCount = 0;
  usbHostHubAutomaticNextAttemptMs = 0;
  usbHostHubRecoveryHubAddr = 0;
  usbHostHubRecoveryPort = 0;
  usbHostHubRecoveryLastResult = USB_HOST_HUB_RECOVERY_NONE;
#if defined(USB_HOST_ENUM_WATCHDOG_ENABLED)
  usbHostEnumWatchdog.reset();
#endif
  usbHostSetupPhase = 6;
}

void usb_host_service_task() {
  if (!usbHostStarted) {
    return;
  }
#if defined(ENABLE_XUSB_RECEIVER_COMPARE) && defined(PIO_USB_SUPPORTS_INTERVAL_OVERRIDE)
  tusb_interval_override = xusb_compare::intervalMs();
#endif
  // The Adafruit wrapper defaults to UINT32_MAX here. That is appropriate for
  // a dedicated RTOS task, but this loop also owns auth, recovery deadlines,
  // output reports, and flash-quiesce acknowledgement. Never let an empty
  // TinyUSB event queue block those services indefinitely.
  USBHost.task(0);
#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION) && defined(ENABLE_USB2DB15_HOST_DIAGNOSTICS)
  usb2db15CaptureNativeHostIrq();
#endif
  serviceHubPortRecovery();
#if defined(USB_HOST_ENUM_WATCHDOG_ENABLED)
  serviceEnumerationWatchdog();
#endif
#ifdef ENABLE_USB_AUTH_SIDECAR
  ps_auth_dongle_task();
  xbone_auth_passthrough_task();
#endif
#if defined(ENABLE_USB_XINPUT_HOST) || defined(ENABLE_USB_XINPUT_AUTH_HOST)
  usb_xinput_host_task();
#endif
  serviceStaleRootAttachKick();
  serviceOnboardHubSilenceWatchdog();
  do_send_out_report();
  serviceBootEnumerationChurnRecovery();
#ifdef ENABLE_USB_BT_HCI
  usb_bt_hci_task();
#endif
#ifdef ENABLE_INPUT_USB
  inputusb_scan_mounted_devices();
#endif
  usbHostTaskCount++;
}

void usb_host_service_request_start() {
  usbHostStartRequested = true;
}

bool usb_host_service_force_root_reset() {
  if (!usbHostStarted || !tuh_inited()) {
    return false;
  }
  usbHostRootResetRequested = true;
  return true;
}

bool queueForcedHubPortReset(uint8_t port, bool allowPowerCycle) {
#if defined(ADAPT_HAS_ONBOARD_USB_HUB)
  if (!usbHostStarted || !tuh_inited() || port == 0 || port > 4 ||
      usbHostHubRecoveryPhase != USB_HOST_HUB_RECOVERY_IDLE ||
      __atomic_load_n(&usbHostHubRecoveryRequested, __ATOMIC_ACQUIRE)) {
    return false;
  }
  __atomic_store_n(
      &usbHostHubRecoveryRequestedPort, port, __ATOMIC_RELEASE);
  __atomic_store_n(
      &usbHostHubRecoveryRequestedAutomatic, false, __ATOMIC_RELEASE);
  __atomic_store_n(
      &usbHostHubRecoveryRequestedAllowPowerCycle, allowPowerCycle,
      __ATOMIC_RELEASE);
  __atomic_store_n(&usbHostHubRecoveryRequested, true, __ATOMIC_RELEASE);
  return true;
#else
  (void)port;
  (void)allowPowerCycle;
  return false;
#endif
}

bool usb_host_service_force_hub_port_reset(uint8_t port) {
  return queueForcedHubPortReset(port, true);
}

bool usb_host_service_force_hub_port_bus_reset(uint8_t port) {
  return queueForcedHubPortReset(port, false);
}

bool usb_host_service_hub_recovery_active() {
#if defined(ADAPT_HAS_ONBOARD_USB_HUB)
  return usbHostHubRecoveryPhase != USB_HOST_HUB_RECOVERY_IDLE ||
         __atomic_load_n(&usbHostHubRecoveryRequested, __ATOMIC_ACQUIRE);
#else
  return false;
#endif
}

uint8_t usb_host_service_hub_recovery_port() {
#if defined(ADAPT_HAS_ONBOARD_USB_HUB)
  if (usbHostHubRecoveryPhase != USB_HOST_HUB_RECOVERY_IDLE) {
    return usbHostHubRecoveryPort;
  }
  if (__atomic_load_n(&usbHostHubRecoveryRequested, __ATOMIC_ACQUIRE)) {
    return __atomic_load_n(&usbHostHubRecoveryRequestedPort, __ATOMIC_ACQUIRE);
  }
#endif
  return 0;
}

bool usb_host_service_start_requested() {
  return usbHostStartRequested;
}

void __not_in_flash_func(usb_host_service_core1_task)() {
  // Stay out of PIO-USB/TinyUSB work before LittleFS asks the Arduino
  // runtime to idle core1 for flash erase/program operations. Some USB-host
  // paths mask interrupts long enough to deadlock idleOtherCore() at the
  // first 4096-byte Updater flush. This RAM-resident loop (the helper is
  // always inlined) leaves interrupts enabled so the multicore idle handler
  // can always acknowledge. The PIO-USB SOF timer may run while waiting here;
  // LittleFS's standard idleOtherCore() handler masks it with every actual
  // flash operation. Core 1 stays here until the last holder releases.
  if (usb_host_flash_quiesce::held(&usbHostFlashQuiesceHolders)) {
#if !defined(ADAPT_USB_HOST_NATIVE_RHPORT)
    // Pause PIO-USB root traffic before parking so idleOtherCore() cannot cut
    // a packet in half, and send a USB 2.0 Resume pulse afterward if the pause
    // lasted long enough (>= 2.5 ms) to push the onboard hub or wired device
    // into USB Suspend.
    const bool resumeRoot = usbHostStarted &&
                            pio_usb_root_port[0].initialized &&
                            pio_usb_root_port[0].connected &&
                            !pio_usb_root_port[0].suspended;
    if (resumeRoot) {
      pio_usb_root_port[0].suspended = true;
    }
    const uint32_t parkStartUs = timer_hw->timerawl;
#endif
    usb_host_flash_quiesce::parkWhileHeld(&usbHostFlashQuiesceHolders,
                                          &usbHostFlashQuiesced);
#if !defined(ADAPT_USB_HOST_NATIVE_RHPORT)
    if (resumeRoot) {
      const uint32_t parkedUs = timer_hw->timerawl - parkStartUs;
      if (parkedUs >= 2500u) {
        if (parkedUs < 5000u) {
          busy_wait_us(5000u - parkedUs);
        }
        pio_usb_host_port_resume(0);
      } else {
        pio_usb_root_port[0].suspended = false;
      }
    }
#endif
    return;
  }

  usbHostCore1LoopCount++;
#if defined(ENABLE_USB2DB15_DUAL_ROLE_BENCH)
  extern bool usb2db15BootAllowsHost();
  // Keep the flash-quiesce handshake above live, but never let core 1 start
  // the native HCD over the maintenance DCD selected on core 0 at boot.
  if (!usb2db15BootAllowsHost()) return;
#endif
#if defined(ADAPT_USB_HOST_NATIVE_RHPORT)
  // Start the native HCD only after the board qualifies the port for hosting.
  if (!nativeUsbHostRoleReady()) {
    stopNativeUsbHostForRoleChange();
    return;
  }
#endif
  if (usbHostStartRequested && !usbHostStarted) {
    usb_host_service_setup();
  }

  if (usbHostStarted) {
    if (usbHostRootResetRequested) {
      usbHostRootResetRequested = false;
      issueRootReconnectKick(
          true,
          usb_host_hub_power_control::shouldHardwareResetHub(
              true, false, usbHostAttachKickCount));
    }
    usb_host_service_task();
  }
}

bool usb_host_service_ready() {
  return usbHostStarted;
}

uint32_t usb_host_service_core1_loop_count() {
  return usbHostCore1LoopCount;
}

// Holds nest: each successful call needs one release. A timeout drops only
// this caller's hold.
bool usb_host_service_quiesce_for_flash(uint32_t timeout_ms) {
  return usb_host_flash_quiesce::quiesce(
      &usbHostFlashQuiesceHolders, &usbHostFlashQuiesced, timeout_ms,
      []() { return static_cast<uint32_t>(millis()); },
      []() { tight_loop_contents(); });
}

void usb_host_service_release_flash_quiesce() {
  usb_host_flash_quiesce::release(&usbHostFlashQuiesceHolders);
}

bool usb_host_service_flash_quiesced() {
  return __atomic_load_n(&usbHostFlashQuiesced, __ATOMIC_ACQUIRE);
}

UsbHostServiceStatus usb_host_service_status() {
#if defined(ADAPT_USB_HOST_NATIVE_RHPORT)
  uint16_t addr1Vid = 0;
  uint16_t addr1Pid = 0;
  tusb_desc_device_t addr1Desc = {};
  const bool addr1VidPidValid = tuh_vid_pid_get(1, &addr1Vid, &addr1Pid);
  const bool addr1DescValid = tuh_descriptor_get_device_local(1, &addr1Desc);
  UsbHostServiceStatus status = {};
  status.available = true;
  status.started = usbHostStarted;
  status.start_requested = usbHostStartRequested;
  status.tuh_inited = tuh_inited();
  status.tuh_mounted_addr1 = tuh_mounted(1);
  status.tuh_ready_addr1 = tuh_ready(1);
  status.addr1_vid_pid_valid = addr1VidPidValid;
  status.addr1_vid = addr1Vid;
  status.addr1_pid = addr1Pid;
  status.addr1_desc_valid = addr1DescValid;
  status.addr1_class = addr1Desc.bDeviceClass;
  status.addr1_subclass = addr1Desc.bDeviceSubClass;
  status.addr1_protocol = addr1Desc.bDeviceProtocol;
  status.addr1_ep0_size = addr1Desc.bMaxPacketSize0;
  status.addr1_config_count = addr1Desc.bNumConfigurations;
  status.addr1_manufacturer_index = addr1Desc.iManufacturer;
  status.addr1_product_index = addr1Desc.iProduct;
  status.addr1_serial_index = addr1Desc.iSerialNumber;
  status.addr1_bcd_usb = addr1Desc.bcdUSB;
  status.addr1_bcd_device = addr1Desc.bcdDevice;
  status.hid_total_count = tuh_hid_itf_get_total_count();
  status.hid_addr1_count = tuh_hid_itf_get_count(1);
  status.rhport = kUsbHostRhport;
  status.dp_pin = 0xFF;
  status.dm_pin = 0xFF;
  status.root_connected = tuh_mounted(1);
  status.root_device_present = addr1DescValid;
  status.root_device_connected = tuh_mounted(1);
  status.root_device_enumerated = tuh_ready(1);
  status.root_device_address = addr1DescValid ? 1 : 0;
  status.root_device_vid = addr1Vid;
  status.root_device_pid = addr1Pid;
  status.attach_kick_count = usbHostAttachKickCount;
  status.attach_kick_age_ms = usbHostLastAttachKickMs
      ? static_cast<uint32_t>(millis() - usbHostLastAttachKickMs)
      : 0;
  status.task_count = usbHostTaskCount;
  status.core1_loop_count = usbHostCore1LoopCount;
  status.setup_count = usbHostSetupCount;
  status.setup_phase = usbHostSetupPhase;
  return status;
#else
  root_port_t* root = &pio_usb_root_port[0];
  usb_device_t* rootDevice = root->root_device;
  const uint8_t dmPin = usbHostDmPin();
  uint16_t addr1Vid = 0;
  uint16_t addr1Pid = 0;
  tusb_desc_device_t addr1Desc = {};
  const bool addr1VidPidValid = tuh_vid_pid_get(1, &addr1Vid, &addr1Pid);
  const bool addr1DescValid = tuh_descriptor_get_device_local(1, &addr1Desc);
  return {
    true,
    usbHostStarted,
    usbHostStartRequested,
    tuh_inited(),
    tuh_mounted(1),
    tuh_ready(1),
    addr1VidPidValid,
    addr1Vid,
    addr1Pid,
    addr1DescValid,
    addr1Desc.bDeviceClass,
    addr1Desc.bDeviceSubClass,
    addr1Desc.bDeviceProtocol,
    addr1Desc.bMaxPacketSize0,
    addr1Desc.bNumConfigurations,
    addr1Desc.iManufacturer,
    addr1Desc.iProduct,
    addr1Desc.iSerialNumber,
    addr1Desc.bcdUSB,
    addr1Desc.bcdDevice,
    tuh_hid_itf_get_total_count(),
    tuh_hid_itf_get_count(1),
    kUsbHostRhport,
    PIN_USB_HOST_DP,
    dmPin,
    static_cast<uint8_t>(kUsbHostPinout),
    readUsbHostPinLevel(PIN_USB_HOST_DP),
    readUsbHostPinLevel(dmPin),
    physicalUsbHostPinLevel(PIN_USB_HOST_DP),
    physicalUsbHostPinLevel(dmPin),
    usbHostPioLineState(),
    root->initialized,
    root->connected,
    root->suspended,
    root->is_fullspeed,
    static_cast<uint8_t>(root->event),
    root->ints,
    root->ep_complete,
    root->ep_error,
    root->ep_stalled,
    root->failed_count,
    rootDevice != nullptr,
    rootDevice ? rootDevice->connected : false,
    rootDevice ? rootDevice->enumerated : false,
    rootDevice ? rootDevice->is_fullspeed : false,
    rootDevice ? static_cast<uint8_t>(rootDevice->event) : static_cast<uint8_t>(0),
    rootDevice ? static_cast<uint8_t>(rootDevice->address) : static_cast<uint8_t>(0),
    rootDevice ? static_cast<uint16_t>(rootDevice->vid) : static_cast<uint16_t>(0),
    rootDevice ? static_cast<uint16_t>(rootDevice->pid) : static_cast<uint16_t>(0),
    usbHostAttachKickCount,
    usbHostLastAttachKickMs ? static_cast<uint32_t>(millis() - usbHostLastAttachKickMs) : 0,
    usbHostTaskCount,
    usbHostCore1LoopCount,
    usbHostSetupCount,
    usbHostSetupPhase,
    kUsbHostPioTx,
    kUsbHostSmTx,
    kUsbHostDmaTx,
    kUsbHostPioRx,
    kUsbHostSmRx,
    kUsbHostSmEop,
  };
#endif
}

UsbHostHubPortRecoveryStatus usb_host_hub_port_recovery_status() {
  UsbHostHubPortRecoveryStatus status = {};
#if defined(ADAPT_HAS_ONBOARD_USB_HUB)
  status.supported = true;
#endif
  status.requested =
      __atomic_load_n(&usbHostHubRecoveryRequested, __ATOMIC_ACQUIRE) ||
      usbHostHubRecoveryPhase != USB_HOST_HUB_RECOVERY_IDLE;
  status.automatic = usbHostHubRecoveryAutomatic;
  status.port_connected = usbHostHubPortConnected;
  status.phase = usbHostHubRecoveryPhase;
  status.last_result = usbHostHubRecoveryLastResult;
  status.hub_addr = usbHostHubRecoveryHubAddr;
  status.port = usbHostHubRecoveryPort;
  status.automatic_attempts = usbHostHubAutomaticAttemptCount;
  status.request_count = usbHostHubRecoveryRequestCount;
  status.success_count = usbHostHubRecoverySuccessCount;
  status.failure_count = usbHostHubRecoveryFailureCount;
  status.port_status_bits = __atomic_load_n(
      &usbHostHubPortStatusBits, __ATOMIC_ACQUIRE);
  status.port_change_bits = __atomic_load_n(
      &usbHostHubPortChangeBits, __ATOMIC_ACQUIRE);
  status.last_request_age_ms = usbHostHubRecoveryLastRequestMs
      ? static_cast<uint32_t>(millis() - usbHostHubRecoveryLastRequestMs)
      : 0;
  return status;
}

#ifdef ENABLE_XUSB_RECEIVER_COMPARE
void usb_host_service_x360_command(const char* argument, Print& out) {
  static const char* const names[] = {"POLL", "LINUX", "SHIELD"};
  if (*argument && !serialTextEqualsExact(argument, "STATUS")) {
    if (serialTextEqualsExact(argument, "PRESENT ON")) {
      xusb_compare::setMountOnPresence(true);
    } else if (serialTextEqualsExact(argument, "PRESENT OFF")) {
      xusb_compare::setMountOnPresence(false);
    } else if (serialTextEqualsExact(argument, "INTERVAL 1")) {
      xusb_compare::setIntervalMs(1);
    } else if (serialTextEqualsExact(argument, "INTERVAL 2")) {
      xusb_compare::setIntervalMs(2);
    } else if (serialTextEqualsExact(argument, "INTERVAL 4")) {
      xusb_compare::setIntervalMs(4);
    } else if (serialTextEqualsExact(argument, "INTERVAL 8")) {
      xusb_compare::setIntervalMs(8);
    } else {
      uint8_t index = 0;
      while (index <= xusb_compare::Shield && !serialTextEqualsExact(argument, names[index])) ++index;
      if (index > xusb_compare::Shield) {
        out.println(F("ERR:X360_MODE"));
        return;
      }
      xusb_compare::select(static_cast<xusb_compare::Mode>(index));
    }
  }
  out.print(F("X360MODE "));
  out.println(names[xusb_compare::mode()]);
  char cfg[48];
  snprintf(cfg, sizeof(cfg), "X360CFG PRESENT=%u INTERVAL=%u",
      xusb_compare::mountOnPresence() ? 1u : 0u,
      (unsigned)xusb_compare::intervalMs());
  out.println(cfg);
  for (uint8_t addr = 1; addr <= CFG_TUH_DEVICE_MAX; ++addr) {
    for (uint8_t i = 0; i < CFG_TUH_REFLEX_XINPUT; ++i) {
      xusb_compare::Sample s;
      if (!xusb_compare::channel(addr, i).read(s) || !s.ep_in) continue;
      char row[224];
      snprintf(row, sizeof(row),
          "X360CHAN DEV=%u/%u EP=%02X LIVE=%u PRESENT=%lu ABSENT=%lu INPUT=%lu "
          "NOTICE=%02X/%lu OUT=%lu/%lu/%lu/%lu FAIL=%lu CMD=%08lX/%lu",
          addr, i, s.ep_in, s.connected, (unsigned long)s.present, (unsigned long)s.absent,
          (unsigned long)s.inputs, s.notice, (unsigned long)s.notice_ms,
          (unsigned long)s.inquiries, (unsigned long)s.batteries, (unsigned long)s.leds,
          (unsigned long)s.rumble, (unsigned long)s.errors,
          (unsigned long)s.command, (unsigned long)s.command_ms);
      out.println(row);
    }
  }
}
#endif

void usb_host_service_write_compact_status(Print& out) {
  const UsbHostServiceStatus host = usb_host_service_status();
  out.print(F("USBHOST START="));
  out.print(host.started ? 1 : 0);
  out.print(F(" REQ="));
  out.print(host.start_requested ? 1 : 0);
  out.print(F(" TUH="));
  out.print(host.tuh_inited ? 1 : 0);
  out.print(F(" MOUNT="));
  out.print(host.tuh_mounted_addr1 ? 1 : 0);
  out.print(F(" READY="));
  out.print(host.tuh_ready_addr1 ? 1 : 0);
  out.print(F(" VIDPID="));
  out.print(host.addr1_vid, HEX);
  out.print(':');
  out.print(host.addr1_pid, HEX);
  out.print(F(" HID="));
  out.print((int)host.hid_addr1_count);
  out.print(F(" LINE="));
  out.print((int)host.pio_line_state);
  out.print(F(" ROOT="));
  out.print(host.root_initialized ? 1 : 0);
  out.print('/');
  out.print(host.root_connected ? 1 : 0);
  out.print('/');
  out.print(host.root_device_enumerated ? 1 : 0);
  out.print(F(" FAIL="));
  out.print((int)host.root_failed_count);
  out.print(F(" KICK="));
  out.print((int)host.attach_kick_count);
  out.print(F(" TASKS="));
  out.print(host.task_count);
  out.print(F(" FLASHQ="));
  out.print(__atomic_load_n(
      &usbHostFlashQuiesceHolders, __ATOMIC_ACQUIRE) != 0 ? 1 : 0);
  out.print('/');
  out.println(usb_host_service_flash_quiesced() ? 1 : 0);
  out.print(F("USBHOST CFG HUB="));
  out.print((int)CFG_TUH_HUB);
  out.print(F(" DEV="));
  out.print((int)CFG_TUH_DEVICE_MAX);
  out.print(F(" HID="));
  out.print((int)CFG_TUH_HID);
  out.print(F(" PIODEV="));
  out.print((int)PIO_USB_DEVICE_CNT);
  out.print(F(" PIOEP="));
  out.println((int)PIO_USB_EP_POOL_CNT);

  const UsbHostHubPortRecoveryStatus hubRecovery =
      usb_host_hub_port_recovery_status();
  out.print(F("USBHOST PORT SUP="));
  out.print(hubRecovery.supported ? 1 : 0);
  out.print(F(" REQ="));
  out.print(hubRecovery.requested ? 1 : 0);
  out.print(F(" AUTO="));
  out.print(hubRecovery.automatic ? 1 : 0);
  out.print(F(" PHASE="));
  out.print((int)hubRecovery.phase);
  out.print(F(" RESULT="));
  out.print((int)hubRecovery.last_result);
  out.print(F(" HUB="));
  out.print((int)hubRecovery.hub_addr);
  out.print(F(" PORT="));
  out.print((int)hubRecovery.port);
  out.print(F(" CONN="));
  out.print(hubRecovery.port_connected ? 1 : 0);
  out.print(F(" TRY="));
  out.print((int)hubRecovery.automatic_attempts);
  out.print(F(" COUNT="));
  out.print(hubRecovery.request_count);
  out.print('/');
  out.print(hubRecovery.success_count);
  out.print('/');
  out.print(hubRecovery.failure_count);
  out.print(F(" STAT=0x"));
  out.print(hubRecovery.port_status_bits, HEX);
  out.print(F(" CHG=0x"));
  out.print(hubRecovery.port_change_bits, HEX);
#if defined(ENABLE_TINYUSB_HOST_ENUM_DIAGNOSTICS)
  out.print(F(" ENUM="));
  out.print((int)reflex_tinyusb_host_enumerating_daddr());
  out.print(F(" CTRL="));
  out.print((int)reflex_tinyusb_host_control_stage());
  out.print('/');
  out.print((int)reflex_tinyusb_host_control_daddr());
  out.print(F(" DEV0="));
  out.print((int)reflex_tinyusb_host_dev0_hub_addr());
  out.print('/');
  out.print((int)reflex_tinyusb_host_dev0_hub_port());
  out.print(F(" ESTATE="));
  out.print((int)reflex_tinyusb_host_last_enum_state());
  out.print('/');
  out.print((int)reflex_tinyusb_host_last_enum_result());
  out.print('/');
  out.print(reflex_tinyusb_host_enum_callback_count());
  out.print('/');
  out.print(reflex_tinyusb_host_enum_failure_count());
#if defined(USB_HOST_ENUM_WATCHDOG_ENABLED)
  // Enumeration watchdog: aborted / stalls released / port retries.
  out.print(F(" EWD="));
  out.print(reflex_tinyusb_host_enum_abort_count());
  out.print('/');
  out.print(usbHostEnumStallReleaseCount);
  out.print('/');
  out.print(usbHostEnumRetryCount);
#endif
#endif
#if defined(ADAPT_HAS_ONBOARD_USB_HUB_RESET) || \
    defined(ADAPT_HAS_USB_HOST_PORT_POWER_SWITCHES)
  out.print(F(" HW="));
  out.print(usbHostHubHardwareResetCount);
  out.print('/');
  out.print(usbHostPortPowerCycleCount);
  out.print('/');
  out.print(__atomic_load_n(&usbHostLeftPortPowerEnabled, __ATOMIC_ACQUIRE) ? 1 : 0);
  out.print(__atomic_load_n(&usbHostRightPortPowerEnabled, __ATOMIC_ACQUIRE) ? 1 : 0);
#endif
  out.print(F(" AGE="));
  out.println(hubRecovery.last_request_age_ms);

  const UsbHostCallbackStatus callbacks = usb_host_callback_status();
  out.print(F("USBHOST CB DEV="));
  out.print(callbacks.device_mount_count);
  out.print('/');
  out.print(callbacks.device_umount_count);
  out.print(F(" HID="));
  out.print(callbacks.hid_mount_count);
  out.print('/');
  out.print(callbacks.hid_report_count);
  out.print(F(" XINPUT="));
  out.print(callbacks.xinput_mount_count);
  out.print('/');
  out.print(callbacks.xinput_report_count);
  out.print(F(" LAST="));
  out.print(callbacks.last_vid, HEX);
  out.print(':');
  out.print(callbacks.last_pid, HEX);
  out.print(F(" LEN="));
  out.println((int)callbacks.last_report_len);

#ifdef ENABLE_INPUT_USB
  const usb_input_debug_status_t input = inputusb_debug_status();
  out.print(F("USBINPUT DEV="));
  out.print((int)get_usb_device_count());
  out.print(F(" HID="));
  out.print(input.hid_mount_count);
  out.print('/');
  out.print(input.report_count);
  out.print(F(" REQ="));
  out.print(input.report_request_success_count);
  out.print('/');
  out.print(input.report_request_fail_count);
  out.print(F(" REAP="));
  out.print(input.stale_reap_count);
  out.print(F(" REUSE="));
  out.print(input.mount_replace_count);
  out.print(F(" LAST="));
  out.print(input.last_vid, HEX);
  out.print(':');
  out.print(input.last_pid, HEX);
  out.print(F(" LEN="));
  out.print((int)input.last_report_len);
  out.print(F(" DATA="));
  const uint8_t inputRawLength =
      min(input.last_report_len,
          static_cast<uint8_t>(sizeof(input.last_report_head)));
  for (uint8_t index = 0; index < inputRawLength; ++index) {
    if (input.last_report_head[index] < 0x10) out.print('0');
    out.print(input.last_report_head[index], HEX);
  }
  out.println();
  out.print(F("USBINPUT XUSB="));
  out.print(input.xusb_mount_count);
  out.print('/');
  out.print(input.xusb_report_count);
  out.print('/');
  out.println(input.xusb_umount_count);
  out.print(F("USBINPUT XGIP="));
  out.print(input.xgip_mount_count);
  out.print('/');
  out.print(input.xgip_report_count);
  out.print('/');
  out.println(input.xgip_umount_count);
  out.print(F("USBINPUT DESC PROTO="));
  out.print((int)input.last_hid_protocol);
  out.print(F(" LEN="));
  out.print(input.last_hid_desc_len);
  out.print(F(" DATA="));
  for (uint8_t index = 0; index < sizeof(input.last_hid_desc_head); ++index) {
    if (input.last_hid_desc_head[index] < 0x10) out.print('0');
    out.print(input.last_hid_desc_head[index], HEX);
  }
  out.println();
  out.print(F("USBINPUT PS4RUMBLE="));
  out.print(input.ps4_rumble_submit_count);
  out.print('/');
  out.print(input.ps4_rumble_success_count);
  out.print('/');
  out.print(input.ps4_rumble_fail_count);
  out.print(F(" LAST="));
  out.print((int)input.last_ps4_rumble_left);
  out.print('/');
  out.println((int)input.last_ps4_rumble_right);
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    const usb_input_device_t* device = get_usb_device(slot);
    out.print(F("USBINPUT SLOT="));
    out.print((int)(slot + 1));
    out.print(F(" CONN="));
    out.print(device->connected ? 1 : 0);
    out.print(F(" DEV="));
    out.print((int)device->dev_addr);
    out.print('/');
    out.print((int)device->instance);
    out.print(F(" VIDPID="));
    out.print(device->vid, HEX);
    out.print(':');
    out.print(device->pid, HEX);
    out.print(F(" BCD="));
    out.print(device->bcd_device, HEX);
    out.print(F(" ROOT="));
    out.print((int)device->topology_root_port);
    out.print(F(" DEPTH="));
    out.print((int)device->topology_depth);
    out.print(F(" KEY="));
    out.print(device->topology_key, HEX);
    out.print(F(" ORDER="));
    out.print(device->connection_order);
    out.print(F(" TYPE="));
    out.print((int)device->report.CONFIG.DEVICE_TYPE);
    out.print(F(" RPT="));
    out.print(device->input_report_count);
    out.print(F(" SWI="));
    out.print((int)device->switch_init_state);
    out.print('/');
    out.print((int)device->switch_init_pending);
    out.print('/');
    out.print(device->switch_init_attempt_count);
    out.print('/');
    out.print(device->switch_init_fail_count);
    out.print(F(" SWR="));
    out.print((int)device->switch_rumble_enabled);
    out.print('/');
    out.print((int)device->switch_rumble_enable_pending);
    out.print('/');
    out.print(device->switch_rumble_enable_attempt_count);
    out.print('/');
    out.print(device->switch_rumble_enable_ack_count);
    out.print('/');
    out.print(device->switch_rumble_enable_fail_count);
    out.print('/');
    out.print(device->switch_rumble_submit_count);
    out.print('/');
    out.print(device->switch_rumble_success_count);
    out.print('/');
    out.print(device->switch_rumble_fail_count);
    out.print(F(" RAW="));
    for (uint8_t index = 0; index < device->last_input_report_len; ++index) {
      if (device->last_input_report[index] < 0x10) out.print('0');
      out.print(device->last_input_report[index], HEX);
    }
    out.println();
  }
#endif
#if defined(ENABLE_USB_XINPUT_HOST) || defined(ENABLE_USB_XINPUT_AUTH_HOST)
  const UsbXInputHostStatus xinputHost = usb_xinput_host_status();
  out.print(F("XINPUTHOST MNT="));
  out.print(xinputHost.mounted ? 1 : 0);
  out.print(F(" TYPE="));
  out.print((int)xinputHost.type);
  out.print('/');
  out.print((int)xinputHost.subtype);
  out.print(F(" EP="));
  out.print(xinputHost.ep_in, HEX);
  out.print('/');
  out.print(xinputHost.ep_out, HEX);
  out.print(F(" IO="));
  out.print(xinputHost.input_count);
  out.print('/');
  out.print(xinputHost.output_count);
  out.print(F(" FAIL="));
  out.print(xinputHost.receive_requeue_fail_count);
  out.print(F(" MAGIC="));
  out.print(xinputHost.magic_submit_count);
  out.print('/');
  out.print(xinputHost.magic_success_count);
  out.print('/');
  out.print(xinputHost.magic_fail_count);
  out.print(F(" XGIP="));
  out.print(xinputHost.xgip_init_queue_count);
  out.print('/');
  out.print(xinputHost.xgip_init_queue_drop_count);
  out.print('/');
  out.println(xinputHost.xgip_ack_count);
  out.print(F("XINPUTHOST SW2="));
  out.print(xinputHost.switch2_wake_submit_count);
  out.print('/');
  out.print(xinputHost.switch2_wake_success_count);
  out.print('/');
  out.print(xinputHost.switch2_wake_fail_count);
  out.print(F(" CMD="));
  out.print((int)xinputHost.switch2_wake_command);
  out.print(F(" READY="));
  out.print(xinputHost.switch2_wake_ready ? 1 : 0);
  out.print(F(" FB="));
  out.print((int)xinputHost.switch2_feedback_init_step);
  out.print('/');
  out.print(xinputHost.switch2_feedback_init_success_count);
  out.print('/');
  out.print(xinputHost.switch2_feedback_init_fail_count);
  out.print(F(" RUM="));
  out.print(xinputHost.switch2_rumble_success_count);
  out.print('/');
  out.println(xinputHost.switch2_rumble_fail_count);
#ifdef ENABLE_XUSB_DISCONNECT_TRACE
  // Trade the Xbox One radio diagnostic text for the 360 trace to keep
  // the normal rollback layout and updater on the bench image.
#ifdef ENABLE_XUSB_PERIODIC_PRESENCE
  out.print(F("X360POLL SUBMIT="));
  out.print(xinputHost.wireless_presence_submit_count);
  out.print(F(" FAIL="));
  out.print(xinputHost.wireless_presence_fail_count);
  out.print(F(" INPUT="));
  out.print(xinputHost.wireless_input_count);
  out.print(F(" ABSENT="));
  out.println(xinputHost.wireless_disconnect_count);
#endif
  xusb_disconnect_trace::Packet drop;
  if (xusb_disconnect_trace::read(drop)) {
    out.print(F("X360DROP COUNT="));
    out.print(drop.count);
    out.print(F(" MS="));
    out.print(drop.time_ms);
    out.print(F(" VIDPID="));
    out.print(drop.vid, HEX);
    out.print(':');
    out.print(drop.pid, HEX);
    out.print(F(" DEV="));
    out.print(drop.address);
    out.print('/');
    out.print(drop.instance);
    out.print(F(" SLOT="));
    out.print(drop.count ? drop.slot + 1 : 0);
    out.print(F(" LEN="));
    out.print(drop.length);
    out.print(F(" DATA="));
    for (size_t i = 0; i < drop.length && i < sizeof(drop.bytes); ++i) {
      if (drop.bytes[i] < 16) out.print('0');
      out.print(drop.bytes[i], HEX);
    }
    out.println();
  }
#else
  out.print(F("XINPUTHOST WIRELESS="));
  out.print(xinputHost.xbox_wireless_adapter_seen ? 1 : 0);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_vid, HEX);
  out.print(':');
  out.print(xinputHost.xbox_wireless_adapter_pid, HEX);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_probe_count);
  out.print(F(" EP="));
  out.print((int)xinputHost.xbox_wireless_adapter_endpoint_count);
  for (uint8_t ordinal = 0;
       ordinal < xinputHost.xbox_wireless_adapter_endpoint_count;
       ++ordinal) {
    out.print(F(" ["));
    out.print(xinputHost.xbox_wireless_adapter_endpoint_addr[ordinal], HEX);
    out.print('/');
    out.print(xinputHost.xbox_wireless_adapter_endpoint_attr[ordinal], HEX);
    out.print('/');
    out.print(xinputHost.xbox_wireless_adapter_endpoint_size[ordinal]);
    out.print('/');
    out.print(
        (int)xinputHost.xbox_wireless_adapter_endpoint_interval[ordinal]);
    out.print(']');
  }
  out.print(F(" FW="));
  out.print(xinputHost.xbox_wireless_adapter_loader_enabled ? 1 : 0);
  out.print('/');
  out.print((int)xinputHost.xbox_wireless_adapter_firmware_phase);
  out.print('/');
  out.print((int)xinputHost.xbox_wireless_adapter_firmware_error);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_firmware_present ? 1 : 0);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_firmware_ready ? 1 : 0);
  out.print(F(" BYTES="));
  out.print(xinputHost.xbox_wireless_adapter_firmware_bytes);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_firmware_total);
  out.print(F(" CTRL="));
  out.print(xinputHost.xbox_wireless_adapter_control_submit_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_control_success_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_control_fail_count);
  out.print(F(" BULK="));
  out.print(xinputHost.xbox_wireless_adapter_bulk_submit_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_bulk_success_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_bulk_fail_count);
  out.print(F(" LAST="));
  out.print((int)xinputHost.xbox_wireless_adapter_last_bulk_result);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_last_bulk_actual);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_last_bulk_expected);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_last_bulk_payload);
  out.print(F(" RX="));
  out.print(xinputHost.xbox_wireless_adapter_radio_read_submit_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_radio_read_success_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_radio_read_fail_count);
  out.print(F(" RLAST="));
  out.print((int)xinputHost.xbox_wireless_adapter_last_radio_result);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_last_radio_ep, HEX);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_last_radio_len);
  out.print('/');
  const uint16_t radioHeadLength =
      xinputHost.xbox_wireless_adapter_last_radio_len < 64
          ? xinputHost.xbox_wireless_adapter_last_radio_len : 64;
  for (uint16_t index = 0; index < radioHeadLength; ++index) {
    if (xinputHost.xbox_wireless_adapter_last_radio_head[index] < 0x10) out.print('0');
    out.print(xinputHost.xbox_wireless_adapter_last_radio_head[index], HEX);
  }
  out.print(F(" CMDIN="));
  out.print(xinputHost.xbox_wireless_adapter_radio_command_success_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_last_command_len);
  out.print('/');
  const uint16_t commandHeadLength =
      xinputHost.xbox_wireless_adapter_last_command_len < 32
          ? xinputHost.xbox_wireless_adapter_last_command_len : 32;
  for (uint16_t index = 0; index < commandHeadLength; ++index) {
    if (xinputHost.xbox_wireless_adapter_last_command_head[index] < 0x10) {
      out.print('0');
    }
    out.print(xinputHost.xbox_wireless_adapter_last_command_head[index], HEX);
  }
  out.print(F(" WLANIN="));
  out.print(xinputHost.xbox_wireless_adapter_radio_wlan_success_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_last_wlan_len);
  out.print('/');
  const uint16_t wlanHeadLength =
      xinputHost.xbox_wireless_adapter_last_wlan_len < 64
          ? xinputHost.xbox_wireless_adapter_last_wlan_len : 64;
  for (uint16_t index = 0; index < wlanHeadLength; ++index) {
    if (xinputHost.xbox_wireless_adapter_last_wlan_head[index] < 0x10) out.print('0');
    out.print(xinputHost.xbox_wireless_adapter_last_wlan_head[index], HEX);
  }
  out.print(F(" EVT="));
  out.print(xinputHost.xbox_wireless_adapter_radio_event_done_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_radio_event_packet_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_radio_event_button_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_radio_event_lost_count);
  out.print('/');
  out.print((int)xinputHost.xbox_wireless_adapter_radio_last_event_type);
  out.print(F(" FRAME="));
  out.print(xinputHost.xbox_wireless_adapter_radio_association_request_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_radio_data_packet_count);
  out.print('/');
  out.print((int)xinputHost.xbox_wireless_adapter_radio_last_wcid);
  out.print('/');
  out.print((int)xinputHost.xbox_wireless_adapter_radio_last_frame_type);
  out.print('/');
  out.print((int)xinputHost.xbox_wireless_adapter_radio_last_frame_subtype);
  out.print('/');
  for (uint8_t index = 0; index < 6; ++index) {
    if (xinputHost.xbox_wireless_adapter_radio_last_source[index] < 0x10) out.print('0');
    out.print(xinputHost.xbox_wireless_adapter_radio_last_source[index], HEX);
  }
  out.print('>');
  for (uint8_t index = 0; index < 6; ++index) {
    if (xinputHost.xbox_wireless_adapter_radio_last_destination[index] < 0x10) out.print('0');
    out.print(xinputHost.xbox_wireless_adapter_radio_last_destination[index], HEX);
  }
  out.print(F(" RADIO="));
  out.print((int)xinputHost.xbox_wireless_adapter_radio_init_phase);
  out.print('/');
  out.print((int)xinputHost.xbox_wireless_adapter_radio_init_error);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_radio_write_submit_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_radio_write_success_count);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_radio_write_fail_count);
  out.print(F(" EFUSE="));
  out.print(xinputHost.xbox_wireless_adapter_radio_efuse_poll_count);
  out.print('/');
  out.print((int)xinputHost.xbox_wireless_adapter_radio_init_context);
  out.print(F(" CH="));
  out.print((int)xinputHost.xbox_wireless_adapter_radio_channel_index);
  out.print('/');
  out.print((int)xinputHost.xbox_wireless_adapter_radio_channel_power);
  out.print(F(" MAC="));
  for (uint8_t index = 0; index < 6; ++index) {
    if (index != 0) out.print(':');
    if (xinputHost.xbox_wireless_adapter_radio_mac[index] < 0x10) {
      out.print('0');
    }
    out.print(xinputHost.xbox_wireless_adapter_radio_mac[index], HEX);
  }
  out.print('/');
  out.print(
      xinputHost.xbox_wireless_adapter_radio_mac_corrected ? 1 : 0);
#ifdef ENABLE_XBOX_WIRELESS_ADAPTER_FIRMWARE_LAB
  const XboxWirelessAdapterStatus wireless =
      usb_xbox_wireless_adapter_status();
  out.print(F(" PAIR="));
  out.print(wireless.pairing_active ? 1 : 0);
  out.print('/');
  out.print(wireless.pairing_requested ? 1 : 0);
  out.print('/');
  out.print((int)wireless.pairing_update_phase);
  out.print('/');
  out.print(usb_xbox_wireless_adapter_pairing_remaining_ms());
  out.print(F(" PCNT="));
  out.print(wireless.pairing_request_count);
  out.print('/');
  out.print(wireless.pairing_cancel_count);
  out.print('/');
  out.print(wireless.pairing_timeout_count);
  out.print('/');
  out.print(wireless.pairing_beacon_update_count);
  out.print('/');
  out.print(wireless.pairing_error_count);
  out.print(F(" CLIENT="));
  out.print((int)wireless.radio_client_phase);
  out.print('/');
  out.print((int)wireless.radio_client_wcid);
  out.print('/');
  out.print(wireless.radio_association_response_count);
  out.print('/');
  out.print(wireless.radio_pair_request_count);
  out.print('/');
  out.print(wireless.radio_pair_response_count);
  out.print('/');
  out.print(wireless.radio_client_error_count);
  out.print('/');
  for (uint8_t index = 0; index < 6; ++index) {
    if (wireless.radio_client_address[index] < 0x10) out.print('0');
    out.print(wireless.radio_client_address[index], HEX);
  }
#endif
  out.print(F(" POLL="));
  out.print(xinputHost.xbox_wireless_adapter_poll_count);
  out.print('/');
  out.print((int)xinputHost.xbox_wireless_adapter_poll_attempt);
  out.print('/');
  out.print(xinputHost.xbox_wireless_adapter_last_register, HEX);
  out.print(F(" PH="));
  out.print((int)xinputHost.probe_history_count);
  for (uint8_t ordinal = 0; ordinal < xinputHost.probe_history_count;
       ++ordinal) {
    const uint8_t index = xinputHost.probe_history_count <
                                  USB_XINPUT_HOST_PROBE_HISTORY
        ? ordinal
        : static_cast<uint8_t>(
              (xinputHost.probe_history_next + ordinal) %
              USB_XINPUT_HOST_PROBE_HISTORY);
    const UsbXInputHostProbe& probe = xinputHost.probe_history[index];
    out.print(F(" ["));
    out.print((int)probe.dev_addr);
    out.print('/');
    out.print((int)probe.itf_num);
    out.print(' ');
    out.print(probe.vid, HEX);
    out.print(':');
    out.print(probe.pid, HEX);
    out.print(' ');
    out.print(probe.cls, HEX);
    out.print('/');
    out.print(probe.subclass, HEX);
    out.print('/');
    out.print(probe.protocol, HEX);
    out.print('/');
    out.print((int)probe.endpoints);
    out.print(F(" M"));
    out.print((int)probe.match_type);
    out.print(F(" R"));
    out.print((int)probe.result);
    out.print(']');
  }
  out.println();
#endif
#endif
}


void usb_host_service_reset_report_rate() {
#ifdef ENABLE_INPUT_USB
  inputusb_report_rate_reset();
#endif
#if defined(PIO_USB_SUPPORTS_HOST_POLL_DIAGNOSTICS) && \
    !defined(ADAPT_USB_HOST_NATIVE_RHPORT)
  pio_usb_host_poll_diag_reset();
#endif
}

void usb_host_service_write_report_rate(Print& out,
                                        bool stop_measurement) {
#ifdef ENABLE_INPUT_USB
  if (stop_measurement) inputusb_report_rate_stop();
  out.println(F("USBHOST RATE MEASURE=DELIVERED_REPORT_HZ HOST_POLL_MEASURE=PIO_INTERRUPT_IN_TOKEN_ATTEMPT_HZ"));
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    usb_input_report_rate_t rate = {};
    const bool snapshot_ok = inputusb_report_rate_snapshot(slot, &rate);
    const usb_input_device_t* device = get_usb_device(slot);
    const uint64_t rate_millihz = snapshot_ok && rate.window_us != 0
        ? (static_cast<uint64_t>(rate.report_count) * 1000000000ULL) /
              rate.window_us
        : 0;
    const uint32_t whole_hz =
        static_cast<uint32_t>(rate_millihz / 1000ULL);
    const uint16_t fractional_hz =
        static_cast<uint16_t>(rate_millihz % 1000ULL);

    out.print(F("USBHOST RATE SLOT="));
    out.print(static_cast<int>(slot + 1));
    out.print(F(" SNAP="));
    out.print(snapshot_ok && rate.valid ? 1 : 0);
    out.print(F(" CONN="));
    out.print(device->connected ? 1 : 0);
    out.print(F(" VIDPID="));
    out.print(device->vid, HEX);
    out.print(':');
    out.print(device->pid, HEX);
    out.print(F(" TYPE="));
    out.print(static_cast<int>(device->report.CONFIG.DEVICE_TYPE));
    out.print(F(" REPORTS="));
    out.print(rate.report_count);
    out.print(F(" WINDOW_US="));
    out.print(rate.window_us);
    out.print(F(" HZ="));
    out.print(whole_hz);
    out.print('.');
    if (fractional_hz < 100) out.print('0');
    if (fractional_hz < 10) out.print('0');
    out.print(fractional_hz);
    out.print(F(" LAST_GAP_US="));
    out.print(rate.last_gap_us);
    out.print(F(" MIN_GAP_US="));
    out.print(rate.min_gap_us);
    out.print(F(" MAX_GAP_US="));
    out.print(rate.max_gap_us);
    out.print(F(" AGE_US="));
    out.println(rate.last_report_age_us);
  }
#if defined(PIO_USB_SUPPORTS_HOST_POLL_DIAGNOSTICS) && \
    !defined(ADAPT_USB_HOST_NATIVE_RHPORT)
  out.println(F("USBHOST POLL MEASURE=PIO_INTERRUPT_IN_TOKEN_ATTEMPT_HZ OUTCOMES=VALID_DATA_ACK,NAK,STALL,TOGGLE,ERROR ERROR_DETAIL=NO_RX_EOP,BAD_SYNC,DATA_INTEGRITY,PID,OTHER"));
  out.println(F("USBHOST POLL GAP_BINS_US=750,1250,1750,2500,5000,INF"));
  out.print(F("USBHOST POLL LIFECYCLE_DROPS="));
  out.println(pio_usb_host_poll_diag_lifecycle_drops());
  for (uint8_t endpoint = 0; endpoint < PIO_USB_EP_POOL_CNT; ++endpoint) {
    pio_usb_host_poll_diag_t poll = {};
    if (!pio_usb_host_poll_diag_snapshot(endpoint, &poll)) {
      continue;
    }

    const uint32_t gap_count = poll.attempts > 0 ? poll.attempts - 1 : 0;
    const uint64_t poll_rate_millihz = poll.gap_sum_us != 0
        ? (static_cast<uint64_t>(gap_count) * 1000000000ULL) /
              poll.gap_sum_us
        : 0;
    const uint32_t poll_whole_hz =
        static_cast<uint32_t>(poll_rate_millihz / 1000ULL);
    const uint16_t poll_fractional_hz =
        static_cast<uint16_t>(poll_rate_millihz % 1000ULL);
    const uint64_t classified = static_cast<uint64_t>(poll.data_acks) +
        poll.naks + poll.stalls + poll.toggle_mismatches + poll.errors;
    const uint32_t pending = classified < poll.attempts
        ? static_cast<uint32_t>(poll.attempts - classified)
        : 0;
    const uint32_t age_us = poll.last_attempt_us != 0
        ? static_cast<uint32_t>(micros()) - poll.last_attempt_us
        : 0;
    const uint8_t effective_interval = tusb_interval_override
        ? tusb_interval_override
        : poll.interval;

    out.print(F("USBHOST POLL EP_INDEX="));
    out.print(static_cast<int>(endpoint));
    out.print(F(" SNAP="));
    out.print(poll.valid ? 1 : 0);
    out.print(F(" ROOT="));
    out.print(static_cast<int>(poll.root_idx));
    out.print(F(" DEV="));
    out.print(static_cast<int>(poll.dev_addr));
    out.print(F(" EP=0x"));
    out.print(static_cast<int>(poll.ep_addr), HEX);
    out.print(F(" DESC_INTERVAL="));
    out.print(static_cast<int>(poll.interval));
    out.print(F(" EFFECTIVE_INTERVAL_MS="));
    out.print(static_cast<int>(effective_interval));
    out.print(F(" ATTEMPTS="));
    out.print(poll.attempts);
    out.print(F(" DATA_ACK="));
    out.print(poll.data_acks);
    out.print(F(" NAK="));
    out.print(poll.naks);
    out.print(F(" STALL="));
    out.print(poll.stalls);
    out.print(F(" TOGGLE="));
    out.print(poll.toggle_mismatches);
    out.print(F(" ERR="));
    out.print(poll.errors);
    out.print(F(" ERR_NO_RX_EOP="));
    out.print(poll.error_no_rx_eop);
    out.print(F(" ERR_BAD_SYNC="));
    out.print(poll.error_bad_sync);
    out.print(F(" ERR_DATA_INTEGRITY="));
    out.print(poll.error_data_integrity);
    out.print(F(" ERR_PID="));
    out.print(poll.error_pid);
    out.print(F(" ERR_OTHER="));
    out.print(poll.error_other);
    out.print(F(" PENDING="));
    out.print(pending);
    out.print(F(" GAPS="));
    out.print(gap_count);
    out.print(F(" HZ="));
    out.print(poll_whole_hz);
    out.print('.');
    if (poll_fractional_hz < 100) out.print('0');
    if (poll_fractional_hz < 10) out.print('0');
    out.print(poll_fractional_hz);
    out.print(F(" LAST_GAP_US="));
    out.print(poll.last_gap_us);
    out.print(F(" MIN_GAP_US="));
    out.print(poll.min_gap_us);
    out.print(F(" MAX_GAP_US="));
    out.print(poll.max_gap_us);
    out.print(F(" AGE_US="));
    out.print(age_us);
    out.print(F(" GAP_HIST="));
    for (uint8_t bin = 0; bin < PIO_USB_HOST_POLL_GAP_HISTOGRAM_BINS; ++bin) {
      if (bin != 0) out.print(',');
      out.print(poll.gap_histogram[bin]);
    }
    out.println();
  }
#endif
#else
  out.println(F("USBHOST RATE UNAVAILABLE MEASURE=REPORT_HZ HOST_POLL_HZ=NOT_MEASURED"));
#endif
}
#else

void usb_host_service_setup() {}
void usb_host_service_task() {}
void usb_host_service_request_start() {}
bool usb_host_service_force_root_reset() { return false; }
bool usb_host_service_hub_recovery_active() { return false; }
uint8_t usb_host_service_hub_recovery_port() { return 0; }
bool usb_host_service_start_requested() { return false; }
void usb_host_service_core1_task() {}
uint32_t usb_host_service_core1_loop_count() { return 0; }
bool usb_host_service_ready() { return false; }
bool usb_host_service_quiesce_for_flash(uint32_t) { return true; }
void usb_host_service_release_flash_quiesce() {}
bool usb_host_service_flash_quiesced() { return true; }
UsbHostServiceStatus usb_host_service_status() {
  return {};
}
void usb_host_service_write_compact_status(Print& out) {
  out.println(F("USBHOST UNAVAILABLE"));
}
void usb_host_service_reset_report_rate() {}
void usb_host_service_write_report_rate(Print& out,
                                        bool stop_measurement) {
  (void)stop_measurement;
  out.println(F("USBHOST RATE UNAVAILABLE MEASURE=REPORT_HZ HOST_POLL_HZ=NOT_MEASURED"));
}

#endif
